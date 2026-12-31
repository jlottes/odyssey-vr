// The VR mod (OpenXR, D3D11, AFR). See mods/VR.hpp for the call pattern this implements.
// Derived from praydog/REFramework (MIT) and the elliotttate/vrframework scaffold (MIT).

#include "mods/VR.hpp"
#include "hooks/DepthTracker.hpp"
#include "hooks/FrameLog.hpp"
#include "hooks/SceneGrab.hpp"
#include "hooks/SceneTwin.hpp"
#include "hooks/WindowLab.hpp"
#include "vr/PostFx.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>
#include <spdlog/spdlog.h>

#include "Framework.hpp"
#include "ModSettings.h"

std::shared_ptr<VR>& VR::get() {
    static auto instance = std::make_shared<VR>();
    return instance;
}

std::optional<std::string> VR::on_initialize() {
    return std::nullopt;
}

std::optional<std::string> VR::on_initialize_d3d_thread() {
    auto& hook = g_framework->get_d3d11_hook();
    if (!hook || hook->get_device() == nullptr) {
        spdlog::error("[VR] No D3D11 device; VR disabled");
        return std::nullopt;
    }

    auto openxr = std::make_shared<runtimes::OpenXR>();
    if (auto err = openxr->initialize(hook->get_device()); err) {
        // Not fatal for the game: keep running flat and show the reason in the menu.
        spdlog::error("[VR] OpenXR unavailable: {}", *err);
        m_null_runtime->error = err;
        return std::nullopt;
    }

    m_openxr = openxr;
    m_wants_swapchains = true;
    spdlog::info("[VR] Ready; waiting for the OpenXR session to start");
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// state queries
// ---------------------------------------------------------------------------
bool VR::rig_set(std::string_view key, int value) {
    if (key == "VR_SpeedUps") { // the levels there were until 31 Dec 2026: the scripts in tools/unattended use them
        m_rig_level = std::clamp(value, -1, 5);
        return true;
    }
    for (IModValue& option : m_options) {
        if (auto* toggle = dynamic_cast<ModToggle*>(&option); toggle != nullptr && toggle->get_config_name() == key) {
            toggle->value() = value != 0;
            return true;
        }
        if (auto* number = dynamic_cast<ModInt32*>(&option); number != nullptr && number->get_config_name() == key) {
            number->value() = value;
            return true;
        }
        if (auto* slider = dynamic_cast<ModFloat*>(&option); slider != nullptr && slider->get_config_name() == key) {
            slider->value() = (float)value; // (whole numbers only: world scale 1 or 5, the eyes' distance 0 or 1)
            return true;
        }
    }
    return false;
}

unsigned VR::speedups_in_use() const {
    using namespace scenetwin;
    if (m_rig_level >= 0) {
        return k_all_speedups >> (5 - m_rig_level);
    }
    if (!m_speedups->value()) {
        return 0;
    }
    return (m_clouds_once->value() ? k_clouds_once : 0u) | (m_fog_once->value() ? k_fog_once : 0u) | (m_shown_only->value() ? k_shown_only : 0u) |
           (m_less_setup->value() ? k_fewer_copies | k_keep_settings : 0u) | (m_leave_corners->value() ? k_corners : 0u);
}

// Which parts of the picture drawn now the lenses hide, for scenetwin (called every frame; worked out again only when something is different).
void VR::tell_corners(bool ok, const std::array<float, 4>& rf, const float (&shown)[2][4]) {
    const uint32_t read = m_sim_enabled ? 1u : (m_openxr != nullptr ? m_openxr->hidden_area_version.load() : 0u);
    if (!ok || read == 0 || !m_leave_corners->value()) {
        scenetwin::set_corners(0, nullptr, nullptr);
        m_corner_key = {};
        return;
    }
    const std::array<float, 9> key{ (float)read, rf[0], rf[1], rf[2], rf[3], shown[0][0], shown[0][1], shown[0][2], shown[0][3] };
    bool same = true;
    for (size_t i = 0; i < key.size(); ++i) {
        same = same && std::abs(key[i] - m_corner_key[i]) < 0.0005f;
    }
    if (!same) {
        std::vector<float> points[2]{};
        if (m_sim_enabled) {
            // The simulated headset has no lenses: about what the Quest 3's hide (11%).
            for (int eye = 0; eye < 2; ++eye) {
                const float *s = shown[eye], mx = 0.5f * (s[0] + s[1]), my = 0.5f * (s[2] + s[3]), hx = 0.5f * (s[1] - s[0]), hy = 0.5f * (s[2] - s[3]);
                const auto at = [&](int corner, int i) {
                    const float a = (float)i / 13.0f * 1.5707963f, x = std::pow(std::cos(a), 2.0f / 3.15f), y = std::pow(std::max(0.0f, std::sin(a)), 2.0f / 3.15f);
                    points[eye].push_back(mx + ((corner & 1) != 0 ? x : -x) * hx);
                    points[eye].push_back(my + ((corner & 2) != 0 ? y : -y) * hy);
                };
                for (int corner = 0; corner < 4; ++corner) {
                    for (int i = 0; i < 13; ++i) {
                        points[eye].push_back(mx + ((corner & 1) != 0 ? hx : -hx));
                        points[eye].push_back(my + ((corner & 2) != 0 ? hy : -hy));
                        at(corner, i);
                        at(corner, i + 1);
                    }
                }
            }
        } else {
            std::scoped_lock _{ m_openxr->hidden_area_mtx };
            points[0] = m_openxr->hidden_area[0];
            points[1] = m_openxr->hidden_area[1];
        }
        // A little less than what is hidden (moved out from the middle of what the eye is shown): the
        // software that sends the picture turns it after the head's last movement, and the smoothing looks at neighbours.
        constexpr float k_room = 1.005f;
        for (int eye = 0; eye < 2; ++eye) {
            const float *s = shown[eye], mx = 0.5f * (s[0] + s[1]), my = 0.5f * (s[2] + s[3]);
            for (size_t i = 0; i + 1 < points[eye].size(); i += 2) {
                const float x = mx + (points[eye][i] - mx) * k_room, y = my + (points[eye][i + 1] - my) * k_room;
                points[eye][i] = 2.0f * (x - rf[0]) / (rf[1] - rf[0]) - 1.0f;
                points[eye][i + 1] = 2.0f * (y - rf[3]) / (rf[2] - rf[3]) - 1.0f;
            }
            m_corner_shape[eye].clear();
            // The game's own eye keeps its two inner corners: the other eye looks through them, and the fog and
            // the sun's glare are worked out once for both, from this eye's distances.
            const float middle = 0.5f * (shown[0][0] + shown[0][1]), side = middle < 0.5f * (shown[1][0] + shown[1][1]) ? 1.0f : -1.0f;
            const float line = 2.0f * (middle - rf[0]) / (rf[1] - rf[0]) - 1.0f;
            for (size_t i = 0; i + 5 < points[eye].size(); i += 6) {
                const float* q = &points[eye][i];
                if (eye != 0 || ((q[0] - line) * side < 0.001f && (q[2] - line) * side < 0.001f && (q[4] - line) * side < 0.001f)) {
                    m_corner_shape[eye].insert(m_corner_shape[eye].end(), q, q + 6);
                }
            }
        }
        m_corner_key = key;
        ++m_corner_version;
    }
    scenetwin::set_corners(m_corner_version, &m_corner_shape[0], &m_corner_shape[1]);
}

bool VR::is_hmd_active() const {
    if (m_sim_enabled) {
        return true;
    }
    return m_openxr != nullptr && m_openxr->ready() && m_openxr->got_first_valid_poses && m_openxr->frustum_ready &&
           m_openxr->has_swapchains();
}

bool VR::both_eyes_each_frame() const {
    return scenetwin::stereo_active();
}

const runtimes::OpenXR::PairSlot* VR::render_slot() const {
    if (m_openxr == nullptr) {
        return nullptr;
    }
    const bool own_pose = m_frame_own_pose[m_camera_frame % m_frame_own_pose.size()];
    if (auto slot = m_openxr->get_slot(own_pose ? m_camera_frame : m_camera_frame / 2)) {
        return slot;
    }
    return m_openxr->get_slot(m_openxr->latest_pair);
}

Matrix4x4f VR::get_rotation(uint32_t index) const {
    if (index != 0) {
        return Matrix4x4f{ 1.0f };
    }
    if (m_sim_enabled) {
        // Positive yaw turns the head to the left, positive pitch looks up (OpenXR axes).
        auto m = glm::rotate(Matrix4x4f{ 1.0f }, glm::radians(m_sim_yaw.load()), Vector3f{ 0.0f, 1.0f, 0.0f });
        return glm::rotate(m, glm::radians(m_sim_pitch.load()), Vector3f{ 1.0f, 0.0f, 0.0f });
    }
    const auto slot = render_slot();
    if (slot == nullptr) {
        return Matrix4x4f{ 1.0f };
    }
    return Matrix4x4f{ *(const glm::quat*)&slot->hmd.pose.orientation };
}

Matrix4x4f VR::get_transform(uint32_t index) const {
    auto m = get_rotation(index);
    if (index != 0 || !m_positional_tracking->value()) {
        return m;
    }
    if (m_sim_enabled) {
        m[3] = Vector4f{ Vector3f{ m_sim_right.load(), m_sim_up.load(), m_sim_back.load() } * m_world_scale->value(), 1.0f };
        return m;
    }

    const auto slot = render_slot();
    if (slot == nullptr || (slot->hmd.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) == 0) {
        return m;
    }

    const auto pos = *(const Vector3f*)&slot->hmd.pose.position;
    m[3] = Vector4f{ (pos - m_recenter_position) * m_world_scale->value(), 1.0f };
    return m;
}

Matrix4x4f VR::get_current_eye_transform(bool flip) const {
    if (m_sim_enabled) {
        // Test rig: eyes 64 mm apart, like a headset's (30 Nov: with none the two eyes drew the
        // same view, and nothing about the other eye's picture could be checked).
        auto sim_eye = (m_render_eye == VRRuntime::Eye::LEFT) ? 0 : 1;
        if (flip) {
            sim_eye ^= 1;
        }
        Matrix4x4f sim{ 1.0f };
        sim[3] = Vector4f{ (sim_eye == 0 ? -0.032f : 0.032f) * m_world_scale->value() * m_eye_separation->value(), 0.0f, 0.0f, 1.0f };
        return sim;
    }
    const auto slot = render_slot();
    if (slot == nullptr) {
        return Matrix4x4f{ 1.0f };
    }

    auto eye = (m_render_eye == VRRuntime::Eye::LEFT) ? 0 : 1;
    if (flip) {
        eye ^= 1;
    }

    auto m = slot->eyes[eye];
    m[3] = Vector4f{ Vector3f{ m[3] } * (m_world_scale->value() * m_eye_separation->value()), 1.0f };
    return m;
}

void VR::set_hud_wall(const HudWall& wall) {
    {
        std::scoped_lock _{ m_hud_wall_mtx };
        m_hud_wall = wall;
    }
    scenetwin::set_ui_wall(wall.on);
}

void VR::picture_scale(float width, float height, float& scale_x, float& scale_y) const {
    scale_x = 1.0f;
    scale_y = 1.0f;
    if (m_sim_enabled && m_native_width->value() && width >= 16.0f && height >= 16.0f) {
        // Test rig: there is no headset to ask, so that speed is measured as in play.
        if (m_sim_rift) {
            // The Rift CV1's figure from the author's runs of 29 Nov (a 1904-wide window drawn 1524 wide).
            scale_x = std::clamp(1524.0f / width, 0.5f, 1.0f);
            return;
        }
        // The same sum as for a real headset below, with the Quest 3's figures.
        const auto h = sim_headset();
        const auto fr = sim_frustum();
        scale_x = std::clamp((fr[1] - fr[0]) * (float)h.width / (h.out + h.in) / width, 0.5f, 1.0f);
        scale_y = std::clamp((fr[2] - fr[3]) * (float)h.height / (h.up + h.down) / height, 0.5f, 1.0f);
        return;
    }
    if (!m_native_width->value() || m_openxr == nullptr || width < 16.0f || height < 16.0f) {
        return;
    }
    const auto slot = m_openxr->get_slot(m_openxr->latest_pair);
    if (slot == nullptr) {
        return;
    }
    const auto& f = slot->stage_views[0].fov;
    const float across = std::tan(f.angleRight) - std::tan(f.angleLeft);
    const float down = std::tan(f.angleUp) - std::tan(f.angleDown);
    // The frustum this frame is drawn with (tangents: left, right, top, bottom).
    const auto fr = m_openxr->frustums[0];
    if (!(across > 0.1f) || !(down > 0.1f) || !(fr[1] - fr[0] > 0.1f) || !(fr[2] - fr[3] > 0.1f)) {
        return;
    }
    // The headset's suggested columns and rows are for one eye's own field of view; the picture
    // covers a wider one across (symmetric, for both eyes), and with the rows trimmed the same one
    // up and down.
    scale_x = std::clamp((fr[1] - fr[0]) * (float)m_openxr->get_width() / across / width, 0.5f, 1.0f);
    scale_y = std::clamp((fr[2] - fr[3]) * (float)m_openxr->get_height() / down / height, 0.5f, 1.0f);
}

bool VR::hud_wall_possible() const {
    if (m_sim_enabled) {
        // Test rig: the panel's picture is kept all the same (nothing is handed to a headset), so
        // that what looks at it (the reticle detector) can be tried without one.
        return scenetwin::stereo_active();
    }
    return m_openxr != nullptr && m_openxr->hud_quad_possible() && scenetwin::stereo_active();
}

ID3D11RenderTargetView* VR::hud_pointer_target(ID3D11DeviceContext* context, int32_t part[4], float gain[2], float& down) {
    HudWall wall{};
    {
        std::scoped_lock _{ m_hud_wall_mtx };
        wall = m_hud_wall;
    }
    if (!wall.on || wall.rect[2] < 16 || wall.rect[3] < 16) {
        return nullptr;
    }
    memcpy(part, wall.rect, sizeof(wall.rect));
    gain[0] = wall.pointer_gain[0];
    gain[1] = wall.pointer_gain[1];
    down = wall.pointer_down;
    return scenetwin::ui_pointer_target(context);
}

bool VR::menu_panel_usable() const {
    return m_menu_panel->value() && !m_sim_enabled && m_openxr != nullptr && m_openxr->ready() && m_openxr->menu_quad_possible() && scenetwin::stereo_active();
}

bool VR::menu_in_picture() const {
    return g_framework->is_drawing_ui() && !menu_panel_usable();
}

ID3D11RenderTargetView* VR::menu_panel_target(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer) {
    if (device == nullptr || context == nullptr || backbuffer == nullptr || !menu_panel_usable()) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC bd{};
    backbuffer->GetDesc(&bd);
    const auto& sc = m_openxr->swapchain_storage[0];
    // The panel needs a see-through part: a picture with a full alpha channel, of the size the headset's pictures have.
    const bool with_alpha = bd.Format == DXGI_FORMAT_R8G8B8A8_UNORM || bd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || bd.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                            bd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (!with_alpha || bd.SampleDesc.Count != 1 || (int32_t)bd.Width != sc.width || (int32_t)bd.Height != sc.height) {
        static bool s_said = false;
        if (!std::exchange(s_said, true)) {
            spdlog::info("[VR] the options menu as a panel: not possible with the game's picture as it is ({} x {}, format {}, {} samples; the headset's pictures {} x {}): "
                         "it is drawn into the game's picture",
                         bd.Width, bd.Height, (int)bd.Format, bd.SampleDesc.Count, sc.width, sc.height);
        }
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC have{};
    if (m_menu_tex != nullptr) {
        m_menu_tex->GetDesc(&have);
    }
    if (m_menu_tex == nullptr || m_menu_rtv == nullptr || have.Width != bd.Width || have.Height != bd.Height || have.Format != bd.Format) {
        m_menu_rtv.Reset();
        m_menu_tex.Reset();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = bd.Width;
        d.Height = bd.Height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = bd.Format;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &m_menu_tex)) || FAILED(device->CreateRenderTargetView(m_menu_tex.Get(), nullptr, &m_menu_rtv))) {
            m_menu_rtv.Reset();
            m_menu_tex.Reset();
            spdlog::error("[VR] the options menu as a panel: no picture of {} x {} could be made for it", bd.Width, bd.Height);
            return nullptr;
        }
        spdlog::info("[VR] the options menu goes to the headset as a panel of its own (a picture of {} x {}, format {})", bd.Width, bd.Height, (int)bd.Format);
    }
    const float nothing[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
    context->ClearRenderTargetView(m_menu_rtv.Get(), nothing);
    m_menu_fresh = true;
    return m_menu_rtv.Get();
}

