# Source provenance and publication rules

## Where the code came from

The disc reader, PowerPC lifter, runtime primitives, tests and the shared launcher framework were taken from the sibling [Mario Kart: Double Dash!! QilinRecomp project](https://github.com/Qilin1066/MarioKartDD--QilinRecomp/tree/2722d51152526613d8e1dbef08ed3cda5daff1e2) under GPL-3.0. The Billy Hatcher disc identification and build setup were added on 29 November 2026.

The game's runtime, `billyhatcher/src`, and the platform layer in `host/` are Mario Kart QilinRecomp's host (its `mkdd/src` and `host/`, at revision [ef0772d](https://github.com/Qilin1066/MarioKartDD--QilinRecomp/tree/ef0772d70bd4c6ddce77162a7be2f49df0bac7a6)), seeded into this project on 1 December 2026 under GPL-3.0 and adapted to Billy Hatcher: the namespace `billy`, the `BILLY_*` environment variables, Billy Hatcher's addresses (carried over through the two builds' matching SDK functions and checked against Billy Hatcher's code), and what Billy Hatcher's SDK needs that Mario Kart's didn't (`docs/design.md`). The shaders' SPIR-V (`billyhatcher/src/shaders.inc`, `host/src/shaders.inc`, `host/src/post_shaders.inc`) was compiled by Mario Kart QilinRecomp's `tools/build_shaders.py` from the GLSL committed beside it.

The DSP lifter and core came from Mario Kart's [DSP sources](https://github.com/Qilin1066/MarioKartDD--QilinRecomp/tree/2722d51152526613d8e1dbef08ed3cda5daff1e2/recomp/src/dsp) and [host DSP core](https://github.com/Qilin1066/MarioKartDD--QilinRecomp/blob/2722d51152526613d8e1dbef08ed3cda5daff1e2/mkdd/src/dsp_core.hpp). Billy Hatcher's DSP microcode is read from the user's `main.dol` by address and fingerprint; the project ships no DSP firmware or generated microcode.

The experimental Android kit (`tools/player-kit/android.cmake`, `android/`, `android-builder/`, `package-android*.py`, `.github/workflows/player-kit-android.yml`, the tests `tools/tests/android*`) and the host's Android side are Mario Kart QilinRecomp's (at revision [318b410](https://github.com/Qilin1066/MarioKartDD--QilinRecomp/tree/318b410d0a7b84e915691e8c3c2ae9d76a8ecb79)), ported to this project on 11 December 2026 under GPL-3.0 and adapted to Billy Hatcher: its names, its disc and lift steps (the movie module), and touch controls of its own for a 3D platformer (`TouchLayout.java`, `billyhatcher/src/android_touch.cpp`, `touch.hpp`) in place of Mario Kart's driving ones.

REL header fields and relocation records (`recomp/src/rel.*`, the movie module) were cross-checked against [decomp-toolkit's REL reader](https://github.com/encounter/decomp-toolkit/blob/main/src/util/rel.rs). The source holds the supported module's fingerprint and the placement it is lifted at; the module itself and everything generated from it are read or produced in the local build.

Hardware facts (register layouts, command formats, timings) were checked against [YAGCD](https://www.gc-forever.com/yagcd/) and [Dolphin](https://github.com/dolphin-emu/dolphin)'s hardware models. Those are facts only: the code is this project's (and Mario Kart QilinRecomp's) own.

## Fetched at configure time

None of these is copied into the repository. CMake fetches each at a pinned version (by tag, commit or SHA-256) and builds it in; their sources and notices stay upstream. Keep the notices and meet the corresponding-source obligations when distributing binaries.

- [SDL3](https://github.com/libsdl-org/SDL) `release-3.4.20` (zlib): the window, input and sound output.
- [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers/blob/vulkan-sdk-1.4.363.0/LICENSE.md) (Apache-2.0 and MIT, as marked per file) and [volk](https://github.com/zeux/volk/blob/vulkan-sdk-1.4.363.0/LICENSE.md) (MIT), `vulkan-sdk-1.4.363.0`, in `CMakeLists.txt`.
- [Dear ImGui](https://github.com/ocornut/imgui/tree/c1aaac65e896a45f81f47a4d68f9959e0f86c859) (MIT): the settings menu.
- [SMAA](https://github.com/iryoku/smaa/tree/71c806a838bdd7d517df19192a20f0c61b3ca29d) (MIT; Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez) and [AMD FidelityFX FSR 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR/tree/a21ffb8f6c13233ba336352bdff293894c706575) (MIT): the tables and constants the picture's passes compile in, pinned in `host/shaders/post/third_party.txt`. Both are also in the repository in compiled form, as SPIR-V in `host/src/post_shaders.inc`.
- Dolphin's replacement fonts for the console's boot ROM, [`font_western.bin`](https://github.com/dolphin-emu/dolphin/blob/0f1ce0e1f42ae6f149405778457116abba87af72/Data/Sys/GC/font_western.bin) and [`font_japanese.bin`](https://github.com/dolphin-emu/dolphin/blob/0f1ce0e1f42ae6f149405778457116abba87af72/Data/Sys/GC/font_japanese.bin), made from Droid Sans, under Apache-2.0 ([`font-licenses.txt`](https://github.com/dolphin-emu/dolphin/blob/0f1ce0e1f42ae6f149405778457116abba87af72/Data/Sys/GC/font-licenses.txt), fetched beside it). `billyhatcher/billyhatcher.cmake` downloads both fonts and the licence at that commit, checks their SHA-256 values and compiles the fonts into the game as bytes. `__OSReadROM` serves them (`docs/design.md`). Nintendo's own ROM is never used.

## Third-party material in the source

- AMD FidelityFX Super Resolution 3.1.6 from the [AMD FidelityFX SDK v2.4.0](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) (MIT, `third_party/fsr3/LICENSE.txt`): its upscaler's and frame generation's shaders, compiled once with DXC to SPIR-V by `tools/fsr3_sdk.py` (pinned files and SHA-256s) and committed as `billyhatcher/src/fsr3/*_spirv.inc`, and their host logic ported in `billyhatcher/src/fsr3/`.
- The PowerPC floating-point estimate tables and code in `runtime/include/qilin/rt/cpu.hpp` adapt hardware measurements and formulas from Dolphin's [FloatUtils.cpp](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Common/FloatUtils.cpp). Copyright 2018 Dolphin Emulator Project, GPL-2.0-or-later.
- The floating-point test vectors in `recomp/tests/tests.cpp` use Dolphin's [FloatUtilsTest.cpp](https://github.com/dolphin-emu/dolphin/blob/master/Source/UnitTests/Common/FloatUtilsTest.cpp) and [TestValues.h](https://github.com/dolphin-emu/dolphin/blob/master/Source/UnitTests/Core/PowerPC/TestValues.h). Copyright 2018 and 2021 Dolphin Emulator Project, GPL-2.0-or-later. The combined project uses GPL version 3.

## Public repository and releases

Publish project source, synthetic tests, documentation, and original or appropriately licensed assets. Keep disc images, executable dumps, lifted game code and binaries, extracted game resources, symbol lists, frame dumps and screenshots, and internal SDK files out of commits, release assets and CI artifacts. Address constants and range tables for the one supported build (`billyhatcher/src/build.hpp`, `data/GEZE8P/plan.tsv`, the `kReplacements` tables) are fine. CI builds without a disc image and tests with synthetic fixtures.

Contributions that reuse other work must identify the upstream source and licence and preserve applicable notices. Use the game's name to describe compatibility and the Qilin icon for project branding.
