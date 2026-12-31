#include "vr/MotionFix.hpp"

#include <cmath>
#include <cstring>
#include <mutex>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    const char* k_shader =
#include "MotionFix.hlsl"
        ;

    struct Constants {
        float size[4];
        float warp[4];
    };

    std::mutex s_mtx{};
    bool s_ready{ false };
    bool s_failed{ false };
    ComPtr<ID3D11VertexShader> s_vs{};
    ComPtr<ID3D11PixelShader> s_ps_motion_fix{};
    ComPtr<ID3D11RasterizerState> s_raster{};
    ComPtr<ID3D11BlendState> s_blend{};
    ComPtr<ID3D11DepthStencilState> s_ds_none{};
    ComPtr<ID3D11Buffer> s_constants{};

    bool compile(ID3D11Device* device, const char* entry, ComPtr<ID3D11PixelShader>& out) {
        ComPtr<ID3DBlob> blob{}, errors{};
        if (FAILED(D3DCompile(k_shader, strlen(k_shader), "motionfix", nullptr, nullptr, entry, "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors))) {
            spdlog::error("[MotionFix] {} did not compile: {}", entry, errors ? (const char*)errors->GetBufferPointer() : "unknown");
            return false;
        }
        return SUCCEEDED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &out));
    }

    bool initialize(ID3D11Device* device) {
        if (s_ready || s_failed) {
            return s_ready;
        }
        s_failed = true; // cleared at the end

        ComPtr<ID3DBlob> vs_blob{}, errors{};
        if (FAILED(D3DCompile(k_shader, strlen(k_shader), "motionfix", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs_blob, &errors))) {
            spdlog::error("[MotionFix] vertex shader did not compile: {}", errors ? (const char*)errors->GetBufferPointer() : "unknown");
            return false;
        }
        if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &s_vs))) {
            return false;
        }
        if (!compile(device, "ps_motion_fix", s_ps_motion_fix)) {
            return false;
        }

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        D3D11_DEPTH_STENCIL_DESC none{};
        if (FAILED(device->CreateRasterizerState(&rd, &s_raster)) || FAILED(device->CreateBlendState(&bd, &s_blend)) ||
            FAILED(device->CreateDepthStencilState(&none, &s_ds_none))) {
            return false;
        }
        D3D11_BUFFER_DESC cd{};
        cd.ByteWidth = sizeof(Constants);
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&cd, nullptr, &s_constants))) {
            return false;
        }

        s_failed = false;
        s_ready = true;
        spdlog::info("[MotionFix] shaders ready");
        return true;
    }

    bool depth_formats(DXGI_FORMAT f, DXGI_FORMAT& read_depth, DXGI_FORMAT& read_stencil, DXGI_FORMAT& write) {
        switch (f) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            read_depth = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            read_stencil = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
            write = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            return true;
        case DXGI_FORMAT_R24G8_TYPELESS:
            read_depth = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            read_stencil = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
            write = DXGI_FORMAT_D24_UNORM_S8_UINT;
            return true;
        default:
            return false;
        }
    }

    // Saves the parts of the context's drawing state these passes touch, and puts them back.
    struct StateGuard {
        ID3D11DeviceContext* context;
        ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* dsv{};
        ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
        UINT vp_count{ D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE };
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        ComPtr<ID3D11RasterizerState> rs{};
        ComPtr<ID3D11BlendState> blend{};
        FLOAT blend_factor[4]{};
        UINT sample_mask{};
        ComPtr<ID3D11DepthStencilState> depth{};
        UINT stencil_ref{};
        ID3D11ShaderResourceView* srvs[7]{};
        ID3D11Buffer* cbs[2]{};
        ComPtr<ID3D11PixelShader> ps{};
        ComPtr<ID3D11VertexShader> vs{};
        ComPtr<ID3D11GeometryShader> gs{};
        ComPtr<ID3D11HullShader> hs{};
        ComPtr<ID3D11DomainShader> ds{};
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        ComPtr<ID3D11InputLayout> layout{};

        explicit StateGuard(ID3D11DeviceContext* c) : context{ c } {
            context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
            // Unordered-access outputs selected alongside the pictures, if any (asked for
            // separately, so that whatever this call makes of the slots the pictures occupy, the
            // pictures themselves are already safely noted).
            context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
            context->RSGetViewports(&vp_count, vps);
            context->RSGetState(&rs);
            context->OMGetBlendState(&blend, blend_factor, &sample_mask);
            context->OMGetDepthStencilState(&depth, &stencil_ref);
            context->PSGetShaderResources(0, 7, srvs);
            context->PSGetConstantBuffers(0, 2, cbs);
            context->PSGetShader(&ps, nullptr, nullptr);
            context->VSGetShader(&vs, nullptr, nullptr);
            context->GSGetShader(&gs, nullptr, nullptr);
            context->HSGetShader(&hs, nullptr, nullptr);
            context->DSGetShader(&ds, nullptr, nullptr);
            context->IAGetPrimitiveTopology(&topology);
            context->IAGetInputLayout(&layout);
        }

        ~StateGuard() {
            ID3D11ShaderResourceView* none[7]{};
            context->PSSetShaderResources(0, 7, none);
            // Outputs first (they may be what the inputs below must not collide with), unordered-
            // access outputs included if the game had any selected alongside its pictures.
            int first_uav = -1, last_uav = -1;
            for (int i = 0; i < (int)D3D11_PS_CS_UAV_REGISTER_COUNT; ++i) {
                if (uavs[i] != nullptr) {
                    first_uav = first_uav < 0 ? i : first_uav;
                    last_uav = i;
                }
            }
            if (first_uav >= 0) {
                const UINT keep[D3D11_PS_CS_UAV_REGISTER_COUNT]{ 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF };
                context->OMSetRenderTargetsAndUnorderedAccessViews((UINT)first_uav, rtvs, dsv, (UINT)first_uav, (UINT)(last_uav - first_uav + 1), &uavs[first_uav], keep);
            } else {
                context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
            }
            context->PSSetShaderResources(0, 7, srvs);
            context->PSSetConstantBuffers(0, 2, cbs);
            context->PSSetShader(ps.Get(), nullptr, 0);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->GSSetShader(gs.Get(), nullptr, 0);
            context->HSSetShader(hs.Get(), nullptr, 0);
            context->DSSetShader(ds.Get(), nullptr, 0);
            context->IASetPrimitiveTopology(topology);
            context->IASetInputLayout(layout.Get());
            context->OMSetDepthStencilState(depth.Get(), stencil_ref);
            context->OMSetBlendState(blend.Get(), blend_factor, sample_mask);
            context->RSSetState(rs.Get());
            if (vp_count != 0) {
                context->RSSetViewports(vp_count, vps);
            }
            for (auto* v : rtvs) {
                if (v != nullptr) v->Release();
            }
            if (dsv != nullptr) dsv->Release();
            for (auto* v : uavs) {
                if (v != nullptr) v->Release();
            }
            for (auto* v : srvs) {
                if (v != nullptr) v->Release();
            }
            for (auto* b : cbs) {
                if (b != nullptr) b->Release();
            }
        }
    };

    // One full-screen pass. Inputs come off first: one pass's output is the next one's input, and
    // a picture the game has selected for drawing into cannot be read until it is deselected.
    void pass(ID3D11DeviceContext* context, ID3D11PixelShader* ps, ID3D11RenderTargetView* target, ID3D11DepthStencilView* depth_target,
              ID3D11DepthStencilState* depth_state, UINT width, UINT height, ID3D11ShaderResourceView* const* inputs) {
        ID3D11ShaderResourceView* none[7]{};
        context->PSSetShaderResources(0, 7, none);
        context->OMSetRenderTargets(1, &target, depth_target);
        context->OMSetDepthStencilState(depth_state, 0xFF);
        const D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f };
        context->RSSetViewports(1, &vp);
        context->PSSetShader(ps, nullptr, 0);
        context->PSSetShaderResources(0, 7, inputs);
        context->Draw(3, 0);
    }
}

