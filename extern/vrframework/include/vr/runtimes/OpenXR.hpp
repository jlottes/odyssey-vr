#pragma once

// OpenXR runtime, D3D11 edition. Session lifecycle + per-eye swapchains + pose/projection.
// Derived from praydog/REFramework src/mods/vr/runtimes/OpenXR.cpp (MIT) via the
// elliotttate/vrframework scaffold (MIT), restructured for alternate-frame rendering (AFR):
//
//   * GAME THREAD, start of each left/right eye pair: locate_pair() predicts the head pose for
//     that pair (no xrWaitFrame here) and stores it in a small ring of PairSlots keyed by pair
//     index. The camera hooks render both eyes of the pair from that one pose.
//   * RENDER/PRESENT THREAD, once both eye images of a pair exist: submit_pair() runs the whole
//     xrWaitFrame -> xrBeginFrame -> copy -> xrEndFrame sequence in one go, submitting the images
//     with the SAME poses they were rendered from (the compositor reprojects to the display pose).
//
//   Keeping wait/begin/end together on one thread means the OpenXR frame loop can never get out
//   of order: a dropped or duplicated game frame just drops one pair instead of deadlocking
//   xrWaitFrame (which blocks until the previous frame's xrBeginFrame).
//
//   * Both eyes render with ONE symmetric frustum (the union of the two eye frusta, optionally
//     scaled), exposed as frustums[0] (and [1]). Each eye is SUBMITTED with the runtime's own
//     (asymmetric) fov and the sub-rectangle of the image that fov corresponds to, like UEVR does:
//     runtimes can't be relied on to honor an app-chosen fov.

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "vr/runtimes/OpenXRDispatch.hpp"
#include "vr/VRRuntime.hpp"

namespace runtimes {
struct OpenXR final : public VRRuntime {
    struct Swapchain {
        XrSwapchain handle{ XR_NULL_HANDLE };
        int32_t width{};
        int32_t height{};
        std::vector<XrSwapchainImageD3D11KHR> images{};
    };

    struct PairSlot {
        uint32_t pair{ 0xFFFFFFFF };          // which pair index this slot currently holds
        bool valid{ false };
        XrSpaceLocation hmd{ XR_TYPE_SPACE_LOCATION };     // view space in stage space
        std::array<XrView, 2> stage_views{ { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } } };
        std::array<Matrix4x4f, 2> eyes{};     // eye-to-head
        // What each eye's frame of this pair was rendered with (tangents: left, right, top, bottom).
        std::array<std::array<float, 4>, 2> render_frustum{};
        float half_w{ 0.0f };                 // symmetric frustum (tangents) covering both eyes
        float half_h{ 0.0f };
    };

    OpenXR() = default;
    ~OpenXR() override { destroy(); }

    VRRuntime::Type type() const override { return VRRuntime::Type::OPENXR; }
    std::string_view name() const override { return "OpenXR"; }
    bool ready() const override { return VRRuntime::ready() && this->session_ready; }

    VRRuntime::Error consume_events(std::function<void(void*)> callback) override;
    uint32_t get_width() const override;
    uint32_t get_height() const override;
    void destroy() override;

    // --- lifecycle ------------------------------------------------------------
    std::optional<std::string> initialize(ID3D11Device* device);

    // Game thread, start of an eye pair. Needs a time anchor from at least one completed frame
    // (see run_empty_frame); returns false until then.
    bool locate_pair(uint32_t pair);
    const PairSlot* get_slot(uint32_t pair) const;
    bool has_time_anchor() const { return this->anchor_valid; }

