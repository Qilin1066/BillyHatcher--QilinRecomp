# BillyHatcher--QilinRecomp

**Plays on Windows, macOS, Linux and iPad / iPhone (iOS).** The Mac download installs it on your iPad or iPhone. An experimental Android app builds the game on the phone itself from your own disc, with no PC needed. Physical-device testing is still needed.

A static recompilation of **Billy Hatcher and the Giant Egg** (SEGA, GameCube, 2003) into portable C++23 with a Vulkan 1.3 renderer, for 64-bit Windows, Linux and macOS on x86-64 or ARM64, and for the iPad through the Mac download. The game's own PowerPC code is translated ahead of time; there is no interpreter, JIT or emulator underneath.

> **No game data is included, and none ever will be.** You need your own copy of the game: the USA release, disc `GEZE8P`, revision 0, as an `.iso`, `.gcm`, `.ciso`, `.gcz`, `.rvz`, `.wia` or `.tgc` image, one in a `.zip` or `.7z`, or a folder extracted from one. The game's code is generated from it on your own computer and stays in your build folder.

## Your disc

**Expanded disc support.** The launcher accepts extracted GameCube folders with `sys/` plus `files/` or `root/`, as well as bzip2-compressed RVZ and WIA images. Europe, Japan, and alternate revisions can build when all required functions match by shape. Those builds are experimental.

The launcher can build and play from an extracted GameCube disc folder containing `sys` and `files` (or `root` in place of `files`). Folder and file names can use different capitalization when the match is unambiguous. Keep the folder for play and updates.

| Game | Release | Disc ID | Revision | Standing | `main.dol` SHA-256 |
|---|---|---|---|---|---|
| Billy Hatcher and the Giant Egg | USA | `GEZE8P` | 0 | **supported**: played and checked | `15bc2615652c19624cf9c4ec9ddf97288f1bb335ed5bcf388cc647db13b7992f` |
| Billy Hatcher and the Giant Egg | Europe | `GEZP8P` | 0 | experimental, found by shape | any whose places are found |
| Giant Egg: Billy Hatcher no Daibouken | Japan | `GEZJ8P` | 0 | experimental, found by shape | any whose places are found |

The USA release is the one this port is made from and played on. There is no map of the European or Japanese release (the only decompilation is of the USA one), so their addresses are found in their own `main.dol` by the shapes of the USA release's functions: `qilin identify` takes such a disc (`"checked": false`) when every place the port needs is found, says that it isn't the USA release, and names its `main.dol`'s SHA-256; one with a place missing is refused with the places' names. Anything found wrong stops with a message: please report how it goes, with that SHA-256, so the release can be pinned. Other revisions of these three disc IDs go through the same shape checks. The download is the same for all three: the build lifts each with its own plan (`kit/plans/<disc ID>/plan.tsv`), or with the USA release's moved to it by shape.

- **Saves are shared:** a release opens another region's save of the game when it has none of its own (`GEZE8P-*.gci`, `GEZP8P-*.gci`, `GEZJ8P-*.gci` in the card folder), so a save carries over.
- **The European release:** the settings menu shows a **60 Hz (EuRGB60)** switch instead of the progressive-scan note, and five languages (English, German, French, Spanish, Italian). `billy.ini` has `[console] language = english|german|french|spanish|italian` and `pal60 = true|false`; the USA and Japanese discs read any language as their own.
- **The Japanese release** uses a bundled Shift JIS replacement font for the console's memory card messages.

