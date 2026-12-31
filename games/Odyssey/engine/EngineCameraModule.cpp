#include "EngineCameraModule.h"
#include "GameCamera.h"
#include "HudCalibration.h"
#include "ReticleDetector.h"
#include "ReadWatch.h"
#include "TestRig.h"
#include "memory/offsets.h"
#include <ModConfig.h>
#include <mods/VR.hpp>
#include <hooks/SceneTwin.hpp>
#include <safetyhook/easy.hpp>
#include <sdk/AnvilEngine.h>
#include <utility/ScopeProfiler.h>

#include "ModSettings.h"

#include <algorithm>
#include <atomic>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>
#include <mutex>
#include <unordered_map>

#include "Framework.hpp"

namespace sdk {
    struct Viewport {
        float left;
        float top;
        float right;
        float bottom;
    };

}

namespace {
    std::atomic<uint32_t> s_main_camera_frame{ 0 }; // the engine frame in which the main camera's projection was last worked out
    std::atomic<uint32_t> s_main_view_frame{ 0 };   // the engine frame in which the main view's matrices were last built (onCalcMvp)
    // The game draws next to nothing: it plays a video in place of a scene (EngineCameraModule::NothingDrawn).
    std::atomic<bool> s_nothing_drawn{ false };
    // The game's dialogs and in-engine cut-scenes on the flat screen (EngineCameraModule::SceneOnScreen):
    // the game has its black bars up; and what was decided for this engine frame.
    std::atomic<bool> s_bars_up{ false };
    std::atomic<bool> s_scene_flat{ false };
    // For the record of what the game's cameras do in a frame (see MainCameraMissing): projections
    // worked out, those of the main camera, views' matrices built, those of the main view.
    std::atomic<uint32_t> s_census[4]{};
    // And each of those cameras, for the same record (13 Dec: outside the Animus the game's
    // camera is none the mod takes for the main one, and the log did not say what it is).
    struct CameraNote {
        bool      view{ false }; // a view's matrices built (else: a projection worked out)
        float     near_plane{ 0.0f }, far_plane{ 0.0f }, angle{ 0.0f }, shape{ 0.0f };
        float     width{ 0.0f }, height{ 0.0f }; // (a view: the picture it is for)
        uintptr_t camera{ 0 };
    };
    std::mutex              s_camera_notes_mtx{};
    std::vector<CameraNote> s_camera_notes{};

    // ---- which camera is the world's -----------------------------------------------------------
    // The mod has always told the game's main camera by how far it sees: more than 1,201 m (in
    // the Animus 40,000). The cameras of the title, of the scene shown while a save loads, and of
    // odds and ends see 1,200 m or less and are left alone.
    // 13 Dec: "made it to a section of the game outside the animus. but the mod registers
    // it as flat." The record at that place: the present day's world is drawn with the same camera
    // object as the title and the loading scene, far 1200.0 (`the main camera has been missing for
    // 3660 frames with no menu up; 3712 drawing calls in the last frame shown ...; the cameras of
    // the last frame: [projection: near 0.100, far 1200.0, angle 0.7854, shape 1.600] [projection:
    // near 0.100, far 1200.0, angle 1.2767, shape 1.600] [view: camera ..., far 1200.0, ...]`).
    // What tells it from the loading scene (the same camera, 320 to 384 drawing calls a frame)
    // and the title (64 to 384) is that the game draws a world: thousands of calls.
    // The first rule (13 Dec, morning) asked for at least 1,500 drawing calls in every frame. In
    // the headset it did not hold: the author, the same evening, "it partially works, but is not very
    // stable. as i move around and interact, it glitches between flat and VR, with some strange
    // in-between states too". The log: 14 times in 2.5 minutes `no longer (1472 drawing calls ...)`
    // (1,472, 1,408, 1,280, 1,216, 1,088, 1,024, 768), and while flat 512 to 1,600 a frame with
    // the camera's angle at 0.24 to 1.28 rad: the room draws as few as 512 calls where one looks
    // at a wall or a screen. The loading scene draws 320 to 448 (three loads on record), always
    // with an angle of 0.8357 once it has settled (18 logs); the title 0 to 384.
    // So the rule now has two sides and holds what it has in between:
    //  - a frame speaks FOR a world when a view was built with the 1,200 m camera, no camera saw
    //    further, the game issued at least 512 drawing calls, and it is not the loading scene's
    //    angle with fewer than 1,500;
    //  - a frame speaks AGAINST when there is no such view, a camera saw further, the game issued
    //    fewer than 256 calls (nothing drawn: the title, a video, a black screen), or it is the
    //    loading scene's angle with fewer than 1,500;
    //  - 256 to 511 calls at another angle says nothing, and neither does any frame with a menu
    //    up (the picture is on the flat screen then anyway).
    // Thirty frames running FOR turn it on, eight running AGAINST turn it off, and then the main
    // camera counts as missing at once, so that the loading scene is not shown as an eye's
    // picture for eight frames more. The log says each change with its reason, and every 3,000
    // frames it is on, the fewest calls there were.
    // (Menus and the thirty frames, from the run `modern3`: the scene behind the title's menus
    // is drawn with 384 to 575 calls at an angle of 0.7854, and with eight frames it was taken
    // for a world there; when a save was chosen the menu went and 23 frames of the load were
    // shown as eyes' pictures. Between the menu's going and the load's first frame with next to
    // nothing drawn lie about 15 frames.)
    std::atomic<bool> s_near_world{ false };
    bool world_camera(float far_plane)
    {
        return far_plane > 1201.f || (far_plane > 1199.5f && far_plane < 1200.5f && s_near_world.load(std::memory_order_relaxed));
    }
    // (Once a frame, with the cameras of the frame before.)
    void judge_near_world(const std::vector<CameraNote>& notes, uint32_t frame, bool menu)
    {
        static uint32_t s_for = 0, s_against = 0, s_lines = 0;
        static uint32_t s_on_frames = 0, s_fewest = 0xFFFFFFFF, s_silent = 0;
        if (menu) {
            return; // (says nothing: what was, stays)
        }
        bool  view = false, farther = false;
        float angle = 0.0f;
        for (const auto& n : notes) {
            if (n.view && n.far_plane > 1199.5f && n.far_plane < 1200.5f && n.width >= 600.0f) {
                view  = true;
                angle = n.angle;
            }
            farther |= n.far_plane > 1201.f;
        }
        const unsigned draws   = scenetwin::game_draws_last_frame();
        const bool     loading = std::fabs(angle - 0.8357f) < 0.002f && draws < 1500;
        const char*    against = !view ? "no view was built with that camera" : farther ? "a camera sees further" : draws < 256 ? "next to nothing is drawn"
                                                                                  : loading ? "the angle is the loading scene's" : nullptr;
        const bool speaks_for = against == nullptr && draws >= 512;
        s_for     = speaks_for ? s_for + 1 : 0;
        s_against = against != nullptr ? s_against + 1 : 0;
        const bool was = s_near_world.load(std::memory_order_relaxed);
        const bool on  = was ? s_against < 8 : s_for >= 30;
        if (on != was) {
            s_near_world.store(on, std::memory_order_relaxed);
            if (!on && !farther) {
                // (No camera of the world's any more: flat from this frame on.)
                s_main_camera_frame.store(frame - 9, std::memory_order_relaxed);
            }
            if (s_lines < 60) {
                ++s_lines;
                spdlog::info("[ACOdyssey] a world drawn with the camera that sees 1,200 m (outside the Animus): {} ({} drawing calls in the last frame shown, the view's angle "
                             "{:.4f}; engine frame {})",
                             on ? "it is taken for the main camera after 30 frames that speak for it" : fmt::format("no longer, after 8 frames in which {}", against), draws, angle,
                             frame);
            }
        }
        if (on) {
            s_fewest = std::min(s_fewest, (uint32_t)draws);
            s_silent += against == nullptr && !speaks_for ? 1 : 0;
            if (++s_on_frames >= 3000) {
                spdlog::info("[ACOdyssey] the world outside the Animus, the last 3000 frames it was shown: the fewest drawing calls in a frame {}, frames with 256 to 511 (they "
                             "say nothing) {}, the view's angle now {:.4f}",
                             s_fewest, s_silent, angle);
                s_on_frames = 0;
                s_fewest    = 0xFFFFFFFF;
                s_silent    = 0;
            }
        }
    }
    void note_camera(const CameraNote& note)
    {
        std::scoped_lock _{ s_camera_notes_mtx };
        if (s_camera_notes.size() < 16) {
            s_camera_notes.push_back(note);
        }
    }
    std::string camera_notes_text(const std::vector<CameraNote>& notes)
    {
        std::string text{};
        for (const auto& n : notes) {
            text += n.view ? fmt::format(" [view: camera {:x}, near {:.3f}, far {:.1f}, angle {:.4f}, shape {:.3f}, picture {:.0f} x {:.0f}]", n.camera, n.near_plane, n.far_plane, n.angle,
                                         n.shape, n.width, n.height)
                           : fmt::format(" [projection: near {:.3f}, far {:.1f}, angle {:.4f}, shape {:.3f}]", n.near_plane, n.far_plane, n.angle, n.shape);
        }
        return text.empty() ? " none" : text;
    }

