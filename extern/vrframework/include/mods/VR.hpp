#pragma once
#include <mutex>

// The VR mod: OpenXR runtime ownership, AFR (alternate eye per engine frame) bookkeeping, pose
// accessors for the engine camera hooks, and D3D11 submission. Derived from praydog/REFramework
// src/mods/VR.{hpp,cpp} (MIT) via elliotttate/vrframework (MIT), rewritten for the anvil port's
// call pattern:
//
//   engine thread (BeginFrame task), engine frame E:
//       vr->m_engine_frame_count++;                // -> E
//       vr->update_hmd_state(E);                   // selects the eye for the camera work done
//                                                  // during E (parity of E); at a pair start,
//                                                  // predicts the head pose for the pair
//       vr->m_render_frame_count = E - 1;          // the frame the renderer is presenting now
//       vr->on_begin_rendering(E - 1);
//   render thread (ViewPreRender task):
//       vr->m_presenter_frame_count = m_render_frame_count;   // stamp for the upcoming present
//   camera hooks: get_rotation(0) / get_transform(0) / get_current_eye_transform() /
//                 get_transform_offset() / get_runtime()->frustums[0]
//   present: the stamp says which engine frame's image this is. Left-eye images are kept in a
//            texture; when the matching right-eye image arrives, both are submitted together with
//            the pose the pair was rendered from (one complete wait/begin/end per pair).
//
// The camera for engine frame E is rendered and presented one engine frame later, which is why
// the engine code sets m_render_frame_count = E - 1 (same convention as REFramework, where the
// camera uses the engine frame count and presentation uses a snapshot of it).

#include <array>
#include <atomic>
#include <chrono>
#include <memory>

#include "Mod.hpp"
#include "Math.hpp"
#include "vr/VRRuntime.hpp"
#include "vr/runtimes/OpenXR.hpp"

#include <windows.h>
#include <xinput.h>

class VR : public Mod {
public:
    static std::shared_ptr<VR>& get();

    std::string_view get_name() const override { return "VR"; }
    std::optional<std::string> on_initialize() override;
    std::optional<std::string> on_initialize_d3d_thread() override;
    void on_draw_ui() override;
    void on_frame() override;
    void on_present() override;
    void on_post_frame() override;
    void on_post_present() override;
    void on_device_reset() override;
    void on_config_load(const utility::Config& cfg, bool set_defaults) override;
    void on_config_save(utility::Config& cfg) override;

    // --- runtime --------------------------------------------------------------
    VRRuntime* get_runtime() const { return m_openxr ? (VRRuntime*)m_openxr.get() : (VRRuntime*)m_null_runtime.get(); }
    bool is_hmd_active() const;

    auto get_hmd_width() const { return m_openxr ? m_openxr->get_width() : 0u; }
    auto get_hmd_height() const { return m_openxr ? m_openxr->get_height() : 0u; }

    // --- poses (for the engine camera hooks) ------------------------------------
    // Index 0 = HMD. Poses come from the eye pair currently being rendered, so the camera and
    // the submitted projection layer always agree.
    Matrix4x4f get_rotation(uint32_t index) const;          // orientation only
    Matrix4x4f get_transform(uint32_t index) const;         // orientation + recentered, scaled position
    Matrix4x4f get_current_eye_transform(bool flip = false) const;
    Matrix4x4f get_transform_offset() const { return m_sim_enabled ? Matrix4x4f{ 1.0f } : m_rotation_offset; }
    Quaternion get_rotation_offset() const { return glm::quat_cast(m_rotation_offset); }
    VRRuntime::Eye get_current_render_eye() const { return m_render_eye; }
    uint32_t get_camera_frame() const { return m_camera_frame; }   // engine frame the camera hooks are working on

