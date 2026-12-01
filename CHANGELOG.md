# Changelog

## [Unreleased]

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
