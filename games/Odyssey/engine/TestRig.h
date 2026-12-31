#pragma once
#include <cstdint>

// Unattended test rig. Enabled only when <game folder>\vr_rig_mode.txt starts with "on"
// ("on": the simulated headset has the Quest 3's figures; "on rift": the Rift CV1's; "on W H":
// the Quest 3's field of view with W x H as the suggested picture for one eye, e.g. "on 2112 2304",
// what Virtual Desktop gives).
// It turns on the simulated headset (see VR::set_simulated) and, whenever the number in
// <game folder>\vr_rig_go.txt changes, runs the script in <game folder>\vr_rig.txt:
//
//   wait N            wait N engine frames
//   yaw D             simulated head yaw in degrees (positive = left)
//   pitch D           simulated head pitch in degrees (positive = up)
//   set NAME 0|1      a setting of the VR mod by its name in vr_config.txt (VR_...), for this run
//                     (a box, a whole number, or a slider given a whole number: VR_WorldScale 5)
//                     "set VR_SpeedUps N": the levels there were until 31 Dec 2026, 0 to 5, in place of
//                     the boxes (1 clouds once, 2 + fog once, 3 + fewer copies, 4 + the sides left out,
//                     5 + settings kept); -1: the boxes again
//   twin 0|1          the desktop window shows the game's own eye (0) or the eye the mod adds (1)
//   shot NAME         save the next presented frame as vr_capture\NAME.bmp (half size)
//   both              compare everything the two eyes draw into, once: the result goes to the log
//                     (and, as from the menu, vr_capture\twincmp<n>_*, twin_uses_<n>, depth_steps_<n>)
//                     ("compare: ..."), the pictures that differ to vr_capture\twincmp<n>_* (large)
//   steps             record the drawing steps of two frames (vr_capture\frame_steps_<n>.txt)
//   timing 0|1        measure where the graphics card's time goes (written to the log)
//   profile 0|1       the profile of the other eye's drawing (written to the log)
//   mouse DX DY N     send a relative mouse move of (DX, DY) on each of the next N frames
//   rmb 0|1           the right mouse button up or down (the bow is aimed while it is held)
//   lmb 0|1           the left mouse button (with the bow aimed: draw, and let the arrow go)
//   aim 0|1           with VR_TrimRows: what the game takes to be aimed at is counted from straight ahead
//                     (1, as always) or from the picture's middle, as the game has it (AimMiddle.h)
//   corners 0|1|2|3   with "set VR_LeaveOutCorners 1": not at all, only kept empty, squares skipped too (as in play),
//                     the squares placed by the mod but none skipped
//   watch S OFF ...   for S seconds, which code reads up to four places (hex) of the main camera's
//                     object: "[Watch] ..." lines in the log (ReadWatch.h)
//   scan CODE 0|1     a key by its scan code, up or down (47 is V)
//   patch             the reticle detector saves the patch of the picture it looks at
//   aimread N         how that detector reads pixels back from the graphics card: 0 every frame,
//                     the patch copied a frame earlier (the way in use); 1 every second frame, at
//                     once (as until 26 Dec 2026); 2 not at all. The frames' pace with each is in
//                     the log's "[SceneTwin] pace:" lines
//   pointer X Y       Windows' mouse pointer to that place of the game's picture
//   probe ref         the HUD panel's picture as it is now is the reference
//   probe [save]      where the panel's picture differs from the reference, as boxes, to the log
//                     ("[Rig] probe N: ..."): what the game lights up under the pointer. With
//                     "save": also the panel as it is shown, vr_capture\hud_probe<N>_*
//   hud W H           the HUD's size settings in thousandths, for this run only (0 0: as they were)
//   gain X Y          where the mod draws the pointer on the HUD's panel, in thousandths
//                     (VR::HudWall::pointer_gain); 0 0: by its own rule
//                     (pointer, probe, hud, gain: tools\unattended\pointer_map.py uses them)
//   mode N            camera-sync experiment number (ModSettings::g_mod_settings.cameraSyncMode)
//   lean X Y Z        the simulated head's place: metres to the right, up, back
//   closer M          "view closer to the character" in metres, for this run only
//   log TEXT          write TEXT to the log
// Scripts and the tools that start the game with them are in tools\unattended.
namespace TestRig
{
    // Engine thread, once per engine frame.
    void on_engine_frame(uint32_t engine_frame);
    bool enabled();
}