    // --- both eyes drawn every game frame (hooks/SceneTwin.hpp) ----------------------
    // True while every game frame is shown as a picture pair of its own (the mod draws the other
    // eye's picture alongside the game's): each frame then has its own head pose.
    bool both_eyes_each_frame() const;
    // The rows above what either eye is shown are left out of the picture (only while both eyes are
    // drawn every frame: a few of the game's steps have to be told, see scenetwin::set_view_reach).
    int m_resize_rest{ 0 }, m_resize_there{ 0 }; // see update_native_picture
    bool m_rows_seen{ false }; // rows_left_out() when update_native_picture was last called
    bool rows_left_out() const { return m_speedups->value() && m_trim_rows->value() && m_two_eyes->value() && m_fixed_main_eye->value(); }
    // Engine thread: the scene camera a frame was drawn with (16 floats: rows right, forward, up,
    // position) and its near plane. Needed to find where things were in an eye's last picture.
    // `game_place`, if known: where the game's own camera stands, without the head's place.
    void note_frame_camera(uint32_t frame, const float* world, float near_plane, const float* game_place = nullptr);
    // The HUD as a panel standing still in the room, like a see-through wall in front of the player
    // (both eyes drawn every game frame only). The game side lays the HUD out in a fixed rectangle
    // of the picture and says, every engine frame, which rectangle and where the wall stands:
    // straight ahead of the recentred view, `distance` metres away, its centre `offset_tan`
    // (tangent, + up) above eye height, spanning `half_w` x `half_h` (tangents) as seen from there.
    // Past `yaw_limit` (radians) of head turn the wall is brought along so the HUD stays in view.
    struct HudWall {
        bool on{ false };
        int32_t rect[4]{}; // left, top, width, height in the picture
        float half_w{ 0.0f }, half_h{ 0.0f }, offset_tan{ 0.0f }, distance{ 3.0f }, yaw_limit{ 0.5f };
        // A menu the game lays over the world and works with the mouse: how many pixels of the
        // picture the game takes the mouse to move, across and down, for each pixel Windows'
        // pointer moves, both counted from the middle of `rect`. The game side knows (it is the
        // game's doing); 1, 1: the game's place is Windows' own.
        float pointer_gain[2]{ 1.0f, 1.0f };
        float pointer_down{ 0.0f }; // and this many pixels further down (a picture that reaches less far up than down)
    };
    void set_hud_wall(const HudWall& wall);
    // The game's window cannot be made narrower than some shape for its height (the game refuses),
    // so across, the picture has more columns than the headset shows (1904 where 1526 would do on
    // the Rift CV1), and everything from lighting on is paid per pixel, in both eyes. With the
    // setting on: the factor by which the game side shrinks the WIDTH of what the game draws the
    // scene at (its own "resolution modifier" mechanism, across only); 1 otherwise. `width` is the
    // full picture's.
    // (Since 30 Nov also the height: with the setting on the frustum is only as high as the eyes
    // see, see OpenXR::trim_rows, and the rows wanted are the headset's own for that height.)
    void picture_scale(float width, float height, float& scale_x, float& scale_y) const;
    bool hud_wall_possible() const;
    // Present thread: where the game's mouse pointer is drawn while the HUD is such a panel (a copy
    // of the panel's picture, see scenetwin::ui_pointer_target; the caller releases it), and the
    // part of the picture the panel shows, with HudWall::pointer_gain. nullptr: no panel just now,
    // the pointer goes into the game's picture as before.
    ID3D11RenderTargetView* hud_pointer_target(ID3D11DeviceContext* context, int32_t part[4], float gain[2], float& down);
    // Inside the options menu: the HUD settings that are kept here (the object markers' distance,
    // with both eyes drawn), for the game side to show among its own HUD settings.
    void draw_hud_settings();
    // The options menu in parts (3 Dec: laid out for someone playing, not developing). The game's
    // side owns the layout and calls these inside its groups (set_menu_by_game); without one,
    // on_draw_ui shows them one after the other.
    void set_menu_by_game() { m_menu_by_game = true; }
    bool draw_menu_top();          // the headline and "Recenter view"; false: VR is not running, nothing more to show
    void draw_comfort_settings();  // head movement, world scale, eye distance
    void draw_screen_settings();   // the flat screen's distance and width
    void draw_picture_settings();  // the picture's size, edge smoothing
    void draw_advanced_settings(); // field of view scales, both eyes, speed-ups
    void draw_debugging();         // "Save both eyes' pictures", the tick for the developer's tools
    bool developer_tools() const { return m_developer_tools->value(); }
    void draw_developer_tools();   // everything for study and from tests that are over
    static void menu_note(const char* text); // a dimmer line under a setting
    // The mod's own options menu (F11) as a panel standing still in the room, at the distance of
    // the screen the game's menus are shown on (2 Dec: "can we anchor the F11 menu too? put
    // it on the same plane we put the menu screens?"). Only while both eyes are drawn every game
    // frame. Before, it was drawn into the game's picture: stuck to the head, at no distance, and
    // the both-eyes view stopped for as long as it was open.
    // Present thread, when the open menu is about to be drawn: the picture to draw it into in place
    // of the game's (cleared: see-through), or nullptr: into the game's picture, as before.
    ID3D11RenderTargetView* menu_panel_target(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer);
    // Can the menu go to the headset that way just now?
    bool menu_panel_usable() const;
    // Where straight ahead is in the picture the menu is drawn into, from its top, of its height.
    float menu_middle();
    // Is the menu open and drawn into the game's picture (the old way)?
    bool menu_in_picture() const;

