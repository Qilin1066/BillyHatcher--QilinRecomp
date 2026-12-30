#include "builds.hpp"

#include <cstdio>
#include <cstring>

#include "dol.hpp"
#include "sdk_match.hpp"

namespace qilin {

namespace {

// ---- GEZE8P, revision 0 (USA): pinned ----
// Every value is the one the runtime and the lifter kept as constants until
// v0.4.8 (billyhatcher/src/build.hpp and the replacement tables), found by
// reading the code (docs/design.md has how); recomp/tests/build_test.cpp checks
// some against that list, and with the disc that the shapes find each again.
// SDK names are the decomp's (notsofunny2k/BillyHatcherDecomp, CC0), or the
// SDK's where it names a function only by address.
constexpr Place kGeze8pPlaces[] = {
    // __start (80003154) and what it sets up and calls.
    {"__start", 0x80003154u, true},
    {"__init_registers", 0x800032B0u, true},
    {"__init_data", 0x80003340u, true},
    {"_rom_copy_info", 0x80005544u, false, "__init_data"},  // {rom, address, size}, size 0 ends
    {"_bss_init_info", 0x800055C8u, false, "__init_data"},  // {address, size}, size 0 ends
    {"_stack_addr", 0x802DD370u, false, "__init_registers"},
    {"_stack_end", 0x802CD36Cu, false, "__OSThreadInit"},  // the end of the BSS
    {"_SDA_BASE_", 0x802CB900u, false, "__init_registers"},
    {"_SDA2_BASE_", 0x802CE2E0u, false, "__init_registers"},
    // Where the arena starts when low memory gives none. OSInit (801D2258) takes the linker's
    // __ArenaLo (802DF380), then, with BI2's debug flag below 2 (a retail console: no debugger
    // attached), moves it down over the debugger's unused stack to (_db_stack_end + 31) & ~31
    // (801D229C). The heap, and with it where the game links its movie module, starts there.
    {"__ArenaLo", 0x802DD380u, false, "OSInit"},
    {"DBInit", 0x801D1DB4u, true},
    {"OSInit", 0x801D2154u, true},
    {"__init_user", 0x801D9CDCu, true},  // the static constructors (lifted)
    {"main", 0x8000EED8u, true},
    {"exit", 0x801FF434u, true},  // destructors, then _ExitProcess and PPCHalt (lifted)
    // What OSInit calls in libraries with replacements of their own.
    {"EXIInit", 0x8023DB40u, true},
    {"SIInit", 0x8023B390u, true},
    {"DVDInit", 0x801DC6B8u, true},
    {"__OSInitAudioSystem", 0x801D36F8u, true},  // lifted, over the DSP's registers (dsp.cpp)
    // OS globals (small data, r13-relative), from the code that reads them.
    {"__OSArenaLo", 0x802C4918u, false, "OSGetArenaLo"},         // r13 - 28648
    {"__OSArenaHi", 0x802C5D18u, false, "OSGetArenaHi"},         // r13 - 23528
    {"BootInfo", 0x802C5CC0u, false, "OSInit"},                  // r13 - 23616
    {"BI2DebugFlag", 0x802C5CC4u, false, "OSInit"},              // r13 - 23612
    {"__OSStartTime", 0x802C5CF8u, false, "OSGetResetButtonState"},  // r13 - 23560, 64 bits (OSInit sets it)
    {"__PADSpec", 0x802C5EECu, false, "PADSetSpec"},             // r13 - 23060 (OSInit sets it from BI2)
    {"__OSFpscrEnableBits", 0x802C4920u, false, "OSSetErrorHandler"},  // r13 - 28640 (OSCreateThread, 801D8DD4)
    {"__OSErrorTable", 0x80286DD0u, false, "OSSetErrorHandler"},       // [17]; OSCreateThread reads [16] (801D8D9C)
    {"OSGetArenaLo", 0x801D36B4u, true},
    {"OSGetArenaHi", 0x801D36ACu, true},
    // OSThread.c's own data (__OSThreadInit, 801D8624).
    {"__OSThreadInit", 0x801D8624u, true},
    {"DefaultThread", 0x802872B0u, false, "__OSThreadInit"},
    // The scheduler's own (threads.cpp publishes them): the run queues, one OSThreadQueue a priority;
    // the OSContext the idle loop runs in; the bits of the queues with a thread in them, the hint that
    // one was added since the last choice, and OSDisableScheduler's count (r13 - 23416, - 23412, - 23408).
    {"RunQueue", 0x80286E98u, false, "__OSThreadInit"},
    {"IdleContext", 0x802875C8u, false, "__OSThreadInit"},
    {"RunQueueBits", 0x802C5D88u, false, "__OSThreadInit"},
    {"RunQueueHint", 0x802C5D8Cu, false, "__OSThreadInit"},
    {"Reschedule", 0x802C5D90u, false, "__OSThreadInit"},
    // OSRtc.c's copy of the console's SRAM and its bookkeeping (__OSInitSram, 801D7A60).
    {"__OSInitSram", 0x801D7A60u, true},
    {"Scb", 0x80286E40u, false, "__OSInitSram"},
    // The AX microcode (qilin-dsp lift), handed to the DSP by __AXOutInitDSP.
    {"__AXOutInitDSP", 0x801E6BE0u, true},
    {"axDspSlave", 0x8026E900u, false, "__AXOutInitDSP"},  // 0x1EC0 bytes
    // The EABI runtime's and MSL's routines with native fast paths (kGeze8pMemory).
    {"__fill_mem", 0x8000543Cu, true},
    {"memcpy", 0x800054F4u, true},
    {"strncmp", 0x802076A0u, true},
    {"strlen", 0x8020797Cu, true},
    // dolphin/mtx's with native fast paths. (A release found by shape without one lifts it plainly, as it
    // does one whose bytes differ.)
    {"PSMTXCopy", 0x801D9D9Cu, true, {}, true},
    {"PSMTXConcat", 0x801D9DD0u, true, {}, true},
    {"PSMTXTransApply", 0x801DA290u, true, {}, true},
    {"PSMTXMultVec", 0x801DA704u, true, {}, true},
    // The game library's loops that turn a model's vertices, native too.
    {"turn_vertices", 0x8021387Cu, true, {}, true},
    {"turn_vertices_weighted", 0x80213990u, true, {}, true},
    {"turn_vertices_added", 0x80213ADCu, true, {}, true},

    // dolphin/db, dolphin/os (os.cpp)
    {"DBPrintf", 0x801D1E50u, true},
    {"OSGetConsoleType", 0x801D1FC8u, true},
    {"OSRegisterVersion", 0x801D2960u, true},
    {"InitializeUART", 0x8023E60Cu, true},
    {"WriteUARTN", 0x8023E714u, true},
    {"__TRK_write_console", 0x801FDA80u, true},
    {"__read_console", 0x801FDB3Cu, true},
    {"OSPanic", 0x801D47E4u, true},
    {"OSSetErrorHandler", 0x801D4910u, true},
    {"PPCMfmsr", 0x801D1CA0u, true},
    {"PPCMtmsr", 0x801D1CA8u, true},
    {"PPCSync", 0x801D1CD8u, true},
    {"PPCHalt", 0x801D1CE0u, true},
    {"PPCMfhid2", 0x801D1D6Cu, true},
    {"PPCMthid2", 0x801D1D74u, true},
    {"PPCMtwpar", 0x801D1D7Cu, true},
    {"OSDisableInterrupts", 0x801D583Cu, true},
    {"OSEnableInterrupts", 0x801D5850u, true},
    {"OSRestoreInterrupts", 0x801D5864u, true},
    {"__OSSetInterruptHandler", 0x801D5888u, true},
    {"__OSGetInterruptHandler", 0x801D58A4u, true},
    {"__OSMaskInterrupts", 0x801D5C04u, true},
    {"__OSUnmaskInterrupts", 0x801D5C8Cu, true},
    {"DCEnable", 0x801D398Cu, true},
    {"DCInvalidateRange", 0x801D39A0u, true},
    {"DCFlushRange", 0x801D39CCu, true},
    {"DCStoreRange", 0x801D39FCu, true},
    {"DCFlushRangeNoSync", 0x801D3A2Cu, true},
    {"DCStoreRangeNoSync", 0x801D3A58u, true},
    {"ICInvalidateRange", 0x801D3A84u, true},
    {"ICFlashInvalidate", 0x801D3AB8u, true},
    {"ICEnable", 0x801D3AC8u, true},
    {"LCEnable", 0x801D3BA8u, true},
    {"LCDisable", 0x801D3BE0u, true},
    {"OSSetCurrentContext", 0x801D4148u, true},
    {"OSGetCurrentContext", 0x801D41A4u, true},
    {"OSGetStackPointer", 0x801D4308u, true},
    {"OSClearContext", 0x801D4310u, true},
    {"OSRegisterResetFunction", 0x801D7138u, true},
    {"OSResetSystem", 0x801D7274u, true},
    {"OSGetResetCode", 0x801D752Cu, true},
    {"OSGetResetButtonState", 0x801D7650u, true},
    {"__OSReadROM", 0x801D7FE8u, true},
    {"__OSLockSram", 0x801D7B9Cu, true},
    {"__OSLockSramEx", 0x801D7BF8u, true},
    {"__OSUnlockSram", 0x801D7F90u, true},
    {"__OSUnlockSramEx", 0x801D7FB4u, true},
    {"__OSSyncSram", 0x801D7FD8u, true},
    {"OSGetSoundMode", 0x801D810Cu, true},
    {"OSSetSoundMode", 0x801D818Cu, true},
    // NTSC's SDK: the PAL one has OSGet/SetEuRgb60Mode in their place, and OSGetLanguage (sdk::pal_settings).
    {"OSGetProgressiveMode", 0x801D8230u, true, {}, true},
    {"OSSetProgressiveMode", 0x801D82A0u, true, {}, true},
    {"OSGetWirelessID", 0x801D8344u, true},
    {"OSSetWirelessID", 0x801D83C8u, true},
    {"OSGetGbsMode", 0x801D8474u, true},
    {"OSSetGbsMode", 0x801D84E4u, true},
    {"OSGetTime", 0x801D98B8u, true},
    {"OSGetTick", 0x801D98D0u, true},
    {"__OSGetSystemTime", 0x801D98D8u, true},
    {"OSTicksToCalendarTime", 0x801D9AD8u, true},
    // OSLink.c: the movie module (rel_module.cpp)
    {"OSLink", 0x801D664Cu, true},
    {"OSUnlink", 0x801D68A8u, true},
    // threads (threads.cpp)
    {"OSInitThreadQueue", 0x801D877Cu, true},
    {"OSGetCurrentThread", 0x801D878Cu, true},
    {"OSDisableScheduler", 0x801D8798u, true},
    {"OSEnableScheduler", 0x801D87D8u, true},
    {"__OSReschedule", 0x801D8CA4u, true},
    {"OSCreateThread", 0x801D8CD4u, true},
    {"OSExitThread", 0x801D8EBCu, true},  // also a new thread's return address (OSCreateThread, 801D8D60)
    {"OSCancelThread", 0x801D8FA0u, true},
    {"OSResumeThread", 0x801D915Cu, true},
    {"OSSuspendThread", 0x801D93E4u, true},
    {"OSSleepThread", 0x801D9554u, true},
    {"OSWakeupThread", 0x801D9640u, true},
    {"OSSetThreadPriority", 0x801D9744u, true},
    {"OSGetThreadPriority", 0x801D9804u, true},
    {"OSInitAlarm", 0x801D298Cu, true},
    {"OSCreateAlarm", 0x801D29D8u, true},
    {"OSSetAlarm", 0x801D2C38u, true},
    {"OSCancelAlarm", 0x801D2CA0u, true},
    {"AlarmQueue", 0x802C5D00u, false, "OSInitAlarm"},  // OSAlarm.c's queue (head, tail): r13 - 23552
    // dolphin/dvd (dvd.cpp)
    {"DVDConvertPathToEntrynum", 0x801DBE18u, true},
    {"DVDOpen", 0x801DC10Cu, true},
    {"DVDClose", 0x801DC1D4u, true},
    {"DVDReadAsyncPrio", 0x801DC41Cu, true},  // (the decomp's DVDReadAsync: the SDK's macro over it)
    {"DVDReadPrio", 0x801DC50Cu, true},       // (the decomp's DVDRead)
    {"DVDGetTransferredSize", 0x801DC648u, true},
    {"DVDGetCommandBlockStatus", 0x801DE6F0u, true},
    {"DVDGetDriveStatus", 0x801DE73Cu, true},
    {"DVDCancelAsync", 0x801DE848u, true},
    {"DVDCancel", 0x801DEAC4u, true},
    {"DVDGetCurrentDiskID", 0x801DEB94u, true},
    {"DVDCheckDisk", 0x801DEB9Cu, true},
    // dolphin/vi (vi.cpp)
    {"VISetPostRetraceCallback", 0x801DF71Cu, true},
    {"VIInit", 0x801DFA00u, true},
    {"VIWaitForRetrace", 0x801DFEB0u, true},
    {"VIConfigure", 0x801E0378u, true},
    {"VIFlush", 0x801E0BA0u, true},
    {"VISetNextFrameBuffer", 0x801E0CD0u, true},
    {"VISetBlack", 0x801E0D3Cu, true},
    {"VIGetRetraceCount", 0x801E0DB8u, true},
    {"VIGetNextField", 0x801E0E64u, true},
    {"VIGetCurrentLine", 0x801E0F00u, true},
    {"VIGetTvFormat", 0x801E0F98u, true},
    {"VIGetDTVStatus", 0x801E1000u, true, {}, true},  // NTSC's SDK (the component cable)
    // dolphin/pad and si (pad.cpp)
    {"PADReset", 0x801E1DCCu, true},
    {"PADRecalibrate", 0x801E1ECCu, true},
    {"PADInit", 0x801E1FD0u, true},
    {"PADRead", 0x801E21E8u, true},
    {"PADControlAllMotors", 0x801E2594u, true},
    {"PADControlMotor", 0x801E264Cu, true},
    {"PADSetSpec", 0x801E26F0u, true},
    {"SIBusy", 0x8023AC14u, true},
    {"SIIsChanBusy", 0x8023AC34u, true},
    {"SIEnablePollingInterrupt", 0x8023B158u, true},  // (static: SIRegisterPollingHandler's and SIUnregisterPollingHandler's)
    {"SIRegisterPollingHandler", 0x8023B200u, true},
    {"SIUnregisterPollingHandler", 0x8023B2C8u, true},
    {"SIDisablePolling", 0x8023B8FCu, true},
    {"SITransfer", 0x8023BBFCu, true},
    {"SIGetType", 0x8023C118u, true},
    {"SIGetTypeAsync", 0x8023C310u, true},
    {"SIProbe", 0x8023C5B8u, true},
    {"SISetSamplingRate", 0x8023C5E4u, true},
    {"SIRefreshSamplingRate", 0x8023C6DCu, true},
    // dolphin/ar (ar.cpp)
    {"ARRegisterDMACallback", 0x801E39C0u, true},
    {"ARStartDMA", 0x801E3A04u, true},
    {"ARAlloc", 0x801E3AF4u, true},
    {"ARFree", 0x801E3B5Cu, true},
    {"ARInit", 0x801E3BD0u, true},
    // dolphin/card (card.cpp)
    {"CARDInit", 0x801EA1A0u, true},
    {"CARDGetResultCode", 0x801EA3A8u, true},
    {"CARDFreeBlocks", 0x801EA3D8u, true},
    {"CARDCheckExAsync", 0x801ECA44u, true},
    {"CARDCheckAsync", 0x801ECFD4u, true},
    {"CARDProbeEx", 0x801ED0C8u, true},
    {"CARDMountAsync", 0x801ED78Cu, true},
    {"CARDUnmount", 0x801ED9C8u, true},
    {"__CARDFormatRegionAsync", 0x801EDBB8u, true},
    {"CARDFormatAsync", 0x801EE210u, true},
    {"CARDOpen", 0x801EE6CCu, true},
    {"CARDClose", 0x801EE7E8u, true},
    {"CARDCreateAsync", 0x801EE974u, true},
    {"CARDReadAsync", 0x801EEE7Cu, true},
    {"CARDWriteAsync", 0x801EF1E0u, true},
    {"CARDDeleteAsync", 0x801EF398u, true},
    {"CARDGetStatus", 0x801EF6A0u, true},
    {"CARDSetStatusAsync", 0x801EF7B4u, true},
    // dolphin/exi (exi.cpp)
    {"EXIGetID", 0x8023E020u, true},
    // dolphin/gx and dolphin/mtx (mtxtag.cpp, enhance.cpp)
    {"GXLoadPosMtxImm", 0x801F7A6Cu, true},
    {"C_MTXLightPerspective", 0x801DA638u, true},  // (out r3, fov f1, aspect f2, scale and offset f3-f6)

    // The game's own: the plan's wraps (vi.cpp, enhance.cpp, mtxtag.cpp) and what they read.
    // "Ask about progressive scan?" (called once at start-up, from 8000F0F8) and its yes (vi.cpp).
    {"game_AskProgressive", 0x8000F59Cu, true, {}, true},
    {"game_ProgressiveYes", 0x8016C1F0u, true, {}, true},
    {"game_SetPerspective", 0x8020CD80u, true},  // (fov r3, aspect f1, near f2, far f3)
    {"game_InView", 0x800070E0u, true},          // (cameras r3, point r4, view point out r5, depth f1, radius f2)
    {"game_LifeBar", 0x8004C128u, true},         // (bar r3, point r4, f1, its width f2): 1 if shown
    {"game_Doorways", 0x8004FEA8u, true},        // (frustum out r3, fov r4, aspect f1, near f2, far f3)
    {"game_LookAt", 0x8020CC6Cu, true},          // the camera's look-at, into the current matrix
    {"game_LockOnCursor", 0x800308D4u, true},    // the lock-on cursor's draw (a virtual function: r3 the cursor)
    // GXLoadPosMtxImm's call sites that draw many things of a kind (mtxtag.cpp: + the call's return offset).
    {"game_DrawModel", 0x802132DCu, true},          // + 0x28: the model, r3 kept in r30
    {"game_SkinModel", 0x80211B1Cu, true},          // + 0x3C: the model, r3 kept in r29
    {"game_ScreenSpaceMatrix", 0x80217248u, true},  // + 0xC8: the 2D's screen-space matrix load
    // The game's data: the cameras' block and the render mode (pointers in the small data),
    // the matrix stack's current level, the first player's position.
    {"game_CameraBlockReader", 0x80006EA0u, true},
    {"game_Cameras", 0x802C4B40u, false, "game_CameraBlockReader"},  // r13 - 0x6DC0
    {"game_RenderMode", 0x802C61BCu, false, "game_LifeBar"},
    {"game_MatrixCurrent", 0x802C6200u, false, "game_LookAt"},
    {"game_PlayerPositionReader", 0x8000FF30u, true},
    {"game_PlayerPosition", 0x80279800u, false, "game_PlayerPositionReader"},  // x, y, z
};

// The EABI runtime's memcpy and __fill_mem in .init, MSL's strlen and strncmp (native_memory.hpp's helpers);
// the SDK's matrix routines (native_math.hpp's; PSMTXConcat's with where it has its (0, 1)).
constexpr MemoryRoutine kGeze8pMemory[] = {
    {"memcpy", 0x50, "2ae30d938e412adf2364d7d2c9768f1b36c4b0bcefaf934345ec62b428b2a046", "try_native_memcpy_2007"},
    {"__fill_mem", 0xB8, "d1f1a1fe917b2c7bb44a8a2f9e7aaccd8c0cd1849e5fb616f027fb22bb86ae12", "try_native_fill_mem"},
    {"strlen", 0x1C, "f8cf423851b3f901e72543ecac5969160cea3203626e88837cd2e95a99ea1214", "try_native_strlen"},
    {"strncmp", 0x40, "10a88a049802c818d02f78e064c71a7de5f4dfe35471d89219458037c3d56382", "try_native_strncmp"},
    {"PSMTXCopy", 0x34, "16a1071dcfbc5fc2775a7b929ee6903ac5ab4d946af9119d57f5c8b823f41df1", "try_native_mtx_copy"},
    {"PSMTXConcat", 0xCC, "49fb3e93cddbda09d1bbe7bdd8049cba8281ff9a6a030c22c45bc38b1b2bbcc1", "try_native_mtx_concat<0x802C4938u>"},
    {"PSMTXTransApply", 0x4C, "282352ff267e0d5e83043d89188bc46363fe127380a6eb5414487ff0da6072f7", "try_native_mtx_trans_apply"},
    {"PSMTXMultVec", 0x54, "0e86b49668bd9172bfd1256aa2842a4326032efab48cb6b8df58523a63992e78", "try_native_mtx_mult_vec"},
    {"turn_vertices", 0x114, "2a2bb42731720b0adeb6e205dad6f99b7294dd8af18db4a73f5f9a0f1f11af72", "try_native_turn<{}>"},
    {"turn_vertices_weighted", 0x14C, "b83838376c5ae795befaae18e977b0e650600bf2ea0e9104308f9bb441845568", "try_native_turn_weighted<{}>"},
    {"turn_vertices_added", 0x1B4, "bc0b5acf6bcbc7393bf601363159a11de262afbeea37da0fc4a26126298768a4", "try_native_turn_added<{}>"},
};

// The movie module's: a frame's colours (native_math.hpp), with where its tables and its alpha are.
constexpr MemoryRoutine kGeze8pMovie[] = {
    {"movie_colours", 0x4E0, "666e0414ba0cd7c2666f3bfdd75c88fbc650a1db5590d7f5d00349131c6e6568", "try_native_movie_colours<{}, 0x808DB040u, 0x80F22A28u>"},
};

// The OS's language codes, one bit each (builds.hpp).
constexpr uint8_t kEnglish = 1u << 0;
constexpr uint8_t kPalLanguages = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4;  // English, German, French, Spanish, Italian

constexpr Build kBuilds[] = {
    {
        .disc_id = "GEZE8P",
        .revision = 0,
        .title = "Billy Hatcher and the Giant Egg (USA)",
        // recomp/src/dol.cpp's known build (identify): build_test.cpp checks they agree.
        .sha256 = "15bc2615652c19624cf9c4ec9ddf97288f1bb335ed5bcf388cc647db13b7992f",
        .source = "pinned: played and checked",
        .places = kGeze8pPlaces,
        .memory_routines = kGeze8pMemory,
        .video = Video::Ntsc,
        .japanese = false,
        .languages = kEnglish,  // English only
        .default_language = 0,
        .card_game_codes = "GEZE GEZP GEZJ",
        .movie_sha256 = "975f22daf14337f79133478412659a4f4b5f863c79a33181f3e50d685fbbaf46",
        .movie_routines = kGeze8pMovie,
    },
    {
        .disc_id = "GEZP8P",
        .revision = 0,
        .title = "Billy Hatcher and the Giant Egg (Europe)",
        .sha256 = "",
        .source = "found by shape: GEZE8P's places found again in its own main.dol (sdk_match); experimental",
        .places = {},
        .memory_routines = {},
        .video = Video::Pal,  // 50 Hz, or 60 (EuRGB60) by the settings
        .japanese = false,
        .languages = kPalLanguages,
        .default_language = 0,
        .card_game_codes = "GEZE GEZP GEZJ",
        .movie_sha256 = "",
    },
    {
        .disc_id = "GEZJ8P",
        .revision = 0,
        .title = "Giant Egg: Billy Hatcher no Daibouken (Japan)",
        .sha256 = "",
        .source = "found by shape: GEZE8P's places found again in its own main.dol (sdk_match); experimental",
        .places = {},
        .memory_routines = {},
        .video = Video::Ntsc,
        .japanese = true,  // its text in the IPL's Shift JIS font
        .languages = kEnglish,  // (the code a Japanese console reports)
        .default_language = 0,
        .card_game_codes = "GEZE GEZP GEZJ",
        .movie_sha256 = "",
    },
};
static_assert(!kBuilds[0].sha256.empty() && kBuilds[1].sha256.empty() && kBuilds[2].sha256.empty(),
              "GEZE8P is pinned, GEZP8P and GEZJ8P are found by shape");

const Build* g_running = nullptr;

void hex(std::string& out, uint32_t v) {
    char s[16];
    std::snprintf(s, sizeof s, "%08X", static_cast<unsigned>(v));
    out += s;
}

}  // namespace

const Place* Build::place(std::string_view name) const {
    for (const Place& p : places)
        if (p.name == name) return &p;
    return nullptr;
}

uint32_t Build::address(std::string_view name) const {
    const Place* p = place(name);
    return p ? p->address : 0;
}

bool Build::shares_card_file(const uint8_t* game_and_maker, std::string_view own_maker) const {
    if (own_maker.size() != 2 || std::memcmp(game_and_maker + 4, own_maker.data(), 2) != 0) return false;
    for (size_t at = 0; at + 4 <= card_game_codes.size(); at += 5)
        if (std::memcmp(game_and_maker, card_game_codes.data() + at, 4) == 0) return true;
    return false;
}

std::span<const Build> builds() { return kBuilds; }

const Build* build_for(std::string_view sha256_hex) {
    if (!sha256_hex.empty())
        for (const Build& b : kBuilds)
            if (b.sha256 == sha256_hex) return &b;
    return nullptr;
}

const Build* build_for(const Dol& dol) { return build_for(dol.sha256); }

const Build* region_for(std::string_view disc_id, unsigned revision) {
    for (const Build& b : kBuilds)
        if (b.disc_id == disc_id && b.revision == revision) return &b;
    return nullptr;
}

std::optional<Build> candidate_for(std::string_view disc_id, unsigned revision) {
    if (const Build* exact = region_for(disc_id, revision)) return *exact;
    const Build* region = region_for(disc_id, 0);
    if (!region) return std::nullopt;
    Build candidate = *region;
    candidate.revision = revision;
    candidate.sha256 = {};
    candidate.movie_sha256 = {};
    candidate.places = {};
    candidate.memory_routines = {};
    candidate.source = "an experimental revision found by shape";
    return candidate;
}

const Build& pinned_build() { return kBuilds[0]; }

uint32_t FoundBuild::anchor(uint32_t pinned_address) const {
    for (size_t i = 0; i < anchor_from.size(); ++i)
        if (anchor_from[i] == pinned_address) return anchor_to[i];
    return 0;
}

FoundBuild find_by_shape(const Build& region, const Dol& dol) {
    FoundBuild out;
    out.build = region;
    const sdk::Result r = sdk::match(dol);
    if (!r.problem.empty()) {
        out.problem = r.problem;
        return out;
    }
    // Every place of the pinned build, in its order, where the shapes found it.
    for (const Place& p : pinned_build().places) {
        const uint32_t a = r[p.name];
        if (a) out.places.push_back({p.name, a, p.code, p.witness, p.optional});
        else if (!p.optional) out.missing.push_back(p.name);
    }
    // What only PAL's SDK has: beside the sound mode's functions, before the wireless pads'.
    for (const auto& [name, a] : sdk::pal_settings(dol, r["OSGetSoundMode"], r["OSGetSoundMode"], r["OSGetWirelessID"]))
        out.places.push_back({name, a, true});
    for (const auto& [from, to] : r.anchors) {
        out.anchor_from.push_back(from);
        out.anchor_to.push_back(to);
    }
    for (const MemoryRoutine& m : pinned_build().memory_routines) out.memory_routines.push_back(m);
    out.build.places = out.places;
    out.build.memory_routines = out.memory_routines;
    return out;
}

std::string describe_missing(const FoundBuild& found) {
    if (!found.problem.empty()) return found.problem;
    if (found.missing.empty()) return {};
    std::string text = std::to_string(found.missing.size()) + " of the places the port needs weren't found by the shape of " +
                       std::string(pinned_build().disc_id) + "'s code:";
    for (const std::string_view m : found.missing) text += " " + std::string(m);
    return text;
}

const Build* running_build() { return g_running; }
void set_running_build(const Build& build) { g_running = &build; }

std::string verify_build(const Build& build, const Dol& dol, const std::function<bool(uint32_t)>& is_function) {
    std::string problems;
    auto line = [&](const std::string& s) { problems += s + "\n"; };
    const uint32_t r13 = build.address("_SDA_BASE_"), r2 = build.address("_SDA2_BASE_");

    // __init_registers: lis rD,hi then ori rD,rD,lo for r1, r2 and r13.
    if (const uint32_t init = build.address("__init_registers"); init && dol.mapped(init, 0x90)) {
        uint32_t found[32] = {};
        bool seen[32] = {};
        for (uint32_t a = init; a + 8 <= init + 0x90; a += 4) {
            const uint32_t lis = dol.u32(a), ori = dol.u32(a + 4), d = lis >> 21 & 31;
            const bool is_lis = (lis >> 26) == 15 && (lis >> 16 & 31) == 0;
            const bool is_ori = (ori >> 26) == 24 && (ori >> 21 & 31) == d && (ori >> 16 & 31) == d;
            if (!is_lis || !is_ori || seen[d] || (d != 1 && d != 2 && d != 13)) continue;
            seen[d] = true;
            found[d] = (lis & 0xFFFFu) << 16 | (ori & 0xFFFFu);
        }
        const struct {
            unsigned reg;
            const char* place;
        } registers[] = {{1, "_stack_addr"}, {2, "_SDA2_BASE_"}, {13, "_SDA_BASE_"}};
        for (const auto& r : registers) {
            std::string s = "__init_registers: r" + std::to_string(r.reg) + " ";
            if (!seen[r.reg]) line(s + "is set by no lis/ori pair");
            else if (found[r.reg] != build.address(r.place)) {
                s += "is ";
                hex(s, found[r.reg]);
                s += std::string(", the description's ") + r.place + " ";
                hex(s, build.address(r.place));
                line(s);
            }
        }
    } else {
        line("__init_registers is missing or outside main.dol");
    }

    // __start's calls (a bl each, but exit's: __start ends with a b to it).
    if (const uint32_t start = build.address("__start"); start && dol.mapped(start, 0x15C)) {
        for (const char* callee : {"DBInit", "OSInit", "__init_user", "main", "exit"}) {
            const uint32_t to = build.address(callee);
            bool called = false;
            for (uint32_t a = start; a < start + 0x15C && !called; a += 4) {
                const uint32_t w = dol.u32(a);
                if ((w >> 26) != 18 || (w & 2u) != 0) continue;  // bl, or b (exit is its tail call)
                uint32_t li = w & 0x03FFFFFCu;
                if (li & 0x02000000u) li |= 0xFC000000u;
                called = a + li == to;
            }
            if (!called) {
                std::string s = std::string("__start: no bl to ") + callee + " (";
                hex(s, to);
                line(s + ")");
            }
        }
    } else {
        line("__start is missing or outside main.dol");
    }

    for (const Place& p : build.places) {
        if (p.code) {
            if (!dol.mapped(p.address, 4) || !is_function(p.address)) {
                std::string s = std::string(p.name) + " (";
                hex(s, p.address);
                line(s + ") is not the start of a function");
            }
            continue;
        }
        if (p.witness.empty()) continue;
        const Place* w = build.place(p.witness);
        if (!w || !w->code) {
            line(std::string(p.name) + ": its witness " + std::string(p.witness) + " is no function of the description");
            continue;
        }
        // The witness's code, to the next function.
        uint32_t end = w->address + 4;
        while (end - w->address < 0x4000 && dol.mapped(end, 4) && !is_function(end)) end += 4;
        bool referred = false;
        for (const auto& [pc, to] : sdk::references(dol, w->address, end, r13, r2)) {
            const int64_t delta = int64_t{p.address} - int64_t{to};
            referred = referred || (delta > -256 && delta < 256);
        }
        if (!referred) {
            std::string s = std::string(p.name) + " (";
            hex(s, p.address);
            line(s + ") isn't referred to by " + std::string(p.witness) + "'s code");
        }
    }
    return problems;
}

}  // namespace qilin
