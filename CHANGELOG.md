# Changelog

## [Unreleased]

- Lift the FPSCR accesses used by startup. The native boot probe now reaches L2 cache setup.
- Lift MSR, HID0, and HID2 accesses used by native GameCube startup. The boot probe now reaches floating-point setup.

## [0.1.0]

- Added the C++23 GameCube disc reader, USA disc validation, PowerPC lifter, and runtime primitives.
- Added a local boot probe that compiles the lifted game code and runs the DOL entry point.
- Added a Vulkan 1.3 device and command-submission probe.
- Added disc-free core, differential, and shared launcher tests.