    bool isShowingUi()
    {
        static auto g_current_ui = (uintptr_t**)memory::g_current_ui_pointer_addr();
        static auto g_hud_ui = (uintptr_t*)memory::g_hud_overlay_pointer();
        if (g_current_ui == nullptr || g_hud_ui == nullptr) {
            return false; // (not found in this version of the game: memory::missing())
        }
        return *g_current_ui != g_hud_ui;
    }

    // No main camera for a few frames: the scene the game shows while a save loads (see
    // EngineCameraModule::MainCameraMissing, which also says so in the log).
    bool main_camera_missing()
    {
        static auto vr = VR::get();
        return (uint32_t)(vr->m_engine_frame_count - s_main_camera_frame.load(std::memory_order_relaxed)) > 8;
    }

    // A video the game plays in place of a scene is what puts the picture on the flat screen: no
    // menu is up and the main camera is being worked out (the game goes on doing that under a
    // video). The flat screen then shows the band the game gives the video, not the game's menu
    // picture.
    bool video_only()
    {
        return s_nothing_drawn.load(std::memory_order_relaxed) && ModSettings::g_mod_settings.anchoredMenus && !isShowingUi() && !main_camera_missing();
    }

    // The head is not to move the game's cameras: a menu is up, or the loading scene is shown on
    // the flat screen. (1 Dec, after the loading scene went flat: "the camera still moved
    // during it. so the same weirdness was there, just on the flat screen. when not playing in VR,
    // the loading screen has a completely static camera." Every place that gives a camera the
    // head's turning asked only whether a menu was up.)
    bool head_off()
    {
        return isShowingUi() || s_scene_flat.load(std::memory_order_relaxed) || (ModSettings::g_mod_settings.anchoredMenus && main_camera_missing());
    }

    // A dialog or cut-scene is what the flat screen shows: no menu over it, no loading scene. The
    // screen then shows the band between the game's black bars.
    bool scene_only()
    {
        return s_scene_flat.load(std::memory_order_relaxed) && !isShowingUi() && !main_camera_missing();
    }


    const glm::mat4 Y_UP_TO_Z_UP_BASIS(1.0f, 0.0f, 0.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, -1.0f, 0.0f, 0.0f,
                                      0.0f, 0.0f, 0.0f, 1.0f);

    const glm::mat4 INV_UP_TO_Z_UP_BASIS = glm::inverse(Y_UP_TO_Z_UP_BASIS);

    float roundUp(float val) {
        return (float)((int)(((int)val + 1) & 0xFFFFFFFE));
    }
}


bool EngineCameraModule::IsShowingUi()
{
    return isShowingUi();
}

void EngineCameraModule::InstallHooks()
{
    spdlog::info("Installing EngineCameraModule hooks");
    //
    // (An address of 0: the place was not found in this version of the game. No hook is tried.)
    auto onCalcProjectionFN = memory::calc_projection_fn_addr();
    if (onCalcProjectionFN != 0) {
        m_onCalcProjectionHook = safetyhook::create_inline((void*)onCalcProjectionFN, (void*)&EngineCameraModule::onCalcProjection);
    }
    if (!m_onCalcProjectionHook) {
        spdlog::error("Failed to hook m_onCalcProjection");
    }
    auto onCalcMvpFN = memory::on_calc_mvp_fn_addr();
    if (onCalcMvpFN != 0) {
        m_onCalcMvpHook = safetyhook::create_inline((void*)onCalcMvpFN, (void*)&EngineCameraModule::onCalcMvp);
    }
    if (!m_onCalcMvpHook) {
        spdlog::error("Failed to hook m_onCalcMvp");
    }

    auto onCameraGetForwardHookFn = memory::camera_node_get_forward_addr();
    if (onCameraGetForwardHookFn != 0) {
        m_onCameraGetForwardHook = safetyhook::create_inline((void*)onCameraGetForwardHookFn, (void*)&EngineCameraModule::onCameraGetForwardHook);
    }
    if (!m_onCameraGetForwardHook) {
        spdlog::error("Failed to hook m_onCameraGetForwardHook");
    }

    auto calcUIViewportFn  = memory::calc_ui_viewport_addr();
    if (calcUIViewportFn != 0 && memory::g_ui_viewport_addr() != 0) {
        m_onCalcUIViewportHook = safetyhook::create_inline((void*)calcUIViewportFn, (void*)&EngineCameraModule::onCalcUIViewportHook);
    }
    if (!m_onCalcUIViewportHook) {
        spdlog::error("Failed to hook m_onCalcUIViewportHook");
    }
}


// True while the game has not worked out its main camera for a few frames: the scene it shows
// while a save loads. (reported 1 Dec: "can we keep the loading screen flat? ... it looks good as
// long as i don't move my head. but warps strangely tilting side to side": that scene's camera is
// the game's own, narrower than the headset's view, and was shown as if it were an eye's picture.)
bool EngineCameraModule::MainCameraMissing()
{
    static auto vr = VR::get();
    const bool missing = main_camera_missing();
    static std::atomic<int>      s_was{ -1 };
    static std::atomic<uint32_t> s_lines{ 0 };
    if (s_was.exchange(missing ? 1 : 0) != (missing ? 1 : 0) && s_lines.fetch_add(1, std::memory_order_relaxed) < 60) {
        spdlog::info("[ACOdyssey] the game's main camera: {} (engine frame {})",
                     missing ? "not worked out for 8 frames (a loading screen, or the title): the picture goes on the flat screen" : "back", (uint32_t)vr->m_engine_frame_count);
    }
    {
        // A record of what the game's cameras did in the frame before this one, written when its
        // kind changes (something worked out or not). (3 Dec: the videos the game splices in fill
        // the headset; the main camera's projection is still worked out while one plays.)
        uint32_t c[4]{};
        uint32_t kind = 0;
        for (int i = 0; i < 4; ++i) {
            c[i] = s_census[i].exchange(0, std::memory_order_relaxed);
            kind |= (c[i] != 0 ? 1u : 0u) << i;
        }
        unsigned large_sets = 0, scene_sets = 0;
        scenetwin::sets_last_frame(&large_sets, &scene_sets);
        kind |= (large_sets != 0 ? 16u : 0u) | (scene_sets != 0 ? 32u : 0u);
        static uint32_t s_kind  = 0xFFFFFFFF;
        static uint32_t s_count = 0, s_since = 0;
        const uint32_t  frame = (uint32_t)vr->m_engine_frame_count;
        if (frame - s_since > 600) {
            // (at most 12 lines in 600 frames, so that a spell of changes early in a run does not
            // use up the record)
            s_since = frame;
            s_count = 0;
        }
        std::vector<CameraNote> notes{};
        {
            std::scoped_lock _{ s_camera_notes_mtx };
            notes.swap(s_camera_notes);
        }
        judge_near_world(notes, (uint32_t)vr->m_engine_frame_count, isShowingUi());
        if (kind != s_kind && s_count < 12) {
            ++s_count;
            s_kind = kind;
            spdlog::info("[ACOdyssey] cameras in the last frame: {} projections worked out ({} of the main camera), {} views' matrices built ({} of the main view); "
                         "sets of five pictures selected to draw into in the last frame shown: {} large ones, {} of the scene's size "
                         "(engine frame {}, flat screen {}, menu {}); the cameras:{}",
                         c[0], c[1], c[2], c[3], large_sets, scene_sets, (uint32_t)vr->m_engine_frame_count, ModSettings::showFlatScreenDisplay(), isShowingUi(),
                         camera_notes_text(notes));
        }
        // While the main camera is missing and no menu is up, now and then: what the game's
        // cameras are and how much it draws (a place the mod does not know as the game's world?).
        static uint32_t s_missing_frames = 0, s_missing_lines = 0;
        if (missing && !isShowingUi() && ++s_missing_frames % 300 == 60 && s_missing_lines < 24) {
            ++s_missing_lines;
            spdlog::info("[ACOdyssey] the main camera has been missing for {} frames with no menu up; {} drawing calls in the last frame shown, sets of five pictures: {} large, {} of the "
                         "scene's size; the cameras of the last frame:{}",
                         s_missing_frames, scenetwin::game_draws_last_frame(), large_sets, scene_sets, camera_notes_text(notes));
        } else if (!missing) {
            s_missing_frames = 0;
        }
    }
    return missing;
}

// True while the game draws next to nothing: a video it plays in place of a scene. (reported 3 Dec:
// "there are a few rare spots where the game splices in videos. i'd like these to get the same flat
// screen treatment. currently, they take up the whole headset area, and it's uncomfortable because
// i can't look at the whole picture. moving my head to see more doesn't work.") The game goes on
// working out its main camera and building the main view's matrices while a video plays (the
// record of 4 Dec), so MainCameraMissing cannot see it; what stops is the drawing: the game lets
// go of the world's pictures and issues a few dozen drawing calls a frame in place of thousands.
bool EngineCameraModule::NothingDrawn()
{
    static auto vr = VR::get();
    const unsigned frames  = scenetwin::frames_without_drawing();
    const bool     nothing = frames > 8;
    s_nothing_drawn.store(nothing, std::memory_order_relaxed);
    // The log says when a video begins and ends: that is, when this is what decides. (Under a game
    // menu or at the title the count hovers about the line, 64 to 384 calls a frame, and changes
    // sides many times a second; the picture is on the flat screen there anyway.)
    const bool      video   = video_only();
    static int      s_was   = -1;
    static uint32_t s_lines = 0;
    if (s_was != (video ? 1 : 0) && s_lines < 80) {
        ++s_lines;
        if (video || s_was == 1) {
            spdlog::info("[ACOdyssey] the game's drawing: {} ({} drawing calls in the last frame shown, {} frames with next to none; engine frame {}, menu {}, main camera missing {})",
                         video ? "next to nothing for 8 frames, no menu, the main camera still worked out: a video the game plays. The picture goes on the flat screen"
                               : "no longer a video's",
                         scenetwin::game_draws_last_frame(), frames, (uint32_t)vr->m_engine_frame_count, isShowingUi(), main_camera_missing());
        }
        s_was = video ? 1 : 0;
    }
    return nothing;
}

