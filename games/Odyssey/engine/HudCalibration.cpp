#include "HudCalibration.h"

#include <Framework.hpp>
#include <hooks/D3D11Hook.hpp>
#include <hooks/DepthTracker.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

namespace {
    constexpr uint32_t kStableFrames = 450; // HUD continuously visible this long before a capture
    constexpr uint32_t kTestFrames   = 8;
    constexpr uint32_t kMaxSequences = 0; // measurement done; set to 3 to capture again

    uint32_t s_stable{ 0 };
    uint32_t s_sequences{ 0 };

    // Window of engine frames whose rectangles are logged / whose presents are captured.
    std::atomic<uint32_t> s_seq_start{ 0 }; // first test frame (0 = none yet)
    std::atomic<uint32_t> s_seq_id{ 0 };
    std::atomic<bool>     s_capturing{ false };

    uint32_t s_last_captured{ 0xFFFFFFFF };

    Microsoft::WRL::ComPtr<ID3D11Texture2D> s_staging{};
    D3D11_TEXTURE2D_DESC                    s_staging_desc{};

    std::filesystem::path capture_dir()
    {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        return std::filesystem::path{ exe }.parent_path() / "vr_capture";
    }

    // Half-resolution 24-bit BMP.
    bool write_bmp_half(const std::filesystem::path& path, const uint8_t* data, uint32_t pitch, uint32_t width, uint32_t height, bool bgra)
    {
        const uint32_t w        = width / 2;
        const uint32_t h        = height / 2;
        const uint32_t row_size = (w * 3 + 3) & ~3u;
        std::vector<uint8_t> out(row_size * h, 0);

        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* src = data + (size_t)pitch * (y * 2);
            uint8_t*       dst = out.data() + (size_t)row_size * (h - 1 - y);
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t* p = src + (size_t)(x * 2) * 4;
                if (bgra) {
                    dst[x * 3 + 0] = p[0];
                    dst[x * 3 + 1] = p[1];
                    dst[x * 3 + 2] = p[2];
                } else {
                    dst[x * 3 + 0] = p[2];
                    dst[x * 3 + 1] = p[1];
                    dst[x * 3 + 2] = p[0];
                }
            }
        }

#pragma pack(push, 1)
        struct Header {
            uint16_t type{ 0x4D42 };
            uint32_t size{ 0 };
            uint32_t reserved{ 0 };
            uint32_t offset{ 54 };
            uint32_t info_size{ 40 };
            int32_t  width{ 0 };
            int32_t  height{ 0 };
            uint16_t planes{ 1 };
            uint16_t bpp{ 24 };
            uint32_t compression{ 0 };
            uint32_t image_size{ 0 };
            int32_t  xppm{ 2835 };
            int32_t  yppm{ 2835 };
            uint32_t colors{ 0 };
            uint32_t important{ 0 };
        } header;
#pragma pack(pop)
        header.width      = (int32_t)w;
        header.height     = (int32_t)h;
        header.image_size = (uint32_t)out.size();
        header.size       = 54 + header.image_size;

        FILE* f = _wfopen(path.c_str(), L"wb");
        if (f == nullptr) {
            return false;
        }
        fwrite(&header, sizeof(header), 1, f);
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        return true;
    }
}

namespace {
    // Full-resolution 24-bit BMP of a sub-rectangle.
    bool write_bmp_crop(const std::filesystem::path& path, const uint8_t* data, uint32_t pitch, uint32_t width, uint32_t height, bool bgra, uint32_t x0, uint32_t y0,
                        uint32_t w, uint32_t h)
    {
        if (x0 >= width || y0 >= height) {
            return false;
        }
        w = std::min(w, width - x0);
        h = std::min(h, height - y0);
        const uint32_t       row_size = (w * 3 + 3) & ~3u;
        std::vector<uint8_t> out(row_size * h, 0);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* src = data + (size_t)pitch * (y0 + y) + (size_t)x0 * 4;
            uint8_t*       dst = out.data() + (size_t)row_size * (h - 1 - y);
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t* p = src + (size_t)x * 4;
                dst[x * 3 + 0]   = bgra ? p[0] : p[2];
                dst[x * 3 + 1]   = p[1];
                dst[x * 3 + 2]   = bgra ? p[2] : p[0];
            }
        }
        uint8_t header[54]{};
        header[0] = 'B';
        header[1] = 'M';
        const uint32_t file_size = 54 + (uint32_t)out.size();
        memcpy(header + 2, &file_size, 4);
        const uint32_t offset = 54, info = 40, image_size = (uint32_t)out.size();
        const int32_t  iw = (int32_t)w, ih = (int32_t)h;
        const uint16_t planes = 1, bpp = 24;
        memcpy(header + 10, &offset, 4);
        memcpy(header + 14, &info, 4);
        memcpy(header + 18, &iw, 4);
        memcpy(header + 22, &ih, 4);
        memcpy(header + 26, &planes, 2);
        memcpy(header + 28, &bpp, 2);
        memcpy(header + 34, &image_size, 4);

        FILE* f = _wfopen(path.c_str(), L"wb");
        if (f == nullptr) {
            return false;
        }
        fwrite(header, sizeof(header), 1, f);
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        return true;
    }

    constexpr int kBurstDelayFrames = 150;
    constexpr int kBurstFrames      = 90;

    std::atomic<int>      s_burst_delay{ -1 };   // engine frames until the burst starts; -1 = not armed
    std::atomic<int>      s_burst_remaining{ 0 };
    std::atomic<uint32_t> s_burst_id{ 0 };
    uint32_t              s_burst_last_stamp{ 0xFFFFFFFF };
}

