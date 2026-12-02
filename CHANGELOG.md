# Changelog

## [Unreleased]

- **Multisample anti-aliasing**: `msaa = off, 2, 4 or 8` in `[display]` and "Anti-aliasing (MSAA)" on the Display page, at most what the GPU has, changed while the game runs; off by default, 4x in the `desktop` preset. Polygons' edges are smoothed; what the game reads back of the picture (its copies, its depth) is the samples resolved, so effects built on copies keep working. Off draws exactly as before.
- A texture LOD bias (`texture_lod_bias`, -2 to 2 in quarters, and a slider on the Display page) added to each mipmapped texture's own, as Wind Waker HD QilinRecomp's: below 0 sharper in the distance. 0, the default, leaves the pictures as they were.
- An interpolation delay (`interpolation_delay`, 0-100 percent of a frame, and a slider beside the frame rate): how far the pictures between frames trail the game's newest; 100, the default, is as before (all between its two newest), less shows each frame sooner and carries the pictures after it on as things were moving, as Wind Waker HD QilinRecomp's.
- A frame rate of the player's own: `frame_rate` also takes a number of pictures a second from 31 to 1000 (pictures between the game's frames at that rate, paced by the clock below the display's refresh), and the menu's Frame rate has "A number of my own" with a slider.
- Progressive scan always: the game starts in 480p without its question, B held or not; the progressive, component cable and question settings are gone (an older billy.ini's are read past).
- **Texture packs**: `texture_dump = true` saves each texture the game draws once to `textures/dump` in the data folder as `<hash>_<format>_<width>x<height>.png` (palette formats: `_<palette hash>` added, so palette swaps are textures of their own); PNG files so named in `textures/load` (or folders in it) are drawn in those textures' place, at any size, with mip levels made for them (`texture_load`, on by default). Both on the menu's Display page. Files are read and written on a thread of their own, a texture is hashed only when it is loaded and only while there is a pack or a dump, and a texture rewritten every frame (the movies) is dumped a few times only. See the README.
- One copy of the game to a data folder: a second one started on the same folder says the game is already running and closes, rather than both overwriting the saves, settings and log (`billy.lock` in the folder; the game's reset waits for it). Test runs side by side each take their own folder with `BILLY_SAVE_DIR`.
- Pictures between frames cost less: the blended states are handed to the GPU as blocks, only those blending changes made anew (a stage-1 picture wrote 5.8 MB of whole states), and the dynamic state is set only where it changes; without vsync they are presented on time to a fraction of a millisecond (a high-resolution timer on Windows, not the 1 ms tick).
- Models' vertices (position, normal, colour 0, texture coordinate 0: a stage's characters and objects) take 36 bytes instead of 60, the rest coming from the draw, as the ground's do: a stage-1 frame writes 2.8 MB to the GPU instead of 3.3 MB.
- A sound latency (`[sound] latency`, 10 to 200 ms, and a slider on the Game page, as Beat the Beat QilinComp's): how much sound is queued ahead of the device. 40, the default, is as before; less asks the device for a period short enough to keep fed with it (whole milliseconds of its rate, 2 to 10), and a setting below what the device can be fed with (twice its period and 10 ms) is raised to that and said in the log. The 5-second report now gives the device's period and how far the sound trails the game, and says every time the queue ran dry even when the game pushed nothing in those 5 s. `qilin_audio_test` checks the output on SDL's dummy driver (never heard).
- Exclusive sound on Windows (`[sound] exclusive`, off by default, and a box on the Game page, as Beat the Beat QilinComp's): the device in WASAPI's exclusive mode at its shortest period, with the same queue, latency, volume (Windows' own applied where the device doesn't) and counts as shared. Where it's refused (another program has the device, Windows' settings forbid it, no format it takes) or SDL's driver isn't WASAPI, the device is shared through SDL and the log says why. Ignored on Linux and macOS. **Not yet tried on a real device**: only compiled (MSVC, MinGW headers) and its format choice and fallback unit-tested.

## [0.2.0] - 2026-12-02

- Wider pictures (Hor+) through the game's perspective setter, with its 2D (HUD, menus, movies) kept in proportion and frames without a scene shown 4:3; frame rates above the game's own by pictures made between its frames (camera and tagged matrices). The original preset forces 4:3 at the console's rate; a low-end preset for small computers.
- Native audio: the AX microcode's mixing in C++ (`host/src/dsp_ax.cpp`), bit-exact against the lifted microcode (`BILLY_AX=native|lifted|check`).
- Native GX recording: vertex decoders per layout, cached draw state, shared state blocks, 24-byte vertices for the ground, a table-driven command decoder and texture writes tracked by page protection (`BILLY_TEXTURE_WATCH=0` to turn it off).
- Every SDK function the game can reach implemented natively or proven unreachable (asynchronous memory card, rumble, controller probes, DVD cancel, ARAM free, thread priorities, the IPL font).
- The downloads for Windows, Linux x86-64 and ARM64, macOS and the iOS kit, built by CI.
- iPad and iPhone (iOS 16 or newer) through the Mac download, as Toy Commander QilinRecomp's: the Mac app carries the runtime built for iPadOS (`tools/player-kit/package-ios-kit.sh`, `ios.cmake`, the Xcode project in `ios/`), from which its launcher's Play on iPad builds the game with the player's own Apple ID. The runtime on iPadOS (`QILIN_IOS`): SDL3 for UIKit, MoltenVK linked in, the disc image from the app's Documents, the data folder and `billy.log` there, fatal errors shown, the game parked in the background, the menu in the safe area. CI builds the kit for a device and the Simulator and runs a self test in an iPad Simulator. Untested on a real iPad.
- Retire the boot probe. The `billyhatcher` executable, built on Mario Kart QilinRecomp's native host (`billyhatcher/src`), has replaced the hardware-level probe: `billyhatcher_boot_probe`, `qilin-vulkan`, their renderer, shaders, tests and lift plan are gone. The probe's milestones are below for the record.
- The game, from the disc in offscreen runs: the start-up prompts, the title, a save made on the memory card in slot A, New Game, the opening movie (the movie module linked wherever the game puts it) and into stage 1. EFB depth peeks answer from a frame the renderer keeps.
- Rewrite the README, `docs/design.md` and `docs/provenance.md` for the new design.
- Bring up GX register setup, write gathering, and FIFO decoding. The USA disc now requests its first 640 x 480 framebuffer copy.
- Preserve lifted stacks across the SDK's boot thread handoffs. Lift all 20 DSP dispatch entries and model DSP product registers. The USA disc now reaches GX command-processor setup.
- Advance the USA boot probe through cache synchronization, audio hardware startup, MEM1 configuration, DVD inquiry, and into the game's video and audio initialization. Port the DSP recompiler and compile the first audio program from the local USA executable.
- Lift supervisor-mode data-cache invalidation and supply boot settings through a bounded EXI SRAM read. The USA disc image now reaches a PowerPC system call.
- Handle the Video Interface clock select and Serial Interface startup requests with empty controller ports. The USA disc image now reaches data-cache invalidation.
- Model EXI channel status, empty-slot immediate transfers, and the retail Disc Interface configuration word. Booting from the USA disc image now reaches Video Interface setup.
- Handle boot-time interrupt controls for the Processor Interface, Memory Interface, DSP, and Audio Interface. Both boot paths now reach the Expansion Interface.
- Lift the performance-monitor register accesses used by startup and cover control writes, privilege checks, and counter values in the differential tests.
- Reuse Mario Kart's GameCube boot-memory layout and guest clock. Lift L2CR accesses and time-base reads so both native boot paths reach performance-monitor setup.
- Lift the FPSCR accesses used by startup. The native boot probe now reaches L2 cache setup.
- Lift MSR, HID0, and HID2 accesses used by native GameCube startup. The boot probe now reaches floating-point setup.

## [0.1.0]

- Added the C++23 GameCube disc reader, USA disc validation, PowerPC lifter, and runtime primitives.
- Added a local boot probe that compiles the lifted game code and runs the DOL entry point.
- Added a Vulkan 1.3 device and command-submission probe.
- Added disc-free core, differential, and shared launcher tests.