- **File types:** a disc image, `.iso`, `.gcm`, `.ciso`, `.gcz`, `.rvz`, `.wia` or `.tgc` (trimmed, scrubbed and NKit images too), one in an archive (`.zip`, `.7z`, `.gz`, `.xz`, `.zst`, `.bz2`) or in parts (`.001`, `.part1`, `.z01`), read by this download itself (GameCube discs aren't encrypted): no Dolphin or anything else to install, and nothing is uploaded.
- **Not read:** a `.rar` (unpack it first), a `.chd` (turn it back into an ISO first), and a `.wbfs`, which holds a Wii game. An image in a `.7z`, `.xz` or the like is unpacked once, into the system's cache folder.
- **From your own console:** dump your disc as in [Dolphin's guide to ripping games](https://dolphin-emu.org/docs/guides/ripping-games/) (Dolphin's Properties, Info tab, shows the disc's ID and revision).
- **Checking a dump:** the launcher checks it when you choose it, and so can you, in the download folder: `kit\qilin.exe identify <image> --json --build "Billy Hatcher and the Giant Egg (USA)"` (`kit/qilin` on Linux and macOS). It checks the disc header and `main.dol`'s SHA-256 (above). The right disc says `This is Billy Hatcher and the Giant Egg (USA), disc GEZE8P revision 0: the right disc.`; another revision whose places are all found says `This is Billy Hatcher and the Giant Egg (Europe), disc GEZP8P revision 0: experimental. This port has no map of it: every place it needs was found in its main.dol by the shape of GEZE8P's code, ...` with its SHA-256; if matching fails, the message gives the disc ID, revision, executable hash and which checks failed. `qilin sdk main.dol --game GEZP8P` lists the places found in a `main.dol` copied out of the disc (`kit/qilin-disc dol <image> main.dol`) or names what is missing.

## Features

**Picture**

- **Any aspect ratio:** 16:10, 16:9, 21:9, 32:9 or anything up to 4:1, or the screen's own; the cameras are widened (Hor+), so you see more at the sides, with the HUD at the edges, in the middle or stretched, and menus, loading screens and movies kept 4:3. The HUD can also be moved in from the screen's edges (HUD placement Custom: 0-25% across and down, at any shape).
- **Higher resolution:** the game drawn at 1x to 8x the GameCube's 640x480, or at whatever fills the window line for line.
- **Anti-aliasing and upscaling:** SMAA, MSAA at 2, 4 or 8 samples (smoothing leaves, grass and fences too), AMD FSR 1 upscaling with adjustable sharpening, and AMD FSR 3's temporal anti-aliasing, upscaling and frame generation of the 3D scene (the effects and the HUD drawn whole after it; from render resolution 2x).
- **Draw distance:** Increase visibility for distant objects and rooms up to 16x under **F1 > Display > Draw distance**.
- **Sharper textures and colour:** anisotropic filtering up to 16x, a texture LOD bias for sharper distances, and 24-bit colour in place of the console's 18-bit dither.
- **Texture packs:** replacement textures as PNG files at any size, with a dump of the game's own to start from and a reload while the game runs.
- **CRT look:** raster lines and phosphor stripes, if you want the old television back.

**Performance**

- **High frame rates:** 120, 144, 240 or any rate up to 1000, your display's own refresh or unlimited, with pictures drawn between the game's frames; the game's own 1/60 s step is unchanged.
- **Low latency:** vsync off or at most one frame queued, a choice of how far the in-between pictures trail the game, and sound latency down to 10 ms (WASAPI exclusive mode on Windows).
- **Even frame pacing:** switches a 144 or 165 Hz display to a multiple of 60 Hz in full screen, or follows a G-Sync, FreeSync or VRR display.

**Play**

- **Controllers:** four ports for any SDL3 controller and the keyboard, every control rebound by pressing, rumble for each player.
- **Save protection:** memory cards as `.gci` files, with the previous versions of each save kept.
- **Settings menu:** in the game (F1 or Esc), pausing it, for every option above.
- **Platforms:** Windows, Linux on x86-64 and ARM64 (Raspberry Pi 4 and 5 included), macOS on Apple silicon and Intel, and iPad or iPhone through the Mac download.

In F1, tick **Original** to compare the original picture with your current display settings. Untick it to restore your settings.

Something doesn't work? [Troubleshooting](docs/troubleshooting.md) goes through the messages and what helps.

## Status

The game boots and gets as far as the start of the first stage:

- the start-up prompts, the title and the menus before a game;
- making a save on the memory card in slot A, and New Game;
- the opening movie (a module the game loads from the disc and links itself: `docs/design.md`);
- into stage 1 (`k_green1`), to its "LET'S GO".

The project also checks itself with runs with `--headless` (no window, GPU or sound) or `--offscreen` (drawn, but not shown), with the controller played by a script, read from logs and frame dumps.

**Enhancements.** Wider pictures (Hor+, with the HUD, menus and movies kept in proportion) and frame rates above the game's own (pictures made between the game's frames: its logic is a fixed 1/60 s step, so it isn't run faster). The **Original** checkbox previews the console's 4:3 picture at its original frame rate.

CI builds and tests everything except the game's own code (which needs the disc) on Windows, Linux and macOS.

## Play

The game's code is built on your own computer from your own disc, and never distributed. There are two ways: a download with a launcher, which builds the game for you, or the source.

Your disc must be an image: `.iso`, `.gcm`, `.ciso`, `.gcz`, `.rvz`, `.wia` or `.tgc`, an NKit image of the first version, or one of them in an archive or in parts (GameCube discs aren't encrypted, so nothing has to be extracted first, and the download reads each itself). The build reads two files from it, `main.dol` and the movie module, and the game reads the rest as it runs. WIA and RVZ also support bzip2 compression. The launcher says which it is and what to do.

### Downloads

Each tagged release (`vX.Y.Z`) is to have these attached, built by `.github/workflows/player-kit.yml`:

| System | Download | Start |
|---|---|---|
| Windows 10 or 11, x64 | `BillyHatcher--QilinRecomp-<version>-windows-x64.zip` | unzip, double-click **Play Billy Hatcher.exe** |
| Linux x86-64 | `BillyHatcher--QilinRecomp-<version>-linux-x86_64.tar.gz` | unpack, double-click **Play Billy Hatcher** |
| Linux ARM64 (Raspberry Pi 4 or 5, 64-bit Raspberry Pi OS) | `BillyHatcher--QilinRecomp-<version>-linux-arm64.tar.gz` | the same |
| macOS 14.5 or newer, Apple silicon or Intel | `BillyHatcher--QilinRecomp-<version>-macos.dmg` | drag **Billy Hatcher.app** to Applications, open it |
| iPad or iPhone, iOS 16 or newer | through the Mac download | build the game on the Mac, then **Play on iPad** |
| Android 13 or newer, ARM64 (experimental) | `BillyHatcher--QilinRecomp-<version>-android.apk` | install it on the phone, open **Billy Hatcher**, choose your disc image and tap **Build game**; see [Android](#android-experimental) |

The launcher accepts your disc image, extracted folder, or the `sys/main.dol` inside that folder. It checks the disc with `qilin identify`, and the first time builds the game from it with the bundled compiler (LLVM-MinGW on Windows, zig on Linux; on a Mac, Apple's own, which it offers to install): it copies out `main.dol`, lifts it and the movie module to C++, lifts the DSP microcode, and compiles that against the prebuilt rest. That takes a few minutes, much longer on a Raspberry Pi. After that Play starts the game at once, and Check for updates fetches a newer release. The download holds nothing made from the game. Each download's `README.txt` has the details, and `tools/player-kit/` how they are made (the launcher in `tools/player-kit/launcher` is the shared one from Toy Commander QilinRecomp). On a Mac with Xcode, the app can also build the game for an iPad and install it there (**Play on iPad**, with your own Apple ID, a free one included; it copies your disc image across), as Toy Commander QilinRecomp's does: the Mac app carries the runtime built for iPadOS (`tools/player-kit/package-ios-kit.sh`, `ios.cmake`, `ios/`).

### Android (experimental)

Each release has an APK, `BillyHatcher--QilinRecomp-<version>-android.apk`, that builds the game on the phone, with no PC step. Copy it to the phone (or download it there) and open it to install it; Android asks you to allow installs from your browser or file manager the first time. In the app, **Choose game image** copies in your own USA disc image (the same kinds of file as on the desktop; the phone needs free space for the copy, which the app checks first), and **Build game** recompiles it on the phone with the compiler the app carries; that takes a while, with the screen kept on, and after it **Play** starts the game at once. **Export saves** puts the memory cards, the previous saves and the settings into a zip where you choose, and **Import saves** brings one back: do it before uninstalling the app, which deletes them. The APK holds nothing made from the game.

The APK is signed with the project's own release key, the same for every release, so a newer release installs over an older one and keeps the built game and saves. The earlier on-device preview APK (`android-on-device-preview.1`) was signed with a different key: uninstall it before installing a release's APK. The APK is built by `.github/workflows/android-apk.yml` (`tools/player-kit/build-android-apk.sh`), which first runs the APK's toolchain on a test program in an Android emulator.

The older PC-assisted route below is still in the source but no longer in the releases: the two Android downloads are built by `.github/workflows/player-kit-android.yml` (as Mario Kart: Double Dash!! QilinRecomp's): the runtime cross-compiled with the Android NDK for ARM64 (`tools/player-kit/android.cmake`), the app's Gradle project, and on Windows a setup window (`tools/player-kit/android-builder`) with this version's disc and recompiler tools. Neither holds anything made from the game: the setup lifts the code from your own disc on your PC, downloads Python, Java and the Android build tools from their official sources (pinned in `dependencies.json`), and builds a personal APK, signed with your PC's own Android key. On the phone, the app copies in the same disc image and plays it.

A GPU driver with **Vulkan 1.3 is required**. This build is experimental. The touch controls are the GameCube controller as the desktop game maps it, laid out for the game: the stick at the bottom left, A with B, X and Y around it at the bottom right and Z above them, L and R at the sides, Start at the top, and a drag anywhere else on the right half for the C-stick (the camera). They can be switched off in the app's launcher for a controller. A separate Settings button, or Android's Back, opens the settings menu (F1's), which works by touch and has Quit the game. The game's reset, or a save restore, closes the game for a moment and opens it again.

### From the source on Windows

With Visual Studio 2022 (17.10 or newer) or 2026 (with "Desktop development with C++", which brings CMake and Ninja) and Git installed, in the project's folder:

- **`Play Billy Hatcher.bat`** opens the launcher, the downloads' own (the first time it builds the launcher first): choose your disc there (or drop it onto the window), and it builds the game and starts it. Its Check for updates fast-forwards your checkout from GitHub and builds again. This launcher is `tools/player-kit/source-launcher.cpp` over the shared one, as Wind Waker HD QilinRecomp's.
- **`Update Billy Hatcher.bat`** pulls the latest code, rebuilds what changed and starts the game.

The building is `tools/build-billy.ps1`'s (`Play Billy Hatcher.bat -ChooseDisc` runs it without the launcher and picks another disc). It compiles with Clang: the LLVM-MinGW release the Windows download bundles, fetched once into `build-clang` (about 180 MB, checked against its SHA-256). The game's threads do about a sixth less work a retrace than built with Visual Studio's compiler, and the first build takes a few minutes instead of ten or more. `-Compiler msvc` builds with Visual Studio's compiler in `build-game`, as before, which is also what happens when LLVM-MinGW can't be fetched.

### From the source on Linux and macOS

```sh
./billy.sh --disc path/to/your/disc.iso    # the first time: builds, then starts
./billy.sh                                 # after that (after a git pull by hand, it builds what changed first)
./billy.sh update                          # git pull, rebuild what changed, start
```

By hand, see "Building and running" below.

## Building and running

You need CMake 3.25 or newer, Git, a C++23 compiler (MSVC 17.10, GCC 14, Clang 19 or Apple Clang 16) and, to run the game, a Vulkan 1.3 driver (on macOS, MoltenVK). CMake fetches the rest at pinned versions: SDL3, the Vulkan headers, volk, Dear ImGui, the few source files of SMAA and AMD FSR 1 that the picture's passes are built from, and a replacement for the console's font (`docs/provenance.md`).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DQILIN_DISC_IMAGE=/path/to/your/disc.iso
cmake --build build --config Release --parallel --target billyhatcher
build/billyhatcher /path/to/your/disc.iso
```

The build reads `main.dol` and `movie_module.rel` from the disc, lifts the game's PowerPC code and its DSP microcode to C++ in `build/billyhatcher/` and compiles it into `billyhatcher`; expect the first build to take a while. Visual Studio puts the program in `build/Release/billyhatcher.exe`. The program reads the disc again as it runs: give it the same image, or a folder extracted from it.

```
billyhatcher [--headless | --offscreen] <disc image or extracted folder>
```

- `--help` (or `-h`) prints this usage and `--version` the build; any other option is refused by name, rather than looked for as a disc.
- `--headless`: no window, GPU or sound; the game runs and its frames are waited for but not drawn.
- `--offscreen`: drawn by the GPU but not shown. With `BILLY_DUMP=<folder>`, every 60th frame shown is saved there as a PPM (`BILLY_DUMP_EVERY=<n>` changes the 60; only pictures presented from `BILLY_DUMP_FROM=<s>` seconds on count). `BILLY_DUMP_SIZE=<w>x<h>` sets the picture's size (default 1280x960), `BILLY_DUMP_COUNT=<n>` leaves after n pictures, and `frames.csv` lists each file with its retrace, game time and phase. `tools/frame_dump/frame_dump.py` runs the game to the points in `points.json` and compares their pictures with references you keep outside the repository (`--update` records them, `--add` only those of new points; `--jobs <n>` runs several at once; a point with a `menu` checks the settings menu's pages). `BILLY_HUD_LOG=<s>[:<frames>]` logs how the HUD's draws are measured and placed on a wide picture from that time.
- `BILLY_INPUT="Start@30,A@32"` plays the first controller port from a script, in seconds of game time (`BILLY_INPUT2` to `BILLY_INPUT4` the other ports); `billyhatcher/src/input_map.hpp` has the whole syntax.
- `BILLY_PROFILE=<file>` (Linux, Windows): a sampling profiler, 1 kHz of each thread's CPU time (`BILLY_PROFILE_FROM=<seconds of game time>` to start later, `BILLY_PROFILE_WALL=1` on Windows to sample waits too); `python tools/analysis/profile_report.py <exe> <file>` names the hot functions, overall and per thread. On Windows the names come from the PDB: configure with `-DQILIN_PROFILE_SYMBOLS=ON` (`/Zi`, `/DEBUG`; the same optimised code).
- `BILLY_EFB_PASSES=whole` has every EFB pass load and store all of both images (to check the renderer's plan of those).
- `BILLY_STENCIL_RESOLVE=1` with `BILLY_NO_DUAL_SOURCE=1` and MSAA takes the way of a GPU that resolves depth and stencil together or not at all.
- `BILLY_GPU_SLOTS=2` keeps two frames in flight on the GPU instead of three (the old way, for comparing).

### Where things are kept

Everything lives in `qilin/billy` in your per-user application data: on Windows `%LOCALAPPDATA%\qilin\billy`, on macOS `~/Library/Application Support/qilin/billy`, on Linux `~/.local/share/qilin/billy` (or under `$XDG_DATA_HOME` when that is set), on an iPad or iPhone `qilin/billy` in the app's Documents (which the Files app shows). To keep it somewhere else (a USB stick, a second set of saves), set `QILIN_SAVE_DIR` to that folder before starting (the launcher follows it too, and keeps its disc choice and build cache there), or `BILLY_SAVE_DIR` for the game alone; the folder is made if it isn't there. It holds:

- `billy.ini`: the settings, written with every key and its comments the first time the game runs. The settings menu changes it; any text editor works too.
- `card-a/`: the memory card in slot A, one `.gci` file per save. Slot B holds a card while a `card-b/` folder exists. `save-backups/` keeps the previous versions of each save. Of a save and its `~2` copy (earlier versions made one when another program held the save as the game started) the one saved last is used; the menu's Memory cards shows which.
- `billy.log` (and `billy.old.log`, the run before): send it with any bug report.

For controller or performance trouble on Windows, the maintainer's **`Check controls and performance.bat`** (in the project's folder, kept out of the downloads as APB QilinRecomp's; copy it and `tools/player-kit/check-controls.ps1` into a download's folder, the script into `kit`, once the game is built) starts the game with the disc it remembers, logging every button change and the controllers' ports and rumble (`BILLY_INPUT_LOG`, `BILLY_DEVICES_LOG`), and shows a checklist. When the game ends, a new folder under `Hardware checks` holds the log (with its five-second performance reports), the settings, any F9 captures taken meanwhile, `system.txt` (Windows, the processor, the graphics driver) and `performance.txt` (the reports as a table, and the game's work a retrace, frame rates, late retraces and the sound's late buffers over the run). Nothing is uploaded. `tools/player-kit/check-controls.ps1 -Summarise <log>` makes that table from any log.

### Keys and the settings menu

The keyboard plays the first port (X is A, Z is B, Enter is Start, the arrow keys the stick); controllers take the ports in the order each first has a button pressed. Everything can be rebound. A controller's buttons are the GameCube's by position (an Xbox pad's A is A, its X is B, its B is X); a Nintendo controller with Switch letters (Switch Pro, Joy-Cons) is read by its letters instead, so its A is A, B is B, X is X and Y is Y. In `billy.ini` and the Controls page the inputs keep an Xbox pad's names, so a Switch controller's B shows as pad X and its X as pad B.

| Key | What |
|---|---|
| F1 or Esc; Back + Start on a controller | The settings menu (the game pauses) |
| F3 | Frame times, top left |
| F9 | Capture the next frames for a bug report |
| F12 | Save a screenshot (`screenshots` in the data folder) |
| F11 or Alt+Enter | Full screen |

The menu, carried over from the Mario Kart recompilation, has three pages: **Controls** (which controller plays which port, every control's inputs, dead zones, rumble, the console's reset button), **Display** (full screen, scaling, render resolution, SMAA, FSR 1, FSR 3 and its frame generation, a CRT look, vsync, anisotropic filtering, the graphics device) and **Game** (volume, sound device, the console's own settings, previous saves). 24-bit colour is enabled by default.

Some of the settings (each in `billy.ini` with its comment, and in the menu):

- `[display] frame_rate`: original, 60, display, unlimited, or a number of pictures a second from 31 to 1000 (pictures between the game's frames at that rate; the game itself always runs at 59.94).
- `[display] interpolation_delay`: how far those pictures trail the game's newest frame, 0 to 100 percent of a frame (100, the default: all between its two newest; less: sooner, carried on past it).
- `[display] msaa`: off (the default), 2, 4 or 8 samples a pixel, at most what the GPU has: polygons' edges smoothed, and cut-outs' (leaves, grass, fences: the alpha test made for each sample), for GPU time (4x at 4x resolution: about a third more on a GTX 1080 Ti; the cut-outs' share of it a tenth or so of the frame). Multisampled draws take their colours and texture coordinates at the centroid of the samples a triangle covers, so no dots of the wrong colour appear along texture seams; off, the shaders are exactly as without MSAA.
- `[display] texture_lod_bias`: -2 to 2 in quarters, added to each mipmapped texture's own LOD bias (below 0, sharper in the distance; 0, the default, the game's).
- `[sound] latency`: the sound queued ahead of the device, 10 to 200 ms (40, the default; less, closer to the picture, raised to what the device can be kept fed with). The log's 5-second report says how far the sound trails the game and how often the queue ran dry (each one a gap heard).
- `[sound] exclusive` (Windows only; ignored elsewhere): the device for the game alone (WASAPI's exclusive mode, its shortest period); refused, it is shared and the log says why.
- `[console] disc_speed`: how fast the disc drive reads: console (the default: the GameCube's loading times), 2x, 4x, 8x, or instant (as fast as your device reads the disc image). It takes effect at once. Only loading changes, not the speed of the game.
- Progressive scan (480p) is always on: the game never asks about it, and it isn't a setting.

### Texture packs

Replacement textures, as PNG files, drawn in place of the game's own at any size. To make a pack:

1. Set `texture_dump = true` in `billy.ini` (or tick **Dump textures** on the menu's Display page) and play the parts you want to change. Each texture the game draws is saved once to `textures/dump` in the data folder (a file already there is kept). A texture the game rewrites every frame, such as the movies', is saved a few times and then skipped while it keeps changing.
2. Copy the files you want to change to `textures/load` (folders inside it are fine: one per stage, say) and edit them, keeping their names. Any size works: a picture twice as wide and high is drawn with twice the detail. Turn dumping off again.
3. Start the game: every file in `textures/load` is read at start-up (`texture_load = true`, the default), and each replacement is drawn from the first time its texture is, a frame or two after the original while the file is read on a thread of its own. To see an edit while the game runs, save the file and press **Reload texture pack** beside **Load texture packs** on the menu's Display page: the folder is read again and the textures whose files were added, changed (their time or size) or removed are drawn anew once the menu closes; the rest are left as they are.

A file's name is the texture's identity, `<hash>_<format>_<width>x<height>.png`: a hash of the texture's bytes as the game gives them to the GPU (with its format, size and mip level count), its GX format (`I4`, `I8`, `IA4`, `IA8`, `RGB565`, `RGB5A3`, `RGBA8`, `C4`, `C8`, `C14X2`, `CMPR`) and its size. The palette formats (`C4`, `C8`, `C14X2`) add `_<palette hash>`, so the same picture with another palette (a recoloured enemy) is a texture of its own. The names are the same on every system and in every version. A pack made for Dolphin works as it is: its files' names (`tex1_...`) are read too, with a `$` for any palette; mip levels in files of their own (`_mip1` ...) aren't, as every level is made from the first. Two files for one texture (the first found is used) or a file that can't be read (the game's own texture is drawn) are named in the log; other files in the folder are ignored. With nothing in `textures/load` and dumping off, textures aren't hashed at all; with a pack, each texture is hashed once when it is loaded, not every frame (the log's `texture packs:` line every five seconds gives the cost and counts).

### Tests

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Without `QILIN_DISC_IMAGE` the build links every runtime source into `billyhatcher_runtime_check`, a build check rather than a program to play, and builds the tests, none of which need game files. The render test draws offscreen where there is a Vulkan 1.3 device and is skipped where there isn't.

## The tools

Each reads your own disc or its `main.dol`; none of their output belongs in the repository.

```sh
build/qilin-disc info|list|extract|dol|verify <image or folder>   # the disc
build/qilin identify <image> --json                              # is it the supported build?
build/qilin info|insns|cfg|coverage|suspects path/to/main.dol     # sections, listing, functions, coverage
build/qilin lift path/to/main.dol -o generated --plans data --movie-disc <image>   # its release's plan (data/<disc ID>/plan.tsv, or GEZE8P's moved by shape)
build/qilin sdk path/to/main.dol [--game GEZP8P]                  # the places the port needs, found by shape, or what is missing
build/qilin-dsp lift path/to/main.dol -o dsp_ucode.cpp            # the DSP microcode as C++
```

## Layout

| Path | What |
|---|---|
| `recomp/` | The recompiler: DOL and REL loaders, decoder, function discovery, lifter, the `qilin` tool; the DSP microcode's lifter (`qilin-dsp`); their tests |
| `disc/` | The disc reader and the `qilin-disc` tool |
| `runtime/` | The guest CPU state, address space and error reporting for lifted code |
| `host/` | The platform layer: window, Vulkan presentation and the picture's passes, controllers, sound output, captures, paths; the DSP core |
| `billyhatcher/` | The game's runtime: OS, threads, disc, video, controllers, memory cards, ARAM, sound, the GX renderer, settings and the menu |
| `data/GEZE8P/` | `plan.tsv`: which of the game's code is lifted, replaced natively or dropped |
| `tools/player-kit/` | The downloads: the shared launcher (`launcher/`), the prebuilt runtime's CMake (`kit.cmake`), the game's details (`game.sh`), packaging and checks; the experimental Android kit (`android.cmake`, `android/`, `android-builder/`) |
| `docs/` | [What helps when something is wrong](docs/troubleshooting.md), the design (`design.md`) and where the code came from (`provenance.md`) |

Before changing anything, read [docs/shared-lessons.md](docs/shared-lessons.md): how faults are found, how improvements are judged, and what each fault taught, for all 18 sister ports.

## Licence

All rights reserved. No license is granted for this project's own code or documentation: nobody may use, copy, change or distribute it without the owner's explicit written permission ([LICENSE](LICENSE)). Previously released versions remain subject to the licenses under which they were distributed. [`docs/provenance.md`](docs/provenance.md) says what came from where, and the licences of the dependencies CMake fetches.

This is an independent project with no affiliation with or endorsement from SEGA or Nintendo. Billy Hatcher and the Giant Egg itself, its code and data, belong to SEGA and are not covered by anything here: you need your own copy, and nothing built from it may be shared.
