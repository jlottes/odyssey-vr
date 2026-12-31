#pragma once
#include <cstdint>
#include <string>

// Diagnostics for studying the game's own working pictures, the ones a frame is put together from:
//
//   * "Grab": for a few consecutive frames, saves the pictures the solid world is drawn into
//     (colour, normals, motion, material, glow), the two pictures the lighting is added up in (as
//     they are right after the lighting steps), the scene depth and the finished picture, as raw
//     files in vr_capture, with the camera of each frame in a text file next to them.
//   * "Timing": measures, on the graphics card's own clock, how a frame's time splits between the
//     stages before and after the solid world.
//
// Both do nothing unless switched on from the menu. They rely on the drawing-function hooks that
// FrameLog.cpp owns (installed when frame filling or the drawing-step recorder was on at start-up).
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct ID3D11Texture2D;

namespace scenegrab {
    // --- drawing threads (called from the hooks in FrameLog.cpp) ---
    void on_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth);
    void before_finish(ID3D11DeviceContext* context);
    void before_execute(ID3D11DeviceContext* context);
    // Timing only: the start of a part of the mod's work of moving the solid world across to the
    // other eye. 0: working out what moves where; 1: the depth and its stencil; 2: another picture;
    // 3: the end of a run. 4: copying pictures around a second drawing of the solid world; 5: that
    // second drawing. A part lasts until the next of these marks.
    void mark_part(ID3D11DeviceContext* context, unsigned part);

    // --- present thread ---
    // Every present, before and after the mod's own work.
    void on_present_begin(ID3D11Device* device, ID3D11DeviceContext* context, unsigned width, unsigned height);
    void on_present_end(ID3D11DeviceContext* context);

    struct FrameNote {
        uint32_t stamp{};
        bool left{};
        bool have_camera{};
        float world[16]{};      // rows: right, forward, up, position
        float near_plane{};
        bool have_frustum{};
        float frustum[4]{};     // tangents: left, right, top, bottom
        bool filling{};         // always false (the old frame filling, gone; the field stays in the files' format)
    };
    // True while a grab is waiting or running: the caller then calls on_frame once per new frame.
    bool grabbing();
    void on_frame(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer, ID3D11Texture2D* scene_depth, const FrameNote& note,
                  bool menu_open);

    // --- menu ---
    void arm(int frames);
    std::string status();
    void set_timing(bool on);
    // The size the game draws the scene at, when that is not the window's (the game's resolution
    // scale, or the narrower render): the timing tells the frame's parts apart by pictures of that size.
    void set_scene_size(unsigned width, unsigned height);
    bool timing();
    std::string timing_text();
}
