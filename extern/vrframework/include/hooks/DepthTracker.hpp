#pragma once
#include <string>

// Keeps track of the depth buffers the game creates, so they can be saved for inspection.
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace depthtracker {
    // Hook depth-buffer creation. `any_device` is only used to find the function to hook.
    void install(ID3D11Device* any_device);

    // Present thread: save up to `max_candidates` of the largest live depth buffers as
    // <prefix>_depth<k>_<w>x<h>_fmt<f>.bin in `dir`: int32 width, int32 height, then
    // width*height float32 depth values (half resolution in each direction).
    // With only_width/only_height set, only buffers of exactly that size are considered.
    void dump(ID3D11DeviceContext* context, const std::wstring& dir, const std::string& prefix, int max_candidates, unsigned only_width = 0,
              unsigned only_height = 0);

    // Present thread: the depth buffer of the given size that holds the scene (the one with the
    // most filled-in pixels), or nullptr while none has been found. The choice is kept until the
    // game replaces its depth buffers; looking costs a few milliseconds, so while nothing is
    // found it is only retried every couple of seconds. The caller gets its own reference.
    ID3D11Texture2D* scene_depth(ID3D11DeviceContext* context, unsigned width, unsigned height);

    // For the menu: what scene_depth() last decided.
    std::string scene_depth_status();

    // Forget the choice, so the next scene_depth() call looks again.
    void forget_scene_depth();
}
