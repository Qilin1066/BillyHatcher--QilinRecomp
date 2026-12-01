# BillyHatcher--QilinRecomp

A static recompilation of **Billy Hatcher and the Giant Egg** (SEGA, GameCube, 2003) into portable C++23 with a Vulkan 1.3 renderer, for 64-bit Windows, Linux and macOS on x86-64 or ARM64. The game's own PowerPC code is translated ahead of time; there is no interpreter, JIT or emulator underneath.

> **No game data is included, and none ever will be.** You need your own copy of the game: the USA release, disc `GEZE8P`, revision 0, as an `.iso`, `.gcm` or `.ciso` image or a folder extracted from one. The game's code is generated from it on your own computer and stays in your build folder.

## Status

Early. The game boots and gets as far as the start of the first stage, in runs without a window:

- the start-up prompts, the title and the menus before a game;
- making a save on the memory card in slot A, and New Game;
- the opening movie (a module the game loads from the disc and links itself: `docs/design.md`);
- into stage 1 (`k_green1`), to its "LET'S GO".

Every check so far is a run with `--headless` (no window, GPU or sound) or `--offscreen` (drawn, but not shown), with the controller played by a script, read from logs and frame dumps on the developer's Windows PC. **None of it has been seen in a real window, heard, or played with a real controller.**

**Not done yet:**

- Anything after the start of stage 1: playing a stage, the other worlds, bosses, the battle mode for two to four players, the ending.
- Looking at it and listening to it on a real display; comparing pictures and sound with Dolphin.
- Enhancements. The runtime came from the Mario Kart: Double Dash!! recompilation with its wider pictures and frame rates above 59.94, but those hook Mario Kart's own code. Billy Hatcher's counterparts aren't written, so the picture is 4:3 at the game's own rate whatever the settings say.
- A player kit (the launcher and per-platform downloads the other Qilin recomps have): only the launcher's framework and its tests are here. For now you build from source.
- Measuring anything on a Raspberry Pi 4, or running on Linux, macOS or ARM64. The game has only been built and run on Windows x64 with MSVC. CI builds and tests everything except the game's own code (which needs the disc) on Windows, Linux and macOS.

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

- `--headless`: no window, GPU or sound; the game runs and its frames are waited for but not drawn.
- `--offscreen`: drawn by the GPU but not shown. With `BILLY_DUMP=<folder>`, every 60th frame shown is saved there as a PPM (`BILLY_DUMP_EVERY=<n>` changes the 60).
- `BILLY_INPUT="Start@30,A@32"` plays the first controller port from a script, in seconds of game time (`BILLY_INPUT2` to `BILLY_INPUT4` the other ports); `billyhatcher/src/input_map.hpp` has the whole syntax.

### Where things are kept

Everything lives in `qilin/billy` in your per-user application data (Windows: `%LOCALAPPDATA%\qilin\billy`):

- `billy.ini`: the settings, written with every key and its comments the first time the game runs. The settings menu changes it; any text editor works too.
- `card-a/`: the memory card in slot A, one `.gci` file per save. Slot B holds a card while a `card-b/` folder exists. `save-backups/` keeps the previous versions of each save.
- `billy.log` (and `billy.old.log`, the run before): send it with any bug report.

### Keys and the settings menu

The keyboard plays the first port (X is A, Z is B, Enter is Start, the arrow keys the stick); controllers take the ports in the order each first has a button pressed. Everything can be rebound.

| Key | What |
|---|---|
| F1 or Esc; Back + Start on a controller | The settings menu (the game pauses) |
| F3 | Frame times, top left |
| F9 | Capture the next frames for a bug report |
| F11 or Alt+Enter | Full screen |

The menu, carried over from the Mario Kart recompilation, has three pages: **Controls** (which controller plays which port, every control's inputs, dead zones, rumble, the console's reset button), **Display** (full screen, scaling, render resolution, SMAA, FSR 1, a CRT look, vsync, anisotropic filtering, colour depth, the graphics device) and **Game** (volume, sound device, the console's own settings, previous saves). Like the rest, it has only been tested offscreen and by unit tests.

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
build/qilin lift path/to/main.dol -o generated --plan data/GEZE8P/plan.tsv --movie-disc <image>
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
| `tools/player-kit/` | The shared launcher's framework and its tests |
| `docs/` | The design (`design.md`) and where the code came from (`provenance.md`) |

## Licence

This project's own code and documentation are under the [GNU General Public License, version 3](LICENSE). [`docs/provenance.md`](docs/provenance.md) says what came from where, and the licences of the dependencies CMake fetches.

This is an independent project with no affiliation with or endorsement from SEGA or Nintendo. Billy Hatcher and the Giant Egg itself, its code and data, belong to SEGA and are not covered by anything here: you need your own copy, and nothing built from it may be shared.
