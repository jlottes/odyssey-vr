#pragma once
#include <cstdint>

// Diagnostic: a few seconds after the in-game HUD is showing in VR, briefly move the HUD
// rectangle through a known pattern and save the frames the game actually presented, so the
// mapping "UI rectangle -> pixels" and its frame timing can be measured instead of guessed.
namespace HudCalibration
{
    // Engine thread, once per engine frame. vr_hud_mode: headset active, HUD (not a menu) showing.
    void on_engine_frame(uint32_t engine_frame, bool vr_hud_mode);

    // Engine thread. If a test rectangle should be used for this engine frame, fills
    // rect = {left, top, width, height} and returns true.
    bool get_test_rect(uint32_t engine_frame, float total_width, float total_height, float* rect);

    // Engine thread: note what was finally written for this engine frame (logged near a capture).
    void note_written(uint32_t engine_frame, bool is_left_eye, const float* rect, bool test);

    // Present thread.
    void on_present(uint32_t stamp);

    // Any thread: save the next presented frame as <game folder>\vr_capture\<name>.bmp (half size).
    // Record a short run of consecutive frames (for looking at glitches): arm it from the menu;
    // it starts a couple of seconds after the menu closes.
    void arm_burst();
    bool burst_armed();
    void tick_burst(bool menu_open);   // engine thread, once per engine frame

    void request_named_capture(const char* name);
    bool named_capture_pending();
}