// How much higher than the head the menu's panel stands for the rows left out at the top, of its height.
float VR::menu_raise() {
    if (!rows_left_out() || m_openxr == nullptr) {
        m_menu_raise = 0.0f;
    } else if (const auto slot = m_openxr->get_slot(m_openxr->latest_pair); slot != nullptr) {
        const auto& rf = slot->render_frustum[0];
        const float shown = rf[2] - rf[3];
        m_menu_raise = shown > 0.1f && slot->half_h > 0.0f ? std::clamp(slot->half_h / shown - 0.5f, 0.0f, 0.5f) : 0.0f;
    }
    return m_menu_raise;
}

// (On the raised panel straight ahead is below the middle; in the game's picture, which has fewer rows
// above straight ahead than below it, it is above the middle.)
float VR::menu_middle() {
    return menu_panel_usable() ? 0.5f + menu_raise() : 0.5f - menu_raise();
}

void VR::hand_menu_panel(const XrPosef& head, bool on_screen) {
    if (!m_menu_this_present || m_menu_tex == nullptr) {
        m_openxr->set_menu_quad(nullptr);
        return;
    }
    static int s_logged = 0;
    if (on_screen) {
        // The game's menus are on the flat screen: the panel stands exactly there.
        m_menu_pose = m_screen_pose;
        m_menu_distance = m_screen_distance->value();
        m_menu_pose_valid = true;
        m_wants_menu_anchor = false;
    } else if (m_wants_menu_anchor.exchange(false) || !m_menu_pose_valid) {
        // Put in front of wherever the user is looking, level with the head, as the flat screen is.
        const auto q = *(const glm::quat*)&head.orientation;
        const auto pos = *(const Vector3f*)&head.position;
        const auto fwd = q * Vector3f{ 0.0f, 0.0f, -1.0f };
        const auto yaw = std::atan2(-fwd.x, -fwd.z);
        m_menu_distance = m_screen_distance->value();
        m_menu_pose.orientation = { 0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f) };
        m_menu_pose.position = { pos.x - std::sin(yaw) * m_menu_distance, pos.y, pos.z - std::cos(yaw) * m_menu_distance };
        m_menu_pose_valid = true;
        if (s_logged < 12) {
            ++s_logged;
            spdlog::info("[VR] the options menu's panel: put {:.2f} m in front of the head, facing {:.0f} degrees round from the room's forward", m_menu_distance,
                         yaw * 57.29578f);
        }
    }
    D3D11_TEXTURE2D_DESC d{};
    m_menu_tex->GetDesc(&d);
    // One pixel of the menu is 1/28 of a degree at the panel's middle, whatever the size of the game's
    // picture: its text, 30 pixels, about one degree high (the Quest 3 shows 25 pixels a degree). The
    // same as in the Assassin's Creed (2008) mod's menu.
    const float pitch = m_menu_distance * 0.000625f;
    runtimes::OpenXR::HudQuad quad{};
    quad.image = m_menu_tex.Get();
    quad.pose = m_menu_pose;
    // With the rows at the top left out the panel is shorter by those rows, and the menu's window
    // keeps its place counted from the top: the panel is raised so that its top edge, and the menu
    // with it, stays where it is without that (reported 30 Dec: the menu had moved down, by 11 degrees).
    // A window not moved by hand starts lower on the panel by as much (menu_middle): straight ahead.
    const float raise = menu_raise();
    quad.pose.position.y += raise * (float)d.Height * pitch;
    static float s_raise_told = 0.0f;
    if (std::abs(raise - s_raise_told) > 0.005f) {
        s_raise_told = raise;
        spdlog::info("[VR] the options menu's panel: raised by {:.0f} of its pixels ({:.2f} m) for the rows left out at the top", raise * (float)d.Height, raise * (float)d.Height * pitch);
    }
    quad.size = { (float)d.Width * pitch, (float)d.Height * pitch };
    quad.rect = { { 0, 0 }, { (int32_t)d.Width, (int32_t)d.Height } };
    m_openxr->set_menu_quad(&quad);
    static bool s_first = true;
    if (std::exchange(s_first, false)) {
        spdlog::info("[VR] the options menu's panel: {} x {} pixels shown {:.2f} x {:.2f} m at {:.2f} m ({})", d.Width, d.Height, quad.size.width, quad.size.height,
                     m_menu_distance, on_screen ? "where the menu screen stands" : "over both eyes' pictures");
    }
}

