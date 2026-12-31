R"hlsl(
// The first and last lines of this file make it a text literal for MotionFix.cpp, which includes
// it. It is compiled when the game runs: a mistake shows as "[MotionFix] ... did not compile" in
// vrframework.log, and the other eye's motion picture is then left as the game's shaders drew it.
Texture2D<float>  depth_tex   : register(t0);   // the second eye's own scene depth
Texture2D<float4> src_tex     : register(t3);   // the motion picture as drawn for the second eye

cbuffer cb : register(b0) {
    float4 size;    // width, height, 1/width, 1/height
    float4 warp;    // x: the eye-to-eye shift in pixels per unit of depth value (positive), y: its direction (+1 / -1),
                    // z: how many eye-distances to add (see ps_motion_fix)
};

// The game's motion picture: how far the point at a pixel has moved on the screen since the previous
// frame (this place - previous place, in fractions of the screen), x and y each in 12 bits on a
// fourth-root curve:  R = x code >> 4,  G = (x code & 15) << 4 | y code >> 8,  B = y code & 255
// (The fourth channel, the game's own note of the change in depth, is carried as it is.)
float2 motion_of(float4 v) {
    uint r = (uint)(v.r * 255.0 + 0.5), g = (uint)(v.g * 255.0 + 0.5), b = (uint)(v.b * 255.0 + 0.5);
    float ex = ((float)((r << 4) | (g >> 4)) - 2047.0) / 2047.0;
    float ey = ((float)(((g & 15) << 8) | b) - 2047.0) / 2047.0;
    return float2(sign(ex) * ex * ex * ex * ex / 5.0, sign(ey) * ey * ey * ey * ey / 5.0);
}

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

// A motion picture that was DRAWN for the second eye (the solid world is drawn for both eyes): only
// the values change, each pixel in place. A point at depth value z sits shift * z columns further
// along in the second eye.
// Measured 29 Nov (head still, the game drawing the same eye every frame): the game's shaders
// take "this place" from where the point is drawn - for the second eye that is one eye-distance
// along, shift * z columns - and "the previous place" from the game's previous camera. So the
// value drawn is (second eye now) - (the game's previous eye), and what has to be added is a
// whole number of eye-distances, `warp.z` of them:
//   the game draws the same eye every frame (the second eye's previous picture is its own): -1
//   the eyes change places every frame (its previous picture is the game's eye of this frame,
//   and the game's previous camera was this second eye's): +1
float4 ps_motion_fix(VSOut i) : SV_Target {
    int2 p = int2(i.pos.xy);
    float4 v = src_tex.Load(int3(p, 0));
    float z = depth_tex.Load(int3(p, 0));
    uint g = (uint)(v.g * 255.0 + 0.5);
    float dx = motion_of(v).x + warp.z * warp.x * warp.y * z * size.z;
    float cx = sign(dx) * pow(5.0 * abs(dx), 0.25);
    uint code = (uint)(clamp(cx, -1.0, 1.0) * 2047.0 + 2047.0 + 0.5);
    return float4((float)(code >> 4) / 255.0, (float)(((code & 15) << 4) | (g & 15)) / 255.0, v.b, v.a);
}
)hlsl"