// True while the game shows one of its dialogs or in-engine cut-scenes and the player wants those on
// the flat screen. (reported 28 Dec: "use their presence to trigger flat mode? It breaks the illusion a
// bit to see what the artists did not intend: characters hovering off the ground, or popping in and
// out 'stage left' ... on the other hand it's jarring to be taken out of VR so I'd like it
// toggleable".) The sign is the 16:9 band the game works out for its UI when its black bars go up
// (onCalcUIViewportHook): in 40 logs it came and went in pairs in all of some 150 scenes and dialogs,
// 2.4 s to 5.3 min long, and no menu ever brought it.
bool EngineCameraModule::SceneOnScreen()
{
    static auto vr  = VR::get();
    const bool  now = ModSettings::g_mod_settings.scenesOnScreen && s_bars_up.load(std::memory_order_relaxed);
    const bool  was = s_scene_flat.exchange(now, std::memory_order_relaxed);
    static uint32_t s_lines = 0;
    if (now != was && s_lines < 200) {
        ++s_lines;
        spdlog::info("[ACOdyssey] a dialog or cut-scene (the game's black bars are up): {} (engine frame {}, menu {}, main camera missing {})",
                     now ? "on the flat screen from here on" : "over, or no longer wanted there: back to the eyes' pictures", (uint32_t)vr->m_engine_frame_count, isShowingUi(),
                     main_camera_missing());
    }
    return now;
}

uintptr_t EngineCameraModule::onCalcProjection( glm::mat4 *outProjMatrix,
                                          float nearPlane,
                                          float farPlane,
                                          float fovy,
                                          float aspectRatio,
                                          float *pInputVector)
{
    SCOPE_PROFILER();
    static auto instance = Get();
    static auto vr           = VR::get();
    auto result =  instance->m_onCalcProjectionHook.call<uintptr_t>( outProjMatrix, nearPlane, farPlane, fovy, aspectRatio, pInputVector);
    // When the main camera (the one given the headset's view below) was last worked out: while a
    // save loads the game shows a scene of its own with another camera, which gets nothing of the
    // headset's and must not be shown as an eye's picture (see MainCameraMissing).
    // (3 Dec: only a camera whose picture has a screen's shape counts. Once in every load the game
    // works out a camera with far 30250 and a shape of 0.09, a tall strip; taken for the main camera
    // it took the loading scene off the flat screen for 8 frames, in all 9 loads on record. The author:
    // "it briefly tries to go to 3d mode but then immediately goes back to flat".)
    s_census[0].fetch_add(1, std::memory_order_relaxed);
    note_camera({ false, nearPlane, farPlane, fovy, aspectRatio, 0.0f, 0.0f, 0 });
    if (world_camera(farPlane)) {
        if (aspectRatio > 0.3f && aspectRatio < 4.0f) {
            s_census[1].fetch_add(1, std::memory_order_relaxed);
            s_main_camera_frame.store(vr->m_engine_frame_count, std::memory_order_relaxed);
        } else {
            static std::atomic<uint32_t> s_odd_lines{ 0 };
            if (s_odd_lines.fetch_add(1, std::memory_order_relaxed) < 12) {
                spdlog::info("[ACOdyssey] a camera with far {:.1f} and shape {:.3f} is not taken for the main camera (engine frame {}, flat screen {})", farPlane, aspectRatio,
                             (uint32_t)vr->m_engine_frame_count, ModSettings::showFlatScreenDisplay());
            }
        }
    }
    {
        // For the record: every kind of camera the game asks a projection for (near and far plane,
        // shape), once each. (Not by its angle: the main camera's changes all the time, and on
        // 13 Dec that used up the record before the author reached the place it was needed for.)
        static std::mutex              s_kinds_mtx{};
        static std::vector<uint64_t>   s_kinds{};
        const uint64_t kind = ((uint64_t)(uint32_t)std::lround(farPlane) << 32) ^ ((uint64_t)(uint32_t)std::lround(nearPlane * 1000.0f) << 12) ^ (uint64_t)(uint32_t)std::lround(aspectRatio * 100.0f);
        std::scoped_lock _{ s_kinds_mtx };
        if (s_kinds.size() < 48 && std::find(s_kinds.begin(), s_kinds.end(), kind) == s_kinds.end()) {
            s_kinds.push_back(kind);
            spdlog::info("[ACOdyssey] a camera's projection: near {:.3f}, far {:.1f}, angle {:.4f} rad, shape {:.3f} (engine frame {}, flat screen {}, menu {})", nearPlane, farPlane, fovy,
                         aspectRatio, (uint32_t)vr->m_engine_frame_count, ModSettings::showFlatScreenDisplay(), isShowingUi());
        }
    }
    // Flat (anchored screen) frames keep the game's own projection.
    if (vr->is_hmd_active() && world_camera(farPlane) && !ModSettings::showFlatScreenDisplay()) {
        auto      frustum    = vr->get_runtime()->frustums[0];
        float     sum_rl     = (frustum[1] + frustum[0]);
        float     sum_tb     = (frustum[2] + frustum[3]);
        float     inv_rl     = (1.0f / (frustum[1] - frustum[0]));
        float     inv_tb     = (1.0f / (frustum[2] - frustum[3]));
        auto projection = Matrix4x4f {
            2.0f*inv_rl,   0.0f,          0.0f,                                              0.0f,
            0.0f,          2.0f*inv_tb,   0.0f,                                              0.0f,
            sum_rl*inv_rl, sum_tb*inv_tb, farPlane/(nearPlane-farPlane),                    -1.0f,
            0.0f,          0.0f,          (nearPlane*farPlane)/(nearPlane-farPlane),         0.0f
        };
        *outProjMatrix       = projection;
    }
    return result;
}

void removePitchFromZUpMatrix(glm::mat4& transform) {
    // Remove y component and normalize so we have the facing direction
    const auto forward_dir = glm::normalize(Vector3f{ -transform[1].x, 0.0, -transform[1].y });

    auto result = Y_UP_TO_Z_UP_BASIS * glm::lookAtRH(Vector3f{}, Vector3f{ forward_dir }, Vector3f(0.0f, 1.0f, 0.0f)) * INV_UP_TO_Z_UP_BASIS;
    result[3] = transform[3];
    transform = result;
}


namespace {
    // --- mode 4: rotate the engine's camera NODE with the head ---------------------------------
    // The node (quaternion at +0x70) is what the rest of the engine reads. Writing the head
    // rotation into it makes everything see where the player is really looking; the render hook
    // then must not add the rotation a second time.
    struct NodeSyncInfo {
        glm::quat last_written{ 1.0f, 0.0f, 0.0f, 0.0f };
        glm::quat last_base{ 1.0f, 0.0f, 0.0f, 0.0f };
        bool      has_last{ false };
        uint64_t  forward_calls{ 0 };
        uint64_t  rewrites{ 0 };   // times the game had replaced our value
        uint64_t  writes{ 0 };
        int       logs{ 0 };
    };

    std::unordered_map<uintptr_t, NodeSyncInfo> s_nodes{};
    std::mutex                                  s_nodes_mtx{};
    constexpr size_t                            kMaxNodes = 64;

    bool quat_nearly_equal(const glm::quat& a, const glm::quat& b)
    {
        return std::fabs(a.x - b.x) < 1e-5f && std::fabs(a.y - b.y) < 1e-5f && std::fabs(a.z - b.z) < 1e-5f && std::fabs(a.w - b.w) < 1e-5f;
    }

    // Head rotation as a camera-local rotation in the engine's Z-up frame.
    glm::quat head_rotation_zup()
    {
        static auto vr = VR::get();
        const auto  m  = Y_UP_TO_Z_UP_BASIS * vr->get_transform_offset() * vr->get_rotation(0) * INV_UP_TO_Z_UP_BASIS;
        return glm::normalize(glm::quat_cast(m));
    }

    // Caller holds s_nodes_mtx.
    void sync_node_locked(uintptr_t node, NodeSyncInfo& info, const glm::quat& head)
    {
        auto*      pq  = (glm::quat*)(node + 0x70);
        const auto cur = *pq;
        if (!info.has_last || !quat_nearly_equal(cur, info.last_written)) {
            info.last_base = cur; // the game's own value
            if (info.has_last) {
                ++info.rewrites;
            }
        }
        const auto rotated = glm::normalize(info.last_base * head);
        *pq               = rotated;
        info.last_written = rotated;
        info.has_last     = true;
        ++info.writes;
    }

    void unsync_node_locked(uintptr_t node, NodeSyncInfo& info)
    {
        if (!info.has_last) {
            return;
        }
        auto* pq = (glm::quat*)(node + 0x70);
        if (quat_nearly_equal(*pq, info.last_written)) {
            *pq = info.last_base;
        }
        info.has_last = false;
    }
}

