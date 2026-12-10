# Changelog

## [Unreleased]

### Added

- HUD placement: Custom moves the HUD in from the screen's edges, its parts at the sides by a horizontal inset and those also at the top or bottom by a vertical one (0-25% of the picture each; `hud_placement`, `hud_inset_x`, `hud_inset_y` in `[display]`), as Simpsons Road Rage QilinRecomp has it. In play, at 4:3 and on wider pictures; the middle, menus and movies stay as the game lays them out.

### Fixed

- **The analogue triggers read at eight bits, as on a GameCube**: the game's controller code is left in the SDK's default analogue mode 3 (its `AnalogMode` holds 0x300 and Billy Hatcher never changes it), which reports L and R with eight bits. The triggers were cut to four bits, as in mode 0, so a half press moved in 16 steps instead of 256.
- **A sound error no longer ends the game** (as Punch-Out!! QilinRecomp's host): SDL failing on a running stream (the callback queuing samples, a change of rate, speed or volume) stopped the game with a fatal error. The device now counts as lost, the sound goes nowhere meanwhile, and `keep_playing` opens a device again on its next look, within half a second.
- **Guest memory on 16 KB pages** (from Mario Kart: Double Dash QilinRecomp): the ranges made usable are aligned to the system's page size, not 4 KB, as `mprotect` needs on Apple silicon and some Android devices.
- **iPadOS and iOS: a Vulkan failure before the game's own fatal path is set is shown** (from Punch-Out!! QilinRecomp), not left to an app's stderr, which nobody sees.
- `Play Billy Hatcher.bat`'s launcher (the one built from the source) links again with launcher 16: it checks the disc through the launcher's own check, with this build's `qilin` copied into its `kit` folder as a download has it, instead of its own copy of that check.
- With MSAA on, dots of the wrong colour along texture seams: multisampled draws interpolate their colours and texture coordinates at the centroid (a SPIR-V decoration added as the shader modules are made), so a pixel whose centre is just past a triangle's edge is no longer shaded from values carried past it (as Mario Kart: Double Dash QilinRecomp does). With MSAA off the shaders are exactly as before. `billyhatcher_render_test` checks a texture seam (196 wrong pixels at 4x without the fix, none with).
- At a render resolution above 1x the frame buffer copy's deflicker filter keeps to the line itself instead of blurring across several rows of the sharper picture (as Wii Sports QilinRecomp does); effect copies with other weights and texture copies keep theirs.
- Function discovery: a pointer to a function built from a register set before a loop (CodeWarrior hoists the `lis` out of the loop that uses it) is followed, as in Wii Sports QilinRecomp. Billy Hatcher's own disc finds the same functions as before.

### Changed

- Launcher 16 (`tools/player-kit/launcher/`): the same launcher folder as every sister project, the union of their copies (Toy Commander's several games per download, Wii Play's Dolphin disc images, Road Rage's image extraction, shader preparation, disc library scan and crash report, Metropolis Street Racer's bounded file reads and safer program swaps, and the shared JSON, version and command parser tests). Each game-specific feature is a `game.txt` key, off by default, so nothing changes for this game's players beyond the shared fixes; ADOPTING.md lists the keys.
- docs/design.md no longer says the picture is 4:3 and the frame rate the game's own: both enhancements work in play.

### Performance

- **Performance**: on Windows a game started at normal priority runs at above-normal priority (as Grabbed by the Ghoulies and Wii Play QilinRecomp do), so a busy machine's other programs (a build, say) don't take the processor from the game's threads that the multimedia scheduler doesn't lift; the shader compiles and cache saves drop to the lowest level, at most level with other programs' ordinary threads. A game started lower on purpose stays there; `BILLY_PRIORITY=normal` keeps it normal.
- **Performance**: GX RGB565 and RGB5A3 texture decoding uses vector rows for full tiles on x86-64.
- **Performance**: GX CMPR decompression blends packed colours and writes pixel rows in blocks.
- **Performance**: skip GX texture-cache sweeps until an idle entry can expire.
- **Performance**: GX C4 and C8 textures expand the palette once before decoding large mip levels.
- **Performance**: full GX RGBA8 texture tiles interleave their colour planes in vector rows on x86-64 and AArch64.
- **Performance**: verified SDK routines now use native host memory operations in cached guest RAM (`memcpy`, `__fill_mem`, `strlen`, `strncmp`). Transfers that need the original interrupt or hardware behaviour use the lifted routines.

## [0.3.4] - 2026-12-08

### Fixed

- Keep compiler cache entries separate when source paths, compiler arguments, or environment overrides differ.
- Preserve complete launcher records during concurrent writes. Keep both streams when child output and errors share a log.
- Validate update names and sizes, honor cancellation before unpacking, and preserve files when a new launcher name is already in use.

## [0.3.3] - 2026-12-07

- The saver stays alive until shader compiler workers finish, so its final snapshot includes their results.

- Pipeline cache persistence uses Road Rage's checked, synced, unique temporary replacement. Failed writes remain pending for retry without losing concurrent pipeline additions. Shader-key batches are replaced whole so a short write cannot corrupt their journal.

### Changed

- Updated the project code and documentation notices to all rights reserved.

## [0.3.2] - 2026-12-04

- **Fixed** (wider pictures): the rest of what still kept to the 4:3 view at 16:9, 21:9 and wider, found by reading every place the game uses a camera's field of view or the frame's width beside a point it takes into view. An enemy's life bar faded out while its enemy stood at a side past the 4:3 middle, and one near a side stood at the 4:3 edge, off its enemy: its placing (8004C128) tests and places it against the camera's tangent and aspect and the render mode's frame width, and while the picture is wider it now sees all three widened alike, so the bar shows over its enemy anywhere in the picture, keeps inside the wider picture's edges and is placed at the same pixels a unit as before. Rooms seen only through a doorway at a side were left out: the frustum the stage's doorways are tested against (8004FEA8) is built from the camera's aspect, now widened. Effects that read the copy of the frame behind them, with texture coordinates from where each vertex is drawn (C_MTXLightPerspective with a camera's field of view and aspect, nine calls), read it further out from the middle by as much as the picture is widened; their aspect is now widened too. The lock-on cursor, drawn as the game's 2D at the 4:3 picture's pixels, was pulled towards a side with the HUD at the edges, and stood off its target with the HUD stretched: its matrix loads now carry the follows-the-scene context (`mtxtag.cpp`), and the HUD's placing squeezes such parts about the middle, onto what they mark, whatever the HUD's place (`hud.cpp`). Four `wrap` rows in the plan; 4:3 is as before. `billyhatcher_enhance_test` checks the wrappers and the placing, `billyhatcher_render_test` the cursor's context and where a mark is drawn.

## [0.3.1] - 2026-12-04

- **Fixed** (wider pictures): at 16:9, 21:9 and wider, things at the sides past the 4:3 middle weren't drawn: the stage's objects, enemies, eggs, fruit and effects appeared only once they came into the 4:3 view. The game asks its cameras' visibility test (800070E0, from 107 places) whether each is in sight, against the camera's own 4:3 field of view (its tangent at +0x48 and aspect at +0x4C); while the picture is wider, that test now sees the field across widened as much as the picture, and up and down as it was, and the camera's own numbers are put back as it returns (`enhance.cpp`, a `wrap` in the plan). 4:3 is as before; `billyhatcher_enhance_test` checks both.

## [0.3.0] - 2026-12-04

- **The players' launcher is launcher 6** (copied from Toy Commander's): Play on iPad builds an app that asks for entitlements again without them when a free team can't sign them, and says what that may cost; this game's iPad app asks for none, so nothing changes for it.

- Multisampling smooths cut-outs' edges too (leaves, grass, fences, outlined text: draws whose alpha test can drop pixels): the test is made for each sample, each with the pixel's alpha moved along its slope to the sample's place, so the TEV still runs once a pixel (`gx.frag`'s COVERAGE modules, chosen only with `msaa` above off; no device feature needed). Off draws exactly as before. At 4x on a GTX 1080 Ti the GPU's time rises a tenth to a fifth on the title and stage 1 (title at 2x resolution 0.62 to 0.75 ms, stage 0.56 to 0.62 ms).

