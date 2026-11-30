# BillyHatcher--QilinRecomp

An ahead-of-time recompilation project for **Billy Hatcher and the Giant Egg** (GameCube). The target is native C++23 and a Vulkan 1.3 renderer on 64-bit Windows, Linux, and macOS.

The supported input for development is the USA disc, `GEZE8P`, revision 0. Use a disc dump you are legally entitled to make and use, as `.iso`, `.gcm`, or standard `.ciso`. Game data and generated game code stay in your local build.

## Current status

The USA executable has 15,605 discovered PowerPC functions. The boot build lifts 15,557 functions directly, wraps one lifted function, replaces seven with native functions, and reports 40 stubs. Booted from the USA disc image, the Windows native probe starts the game’s worker threads, decodes GX setup, and completes its first 640 × 480 framebuffer copy through Vulkan. Video interrupts wake the guest from its initial thread wait. With a local Western font, the probe passes the IPL font read and renders the textured startup sequence and the first direct-color quad to the offscreen Vulkan framebuffer. It stops at a later TEV combiner program. The extracted DOL reaches an unsupported Expansion Interface (EXI) transfer. The framebuffer is offscreen and the game is not yet playable.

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

The generated PowerPC and DSP C++ is in `build/billyhatcher/lifted/`. The boot probe compiles those files locally, loads the DOL into mapped guest memory, and runs its lifted entry point until an unsupported operation is reached.

```sh
cmake --build build --config Release --target billyhatcher_boot_probe
build/billyhatcher_boot_probe "/path/to/disc.ciso"
```

For the boot probe's Western font read, use a local copy of Dolphin's Apache-2.0 [replacement font](https://github.com/dolphin-emu/dolphin/blob/master/Data/Sys/GC/font_western.bin) and keep its [license](https://github.com/dolphin-emu/dolphin/blob/master/Data/Sys/GC/font-licenses.txt) with the file.

```sh
build/billyhatcher_boot_probe "/path/to/disc.ciso" --western-font "/path/to/font_western.bin"
```

The disc-image path populates boot memory with the disc header, BI2, and file table. The probe still accepts `build/billyhatcher/main.dol` for DOL-only diagnostics. See [the design targets](docs/design.md) for the runtime work and performance goals.

## License and provenance

The project source is distributed under [GPL-3.0](LICENSE). See [source provenance and publication rules](docs/provenance.md) for upstream credits and dependency licenses.

This is an independent project with no affiliation with or endorsement from SEGA or Nintendo. The game name identifies the intended disc.
