#pragma once
#include <vector>
#include <string>

// Draws the world a second time, for the eye the game does not draw: both eyes every game frame.
//
// The game draws its picture for one eye. Every drawing step, compute step, copy and clear it makes
// that has to do with the view is issued a second time into "twin" pictures of our own, reading
// twins wherever the step's inputs have one, with the camera moved to the other eye. What does not
// depend on the eye (shadow maps, cube maps, the game's own work of deciding what to draw) is done
// once and read by both.
//
// The game records most of its drawing in command lists on several threads. For each context it
// records on, a context of ours records the other eye's version of the same list; when the game
// plays a list, ours is played right after it. The solid world's geometry is drawn into the twins
// by the game's own shaders, altered when the game made them so that they add the eye's shift
// (hooks/ShaderList, vr/ShaderShift).
//
// A resource gets a twin the first time a repeated step writes to it. The twin hangs on the
// original as private data, so it lives and dies with it. When a step that is NOT repeated writes
// to a resource that has a twin, the twin is copied from the original again before the next
// command list that uses it is played ("sync"); the bookkeeping for that is kept per command list.
//
// Owned hooks: none. The hooks on the drawing functions live in FrameLog.cpp and call in here.
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11CommandList;
struct ID3D11Resource;
struct ID3D11Buffer;
struct ID3D11Texture2D;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct ID3D11DepthStencilState;
struct ID3D11UnorderedAccessView;
struct ID3D11ShaderResourceView;
struct ID3D11RasterizerState;

