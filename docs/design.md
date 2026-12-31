# Design

## Targets

Billy Hatcher and the Giant Egg's PowerPC code translated ahead of time into C++23, with the console's libraries that touch hardware replaced by native code and one Vulkan 1.3 renderer for every platform: 64-bit Windows, Linux and macOS (through MoltenVK), on x86-64 and ARM64, with the Raspberry Pi 4 as the low-end reference, at the console's own resolution or better. No interpreter or JIT for the game's code. Efficiency first, then accuracy, and an unknown stops the program with a message naming what was reached rather than being papered over.

The scope and requirements are those of the author's Mario Kart: Double Dash!! recompilation (MarioKartDD--QilinRecomp), whose design this one follows; its `docs/` explain most parts in more depth than here.

## Why Mario Kart's runtime fits

Billy Hatcher links the same 2003 Dolphin SDK as Mario Kart: Double Dash!!. Of the 742 SDK functions that match between the two builds by their masked bytes, 721 are identical, struct offsets included. So Mario Kart's native runtime was seeded into `billyhatcher/src` (namespace `billy`, environment variables `BILLY_*`) and its addresses carried over through the matched functions, each checked against Billy Hatcher's own code. Every address the lifter and the runtime name is a place of the build's description (`recomp/src/builds.cpp`, below), by the decomp's name.

What differs, and was written for Billy Hatcher:

- OSFont and OSLink are lifted, not replaced: the game draws its memory card messages with the console's own font, and loads a module from the disc (both below).
- Billy Hatcher's CARD calls are the asynchronous ones only (`CARDCheckAsync`, `CARDFormatAsync`, `CARDGetResultCode` and the like), answered through callbacks.
- It links no OSMessage or OSMutex.
- It links the GBA library. No Game Boy Advance is ever plugged in: the SI type queries answer a controller or nothing.

Mario Kart's hooks into its own game code came along with the seed; Billy Hatcher's own counterparts have since replaced them (`enhance.cpp`: the wide picture's cameras and the other readers of a camera's field of view; `mtxtag.cpp`, `hud.cpp`: tagged matrices and the HUD, for wider pictures and pictures between frames; see the plan below). Wider pictures and frame rates above the game's own work in play; menus, loading screens and movies stay 4:3.

## The plan

`data/GEZE8P/plan.tsv` says, range by range, what happens to the game's code:

- **lift**: translated to C++ by `qilin lift`. Everything not listed: the game itself, and the SDK libraries that only compute (GX, MTX, AX, the C library).
- **replace**: the libraries that touch hardware, done natively in `billyhatcher/src`: OS (start-up, arenas, interrupts, caches, time, SRAM, threads, alarms), DVD, VI, PAD, SI, EXI, ARAM and CARD. A lifted call into one of them reaches the native function registered at its address; a replaced function with nothing registered stops the program by name.
- **wrap**: lifted, with native code around it: OSLink and OSUnlink (the movie module).
- **drop**: never reached on a retail console: the debugger stubs, MetroTRK, the exception vectors.

The ranges follow Mario Kart's plan, placed by the matched SDK functions. GX stays lifted: its writes to the write-gather pipe reach `gpu.cpp`, which decodes the command stream as the hardware would and hands it to the recorder (`recorder.cpp`) (stores the lifter knows to be the pipe's go into its buffer straight, a run of them at once: `recomp/src/lift.cpp`, pipe_runs); the renderer (`renderer.cpp`) draws the recorded frames with Vulkan on the main thread, and `texture.cpp` decodes the GameCube's texture formats. The DSP's microcode is read from `main.dol` and lifted to C++ too (`qilin-dsp`), and runs on `host/src/dsp_core.cpp`'s DSP whenever the CPU gives it something to do.

## Builds and regions (`recomp/src/builds.*`, `recomp/src/sdk_match.*`, `billyhatcher/src/build.hpp`)