    // --- test rig: pretend a headset is active, with a scripted head orientation ---------
    // Lets the VR code paths run (and be captured) on the desktop without anyone wearing the
    // headset. Nothing is submitted to the headset while this is on.
    // `rift`: the Rift CV1's figures (as the rig had them until 1 Dec) instead of the Quest 3's.
    // `width`, `height`: the picture size the simulated Quest suggests for one eye, when it is to
    // be another than Air Link's 1824 x 1968 (Virtual Desktop's is 2112 x 2304).
    void set_sim_one_eye(bool on) { m_sim_one_eye = on; }
    void set_simulated(bool enabled, bool rift = false, int width = 0, int height = 0) {
        m_sim_rift    = rift;
        m_sim_width   = width;
        m_sim_height  = height;
        m_sim_enabled = enabled;
    }
    bool is_simulated() const { return m_sim_enabled; }
    void set_sim_orientation(float yaw_deg, float pitch_deg) { m_sim_yaw = yaw_deg; m_sim_pitch = pitch_deg; }
    void set_sim_position(float right, float up, float back) { m_sim_right = right; m_sim_up = up; m_sim_back = back; } // metres from the recentred place
    // Test rig: switch one of the on/off settings by its name in vr_config.txt (false: no such setting).
    bool rig_set(std::string_view key, int value);

    void recenter_view();
    bool is_positional_tracking_enabled() const { return m_positional_tracking->value(); }

    // --- frame lifecycle (called by the engine code) ---------------------------
    void on_begin_rendering(uint32_t frame);
    void update_hmd_state(uint32_t frame);

    // --- frame counters (the engine code reads/writes these directly) -----------
    uint32_t m_engine_frame_count{ 0 };
    uint32_t m_render_frame_count{ 0 };
    uint32_t m_presenter_frame_count{ 0 };

    uint32_t m_left_eye_interval{ 0 };
    uint32_t m_right_eye_interval{ 1 };

    std::shared_ptr<runtimes::OpenXR> m_openxr{};

    // Consumers may define this (the anvil ports do, as a no-op).
    void on_xinput_get_state(uint32_t* retval, uint32_t user_index, XINPUT_STATE* state);

private:
    const runtimes::OpenXR::PairSlot* render_slot() const;
    bool ensure_swapchains();
    bool ensure_left_texture(ID3D11Device* device, ID3D11Texture2D* backbuffer);
    void reinitialize_runtime();
    bool present_flat(ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer);
    bool present_twin(ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer, uint32_t pose_key, bool is_left);
    // Before a frame is handed to the headset: the options menu's panel for it, or none. `on_screen`:
    // the flat screen is being shown, the panel stands where that screen stands; else it stands
    // where it was put when the menu was opened (in front of where `head` looked then).
    void hand_menu_panel(const XrPosef& head, bool on_screen);
    float menu_raise();

    struct FrameCamera {
        uint32_t frame{ 0xFFFFFFFF };
        float world[16]{};
        float near_plane{ 0.1f };
    };
    bool find_frame_camera(uint32_t frame, FrameCamera& out);

    std::shared_ptr<VRRuntime> m_null_runtime{ std::make_shared<VRRuntime>() };

