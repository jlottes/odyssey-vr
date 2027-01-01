# Finding out what is wrong

For whoever works on a fault in the mod: a person, or Claude Code opened on this repository. It
says where the evidence is, what a healthy run looks like, and which tool answers which question.
The rule that saved the most time while the mod was built: **make the mod write down what
happens, then read it.** Do not guess at a fix and try it in the headset; every such round costs
minutes and proves little. Nearly every fault below was named by a record or a comparison.

Nothing is known to work on a PC until it has been run there. Say plainly what was not run.

## Where things are

In the game's folder (next to `ACOdyssey.exe`):

| File | What it is |
| --- | --- |
| `dxgi.dll`, `openxr_loader.dll` | the mod |
| `vrframework.log` | the log of the current or last run, rewritten at each start |
| `vr_logs\` | the logs of the 40 runs before it, named by when they ended |
| `vr_config.txt` | the settings; also holds settings that have no box in the menu (see below) |
| `vrframework_crash.dmp` | written when the game crashes with the mod loaded |
| `vr_capture\` | everything the recorders save. **It grows fast** (a comparison of both eyes is about 550 MB): empty it when done |
| `vr_shader_dump\` | only with `vr_shader_dump.txt`: every shader the game made |

Switch files, in the same folder. None is needed for playing; each switches a study aid on at the
next start. The content is the word `on` unless said otherwise.

| File | What it switches on |
| --- | --- |
| `vr_frame_log.txt` | the drawing-step recorder's button in the developer's tools |
| `vr_shader_dump.txt` | every shader's code kept in `vr_shader_dump\all_shaders.bin`, and readable listings of pixel shaders (about 100 MB, written at every start) |
| `vr_rig_mode.txt` | `on`: a simulated headset, no real one needed (see "Runs with nobody at the PC") |
| `vr_rig.txt`, `vr_rig_go.txt` | the simulated headset's script, and the trigger that starts it |
| `vr_window.txt` | experiments with the game's window (`hooks/WindowLab.hpp` lists its lines) |

In this repository:

- `extern/vrframework/` - the VR framework. `src/mods/VR.cpp` is the centre: head poses, what is
  sent to the headset, the menu. `src/hooks/SceneTwin.cpp` draws the second eye (its header says
  how). `src/hooks/FrameLog.cpp` holds the hooks on Direct3D's drawing functions.
  `src/hooks/ShaderList.cpp` and `src/vr/ShaderShift.cpp` alter the game's shaders as they are
  made. `src/vr/runtimes/OpenXR.cpp` talks to the headset.
- `games/Odyssey/engine/` - the game's side: camera hooks (`EngineCameraModule.cpp`), the menu's
  layout (`EngineEntry.cpp`), the closer view (`GameCamera.cpp`), the test rig (`TestRig.cpp`).
  `memory/offsets.h` holds the patterns by which the game's own functions are found.
- `tools/unattended/` - starting and driving the game from a script, with the simulated headset.
- `tools/analysis/` - Python used on recordings (written for another machine; the paths at the
  top of each need changing).
- `docs/HOW_IT_WORKS.md` - the map of the mod's parts, and what was learned while building it. Look
  there before trying an idea.

## A healthy start, in the log

In this order, within the first half minute:

1. `[FrameLog] for second lists: 80 state-setting functions hooked, 0 failed` and
   `[FrameLog] 47 functions hooked, 0 failed` - the mod can see and repeat the game's drawing.
2. `[VR] OpenXR system: ...` and `[VR] OpenXR initialized; recommended W x H per eye` - a headset
   answered. (`[VR] OpenXR unavailable: ...` - none did; the text after it is the runtime's
   reason.)
3. `[SceneTwin] both eyes every game frame: switched on (vertex-stage shaders altered so far: N;
   not needing it: n; not understood: 0; refused by Direct3D: 0)` - about a second after the
   headset comes into use. N is a few thousand by then. `NOT switched on: <why>` instead means
   the mod stays with one eye each game frame.
4. `[GameCamera] found ...` - the game's camera settings, for the closer view (after a save is
   loaded).

While playing, about every five seconds: one long line `[SceneTwin] Repeated last frame: ...`.
It is the mod's whole state in counts. The ones that matter first:

- `steps NOT drawn for the other eye: 0` - anything else is geometry missing from the right eye.
- `second lists whose eye shift was not known: 0`
- `the other eye's motion picture put right last frame: 1 time(s)` - 0, or `so far not done when
  due` rising: moving things smear or shimmer in the right eye (temporal anti-aliasing and
  reflections read that picture).
- `Solid-world pictures given to the other eye as plain copies of the game's eye's last frame
  (should be 0)` - not 0: something in the right eye is flat, the same as in the left.
- `repeated steps last frame with a small eye-dependent buffer left unchanged: 0`
- `not understood: 0; refused by Direct3D: 0` - shaders the mod could not alter.
- `Game frames, present to present, over the last N: X ms on average, longest Y ms` - the speed.
- `Graphics-card memory in use by the game: A MB of B MB allowed` - near the limit, everything
  slows down.

`tools/unattended/check_report.py` picks these out of a log and prints them as a table, two runs
side by side if asked.

## The developer's tools

F11, *Debugging*, "Show the developer's tools". Everything there is for study; none of it is
needed for playing, and some of it slows the game while it is on.

- **Save both eyes' pictures** (in *Debugging* itself): compares, for one frame, everything the
  two eyes draw into ("twins"). (With it: `hud_last_colour_*`, `hud_last_depth_*` and
  `hud_panel<n>_*`, the HUD's pictures of that frame.) The log gets one `compare:` line per picture or buffer (THE SAME /
  DIFFERS in x%) and a last line `compare: the finished picture and its twin differ (...)`. The
  ones that differ are saved to `vr_capture\twincmp<n>_*` as raw `.bin` files (width, height and
  format are in the name). A picture that should depend on the eye and is THE SAME, or one that
  should not and DIFFERS, is where to look. A picture or buffer of the right eye that is about
  to be given the left eye's contents is named too (`compare: twin N is waiting to be copied
  again from the game's eye's ...; why: ...`), and the log's `what one frame did with the solid
  world's pictures` lists every such copy of that frame with its reason. With it comes
  `vr_capture\depth_steps_<n>.txt`: every step that draws with the scene's depth, how it is drawn
  for the right eye, and in its last column the inputs that have a right-eye version and which
  version the right eye's drawing was given (`GAME(...)` = the left eye's; `t55@2` = the
  left eye's had been written twice earlier in the same list; the `list` column counts the lists).
  `tools/analysis/eye_faults.py <vr_capture> <n>` counts two faults in such a save without
  looking: things in an eye's depth that were never drawn into its colour pictures (and at how
  many of the right eye's the left eye has something nearer), and sky without clouds. (Not the
  sky while the clouds are worked out once for both eyes: their picture is then not saved.)
  The numbering starts at 1 again with every start of the game: move a run's files into a
  folder of their own before the next.
