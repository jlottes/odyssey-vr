#pragma once
#include <cstdint>

// Moves the GAME's own camera closer to the character, instead of only moving the picture.
//
// The game's camera definitions each carry an "ideal offset" (class IdealOffsetData): twelve
// offsets (Top/Center/Bottom x Back/Right/Front/Left), each (sideways, back, up) in metres with
// "back" negative behind the character (walking: about -4 / -3.5 / -1.4). This finds those blocks
// in the running game's memory and moves each "back" value toward the character by the chosen
// amount. Because the game itself then places the camera closer, things it positions around its
// camera (object markers, culling, collision) follow.
namespace GameCamera {
    // Call every frame (present thread). `closer` in metres; 0 restores the game's own values.
    // `enabled` false restores and stops.
    void tick(bool enabled, float closer);

    // True while the game's own camera carries the move (so the picture must not be moved too).
    bool active();

    void     rescan();   // look for the camera settings again
    bool     scanning();
    uint32_t found();    // camera settings blocks currently tracked
    uint32_t changed();  // blocks currently holding changed values
}
