// OpenXR runtime, D3D11 + AFR edition. See OpenXR.hpp for the design notes.
// Derived from praydog/REFramework (MIT) and the elliotttate/vrframework scaffold (MIT).

#include "vr/PostFx.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

#include <spdlog/spdlog.h>

#include "vr/runtimes/OpenXR.hpp"
#include "hooks/SceneTwin.hpp"

namespace runtimes {

namespace {
Matrix4x4f pose_to_matrix(const XrPosef& pose) {
    Matrix4x4f m{ *(const glm::quat*)&pose.orientation };
    m[3] = Vector4f{ *(const Vector3f*)&pose.position, 1.0f };
    return m;
}

// The sRGB-typed sibling of a backbuffer format, so the compositor decodes gamma correctly.
std::vector<DXGI_FORMAT> preferred_formats(DXGI_FORMAT backbuffer) {
    switch (backbuffer) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM };
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return { DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM };
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return { DXGI_FORMAT_R10G10B10A2_UNORM };
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return { DXGI_FORMAT_R16G16B16A16_FLOAT };
    default:
        return { backbuffer };
    }
}
} // namespace

// ---------------------------------------------------------------------------
// initialize
// ---------------------------------------------------------------------------
std::optional<std::string> OpenXR::initialize(ID3D11Device* device) {
    spdlog::info("[VR] Initializing OpenXR (D3D11)");

    if (!xrd::load_loader()) {
        this->dll_missing = true;
        this->error = "Could not load openxr_loader.dll (it should be next to dxgi.dll in the game folder)";
        spdlog::error("[VR] {}", *this->error);
        return this->error;
    }

    XrResult result{ XR_SUCCESS };

    if (this->instance == XR_NULL_HANDLE) {
        const char* extensions[] = { XR_KHR_D3D11_ENABLE_EXTENSION_NAME, XR_KHR_VISIBILITY_MASK_EXTENSION_NAME };

        XrInstanceCreateInfo info{ XR_TYPE_INSTANCE_CREATE_INFO };
        info.enabledExtensionCount = 2; // (the second only tells the log what the lenses hide: done without where it is not known)
        info.enabledExtensionNames = extensions;
        std::snprintf(info.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "anvilengine2vr");
        std::snprintf(info.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "vrframework");
        info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);

        result = xrCreateInstance(&info, &this->instance);
        this->hidden_area_known = result == XR_SUCCESS;
        if (result == XR_ERROR_EXTENSION_NOT_PRESENT) {
            info.enabledExtensionCount = 1;
            result = xrCreateInstance(&info, &this->instance);
        }
        if (result != XR_SUCCESS) {
            this->error = "Could not create OpenXR instance: " + std::to_string((int32_t)result);
            spdlog::error("[VR] {}", *this->error);
            return this->error;
        }

        if (!xrd::load_instance_fns(this->instance)) {
            this->error = "Could not resolve OpenXR entry points";
            spdlog::error("[VR] {}", *this->error);
            return this->error;
        }
    }

    if (this->system == XR_NULL_SYSTEM_ID) {
        XrSystemGetInfo info{ XR_TYPE_SYSTEM_GET_INFO };
        info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        result = xrGetSystem(this->instance, &info, &this->system);
        if (result != XR_SUCCESS) {
            this->error = "Could not find a headset (xrGetSystem): " + get_result_string(result);
            spdlog::error("[VR] {}", *this->error);
            return this->error;
        }
    }

    PFN_xrGetD3D11GraphicsRequirementsKHR get_requirements = nullptr;
    xrGetInstanceProcAddr(this->instance, "xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction*)&get_requirements);
    if (get_requirements == nullptr) {
        this->error = "Runtime lacks xrGetD3D11GraphicsRequirementsKHR";
        spdlog::error("[VR] {}", *this->error);
        return this->error;
    }

    XrGraphicsRequirementsD3D11KHR requirements{ XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
    result = get_requirements(this->instance, this->system, &requirements);
    if (result != XR_SUCCESS) {
        this->error = "xrGetD3D11GraphicsRequirementsKHR failed: " + get_result_string(result);
        spdlog::error("[VR] {}", *this->error);
        return this->error;
    }

    this->graphics_binding = { XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
    this->graphics_binding.device = device;

    XrSessionCreateInfo session_info{ XR_TYPE_SESSION_CREATE_INFO };
    session_info.next = &this->graphics_binding;
    session_info.systemId = this->system;

    result = xrCreateSession(this->instance, &session_info, &this->session);
    if (result != XR_SUCCESS) {
        this->error = "Could not create OpenXR session: " + get_result_string(result);
        spdlog::error("[VR] {}", *this->error);
        return this->error;
    }

    XrReferenceSpaceCreateInfo space_info{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    space_info.poseInReferenceSpace.orientation.w = 1.0f;

    space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    result = xrCreateReferenceSpace(this->session, &space_info, &this->stage_space);
    if (result != XR_SUCCESS) {
        this->error = "Could not create LOCAL space: " + get_result_string(result);
        return this->error;
    }

    space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    result = xrCreateReferenceSpace(this->session, &space_info, &this->view_space);
    if (result != XR_SUCCESS) {
        this->error = "Could not create VIEW space: " + get_result_string(result);
        return this->error;
    }

    XrSystemProperties props{ XR_TYPE_SYSTEM_PROPERTIES };
    if (xrGetSystemProperties(this->instance, this->system, &props) == XR_SUCCESS) {
        spdlog::info("[VR] OpenXR system: {} (vendor {})", props.systemName, props.vendorId);
        this->system_name = props.systemName;
    }

    uint32_t view_count{};
    xrEnumerateViewConfigurationViews(this->instance, this->system, this->view_config, 0, &view_count, nullptr);
    this->view_configs.assign(view_count, { XR_TYPE_VIEW_CONFIGURATION_VIEW });
    xrEnumerateViewConfigurationViews(this->instance, this->system, this->view_config, view_count, &view_count, this->view_configs.data());

    if (this->view_configs.size() < 2) {
        this->error = "Runtime reported fewer than 2 views";
        return this->error;
    }

    this->loaded = true;
    spdlog::info("[VR] OpenXR initialized; recommended {}x{} per eye", get_width(), get_height());
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// what the lenses hide of each eye's picture (for the log, and for VR_LeaveOutCorners)
// ---------------------------------------------------------------------------
void OpenXR::read_hidden_area() {
    int& s_tries = this->hidden_area_tries;
    if (s_tries < 0 || s_tries++ % 300 != 0) { // (some give nothing until the session has run a while)
        return;
    }
    PFN_xrGetVisibilityMaskKHR get_mask = nullptr;
    if (this->hidden_area_known) {
        xrGetInstanceProcAddr(this->instance, "xrGetVisibilityMaskKHR", (PFN_xrVoidFunction*)&get_mask);
    }
    if (get_mask == nullptr) {
        spdlog::info("[VR] what the lenses hide: this headset's software cannot say (no XR_KHR_visibility_mask)");
        s_tries = -1;
        return;
    }
    const auto area = [&](uint32_t eye, XrVisibilityMaskTypeKHR type, uint32_t& triangles, std::vector<float>* points = nullptr) {
        triangles = 0;
        XrVisibilityMaskKHR mask{ XR_TYPE_VISIBILITY_MASK_KHR };
        if (get_mask(this->session, this->view_config, eye, type, &mask) != XR_SUCCESS || mask.vertexCountOutput == 0 || mask.indexCountOutput < 3) {
            return 0.0;
        }
        std::vector<XrVector2f> v(mask.vertexCountOutput);
        std::vector<uint32_t> n(mask.indexCountOutput);
        mask.vertexCapacityInput = (uint32_t)v.size();
        mask.indexCapacityInput = (uint32_t)n.size();
        mask.vertices = v.data();
        mask.indices = n.data();
        if (get_mask(this->session, this->view_config, eye, type, &mask) != XR_SUCCESS) {
            return 0.0;
        }
        double sum = 0.0;
        for (size_t i = 0; i + 2 < n.size(); i += 3) {
            if (n[i] < v.size() && n[i + 1] < v.size() && n[i + 2] < v.size()) {
                const auto &a = v[n[i]], &b = v[n[i + 1]], &c = v[n[i + 2]];
                sum += 0.5 * std::abs((double)(b.x - a.x) * (c.y - a.y) - (double)(c.x - a.x) * (b.y - a.y));
                ++triangles;
                if (points != nullptr) {
                    points->insert(points->end(), { a.x, a.y, b.x, b.y, c.x, c.y });
                }
            }
        }
        return sum;
    };
    bool any = false;
    std::vector<float> points[2]{};
    for (uint32_t eye = 0; eye < 2; ++eye) {
        uint32_t hidden_count = 0, seen_count = 0;
        const double hidden = area(eye, XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR, hidden_count, &points[eye]);
        const double seen = area(eye, XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR, seen_count);
        if (hidden_count == 0 && seen_count == 0) {
            continue;
        }
        any = true;
        spdlog::info("[VR] what the lenses hide of the {} eye's picture: {:.1f}% (hidden {:.3f} in {} triangles, seen {:.3f} in {})", eye == 0 ? "left" : "right",
                     seen > 0.0 ? 100.0 * hidden / (hidden + seen) : 0.0, hidden, hidden_count, seen, seen_count);
        // (The shape itself, for the simulated headset and for whoever looks into a fault at an edge.)
        std::string shape{};
        for (size_t i = 0; i + 1 < points[eye].size() && shape.size() < 6000; i += 2) {
            char text[32]{};
            snprintf(text, sizeof(text), "%s%.3f,%.3f", i == 0 ? "" : (i % 6 == 0 ? "; " : " "), points[eye][i], points[eye][i + 1]);
            shape += text;
        }
        spdlog::info("[VR] the {} eye's hidden triangles (tangents, right and up): {}", eye == 0 ? "left" : "right", shape);
    }
    if (any) {
        s_tries = -1;
        if (!points[0].empty() && !points[1].empty()) {
            std::scoped_lock _{ this->hidden_area_mtx };
            this->hidden_area[0] = std::move(points[0]);
            this->hidden_area[1] = std::move(points[1]);
            this->hidden_area_version.fetch_add(1);
        }
    } else if (s_tries == 1 || s_tries > 3000) {
        spdlog::info("[VR] what the lenses hide: the headset's software gives no shape for it{}", s_tries > 3000 ? "" : " yet");
        if (s_tries > 3000) {
            s_tries = -1;
        }
    }
}

// ---------------------------------------------------------------------------
// events
// ---------------------------------------------------------------------------
VRRuntime::Error OpenXR::consume_events(std::function<void(void*)> callback) {
    std::scoped_lock _{ sync_mtx };

    if (this->instance == XR_NULL_HANDLE) {
        return VRRuntime::Error::SUCCESS;
    }

    XrEventDataBuffer edb{ XR_TYPE_EVENT_DATA_BUFFER };
    while (xrPollEvent(this->instance, &edb) == XR_SUCCESS) {
        if (callback) {
            callback(&edb);
        }

        if (edb.type == XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR) {
            this->hidden_area_tries = 0; // what the lenses hide has changed: read it again
        }
        if (edb.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto ev = (XrEventDataSessionStateChanged*)&edb;
            this->session_state = ev->state;
            spdlog::info("[VR] Session state -> {}", (int)ev->state);

            if (ev->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo begin_info{ XR_TYPE_SESSION_BEGIN_INFO };
                begin_info.primaryViewConfigurationType = this->view_config;
                const auto r = xrBeginSession(this->session, &begin_info);
                if (r == XR_SUCCESS) {
                    for (auto& sl : this->slots) sl.valid = false;
                    this->anchor_valid = false;
                    this->session_ready = true;
                    spdlog::info("[VR] Session began");
                } else {
                    spdlog::error("[VR] xrBeginSession failed: {}", get_result_string(r));
                }
            } else if (ev->state == XR_SESSION_STATE_STOPPING) {
                if (this->session_ready) {
                    xrEndSession(this->session);
                }
                this->session_ready = false;
                this->anchor_valid = false;
                for (auto& s : this->slots) s.valid = false;
            } else if (ev->state == XR_SESSION_STATE_LOSS_PENDING || ev->state == XR_SESSION_STATE_EXITING) {
                this->wants_reinitialize = true;
                this->session_ready = false;
            }
        } else if (edb.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            this->wants_reset_origin = true;
        }

        edb = { XR_TYPE_EVENT_DATA_BUFFER };
    }

    return VRRuntime::Error::SUCCESS;
}

// ---------------------------------------------------------------------------
// pose prediction (game thread)
// ---------------------------------------------------------------------------
namespace {
int64_t qpc_now() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

int64_t qpc_to_ns(int64_t ticks) {
    static const int64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return (ticks / freq) * 1000000000ll + ((ticks % freq) * 1000000000ll) / freq;
}

bool is_fatal(XrResult r) {
    return r == XR_ERROR_RUNTIME_FAILURE || r == XR_ERROR_SESSION_LOST || r == XR_ERROR_INSTANCE_LOST;
}

// Log the first few occurrences of a recurring error, then go quiet.
bool should_log(int& counter, int limit = 5) {
    return counter++ < limit;
}
} // namespace

XrTime OpenXR::predict_display_time() {
    std::scoped_lock _{ anchor_mtx };
    const auto elapsed = qpc_to_ns(qpc_now() - this->anchor_qpc);
    // When the anchor was captured, anchor_display_time was "the next frame to reach the display".
    // A pair located now reaches the display about that far ahead of now, plus roughly one more
    // period because the pair's second eye is rendered a game frame later.
    return this->anchor_display_time + elapsed + this->anchor_period;
}

bool OpenXR::locate_pair(uint32_t pair) {
    std::scoped_lock _{ locate_mtx };

    if (!this->ready() || !this->anchor_valid) {
        return false;
    }

    auto& slot = this->slots[pair % this->slots.size()];
    slot.valid = false;
    slot.pair = pair;

    const auto t = predict_display_time();
    static int s_errors = 0;

    // Eye-to-head transforms (VIEW space) and the fov the runtime wants.
    std::array<XrView, 2> views{ { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } } };
    XrViewState view_state{ XR_TYPE_VIEW_STATE };
    XrViewLocateInfo locate{ XR_TYPE_VIEW_LOCATE_INFO };
    locate.viewConfigurationType = this->view_config;
    locate.displayTime = t;
    locate.space = this->view_space;
    uint32_t count{};
    auto result = xrLocateViews(this->session, &locate, &view_state, 2, &count, views.data());
    if (result != XR_SUCCESS) {
        if (should_log(s_errors)) spdlog::error("[VR] xrLocateViews(view) failed: {}", get_result_string(result));
        return false;
    }

    // Eye poses in stage space: what the projection layer is submitted with.
    XrViewState stage_state{ XR_TYPE_VIEW_STATE };
    locate.space = this->stage_space;
    result = xrLocateViews(this->session, &locate, &stage_state, 2, &count, slot.stage_views.data());
    if (result != XR_SUCCESS) {
        if (should_log(s_errors)) spdlog::error("[VR] xrLocateViews(stage) failed: {}", get_result_string(result));
        return false;
    }

    slot.hmd = { XR_TYPE_SPACE_LOCATION };
    result = xrLocateSpace(this->view_space, this->stage_space, t, &slot.hmd);
    if (result != XR_SUCCESS) {
        if (should_log(s_errors)) spdlog::error("[VR] xrLocateSpace failed: {}", get_result_string(result));
        return false;
    }

    // No usable orientation (headset not tracked yet): don't render from a garbage pose.
    const bool hmd_valid = (slot.hmd.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
    const bool views_valid = (stage_state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0;
    if (!hmd_valid || !views_valid) {
        return false;
    }

    for (int i = 0; i < 2; ++i) {
        slot.eyes[i] = pose_to_matrix(views[i].pose);
    }

    {
        std::unique_lock __{ this->eyes_mtx };
        this->eyes = slot.eyes;
    }

    read_hidden_area();
    update_frustum(views);
    slot.render_frustum = this->render_frustums;
    slot.half_w = this->render_half_w;
    slot.half_h = this->render_half_h;

    this->got_first_poses = true;
    this->got_first_valid_poses = true;
    slot.valid = true;
    this->latest_pair = pair;
    return true;
}

const OpenXR::PairSlot* OpenXR::get_slot(uint32_t pair) const {
    const auto& slot = this->slots[pair % this->slots.size()];
    if (slot.valid && slot.pair == pair) {
        return &slot;
    }
    return nullptr;
}

void OpenXR::update_frustum(const std::array<XrView, 2>& views) {
    std::array<std::array<float, 4>, 2> tan{};
    for (int i = 0; i < 2; ++i) {
        const auto& f = views[i].fov;
        tan[i] = { std::tan(f.angleLeft), std::tan(f.angleRight), std::tan(f.angleUp), std::tan(f.angleDown) };
    }

    // Symmetric union of both eyes' frusta: one projection that covers either eye.
    const float half_w = std::max({ -tan[0][0], tan[0][1], -tan[1][0], tan[1][1] }) * this->horizontal_fov_scale.load();
    const float half_h = std::max({ tan[0][2], -tan[0][3], tan[1][2], -tan[1][3] }) * this->vertical_fov_scale.load();

    if (!(half_w > 0.05f) || !(half_h > 0.05f)) {
        return; // runtime gave us a degenerate fov; keep the previous frustum
    }

    std::unique_lock _{ this->eyes_mtx };

    const std::array<float, 4> frustum{ -half_w, half_w, half_h, -half_h };

    // Both eyes are drawn with one view that covers either eye.
    std::array<float, 4> shared = frustum;
    if (this->trim_rows) {
        const float vs = this->vertical_fov_scale.load();
        const float top = std::max(tan[0][2], tan[1][2]) * vs, bottom = std::min(tan[0][3], tan[1][3]) * vs;
        if (top - bottom > 0.1f && top <= half_h + 1.0e-4f && bottom >= -half_h - 1.0e-4f) {
            shared = { -half_w, half_w, top, bottom };
        }
    }
    this->render_frustums[0] = shared;
    this->render_frustums[1] = shared;

    // frustums[0]: what the frame being rendered now uses (the pair starts with the left eye; the
    // VR mod switches it for the right-eye frame). frustums[1]: always the symmetric one.
    this->frustums[0] = this->render_frustums[0];
    this->frustums[1] = frustum;

    this->render_half_w = half_w;
    this->render_half_h = half_h;
    this->frustum_ready = true;
}

// ---------------------------------------------------------------------------
// frame submission (present thread): always a complete wait -> begin -> end
// ---------------------------------------------------------------------------
bool OpenXR::wait_and_begin(XrFrameState& frame_state) {
    static int s_errors = 0;

    XrFrameWaitInfo wait_info{ XR_TYPE_FRAME_WAIT_INFO };
    frame_state = { XR_TYPE_FRAME_STATE };
    // Time spent waiting for the headset's next refresh (shown in the menu, so the game's own
    // work per frame can be told apart from waiting).
    LARGE_INTEGER wait_start{};
    LARGE_INTEGER wait_end{};
    LARGE_INTEGER wait_freq{};
    QueryPerformanceCounter(&wait_start);
    scenetwin::where("the headset's xrWaitFrame (waiting for its next refresh)");
    auto result = xrWaitFrame(this->session, &wait_info, &frame_state);
    scenetwin::where("the headset's xrBeginFrame and the mod's work after it");
    QueryPerformanceCounter(&wait_end);
    QueryPerformanceFrequency(&wait_freq);
    if (wait_freq.QuadPart > 0) {
        this->wait_microseconds_total += (uint64_t)((wait_end.QuadPart - wait_start.QuadPart) * 1000000 / wait_freq.QuadPart);
    }
    if (result != XR_SUCCESS) {
        if (should_log(s_errors)) spdlog::error("[VR] xrWaitFrame failed: {}", get_result_string(result));
        if (is_fatal(result)) this->wants_reinitialize = true;
        return false;
    }
    this->got_first_sync = true;

    {
        std::scoped_lock _{ anchor_mtx };
        this->anchor_qpc = qpc_now();
        this->anchor_display_time = frame_state.predictedDisplayTime;
        this->anchor_period = frame_state.predictedDisplayPeriod;
    }
    this->anchor_valid = true;

    XrFrameBeginInfo begin_info{ XR_TYPE_FRAME_BEGIN_INFO };
    result = xrBeginFrame(this->session, &begin_info);
    if (result != XR_SUCCESS && result != XR_FRAME_DISCARDED) {
        if (should_log(s_errors)) spdlog::error("[VR] xrBeginFrame failed: {}", get_result_string(result));
        // A waited frame that was never begun would block the next xrWaitFrame forever, so don't
        // try to limp along: rebuild the session.
        this->wants_reinitialize = true;
        return false;
    }
    return true;
}

namespace {
bool copy_into(OpenXR::Swapchain& sc, ID3D11DeviceContext* context, ID3D11Texture2D* source, bool smooth_edges = false) {
    uint32_t index{};
    XrSwapchainImageAcquireInfo acquire{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    scenetwin::where("the headset's xrAcquireSwapchainImage (asking for a picture to copy into)");
    if (xrAcquireSwapchainImage(sc.handle, &acquire, &index) != XR_SUCCESS) {
        return false;
    }

    XrSwapchainImageWaitInfo wait{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wait.timeout = XR_INFINITE_DURATION;
    scenetwin::where("the headset's xrWaitSwapchainImage (waiting for that picture to be free)");
    const bool waited = xrWaitSwapchainImage(sc.handle, &wait) == XR_SUCCESS;
    scenetwin::where("copying a picture for the headset");

    if (waited && index < sc.images.size()) {
        // Optional edge-smoothing pass; falls back to a plain copy whenever it cannot run.
        if (!smooth_edges || !postfx::fxaa(context, source, sc.images[index].texture)) {
            context->CopyResource(sc.images[index].texture, source);
        }
    }

    XrSwapchainImageReleaseInfo release{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    xrReleaseSwapchainImage(sc.handle, &release);
    return waited;
}
} // namespace

bool OpenXR::submit_pair(const PairSlot& slot, ID3D11DeviceContext* context, ID3D11Texture2D* left, ID3D11Texture2D* right) {
    std::scoped_lock _{ sync_mtx };

    if (!this->ready() || this->swapchains.size() != 2) {
        return false;
    }

    XrFrameState frame_state{ XR_TYPE_FRAME_STATE };
    if (!wait_and_begin(frame_state)) {
        return false;
    }

    std::array<XrCompositionLayerProjectionView, 2> views{};
    XrCompositionLayerProjection layer{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    XrCompositionLayerQuad hud{ XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad menu{ XR_TYPE_COMPOSITION_LAYER_QUAD };
    const XrCompositionLayerBaseHeader* layers[3]{};
    uint32_t layer_count = 0;
    bool with_hud = false, with_menu = false;

    if (frame_state.shouldRender == XR_TRUE && slot.half_w > 0.0f && slot.half_h > 0.0f) {
        const bool smooth = this->fxaa.load();
        const bool copied_left = copy_into(*this->swapchains[0], context, left, smooth);
        const bool copied_right = copy_into(*this->swapchains[1], context, right, smooth);

        if (copied_left && copied_right) {
            static int s_logged = 0;

            for (int i = 0; i < 2; ++i) {
                const auto& sc = *this->swapchains[i];
                const float W = slot.half_w;
                const float H = slot.half_h;

                // What this eye's image was rendered with (tangents). Falls back to the symmetric
                // frustum if the slot has none.
                auto rf = slot.render_frustum[i];
                if (!(rf[1] - rf[0] > 0.1f) || !(rf[2] - rf[3] > 0.1f)) {
                    rf = { -W, W, H, -H };
                }

                // The eye's own fov (tangents), clamped to what was actually rendered.
                const auto& f = slot.stage_views[i].fov;
                const float l = std::max(std::tan(f.angleLeft), rf[0]);
                const float r = std::min(std::tan(f.angleRight), rf[1]);
                const float u = std::min(std::tan(f.angleUp), rf[2]);
                const float d = std::max(std::tan(f.angleDown), rf[3]);

                // The image spans tangents [rf left, rf right] x [rf top, rf bottom]; pick the
                // part this eye's fov covers (all of it when the image was trimmed to the eye).
                const float x0 = (l - rf[0]) / (rf[1] - rf[0]);
                const float x1 = (r - rf[0]) / (rf[1] - rf[0]);
                const float y0 = (rf[2] - u) / (rf[2] - rf[3]);
                const float y1 = (rf[2] - d) / (rf[2] - rf[3]);

                const int32_t px0 = std::clamp((int32_t)std::lround(x0 * sc.width), 0, sc.width - 1);
                const int32_t px1 = std::clamp((int32_t)std::lround(x1 * sc.width), px0 + 1, sc.width);
                const int32_t py0 = std::clamp((int32_t)std::lround(y0 * sc.height), 0, sc.height - 1);
                const int32_t py1 = std::clamp((int32_t)std::lround(y1 * sc.height), py0 + 1, sc.height);

                views[i] = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
                views[i].pose = slot.stage_views[i].pose;   // the pose this pair was rendered from
                views[i].fov.angleLeft = std::atan(l);
                views[i].fov.angleRight = std::atan(r);
                views[i].fov.angleUp = std::atan(u);
                views[i].fov.angleDown = std::atan(d);
                views[i].subImage.swapchain = sc.handle;
                views[i].subImage.imageRect.offset = { px0, py0 };
                views[i].subImage.imageRect.extent = { px1 - px0, py1 - py0 };

                if (s_logged < 2) {
                    ++s_logged;
                    spdlog::info("[VR] eye {}: fov tan L {:.3f} R {:.3f} U {:.3f} D {:.3f}; render half {:.3f} x {:.3f}; rect ({}, {}) {}x{} of {}x{}",
                                 i, l, r, u, d, W, H, px0, py0, px1 - px0, py1 - py0, sc.width, sc.height);
                }
            }

            layer.space = this->stage_space;
            layer.viewCount = 2;
            layer.views = views.data();
            layers[0] = (const XrCompositionLayerBaseHeader*)&layer;
            layer_count = 1;

            if (!this->hud_quad_refused && this->hud_quad.has_value() && this->hud_quad->image != nullptr && this->hud_swapchain.handle != XR_NULL_HANDLE &&
                this->hud_quad->rect.extent.width > 0 && this->hud_quad->rect.extent.height > 0 &&
                copy_into(this->hud_swapchain, context, this->hud_quad->image)) {
                hud.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT; // premultiplied, as the game draws it
                hud.space = this->stage_space;
                hud.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                hud.subImage.swapchain = this->hud_swapchain.handle;
                hud.subImage.imageRect = this->hud_quad->rect;
                hud.pose = this->hud_quad->pose;
                hud.size = this->hud_quad->size;
                layers[1] = (const XrCompositionLayerBaseHeader*)&hud;
                layer_count = 2;
                with_hud = true;
                ++this->hud_quads_shown;
            }
            if (add_menu_layer(context, menu)) {
                layers[layer_count++] = (const XrCompositionLayerBaseHeader*)&menu; // on top of everything
                with_menu = true;
            }
        }
    }

    XrFrameEndInfo info{ XR_TYPE_FRAME_END_INFO };
    info.displayTime = frame_state.predictedDisplayTime;
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    info.layerCount = layer_count;
    info.layers = layers;

    scenetwin::where(with_menu ? "the headset's xrEndFrame (handing over both eyes and the options menu's panel)"
                               : with_hud ? "the headset's xrEndFrame (handing over both eyes and the HUD panel)" : "the headset's xrEndFrame (handing over both eyes)");
    const auto result = xrEndFrame(this->session, &info);
    scenetwin::where("the mod's work after handing the frame to the headset");
    if (result != XR_SUCCESS) {
        static int s_errors = 0;
        if (should_log(s_errors)) spdlog::error("[VR] xrEndFrame failed: {}", get_result_string(result));
        if (is_fatal(result)) {
            this->wants_reinitialize = true; // (the session is over: nothing a panel did)
        } else if (with_menu) {
            // Most likely the newest thing in the frame: leave it out (the menu goes back inside the eyes' pictures).
            panel_refused(this->menu_quad_refused, this->menu_rest, "the options menu's panel");
        } else if (with_hud) {
            // Most likely the HUD's panel: leave it out (the HUD goes back inside the eyes' pictures).
            panel_refused(this->hud_quad_refused, this->hud_rest, "the HUD's panel");
        }
        return false;
    }
    panel_frame(this->menu_quad_refused, this->menu_rest, with_menu, "the options menu's panel");
    panel_frame(this->hud_quad_refused, this->hud_rest, with_hud, "the HUD's panel");

    return layer_count >= 1;
}

void OpenXR::panel_refused(bool& refused, PanelRest& rest, const char* what) {
    refused = true;
    rest.good = 0;
    rest.wait = ++rest.refusals < 4 ? 300 * rest.refusals : 0;
    if (rest.wait != 0) {
        spdlog::error("[VR] the frame had {} in it: that panel is left out for {} frames, then tried again (refusal {})", what, rest.wait, rest.refusals);
    } else {
        spdlog::error("[VR] the frame had {} in it: refused {} times, that panel is switched off for this session", what, rest.refusals);
    }
}

void OpenXR::panel_frame(bool& refused, PanelRest& rest, bool shown, const char* what) {
    if (refused && rest.wait > 0 && --rest.wait == 0) {
        refused = false;
        spdlog::info("[VR] {} is tried again", what);
    }
    if (shown && ++rest.good >= 900) {
        rest.good = 0;
        rest.refusals = 0;
    }
}

void OpenXR::set_menu_quad(const HudQuad* quad) {
    std::scoped_lock _{ sync_mtx };
    if (quad != nullptr) {
        this->menu_quad = *quad;
    } else {
        this->menu_quad.reset();
    }
}

bool OpenXR::add_menu_layer(ID3D11DeviceContext* context, XrCompositionLayerQuad& out) {
    if (this->menu_quad_refused || !this->menu_quad.has_value() || this->menu_quad->image == nullptr || this->menu_swapchain.handle == XR_NULL_HANDLE ||
        this->menu_quad->rect.extent.width <= 0 || this->menu_quad->rect.extent.height <= 0 || !copy_into(this->menu_swapchain, context, this->menu_quad->image)) {
        return false;
    }
    out.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT; // premultiplied, as the overlay's blending leaves it
    out.space = this->stage_space;
    out.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    out.subImage.swapchain = this->menu_swapchain.handle;
    out.subImage.imageRect = this->menu_quad->rect;
    out.pose = this->menu_quad->pose;
    out.size = this->menu_quad->size;
    ++this->menu_quads_shown;
    return true;
}

void OpenXR::set_hud_quad(const HudQuad* quad) {
    std::scoped_lock _{ sync_mtx };
    if (quad != nullptr) {
        this->hud_quad = *quad;
    } else {
        this->hud_quad.reset();
    }
}

bool OpenXR::submit_quad(ID3D11DeviceContext* context, ID3D11Texture2D* image, const XrPosef& pose, float width_m, const XrRect2Di& rect) {
    std::scoped_lock _{ sync_mtx };

    if (!this->ready() || this->swapchains.empty() || rect.extent.width <= 0 || rect.extent.height <= 0) {
        return false;
    }

    XrFrameState frame_state{ XR_TYPE_FRAME_STATE };
    if (!wait_and_begin(frame_state)) {
        return false;
    }

    XrCompositionLayerQuad quad{ XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad menu{ XR_TYPE_COMPOSITION_LAYER_QUAD };
    const XrCompositionLayerBaseHeader* layers[2]{};
    uint32_t layer_count = 0;
    bool with_menu = false;

    if (frame_state.shouldRender == XR_TRUE && copy_into(*this->swapchains[0], context, image)) {
        quad.space = this->stage_space;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = this->swapchains[0]->handle;
        quad.subImage.imageRect = rect;
        quad.pose = pose;
        quad.size = { width_m, width_m * (float)rect.extent.height / (float)rect.extent.width };
        layers[0] = (const XrCompositionLayerBaseHeader*)&quad;
        layer_count = 1;
        if (add_menu_layer(context, menu)) {
            layers[layer_count++] = (const XrCompositionLayerBaseHeader*)&menu; // in front of the screen
            with_menu = true;
        }
    }

    XrFrameEndInfo info{ XR_TYPE_FRAME_END_INFO };
    info.displayTime = frame_state.predictedDisplayTime;
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    info.layerCount = layer_count;
    info.layers = layers;

    const auto result = xrEndFrame(this->session, &info);
    if (result != XR_SUCCESS) {
        static int s_errors = 0;
        if (should_log(s_errors)) spdlog::error("[VR] xrEndFrame (quad) failed: {}", get_result_string(result));
        if (is_fatal(result)) {
            this->wants_reinitialize = true;
        } else if (with_menu) {
            panel_refused(this->menu_quad_refused, this->menu_rest, "the options menu's panel");
        }
        return false;
    }
    panel_frame(this->menu_quad_refused, this->menu_rest, with_menu, "the options menu's panel");

    return layer_count >= 1;
}

bool OpenXR::run_empty_frame() {
    std::scoped_lock _{ sync_mtx };

    if (!this->ready()) {
        return false;
    }

    XrFrameState frame_state{ XR_TYPE_FRAME_STATE };
    if (!wait_and_begin(frame_state)) {
        return false;
    }

    XrFrameEndInfo info{ XR_TYPE_FRAME_END_INFO };
    info.displayTime = frame_state.predictedDisplayTime;
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    info.layerCount = 0;
    info.layers = nullptr;
    return xrEndFrame(this->session, &info) == XR_SUCCESS;
}

// ---------------------------------------------------------------------------
// swapchains
// ---------------------------------------------------------------------------
std::optional<std::string> OpenXR::create_swapchains(ID3D11Device* device, uint32_t width, uint32_t height, DXGI_FORMAT backbuffer_format) {
    std::scoped_lock _{ sync_mtx };

    destroy_swapchains();

    uint32_t format_count{};
    xrEnumerateSwapchainFormats(this->session, 0, &format_count, nullptr);
    std::vector<int64_t> formats(format_count);
    xrEnumerateSwapchainFormats(this->session, format_count, &format_count, formats.data());

    DXGI_FORMAT chosen = DXGI_FORMAT_UNKNOWN;
    for (auto want : preferred_formats(backbuffer_format)) {
        if (std::find(formats.begin(), formats.end(), (int64_t)want) != formats.end()) {
            chosen = want;
            break;
        }
    }

    if (chosen == DXGI_FORMAT_UNKNOWN) {
        std::string list{};
        for (auto f : formats) list += std::to_string(f) + " ";
        return "No OpenXR swapchain format compatible with backbuffer format " + std::to_string((int)backbuffer_format) +
               " (runtime offers: " + list + ")";
    }

    if (chosen == DXGI_FORMAT_R10G10B10A2_UNORM) {
        spdlog::warn("[VR] 10-bit backbuffer: no sRGB swapchain variant exists, colors may look darker");
    }

    for (int i = 0; i < 2; ++i) {
        auto& sc = this->swapchain_storage[i];

        XrSwapchainCreateInfo info{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = chosen;
        info.sampleCount = 1;
        info.width = width;
        info.height = height;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;

        const auto result = xrCreateSwapchain(this->session, &info, &sc.handle);
        if (result != XR_SUCCESS) {
            destroy_swapchains();
            return "xrCreateSwapchain failed: " + get_result_string(result);
        }

        sc.width = (int32_t)width;
        sc.height = (int32_t)height;

        uint32_t image_count{};
        xrEnumerateSwapchainImages(sc.handle, 0, &image_count, nullptr);
        sc.images.assign(image_count, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
        xrEnumerateSwapchainImages(sc.handle, image_count, &image_count, (XrSwapchainImageBaseHeader*)sc.images.data());

        this->swapchains.push_back(&sc);
    }

    // One more of the same kind for the HUD's panel. Without it the HUD stays inside the eyes' pictures.
    {
        auto& sc = this->hud_swapchain;
        XrSwapchainCreateInfo info{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = chosen;
        info.sampleCount = 1;
        info.width = width;
        info.height = height;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        const auto result = xrCreateSwapchain(this->session, &info, &sc.handle);
        if (result != XR_SUCCESS) {
            sc.handle = XR_NULL_HANDLE;
            spdlog::warn("[VR] no swapchain for the HUD's panel ({}): the HUD stays inside the eyes' pictures", get_result_string(result));
        } else {
            sc.width = (int32_t)width;
            sc.height = (int32_t)height;
            uint32_t image_count{};
            xrEnumerateSwapchainImages(sc.handle, 0, &image_count, nullptr);
            sc.images.assign(image_count, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
            xrEnumerateSwapchainImages(sc.handle, image_count, &image_count, (XrSwapchainImageBaseHeader*)sc.images.data());
        }
    }

    // And one for the mod's own options menu as a panel. Without it the menu is drawn into the game's picture.
    {
        auto& sc = this->menu_swapchain;
        XrSwapchainCreateInfo info{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = chosen;
        info.sampleCount = 1;
        info.width = width;
        info.height = height;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        const auto result = xrCreateSwapchain(this->session, &info, &sc.handle);
        if (result != XR_SUCCESS) {
            sc.handle = XR_NULL_HANDLE;
            spdlog::warn("[VR] no swapchain for the options menu's panel ({}): the menu stays inside the game's picture", get_result_string(result));
        } else {
            sc.width = (int32_t)width;
            sc.height = (int32_t)height;
            uint32_t image_count{};
            xrEnumerateSwapchainImages(sc.handle, 0, &image_count, nullptr);
            sc.images.assign(image_count, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
            xrEnumerateSwapchainImages(sc.handle, image_count, &image_count, (XrSwapchainImageBaseHeader*)sc.images.data());
        }
    }

    this->swapchain_format = chosen;
    spdlog::info("[VR] Created swapchains {}x{} format {}", width, height, (int)chosen);
    return std::nullopt;
}

void OpenXR::destroy_swapchains() {
    std::scoped_lock _{ sync_mtx };
    postfx::reset();

    for (auto sc : this->swapchains) {
        if (sc->handle != XR_NULL_HANDLE) {
            xrDestroySwapchain(sc->handle);
        }
        sc->handle = XR_NULL_HANDLE;
        sc->images.clear();
    }
    this->swapchains.clear();
    this->hud_quad.reset();
    if (this->hud_swapchain.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(this->hud_swapchain.handle);
    }
    this->hud_swapchain.handle = XR_NULL_HANDLE;
    this->hud_swapchain.images.clear();
    this->menu_quad.reset();
    if (this->menu_swapchain.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(this->menu_swapchain.handle);
    }
    this->menu_swapchain.handle = XR_NULL_HANDLE;
    this->menu_swapchain.images.clear();
}

// ---------------------------------------------------------------------------
// misc
// ---------------------------------------------------------------------------
uint32_t OpenXR::get_width() const {
    return this->view_configs.empty() ? 0 : this->view_configs[0].recommendedImageRectWidth;
}

uint32_t OpenXR::get_height() const {
    return this->view_configs.empty() ? 0 : this->view_configs[0].recommendedImageRectHeight;
}

void OpenXR::destroy() {
    // locate_mtx (game thread's pose queries) before sync_mtx, so the session is never destroyed
    // underneath an in-flight xrLocate* call.
    std::scoped_lock _{ locate_mtx, sync_mtx };

    if (!this->loaded && this->instance == XR_NULL_HANDLE) {
        return;
    }

    destroy_swapchains();

    if (this->session != XR_NULL_HANDLE) {
        if (this->session_ready) {
            xrEndSession(this->session);
        }
        xrDestroySession(this->session);
        this->session = XR_NULL_HANDLE;
    }

    if (this->instance != XR_NULL_HANDLE) {
        xrDestroyInstance(this->instance);
        this->instance = XR_NULL_HANDLE;
    }

    this->stage_space = XR_NULL_HANDLE;
    this->view_space = XR_NULL_HANDLE;
    this->system = XR_NULL_SYSTEM_ID;
    this->session_ready = false;
    this->anchor_valid = false;
    this->got_first_valid_poses = false;
    for (auto& s : this->slots) s.valid = false;
    this->loaded = false;
}

std::string OpenXR::get_result_string(XrResult result) const {
    char buf[XR_MAX_RESULT_STRING_SIZE]{};
    if (this->instance != XR_NULL_HANDLE && xrResultToString != nullptr) {
        xrResultToString(this->instance, result, buf);
        return buf;
    }
    return std::to_string((int32_t)result);
}

std::string OpenXR::get_structure_string(XrStructureType type) const {
    char buf[XR_MAX_STRUCTURE_NAME_SIZE]{};
    if (this->instance != XR_NULL_HANDLE && xrStructureTypeToString != nullptr) {
        xrStructureTypeToString(this->instance, type, buf);
        return buf;
    }
    return std::to_string((int32_t)type);
}

} // namespace runtimes