void EngineCameraModule::SyncCameraNodes()
{
    static auto vr = VR::get();
    static bool s_was_active = false;

    const bool active = ModSettings::g_mod_settings.cameraSyncMode == 4 && vr->is_hmd_active() && !head_off();
    if (!active && !s_was_active) {
        return;
    }

    std::scoped_lock _{ s_nodes_mtx };
    if (active) {
        const auto head = head_rotation_zup();
        for (auto& [node, info] : s_nodes) {
            sync_node_locked(node, info, head);
        }
    } else {
        for (auto& [node, info] : s_nodes) {
            unsync_node_locked(node, info);
        }
        spdlog::info("[Sync] camera nodes restored");
    }
    s_was_active = active;
}

namespace {
    // --- camera sync experiments -------------------------------------------------------------
    // The head rotation is applied to the view matrix only at this late stage, so engine systems
    // that look at the camera elsewhere (water, some effects) still see the un-rotated game
    // camera. These experiments try to hand the head-rotated matrix back to the engine:
    //   mode 1: point the camera's "world matrix override" (camera + 576) at it
    //   mode 2: write it over every copy of the camera matrix found inside the camera object
    //   mode 3: both
    struct alignas(16) AlignedMatrix {
        glm::mat4 m{ 1.0f };
    };

    struct CameraSyncInfo {
        int                            logs{ 0 };
        uint32_t                       seen{ 0 }; // the engine frame the game last worked this camera out in
        uint64_t                       calls{ 0 };
        std::unique_ptr<AlignedMatrix> override_buf{};
        glm::mat4                      last_written{ 1.0f };
        glm::mat4                      last_base{ 1.0f };
        bool                           has_last{ false };
        int                            feedback_logs{ 0 };
        std::vector<uint32_t>          matrix_offsets{};
        bool                           scanned{ false };
    };

    std::unordered_map<sdk::Camera*, CameraSyncInfo> s_camera_sync{};
    std::recursive_mutex                             s_camera_sync_mtx{};

    constexpr uint32_t kCameraOverrideOffset = 576;
    constexpr uint32_t kCameraScanBytes      = 1776;

    bool nearly_equal(const glm::mat4& a, const glm::mat4& b, float eps = 1e-4f)
    {
        const float* pa = &a[0][0];
        const float* pb = &b[0][0];
        for (int i = 0; i < 16; ++i) {
            const float scale = std::max(1.0f, std::max(std::fabs(pa[i]), std::fabs(pb[i])));
            if (std::fabs(pa[i] - pb[i]) > eps * scale) {
                return false;
            }
        }
        return true;
    }

    std::string ptr_offset(const void* p, const void* base)
    {
        const auto d = (intptr_t)p - (intptr_t)base;
        char       buf[64]{};
        if (p == nullptr) {
            snprintf(buf, sizeof(buf), "null");
        } else if (d > -0x100000 && d < 0x100000) {
            snprintf(buf, sizeof(buf), "cam%+lld", (long long)d);
        } else {
            snprintf(buf, sizeof(buf), "%p", p);
        }
        return buf;
    }
}

void EngineCameraModule::SyncCameraMatrices()
{
    static auto vr = VR::get();
    if (ModSettings::g_mod_settings.cameraSyncMode != 5 || !vr->is_hmd_active() || head_off()) {
        return;
    }

    // What the picture's camera will get in onCalcMvp, minus the eye offset and head position:
    // the optional move toward the character (along the game camera's own forward axis, +Y), then
    // the head rotation. Without the move here, things the game places on screen from this early
    // camera (the markers floating over objectives and enemies) are drawn as seen from the
    // un-moved camera and come loose from what they mark.
    glm::mat4 head = glm::mat4_cast(head_rotation_zup());
    const float closer = GameCamera::active() ? 0.0f : std::clamp(ModSettings::g_mod_settings.cameraCloser, 0.0f, 10.0f);
    if (closer > 0.0f && ModSettings::g_mod_settings.cameraCloserEarly) {
        head = glm::translate(glm::mat4{ 1.0f }, glm::vec3{ 0.0f, closer, 0.0f }) * head;
    }

    std::scoped_lock _{ s_camera_sync_mtx };
    for (auto& [camera, info] : s_camera_sync) {
        if ((uint32_t)vr->m_engine_frame_count - info.seen > 10u) {
            continue; // not in use lately: the game may have done away with it, and its memory may be something else by now
        }
        auto*           matrix = (glm::mat4*)camera; // the camera's own world matrix is at offset 0
        const glm::mat4 current = *matrix;
        if (info.has_last && nearly_equal(current, info.last_written)) {
            continue; // still ours
        }
        // The engine wrote a fresh matrix: remember it and rotate it with the head right away.
        info.last_base    = current;
        info.last_written = current * head;
        info.has_last     = true;
        *matrix           = info.last_written;

        static uint64_t s_early_writes = 0;
        if (++s_early_writes % 2000 == 1) {
            spdlog::info("[Sync] mode 5: early camera writes so far: {}", s_early_writes);
        }
    }
}

