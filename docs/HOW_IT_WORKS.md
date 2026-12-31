# How the mod works, and what was learned

For anyone who wants to change the mod, fix it for another version of the game, or do the same to
another game. To find a fault, read [`DIAGNOSING.md`](DIAGNOSING.md) instead. Most source files
begin with a longer account of their own part; this is the map.

Everything here was measured on the Steam version of Assassin's Creed Odyssey, 1.5.6, with
Direct3D 11. Times are from one PC and are only good for comparing with each other.

## The idea

The game draws its picture for the left eye. The mod repeats every step of that drawing that has
to do with the view, for the right eye, inside the same game frame. No picture is made up from an
earlier one, and both eyes show the same instant.

The game sends its drawing from several threads into command lists and then plays them. For every
list the game records, the mod records a second one beside it and plays it right after the game's.

## The parts

| Where | What it does |
| --- | --- |
| `src/Main.cpp`, `extern/vrframework/src/Framework.cpp` | the DLL stands in for `dxgi.dll`, passes everything on, and starts the rest |
| `extern/vrframework/src/hooks/FrameLog.cpp` | the hooks on Direct3D's drawing functions |
| `extern/vrframework/src/hooks/SceneTwin.cpp` | the second eye: what to repeat, into which pictures, with what camera |
| `extern/vrframework/src/hooks/ShaderList.cpp`, `src/vr/ShaderShift.cpp` | watch every shader the game makes and alter some |
| `extern/vrframework/src/hooks/ShaderDump.cpp` | takes the fades out of the pixel shaders |
| `extern/vrframework/src/vr/MarkerPaint.cpp` | puts object markers at the right distance |
| `extern/vrframework/src/mods/VR.cpp`, `src/vr/runtimes/OpenXR.cpp` | head poses, what goes to the headset, the menu's framework part |
| `games/Odyssey/engine/` | the game's own functions: camera, HUD, markers, the aiming dot, the menu |

## The second eye

**Twins.** A picture or buffer gets a twin the first time a repeated step writes to it. The twin
hangs on the original as private data, so it lives and dies with it. When a step that is *not*
repeated writes to something that has a twin, the twin is copied from the original again before
the next list that uses it.

**What is repeated.** A step is repeated if it writes a picture of one of the screen's sizes or
something that has a twin, or reads something that has a twin. Shadow maps, cube maps and most of
the game's own deciding what to draw are done once and read by both eyes.

**The solid world.** The two eyes look the same way through the same lens, so a point's place in
the other eye is its place in this one plus a constant, before the divide by w. The game's vertex,
geometry and domain shaders are altered in memory as they are made so that they add that constant,
read from a constant buffer in a slot the game does not use (13). With nothing there it reads as
zero and the shader behaves as before.

**Everything after it** (lighting, reflections, fog, effects, water, post effects) runs with the
game's own shaders and a copy of the game's camera block moved to the other eye
(`patch_camera_block`). Several other buffers carry values that depend on the eye and are corrected
one by one: the list of lights, the table of shadow projections, the culling's camera.

**The left eye is always the game's.** Earlier the eyes took turns, and anything that looks back at
the previous frame (smoothing over time, reflections) saw the other eye's.

**The HUD** is drawn by the game into a picture of its own. The mod keeps a copy and hands it to the
headset as a panel, and gives the step that lays it over the scene an empty picture.

## A view that is not centred

A headset shows less above the middle than below. The rows no eye is shown are left out by giving
the game a lopsided projection. Most of the game takes that well. A number of steps work with
constants that take the middle of the picture to be straight ahead: fog, clouds, haze, the light
under water. They are named in `k_centred` in `ShaderList.cpp`, found by name from the
descriptions the shaders carry, and corrected just before the game hands the buffer over. When
something looks cut, shifted or stepped only with "Leave out the top neither eye is shown" on,
another such constant is the first suspect. One is known and not corrected: the contact shade's
`SSBCCommon.camProjectionParams`.

## Object markers

The game hangs its markers about 3 m from its own camera, on the line to what they mark, which looks
wrong as soon as the head is not where that camera is. The mod hooks the function that works out
each marker's place (`games/Odyssey/engine/MarkerTargets.cpp`), so it knows the true target. The
finished marker picture is then taken apart into its markers and each is moved, for each eye, to
where its target is. `tools/memory_hunt` is how that function was found: the outlines the game draws
of people through walls gave true distances, memory was searched for the matching places, and the
pointers followed back.

## What the speed-ups are worth

At one place, 24.8 ms a frame with all on, 37 ms with none:

| Speed-up | Saves (ms a frame) |
| --- | --- |
| Less repeated setting-up for the second eye | about 6 |
| Leave out the top neither eye is shown | 1.1 to 1.6 |
| Leave out the sides each eye is not shown | 1.1 to 1.2 |
| Work out the clouds once | 0.4 to 0.5 |
| Leave out the corners the lenses hide | 0.3 to 0.4 |
| Work out the fog once | 0.2 to 0.3 |

The first goes with how many things are drawn one by one, and was 1.2 at another place. The corners
were timed on another day, at 31 ms a frame.

## What was learned the hard way

- **Drawing each thing twice in a row, switching pictures in between, is far too slow.** Whole
  second lists are not.
- **The game reuses a buffer for the counts of its indirect draws.** The second eye read counts that
  were already the next frame's, and the graphics card stopped answering. The counts are copied now.
- **Never leave one eye's depth or tables where the other eye's culling reads them.** Things then
  pass the depth test in one pass and not in the other, and come out black.
- **About half of the game's indirect draws draw nothing** (its culling on the card sets the count to
  zero). Leaving them out costs more than it saves: an empty draw costs about what a small one does,
  and knowing that it is empty costs more.
- **Reading pixels back in the same frame makes frames come short and long in turn.** Read the copy
  of the frame before.
- **A large change of picture size holds the old and the new pictures at once, for both eyes.** That
  took nearly 4 GB for a moment, and a PC without a page file ran out. The second eye now rests until
  the game has let go of the old ones.
- **A picture taller than 16:9 changes the game's own tricks.** It closes small gaps in its depth
  pyramid, by a share of the picture's height; in a tall picture that hid real things seen through
  low gaps.
- **Look at "% busy" in the log's pace line before believing a timing**, and wait two minutes after
  loading a save. A saving on the graphics card shows only when the card is the limit.

## Another version of the game

The game's functions are found by byte patterns in `games/Odyssey/engine/memory/offsets.h`; the
log names each that is not found. Shaders are recognised by a hash of their code (the
sixteen-digit numbers in the source) or by the names of what they read. After a game update look for
hashes that no longer match: `vr_shader_dump.txt` (see `DIAGNOSING.md`) writes out every shader.
