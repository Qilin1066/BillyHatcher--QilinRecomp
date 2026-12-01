// Addresses in the supported build: Billy Hatcher and the Giant Egg (USA), GameCube,
// disc GEZE8P revision 0 (recomp/src/dol.cpp). The SDK addresses were carried over
// from Mario Kart QilinRecomp by matching the two builds' SDK functions; each was
// then checked against Billy Hatcher's own code.
// Everything that names a place in the game's code or data is here, found by
// reading the code (each line names the function or instruction it was found in).
#pragma once

#include <cstdint>

namespace billy::build {

inline constexpr char kDiscId[] = "GEZE8P";

// __start (80003154) and what it calls.
inline constexpr uint32_t kStackTop = 0x802DD370u;     // _stack_addr, set by __init_registers (800032B0)
inline constexpr uint32_t kStackEnd = 0x802CD36Cu;     // _stack_end: the end of the BSS (__OSThreadInit, 801D86AC)
inline constexpr uint32_t kSdaBase2 = 0x802CE2E0u;     // r2, _SDA2_BASE_
inline constexpr uint32_t kSdaBase = 0x802CB900u;      // r13, _SDA_BASE_
inline constexpr uint32_t kRomCopyInfo = 0x80005544u;  // __rom_copy_info: {rom, address, size}, size 0 ends (__init_data, 80003340)
inline constexpr uint32_t kBssInitInfo = 0x800055C8u;  // __bss_init_info: {address, size}, size 0 ends
inline constexpr uint32_t kDBInit = 0x801D1DB4u;       // replaced (os.cpp)
inline constexpr uint32_t kOSInit = 0x801D2154u;       // replaced (os.cpp)
inline constexpr uint32_t kInitUser = 0x801D9CDCu;     // __init_user: the static constructors (lifted)
inline constexpr uint32_t kMain = 0x8000EED8u;         // main(argc, argv)
inline constexpr uint32_t kExit = 0x801FF434u;         // exit(status): destructors, then _ExitProcess and PPCHalt (lifted)

// What OSInit (801D2154) calls in libraries with replacements of their own.
inline constexpr uint32_t kEXIInit = 0x8023DB40u;
inline constexpr uint32_t kSIInit = 0x8023B390u;
inline constexpr uint32_t kDVDInit = 0x801DC6B8u;
inline constexpr uint32_t kInitAudioSystem = 0x801D36F8u;  // __OSInitAudioSystem: lifted, over the DSP's registers (dsp.cpp)

// OS globals (small data, r13-relative), from the code that reads them.
inline constexpr uint32_t kArenaLo = kSdaBase - 28648;          // __OSArenaLo (OSGetArenaLo, 801D36B4: lifted)
inline constexpr uint32_t kArenaHi = kSdaBase - 23528;          // __OSArenaHi (OSGetArenaHi, 801D36AC: lifted)
inline constexpr uint32_t kBootInfo = kSdaBase - 23616;         // BootInfo: 0x80000000 (OSInit)
inline constexpr uint32_t kBi2DebugFlag = kSdaBase - 23612;     // BI2DebugFlag: a pointer to BI2's debug flag (OSInit)
inline constexpr uint32_t kStartTime = kSdaBase - 23560;        // __OSStartTime, 64 bits (OSInit)
inline constexpr uint32_t kPadSpec = kSdaBase - 23060;          // __PADSpec, from BI2 +0x24 (OSInit)
inline constexpr uint32_t kFpscrEnableBits = kSdaBase - 28640;  // __OSFpscrEnableBits (OSCreateThread, 801D8DD4)
inline constexpr uint32_t kErrorTable = 0x80286DD0u;            // __OSErrorTable[17] (OSCreateThread reads [16], 801D8D9C)

// Where the arena starts when low memory gives none. OSInit (801D2258) takes the
// linker's __ArenaLo (802DF380), then, with BI2's debug flag below 2 (a retail console:
// no debugger attached), moves it down over the debugger's unused stack to
// (_db_stack_end + 31) & ~31 (801D229C). The heap, and with it where the game links its
// movie module, starts there.
inline constexpr uint32_t kArenaLoValue = 0x802DD380u;

// OSThread.c's own data (__OSThreadInit, 801D8624).
inline constexpr uint32_t kDefaultThread = 0x802872B0u;  // DefaultThread
inline constexpr uint32_t kOSExitThread = 0x801D8EBCu;   // a new thread's return address (OSCreateThread, 801D8D60)

// OSRtc.c's copy of the console's SRAM and its bookkeeping (__OSInitSram, 801D7A60):
// 64 bytes, then offset +0x40, enabled +0x44, locked +0x48, sync +0x4C.
inline constexpr uint32_t kSramControl = 0x80286E40u;

}  // namespace billy::build
