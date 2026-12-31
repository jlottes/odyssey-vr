#include "hooks/DepthTracker.hpp"
#include "hooks/SceneTwin.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include <safetyhook/easy.hpp>
#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    using CreateDsvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**);

    safetyhook::InlineHook s_hook{};
    CreateDsvFn s_original{ nullptr };

    struct Candidate {
        ComPtr<ID3D11Texture2D> texture{};
        D3D11_TEXTURE2D_DESC desc{};
        uint64_t serial{ 0 };
    };

    std::mutex s_mtx{};
    std::vector<Candidate> s_candidates{};
    uint64_t s_serial{ 0 };
    int s_logged{ 0 };

    // True if nothing but this tracker still holds the texture.
    bool is_stale(ID3D11Texture2D* texture) {
        texture->AddRef();
        return texture->Release() <= 1;
    }

    void prune_locked() {
        s_candidates.erase(std::remove_if(s_candidates.begin(), s_candidates.end(), [](const Candidate& c) { return is_stale(c.texture.Get()); }),
                           s_candidates.end());
        // Hard cap, oldest first.
        while (s_candidates.size() > 48) {
            s_candidates.erase(s_candidates.begin());
        }
    }

    HRESULT STDMETHODCALLTYPE hooked_create_dsv(ID3D11Device* device, ID3D11Resource* resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc,
                                               ID3D11DepthStencilView** out) {
        const HRESULT hr = s_original(device, resource, desc, out);
        if (FAILED(hr) || resource == nullptr || out == nullptr) {
            return hr;
        }

        ComPtr<ID3D11Texture2D> texture{};
        if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))) || texture == nullptr) {
            return hr;
        }

        D3D11_TEXTURE2D_DESC td{};
        texture->GetDesc(&td);
        if (td.Width < 512 || td.Height < 512 || td.ArraySize != 1) {
            return hr;
        }

        std::scoped_lock _{ s_mtx };
        for (const auto& c : s_candidates) {
            if (c.texture.Get() == texture.Get()) {
                return hr; // another view of a buffer we already know
            }
        }
        prune_locked();
        s_candidates.push_back({ texture, td, ++s_serial });
        if (s_logged < 60) {
            ++s_logged;
            spdlog::info("[Depth] depth buffer #{}: {}x{} format {} samples {}", s_serial, td.Width, td.Height, (int)td.Format, td.SampleDesc.Count);
        }
        return hr;
    }

    // Staging format that can receive a copy of a depth texture, and how to read it.
    enum class Layout { None, D24S8, D32F, D32S8, D16 };

    Layout layout_of(DXGI_FORMAT f) {
        switch (f) {
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return Layout::D24S8;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT: return Layout::D32F;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return Layout::D32S8;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM: return Layout::D16;
        default: return Layout::None;
        }
    }
}

void depthtracker::install(ID3D11Device* any_device) {
    if (any_device == nullptr || s_hook) {
        return;
    }
    // ID3D11Device::CreateDepthStencilView is slot 10 of the device's function table; the
    // function itself is shared by every device, so hooking it here covers the game's device.
    auto vtable = *(void***)any_device;
    s_hook = safetyhook::create_inline(vtable[10], (void*)&hooked_create_dsv, safetyhook::InlineHook::StartDisabled);
    if (!s_hook) {
        spdlog::error("[Depth] could not hook depth buffer creation");
        return;
    }
    s_original = s_hook.original<CreateDsvFn>();
    if (s_original == nullptr || !s_hook.enable()) {
        spdlog::error("[Depth] could not enable the depth buffer hook");
        return;
    }
    spdlog::info("[Depth] tracking depth buffers");
}