void HudCalibration::arm_burst()
{
    s_burst_delay = kBurstDelayFrames;
}

bool HudCalibration::burst_armed()
{
    return s_burst_delay >= 0 || s_burst_remaining > 0;
}

void HudCalibration::tick_burst(bool menu_open)
{
    const int delay = s_burst_delay;
    if (delay < 0 || menu_open) {
        return;
    }
    if (delay == 0) {
        s_burst_delay     = -1;
        s_burst_id        = s_burst_id + 1;
        s_burst_remaining = kBurstFrames;
        spdlog::info("[Capture] burst {} started", s_burst_id.load());
    } else {
        s_burst_delay = delay - 1;
    }
}

void HudCalibration::on_engine_frame(uint32_t engine_frame, bool vr_hud_mode)
{
    if (!vr_hud_mode) {
        s_stable = 0;
        return;
    }

    ++s_stable;

    if (s_stable == kStableFrames && s_sequences < kMaxSequences) {
        ++s_sequences;
        // Start two frames from now so the frames just before the test get logged and captured too.
        s_seq_id    = s_sequences;
        s_seq_start = engine_frame + 2;
        s_capturing = true;
        spdlog::info("[HudCal] sequence {} starts at engine frame {}", s_sequences, engine_frame + 2);
    }

    const uint32_t start = s_seq_start;
    if (s_capturing && start != 0 && engine_frame > start + kTestFrames + 6) {
        s_capturing = false;
        spdlog::info("[HudCal] sequence {} finished", s_seq_id.load());
    }
}

bool HudCalibration::get_test_rect(uint32_t engine_frame, float total_width, float total_height, float* rect)
{
    const uint32_t start = s_seq_start;
    if (!s_capturing || start == 0 || engine_frame < start || engine_frame >= start + kTestFrames) {
        return false;
    }

    const uint32_t i     = engine_frame - start;
    const float    scale = i < 4 ? 0.5f : 0.3f;
    rect[0]              = 200.0f + (float)(i % 4) * 60.0f;
    rect[1]              = 300.0f + (float)(i % 4) * 40.0f;
    rect[2]              = total_width * scale;
    rect[3]              = total_height * scale;
    return true;
}

void HudCalibration::note_written(uint32_t engine_frame, bool is_left_eye, const float* rect, bool test)
{
    const uint32_t start = s_seq_start;
    if (!s_capturing || start == 0 || engine_frame + 3 < start || engine_frame > start + kTestFrames + 4) {
        return;
    }
    spdlog::info("[HudCal] engine frame {} ({}): rect x {} y {} w {} h {}{}", engine_frame, is_left_eye ? "L" : "R", rect[0], rect[1], rect[2], rect[3],
                 test ? " [test]" : "");
}

namespace {
    std::mutex  s_named_mtx{};
    std::string s_named_request{};
    std::atomic<bool> s_named_pending{ false };

