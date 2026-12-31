#include "vr/MarkerPaint.hpp"

#include <cstring>
#include <mutex>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <spdlog/spdlog.h>
#include <wrl/client.h>

namespace {
    using Microsoft::WRL::ComPtr;

    constexpr UINT k_block = 16;       // pixels of a block's side
    constexpr int k_join_rounds = 14;  // each round halves what is left to join (see "join")

    // One set of code for the five steps. `Part` is per block; the record of a whole marker is kept
    // at the block with the lowest number in it.
    constexpr const char* k_code = R"(
cbuffer Numbers : register(b0) {
    uint2 size;        // of the markers' picture
    uint2 blocks;
    float2 to_depth;   // from a pixel of it to a pixel of the depth picture
    float near_plane;
    float glide;       // how much of the way to a new distance is gone per frame
    float2 lens;       // half the picture's size x the projection: pixels per unit of tangent
    uint have_outlined;
    uint mark_count;
    float3 from_here;  // from the game's eye to where the markers were drawn from (right, up, back)
    float middle_x;    // straight ahead, in pixels of the picture
    float3 from_there; // the same from the other eye
    float middle_y;
    float4 told[128];  // two for each marker the game has told about (Mark in the header): at, here; there, depth
};
Texture2D<float4> markers : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<uint2> kinds : register(t2);              // the stencil that goes with it
Texture2D<float> outlined : register(t3);
RWStructuredBuffer<uint> label : register(u0);      // per block: the marker it belongs to, NONE if empty
RWByteAddressBuffer marker : register(u1);          // per marker, 48 bytes: least x, most x, least y, most y, sum and count of earlier depths, its depth, its way here (x, y) and there (x, y)
RWStructuredBuffer<float> before : register(u2);    // per block: the depth it was given last time, NEVER if it was empty
RWTexture2D<unorm float4> moved_here : register(u3);
RWByteAddressBuffer totals : register(u4);          // found, too large, least and most pixels between the eyes (64ths, + 2^30), outlined, people, told
RWTexture2D<unorm float4> moved_there : register(u5);

static const uint NONE = 0xFFFFFFFF;
static const float NEVER = 1e9;
static const float FIXED = 64.0;
static const float FINE = 262144.0;                 // for sums of depths (at most near_plane / 0.6 each)
static const float SEEN = 2.5 / 255.0;
static const uint LIVING = 0x42;                    // what people, animals and the player have in the stencil

bool something(float4 c) { return max(max(c.r, c.g), max(c.b, c.a)) > SEEN; }

groupshared uint g_x0, g_x1, g_y0, g_y1;

// Step 1, a group per block: is there anything in it, and from where to where?
[numthreads(16, 16, 1)]
void mark(uint3 g : SV_GroupID, uint3 p : SV_DispatchThreadID, uint i : SV_GroupIndex) {
    if (i == 0) { g_x0 = NONE; g_y0 = NONE; g_x1 = 0; g_y1 = 0; }
    GroupMemoryBarrierWithGroupSync();
    if (all(p.xy < size) && something(markers.Load(int3(p.xy, 0)))) {
        InterlockedMin(g_x0, p.x);
        InterlockedMax(g_x1, p.x);
        InterlockedMin(g_y0, p.y);
        InterlockedMax(g_y1, p.y);
    }
    GroupMemoryBarrierWithGroupSync();
    if (i == 0) {
        uint b = g.y * blocks.x + g.x;
        label[b] = g_x0 == NONE ? NONE : b;
        marker.Store4(b * 48, uint4(g_x0, g_x1, g_y0, g_y1));
        marker.Store4(b * 48 + 16, uint4(0, 0, 0, 0));
        marker.Store4(b * 48 + 32, uint4(0, 0, 0, 0));
    }
}

// Step 2, many rounds: blocks that touch take the lowest number among them. Following the number to
// the block it names, and that one's number, makes the way shorter by half each round.
[numthreads(8, 8, 1)]
void join(uint3 p : SV_DispatchThreadID) {
    if (any(p.xy >= blocks)) return;
    uint b = p.y * blocks.x + p.x;
    uint own = label[b];
    if (own == NONE) return;
    uint least = own;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            int2 q = int2(p.xy) + int2(x, y);
            if (all(q >= 0) && all(q < int2(blocks))) {
                least = min(least, label[q.y * blocks.x + q.x]);
            }
        }
    }
    least = min(least, label[least]);
    least = min(least, label[least]);
    uint was;
    InterlockedMin(label[b], least, was);
    InterlockedMin(label[own], least, was); // (the block this one was counted under so far)
}

