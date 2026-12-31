#pragma once

// Engine-agnostic runtime settings shared by the core and the per-game code. Per-game settings
// structs (e.g. ModSpecificSettings / g_mod_settings) are declared by the consuming repo's
// ModConfig.h in this same namespace.

namespace ModSettings {
    struct InternalSettings {
        bool  forceFlatScreen{ false };   // show the game as a flat screen in the headset, no stereo
        bool  showQuadDisplay{ false };   // engine is showing a 2D menu -> show it as a quad
        bool  nvidiaAndTAAfix{ true };    // AFR / TAA history double-buffering
        // The game's own picture rectangle inside the backbuffer (left, top, width, height in
        // pixels; all zero = unknown/full). The flat screen shows just this part.
        float flatRect[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
    };

    inline InternalSettings g_internalSettings{};

    // True when the game should be presented as a flat (non-stereo) screen in the headset.
    inline bool showFlatScreenDisplay() {
        return g_internalSettings.forceFlatScreen || g_internalSettings.showQuadDisplay;
    }
}
