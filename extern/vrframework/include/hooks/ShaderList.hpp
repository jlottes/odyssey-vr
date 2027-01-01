#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// Watches EVERY shader the game creates, from the moment its graphics device is made: remembers
// which shader object came from which code and what that code reads, and alters the vertex-stage
// shaders (vr/ShaderShift.hpp). Drawing the world for the other eye depends on both, so this is
// always on; nothing in the game folder is needed for it.
//
// The rest of the mod starts five seconds after the game does, and by then the game has created
// the shaders of its lighting, compute and post-effect steps. This module is started at once
// instead.
//
// Study aid, only when <game folder>\vr_shader_dump.txt starts with "on": the code of every shader
// is also kept in <game folder>\vr_shader_dump\all_shaders.bin, a run of records
//     char kind ('v' vertex, 'p' pixel, 'g' geometry, 'h' hull, 'd' domain, 'c' compute),
//     uint64 identifier (FNV-1a of the code), uint32 size, the code.
// tools/analysis/shaders reads it.
struct ID3D11DeviceChild;

namespace shaderlist {
    // Call first thing when the mod's library is loaded.
    void install_early();
    bool active();
    // A shader was created from `bytecode` (the game's own, before any change the mod makes).
    void note(char kind, const void* bytecode, size_t size, ID3D11DeviceChild* object);
    // Which input slots a shader's code really refers to (from the description the shader carries
    // of its own inputs). The game keeps a number of shared tables selected for every step whether
    // the shader uses them or not; this tells the two apart.
    struct Use {
        uint64_t inputs[2]{};      // one bit per shader-resource slot (0..127)
        uint32_t constants{ 0 };   // one bit per constant-buffer slot
        uint32_t outputs{ 0 };     // one bit per unordered-access slot
        // one bit per input slot of the depth pyramid's first step that takes a depth picture
        // (a texture named "HZBFirstDownsamplePS_..."); see scenetwin's "culling of the eye's own"
        uint64_t pyramid_depths[2]{};
        // The shader is one of the game's two steps that measure the scene's brightness for its
        // exposure (something it is bound to is named "SceneLuminancePass_..." or
        // "UpdateExposurePass_..."); see scenetwin's "the brightness is measured once".
        bool brightness{ false };
        // A vertex shader that places the screen's 16-pixel squares out of a list: 1 for the lighting
        // ("DeferredLightingTileRendering_CulledTileIndicesPerClass"), 2 for the smoothing over time
        // ("TAATileRendering_TAATileIndicesPerClass"); see scenetwin's "the corners the lenses hide".
        uint8_t squares{ 0 };
    };
    // False if the shader was created before the listing was running (or the listing is off).
    bool use_of(ID3D11DeviceChild* shader, Use& out);
    // Places in a shader's constant buffers (other than the game's main camera block) that hold
    // values depending on where the eye is, found by name from the shader's own description.
    // The second pass changes them to the other eye's (hooks/SceneTwin.cpp).
    enum CameraKind : uint8_t {
        TO_WORLD = 1,      // 4x4, something -> world (the eye's position is in it)
        FROM_WORLD = 2,    // 4x4, world -> something that starts from the eye
        POSITION = 3,      // the eye's position
        OBJECT_TO_CLIP = 4, // 4x4, an object's own space -> the screen
        VIEW_PLANES = 5,    // `count` planes (normal, distance) given in the view's own axes, i.e. relative to the eye
        VIEW_POINTS = 6,    // `count` points (x, y, z and a fourth number that is left alone) given in the view's own axes
        PYRAMID_POSITION = 7 // the place of the camera the depth pyramid was drawn from (changed like POSITION, while the culling is each eye's own)
    };
    struct CameraOp {
        uint8_t slot;      // constant-buffer slot
        uint8_t kind;
        uint8_t previous;  // 1: the value belongs to the previous frame (whose other eye is the opposite one)
        uint8_t pad;
        uint32_t offset;   // bytes from the start of the buffer
        uint32_t count;    // VIEW_PLANES: how many planes
    };
    struct CameraOps {
        uint32_t count{ 0 };
        CameraOp ops[12]{};
    };
    // False if the shader has none (or was created before the listing was running).
    bool camera_ops_of(ID3D11DeviceChild* shader, CameraOps& out);
    // Altering the game's vertex-stage shaders as they are created, so that the position they put out
    // can be moved sideways by a value the mod supplies (vr/ShaderShift.hpp). Always on (false only
    // if shader creation could not be watched at start-up).
    bool shift_active();
    std::string shift_summary();
    // What became of a vertex, geometry or domain shader: 0 not known (made before the mod was
    // looking, or the altering is off), 1 altered, 2 left alone because it puts out no position of
    // its own, 3 left alone though it should have been altered (not understood, or refused).
    int shift_state_of(ID3D11DeviceChild* shader);
    // Places in a COMPUTE shader's constant buffers (and in one kind of vertex shader's: `haze`) that the game fills as if the middle of the view
    // were straight ahead, whatever the projection says (see scenetwin::set_view_reach).
    enum CentredKind : uint8_t {
        TILES = 1,         // float4: where the first tile begins (across, down), a tile's size (tangents)
        VIEW_MATRIX = 2,   // 4x4, place in the picture and distance -> world
        HISTORY_MATRIX = 3 // 4x4, the same -> the place in last frame's picture
    };
    struct CentredPlaces {
        uint32_t count{ 0 };
        uint32_t haze{ 0 }; // 1: of the haze under water ("Underwater...")
        struct {
            uint8_t slot; // constant-buffer slot
            uint8_t kind;
            uint16_t offset;
        } at[6]{};
    };
    bool centred_places_of(ID3D11DeviceChild* shader, CentredPlaces& out);
    // A VERTEX shader that has such places, told by its address alone (asked for every object drawn under water).
    bool maybe_centred_vertex(const void* shader);
    // The identifier of the code a shader object was created from; 0 if it was not seen.
    uint64_t hash_of(ID3D11DeviceChild* shader);
    // What a COMPUTE shader works on, by the names in its own description: 1 the clouds, 2 the
    // volumetric fog, 8 how much of the sun is seen (for its glare), 0 anything else (or a shader
    // not seen being made). The rest of the numbers: read_family in ShaderList.cpp.
    int family_of(ID3D11DeviceChild* shader);
    // For the clouds' compute shader that sorts the screen into blocks with and without sky: the
    // input slot of the depth picture it judges by; -1 for every other shader.
    int sky_test_input_of(ID3D11DeviceChild* shader);
    // For the fog's compute shaders that go by how far there is anything to be seen in each small
    // square: the input slot of the picture that says so; -1 for every other shader.
    int fog_reach_input_of(ID3D11DeviceChild* shader);
    // For the clouds' compute shader that picks which pieces of their tables are worked out: the
    // slot of the constant buffer with the view volumes it picks by; -1 for every other shader.
    int cloud_view_input_of(ID3D11DeviceChild* shader);
    // Is it the compute shader that sorts the picture of distances into small squares (the nearest and
    // the farthest in each, with and without the sky)?
    bool sorts_depths(ID3D11DeviceChild* shader);
    std::string summary();
}
