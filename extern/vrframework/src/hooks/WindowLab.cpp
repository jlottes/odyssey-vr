// See hooks/WindowLab.hpp. Experimental: only active when vr_window.txt is in the game folder.

#include "hooks/WindowLab.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

#include <Windows.h>
#include <dxgi1_2.h>
#include <intrin.h>

#include <safetyhook/easy.hpp>
#include <spdlog/spdlog.h>

namespace {
    struct Config {
        bool probe{ false };
        bool sizing{ false };             // the window's size is the mod's to set
        int  desk_w{ 0 }, desk_h{ 0 };
        std::atomic<int> client_w{ 0 }, client_h{ 0 };
    };
    Config    s_cfg{};
    constexpr UINT k_resize_message = WM_APP + 0x3A7; // to the window's own thread: take the wanted size now
    constexpr UINT k_nudge_message = WM_APP + 0x3A8;  // to the window's own thread: the picture is not the window's size (see picture_is)
    constexpr UINT_PTR k_nudge_timer = 0x3A7E;        // its second half, a little later
    std::atomic<ULONGLONG> s_off_since{ 0 };          // since when the picture has not been the wanted size (0: it is)
    std::atomic<int>       s_nudges{ 0 };             // nudges in a row that have not brought it back
    uintptr_t s_exe_lo{ 0 }, s_exe_hi{ 0 };

    std::atomic<int>  s_lines{ 0 };
    std::atomic<HWND> s_game_window{ nullptr };
    WNDPROC           s_game_proc{ nullptr };
    bool              s_game_unicode{ false };

