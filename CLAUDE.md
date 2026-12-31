# Assassin's Creed Odyssey VR mod

A VR mod for Assassin's Creed Odyssey (PC, DirectX 11). It is a `dxgi.dll` that sits in the game's
folder. It draws both eyes in every game frame and shows them through OpenXR.

- **To find out what is wrong with a picture, a freeze or a slowdown, read `docs/DIAGNOSING.md`
  first.** It says what a healthy log looks like, which recorder answers which question, and how to
  run the game with a simulated headset.
- **To change something, read `docs/HOW_IT_WORKS.md`.** It is the map of the parts, and it lists what
  was tried and did not work.

## Working on it

- Whoever wears the headset is the only one who can say that something works. Say plainly what has
  not been run or seen yet.
- A round in the headset is slow. Make the mod write evidence to `vrframework.log`, or save pictures,
  before asking for one. Do not guess at a fix and have it tried.
- Start from that person's `vrframework.log` (in the game's folder; earlier runs in `vr_logs\`).
- Ask before starting the game or taking over the screen. Never replace the game's `dxgi.dll` while
  the game runs (the copy fails anyway).
- The author tested on one PC: Steam version 1.5.6, a Quest 3 over Virtual Desktop. Dates in comments
  are from November and December 2026, when the mod was built; "reported" and "the author" there mean
  what was seen in that headset. The saves they speak of are not part of this repository.
- The scripts in `tools/` have the usual Steam folder written into them, and need Python 3 with numpy
  and Pillow. Change the folder if the game is elsewhere.

## Style

- Text in the mod's menu is written for a player, in plain words. Follow the strings in `VR.cpp` and
  `EngineEntry.cpp`. A setting has a short name and, where needed, a dimmer line under it
  (`VR::menu_note`).
- New experimental behaviour goes behind a switch that is off by default, under "Show the developer's
  tools", and must not change the default path.
- A fix for one PC should not change the defaults on the way.
- Things that were tried and did not work are taken out, not left behind a switch.

## Layout

- `extern/vrframework/` - the VR framework: Direct3D and DXGI hooks, OpenXR, post effects.
  `src/mods/VR.cpp` is the centre of it; `src/hooks/SceneTwin.cpp` draws the second eye.
- `games/Odyssey/engine/` - the game's side: camera hooks, the HUD, the menu's layout
  (`EngineEntry::on_draw_ui`), the closer view, object markers, the test rig.
- `tools/unattended/` - starts and drives the game with a simulated headset.
- `tools/analysis/` - Python for reading recordings.
- `extern/deps/` - the libraries used, unchanged.

## Build

`build.bat` builds `dxgi.dll` and `openxr_loader.dll` into `out\` (CMake, Ninja, Visual Studio 2022's
compiler; no network needed). `build.bat install` also copies them into the game's folder. After
adding or deleting a source file CMake has to configure again; the script does that. Those two files
are the whole mod. `vr_*.txt` switch files in the game's folder only turn study aids on.
