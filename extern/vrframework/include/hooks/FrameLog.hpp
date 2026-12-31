#pragma once
#include <string>

// The hooks into the game's drawing calls (always put in: drawing the world for the other eye
// rests on them), and a diagnostic on top of them: writes down every drawing step the game makes
// during two frames (which shader, which pictures it draws into and reads from, blending and
// depth settings), so the structure of a frame can be studied offline. The recorder's button is
// only there when <game folder>\vr_frame_log.txt starts with "on" when the game starts.
struct ID3D11Device;
struct ID3D11DeviceContext;

namespace framelog {
    // `any_device` is only used to find the functions to hook.
    void install(ID3D11Device* any_device);
    // Every drawing call the mod needs is hooked (both eyes can be drawn; the study aids work).
    bool hooks_installed();
    // The recorder's button is there (the file said on).
    bool available();

    // Record the two frames that follow once the options menu has been closed for a moment.
    void arm();
    bool capturing();

    // Present thread. A note in the record (only kept while recording).
    void mark(const std::string& text);
    // Present thread, at the end of the mod's own work for a present.
    void on_present_end(bool menu_open);

    std::string status();
    // For second lists (SceneTwin.hpp): how many of the buffers the game wrote inside command lists
    // were copied into the second lists since this was last asked.
    std::string second_status();
}