    bool from_game(void* ret) {
        const auto a = (uintptr_t)ret;
        if (a >= s_exe_lo && a < s_exe_hi) {
            return true;
        }
        // (Or memory that belongs to no module at all: a protected program may run from memory
        // it has set aside itself.)
        HMODULE m = nullptr;
        return !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m) || m == nullptr;
    }

    // Windows' own dxgi.dll (not this mod, which goes by the same name in the game's folder). The
    // game learns the desktop's size from it (an output's description), and it in turn asks
    // GetMonitorInfoW and EnumDisplaySettingsExW: so it is told what the game is to believe.
    bool from_system_dxgi(void* ret) {
        static std::atomic<uintptr_t> s_lo{ 0 }, s_hi{ 0 };
        uintptr_t lo = s_lo.load(std::memory_order_relaxed);
        if (lo == 0) {
            wchar_t path[MAX_PATH]{};
            GetSystemDirectoryW(path, MAX_PATH);
            wcscat_s(path, L"\\dxgi.dll");
            const auto base = (uintptr_t)GetModuleHandleW(path);
            if (base == 0) {
                return false;
            }
            const auto* dos = (const IMAGE_DOS_HEADER*)base;
            const auto* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
            s_hi.store(base + nt->OptionalHeader.SizeOfImage, std::memory_order_relaxed);
            s_lo.store(base, std::memory_order_relaxed);
            lo = base;
        }
        const auto a = (uintptr_t)ret;
        return a >= lo && a < s_hi.load(std::memory_order_relaxed);
    }

    // Whose code asked: the file name of the module the return address lies in.
    std::string module_of(void* ret) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m) || m == nullptr) {
            return "?";
        }
        char path[MAX_PATH]{};
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* name = strrchr(path, '\\');
        return name != nullptr ? name + 1 : path;
    }

    // One more line for this kind of call? (At most `limit` of a kind, 900 in all.)
    bool say(std::atomic<int>& count, int limit) {
        return s_cfg.probe && count.fetch_add(1, std::memory_order_relaxed) < limit && s_lines.fetch_add(1, std::memory_order_relaxed) < 900;
    }

    bool lying() {
        return s_cfg.desk_w > 0 && s_cfg.desk_h > 0;
    }

    // The window's size with its frame, for the client size that is wanted.
    SIZE outer_size(HWND wnd) {
        RECT r{ 0, 0, s_cfg.client_w.load(), s_cfg.client_h.load() };
        const auto style = (DWORD)GetWindowLongPtrW(wnd, GWL_STYLE);
        const auto ex = (DWORD)GetWindowLongPtrW(wnd, GWL_EXSTYLE);
        AdjustWindowRectEx(&r, style, FALSE, ex);
        return SIZE{ r.right - r.left, r.bottom - r.top };
    }

    safetyhook::InlineHook h_metrics{}, h_monitor_a{}, h_monitor_w{}, h_enum_a{}, h_enum_w{}, h_enum_ex_a{}, h_enum_ex_w{}, h_spi_a{}, h_spi_w{}, h_window_rect{}, h_client_rect{},
        h_create_a{}, h_create_w{}, h_set_pos{}, h_move{}, h_adjust{}, h_adjust_ex{}, h_show{}, h_change_a{}, h_change_w{}, h_query{}, h_placement{}, h_set_placement{};

    // ---- what the game asks about the desktop ----

    int WINAPI hk_metrics(int index) {
        void* ret = _ReturnAddress();
        const int real = h_metrics.call<int>(index);
        int told = real;
        const bool game = from_game(ret);
        if (game && lying()) {
            switch (index) {
            case SM_CXSCREEN:
            case SM_CXVIRTUALSCREEN:
            case SM_CXFULLSCREEN:
            case SM_CXMAXIMIZED:
                told = s_cfg.desk_w;
                break;
            case SM_CYSCREEN:
            case SM_CYVIRTUALSCREEN:
            case SM_CYFULLSCREEN:
            case SM_CYMAXIMIZED:
                told = s_cfg.desk_h;
                break;
            case SM_CXMAXTRACK:
                told = s_cfg.desk_w + 32;
                break;
            case SM_CYMAXTRACK:
                told = s_cfg.desk_h + 64;
                break;
            default:
                break;
            }
        }
        static std::atomic<int> s_game[128]{}, s_others[128]{};
        if (index >= 0 && index < 128) {
            const bool size_question = index == SM_CXSCREEN || index == SM_CYSCREEN || index == SM_CXVIRTUALSCREEN || index == SM_CYVIRTUALSCREEN || index == SM_CXFULLSCREEN ||
                                       index == SM_CYFULLSCREEN || index == SM_CXMAXTRACK || index == SM_CYMAXTRACK || index == SM_CXMAXIMIZED || index == SM_CYMAXIMIZED;
            if (game && say(s_game[index], 3)) {
                spdlog::info("[Window] the game asks GetSystemMetrics({}): {}{}", index, real, told != real ? " (told " + std::to_string(told) + ")" : "");
            } else if (!game && size_question && say(s_others[index], 2)) {
                spdlog::info("[Window] {} asks GetSystemMetrics({}): {}", module_of(ret), index, real);
            }
        }
        return told;
    }

    template <typename Info> void tell_monitor(Info* info) {
        info->rcMonitor = RECT{ 0, 0, s_cfg.desk_w, s_cfg.desk_h };
        info->rcWork = info->rcMonitor;
    }
    BOOL WINAPI hk_monitor_w(HMONITOR monitor, LPMONITORINFO info) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_monitor_w.call<BOOL>(monitor, info);
        static std::atomic<int> s_game{ 0 }, s_others{ 0 };
        const bool game = from_game(ret);
        if (ok && info != nullptr) {
            const bool told = lying() && (game || from_system_dxgi(ret));
            if (game ? say(s_game, 4) : say(s_others, 5)) {
                spdlog::info("[Window] {} asks GetMonitorInfoW: monitor {},{} to {},{}; work area {},{} to {},{}{}", game ? "the game" : module_of(ret), info->rcMonitor.left,
                             info->rcMonitor.top, info->rcMonitor.right, info->rcMonitor.bottom, info->rcWork.left, info->rcWork.top, info->rcWork.right, info->rcWork.bottom,
                             told ? " (told " + std::to_string(s_cfg.desk_w) + " x " + std::to_string(s_cfg.desk_h) + ")" : "");
            }
            if (told) {
                tell_monitor(info);
            }
        }
        return ok;
    }
    BOOL WINAPI hk_monitor_a(HMONITOR monitor, LPMONITORINFO info) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_monitor_a.call<BOOL>(monitor, info);
        static std::atomic<int> s_game{ 0 }, s_others{ 0 };
        const bool game = from_game(ret);
        if (ok && info != nullptr) {
            if (game ? say(s_game, 4) : say(s_others, 3)) {
                spdlog::info("[Window] {} asks GetMonitorInfoA: monitor {},{} to {},{}; work area {},{} to {},{}", game ? "the game" : module_of(ret), info->rcMonitor.left,
                             info->rcMonitor.top, info->rcMonitor.right, info->rcMonitor.bottom, info->rcWork.left, info->rcWork.top, info->rcWork.right, info->rcWork.bottom);
            }
            if (game && lying()) {
                tell_monitor(info);
            }
        }
        return ok;
    }

    template <typename Mode> void note_mode(const char* name, void* ret, DWORD number, Mode* mode, BOOL ok) {
        static std::atomic<int> s_current{ 0 }, s_listed{ 0 }, s_others{ 0 };
        const bool game = from_game(ret);
        const bool current = number == ENUM_CURRENT_SETTINGS || number == ENUM_REGISTRY_SETTINGS;
        if (ok && mode != nullptr) {
            const bool told = current && lying() && (game || from_system_dxgi(ret));
            if (game ? (current ? say(s_current, 6) : say(s_listed, 3)) : (current && say(s_others, 6))) {
                spdlog::info("[Window] {} asks {} for {}: {} x {} at {} Hz{}", game ? "the game" : module_of(ret), name,
                             current ? "the desktop's present mode" : "display mode number " + std::to_string(number), mode->dmPelsWidth, mode->dmPelsHeight, mode->dmDisplayFrequency,
                             told ? " (told " + std::to_string(s_cfg.desk_w) + " x " + std::to_string(s_cfg.desk_h) + ")" : "");
            }
            if (told) {
                mode->dmPelsWidth = (DWORD)s_cfg.desk_w;
                mode->dmPelsHeight = (DWORD)s_cfg.desk_h;
            }
        }
    }
    BOOL WINAPI hk_enum_w(LPCWSTR device, DWORD number, DEVMODEW* mode) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_enum_w.call<BOOL>(device, number, mode);
        note_mode("EnumDisplaySettingsW", ret, number, mode, ok);
        return ok;
    }
    BOOL WINAPI hk_enum_a(LPCSTR device, DWORD number, DEVMODEA* mode) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_enum_a.call<BOOL>(device, number, mode);
        note_mode("EnumDisplaySettingsA", ret, number, mode, ok);
        return ok;
    }
    BOOL WINAPI hk_enum_ex_w(LPCWSTR device, DWORD number, DEVMODEW* mode, DWORD flags) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_enum_ex_w.call<BOOL>(device, number, mode, flags);
        note_mode("EnumDisplaySettingsExW", ret, number, mode, ok);
        return ok;
    }
    BOOL WINAPI hk_enum_ex_a(LPCSTR device, DWORD number, DEVMODEA* mode, DWORD flags) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_enum_ex_a.call<BOOL>(device, number, mode, flags);
        note_mode("EnumDisplaySettingsExA", ret, number, mode, ok);
        return ok;
    }

    void note_spi(const char* name, void* ret, UINT action, PVOID data, BOOL ok) {
        static std::atomic<int> s_work{ 0 }, s_other{ 0 };
        if (!from_game(ret)) {
            return;
        }
        if (action == SPI_GETWORKAREA && ok && data != nullptr) {
            auto* r = (RECT*)data;
            if (say(s_work, 4)) {
                spdlog::info("[Window] the game asks {} for the work area: {},{} to {},{}", name, r->left, r->top, r->right, r->bottom);
            }
            if (lying()) {
                *r = RECT{ 0, 0, s_cfg.desk_w, s_cfg.desk_h };
            }
        } else if (say(s_other, 8)) {
            spdlog::info("[Window] the game asks {} (action {:#x})", name, action);
        }
    }
    BOOL WINAPI hk_spi_w(UINT action, UINT param, PVOID data, UINT flags) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_spi_w.call<BOOL>(action, param, data, flags);
        note_spi("SystemParametersInfoW", ret, action, data, ok);
        return ok;
    }
    BOOL WINAPI hk_spi_a(UINT action, UINT param, PVOID data, UINT flags) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_spi_a.call<BOOL>(action, param, data, flags);
        note_spi("SystemParametersInfoA", ret, action, data, ok);
        return ok;
    }

    BOOL WINAPI hk_window_rect(HWND wnd, LPRECT rect) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_window_rect.call<BOOL>(wnd, rect);
        static std::atomic<int> s_desktop{ 0 }, s_own{ 0 };
        if (ok && rect != nullptr && wnd == GetDesktopWindow()) {
            if (say(s_desktop, 8)) {
                spdlog::info("[Window] {} asks GetWindowRect of the desktop: {},{} to {},{}", from_game(ret) ? "the game" : module_of(ret), rect->left, rect->top, rect->right, rect->bottom);
            }
            if (lying() && from_game(ret)) {
                *rect = RECT{ 0, 0, s_cfg.desk_w, s_cfg.desk_h };
            }
        } else if (ok && rect != nullptr && from_game(ret)) {
            if (wnd == s_game_window.load(std::memory_order_relaxed) && say(s_own, 6)) {
                spdlog::info("[Window] the game asks GetWindowRect of its own window: {},{} to {},{}", rect->left, rect->top, rect->right, rect->bottom);
            }
        }
        return ok;
    }
    BOOL WINAPI hk_client_rect(HWND wnd, LPRECT rect) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_client_rect.call<BOOL>(wnd, rect);
        static std::atomic<int> s_desktop{ 0 }, s_own{ 0 };
        if (ok && rect != nullptr && wnd == GetDesktopWindow()) {
            if (say(s_desktop, 8)) {
                spdlog::info("[Window] {} asks GetClientRect of the desktop: {} x {}", from_game(ret) ? "the game" : module_of(ret), rect->right, rect->bottom);
            }
            if (lying() && from_game(ret)) {
                *rect = RECT{ 0, 0, s_cfg.desk_w, s_cfg.desk_h };
            }
        } else if (ok && rect != nullptr && from_game(ret)) {
            if (wnd == s_game_window.load(std::memory_order_relaxed) && say(s_own, 8)) {
                spdlog::info("[Window] the game asks GetClientRect of its own window: {} x {}", rect->right, rect->bottom);
            }
        }
        return ok;
    }

    // ---- what the game does with its window ----

    // Where the window's top-left corner goes for a given size with its frame: where it is, unless
    // it is larger than the desktop; then centred on it, so that the middle of the picture (the
    // game's menus are a 16:10 band across the middle) stays where the mouse can reach.
    void place_for(HWND wnd, SIZE outer, int& x, int& y) {
        RECT now{};
        GetWindowRect(wnd, &now);
        x = now.left;
        y = now.top;
        const int desk_w = h_metrics ? h_metrics.call<int>(SM_CXSCREEN) : GetSystemMetrics(SM_CXSCREEN);
        const int desk_h = h_metrics ? h_metrics.call<int>(SM_CYSCREEN) : GetSystemMetrics(SM_CYSCREEN);
        if (outer.cx > desk_w) {
            x = (desk_w - (int)outer.cx) / 2;
        } else if (x + outer.cx > desk_w) {
            x = desk_w - (int)outer.cx;
        }
        if (outer.cy > desk_h) {
            y = (desk_h - (int)outer.cy) / 2;
        } else if (y + outer.cy > desk_h) {
            y = desk_h - (int)outer.cy;
        }
    }

    // On the window's own thread: give it the wanted size.
    void resize_now(HWND wnd) {
        const int want_w = s_cfg.client_w.load(), want_h = s_cfg.client_h.load();
        if (want_w <= 0 || want_h <= 0) {
            return;
        }
        RECT client{};
        h_client_rect.call<BOOL>(wnd, &client);
        if (client.right == want_w && client.bottom == want_h) {
            return;
        }
        const SIZE outer = outer_size(wnd);
        int x = 0, y = 0;
        place_for(wnd, outer, x, y);
        const BOOL ok = h_set_pos.call<BOOL>(wnd, nullptr, x, y, (int)outer.cx, (int)outer.cy, SWP_NOZORDER | SWP_NOACTIVATE);
        const int before_w = client.right, before_h = client.bottom;
        h_client_rect.call<BOOL>(wnd, &client);
        spdlog::info("[Window] the game's window: its inside was {} x {}; asked for {} x {} ({} x {} with the frame, at {}, {}): {}; it is now {} x {}", before_w, before_h, want_w, want_h,
                     outer.cx, outer.cy, x, y, ok ? "accepted" : "refused", client.right, client.bottom);
    }

    // On the window's own thread: the game's picture is not the size of its window (see
    // windowlab::picture_is). The game makes its picture the window's size when the window
    // changes size (that is how the wanted size is reached at start-up), so the window is made
    // 16 rows lower here and the wanted size again a little later (the timer; in two steps with
    // time between them, in case the game only looks at the window's size now and then).
    void nudge_now(HWND wnd, int picture_w, int picture_h) {
        const int want_w = s_cfg.client_w.load(), want_h = s_cfg.client_h.load();
        if (want_w <= 0 || want_h <= 0) {
            return;
        }
        RECT client{};
        h_client_rect.call<BOOL>(wnd, &client);
        if (client.right != want_w || client.bottom != want_h) {
            spdlog::info("[Window] the game's picture is {} x {} and its window's inside {} x {}, not the {} x {} asked for: the window is given that size again", picture_w,
                         picture_h, client.right, client.bottom, want_w, want_h);
            resize_now(wnd);
            return;
        }
        const SIZE outer = outer_size(wnd);
        const BOOL ok = h_set_pos.call<BOOL>(wnd, nullptr, 0, 0, (int)outer.cx, (int)outer.cy - 16, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        h_client_rect.call<BOOL>(wnd, &client);
        spdlog::info("[Window] the game's picture is {} x {} while its window's inside is {} x {} (the game made its picture a size of its own, as it does when a change "
                     "in its Options is applied): the window is made 16 rows lower ({}; now {} x {}) and the wanted size again in a moment, for the game to follow",
                     picture_w, picture_h, want_w, want_h, ok ? "accepted" : "refused", client.right, client.bottom);
        SetTimer(wnd, k_nudge_timer, 400, nullptr);
    }

    LRESULT CALLBACK lab_proc(HWND wnd, UINT message, WPARAM w, LPARAM l) {
        const auto pass = [&]() { return s_game_unicode ? CallWindowProcW(s_game_proc, wnd, message, w, l) : CallWindowProcA(s_game_proc, wnd, message, w, l); };
        static std::atomic<int> s_minmax{ 0 }, s_size{ 0 }, s_display{ 0 };
        if (message == k_resize_message) {
            resize_now(wnd);
            return 0;
        }
        if (message == k_nudge_message) {
            nudge_now(wnd, (int)w, (int)l);
            return 0;
        }
        if (message == WM_TIMER && w == k_nudge_timer) {
            KillTimer(wnd, k_nudge_timer);
            resize_now(wnd);
            return 0;
        }
        if (message == WM_GETMINMAXINFO) {
            const LRESULT r = pass();
            auto* info = (MINMAXINFO*)l;
            if (info != nullptr) {
                if (say(s_minmax, 4)) {
                    spdlog::info("[Window] Windows asks how large the window may be; as it stands: {} x {} at most", info->ptMaxTrackSize.x, info->ptMaxTrackSize.y);
                }
                if (s_cfg.client_w > 0) {
                    const SIZE outer = outer_size(wnd);
                    info->ptMaxTrackSize.x = (std::max)(info->ptMaxTrackSize.x, outer.cx);
                    info->ptMaxTrackSize.y = (std::max)(info->ptMaxTrackSize.y, outer.cy);
                    info->ptMaxSize.x = (std::max)(info->ptMaxSize.x, outer.cx);
                    info->ptMaxSize.y = (std::max)(info->ptMaxSize.y, outer.cy);
                }
                if (lying()) {
                    // (As large as the desktop the game is told of, and a frame's worth more.)
                    info->ptMaxTrackSize.x = (std::max)(info->ptMaxTrackSize.x, (LONG)s_cfg.desk_w + 64);
                    info->ptMaxTrackSize.y = (std::max)(info->ptMaxTrackSize.y, (LONG)s_cfg.desk_h + 96);
                    info->ptMaxSize.x = (std::max)(info->ptMaxSize.x, (LONG)s_cfg.desk_w + 64);
                    info->ptMaxSize.y = (std::max)(info->ptMaxSize.y, (LONG)s_cfg.desk_h + 96);
                }
            }
            return r;
        }
        if (message == WM_SIZE && say(s_size, 12)) {
            spdlog::info("[Window] the window is told its inside is now {} x {} (kind {})", LOWORD(l), HIWORD(l), (int)w);
        }
        if (message == WM_DISPLAYCHANGE && say(s_display, 6)) {
            spdlog::info("[Window] the desktop changed to {} x {}", LOWORD(l), HIWORD(l));
        }
        return pass();
    }

    // The game's window has just been made: watch its messages, and make it the wanted size.
    void adopt(HWND wnd) {
        if (wnd == nullptr || s_game_window.load(std::memory_order_relaxed) != nullptr) {
            return;
        }
        s_game_window.store(wnd, std::memory_order_relaxed);
        s_game_unicode = IsWindowUnicode(wnd) != FALSE;
        s_game_proc = (WNDPROC)(s_game_unicode ? SetWindowLongPtrW(wnd, GWLP_WNDPROC, (LONG_PTR)&lab_proc) : SetWindowLongPtrA(wnd, GWLP_WNDPROC, (LONG_PTR)&lab_proc));
        RECT client{};
        h_client_rect.call<BOOL>(wnd, &client);
        spdlog::info("[Window] this is taken for the game's window ({}): its inside is {} x {}", s_game_unicode ? "wide" : "narrow", client.right, client.bottom);
        resize_now(wnd);
    }

    bool game_window_like(HWND parent, DWORD style, int width, int height) {
        return parent == nullptr && (style & WS_CHILD) == 0 && (width >= 600 || width == CW_USEDEFAULT) && (height >= 400 || height == CW_USEDEFAULT);
    }
    HWND WINAPI hk_create_a(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
        void* ret = _ReturnAddress();
        const HWND wnd = h_create_a.call<HWND>(ex, cls, title, style, x, y, width, height, parent, menu, instance, param);
        static std::atomic<int> s_count{ 0 };
        const bool game = from_game(ret);
        if ((game || game_window_like(parent, style, width, height)) && say(s_count, 16)) {
            spdlog::info("[Window] {} makes a window (A): class {}, title \"{}\", style {:#x}/{:#x}, at {},{} size {} x {}, parent {:p} -> {:p}", game ? "the game" : module_of(ret),
                         ((uintptr_t)cls >> 16) != 0 ? cls : "(atom)", title != nullptr ? title : "", style, ex, x, y, width, height, (void*)parent, (void*)wnd);
        }
        if (game && wnd != nullptr && game_window_like(parent, style, width, height)) {
            adopt(wnd);
        }
        return wnd;
    }
    HWND WINAPI hk_create_w(DWORD ex, LPCWSTR cls, LPCWSTR title, DWORD style, int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
        void* ret = _ReturnAddress();
        const HWND wnd = h_create_w.call<HWND>(ex, cls, title, style, x, y, width, height, parent, menu, instance, param);
        static std::atomic<int> s_count{ 0 };
        const bool game = from_game(ret);
        if ((game || game_window_like(parent, style, width, height)) && say(s_count, 16)) {
            spdlog::info("[Window] {} makes a window (W): style {:#x}/{:#x}, at {},{} size {} x {}, parent {:p} -> {:p}", game ? "the game" : module_of(ret), style, ex, x, y, width, height,
                         (void*)parent, (void*)wnd);
        }
        if (game && wnd != nullptr && game_window_like(parent, style, width, height)) {
            adopt(wnd);
        }
        return wnd;
    }

    // The game sized its own window and the wanted size was kept instead: said the first times.
    // (The game may then make its picture the size IT asked for: see windowlab::picture_is.)
    void say_kept(const char* call, int asked_w, int asked_h, SIZE outer) {
        static std::atomic<int> s_count{ 0 };
        if ((asked_w != outer.cx || asked_h != outer.cy) && s_count.fetch_add(1, std::memory_order_relaxed) < 40) {
            spdlog::info("[Window] the game asked for its window to be {} x {} with its frame ({}); it is kept at {} x {}", asked_w, asked_h, call, outer.cx, outer.cy);
        }
    }

    BOOL WINAPI hk_set_pos(HWND wnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        const bool own = wnd != nullptr && wnd == s_game_window.load(std::memory_order_relaxed);
        if ((own || from_game(ret)) && say(s_count, 24)) {
            spdlog::info("[Window] {} calls SetWindowPos on {}: to {},{} size {} x {}, flags {:#x}", from_game(ret) ? "the game" : module_of(ret), own ? "the game's window" : "another window",
                         x, y, cx, cy, flags);
        }
        if (own && from_game(ret) && s_cfg.client_w > 0 && (flags & SWP_NOSIZE) == 0) {
            const SIZE outer = outer_size(wnd);
            say_kept("SetWindowPos", cx, cy, outer);
            cx = (int)outer.cx;
            cy = (int)outer.cy;
            if ((flags & SWP_NOMOVE) == 0) {
                place_for(wnd, outer, x, y);
            }
        }
        return h_set_pos.call<BOOL>(wnd, after, x, y, cx, cy, flags);
    }
    BOOL WINAPI hk_move(HWND wnd, int x, int y, int width, int height, BOOL repaint) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        bool own = wnd != nullptr && wnd == s_game_window.load(std::memory_order_relaxed);
        if (!own && from_game(ret) && wnd != nullptr && s_game_window.load(std::memory_order_relaxed) == nullptr && width >= 600 && height >= 400 &&
            GetAncestor(wnd, GA_ROOT) == wnd) {
            adopt(wnd); // (before the move, so that Windows' question about the largest size is answered here)
            own = true;
        }
        if ((own || from_game(ret)) && say(s_count, 12)) {
            spdlog::info("[Window] {} calls MoveWindow on {}: to {},{} size {} x {}", from_game(ret) ? "the game" : module_of(ret), own ? "the game's window" : "another window", x, y, width,
                         height);
        }
        if (own && from_game(ret) && s_cfg.client_w > 0) {
            const SIZE outer = outer_size(wnd);
            say_kept("MoveWindow", width, height, outer);
            width = (int)outer.cx;
            height = (int)outer.cy;
            place_for(wnd, outer, x, y);
        }
        return h_move.call<BOOL>(wnd, x, y, width, height, repaint);
    }
    BOOL WINAPI hk_adjust(LPRECT rect, DWORD style, BOOL menu) {
        void* ret = _ReturnAddress();
        RECT in{};
        if (rect != nullptr) {
            in = *rect;
        }
        const BOOL ok = h_adjust.call<BOOL>(rect, style, menu);
        static std::atomic<int> s_count{ 0 };
        if (rect != nullptr && from_game(ret) && say(s_count, 12)) {
            spdlog::info("[Window] the game works out a window's frame (AdjustWindowRect, style {:#x}) for an inside of {},{} to {},{} ({} x {})", style, in.left, in.top, in.right, in.bottom,
                         in.right - in.left, in.bottom - in.top);
        }
        return ok;
    }
    BOOL WINAPI hk_adjust_ex(LPRECT rect, DWORD style, BOOL menu, DWORD ex) {
        void* ret = _ReturnAddress();
        RECT in{};
        if (rect != nullptr) {
            in = *rect;
        }
        const BOOL ok = h_adjust_ex.call<BOOL>(rect, style, menu, ex);
        static std::atomic<int> s_count{ 0 };
        if (rect != nullptr && from_game(ret) && say(s_count, 12)) {
            spdlog::info("[Window] the game works out a window's frame (AdjustWindowRectEx, style {:#x}/{:#x}) for an inside of {},{} to {},{} ({} x {})", style, ex, in.left, in.top, in.right,
                         in.bottom, in.right - in.left, in.bottom - in.top);
        }
        return ok;
    }
    BOOL WINAPI hk_show(HWND wnd, int how) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (wnd != nullptr && wnd == s_game_window.load(std::memory_order_relaxed) && say(s_count, 8)) {
            spdlog::info("[Window] {} calls ShowWindow({}) on the game's window", from_game(ret) ? "the game" : module_of(ret), how);
        }
        return h_show.call<BOOL>(wnd, how);
    }
    LONG WINAPI hk_change_w(LPCWSTR device, DEVMODEW* mode, HWND wnd, DWORD flags, LPVOID param) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (say(s_count, 8)) {
            spdlog::info("[Window] {} calls ChangeDisplaySettingsExW (flags {:#x}){}", from_game(ret) ? "the game" : module_of(ret), flags,
                         mode != nullptr ? ": " + std::to_string(mode->dmPelsWidth) + " x " + std::to_string(mode->dmPelsHeight) : ": back to the desktop's own mode");
        }
        return h_change_w.call<LONG>(device, mode, wnd, flags, param);
    }
    LONG WINAPI hk_change_a(LPCSTR device, DEVMODEA* mode, HWND wnd, DWORD flags, LPVOID param) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (say(s_count, 8)) {
            spdlog::info("[Window] {} calls ChangeDisplaySettingsExA (flags {:#x}){}", from_game(ret) ? "the game" : module_of(ret), flags,
                         mode != nullptr ? ": " + std::to_string(mode->dmPelsWidth) + " x " + std::to_string(mode->dmPelsHeight) : ": back to the desktop's own mode");
        }
        return h_change_a.call<LONG>(device, mode, wnd, flags, param);
    }
    LONG WINAPI hk_query(UINT32 flags, UINT32* paths, void* path_array, UINT32* modes, void* mode_array, void* topology) {
        void* ret = _ReturnAddress();
        const LONG r = h_query.call<LONG>(flags, paths, path_array, modes, mode_array, topology);
        static std::atomic<int> s_count{ 0 };
        if (from_game(ret) && say(s_count, 4)) {
            spdlog::info("[Window] the game calls QueryDisplayConfig (flags {:#x}): result {}, {} paths, {} modes", flags, r, paths != nullptr ? *paths : 0, modes != nullptr ? *modes : 0);
        }
        return r;
    }
    BOOL WINAPI hk_placement(HWND wnd, WINDOWPLACEMENT* placement) {
        void* ret = _ReturnAddress();
        const BOOL ok = h_placement.call<BOOL>(wnd, placement);
        static std::atomic<int> s_count{ 0 };
        if (ok && placement != nullptr && from_game(ret) && say(s_count, 6)) {
            const RECT& r = placement->rcNormalPosition;
            spdlog::info("[Window] the game asks GetWindowPlacement: shown {}, normal place {},{} to {},{}", placement->showCmd, r.left, r.top, r.right, r.bottom);
        }
        return ok;
    }
    BOOL WINAPI hk_set_placement(HWND wnd, const WINDOWPLACEMENT* placement) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (placement != nullptr && from_game(ret) && say(s_count, 6)) {
            const RECT& r = placement->rcNormalPosition;
            spdlog::info("[Window] the game calls SetWindowPlacement: show {}, normal place {},{} to {},{}", placement->showCmd, r.left, r.top, r.right, r.bottom);
        }
        return h_set_placement.call<BOOL>(wnd, placement);
    }

    safetyhook::InlineHook h_caps{}, h_monitors{}, h_desktop{}, h_devices_a{}, h_devices_w{}, h_from_window{}, h_config_info{}, h_metrics_dpi{};

    int WINAPI hk_caps(HDC dc, int index) {
        void* ret = _ReturnAddress();
        const int real = h_caps.call<int>(dc, index);
        int told = real;
        const bool size_question = index == HORZRES || index == VERTRES || index == DESKTOPHORZRES || index == DESKTOPVERTRES;
        if (size_question) {
            const bool game = from_game(ret);
            if (game && lying()) {
                told = (index == HORZRES || index == DESKTOPHORZRES) ? s_cfg.desk_w : s_cfg.desk_h;
            }
            static std::atomic<int> s_game{ 0 }, s_others{ 0 };
            if (game ? say(s_game, 8) : say(s_others, 6)) {
                spdlog::info("[Window] {} asks GetDeviceCaps({}): {}{}", game ? "the game" : module_of(ret), index, real, told != real ? " (told " + std::to_string(told) + ")" : "");
            }
        }
        return told;
    }
    BOOL WINAPI hk_monitors(HDC dc, LPCRECT clip, MONITORENUMPROC callback, LPARAM data) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (say(s_count, 8)) {
            spdlog::info("[Window] {} calls EnumDisplayMonitors", from_game(ret) ? "the game" : module_of(ret));
        }
        return h_monitors.call<BOOL>(dc, clip, callback, data);
    }
    HWND WINAPI hk_desktop() {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (from_game(ret) && say(s_count, 4)) {
            spdlog::info("[Window] the game calls GetDesktopWindow");
        }
        return h_desktop.call<HWND>();
    }
    BOOL WINAPI hk_devices_w(LPCWSTR device, DWORD number, PDISPLAY_DEVICEW out, DWORD flags) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (from_game(ret) && say(s_count, 4)) {
            spdlog::info("[Window] the game calls EnumDisplayDevicesW (number {})", number);
        }
        return h_devices_w.call<BOOL>(device, number, out, flags);
    }
    BOOL WINAPI hk_devices_a(LPCSTR device, DWORD number, PDISPLAY_DEVICEA out, DWORD flags) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (from_game(ret) && say(s_count, 4)) {
            spdlog::info("[Window] the game calls EnumDisplayDevicesA (number {})", number);
        }
        return h_devices_a.call<BOOL>(device, number, out, flags);
    }
    HMONITOR WINAPI hk_from_window(HWND wnd, DWORD flags) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (from_game(ret) && say(s_count, 4)) {
            spdlog::info("[Window] the game calls MonitorFromWindow");
        }
        return h_from_window.call<HMONITOR>(wnd, flags);
    }
    LONG WINAPI hk_config_info(void* packet) {
        void* ret = _ReturnAddress();
        static std::atomic<int> s_count{ 0 };
        if (say(s_count, 6)) {
            spdlog::info("[Window] {} calls DisplayConfigGetDeviceInfo", from_game(ret) ? "the game" : module_of(ret));
        }
        return h_config_info.call<LONG>(packet);
    }

    template <typename Fn> void hook(safetyhook::InlineHook& into, HMODULE user32, const char* name, Fn* replacement, int& failed) {
        void* target = (void*)GetProcAddress(user32, name);
        if (target == nullptr) {
            ++failed;
            return;
        }
        into = safetyhook::create_inline(target, (void*)replacement);
        if (!into) {
            ++failed;
            spdlog::warn("[Window] could not watch {}", name);
        }
    }
}

