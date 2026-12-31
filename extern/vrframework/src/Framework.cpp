// The D3D11 frame spine. Derived from praydog/REFramework src/REFramework.cpp (MIT) and the
// elliotttate/vrframework scaffold (MIT); trimmed to D3D11 + the API anvilengine2vr uses.

#include "Framework.hpp"

#include "MenuLook.hpp"
#include "Mods.hpp"
#include "hooks/WindowLab.hpp"
#include "hooks/SceneTwin.hpp"
#include "mods/VR.hpp"
#include "utility/Config.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <vector>
#include <fstream>

#include <shlobj.h>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/basic_file_sink.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

std::unique_ptr<Framework> g_framework{};

void vrf_install_crash_handler();

namespace fs = std::filesystem;

static constexpr const char* CONFIG_NAME = "vr_config.txt";
static constexpr const char* FRAMEWORK_PREFIX = "Framework_";

Framework::Framework(HMODULE framework_module) {
    s_framework_module = framework_module;

    try {
        const auto log_path = (get_persistent_dir() / "vrframework.log").string();
        // Keep the earlier runs' logs (30 Nov: eleven freezes, and each run had wiped the log of
        // the one before; only what had been read in between was left). The log of the last run
        // moves to vr_logsrframework_<when it was last written>.log; the newest 40 are kept.
        try {
            const fs::path old_log{ log_path };
            std::error_code ec{};
            if (fs::exists(old_log, ec) && fs::file_size(old_log, ec) > 0) {
                const fs::path dir = get_persistent_dir() / "vr_logs";
                fs::create_directories(dir, ec);
                WIN32_FILE_ATTRIBUTE_DATA info{};
                SYSTEMTIME utc{}, local{};
                if (GetFileAttributesExW(old_log.c_str(), GetFileExInfoStandard, &info) && FileTimeToSystemTime(&info.ftLastWriteTime, &utc) &&
                    SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
                    char name[80];
                    snprintf(name, sizeof(name), "vrframework_%04u%02u%02u_%02u%02u%02u.log", local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond);
                    fs::rename(old_log, dir / name, ec);
                }
                std::vector<fs::path> kept{};
                for (const auto& entry : fs::directory_iterator(dir, ec)) {
                    if (entry.path().extension() == ".log" && entry.path().filename().string().rfind("vrframework_", 0) == 0) {
                        kept.push_back(entry.path());
                    }
                }
                std::sort(kept.begin(), kept.end()); // the names sort by time
                for (size_t i = 0; i + 40 < kept.size(); ++i) {
                    fs::remove(kept[i], ec);
                }
            }
        } catch (...) {
        }
        auto file_logger = spdlog::basic_logger_mt("vrframework", log_path, /*truncate=*/true);
        spdlog::set_default_logger(file_logger);
        spdlog::set_level(spdlog::level::info);
        spdlog::flush_on(spdlog::level::info);
        spdlog::set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");
    } catch (...) {
    }

    spdlog::info("vrframework (anvil edition) starting");
    vrf_install_crash_handler();
    // (Only if vr_window.txt is in the game folder: watching, and changing, how the game sizes its window.)
    windowlab::install();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr; // window layout isn't worth persisting next to the game

    m_mods = std::make_unique<Mods>();
    spdlog::info("Mods constructed ({} mods)", m_mods->get_mods().size());
    m_valid = hook_d3d11();
    windowlab::watch_outputs(); // (only with vr_window.txt)
    spdlog::info("D3D11 hook {}", m_valid ? "installed" : "FAILED");

    if (!m_valid) {
        spdlog::error("D3D11 hook failed; the mod will stay inactive");
    }
}

Framework::~Framework() {
    if (m_imgui_initialized) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
    }
    ImGui::DestroyContext();
}

bool Framework::hook_d3d11() {
    m_d3d11_hook = std::make_unique<D3D11Hook>();
    m_d3d11_hook->on_present([this](D3D11Hook&) { on_frame_d3d11(); });
    m_d3d11_hook->on_post_present([this](D3D11Hook&) { on_post_present_d3d11(); });
    m_d3d11_hook->on_resize_buffers([this](D3D11Hook&) { on_reset(); });
    return m_d3d11_hook->hook();
}

// ---------------------------------------------------------------------------
// Present thread
// ---------------------------------------------------------------------------
namespace {
    void look_at_front_window();
    void keep_pointer_in_game(HWND wnd, bool wanted);
}

