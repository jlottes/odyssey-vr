#include "vr/PostFx.hpp"

#include <cstring>
#include <mutex>
#include <unordered_map>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    // A compact FXAA-style filter: find the local contrast from four diagonal samples, estimate
    // the edge direction from them, and blend a few samples along that direction. Colours are
    // handled in display (gamma) space; in_linear / out_linear convert at the ends when the
    // texture formats do that conversion in hardware.
    const char* k_shader = R"(
Texture2D tex : register(t0);
SamplerState smp : register(s0);
cbuffer cb : register(b0) { float2 rcp; float in_linear; float out_linear; };

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float3 tap(float2 uv) {
    float3 c = tex.SampleLevel(smp, uv, 0).rgb;
    return in_linear > 0.5 ? pow(saturate(c), 1.0 / 2.2) : c;
}

float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }

float4 ps_main(VSOut i) : SV_Target {
    float2 uv = i.uv;
    float3 m = tap(uv);
    float lM = luma(m);
    float lNW = luma(tap(uv + float2(-0.5, -0.5) * rcp));
    float lNE = luma(tap(uv + float2( 0.5, -0.5) * rcp));
    float lSW = luma(tap(uv + float2(-0.5,  0.5) * rcp));
    float lSE = luma(tap(uv + float2( 0.5,  0.5) * rcp));

    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    float3 result = m;

    if (lMax - lMin > max(0.0312, lMax * 0.125)) {
        float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
        float reduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
        float scale = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
        dir = clamp(dir * scale, -8.0, 8.0) * rcp;

        float3 a = 0.5 * (tap(uv + dir * (1.0 / 3.0 - 0.5)) + tap(uv + dir * (2.0 / 3.0 - 0.5)));
        float3 b = a * 0.5 + 0.25 * (tap(uv - dir * 0.5) + tap(uv + dir * 0.5));
        float lB = luma(b);
        result = (lB < lMin || lB > lMax) ? a : b;
    }

    if (out_linear > 0.5) {
        result = pow(saturate(result), 2.2);
    }
    return float4(result, 1.0);
}
)";

    struct Constants {
        float rcp[2];
        float in_linear;
        float out_linear;
    };

    struct Target {
        ComPtr<ID3D11RenderTargetView> view{};
        bool linear_out{ false };
    };

    struct Source {
        ComPtr<ID3D11ShaderResourceView> view{};
        bool linear_in{ false };
    };

    std::mutex s_mtx{};
    bool s_ready{ false };
    bool s_failed{ false };
    ComPtr<ID3D11VertexShader> s_vs{};
    ComPtr<ID3D11PixelShader> s_ps{};
    ComPtr<ID3D11SamplerState> s_sampler{};
    ComPtr<ID3D11RasterizerState> s_raster{};
    ComPtr<ID3D11BlendState> s_blend{};
    ComPtr<ID3D11DepthStencilState> s_depth{};
    ComPtr<ID3D11Buffer> s_constants{};
    std::unordered_map<ID3D11Texture2D*, Source> s_sources{};
    std::unordered_map<ID3D11Texture2D*, Target> s_targets{};
    // A picture of ours that a shader can read, for a source that cannot be read as it is (the
    // game's own finished picture, which is one eye's whenever both eyes are drawn: until 26 Dec
    // that eye was handed over unsmoothed and nothing said so).
    ComPtr<ID3D11Texture2D> s_readable{};
    // Said once each in the log: smoothing at work on a picture as it is, on a copy, not possible.
    bool s_said[3]{};

    // Typed view format for a texture format, and whether hardware converts to/from linear.
    bool view_format(DXGI_FORMAT in, DXGI_FORMAT& out, bool& linear) {
        linear = false;
        switch (in) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM: out = DXGI_FORMAT_R8G8B8A8_UNORM; return true;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: out = in; linear = true; return true;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM: out = DXGI_FORMAT_B8G8R8A8_UNORM; return true;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: out = in; linear = true; return true;
        default: return false;
        }
    }

    bool initialize(ID3D11Device* device) {
        if (s_ready || s_failed) {
            return s_ready;
        }
        s_failed = true; // cleared at the end

        ComPtr<ID3DBlob> vs_blob{}, ps_blob{}, errors{};
        if (FAILED(D3DCompile(k_shader, strlen(k_shader), "postfx", nullptr, nullptr, "vs_main", "vs_4_0", 0, 0, &vs_blob, &errors)) ||
            FAILED(D3DCompile(k_shader, strlen(k_shader), "postfx", nullptr, nullptr, "ps_main", "ps_4_0", 0, 0, &ps_blob, &errors))) {
            spdlog::error("[PostFx] shader compile failed: {}", errors ? (const char*)errors->GetBufferPointer() : "unknown");
            return false;
        }
        if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &s_vs)) ||
            FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &s_ps))) {
            return false;
        }

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_DEPTH_STENCIL_DESC dd{};
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = sizeof(Constants);
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

        if (FAILED(device->CreateSamplerState(&sd, &s_sampler)) || FAILED(device->CreateRasterizerState(&rd, &s_raster)) ||
            FAILED(device->CreateBlendState(&bd, &s_blend)) || FAILED(device->CreateDepthStencilState(&dd, &s_depth)) ||
            FAILED(device->CreateBuffer(&cd, nullptr, &s_constants))) {
            return false;
        }

        s_failed = false;
        s_ready = true;
        spdlog::info("[PostFx] edge-smoothing pass ready");
        return true;
    }
}

