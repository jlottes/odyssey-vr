#pragma once
#include <cstdint>

// A study aid of the test rig ("watch <seconds> <offset> [<offset> ...]"): which code of the game reads
// given places of the main camera's object (its matrices)? The processor's own watch points are set on
// every thread for that long; each place in the code that touched them goes to the log, with how often
// and from where it was called. Up to four places of eight bytes. The game runs slower meanwhile.
// Never on by itself.
namespace ReadWatch
{
    void note_camera(uintptr_t camera); // the main view's, every frame
    void start(float seconds, const uint32_t* offsets, int count);
}