// ---- the graphics system's own account of the display (IDXGIOutput) ----
// Found 2 Dec: asked for a window taller than the desktop the game falls back to 1920 x 1080 even
// when the monitor's rectangle is given as larger. What is left is the list of display modes.
namespace {
    safetyhook::InlineHook h_out_desc{}, h_out_modes{}, h_out_modes1{}, h_out_closest{};
    bool s_outputs_watched{ false };

    HRESULT STDMETHODCALLTYPE hk_out_desc(IDXGIOutput* output, DXGI_OUTPUT_DESC* desc) {
        void* ret = _ReturnAddress();
        const HRESULT hr = h_out_desc.call<HRESULT>(output, desc);
        static std::atomic<int> s_game{ 0 }, s_others{ 0 };
        const bool game = from_game(ret);
        if (SUCCEEDED(hr) && desc != nullptr) {
            const RECT r = desc->DesktopCoordinates;
            if (game && lying()) {
                desc->DesktopCoordinates = RECT{ 0, 0, s_cfg.desk_w, s_cfg.desk_h };
            }
            if (game ? say(s_game, 6) : say(s_others, 3)) {
                spdlog::info("[Window] {} asks the graphics system for the display's rectangle: {},{} to {},{}{}", game ? "the game" : module_of(ret), r.left, r.top, r.right, r.bottom,
                             game && lying() ? " (told " + std::to_string(s_cfg.desk_w) + " x " + std::to_string(s_cfg.desk_h) + ")" : "");
            }
        }
        return hr;
    }
    // The largest mode of the list is given the size the game is to believe the display has.
    template <typename Mode> void note_modes(const char* name, void* ret, DXGI_FORMAT format, UINT* count, Mode* modes, HRESULT hr) {
        static std::atomic<int> s_game{ 0 }, s_others{ 0 };
        const bool game = from_game(ret);
        if (FAILED(hr) || count == nullptr) {
            return;
        }
        UINT most_w = 0, most_h = 0, changed = 0;
        if (modes != nullptr) {
            for (UINT i = 0; i < *count; ++i) {
                if ((uint64_t)modes[i].Width * modes[i].Height > (uint64_t)most_w * most_h) {
                    most_w = modes[i].Width;
                    most_h = modes[i].Height;
                }
            }
            if (game && lying() && most_w != 0) {
                for (UINT i = 0; i < *count; ++i) {
                    if (modes[i].Width == most_w && modes[i].Height == most_h) {
                        modes[i].Width = (UINT)s_cfg.desk_w;
                        modes[i].Height = (UINT)s_cfg.desk_h;
                        ++changed;
                    }
                }
            }
        }
        if (game ? say(s_game, 10) : say(s_others, 3)) {
            spdlog::info("[Window] {} asks the graphics system for the list of display modes ({}, format {}): {} modes{}{}", game ? "the game" : module_of(ret), name, (int)format, *count,
                         modes != nullptr ? ", the largest " + std::to_string(most_w) + " x " + std::to_string(most_h) : " (only how many)",
                         changed != 0 ? " (" + std::to_string(changed) + " of them told as " + std::to_string(s_cfg.desk_w) + " x " + std::to_string(s_cfg.desk_h) + ")" : "");
        }
    }
    HRESULT STDMETHODCALLTYPE hk_out_modes(IDXGIOutput* output, DXGI_FORMAT format, UINT flags, UINT* count, DXGI_MODE_DESC* modes) {
        void* ret = _ReturnAddress();
        const HRESULT hr = h_out_modes.call<HRESULT>(output, format, flags, count, modes);
        note_modes("GetDisplayModeList", ret, format, count, modes, hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE hk_out_modes1(IDXGIOutput1* output, DXGI_FORMAT format, UINT flags, UINT* count, DXGI_MODE_DESC1* modes) {
        void* ret = _ReturnAddress();
        const HRESULT hr = h_out_modes1.call<HRESULT>(output, format, flags, count, modes);
        note_modes("GetDisplayModeList1", ret, format, count, modes, hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE hk_out_closest(IDXGIOutput* output, const DXGI_MODE_DESC* wanted, DXGI_MODE_DESC* closest, IUnknown* device) {
        void* ret = _ReturnAddress();
        const HRESULT hr = h_out_closest.call<HRESULT>(output, wanted, closest, device);
        static std::atomic<int> s_count{ 0 };
        if (from_game(ret) && wanted != nullptr && say(s_count, 8)) {
            spdlog::info("[Window] the game asks the graphics system for the display mode closest to {} x {}: {}{}", wanted->Width, wanted->Height,
                         SUCCEEDED(hr) && closest != nullptr ? std::to_string(closest->Width) + " x " + std::to_string(closest->Height) : "refused", "");
        }
        return hr;
    }
}

void windowlab::watch_outputs() {
    if (s_outputs_watched || (!s_cfg.probe && !lying())) {
        return;
    }
    s_outputs_watched = true;
    // Windows' own dxgi.dll (this mod bears the same name in the game's folder).
    wchar_t path[MAX_PATH]{};
    GetSystemDirectoryW(path, MAX_PATH);
    wcscat_s(path, L"\\dxgi.dll");
    HMODULE dxgi = GetModuleHandleW(path);
    if (dxgi == nullptr) {
        dxgi = LoadLibraryW(path);
    }
    const auto create = dxgi != nullptr ? (HRESULT(WINAPI*)(REFIID, void**))GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    IDXGIFactory1* factory = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIOutput* output = nullptr;
    if (create == nullptr || FAILED(create(__uuidof(IDXGIFactory1), (void**)&factory)) || factory == nullptr || FAILED(factory->EnumAdapters(0, &adapter)) || adapter == nullptr ||
        FAILED(adapter->EnumOutputs(0, &output)) || output == nullptr) {
        spdlog::warn("[Window] the graphics system's account of the display could not be watched (no factory, adapter or output)");
    } else {
        void** table = *(void***)output;
        h_out_desc = safetyhook::create_inline(table[7], (void*)&hk_out_desc);
        h_out_modes = safetyhook::create_inline(table[8], (void*)&hk_out_modes);
        h_out_closest = safetyhook::create_inline(table[9], (void*)&hk_out_closest);
        IDXGIOutput1* output1 = nullptr;
        if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1)) && output1 != nullptr) {
            void** table1 = *(void***)output1;
            if (table1[19] != table[8]) {
                h_out_modes1 = safetyhook::create_inline(table1[19], (void*)&hk_out_modes1);
            }
            output1->Release();
        }
        spdlog::info("[Window] watching the graphics system's account of the display: rectangle {}, mode list {}, closest mode {}, mode list (newer) {}", (bool)h_out_desc, (bool)h_out_modes,
                     (bool)h_out_closest, (bool)h_out_modes1);
    }
    if (output != nullptr) {
        output->Release();
    }
    if (adapter != nullptr) {
        adapter->Release();
    }
    if (factory != nullptr) {
        factory->Release();
    }
}

void windowlab::install() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring folder{ exe };
    folder = folder.substr(0, folder.find_last_of(L"\\/"));
    std::string line{};
    {
        // The mod's own setting, read here because the settings as such are loaded later than this.
        // On unless the file says false (3 Dec: on is the default, so also with no file yet).
        s_cfg.sizing = true;
        std::ifstream settings{ folder + L"\\vr_config.txt" };
        while (settings.is_open() && std::getline(settings, line)) {
            if (line.rfind("VR_NativePicture", 0) == 0 && line.find("true") == std::string::npos) {
                s_cfg.sizing = false;
            }
        }
    }
    std::ifstream file{ folder + L"\\vr_window.txt" };
    while (file.is_open() && std::getline(file, line)) {
        std::istringstream words{ line };
        std::string what{};
        words >> what;
        if (what == "probe") {
            s_cfg.probe = true;
        } else if (what == "desktop") {
            words >> s_cfg.desk_w >> s_cfg.desk_h;
        } else if (what == "client") {
            int w = 0, h = 0;
            words >> w >> h;
            s_cfg.client_w = w;
            s_cfg.client_h = h;
            s_cfg.sizing = true;
        }
    }
    if (!s_cfg.probe && !lying() && !s_cfg.sizing) {
        return; // nothing asked for: nothing installed
    }
    // The game's own program: where its code lies in memory.
    const auto base = (uintptr_t)GetModuleHandleW(nullptr);
    const auto* dos = (const IMAGE_DOS_HEADER*)base;
    const auto* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    s_exe_lo = base;
    s_exe_hi = base + nt->OptionalHeader.SizeOfImage;