Every value that belongs to one build of the game rather than to the game lives in that build's **description** (`recomp/src/builds.cpp`), as a named **place**: a function, by its name in the decomp's symbols (notsofunny2k/BillyHatcherDecomp, CC0, USA only), or a datum (a linker symbol, an SDK global, a game global the enhancements read). A datum has a **witness**, the function whose code refers to it. The lifter (`__start`, the memory routines it replaces natively), `qilin-dsp` and the runtime take addresses only from there: `build::at("OSInit")`, and the natives' tables (`build::Native`) by place, placed with `rt::provide` only after `load_game` has chosen the build. Places of the game itself are named `game_*` (`game_SetPerspective`, `game_Cameras`, ...).

`main.dol` chooses the description (`build_for`, `load_game`), never the disc ID alone:

| Build | Description | Chosen by |
|---|---|---|
| `GEZE8P` rev 0, USA | **pinned**: played and checked; its places are exactly the constants and table addresses before the descriptions (`recomp/tests/build_test.cpp` checks a set of them; the lift is byte-identical) | `main.dol`'s SHA-256 |
| `GEZP8P` rev 0, Europe | **found by shape**: no map of it exists; its places are found in its own `main.dol` at lift and again at start-up (below). Never run here: no disc | the disc ID, then the shapes |
| `GEZJ8P` rev 0, Japan | **found by shape**, likewise | the disc ID, then the shapes |

**Finding a build by shape** (`recomp/src/sdk_match.*`, `qilin sdk`). `sdk_fingerprints.inc` holds the shape of each function of GEZE8P's table, and of the functions its plan's boundaries lie in: its words with what a build relinks masked out (branch targets, the immediates of `lis`/`addi`/`ori`, load and store displacements other than off `r1`), hashed. A shape found exactly once in the other build's text places its function; one found more often is placed by its nearest unique neighbours before and after, at the same distance. Data places follow **recipes**: the witness's n-th reference to an address (a `lis` pair, or off `r13`/`r2`), plus a delta. `qilin fingerprints <GEZE8P main.dol> --plan data/GEZE8P/plan.tsv -o recomp/src/sdk_fingerprints.inc` makes the file and checks that the shapes find every place of the table where it has it (`qilin sdk <GEZE8P main.dol>` and `qilin_build_test_usa` check it again). For another build `qilin sdk <main.dol> --game GEZP8P` lists the places found, or names each that wasn't, and stops. `qilin lift ... --plans data --game <ID>` takes `data/<ID>/plan.tsv` if there is one, else moves GEZE8P's plan to the new build by the boundaries' functions (naming any lost) and writes it beside the lift. The runtime runs the same matcher on the `main.dol` it loads.

A build found by shape is checked against its own code before it is lifted or run (`verify_build`): `__init_registers`' `lis`/`ori` pairs must set `r1`, `r2` and `r13` to its `_stack_addr`, `_SDA2_BASE_` and `_SDA_BASE_`; `__start` must `bl` to `DBInit`, `OSInit`, `__init_user`, `main` and `exit`; every function place must be the start of a function; every datum must be referred to by its witness's code, or an address within 256 bytes of it. Anything else stops the lift or the start with what disagreed.

The European SDK differs where Mario Kart's European one does: no `VIGetDTVStatus` and no progressive scan question, `OSGet/SetEuRgb60Mode` where NTSC has `OSGet/SetProgressiveMode`, and `OSGetLanguage`. GEZE8P has no shape of those three, so they are found by what they do (`sdk::pal_settings`: beside the sound mode's functions, with the same calls, touching SRAM's one byte +0x11 or +0x12). Natives only one region's SDK has are marked `one_region` and skipped where the build hasn't the place. The DSP's AX microcode is found by its hash at its GEZE8P place or anywhere in another build's data, 32-byte aligned (`qilin-dsp`). The movie module's SHA-256 is the pinned build's; a build found by shape takes its own disc's, as lifted.

