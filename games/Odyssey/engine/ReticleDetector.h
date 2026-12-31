#pragma once
#include <cstdint>

// Detects the game's aiming reticle at the centre of the HUD.
//  - With the HUD shown as a panel of its own (scenetwin::ui_picture): by looking at the middle of
//    the HUD's OWN picture. Nothing of the scene is in it, so whatever is drawn there, in whatever
//    colour, is HUD: the bow's reticle white or red, the eagle's circle with a cross. It counts as
//    a reticle if it is small and looks the same mirrored left to right and top to bottom.
//  - Otherwise, as before: a white dot with a short dash on each side in the finished frame.
namespace ReticleDetector
{
    // Engine thread: where the HUD rectangle was placed for this engine frame (frame pixels).
    void note_hud_rect(uint32_t engine_frame, float left, float top, float width, float height);

    // Present thread: look at the frame about to be shown (stamp = the engine frame it shows).
    // The pixels looked at are those of the frame before: see copy_and_read in the .cpp for why.
    void on_present(uint32_t stamp);

    // True while the reticle has been seen within the last few hundred milliseconds.
    bool visible();

    // Test rig: write the next patch looked at to vr_capture\reticle_patch_<n>.bin (192 x 192, 4 bytes a pixel).
    void request_dump();

    // Test rig: how the pixels are read back from the graphics card. 0: every frame, the patch
    // copied a frame earlier (the way in use); 1: every second frame, at once (as until
    // 26 Dec 2026: the game's frames then come alternately short and long); 2: not at all.
    void set_reading(int way);
}