uintptr_t EngineCameraModule::onCalcMvp(sdk::Camera* camera, uintptr_t a2, float* pNormalizedViewportRect, float* pOutRenderDimensions, float* pOutAbsoluteViewport,
                                        float* pOutScaledViewport, float* pOutViewportScale, float* viewport, glm::mat4* pOutViewMatrix, glm::mat4* pOutViewProjectionMatrix,
                                        glm::mat4* pOutProjectionMatrix, glm::mat4* pOutInverseViewMatrix, glm::mat4* pOutInverseProjectionMatrix, glm::mat4* pOutInvViewProjMatrix,
                                        float* fovY, float* pAspectRatio, float nearPlane, float farPlane, uintptr_t pFrustum, uintptr_t a20)
{
    SCOPE_PROFILER();
    static auto instance     = Get();
    static auto vr           = VR::get();
    // Diagnostic: note changes in the game's field of view for the main view (it zooms when
    // aiming), to find out whether aiming can be detected from it.
    if (world_camera(farPlane)) {
        float fov_now = 0.0f;
        memcpy(&fov_now, &fovY, sizeof(fov_now));
        static float s_fov_logged = 0.0f;
        static int   s_fov_logs   = 0;
        if (s_fov_logs < 300 && std::fabs(fov_now - s_fov_logged) > 0.01f) {
            ++s_fov_logs;
            s_fov_logged = fov_now;
            spdlog::info("[ACOdyssey] field of view {:.4f} rad (engine frame {})", fov_now, vr->m_engine_frame_count);
        }
    }

    const int  sync_mode = ModSettings::g_mod_settings.cameraSyncMode;
    const bool rig       = TestRig::enabled();
    bool       applied   = false;
    bool       restore_unshifted = false;
    glm::vec3  game_place{ 0.0f }; // the game's own camera, before the head's place is added (its object markers hang around it)
    glm::mat4  unshifted_camera{ 1.0f };

    // With a camera sync mode on, other threads (SyncCameraMatrices, after every engine task) also
    // rewrite this camera's matrix. Everything from reading the matrix to the engine consuming it
    // must be one step for them, or they can catch it half-updated and rotate it a second time
    // (seen as single frames from a completely different direction).
    std::unique_lock<std::recursive_mutex> sync_guard{ s_camera_sync_mtx, std::defer_lock };
    if (sync_mode != 0) {
        sync_guard.lock();
    }

    if (vr->is_hmd_active() && !head_off()) {
        // Feedback guard for the sync experiments: if the engine hands us back the matrix we
        // wrote last time, start again from the real camera matrix we saw then.
        if (sync_mode != 0) {
            std::scoped_lock _{ s_camera_sync_mtx };
            auto&            info = s_camera_sync[camera];
            info.seen             = (uint32_t)vr->m_engine_frame_count;
            if (info.has_last && nearly_equal(*pOutViewMatrix, info.last_written)) {
                *pOutViewMatrix = info.last_base;
                if (info.feedback_logs < 5) {
                    ++info.feedback_logs;
                    spdlog::info("[Sync] camera {:x}: engine returned our matrix (mode {}); reusing the real one", (uintptr_t)camera, sync_mode);
                }
            }
        }

        const glm::mat4 base = *pOutViewMatrix;
        game_place = glm::vec3{ base[3] };

        if (rig) {
            std::scoped_lock _{ s_camera_sync_mtx };
            auto&            info = s_camera_sync[camera];
            ++info.calls;
            if (!info.scanned) {
                info.scanned = true;
                const auto* mem = (const uint8_t*)camera;
                for (uint32_t off = 0; off + 64 <= kCameraScanBytes; off += 4) {
                    glm::mat4 candidate{};
                    memcpy(&candidate, mem + off, sizeof(candidate));
                    if (nearly_equal(candidate, base)) {
                        info.matrix_offsets.push_back(off);
                    }
                }
            }
            if (info.logs < 3 || info.calls % 5000 == 0) {
                ++info.logs;
                // fovY is a float passed by value in a pointer-sized slot, not a pointer.
                float fov_value = 0.0f;
                memcpy(&fov_value, &fovY, sizeof(fov_value));
                std::string offsets{};
                for (auto off : info.matrix_offsets) {
                    offsets += std::to_string(off) + " ";
                }
                spdlog::info("[Sync] camera {:x} call {} thread {}: near {} far {} fovY {} aspect {} | view {} viewProj {} proj {} invView {} frustum {} a2 {} a20 {} | "
                             "override {:x} | matrix copies in camera at: {}| pos {} {} {}",
                             (uintptr_t)camera, info.calls, GetCurrentThreadId(), nearPlane, farPlane, fov_value, ptr_offset(pAspectRatio, camera),
                             ptr_offset(pOutViewMatrix, camera), ptr_offset(pOutViewProjectionMatrix, camera), ptr_offset(pOutProjectionMatrix, camera),
                             ptr_offset(pOutInverseViewMatrix, camera), ptr_offset((void*)pFrustum, camera), ptr_offset((void*)a2, camera),
                             ptr_offset((void*)a20, camera), *(uintptr_t*)((uintptr_t)camera + kCameraOverrideOffset), offsets, base[3].x, base[3].y, base[3].z);
            }
        }

        auto eye           = vr->get_current_eye_transform();
        // Full head pose (orientation + position). get_transform() returns orientation only
        // when positional tracking is switched off in the VR menu.
        auto hmd_transform = vr->get_transform(0);
        auto rotation_offset = vr->get_transform_offset();
        auto transform       = Y_UP_TO_Z_UP_BASIS * rotation_offset * hmd_transform * eye * INV_UP_TO_Z_UP_BASIS;

        // Eye pairing: with alternate-eye rendering, the left and right images come from two
        // consecutive game frames. If the game camera turned in between (mouse/stick), the eyes
        // disagree. Reuse the left-eye frame's camera ORIENTATION for the matching right-eye frame
        // (keeping the current position so moving objects stay consistent).
        // (Not while both eyes get a new picture every frame: then each frame stands on its own.)
        if (ModSettings::g_mod_settings.eyePairCameraLatch && !vr->both_eyes_each_frame()) {
            struct Latched { uint32_t pair{ 0xFFFFFFFF }; glm::mat3 rotation{ 1.0f }; glm::vec4 position{ 0.0f, 0.0f, 0.0f, 1.0f }; };
            static std::unordered_map<sdk::Camera*, Latched> s_latched{};
            static std::mutex s_latched_mtx{};

            const uint32_t frame = vr->get_camera_frame();
            const uint32_t pair  = frame / 2;
            const bool is_left   = vr->get_current_render_eye() == VRRuntime::Eye::LEFT;

            std::scoped_lock _{ s_latched_mtx };
            auto& entry = s_latched[camera];
            if (is_left) {
                entry.pair     = pair;
                entry.rotation = glm::mat3{ *pOutViewMatrix };
                entry.position = (*pOutViewMatrix)[3];
            } else if (entry.pair == pair) {
                // Keeping the current position keeps a moving character in step with the camera,
                // but an orbiting camera (mouse turn) then shifts sideways between the two eyes,
                // which changes the apparent eye distance. The position option reuses the first
                // eye's position as well.
                const auto position = ModSettings::g_mod_settings.eyePairPositionLatch ? entry.position : (*pOutViewMatrix)[3];
                *pOutViewMatrix     = glm::mat4{ entry.rotation };
                (*pOutViewMatrix)[3] = position;
            }
        }

        if(ModSettings::g_mod_settings.decoupledPitch) {
            removePitchFromZUpMatrix(*pOutViewMatrix);
        }
        if (sync_mode == 4) {
            // The matrix we were handed may already carry the head rotation (written into the
            // camera node). If it matches a rotated node better than an un-rotated one, undo
            // that rotation first so it is not applied twice.
            const glm::quat in_rot = glm::normalize(glm::quat_cast(glm::mat3{ *pOutViewMatrix }));
            float best_written = 0.0f;
            float best_base    = 0.0f;
            {
                std::scoped_lock _{ s_nodes_mtx };
                for (auto& [node, info] : s_nodes) {
                    if (!info.has_last) {
                        continue;
                    }
                    best_written = std::max(best_written, std::fabs(glm::dot(in_rot, info.last_written)));
                    best_base    = std::max(best_base, std::fabs(glm::dot(in_rot, info.last_base)));
                }
            }
            static int s_mode4_logs = 0;
            if (s_mode4_logs < 12 && world_camera(farPlane)) {
                ++s_mode4_logs;
                spdlog::info("[Sync] mode 4: view matrix vs node: rotated {:.6f} unrotated {:.6f}", best_written, best_base);
            }
            if (best_written > best_base && best_written > 0.9999f) {
                const glm::mat4 head_only = glm::mat4_cast(head_rotation_zup());
                const auto      position  = (*pOutViewMatrix)[3];
                glm::mat4       unrotated = *pOutViewMatrix * glm::inverse(head_only);
                unrotated[3]              = position;
                *pOutViewMatrix           = unrotated;
            }
        }

        // Optional: slide the view forward along the GAME camera's own direction (not the
        // head's), toward the character. In this engine's camera space forward is +Y.
        const float closer = GameCamera::active() ? 0.0f : std::clamp(ModSettings::g_mod_settings.cameraCloser, 0.0f, 10.0f);
        if (closer > 0.0f) {
            // Tried handing the un-shifted camera back to the engine after this call (so the
            // near-camera fade would ignore the shift): the engine reads this same matrix later
            // for the picture itself, so the view stopped moving while culling used the shifted
            // one. The shift therefore has to stay in the camera; restore_unshifted stays off.
            unshifted_camera = *pOutViewMatrix * transform;
            *pOutViewMatrix = *pOutViewMatrix * glm::translate(glm::mat4{ 1.0f }, glm::vec3{ 0.0f, closer, 0.0f });
        }

        *pOutViewMatrix       = *pOutViewMatrix * transform;
        applied               = true;

        if (sync_mode != 0) {
            std::scoped_lock _{ s_camera_sync_mtx };
            auto&            info = s_camera_sync[camera];
            info.last_base        = base;
            info.last_written     = *pOutViewMatrix;
            info.has_last         = true;

            if (sync_mode == 1 || sync_mode == 3) {
                if (info.override_buf == nullptr) {
                    info.override_buf = std::make_unique<AlignedMatrix>();
                }
                info.override_buf->m = *pOutViewMatrix;
                auto slot            = (glm::mat4**)((uintptr_t)camera + kCameraOverrideOffset);
                if (*slot == nullptr) {
                    *slot = &info.override_buf->m;
                    spdlog::info("[Sync] camera {:x}: world matrix override set", (uintptr_t)camera);
                }
            }
        }
    }

    // Leaving a sync mode (or VR): take our override pointer back out.
    if (!applied || (sync_mode != 1 && sync_mode != 3)) {
        std::scoped_lock _{ s_camera_sync_mtx };
        auto             it = s_camera_sync.find(camera);
        if (it != s_camera_sync.end() && it->second.override_buf != nullptr) {
            auto slot = (glm::mat4**)((uintptr_t)camera + kCameraOverrideOffset);
            if (*slot == &it->second.override_buf->m) {
                *slot = nullptr;
                spdlog::info("[Sync] camera {:x}: world matrix override cleared", (uintptr_t)camera);
            }
        }
        if (it != s_camera_sync.end() && (!applied || sync_mode == 0)) {
            it->second.has_last = false;
        }
    }

    auto result = instance->m_onCalcMvpHook.call<uintptr_t>(camera, a2, pNormalizedViewportRect, pOutRenderDimensions, pOutAbsoluteViewport, pOutScaledViewport,
                                               pOutViewportScale, viewport, pOutViewMatrix, pOutViewProjectionMatrix, pOutProjectionMatrix, pOutInverseViewMatrix,
                                               pOutInverseProjectionMatrix, pOutInvViewProjMatrix, fovY, pAspectRatio, nearPlane, farPlane, pFrustum, a20);

    s_census[2].fetch_add(1, std::memory_order_relaxed);
    {
        float angle = 0.0f;
        memcpy(&angle, &fovY, sizeof(angle)); // (as above: the number itself comes in that place)
        note_camera({ true, nearPlane, farPlane, angle, 0.0f, pOutAbsoluteViewport != nullptr ? pOutAbsoluteViewport[2] : 0.0f, pOutAbsoluteViewport != nullptr ? pOutAbsoluteViewport[3] : 0.0f,
                      (uintptr_t)camera });
    }
    if (world_camera(farPlane)) {
        s_census[3].fetch_add(1, std::memory_order_relaxed);
        s_main_view_frame.store(vr->m_engine_frame_count, std::memory_order_relaxed);
        ReadWatch::note_camera((uintptr_t)camera);
    }
    // The main view's camera of this frame, for the recorders (written beside what they save).
    if (world_camera(farPlane) && pOutViewMatrix != nullptr && pOutViewProjectionMatrix != nullptr && pOutProjectionMatrix != nullptr) {
        float world[16]{};
        memcpy(world, pOutViewMatrix, sizeof(world));
        vr->note_frame_camera(vr->get_camera_frame(), world, nearPlane, applied ? &game_place.x : nullptr);
    }

    // The engine has now built the picture's matrices from the shifted camera. Put the un-shifted
    // camera back for everything that reads the camera afterwards.
    if (applied && restore_unshifted) {
        *pOutViewMatrix = unshifted_camera;
        if (sync_mode != 0) {
            std::scoped_lock _{ s_camera_sync_mtx };
            s_camera_sync[camera].last_written = unshifted_camera;
        }
    }

    // Mode 2/3: overwrite the copies of the camera matrix stored in the camera object.
    if (applied && (sync_mode == 2 || sync_mode == 3)) {
        std::scoped_lock _{ s_camera_sync_mtx };
        auto&            info = s_camera_sync[camera];
        for (auto off : info.matrix_offsets) {
            auto* dst = (uint8_t*)camera + off;
            if (dst + 64 <= (uint8_t*)pOutViewMatrix || dst >= (uint8_t*)pOutViewMatrix + 64) {
                memcpy(dst, &info.last_written, sizeof(glm::mat4));
            }
        }
    }

    if (vr->is_hmd_active() && !ModSettings::showFlatScreenDisplay()) {
        float offX = pOutAbsoluteViewport[0] * 2.0f;
        float offY = pOutAbsoluteViewport[1] * 2.0f;
        pOutAbsoluteViewport[2] += offX;
        pOutAbsoluteViewport[3] += offY;
        pOutAbsoluteViewport[0] = 0.0f;
        pOutAbsoluteViewport[1] = 0.0f;
        // Keep the game's resolution scale (the "resolution modifier" setting). The game has just
        // worked out scaled size / full size for its own letterboxed picture; apply the same ratio
        // to the full-frame picture instead of always rendering at 100%.
        float scale_x = pOutViewportScale != nullptr ? pOutViewportScale[0] : 1.0f;
        float scale_y = pOutViewportScale != nullptr ? pOutViewportScale[1] : 1.0f;
        if (!(scale_x > 0.2f && scale_x <= 4.0f) || !(scale_y > 0.2f && scale_y <= 4.0f)) {
            scale_x = 1.0f;
            scale_y = 1.0f;
        }
        // Optional (VR menu): across, no more columns than the headset can show. The window cannot
        // be made that narrow, so the game's own scaled-size mechanism is used, for the width only.
        {
            float fit_x = 1.0f, fit_y = 1.0f;
            vr->picture_scale(pOutAbsoluteViewport[2], pOutAbsoluteViewport[3], fit_x, fit_y);
            scale_x *= fit_x;
            scale_y *= fit_y;
        }

        pOutScaledViewport[0] = 0.0f;
        pOutScaledViewport[1] = 0.0f;
        // (Rounded up to an even number, but never to more than the picture has: with an odd
        // picture, 2265 x 1415 on 1 Dec, the scene was asked for at 2266 x 1416 while the game's
        // own pictures stayed 2265 x 1415, and the graphics card stopped answering in that frame.)
        pOutScaledViewport[2] = std::min(roundUp(pOutAbsoluteViewport[2] * scale_x), pOutAbsoluteViewport[2]);
        pOutScaledViewport[3] = std::min(roundUp(pOutAbsoluteViewport[3] * scale_y), pOutAbsoluteViewport[3]);

        if (pOutViewportScale != nullptr && pOutAbsoluteViewport[2] > 0.0f && pOutAbsoluteViewport[3] > 0.0f) {
            pOutViewportScale[0] = pOutScaledViewport[2] / pOutAbsoluteViewport[2];
            pOutViewportScale[1] = pOutScaledViewport[3] / pOutAbsoluteViewport[3];
        }

        if (world_camera(farPlane) && std::fabs(pOutAbsoluteViewport[2] - (float)g_framework->get_rendertarget_width_d3d11()) < 2.0f &&
            std::fabs(pOutAbsoluteViewport[3] - (float)g_framework->get_rendertarget_height_d3d11()) < 2.0f) {
            // The main camera (its picture is the window's): tell the second eye's code what size
            // the scene is drawn at. Any other camera that gets here is not to be taken for it.
            scenetwin::set_scene_size((unsigned)pOutScaledViewport[2], (unsigned)pOutScaledViewport[3]);
        }
        static int   s_scale_logs = 0;
        static float s_logged_x   = 0.0f;
        static float s_logged_y   = 0.0f;
        if (world_camera(farPlane) && (std::fabs(scale_x - s_logged_x) > 0.005f || std::fabs(scale_y - s_logged_y) > 0.005f) && s_scale_logs < 40) {
            s_logged_x = scale_x; // again whenever the scale changes (the setting was switched)
            s_logged_y = scale_y;
            ++s_scale_logs;
            spdlog::info("[ACOdyssey] render size {}x{} of {}x{} (resolution scale {:.2f} x {:.2f})", pOutScaledViewport[2], pOutScaledViewport[3],
                         pOutAbsoluteViewport[2], pOutAbsoluteViewport[3], scale_x, scale_y);
        }

        pOutRenderDimensions[2] = pOutAbsoluteViewport[2];
        pOutRenderDimensions[3] = pOutAbsoluteViewport[3];
    }

    return result;
}