    HMODULE user32 = LoadLibraryW(L"user32.dll");
    int failed = 0;
    hook(h_metrics, user32, "GetSystemMetrics", &hk_metrics, failed);
    hook(h_monitor_a, user32, "GetMonitorInfoA", &hk_monitor_a, failed);
    hook(h_monitor_w, user32, "GetMonitorInfoW", &hk_monitor_w, failed);
    hook(h_enum_a, user32, "EnumDisplaySettingsA", &hk_enum_a, failed);
    hook(h_enum_w, user32, "EnumDisplaySettingsW", &hk_enum_w, failed);
    hook(h_enum_ex_a, user32, "EnumDisplaySettingsExA", &hk_enum_ex_a, failed);
    hook(h_enum_ex_w, user32, "EnumDisplaySettingsExW", &hk_enum_ex_w, failed);
    hook(h_spi_a, user32, "SystemParametersInfoA", &hk_spi_a, failed);
    hook(h_spi_w, user32, "SystemParametersInfoW", &hk_spi_w, failed);
    hook(h_window_rect, user32, "GetWindowRect", &hk_window_rect, failed);
    hook(h_client_rect, user32, "GetClientRect", &hk_client_rect, failed);
    hook(h_create_a, user32, "CreateWindowExA", &hk_create_a, failed);
    hook(h_create_w, user32, "CreateWindowExW", &hk_create_w, failed);
    hook(h_set_pos, user32, "SetWindowPos", &hk_set_pos, failed);
    hook(h_move, user32, "MoveWindow", &hk_move, failed);
    hook(h_adjust, user32, "AdjustWindowRect", &hk_adjust, failed);
    hook(h_adjust_ex, user32, "AdjustWindowRectEx", &hk_adjust_ex, failed);
    hook(h_show, user32, "ShowWindow", &hk_show, failed);
    hook(h_change_a, user32, "ChangeDisplaySettingsExA", &hk_change_a, failed);
    hook(h_change_w, user32, "ChangeDisplaySettingsExW", &hk_change_w, failed);
    hook(h_query, user32, "QueryDisplayConfig", &hk_query, failed);
    hook(h_placement, user32, "GetWindowPlacement", &hk_placement, failed);
    hook(h_set_placement, user32, "SetWindowPlacement", &hk_set_placement, failed);
    hook(h_monitors, user32, "EnumDisplayMonitors", &hk_monitors, failed);
    hook(h_desktop, user32, "GetDesktopWindow", &hk_desktop, failed);
    hook(h_devices_a, user32, "EnumDisplayDevicesA", &hk_devices_a, failed);
    hook(h_devices_w, user32, "EnumDisplayDevicesW", &hk_devices_w, failed);
    hook(h_from_window, user32, "MonitorFromWindow", &hk_from_window, failed);
    hook(h_config_info, user32, "DisplayConfigGetDeviceInfo", &hk_config_info, failed);
    hook(h_caps, LoadLibraryW(L"gdi32.dll"), "GetDeviceCaps", &hk_caps, failed);
    spdlog::info("[Window] {}{}{}{}; watching 30 of Windows' window and display calls ({} could not be watched); the game's own code lies at {:x} to {:x}",
                 s_cfg.sizing ? "the size of the game's window is the mod's to set" : "the game's window is left alone", s_cfg.probe ? ", probe" : "",
                 lying() ? ", the game is told the desktop is " + std::to_string(s_cfg.desk_w) + " x " + std::to_string(s_cfg.desk_h) : "",
                 s_cfg.client_w > 0 ? ", the window's inside is to be " + std::to_string(s_cfg.client_w.load()) + " x " + std::to_string(s_cfg.client_h.load()) : "", failed, s_exe_lo,
                 s_exe_hi);
}