void Framework::on_frame_d3d11() {
    look_at_front_window();
    keep_pointer_in_game(m_wnd, m_keep_pointer.load(std::memory_order_relaxed));
    bool init_ok = false;

    {
        // Held only for init + overlay work. NOT across the mods' present callbacks: VR submission
        // blocks in xrWaitFrame, and the engine thread needs this mutex for its ImGui frame.
        std::scoped_lock _{ m_imgui_mtx };

        static bool s_first = true;
        if (std::exchange(s_first, false)) {
            spdlog::info("First present on the game swapchain");
        }

        if (!m_initialized) {
            if (!initialize()) {
                return;
            }
            spdlog::info("vrframework initialized");
            m_initialized = true;
            return;
        }

        init_ok = first_frame_initialize();

        // Until the engine thread takes over, drive the UI frame from here.
        if (!m_engine_thread_driven) {
            run_imgui_frame(true);
        }

        // Experimental second pass (hooks/SceneTwin.hpp): its per-frame work comes before the menu
        // is drawn, so that the comparison sees the game's picture without the menu, and so that
        // the menu stays on top when the second copy is shown in place of the first.
        if (auto* twin_device = m_d3d11_hook->get_device(); twin_device != nullptr && m_d3d11_hook->get_swap_chain() != nullptr) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> twin_backbuffer{};
            if (SUCCEEDED(m_d3d11_hook->get_swap_chain()->GetBuffer(0, IID_PPV_ARGS(&twin_backbuffer)))) {
                // The size of the game's picture, as everything else asks for it: kept up to date
                // here, at every present. (Until 3 Dec it was read again only when the overlay next
                // had something to draw, so after a resize with no menu open it stayed at the old
                // size: the flat screen then showed the wrong part of the start-up screens.)
                D3D11_TEXTURE2D_DESC picture{};
                twin_backbuffer->GetDesc(&picture);
                if (picture.Width != m_backbuffer_width || picture.Height != m_backbuffer_height) {
                    spdlog::info("The game's picture is now {} x {} (it was {} x {})", picture.Width, picture.Height, m_backbuffer_width, m_backbuffer_height);
                    m_backbuffer_width = picture.Width;
                    m_backbuffer_height = picture.Height;
                }
                Microsoft::WRL::ComPtr<ID3D11DeviceContext> twin_context{};
                twin_device->GetImmediateContext(&twin_context);
                scenetwin::on_present(twin_device, twin_context.Get(), twin_backbuffer.Get(), is_drawing_ui());
            }
        }

        // Overlay first, so the menu is part of what the headset receives.
        render_imgui();
        if (auto* device = m_d3d11_hook->get_device(); device != nullptr) {
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
            device->GetImmediateContext(&context);
            scenetwin::after_overlay(device, context.Get());
        }
    }

    if (init_ok) {
        m_mods->on_present();
        m_mods->on_post_frame();
    }

    if (m_overlay_on_panel) {
        // The menu went to the headset as a panel of its own. The headset has its pictures now:
        // draw the menu into the game's picture as well, so that the desktop window shows it.
        std::scoped_lock _{ m_imgui_mtx };
        m_overlay_on_panel = false;
        render_imgui(true);
    }
}

void Framework::on_post_present_d3d11() {
    if (!m_error.empty() || !is_ready()) {
        return;
    }

    for (const auto& mod : m_mods->get_mods()) {
        mod->on_post_present();
    }
}

void Framework::on_reset() {
    std::scoped_lock _{ m_imgui_mtx };
    spdlog::info("Device reset (ResizeBuffers)");
    ++m_reset_count;

    m_backbuffer_rtv.Reset();
    if (m_imgui_initialized) {
        ImGui_ImplDX11_InvalidateDeviceObjects();
    }
    if (m_mods_initialized) {
        m_mods->on_device_reset();
    }
}

// ---------------------------------------------------------------------------
// Initialization (frame driven)
// ---------------------------------------------------------------------------
bool Framework::initialize() {
    // Let the game's swapchain settle before we bind to it.
    if (m_frames_since_init < 60) {
        ++m_frames_since_init;
        return false;
    }

    auto device = m_d3d11_hook->get_device();
    auto swap_chain = m_d3d11_hook->get_swap_chain();
    if (device == nullptr || swap_chain == nullptr) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC desc{};
    swap_chain->GetDesc(&desc);
    m_wnd = desc.OutputWindow;
    m_backbuffer_width = desc.BufferDesc.Width;
    m_backbuffer_height = desc.BufferDesc.Height;
    spdlog::info("Game window {:p}, backbuffer {}x{}", (void*)m_wnd, m_backbuffer_width, m_backbuffer_height);

    spdlog::info("Initializing ImGui");
    if (!initialize_imgui()) {
        return false;
    }
    spdlog::info("Installing window message hook");

    m_windows_message_hook = std::make_unique<WindowsMessageHook>(m_wnd);
    m_windows_message_hook->on_message([this](auto wnd, auto msg, auto w, auto l) { return on_message(wnd, msg, w, l); });

    // Framework-level settings.
    {
        utility::Config cfg{ (get_persistent_dir() / CONFIG_NAME).string() };
        if (auto v = cfg.get<bool>(std::string{ FRAMEWORK_PREFIX } + "MenuOpen")) {
            m_draw_ui = *v;
        }
    }

    spdlog::info("Initializing mods");
    if (auto e = m_mods->on_initialize(); e) {
        m_error = *e;
        spdlog::error("Mod initialization failed: {}", m_error);
        return true; // stay initialized (overlay shows the error) but don't run mods
    }

    m_mods_initialized = true;
    return true;
}