- **Write down which shaders and constants the second copy uses**: `vr_capture\twin_uses_<n>.txt`,
  for finding which shader reads the camera from where.
- **Record the drawing steps of two frames** (needs `vr_frame_log.txt`): 
  `vr_capture\frame_steps_<n>.txt`, one line per drawing step in the order recorded: thread,
  context, shader, the pictures drawn into and read. The game records its lists on several
  threads; order them by their `EXECUTE` lines to get the order of drawing.
- **Save the game's working pictures of 4 frames**: the intermediate pictures of a frame, large.
- **Measure where the graphics card's time goes**: per part of the frame, written to the log.
- **Find the freeze**: after every batch of drawing the mod waits for the graphics card, so that
  when it stops the log names the list and the step (`FIND: the graphics card has been busy for
  ... with ...`). Much slower; for that hunt only. It is remembered between runs: switch it off
  again.
- **The parts of drawing the world once for each eye, one by one**: the both-eyes mode taken
  apart (the repeat alone with the same camera, then the other eye's camera, then shown as two
  eyes). With the same camera every twin must come out THE SAME as its original: that tests the
  machinery without the camera.
- **Record one second of frames**: the pictures as presented, to `vr_capture\burst<n>_*.bmp`.

Settings with no box, in `vr_config.txt` (edit with the game closed). Each switches one part of
the both-eyes mode off so that a fault can be pinned on it or cleared of it:

| Setting | Default | Off means |
| --- | --- | --- |
| `VR_UseSpeedUps` | true | (a box: "Speed-ups" under *Picture and speed*) none of the six below. First thing to try when one eye shows something stale or cut off; then the six one at a time (boxes under *Advanced*; none needs another) |
| `VR_CloudsOnce` | true | the clouds are worked out for each eye |
| `VR_FogOnce` | true | the fog's lit volume is worked out for each eye |
| `VR_LeaveOutSides` | true | the sides of each eye's picture that the headset does not show are drawn |
| `VR_TrimColumns` | true | (no box; part of the one above) as above, for the inner side of the left eye's colour pictures only |
| `VR_TrimRows` | true | the picture reaches as far up as down, though the headset shows less at the top |
| `VR_LessSettingUp` | true | buffers are copied, and settings put back, around every step repeated for the right eye |
| `VR_LeaveOutCorners` | true | the corners of each eye's picture that the lenses hide are drawn (black in the window and in saved pictures while they are left out) |
| `VR_ShadowTablePerEye` | true | the right eye reads the left eye's table of shadow projections (shadows of torches and the moon land beside things) |
| `VR_LightListPerEye` | true | the right eye reads the left eye's list of lights |
| `VR_CullingGapsSidewaysOnly` | true | the game closes gaps one square wide in its depth pyramid, and in the headset's tall picture reaches two squares up and down: a far thing seen through a low gap (under a fence, at a window's foot) is black in BOTH eyes |
| `VR_CubeMapsPerEye` | true | reflections' cube maps are not corrected for the eye |
| `VR_CloudSkyBothEyes` | true | the shared clouds are worked out only where the left eye sees far enough (black blocks in the right eye's sky beside near things) |
| `VR_SpraySimulatedOnce` | true | the sea's spray is simulated once for each eye |
| `VR_FixedMainEye` | true | the game's picture changes eye every frame instead of always being the left |
| `VR_MarkersFar` | true | object markers are placed as the game places them |
| `VR_ScenesFillView` | true | the game's black bars above and below its in-engine scenes and dialogs are drawn |
| `VR_MenuPanel` | true | the F11 menu is drawn into the game's picture instead of a panel in the room |
| `VR_NativePicture` | true | the picture has the size of the game's window instead of what the headset asks for |
| `VR_TwoEyes` | true | one eye is drawn each game frame (the older way) |

## By symptom

**Nothing in the headset.** The first line of the F11 menu (it also shows on the desktop). In the
log: `[VR] OpenXR unavailable: <reason>`. `XR_ERROR_FORM_FACTOR_UNAVAILABLE` means the runtime is
there but no headset is connected to it. Check which OpenXR runtime is the active one.

**The menu's first line says "one eye drawn each frame".** Both eyes could not be switched on.
The log says why: `NOT switched on: ...`, or a `[FrameLog]` line with `failed` not 0. Another
program that hooks Direct3D (an overlay, another mod's `dxgi.dll` or `d3d11.dll`) is the usual
cause; so is anything that makes the game create its graphics device before the mod is loaded.

**The game does not start, or the mod does nothing, after a game update.** `Failed to hook
m_onCalcProjection` (or `m_onCalcMvp`, `m_onCameraGetForwardHook`, `m_onCalcUIViewportHook`,
`task`) in the log, each after a line `FuncRelocation '<name>': NOT FOUND by its pattern` (or
`InstructionRelocation ...`): a place of the game's was not found by its pattern, so this is
another version of the game than the mod was made for (Steam, 1.5.6). That part of the mod is
left out, and the F11 menu's top says so. The patterns are in
`games/Odyssey/engine/memory/offsets.h`. A line `... mismatch: scanned=... fallback=...` is
harmless: the place was found, elsewhere than in the version the mod was made on.

**Something is different in one eye** (missing, flat, in the wrong place, lit differently, a
shadow beside its object, flicker in one eye only). Close one eye, then the other, to say which:
the left eye is the game's own picture, the right eye is the mod's. Then:
1. the counts above in `Repeated last frame`;
2. "Speed-ups" unticked, and if that helps the six one at a time; then the other settings in the table, one at a time;
3. "Save both eyes' pictures" at the place where it shows, and read the `compare:` lines;
4. to find the shader: the drawing-step recorder, and the shader listings (`vr_shader_dump.txt`;
   `tools/analysis/shaders/` reads them). `SceneTwin.cpp` changes the camera block
   (`patch_camera_block`) and other buffers with eye-dependent values for the second eye; a
   shader that takes the eye's place from a buffer the mod does not know keeps the left eye's.

**Black blocks in the right eye's sky beside a near thing** (the player's figure, somebody spoken
to; a grid of 32 pixels). The clouds are worked out once for both eyes and only where an eye sees
far enough. The log, every 600 frames: `the shared clouds' sky test took both eyes' depth 1.00
times a frame (in use)`. 0.00 there, or `... is left to the game's eye alone: <reason>`, says why
the right eye is not counted. `VR_CloudsOnce` off works the clouds out for each eye (slower) and
must make it go away. `eye_faults.py` counts it in a saved comparison.

**A far thing black in both eyes, while only a few rows of it show** (through a gap under a
fence, at the foot of a window; it comes back when more of it shows). `eye_faults.py` counts the
same holes in both eyes. This was the game's filling of gaps in its depth pyramid (26 Dec 2026;
`SceneTwin.cpp`, "the depth pyramid's gap filling"): the mod stops the filling of gaps above and
below where the game's step reaches two rows of the pyramid, and leaves the sideways filling.
The log must say `the game's step looks 1/512.0 across and 1/122.3 up and down for gaps, 2.1
rows of the pyramid (...): gaps above and below are no longer filled`, then `gaps above and
below not filled, for both eyes (1.0 times a frame ...)`. `left as the game's` for a step under
a row and a half is right (a second pyramid has 1.2). No such line at all: the mod no longer
knows the game's block (another game version?). To see the pyramid itself: a comparison (`both`)
keeps it as `twincmp<n>_<twin>_512x256_fmt41_a.bin` and `_b.bin` (floats, 1 - depth; level 0
first), once before and once after the game's gap step; against the eye's depth picture a square
must hold the farthest depth of its pixels. To find at which tilt a thing goes black:
`tools\unattended\tilt_sweep.ps1`, then `tools\analysis\dark_runs.py`. `gap_filling.rig`
counts the holes with the fix on, off and on, and measures
the card's time each way.