void depthtracker::dump(ID3D11DeviceContext* context, const std::wstring& dir, const std::string& prefix, int max_candidates, unsigned only_width,
                        unsigned only_height) {
    if (context == nullptr) {
        return;
    }

    std::vector<Candidate> list{};
    {
        std::scoped_lock _{ s_mtx };
        prune_locked();
        list = s_candidates;
    }
    if (only_width != 0 && only_height != 0) {
        list.erase(std::remove_if(list.begin(), list.end(), [&](const Candidate& c) { return c.desc.Width != only_width || c.desc.Height != only_height; }),
                   list.end());
    }
    // Largest first; newest first among equals.
    std::sort(list.begin(), list.end(), [](const Candidate& a, const Candidate& b) {
        const uint64_t aa = (uint64_t)a.desc.Width * a.desc.Height;
        const uint64_t bb = (uint64_t)b.desc.Width * b.desc.Height;
        return aa != bb ? aa > bb : a.serial > b.serial;
    });

    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    if (device == nullptr) {
        return;
    }

    int written = 0;
    for (const auto& c : list) {
        if (written >= max_candidates) {
            break;
        }
        const auto layout = layout_of(c.desc.Format);
        if (layout == Layout::None || c.desc.SampleDesc.Count != 1) {
            spdlog::info("[Depth] skipping #{} ({}x{} format {} samples {})", c.serial, c.desc.Width, c.desc.Height, (int)c.desc.Format, c.desc.SampleDesc.Count);
            continue;
        }

        D3D11_TEXTURE2D_DESC sd = c.desc;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging{};
        if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
            spdlog::info("[Depth] could not make a readable copy of #{} (format {})", c.serial, (int)c.desc.Format);
            continue;
        }
        context->CopyResource(staging.Get(), c.texture.Get());

        scenetwin::Doing doing{ "reading a depth picture back from the graphics card (choosing the scene's depth)" };
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            spdlog::info("[Depth] could not read #{}", c.serial);
            continue;
        }

        const int32_t w = (int32_t)c.desc.Width / 2;
        const int32_t h = (int32_t)c.desc.Height / 2;
        std::vector<float> out((size_t)w * h);
        for (int32_t y = 0; y < h; ++y) {
            const auto* row = (const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * (y * 2);
            for (int32_t x = 0; x < w; ++x) {
                float v = 0.0f;
                switch (layout) {
                case Layout::D24S8: {
                    uint32_t raw{};
                    memcpy(&raw, row + (size_t)(x * 2) * 4, 4);
                    v = (float)(raw & 0xFFFFFF) / 16777215.0f;
                    break;
                }
                case Layout::D32F: memcpy(&v, row + (size_t)(x * 2) * 4, 4); break;
                case Layout::D32S8: memcpy(&v, row + (size_t)(x * 2) * 8, 4); break;
                case Layout::D16: {
                    uint16_t raw{};
                    memcpy(&raw, row + (size_t)(x * 2) * 2, 2);
                    v = (float)raw / 65535.0f;
                    break;
                }
                default: break;
                }
                out[(size_t)y * w + x] = v;
            }
        }
        context->Unmap(staging.Get(), 0);

        wchar_t name[160]{};
        swprintf(name, 160, L"\\%hs_depth%d_%ux%u_fmt%d.bin", prefix.c_str(), written, c.desc.Width, c.desc.Height, (int)c.desc.Format);
        const std::wstring path = dir + name;
        if (FILE* f = _wfopen(path.c_str(), L"wb")) {
            fwrite(&w, sizeof(w), 1, f);
            fwrite(&h, sizeof(h), 1, f);
            fwrite(out.data(), sizeof(float), out.size(), f);
            fclose(f);
        }
        if (only_width == 0) {
            spdlog::info("[Depth] saved #{} ({}x{} format {}) as {}_depth{}", c.serial, c.desc.Width, c.desc.Height, (int)c.desc.Format, prefix, written);
        }
        ++written;
    }

    if (written == 0) {
        spdlog::info("[Depth] no readable depth buffers among {} candidates", list.size());
    }
}


// ---------------------------------------------------------------------------
// which depth buffer holds the scene
// ---------------------------------------------------------------------------
namespace {
    // The choice is remembered by serial number, not by holding the texture: holding it would
    // keep a buffer alive after the game has dropped it.
    struct ScenePick {
        uint64_t serial{ 0 };
        uint64_t signature{ 0 };      // the set of candidate buffers the choice was made from
        bool decided{ false };
        ULONGLONG last_look{ 0 };
    };
    ScenePick s_pick{};
    std::mutex s_status_mtx{};
    std::string s_status{ "not looked for yet" };

    void set_status(std::string text) {
        std::scoped_lock _{ s_status_mtx };
        s_status = std::move(text);
    }

