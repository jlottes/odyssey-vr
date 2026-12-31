#pragma once

// The engine-agnostic "own the frame" spine, D3D11 edition. Derived from praydog/REFramework
// (src/REFramework.{hpp,cpp}, MIT) via elliotttate/vrframework. Owns the D3D11 present hook,
// the window message hook, the ImGui overlay, the mod list and config persistence.
//
// Threading model (matches what anvilengine2vr expects):
//   * Present thread: frame-driven init, VR submission (Mods::on_present), overlay rendering.
//   * Engine thread: once the game code calls enable_engine_thread(), it also drives
//     run_imgui_frame(false) once per engine frame (BeginFrame task), so mod UI code runs on
//     the game thread. Before that, the present thread runs the ImGui frame itself.

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <wrl/client.h>
#include <imgui.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <spdlog/spdlog.h>

#include "hooks/D3D11Hook.hpp"
#include "hooks/WindowsMessageHook.hpp"

class Mods;

class Framework {
public:
    enum class RendererType : uint8_t { D3D11, D3D12 };

    explicit Framework(HMODULE framework_module);
    virtual ~Framework();

    // --- lifecycle / readiness ------------------------------------------------
    bool is_valid() const { return m_valid; }
    bool is_ready() const { return m_initialized && m_mods_initialized; }
    bool is_dx11() const { return true; }
    bool is_dx12() const { return false; }
    auto get_renderer_type() const { return RendererType::D3D11; }

    // Called by the game code from its engine-frame hook: from now on the engine thread drives
    // run_imgui_frame(), so the present thread stops doing it.
    void enable_engine_thread() { m_engine_thread_driven = true; }

    // --- imgui / overlay ------------------------------------------------------
    void run_imgui_frame(bool from_present);
    bool is_drawing_ui() const { return m_draw_ui; }
    void set_draw_ui(bool state, bool should_save = true);
    bool is_ui_focused() const { return m_is_ui_focused; }

    // --- input ----------------------------------------------------------------
    const auto& get_keyboard_state() const { return m_last_keys; }
    bool on_message(HWND wnd, UINT message, WPARAM w_param, LPARAM l_param);

    // --- window / hooks -------------------------------------------------------
    auto get_window() const { return m_wnd; }
    // Whether the mouse pointer is kept inside the game's picture while the game is in front
    // (Framework.cpp, "the pointer stays in the game").
    void set_keep_pointer(bool on) { m_keep_pointer.store(on, std::memory_order_relaxed); }
    auto& get_d3d11_hook() const { return m_d3d11_hook; }

    auto get_rendertarget_width_d3d11() const { return m_backbuffer_width; }
    auto get_rendertarget_height_d3d11() const { return m_backbuffer_height; }

    // --- config persistence ---------------------------------------------------
    void request_save_config() { m_wants_save_config = true; }
    static std::filesystem::path get_persistent_dir();
    static std::filesystem::path get_persistent_dir(const std::string& dir) { return get_persistent_dir() / dir; }

    static auto get_framework_module() { return s_framework_module; }

private:
    bool hook_d3d11();
    void on_frame_d3d11();
    void on_post_present_d3d11();
    void on_reset();

    bool initialize();
    bool initialize_imgui();
    bool first_frame_initialize();
    // `for_window`: a second time, into the game's picture, after the menu went to the headset as a panel of its own.
    void render_imgui(bool for_window = false);
    void flush_pending_input();
    void save_config();
    void draw_ui();

    static inline HMODULE s_framework_module{};

    bool m_valid{ false };
    bool m_initialized{ false };
    bool m_imgui_initialized{ false };
    std::atomic<bool> m_mods_initialized{ false };
    std::atomic<bool> m_engine_thread_driven{ false };
    bool m_first_frame_d3d_initialize{ true };
    bool m_has_frame{ false };
    uint32_t m_frames_since_init{ 0 };

    bool m_draw_ui{ true };
    bool m_is_ui_focused{ false };
    std::atomic<bool> m_wants_save_config{ false };

    std::string m_error{};

    HWND m_wnd{ 0 };
    std::atomic<bool> m_keep_pointer{ true };
    std::array<uint8_t, 256> m_last_keys{ 0 };

    uint32_t m_backbuffer_width{ 0 };
    uint32_t m_backbuffer_height{ 0 };
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_backbuffer_rtv{};

    std::unique_ptr<D3D11Hook> m_d3d11_hook{};
    std::unique_ptr<WindowsMessageHook> m_windows_message_hook{};
    std::unique_ptr<Mods> m_mods{};

    std::recursive_mutex m_config_mtx{};
    std::recursive_mutex m_imgui_mtx{};
    // A resize of the game's picture throws away what the overlay is drawn with. An overlay worked
    // out before the resize must not be drawn after it (2 Dec: the crash at start-up with the
    // picture sized from the headset: ImGui's render mapped a constant buffer that was gone).
    uint32_t m_reset_count{ 0 };
    uint32_t m_overlay_made_at_reset{ 0 };
    // This present's overlay was drawn into the options menu's own panel (VR::menu_panel_target),
    // not into the game's picture. Present thread.
    bool m_overlay_on_panel{ false };
    bool m_overlay_has_pointer{ false }; // the overlay last worked out has the mouse pointer in it (guarded by m_imgui_mtx)

    struct PendingInput { HWND wnd; UINT message; WPARAM w_param; LPARAM l_param; };
    std::mutex m_pending_input_mtx{};
    std::vector<PendingInput> m_pending_input{};
};

extern std::unique_ptr<Framework> g_framework;