**A piece of the ground gone for single frames, both eyes at once** (what is under it shows,
dark). Not holes: `eye_faults.py` counts nothing, the thing is missing from the depth too. This
came when the gap filling above was switched off altogether (tried on 26 Dec, taken out): the
game needs its sideways filling. A full comparison rarely catches such a frame; "Record one
second of frames" does, and `tools\unattended\ground_flicker.rig` with
`tools\analysis\dark_frames.py` counts them (at one place 18 of 360
with the filling off, none with the game's own or with the fix as it is).

**The view stretched and mostly off to one side after a change in the game's Options.** On
"Apply" the game remakes its picture at its full-screen size (1920 x 1080 here) while the mod
keeps the window at the headset's size. Look for `ResizeBuffers 1920x1080` followed within two
seconds by "[Window] the game's picture is 1920 x 1080 while its window's inside is 2624 x 2752
...", two more `ResizeBuffers` and "[Window] the game's picture is 2624 x 2752 again, the size
asked for" (`windowlab::picture_is`, 27 Dec). If the last line does not come, or "LEFT AS IT IS"
does, the game did not follow the window: put `probe` into `vr_window.txt` in the game's folder
to see what it does with its window, and leaving and starting the game puts the picture right.

**Single things black, or flashing black, in the right eye** (never in the left). The game draws
many things twice: their depth first, their colour afterwards only where the depth is equal. If
the right eye's two passes do not draw the same things, a thing is in its depth and not in its
colour, and comes out black. `eye_faults.py` on a saved comparison says how many such pixels and
where; then `depth_steps_<n>.txt` (a `GAME(...)` among a step's inputs: that pass read the left
eye's table of what to draw) and the one-frame record's `copied again from the game's eye's`
lines. If `eye_faults.py` says the left eye has something nearer at (nearly) all of those pixels,
it is the game's culling: its test "is this hidden behind something" is being given the left
eye's depth or place. The log, every 600 frames: `culling of the eye's own (in use): ... built
2.0 times a frame without the game's eye's picture of last frame's depth, and its culling steps
were given the other eye's place 48.2 times a frame`; zeros there while both eyes are drawn, or
`switched off: VR_CullingPerEye`, is the fault. The uses record (`twin_uses_<n>.txt`) shows what
the culling steps read (`cs100=t42`: the depth pyramid's right-eye version), and "Find what
stops the graphics card" counts how many of the right eye's lists of what to draw differ from
the left eye's. A larger world scale makes all of this worse and easier to catch (the eyes
stand further apart in the game's world).

**A light or the shine on metal missing in the right eye only, on and off** (never in the left;
no holes). The game sorts the screen into classes by the kinds of lights in each 16-pixel tile
and lights each class with its own shader; the kinds come from the light list, which the mod
copies for the right eye. `tools/analysis/light_classes.py <vr_capture> <n>` on a saved comparison
says whether the right eye's list differs from the left's in anything but the lights' places
(`<-- the other eye's list is spoiled there`) and which classes hold tiles in one eye only. The
log: `the light list: pair N ... is not a light ...: the list ends there` is the mod stopping at
what the game left behind the last light (13 Dec 2026: before that, such a left-over was taken
for a light and two real lights' kinds were overwritten). `VR_LightListPerEye` false in
`vr_config.txt` gives the right eye the left eye's list untouched, for comparing.

**The keyboard and mouse stop working in the game** (another window has taken them). The log has
a `[Focus]` line each time: which program Windows put in front, where the mouse pointer was
(`OUTSIDE the game's picture`: a click beside the window), which buttons and window-switching
keys were down, what was in front a quarter of a second later, and how long it lasted.
(13 Dec 2026: `explorer.exe`, class `Shell_TrayWnd`, pointer on the screen's last row with a mouse
button down: a click on the taskbar, which lies on top of a game window larger than the desktop.
Since then the pointer is confined to the game's picture while the game is in front: `[Focus]
the mouse pointer is kept inside the game's picture ...`. If that line is missing, or the loss
line shows the pointer outside the rectangle it names, the confinement is not holding;
`VR_KeepPointerInGame` false in `vr_config.txt` switches it off.)

**The picture freezes** (and the PC may stall for seconds: the graphics card stopped answering).
The log's last lines: `STUCK: no present for N s and the graphics card has not answered these
lists yet` names the lists in flight. If that does not say enough, start again with "Find the freeze" on and repeat what led to it. The log of the frozen
run is in `vr_logs` after the next start. (The freeze of 30 Nov 2026, the worst fault in the
mod's history, was the right eye's indirect draws reading their counts from a buffer the game
had already reused.)

**A stall of about a minute, then five frames a second** (headset connected through streaming
software such as Virtual Desktop). The log looks like a freeze, but: the card's readings in the
`STUCK` lines are `0% busy` at idle power, the oldest list not answered is `the GAME's list`, the
game goes on after the reset, and from then every `slow frame` line has 100 to 200 ms in
`xrEndFrame`. Then it was the streaming program's work on the card that stopped, not the mod's.
Check: Windows' Application log, `LiveKernelEvent`, `P1: 141`; its `P5` is the id (in hex) of
the process whose work timed out. Compare it with the game's and the streamer's. The streamer's
own log (Virtual Desktop: `C:\ProgramData\Virtual Desktop\StreamerLog.txt`) has an error line at
the same second. Restart the streamer and the game; another video codec in the streamer is the
thing to try. (Seen three times, 1 to 3 Dec 2026.)

**Black bars above and below in a dialog or an in-engine scene.** The game paints them last,
straight onto the finished picture, and the mod leaves them out: `the game's black bars over its
scenes: left out (4 last frame)` in the status line. `drawn as the game draws them` there means
the flat screen is up or `VR_ScenesFillView` is false. If the bars are back after a game update,
look for `a plain opaque rectangle drawn straight onto the finished picture with pixel shader
...`: the bars' shader has changed (`k_bar_shader` in `SceneTwin.cpp`).

**A place in the game stays on the flat screen** (no menu up, the world is there). The mod
shows the world in the headset only while it knows one of the game's cameras as the world's. Look
for `the game's main camera: not worked out for 8 frames ...` with no `back` after it, and then
for `the main camera has been missing for N frames with no menu up; D drawing calls ...; the
cameras of the last frame: [projection: near, far, angle, shape] ... [view: ...]`: it lists what
the game's cameras are there. A world's camera sees further than 1,201 m (the Animus: 40,000), or
sees 1,200 m while the game draws a world with it (outside the Animus). For the second kind the
title, the loading scene and the world share one camera, and the mod tells them apart by the
number of drawing calls and the loading scene's angle: `a world drawn with the camera that sees
1,200 m ...: it is taken for the main camera after 30 frames that speak for it (N drawing calls
..., the view's angle A)` and `no longer, after 8 frames in which <reason>`; while it is on,
every 3,000 frames `the world outside the Animus ...: the fewest drawing calls in a frame N`.
The rule and its numbers are at `world_camera` and `judge_near_world` in
`EngineCameraModule.cpp`. If the picture goes back and forth between flat and both eyes there,
or the loading scene leaves the flat screen, these lines say which number was crossed.

**The mouse pointer in a menu the game lays over the world** (a message board, say: the world
stays in view, the menu is on the HUD's panel). The game's pointer is Windows' own; the mod draws
one in its place, onto the panel's picture while the HUD is a panel, else into the game's
picture. On the panel it is drawn where the game takes the mouse to be, which is further from
the middle of the HUD's rectangle than Windows' pointer is (the game works the mouse out through
the headset's field of view). Look for `[VR] the game shows its mouse pointer
with the world in view ...: the pointer is drawn onto the panel, at X, Y of the game's picture
(Windows' pointer is at X, Y; ... A times as far across and B times as far down); the panel
shows the part ...` and `no longer drawn onto the HUD's panel: it was for N frames, in M of them
beside the part the panel shows` (beside it, the pointer is not to be seen in the headset).
With a Quest 3 and the HUD's own sizes A is 1.45 and B 3.45. If what lights up is not what the
pointer is on: `tools\unattended\pointer_map.py`, in a game started with the simulated headset
(`run.ps1 -native -keep`) and standing at such a menu, measures the two factors from which row
lights up where, and with `-check` keeps pictures of the panel with the pointer on it
(`vr_capture\hud_probe<n>_*`; `tools/analysis/hud_panel.py` makes a PNG of one). A save by hand
("Save both eyes' pictures" writes `vr_capture\hud_panel<n>_WxH_fmt28.bin`) shows the pointer
where the F11 button was clicked from, not where it was on the menu. `[Focus] something other
than the mod ... confines the mouse pointer to ...` is the part of its window the game takes for
the mouse's.

**A video the game plays fills the view** (or the picture goes onto the flat screen in play).
The rule is in the log: `the game's drawing: next to nothing for 8 frames ... a video the game
plays` and `no longer a video's`; every 3000 frames `the game's own drawing calls a frame ...:
fewest N, most M`. A video has next to none, the world thousands; the line is drawn at 256
(`scenetwin::frames_without_drawing`). It needs the hooks into the game's drawing: with one eye
drawn each game frame, videos fill the view as before.

**It is slow, or movement is not smooth.** The `[SceneTwin] pace:` line, one every 600 frames
while both eyes are drawn: the average frame; the frames with an even and an odd number apart and
how much a frame differs from the one before (frames that come short and long in turn mean
something waits for the graphics card on every second frame only: that was the aiming dot's
read-back until 26 Dec); where the presenting thread's time goes (`xrWaitFrame`, the hand-over,
reading pixels back, the game's own drawing between presents); the processor's time by thread,
the busiest named by the module they started in (`nvwgf2umx.dll` is the NVIDIA driver's own
worker: when it is near 100% the limit is the number of drawing calls, not pixels); how busy the
card is. Also `slow frame N: ...` lines; the developer's tools' "Measure where the graphics card's
time goes" (the card's own clock: it cannot tell a busy card from one waiting for the driver);
the "Speed-ups" box and the six under *Advanced*. The game's "Resolution Modifier" is the lever for the
card: both eyes are drawn at the size the headset asks for.

**The aiming dot does not show.** `[Reticle] ... a reticle: the aiming dot is shown` says the
game's reticle was found in the HUD's picture; `[ACOdyssey] the aiming dot is drawn at X, Y of
the game's picture` says the dot is really drawn (X, Y is the picture's middle; it is in the
game's own eye only). The first without the second: something on the way (the game shows its
mouse pointer, a menu is up, the flat screen is shown). A line `the game shows its mouse pointer
with the world in view` at that moment with no menu up would mean the overlay went to the HUD's
panel (the fault of 25 to 26 Dec).

**The game crashes.** `[crash] first-chance exception ...` lines with a stack, then
`[crash] memory at that moment: the PC could promise about N MB more ...` and
`[crash] wrote minidump: vrframework_crash.dmp, N KB` (or `NO minidump: ...` with the reason; an
older `vrframework_crash.dmp` is then of an earlier crash). The rig's `crash` makes the game crash
on purpose to try this (`faults_b.rig`). First-chance exceptions ("execute address ...") right at the start, at
the moment the hooks are put in, are normal: the hooking library makes the code it changes
unreachable for that instant and sends a thread that runs into it on its way.
`tools/analysis/crash_stack.py` reads the stack lines.

A crash in the mod's own code (`UNHANDLED exception ... at dxgi.dll+0x...`): the address means
something only for the very build that crashed, and no symbols are kept. But the dump keeps the
registers and 256 bytes of code around the fault: `python tools/analysis/dump_fault.py
vrframework_crash.dmp` prints them, and a few instructions usually say which loop it was (the
same bytes can be looked for in a DLL built from the same source, whose `dxgi.map` in the build
folder names the function). Look first whether the read address is one register plus 4 or 8
times another: an index gone wrong. So were three crashes from 11 to 26 Dec 2026 read (the
light list, an index of 4294967295). A line `[SceneTwin] the light list:
pair N ... has its record at ..., far outside the list's ...` is that case met and survived.

A crash in the game's own code that reads address 0 (`UNHANDLED exception 0xc0000005 at
ACOdyssey.exe+... read address 0x0`), perhaps with other programs dying at the same moment: look
at the `[crash] memory at that moment` line, the `[SceneTwin] MEMORY LOW` lines (written when
less than 1 GB is left; the F11 menu's top says the same to the player) and the
`[SceneTwin] memory:` lines before it ("the PC: C of L GB committed"). Within about 1 GB of
the limit the PC has run out of memory it can promise, which happens on a PC without a page file
however much RAM is free; Windows' System log then has "diagnosed a low virtual memory
condition" (Resource-Exhaustion-Detector, 2004) naming the programs. Compare the game's own
figure and the rest (C minus the game's) with earlier sessions' in `vr_logs\` to see which
grew.

**One eye much darker or brighter than the other** (for a moment, in a dialog or a scene the
game directs). The game measures the picture's brightness at one spot and sets its exposure by
it; the mod leaves that to the game's own eye and both eyes read the result: `[SceneTwin] the
scene's brightness is measured once, by the game's own eye, for both eyes: 2.0 steps a frame are
left to it`. 0.0 there in play means the game's shaders for it were not recognised (names
`SceneLuminancePass_...`, `UpdateExposurePass_...`), and each eye is measuring for itself again,
in a picture whose side strip is not drawn. If the line is right and the eyes still differ, it
is the lighting: a comparison inside the moment (`tools\unattended\dialog_dark.ps1 -armFrom`,
which asks for it before the key is pressed) and the first scene-sized picture that differs.

**A marker (over a person, loot, an objective) floats too near or too far, or beside its thing.**
`[Markers] the game tells what its object markers mark` near the start: the game's function was
found. Then, every ten seconds, `[SceneTwin] the markers on what they mark: 2 found (2 at the
distance of what the game says they mark, ...`, with each one's place in the picture and distance
at the end. Fewer told than found: the rest are judged by the picture (a person below, or what the
marker covers), which can be wrong. `tools/markerpaint_test` runs that step on a saved frame.

**No haze over the distance, or straight cuts through the clouds, with "Leave out the rows at the
top" ticked.** Some of the game's steps assume the picture's middle is straight ahead and have to be
told otherwise: `[SceneTwin] a view that is not centred: in use`, then lines ending in `put right`.
Without those the correction is not running. Clouds or haze that flicker for single frames: the line
`buffers new to their step, written again in time: ...; not in time (one frame wrong), since the start: ...`
(every 600 frames); the second count should stay at a few from loading. To find a number that is still wrong: the rig's `both`
at speed-ups 0 with the box on and off, then `tools/analysis/view_shape.py`.

**Dark steps, in blocks, above the edges of rocks under water**, both eyes, only with "Leave out the
top neither eye is shown" on. The game first draws a coarse grid (64 x 64 cells) into the distances
there, placed with a matrix that takes the view to be centred. The log must say `the grid drawn into
the distances under water is put right too` after the first dive (31 Dec 2026; `k_centred` in
`ShaderList.cpp`, `note_centred_drawing` in `SceneTwin.cpp`).

**Fog missing in a blocky outline beside something near** (people in a dialog), right eye only, gone when
"Work out the fog once for both eyes" is unticked. The shared fog is worked out only as far as the
farthest thing in each small square, and the game's own eye has the near thing there. The log must say
`the shared fog's reach, a frame: ... steps went by the farther of both eyes' distances (in use)`, more than
0 steps, and 0 for "not ready yet" (31 Dec 2026; "the shared fog's reach" in `SceneTwin.cpp`; rig: `fogboth 0|1`).
The clouds' version of it: black blocks of sky (`the shared clouds' sky test`).

**The closer view does not hold, or markers come loose.** `[GameCamera]` lines: the game's
camera settings are found by scanning memory after a save is loaded; "Look again" under *Camera
and aiming* repeats it. Until they are found the picture is moved instead.

## Runs with nobody at the PC

With `vr_rig_mode.txt` = `on` the mod pretends a headset (the Quest 3's figures; `on rift`: the
Rift CV1's) and can run a script of head turns, settings and recordings (`TestRig.h` lists the
commands). Faults that show in the log or in a saved picture can be found this way without
putting the headset on. The scripts in `tools/unattended/`:

- `run.ps1` starts the game through Steam, loads a save, optionally walks, runs a rig script
  (`-rig <file>`), keeps the log as `%TEMP%\anvilvr_runs\<tag>.log` and closes the game.
- `check.ps1 <tag> [-against <tag>] [-noFiles]` is the standing check that both eyes are drawn
  and look right: `check.rig` saves each eye's picture with the head level and turned, and one
  comparison; `check_report.py` prints the counts and puts the pictures side by side
  (`<tag>_eyes.png`). Run it before and after a change to the second eye's drawing.
- `drive.ps1` sends keys and clicks and takes screenshots; `menu_shots.ps1` photographs the F11
  menu; the `.rig` files are scripts for particular hunts (`holes.rig`: eight comparisons with
  the game's camera turned between, for `eye_faults.py`).
- `rig_more.ps1 -rig <file> [-shot <name.png>]` runs one more rig script in a game left running
  by `run.ps1 -keep` and keeps a picture of the window. Afterwards copy the log, close the game
  and run `native_picture.ps1 restore`.
- `run.ps1 -native` leaves the picture as large as the mod makes it for the headset (the other
  runs use a window of 1904 x 1762); the clicks are carried over to that window.
- `pointer_map.py [-check] [width,height ...]` measures where the game takes the mouse to be in
  a menu it lays over the world (see "The mouse pointer in a menu ..." above).
- `run.ps1 -native -headset 2112x2304` gives the simulated Quest the picture size Virtual Desktop
  suggests, so the game draws 2624 x 2752 (`-headset WxH` in general; without
  it the simulated Quest has Air Link's 1824 x 1968). `card_a.rig` then measures where the card's
  time goes at that size (the split with speed-ups 4 and 3, then the profile of both eyes for
  `profile_table.py`), `card_c.rig` (with `-headset 1699x1931`) what a picture of only the shown
  part would cost.
- `counts.rig` (same start) asks whether the two eyes draw the same amount: the card's time with
  "culling per eye" on and off, then the "FIND: COUNTS" tables (what the indirect draws of the
  game's lists and of ours really draw, by kind of step).
- `pace.rig` compares the frames' pace with the aiming dot's detector reading pixels back in its
  three ways (the rig's `aimread 0|1|2`) and then aims the bow for the dot; read the log's
  `[SceneTwin] pace:` lines between its marks.
- "Less repeated setting-up for the second eye" (`VR_LessSettingUp`; called level 5 in the log and
  in older scripts, from when the speed-ups were a slider) reports itself every 600 frames: `[SceneTwin] speed-ups, level 5: ... X steps drawn
  one by one left their settings selected; ... inputs put back before steps of the solid world`.
  To judge it or anything like it against the picture without: `level5.rig` (the card's time and the
  profile at levels 4 and 5 in turn), `level5_still.rig` and `level5_cmp.rig` (the pictures and
  every twin compared with the scene standing still), `level5_walk.rig` (aiming, the eagle, the
  pause menu).
- To compare pictures point for point the scene has to stand still: the game's photo mode does
  that (`drive.ps1 key f3` once the save is loaded; the HUD goes, the world stays as it is drawn).
  Two pictures at the same setting give the game's own noise to measure against
  (`compare_shots.py`).
- Draws that draw nothing (the game sends every thing as a draw and its culling on the card sets
  the count to 0): with "Find the freeze" (`VR_FindFreeze`, among the developer's tools) on, `FIND: EMPTY DRAWS`
  lines every 150 frames say how many of each eye's indirect draws drew nothing and how many would
  be left out, and how many of those wrongly, by three rules that go by earlier frames; with the
  profile on as well, `EMPTY:` lines say what the empty ones and the others took, by kind (the
  recorder's own copy of the counts is in both: compare with a profile taken without it).
  `empty.rig` does both standing, turning and walking. Found on 26 Dec: an empty draw costs about
  what a small one does, and knowing that it is empty costs more.
- Which repeated work comes out the same in both eyes: `same.rig` (eight `both light` and one full
  `both`, whose `twin_uses_<n>.txt` says which step writes which twin). A twin that is the same
  may only be empty at that place: compare at more than one.
- The rig's `both light` is the comparison of everything the two eyes draw into with the log's
  lines only: nothing is kept in `vr_capture` and the game is not held up. The full `both` writes
  about 1.4 GB a time at 2624 x 2752 and holds the presenting thread for over 4 s, which the log
  reports as `STUCK` lines: those are the comparison's, not a freeze. A few twins change from one
  comparison to the next by themselves (a cube map written a side at a time, a small buffer):
  compare several times at each setting before blaming a change.

These were written for one PC: the game's folder, the window's size (1904 x 1762) and one
particular save ("Manual Save 8", found in the save list by two small pictures, `manual8.png` and
`time8.png`, not shipped) are fixed inside `run.ps1`. On another PC change the folder first, and load a
save of your own as the next paragraph says. The scripts take over
the screen while they run, and a freeze stalls the whole PC: ask whoever sits at it.

Another save: `run.ps1 -listOnly` stops at the save list and keeps a picture of it; `drive.ps1
key down 80 <n>` scrolls; `run.ps1 -fromList -rowY <y> -anyPlace` loads the row at that height.
`video.ps1` then walks into a video or scene and runs a rig script when it begins (`dialog.rig`).
Every start makes the game write an autosave where the save was loaded: the player's own
autosaves are pushed out after five runs (manual saves are not touched), and the save looked for
moves one row down each time.
(`check.ps1 -rowY <y>` runs the standing check on a row found that way. That way in is new and has not
been run yet.)

`vr_rig_mode.txt` must be `off` (or gone) for playing; `run.ps1` puts it back by itself.

## What was tried and dropped

So that it is not tried again without a new reason. The code for these is gone and is not in this
repository's history.

- **One eye each game frame** is where the mod started and what it falls back to. Every way of
  making it smooth failed in its own manner: showing each pair twice, holding the game's clock so
  that both eyes show the same instant, drawing each eye with its own lopsided view.
- **Frame filling**: building the eye the game did not draw from the last pictures and the depth.
  Particles, water and anything see-through could not be placed; edges tore.
- **Moving the first eye's solid world across to the second eye** by its depth, with gaps filled
  from the eye's own last picture. Close to right, never right at edges; replaced by drawing the
  solid world for both eyes with altered shaders.
- **Telling the second eye's shaders that the camera is where the first eye is** (for the torch's
  shadows): highlights and reflections were then the same in both eyes. The second eye got tables
  of its own instead.