void VR::draw_hud_settings() {
    if (scenetwin::two_eyes()) {
        // One choice of three over two settings.
        int place = !m_markers_far->value() ? 2 : (m_markers_painted->value() ? 1 : 0);
        ImGui::TextUnformatted("Object markers (over loot, people, goals)");
        ImGui::Indent();
        ImGui::PushID("markers");
        ImGui::RadioButton("far away", &place, 0);
        ImGui::RadioButton("on what they mark", &place, 1);
        menu_note("Right above what they mark and as far away as it is, also behind a wall.");
        ImGui::RadioButton("about 3 m away, where the game puts them", &place, 2);
        ImGui::PopID();
        ImGui::Unindent();
        m_markers_far->value() = place != 2;
        if (place != 2) {
            m_markers_painted->value() = place == 1;
        }
    }
}

void VR::recenter_view() {
    m_wants_recenter = true;
    m_wants_screen_anchor = true;
    m_wants_menu_anchor = true;
}

// ---------------------------------------------------------------------------
// frame lifecycle (engine thread)
// ---------------------------------------------------------------------------
// The size the game's picture should have for this headset, handed to the window (2 Dec).
// The picture is one symmetric frustum for both eyes, as wide as the eye's outer side twice over
// and as tall as its taller side twice over; the headset's suggested size is for one eye's own
// field of view. So: suggested columns x (2 x outer side) / (outer + inner side), and the same
// down. Width and height are made multiples of 16 (the game's menus use a 16:10 part of the
// picture, width x 10 / 16 rows, and half and quarter size pictures should come out whole).
// The Rift CV1 keeps the 1904 x 1762 it has always had here.
void VR::update_native_picture() {
    // (Called every 30 frames. Back on once the picture has its new size and the game has had two calls' time to
    // let go of the old ones, or after ten calls whatever happened.)
    if (m_resize_rest > 0) {
        const bool there = std::abs((int)g_framework->get_rendertarget_width_d3d11() - m_native_w) < 16 && std::abs((int)g_framework->get_rendertarget_height_d3d11() - m_native_h) < 16;
        m_resize_there = there ? m_resize_there + 1 : 0;
        if (m_resize_there >= 3 || ++m_resize_rest > 10) {
            m_resize_rest = 0;
            m_resize_there = 0;
            if (m_two_eyes->value() && !scenetwin::two_eyes()) {
                scenetwin::set_two_eyes(true);
            }
        }
    }
    if (!m_native_picture->value() || !windowlab::sizing() || !is_hmd_active()) {
        return;
    }
    float out = 0.0f, in = 0.0f, up = 0.0f, down = 0.0f;
    int suggested_w = 0, suggested_h = 0;
    bool rift = false;
    if (m_sim_enabled) {
        const auto h = sim_headset();
        out = h.out;
        in = h.in;
        up = h.up;
        down = h.down;
        suggested_w = h.width;
        suggested_h = h.height;
        rift = m_sim_rift;
    } else {
        const auto slot = m_openxr != nullptr ? m_openxr->get_slot(m_openxr->latest_pair) : nullptr;
        if (slot == nullptr) {
            return;
        }
        const auto& f = slot->stage_views[0].fov; // the left eye: its outer side is its left
        out = -std::tan(f.angleLeft);
        in = std::tan(f.angleRight);
        up = std::tan(f.angleUp);
        down = -std::tan(f.angleDown);
        suggested_w = (int)m_openxr->get_width();
        suggested_h = (int)m_openxr->get_height();
        rift = m_openxr->system_name.find("Rift") != std::string::npos;
    }
    if (!(out > 0.1f) || !(in > 0.1f) || !(up > 0.1f) || !(down > 0.1f) || suggested_w < 320 || suggested_h < 320) {
        return;
    }
    int w = 1904, h = 1762;
    if (!rift) {
        // (With the rows no eye is shown left out: only as far up and down as the eyes see.)
        const float wide = std::max(out, in), tall = rows_left_out() ? 0.5f * (up + down) : std::max(up, down);
        const auto up16 = [](float v) { return ((int)std::lround(v) + 15) / 16 * 16; }; // (2624.04 is 2624, not 2640)
        w = up16(2.0f * wide * (float)suggested_w / (out + in));
        h = up16(2.0f * tall * (float)suggested_h / (up + down));
    }
    if (w != m_native_w || h != m_native_h) {
        // While the size changes the game holds its old pictures and its new ones for a moment, and the mod
        // its twins of both: 3.9 GB more within half a second, and a PC without a page file was out of memory
        // (31 Dec 09:20). So the second eye rests until the game has let go of the old ones.
        if (m_native_w != 0 && m_resize_rest == 0 && scenetwin::two_eyes()) {
            spdlog::info("[VR] the picture's size is about to change: the second eye rests meanwhile, so that its old pictures go before new ones are made");
            scenetwin::set_two_eyes(false);
            m_resize_rest = 1;
        }
        m_native_w = w;
        m_native_h = h;
        spdlog::info("[VR] the picture this headset asks for: {} x {} ({}; suggested {} x {} an eye, field of view out {:.3f} in {:.3f} up {:.3f} down {:.3f})", w, h,
                     rift ? "the Rift's, kept as it always was" : "one frustum for both eyes", suggested_w, suggested_h, out, in, up, down);
    }
    windowlab::want_client(w, h);
    windowlab::picture_is((int)g_framework->get_rendertarget_width_d3d11(), (int)g_framework->get_rendertarget_height_d3d11());
}