bool Framework::initialize_imgui() {
    if (m_imgui_initialized) {
        return true;
    }

    auto device = m_d3d11_hook->get_device();
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
    device->GetImmediateContext(&context);

    if (!ImGui_ImplWin32_Init(m_wnd)) {
        spdlog::error("ImGui_ImplWin32_Init failed");
        return false;
    }
    if (!ImGui_ImplDX11_Init(device, context.Get())) {
        spdlog::error("ImGui_ImplDX11_Init failed");
        return false;
    }

    if (!menulook::apply()) {
        spdlog::info("The options menu: Windows' font (segoeui.ttf) was not found, a plainer one is used");
    }
    // Leave the OS cursor alone (the game manages it); we only ever draw our own on top.
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

    m_imgui_initialized = true;
    return true;
}

bool Framework::first_frame_initialize() {
    if (!m_error.empty() || !m_mods_initialized) {
        return false;
    }

    if (!m_first_frame_d3d_initialize) {
        return m_has_frame;
    }

    m_first_frame_d3d_initialize = false;
    spdlog::info("Running D3D-thread initialization of mods");

    if (auto e = m_mods->on_initialize_d3d_thread(); e) {
        m_error = e->empty() ? "An unknown error has occurred." : *e;
        spdlog::error("D3D-thread initialization failed: {}", m_error);
        return false;
    }

    save_config();
    m_has_frame = true;
    return true;
}

// ---------------------------------------------------------------------------
// ImGui
// ---------------------------------------------------------------------------
void Framework::flush_pending_input() {
    // Caller holds m_imgui_mtx.
    std::vector<PendingInput> pending{};
    {
        std::scoped_lock _{ m_pending_input_mtx };
        pending.swap(m_pending_input);
    }
    for (const auto& msg : pending) {
        ImGui_ImplWin32_WndProcHandler(msg.wnd, msg.message, msg.w_param, msg.l_param);
    }
}

void Framework::run_imgui_frame(bool from_present) {
    std::scoped_lock _{ m_imgui_mtx };

    if (!m_imgui_initialized) {
        return;
    }

    flush_pending_input();

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();

    if (!from_present && is_ready()) {
        m_mods->on_pre_imgui_frame();
    }

    // The game's mouse pointer is an OS cursor: it never reaches the backbuffer, so it's invisible
    // in the headset. Whenever the OS cursor is showing while VR is running (game menus), draw a
    // software cursor into the frame at the same position.
    bool os_cursor_showing = false;
    CURSORINFO cursor_info{};
    cursor_info.cbSize = sizeof(cursor_info);
    if (GetCursorInfo(&cursor_info)) {
        os_cursor_showing = (cursor_info.flags & CURSOR_SHOWING) != 0 && cursor_info.hCursor != nullptr;
    }
    // (The test rig counts as running: there the pointer is drawn only where it goes onto the
    // HUD's panel, see render_imgui; the window on the desktop has Windows' own.)
    const bool vr_running = is_ready() && (VR::get()->get_runtime()->ready() || VR::get()->is_simulated());

    ImGui::GetIO().MouseDrawCursor = m_draw_ui || (vr_running && os_cursor_showing);
    m_overlay_has_pointer = ImGui::GetIO().MouseDrawCursor; // (under m_imgui_mtx, as is render_imgui's reading of it)
    ImGui::NewFrame();

    if (!from_present && is_ready() && m_error.empty()) {
        m_mods->on_frame();
    }

    draw_ui();

    ImGui::EndFrame();
    ImGui::Render();
    m_overlay_made_at_reset = m_reset_count; // (under m_imgui_mtx, as is the reset)

    if (m_wants_save_config.exchange(false)) {
        save_config();
    }
}