// Step 3: what the blocks know goes to their marker's record.
[numthreads(8, 8, 1)]
void gather(uint3 p : SV_DispatchThreadID) {
    if (any(p.xy >= blocks)) return;
    uint b = p.y * blocks.x + p.x;
    uint m = label[b];
    if (m == NONE) return;
    uint was;
    if (m != b) {
        uint4 box = marker.Load4(b * 48);
        marker.InterlockedMin(m * 48, box.x, was);
        marker.InterlockedMax(m * 48 + 4, box.y, was);
        marker.InterlockedMin(m * 48 + 8, box.z, was);
        marker.InterlockedMax(m * 48 + 12, box.w, was);
    }
    float last = before[b];
    if (last != NEVER) {
        marker.InterlockedAdd(m * 48 + 16, uint(round(last * FINE)), was);
        marker.InterlockedAdd(m * 48 + 20, 1, was);
    }
}

// A marker stands at `at` (pixels) as seen from where it was drawn, and what it marks has the depth
// value d. How many pixels away from there does an eye see that, if `from` leads from the eye to the
// place of drawing? (With z metres to it: x' / z = tx (1 + from.z / z) + from.x / z.)
float2 way(float2 at, float d, float3 from) {
    float2 off = at - float2(middle_x, middle_y); // (down is more)
    return d / near_plane * float2(off.x * from.z + from.x * lens.x, off.y * from.z - from.y * lens.y);
}

float2 centre_of(uint4 box) { return float2(box.x + box.y + 1, box.z + box.w + 1) * 0.5; }

// Of 64 places of the scene under the marker, were it at depth d: larger is nearer; the value with 15
// larger ones before it (a quarter of the marker lies on something at least as near).
float covered(uint4 box, float d) {
    float2 aside = way(centre_of(box), d, from_here);
    float seen[64];
    uint i, k;
    for (i = 0; i < 64; ++i) {
        float2 at = float2(box.x, box.z) + (float2(i % 8, i / 8) + 0.5) / 8.0 * float2(box.y - box.x + 1, box.w - box.z + 1) + aside;
        seen[i] = max(depth.Load(int3(clamp(at, 0.0, float2(size) - 1.0) * to_depth, 0)), 0.0);
    }
    float value = 0.0;
    for (i = 0; i < 64; ++i) {
        uint nearer = 0;
        for (k = 0; k < 64; ++k) {
            nearer += (seen[k] > seen[i] || (seen[k] == seen[i] && k < i)) ? 1 : 0;
        }
        if (nearer == 15) value = seen[i];
    }
    return value;
}