void VR::update_hmd_state(uint32_t frame) {
    // The camera work done during this engine frame belongs to `frame`.
    m_camera_frame = frame;
    // (At once when the box for the top rows is changed: the game's scene takes its new size in the very next
    // frame, and the second eye has to be resting by then.)
    const bool rows = rows_left_out();
    if (frame % 30 == 0 || rows != m_rows_seen) {
        m_rows_seen = rows;
        update_native_picture();
    }
    // Optional, with the second eye drawn by the mod: the game draws the left eye every frame. (Not
    // while the menu is open and drawn into the game's picture: the pictures are then shown the old
    // way, one eye a frame. As a panel of its own, see menu_panel_target, it changes nothing here.)
    const bool fixed = m_fixed_main_eye->value() && scenetwin::stereo_active() && !menu_in_picture();
    m_frame_fixed[frame % m_frame_fixed.size()] = fixed;
    scenetwin::set_fixed_eye(fixed);
    scenetwin::set_ui_depth(true); // the HUD's own distance in the added eye, whenever both eyes are drawn
    // Both eyes drawn, when the setting says so: switched on once per run, as soon as the headset is
    // in use, title screen included. (That is when the box was ticked by hand: before the first
    // save is loaded. The first load has never frozen that way; the freezes of 29 Nov came on later
    // loads.) A few frames are let by first so that everything is set up.
    if (!m_two_eyes_applied && m_two_eyes->value() && framelog::hooks_installed() && is_hmd_active()) {
        if (++m_two_eyes_wait >= 60) {
            m_two_eyes_applied = true;
            scenetwin::set_two_eyes(true);
            // The timing is NOT switched on with it any more (30 Nov): since 29 Nov 21:45 it puts a
            // few hundred timing queries a frame into the other eye's command lists, and the freezes
            // of the whole graphics card began an hour later, in no particular list. Suspected, not
            // proven. It has its own box under "For study and earlier tests".
        }
    }
    scenetwin::set_ui_markers_far(m_markers_far->value());
    scenetwin::set_ui_markers_painted(m_markers_painted->value());
    scenetwin::set_scene_bars_off(m_scenes_fill_view->value() && is_hmd_active() && !ModSettings::showFlatScreenDisplay());
    scenetwin::set_find_freeze(m_find_freeze->value());
    scenetwin::set_speedups(speedups_in_use());
    scenetwin::set_table_per_eye(m_table_per_eye->value());
    scenetwin::set_lights_per_eye(m_lights_per_eye->value());
    scenetwin::set_spray_once(m_spray_once->value());
    scenetwin::set_cubes_per_eye(m_cubes_per_eye->value());
    scenetwin::set_cloud_sky_both_eyes(m_cloud_sky_both->value());
    scenetwin::set_culling_per_eye(m_culling_per_eye->value());
    scenetwin::set_gaps_sideways_only(m_gaps_sideways_only->value());
    if (g_framework != nullptr) {
        g_framework->set_keep_pointer(m_keep_pointer->value());
    }
    {
        // Speed-ups, level 4: which part of the picture each eye is shown (the same sums as in
        // OpenXR::submit_pair). Only while the game draws the same eye every frame (the left one)
        // and the pictures go to the headset, not to the flat screen.
        float parts[2][4]{};
        float side = 0.0f, up = 0.0f, down = 0.0f; // what the two eyes are shown between them (tangents)
        float reach[3]{};                          // how far the picture drawn reaches: to the sides, up, down
        std::array<float, 4> drawn{};              // the picture drawn: left, right, top, bottom
        float shown[2][4]{};                       // ...and what each eye is shown of it
        // One frame in 31 is drawn whole: the parts left out keep what was last drawn there, and
        // whatever looks at the whole picture (the game's exposure above all) should not be fed
        // something much older than a second.
        // An ODD number: the game keeps two of some pictures and uses them turn about (the depth as a
        // distance, this frame's and the last one's). With 32 it was always the same one of the two
        // that was drawn whole, and the other kept for good what was there when its twin was made
        // (29 Dec: open country, minutes old, beside the inside of a volcano; the sun's glare took
        // its answer from it and shone through the rock).
        const bool whole = frame % 31 == 0;
        bool ok = fixed && !ModSettings::showFlatScreenDisplay();
        for (int i = 0; i < 2 && ok; ++i) {
            float l = 0.0f, r = 0.0f, u = 0.0f, d = 0.0f;
            std::array<float, 4> rf{};
            if (m_sim_enabled) {
                // Test rig: the simulated headset's own figures (from the logs of the author's runs).
                const auto h = sim_headset();
                l = i == 0 ? -h.out : -h.in;
                r = i == 0 ? h.in : h.out;
                u = h.up;
                d = -h.down;
                rf = sim_frustum();
            } else {
                const auto slot = m_openxr != nullptr ? m_openxr->get_slot(m_openxr->latest_pair) : nullptr;
                if (slot == nullptr) {
                    ok = false;
                    break;
                }
                const auto& f = slot->stage_views[i].fov;
                rf = { slot->render_frustum[i][0], slot->render_frustum[i][1], slot->render_frustum[i][2], slot->render_frustum[i][3] };
                if (!(rf[1] - rf[0] > 0.1f) || !(rf[2] - rf[3] > 0.1f)) {
                    rf = { -slot->half_w, slot->half_w, slot->half_h, -slot->half_h };
                }
                l = std::tan(f.angleLeft);
                r = std::tan(f.angleRight);
                u = std::tan(f.angleUp);
                d = std::tan(f.angleDown);
            }
            if (!(rf[1] - rf[0] > 0.1f) || !(rf[2] - rf[3] > 0.1f)) {
                ok = false;
                break;
            }
            l = std::max(l, rf[0]);
            r = std::min(r, rf[1]);
            u = std::min(u, rf[2]);
            d = std::max(d, rf[3]);
            parts[i][0] = (l - rf[0]) / (rf[1] - rf[0]);
            parts[i][1] = (r - rf[0]) / (rf[1] - rf[0]);
            parts[i][2] = (rf[2] - u) / (rf[2] - rf[3]);
            parts[i][3] = (rf[2] - d) / (rf[2] - rf[3]);
            ok = parts[i][1] - parts[i][0] > 0.3f && parts[i][3] - parts[i][2] > 0.3f;
            drawn = rf;
            shown[i][0] = l;
            shown[i][1] = r;
            shown[i][2] = u;
            shown[i][3] = d;
            reach[0] = rf[1];
            reach[1] = rf[2];
            reach[2] = -rf[3];
            side = std::max({ side, -l, r });
            up = std::max(up, u);
            down = std::max(down, -d);
        }
        scenetwin::set_crop_columns(m_trim_columns->value());
        scenetwin::set_crop(ok && !whole, parts[0], parts[1]);
        tell_corners(ok, drawn, shown);
        scenetwin::set_view_reach(ok ? reach[0] : 0.0f, ok ? reach[1] : 0.0f, ok ? reach[2] : 0.0f);
        // The same figures tell the game's clouds how much of the sky is in view.
        const bool clouds = ok && m_cloud_whole_view->value();
        scenetwin::set_cloud_view(clouds ? side : 0.0f, clouds ? up : 0.0f, clouds ? down : 0.0f);
    }
    m_render_eye = (fixed || frame % 2 == m_left_eye_interval) ? VRRuntime::Eye::LEFT : VRRuntime::Eye::RIGHT;
    m_frame_flat[frame % m_frame_flat.size()] = ModSettings::showFlatScreenDisplay();

    if (m_sim_enabled) {
        // Same frustum the headset gives us (tangents: left, right, top, bottom).
        const auto h = sim_headset();
        const float tall = std::max(h.up, h.down);
        get_runtime()->frustums[0] = sim_frustum();
        get_runtime()->frustums[1] = { -h.out, h.out, tall, -tall };
        return;
    }

    if (m_openxr == nullptr || !m_openxr->ready()) {
        return;
    }

    // With both eyes drawn every game frame, every frame is shown as a picture pair of its own, so
    // every frame gets its own head pose; otherwise there is one pose per left/right pair. (Not
    // while the options menu is open and drawn into the game's picture: the older way is used then.)
    const bool own_pose = both_eyes_each_frame() && !menu_in_picture();
    m_frame_own_pose[frame % m_frame_own_pose.size()] = own_pose;
    const auto pair = own_pose ? frame : frame / 2;   // the key the pose is stored under

    // One pose prediction per left/right pair.
    if (m_render_eye != VRRuntime::Eye::LEFT && !own_pose) {
        // Right-eye frame: render it with the frustum this pair chose for the right eye.
        if (auto slot = m_openxr->get_slot(pair); slot != nullptr) {
            const auto& rf = slot->render_frustum[1];
            if (rf[1] - rf[0] > 0.1f && rf[2] - rf[3] > 0.1f) {
                m_openxr->frustums[0] = rf;
            }
        }
        return;
    }

    m_openxr->horizontal_fov_scale = m_horizontal_fov_scale->value();
    m_openxr->vertical_fov_scale = m_vertical_fov_scale->value();
    m_openxr->trim_rows = rows_left_out();

    if (!m_openxr->locate_pair(pair)) {
        return;
    }
    if (m_render_eye != VRRuntime::Eye::LEFT) {
        // A right-eye frame with a pose of its own: render it with the right eye's frustum.
        if (auto slot = m_openxr->get_slot(pair); slot != nullptr) {
            const auto& rf = slot->render_frustum[1];
            if (rf[1] - rf[0] > 0.1f && rf[2] - rf[3] > 0.1f) {
                m_openxr->frustums[0] = rf;
            }
        }
    }

    if (m_openxr->wants_reset_origin) {
        m_openxr->wants_reset_origin = false;
        m_wants_recenter = true;
    }

    if (m_wants_recenter) {
        if (auto slot = m_openxr->get_slot(pair); slot != nullptr) {
            const auto q = *(const glm::quat*)&slot->hmd.pose.orientation;
            const auto fwd = q * Vector3f{ 0.0f, 0.0f, -1.0f };
            const auto yaw = std::atan2(-fwd.x, -fwd.z);

            m_rotation_offset = glm::rotate(Matrix4x4f{ 1.0f }, -yaw, Vector3f{ 0.0f, 1.0f, 0.0f });
            m_recenter_position = *(const Vector3f*)&slot->hmd.pose.position;
            m_wants_recenter = false;
            spdlog::info("[VR] Recentered (yaw {:.1f} deg)", glm::degrees(yaw));
        }
    }
}

void VR::on_begin_rendering(uint32_t frame) {
    // The engine code has already stored this in m_render_frame_count; the render thread snapshots
    // it into m_presenter_frame_count, which on_present() reads. Nothing else to do here.
    m_render_frame_count = frame;
}

void VR::on_frame() {
    if (m_recenter_key->is_key_down_once()) {
        recenter_view();
    }
}

// ---------------------------------------------------------------------------
// submission (present thread)
// ---------------------------------------------------------------------------
bool VR::ensure_swapchains() {
    auto& hook = g_framework->get_d3d11_hook();
    auto swap_chain = hook->get_swap_chain();
    if (swap_chain == nullptr) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC desc{};
    swap_chain->GetDesc(&desc);

    const auto& existing = m_openxr->swapchain_storage[0];
    const bool size_changed = existing.width != (int32_t)desc.BufferDesc.Width || existing.height != (int32_t)desc.BufferDesc.Height;

    if (m_openxr->has_swapchains() && !size_changed) {
        return true;
    }

    if (!m_wants_swapchains && !size_changed) {
        return false; // creation failed earlier; wait for a device reset before retrying
    }

    m_have_left = false;

    if (auto err = m_openxr->create_swapchains(hook->get_device(), desc.BufferDesc.Width, desc.BufferDesc.Height, desc.BufferDesc.Format); err) {
        spdlog::error("[VR] {}", *err);
        m_null_runtime->error = err;
        m_wants_swapchains = false;
        return false;
    }

    m_wants_swapchains = false;
    return true;
}

bool VR::ensure_left_texture(ID3D11Device* device, ID3D11Texture2D* backbuffer) {
    D3D11_TEXTURE2D_DESC bb{};
    backbuffer->GetDesc(&bb);

    if (m_left_tex != nullptr) {
        D3D11_TEXTURE2D_DESC cur{};
        m_left_tex->GetDesc(&cur);
        if (cur.Width == bb.Width && cur.Height == bb.Height && cur.Format == bb.Format && cur.SampleDesc.Count == bb.SampleDesc.Count) {
            return true;
        }
        postfx::reset();
        m_left_tex.Reset();
        m_right_tex.Reset();
        m_have_left = false;
    }

    bb.Usage = D3D11_USAGE_DEFAULT;
    bb.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bb.CPUAccessFlags = 0;
    bb.MiscFlags = 0;
    bb.MipLevels = 1;
    bb.ArraySize = 1;

    if (FAILED(device->CreateTexture2D(&bb, nullptr, &m_left_tex))) {
        spdlog::error("[VR] Failed to create the left-eye holding texture ({}x{}, format {})", bb.Width, bb.Height, (int)bb.Format);
        return false;
    }
    return true;
}

