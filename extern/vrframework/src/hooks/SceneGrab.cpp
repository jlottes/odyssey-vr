#include "hooks/SceneGrab.hpp"
#include "hooks/SceneTwin.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    // ---- what the drawing threads watch for ------------------------------------------------
    std::atomic<bool> s_watch{ false };        // grab or timing is on
    std::atomic<bool> s_timing{ false };
    std::atomic<bool> s_copy_light{ false };   // copy the lighting pictures as each frame leaves them
    std::atomic<uint32_t> s_width{ 0 }, s_height{ 0 };
    std::atomic<uint32_t> s_scene_width{ 0 }, s_scene_height{ 0 }; // set_scene_size; 0: the window's size
    std::atomic<uint32_t> s_presents{ 0 };

    // Per drawing context: is it drawing into the two lighting pictures right now, and which.
    // (One context is only ever used by one thread at a time, so the plain members are safe.)
    struct Track {
        std::atomic<ID3D11DeviceContext*> context{ nullptr };
        bool in_light{ false };
        ComPtr<ID3D11Texture2D> light[2]{};
    };
    Track s_tracks[32]{};

    // The game's pictures, as last seen being selected. Guarded by s_mtx; the raw pointers are
    // only a quick "has it changed" test.
    std::mutex s_mtx{};
    ComPtr<ID3D11Texture2D> s_solid[5]{};
    ComPtr<ID3D11Texture2D> s_light_seen[2]{};
    std::atomic<ID3D11Texture2D*> s_solid0_raw{ nullptr };
    std::atomic<ID3D11Texture2D*> s_light0_raw{ nullptr };

    // Our copies of the two lighting pictures (written from the game's drawing contexts). Old ones
    // are kept alive: command lists recorded earlier may still refer to them.
    std::atomic<ID3D11Texture2D*> s_light_keep[2]{};
    std::atomic<uint64_t> s_light_keep_shape{ 0 };
    std::atomic<uint32_t> s_light_copies{ 0 };
    std::vector<ComPtr<ID3D11DeviceChild>> s_keep_alive{};
    uint32_t s_keep_made_at{ 0 };

    uint64_t shape_of(const D3D11_TEXTURE2D_DESC& d) {
        return ((uint64_t)d.Width << 40) ^ ((uint64_t)d.Height << 16) ^ ((uint64_t)d.Format << 4) ^ (uint64_t)d.SampleDesc.Count;
    }

    ComPtr<ID3D11Texture2D> texture_of(ID3D11View* view) {
        ComPtr<ID3D11Texture2D> tex{};
        if (view != nullptr) {
            ComPtr<ID3D11Resource> r{};
            view->GetResource(&r);
            if (r != nullptr) {
                r.As(&tex);
            }
        }
        return tex;
    }

    bool full_size(const D3D11_TEXTURE2D_DESC& d) {
        // (Found 29 Nov: with the scene drawn narrower than the window nothing was "full size" any
        // more, the lighting's start and end were never marked, and the report said "no complete
        // frame measured yet" for as long as the narrower render was on.)
        const uint32_t sw = s_scene_width.load(std::memory_order_relaxed), sh = s_scene_height.load(std::memory_order_relaxed);
        const uint32_t w = sw != 0 ? sw : s_width.load(std::memory_order_relaxed), h = sh != 0 ? sh : s_height.load(std::memory_order_relaxed);
        return d.Width != 0 && d.Width == w && d.Height == h &&
               d.SampleDesc.Count == 1;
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
                return &t;
            }
        }
        return nullptr;
    }

    // ---- timing: marks on the graphics card's clock ------------------------------------------
    enum Mark : uint8_t { M_PRESENT, M_PRESENT_END, M_FIRST, M_SOLID_DONE, M_LIGHT_BEGIN, M_LIGHT_END, M_COUNT };
    constexpr int k_parts = 13; // kinds of mark_part: 0..5 as before, 6..12 the other eye's lists by kind of step

    struct Probe {
        ComPtr<ID3D11Query> query{};
        std::atomic<uint8_t> state{ 0 };   // 0 free, 1 being issued, 2 issued (waiting for its time)
        uint8_t kind{};
        uint32_t issued_at{};
        uint64_t last{};                   // the time it gave when last used
    };
    Probe s_probes[2048]{};
    std::atomic<uint32_t> s_probe_next{ 0 }; // where the search for a free one starts (they are used in turn)
    std::atomic<bool> s_probes_ready{ false };
    std::atomic<bool> s_want_first{ false };

    ComPtr<ID3D11Query> s_disjoint{};
    int s_disjoint_state{ 0 };             // 0 idle, 1 begun, 2 ended (waiting for its data)
    double s_ticks_per_ms{ 0.0 };

    struct Result { uint8_t kind; uint64_t time; };
    std::vector<Result> s_results{};
    uint32_t s_last_report{ 0 };
    std::mutex s_text_mtx{};
    std::string s_timing_text{ "measuring..." };
    std::string s_status{ "not saved yet" };

    void mark(ID3D11DeviceContext* context, uint8_t kind) {
        if (!s_probes_ready.load(std::memory_order_acquire)) {
            return;
        }
        const size_t count = sizeof(s_probes) / sizeof(s_probes[0]);
        const size_t start = s_probe_next.fetch_add(1, std::memory_order_relaxed);
        for (size_t i = 0; i < 64; ++i) { // a few tries; a mark lost now and then only blurs the averages
            auto& p = s_probes[(start + i) % count];
            uint8_t free_state = 0;
            if (p.state.compare_exchange_strong(free_state, 1)) {
                p.kind = kind;
                p.issued_at = s_presents.load(std::memory_order_relaxed);
                context->End(p.query.Get());
                p.state.store(2, std::memory_order_release);
                return;
            }
        }
    }

    void set_text(std::string& where, std::string text) {
        std::scoped_lock _{ s_text_mtx };
        where = std::move(text);
    }

    // Present thread: collect the marks whose times have arrived, and now and then work out the
    // average split of a frame.
    void collect(ID3D11DeviceContext* context) {
        const uint32_t now = s_presents.load(std::memory_order_relaxed);
        for (auto& p : s_probes) {
            if (p.state.load(std::memory_order_acquire) != 2) {
                continue;
            }
            UINT64 time = 0;
            const HRESULT hr = context->GetData(p.query.Get(), &time, sizeof(time), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr == S_OK && time > p.last) {
                // (A time not later than the last one is the previous use's answer: the command
                // list holding this mark has not been played yet.)
                p.last = time;
                s_results.push_back({ p.kind, time });
                p.state.store(0, std::memory_order_release);
            } else if (now - p.issued_at > 400) {
                p.state.store(0, std::memory_order_release); // its command list was never played
            }
        }

        // The clock's rate, from a "disjoint" query spanning one present to the next.
        if (s_disjoint != nullptr) {
            if (s_disjoint_state == 2) {
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data{};
                if (context->GetData(s_disjoint.Get(), &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                    if (data.Frequency != 0) {
                        s_ticks_per_ms = (double)data.Frequency / 1000.0;
                    }
                    s_disjoint_state = 0;
                }
            } else if (s_disjoint_state == 1) {
                context->End(s_disjoint.Get());
                s_disjoint_state = 2;
            } else {
                context->Begin(s_disjoint.Get());
                s_disjoint_state = 1;
            }
        }

        if (now - s_last_report < 600 || s_ticks_per_ms <= 0.0) {
            return;
        }
        s_last_report = now;
        std::sort(s_results.begin(), s_results.end(), [](const Result& a, const Result& b) { return a.time < b.time; });

        // Each frame runs from one "present" mark to the next. Within it, in order: the end of the
        // mod's own work, the game's first command list, the end of the solid world (the first time
        // the decal pictures are selected), the start and the end of the lighting steps.
        double sum[6]{}, part_sum[k_parts]{};
        int frames = 0, no_decals = 0;
        size_t last_present = (size_t)-1;
        for (size_t i = 0; i < s_results.size(); ++i) {
            if (s_results[i].kind != M_PRESENT) {
                continue;
            }
            if (last_present != (size_t)-1) {
                uint64_t t[M_COUNT]{};
                bool have[M_COUNT]{};
                double part[k_parts]{};
                for (size_t j = last_present + 1; j < i; ++j) {
                    const auto k = s_results[j].kind;
                    if (k >= M_COUNT) {
                        // A part of moving the solid world across: it lasts until the next mark.
                        if (k < M_COUNT + k_parts && k != M_COUNT + 3 && j + 1 < s_results.size()) {
                            part[k - M_COUNT] += (double)(s_results[j + 1].time - s_results[j].time);
                        }
                        continue;
                    }
                    if (k == M_LIGHT_END) {
                        t[k] = s_results[j].time; // the last one
                        have[k] = true;
                    } else if (!have[k]) {
                        t[k] = s_results[j].time; // the first one
                        have[k] = true;
                    }
                }
                const uint64_t p0 = s_results[last_present].time, p1 = s_results[i].time;
                if (have[M_PRESENT_END] && have[M_FIRST] && have[M_LIGHT_BEGIN] && have[M_LIGHT_END]) {
                    if (!have[M_SOLID_DONE] || t[M_SOLID_DONE] > t[M_LIGHT_BEGIN]) {
                        t[M_SOLID_DONE] = t[M_LIGHT_BEGIN];
                        ++no_decals;
                    }
                    if (p0 <= t[M_PRESENT_END] && t[M_PRESENT_END] <= t[M_FIRST] && t[M_FIRST] <= t[M_SOLID_DONE] && t[M_LIGHT_BEGIN] <= t[M_LIGHT_END] &&
                        t[M_LIGHT_END] <= p1) {
                        sum[0] += (double)(t[M_PRESENT_END] - p0);
                        sum[1] += (double)(t[M_FIRST] - t[M_PRESENT_END]);
                        sum[2] += (double)(t[M_SOLID_DONE] - t[M_FIRST]);
                        sum[3] += (double)(t[M_LIGHT_BEGIN] - t[M_SOLID_DONE]);
                        sum[4] += (double)(t[M_LIGHT_END] - t[M_LIGHT_BEGIN]);
                        sum[5] += (double)(p1 - t[M_LIGHT_END]);
                        for (int k = 0; k < k_parts; ++k) {
                            part_sum[k] += part[k];
                        }
                        ++frames;
                    }
                }
            }
            last_present = i;
        }
        const size_t total_marks = s_results.size();
        if (last_present != (size_t)-1) {
            s_results.erase(s_results.begin(), s_results.begin() + (ptrdiff_t)last_present);
        }
        if (s_results.size() > 40000) {
            s_results.clear();
        }
        if (frames == 0) {
            char text[160]{};
            snprintf(text, sizeof(text), "no complete frame measured yet (%zu marks collected)", total_marks);
            set_text(s_timing_text, text);
            spdlog::info("[SceneGrab] timing: {}", text);
            return;
        }
        double ms[6]{}, all = 0.0;
        for (int k = 0; k < 6; ++k) {
            ms[k] = sum[k] / frames / s_ticks_per_ms;
            all += ms[k];
        }
        // The other eye's lists, by what their steps do (marks 6..11, issued inside those lists by
        // SceneTwin when the kind of step changes; mark 5 covers a list up to its first such mark).
        double eye_ms[8]{}, eye_all = 0.0;
        eye_ms[7] = part_sum[5] / frames / s_ticks_per_ms;
        for (int k = 0; k < 7; ++k) {
            eye_ms[k] = part_sum[6 + k] / frames / s_ticks_per_ms;
            eye_all += eye_ms[k];
        }
        eye_all += eye_ms[7];
        char text[1700]{};
        snprintf(text, sizeof(text),
                 "graphics card, per frame (average of %d frames): %.2f ms in all = the mod's own work %.2f + waiting for the game %.2f + depth pass "
                 "and solid world %.2f + decals, water, shadow maps and light sorting %.2f + lighting steps %.2f + everything after lighting %.2f "
                 "(frames without a decal step: %d). Inside those, moving the solid world across to the other eye: working out what moves where "
                 "%.2f, the depth and its stencil %.2f, the other pictures %.2f. Playing the other eye's lists (solid world and all the rest of its "
                 "drawing): %.2f; copying pictures for it %.2f. The other eye's lists by kind of step: the solid world %.2f, compute steps %.2f, "
                 "steps into full-size lit pictures (lighting, fog, effects) %.2f, other full-size steps %.2f, steps into smaller pictures %.2f, "
                 "depth-only steps %.2f, before a list's first step %.2f; of the compute steps, those inside the solid world's lists (the game's "
                 "sorting out of what is in view, done again) %.2f",
                 frames, all, ms[0], ms[1], ms[2], ms[3], ms[4], ms[5], no_decals, part_sum[0] / frames / s_ticks_per_ms,
                 part_sum[1] / frames / s_ticks_per_ms, part_sum[2] / frames / s_ticks_per_ms, eye_all, part_sum[4] / frames / s_ticks_per_ms, eye_ms[0],
                 eye_ms[1] + eye_ms[6], eye_ms[2], eye_ms[3], eye_ms[4], eye_ms[5], eye_ms[7], eye_ms[6]);
        set_text(s_timing_text, text);
        spdlog::info("[SceneGrab] timing: {}", text);
    }

    // ---- grab: a few frames of the game's pictures -----------------------------------------
    std::atomic<int> s_arm_frames{ 0 };
    int s_state{ 0 };            // 0 idle, 1 waiting to start, 2 saving frames
    std::atomic<bool> s_busy{ false };
    int s_quiet{ 0 };
    int s_waited{ 0 };
    int s_frames_total{ 0 };

    struct Shot {
        std::string name{};
        D3D11_TEXTURE2D_DESC desc{};
        ComPtr<ID3D11Texture2D> staging{};
    };
    struct GrabFrame {
        scenegrab::FrameNote note{};
        uint32_t light_copies{};
        std::vector<Shot> shots{};
    };
    std::vector<GrabFrame> s_frames{};

    unsigned bytes_per_pixel(DXGI_FORMAT f) {
        switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
            return 4;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
            return 8;
        default:
            return 0;
        }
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

    void shoot(ID3D11Device* device, ID3D11DeviceContext* context, GrabFrame& frame, const char* name, ID3D11Texture2D* source) {
        if (source == nullptr) {
            return;
        }
        Shot shot{};
        shot.name = name;
        source->GetDesc(&shot.desc);
        if (shot.desc.SampleDesc.Count != 1 || bytes_per_pixel(shot.desc.Format) == 0) {
            spdlog::info("[SceneGrab] {} not saved: format {} with {} samples is not handled", name, (int)shot.desc.Format, shot.desc.SampleDesc.Count);
            return;
        }
        D3D11_TEXTURE2D_DESC sd = shot.desc;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&sd, nullptr, &shot.staging))) {
            spdlog::info("[SceneGrab] {} not saved: no room for a copy", name);
            return;
        }
        context->CopySubresourceRegion(shot.staging.Get(), 0, 0, 0, 0, source, 0, nullptr);
        frame.shots.push_back(std::move(shot));
    }

    void write_files(ID3D11DeviceContext* context) {
        const auto dir = capture_dir();
        // The first set number not used yet.
        int set = 1;
        for (; set < 1000; ++set) {
            wchar_t probe[64]{};
            swprintf(probe, 64, L"\\grab%d_info.txt", set);
            if (GetFileAttributesW((dir + probe).c_str()) == INVALID_FILE_ATTRIBUTES) {
                break;
            }
        }
        wchar_t name[160]{};
        swprintf(name, 160, L"\\grab%d_info.txt", set);
        FILE* info = _wfopen((dir + name).c_str(), L"wb");
        int files = 0;
        for (size_t i = 0; i < s_frames.size(); ++i) {
            auto& f = s_frames[i];
            if (info != nullptr) {
                fprintf(info, "frame %zu stamp %u eye %c filling %d lightcopies %u camera %d near %.9g world", i, f.note.stamp, f.note.left ? 'L' : 'R',
                        f.note.filling ? 1 : 0, f.light_copies, f.note.have_camera ? 1 : 0, f.note.near_plane);
                for (float v : f.note.world) {
                    fprintf(info, " %.9g", v);
                }
                fprintf(info, " frustum %d %.9g %.9g %.9g %.9g\n", f.note.have_frustum ? 1 : 0, f.note.frustum[0], f.note.frustum[1], f.note.frustum[2],
                        f.note.frustum[3]);
            }
            for (auto& shot : f.shots) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (FAILED(context->Map(shot.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                    continue;
                }
                swprintf(name, 160, L"\\grab%d_%zu_stamp%u_%c_%hs_%ux%u_fmt%d.bin", set, i, f.note.stamp, f.note.left ? L'L' : L'R', shot.name.c_str(),
                         shot.desc.Width, shot.desc.Height, (int)shot.desc.Format);
                if (FILE* out = _wfopen((dir + name).c_str(), L"wb")) {
                    const size_t row = (size_t)shot.desc.Width * bytes_per_pixel(shot.desc.Format);
                    for (UINT y = 0; y < shot.desc.Height; ++y) {
                        fwrite((const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y, 1, row, out);
                    }
                    fclose(out);
                    ++files;
                }
                context->Unmap(shot.staging.Get(), 0);
                if (info != nullptr) {
                    fprintf(info, "picture %zu %s %ux%u format %d\n", i, shot.name.c_str(), shot.desc.Width, shot.desc.Height, (int)shot.desc.Format);
                }
            }
        }
        if (info != nullptr) {
            fclose(info);
        }
        char text[160]{};
        snprintf(text, sizeof(text), "saved %d pictures of %zu frames as vr_capture\\grab%d_*", files, s_frames.size(), set);
        set_text(s_status, text);
        spdlog::info("[SceneGrab] {}", text);
        s_frames.clear();
    }

    // Present thread: make (or remake) our copies of the lighting pictures to match the game's.
    void ensure_light_keep(ID3D11Device* device) {
        ComPtr<ID3D11Texture2D> seen[2]{};
        {
            std::scoped_lock _{ s_mtx };
            seen[0] = s_light_seen[0];
            seen[1] = s_light_seen[1];
        }
        if (seen[0] == nullptr || seen[1] == nullptr) {
            return;
        }
        D3D11_TEXTURE2D_DESC d0{}, d1{};
        seen[0]->GetDesc(&d0);
        seen[1]->GetDesc(&d1);
        if (shape_of(d0) != shape_of(d1) || shape_of(d0) == s_light_keep_shape.load()) {
            return;
        }
        D3D11_TEXTURE2D_DESC kd = d0;
        kd.MipLevels = 1;
        kd.ArraySize = 1;
        kd.Usage = D3D11_USAGE_DEFAULT;
        kd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        kd.CPUAccessFlags = 0;
        kd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> keep[2]{};
        if (d0.MipLevels != 1 || d0.ArraySize != 1 || FAILED(device->CreateTexture2D(&kd, nullptr, &keep[0])) ||
            FAILED(device->CreateTexture2D(&kd, nullptr, &keep[1]))) {
            return;
        }
        s_keep_alive.push_back(keep[0]);
        s_keep_alive.push_back(keep[1]);
        s_light_keep_shape.store(0);
        s_light_keep[0].store(keep[0].Get(), std::memory_order_release);
        s_light_keep[1].store(keep[1].Get(), std::memory_order_release);
        s_light_keep_shape.store(shape_of(d0), std::memory_order_release);
        s_keep_made_at = s_presents.load();
        spdlog::info("[SceneGrab] lighting pictures: {}x{} format {}; copies made", d0.Width, d0.Height, (int)d0.Format);
    }

    // Drawing thread: the context stops drawing into the two lighting pictures.
    void leave_light(ID3D11DeviceContext* context, Track& t) {
        t.in_light = false;
        if (s_timing.load(std::memory_order_relaxed)) {
            mark(context, M_LIGHT_END);
        }
        if (s_copy_light.load(std::memory_order_relaxed) && t.light[0] != nullptr && t.light[1] != nullptr) {
            auto* k0 = s_light_keep[0].load(std::memory_order_acquire);
            auto* k1 = s_light_keep[1].load(std::memory_order_acquire);
            D3D11_TEXTURE2D_DESC d{};
            t.light[0]->GetDesc(&d);
            if (k0 != nullptr && k1 != nullptr && d.MipLevels == 1 && d.ArraySize == 1 && shape_of(d) == s_light_keep_shape.load(std::memory_order_acquire)) {
                scenetwin::Guard guard{}; // our own copies, not steps of the game's
                context->CopyResource(k0, t.light[0].Get());
                context->CopyResource(k1, t.light[1].Get());
                ++s_light_copies;
            }
        }
        t.light[0].Reset();
        t.light[1].Reset();
    }

    void update_watch() {
        s_watch.store(s_timing.load() || s_copy_light.load() || s_busy.load(), std::memory_order_release);
    }
}

// ---- drawing threads ------------------------------------------------------------------------
void scenegrab::on_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth) {
    if (!s_watch.load(std::memory_order_relaxed)) {
        return;
    }
    auto* t = track_of(context);
    if (t == nullptr) {
        return;
    }
    const bool was_light = t->in_light;

    bool is_light = false;
    if (count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL && count >= 2 && targets != nullptr && targets[0] != nullptr && targets[1] != nullptr) {
        const auto t0 = texture_of(targets[0]);
        D3D11_TEXTURE2D_DESC d0{};
        if (t0 != nullptr) {
            t0->GetDesc(&d0);
        }
        if (t0 != nullptr && full_size(d0)) {
            const bool two = count == 2 || targets[2] == nullptr;
            if (two && depth != nullptr && d0.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                // The lighting stage: two full-size high-range pictures, with the scene depth.
                const auto t1 = texture_of(targets[1]);
                D3D11_TEXTURE2D_DESC d1{};
                if (t1 != nullptr) {
                    t1->GetDesc(&d1);
                }
                if (t1 != nullptr && shape_of(d1) == shape_of(d0)) {
                    is_light = true;
                    if (!was_light || t->light[0] != t0) {
                        if (was_light) {
                            leave_light(context, *t);
                        }
                        t->in_light = true;
                        t->light[0] = t0;
                        t->light[1] = t1;
                        if (s_timing.load(std::memory_order_relaxed)) {
                            mark(context, M_LIGHT_BEGIN);
                        }
                        if (s_light0_raw.load(std::memory_order_relaxed) != t0.Get()) {
                            std::scoped_lock _{ s_mtx };
                            s_light_seen[0] = t0;
                            s_light_seen[1] = t1;
                            s_light0_raw.store(t0.Get(), std::memory_order_relaxed);
                        }
                    }
                }
            } else if (count >= 5 && targets[2] != nullptr && targets[3] != nullptr && targets[4] != nullptr &&
                       d0.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                // The solid world's set of five (second picture 8-bit), or the decals' (second
                // picture 10-bit, a copy the decals are blended into).
                const auto t1 = texture_of(targets[1]);
                const auto t4 = texture_of(targets[4]);
                D3D11_TEXTURE2D_DESC d1{}, d4{};
                if (t1 != nullptr && t4 != nullptr) {
                    t1->GetDesc(&d1);
                    t4->GetDesc(&d4);
                    if (d4.Format == DXGI_FORMAT_R11G11B10_FLOAT && d1.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                        if (s_solid0_raw.load(std::memory_order_relaxed) != t0.Get()) {
                            std::scoped_lock _{ s_mtx };
                            s_solid[0] = t0;
                            s_solid[1] = t1;
                            s_solid[2] = texture_of(targets[2]);
                            s_solid[3] = texture_of(targets[3]);
                            s_solid[4] = t4;
                            s_solid0_raw.store(t0.Get(), std::memory_order_relaxed);
                        }
                    } else if (d4.Format == DXGI_FORMAT_R11G11B10_FLOAT && d1.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                        if (s_timing.load(std::memory_order_relaxed)) {
                            mark(context, M_SOLID_DONE);
                        }
                    }
                }
            }
        }
    }
    if (was_light && !is_light && t->in_light) {
        leave_light(context, *t);
    }
}