glm::vec4* EngineCameraModule::onCameraGetForwardHook(sdk::CameraNode* node, glm::vec4* forward)
{
    SCOPE_PROFILER();
    static auto vr       = VR::get();
    static auto instance = Get();

    const int  sync_mode = ModSettings::g_mod_settings.cameraSyncMode;
    const bool tracking  = TestRig::enabled() || sync_mode == 4;
    bool       synced    = false;

    if (tracking && node != nullptr) {
        std::scoped_lock _{ s_nodes_mtx };
        auto             it = s_nodes.find((uintptr_t)node);
        if (it == s_nodes.end() && s_nodes.size() < kMaxNodes) {
            it = s_nodes.emplace((uintptr_t)node, NodeSyncInfo{}).first;
        }
        if (it != s_nodes.end()) {
            auto& info = it->second;
            ++info.forward_calls;
            if (sync_mode == 4 && vr->is_hmd_active() && !head_off()) {
                sync_node_locked((uintptr_t)node, info, head_rotation_zup());
                synced = true;
            }
            if (TestRig::enabled() && (info.logs < 2 || info.forward_calls % 20000 == 0)) {
                ++info.logs;
                const auto* f = (const float*)((uintptr_t)node + 0x40);
                spdlog::info("[Sync] node {:x} thread {} calls {} writes {} game-rewrites {} | +40: {} {} {} {} | +50: {} {} {} {} | +60: {} {} {} {} | +70 quat: {} {} {} {} | "
                             "+80: {} {} {} {} | base quat: {} {} {} {}",
                             (uintptr_t)node, GetCurrentThreadId(), info.forward_calls, info.writes, info.rewrites, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8],
                             f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18], f[19], info.last_base.x, info.last_base.y, info.last_base.z,
                             info.last_base.w);
            }
        }
    }

    auto result = instance->m_onCameraGetForwardHook.call<glm::vec4*>(node, forward);
    // (Not while the loading scene, or a dialog, is on the flat screen: its camera stays the game's own.)
    const bool loading_flat = s_scene_flat.load(std::memory_order_relaxed) || (ModSettings::g_mod_settings.anchoredMenus && main_camera_missing());
    if (vr->is_hmd_active() && !synced && !loading_flat) {
        auto hmd_rotation = vr->get_rotation(0);
        auto hmd_transform = Y_UP_TO_Z_UP_BASIS * vr->get_transform_offset() * hmd_rotation * INV_UP_TO_Z_UP_BASIS;
        auto rotation = glm::normalize(glm::quat_cast(hmd_transform));

        auto original_rotation_quat = *(glm::quat*)((uintptr_t ) node + 0x70);
        if(ModSettings::g_mod_settings.decoupledPitch) {
            auto original_rotation = glm::mat4_cast(glm::normalize(original_rotation_quat));
            removePitchFromZUpMatrix(original_rotation);
            original_rotation_quat = glm::normalize(glm::quat_cast(original_rotation));
        }
        *forward      = original_rotation_quat * rotation * glm::vec4{ 0.0, 1.0, 0.0, 0.0 };
    }
    return result;
}

namespace {
    // The UI rectangle exactly as the game last computed it (x, y, width, height).
    sdk::Viewport g_ui_base{};
    bool          g_ui_base_valid{ false };

    // The rectangle the game computed while it was showing its own flat picture (menus, or no
    // headset). The game recomputes its rectangle now and then, and what it gets depends on the
    // mode it is in at that moment: 1904x1190 for its own letterboxed picture, but the full
    // 1904x1762 frame (or a 16:9 band of it) while the mod has the picture filling the frame.
    // Menus and the HUD size must always be based on the flat-picture one, or menus overflow
    // their screen and the HUD changes size depending on when the game last recomputed.
    sdk::Viewport g_ui_flat_base{};
    bool          g_ui_flat_base_valid{ false };
}