// Someone just below the marker? The game puts it over the head: its lower edge up to about 30 pixels
// (of 2752) above it, whatever the distance. Each distance from 1.5 to 200 m is tried: where
// would the head be, and does the picture hold someone at about that distance there? The one nearest
// to the marker counts. x: the depth value (0: nobody), y: 1 outlined, 2 in plain view.
float2 someone(uint4 box) {
    float2 found = 0.0;
    float best = 1e9;
    float2 foot = float2((box.x + box.y + 1) * 0.5, box.w);
    float px = lens.y / 963.6; // (what a unit of tangent has in the picture of 2752 rows)
    float metres = 1.5;
    for (uint z = 0; z < 16; ++z, metres *= 1.4) {
        float d = near_plane / metres;
        float2 at = foot + way(centre_of(box), d, from_here);
        float m = lens.y / metres; // pixels per metre there
        for (uint i = 0; i < 100; ++i) {
            float2 off = float2((float(i % 5) - 2.0) * 0.12 * m, float(i / 5 % 5) * 8.0 * px + (0.04 + 0.12 * float(i / 25)) * m);
            float2 q = at + off;
            if (any(q < 0.0) || any(q >= float2(size))) continue;
            int3 t = int3(q * to_depth, 0);
            float o = have_outlined != 0 ? outlined.Load(t) : 0.0;
            float v = o;
            if (v <= 0.0 && (kinds.Load(t).g & LIVING) == LIVING) v = depth.Load(t);
            if (v < d / 1.25 || v > d * 1.25) continue;
            // Nearer than 5 m it may be the player's own figure under a marker of something far away:
            // only what is close under the middle of the marker counts.
            if (o <= 0.0 && metres < 5.0 && (i >= 25 || i % 5 == 0 || i % 5 == 4)) continue;
            float far = abs(off.x) + off.y;
            if (far < best) {
                best = far;
                found = float2(v, o > 0.0 ? 1.0 : 2.0);
            }
        }
    }
    return found;
}

// A marker's depth value and its ways, for step 5 and for the record.
void store(uint b, float d, float2 here, float2 there) {
    uint was;
    marker.Store(b * 48 + 24, asuint(d));
    marker.Store4(b * 48 + 28, asuint(int4(round(float4(here, there)))));
    uint noted = uint(int(round((there.x - here.x) * FIXED)) + 0x40000000);
    totals.InterlockedMin(8, noted, was);
    totals.InterlockedMax(12, noted, was);
}

// Step 4, once per marker: how far away is what it marks, and where does each eye see it?
[numthreads(8, 8, 1)]
void judge(uint3 p : SV_DispatchThreadID) {
    if (any(p.xy >= blocks)) return;
    uint b = p.y * blocks.x + p.x;
    if (label[b] != b) return;
    uint4 box = marker.Load4(b * 48);
    uint was;
    totals.InterlockedAdd(0, 1, was);
    if ((box.y - box.x) * 3 > size.x || (box.w - box.z) * 3 > size.y) {
        totals.InterlockedAdd(4, 1, was);
        return;
    }
    // Has the game told what it marks? Its anchor is drawn at or just below the marker's lower edge or
    // in its middle: the nearest one to the marker's box counts, up to 40 pixels (of 2752) away.
    float near = 40.0 * lens.y / 963.6;
    uint best = NONE;
    for (uint k = 0; k < mark_count; ++k) {
        float2 at = told[k * 2].xy;
        float2 beside = max(max(float2(box.x, box.z) - at, at - float2(box.y, box.w)), 0.0);
        float far = length(beside) + 0.05 * abs(at.x - centre_of(box).x);
        if (far < near) {
            near = far;
            best = k;
        }
    }
    if (best != NONE) {
        totals.InterlockedAdd(24, 1, was);
        float4 a = told[best * 2], c = told[best * 2 + 1];
        store(b, clamp(c.z, 0.0, near_plane / 0.6), a.zw, c.xy);
        return;
    }
    int count = int(marker.Load(b * 48 + 20));
    float last = count > 0 ? float(marker.Load(b * 48 + 16)) / FINE / count : 0.0;
    float2 who = someone(box);
    float d = who.x;
    if (who.y == 0.0) {
        // What it covers depends on where it stands, and that on what it covers: a few times round.
        d = last;
        for (uint i = 0; i < 4; ++i) d = covered(box, d);
    } else {
        totals.InterlockedAdd(who.y == 1.0 ? 16 : 20, 1, was);
    }
    d = min(d, near_plane / 0.6); // (nearer than that nothing is moved further)
    if (count > 0) {
        d = abs(d - last) < 0.002 * near_plane ? d : lerp(last, d, glide);
    }
    store(b, d, way(centre_of(box), d, from_here), way(centre_of(box), d, from_there));
}