void Framework::draw_ui() {
    if (!m_draw_ui) {
        return;
    }

    // Start in the middle of the picture: in the headset only the central part of the frame is
    // comfortably visible (and each eye's image is cropped at the edges).
    static menulook::Place s_place{};
    s_place.before(is_ready() ? VR::get()->menu_middle() : 0.5f);

    bool open = true;
    const bool shown = ImGui::Begin("VR Options", &open);
    s_place.after();
    if (shown) {
        // (The menu's own first lines say which key opens it: VR::draw_menu_top.)
        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.42f); // sliders: room for their names beside them
        if (!m_error.empty()) {
            ImGui::TextUnformatted("Menu key: F11");
            ImGui::TextColored(ImVec4{ 1.0f, 0.3f, 0.3f, 1.0f }, "Error: %s", m_error.c_str());
        } else if (is_ready()) {
            m_mods->on_draw_ui();
        } else {
            ImGui::TextUnformatted("Menu key: F11");
            ImGui::TextUnformatted("Starting up...");
        }
        ImGui::PopItemWidth();
    }
    ImGui::End();

    if (!open) {
        set_draw_ui(false);
    }
}

namespace {
    // The log's record of the game's mouse pointer going onto the HUD's panel and coming off it
    // (see Framework::render_imgui). `part`: the part of the game's picture the panel shows;
    // `drawn`: where in the picture the pointer is drawn (where the game takes the mouse to be).
    void note_pointer_on_panel(bool on, const int32_t* part = nullptr, const float* gain = nullptr, const float* drawn = nullptr) {
        static bool s_on = false;
        static int s_lines = 0;
        static uint32_t s_frames = 0, s_outside = 0;
        static float s_x = 0.0f, s_y = 0.0f, s_drawn_x = 0.0f, s_drawn_y = 0.0f;
        if (on) {
            const auto at = ImGui::GetIO().MousePos;
            s_x = at.x;
            s_y = at.y;
            s_drawn_x = drawn[0];
            s_drawn_y = drawn[1];
            ++s_frames;
            if (drawn[0] < (float)part[0] || drawn[1] < (float)part[1] || drawn[0] >= (float)(part[0] + part[2]) || drawn[1] >= (float)(part[1] + part[3])) {
                ++s_outside; // beside the panel: not to be seen in the headset
            }
        }
        if (on == s_on) {
            return;
        }
        s_on = on;
        if (s_lines >= 40) {
            return;
        }
        ++s_lines;
        if (on) {
            spdlog::info("[VR] the game shows its mouse pointer with the world in view (a menu on the HUD's panel): the pointer is drawn onto the panel, at {:.0f}, {:.0f} of the "
                         "game's picture (Windows' pointer is at {:.0f}, {:.0f}; from the middle of the panel's part the game takes it to be {:.3f} times as far across and "
                         "{:.3f} times as far down); the panel shows the part ({}, {}) {} x {}",
                         s_drawn_x, s_drawn_y, s_x, s_y, gain[0], gain[1], part[0], part[1], part[2], part[3]);
        } else {
            spdlog::info("[VR] the mouse pointer is no longer drawn onto the HUD's panel: it was for {} frames, in {} of them beside the part the panel shows; last at {:.0f}, {:.0f} "
                         "(Windows' pointer at {:.0f}, {:.0f})",
                         s_frames, s_outside, s_drawn_x, s_drawn_y, s_x, s_y);
            s_frames = 0;
            s_outside = 0;
        }
    }
}

