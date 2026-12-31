#include "hooks/CloudRecord.hpp"

#include "hooks/SceneTwin.hpp"
#include "hooks/ShaderList.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    struct Kept {
        ComPtr<ID3D11Resource> copy{};
        uint32_t w{ 0 }, h{ 0 }, d{ 0 }; // a buffer: w bytes, h = 0
        int      format{ 0 };
    };
    std::atomic<int> s_left{ 0 };      // presents still to be kept
    std::mutex       s_mtx{};
    int              s_number{ 0 }, s_wait{ 0 }, s_steps{ 0 };
    uint32_t         s_frame{ 0 };
    uint64_t         s_bytes{ 0 };
    bool             s_filled{ false };
    std::vector<Kept>        s_kept{};
    std::vector<uintptr_t>   s_pictures{}; // pictures copied already, each once a record
    std::string              s_text{};
    constexpr int      k_most_steps = 400;
    constexpr uint64_t k_most_bytes = 300ull << 20;
    thread_local bool  t_step{ false };

    uint32_t texel(DXGI_FORMAT f) {
        switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: return 16;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: return 8;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: return 4;
        case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: return 2;
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: return 1;
        default: return 0;
        }
    }

    // (All of these with s_mtx held and the mod's guard on.)
    int keep_buffer(ID3D11DeviceContext* context, ID3D11Buffer* b) {
        D3D11_BUFFER_DESC d{};
        b->GetDesc(&d);
        if (d.ByteWidth > (4u << 20) || s_bytes + d.ByteWidth > k_most_bytes) {
            return -1;
        }
        const uint32_t bytes = d.ByteWidth;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = 0;
        d.StructureByteStride = 0;
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);
        ComPtr<ID3D11Buffer> copy{};
        if (FAILED(device->CreateBuffer(&d, nullptr, &copy))) {
            return -1;
        }
        context->CopyResource(copy.Get(), b);
        s_bytes += bytes;
        s_kept.push_back({ copy, bytes, 0, 0, 0 });
        return (int)s_kept.size() - 1;
    }
    int keep_picture(ID3D11DeviceContext* context, ID3D11Resource* r) {
        for (const auto p : s_pictures) {
            if (p == (uintptr_t)r) {
                return -1;
            }
        }
        ComPtr<ID3D11Device> device{};
        context->GetDevice(&device);
        Kept k{};
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
            D3D11_TEXTURE3D_DESC d{};
            static_cast<ID3D11Texture3D*>(r)->GetDesc(&d);
            k = { nullptr, d.Width, d.Height, d.Depth, (int)d.Format };
            const uint64_t bytes = (uint64_t)d.Width * d.Height * d.Depth * texel(d.Format);
            if (bytes == 0 || s_bytes + bytes > k_most_bytes) {
                return -1;
            }
            d.MipLevels = 1;
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            ComPtr<ID3D11Texture3D> copy{};
            if (FAILED(device->CreateTexture3D(&d, nullptr, &copy))) {
                return -1;
            }
            k.copy = copy;
            s_bytes += bytes;
        } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC d{};
            static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
            k = { nullptr, d.Width, d.Height, 1, (int)d.Format };
            const uint64_t bytes = (uint64_t)d.Width * d.Height * texel(d.Format);
            if (bytes == 0 || d.SampleDesc.Count != 1 || s_bytes + bytes > k_most_bytes) {
                return -1;
            }
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> copy{};
            if (FAILED(device->CreateTexture2D(&d, nullptr, &copy))) {
                return -1;
            }
            k.copy = copy;
            s_bytes += bytes;
        } else {
            return -1;
        }
        context->CopySubresourceRegion(k.copy.Get(), 0, 0, 0, 0, r, 0, nullptr);
        s_pictures.push_back((uintptr_t)r);
        s_kept.push_back(k);
        return (int)s_kept.size() - 1;
    }
    void add(const char* format, ...) {
        char line[400]{};
        va_list a;
        va_start(a, format);
        vsnprintf(line, sizeof(line), format, a);
        va_end(a);
        s_text += line;
    }
    void note_kept(const char* what, int slot, ID3D11Resource* r, int at) {
        if (at >= 0) {
            const auto& k = s_kept[(size_t)at];
            add("  %s %d thing %llx kept %d size %u %u %u format %d\n", what, slot, (unsigned long long)(uintptr_t)r, at, k.w, k.h, k.d, k.format);
        } else {
            add("  %s %d thing %llx\n", what, slot, (unsigned long long)(uintptr_t)r);
        }
    }

    std::wstring folder() {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring dir{ path };
        const auto slash = dir.find_last_of(L"\\/");
        dir = (slash == std::wstring::npos ? L"." : dir.substr(0, slash)) + L"\\vr_capture";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }

    void write(ID3D11DeviceContext* context) {
        const auto base = folder() + L"\\clouds_" + std::to_wstring(s_number);
        if (FILE* f = _wfopen((base + L".txt").c_str(), L"wb")) {
            fwrite(s_text.data(), 1, s_text.size(), f);
            fclose(f);
        }
        size_t written = 0;
        if (FILE* f = _wfopen((base + L".bin").c_str(), L"wb")) {
            for (size_t i = 0; i < s_kept.size(); ++i) {
                auto& k = s_kept[i];
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(context->Map(k.copy.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    continue;
                }
                const uint32_t row = k.h == 0 ? k.w : k.w * texel((DXGI_FORMAT)k.format);
                const uint32_t rows = k.h == 0 ? 1 : k.h, slices = k.h == 0 ? 1 : k.d;
                const uint32_t head[2]{ (uint32_t)i, row * rows * slices };
                fwrite(head, 4, 2, f);
                for (uint32_t z = 0; z < slices; ++z) {
                    for (uint32_t y = 0; y < rows; ++y) {
                        fwrite((const uint8_t*)m.pData + (size_t)m.DepthPitch * z + (size_t)m.RowPitch * y, 1, row, f);
                    }
                }
                context->Unmap(k.copy.Get(), 0);
                ++written;
            }
            fclose(f);
        }
        spdlog::info("[Clouds] record {}: {} of the clouds' compute steps over two frames, {} of {} things they were given written, {} MB (vr_capture\\clouds_{}.*)", s_number, s_steps,
                     written, s_kept.size(), s_bytes >> 20, s_number);
    }
}