void VR::note_frame_camera(uint32_t frame, const float* world, float near_plane, const float* game_place) {
    if (world == nullptr) {
        return;
    }
    std::scoped_lock _{ m_frame_camera_mtx };
    auto& c = m_frame_cameras[frame % m_frame_cameras.size()];
    c.frame = frame;
    memcpy(c.world, world, sizeof(c.world));
    c.near_plane = near_plane;

    // For the experimental second pass: where this frame's eye is, and the way from it to the
    // other eye (as the camera hooks apply it: scaled), in view space.
    const auto here = get_current_eye_transform(false);
    const auto there = get_current_eye_transform(true);
    const float to_other[3]{ there[3].x - here[3].x, there[3].y - here[3].y, there[3].z - here[3].z };
    float to_game[3]{};
    if (game_place != nullptr) {
        // (`world` holds the camera's right, forward, up and place, four numbers each)
        const float d[3]{ game_place[0] - world[12], game_place[1] - world[13], game_place[2] - world[14] };
        to_game[0] = d[0] * world[0] + d[1] * world[1] + d[2] * world[2];
        to_game[1] = d[0] * world[8] + d[1] * world[9] + d[2] * world[10];
        to_game[2] = -(d[0] * world[4] + d[1] * world[5] + d[2] * world[6]);
    }
    scenetwin::note_eye(world + 12, to_other, game_place != nullptr ? to_game : nullptr);
}

bool VR::find_frame_camera(uint32_t frame, FrameCamera& out) {
    std::scoped_lock _{ m_frame_camera_mtx };
    const auto& c = m_frame_cameras[frame % m_frame_cameras.size()];
    if (c.frame != frame) {
        return false;
    }
    out = c;
    return true;
}

// Second-pass stereo: the backbuffer is the eye the game drew; its twin is the other eye, drawn by
// the second pass from the solid world moved across and everything after it done again.
bool VR::present_twin(ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer, uint32_t pose_key, bool is_left) {
    static uint64_t s_shown = 0, s_no_twin = 0, s_no_pose = 0, s_wrong_side = 0, s_no_shift = 0;
    // A check on the second pass: the side it built its picture for (from the sign of the shift it
    // used) against the eye this frame's picture is about to be shown to.
    if (const float shift = scenetwin::shown_shift(); shift == 0.0f) {
        ++s_no_shift;
    } else if ((shift < 0.0f) != is_left) {
        ++s_wrong_side;
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> twin{};
    twin.Attach(scenetwin::twin_of(backbuffer));
    const auto slot_ptr = m_openxr->get_slot(pose_key);
    if (twin == nullptr || slot_ptr == nullptr) {
        s_no_twin += twin == nullptr ? 1 : 0;
        s_no_pose += slot_ptr == nullptr ? 1 : 0;
        ++m_dropped_pairs;
        if ((s_no_twin + s_no_pose) % 300 == 1) {
            spdlog::info("[VR] second-pass stereo: frames not shown so far: {} without a second picture, {} without a head pose", s_no_twin, s_no_pose);
        }
        return false;
    }
    const auto slot = *slot_ptr; // copy: the game thread recycles slots
    m_openxr->fxaa = m_fxaa->value();
    ID3D11Texture2D* left = is_left ? backbuffer : twin.Get();
    ID3D11Texture2D* right = is_left ? twin.Get() : backbuffer;
    if (scenetwin::holding()) {
        // The other eye's work was left out this frame (the game has just made its pictures anew):
        // its picture is not this frame's. Both eyes get the game's own for these few frames.
        left = backbuffer;
        right = backbuffer;
    }
    if (m_window_right_eye->value()) {
        // Asked for: the right eye's picture in the window, exactly as it goes to the headset.
        m_window_keep = right;
        m_window_picture = right;
    } else if (!is_left) {
        m_window_picture = left; // the desktop window keeps showing the left eye
    }
    // The HUD as a panel standing still in the room (set_hud_wall): this frame's HUD picture goes to
    // the headset as a layer of its own.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> hud_picture{};
    {
        HudWall wall{};
        {
            std::scoped_lock _{ m_hud_wall_mtx };
            wall = m_hud_wall;
        }
        if (wall.on) {
            hud_picture.Attach(scenetwin::ui_picture());
        }
        const auto& sc = m_openxr->swapchain_storage[0];
        D3D11_TEXTURE2D_DESC hd{};
        if (hud_picture != nullptr) {
            hud_picture->GetDesc(&hd);
        }
        if (hud_picture != nullptr && (int32_t)hd.Width == sc.width && (int32_t)hd.Height == sc.height && wall.rect[2] >= 16 && wall.rect[3] >= 16) {
            // Straight ahead of the recentred view, as a direction in the room.
            const auto ahead = glm::inverse(m_rotation_offset) * Vector4f{ 0.0f, 0.0f, -1.0f, 0.0f };
            float yaw = std::atan2(-ahead.x, -ahead.z);
            // Past the limit the wall comes along with the head, so the HUD rests at the edge of view.
            const auto q = *(const glm::quat*)&slot.hmd.pose.orientation;
            const auto looking = q * Vector3f{ 0.0f, 0.0f, -1.0f };
            const float turned = std::remainder(std::atan2(-looking.x, -looking.z) - yaw, 6.2831853f);
            if (turned > wall.yaw_limit) {
                yaw += turned - wall.yaw_limit;
            } else if (turned < -wall.yaw_limit) {
                yaw += turned + wall.yaw_limit;
            }
            const float d = std::max(0.3f, wall.distance);
            runtimes::OpenXR::HudQuad quad{};
            quad.image = hud_picture.Get();
            quad.pose.orientation = { 0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f) };
            quad.pose.position = { m_recenter_position.x - std::sin(yaw) * d, m_recenter_position.y + d * wall.offset_tan, m_recenter_position.z - std::cos(yaw) * d };
            quad.size = { 2.0f * wall.half_w * d, 2.0f * wall.half_h * d };
            const int32_t x0 = std::clamp(wall.rect[0], 0, sc.width - 16);
            const int32_t y0 = std::clamp(wall.rect[1], 0, sc.height - 16);
            quad.rect = { { x0, y0 }, { std::clamp(wall.rect[2], 16, sc.width - x0), std::clamp(wall.rect[3], 16, sc.height - y0) } };
            m_openxr->set_hud_quad(&quad);
            static int s_logged = 0;
            if (s_logged < 3) {
                ++s_logged;
                spdlog::info("[VR] HUD panel: part ({}, {}) {}x{} of the picture, {:.2f} x {:.2f} m, {:.2f} m ahead, centre {:.2f} m above eye height",
                             quad.rect.offset.x, quad.rect.offset.y, quad.rect.extent.width, quad.rect.extent.height, quad.size.width, quad.size.height, d,
                             d * wall.offset_tan);
            }
        } else {
            m_openxr->set_hud_quad(nullptr);
        }
    }
    hand_menu_panel(slot.hmd.pose, false);
    if (m_openxr->submit_pair(slot, context, left, right)) {
        ++m_submitted_pairs;
    }
    if (++s_shown % 900 == 0) {
        spdlog::info("[VR] second-pass stereo: {} frames shown; not shown: {} without a second picture, {} without a head pose; "
                     "built for the wrong side: {}; shift not known: {}; frames with the HUD as a panel of its own: {}; with the options menu as a panel: {}",
                     s_shown, s_no_twin, s_no_pose, s_wrong_side, s_no_shift, m_openxr->hud_quads_shown, m_openxr->menu_quads_shown);
    }
    return true;
}

// Flat mode: show the game picture on a screen anchored in the room, one frame per present.
bool VR::present_flat(ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer) {
    // (Re)anchor the screen in front of wherever the user is looking, level with their head.
    if (!m_was_flat || m_wants_screen_anchor || !m_screen_pose_valid) {
        if (const auto slot = m_openxr->get_slot(m_openxr->latest_pair)) {
            const auto q = *(const glm::quat*)&slot->hmd.pose.orientation;
            const auto pos = *(const Vector3f*)&slot->hmd.pose.position;
            const auto fwd = q * Vector3f{ 0.0f, 0.0f, -1.0f };
            const auto yaw = std::atan2(-fwd.x, -fwd.z);
            const auto dist = m_screen_distance->value();

            m_screen_pose.orientation = { 0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f) };
            m_screen_pose.position = { pos.x - std::sin(yaw) * dist, pos.y, pos.z - std::cos(yaw) * dist };
            m_screen_pose_valid = true;
            m_wants_screen_anchor = false;
        }
    }
    m_was_flat = true;

    if (!m_screen_pose_valid) {
        m_openxr->set_menu_quad(nullptr);
        return false;
    }
    hand_menu_panel(m_screen_pose, true);

    const auto& sc = m_openxr->swapchain_storage[0];

    // Show only the game's own picture area (it letterboxes inside the window).
    XrRect2Di rect{ { 0, 0 }, { sc.width, sc.height } };
    const auto& r = ModSettings::g_internalSettings.flatRect;
    if (r[2] >= 16.0f && r[3] >= 16.0f) {
        const int32_t x0 = std::clamp((int32_t)std::lround(r[0]), 0, sc.width - 16);
        const int32_t y0 = std::clamp((int32_t)std::lround(r[1]), 0, sc.height - 16);
        const int32_t w = std::clamp((int32_t)std::lround(r[2]), 16, sc.width - x0);
        const int32_t h = std::clamp((int32_t)std::lround(r[3]), 16, sc.height - y0);
        rect = { { x0, y0 }, { w, h } };
    }

    static int s_logged = 0;
    if (s_logged < 2) {
        ++s_logged;
        spdlog::info("[VR] flat screen: rect ({}, {}) {}x{} of {}x{}, width {:.2f} m at {:.2f} m", rect.offset.x, rect.offset.y,
                     rect.extent.width, rect.extent.height, sc.width, sc.height, m_screen_width->value(), m_screen_distance->value());
    }

    if (m_openxr->submit_quad(context, backbuffer, m_screen_pose, m_screen_width->value(), rect)) {
        ++m_flat_frames;
    }
    return true;
}

