// Runs vr/ShaderShift.cpp over a dump of all the game's shaders (vr_shader_dump\all_shaders.bin:
// records of kind (1 byte), hash (8), size (4), bytes) and checks every altered shader:
//   * the checksum routine gives the checksum the ORIGINAL file carries (so it can be trusted);
//   * Direct3D accepts the altered shader (a device is made, and the shader created on it);
//   * the altered code disassembles.
// A few disassemblies (original and altered) are written to the output folder to be read.
//
// Build (from a VS developer prompt, in this folder):
//   cl /nologo /EHsc /std:c++20 /O2 /I ..\..\extern\vrframework\include main.cpp ..\..\extern\vrframework\src\vr\ShaderShift.cpp d3d11.lib d3dcompiler.lib
// Run:  main.exe <all_shaders.bin> <output folder>
#include "vr/ShaderShift.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <d3d11.h>
#include <d3dcompiler.h>

static std::string disassemble(const std::vector<uint8_t>& code) {
    ID3DBlob* blob = nullptr;
    if (FAILED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &blob)) || blob == nullptr) {
        return {};
    }
    std::string text((const char*)blob->GetBufferPointer(), blob->GetBufferSize());
    blob->Release();
    return text;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        printf("usage: main <all_shaders.bin> <output folder>\n");
        return 2;
    }
    FILE* f = fopen(argv[1], "rb");
    if (f == nullptr) {
        printf("cannot open %s\n", argv[1]);
        return 2;
    }
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    D3D_FEATURE_LEVEL level{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context);
    }
    printf("device: %s (level %x)\n", SUCCEEDED(hr) ? "made" : "NOT made", (unsigned)level);

    int total = 0, sum_ok = 0, sum_bad = 0;
    int done = 0, not_needed = 0, failed = 0, refused = 0, no_text = 0, original_refused = 0;
    int by_kind[128]{}, done_kind[128]{};
    int samples = 0;
    std::string reasons[32];
    int reason_count[32]{};
    for (;;) {
        char kind = 0;
        uint64_t hash = 0;
        uint32_t size = 0;
        if (fread(&kind, 1, 1, f) != 1 || fread(&hash, 8, 1, f) != 1 || fread(&size, 4, 1, f) != 1) {
            break;
        }
        std::vector<uint8_t> code(size);
        if (fread(code.data(), 1, size, f) != size) {
            break;
        }
        ++total;
        ++by_kind[kind & 127];
        uint32_t sum[4];
        shadershift::checksum(code.data(), code.size(), sum);
        if (memcmp(sum, code.data() + 4, 16) == 0) {
            ++sum_ok;
        } else {
            ++sum_bad;
        }
        if (kind == 'd' || kind == 'h') {
            // The few tessellation shaders are written out whole, to be read.
            char name[300];
            snprintf(name, sizeof(name), "%s\\tess_%c_%016llx.txt", argv[2], kind, (unsigned long long)hash);
            if (FILE* o = fopen(name, "wb")) {
                fprintf(o, "%s", disassemble(code).c_str());
                fclose(o);
            }
        }
        if (kind != 'v' && kind != 'g' && kind != 'd') {
            continue;
        }
        std::vector<uint8_t> altered{};
        const char* why = "";
        const auto result = shadershift::alter(kind, code.data(), code.size(), altered, &why);
        if (result == shadershift::NOT_NEEDED) {
            ++not_needed;
            continue;
        }
        if (result == shadershift::NOT_UNDERSTOOD) {
            ++failed;
            for (int i = 0; i < 32; ++i) {
                if (reasons[i].empty() || reasons[i] == why) {
                    reasons[i] = why;
                    ++reason_count[i];
                    break;
                }
            }
            continue;
        }
        ++done;
        ++done_kind[kind & 127];
        bool accepted = true;
        if (device != nullptr) {
            IUnknown* made = nullptr;
            HRESULT a = E_FAIL, o = E_FAIL;
            if (kind == 'v') {
                a = device->CreateVertexShader(altered.data(), altered.size(), nullptr, (ID3D11VertexShader**)&made);
            } else if (kind == 'g') {
                a = device->CreateGeometryShader(altered.data(), altered.size(), nullptr, (ID3D11GeometryShader**)&made);
            } else {
                a = device->CreateDomainShader(altered.data(), altered.size(), nullptr, (ID3D11DomainShader**)&made);
            }
            if (made != nullptr) {
                made->Release();
                made = nullptr;
            }
            if (FAILED(a)) {
                accepted = false;
                ++refused;
                // Is the original accepted on this device at all?
                if (kind == 'v') {
                    o = device->CreateVertexShader(code.data(), code.size(), nullptr, (ID3D11VertexShader**)&made);
                } else if (kind == 'g') {
                    o = device->CreateGeometryShader(code.data(), code.size(), nullptr, (ID3D11GeometryShader**)&made);
                } else {
                    o = device->CreateDomainShader(code.data(), code.size(), nullptr, (ID3D11DomainShader**)&made);
                }
                if (made != nullptr) {
                    made->Release();
                }
                if (FAILED(o)) {
                    ++original_refused;
                }
                if (refused <= 5) {
                    printf("REFUSED: %c %016llx (original %s)\n", kind, (unsigned long long)hash, FAILED(o) ? "refused too" : "accepted");
                }
            }
        }
        const bool want_sample = samples < 3 || (kind != 'v' && done_kind[kind & 127] <= 2) || (!accepted && refused <= 3);
        const std::string text = disassemble(altered);
        if (text.empty()) {
            ++no_text;
        }
        if (want_sample) {
            ++samples;
            char name[300];
            snprintf(name, sizeof(name), "%s\\%c_%016llx.txt", argv[2], kind, (unsigned long long)hash);
            if (FILE* o = fopen(name, "wb")) {
                const std::string before = disassemble(code);
                fprintf(o, "===== original =====\n%s\n===== altered (%s) =====\n%s\n", before.c_str(), accepted ? "accepted" : "REFUSED", text.c_str());
                fclose(o);
            }
        }
    }
    fclose(f);
    printf("shaders: %d (vertex %d, geometry %d, domain %d, hull %d, pixel %d, compute %d)\n", total, by_kind['v'], by_kind['g'], by_kind['d'], by_kind['h'],
           by_kind['p'], by_kind['c']);
    printf("checksum routine against the originals: %d agree, %d differ\n", sum_ok, sum_bad);
    printf("altered: %d (vertex %d, geometry %d, domain %d); not needed: %d; not understood: %d\n", done, done_kind['v'], done_kind['g'], done_kind['d'], not_needed,
           failed);
    for (int i = 0; i < 32 && !reasons[i].empty(); ++i) {
        printf("   %d x %s\n", reason_count[i], reasons[i].c_str());
    }
    printf("altered shaders refused by Direct3D: %d (of those, original refused too: %d); altered shaders that do not disassemble: %d\n", refused,
           original_refused, no_text);
    return 0;
}
