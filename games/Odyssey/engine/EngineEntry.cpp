#include "EngineEntry.h"
#include <cmath>
#include <cstdio>
#include "AimMiddle.h"
#include "EngineCameraModule.h"
#include "EngineRendererModule.h"
#include "GameCamera.h"
#include "HudCalibration.h"
#include "MarkerTargets.h"
#include <hooks/ShaderDump.hpp>
#include <hooks/SceneTwin.hpp>
#include "ReticleDetector.h"
#include "memory/offsets.h"
#include <ModConfig.h>
#include <ModSettings.h>
#include <mods/VR.hpp>

std::optional<std::string> EngineEntry::on_initialize()
{
    EngineRendererModule::Get()->InstallHooks();
    EngineCameraModule::Get()->InstallHooks();
    MarkerTargets::InstallHooks();
    AimMiddle::InstallHooks();
    VR::get()->set_menu_by_game(); // the options menu is laid out here (on_draw_ui)
    return Mod::on_initialize();
}


void EngineEntry::on_present()
{
    // Keep the game's own camera settings in step with the distance slider.
    GameCamera::tick(ModSettings::g_mod_settings.cameraCloserInGame, ModSettings::g_mod_settings.cameraCloser);

    {
        scenetwin::Doing doing{ "the HUD recorder's work at present" };
        HudCalibration::on_present(VR::get()->m_presenter_frame_count);
    }
    if (ModSettings::g_mod_settings.aimDot && ModSettings::g_mod_settings.aimDotOnlyWithReticle) {
        scenetwin::Doing doing{ "reading the aiming mark's pixels back from the graphics card" };
        ReticleDetector::on_present(VR::get()->m_presenter_frame_count);
    }
}

// Every frame, inside the overlay frame: an optional aiming dot.
// Shots go where the head points, which is the exact centre of each eye's picture. The game's own
// reticle is part of the HUD, so it moves with the HUD's position, anchoring and depth settings
// and can sit away from that point or look doubled. This dot is drawn at the centre of every
// frame, so both eyes see it in the same direction (it appears far away, on the target).
void EngineEntry::on_frame()
{
    static auto vr = VR::get();

    // The log's record of the dot: when it begins to be drawn and when it stops (26 Dec: the
    // detector's "the aiming dot is shown" was all there was, and it went on saying so while the
    // dot was being drawn where nobody could see it).
    static bool s_drawn = false;
    static int  s_lines = 0;
    auto        note   = [](bool drawn, float x, float y) {
        if (drawn == s_drawn) {
            return;
        }
        s_drawn = drawn;
        if (++s_lines <= 60) {
            if (drawn) {
                spdlog::info("[ACOdyssey] the aiming dot is drawn at {:.0f}, {:.0f} of the game's picture (its middle; the game's own eye only)", x, y);
            } else {
                spdlog::info("[ACOdyssey] the aiming dot is no longer drawn");
            }
        }
    };

    if (!ModSettings::g_mod_settings.aimDot || !vr->is_hmd_active() || ModSettings::showFlatScreenDisplay() || EngineCameraModule::IsShowingUi() ||
        g_framework->is_drawing_ui()) {
        note(false, 0.0f, 0.0f);
        return;
    }

    // While the game shows its mouse pointer the overlay goes onto the HUD's panel with it
    // (Framework::render_imgui): no dot then.
    if (ImGui::GetIO().MouseDrawCursor || (ModSettings::g_mod_settings.aimDotOnlyWithReticle && !ReticleDetector::visible())) {
        note(false, 0.0f, 0.0f);
        return;
    }

    // Straight ahead: the picture's middle, unless it reaches less far up than down (tangents: left, right, top, bottom).
    const auto fr = vr->get_runtime()->frustums[0];
    if (!(fr[1] - fr[0] > 0.1f) || !(fr[2] - fr[3] > 0.1f)) {
        note(false, 0.0f, 0.0f);
        return;
    }

    const ImVec2 centre{ (float)g_framework->get_rendertarget_width_d3d11() * -fr[0] / (fr[1] - fr[0]), (float)g_framework->get_rendertarget_height_d3d11() * fr[2] / (fr[2] - fr[3]) };
    note(true, centre.x, centre.y);
    auto*        draw = ImGui::GetForegroundDrawList();
    draw->AddCircleFilled(centre, 5.0f, IM_COL32(0, 0, 0, 160));
    draw->AddCircleFilled(centre, 3.0f, IM_COL32(255, 255, 255, 230));
}

