#include "hooks/ShaderList.hpp"
#include "hooks/ShaderDump.hpp"
#include "vr/ShaderShift.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <safetyhook/easy.hpp>

namespace {
    using CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                                            D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    using CreateDeviceChainFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                                 const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    using CreateShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, IUnknown**);

    bool s_on{ false };      // shader creation is being watched (always, unless it could not be hooked)
    bool s_shift{ false };   // alter vertex-stage shaders (see shift_active)
    bool s_keep{ false };    // study: every shader's code is also written to vr_shader_dump\all_shaders.bin
    std::atomic<uint32_t> s_shift_done{ 0 }, s_shift_not_needed{ 0 }, s_shift_not_understood{ 0 }, s_shift_refused{ 0 };
    std::atomic<bool> s_device_seen{ false };
    safetyhook::InlineHook s_device_hook{}, s_device_chain_hook{};
    CreateDeviceFn s_create_device{ nullptr };
    CreateDeviceChainFn s_create_device_chain{ nullptr };

    // Slots of ID3D11Device's function table: vertex, geometry, hull, domain, compute shader
    // creation. (Pixel shaders, slot 15, are hooked by ShaderDump, which calls note().)
    const int k_slots[5]{ 12, 13, 16, 17, 18 };
    const char k_kinds[5]{ 'v', 'g', 'h', 'd', 'c' };
    safetyhook::InlineHook s_hooks[5]{};
    CreateShaderFn s_orig[5]{};

    std::mutex s_mtx{};
    std::unordered_set<uint64_t> s_seen{};
    std::unordered_map<uintptr_t, uint64_t> s_objects{};
    FILE* s_file{ nullptr };
    uint64_t s_counts[128]{};
    uint64_t s_bytes{ 0 };
    int s_hooked{ 0 };
    bool s_hook_ok[5]{}; // by kind, as in k_kinds

    const GUID k_use_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x03 } };

    uint32_t rd32(const uint8_t* d, size_t pos) {
        uint32_t v;
        memcpy(&v, d + pos, 4);
        return v;
    }

    // Reads the shader's own list of the inputs it refers to.
    bool read_use(const uint8_t* d, size_t size, shaderlist::Use& use) {
        if (size < 32 || memcmp(d, "DXBC", 4) != 0) {
            return false;
        }
        const uint32_t chunks = rd32(d, 28);
        if (chunks > 64 || 32 + (size_t)chunks * 4 > size) {
            return false;
        }
        for (uint32_t i = 0; i < chunks; ++i) {
            const size_t off = rd32(d, 32 + (size_t)i * 4);
            if (off + 8 > size || memcmp(d + off, "RDEF", 4) != 0) {
                continue;
            }
            const size_t chunk_size = rd32(d, off + 4);
            const size_t base = off + 8;
            if (chunk_size < 16 || base + chunk_size > size) {
                return false;
            }
            const size_t bindings = rd32(d, base + 8);
            const size_t first = rd32(d, base + 12);
            if (bindings > 512 || first + bindings * 32 > chunk_size) {
                return false;
            }
            for (size_t k = 0; k < bindings; ++k) {
                const size_t e = base + first + k * 32;
                const uint32_t type = rd32(d, e + 4);
                const uint32_t slot = rd32(d, e + 20);
                const uint32_t count = rd32(d, e + 24);
                if (const size_t name = rd32(d, e); name < chunk_size) {
                    const char* text = (const char*)d + base + name;
                    const std::string_view s{ text, strnlen(text, chunk_size - name) };
                    if (type == 2 && slot < 128 && s.rfind("HZBFirstDownsamplePS_", 0) == 0) {
                        use.pyramid_depths[slot / 64] |= 1ull << (slot % 64);
                    }
                    if (s.rfind("SceneLuminancePass_", 0) == 0 || s.rfind("UpdateExposurePass_", 0) == 0) {
                        use.brightness = true;
                    }
                    if (s == "DeferredLightingTileRendering_CulledTileIndicesPerClass") {
                        use.squares = 1;
                    } else if (s == "TAATileRendering_TAATileIndicesPerClass") {
                        use.squares = 2;
                    }
                }
                for (uint32_t j = 0; j < (count == 0 ? 1u : count) && j < 128; ++j) {
                    const uint32_t at = slot + j;
                    switch (type) {
                    case 0: // constant buffer
                        if (at < 32) use.constants |= 1u << at;
                        break;
                    case 1: case 2: case 5: case 7: // table buffer, texture, structured buffer, raw buffer
                        if (at < 128) use.inputs[at / 64] |= 1ull << (at % 64);
                        break;
                    case 4: case 6: case 8: case 9: case 10: case 11: // the unordered-access kinds
                        if (at < 32) use.outputs |= 1u << at;
                        break;
                    default: // samplers
                        break;
                    }
                }
            }
            return true;
        }
        return false;
    }

    const GUID k_ops_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x05 } };
    const GUID k_family_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x09 } };

    // What a compute shader works on, from the names of the things it is bound to (the game's
    // shaders keep them): 3 if it moves the sea's spray along (the "volumetric foam": its Generate,
    // Simulate, Timers and the step that sizes the Simulate), 2 if one begins with "VolumetricFog",
    // 1 if one has "Clouds" in it. And for a vertex shader: 5 if it draws that spray
    // ("WaterVolumetricFoam_DrawVS..."), else nothing.
    // 6 and 7 in place of 2 and 1 if it WRITES one of the reflection cube maps ("CubeMap..." among its outputs: the
    // sky put into them, CubeMapSkyPass, which reads the clouds, and their fogging,
    // CubeMapFogParams, which takes the fog's constants). Those are steps of the cube maps' own
    // chain, whose other steps are repeated for the other eye; left to the game's eye alone they
    // made the other eye's cube maps a mixture of both (reported 2 Dec: "pulsating lighting, right
    // eye only, which seems to be gone at optimization level 1 but returns at level 2"; the log:
    // "a repeated step writes picture 128x128 ... 312 layers ... although the step that makes it
    // is left to the game's own eye").
    // 8 if it works out how much of the sun can be seen, for its glare ("SunFlareOcclusion...",
    // "SunFlareBlur..."): see scenetwin's before_dispatch.
    // `sky_test`: set to the input slot of the picture the clouds' own sorting of the screen reads
    // ("CloudsCullScreenTiles_MinMaxDepthBorder": the farthest depth in each small square), if the
    // shader has one. See scenetwin's "the shared clouds' sky test".
    const GUID k_sky_test_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x0d } };
    // `cloud_view`: the slot of the constant buffer with the view volumes the clouds' tables are
    // worked out for ("CloudsCullCacheTiles_cbuffer"). See scenetwin's "the clouds' own view".
    const GUID k_cloud_view_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x0e } };
    // `depths_down`: set if it is the step that sorts the picture of distances into small squares, nearest
    // and farthest in each ("DownscaleMaxConsts_..."): the shared fog and clouds go by what it writes.
    const GUID k_depths_down_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x10 } };
    // `fog_reach`: set to the input slot of the picture a step of the fog goes by for how far it has to be
    // worked out in each small square ("..._fogMinMaxDepthTexture"), or for how far it was, kept for
    // the next frame ("VolumeFogConvertDepthMask_DepthMaskIn"). See scenetwin's "the shared fog's reach".
    const GUID k_fog_reach_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x11 } };
    uint8_t read_family(const uint8_t* d, size_t size, int* sky_test = nullptr, int* cloud_view = nullptr, bool* depths_down = nullptr, int* fog_reach = nullptr) {
        if (size < 32 || memcmp(d, "DXBC", 4) != 0) {
            return 0;
        }
        const uint32_t chunks = rd32(d, 28);
        if (chunks > 64 || 32 + (size_t)chunks * 4 > size) {
            return 0;
        }
        for (uint32_t i = 0; i < chunks; ++i) {
            const size_t off = rd32(d, 32 + (size_t)i * 4);
            if (off + 8 > size || memcmp(d + off, "RDEF", 4) != 0) {
                continue;
            }
            const size_t chunk_size = rd32(d, off + 4);
            const size_t base = off + 8;
            if (chunk_size < 16 || base + chunk_size > size) {
                return 0;
            }
            const size_t bindings = rd32(d, base + 8);
            const size_t first = rd32(d, base + 12);
            if (bindings > 512 || first + bindings * 32 > chunk_size) {
                return 0;
            }
            uint8_t family = 0;
            bool spray = false, fog = false, spray_draw = false, cube_out = false, sun = false;
            for (size_t k = 0; k < bindings; ++k) {
                const size_t name = rd32(d, base + first + k * 32);
                if (name >= chunk_size) {
                    continue;
                }
                const char* text = (const char*)d + base + name;
                const size_t room = chunk_size - name;
                const size_t length = strnlen(text, room);
                const std::string_view s{ text, length };
                // (4, 6, 8, 9, 10, 11: the kinds of binding a compute shader writes into)
                const uint32_t kind = rd32(d, base + first + k * 32 + 4);
                if ((kind == 4 || kind == 6 || (kind >= 8 && kind <= 11)) && s.rfind("CubeMap", 0) == 0) {
                    cube_out = true;
                }
                if (s.rfind("WaterVolumetricFoam_Generate", 0) == 0 || s.rfind("WaterVolumetricFoam_Simulate", 0) == 0 || s.rfind("WaterVolumetricFoam_Timers", 0) == 0 ||
                    s.rfind("WaterVolumetricFoam_IndirectDispatch", 0) == 0) {
                    spray = true;
                }
                if (s.rfind("WaterVolumetricFoam_DrawVS", 0) == 0) {
                    spray_draw = true;
                }
                if (depths_down != nullptr && s == "DownscaleMaxConsts_MinMaxDepthOutNoSky") {
                    *depths_down = true;
                }
                if (fog_reach != nullptr && kind == 2 && (s.find("fogMinMaxDepthTexture") != std::string_view::npos || s == "VolumeFogConvertDepthMask_DepthMaskIn")) {
                    *fog_reach = (int)rd32(d, base + first + k * 32 + 20);
                }
                if (s.rfind("VolumetricFog", 0) == 0) {
                    fog = true;
                }
                if (s.rfind("SunFlareOcclusion", 0) == 0 || s.rfind("SunFlareBlur", 0) == 0) {
                    sun = true;
                }
                if (s.find("Clouds") != std::string_view::npos) {
                    family = 1;
                    if (cloud_view != nullptr && kind == 0 && s == "CloudsCullCacheTiles_cbuffer") {
                        *cloud_view = (int)rd32(d, base + first + k * 32 + 20); // (a constant buffer: its slot)
                    }
                    if (sky_test != nullptr && kind == 2 && s.find("CullScreenTiles_MinMaxDepth") != std::string_view::npos) {
                        *sky_test = (int)rd32(d, base + first + k * 32 + 20); // (a texture: where it is bound)
                    }
                }
            }
            return spray_draw ? 5 : sun ? 8 : spray ? 3 : fog ? (cube_out ? 6 : 2) : (family != 0 && cube_out ? 7 : family);
        }
        return 0;
    }
    const GUID k_shift_state_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x07 } };
    void mark_shift_state(IUnknown** out, uint8_t state) {
        if (out != nullptr && *out != nullptr) {
            static_cast<ID3D11DeviceChild*>(*out)->SetPrivateData(k_shift_state_guid, sizeof(state), &state);
        }
    }

    // Members of the game's constant buffers that depend on where the eye is, by buffer and name.
    // (From the listings of all shaders and from captured contents. The main
    // camera block, PassParams, is not here: SceneTwin changes it as a whole.)
    struct Known {
        const char* buffer;
        const char* member;
        uint8_t kind;
        uint8_t previous;
        uint32_t count{ 0 };        // VIEW_PLANES: how many planes
        uint32_t fixed_offset{ 0 }; // used when `member` is nullptr: the place in the buffer, whatever the members are called
    };
    // How this table is checked: tools/analysis/shaders/eye_buffers.py on a five-frame recording made
    // with the eyes alternating lists every member that differs between the frames and is not here.
    const Known k_known[]{
        { "ShadowMaskStabilization_cbuffer", "SSToWS", shaderlist::TO_WORLD, 0 },
        { "ShadowMaskStabilization_cbuffer", "LastSSToWS", shaderlist::TO_WORLD, 1 },
        { "NewSSLRShared_cbuffer", "worldToProj", shaderlist::FROM_WORLD, 0 },
        { "NewSSLRShared_cbuffer", "prevWorldToProj", shaderlist::FROM_WORLD, 1 },
        { "VolumetricFogAllParamsCustomLayout_cbuffer", "EyePositionWS", shaderlist::POSITION, 0 },
        { "VolumetricFogAllParams_cbuffer", "EyePositionWS", shaderlist::POSITION, 0 },
        // Added 29 Nov (twelfth run), each checked on recorded left and right frames:
        // the fog's screen -> world matrix (11 compute steps a frame use it);
        { "VolumetricFogAllParamsCustomLayout_cbuffer", "SSToWS", shaderlist::TO_WORLD, 0 },
        { "VolumetricFogAllParams_cbuffer", "SSToWS", shaderlist::TO_WORLD, 0 },
        // the boxes of the indoor areas, as planes relative to the eye: read by the step that works out
        // per pixel how far inside an indoor area it is (the lighting fades the sky's light by it;
        // left as the game's eye's they sat one eye-distance aside in the added eye: soft bands along
        // walls and corners that differed between the eyes), by its tile sorting, and by the fog;
        { "GIIndoorVolumes_cbuffer", "Planes", shaderlist::VIEW_PLANES, 0, 256 },
        { "VolumetricFogLightCullMask_cbuffer", "Planes", shaderlist::VIEW_PLANES, 0, 256 },
        // the boxes of the local reflection probes (inner and outer, 21 x 6 planes each) that the
        // lighting's tile sorting tests. The shadow ranges' planes before them (offset 16..784) do NOT
        // follow the eye in the recordings and are left alone.
        { "DeferredLightingTileClassification_cbuffer", nullptr, shaderlist::VIEW_PLANES, 0, 252, 784 },
        // the capsules that stand for people's limbs in the soft shadow figures cast on what is near
        // them ("DOAO"). The step that sorts them into blocks of 32 pixels (DOAOBinPass) has them
        // relative to the eye; the step that shades (DOAOPass) has them in the world and needs
        // nothing. Left as the game's eye's, the other eye sorted them one eye-distance aside and
        // the shadow was cut off along the blocks' edges. (Read from the shaders and checked on
        // The author's saved frame of 10 Dec: the game's eye's view of the 14 world-space capsules is
        // the sorting step's table to within half a millimetre.)
        { "DOAOBinPass_cbuffer", "capsuleP0", shaderlist::VIEW_POINTS, 0, 128 },
        { "DOAOBinPass_cbuffer", "capsuleP1", shaderlist::VIEW_POINTS, 0, 128 },
        // the place of the camera that the depth pyramid was drawn from. The game's culling (which
        // things, and which groups of 64 triangles, are hidden behind others) puts each thing
        // into that pyramid with this place and ViewProjectionNoTranslation, which is the same
        // for both eyes. The other eye's culling reads the other eye's own pyramid: left with the
        // game's eye's place, it looked one eye-distance aside in it, and beside every edge where
        // the depth jumps it took things for hidden that were not. Only the colour pass tests so
        // (the depth pass before it has the test switched off: ZScaleBias 0), so those things
        // were in the other eye's depth and not in its colour: black. Single studs of a temple's
        // pillars at world scale 5 (10 Dec; 400 pixels at one place, none in the game's
        // eye, none at world scale 1). The record gave the place as the camera's to the
        // millimetre. (MiscCullingConsts is left as it is: the edges of the view and the choice
        // of a thing's level of detail stay the game's eye's for both.) The other half of it is
        // in SceneTwin.cpp, "culling of the eye's own": what the other eye's pyramid is made from.
        { "HZBConsts_cbuffer", "ViewTranslation", shaderlist::PYRAMID_POSITION, 0 },
        { "VolumetricFogLightCullMask_cbuffer", "WorldToViewMatrix", shaderlist::FROM_WORLD, 0 },
        { "VolumetricFogLightCullMask_cbuffer", "ViewToWorldMatrix", shaderlist::TO_WORLD, 0 },
        { "ClusteredParticleCullingData_cbuffer", "worldToClusterSpaceView", shaderlist::FROM_WORLD, 0 },
        { "ClusteredParticleCullingData_cbuffer", "clusterSpaceViewToWorld", shaderlist::TO_WORLD, 0 },
        { "GIIntersectVolumes_cbuffer", "ViewSpaceToWorldSpace", shaderlist::TO_WORLD, 0 },
        { "UnderwaterPrePassConsts_cbuffer", "InvViewProj", shaderlist::TO_WORLD, 0 },
        { "InstanceParams_cbuffer", "worldViewProj", shaderlist::OBJECT_TO_CLIP, 0 },
        { "InstanceParams_cbuffer", "worldViewProjPrevFrame", shaderlist::OBJECT_TO_CLIP, 1 },
    };

    // Members that the game works out from the angle and the shape of its camera and not from the
    // projection matrix, so that they are right only while the view reaches as far up as down.
    // Found by recording the same place with the view centred and not (tools/analysis/view_shape.py,
    // 30 Dec) and comparing with what the matrices in the camera block say; every other member that
    // depends on the view's shape was right.
    struct Centred {
        const char* buffer;
        const char* member;
        uint8_t kind;
    };
    const Centred k_centred[]{
        { "VolumetricFogAllParamsCustomLayout_cbuffer", "SSToWS", shaderlist::VIEW_MATRIX },
        { "VolumetricFogAllParams_cbuffer", "SSToWS", shaderlist::VIEW_MATRIX },
        { "ShadowMaskStabilization_cbuffer", "SSToWS", shaderlist::VIEW_MATRIX },
        { "ShadowMaskStabilization_cbuffer", "LastSSToWS", shaderlist::VIEW_MATRIX },
        // Under water the haze and how much sky reaches it are worked out in cells of their own (64 x 64 across the picture).
        // (reported 31 Dec: dark steps above the edges of rocks. Called InvViewProj, but it is the same kind of matrix.)
        { "UnderwaterIrradianceConsts_cbuffer", "InvViewProj", shaderlist::VIEW_MATRIX },
        { "UnderwaterVolumetricSkyVisConsts_cbuffer", "InvViewProj", shaderlist::VIEW_MATRIX },
        // And before anything else is drawn, a grid is drawn into the distances: how far one can see through the water, cell by
        // cell, by last frame's haze. (A drawing step: the vertex shader places the grid by this matrix.)
        { "UnderwaterPrePassConsts_cbuffer", "InvViewProj", shaderlist::VIEW_MATRIX },
        { "VolumetricFogLightingUpscale_cbuffer", "SSToLastFrameSS", shaderlist::HISTORY_MATRIX },
        { "VolumetricFogSunSkyLighting_cbuffer", "SSToLastFrameSS", shaderlist::HISTORY_MATRIX },
        { "CombineCloudsTexture_cbuffer", "SSToLastFrameSS", shaderlist::HISTORY_MATRIX },
        { "DeferredLightingTileClassification_cbuffer", "tileIDToTileFrustum", shaderlist::TILES },
        { "GIIntersectVolumesHi_cbuffer", "ThreadToVSHi", shaderlist::TILES },
        { "DOAOBinPass_cbuffer", "threadToVS", shaderlist::TILES },
    };
    // (Two in the game, 31 Dec. By address: an address used again for another shader only costs a second look.)
    std::atomic<const void*> s_centred_vertex[8]{};
    std::atomic<uint32_t> s_centred_vertices{ 0 };
    const GUID k_centred_guid{ 0x7b1d3c52, 0x3a0e, 0x4c57, { 0x9a, 0x21, 0x55, 0x10, 0x8e, 0x4f, 0xa7, 0x0f } };

    // (Several of these sit in a structure inside the buffer's structure: looked for at any depth.)
    void find_centred(ID3D11ShaderReflectionType* type, const char* name, UINT offset, const char* buffer, uint8_t slot, int depth, shaderlist::CentredPlaces& out) {
        D3D11_SHADER_TYPE_DESC td{};
        if (type == nullptr || FAILED(type->GetDesc(&td)) || depth > 4) {
            return;
        }
        if (td.Class == D3D_SVC_STRUCT) {
            for (UINT m = 0; m < td.Members && td.Elements == 0; ++m) {
                auto* member = type->GetMemberTypeByIndex(m);
                D3D11_SHADER_TYPE_DESC md{};
                if (member != nullptr && SUCCEEDED(member->GetDesc(&md))) {
                    find_centred(member, type->GetMemberTypeName(m), offset + md.Offset, buffer, slot, depth + 1, out);
                }
            }
            return;
        }
        for (const auto& k : k_centred) {
            if (name != nullptr && strcmp(k.buffer, buffer) == 0 && strcmp(k.member, name) == 0 && out.count < std::size(out.at) && offset < 65536) {
                out.at[out.count++] = { slot, k.kind, (uint16_t)offset };
                if (strncmp(k.buffer, "Underwater", 10) == 0) {
                    out.haze = 1;
                }
            }
        }
    }

    // Looks the known members up in the shader's own description of its constant buffers.
    void read_camera_ops(const void* bytecode, size_t size, shaderlist::CameraOps& out, shaderlist::CentredPlaces& centred) {
        Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection{};
        if (FAILED(D3DReflect(bytecode, size, __uuidof(ID3D11ShaderReflection), (void**)reflection.GetAddressOf())) || reflection == nullptr) {
            return;
        }
        D3D11_SHADER_DESC desc{};
        if (FAILED(reflection->GetDesc(&desc))) {
            return;
        }
        for (UINT i = 0; i < desc.ConstantBuffers; ++i) {
            auto* buffer = reflection->GetConstantBufferByIndex(i);
            D3D11_SHADER_BUFFER_DESC bd{};
            if (buffer == nullptr || FAILED(buffer->GetDesc(&bd)) || bd.Name == nullptr) {
                continue;
            }
            bool wanted = false;
            for (const auto& k : k_known) {
                wanted = wanted || strcmp(k.buffer, bd.Name) == 0;
            }
            for (const auto& k : k_centred) {
                wanted = wanted || strcmp(k.buffer, bd.Name) == 0;
            }
            if (!wanted) {
                continue;
            }
            D3D11_SHADER_INPUT_BIND_DESC bind{};
            if (FAILED(reflection->GetResourceBindingDescByName(bd.Name, &bind)) || bind.BindPoint >= 14) {
                continue;
            }
            for (const auto& k : k_known) {
                if (k.member == nullptr && strcmp(k.buffer, bd.Name) == 0 && out.count < 12) {
                    out.ops[out.count++] = { (uint8_t)bind.BindPoint, k.kind, k.previous, 0, k.fixed_offset, k.count };
                }
            }
            const auto add = [&](const char* member, UINT offset, bool used) {
                if (member == nullptr || !used) {
                    return;
                }
                for (const auto& k : k_known) {
                    if (k.member != nullptr && strcmp(k.buffer, bd.Name) == 0 && strcmp(k.member, member) == 0 && out.count < 12) {
                        out.ops[out.count++] = { (uint8_t)bind.BindPoint, k.kind, k.previous, 0, offset, k.count };
                    }
                }
            };
            for (UINT v = 0; v < bd.Variables; ++v) {
                auto* variable = buffer->GetVariableByIndex(v);
                D3D11_SHADER_VARIABLE_DESC vd{};
                if (variable == nullptr || FAILED(variable->GetDesc(&vd))) {
                    continue;
                }
                const bool used = (vd.uFlags & D3D_SVF_USED) != 0;
                auto* type = variable->GetType();
                if (used) {
                    find_centred(type, vd.Name, vd.StartOffset, bd.Name, (uint8_t)bind.BindPoint, 0, centred);
                }
                D3D11_SHADER_TYPE_DESC td{};
                if (type != nullptr && SUCCEEDED(type->GetDesc(&td)) && td.Class == D3D_SVC_STRUCT) {
                    // The game keeps a buffer's values in one structure: the members are inside it.
                    for (UINT m = 0; m < td.Members; ++m) {
                        auto* member_type = type->GetMemberTypeByIndex(m);
                        D3D11_SHADER_TYPE_DESC md{};
                        if (member_type != nullptr && SUCCEEDED(member_type->GetDesc(&md))) {
                            add(type->GetMemberTypeName(m), vd.StartOffset + md.Offset, used);
                        }
                    }
                } else {
                    add(vd.Name, vd.StartOffset, used);
                }
            }
        }
    }

    uint64_t fnv1a(const void* data, size_t size) {
        uint64_t h = 1469598103934665603ull;
        const auto* p = (const uint8_t*)data;
        for (size_t i = 0; i < size; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    std::wstring game_dir() {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring s{ path };
        const auto slash = s.find_last_of(L"\\/");
        return slash == std::wstring::npos ? L"." : s.substr(0, slash);
    }

    bool switched_on(const wchar_t* file = L"\\vr_shader_dump.txt") {
        FILE* f = _wfopen((game_dir() + file).c_str(), L"rb");
        if (f == nullptr) {
            return false;
        }
        char buf[8]{};
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        return n >= 2 && (buf[0] == 'o' || buf[0] == 'O') && (buf[1] == 'n' || buf[1] == 'N');
    }

    template <int K> HRESULT STDMETHODCALLTYPE h_create(ID3D11Device* device, const void* bytecode, SIZE_T size, ID3D11ClassLinkage* linkage, IUnknown** out) {
        // Vertex, geometry and domain shaders: the altered version is created in place of the game's
        // (see vr/ShaderShift.hpp). Everything else about the shader is noted from the original.
        const char kind = k_kinds[K];
        uint8_t state = 0;
        if (s_shift && (kind == 'v' || kind == 'g' || kind == 'd') && bytecode != nullptr && size >= 32 && size < (64u << 20) && out != nullptr) {
            std::vector<uint8_t> altered{};
            const auto result = shadershift::alter(kind, bytecode, size, altered);
            if (result == shadershift::DONE) {
                const HRESULT made = s_orig[K](device, altered.data(), altered.size(), linkage, out);
                if (SUCCEEDED(made)) {
                    ++s_shift_done;
                    shaderlist::note(kind, bytecode, size, (ID3D11DeviceChild*)*out);
                    mark_shift_state(out, 1);
                    return made;
                }
                ++s_shift_refused; // Direct3D would not have it: the game's own is used
                state = 3;
            } else if (result == shadershift::NOT_NEEDED) {
                ++s_shift_not_needed;
                state = 2;
            } else {
                ++s_shift_not_understood;
                state = 3;
            }
        }
        const HRESULT hr = s_orig[K](device, bytecode, size, linkage, out);
        if (SUCCEEDED(hr) && bytecode != nullptr && size >= 32 && size < (64u << 20)) {
            shaderlist::note(k_kinds[K], bytecode, size, out != nullptr ? (ID3D11DeviceChild*)*out : nullptr);
        }
        if (SUCCEEDED(hr) && state != 0) {
            mark_shift_state(out, state);
        }
        return hr;
    }

    void* handler(int k) {
        switch (k) {
        case 0: return (void*)&h_create<0>;
        case 1: return (void*)&h_create<1>;
        case 2: return (void*)&h_create<2>;
        case 3: return (void*)&h_create<3>;
        default: return (void*)&h_create<4>;
        }
    }

    // The game (or anyone) has made a graphics device: hook shader creation through it.
    void on_device(ID3D11Device* device) {
        if (device == nullptr || s_device_seen.exchange(true)) {
            return;
        }
        auto vtable = *(void***)device;
        for (int k = 0; k < 5; ++k) {
            s_hooks[k] = safetyhook::create_inline(vtable[k_slots[k]], handler(k), safetyhook::InlineHook::StartDisabled);
            s_orig[k] = s_hooks[k] ? s_hooks[k].original<CreateShaderFn>() : nullptr;
            if (!s_hooks[k] || s_orig[k] == nullptr || !s_hooks[k].enable()) {
                s_hooks[k] = {};
                continue;
            }
            ++s_hooked;
            s_hook_ok[k] = true;
        }
        // Pixel shaders: the existing hook, put in place now instead of five seconds in.
        shaderdump::install(device);
    }

    HRESULT WINAPI h_create_device(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* levels, UINT level_count,
                                   UINT sdk, ID3D11Device** device, D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
        const HRESULT hr = s_create_device(adapter, type, software, flags, levels, level_count, sdk, device, level, context);
        if (SUCCEEDED(hr) && device != nullptr && *device != nullptr) {
            on_device(*device);
        }
        return hr;
    }

    HRESULT WINAPI h_create_device_chain(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* levels,
                                         UINT level_count, UINT sdk, const DXGI_SWAP_CHAIN_DESC* chain_desc, IDXGISwapChain** chain, ID3D11Device** device,
                                         D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
        const HRESULT hr = s_create_device_chain(adapter, type, software, flags, levels, level_count, sdk, chain_desc, chain, device, level, context);
        if (SUCCEEDED(hr) && device != nullptr && *device != nullptr) {
            on_device(*device);
        }
        return hr;
    }
}

void shaderlist::install_early() {
    // Always: drawing the world for the other eye needs to know of every shader what it reads and
    // where the eye is in its constants, and needs the vertex-stage shaders altered. (Until 3 Dec
    // this was switched on by vr_shader_dump.txt and vr_shader_shift.txt in the game folder.)
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    if (d3d11 == nullptr) {
        return;
    }
    s_on = true;
    s_shift = true;
    s_keep = switched_on(); // the study aid: keep the code too
    if (void* target = (void*)GetProcAddress(d3d11, "D3D11CreateDevice")) {
        s_device_hook = safetyhook::create_inline(target, (void*)&h_create_device, safetyhook::InlineHook::StartDisabled);
        s_create_device = s_device_hook ? s_device_hook.original<CreateDeviceFn>() : nullptr;
        if (!s_device_hook || s_create_device == nullptr || !s_device_hook.enable()) {
            s_device_hook = {};
        }
    }
    if (void* target = (void*)GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain")) {
        s_device_chain_hook = safetyhook::create_inline(target, (void*)&h_create_device_chain, safetyhook::InlineHook::StartDisabled);
        s_create_device_chain = s_device_chain_hook ? s_device_chain_hook.original<CreateDeviceChainFn>() : nullptr;
        if (!s_device_chain_hook || s_create_device_chain == nullptr || !s_device_chain_hook.enable()) {
            s_device_chain_hook = {};
        }
    }
}

bool shaderlist::active() {
    return s_on;
}

bool shaderlist::shift_active() {
    // The altered shaders exist only if the creation of the kinds that are altered (vertex,
    // geometry, domain) was hooked at the moment the game made its graphics device (on_device).
    return s_on && s_shift && s_device_seen.load() && s_hook_ok[0] && s_hook_ok[1] && s_hook_ok[3];
}

std::string shaderlist::shift_summary() {
    if (!shift_active()) {
        char text[200]{};
        snprintf(text, sizeof(text), "vertex shaders are not being altered (shader creation could not be watched when the game started: %s, %d of 5 functions hooked)",
                 s_device_seen.load() ? "the game's graphics device was seen" : "the game's graphics device was never seen being made", s_hooked);
        return text;
    }
    char text[240]{};
    snprintf(text, sizeof(text), "vertex-stage shaders altered so far: %u; not needing it: %u; not understood: %u; refused by Direct3D: %u", s_shift_done.load(),
             s_shift_not_needed.load(), s_shift_not_understood.load(), s_shift_refused.load());
    return text;
}

void shaderlist::note(char kind, const void* bytecode, size_t size, ID3D11DeviceChild* object) {
    if (!s_on || bytecode == nullptr) {
        return;
    }
    const uint64_t hash = fnv1a(bytecode, size);
    if (object != nullptr) {
        Use use{};
        if (read_use((const uint8_t*)bytecode, size, use)) {
            object->SetPrivateData(k_use_guid, sizeof(use), &use); // lives and dies with the shader object
        }
        CameraOps ops{};
        CentredPlaces centred{};
        read_camera_ops(bytecode, size, ops, centred);
        if (ops.count != 0) {
            object->SetPrivateData(k_ops_guid, sizeof(ops), &ops);
        }
        if (centred.count != 0 && (kind == 'c' || (kind == 'v' && centred.haze != 0))) {
            object->SetPrivateData(k_centred_guid, sizeof(centred), &centred);
            if (kind == 'v' && !maybe_centred_vertex(object)) {
                s_centred_vertex[s_centred_vertices.fetch_add(1, std::memory_order_relaxed) % std::size(s_centred_vertex)].store(object, std::memory_order_relaxed);
            }
        }
        if (kind == 'c' || kind == 'v') {
            int sky_test = -1, cloud_view = -1, fog_reach = -1;
            bool depths_down = false;
            const uint8_t family = read_family((const uint8_t*)bytecode, size, &sky_test, &cloud_view, &depths_down, &fog_reach);
            if (kind == 'c' && depths_down) {
                const uint8_t yes = 1;
                object->SetPrivateData(k_depths_down_guid, sizeof(yes), &yes);
            }
            if (family != 0 && (kind == 'c') == (family != 5)) {
                object->SetPrivateData(k_family_guid, sizeof(family), &family);
                if (kind == 'c' && family == 1 && sky_test >= 0 && sky_test < 128) {
                    const uint8_t slot = (uint8_t)sky_test;
                    object->SetPrivateData(k_sky_test_guid, sizeof(slot), &slot);
                }
                if (kind == 'c' && family == 2 && fog_reach >= 0 && fog_reach < 128) {
                    const uint8_t slot = (uint8_t)fog_reach;
                    object->SetPrivateData(k_fog_reach_guid, sizeof(slot), &slot);
                }
                if (kind == 'c' && cloud_view >= 0 && cloud_view < 14) {
                    const uint8_t slot = (uint8_t)cloud_view;
                    object->SetPrivateData(k_cloud_view_guid, sizeof(slot), &slot);
                }
            }
        }
    }
    std::scoped_lock _{ s_mtx };
    if (object != nullptr) {
        s_objects[(uintptr_t)object] = hash;
    }
    if (!s_seen.insert(hash).second) {
        return;
    }
    ++s_counts[(unsigned char)kind & 127];
    s_bytes += size;
    if (!s_keep) {
        return;
    }
    if (s_file == nullptr) {
        const auto dir = game_dir() + L"\\vr_shader_dump";
        CreateDirectoryW(dir.c_str(), nullptr);
        s_file = _wfopen((dir + L"\\all_shaders.bin").c_str(), L"wb");
        if (s_file == nullptr) {
            return;
        }
    }
    const uint32_t size32 = (uint32_t)size;
    fwrite(&kind, 1, 1, s_file);
    fwrite(&hash, sizeof(hash), 1, s_file);
    fwrite(&size32, sizeof(size32), 1, s_file);
    fwrite(bytecode, 1, size, s_file);
    fflush(s_file);
}

bool shaderlist::use_of(ID3D11DeviceChild* shader, Use& out) {
    if (!s_on || shader == nullptr) {
        return false;
    }
    UINT size = sizeof(out);
    return SUCCEEDED(shader->GetPrivateData(k_use_guid, &size, &out)) && size == sizeof(out);
}

bool shaderlist::camera_ops_of(ID3D11DeviceChild* shader, CameraOps& out) {
    if (!s_on || shader == nullptr) {
        return false;
    }
    UINT size = sizeof(out);
    return SUCCEEDED(shader->GetPrivateData(k_ops_guid, &size, &out)) && size == sizeof(out) && out.count != 0;
}

bool shaderlist::centred_places_of(ID3D11DeviceChild* shader, CentredPlaces& out) {
    if (!s_on || shader == nullptr) {
        return false;
    }
    UINT size = sizeof(out);
    return SUCCEEDED(shader->GetPrivateData(k_centred_guid, &size, &out)) && size == sizeof(out) && out.count != 0;
}

bool shaderlist::maybe_centred_vertex(const void* shader) {
    for (const auto& known : s_centred_vertex) {
        const void* p = known.load(std::memory_order_relaxed);
        if (p == nullptr) {
            return false; // (filled from the front)
        }
        if (p == shader) {
            return true;
        }
    }
    return false;
}

int shaderlist::shift_state_of(ID3D11DeviceChild* shader) {
    if (shader == nullptr) {
        return 0;
    }
    uint8_t state = 0;
    UINT size = sizeof(state);
    return SUCCEEDED(shader->GetPrivateData(k_shift_state_guid, &size, &state)) && size == sizeof(state) ? state : 0;
}

int shaderlist::family_of(ID3D11DeviceChild* shader) {
    if (!s_on || shader == nullptr) {
        return 0;
    }
    uint8_t family = 0;
    UINT size = sizeof(family);
    return SUCCEEDED(shader->GetPrivateData(k_family_guid, &size, &family)) && size == sizeof(family) ? family : 0;
}

int shaderlist::sky_test_input_of(ID3D11DeviceChild* shader) {
    if (!s_on || shader == nullptr) {
        return -1;
    }
    uint8_t slot = 0;
    UINT size = sizeof(slot);
    return SUCCEEDED(shader->GetPrivateData(k_sky_test_guid, &size, &slot)) && size == sizeof(slot) ? slot : -1;
}

int shaderlist::fog_reach_input_of(ID3D11DeviceChild* shader) {
    if (!s_on || shader == nullptr) {
        return -1;
    }
    uint8_t slot = 0;
    UINT size = sizeof(slot);
    return SUCCEEDED(shader->GetPrivateData(k_fog_reach_guid, &size, &slot)) && size == sizeof(slot) ? slot : -1;
}

bool shaderlist::sorts_depths(ID3D11DeviceChild* shader) {
    if (!s_on || shader == nullptr) {
        return false;
    }
    uint8_t yes = 0;
    UINT size = sizeof(yes);
    return SUCCEEDED(shader->GetPrivateData(k_depths_down_guid, &size, &yes)) && size == sizeof(yes) && yes == 1;
}

int shaderlist::cloud_view_input_of(ID3D11DeviceChild* shader) {
    if (!s_on || shader == nullptr) {
        return -1;
    }
    uint8_t slot = 0;
    UINT size = sizeof(slot);
    return SUCCEEDED(shader->GetPrivateData(k_cloud_view_guid, &size, &slot)) && size == sizeof(slot) ? slot : -1;
}

uint64_t shaderlist::hash_of(ID3D11DeviceChild* shader) {
    if (!s_on || shader == nullptr) {
        return 0;
    }
    std::scoped_lock _{ s_mtx };
    const auto it = s_objects.find((uintptr_t)shader);
    return it != s_objects.end() ? it->second : 0;
}

std::string shaderlist::summary() {
    if (!s_on) {
        return "shader creation is not being watched (it could not be hooked when the game started)";
    }
    std::scoped_lock _{ s_mtx };
    char text[300]{};
    snprintf(text, sizeof(text),
             "shader listing: device creation hooked %s, %d of 5 creation functions hooked; seen so far: %llu vertex, %llu pixel, %llu compute, %llu "
             "other shaders (%llu MB)%s",
             s_device_seen.load() ? "and a device seen" : "but no device seen yet", s_hooked, (unsigned long long)s_counts['v'],
             (unsigned long long)s_counts['p'], (unsigned long long)s_counts['c'],
             (unsigned long long)(s_counts['g'] + s_counts['h'] + s_counts['d']), (unsigned long long)(s_bytes >> 20),
             s_keep ? "; their code is kept in vr_shader_dump\\all_shaders.bin" : "");
    return text;
}
