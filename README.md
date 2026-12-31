# Assassin's Creed Odyssey in VR

A mod that shows Assassin's Creed Odyssey (PC, DirectX 11) in a VR headset through OpenXR: the
whole world in stereo, both eyes drawn every game frame, with head tracking. You play as on a
monitor, with keyboard and mouse; the game stays a third-person game.

This is a fork of [mutars/anvilengine2vr](https://github.com/mutars/anvilengine2vr), for Odyssey only.
**For Valhalla and Mirage go to the original**, which supports them. The VR framework underneath
(`extern/vrframework`) was rewritten here, and almost everything described below was added.

**State: an early test version.** It was built and tested by one person on one PC: the Steam version of
the game, a Meta Quest 3 over Virtual Desktop (and an Oculus Rift CV1 before that), keyboard and
mouse. Other headsets, other stores' versions of the game and gamepads have not been tried.
Expect rough edges; "If something is wrong" below says what to do about them.

## What it does

- **Both eyes, every game frame.** The game draws its picture for the left eye; the mod draws the
  world a second time for the right eye, in the same frame, with the game's own shaders. No
  picture is made up from an earlier one.
- **Head tracking**, turning and moving, on top of the game's own camera. The mouse still turns
  the camera; looking up and down can be left to the head alone.
- **The HUD** on a panel of its own in front of you, at a distance and size you choose. Object
  markers stay on the things they mark.
- **Menus, the map, the title and loading screens** on a flat screen that stands still in the
  room.
- **A closer view of the character**, made by changing the game's own camera distance in memory.
- **No fading of things near the camera**, and optionally no dissolve when things appear.
- **Speed-ups** that leave out what no eye is shown (the rows at the top, the sides, the corners your
  lenses hide) and work out clouds and fog once for both eyes. Each can be switched off by itself.
- **An aiming dot** at the centre of view, where shots go.
- **A menu of its own** (F11), in plain words, with everything above.

## What you need

- Assassin's Creed Odyssey for PC. Tested with the Steam version only.
- A PC VR headset with an OpenXR runtime set as the active one (Virtual Desktop, SteamVR, the
  Oculus/Meta PC software, ...).
- A strong graphics card: the world is drawn twice, at the size the headset asks for.
- Plenty of memory. Leave Windows' page file on: without one a PC with 32 GB ran out.

## Installing

**[Download the latest version](https://github.com/jlottes/odyssey-vr/releases)** (the zip under "Assets")
and unpack it. The mod is two files. Copy them into the game's folder, next to `ACOdyssey.exe`:

- `dxgi.dll`
- `openxr_loader.dll`

Nothing else is needed, and none of the game's files are changed. To remove the mod, delete the
two files (and `vr_config.txt`, `vrframework.log` and the `vr_logs` folder, which the mod makes
there).

In the game's own settings:

| Setting | Value |
| --- | --- |
| Window mode | Windowed |
| VSync | Off |
| FPS limit | Off |
| HDR | Off |
| Depth of field | Off |
| Anti-aliasing | On (it works for both eyes; leave "Smooth jagged edges" in the mod's menu unticked then) |

Start the headset's PC connection first, then the game. The game's window on the desktop shows
the left eye; the mod sizes it to what the headset asks for, which can be larger than the screen.

## Using it

- **F11** opens the mod's menu (in the headset it is a panel standing in the room). Its groups:
  *Comfort and view*, *HUD*, *Game menus and loading screens*, *Camera and aiming*, *Picture and
  speed*, *Advanced*, *Debugging*. Changes are kept in `vr_config.txt` in the game's folder;
  delete that file to go back to the settings the mod comes with.
- **Recenter view**: the button at the top of the menu, or the number pad's minus key (the key
  can be changed there).
- **Something looks wrong in one eye, or cut off?** Untick "Speed-ups" under *Picture and speed*. If
  that helps, tick it again and try the six under *Advanced* one at a time, to find which it is.
- **Too slow, or not sharp enough?** Change "Resolution Modifier" in the game's own graphics
  settings: it sets how finely the world is drawn inside the picture the headset gets.

## If something is wrong

Everything the mod does is written to `vrframework.log` in the game's folder (the logs of earlier
runs are kept in `vr_logs`). The first line of the F11 menu says whether VR is running and
whether both eyes are being drawn; if something could not be set up, the menu says so in words.

If the mod cannot draw both eyes on your PC it falls back to an older way, one eye each game
frame, which works but is less smooth.

This repository is set up so that a problem can be worked on with
[Claude Code](https://claude.com/claude-code): open the folder in it and describe what you see.
`CLAUDE.md` and [`docs/DIAGNOSING.md`](docs/DIAGNOSING.md) tell it how the mod is put together,
what the log's lines mean, and which tools exist for finding a wrong picture, a freeze or a
slowdown ("Show the developer's tools" under *Debugging* in the menu switches the recorders on).
[`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md) is the map of the mod and says what was learned while
building it, including what was tried and did not work.

[Report a problem here](https://github.com/jlottes/odyssey-vr/issues). When you do, attach `vrframework.log`. Look through it first: it says which headset you
use and which programs took the keyboard or mouse from the game.

## Building

You need Windows, Visual Studio 2022 (or its Build Tools) with the C++ workload, which brings
CMake and Ninja. The libraries used are included, so nothing is downloaded.

```
build.bat
```

builds `dxgi.dll` and `openxr_loader.dll` into `out\`. `build.bat install` also copies them into
the game's folder (the Steam library's usual place; give another folder as a second argument).
The game must not be running.

By hand, from an "x64 Native Tools Command Prompt for VS 2022":

```
cmake -S . -B build -G Ninja -Wno-dev -DCMAKE_BUILD_TYPE=Release -DHOOK_METHOD=dxgi -DSIGNATURE_SCAN=ON "-DCMAKE_CXX_FLAGS=/EHsc /Zc:__cplusplus /utf-8 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR"
cmake --build build --target anvil_vr_Odyssey openxr_loader
```

## How it works, briefly

- `dxgi.dll` is loaded by the game in place of the system's library of that name and passes
  everything on to it. From there the mod hooks Direct3D 11 and a few of the game's own functions
  (the camera, the HUD's layout), found by searching the game's code for known patterns.
- The game records its drawing in command lists on several threads. For every list the mod
  records a second one for the other eye and plays it right after the game's.
- The game's vertex-stage shaders are altered as the game creates them, in memory, so that the
  same shader can draw for either eye. A few pixel shaders are changed the same way to remove the
  fades. Nothing is written to disk for this and no shader files are shipped.
- The two pictures go to the headset through OpenXR with the head pose they were drawn for.

More in [`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md).

## Credits and licence

- [mutars/anvilengine2vr](https://github.com/mutars/anvilengine2vr) by mutars: the project this is a
  fork of. The game's camera hooks and the way into the engine began there. One helper goes back to
  mutars' [starfield2vr](https://github.com/mutars/starfield2vr).
- [REFramework](https://github.com/praydog/REFramework) by praydog, which that project builds on.
- [vrframework](https://github.com/elliotttate/vrframework) by Elliott Tate, a scaffold and guide made
  from REFramework, from which the framework here was built up.
- The libraries in `extern/deps`: Dear ImGui, GLM, the OpenXR SDK, SafetyHook, spdlog, Zydis. Their
  licences are in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).
- Most of the code and text added here was written with [Claude Code](https://claude.com/claude-code).

MIT licence, see [LICENSE](LICENSE) and [extern/vrframework/LICENSE](extern/vrframework/LICENSE). This
is a fan-made modification; it is not affiliated with or endorsed by Ubisoft. You need your own copy
of the game.
