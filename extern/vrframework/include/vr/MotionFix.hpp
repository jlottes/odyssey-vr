#pragma once

// Two small full-picture passes of the mod's own, for the eye the mod adds (hooks/SceneTwin.hpp).
//
// The solid world is drawn once for each eye. The game's shaders also write a "motion picture" (how
// far each point moved on the screen since the previous frame), and for the added eye they write
// it with the game's own eye's previous camera in it. fix() puts those values right.
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace motionfix {
    // Writes `motion`, the game's motion picture as drawn for the added eye, into `twin` with its
    // values put right for that eye (see ps_motion_fix in MotionFix.hlsl). `depth` is that eye's
    // depth. shift_per_depth: how far a point sits to the side in the added eye, in pixels per unit
    // of depth value (signed). eye_distances: how many times the distance between the eyes is
    // added. Immediate context; its drawing state is left as it was found. False if it could not.
    bool fix(ID3D11DeviceContext* context, ID3D11Texture2D* depth, float shift_per_depth, ID3D11Texture2D* motion, ID3D11Texture2D* twin,
             float eye_distances);

    // Study aid: the first sample of every pixel of a multisampled picture, as a new plain picture
    // (R32_FLOAT for a depth, RGBA16F otherwise), so that it can be read back and saved.
    bool first_sample(ID3D11DeviceContext* context, ID3D11Texture2D* picture, ID3D11Texture2D** out);
}