    std::atomic<bool> m_sim_enabled{ false };
    std::atomic<bool> m_sim_rift{ false };
    std::atomic<bool> m_sim_one_eye{ false };
    std::atomic<int> m_sim_width{ 0 };
    std::atomic<int> m_sim_height{ 0 };
    // The simulated headset's field of view (tangents: outward, inward, up, down) and the picture
    // size it would suggest for one eye. From the author's logs: Rift CV1 29 Nov, Quest 3 1 Dec.
    struct SimHeadset {
        float out, in, up, down;
        int width, height;
    };
    SimHeadset sim_headset() const {
        if (m_sim_rift) {
            return SimHeadset{ 0.956f, 0.711f, 0.880f, 1.104f, 1330, 1600 };
        }
        const int w = m_sim_width, h = m_sim_height;
        if (m_sim_one_eye) {
            // For measuring: a view just as wide as one eye's, straight ahead for both, so that nothing
            // of the picture is for no one. What a picture of its own for each eye could save at most.
            const float half = 0.5f * (1.376f + 0.839f);
            return SimHeadset{ half, half, 0.966f, 1.428f, w >= 256 && h >= 256 ? w : 1824, w >= 256 && h >= 256 ? h : 1968 };
        }
        return SimHeadset{ 1.376f, 0.839f, 0.966f, 1.428f, w >= 256 && h >= 256 ? w : 1824, w >= 256 && h >= 256 ? h : 1968 };
    }
    // The view the simulated headset is drawn with (tangents: left, right, top, bottom), as OpenXR::update_frustum makes it.
    std::array<float, 4> sim_frustum() const {
        const auto h = sim_headset();
        const float tall = h.up > h.down ? h.up : h.down;
        return rows_left_out() ? std::array<float, 4>{ -h.out, h.out, h.up, -h.down } : std::array<float, 4>{ -h.out, h.out, tall, -tall };
    }
    std::atomic<float> m_sim_yaw{ 0.0f };
    std::atomic<float> m_sim_pitch{ 0.0f };
    std::atomic<float> m_sim_right{ 0.0f }, m_sim_up{ 0.0f }, m_sim_back{ 0.0f };

    // Engine-thread state.
    uint32_t m_camera_frame{ 0 };
    VRRuntime::Eye m_render_eye{ VRRuntime::Eye::LEFT };
    Matrix4x4f m_rotation_offset{ 1.0f };
    Vector3f m_recenter_position{ 0.0f };
    std::atomic<bool> m_wants_recenter{ true };

    // Present-thread state.
    bool m_wants_swapchains{ true };
    uint32_t m_last_presented_frame{ 0xFFFFFFFF };
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_left_tex{};
    // Our own copy of a pair's right image, when a shader has to read it (edge smoothing; the older way).
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_right_tex{};
    bool m_have_left{ false };
    uint32_t m_left_pair{ 0 };
    std::chrono::steady_clock::time_point m_last_frame_loop{};
    uint64_t m_submitted_pairs{ 0 };
    uint64_t m_dropped_pairs{ 0 };
    uint64_t m_empty_frames{ 0 };
    uint64_t m_flat_frames{ 0 };

    // The left-eye picture to show in the desktop window instead of this present's right-eye one.
    ID3D11Texture2D* m_window_picture{ nullptr };
    // The right eye's picture asked for in the window (m_window_right_eye): kept alive until shown.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_window_keep{};
    std::array<FrameCamera, 8> m_frame_cameras{};
    std::mutex m_frame_camera_mtx{};
    std::mutex m_hud_wall_mtx{};
    HudWall m_hud_wall{};

    // Flat (anchored screen) mode. The engine thread records, per engine frame, whether that
    // frame is a flat one; the present thread looks it up by the frame stamp.
    std::array<std::atomic<bool>, 16> m_frame_flat{};
    // Likewise: whether that frame has a head pose of its own (both eyes drawn every game frame) or
    // shares its eye pair's (one pose per two frames).
    std::array<std::atomic<bool>, 16> m_frame_own_pose{};
    // ...and whether it was drawn for the left eye whatever its number (see m_fixed_main_eye).
    std::array<std::atomic<bool>, 16> m_frame_fixed{};
    bool m_was_flat{ false };
    std::atomic<bool> m_wants_screen_anchor{ true };
    XrPosef m_screen_pose{ { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -2.0f } };
    bool m_screen_pose_valid{ false };

    // The options menu as a panel (menu_panel_target). Present-thread state.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_menu_tex{};
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_menu_rtv{};
    bool m_menu_fresh{ false };        // the menu was drawn into m_menu_tex at this present
    bool m_menu_this_present{ false }; // ...as on_present found it
    bool m_menu_was_open{ false };
    std::atomic<bool> m_wants_menu_anchor{ true };
    XrPosef m_menu_pose{ { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -2.0f } };
    bool m_menu_pose_valid{ false };
    float m_menu_raise{ 0.0f };        // how much higher it stands for the rows left out at the top, in its heights
    float m_menu_distance{ 2.0f };     // how far away it was put
    // On with the both-eyes mode; in vr_config.txt only, for comparing (off: into the game's picture, as before 2 Dec).
    const ModToggle::Ptr m_menu_panel{ ModToggle::create("VR_MenuPanel", true) };
    // The options menu (see draw_menu_top and the parts after it).
    bool m_menu_by_game{ false };
    const ModToggle::Ptr m_developer_tools{ ModToggle::create("VR_DeveloperTools", false) };
    struct MenuRates {
        float fps{ 0.0f }, pairs{ 0.0f }, work_ms{ 0.0f };
    } m_menu_rates{};
    void update_menu_rates();