void postfx::reset() {
    std::scoped_lock _{ s_mtx };
    s_sources.clear();
    s_targets.clear();
    s_readable.Reset();
}

bool postfx::fxaa(ID3D11DeviceContext* context, ID3D11Texture2D* source, ID3D11Texture2D* dest) {
    if (context == nullptr || source == nullptr || dest == nullptr) {
        return false;
    }

    std::scoped_lock _{ s_mtx };

    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    if (device == nullptr || !initialize(device.Get())) {
        return false;
    }

    D3D11_TEXTURE2D_DESC src_desc{}, dst_desc{};
    source->GetDesc(&src_desc);
    dest->GetDesc(&dst_desc);
    DXGI_FORMAT view_as{};
    bool linear{};
    if ((dst_desc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0 || src_desc.SampleDesc.Count != 1 || dst_desc.SampleDesc.Count != 1 ||
        !view_format(src_desc.Format, view_as, linear) || !view_format(dst_desc.Format, view_as, linear)) {
        if (!s_said[2]) {
            s_said[2] = true;
            spdlog::warn("[PostFx] \"Smooth jagged edges\" is ticked and CANNOT be done: a picture of {}x{}, format {}, {} samples, into one of format {} (bind 0x{:x}). "
                         "The picture is handed over as it is.",
                         src_desc.Width, src_desc.Height, (int)src_desc.Format, src_desc.SampleDesc.Count, (int)dst_desc.Format, dst_desc.BindFlags);
        }
        return false;
    }
    const bool copied = (src_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0;
    if (copied) {
        // A shader cannot read it (the game's own finished picture): copied first into one that can.
        D3D11_TEXTURE2D_DESC have{};
        if (s_readable != nullptr) {
            s_readable->GetDesc(&have);
        }
        if (s_readable == nullptr || have.Width != src_desc.Width || have.Height != src_desc.Height || have.Format != src_desc.Format ||
            have.MipLevels != src_desc.MipLevels || have.ArraySize != src_desc.ArraySize) {
            if (s_readable != nullptr) {
                s_sources.erase(s_readable.Get());
                s_readable.Reset();
            }
            D3D11_TEXTURE2D_DESC d = src_desc;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            d.CPUAccessFlags = 0;
            d.MiscFlags = 0;
            if (FAILED(device->CreateTexture2D(&d, nullptr, &s_readable))) {
                return false;
            }
        }
        context->CopyResource(s_readable.Get(), source);
        source = s_readable.Get();
        source->GetDesc(&src_desc);
    }
    if (!s_said[copied ? 1 : 0]) {
        s_said[copied ? 1 : 0] = true;
        spdlog::info("[PostFx] \"Smooth jagged edges\" at work on a picture of {}x{}, format {}{}", src_desc.Width, src_desc.Height, (int)src_desc.Format,
                     copied ? " (the game's own finished picture: a shader cannot read it, so it is copied first)" : " (read as it is)");
    }

    auto& src = s_sources[source];
    if (src.view == nullptr) {
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        if (!view_format(src_desc.Format, vd.Format, src.linear_in)) {
            s_sources.erase(source);
            return false;
        }
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(source, &vd, &src.view))) {
            s_sources.erase(source);
            return false;
        }
    }

    auto& dst = s_targets[dest];
    if (dst.view == nullptr) {
        D3D11_RENDER_TARGET_VIEW_DESC vd{};
        if (!view_format(dst_desc.Format, vd.Format, dst.linear_out)) {
            s_targets.erase(dest);
            return false;
        }
        vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateRenderTargetView(dest, &vd, &dst.view))) {
            s_targets.erase(dest);
            return false;
        }
    }

    // --- save the game's pipeline state we are about to touch ---
    ID3D11RenderTargetView* old_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* old_dsv{};
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs, &old_dsv);
    UINT vp_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT old_vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    context->RSGetViewports(&vp_count, old_vps);
    ComPtr<ID3D11RasterizerState> old_rs{};
    context->RSGetState(&old_rs);
    ComPtr<ID3D11BlendState> old_blend{};
    FLOAT old_blend_factor[4]{};
    UINT old_sample_mask{};
    context->OMGetBlendState(&old_blend, old_blend_factor, &old_sample_mask);
    ComPtr<ID3D11DepthStencilState> old_depth{};
    UINT old_stencil_ref{};
    context->OMGetDepthStencilState(&old_depth, &old_stencil_ref);
    ComPtr<ID3D11ShaderResourceView> old_srv{};
    context->PSGetShaderResources(0, 1, &old_srv);
    ComPtr<ID3D11SamplerState> old_sampler{};
    context->PSGetSamplers(0, 1, &old_sampler);
    ComPtr<ID3D11Buffer> old_cb{};
    context->PSGetConstantBuffers(0, 1, &old_cb);
    ComPtr<ID3D11PixelShader> old_ps{};
    ComPtr<ID3D11VertexShader> old_vs{};
    ComPtr<ID3D11GeometryShader> old_gs{};
    ComPtr<ID3D11HullShader> old_hs{};
    ComPtr<ID3D11DomainShader> old_ds{};
    context->PSGetShader(&old_ps, nullptr, nullptr);
    context->VSGetShader(&old_vs, nullptr, nullptr);
    context->GSGetShader(&old_gs, nullptr, nullptr);
    context->HSGetShader(&old_hs, nullptr, nullptr);
    context->DSGetShader(&old_ds, nullptr, nullptr);
    D3D11_PRIMITIVE_TOPOLOGY old_topology{};
    context->IAGetPrimitiveTopology(&old_topology);
    ComPtr<ID3D11InputLayout> old_layout{};
    context->IAGetInputLayout(&old_layout);

    // --- draw ---
    Constants constants{ { 1.0f / (float)src_desc.Width, 1.0f / (float)src_desc.Height }, src.linear_in ? 1.0f : 0.0f, dst.linear_out ? 1.0f : 0.0f };
    context->UpdateSubresource(s_constants.Get(), 0, nullptr, &constants, 0, 0);

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)dst_desc.Width, (float)dst_desc.Height, 0.0f, 1.0f };
    ID3D11RenderTargetView* rtv = dst.view.Get();
    context->OMSetRenderTargets(1, &rtv, nullptr);
    context->RSSetViewports(1, &vp);
    context->RSSetState(s_raster.Get());
    const FLOAT blend_factor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
    context->OMSetBlendState(s_blend.Get(), blend_factor, 0xFFFFFFFF);
    context->OMSetDepthStencilState(s_depth.Get(), 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(s_vs.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(s_ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = src.view.Get();
    context->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* sampler = s_sampler.Get();
    context->PSSetSamplers(0, 1, &sampler);
    ID3D11Buffer* cb = s_constants.Get();
    context->PSSetConstantBuffers(0, 1, &cb);
    context->Draw(3, 0);

    // --- restore ---
    ID3D11ShaderResourceView* restore_srv = old_srv.Get();
    context->PSSetShaderResources(0, 1, &restore_srv);
    ID3D11SamplerState* restore_sampler = old_sampler.Get();
    context->PSSetSamplers(0, 1, &restore_sampler);
    ID3D11Buffer* restore_cb = old_cb.Get();
    context->PSSetConstantBuffers(0, 1, &restore_cb);
    context->PSSetShader(old_ps.Get(), nullptr, 0);
    context->VSSetShader(old_vs.Get(), nullptr, 0);
    context->GSSetShader(old_gs.Get(), nullptr, 0);
    context->HSSetShader(old_hs.Get(), nullptr, 0);
    context->DSSetShader(old_ds.Get(), nullptr, 0);
    context->IASetPrimitiveTopology(old_topology);
    context->IASetInputLayout(old_layout.Get());
    context->OMSetDepthStencilState(old_depth.Get(), old_stencil_ref);
    context->OMSetBlendState(old_blend.Get(), old_blend_factor, old_sample_mask);
    context->RSSetState(old_rs.Get());
    context->RSSetViewports(vp_count, old_vps);
    context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_rtvs, old_dsv);
    for (auto* view : old_rtvs) {
        if (view != nullptr) {
            view->Release();
        }
    }
    if (old_dsv != nullptr) {
        old_dsv->Release();
    }

    return true;
}
