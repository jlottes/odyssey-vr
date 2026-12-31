#pragma once
#include <cstdint>

// Diagnostic: looks through the running game's memory for its camera "ideal offset" settings.
// In the game's data files these are blocks of twelve identical 3-number offsets (Top/Center/
// Bottom x Back/Right/Front/Left). The scan only reads; it writes what it finds, with the bytes
// around each find, to <game folder>\vr_camera_scan.txt so the in-memory layout can be worked out.
namespace CameraScan {
    void start();          // starts a background scan (ignored while one is running)
    bool running();
    bool finished();       // a scan has completed since the game started
    uint32_t hits();       // blocks found so far
    uint32_t megabytes();  // memory looked through so far
}