void Framework::render_imgui(bool for_window) {
    if (!for_window) {
        m_overlay_on_panel = false;
    }
    if (!m_imgui_initialized) {
        return;
    }

    auto draw_data = ImGui::GetDrawData();
    if (draw_data == nullptr || !draw_data->Valid || draw_data->CmdListsCount == 0) {
        if (!for_window) {
            note_pointer_on_panel(false);
        }
        return;
    }
    if (m_overlay_made_at_reset != m_reset_count) {
        // Worked out before the game's picture was resized: the font picture and the buffers it
        // names are gone. The next frame's overlay is drawn with new ones.
        return;
    }

    auto device = m_d3d11_hook->get_device();
    auto swap_chain = m_d3d11_hook->get_swap_chain();

    if (m_backbuffer_rtv == nullptr) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer{};
        if (FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) {
            return;
        }

        D3D11_TEXTURE2D_DESC desc{};
        backbuffer->GetDesc(&desc);
        m_backbuffer_width = desc.Width;
        m_backbuffer_height = desc.Height;

        if (FAILED(device->CreateRenderTargetView(backbuffer.Get(), nullptr, &m_backbuffer_rtv))) {
            spdlog::error("Failed to create backbuffer RTV for the overlay");
            return;
        }
    }

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
    device->GetImmediateContext(&context);

    ID3D11RenderTargetView* rtv = m_backbuffer_rtv.Get();
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> hud_panel{};
    ImVec2 pointer_shift{ 0.0f, 0.0f }; // from Windows' pointer to where the pointer is drawn (the HUD's panel only)
    if (!for_window && !m_draw_ui && is_ready() && m_overlay_has_pointer) {
        // The game's mouse pointer (run_imgui_frame), and nothing else: the game side draws its
        // aiming dot only while there is no pointer. (26 Dec: this used to be taken for every
        // overlay with the options menu closed, and the aiming dot, which belongs at the middle of
        // the game's picture, went onto the panel instead, beside the part the panel shows:
        // The author, "the aiming dot doesn't work anymore".) While the HUD is a panel standing
        // in the room, a menu the game lays over the world is on that panel, and the pointer
        // belongs there with it: in the game's picture it was in one eye only, and nowhere near
        // what it pointed at (25 Dec). The panel's picture is a copy of the game's HUD
        // picture, so the pointer goes onto it at the place the game takes the mouse to be. That
        // is not Windows' pointer's place: with the headset's field of view in its picture the game
        // takes the mouse to be further from the middle of the HUD's rectangle than Windows'
        // pointer is, by a factor the game side works out (HudWall::pointer_gain; reported 25 Dec:
        // "the visible cursor moves far slower than the game's invisible one").
        int32_t part[4]{};
        float gain[2]{ 1.0f, 1.0f }, down = 0.0f;
        hud_panel.Attach(VR::get()->hud_pointer_target(context.Get(), part, gain, down));
        const auto at = ImGui::GetIO().MousePos;
        float drawn[2]{ at.x, at.y };
        if (hud_panel != nullptr) {
            const float middle[2]{ (float)part[0] + (float)part[2] * 0.5f, (float)part[1] + (float)part[3] * 0.5f };
            drawn[0] = std::round(middle[0] + gain[0] * (at.x - middle[0]));
            drawn[1] = std::round(middle[1] + gain[1] * (at.y - middle[1]) + down);
            pointer_shift = ImVec2(drawn[0] - std::round(at.x), drawn[1] - std::round(at.y));
        }
        note_pointer_on_panel(hud_panel != nullptr, part, gain, drawn);
        if (hud_panel != nullptr) {
            rtv = hud_panel.Get();
        } else if (VR::get()->is_simulated()) {
            return; // (the test rig: the window on the desktop has Windows' own pointer)
        }
    } else if (!for_window) {
        // (The options menu is open: the pointer is part of it. Or there is no pointer: what is in
        // the overlay, the aiming dot, goes into the game's picture.)
        note_pointer_on_panel(false);
    }

    // Preserve the game's bound render targets.
    ID3D11RenderTargetView* old_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* old_dsv{};
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs, &old_dsv);

    if (!for_window && m_draw_ui && is_ready()) {
        // The open options menu: into a picture of its own if the headset can show it as a panel
        // standing still in the room (both eyes drawn); otherwise into the game's picture.
        Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer{};
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) {
            if (auto* panel = VR::get()->menu_panel_target(device, context.Get(), backbuffer.Get()); panel != nullptr) {
                rtv = panel;
                m_overlay_on_panel = true;
            }
        }
    }
    context->OMSetRenderTargets(1, &rtv, nullptr);
    // (Everything in the overlay is moved by `pointer_shift`: there is nothing in it but the pointer then.)
    const ImVec2 display_pos = draw_data->DisplayPos;
    draw_data->DisplayPos = ImVec2(display_pos.x - pointer_shift.x, display_pos.y - pointer_shift.y);
    ImGui_ImplDX11_RenderDrawData(draw_data);
    draw_data->DisplayPos = display_pos;

    context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs, old_dsv);
    for (auto r : old_rtvs) if (r) r->Release();
    if (old_dsv) old_dsv->Release();
}