// Step 5, a group per block: its pixels go to where the marker stands for each eye.
[numthreads(16, 16, 1)]
void move(uint3 g : SV_GroupID, uint3 p : SV_DispatchThreadID, uint i : SV_GroupIndex) {
    uint b = g.y * blocks.x + g.x;
    uint m = label[b];
    if (i == 0) before[b] = m == NONE ? NEVER : asfloat(marker.Load(m * 48 + 24));
    if (m == NONE || any(p.xy >= size)) return;
    float4 c = markers.Load(int3(p.xy, 0));
    if (!something(c)) return;
    int4 aside = asint(marker.Load4(m * 48 + 28));
    int2 to = int2(p.xy) + aside.xy;
    if (all(to >= 0) && all(to < int2(size))) moved_here[to] = c;
    to = int2(p.xy) + aside.zw;
    if (all(to >= 0) && all(to < int2(size))) moved_there[to] = c;
}
)";

    struct Numbers {
        UINT size[2];
        UINT blocks[2];
        float to_depth[2];
        float near_plane;
        float glide;
        float lens[2];
        UINT have_outlined;
        UINT mark_count;
        float from_here[3];
        float middle_x;
        float from_there[3];
        float middle_y;
        markerpaint::Mark told[markerpaint::k_max_marks];
    };
    static_assert(sizeof(markerpaint::Mark) == 32 && sizeof(Numbers) == 80 + 32 * markerpaint::k_max_marks);

    enum { MARK, JOIN, GATHER, JUDGE, MOVE, STEPS };
    constexpr const char* k_names[STEPS]{ "mark", "join", "gather", "judge", "move" };

    std::mutex s_mtx{};
    const char* s_trouble = "";
    bool s_broken{ false };          // the code could not be made: not tried again
    ComPtr<ID3D11ComputeShader> s_step[STEPS]{};
    ComPtr<ID3D11Buffer> s_numbers{};
    ComPtr<ID3D11Texture2D> s_moved[2]{};              // for the game's eye, for the other
    ComPtr<ID3D11ShaderResourceView> s_moved_srv[2]{};
    ComPtr<ID3D11UnorderedAccessView> s_moved_uav[2]{};
    ComPtr<ID3D11UnorderedAccessView> s_label{}, s_marker{}, s_before{}, s_totals_uav{};
    ComPtr<ID3D11Buffer> s_totals{};
    UINT s_w{ 0 }, s_h{ 0 };
    ComPtr<ID3D11Buffer> s_read[3]{};
    bool s_read_open[3]{};
    unsigned s_read_next{ 0 };
    // A depth picture and the ways to read it (which keep it alive, so that the address stays its own).
    struct Seen {
        ID3D11Texture2D* raw{ nullptr };
        ComPtr<ID3D11ShaderResourceView> depth{}, kinds{};
    } s_scene{}, s_outlined{};

    markerpaint::Report s_report{};

    bool fail(const char* why) {
        s_trouble = why;
        return false;
    }

    bool make_steps(ID3D11Device* device) {
        if (s_step[MOVE] != nullptr) {
            return true;
        }
        if (s_broken) {
            return false;
        }
        for (int i = 0; i < STEPS; ++i) {
            ComPtr<ID3DBlob> blob{}, errors{};
            if (FAILED(D3DCompile(k_code, strlen(k_code), "markerpaint", nullptr, nullptr, k_names[i], "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors)) ||
                FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &s_step[i]))) {
                s_broken = true;
                spdlog::error("[MarkerPaint] the step \"{}\" could not be made: {}", k_names[i], errors != nullptr ? (const char*)errors->GetBufferPointer() : "(no message)");
                return fail("the mod's own steps could not be made");
            }
        }
        return true;
    }

    // `size` bytes; stride 0: a buffer addressed by bytes.
    bool make_table(ID3D11Device* device, UINT size, UINT stride, ComPtr<ID3D11UnorderedAccessView>& view, ComPtr<ID3D11Buffer>* keep = nullptr) {
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = size;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        d.MiscFlags = stride != 0 ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        d.StructureByteStride = stride;
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Format = stride != 0 ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        u.Buffer.NumElements = stride != 0 ? size / stride : size / 4;
        u.Buffer.Flags = stride != 0 ? 0 : D3D11_BUFFER_UAV_FLAG_RAW;
        ComPtr<ID3D11Buffer> buffer{};
        view.Reset();
        if (FAILED(device->CreateBuffer(&d, nullptr, &buffer)) || FAILED(device->CreateUnorderedAccessView(buffer.Get(), &u, &view))) {
            return false;
        }
        if (keep != nullptr) {
            *keep = buffer;
        }
        return true;
    }

    bool make_pictures(ID3D11Device* device, ID3D11DeviceContext* context, UINT w, UINT h) {
        if (s_moved_uav[1] != nullptr && s_w == w && s_h == h) {
            return true;
        }
        for (int i = 0; i < 2; ++i) {
            s_moved[i].Reset();
            s_moved_srv[i].Reset();
            s_moved_uav[i].Reset();
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        const UINT count = ((w + k_block - 1) / k_block) * ((h + k_block - 1) / k_block);
        bool made = make_table(device, count * 4, 4, s_label) && make_table(device, count * 48, 0, s_marker) && make_table(device, count * 4, 4, s_before) &&
                    make_table(device, 28, 0, s_totals_uav, &s_totals);
        for (int i = 0; i < 2 && made; ++i) {
            made = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &s_moved[i])) && SUCCEEDED(device->CreateShaderResourceView(s_moved[i].Get(), nullptr, &s_moved_srv[i])) &&
                   SUCCEEDED(device->CreateUnorderedAccessView(s_moved[i].Get(), nullptr, &s_moved_uav[i]));
        }
        if (!made) {
            s_moved_uav[1].Reset();
            return fail("a picture or table of the mod's could not be made");
        }
        for (auto& r : s_read) {
            r.Reset();
        }
        s_read_open[0] = s_read_open[1] = s_read_open[2] = false;
        // No block has an earlier depth yet.
        const float never = 1e9f;
        UINT bits[4]{};
        memcpy(&bits[0], &never, 4);
        bits[1] = bits[2] = bits[3] = bits[0];
        context->ClearUnorderedAccessViewUint(s_before.Get(), bits);
        s_w = w;
        s_h = h;
        return true;
    }

    bool see_depth(ID3D11Device* device, ID3D11Texture2D* depth, const D3D11_TEXTURE2D_DESC& d, Seen& seen) {
        if (seen.depth != nullptr && seen.raw == depth) {
            return true;
        }
        seen = {};
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        DXGI_FORMAT kinds = DXGI_FORMAT_UNKNOWN;
        switch (d.Format) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            kinds = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
            break;
        case DXGI_FORMAT_R24G8_TYPELESS:
            v.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            kinds = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
            break;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT: v.Format = DXGI_FORMAT_R32_FLOAT; break;
        default: return fail("the scene's depth is of a kind this was not written for");
        }
        if ((d.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 || d.SampleDesc.Count != 1) {
            return fail("the scene's depth cannot be read by a step");
        }
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(depth, &v, &seen.depth))) {
            return fail("the scene's depth could not be made readable");
        }
        if (kinds != DXGI_FORMAT_UNKNOWN) {
            v.Format = kinds;
            device->CreateShaderResourceView(depth, &v, &seen.kinds); // (without it nobody in plain view is recognised)
        }
        seen.raw = depth;
        return true;
    }
}