namespace {
    // A menu the game lays over the world and works with the mouse (a message board: 25 Dec),
    // while the game draws for the headset: where the game takes the mouse to be. Not where
    // Windows' pointer is: counted from the middle of the HUD's rectangle (`width` x `height`
    // pixels), the game's place is further out, by
    //     down:    (the picture's height as a tangent) / (2 tan 22.5 degrees)
    //     across:  (the picture's width as a tangent)  / (2 tan 22.5 degrees) x height / width
    // Measured on 25 Dec with tools\unattended\pointer_map.py (which row of the board lights up
    // for which place of the pointer), with the Quest 3's field of view (2.752 across, 2.856 down
    // as tangents): 3.467, 3.454 and 3.470 down for rectangles 792 and 1420 pixels high (the rule
    // gives 3.448), and across 1.457, 1.932 and 2.097 for rectangles of 1813 x 792, 1363 x 792 and
    // 2255 x 1420 (the rule: 1.451, 1.930, 2.092); nothing else about the rectangle or the window
    // matters. It reads as the game working the mouse out through the picture's projection, which
    // is the headset's here, for a menu it lays out as if looked at through a camera of its own, 45
    // degrees high and as wide as the rectangle's shape. That the headset's field of view is what
    // counts is taken from the two figures' ratio (0.962; the field of view's is 0.964); it has
    // not been measured with another headset's.
    // With the rows at the top left out (VR_TrimRows) the picture reaches less far up than down, and
    // the game's place is further down by
    //     (how much further down than up, as a tangent, halved) / (2 tan 22.5 degrees) x the rectangle's height
    // Measured on 31 Dec the same way, up 0.965 and down 1.429 (the rule: 0.280 of the height): 306 of
    // 1092 pixels, 405 of 1467, 219 of 783. (reported: "the mouse pointer is shifted above where the
    // game thinks it is".)
    float hud_pointer_down(float height, float up_tan, float down_tan)
    {
        return (down_tan - up_tan) * 0.5f / (2.0f * 0.41421356f) * height;
    }
    void hud_pointer_gain(float width, float height, float across_tan, float down_tan, float gain[2])
    {
        gain[0] = 1.0f;
        gain[1] = 1.0f;
        if (width >= 16.0f && height >= 16.0f && across_tan > 0.1f && down_tan > 0.1f) {
            constexpr float k_menu_tan = 0.41421356f; // tan 22.5 degrees
            gain[0] = across_tan / (2.0f * k_menu_tan) * height / width;
            gain[1] = down_tan / (2.0f * k_menu_tan);
        }
        const auto& test = ModSettings::g_mod_settings.hudPointerGainTest;
        if (test[0] > 0.0f && test[1] > 0.0f) {
            gain[0] = test[0];
            gain[1] = test[1];
        }
    }
}

void EngineCameraModule::onCalcUIViewportHook()
{
    static auto instance = Get();
    instance->m_onCalcUIViewportHook.call<void>();
    static auto ui_vp = reinterpret_cast<sdk::Viewport*>(memory::g_ui_viewport_addr());
    static auto vr    = VR::get();

    // The game only runs this occasionally (resolution/layout changes), so remember its result
    // and re-derive our version every engine frame in UpdateUiViewport().
    const bool changed = !g_ui_base_valid || memcmp(&g_ui_base, ui_vp, sizeof(g_ui_base)) != 0;
    g_ui_base          = *ui_vp;
    g_ui_base_valid    = true;
    {
        // The game's black bars are up: a 16:9 band that leaves something free above and below (or
        // at the sides). In play and in menus the rectangle begins in the corner.
        const bool band = ui_vp->bottom >= 16.0f && std::fabs(ui_vp->right / ui_vp->bottom - 16.0f / 9.0f) < 0.02f && (ui_vp->top > 1.0f || ui_vp->left > 1.0f);
        s_bars_up.store(band, std::memory_order_relaxed);
    }

    // (Not while a video has the picture on the flat screen: what the game works out then is the
    // video's band, not its menu picture.)
    // (Nor a scene's band while a scene is what put the picture there.)
    if ((ModSettings::showFlatScreenDisplay() && !video_only() && !(scene_only() && s_bars_up.load(std::memory_order_relaxed))) || !vr->is_hmd_active()) {
        g_ui_flat_base       = *ui_vp;
        g_ui_flat_base_valid = true;
    }

    static uint32_t s_calls = 0;
    ++s_calls;
    if (changed || s_calls <= 40 || s_calls == 100 || s_calls == 10000) {
        spdlog::info("[ACOdyssey] UI viewport (call {}, engine frame {}, flat {}, menu {}): x {} y {} w {} h {}", s_calls, vr->m_engine_frame_count,
                     ModSettings::showFlatScreenDisplay(), isShowingUi(), ui_vp->left, ui_vp->top, ui_vp->right, ui_vp->bottom);
    }

    UpdateUiViewport();
}