void Framework::set_draw_ui(bool state, bool should_save) {
    const bool prev = m_draw_ui;
    m_draw_ui = state;

    if (state != prev && should_save) {
        request_save_config();
    }
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
// Who takes the keyboard and mouse away from the game (reported 12 Dec: "losing keyboard/mouse focus
// while playing"). Nothing in the log said when it happens or to whom they go, so this writes it
// down: at the moment Windows tells the game's window that another program is being put in front,
// which program that is, where the mouse pointer was (a click beside the window is one way to lose
// it), which mouse buttons and which of the keys that switch windows were down (the Windows key,
// Alt, Tab, Esc, Ctrl: easily hit with a headset on), and what the pointer is confined to. A
// quarter of a second later, from the frame loop, the window that is then in front; and when the
// game's window is in front again, how long it was away. At most 40 times a run.
namespace {
    std::atomic<uint64_t> s_focus_lost_at{ 0 }, s_focus_look_at{ 0 };
    std::atomic<int>      s_focus_lines{ 0 };
    std::atomic<bool>     s_pointer_kept{ false }; // the pointer is confined now, by keep_pointer_in_game

    bool pointer_hidden() {
        CURSORINFO info{};
        info.cbSize = sizeof(info);
        return GetCursorInfo(&info) && ((info.flags & CURSOR_SHOWING) == 0 || info.hCursor == nullptr);
    }

    std::string narrow(const wchar_t* text) {
        char out[400]{};
        WideCharToMultiByte(CP_UTF8, 0, text, -1, out, sizeof(out) - 1, nullptr, nullptr);
        return out;
    }
    std::string program_of(DWORD process) {
        std::string name = "(not known)";
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process); h != nullptr) {
            wchar_t path[MAX_PATH]{};
            DWORD   size = MAX_PATH;
            if (QueryFullProcessImageNameW(h, 0, path, &size)) {
                const wchar_t* base = wcsrchr(path, L'\\');
                name = narrow(base != nullptr ? base + 1 : path);
            }
            CloseHandle(h);
        }
        return name;
    }
    std::string describe_window(HWND w) {
        if (w == nullptr) {
            return "no window";
        }
        wchar_t title[160]{}, cls[96]{};
        GetWindowTextW(w, title, 159);
        GetClassNameW(w, cls, 95);
        DWORD process = 0;
        GetWindowThreadProcessId(w, &process);
        return fmt::format("\"{}\" (class {}, program {}{})", narrow(title), narrow(cls), program_of(process), process == GetCurrentProcessId() ? ": the game itself" : "");
    }
    void note_focus(HWND wnd, UINT message, WPARAM w_param, LPARAM l_param) {
        if (message != WM_ACTIVATEAPP) {
            return;
        }
        const uint64_t now = GetTickCount64();
        if (w_param == FALSE) {
            if (s_focus_lines.fetch_add(1, std::memory_order_relaxed) >= 40) {
                return;
            }
            std::string to = "(not known)";
            if (HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)l_param); thread != nullptr) {
                to = program_of(GetProcessIdOfThread(thread));
                CloseHandle(thread);
            }
            POINT cursor{};
            GetCursorPos(&cursor);
            RECT inside{}, clip{};
            GetClientRect(wnd, &inside);
            POINT corner{ 0, 0 };
            ClientToScreen(wnd, &corner);
            OffsetRect(&inside, corner.x, corner.y);
            GetClipCursor(&clip);
            const auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
            std::string keys{};
            const std::pair<int, const char*> watched[]{ { VK_LBUTTON, "left button" }, { VK_RBUTTON, "right button" }, { VK_MBUTTON, "middle button" }, { VK_LWIN, "Windows key" },
                                                         { VK_RWIN, "right Windows key" }, { VK_MENU, "Alt" },          { VK_TAB, "Tab" },                { VK_ESCAPE, "Esc" },
                                                         { VK_CONTROL, "Ctrl" },           { VK_F4, "F4" } };
            for (const auto& [key, name] : watched) {
                if (down(key)) {
                    keys += keys.empty() ? name : std::string{ ", " } + name;
                }
            }
            s_focus_lost_at.store(now, std::memory_order_relaxed);
            s_focus_look_at.store(now + 250, std::memory_order_relaxed);
            spdlog::warn("[Focus] the game's window lost the keyboard and mouse: Windows is putting {} in front. The mouse pointer ({}) is at {},{}, {} the game's picture ({},{} to "
                         "{},{}); the pointer is confined to {},{} to {},{}; down at that moment: {}",
                         to, pointer_hidden() ? "hidden" : "shown", cursor.x, cursor.y, PtInRect(&inside, cursor) ? "inside" : "OUTSIDE", inside.left, inside.top, inside.right,
                         inside.bottom, clip.left, clip.top, clip.right, clip.bottom, keys.empty() ? "nothing" : keys.c_str());
            if (s_pointer_kept.exchange(false)) {
                ClipCursor(nullptr); // (the program coming in front gets the whole desktop)
            }
        } else if (const uint64_t lost = s_focus_lost_at.exchange(0, std::memory_order_relaxed); lost != 0) {
            spdlog::info("[Focus] the game's window has the keyboard and mouse again, after {:.1f} s", (double)(now - lost) / 1000.0);
        }
    }
    // ---- the pointer stays in the game ---------------------------------------------------------
    // 13 Dec: the keyboard and mouse were lost while playing. The record above, four times
    // in ten minutes: `Windows is putting explorer.exe in front. The mouse pointer is at
    // 1518,2159, inside the game's picture (960,-284 to 3584,2468); the pointer is confined to
    // 0,0 to 3840,2160; down at that moment: right button`, and in front a quarter of a second
    // later the taskbar (class Shell_TrayWnd). The game hides the pointer while one plays and
    // lets it wander; with the picture as large as the headset asks for, the game's window is
    // larger than the desktop and is not a full-screen window to Windows, so the taskbar stays
    // on top of it, and a mouse button pressed while the unseen pointer is at the bottom edge
    // goes to the taskbar (the right button opens its menu: ten seconds without the game).
    // So, once a frame while the game's window is in front, the pointer is confined to the part
    // of the game's picture that is on the desktop and not under the taskbar (the monitor's
    // "work area"), two pixels in from the monitor's edges (a taskbar that hides itself comes
    // out when the pointer touches the edge). Mouse-look does not go by where the pointer is.
    // When: while the pointer is hidden, always; while it is shown (the game's menus), only if
    // the picture reaches beyond that area, because then what one sees under the pointer is not
    // what a click goes to. An ordinary window on a desktop keeps its free pointer in menus.
    // It is let go the moment another program comes in front (note_focus) and when this is
    // switched off (VR_KeepPointerInGame = false in vr_config.txt; no box).
    void keep_pointer_in_game(HWND wnd, bool wanted) {
        static RECT     s_rect{};
        static int      s_lines = 0;
        static uint32_t s_frames = 0, s_set_again = 0;
        if (wnd == nullptr) {
            return;
        }
        const bool front = GetForegroundWindow() == wnd && !IsIconic(wnd);
        RECT want{};
        bool confine = false;
        if (wanted && front) {
            RECT inside{};
            GetClientRect(wnd, &inside);
            POINT corner{ 0, 0 };
            ClientToScreen(wnd, &corner);
            OffsetRect(&inside, corner.x, corner.y);
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            if (GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &monitor) && IntersectRect(&want, &inside, &monitor.rcWork)) {
                const bool reaches_out = !EqualRect(&want, &inside);
                want.left = (std::max)(want.left, monitor.rcMonitor.left + 2);
                want.top = (std::max)(want.top, monitor.rcMonitor.top + 2);
                want.right = (std::min)(want.right, monitor.rcMonitor.right - 2);
                want.bottom = (std::min)(want.bottom, monitor.rcMonitor.bottom - 2);
                confine = want.right - want.left > 64 && want.bottom - want.top > 64 && (reaches_out || pointer_hidden());
            }
        }
        if (front) {
            // A record of what the game itself confines the pointer to (25 Dec: it says which part
            // of its window the game takes for the mouse's, in its menus and in menus it lays over
            // the world; the mod puts its own rectangle back below). In the window's own pixels.
            static RECT s_foreign{};
            static int  s_foreign_lines = 0;
            RECT        theirs{};
            GetClipCursor(&theirs);
            if (!EqualRect(&theirs, &s_rect) && !EqualRect(&theirs, &want) && !EqualRect(&theirs, &s_foreign)) {
                s_foreign = theirs;
                if (s_foreign_lines < 16) {
                    ++s_foreign_lines;
                    POINT corner{ 0, 0 };
                    ClientToScreen(wnd, &corner);
                    RECT client{};
                    GetClientRect(wnd, &client);
                    spdlog::info("[Focus] something other than the mod (the game, or Windows) confines the mouse pointer to {},{} to {},{} of the game's picture ({} x {}); the pointer is {}",
                                 theirs.left - corner.x, theirs.top - corner.y, theirs.right - corner.x, theirs.bottom - corner.y, client.right, client.bottom,
                                 pointer_hidden() ? "hidden" : "shown");
                }
            }
        }
        if (!confine) {
            // (Only what this put on, and only while the game is still in front: another
            // program's own confinement is not ours to lift.)
            if (s_pointer_kept.exchange(false) && front) {
                ClipCursor(nullptr);
            }
            return;
        }
        RECT now{};
        GetClipCursor(&now);
        if (!EqualRect(&now, &want)) {
            ClipCursor(&want);
            const bool moved = !EqualRect(&s_rect, &want);
            if (s_pointer_kept.load(std::memory_order_relaxed) && !moved) {
                ++s_set_again; // (something else had changed it: the game, or Windows)
            }
            if (moved && s_lines < 8) {
                ++s_lines;
                spdlog::info("[Focus] the mouse pointer is kept inside the game's picture while the game is in front: {},{} to {},{} (it was free to go {},{} to {},{})", want.left,
                             want.top, want.right, want.bottom, now.left, now.top, now.right, now.bottom);
            }
            s_rect = want;
            s_pointer_kept.store(true, std::memory_order_relaxed);
        }
        if (++s_frames >= 3600) {
            if (s_set_again > 3 && s_lines < 12) {
                ++s_lines;
                spdlog::info("[Focus] in the last {} frames the pointer's confinement had been changed by something else {} times and was put back", s_frames, s_set_again);
            }
            s_frames = 0;
            s_set_again = 0;
        }
    }

    // (From the frame loop.) What is in front a moment after the game's window lost its place.
    void look_at_front_window() {
        uint64_t at = s_focus_look_at.load(std::memory_order_relaxed);
        if (at == 0 || GetTickCount64() < at || !s_focus_look_at.compare_exchange_strong(at, 0)) {
            return;
        }
        spdlog::warn("[Focus] in front a quarter of a second later: {}", describe_window(GetForegroundWindow()));
    }
}