namespace scenetwin {
    // ---- menu / present thread ----
    void set_enabled(bool on);
    bool enabled();
    // Repeat only steps that have to do with the view (default), or every step.
    void set_selective(bool on);
    bool selective();
    // Give the repeated steps the other eye's camera (off: the same camera, the twin then matches).
    void set_camera(bool on);
    bool camera();
    // Also draw the solid world itself for the other eye (its geometry: depth pass, solid world,
    // decals, water); switches the other eye's camera on with it. The second copy is then a
    // complete picture for the other eye, and the two copies are shown as the two eyes.
    void set_stereo(bool on);
    bool stereo();
    // One switch for the whole of it: the second pass, with the other eye's camera, shown as the
    // two eyes, the solid world drawn once for each. (The single switches stay for study.)
    // Switching on does nothing if the mod's hooks for it could not be put in when the game
    // started: one eye is then drawn each game frame, and two_eyes_text says why.
    void set_two_eyes(bool on);
    bool two_eyes();
    // In plain words: is it on, is it really doing its work, and if not, why not.
    std::string two_eyes_text();
    // The eye-to-eye shift (pixels per unit of depth value, signed) the frame now being finished
    // was built with; 0 if none is known. Positive: the game drew the right eye.
    float shown_shift();
    // The game draws the same eye every frame (VR's "fixed main eye"), so for both eyes "the
    // previous frame" is the same eye's, not the other's.
    void set_fixed_eye(bool on);
    // The HUD's own distance with both eyes drawn. The game draws the HUD into a picture of its own
    // and lays it over the finished picture; the added eye's copy of that step laid it at the same
    // place, so the HUD had no distance of its own (and with the eyes drawn in turn it jumped by
    // the game's eye's nudge every frame). With this on, the added eye's HUD is laid `pixels` to the
    // side (set every frame by the game side, from the HUD distance: + is to the right).
    void set_ui_depth(bool on);
    bool ui_depth();
    void set_ui_shift(int pixels);
    // The HUD as a panel of its own (VR hands it to the headset as a separate layer): while on, a
    // copy of the HUD's picture is kept every frame (ui_picture: nullptr if there is none from the
    // last couple of frames; the caller releases it), and both eyes' laying-over steps are given an
    // empty picture instead, so the HUD is not in the eyes' pictures as well.
    void set_ui_wall(bool on);
    // True in the frames in which the other eye's lists are not played (see s_hold_frames in
    // SceneTwin.cpp): its picture is not this frame's then, and the game's eye's is shown to both.
    bool holding();
    // Finding the freeze (30 Nov): while on (and both eyes are drawn), the thread that plays the
    // command lists waits for the graphics card after every one of them, the game's and ours, so
    // the list the card never finishes is known for certain; and marks are put inside the lists
    // (every 16 steps) so that it can also say how far into that list the card got. Slow.
    void set_find_freeze(bool on);
    bool finding();
    // Speed-ups, each by itself (none needs another), so that a fault can be pinned on one. Until
    // 31 Dec 2026 they were levels 1 to 5, each with all below it: comments and notes that speak
    // of a level mean the one with that number here.
    enum SpeedUp : unsigned {
        k_clouds_once = 1u << 0, // 1: the clouds are worked out once, by the game's own steps, and both eyes read the result
        k_fog_once = 1u << 1,    // 2: the same for the fog's lit volume
        k_fewer_copies = 1u << 2, // 3: buffers our lists fill themselves are not copied from the game's first
        k_shown_only = 1u << 3,  // 4: see set_crop
        k_keep_settings = 1u << 4, // 5: the steps drawn one by one for the other eye leave their settings selected on our
                                 // second context, and the next one changes only what differs (SceneTwin.cpp, "speed-ups, level 5")
        k_all_speedups = (1u << 5) - 1, // (the old levels, 0 to 5)
        k_corners = 1u << 5,     // see set_corners
    };
    void set_speedups(unsigned which);
    // Level 5: FrameLog's hooks tell that the game has selected `count` inputs from slot `start`
    // on, and that the same has been done on the second context (kind 0: the pictures and tables
    // of a shader stage, 1: its constant buffers, 2: vertex buffers, 3: the index buffer; the
    // stages in the order vertex, pixel, geometry, hull, domain, compute).
    void second_set(ID3D11DeviceContext* context, int kind, int stage, unsigned start, unsigned count);
    // Level 4: the parts of each eye's picture that the headset never shows are not drawn (a
    // scissor rectangle on every drawing step into the scene's pictures). VR says every frame
    // whether it applies (`ok`: the game draws the same eye every frame, the pictures go to the
    // headset and not to the flat screen) and which part of the picture each eye is shown, as
    // {left, right, top, bottom} in parts of the picture (0..1): the game's own eye and the other.
    void set_crop(bool ok, const float* game_eye, const float* other_eye);
    // The game's eye keeps its whole width at level 4, unless this is on: then its colour pictures
    // are cut to what it is shown as well (depth stays whole; the brightness gets the other eye's).
    void set_crop_columns(bool on);
    // (The rig only, for comparing: off, the shared fog and the sun's glare go by the game's eye's distances as they are.)
    void set_fill_depths(bool on);
    // (The rig only, "fogboth 0|1", for comparing: off, the shared fog is worked out only as far as the game's own eye sees, as before 31 Dec.)
    void set_fog_both_eyes(bool on);
    // The corners of each eye's picture that the headset's lenses hide (31 Dec, VR_LeaveOutCorners). As
    // triangles, two numbers a point, -1 to 1 across the picture and up it: the game's own eye (without its two inner
    // corners: the other eye looks through them, and the fog is worked out once from the game's eye), the other.
    // `version`: another one whenever they are others; 0: none known. How it works: SceneTwin.cpp, "the corners the lenses hide".
    void set_corners(uint32_t version, const std::vector<float>* game_eye, const std::vector<float>* other_eye);
    // (The rig, "corners N", for comparing: 1 nothing drawn there, 2 ...and the squares of the lighting and the smoothing skipped (as in play),
    // 3 the squares go through the mod's own shaders but none is skipped.)
    void set_corners_how(int how);
    // FrameLog's hooks: a depth picture has been emptied; around a drawing step (`eye` 0: the game's own, 1: the other).
    void block_corners(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, unsigned flags, int eye);
    bool squares_begin(ID3D11DeviceContext* context, int eye);
    void squares_end(ID3D11DeviceContext* context);
    // FrameLog's hooks of the rasterizer state, the scissor rectangles, the viewports and the
    // render targets tell what the game has just set. crop_state returns true if it has selected
    // a state on the context (and its second one) itself, in place of the game's.
    bool crop_state(ID3D11DeviceContext* context, ID3D11RasterizerState* state);
    void crop_scissors(ID3D11DeviceContext* context, unsigned count, const void* rects);
    void crop_viewport(ID3D11DeviceContext* context, unsigned count, const void* viewports);
    void crop_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth);
    std::string speedups_measured(); // what they did in the last frames
    // For the menu's top, in a player's words: the PC is (or was, minutes ago) nearly out of the
    // memory Windows can promise; empty when all is well. The log has "MEMORY LOW" lines with it.
    std::string memory_warning();
    // The test rig's "lowmem N": the PC counts as nearly out of memory with less than N megabytes
    // left (0: the real limit again), so that the warning can be seen without running the PC dry.
    void set_memory_low_for_test(unsigned megabytes);
    // A profile of the other eye's lists (test rig): the lists are played one at a time as for
    // finding the freeze, the card's clock is read after every step of ours, and every 300 frames
    // a table of the time by kind of step (call, shaders, target) goes to the log ("PROFILE:").
    void set_profile(bool on);
    // What the game's call about to be made is (a constant name and two numbers), for those marks.
    void find_call(const char* name, unsigned a, unsigned b);
    // One of the game's own drawing or compute steps has just been issued on `context`.
    void find_game_step(ID3D11DeviceContext* context, bool compute);
    // A step of the solid world has just been issued for the other eye on `second`.
    void find_our_step(ID3D11DeviceContext* game, ID3D11DeviceContext* second);
    // An indirect draw or dispatch is about to be issued on `x` (the game's recording context
    // `game` itself, or our second one) with the argument buffer `used` (`args` is the game's own):
    // its `count` numbers are copied aside at that point of the list, so the log can show them.
    // (`offset` is where they are in `used`, `game_offset` where the game's call has them in `args`.)
    void find_indirect(ID3D11DeviceContext* game, ID3D11DeviceContext* x, ID3D11Buffer* args, ID3D11Buffer* used, unsigned offset, unsigned count, unsigned game_offset);
    // Both eyes drawn: the argument buffer and the offset in it for an indirect draw or dispatch
    // repeated on `x` (the game's call, just made on `game`, had `args` at `offset`; `count` numbers).
    // If the buffer has a twin, the twin (our repeated steps wrote it). Otherwise the counts are
    // copied aside in the GAME's list at this very step and the repeat reads that copy: the game may
    // overwrite its buffer later in the same list, and our list is played after the whole of it
    // (30 Nov: that was the freeze of the graphics card).
    ID3D11Buffer* repeat_args(ID3D11DeviceContext* game, ID3D11DeviceContext* x, ID3D11Buffer* args, unsigned& offset, unsigned count);
    // For the tripwire: what the thread that presents is about to do (a constant string). When the
    // presents stop, the log says where that thread last was: in the game's own Present, in one of
    // the headset's calls, or between presents.
    void where(const char* doing);
    // The same for a stretch of code: notes it, and puts the earlier note back at the end.
    struct Doing {
        const char* before;
        explicit Doing(const char* doing);
        ~Doing();
    };
    // The object markers in the added eye: true (the default) draws them with the game's eye's
    // camera, so they land on the same pixels in both eyes and look far away; false draws them for
    // the added eye as the game places them (all on one sphere of about 2.8 m around the camera).
    void set_ui_markers_far(bool on);
    // With set_ui_markers_far(true) and the HUD on its panel: each marker is put, in both eyes, at the
    // distance of what it marks (note_marker), or, if that is not known, of a person below it or of
    // what it covers, whatever that is (vr/MarkerPaint.hpp).
    void set_ui_markers_painted(bool on);
    // One of the game's object markers, as the game places it in this frame: what it points at and
    // where it is drawn, in the world, and the step (right, forward, up in the camera's directions)
    // by which the game drew it beside the line to its target. `frame`: any number that is the same
    // for all markers of one frame and another one in the next. From any thread.
    struct GameMarker {
        float target[3]{};
        float drawn[3]{};
        float aside[3]{};
    };
    void note_marker(uint32_t frame, const GameMarker& marker);
    // The black bars the game paints above and below its in-engine scenes and dialogs (it keeps
    // those to 16:9 whatever the window's shape): four plain opaque rectangles drawn straight onto
    // the finished picture at the very end of a frame, after everything else, while the world
    // under them is drawn in full. (It draws the four in every frame; in play they cover nothing.)
    // With `on` they are left out, for both eyes, and a scene fills the view as play does. Told every frame; on only while the eyes' pictures are what the
    // headset shows (under the flat screen the game's own framing is what is shown).
    void set_scene_bars_off(bool on);
    // Asked before a plain drawing call of six corners: is it one of those bars, to be left out?
    bool scene_bar(ID3D11DeviceContext* context);
    // The table of shadow projections of the lights that cast shadows (the torch): a structured
    // buffer, 612 bytes a light, which the game fills once a frame on the main context, for its
    // own eye (relative to where that eye is). The other eye gets a copy of its own with every
    // entry put right by the eye distance: FrameLog's hooks of Map and Unmap call these (after:
    // false just before the game's Unmap, true just after it).
    void table_map(ID3D11DeviceContext* context, ID3D11Resource* resource, unsigned type, const void* data);
    void table_unmap(ID3D11DeviceContext* context, ID3D11Resource* resource, bool after);
    void set_table_per_eye(bool on);
    // The light list (each light's place, relative to the game's eye) likewise. It is known by its
    // neighbour: FrameLog's hook of the inputs hands over what goes into inputs 67 and 68.
    void light_inputs(ID3D11ShaderResourceView* lights, ID3D11ShaderResourceView* table);
    void set_lights_per_eye(bool on);
    // The sea's spray is moved along (simulated) once for both eyes, not once for each.
    void set_spray_once(bool on);
    // The reflection cube maps' sky and fog steps are repeated for the other eye whatever the speed-ups.
    void set_cubes_per_eye(bool on);
    // The shared clouds are worked out wherever EITHER eye sees far enough, not only where the
    // game's own eye does. On with the both-eyes mode; in vr_config.txt only, for comparing.
    void set_cloud_sky_both_eyes(bool on);
    // The clouds' light is worked out for as much of the sky as the headset shows (tangents from
    // the middle: to either side, up, down; all 0: left as the game does it, for a screen's view).
    void set_cloud_view(float side, float up, float down);
    // How far the game's picture reaches (tangents: to either side, up, down). When it reaches less
    // far up than down, a few of the game's steps have to be told (SceneTwin.cpp, "a view that is
    // not centred"). All 0: the game's own view, nothing to be told.
    void set_view_reach(float side, float up, float down);
    // Whether the other eye's culling (what is hidden behind other things) works from the other
    // eye's own depth and place (SceneTwin.cpp, "culling of the eye's own"). Off: as before 11 Dec.
    void set_culling_per_eye(bool on);
    // Whether the game's filling of gaps in its depth pyramid is kept to sideways gaps where its
    // step up and down reaches two rows (SceneTwin.cpp, "the depth pyramid's gap filling").
    // Off: as before 26 Dec.
    void set_gaps_sideways_only(bool on);
    // The size the game draws the scene at (its render size: the window's, times its resolution
    // scale), told by the game side whenever it works it out for the main camera. Without it the
    // largest set of five pictures seen is taken for the scene's, and that only ever grows.
    void set_scene_size(unsigned width, unsigned height);
    // How often the game selected a set of five or more pictures to draw into in the last
    // presented frame: large ones of any size, and those of the scene's size. Both 0: nothing of
    // the world was drawn (a video the game plays, the title). Only counted while both eyes are on.
    void sets_last_frame(unsigned* large, unsigned* scene);
    // The game's own drawing calls (FrameLog tells them in lots of 64 from each thread), and for
    // how many presented frames in a row there have been next to none (fewer than 256): the game
    // shows a video it plays in place of a scene, or its title. A frame of the world has
    // thousands. 0 until a frame with drawing has been seen (so 0 for good where the drawing calls
    // could not be hooked).
    void note_game_draws(unsigned count);
    unsigned frames_without_drawing();
    unsigned game_draws_last_frame();
    ID3D11Texture2D* ui_picture();
    // The game's mouse pointer while the HUD is a panel of its own (25 Dec: "the mouse
    // cursor shows in 1 eye only and not in the 'correct' position", in a menu the game lays over
    // the world without leaving the HUD). The game's pointer is Windows' own, the mod draws one
    // in its place (Framework::run_imgui_frame), and until now into the game's picture: one eye's,
    // while the menu it points into stands in the room on the HUD's panel.
    // Present thread, before the frame is handed to the headset: a copy of this frame's panel
    // picture to draw the pointer onto (the caller releases it); ui_picture() then gives that copy
    // for this present. nullptr: the HUD is not a panel just now.
    ID3D11RenderTargetView* ui_pointer_target(ID3D11DeviceContext* context);
    // Present thread, after the overlay has been drawn: with a save of both eyes' pictures, the
    // panel's picture as it goes to the headset (vr_capture\hud_panel<n>_WxH_fmt<f>.bin, n the save's number).
    void after_overlay(ID3D11Device* device, ID3D11DeviceContext* context);
    // Test rig: at the next present, keep the panel's picture as the reference, or write to the log
    // where the picture differs from the reference ("[Rig] probe N: ..."). See TestRig.cpp, "probe".
    void probe_ui_panel(bool reference, int number, bool save = false);
    bool ui_probe_pending();
    // After the game's own drawing call of a step before_draw returned: puts back what before_draw
    // may have changed on the game's context for that one call.
    void after_first(ID3D11DeviceContext* context);
    bool stereo_active();   // the test, the camera and this are all on
    // The twin of a picture (the caller releases it), or nullptr if it has none.
    ID3D11Texture2D* twin_of(ID3D11Texture2D* picture);
    // Engine thread, for every frame's main camera: the eye's position in the world, and the way to
    // the other eye in view space (x right, y up, z back), both in the game's units.
    // `to_game`, if known: the way to where the game's own camera stands, without the head's place (the
    // game hangs its object markers around that one).
    void note_eye(const float* position, const float* to_other, const float* to_game = nullptr);
    void set_show_twin(bool on);      // put the twin of the finished picture in place of the original
    bool show_twin();
    // Compare every twin with its original at the next present (log). `light`: the log's lines
    // only; no pictures and no record of the repeated steps are kept, and the game is not held up
    // by writing them (the test rig's "both light").
    void request_compare(bool light = false);
    std::string status();
    std::string compare_short();      // where the last requested comparison stands, in a few words (empty: none asked for)
    // Study aid: for a few frames, write down which shaders the repeated steps run and which
    // constant buffers (with their contents) they are given: vr_capture\twin_uses_<n>.txt / .bin.
    void request_uses();
    std::string uses_status();
    bool wants_cameras();
    void note_camera(unsigned frame, const std::string& line);
    void on_present(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backbuffer, bool menu_open);

    // ---- for every hook: true while the mod itself is issuing calls on this thread ----
    bool inside();
    struct Guard {
        Guard();
        ~Guard();
        bool previous;
    };

    // ---- drawing threads: state the game sets ----
    void on_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth);
    void on_output_uavs(ID3D11DeviceContext* context, unsigned start, unsigned count, ID3D11UnorderedAccessView* const* uavs, const unsigned* counts);
    void on_compute_uavs(ID3D11DeviceContext* context, unsigned start, unsigned count, ID3D11UnorderedAccessView* const* uavs, const unsigned* counts);
    void on_clear_state(ID3D11DeviceContext* context);
    // The game maps a resource for writing, or updates it, from the processor's side.
    void on_cpu_write(ID3D11DeviceContext* context, ID3D11Resource* resource);
    // For the study aid: what the game writes into constant buffers.
    void on_map(ID3D11DeviceContext* context, ID3D11Resource* resource, const void* data);
    void on_unmap(ID3D11DeviceContext* context, ID3D11Resource* resource);
    void on_update(ID3D11DeviceContext* context, ID3D11Resource* resource, const void* data);
    void on_finish(ID3D11DeviceContext* context, ID3D11CommandList* list, bool state_kept);
    void before_execute(ID3D11DeviceContext* context, ID3D11CommandList* list);
    void after_execute(ID3D11DeviceContext* context, ID3D11CommandList* list, bool state_kept);

    // ---- drawing threads: steps ----
    // Before a drawing or compute step: nullptr if it is not to be repeated. Otherwise, after the
    // game's own call: begin_repeat, the same call again, end_repeat.
    struct Step;
    Step* before_draw(ID3D11DeviceContext* context);
    Step* before_dispatch(ID3D11DeviceContext* context);
    // After the game's own compute step (always, whether it is repeated or not): puts back an
    // input that before_dispatch replaced for that one step (the shared clouds' sky test).
    void after_dispatch(ID3D11DeviceContext* context);
    void begin_repeat(ID3D11DeviceContext* context, Step* step);
    // The solid world's geometry, when it is drawn for both eyes: after the game's own call, if
    // solid_begin returns true, the same call again, then solid_end.
    bool solid_begin(ID3D11DeviceContext* context);
    void solid_end(ID3D11DeviceContext* context);
    void end_repeat(ID3D11DeviceContext* context, Step* step);
    // The buffer to use in place of `buffer` in a repeated call (itself if it has no twin).
    ID3D11Buffer* repeat_buffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer);

    // Before a copy or resolve: true if it is to be repeated as (twin_dst, twin_src).
    bool before_copy(ID3D11DeviceContext* context, ID3D11Resource* dst, ID3D11Resource* src, ID3D11Resource** twin_dst, ID3D11Resource** twin_src);
    // Before copying a hidden counter into a buffer.
    bool before_copy_count(ID3D11DeviceContext* context, ID3D11Buffer* dst, ID3D11UnorderedAccessView* src, ID3D11Buffer** twin_dst,
                           ID3D11UnorderedAccessView** twin_src);
    // For clears and mip generation: the twin view to do the same to, or nullptr. The caller releases it.
    ID3D11RenderTargetView* twin_view(ID3D11DeviceContext* context, ID3D11RenderTargetView* view);
    ID3D11DepthStencilView* twin_view(ID3D11DeviceContext* context, ID3D11DepthStencilView* view);
    ID3D11UnorderedAccessView* twin_view(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* view);
    ID3D11ShaderResourceView* twin_view(ID3D11DeviceContext* context, ID3D11ShaderResourceView* view);

    // ---- second lists ----
    // For every context the game records command lists on, a context of ours records the other
    // eye's version of the same list: every call that sets state is made on it too (FrameLog.cpp
    // hooks those calls when second_wanted_at_startup), the solid world is drawn on it into the
    // twins, and every repeated step goes onto it instead of into the game's list. When the game
    // plays a list, ours is played right after it. The game's own lists stay untouched.
    bool second_wanted_at_startup();
    void set_state_hooks(bool ok);   // FrameLog: all the state-setting functions could be hooked
    // The second context that goes with `context` if one is recording (nullptr otherwise, and while
    // the mod itself is issuing calls). Cheap: called from every state hook.
    ID3D11DeviceContext* second_of(ID3D11DeviceContext* context);
    // Where a repeated step is to be issued: the second context, or `context` itself.
    ID3D11DeviceContext* repeat_context(ID3D11DeviceContext* context);
    // A drawing step of the solid world in a list being recorded: the context to draw it on for the
    // other eye, or nullptr.
    ID3D11DeviceContext* solid_second(ID3D11DeviceContext* context);
    // After on_targets / on_output_uavs: select the corresponding pictures on the second context.
    void second_targets(ID3D11DeviceContext* context, unsigned count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth, bool with_uavs,
                        unsigned uav_start, unsigned uav_count, ID3D11UnorderedAccessView* const* uavs);
    void on_hull_shader(ID3D11DeviceContext* context, bool bound);
    // The same for the calls that set constant buffers with offsets (they have no room for a changed copy).
    void second_keep_eye(ID3D11DeviceContext* context, int stage, unsigned start, unsigned count);
    // The game selected a depth test. A solid-world step drawn with the test off works on the
    // screen: flat_begin takes the eye's shift away from the second context for it (false: nothing
    // to do), flat_end puts it back.
    void on_depth_state(ID3D11DeviceContext* context, ID3D11DepthStencilState* state);
    bool flat_begin(ID3D11DeviceContext* context);
    void flat_end(ID3D11DeviceContext* context);
    // Study: while noting() (the frames just before a comparison), every drawing step is noted with
    // how it was treated: path 0 drawn on the second context `other`, 1 drawn one by one on the
    // game's own (`other` = the same), 2 repeated the ordinary way on `other`, 3 not drawn again.
    bool noting();
    void note_step(ID3D11DeviceContext* game, ID3D11DeviceContext* other, int path);
    // What to give the second context in place of the game's arguments (`room`: space for a changed
    // copy; the result is either the game's array or `room`). stage: 0 vertex, 1 pixel, 2 geometry,
    // 3 hull, 4 domain, 5 compute.
    ID3D11ShaderResourceView* const* second_inputs(ID3D11DeviceContext* context, int stage, unsigned count, ID3D11ShaderResourceView* const* views,
                                                   ID3D11ShaderResourceView** room);
    ID3D11Buffer* const* second_constants(ID3D11DeviceContext* context, int stage, unsigned start, unsigned count, ID3D11Buffer* const* buffers,
                                          ID3D11Buffer** room);
    ID3D11Buffer* const* second_vertex_buffers(ID3D11DeviceContext* context, unsigned count, ID3D11Buffer* const* buffers, ID3D11Buffer** room);
    ID3D11Buffer* second_index_buffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer);
    // Buffers the game adds to bit by bit: their contents are not copied into the second list.
    bool append_buffer(ID3D11Resource* resource);
    void note_append_buffer(ID3D11Resource* resource);
}