// Engine thread, once per engine frame (and right after the game recomputes its UI rectangle).
void EngineCameraModule::UpdateUiViewport()
{
    if (!g_ui_base_valid) {
        return;
    }

    static auto vr    = VR::get();
    static auto ui_vp = reinterpret_cast<sdk::Viewport*>(memory::g_ui_viewport_addr());

    const float bbWidthF  = (float)g_framework->get_rendertarget_width_d3d11();
    const float bbHeightF = (float)g_framework->get_rendertarget_height_d3d11();

    // Reference rectangle: the game's flat picture. Until the game has computed one, assume its
    // usual letterbox for a tall window (full width, 16:10).
    sdk::Viewport ref = g_ui_flat_base;
    if (!g_ui_flat_base_valid) {
        ref.left   = 0.0f;
        ref.top    = 0.0f;
        ref.right  = bbWidthF;
        ref.bottom = std::min(bbHeightF, std::round(bbWidthF / 1.6f));
    }

    const float totalWidth  = ref.left * 2.f + ref.right;
    const float totalHeight = ref.top * 2.f + ref.bottom;
    const float bbWidth     = (float)g_framework->get_rendertarget_width_d3d11();
    const float bbHeight    = (float)g_framework->get_rendertarget_height_d3d11();

    // Where the game's picture sits in the backbuffer: it is centered. The flat screen shows this.
    auto& flat_rect = ModSettings::g_internalSettings.flatRect;
    flat_rect[0]    = std::max(0.0f, (bbWidth - totalWidth) * 0.5f);
    flat_rect[1]    = std::max(0.0f, (bbHeight - totalHeight) * 0.5f);
    flat_rect[2]    = totalWidth;
    flat_rect[3]    = totalHeight;
    // A video the game plays: the game has worked out a band for it (16:9, in the middle of the
    // picture: "UI viewport ... x 0 y 346 w 1904 h 1071" in a picture of 1904 x 1762), and the flat
    // screen shows that band.
    const bool video = video_only() && ModSettings::showFlatScreenDisplay();
    if (video && g_ui_base.right >= 16.0f && g_ui_base.bottom >= 16.0f && g_ui_base.left >= 0.0f && g_ui_base.top >= 0.0f &&
        g_ui_base.left + g_ui_base.right <= bbWidth + 1.0f && g_ui_base.top + g_ui_base.bottom <= bbHeight + 1.0f) {
        flat_rect[0] = g_ui_base.left;
        flat_rect[1] = g_ui_base.top;
        flat_rect[2] = g_ui_base.right;
        flat_rect[3] = g_ui_base.bottom;
    }
    // A dialog or cut-scene there: the band between the black bars. It lies in the middle of the
    // picture, whichever picture the game worked it out for (the whole one, 638 from the top of 2752,
    // or its flat one, 82 from the top of 1640).
    const bool scene = !video && scene_only() && g_ui_base.right >= 16.0f && g_ui_base.bottom >= 16.0f && g_ui_base.right <= totalWidth + 1.0f &&
                       g_ui_base.bottom <= totalHeight + 1.0f;
    if (scene) {
        flat_rect[0] = std::max(0.0f, (bbWidth - g_ui_base.right) * 0.5f);
        flat_rect[1] = std::max(0.0f, (bbHeight - g_ui_base.bottom) * 0.5f);
        flat_rect[2] = g_ui_base.right;
        flat_rect[3] = g_ui_base.bottom;
    }
    {
        // A record of every change (3 Dec: the start-up screens dropped down on the flat screen and
        // lost their lower third: the part was worked out against a picture size from before the
        // window was resized).
        static float    s_was[6]{};
        static uint32_t s_logs = 0;
        const float     now[6]{ flat_rect[0], flat_rect[1], flat_rect[2], flat_rect[3], bbWidth, bbHeight };
        if (memcmp(s_was, now, sizeof(now)) != 0 && s_logs < 40) {
            ++s_logs;
            memcpy(s_was, now, sizeof(now));
            spdlog::info("[ACOdyssey] the flat screen shows the part ({:.0f}, {:.0f}) {:.0f} x {:.0f} of the game's picture, taken to be {:.0f} x {:.0f} (engine frame {})",
                         now[0], now[1], now[2], now[3], bbWidth, bbHeight, (uint32_t)vr->m_engine_frame_count);
        }
    }

    // Menus (flat screen): the game's flat-picture rectangle. Headset not active and no menu:
    // leave whatever the game computed. In VR the branches below replace it.
    // (Under a video the game's own rectangle, the video's band, is left as it is.)
    sdk::Viewport target = ModSettings::showFlatScreenDisplay() && !video ? ref : g_ui_base;
    if (scene) {
        // (Counted from the corner of the game's flat picture, as the game does while it draws one.)
        target.left   = (totalWidth - g_ui_base.right) * 0.5f;
        target.top    = (totalHeight - g_ui_base.bottom) * 0.5f;
        target.right  = g_ui_base.right;
        target.bottom = g_ui_base.bottom;
    }

    // The game appears to size the HUD from this rectangle again when a menu closes. If our
    // scaled rectangle is in place at that moment the scale gets applied twice (squashed HUD).
    // So for a short while after a menu closes, keep the game's own size and just park the HUD
    // off-screen; then switch to the scaled rectangle.
    static uint32_t s_last_flat_frame = 0;
    static bool     s_seen_flat       = false;
    static bool     s_was_settling    = false;
    const uint32_t  frame             = vr->m_engine_frame_count;
    const bool      flat              = ModSettings::showFlatScreenDisplay();
    if (flat) {
        s_last_flat_frame = frame;
        s_seen_flat       = true;
    }
    const uint32_t settle_frames = (uint32_t)std::clamp(ModSettings::g_mod_settings.hudSettleFrames, 0.0f, 600.0f);
    const bool     settling      = !flat && s_seen_flat && (frame - s_last_flat_frame) <= settle_frames;

    static uint32_t s_transition_logs = 0;
    if (s_was_settling != settling && s_transition_logs < 20) {
        ++s_transition_logs;
        spdlog::info("[ACOdyssey] HUD settle {} at engine frame {}", settling ? "started" : "ended", frame);
    }
    s_was_settling = settling;

    const bool vr_hud_mode = vr->is_hmd_active() && !flat && !settling && !isShowingUi();
    static uint32_t s_cal_frame = 0xFFFFFFFF;
    if (s_cal_frame != frame) {
        s_cal_frame = frame;
        HudCalibration::on_engine_frame(frame, vr_hud_mode);
    }
    float test_rect[4]{};
    const bool test = vr_hud_mode && HudCalibration::get_test_rect(frame, totalWidth, totalHeight, test_rect);

    int ui_shift = 0; // how far to the side of this eye the added eye lays the HUD (see below)
    VR::HudWall hud_wall{}; // the HUD as a panel standing still in the room (see below); off unless set
    if (test) {
        target.left   = test_rect[0];
        target.top    = test_rect[1];
        target.right  = test_rect[2];
        target.bottom = test_rect[3];
    } else if (vr->is_hmd_active() && settling) {
        target      = ref;
        target.left = ref.left + bbWidth * 4.0f;
    } else if (vr->is_hmd_active() && !flat) {
        // The frame being rendered spans these tangents (left, right, top, bottom); with trimming
        // on they differ per eye. frustums[1] is always the symmetric frustum covering both eyes.
        const auto  fr  = vr->get_runtime()->frustums[0];
        const auto  sym = vr->get_runtime()->frustums[1];
        const float fl = fr[0], fright = fr[1], ft = fr[2], fb = fr[3];

        if ((fright - fl) > 0.1f && (ft - fb) > 0.1f) {
            const float px_per_tan_x = bbWidth / (fright - fl);
            const float px_per_tan_y = bbHeight / (ft - fb);

            // HUD size is defined against the symmetric frustum, so it looks the same size
            // whether or not the frame is trimmed to the eye.
            const float sym_w = sym[1] > 0.05f ? sym[1] * 2.0f : (fright - fl);
            const float sym_h = sym[2] > 0.05f ? sym[2] * 2.0f : (ft - fb);
            const float scaledWidth  = totalWidth * ModSettings::g_mod_settings.hudScaleX * (sym_w / bbWidth) * px_per_tan_x;
            const float scaledHeight = totalHeight * ModSettings::g_mod_settings.hudScaleY * (sym_h / bbHeight) * px_per_tan_y;

            // Direction of the HUD centre, as tangents from straight ahead (+x right, +y up).
            float tx = 0.0f;
            float ty = 0.0f;
            float disparity = 0.0f; // per-eye sideways nudge (stereo depth), added after clamping

            // Fixed height offset (degrees, negative = lower).
            const float offset_deg = std::clamp(ModSettings::g_mod_settings.hudOffsetY, -40.0f, 40.0f);
            ty += std::tan(glm::radians(offset_deg));

            const glm::mat3 head{ vr->get_transform_offset() * vr->get_rotation(0) };

            if (ModSettings::g_mod_settings.anchoredHud) {
                // Keep the HUD fixed relative to the GAME camera's forward direction instead of the
                // head: find where that direction lands in the current head view and move the HUD there.
                const glm::vec3 dir = glm::transpose(head) * glm::vec3{ 0.0f, 0.0f, -1.0f };

                if (dir.z < -0.15f) {
                    tx += dir.x / -dir.z;
                    ty += dir.y / -dir.z;

                    // Stereo depth: nudge each eye's copy so the HUD floats at hudDistance.
                    const float eye_x    = vr->get_current_eye_transform()[3].x;
                    const float distance = std::max(0.3f, ModSettings::g_mod_settings.hudDistance);
                    disparity            = -eye_x / distance;
                } else {
                    tx = dir.x < 0.0f ? -10.0f : 10.0f; // behind or far to the side: rests at that edge
                }
            } else if (ModSettings::g_mod_settings.levelHud) {
                // Follow the head left/right but not up/down: tilting the head up brings the top
                // of the HUD (compass) toward the centre of view.
                const glm::vec3 forward = head * glm::vec3{ 0.0f, 0.0f, -1.0f };
                const float     pitch   = std::clamp(std::asin(std::clamp(forward.y, -1.0f, 1.0f)), glm::radians(-60.0f), glm::radians(60.0f));
                ty -= std::tan(pitch);
            }

            // Both eyes drawn every game frame (SceneTwin) with "HUD at its own distance" ticked: the
            // game draws the HUD once, for the eye of this frame, and the mod lays the same HUD
            // picture over the added eye's picture. This eye gets its nudge here in every HUD mode
            // (not only the anchored one), and the added eye is told how far to the side of this
            // one its copy belongs: the other eye's nudge minus this eye's, in pixels.
            // Anchored HUD with both eyes drawn: the HUD is not placed inside the eyes' pictures at
            // all. The game lays it out in a fixed rectangle in the middle of the picture, the mod
            // takes that picture and hands it to the headset as a panel standing still in the room
            // (VR::set_hud_wall), straight ahead of the recentred view, like a see-through wall.
            const bool wall = ModSettings::g_mod_settings.anchoredHud && vr_hud_mode && vr->hud_wall_possible();
            if (wall) {
                tx        = 0.0f;
                ty        = 0.0f;
                disparity = 0.0f;
            } else if (scenetwin::ui_depth()) {
                const float eye_x    = vr->get_current_eye_transform()[3].x;
                const float distance = std::max(0.3f, ModSettings::g_mod_settings.hudDistance);
                if (std::fabs(tx) < 9.0f) { // not parked at the edge behind the player
                    disparity = -eye_x / distance;
                }
                const float other_x = vr->get_current_eye_transform(true)[3].x;
                ui_shift = (int)std::lround((eye_x - other_x) / distance * px_per_tan_x);
            }

            // Keep the whole rectangle inside the picture, for BOTH eyes. Captured frames show the
            // game misplaces the HUD (it jumps vertically) when the rectangle starts left of or
            // above the frame, which made the two eyes disagree. So: cap its size to what fits in
            // the region both eyes' images share, and stop its centre at the edge of that region
            // (an anchored HUD then rests at the edge of view instead of sliding out of it).
            const float margin   = 0.01f;
            const float x_shared = std::min(-fl, fright); // both eyes' images contain [-x_shared, x_shared]
            const float x_room   = std::max(0.1f, x_shared - margin - std::fabs(disparity));
            const float half_w   = std::clamp(0.5f * scaledWidth / px_per_tan_x, 0.05f, x_room);
            const float half_h   = std::clamp(0.5f * scaledHeight / px_per_tan_y, 0.05f, std::max(0.1f, 0.5f * (ft - fb) - margin));

            tx = std::clamp(tx, -(x_room - half_w), x_room - half_w) + disparity;
            ty = std::clamp(ty, fb + margin + half_h, ft - margin - half_h);

            const float fittedWidth  = 2.0f * half_w * px_per_tan_x;
            const float fittedHeight = 2.0f * half_h * px_per_tan_y;

            // Measured from captured frames: in VR mode this rectangle is in backbuffer pixels from
            // the top-left corner (1:1), the HUD is laid out and clipped inside it, and its elements
            // scale with the rectangle's HEIGHT only.
            const float cx = (tx - fl) * px_per_tan_x;
            const float cy = (ft - ty) * px_per_tan_y;

            target.left   = std::max(0.0f, cx - fittedWidth / 2.f);
            target.right  = fittedWidth;
            target.top    = std::max(0.0f, cy - fittedHeight / 2.f);
            target.bottom = fittedHeight;

            if (wall) {
                hud_pointer_gain(fittedWidth, fittedHeight, fright - fl, ft - fb, hud_wall.pointer_gain);
                hud_wall.pointer_down = hud_pointer_down(fittedHeight, ft, -fb);
                hud_wall.on         = true;
                hud_wall.rect[0]    = (int32_t)std::lround(target.left);
                hud_wall.rect[1]    = (int32_t)std::lround(target.top);
                hud_wall.rect[2]    = (int32_t)std::lround(target.right);
                hud_wall.rect[3]    = (int32_t)std::lround(target.bottom);
                hud_wall.half_w     = half_w;
                hud_wall.half_h     = half_h;
                hud_wall.offset_tan = std::tan(glm::radians(offset_deg));
                hud_wall.distance   = std::max(0.3f, ModSettings::g_mod_settings.hudDistance);
                // The head may turn until the HUD's far edge reaches the edge of what both eyes see,
                // and then as much further as the leeway setting allows (the far part of the HUD is
                // then out of view until the head turns back).
                const float leeway  = glm::radians(std::clamp(ModSettings::g_mod_settings.hudTurnLeeway, 0.0f, 90.0f));
                hud_wall.yaw_limit  = std::max(0.05f, std::atan(x_shared - margin) - std::atan(half_w)) + leeway;
            }
        }
    }

    scenetwin::set_ui_shift(ui_shift);
    vr->set_hud_wall(hud_wall);
    if (memcmp(ui_vp, &target, sizeof(target)) != 0) {
        *ui_vp = target;
    }

    HudCalibration::note_written(frame, vr->get_current_render_eye() == VRRuntime::Eye::LEFT, &target.left, test);
    ReticleDetector::note_hud_rect(frame, target.left, target.top, target.right, target.bottom);
}
