// Runs vr/MarkerPaint.cpp outside the game, on this PC's graphics card: markers from a file over a
// real saved depth picture. Driven by test.py in this folder.
//   markerpaint_test <markers.rgba> <w> <h> <depth.bin, 8 bytes a pixel (format 19)> <dw> <dh> <outlined.bin or -> <frames> <out.rgba>
//                    <lens x> <lens y> <near plane> <drawn from: right up back> <other eye: right up back> [marks.bin]
// The markers' file holds one or more pictures one after the other; frame i uses picture i (the
// last one from then on). marks.bin: what the game has told about the markers (markerpaint::Mark). Every frame's two pictures are written out: the game's eye's, the other's.
#include "vr/MarkerPaint.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <d3d11.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

static std::vector<char> file(const char* name) {
    std::vector<char> v;
    if (FILE* f = fopen(name, "rb")) {
        fseek(f, 0, SEEK_END);
        v.resize((size_t)_ftelli64(f));
        fseek(f, 0, SEEK_SET);
        fread(v.data(), 1, v.size(), f);
        fclose(f);
    }
    return v;
}

int main(int argc, char** argv) {
    if (argc < 19) return 2;
    const UINT w = atoi(argv[2]), h = atoi(argv[3]), dw = atoi(argv[5]), dh = atoi(argv[6]);
    markerpaint::Eyes eyes{};
    eyes.lens_x = (float)atof(argv[10]); eyes.lens_y = (float)atof(argv[11]); eyes.near_plane = (float)atof(argv[12]);
    for (int i = 0; i < 3; ++i) { eyes.drawn_from[i] = (float)atof(argv[13 + i]); eyes.other[i] = (float)atof(argv[16 + i]); }
    const int frames = atoi(argv[8]);
    const auto told = argc > 19 ? file(argv[19]) : std::vector<char>{};
    const auto pictures = file(argv[1]), deep = file(argv[4]), people = file(argv[7]);
    const size_t one = (size_t)w * h * 4;
    if (pictures.size() < one || deep.size() < (size_t)dw * dh * 8) { printf("files too small\n"); return 2; }
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> now, later;
    UINT flags = 0;
#ifdef CHECKED
    flags = D3D11_CREATE_DEVICE_DEBUG;
#endif
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &now))) { printf("no device\n"); return 3; }
    device->CreateDeferredContext(0, &later);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = dw; d.Height = dh; d.MipLevels = d.ArraySize = 1; d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{ deep.data(), dw * 8, 0 };
    ComPtr<ID3D11Texture2D> depth, markers, back;
    if (FAILED(device->CreateTexture2D(&d, &init, &depth))) { printf("no depth\n"); return 3; }
    ComPtr<ID3D11Texture2D> outlined;
    if (people.size() >= (size_t)dw * dh * 8) { init.pSysMem = people.data(); device->CreateTexture2D(&d, &init, &outlined); }
    d.Width = w; d.Height = h; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    device->CreateTexture2D(&d, nullptr, &markers);
    ComPtr<ID3D11ShaderResourceView> srv;
    device->CreateShaderResourceView(markers.Get(), nullptr, &srv);
    d.BindFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    device->CreateTexture2D(&d, nullptr, &back);
    // Something of "the game's" selected for compute steps, to see that it is put back.
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> theirs;
    device->CreateBuffer(&bd, nullptr, &theirs);
    FILE* out = fopen(argv[9], "wb");
    double total = 0; int timed = 0;
    for (int i = 0; i < frames; ++i) {
        const size_t at = std::min<size_t>(i, pictures.size() / one - 1);
        now->UpdateSubresource(markers.Get(), 0, nullptr, pictures.data() + at * one, w * 4, 0);
        D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP, 0 }, jd{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        ComPtr<ID3D11Query> a, b, j;
        device->CreateQuery(&qd, &a); device->CreateQuery(&qd, &b); device->CreateQuery(&jd, &j);
        ComPtr<ID3D11CommandList> list;
        auto* buffer = theirs.Get();
        auto* input = srv.Get();
        later->CSSetConstantBuffers(0, 1, &buffer);
        later->CSSetShaderResources(1, 1, &input);
        later->End(a.Get());
        const auto moved = markerpaint::run(later.Get(), srv.Get(), w, h, depth.Get(), outlined.Get(), eyes,
                                            (const markerpaint::Mark*)told.data(), (unsigned)(told.size() / sizeof(markerpaint::Mark)));
        later->End(b.Get());
        ComPtr<ID3D11Buffer> kept; ComPtr<ID3D11ShaderResourceView> kept_in; ComPtr<ID3D11UnorderedAccessView> none;
        later->CSGetConstantBuffers(0, 1, &kept);
        later->CSGetShaderResources(1, 1, &kept_in);
        later->CSGetUnorderedAccessViews(5, 1, &none);
        if (kept != theirs || kept_in != srv || none != nullptr) { printf("settings NOT put back\n"); return 4; }
        if (moved.here == nullptr || moved.there == nullptr) { printf("failed: %s\n", markerpaint::trouble()); return 4; }
        later->FinishCommandList(FALSE, &list);
        now->Begin(j.Get());
        now->ExecuteCommandList(list.Get(), FALSE);
        now->End(j.Get());
        UINT64 t0 = 0, t1 = 0; D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        while (now->GetData(j.Get(), &dj, sizeof(dj), 0) != S_OK) {}
        while (now->GetData(a.Get(), &t0, 8, 0) != S_OK) {}
        while (now->GetData(b.Get(), &t1, 8, 0) != S_OK) {}
        if (!dj.Disjoint && i > 0) { total += (double)(t1 - t0) / dj.Frequency * 1000; ++timed; }
        for (auto* one_eye : { moved.here, moved.there }) {
            ComPtr<ID3D11Resource> r;
            one_eye->GetResource(&r);
            now->CopyResource(back.Get(), r.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            now->Map(back.Get(), 0, D3D11_MAP_READ, 0, &m);
            for (UINT y = 0; y < h; ++y) fwrite((char*)m.pData + (size_t)y * m.RowPitch, 1, w * 4, out);
            now->Unmap(back.Get(), 0);
        }
        const auto rep = markerpaint::report(now.Get());
        if (i == frames - 1) printf("report: %u found, %u told, %u outlined, %u in plain view, %u too large, %.2f to %.2f px between the eyes\n", rep.found, rep.told, rep.outlined, rep.people, rep.too_large, rep.least, rep.most);
    }
    fclose(out);
    printf("card time %.3f ms a frame (%d frames)\n", timed ? total / timed : 0.0, timed);
    return 0;
}