**The console** (`set_console`, from the description): GEZE8P and GEZJ8P run on an NTSC console (`800000CC` 0, VI's format 0, progressive scan), GEZJ8P with a Japanese console's font encoding (VI's DTV register bit 1: Shift JIS); GEZP8P on a PAL one (`800000CC` 1, VI's PAL format at 50 Hz, 625 lines, or EuRGB60 when `billy.ini`'s `pal60`, SRAM's bit 6, is on: the game sets it too). `billy.ini` is shared: a language the disc hasn't (German on the USA disc) reads as its default, and the menu offers only the disc's.

**One save for every region.** The card's files are kept by game code and file name; a build opens its own region's file first and otherwise another region's of the same game and maker (`shares_card_file`: `GEZE`, `GEZP`, `GEZJ` with maker `8P`), so a USA save carries over to the other releases and back. `CARDGetStatus` reports the running disc's own code for it. Whether the releases' save data are alike inside is untested.

**Switches the lifter can't read** (`Cfg::catch_unread_switches`), for a build nobody has checked: every word of data outside the known tables that points into the function is lifted as a possible case, the `bctr` becomes a `switch` over them, and any other address is called as before. Where all of those words lead to functions that can run on their own and don't come back to the jump, it is a tail call through a table of functions and stays one. `qilin lift` and `qilin cfg` name each, and so does a player's `build.log`. `GEZE8P` has no unread switch.

## Threads and time

Each guest thread runs on a host thread of its own and exactly one runs at a time; the scheduler (`threads.cpp`) hands the guest CPU over where the guest OS would switch. Interrupts (the retrace, the DSP, the disc, the pixel engine) arrive at safe points. The retrace is a timed interrupt from the host clock at the console's 59.94 Hz, or locked to the display's refresh where that is close enough. The game's time base runs from a monotonic guest clock that stands still while the game is parked (the settings menu). Turning interrupts back on (`OSRestoreInterrupts`, `OSEnableInterrupts`) is a safe point too, and sound code does it thousands of times a second: it takes one reading of the clock, and asks the timer sources only when a published deadline has come, something arrived from another thread, or a quarter of a millisecond has passed since it last asked (`deliver_restored`).

## Routines done natively

A few of the game's own routines are lifted and also written out in C++ (`native_memory.hpp`: copies, fills, string length and compare; `native_math.hpp`: the SDK's `PSMTXCopy`, `PSMTXConcat`, `PSMTXTransApply` and `PSMTXMultVec`, and the game library's three loops that turn a model's vertices by a matrix). Each is chosen by its place, its size and the SHA-256 of its code (`recomp/src/builds.cpp`), never by name. The matrix routines compute four lanes at a time, with one test for the whole routine that every result is an ordinary number; otherwise nothing has been written and the lifted original runs. The vertex loops test each vertex: the original is called for one with another result, and for the last two, which leaves the registers as it does. Memory and every register come out bit for bit the same.

