#pragma once
#include <Mod.hpp>

class EngineEntry : public Mod
{
public:
    static std::shared_ptr<EngineEntry>& Get()
    {
        static auto instance{ std::make_shared<EngineEntry>() };
        return instance;
    }

    void update(bool force = false);

    [[nodiscard]] std::string_view get_name() const override { return "ACOdyssey"; }

    std::optional<std::string> on_initialize() override;
    void                       on_draw_ui() override;
    void                       on_pre_imgui_frame() override;
    void                       on_frame() override;
    void                       on_present() override;
    void                       on_config_load(const utility::Config& cfg, bool set_defaults) override;
    void                       on_config_save(utility::Config& cfg) override;

private:
    inline static const std::vector<std::string> s_dominant_eye {
        "Right",
        "Left",
    };


    // The defaults are the settings the author plays with (3 Dec 2026: "the defaults should be whatever i have now").
    const ModSlider::Ptr m_hud_scaleX{ ModSlider::create(generate_name("HudScaleX"), 0.1, 1.0, 0.798) };
    const ModSlider::Ptr m_hud_scaleY{ ModSlider::create(generate_name("HudScaleY"), 0.1, 1.0, 0.558) };
    const ModToggle::Ptr m_decoupled_pitch{ ModToggle::create(generate_name("DecoupledPitch"), false) };
    const ModToggle::Ptr m_eye_pair_latch{ ModToggle::create(generate_name("EyePairCameraLatch"), true) };
    const ModToggle::Ptr m_eye_pair_position{ ModToggle::create(generate_name("EyePairPositionLatch"), true) };
    const ModToggle::Ptr m_aim_dot{ ModToggle::create(generate_name("AimDot"), true) };
    const ModToggle::Ptr m_aim_dot_auto{ ModToggle::create(generate_name("AimDotOnlyWithReticle"), true) };
    const ModSlider::Ptr m_camera_closer{ ModSlider::create(generate_name("CameraCloser"), 0.0, 4.0, 1.004) };
    const ModToggle::Ptr m_camera_closer_early{ ModToggle::create(generate_name("CameraCloserEarly"), true) };
    const ModToggle::Ptr m_camera_closer_in_game{ ModToggle::create(generate_name("CameraCloserInGame"), true) };
    // Read from the saved settings file when the game starts (see hooks/ShaderDump.hpp).
    const ModToggle::Ptr m_no_camera_fade{ ModToggle::create(generate_name("NoCameraFade"), true) };
    const ModToggle::Ptr m_no_dissolve_fade{ ModToggle::create(generate_name("NoDissolveFade"), true) };
    const ModToggle::Ptr m_camera_follows_head{ ModToggle::create(generate_name("CameraFollowsHead"), true) };
    const ModToggle::Ptr m_anchored_menus{ ModToggle::create(generate_name("AnchoredMenus"), true) };
    const ModToggle::Ptr m_scenes_on_screen{ ModToggle::create(generate_name("ScenesOnScreen"), false) };
    const ModToggle::Ptr m_anchored_hud{ ModToggle::create(generate_name("AnchoredHud"), true) };
    const ModSlider::Ptr m_hud_distance{ ModSlider::create(generate_name("HudDistance"), 0.5, 20.0, 1.472) };
    const ModSlider::Ptr m_hud_turn_leeway{ ModSlider::create(generate_name("HudTurnLeeway"), 0.0, 90.0, 10.0) };
    const ModSlider::Ptr m_hud_offset_y{ ModSlider::create(generate_name("HudOffsetY"), -40.0, 40.0, 4.245) };
    const ModToggle::Ptr m_level_hud{ ModToggle::create(generate_name("LevelHud"), false) };
    const ModSlider::Ptr m_hud_settle_frames{ ModSlider::create(generate_name("HudSettleFrames"), 0.0, 120.0, 20.0) };
//    const ModToggle::Ptr m_dlss_fix{ModToggle::create("NvidiaDLSSFix", true)};
//    const ModSlider::Ptr m_display_distance{ ModSlider::create(generate_name("DisplayDistance"), 0.0, 3.0, 2.0) };
//    const ModToggle::Ptr m_force_flat_screen{ ModToggle::create(generate_name("Force Flat Screen"), false) };
    ValueList m_options{*m_hud_scaleX, *m_hud_scaleY, *m_decoupled_pitch, *m_eye_pair_latch, *m_eye_pair_position, *m_camera_follows_head, *m_camera_closer, *m_camera_closer_early, *m_camera_closer_in_game, *m_no_camera_fade, *m_no_dissolve_fade, *m_aim_dot, *m_aim_dot_auto, *m_anchored_menus, *m_scenes_on_screen, *m_anchored_hud, *m_hud_distance, *m_hud_turn_leeway, *m_hud_offset_y, *m_level_hud, *m_hud_settle_frames};
};
