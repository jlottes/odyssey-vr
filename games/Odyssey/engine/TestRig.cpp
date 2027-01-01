#include "TestRig.h"
#include "HudCalibration.h"

#include <Framework.hpp>
#include <ModConfig.h>
#include <mods/VR.hpp>
#include <hooks/SceneGrab.hpp>
#include <hooks/SceneTwin.hpp>
#include <hooks/FrameLog.hpp>
#include <hooks/CloudRecord.hpp>
#include "ReticleDetector.h"
#include "ReadWatch.h"
#include "AimMiddle.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

namespace {
    struct Command {
        std::string op{};
        std::string text{};
        float       a{ 0.0f };
        float       b{ 0.0f };
        float       d{ 0.0f };
        int         n{ 0 };
    };

    bool                 s_checked_mode{ false };
    bool                 s_enabled{ false };
    std::string          s_last_go{};
    bool                 s_go_initialized{ false };
    std::vector<Command> s_script{};
    size_t               s_pc{ 0 };
    bool                 s_running{ false };
    int                  s_wait{ 0 };
    int                  s_mouse_left{ 0 };
    int                  s_mouse_dx{ 0 };
    int                  s_mouse_dy{ 0 };
    float                s_yaw{ 0.0f };
    float                s_pitch{ 0.0f };

    std::filesystem::path game_dir()
    {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        return std::filesystem::path{ exe }.parent_path();
    }

    std::string read_file(const std::filesystem::path& path)
    {
        std::ifstream f{ path, std::ios::binary };
        if (!f) {
            return {};
        }
        std::stringstream ss{};
        ss << f.rdbuf();
        return ss.str();
    }

    void load_script()
    {
        s_script.clear();
        std::istringstream in{ read_file(game_dir() / "vr_rig.txt") };
        std::string        line{};
        while (std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line.empty() || line[0] == '#') {
                continue;
            }
            std::istringstream ls{ line };
            Command            c{};
            ls >> c.op;
            if (c.op == "wait") {
                ls >> c.n;
            } else if (c.op == "yaw" || c.op == "pitch") {
                ls >> c.a;
            } else if (c.op == "lean") {
                ls >> c.a >> c.b >> c.d; // lean <right> <up> <back>: the simulated head's place, metres
            } else if (c.op == "closer") {
                ls >> c.a; // closer <metres>: "View closer to the character", for this run only
            } else if (c.op == "mode" || c.op == "timing" || c.op == "profile" || c.op == "twin" || c.op == "one_eye" || c.op == "fill" || c.op == "fogboth" || c.op == "aim" || c.op == "corners") {
                ls >> c.n; // (one_eye 1: the simulated headset's view as wide as one eye's, for measuring; see VR::sim_headset)
            } else if (c.op == "set") {
                ls >> c.text >> c.n; // set <name in vr_config.txt> <0 or 1>
            } else if (c.op == "mouse") {
                ls >> c.a >> c.b >> c.n;
            } else if (c.op == "watch") {
                // watch <seconds> <offset in hex> [...]: which code reads these places of the main camera (ReadWatch.h)
                std::getline(ls, c.text);
            } else if (c.op == "lmb") {
                ls >> c.n; // the left mouse button: 1 down, 0 up (an arrow is drawn and let go)
            } else if (c.op == "rmb") {
                ls >> c.n; // the right mouse button: 1 down, 0 up (the bow is aimed while it is held)
            } else if (c.op == "scan") {
                ls >> c.a >> c.n; // a key by its scan code: 1 down, 0 up (47 is V: the eagle)
            } else if (c.op == "pointer") {
                ls >> c.a >> c.b; // pointer <x> <y>: Windows' mouse pointer to that place of the game's picture
            } else if (c.op == "probe") {
                // probe ref: the HUD panel's picture as it is now is the reference;
                // probe: where the panel's picture differs from the reference, to the log
                // (what the game lights up under the pointer: scenetwin::probe_ui_panel);
                // probe save: that, and the picture as it is shown to vr_capture\hud_probe<n>_*
                ls >> c.text;
            } else if (c.op == "gain") {
                // gain <across> <down>: where the mod draws the mouse pointer on the HUD's panel, in
                // thousandths (VR::HudWall::pointer_gain); gain 0 0: by the rule again
                ls >> c.a >> c.b;
            } else if (c.op == "hud") {
                // hud <width> <size>: the HUD's size settings, in thousandths (798 558 are the author's),
                // for this run only: nothing is saved; hud 0 0 puts back what they were
                ls >> c.a >> c.b;
            } else if (c.op == "aimread") {
                // aimread <0|1|2>: how the aiming dot's detector reads pixels back (ReticleDetector::set_reading)
                ls >> c.a;
            } else if (c.op == "patch") {
                // (no argument) the reticle detector writes the patch it looks at next
            } else if (c.op == "both") {
                // (no argument) both eyes' pictures of one frame, whole: the menu's "Save both eyes' pictures for study";
                // both light: only the comparison's lines in the log, nothing kept in vr_capture
                ls >> c.text;
            } else if (c.op == "clouds") {
                // clouds <number>: what the clouds' compute steps are given in the next two frames
                // (vr_capture\\clouds_<number>.*; every "both" keeps it too)
                ls >> c.n;
            } else if (c.op == "steps") {
                // (no argument) record the drawing steps of two frames: vr_capture\\frame_steps_<n>.txt
            } else if (c.op == "lowmem") {
                // lowmem <megabytes>: the PC counts as nearly out of memory below that much left
                // (0: the real limit again): to see the warning in the log and in the menu
                ls >> c.n;
            } else if (c.op == "crash") {
                // (no argument) the game is made to crash here, on purpose (a read of address 0 in
                // the mod's own code): to see what the crash handler leaves in the log and whether
                // vrframework_crash.dmp is written. The game closes.
            } else if (c.op == "shot" || c.op == "log") {
                std::getline(ls, c.text);
                while (!c.text.empty() && c.text.front() == ' ') {
                    c.text.erase(c.text.begin());
                }
            } else {
                spdlog::info("[Rig] unknown command: {}", line);
                continue;
            }
            s_script.push_back(c);
        }
        spdlog::info("[Rig] loaded {} commands", s_script.size());
    }
}