    // Render/present thread. Each does a complete wait -> begin -> end.
    bool submit_pair(const PairSlot& slot, ID3D11DeviceContext* context, ID3D11Texture2D* left, ID3D11Texture2D* right);
    // The HUD as a panel of its own, standing still in the room, laid over the eyes' pictures by the
    // headset's own software (so it does not move or tilt with the head at all). `image` is a
    // picture of the swapchains' size with premultiplied alpha; `rect` the part of it to show.
    // Set before submit_pair; nullptr: no panel.
    struct HudQuad {
        ID3D11Texture2D* image{ nullptr };
        XrPosef pose{};
        XrExtent2Df size{};
        XrRect2Di rect{};
    };
    void set_hud_quad(const HudQuad* quad);
    bool hud_quad_possible() const { return hud_swapchain.handle != XR_NULL_HANDLE && !hud_quad_refused; }
    bool hud_quad_refused{ false }; // the headset's software refused a frame that had the panel: left out (see PanelRest)
    // A panel whose frame was refused is left out for a while and then tried again; after the
    // fourth refusal with no good stretch between them, for the rest of the run.
    struct PanelRest {
        int refusals{ 0 };
        int wait{ 0 };  // frames until it is tried again (0 with the panel refused: not any more)
        int good{ 0 };  // frames in a row taken with the panel in them
    };
    PanelRest hud_rest{}, menu_rest{};
    void panel_refused(bool& refused, PanelRest& rest, const char* what);
    void panel_frame(bool& refused, PanelRest& rest, bool shown, const char* what);
    bool hidden_area_known{ false }; // the headset's software can say what the lenses hide (XR_KHR_visibility_mask)
    void read_hidden_area();
    int hidden_area_tries{ 0 }; // (-1: read, or given up)
    // What the lenses hide of each eye's picture: triangles, two numbers (tangents: right, up) a point.
    // `hidden_area_version` grows whenever it changes (0: nothing known).
    std::mutex hidden_area_mtx{};
    std::vector<float> hidden_area[2]{};
    std::atomic<uint32_t> hidden_area_version{ 0 };
    std::string system_name{};      // what the headset's software calls the headset ("Meta Quest 3", "Oculus Rift CV1")
    uint64_t hud_quads_shown{ 0 };
    // The mod's own options menu as a second panel, laid over everything else (2 Dec). The same
    // kind of picture as the HUD's: the swapchains' size, premultiplied alpha. Set before
    // submit_pair or submit_quad; nullptr: no panel.
    void set_menu_quad(const HudQuad* quad);
    bool menu_quad_possible() const { return menu_swapchain.handle != XR_NULL_HANDLE && !menu_quad_refused; }
    bool menu_quad_refused{ false }; // the headset's software refused a frame that had it: left out (see PanelRest)
    uint64_t menu_quads_shown{ 0 };
    // With the frame begun: the menu's picture copied for the headset and its layer filled in (false: no panel this frame).
    bool add_menu_layer(ID3D11DeviceContext* context, XrCompositionLayerQuad& out);
    bool run_empty_frame();
    // A flat, world-anchored screen (quad layer) showing `rect` of `image` to both eyes.
    bool submit_quad(ID3D11DeviceContext* context, ID3D11Texture2D* image, const XrPosef& pose, float width_m, const XrRect2Di& rect);

    std::optional<std::string> create_swapchains(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT backbuffer_format);
    void destroy_swapchains();
    bool has_swapchains() const { return !this->swapchains.empty(); }

    std::string get_result_string(XrResult result) const;
    std::string get_structure_string(XrStructureType type) const;

public:
    std::atomic<bool> session_ready{ false };
    std::recursive_mutex sync_mtx{};   // session events, frame loop, swapchains (present thread)
    std::mutex locate_mtx{};           // pose location (game thread); taken before sync_mtx on destroy

    XrInstance instance{ XR_NULL_HANDLE };
    XrSession session{ XR_NULL_HANDLE };
    XrSpace stage_space{ XR_NULL_HANDLE };
    XrSpace view_space{ XR_NULL_HANDLE };
    XrSystemId system{ XR_NULL_SYSTEM_ID };
    XrViewConfigurationType view_config{ XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO };
    XrSessionState session_state{ XR_SESSION_STATE_UNKNOWN };

    std::vector<XrViewConfigurationView> view_configs{};
    std::array<Swapchain, 2> swapchain_storage{};
    Swapchain hud_swapchain{};
    std::optional<HudQuad> hud_quad{};
    Swapchain menu_swapchain{};
    std::optional<HudQuad> menu_quad{};
    std::vector<Swapchain*> swapchains{};
    DXGI_FORMAT swapchain_format{ DXGI_FORMAT_UNKNOWN };

    std::array<PairSlot, 4> slots{};
    std::atomic<uint32_t> latest_pair{ 0xFFFFFFFF };

    // Frustum scale settings (written by the VR mod before locate_pair).
    std::atomic<float> horizontal_fov_scale{ 1.0f };
    std::atomic<float> vertical_fov_scale{ 1.0f };
    std::atomic<bool> frustum_ready{ false };
    // The frustum both eyes are drawn with reaches only as far up and down as the eyes' own fields
    // of view do (they are the same for both eyes), instead of equally far both ways. On the Rift
    // CV1 the eyes see 0.880 up and 1.104 down: the symmetric picture's top tenth is never shown.
    // Across it stays symmetric, so both eyes still share one projection.
    std::atomic<bool> trim_rows{ false };
    std::atomic<bool> fxaa{ false };   // edge-smoothing pass on each eye image
    std::atomic<uint64_t> wait_microseconds_total{ 0 };
    std::array<std::array<float, 4>, 2> render_frustums{};
    float render_half_w{ 0.0f };       // symmetric render frustum half-extents (tangents); game thread
    float render_half_h{ 0.0f };

    // Time anchor: (QPC ticks, predicted display time) captured at the last xrWaitFrame, so the
    // game thread can predict a display time without calling xrWaitFrame itself.
    std::mutex anchor_mtx{};
    std::atomic<bool> anchor_valid{ false };
    int64_t anchor_qpc{ 0 };
    XrTime anchor_display_time{ 0 };
    XrDuration anchor_period{ 0 };

    XrGraphicsBindingD3D11KHR graphics_binding{ XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };

private:
    bool wait_and_begin(XrFrameState& frame_state);
    void update_frustum(const std::array<XrView, 2>& views);
    XrTime predict_display_time();
};
} // namespace runtimes