const char* markerpaint::trouble() {
    std::scoped_lock _{ s_mtx };
    return s_trouble;
}

markerpaint::Pictures markerpaint::run(ID3D11DeviceContext* context, ID3D11ShaderResourceView* markers, unsigned w, unsigned h, ID3D11Texture2D* depth,
                                       ID3D11Texture2D* outlined, const Eyes& eyes, const Mark* marks, unsigned mark_count) {
    std::scoped_lock _{ s_mtx };
    if (context == nullptr || markers == nullptr || depth == nullptr || w < 64 || h < 64 || !(eyes.near_plane > 0.0f)) {
        fail("no picture of the markers or no depth of the scene");
        return {};
    }
    ComPtr<ID3D11Device> device{};
    context->GetDevice(&device);
    D3D11_TEXTURE2D_DESC dd{};
    depth->GetDesc(&dd);
    if (!make_steps(device.Get()) || !make_pictures(device.Get(), context, w, h) || !see_depth(device.Get(), depth, dd, s_scene)) {
        return {};
    }
    bool have_outlined = false;
    if (outlined != nullptr) {
        D3D11_TEXTURE2D_DESC od{};
        outlined->GetDesc(&od);
        have_outlined = od.Width == dd.Width && od.Height == dd.Height && see_depth(device.Get(), outlined, od, s_outlined);
    }
    if (s_numbers == nullptr) {
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = sizeof(Numbers);
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&d, nullptr, &s_numbers))) {
            fail("the buffer for the numbers could not be made");
            return {};
        }
    }
    Numbers n{};
    n.size[0] = w;
    n.size[1] = h;
    n.blocks[0] = (w + k_block - 1) / k_block;
    n.blocks[1] = (h + k_block - 1) / k_block;
    n.to_depth[0] = (float)dd.Width / (float)w;
    n.to_depth[1] = (float)dd.Height / (float)h;
    n.near_plane = eyes.near_plane;
    n.glide = 0.35f;
    n.lens[0] = eyes.lens_x * (float)w * 0.5f;
    n.lens[1] = eyes.lens_y * (float)h * 0.5f;
    n.middle_x = (1.0f + eyes.mid_x) * (float)w * 0.5f;
    n.middle_y = (1.0f - eyes.mid_y) * (float)h * 0.5f;
    n.have_outlined = have_outlined ? 1 : 0;
    for (int i = 0; i < 3; ++i) {
        n.from_here[i] = eyes.drawn_from[i];
        n.from_there[i] = eyes.drawn_from[i] - eyes.other[i];
    }

    n.mark_count = marks != nullptr ? (std::min)(mark_count, k_max_marks) : 0;
    for (UINT i = 0; i < n.mark_count; ++i) {
        n.told[i] = marks[i];
    }

    // What is selected for compute steps on this context, to be put back.
    ComPtr<ID3D11ComputeShader> old_cs{};
    ID3D11ClassInstance* instances[256]{};
    UINT instance_count = 256;
    context->CSGetShader(&old_cs, instances, &instance_count);
    ID3D11ShaderResourceView* old_in[4]{};
    context->CSGetShaderResources(0, 4, old_in);
    ID3D11UnorderedAccessView* old_out[6]{};
    context->CSGetUnorderedAccessViews(0, 6, old_out);
    ID3D11Buffer* old_numbers = nullptr;
    context->CSGetConstantBuffers(0, 1, &old_numbers);

    context->UpdateSubresource(s_numbers.Get(), 0, nullptr, &n, 0, 0);
    const float nothing[4]{};
    context->ClearUnorderedAccessViewFloat(s_moved_uav[0].Get(), nothing);
    context->ClearUnorderedAccessViewFloat(s_moved_uav[1].Get(), nothing);
    const UINT keep[6]{ 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF }; // (hidden counters are left as they are)
    ID3D11UnorderedAccessView* out[6]{ s_label.Get(), s_marker.Get(), s_before.Get(), s_moved_uav[0].Get(), s_totals_uav.Get(), s_moved_uav[1].Get() };
    context->CSSetUnorderedAccessViews(0, 6, out, keep);
    ID3D11ShaderResourceView* in[4]{ markers, s_scene.depth.Get(), s_scene.kinds.Get(), have_outlined ? s_outlined.depth.Get() : nullptr };
    context->CSSetShaderResources(0, 4, in);
    auto* numbers = s_numbers.Get();
    context->CSSetConstantBuffers(0, 1, &numbers);
    const UINT start[7]{ 0, 0, 0xFFFFFFFF, 0, 0, 0, 0 };
    context->UpdateSubresource(s_totals.Get(), 0, nullptr, start, 0, 0);

    const UINT bx = n.blocks[0], by = n.blocks[1];
    context->CSSetShader(s_step[MARK].Get(), nullptr, 0);
    context->Dispatch(bx, by, 1);
    context->CSSetShader(s_step[JOIN].Get(), nullptr, 0);
    for (int i = 0; i < k_join_rounds; ++i) {
        context->Dispatch((bx + 7) / 8, (by + 7) / 8, 1);
    }
    context->CSSetShader(s_step[GATHER].Get(), nullptr, 0);
    context->Dispatch((bx + 7) / 8, (by + 7) / 8, 1);
    context->CSSetShader(s_step[JUDGE].Get(), nullptr, 0);
    context->Dispatch((bx + 7) / 8, (by + 7) / 8, 1);
    context->CSSetShader(s_step[MOVE].Get(), nullptr, 0);
    context->Dispatch(bx, by, 1);

    context->CSSetUnorderedAccessViews(0, 6, old_out, keep);
    context->CSSetShaderResources(0, 4, old_in);
    context->CSSetConstantBuffers(0, 1, &old_numbers);
    context->CSSetShader(old_cs.Get(), instance_count != 0 ? instances : nullptr, instance_count);
    for (UINT i = 0; i < instance_count && i < 256; ++i) {
        if (instances[i] != nullptr) instances[i]->Release();
    }
    for (auto* v : old_in) {
        if (v != nullptr) v->Release();
    }
    for (auto* v : old_out) {
        if (v != nullptr) v->Release();
    }
    if (old_numbers != nullptr) old_numbers->Release();
    return { s_moved_srv[0].Get(), s_moved_srv[1].Get() };
}