    const ModSlider::Ptr m_horizontal_fov_scale{ ModSlider::create("VR_HorizontalFOVScale", 0.5f, 1.0f, 1.0f) };
    const ModSlider::Ptr m_vertical_fov_scale{ ModSlider::create("VR_VerticalFOVScale", 0.5f, 1.0f, 1.0f) };
    const ModSlider::Ptr m_world_scale{ ModSlider::create("VR_WorldScale", 0.1f, 5.0f, 1.0f) };
    const ModToggle::Ptr m_positional_tracking{ ModToggle::create("VR_PositionalTracking", true) };
    const ModKey::Ptr m_recenter_key{ ModKey::create("VR_RecenterViewKey", 109) }; // (the number pad's minus)
    // With the second eye drawn by the mod (SceneTwin): the game draws the LEFT eye every frame and
    // the mod's picture is always the right eye's, instead of the two changing places every frame.
    const ModToggle::Ptr m_fixed_main_eye{ ModToggle::create("VR_FixedMainEye", true) };
    // With the world drawn once for each eye: the desktop window shows the right eye's picture
    // (the added one when the main eye is fixed), to compare it with what the headset shows.
    const ModToggle::Ptr m_window_right_eye{ ModToggle::create("VR_WindowRightEye", false) };
    // Both eyes drawn every game frame (scenetwin::set_two_eyes): kept between runs, on by default.
    // It is switched on by itself shortly after the headset comes into use (see update_hmd_state).
    const ModToggle::Ptr m_two_eyes{ ModToggle::create("VR_TwoEyes", true) };
    bool m_two_eyes_applied{ false };
    uint32_t m_two_eyes_wait{ 0 };
    // The scene drawn only as wide as the headset can show (picture_width_scale).
    const ModToggle::Ptr m_native_width{ ModToggle::create("VR_NativeWidth", true) };
    // The game's picture as large as the headset asks for: the mod sizes the game's window itself,
    // past the edge of the desktop if need be (hooks/WindowLab.hpp, which reads this at start-up).
    const ModToggle::Ptr m_native_picture{ ModToggle::create("VR_NativePicture", true) };
    void update_native_picture();
    int m_native_w{ 0 }, m_native_h{ 0 };
    // Object markers in the added eye: far away (same place in both eyes) or as the game places them.
    const ModToggle::Ptr m_markers_far{ ModToggle::create("VR_MarkersFar", true) };
    // Used while the one above is on: at the distance of whatever they cover (scenetwin::set_ui_markers_painted).
    const ModToggle::Ptr m_markers_painted{ ModToggle::create("VR_MarkersPainted", true) };
    // The game's in-engine scenes and dialogs fill the view: its black bars above and below them are
    // left out (scenetwin::set_scene_bars_off). In vr_config.txt only, for comparing.
    const ModToggle::Ptr m_scenes_fill_view{ ModToggle::create("VR_ScenesFillView", true) };
    // Finding the freeze of the graphics card (scenetwin::set_find_freeze): slow, for that test only.
    const ModToggle::Ptr m_find_freeze{ ModToggle::create("VR_FindFreeze", false) };
    // Speed-ups with both eyes drawn: the player's one box ("Picture and speed"), and the list
    // ("Advanced"), to find the one that is to blame when something looks wrong. None needs another.
    // (Until 31 Dec 2026 a level, 0 to 5, in "VR_SpeedUps"; the test rig still takes that name.)
    const ModToggle::Ptr m_speedups{ ModToggle::create("VR_UseSpeedUps", true) };
    const ModToggle::Ptr m_clouds_once{ ModToggle::create("VR_CloudsOnce", true) };
    const ModToggle::Ptr m_fog_once{ ModToggle::create("VR_FogOnce", true) };
    const ModToggle::Ptr m_shown_only{ ModToggle::create("VR_LeaveOutSides", true) };
    // (No box: a part of the one above, for comparing. The game's eye's inner side: scenetwin::set_crop_columns.)
    const ModToggle::Ptr m_trim_columns{ ModToggle::create("VR_TrimColumns", true) };
    // The rows above what either eye is shown are not part of the picture at all (OpenXR::trim_rows).
    const ModToggle::Ptr m_trim_rows{ ModToggle::create("VR_TrimRows", true) };
    const ModToggle::Ptr m_less_setup{ ModToggle::create("VR_LessSettingUp", true) };
    // The corners of each eye's picture that the headset's lenses hide (scenetwin::set_corners). On since it was played with (31 Dec).
    const ModToggle::Ptr m_leave_corners{ ModToggle::create("VR_LeaveOutCorners", true) };
    std::vector<float> m_corner_shape[2]{}; // for the picture drawn now, -1 to 1
    std::array<float, 9> m_corner_key{};
    uint32_t m_corner_version{ 0 };
    // `rf`: the picture's tangents, left, right, top, bottom; `shown`: what an eye is shown of it, each eye's left, right, top, bottom.
    void tell_corners(bool ok, const std::array<float, 4>& rf, const float (&shown)[2][4]);
    int m_rig_level{ -1 }; // the rig's "set VR_SpeedUps N": the old levels, in place of the boxes (-1: the boxes)
    unsigned speedups_in_use() const;
    // The other eye's own copy of the shadow projections of lights that cast shadows (the torch),
    // put right by the eye distance (scenetwin::table_unmap). On with the both-eyes mode; in
    // vr_config.txt only, for comparing.
    const ModToggle::Ptr m_table_per_eye{ ModToggle::create("VR_ShadowTablePerEye", true) };
    const ModToggle::Ptr m_lights_per_eye{ ModToggle::create("VR_LightListPerEye", true) };
    const ModToggle::Ptr m_spray_once{ ModToggle::create("VR_SpraySimulatedOnce", true) };
    const ModToggle::Ptr m_cubes_per_eye{ ModToggle::create("VR_CubeMapsPerEye", true) };
    // The shared clouds are worked out wherever either eye sees far enough (scenetwin's "sky test").
    const ModToggle::Ptr m_cloud_sky_both{ ModToggle::create("VR_CloudSkyBothEyes", true) };
    const ModToggle::Ptr m_cloud_whole_view{ ModToggle::create("VR_CloudWholeView", true) }; // (vr_config.txt only, for comparing)
    const ModToggle::Ptr m_culling_per_eye{ ModToggle::create("VR_CullingPerEye", true) };
    // The game's filling of gaps in its depth pyramid, up and down, switched off where it reaches
    // two rows (SceneTwin.cpp, "the depth pyramid's gap filling"). No box: a fix inside the
    // both-eyes mode; here to compare with.
    const ModToggle::Ptr m_gaps_sideways_only{ ModToggle::create("VR_CullingGapsSidewaysOnly", true) };
    // The mouse pointer is kept inside the game's picture while the game is in front (Framework.cpp).
    const ModToggle::Ptr m_keep_pointer{ ModToggle::create("VR_KeepPointerInGame", true) };
    const ModSlider::Ptr m_eye_separation{ ModSlider::create("VR_EyeSeparationScale", 0.0f, 2.0f, 1.0f) };
    const ModToggle::Ptr m_fxaa{ ModToggle::create("VR_EdgeSmoothing", false) };
    const ModSlider::Ptr m_screen_distance{ ModSlider::create("VR_MenuScreenDistance", 0.5f, 6.0f, 2.0f) };
    const ModSlider::Ptr m_screen_width{ ModSlider::create("VR_MenuScreenWidth", 0.5f, 8.0f, 2.6f) };

    ValueList m_options{ *m_horizontal_fov_scale, *m_vertical_fov_scale, *m_world_scale, *m_positional_tracking, *m_recenter_key,
                         *m_eye_separation, *m_screen_distance, *m_screen_width, *m_fxaa, *m_fixed_main_eye,
                         *m_window_right_eye, *m_native_width, *m_native_picture, *m_markers_far, *m_markers_painted, *m_scenes_fill_view, *m_two_eyes, *m_find_freeze,
                         *m_speedups, *m_clouds_once, *m_fog_once, *m_shown_only, *m_trim_columns, *m_trim_rows, *m_less_setup, *m_leave_corners, *m_table_per_eye, *m_lights_per_eye, *m_spray_once, *m_cubes_per_eye, *m_cloud_sky_both, *m_cloud_whole_view, *m_culling_per_eye, *m_gaps_sideways_only, *m_keep_pointer, *m_menu_panel, *m_developer_tools };
};