void scenegrab::before_finish(ID3D11DeviceContext* context) {
    if (!s_watch.load(std::memory_order_relaxed)) {
        return;
    }
    if (auto* t = track_of(context); t != nullptr && t->in_light) {
        leave_light(context, *t);
    }
}

void scenegrab::set_scene_size(unsigned width, unsigned height) {
    s_scene_width = width;
    s_scene_height = height;
}

void scenegrab::mark_part(ID3D11DeviceContext* context, unsigned part) {
    if (s_timing.load(std::memory_order_relaxed) && context != nullptr && part < (unsigned)k_parts) {
        mark(context, (uint8_t)(M_COUNT + part));
    }
}

void scenegrab::before_execute(ID3D11DeviceContext* context) {
    if (!s_timing.load(std::memory_order_relaxed) || !s_want_first.load(std::memory_order_relaxed)) {
        return;
    }
    if (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && s_want_first.exchange(false)) {
        mark(context, M_FIRST);
    }
}

// ---- present thread -------------------------------------------------------------------------
void scenegrab::on_present_begin(ID3D11Device* device, ID3D11DeviceContext* context, unsigned width, unsigned height) {
    ++s_presents;
    s_width = width;
    s_height = height;
    if (!s_timing.load(std::memory_order_relaxed) || device == nullptr || context == nullptr) {
        return;
    }
    if (!s_probes_ready.load()) {
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_TIMESTAMP;
        bool ok = true;
        for (auto& p : s_probes) {
            if (p.query == nullptr && FAILED(device->CreateQuery(&qd, &p.query))) {
                ok = false;
                break;
            }
        }
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (ok && s_disjoint == nullptr && FAILED(device->CreateQuery(&qd, &s_disjoint))) {
            ok = false;
        }
        if (!ok) {
            s_timing = false;
            update_watch();
            set_text(s_timing_text, "could not be started on this graphics card");
            spdlog::info("[SceneGrab] timing: the timing queries could not be made");
            return;
        }
        s_probes_ready.store(true, std::memory_order_release);
        s_last_report = s_presents.load();
    }
    mark(context, M_PRESENT);
    collect(context);
}