void VR::reinitialize_runtime() {
    spdlog::warn("[VR] OpenXR session lost; reinitializing");

    auto device = g_framework->get_d3d11_hook()->get_device();
    m_openxr->destroy();
    m_openxr->wants_reinitialize = false;
    m_have_left = false;

    if (auto err = m_openxr->initialize(device); err) {
        spdlog::error("[VR] Reinitialize failed: {}", *err);
        m_null_runtime->error = err;
        return; // m_openxr stays allocated (other threads hold it) but is no longer ready()
    }

    m_wants_swapchains = true;
    m_wants_recenter = true;
}

void VR::on_present() {
    m_window_picture = nullptr;
    m_window_keep.Reset();
    // The options menu as a panel: was it drawn into its own picture at this present? Opening it
    // puts the panel in front of the user again.
    m_menu_this_present = std::exchange(m_menu_fresh, false);
    {
        const bool open = g_framework->is_drawing_ui();
        if (open && !m_menu_was_open) {
            m_wants_menu_anchor = true;
        }
        m_menu_was_open = open;
    }
    if (m_openxr != nullptr) {
        if (!m_menu_this_present) {
            m_openxr->set_menu_quad(nullptr); // (whichever way this frame is handed over)
        }
        m_openxr->consume_events(nullptr);
    }

    // (The test rig comes before the check for a runtime: on a PC with no headset connected there
    // is none, and until 10 Dec the recorder of drawing steps then never started in such a run.)
    if (m_sim_enabled) {
        // Test rig: the picture stays on the desktop window only. The graphics card's clock is still
        // marked at the present, so "where the graphics card's time goes" works without a headset.
        auto& rig_hook = g_framework->get_d3d11_hook();
        if (auto rig_device = rig_hook->get_device(); rig_device != nullptr && rig_hook->get_swap_chain() != nullptr) {
            DXGI_SWAP_CHAIN_DESC sd{};
            rig_hook->get_swap_chain()->GetDesc(&sd);
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> rig_context{};
            rig_device->GetImmediateContext(&rig_context);
            scenegrab::on_present_begin(rig_device, rig_context.Get(), sd.BufferDesc.Width, sd.BufferDesc.Height);
            if (scenegrab::timing()) {
                scenegrab::on_present_end(rig_context.Get());
            }
        }
        framelog::on_present_end(g_framework->is_drawing_ui()); // (the recorder of drawing steps starts and stops here)
        return;
    }
    if (m_openxr == nullptr) {
        return;
    }

    if (m_openxr->wants_reinitialize) {
        reinitialize_runtime();
        return;
    }

    if (!m_openxr->ready()) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    bool ran_frame_loop = false;

    // Diagnostics (hooks/SceneGrab.hpp): the size of the game's picture, and when timing is on, a
    // mark on the graphics card's clock at every present.
    {
        auto& grab_hook = g_framework->get_d3d11_hook();
        if (auto grab_device = grab_hook->get_device(); grab_device != nullptr && grab_hook->get_swap_chain() != nullptr) {
            DXGI_SWAP_CHAIN_DESC sd{};
            grab_hook->get_swap_chain()->GetDesc(&sd);
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> grab_context{};
            grab_device->GetImmediateContext(&grab_context);
            scenegrab::on_present_begin(grab_device, grab_context.Get(), sd.BufferDesc.Width, sd.BufferDesc.Height);
        }
    }

    // The engine code stamps each present with the engine frame whose image it shows.
    const uint32_t stamp = m_presenter_frame_count;

    if (ensure_swapchains() && stamp != m_last_presented_frame) {
        m_last_presented_frame = stamp;

        const uint32_t frame = stamp;
        const uint32_t pair = frame / 2;
        const bool is_left = m_frame_fixed[stamp % m_frame_fixed.size()] || (frame % 2 == m_left_eye_interval);

        static int s_logged = 0;
        if (s_logged < 8) {
            ++s_logged;
            spdlog::info("[VR] present: stamp {} -> pair {} {} (engine {}, render {})", stamp, pair, is_left ? "L" : "R",
                         m_engine_frame_count, m_render_frame_count);
        }

        auto& hook = g_framework->get_d3d11_hook();
        auto device = hook->get_device();
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
        device->GetImmediateContext(&context);

        const bool flat = m_frame_flat[stamp % m_frame_flat.size()];

        Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer{};
        if (framelog::capturing()) {
            // Notes for the frame record: which pictures are the final image and the scene depth.
            Microsoft::WRL::ComPtr<ID3D11Texture2D> bb{};
            hook->get_swap_chain()->GetBuffer(0, IID_PPV_ARGS(&bb));
            D3D11_TEXTURE2D_DESC bd{};
            if (bb != nullptr) {
                bb->GetDesc(&bd);
            }
            Microsoft::WRL::ComPtr<ID3D11Texture2D> depth{};
            depth.Attach(depthtracker::scene_depth(context.Get(), bd.Width, bd.Height));
            char note[160]{};
            // ("fill 0": the old frame filling, gone; kept so that the scripts reading the record still fit.)
            snprintf(note, sizeof(note), "present begin stamp %u eye %s backbuffer %llx %ux%u scenedepth %llx fill 0", stamp, is_left ? "L" : "R",
                     (unsigned long long)(uintptr_t)bb.Get(), bd.Width, bd.Height, (unsigned long long)(uintptr_t)depth.Get());
            framelog::mark(note);
        }
        const bool have_backbuffer = SUCCEEDED(hook->get_swap_chain()->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) && backbuffer != nullptr;
        if (scenetwin::wants_cameras()) {
            // Study aid: the cameras of the last few frames go into the file of what the second pass uses.
            std::scoped_lock _{ m_frame_camera_mtx };
            for (const auto& c : m_frame_cameras) {
                if (c.frame == 0xFFFFFFFF) {
                    continue;
                }
                char line[700]{};
                int n = snprintf(line, sizeof(line), "camera frame %u eye %c near %.9g world", c.frame, (c.frame % 2 == m_left_eye_interval) ? 'L' : 'R',
                                 c.near_plane);
                for (float v : c.world) {
                    n += snprintf(line + n, sizeof(line) - (size_t)n, " %.9g", v);
                }
                scenetwin::note_camera(c.frame, line);
            }
        }
        if (have_backbuffer && scenegrab::grabbing()) {
            // Diagnostic: save the game's working pictures of this frame, with its camera.
            scenegrab::FrameNote note{};
            note.stamp = stamp;
            note.left = is_left;
            FrameCamera cam{};
            if (find_frame_camera(stamp, cam)) {
                note.have_camera = true;
                memcpy(note.world, cam.world, sizeof(note.world));
                note.near_plane = cam.near_plane;
            }
            const uint32_t grab_key = m_frame_own_pose[stamp % m_frame_own_pose.size()] ? stamp : pair;
            if (const auto slot_ptr = m_openxr->get_slot(grab_key)) {
                const auto rf = slot_ptr->render_frustum[is_left ? 0 : 1];
                note.have_frustum = true;
                memcpy(note.frustum, rf.data(), sizeof(note.frustum));
            }
            D3D11_TEXTURE2D_DESC grab_desc{};
            backbuffer->GetDesc(&grab_desc);
            Microsoft::WRL::ComPtr<ID3D11Texture2D> grab_depth{};
            grab_depth.Attach(depthtracker::scene_depth(context.Get(), grab_desc.Width, grab_desc.Height));
            scenegrab::on_frame(device, context.Get(), backbuffer.Get(), grab_depth.Get(), note, g_framework->is_drawing_ui());
        }
        if (!have_backbuffer) {
            // nothing to submit this present
        } else if (flat) {
            m_have_left = false;
            ran_frame_loop = present_flat(context.Get(), backbuffer.Get());
        } else if (scenetwin::stereo_active() && !menu_in_picture()) {
            // Experimental: the game's own picture for the eye it drew and, for the other eye, the
            // picture the second pass made. (With the menu open and drawn into the game's own
            // picture, the old way below is used: it would be in one eye only.)
            m_was_flat = false;
            m_have_left = false;
            // The pose this frame was drawn with: its own, or its pair's (see update_hmd_state).
            const uint32_t pose_key = m_frame_own_pose[stamp % m_frame_own_pose.size()] ? stamp : pair;
            ran_frame_loop = present_twin(context.Get(), backbuffer.Get(), pose_key, is_left);
        } else if (ensure_left_texture(device, backbuffer.Get())) {
            m_was_flat = false;

            if (is_left) {
                // Hold the left image until its right-eye partner arrives.
                if (m_have_left) {
                    ++m_dropped_pairs;
                }
                context->CopyResource(m_left_tex.Get(), backbuffer.Get());
                m_left_pair = pair;
                m_have_left = true;
            } else if (m_have_left && m_left_pair == pair) {
                m_have_left = false;

                if (const auto slot_ptr = m_openxr->get_slot(pair)) {
                    const auto slot = *slot_ptr; // copy: the game thread recycles slots
                    // Keep our own copy of the right image when it must be readable by a shader
                    // (edge smoothing).
                    m_openxr->fxaa = m_fxaa->value();
                    ID3D11Texture2D* right_source = backbuffer.Get();
                    if (m_fxaa->value()) {
                        if (m_right_tex == nullptr) {
                            D3D11_TEXTURE2D_DESC desc{};
                            m_left_tex->GetDesc(&desc);
                            device->CreateTexture2D(&desc, nullptr, &m_right_tex);
                        }
                        if (m_right_tex != nullptr) {
                            context->CopyResource(m_right_tex.Get(), backbuffer.Get());
                            right_source = m_right_tex.Get();
                        }
                    }

                    m_window_picture = m_left_tex.Get(); // the left image of this pair
                    m_openxr->set_hud_quad(nullptr); // (the HUD is in the two pictures; what is on file is from when both eyes were drawn)
                    if (m_openxr->submit_pair(slot, context.Get(), m_left_tex.Get(), right_source)) {
                        ++m_submitted_pairs;
                    }
                    ran_frame_loop = true;
                } else {
                    ++m_dropped_pairs;
                }
            } else {
                m_have_left = false;
                ++m_dropped_pairs;
            }
        }
    }

    framelog::on_present_end(g_framework->is_drawing_ui());
    if (scenegrab::timing()) {
        if (auto end_device = g_framework->get_d3d11_hook()->get_device(); end_device != nullptr) {
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> end_context{};
            end_device->GetImmediateContext(&end_context);
            scenegrab::on_present_end(end_context.Get());
        }
    }

    if (ran_frame_loop) {
        m_last_frame_loop = now;
    } else if (now - m_last_frame_loop > std::chrono::milliseconds(200)) {
        // Nothing to show (starting up, engine hooks idle, no tracked pose yet): keep the OpenXR
        // session's frame loop alive and its clock fresh so pose prediction can start.
        m_openxr->run_empty_frame();
        m_last_frame_loop = now;
        ++m_empty_frames;
    }
}