bool motionfix::fix(ID3D11DeviceContext* context, ID3D11Texture2D* depth, float shift_per_depth, ID3D11Texture2D* motion, ID3D11Texture2D* twin, float eye_distances) {
    if (context == nullptr || depth == nullptr || motion == nullptr || twin == nullptr) {
        return false;
    }
    std::scoped_lock _{ s_mtx };
    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    D3D11_TEXTURE2D_DESC dd{}, md{};
    depth->GetDesc(&dd);
    motion->GetDesc(&md);
    DXGI_FORMAT read_depth{}, read_stencil{}, write_depth{};
    if (device == nullptr || !initialize(device.Get()) || md.Format != DXGI_FORMAT_R8G8B8A8_UNORM || md.Width != dd.Width || md.Height != dd.Height ||
        !depth_formats(dd.Format, read_depth, read_stencil, write_depth)) {
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipLevels = 1;
    vd.Format = read_depth;
    ComPtr<ID3D11ShaderResourceView> depth_srv{}, motion_srv{};
    ComPtr<ID3D11RenderTargetView> twin_rtv{};
    if (FAILED(device->CreateShaderResourceView(depth, &vd, &depth_srv)) || FAILED(device->CreateShaderResourceView(motion, nullptr, &motion_srv)) ||
        FAILED(device->CreateRenderTargetView(twin, nullptr, &twin_rtv))) {
        return false;
    }
    StateGuard guard{ context };
    Constants c{};
    c.size[0] = (float)dd.Width;
    c.size[1] = (float)dd.Height;
    c.size[2] = 1.0f / (float)dd.Width;
    c.size[3] = 1.0f / (float)dd.Height;
    c.warp[0] = std::fabs(shift_per_depth);
    c.warp[1] = shift_per_depth < 0.0f ? -1.0f : 1.0f;
    c.warp[2] = eye_distances;
    context->UpdateSubresource(s_constants.Get(), 0, nullptr, &c, 0, 0);
    context->RSSetState(s_raster.Get());
    const FLOAT blend_factor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
    context->OMSetBlendState(s_blend.Get(), blend_factor, 0xFFFFFFFF);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(s_vs.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* cbs[1]{ s_constants.Get() };
    context->PSSetConstantBuffers(0, 1, cbs);
    ID3D11ShaderResourceView* inputs[7]{ depth_srv.Get(), nullptr, nullptr, motion_srv.Get(), nullptr };
    pass(context, s_ps_motion_fix.Get(), twin_rtv.Get(), nullptr, s_ds_none.Get(), dd.Width, dd.Height, inputs);
    ID3D11ShaderResourceView* none[7]{};
    context->PSSetShaderResources(0, 7, none);
    ID3D11RenderTargetView* no_target = nullptr;
    context->OMSetRenderTargets(1, &no_target, nullptr);
    return true;
}

bool motionfix::first_sample(ID3D11DeviceContext* context, ID3D11Texture2D* picture, ID3D11Texture2D** out) {
    // A shader of its own, compiled when first asked for: a mistake in it cannot stop the others.
    static const char k_code[] =
        "Texture2DMS<float4> ms_tex : register(t0);\n"
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "float4 ps_first(VSOut i) : SV_Target { return ms_tex.Load(int2(i.pos.xy), 0); }\n";
    static ComPtr<ID3D11PixelShader> s_ps_first{};
    static bool s_first_tried = false;
    if (context == nullptr || picture == nullptr || out == nullptr) {
        return false;
    }
    std::scoped_lock _{ s_mtx };
    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    D3D11_TEXTURE2D_DESC d{};
    picture->GetDesc(&d);
    if (device == nullptr || !initialize(device.Get()) || d.SampleDesc.Count <= 1 || d.ArraySize != 1 || (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) {
        return false;
    }
    if (!s_first_tried) {
        s_first_tried = true;
        ComPtr<ID3DBlob> blob{}, errors{};
        if (FAILED(D3DCompile(k_code, strlen(k_code), "motionfix_first", nullptr, nullptr, "ps_first", "ps_5_0", 0, 0, &blob, &errors)) ||
            FAILED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &s_ps_first))) {
            spdlog::error("[MotionFix] ps_first did not compile: {}", errors ? (const char*)errors->GetBufferPointer() : "unknown");
            s_ps_first.Reset();
        }
    }
    if (s_ps_first == nullptr) {
        return false;
    }
    DXGI_FORMAT read_depth{}, read_stencil{}, write_depth{};
    const bool is_depth = depth_formats(d.Format, read_depth, read_stencil, write_depth);
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    vd.Format = is_depth ? read_depth : d.Format;
    D3D11_TEXTURE2D_DESC od{};
    od.Width = d.Width;
    od.Height = d.Height;
    od.MipLevels = 1;
    od.ArraySize = 1;
    od.Format = is_depth ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
    od.SampleDesc.Count = 1;
    od.Usage = D3D11_USAGE_DEFAULT;
    od.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11ShaderResourceView> srv{};
    ComPtr<ID3D11Texture2D> plain{};
    ComPtr<ID3D11RenderTargetView> rtv{};
    if (FAILED(device->CreateShaderResourceView(picture, &vd, &srv)) || FAILED(device->CreateTexture2D(&od, nullptr, &plain)) ||
        FAILED(device->CreateRenderTargetView(plain.Get(), nullptr, &rtv))) {
        return false;
    }
    {
        StateGuard guard{ context };
        context->RSSetState(s_raster.Get());
        const FLOAT blend_factor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
        context->OMSetBlendState(s_blend.Get(), blend_factor, 0xFFFFFFFF);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(s_vs.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        ID3D11ShaderResourceView* inputs[7]{ srv.Get() };
        pass(context, s_ps_first.Get(), rtv.Get(), nullptr, s_ds_none.Get(), d.Width, d.Height, inputs);
        ID3D11ShaderResourceView* none[7]{};
        context->PSSetShaderResources(0, 7, none);
        ID3D11RenderTargetView* no_target = nullptr;
        context->OMSetRenderTargets(1, &no_target, nullptr);
    }
    *out = plain.Detach();
    return true;
}