void EngineEntry::on_pre_imgui_frame()
{
    static bool menu_button_was_pressed = false;
    static std::chrono::steady_clock::time_point menu_button_press_start{};
    const bool start_button_pressed = ImGui::IsKeyDown(ImGuiKey_GamepadStart);
    const bool menu_button_pressed = ImGui::IsKeyDown(ImGuiKey_GamepadBack);

    static bool ui_toggle_active = false;
    const bool both_clicks_down = start_button_pressed && menu_button_pressed;

    if (both_clicks_down && !ui_toggle_active) {
        ui_toggle_active = true;
        ModSettings::g_internalSettings.forceFlatScreen = !ModSettings::g_internalSettings.forceFlatScreen;
        spdlog::info("[Engine] Start and Back pressed together on the gamepad: the game is now shown {}",
                     ModSettings::g_internalSettings.forceFlatScreen ? "on a flat screen in front of the player" : "in VR again");
        return;
    }
    if (!menu_button_pressed || !start_button_pressed) {
        ui_toggle_active = false;
    }


    constexpr auto long_press_duration = std::chrono::seconds(1);

    if (start_button_pressed) {
        if (!menu_button_was_pressed) {
            menu_button_press_start = std::chrono::steady_clock::now();
            menu_button_was_pressed = true;
        } else {
            auto elapsed = std::chrono::steady_clock::now() - menu_button_press_start;
            if (elapsed >= long_press_duration) {
                g_framework->set_draw_ui(!g_framework->is_drawing_ui());
                menu_button_press_start = std::chrono::steady_clock::now();
            }
        }
    } else {
        menu_button_was_pressed = false;
    }
}