// After every mod has looked at the frame, just before it goes to the desktop window: on right-eye
// frames, put the left-eye picture in the window so it does not flicker between the eyes. (The
// headset has already been sent its pictures.)
void VR::on_post_frame() {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> keep{};
    keep.Swap(m_window_keep);
    auto* picture = m_window_picture;
    m_window_picture = nullptr;
    if (picture == nullptr || framelog::capturing()) {
        return;
    }
    auto& hook = g_framework->get_d3d11_hook();
    auto device = hook->get_device();
    if (device == nullptr || hook->get_swap_chain() == nullptr) {
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer{};
    if (FAILED(hook->get_swap_chain()->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) || backbuffer == nullptr) {
        return;
    }
    if (picture == backbuffer.Get()) {
        return; // already what the window is about to show
    }
    D3D11_TEXTURE2D_DESC bd{}, pd{};
    backbuffer->GetDesc(&bd);
    picture->GetDesc(&pd);
    if (bd.Width != pd.Width || bd.Height != pd.Height || bd.Format != pd.Format || bd.SampleDesc.Count != pd.SampleDesc.Count) {
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
    device->GetImmediateContext(&context);
    context->CopyResource(backbuffer.Get(), picture);
}

void VR::on_post_present() {
}

void VR::on_device_reset() {
    if (m_openxr != nullptr) {
        m_openxr->destroy_swapchains();
    }
    postfx::reset();
    m_left_tex.Reset();
    m_right_tex.Reset();
    m_menu_rtv.Reset();
    m_menu_tex.Reset();
    m_menu_fresh = false;
    m_menu_this_present = false;
    m_have_left = false;
    m_wants_swapchains = true;
    m_window_picture = nullptr;
    m_window_keep.Reset();
}

// ---------------------------------------------------------------------------
// UI + config
// ---------------------------------------------------------------------------
// The options menu (F11), laid out for someone playing the game, not working on the mod (3 Dec;
// Reported: "I'm mostly happy with the mod now and would prefer a finished menu"). The game's side
// owns the layout (EngineEntry::on_draw_ui) and calls the parts below inside its groups; without
// a game side that does, they are shown here one after the other.
void VR::on_draw_ui() {
    if (m_menu_by_game) {
        return;
    }
    if (!draw_menu_top()) {
        return;
    }
    if (ImGui::CollapsingHeader("Comfort and view")) {
        draw_comfort_settings();
    }
    if (ImGui::CollapsingHeader("Game menus and loading screens")) {
        draw_screen_settings();
    }
    if (ImGui::CollapsingHeader("Picture and speed")) {
        draw_picture_settings();
    }
    if (ImGui::CollapsingHeader("Advanced")) {
        draw_advanced_settings();
    }
    if (ImGui::CollapsingHeader("Debugging")) {
        draw_debugging();
        if (developer_tools()) {
            draw_developer_tools();
        }
    }
}

// Frame rates, averaged over about half a second (only while the menu is open).
void VR::update_menu_rates() {
    static auto     s_last_time = std::chrono::steady_clock::now();
    static uint32_t s_last_frames = 0;
    static uint64_t s_last_pairs = 0;
    static uint64_t s_last_wait_us = 0;

    const auto  now     = std::chrono::steady_clock::now();
    const float elapsed = std::chrono::duration<float>(now - s_last_time).count();
    if (elapsed < 0.5f) {
        return;
    }
    const uint32_t frames    = m_engine_frame_count;
    const uint64_t pairs     = m_submitted_pairs;
    m_menu_rates.fps         = (float)(frames - s_last_frames) / elapsed;
    m_menu_rates.pairs       = (float)(pairs - s_last_pairs) / elapsed;
    const uint64_t wait_us   = m_openxr != nullptr ? (uint64_t)m_openxr->wait_microseconds_total : 0;
    if (frames != s_last_frames) {
        const float frame_ms = 1000.0f * elapsed / (float)(frames - s_last_frames);
        const float wait_ms  = (float)(wait_us - s_last_wait_us) / 1000.0f / (float)(frames - s_last_frames);
        m_menu_rates.work_ms = std::max(0.0f, frame_ms - wait_ms);
    }
    s_last_wait_us   = wait_us;
    s_last_frames    = frames;
    s_last_pairs     = pairs;
    s_last_time      = now;
}

// The headline (which headset, what is being drawn, how fast), a line for anything that is wrong,
// and "Recenter view". False: VR is not running at all, there is nothing more to show.
bool VR::draw_menu_top() {
    if (m_openxr == nullptr && !m_sim_enabled) {
        ImGui::TextWrapped("VR is not running: the headset's software could not be reached. Start it, then start the game again.");
        if (m_null_runtime->error) {
            ImGui::TextWrapped("%s", m_null_runtime->error->c_str());
        }
        return false;
    }
    update_menu_rates();

    const bool        hooks = framelog::hooks_installed();
    const std::string name  = m_sim_enabled ? "Simulated headset" : (m_openxr->system_name.empty() ? "Headset" : m_openxr->system_name);
    // (With the simulated headset there is no headset's software: m_openxr may be null from here on.)
    const char*       state = (!m_sim_enabled && !m_openxr->session_ready) ? "waiting for the headset"
                              : scenetwin::two_eyes()                       ? "both eyes drawn"
                                                                            : "one eye drawn each frame";
    ImGui::TextWrapped("%s  |  %s  |  %.0f frames a second", name.c_str(), state, m_menu_rates.fps);

    // Only when something is wrong.
    if (m_null_runtime->error && !m_sim_enabled) {
        ImGui::TextWrapped("Last error: %s", m_null_runtime->error->c_str());
    }
    if (const std::string memory = scenetwin::memory_warning(); !memory.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.78f, 0.30f, 1.0f));
        ImGui::TextWrapped("%s", memory.c_str());
        ImGui::PopStyleColor();
    }
    if (!hooks) {
        ImGui::TextWrapped("Both eyes cannot be drawn every frame in this run: the mod's hooks into the game's drawing were not set up when the game "
                           "started (see vrframework.log).");
    } else if (m_openxr != nullptr && m_openxr->menu_quad_refused) {
        ImGui::TextWrapped("This menu is drawn into the game's picture: the headset's software refused it as a panel of its own (see vrframework.log).");
    }

    ImGui::Spacing();
    if (ImGui::Button("Recenter view")) {
        recenter_view();
    }
    ImGui::SameLine();
    m_recenter_key->draw("Recenter key");
    ImGui::SameLine();
    ImGui::TextDisabled("    Menu key: F11");
    ImGui::Spacing();
    return true;
}

// A dimmer line under a setting: what there is to say beyond its short name.
void VR::menu_note(const char* text) {
    ImGui::Indent();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
    ImGui::Unindent();
}

void VR::draw_comfort_settings() {
    m_positional_tracking->draw("Moving my head moves the camera (leaning, crouching)");
    m_world_scale->draw("World scale");
    menu_note("1 is the game's own scale.");
    m_eye_separation->draw("Distance between the eyes");
    menu_note("1 is your own. Less makes the picture flatter.");
}

void VR::draw_screen_settings() {
    m_screen_distance->draw("Screen distance (m)");
    menu_note("This menu stands at the same distance.");
    m_screen_width->draw("Screen width (m)");
}

void VR::draw_picture_settings() {
    m_native_picture->draw("Make the picture the size this headset asks for");
    if (!m_native_picture->value()) {
        menu_note(windowlab::sizing() ? "Off from the next time the game is started." : "The picture has the size of the game's window.");
    } else if (!windowlab::sizing()) {
        menu_note("Not in use yet: close the game and start it again.");
    } else if (m_native_w > 0) {
        char text[160]{};
        snprintf(text, sizeof(text), "In use: %u x %u. The game's window grows past the edge of the screen for it.", g_framework->get_rendertarget_width_d3d11(),
                 g_framework->get_rendertarget_height_d3d11());
        menu_note(text);
    } else {
        menu_note("In use: waiting for the headset to say what it asks for.");
    }
    m_fxaa->draw("Smooth jagged edges");
    menu_note("Use with the game's own anti-aliasing off.");
    if (framelog::hooks_installed() && m_two_eyes->value()) {
        m_speedups->draw("Speed-ups");
        const bool all = m_clouds_once->value() && m_fog_once->value() && m_shown_only->value() && m_trim_rows->value() && m_less_setup->value();
        menu_note(!m_speedups->value() ? "Off: the game runs much slower."
                  : all                ? "Faster. If something looks wrong, see \"Advanced\"."
                                       : "Some of them are switched off under \"Advanced\".");
    }
}

