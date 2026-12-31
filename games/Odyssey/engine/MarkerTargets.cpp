#include "MarkerTargets.h"

#include <cstring>

#include <hooks/SceneTwin.hpp>
#include <mods/VR.hpp>
#include <safetyhook/easy.hpp>
#include <spdlog/spdlog.h>

#include "memory/offsets.h"

namespace
{
    // The game's object that keeps a marker on its target (class table ACOdyssey.exe+0x442f388,
    // game version 1.5.6). Its update works out the target (a person's place + the head's offset + a
    // little above) and calls this function with it, which changes it, in place, to where the marker
    // is hung: on the line from the game's camera, not nearer than one distance and not farther than
    // another (2.7 m both, for people), then moved by a fixed step in the camera's own directions.
    constexpr size_t k_step_aside = 0xE0; // that step: right, forward, up, in metres

    safetyhook::InlineHook s_hang{};

    void* on_hang(uint8_t* object, float* place)
    {
        if (object == nullptr || place == nullptr) {
            return s_hang.call<void*>(object, place);
        }
        scenetwin::GameMarker m{};
        memcpy(m.target, place, sizeof(m.target));
        auto* result = s_hang.call<void*>(object, place);
        memcpy(m.drawn, place, sizeof(m.drawn));
        memcpy(m.aside, object + k_step_aside, sizeof(m.aside));
        scenetwin::note_marker((uint32_t)VR::get()->m_engine_frame_count, m);
        return result;
    }
}

void MarkerTargets::InstallHooks()
{
    const auto at = memory::hang_marker_fn_addr();
    if (at != 0) { // (0: not found in this version of the game)
        s_hang = safetyhook::create_inline((void*)at, (void*)&on_hang);
    }
    if (s_hang) {
        spdlog::info("[Markers] the game tells what its object markers mark");
    } else {
        spdlog::error("[Markers] the game's function that hangs the object markers was not found: their distance is judged by the picture alone");
    }
}