    // Share of sampled pixels that hold something (reversed depth: empty sky is 0).
    float filled_share(ID3D11Device* device, ID3D11DeviceContext* context, const Candidate& c) {
        const auto layout = layout_of(c.desc.Format);
        if (layout == Layout::None || c.desc.SampleDesc.Count != 1) {
            return -1.0f;
        }
        D3D11_TEXTURE2D_DESC sd = c.desc;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging{};
        if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
            return -1.0f;
        }
        context->CopyResource(staging.Get(), c.texture.Get());
        scenetwin::Doing doing{ "reading a depth picture back from the graphics card (how much of it is filled)" };
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return -1.0f;
        }
        const size_t pixel_bytes = layout == Layout::D32S8 ? 8 : (layout == Layout::D16 ? 2 : 4);
        uint32_t seen = 0;
        uint32_t filled = 0;
        for (uint32_t y = 8; y < c.desc.Height; y += 16) {
            const auto* row = (const uint8_t*)mapped.pData + (size_t)mapped.RowPitch * y;
            for (uint32_t x = 8; x < c.desc.Width; x += 16) {
                uint32_t raw{};
                memcpy(&raw, row + (size_t)x * pixel_bytes, pixel_bytes < 4 ? pixel_bytes : 4);
                if (layout == Layout::D24S8) {
                    raw &= 0xFFFFFF;
                }
                ++seen;
                // Filled and not the "everything at the far end" value of a non-reversed buffer.
                if (raw != 0 && !(layout == Layout::D24S8 && raw == 0xFFFFFF) && !(layout != Layout::D24S8 && layout != Layout::D16 && raw == 0x3F800000)) {
                    ++filled;
                }
            }
        }
        context->Unmap(staging.Get(), 0);
        return seen != 0 ? (float)filled / (float)seen : -1.0f;
    }
}

ID3D11Texture2D* depthtracker::scene_depth(ID3D11DeviceContext* context, unsigned width, unsigned height) {
    if (context == nullptr) {
        return nullptr;
    }

    std::vector<Candidate> list{};
    uint64_t signature = 1469598103934665603ull;
    {
        std::scoped_lock _{ s_mtx };
        prune_locked();
        for (const auto& c : s_candidates) {
            if (c.desc.Width == width && c.desc.Height == height) {
                list.push_back(c);
                signature = (signature ^ c.serial) * 1099511628211ull;
            }
        }
    }

    const ULONGLONG now = GetTickCount64();
    if (s_pick.signature == signature) {
        if (s_pick.decided) {
            for (const auto& c : list) {
                if (c.serial == s_pick.serial) {
                    c.texture->AddRef();
                    return c.texture.Get();
                }
            }
            return nullptr;
        }
        if (now - s_pick.last_look < 2000) {
            return nullptr;
        }
    }

    s_pick.signature = signature;
    s_pick.decided = false;
    s_pick.serial = 0;
    s_pick.last_look = now;

    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    if (device == nullptr || list.empty()) {
        set_status("the game has no depth picture of the eye image's size");
        return nullptr;
    }

    float best = 0.0f;
    const Candidate* best_c = nullptr;
    std::string seen{};
    for (const auto& c : list) {
        const float share = filled_share(device.Get(), context, c);
        char text[64]{};
        snprintf(text, sizeof(text), "#%llu: %.0f%%  ", (unsigned long long)c.serial, share * 100.0f);
        seen += text;
        if (share > best) {
            best = share;
            best_c = &c;
        }
    }

    // Wait for a picture with something in it (menus and loading screens have none).
    if (best_c == nullptr || best < 0.05f) {
        set_status("no depth picture has anything in it yet (" + seen + ")");
        return nullptr;
    }

    s_pick.serial = best_c->serial;
    s_pick.decided = true;
    char text[96]{};
    snprintf(text, sizeof(text), "using depth picture #%llu (%ux%u, format %d); filled: ", (unsigned long long)best_c->serial, width, height,
             (int)best_c->desc.Format);
    set_status(text + seen);
    spdlog::info("[Depth] scene depth: {}{}", text, seen);
    best_c->texture->AddRef();
    return best_c->texture.Get();
}

std::string depthtracker::scene_depth_status() {
    std::scoped_lock _{ s_status_mtx };
    return s_status;
}

void depthtracker::forget_scene_depth() {
    // Read by the present thread only as "look again"; a torn update just causes one more look.
    s_pick.signature = 0;
}