void VR::draw_advanced_settings() {
    m_horizontal_fov_scale->draw("Field of view scale, across");
    m_vertical_fov_scale->draw("Field of view scale, up and down");
    if (framelog::hooks_installed()) {
        bool two_eyes = scenetwin::two_eyes();
        if (m_two_eyes->draw("Draw the world once for each eye, every game frame")) {
            two_eyes = m_two_eyes->value();
            m_two_eyes_applied = true; // from here on the box decides
            scenetwin::set_two_eyes(two_eyes);
        }
        if (const auto state = scenetwin::two_eyes_text(); state.rfind("NOT WORKING", 0) == 0) {
            menu_note(state.c_str()); // it cannot be done on this PC, and why
        } else {
            menu_note(m_two_eyes->value() && !two_eyes ? "It switches itself on shortly after the headset comes into use."
                                                        : "Untick for the older way: one eye each game frame.");
        }
        if (m_two_eyes->value()) {
            ImGui::TextUnformatted("The speed-ups, one by one");
            menu_note(m_speedups->value() ? "Best left on. If something looks wrong, untick one at a time to find which does it."
                                          : "All off: \"Speed-ups\" is unticked under \"Picture and speed\".");
            ImGui::Indent();
            ImGui::BeginDisabled(!m_speedups->value());
            m_clouds_once->draw("Work out the clouds once for both eyes");
            m_fog_once->draw("Work out the fog once for both eyes");
            m_shown_only->draw("Leave out the sides each eye is not shown");
            m_trim_rows->draw("Leave out the top neither eye is shown");
            menu_note("The top of the view gets slightly darker. Changes the height of the game's window.");
            m_less_setup->draw("Less repeated setting-up for the second eye");
            m_leave_corners->draw("Leave out the corners your lenses hide");
            menu_note(m_openxr != nullptr && m_openxr->ready() && m_openxr->hidden_area_version.load() == 0
                          ? "Does nothing here: this headset does not say which parts its lenses hide."
                          : "The corners are black in the game's window and in saved pictures.");
            ImGui::EndDisabled();
            ImGui::Unindent();
        }
    } else {
        menu_note("Both eyes cannot be drawn every game frame: the mod could not get at the game's drawing when the game started (see vrframework.log). "
                  "One eye is drawn each game frame instead.");
    }
}

// "Save both eyes' pictures", and the tick that brings the developer's tools into view.
void VR::draw_debugging() {
    if (framelog::hooks_installed() && scenetwin::enabled()) {
        if (ImGui::Button("Save both eyes' pictures")) {
            scenetwin::request_compare();
        }
        if (const auto compare = scenetwin::compare_short(); !compare.empty()) {
            menu_note(compare.c_str());
        }
    } else {
        menu_note("Both eyes' pictures can be saved here while both eyes are drawn.");
    }
    menu_note("Problems are written to vrframework.log in the game's folder.");
    m_developer_tools->draw("Show the developer's tools");
    menu_note("For working on the mod itself.");
}

// Everything that is only for study, or belongs to a test that is over. New experiments go here.
void VR::draw_developer_tools() {
    const bool hooks = framelog::hooks_installed();
    ImGui::SeparatorText("The developer's tools");
    ImGui::Text("Game: %.0f fps  |  Eye pairs sent to the headset: %.0f per second", m_menu_rates.fps, m_menu_rates.pairs);
    ImGui::Text("Game's own work per frame: %.1f ms", m_menu_rates.work_ms);
    if (hooks) {
        ImGui::TextWrapped("%s", scenetwin::speedups_measured().c_str());
    }
    if (menu_panel_usable()) {
        ImGui::TextWrapped("This menu: a panel of its own, standing still in the room %.1f m away.", m_screen_distance->value());
    } else if (!m_menu_panel->value()) {
        ImGui::TextWrapped("This menu: drawn into the game's picture (the panel is switched off in vr_config.txt, VR_MenuPanel).");
    } else {
        ImGui::TextWrapped("This menu: drawn into the game's picture just now (a panel of its own only while both eyes are drawn in the headset).");
    }
    if (m_openxr != nullptr) {
        ImGui::Text("VR Runtime: OpenXR (session %s)", m_openxr->session_ready ? "running" : "not started");
        ImGui::Text("Headset recommends %u x %u per eye", m_openxr->get_width(), m_openxr->get_height());
    }
    if (hooks) {
        ImGui::TextWrapped("%s", scenetwin::two_eyes_text().c_str());
        if (scenetwin::two_eyes()) {
            m_fixed_main_eye->draw("Keep the game's own picture in the left eye and the added one in the right (close one eye to compare them)");
            m_window_right_eye->draw("Show the right eye's picture in the desktop window (instead of the left eye's)");
            m_native_width->draw("Draw the scene only as wide as the headset can show (faster; the game stretches it back to the window's width; "
                                 "does nothing while the picture is as large as the headset asks for)");
        }
        m_find_freeze->draw("Find the freeze: wait for the graphics card after every batch of drawing, so the log can name the batch and the step it "
                            "stops in (much slower and jerky; for that test only; remembered between runs)");
    }
    if (m_openxr != nullptr && m_openxr->has_swapchains()) {
        ImGui::Text("Eye image: %d x %d (game backbuffer)", m_openxr->swapchain_storage[0].width, m_openxr->swapchain_storage[0].height);
        // The picture has the size of the game's window, whatever that is. What it would be at
        // the headset's own sharpness: the headset's suggested rows and columns are for one
        // eye's own field of view; the picture covers a wider, symmetric one.
        if (const auto slot = m_openxr->get_slot(m_openxr->latest_pair); slot != nullptr && slot->half_w > 0.0f && slot->half_h > 0.0f) {
            const auto& f = slot->stage_views[0].fov;
            const float across = std::tan(f.angleRight) - std::tan(f.angleLeft);
            const float down = std::tan(f.angleUp) - std::tan(f.angleDown);
            if (across > 0.1f && down > 0.1f) {
                const int w = (int)std::lround(2.0f * slot->half_w * (float)m_openxr->get_width() / across);
                const int h = (int)std::lround(2.0f * slot->half_h * (float)m_openxr->get_height() / down);
                ImGui::TextWrapped("The game's window sets that size. At the headset's own sharpness it would be %d x %d: a wider or taller window costs speed "
                                   "for extra sharpness, a smaller one gains speed.",
                                   w, h);
            }
        }
    }
    ImGui::Text("Eye pairs submitted: %llu, dropped: %llu, idle frames: %llu, flat frames: %llu", (unsigned long long)m_submitted_pairs,
                (unsigned long long)m_dropped_pairs, (unsigned long long)m_empty_frames, (unsigned long long)m_flat_frames);
    if (framelog::available()) {
        if (ImGui::Button("Record the drawing steps of two frames (starts shortly after this menu closes)")) {
            framelog::arm();
        }
        ImGui::TextWrapped("Drawing steps: %s", framelog::status().c_str());
    }
    if (hooks) {
        if (ImGui::Button("Save the game's working pictures of 4 frames (large files; starts shortly after this menu closes)")) {
            scenegrab::arm(4);
        }
        ImGui::TextWrapped("Working pictures: %s", scenegrab::status().c_str());
        bool timing = scenegrab::timing();
        if (ImGui::Checkbox("Measure where the graphics card's time goes (also written to the log every few seconds)", &timing)) {
            scenegrab::set_timing(timing);
        }
        if (timing) {
            ImGui::TextWrapped("%s", scenegrab::timing_text().c_str());
        }
        if (ImGui::TreeNode("The parts of drawing the world once for each eye, one by one")) {
            ImGui::TextWrapped("The box under \"Advanced\" ticks what it needs among these.");
            bool twice = scenetwin::enabled();
            if (ImGui::Checkbox("Draw everything after the solid world a second time (same camera; a test of the machinery)", &twice)) {
                scenetwin::set_enabled(twice);
            }
            bool selective = scenetwin::selective();
            if (ImGui::Checkbox("...only the steps that have to do with the view (untick BEFORE switching the test on to repeat every step)", &selective)) {
                scenetwin::set_selective(selective);
            }
            bool other_eye = scenetwin::camera();
            if (ImGui::Checkbox("Give the second copy the other eye's camera", &other_eye)) {
                scenetwin::set_camera(other_eye);
            }
            bool stereo = scenetwin::stereo();
            if (ImGui::Checkbox("...and show the two copies as the two eyes (the solid world is then drawn once for each eye too)", &stereo)) {
                scenetwin::set_stereo(stereo);
            }
            bool show = scenetwin::show_twin();
            if (ImGui::Checkbox("Show the second copy in place of the first", &show)) {
                scenetwin::set_show_twin(show);
            }
            if (ImGui::Button("Write down which shaders and constants the second copy uses (a few frames)")) {
                scenetwin::request_uses();
            }
            ImGui::TextWrapped("Shaders and constants: %s", scenetwin::uses_status().c_str());
            if (twice) {
                ImGui::TextWrapped("%s", scenetwin::status().c_str());
            }
            ImGui::TreePop();
        }
    } else {
        ImGui::TextWrapped("Saving the game's working pictures and measuring the graphics card's time need the mod's hooks into the game's drawing, "
                           "which were not set up when the game started.");
    }
}

void VR::on_config_load(const utility::Config& cfg, bool set_defaults) {
    for (IModValue& option : m_options) {
        option.config_load(cfg, set_defaults);
    }
}

void VR::on_config_save(utility::Config& cfg) {
    for (IModValue& option : m_options) {
        option.config_save(cfg);
    }
}