bool TestRig::enabled()
{
    return s_enabled;
}

void TestRig::on_engine_frame(uint32_t engine_frame)
{
    static auto vr = VR::get();

    if (!s_checked_mode) {
        s_checked_mode = true;
        const auto mode = read_file(game_dir() / "vr_rig_mode.txt");
        s_enabled       = mode.rfind("on", 0) == 0;
        if (s_enabled) {
            // "on": the Quest 3's figures; "on rift": the Rift CV1's; "on W H": the Quest 3's with
            // W x H as the picture size it suggests for one eye.
            const bool rift = mode.find("rift") != std::string::npos;
            int w = 0, h = 0;
            if (!rift && sscanf_s(mode.c_str() + 2, "%d %d", &w, &h) != 2) {
                w = h = 0;
            }
            if (w < 256 || h < 256 || w > 8192 || h > 8192) {
                w = h = 0;
            }
            if (w > 0) {
                spdlog::info("[Rig] test rig enabled: simulated headset on (the Quest 3's field of view, suggesting {} x {} an eye)", w, h);
            } else {
                spdlog::info("[Rig] test rig enabled: simulated headset on ({})", rift ? "the Rift CV1's figures" : "the Quest 3's figures");
            }
            vr->set_simulated(true, rift, w, h);
        }
    }

    if (!s_enabled) {
        return;
    }

    // Poll the trigger file about once a second.
    if (!s_running && engine_frame % 30 == 0) {
        const auto go = read_file(game_dir() / "vr_rig_go.txt");
        if (!s_go_initialized) {
            s_go_initialized = true;
            s_last_go        = go;
        } else if (go != s_last_go && !go.empty()) {
            s_last_go = go;
            load_script();
            s_pc      = 0;
            s_wait    = 0;
            s_running = !s_script.empty();
            spdlog::info("[Rig] script started at engine frame {}", engine_frame);
        }
    }

    if (s_mouse_left > 0) {
        --s_mouse_left;
        INPUT input{};
        input.type       = INPUT_MOUSE;
        input.mi.dx      = s_mouse_dx;
        input.mi.dy      = s_mouse_dy;
        input.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &input, sizeof(input));
    }

    if (!s_running) {
        return;
    }

    if (s_wait > 0) {
        --s_wait;
        return;
    }
    if (s_mouse_left > 0 || HudCalibration::named_capture_pending() || scenetwin::ui_probe_pending()) {
        return;
    }

    // Run commands until one needs time.
    while (s_pc < s_script.size()) {
        const auto& c = s_script[s_pc++];
        if (c.op == "wait") {
            s_wait = c.n;
            return;
        }
        if (c.op == "yaw") {
            s_yaw = c.a;
            vr->set_sim_orientation(s_yaw, s_pitch);
        } else if (c.op == "pitch") {
            s_pitch = c.a;
            vr->set_sim_orientation(s_yaw, s_pitch);
        } else if (c.op == "lean") {
            vr->set_sim_position(c.a, c.b, c.d);
            spdlog::info("[Rig] head {} m to the right, {} up, {} back (engine frame {})", c.a, c.b, c.d, engine_frame);
        } else if (c.op == "closer") {
            ModSettings::g_mod_settings.cameraCloser = c.a;
            spdlog::info("[Rig] view closer by {} m (engine frame {})", c.a, engine_frame);
        } else if (c.op == "mode") {
            ModSettings::g_mod_settings.cameraSyncMode = c.n;
            spdlog::info("[Rig] camera sync mode {} (engine frame {})", c.n, engine_frame);
        } else if (c.op == "mouse") {
            s_mouse_dx   = (int)c.a;
            s_mouse_dy   = (int)c.b;
            s_mouse_left = c.n;
            return;
        } else if (c.op == "shot") {
            spdlog::info("[Rig] shot {} (engine frame {}, yaw {}, pitch {}, mode {})", c.text, engine_frame, s_yaw, s_pitch,
                         ModSettings::g_mod_settings.cameraSyncMode);
            HudCalibration::request_named_capture(c.text.c_str());
            return;
        } else if (c.op == "timing") {
            // "Measure where the graphics card's time goes", without the menu.
            scenegrab::set_timing(c.n != 0);
            spdlog::info("[Rig] timing {} (engine frame {})", c.n != 0 ? "on" : "off", engine_frame);
        } else if (c.op == "watch") {
            std::istringstream in{ c.text };
            float              seconds = 1.0f;
            uint32_t           places[4]{};
            int                count = 0;
            in >> seconds >> std::hex;
            while (count < 4 && in >> places[count]) {
                ++count;
            }
            ReadWatch::start(seconds, places, count);
        } else if (c.op == "lmb") {
            INPUT input{};
            input.type       = INPUT_MOUSE;
            input.mi.dwFlags = c.n != 0 ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            SendInput(1, &input, sizeof(input));
            spdlog::info("[Rig] left mouse button {} (engine frame {})", c.n != 0 ? "down" : "up", engine_frame);
        } else if (c.op == "rmb") {
            INPUT input{};
            input.type       = INPUT_MOUSE;
            input.mi.dwFlags = c.n != 0 ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            SendInput(1, &input, sizeof(input));
            spdlog::info("[Rig] right mouse button {} (engine frame {})", c.n != 0 ? "down" : "up", engine_frame);
        } else if (c.op == "scan") {
            INPUT input{};
            input.type       = INPUT_KEYBOARD;
            input.ki.wScan   = (WORD)c.a;
            input.ki.dwFlags = KEYEVENTF_SCANCODE | (c.n != 0 ? 0 : KEYEVENTF_KEYUP);
            SendInput(1, &input, sizeof(input));
            spdlog::info("[Rig] key with scan code {} {} (engine frame {})", (int)c.a, c.n != 0 ? "down" : "up", engine_frame);
        } else if (c.op == "pointer") {
            // Put there, then moved one step and back, as a hand would: the game hears of a
            // pointer that was only put somewhere through the position alone.
            POINT at{ (LONG)c.a, (LONG)c.b };
            ClientToScreen(g_framework->get_window(), &at);
            SetCursorPos(at.x, at.y);
            INPUT wiggle[2]{};
            wiggle[0].type       = INPUT_MOUSE;
            wiggle[0].mi.dx      = 1;
            wiggle[0].mi.dwFlags = MOUSEEVENTF_MOVE;
            wiggle[1]            = wiggle[0];
            wiggle[1].mi.dx      = -1;
            SendInput(2, wiggle, sizeof(INPUT));
        } else if (c.op == "probe") {
            static int s_probes = 0;
            POINT      at{};
            GetCursorPos(&at);
            ScreenToClient(g_framework->get_window(), &at);
            const bool reference = c.text == "ref";
            spdlog::info("[Rig] probe {} asked{}: Windows' pointer is at {}, {} of the game's picture (engine frame {})", ++s_probes, reference ? " (the reference)" : "",
                         at.x, at.y, engine_frame);
            scenetwin::probe_ui_panel(reference, s_probes, c.text == "save");
            return;
        } else if (c.op == "gain") {
            ModSettings::g_mod_settings.hudPointerGainTest[0] = c.a / 1000.0f;
            ModSettings::g_mod_settings.hudPointerGainTest[1] = c.b / 1000.0f;
            spdlog::info("[Rig] the pointer on the HUD's panel is drawn {:.3f} times as far across and {:.3f} times as far down from the middle (0: by the rule) (engine frame {})",
                         c.a / 1000.0f, c.b / 1000.0f, engine_frame);
        } else if (c.op == "hud") {
            static float s_was[2]{ -1.0f, -1.0f };
            auto&        m = ModSettings::g_mod_settings;
            if (s_was[0] < 0.0f) {
                s_was[0] = m.hudScaleX;
                s_was[1] = m.hudScaleY;
            }
            m.hudScaleX = c.a > 0.0f ? c.a / 1000.0f : s_was[0];
            m.hudScaleY = c.b > 0.0f ? c.b / 1000.0f : s_was[1];
            spdlog::info("[Rig] the HUD's size settings are {:.3f} wide, {:.3f} high for now (engine frame {})", m.hudScaleX, m.hudScaleY, engine_frame);
        } else if (c.op == "aimread") {
            ReticleDetector::set_reading((int)c.a);
            spdlog::info("[Rig] the aiming dot's detector reads pixels back: {} (engine frame {})",
                         (int)c.a == 1 ? "on every second frame, at once (as until 26 Dec)" : (int)c.a == 2 ? "not at all" : "every frame, the patch copied a frame earlier",
                         engine_frame);
        } else if (c.op == "patch") {
            ReticleDetector::request_dump();
        } else if (c.op == "both") {
            scenetwin::request_compare(c.text == "light");
            spdlog::info("[Rig] both eyes' pictures asked for{} (engine frame {})", c.text == "light" ? " (the light comparison: the log only)" : "", engine_frame);
        } else if (c.op == "lowmem") {
            scenetwin::set_memory_low_for_test((unsigned)(c.n > 0 ? c.n : 0));
            spdlog::info("[Rig] the PC counts as nearly out of memory below {} MB left (0: the real limit) (engine frame {})", c.n, engine_frame);
        } else if (c.op == "crash") {
            spdlog::critical("[Rig] crashing the game on purpose now (engine frame {}): the lines after this are the crash handler's", engine_frame);
            spdlog::default_logger()->flush();
            volatile int* nowhere = nullptr;
            *nowhere = 1;
        } else if (c.op == "clouds") {
            cloudrecord::request(c.n);
            spdlog::info("[Rig] clouds: record {} asked for (engine frame {})", c.n, engine_frame);
        } else if (c.op == "steps") {
            framelog::arm();
            spdlog::info("[Rig] recording the drawing steps of two frames (engine frame {})", engine_frame);
        } else if (c.op == "twin") {
            // The desktop window shows the other eye's picture (with the simulated headset it shows
            // the game's own eye otherwise, whatever VR_WindowRightEye says).
            scenetwin::set_show_twin(c.n != 0);
            spdlog::info("[Rig] the window shows the {} eye (engine frame {})", c.n != 0 ? "other" : "game's own", engine_frame);
        } else if (c.op == "fill") {
            // With VR_TrimColumns on: is the strip of the game's eye's distances put right for the shared fog?
            scenetwin::set_fill_depths(c.n != 0);
            spdlog::info("[Rig] the distances in the strip: {} (engine frame {})", c.n != 0 ? "put right for the shared fog" : "left as they are", engine_frame);
        } else if (c.op == "fogboth") {
            // With VR_FogOnce on: is the shared fog worked out as far as either eye sees?
            scenetwin::set_fog_both_eyes(c.n != 0);
            spdlog::info("[Rig] the shared fog reaches as far as {} (engine frame {})", c.n != 0 ? "either eye sees" : "the game's own eye sees", engine_frame);
        } else if (c.op == "aim") {
            AimMiddle::set_on(c.n != 0); // with VR_TrimRows on: what is aimed at, counted from straight ahead (AimMiddle.h)?
            spdlog::info("[Rig] what is aimed at is counted from {} (engine frame {})", c.n != 0 ? "straight ahead" : "the picture's middle, as the game has it", engine_frame);
        } else if (c.op == "corners") {
            scenetwin::set_corners_how(c.n); // with VR_LeaveOutCorners on: how much of it is done (SceneTwin.hpp)
            spdlog::info("[Rig] corners {} (engine frame {})", c.n, engine_frame);
        } else if (c.op == "one_eye") {
            vr->set_sim_one_eye(c.n != 0);
            spdlog::info("[Rig] the view is as wide as {} (engine frame {})", c.n != 0 ? "one eye's" : "both eyes' together", engine_frame);
        } else if (c.op == "profile") {
            scenetwin::set_profile(c.n != 0);
            spdlog::info("[Rig] profile {} (engine frame {})", c.n != 0 ? "on" : "off", engine_frame);
        } else if (c.op == "set") {
            const bool known = vr->rig_set(c.text, c.n);
            spdlog::info("[Rig] set {} = {}{} (engine frame {})", c.text, c.n, known ? "" : ": NO SUCH SETTING", engine_frame);
        } else if (c.op == "log") {
            spdlog::info("[Rig] {} (engine frame {})", c.text, engine_frame);
        }
    }

    s_running = false;
    spdlog::info("[Rig] script finished at engine frame {}", engine_frame);
}
