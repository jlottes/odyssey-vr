#pragma once

// What the game's object markers (over people, loot, objectives) mark, from the game itself: the
// place in the world each of them points at, told to the drawing side (scenetwin::note_marker) as
// the game works it out, every frame. How it was found: docs/HOW_IT_WORKS.md and
// tools/memory_hunt. Nothing of the game's is changed.
namespace MarkerTargets
{
    void InstallHooks();
}
