# BillyHatcher--QilinRecomp

An ahead-of-time recompilation project for **Billy Hatcher and the Giant Egg** (GameCube). The target is native C++23 and a Vulkan 1.3 renderer on 64-bit Windows, Linux, and macOS.

The supported input for development is the USA disc, `GEZE8P`, revision 0. Use a disc dump you are legally entitled to make and use, as `.iso`, `.gcm`, or standard `.ciso`. Game data and generated game code stay in your local build.

## Current status

The USA main DOL and movie module have 16,374 discovered PowerPC functions together. The boot build lifts 16,327 functions directly, wraps two, replaces seven with native functions, and reports 38 stubs. With a local Western font, the Windows boot probe verifies and runs the native movie module and renders the startup quads offscreen through Vulkan, including RGBA6 draws with constant destination alpha. The probe renders lit triangle lists and strips from GX display lists, including fixed-point vertex formats, and runs the startup DSP voice decoders and native AX mixer. The probe renders indirect framebuffer texturing, reads back depth through the GameCube EFB aperture and runs continuously until its configured deadline. In a 90-second Windows run it processed 768,997 draws and 882 external framebuffer copies using 12,995 Vulkan submissions. The Vulkan probe verifies the projected I4 texture stage with synthetic geometry. During USA startup the guest supplies a texture matrix with non-finite values for that stage. The probe logs the matrix and draws the base surface. The extracted DOL reaches an unsupported Expansion Interface (EXI) transfer. The Windows probe can display and play audio from the opening scene. The windowed probe completed a 95-second USA run with 898 presented frames and 923,680 samples per audio channel queued. An offscreen USA disc run reached the title screen and advanced into the menu after scripted Start presses. The menu uses GX palettes and signed fixed-point texture coordinates, and the startup Memory Card Slot A dialogue renders with readable text. Gameplay progression remains unverified.

## Build and test

Use CMake 3.25 or newer, Git, and a C++23 toolchain with `std::expected`, `std::format`, and `std::print`. The toolchains used by the CI setup are Visual Studio, GCC 14, and Apple Clang. Configuration fetches pinned Vulkan-Headers and Volk revisions. To build the disc and recompiler tools without those dependencies, configure with `-DQILIN_VULKAN=OFF`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Run `qilin-vulkan` with a Vulkan 1.3 driver to exercise the boot renderer's offscreen textured draw, copy, rectangular clear, and pixel readback. On macOS this requires a Vulkan loader and MoltenVK. Tests run without a game disc or Vulkan device.

## Analyze a disc and lift its code

With a single-config build, the tools are directly under `build/`. Visual Studio places them under `build/Release/` with the `.exe` suffix.

```sh
build/qilin identify "/path/to/disc.ciso" --json
build/qilin-disc info "/path/to/disc.ciso" --json
cmake -S . -B build -DQILIN_DISC_IMAGE="/path/to/disc.ciso"
cmake --build build --config Release --target billyhatcher_lift
build/qilin coverage build/billyhatcher/main.dol
```

The generated PowerPC and DSP C++ is in `build/billyhatcher/lifted/`. The local build reads the DOL and `movie_module.rel` from the disc. The boot probe starts the lifted DOL in mapped guest memory. When the guest links the movie module, the probe verifies its relocated code before entering the native prolog.

```sh
cmake --build build --config Release --target billyhatcher_boot_probe
build/billyhatcher_boot_probe "/path/to/disc.ciso"
```

For the boot probe's Western font read, use a local copy of Dolphin's Apache-2.0 [replacement font](https://github.com/dolphin-emu/dolphin/blob/master/Data/Sys/GC/font_western.bin) and keep its [license](https://github.com/dolphin-emu/dolphin/blob/master/Data/Sys/GC/font-licenses.txt) with the file.

```sh
build/billyhatcher_boot_probe "/path/to/disc.ciso" --western-font "/path/to/font_western.bin"
```

Use `--seconds N` to extend the 20-second diagnostic run. Add `--stop-after-xfb N` to exit successfully once the target framebuffer copy completes. On Windows, `--display window` opens the Vulkan window and uses connected XInput controllers. `--audio on` enables Windows PCM output. The probe can save its last complete frame locally with `--capture-xfb build/last-frame.ppm`. Repeat `--capture-at N:FILE` to capture specific XFB copies during the same run. Repeat `--press-at N:BUTTON` to schedule test presses on controller port 1 at selected XFB copies. Supported buttons are `Start`, `A`, `B`, `X`, `Y`, `Left`, `Right`, `Down` and `Up`. Append `:FRAMES` to hold a button for more than the default two XFB copies.

The disc-image path populates boot memory with the disc header, BI2, and file table. The probe still accepts `build/billyhatcher/main.dol` for DOL-only diagnostics. See [the design targets](docs/design.md) for the runtime work and performance goals.

## License and provenance

The project source is distributed under [GPL-3.0](LICENSE). See [source provenance and publication rules](docs/provenance.md) for upstream credits and dependency licenses.

This is an independent project with no affiliation with or endorsement from SEGA or Nintendo. The game name identifies the intended disc.
