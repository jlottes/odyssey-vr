#include "hooks/SceneTwin.hpp"
#include "hooks/CloudRecord.hpp"
#include "hooks/ShaderList.hpp"
#include "vr/MarkerPaint.hpp"
#include "vr/MotionFix.hpp"
#include "vr/ShaderShift.hpp"
#include "hooks/SceneGrab.hpp"
#include "hooks/FrameLog.hpp"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <d3d11.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <map>
#include <tuple>
#include <cstring>
#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    thread_local bool t_inside{ false };

    std::atomic<bool> s_enabled{ false };
    std::atomic<bool> s_show_twin{ false };
    std::atomic<bool> s_selective{ true };   // repeat only steps that have to do with the view
    std::atomic<uint32_t> s_ui_untouched{ 0 }, s_last_ui_untouched{ 0 }; // HUD steps' buffers left as the game wrote them
    std::atomic<bool> s_camera{ false };     // give the repeated steps the other eye's camera
    std::atomic<bool> s_stereo{ false };     // ...and the solid world drawn for the other eye too: the second copy is that eye's picture
    bool replay_on();                         // ...which is done with second lists (defined further down)
    std::atomic<bool> s_state_hooks{ false };  // the state-setting functions are hooked (FrameLog): second lists can be recorded
    std::atomic<uint32_t> s_second_live{ 0 };  // drawing contexts that have a second context recording right now
    std::atomic<uint32_t> s_second_tail{ 0 }, s_last_second_tail{ 0 };   // repeated steps issued on second contexts
    std::atomic<uint32_t> s_second_made{ 0 };  // second contexts made so far
    std::atomic<bool> s_motion_fix_pending{ false }; // the other eye's motion picture was drawn into and still has the first eye's values
    std::atomic<uint32_t> s_solid_draws{ 0 }, s_last_solid_draws{ 0 }, s_solid_unchanged{ 0 }, s_last_solid_unchanged{ 0 }, s_solid_no_object{ 0 }, s_last_solid_no_object{ 0 };
    // Playing the solid world's command lists a second time: lists played again, their solid-world
    // steps, steps that could not be drawn for the other eye, full-picture copies made for it.
    std::atomic<uint32_t> s_replayed_lists{ 0 }, s_last_replayed_lists{ 0 }, s_replayed_steps{ 0 }, s_last_replayed_steps{ 0 }, s_solid_lost{ 0 },
        s_last_solid_lost{ 0 }, s_replay_copies{ 0 }, s_last_replay_copies{ 0 };
    // Second lists with steps of the solid world whose eye shift was not known (the last one set
    // stays); times the game's own settings covered the slot the eye's shift is in.
    std::atomic<uint32_t> s_eye_unknown{ 0 }, s_last_eye_unknown{ 0 }, s_eye_kept{ 0 }, s_last_eye_kept{ 0 };
    std::atomic<float> s_shown_shift{ 0.0f }; // the eye-to-eye shift the frame now being finished was built with
    std::atomic<uint32_t> s_wrong_eye{ 0 };   // camera blocks that fitted two noted eyes about equally well
    // Solid-world pictures that reached the other eye as plain copies of the game's eye's (none, when all is well).
    std::atomic<uint32_t> s_scene_copied{ 0 }, s_last_scene_copied{ 0 };
    std::atomic<uint32_t> s_patched{ 0 }, s_last_patched{ 0 }, s_patched_other{ 0 }, s_last_patched_other{ 0 };
    std::atomic<bool> s_want_compare{ false };
    std::atomic<uint32_t> s_generation{ 1 };   // raised whenever the feature is switched on: older twins are out of date
    // Speed-ups (scenetwin::set_speedups): those in use.
    std::atomic<unsigned> s_speedups{ 0 };
    bool speedup(scenetwin::SpeedUp which) {
        return (s_speedups.load(std::memory_order_relaxed) & which) != 0;
    }
    // Level 3: a buffer's twin that one of our lists WRITES (as a compute step's output) before it
    // reads it is not copied from the original first. 30 Nov, the profile: 23 such copies a frame,
    // 68 MB, all of them the buffers of the game's sorting-out of what is in view (the 8.5 MB table
    // of draw counts, 6 to 12 MB tables of instances and indices): steps that are not repeated (the
    // shadow maps' sorting) write the originals, so the twins count as out of date, and they were
    // copied whole before the next of our lists that touches them, although that list begins by
    // doing its own sorting into them. A list that READS such a twin first still gets the copy.
    thread_local bool t_use_write = false;        // the use being noted is a compute step's output
    std::atomic<uint32_t> s_sync_skipped{ 0 };
    std::atomic<float> s_sync_skipped_last{ 0.0f };
    // Level 4: the parts of each eye's picture that the headset never shows are not drawn. With
    // the Rift each eye is shown 1660 x 1584 of the 1904 x 1762 drawn for it (the frustum is wide
    // enough for both eyes, and reaches as far up as down): 22% of every picture is drawn for
    // nobody. The camera is left alone (the game's fog dislikes a frustum that is not centred);
    // instead every drawing step into the scene's pictures gets a scissor rectangle: the game's
    // rasterizer state is swapped for the same state with the scissor on, on the game's context
    // with the game's eye's rectangle and on our second context with the other eye's. Compute
    // steps, clears and copies are untouched. The band outside holds whatever the clears leave.
    std::atomic<bool> s_crop_ok{ false };
    std::atomic<float> s_crop[2][4]{};   // [0] the game's eye, [1] the other: left, right, top, bottom as parts of the picture
    std::atomic<uint32_t> s_crop_sets{ 0 }, s_crop_states_made{ 0 }, s_crop_same_context{ 0 };
    std::atomic<float> s_crop_sets_last{ 0.0f };
    // The columns on the game's eye's inner side, left out as well (VR_TrimColumns; tried on 30 Dec, part of "only what is shown" since 31 Dec).
    // On 30 Nov that made the sky flicker at the far right of the other eye: everything in those
    // columns was cut, the small pictures of the depth among it, which nothing clears, and the
    // clouds and the fog both eyes share are worked out from them. So now only what is plainly a
    // COLOUR picture is cut there (sets of several pictures, and the lit picture's two formats);
    // steps that draw depth alone and every picture of one or two numbers a pixel stay whole.
    // 31 Dec: "flickering on the right edge. I think it's the distant fog not being drawn". A
    // step into a set of pictures was cut whole, whatever was in the set. One of them is no colour at all:
    // the picture of distances is drawn as a pair (pixel shader 268917f5e49b4bb5), and in that frame its
    // columns still showed a palm and a man of moments before. The fog's own steps go by the farthest
    // thing that is not sky in each small square of it: where that was wrongly near, the far shore and
    // the sea in the other eye had no fog. That pair is drawn whole now. But most of the solid world is
    // drawn with its depth together with its colours, so in those columns things are missing from the
    // depth itself. The clouds were given both eyes' distances already (sky_test_for_both). For the fog,
    // it is told there that there may be something at any distance (open_depths): it is worked out all
    // the way there. (Since later that day the fog's steps are
    // given both eyes' distances themselves: "the shared fog's reach".) The sun's glare looks into the picture of distances itself: filled before it (fill_columns). The brightness is measured
    // in the game's eye's picture only: its missing columns are filled from the other eye's just
    // before (fill_columns).
    std::atomic<bool> s_crop_columns{ false };       // asked for
    std::atomic<bool> s_crop_columns_now{ false };   // ...and in force this frame
    std::atomic<bool> s_fill_depths{ true };         // (the rig's "fill 0|1")
    std::atomic<uint32_t> s_depths_opened{ 0 }, s_depths_not{ 0 }, s_sun_filled{ 0 };
    std::atomic<ID3D11Resource*> s_depths_no_sky{ nullptr }, s_depths_with_sky{ nullptr }; // the sorted distances last written (only ever compared)
    std::atomic<uint32_t> s_fog_reads_told{ 0 };
    // The corners the lenses hide (see set_corners), counted for the log.
    std::atomic<uint32_t> s_corners_blocked[2]{}, s_corners_squares[2]{};
    std::atomic<uint32_t> s_columns_sets{ 0 }, s_columns_filled{ 0 }, s_columns_not{ 0 }, s_columns_told{ 0 };
    const GUID k_crop_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x0b } };
    constexpr int k_crop_margin = 24;    // pixels (of the full-size picture) drawn beyond what the eye is shown, for whatever blurs
    constexpr int k_crop_block = 64;     // ...and from there outwards to a whole block of this many (see crop_rect)
    // Level 5 (26 Dec): a step drawn one by one for the other eye leaves its settings selected on
    // our second context (see "speed-ups, level 5" before keep_stage). Counted since the last
    // report: such steps; inputs they were given a twin for, and the calls made to select inputs;
    // steps whose pictures to draw into had to be selected, and were selected already; camera
    // blocks written, and left as they were; inputs put back before a step of the solid world,
    // and times the pictures were.
    std::atomic<uint32_t> s_kept_steps{ 0 }, s_kept_wanted{ 0 }, s_kept_sets{ 0 }, s_kept_targets{ 0 }, s_kept_targets_same{ 0 }, s_kept_uploads{ 0 },
        s_kept_uploads_same{ 0 }, s_kept_settled{ 0 }, s_kept_solid{ 0 };
    std::atomic<float> s_kept_saved_last{ 0.0f };
    const unsigned k_max_kept = 128;
    const uint8_t k_kept_gone = 0xFF;
    std::atomic<uint32_t> s_share_gen{ 1 };
    std::atomic<uint32_t> s_shared_steps[4]{}, s_share_undone{ 0 };
    std::atomic<float> s_shared_last[4]{};
    std::atomic<uint32_t> s_shared_sun{ 0 }; // steps of the sun's glare left to the game's eye (family 8)
    // The shared clouds' sky test, given both eyes' depth (see sky_test_for_both).
    std::atomic<bool> s_sky_both{ true };
    // Culling of the eye's own (VR_CullingPerEye): see empty_depth_for.
    std::atomic<bool> s_cull_own{ true };
    std::atomic<uint32_t> s_pyramid_emptied{ 0 }, s_pyramid_places{ 0 }, s_pyramid_told{ 0 };
    std::atomic<uint32_t> s_sky_done{ 0 }, s_sky_not{ 0 }, s_sky_same_list{ 0 }, s_sky_told{ 0 };
    // The clouds' own view (see cloud_view).
    std::atomic<uint32_t> s_cloud_wide{ 0 }, s_cloud_not{ 0 }, s_cloud_told{ 0 }, s_cloud_not_told{ 0 };
    std::atomic<float> s_sky_done_last{ 0.0f };
    // The same for how far the shared fog is worked out (see "the shared fog's reach").
    std::atomic<bool> s_fog_both{ true };
    std::atomic<uint32_t> s_fog_both_made{ 0 }, s_fog_both_steps{ 0 }, s_fog_both_not{ 0 }, s_fog_both_same_list{ 0 }, s_fog_both_told{ 0 };
    // The sea's spray (the game's "volumetric foam") is a simulation on the graphics card: spawned,
    // moved along and aged by compute steps every frame. Repeated for the other eye it became a
    // second simulation of its own (reported 1 Dec: "the splash vfx that comes off breaking waves
    // looks inconsistent between both eyes"; the log: Generate, Simulate, Timers all in our
    // lists, the particle buffer twinned). Those steps are left to the game's own list and both
    // eyes read what it writes; each eye still picks and draws the particles for its own view.
    std::atomic<bool> s_spray_once{ true };
    // The brightness is measured once. The game measures how bright its picture is (a small
    // picture of the scene's brightness weighted towards one spot, "SceneLuminancePass") and moves
    // its exposure towards that ("UpdateExposurePass": a 1x1 picture that every lighting and
    // finishing step reads, and a 32-byte record of where the exposure stands, which is an output
    // of the same drawing step). Repeated for the other eye, that eye had an exposure of its own,
    // measured in its own picture, and of that picture the strip which only the game's eye is
    // shown is never drawn (speed-ups, level 4). Reported 28 Dec: "the right eye becomes incredibly
    // dark" in the first view of a dialog at night. There the game measures at a small spot (its
    // centre a tenth of the way across, a hundredth of the picture wide), which lay inside that
    // strip: the other eye's exposure stood 200 times lower than the game's until the camera
    // changed. Both steps are left to the game's own eye, whose picture is whole from side to
    // side (the log's "the game's eye is shown 0.000-1.000 across"), and both eyes read what they
    // write. Counted for the log.
    std::atomic<uint32_t> s_brightness_steps{ 0 };
    std::atomic<float> s_brightness_last{ -1.0f };
    // The reflection cube maps' own steps (the sky put into them, their fogging: families 7 and 6 of
    // shaderlist::read_family) are repeated for the other eye like the rest of that chain, whatever
    // the speed-ups' level. Off (vr_config.txt only, for comparing): counted as clouds and fog, as
    // until 2 Dec, when they made the other eye's lighting pulse.
    std::atomic<bool> s_cubes_per_eye{ true };
    std::atomic<uint32_t> s_spray_draws{ 0 };     // spray-drawing steps given the game's eye place (see patched_pass)
    std::atomic<uint32_t> s_spray_apart{ 0 };     // ...of them, with the two eyes' places rounding to different grid points

    // Counters: this frame so far / the last finished frame / totals.
    std::atomic<uint32_t> s_draws{ 0 }, s_dispatches{ 0 }, s_copies{ 0 }, s_clears{ 0 }, s_syncs{ 0 };
    std::atomic<uint32_t> s_last_draws{ 0 }, s_last_dispatches{ 0 }, s_last_copies{ 0 }, s_last_clears{ 0 }, s_last_syncs{ 0 };
    std::atomic<uint32_t> s_held{ 0 }, s_last_held{ 0 }, s_counters_set{ 0 }, s_last_counters_set{ 0 };
    std::atomic<uint32_t> s_twins{ 0 }, s_failed{ 0 }, s_mixed{ 0 }, s_overflow{ 0 }, s_depth_twins{ 0 };
    std::atomic<uint64_t> s_twin_bytes{ 0 };
    std::atomic<uint32_t> s_live_twins{ 0 };
    std::atomic<uint64_t> s_live_bytes{ 0 };
    uint32_t s_presents{ 0 };
    int s_compare_quiet{ 0 };
    // A comparison asked for while the menu is closed (the test rig's "both") waits the same
    // frames as one asked for in the menu, so that the records taken on the way are taken too.
    std::atomic<bool> s_compare_restart{ false };
    // The comparison asked for is the light one: the log's lines only, no pictures or records kept,
    // and the repeated steps are not looked into while it waits (scenetwin::request_compare).
    std::atomic<bool> s_compare_light{ false };
    int s_compare_set{ 0 };

    // The size of the game's picture (set at every present), and the reason the step in hand is
    // being repeated (for the log line of a twin it makes).
    std::atomic<uint32_t> s_screen_w{ 0 }, s_screen_h{ 0 };
    // ...and the size the game draws the scene at (the size of the solid world's pictures), which
    // is not the same thing when the headset is not in use: then the game keeps its own shape.
    std::atomic<uint32_t> s_scene_w{ 0 }, s_scene_h{ 0 };
    // The game also draws smaller sets of five pictures than the main view's (a 1024x1024 side view
    // for its surroundings maps, seen 29 Nov): the main view's set is the largest one. A smaller
    // one is taken up only after the larger has not been seen for a few frames (the game's picture
    // changed size). Without this the side view passed for the scene now and then, and the next
    // frame's depth-only pass, selected before the main set, was then left to one eye.
    std::atomic<uint64_t> s_frame_largest{ 0 };  // the largest set selected since the last present (width << 32 | height)
    int s_smaller_frames{ 0 };                   // presents in a row whose largest set was smaller than the scene's size
    std::atomic<uint32_t> s_side_sets{ 0 };      // sets of five that were not the main view's, so far
    std::atomic<uint32_t> s_depth_missed{ 0 };   // depth-only passes of the scene's size that were left to one eye, so far
    std::atomic<bool> s_fixed_eye{ false };      // the game draws the same eye every frame: the previous frame is the same eye's
    std::atomic<uint32_t> s_flat_steps{ 0 }, s_last_flat_steps{ 0 }; // solid-world steps drawn for the other eye without its shift (no depth test)
    // The other eye's motion picture put right (fix_twin_motion): times in the frame, of them only at
    // the frame's end (nothing had read it before: too late to matter), times it could not be done,
    // and how often the game's motion picture was noted (a new picture each time).
    std::atomic<uint32_t> s_motion_fixes{ 0 }, s_last_motion_fixes{ 0 }, s_motion_late{ 0 }, s_last_motion_late{ 0 }, s_motion_failed{ 0 }, s_motion_noted{ 0 };
    // Repeated steps that read the motion picture inside a list that also draws the solid world:
    // they would read it before it is put right (which happens between lists).
    std::atomic<uint32_t> s_motion_mixed{ 0 };
    // Repeated steps whose shader has eye-dependent values in a small buffer that could not be
    // changed for the other eye (what the game wrote into it is not known): left as the game's eye's.
    std::atomic<uint32_t> s_other_failed{ 0 }, s_last_other_failed{ 0 };
    // Repeated steps that test against (or write) a depth that has no twin: the game's eye's own.
    std::atomic<uint32_t> s_depth_shared{ 0 }, s_last_depth_shared{ 0 };
    // Depth-only passes into a depth of another size that has a twin, taken as repeated (so far);
    // depth-only steps repeated last frame.
    std::atomic<uint32_t> s_depth_repeat{ 0 }, s_depth_only_draws{ 0 }, s_last_depth_only_draws{ 0 };
    // Why a small eye-dependent buffer was left unchanged: 0 the way to the other eye is not known
    // in that list, 1 what the game wrote into the buffer was not kept, 2 too large, 3 nothing in it
    // to change.
    std::atomic<uint32_t> s_other_why[4]{}, s_last_other_why[4]{};
    // Times a list without a camera block of its own borrowed the way to the other eye (borrow_move).
    std::atomic<uint32_t> s_move_borrowed{ 0 }, s_last_move_borrowed{ 0 };
    // Planes given relative to the eye that were moved to the other eye (move_planes).
    std::atomic<uint32_t> s_planes_moved{ 0 }, s_last_planes_moved{ 0 };
    std::atomic<uint32_t> s_points_moved{ 0 }, s_last_points_moved{ 0 }; // (the shadow capsules of people: see ShaderList's table)
    std::atomic<uint32_t> s_depth_other{ 0 };    // depth-only passes into a full-size depth that is not the one noted as the scene's, so far
    std::atomic<uint32_t> s_depth_rivals{ 0 };   // sets of five of the scene's size selected with another depth than the scene's, so far
    // ---- the watch: which command list is the graphics card stuck on? ----
    // Twice on 29 Nov the PC froze for a minute in the frame after a save was loaded (the game makes
    // all its pictures anew then, and hundreds of twins are made at once), and Windows reset the
    // graphics driver ("stopped responding", LiveKernelEvent 141). The log stopped with the last
    // twin made, which says nothing about where the card was stuck. So: whenever many twins are
    // made at once, for the next few frames every command list played (the game's, then ours for
    // the other eye) is announced in the log BEFORE it is played, and the card is waited for
    // afterwards and the time written. If the PC freezes again, the last "about to play" line
    // without a "finished" names the list, and for ours, its shaders.
    // ---- the hold ----
    // What the watch showed (29 Nov 23:42): the card stuck in ONE OF OUR lists (the indoor areas'
    // tile sorting and picture, the shadow mask, the whole fog chain: 29 repeated steps), in the
    // first frame after a save was loaded, a list that had run 81 times before in 1.4 ms. In that
    // frame the game has made its pictures and buffers anew and their twins are made in the middle
    // of the frame, each a copy of its original as it stood at that moment; what the frame did
    // before (clears, counts, tables being filled) is in some twins and not in others. Several of
    // those steps take their amount of work from such buffers (the fog's steps are dispatched with
    // counts worked out on the card; the indoor areas' picture walks linked lists), and it did not
    // hang every time (ten such frames went well that session): the mark of leftover memory.
    // So: when many twins are made at once, our lists are NOT PLAYED for a few frames (the game's
    // eye's picture is shown to both eyes meanwhile), and when the hold ends every twin that is
    // not one of the solid world's pictures is marked out of date, so that it is copied afresh
    // from its original, whole, before its next use. That is the state right after the mode is
    // switched on, which has never hung.
    std::atomic<int> s_hold_frames{ 0 };
    std::atomic<uint32_t> s_held_present{ 0xFFFF0000u }; // the present count when a list of ours was last left unplayed
    std::atomic<uint32_t> s_held_lists{ 0 }, s_holds{ 0 };
    // The watch: every command list announced in the log, and waited for, for this many frames more.
    // Only with "Find the freeze" on (30 Dec; before, after every change of picture sizes: in an
    // hour's play 38 times ten frames at about 80 ms, a stutter whenever a game menu was opened or closed).
    std::atomic<bool> s_find{ false };   // "Find the freeze" is on
    std::atomic<int> s_watch_frames{ 0 };
    std::atomic<uint32_t> s_twins_this_present{ 0 };
    std::atomic<uint32_t> s_watch_lists{ 0 };
    // Constant buffers of our own made as the other eye's copies of the game's (pass_twins: one per
    // original buffer's address per drawing context, kept for good).
    // Where the camera is in the game's world (from note_eye), for the memory line: reported 30 Nov:
    // "it seems to trigger when I walk to a specific location". The freeze reports of several
    // runs then show whether it is the same place.
    std::atomic<float> s_place[3]{};
    std::atomic<uint32_t> s_copies_made{ 0 };
    std::atomic<uint64_t> s_copies_bytes{ 0 };
    HRESULT counted_copy(HRESULT hr, UINT bytes) {
        if (SUCCEEDED(hr)) {
            s_copies_made.fetch_add(1, std::memory_order_relaxed);
            s_copies_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
        return hr;
    }
    std::atomic<uint64_t> s_told_scene{ 0 };     // the scene's size as the game side tells it (width << 32 | height), 0: not told
    // Sets of five or more pictures the game selected to draw into since the last present: large
    // ones of any size, and those of the scene's size (scenetwin::sets_last_frame).
    std::atomic<uint32_t> s_large_sets{ 0 }, s_last_large_sets{ 0 }, s_scene_sets{ 0 }, s_last_scene_sets{ 0 };
    // The game's own drawing calls since the last present, and the presented frames in a row with
    // next to none (scenetwin::frames_without_drawing).
    std::atomic<uint32_t> s_game_draws{ 0 }, s_last_game_draws{ 0 }, s_frames_no_drawing{ 0 };
    std::atomic<bool> s_drawing_seen{ false };
    std::atomic<uint32_t> s_told_changes{ 0 };
    std::atomic<bool> s_ui_markers_far{ true };  // scenetwin::set_ui_markers_far
    std::atomic<bool> s_ui_markers_painted{ false }; // scenetwin::set_ui_markers_painted
    // The game's black bars over its scenes (scenetwin::scene_bar): whether they are left out, the
    // finished picture as of the last present (only ever compared), how many were left out since
    // the last present, and the pixel shaders of other plain rectangles met there (each logged once).
    std::atomic<bool> s_bars_off{ false };
    std::atomic<ID3D11Texture2D*> s_finished_raw{ nullptr };
    std::atomic<uint32_t> s_bars_left_out{ 0 }, s_last_bars_left_out{ 0 };
    std::atomic<uint64_t> s_bar_others[4]{};
    // The pixel shader of the bars (one flat colour): the game's, as of December 2026.
    constexpr uint64_t k_bar_shader = 0x86483753768954ecull;
    bool main_view_set(UINT w, UINT h) {
        const uint64_t area = (uint64_t)w * h;
        uint64_t seen = s_frame_largest.load(std::memory_order_relaxed);
        while ((seen >> 32) * (seen & 0xFFFFFFFFull) < area &&
               !s_frame_largest.compare_exchange_weak(seen, ((uint64_t)w << 32) | h, std::memory_order_relaxed)) {
        }
        const UINT W = s_scene_w.load(std::memory_order_relaxed), H = s_scene_h.load(std::memory_order_relaxed);
        if (const uint64_t told = s_told_scene.load(std::memory_order_relaxed); told != 0) {
            // The game side said what size the scene is drawn at: that set is the scene's, whatever
            // else comes by. (Found 29 Nov: with the scene drawn narrower than the window the
            // sets of five were smaller than the size remembered, so the solid world was not
            // recognised, was repeated without the eye's shift, and the picture looked flat.)
            if ((((uint64_t)w << 32) | h) == told) {
                if (w != W || h != H) {
                    s_scene_w.store(w, std::memory_order_relaxed);
                    s_scene_h.store(h, std::memory_order_relaxed);
                    s_told_changes.fetch_add(1, std::memory_order_relaxed);
                }
                return true;
            }
            s_side_sets.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (w == W && h == H) {
            return true;
        }
        if (area > (uint64_t)W * H) {
            s_scene_w.store(w, std::memory_order_relaxed);
            s_scene_h.store(h, std::memory_order_relaxed);
            return true;
        }
        s_side_sets.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    thread_local char t_why[96]{};
    std::string s_memory_text{};
    // The PC nearly out of memory it can promise (26 Dec: two crashes of that kind in one morning,
    // on a PC with 32 GB of RAM and no page file). Read by the watchdog's thread twice a second:
    // megabytes left, the limit, and when it was last under k_memory_low_mb (trip_now's clock; 0 never).
    constexpr uint64_t k_memory_low_mb = 1024;
    std::atomic<uint64_t> s_memory_low_mb{ k_memory_low_mb }; // (the test rig's "lowmem" moves it, to see the warning)
    std::atomic<uint32_t> s_memory_left_mb{ 0 };
    std::atomic<uint32_t> s_memory_limit_mb{ 0 };
    std::atomic<int64_t> s_memory_low_at{ 0 };
    std::atomic<uint32_t> s_memory_least_mb{ 0xFFFFFFFFu }; // the least seen in this run
    std::string s_pace_text{};   // how evenly the game's frames arrived lately (guarded by s_text_mtx)

    // Is this the size of the game's picture, or of that picture halved a number of times (the
    // sizes its working pictures and its screen tiles come in)?
    bool halved_from(UINT w, UINT h, int W, int H) {
        if (W == 0 || H == 0) {
            return false;
        }
        for (int k = 0; k <= 7; ++k) {
            const int dw = (int)w - (W >> k), dh = (int)h - (H >> k);
            if (dw >= 0 && dw <= 2 && dh >= 0 && dh <= 2) {
                return true;
            }
        }
        return false;
    }
    bool screen_family(UINT w, UINT h) {
        return halved_from(w, h, (int)s_screen_w.load(std::memory_order_relaxed), (int)s_screen_h.load(std::memory_order_relaxed)) ||
               halved_from(w, h, (int)s_scene_w.load(std::memory_order_relaxed), (int)s_scene_h.load(std::memory_order_relaxed));
    }

    // A quick "could this resource have a twin?" test for the busiest hooks: one counter per hash
    // of the address, raised while a twin exists. A zero means certainly not.
    std::atomic<uint16_t> s_filter[16384]{};
    size_t filter_slot(const void* p) { return (size_t)(((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull >> 50); }
    bool maybe_twinned(const void* p) { return s_filter[filter_slot(p)].load(std::memory_order_relaxed) != 0; }
    std::mutex s_text_mtx{};
    std::string s_compare_text{};
    std::string s_compare_short{}; // the same in a few words, for the top of the menu

    const GUID k_twin_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x01 } };
    const GUID k_link_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x02 } };
    // Marks a picture as one of the solid world's: the game draws geometry into it (a set of five
    // or more pictures, or the depth that goes with one). With both eyes drawn the other eye's
    // version is drawn by the other eye's own lists, never copied from the game's eye's.
    const GUID k_scene_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x04 } };

    // ---- a resource's twin -------------------------------------------------------------------
    struct Holder;
    std::mutex s_registry_mtx{};
    std::vector<Holder*> s_registry{};

    struct Holder final : IUnknown {
        std::atomic<ULONG> refs{ 1 };
        ComPtr<ID3D11Resource> twin{};
        ID3D11Resource* orig{ nullptr };          // not owned: this object hangs on it
        std::atomic<bool> dirty{ false };         // the original was written by a step that is not repeated
        std::atomic<bool> scene{ false };         // one of the solid world's pictures (see k_scene_guid)
        std::atomic<uint32_t> generation{ 0 };
        // Speed-ups: while this equals s_share_gen the twin is set aside and everybody reads the
        // original (the step that writes it is left to the game's own eye; see share_output).
        std::atomic<uint32_t> shared_gen{ 0 };
        std::atomic<bool> no_share{ false };      // a repeated step wrote it after all: it keeps its twin
        std::atomic<bool> self_filled{ false };   // the mod writes the twin itself (the shadow projections' table): never copied from the original
        ComPtr<ID3D11Texture2D> stash{};          // the motion picture: as drawn for the other eye, before its values are put right
        std::atomic<bool> clear_seen{ false };   // the game clears this picture (so what it holds before drawing matters)
        // Who last made the twin out of date (k_by_names), and the shader of that step where it
        // had one and a record was being made. For the one-frame record and the comparison: a
        // twin copied again from the game's eye's holds the game's eye's values, which is wrong
        // for anything that depends on the eye.
        std::atomic<uint8_t> by{ 0 };
        std::atomic<uint64_t> by_shader{ 0 };
        std::string what{};
        uint32_t number{ 0 };                     // in order of making; the log uses it
        uint64_t bytes{ 0 };

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
            if (out == nullptr) {
                return E_POINTER;
            }
            if (riid == __uuidof(IUnknown)) {
                *out = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            *out = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG n = --refs;
            if (n == 0) {
                {
                    std::scoped_lock _{ s_registry_mtx };
                    s_registry.erase(std::remove(s_registry.begin(), s_registry.end(), this), s_registry.end());
                }
                if (number != 0) {
                    --s_filter[filter_slot(orig)];
                    --s_live_twins;
                    s_live_bytes -= bytes;
                }
                delete this;
            }
            return n;
        }
    };

    // A view's twin view, with the holder of the resource both belong to. Hangs on the original view.
    struct Link final : IUnknown {
        std::atomic<ULONG> refs{ 1 };
        ComPtr<ID3D11View> twin{};
        Holder* holder{ nullptr };
        // Some buffer outputs carry a hidden counter (how many items have been appended). It is
        // not part of the buffer's contents: copying the buffer does not copy it, and a new
        // buffer's counter holds no usable value. The twin's counter can only be trusted once the
        // game has set the original's to a known value and the same value has been given to the
        // twin (see on_compute_uavs); until then steps that use it are not repeated.
        bool has_counter{ false };
        std::atomic<uint32_t> counter_generation{ 0 };

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
            if (out == nullptr) {
                return E_POINTER;
            }
            if (riid == __uuidof(IUnknown)) {
                *out = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            *out = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG n = --refs;
            if (n == 0) {
                if (holder != nullptr) {
                    holder->Release();
                }
                delete this;
            }
            return n;
        }
    };

    template <typename T> T* private_object(ID3D11DeviceChild* object, const GUID& guid) {
        T* found = nullptr;
        UINT size = sizeof(found);
        if (object == nullptr || FAILED(object->GetPrivateData(guid, &size, &found))) {
            return nullptr;
        }
        return found; // the caller releases it
    }

    Holder* get_holder(ID3D11Resource* resource) {
        auto* h = maybe_twinned(resource) ? private_object<Holder>(resource, k_twin_guid) : nullptr;
        if (h != nullptr) {
            if (const uint32_t shared = h->shared_gen.load(std::memory_order_relaxed); shared != 0) {
                if (shared == s_share_gen.load(std::memory_order_relaxed)) {
                    h->Release();
                    return nullptr; // its twin is set aside: as if it had none
                }
                // The level of speed-ups has changed since: it has its twin again, out of date.
                h->shared_gen.store(0, std::memory_order_relaxed);
                h->dirty.store(true, std::memory_order_relaxed);
            }
        }
        return h;
    }

    // A record of what one frame did with the solid world's pictures (who wrote them, when they
    // were moved across to the other eye), written to the log a few times after the switch is set
    // and at every comparison. Collected only while wanted.
    std::mutex s_record_mtx{};
    std::vector<std::string> s_record{};
    std::atomic<int> s_record_state{ 0 };     // 0 off, 2 collecting this frame
    std::atomic<int> s_records_wanted{ 0 };
    std::atomic<bool> s_record_now{ false };
    uint32_t s_exec_index{ 0 };               // command lists played so far this frame
    bool recording() { return s_record_state.load(std::memory_order_relaxed) == 2; }
    void record(const std::string& line) {
        if (!recording()) {
            return;
        }
        std::scoped_lock _{ s_record_mtx };
        if (s_record.size() < 200 && (s_record.empty() || s_record.back() != line)) {
            s_record.push_back(line);
        }
    }

    // The water's own pictures carry this on top of their kind: they belong to what the depth holds
    // after the water has been drawn into it, not to the solid world underneath.
    const uint8_t k_water_layer = 0x10;

    // 0: not one of the solid world's pictures. 1: one that holds plain colours or directions.
    // 2: one the game packs numbers into. (Only "not 0" and "3" matter now; the rest is told in
    // the records.)
    uint8_t scene_kind(ID3D11Resource* resource) {
        uint8_t mark = 0;
        UINT size = sizeof(mark);
        return (resource != nullptr && SUCCEEDED(resource->GetPrivateData(k_scene_guid, &size, &mark))) ? mark : 0;
    }
    bool scene_resource(ID3D11Resource* resource) { return scene_kind(resource) != 0; }
    // 3: the game's motion picture. Once known as that it stays that (the water's set has it too).
    void mark_scene(ID3D11Resource* resource, uint8_t kind) {
        if (resource == nullptr) {
            return;
        }
        const auto now = scene_kind(resource);
        if (now != kind && now != 3) {
            resource->SetPrivateData(k_scene_guid, sizeof(kind), &kind);
        }
    }
    bool scene_holder(Holder* h) {
        if (h->scene.load(std::memory_order_relaxed)) {
            return true;
        }
        if (scene_resource(h->orig)) {
            h->scene.store(true, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // The depth that goes with the solid world's pictures, as last seen being selected with them
    // (kept alive here, so that the address in s_scene_depth_raw stays this picture's).
    std::mutex s_scene_mtx{};
    ComPtr<ID3D11Texture2D> s_scene_depth{};
    std::atomic<ID3D11Resource*> s_scene_depth_raw{ nullptr };
    // The game's motion picture (third of the solid world's set), kept the same way.
    ComPtr<ID3D11Texture2D> s_scene_motion{};
    std::atomic<ID3D11Resource*> s_scene_motion_raw{ nullptr };
    void fix_twin_motion(ID3D11DeviceContext* context, bool late = false);

    // On the thread that plays the command lists: how far things move between the eyes in the
    // frame being played (pixels per unit of depth value, signed), once a list of that frame has
    // told (see Meta).
    bool s_exec_shift_ok{ false };
    float s_exec_shift{ 0.0f };
    std::string short_name(ID3D11Resource* r) {
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            return "(not a picture)";
        }
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        const auto kind = scene_kind(r);
        const bool depth = r == s_scene_depth_raw.load(std::memory_order_relaxed);
        return std::string{ depth ? "depth" : "f" } + (depth ? "" : std::to_string((int)d.Format)) + ((kind & k_water_layer) != 0 ? "w" : "") +
               ((kind & 0x0F) == 3 ? "(motion)" : "");
    }
    // Set while a twin is only being cleared: what it held before does not matter.
    thread_local bool t_touch_only{ false };
    thread_local uint64_t t_step_hash{ 0 };   // for the record: the shader of the step being looked at

    bool screen_sized(ID3D11Resource* resource) {
        D3D11_RESOURCE_DIMENSION dim{};
        resource->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC d{};
            static_cast<ID3D11Texture2D*>(resource)->GetDesc(&d);
            return screen_family(d.Width, d.Height);
        }
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
            D3D11_TEXTURE3D_DESC d{};
            static_cast<ID3D11Texture3D*>(resource)->GetDesc(&d);
            return screen_family(d.Width, d.Height);
        }
        return false;
    }

    // Does this output make its step worth repeating? 1: it already has a twin; 2: it is one of the
    // screen's sizes; 0: neither.
    int output_kind(ID3D11View* view) {
        if (view == nullptr) {
            return 0;
        }
        ComPtr<ID3D11Resource> resource{};
        view->GetResource(&resource);
        if (resource == nullptr) {
            return 0;
        }
        if (maybe_twinned(resource.Get())) {
            if (auto* h = private_object<Holder>(resource.Get(), k_twin_guid)) {
                h->Release();
                return 1;
            }
        }
        return screen_sized(resource.Get()) ? 2 : 0;
    }

    unsigned bytes_per_pixel(DXGI_FORMAT f) {
        switch (f) {
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM:
            return 1;
        case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
            return 2;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
            return 4;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
            return 8;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return 16;
        default:
            return 0;
        }
    }

    const UINT k_shared_flags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GDI_COMPATIBLE |
                                D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    // A new resource of the same kind and shape. `what` gets a short description for the log.
    ComPtr<ID3D11Resource> make_twin(ID3D11Device* device, ID3D11Resource* resource, std::string& what, uint64_t& bytes) {
        D3D11_RESOURCE_DIMENSION dim{};
        resource->GetType(&dim);
        char text[160]{};
        ComPtr<ID3D11Resource> out{};
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
            ComPtr<ID3D11Buffer> b{};
            if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&b)))) {
                return out;
            }
            D3D11_BUFFER_DESC d{};
            b->GetDesc(&d);
            if (d.Usage == D3D11_USAGE_IMMUTABLE) {
                d.Usage = D3D11_USAGE_DEFAULT;
            }
            d.MiscFlags &= ~k_shared_flags;
            ComPtr<ID3D11Buffer> nb{};
            if (SUCCEEDED(device->CreateBuffer(&d, nullptr, &nb))) {
                out = nb;
            }
            bytes = d.ByteWidth;
            snprintf(text, sizeof(text), "buffer %u bytes (bind 0x%x, usage %d, misc 0x%x)", d.ByteWidth, d.BindFlags, (int)d.Usage, d.MiscFlags);
        } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            ComPtr<ID3D11Texture2D> t{};
            if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&t)))) {
                return out;
            }
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            if (d.Usage == D3D11_USAGE_IMMUTABLE) {
                d.Usage = D3D11_USAGE_DEFAULT;
            }
            d.MiscFlags &= ~k_shared_flags;
            ComPtr<ID3D11Texture2D> nt{};
            if (SUCCEEDED(device->CreateTexture2D(&d, nullptr, &nt))) {
                out = nt;
            }
            bytes = (uint64_t)d.Width * d.Height * std::max(bytes_per_pixel(d.Format), 4u) * d.ArraySize * d.SampleDesc.Count;
            snprintf(text, sizeof(text), "picture %ux%u format %d (%u samples, %u mips, %u layers, bind 0x%x)", d.Width, d.Height, (int)d.Format,
                     d.SampleDesc.Count, d.MipLevels, d.ArraySize, d.BindFlags);
        } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
            ComPtr<ID3D11Texture3D> t{};
            if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&t)))) {
                return out;
            }
            D3D11_TEXTURE3D_DESC d{};
            t->GetDesc(&d);
            if (d.Usage == D3D11_USAGE_IMMUTABLE) {
                d.Usage = D3D11_USAGE_DEFAULT;
            }
            d.MiscFlags &= ~k_shared_flags;
            ComPtr<ID3D11Texture3D> nt{};
            if (SUCCEEDED(device->CreateTexture3D(&d, nullptr, &nt))) {
                out = nt;
            }
            bytes = (uint64_t)d.Width * d.Height * d.Depth * std::max(bytes_per_pixel(d.Format), 4u);
            snprintf(text, sizeof(text), "volume %ux%ux%u format %d (bind 0x%x)", d.Width, d.Height, d.Depth, (int)d.Format, d.BindFlags);
        } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
            ComPtr<ID3D11Texture1D> t{};
            if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&t)))) {
                return out;
            }
            D3D11_TEXTURE1D_DESC d{};
            t->GetDesc(&d);
            if (d.Usage == D3D11_USAGE_IMMUTABLE) {
                d.Usage = D3D11_USAGE_DEFAULT;
            }
            d.MiscFlags &= ~k_shared_flags;
            ComPtr<ID3D11Texture1D> nt{};
            if (SUCCEEDED(device->CreateTexture1D(&d, nullptr, &nt))) {
                out = nt;
            }
            bytes = (uint64_t)d.Width * std::max(bytes_per_pixel(d.Format), 4u);
            snprintf(text, sizeof(text), "strip %u format %d (bind 0x%x)", d.Width, (int)d.Format, d.BindFlags);
        }
        what = text;
        return out;
    }

    // ---- per drawing context -------------------------------------------------------------------
    // REPEAT: steps are looked at one by one and repeated into twins if they have to do with the view.
    // SKIP: not repeated (geometry and depth-only drawing, shared by both eyes).
    // SOLID: the solid world's own geometry, drawn a second time for the other eye by a short path
    // of its own (thousands of steps a frame: only the pictures drawn into and the camera change).
    enum Mode : uint8_t { REPEAT, SKIP, SOLID };

    // Finding the freeze: a step as the marks remember it, and a mark (an event query ended inside a
    // command list while it is recorded; a mark without a query stands for the end of the list).
    struct FindStep {
        char kind;            // 'p' drawing (the shader is the pixel shader), 'c' compute
        uint64_t shader;
        const char* call;     // the Direct3D call, as FrameLog names it
        uint32_t a, b;        // its counts (indices or vertices and instances; groups in x and y; for the indirect calls the offset into the argument buffer)
        uint64_t vs;          // drawing: the vertex shader
        uint32_t args_width;  // indirect calls: the size of the argument buffer used
        uint16_t tw, th;      // drawing: the size of what is drawn into (the depth buffer if there is one)
        uint8_t tfmt, tdepth; // its format; whether that is a depth buffer
        uint8_t args_kind;    // 0 not an indirect call, 1 the counts come from the game's own buffer, 2 from our twin of it, 3 from our copy made at the game's step
    };
    // The counts of an indirect call, copied aside at that point of the list.
    struct FindArg {
        ComPtr<ID3D11Buffer> copy{};  // a small buffer the card copies them into
        uint32_t step{ 0 };           // the step (counted from 1) they belong to
        uint32_t offset{ 0 }, width{ 0 };
        uint64_t buffer{ 0 };         // the game's argument buffer (its address, as a name)
        uint8_t twin{ 0 };            // 0 they came from the game's buffer itself, 1 from our twin of it, 2 from our copy made at the game's step
        uint8_t count{ 0 };           // how many numbers: 3 dispatch, 4 draw, 5 indexed draw
        const char* call{ "?" };
        ComPtr<ID3D11Buffer> source{}; // the buffer they were taken from
        uint32_t at{ 0 };              // and where in it (`offset` is where the game's call has them in its own buffer)
    };
    struct FindMark {
        ComPtr<ID3D11Query> query{};
        uint32_t step{ 0 };              // the number of the last step before it (counted from 1)
        std::vector<FindStep> steps{};   // the steps since the mark before
        std::vector<FindArg> args{};     // (the last mark of a list only) the counts of all its indirect calls
        bool stamp{ false };             // the query reads the card's clock (the profile) instead of being a plain mark
    };

    struct Track {
        std::atomic<ID3D11DeviceContext*> context{ nullptr };
        bool immediate{ false };
        uint8_t mode{ REPEAT };
        int8_t time_kind{ -1 };      // the kind of step last marked for timing in the second list (time_kind())
        // For the watch: the repeated steps of the list being recorded (kind 'c' or 'p' and the shader).
        std::vector<std::pair<char, uint64_t>> watch_shaders{};
        uint32_t watch_repeats{ 0 };
        // Finding the freeze: the marks in the list being recorded, [0] the game's, [1] ours for the other eye.
        std::vector<FindMark> find_marks[2]{};
        std::vector<FindStep> find_since[2]{};
        uint32_t find_steps[2]{};
        std::vector<FindArg> find_args[2]{};
        // The counts of the indirect calls repeated in our list, copied here at the game's own steps
        // (scenetwin::repeat_args): 20 bytes each, counted from 0 in every list.
        ComPtr<ID3D11Buffer> arg_snap{};
        uint32_t arg_slots{ 0 };
        // Speed-ups, level 4 (crop_apply): what the GAME has set on this context (rasterizer state,
        // first scissor rectangle, first viewport), the size of what is being drawn into if that is
        // to be cropped (0 otherwise), and whether our scissor is in force on it and its second context.
        ComPtr<ID3D11RasterizerState> crop_game_rs{};
        D3D11_RECT crop_game_rect{};
        bool crop_game_rect_set{ false };
        float crop_vp[4]{};
        uint32_t crop_w{ 0 }, crop_h{ 0 };
        bool crop_colour{ false };     // what is drawn into is a colour picture (see s_crop_columns)
        bool crop_on{ false };
        int8_t crop_rect_kind{ -1 };   // which rectangles are set: -1 not ours, 0 ours, 1 ours cut down to the game's own
        // For the tripwire: what the GAME's own list holds (30 Nov: twice the oldest unanswered list
        // was one of the game's, and nothing was known about it). Counts of its drawing and compute
        // steps by the mode they fell under, the first few different pictures it draws into, and
        // its first few different compute shaders.
        uint32_t note_draws[3]{}, note_dispatches{ 0 };
        struct NoteTarget {
            uint32_t w, h, format, colours;
            bool depth;
        };
        NoteTarget note_targets[6]{};
        uint32_t note_target_count{ 0 };
        uint64_t note_cs[12]{};
        uint32_t note_cs_count{ 0 };
        // The shared fog's reach: what was put together of both eyes' in this list already (only ever
        // compared, and the second is kept alive by s_sky_pictures).
        struct Reach {
            ID3D11Resource* from;
            ID3D11ShaderResourceView* both;
        };
        Reach reach[3]{};
        // Unordered-access outputs selected together with the pictures to draw into.
        unsigned om_uav_start{ 0 }, om_uav_count{ 0 };
        // For the command list being recorded: twins its repeated steps use, and resources with a
        // twin that its other steps write.
        std::vector<Holder*> uses{};
        std::vector<Holder*> write_first{};  // of those: buffers first touched in this list as a compute step's output (no reference kept)
        std::vector<Holder*> writes{};
        // For the depth-step record: how many steps that are not repeated have written each
        // original so far in the list being recorded (no reference kept: only compared), and
        // which list of this context it is.
        std::vector<std::pair<const Holder*, uint32_t>> list_written{};
        uint32_t list_ordinal{ 0 };
        // ...and how far things move between the eyes in the frame it belongs to (from a camera
        // block of the main view that the list wrote; see patch_pass).
        bool have_shift{ false };
        float shift{ 0.0f };
        bool water{ false };         // the list draws into the water's set of pictures
        bool depth_values{ false };  // the list changes the scene depth's values (not just its stencil)
        // A depth selected for steps that are not repeated: it counts as written once a step comes
        // whose settings let it write the depth or the stencil (decals only test against it).
        ComPtr<ID3D11DepthStencilView> pending_dsv{};
        ComPtr<ID3D11DepthStencilState> pending_seen{};
        // SOLID: what the game selected to draw into, and the twins the second drawing goes into.
        bool solid_ready{ false };
        ComPtr<ID3D11RenderTargetView> solid_orig[8]{}, solid_twin[8]{};
        ComPtr<ID3D11DepthStencilView> solid_orig_dsv{}, solid_twin_dsv{};
        // ...what is known about the shader last seen in each stage (vertex, pixel, geometry, hull, domain),
        struct Lean {
            ComPtr<ID3D11DeviceChild> shader{};
            bool uses_pass{ false };
            bool have_ops{ false };
            shaderlist::CameraOps ops{};
        } lean[5]{};
        // ...the camera block last changed for this list (it stays the same for many steps),
        ID3D11Buffer* lean_pass_orig{ nullptr };
        uint32_t lean_pass_version{ 0 };
        bool lean_pass_ok{ false };
        // ...and what to put back after the second drawing of a step.
        struct Restore {
            uint8_t stage, slot;
            ID3D11Buffer* buffer;
        } restore[24]{};
        unsigned restore_count{ 0 };
        // For the list being recorded, when the solid world's lists are played a second time:
        bool has_solid{ false };     // it draws the solid world
        bool has_other{ false };     // ...and other things too (then it cannot be played twice)
        bool vs_zero{ false };       // the vertex shader's shift is switched off at this point (tessellation)
        uint32_t solid_left{ 0 };    // solid-world steps left to the second playing
        uint32_t solid_lean{ 0 };    // ...and drawn step by step instead
        std::vector<Holder*> solid_holders{};
        // The second context: ours, recording the other eye's version of the list ("second lists").
        ComPtr<ID3D11DeviceContext> second{};
        bool second_live{ false };     // every call the game makes on this context is made on it as well
        bool second_solid{ false };    // it has the solid world's settings selected (twin pictures, the eye's shift)
        bool hull{ false };            // a hull shader is selected (tessellation)
        bool depth_off{ false };       // the depth test is switched off: what is drawn so works on the screen, it has no place in the world
        uint32_t second_steps{ 0 };    // steps issued on it for the list being recorded
        // Speed-ups, level 5: inputs of the second context that hold a repeated step's twin in
        // place of what the game selected there, and whether the pictures selected on it to draw
        // into are a repeated step's (see keep_stage).
        struct Kept {
            uint8_t kind, stage, slot;   // (kind: SubKind, or k_kept_gone for an entry given up)
            ID3D11DeviceChild* orig;     // what the game selected there (a reference is held)
            ID3D11DeviceChild* twin;     // what is selected in its place (a reference is held)
        } kept[k_max_kept]{};
        unsigned kept_count{ 0 };
        bool kept_drawing{ false };    // some of them are inputs of the drawing stages (not only the compute stage's)
        bool kept_targets{ false };
        // The way to the other eye for the frame the list belongs to: in view space (x right, y up,
        // z back), in the world, and the projection that goes with it.
        bool have_move{ false };
        float move_view[3]{};
        float move_world[3]{};
        float move_proj[16]{};
    };
    Track s_tracks[32]{};

    struct Meta {
        std::vector<Holder*> uses{};
        std::vector<Holder*> write_first{};  // of those: buffers first touched in this list as a compute step's output (no reference kept)
        std::vector<Holder*> writes{};
        uint32_t present{ 0 };               // when it was recorded (see forget_unplayed)
        bool have_shift{ false };
        float shift{ 0.0f };
        bool water{ false };
        bool depth_values{ false };
        // The list only draws the solid world and can be played a second time for the other eye.
        bool pure_solid{ false };
        uint32_t solid_steps{ 0 };
        std::vector<Holder*> solid_holders{};
        bool have_eye{ false };
        float eye_value[2]{};        // what the altered vertex shaders add to the position for the other eye
        ComPtr<ID3D11CommandList> second{};   // our list for the other eye, played right after this one
        std::vector<std::pair<char, uint64_t>> watch_shaders{}; // for the watch: its repeated steps' shaders
        uint32_t watch_repeats{ 0 };
        std::vector<FindMark> find_marks{};   // finding the freeze: the marks inside `second`
    };
    std::mutex s_meta_mtx{};
    std::unordered_map<ID3D11CommandList*, Meta*> s_metas{};
    std::atomic<uint32_t> s_meta_count{ 0 };

    // The context's settings are back to Direct3D's own (ClearState, or a list finished).
    void crop_reset(Track& t) {
        t.crop_game_rs.Reset();
        t.crop_game_rect_set = false;
        t.crop_vp[0] = t.crop_vp[1] = t.crop_vp[2] = t.crop_vp[3] = 0.0f;
        t.crop_w = t.crop_h = 0;
        t.crop_colour = false;
        t.crop_on = false;
        t.crop_rect_kind = -1;
    }

    void kept_release(Track::Kept& e) {
        if (e.orig != nullptr) e.orig->Release();
        if (e.twin != nullptr) e.twin->Release();
        e.orig = e.twin = nullptr;
        e.kind = k_kept_gone;
    }
    // Nothing is selected on the second context any more (or it is not used any more).
    void kept_drop_all(Track& t) {
        for (unsigned k = 0; k < t.kept_count; ++k) {
            kept_release(t.kept[k]);
        }
        t.kept_count = 0;
        t.kept_drawing = false;
        t.kept_targets = false;
    }

    void reset_state(Track& t) {
        crop_reset(t);
        kept_drop_all(t);
        t.mode = REPEAT;
        t.om_uav_start = t.om_uav_count = 0;
        t.pending_dsv.Reset();
        t.pending_seen.Reset();
        t.solid_ready = false;
        for (int i = 0; i < 8; ++i) {
            t.solid_orig[i].Reset();
            t.solid_twin[i].Reset();
        }
        t.solid_orig_dsv.Reset();
        t.solid_twin_dsv.Reset();
        t.lean_pass_orig = nullptr;
        t.second_solid = false;
        t.hull = false;
        t.depth_off = false;
    }

    // The water's surface is drawn into a set of five pictures whose fourth holds one 8-bit number.
    bool water_set(unsigned count, ID3D11RenderTargetView* const* targets) {
        if (targets == nullptr || count < 5 || targets[0] == nullptr || targets[3] == nullptr) {
            return false;
        }
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        targets[3]->GetDesc(&d);
        return d.Format == DXGI_FORMAT_R8_UNORM;
    }

    uint8_t classify(unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth) {
        unsigned colour = 0;
        if (targets != nullptr) {
            for (unsigned i = 0; i < count && i < 8; ++i) {
                colour += targets[i] != nullptr ? 1 : 0;
            }
        }
        // Geometry into the solid world's (or the decals', or the water's) set of pictures, and
        // depth-only drawing (depth pass, shadow maps, stencil marking): shared, not repeated.
        if (colour >= 5 || (colour == 0 && depth != nullptr)) {
            if (replay_on()) {
                // The solid world drawn for both eyes. Only the main view's sets (the scene's own
                // size, with the scene's depth): shadow maps and cube maps stay shared.
                if (colour == 0) {
                    ComPtr<ID3D11Resource> r{};
                    depth->GetResource(&r);
                    if (r.Get() == s_scene_depth_raw.load(std::memory_order_relaxed)) {
                        return SOLID;
                    }
                    // Any other depth of the scene's full size is the main view's too. (Which depth
                    // counted as "the scene's" changed during a frame, 29 Nov, and the depth-only
                    // pass, selected at the wrong moment, was left to one eye: black objects.)
                    D3D11_RESOURCE_DIMENSION dim{};
                    if (r != nullptr) {
                        r->GetType(&dim);
                    }
                    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                        D3D11_TEXTURE2D_DESC d{};
                        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
                        if (d.Width != 0 && d.Width == s_scene_w.load(std::memory_order_relaxed) && d.Height == s_scene_h.load(std::memory_order_relaxed) &&
                            d.SampleDesc.Count == 1 && d.ArraySize == 1) {
                            s_depth_other.fetch_add(1, std::memory_order_relaxed);
                            return SOLID;
                        }
                    }
                    // A depth of another size that has a twin: the half-size multisampled depth the
                    // particles are tested against. The game fills it from the scene's depth with a
                    // step that also writes a colour (repeated, so the twin holds the other eye's),
                    // then a depth-only step writes into it. Left to one eye, that step marked the
                    // twin as out of date and the twin was copied from the game's eye's: measured
                    // 29 Nov, 2 pixels of 838,712 differed between the eyes, and smoke in the added
                    // eye was cut by things where the game's eye sees them. Repeated step by step.
                    if (auto* h = get_holder(r.Get())) {
                        h->Release();
                        s_depth_repeat.fetch_add(1, std::memory_order_relaxed);
                        return REPEAT;
                    }
                    return SKIP;
                }
                if (targets[0] != nullptr && targets[1] != nullptr) {
                    ComPtr<ID3D11Resource> r{};
                    targets[0]->GetResource(&r);
                    D3D11_RESOURCE_DIMENSION dim{};
                    r->GetType(&dim);
                    D3D11_TEXTURE2D_DESC d{};
                    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
                    }
                    if (d.Width != 0 && d.Width == s_scene_w.load(std::memory_order_relaxed) && d.Height == s_scene_h.load(std::memory_order_relaxed) &&
                        d.SampleDesc.Count == 1) {
                        // The solid world's own set (colour, 8-bit normals, ...): the short path.
                        // Decals (10-bit normals second) and water read the depth and other
                        // pictures that have twins: those go the ordinary way, step by step.
                        D3D11_RENDER_TARGET_VIEW_DESC v0{}, v1{};
                        targets[0]->GetDesc(&v0);
                        targets[1]->GetDesc(&v1);
                        return (v0.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && v1.Format == DXGI_FORMAT_R8G8B8A8_UNORM) ? SOLID : REPEAT;
                    }
                }
            }
            return SKIP;
        }
        return REPEAT;
    }

    Track* track_of(ID3D11DeviceContext* context) {
        for (auto& t : s_tracks) {
            if (t.context.load(std::memory_order_relaxed) == context) {
                return &t;
            }
        }
        for (auto& t : s_tracks) {
            ID3D11DeviceContext* none = nullptr;
            if (t.context.compare_exchange_strong(none, context)) {
                reset_state(t);
                t.immediate = context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
                // What it is drawing into right now (it may be in the middle of something).
                ID3D11RenderTargetView* rtv[8]{};
                ID3D11DepthStencilView* dsv{};
                context->OMGetRenderTargets(8, rtv, &dsv);
                t.mode = classify(8, rtv, dsv);
                for (auto* v : rtv) {
                    if (v != nullptr) {
                        v->Release();
                    }
                }
                if (dsv != nullptr) {
                    dsv->Release();
                }
                return &t;
            }
        }
        static std::atomic<bool> s_told{ false };
        if (!s_told.exchange(true)) {
            spdlog::warn("[SceneTwin] the game records on more than {} contexts: what the further ones draw is missing for the other eye", std::size(s_tracks));
        }
        return nullptr;
    }

    // The profile: a twin is copied again from its original (bring_up_to_date).
    void prof_note_sync(const Holder* h, bool before_list);

    const char* const k_by_names[]{
        "nothing on file says what wrote the original",
        "the game wrote the original from the processor's side (map or update)",
        "a drawing step that is not repeated drew into the original",
        "a drawing step that is not repeated wrote the original (a depth or its stencil)",
        "a compute step in a list that is not repeated (the solid world's geometry) wrote the original",
        "a copy in a list that is not repeated wrote the original",
        "a step that writes the original was not repeated because a hidden counter was not known for the twin",
        "its step is left to the game's own eye (speed-ups) but a repeated step writes it as well",
    };
    // Why a twin is waiting to be copied again from its original, in words.
    std::string why_out_of_date(const Holder* h) {
        std::string text{};
        if (h->generation.load(std::memory_order_relaxed) != s_generation.load(std::memory_order_relaxed)) {
            text = "not brought up to date since it was made (or since all twins were last marked out of date)";
        }
        if (h->dirty.load(std::memory_order_relaxed) || text.empty()) {
            const uint8_t by = h->by.load(std::memory_order_relaxed);
            text += (text.empty() ? "" : "; ") + std::string{ k_by_names[by < 8 ? by : 0] };
            if (const uint64_t shader = h->by_shader.load(std::memory_order_relaxed); shader != 0) {
                char hash[40]{};
                snprintf(hash, sizeof(hash), ", shader %016llx", (unsigned long long)shader);
                text += hash;
            }
        }
        return text;
    }

    bool needs_sync(const Holder* h) {
        if (h->self_filled.load(std::memory_order_relaxed)) {
            return false;
        }
        return h->dirty.load(std::memory_order_relaxed) || h->generation.load(std::memory_order_relaxed) != s_generation.load(std::memory_order_relaxed);
    }

    // Brings twins up to date with their originals: a plain copy. `mark`: also note them as up to
    // date (only the thread that plays the command lists may).
    // (The solid world's pictures do not come through here while both eyes are drawn: their twins
    // are drawn into by the other eye's own lists. If one does, the other eye gets the game's eye's
    // picture as it is; that is counted, and status() tells.)
    void bring_up_to_date(ID3D11DeviceContext* context, Holder* const* holders, size_t count, bool mark) {
        scenetwin::Guard guard{};
        const bool stereo = s_stereo.load(std::memory_order_relaxed);
        for (size_t i = 0; i < count; ++i) {
            auto* h = holders[i];
            s_scene_copied += (stereo && scene_holder(h)) ? 1 : 0;
            if (recording()) {
                // The one-frame record names every twin that is given the game's eye's contents, and why.
                char where[80]{};
                if (mark) {
                    snprintf(where, sizeof(where), "list %u (before it is played, or by a step issued directly after it)", s_exec_index);
                } else {
                    snprintf(where, sizeof(where), "inside a list (as it was recorded)");
                }
                record("  " + std::string{ where } + ": twin " + std::to_string(h->number) + " (" + h->what + ") copied again from the game's eye's: " + why_out_of_date(h));
            }
            context->CopyResource(h->twin.Get(), h->orig);
            ++s_syncs;
            prof_note_sync(h, mark);
            if (mark) {
                h->dirty.store(false, std::memory_order_relaxed);
                h->generation.store(s_generation.load(std::memory_order_relaxed), std::memory_order_relaxed);
            }
        }
    }

    // On the thread that plays the command lists: bring these twins up to date.
    void sync_now(ID3D11DeviceContext* context, Holder* const* holders, size_t count) {
        bring_up_to_date(context, holders, count, true);
    }

    bool contains(const std::vector<Holder*>& v, const Holder* h) { return std::find(v.begin(), v.end(), h) != v.end(); }

    bool list_shift(Track& t, float& shift);

    // A repeated step refers to this twin.
    void note_use(Track& t, Holder* h) {
        if (t_touch_only) {
            return; // about to be cleared: nothing to bring up to date, nothing for the list to wait for
        }
        if (!t.immediate && recording() && h->scene.load(std::memory_order_relaxed) && !contains(t.uses, h)) {
            char text[160]{};
            snprintf(text, sizeof(text), "  (a list being recorded) first use of %s by a %s, shader %016llx", short_name(h->orig).c_str(), t_why,
                     (unsigned long long)t_step_hash);
            record(text);
        }
        if (t.immediate) {
            if (s_motion_fix_pending.load(std::memory_order_relaxed) && h->orig == s_scene_motion_raw.load(std::memory_order_relaxed)) {
                fix_twin_motion(t.context.load(std::memory_order_relaxed));
            }
            // Played as it is issued: bring the twin up to date right here if needed.
            if (needs_sync(h)) {
                sync_now(t.context.load(std::memory_order_relaxed), &h, 1);
            }
            return;
        }
        if (t.mode == REPEAT && t.solid_left != 0 && h->orig == s_scene_motion_raw.load(std::memory_order_relaxed)) {
            s_motion_mixed.fetch_add(1, std::memory_order_relaxed);
        }
        bool buffer_output = false;
        if (t_use_write) {
            D3D11_RESOURCE_DIMENSION dim{};
            h->orig->GetType(&dim);
            buffer_output = dim == D3D11_RESOURCE_DIMENSION_BUFFER;
        }
        const bool no_copy = buffer_output && speedup(scenetwin::k_fewer_copies);
        if (const auto it = std::find(t.writes.begin(), t.writes.end(), h); it != t.writes.end() && no_copy) {
            // (Speed-ups, level 3: our step writes it; it stays in the list's "written" so that it
            // still counts as out of date for a later list that reads it first.)
            s_sync_skipped.fetch_add(1, std::memory_order_relaxed);
        } else if (it != t.writes.end()) {
            // Earlier in this same command list a step that is not repeated wrote the original.
            // Within one list the order of recording is the order of playing, so the twin can be
            // brought up to date right here. (The flags are left alone: they belong to the thread
            // that plays the lists.)
            float shift = 0.0f;
            list_shift(t, shift); // (the list's own eye shift is settled at this point, as it always was)
            bring_up_to_date(t.context.load(std::memory_order_relaxed), &h, 1, false);
            t.writes.erase(it);
            h->Release();
            if (s_mixed.fetch_add(1) < 12) {
                spdlog::info("[SceneTwin] a command list writes the original of a twin and then uses the twin (brought up to date in place): {}", h->what);
            }
        }
        if (!contains(t.uses, h)) {
            h->AddRef();
            t.uses.push_back(h);
            if (buffer_output) {
                t.write_first.push_back(h);
            }
        }
    }

    // A step that is not repeated writes to a resource that has a twin.
    // `values`: for the scene depth, whether its depth values may change (false: only its stencil).
    // `by`: what kind of step it is (k_by_names; 0: leave what is on file), `shader`: its shader, if known.
    void note_write(Track& t, Holder* h, bool values = true, uint8_t by = 0, uint64_t shader = 0) {
        if (by != 0) {
            h->by.store(by, std::memory_order_relaxed);
            h->by_shader.store(shader, std::memory_order_relaxed);
        }
        const bool depth_changes = values && h->orig == s_scene_depth_raw.load(std::memory_order_relaxed);
        if (t.immediate) {
            h->dirty.store(true, std::memory_order_relaxed);
            if (h->scene.load(std::memory_order_relaxed) && recording()) {
                record("  after " + std::to_string(s_exec_index) + " lists: a step that is not repeated (not in a list) wrote " + short_name(h->orig) +
                       (h->orig == s_scene_depth_raw.load(std::memory_order_relaxed) && !values ? " (stencil only)" : ""));
            }
            return;
        }
        if (depth_changes) {
            t.depth_values = true;
        }
        {
            auto it = std::find_if(t.list_written.begin(), t.list_written.end(), [h](const auto& e) { return e.first == h; });
            if (it == t.list_written.end()) {
                t.list_written.emplace_back(h, 1u);
            } else {
                ++it->second;
            }
        }
        if (!contains(t.writes, h)) {
            h->AddRef();
            t.writes.push_back(h);
        }
    }

    // ---- speed-ups, level 4: what no eye is shown is not drawn ----
    Track* cached_track(ID3D11DeviceContext* context);
    // The same rasterizer state with the scissor on (kept alive by the game's state, or for good
    // when the game has none selected). `own`: the game's state has the scissor on by itself.
    ID3D11RasterizerState* crop_scissored(ID3D11RasterizerState* state, ID3D11Device* device, bool& own) {
        own = false;
        if (state == nullptr) {
            static std::mutex s_mtx{};
            static ComPtr<ID3D11RasterizerState> s_default{};
            std::scoped_lock _{ s_mtx };
            if (s_default == nullptr) {
                D3D11_RASTERIZER_DESC d{};
                d.FillMode = D3D11_FILL_SOLID;
                d.CullMode = D3D11_CULL_BACK;
                d.DepthClipEnable = TRUE;
                d.ScissorEnable = TRUE;
                device->CreateRasterizerState(&d, &s_default);
            }
            return s_default.Get();
        }
        ID3D11RasterizerState* twin = nullptr;
        UINT size = sizeof(twin);
        if (SUCCEEDED(state->GetPrivateData(k_crop_guid, &size, &twin)) && twin != nullptr) {
            twin->Release(); // (the game's state keeps it)
            own = twin == state;
            return twin;
        }
        D3D11_RASTERIZER_DESC d{};
        state->GetDesc(&d);
        if (d.ScissorEnable) {
            state->SetPrivateDataInterface(k_crop_guid, state);
            own = true;
            return state;
        }
        d.ScissorEnable = TRUE;
        ComPtr<ID3D11RasterizerState> made{};
        if (FAILED(device->CreateRasterizerState(&d, &made)) || made == nullptr) {
            return nullptr;
        }
        state->SetPrivateDataInterface(k_crop_guid, made.Get());
        s_crop_states_made.fetch_add(1, std::memory_order_relaxed);
        return made.Get();
    }
    // The edges lie on whole blocks of the full-size picture, and a half-size picture's edges are
    // the full-size ones halved. (29 Dec, the volcano: the full-size pictures began at column 385
    // and the half-size ones at 192, which is 384. What is see-through is drawn at half size and
    // copied back, so column 384 got it on top of a background nobody had drawn: a streak some 250
    // times too bright, which the glow around bright things then spread.)
    D3D11_RECT crop_rect(int eye, uint32_t w, uint32_t h) {
        const uint32_t scene_w = (std::max)(s_scene_w.load(std::memory_order_relaxed), (UINT)1);
        const LONG part = (LONG)(std::max)(1u, (scene_w + w / 2) / (std::max)(w, 1u)); // 1 full size, 2 half size...
        const float W = (float)((LONG)w * part), H = (float)((LONG)h * part);
        const auto low = [part](float at) { return (LONG)std::floor((std::floor(at) - (float)k_crop_margin) / (float)k_crop_block) * k_crop_block / part; };
        const auto high = [part](float at) { return ((LONG)std::ceil((std::ceil(at) + (float)k_crop_margin) / (float)k_crop_block) * k_crop_block + part - 1) / part; };
        const float x0 = s_crop[eye][0].load(std::memory_order_relaxed), x1 = s_crop[eye][1].load(std::memory_order_relaxed);
        const float y0 = s_crop[eye][2].load(std::memory_order_relaxed), y1 = s_crop[eye][3].load(std::memory_order_relaxed);
        D3D11_RECT r{};
        r.left = std::clamp(low(x0 * W), (LONG)0, (LONG)w);
        r.right = std::clamp(high(x1 * W), (LONG)0, (LONG)w);
        r.top = std::clamp(low(y0 * H), (LONG)0, (LONG)h);
        r.bottom = std::clamp(high(y1 * H), (LONG)0, (LONG)h);
        return r;
    }
    // The same for what is drawn into now: the game's eye keeps all its columns unless they are to be
    // left out of it too, and always in pictures that are not plainly colour.
    D3D11_RECT crop_rect_for(const Track& t, int eye) {
        D3D11_RECT r = crop_rect(eye, t.crop_w, t.crop_h);
        if (eye == 0 && !(t.crop_colour && s_crop_columns_now.load(std::memory_order_relaxed))) {
            r.left = 0;
            r.right = (LONG)t.crop_w;
        }
        return r;
    }
    // The rectangle in force for one eye on a context whose drawing is being cropped (the game's
    // eye 0, the other eye 1), cut down to the game's own rectangle where that applies.
    D3D11_RECT crop_rect_now(const Track& t, int eye) {
        D3D11_RECT x = crop_rect_for(t, eye);
        if (t.crop_rect_kind == 1) {
            x.left = (std::max)(x.left, t.crop_game_rect.left);
            x.top = (std::max)(x.top, t.crop_game_rect.top);
            x.right = (std::max)(x.left, (std::min)(x.right, t.crop_game_rect.right));
            x.bottom = (std::max)(x.top, (std::min)(x.bottom, t.crop_game_rect.bottom));
        }
        return x;
    }
    // A repeated step issued on the GAME's own context (no second context is recording there):
    // the scissor on it is the game's eye's part of the picture, and the repeat draws the other
    // eye's picture. (30 Nov, with level 4: "the sky flickering in the very right part of
    // the right eye": some step of the other eye was being cut to the game's eye's part, so the
    // other eye's right-hand 13% only got it in the one frame in 32 that is drawn whole.)
    void crop_for_repeat(Track* t, ID3D11DeviceContext* context, bool compute, int eye) {
        if (t == nullptr || !t->crop_on || compute || context == t->second.Get()) {
            return;
        }
        const D3D11_RECT r = crop_rect_now(*t, eye);
        context->RSSetScissorRects(1, &r); // (t_inside is set by begin_repeat until end_repeat is done)
        s_crop_same_context.fetch_add(eye == 1 ? 1 : 0, std::memory_order_relaxed);
    }

    // Something the cropping depends on has changed on `context` (one the game records a list
    // on). `state_asked`: the game has just asked for t.crop_game_rs and it is not selected yet.
    // Returns true if a rasterizer state was selected here (on the context and its second one).
    bool crop_apply(Track& t, ID3D11DeviceContext* context, bool state_asked) {
        const bool full_view = t.crop_w != 0 && std::fabs(t.crop_vp[0]) < 0.5f && std::fabs(t.crop_vp[1]) < 0.5f && std::fabs(t.crop_vp[2] - (float)t.crop_w) < 1.5f &&
                               std::fabs(t.crop_vp[3] - (float)t.crop_h) < 1.5f;
        const bool want = full_view && !t.immediate && speedup(scenetwin::k_shown_only) && s_crop_ok.load(std::memory_order_relaxed);
        if (!want && !t.crop_on) {
            return false;
        }
        ID3D11DeviceContext* second = t.second_live ? t.second.Get() : nullptr;
        const bool was = t_inside;
        t_inside = true;
        bool selected = false;
        if (!want) {
            // Back to what the game has set.
            context->RSSetState(t.crop_game_rs.Get());
            context->RSSetScissorRects(t.crop_game_rect_set ? 1 : 0, t.crop_game_rect_set ? &t.crop_game_rect : nullptr);
            if (second != nullptr) {
                second->RSSetState(t.crop_game_rs.Get());
                second->RSSetScissorRects(t.crop_game_rect_set ? 1 : 0, t.crop_game_rect_set ? &t.crop_game_rect : nullptr);
            }
            t.crop_on = false;
            t.crop_rect_kind = -1;
            selected = true;
        } else {
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            bool own = false;
            ID3D11RasterizerState* rs = device != nullptr ? crop_scissored(t.crop_game_rs.Get(), device.Get(), own) : nullptr;
            if (rs != nullptr) {
                if (state_asked || !t.crop_on) {
                    context->RSSetState(rs);
                    if (second != nullptr) {
                        second->RSSetState(rs);
                    }
                    selected = true;
                }
                const int8_t kind = own && t.crop_game_rect_set ? 1 : 0;
                if (!t.crop_on || t.crop_rect_kind != kind) {
                    D3D11_RECT r[2]{ crop_rect_for(t, 0), crop_rect_for(t, 1) };
                    if (r[0].left > 0 || r[0].right < (LONG)t.crop_w) {
                        s_columns_sets.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (kind == 1) {
                        for (auto& x : r) {
                            x.left = (std::max)(x.left, t.crop_game_rect.left);
                            x.top = (std::max)(x.top, t.crop_game_rect.top);
                            x.right = (std::max)(x.left, (std::min)(x.right, t.crop_game_rect.right));
                            x.bottom = (std::max)(x.top, (std::min)(x.bottom, t.crop_game_rect.bottom));
                        }
                    }
                    context->RSSetScissorRects(1, &r[0]);
                    if (second != nullptr) {
                        second->RSSetScissorRects(1, &r[1]);
                    }
                    t.crop_rect_kind = kind;
                    s_crop_sets.fetch_add(1, std::memory_order_relaxed);
                }
                t.crop_on = true;
            }
        }
        t_inside = was;
        return selected;
    }

    // Speed-ups: a step is left to the game's own eye, and this is one of the things it writes.
    // If it has a twin, the twin is set aside: every step of ours reads the original from now on.
    void share_output(Track& t, ID3D11Resource* resource) {
        auto* h = resource != nullptr && maybe_twinned(resource) ? private_object<Holder>(resource, k_twin_guid) : nullptr;
        if (h == nullptr) {
            return;
        }
        if (h->no_share.load(std::memory_order_relaxed)) {
            note_write(t, h, true, 7); // (kept its twin: copied from the original before its next use)
        } else {
            h->shared_gen.store(s_share_gen.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }
        h->Release();
    }
    // ...and a repeated step writes such a thing after all: it has its twin back, out of date, and
    // keeps it from now on. nullptr if the resource has no holder at all. The caller releases it.
    Holder* take_back_shared(ID3D11Resource* resource) {
        auto* h = maybe_twinned(resource) ? private_object<Holder>(resource, k_twin_guid) : nullptr;
        if (h == nullptr) {
            return nullptr;
        }
        h->shared_gen.store(0, std::memory_order_relaxed);
        h->no_share.store(true, std::memory_order_relaxed);
        h->dirty.store(true, std::memory_order_relaxed);
        if (s_share_undone.fetch_add(1, std::memory_order_relaxed) < 16) {
            spdlog::info("[SceneTwin] speed-ups: a repeated step writes {} although the step that makes it is left to the game's own eye; it keeps its twin (copied from the "
                         "original before each use)",
                         h->what);
        }
        return h;
    }

    // The holder of `resource`, made (with a twin holding a copy of what the original holds at this
    // point of the command stream) if there is none yet. The caller releases it.
    Holder* ensure_holder(ID3D11DeviceContext* context, ID3D11Resource* resource, const char* why) {
        if (auto* h = get_holder(resource)) {
            return h;
        }
        static std::mutex s_create_mtx{};
        std::scoped_lock _{ s_create_mtx };
        if (auto* h = get_holder(resource)) {
            return h;
        }
        if (auto* h = take_back_shared(resource)) {
            return h;
        }
        ComPtr<ID3D11Device> device{};
        resource->GetDevice(&device);
        std::string what{};
        uint64_t bytes = 0;
        auto twin = make_twin(device.Get(), resource, what, bytes);
        if (twin == nullptr) {
            if (s_failed.fetch_add(1) < 12) {
                spdlog::info("[SceneTwin] could not make a twin for {}", what.empty() ? "a resource of unknown kind" : what);
            }
            return nullptr;
        }
        auto* h = new Holder{};
        h->twin = twin;
        h->orig = resource;
        h->what = what;
        h->generation = s_generation.load();
        // The copy that fills the new twin is recorded below, in the command list being recorded
        // on this thread. Another thread may at this moment be recording a list that already uses
        // the twin and that is played EARLIER; it would read a twin nobody has written yet. Marking
        // the twin as out of date makes whichever list uses it first copy it from the original
        // before it is played. (Suspected cause of the graphics card hanging once, in the first
        // frame after switching on.)
        h->dirty = true;
        const auto n = s_twins.fetch_add(1) + 1;
        h->number = n;
        h->bytes = bytes;
        ++s_filter[filter_slot(resource)];
        ++s_live_twins;
        s_live_bytes += bytes;
        if (FAILED(resource->SetPrivateDataInterface(k_twin_guid, h))) {
            h->Release();
            ++s_failed;
            return nullptr;
        }
        {
            std::scoped_lock __{ s_registry_mtx };
            s_registry.push_back(h);
        }
        if (s_stereo.load(std::memory_order_relaxed) && scene_resource(resource)) {
            // A picture of the solid world: its twin is the other eye's version, and the other
            // eye's own lists draw it. Nothing "makes" it before that: it holds whatever the memory
            // held until our list has drawn all over it, and the game's clear of the original may
            // have come before the twin existed. On 30 Nov 00:26 the card stuck, in the game world,
            // right after one such twin was made (a new depth picture of the scene's size, five
            // seconds after a load): leftover depth values going into the steps that work from the
            // depth (the fog's cells and their counts). So the twin starts as a copy of the
            // original as it stands here in the game's list (cleared, as a rule), and our lists
            // are left unplayed for a few frames as after a load.
            h->scene = true;
            {
                scenetwin::Guard guard{};
                context->CopyResource(twin.Get(), resource);
            }
            if (s_hold_frames.load(std::memory_order_relaxed) < 3) {
                s_hold_frames.store(3, std::memory_order_relaxed);
            }
            s_holds.fetch_add(1, std::memory_order_relaxed);
            if (s_find.load(std::memory_order_relaxed) && s_watch_frames.load(std::memory_order_relaxed) < 6) {
                s_watch_frames.store(6, std::memory_order_relaxed);
            }
            spdlog::info("[SceneTwin] a twin of one of the scene's own pictures was made (twin {}); our lists are not played for 3 frames", n);
        } else {
            scenetwin::Guard guard{};
            context->CopyResource(twin.Get(), resource);
        }
        s_twin_bytes += bytes;
        if (s_twins_this_present.fetch_add(1, std::memory_order_relaxed) + 1 == 40) {
            const bool watch = s_find.load(std::memory_order_relaxed);
            if (watch) {
                s_watch_frames.store(10, std::memory_order_relaxed);
            }
            s_hold_frames.store(4, std::memory_order_relaxed);
            s_holds.fetch_add(1, std::memory_order_relaxed);
            spdlog::info("[SceneTwin] 40 twins made since the last present (twin {} now); our lists are not played for 4 frames{}", n,
                         watch ? ", and every command list is announced and timed for the next frames" : "");
        }
        if (n <= 600) {
            spdlog::info("[SceneTwin] twin {}: {} ({}{})", n, what, h->scene.load() ? "solid world; " : "first written by a repeated ", why);
        } else if (n == 601) {
            spdlog::info("[SceneTwin] more than 600 twins made; further ones are not listed");
        }
        return h;
    }

    bool counter_ready(const Link* l) {
        return !l->has_counter || l->counter_generation.load(std::memory_order_relaxed) == s_generation.load(std::memory_order_relaxed);
    }
    void note_counter(Link*, ID3D11RenderTargetView*) {}
    void note_counter(Link*, ID3D11DepthStencilView*) {}
    void note_counter(Link*, ID3D11ShaderResourceView*) {}
    void note_counter(Link* l, ID3D11UnorderedAccessView* view) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        view->GetDesc(&d);
        l->has_counter = d.ViewDimension == D3D11_UAV_DIMENSION_BUFFER && (d.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)) != 0;
    }

    ComPtr<ID3D11View> make_view(ID3D11Device* device, ID3D11RenderTargetView* view, ID3D11Resource* twin) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        view->GetDesc(&d);
        ComPtr<ID3D11RenderTargetView> v{};
        device->CreateRenderTargetView(twin, &d, &v);
        return v;
    }
    ComPtr<ID3D11View> make_view(ID3D11Device* device, ID3D11DepthStencilView* view, ID3D11Resource* twin) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        view->GetDesc(&d);
        ComPtr<ID3D11DepthStencilView> v{};
        device->CreateDepthStencilView(twin, &d, &v);
        return v;
    }
    ComPtr<ID3D11View> make_view(ID3D11Device* device, ID3D11UnorderedAccessView* view, ID3D11Resource* twin) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        view->GetDesc(&d);
        ComPtr<ID3D11UnorderedAccessView> v{};
        device->CreateUnorderedAccessView(twin, &d, &v);
        return v;
    }
    ComPtr<ID3D11View> make_view(ID3D11Device* device, ID3D11ShaderResourceView* view, ID3D11Resource* twin) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        view->GetDesc(&d);
        ComPtr<ID3D11ShaderResourceView> v{};
        device->CreateShaderResourceView(twin, &d, &v);
        return v;
    }

    std::mutex s_link_mtx{};

    // The twin of a view (on the twin of its resource), or nullptr if the resource has no twin and
    // `create` is not set. Notes the use. The caller releases the link.
    template <typename V> Link* link_for(ID3D11DeviceContext* context, V* view, Track& t, bool create, const char* why) {
        if (auto* l = private_object<Link>(view, k_link_guid)) {
            // Speed-ups: the twin may be set aside (share_output). Found 30 Nov in the author's headset:
            // this short way round did not look, so a step that had used the twin before went on
            // reading it although nothing wrote it any more. The other eye's clouds froze at the
            // moment level 1 was switched on and drifted away from the game's over the next minute
            // (the unattended check looked 12 frames after the switch and saw nothing).
            if (const uint32_t shared = l->holder->shared_gen.load(std::memory_order_relaxed); shared != 0) {
                const bool current = shared == s_share_gen.load(std::memory_order_relaxed);
                if (current && !create) {
                    l->Release();
                    return nullptr; // as if it had no twin: the step reads the original
                }
                // The level has changed since, or a repeated step writes it after all: a twin
                // again, out of date (and in the second case it keeps its twin from now on).
                l->holder->shared_gen.store(0, std::memory_order_relaxed);
                l->holder->dirty.store(true, std::memory_order_relaxed);
                if (current) {
                    l->holder->no_share.store(true, std::memory_order_relaxed);
                    if (s_share_undone.fetch_add(1, std::memory_order_relaxed) < 16) {
                        spdlog::info("[SceneTwin] speed-ups: a repeated step writes {} although the step that makes it is left to the game's own eye; it keeps its twin (copied "
                                     "from the original before each use)",
                                     l->holder->what);
                    }
                }
            }
            note_use(t, l->holder);
            return l;
        }
        ComPtr<ID3D11Resource> resource{};
        view->GetResource(&resource);
        if (resource == nullptr) {
            return nullptr;
        }
        Holder* h = create ? ensure_holder(context, resource.Get(), why) : get_holder(resource.Get());
        if (h == nullptr && !create && s_stereo.load(std::memory_order_relaxed) && scene_resource(resource.Get())) {
            // A repeated step looks at one of the solid world's pictures: it gets the other eye's.
            h = ensure_holder(context, resource.Get(), "read by a repeated step");
        }
        if (h == nullptr) {
            return nullptr;
        }
        // Several threads record command lists at the same time, and all of the solid world's lists
        // select the same pictures: two of them can come here for the same view at the same moment.
        // Without the lock each hung a link of its own on the view, the second replacing the first,
        // and the first thread was left holding a twin view that had just been destroyed (the crash
        // of 28 Nov 11:49, inside Direct3D, the instant the second lists were switched on).
        Link* l = nullptr;
        {
            std::scoped_lock link_lock{ s_link_mtx };
            l = private_object<Link>(view, k_link_guid);
            if (l != nullptr) {
                h->Release(); // another thread made it in the meantime; its link holds the holder
            } else {
                ComPtr<ID3D11Device> device{};
                resource->GetDevice(&device);
                auto twin_view = make_view(device.Get(), view, h->twin.Get());
                if (twin_view == nullptr) {
                    if (s_failed.fetch_add(1) < 12) {
                        spdlog::info("[SceneTwin] could not make a view on the twin of {}", h->what);
                    }
                    h->Release();
                    return nullptr;
                }
                l = new Link{};
                l->twin = twin_view;
                l->holder = h; // the link keeps our reference
                note_counter(l, view);
                if (FAILED(view->SetPrivateDataInterface(k_link_guid, l))) {
                    // Callers rely on the view keeping the link (and so the twin view) alive.
                    if (s_failed.fetch_add(1) < 12) {
                        spdlog::info("[SceneTwin] could not hang the twin view on a view of {}", h->what);
                    }
                    l->Release(); // releases the holder too
                    return nullptr;
                }
            }
        }
        note_use(t, l->holder);
        return l;
    }

    // ---- shader stages: inputs that may have twins ----------------------------------------------
    using GetSrvFn = void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(UINT, UINT, ID3D11ShaderResourceView**);
    using SetSrvFn = void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(UINT, UINT, ID3D11ShaderResourceView* const*);
    using GetCbFn = void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(UINT, UINT, ID3D11Buffer**);
    using SetCbFn = void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(UINT, UINT, ID3D11Buffer* const*);
    struct Stage {
        GetSrvFn get_srv;
        SetSrvFn set_srv;
        GetCbFn get_cb;
        SetCbFn set_cb;
    };
    enum { ST_VS, ST_PS, ST_GS, ST_HS, ST_DS, ST_CS };
    const Stage k_stage[6]{
        { &ID3D11DeviceContext::VSGetShaderResources, &ID3D11DeviceContext::VSSetShaderResources, &ID3D11DeviceContext::VSGetConstantBuffers,
          &ID3D11DeviceContext::VSSetConstantBuffers },
        { &ID3D11DeviceContext::PSGetShaderResources, &ID3D11DeviceContext::PSSetShaderResources, &ID3D11DeviceContext::PSGetConstantBuffers,
          &ID3D11DeviceContext::PSSetConstantBuffers },
        { &ID3D11DeviceContext::GSGetShaderResources, &ID3D11DeviceContext::GSSetShaderResources, &ID3D11DeviceContext::GSGetConstantBuffers,
          &ID3D11DeviceContext::GSSetConstantBuffers },
        { &ID3D11DeviceContext::HSGetShaderResources, &ID3D11DeviceContext::HSSetShaderResources, &ID3D11DeviceContext::HSGetConstantBuffers,
          &ID3D11DeviceContext::HSSetConstantBuffers },
        { &ID3D11DeviceContext::DSGetShaderResources, &ID3D11DeviceContext::DSSetShaderResources, &ID3D11DeviceContext::DSGetConstantBuffers,
          &ID3D11DeviceContext::DSSetConstantBuffers },
        { &ID3D11DeviceContext::CSGetShaderResources, &ID3D11DeviceContext::CSSetShaderResources, &ID3D11DeviceContext::CSGetConstantBuffers,
          &ID3D11DeviceContext::CSSetConstantBuffers },
    };

    // The shader selected for a stage (nullptr if none).
    ComPtr<ID3D11DeviceChild> stage_shader(ID3D11DeviceContext* context, int stage) {
        switch (stage) {
        case ST_VS: { ComPtr<ID3D11VertexShader> x{}; context->VSGetShader(&x, nullptr, nullptr); return x; }
        case ST_PS: { ComPtr<ID3D11PixelShader> x{}; context->PSGetShader(&x, nullptr, nullptr); return x; }
        case ST_GS: { ComPtr<ID3D11GeometryShader> x{}; context->GSGetShader(&x, nullptr, nullptr); return x; }
        case ST_HS: { ComPtr<ID3D11HullShader> x{}; context->HSGetShader(&x, nullptr, nullptr); return x; }
        case ST_DS: { ComPtr<ID3D11DomainShader> x{}; context->DSGetShader(&x, nullptr, nullptr); return x; }
        default: { ComPtr<ID3D11ComputeShader> x{}; context->CSGetShader(&x, nullptr, nullptr); return x; }
        }
    }

    // Which input slots the stage's shader really refers to. The game keeps shared tables selected
    // for every step whether the shader uses them or not, so "is selected" says nothing. When the
    // shader was created before the listing ran (or the listing is off), every slot counts.
    struct StageUse {
        bool bound{ false };
        bool known{ false };
        shaderlist::Use use{};
        bool have_ops{ false };
        shaderlist::CameraOps ops{};
    };
    StageUse stage_use(ID3D11DeviceContext* context, int stage) {
        StageUse u{};
        const auto shader = stage_shader(context, stage);
        u.bound = shader != nullptr;
        if (u.bound) {
            u.known = shaderlist::use_of(shader.Get(), u.use);
            u.have_ops = s_camera.load(std::memory_order_relaxed) && shaderlist::camera_ops_of(shader.Get(), u.ops);
        }
        return u;
    }
    bool input_used(const StageUse& u, unsigned slot) { return !u.known || ((u.use.inputs[slot / 64] >> (slot % 64)) & 1) != 0; }
    bool constant_used(const StageUse& u, unsigned slot) { return !u.known || ((u.use.constants >> slot) & 1) != 0; }

    // A picture of a few pixels at most (the 1x1 picture that holds the measured brightness of the
    // scene, for one). These are never given twins: both passes use the one the first pass made.
    // (Left alone, the brightness chain drags a table that every lighting shader reads into the
    // second pass, and with it most of the game's view-independent work.)
    bool tiny_output(ID3D11View* view) {
        ComPtr<ID3D11Resource> resource{};
        view->GetResource(&resource);
        D3D11_RESOURCE_DIMENSION dim{};
        if (resource == nullptr) {
            return false;
        }
        resource->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            return false;
        }
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&d);
        return (uint64_t)d.Width * d.Height <= 16;
    }

    // The number of the first twin among the inputs a stage's shader really uses, or 0 if none.
    uint32_t twinned_input(ID3D11DeviceContext* context, int stage, const StageUse& u) {
        ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
        (context->*k_stage[stage].get_srv)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
        uint32_t found = 0;
        for (unsigned slot = 0; slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++slot) {
            auto* v = views[slot];
            if (v == nullptr) {
                continue;
            }
            if (found == 0 && input_used(u, slot)) {
                ComPtr<ID3D11Resource> resource{};
                v->GetResource(&resource);
                if (auto* h = get_holder(resource.Get())) {
                    found = h->number;
                    h->Release();
                }
            }
            v->Release();
        }
        return found;
    }

    enum SubKind : uint8_t { SUB_SRV, SUB_CB, SUB_VB, SUB_IB };
    struct Sub {
        uint8_t kind;
        uint8_t stage;
        uint8_t slot;
        IUnknown* orig;   // holds a reference until it is put back
        UINT a, b;
    };
    const unsigned k_max_subs = 192;
}

struct scenetwin::Step {
    bool compute{ false };
    Track* track{ nullptr };
    ID3D11RenderTargetView* rtv[8]{};
    ID3D11DepthStencilView* dsv{ nullptr };
    ID3D11UnorderedAccessView* uav[8]{};
    Link* rt_link[8]{};
    Link* ds_link{ nullptr };
    Link* uav_link[8]{};
    unsigned uav_start{ 0 }, uav_count{ 0 };
    UINT uav_counts[8]{};
    Sub subs[k_max_subs];
    unsigned sub_count{ 0 };
    StageUse use[6]{};
    bool ui_flat{ false };                // a flat step of the HUD, drawn onto the panel's picture by the game's own call
    bool ui_step{ false };                // any step into the HUD's picture (flat parts and markers)
    bool ui_marker{ false };              // an object marker, drawn as the game's own camera sees it (see marker_pass)
    ID3D11Buffer* pass_orig{ nullptr };   // the game's camera block last patched for this step...
    ID3D11Buffer* pass_twin{ nullptr };   // ...and our patched copy of it
    bool kept{ false };                   // speed-ups, level 5: its settings stay selected (see keep_stage)
    bool sorts_depths{ false };           // it sorts the picture of distances into small squares (see open_depths)
};

namespace {
    thread_local scenetwin::Step t_step{};

    void clear_step(scenetwin::Step& s) {
        for (int i = 0; i < 8; ++i) {
            s.rtv[i] = nullptr;
            s.uav[i] = nullptr;
            s.rt_link[i] = nullptr;
            s.uav_link[i] = nullptr;
            s.uav_counts[i] = 0xFFFFFFFF;
        }
        s.dsv = nullptr;
        s.ds_link = nullptr;
        s.ui_flat = false;
        s.ui_step = false;
        s.ui_marker = false;
        s.uav_start = s.uav_count = 0;
        s.sub_count = 0;
        s.track = nullptr;
        s.pass_orig = s.pass_twin = nullptr;
        s.kept = false;
        s.sorts_depths = false;
        for (auto& u : s.use) {
            u = {};
        }
    }

    void release_step(scenetwin::Step& s) {
        for (int i = 0; i < 8; ++i) {
            if (s.rtv[i] != nullptr) s.rtv[i]->Release();
            if (s.uav[i] != nullptr) s.uav[i]->Release();
            if (s.rt_link[i] != nullptr) s.rt_link[i]->Release();
            if (s.uav_link[i] != nullptr) s.uav_link[i]->Release();
        }
        if (s.dsv != nullptr) s.dsv->Release();
        if (s.ds_link != nullptr) s.ds_link->Release();
        clear_step(s);
    }

    // Can a step with these settings change the depth picture (1) or its stencil (2)?
    unsigned depth_write_bits(ID3D11DepthStencilState* state, ID3D11DepthStencilView* dsv) {
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = TRUE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        if (state != nullptr) {
            state->GetDesc(&dd);
        }
        D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
        dsv->GetDesc(&vd);
        const bool depth = dd.DepthEnable && dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL && (vd.Flags & D3D11_DSV_READ_ONLY_DEPTH) == 0;
        const auto changes = [](const D3D11_DEPTH_STENCILOP_DESC& o) {
            return o.StencilFailOp != D3D11_STENCIL_OP_KEEP || o.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP || o.StencilPassOp != D3D11_STENCIL_OP_KEEP;
        };
        const bool stencil = dd.StencilEnable && dd.StencilWriteMask != 0 && (changes(dd.FrontFace) || changes(dd.BackFace)) &&
                             (vd.Flags & D3D11_DSV_READ_ONLY_STENCIL) == 0;
        return (depth ? 1u : 0u) | (stencil ? 2u : 0u);
    }
    bool writes_depth(ID3D11DeviceContext* context, ID3D11DepthStencilView* dsv) {
        ComPtr<ID3D11DepthStencilState> state{};
        UINT ref{};
        context->OMGetDepthStencilState(&state, &ref);
        return depth_write_bits(state.Get(), dsv) != 0;
    }

    // A step that is not repeated is about to draw with a depth that has a twin selected: note the
    // depth as written if this step's settings let it be (see Track::pending_dsv).
    void check_pending(ID3D11DeviceContext* context, Track& t) {
        ComPtr<ID3D11DepthStencilState> state{};
        UINT ref{};
        context->OMGetDepthStencilState(&state, &ref);
        if (state != nullptr && state == t.pending_seen) {
            return; // the same settings as the step before: already dealt with
        }
        const unsigned bits = depth_write_bits(state.Get(), t.pending_dsv.Get());
        t.pending_seen = state;
        if (bits == 0) {
            return;
        }
        ComPtr<ID3D11Resource> resource{};
        t.pending_dsv->GetResource(&resource);
        if (auto* h = get_holder(resource.Get())) {
            note_write(t, h, (bits & 1) != 0, 3);
            h->Release();
        }
        if ((bits & 1) != 0) {
            t.pending_dsv.Reset(); // nothing more to find out
            t.pending_seen.Reset();
        }
    }

    ID3D11Buffer* patched_pass(ID3D11DeviceContext* context, scenetwin::Step& s, ID3D11Buffer* original);
    ID3D11Buffer* patched_other(ID3D11DeviceContext* context, scenetwin::Step& s, ID3D11Buffer* original, const shaderlist::CameraOps& ops, unsigned slot);

    // Point a stage's inputs at twins where they have one, remembering what to put back.
    int other_why();
    // A small eye-dependent buffer was left as the game's eye's: count the reason, and write the
    // first few different cases (shader, slot, reason) to the log.
    void note_other_failed(ID3D11DeviceContext* context, int stage, unsigned slot) {
        const int why = other_why() & 3;
        s_other_why[why].fetch_add(1, std::memory_order_relaxed);
        static std::mutex s_seen_mtx{};
        static std::vector<uint64_t> s_seen{};
        const uint64_t shader = shaderlist::hash_of(stage_shader(context, stage).Get());
        const uint64_t key = shader * 31 + (uint64_t)why * 7 + slot;
        std::scoped_lock _{ s_seen_mtx };
        static int s_seen_by_why[4]{};
        if (s_seen_by_why[why] < 30 && std::find(s_seen.begin(), s_seen.end(), key) == s_seen.end()) {
            ++s_seen_by_why[why];
            s_seen.push_back(key);
            static const char* k_why[4]{ "the way to the other eye is not known in this list", "what the game wrote into the buffer was not kept",
                                         "the buffer is too large", "nothing in it to change" };
            static const char* k_names[6]{ "vertex", "pixel", "geometry", "hull", "domain", "compute" };
            spdlog::info("[SceneTwin] a repeated step's eye-dependent buffer was left unchanged: {} shader {:016x}, slot {}, {} ({})", k_names[stage % 6], shader, slot,
                         k_why[why], track_of(context) != nullptr && track_of(context)->immediate ? "drawn directly" : "in a list");
        }
    }

    // ---- culling of the eye's own ------------------------------------------------------------------
    // The game hides what stands behind other things with a small pyramid of depths (512 x 256 and
    // halves of it). It makes the pyramid twice a frame: before anything is drawn, from a small
    // picture of LAST frame's depth as this frame's camera would see it (a few instanced drawing
    // calls into a 512 x 256 depth of its own), and again after the depth pass, from this frame's
    // depth with that small picture laid over it (the nearer of the two counts). Its culling then
    // puts every thing into the pyramid with the camera's place and asks whether it is hidden.
    //
    // For the other eye the pyramid is built by our repeats of those steps, from the other eye's own
    // depth. Two things in it were the game's eye's, and each made black holes in the other eye
    // (things in its depth pass and not in its colour pass, which is the one that asks):
    // - the camera's place the culling uses (ShaderList.cpp, HZBConsts_cbuffer.ViewTranslation);
    // - the small picture of last frame's depth: the game draws it for its own eye only, and with
    //   it the other eye's pyramid said "hidden" wherever the GAME's eye had something near in the
    //   way: a strip beside every near edge, as wide as the things there move between the eyes.
    // The second is left out for the other eye: where a step that builds the pyramid would read
    // a depth picture that has no twin, its repeat is given an empty one (nothing near anywhere).
    // The other eye's pyramid is then its own depth pass and nothing else. What that costs: the
    // other eye's depth pass is not thinned by last frame's depth (its colour pass is, by its own
    // depth pass, as before).
    // VR_CullingPerEye = false in vr_config.txt puts both back as they were, for comparing.
    std::mutex s_empty_mtx{};
    struct EmptyDepth {
        uint32_t w{ 0 }, h{ 0 };
        ComPtr<ID3D11ShaderResourceView> srv{};
    };
    std::vector<EmptyDepth> s_empty_depths{};
    ID3D11ShaderResourceView* empty_depth_for(ID3D11DeviceContext* context, ID3D11ShaderResourceView* view, unsigned slot) {
        ComPtr<ID3D11Resource> resource{};
        view->GetResource(&resource);
        ComPtr<ID3D11Texture2D> picture{};
        if (resource == nullptr || FAILED(resource.As(&picture))) {
            return nullptr;
        }
        D3D11_TEXTURE2D_DESC d{};
        picture->GetDesc(&d);
        if ((d.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0 || d.SampleDesc.Count != 1 || d.ArraySize != 1 || d.Width > 4096 || d.Height > 4096 ||
            resource.Get() == s_scene_depth_raw.load(std::memory_order_relaxed)) {
            return nullptr; // (only a depth picture the game draws into for itself; the scene's own has a twin)
        }
        std::scoped_lock _{ s_empty_mtx };
        for (const auto& e : s_empty_depths) {
            if (e.w == d.Width && e.h == d.Height) {
                return e.srv.Get();
            }
        }
        if (s_empty_depths.size() >= 4) {
            return nullptr;
        }
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);
        D3D11_TEXTURE2D_DESC nd{};
        nd.Width = d.Width;
        nd.Height = d.Height;
        nd.MipLevels = 1;
        nd.ArraySize = 1;
        nd.Format = DXGI_FORMAT_R32_FLOAT;
        nd.SampleDesc.Count = 1;
        nd.Usage = D3D11_USAGE_IMMUTABLE;
        nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        // Depth 0 is the far end in this game (nearer is larger): nothing in front of anything.
        const std::vector<float> zeros((size_t)d.Width * d.Height, 0.0f);
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = zeros.data();
        init.SysMemPitch = d.Width * 4;
        ComPtr<ID3D11Texture2D> made{};
        ComPtr<ID3D11ShaderResourceView> srv{};
        if (device == nullptr || FAILED(device->CreateTexture2D(&nd, &init, &made)) || FAILED(device->CreateShaderResourceView(made.Get(), nullptr, &srv))) {
            spdlog::error("[SceneTwin] culling of the eye's own: the empty depth picture ({}x{}) could not be made", d.Width, d.Height);
            s_empty_depths.push_back({ d.Width, d.Height, nullptr }); // (not tried again)
            return nullptr;
        }
        s_empty_depths.push_back({ d.Width, d.Height, srv });
        spdlog::info("[SceneTwin] culling of the eye's own: the other eye's depth pyramid is built without the game's eye's small picture of last frame's depth ({}x{}, format {}, at "
                     "input {} of the pyramid's first step): an empty one is given in its place",
                     d.Width, d.Height, (int)d.Format, slot);
        return srv.Get();
    }

    ID3D11Buffer* marker_pass(ID3D11DeviceContext* context, scenetwin::Step& s, ID3D11Buffer* original);

    // What a repeated step is given in place of the constant buffer `original`, selected in slot `i`
    // of a stage whose shader uses that slot; nullptr to leave the game's own there. (The buffer
    // returned is kept alive by the original, or by the list's record of camera blocks.)
    ID3D11Buffer* constant_for_repeat(ID3D11DeviceContext* context, int stage, unsigned i, scenetwin::Step& s, ID3D11Buffer* original) {
        const StageUse& u = s.use[stage];
        // Slot 2 is the game's camera block: the repeat gets a copy changed to the other eye.
        // Not for steps into the HUD's picture (see below).
        const bool keep_game_eye = s.ui_step && s_ui_markers_far.load(std::memory_order_relaxed);
        if (i == 2 && stage == ST_VS && s.ui_marker) {
            return marker_pass(context, s, original);
        }
        if (i == 2 && s_camera.load(std::memory_order_relaxed) && !keep_game_eye) {
            if (auto* patched = patched_pass(context, s, original)) {
                return patched;
            }
        }
        // Other buffers in which this shader has values that depend on where the eye is.
        // Steps into the HUD's picture get none of this, camera block included. What is left
        // in that picture for the eyes are the object markers, and those are real things in
        // the world, drawn with the scene's own camera, which the game stands about 2 m in
        // front of the camera on the line to what they mark (measured 29 Nov: 22-35 px between
        // the eyes, i.e. 1.8-2.8 m, whatever they marked). Drawn for the other eye properly
        // they sit at those 2 m, in front of the character; that is annoying. Drawn
        // with the game's eye's camera they land on the same pixels in both eyes: far away, and
        // in line with what they mark for both eyes when that is not near. (The HUD's flat
        // parts have a camera block of their own, eye position 0, which was never changed.)
        if (i != 2 && u.have_ops && keep_game_eye) {
            s_ui_untouched.fetch_add(1, std::memory_order_relaxed);
        } else if (i != 2 && u.have_ops) {
            bool mine = false;
            for (uint32_t k = 0; k < u.ops.count; ++k) {
                mine = mine || u.ops.ops[k].slot == i;
            }
            if (mine) {
                if (auto* patched = patched_other(context, s, original, u.ops, i)) {
                    return patched;
                }
                s_other_failed.fetch_add(1, std::memory_order_relaxed);
                note_other_failed(context, stage, i);
            }
        }
        if (Holder* h = get_holder(original)) {
            note_use(*s.track, h);
            auto* twin = static_cast<ID3D11Buffer*>(h->twin.Get());
            h->Release(); // (the original keeps it, and so the twin, alive)
            return twin;
        }
        return nullptr;
    }

    void substitute_stage(ID3D11DeviceContext* context, int stage, scenetwin::Step& s) {
        const Stage& f = k_stage[stage];
        const StageUse& u = s.use[stage];
        ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
        (context->*f.get_srv)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
        for (unsigned i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
            if (views[i] == nullptr) {
                continue;
            }
            if (!input_used(u, i)) {
                views[i]->Release(); // selected, but this shader does not look at it
                continue;
            }
            Link* l = nullptr;
            if (s.sub_count < k_max_subs) {
                l = link_for(context, views[i], *s.track, false, "");
            } else {
                ++s_overflow;
            }
            if (l != nullptr) {
                auto* twin = static_cast<ID3D11ShaderResourceView*>(l->twin.Get());
                (context->*f.set_srv)(i, 1, &twin);
                s.subs[s.sub_count++] = { SUB_SRV, (uint8_t)stage, (uint8_t)i, views[i], 0, 0 };
                l->Release();
            } else if (ID3D11ShaderResourceView* empty = stage == ST_PS && u.known && ((u.use.pyramid_depths[i / 64] >> (i % 64)) & 1) != 0 && s.sub_count < k_max_subs &&
                                                             s_cull_own.load(std::memory_order_relaxed)
                                                             ? empty_depth_for(context, views[i], i)
                                                             : nullptr;
                       empty != nullptr) {
                // (see "culling of the eye's own" above)
                (context->*f.set_srv)(i, 1, &empty);
                s.subs[s.sub_count++] = { SUB_SRV, (uint8_t)stage, (uint8_t)i, views[i], 0, 0 };
                s_pyramid_emptied.fetch_add(1, std::memory_order_relaxed);
            } else {
                views[i]->Release();
            }
        }
        ID3D11Buffer* buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
        (context->*f.get_cb)(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, buffers);
        for (unsigned i = 0; i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; ++i) {
            if (buffers[i] == nullptr) {
                continue;
            }
            if (!constant_used(u, i) || s.sub_count >= k_max_subs) {
                buffers[i]->Release();
                continue;
            }
            if (auto* twin = constant_for_repeat(context, stage, i, s, buffers[i])) {
                (context->*f.set_cb)(i, 1, &twin);
                s.subs[s.sub_count++] = { SUB_CB, (uint8_t)stage, (uint8_t)i, buffers[i], 0, 0 };
            } else {
                buffers[i]->Release();
            }
        }
    }

    void substitute_geometry(ID3D11DeviceContext* context, scenetwin::Step& s) {
        const unsigned n = 16;
        ID3D11Buffer* vb[n];
        UINT strides[n], offsets[n];
        context->IAGetVertexBuffers(0, n, vb, strides, offsets);
        for (unsigned i = 0; i < n; ++i) {
            if (vb[i] == nullptr) {
                continue;
            }
            Holder* h = s.sub_count < k_max_subs ? get_holder(vb[i]) : nullptr;
            if (h != nullptr) {
                note_use(*s.track, h);
                auto* twin = static_cast<ID3D11Buffer*>(h->twin.Get());
                context->IASetVertexBuffers(i, 1, &twin, &strides[i], &offsets[i]);
                s.subs[s.sub_count++] = { SUB_VB, 0, (uint8_t)i, vb[i], strides[i], offsets[i] };
                h->Release();
            } else {
                vb[i]->Release();
            }
        }
        ID3D11Buffer* ib = nullptr;
        DXGI_FORMAT format{};
        UINT offset{};
        context->IAGetIndexBuffer(&ib, &format, &offset);
        if (ib != nullptr) {
            Holder* h = s.sub_count < k_max_subs ? get_holder(ib) : nullptr;
            if (h != nullptr) {
                note_use(*s.track, h);
                context->IASetIndexBuffer(static_cast<ID3D11Buffer*>(h->twin.Get()), format, offset);
                s.subs[s.sub_count++] = { SUB_IB, 0, 0, ib, (UINT)format, offset };
                h->Release();
            } else {
                ib->Release();
            }
        }
    }

    void put_back(ID3D11DeviceContext* context, scenetwin::Step& s) {
        for (unsigned k = s.sub_count; k-- > 0;) {
            auto& sub = s.subs[k];
            switch (sub.kind) {
            case SUB_SRV: {
                auto* v = static_cast<ID3D11ShaderResourceView*>(sub.orig);
                (context->*k_stage[sub.stage].set_srv)(sub.slot, 1, &v);
                break;
            }
            case SUB_CB: {
                auto* b = static_cast<ID3D11Buffer*>(sub.orig);
                (context->*k_stage[sub.stage].set_cb)(sub.slot, 1, &b);
                break;
            }
            case SUB_VB: {
                auto* b = static_cast<ID3D11Buffer*>(sub.orig);
                context->IASetVertexBuffers(sub.slot, 1, &b, &sub.a, &sub.b);
                break;
            }
            case SUB_IB:
                context->IASetIndexBuffer(static_cast<ID3D11Buffer*>(sub.orig), (DXGI_FORMAT)sub.a, sub.b);
                break;
            }
            sub.orig->Release();
        }
        s.sub_count = 0;
    }

    // ---- speed-ups, level 5: a repeated step's settings stay selected ------------------------------
    // (26 Dec) A step drawn one by one for the other eye used to select its twins (the pictures to
    // draw into, every input that has one, a fresh copy of the camera block), draw, and select the
    // game's own again: 15 to 40 calls around one drawing call, all of them recorded into our list
    // for the graphics driver to work through, although the next such step mostly wants the very
    // same twins. In the profile these steps cost several times what the same steps cost in the
    // game's own list. At level 5, on our second context, nothing is put
    // back after the step: what was selected in place of what is kept on file (Track::kept), and
    // the next repeated step changes only what differs. Three things keep that right. A call of
    // the game's that selects an input is made on the second context as before, and the entry for
    // that slot is forgotten (scenetwin::second_set). An entry counts only while its twin is
    // really still selected there (the context is asked; Direct3D itself takes an input away when
    // the same picture is selected to draw into). And before a step of the solid world, which is
    // drawn with what the game selected, everything of the drawing stages is put back
    // (kept_before_solid). The game's own list and context are not touched by any of this. The
    // outputs of a compute step are selected and put back as before (their hidden counters).
    void kept_compact(Track& t) {
        unsigned n = 0;
        bool drawing = false;
        for (unsigned k = 0; k < t.kept_count; ++k) {
            if (t.kept[k].kind == k_kept_gone) {
                continue;
            }
            drawing = drawing || t.kept[k].stage != ST_CS;
            if (n != k) {
                t.kept[n] = t.kept[k];
            }
            ++n;
        }
        t.kept_count = n;
        t.kept_drawing = drawing;
    }

    // The game has selected something itself in these slots.
    void kept_forget(Track& t, int kind, int stage, unsigned start, unsigned count) {
        bool any = false;
        for (unsigned k = 0; k < t.kept_count; ++k) {
            auto& e = t.kept[k];
            if (e.kind == kind && e.stage == stage && e.slot >= start && e.slot - start < count) {
                kept_release(e);
                any = true;
            }
        }
        if (any) {
            kept_compact(t);
        }
    }

    // Puts back what the game selected wherever a twin on file is still selected. `all`: the
    // compute stage's inputs too (a step of the solid world does not look at those).
    void kept_settle(Track& t, ID3D11DeviceContext* context, bool all) {
        uint32_t put = 0;
        for (unsigned k = 0; k < t.kept_count; ++k) {
            auto& e = t.kept[k];
            if (e.kind == k_kept_gone || (!all && e.stage == ST_CS)) {
                continue;
            }
            switch (e.kind) {
            case SUB_SRV: {
                ID3D11ShaderResourceView* now = nullptr;
                (context->*k_stage[e.stage].get_srv)(e.slot, 1, &now);
                if (now != nullptr && now == e.twin) {
                    auto* v = static_cast<ID3D11ShaderResourceView*>(e.orig);
                    (context->*k_stage[e.stage].set_srv)(e.slot, 1, &v);
                    ++put;
                }
                if (now != nullptr) now->Release();
                break;
            }
            case SUB_CB: {
                ID3D11Buffer* now = nullptr;
                (context->*k_stage[e.stage].get_cb)(e.slot, 1, &now);
                if (now != nullptr && now == e.twin) {
                    auto* b = static_cast<ID3D11Buffer*>(e.orig);
                    (context->*k_stage[e.stage].set_cb)(e.slot, 1, &b);
                    ++put;
                }
                if (now != nullptr) now->Release();
                break;
            }
            case SUB_VB: {
                ID3D11Buffer* now = nullptr;
                UINT stride = 0, offset = 0;
                context->IAGetVertexBuffers(e.slot, 1, &now, &stride, &offset);
                if (now != nullptr && now == e.twin) {
                    auto* b = static_cast<ID3D11Buffer*>(e.orig);
                    context->IASetVertexBuffers(e.slot, 1, &b, &stride, &offset);
                    ++put;
                }
                if (now != nullptr) now->Release();
                break;
            }
            case SUB_IB: {
                ID3D11Buffer* now = nullptr;
                DXGI_FORMAT format{};
                UINT offset = 0;
                context->IAGetIndexBuffer(&now, &format, &offset);
                if (now != nullptr && now == e.twin) {
                    context->IASetIndexBuffer(static_cast<ID3D11Buffer*>(e.orig), format, offset);
                    ++put;
                }
                if (now != nullptr) now->Release();
                break;
            }
            }
            kept_release(e);
        }
        kept_compact(t);
        if (put != 0) {
            s_kept_settled.fetch_add(put, std::memory_order_relaxed);
        }
    }

    // One slot: `now` is selected there, `e` is the entry on file for it (or nullptr). Returns what
    // the game selected there; an entry whose twin is no longer the one selected is given up.
    template <typename T> T* kept_original(Track::Kept*& e, T* now) {
        if (e == nullptr) {
            return now;
        }
        if (now != nullptr && e->twin == now) {
            return static_cast<T*>(e->orig);
        }
        kept_release(*e);
        e = nullptr;
        return now;
    }
    // ...and after it: `wanted` is selected there now, where the game selected `orig`.
    template <typename T> void kept_note(Track& t, Track::Kept* e, uint8_t kind, int stage, unsigned slot, T* orig, T* wanted) {
        if (wanted == orig) {
            if (e != nullptr) {
                kept_release(*e);
            }
            return;
        }
        if (e != nullptr) {
            if (e->twin != wanted) {
                wanted->AddRef();
                e->twin->Release();
                e->twin = wanted;
            }
            return;
        }
        orig->AddRef();
        wanted->AddRef();
        t.kept[t.kept_count++] = { kind, (uint8_t)stage, (uint8_t)slot, orig, wanted };
    }

    // substitute_stage, the kept way.
    void keep_stage(ID3D11DeviceContext* context, int stage, scenetwin::Step& s) {
        Track& t = *s.track;
        const Stage& f = k_stage[stage];
        const StageUse& u = s.use[stage];
        uint32_t wanted_count = 0, sets = 0;
        int16_t at[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
        std::fill(std::begin(at), std::end(at), (int16_t)-1);
        for (unsigned k = 0; k < t.kept_count; ++k) {
            if (t.kept[k].kind == SUB_SRV && t.kept[k].stage == stage) {
                at[t.kept[k].slot] = (int16_t)k;
            }
        }
        ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
        (context->*f.get_srv)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
        for (unsigned i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
            ID3D11ShaderResourceView* now = views[i];
            Track::Kept* e = at[i] >= 0 ? &t.kept[at[i]] : nullptr;
            ID3D11ShaderResourceView* orig = kept_original(e, now);
            if (orig != nullptr && input_used(u, i)) {
                ID3D11ShaderResourceView* wanted = orig;
                const bool room = e != nullptr || t.kept_count < k_max_kept;
                Link* l = room ? link_for(context, orig, t, false, "") : nullptr;
                if (l != nullptr) {
                    wanted = static_cast<ID3D11ShaderResourceView*>(l->twin.Get());
                } else if (!room) {
                    ++s_overflow;
                } else if (stage == ST_PS && u.known && ((u.use.pyramid_depths[i / 64] >> (i % 64)) & 1) != 0 && s_cull_own.load(std::memory_order_relaxed)) {
                    // (see "culling of the eye's own" above)
                    if (auto* empty = empty_depth_for(context, orig, i)) {
                        wanted = empty;
                        s_pyramid_emptied.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (wanted != now) {
                    (context->*f.set_srv)(i, 1, &wanted);
                    ++sets;
                }
                wanted_count += wanted != orig ? 1 : 0;
                kept_note(t, e, SUB_SRV, stage, i, orig, wanted);
                if (l != nullptr) {
                    l->Release();
                }
            }
            if (now != nullptr) {
                now->Release();
            }
        }
        std::fill(std::begin(at), std::end(at), (int16_t)-1);
        for (unsigned k = 0; k < t.kept_count; ++k) {
            if (t.kept[k].kind == SUB_CB && t.kept[k].stage == stage) {
                at[t.kept[k].slot] = (int16_t)k;
            }
        }
        ID3D11Buffer* buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
        (context->*f.get_cb)(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, buffers);
        for (unsigned i = 0; i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; ++i) {
            ID3D11Buffer* now = buffers[i];
            Track::Kept* e = at[i] >= 0 ? &t.kept[at[i]] : nullptr;
            ID3D11Buffer* orig = kept_original(e, now);
            if (orig != nullptr && constant_used(u, i)) {
                const bool room = e != nullptr || t.kept_count < k_max_kept;
                ID3D11Buffer* wanted = room ? constant_for_repeat(context, stage, i, s, orig) : nullptr;
                if (wanted == nullptr) {
                    wanted = orig;
                }
                if (wanted != now) {
                    (context->*f.set_cb)(i, 1, &wanted);
                    ++sets;
                }
                wanted_count += wanted != orig ? 1 : 0;
                kept_note(t, e, SUB_CB, stage, i, orig, wanted);
            }
            if (now != nullptr) {
                now->Release();
            }
        }
        s_kept_wanted.fetch_add(wanted_count, std::memory_order_relaxed);
        s_kept_sets.fetch_add(sets, std::memory_order_relaxed);
    }

    // substitute_geometry, the kept way.
    void keep_geometry(ID3D11DeviceContext* context, scenetwin::Step& s) {
        Track& t = *s.track;
        uint32_t wanted_count = 0, sets = 0;
        const unsigned n = 16;
        int16_t at[n];
        int at_index = -1;
        std::fill(std::begin(at), std::end(at), (int16_t)-1);
        for (unsigned k = 0; k < t.kept_count; ++k) {
            if (t.kept[k].kind == SUB_VB && t.kept[k].slot < n) {
                at[t.kept[k].slot] = (int16_t)k;
            } else if (t.kept[k].kind == SUB_IB) {
                at_index = (int)k;
            }
        }
        ID3D11Buffer* vb[n];
        UINT strides[n], offsets[n];
        context->IAGetVertexBuffers(0, n, vb, strides, offsets);
        for (unsigned i = 0; i < n; ++i) {
            ID3D11Buffer* now = vb[i];
            Track::Kept* e = at[i] >= 0 ? &t.kept[at[i]] : nullptr;
            ID3D11Buffer* orig = kept_original(e, now);
            if (orig != nullptr) {
                ID3D11Buffer* wanted = orig;
                Holder* h = (e != nullptr || t.kept_count < k_max_kept) ? get_holder(orig) : nullptr;
                if (h != nullptr) {
                    note_use(t, h);
                    wanted = static_cast<ID3D11Buffer*>(h->twin.Get());
                }
                if (wanted != now) {
                    context->IASetVertexBuffers(i, 1, &wanted, &strides[i], &offsets[i]);
                    ++sets;
                }
                wanted_count += wanted != orig ? 1 : 0;
                kept_note(t, e, SUB_VB, 0, i, orig, wanted);
                if (h != nullptr) {
                    h->Release();
                }
            }
            if (now != nullptr) {
                now->Release();
            }
        }
        ID3D11Buffer* now = nullptr;
        DXGI_FORMAT format{};
        UINT offset{};
        context->IAGetIndexBuffer(&now, &format, &offset);
        Track::Kept* e = at_index >= 0 ? &t.kept[at_index] : nullptr;
        ID3D11Buffer* orig = kept_original(e, now);
        if (orig != nullptr) {
            ID3D11Buffer* wanted = orig;
            Holder* h = (e != nullptr || t.kept_count < k_max_kept) ? get_holder(orig) : nullptr;
            if (h != nullptr) {
                note_use(t, h);
                wanted = static_cast<ID3D11Buffer*>(h->twin.Get());
            }
            if (wanted != now) {
                context->IASetIndexBuffer(wanted, format, offset);
                ++sets;
            }
            wanted_count += wanted != orig ? 1 : 0;
            kept_note(t, e, SUB_IB, 0, 0, orig, wanted);
            if (h != nullptr) {
                h->Release();
            }
        }
        if (now != nullptr) {
            now->Release();
        }
        s_kept_wanted.fetch_add(wanted_count, std::memory_order_relaxed);
        s_kept_sets.fetch_add(sets, std::memory_order_relaxed);
    }

    // A step of the solid world is about to be drawn on the second context, with what the game
    // selected (as scenetwin::second_targets and the other second_ functions gave it).
    void kept_before_solid(Track& t, ID3D11DeviceContext* second, ID3D11DeviceContext* game) {
        if (t.kept_drawing) {
            scenetwin::Guard guard{};
            kept_settle(t, second, false);
        }
        if (!t.kept_targets) {
            return;
        }
        // (Not expected: the game selects its pictures anew before it goes over to the solid
        // world, and second_targets has then done this already.)
        t.kept_targets = false;
        ID3D11RenderTargetView* rtv[8]{};
        ID3D11DepthStencilView* dsv = nullptr;
        ID3D11UnorderedAccessView* uav[8]{};
        if (t.om_uav_count != 0) {
            const unsigned count = (std::min)(t.om_uav_count, 8u);
            game->OMGetRenderTargetsAndUnorderedAccessViews((std::min)(8u, t.om_uav_start), rtv, &dsv, t.om_uav_start, count, uav);
            scenetwin::second_targets(game, (std::min)(8u, t.om_uav_start), rtv, dsv, true, t.om_uav_start, count, uav);
        } else {
            game->OMGetRenderTargets(8, rtv, &dsv);
            scenetwin::second_targets(game, 8, rtv, dsv, false, 0, 0, nullptr);
        }
        for (int i = 0; i < 8; ++i) {
            if (rtv[i] != nullptr) rtv[i]->Release();
            if (uav[i] != nullptr) uav[i]->Release();
        }
        if (dsv != nullptr) dsv->Release();
        s_kept_solid.fetch_add(1, std::memory_order_relaxed);
    }

    template <typename Shader, typename Getter> bool has_shader(ID3D11DeviceContext* context, Getter getter) {
        ComPtr<Shader> shader{};
        (context->*getter)(&shader, nullptr, nullptr);
        return shader != nullptr;
    }

    void release_meta(Meta* m) {
        for (auto* h : m->solid_holders) {
            h->Release();
        }
        for (auto* h : m->uses) {
            h->Release();
        }
        for (auto* h : m->writes) {
            h->Release();
        }
        delete m;
    }

    // What is on file about a list goes when the list is played. One the game threw away unplayed would keep
    // its twins alive for good: those older than a minute or so go.
    void forget_unplayed() {
        std::vector<Meta*> old{};
        {
            std::scoped_lock _{ s_meta_mtx };
            for (auto it = s_metas.begin(); it != s_metas.end();) {
                if (it->second == nullptr || s_presents - it->second->present > 1800) {
                    if (it->second != nullptr) old.push_back(it->second);
                    it = s_metas.erase(it);
                } else {
                    ++it;
                }
            }
            s_meta_count = (uint32_t)s_metas.size();
        }
        for (auto* m : old) {
            release_meta(m);
        }
        static int s_told = 0;
        if (!old.empty() && s_told++ < 10) {
            spdlog::info("[SceneTwin] {} command lists recorded over 1800 frames ago were never played: what was on file about them is let go", old.size());
        }
    }

    // ---- the solid world's command lists played a second time ------------------------------------
    // (Drawing each step twice, switching pictures in between, is far too slow.) The
    // game's vertex-stage shaders are altered when created to add a value from a constant buffer of
    // ours to the position (vr/ShaderShift.hpp). That buffer is selected inside every list that
    // draws the solid world; it holds zero, except while such a list is played again for the other
    // eye. A list's pictures are fixed, so around the second playing the pictures are swapped by
    // copying: first eye's results aside, second eye's starting state in, play, results to the
    // twins, first eye's back.
    bool replay_on() {
        return s_stereo.load(std::memory_order_relaxed) && s_enabled.load(std::memory_order_relaxed) && s_state_hooks.load(std::memory_order_relaxed) &&
               shaderlist::shift_active();
    }

    std::mutex s_eye_buffer_mtx{};
    ComPtr<ID3D11Buffer> s_eye_buffer{};
    ID3D11Buffer* eye_buffer(ID3D11DeviceContext* context) {
        std::scoped_lock _{ s_eye_buffer_mtx };
        if (s_eye_buffer == nullptr) {
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            const float zero[4]{};
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = sizeof(zero);
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            D3D11_SUBRESOURCE_DATA init{ zero, 0, 0 };
            device->CreateBuffer(&d, &init, &s_eye_buffer);
        }
        return s_eye_buffer.Get();
    }

    // ---- second lists -------------------------------------------------------------------------
    // For every context the game records command lists on, a context of ours records the other
    // eye's version of the same list. Every call that sets state is made on it as well (hooks in
    // FrameLog.cpp); the solid world's steps are drawn on it into the twins, with the eye's shift in
    // the altered shaders; and every repeated step (the tail, decals, water, the game's own culling)
    // is issued on it instead of in the game's list. The game's list stays exactly as the game
    // recorded it. When the game plays a list, ours is played right after it.
    thread_local ID3D11DeviceContext* t_cache_context{ nullptr };
    thread_local Track* t_cache_track{ nullptr };
    Track* cached_track(ID3D11DeviceContext* context) {
        if (context != t_cache_context) {
            t_cache_track = track_of(context);
            t_cache_context = context;
        }
        return t_cache_track;
    }
    ID3D11DeviceContext* second_context(ID3D11DeviceContext* context, Track** track = nullptr) {
        if (t_inside || s_second_live.load(std::memory_order_relaxed) == 0) {
            return nullptr;
        }
        auto* t = cached_track(context);
        if (t == nullptr || !t->second_live) {
            return nullptr;
        }
        if (track != nullptr) {
            *track = t;
        }
        return t->second.Get();
    }

    // The eye's shift for the altered shaders (thread that plays the lists).
    float s_eye_set[2]{};
    void set_eye(ID3D11DeviceContext* context, const float* value) {
        if (value[0] == s_eye_set[0] && value[1] == s_eye_set[1]) {
            return;
        }
        if (auto* eye = eye_buffer(context)) {
            const float v[4]{ value[0], value[1], 0.0f, 0.0f };
            context->UpdateSubresource(eye, 0, nullptr, v, 0, 0);
            s_eye_set[0] = value[0];
            s_eye_set[1] = value[1];
        }
    }

    // The other eye's motion picture, once its solid world has been drawn: the game's shaders
    // wrote the first eye's values into it (see ps_motion_fix in MotionFix.hlsl); put them right,
    // once, before anything else uses it.
    void fix_twin_motion(ID3D11DeviceContext* context, bool late) {
        if (context == nullptr || !s_motion_fix_pending.exchange(false)) {
            return;
        }
        if (!s_exec_shift_ok) {
            s_motion_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto* hm = get_holder(s_scene_motion_raw.load(std::memory_order_relaxed));
        auto* hd = get_holder(s_scene_depth_raw.load(std::memory_order_relaxed));
        if (hm == nullptr || hd == nullptr) {
            s_motion_failed.fetch_add(1, std::memory_order_relaxed);
        }
        if (hm != nullptr && hd != nullptr) {
            scenetwin::Guard guard{};
            auto* twin = static_cast<ID3D11Texture2D*>(hm->twin.Get());
            if (hm->stash == nullptr) {
                ComPtr<ID3D11Device> device{};
                context->GetDevice(&device);
                D3D11_TEXTURE2D_DESC d{};
                twin->GetDesc(&d);
                device->CreateTexture2D(&d, nullptr, &hm->stash);
            }
            if (hm->stash != nullptr) {
                context->CopyResource(hm->stash.Get(), twin);
                // As drawn, the values are (our eye now) - (the game's previous eye): see ps_motion_fix
                // for why one eye-distance is taken off or added.
                if (motionfix::fix(context, static_cast<ID3D11Texture2D*>(hd->twin.Get()), s_exec_shift, hm->stash.Get(), twin,
                                          s_fixed_eye.load(std::memory_order_relaxed) ? -1.0f : 1.0f)) {
                    s_motion_fixes.fetch_add(1, std::memory_order_relaxed);
                    s_motion_late.fetch_add(late ? 1 : 0, std::memory_order_relaxed);
                } else {
                    s_motion_failed.fetch_add(1, std::memory_order_relaxed);
                }
                ++s_replay_copies;
                if (recording()) {
                    record("after " + std::to_string(s_exec_index) + " lists: the other eye's motion picture put right");
                }
            }
        }
        if (hm != nullptr) {
            hm->Release();
        }
        if (hd != nullptr) {
            hd->Release();
        }
    }

    // ---- the tripwire: always on, names the list the graphics card is stuck on ----
    // The watch only runs in frames after many twins are made; on 30 Nov the card stuck twice in
    // ordinary frames of play. So after EVERY command list played (the game's and ours) a marker
    // the card answers when it gets there is put in, with a note of what the list was; at every
    // present the answered ones are ticked off (no waiting); and a thread of its own, which never
    // touches the graphics device, looks twice a second whether the presents have stopped. If
    // nothing has been ticked off for some seconds while markers are outstanding, it writes them
    // to the log, oldest first: the card works through the lists in order, so the oldest
    // unanswered one is where it is stuck.
    std::mutex s_list_notes_mtx{};
    std::unordered_map<ID3D11CommandList*, std::string> s_list_notes{};
    struct Trip {
        std::string note{};
        ComPtr<ID3D11Query> query{};
        bool pending{ false };
        bool ours{ false };
        uint32_t present{ 0 }, order{ 0 }, solid{ 0 }, repeats{ 0 };
        std::vector<std::pair<char, uint64_t>> shaders{};
    };
    constexpr size_t k_trips = 512;
    std::mutex s_trip_mtx{};
    Trip s_trip[k_trips]{};
    size_t s_trip_next{ 0 };
    uint32_t s_trip_order{ 0 };
    std::atomic<int64_t> s_trip_beat{ 0 };      // when a present last ticked markers off (ms on the steady clock)
    std::atomic<const char*> s_trip_where{ "nothing noted yet" }; // scenetwin::where
    std::atomic<int64_t> s_trip_where_at{ 0 };
    // ---- the frame record (30 Nov) ----
    // Reported: "sometimes I've seen more than one frame after the freeze", so what goes wrong may
    // come some frames before the card stops answering, and the report at the stop then names
    // only where the card happened to be at the end. So: (1) how long each of the last frames
    // took is kept and written with the STUCK report; (2) every frame of the both-eyes mode
    // that takes long gets a line of its own saying where the presenting thread's time went
    // and how far behind the card was; (3) such a frame starts the watch for the next few
    // frames (each list waited for and timed), which names the slow list while frames still come.
    constexpr size_t k_frame_ring = 300;
    std::atomic<uint32_t> s_frame_ms[k_frame_ring]{}; // tenths of a millisecond
    std::atomic<uint32_t> s_frame_ring_next{ 0 };
    struct WhereTime {
        const char* label;
        double ms;
    };
    WhereTime s_where_time[24]{};   // the presenting thread's time by note, this frame (that thread only)
    size_t s_where_count{ 0 };
    // The same accounts summed over the frames of one pace line (26 Dec; that thread only): until
    // then they were written out for slow frames only, and nothing said where the time of an
    // ordinary frame goes.
    WhereTime s_where_sum[24]{};
    double s_where_longest[24]{};
    size_t s_where_sum_count{ 0 };
    // Time spent playing command lists on the main context, by the thread that plays them (26 Dec):
    // 0 inside the game's own lists, 1 the mod's work before each (twins brought up to date),
    // 2 the mod's work after each (the other eye's list played). In nanoseconds since the last
    // pace line.
    std::atomic<int64_t> s_play_ns[3]{};
    std::chrono::steady_clock::time_point s_play_mark{}; // (that thread only) when the game's list now being played was started
    struct PlayClock {
        bool on;
        int slot;
        std::chrono::steady_clock::time_point since{};
        PlayClock(bool on, int slot) : on{ on }, slot{ slot } {
            if (on) {
                since = std::chrono::steady_clock::now();
            }
        }
        ~PlayClock() {
            if (on) {
                const auto now = std::chrono::steady_clock::now();
                s_play_ns[slot].fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(now - since).count(), std::memory_order_relaxed);
                s_play_mark = now;
            }
        }
    };
    std::chrono::steady_clock::time_point s_where_since{};
    std::atomic<uint32_t> s_trip_open{ 0 };          // lists the card had not answered at the last present
    std::atomic<uint32_t> s_slow_frames_logged{ 0 };
    std::atomic<bool> s_trip_thread{ false };
    std::atomic<bool> s_trip_broken{ false };   // a marker could not be made: the tripwire is off
    int64_t trip_now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    std::string watch_shader_text(const std::vector<std::pair<char, uint64_t>>& shaders);

    // ---- the graphics card's own readings (30 Nov) ----
    // Temperature, how busy it is, power, clock and fan, once a second, through the driver's own
    // monitoring library (nvml.dll, the one nvidia-smi uses). Windows' log shows resets of this
    // card's driver in 2024 and 2025 too, long before this mod, so heat or power under the full
    // load of drawing both eyes has to be ruled in or out. Read by a thread of its own: if the
    // library stops answering while the card is stuck, nothing else waits for it.
    struct GpuReading {
        uint32_t temp, busy, watts, mhz, fan;
        uint32_t memory_used, memory_all, memory_busy; // MB of the card's own memory in use (all programs), MB it has, % of the time it was being read or written
        unsigned long long reasons;
        int64_t at;
    };
    constexpr size_t k_gpu_ring = 64;
    std::mutex s_gpu_mtx{};
    GpuReading s_gpu_ring[k_gpu_ring]{};
    size_t s_gpu_count{ 0 };
    std::atomic<int> s_gpu_state{ 0 }; // 0 not started, 1 reading, 2 cannot be read
    void gpu_reader() {
        HMODULE lib = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto init = lib != nullptr ? (int (*)())GetProcAddress(lib, "nvmlInit_v2") : nullptr;
        const auto by_index = lib != nullptr ? (int (*)(unsigned, void**))GetProcAddress(lib, "nvmlDeviceGetHandleByIndex_v2") : nullptr;
        void* card = nullptr;
        if (init == nullptr || by_index == nullptr || init() != 0 || by_index(0, &card) != 0 || card == nullptr) {
            s_gpu_state = 2;
            spdlog::info("[SceneTwin] the graphics card's readings (temperature, load, power) cannot be had: nvml.dll {}", lib != nullptr ? "would not start" : "not found");
            return;
        }
        const auto temperature = (int (*)(void*, int, unsigned*))GetProcAddress(lib, "nvmlDeviceGetTemperature");
        const auto power = (int (*)(void*, unsigned*))GetProcAddress(lib, "nvmlDeviceGetPowerUsage");
        const auto busy = (int (*)(void*, unsigned*))GetProcAddress(lib, "nvmlDeviceGetUtilizationRates");
        const auto clock = (int (*)(void*, int, unsigned*))GetProcAddress(lib, "nvmlDeviceGetClockInfo");
        const auto fan = (int (*)(void*, unsigned*))GetProcAddress(lib, "nvmlDeviceGetFanSpeed");
        const auto reasons = (int (*)(void*, unsigned long long*))GetProcAddress(lib, "nvmlDeviceGetCurrentClocksThrottleReasons");
        // (1 Dec: the card stopped answering twice with the larger window for the Quest, at a
        // moment the game brings in a new scene. How full the card's memory is was not on record.)
        const auto memory = (int (*)(void*, unsigned long long*))GetProcAddress(lib, "nvmlDeviceGetMemoryInfo");
        s_gpu_state = 1;
        for (;;) {
            GpuReading r{};
            unsigned v = 0;
            unsigned two[2]{};
            if (temperature != nullptr && temperature(card, 0, &v) == 0) {
                r.temp = v;
            }
            if (busy != nullptr && busy(card, two) == 0) {
                r.busy = two[0];
                r.memory_busy = two[1];
            }
            unsigned long long bytes[3]{}; // total, free, used
            if (memory != nullptr && memory(card, bytes) == 0) {
                r.memory_all = (uint32_t)(bytes[0] >> 20);
                r.memory_used = (uint32_t)(bytes[2] >> 20);
            }
            if (power != nullptr && power(card, &v) == 0) {
                r.watts = v / 1000;
            }
            if (clock != nullptr && clock(card, 0, &v) == 0) {
                r.mhz = v;
            }
            if (fan != nullptr && fan(card, &v) == 0) {
                r.fan = v;
            }
            if (reasons != nullptr) {
                reasons(card, &r.reasons);
            }
            r.at = trip_now();
            {
                std::scoped_lock _{ s_gpu_mtx };
                s_gpu_ring[s_gpu_count % k_gpu_ring] = r;
                ++s_gpu_count;
            }
            Sleep(1000);
        }
    }
    std::string gpu_text() {
        std::scoped_lock _{ s_gpu_mtx };
        if (s_gpu_count == 0) {
            return s_gpu_state.load() == 2 ? "the graphics card's readings: cannot be had" : "the graphics card's readings: none yet";
        }
        const auto& r = s_gpu_ring[(s_gpu_count - 1) % k_gpu_ring];
        char text[280];
        snprintf(text, sizeof(text), "the graphics card: %u C, %u%% busy, %u W, its memory %u of %u MB in use (all programs; being read or written %u%% of the time), clock %u MHz, fan %u%%, slow-down reasons 0x%llx (read %.1f s ago)",
                 r.temp, r.busy, r.watts, r.memory_used, r.memory_all, r.memory_busy, r.mhz, r.fan, r.reasons, (double)(trip_now() - r.at) / 1000.0);
        return text;
    }
    std::string gpu_history() {
        std::scoped_lock _{ s_gpu_mtx };
        std::string out{};
        const size_t have = (std::min)(s_gpu_count, (size_t)45);
        for (size_t i = s_gpu_count - have; i < s_gpu_count; ++i) {
            const auto& r = s_gpu_ring[i % k_gpu_ring];
            char one[64];
            snprintf(one, sizeof(one), " %uC/%u%%/%uW/%uMB", r.temp, r.busy, r.watts, r.memory_used);
            out += one;
        }
        return out;
    }

    // ---- finding the freeze (30 Nov) ----
    // Where things stood: eight stops of the graphics card, and the report made after each (the
    // tripwire) named a different command list every time, the game's own among them. Whether its
    // markers are answered list by list is not known, so that proves little. And the 300 frames
    // before the stop of 09:50 were all ordinary (22 to 56 ms), memory was nowhere near its limit:
    // the stop comes without a lead-up. So, while this is on:
    //  - after every command list played on the main context (the game's and ours) the playing
    //    thread hands everything to the card and waits until it is done. The card then never has
    //    more than one list to work on, and a list it does not finish is THE list;
    //  - every 16 steps a mark (an event query) is put inside the lists while they are recorded, the
    //    game's own lists too; when a list is not finished after 1, 3, 10, 30 and 90 s, the marks
    //    say how far into it the card has got, and the steps around that place are written out
    //    (call, counts, shader). Twice the same place means the card is stuck in one step; a place
    //    that moves on means it is working, only enormously slowly.
    // If the card never stops while this is on, that is a finding too: the stop then needs lists
    // queued one behind the other, or the card kept fully loaded.
    std::string memory_line();
    std::atomic<bool> s_prof{ false };   // the profile of our lists (below): the same waiting and marks, the marks reading the clock
    inline bool find_on() {
        return s_find.load(std::memory_order_relaxed) || s_prof.load(std::memory_order_relaxed);
    }
    std::mutex s_find_mtx{};
    std::vector<ComPtr<ID3D11Query>> s_find_pool{};
    std::vector<ComPtr<ID3D11Query>> s_prof_pool{};
    std::unordered_map<ID3D11CommandList*, std::vector<FindMark>> s_find_game{};
    thread_local const char* t_find_call = "?";
    thread_local uint32_t t_find_a = 0, t_find_b = 0;
    std::atomic<uint32_t> s_find_lines{ 0 };
    // (the thread that plays the lists only)
    uint32_t s_find_waits{ 0 }, s_find_frames{ 0 };
    double s_find_wait_ms{ 0.0 }, s_find_longest{ 0.0 };
    // 30 Nov 13:13, the first stop caught with this on: OUR list, 16 DrawInstancedIndirect steps
    // without a pixel shader, the same place after 1, 3, 10, 30 and 90 s. An indirect draw takes its
    // counts (vertices, instances) from a buffer on the card, so a wrong number there is a draw that
    // never ends. So the counts of every indirect draw and dispatch are copied aside at that point of
    // the list, into a small buffer of their own each (a copy the card has done can then be read
    // even while a later step hangs), in the game's lists and in ours; ours are compared with the
    // game's, and at a stop the ones around the place are written out.
    std::vector<ComPtr<ID3D11Buffer>> s_find_copy_pool{};
    thread_local uint8_t t_find_args_kind = 0;
    thread_local uint32_t t_find_args_width = 0;
    struct FindVals {
        uint32_t v[5]{};
    };
    // (the thread that plays the lists only) the counts in the game's list played last, by buffer
    // and offset, in the order of its steps
    std::map<std::pair<uint64_t, uint32_t>, std::vector<FindVals>> s_find_game_vals{};
    // (the same thread) How much the indirect draws of the two eyes really draw, by kind of step
    // (vertex and pixel shader, what is drawn into): [0] the game's own lists, [1] ours. 26 Dec:
    // the profile showed the very same steps costing several times more in the other eye.
    struct FindCount {
        uint64_t draws[2]{}, nothing[2]{}, instances[2]{}, vertices[2]{};
        uint64_t from_twin{ 0 }, more{ 0 }, fewer{ 0 }; // ours: counts taken from our twin; ours drawing more / fewer instances than the game's own same step
    };
    std::map<std::tuple<uint64_t, uint64_t, uint16_t, uint16_t, uint8_t>, FindCount> s_find_counts{};

    // ---- draws that draw nothing (26 Dec) ----
    // More than half of the indirect draws of either eye draw nothing: the game sends every thing
    // as a draw of its own and its culling on the card sets the count to nothing (COUNTS above).
    // Two questions before anything is built to leave them out:
    // 1. What do they cost? With the profile on as well, each timed step is put down as having
    //    drawn nothing or something (s_find_step_drew, read in prof_collect; "EMPTY:" lines).
    // 2. Could the mod know? The counts are written on the card in the very frame, after the
    //    lists are recorded; the mod could only go by what it read back a frame or two before.
    //    So for every use of a set of counts, frame after frame: was it empty? "EMPTY DRAWS" in
    //    the log says how many draws three rules would leave out and how many of those wrongly
    //    (things that would be missing for a frame or two as they come into view).
    //    A use is: the game's buffer, the place in it, the shaders and the target of the draw,
    //    and which draw of that kind in the frame it is. The buffer and the place alone are not
    //    enough: the game fills one set of counts several times a frame (the run of 26 Dec
    //    13:48, counted by the set alone: 7,700 draws used 1,350 sets, and only 250 draws were in
    //    a set that was empty every time, while 4,000 draws drew nothing).
    // (All on the thread that plays the lists.)
    std::vector<uint8_t> s_find_step_drew{}; // of the list just read, by the step's number: 0 not known, 1 nothing, 2 something
    struct EmptySlot {
        uint64_t sig[5]{};      // [0] this frame, [1] the frame before, ...: the shaders of the draws that used these counts (summed)
        uint8_t seen{ 0 };      // bit 0 this frame, bit 1 the frame before, ...
        uint8_t drew{ 0 };      // the same bits: something was drawn with them
        uint8_t idle{ 0 };      // frames since it was last used
        uint32_t draws{ 0 };    // this frame
        uint64_t vertices{ 0 }; // this frame
    };
    using EmptyUse = std::tuple<uint8_t, uint64_t, uint32_t, uint64_t>; // the eye (1 ours), the game's buffer, the place in it, the shaders and the target
    std::map<std::pair<EmptyUse, uint32_t>, EmptySlot> s_empty_slots{}; // by the use and which one of it in the frame
    std::map<EmptyUse, uint32_t> s_empty_turn{};                        // how many of each use this frame so far
    struct EmptyStats {
        uint64_t frames{ 0 }, draws{ 0 }, empty{ 0 }, slots{ 0 }, other_shaders{ 0 };
        // The rules: [0] empty the frame before; [1] empty two frames before; [2] empty in each of
        // the frames two, three and four before. Always with the same shaders using the counts.
        uint64_t would[3]{}, wrong[3]{}, wrong_vertices[3]{}, wrong_largest[3]{}, frames_wrong[3]{};
    };
    EmptyStats s_empty_stats[2]{};
    void empty_note(bool ours, const FindArg& a, const FindVals& v, const FindStep* st) {
        const uint64_t kind = st != nullptr ? (st->vs * 31 + st->shader + 1) ^ ((uint64_t)st->tw << 48) ^ ((uint64_t)st->th << 32) ^ ((uint64_t)st->tdepth << 31) : 0;
        const EmptyUse use{ (uint8_t)(ours ? 1 : 0), a.buffer, a.offset, kind };
        auto& s = s_empty_slots[{ use, s_empty_turn[use]++ }];
        s.seen |= 1;
        if (v.v[0] != 0 && v.v[1] != 0) {
            s.drew |= 1;
        }
        s.sig[0] += st != nullptr ? st->vs * 31 + st->shader + 1 : 1;
        ++s.draws;
        s.vertices += (uint64_t)v.v[0] * (uint64_t)v.v[1];
    }
    // At every present while the recorder is on.
    void empty_frame() {
        bool any_wrong[2][3]{};
        s_empty_turn.clear();
        for (auto it = s_empty_slots.begin(); it != s_empty_slots.end();) {
            auto& s = it->second;
            const int k = std::get<0>(it->first.first);
            if (s.seen & 1) {
                auto& st = s_empty_stats[k];
                ++st.slots;
                st.draws += s.draws;
                const bool empty = (s.drew & 1) == 0;
                st.empty += empty ? s.draws : 0;
                st.other_shaders += (s.seen & 2) != 0 && s.sig[1] != s.sig[0] ? 1 : 0;
                const bool known[3]{ (s.seen & 2) != 0 && (s.drew & 2) == 0 && s.sig[1] == s.sig[0], (s.seen & 4) != 0 && (s.drew & 4) == 0 && s.sig[2] == s.sig[0],
                                     (s.seen & 0x1C) == 0x1C && (s.drew & 0x1C) == 0 && s.sig[2] == s.sig[0] && s.sig[3] == s.sig[0] && s.sig[4] == s.sig[0] };
                for (int r = 0; r < 3; ++r) {
                    if (!known[r]) {
                        continue;
                    }
                    st.would[r] += s.draws;
                    if (!empty) {
                        st.wrong[r] += s.draws;
                        st.wrong_vertices[r] += s.vertices;
                        st.wrong_largest[r] = (std::max)(st.wrong_largest[r], s.vertices);
                        any_wrong[k][r] = true;
                    }
                }
                s.idle = 0;
            } else if (++s.idle > 8) {
                it = s_empty_slots.erase(it);
                continue;
            }
            s.seen = (uint8_t)(s.seen << 1);
            s.drew = (uint8_t)(s.drew << 1);
            for (int i = 4; i > 0; --i) {
                s.sig[i] = s.sig[i - 1];
            }
            s.sig[0] = 0;
            s.draws = 0;
            s.vertices = 0;
            ++it;
        }
        for (int k = 0; k < 2; ++k) {
            ++s_empty_stats[k].frames;
            for (int r = 0; r < 3; ++r) {
                s_empty_stats[k].frames_wrong[r] += any_wrong[k][r] ? 1 : 0;
            }
        }
    }
    void empty_report() {
        static const char* k_rule[3]{ "empty the frame before", "empty two frames before", "empty in each of the frames two, three and four before" };
        for (int k = 0; k < 2; ++k) {
            const auto& st = s_empty_stats[k];
            if (st.frames == 0 || st.draws == 0) {
                continue;
            }
            const double f = (double)st.frames;
            spdlog::info("[SceneTwin] FIND: EMPTY DRAWS, {}, over {} frames, a frame: {:.0f} indirect draws whose counts were read; {:.0f} of them drew nothing. If the draws "
                         "were left out that the rule names (the same set of counts, shaders, target and turn in the frame):",
                         k ? "the other eye's lists" : "the game's own lists", st.frames, st.draws / f, st.empty / f);
            for (int r = 0; r < 3; ++r) {
                spdlog::info("[SceneTwin] FIND: EMPTY DRAWS:   {} {}: {:.0f} draws a frame left out, {:.2f} of them WRONGLY (they drew something: {:.1f} thousand vertices a frame, the "
                             "largest single one {} vertices; in {} of the {} frames at least one)",
                             k ? "other eye," : "game's eye,", k_rule[r], st.would[r] / f, st.wrong[r] / f, st.wrong_vertices[r] / f / 1000.0, st.wrong_largest[r], st.frames_wrong[r],
                             st.frames);
            }
        }
        s_empty_stats[0] = EmptyStats{};
        s_empty_stats[1] = EmptyStats{};
    }

    void find_counts_report(uint32_t frames) {
        if (s_find_counts.empty() || frames == 0) {
            return;
        }
        FindCount all{};
        std::vector<std::pair<int64_t, const std::pair<const std::tuple<uint64_t, uint64_t, uint16_t, uint16_t, uint8_t>, FindCount>*>> rows{};
        for (const auto& r : s_find_counts) {
            for (int k = 0; k < 2; ++k) {
                all.draws[k] += r.second.draws[k];
                all.nothing[k] += r.second.nothing[k];
                all.instances[k] += r.second.instances[k];
                all.vertices[k] += r.second.vertices[k];
            }
            all.from_twin += r.second.from_twin;
            all.more += r.second.more;
            all.fewer += r.second.fewer;
            // (what is drawn into the shadow maps and the like has no counterpart in the other eye: last)
            const int64_t d = r.second.draws[1] != 0 ? (int64_t)r.second.vertices[1] - (int64_t)r.second.vertices[0] : INT64_MIN / 2;
            rows.emplace_back(d < 0 && d != INT64_MIN / 2 ? -d : d, &r);
        }
        const double f = (double)frames;
        spdlog::info("[SceneTwin] FIND: COUNTS of the indirect draws over {} frames, a frame: the game's own lists {:.0f} draws ({:.0f} of them drawing nothing), {:.0f} instances, {:.0f} thousand "
                     "vertices; the other eye's lists {:.0f} draws ({:.0f} drawing nothing), {:.0f} instances, {:.0f} thousand vertices; of the other eye's draws {:.0f} took their counts from "
                     "our twin of the game's buffer, {:.0f} drew more instances than the game's own same step and {:.0f} fewer. By kind of step, the largest differences first:",
                     frames, all.draws[0] / f, all.nothing[0] / f, all.instances[0] / f, all.vertices[0] / f / 1000.0, all.draws[1] / f, all.nothing[1] / f, all.instances[1] / f,
                     all.vertices[1] / f / 1000.0, all.from_twin / f, all.more / f, all.fewer / f);
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        size_t lines = 0;
        for (const auto& row : rows) {
            if (++lines > 40) {
                break;
            }
            const auto& [vs, ps, tw, th, depth] = row.second->first;
            const auto& c = row.second->second;
            spdlog::info("[SceneTwin] FIND: COUNTS:   v:{:016x} p:{:016x} into {}x{}{}: the game's {:.1f} draws ({:.1f} nothing) {:.0f} instances {:.1f} thousand vertices; the other eye's "
                         "{:.1f} draws ({:.1f} nothing) {:.0f} instances {:.1f} thousand vertices ({:.1f} from our twin, {:.1f} more than the game's, {:.1f} fewer)",
                         vs, ps, tw, th, depth ? " (depth)" : "", c.draws[0] / f, c.nothing[0] / f, c.instances[0] / f, c.vertices[0] / f / 1000.0, c.draws[1] / f, c.nothing[1] / f,
                         c.instances[1] / f, c.vertices[1] / f / 1000.0, c.from_twin / f, c.more / f, c.fewer / f);
        }
        s_find_counts.clear();
    }
    uint32_t s_find_read_game{ 0 }, s_find_read_ours{ 0 }, s_find_differ{ 0 }, s_find_unmatched{ 0 }, s_find_arg_lines{ 0 };
    uint32_t s_find_pre_lines{ 0 }, s_find_pre_absurd{ 0 }, s_find_pre_changed{ 0 }, s_find_pre_read{ 0 };
    // 30 Nov 13:30: the step the card never finishes is a DrawInstancedIndirect in OUR list that
    // takes its counts from the GAME's own buffer (it has no twin), and the steps before it show
    // what that buffer holds by then: leftovers (0 0 0 3; 0 2 0 0), where the game's own steps read
    // 4 vertices and 25 instances. The game writes that buffer again later in the same list, and
    // our list is played after the whole of the game's. So (scenetwin::repeat_args) the counts are
    // now copied aside in the game's list, at the game's own step, and our step reads the copy.
    std::atomic<uint32_t> s_args_snapped{ 0 }, s_args_no_room{ 0 };
    constexpr uint32_t k_arg_slots = 4000;

    ComPtr<ID3D11Buffer> find_copy_buffer(ID3D11DeviceContext* context) {
        {
            std::scoped_lock _{ s_find_mtx };
            if (!s_find_copy_pool.empty()) {
                ComPtr<ID3D11Buffer> b = std::move(s_find_copy_pool.back());
                s_find_copy_pool.pop_back();
                return b;
            }
        }
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);
        ComPtr<ID3D11Buffer> b{};
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 32;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (device != nullptr) {
            device->CreateBuffer(&bd, nullptr, &b);
        }
        return b;
    }
    bool find_read(ID3D11DeviceContext* context, const FindArg& a, FindVals& out, bool wait) {
        if (a.copy == nullptr) {
            return false;
        }
        D3D11_MAPPED_SUBRESOURCE map{};
        const bool was = t_inside;
        t_inside = true;
        const HRESULT hr = context->Map(a.copy.Get(), 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
        if (SUCCEEDED(hr)) {
            if (map.pData != nullptr) {
                memcpy(out.v, map.pData, sizeof(out.v));
            }
            context->Unmap(a.copy.Get(), 0);
        }
        t_inside = was;
        return SUCCEEDED(hr) && map.pData != nullptr;
    }
    std::string find_vals_text(const FindVals& v, uint8_t count) {
        std::string out{};
        for (uint8_t i = 0; i < count && i < 5; ++i) {
            out += (i != 0 ? " " : "") + std::to_string(v.v[i]);
        }
        return out;
    }
    const char* find_from_text(uint8_t twin) {
        return twin == 2 ? "OUR COPY of them made at the game's step" : twin == 1 ? "OUR TWIN of the game's buffer" : "the game's own buffer";
    }
    bool find_absurd(const FindVals& v, uint8_t count) {
        if (count == 3) {
            return v.v[0] > 65535 || v.v[1] > 65535 || v.v[2] > 65535; // (a dispatch may have 65535 groups each way at most)
        }
        return (uint64_t)v.v[0] * (uint64_t)(std::max)(v.v[1], 1u) > 30000000ull; // vertices or indices times instances
    }
    // OUR list is about to be played, and the card is idle: what will its indirect calls read? (Not
    // the ones that read a twin: our own list writes those on its way.) Compared with what the
    // game's own steps read; the absurd ones are written out before the list is played.
    void find_preflight(ID3D11DeviceContext* context, const std::vector<FindMark>& marks) {
        if (marks.empty() || marks.back().args.empty()) {
            return;
        }
        const auto& args = marks.back().args;
        std::vector<ComPtr<ID3D11Buffer>> copies(args.size());
        const bool was = t_inside;
        t_inside = true;
        for (size_t i = 0; i < args.size(); ++i) {
            const auto& a = args[i];
            if (a.twin == 1 || a.source == nullptr || a.at + 4 > a.width) {
                continue;
            }
            copies[i] = find_copy_buffer(context);
            if (copies[i] != nullptr) {
                const D3D11_BOX box{ a.at, 0, 0, (std::min)(a.at + a.count * 4u, a.width), 1, 1 };
                context->CopySubresourceRegion(copies[i].Get(), 0, 0, 0, 0, a.source.Get(), 0, &box);
            }
        }
        std::map<std::pair<uint64_t, uint32_t>, size_t> seen{};
        bool flush = false;
        for (size_t i = 0; i < args.size(); ++i) {
            const auto& a = args[i];
            const std::pair<uint64_t, uint32_t> key{ a.buffer, a.offset };
            const size_t idx = seen[key]++;
            if (copies[i] == nullptr) {
                continue;
            }
            FindVals v{};
            D3D11_MAPPED_SUBRESOURCE map{};
            if (SUCCEEDED(context->Map(copies[i].Get(), 0, D3D11_MAP_READ, 0, &map))) {
                if (map.pData != nullptr) {
                    memcpy(v.v, map.pData, sizeof(v.v));
                }
                context->Unmap(copies[i].Get(), 0);
                ++s_find_pre_read;
                const auto it = s_find_game_vals.find(key);
                const FindVals* g = it != s_find_game_vals.end() && idx < it->second.size() ? &it->second[idx] : nullptr;
                const bool changed = g != nullptr && memcmp(g->v, v.v, (size_t)a.count * 4) != 0;
                const bool absurd = find_absurd(v, a.count);
                s_find_pre_changed += changed ? 1 : 0;
                s_find_pre_absurd += absurd ? 1 : 0;
                if ((absurd && s_find_pre_lines < 400) || (changed && s_find_pre_lines < 120)) {
                    ++s_find_pre_lines;
                    flush = flush || absurd;
                    spdlog::log(absurd ? spdlog::level::critical : spdlog::level::info,
                                "[SceneTwin] FIND: BEFORE OUR list is played (frame {}): its step {}, {}, will take its counts from {} ({} bytes; the game's buffer {:x}, offset {}), where they "
                                "are now: {}{}; at the game's own step they were: {}",
                                s_presents, a.step, a.call, find_from_text(a.twin), a.width, a.buffer, a.offset, find_vals_text(v, a.count), absurd ? "  <-- ABSURD" : "",
                                g != nullptr ? find_vals_text(*g, a.count) : std::string{ "not known" });
                }
            }
            std::scoped_lock _{ s_find_mtx };
            if (s_find_copy_pool.size() < 16384) {
                s_find_copy_pool.push_back(std::move(copies[i]));
            }
        }
        t_inside = was;
        if (flush) {
            spdlog::default_logger()->flush();
        }
    }
    // At a stop: the counts of the indirect calls in steps from..to of the list that hangs.
    void find_report_args(ID3D11DeviceContext* context, bool ours, const std::vector<FindArg>& args, uint32_t from, uint32_t to) {
        std::map<std::pair<uint64_t, uint32_t>, size_t> seen{};
        uint32_t lines = 0;
        for (const auto& a : args) {
            const std::pair<uint64_t, uint32_t> key{ a.buffer, a.offset };
            const size_t idx = seen[key]++;
            if (a.step < from || a.step > to || lines >= 80) {
                continue;
            }
            ++lines;
            FindVals v{};
            const bool got = find_read(context, a, v, false);
            std::string game{ "not known" };
            if (ours) {
                if (const auto it = s_find_game_vals.find(key); it != s_find_game_vals.end() && idx < it->second.size()) {
                    game = find_vals_text(it->second[idx], a.count);
                }
            }
            spdlog::critical("[SceneTwin] FIND:   step {}: {} with its counts at offset {} of {} ({} bytes; the game's buffer {:x}): {}{}", a.step, a.call, a.offset,
                             find_from_text(a.twin), a.width, a.buffer, got ? find_vals_text(v, a.count) : std::string{ "NOT READABLE (the card has not done the copy of them, or does not say)" },
                             ours ? "; the game's own at its step: " + game : std::string{});
        }
    }
    // A list has been played and the card is done with it: read the counts copied aside in it.
    void find_args_done(ID3D11DeviceContext* context, bool ours, uint32_t number, const std::vector<FindMark>& marks) {
        if (!ours) {
            s_find_game_vals.clear();
        }
        s_find_step_drew.clear();
        if (marks.empty() || marks.back().args.empty()) {
            return;
        }
        std::map<std::pair<uint64_t, uint32_t>, size_t> seen{};
        // (the steps of this list in their order: a step's number, counted from 1, finds it here
        // as long as the marks had room for it)
        std::vector<const FindStep*> flat{};
        for (const auto& m : marks) {
            for (const auto& st : m.steps) {
                flat.push_back(&st);
            }
        }
        s_find_step_drew.assign(flat.size() + 1, 0);
        for (const auto& a : marks.back().args) {
            FindVals v{};
            if (!find_read(context, a, v, true)) {
                continue;
            }
            const std::pair<uint64_t, uint32_t> key{ a.buffer, a.offset };
            const bool large = a.count >= 4 && (uint64_t)v.v[0] * (uint64_t)(std::max)(v.v[1], 1u) > 30000000ull;
            FindCount* sum = nullptr;
            if (a.count >= 4 && !large) {
                const FindStep* st = a.step >= 1 && a.step <= flat.size() ? flat[a.step - 1] : nullptr;
                sum = st != nullptr && st->kind == 'p' ? &s_find_counts[{ st->vs, st->shader, st->tw, st->th, st->tdepth }] : &s_find_counts[{ 0, 0, 0, 0, 0 }];
                const int k = ours ? 1 : 0;
                ++sum->draws[k];
                sum->nothing[k] += v.v[0] == 0 || v.v[1] == 0 ? 1 : 0;
                sum->instances[k] += v.v[1];
                sum->vertices[k] += (uint64_t)v.v[0] * (uint64_t)v.v[1];
                sum->from_twin += ours && a.twin == 1 ? 1 : 0;
                if (a.step < s_find_step_drew.size()) {
                    s_find_step_drew[a.step] = v.v[0] == 0 || v.v[1] == 0 ? 1 : 2;
                }
                empty_note(ours, a, v, st);
            }
            if (!ours) {
                s_find_game_vals[key].push_back(v);
                ++s_find_read_game;
                if (large && s_find_arg_lines < 300) {
                    ++s_find_arg_lines;
                    spdlog::info("[SceneTwin] FIND: LARGE counts in the GAME's list number {} (frame {}), step {}: {} at offset {} of its buffer {:x} ({} bytes): {}", number, s_presents, a.step,
                                 a.call, a.offset, a.buffer, a.width, find_vals_text(v, a.count));
                }
                continue;
            }
            ++s_find_read_ours;
            const size_t idx = seen[key]++;
            const auto it = s_find_game_vals.find(key);
            const FindVals* g = it != s_find_game_vals.end() && idx < it->second.size() ? &it->second[idx] : nullptr;
            const bool differ = g != nullptr && memcmp(g->v, v.v, (size_t)a.count * 4) != 0;
            if (sum != nullptr && g != nullptr) {
                sum->more += v.v[1] > g->v[1] ? 1 : 0;
                sum->fewer += v.v[1] < g->v[1] ? 1 : 0;
            }
            s_find_unmatched += g == nullptr ? 1 : 0;
            s_find_differ += differ ? 1 : 0;
            if ((differ || large) && s_find_arg_lines < 300) {
                ++s_find_arg_lines;
                spdlog::info("[SceneTwin] FIND: {} in OUR list number {} (frame {}), step {}: {} at offset {} of {} ({} bytes; the game's buffer {:x}): ours {}; the game's own at its step: {}",
                             large ? "LARGE counts" : "counts differ", number, s_presents, a.step, a.call, a.offset, find_from_text(a.twin), a.width, a.buffer, find_vals_text(v, a.count),
                             g != nullptr ? find_vals_text(*g, a.count) : std::string{ "not known" });
            }
        }
    }

    ComPtr<ID3D11Query> find_query(ID3D11DeviceContext* context, bool stamp = false) {
        {
            std::scoped_lock _{ s_find_mtx };
            auto& pool = stamp ? s_prof_pool : s_find_pool;
            if (!pool.empty()) {
                ComPtr<ID3D11Query> q = std::move(pool.back());
                pool.pop_back();
                return q;
            }
        }
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);
        ComPtr<ID3D11Query> q{};
        D3D11_QUERY_DESC qd{};
        qd.Query = stamp ? D3D11_QUERY_TIMESTAMP : D3D11_QUERY_EVENT;
        if (device != nullptr) {
            device->CreateQuery(&qd, &q);
        }
        return q;
    }
    void find_give_back(std::vector<FindMark>& marks) {
        std::scoped_lock _{ s_find_mtx };
        for (auto& m : marks) {
            if (auto& pool = m.stamp ? s_prof_pool : s_find_pool; m.query != nullptr && pool.size() < 65536) {
                pool.push_back(std::move(m.query));
            }
            for (auto& a : m.args) {
                if (a.copy != nullptr && s_find_copy_pool.size() < 16384) {
                    s_find_copy_pool.push_back(std::move(a.copy));
                }
            }
        }
        marks.clear();
    }
    // A step has just been issued on `context` (the game's recording context for ours == 0, our
    // second context for ours == 1).
    void find_step(Track& t, ID3D11DeviceContext* context, int ours, char kind) {
        ++t.find_steps[ours];
        auto& marks = t.find_marks[ours];
        // (the game's lists: a mark every 16 steps, up to 6,400 steps; ours: a mark after every step,
        // up to 3,000; the rest is only counted. For the profile: after every step in both, up to 6,000)
        const bool prof = s_prof.load(std::memory_order_relaxed);
        if (marks.size() >= (prof ? 6000u : ours ? 3000u : 400u)) {
            return;
        }
        ComPtr<ID3D11DeviceChild> shader{};
        FindStep fs{};
        if (kind == 'c') {
            ComPtr<ID3D11ComputeShader> cs{};
            context->CSGetShader(&cs, nullptr, nullptr);
            shader = cs;
        } else {
            ComPtr<ID3D11PixelShader> ps{};
            context->PSGetShader(&ps, nullptr, nullptr);
            shader = ps;
            ComPtr<ID3D11VertexShader> vs{};
            context->VSGetShader(&vs, nullptr, nullptr);
            fs.vs = vs != nullptr ? shaderlist::hash_of(vs.Get()) : 0;
            ComPtr<ID3D11RenderTargetView> rtv{};
            ComPtr<ID3D11DepthStencilView> dsv{};
            context->OMGetRenderTargets(1, &rtv, &dsv);
            ComPtr<ID3D11Resource> res{};
            if (dsv != nullptr) {
                dsv->GetResource(&res);
                fs.tdepth = 1;
            } else if (rtv != nullptr) {
                rtv->GetResource(&res);
            }
            ComPtr<ID3D11Texture2D> tex{};
            if (res != nullptr && SUCCEEDED(res.As(&tex))) {
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                fs.tw = (uint16_t)(std::min)(td.Width, 65535u);
                fs.th = (uint16_t)(std::min)(td.Height, 65535u);
                fs.tfmt = (uint8_t)td.Format;
            }
        }
        fs.kind = kind;
        fs.shader = shader != nullptr ? shaderlist::hash_of(shader.Get()) : 0;
        fs.call = t_find_call;
        fs.a = t_find_a;
        fs.b = t_find_b;
        fs.args_kind = t_find_args_kind;
        fs.args_width = t_find_args_width;
        auto& since = t.find_since[ours];
        since.push_back(fs);
        if (since.size() >= (ours || prof ? 1u : 16u)) {
            FindMark m{};
            m.stamp = prof;
            m.query = find_query(context, m.stamp);
            if (m.query != nullptr) {
                context->End(m.query.Get());
                m.step = t.find_steps[ours];
                m.steps.swap(since);
                marks.push_back(std::move(m));
            }
            since.clear();
        }
    }
    std::string find_steps_text(const std::vector<FindStep>& steps) {
        std::string out{};
        for (const auto& s : steps) {
            char one[320];
            int n = snprintf(one, sizeof(one), "%s%s %ux%u", out.empty() ? "" : "; ", s.call, s.a, s.b);
            if (s.kind == 'c') {
                n += snprintf(one + n, sizeof(one) - n, " c:%016llx", (unsigned long long)s.shader);
            } else {
                n += snprintf(one + n, sizeof(one) - n, " v:%016llx p:%016llx into %ux%u fmt%u%s", (unsigned long long)s.vs, (unsigned long long)s.shader, (unsigned)s.tw, (unsigned)s.th,
                              (unsigned)s.tfmt, s.tdepth ? " (a depth buffer)" : "");
            }
            if (s.args_kind != 0) {
                snprintf(one + n, sizeof(one) - n, ", counts from %s (%u bytes)", find_from_text((uint8_t)(s.args_kind - 1)), s.args_width);
            }
            out += one;
        }
        return out;
    }
    void find_report(ID3D11DeviceContext* context, bool ours, uint32_t number, const std::string& what, const std::vector<FindMark>& marks, double ms) {
        spdlog::critical("[SceneTwin] FIND: the graphics card has been busy for {:.0f} s with {}, number {} played in frame {}: {}", ms / 1000.0,
                         ours ? "OUR list for the other eye" : "the GAME's list", number, s_presents, what);
        if (marks.empty()) {
            spdlog::critical("[SceneTwin] FIND:   nothing is known about the steps inside it (no step of it went past the mod's hooks)");
        } else {
            size_t real = 0, answered = 0, late = 0;
            size_t open = marks.size();
            for (size_t i = 0; i < marks.size(); ++i) {
                if (marks[i].query == nullptr) {
                    continue;
                }
                ++real;
                BOOL done = FALSE;
                if (context->GetData(marks[i].query.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && done) {
                    ++answered;
                    late += open != marks.size() ? 1 : 0;
                } else if (open == marks.size()) {
                    open = i;
                }
            }
            if (open == marks.size() && marks.back().query == nullptr) {
                open = marks.size() - 1; // every mark answered: it is in the steps after the last mark
            }
            const uint32_t total = marks.back().step;
            if (open == marks.size()) {
                spdlog::critical("[SceneTwin] FIND:   all {} marks inside it are answered and no step comes after the last one (it has {} steps): the card is past its steps", real, total);
            } else {
                const uint32_t done_step = open == 0 ? 0 : marks[open - 1].step;
                spdlog::critical("[SceneTwin] FIND:   {} of the {} marks inside it are answered. The card has finished its step {} and has not finished step {} (it has {} steps). "
                                 "The steps in between, in order (call, counts, p pixel or c compute shader): {}",
                                 answered, real, done_step, marks[open].step, total, find_steps_text(marks[open].steps));
                if (late != 0) {
                    spdlog::critical("[SceneTwin] FIND:   ({} marks AFTER that place are answered: the marks are then not answered in order, and the place is not to be trusted)", late);
                }
                if (!marks.back().args.empty()) {
                    find_report_args(context, ours, marks.back().args, done_step > 8 ? done_step - 8 : 0, marks[open].step + 8);
                }
            }
        }
        spdlog::critical("[SceneTwin] FIND:   {}", memory_line());
        spdlog::default_logger()->flush();
    }
    // ---- a profile of both eyes' lists (30 Nov) ----
    // For choosing what to make faster. With it on the lists are played one at a time, as for
    // finding the freeze, and the mark after every step, in the GAME's lists ([0], the game's own
    // eye and everything the eyes share) and in OURS ([1], the other eye), reads the card's clock.
    // The time between two readings goes to the step between them, summed by what the step is
    // (call, shaders, what it draws into). Every 300 frames the two tables go to the log. Copies
    // and clears between two steps count towards the later step; what the game issues directly,
    // outside its lists, is not in it. (All of it on the thread that plays the lists and presents.)
    struct ProfKey {
        char kind;
        uint64_t shader, vs;
        uint16_t tw, th;
        uint8_t tfmt, tdepth;
        const char* call;
        bool operator<(const ProfKey& o) const {
            return std::tie(kind, shader, vs, tw, th, tfmt, tdepth) < std::tie(o.kind, o.shader, o.vs, o.tw, o.th, o.tfmt, o.tdepth);
        }
    };
    struct ProfSum {
        double ticks{ 0.0 };
        uint64_t steps{ 0 };
        // With the recorder of the counts on as well: [0] the indirect draws that drew nothing, [1] those that drew something.
        double drew_ticks[2]{};
        uint64_t drew_steps[2]{};
    };
    double s_prof_drew_ticks[2][2]{};
    uint64_t s_prof_drew_steps[2][2]{};
    std::map<ProfKey, ProfSum> s_prof_sums[2]{};
    ComPtr<ID3D11Query> s_prof_begin{};
    double s_prof_first[2]{}, s_prof_all[2]{};
    uint64_t s_prof_frames{ 0 }, s_prof_lists[2]{}, s_prof_freq{ 0 }, s_prof_unread{ 0 };

    // The twins copied again from their originals while the profile runs: how often and how big.
    struct ProfSync {
        uint64_t times{ 0 }, bytes{ 0 };
    };
    std::mutex s_prof_sync_mtx{};
    std::map<std::string, ProfSync> s_prof_syncs{};
    void prof_note_sync(const Holder* h, bool before_list) {
        if (!s_prof.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock _{ s_prof_sync_mtx };
        auto& s = s_prof_syncs[(before_list ? "before a list is played: " : "inside a list: ") + h->what];
        ++s.times;
        s.bytes += h->bytes;
    }

    // Just before one of our lists is played: the clock's reading it starts from.
    void prof_begin(ID3D11DeviceContext* context) {
        if (s_prof_begin == nullptr || s_prof_freq == 0) {
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            if (device == nullptr) {
                return;
            }
            D3D11_QUERY_DESC qd{};
            if (s_prof_begin == nullptr) {
                qd.Query = D3D11_QUERY_TIMESTAMP;
                device->CreateQuery(&qd, &s_prof_begin);
            }
            if (s_prof_freq == 0) {
                ComPtr<ID3D11Query> disjoint{};
                qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
                if (SUCCEEDED(device->CreateQuery(&qd, &disjoint))) {
                    context->Begin(disjoint.Get());
                    context->End(disjoint.Get());
                    context->Flush();
                    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
                    for (int i = 0; i < 200 && context->GetData(disjoint.Get(), &d, sizeof(d), 0) != S_OK; ++i) {
                        Sleep(1);
                    }
                    s_prof_freq = d.Frequency;
                }
            }
        }
        if (s_prof_begin != nullptr) {
            context->End(s_prof_begin.Get());
        }
    }
    // A list has been played (ours: 1, the game's: 0) and the card is done with it.
    void prof_collect(ID3D11DeviceContext* context, int ours, const std::vector<FindMark>& marks) {
        UINT64 prev = 0;
        if (s_prof_begin == nullptr || context->GetData(s_prof_begin.Get(), &prev, sizeof(prev), 0) != S_OK) {
            return;
        }
        ++s_prof_lists[ours];
        bool first = true;
        for (const auto& m : marks) {
            if (m.query == nullptr || !m.stamp) {
                continue;
            }
            UINT64 t = 0;
            if (context->GetData(m.query.Get(), &t, sizeof(t), 0) != S_OK) {
                ++s_prof_unread;
                continue;
            }
            const double d = t > prev ? (double)(t - prev) : 0.0;
            prev = t;
            s_prof_all[ours] += d;
            if (first) {
                // (The first step's time holds everything done before it, the mod's bringing of
                // twins up to date before a game's list included: kept apart.)
                first = false;
                s_prof_first[ours] += d;
                continue;
            }
            if (m.steps.empty()) {
                continue;
            }
            const auto& s = m.steps.back();
            auto& sum = s_prof_sums[ours][ProfKey{ s.kind, s.shader, s.vs, s.tw, s.th, s.tfmt, s.tdepth, s.call }];
            sum.ticks += d;
            ++sum.steps;
            if (const uint8_t drew = s_find.load(std::memory_order_relaxed) && m.step < s_find_step_drew.size() ? s_find_step_drew[m.step] : 0; drew != 0) {
                sum.drew_ticks[drew - 1] += d;
                ++sum.drew_steps[drew - 1];
                s_prof_drew_ticks[ours][drew - 1] += d;
                ++s_prof_drew_steps[ours][drew - 1];
            }
        }
    }
    void prof_report() {
        for (int ours = 0; ours < 2; ++ours) {
            if (s_prof_frames == 0 || s_prof_freq == 0 || s_prof_sums[ours].empty()) {
                continue;
            }
            const double to_ms = 1000.0 / (double)s_prof_freq / (double)s_prof_frames;
            std::vector<std::pair<ProfKey, ProfSum>> rows(s_prof_sums[ours].begin(), s_prof_sums[ours].end());
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
            spdlog::info("[SceneTwin] PROFILE: {} lists over {} frames: {:.2f} ms a frame in all, {:.1f} lists a frame; up to and including each list's first step {:.2f} ms; "
                         "{} kinds of step; clock readings missing: {}",
                         ours ? "the other eye's" : "the game's", s_prof_frames, s_prof_all[ours] * to_ms, (double)s_prof_lists[ours] / (double)s_prof_frames, s_prof_first[ours] * to_ms,
                         rows.size(), s_prof_unread);
            double rest = 0.0;
            uint64_t rest_steps = 0;
            size_t shown = 0;
            for (const auto& [k, sum] : rows) {
                if (shown >= 120) {
                    rest += sum.ticks;
                    rest_steps += sum.steps;
                    continue;
                }
                ++shown;
                char what[200];
                if (k.kind == 'c') {
                    snprintf(what, sizeof(what), "%s c:%016llx", k.call, (unsigned long long)k.shader);
                } else {
                    snprintf(what, sizeof(what), "%s v:%016llx p:%016llx into %ux%u fmt%u%s", k.call, (unsigned long long)k.vs, (unsigned long long)k.shader, (unsigned)k.tw, (unsigned)k.th,
                             (unsigned)k.tfmt, k.tdepth ? " (depth)" : "");
                }
                spdlog::info("[SceneTwin] PROFILE:   {:.3f} ms, {:.1f} steps a frame: {}", sum.ticks * to_ms, (double)sum.steps / (double)s_prof_frames, what);
            }
            if (rest_steps != 0) {
                spdlog::info("[SceneTwin] PROFILE:   {:.3f} ms, {:.1f} steps a frame: all the other kinds", rest * to_ms, (double)rest_steps / (double)s_prof_frames);
            }
            // (Lines of their own, so that tools reading the table above need not know of them.)
            if (s_prof_drew_steps[ours][0] + s_prof_drew_steps[ours][1] != 0) {
                const double f = (double)s_prof_frames;
                const double to_us = 1000000.0 / (double)s_prof_freq;
                const auto each = [&](double ticks, uint64_t steps) { return steps != 0 ? ticks * to_us / (double)steps : 0.0; };
                spdlog::info("[SceneTwin] EMPTY: {} lists over {} frames, the indirect draws whose counts were read: {:.0f} a frame drew NOTHING and took {:.3f} ms a frame ({:.2f} "
                             "millionths of a second each); {:.0f} a frame drew something and took {:.3f} ms ({:.2f} each). (The reading of the counts adds a small copy to each of "
                             "them, to the empty ones as to the others.) The kinds with the most time in empty draws:",
                             ours ? "the other eye's" : "the game's", s_prof_frames, s_prof_drew_steps[ours][0] / f, s_prof_drew_ticks[ours][0] * to_ms,
                             each(s_prof_drew_ticks[ours][0], s_prof_drew_steps[ours][0]), s_prof_drew_steps[ours][1] / f, s_prof_drew_ticks[ours][1] * to_ms,
                             each(s_prof_drew_ticks[ours][1], s_prof_drew_steps[ours][1]));
                std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.drew_ticks[0] > b.second.drew_ticks[0]; });
                for (size_t i = 0; i < rows.size() && i < 25; ++i) {
                    const auto& [k, sum] = rows[i];
                    if (sum.drew_steps[0] == 0) {
                        break;
                    }
                    spdlog::info("[SceneTwin] EMPTY:   v:{:016x} p:{:016x} into {}x{}{}: {:.1f} empty a frame, {:.3f} ms, {:.2f} each; {:.1f} drawing something, {:.3f} ms, {:.2f} each",
                                 k.vs, k.shader, (unsigned)k.tw, (unsigned)k.th, k.tdepth ? " (depth)" : "", sum.drew_steps[0] / f, sum.drew_ticks[0] * to_ms,
                                 each(sum.drew_ticks[0], sum.drew_steps[0]), sum.drew_steps[1] / f, sum.drew_ticks[1] * to_ms, each(sum.drew_ticks[1], sum.drew_steps[1]));
                }
            }
        }
        {
            std::scoped_lock _{ s_prof_sync_mtx };
            if (s_prof_frames != 0 && !s_prof_syncs.empty()) {
                std::vector<std::pair<std::string, ProfSync>> rows(s_prof_syncs.begin(), s_prof_syncs.end());
                std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
                uint64_t times = 0, bytes = 0;
                for (const auto& r : rows) {
                    times += r.second.times;
                    bytes += r.second.bytes;
                }
                spdlog::info("[SceneTwin] PROFILE: twins copied again from their originals: {:.1f} a frame, {:.1f} MB a frame, {} different ones", (double)times / (double)s_prof_frames,
                             (double)bytes / (double)s_prof_frames / (1024.0 * 1024.0), rows.size());
                size_t shown = 0;
                for (const auto& r : rows) {
                    if (shown++ >= 40) {
                        break;
                    }
                    spdlog::info("[SceneTwin] PROFILE:   copied {:.2f} times a frame, {:.2f} MB a frame: {}", (double)r.second.times / (double)s_prof_frames,
                                 (double)r.second.bytes / (double)s_prof_frames / (1024.0 * 1024.0), r.first);
                }
            }
            s_prof_syncs.clear();
        }
        for (int ours = 0; ours < 2; ++ours) {
            s_prof_sums[ours].clear();
            s_prof_first[ours] = s_prof_all[ours] = 0.0;
            s_prof_lists[ours] = 0;
            s_prof_drew_ticks[ours][0] = s_prof_drew_ticks[ours][1] = 0.0;
            s_prof_drew_steps[ours][0] = s_prof_drew_steps[ours][1] = 0;
        }
        s_prof_frames = s_prof_unread = 0;
    }

    // After a command list has been played on the main context: wait until the card has done it.
    void find_wait(ID3D11DeviceContext* context, bool ours, const std::string& what, std::vector<FindMark>& marks) {
        static ComPtr<ID3D11Query> s_event{}; // only ever used by the thread that plays the lists
        if (s_event == nullptr) {
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_EVENT;
            if (device == nullptr || FAILED(device->CreateQuery(&qd, &s_event))) {
                find_give_back(marks);
                return;
            }
        }
        const uint32_t number = s_trip_order + 1; // the number the tripwire is about to give this list
        const auto t0 = std::chrono::steady_clock::now();
        context->End(s_event.Get());
        context->Flush();
        HRESULT hr = S_FALSE;
        double ms = 0.0;
        const double report_at[5]{ 1000.0, 3000.0, 10000.0, 30000.0, 90000.0 };
        int reports = 0;
        for (;;) {
            BOOL done = FALSE;
            hr = context->GetData(s_event.Get(), &done, sizeof(done), 0);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if ((hr == S_OK && done) || FAILED(hr) || ms > 180000.0) {
                break;
            }
            if (reports < 5 && ms > report_at[reports]) {
                ++reports;
                find_report(context, ours, number, what, marks, ms);
            }
            if (ms > 20.0) {
                Sleep(1);
            }
        }
        ++s_find_waits;
        s_find_wait_ms += ms;
        s_find_longest = (std::max)(s_find_longest, ms);
        if (hr == S_OK && ms <= 180000.0) {
            if (s_find.load(std::memory_order_relaxed)) {
                find_args_done(context, ours, number, marks);
            }
            if (s_prof.load(std::memory_order_relaxed)) {
                prof_collect(context, ours ? 1 : 0, marks);
            }
        }
        if (FAILED(hr)) {
            spdlog::critical("[SceneTwin] FIND: {}, number {} played in frame {}: the graphics device stopped answering after {:.0f} ms (0x{:08x}): {}",
                             ours ? "OUR list for the other eye" : "the GAME's list", number, s_presents, ms, (uint32_t)hr, what);
            spdlog::default_logger()->flush();
        } else if ((reports != 0 || ms > 40.0) && s_find_lines.fetch_add(1, std::memory_order_relaxed) < 400) {
            spdlog::info("[SceneTwin] FIND: {}, number {} played in frame {}, took {:.0f} ms{}: {}", ours ? "OUR list for the other eye" : "the GAME's list", number, s_presents, ms,
                         ms > 180000.0 ? " and was NOT finished (given up waiting)" : "", what);
            if (reports != 0) {
                spdlog::default_logger()->flush();
            }
        }
        find_give_back(marks);
    }

    // ---- what the indoor areas' culling step is given for the other eye (1 Dec) ----
    // The card stopped answering in OUR list in the frame the game cuts to the camera of its
    // Options screen; "Find the freeze" named the step: DISPATCH 9x6 of 89e3baff63d834fd
    // (GIIntersectVolumesHi). That shader loops VolumeCount times, and for each volume as many
    // times as PlaneDesc[volume] says, both numbers out of GIIndoorVolumes_cbuffer (8708 bytes:
    // 256 planes, 16 x int4 PlaneDesc at byte 4096, VolumeCount at byte 8704). The planes are
    // relative to the eye, so the other eye is given a copy made by the mod (patched_other) from
    // what the game last wrote. Every such copy is noted here, and the last ones are part of the
    // freeze report; a copy whose numbers cannot be right is given no volumes at all.
    struct IndoorNote {
        uint32_t present;
        int source;        // 0 no copy (the game's own buffer stays), 1 this list's own writing, 2 another list's
        int why;           // for source 0: 0 way to the other eye not known, 1 contents not kept, 2 too large, 3 nothing to change
        uint32_t size, game_size;
        int32_t count, first_start, first_planes, most_planes;
        bool absurd;
        float view[3];
    };
    constexpr size_t k_indoor_ring = 64;
    std::mutex s_indoor_mtx{};
    IndoorNote s_indoor[k_indoor_ring]{};
    size_t s_indoor_count{ 0 };
    std::atomic<uint32_t> s_indoor_absurd{ 0 };
    void indoor_note(const IndoorNote& n) {
        std::scoped_lock _{ s_indoor_mtx };
        s_indoor[s_indoor_count % k_indoor_ring] = n;
        ++s_indoor_count;
    }
    std::string indoor_history() {
        std::scoped_lock _{ s_indoor_mtx };
        std::string out{};
        const size_t have = (std::min)(s_indoor_count, (size_t)40);
        for (size_t i = s_indoor_count - have; i < s_indoor_count; ++i) {
            const auto& n = s_indoor[i % k_indoor_ring];
            char one[260];
            if (n.source == 0) {
                snprintf(one, sizeof(one), " [frame %u: NO copy (%s), the game's own buffer of %u bytes stays]", n.present,
                         n.why == 0 ? "the way to the other eye not known" : n.why == 1 ? "what the game wrote is not on file" : n.why == 2 ? "too large" : "nothing to change",
                         n.game_size);
            } else if (n.source == 3) {
                snprintf(one, sizeof(one), " [frame %u: a copy of %u bytes for the game's buffer of %u bytes (too short for the indoor areas' numbers)]", n.present, n.size, n.game_size);
            } else {
                snprintf(one, sizeof(one), " [frame %u: from %s, %u bytes, %d volumes, first %d+%d planes, most %d%s, moved %.4f %.4f %.4f]", n.present,
                         n.source == 1 ? "this list's writing" : "another list's writing", n.size, n.count, n.first_start, n.first_planes, n.most_planes,
                         n.absurd ? " ABSURD: given no volumes" : "", n.view[0], n.view[1], n.view[2]);
            }
            out += one;
        }
        return out.empty() ? " none noted" : out;
    }

    // Memory, as a line in the log whenever it has grown by half a gigabyte or 20 s have passed
    // (30 Nov: the frozen game held 10 GB after two minutes, and this PC has no page file: if the
    // both-eyes mode eats memory, everything seizes up when the PC's commit limit is reached).
    std::string memory_line() {
        PROCESS_MEMORY_COUNTERS_EX pm{};
        pm.cb = sizeof(pm);
        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm));
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        const double gb = 1024.0 * 1024.0 * 1024.0;
        char text[520];
        snprintf(text, sizeof(text),
                 "this process holds %.2f GB of its own (%.2f GB in RAM); the PC: %.1f of %.1f GB committed, %.1f GB of RAM free; both eyes %s; twins alive: %.0f MB; "
                 "our copies of the game's constant buffers made so far: %u (%.1f MB asked for); the camera's place in the game's world: %.1f, %.1f, %.1f",
                 (double)pm.PrivateUsage / gb, (double)pm.WorkingSetSize / gb, (double)(ms.ullTotalPageFile - ms.ullAvailPageFile) / gb, (double)ms.ullTotalPageFile / gb,
                 (double)ms.ullAvailPhys / gb, s_enabled.load(std::memory_order_relaxed) ? "on" : "off", (double)s_live_bytes.load() / (1024.0 * 1024.0),
                 s_copies_made.load(), (double)s_copies_bytes.load() / (1024.0 * 1024.0), s_place[0].load(), s_place[1].load(), s_place[2].load());
        return std::string{ text } + "; " + gpu_text();
    }
    uint64_t own_memory() {
        PROCESS_MEMORY_COUNTERS_EX pm{};
        pm.cb = sizeof(pm);
        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm));
        return pm.PrivateUsage;
    }

    // ---- which threads the processor's time goes to (26 Dec) ----
    // Every instrument until then read the graphics card's clock, which cannot tell a busy card
    // from one that waits for the thread that feeds it. Read every 5 s by the watchdog's thread:
    // the share of one core that each thread of this process used, the busiest named by the
    // module they started in (the graphics driver's own worker thread is one of them: on the author's
    // PC it was the busiest thread of all, 26 Dec). Goes into the pace line.
    std::mutex s_cpu_mtx{};
    std::string s_cpu_text{}; // guarded by s_cpu_mtx
    std::atomic<DWORD> s_present_thread{ 0 };
    void cpu_sample() {
        static std::unordered_map<DWORD, uint64_t> s_before{};
        static std::chrono::steady_clock::time_point s_at{};
        using QueryFn = LONG(WINAPI*)(HANDLE, int, void*, ULONG, ULONG*);
        static const auto query = (QueryFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
        const auto now = std::chrono::steady_clock::now();
        const double wall = s_at.time_since_epoch().count() != 0 ? std::chrono::duration<double>(now - s_at).count() : 0.0;
        s_at = now;
        struct One {
            DWORD id;
            double share;
            uintptr_t start;
        };
        std::vector<One> all{};
        std::unordered_map<DWORD, uint64_t> seen{};
        const DWORD pid = GetCurrentProcessId();
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            return;
        }
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid) {
                continue;
            }
            const HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (h == nullptr) {
                continue;
            }
            FILETIME made{}, ended{}, kernel{}, user{};
            if (GetThreadTimes(h, &made, &ended, &kernel, &user)) {
                const uint64_t used = (((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) + (((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime);
                seen[te.th32ThreadID] = used;
                const auto it = s_before.find(te.th32ThreadID);
                if (wall > 0.5 && it != s_before.end() && used >= it->second) {
                    One one{ te.th32ThreadID, (double)(used - it->second) / 1.0e7 / wall * 100.0, 0 };
                    if (one.share >= 15.0 && query != nullptr) {
                        query(h, 9 /* the address the thread started at */, &one.start, sizeof(one.start), nullptr);
                    }
                    all.push_back(one);
                }
            }
            CloseHandle(h);
        }
        CloseHandle(snap);
        s_before.swap(seen);
        if (all.empty()) {
            return;
        }
        std::sort(all.begin(), all.end(), [](const One& a, const One& b) { return a.share > b.share; });
        double sum = 0.0, presenting = -1.0;
        const DWORD present_thread = s_present_thread.load(std::memory_order_relaxed);
        for (const auto& one : all) {
            sum += one.share;
            if (one.id == present_thread) {
                presenting = one.share;
            }
        }
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        char text[900];
        int at = snprintf(text, sizeof(text), "the processor over the last %.1f s: all of this process's threads together used %.0f%% of one core (the PC has %u); the busiest",
                          wall, sum, (unsigned)si.dwNumberOfProcessors);
        for (size_t i = 0; i < all.size() && i < 8 && all[i].share >= 15.0 && at < (int)sizeof(text) - 120; ++i) {
            char name[MAX_PATH]{ "?" };
            HMODULE module = nullptr;
            if (all[i].start != 0 && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)all[i].start, &module) &&
                module != nullptr) {
                char path[MAX_PATH]{};
                if (GetModuleFileNameA(module, path, MAX_PATH) != 0) {
                    const char* slash = strrchr(path, '\\');
                    snprintf(name, sizeof(name), "%s", slash != nullptr ? slash + 1 : path);
                }
            }
            at += snprintf(text + at, sizeof(text) - at, "%s %.0f%% (%sstarted in %s)", i == 0 ? ":" : ",", all[i].share, all[i].id == present_thread ? "the presenting thread, " : "",
                           name);
        }
        if (presenting >= 0.0 && at < (int)sizeof(text) - 60) {
            snprintf(text + at, sizeof(text) - at, "; the presenting thread: %.0f%%", presenting);
        }
        std::scoped_lock _{ s_cpu_mtx };
        s_cpu_text = text;
    }

    void trip_watchdog() {
        std::thread(gpu_reader).detach();
        int64_t reported = 0;
        uint64_t memory_logged = 0;
        int64_t memory_at = 0;
        int64_t low_logged = 0;
        uint32_t beats = 0;
        for (;;) {
            Sleep(500);
            if (++beats % 10 == 0) {
                cpu_sample();
            }
            {
                MEMORYSTATUSEX ms{};
                ms.dwLength = sizeof(ms);
                if (GlobalMemoryStatusEx(&ms)) {
                    const uint32_t left = (uint32_t)(std::min<uint64_t>)(ms.ullAvailPageFile >> 20, 0xFFFFFFFEu);
                    s_memory_left_mb.store(left, std::memory_order_relaxed);
                    s_memory_limit_mb.store((uint32_t)(std::min<uint64_t>)(ms.ullTotalPageFile >> 20, 0xFFFFFFFEu), std::memory_order_relaxed);
                    if (left < s_memory_least_mb.load(std::memory_order_relaxed)) {
                        s_memory_least_mb.store(left, std::memory_order_relaxed);
                    }
                    if (left < s_memory_low_mb.load(std::memory_order_relaxed)) {
                        const int64_t now = trip_now();
                        s_memory_low_at.store(now, std::memory_order_relaxed);
                        if (low_logged == 0 || now - low_logged > 60000) {
                            low_logged = now;
                            spdlog::warn("[SceneTwin] MEMORY LOW: the PC can promise only {} MB more to all programs together. Past that the game or other programs close by "
                                         "themselves (a crash of the game's own reading address 0). Close other programs (web browsers, launchers) or let Windows manage a "
                                         "page file. Now: {}",
                                         left, memory_line());
                        }
                    }
                }
            }
            {
                const uint64_t now_bytes = own_memory();
                const int64_t now = trip_now();
                if (now_bytes > memory_logged + (512ull << 20) || now_bytes + (512ull << 20) < memory_logged || now - memory_at > (s_enabled.load(std::memory_order_relaxed) ? 5000 : 20000)) {
                    memory_logged = now_bytes;
                    memory_at = now;
                    spdlog::info("[SceneTwin] memory: {}", memory_line());
                }
            }
            const int64_t beat = s_trip_beat.load(std::memory_order_relaxed);
            if (beat == 0 || beat == reported || trip_now() - beat < 4000) {
                continue;
            }
            std::vector<std::string> lines{};
            {
                std::scoped_lock _{ s_trip_mtx };
                std::vector<const Trip*> open{};
                for (const auto& t : s_trip) {
                    if (t.pending) {
                        open.push_back(&t);
                    }
                }
                std::sort(open.begin(), open.end(), [](const Trip* a, const Trip* b) { return a->present != b->present ? a->present < b->present : a->order < b->order; });
                for (size_t i = 0; i < open.size() && i < 8; ++i) {
                    const auto& t = *open[i];
                    char head[160];
                    snprintf(head, sizeof(head), "(%zu) %s, number %u played in frame %u", i + 1, t.ours ? "OUR list for the other eye" : "the GAME's list", t.order, t.present);
                    std::string line{ head };
                    if (!t.note.empty()) {
                        line += ": " + t.note;
                    }
                    if (t.ours) {
                        line += ": " + std::to_string(t.solid) + " steps of the solid world, " + std::to_string(t.repeats) + " repeated steps; their shaders:" +
                                watch_shader_text(t.shaders);
                    }
                    lines.push_back(line);
                }
                if (open.size() > 8) {
                    lines.push_back("... and " + std::to_string(open.size() - 8) + " more after those");
                }
            }
            reported = beat;
            if (lines.empty()) {
                continue; // the game simply is not presenting (a pause of its own)
            }
            spdlog::critical("[SceneTwin] STUCK: memory: {}", memory_line());
            {
                std::string frames{};
                const uint32_t next = s_frame_ring_next.load(std::memory_order_relaxed);
                for (size_t i = 0; i < k_frame_ring; ++i) {
                    const uint32_t v = s_frame_ms[(next + i) % k_frame_ring].load(std::memory_order_relaxed);
                    if (v != 0) {
                        frames += " " + std::to_string((v + 5) / 10);
                    }
                }
                spdlog::critical("[SceneTwin] STUCK: the frames before it took, in ms, oldest first (the last one is the last frame that was finished):{}", frames);
            }
            spdlog::critical("[SceneTwin] STUCK: the graphics card over the last 45 s, one reading a second, oldest first (temperature/busy/power/memory in use):{}", gpu_history());
            spdlog::critical("[SceneTwin] STUCK: the indoor areas' numbers given to the other eye's lists, oldest first ({} found absurd so far):{}",
                             s_indoor_absurd.load(std::memory_order_relaxed), indoor_history());
            spdlog::critical("[SceneTwin] STUCK: the thread that presents was last seen {:.1f} s ago, about to do this: {}",
                             (double)(trip_now() - s_trip_where_at.load(std::memory_order_relaxed)) / 1000.0, s_trip_where.load(std::memory_order_relaxed));
            spdlog::critical("[SceneTwin] STUCK: no present for {:.1f} s and the graphics card has not answered these lists yet (oldest first; the oldest is where it is):",
                             (double)(trip_now() - beat) / 1000.0);
            for (const auto& line : lines) {
                spdlog::critical("[SceneTwin] STUCK:   {}", line);
            }
            spdlog::default_logger()->flush();
        }
    }

    // After a command list has been played on the main context.
    void trip_issue(ID3D11DeviceContext* context, bool ours, uint32_t solid, uint32_t repeats, const std::vector<std::pair<char, uint64_t>>* shaders,
                    std::string note = {}) {
        if (s_trip_broken.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock _{ s_trip_mtx };
        auto& t = s_trip[s_trip_next];
        s_trip_next = (s_trip_next + 1) % k_trips;
        if (t.query == nullptr) {
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_EVENT;
            if (device == nullptr || FAILED(device->CreateQuery(&qd, &t.query))) {
                s_trip_broken = true;
                return;
            }
        }
        context->End(t.query.Get());
        t.pending = true;
        t.ours = ours;
        t.present = s_presents;
        t.order = ++s_trip_order;
        t.solid = solid;
        t.repeats = repeats;
        t.note = std::move(note);
        if (shaders != nullptr) {
            t.shaders = *shaders;
        } else {
            t.shaders.clear();
        }
        if (!s_trip_thread.exchange(true)) {
            s_trip_beat.store(trip_now(), std::memory_order_relaxed);
            std::thread(trip_watchdog).detach();
        }
    }

    // At every present: tick off what the card has answered. Never waits.
    void trip_poll(ID3D11DeviceContext* context) {
        std::scoped_lock _{ s_trip_mtx };
        for (auto& t : s_trip) {
            if (!t.pending) {
                continue;
            }
            BOOL done = FALSE;
            if (context->GetData(t.query.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && done) {
                t.pending = false;
            }
        }
        uint32_t open = 0;
        for (const auto& t : s_trip) {
            open += t.pending ? 1 : 0;
        }
        s_trip_open.store(open, std::memory_order_relaxed);
        s_trip_order = 0;
        s_trip_beat.store(trip_now(), std::memory_order_relaxed);
    }

    // The watch: wait until the graphics card has done everything given to it so far, and say how long that took.
    void watch_wait(ID3D11DeviceContext* context, const char* what, uint32_t index) {
        static ComPtr<ID3D11Query> s_event{}; // only ever used by the thread that plays the lists
        if (s_event == nullptr) {
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_EVENT;
            if (device == nullptr || FAILED(device->CreateQuery(&qd, &s_event))) {
                return;
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        context->End(s_event.Get());
        context->Flush();
        HRESULT hr = S_FALSE;
        double ms = 0.0;
        for (;;) {
            BOOL done = FALSE;
            hr = context->GetData(s_event.Get(), &done, sizeof(done), 0);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if ((hr == S_OK && done) || FAILED(hr) || ms > 180000.0) {
                break;
            }
            if (ms > 20.0) {
                Sleep(1);
            }
        }
        if (FAILED(hr)) {
            spdlog::info("[SceneTwin] watch: {} #{}: the graphics device stopped answering after {:.0f} ms (0x{:08x})", what, index, ms, (uint32_t)hr);
        } else if (ms > 250.0) {
            spdlog::info("[SceneTwin] watch: {} #{} finished after {:.0f} ms  <-- SLOW", what, index, ms);
        } else {
            spdlog::info("[SceneTwin] watch: {} #{} finished after {:.1f} ms", what, index, ms);
        }
        spdlog::default_logger()->flush();
    }
    std::string watch_shader_text(const std::vector<std::pair<char, uint64_t>>& shaders) {
        std::string out{};
        std::vector<uint64_t> seen{};
        for (const auto& [kind, hash] : shaders) {
            if (std::find(seen.begin(), seen.end(), hash) != seen.end()) {
                continue;
            }
            seen.push_back(hash);
            char text[32];
            snprintf(text, sizeof(text), " %c:%016llx", kind, (unsigned long long)hash);
            out += text;
        }
        return out;
    }

    // The game has just played a list: play ours for the other eye.
    void play_second(ID3D11DeviceContext* context, Meta& m, bool state_kept) {
        scenetwin::Guard guard{};
        const bool watching = s_watch_frames.load(std::memory_order_relaxed) > 0;
        const uint32_t watch_index = s_watch_lists.load(std::memory_order_relaxed);
        if (watching) {
            spdlog::info("[SceneTwin] watch: about to play OUR list #{}: {} steps of the solid world, {} repeated steps; their shaders (c compute, p pixel):{}", watch_index,
                         m.solid_steps, m.watch_repeats, watch_shader_text(m.watch_shaders));
            spdlog::default_logger()->flush();
        }
        if (s_hold_frames.load(std::memory_order_relaxed) > 0) {
            // The hold: the game has just made its pictures anew. Not played.
            s_held_present.store(s_presents, std::memory_order_relaxed);
            s_held_lists.fetch_add(1, std::memory_order_relaxed);
            if (watching) {
                spdlog::info("[SceneTwin] watch: OUR list #{} NOT played (the hold)", watch_index);
            }
            return;
        }
        if (m.have_eye) {
            set_eye(context, m.eye_value);
        } else if (m.solid_steps != 0) {
            ++s_eye_unknown;
        }
        scenegrab::mark_part(context, 5);
        if (s_find.load(std::memory_order_relaxed)) {
            find_preflight(context, m.find_marks);
        }
        if (s_prof.load(std::memory_order_relaxed)) {
            prof_begin(context);
        }
        context->ExecuteCommandList(m.second.Get(), state_kept ? TRUE : FALSE);
        scenegrab::mark_part(context, 3);
        if (watching) {
            watch_wait(context, "OUR list", watch_index);
        } else if (find_on()) {
            find_wait(context, true, std::to_string(m.solid_steps) + " steps of the solid world, " + std::to_string(m.watch_repeats) + " repeated steps", m.find_marks);
        }
        trip_issue(context, true, m.solid_steps, m.watch_repeats, &m.watch_shaders);
        ++s_replayed_lists;
        s_replayed_steps += m.solid_steps;
        const auto* motion_raw = s_scene_motion_raw.load(std::memory_order_relaxed);
        for (auto* h : m.solid_holders) {
            // Drawn for the other eye just now: up to date.
            h->dirty.store(false, std::memory_order_relaxed);
            h->generation.store(s_generation.load(std::memory_order_relaxed), std::memory_order_relaxed);
            if (h->orig == motion_raw && m.solid_steps != 0) {
                s_motion_fix_pending = true;
            }
        }
        if (recording()) {
            char eye[120]{};
            if (m.solid_steps != 0) {
                if (m.have_eye) {
                    snprintf(eye, sizeof(eye), "; eye shift %.5f, %.5f", m.eye_value[0], m.eye_value[1]);
                } else {
                    snprintf(eye, sizeof(eye), "; eye shift NOT known for this list, left at %.5f, %.5f", s_eye_set[0], s_eye_set[1]);
                }
            }
            record("list " + std::to_string(s_exec_index) + ": our second list played after it" +
                   (m.solid_steps != 0 ? " (" + std::to_string(m.solid_steps) + " steps of the solid world in it" + eye + ")" : ""));
        }
    }

    // Buffers the game adds to bit by bit (mapped with WRITE_NO_OVERWRITE): see FrameLog.cpp, h_unmap.
    std::atomic<ID3D11Resource*> s_append[256]{};
    size_t append_slot(const void* p) { return (size_t)(((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull >> 56); }

    // ---- comparing twins with their originals (present thread) -----------------------------------
    struct Compared {
        bool done{ false };
        uint64_t bytes{ 0 }, differing{ 0 };
        int largest{ 0 };          // largest difference of any one byte
        std::string detail{};      // for pictures whose values can be read: how large the differences are
    };

    float half_to_float(uint16_t h) {
        const int e = (h >> 10) & 0x1F;
        const int m = h & 0x3FF;
        float v;
        if (e == 0) {
            v = std::ldexp((float)m, -24);
        } else if (e == 31) {
            v = 65536.0f; // infinities and the like: treated as one large value
        } else {
            v = std::ldexp((float)(m | 0x400), e - 25);
        }
        return (h & 0x8000) ? -v : v;
    }

    std::wstring capture_dir() {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring dir{ path };
        const auto slash = dir.find_last_of(L"\\/");
        dir = (slash == std::wstring::npos ? L"." : dir.substr(0, slash)) + L"\\vr_capture";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }

    // Saves are numbered on from the highest number already in vr_capture. (Counted from 1 in every run until
    // 31 Dec 2026: the first save of a run went over the one of the run before.)
    void number_saves_on() {
        static bool done = false;
        if (done) {
            return;
        }
        done = true;
        int highest = 0;
        WIN32_FIND_DATAW found{};
        const HANDLE h = FindFirstFileW((capture_dir() + L"\\*").c_str(), &found);
        if (h == INVALID_HANDLE_VALUE) {
            return;
        }
        do {
            for (const wchar_t* start : { L"twincmp", L"twin_uses_", L"depth_steps_", L"clouds_", L"hud_panel" }) {
                const size_t length = wcslen(start);
                if (_wcsnicmp(found.cFileName, start, length) == 0) {
                    highest = std::max(highest, std::min(_wtoi(found.cFileName + length), 99999));
                }
            }
        } while (FindNextFileW(h, &found));
        FindClose(h);
        s_compare_set = std::max(s_compare_set, highest);
    }

    // ---- study: one frame's drawing into the scene's depth, step by step ---------------------------
    // Which of the game's steps have the scene's depth selected, how each is treated (drawn for the
    // other eye in a second list, one by one, repeated the ordinary way, or not at all), and whether
    // the eye's shift reaches the shaders of the ones that are. Taken in the frames just before a
    // comparison and written with it (vr_capture\depth_steps_<n>.txt, summary in the log).
    struct DepthNote {
        uintptr_t context{ 0 };
        uint64_t shader[5]{};      // vertex, hull, domain, geometry, pixel
        uint32_t frame{ 0 };
        uint8_t path{ 0 };         // 0 second list, 1 one by one, 2 repeated the ordinary way, 3 not drawn for the other eye
        uint8_t mode{ 0 };
        uint8_t immediate{ 0 };
        uint8_t colours{ 0 };
        uint8_t depth_on{ 0 }, depth_write{ 0 }, depth_func{ 0 }, stencil_on{ 0 };
        uint8_t state[3]{};        // what became of the vertex, domain and geometry shader (shaderlist::shift_state_of)
        uint8_t eye[3]{};          // slot 13 of those stages where the step is drawn for the other eye: 0 nothing, 1 the eye's buffer, 2 something else
        uint8_t own_depth{ 0 };    // there, the depth selected is not the game's own
        // Where the step is drawn for the other eye on a context of its own: its inputs that have
        // a twin (tables and buffers the game's culling fills, above all), and which of the two
        // that context has selected: "vs3=t55" the twin, "vs3=GAME(t55)" the game's eye's although
        // there is a twin, "vs3=?(t55)" something else.
        // After a twin's number, "@2": two steps that are not repeated had written the original
        // earlier in the same list when this step read it. The other eye's list is played after
        // the game's whole list: if a later step of the list writes the original again, the other
        // eye's drawing of this step reads the later contents, the game's eye's read these.
        std::string inputs{};
        uint8_t game_eye_inputs{ 0 }; // how many of them are the game's eye's
        uint32_t list{ 0 };           // which list of its context the step is in
        std::vector<std::pair<uint32_t, uint32_t>> versions{}; // those inputs: twin's number, writes before this step
    };
    std::mutex s_notes_mtx{};
    std::vector<DepthNote> s_notes{};
    std::atomic<int> s_notes_state{ 0 }; // 2: running
    std::atomic<uint32_t> s_notes_frame{ 0 };

    void note_depth_step(ID3D11DeviceContext* game, ID3D11DeviceContext* other, int path) {
        DepthNote n{};
        ID3D11RenderTargetView* rt[8]{};
        ComPtr<ID3D11DepthStencilView> dsv{};
        game->OMGetRenderTargets(8, rt, &dsv);
        for (auto* v : rt) {
            if (v != nullptr) {
                ++n.colours;
                v->Release();
            }
        }
        if (dsv == nullptr) {
            return;
        }
        const auto* scene_depth = s_scene_depth_raw.load(std::memory_order_relaxed);
        ComPtr<ID3D11Resource> r{};
        dsv->GetResource(&r);
        if (path != 1 && r.Get() != scene_depth) {
            return; // (one by one: the twins are selected on the game's own context at this point)
        }
        auto* t = track_of(game);
        n.context = (uintptr_t)game;
        n.list = t != nullptr ? t->list_ordinal : 0;
        n.frame = s_notes_frame.load(std::memory_order_relaxed);
        n.path = (uint8_t)path;
        n.mode = t != nullptr ? (uint8_t)t->mode : (uint8_t)255;
        n.immediate = t != nullptr && t->immediate;
        ComPtr<ID3D11DepthStencilState> dss{};
        UINT ref = 0;
        game->OMGetDepthStencilState(&dss, &ref);
        if (dss != nullptr) {
            D3D11_DEPTH_STENCIL_DESC d{};
            dss->GetDesc(&d);
            n.depth_on = d.DepthEnable != FALSE;
            n.depth_write = d.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
            n.depth_func = (uint8_t)d.DepthFunc;
            n.stencil_on = d.StencilEnable != FALSE;
        } else {
            n.depth_on = n.depth_write = 1;
            n.depth_func = (uint8_t)D3D11_COMPARISON_LESS;
        }
        const int stages[5]{ ST_VS, ST_HS, ST_DS, ST_GS, ST_PS };
        for (int i = 0; i < 5; ++i) {
            const auto shader = stage_shader(game, stages[i]);
            n.shader[i] = shader != nullptr ? (shaderlist::hash_of(shader.Get()) | 1) : 0; // (never 0 for a shader that is there)
            if (stages[i] == ST_VS) {
                n.state[0] = (uint8_t)shaderlist::shift_state_of(shader.Get());
            } else if (stages[i] == ST_DS) {
                n.state[1] = (uint8_t)shaderlist::shift_state_of(shader.Get());
            } else if (stages[i] == ST_GS) {
                n.state[2] = (uint8_t)shaderlist::shift_state_of(shader.Get());
            }
        }
        if (other != nullptr) {
            const int eye_stages[3]{ ST_VS, ST_DS, ST_GS };
            for (int k = 0; k < 3; ++k) {
                ID3D11Buffer* b = nullptr;
                (other->*k_stage[eye_stages[k]].get_cb)(shadershift::k_slot, 1, &b);
                n.eye[k] = b == nullptr ? 0 : (b == s_eye_buffer.Get() ? 1 : 2);
                if (b != nullptr) {
                    b->Release();
                }
            }
            ComPtr<ID3D11DepthStencilView> other_dsv{};
            other->OMGetRenderTargets(0, nullptr, &other_dsv);
            ComPtr<ID3D11Resource> other_r{};
            if (other_dsv != nullptr) {
                other_dsv->GetResource(&other_r);
            }
            n.own_depth = other_r != nullptr && other_r.Get() != scene_depth;
        }
        if (other != nullptr && other != game && path != 2) { // (the ordinary repeats find their twins step by step, on the game's own context)
            const char* names[5]{ "vs", "hs", "ds", "gs", "ps" };
            const auto tell = [&](const char* stage, unsigned slot, ID3D11Resource* resource, bool same, bool is_twin, const Holder* h) {
                char text[80]{};
                uint32_t written = 0;
                if (t != nullptr) {
                    for (const auto& e : t->list_written) {
                        written = e.first == h ? e.second : written;
                    }
                }
                char at[16]{};
                if (written != 0) {
                    snprintf(at, sizeof(at), "@%u", written);
                }
                if (is_twin) {
                    snprintf(text, sizeof(text), " %s%u=t%u%s", stage, slot, h->number, at);
                } else {
                    snprintf(text, sizeof(text), " %s%u=%s(t%u%s%s)", stage, slot, same ? "GAME" : "?", h->number, at, needs_sync(h) ? ",waiting" : "");
                    n.game_eye_inputs += same && n.game_eye_inputs < 255 ? 1 : 0;
                }
                if (n.versions.size() < 24) {
                    n.versions.emplace_back(h->number, written);
                }
                if (n.inputs.size() < 600) {
                    n.inputs += text;
                }
            };
            for (int i = 0; i < 5; ++i) {
                if (n.shader[i] == 0) {
                    continue;
                }
                ID3D11ShaderResourceView* a[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
                ID3D11ShaderResourceView* b[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
                (game->*k_stage[stages[i]].get_srv)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, a);
                (other->*k_stage[stages[i]].get_srv)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, b);
                for (unsigned k = 0; k < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++k) {
                    if (a[k] != nullptr) {
                        ComPtr<ID3D11Resource> ra{}, rb{};
                        a[k]->GetResource(&ra);
                        if (b[k] != nullptr) {
                            b[k]->GetResource(&rb);
                        }
                        if (ra != nullptr && maybe_twinned(ra.Get())) {
                            if (auto* h = private_object<Holder>(ra.Get(), k_twin_guid)) {
                                tell(names[i], k, ra.Get(), rb == ra, rb != nullptr && rb == h->twin, h);
                                h->Release();
                            }
                        }
                        a[k]->Release();
                    }
                    if (b[k] != nullptr) {
                        b[k]->Release();
                    }
                }
            }
            ID3D11Buffer* va[16]{};
            ID3D11Buffer* vb[16]{};
            UINT strides[16]{}, offsets[16]{};
            game->IAGetVertexBuffers(0, 16, va, strides, offsets);
            other->IAGetVertexBuffers(0, 16, vb, strides, offsets);
            for (unsigned k = 0; k < 16; ++k) {
                if (va[k] != nullptr && maybe_twinned(va[k])) {
                    if (auto* h = private_object<Holder>(va[k], k_twin_guid)) {
                        tell("vb", k, va[k], vb[k] == va[k], vb[k] != nullptr && vb[k] == h->twin.Get(), h);
                        h->Release();
                    }
                }
                if (va[k] != nullptr) va[k]->Release();
                if (vb[k] != nullptr) vb[k]->Release();
            }
            ComPtr<ID3D11Buffer> ia{}, ib{};
            DXGI_FORMAT format{};
            UINT offset = 0;
            game->IAGetIndexBuffer(&ia, &format, &offset);
            other->IAGetIndexBuffer(&ib, &format, &offset);
            if (ia != nullptr && maybe_twinned(ia.Get())) {
                if (auto* h = private_object<Holder>(ia.Get(), k_twin_guid)) {
                    tell("ib", 0, ia.Get(), ib == ia, ib != nullptr && ib.Get() == h->twin.Get(), h);
                    h->Release();
                }
            }
        }
        std::scoped_lock _{ s_notes_mtx };
        if (s_notes.size() < 200000) {
            s_notes.push_back(n);
        }
    }

    void write_depth_notes() {
        std::vector<DepthNote> notes{};
        {
            std::scoped_lock _{ s_notes_mtx };
            notes.swap(s_notes);
        }
        static int s_number = 0;
        s_number = std::max(s_number + 1, s_compare_set); // (the number of the comparison just written)
        const char* paths[4]{ "drawn for the other eye in a second list", "drawn for the other eye one by one", "repeated the ordinary way",
                              "NOT drawn for the other eye" };
        const char* states[4]{ "not known", "altered", "needs none", "NOT altered" };
        const char* eyes[3]{ "no", "yes", "something else is in the slot" };
        struct Group {
            uint32_t count{ 0 };
            std::vector<uint64_t> vertex{};
        };
        std::map<std::string, Group> groups{};
        uint32_t game_eye_steps = 0, with_inputs = 0;
        std::string game_eye_first{};
        // The most writes any step of a list had before it when it read a twin's original: a step
        // that read it with fewer is drawn for the other eye with later contents than the game's eye's.
        std::map<std::tuple<uint64_t, uint32_t, uint32_t>, uint32_t> most{};
        for (const auto& n : notes) {
            for (const auto& [twin, written] : n.versions) {
                auto& m = most[{ n.context, n.list, twin }];
                m = (std::max)(m, written);
            }
        }
        uint32_t later_steps = 0;
        std::string later_first{};
        std::map<uint32_t, uint32_t> later_twins{};
        FILE* f = _wfopen((capture_dir() + L"\\depth_steps_" + std::to_wstring(s_number) + L".txt").c_str(), L"w");
        if (f != nullptr) {
            fprintf(f, "frame context list path mode immediate colours depth_on depth_write depth_func stencil vs hs ds gs ps state_v state_d state_g eye_v eye_d eye_g own_depth inputs_that_have_twins\n");
        }
        for (const auto& n : notes) {
            if (f != nullptr) {
                fprintf(f, "%u %llx %u %u %u %u %u %u %u %u %u %016llx %016llx %016llx %016llx %016llx %u %u %u %u %u %u %u%s\n", n.frame, (unsigned long long)n.context, n.list, n.path,
                        n.mode, n.immediate, n.colours, n.depth_on, n.depth_write, n.depth_func, n.stencil_on, (unsigned long long)n.shader[0],
                        (unsigned long long)n.shader[1], (unsigned long long)n.shader[2], (unsigned long long)n.shader[3], (unsigned long long)n.shader[4], n.state[0],
                        n.state[1], n.state[2], n.eye[0], n.eye[1], n.eye[2], n.own_depth, n.inputs.empty() ? " -" : n.inputs.c_str());
                if (n.game_eye_inputs != 0) {
                    ++game_eye_steps;
                    if (game_eye_first.empty()) {
                        char first[200]{};
                        snprintf(first, sizeof(first), "frame %u, %u colour pictures, depth func %u, vertex shader %016llx:", n.frame, n.colours, n.depth_func,
                                 (unsigned long long)n.shader[0]);
                        game_eye_first = first + n.inputs;
                    }
                }
                with_inputs += n.inputs.empty() ? 0 : 1;
            }
            {
                bool later = false;
                for (const auto& [twin, written] : n.versions) {
                    if (written < most[{ n.context, n.list, twin }]) {
                        later = true;
                        ++later_twins[twin];
                    }
                }
                if (later) {
                    ++later_steps;
                    if (later_first.empty()) {
                        char first[200]{};
                        snprintf(first, sizeof(first), "frame %u, list %u of context %llx, %u colour pictures, depth func %u, vertex shader %016llx:", n.frame, n.list,
                                 (unsigned long long)n.context, n.colours, n.depth_func, (unsigned long long)n.shader[0]);
                        later_first = first + n.inputs;
                    }
                }
            }
            char key[420]{};
            int at = snprintf(key, sizeof(key), "%s (%s, %s, %u colour pictures; depth %s, func %u%s)", paths[n.path & 3],
                              n.mode == SOLID ? "solid world" : n.mode == SKIP ? "shared" : n.mode == REPEAT ? "ordinary" : "?",
                              n.immediate ? "drawn directly" : "in a list", n.colours, !n.depth_on ? "off" : n.depth_write ? "written" : "tested only", n.depth_func,
                              n.stencil_on ? ", stencil" : "");
            if (n.path < 3 && at > 0 && (size_t)at < sizeof(key)) {
                at += snprintf(key + at, sizeof(key) - (size_t)at, "; vertex shader %s%s", states[n.state[0] & 3], n.shader[1] != 0 ? ", tessellated" : "");
                if (n.shader[2] != 0 && (size_t)at < sizeof(key)) {
                    at += snprintf(key + at, sizeof(key) - (size_t)at, ", domain shader %s", states[n.state[1] & 3]);
                }
                if (n.shader[3] != 0 && (size_t)at < sizeof(key)) {
                    at += snprintf(key + at, sizeof(key) - (size_t)at, ", geometry shader %s", states[n.state[2] & 3]);
                }
                if (n.path < 2 && (size_t)at < sizeof(key)) {
                    at += snprintf(key + at, sizeof(key) - (size_t)at, "; eye's shift given to: vertex %s, domain %s, geometry %s; %s", eyes[n.eye[0] % 3],
                                   eyes[n.eye[1] % 3], eyes[n.eye[2] % 3], n.own_depth ? "into the other eye's depth" : "INTO THE GAME'S OWN DEPTH");
                }
            }
            auto& g = groups[key];
            ++g.count;
            if (g.vertex.size() < 4 && std::find(g.vertex.begin(), g.vertex.end(), n.shader[0]) == g.vertex.end()) {
                g.vertex.push_back(n.shader[0]);
            }
        }
        if (f != nullptr) {
            fclose(f);
        }
        spdlog::info("[SceneTwin] steps with the scene's depth selected, over about two frames: {} in {} kinds (vr_capture\\depth_steps_{}.txt)", notes.size(),
                     groups.size(), s_number);
        spdlog::info("[SceneTwin] of those steps, {} are drawn for the other eye with an input that has a twin; in {} of them the other eye reads the GAME'S eye's version of "
                     "such an input (a table the culling fills, say: then the two eyes draw different sets of things){}{}",
                     with_inputs, game_eye_steps, game_eye_first.empty() ? "" : "; the first: ", game_eye_first);
        {
            std::string twins{};
            for (const auto& [twin, count] : later_twins) {
                twins += (twins.empty() ? "" : ", ") + std::to_string(twin) + " (" + std::to_string(count) + " steps)";
            }
            spdlog::info("[SceneTwin] and {} of them read something that a later step of the same list writes again (a step that is not repeated): the other eye's "
                         "list is played after the game's whole list, so it draws those steps from the later contents, the game's eye drew them from the earlier{}{}{}{}",
                         later_steps, twins.empty() ? "" : "; the twins: ", twins, later_first.empty() ? "" : "; the first: ", later_first);
        }
        int shown = 0;
        for (const auto& [key, g] : groups) {
            if (++shown > 60) {
                break;
            }
            std::string examples{};
            for (const auto v : g.vertex) {
                char one[24]{};
                snprintf(one, sizeof(one), " %016llx", (unsigned long long)v);
                examples += one;
            }
            spdlog::info("[SceneTwin]   {} x {}; vertex shaders e.g.{}", g.count, key, examples);
        }
    }

    void write_rows(const std::wstring& path, const D3D11_MAPPED_SUBRESOURCE& mapped, size_t row, UINT height) {
        if (FILE* f = _wfopen(path.c_str(), L"wb")) {
            for (UINT y = 0; y < height; ++y) {
                fwrite((const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y, 1, row, f);
            }
            fclose(f);
        }
    }

    // `save_as`: if not empty and the pictures differ, both are written as <save_as>_a.bin (the
    // original) and <save_as>_b.bin (the twin), raw rows.
    Compared compare_pictures(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* a, ID3D11Texture2D* b, const std::wstring& save_as) {
        Compared out{};
        D3D11_TEXTURE2D_DESC d{};
        a->GetDesc(&d);
        const unsigned bpp = bytes_per_pixel(d.Format);
        if (bpp == 0 || d.SampleDesc.Count != 1) {
            return out;
        }
        D3D11_TEXTURE2D_DESC sd = d;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> sa{}, sb{};
        if (FAILED(device->CreateTexture2D(&sd, nullptr, &sa)) || FAILED(device->CreateTexture2D(&sd, nullptr, &sb))) {
            return out;
        }
        context->CopySubresourceRegion(sa.Get(), 0, 0, 0, 0, a, 0, nullptr);
        context->CopySubresourceRegion(sb.Get(), 0, 0, 0, 0, b, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE ma{}, mb{};
        if (FAILED(context->Map(sa.Get(), 0, D3D11_MAP_READ, 0, &ma))) {
            return out;
        }
        if (FAILED(context->Map(sb.Get(), 0, D3D11_MAP_READ, 0, &mb))) {
            context->Unmap(sa.Get(), 0);
            return out;
        }
        const bool eight_bit = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                               d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_R8_UNORM;
        const bool half = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || d.Format == DXGI_FORMAT_R16_FLOAT || d.Format == DXGI_FORMAT_R16G16_FLOAT;
        const size_t row = (size_t)d.Width * bpp;
        uint64_t pixels_off = 0;      // pixels that differ by more than a rounding step
        double sum_diff = 0.0, sum_size = 0.0;
        for (UINT y = 0; y < d.Height; ++y) {
            const auto* pa = (const uint8_t*)ma.pData + (size_t)ma.RowPitch * y;
            const auto* pb = (const uint8_t*)mb.pData + (size_t)mb.RowPitch * y;
            if (memcmp(pa, pb, row) == 0) {
                continue;
            }
            for (UINT x = 0; x < d.Width; ++x) {
                const auto* qa = pa + (size_t)x * bpp;
                const auto* qb = pb + (size_t)x * bpp;
                if (memcmp(qa, qb, bpp) == 0) {
                    continue;
                }
                bool off = false;
                for (unsigned k = 0; k < bpp; ++k) {
                    if (qa[k] != qb[k]) {
                        ++out.differing;
                        const int diff = std::abs((int)qa[k] - (int)qb[k]);
                        out.largest = std::max(out.largest, diff);
                        if (eight_bit) {
                            sum_diff += diff;
                            off = off || diff > 2;
                        }
                    }
                }
                if (half) {
                    for (unsigned k = 0; k + 1 < bpp; k += 2) {
                        const float va = half_to_float((uint16_t)(qa[k] | (qa[k + 1] << 8)));
                        const float vb = half_to_float((uint16_t)(qb[k] | (qb[k + 1] << 8)));
                        const float diff = std::fabs(va - vb);
                        sum_diff += diff;
                        sum_size += std::fabs(va);
                        off = off || diff > 0.01f * std::max(std::max(std::fabs(va), std::fabs(vb)), 0.001f);
                    }
                }
                pixels_off += off ? 1 : 0;
            }
        }
        out.bytes = (uint64_t)row * d.Height;
        out.done = true;
        const double pixels = (double)d.Width * d.Height;
        char text[200]{};
        if (eight_bit && out.differing != 0) {
            snprintf(text, sizeof(text), "8-bit values: %.3f%% of pixels differ by more than 2 of 255; average difference %.4f", 100.0 * pixels_off / pixels,
                     sum_diff / (double)out.bytes);
        } else if (half && out.differing != 0) {
            snprintf(text, sizeof(text), "values: %.3f%% of pixels differ by more than 1%%; sum of differences is %.5f%% of the sum of the values",
                     100.0 * pixels_off / pixels, sum_size > 0.0 ? 100.0 * sum_diff / sum_size : 0.0);
        }
        out.detail = text;
        if (out.differing != 0 && !save_as.empty()) {
            write_rows(save_as + L"_a.bin", ma, row, d.Height);
            write_rows(save_as + L"_b.bin", mb, row, d.Height);
        }
        context->Unmap(sa.Get(), 0);
        context->Unmap(sb.Get(), 0);
        return out;
    }

    // (`save_as`: where to keep both, when they differ - the tables the lighting works from, such
    // as its lists of screen tiles, are buffers.)
    // Volumes (the grids the fog and the light under water are worked out in): told apart byte by byte, and
    // written whole, slice after slice, whether they differ or not.
    Compared compare_volumes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture3D* a, ID3D11Texture3D* b, const std::wstring& save_as) {
        Compared out{};
        D3D11_TEXTURE3D_DESC d{};
        a->GetDesc(&d);
        const unsigned bpp = bytes_per_pixel(d.Format);
        if (bpp == 0) {
            return out;
        }
        D3D11_TEXTURE3D_DESC sd = d;
        sd.MipLevels = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        const size_t row = (size_t)d.Width * bpp;
        std::vector<uint8_t> bytes[2]{};
        ID3D11Texture3D* const from[2]{ a, b };
        for (int i = 0; i < 2; ++i) {
            ComPtr<ID3D11Texture3D> s{};
            if (FAILED(device->CreateTexture3D(&sd, nullptr, &s))) {
                return out;
            }
            context->CopySubresourceRegion(s.Get(), 0, 0, 0, 0, from[i], 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                return out;
            }
            bytes[i].resize(row * d.Height * d.Depth);
            for (UINT z = 0; z < d.Depth; ++z) {
                for (UINT y = 0; y < d.Height; ++y) {
                    memcpy(bytes[i].data() + row * ((size_t)z * d.Height + y), (const uint8_t*)m.pData + (size_t)m.DepthPitch * z + (size_t)m.RowPitch * y, row);
                }
            }
            context->Unmap(s.Get(), 0);
            FILE* f = nullptr;
            if (!save_as.empty() && _wfopen_s(&f, (save_as + (i == 0 ? L"_a.bin" : L"_b.bin")).c_str(), L"wb") == 0 && f != nullptr) {
                fwrite(bytes[i].data(), 1, bytes[i].size(), f);
                fclose(f);
            }
        }
        for (size_t k = 0; k < bytes[0].size(); ++k) {
            if (bytes[0][k] != bytes[1][k]) {
                ++out.differing;
                out.largest = std::max(out.largest, std::abs((int)bytes[0][k] - (int)bytes[1][k]));
            }
        }
        out.bytes = bytes[0].size();
        out.done = true;
        return out;
    }

    Compared compare_buffers(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Buffer* a, ID3D11Buffer* b, const std::wstring& save_as = {}) {
        Compared out{};
        D3D11_BUFFER_DESC d{};
        a->GetDesc(&d);
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = d.ByteWidth;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = d.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        sd.StructureByteStride = (sd.MiscFlags != 0) ? d.StructureByteStride : 0;
        ComPtr<ID3D11Buffer> sa{}, sb{};
        if (FAILED(device->CreateBuffer(&sd, nullptr, &sa)) || FAILED(device->CreateBuffer(&sd, nullptr, &sb))) {
            return out;
        }
        context->CopyResource(sa.Get(), a);
        context->CopyResource(sb.Get(), b);
        D3D11_MAPPED_SUBRESOURCE ma{}, mb{};
        if (FAILED(context->Map(sa.Get(), 0, D3D11_MAP_READ, 0, &ma))) {
            return out;
        }
        if (FAILED(context->Map(sb.Get(), 0, D3D11_MAP_READ, 0, &mb))) {
            context->Unmap(sa.Get(), 0);
            return out;
        }
        const auto* pa = (const uint8_t*)ma.pData;
        const auto* pb = (const uint8_t*)mb.pData;
        if (memcmp(pa, pb, d.ByteWidth) != 0) {
            for (UINT x = 0; x < d.ByteWidth; ++x) {
                if (pa[x] != pb[x]) {
                    ++out.differing;
                    out.largest = std::max(out.largest, std::abs((int)pa[x] - (int)pb[x]));
                }
            }
            if (!save_as.empty()) {
                const uint8_t* both[2]{ pa, pb };
                for (int i = 0; i < 2; ++i) {
                    FILE* f = nullptr;
                    if (_wfopen_s(&f, (save_as + (i == 0 ? L"_a.bin" : L"_b.bin")).c_str(), L"wb") == 0 && f != nullptr) {
                        fwrite(both[i], 1, d.ByteWidth, f);
                        fclose(f);
                    }
                }
            }
        }
        out.bytes = d.ByteWidth;
        out.done = true;
        context->Unmap(sa.Get(), 0);
        context->Unmap(sb.Get(), 0);
        return out;
    }

    // Writes a picture as it is, raw rows.
    void save_raw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* picture, const std::wstring& path, unsigned bytes_per_pixel_given = 0) {
        D3D11_TEXTURE2D_DESC d{};
        picture->GetDesc(&d);
        const unsigned bpp = bytes_per_pixel_given != 0 ? bytes_per_pixel_given : bytes_per_pixel(d.Format);
        if (bpp == 0 || d.SampleDesc.Count != 1) {
            return;
        }
        D3D11_TEXTURE2D_DESC sd = d;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging{};
        if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
            return;
        }
        context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, picture, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            write_rows(path, mapped, (size_t)d.Width * bpp, d.Height);
            context->Unmap(staging.Get(), 0);
        }
    }

    void compare_all(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer) {
        // A snapshot of the twins that are still alive.
        std::vector<Holder*> holders{};
        {
            std::scoped_lock _{ s_registry_mtx };
            for (auto* h : s_registry) {
                ULONG n = h->refs.load();
                while (n != 0 && !h->refs.compare_exchange_weak(n, n + 1)) {
                }
                if (n != 0) {
                    holders.push_back(h);
                }
            }
        }
        std::sort(holders.begin(), holders.end(), [](const Holder* x, const Holder* y) { return x->number < y->number; });
        const auto dir = capture_dir();
        const int set = ++s_compare_set;
        const bool light = s_compare_light.load(std::memory_order_relaxed); // (nothing is kept in vr_capture)
        int same = 0, differ = 0, waiting = 0, skipped = 0, saved = 0;
        std::string final_text = "the finished picture has no twin (nothing was repeated into it)";
        for (auto* h : holders) {
            const bool is_final = h->orig == backbuffer;
            if (needs_sync(h) && !is_final) {
                // Its original was last written by a step that is not repeated; the twin is copied
                // again before its next use, so a difference now means nothing. Named, with the
                // reason: the other eye is then given the game's eye's values.
                if (++waiting <= 40) {
                    spdlog::info("[SceneTwin] compare: twin {} is waiting to be copied again from the game's eye's (not compared): {}; why: {}", h->number, h->what,
                                 why_out_of_date(h));
                }
                h->Release();
                continue;
            }
            Compared c{};
            D3D11_RESOURCE_DIMENSION dim{};
            h->twin->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                auto* a = static_cast<ID3D11Texture2D*>(h->orig);
                D3D11_TEXTURE2D_DESC d{};
                a->GetDesc(&d);
                // Keep the larger pictures that differ (and always the finished one) for a closer look.
                std::wstring save_as{};
                const bool scene = h->scene.load(std::memory_order_relaxed);
                // (Every picture of the scene's full size: the lit ones come late in the frame, and
                // were past the limit when the skin went wrong in the other eye, 29 Nov.)
                // (And every picture of half that size: the water's reflections are worked out there.)
                const UINT full_w = s_scene_w.load(std::memory_order_relaxed);
                // (And the depth pyramids, 512 x 256 of format 41: what the game's culling before the colour pass reads;
                // 26 Dec, a thing black in both eyes where little of it shows.)
                const bool pyramid = d.Format == DXGI_FORMAT_R32_FLOAT && d.Width >= 256 && d.Width < 900;
                // (And the small ones: the distances sorted into squares, down to 41 x 36. 31 Dec, the steps under water.)
                const bool small_one = d.Width >= 16 && d.Width < 900 && (uint64_t)d.Width * d.Height <= 200000;
                if (!light && (is_final || scene || pyramid || small_one || (d.Width >= 900 && (saved < 24 || d.Width == full_w || d.Width == full_w / 2)))) {
                    wchar_t name[120]{};
                    swprintf(name, 120, L"\\twincmp%d_%04u%hs_%ux%u_fmt%d", set, h->number, is_final ? "_final" : (scene ? "_scene" : ""), d.Width, d.Height,
                             (int)d.Format);
                    save_as = dir + name;
                }
                if (d.SampleDesc.Count > 1) {
                    // Multisampled (the half-size picture the particles are drawn into, and its depth):
                    // the first sample of each pixel, as a plain picture.
                    ComPtr<ID3D11Texture2D> a0{}, b0{};
                    if (motionfix::first_sample(context, a, &a0) && motionfix::first_sample(context, static_cast<ID3D11Texture2D*>(h->twin.Get()), &b0)) {
                        D3D11_TEXTURE2D_DESC d0{};
                        a0->GetDesc(&d0);
                        wchar_t name[120]{};
                        swprintf(name, 120, L"\\twincmp%d_%04u_ms%u_%ux%u_fmt%d", set, h->number, d.SampleDesc.Count, d.Width, d.Height, (int)d0.Format);
                        c = compare_pictures(device, context, a0.Get(), b0.Get(), light ? std::wstring{} : dir + name);
                    }
                } else {
                    c = compare_pictures(device, context, a, static_cast<ID3D11Texture2D*>(h->twin.Get()), save_as);
                }
                if (c.done && c.differing != 0 && !save_as.empty() && !small_one) {
                    ++saved;
                }
            } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
                D3D11_TEXTURE3D_DESC vd{};
                static_cast<ID3D11Texture3D*>(h->orig)->GetDesc(&vd);
                if ((uint64_t)vd.Width * vd.Height * vd.Depth <= 700000) { // (64 x 64 x 128 and smaller: 4 MB each)
                    std::wstring save_as{};
                    if (!light) {
                        wchar_t name[120]{};
                        swprintf(name, 120, L"\\twincmp%d_%04u_volume_%ux%ux%u_fmt%d", set, h->number, vd.Width, vd.Height, vd.Depth, (int)vd.Format);
                        save_as = dir + name;
                    }
                    c = compare_volumes(device, context, static_cast<ID3D11Texture3D*>(h->orig), static_cast<ID3D11Texture3D*>(h->twin.Get()), save_as);
                }
            } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
                D3D11_BUFFER_DESC bd{};
                static_cast<ID3D11Buffer*>(h->orig)->GetDesc(&bd);
                std::wstring save_as{};
                if (!light && bd.ByteWidth <= (8u << 20)) {
                    wchar_t name[120]{};
                    swprintf(name, 120, L"\\twincmp%d_%04u_buffer_%ubytes_stride%u_misc%x", set, h->number, bd.ByteWidth, bd.StructureByteStride, bd.MiscFlags);
                    save_as = dir + name;
                }
                c = compare_buffers(device, context, static_cast<ID3D11Buffer*>(h->orig), static_cast<ID3D11Buffer*>(h->twin.Get()), save_as);
            }
            if (!c.done) {
                if (++skipped <= 60) {
                    spdlog::info("[SceneTwin] compare: twin {} NOT COMPARED: {}", h->number, h->what);
                }
            } else if (c.differing == 0) {
                // The same in both eyes: right for what does not depend on the eye (shadow maps,
                // tables), a fault for anything that does.
                if (++same <= 400) {
                    spdlog::info("[SceneTwin] compare: twin {} is THE SAME in both eyes: {}", h->number, h->what);
                }
            } else {
                ++differ;
                if (differ <= 400) { // (every one: the 121st was the one that mattered, 26 Dec)
                    spdlog::info("[SceneTwin] compare: twin {} DIFFERS in {:.3f}% of its bytes (largest difference of one byte {}){}{}: {}", h->number,
                                 100.0 * (double)c.differing / (double)std::max<uint64_t>(c.bytes, 1), c.largest, c.detail.empty() ? "" : "; ", c.detail,
                                 h->what);
                }
            }
            if (is_final) {
                char text[400]{};
                if (!c.done) {
                    snprintf(text, sizeof(text), "the finished picture could not be compared");
                } else if (c.differing == 0) {
                    snprintf(text, sizeof(text), "the finished picture and its twin are identical");
                } else {
                    snprintf(text, sizeof(text), "the finished picture and its twin differ (%s)", c.detail.c_str());
                }
                final_text = text;
            }
            h->Release();
        }
        char text[700]{};
        snprintf(text, sizeof(text),
                 "%s. Of %zu twins: %d identical, %d differ, %d waiting to be copied again, %d not compared (kind not handled). %s%d%s",
                 final_text.c_str(), holders.size(), same, differ, waiting, skipped,
                 light ? "The light comparison: no pictures kept (set " : "Pictures kept for a closer look: vr_capture\\twincmp", set, light ? ")" : "_*");
        {
            std::scoped_lock _{ s_text_mtx };
            s_compare_text = text;
            s_compare_short = "saved (set " + std::to_string(set) + ")";
        }
        spdlog::info("[SceneTwin] compare: {}", text);
    }
}

// ---- study aid: what the repeated steps use ------------------------------------------------------
// For a few frames, writes down for every repeated step which shaders it runs and which constant
// buffers they are given, with the buffers' contents (taken from what the game wrote into them),
// so that the place of the camera in the game's constant data can be worked out offline.
namespace {
    std::atomic<bool> s_uses_armed{ false };
    std::atomic<bool> s_uses_keep_shadows{ false }; // armed by a comparison: the kept buffer contents are not dropped
    std::atomic<int> s_uses_left{ 0 };             // presents left to record; above 0 while recording
    std::atomic<uint32_t> s_uses_generation{ 0 };
    std::atomic<uint32_t> s_use_seq{ 0 };
    int s_uses_set{ 0 };

    struct UseCb {
        uint8_t stage, slot, source;               // source: 0 contents unknown, 1 written in this command list, 2 written elsewhere
        uintptr_t buffer;
        uint32_t size;
        uint64_t content;
    };
    struct UseStep {
        uint32_t seq{};
        bool compute{};
        uintptr_t context{};
        uint64_t shader[6]{};
        std::string output{};
        std::string io{};   // every output and the larger inputs: a twin's number, or what the original is
        std::vector<UseCb> cbs{};
    };
    std::mutex s_uses_mtx{};
    std::vector<UseStep> s_uses{};
    std::unordered_map<uint64_t, std::vector<uint8_t>> s_contents{};
    std::unordered_map<uintptr_t, std::vector<uint8_t>> s_written_any{};
    // What the game last wrote into a wanted buffer (other than a camera block), by ANY context.
    // A list's own record (Shadow::written) only has what was written while that list was being
    // recorded; the game writes some buffers from one list and uses them in others (found 29 Nov:
    // the indoor areas' planes, 16,384 bytes, "contents not kept" twice a frame, so the planes'
    // change never ran). Used when the list's own record has nothing.
    //
    // WHOSE contents they are matters. Kept contents are filed under the buffer's address, and the
    // game destroys and makes buffers all the time (all of them when a save is loaded): a new
    // buffer often gets a dead one's address. Until the game writes the new one again after it has
    // become "wanted", what is on file under its address is some earlier buffer's bytes, possibly
    // of quite another kind, and a repeated step would be handed those in place of its settings:
    // counts that bound a shader's loops among them (the lighting's tile sorting has two at the
    // very start of its buffer). On 29 Nov 22:52, in the frame after a save was loaded, the
    // graphics card stuck on one piece of work for a minute and the driver was reset (Windows
    // event log: "Display driver nvlddmkm stopped responding", LiveKernelEvent 141); this is the
    // likeliest way the mod can do that, not proven to be what happened. So every wanted buffer
    // carries a number of its own (buffer_serial), the number is filed with the contents, and
    // contents are used only when the numbers agree.
    const GUID k_serial_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x08 } };
    std::atomic<uint32_t> s_serial_next{ 0 };
    std::atomic<uint32_t> s_stale_refused{ 0 };
    uint32_t buffer_serial(ID3D11Resource* resource) {
        uint32_t serial = 0;
        UINT size = sizeof(serial);
        return SUCCEEDED(resource->GetPrivateData(k_serial_guid, &size, &serial)) && size == sizeof(serial) ? serial : 0;
    }
    struct Latest {
        uint32_t serial{ 0 };
        std::vector<uint8_t> bytes{};
    };
    std::mutex s_latest_mtx{};
    std::unordered_map<uintptr_t, Latest> s_latest{};
    std::atomic<uint32_t> s_latest_used{ 0 }, s_last_latest_used{ 0 };
    std::atomic<uint32_t> s_old_list_refused{ 0 }; // a context's own record of a buffer, from an earlier list: not taken
    bool latest_written(ID3D11Buffer* original, std::vector<uint8_t>& out) {
        const uint32_t serial = buffer_serial(original);
        std::scoped_lock _{ s_latest_mtx };
        const auto it = s_latest.find((uintptr_t)original);
        if (it == s_latest.end() || it->second.bytes.empty()) {
            return false;
        }
        if (serial == 0 || it->second.serial != serial) {
            s_stale_refused.fetch_add(1, std::memory_order_relaxed); // an earlier buffer's, at the same address
            return false;
        }
        out = it->second.bytes;
        s_latest_used.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    std::map<uint32_t, std::string> s_camera_lines{};
    std::string s_uses_text{ "not written yet" };

    // What each drawing context has written into constant buffers since recording began. Only the
    // thread using the context touches its entry.
    struct Shadow {
        uint32_t generation{ 0 };
        std::unordered_map<ID3D11Resource*, std::vector<uint8_t>> written{};
        // For buffers other than camera blocks: the number (buffer_serial) of the buffer the kept
        // contents were written into. See s_latest: the address alone does not say whose they are.
        std::unordered_map<ID3D11Resource*, uint32_t> written_serial{};
        // Which list of this context wrote it (1 Dec): a record from an EARLIER list of the same context
        // is not this list's writing. The contexts are used again for other lists and other frames, and
        // the game hands the same buffer to different threads for different contents.
        std::unordered_map<ID3D11Resource*, uint32_t> written_list{};
        uint32_t list_number{ 1 };
        struct Open {
            ID3D11Resource* resource;
            const void* data;
            uint32_t size;
        };
        std::vector<Open> open{};
        // The last few small constant buffers written in this list that nobody wanted: a compute step
        // may turn out to need one of them put right (see note_centred). Only while the view is not
        // centred.
        struct Unasked {
            ID3D11Resource* resource{ nullptr };
            uint32_t list{ 0 };
            std::vector<uint8_t> bytes{};
        };
        Unasked unasked[32]{};
        uint32_t unasked_next{ 0 };
        uint32_t pass_writes{ 0 };   // camera-block-sized buffers written so far
        // Our changed copies of the game's camera blocks, one per block the context has used.
        std::unordered_map<ID3D11Buffer*, ComPtr<ID3D11Buffer>> pass_twins{};
        // Speed-ups, level 5: copies of their own for the steps drawn one by one, with what was
        // last written into each and in which list of this context (patched_pass). A copy written
        // in an earlier list has to be written again: the lists are not played in the order in
        // which they were recorded.
        struct PassKept {
            ComPtr<ID3D11Buffer> twin{};
            uint32_t list{ 0 };
            uint8_t bytes[2048]{};
        };
        std::unordered_map<ID3D11Buffer*, PassKept> pass_kept{};
        // Camera-block-sized buffers written since the command list being recorded began.
        std::vector<ID3D11Resource*> written_now{};
    };
    Shadow s_shadows[32]{};

    Shadow& shadow_of(Track& t) {
        auto& s = s_shadows[&t - s_tracks];
        const auto g = s_uses_generation.load(std::memory_order_relaxed);
        if (s.generation != g) {
            s.written.clear();
            s.written_list.clear();
            s.open.clear();
            s.pass_twins.clear();
            s.pass_kept.clear();
            s.written_now.clear();
            s.generation = g;
        }
        return s;
    }

    // ---- the other eye's camera for the repeated steps -------------------------------------------
    // The game's camera block ("PassParams", constant buffer slot 2, kept in 2,048-byte buffers).
    // Offsets, conventions and the formulas below were read from the shader listings and checked
    // against captured contents (tools/analysis/shaders).
    const uint32_t k_pass_size = 2048;

    // The cameras of the last few frames, as the mod set them: the eye's position, and the way to
    // the other eye in view space (x right, y up, z back), in the game's units.
    struct EyeNote {
        float position[3]{};
        float to_other[3]{};
        float to_game[3]{};     // the way to the game's own camera, without the head's place (see marker_pass)
        bool have_game{ false };
        bool set{ false };
        uint32_t order{ 0 };    // later notes have larger numbers
    };
    std::mutex s_eye_mtx{};
    EyeNote s_eye_notes[16]{};

    // The note that fits best. (The two eyes are only some 6 cm apart, and the camera moves: taking
    // the first note that is near enough could take the other eye's note of a few frames ago, and
    // then the frame was built for the wrong side.)
    bool find_eye(const float* position, float* to_other, float* to_game = nullptr) {
        std::scoped_lock _{ s_eye_mtx };
        const EyeNote* best = nullptr;
        float best_d = 0.0f, second_d = 1.0e9f;
        for (const auto& n : s_eye_notes) {
            if (!n.set) {
                continue;
            }
            const float dx = n.position[0] - position[0], dy = n.position[1] - position[1], dz = n.position[2] - position[2];
            if (std::fabs(dx) >= 0.02f || std::fabs(dy) >= 0.02f || std::fabs(dz) >= 0.02f) {
                continue;
            }
            const float d = dx * dx + dy * dy + dz * dz;
            if (best == nullptr || d < best_d - 1.0e-7f || (d <= best_d + 1.0e-7f && n.order > best->order)) {
                if (best != nullptr) {
                    second_d = std::min(second_d, best_d);
                }
                best = &n;
                best_d = d;
            } else {
                second_d = std::min(second_d, d);
            }
        }
        if (best == nullptr) {
            return false;
        }
        if (second_d < best_d + 1.0e-5f) {
            ++s_wrong_eye; // two notes fit about equally well: the choice may be wrong
        }
        memcpy(to_other, best->to_other, sizeof(best->to_other));
        if (to_game != nullptr) {
            if (!best->have_game) {
                return false;
            }
            memcpy(to_game, best->to_game, sizeof(best->to_game));
        }
        return true;
    }

    // Constant buffers, other than camera blocks, whose contents are wanted because a repeated
    // step's shader has eye-dependent values in them. Marked on the buffer; a counter per hash of
    // the address keeps the test cheap for the thousands of buffers that are not.
    const GUID k_want_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x06 } };
    std::atomic<uint16_t> s_want_filter[4096]{};
    size_t want_slot(const void* p) { return (size_t)(((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull >> 52); }
    bool wanted_buffer(ID3D11Resource* resource) {
        if (s_want_filter[want_slot(resource)].load(std::memory_order_relaxed) == 0) {
            return false;
        }
        uint8_t mark = 0;
        UINT size = sizeof(mark);
        return SUCCEEDED(resource->GetPrivateData(k_want_guid, &size, &mark)) && mark != 0;
    }
    // Are the contents this list has on file under the buffer's address this buffer's own, AND
    // written in the list being recorded now? (Until 1 Dec the second was not asked. Found with the
    // freeze on the way into the game's Options: there the indoor areas' numbers come in a buffer
    // filled by another thread; this context had filled the same buffer with something else in an
    // earlier frame, that old record was taken for the buffer's contents, and the other eye's
    // culling step read a count of 851,974 volumes out of it. What another list wrote last is
    // asked for instead (latest_written), which also holds this context's own earlier writing if
    // nobody wrote after it.)
    bool written_is_own(Shadow& shadow, ID3D11Resource* resource) {
        const uint32_t serial = buffer_serial(resource);
        const auto it = shadow.written_serial.find(resource);
        if (serial != 0 && it != shadow.written_serial.end() && it->second == serial) {
            const auto in_list = shadow.written_list.find(resource);
            if (in_list != shadow.written_list.end() && in_list->second == shadow.list_number) {
                return true;
            }
            s_old_list_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        s_stale_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    void want_buffer(ID3D11Resource* resource) {
        if (!wanted_buffer(resource)) {
            const uint8_t mark = 1;
            const uint32_t serial = s_serial_next.fetch_add(1, std::memory_order_relaxed) + 1;
            resource->SetPrivateData(k_serial_guid, sizeof(serial), &serial);
            resource->SetPrivateData(k_want_guid, sizeof(mark), &mark);
            auto& counter = s_want_filter[want_slot(resource)];
            if (counter.load(std::memory_order_relaxed) < 60000) {
                ++counter;
            }
        }
    }

    // The way to the other eye for the frame a camera block belongs to, in view space, in the
    // world, with the block's projection. False if the block is not the main view of a recent frame.
    // The way to the other eye as last worked out from a camera block, in any list. A list that
    // has no camera block of its own before a step that needs the way (the lists of compute steps
    // that sort lights and fog into the view's cells, for one) borrows it. Only while the game
    // draws the same eye every frame: with the eyes changing places the way turns round every
    // frame, and a list cannot tell which frame it belongs to without a camera block.
    // (Found 29 Nov: 31 steps a frame had their eye-dependent values left as the game's eye's for
    // want of it, among them the step that marks indoor volumes in the fog's cells; the lighting
    // near a doorway differed between the eyes in soft patches.)
    std::mutex s_last_move_mtx{};
    struct LastMove {
        float view[3]{}, world[3]{}, proj[16]{};
        uint32_t present{ 0 };
        bool have{ false };
    } s_last_move{};
    bool borrow_move(Track& t) {
        if (!s_fixed_eye.load(std::memory_order_relaxed)) {
            return false;
        }
        std::scoped_lock _{ s_last_move_mtx };
        if (!s_last_move.have || (uint32_t)(s_presents - s_last_move.present) > 2) {
            return false;
        }
        memcpy(t.move_view, s_last_move.view, sizeof(t.move_view));
        memcpy(t.move_world, s_last_move.world, sizeof(t.move_world));
        memcpy(t.move_proj, s_last_move.proj, sizeof(t.move_proj));
        t.have_move = true;
        s_move_borrowed.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool block_move(const uint8_t* block, Track& t) {
        float f[116];
        memcpy(f, block, sizeof(f));
        float view[3]{};
        if (!find_eye(&f[4], view) || (view[0] == 0.0f && view[1] == 0.0f && view[2] == 0.0f)) {
            return false;
        }
        const float* view_to_world = &f[20];
        for (int r = 0; r < 3; ++r) {
            t.move_view[r] = view[r];
            t.move_world[r] = view[0] * view_to_world[r * 4 + 0] + view[1] * view_to_world[r * 4 + 1] + view[2] * view_to_world[r * 4 + 2];
        }
        memcpy(t.move_proj, &f[100], sizeof(t.move_proj));
        t.have_move = true;
        {
            std::scoped_lock _{ s_last_move_mtx };
            memcpy(s_last_move.view, t.move_view, sizeof(t.move_view));
            memcpy(s_last_move.world, t.move_world, sizeof(t.move_world));
            memcpy(s_last_move.proj, t.move_proj, sizeof(t.move_proj));
            s_last_move.present = s_presents;
            s_last_move.have = true;
        }
        return true;
    }

    // How far things move between the eyes for the frame a camera block belongs to: destination
    // column = source column + shift x depth value. False if the block is not the main view of a
    // recent frame.
    bool block_shift(const uint8_t* block, float& shift) {
        float f[112];
        memcpy(f, block, sizeof(f));
        float to_other[3]{};
        const float sx = f[100], near_plane = f[111];
        const float width = (float)s_scene_w.load(std::memory_order_relaxed);
        if (!find_eye(&f[4], to_other) || !(near_plane > 0.0f) || width <= 0.0f) {
            return false;
        }
        // The other eye, `to_other` to the right, sees everything further left, more so the nearer it is.
        shift = -to_other[0] * sx * width / (2.0f * near_plane);
        return shift != 0.0f;
    }

    // The shift for the frame the command list being recorded belongs to, from a main-view camera
    // block the list has written.
    bool list_shift(Track& t, float& shift) {
        if (!t.have_shift) {
            auto& shadow = shadow_of(t);
            for (auto* resource : shadow.written_now) {
                const auto it = shadow.written.find(resource);
                if (it != shadow.written.end() && it->second.size() == k_pass_size && block_shift(it->second.data(), t.shift)) {
                    t.have_shift = true;
                    block_move(it->second.data(), t);
                    break;
                }
            }
        }
        shift = t.shift;
        return t.have_shift;
    }

    // Changes a camera block to the other eye. False (and nothing changed) if the block is not the
    // main view of a recent frame: a light's view for shadows, a cube-map face, a screen-space
    // pass with no camera, and so on.
    bool patch_pass(const uint8_t* in, uint8_t* out) {
        float f[k_pass_size / 4];
        memcpy(f, in, k_pass_size);
        float shift[3]{};
        if (!find_eye(&f[4], shift) || (shift[0] == 0.0f && shift[1] == 0.0f && shift[2] == 0.0f)) {
            return false;
        }
        float* view_to_world = &f[20];        // rows of four; the fourth column is the eye's position
        float* world_to_view = &f[68];
        const float* proj = &f[100];
        float* view_proj = &f[116];           // = projMatrix x worldToView
        const float* clip_to_view = &f[272];
        float* clip_to_world = &f[288];       // = viewToWorld x ClipXYZToViewPos
        float world_shift[3]{};
        for (int r = 0; r < 3; ++r) {
            world_shift[r] = shift[0] * view_to_world[r * 4 + 0] + shift[1] * view_to_world[r * 4 + 1] + shift[2] * view_to_world[r * 4 + 2];
        }
        // 30 Nov: the torch's shadows were wrong in the other eye. The lighting shaders work out a
        // place "relative to the camera" (view position x viewToWorldPrecise) and hand it to tables
        // the game fills for its own eye: `worldToLightPrecise` of every light that casts shadows
        // (PassParams_clusteredLightsEvaluate_ShadowOrCookieProjectionsBuffer, 612 bytes a light).
        // Those places are relative to viewTranslation. Moving viewTranslation to the other eye, as
        // is done here, makes the same point come out one eye-distance away for the tables: the
        // other eye therefore gets tables of its own, put right by that distance (see
        // fill_for_other_eye). (Tried and dropped the same day: leaving viewTranslation and
        // eyePosition where the game's eye has them and telling only the matrices that go from and
        // to the screen where the other eye is. The shadows were right, but the direction a surface
        // is seen from was then the game's eye's in both eyes: highlights and reflections no longer
        // differed between the eyes.)
        {
            static std::atomic<int> s_shown{ 0 };
            if (s_shown.fetch_add(1, std::memory_order_relaxed) < 2) {
                spdlog::info("[SceneTwin] a camera block for the other eye: eye {:.3f} {:.3f} {:.3f}, viewTranslation {:.3f} {:.3f} {:.3f}, viewToWorldPrecise's fourth column {:.4f} {:.4f} "
                             "{:.4f}, viewNoTranslationProj's fourth column {:.4f} {:.4f} {:.4f} {:.4f}, viewProj's {:.2f} {:.2f} {:.2f} {:.2f}; the way to the other eye in the world "
                             "{:.4f} {:.4f} {:.4f}",
                             f[4], f[5], f[6], f[196], f[197], f[198], f[55], f[59], f[63], f[135], f[139], f[143],
                             f[147], f[119], f[123], f[127], f[131], world_shift[0], world_shift[1], world_shift[2]);
            }
        }
        for (int r = 0; r < 3; ++r) {
            f[4 + r] += world_shift[r];                 // eyePosition
            f[196 + r] += world_shift[r];               // viewTranslation
            view_to_world[r * 4 + 3] += world_shift[r];
            world_to_view[r * 4 + 3] -= shift[r];
        }
        for (int r = 0; r < 4; ++r) {
            view_proj[r * 4 + 3] -= proj[r * 4 + 0] * shift[0] + proj[r * 4 + 1] * shift[1] + proj[r * 4 + 2] * shift[2];
        }
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                clip_to_world[r * 4 + c] += world_shift[r] * clip_to_view[3 * 4 + c];
            }
        }
        for (int p = 0; p < 4; ++p) {
            float* plane = &f[228 + p * 4];             // frustumPlanes: normal, distance
            plane[3] -= plane[0] * world_shift[0] + plane[1] * world_shift[1] + plane[2] * world_shift[2];
        }
        // The previous frame's values. For the second pass "the previous frame" is its own previous
        // picture, and that was the other eye of that frame: the game's previous camera moved the
        // opposite way. (The game uses these to find where things were, for effects it steadies
        // over time; left alone, the second pass looks for them one eye-distance off.)
        float* prev_view_to_world = &f[36];
        float* prev_world_to_view = &f[84];
        float* prev_view_proj = &f[148];
        float* prev_clip_to_world = &f[180];
        // (With the game drawing the same eye every frame, the second pass's previous picture was
        // this same eye of ours: the previous camera moves the SAME way as the current one.)
        const float way = s_fixed_eye.load(std::memory_order_relaxed) ? 1.0f : -1.0f;
        float prev_world_shift[3]{};
        for (int r = 0; r < 3; ++r) {
            prev_world_shift[r] = way * (shift[0] * prev_view_to_world[r * 4 + 0] + shift[1] * prev_view_to_world[r * 4 + 1] + shift[2] * prev_view_to_world[r * 4 + 2]);
        }
        for (int r = 0; r < 3; ++r) {
            f[8 + r] += prev_world_shift[r];            // eyePositionPrevFrame
            f[200 + r] += prev_world_shift[r];          // viewTranslationPrevFrame
            prev_view_to_world[r * 4 + 3] += prev_world_shift[r];
            prev_world_to_view[r * 4 + 3] -= way * shift[r];
        }
        for (int r = 0; r < 4; ++r) {
            prev_view_proj[r * 4 + 3] -= way * (proj[r * 4 + 0] * shift[0] + proj[r * 4 + 1] * shift[1] + proj[r * 4 + 2] * shift[2]);
        }
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                prev_clip_to_world[r * 4 + c] += prev_world_shift[r] * prev_clip_to_world[3 * 4 + c];
            }
        }
        memcpy(out, f, k_pass_size);
        return true;
    }

    // The constant buffer to give the repeated step in place of the game's camera block, or
    // nullptr to leave it as it is.
    ID3D11Buffer* patched_pass(ID3D11DeviceContext* context, scenetwin::Step& s, ID3D11Buffer* original) {
        if (s.pass_orig == original) {
            return s.pass_twin; // the same block in another stage of this step
        }
        auto& shadow = shadow_of(*s.track);
        const auto it = shadow.written.find(original);
        if (it == shadow.written.end() || it->second.size() != k_pass_size) {
            return nullptr;
        }
        uint8_t changed[k_pass_size];
        if (!patch_pass(it->second.data(), changed)) {
            return nullptr;
        }
        if (s_spray_once.load(std::memory_order_relaxed)) {
            // The sea's spray again (1 Dec: "the right eye had the spray detached, offset
            // vertically ... if i moved or rotated the camera it would suddenly snap back"). The
            // particles' places are kept as half floats relative to the EYE'S PLACE ROUNDED TO A
            // HALF FLOAT (f32tof16(eyePosition) in the simulation and in all three DrawVS shaders):
            // a grid of 4 m, 2 m and 12.5 cm at this game's coordinates. The simulation runs once,
            // with the game's eye; whenever the other eye's place rounds to the next grid point
            // (the eyes on either side of a grid line) its whole spray stood one grid step away.
            // So the steps that draw the spray keep the GAME'S eye place in their camera block
            // (only that: the matrices that put things on the screen stay the other eye's).
            ComPtr<ID3D11VertexShader> vs{};
            context->VSGetShader(&vs, nullptr, nullptr);
            if (vs != nullptr && shaderlist::family_of(vs.Get()) == 5) {
                // (For the record: do the two eyes' places round to different grid points now?)
                float game[3], other[3], game_grid[3], other_grid[3];
                memcpy(game, it->second.data() + 16, 12);
                memcpy(other, changed + 16, 12);
                bool apart = false;
                for (int i = 0; i < 3; ++i) {
                    game_grid[i] = DirectX::PackedVector::XMConvertHalfToFloat(DirectX::PackedVector::XMConvertFloatToHalf(game[i]));
                    other_grid[i] = DirectX::PackedVector::XMConvertHalfToFloat(DirectX::PackedVector::XMConvertFloatToHalf(other[i]));
                    apart = apart || game_grid[i] != other_grid[i];
                }
                if (apart) {
                    s_spray_apart.fetch_add(1, std::memory_order_relaxed);
                }
                static std::atomic<int> s_was_apart{ -1 };
                static std::atomic<uint32_t> s_apart_lines{ 0 };
                if (s_was_apart.exchange(apart ? 1 : 0) != (apart ? 1 : 0) && s_apart_lines.fetch_add(1, std::memory_order_relaxed) < 60) {
                    spdlog::info("[SceneTwin] the sea's spray, frame {}: the two eyes' places round to {} (game's eye {:.3f} {:.3f} {:.3f} -> {:.3f} {:.3f} {:.3f}; other eye "
                                 "{:.3f} {:.3f} {:.3f} -> {:.3f} {:.3f} {:.3f}){}",
                                 s_presents, apart ? "DIFFERENT grid points" : "the same grid point", game[0], game[1], game[2], game_grid[0], game_grid[1], game_grid[2], other[0],
                                 other[1], other[2], other_grid[0], other_grid[1], other_grid[2],
                                 apart ? ": drawn with its own place the other eye's spray would stand that far away; it is drawn with the game's" : "");
                }
                memcpy(changed + 16, it->second.data() + 16, 12);
                s_spray_draws.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (!s.track->have_shift) {
            s.track->have_shift = block_shift(it->second.data(), s.track->shift);
        }
        if (!s.track->have_move) {
            block_move(it->second.data(), *s.track);
        }
        if (s.kept) {
            // Speed-ups, level 5: the step before this one was mostly given the very same block.
            // It is written again only when it differs from what this list last wrote.
            auto& on_file = shadow.pass_kept[original];
            static_assert(sizeof(on_file.bytes) == k_pass_size, "the camera block's size");
            if (on_file.twin != nullptr && on_file.list == shadow.list_number && memcmp(on_file.bytes, changed, k_pass_size) == 0) {
                s_kept_uploads_same.fetch_add(1, std::memory_order_relaxed);
                s.pass_orig = original;
                s.pass_twin = on_file.twin.Get();
                return s.pass_twin;
            }
            if (on_file.twin == nullptr) {
                ComPtr<ID3D11Device> device{};
                original->GetDevice(&device);
                D3D11_BUFFER_DESC d{};
                d.ByteWidth = k_pass_size;
                d.Usage = D3D11_USAGE_DYNAMIC;
                d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (FAILED(counted_copy(device->CreateBuffer(&d, nullptr, &on_file.twin), d.ByteWidth))) {
                    return nullptr;
                }
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            on_file.list = 0;
            if (FAILED(context->Map(on_file.twin.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                return nullptr;
            }
            memcpy(mapped.pData, changed, k_pass_size);
            context->Unmap(on_file.twin.Get(), 0);
            memcpy(on_file.bytes, changed, k_pass_size);
            on_file.list = shadow.list_number;
            ++s_patched;
            s_kept_uploads.fetch_add(1, std::memory_order_relaxed);
            s.pass_orig = original;
            s.pass_twin = on_file.twin.Get();
            return s.pass_twin;
        }
        auto& twin = shadow.pass_twins[original];
        if (twin != nullptr) {
            // (26 Dec) The copy on file may have been made for another buffer that had this
            // address before (patched_other keeps its copies in the same place, and they are of
            // the buffer's own size): a smaller one would be written past its end below.
            D3D11_BUFFER_DESC have{};
            twin->GetDesc(&have);
            if (have.ByteWidth != k_pass_size) {
                twin.Reset();
            }
        }
        if (twin == nullptr) {
            ComPtr<ID3D11Device> device{};
            original->GetDevice(&device);
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = k_pass_size;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(counted_copy(device->CreateBuffer(&d, nullptr, &twin), d.ByteWidth))) {
                return nullptr;
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(twin.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return nullptr;
        }
        memcpy(mapped.pData, changed, k_pass_size);
        context->Unmap(twin.Get(), 0);
        ++s_patched;
        s.pass_orig = original;
        s.pass_twin = twin.Get();
        return s.pass_twin;
    }

    // ---- the HUD's own distance (scenetwin::set_ui_depth) ----
    // The step that lays the HUD over the finished picture: pixel shader d0241dda0b546c72
    // ("UICompositingParameters": texture0 = the HUD's picture in slot 85, premultiplied; texture1 =
    // the scene in slot 86; out = scene * (1 - hud.a) + hud). For the added eye the HUD's picture is
    // copied `shift` pixels sideways into a picture of ours first, and that one is given to the step.
    constexpr uint64_t k_ui_composite_ps = 0xd0241dda0b546c72ull;
    constexpr UINT k_ui_slot = 85;
    std::atomic<bool> s_ui_depth{ false };
    std::atomic<int> s_ui_shift{ 0 };
    std::atomic<uint32_t> s_ui_shifted{ 0 }, s_last_ui_shifted{ 0 }, s_ui_failed{ 0 };
    std::mutex s_ui_mtx{};
    ComPtr<ID3D11Texture2D> s_ui_temp{};
    ComPtr<ID3D11RenderTargetView> s_ui_temp_rtv{};
    ComPtr<ID3D11ShaderResourceView> s_ui_temp_srv{};
    thread_local ID3D11ShaderResourceView* t_ui_prev = nullptr; // what slot 85 held before ours (kept alive until put back)
    // The HUD as a panel of its own (scenetwin::set_ui_wall): the copy handed to the headset, and
    // an empty picture given to both eyes' laying-over steps in the HUD's place.
    std::atomic<bool> s_ui_wall{ false };
    ComPtr<ID3D11Texture2D> s_ui_keep{};
    std::atomic<uint32_t> s_ui_keep_present{ 0 };
    ComPtr<ID3D11Texture2D> s_ui_empty{};
    ComPtr<ID3D11ShaderResourceView> s_ui_empty_srv{};
    std::atomic<uint32_t> s_ui_kept{ 0 }, s_last_ui_kept{ 0 }, s_ui_hidden{ 0 }, s_last_ui_hidden{ 0 };
    // Markers and the flat HUD (found 29 Nov from a recording): the game draws both into the HUD's
    // picture, the flat parts (compass, texts, prompts) with the HUD's rectangle as viewport, the
    // object markers with the whole picture as viewport (they are placed by the scene's camera and
    // belong where they are in each eye's picture). So with the panel on, the flat steps of the
    // game's own drawing are sent to a picture of ours (the panel's) for that one call and are not
    // repeated for the added eye; the markers stay in the HUD's picture, which is laid over both
    // eyes' pictures as before.
    ComPtr<ID3D11Texture2D> s_ui_panel{};
    ComPtr<ID3D11RenderTargetView> s_ui_panel_rtv{};
    // The game's mouse pointer on the panel (25 Dec, scenetwin::ui_pointer_target): a copy of the
    // picture that goes to the headset, made at the present for the overlay to draw the pointer
    // onto, and handed over in s_ui_keep's place at that present.
    ComPtr<ID3D11Texture2D> s_ui_shown{};
    ComPtr<ID3D11RenderTargetView> s_ui_shown_rtv{};
    std::atomic<uint32_t> s_ui_shown_present{ 0xFFFFFFFFu };
    std::atomic<bool> s_ui_panel_save{ false }; // a save wants the panel's picture too (scenetwin::after_overlay)
    // The test rig's probe of the panel (scenetwin::probe_ui_panel, further down).
    std::atomic<int> s_ui_probe{ 0 };        // 1: keep this present's picture as the reference; 2: compare with it
    std::atomic<int> s_ui_probe_number{ 0 };
    std::atomic<bool> s_ui_probe_save{ false }; // the panel's picture as it is shown, to a file of the probe's number
    std::atomic<ID3D11Resource*> s_ui_game_raw{ nullptr }; // the game's HUD picture, known from its laying-over step
    std::atomic<uint32_t> s_ui_game_w{ 0 }, s_ui_game_h{ 0 };
    std::atomic<int> s_ui_panel_pending{ 0 };              // flat steps drawn onto the panel's picture since it was last handed over
    std::atomic<uint32_t> s_ui_marker_steps{ 0 }, s_last_ui_marker_steps{ 0 };
    std::atomic<uint32_t> s_ui_painted{ 0 }, s_last_ui_painted{ 0 }, s_ui_unpainted{ 0 }; // the markers' picture made for the eyes (paint_markers)
    thread_local bool t_game_ui_redirected = false;        // the game's own context draws into the panel's picture for this call
    std::atomic<ID3D11Resource*> s_ui_depth_raw{ nullptr }; // the HUD's own depth picture (see split_ui_for_game)
    // The address alone is NOT the HUD's depth picture: the game frees and makes pictures all the
    // time (all of them at a load), and another one can be given the same address. That happened
    // (29-30 Nov, six freezes of the whole PC): a depth picture of the SCENE got the old HUD depth's
    // address, every repeated step using it was taken for a step of the HUD, and those whose
    // viewport was not the HUD picture's whole size were taken for the HUD's flat parts and the
    // GAME'S OWN drawing of them was sent into the panel's picture. The game's eye lost those
    // steps' results, what was computed from them ran away on the graphics card (a few frames a
    // second, then the driver reset; the tripwire of 30 Nov 00:44 named one of the GAME's lists).
    // So the picture itself carries a mark, which dies with it, and a step counts as the HUD's
    // only if its depth picture has the address AND the mark.
    const GUID k_ui_depth_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x09 } };
    std::atomic<uint32_t> s_ui_depth_stale{ 0 };            // times the address was met on a picture without the mark
    bool ui_depth_marked(ID3D11Resource* resource) {
        uint8_t mark = 0;
        UINT size = sizeof(mark);
        return SUCCEEDED(resource->GetPrivateData(k_ui_depth_guid, &size, &mark)) && mark == 1;
    }
    std::atomic<uint32_t> s_ui_depth_learnt{ 0 };
    thread_local const ID3D11Resource* t_ui_before_target = nullptr; // the last repeated drawing step on this thread: its first picture...
    thread_local ID3D11Resource* t_ui_before_depth = nullptr;        // ...and its depth picture (a reference is held)

    // With s_ui_mtx held. False if the pictures could not be made.
    bool ui_wall_pictures(ID3D11Texture2D* picture, const D3D11_TEXTURE2D_DESC& d, DXGI_FORMAT view_format) {
        D3D11_TEXTURE2D_DESC have{};
        if (s_ui_keep != nullptr) {
            s_ui_keep->GetDesc(&have);
        }
        if (s_ui_keep != nullptr && s_ui_empty_srv != nullptr && s_ui_panel_rtv != nullptr && s_ui_shown_rtv != nullptr && have.Width == d.Width &&
            have.Height == d.Height && have.Format == d.Format) {
            return true;
        }
        if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && d.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS) {
            return false; // not the 4-bytes-a-pixel picture this was written for
        }
        s_ui_keep.Reset();
        s_ui_empty.Reset();
        s_ui_empty_srv.Reset();
        s_ui_panel_rtv.Reset();
        s_ui_panel.Reset();
        s_ui_shown_rtv.Reset();
        s_ui_shown.Reset();
        ComPtr<ID3D11Device> device{};
        picture->GetDevice(&device);
        D3D11_TEXTURE2D_DESC td = d;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        const std::vector<uint8_t> zeros((size_t)d.Width * d.Height * 4, 0); // these pictures are 4 bytes a pixel
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = zeros.data();
        init.SysMemPitch = d.Width * 4;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = view_format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = view_format;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateTexture2D(&td, &init, &s_ui_keep)) || FAILED(device->CreateTexture2D(&td, &init, &s_ui_empty)) ||
            FAILED(device->CreateShaderResourceView(s_ui_empty.Get(), &sd, &s_ui_empty_srv)) || FAILED(device->CreateTexture2D(&td, &init, &s_ui_panel)) ||
            FAILED(device->CreateRenderTargetView(s_ui_panel.Get(), &rd, &s_ui_panel_rtv)) || FAILED(device->CreateTexture2D(&td, &init, &s_ui_shown)) ||
            FAILED(device->CreateRenderTargetView(s_ui_shown.Get(), &rd, &s_ui_shown_rtv))) {
            s_ui_keep.Reset();
            s_ui_empty.Reset();
            s_ui_empty_srv.Reset();
            s_ui_panel_rtv.Reset();
            s_ui_panel.Reset();
            s_ui_shown_rtv.Reset();
            s_ui_shown.Reset();
            return false;
        }
        return true;
    }

    // The object markers on what they mark or cover (scenetwin::set_ui_markers_painted; how:
    // vr/MarkerPaint.hpp). The game hangs a marker about 3 m from its own camera, on the line to what
    // it marks, and that camera does not know where the player's head is (measured 30 Dec: with the
    // head 0.4 m back a marker stood 130 pixels beside its person; telling the game's camera early in
    // the frame changed nothing). So the markers' steps, the game's own and their repeats, get a copy
    // of the camera block that stands where the game's camera does: then every marker is drawn exactly
    // in the direction of its target. The step that lays the HUD's picture over the scene is given
    // pictures in which each marker has been put where each eye sees it (paint_markers_for_game).
    struct MarksView {
        markerpaint::Eyes eyes{};
        float eye[3]{};             // the game's eye's place in the world...
        float axes[3][3]{};         // ...and its right, up and back
        uint32_t present{ 0 };
        bool have{ false };
    } s_marks{};
    std::mutex s_marks_mtx{};
    ComPtr<ID3D11Buffer> s_marker_pass[32]{};                  // one per context that records
    std::atomic<uint32_t> s_marker_unmoved{ 0 };               // marker steps whose camera block could not be changed, so far
    thread_local ID3D11Buffer* t_marker_block = nullptr;       // the game's own block, to be put back after its call
    thread_local ID3D11ShaderResourceView* t_marker_picture = nullptr; // the game's own HUD picture, to be put back
    thread_local ID3D11ShaderResourceView* t_marker_there = nullptr;   // the other eye's picture for the repeat of this step (not counted)
    std::mutex s_outlined_mtx{};
    ComPtr<ID3D11Texture2D> s_outlined{};                      // the depth picture of the people outlined through walls...
    uint32_t s_outlined_present{ 0 };                          // ...and when it was last used
    // "OutlineParams": draws the white outlines from that picture (input 85); the second one under water.
    constexpr uint64_t k_outline_ps[2]{ 0xaed8fd2c27008567ull, 0x9690a0c2984bcb13ull };

    // What the game says its markers mark (scenetwin::note_marker), for the last few of its frames: the
    // picture being drawn belongs to one of them, not always the newest.
    struct ToldFrame {
        uint32_t frame{ 0 };
        uint32_t present{ 0 };
        unsigned count{ 0 };
        scenetwin::GameMarker marker[markerpaint::k_max_marks];
    } s_told_markers[6]{};
    unsigned s_told_newest{ 0 };
    std::mutex s_told_mtx{};
    std::atomic<uint32_t> s_told_age{ 0 };                     // for the log: how many frames back the one used was...
    std::atomic<float> s_told_beside{ 0.0f };                  // ...and how far beside the line to its target a marker was drawn in it at most, pixels
    std::atomic<uint32_t> s_told_count{ 0 };
    markerpaint::Mark s_told_last[markerpaint::k_max_marks];   // (under s_told_mtx) the last ones handed to the painter, for the log
    float s_told_near{ 0.0f };
    std::atomic<UINT> s_marks_w{ 0 }, s_marks_h{ 0 };

    // "at 1579,1224 30.6 m; ..." for those that are in the picture.
    std::string told_text(UINT w, UINT h) {
        std::scoped_lock _{ s_told_mtx };
        std::string text{};
        unsigned listed = 0;
        for (unsigned i = 0; i < s_told_count.load(std::memory_order_relaxed) && listed < 8; ++i) {
            const auto& m = s_told_last[i];
            if (m.at[0] >= 0.0f && m.at[1] >= 0.0f && m.at[0] < (float)w && m.at[1] < (float)h && m.depth > 0.0f) {
                text += fmt::format("{}at {:.0f},{:.0f} {:.1f} m away", listed++ == 0 ? "" : "; ", m.at[0], m.at[1], s_told_near / m.depth);
            }
        }
        return text.empty() ? "none in the picture" : text;
    }

    // The markers told about as the painter wants them. Which frame's: the one whose markers were drawn
    // on the lines from the camera of this picture to their targets.
    unsigned told_marks(const MarksView& v, UINT w, UINT h, markerpaint::Mark (&out)[markerpaint::k_max_marks]) {
        const float lens[2]{ v.eyes.lens_x * (float)w * 0.5f, v.eyes.lens_y * (float)h * 0.5f };
        const auto in_view = [&](const float* place, float (&c)[3]) {
            for (int a = 0; a < 3; ++a) {
                c[a] = 0.0f;
                for (int r = 0; r < 3; ++r) {
                    c[a] += (place[r] - v.eye[r]) * v.axes[a][r];
                }
            }
        };
        // Where in the picture a camera `from` the game's eye sees it; false: not in front of it.
        const auto pixel = [&](const float (&c)[3], const float* from, float (&p)[2]) {
            const float deep = -(c[2] - from[2]);
            if (!(deep > 0.2f)) {
                return false;
            }
            p[0] = (float)w * 0.5f * (1.0f + v.eyes.mid_x) + (c[0] - from[0]) / deep * lens[0];
            p[1] = (float)h * 0.5f * (1.0f - v.eyes.mid_y) - (c[1] - from[1]) / deep * lens[1];
            return true;
        };
        const float zero[3]{};
        unsigned best_count = 0, best_age = 0;
        float best_off = 0.0f;
        std::scoped_lock _{ s_told_mtx };
        for (unsigned back = 0; back < std::size(s_told_markers); ++back) {
            const auto& f = s_told_markers[(s_told_newest + std::size(s_told_markers) - back) % std::size(s_told_markers)];
            if (f.count == 0 || (uint32_t)(s_presents - f.present) > 6) {
                continue;
            }
            markerpaint::Mark marks[markerpaint::k_max_marks];
            unsigned n = 0;
            float off = 0.0f;
            for (unsigned i = 0; i < f.count; ++i) {
                const auto& g = f.marker[i];
                float target[3], drawn[3], line[3], at[2], on_line[2], aim[2], here[2], there[2];
                in_view(g.target, target);
                in_view(g.drawn, drawn);
                // Without the game's step aside it is on the line to the target.
                line[0] = drawn[0] - g.aside[0];
                line[1] = drawn[1] - g.aside[2];
                line[2] = drawn[2] + g.aside[1];
                if (!pixel(drawn, v.eyes.drawn_from, at) || !pixel(line, v.eyes.drawn_from, on_line) || !pixel(target, v.eyes.drawn_from, aim) ||
                    !pixel(target, zero, here) || !pixel(target, v.eyes.other, there)) {
                    continue; // (behind the player, or as good as touching: judged by the picture)
                }
                auto& m = marks[n++];
                for (int a = 0; a < 2; ++a) {
                    m.at[a] = at[a];
                    m.here[a] = here[a] - on_line[a];
                    m.there[a] = there[a] - on_line[a];
                }
                m.depth = v.eyes.near_plane / -target[2];
                if (at[0] >= 0.0f && at[1] >= 0.0f && at[0] < (float)w && at[1] < (float)h) {
                    off = (std::max)(off, std::hypot(aim[0] - on_line[0], aim[1] - on_line[1]));
                }
            }
            // (As good as equal: the one that tells of more. The game may still be filling the newest.)
            const bool equal = std::abs(off - best_off) <= 0.25f;
            if (n != 0 && (best_count == 0 || (equal ? n > best_count : off < best_off))) {
                best_count = n;
                best_off = off;
                best_age = back;
                std::copy(marks, marks + n, out);
            }
        }
        std::copy(out, out + best_count, s_told_last);
        s_told_near = v.eyes.near_plane;
        s_told_age.store(best_age, std::memory_order_relaxed);
        s_told_beside.store(best_off, std::memory_order_relaxed);
        s_told_count.store(best_count, std::memory_order_relaxed);
        return best_count;
    }

    bool markers_painted_now() {
        return s_ui_markers_painted.load(std::memory_order_relaxed) && s_ui_markers_far.load(std::memory_order_relaxed) && s_ui_wall.load(std::memory_order_relaxed);
    }

    ID3D11Buffer* marker_pass(ID3D11DeviceContext* context, scenetwin::Step& s, ID3D11Buffer* original) {
        auto& shadow = shadow_of(*s.track);
        const auto it = shadow.written.find(original);
        if (it == shadow.written.end() || it->second.size() != k_pass_size) {
            return nullptr;
        }
        float f[k_pass_size / 4];
        memcpy(f, it->second.data(), k_pass_size);
        float to_other[3]{}, to_game[3]{};
        if (!find_eye(&f[4], to_other, to_game)) {
            return nullptr;
        }
        const float* view_to_world = &f[20];
        for (int r = 0; r < 3; ++r) { // viewTranslation: the only place of the eye the markers' shaders use
            f[196 + r] += to_game[0] * view_to_world[r * 4 + 0] + to_game[1] * view_to_world[r * 4 + 1] + to_game[2] * view_to_world[r * 4 + 2];
        }
        auto& mine = s_marker_pass[s.track - s_tracks];
        if (mine == nullptr) {
            ComPtr<ID3D11Device> device{};
            original->GetDevice(&device);
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = k_pass_size;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device->CreateBuffer(&d, nullptr, &mine))) {
                return nullptr;
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(mine.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return nullptr;
        }
        memcpy(mapped.pData, f, k_pass_size);
        context->Unmap(mine.Get(), 0);
        std::scoped_lock _{ s_marks_mtx };
        s_marks.eyes.lens_x = f[100];
        s_marks.eyes.lens_y = f[105];
        s_marks.eyes.mid_x = -f[102];
        s_marks.eyes.mid_y = -f[106];
        s_marks.eyes.near_plane = f[111];
        memcpy(s_marks.eyes.drawn_from, to_game, sizeof(to_game));
        memcpy(s_marks.eyes.other, to_other, sizeof(to_other));
        for (int r = 0; r < 3; ++r) {
            s_marks.eye[r] = f[4 + r];
            for (int a = 0; a < 3; ++a) {
                s_marks.axes[a][r] = view_to_world[r * 4 + a];
            }
        }
        s_marks.present = s_presents;
        s_marks.have = true;
        return mine.Get();
    }

    // A marker's step, about to be drawn by the game.
    void move_marker_for_game(ID3D11DeviceContext* context, scenetwin::Step& s) {
        if (!markers_painted_now()) {
            return;
        }
        ID3D11Buffer* block = nullptr;
        context->VSGetConstantBuffers(2, 1, &block);
        if (block == nullptr) {
            return;
        }
        const bool was = std::exchange(t_inside, true); // our own calls: not for the second context
        if (auto* mine = marker_pass(context, s, block)) {
            context->VSSetConstantBuffers(2, 1, &mine);
            s.ui_marker = true;
            t_marker_block = block; // (put back by after_first, which releases it)
        } else {
            block->Release();
            if (s_marker_unmoved.fetch_add(1, std::memory_order_relaxed) < 10) {
                spdlog::info("[SceneTwin] a marker could not be drawn from the game's camera's place: {}",
                             shadow_of(*s.track).written.count(block) == 0 ? "the camera block's contents are not known" : "no note of the eye's place fits it");
            }
        }
        t_inside = was;
    }

    // The step that lays the HUD's picture over the scene, about to be drawn by the game.
    void paint_markers_for_game(ID3D11DeviceContext* context, ID3D11ShaderResourceView* markers, UINT w, UINT h) {
        t_marker_there = nullptr; // (left over if an earlier step was not repeated)
        if (!markers_painted_now()) {
            return;
        }
        MarksView marks{};
        {
            std::scoped_lock _{ s_marks_mtx };
            marks = s_marks;
        }
        if (!marks.have || (uint32_t)(s_presents - marks.present) > 2) {
            return; // no marker drawn lately
        }
        ComPtr<ID3D11Texture2D> depth{}, outlined{};
        {
            std::scoped_lock _{ s_scene_mtx };
            depth = s_scene_depth;
        }
        {
            std::scoped_lock _{ s_outlined_mtx };
            if ((uint32_t)(s_presents - s_outlined_present) <= 1) {
                outlined = s_outlined;
            }
        }
        const bool was = std::exchange(t_inside, true);
        markerpaint::Mark told[markerpaint::k_max_marks];
        const unsigned told_count = told_marks(marks, w, h, told);
        s_marks_w = w;
        s_marks_h = h;
        const auto pictures = markerpaint::run(context, markers, w, h, depth.Get(), outlined.Get(), marks.eyes, told, told_count);
        if (pictures.here != nullptr) {
            markers->AddRef();
            t_marker_picture = markers; // (put back by after_first)
            context->PSSetShaderResources(k_ui_slot, 1, &pictures.here);
            t_marker_there = pictures.there;
        } else if (s_ui_unpainted.fetch_add(1, std::memory_order_relaxed) < 10) {
            spdlog::info("[SceneTwin] the markers could not be put on what they mark this frame (they stay far away): {}",
                         depth == nullptr ? "the scene's depth is not known" : markerpaint::trouble());
        }
        t_inside = was;
    }

    // A repeated drawing step of the game's, about to be drawn on the game's own context, while the
    // HUD is shown as a panel. A flat step of the HUD (see s_ui_panel) is sent to the panel's
    // picture for this one call (scenetwin::after_first puts the game's own target back) and marked
    // so that it is not drawn for the added eye. The laying-over step tells which picture is the HUD's.
    void split_ui_for_game(ID3D11DeviceContext* context, scenetwin::Step& s) {
        if (s.rtv[0] == nullptr) {
            return;
        }
        // A HUD step is known by the depth picture it uses: the HUD has one of its own, the same
        // every frame, used by nothing else (280 of 280 steps in a recording). The HUD's colour
        // picture cannot serve: with the game's anti-aliasing on it comes from a pool and is another
        // one every frame (three in turn, also used by other steps), and the markers are drawn
        // before the flat parts. The depth picture is learnt at the laying-over step, from the step
        // just before it on this thread, if that drew into the picture being laid over.
        ComPtr<ID3D11Resource> target{}, depth{};
        s.rtv[0]->GetResource(&target);
        if (s.dsv != nullptr) {
            s.dsv->GetResource(&depth);
        }
        const ID3D11Resource* before_target = t_ui_before_target;
        ComPtr<ID3D11Resource> before_depth{};
        before_depth.Attach(t_ui_before_depth); // (our reference: let go of at the end of this call)
        t_ui_before_target = target.Get();
        t_ui_before_depth = depth.Get();
        if (t_ui_before_depth != nullptr) {
            t_ui_before_depth->AddRef();
        }
        if (depth != nullptr && depth.Get() == s_ui_depth_raw.load(std::memory_order_relaxed) && !ui_depth_marked(depth.Get())) {
            // Another picture at the HUD depth's old address: forget the address.
            s_ui_depth_raw.store(nullptr, std::memory_order_relaxed);
            if (s_ui_depth_stale.fetch_add(1, std::memory_order_relaxed) < 20) {
                spdlog::info("[SceneTwin] a picture at the HUD depth's old address is not the HUD's depth (no mark on it): the address is forgotten until the HUD's is seen again");
            }
        }
        if (depth != nullptr && depth.Get() == s_ui_depth_raw.load(std::memory_order_relaxed)) {
            // And the step must draw into a picture of the HUD's size, one picture, as the HUD's steps do.
            ComPtr<ID3D11Texture2D> into{};
            D3D11_TEXTURE2D_DESC td{};
            if (target == nullptr || FAILED(target.As(&into))) {
                return;
            }
            into->GetDesc(&td);
            if (td.Width != s_ui_game_w.load(std::memory_order_relaxed) || td.Height != s_ui_game_h.load(std::memory_order_relaxed) || s.rtv[1] != nullptr ||
                s.uav_count != 0) {
                return;
            }
            s.ui_step = true;
            if (!s_ui_wall.load(std::memory_order_relaxed)) {
                return;
            }
            D3D11_VIEWPORT vp{};
            UINT count = 1;
            context->RSGetViewports(&count, &vp);
            const bool whole = count == 0 || (vp.TopLeftX == 0.0f && vp.TopLeftY == 0.0f && vp.Width == (float)s_ui_game_w.load(std::memory_order_relaxed) &&
                                              vp.Height == (float)s_ui_game_h.load(std::memory_order_relaxed));
            if (whole) {
                s_ui_marker_steps.fetch_add(1, std::memory_order_relaxed); // a marker: stays in the eyes' pictures
                move_marker_for_game(context, s);
                return;
            }
            ComPtr<ID3D11RenderTargetView> panel{};
            {
                std::scoped_lock _{ s_ui_mtx };
                // Only while the added eye's side hands the panel's picture over every frame:
                // otherwise the flat HUD would pile up in it and be nowhere to be seen.
                if ((uint32_t)(s_presents - s_ui_keep_present.load(std::memory_order_relaxed)) > 2) {
                    return;
                }
                panel = s_ui_panel_rtv;
            }
            if (panel == nullptr) {
                return;
            }
            auto* v = panel.Get();
            t_inside = true; // our own call: not to be repeated on the second context
            context->OMSetRenderTargets(1, &v, s.dsv);
            t_inside = false;
            t_game_ui_redirected = true;
            s.ui_flat = true;
            s_ui_panel_pending.fetch_add(1, std::memory_order_relaxed);
            s_ui_hidden.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        ComPtr<ID3D11PixelShader> ps{};
        context->PSGetShader(&ps, nullptr, nullptr);
        const uint64_t shader = ps != nullptr ? shaderlist::hash_of(ps.Get()) : 0;
        if (shader == k_outline_ps[0] || shader == k_outline_ps[1]) {
            ComPtr<ID3D11ShaderResourceView> from{};
            ComPtr<ID3D11Resource> r{};
            ComPtr<ID3D11Texture2D> picture{};
            context->PSGetShaderResources(85, 1, &from);
            if (from != nullptr) {
                from->GetResource(&r);
            }
            if (r != nullptr && SUCCEEDED(r.As(&picture))) {
                std::scoped_lock _{ s_outlined_mtx };
                s_outlined = picture;
                s_outlined_present = s_presents;
            }
            return;
        }
        if (shader != k_ui_composite_ps) {
            return;
        }
        ComPtr<ID3D11ShaderResourceView> srv{};
        context->PSGetShaderResources(k_ui_slot, 1, &srv);
        ComPtr<ID3D11Resource> hud{};
        ComPtr<ID3D11Texture2D> picture{};
        if (srv != nullptr) {
            srv->GetResource(&hud);
        }
        if (hud != nullptr && SUCCEEDED(hud.As(&picture))) {
            D3D11_TEXTURE2D_DESC d{};
            picture->GetDesc(&d);
            s_ui_game_w.store(d.Width, std::memory_order_relaxed);
            s_ui_game_h.store(d.Height, std::memory_order_relaxed);
            s_ui_game_raw.store(hud.Get(), std::memory_order_relaxed);
            if (before_target == hud.Get() && before_depth != nullptr) {
                // The step before this one drew into the HUD's picture, moments ago on this thread:
                // its depth picture is the HUD's. Mark the picture itself (see k_ui_depth_guid).
                if (!ui_depth_marked(before_depth.Get())) {
                    const uint8_t mark = 1;
                    before_depth->SetPrivateData(k_ui_depth_guid, sizeof(mark), &mark);
                    s_ui_depth_learnt.fetch_add(1, std::memory_order_relaxed);
                }
                s_ui_depth_raw.store(before_depth.Get(), std::memory_order_relaxed);
            }
            paint_markers_for_game(context, srv.Get(), d.Width, d.Height);
        }
    }

    // With every save (study aid): the HUD's own picture and the depth picture its steps use, as
    // they are at the end of a frame: vr_capture\hud_last_colour_WxH_fmt<f>.bin and
    // hud_last_depth_WxH_fmt<f>.bin. To see whether the markers can be told from the rest of the HUD
    // by depth. The pictures are noted while s_hud_note is on (the frames before the save).
    std::atomic<bool> s_hud_note{ false };
    std::atomic<ID3D11Resource*> s_hud_colour_raw{ nullptr };
    ComPtr<ID3D11Texture2D> s_hud_colour{};
    ComPtr<ID3D11Texture2D> s_hud_depth{};

    void note_hud_depth(scenetwin::Step& s) {
        if (!s_hud_note.load(std::memory_order_relaxed) || s.rt_link[0] == nullptr || s.dsv == nullptr) {
            return;
        }
        ComPtr<ID3D11Resource> target{};
        static_cast<ID3D11RenderTargetView*>(s.rt_link[0]->twin.Get())->GetResource(&target);
        if (target == nullptr || target.Get() != s_hud_colour_raw.load(std::memory_order_relaxed)) {
            return;
        }
        ComPtr<ID3D11Resource> depth{};
        s.dsv->GetResource(&depth);
        ComPtr<ID3D11Texture2D> picture{};
        if (depth != nullptr && SUCCEEDED(depth.As(&picture))) {
            std::scoped_lock _{ s_ui_mtx };
            s_hud_depth = picture;
        }
    }

    void save_hud_picture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* picture, const char* what);

    void save_hud_pictures(ID3D11Device* device, ID3D11DeviceContext* context) {
        ComPtr<ID3D11Texture2D> pictures[2]{};
        {
            std::scoped_lock _{ s_ui_mtx };
            pictures[0] = s_hud_colour;
            pictures[1] = s_hud_depth;
            s_hud_depth.Reset();
        }
        s_hud_note = false;
        for (int i = 0; i < 2; ++i) {
            save_hud_picture(device, context, pictures[i].Get(), i == 0 ? "colour" : "depth");
        }
        // And the panel's picture (the HUD's flat parts, a menu the game shows there, the mouse
        // pointer), as it goes to the headset at this present: once the overlay has been drawn.
        s_ui_panel_save = true;
    }

    // vr_capture\hud_last_<what>_WxH_fmt<f>.bin
    void save_hud_picture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* picture, const char* what) {
        const auto dir = capture_dir();
        {
            if (picture == nullptr) {
                spdlog::info("[SceneTwin] HUD pictures: no {} picture was noted", what);
                return;
            }
            D3D11_TEXTURE2D_DESC d{};
            picture->GetDesc(&d);
            size_t bytes = 0;
            switch (d.Format) {
            case DXGI_FORMAT_R32G8X24_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                bytes = 8;
                break;
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_D24_UNORM_S8_UINT:
            case DXGI_FORMAT_R32_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT:
            case DXGI_FORMAT_R32_FLOAT:
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                bytes = 4;
                break;
            default:
                break;
            }
            if (bytes == 0 || d.SampleDesc.Count != 1) {
                spdlog::info("[SceneTwin] HUD pictures: the {} picture is {}x{} format {} ({} samples): not written", what, d.Width, d.Height, (int)d.Format, d.SampleDesc.Count);
                return;
            }
            D3D11_TEXTURE2D_DESC sd = d;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sd.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> staging{};
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
                spdlog::info("[SceneTwin] HUD pictures: no copy of the {} picture could be made", what);
                return;
            }
            context->CopyResource(staging.Get(), picture);
            if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                spdlog::info("[SceneTwin] HUD pictures: the copy of the {} picture could not be read", what);
                return;
            }
            wchar_t name[96];
            if (strcmp(what, "panel") == 0) {
                // (Numbered like the save it belongs to: until 25 Dec a second save wrote over the first.)
                swprintf(name, 96, L"\\hud_panel%d_%ux%u_fmt%d.bin", s_compare_set, d.Width, d.Height, (int)d.Format);
            } else if (strcmp(what, "probe") == 0) {
                swprintf(name, 96, L"\\hud_probe%d_%ux%u_fmt%d.bin", s_ui_probe_number.load(std::memory_order_relaxed), d.Width, d.Height, (int)d.Format);
            } else {
                swprintf(name, 96, L"\\hud_last_%hs_%ux%u_fmt%d.bin", what, d.Width, d.Height, (int)d.Format);
            }
            write_rows(dir + name, mapped, (size_t)d.Width * bytes, d.Height);
            context->Unmap(staging.Get(), 0);
            spdlog::info("[SceneTwin] HUD pictures: wrote the {} picture, {}x{} format {}", what, d.Width, d.Height, (int)d.Format);
        }
    }

    // The same for the added eye, at the repeat of the step that lays the HUD's picture over the scene:
    // the picture made for it at the game's own step moments ago (paint_markers_for_game). Without
    // that (the game's camera's place not known) the markers in this picture are drawn from the game's
    // eye, and are moved from there.
    void paint_markers(ID3D11DeviceContext* context, scenetwin::Step& s, ID3D11ShaderResourceView* markers, UINT w, UINT h) {
        if (!s_ui_markers_painted.load(std::memory_order_relaxed) || !s_ui_markers_far.load(std::memory_order_relaxed) || s.track == nullptr ||
            (s_ui_marker_steps.load(std::memory_order_relaxed) == 0 && s_last_ui_marker_steps.load(std::memory_order_relaxed) == 0)) {
            t_marker_there = nullptr;
            return; // (no marker in this frame or the last: nothing to move)
        }
        if (t_marker_there != nullptr) {
            auto* there = std::exchange(t_marker_there, nullptr);
            markers->AddRef();
            t_ui_prev = markers; // (put back by unshift_ui)
            context->PSSetShaderResources(k_ui_slot, 1, &there);
            s_ui_painted.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto& t = *s.track;
        if (!t.have_move) {
            float unused = 0.0f;
            list_shift(t, unused);
            if (!t.have_move) {
                borrow_move(t);
            }
        }
        ComPtr<ID3D11Texture2D> depth{};
        {
            std::scoped_lock _{ s_scene_mtx };
            depth = s_scene_depth;
        }
        const float near_plane = t.move_proj[11];
        ID3D11ShaderResourceView* moved = nullptr;
        if (t.have_move && near_plane > 0.0f && depth != nullptr) {
            markerpaint::Eyes eyes{};
            eyes.lens_x = t.move_proj[0];
            eyes.lens_y = t.move_proj[5];
            eyes.mid_x = -t.move_proj[2];
            eyes.mid_y = -t.move_proj[6];
            eyes.near_plane = near_plane;
            memcpy(eyes.other, t.move_view, sizeof(eyes.other));
            moved = markerpaint::run(context, markers, w, h, depth.Get(), nullptr, eyes).there;
        }
        if (moved == nullptr) {
            if (s_ui_unpainted.fetch_add(1, std::memory_order_relaxed) < 10) {
                spdlog::info("[SceneTwin] the markers could not be put on what they cover this frame (they stay far away): {}",
                             !t.have_move ? "the way to the other eye is not known" : (depth == nullptr ? "the scene's depth is not known" : markerpaint::trouble()));
            }
            return;
        }
        markers->AddRef();
        t_ui_prev = markers; // (put back by unshift_ui)
        context->PSSetShaderResources(k_ui_slot, 1, &moved);
        s_ui_painted.fetch_add(1, std::memory_order_relaxed);
    }

    // Called for a repeated drawing step after its inputs have been changed to the twins.
    void shift_ui(ID3D11DeviceContext* context, scenetwin::Step& s) {
        const int shift = s_ui_shift.load(std::memory_order_relaxed);
        const bool wall = s_ui_wall.load(std::memory_order_relaxed);
        if (!wall && (!s_ui_depth.load(std::memory_order_relaxed) || shift == 0)) {
            return;
        }
        ComPtr<ID3D11PixelShader> ps{};
        context->PSGetShader(&ps, nullptr, nullptr);
        if (ps == nullptr || shaderlist::hash_of(ps.Get()) != k_ui_composite_ps) {
            return;
        }
        ComPtr<ID3D11ShaderResourceView> srv{};
        context->PSGetShaderResources(k_ui_slot, 1, &srv);
        ComPtr<ID3D11Resource> resource{};
        ComPtr<ID3D11Texture2D> picture{};
        if (srv != nullptr) {
            srv->GetResource(&resource);
        }
        if (resource == nullptr || FAILED(resource.As(&picture))) {
            s_ui_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        D3D11_TEXTURE2D_DESC d{};
        picture->GetDesc(&d);
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        srv->GetDesc(&vd);
        if (s_hud_note.load(std::memory_order_relaxed)) {
            std::scoped_lock _{ s_ui_mtx };
            s_hud_colour = picture;
        }
        s_hud_colour_raw.store(picture.Get(), std::memory_order_relaxed);
        const UINT aside = (UINT)(shift < 0 ? -shift : shift);
        if (d.SampleDesc.Count != 1 || d.Width <= aside || vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
            s_ui_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        std::scoped_lock _{ s_ui_mtx };
        if (wall) {
            // The HUD goes to the headset as a panel of its own: keep this frame's picture for it and
            // lay an empty one over this eye's picture.
            if (!ui_wall_pictures(picture.Get(), d, vd.Format)) {
                s_ui_failed.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            s_ui_keep_present.store(s_presents, std::memory_order_relaxed);
            // The game's flat steps of this frame are in the panel's picture (drawn by the game's
            // list, which is played before this one): keep them for the headset and empty the
            // picture for the next frame. Every frame, also when the game drew no flat step (the
            // panel is then empty, as it should be). This eye's HUD picture holds the markers only,
            // and is laid over this eye's picture as it is.
            const float nothing[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
            context->CopyResource(s_ui_keep.Get(), s_ui_panel.Get());
            context->ClearRenderTargetView(s_ui_panel_rtv.Get(), nothing);
            if (s_ui_panel_pending.exchange(0, std::memory_order_relaxed) > 0) {
                s_ui_kept.fetch_add(1, std::memory_order_relaxed);
            }
            paint_markers(context, s, srv.Get(), d.Width, d.Height);
            return;
        }
        D3D11_TEXTURE2D_DESC have{};
        if (s_ui_temp != nullptr) {
            s_ui_temp->GetDesc(&have);
        }
        if (s_ui_temp == nullptr || have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
            s_ui_temp.Reset();
            s_ui_temp_rtv.Reset();
            s_ui_temp_srv.Reset();
            ComPtr<ID3D11Device> device{};
            picture->GetDevice(&device);
            D3D11_TEXTURE2D_DESC td = d;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = 0;
            td.MiscFlags = 0;
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = vd.Format;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = vd.Format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &s_ui_temp)) || FAILED(device->CreateRenderTargetView(s_ui_temp.Get(), &rd, &s_ui_temp_rtv)) ||
                FAILED(device->CreateShaderResourceView(s_ui_temp.Get(), &sd, &s_ui_temp_srv))) {
                s_ui_temp.Reset();
                s_ui_temp_rtv.Reset();
                s_ui_temp_srv.Reset();
                s_ui_failed.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        const float nothing[4]{ 0.0f, 0.0f, 0.0f, 0.0f }; // premultiplied: nothing of the HUD here
        context->ClearRenderTargetView(s_ui_temp_rtv.Get(), nothing);
        D3D11_BOX box{};
        box.left = shift < 0 ? aside : 0;
        box.right = d.Width - (shift > 0 ? aside : 0);
        box.bottom = d.Height;
        box.back = 1;
        context->CopySubresourceRegion(s_ui_temp.Get(), 0, shift > 0 ? aside : 0, 0, 0, picture.Get(), vd.Texture2D.MostDetailedMip, &box);
        t_ui_prev = srv.Detach();
        auto* ours = s_ui_temp_srv.Get();
        context->PSSetShaderResources(k_ui_slot, 1, &ours);
        s_ui_shifted.fetch_add(1, std::memory_order_relaxed);
    }
    void unshift_ui(ID3D11DeviceContext* context) {
        if (t_ui_prev != nullptr) {
            context->PSSetShaderResources(k_ui_slot, 1, &t_ui_prev);
            t_ui_prev->Release();
            t_ui_prev = nullptr;
        }
    }

    // Planes given in the view's own axes (normal, distance): the same planes as seen from the other
    // eye, which stands `move_view` away. A point p of this eye's is p - move_view for the other, so
    // normal . p + distance stays the same when the distance grows by normal . move_view. (Checked on
    // recorded left and right frames, 29 Nov: the game's own values change by exactly that.)
    size_t move_planes(const uint8_t* from, uint8_t* to, size_t size, const shaderlist::CameraOp& op, const Track& t, float way) {
        const size_t room = size > op.offset ? (size - op.offset) / 16 : 0;
        const size_t n = (std::min)((size_t)op.count, room);
        for (size_t i = 0; i < n; ++i) {
            float p[4];
            memcpy(p, from + op.offset + i * 16, 16);
            p[3] += way * (p[0] * t.move_view[0] + p[1] * t.move_view[1] + p[2] * t.move_view[2]);
            memcpy(to + op.offset + i * 16, p, 16);
        }
        s_planes_moved.fetch_add((uint32_t)n, std::memory_order_relaxed);
        return n;
    }

    // Points given in the view's own axes: the same points as the other eye has them (see above).
    size_t move_points(const uint8_t* from, uint8_t* to, size_t size, const shaderlist::CameraOp& op, const Track& t, float way) {
        const size_t room = size > op.offset ? (size - op.offset) / 16 : 0;
        const size_t n = (std::min)((size_t)op.count, room);
        for (size_t i = 0; i < n; ++i) {
            float p[4];
            memcpy(p, from + op.offset + i * 16, 16);
            for (int r = 0; r < 3; ++r) {
                p[r] -= way * t.move_view[r];
            }
            memcpy(to + op.offset + i * 16, p, 16);
        }
        s_points_moved.fetch_add((uint32_t)n, std::memory_order_relaxed);
        return n;
    }

    thread_local int t_other_why = 0; // why patched_other last gave nothing (see s_other_why)
    int other_why() { return t_other_why; }

    // The same for another constant buffer in which the step's shader has eye-dependent values
    // (which, and where, is in `ops`; see shaderlist::CameraOps). nullptr: leave it as it is.
    ID3D11Buffer* patched_other(ID3D11DeviceContext* context, scenetwin::Step& s, ID3D11Buffer* original, const shaderlist::CameraOps& ops, unsigned slot) {
        want_buffer(original); // from now on what the game writes into it is kept
        auto& t = *s.track;
        if (!t.have_move) {
            float unused = 0.0f;
            list_shift(t, unused);
            if (!t.have_move) {
                borrow_move(t);
            }
        }
        auto& shadow = shadow_of(t);
        const auto it = shadow.written.find(original);
        std::vector<uint8_t> bytes{};
        if (it != shadow.written.end() && !it->second.empty() && written_is_own(shadow, original)) {
            bytes = it->second;
        } else {
            latest_written(original, bytes); // written from another list
        }
        // (The indoor areas' buffer: 256 planes at its start and nothing else of the eye's in it. The
        // fog's light mask begins the same way but has two matrices as well. See IndoorNote.)
        bool indoor = false;
        uint32_t at_slot = 0;
        for (uint32_t k = 0; k < ops.count; ++k) {
            if (ops.ops[k].slot == slot) {
                ++at_slot;
                indoor = indoor || (ops.ops[k].kind == shaderlist::VIEW_PLANES && ops.ops[k].offset == 0 && ops.ops[k].count == 256);
            }
        }
        indoor = indoor && at_slot == 1;
        D3D11_BUFFER_DESC od{};
        if (indoor) {
            original->GetDesc(&od);
        }
        if (!t.have_move || bytes.empty() || bytes.size() > 16384) {
            t_other_why = !t.have_move ? 0 : (bytes.empty() ? 1 : 2);
            if (indoor) {
                IndoorNote n{};
                n.present = s_presents;
                n.why = t_other_why;
                n.game_size = od.ByteWidth;
                indoor_note(n);
            }
            return nullptr;
        }
        if (indoor && bytes.size() < 8708) {
            IndoorNote n{};
            n.present = s_presents;
            n.source = 3;
            n.size = (uint32_t)bytes.size();
            n.game_size = od.ByteWidth;
            indoor_note(n);
        } else if (indoor) {
            IndoorNote n{};
            n.present = s_presents;
            n.game_size = od.ByteWidth;
            n.source = (it != shadow.written.end() && !it->second.empty() && bytes.size() == it->second.size() && memcmp(bytes.data(), it->second.data(), bytes.size()) == 0) ? 1 : 2;
            n.size = (uint32_t)bytes.size();
            int32_t desc[16][4];
            memcpy(&n.count, bytes.data() + 8704, 4);
            memcpy(desc, bytes.data() + 4096, sizeof(desc));
            n.first_start = desc[0][0];
            n.first_planes = desc[0][1];
            n.absurd = n.count < 0 || n.count > 16;
            for (int i = 0; i < 16 && i < n.count; ++i) {
                n.most_planes = (std::max)(n.most_planes, desc[i][1]);
                n.absurd = n.absurd || desc[i][0] < 0 || desc[i][1] < 0 || desc[i][0] > 256 || desc[i][1] > 256 || desc[i][0] + desc[i][1] > 256;
            }
            memcpy(n.view, t.move_view, sizeof(n.view));
            indoor_note(n);
            {
                // In the log whenever what is handed over changes in kind (not every frame).
                static std::atomic<uint64_t> s_last_kind{ 0 };
                static std::atomic<uint32_t> s_kind_lines{ 0 };
                const uint64_t kind = ((uint64_t)n.size << 40) ^ ((uint64_t)od.ByteWidth << 20) ^ ((uint64_t)(uint32_t)n.count << 4) ^ (uint64_t)n.source ^ (n.absurd ? 8u : 0u);
                if (s_last_kind.exchange(kind) != kind && s_kind_lines.fetch_add(1, std::memory_order_relaxed) < 120) {
                    uint32_t head[4];
                    memcpy(head, bytes.data(), sizeof(head));
                    spdlog::info("[SceneTwin] the indoor areas' numbers for the other eye, frame {}: the game's buffer {:x} of {} bytes (serial {}), {} bytes on file from {}: {} volumes, "
                                 "first {}+{} planes, most {}{}; the file begins {:08x} {:08x} {:08x} {:08x}",
                                 n.present, (uintptr_t)original, od.ByteWidth, buffer_serial(original), n.size, n.source == 1 ? "this list's writing" : "another list's writing", n.count,
                                 n.first_start, n.first_planes, n.most_planes, n.absurd ? " (ABSURD)" : "", head[0], head[1], head[2], head[3]);
                }
            }
            if (n.absurd) {
                // Numbers a loop in the shader runs on: with these the card would not come back.
                // No volumes for the other eye this frame instead.
                if (s_indoor_absurd.fetch_add(1, std::memory_order_relaxed) < 30) {
                    spdlog::critical("[SceneTwin] the indoor areas' buffer for the other eye (frame {}, from {}): {} volumes, the first with {} planes from {}, the most {}: cannot be right; "
                                     "the other eye is given no volumes this frame",
                                     n.present, n.source == 1 ? "this list's writing" : "another list's writing", n.count, n.first_planes, n.first_start, n.most_planes);
                }
                memset(bytes.data() + 8704, 0, 4);
            }
        }
        bool changed = false;
        for (uint32_t k = 0; k < ops.count; ++k) {
            const auto& op = ops.ops[k];
            if (op.slot != slot) {
                continue;
            }
            // Previous-frame members: the other way when the eyes change places every frame (the
            // previous picture was the other eye's); the same way when the game draws the same
            // eye every frame (the added eye's previous picture is its own). Until 29 Nov these
            // went the other way in both cases: screen-space reflections (prevWorldToProj) looked
            // two eye-distances aside for last frame's picture in the added eye.
            const float way = (op.previous != 0 && !s_fixed_eye.load(std::memory_order_relaxed)) ? -1.0f : 1.0f;
            float m[16];
            if (op.kind == shaderlist::PYRAMID_POSITION && !s_cull_own.load(std::memory_order_relaxed)) {
                continue;
            }
            if (op.kind == shaderlist::POSITION || op.kind == shaderlist::PYRAMID_POSITION) {
                if (op.offset + 12 > bytes.size()) {
                    continue;
                }
                memcpy(m, bytes.data() + op.offset, 12);
                for (int r = 0; r < 3; ++r) {
                    m[r] += way * t.move_world[r];
                }
                memcpy(bytes.data() + op.offset, m, 12);
                changed = true;
                s_pyramid_places.fetch_add(op.kind == shaderlist::PYRAMID_POSITION ? 1 : 0, std::memory_order_relaxed);
                continue;
            }
            if (op.kind == shaderlist::VIEW_PLANES) {
                if (move_planes(bytes.data(), bytes.data(), bytes.size(), op, t, way) != 0) {
                    changed = true;
                }
                continue;
            }
            if (op.kind == shaderlist::VIEW_POINTS) {
                if (move_points(bytes.data(), bytes.data(), bytes.size(), op, t, way) != 0) {
                    changed = true;
                }
                continue;
            }
            if (op.offset + 64 > bytes.size()) {
                continue;
            }
            memcpy(m, bytes.data() + op.offset, 64);
            if (op.kind == shaderlist::TO_WORLD) {
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        m[r * 4 + c] += way * t.move_world[r] * m[3 * 4 + c];
                    }
                }
            } else if (op.kind == shaderlist::FROM_WORLD) {
                for (int r = 0; r < 4; ++r) {
                    m[r * 4 + 3] -= way * (m[r * 4 + 0] * t.move_world[0] + m[r * 4 + 1] * t.move_world[1] + m[r * 4 + 2] * t.move_world[2]);
                }
            } else if (op.kind == shaderlist::OBJECT_TO_CLIP) {
                for (int r = 0; r < 4; ++r) {
                    m[r * 4 + 3] -= way * (t.move_proj[r * 4 + 0] * t.move_view[0] + t.move_proj[r * 4 + 1] * t.move_view[1] + t.move_proj[r * 4 + 2] * t.move_view[2]);
                }
            } else {
                continue;
            }
            memcpy(bytes.data() + op.offset, m, 64);
            changed = true;
        }
        if (!changed) {
            t_other_why = 3;
            return nullptr;
        }
        auto& twin = shadow.pass_twins[original];
        D3D11_BUFFER_DESC have{};
        if (twin != nullptr) {
            twin->GetDesc(&have);
        }
        const UINT wanted_size = (UINT)((bytes.size() + 15) & ~(size_t)15);
        if (twin == nullptr || have.ByteWidth != wanted_size) {
            ComPtr<ID3D11Device> device{};
            original->GetDevice(&device);
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = wanted_size;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            twin.Reset();
            if (FAILED(counted_copy(device->CreateBuffer(&d, nullptr, &twin), d.ByteWidth))) {
                return nullptr;
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(twin.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return nullptr;
        }
        memcpy(mapped.pData, bytes.data(), bytes.size());
        context->Unmap(twin.Get(), 0);
        ++s_patched_other;
        return twin.Get();
    }

    uint64_t fnv1a(const void* data, size_t size) {
        uint64_t h = 1469598103934665603ull;
        const auto* p = (const uint8_t*)data;
        for (size_t i = 0; i < size; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    // Size of the buffer if it is a constant buffer, else 0.
    uint32_t constant_buffer_size(ID3D11Resource* resource) {
        D3D11_RESOURCE_DIMENSION dim{};
        resource->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) {
            return 0;
        }
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
        if ((d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0) {
            return d.ByteWidth;
        }
        // While the study record runs: what the game writes into its vertex buffers too (up to 1 MB;
        // not ones of a camera block's size, which are counted as camera blocks by their size), so
        // that the record can show where the HUD's steps put their corners.
        if (s_uses_left.load(std::memory_order_relaxed) > 0 && (d.BindFlags & D3D11_BIND_VERTEX_BUFFER) != 0 && d.ByteWidth <= (1u << 20) && d.ByteWidth != 2048) {
            return d.ByteWidth;
        }
        return 0;
    }

    // ---- the depth pyramid's gap filling (26 Dec) ----
    // After the depth pass the game makes a pyramid of depths, 512 x 256, for its culling before
    // the colour pass ("is this thing hidden behind others"), and runs a step over the pyramid's
    // first level that closes gaps one square wide: a far square between two nearer ones, left
    // and right or above and below, takes a neighbour's depth (the pixel shader that reads
    // PassParams.pixelPatchingParams: nearer by 2 m, the neighbour within 64 m). What shows only
    // through such a gap is then left out of the colour pass while it is in the depth: black.
    // In the game's own picture a square is 4 pixels and the step looks one square away. In the
    // headset's tall picture a square is 4 x 8.6 pixels, and the distance the game gives the step
    // for "above and below" (vPosToUV.y: 2 / (256 x the picture's width / height), 1/122 where the
    // pyramid has 256 rows; 1/228 for a 16:9 picture) is 2.1 squares. So a far thing seen through
    // a level gap up to two squares high, 17 rows of the picture, went black, in both eyes (reported
    // 26 Dec: a wall behind a fence at the foot of a window 34 m away; the pyramid saved before
    // and after that step showed its two rows replaced by the sill's depth from two rows below).
    // Not there without the mod (the game alone does not draw a tall picture), and not from
    // anything of the other eye's: every speed-up level the same.
    //
    // What is done: where the step would reach more than a row and a half up and down, it is
    // given no step up and down at all (a square is then its own neighbour there, never a gap),
    // and the filling sideways stays the game's. The block is known by what only this step's
    // has: a gap threshold, and step sizes with no picture size beside them; it is changed in
    // the game's own data as the game writes it, so the game's eye has it and the other eye's
    // copy too. A second pyramid the game makes each frame, with a step of 1.2 rows, is left as
    // it is.
    //
    // Switching the filling off altogether was tried first and is NOT the way: the ground
    // outside a hall then went missing for single frames in both eyes at once (26 Dec
    // evening; a piece of ground left out of the depth and the colour alike, so decided before
    // either eye's own culling). Counted with the simulated head turning: 18 of 360 frames with
    // the filling off, 0 of 360 with the game's own, 0 of 240 with the filling sideways only.
    // Why the game needs the sideways filling for that is not known.
    std::atomic<bool> s_gaps_sideways_only{ true };
    std::atomic<uint32_t> s_gap_steps_changed{ 0 };
    void gaps_sideways_only(void* data) {
        float patching[4], steps[4];
        memcpy(patching, (const uint8_t*)data + 1040, sizeof(patching)); // PassParams.pixelPatchingParams
        memcpy(steps, (const uint8_t*)data + 816, sizeof(steps));        // PassParams.vPosToUV
        // (Blocks of this size with another layout go by too, with other numbers at these places,
        // and two shaders of the game's HDR step read a threshold at the same place in blocks of
        // their own, which carry a picture size: none of those is touched.)
        const bool step_sizes = steps[0] > 0.0f && steps[0] < 0.1f && steps[1] > 0.0f && steps[1] < 0.1f && steps[2] == 0.0f && steps[3] == 0.0f;
        if (!step_sizes || !(patching[0] > 0.0f && patching[0] < 1000.0f) || !(patching[1] > 0.0f && patching[1] < 1.0e6f)) {
            return;
        }
        // The pyramid is half as high as wide, and the step across is one square of it.
        const float rows = steps[1] * 0.5f / steps[0];
        const bool change = rows > 1.5f;
        // (Told again when the picture's shape changes: the menu's picture comes before the world's.)
        static std::atomic<float> s_told_step{ 0.0f };
        static std::atomic<int> s_told_lines{ 0 };
        if (s_told_step.exchange(steps[1], std::memory_order_relaxed) != steps[1] && s_told_lines.fetch_add(1, std::memory_order_relaxed) < 8) {
            spdlog::info("[SceneTwin] the depth pyramid's gap filling: the game's step looks 1/{:.1f} across and 1/{:.1f} up and down for gaps, {:.1f} rows of the pyramid "
                         "(threshold {:.1f}, within {:.0f}): {}",
                         1.0f / steps[0], 1.0f / steps[1], rows, patching[0], patching[1],
                         change ? "gaps above and below are no longer filled, for both eyes (VR_CullingGapsSidewaysOnly)" : "left as the game's");
        }
        if (change) {
            s_gap_steps_changed.fetch_add(1, std::memory_order_relaxed);
            const float none = 0.0f;
            memcpy((uint8_t*)data + 820, &none, sizeof(none));
        }
    }

    void store_written(Track& t, ID3D11Resource* resource, const void* data, uint32_t size) {
        if (s_uses_left.load(std::memory_order_relaxed) > 0) {
            std::scoped_lock _{ s_uses_mtx };
            s_written_any[(uintptr_t)resource] = std::vector<uint8_t>((const uint8_t*)data, (const uint8_t*)data + size);
        }
        const uint32_t serial = size != k_pass_size ? buffer_serial(resource) : 0;
        if (size != k_pass_size && size <= 16384) {
            std::scoped_lock _{ s_latest_mtx };
            auto& latest = s_latest[(uintptr_t)resource];
            latest.serial = serial;
            latest.bytes.assign((const uint8_t*)data, (const uint8_t*)data + size);
        }
        auto& shadow = shadow_of(t);
        if (size != k_pass_size) {
            shadow.written_serial[resource] = serial;
            shadow.written_list[resource] = shadow.list_number;
        }
        if (size == k_pass_size) {
            ++shadow.pass_writes;
            if (std::find(shadow.written_now.begin(), shadow.written_now.end(), resource) == shadow.written_now.end()) {
                shadow.written_now.push_back(resource);
            }
        }
        shadow.written[resource].assign((const uint8_t*)data, (const uint8_t*)data + size);
    }

    // ---- the short path for the solid world's geometry (mode SOLID) ---------------------------------
    // The other eye's version of the camera block `original` for the list being recorded; nullptr
    // to leave the block as it is. The block stays the same for many steps: it is changed once.
    ID3D11Buffer* lean_pass(ID3D11DeviceContext* context, Track& t, ID3D11Buffer* original) {
        auto& shadow = shadow_of(t);
        if (t.lean_pass_orig == original && t.lean_pass_version == shadow.pass_writes) {
            if (!t.lean_pass_ok) {
                return nullptr;
            }
            const auto found = shadow.pass_twins.find(original);
            return found != shadow.pass_twins.end() ? found->second.Get() : nullptr;
        }
        t.lean_pass_orig = original;
        t.lean_pass_version = shadow.pass_writes;
        t.lean_pass_ok = false;
        const auto it = shadow.written.find(original);
        if (it == shadow.written.end() || it->second.size() != k_pass_size) {
            return nullptr;
        }
        uint8_t changed[k_pass_size];
        if (!patch_pass(it->second.data(), changed)) {
            return nullptr;
        }
        if (!t.have_shift) {
            t.have_shift = block_shift(it->second.data(), t.shift);
        }
        if (!t.have_move) {
            block_move(it->second.data(), t);
        }
        auto& twin = shadow.pass_twins[original];
        if (twin != nullptr) {
            // (26 Dec) The copy on file may have been made for another buffer that had this
            // address before (patched_other keeps its copies in the same place, and they are of
            // the buffer's own size): a smaller one would be written past its end below.
            D3D11_BUFFER_DESC have{};
            twin->GetDesc(&have);
            if (have.ByteWidth != k_pass_size) {
                twin.Reset();
            }
        }
        if (twin == nullptr) {
            ComPtr<ID3D11Device> device{};
            original->GetDevice(&device);
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = k_pass_size;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(counted_copy(device->CreateBuffer(&d, nullptr, &twin), d.ByteWidth))) {
                return nullptr;
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(twin.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return nullptr;
        }
        memcpy(mapped.pData, changed, k_pass_size);
        context->Unmap(twin.Get(), 0);
        ++s_patched;
        t.lean_pass_ok = true;
        return twin.Get();
    }

    // The same for a per-object buffer in which the shader has eye-dependent values (see
    // shaderlist::CameraOps): written afresh for every step, so changed for every step.
    ID3D11Buffer* lean_other(ID3D11DeviceContext* context, Track& t, ID3D11Buffer* original, const shaderlist::CameraOps& ops, unsigned slot) {
        want_buffer(original); // from now on what the game writes into it is kept
        if (!t.have_move) {
            float unused = 0.0f;
            list_shift(t, unused);
            if (!t.have_move && !borrow_move(t)) {
                return nullptr;
            }
        }
        auto& shadow = shadow_of(t);
        const auto it = shadow.written.find(original);
        static thread_local std::vector<uint8_t> t_from_elsewhere{};
        const std::vector<uint8_t>* found = (it != shadow.written.end() && !it->second.empty() && written_is_own(shadow, original)) ? &it->second : nullptr;
        if (found == nullptr && latest_written(original, t_from_elsewhere)) {
            found = &t_from_elsewhere;
        }
        if (found == nullptr || found->size() > 16384) {
            return nullptr;
        }
        const auto& bytes = *found;
        auto& twin = shadow.pass_twins[original];
        const UINT wanted_size = (UINT)((bytes.size() + 15) & ~(size_t)15);
        D3D11_BUFFER_DESC have{};
        if (twin != nullptr) {
            twin->GetDesc(&have);
        }
        if (twin == nullptr || have.ByteWidth != wanted_size) {
            ComPtr<ID3D11Device> device{};
            original->GetDevice(&device);
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = wanted_size;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            twin.Reset();
            if (FAILED(counted_copy(device->CreateBuffer(&d, nullptr, &twin), d.ByteWidth))) {
                return nullptr;
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(twin.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return nullptr;
        }
        auto* out = (uint8_t*)mapped.pData;
        memcpy(out, bytes.data(), bytes.size());
        for (uint32_t k = 0; k < ops.count; ++k) {
            const auto& op = ops.ops[k];
            if (op.slot != slot) {
                continue;
            }
            // Previous-frame members: the other way when the eyes change places every frame (the
            // previous picture was the other eye's); the same way when the game draws the same
            // eye every frame (the added eye's previous picture is its own). Until 29 Nov these
            // went the other way in both cases: screen-space reflections (prevWorldToProj) looked
            // two eye-distances aside for last frame's picture in the added eye.
            const float way = (op.previous != 0 && !s_fixed_eye.load(std::memory_order_relaxed)) ? -1.0f : 1.0f;
            float m[16];
            if (op.kind == shaderlist::PYRAMID_POSITION && !s_cull_own.load(std::memory_order_relaxed)) {
                continue;
            }
            if (op.kind == shaderlist::POSITION || op.kind == shaderlist::PYRAMID_POSITION) {
                if (op.offset + 12 > bytes.size()) {
                    continue;
                }
                memcpy(m, bytes.data() + op.offset, 12);
                for (int r = 0; r < 3; ++r) {
                    m[r] += way * t.move_world[r];
                }
                memcpy(out + op.offset, m, 12);
                s_pyramid_places.fetch_add(op.kind == shaderlist::PYRAMID_POSITION ? 1 : 0, std::memory_order_relaxed);
                continue;
            }
            if (op.kind == shaderlist::VIEW_PLANES) {
                move_planes(bytes.data(), out, bytes.size(), op, t, way);
                continue;
            }
            if (op.kind == shaderlist::VIEW_POINTS) {
                move_points(bytes.data(), out, bytes.size(), op, t, way);
                continue;
            }
            if (op.offset + 64 > bytes.size()) {
                continue;
            }
            memcpy(m, bytes.data() + op.offset, 64);
            if (op.kind == shaderlist::TO_WORLD) {
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        m[r * 4 + c] += way * t.move_world[r] * m[3 * 4 + c];
                    }
                }
            } else if (op.kind == shaderlist::FROM_WORLD) {
                for (int r = 0; r < 4; ++r) {
                    m[r * 4 + 3] -= way * (m[r * 4 + 0] * t.move_world[0] + m[r * 4 + 1] * t.move_world[1] + m[r * 4 + 2] * t.move_world[2]);
                }
            } else if (op.kind == shaderlist::OBJECT_TO_CLIP) {
                for (int r = 0; r < 4; ++r) {
                    m[r * 4 + 3] -= way * (t.move_proj[r * 4 + 0] * t.move_view[0] + t.move_proj[r * 4 + 1] * t.move_view[1] + t.move_proj[r * 4 + 2] * t.move_view[2]);
                }
            } else {
                continue;
            }
            memcpy(out + op.offset, m, 64);
        }
        context->Unmap(twin.Get(), 0);
        ++s_patched_other;
        return twin.Get();
    }

    // One stage of a SOLID step: give it the other eye's camera, remembering what to put back.
    // Returns false if the stage uses the camera block and it could not be changed.
    bool lean_stage(ID3D11DeviceContext* context, Track& t, int stage) {
        auto shader = stage_shader(context, stage);
        if (shader == nullptr) {
            return true;
        }
        auto& known = t.lean[stage];
        if (known.shader != shader) {
            known.shader = shader;
            shaderlist::Use use{};
            const bool listed = shaderlist::use_of(shader.Get(), use);
            known.uses_pass = !listed || ((use.constants >> 2) & 1) != 0;
            known.have_ops = shaderlist::camera_ops_of(shader.Get(), known.ops);
        }
        const Stage& f = k_stage[stage];
        bool ok = true;
        if (known.uses_pass && t.restore_count < 24) {
            ID3D11Buffer* block = nullptr;
            (context->*f.get_cb)(2, 1, &block);
            if (block != nullptr) {
                if (auto* twin = lean_pass(context, t, block)) {
                    (context->*f.set_cb)(2, 1, &twin);
                    t.restore[t.restore_count++] = { (uint8_t)stage, 2, block };
                } else {
                    block->Release();
                    ok = false;
                }
            }
        }
        if (known.have_ops) {
            unsigned done = 1u << 2;
            for (uint32_t k = 0; k < known.ops.count && t.restore_count < 24; ++k) {
                const unsigned slot = known.ops.ops[k].slot;
                if (slot >= 14 || (done & (1u << slot)) != 0) {
                    continue;
                }
                done |= 1u << slot;
                ID3D11Buffer* buffer = nullptr;
                (context->*f.get_cb)(slot, 1, &buffer);
                if (buffer == nullptr) {
                    continue;
                }
                if (auto* twin = lean_other(context, t, buffer, known.ops, slot)) {
                    (context->*f.set_cb)(slot, 1, &twin);
                    t.restore[t.restore_count++] = { (uint8_t)stage, (uint8_t)slot, buffer };
                } else {
                    buffer->Release();
                    ++s_solid_no_object; // what the game last wrote into this per-object buffer is not known here
                }
            }
        }
        return ok;
    }

    // Is what the game writes into a constant buffer of this size wanted? Everything while the
    // study record runs; camera blocks while the repeated steps get the other eye's camera.
    bool keep_written(ID3D11Resource* resource, uint32_t size) {
        if (size == 0) {
            return false;
        }
        if (s_uses_left.load(std::memory_order_relaxed) > 0) {
            return true;
        }
        return s_camera.load(std::memory_order_relaxed) && (size == k_pass_size || wanted_buffer(resource));
    }
    bool keeping_written() {
        return s_uses_left.load(std::memory_order_relaxed) > 0 || (s_camera.load(std::memory_order_relaxed) && s_enabled.load(std::memory_order_relaxed));
    }

    void capture_step(ID3D11DeviceContext* context, scenetwin::Step& s) {
        UseStep u{};
        u.seq = ++s_use_seq;
        u.compute = s.compute;
        u.context = (uintptr_t)context;
        for (int i = 0; i < 8 && u.output.empty(); ++i) {
            if (s.rt_link[i] != nullptr) {
                u.output = s.rt_link[i]->holder->what;
            } else if (s.uav_link[i] != nullptr) {
                u.output = s.uav_link[i]->holder->what;
            }
        }
        const auto describe = [](ID3D11Resource* resource) {
            // A twin's number, or what the original is (pictures only; small ones left out).
            std::string text{};
            if (resource == nullptr) {
                return text;
            }
            if (auto* h = get_holder(resource)) {
                text = "t" + std::to_string(h->number);
                h->Release();
                return text;
            }
            D3D11_RESOURCE_DIMENSION dim{};
            resource->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                D3D11_TEXTURE2D_DESC d{};
                static_cast<ID3D11Texture2D*>(resource)->GetDesc(&d);
                if (d.Width >= 200) {
                    char one[96]{};
                    snprintf(one, sizeof(one), "ORIGINAL(%ux%u,x%u,fmt%d,%s)", d.Width, d.Height, d.SampleDesc.Count, (int)d.Format,
                             (d.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) != 0 ? "drawn-into" : "fixed");
                    text = one;
                }
            }
            return text;
        };
        const auto of_view = [&](ID3D11View* view) {
            ComPtr<ID3D11Resource> resource{};
            if (view != nullptr) {
                view->GetResource(&resource);
            }
            return describe(resource.Get());
        };
        for (int i = 0; i < 8; ++i) {
            if (s.rt_link[i] != nullptr) {
                u.io += " out" + std::to_string(i) + "=t" + std::to_string(s.rt_link[i]->holder->number);
            }
            if (s.uav_link[i] != nullptr) {
                u.io += " uav" + std::to_string(i) + "=t" + std::to_string(s.uav_link[i]->holder->number);
            }
        }
        if (s.ds_link != nullptr) {
            u.io += " depth=t" + std::to_string(s.ds_link->holder->number);
        } else if (s.dsv != nullptr) {
            const auto text = of_view(s.dsv);
            u.io += " depth=" + (text.empty() ? std::string{ "ORIGINAL(small)" } : text);
        }
        if (!s.compute) {
            // Where on the picture the step draws and how it treats depth (added 29 Nov to tell the
            // markers from the rest of the HUD: all of the HUD's steps share one camera).
            char text[256];
            D3D11_VIEWPORT vp[4]{};
            UINT count = 4;
            context->RSGetViewports(&count, vp);
            if (count > 0) {
                snprintf(text, sizeof(text), " vp=%.1f,%.1f,%.1f,%.1f,%.3f,%.3f", vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height, vp[0].MinDepth, vp[0].MaxDepth);
                u.io += text;
            }
            ComPtr<ID3D11RasterizerState> rs{};
            context->RSGetState(&rs);
            D3D11_RASTERIZER_DESC rd{};
            if (rs != nullptr) {
                rs->GetDesc(&rd);
            }
            D3D11_RECT sc[4]{};
            count = 4;
            context->RSGetScissorRects(&count, sc);
            snprintf(text, sizeof(text), " scissor=%s:%ld,%ld,%ld,%ld", rs != nullptr && rd.ScissorEnable ? "on" : "off", count > 0 ? sc[0].left : 0, count > 0 ? sc[0].top : 0,
                     count > 0 ? sc[0].right : 0, count > 0 ? sc[0].bottom : 0);
            u.io += text;
            ComPtr<ID3D11DepthStencilState> ds{};
            UINT ref = 0;
            context->OMGetDepthStencilState(&ds, &ref);
            if (ds != nullptr) {
                D3D11_DEPTH_STENCIL_DESC dd{};
                ds->GetDesc(&dd);
                snprintf(text, sizeof(text), " ds=test%d/write%d/func%d/stencil%d", (int)dd.DepthEnable, (int)dd.DepthWriteMask, (int)dd.DepthFunc, (int)dd.StencilEnable);
                u.io += text;
            } else {
                u.io += " ds=default";
            }
            ComPtr<ID3D11BlendState> bs{};
            float factor[4]{};
            UINT mask = 0;
            context->OMGetBlendState(&bs, factor, &mask);
            if (bs != nullptr) {
                D3D11_BLEND_DESC bd{};
                bs->GetDesc(&bd);
                const auto& b = bd.RenderTarget[0];
                snprintf(text, sizeof(text), " blend=%d:%d>%d,%d>%d,mask%x", (int)b.BlendEnable, (int)b.SrcBlend, (int)b.DestBlend, (int)b.SrcBlendAlpha, (int)b.DestBlendAlpha,
                         (unsigned)b.RenderTargetWriteMask);
                u.io += text;
            }
        }
        const auto inputs = [&](int st, const char* name) {
            if (!s.use[st].bound) {
                return;
            }
            ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
            (context->*k_stage[st].get_srv)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);
            for (unsigned i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
                if (views[i] == nullptr) {
                    continue;
                }
                if (input_used(s.use[st], i)) {
                    const auto text = of_view(views[i]);
                    if (!text.empty()) {
                        u.io += std::string{ " " } + name + std::to_string(i) + "=" + text;
                    }
                }
                views[i]->Release();
            }
            if (s.use[st].have_ops) {
                u.io += std::string{ " " } + name + "-eye-values=" + std::to_string(s.use[st].ops.count);
            }
        };
        if (!s.compute) {
            inputs(ST_VS, "vs");
            inputs(ST_PS, "ps");
        } else {
            inputs(ST_CS, "cs");
        }
        auto& shadow = shadow_of(*s.track);
        if (!s.compute && s.rt_link[0] != nullptr && s_hud_colour_raw.load(std::memory_order_relaxed) != nullptr) {
            // A step that draws into the HUD's picture: its vertex buffers, as the game last wrote
            // them (contents go into the record's .bin under the number given here).
            ComPtr<ID3D11Resource> target{};
            static_cast<ID3D11RenderTargetView*>(s.rt_link[0]->twin.Get())->GetResource(&target);
            if (target.Get() == s_hud_colour_raw.load(std::memory_order_relaxed)) {
                ID3D11Buffer* vbs[2]{};
                UINT strides[2]{}, offsets[2]{};
                context->IAGetVertexBuffers(0, 2, vbs, strides, offsets);
                for (int i = 0; i < 2; ++i) {
                    if (vbs[i] == nullptr) {
                        continue;
                    }
                    D3D11_BUFFER_DESC d{};
                    vbs[i]->GetDesc(&d);
                    std::vector<uint8_t> bytes{};
                    if (const auto it = shadow.written.find(vbs[i]); it != shadow.written.end()) {
                        bytes = it->second;
                    } else {
                        std::scoped_lock _{ s_uses_mtx };
                        if (const auto it2 = s_written_any.find((uintptr_t)vbs[i]); it2 != s_written_any.end()) {
                            bytes = it2->second;
                        }
                    }
                    uint64_t content = 0;
                    if (!bytes.empty()) {
                        content = fnv1a(bytes.data(), bytes.size());
                        std::scoped_lock _{ s_uses_mtx };
                        s_contents.emplace(content, std::move(bytes));
                    }
                    char text[160];
                    snprintf(text, sizeof(text), " vb%d=%016llx:stride%u:offset%u:size%u:usage%d", i, (unsigned long long)content, strides[i], offsets[i], d.ByteWidth, (int)d.Usage);
                    u.io += text;
                    vbs[i]->Release();
                }
                u.io += " hud-step";
            }
        }
        const auto stage = [&](int st, ID3D11DeviceChild* shader) {
            u.shader[st] = shaderlist::hash_of(shader);
            ID3D11Buffer* buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
            (context->*k_stage[st].get_cb)(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, buffers);
            for (unsigned i = 0; i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; ++i) {
                if (buffers[i] == nullptr) {
                    continue;
                }
                D3D11_BUFFER_DESC d{};
                buffers[i]->GetDesc(&d);
                UseCb c{ (uint8_t)st, (uint8_t)i, 0, (uintptr_t)buffers[i], d.ByteWidth, 0 };
                std::vector<uint8_t> bytes{};
                if (const auto it = shadow.written.find(buffers[i]); it != shadow.written.end()) {
                    bytes = it->second;
                    c.source = 1;
                } else {
                    std::scoped_lock _{ s_uses_mtx };
                    if (const auto it2 = s_written_any.find((uintptr_t)buffers[i]); it2 != s_written_any.end()) {
                        bytes = it2->second;
                        c.source = 2;
                    }
                }
                if (!bytes.empty()) {
                    c.content = fnv1a(bytes.data(), bytes.size());
                    std::scoped_lock _{ s_uses_mtx };
                    s_contents.emplace(c.content, std::move(bytes));
                }
                u.cbs.push_back(c);
                buffers[i]->Release();
            }
        };
        if (s.compute) {
            ComPtr<ID3D11ComputeShader> shader{};
            context->CSGetShader(&shader, nullptr, nullptr);
            stage(ST_CS, shader.Get());
        } else {
            ComPtr<ID3D11VertexShader> vs{};
            context->VSGetShader(&vs, nullptr, nullptr);
            stage(ST_VS, vs.Get());
            ComPtr<ID3D11PixelShader> ps{};
            context->PSGetShader(&ps, nullptr, nullptr);
            stage(ST_PS, ps.Get());
            ComPtr<ID3D11GeometryShader> gs{};
            context->GSGetShader(&gs, nullptr, nullptr);
            if (gs != nullptr) {
                stage(ST_GS, gs.Get());
            }
            ComPtr<ID3D11HullShader> hs{};
            context->HSGetShader(&hs, nullptr, nullptr);
            if (hs != nullptr) {
                stage(ST_HS, hs.Get());
                ComPtr<ID3D11DomainShader> ds{};
                context->DSGetShader(&ds, nullptr, nullptr);
                stage(ST_DS, ds.Get());
            }
        }
        std::scoped_lock _{ s_uses_mtx };
        if (s_uses.size() < 8000) {
            s_uses.push_back(std::move(u));
        }
    }

    void write_uses() {
        std::vector<UseStep> steps{};
        std::unordered_map<uint64_t, std::vector<uint8_t>> contents{};
        std::map<uint32_t, std::string> cameras{};
        {
            std::scoped_lock _{ s_uses_mtx };
            steps.swap(s_uses);
            contents.swap(s_contents);
            cameras.swap(s_camera_lines);
            s_written_any.clear();
        }
        const auto dir = capture_dir();
        number_saves_on();
        const int set = s_uses_set = std::max(s_uses_set, s_compare_set) + 1; // (written before its comparison)
        wchar_t name[64]{};
        swprintf(name, 64, L"\\twin_uses_%d.txt", set);
        FILE* f = _wfopen((dir + name).c_str(), L"wb");
        if (f == nullptr) {
            std::scoped_lock _{ s_text_mtx };
            s_uses_text = "could not write the file";
            return;
        }
        fprintf(f, "# %s\n", shaderlist::summary().c_str());
        fprintf(f, "# screen %u x %u, scene drawn at %u x %u\n", s_screen_w.load(), s_screen_h.load(), s_scene_w.load(), s_scene_h.load());
        for (const auto& [frame, line] : cameras) {
            fprintf(f, "%s\n", line.c_str());
        }
        static const char* k_stage_names[6]{ "vs", "ps", "gs", "hs", "ds", "cs" };
        for (const auto& u : steps) {
            fprintf(f, "step %u %s ctx %llx", u.seq, u.compute ? "compute" : "draw", (unsigned long long)u.context);
            for (int st = 0; st < 6; ++st) {
                if (u.shader[st] != 0) {
                    fprintf(f, " %s %016llx", k_stage_names[st], (unsigned long long)u.shader[st]);
                }
            }
            fprintf(f, " out %s\n", u.output.c_str());
            if (!u.io.empty()) {
                fprintf(f, "  io%s\n", u.io.c_str());
            }
            for (const auto& c : u.cbs) {
                fprintf(f, "  cb %s %u buf %llx size %u content %016llx src %u\n", k_stage_names[c.stage], c.slot, (unsigned long long)c.buffer, c.size,
                        (unsigned long long)c.content, c.source);
            }
        }
        fclose(f);
        swprintf(name, 64, L"\\twin_uses_%d.bin", set);
        if (FILE* b = _wfopen((dir + name).c_str(), L"wb")) {
            for (const auto& [hash, bytes] : contents) {
                const uint32_t size = (uint32_t)bytes.size();
                fwrite(&hash, sizeof(hash), 1, b);
                fwrite(&size, sizeof(size), 1, b);
                fwrite(bytes.data(), 1, bytes.size(), b);
            }
            fclose(b);
        }
        char text[200]{};
        snprintf(text, sizeof(text), "wrote %zu steps and %zu different constant-buffer contents as vr_capture\\twin_uses_%d.*", steps.size(), contents.size(),
                 set);
        {
            std::scoped_lock _{ s_text_mtx };
            s_uses_text = text;
        }
        spdlog::info("[SceneTwin] {}; {}", text, shaderlist::summary());
    }
}

void scenetwin::request_uses() {
    s_uses_armed = true;
    std::scoped_lock _{ s_text_mtx };
    s_uses_text = "recording";
}

std::string scenetwin::uses_status() {
    std::scoped_lock _{ s_text_mtx };
    return s_uses_text;
}

bool scenetwin::wants_cameras() {
    return s_uses_left.load(std::memory_order_relaxed) > 0;
}

void scenetwin::note_camera(unsigned frame, const std::string& line) {
    std::scoped_lock _{ s_uses_mtx };
    s_camera_lines[frame] = line;
}

// ---- a view that is not centred ------------------------------------------------------------------
// With the rows at the top that no eye is shown left out (VR_TrimRows) the picture reaches less far up
// than down. The projection matrix says so, and nearly everything the game does follows the matrix; but
// a few steps are given numbers made from the camera's angle and shape alone, as if straight ahead
// were the middle of the picture (shaderlist's k_centred). Seen 30 Dec: no haze over the distance (the
// fog was worked out for places a fifth of the picture's half height too high) and straight cuts
// through the clouds (last frame's clouds were fetched from that far off, every frame anew).
// The numbers are put right in what the game writes, just before it hands the buffer over, so both
// eyes get them right. A place in the picture is (across, down from up) x distance; with
// lean = (up - down) / (up + down) the middle of the picture is `lean` half heights above straight
// ahead, so what a matrix does with the distance grows by `lean` times what it does with the height.
// Every number is looked at first: only one that is the main view's, centred, is changed.
namespace {
    std::atomic<float> s_reach[3]{};
    std::atomic<bool> s_leaning{ false };
    std::atomic<uint32_t> s_centred_told[4]{}, s_centred_refused_told{ 0 };
    void write_again(ID3D11DeviceContext* context, Track& t, ID3D11Buffer* buffer);
    const GUID k_centred_buffer_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x10 } };
    // What is known of a buffer: which places in it, of which kind. (The game may use one buffer for
    // several steps in turn: the places of all of them are kept.)
    struct CentredBuffer {
        uint32_t count{ 0 };
        struct {
            uint16_t offset;
            uint16_t kind;
        } at[6]{};
    };

    // Called before a compute step (and one kind of drawing step, below), WITHOUT the mod's guard: marks the buffers it is given. The game
    // takes these buffers from a store it shares among many steps, so again and again a step gets
    // one it was never seen with, written before it was marked. Such a buffer is written once more
    // here, with the same bytes, as if by the game: the write goes through the hooks like the
    // game's own, is put right on the way, and reaches the other eye's list too. (Without it that one
    // frame had the centred numbers: 30 Dec, "clouds have been occasionally flickering", last
    // frame's clouds fetched from 178 rows off for a single frame.)
    std::atomic<uint32_t> s_centred_steps{ 0 }, s_centred_done{ 0 }, s_centred_late{ 0 }, s_centred_missed{ 0 }, s_centred_missed_told{ 0 };
    std::atomic<uint64_t> s_haze_seen{ 0 }; // when the haze under water was last worked out (GetTickCount64)
    void note_centred(ID3D11DeviceContext* context, Track& t, bool drawing) {
        ComPtr<ID3D11DeviceChild> shader = stage_shader(context, drawing ? ST_VS : ST_CS);
        shaderlist::CentredPlaces places{};
        if (shader == nullptr || !shaderlist::centred_places_of(shader.Get(), places)) {
            return;
        }
        if (drawing) {
            static std::atomic<int> s_told{ 0 };
            if (s_told.fetch_add(1, std::memory_order_relaxed) == 0) {
                spdlog::info("[SceneTwin] a view that is not centred: the grid drawn into the distances under water is put right too");
            }
        } else if (places.haze != 0) {
            s_haze_seen.store(GetTickCount64(), std::memory_order_relaxed);
        }
        s_centred_steps.fetch_add(1, std::memory_order_relaxed);
        for (uint32_t i = 0; i < places.count; ++i) {
            ComPtr<ID3D11Buffer> buffer{};
            if (drawing) {
                context->VSGetConstantBuffers(places.at[i].slot, 1, &buffer);
            } else {
                context->CSGetConstantBuffers(places.at[i].slot, 1, &buffer);
            }
            if (buffer == nullptr) {
                continue;
            }
            want_buffer(buffer.Get());
            CentredBuffer known{};
            UINT size = sizeof(known);
            if (FAILED(buffer->GetPrivateData(k_centred_buffer_guid, &size, &known)) || size != sizeof(known)) {
                known = {};
            }
            bool have = false;
            for (uint32_t k = 0; k < known.count; ++k) {
                have = have || (known.at[k].offset == places.at[i].offset && known.at[k].kind == places.at[i].kind);
            }
            if (!have && known.count < std::size(known.at)) {
                // (All the places this step reads in it at once: it is written again only once.)
                for (uint32_t j = i; j < places.count; ++j) {
                    bool listed = places.at[j].slot != places.at[i].slot;
                    for (uint32_t k = 0; k < known.count; ++k) {
                        listed = listed || (known.at[k].offset == places.at[j].offset && known.at[k].kind == places.at[j].kind);
                    }
                    if (!listed && known.count < std::size(known.at)) {
                        known.at[known.count++] = { places.at[j].offset, places.at[j].kind };
                    }
                }
                buffer->SetPrivateData(k_centred_buffer_guid, sizeof(known), &known);
                write_again(context, t, buffer.Get());
            }
        }
    }

    // Before a drawing step. Under water the game first draws a grid of 64 x 64 cells into the distances:
    // how far one can see there (last frame's haze says). What lies beyond is not drawn, and the pixel
    // takes the grid's distance, so the haze is laid over it as far as that. Placed with the centred
    // matrix, the grid sat 222 rows too high (31 Dec, at 100%): over the edge of every near rock, the
    // rock's own cells, a few metres deep, stood in open water: the author's dark steps.
    // (Asked for every object drawn, so only while there is haze under water, and by the shader's address.)
    void note_centred_drawing(ID3D11DeviceContext* context, Track& t) {
        if (GetTickCount64() - s_haze_seen.load(std::memory_order_relaxed) > 500) {
            return;
        }
        ID3D11VertexShader* vs = nullptr;
        context->VSGetShader(&vs, nullptr, nullptr);
        if (vs == nullptr) {
            return;
        }
        const bool maybe = shaderlist::maybe_centred_vertex(vs);
        vs->Release();
        if (maybe) {
            note_centred(context, t, true);
        }
    }

    // One value: true if it was the main view's, centred, and has been changed.
    bool lean_value(uint8_t* at, uint32_t kind, float side, float up, float down) {
        const float half = 0.5f * (up + down), lean = (up - down) / (up + down);
        const auto near_to = [](float v, float wanted) { return std::fabs(v - wanted) < 0.004f * std::fabs(wanted); };
        float m[16];
        if (kind == shaderlist::TILES) {
            memcpy(m, at, 16);
            if (!near_to(m[0], -side) || !near_to(m[1], -half) || !(m[2] > 0.0f) || !(m[3] > 0.0f)) {
                return false;
            }
            m[1] = -up;
            memcpy(at, m, 16);
            return true;
        }
        memcpy(m, at, 64);
        if (kind == shaderlist::VIEW_MATRIX) {
            const auto along = [&m](int a, int b) { return m[a] * m[b] + m[4 + a] * m[4 + b] + m[8 + a] * m[8 + b]; };
            if (!near_to(std::sqrt(along(0, 0)), side) || !near_to(std::sqrt(along(1, 1)), half) || !near_to(std::sqrt(along(2, 2)), 1.0f) || std::fabs(along(1, 2)) > 0.01f ||
                !near_to(m[15], 1.0f)) {
                return false;
            }
        } else if (kind == shaderlist::HISTORY_MATRIX) {
            // (Its last two rows are both the distance, one of them less the near plane.)
            if (std::fabs(m[8] - m[12]) > 0.002f || std::fabs(m[9] - m[13]) > 0.002f || std::fabs(m[10] - m[14]) > 0.002f || !(m[0] > 0.5f) || !(m[5] > 0.5f) || !(m[14] > 0.5f)) {
                return false;
            }
        } else {
            return false;
        }
        for (int r = 0; r < 4; ++r) {
            m[r * 4 + 2] += lean * m[r * 4 + 1];
        }
        memcpy(at, m, 64);
        return true;
    }

    // Just before the game's Unmap: `data` is what it wrote.
    void lean_written(ID3D11Resource* resource, void* data, uint32_t bytes) {
        CentredBuffer known{};
        UINT size = sizeof(known);
        if (!wanted_buffer(resource) || FAILED(resource->GetPrivateData(k_centred_buffer_guid, &size, &known)) || size != sizeof(known)) {
            return;
        }
        const float side = s_reach[0].load(std::memory_order_relaxed), up = s_reach[1].load(std::memory_order_relaxed), down = s_reach[2].load(std::memory_order_relaxed);
        if (!(side > 0.1f) || !(up > 0.1f) || !(down > 0.1f)) {
            return;
        }
        for (uint32_t k = 0; k < known.count && k < std::size(known.at); ++k) {
            const auto& p = known.at[k];
            if ((uint32_t)p.offset + (p.kind == shaderlist::TILES ? 16u : 64u) > bytes) {
                continue;
            }
            uint8_t* at = (uint8_t*)data + p.offset;
            float was[8];
            memcpy(was, at, p.kind == shaderlist::TILES ? 16 : 32);
            const bool done = lean_value(at, p.kind, side, up, down);
            s_centred_done.fetch_add(done ? 1 : 0, std::memory_order_relaxed);
            if (done ? s_centred_told[p.kind & 3].fetch_add(1, std::memory_order_relaxed) < 4 : s_centred_refused_told.fetch_add(1, std::memory_order_relaxed) < 12) {
                float now[8];
                memcpy(now, at, p.kind == shaderlist::TILES ? 16 : 32);
                if (p.kind == shaderlist::TILES) {
                    spdlog::info("[SceneTwin] a view that is not centred: tiles beginning at ({:.4f} {:.4f}), size ({:.5f} {:.5f}), {} bytes: {} ({:.4f})", was[0], was[1], was[2], was[3],
                                 bytes, done ? "put right" : "left alone, not the main view's", now[1]);
                } else {
                    spdlog::info("[SceneTwin] a view that is not centred: {} beginning ({:.4f} {:.4f} {:.4f} {:.3f}) ({:.4f} {:.4f} {:.4f} {:.3f}), {} bytes: {} ({:.4f}, {:.4f})",
                                 p.kind == shaderlist::VIEW_MATRIX ? "a view's matrix" : "the way to last frame's picture", was[0], was[1], was[2], was[3], was[4], was[5], was[6], was[7],
                                 bytes, done ? "put right" : "left alone, not the main view's", now[2], now[6]);
                }
            }
        }
    }
}

namespace {
    void write_again(ID3D11DeviceContext* context, Track& t, ID3D11Buffer* buffer) {
        auto& shadow = shadow_of(t);
        const std::vector<uint8_t>* newest = nullptr;
        for (uint32_t k = 0; k < std::size(shadow.unasked) && newest == nullptr; ++k) {
            const auto& u = shadow.unasked[(shadow.unasked_next + (uint32_t)std::size(shadow.unasked) - 1 - k) % std::size(shadow.unasked)];
            if (u.resource == buffer && u.list == shadow.list_number && !u.bytes.empty()) {
                newest = &u.bytes;
            }
        }
        if (newest == nullptr) {
            // Wanted for something else before: then what was written is on file.
            const auto it = shadow.written.find(buffer);
            if (it != shadow.written.end() && !it->second.empty() && written_is_own(shadow, buffer)) {
                newest = &it->second;
            }
        }
        D3D11_BUFFER_DESC d{};
        buffer->GetDesc(&d);
        const std::vector<uint8_t> bytes = newest != nullptr ? *newest : std::vector<uint8_t>{}; // (a copy: the write below files it anew)
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (bytes.size() == d.ByteWidth && d.Usage == D3D11_USAGE_DYNAMIC && SUCCEEDED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData != nullptr) {
            memcpy(mapped.pData, bytes.data(), bytes.size());
            context->Unmap(buffer, 0);
            s_centred_late.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        s_centred_missed.fetch_add(1, std::memory_order_relaxed);
        if (s_centred_missed_told.fetch_add(1, std::memory_order_relaxed) < 20) {
            spdlog::info("[SceneTwin] a view that is not centred: a buffer of {} bytes (kind {}) new to its step could not be put right for this frame: {}", d.ByteWidth, (int)d.Usage,
                         bytes.empty() ? "what the game wrote is not known (written in another list)" : "it could not be written again");
        }
    }
}

void scenetwin::set_view_reach(float side, float up, float down) {
    const bool leaning = side > 0.1f && up > 0.1f && down > 0.1f && std::fabs(up - down) > 0.002f;
    s_reach[0].store(side, std::memory_order_relaxed);
    s_reach[1].store(up, std::memory_order_relaxed);
    s_reach[2].store(down, std::memory_order_relaxed);
    if (s_leaning.exchange(leaning, std::memory_order_relaxed) != leaning) {
        static std::atomic<int> s_lines{ 0 };
        if (s_lines.fetch_add(1, std::memory_order_relaxed) < 40) {
            spdlog::info("[SceneTwin] a view that is not centred: {} (to the sides {:.3f}, up {:.3f}, down {:.3f})", leaning ? "in use" : "no longer in use", side, up, down);
        }
    }
}

void scenetwin::on_map(ID3D11DeviceContext* context, ID3D11Resource* resource, const void* data) {
    if (!keeping_written() || resource == nullptr || data == nullptr || t_inside) {
        return;
    }
    const uint32_t size = constant_buffer_size(resource);
    // (While the view is not centred also the small ones nobody wants yet: see note_centred.)
    const bool unasked = s_leaning.load(std::memory_order_relaxed) && size != 0 && size <= 8192;
    if (!keep_written(resource, size) && !unasked) {
        return;
    }
    if (auto* t = track_of(context)) {
        shadow_of(*t).open.push_back({ resource, data, size });
    }
}

void scenetwin::on_unmap(ID3D11DeviceContext* context, ID3D11Resource* resource) {
    if (!keeping_written() || resource == nullptr || t_inside) {
        return;
    }
    auto* t = track_of(context);
    if (t == nullptr) {
        return;
    }
    auto& open = shadow_of(*t).open;
    for (size_t i = 0; i < open.size(); ++i) {
        if (open[i].resource == resource) {
            if (!keep_written(resource, open[i].size)) {
                auto& shadow = shadow_of(*t);
                auto& u = shadow.unasked[shadow.unasked_next];
                shadow.unasked_next = (shadow.unasked_next + 1) % (uint32_t)std::size(shadow.unasked);
                u.resource = resource;
                u.list = shadow.list_number;
                u.bytes.assign((const uint8_t*)open[i].data, (const uint8_t*)open[i].data + open[i].size);
                open.erase(open.begin() + (ptrdiff_t)i);
                return;
            }
            if (open[i].size == k_pass_size && open[i].data != nullptr && s_gaps_sideways_only.load(std::memory_order_relaxed)) {
                gaps_sideways_only(const_cast<void*>(static_cast<const void*>(open[i].data)));
            }
            if (open[i].data != nullptr && s_leaning.load(std::memory_order_relaxed)) {
                lean_written(resource, const_cast<void*>(static_cast<const void*>(open[i].data)), open[i].size);
            }
            store_written(*t, resource, open[i].data, open[i].size);
            open.erase(open.begin() + (ptrdiff_t)i);
            return;
        }
    }
}

void scenetwin::on_update(ID3D11DeviceContext* context, ID3D11Resource* resource, const void* data) {
    if (!keeping_written() || resource == nullptr || data == nullptr || t_inside) {
        return;
    }
    {
        // Only constant buffers here: they are always written whole. A vertex buffer (let through by
        // constant_buffer_size while the study record runs) may be updated in part, and `data` then
        // holds less than the buffer's size.
        D3D11_RESOURCE_DIMENSION dim{};
        resource->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) {
            return;
        }
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
        if ((d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) == 0) {
            return;
        }
    }
    const uint32_t size = constant_buffer_size(resource);
    if (!keep_written(resource, size)) {
        return;
    }
    if (auto* t = track_of(context)) {
        store_written(*t, resource, data, size);
    }
}

// ---- menu / present thread ---------------------------------------------------------------------
void scenetwin::set_enabled(bool on) {
    if (on && !s_enabled.load()) {
        ++s_generation; // twins left over from an earlier run are out of date
        spdlog::info("[SceneTwin] switched on ({})", s_selective.load() ? "only the steps that have to do with the view" : "every step");
    } else if (!on && s_enabled.load()) {
        spdlog::info("[SceneTwin] switched off");
    }
    s_enabled = on;
}

bool scenetwin::enabled() {
    return s_enabled.load(std::memory_order_relaxed);
}

void scenetwin::set_selective(bool on) {
    if (on != s_selective.load()) {
        spdlog::info("[SceneTwin] repeating {}", on ? "only the steps that have to do with the view" : "every step");
    }
    s_selective = on;
}

bool scenetwin::selective() {
    return s_selective.load();
}

void scenetwin::set_camera(bool on) {
    if (on != s_camera.load()) {
        spdlog::info("[SceneTwin] the repeated steps get {}", on ? "the other eye's camera" : "the same camera as the first pass");
    }
    s_camera = on;
}

bool scenetwin::camera() {
    return s_camera.load();
}

void scenetwin::set_stereo(bool on) {
    if (on != s_stereo.load()) {
        spdlog::info("[SceneTwin] the solid world is {}", on ? "drawn once for each eye" : "shared by both passes");
        ++s_generation; // every twin is brought up to date afresh
    }
    if (on) {
        s_camera = true;
        s_records_wanted = 3;
    }
    s_stereo = on;
}

bool scenetwin::stereo() {
    return s_stereo.load();
}

void scenetwin::set_fixed_eye(bool on) {
    s_fixed_eye.store(on, std::memory_order_relaxed);
}

void scenetwin::set_ui_depth(bool on) {
    s_ui_depth.store(on, std::memory_order_relaxed);
}

bool scenetwin::ui_depth() {
    return s_ui_depth.load(std::memory_order_relaxed) && stereo_active();
}

void scenetwin::set_ui_shift(int pixels) {
    s_ui_shift.store(pixels, std::memory_order_relaxed);
}

void scenetwin::set_ui_markers_far(bool on) {
    s_ui_markers_far.store(on, std::memory_order_relaxed);
}

void scenetwin::set_ui_markers_painted(bool on) {
    if (s_ui_markers_painted.exchange(on, std::memory_order_relaxed) != on) {
        spdlog::info("[SceneTwin] the object markers: {}", on ? "on whatever they cover" : "not on what they cover (far away, or where the game puts them)");
    }
}

void scenetwin::set_scene_bars_off(bool on) {
    s_bars_off.store(on, std::memory_order_relaxed);
}

bool scenetwin::scene_bar(ID3D11DeviceContext* context) {
    if (!s_bars_off.load(std::memory_order_relaxed) || t_inside || !s_enabled.load(std::memory_order_relaxed) ||
        context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        return false;
    }
    if (s_game_draws.load(std::memory_order_relaxed) < 256) {
        // A frame in which the game has drawn next to nothing: a video it plays, in the few frames
        // before the flat screen takes it. The bars stay, or the last frame of the world would
        // stand above and below the video.
        return false;
    }
    Guard guard{};
    // Straight onto the finished picture, and onto nothing else: no second picture, no depth.
    ComPtr<ID3D11RenderTargetView> rtv[2]{};
    ComPtr<ID3D11DepthStencilView> dsv{};
    context->OMGetRenderTargets(2, rtv[0].GetAddressOf(), &dsv);
    if (rtv[0] == nullptr || rtv[1] != nullptr || dsv != nullptr) {
        return false;
    }
    ComPtr<ID3D11Resource> resource{};
    rtv[0]->GetResource(&resource);
    if (resource == nullptr || resource.Get() != s_finished_raw.load(std::memory_order_relaxed)) {
        return false;
    }
    // Opaque (a fade would blend).
    ComPtr<ID3D11BlendState> blend{};
    float factor[4]{};
    UINT mask = 0;
    context->OMGetBlendState(&blend, factor, &mask);
    if (blend != nullptr) {
        D3D11_BLEND_DESC bd{};
        blend->GetDesc(&bd);
        if (bd.RenderTarget[0].BlendEnable) {
            return false;
        }
    }
    const uint64_t shader = shaderlist::hash_of(stage_shader(context, ST_PS).Get());
    if (shader != k_bar_shader) {
        // Another plain opaque rectangle onto the finished picture: drawn as it is, and named once,
        // so that a game update that changes the bars' shader can be seen in the log.
        for (auto& seen : s_bar_others) {
            uint64_t was = seen.load(std::memory_order_relaxed);
            if (was == shader) {
                break;
            }
            if (was == 0 && seen.compare_exchange_strong(was, shader, std::memory_order_relaxed)) {
                spdlog::info("[SceneTwin] a plain opaque rectangle drawn straight onto the finished picture with pixel shader {:016x}: not known as one of the "
                             "game's black bars (those have {:016x}), drawn as it is",
                             shader, k_bar_shader);
                break;
            }
        }
        return false;
    }
    s_bars_left_out.fetch_add(1, std::memory_order_relaxed);
    // (The game draws the four of them in every frame, in play too: there they cover nothing.)
    static std::atomic<bool> s_logged{ false };
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        spdlog::info("[SceneTwin] the four rectangles the game paints last onto the finished picture (nothing in play; black bars above and below in its "
                     "in-engine scenes and dialogs) are left out from here on, in both eyes, while the eyes' pictures are shown (frame {})",
                     s_presents);
    }
    return true;
}

void scenetwin::set_scene_size(unsigned width, unsigned height) {
    if (width >= 64 && height >= 64) {
        const uint64_t now = ((uint64_t)width << 32) | height;
        const uint64_t before = s_told_scene.exchange(now, std::memory_order_relaxed);
        if (before != now) {
            // Every change goes into the log at once: if another of the game's cameras were ever
            // taken for the main one here, its size would become "the scene's" for a while.
            static std::atomic<int> s_logged{ 0 };
            if (s_logged.fetch_add(1, std::memory_order_relaxed) < 60) {
                spdlog::info("[SceneTwin] the game side says the scene is drawn at {} x {} (it said {} x {} before)", width, height, (unsigned)(before >> 32),
                             (unsigned)(before & 0xFFFFFFFFull));
            }
        }
        scenegrab::set_scene_size(width, height);
    }
}

void scenetwin::set_crop(bool ok, const float* game_eye, const float* other_eye) {
    if (ok && game_eye != nullptr && other_eye != nullptr) {
        for (int i = 0; i < 4; ++i) {
            s_crop[0][i].store(game_eye[i], std::memory_order_relaxed);
            s_crop[1][i].store(other_eye[i], std::memory_order_relaxed);
        }
        // The GAME's eye keeps its whole width: only the rows neither eye is shown are left out of
        // it. Levels 1 and 2 have the other eye use the game's eye's clouds and fog, and those are
        // worked out from the game's eye's depth: in the columns the game's eye is not shown
        // (which are the other eye's far right) that depth would be whatever the one whole frame
        // in 32 left there. (30 Nov, with level 4: "the sky flickering in the very right
        // part of the right eye". Not reproduced in the rig; this is the reasoned cause.)
        // (30 Dec: only its colour pictures may be cut there, and only if asked for: see
        // s_crop_columns. Not while the other eye's lists are held: both eyes show this picture then.)
    }
    s_crop_columns_now.store(s_crop_columns.load(std::memory_order_relaxed) && s_hold_frames.load(std::memory_order_relaxed) == 0, std::memory_order_relaxed);
    s_crop_ok.store(ok && game_eye != nullptr && other_eye != nullptr, std::memory_order_relaxed);
}

void scenetwin::set_fill_depths(bool on) {
    s_fill_depths.store(on, std::memory_order_relaxed);
}

void scenetwin::set_crop_columns(bool on) {
    if (s_crop_columns.exchange(on) != on) {
        spdlog::info("[SceneTwin] the columns the game's own eye is not shown: {}", on ? "left out of its colour pictures" : "drawn");
    }
}

bool scenetwin::crop_state(ID3D11DeviceContext* context, ID3D11RasterizerState* state) {
    if (t_inside || !s_enabled.load(std::memory_order_relaxed)) {
        return false;
    }
    auto* t = cached_track(context);
    if (t == nullptr || t->immediate) {
        return false;
    }
    t->crop_game_rs = state;
    return crop_apply(*t, context, true);
}

void scenetwin::crop_scissors(ID3D11DeviceContext* context, unsigned count, const void* rects) {
    if (t_inside || !s_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    auto* t = cached_track(context);
    if (t == nullptr || t->immediate) {
        return;
    }
    t->crop_game_rect_set = count != 0 && rects != nullptr;
    if (t->crop_game_rect_set) {
        t->crop_game_rect = *static_cast<const D3D11_RECT*>(rects);
    }
    if (t->crop_on) {
        // The game's rectangle has just replaced ours on both contexts: ours again.
        t->crop_rect_kind = -1;
        crop_apply(*t, context, false);
    }
}

void scenetwin::crop_viewport(ID3D11DeviceContext* context, unsigned count, const void* viewports) {
    if (t_inside || !s_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    auto* t = cached_track(context);
    if (t == nullptr || t->immediate) {
        return;
    }
    if (count != 0 && viewports != nullptr) {
        const auto& v = *static_cast<const D3D11_VIEWPORT*>(viewports);
        t->crop_vp[0] = v.TopLeftX;
        t->crop_vp[1] = v.TopLeftY;
        t->crop_vp[2] = v.Width;
        t->crop_vp[3] = v.Height;
    } else {
        t->crop_vp[0] = t->crop_vp[1] = t->crop_vp[2] = t->crop_vp[3] = 0.0f;
    }
    crop_apply(*t, context, false);
}

void scenetwin::crop_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth) {
    if (t_inside || !s_enabled.load(std::memory_order_relaxed) || count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        return;
    }
    auto* t = cached_track(context);
    if (t == nullptr || t->immediate) {
        return;
    }
    uint32_t w = 0, h = 0;
    bool colour = false;
    if (speedup(scenetwin::k_shown_only) && s_crop_ok.load(std::memory_order_relaxed)) {
        // Cropped: what is drawn into pictures of the scene's size (or that size halved), with a
        // depth buffer of that size or without one. Not a single 8-bit colour picture by itself:
        // the HUD's own picture and the last steps of the finished picture are like that, and the
        // HUD's is handed to the headset whole.
        unsigned colours = 0;
        ID3D11View* view = depth;
        DXGI_FORMAT first_format = DXGI_FORMAT_UNKNOWN;
        for (unsigned i = 0; targets != nullptr && i < count && i < 8; ++i) {
            if (targets[i] != nullptr) {
                if (colours == 0) {
                    D3D11_RENDER_TARGET_VIEW_DESC vd{};
                    targets[i]->GetDesc(&vd);
                    first_format = vd.Format;
                    if (view == nullptr) {
                        view = targets[i];
                    }
                }
                ++colours;
            }
        }
        const bool eight_bit = first_format == DXGI_FORMAT_R8G8B8A8_UNORM || first_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || first_format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                               first_format == DXGI_FORMAT_B8G8R8A8_UNORM || first_format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || first_format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                               first_format == DXGI_FORMAT_B8G8R8X8_UNORM || first_format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
        if (view != nullptr && !(colours == 1 && eight_bit)) {
            ComPtr<ID3D11Resource> resource{};
            view->GetResource(&resource);
            D3D11_RESOURCE_DIMENSION dim{};
            if (resource != nullptr) {
                resource->GetType(&dim);
            }
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                D3D11_TEXTURE2D_DESC d{};
                static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&d);
                if (d.ArraySize == 1 && halved_from(d.Width, d.Height, (int)s_scene_w.load(std::memory_order_relaxed), (int)s_scene_h.load(std::memory_order_relaxed))) {
                    w = d.Width;
                    h = d.Height;
                    // (Two at once are not always colour: the picture of distances is drawn as a pair.)
                    const bool distances = first_format == DXGI_FORMAT_R32_FLOAT && s_fill_depths.load(std::memory_order_relaxed);
                    colour = (colours >= 2 && !distances) || (colours == 1 && (first_format == DXGI_FORMAT_R16G16B16A16_FLOAT || first_format == DXGI_FORMAT_R11G11B10_FLOAT));
                }
            }
        }
    }
    colour = colour && s_crop_columns_now.load(std::memory_order_relaxed); // (off: nothing here differs from before)
    if (w != t->crop_w || h != t->crop_h || colour != t->crop_colour) {
        t->crop_colour = colour;
        t->crop_w = w;
        t->crop_h = h;
        t->crop_rect_kind = -1; // another size: the rectangles are worked out again
    }
    crop_apply(*t, context, false);
}

// ---- the shadow projections of lights that cast shadows, for the other eye (30 Nov) ----
// Reported: the torch's shadows were wrong in the other eye. The lighting shaders (750b94d54b1c187e and
// its like) work out a place relative to the camera (view position x viewToWorldPrecise: relative
// to where the eye is) and put it through `worldToLightPrecise[6]` of the light, out of
// PassParams_clusteredLightsEvaluate_ShadowOrCookieProjectionsBuffer: a structured buffer of 512
// entries of 612 bytes, which the game fills once a frame, on the main context, with
// Map(WRITE_DISCARD), relative to ITS eye. The other eye is one eye-distance d away, so a place x
// relative to it is x + d relative to the game's eye: each row of those matrices gets its fourth
// number raised by (its first three) . d. The other eye's camera stays its own, exactly (a first
// try told the other eye's shaders that the camera is where the game's eye is:
// right shadows, but then highlights and reflections were the game's eye's in both eyes).
// The copy is the table's TWIN: every repeated step reads a twin where there is one. The mod fills
// it here, right where the game fills the original, and it is never copied from the original.
// 1 Dec: the same for the LIGHT LIST (PassParams_clusteredLightsEvaluate_LightDataBuffer, input 67,
// always next to the table at input 68). Reported: with the table put right the torch's shadows are
// right on the ground but still off on the character's skin. The list holds each light's place,
// again relative to the game's eye; the shaders take the way from a surface to the light from it,
// and with it choose which of the light's six shadow pictures to read. Six centimetres off is
// nothing for the ground a couple of metres from the flame and a lot for a face a hand's width
// from it. Layout (read from the shaders): pairs of numbers (flags, start of the light's record)
// for light 0, 1, 2 ..., then the records; a record begins with the light's place (3 floats).
// 13 Dec: where the pairs end. Nothing in the list says how many lights there are (the shaders
// only ever look at the lights the clusters name), and the game does not clear what follows the
// last pair: it is whatever was in that memory. The records come in order (1024, 1050, 1076 ...
// in every list seen), so the pairs end at the first one whose record does not lie after the one
// before. Until then a left-over pair such as (0, 8) was taken for a light with its record at
// number 8, and "its place" moved: numbers 8 to 10, which are the fifth light's pair and the
// sixth light's flags. The game sorts the screen's tiles into classes by the kinds of lights in
// them and lights each class with a shader of its own; with two lights' kinds spoiled the other
// eye's tiles went into other classes than the game's eye's (12 Dec, a cave at night: the
// shine on the character's axe and armour gone in the right eye, on and off; in that frame the
// game's eye has 7,563 tiles in class 52 and the other eye none, 6,641 in class 50 instead).
namespace {
    std::atomic<bool> s_table_per_eye{ true };
    std::atomic<bool> s_lights_per_eye{ true };
    const GUID k_lights_guid{ 0x5e0c91a4, 0x77b2, 0x4d1e, { 0x8c, 0x13, 0x2a, 0x6f, 0x90, 0x44, 0xd1, 0x67 } };
    std::atomic<ID3D11Resource*> s_lights_known{ nullptr }; // (only ever compared with)
    std::atomic<uint32_t> s_lights_found{ 0 };
    std::atomic<uint32_t> s_lights_odd{ 0 };
    // What the mod fills for the other eye: 0 the shadow projections' table, 1 the light list.
    struct SelfFilled {
        std::atomic<ID3D11Resource*> open{ nullptr };
        // (the main context's thread only)
        const void* data{ nullptr };
        uint32_t bytes{ 0 };
        std::vector<uint8_t> copy{};
        ID3D11Resource* pending{ nullptr };
        std::atomic<uint32_t> fills{ 0 };
    };
    SelfFilled s_self[2];
    std::vector<uint32_t> s_light_starts{};
    uint32_t s_lights_most{ 0 };
    int s_lights_lines{ 0 };
    int s_lights_end_lines{ 0 };
    int s_lights_wild_lines{ 0 };
    std::atomic<uint32_t> s_lights_left_over{ 0 }; // lists whose pairs ended at a left-over pair that would have passed for a light before 13 Dec

    void fill_for_other_eye(ID3D11DeviceContext* context, ID3D11Resource* resource, int kind) {
        auto& s = s_self[kind];
        const bool wanted = kind == 0 ? s_table_per_eye.load(std::memory_order_relaxed) : s_lights_per_eye.load(std::memory_order_relaxed);
        const bool put_right = wanted && s_camera.load(std::memory_order_relaxed);
        float d[3]{};
        bool have = false;
        if (put_right) {
            std::scoped_lock _{ s_last_move_mtx };
            if (s_last_move.have && (uint32_t)(s_presents - s_last_move.present) <= 2) {
                memcpy(d, s_last_move.world, sizeof(d));
                have = true;
            }
        }
        scenetwin::Guard guard{};
        // (No copy of its own unless it is wanted; once there is one it is kept filled, with the
        // game's own values when the putting right is switched off.)
        Holder* h = put_right && have
                        ? ensure_holder(context, resource, kind == 0 ? "the mod itself: the shadow projections for the other eye" : "the mod itself: the light list for the other eye")
                        : get_holder(resource);
        if (h == nullptr) {
            return;
        }
        h->self_filled.store(true, std::memory_order_relaxed);
        uint32_t lights = 0, moved = 0;
        std::string sample{};
        if (put_right && have && kind == 0) {
            const uint32_t count = (uint32_t)(s.copy.size() / 612);
            const auto raise = [&](float* row) { row[3] += row[0] * d[0] + row[1] * d[1] + row[2] * d[2]; };
            for (uint32_t i = 0; i < count; ++i) {
                float e[153];
                memcpy(e, s.copy.data() + (size_t)i * 612, sizeof(e));
                for (int row = 0; row < 24; ++row) {
                    raise(e + row * 4);            // worldToLightPrecise[6]: 6 matrices of 4 rows
                }
                for (int row = 0; row < 4; ++row) {
                    raise(e + 129 + row * 4);      // worldToCookieOrBVPrecise (byte 516)
                }
                memcpy(s.copy.data() + (size_t)i * 612, e, sizeof(e));
            }
        } else if (put_right && have && kind == 1) {
            const uint32_t limit = (uint32_t)(s.copy.size() / 4);
            const auto word = [&](uint32_t at) { uint32_t v; memcpy(&v, s.copy.data() + (size_t)at * 4, 4); return v; };
            uint32_t lowest = limit, last = 0;
            s_light_starts.clear();
            for (uint32_t light = 0; 2 * light + 1 < lowest; ++light) {
                const uint32_t start = word(2 * light + 1);
                // (In 64 bits: a record "at 4294967295" among what the game leaves behind the last pair
                // passed "start + 3 > limit" as 2, and reading its place crashed the game: the author's
                // crash of 26 Dec 08:22, read from its dump.)
                if (start < 2 || (uint64_t)start + 3 > limit) {
                    if (start > 0xFFFFFFFCu && s_lights_wild_lines < 3) {
                        ++s_lights_wild_lines;
                        spdlog::info("[SceneTwin] the light list: pair {} (flags {:#x}) has its record at {}, far outside the list's {} numbers: the list ends there, {} lights "
                                     "(before 26 Dec this crashed the game)",
                                     light, word(2 * light), start, limit, light);
                    }
                    break;
                }
                if (light != 0 && start <= last) {
                    // Not a light: what the game left behind the last pair (see above).
                    s_lights_left_over.fetch_add(1, std::memory_order_relaxed);
                    if (s_lights_end_lines < 3) {
                        ++s_lights_end_lines;
                        spdlog::info("[SceneTwin] the light list: pair {} (flags {:#x}, record at {}) is not a light, its record does not lie after the one before (at {}): the list "
                                     "ends there, {} lights",
                                     light, word(2 * light), start, last, light);
                    }
                    break;
                }
                last = start;
                lowest = std::min(lowest, start);
                s_light_starts.push_back(start);
            }
            lights = (uint32_t)s_light_starts.size();
            const bool tell = lights > s_lights_most && s_lights_lines < 12;
            for (uint32_t i = 0; tell && i < lights && i < 4; ++i) {
                float p[3];
                memcpy(p, s.copy.data() + (size_t)s_light_starts[i] * 4, sizeof(p));
                sample += fmt::format(" [light {}: flags {:#x}, record at {}, place {:.2f} {:.2f} {:.2f}]", i, word(2 * i), s_light_starts[i], p[0], p[1], p[2]);
            }
            std::sort(s_light_starts.begin(), s_light_starts.end());
            s_light_starts.erase(std::unique(s_light_starts.begin(), s_light_starts.end()), s_light_starts.end());
            for (const uint32_t start : s_light_starts) {
                float p[3];
                memcpy(p, s.copy.data() + (size_t)start * 4, sizeof(p));
                if (!(std::fabs(p[0]) < 1.0e6f && std::fabs(p[1]) < 1.0e6f && std::fabs(p[2]) < 1.0e6f)) {
                    continue; // (not a place)
                }
                // A place x relative to the game's eye is x - d relative to the other eye.
                p[0] -= d[0];
                p[1] -= d[1];
                p[2] -= d[2];
                memcpy(s.copy.data() + (size_t)start * 4, p, sizeof(p));
                ++moved;
            }
            if (tell) {
                ++s_lights_lines;
                s_lights_most = lights;
                spdlog::info("[SceneTwin] the light list ({} numbers): {} lights, {} records moved by the eye distance for the other eye ({:.4f} {:.4f} {:.4f});{}", limit, lights, moved,
                             d[0], d[1], d[2], sample);
            }
        }
        const char* what = kind == 0 ? "the shadow projections' table" : "the light list";
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(h->twin.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData != nullptr) {
            memcpy(m.pData, s.copy.data(), s.copy.size());
            context->Unmap(h->twin.Get(), 0);
            if (s.fills.fetch_add(1, std::memory_order_relaxed) == 0) {
                spdlog::info("[SceneTwin] {} ({} bytes): the other eye has its own copy now, {} (the way to the other eye in the world: {:.4f} {:.4f} {:.4f})", what, s.copy.size(),
                             put_right && have ? "put right by the eye distance" : "with the game's own values", d[0], d[1], d[2]);
            }
        } else if (s.fills.fetch_add(1, std::memory_order_relaxed) == 0) {
            spdlog::error("[SceneTwin] {}: the other eye's copy could not be written", what);
        }
        h->Release();
    }
}

void scenetwin::set_table_per_eye(bool on) {
    if (s_table_per_eye.exchange(on) != on) {
        spdlog::info("[SceneTwin] the shadow projections' table for the other eye: {}", on ? "its own copy, put right by the eye distance" : "the game's eye's (as before 30 Nov)");
    }
}

void scenetwin::set_cubes_per_eye(bool on) {
    if (s_cubes_per_eye.exchange(on) != on) {
        s_share_gen.fetch_add(1, std::memory_order_relaxed); // what was set aside has its twin again, out of date
        spdlog::info("[SceneTwin] the reflection cube maps' sky and fog steps: {}", on ? "repeated for the other eye, like the rest of their chain" : "counted as clouds and fog (as before 2 Dec)");
    }
}

void scenetwin::set_spray_once(bool on) {
    if (s_spray_once.exchange(on) != on) {
        s_share_gen.fetch_add(1, std::memory_order_relaxed); // what was set aside has its twin again, out of date
        spdlog::info("[SceneTwin] the sea's spray: {}", on ? "moved along once, for both eyes" : "moved along for each eye on its own (as before 1 Dec)");
    }
}

void scenetwin::set_lights_per_eye(bool on) {
    if (s_lights_per_eye.exchange(on) != on) {
        spdlog::info("[SceneTwin] the light list for the other eye: {}", on ? "its own copy, put right by the eye distance" : "the game's eye's (as before 1 Dec)");
    }
}

void scenetwin::light_inputs(ID3D11ShaderResourceView* lights, ID3D11ShaderResourceView* table) {
    if (lights == nullptr || table == nullptr || t_inside || !s_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    uint8_t mark = 0;
    UINT size = 1;
    if (SUCCEEDED(lights->GetPrivateData(k_lights_guid, &size, &mark))) {
        return; // known already
    }
    ComPtr<ID3D11Resource> table_resource{}, lights_resource{};
    table->GetResource(&table_resource);
    lights->GetResource(&lights_resource);
    D3D11_RESOURCE_DIMENSION dim{};
    table_resource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) {
        return;
    }
    D3D11_BUFFER_DESC td{};
    static_cast<ID3D11Buffer*>(table_resource.Get())->GetDesc(&td);
    if (td.StructureByteStride != 612) {
        return; // (inputs 67 and 68 used for something else)
    }
    lights_resource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) {
        return;
    }
    mark = 1;
    lights->SetPrivateData(k_lights_guid, 1, &mark);
    size = 1;
    uint8_t had = 0;
    const bool fresh = FAILED(lights_resource->GetPrivateData(k_lights_guid, &size, &had));
    lights_resource->SetPrivateData(k_lights_guid, 1, &mark);
    s_lights_known.store(lights_resource.Get(), std::memory_order_relaxed);
    if (fresh && s_lights_found.fetch_add(1, std::memory_order_relaxed) < 6) {
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(lights_resource.Get())->GetDesc(&d);
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        lights->GetDesc(&vd);
        spdlog::info("[SceneTwin] the light list found (next to the shadow projections' table): a buffer of {} bytes, usage {}, bind {:#x}, cpu {:#x}, misc {:#x}; read as format {}, "
                     "{} numbers from {}",
                     d.ByteWidth, (int)d.Usage, d.BindFlags, d.CPUAccessFlags, d.MiscFlags, (int)vd.Format, vd.Buffer.NumElements, vd.Buffer.FirstElement);
    }
}

void scenetwin::table_map(ID3D11DeviceContext* context, ID3D11Resource* resource, unsigned type, const void* data) {
    if (t_inside || resource == nullptr || data == nullptr || !s_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const bool lights_known = resource == s_lights_known.load(std::memory_order_relaxed);
    if (type != (unsigned)D3D11_MAP_WRITE_DISCARD || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        if (lights_known && s_lights_odd.fetch_add(1, std::memory_order_relaxed) < 4) {
            spdlog::warn("[SceneTwin] the light list is written in a way the mod does not follow (map type {}, {}): the other eye keeps the game's eye's lights", type,
                         context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "the main context" : "a recording context");
        }
        return;
    }
    D3D11_RESOURCE_DIMENSION dim{};
    resource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) {
        return;
    }
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
    int kind = -1;
    if (d.StructureByteStride == 612 && d.ByteWidth >= 612 && d.ByteWidth <= (4u << 20)) {
        kind = 0;
    } else if ((d.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 && d.ByteWidth >= 64 && d.ByteWidth <= (16u << 20)) {
        uint8_t mark = 0;
        UINT size = 1;
        if (lights_known || SUCCEEDED(resource->GetPrivateData(k_lights_guid, &size, &mark))) {
            kind = 1;
        }
    }
    if (kind < 0) {
        return;
    }
    auto& s = s_self[kind];
    s.data = data;
    s.bytes = d.ByteWidth;
    s.open.store(resource, std::memory_order_relaxed);
}

void scenetwin::table_unmap(ID3D11DeviceContext* context, ID3D11Resource* resource, bool after) {
    if (t_inside || resource == nullptr) {
        return;
    }
    for (int kind = 0; kind < 2; ++kind) {
        auto& s = s_self[kind];
        if (!after) {
            // Just before the game's Unmap: what it wrote is still there to be read.
            if (s.open.load(std::memory_order_relaxed) != resource) {
                continue;
            }
            s.open.store(nullptr, std::memory_order_relaxed);
            const auto* bytes = static_cast<const uint8_t*>(s.data);
            s.data = nullptr;
            if (bytes != nullptr) {
                s.copy.assign(bytes, bytes + s.bytes);
                s.pending = resource;
            }
            return;
        }
        if (s.pending != resource || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
            continue;
        }
        s.pending = nullptr;
        fill_for_other_eye(context, resource, kind);
        return;
    }
}

void scenetwin::set_speedups(unsigned which) {
    if (s_speedups.exchange(which) != which) {
        s_share_gen.fetch_add(1, std::memory_order_relaxed); // what was set aside has its twin again, out of date
        spdlog::info("[SceneTwin] speed-ups in use: clouds once {}, fog once {}, fewer copies {}, only what is shown {}, settings kept {}", speedup(k_clouds_once),
                     speedup(k_fog_once), speedup(k_fewer_copies), speedup(k_shown_only), speedup(k_keep_settings));
    }
}

void scenetwin::set_memory_low_for_test(unsigned megabytes) {
    s_memory_low_mb.store(megabytes == 0 ? k_memory_low_mb : megabytes, std::memory_order_relaxed);
}

std::string scenetwin::memory_warning() {
    const int64_t low_at = s_memory_low_at.load(std::memory_order_relaxed);
    if (low_at == 0) {
        return {};
    }
    const uint32_t left = s_memory_left_mb.load(std::memory_order_relaxed);
    const double limit_gb = (double)s_memory_limit_mb.load(std::memory_order_relaxed) / 1024.0;
    char text[420];
    if (left < s_memory_low_mb.load(std::memory_order_relaxed)) {
        snprintf(text, sizeof(text),
                 "This PC is nearly out of memory: only %u MB left of the %.0f GB Windows can give to all programs together. The game may close by itself. Closing other "
                 "programs (web browsers, game launchers) gives room; so does letting Windows manage a page file.",
                 left, limit_gb);
    } else if (trip_now() - low_at < 10 * 60 * 1000) {
        snprintf(text, sizeof(text),
                 "This PC was nearly out of memory a few minutes ago (%u MB left at the least; %u MB now). If it runs out the game closes by itself: closing other "
                 "programs gives room.",
                 s_memory_least_mb.load(std::memory_order_relaxed), left);
    } else {
        return {};
    }
    return text;
}

std::string scenetwin::speedups_measured() {
    char text[480];
    snprintf(text, sizeof(text),
             "Speed-ups, lately, a frame: clouds' steps left to one eye %.1f, fog's %.1f, copies left out %.1f, the scissor set %.0f times%s, calls saved by keeping settings: %.0f.",
             s_shared_last[1].load(), s_shared_last[2].load(), s_sync_skipped_last.load(), s_crop_sets_last.load(),
             speedup(k_shown_only) && s_crop_sets_last.load() == 0.0f ? " (not in use: it needs the game's own picture kept in the left eye)" : "", s_kept_saved_last.load());
    return text;
}

void scenetwin::set_profile(bool on) {
    if (s_prof.exchange(on) != on) {
        spdlog::info("[SceneTwin] PROFILE: the card's clock read after every step of the other eye's lists: switched {}", on ? "on" : "off");
    }
}

void scenetwin::set_find_freeze(bool on) {
    if (s_find.exchange(on) != on) {
        spdlog::info("[SceneTwin] FIND: waiting for the graphics card after every command list, with marks inside the lists: switched {}", on ? "on" : "off");
    }
}

bool scenetwin::finding() {
    return find_on() && s_enabled.load(std::memory_order_relaxed);
}

void scenetwin::find_call(const char* name, unsigned a, unsigned b) {
    t_find_call = name;
    t_find_a = a;
    t_find_b = b;
    t_find_args_kind = 0;
    t_find_args_width = 0;
}

ID3D11Buffer* scenetwin::repeat_args(ID3D11DeviceContext* game, ID3D11DeviceContext* x, ID3D11Buffer* args, unsigned& offset, unsigned count) {
    ID3D11Buffer* used = repeat_buffer(game, args);
    if (used != args || args == nullptr || x == nullptr || x == game) {
        return used; // a twin (our own steps write it), or the repeat follows the game's call directly
    }
    auto* t = track_of(game);
    if (t == nullptr || t->immediate) {
        return used;
    }
    if (t->arg_snap == nullptr) {
        ComPtr<ID3D11Device> device{};
        game->GetDevice(&device);
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = k_arg_slots * 20;
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        sd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        const bool was = t_inside;
        t_inside = true;
        const HRESULT hr = device != nullptr ? device->CreateBuffer(&sd, nullptr, &t->arg_snap) : E_FAIL;
        t_inside = was;
        if (FAILED(hr)) {
            spdlog::error("[SceneTwin] the buffer for the counts copied at the game's steps could not be made (0x{:08x})", (uint32_t)hr);
        }
    }
    D3D11_BUFFER_DESC bd{};
    args->GetDesc(&bd);
    if (t->arg_snap == nullptr || t->arg_slots >= k_arg_slots || offset + count * 4 > bd.ByteWidth) {
        s_args_no_room.fetch_add(1, std::memory_order_relaxed);
        return used;
    }
    const UINT at = t->arg_slots++ * 20;
    const D3D11_BOX box{ offset, 0, 0, offset + count * 4, 1, 1 };
    const bool was = t_inside;
    t_inside = true;
    game->CopySubresourceRegion(t->arg_snap.Get(), 0, at, 0, 0, args, 0, &box);
    t_inside = was;
    offset = at;
    if (s_args_snapped.fetch_add(1, std::memory_order_relaxed) == 0) {
        spdlog::info("[SceneTwin] the first indirect call repeated for the other eye with its counts copied at the game's own step ({} numbers, from a {}-byte buffer of the game's)", count,
                     bd.ByteWidth);
    }
    return t->arg_snap.Get();
}

void scenetwin::find_indirect(ID3D11DeviceContext* game, ID3D11DeviceContext* x, ID3D11Buffer* args, ID3D11Buffer* used, unsigned offset, unsigned count, unsigned game_offset) {
    if (args == nullptr || used == nullptr || x == nullptr || !s_find.load(std::memory_order_relaxed)) {
        return; // (the profile alone does not look at the counts)
    }
    D3D11_BUFFER_DESC bd{};
    used->GetDesc(&bd);
    auto* t = track_of(game);
    const uint8_t from = used == args ? 0 : (t != nullptr && used == t->arg_snap.Get()) ? 2 : 1;
    t_find_args_kind = (uint8_t)(from + 1);
    t_find_args_width = bd.ByteWidth;
    if (t == nullptr || t->immediate) {
        return;
    }
    const int ours = x != game ? 1 : 0;
    auto& list = t->find_args[ours];
    if (list.size() >= 3000 || offset + 4 > bd.ByteWidth) {
        return;
    }
    FindArg a{};
    a.copy = find_copy_buffer(x);
    if (a.copy == nullptr) {
        return;
    }
    a.step = t->find_steps[ours] + 1;
    a.offset = game_offset;
    a.at = offset;
    a.source = used;
    a.width = bd.ByteWidth;
    a.buffer = (uint64_t)(uintptr_t)args;
    a.twin = from;
    a.count = (uint8_t)count;
    a.call = t_find_call;
    const D3D11_BOX box{ offset, 0, 0, (std::min)(offset + count * 4, bd.ByteWidth), 1, 1 };
    const bool was = t_inside;
    t_inside = true;
    x->CopySubresourceRegion(a.copy.Get(), 0, 0, 0, 0, used, 0, &box);
    t_inside = was;
    list.push_back(std::move(a));
}

void scenetwin::find_game_step(ID3D11DeviceContext* context, bool compute) {
    if (auto* t = track_of(context); t != nullptr && !t->immediate) {
        find_step(*t, context, 0, compute ? 'c' : 'p');
    }
}

void scenetwin::find_our_step(ID3D11DeviceContext* game, ID3D11DeviceContext* second) {
    if (auto* t = track_of(game); t != nullptr && !t->immediate) {
        find_step(*t, second, 1, 'p');
    }
}

void scenetwin::where(const char* doing) {
    // The time since the last note goes to that note's account (the presenting thread only).
    const auto now = std::chrono::steady_clock::now();
    const char* before = s_trip_where.load(std::memory_order_relaxed);
    if (s_where_since.time_since_epoch().count() != 0) {
        const double ms = std::chrono::duration<double, std::milli>(now - s_where_since).count();
        size_t i = 0;
        while (i < s_where_count && s_where_time[i].label != before) {
            ++i;
        }
        if (i < 24) {
            if (i == s_where_count) {
                s_where_time[i] = { before, 0.0 };
                ++s_where_count;
            }
            s_where_time[i].ms += ms;
        }
    }
    s_where_since = now;
    s_trip_where.store(doing, std::memory_order_relaxed);
    s_trip_where_at.store(trip_now(), std::memory_order_relaxed);
}

scenetwin::Doing::Doing(const char* doing) : before{ s_trip_where.load(std::memory_order_relaxed) } {
    where(doing);
}
scenetwin::Doing::~Doing() {
    where(before);
}

bool scenetwin::holding() {
    return s_hold_frames.load(std::memory_order_relaxed) > 0 || (uint32_t)(s_presents - s_held_present.load(std::memory_order_relaxed)) <= 1;
}

void scenetwin::set_ui_wall(bool on) {
    s_ui_wall.store(on, std::memory_order_relaxed);
}

ID3D11Texture2D* scenetwin::ui_picture() {
    std::scoped_lock _{ s_ui_mtx };
    if (s_ui_keep == nullptr || (uint32_t)(s_presents - s_ui_keep_present.load(std::memory_order_relaxed)) > 2) {
        return nullptr;
    }
    if (s_ui_shown != nullptr && s_ui_shown_present.load(std::memory_order_relaxed) == s_presents) {
        // The copy with the mouse pointer on it, made at this present (ui_pointer_target).
        s_ui_shown->AddRef();
        return s_ui_shown.Get();
    }
    s_ui_keep->AddRef();
    return s_ui_keep.Get();
}

ID3D11RenderTargetView* scenetwin::ui_pointer_target(ID3D11DeviceContext* context) {
    std::scoped_lock _{ s_ui_mtx };
    if (context == nullptr || !s_ui_wall.load(std::memory_order_relaxed) || s_ui_keep == nullptr || s_ui_shown == nullptr || s_ui_shown_rtv == nullptr ||
        (uint32_t)(s_presents - s_ui_keep_present.load(std::memory_order_relaxed)) > 2) {
        return nullptr;
    }
    // (A copy, not s_ui_keep itself: that one is filled when the laying-over step is played, and a
    // frame in which it is not would get a second pointer drawn on top of the first.)
    context->CopyResource(s_ui_shown.Get(), s_ui_keep.Get());
    s_ui_shown_present.store(s_presents, std::memory_order_relaxed);
    s_ui_shown_rtv->AddRef();
    return s_ui_shown_rtv.Get();
}

namespace {
    // The test rig's probe of the HUD panel (scenetwin::probe_ui_panel): where does the game take
    // the mouse pointer to be? The rig puts the pointer somewhere and asks what in the panel's
    // picture is other than in a reference picture taken before: a row the game lights up under
    // the pointer shows as a box of pixels that differ (and whatever moves by itself). The picture
    // looked at is the game's, without the pointer the mod draws onto it. One line in the log for
    // each probe; "probe save" also writes the picture as it is shown (vr_capture\hud_probe<n>_*).
    std::vector<uint8_t> s_ui_probe_ref{};
    UINT s_ui_probe_w = 0, s_ui_probe_h = 0;

    void probe_panel(ID3D11Device* device, ID3D11DeviceContext* context, int what) {
        const int number = s_ui_probe_number.load(std::memory_order_relaxed);
        ComPtr<ID3D11Texture2D> picture{};
        {
            std::scoped_lock _{ s_ui_mtx };
            if (s_ui_keep != nullptr && (uint32_t)(s_presents - s_ui_keep_present.load(std::memory_order_relaxed)) <= 2) {
                picture = s_ui_keep;
            }
        }
        if (picture == nullptr) {
            spdlog::info("[Rig] probe {}: the HUD is not shown as a panel just now", number);
            return;
        }
        D3D11_TEXTURE2D_DESC d{};
        picture->GetDesc(&d);
        D3D11_TEXTURE2D_DESC sd = d;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging{};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (d.SampleDesc.Count != 1 || FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
            spdlog::info("[Rig] probe {}: no copy of the panel's picture could be made", number);
            return;
        }
        context->CopyResource(staging.Get(), picture.Get());
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            spdlog::info("[Rig] probe {}: the copy of the panel's picture could not be read", number);
            return;
        }
        const size_t row_bytes = (size_t)d.Width * 4; // (these pictures are 4 bytes a pixel, see ui_wall_pictures)
        if (what == 1 || s_ui_probe_w != d.Width || s_ui_probe_h != d.Height) {
            s_ui_probe_ref.resize(row_bytes * d.Height);
            for (UINT y = 0; y < d.Height; ++y) {
                memcpy(s_ui_probe_ref.data() + row_bytes * y, (const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y, row_bytes);
            }
            s_ui_probe_w = d.Width;
            s_ui_probe_h = d.Height;
            spdlog::info("[Rig] probe {}: the panel's picture ({} x {}) is kept as the reference", number, d.Width, d.Height);
        } else {
            // The pixels that differ, as boxes: the runs of rows that differ (a gap of up to two rows
            // does not end one), in each of them the runs of columns (a gap of up to twelve), and
            // for each of those the rows it really has.
            const UINT W = d.Width, H = d.Height;
            std::vector<uint8_t>  mask((size_t)W * H, 0);
            std::vector<uint32_t> in_row(H, 0);
            UINT total = 0;
            for (UINT y = 0; y < H; ++y) {
                const uint8_t* now = (const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y;
                const uint8_t* ref = s_ui_probe_ref.data() + row_bytes * y;
                if (memcmp(now, ref, row_bytes) == 0) {
                    continue;
                }
                uint8_t* m = mask.data() + (size_t)W * y;
                for (UINT x = 0; x < W; ++x) {
                    const uint8_t* a = now + x * 4;
                    const uint8_t* b = ref + x * 4;
                    if (std::abs(a[0] - b[0]) > 8 || std::abs(a[1] - b[1]) > 8 || std::abs(a[2] - b[2]) > 8 || std::abs(a[3] - b[3]) > 8) {
                        m[x] = 1;
                        ++in_row[y];
                    }
                }
                total += in_row[y];
            }
            struct Box { UINT left, right, top, bottom, pixels; };
            std::vector<Box>      boxes{};
            std::vector<uint32_t> in_column(W, 0);
            for (UINT y = 0; y < H;) {
                if (in_row[y] == 0) {
                    ++y;
                    continue;
                }
                UINT top = y, bottom = y;
                for (UINT yy = y + 1, quiet = 0; yy < H && quiet <= 2; ++yy) {
                    if (in_row[yy] != 0) {
                        bottom = yy;
                        quiet  = 0;
                    } else {
                        ++quiet;
                    }
                }
                std::fill(in_column.begin(), in_column.end(), 0u);
                for (UINT yy = top; yy <= bottom; ++yy) {
                    if (in_row[yy] == 0) {
                        continue;
                    }
                    const uint8_t* m = mask.data() + (size_t)W * yy;
                    for (UINT x = 0; x < W; ++x) {
                        in_column[x] += m[x];
                    }
                }
                for (UINT x = 0; x < W;) {
                    if (in_column[x] == 0) {
                        ++x;
                        continue;
                    }
                    Box box{ x, x, bottom, top, in_column[x] };
                    for (UINT xx = x + 1, quiet = 0; xx < W && quiet <= 12; ++xx) {
                        if (in_column[xx] != 0) {
                            box.right = xx;
                            box.pixels += in_column[xx];
                            quiet = 0;
                        } else {
                            ++quiet;
                        }
                    }
                    for (UINT yy = top; yy <= bottom; ++yy) {
                        const uint8_t* m = mask.data() + (size_t)W * yy;
                        if (in_row[yy] != 0 && std::any_of(m + box.left, m + box.right + 1, [](uint8_t v) { return v != 0; })) {
                            box.top    = (std::min)(box.top, yy);
                            box.bottom = (std::max)(box.bottom, yy);
                        }
                    }
                    boxes.push_back(box);
                    x = box.right + 1;
                }
                y = bottom + 1;
            }
            std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) { return a.pixels > b.pixels; });
            std::string text{};
            for (size_t i = 0; i < boxes.size() && i < 10; ++i) {
                text += fmt::format(" [columns {}-{} rows {}-{}: {}]", boxes[i].left, boxes[i].right, boxes[i].top, boxes[i].bottom, boxes[i].pixels);
            }
            spdlog::info("[Rig] probe {}: the panel's picture differs from the reference in {} pixels, {} boxes:{}", number, total, boxes.size(), text);
        }
        context->Unmap(staging.Get(), 0);
    }
}

void scenetwin::probe_ui_panel(bool reference, int number, bool save) {
    s_ui_probe_number.store(number, std::memory_order_relaxed);
    s_ui_probe_save.store(save, std::memory_order_relaxed);
    s_ui_probe.store(reference ? 1 : 2, std::memory_order_relaxed);
}

bool scenetwin::ui_probe_pending() {
    return s_ui_probe.load(std::memory_order_relaxed) != 0;
}

void scenetwin::after_overlay(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (device == nullptr || context == nullptr) {
        return;
    }
    if (const int probe = s_ui_probe.exchange(0); probe != 0) {
        probe_panel(device, context, probe);
    }
    if (s_ui_probe_save.exchange(false)) {
        ComPtr<ID3D11Texture2D> shown{};
        shown.Attach(ui_picture());
        if (shown != nullptr) {
            save_hud_picture(device, context, shown.Get(), "probe");
        }
    }
    if (!s_ui_panel_save.exchange(false)) {
        return;
    }
    ComPtr<ID3D11Texture2D> picture{};
    picture.Attach(ui_picture());
    if (picture == nullptr) {
        spdlog::info("[SceneTwin] HUD pictures: the HUD is not shown as a panel just now: no panel picture written");
        return;
    }
    save_hud_picture(device, context, picture.Get(), "panel");
}

bool scenetwin::stereo_active() {
    return s_enabled.load(std::memory_order_relaxed) && s_camera.load(std::memory_order_relaxed) && s_stereo.load(std::memory_order_relaxed);
}

ID3D11Texture2D* scenetwin::twin_of(ID3D11Texture2D* picture) {
    if (picture == nullptr) {
        return nullptr;
    }
    auto* h = get_holder(picture);
    if (h == nullptr) {
        return nullptr;
    }
    auto* twin = static_cast<ID3D11Texture2D*>(h->twin.Get());
    twin->AddRef();
    h->Release();
    return twin;
}

void scenetwin::note_marker(uint32_t frame, const GameMarker& marker) {
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(marker.target[i]) || !std::isfinite(marker.drawn[i]) || !std::isfinite(marker.aside[i])) {
            return;
        }
    }
    std::scoped_lock _{ s_told_mtx };
    auto* f = &s_told_markers[s_told_newest];
    if (f->frame != frame || f->count == 0) {
        s_told_newest = (s_told_newest + 1) % (unsigned)std::size(s_told_markers);
        f = &s_told_markers[s_told_newest];
        f->frame = frame;
        f->count = 0;
    }
    f->present = s_presents;
    if (f->count < std::size(f->marker)) {
        f->marker[f->count++] = marker;
    }
}

void scenetwin::note_eye(const float* position, const float* to_other, const float* to_game) {
    static uint32_t s_next = 0, s_order = 0;
    for (int i = 0; i < 3; ++i) {
        s_place[i].store(position[i], std::memory_order_relaxed);
    }
    std::scoped_lock _{ s_eye_mtx };
    // The same eye keeps the same place while the head is still: no need for a second note of it.
    for (auto& n : s_eye_notes) {
        if (n.set && std::fabs(n.position[0] - position[0]) < 0.0005f && std::fabs(n.position[1] - position[1]) < 0.0005f &&
            std::fabs(n.position[2] - position[2]) < 0.0005f) {
            memcpy(n.to_other, to_other, sizeof(n.to_other));
            n.have_game = to_game != nullptr;
            if (to_game != nullptr) {
                memcpy(n.to_game, to_game, sizeof(n.to_game));
            }
            n.order = ++s_order;
            return;
        }
    }
    auto& n = s_eye_notes[s_next++ % 16];
    memcpy(n.position, position, sizeof(n.position));
    memcpy(n.to_other, to_other, sizeof(n.to_other));
    n.have_game = to_game != nullptr;
    if (to_game != nullptr) {
        memcpy(n.to_game, to_game, sizeof(n.to_game));
    }
    n.set = true;
    n.order = ++s_order;
}

float scenetwin::shown_shift() {
    return s_shown_shift.load(std::memory_order_relaxed);
}

void scenetwin::set_show_twin(bool on) {
    s_show_twin = on;
}

bool scenetwin::show_twin() {
    return s_show_twin.load();
}

void scenetwin::request_compare(bool light) {
    s_compare_light = light;
    s_want_compare = true;
    s_compare_restart = true;
    if (light) {
        return;
    }
    ++s_records_wanted;
    s_record_now = true;
    std::scoped_lock _{ s_text_mtx };
    s_compare_text = "waiting for the menu to close";
    s_compare_short = "will start shortly after this menu closes";
}

std::string scenetwin::compare_short() {
    std::scoped_lock _{ s_text_mtx };
    return s_compare_short;
}

std::string scenetwin::status() {
    char text[900]{};
    snprintf(text, sizeof(text),
             "Repeated last frame: %u drawing steps, %u compute steps, %u copies, %u clears. Twins alive: %u (about %llu MB); made so far: %u. "
             "Twins copied again from their originals last frame: %u. Hidden counters given to twins last frame: %u; steps not repeated because a "
             "counter was not known yet: %u. So far: %u twins not made, %u copies made again inside a command list, %u steps with too many inputs.",
             s_last_draws.load(), s_last_dispatches.load(), s_last_copies.load(), s_last_clears.load(), s_live_twins.load(),
             (unsigned long long)(s_live_bytes.load() >> 20), s_twins.load(), s_last_syncs.load(), s_last_counters_set.load(), s_last_held.load(),
             s_failed.load(), s_mixed.load(), s_overflow.load());
    std::string out{ text };
    if (s_camera.load()) {
        out += " Camera blocks changed to the other eye last frame: " + std::to_string(s_last_patched.load()) + ", other buffers with eye-dependent values: " +
               std::to_string(s_last_patched_other.load()) + ".";
    }
    if (s_stereo.load()) {
        out += " The other eye's lists last frame: " + std::to_string(s_last_replayed_lists.load()) + " second lists played, with " +
               std::to_string(s_last_replayed_steps.load()) + " steps of the solid world and " + std::to_string(s_last_second_tail.load()) +
               " other repeated steps in them (" + std::to_string(s_second_live.load()) + " second contexts recording); " +
               std::to_string(s_last_replay_copies.load()) + " picture copies; " +
               std::to_string(s_last_solid_draws.load()) + " steps drawn one by one (camera left unchanged: " + std::to_string(s_last_solid_unchanged.load()) +
               ", per-object buffers not known: " + std::to_string(s_last_solid_no_object.load()) + "); steps NOT drawn for the other eye: " +
               std::to_string(s_last_solid_lost.load()) + "; second lists whose eye shift was not known: " + std::to_string(s_last_eye_unknown.load()) +
               "; times the game's settings covered the eye's slot: " + std::to_string(s_last_eye_kept.load()) +
               "; steps among the solid world's that work on the screen (no depth test), drawn without the eye's shift: " + std::to_string(s_last_flat_steps.load()) +
               "; the other eye's motion picture put right last frame: " + std::to_string(s_last_motion_fixes.load()) + " time(s) (of them only at the frame's end, too late: " +
               std::to_string(s_last_motion_late.load()) + "); so far not done when due: " + std::to_string(s_motion_failed.load()) +
               ", the game's motion picture noted " + std::to_string(s_motion_noted.load()) + " time(s), read inside a list that also draws the solid world " +
               std::to_string(s_motion_mixed.load()) + " time(s)" +
               "; repeated steps last frame with a small eye-dependent buffer left unchanged (contents not known): " + std::to_string(s_last_other_failed.load()) +
               " (way to the other eye not known: " + std::to_string(s_last_other_why[0].load()) + ", contents not kept: " + std::to_string(s_last_other_why[1].load()) +
               ", too large: " + std::to_string(s_last_other_why[2].load()) + ", nothing to change: " + std::to_string(s_last_other_why[3].load()) + ")" +
               ", using a depth that has no twin (the game's eye's): " + std::to_string(s_last_depth_shared.load()) +
               "; depth-only steps repeated last frame: " + std::to_string(s_last_depth_only_draws.load()) + " (such passes selected so far: " +
               std::to_string(s_depth_repeat.load()) + "); lists that borrowed the way to the other eye last frame: " +
               std::to_string(s_last_move_borrowed.load()) + "; planes given relative to the eye (indoor areas, reflection probes) moved to the other eye last frame: " +
               std::to_string(s_last_planes_moved.load()) + ", points (people's shadow capsules): " + std::to_string(s_last_points_moved.load()) +
               " (buffers whose contents were taken from another list's writing: " +
               std::to_string(s_last_latest_used.load()) + "; kept contents refused so far because they were an earlier buffer's at the same address: " +
               std::to_string(s_stale_refused.load()) + ", because this context wrote them in an earlier list: " + std::to_string(s_old_list_refused.load()) +
               ", the indoor areas' numbers found absurd and replaced by none: " + std::to_string(s_indoor_absurd.load()) + "); the game draws " +
               (s_fixed_eye.load(std::memory_order_relaxed) ? "the same eye every frame" : "the eyes in turn") +
               "; the HUD: " +
               (s_ui_wall.load(std::memory_order_relaxed)
                    ? "a panel of its own (handed to the headset " + std::to_string(s_last_ui_kept.load()) + " time(s) last frame; flat steps drawn onto it: " +
                          std::to_string(s_last_ui_hidden.load()) + ", marker steps left in the eyes' pictures: " + std::to_string(s_last_ui_marker_steps.load())
                    : "inside the eyes' pictures (laid " + std::to_string(s_ui_shift.load()) + " px to the side in the added eye " +
                          std::to_string(s_last_ui_shifted.load()) + " time(s) last frame") +
               "; markers " + (!s_ui_markers_far.load(std::memory_order_relaxed)
                                   ? std::string{ "as the game places them" }
                                   : (s_ui_markers_painted.load(std::memory_order_relaxed)
                                          ? "on what they cover (" + std::to_string(s_last_ui_painted.load()) + " time(s) last frame; frames it could not be done so far: " +
                                                std::to_string(s_ui_unpainted.load()) + ")"
                                          : std::string{ "far away (the game's eye's camera)" })) +
               "; the scene's size as told by the game side: " + std::to_string((unsigned)(s_told_scene.load() >> 32)) + " x " +
               std::to_string((unsigned)(s_told_scene.load() & 0xFFFFFFFFull)) + " (taken over " + std::to_string(s_told_changes.load()) + " time(s))" +
               "; could not: " + std::to_string(s_ui_failed.load()) + " so far; the HUD's depth picture learnt " + std::to_string(s_ui_depth_learnt.load()) +
               " time(s), another picture met at its old address " + std::to_string(s_ui_depth_stale.load()) +
               " time(s); buffers of HUD steps left as the game wrote them last frame: " +
               std::to_string(s_last_ui_untouched.load()) + "); the game's black bars over its scenes: " +
               (s_bars_off.load(std::memory_order_relaxed) ? "left out (" + std::to_string(s_last_bars_left_out.load()) + " last frame)" : "drawn as the game draws them") +
               ". So far: depth-only passes of the scene's size left to one eye: " + std::to_string(s_depth_missed.load()) +
               "; smaller sets of five pictures not taken for the scene: " + std::to_string(s_side_sets.load()) +
               "; depth-only passes into another full-size depth, drawn for both eyes: " + std::to_string(s_depth_other.load()) +
               "; sets selected with another depth than the scene's: " + std::to_string(s_depth_rivals.load()) + ". " + shaderlist::shift_summary() + ". " +
               framelog::second_status() + ".";
    }
    if (s_stereo.load()) {
        out += " Solid-world pictures given to the other eye as plain copies of the game's eye's last frame (should be 0): " +
               std::to_string(s_last_scene_copied.load()) + ". Times a camera block fitted two noted eyes almost equally well (within 3 mm) so far: " + std::to_string(s_wrong_eye.load()) + ".";
    }
    std::scoped_lock _{ s_text_mtx };
    if (!s_memory_text.empty()) {
        out += " " + s_memory_text + ".";
    }
    if (!s_pace_text.empty()) {
        out += " " + s_pace_text + ".";
    }
    if (!s_compare_text.empty()) {
        out += " Last comparison: " + s_compare_text + ".";
    }
    return out;
}

void scenetwin::on_cpu_write(ID3D11DeviceContext* context, ID3D11Resource* resource) {
    if (!s_enabled.load(std::memory_order_relaxed) || t_inside || !maybe_twinned(resource)) {
        return;
    }
    // The game writes into a resource from the processor's side. If it has a twin, the twin has to
    // be copied from the original again before its next use.
    if (auto* h = get_holder(resource)) {
        if (auto* t = track_of(context)) {
            note_write(*t, h, true, 1);
        }
        h->Release();
    }
}

void scenetwin::on_present(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer, bool menu_open) {
    const uint32_t twins_made = s_twins_this_present.exchange(0, std::memory_order_relaxed);
    if (!s_trip_thread.exchange(true)) {
        s_trip_beat.store(trip_now(), std::memory_order_relaxed);
        std::thread(trip_watchdog).detach();
    }
    {
        Guard guard{};
        trip_poll(context);
    }
    if (s_hold_frames.load(std::memory_order_relaxed) > 0 && s_hold_frames.fetch_sub(1, std::memory_order_relaxed) == 1) {
        // The hold ends: every twin outside the solid world's pictures is to be copied afresh from
        // its original before it is used again.
        size_t marked = 0;
        {
            std::scoped_lock _{ s_registry_mtx };
            for (auto* h : s_registry) {
                if (h != nullptr && !h->scene.load(std::memory_order_relaxed)) {
                    h->dirty.store(true, std::memory_order_relaxed);
                    ++marked;
                }
            }
        }
        spdlog::info("[SceneTwin] the hold is over: {} twins marked to be copied afresh from their originals; our lists left unplayed so far: {} (in {} holds)", marked,
                     s_held_lists.load(), s_holds.load());
    }
    if (s_watch_frames.load(std::memory_order_relaxed) > 0) {
        {
            Guard guard{};
            watch_wait(context, "everything up to the present of frame", s_presents);
        }
        s_watch_frames.fetch_sub(1, std::memory_order_relaxed);
        s_watch_lists.store(0, std::memory_order_relaxed);
    }
    {
        static uint32_t s_speed_frames = 0;
        if (++s_speed_frames >= 600) {
            const unsigned in_use = s_speedups.load(std::memory_order_relaxed);
            for (int f = 1; f <= 3; ++f) {
                s_shared_last[f].store((float)s_shared_steps[f].exchange(0, std::memory_order_relaxed) / (float)s_speed_frames, std::memory_order_relaxed);
            }
            s_sync_skipped_last.store((float)s_sync_skipped.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames, std::memory_order_relaxed);
            s_sky_done_last.store((float)s_sky_done.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames, std::memory_order_relaxed);
            s_crop_sets_last.store((float)s_crop_sets.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames, std::memory_order_relaxed);
            if ((in_use & scenetwin::k_shown_only) != 0) {
                spdlog::info("[SceneTwin] speed-ups, level 4: the scissor was set {:.1f} times a frame ({}); repeated steps issued on the game's own context and given the other eye's part: "
                             "{:.1f} a frame; rasterizer states made with the scissor on so far: {}; the game's eye is shown "
                             "{:.3f}-{:.3f} across and {:.3f}-{:.3f} down, the other eye {:.3f}-{:.3f} and {:.3f}-{:.3f}",
                             s_crop_sets_last.load(), s_crop_sets_last.load() > 0.0f ? "in use" : "NOT in use: the eyes are drawn in turn, or the flat screen is shown, or the headset's view is not known",
                             (float)s_crop_same_context.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames, s_crop_states_made.load(), s_crop[0][0].load(), s_crop[0][1].load(), s_crop[0][2].load(), s_crop[0][3].load(), s_crop[1][0].load(), s_crop[1][1].load(),
                             s_crop[1][2].load(), s_crop[1][3].load());
                if (const uint32_t blocked = s_corners_blocked[0].exchange(0); blocked != 0) {
                    const float n = (float)s_speed_frames;
                    spdlog::info("[SceneTwin] the corners the lenses hide, a frame: kept empty {:.2f} times in the game's eye and {:.2f} in the other; steps that draw squares given the mod's own "
                                 "placing {:.1f} and {:.1f}",
                                 (float)blocked / n, (float)s_corners_blocked[1].exchange(0) / n, (float)s_corners_squares[0].exchange(0) / n, (float)s_corners_squares[1].exchange(0) / n);
                }
                spdlog::info("[SceneTwin] the columns the game's own eye is not shown ({}): left out {:.1f} times a frame; filled from the other eye's picture before the brightness is "
                             "measured {:.2f} times a frame; could not be, since the start: {}; the shared fog told to reach all the way there {:.2f} times a frame; could not be, "
                             "since the start: {}",
                             s_crop_columns.load(std::memory_order_relaxed) ? "left out of its colour pictures" : "drawn", (float)s_columns_sets.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames,
                             (float)s_columns_filled.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames, s_columns_not.load(std::memory_order_relaxed),
                             (float)s_depths_opened.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames, s_depths_not.load(std::memory_order_relaxed));
            }
            {
                const float frames = (float)s_speed_frames;
                const float steps = (float)s_kept_steps.exchange(0, std::memory_order_relaxed) / frames, wanted = (float)s_kept_wanted.exchange(0, std::memory_order_relaxed) / frames;
                const float sets = (float)s_kept_sets.exchange(0, std::memory_order_relaxed) / frames, targets = (float)s_kept_targets.exchange(0, std::memory_order_relaxed) / frames;
                const float targets_same = (float)s_kept_targets_same.exchange(0, std::memory_order_relaxed) / frames;
                const float uploads = (float)s_kept_uploads.exchange(0, std::memory_order_relaxed) / frames, uploads_same = (float)s_kept_uploads_same.exchange(0, std::memory_order_relaxed) / frames;
                const float settled = (float)s_kept_settled.exchange(0, std::memory_order_relaxed) / frames;
                const float saved = 2.0f * wanted - sets + targets + 2.0f * targets_same + uploads_same;
                s_kept_saved_last.store((in_use & scenetwin::k_keep_settings) != 0 ? saved : 0.0f, std::memory_order_relaxed);
                if ((in_use & scenetwin::k_keep_settings) != 0) {
                    spdlog::info("[SceneTwin] speed-ups, level 5: over the last {} frames, a frame: {:.0f} steps drawn one by one left their settings selected; they were given {:.0f} "
                                 "inputs of the other eye's with {:.0f} calls (the older way: {:.0f}); their pictures to draw into were selected {:.0f} times and were selected "
                                 "already {:.0f} times (the older way: two calls each time); the camera's block was written {:.0f} times and left as it was {:.0f} times; inputs put "
                                 "back before steps of the solid world: {:.1f}; times the pictures had to be selected again for those, since the start: {}",
                                 s_speed_frames, steps, wanted, sets, 2.0f * wanted, targets, targets_same, uploads, uploads_same, settled, s_kept_solid.load());
                }
            }
            if (in_use != 0) {
                spdlog::info("[SceneTwin] speed-ups (in use: {:#x}): over the last {} frames {:.1f} steps of the clouds and {:.1f} of the fog a frame were left to the game's own eye; "
                             "things that kept their twins because a repeated step writes them: {}; copies of buffers our lists fill themselves left out: {:.1f} a frame",
                             in_use, s_speed_frames, s_shared_last[1].load(), s_shared_last[2].load(), s_share_undone.load(), s_sync_skipped_last.load());
                spdlog::info("[SceneTwin] the shared clouds' sky test took both eyes' depth {:.2f} times a frame ({}); times the other eye's depth picture was not ready yet: {}; times it was left to the game's eye alone, since the start: {}",
                             s_sky_done_last.load(), s_sky_both.load(std::memory_order_relaxed) ? "in use" : "switched off: VR_CloudSkyBothEyes",
                             s_sky_same_list.exchange(0, std::memory_order_relaxed), s_sky_not.load());
                spdlog::info("[SceneTwin] the shared fog's reach, a frame: {:.2f} steps went by the farther of both eyes' distances ({}), put together {:.2f} times; times the other eye's "
                             "were not ready yet: {}; times it was left to the game's eye alone, since the start: {}",
                             (float)s_fog_both_steps.exchange(0, std::memory_order_relaxed) / (float)(std::max)(1u, (uint32_t)s_speed_frames),
                             s_fog_both.load(std::memory_order_relaxed) ? "in use" : "switched off by the rig",
                             (float)s_fog_both_made.exchange(0, std::memory_order_relaxed) / (float)(std::max)(1u, (uint32_t)s_speed_frames),
                             s_fog_both_same_list.exchange(0, std::memory_order_relaxed), s_fog_both_not.load());
                spdlog::info("[SceneTwin] the clouds' own view: as wide as the headset shows in {:.2f} steps a frame; left as the game has it, since the start: {}",
                             (float)s_cloud_wide.exchange(0, std::memory_order_relaxed) / (float)(std::max)(1u, (uint32_t)s_speed_frames), s_cloud_not.load());
                if (s_centred_steps.load(std::memory_order_relaxed) != 0) {
                    const float frames = (float)(std::max)(1u, (uint32_t)s_speed_frames);
                    spdlog::info("[SceneTwin] a view that is not centred: {:.1f} steps a frame were given numbers that needed putting right, {:.1f} numbers were; buffers new to their step, "
                                 "written again in time: {}; not in time (one frame wrong), since the start: {}",
                                 (float)s_centred_steps.exchange(0, std::memory_order_relaxed) / frames, (float)s_centred_done.exchange(0, std::memory_order_relaxed) / frames,
                                 s_centred_late.exchange(0, std::memory_order_relaxed), s_centred_missed.load(std::memory_order_relaxed));
                }
                spdlog::info("[SceneTwin] the sun's glare: {:.2f} steps a frame that work out how much of the sun is seen were left to the game's own eye",
                             (float)s_shared_sun.exchange(0, std::memory_order_relaxed) / (float)(std::max)(1u, (uint32_t)s_speed_frames));
            }
            {
                // (Written when the figure changes: once after the start, and again if the game stops or starts measuring.)
                const float now = (float)s_brightness_steps.exchange(0, std::memory_order_relaxed) / (float)s_speed_frames;
                if (std::fabs(now - s_brightness_last.exchange(now, std::memory_order_relaxed)) > 0.05f) {
                    spdlog::info("[SceneTwin] the scene's brightness is measured once, by the game's own eye, for both eyes: {:.1f} steps a frame are left to it (the game's two: its "
                                 "picture of the brightness, and the exposure moved towards that). Both eyes get the same exposure.",
                                 now);
                }
            }
            {
                const uint32_t emptied = s_pyramid_emptied.exchange(0, std::memory_order_relaxed), places = s_pyramid_places.exchange(0, std::memory_order_relaxed);
                if (s_stereo.load(std::memory_order_relaxed) && (emptied != 0 || places != 0 || s_pyramid_told.fetch_add(1, std::memory_order_relaxed) < 3)) {
                    spdlog::info("[SceneTwin] culling of the eye's own ({}): over the last {} frames the other eye's depth pyramid was built {:.1f} times a frame without the game's "
                                 "eye's picture of last frame's depth, and its culling steps were given the other eye's place {:.1f} times a frame",
                                 s_cull_own.load(std::memory_order_relaxed) ? "in use" : "switched off: VR_CullingPerEye", s_speed_frames, (float)emptied / (float)s_speed_frames,
                                 (float)places / (float)s_speed_frames);
                }
            }
            if (const uint32_t changed = s_gap_steps_changed.load(std::memory_order_relaxed); changed != 0 || !s_gaps_sideways_only.load(std::memory_order_relaxed)) {
                static uint32_t s_gap_before = 0;
                static int s_gap_lines = 0;
                if (s_gap_lines < 6 || !s_gaps_sideways_only.load(std::memory_order_relaxed)) {
                    ++s_gap_lines;
                    spdlog::info("[SceneTwin] the depth pyramid's gap filling: {} ({:.1f} times a frame over the last {} frames)",
                                 s_gaps_sideways_only.load(std::memory_order_relaxed) ? "gaps above and below not filled, for both eyes"
                                                                                      : "LEFT TO THE GAME (VR_CullingGapsSidewaysOnly is off), not changed",
                                 (float)(changed - s_gap_before) / (float)s_speed_frames, s_speed_frames);
                }
                s_gap_before = changed;
            }
            if (const uint32_t left_over = s_lights_left_over.exchange(0, std::memory_order_relaxed); left_over != 0) {
                spdlog::info("[SceneTwin] the light list for the other eye: {} times in the last {} frames the game had left something behind the last light that is not a light; "
                             "the list was ended there",
                             left_over, s_speed_frames);
            }
            if (const uint32_t draws = s_spray_draws.exchange(0, std::memory_order_relaxed); s_shared_last[3].load() > 0.0f || draws != 0) {
                spdlog::info("[SceneTwin] the sea's spray: over the last {} frames {:.1f} of its simulation steps a frame were left to the game's own list (both eyes read what it "
                             "writes), and {:.1f} of its drawing steps a frame for the other eye kept the game's eye place as the particles' reference point ({} of them "
                             "while the two eyes' places rounded to different grid points)",
                             s_speed_frames, s_shared_last[3].load(), (float)draws / (float)s_speed_frames, s_spray_apart.exchange(0, std::memory_order_relaxed));
            }
            s_speed_frames = 0;
        }
    }
    if (s_prof.load(std::memory_order_relaxed) ? ++s_prof_frames >= 300 : s_prof_frames != 0) {
        prof_report(); // (also what is left when it has just been switched off)
    }
    if (s_find.load(std::memory_order_relaxed) && s_enabled.load(std::memory_order_relaxed)) {
        empty_frame();
    }
    if (s_find.load(std::memory_order_relaxed) && s_enabled.load(std::memory_order_relaxed) && ++s_find_frames >= 150) {
        spdlog::info("[SceneTwin] FIND: on. Over the last {} frames: {:.0f} lists waited for a frame, {:.1f} ms a frame spent waiting for the card, the longest wait for one list {:.1f} ms. "
                     "Indirect draws and dispatches whose counts were read: {} in the game's lists, {} in ours; {} of ours had other counts than the game's, {} had no counterpart. "
                     "Read before our lists were played (those not from a twin): {}, of which {} no longer what the game's own step read and {} absurd. Counts copied at the game's own "
                     "step so far: {} ({} had no room). {}",
                     s_find_frames, (double)s_find_waits / s_find_frames, s_find_wait_ms / s_find_frames, s_find_longest, s_find_read_game, s_find_read_ours, s_find_differ, s_find_unmatched,
                     s_find_pre_read, s_find_pre_changed, s_find_pre_absurd, s_args_snapped.load(), s_args_no_room.load(), memory_line());
        find_counts_report(s_find_frames);
        empty_report();
        s_find_read_game = s_find_read_ours = s_find_differ = s_find_unmatched = 0;
        s_find_pre_read = s_find_pre_changed = s_find_pre_absurd = 0;
        s_find_frames = 0;
        s_find_waits = 0;
        s_find_wait_ms = 0.0;
        s_find_longest = 0.0;
    }
    ++s_presents;
    {
        // How evenly the game's frames arrive (wall clock, present to present). The headset shows
        // 90 pictures a second: a game frame that takes longer than two of those (22.2 ms) makes the
        // headset show an old picture again, which is seen as a hitch.
        static std::chrono::steady_clock::time_point s_last{};
        static uint32_t s_n = 0, s_over11 = 0, s_over22 = 0, s_over33 = 0;
        static double s_sum = 0.0, s_max = 0.0;
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - s_last).count();
        s_last = now;
        {
            // The frame record (see k_frame_ring).
            where(s_trip_where.load(std::memory_order_relaxed)); // close this note's account up to now
            s_frame_ms[s_frame_ring_next.fetch_add(1, std::memory_order_relaxed) % k_frame_ring].store((uint32_t)(std::min)(ms * 10.0, 4.0e9) + 1,
                                                                                                         std::memory_order_relaxed);
            const bool both = s_enabled.load(std::memory_order_relaxed);
            if (both && !find_on() && ms > 100.0 && ms < 600000.0 && !menu_open && s_slow_frames_logged.fetch_add(1, std::memory_order_relaxed) < 600) {
                std::string parts{};
                for (size_t i = 0; i < s_where_count; ++i) {
                    if (s_where_time[i].ms >= 1.0) {
                        char one[200];
                        snprintf(one, sizeof(one), "%s%.0f ms in %s", parts.empty() ? "" : "; ", s_where_time[i].ms, s_where_time[i].label);
                        parts += one;
                    }
                }
                spdlog::info("[SceneTwin] slow frame {}: {:.0f} ms. The presenting thread's time: {}. Lists the graphics card had not answered at its end: {}. "
                             "In it: {} second lists played, {} twins made, hold {}, watch {}. {}",
                             s_presents, ms, parts, s_trip_open.load(std::memory_order_relaxed), s_replayed_lists.load(std::memory_order_relaxed),
                             twins_made, s_hold_frames.load(std::memory_order_relaxed),
                             s_watch_frames.load(std::memory_order_relaxed), memory_line());
            }
            if (ms < 1000.0 && !menu_open) {
                // (26 Dec) The same accounts, kept for the pace line: where an ordinary frame's time goes.
                for (size_t i = 0; i < s_where_count; ++i) {
                    size_t k = 0;
                    while (k < s_where_sum_count && s_where_sum[k].label != s_where_time[i].label) {
                        ++k;
                    }
                    if (k < 24) {
                        if (k == s_where_sum_count) {
                            s_where_sum[k] = { s_where_time[i].label, 0.0 };
                            s_where_longest[k] = 0.0;
                            ++s_where_sum_count;
                        }
                        s_where_sum[k].ms += s_where_time[i].ms;
                        s_where_longest[k] = (std::max)(s_where_longest[k], s_where_time[i].ms);
                    }
                }
            }
            s_where_count = 0;
        }
        // (26 Dec) Do the frames come evenly? The author's sessions up to then: alternately about 22 and
        // 38 ms, frame after frame, from a wait for the card on every second frame only (the
        // aiming dot's read-back, see ReticleDetector.cpp). So: the frames with an even number and
        // those with an odd one apart, and how much one frame's time differs from the one before.
        static double s_by_turn[2]{}, s_step = 0.0, s_before_ms = 0.0;
        static uint32_t s_turn_n[2]{}, s_step_n = 0, s_play_frames = 0;
        static bool s_before_counts = false;
        s_present_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        ++s_play_frames;
        if (ms < 1000.0 && !menu_open) {
            ++s_n;
            s_sum += ms;
            s_max = (std::max)(s_max, ms);
            s_over11 += ms > 11.6 ? 1 : 0;
            s_over22 += ms > 22.7 ? 1 : 0;
            s_over33 += ms > 33.8 ? 1 : 0;
            s_by_turn[s_presents & 1] += ms;
            ++s_turn_n[s_presents & 1];
            if (s_before_counts) {
                s_step += std::fabs(ms - s_before_ms);
                ++s_step_n;
            }
            s_before_ms = ms;
            s_before_counts = true;
        } else {
            s_before_counts = false;
        }
        if (s_presents % 600 == 0) {
            char text[260]{};
            if (s_n != 0) {
                snprintf(text, sizeof(text),
                         "Game frames, present to present, over the last %u: %.1f ms on average (%.0f a second), longest %.1f ms; longer than one headset "
                         "picture (11.1 ms): %u, than two (22.2 ms): %u, than three (33.3 ms): %u",
                         s_n, s_sum / s_n, 1000.0 * s_n / s_sum, s_max, s_over11, s_over22, s_over33);
            }
            if (s_n >= 100 && s_enabled.load(std::memory_order_relaxed)) {
                // The pace line: one every 600 frames while both eyes are drawn (not with the
                // options menu open: those frames are not counted).
                std::string parts{};
                for (size_t i = 0; i < s_where_sum_count; ++i) {
                    if (s_where_sum[i].ms / s_n >= 0.05) {
                        char one[260];
                        snprintf(one, sizeof(one), "%s%.1f ms in %s (longest %.0f)", parts.empty() ? "" : "; ", s_where_sum[i].ms / s_n, s_where_sum[i].label, s_where_longest[i]);
                        parts += one;
                    }
                }
                const double frames = (double)(std::max)(s_play_frames, 1u);
                const double play[3]{ (double)s_play_ns[0].exchange(0, std::memory_order_relaxed) / 1.0e6 / frames,
                                      (double)s_play_ns[1].exchange(0, std::memory_order_relaxed) / 1.0e6 / frames,
                                      (double)s_play_ns[2].exchange(0, std::memory_order_relaxed) / 1.0e6 / frames };
                std::string cpu{};
                {
                    std::scoped_lock _{ s_cpu_mtx };
                    cpu = s_cpu_text;
                }
                spdlog::info("[SceneTwin] pace: {}. Frames with an even number took {:.1f} ms on average, those with an odd one {:.1f} ms; from one frame to the next the time "
                             "changed by {:.1f} ms on average. The presenting thread's time a frame: {}. Playing command lists on the main context, a frame: {:.1f} ms inside "
                             "the game's own lists, {:.1f} ms of the mod's work before each (twins brought up to date), {:.1f} ms after each (the other eye's lists played). {}. {}",
                             text, s_turn_n[0] != 0 ? s_by_turn[0] / s_turn_n[0] : 0.0, s_turn_n[1] != 0 ? s_by_turn[1] / s_turn_n[1] : 0.0,
                             s_step_n != 0 ? s_step / s_step_n : 0.0, parts, play[0], play[1], play[2], cpu.empty() ? "the processor's time by thread: not read yet" : cpu,
                             gpu_text());
            } else {
                for (auto& ns : s_play_ns) {
                    ns.store(0, std::memory_order_relaxed);
                }
            }
            s_where_sum_count = 0;
            s_by_turn[0] = s_by_turn[1] = s_step = 0.0;
            s_turn_n[0] = s_turn_n[1] = s_step_n = s_play_frames = 0;
            s_n = s_over11 = s_over22 = s_over33 = 0;
            s_sum = s_max = 0.0;
            std::scoped_lock _{ s_text_mtx };
            s_pace_text = text;
        }
    }
    s_last_draws = s_draws.exchange(0);
    s_last_large_sets = s_large_sets.exchange(0);
    {
        const uint32_t draws = s_game_draws.exchange(0, std::memory_order_relaxed);
        s_last_game_draws.store(draws, std::memory_order_relaxed);
        if (draws >= 256) {
            s_drawing_seen.store(true, std::memory_order_relaxed);
            s_frames_no_drawing.store(0, std::memory_order_relaxed);
        } else if (s_frames_no_drawing.load(std::memory_order_relaxed) < 1000000) {
            s_frames_no_drawing.fetch_add(1, std::memory_order_relaxed);
        }
        // For the record: the fewest and the most in a frame, now and then (the line between "a
        // video" and "the world" is drawn at 256).
        static uint32_t s_fewest = 0xFFFFFFFF, s_most = 0, s_frames = 0, s_under = 0;
        s_fewest = (std::min)(s_fewest, draws);
        s_most = (std::max)(s_most, draws);
        s_under += draws < 256 ? 1 : 0;
        if (++s_frames >= 3000) {
            spdlog::info("[SceneTwin] the game's own drawing calls a frame over the last {} frames (counted in lots of 64): fewest {}, most {}; frames with fewer than 256: {}",
                         s_frames, s_fewest, s_most, s_under);
            s_fewest = 0xFFFFFFFF;
            s_most = s_frames = s_under = 0;
        }
    }
    s_last_scene_sets = s_scene_sets.exchange(0);
    s_last_dispatches = s_dispatches.exchange(0);
    s_last_copies = s_copies.exchange(0);
    s_last_clears = s_clears.exchange(0);
    s_last_syncs = s_syncs.exchange(0);
    s_last_held = s_held.exchange(0);
    s_last_patched = s_patched.exchange(0);
    s_last_patched_other = s_patched_other.exchange(0);
    s_last_solid_draws = s_solid_draws.exchange(0);
    s_last_solid_unchanged = s_solid_unchanged.exchange(0);
    s_last_solid_no_object = s_solid_no_object.exchange(0);
    if (context != nullptr) {
        fix_twin_motion(context, true);
    }
    s_last_motion_fixes = s_motion_fixes.exchange(0);
    s_last_other_failed = s_other_failed.exchange(0);
    for (int i = 0; i < 4; ++i) {
        s_last_other_why[i] = s_other_why[i].exchange(0);
    }
    s_last_depth_only_draws = s_depth_only_draws.exchange(0);
    s_last_move_borrowed = s_move_borrowed.exchange(0);
    s_last_planes_moved = s_planes_moved.exchange(0);
    s_last_points_moved = s_points_moved.exchange(0);
    s_last_latest_used = s_latest_used.exchange(0);
    s_last_ui_shifted = s_ui_shifted.exchange(0);
    s_last_ui_kept = s_ui_kept.exchange(0);
    s_last_ui_hidden = s_ui_hidden.exchange(0);
    s_last_ui_marker_steps = s_ui_marker_steps.exchange(0);
    s_last_ui_painted = s_ui_painted.exchange(0);
    if (s_last_ui_painted.load() != 0 && context != nullptr) {
        // For the record, every ten seconds or so: how many markers, moved how far.
        static uint32_t s_painted_frames = 0;
        const uint32_t at = s_painted_frames++ % 400;
        if (at < 6) {
            const bool was = std::exchange(t_inside, true);
            const auto r = markerpaint::report(context); // (what it hands back is a few frames old)
            t_inside = was;
            if (at == 5 && r.have) {
                MarksView marks{};
                {
                    std::scoped_lock _{ s_marks_mtx };
                    marks = s_marks;
                }
                spdlog::info("[SceneTwin] the markers on what they mark: {} found ({} at the distance of what the game says they mark, {} of an outlined person, {} of someone in plain view, {} too large to be one, "
                             "left far away), {:.1f} to {:.1f} pixels between the eyes; the game's camera is {:.2f} m to the right of the game's eye, {:.2f} up, {:.2f} back; marker steps "
                             "that could not be drawn from there so far: {}; the game told of {} markers, {} frame(s) back, drawn at most {:.1f} pixels beside the line to their targets: {}",
                             r.found, r.told, r.outlined, r.people, r.too_large, r.least, r.most, marks.eyes.drawn_from[0], marks.eyes.drawn_from[1], marks.eyes.drawn_from[2],
                             s_marker_unmoved.load(), s_told_count.load(), s_told_age.load(), s_told_beside.load(), told_text(s_marks_w, s_marks_h));
            }
        }
    }
    s_last_ui_untouched = s_ui_untouched.exchange(0);
    s_last_depth_shared = s_depth_shared.exchange(0);
    s_last_motion_late = s_motion_late.exchange(0);
    s_last_second_tail = s_second_tail.exchange(0);
    s_last_replayed_lists = s_replayed_lists.exchange(0);
    s_last_replayed_steps = s_replayed_steps.exchange(0);
    s_last_solid_lost = s_solid_lost.exchange(0);
    s_last_eye_unknown = s_eye_unknown.exchange(0);
    s_last_eye_kept = s_eye_kept.exchange(0);
    s_last_flat_steps = s_flat_steps.exchange(0);
    s_last_bars_left_out = s_bars_left_out.exchange(0);
    if (const uint64_t largest = s_frame_largest.exchange(0); largest != 0) {
        const UINT w = (UINT)(largest >> 32), h = (UINT)largest;
        if ((uint64_t)w * h < (uint64_t)s_scene_w.load() * s_scene_h.load()) {
            if (++s_smaller_frames >= 4) {
                spdlog::info("[SceneTwin] the scene is now drawn at {} x {} (was {} x {})", w, h, s_scene_w.load(), s_scene_h.load());
                s_scene_w = w;
                s_scene_h = h;
                s_smaller_frames = 0;
            }
        } else {
            s_smaller_frames = 0;
        }
    }
    s_last_replay_copies = s_replay_copies.exchange(0);
    s_last_scene_copied = s_scene_copied.exchange(0);
    s_exec_shift_ok = false; // the next frame's command lists say how far things move between its eyes
    s_exec_index = 0;
    if (s_record_state.load() == 2) {
        s_record_state = 0;
        std::scoped_lock _{ s_record_mtx };
        spdlog::info("[SceneTwin] what one frame did with the solid world's pictures ({} lines):", s_record.size());
        for (const auto& line : s_record) {
            spdlog::info("[SceneTwin]   {}", line);
        }
        s_record.clear();
    }
    if (s_stereo.load() && s_enabled.load() && s_records_wanted.load() > 0 && (s_presents % 300 == 0 || s_record_now.exchange(false))) {
        --s_records_wanted;
        s_record_state = 2;
    }
    s_last_counters_set = s_counters_set.exchange(0);
    if (device == nullptr || context == nullptr || backbuffer == nullptr) {
        return;
    }
    {
        D3D11_TEXTURE2D_DESC bd{};
        backbuffer->GetDesc(&bd);
        s_screen_w = bd.Width;
        s_screen_h = bd.Height;
        s_finished_raw.store(backbuffer, std::memory_order_relaxed);
    }
    if (s_presents % 300 == 0) {
        // How much graphics-card memory the game (with the mod in it) holds, against what Windows allows it.
        ComPtr<IDXGIDevice> dxgi_device{};
        ComPtr<IDXGIAdapter> adapter{};
        ComPtr<IDXGIAdapter3> adapter3{};
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) && SUCCEEDED(dxgi_device->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter.As(&adapter3)) && SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
            char text[160]{};
            snprintf(text, sizeof(text), "Graphics-card memory in use by the game: %llu MB of %llu MB allowed", (unsigned long long)(info.CurrentUsage >> 20),
                     (unsigned long long)(info.Budget >> 20));
            std::scoped_lock _{ s_text_mtx };
            s_memory_text = text;
        }
    }
    if (s_presents % 600 == 0) {
        forget_unplayed();
        if (s_enabled.load()) {
            spdlog::info("[SceneTwin] {}", status());
        } else {
            std::scoped_lock _{ s_text_mtx };
            if (!s_memory_text.empty()) {
                spdlog::info("[SceneTwin] (switched off) {}. {}.", s_memory_text, s_pace_text);
            }
        }
    }
    Guard guard{};
    if (s_uses_armed.exchange(false)) {
        {
            std::scoped_lock _{ s_uses_mtx };
            s_uses.clear();
            s_contents.clear();
            s_written_any.clear();
            s_camera_lines.clear();
        }
        if (!s_uses_keep_shadows.exchange(false)) {
            ++s_uses_generation;
        }
        s_uses_left = 5;
    } else if (s_uses_left.load() > 0 && --s_uses_left == 0) {
        write_uses();
    }
    // The comparison waits until the menu has been closed for a moment: the menu is drawn into the
    // finished picture by the mod, and only into the original.
    s_compare_quiet = menu_open ? 0 : s_compare_quiet + 1;
    if (s_compare_restart.exchange(false) && s_compare_quiet > 29) {
        s_compare_quiet = 0;
    }
    ++s_notes_frame;
    const bool light_compare = s_compare_light.load(std::memory_order_relaxed);
    if (s_want_compare.load() && s_compare_quiet == 30 && !light_compare) {
        // With every save: five frames of the repeated steps, with what each reads and writes
        // (vr_capture\\twin_uses_<n>.*). What the contexts have kept of the game's buffers stays.
        number_saves_on();
        s_uses_keep_shadows = true;
        s_uses_armed = true;
        s_hud_note = true; // and the HUD's own colour and depth pictures (save_hud_pictures)
    }
    if (s_want_compare.load() && s_compare_quiet >= 43 && s_compare_quiet < 45 && s_notes_state.load() == 0 && !light_compare) {
        {
            std::scoped_lock _{ s_notes_mtx };
            s_notes.clear();
        }
        s_notes_state = 2;
    }
    if (s_want_compare.load() && s_compare_quiet == 43 && !light_compare) {
        cloudrecord::request(s_compare_set + 1); // what the clouds' steps are given (vr_capture\\clouds_<n>.*)
    }
    cloudrecord::on_present(context);
    if (s_want_compare.load() && s_compare_quiet >= 45) {
        s_want_compare = false;
        if (!light_compare) {
            save_hud_pictures(device, context);
        }
        compare_all(device, context, backbuffer);
        if (s_notes_state.exchange(0) == 2) {
            write_depth_notes();
        }
    }
    if (s_show_twin.load() && s_enabled.load()) {
        if (auto* h = get_holder(backbuffer)) {
            context->CopyResource(backbuffer, h->twin.Get());
            h->Release();
        }
    }
}

bool scenetwin::inside() {
    return t_inside;
}

scenetwin::Guard::Guard() : previous{ t_inside } {
    t_inside = true;
}

scenetwin::Guard::~Guard() {
    t_inside = previous;
}

// ---- drawing threads: state --------------------------------------------------------------------
void scenetwin::on_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth) {
    auto* t = track_of(context);
    if (t == nullptr) {
        return;
    }
    if (count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        return;
    }
    if (targets != nullptr && count >= 5 && targets[0] != nullptr && s_enabled.load(std::memory_order_relaxed)) {
        // A set of five or more: if it is a large one it is the main view's, and tells the size the
        // scene is drawn at and which depth goes with it (needed below whatever the mode).
        ComPtr<ID3D11Resource> r{};
        targets[0]->GetResource(&r);
        D3D11_RESOURCE_DIMENSION dim{};
        if (r != nullptr) {
            r->GetType(&dim);
        }
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC d{};
            static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
            if (d.Width >= 640 && d.SampleDesc.Count == 1 && d.ArraySize == 1) {
                s_large_sets.fetch_add(1, std::memory_order_relaxed);
            }
            if (d.Width >= 640 && d.SampleDesc.Count == 1 && d.ArraySize == 1 && main_view_set(d.Width, d.Height)) {
                s_scene_sets.fetch_add(1, std::memory_order_relaxed);
                // The solid world's own set (colour, 8-bit normals, the motion picture, ...): note
                // its motion picture here, whatever the mode. (Until 29 Nov it was noted only further
                // down, where a set is left to one eye; a set drawn for both eyes never gets there,
                // so the other eye's motion picture was never put right: 0 times a frame in the log.)
                if (count > 2 && targets[1] != nullptr && targets[2] != nullptr) {
                    D3D11_RENDER_TARGET_VIEW_DESC m0{}, m1{}, m2{};
                    targets[0]->GetDesc(&m0);
                    targets[1]->GetDesc(&m1);
                    targets[2]->GetDesc(&m2);
                    if (m0.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && m1.Format == DXGI_FORMAT_R8G8B8A8_UNORM && m2.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                        ComPtr<ID3D11Resource> mr{};
                        targets[2]->GetResource(&mr);
                        ComPtr<ID3D11Texture2D> motion{};
                        if (mr != nullptr && s_scene_motion_raw.load(std::memory_order_relaxed) != mr.Get() && SUCCEEDED(mr.As(&motion))) {
                            D3D11_TEXTURE2D_DESC md{};
                            motion->GetDesc(&md);
                            if (md.Width == d.Width && md.Height == d.Height && md.SampleDesc.Count == 1 && md.ArraySize == 1) {
                                std::scoped_lock _{ s_scene_mtx };
                                s_scene_motion = motion;
                                s_scene_motion_raw.store(mr.Get(), std::memory_order_relaxed);
                                s_motion_noted.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                if (depth != nullptr) {
                    ComPtr<ID3D11Resource> dr{};
                    depth->GetResource(&dr);
                    ComPtr<ID3D11Texture2D> texture{};
                    if (dr != nullptr && s_scene_depth_raw.load(std::memory_order_relaxed) != dr.Get() && SUCCEEDED(dr.As(&texture))) {
                        D3D11_TEXTURE2D_DESC dd{};
                        texture->GetDesc(&dd);
                        if (dd.Width == d.Width && dd.Height == d.Height && dd.SampleDesc.Count == 1) {
                            // With the solid world drawn for both eyes, only its own set (colour,
                            // 8-bit normals, ...) says which depth is the scene's: another set of
                            // five (the water's, by the look of it) comes with a depth of its own.
                            D3D11_RENDER_TARGET_VIEW_DESC v0{}, v1{};
                            targets[0]->GetDesc(&v0);
                            if (count > 1 && targets[1] != nullptr) {
                                targets[1]->GetDesc(&v1);
                            }
                            const bool own = v0.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && v1.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
                            const auto* was = s_scene_depth_raw.load(std::memory_order_relaxed);
                            const bool take = own || was == nullptr || !replay_on();
                            if (s_depth_rivals.fetch_add(1, std::memory_order_relaxed) < 16) {
                                std::string formats{};
                                for (unsigned i = 0; i < count && i < 8; ++i) {
                                    D3D11_RENDER_TARGET_VIEW_DESC v{};
                                    if (targets[i] != nullptr) {
                                        targets[i]->GetDesc(&v);
                                    }
                                    formats += (i != 0 ? " " : "") + std::to_string((int)v.Format);
                                }
                                auto* dh = get_holder(dr.Get());
                                spdlog::info("[SceneTwin] a set of pictures of the scene's size selected with another depth than the one noted as the scene's: formats {}, "
                                             "{}, depth {:p} (the scene's was {:p}), that depth {} a twin, format {}, bind 0x{:x}; {}",
                                             formats, t->immediate ? "drawn directly" : "in a list", (void*)dr.Get(), (void*)was, dh != nullptr ? "has" : "has no",
                                             (int)dd.Format, dd.BindFlags, take ? "taken as the scene's depth" : "NOT taken as the scene's depth");
                                if (dh != nullptr) {
                                    dh->Release();
                                }
                            }
                            if (take) {
                                std::scoped_lock _{ s_scene_mtx };
                                s_scene_depth = texture;
                                s_scene_depth_raw.store(dr.Get(), std::memory_order_relaxed);
                            }
                        }
                    }
                }
            }
        }
    }
    t->mode = classify(count, targets, depth);
    if (t->note_target_count < 6 && !t->immediate) {
        Track::NoteTarget nt{};
        ComPtr<ID3D11Resource> r{};
        for (unsigned i = 0; i < count && i < 8 && targets != nullptr; ++i) {
            if (targets[i] != nullptr) {
                ++nt.colours;
                if (r == nullptr) {
                    targets[i]->GetResource(&r);
                }
            }
        }
        nt.depth = depth != nullptr;
        if (r == nullptr && depth != nullptr) {
            depth->GetResource(&r);
        }
        ComPtr<ID3D11Texture2D> picture{};
        if (r != nullptr && SUCCEEDED(r.As(&picture))) {
            D3D11_TEXTURE2D_DESC d{};
            picture->GetDesc(&d);
            nt.w = d.Width;
            nt.h = d.Height;
            nt.format = (uint32_t)d.Format;
            bool seen = false;
            for (uint32_t i = 0; i < t->note_target_count; ++i) {
                const auto& o = t->note_targets[i];
                seen = seen || (o.w == nt.w && o.h == nt.h && o.format == nt.format && o.colours == nt.colours && o.depth == nt.depth);
            }
            if (!seen) {
                t->note_targets[t->note_target_count++] = nt;
            }
        }
    }
    if (t->mode == SKIP && depth != nullptr && replay_on()) {
        bool colours = false;
        for (unsigned i = 0; targets != nullptr && i < count && i < 8; ++i) {
            colours = colours || targets[i] != nullptr;
        }
        if (!colours) {
            ComPtr<ID3D11Resource> dr{};
            depth->GetResource(&dr);
            ComPtr<ID3D11Texture2D> texture{};
            if (dr != nullptr && SUCCEEDED(dr.As(&texture))) {
                D3D11_TEXTURE2D_DESC dd{};
                texture->GetDesc(&dd);
                if (dd.Width == s_scene_w.load(std::memory_order_relaxed) && dd.Height == s_scene_h.load(std::memory_order_relaxed) && dd.SampleDesc.Count == 1) {
                    s_depth_missed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    t->om_uav_count = 0; // selecting pictures this way drops any unordered-access outputs
    t->pending_dsv.Reset();
    t->pending_seen.Reset();
    t->solid_ready = false;
    if (t->mode == SOLID) {
        // The twins the second drawing of every step goes into, made (and noted as used) once here.
        Guard guard{};
        snprintf(t_why, sizeof(t_why), "the solid world, drawn for the other eye too");
        bool ok = s_enabled.load(std::memory_order_relaxed);
        const bool replay = replay_on() && !t->immediate;
        const auto keep = [&](Holder* h) {
            if (replay && !contains(t->solid_holders, h)) {
                h->AddRef();
                t->solid_holders.push_back(h);
            }
        };
        for (unsigned i = 0; i < 8; ++i) {
            t->solid_orig[i].Reset();
            t->solid_twin[i].Reset();
            if (ok && targets != nullptr && i < count && targets[i] != nullptr) {
                if (auto* l = link_for(context, targets[i], *t, true, t_why)) {
                    t->solid_orig[i] = targets[i];
                    t->solid_twin[i] = static_cast<ID3D11RenderTargetView*>(l->twin.Get());
                    keep(l->holder);
                    l->Release();
                } else {
                    ok = false;
                }
            }
        }
        t->solid_orig_dsv.Reset();
        t->solid_twin_dsv.Reset();
        if (ok && depth != nullptr) {
            if (auto* l = link_for(context, depth, *t, true, t_why)) {
                t->solid_orig_dsv = depth;
                t->solid_twin_dsv = static_cast<ID3D11DepthStencilView*>(l->twin.Get());
                keep(l->holder);
                l->Release();
            } else {
                ok = false;
            }
        }
        if (ok) {
            t->solid_ready = true; // (the second context gets the twins and the eye's shift: second_targets)
            return;
        }
        t->mode = SKIP; // could not be set up: shared, as before
    }
    const bool water = s_stereo.load(std::memory_order_relaxed) && s_enabled.load(std::memory_order_relaxed) && water_set(count, targets);
    if (water && !t->immediate) {
        t->water = true; // (told in the record of what a frame did with the solid world's pictures)
    }
    if (t->mode != SKIP || !s_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (targets != nullptr && count >= 5 && targets[0] != nullptr) {
        // A set of five or more pictures (the scene's size was settled above: main_view_set).
        if (s_stereo.load(std::memory_order_relaxed)) {
            // Geometry is drawn into these: mark them as the solid world's, and remember the depth.
            // (Only sets of the scene's own size: the game also draws small sets, for its cube maps.)
            const UINT scene_w = s_scene_w.load(std::memory_order_relaxed), scene_h = s_scene_h.load(std::memory_order_relaxed);
            const auto scene_sized = [&](ID3D11Resource* r, D3D11_TEXTURE2D_DESC& d) {
                D3D11_RESOURCE_DIMENSION rdim{};
                if (r == nullptr) {
                    return false;
                }
                r->GetType(&rdim);
                if (rdim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    return false;
                }
                static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
                return d.Width == scene_w && d.Height == scene_h && d.SampleDesc.Count == 1 && d.ArraySize == 1;
            };
            D3D11_TEXTURE2D_DESC first{};
            ComPtr<ID3D11Resource> r0{};
            targets[0]->GetResource(&r0);
            if (scene_sized(r0.Get(), first)) {
                for (unsigned i = 0; i < count && i < 8; ++i) {
                    if (targets[i] != nullptr) {
                        ComPtr<ID3D11Resource> r{};
                        targets[i]->GetResource(&r);
                        D3D11_TEXTURE2D_DESC d{};
                        if (scene_sized(r.Get(), d)) {
                            // Plain 8-bit pictures of these sets hold packed numbers (the normals
                            // before the decals, the motion picture, material values): texel for
                            // texel. The colour, the 10-bit normals, the glow: blended.
                            const bool motion = i == 2 && first.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && d.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
                            mark_scene(r.Get(), motion ? 3 : (uint8_t)((d.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? 2 : 1) | (water ? k_water_layer : 0)));
                            if (motion && s_scene_motion_raw.load(std::memory_order_relaxed) != r.Get()) {
                                ComPtr<ID3D11Texture2D> texture{};
                                if (SUCCEEDED(r.As(&texture))) {
                                    std::scoped_lock _{ s_scene_mtx };
                                    s_scene_motion = texture;
                                    s_scene_motion_raw.store(r.Get(), std::memory_order_relaxed);
                                }
                            }
                        }
                    }
                }
                if (depth != nullptr) {
                    ComPtr<ID3D11Resource> r{};
                    depth->GetResource(&r);
                    D3D11_TEXTURE2D_DESC d{};
                    if (scene_sized(r.Get(), d)) {
                        mark_scene(r.Get(), 1);
                        if (s_scene_depth_raw.load(std::memory_order_relaxed) != r.Get() && !replay_on()) {
                            ComPtr<ID3D11Texture2D> texture{};
                            if (SUCCEEDED(r.As(&texture))) {
                                std::scoped_lock _{ s_scene_mtx };
                                s_scene_depth = texture;
                                s_scene_depth_raw.store(r.Get(), std::memory_order_relaxed);
                            }
                        }
                    }
                }
            }
        }
    }
    // Steps that are not repeated are about to write these: note the ones that have twins.
    const auto note = [&](ID3D11View* view) {
        if (view == nullptr) {
            return;
        }
        ComPtr<ID3D11Resource> resource{};
        view->GetResource(&resource);
        if (auto* h = get_holder(resource.Get())) {
            note_write(*t, h, true, 2);
            h->Release();
        }
    };
    if (targets != nullptr) {
        for (unsigned i = 0; i < count && i < 8; ++i) {
            note(targets[i]);
        }
    }
    if (depth != nullptr) {
        // The depth only counts as written once a step comes that can write it (decals select it
        // just to be tested against): see check_pending.
        ComPtr<ID3D11Resource> resource{};
        depth->GetResource(&resource);
        if (maybe_twinned(resource.Get())) {
            t->pending_dsv = depth;
        }
    }
}

void scenetwin::on_output_uavs(ID3D11DeviceContext* context, unsigned start, unsigned count, ID3D11UnorderedAccessView* const* uavs, const unsigned* counts) {
    auto* t = track_of(context);
    if (t == nullptr || count == D3D11_KEEP_UNORDERED_ACCESS_VIEWS) {
        return;
    }
    t->om_uav_start = start;
    t->om_uav_count = std::min(count, 8u);
    if (!s_enabled.load(std::memory_order_relaxed) || uavs == nullptr || counts == nullptr || count == 0 || count > 8) {
        return;
    }
    // Where the game sets a hidden counter, set the twin's to the same value at the same point:
    // select the twins once with those values, then the originals again, keeping theirs.
    Guard guard{};
    ID3D11UnorderedAccessView* with_twins[8]{};
    UINT values[8]{}, keep[8]{};
    Link* links[8]{};
    bool any = false;
    for (unsigned i = 0; i < count; ++i) {
        with_twins[i] = uavs[i];
        values[i] = keep[i] = 0xFFFFFFFF;
        if (uavs[i] != nullptr && counts[i] != 0xFFFFFFFF) {
            links[i] = link_for(context, uavs[i], *t, false, "");
            if (links[i] != nullptr && links[i]->has_counter) {
                with_twins[i] = static_cast<ID3D11UnorderedAccessView*>(links[i]->twin.Get());
                values[i] = counts[i];
                any = true;
            }
        }
    }
    if (any) {
        auto* x = (t->second_live && t->second != nullptr) ? t->second.Get() : context; // where the repeated steps are issued
        x->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, start, count, with_twins, values);
        x->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, start, count, uavs, keep);
    }
    for (unsigned i = 0; i < count; ++i) {
        if (links[i] != nullptr) {
            if (values[i] != 0xFFFFFFFF) {
                links[i]->counter_generation.store(s_generation.load(), std::memory_order_relaxed);
                ++s_counters_set;
            }
            links[i]->Release();
        }
    }
}

void scenetwin::on_compute_uavs(ID3D11DeviceContext* context, unsigned start, unsigned count, ID3D11UnorderedAccessView* const* uavs, const unsigned* counts) {
    if (!s_enabled.load(std::memory_order_relaxed) || uavs == nullptr || counts == nullptr) {
        return;
    }
    auto* t = track_of(context);
    if (t == nullptr) {
        return;
    }
    Guard guard{};
    for (unsigned i = 0; i < count; ++i) {
        if (uavs[i] == nullptr || counts[i] == 0xFFFFFFFF) {
            continue;
        }
        // The game sets this output's hidden counter. If it has a twin, set the twin's to the same
        // value at the same point: select the twin once with that value, then the original again,
        // keeping its own.
        auto* l = link_for(context, uavs[i], *t, false, "");
        if (l == nullptr) {
            continue;
        }
        if (l->has_counter) {
            auto* twin = static_cast<ID3D11UnorderedAccessView*>(l->twin.Get());
            auto* original = uavs[i];
            const UINT keep = 0xFFFFFFFF;
            auto* x = (t->second_live && t->second != nullptr) ? t->second.Get() : context; // where the repeated steps are issued
            x->CSSetUnorderedAccessViews(start + i, 1, &twin, &counts[i]);
            x->CSSetUnorderedAccessViews(start + i, 1, &original, &keep);
            l->counter_generation.store(s_generation.load(), std::memory_order_relaxed);
            ++s_counters_set;
        }
        l->Release();
    }
}

void scenetwin::on_clear_state(ID3D11DeviceContext* context) {
    if (auto* t = track_of(context)) {
        reset_state(*t);
    }
}

void scenetwin::on_finish(ID3D11DeviceContext* context, ID3D11CommandList* list, bool state_kept) {
    auto* t = track_of(context);
    if (t == nullptr) {
        return;
    }
    if (list != nullptr && s_trip_thread.load(std::memory_order_relaxed)) {
        // Mode numbers: 0 repeated for the other eye, 1 left to the game's eye alone, 2 the solid world.
        char text[160];
        snprintf(text, sizeof(text), "%u drawing steps (%u of the solid world, %u repeated, %u left alone), %u compute steps", t->note_draws[0] + t->note_draws[1] + t->note_draws[2],
                 t->note_draws[2], t->note_draws[0], t->note_draws[1], t->note_dispatches);
        std::string note{ text };
        if (t->note_target_count != 0) {
            note += "; draws into";
            for (uint32_t i = 0; i < t->note_target_count; ++i) {
                const auto& o = t->note_targets[i];
                snprintf(text, sizeof(text), " %ux%u fmt%u (%u colour%s)", o.w, o.h, o.format, o.colours, o.depth ? "+depth" : "");
                note += text;
            }
        }
        if (t->note_cs_count != 0) {
            note += "; compute shaders";
            for (uint32_t i = 0; i < t->note_cs_count; ++i) {
                snprintf(text, sizeof(text), " %016llx", (unsigned long long)t->note_cs[i]);
                note += text;
            }
        }
        std::scoped_lock _{ s_list_notes_mtx };
        if (s_list_notes.size() > 2000) {
            s_list_notes.clear(); // lists finished and never played
        }
        s_list_notes[list] = std::move(note);
    }
    t->note_draws[0] = t->note_draws[1] = t->note_draws[2] = 0;
    t->note_dispatches = 0;
    for (auto& r : t->reach) {
        r = {};
    }
    t->note_target_count = 0;
    t->note_cs_count = 0;
    // Finding the freeze: the marks put into the two lists while they were recorded. The steps
    // after the last mark go along as a mark without a query.
    std::vector<FindMark> find_game{}, find_ours{};
    for (int k = 0; k < 2; ++k) {
        auto& out = k == 0 ? find_game : find_ours;
        out.swap(t->find_marks[k]);
        if (t->find_steps[k] != 0) {
            FindMark rest{};
            rest.step = t->find_steps[k];
            rest.steps.swap(t->find_since[k]);
            rest.args.swap(t->find_args[k]);
            out.push_back(std::move(rest));
        }
        t->find_since[k].clear();
        t->find_args[k].clear();
        t->find_steps[k] = 0;
    }
    t->arg_slots = 0;
    if (!state_kept) {
        crop_reset(*t); // (the context's settings are Direct3D's own again)
    }
    if (!find_game.empty() && list != nullptr) {
        std::scoped_lock _{ s_find_mtx };
        if (s_find_game.size() > 2000) {
            s_find_game.clear(); // lists finished and never played
        }
        s_find_game[list] = std::move(find_game);
    }
    float shift = 0.0f;
    const bool have_shift = s_camera.load(std::memory_order_relaxed) && list_shift(*t, shift);
    t->lean_pass_orig = nullptr;
    // Our second list for this one, finished alongside it (dropped if it holds nothing but settings).
    ComPtr<ID3D11CommandList> second_list{};
    if (t->second_live && t->second != nullptr) {
        Guard guard{};
        if (t->kept_count != 0 && state_kept) {
            // Speed-ups, level 5: nothing of a repeated step's stays selected from one list to the
            // next (and no reference to anything of the game's is held past the list's end).
            kept_settle(*t, t->second.Get(), true);
        }
        t->second->FinishCommandList(state_kept ? TRUE : FALSE, &second_list);
        if (!state_kept) {
            kept_drop_all(*t);
        }
        if (t->second_steps == 0 || list == nullptr) {
            second_list.Reset();
        }
    }
    t->second_steps = 0;
    t->time_kind = -1;
    const bool pure_solid = t->has_solid && t->solid_left != 0 && second_list != nullptr; // (the name is from the earlier attempt)
    if (!pure_solid) {
        s_solid_lost += t->solid_left; // drawn on a second context whose list is not going to be played
    }
    const uint32_t solid_steps = t->solid_left;
    std::vector<Holder*> solid_holders{};
    solid_holders.swap(t->solid_holders);
    t->list_written.clear();
    ++t->list_ordinal;
    float eye_value[2]{};
    bool have_eye = false;
    if (pure_solid) {
        float unused = 0.0f;
        list_shift(*t, unused);
        if (t->have_move) {
            eye_value[0] = -t->move_proj[0] * t->move_view[0];
            eye_value[1] = -t->move_proj[5] * t->move_view[1];
            have_eye = true;
        }
    }
    t->has_solid = t->has_other = t->vs_zero = false;
    t->solid_left = t->solid_lean = 0;
    const bool water = t->water;
    const bool depth_values = t->depth_values;
    t->water = false;
    t->depth_values = false;
    t->have_shift = false;
    t->have_move = false;
    if (s_camera.load(std::memory_order_relaxed)) {
        auto& shadow = shadow_of(*t);
        shadow.written_now.clear();
        ++shadow.list_number; // what was written up to here belongs to the list that ends here
    }
    std::vector<std::pair<char, uint64_t>> watch_shaders{};
    watch_shaders.swap(t->watch_shaders);
    const uint32_t watch_repeats = t->watch_repeats;
    t->watch_repeats = 0;
    if (!t->uses.empty() || !t->writes.empty() || have_shift || water || pure_solid || second_list != nullptr) {
        auto* m = new Meta{};
        m->second = second_list;
        m->watch_shaders.swap(watch_shaders);
        m->watch_repeats = watch_repeats;
        m->find_marks.swap(find_ours);
        m->pure_solid = pure_solid;
        m->solid_steps = solid_steps;
        m->have_eye = have_eye;
        m->eye_value[0] = eye_value[0];
        m->eye_value[1] = eye_value[1];
        if (pure_solid) {
            m->solid_holders.swap(solid_holders);
        }
        m->uses.swap(t->uses);
        m->write_first.swap(t->write_first);
        t->write_first.clear();
        m->writes.swap(t->writes);
        m->have_shift = have_shift;
        m->shift = shift;
        m->water = water;
        m->depth_values = depth_values;
        if (list == nullptr) {
            release_meta(m);
        } else {
            Meta* old = nullptr;
            {
                std::scoped_lock _{ s_meta_mtx };
                m->present = s_presents;
                auto& slot = s_metas[list];
                old = slot;
                slot = m;
                s_meta_count = (uint32_t)s_metas.size();
            }
            if (old != nullptr) {
                release_meta(old);
            }
        }
    }
    for (auto* h : solid_holders) {
        h->Release();
    }
    if (!state_kept) {
        reset_state(*t);
    }
    // A second context starts (or stops) recording between two lists, when the game's context has
    // just been put back to its starting state and ours can be the same.
    if (!t->immediate && !state_kept) {
        const bool want = replay_on();
        if (want && t->second == nullptr) {
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            if (SUCCEEDED(device->CreateDeferredContext(0, &t->second)) && s_second_made.fetch_add(1) < 12) {
                spdlog::info("[SceneTwin] second context {} made (for the game's recording context {:x})", s_second_made.load(), (uintptr_t)context);
            }
        }
        const bool live = want && t->second != nullptr;
        if (live != t->second_live) {
            t->second_live = live;
            if (live) {
                ++s_second_live;
            } else {
                --s_second_live;
            }
        }
    }
}

void scenetwin::before_execute(ID3D11DeviceContext* context, ID3D11CommandList* list) {
    // (The pace line's clock: this function's own time, and from its end the game's list's.)
    const Track* clocked = !t_inside && s_enabled.load(std::memory_order_relaxed) ? cached_track(context) : nullptr;
    PlayClock clock{ clocked != nullptr && clocked->immediate, 1 };
    if (s_prof.load(std::memory_order_relaxed) && !t_inside) {
        prof_begin(context); // the profile: the clock's reading one of the game's lists starts from
    }
    if (s_watch_frames.load(std::memory_order_relaxed) > 0 && !t_inside) {
        if (auto* t = track_of(context); t != nullptr && t->immediate) {
            spdlog::info("[SceneTwin] watch: about to play the GAME's list #{}", s_watch_lists.fetch_add(1, std::memory_order_relaxed) + 1);
            spdlog::default_logger()->flush();
        }
    }
    Meta* m = nullptr;
    if (s_meta_count.load(std::memory_order_relaxed) != 0) {
        std::scoped_lock _{ s_meta_mtx };
        const auto it = s_metas.find(list);
        if (it != s_metas.end()) {
            m = it->second;
        }
    }
    if (m == nullptr) {
        return;
    }
    auto* t = track_of(context);
    if (t != nullptr && !t->immediate) {
        // A command list played into another command list: its needs become that list's.
        for (auto* h : m->uses) {
            note_use(*t, h);
        }
        return;
    }
    ++s_exec_index;
    if (m->have_shift) {
        s_exec_shift = m->shift;
        s_exec_shift_ok = true;
        s_shown_shift.store(m->shift, std::memory_order_relaxed);
    }
    if (s_motion_fix_pending.load(std::memory_order_relaxed) && m->solid_steps == 0) {
        const auto* motion_raw = s_scene_motion_raw.load(std::memory_order_relaxed);
        for (auto* h : m->uses) {
            if (h->orig == motion_raw) {
                fix_twin_motion(context);
                break;
            }
        }
    }
    if (s_hold_frames.load(std::memory_order_relaxed) > 0) {
        return; // the hold: our list is not going to be played, nothing of ours needs bringing up to date
    }
    // Twins this list uses whose originals were written by steps that are not repeated: bring them
    // up to date now.
    Holder* need[256]{};
    size_t n = 0;
    const bool skip_written = speedup(scenetwin::k_fewer_copies);
    for (auto* h : m->uses) {
        if (needs_sync(h) && n < 256) {
            if (skip_written && contains(m->write_first, h)) {
                s_sync_skipped.fetch_add(1, std::memory_order_relaxed); // our list fills it itself (level 3)
                continue;
            }
            need[n++] = h;
        }
    }
    if (n != 0) {
        sync_now(context, need, n);
    }
}

void scenetwin::after_execute(ID3D11DeviceContext* context, ID3D11CommandList* list, bool state_kept) {
    auto* t = track_of(context);
    const bool clocked = !t_inside && s_enabled.load(std::memory_order_relaxed) && t != nullptr && t->immediate;
    if (clocked && s_play_mark.time_since_epoch().count() != 0) {
        s_play_ns[0].fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - s_play_mark).count(), std::memory_order_relaxed);
    }
    PlayClock clock{ clocked, 2 };
    if (s_watch_frames.load(std::memory_order_relaxed) > 0 && !t_inside && t != nullptr && t->immediate) {
        Guard guard{};
        watch_wait(context, "the GAME's list", s_watch_lists.load(std::memory_order_relaxed));
    }
    if (s_enabled.load(std::memory_order_relaxed) && !t_inside && t != nullptr && t->immediate) {
        std::string note{};
        {
            std::scoped_lock _{ s_list_notes_mtx };
            if (const auto it = s_list_notes.find(list); it != s_list_notes.end()) {
                note = std::move(it->second);
                s_list_notes.erase(it);
            }
        }
        Guard guard{};
        if (find_on()) {
            std::vector<FindMark> marks{};
            {
                std::scoped_lock _{ s_find_mtx };
                if (const auto it = s_find_game.find(list); it != s_find_game.end()) {
                    marks = std::move(it->second);
                    s_find_game.erase(it);
                }
            }
            find_wait(context, false, note, marks);
        }
        trip_issue(context, false, 0, 0, nullptr, std::move(note));
    }
    if (s_meta_count.load(std::memory_order_relaxed) != 0) {
        Meta* m = nullptr;
        {
            std::scoped_lock _{ s_meta_mtx };
            const auto it = s_metas.find(list);
            if (it != s_metas.end()) {
                m = it->second;
                s_metas.erase(it);
                s_meta_count = (uint32_t)s_metas.size();
            }
        }
        if (m != nullptr) {
            std::string wrote{};
            const bool nested = t != nullptr && !t->immediate;
            for (auto* h : m->writes) {
                if (nested) {
                    note_write(*t, h, false);
                } else {
                    h->dirty.store(true, std::memory_order_relaxed);
                    if (h->scene.load(std::memory_order_relaxed) && recording()) {
                        wrote += " " + short_name(h->orig);
                    }
                }
            }
            if (m->depth_values) {
                if (nested) {
                    t->depth_values = true;
                }
            } else if (!wrote.empty()) {
                wrote += " [depth values not changed]";
            }
            if (!wrote.empty()) {
                record("list " + std::to_string(s_exec_index) + " (not repeated) wrote" + wrote + (m->water ? "  <- water" : ""));
            } else if (m->water && recording()) {
                record("list " + std::to_string(s_exec_index) + " drew water");
            }
            if (m->second != nullptr) {
                if (t != nullptr && t->immediate && !t_inside) {
                    play_second(context, *m, state_kept);
                } else {
                    s_solid_lost += m->solid_steps; // played into another list: ours is not (not seen so far)
                }
            }
            release_meta(m);
        }
    }
    if (t != nullptr && !state_kept) {
        reset_state(*t);
    }
}

// ---- the corners the lenses hide (31 Dec) --------------------------------------------------------
// The headset says which parts of each eye's picture its lenses hide: the corners, 10.8% of what an
// eye is shown with the author's Quest 3. Nothing need be drawn there.
// 1. Right after the game has emptied the scene's depth picture, those corners are filled with the
//    nearest distance there is, in each eye's (block_corners): whatever is drawn with a depth test
//    is not drawn there.
// 2. The lighting and the smoothing over time are drawn as 16-pixel squares out of lists. While
//    the corners are left out, the mod's own version of the two small vertex shaders that place the
//    squares puts those wholly in a corner outside the picture (squares_begin).
// 3. What both eyes share (the fog, how much of the sun is seen) is worked out from the GAME's eye's
//    distances, and the other eye does see what lies behind that eye's two inner corners. So those
//    two are drawn as ever (VR::tell_corners leaves them out of the shape). Emptying them too and
//    then mending the fog there was tried: the mending cost most of what all the corners give.
// All of it only while what neither eye is shown is left out too (s_crop_ok), not in the frames
// drawn whole, and not while both eyes show the game's own eye's picture.
namespace {
    struct Corners {
        uint32_t version{ 0 };
        std::vector<float> points[2]{};
        // Made for one size of the scene:
        uint32_t w{ 0 }, h{ 0 };
        ComPtr<ID3D11VertexShader> shape[2]{};
        UINT count[2]{};
        ComPtr<ID3D11ShaderResourceView> hidden[2]{}; // one pixel a 16-pixel square: 1 if all of it is hidden
        bool failed{ false };
    };
    std::mutex s_corners_mtx{};
    std::shared_ptr<Corners> s_corners{};
    std::atomic<uint32_t> s_corners_version{ 0 };
    std::atomic<bool> s_corners_now{ false };
    std::atomic<int> s_corners_how{ 2 }; // (2 is play; the rig: 1, 3)
    ComPtr<ID3D11DepthStencilState> s_corners_ds{};
    ComPtr<ID3D11RasterizerState> s_corners_rs{};
    ComPtr<ID3D11VertexShader> s_squares_vs[2]{};
    bool s_squares_tried{ false };
    thread_local int t_squares{ 0 }; // the drawing step under way places squares (shaderlist::Use::squares)
    thread_local ID3D11VertexShader* t_squares_vs{ nullptr };
    thread_local ID3D11ShaderResourceView* t_squares_in{ nullptr };

    // What the game's two shaders do (c3fcbe59a0f525f8, 69ced0ed8b29de90, read from their listings), and the test.
    const char k_squares_code[] = R"(
cbuffer Game : register(b8) { uint4 u[8]; };
Texture2D<float> hidden : register(t0);
bool left_out(float2 a, float2 step) {
    uint w, h;
    hidden.GetDimensions(w, h);
    float least = 1;
    [unroll] for (uint i = 0; i < 4; ++i) {
        const float2 at = a + step * float2((i & 1) ? 0.75 : 0.25, (i >> 1) ? 0.75 : 0.25);
        least = min(least, hidden.Load(int3(int2(floor(float2(at.x * 0.5 + 0.5, 0.5 - at.y * 0.5) * float2(w, h))), 0)));
    }
    return least > 0.5;
}
#if LIGHTING
Texture2D<uint2> kinds : register(t109);
StructuredBuffer<uint> list : register(t110);
void main(uint v : SV_VertexID, uint n : SV_InstanceID, out float4 position : SV_Position, out nointerpolation uint4 o : TEXCOORD0) {
    const uint across = u[2].x;
    const uint square = list[n + u[1].x * u[2].x * u[2].y];
    const float over = asfloat(u[7].x);
    const float4 place = asfloat(u[4]);
#else
StructuredBuffer<uint> list : register(t109);
void main(uint v : SV_VertexID, uint n : SV_InstanceID, out float4 position : SV_Position) {
    const uint across = u[0].y;
    const uint square = list[n + u[0].x * u[0].y * u[0].z];
    const float over = asfloat(u[1].x);
    const float4 place = asfloat(u[2]);
#endif
    const uint y = (uint)((square + 0.5) * over);
    const uint x = square - y * across;
    position = float4((float2(uint2(v & 1, v >> 1) + uint2(x, y))) * place.xy + place.zw, 0, 1);
    if (left_out(float2(x, y) * place.xy + place.zw, place.xy)) {
        position = float4(-3, -3, 0, 1);
    }
#if LIGHTING
    const uint2 kind = kinds.Load(int3(x, y, 0));
    o = uint4(firstbithigh(kind.x & 15), (((kind.x >> 8) & 255) << 16) + ((kind.x >> 16) & 255), kind.x, kind.y);
#endif
}
)";

    bool in_corner(const std::vector<float>& p, float x, float y) {
        for (size_t i = 0; i + 5 < p.size(); i += 6) {
            const auto side = [&](size_t a, size_t b) { return (p[b] - p[a]) * (y - p[a + 1]) - (x - p[a]) * (p[b + 1] - p[a + 1]); };
            const float s0 = side(i, i + 2), s1 = side(i + 2, i + 4), s2 = side(i + 4, i);
            constexpr float e = 1e-6f; // (points on the line between two triangles belong to both)
            if ((s0 >= -e && s1 >= -e && s2 >= -e) || (s0 <= e && s1 <= e && s2 <= e)) {
                return true;
            }
        }
        return false;
    }

    // The corners as they are now, ready for this size of the scene (nullptr: not in use, or it could not be done).
    std::shared_ptr<Corners> corners_ready(ID3D11DeviceContext* context) {
        const uint32_t w = s_scene_w.load(std::memory_order_relaxed), h = s_scene_h.load(std::memory_order_relaxed);
        std::scoped_lock _{ s_corners_mtx };
        auto c = s_corners;
        if (c == nullptr || c->failed || w < 64 || h < 64) {
            return nullptr;
        }
        if (c->w == w && c->h == h) {
            return c;
        }
        // Another size: a new one, since other threads may still be using the old one's.
        auto made = std::make_shared<Corners>();
        made->version = c->version;
        made->points[0] = c->points[0];
        made->points[1] = c->points[1];
        made->w = w;
        made->h = h;
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);
        const uint32_t tw = (w + 15) / 16, th = (h + 15) / 16;
        std::vector<uint8_t> all[2]{}, any[2]{};
        double hidden_part[2]{};
        const auto picture = [&](const std::vector<uint8_t>& squares, ComPtr<ID3D11ShaderResourceView>& view) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = tw;
            d.Height = th;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_IMMUTABLE;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const D3D11_SUBRESOURCE_DATA data{ squares.data(), tw, 0 };
            ComPtr<ID3D11Texture2D> texture{};
            return SUCCEEDED(device->CreateTexture2D(&d, &data, &texture)) && SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &view));
        };
        for (int eye = 0; eye < 2 && !made->failed; ++eye) {
            const auto& p = made->points[eye];
            if (eye == 0 || made->shape[0] != nullptr) {
                std::string code = "static const float2 P[" + std::to_string(p.size() / 2) + "] = {";
                char text[48]{};
                for (size_t i = 0; i + 1 < p.size(); i += 2) {
                    snprintf(text, sizeof(text), "%sfloat2(%.5f,%.5f)", i == 0 ? "" : ",", p[i], p[i + 1]);
                    code += text;
                }
                code += "};\nfloat4 main(uint id : SV_VertexID) : SV_Position { return float4(P[id], 1, 1); }\n";
                ComPtr<ID3DBlob> blob{}, errors{};
                made->failed = FAILED(D3DCompile(code.c_str(), code.size(), "corners", nullptr, nullptr, "main", "vs_5_0", 0, 0, &blob, &errors)) ||
                               FAILED(device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &made->shape[eye]));
                made->count[eye] = (UINT)(p.size() / 2);
                if (made->failed) {
                    spdlog::error("[SceneTwin] the corners: the mod's own drawing step could not be made ({})", errors != nullptr ? (const char*)errors->GetBufferPointer() : "no reason given");
                    break;
                }
            }
            std::vector<uint8_t> at((size_t)(tw + 1) * (th + 1));
            const auto test = [&](float px, float py) { return in_corner(p, 2.0f * px / (float)w - 1.0f, 1.0f - 2.0f * py / (float)h); };
            for (uint32_t y = 0; y <= th; ++y) {
                for (uint32_t x = 0; x <= tw; ++x) {
                    // (Drawn into the picture's very edge: a point just inside it.)
                    at[(size_t)y * (tw + 1) + x] = test(std::clamp((float)x * 16.0f, 0.5f, (float)w - 0.5f), std::clamp((float)y * 16.0f, 0.5f, (float)h - 0.5f));
                }
            }
            all[eye].resize((size_t)tw * th);
            any[eye].resize((size_t)tw * th);
            size_t count = 0;
            for (uint32_t y = 0; y < th; ++y) {
                for (uint32_t x = 0; x < tw; ++x) {
                    const uint8_t* a = &at[(size_t)y * (tw + 1) + x];
                    const uint8_t* b = a + tw + 1;
                    const int n = a[0] + a[1] + b[0] + b[1];
                    all[eye][(size_t)y * tw + x] = n == 4 && test((std::min)((float)x * 16.0f + 8.0f, (float)w - 0.5f), (std::min)((float)y * 16.0f + 8.0f, (float)h - 0.5f)) ? 255 : 0;
                    any[eye][(size_t)y * tw + x] = n != 0;
                    count += all[eye][(size_t)y * tw + x] != 0;
                }
            }
            hidden_part[eye] = 100.0 * (double)count / (double)(tw * th);
            made->failed = !picture(all[eye], made->hidden[eye]);
        }
        if (s_corners_ds == nullptr) {
            D3D11_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = TRUE;
            ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
            D3D11_RASTERIZER_DESC rs{};
            rs.FillMode = D3D11_FILL_SOLID;
            rs.CullMode = D3D11_CULL_NONE;
            made->failed = made->failed || FAILED(device->CreateDepthStencilState(&ds, &s_corners_ds)) || FAILED(device->CreateRasterizerState(&rs, &s_corners_rs));
        }
        if (!s_squares_tried) {
            s_squares_tried = true;
            for (int i = 0; i < 2; ++i) {
                const D3D_SHADER_MACRO macros[]{ { "LIGHTING", i == 0 ? "1" : "0" }, { nullptr, nullptr } };
                ComPtr<ID3DBlob> blob{}, errors{};
                if (FAILED(D3DCompile(k_squares_code, strlen(k_squares_code), "squares", macros, nullptr, "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors)) ||
                    FAILED(device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &s_squares_vs[i]))) {
                    spdlog::error("[SceneTwin] the corners: the squares of the {} cannot be left out ({})", i == 0 ? "lighting" : "smoothing",
                                  errors != nullptr ? (const char*)errors->GetBufferPointer() : "no reason given");
                }
            }
        }
        if (!made->failed) {
            const uint32_t left = (uint32_t)(s_crop[1][0].load(std::memory_order_relaxed) * (float)w); // from here on the other eye is shown the picture
            size_t seen = 0;
            for (uint32_t y = 0; y < th; ++y) {
                for (uint32_t x = (left + 15) / 16; x < tw; ++x) {
                    const size_t i = (size_t)y * tw + x;
                    seen += all[0][i] != 0 && any[1][i] == 0; // (squares only touched by an edge do not count)
                }
            }
            spdlog::info("[SceneTwin] the corners the lenses hide ({}x{}, shape {}): {:.1f}% of the game's eye's picture (its two outer corners) lies in squares wholly hidden, {:.1f}% of "
                         "the other's; {} and {} triangles; squares left out of the game's eye that the other eye may see: {} (should be 0)",
                         w, h, made->version, hidden_part[0], hidden_part[1], made->count[0] / 3, made->count[1] / 3, seen);
        }
        s_corners = made;
        return made->failed ? nullptr : made;
    }

}

void scenetwin::set_corners(uint32_t version, const std::vector<float>* game_eye, const std::vector<float>* other_eye) {
    if (version != s_corners_version.load(std::memory_order_relaxed)) {
        std::scoped_lock _{ s_corners_mtx };
        s_corners_version.store(version, std::memory_order_relaxed);
        s_corners.reset();
        if (version != 0 && game_eye != nullptr && other_eye != nullptr && game_eye->size() >= 6 && other_eye->size() >= 6 && game_eye->size() <= 6000 && other_eye->size() <= 6000) {
            auto c = std::make_shared<Corners>();
            c->version = version;
            c->points[0] = *game_eye;
            c->points[1] = *other_eye;
            s_corners = c;
        }
    }
    s_corners_now.store(version != 0 && speedup(k_corners) && s_corners_how.load(std::memory_order_relaxed) != 0 && s_crop_ok.load(std::memory_order_relaxed) &&
                            s_hold_frames.load(std::memory_order_relaxed) == 0,
                        std::memory_order_relaxed);
}

void scenetwin::set_corners_how(int how) {
    s_corners_how.store(how, std::memory_order_relaxed);
}

void scenetwin::block_corners(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, unsigned flags, int eye) {
    if (!s_corners_now.load(std::memory_order_relaxed) || context == nullptr || view == nullptr || (flags & D3D11_CLEAR_DEPTH) == 0) {
        return;
    }
    ComPtr<ID3D11Resource> resource{};
    ComPtr<ID3D11Texture2D> texture{};
    view->GetResource(&resource);
    if (resource == nullptr || FAILED(resource.As(&texture))) {
        return;
    }
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    if (d.ArraySize != 1 || d.SampleDesc.Count != 1 || d.Width != s_scene_w.load(std::memory_order_relaxed) || d.Height != s_scene_h.load(std::memory_order_relaxed)) {
        return;
    }
    Guard guard{};
    const auto c = corners_ready(context);
    if (c == nullptr) {
        return;
    }
    // Everything it sets is put back as it was.
    ComPtr<ID3D11VertexShader> was_vs{};
    ComPtr<ID3D11HullShader> was_hs{};
    ComPtr<ID3D11DomainShader> was_ds{};
    ComPtr<ID3D11GeometryShader> was_gs{};
    ComPtr<ID3D11PixelShader> was_ps{};
    ComPtr<ID3D11InputLayout> was_layout{};
    ComPtr<ID3D11RasterizerState> was_rs{};
    ComPtr<ID3D11DepthStencilState> was_depth{};
    ComPtr<ID3D11DepthStencilView> was_view{};
    ID3D11RenderTargetView* was_targets[8]{};
    D3D11_VIEWPORT was_ports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT ports = (UINT)std::size(was_ports), reference = 0;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    context->VSGetShader(&was_vs, nullptr, nullptr);
    context->HSGetShader(&was_hs, nullptr, nullptr);
    context->DSGetShader(&was_ds, nullptr, nullptr);
    context->GSGetShader(&was_gs, nullptr, nullptr);
    context->PSGetShader(&was_ps, nullptr, nullptr);
    context->IAGetInputLayout(&was_layout);
    context->IAGetPrimitiveTopology(&topology);
    context->RSGetState(&was_rs);
    context->RSGetViewports(&ports, was_ports);
    context->OMGetDepthStencilState(&was_depth, &reference);
    context->OMGetRenderTargets(8, was_targets, &was_view);

    const D3D11_VIEWPORT port{ 0.0f, 0.0f, (float)d.Width, (float)d.Height, 0.0f, 1.0f };
    const UINT keep = D3D11_KEEP_UNORDERED_ACCESS_VIEWS;
    context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, view, 0, keep, nullptr, nullptr);
    context->OMSetDepthStencilState(s_corners_ds.Get(), 0);
    context->RSSetState(s_corners_rs.Get());
    context->RSSetViewports(1, &port);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(c->shape[eye].Get(), nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(nullptr, nullptr, 0);
    context->Draw(c->count[eye], 0);

    context->VSSetShader(was_vs.Get(), nullptr, 0);
    context->HSSetShader(was_hs.Get(), nullptr, 0);
    context->DSSetShader(was_ds.Get(), nullptr, 0);
    context->GSSetShader(was_gs.Get(), nullptr, 0);
    context->PSSetShader(was_ps.Get(), nullptr, 0);
    context->IASetInputLayout(was_layout.Get());
    context->IASetPrimitiveTopology(topology);
    context->RSSetState(was_rs.Get());
    context->RSSetViewports(ports, ports != 0 ? was_ports : nullptr);
    context->OMSetDepthStencilState(was_depth.Get(), reference);
    context->OMSetRenderTargetsAndUnorderedAccessViews(8, was_targets, was_view.Get(), 0, keep, nullptr, nullptr);
    for (auto* t : was_targets) {
        if (t != nullptr) t->Release();
    }
    s_corners_blocked[eye].fetch_add(1, std::memory_order_relaxed);
}

bool scenetwin::squares_begin(ID3D11DeviceContext* context, int eye) {
    const int kind = t_squares;
    if (kind == 0 || !s_corners_now.load(std::memory_order_relaxed)) {
        return false;
    }
    const int how = s_corners_how.load(std::memory_order_relaxed);
    const auto c = corners_ready(context);
    if (how < 2 || c == nullptr || s_squares_vs[kind - 1] == nullptr) {
        return false;
    }
    Guard guard{};
    context->VSGetShader(&t_squares_vs, nullptr, nullptr);
    context->VSGetShaderResources(0, 1, &t_squares_in);
    ID3D11ShaderResourceView* hidden = how == 2 ? c->hidden[eye].Get() : nullptr;
    context->VSSetShaderResources(0, 1, &hidden);
    context->VSSetShader(s_squares_vs[kind - 1].Get(), nullptr, 0);
    s_corners_squares[eye].fetch_add(1, std::memory_order_relaxed);
    return true;
}

void scenetwin::squares_end(ID3D11DeviceContext* context) {
    Guard guard{};
    context->VSSetShader(t_squares_vs, nullptr, 0);
    context->VSSetShaderResources(0, 1, &t_squares_in);
    if (t_squares_vs != nullptr) t_squares_vs->Release();
    if (t_squares_in != nullptr) t_squares_in->Release();
    t_squares_vs = nullptr;
    t_squares_in = nullptr;
}

// ---- drawing threads: steps --------------------------------------------------------------------
namespace {
    // The game is about to measure the brightness of its own eye's picture, and that picture's
    // columns nobody is shown were left out (s_crop_columns). The other eye looks the same way
    // through the same columns and has them drawn: they are copied over. Called with the mod's guard held.
    // (`sun`: the same for the step that works out how much of the sun is seen, which looks into the
    // game's eye's picture of distances: what is drawn into its colour pictures only is missing there.)
    void fill_columns(ID3D11DeviceContext* context, Track& t, const StageUse& use, bool sun = false) {
        const bool columns = s_crop_columns_now.load(std::memory_order_relaxed) && s_crop_ok.load(std::memory_order_relaxed) && speedup(scenetwin::k_shown_only);
        if (!columns) {
            return;
        }
        for (unsigned slot = 0; slot < 128; ++slot) {
            if (!input_used(use, slot)) {
                continue;
            }
            ComPtr<ID3D11ShaderResourceView> srv{};
            if (sun) {
                context->CSGetShaderResources(slot, 1, &srv);
            } else {
                context->PSGetShaderResources(slot, 1, &srv);
            }
            if (srv == nullptr) {
                continue;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srv->GetDesc(&vd);
            if (vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
                (sun ? vd.Format != DXGI_FORMAT_R32_FLOAT : (vd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && vd.Format != DXGI_FORMAT_R11G11B10_FLOAT))) {
                continue;
            }
            ComPtr<ID3D11Resource> resource{};
            ComPtr<ID3D11Texture2D> texture{};
            srv->GetResource(&resource);
            if (resource == nullptr || FAILED(resource.As(&texture))) {
                continue;
            }
            D3D11_TEXTURE2D_DESC d{};
            texture->GetDesc(&d);
            const UINT mip = vd.Texture2D.MostDetailedMip;
            const UINT w = (std::max)(1u, d.Width >> mip), h = (std::max)(1u, d.Height >> mip);
            if (d.ArraySize != 1 || d.SampleDesc.Count != 1 || !halved_from(d.Width, d.Height, (int)s_scene_w.load(std::memory_order_relaxed), (int)s_scene_h.load(std::memory_order_relaxed))) {
                continue;
            }
            Link* link = link_for(context, srv.Get(), t, false, "the brightness: the columns left out of the game's eye");
            if (link == nullptr || link->holder == nullptr || link->holder->twin == nullptr) {
                if (link != nullptr) {
                    link->Release();
                }
                if (s_columns_not.fetch_add(1, std::memory_order_relaxed) < 6) {
                    spdlog::info("[SceneTwin] the columns left out of the game's eye: the picture its brightness is measured in ({}x{}) has no twin to fill them from", w, h);
                }
                continue;
            }
            const D3D11_RECT r = crop_rect(0, w, h);
            const D3D11_BOX sides[2]{ { 0, 0, 0, (UINT)r.left, h, 1 }, { (UINT)r.right, 0, 0, w, h, 1 } };
            for (const auto& box : sides) {
                if (box.right > box.left) {
                    context->CopySubresourceRegion(resource.Get(), mip, box.left, 0, 0, link->holder->twin.Get(), mip, &box);
                }
            }
            if (sun) {
                if (s_sun_filled.fetch_add(1, std::memory_order_relaxed) == 0) {
                    spdlog::info("[SceneTwin] the columns left out of the game's eye: before it is worked out how much of the sun is seen, they are filled from the other eye's in the "
                                 "{}x{} picture of distances (format {}, input {})", w, h, (int)vd.Format, slot);
                }
                link->Release();
                continue;
            }
            s_columns_filled.fetch_add(1, std::memory_order_relaxed);
            if (s_columns_told.fetch_add(1, std::memory_order_relaxed) < 3) {
                spdlog::info("[SceneTwin] the columns left out of the game's eye: before its brightness is measured, columns 0-{} and {}-{} of the {}x{} picture (format {}, input {}) are "
                             "filled from the other eye's; the list is of kind {}",
                             r.left, r.right, w, w, h, (int)vd.Format, slot, (int)t.mode);
            }
            link->Release();
        }
    }
}

scenetwin::Step* scenetwin::before_draw(ID3D11DeviceContext* context) {
    t_squares = 0;
    if (!s_enabled.load(std::memory_order_relaxed) || t_inside) {
        return nullptr;
    }
    auto* t = track_of(context);
    if (t == nullptr) {
        return nullptr;
    }
    ++t->note_draws[t->mode < 3 ? t->mode : 0];
    if (s_leaning.load(std::memory_order_relaxed)) {
        note_centred_drawing(context, *t);
    }
    if (t->mode == SOLID) {
        return nullptr; // see solid_begin
    }
    // A list that draws anything but the solid world cannot be played twice. (Compute steps and
    // copies in it can: the game's lists have a few, they give the same result each time, and the
    // solid world's own steps read the originals either way.)
    t->has_other = true;
    if (t->mode == SKIP) {
        if (t->pending_dsv != nullptr) {
            check_pending(context, *t);
        }
        return nullptr;
    }
    Guard guard{};
    auto& s = t_step;
    clear_step(s);
    s.compute = false;
    if (recording()) {
        t_step_hash = shaderlist::hash_of(stage_shader(context, ST_PS).Get());
    }
    s.track = t;
    if (t->om_uav_count != 0) {
        s.uav_start = t->om_uav_start;
        s.uav_count = t->om_uav_count;
        context->OMGetRenderTargetsAndUnorderedAccessViews(std::min(8u, s.uav_start), s.rtv, &s.dsv, s.uav_start, s.uav_count, s.uav);
    } else {
        context->OMGetRenderTargets(8, s.rtv, &s.dsv);
    }
    // Worth repeating only if it has to do with the view: it draws into a picture of one of the
    // screen's sizes (or one that has a twin already), or it reads something that has a twin.
    // Everything else gives the same result for both passes and stays shared.
    s.use[ST_VS] = stage_use(context, ST_VS);
    s.use[ST_PS] = stage_use(context, ST_PS);
    if (s.use[ST_VS].known && s.use[ST_VS].use.squares != 0 && s_corners_now.load(std::memory_order_relaxed)) {
        // (Only the very two shaders the mod's own were made after.)
        const uint64_t hash = shaderlist::hash_of(stage_shader(context, ST_VS).Get());
        t_squares = hash == 0xc3fcbe59a0f525f8ull ? 1 : hash == 0x69ced0ed8b29de90ull ? 2 : 0;
    }
    if (s.use[ST_PS].known && s.use[ST_PS].use.brightness) {
        // The game's measuring of the scene's brightness: done once, by the game's own eye, and
        // both eyes read what it writes (see s_brightness_steps).
        for (int i = 0; i < 8; ++i) {
            if (s.rtv[i] != nullptr) {
                ComPtr<ID3D11Resource> resource{};
                s.rtv[i]->GetResource(&resource);
                share_output(*t, resource.Get());
            }
        }
        for (auto* v : s.uav) {
            if (v != nullptr) {
                ComPtr<ID3D11Resource> resource{};
                v->GetResource(&resource);
                share_output(*t, resource.Get());
            }
        }
        fill_columns(context, *t, s.use[ST_PS]);
        s_brightness_steps.fetch_add(1, std::memory_order_relaxed);
        release_step(s);
        return nullptr;
    }
    int kind = s_selective.load(std::memory_order_relaxed) ? 0 : 3;
    if (kind == 0) {
        // Steps that only draw into pictures of a few pixels are never repeated (see tiny_output).
        bool any_output = false, all_tiny = true;
        for (int i = 0; i < 8; ++i) {
            if (s.rtv[i] != nullptr) {
                any_output = true;
                all_tiny = all_tiny && tiny_output(s.rtv[i]);
            }
        }
        if (any_output && all_tiny && s.uav_count == 0) {
            release_step(s);
            return nullptr;
        }
    }
    for (int i = 0; i < 8 && kind == 0; ++i) {
        kind = output_kind(s.rtv[i]);
    }
    for (unsigned i = 0; i < s.uav_count && kind == 0; ++i) {
        kind = output_kind(s.uav[i]);
    }
    bool depth_only = s.dsv != nullptr && s.uav_count == 0;
    for (int i = 0; i < 8; ++i) {
        depth_only = depth_only && s.rtv[i] == nullptr;
    }
    if (depth_only && kind == 0) {
        // Nothing but a depth (see classify): worth repeating if that depth has a twin.
        ComPtr<ID3D11Resource> resource{};
        s.dsv->GetResource(&resource);
        if (auto* h = get_holder(resource.Get())) {
            h->Release();
            kind = 1;
        }
    }
    if (kind != 0) {
        snprintf(t_why, sizeof(t_why), "drawing step (%s)",
                 kind == 1 ? "into something that has a twin" : kind == 2 ? "into a screen-sized picture" : "every step is being repeated");
    } else {
        uint32_t via = twinned_input(context, ST_PS, s.use[ST_PS]);
        if (via == 0) {
            via = twinned_input(context, ST_VS, s.use[ST_VS]);
        }
        if (via == 0) {
            release_step(s);
            return nullptr;
        }
        snprintf(t_why, sizeof(t_why), "drawing step (it reads twin %u)", via);
    }
    bool ok = true, any = false;
    for (int i = 0; i < 8 && ok; ++i) {
        if (s.rtv[i] != nullptr) {
            s.rt_link[i] = link_for(context, s.rtv[i], *t, true, t_why);
            ok = s.rt_link[i] != nullptr;
            any = true;
        }
    }
    if (ok && s.dsv != nullptr) {
        s.ds_link = link_for(context, s.dsv, *t, false, "");
        if (s.ds_link == nullptr && writes_depth(context, s.dsv)) {
            s.ds_link = link_for(context, s.dsv, *t, true, "drawing step that writes depth or stencil");
            (void)kind;
            ok = s.ds_link != nullptr;
            ++s_depth_twins;
        }
    }
    for (unsigned i = 0; i < s.uav_count && ok; ++i) {
        if (s.uav[i] != nullptr) {
            s.uav_link[i] = link_for(context, s.uav[i], *t, true, t_why);
            ok = s.uav_link[i] != nullptr;
            any = true;
        }
    }
    if (ok && !any && depth_only && s.ds_link != nullptr && writes_depth(context, s.dsv)) {
        any = true; // its one output is the depth (or the stencil)
        s_depth_only_draws.fetch_add(1, std::memory_order_relaxed);
    }
    if (!ok || !any) {
        release_step(s);
        return nullptr;
    }
    for (unsigned i = 0; i < s.uav_count; ++i) {
        if (s.uav_link[i] != nullptr && !counter_ready(s.uav_link[i])) {
            // An output whose hidden counter is not known for the twin yet: do not repeat the step.
            // Its outputs' twins are copied from the originals again before their next use.
            for (int k = 0; k < 8; ++k) {
                if (s.rt_link[k] != nullptr) note_write(*t, s.rt_link[k]->holder, true, 6);
                if (s.uav_link[k] != nullptr) note_write(*t, s.uav_link[k]->holder, true, 6);
            }
            if (s.ds_link != nullptr) note_write(*t, s.ds_link->holder, true, 6);
            ++s_held;
            release_step(s);
            return nullptr;
        }
    }
    if (s.dsv != nullptr && s.ds_link == nullptr) {
        s_depth_shared.fetch_add(1, std::memory_order_relaxed);
    }
    ++s_draws;
    split_ui_for_game(context, s);
    return &s;
}

void scenetwin::after_first(ID3D11DeviceContext* context) {
    if (t_game_ui_redirected) {
        t_game_ui_redirected = false;
        t_inside = true;
        context->OMSetRenderTargets(8, t_step.rtv, t_step.dsv);
        t_inside = false;
    }
    if (t_marker_block != nullptr) {
        t_inside = true;
        context->VSSetConstantBuffers(2, 1, &t_marker_block);
        t_inside = false;
        t_marker_block->Release();
        t_marker_block = nullptr;
    }
    if (t_marker_picture != nullptr) {
        t_inside = true;
        context->PSSetShaderResources(k_ui_slot, 1, &t_marker_picture);
        t_inside = false;
        t_marker_picture->Release();
        t_marker_picture = nullptr;
    }
}

// ---- the shared clouds' sky test, for both eyes --------------------------------------------------
// With the clouds worked out once for both eyes (speed-ups, level 1) the game still decides from
// its OWN eye's depth where clouds are needed at all: a compute step ("CloudsCullScreenTiles")
// sorts blocks of 32 pixels into those where something far enough away can be seen and those where
// nothing can, and only the first are given clouds; the others are cleared to nothing. Where the
// game's eye has a near thing in front of the sky and the other eye sees past it, the other eye's
// sky found no clouds to take and came out black, block by block (reported 10 Dec: "a visible grid
// next to the NPC we're talking to in the sky", "limited to the right eye, and it's exactly where
// the left eye's character covers the sky"; in the saved frame all 18,422 dark sky pixels of the
// right eye lay in blocks the left eye's cloud picture had empty, and none outside them).
// So that step is handed, in place of the game's eye's picture of the farthest depth in each
// small square, one that holds the farther of the two eyes'. The other eye's is the twin of the
// same picture, written by our repeat of the step that makes it. Nothing else reads the picture
// made here, and the game's input is put back after the step (after_dispatch).
//
// ---- the shared fog's reach (31 Dec) ----
// The fog, worked out once for both eyes (speed-ups, level 2), had the same fault. Its volume is
// filled, lit and added up from the eye outwards only as far as the farthest thing in each small
// square of the picture ("fogMinMaxDepthTexture"); beyond that, what was added up last is repeated.
// Behind a near head in the game's eye that is the fog of the first metre, and the other eye sees
// past the head there: the far things beside it had no fog, block by block (reported 31 Dec: "in
// dialogs, with fog missing in a blocky outline around characters ... in the right eye only"; in that
// frame the game's eye's squares said 1.0 m where the other eye's said open sky). So the fog's steps
// are given the farther of both eyes' distances as well. The game widens the picture by two squares
// (twice "MinMaxBorder"), which hides the fault as long as things are not near.
// In the columns that only one of the eyes is shown (set_crop, s_crop_columns), that eye's alone counts.
// Several steps go by the same picture: it is put together once in each list (Track::reach).
namespace {
    std::mutex s_sky_mtx{};
    struct SkyPicture {
        bool fog{ false };
        uint32_t w{ 0 }, h{ 0 };
        ComPtr<ID3D11ShaderResourceView> srv{};
        ComPtr<ID3D11UnorderedAccessView> uav{};
        int parts[4]{ -1, -1, -1, -1 }; // the columns that count, as in `columns`
        ComPtr<ID3D11Buffer> columns{};
    };
    std::vector<SkyPicture> s_sky_pictures{};
    ComPtr<ID3D11ComputeShader> s_sky_shader{};
    bool s_sky_shader_tried{ false };
    // The input replaced for the game's step now being issued on this thread, to be put back.
    thread_local int t_sky_slot{ -1 };
    thread_local ID3D11ShaderResourceView* t_sky_keep{ nullptr }; // (a reference is held)

    const char k_sky_code[] = R"(
Texture2D<float4> game_eye : register(t0);
Texture2D<float4> other_eye : register(t1);
RWTexture2D<float2> both : register(u0);
cbuffer Columns : register(b13) { int4 columns; }; // the game's eye's from, to; the other's
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    const float2 a = game_eye.Load(int3(id.xy, 0)).xy;
    const float2 b = other_eye.Load(int3(id.xy, 0)).xy;
    const int x = (int)id.x;
    const bool in_a = x >= columns.x && x < columns.y, in_b = x >= columns.z && x < columns.w;
    both[id.xy] = in_a == in_b ? float2(min(a.x, b.x), max(a.y, b.y)) : in_a ? a : b;
}
)";

    void sky_not(const char* why, bool fog) {
        if (fog) {
            if (s_fog_both_not.fetch_add(1, std::memory_order_relaxed) < 6) {
                spdlog::info("[SceneTwin] the shared fog's reach is left to the game's eye alone: {}", why);
            }
            return;
        }
        if (s_sky_not.fetch_add(1, std::memory_order_relaxed) < 6) {
            spdlog::info("[SceneTwin] the shared clouds' sky test is left to the game's eye alone: {}", why);
        }
    }

    // Called from before_dispatch for a step of the clouds or of the fog that is left to the game's
    // own eye, with the mod's guard held. `slot`: where the step reads the depth picture it judges by.
    void sky_test_for_both(ID3D11DeviceContext* context, Track& t, ID3D11ComputeShader* cs, int slot, ID3D11UnorderedAccessView* game_uav0, bool fog) {
        ComPtr<ID3D11ShaderResourceView> game_srv{};
        context->CSGetShaderResources((UINT)slot, 1, &game_srv);
        if (game_srv == nullptr) {
            sky_not("the step has no depth picture selected", fog);
            return;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        game_srv->GetDesc(&vd);
        ComPtr<ID3D11Resource> resource{};
        game_srv->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture{};
        if (vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || resource == nullptr || FAILED(resource.As(&texture)) ||
            (vd.Format != DXGI_FORMAT_R32G32_FLOAT && vd.Format != DXGI_FORMAT_R16G16_FLOAT)) {
            char text[120]{};
            snprintf(text, sizeof(text), "its depth picture is of a kind not expected (view kind %d, format %d)", (int)vd.ViewDimension, (int)vd.Format);
            sky_not(text, fog);
            return;
        }
        if (fog && !t.immediate) {
            for (const auto& r : t.reach) {
                if (r.from == resource.Get() && r.both != nullptr) {
                    ID3D11ShaderResourceView* made = r.both;
                    context->CSSetShaderResources((UINT)slot, 1, &made);
                    t_sky_slot = slot;
                    t_sky_keep = game_srv.Detach();
                    s_fog_both_steps.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        texture->GetDesc(&td);
        const uint32_t w = (std::max)(1u, td.Width >> vd.Texture2D.MostDetailedMip), h = (std::max)(1u, td.Height >> vd.Texture2D.MostDetailedMip);
        // Our repeat of the step that makes the other eye's picture comes straight after the
        // game's own, in the same list or an earlier one, so the twin is ready here. Only in a
        // list of the solid world (whose repeats are played after the game's whole list) would
        // this step see what the twin held before: not expected, counted, and said in the log.
        bool same_list = false;
        if (auto* held = get_holder(resource.Get())) {
            same_list = contains(t.uses, held) && t.mode == SOLID && t.second_live;
            held->Release();
        }
        snprintf(t_why, sizeof(t_why), fog ? "the shared fog's reach (for both eyes)" : "the clouds' sky test (for both eyes)");
        Link* link = link_for(context, game_srv.Get(), t, false, t_why);
        if (link == nullptr) {
            sky_not("its depth picture has no twin for the other eye", fog);
            return;
        }
        ComPtr<ID3D11ShaderResourceView> other_srv{};
        link->twin.As(&other_srv);
        const uint32_t twin_number = link->holder->number;
        link->Release();
        if (other_srv == nullptr) {
            sky_not("no view on the other eye's depth picture", fog);
            return;
        }
        ComPtr<ID3D11ShaderResourceView> both_srv{};
        ComPtr<ID3D11UnorderedAccessView> both_uav{};
        ComPtr<ID3D11ComputeShader> shader{};
        ComPtr<ID3D11Buffer> columns{};
        int parts[4]{ 0, (int)w, 0, (int)w };
        if (fog && s_crop_ok.load(std::memory_order_relaxed) && speedup(scenetwin::k_shown_only)) {
            if (s_crop_columns_now.load(std::memory_order_relaxed)) {
                const D3D11_RECT r = crop_rect(0, w, h);
                parts[0] = (int)r.left;
                parts[1] = (int)r.right;
            }
            const D3D11_RECT r = crop_rect(1, w, h);
            parts[2] = (int)r.left;
            parts[3] = (int)r.right;
        }
        {
            std::scoped_lock _{ s_sky_mtx };
            ComPtr<ID3D11Device> device{};
            context->GetDevice(&device);
            if (!s_sky_shader_tried) {
                s_sky_shader_tried = true;
                ComPtr<ID3DBlob> blob{}, errors{};
                if (FAILED(D3DCompile(k_sky_code, strlen(k_sky_code), "sky_test", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors)) ||
                    FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &s_sky_shader))) {
                    spdlog::info("[SceneTwin] the shared clouds' sky test: the mod's own shader could not be made ({})",
                                 errors != nullptr ? (const char*)errors->GetBufferPointer() : "no reason given");
                    s_sky_shader.Reset();
                }
            }
            shader = s_sky_shader;
            for (auto& p : s_sky_pictures) {
                if (p.fog == fog && p.w == w && p.h == h) {
                    both_srv = p.srv;
                    both_uav = p.uav;
                }
            }
            if (shader != nullptr && both_srv == nullptr && s_sky_pictures.size() < 8) {
                D3D11_TEXTURE2D_DESC d{};
                d.Width = w;
                d.Height = h;
                d.MipLevels = 1;
                d.ArraySize = 1;
                d.Format = DXGI_FORMAT_R32G32_FLOAT;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_DEFAULT;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
                ComPtr<ID3D11Texture2D> made{};
                SkyPicture p{};
                p.fog = fog;
                p.w = w;
                p.h = h;
                if (SUCCEEDED(device->CreateTexture2D(&d, nullptr, &made)) && SUCCEEDED(device->CreateShaderResourceView(made.Get(), nullptr, &p.srv)) &&
                    SUCCEEDED(device->CreateUnorderedAccessView(made.Get(), nullptr, &p.uav))) {
                    both_srv = p.srv;
                    both_uav = p.uav;
                    s_sky_pictures.push_back(p);
                }
            }
            for (auto& p : s_sky_pictures) {
                if (both_srv == nullptr || p.srv != both_srv) {
                    continue;
                }
                if (p.columns == nullptr || memcmp(p.parts, parts, sizeof(parts)) != 0) {
                    // (A new one rather than a changed one: lists recorded before this may still use the old.)
                    D3D11_BUFFER_DESC bd{};
                    bd.ByteWidth = sizeof(parts);
                    bd.Usage = D3D11_USAGE_IMMUTABLE;
                    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                    const D3D11_SUBRESOURCE_DATA data{ parts, 0, 0 };
                    p.columns.Reset();
                    if (SUCCEEDED(device->CreateBuffer(&bd, &data, &p.columns))) {
                        memcpy(p.parts, parts, sizeof(parts));
                    }
                }
                columns = p.columns;
            }
        }
        if (shader == nullptr || both_srv == nullptr || columns == nullptr) {
            sky_not("the mod's own shader or picture for it could not be made", fog);
            return;
        }
        // Our own small step, on the game's context, just before the game's: everything it sets is
        // put back as it was.
        ComPtr<ID3D11ComputeShader> game_cs{};
        ID3D11ClassInstance* instances[256]{};
        UINT instance_count = 256;
        context->CSGetShader(&game_cs, instances, &instance_count);
        ID3D11ShaderResourceView* game_in[2]{};
        context->CSGetShaderResources(0, 2, game_in);
        ComPtr<ID3D11Buffer> game_columns{};
        context->CSGetConstantBuffers(13, 1, &game_columns);
        ID3D11Buffer* ours = columns.Get();
        context->CSSetConstantBuffers(13, 1, &ours);
        const UINT keep = 0xFFFFFFFF; // (hidden counters are left as they are)
        ID3D11ShaderResourceView* in[2]{ game_srv.Get(), other_srv.Get() };
        context->CSSetShader(shader.Get(), nullptr, 0);
        context->CSSetShaderResources(0, 2, in);
        ID3D11UnorderedAccessView* out = both_uav.Get();
        context->CSSetUnorderedAccessViews(0, 1, &out, &keep);
        context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        context->CSSetUnorderedAccessViews(0, 1, &game_uav0, &keep);
        context->CSSetShaderResources(0, 2, game_in);
        ours = game_columns.Get();
        context->CSSetConstantBuffers(13, 1, &ours);
        context->CSSetShader(game_cs.Get(), instance_count != 0 ? instances : nullptr, instance_count);
        for (UINT i = 0; i < instance_count && i < 256; ++i) {
            if (instances[i] != nullptr) instances[i]->Release();
        }
        for (auto* v : game_in) {
            if (v != nullptr) v->Release();
        }
        // The game's step reads the picture of both eyes; after_dispatch puts the game's own back.
        ID3D11ShaderResourceView* both = both_srv.Get();
        context->CSSetShaderResources((UINT)slot, 1, &both);
        t_sky_slot = slot;
        t_sky_keep = game_srv.Detach();
        if (fog) {
            Track::Reach* free = &t.reach[0];
            for (auto& r : t.reach) {
                if (r.both == both) {
                    r = {}; // (this picture held another one's distances until now)
                }
                if (r.both == nullptr) {
                    free = &r;
                }
            }
            *free = { resource.Get(), both };
            s_fog_both_steps.fetch_add(1, std::memory_order_relaxed);
            s_fog_both_made.fetch_add(1, std::memory_order_relaxed);
            if (same_list) {
                s_fog_both_same_list.fetch_add(1, std::memory_order_relaxed);
            }
            if (s_fog_both_told.fetch_add(1, std::memory_order_relaxed) < 6) {
                spdlog::info("[SceneTwin] the shared fog's reach (compute shader {:016x}, distances {}x{} format {} at input {}): given the farther of both eyes'; the other eye's is twin {}, {}; "
                             "columns that count: {}-{} of the game's eye's, {}-{} of the other's",
                             (unsigned long long)shaderlist::hash_of(cs), w, h, (int)vd.Format, slot, twin_number,
                             same_list ? "NOT ready yet (made by this list's second, later-played half)" : "ready", parts[0], parts[1], parts[2], parts[3]);
            }
            return;
        }
        s_sky_done.fetch_add(1, std::memory_order_relaxed);
        if (same_list) {
            s_sky_same_list.fetch_add(1, std::memory_order_relaxed);
        }
        if (s_sky_told.fetch_add(1, std::memory_order_relaxed) < 3) {
            spdlog::info("[SceneTwin] the shared clouds' sky test (compute shader {:016x}, depth picture {}x{} format {} at input {}) is given the farther of both eyes' depth; "
                         "the other eye's is twin {}, {}",
                         (unsigned long long)shaderlist::hash_of(cs), w, h, (int)vd.Format, slot, twin_number,
                         same_list ? "which is made by this list's second, later-played half: the test sees what it held before (a frame old, or another picture's)"
                                   : "made by our repeat of the step before it");
        }
    }
}

// ---- the clouds' own view ------------------------------------------------------------------------
// The game keeps the clouds' density and light in tables laid over the sky around the player, and
// works out only the pieces in view: a compute step ("CloudsCullCacheTiles") tests each piece
// against a few view volumes and lists those inside. The first volume is the camera's, and it is
// made from the angle and the shape of the GAME's camera, a screen's (48 x 50 degrees where it was
// recorded), whatever projection the mod gives the picture (108 x 110 with the Quest 3). A cloud
// outside it and never looked at before has no light in the tables: black (reported 29 Dec: "clouds
// at the edge of the image can be initially black (unlit), until i look at them").
// So that step is handed a copy of its values with the first volume as wide as what the eyes are
// shown; the game's own are put back after it (after_dispatch). The other volumes are strips of
// the far sky that the game goes round one after the other; they do not depend on the camera.
// Layout (tools/analysis/cloud_tiles.py): 32 volumes of six planes (normal pointing out, distance,
// relative to the camera): behind, the two sides, above, below, far; then how many volumes.
namespace {
    std::atomic<float> s_cloud_view[3]{};
    thread_local int t_cloud_slot{ -1 };
    thread_local ID3D11Buffer* t_cloud_keep{ nullptr }; // (a reference is held)
    constexpr size_t k_cloud_volumes = 3072;             // bytes of planes before the count

    void cloud_not(const char* why) {
        s_cloud_not.fetch_add(1, std::memory_order_relaxed);
        if (s_cloud_not_told.fetch_add(1, std::memory_order_relaxed) < 6) {
            spdlog::info("[SceneTwin] the clouds' own view: left as the game has it: {}", why);
        }
    }

    // The volume `p` (six planes) made as wide as the tangents say. False: it is not a camera's
    // volume of the expected kind (nothing changed).
    bool widen_volume(float* p, float side, float up, float down, float* was) {
        const auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        const float* back = p;                             // points behind the camera
        float right[3], above[3];
        for (int i = 0; i < 3; ++i) {
            right[i] = p[2 * 4 + i] - p[1 * 4 + i];
            above[i] = p[3 * 4 + i] - p[4 * 4 + i];
        }
        const float lb = std::sqrt(dot(back, back)), lr = std::sqrt(dot(right, right)), la = std::sqrt(dot(above, above));
        if (!(std::fabs(lb - 1.0f) < 0.01f) || !(lr > 0.2f) || !(la > 0.2f)) {
            return false;
        }
        for (int i = 0; i < 3; ++i) {
            right[i] /= lr;
            above[i] /= la;
        }
        if (std::fabs(dot(right, back)) > 0.02f || std::fabs(dot(above, back)) > 0.02f || std::fabs(dot(right, above)) > 0.02f) {
            return false;
        }
        for (int k = 1; k <= 4; ++k) {
            if (std::fabs(p[k * 4 + 3]) > 0.5f) {
                return false; // does not start at the camera
            }
        }
        // (How wide it is now, as tangents: a side plane is (across + tangent x back), made one long.)
        const float* axis[4]{ right, right, above, above };
        const float sign[4]{ -1.0f, 1.0f, 1.0f, -1.0f }, wanted[4]{ side, side, up, down };
        for (int k = 0; k < 4; ++k) {
            const float across = sign[k] * dot(&p[(k + 1) * 4], axis[k]);
            was[k] = across > 0.01f ? dot(&p[(k + 1) * 4], back) / across : 0.0f;
        }
        for (int k = 0; k < 4; ++k) {
            const float tangent = wanted[k] * 1.03f; // (a little over, for the filtering between pieces)
            if (tangent <= was[k]) {
                continue;
            }
            const float length = std::sqrt(1.0f + tangent * tangent);
            for (int i = 0; i < 3; ++i) {
                p[(k + 1) * 4 + i] = (sign[k] * axis[k][i] + tangent * back[i]) / length;
            }
            p[(k + 1) * 4 + 3] = 0.0f;
        }
        return true;
    }

    // Called from before_dispatch with the mod's guard held.
    void cloud_view(ID3D11DeviceContext* context, Track& t, int slot) {
        const float side = s_cloud_view[0].load(std::memory_order_relaxed), up = s_cloud_view[1].load(std::memory_order_relaxed), down = s_cloud_view[2].load(std::memory_order_relaxed);
        if (!(side > 0.1f) || !(up > 0.1f) || !(down > 0.1f)) {
            return;
        }
        ComPtr<ID3D11Buffer> original{};
        context->CSGetConstantBuffers((UINT)slot, 1, &original);
        if (original == nullptr) {
            cloud_not("the step has no values selected");
            return;
        }
        want_buffer(original.Get()); // from now on what the game writes into it is kept
        auto& shadow = shadow_of(t);
        const auto it = shadow.written.find(original.Get());
        std::vector<uint8_t> bytes{};
        if (it != shadow.written.end() && !it->second.empty() && written_is_own(shadow, original.Get())) {
            bytes = it->second;
        } else {
            latest_written(original.Get(), bytes);
        }
        if (bytes.size() < k_cloud_volumes + 48 || bytes.size() > 16384) {
            cloud_not(bytes.empty() ? "its values are not on file yet (expected the first time a buffer is used)" : "its values are of a size not expected");
            return;
        }
        uint32_t count = 0;
        memcpy(&count, bytes.data() + k_cloud_volumes, 4);
        float planes[24], was[4]{};
        memcpy(planes, bytes.data(), sizeof(planes));
        if (count == 0 || count > 32 || !widen_volume(planes, side, up, down, was)) {
            cloud_not("its first view volume is not a camera's of the kind known");
            return;
        }
        memcpy(bytes.data(), planes, sizeof(planes));
        auto& twin = shadow.pass_twins[original.Get()];
        const UINT wanted_size = (UINT)((bytes.size() + 15) & ~(size_t)15);
        D3D11_BUFFER_DESC have{};
        if (twin != nullptr) {
            twin->GetDesc(&have);
        }
        if (twin == nullptr || have.ByteWidth != wanted_size) {
            ComPtr<ID3D11Device> device{};
            original->GetDevice(&device);
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = wanted_size;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            twin.Reset();
            if (FAILED(counted_copy(device->CreateBuffer(&d, nullptr, &twin), d.ByteWidth))) {
                cloud_not("no buffer could be made for the changed values");
                return;
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(twin.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            cloud_not("the changed values could not be written");
            return;
        }
        memcpy(mapped.pData, bytes.data(), bytes.size());
        context->Unmap(twin.Get(), 0);
        ID3D11Buffer* changed = twin.Get();
        context->CSSetConstantBuffers((UINT)slot, 1, &changed);
        t_cloud_slot = slot;
        t_cloud_keep = original.Detach();
        s_cloud_wide.fetch_add(1, std::memory_order_relaxed);
        if (s_cloud_told.fetch_add(1, std::memory_order_relaxed) < 3) {
            spdlog::info("[SceneTwin] the clouds' own view: the game had it {:.0f} degrees across and {:.0f} high ({} view volumes in all); given {:.0f} across, {:.0f} up and {:.0f} down, "
                         "as the headset shows",
                         57.29578f * (std::atan(was[0]) + std::atan(was[1])), 57.29578f * (std::atan(was[2]) + std::atan(was[3])), count, 57.29578f * (2.0f * std::atan(side)),
                         57.29578f * (std::atan(up)), 57.29578f * (std::atan(down)));
        }
    }
}

void scenetwin::set_cloud_view(float side, float up, float down) {
    s_cloud_view[0].store(side, std::memory_order_relaxed);
    s_cloud_view[1].store(up, std::memory_order_relaxed);
    s_cloud_view[2].store(down, std::memory_order_relaxed);
}

namespace {
    // For the log, once for each kind: does the shared fog read the picture that open_depths changes?
    void note_fog_reads(ID3D11DeviceContext* context) {
        if (s_fog_reads_told.load(std::memory_order_relaxed) == 7 || s_depths_opened.load(std::memory_order_relaxed) == 0) {
            return;
        }
        ID3D11ShaderResourceView* in[12]{};
        context->CSGetShaderResources(80, 12, in);
        for (UINT i = 0; i < 12; ++i) {
            if (in[i] == nullptr) {
                continue;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            in[i]->GetDesc(&vd);
            ComPtr<ID3D11Resource> resource{};
            in[i]->GetResource(&resource);
            if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && (vd.Format == DXGI_FORMAT_R32G32_FLOAT || vd.Format == DXGI_FORMAT_R16G16_FLOAT)) {
                const int kind = resource.Get() == s_depths_no_sky.load(std::memory_order_relaxed) ? 0 : resource.Get() == s_depths_with_sky.load(std::memory_order_relaxed) ? 1 : 2;
                if ((s_fog_reads_told.fetch_or(1u << kind, std::memory_order_relaxed) & (1u << kind)) == 0) {
                    spdlog::info("[SceneTwin] the shared fog (compute shader {:016x}, input {}) goes by {}", (unsigned long long)shaderlist::hash_of(stage_shader(context, ST_CS).Get()), 80 + i,
                                 kind == 0 ? "the sorted distances without the sky: the ones put right" : kind == 1 ? "the sorted distances WITH the sky: not the ones put right"
                                                                                                                      : "another picture of two numbers a pixel");
                }
            }
            in[i]->Release();
        }
    }

    // The game has just sorted its own eye's picture of distances into small squares (a game's step that
    // writes, last but one, the nearest and the farthest thing in each that is not sky; t_step still
    // holds its outputs). In the columns left out of the game's eye's colour pictures (s_crop_columns)
    // those are old or incomplete, and the other eye looks there: they are set to "from no distance at
    // all to very far", and the fog both eyes share is worked out there all the way.
    void open_depths(ID3D11DeviceContext* context, const scenetwin::Step& s) {
        constexpr int k_no_sky = 3; // DownscaleMaxConsts_MinMaxDepthOutNoSky: output 3 in all fifteen of these shaders
        if (!s_fill_depths.load(std::memory_order_relaxed) || !s_crop_columns_now.load(std::memory_order_relaxed) || !s_crop_ok.load(std::memory_order_relaxed) ||
            !speedup(scenetwin::k_shown_only)) {
            return;
        }
        const char* why = nullptr;
        ComPtr<ID3D11DeviceContext1> context1{};
        ComPtr<ID3D11Resource> resource{};
        ComPtr<ID3D11Texture2D> texture{};
        D3D11_UNORDERED_ACCESS_VIEW_DESC vd{};
        D3D11_TEXTURE2D_DESC d{};
        if (s.uav[k_no_sky] == nullptr) {
            why = "the step has no such output";
        } else {
            s.uav[k_no_sky]->GetDesc(&vd);
            s.uav[k_no_sky]->GetResource(&resource);
            if (vd.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D || (vd.Format != DXGI_FORMAT_R32G32_FLOAT && vd.Format != DXGI_FORMAT_R16G16_FLOAT) || resource == nullptr ||
                FAILED(resource.As(&texture))) {
                why = "the output is of a kind not expected";
            } else if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context1)))) {
                why = "this Direct3D cannot set a part of a picture";
            }
        }
        if (why == nullptr) {
            texture->GetDesc(&d);
        }
        const UINT w = (std::max)(1u, d.Width >> vd.Texture2D.MipSlice), h = (std::max)(1u, d.Height >> vd.Texture2D.MipSlice);
        if (why == nullptr && !halved_from(w, h, (int)s_scene_w.load(std::memory_order_relaxed), (int)s_scene_h.load(std::memory_order_relaxed))) {
            why = "the output is not of the scene's size halved";
        }
        if (why != nullptr) {
            if (s_depths_not.fetch_add(1, std::memory_order_relaxed) < 3) {
                spdlog::info("[SceneTwin] the columns left out of the game's eye: the shared fog could not be told to reach all the way there: {}", why);
            }
            return;
        }
        const D3D11_RECT r = crop_rect(0, w, h);
        D3D11_RECT sides[2]{};
        UINT count = 0;
        if (r.left > 0) {
            sides[count++] = { 0, 0, r.left, (LONG)h };
        }
        if (r.right < (LONG)w) {
            sides[count++] = { r.right, 0, (LONG)w, (LONG)h };
        }
        if (count == 0) {
            return;
        }
        s_depths_no_sky.store(resource.Get(), std::memory_order_relaxed);
        if (s.uav[k_no_sky - 1] != nullptr) {
            ComPtr<ID3D11Resource> with_sky{};
            s.uav[k_no_sky - 1]->GetResource(&with_sky);
            s_depths_with_sky.store(with_sky.Get(), std::memory_order_relaxed);
        }
        const float any_distance[4]{ 0.0f, 60000.0f, 0.0f, 0.0f };
        const bool was = t_inside;
        t_inside = true;
        context1->ClearView(s.uav[k_no_sky], any_distance, sides, count);
        t_inside = was;
        static std::atomic<bool> s_told{ false };
        if (s_depths_opened.fetch_add(1, std::memory_order_relaxed) == 0 && !s_told.exchange(true)) {
            spdlog::info("[SceneTwin] the columns left out of the game's eye: in columns 0-{} and {}-{} of its sorted distances ({}x{}, format {}) the fog both eyes share is told to reach "
                         "all the way", r.left, r.right, w, w, h, (int)vd.Format);
        }
    }
}

void scenetwin::after_dispatch(ID3D11DeviceContext* context) {
    if (t_step.compute && t_step.sorts_depths) {
        open_depths(context, t_step);
    }
    if (t_cloud_slot >= 0) {
        Guard guard{};
        context->CSSetConstantBuffers((UINT)t_cloud_slot, 1, &t_cloud_keep);
        t_cloud_keep->Release();
        t_cloud_keep = nullptr;
        t_cloud_slot = -1;
    }
    if (t_sky_slot < 0) {
        return;
    }
    Guard guard{};
    context->CSSetShaderResources((UINT)t_sky_slot, 1, &t_sky_keep);
    if (t_sky_keep != nullptr) {
        t_sky_keep->Release();
        t_sky_keep = nullptr;
    }
    t_sky_slot = -1;
}

void scenetwin::set_gaps_sideways_only(bool on) {
    if (s_gaps_sideways_only.exchange(on) != on) {
        spdlog::info("[SceneTwin] the depth pyramid's gap filling: {}", on ? "gaps above and below not filled where the game's step reaches two rows" : "left as the game does it (as before 26 Dec)");
    }
}

void scenetwin::set_culling_per_eye(bool on) {
    if (s_cull_own.exchange(on) != on) {
        spdlog::info("[SceneTwin] culling of the eye's own: {}", on ? "the other eye's culling works from its own depth and its own place"
                                                                    : "switched off (as before 11 Dec: the game's eye's place, and its picture of last frame's depth, in the other eye's culling)");
    }
}

void scenetwin::set_cloud_sky_both_eyes(bool on) {
    if (s_sky_both.exchange(on) != on) {
        spdlog::info("[SceneTwin] the shared clouds: worked out {}", on ? "wherever either eye sees far enough" : "only where the game's own eye sees far enough (as before 10 Dec)");
    }
}

void scenetwin::set_fog_both_eyes(bool on) {
    if (s_fog_both.exchange(on) != on) {
        spdlog::info("[SceneTwin] the shared fog: worked out {}", on ? "as far as either eye sees" : "only as far as the game's own eye sees (as before 31 Dec)");
    }
}

scenetwin::Step* scenetwin::before_dispatch(ID3D11DeviceContext* context) {
    if (!s_enabled.load(std::memory_order_relaxed) || t_inside) {
        return nullptr;
    }
    auto* t = track_of(context);
    if (t == nullptr) {
        return nullptr;
    }
    if (s_leaning.load(std::memory_order_relaxed)) {
        note_centred(context, *t, false);
    }
    Guard guard{};
    auto& s = t_step;
    clear_step(s);
    s.compute = true;
    s.track = t;
    ++t->note_dispatches;
    if (t->note_cs_count < 12 && !t->immediate) {
        ComPtr<ID3D11ComputeShader> cs{};
        context->CSGetShader(&cs, nullptr, nullptr);
        const uint64_t hash = cs != nullptr ? shaderlist::hash_of(cs.Get()) : 0;
        bool seen = false;
        for (uint32_t i = 0; i < t->note_cs_count; ++i) {
            seen = seen || t->note_cs[i] == hash;
        }
        if (!seen) {
            t->note_cs[t->note_cs_count++] = hash;
        }
    }
    context->CSGetUnorderedAccessViews(0, 8, s.uav);
    if (t->mode == SKIP) {
        // Not repeated (it belongs to a geometry pass): note the twins whose originals it writes.
        uint64_t shader = 0;
        if (recording()) {
            ComPtr<ID3D11ComputeShader> cs{};
            context->CSGetShader(&cs, nullptr, nullptr);
            shader = shaderlist::hash_of(cs.Get());
        }
        for (auto* v : s.uav) {
            if (v == nullptr) {
                continue;
            }
            ComPtr<ID3D11Resource> resource{};
            v->GetResource(&resource);
            if (auto* h = get_holder(resource.Get())) {
                note_write(*t, h, true, 4, shader);
                h->Release();
            }
        }
        release_step(s);
        return nullptr;
    }
    {
        // Work that must (the spray's simulation, family 3) or may (speed-ups) be done once for both
        // eyes is left to the game's own step, and both eyes read what it writes. Speed-ups level 1:
        // the clouds (too far away for the eyes to differ). Level 2: the fog's lit volume (6 cm to
        // the side changes nothing one could see).
        // Level 4: how much of the sun is seen, for its glare (family 8). The step looks in the depth
        // picture where the sun is, and at the picture's edge when the sun is outside it. The other
        // eye's left part is not drawn from level 4 on and holds something older, which may have been
        // open sky: the sun shone through rock (29 Dec, inside the volcano: "a strange glow at the
        // edge of the right eye, sometimes"). The game's eye has its whole width, and the sun is so far
        // away that it is at the same place in both pictures. (By the setting alone, not by whether this
        // very frame is cropped: a thing shared in one frame and not in the next keeps its twin.)
        ComPtr<ID3D11ComputeShader> cs{};
        context->CSGetShader(&cs, nullptr, nullptr);
        int family = cs != nullptr ? shaderlist::family_of(cs.Get()) : 0;
        if (family == 1) {
            if (const int slot = shaderlist::cloud_view_input_of(cs.Get()); slot >= 0) {
                cloud_view(context, *t, slot);
            }
        }
        if (family == 6 || family == 7) {
            family = s_cubes_per_eye.load(std::memory_order_relaxed) ? 0 : (family == 6 ? 2 : 1);
        }
        const bool sun = family == 8 && speedup(scenetwin::k_shown_only);
        if (sun || (family == 3 && s_spray_once.load(std::memory_order_relaxed)) || (family == 1 && speedup(scenetwin::k_clouds_once)) || (family == 2 && speedup(scenetwin::k_fog_once))) {
            for (auto* v : s.uav) {
                if (v != nullptr) {
                    ComPtr<ID3D11Resource> resource{};
                    v->GetResource(&resource);
                    share_output(*t, resource.Get());
                }
            }
            (sun ? s_shared_sun : s_shared_steps[family]).fetch_add(1, std::memory_order_relaxed);
            if (family == 2) {
                note_fog_reads(context);
                if (s_fog_both.load(std::memory_order_relaxed) && s_stereo.load(std::memory_order_relaxed)) {
                    if (const int slot = shaderlist::fog_reach_input_of(cs.Get()); slot >= 0) {
                        sky_test_for_both(context, *t, cs.Get(), slot, s.uav[0], true);
                    }
                }
            }
            if (sun && s_fill_depths.load(std::memory_order_relaxed)) {
                fill_columns(context, *t, stage_use(context, ST_CS), true);
            }
            if (family == 1 && s_sky_both.load(std::memory_order_relaxed) && s_stereo.load(std::memory_order_relaxed)) {
                if (const int slot = shaderlist::sky_test_input_of(cs.Get()); slot >= 0) {
                    sky_test_for_both(context, *t, cs.Get(), slot, s.uav[0], false);
                }
            }
            release_step(s);
            return nullptr;
        }
    }
    s.sorts_depths = shaderlist::sorts_depths(stage_shader(context, ST_CS).Get());
    s.use[ST_CS] = stage_use(context, ST_CS);
    if (recording()) {
        t_step_hash = shaderlist::hash_of(stage_shader(context, ST_CS).Get());
    }
    int kind = s_selective.load(std::memory_order_relaxed) ? 0 : 3;
    if (kind == 0) {
        bool any_output = false, all_tiny = true;
        for (auto* v : s.uav) {
            if (v != nullptr) {
                any_output = true;
                all_tiny = all_tiny && tiny_output(v);
            }
        }
        if (any_output && all_tiny) {
            release_step(s);
            return nullptr;
        }
    }
    for (int i = 0; i < 8 && kind == 0; ++i) {
        kind = output_kind(s.uav[i]);
    }
    if (kind == 0 && t->mode == SOLID && t->second_live) {
        // The game's own culling, in a list of the solid world: the second list does it again into
        // buffers of its own, in step with its own drawing. (Left to read the game's buffers, it
        // would find them as the END of the game's list leaves them, and the game uses the same
        // buffers several times over within one list.)
        kind = 3;
    }
    if (kind != 0) {
        snprintf(t_why, sizeof(t_why), "compute step (%s)",
                 kind == 1 ? "into something that has a twin" : kind == 2 ? "into a screen-sized picture" : "every step is being repeated");
    } else {
        const uint32_t via = twinned_input(context, ST_CS, s.use[ST_CS]);
        if (via == 0) {
            release_step(s);
            return nullptr;
        }
        snprintf(t_why, sizeof(t_why), "compute step (it reads twin %u)", via);
    }
    bool ok = true, any = false;
    for (int i = 0; i < 8 && ok; ++i) {
        if (s.uav[i] != nullptr) {
            t_use_write = true;
            s.uav_link[i] = link_for(context, s.uav[i], *t, true, t_why);
            t_use_write = false;
            ok = s.uav_link[i] != nullptr;
            any = true;
        }
    }
    if (!ok || !any) {
        release_step(s);
        return nullptr;
    }
    for (int i = 0; i < 8; ++i) {
        if (s.uav_link[i] != nullptr && !counter_ready(s.uav_link[i])) {
            // An output whose hidden counter is not known for the twin yet: do not repeat the step.
            // Its outputs' twins are copied from the originals again before their next use.
            for (int k = 0; k < 8; ++k) {
                if (s.uav_link[k] != nullptr) note_write(*t, s.uav_link[k]->holder, true, 6);
            }
            ++s_held;
            release_step(s);
            return nullptr;
        }
    }
    ++s_dispatches;
    return &s;
}

// The short path for the solid world's geometry: after the game's own call, the same call again
// into the twins, with the other eye's camera.
bool scenetwin::solid_begin(ID3D11DeviceContext* context) {
    if (!s_stereo.load(std::memory_order_relaxed) || !s_enabled.load(std::memory_order_relaxed) || t_inside) {
        return false;
    }
    if (!shaderlist::shift_active()) {
        return false; // drawing every step twice without the altered shaders is far too slow
    }
    auto* t = track_of(context);
    if (t == nullptr || t->mode != SOLID || !t->solid_ready) {
        return false;
    }
    if (!t->immediate) {
        // In a command list the solid world's steps go to the second context (solid_second). A step
        // that gets here was recorded before that context was ready.
        ++s_solid_lost;
        return false;
    }
    if (t->om_uav_count != 0) {
        ++s_solid_lost;
        return false;
    }
    t_inside = true;
    t->restore_count = 0;
    // The same way as in the second lists: the altered shaders add the eye's shift (the value the
    // last second list was played with). It has to be the very same sum as there: the solid world's
    // pictures are drawn only where the depth EQUALS what the depth pass left, and that pass may
    // have gone through a list. (Until 28 Nov these steps were given a changed camera block instead:
    // nearly the same place, never the same bits.)
    {
        ID3D11Buffer* eye = eye_buffer(context);
        const bool hull = stage_shader(context, ST_HS) != nullptr;
        const int eye_stages[3]{ ST_VS, ST_GS, ST_DS };
        for (const int stage : eye_stages) {
            ID3D11Buffer* old = nullptr;
            (context->*k_stage[stage].get_cb)(shadershift::k_slot, 1, &old);
            ID3D11Buffer* wanted = (stage == ST_VS && hull) ? nullptr : eye;
            (context->*k_stage[stage].set_cb)(shadershift::k_slot, 1, &wanted);
            t->restore[t->restore_count++] = { (uint8_t)stage, (uint8_t)shadershift::k_slot, old };
        }
    }
    ID3D11RenderTargetView* targets[8]{};
    for (int i = 0; i < 8; ++i) {
        targets[i] = t->solid_twin[i].Get();
    }
    context->OMSetRenderTargets(8, targets, t->solid_twin_dsv.Get());
    ++s_solid_draws;
    return true;
}

void scenetwin::solid_end(ID3D11DeviceContext* context) {
    auto* t = track_of(context);
    if (t != nullptr) {
        for (unsigned i = 0; i < t->restore_count; ++i) {
            auto& r = t->restore[i];
            (context->*k_stage[r.stage].set_cb)(r.slot, 1, &r.buffer);
            if (r.buffer != nullptr) {
                r.buffer->Release();
            }
        }
        t->restore_count = 0;
        ID3D11RenderTargetView* targets[8]{};
        for (int i = 0; i < 8; ++i) {
            targets[i] = t->solid_orig[i].Get();
        }
        context->OMSetRenderTargets(8, targets, t->solid_orig_dsv.Get());
    }
    t_inside = false;
}

namespace {
    // Why both eyes cannot be drawn, or nullptr if they can: the solid world is drawn for the other
    // eye by shaders altered when the game made them, in command lists of our own.
    const char* two_eyes_obstacle() {
        if (!shaderlist::shift_active()) {
            return "the mod could not watch the game's shaders being made when the game started (see vrframework.log), so the solid world cannot be "
                   "drawn for the other eye";
        }
        if (!s_state_hooks.load()) {
            return "the mod could not get at all of the game's drawing settings when the game started (see vrframework.log, \"for second lists\"), so "
                   "it cannot record the other eye's drawing";
        }
        return nullptr;
    }
}

void scenetwin::note_game_draws(unsigned count) {
    s_game_draws.fetch_add(count, std::memory_order_relaxed);
}

unsigned scenetwin::game_draws_last_frame() {
    return s_last_game_draws.load(std::memory_order_relaxed);
}

unsigned scenetwin::frames_without_drawing() {
    return s_drawing_seen.load(std::memory_order_relaxed) ? s_frames_no_drawing.load(std::memory_order_relaxed) : 0;
}

void scenetwin::sets_last_frame(unsigned* large, unsigned* scene) {
    *large = s_last_large_sets.load(std::memory_order_relaxed);
    *scene = s_last_scene_sets.load(std::memory_order_relaxed);
}

void scenetwin::set_two_eyes(bool on) {
    if (on) {
        if (const char* why = two_eyes_obstacle()) {
            // Nothing is switched on: the mod stays with one eye drawn each game frame.
            spdlog::warn("[SceneTwin] both eyes every game frame: NOT switched on: {}. One eye is drawn each game frame instead. ({})", why, shaderlist::summary());
            return;
        }
    }
    spdlog::info("[SceneTwin] both eyes every game frame: switched {} ({}; {})", on ? "on" : "off", shaderlist::shift_summary(), shaderlist::summary());
    if (on) {
        set_selective(true);
        set_stereo(true); // gives the second pass the other eye's camera as well
        set_show_twin(false);
        set_enabled(true);
    } else {
        set_enabled(false);
        set_stereo(false);
        set_camera(false);
    }
}

bool scenetwin::two_eyes() {
    return s_enabled.load() && s_camera.load() && s_stereo.load();
}

std::string scenetwin::two_eyes_text() {
    if (const char* why = two_eyes_obstacle()) {
        return std::string{ "NOT WORKING: " } + why + ". One eye is drawn each game frame instead.";
    }
    if (!s_enabled.load()) {
        return "Off.";
    }
    if (!s_stereo.load() || !s_camera.load()) {
        return "Off: only the test of the machinery is running (the headset is shown the usual alternating pictures).";
    }
    const uint32_t lists = s_last_replayed_lists.load(), steps = s_last_replayed_steps.load() + s_last_solid_draws.load(), lost = s_last_solid_lost.load();
    if (lists == 0 && steps == 0) {
        return "On, but NOT WORKING yet: nothing of the solid world was drawn for the other eye last frame.";
    }
    char text[300]{};
    snprintf(text, sizeof(text), "On and working: last frame %u lists (%u drawing steps of the solid world in them) were drawn for the other eye%s", lists, steps,
             lost == 0 ? "." : "");
    std::string out{ text };
    if (lost != 0) {
        out += "; " + std::to_string(lost) + " steps were missed.";
    }
    return out;
}

void scenetwin::begin_repeat(ID3D11DeviceContext* context, Step* step) {
    auto& s = *step;
    t_inside = true;
    // Speed-ups, level 5 (see keep_stage): on our second context only, and not while the study
    // record looks at what each step is given.
    const bool on_second = s.track != nullptr && s.track->second.Get() == context;
    s.kept = on_second && speedup(scenetwin::k_keep_settings) && s_uses_left.load(std::memory_order_relaxed) <= 0;
    if (on_second && !s.kept && s.track->kept_count != 0) {
        kept_settle(*s.track, context, true); // (the level has just been lowered: back to what the game selected)
    }
    if (s.kept) {
        s_kept_steps.fetch_add(1, std::memory_order_relaxed);
    }
    crop_for_repeat(s.track, context, s.compute, 1);
    if (s.track != nullptr) {
        ++s.track->watch_repeats;
        if (s.track->watch_shaders.size() < 256) {
            ComPtr<ID3D11DeviceChild> shader{};
            if (s.compute) {
                ComPtr<ID3D11ComputeShader> cs{};
                context->CSGetShader(&cs, nullptr, nullptr);
                shader = cs;
            } else {
                ComPtr<ID3D11PixelShader> ps{};
                context->PSGetShader(&ps, nullptr, nullptr);
                shader = ps;
            }
            s.track->watch_shaders.emplace_back(s.compute ? 'c' : 'p', shader != nullptr ? shaderlist::hash_of(shader.Get()) : 0);
        }
    }
    if (s.track != nullptr && s.track->second.Get() == context && scenegrab::timing()) {
        // Timing: where the graphics card's time for the other eye goes, by kind of step. A mark
        // goes into the second list whenever the kind changes (SceneGrab adds the stretches up).
        int kind = s.track->mode == SOLID ? 6 : 1; // compute: inside a list of the solid world (the game's culling), or elsewhere
        if (!s.compute) {
            kind = 5; // depth only
            if (s.rtv[0] != nullptr) {
                ComPtr<ID3D11Resource> target{};
                s.rtv[0]->GetResource(&target);
                ComPtr<ID3D11Texture2D> picture{};
                D3D11_TEXTURE2D_DESC d{};
                if (target != nullptr && SUCCEEDED(target.As(&picture))) {
                    picture->GetDesc(&d);
                }
                const bool full = d.Width == s_scene_w.load(std::memory_order_relaxed) && d.Height == s_scene_h.load(std::memory_order_relaxed);
                kind = !full ? 4 : (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 2 : 3);
            }
        }
        if (s.track->time_kind != kind) {
            s.track->time_kind = (int8_t)kind;
            scenegrab::mark_part(context, 6 + (unsigned)kind);
        }
    }
    if (s_uses_left.load(std::memory_order_relaxed) > 0) {
        capture_step(context, s); // study aid: what this step runs and is given
    }
    if (s.compute) {
        ID3D11UnorderedAccessView* twins[8]{};
        for (int i = 0; i < 8; ++i) {
            twins[i] = s.uav_link[i] != nullptr ? static_cast<ID3D11UnorderedAccessView*>(s.uav_link[i]->twin.Get()) : nullptr;
        }
        context->CSSetUnorderedAccessViews(0, 8, twins, s.uav_counts);
        if (s.kept) {
            keep_stage(context, ST_CS, s);
            kept_compact(*s.track);
        } else {
            substitute_stage(context, ST_CS, s);
        }
        return;
    }
    ID3D11RenderTargetView* targets[8]{};
    for (int i = 0; i < 8; ++i) {
        targets[i] = s.rt_link[i] != nullptr ? static_cast<ID3D11RenderTargetView*>(s.rt_link[i]->twin.Get()) : nullptr;
    }
    auto* depth = s.ds_link != nullptr ? static_cast<ID3D11DepthStencilView*>(s.ds_link->twin.Get()) : s.dsv;
    if (s.uav_count != 0) {
        ID3D11UnorderedAccessView* twins[8]{};
        for (unsigned i = 0; i < s.uav_count; ++i) {
            twins[i] = s.uav_link[i] != nullptr ? static_cast<ID3D11UnorderedAccessView*>(s.uav_link[i]->twin.Get()) : nullptr;
        }
        context->OMSetRenderTargetsAndUnorderedAccessViews(std::min(8u, s.uav_start), targets, depth, s.uav_start, s.uav_count, twins, s.uav_counts);
    } else if (s.kept) {
        // Selected only if they are not the ones selected already (the step before this one was
        // mostly drawn into the same pictures), and left selected afterwards.
        if (s.ui_flat) {
            for (auto& x : targets) {
                x = nullptr; // a flat step of the HUD: on the panel already, not in this eye's picture
            }
            depth = nullptr;
        }
        ID3D11RenderTargetView* have[8]{};
        ID3D11DepthStencilView* have_depth = nullptr;
        context->OMGetRenderTargets(8, have, &have_depth);
        bool same = have_depth == depth;
        for (int i = 0; i < 8; ++i) {
            same = same && have[i] == targets[i];
            if (have[i] != nullptr) have[i]->Release();
        }
        if (have_depth != nullptr) have_depth->Release();
        if (!same) {
            context->OMSetRenderTargets(8, targets, depth);
        }
        (same ? s_kept_targets_same : s_kept_targets).fetch_add(1, std::memory_order_relaxed);
        s.track->kept_targets = true;
    } else {
        context->OMSetRenderTargets(8, targets, depth);
    }
    if (s.ui_flat && !(s.kept && s.uav_count == 0)) {
        context->OMSetRenderTargets(0, nullptr, nullptr); // a flat step of the HUD: on the panel already, not in this eye's picture
    }
    note_hud_depth(s);
    if (s.kept) {
        keep_stage(context, ST_VS, s);
        keep_stage(context, ST_PS, s);
    } else {
        substitute_stage(context, ST_VS, s);
        substitute_stage(context, ST_PS, s);
    }
    shift_ui(context, s);
    s.use[ST_GS] = stage_use(context, ST_GS);
    if (s.use[ST_GS].bound) {
        s.kept ? keep_stage(context, ST_GS, s) : substitute_stage(context, ST_GS, s);
    }
    s.use[ST_HS] = stage_use(context, ST_HS);
    if (s.use[ST_HS].bound) {
        s.use[ST_DS] = stage_use(context, ST_DS);
        s.kept ? keep_stage(context, ST_HS, s) : substitute_stage(context, ST_HS, s);
        s.kept ? keep_stage(context, ST_DS, s) : substitute_stage(context, ST_DS, s);
    }
    if (s.kept) {
        keep_geometry(context, s);
        kept_compact(*s.track);
    } else {
        substitute_geometry(context, s);
    }
}

void scenetwin::end_repeat(ID3D11DeviceContext* context, Step* step) {
    auto& s = *step;
    if (find_on() && s.track != nullptr && !s.track->immediate) {
        find_step(*s.track, context, context == s.track->second.Get() ? 1 : 0, s.compute ? 'c' : 'p');
    }
    unshift_ui(context);
    put_back(context, s); // (speed-ups, level 5: there is nothing to put back; see keep_stage)
    crop_for_repeat(s.track, context, s.compute, 0);
    const UINT keep[8]{ 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF };
    const bool on_second = s.track != nullptr && s.track->second.Get() == context;
    if (s.compute) {
        context->CSSetUnorderedAccessViews(0, 8, s.uav, keep);
    } else if (s.uav_count != 0) {
        context->OMSetRenderTargetsAndUnorderedAccessViews(std::min(8u, s.uav_start), s.rtv, s.dsv, s.uav_start, s.uav_count, s.uav, keep);
        if (on_second) {
            s.track->kept_targets = false;
        }
    } else if (!s.kept) {
        context->OMSetRenderTargets(8, s.rtv, s.dsv);
        if (on_second) {
            s.track->kept_targets = false;
        }
    }
    release_step(s);
    t_inside = false;
}

ID3D11Buffer* scenetwin::repeat_buffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer) {
    if (buffer == nullptr) {
        return nullptr;
    }
    auto* h = get_holder(buffer);
    if (h == nullptr) {
        return buffer;
    }
    if (auto* t = track_of(context)) {
        note_use(*t, h);
    }
    auto* twin = static_cast<ID3D11Buffer*>(h->twin.Get());
    h->Release(); // the original keeps it (and so the twin) alive
    return twin;
}

bool scenetwin::before_copy(ID3D11DeviceContext* context, ID3D11Resource* dst, ID3D11Resource* src, ID3D11Resource** twin_dst, ID3D11Resource** twin_src) {
    if (!s_enabled.load(std::memory_order_relaxed) || t_inside || dst == nullptr || src == nullptr) {
        return false;
    }
    auto* t = track_of(context);
    if (t == nullptr) {
        return false;
    }
    Guard guard{};
    if (t->mode == SKIP) {
        if (auto* h = get_holder(dst)) {
            note_write(*t, h, true, 5);
            h->Release();
        }
        return false;
    }
    // A copy only moves data. If neither end has a twin, the result is the same for both passes
    // and stays shared (this is what the game's loading of textures looks like).
    auto* hs = get_holder(src);
    auto* hd = get_holder(dst);
    if (hs == nullptr && hd == nullptr) {
        // ...except, in a list of the solid world while a second list is recorded, copies into
        // buffers: that is how the game's culling starts its work buffers afresh (see before_dispatch).
        D3D11_RESOURCE_DIMENSION dim{};
        dst->GetType(&dim);
        if (!(t->mode == SOLID && t->second_live && dim == D3D11_RESOURCE_DIMENSION_BUFFER)) {
            return false;
        }
    }
    if (hd == nullptr) {
        hd = ensure_holder(context, dst, "copy");
    }
    if (hd == nullptr) {
        if (hs != nullptr) {
            hs->Release();
        }
        return false;
    }
    note_use(*t, hd);
    *twin_dst = hd->twin.Get();
    hd->Release();
    *twin_src = src;
    if (hs != nullptr) {
        note_use(*t, hs);
        *twin_src = hs->twin.Get();
        hs->Release();
    }
    ++s_copies;
    return true;
}

bool scenetwin::before_copy_count(ID3D11DeviceContext* context, ID3D11Buffer* dst, ID3D11UnorderedAccessView* src, ID3D11Buffer** twin_dst,
                                  ID3D11UnorderedAccessView** twin_src) {
    if (!s_enabled.load(std::memory_order_relaxed) || t_inside || dst == nullptr || src == nullptr) {
        return false;
    }
    auto* t = track_of(context);
    if (t == nullptr) {
        return false;
    }
    Guard guard{};
    if (t->mode == SKIP) {
        if (auto* h = get_holder(dst)) {
            note_write(*t, h, true, 5);
            h->Release();
        }
        return false;
    }
    auto* l = link_for(context, src, *t, false, "");
    auto* hd = get_holder(dst);
    if (l == nullptr && hd == nullptr) {
        return false; // neither end has a twin: the same for both passes
    }
    if (hd == nullptr) {
        hd = ensure_holder(context, dst, "copy of a counter");
    }
    if (hd == nullptr) {
        if (l != nullptr) {
            l->Release();
        }
        return false;
    }
    note_use(*t, hd);
    *twin_dst = static_cast<ID3D11Buffer*>(hd->twin.Get());
    hd->Release();
    *twin_src = src;
    if (l != nullptr) {
        if (counter_ready(l)) {
            *twin_src = static_cast<ID3D11UnorderedAccessView*>(l->twin.Get());
        }
        l->Release(); // the original view keeps the link (and so the twin view) alive
    }
    ++s_copies;
    return true;
}

namespace {
    template <typename V> V* twin_view_of(ID3D11DeviceContext* context, V* view) {
        if (!s_enabled.load(std::memory_order_relaxed) || t_inside || view == nullptr) {
            return nullptr;
        }
        auto* t = track_of(context);
        if (t == nullptr) {
            return nullptr;
        }
        scenetwin::Guard guard{};
        t_touch_only = true;
        auto* l = link_for(context, view, *t, false, "");
        t_touch_only = false;
        if (l == nullptr) {
            return nullptr;
        }
        l->holder->clear_seen.store(true, std::memory_order_relaxed);
        auto* twin = static_cast<V*>(l->twin.Get());
        twin->AddRef();
        l->Release();
        ++s_clears;
        return twin;
    }
}

ID3D11RenderTargetView* scenetwin::twin_view(ID3D11DeviceContext* context, ID3D11RenderTargetView* view) { return twin_view_of(context, view); }
ID3D11DepthStencilView* scenetwin::twin_view(ID3D11DeviceContext* context, ID3D11DepthStencilView* view) { return twin_view_of(context, view); }
ID3D11UnorderedAccessView* scenetwin::twin_view(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* view) { return twin_view_of(context, view); }
ID3D11ShaderResourceView* scenetwin::twin_view(ID3D11DeviceContext* context, ID3D11ShaderResourceView* view) { return twin_view_of(context, view); }

// ---- second lists: what the hooks in FrameLog.cpp ask --------------------------------------------
void scenetwin::set_state_hooks(bool ok) {
    s_state_hooks = ok;
}

bool scenetwin::second_wanted_at_startup() {
    return shaderlist::shift_active();
}

ID3D11DeviceContext* scenetwin::second_of(ID3D11DeviceContext* context) {
    return second_context(context);
}

ID3D11DeviceContext* scenetwin::repeat_context(ID3D11DeviceContext* context) {
    Track* t = nullptr;
    if (auto* second = second_context(context, &t)) {
        ++t->second_steps;
        ++s_second_tail;
        return second;
    }
    return context;
}

// The game selects pictures to draw into: the second context gets the same, except for the solid
// world, where it gets the twins and (in the altered shaders' slot) the eye's shift.
void scenetwin::second_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth,
                               bool with_uavs, unsigned uav_start, unsigned uav_count, ID3D11UnorderedAccessView* const* uavs) {
    Track* t = nullptr;
    auto* second = second_context(context, &t);
    if (second == nullptr) {
        return;
    }
    Guard guard{};
    const bool keep_targets = count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL;
    bool solid = t->mode == SOLID && t->solid_ready;
    ID3D11RenderTargetView* rt[8]{};
    ID3D11DepthStencilView* ds = depth;
    if (!keep_targets) {
        for (unsigned i = 0; i < count && i < 8; ++i) {
            rt[i] = solid ? t->solid_twin[i].Get() : (targets != nullptr ? targets[i] : nullptr);
        }
        if (solid) {
            ds = t->solid_twin_dsv.Get();
        }
    }
    if (with_uavs) {
        const bool keep_uavs = uav_count == D3D11_KEEP_UNORDERED_ACCESS_VIEWS;
        ID3D11UnorderedAccessView* uv[8]{};
        Link* held[8]{}; // kept until the twins are selected (from then on the context keeps them alive)
        UINT keep[8]{ 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF };
        if (!keep_uavs && uavs != nullptr) {
            for (unsigned i = 0; i < uav_count && i < 8; ++i) {
                uv[i] = uavs[i];
                if (solid && uavs[i] != nullptr) {
                    // What the solid world's steps write besides pictures: the other eye's steps
                    // write a twin of it, never the game's own.
                    if (auto* l = link_for(context, uavs[i], *t, true, "the solid world, drawn for the other eye too (an output besides the pictures)")) {
                        uv[i] = static_cast<ID3D11UnorderedAccessView*>(l->twin.Get());
                        held[i] = l;
                    } else {
                        uv[i] = nullptr;
                        solid = false;
                        t->solid_ready = false; // its steps are then not drawn for the other eye (counted)
                    }
                }
            }
        }
        second->OMSetRenderTargetsAndUnorderedAccessViews(keep_targets ? D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL : std::min(count, 8u), keep_targets ? nullptr : rt,
                                                          keep_targets ? nullptr : ds, uav_start, keep_uavs ? D3D11_KEEP_UNORDERED_ACCESS_VIEWS : std::min(uav_count, 8u),
                                                          keep_uavs ? nullptr : uv, keep_uavs ? nullptr : keep);
        for (auto* l : held) {
            if (l != nullptr) {
                l->Release();
            }
        }
    } else if (!keep_targets) {
        second->OMSetRenderTargets(std::min(count, 8u), rt, ds);
    }
    if (!keep_targets) {
        t->kept_targets = false; // (speed-ups, level 5: the pictures selected are the game's again, or the solid world's twins)
    }
    if (solid != t->second_solid) {
        // Into or out of the solid world: its vertex-stage shaders take the eye's shift from a buffer
        // of ours; everything else is given the other eye's camera instead and must not be shifted
        // as well. (With tessellation the domain shader makes the position; the vertex shader then
        // hands on a world position under the position's name and must add nothing.)
        ID3D11Buffer* eye = solid ? eye_buffer(context) : nullptr;
        ID3D11Buffer* vertex = t->hull ? nullptr : eye;
        second->VSSetConstantBuffers(shadershift::k_slot, 1, &vertex);
        second->GSSetConstantBuffers(shadershift::k_slot, 1, &eye);
        second->DSSetConstantBuffers(shadershift::k_slot, 1, &eye);
        t->second_solid = solid;
    }
}

// The game selects a depth test. With the test off a step cannot be geometry of the world: it
// works on the screen (the step that marks the skin's pixels in the stencil, square by square, is
// drawn so among the solid world's, 29 Nov). Such a step must not get the eye's shift, which moved
// its squares some 60 pixels sideways.
void scenetwin::on_depth_state(ID3D11DeviceContext* context, ID3D11DepthStencilState* state) {
    if (!s_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    auto* t = cached_track(context);
    if (t == nullptr) {
        return;
    }
    bool off = false;
    if (state != nullptr) {
        D3D11_DEPTH_STENCIL_DESC d{};
        state->GetDesc(&d);
        off = d.DepthEnable == FALSE;
    }
    t->depth_off = off;
}

bool scenetwin::flat_begin(ID3D11DeviceContext* context) {
    auto* t = cached_track(context);
    if (t == nullptr || !t->depth_off || !t->second_solid || t->second == nullptr) {
        return false;
    }
    Guard guard{};
    ID3D11Buffer* none = nullptr;
    t->second->VSSetConstantBuffers(shadershift::k_slot, 1, &none);
    t->second->GSSetConstantBuffers(shadershift::k_slot, 1, &none);
    t->second->DSSetConstantBuffers(shadershift::k_slot, 1, &none);
    s_flat_steps.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void scenetwin::flat_end(ID3D11DeviceContext* context) {
    auto* t = cached_track(context);
    if (t == nullptr || t->second == nullptr) {
        return;
    }
    Guard guard{};
    ID3D11Buffer* eye = eye_buffer(context);
    ID3D11Buffer* vertex = t->hull ? nullptr : eye;
    t->second->VSSetConstantBuffers(shadershift::k_slot, 1, &vertex);
    t->second->GSSetConstantBuffers(shadershift::k_slot, 1, &eye);
    t->second->DSSetConstantBuffers(shadershift::k_slot, 1, &eye);
}

bool scenetwin::noting() {
    return s_notes_state.load(std::memory_order_relaxed) == 2;
}

void scenetwin::note_step(ID3D11DeviceContext* game, ID3D11DeviceContext* other, int path) {
    note_depth_step(game, other, path);
}

// The game set a run of constant buffers (with offsets) that covers the slot the eye's shift is in:
// on the second context ours goes back into it.
void scenetwin::second_keep_eye(ID3D11DeviceContext* context, int stage, unsigned start, unsigned count) {
    if ((stage != ST_VS && stage != ST_GS && stage != ST_DS) || start > shadershift::k_slot || start + count <= shadershift::k_slot) {
        return;
    }
    Track* t = nullptr;
    auto* second = second_context(context, &t);
    if (second == nullptr || !t->second_solid) {
        return;
    }
    Guard guard{};
    ID3D11Buffer* eye = (stage == ST_VS && t->hull) ? nullptr : eye_buffer(context);
    (second->*k_stage[stage].set_cb)(shadershift::k_slot, 1, &eye);
    ++s_eye_kept;
}

void scenetwin::on_hull_shader(ID3D11DeviceContext* context, bool bound) {
    Track* t = nullptr;
    auto* second = second_context(context, &t);
    if (second == nullptr || t->hull == bound) {
        return;
    }
    t->hull = bound;
    if (t->second_solid) {
        Guard guard{};
        ID3D11Buffer* vertex = bound ? nullptr : eye_buffer(context);
        second->VSSetConstantBuffers(shadershift::k_slot, 1, &vertex);
    }
}

// What the second context is given in place of pictures and tables the game selects for a shader
// stage: while the solid world is drawn, their twins where they have one (the other eye's culling
// results, above all). Otherwise the same (repeated steps find their twins step by step).
ID3D11ShaderResourceView* const* scenetwin::second_inputs(ID3D11DeviceContext* context, int stage, unsigned count, ID3D11ShaderResourceView* const* views,
                                                          ID3D11ShaderResourceView** room) {
    auto* t = cached_track(context);
    if (stage == ST_CS || t == nullptr || t->mode != SOLID || views == nullptr || count > D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
        return views;
    }
    bool any = false;
    for (unsigned i = 0; i < count; ++i) {
        room[i] = views[i];
        if (views[i] == nullptr) {
            continue;
        }
        ComPtr<ID3D11Resource> resource{};
        views[i]->GetResource(&resource);
        if (resource == nullptr || !maybe_twinned(resource.Get())) {
            continue;
        }
        Guard guard{};
        if (auto* l = link_for(context, views[i], *t, false, "")) {
            room[i] = static_cast<ID3D11ShaderResourceView*>(l->twin.Get());
            l->Release(); // the original view keeps the link (and so the twin view) alive
            any = true;
        }
    }
    return any ? room : views;
}

ID3D11Buffer* const* scenetwin::second_constants(ID3D11DeviceContext* context, int stage, unsigned start, unsigned count, ID3D11Buffer* const* buffers,
                                                 ID3D11Buffer** room) {
    auto* t = cached_track(context);
    if (t == nullptr || !t->second_solid || buffers == nullptr || (stage != ST_VS && stage != ST_GS && stage != ST_DS) || start > shadershift::k_slot ||
        start + count <= shadershift::k_slot || count > D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT) {
        return buffers;
    }
    // The game sets the slot the altered shaders take the eye's shift from: ours stays in it.
    for (unsigned i = 0; i < count; ++i) {
        room[i] = buffers[i];
    }
    room[shadershift::k_slot - start] = (stage == ST_VS && t->hull) ? nullptr : eye_buffer(context);
    return room;
}

ID3D11Buffer* const* scenetwin::second_vertex_buffers(ID3D11DeviceContext* context, unsigned count, ID3D11Buffer* const* buffers, ID3D11Buffer** room) {
    auto* t = cached_track(context);
    if (t == nullptr || t->mode != SOLID || buffers == nullptr || count > D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
        return buffers;
    }
    bool any = false;
    for (unsigned i = 0; i < count; ++i) {
        room[i] = buffers[i];
        if (buffers[i] != nullptr && maybe_twinned(buffers[i])) {
            if (auto* h = get_holder(buffers[i])) {
                Guard guard{};
                note_use(*t, h);
                room[i] = static_cast<ID3D11Buffer*>(h->twin.Get());
                h->Release();
                any = true;
            }
        }
    }
    return any ? room : buffers;
}

ID3D11Buffer* scenetwin::second_index_buffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer) {
    auto* t = cached_track(context);
    if (t == nullptr || t->mode != SOLID || buffer == nullptr || !maybe_twinned(buffer)) {
        return buffer;
    }
    if (auto* h = get_holder(buffer)) {
        Guard guard{};
        note_use(*t, h);
        auto* twin = static_cast<ID3D11Buffer*>(h->twin.Get());
        h->Release();
        return twin;
    }
    return buffer;
}

// Speed-ups, level 5: the game has selected inputs itself (and the same has been done on the second
// context): what a repeated step had left selected in those slots is no longer there.
void scenetwin::second_set(ID3D11DeviceContext* context, int kind, int stage, unsigned start, unsigned count) {
    auto* t = cached_track(context);
    if (t == nullptr || t->kept_count == 0) {
        return;
    }
    kept_forget(*t, kind, stage, start, count);
}

// A drawing step of the solid world in a list being recorded: the context to draw it on for the
// other eye (nullptr: not this way).
ID3D11DeviceContext* scenetwin::solid_second(ID3D11DeviceContext* context) {
    Track* t = nullptr;
    auto* second = second_context(context, &t);
    if (second == nullptr || t->mode != SOLID || !t->solid_ready || !t->second_solid) {
        return nullptr;
    }
    if (t->kept_drawing || t->kept_targets) {
        kept_before_solid(*t, second, context); // speed-ups, level 5: back to what the game selected
    }
    t->has_solid = true;
    ++t->solid_left;
    ++t->second_steps;
    if (t->time_kind != 0) {
        t->time_kind = 0;
        scenegrab::mark_part(second, 6); // timing: the solid world
    }
    return second;
}

bool scenetwin::append_buffer(ID3D11Resource* resource) {
    const size_t first = append_slot(resource);
    for (size_t i = 0; i < 8; ++i) {
        auto* x = s_append[(first + i) & 255].load(std::memory_order_relaxed);
        if (x == resource) {
            return true;
        }
        if (x == nullptr) {
            return false;
        }
    }
    return false;
}

void scenetwin::note_append_buffer(ID3D11Resource* resource) {
    const size_t first = append_slot(resource);
    for (size_t i = 0; i < 8; ++i) {
        auto& slot = s_append[(first + i) & 255];
        auto* x = slot.load(std::memory_order_relaxed);
        if (x == resource) {
            return;
        }
        if (x == nullptr) {
            ID3D11Resource* none = nullptr;
            if (slot.compare_exchange_strong(none, resource)) {
                resource->AddRef(); // kept for good, so that the address cannot come to mean another buffer
                return;
            }
            if (none == resource) {
                return;
            }
        }
    }
}