    // Present thread: copy the backbuffer and write it out.
    bool capture_backbuffer(const std::string& file_name, uint32_t stamp, const std::string& crop_file_name = {})
    {
        auto& hook      = g_framework->get_d3d11_hook();
        auto  device    = hook->get_device();
        auto  swapchain = hook->get_swap_chain();
        if (device == nullptr || swapchain == nullptr) {
            return false;
        }

        Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer{};
        if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) {
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        backbuffer->GetDesc(&desc);
        if (desc.SampleDesc.Count != 1) {
            spdlog::info("[Capture] backbuffer is multisampled; not capturing");
            return false;
        }

        if (s_staging == nullptr || s_staging_desc.Width != desc.Width || s_staging_desc.Height != desc.Height || s_staging_desc.Format != desc.Format) {
            s_staging_desc                = desc;
            s_staging_desc.Usage          = D3D11_USAGE_STAGING;
            s_staging_desc.BindFlags      = 0;
            s_staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            s_staging_desc.MiscFlags      = 0;
            s_staging.Reset();
            if (FAILED(device->CreateTexture2D(&s_staging_desc, nullptr, &s_staging))) {
                spdlog::info("[Capture] could not create the capture texture");
                return false;
            }
        }

        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
        device->GetImmediateContext(&context);
        context->CopyResource(s_staging.Get(), backbuffer.Get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(s_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }

        const bool bgra = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

        std::error_code ec{};
        const auto      dir = capture_dir();
        std::filesystem::create_directories(dir, ec);
        const bool ok = write_bmp_half(dir / file_name, (const uint8_t*)mapped.pData, mapped.RowPitch, desc.Width, desc.Height, bgra);
        if (!crop_file_name.empty()) {
            // The area around the character (centre, lower half), at full resolution.
            const uint32_t cw = std::min<uint32_t>(960, desc.Width);
            const uint32_t ch = std::min<uint32_t>(900, desc.Height);
            const uint32_t cx = (desc.Width - cw) / 2;
            const uint32_t cy = desc.Height > ch + 60 ? std::min<uint32_t>(desc.Height - ch - 60, desc.Height * 45 / 100) : 0;
            write_bmp_crop(dir / crop_file_name, (const uint8_t*)mapped.pData, mapped.RowPitch, desc.Width, desc.Height, bgra, cx, cy, cw, ch);
        }
        context->Unmap(s_staging.Get(), 0);

        spdlog::info("[Capture] stamp {} ({}x{} format {}) -> {}{}", stamp, desc.Width, desc.Height, (int)desc.Format, file_name, ok ? "" : " FAILED");
        return ok;
    }
}

void HudCalibration::request_named_capture(const char* name)
{
    std::scoped_lock _{ s_named_mtx };
    s_named_request = name;
    s_named_pending = true;
}

bool HudCalibration::named_capture_pending()
{
    return s_named_pending;
}

void HudCalibration::on_present(uint32_t stamp)
{
    if (s_burst_remaining > 0 && stamp != s_burst_last_stamp) {
        s_burst_last_stamp = stamp;
        const int  index   = kBurstFrames - s_burst_remaining.load();
        s_burst_remaining  = s_burst_remaining - 1;
        char name[96]{};
        char crop[96]{};
        // Even engine frames are the left eye.
        snprintf(name, sizeof(name), "burst%u_%03d_%c_stamp%u.bmp", s_burst_id.load(), index, (stamp % 2 == 0) ? 'L' : 'R', stamp);
        snprintf(crop, sizeof(crop), "burst%u_%03d_%c_crop.bmp", s_burst_id.load(), index, (stamp % 2 == 0) ? 'L' : 'R');
        capture_backbuffer(name, stamp, crop);

        // Along with the first few frames, the game's depth buffers.
        if (index < 4) {
            auto device = g_framework->get_d3d11_hook()->get_device();
            if (device != nullptr) {
                Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
                device->GetImmediateContext(&context);
                char prefix[64]{};
                snprintf(prefix, sizeof(prefix), "burst%u_%03d", s_burst_id.load(), index);
                depthtracker::dump(context.Get(), capture_dir().wstring(), prefix, 5);
            }
        }
        if (s_burst_remaining == 0) {
            spdlog::info("[Capture] burst {} finished", s_burst_id.load());
        }
    }

    if (s_named_pending) {
        std::string name{};
        {
            std::scoped_lock _{ s_named_mtx };
            name = s_named_request;
        }
        capture_backbuffer(name + ".bmp", stamp);
        s_named_pending = false;
    }

    if (!s_capturing) {
        return;
    }
    const uint32_t start = s_seq_start;
    if (start == 0 || stamp + 3 < start || stamp > start + kTestFrames + 3 || stamp == s_last_captured) {
        return;
    }
    s_last_captured = stamp;

    char name[64]{};
    snprintf(name, sizeof(name), "seq%u_stamp%u.bmp", s_seq_id.load(), stamp);
    capture_backbuffer(name, stamp);
}