bool cloudrecord::active() {
    return s_left.load(std::memory_order_relaxed) > 0;
}

void cloudrecord::request(int number, int presents) {
    std::scoped_lock _{ s_mtx };
    if (s_filled) {
        return; // the last one is still being fetched from the card
    }
    s_number = number;
    s_steps = 0;
    s_bytes = 0;
    s_kept.clear();
    s_pictures.clear();
    s_text.clear();
    s_filled = true;
    s_wait = 0;
    s_left = presents;
}

void cloudrecord::before(ID3D11DeviceContext* context, unsigned x, unsigned y, unsigned z, ID3D11Buffer* args, unsigned offset) {
    ComPtr<ID3D11ComputeShader> cs{};
    context->CSGetShader(&cs, nullptr, nullptr);
    const int family = cs != nullptr ? shaderlist::family_of(cs.Get()) : 0;
    if (family != 1 && family != 7) {
        return;
    }
    scenetwin::Guard guard{};
    std::scoped_lock _{ s_mtx };
    if (s_steps >= k_most_steps) {
        return;
    }
    add("step %d frame %u context %llx shader %016llx groups %u %u %u%s\n", s_steps++, s_frame, (unsigned long long)(uintptr_t)context,
        (unsigned long long)shaderlist::hash_of(cs.Get()), x, y, z, args != nullptr ? " from the card" : "");
    if (args != nullptr) {
        note_kept("args", (int)offset, args, keep_buffer(context, args));
    }
    // The camera's block (2), the clouds' common values (6) and the step's own (7).
    for (const int slot : { 2, 6, 7 }) {
        ComPtr<ID3D11Buffer> b{};
        context->CSGetConstantBuffers((UINT)slot, 1, &b);
        if (b != nullptr) {
            note_kept("cb", slot, b.Get(), keep_buffer(context, b.Get()));
        }
    }
    ID3D11ShaderResourceView* in[24]{};
    context->CSGetShaderResources(84, 24, in);
    for (int i = 0; i < 24; ++i) {
        if (in[i] == nullptr) {
            continue;
        }
        ComPtr<ID3D11Resource> r{};
        in[i]->GetResource(&r);
        in[i]->Release();
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        note_kept("in", 84 + i, r.Get(), dim == D3D11_RESOURCE_DIMENSION_BUFFER ? -1 : keep_picture(context, r.Get()));
    }
    t_step = true;
}

void cloudrecord::after(ID3D11DeviceContext* context) {
    if (!t_step) {
        return;
    }
    t_step = false;
    scenetwin::Guard guard{};
    std::scoped_lock _{ s_mtx };
    // What it wrote: the lists of tiles (buffers) are kept at once, the pictures when a later step reads them.
    ID3D11UnorderedAccessView* out[4]{};
    context->CSGetUnorderedAccessViews(0, 4, out);
    for (int i = 0; i < 4; ++i) {
        if (out[i] == nullptr) {
            continue;
        }
        ComPtr<ID3D11Resource> r{};
        out[i]->GetResource(&r);
        out[i]->Release();
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        note_kept("out", i, r.Get(), dim == D3D11_RESOURCE_DIMENSION_BUFFER ? keep_buffer(context, static_cast<ID3D11Buffer*>(r.Get())) : -1);
    }
}

void cloudrecord::on_present(ID3D11DeviceContext* context) {
    ++s_frame;
    if (active()) {
        --s_left;
        return;
    }
    if (!s_filled) {
        return;
    }
    // (Lists recorded in the kept frames may be played a frame later.)
    scenetwin::Guard guard{};
    std::scoped_lock _{ s_mtx };
    if (++s_wait < 4) {
        return;
    }
    write(context);
    s_kept.clear();
    s_text.clear();
    s_filled = false;
}