// The whole options menu (F11), for someone playing: a headline, "Recenter view", six groups in
// plain words, and "Debugging" last, which also holds everything for working on the mod (behind a
// tick). The VR mod draws its own settings inside these groups (VR::draw_...).
void EngineEntry::on_draw_ui()
{
    static auto vr = VR::get();
    if (!vr->draw_menu_top()) {
        return;
    }
    if (static const std::string missing = memory::missing(); !missing.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.78f, 0.30f, 1.0f));
        ImGui::TextWrapped("This is another version of the game than the mod was made for (Steam, 1.5.6): some places in the game were not found, so parts of "
                           "the mod do not work. vrframework.log names them.");
        ImGui::PopStyleColor();
    }
    if (HudCalibration::burst_armed()) {
        ImGui::TextUnformatted("Recording armed: close this menu, then keep doing the thing for about 5 seconds.");
    }
    const auto note = [](const char* text) { VR::menu_note(text); };

    if (ImGui::CollapsingHeader("Comfort and view")) {
        vr->draw_comfort_settings();
    }

    if (ImGui::CollapsingHeader("HUD")) {
        // One choice in place of two boxes (anchored; level): the same two settings underneath.
        int       place = m_anchored_hud->value() ? 0 : (m_level_hud->value() ? 1 : 2);
        const int was   = place;
        ImGui::TextUnformatted("The HUD");
        ImGui::Indent();
        ImGui::RadioButton("stays in front of the game camera when I turn my head", &place, 0);
        ImGui::RadioButton("follows my head, level when I look up or down", &place, 1);
        ImGui::RadioButton("follows my head completely", &place, 2);
        ImGui::Unindent();
        if (place != was) {
            m_anchored_hud->value() = place == 0;
            if (place != 0) {
                m_level_hud->value() = place == 1;
            }
            update(true);
        }
        if (m_hud_distance->draw("Distance (m)")) {
            update(true);
        }
        if (m_hud_scaleY->draw("Size")) {
            update(true);
        }
        if (m_hud_scaleX->draw("Width")) {
            update(true);
        }
        note("How far apart the left and right parts sit.");
        if (m_hud_offset_y->draw("Height (degrees)")) {
            update(true);
        }
        note("Negative is lower.");
        if (place == 0) {
            if (m_hud_turn_leeway->draw("Leeway at the edge (degrees)")) {
                update(true);
            }
            note("How far past the edge of view the HUD may go before it follows my head.");
        }
        vr->draw_hud_settings(); // the object markers' distance
    }

    if (ImGui::CollapsingHeader("Game menus and loading screens")) {
        if (m_anchored_menus->draw("Show menus and loading screens on a screen in the room")) {
            update(true);
        }
        note("The game's menus, the title, loading screens and the videos the game plays stand still in front of you instead of filling your view.");
        if (m_scenes_on_screen->draw("Show dialogs and cut-scenes on that screen too")) {
            update(true);
        }
        note("Framed the way the game's makers meant them. Unticked: they are all around you, in VR.");
        vr->draw_screen_settings();
    }

    if (ImGui::CollapsingHeader("Camera and aiming")) {
        if (m_aim_dot->draw("Aiming dot at the centre of view, where shots go")) {
            update(true);
        }
        if (m_aim_dot->value()) {
            ImGui::Indent();
            if (m_aim_dot_auto->draw("only while the game's own reticle is showing")) {
                update(true);
            }
            ImGui::Unindent();
        }
        if (m_camera_closer->draw("View closer to the character (m)")) {
            update(true);
        }
        if (m_camera_closer_in_game->value() && m_camera_closer->value() > 0.0f && (GameCamera::scanning() || !GameCamera::active())) {
            // Only while it is not in force yet.
            if (GameCamera::scanning()) {
                note("Looking for the game's camera settings...");
            } else {
                note("The game's camera settings were not found yet: the picture is moved instead.");
                ImGui::Indent();
                if (ImGui::SmallButton("Look again")) {
                    GameCamera::rescan();
                }
                ImGui::Unindent();
            }
        }
        if (m_decoupled_pitch->draw("Keep the view level when the game's camera tilts")) {
            update(true);
        }
        note("Looking up and down is then done with the head only.");
    }

    if (ImGui::CollapsingHeader("Picture and speed")) {
        vr->draw_picture_settings();
        // These two change the game's shaders as it loads them, so they apply from the next start.
        if (m_no_camera_fade->draw("Don't fade things that are close to the camera")) {
            update(true);
        }
        note("Takes effect the next time the game is started.");
        if (m_no_dissolve_fade->draw("No dissolve fades: things appear at once")) {
            update(true);
        }
        note("...instead of fading in. Takes effect the next time the game is started.");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("Too slow, or not sharp enough? Change \"Resolution Modifier\" in the game's own Graphics settings: it sets how finely the "
                           "world is drawn inside this picture.");
        ImGui::PopStyleColor();
    }

    if (ImGui::CollapsingHeader("Advanced")) {
        ImGui::TextDisabled("Normally there is no need to touch these.");
        vr->draw_advanced_settings();
        if (m_camera_follows_head->draw("Tell the game where my head is looking")) {
            update(true);
        }
        note("Fixes water missing to the sides and behind.");
        if (m_camera_closer_in_game->draw("Closer view by moving the game's own camera")) {
            update(true);
        }
        if (!m_camera_closer_in_game->value()) {
            note("Keeps object markers attached. Unticked: the picture is moved instead.");
        } else if (GameCamera::scanning()) {
            note("Keeps object markers attached. Looking for the game's camera settings...");
        } else {
            char text[200]{};
            snprintf(text, sizeof(text), "Keeps object markers attached. Game camera settings: %u found, %u changed%s", GameCamera::found(), GameCamera::changed(),
                     GameCamera::active() ? "." : (m_camera_closer->value() > 0.0f ? " (not active yet: moving the picture instead)." : "."));
            note(text);
            ImGui::Indent();
            if (ImGui::SmallButton("Look again##advanced")) {
                GameCamera::rescan();
            }
            ImGui::Unindent();
        }
        if (m_camera_closer->value() > 0.0f && !GameCamera::active()) {
            if (m_camera_closer_early->draw("Closer view otherwise: keep object markers attached")) {
                update(true);
            }
            note("Needs \"Tell the game where my head is looking\".");
        }
        if (m_hud_settle_frames->draw("HUD delay after a menu (frames)")) {
            update(true);
        }
    }

    if (ImGui::CollapsingHeader("Debugging")) {
        vr->draw_debugging();
        if (vr->developer_tools()) {
            vr->draw_developer_tools();
            {
                const auto st = shaderdump::stats();
                ImGui::TextWrapped("Fades, this run: close-up fade %s, dissolve %s; %u of %u shaders changed%s", st.camera_fade_off ? "removed" : "kept",
                                   st.dissolve_off ? "removed" : "kept", st.shaders_changed, st.shaders_seen, st.failures > 0 ? " (some were refused, see log)" : "");
            }
            if (ImGui::TreeNode("The older way, one eye drawn each game frame: matching the two eyes")) {
                if (m_eye_pair_latch->draw("Eye Pairing (match both eyes when turning the camera)")) {
                    update(true);
                }
                if (m_eye_pair_position->draw("Eye Pairing: also match camera position (stops the character changing size when turning)")) {
                    update(true);
                }
                ImGui::TreePop();
            }
            if (!HudCalibration::burst_armed()) {
                if (ImGui::Button("Record one second of frames (starts 2 s after this menu closes)")) {
                    HudCalibration::arm_burst();
                }
            }
        }
    }

    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Changes are kept when this menu is closed. To go back to the settings the mod came with, close the game and delete "
                       "vr_config.txt in the game's folder.");
    ImGui::PopStyleColor();
}

