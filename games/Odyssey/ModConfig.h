#pragma once

namespace ModSettings
{
    struct ModSpecificSettings
    {
        float hudScaleX{0.4};
        float hudScaleY{0.4 * 1024.0f/1920.0f};
        bool  decoupledPitch{false};
        bool  eyePairCameraLatch{true};
        bool  eyePairPositionLatch{true};  // second eye also reuses the first eye's camera position
        bool  anchoredMenus{true};
        bool  scenesOnScreen{false};       // the game's dialogs and in-engine cut-scenes go on the flat screen
        bool  anchoredHud{false};
        float hudDistance{3.0f};
        float hudTurnLeeway{10.0f};    // degrees the anchored HUD may slide out of view before it follows the head
        float hudOffsetY{-10.0f};      // degrees; negative = lower
        bool  levelHud{false};         // HUD keeps its height when the head tilts up/down
        float hudSettleFrames{20.0f};  // frames to keep the game's own UI size after a menu closes
        bool  aimDotOnlyWithReticle{true}; // show the dot only while the game's reticle is on screen
        bool  aimDot{false};           // draw a dot at the centre of view (where arrows go)
        float cameraCloser{0.0f};      // metres to move the view forward, toward the character
        bool  cameraCloserEarly{true}; // also tell the game about that move early in the frame (object markers)
        bool  cameraCloserInGame{true}; // make the move in the game's own camera settings when they can be found
        int   cameraSyncMode{0};       // experiments: make the engine's own camera follow the head
        float hudPointerGainTest[2]{0.0f, 0.0f}; // test rig ("gain"): VR::HudWall::pointer_gain to use instead of the measured rule; 0: the rule
    };

    extern ModSpecificSettings g_mod_settings;
} // namespace ModSettings