void scenegrab::on_present_end(ID3D11DeviceContext* context) {
    if (!s_timing.load(std::memory_order_relaxed) || context == nullptr) {
        return;
    }
    mark(context, M_PRESENT_END);
    s_want_first.store(true, std::memory_order_release);
}

bool scenegrab::grabbing() {
    return s_busy.load(std::memory_order_relaxed) || s_arm_frames.load(std::memory_order_relaxed) > 0;
}

void scenegrab::on_frame(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer, ID3D11Texture2D* scene_depth,
                         const FrameNote& note, bool menu_open) {
    if (device == nullptr || context == nullptr) {
        return;
    }
    if (s_state == 0) {
        const int wanted = s_arm_frames.exchange(0);
        if (wanted <= 0) {
            return;
        }
        s_frames_total = std::clamp(wanted, 1, 8);
        s_state = 1;
        s_quiet = 0;
        s_waited = 0;
        s_frames.clear();
        s_busy = true;
        s_copy_light = true;
        update_watch();
        set_text(s_status, "waiting for the menu to close");
        return;
    }

    if (s_state == 1) {
        // Wait for the menu to have been closed for a moment, and for the copies of the lighting
        // pictures to have been in place for a few frames (the game records its drawing ahead of
        // the frame being shown). If the lighting pictures are never seen, go on without them.
        ensure_light_keep(device);
        s_quiet = menu_open ? 0 : s_quiet + 1;
        ++s_waited;
        const bool have_light = s_light_keep_shape.load() != 0 && s_presents.load() - s_keep_made_at > 12;
        if (s_quiet < 90 || (!have_light && s_waited < 600)) {
            return;
        }
        s_state = 2;
        set_text(s_status, "saving");
    }

    GrabFrame frame{};
    frame.note = note;
    frame.light_copies = s_light_copies.load();
    ComPtr<ID3D11Texture2D> solid[5]{};
    {
        std::scoped_lock _{ s_mtx };
        for (int i = 0; i < 5; ++i) {
            solid[i] = s_solid[i];
        }
    }
    static const char* k_solid_names[5]{ "colour", "normal", "motion", "material", "glow" };
    for (int i = 0; i < 5; ++i) {
        shoot(device, context, frame, k_solid_names[i], solid[i].Get());
    }
    if (s_light_keep_shape.load() != 0) {
        shoot(device, context, frame, "light0", s_light_keep[0].load());
        shoot(device, context, frame, "light1", s_light_keep[1].load());
    }
    shoot(device, context, frame, "depth", scene_depth);
    shoot(device, context, frame, "final", backbuffer);
    s_frames.push_back(std::move(frame));

    if ((int)s_frames.size() >= s_frames_total) {
        write_files(context);
        s_state = 0;
        s_busy = false;
        s_copy_light = false;
        update_watch();
    }
}

// ---- menu -----------------------------------------------------------------------------------
void scenegrab::arm(int frames) {
    if (!s_busy.load()) {
        s_arm_frames = frames;
    }
}

std::string scenegrab::status() {
    std::scoped_lock _{ s_text_mtx };
    return s_status;
}

void scenegrab::set_timing(bool on) {
    s_timing = on;
    update_watch();
}

bool scenegrab::timing() {
    return s_timing.load();
}

std::string scenegrab::timing_text() {
    std::scoped_lock _{ s_text_mtx };
    return s_timing_text;
}