bool Framework::on_message(HWND wnd, UINT message, WPARAM w_param, LPARAM l_param) {
    note_focus(wnd, message, w_param, l_param);
    switch (message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (w_param < 256) m_last_keys[w_param] = 1;
        if (w_param == VK_F11 && (l_param & (1 << 30)) == 0) { // ignore auto-repeat
            set_draw_ui(!m_draw_ui);
            return false;
        }
        break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (w_param < 256) m_last_keys[w_param] = 0;
        break;
    case WM_KILLFOCUS:
        m_last_keys.fill(0);
        break;
    default:
        break;
    }

    bool keep = true;
    if (m_mods_initialized) {
        for (const auto& mod : m_mods->get_mods()) {
            keep &= mod->on_message(wnd, message, w_param, l_param);
        }
    }

    if (m_imgui_initialized) {
        // ImGui's input queue isn't thread-safe and its frames run on the engine/present threads.
        // Never block the window thread on them (a blocked message pump can deadlock anything that
        // talks to the window): if the lock is busy, queue the message and replay it later.
        {
            std::unique_lock lock{ m_imgui_mtx, std::try_to_lock };
            if (lock.owns_lock()) {
                flush_pending_input();
                ImGui_ImplWin32_WndProcHandler(wnd, message, w_param, l_param);
            } else {
                std::scoped_lock _{ m_pending_input_mtx };
                if (m_pending_input.size() < 1024) {
                    m_pending_input.push_back({ wnd, message, w_param, l_param });
                }
            }
        }

        const auto& io = ImGui::GetIO();
        m_is_ui_focused = m_draw_ui && (io.WantCaptureKeyboard || io.WantCaptureMouse);

        // While the options menu is open the game gets no keyboard or mouse input at all.
        // Releases are still let through so a key or button that was held when the menu opened
        // does not stay stuck down in the game.
        if (m_draw_ui) {
            switch (message) {
            case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
            case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK:
            case WM_KEYDOWN: case WM_CHAR: case WM_SYSKEYDOWN: case WM_SYSCHAR:
                keep = false;
                break;
            case WM_INPUT: {
                // Raw input: block everything except key releases and mouse-button releases.
                RAWINPUT raw{};
                UINT     size = sizeof(raw);
                bool     release = false;
                if (GetRawInputData((HRAWINPUT)l_param, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1) {
                    if (raw.header.dwType == RIM_TYPEKEYBOARD) {
                        release = (raw.data.keyboard.Flags & RI_KEY_BREAK) != 0;
                    } else if (raw.header.dwType == RIM_TYPEMOUSE) {
                        const USHORT ups = RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_MIDDLE_BUTTON_UP | RI_MOUSE_BUTTON_4_UP |
                                           RI_MOUSE_BUTTON_5_UP;
                        release = (raw.data.mouse.usButtonFlags & ups) != 0;
                    }
                }
                if (!release) {
                    keep = false;
                }
                break;
            }
            default:
                break;
            }
        }
    }

    return keep;
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------
void Framework::save_config() {
    std::scoped_lock _{ m_config_mtx };

    if (!m_mods) {
        return;
    }

    utility::Config cfg{};
    cfg.set<bool>(std::string{ FRAMEWORK_PREFIX } + "MenuOpen", m_draw_ui);

    if (m_mods_initialized) {
        for (const auto& mod : m_mods->get_mods()) {
            mod->on_config_save(cfg);
        }
    }

    try {
        if (!cfg.save((get_persistent_dir() / CONFIG_NAME).string())) {
            spdlog::error("Failed to save config");
        }
    } catch (const std::exception& e) {
        spdlog::error("Failed to save config: {}", e.what());
    }
}

fs::path Framework::get_persistent_dir() {
    static const fs::path dir = [] {
        wchar_t exe_path[MAX_PATH]{};
        if (GetModuleFileNameW(GetModuleHandleW(nullptr), exe_path, MAX_PATH) != 0) {
            std::error_code ec{};
            const auto exe = fs::path{ exe_path };
            const auto exe_dir = exe.parent_path();

            // Prefer next to the game exe if it's writable.
            const auto probe = exe_dir / "vrframework_write_test.tmp";
            {
                std::ofstream f{ probe };
                if (f.good()) {
                    f << "ok";
                    f.close();
                    fs::remove(probe, ec);
                    return exe_dir;
                }
            }

            wchar_t appdata[MAX_PATH]{};
            if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
                const auto out = fs::path{ appdata } / "vrframework" / exe.stem();
                fs::create_directories(out, ec);
                return out;
            }
        }
        return fs::current_path();
    }();
    return dir;
}
