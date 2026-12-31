#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Alters the game's compiled vertex-stage shaders so that the position they put out can be moved
// sideways by a value the mod supplies (branch two-pass: the solid world drawn for both eyes).
//
// The two eyes look the same way through the same lens, so the other eye's picture of a point is
// the first eye's with a constant added to the position's x (and y) BEFORE the divide by w. The
// altered shader therefore ends with
//
//     position.xy = position.xy + shift.xy
//
// where `shift` is the first value of a constant buffer in a slot the game does not use
// (k_slot). With nothing in that slot the value reads as zero and the shader behaves as before, so
// altered shaders can be used for all the game's drawing; only while the mod plays a command list
// for the second eye does the slot hold the eye-to-eye shift.
//
// How: writes to the position output are turned into writes to a new temporary; before every
// return (and, in geometry shaders, before every emitted vertex) the temporary is copied to the
// output and the shift added. The container's checksum is worked out again.
//
// Nothing here needs Direct3D; tools/shadershift_test runs it over a dump of all the game's shaders.
namespace shadershift {
    constexpr unsigned k_slot = 13;

    enum Result {
        DONE,        // `out` holds the altered shader
        NOT_NEEDED,  // it puts out no position, or it is handed one that was already moved
        NOT_UNDERSTOOD       // not understood; `out` is empty and the shader must be used as it is
    };

    // kind: 'v' vertex, 'g' geometry, 'd' domain shader.
    Result alter(char kind, const void* bytecode, size_t size, std::vector<uint8_t>& out, const char** why = nullptr);

    // The checksum Direct3D expects in bytes 4..19 of a compiled shader of `size` bytes.
    void checksum(const uint8_t* data, size_t size, uint32_t out[4]);
}
