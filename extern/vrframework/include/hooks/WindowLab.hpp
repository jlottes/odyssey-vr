#pragma once

// Finding out how the game decides the size of its window, and trying to make that size
// independent of the desktop (1 Dec: the Quest wants a picture taller than the author's screen, and
// under Virtual Desktop the desktop was so small that the game cut its window to 1600 x 900).
//
// Found 2 Dec (six tries, tools\unattended\window_try.ps1): the game cannot be talked into a
// window larger than the desktop through what it is told about the display (it falls back to its
// full-screen size whatever the monitor's rectangle and mode list say), but its window is one a
// user may resize, and it follows: made 2624 x 2752 inside, on a 3840 x 2160 desktop, right after
// the game made it, the game's picture came out 2624 x 2752. So the mod sizes the window itself
// ("VR_NativePicture" in vr_config.txt, read here at start-up; the size comes from VR, see
// want_client).
//
// Nothing here is installed unless that setting is on or <game folder>\vr_window.txt exists. Its lines:
//   probe             write to the log what the game asks Windows about the desktop and what
//                     it does with its window ("[Window] ...")
//   desktop W H       tell the game the desktop is W x H pixels
//   client W H        make the game's window W x H inside its frame once it exists, and let
//                     Windows allow a window that large
namespace windowlab {
    // At start-up, before the game makes its window.
    void install();
    // Once Direct3D is loaded: what the game asks the graphics system about the display (an
    // output's rectangle and its list of display modes), and what it is told.
    void watch_outputs();
    // Is the window's size the mod's to set (the setting was on at start-up, or vr_window.txt has
    // a "client" line)?
    bool sizing();
    // Make the inside of the game's window this large, now if the window exists, else as soon as
    // it does; kept through the game's own sizings of it. Nothing happens unless sizing().
    void want_client(int width, int height);
    // The size of the game's picture as it stands (told about once a second). The game can remake
    // its picture at a size of its own while the window stays the wanted one: it does when a
    // change in its Options is applied (27 Dec, the author changed the clouds' quality: the picture
    // became 1920 x 1080, the game's full-screen size, in a window of 2624 x 2752, and the
    // headset was shown a stretched part of it). When the two have differed for a second and a
    // half the window is made 16 rows lower and then the wanted size again, which the game
    // follows as it does at start-up. Nothing happens unless sizing().
    void picture_is(int width, int height);
}
