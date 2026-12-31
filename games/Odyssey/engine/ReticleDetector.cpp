#include "ReticleDetector.h"

#include <Framework.hpp>
#include <hooks/D3D11Hook.hpp>
#include <hooks/SceneTwin.hpp>

#include <cstdio>
#include <string>
#include <vector>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>

#include <d3d11.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    struct Rect {
        std::atomic<uint32_t> frame{ 0xFFFFFFFF };
        std::atomic<float>    cx{ 0.0f };
        std::atomic<float>    cy{ 0.0f };
        std::atomic<float>    height{ 0.0f };
    };
    std::array<Rect, 16> s_rects{};

    constexpr int kPatchW = 320;
    constexpr int kPatchH = 64;

    uint32_t                s_calls{ 0 };
    std::atomic<int64_t>    s_last_seen_ms{ 0 };
    int                     s_logs{ 0 };

    int64_t now_ms()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // ---- the HUD's own picture (1 Dec) ----
    // Reported: the old way stopped working (with the HUD as a panel the finished frame has no HUD in
    // it), never saw the reticle when it turned red, and knows nothing of the eagle's reticle.
    constexpr int kHudPatch = 192;
    int                     s_hud_hits{ 0 };
    int                     s_hud_verdict{ -1 };
    uint32_t                s_hud_samples{ 0 };
    int                     s_hud_lines{ 0 };
    std::atomic<bool>       s_dump{ false };
    int                     s_dumps{ 0 };

    // ---- reading pixels back from the graphics card (26 Dec) ----
    // Reading a picture back waits until the card has done everything asked of it before the copy.
    // Until 26 Dec the frame's own copy was read at once, on every second frame: the presenting
    // thread waited for the whole of that frame's drawing, every second frame only, and the game's
    // frames came alternately short and long (about 22 and 38 ms in the author's sessions of December).
    // Now every frame copies its patch into one of two small pictures and reads the one copied
    // the frame BEFORE: the wait is for the previous frame's drawing, and the same every frame.
    // The verdict is one frame older for it.
    // The test rig can ask for the old way, or for no reading at all, to compare the frames' pace
    // (set_reading; the pace is in the log's "[SceneTwin] pace:" lines).
    struct Asked {
        bool        valid{ false };
        int         pcx{ 0 }, pcy{ 0 };       // the HUD's centre inside the patch
        float       cx{ 0.0f }, cy{ 0.0f };   // ... and in the picture the patch was cut from
        float       hud_h{ 0.0f };
        UINT        width{ 0 }, height{ 0 };  // that picture's size
        DXGI_FORMAT format{ DXGI_FORMAT_UNKNOWN };
    };
    struct Ring {
        ComPtr<ID3D11Texture2D> picture[2]{};
        Asked                   asked[2]{};
        int                     next{ 0 };
        void forget()
        {
            asked[0].valid = false;
            asked[1].valid = false;
        }
    };
    Ring             s_hud_ring{}, s_frame_ring{};
    std::atomic<int> s_reading{ 0 }; // 0: every frame, the patch copied a frame earlier; 1: as until 26 Dec; 2: none

    // Copies the `w` x `h` patch at x0, y0 of `source` into the ring, and maps the patch that is to
    // be read now (`slot`, described by `read`). False: there is none to read yet.
    bool copy_and_read(Ring& ring, ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* source, int w, int h, int x0, int y0, const Asked& asked,
                       D3D11_MAPPED_SUBRESOURCE& mapped, Asked& read, int& slot)
    {
        D3D11_TEXTURE2D_DESC have{};
        if (ring.picture[0] != nullptr) {
            ring.picture[0]->GetDesc(&have);
        }
        if (ring.picture[0] == nullptr || ring.picture[1] == nullptr || have.Format != asked.format) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width            = (UINT)w;
            sd.Height           = (UINT)h;
            sd.MipLevels        = 1;
            sd.ArraySize        = 1;
            sd.Format           = asked.format;
            sd.SampleDesc.Count = 1;
            sd.Usage            = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
            ring.picture[0].Reset();
            ring.picture[1].Reset();
            ring.forget();
            if (FAILED(device->CreateTexture2D(&sd, nullptr, &ring.picture[0])) || FAILED(device->CreateTexture2D(&sd, nullptr, &ring.picture[1]))) {
                ring.picture[0].Reset();
                ring.picture[1].Reset();
                return false;
            }
        }
        const bool      at_once = s_reading.load(std::memory_order_relaxed) == 1;
        const int       into    = ring.next;
        const D3D11_BOX box{ (UINT)x0, (UINT)y0, 0, (UINT)(x0 + w), (UINT)(y0 + h), 1 };
        context->CopySubresourceRegion(ring.picture[into].Get(), 0, 0, 0, 0, source, 0, &box);
        ring.asked[into]       = asked;
        ring.asked[into].valid = true;
        slot                   = at_once ? into : into ^ 1;
        ring.next              = slot;
        if (!ring.asked[slot].valid) {
            return false;
        }
        read                   = ring.asked[slot];
        ring.asked[slot].valid = false;
        return SUCCEEDED(context->Map(ring.picture[slot].Get(), 0, D3D11_MAP_READ, 0, &mapped));
    }

    // True if the HUD's own picture was there to be looked at (the verdict is then this one's).
    bool look_at_hud_picture(float cx, float cy, float hud_h)
    {
        ComPtr<ID3D11Texture2D> hud{};
        hud.Attach(scenetwin::ui_picture());
        if (hud == nullptr) {
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        hud->GetDesc(&desc);
        const bool four_bytes = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                                desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
        if (!four_bytes || desc.SampleDesc.Count != 1 || (int)desc.Width < kHudPatch || (int)desc.Height < kHudPatch) {
            return false;
        }
        ComPtr<ID3D11Device> device{};
        hud->GetDevice(&device);
        if (device == nullptr) {
            return false;
        }
        const int x0 = std::clamp((int)std::lround(cx) - kHudPatch / 2, 0, (int)desc.Width - kHudPatch);
        const int y0 = std::clamp((int)std::lround(cy) - kHudPatch / 2, 0, (int)desc.Height - kHudPatch);
        Asked     asked{};
        asked.pcx    = (int)std::lround(cx) - x0;
        asked.pcy    = (int)std::lround(cy) - y0;
        asked.cx     = cx;
        asked.cy     = cy;
        asked.hud_h  = hud_h;
        asked.width  = desc.Width;
        asked.height = desc.Height;
        asked.format = desc.Format;
        ComPtr<ID3D11DeviceContext> context{};
        device->GetImmediateContext(&context);
        s_frame_ring.forget();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        Asked                    read{};
        int                      slot = 0;
        if (!copy_and_read(s_hud_ring, device.Get(), context.Get(), hud.Get(), kHudPatch, kHudPatch, x0, y0, asked, mapped, read, slot)) {
            return true;
        }
        // (From here on everything is about the patch that is read: the one of a frame ago.)
        const int pcx = read.pcx, pcy = read.pcy;
        hud_h = read.hud_h;
        // Drawn on: the picture starts each frame empty (all four numbers 0).
        auto drawn = [&](int x, int y) -> bool {
            if (x < 0 || y < 0 || x >= kHudPatch || y >= kHudPatch) {
                return false;
            }
            const auto* p = (const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y + (size_t)x * 4;
            return p[3] > 64 || std::max({ (int)p[0], (int)p[1], (int)p[2] }) > 96;
        };
        const float scale = hud_h / 664.0f;
        const int   half  = std::clamp((int)std::lround(88.0f * scale), 24, kHudPatch / 2 - 2);
        int    n = 0, left = kHudPatch, right = -1, top = kHudPatch, bottom = -1;
        double sum_x = 0.0, sum_y = 0.0;
        for (int y = pcy - half; y <= pcy + half; ++y) {
            for (int x = pcx - half; x <= pcx + half; ++x) {
                if (drawn(x, y)) {
                    ++n;
                    sum_x += x;
                    sum_y += y;
                    left   = std::min(left, x);
                    right  = std::max(right, x);
                    top    = std::min(top, y);
                    bottom = std::max(bottom, y);
                }
            }
        }
        float mid_x = 0.0f, mid_y = 0.0f, same_x = 0.0f, same_y = 0.0f;
        bool  reticle = false;
        if (n > 0) {
            mid_x = (float)(sum_x / n);
            mid_y = (float)(sum_y / n);
            int mirrored_x = 0, mirrored_y = 0;
            for (int y = top; y <= bottom; ++y) {
                for (int x = left; x <= right; ++x) {
                    if (!drawn(x, y)) {
                        continue;
                    }
                    const int mx = (int)std::lround(2.0f * mid_x) - x, my = (int)std::lround(2.0f * mid_y) - y;
                    // (one pixel of give either way: the middle is seldom exactly on a pixel)
                    mirrored_x += (drawn(mx, y) || drawn(mx - 1, y) || drawn(mx + 1, y)) ? 1 : 0;
                    mirrored_y += (drawn(x, my) || drawn(x, my - 1) || drawn(x, my + 1)) ? 1 : 0;
                }
            }
            same_x = (float)mirrored_x / (float)n;
            same_y = (float)mirrored_y / (float)n;
            const int   area   = (2 * half + 1) * (2 * half + 1);
            const bool  little = n >= 8 && n * 4 <= area;                       // something, but not a panel or a block of text
            const bool  near_c = std::fabs(mid_x - (float)pcx) <= 30.0f * scale + 4.0f && std::fabs(mid_y - (float)pcy) <= 30.0f * scale + 4.0f;
            reticle = little && near_c && same_x >= 0.8f && same_y >= 0.8f;
        }
        if (s_dump.exchange(false)) {
            wchar_t exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring path{ exe };
            path = path.substr(0, path.find_last_of(L"\\/")) + L"\\vr_capture\\reticle_patch_" + std::to_wstring(++s_dumps) + L".bin";
            if (FILE* f = _wfopen(path.c_str(), L"wb")) {
                for (int y = 0; y < kHudPatch; ++y) {
                    fwrite((const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y, 1, (size_t)kHudPatch * 4, f);
                }
                fclose(f);
            }
            spdlog::info("[Reticle] patch {} written: the HUD's centre is at {}, {} in it; the HUD's picture is {}x{} format {}, its centre at {:.0f}, {:.0f}, HUD height {:.0f}", s_dumps,
                         pcx, pcy, read.width, read.height, (int)read.format, read.cx, read.cy, hud_h);
        }
        context->Unmap(s_hud_ring.picture[slot].Get(), 0);

        s_hud_hits = reticle ? s_hud_hits + 1 : 0;
        if (s_hud_hits >= 2) {
            s_last_seen_ms = now_ms();
        }
        ++s_hud_samples;
        const int verdict = s_hud_hits >= 2 ? 1 : 0;
        if ((verdict != s_hud_verdict && s_hud_lines < 200) || s_hud_samples % 1200 == 1) {
            ++s_hud_lines;
            s_hud_verdict = verdict;
            spdlog::info("[Reticle] the middle of the HUD's own picture: {} pixels drawn on, {}x{}, their middle {:.1f} right and {:.1f} down of the HUD's centre, the same mirrored "
                         "left-right {:.0f}% and top-bottom {:.0f}%: {}",
                         n, n > 0 ? right - left + 1 : 0, n > 0 ? bottom - top + 1 : 0, n > 0 ? mid_x - (float)pcx : 0.0f, n > 0 ? mid_y - (float)pcy : 0.0f, same_x * 100.0f,
                         same_y * 100.0f, verdict ? "a reticle: the aiming dot is shown" : "no reticle");
        }
        return true;
    }
}

void ReticleDetector::request_dump()
{
    s_dump = true;
}

void ReticleDetector::set_reading(int way)
{
    s_reading = std::clamp(way, 0, 2);
}

void ReticleDetector::note_hud_rect(uint32_t engine_frame, float left, float top, float width, float height)
{
    auto& r = s_rects[engine_frame % s_rects.size()];
    r.cx     = left + width * 0.5f;
    r.cy     = top + height * 0.5f;
    r.height = height;
    r.frame  = engine_frame;
}

bool ReticleDetector::visible()
{
    const auto seen = s_last_seen_ms.load();
    return seen != 0 && now_ms() - seen < 400;
}

void ReticleDetector::on_present(uint32_t stamp)
{
    // Every frame, reading the patch copied a frame earlier (see copy_and_read for why).
    const int reading = s_reading.load(std::memory_order_relaxed);
    if (reading == 2 || (reading == 1 && (++s_calls & 1) != 0)) {
        return; // (the test rig: no reading at all, or on every second frame as until 26 Dec)
    }

    const auto& r = s_rects[stamp % s_rects.size()];
    if (r.frame.load() != stamp) {
        s_hud_ring.forget();
        s_frame_ring.forget();
        return;
    }
    const float cx = r.cx, cy = r.cy;
    float       hud_h = r.height;
    if (!(hud_h > 100.0f)) {
        s_hud_ring.forget();
        s_frame_ring.forget();
        return;
    }
    if (look_at_hud_picture(cx, cy, hud_h)) {
        return;
    }

    auto& hook      = g_framework->get_d3d11_hook();
    auto  device    = hook->get_device();
    auto  swapchain = hook->get_swap_chain();
    if (device == nullptr || swapchain == nullptr) {
        return;
    }
    ComPtr<ID3D11Texture2D> backbuffer{};
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) {
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    backbuffer->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || (int)desc.Width < kPatchW || (int)desc.Height < kPatchH) {
        return;
    }

    // Patch centred on the HUD centre, kept inside the frame.
    const int x0 = std::clamp((int)std::lround(cx) - kPatchW / 2, 0, (int)desc.Width - kPatchW);
    const int y0 = std::clamp((int)std::lround(cy) - kPatchH / 2, 0, (int)desc.Height - kPatchH);
    Asked     asked{};
    asked.pcx    = (int)std::lround(cx) - x0;
    asked.pcy    = (int)std::lround(cy) - y0;
    asked.cx     = cx;
    asked.cy     = cy;
    asked.hud_h  = hud_h;
    asked.width  = desc.Width;
    asked.height = desc.Height;
    asked.format = desc.Format;

    ComPtr<ID3D11DeviceContext> context{};
    device->GetImmediateContext(&context);
    s_hud_ring.forget();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    Asked                    read{};
    int                      slot = 0;
    if (!copy_and_read(s_frame_ring, device, context.Get(), backbuffer.Get(), kPatchW, kPatchH, x0, y0, asked, mapped, read, slot)) {
        return;
    }
    // (From here on everything is about the patch that is read: the one of a frame ago.)
    const int pcx = read.pcx, pcy = read.pcy; // HUD centre inside the patch
    hud_h = read.hud_h;

    // "Whiteness" of a pixel: its darkest colour channel (white is high in all three).
    auto white = [&](int x, int y) -> int {
        if (x < 0 || y < 0 || x >= kPatchW || y >= kPatchH) {
            return 0;
        }
        const auto* p = (const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y + (size_t)x * 4;
        return std::min({ (int)p[0], (int)p[1], (int)p[2] });
    };
    // A reticle mark: clearly white, and clearly whiter than the picture just above and below it.
    auto mark = [&](int x, int y) -> bool {
        const int w = white(x, y);
        return w > 165 && w - white(x, y - 4) > 45 && w - white(x, y + 4) > 45;
    };

    // Measured at HUD height 664: a dot with a dash about 9 px long on each side. The dashes start
    // about 28 px out (their far ends) and slide in toward the dot as the bow is drawn, so the
    // test accepts any distance: a mark at the centre, marks on both sides whose far ends are the
    // same distance away, and nothing just beyond those ends (a short symmetric line, not an edge).
    const float scale = hud_h / 664.0f;
    const int   reach = (int)std::lround(36.0f * scale);

    auto reticle_at = [&](int x, int y) -> bool {
        if (!mark(x, y)) {
            return false;
        }
        int far_left = 0, far_right = 0;
        for (int d = 3; d <= reach; ++d) {
            if (mark(x - d, y)) {
                far_left = d;
            }
            if (mark(x + d, y)) {
                far_right = d;
            }
        }
        if (far_left < 3 || far_right < 3 || std::abs(far_left - far_right) > 3) {
            return false;
        }
        for (int d = 2; d <= 6; ++d) {
            if (mark(x - far_left - d, y) || mark(x + far_right + d, y)) {
                return false;
            }
        }
        return true;
    };

    // The reticle always sits at the same place relative to the HUD centre. Once a few detections
    // agree on that offset, only that spot is trusted, which rules out look-alikes elsewhere.
    static int   s_lock_dx = 0, s_lock_dy = 0, s_confidence = 0;
    static float s_lock_height = 0.0f;
    if (std::fabs(hud_h - s_lock_height) > 2.0f) {
        s_lock_height = hud_h;
        s_confidence  = 0;
    }

    bool found = false;
    int  found_dx = 0, found_dy = 0;
    if (s_confidence >= 5) {
        for (int dy = -3; dy <= 3 && !found; ++dy) {
            for (int dx = -3; dx <= 3 && !found; ++dx) {
                if (reticle_at(pcx + s_lock_dx + dx, pcy + s_lock_dy + dy)) {
                    found = true;
                }
            }
        }
    } else {
        for (int dy = -24; dy <= 24 && !found; ++dy) {
            for (int dx = -40; dx <= 40 && !found; ++dx) {
                if (reticle_at(pcx + dx, pcy + dy)) {
                    found    = true;
                    found_dx = dx;
                    found_dy = dy;
                }
            }
        }
        if (found) {
            if (s_confidence > 0 && std::abs(found_dx - s_lock_dx) <= 3 && std::abs(found_dy - s_lock_dy) <= 3) {
                ++s_confidence;
            } else if (s_confidence > 0) {
                --s_confidence;
            } else {
                s_lock_dx    = found_dx;
                s_lock_dy    = found_dy;
                s_confidence = 1;
            }
            found = s_confidence >= 3; // only count it once the position has repeated
            if (s_confidence == 5 && s_logs < 5) {
                ++s_logs;
                spdlog::info("[Reticle] reticle position learned: {} px right, {} px down of the HUD centre (HUD height {:.0f})", s_lock_dx, s_lock_dy, hud_h);
            }
        }
    }
    context->Unmap(s_frame_ring.picture[slot].Get(), 0);

    if (found) {
        s_last_seen_ms = now_ms();
    }
}
