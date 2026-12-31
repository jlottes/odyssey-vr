#pragma once
#include <cstdint>

// Looks at the pixel shaders the game creates.
//  - Diagnostic: when <game folder>\vr_shader_dump.txt starts with "on", saves readable listings
//    of the shaders that can throw pixels away (vr_shader_dump folder).
//  - Fix: can take the game's "fade things that are close to the camera" code out of its material
//    shaders as they are created. Shaders are created while the game loads, so the choice is read
//    from the saved settings (vr_config.txt) when the game starts.
// The hook is always put in: it is also how the pixel shaders come to be listed (hooks/ShaderList).
struct ID3D11Device;
struct ID3D11PixelShader;

namespace shaderdump {
    // `any_device` is only used to find the function to hook.
    void install(ID3D11Device* any_device);

    struct Stats {
        bool     camera_fade_off{ false }; // near-camera fade removal active this run
        bool     dissolve_off{ false };    // dissolve removal active this run
        uint32_t shaders_seen{ 0 };
        uint32_t shaders_changed{ 0 };
        uint32_t failures{ 0 };
    };
    Stats stats();

    // The identifier (as used in the saved listings) of the game's own code for a pixel shader
    // created while the hook was in place; 0 if unknown.
    uint64_t hash_of(ID3D11PixelShader* shader);
}