- **Reload texture pack** on the menu's Display page (beside Load texture packs, as Toy Commander QilinRecomp's): `textures/load` read again while the game runs; files added, edited (their time or size changed) or removed are drawn as they now are once the menu closes, and the textures whose files didn't change are not made again. `billyhatcher_pack_test` checks all three.

- **Fixed**: changing the anisotropic filtering or the texture LOD bias while pictures between frames were being drawn destroyed samplers and texture sets the held frame's recorded draws still bound; and going back to pictures between frames (the frame rate changed, the display's rate crossed 60) blended one picture from a frame any number of frames old. The frames held are now let go first (`Renderer::discard_held`, as Mario Kart: Double Dash!! QilinRecomp 0.1.1's); `billyhatcher_render_test` holds both.

- **Fixed** (pictures between frames): a position matrix written in part, across two slots, or again with the same values by an untagged write kept the tag of the load its slot had before, so the draws after it moved between frames as the earlier object did. Such a write now takes the load from every slot it reaches; a whole load names it again (as Mario Kart: Double Dash!! QilinRecomp 0.1.4's; a case in `billyhatcher_enhance_test`).

- **Fixed** (sound): after a stall of 100 ms or more (pipelines compiling, a slow disc) the audio DMA neither reloaded its buffer nor raised its interrupt, so the stale buffer was played a period later and the game was asked for new sound late; the old buffer is now dropped, the next one loaded and the interrupt raised at once. And changing the AI stream's rate while its sample counter ran counted all the time before at the new rate (the counter jumped); the count is now kept. Both as Mario Kart: Double Dash!! QilinRecomp's (0.1.3, 0.1.4), with its test (`billyhatcher_audio_dma_test`).

- **Fixed** (Windows): saves, settings, the log, the pipeline cache and the save history with a Windows user name or data folder outside the system's code page (Japanese on an English Windows, say) where the UTF-8 manifest isn't in effect (Windows 10 before 1903): `LOCALAPPDATA`, `BILLY_SAVE_DIR` and `QILIN_SAVE_DIR` are read wide, files are opened through their UTF-16 names and paths are put into messages as UTF-8 (a narrow `path::string()` threw there). As Mario Kart: Double Dash!! QilinRecomp 0.2.1's; `qilin_paths_test` is new, and the card and save-history tests now run in a folder so named.

- **Fixed** (saves): two `.gci` files holding the same save (a download dropped beside the game's own) both went on the card, where opening, writing and deleting then hit one or the other by turns. The second is now left out with a line in the log, the file under the game's own name being the one kept; and a file was called "not a card file" when listing the folder before it had failed. As Mario Kart: Double Dash!! QilinRecomp 0.1.6's, with its test case.

- **Fixed** (save recovery): a restore that can't be carried out (its backup gone, a damaged request) stopped every start until `restore-save.txt` was deleted by hand; the request is now set aside as `restore-save.failed.txt`, so the next start plays the current save. The menu lists the previous saves in the computer's own time instead of UTC. As Mario Kart: Double Dash!! QilinRecomp 0.1.5's.

- **A mistake in `billy.ini` no longer stops the game** (as Mario Kart: Double Dash!! QilinRecomp 0.1.6's): the lines that read are kept, the others go back to their defaults, the file as it was is kept as `billy.ini.bad`, and what was wrong is said on screen for 20 seconds and in the log. A key name this keyboard layout doesn't have is left out of the controls with a line in the log instead of stopping the start. A setting that is refused leaves nothing behind (an `anisotropy` or `msaa` that isn't a power of two, half a list of inputs), and a monitor, GPU or sound device name that begins or ends with a tab or other white space reads back as written.

- **Fixed**: full screen switched with F11 or Alt+Enter was forgotten at the next start unless the settings menu was opened afterwards, and F3 could write back the old setting; it is now saved when it changes. "Back to the defaults" on the Controls page also takes those inputs off the console's Reset button, and the Game page's save-recovery message is its own (it used the Controls page's). As Mario Kart: Double Dash!! QilinRecomp 0.1.5's.

- **Fixed** (sound): clicks at gaps. Where the queue ran dry, started again or was trimmed, the samples jumped; just that boundary is now bridged over 2 ms (continuous sound passes through bit for bit, and nothing more is queued), and silence is fed through a gap, so the surround decoder's delay lines and SDL's resampler move on instead of giving old rear-channel sound back when new sound comes. As Mario Kart: Double Dash!! QilinRecomp 0.1.4's, in shared and exclusive mode alike; `qilin_audio_transition_test` is its test.

- **Fixed** (macOS): the game asked for the Vulkan loader's portability enumeration without looking whether it is offered; with MoltenVK's own library and no loader (the macOS download's app) that can refuse the start. Asked for only where offered, as Mario Kart: Double Dash!!, Toy Commander and Punch-Out!! QilinRecomp do. The macOS jobs build it.

- Two checks this project had dropped are back, from Punch-Out!! and Mario Kart: Double Dash!! QilinRecomp: `qilin_fp_check` (the runtime's floating-point helpers against exact rational arithmetic, 40,000 cases: rounding, the NI flush, the 25-bit rounding of a single multiply, the single multiply-add's one rounding, conversions, quantisation, and the fres/frsqrte tables with hardware results), which is the only check of the arithmetic that doesn't share the helpers it checks, and `tools/check/verify_decoder.py` (the decoder against GNU objdump over a sweep of the encoding space, run by CI). The float helpers changed since the fork (the int conversion split, `single_to_f`, the quantisation by selects) pass it unchanged.

- Builds with sanitizers (GCC and Clang), as Mario Kart: Double Dash!! QilinRecomp's: `-DQILIN_SANITIZE=address,undefined` (or `thread`) builds everything with them and stops at the first report; the game's lifted code is left out unless `QILIN_SANITIZE_LIFTED` is on. CI runs every test under AddressSanitizer, LeakSanitizer and UndefinedBehaviorSanitizer (the render test on lavapipe and without the leak check, which made it too slow to finish; `tools/check/lsan.supp` names what the graphics stack and SDL keep until exit), and the guest threads', guest clock's, disc reader's and enhancement hooks' tests under ThreadSanitizer. CMake now says when the compiler is too old (GCC 14, Clang 19, Xcode 16, Visual Studio 2022 17.10) and no longer scans the sources for C++ modules (a second pass over every lifted file with Ninja and Clang).

- CI: each job has a time limit, a newer push to a branch replaces the run before it, compiler messages become annotations on the commit (`.github/matchers/compilers.json`, as Toy Commander QilinRecomp's), and the toolchain and MoltenVK downloads are retried. The macOS download's check now tests `qilin identify`'s contract as the Linux one does.

- A PC with no sound device at start (none connected, a driver that doesn't answer) no longer stops the game: it plays without sound, and a device connected later is opened as one is after the last was unplugged. As Toy Commander QilinRecomp's. The sound output's test (SDL's dummy driver) passes as before.

- The game tells Vulkan and SDL its own name: the Vulkan application name and the host's default window title still said Mario Kart: Double Dash!! (what a driver's per-game settings and GPU tools see), and the system's sound mixer now calls it Billy Hatcher and the Giant Egg instead of SDL's default name.

- **Fixed** (pictures between frames): a model's second and later materials took their texture matrices' older values from the first material's state, so a texture could move towards another material's matrix between frames. Each state now blends from the older frame's state for the same material (the states under a paired position load, in their order, where both frames have as many and the two draw with the same images, palettes, texgens, post-transform matrices and coordinate scales); otherwise the newer frame's matrix is used as it is. As Mario Kart: Double Dash!! QilinRecomp's (0.1.2, 0.1.4), with its cases in `billyhatcher_interp_test` (new: frames made by hand, no GPU). `render_test --place-dff`, pair() then place() a frame, median ms before -> after on the four captures: nothing scrolling 0.095 -> 0.090, 0.154 -> 0.145, 0.077 -> 0.075, 0.082 -> 0.079; every texture matrix moved together (its new `together` mode) 0.115 -> 0.142, 0.176 -> 0.199, 0.094 -> 0.122, 0.100 -> 0.127; every state's moved by its own step (`scroll`: each then has matrices of its own to blend, where before a load's states shared the first's) 0.115 -> 0.425, 0.175 -> 0.457, 0.094 -> 0.384, 0.099 -> 0.401. Whether the game shows it isn't known: in the four captures the old rule blended no texture matrix wrongly either (a capture held against itself blends none).

## [0.2.1] - 2026-12-02

- **Fixed**: game code compiled for the player's own x86-64 processor with AVX (the launcher's -march=native on Windows and Linux) lost writes or crashed: a Clang bug (a vzeroupper after preserve_all) hit the rare floating-point helpers, which now use the usual calling convention there.
- **Multisample anti-aliasing**: `msaa = off, 2, 4 or 8` in `[display]` and "Anti-aliasing (MSAA)" on the Display page, at most what the GPU has, changed while the game runs; off by default, 4x in the `desktop` preset. Polygons' edges are smoothed; what the game reads back of the picture (its copies, its depth) is the samples resolved, so effects built on copies keep working. Off draws exactly as before.
- **Check controls and performance.bat** (Windows, the download and the source; as APB QilinRecomp's): the built game with the remembered disc, every button change and the controller ports and rumble logged, a checklist, and afterwards a folder under `Hardware checks` with the log, the settings, the F9 captures taken during the run, the PC's details and a summary of the five-second reports (`check-controls.ps1`, in `kit\` in the download). Nothing from the game's data and nothing uploaded.
- `Play Billy Hatcher.bat` opens the launcher when built from the source, as Wind Waker HD QilinRecomp's: the downloads' launcher with `tools/player-kit/source-launcher.cpp` in place of its kit (the build is `build-billy.ps1`'s, the disc check that build's `qilin identify`, an update a fast-forward of the checkout, after which the launcher builds itself again). `billyhatcher_launcher` (Windows, not the player kit) makes `launcher/Play Billy Hatcher.exe` in the build folder; `build-billy.ps1 -Launcher` builds and opens it, `-Clean` builds the game from scratch (the launcher's "Build again"). With arguments the .bat runs `build-billy.ps1 -Play` as before.
- Built from the source on Windows with Clang (`tools/build-billy.ps1`, as Wind Waker HD and Ridge Racer 7 QilinRecomp's): the LLVM-MinGW release the Windows download bundles, fetched once into `build-clang` and checked, with Visual Studio's Ninja; `-Compiler msvc` (or no download) keeps Visual Studio's compiler in `build-game`. Into stage 1 offscreen, three runs each way: the game's threads 1.52 ms of work a retrace against 1.80 with Visual Studio's compiler, the DSP 0.021 ms an AX frame against 0.026; the game's build 2 minutes against 11 (4 jobs). It targets x86-64's baseline: compiled with AVX (`-march=native` on an AVX2 PC), LLVM-MinGW 20261104's code fails `qilin_seqtest` (lost stores, a crash). `-Jobs` sets how many files compile at once (by default by cores and free memory).
- A texture LOD bias (`texture_lod_bias`, -2 to 2 in quarters, and a slider on the Display page) added to each mipmapped texture's own, as Wind Waker HD QilinRecomp's: below 0 sharper in the distance. 0, the default, leaves the pictures as they were.
- An interpolation delay (`interpolation_delay`, 0-100 percent of a frame, and a slider beside the frame rate): how far the pictures between frames trail the game's newest; 100, the default, is as before (all between its two newest), less shows each frame sooner and carries the pictures after it on as things were moving, as Wind Waker HD QilinRecomp's.
- A frame rate of the player's own: `frame_rate` also takes a number of pictures a second from 31 to 1000 (pictures between the game's frames at that rate, paced by the clock below the display's refresh), and the menu's Frame rate has "A number of my own" with a slider.
- Progressive scan always: the game starts in 480p without its question, B held or not; the progressive, component cable and question settings are gone (an older billy.ini's are read past).
- **Texture packs**: `texture_dump = true` saves each texture the game draws once to `textures/dump` in the data folder as `<hash>_<format>_<width>x<height>.png` (palette formats: `_<palette hash>` added, so palette swaps are textures of their own); PNG files so named in `textures/load` (or folders in it) are drawn in those textures' place, at any size, with mip levels made for them (`texture_load`, on by default). Both on the menu's Display page. Files are read and written on a thread of their own, a texture is hashed only when it is loaded and only while there is a pack or a dump, and a texture rewritten every frame (the movies) is dumped a few times only. See the README.
- One copy of the game to a data folder: a second one started on the same folder says the game is already running and closes, rather than both overwriting the saves, settings and log (`billy.lock` in the folder; the game's reset waits for it). Test runs side by side each take their own folder with `BILLY_SAVE_DIR`.
- Pictures between frames cost less: the blended states are handed to the GPU as blocks, only those blending changes made anew (a stage-1 picture wrote 5.8 MB of whole states), and the dynamic state is set only where it changes; without vsync they are presented on time to a fraction of a millisecond (a high-resolution timer on Windows, not the 1 ms tick).
- Models' vertices (position, normal, colour 0, texture coordinate 0: a stage's characters and objects) take 36 bytes instead of 60, the rest coming from the draw, as the ground's do: a stage-1 frame writes 2.8 MB to the GPU instead of 3.3 MB.
- A sound latency (`[sound] latency`, 10 to 200 ms, and a slider on the Game page, as Beat the Beat QilinComp's): how much sound is queued ahead of the device. 40, the default, is as before; less asks the device for a period short enough to keep fed with it (whole milliseconds of its rate, 2 to 10), and a setting below what the device can be fed with (twice its period and 10 ms) is raised to that and said in the log. The 5-second report now gives the device's period and how far the sound trails the game, and says every time the queue ran dry even when the game pushed nothing in those 5 s. `qilin_audio_test` checks the output on SDL's dummy driver (never heard).
- Exclusive sound on Windows (`[sound] exclusive`, off by default, and a box on the Game page, as Beat the Beat QilinComp's): the device in WASAPI's exclusive mode at its shortest period, with the same queue, latency, volume (Windows' own applied where the device doesn't) and counts as shared. Where it's refused (another program has the device, Windows' settings forbid it, no format it takes) or SDL's driver isn't WASAPI, the device is shared through SDL and the log says why. Ignored on Linux and macOS. Its format choice and fallback are unit-tested.

## [0.2.0] - 2026-12-02

- Wider pictures (Hor+) through the game's perspective setter, with its 2D (HUD, menus, movies) kept in proportion and frames without a scene shown 4:3; frame rates above the game's own by pictures made between its frames (camera and tagged matrices). The original preset forces 4:3 at the console's rate; a low-end preset for small computers.
- Native audio: the AX microcode's mixing in C++ (`host/src/dsp_ax.cpp`), bit-exact against the lifted microcode (`BILLY_AX=native|lifted|check`).
- Native GX recording: vertex decoders per layout, cached draw state, shared state blocks, 24-byte vertices for the ground, a table-driven command decoder and texture writes tracked by page protection (`BILLY_TEXTURE_WATCH=0` to turn it off).
- Every SDK function the game can reach implemented natively or proven unreachable (asynchronous memory card, rumble, controller probes, DVD cancel, ARAM free, thread priorities, the IPL font).
- The downloads for Windows, Linux x86-64 and ARM64, macOS and the iOS kit, built by CI.
- iPad and iPhone (iOS 16 or newer) through the Mac download, as Toy Commander QilinRecomp's: the Mac app carries the runtime built for iPadOS (`tools/player-kit/package-ios-kit.sh`, `ios.cmake`, the Xcode project in `ios/`), from which its launcher's Play on iPad builds the game with the player's own Apple ID. The runtime on iPadOS (`QILIN_IOS`): SDL3 for UIKit, MoltenVK linked in, the disc image from the app's Documents, the data folder and `billy.log` there, fatal errors shown, the game parked in the background, the menu in the safe area. CI builds the kit for a device and the Simulator and runs a self test in an iPad Simulator.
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
