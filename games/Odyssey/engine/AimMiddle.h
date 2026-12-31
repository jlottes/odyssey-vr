#pragma once

// What the game takes to be aimed at with a picture that reaches less far up than down (VR_TrimRows).
//
// Flying Ikaros, looking for a target, choosing what the "interact" prompt is for: the game asks where on
// the screen a thing is, 0 to 1 across and down, and takes what is nearest to 0.5, 0.5, the picture's
// middle. That is straight ahead only while the picture reaches as far up as down. With the rows at the
// top left out it was 13 degrees below the aiming dot (reported 31 Dec 2026: "the visible aiming dot is
// shifted ... well above what gets highlighted"). The game's code that asks this way goes
// through two functions; here they answer with the place the thing would have in the picture with nothing
// left out (one of them only where the answer is compared with the middle, see AimMiddle.cpp).
// Nothing changes while the picture is even up and down, nor for a flat screen.
namespace AimMiddle
{
    void InstallHooks();
    void set_on(bool on); // the test rig ("aim 0": as the game has it)
}