bool windowlab::sizing() {
    return s_cfg.sizing;
}

void windowlab::want_client(int width, int height) {
    if (!s_cfg.sizing || width < 640 || height < 480) {
        return;
    }
    if (s_cfg.client_w.exchange(width) == width && s_cfg.client_h.exchange(height) == height) {
        return;
    }
    s_cfg.client_h = height;
    spdlog::info("[Window] the inside of the game's window is to be {} x {}", width, height);
    if (const HWND wnd = s_game_window.load(std::memory_order_relaxed); wnd != nullptr) {
        PostMessageW(wnd, k_resize_message, 0, 0); // (done on the window's own thread)
    }
}

void windowlab::picture_is(int width, int height) {
    const int want_w = s_cfg.client_w.load(), want_h = s_cfg.client_h.load();
    const HWND wnd = s_game_window.load(std::memory_order_relaxed);
    if (!s_cfg.sizing || want_w <= 0 || want_h <= 0 || wnd == nullptr || width <= 0 || height <= 0) {
        return;
    }
    if (width == want_w && height == want_h) {
        s_off_since = 0;
        if (s_nudges.exchange(0) > 0) {
            spdlog::info("[Window] the game's picture is {} x {} again, the size asked for", width, height);
        }
        return;
    }
    // Not the wanted size. A resize may be on its way (at start-up, or one of ours): only once it
    // has stayed so for a second and a half, and then at most three times in a row.
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG since = s_off_since.load();
    if (since == 0 || IsIconic(wnd)) {
        s_off_since = now;
        return;
    }
    if (now - since < 1500) {
        return;
    }
    s_off_since = now;
    const int tried = s_nudges.fetch_add(1);
    if (tried >= 3) {
        s_nudges = 4;
        if (tried == 3) {
            spdlog::warn("[Window] the game's picture stays {} x {} although its window was sized three times for {} x {}: LEFT AS IT IS (leaving and starting the game "
                         "puts it right)",
                         width, height, want_w, want_h);
        }
        return;
    }
    PostMessageW(wnd, k_nudge_message, (WPARAM)width, (LPARAM)height); // (done on the window's own thread)
}