markerpaint::Report markerpaint::report(ID3D11DeviceContext* immediate) {
    std::scoped_lock _{ s_mtx };
    if (s_totals == nullptr || immediate == nullptr) {
        return s_report;
    }
    const unsigned slot = s_read_next++ % 3;
    if (s_read[slot] == nullptr) {
        ComPtr<ID3D11Device> device{};
        immediate->GetDevice(&device);
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = 28;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateBuffer(&d, nullptr, &s_read[slot]))) {
            return s_report;
        }
    }
    if (s_read_open[slot]) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(immediate->Map(s_read[slot].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
            UINT v[7]{};
            memcpy(v, mapped.pData, sizeof(v));
            immediate->Unmap(s_read[slot].Get(), 0);
            s_report.have = true;
            s_report.found = v[0];
            s_report.too_large = v[1];
            s_report.outlined = v[4];
            s_report.people = v[5];
            s_report.told = v[6];
            const bool any = v[0] > v[1];
            s_report.least = any ? (float)((int)v[2] - 0x40000000) / 64.0f : 0.0f;
            s_report.most = any ? (float)((int)v[3] - 0x40000000) / 64.0f : 0.0f;
        }
    }
    immediate->CopyResource(s_read[slot].Get(), s_totals.Get());
    s_read_open[slot] = true;
    return s_report;
}