void EngineEntry::on_config_load(const utility::Config& cfg, bool set_defaults)
{
    for (IModValue& option : m_options) {
        option.config_load(cfg, set_defaults);
    }
    update(true);
}

void EngineEntry::on_config_save(utility::Config& cfg)
{
    for (IModValue& option : m_options) {
        option.config_save(cfg);
    }
}

void EngineEntry::update(bool force)
{
    ModSettings::g_mod_settings.hudScaleX = m_hud_scaleX->value();
    ModSettings::g_mod_settings.hudScaleY = m_hud_scaleY->value();
    ModSettings::g_mod_settings.decoupledPitch = m_decoupled_pitch->value();
    ModSettings::g_mod_settings.eyePairCameraLatch = m_eye_pair_latch->value();
    ModSettings::g_mod_settings.eyePairPositionLatch = m_eye_pair_position->value();
    ModSettings::g_mod_settings.cameraSyncMode = m_camera_follows_head->value() ? 5 : 0;
    ModSettings::g_mod_settings.cameraCloser = m_camera_closer->value();
    ModSettings::g_mod_settings.cameraCloserEarly = m_camera_closer_early->value();
    ModSettings::g_mod_settings.cameraCloserInGame = m_camera_closer_in_game->value();
    ModSettings::g_mod_settings.aimDot = m_aim_dot->value();
    ModSettings::g_mod_settings.aimDotOnlyWithReticle = m_aim_dot_auto->value();
    ModSettings::g_mod_settings.anchoredMenus = m_anchored_menus->value();
    ModSettings::g_mod_settings.scenesOnScreen = m_scenes_on_screen->value();
    ModSettings::g_mod_settings.anchoredHud = m_anchored_hud->value();
    ModSettings::g_mod_settings.hudDistance = m_hud_distance->value();
    ModSettings::g_mod_settings.hudTurnLeeway = m_hud_turn_leeway->value();
    ModSettings::g_mod_settings.hudOffsetY = m_hud_offset_y->value();
    ModSettings::g_mod_settings.levelHud = m_level_hud->value();
    ModSettings::g_mod_settings.hudSettleFrames = m_hud_settle_frames->value();
}