The movie module has one too: the loop that turns a decoded frame (luma and two chroma planes) into a texture's 4x4 tiles, `try_native_movie_colours`. The original looks every pixel up in five tables of floats that the module fills with a factor times the byte less 16 or 128; the native one reads the five factors from the tables, checks each call that every entry is that product, and multiplies sixteen pixels at once. The last row of tiles is the original's, which leaves the registers and its frame. It is found by its size and the SHA-256 of its code as linked at the lifted placement (`Build::movie_routines`), so another release's module gets it only if it is the same code. A frame of 640x448 in the game: 0.6 ms, the original's loop right after it 2.8 (1,200 frames of the USA disc's movies, each done both ways with the same memory and registers; a Ryzen 7 5800X). By itself, over and over: 0.25 and 2.6.

## Display lists kept decoded

Nearly every vertex the game draws is in a display list made as a model was loaded, the same ones each picture (a stage: 64,400 of 65,400). A run (the primitives of one vertex format that follow each other in a list) is decoded once, at its second time, and its vertices and triangle indices stay in the GPU's buffers for all frames (`recorder.cpp`, `record_kept_run`; `kept_geometry.hpp`; `Draw::kept`). Each time one is drawn its commands are compared with a copy, and the vertex arrays' elements it names are known unwritten by the write watch the textures use, or compared where that watch has seen a write to their pages. One that changed is decoded as before and waits longer each time to be kept again.

All four compact vertex layouts are kept, a buffer each. What a vertex takes from the commands before the run must be known: a vertex without a normal has the last one sent, which `GroundVertex` leaves to the draw (`Draw::constants`), so such a run is kept once and drawn with any normal; in the two larger layouts that normal, and the matrix indices, are part of what the run is found by. Runs of the full layout, flat ones (an orthographic projection, or the game's 2D through the perspective: `hud.cpp` places those by their primitives), decals (GXSetCoPlanar), runs of fewer than 12 vertices and everything in a DFF capture are decoded each time. Runs drawn one after another under one state are one draw where their indices lie one after another.

`BILLY_KEEP_LISTS=0` keeps none, to compare; `BILLY_CHECK_DECODE=1` decodes each kept run again and stops at a difference.

## The movie module

The disc holds a relocatable module, `movie_module.rel`, which the game loads and links itself, wherever its heap has room for the module and its BSS. The build reads it from the disc, verifies its SHA-256, links it at one placement (`recomp/src/rel.*`) and lifts it with the DOL. Wherever the lifted module code forms an address in the module or its BSS (the `addis` of a high half that the module's own relocations patch), it adds `qilin::rt::g_rel_delta`, the distance from the lifted placement to where the game linked it.

At run time OSLink is lifted and wrapped (`billyhatcher/src/rel_module.cpp`): as it returns, the module is linked again from the disc at the game's placement and its text compared byte for byte with what the game linked; anything else (another module, another build) stops the game. Then the delta is set and a code alias (`rt::set_code_alias`) maps calls into the module as linked to the lifted functions. `qilin_rel_test` lifts a synthetic module at one placement and runs it at another.

## The console's font

The game draws its memory card messages with the console's boot ROM font, which OSFont (lifted) reads through `__OSReadROM`. The build fetches Dolphin's Western and Japanese replacement fonts (Droid Sans, Apache-2.0), pins them by commit and SHA-256, and compiles their bytes into the game. `__OSReadROM` serves both font windows and rejects reads outside them.

## EFB depth peeks

The game reads the embedded frame buffer's depth with the CPU (GXPeekZ: reads at `0xC8400000 | y << 12 | x << 2`): it tests whether the sun's lens flare is hidden by what is in front of it. The renderer draws on the GPU, a frame or two behind the game, so while the game peeks the recorder asks the renderer to keep a frame's depth, at the console's 640x528, readable by the CPU (`texture.hpp`'s `peek_z`); the peek answers from the newest frame kept. Before one is kept, and in `--headless` runs where nothing is drawn, the answer is "far" (nothing in front), and the log says so once. Writes to the EFB's depth stop the program: the game hasn't been seen to make them.

## Host

`host/` is the platform layer shared with the other Qilin recomps: the window and input through SDL3, Vulkan presentation with the picture's passes (scaling, SMAA, FSR 1, a CRT look), captures, sound output and the per-user data folder. The settings menu (Dear ImGui) and `billy.ini` are `billyhatcher/src/menu.cpp` and `settings.cpp`.

A lost graphics device (`VK_ERROR_DEVICE_LOST`: the driver stopped or reset the GPU) doesn't end the game. `check` throws `host::DeviceLost` on the threads that asked for it (`throw_lost`), and `draw_again` in `main.cpp` lets a save under way finish, parks the game, makes the window, the device, the renderer and the menu anew and goes on; frames recorded with the old renderer's textures are dropped (`textures_lost`, `Frame::textures_age`), and pictures the game had copied from the EFB are gone until it copies again. Three losses in two minutes end it with a message. Until a card can be drawn with again the window waits and can be closed (`Display::wait_for_card`); `QILIN_TEST_NO_CARD=<n>` answers the first `n` looks for one with no. The controllers stay open meanwhile (`Display::leave_pads`): SDL's gamepad part goes on while the window is made anew, and the next display takes them over with their ids, in the order the players joined. `BILLY_TEST_DEVICE_LOST=<seconds of game time>` pretends one.

Nothing about the sound device stops the game (`host/src/audio.cpp`). With no device or no sound system it plays silently and `keep_playing` looks again every few seconds; a device that stops asking for sound for a second (unplugged) is given up for the system's default; and an error from SDL on the running stream (queuing samples, a change of rate, speed or volume) counts as the device lost, the sound going nowhere until a device is opened again, within half a second.

On iPadOS and iOS (`QILIN_IOS`, a CMake build with `CMAKE_SYSTEM_NAME=iOS`, only the iOS kit: `tools/player-kit/ios.cmake`) the same runtime runs as an app, as Toy Commander QilinRecomp's port has it (its `docs/platforms.md` has the whole design): SDL3's own `main` starts UIKit and calls `billyhatcher/src/main.cpp`'s, which finds the one disc image in the app's Documents (`.iso`, `.gcm`, `.ciso`, `.gcz`, `.wia` or `.rvz`; none or several: a message and Check again) and runs the main loop on a 16 MB stack of its own (`host/src/ios.cpp`; the guest's threads have 16 MB stacks already). MoltenVK is linked in statically: volk in namespace `volk`, given MoltenVK's `vkGetInstanceProcAddr` (`host/src/moltenvk.cpp`), and the window's surface made from SDL's Metal view's layer. The data folder is `Documents/qilin/billy` with `billy.log` (stderr), fatal errors are shown in a message (`rt::on_fatal`), the menu keeps to the safe area and hides the window and refresh-rate settings. In the background nothing is drawn or submitted (`Display::in_background`), and the game parks at its next retrace with its own reason (`request_background_pause`, beside the menu's) and its sound paused. The game's reset (`restart_program`) closes the app, which can't start itself again. The guest's 4 GB address-space reservation is unchanged.

The shaders are committed as SPIR-V word arrays (`billyhatcher/src/shaders.inc`, `host/src/shaders.inc`, `host/src/post_shaders.inc`), so building needs no shader compiler. After changing a shader, `python tools/build_shaders.py` rebuilds them from the GLSL beside them (`--only billyhatcher/src/shaders.inc` for one file); it needs glslang 15.1.0, the version that compiled the committed SPIR-V (on the PATH, named by `--compiler`, or built with `-DQILIN_SHADER_COMPILER=ON`, target `qilin_shader_compiler`). `--check` (CI) fails when a header's recorded hash of its sources no longer matches them.

## FSR 3

AMD FidelityFX Super Resolution 3.1.6's temporal upscaler and frame generation (`third_party/fsr3`, MIT; the FidelityFX SDK v2.4.0) on the 3D scene, before the effects that copy the EFB and the HUD (`billyhatcher/src/fsr3/`, `Renderer::set_fsr3`; `billy.ini`'s `fsr3 = off | native | quality | balanced | performance` and `fsr3_frame_generation`; off by default). Native draws the scene at the render resolution and FSR 3 only anti-aliases it; the others draw it 1.5, 1.7 or 2 times smaller and FSR 3 upscales it.

- **When.** The scene FSR 3 is given must have at least twice the console's lines: native needs render resolution 2x, quality 3x, balanced and performance 4x (`fsr3_min_scale`). The menu greys the modes the render resolution in use doesn't allow, saying how high to raise it; below that MSAA is used as chosen. FSR 3 takes MSAA's place and works at the game's own frame rate only (with pictures between frames, MSAA is used). Frame generation also wants a display of 90 Hz or more.
- **The scene** runs from a frame's first packet to its last depth-tested triangle draw under a perspective projection (`interp::scene_state`). It is drawn moved by AMD's Halton jitter and, upscaling, at the render size in the EFB's top left: viewports, scissors, the copies' clears and sources alike (`efb_rect`, `scene_viewport`, `copy`). A frame with no such draw (menus, movies) is drawn as it is.
- **The camera.** The projection is GX's, from the XF projection registers of the scene's last draw: near and far from its depth terms, the vertical field of view from its y scale.
- **Motion vectors.** The camera is in every position matrix, so the camera's motion and each thing's are found alike: last frame's matrices are paired with this frame's by the tags of the pictures between frames (`interp::Blender::pair`, then `place` at phase 0, laid out as a picture between frames has them in `Slot::before`). Each draw of the scene that writes depth is drawn again into the motion image, placed by this frame's matrices exactly as `gx.vert` places it and by last frame's (`fsr3_object_motion.vert`, `.frag`; `tools/gen/fsr3_motion_spirv.sh`).
- **The end of the scene.** The depth is kept at the render size, the motion drawn, the upscaler writes the whole EFB (upscaling, the depth is scaled up by a blit), and the rest of the frame is drawn as ever. The history restarts on a scene's first frame, a size change, nothing paired, or a camera cut.
- **Frame generation:** the upscaler's output is kept as the frame without the HUD and the EFB at the copy to the frame buffer as the one with it; FSR 3 makes the frame halfway, its copy to the frame buffer is made too, and `main.cpp` shows it a refresh before the frame's own (`Renderer::take_made`).
- **Limits.** Upscaling needs a depth format that can be blitted and no stencil beside it; otherwise every mode is native. Draws that don't write depth get the motion of what is behind them. The CPU's depth peeks (`Frame::z_at`) inside the scene read the smaller picture when upscaling. `BILLY_FSR3_LOG=1` logs FSR 3's counts every 600 frames with a scene.

## Limitations

- The enhancements (wider pictures through the perspective setter 8020CD80, the cameras' visibility test 800070E0 and the other readers of a camera's field of view (the life bars 8004C128, the doorways' frustum 8004FEA8, C_MTXLightPerspective, the lock-on cursor 800308D4), `enhance.cpp`, `hud.cpp` and `mtxtag.cpp`; pictures between frames through the camera look-at 8020CC6C and tagged matrix loads, `interp.cpp` and `mtxtag.cpp`) are checked in frame dumps. A true frame-rate unlock is out of reach: the game steps everything by a fixed 1/60 s.
- The player kit's downloads (Windows, Linux, macOS with the iOS kit) are built by CI.
- The pipeline seed (`billyhatcher/src/pipeline_seed.inc`) is empty: a first run compiles its pipelines as the game needs them.

## Open work

What the other Qilin recomps have and this one hasn't yet, and what each takes:

- **Undo for a saves import on Android.** What an import replaced is kept in the app's folder; WiiParty QilinRecomp's start screen has the button that puts it back, here it has to be copied by hand.
- **Touch controls on iPad and iPhone.** Android's overlay (TouchControls, TouchLayout) needs a counterpart over SDL's view, feeding `touch.hpp` as `android_touch.cpp` does.
- **Touch controls placed by the player's own finger.** Size and strength can be set; an editor over the overlay, with each control's place kept as a part of the screen, is left.
- **The menu, and the Android app's own screens, in the player's language.** Every text gathered in one table first; the menu's font needs the languages' letters.
- **Vsync changed without a new swapchain** (VK_EXT_swapchain_maintenance1's present modes): a change shows a short pause now.
- **Brightness, contrast, gamma, saturation and an aid for colour blindness.** One more term in the last pass; the plain, CRT, SMAA and FSR paths all end in it and must agree.
- **Night mode, mono and balance** in the sound, a small stage ahead of the queue.
- **At most 30 pictures a second while a phone is hot,** from the system's thermal state: only the pictures between the game's frames can be left out.
- **A damaged settings file replaced by the last good one.** It is written atomically, so it takes a failing disk; it is kept as `billy.ini.bad` and the defaults are used today.
- **The host's own callers in a crash report,** beside the game's, which are there, and a note at the next start that the last one ended in a crash (on Android the app says so already).
- **Fewer headers in the lifted files.** Measure one file's compile first: only if it pays.
- **Known good dumps' sizes and checksums in `recomplauncher.json`,** once they are known from a verified source.
