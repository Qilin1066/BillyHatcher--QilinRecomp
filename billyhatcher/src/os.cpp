// The OS library's replacements (dolphin/os, base, db, and the debug UART of
// exi): start-up, arenas, interrupts, caches, time, SRAM, reset. Arguments
// arrive in r3..., results go in r3 (and r4 for 64-bit values), as the EABI
// passes them.
#include "os.hpp"
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "audio.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <cstring>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include "boot.hpp"
#include "build.hpp"
#include "card.hpp"
#include "guest_clock.hpp"
#include "input.hpp"
#include "priority.hpp"
#include "threads.hpp"
#include "qilin/rt/pause.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

// The ROM font's bytes (ipl_font.cpp, generated at configure time).
extern const uint8_t kWesternFont[];
extern const size_t kWesternFontSize;
extern const uint8_t kJapaneseFont[];
extern const size_t kJapaneseFontSize;

namespace {

// ---- low memory the OS keeps, found in the code named.
constexpr uint32_t kCurrentContextPhysical = 0x800000C0u, kCurrentContext = 0x800000D4u;  // OSSetCurrentContext, 801D4148
constexpr uint32_t kFpuContext = 0x800000D8u;                                             // OSClearContext, 801D4310
constexpr uint32_t kUserMask = 0x800000C4u, kOsMask = 0x800000C8u;                        // __OSMaskInterrupts, 801D5C04
constexpr uint32_t kInterruptTable = 0x80003040u;                                         // __OSInterruptInit, 801D58B8: 32 handlers
constexpr uint32_t kSystemTimeOffset = 0x800030D8u;                                       // __OSGetSystemTime, 801D98D8: 64 bits

void nothing(Cpu&) {}
void returns_zero(Cpu& c) { c.r[3] = 0; }
void returns_one(Cpu& c) { c.r[3] = 1; }

// ---- SRAM (OSRtc.c): the console's settings, kept where the SDK keeps its
// copy (the build's Scb), so a lock hands out the pointer it always did.
// The copy is filled from the port's settings instead of the clock chip's SRAM
// over EXI. Layout (the code at 801D7C54 and the accessors after it, OSSram): checksum
// +0, its inverse +2, counter bias +0xC, the display offset +0x10, NTD +0x11 (bit 6 EuRGB60,
// PAL's 60 Hz), language +0x12, flags +0x13 (bits 0-1 video mode, bit 2 stereo, bit 6 the boot
// ROM's "start in the menu", bit 7 progressive), then the extended part at +0x14 (wireless pad
// IDs +0x30, Game Boy Player mode +0x3C).
unsigned g_language = 0;
bool g_stereo = true, g_progressive = false, g_eurgb60 = false;
// The flags and NTD bytes as last committed (an unlock with commit, or set at start-up): what the
// game changes in them is told to the settings (g_game_set_stereo, g_game_set_eurgb60).
uint8_t g_committed_flags = 0, g_committed_ntd = 0;
// Scb's place in the running build (OSRtc.c's static: 64 bytes of SRAM, then
// offset +0x40, enabled +0x44, locked +0x48, sync +0x4C).
uint32_t g_sram = 0;
uint32_t sram_at(uint32_t offset) {
    if (!g_sram) g_sram = build::at("Scb");
    return g_sram + offset;
}
#define kSram sram_at(0)
#define kSramNtd sram_at(0x11)
#define kSramFlags sram_at(0x13)
#define kSramGbs sram_at(0x3C)
#define kSramEnabled sram_at(0x44)
#define kSramLocked sram_at(0x48)
#define kSramSync sram_at(0x4C)

void sram_checksum() {  // over the four 16-bit words from +0xC, as UnlockSram does
    uint16_t sum = 0, inverse = 0;
    for (uint32_t a = kSram + 0x0C; a < kSram + 0x14; a += 2) {
        sum = static_cast<uint16_t>(sum + rt::peek16(a));
        inverse = static_cast<uint16_t>(inverse + static_cast<uint16_t>(~rt::peek16(a)));
    }
    rt::poke16(kSram, sum);
    rt::poke16(kSram + 2, inverse);
}
void init_sram() {  // __OSInitSram
    std::memset(rt::guest_ptr(kSram), 0, 0x50);
    rt::poke8(kSram + 0x12, static_cast<uint8_t>(g_language));
    // Bits 0-1 the console's video mode as its boot ROM keeps it: 0 NTSC, 1 PAL (a PAL console's read as NTSC's).
    const uint8_t video = build::current().video == qilin::Video::Pal ? 1 : 0;
    // (EuRGB60 is NTD's bit 6: the flags' bit 6 is the boot ROM's, a hot reset's "go to the menu".)
    g_committed_flags = static_cast<uint8_t>(video | (g_stereo ? 0x04 : 0) | (g_progressive ? 0x80 : 0));
    g_committed_ntd = g_eurgb60 ? 0x40 : 0;
    rt::poke8(kSramFlags, g_committed_flags);
    rt::poke8(kSramNtd, g_committed_ntd);
    sram_checksum();
    rt::poke32(kSram + 0x40, 64);  // offset: nothing waits to be written
    rt::poke32(kSramSync, 1);
}
void lock_sram(Cpu& c, uint32_t part) {  // -> the SRAM, or NULL while it's locked; interrupts stay off until the unlock
    if (rt::peek32(kSramLocked)) {
        c.r[3] = 0;
        return;
    }
    rt::poke32(kSramEnabled, interrupts_enabled());
    set_interrupts_enabled(false);
    rt::poke32(kSramLocked, 1);
    c.r[3] = kSram + part;
}
// OSSetGbsMode's rule, which the SDK applies to whatever is written there: a mode with an unknown
// combination of bits (0x5000 in bits 10-14, or both of bits 6 and 7) is none (0).
uint16_t gbs_mode(uint16_t mode) { return (mode & 0x7C00) == 0x5000 || (mode & 0xC0) == 0xC0 ? 0 : mode; }
// A commit of SRAM's copy, as the SDK's UnlockSram makes one (the base part: a video mode past 2
// cleared, the checksum), with what the game changed in the settings it keeps there told on:
// the game's own writes to the copy (a lock, a change, an unlock with commit) count as much as
// OSSetSoundMode's, and were forgotten at the next start.
void commit_sram(uint32_t part) {
    if (part == 0) {
        uint8_t flags = *rt::guest_ptr(kSramFlags);
        if ((flags & 3) > 2) {
            flags &= 0xFCu;
            rt::poke8(kSramFlags, flags);
        }
        sram_checksum();
        const uint8_t ntd = *rt::guest_ptr(kSramNtd);
        const bool pal = build::current().video == qilin::Video::Pal;
        if ((flags ^ g_committed_flags) & 0x04) g_game_set_stereo.store((flags >> 2) & 1, std::memory_order_relaxed);
        if (pal && ((ntd ^ g_committed_ntd) & 0x40)) g_game_set_eurgb60.store((ntd >> 6) & 1, std::memory_order_relaxed);
        g_committed_flags = flags;
        g_committed_ntd = ntd;
    }
    if (const uint16_t mode = rt::peek16(kSramGbs); gbs_mode(mode) != mode) rt::poke16(kSramGbs, gbs_mode(mode));
}
void unlock_sram(Cpu& c, bool commit, uint32_t part) {  // -> written (always: there's no chip to wait for)
    if (commit) commit_sram(part);
    rt::poke32(kSramLocked, 0);
    set_interrupts_enabled(rt::peek32(kSramEnabled) != 0);
    deliver_interrupts(c);
    c.r[3] = 1;
}
// OSFont reads Yay0 images from the boot ROM. Use Dolphin's replacement images and zero-fill
// the space between each image and the end of its ROM window.
void __OSReadROM(Cpu& c) {
    constexpr uint32_t kJapaneseStart = 0x1AFF00u, kWesternStart = 0x1FCF00u, kWesternEnd = 0x1FFF00u;
    const uint32_t buffer = c.r[3], length = c.r[4], offset = c.r[5];
    const bool japanese = offset < kWesternStart;
    const uint32_t start = japanese ? kJapaneseStart : kWesternStart;
    const uint32_t end = japanese ? kWesternStart : kWesternEnd;
    if (offset < start || offset > end || length > end - offset)
        rt::fatal(&c, "__OSReadROM(%u bytes at %06X): the range is outside a font window", length, offset);
    const uint8_t* font = japanese ? kJapaneseFont : kWesternFont;
    const size_t size = japanese ? kJapaneseFontSize : kWesternFontSize;
    for (uint32_t i = 0; i < length; ++i) {
        const uint32_t at = offset - start + i;
        rt::poke8(buffer + i, at < size ? font[at] : 0);
    }
    c.r[3] = 1;
}
void __OSLockSram(Cpu& c) { lock_sram(c, 0); }
void __OSLockSramEx(Cpu& c) { lock_sram(c, 0x14); }
void __OSUnlockSram(Cpu& c) { unlock_sram(c, c.r[3] != 0, 0); }
void __OSUnlockSramEx(Cpu& c) { unlock_sram(c, c.r[3] != 0, 0x14); }
void __OSSyncSram(Cpu& c) { c.r[3] = 1; }
uint8_t sram_flags() { return *rt::guest_ptr(kSramFlags); }
// A bit of the flags or NTD set as the OS's setters do (lock, change, unlock with a commit when it
// changed): the settings hear of it through the commit.
void set_sram_bit(uint32_t address, uint8_t bit, bool on) {
    const uint8_t before = *rt::guest_ptr(address);
    const uint8_t after = static_cast<uint8_t>((before & ~bit) | (on ? bit : 0));
    if (after == before) return;
    rt::poke8(address, after);
    commit_sram(0);
}
void OSGetSoundMode(Cpu& c) { c.r[3] = (sram_flags() & 0x04) ? 1 : 0; }  // 0 mono, 1 stereo
void OSSetSoundMode(Cpu& c) { set_sram_bit(kSramFlags, 0x04, c.r[3] & 1); }
void OSGetLanguage(Cpu& c) { c.r[3] = *rt::guest_ptr(kSram + 0x12); }  // (PAL's SDK: builds.hpp has the codes)
void OSGetProgressiveMode(Cpu& c) { c.r[3] = sram_flags() >> 7; }  // (NTSC's SDK)
void OSSetProgressiveMode(Cpu& c) {
    set_sram_bit(kSramFlags, 0x80, c.r[3] & 1);  // (the game's own; progressive scan is set at every start anyway: vi.cpp)
}
void OSGetEuRgb60Mode(Cpu& c) { c.r[3] = (*rt::guest_ptr(kSramNtd) >> 6) & 1; }  // (PAL's SDK, at the same place)
void OSSetEuRgb60Mode(Cpu& c) { set_sram_bit(kSramNtd, 0x40, c.r[3] & 1); }
void OSGetWirelessID(Cpu& c) { c.r[3] = rt::peek16(kSram + 0x30 + 2 * (c.r[3] & 3)); }  // (channel)
void OSSetWirelessID(Cpu& c) { rt::poke16(kSram + 0x30 + 2 * (c.r[3] & 3), static_cast<uint16_t>(c.r[4])); }
void OSGetGbsMode(Cpu& c) { c.r[3] = rt::peek16(kSramGbs); }
void OSSetGbsMode(Cpu& c) { rt::poke16(kSramGbs, gbs_mode(static_cast<uint16_t>(c.r[3]))); }

// ---- start-up
void DBInit(Cpu&) {}  // no debugger

bool g_enabled = false;         // interrupts: one flag, as MSR[EE] is (os.hpp)
uint32_t g_mask = 0xFFFFFFFFu;  // the OS's interrupt mask (the two words in low memory, ORed): all masked until OSInit
void set_mask(uint32_t user) {
    rt::poke32(kUserMask, user);
    g_mask = user | rt::peek32(kOsMask);
    dsp_interrupt_enables(g_mask);
}

// OSInit (801D2154), in its order, less what only the hardware needs: the
// performance counters, exception vectors, caches and memory protection.
void OSInit(Cpu& c) {  // once: the game calls it again
    static bool done = false;
    if (done) return;
    done = true;
    const uint32_t start_time = build::at("__OSStartTime"), arena_lo = build::at("__OSArenaLo"), arena_hi = build::at("__OSArenaHi");
    const uint64_t start = time_base();  // __OSStartTime (system time: the offset is 0)
    rt::poke32(start_time, static_cast<uint32_t>(start >> 32));
    rt::poke32(start_time + 4, static_cast<uint32_t>(start));
    set_interrupts_enabled(false);
    rt::poke32(build::at("BootInfo"), 0x80000000u);
    // BI2, where the apploader left it: the debug flag and the pad specification.
    const uint32_t bi2 = rt::peek32(0x800000F4u);
    if (!bi2) rt::fatal(&c, "OSInit: no BI2 in low memory (boot.cpp places it)");
    rt::poke32(build::at("BI2DebugFlag"), bi2 + 0x0C);
    rt::poke32(build::at("__PADSpec"), rt::peek32(bi2 + 0x24));
    rt::poke8(0x800030E8u, static_cast<uint8_t>(rt::peek32(bi2 + 0x0C)));
    rt::poke8(0x800030E9u, static_cast<uint8_t>(rt::peek32(bi2 + 0x24)));
    // The arena: from low memory, or the linker's bounds where it gives none.
    const uint32_t lo = rt::peek32(0x80000030u), hi = rt::peek32(0x80000034u);
    rt::poke32(arena_lo, lo ? lo : build::at("__ArenaLo"));
    rt::poke32(arena_hi, hi ? hi : 0x81700000u);
    // __OSInterruptInit: no handlers, everything masked.
    std::memset(rt::guest_ptr(kInterruptTable), 0, 32 * 4);
    rt::poke32(kUserMask, 0);
    rt::poke32(kOsMask, 0);
    set_mask(0xFFFFFFE0u);
    rt::call(c, build::at("EXIInit"));
    rt::call(c, build::at("SIInit"));
    init_sram();
    // __OSThreadInit is init_threads (threads.cpp), done as the game starts, once its BSS is cleared (boot.cpp).
    rt::call(c, build::at("__OSInitAudioSystem"));  // lifted: it runs a stub program on the DSP (dsp.cpp) and resets it
    rt::log("OSInit: Dolphin OS, console type %08X, %u MB, arena %08X-%08X", rt::peek32(0x8000002Cu), rt::peek32(0x80000028u) >> 20,
            rt::peek32(arena_lo), rt::peek32(arena_hi));
    // ClearArena: after a cold boot, the arena is zeroed.
    std::memset(rt::guest_ptr(rt::peek32(arena_lo)), 0, rt::peek32(arena_hi) - rt::peek32(arena_lo));
    set_interrupts_enabled(true);  // as OSInit does before DVDInit (801D24BC)
    rt::call(c, build::at("DVDInit"));
    // DVDInquiryAsync's callback stores the drive's device code (the inquiry's
    // word at +2) in low memory, with the top bit: a retail drive answers 0.
    rt::poke16(0x800030E6u, 0x8000);
}

void OSGetConsoleType(Cpu& c) {  // 801D1FC8
    const uint32_t type = rt::peek32(0x8000002Cu);
    c.r[3] = type ? type : 0x10000002u;
}

// The debug serial port (EXI's UART), where the C library's console output
// (OSReport, printf) goes. A retail console has none and the output is lost;
// here it's the game's own log, kept as lines with a prefix.
std::string g_console;
// The length of the UTF-8 sequence that starts `s` (one well formed: no overlong forms, surrogates
// or code points past U+10FFFF), or 0.
size_t utf8_sequence(std::string_view s) {
    const auto at = [&](size_t i) { return static_cast<unsigned char>(s[i]); };
    const unsigned char b = at(0);
    if (b < 0x80) return 1;
    const size_t n = b >= 0xC2 && b <= 0xDF ? 2 : b >= 0xE0 && b <= 0xEF ? 3 : b >= 0xF0 && b <= 0xF4 ? 4 : 0;
    if (n == 0 || s.size() < n) return 0;
    for (size_t i = 1; i < n; ++i)
        if ((at(i) & 0xC0) != 0x80) return 0;
    if ((b == 0xE0 && at(1) < 0xA0) || (b == 0xED && at(1) >= 0xA0) || (b == 0xF0 && at(1) < 0x90) || (b == 0xF4 && at(1) >= 0x90)) return 0;
    return n;
}
// A line of the game's console output as UTF-8 for the log. The Japanese release writes Shift JIS
// (its messages, its file names): decoded with the system's code page 932 on Windows, and its
// half-width katakana everywhere; whatever is still not UTF-8 is written as \xNN. Raw, such bytes
// made billy.log invalid text, which editors showed garbled and Android's logcat cut short.
std::string console_line(std::string_view raw) {
    std::string in;
    for (const char ch : raw)
        if (ch != '\0') in += ch;  // (a NUL ended the line in the log)
    const bool japanese = build::current().japanese;
#if defined(_WIN32)
    if (japanese && !in.empty()) {
        const int wide = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, in.data(), static_cast<int>(in.size()), nullptr, 0);
        if (wide > 0) {
            std::wstring w(static_cast<size_t>(wide), L'\0');
            MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, in.data(), static_cast<int>(in.size()), w.data(), wide);
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, w.data(), wide, nullptr, 0, nullptr, nullptr);
            if (bytes > 0) {
                std::string out(static_cast<size_t>(bytes), '\0');
                WideCharToMultiByte(CP_UTF8, 0, w.data(), wide, out.data(), bytes, nullptr, nullptr);
                return out;
            }
        }
    }
#endif
    std::string out;
    for (size_t i = 0; i < in.size();) {
        const auto b = static_cast<unsigned char>(in[i]);
        if (japanese) {
            if (b >= 0xA1 && b <= 0xDF) {  // half-width katakana: U+FF61 to U+FF9F
                const unsigned u = 0xFF61u + (b - 0xA1u);
                out += static_cast<char>(0xE0 | u >> 12);
                out += static_cast<char>(0x80 | (u >> 6 & 0x3F));
                out += static_cast<char>(0x80 | (u & 0x3F));
                ++i;
                continue;
            }
            if (b >= 0x80) {  // a double-byte character (or a stray byte): escaped
                const size_t n = ((b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC)) && i + 1 < in.size() ? 2 : 1;
                for (size_t k = 0; k < n; ++k) {
                    char hex[8];
                    std::snprintf(hex, sizeof hex, "\\x%02X", static_cast<unsigned char>(in[i + k]));
                    out += hex;
                }
                i += n;
                continue;
            }
        }
        if (const size_t n = utf8_sequence(std::string_view(in).substr(i))) {
            out.append(in, i, n);
            i += n;
        } else {
            char hex[8];
            std::snprintf(hex, sizeof hex, "\\x%02X", b);
            out += hex;
            ++i;
        }
    }
    return out;
}
void InitializeUART(Cpu& c) { c.r[3] = 0; }  // (baud) -> 0: ready
void WriteUARTN(Cpu& c) {                    // (buffer, count) -> 0
    // Only what lies in MEM1, by its cached or uncached address: a count past its end (a wild
    // length), or a buffer in the uncached mirror, read beyond the guest's memory.
    const uint32_t view = c.r[3] >> 28, physical = c.r[3] & 0x0FFFFFFFu;
    const bool in_mem1 = (view == 0x8 || view == 0xC) && physical < 0x01800000u;
    const uint32_t count = in_mem1 ? std::min(c.r[4], 0x01800000u - physical) : 0;
    if (count) g_console.append(reinterpret_cast<const char*>(rt::guest_ptr(0x80000000u | physical)), count);
    for (size_t nl; (nl = g_console.find('\n')) != std::string::npos; g_console.erase(0, nl + 1)) {
        std::string line = g_console.substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        rt::log("game: %s", console_line(line).c_str());
    }
    // Output that never ends its line (a progress bar of dots, a loop printing without a newline)
    // is logged in pieces, not kept in memory until the game ends.
    if (g_console.size() > 4096) {
        rt::log("game: %s", console_line(g_console).c_str());
        g_console.clear();
    }
    c.r[3] = 0;
}

void OSRegisterVersion(Cpu& c) { rt::log("%s", reinterpret_cast<const char*>(rt::guest_ptr(c.r[3]))); }

// A guest string for a message: up to `most` bytes, inside MEM1; a null or wild pointer says so.
std::string guest_text(uint32_t a, size_t most = 1024) {
    if (a == 0) return "(null)";
    if (a < 0x80000000u || a >= 0x81800000u) {
        char text[32];
        std::snprintf(text, sizeof text, "(pointer %08X)", a);
        return text;
    }
    std::string out;
    for (; out.size() < most && a < 0x81800000u && *rt::guest_ptr(a); ++a) out += static_cast<char>(*rt::guest_ptr(a));
    return out;
}
// A variadic call's arguments as the EABI passes them: words in r3-r10, a 64-bit integer in an
// odd-even pair of them, doubles in f1-f8, and what doesn't fit in the caller's parameter area, 8
// bytes above the stack pointer at the call (doubles and 64-bit integers 8-byte aligned there).
struct GuestArgs {
    const Cpu& c;
    unsigned gpr, fpr = 1;
    uint32_t stack;
    GuestArgs(const Cpu& cpu, unsigned first) : c(cpu), gpr(first), stack(cpu.r[1] + 8) {}
    uint32_t word() {
        if (gpr <= 10) return c.r[gpr++];
        const uint32_t v = rt::peek32(stack);
        stack += 4;
        return v;
    }
    uint64_t dword() {
        if (gpr % 2 == 0) ++gpr;  // (r3, r5, r7 or r9 first)
        if (gpr <= 9) {
            const uint64_t v = uint64_t{c.r[gpr]} << 32 | c.r[gpr + 1];
            gpr += 2;
            return v;
        }
        gpr = 11;
        stack = (stack + 7) & ~7u;
        const uint64_t v = uint64_t{rt::peek32(stack)} << 32 | rt::peek32(stack + 4);
        stack += 8;
        return v;
    }
    double real() {
        if (fpr <= 8) return c.ps0[fpr++];
        stack = (stack + 7) & ~7u;
        const uint64_t v = uint64_t{rt::peek32(stack)} << 32 | rt::peek32(stack + 4);
        stack += 8;
        return std::bit_cast<double>(v);
    }
};
template <class T>
void append_formatted(std::string& out, const std::string& spec, T value) {
    char small[256];
    const int n = std::snprintf(small, sizeof small, spec.c_str(), value);
    if (n < 0) return;
    if (static_cast<size_t>(n) < sizeof small) {
        out.append(small, static_cast<size_t>(n));
        return;
    }
    std::string big(static_cast<size_t>(n) + 1, '\0');
    std::snprintf(big.data(), big.size(), spec.c_str(), value);
    out.append(big.data(), static_cast<size_t>(n));
}
// printf's conversions over a guest's variadic arguments, for the OS's messages that carry them.
std::string format_guest(const std::string& format, GuestArgs& args) {
    std::string out;
    for (size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%') {
            out += format[i];
            continue;
        }
        const size_t start = i++;
        if (i < format.size() && format[i] == '%') {
            out += '%';
            continue;
        }
        std::string spec = "%";
        while (i < format.size() && std::strchr("-+ #0", format[i])) spec += format[i++];
        for (int part = 0; part < 2; ++part) {  // the width, then the precision
            if (part == 1) {
                if (i >= format.size() || format[i] != '.') break;
                spec += format[i++];
            }
            if (i < format.size() && format[i] == '*') {
                spec += std::to_string(static_cast<int32_t>(args.word()));
                ++i;
            } else {
                while (i < format.size() && format[i] >= '0' && format[i] <= '9') spec += format[i++];
            }
        }
        int longs = 0, shorts = 0;
        for (; i < format.size() && std::strchr("hlLzjt", format[i]); ++i) {
            if (format[i] == 'h') ++shorts;
            else if (format[i] == 'l' || format[i] == 'L') ++longs;
        }
        if (i >= format.size()) {
            out.append(format, start, std::string::npos);
            break;
        }
        const char conversion = format[i];
        switch (conversion) {
        case 'd':
        case 'i':
            if (longs >= 2) {
                append_formatted(out, spec + "lld", static_cast<long long>(args.dword()));
            } else {
                int32_t v = static_cast<int32_t>(args.word());
                if (shorts == 1) v = static_cast<int16_t>(v);
                if (shorts >= 2) v = static_cast<int8_t>(v);
                append_formatted(out, spec + "d", static_cast<int>(v));
            }
            break;
        case 'u':
        case 'o':
        case 'x':
        case 'X':
            if (longs >= 2) {
                append_formatted(out, spec + "ll" + conversion, static_cast<unsigned long long>(args.dword()));
            } else {
                uint32_t v = args.word();
                if (shorts == 1) v &= 0xFFFFu;
                if (shorts >= 2) v &= 0xFFu;
                append_formatted(out, spec + conversion, static_cast<unsigned>(v));
            }
            break;
        case 'p':
            append_formatted(out, spec + "x", static_cast<unsigned>(args.word()));
            break;
        case 'c':
            append_formatted(out, spec + "c", static_cast<int>(static_cast<unsigned char>(args.word())));
            break;
        case 's':
            append_formatted(out, spec + "s", guest_text(args.word()).c_str());
            break;
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A':
            append_formatted(out, spec + conversion, args.real());
            break;
        case 'n':
            (void)args.word();  // (nothing is written back)
            break;
        default:
            out.append(format, start, i - start + 1);
            break;
        }
    }
    return out;
}

// OSPanic(file, line, format, ...): the SDK's assertion, its message with its arguments (a channel,
// a size, the call that went wrong), which the report gave only as its bare format.
void OSPanic(Cpu& c) {
    GuestArgs args(c, 6);
    const std::string message = format_guest(guest_text(c.r[5], 4096), args);
    rt::fatal(&c, "OSPanic in %s:%u: %s", guest_text(c.r[3]).c_str(), c.r[4], console_line(message).c_str());
}


// ---- error handlers (crash screens for CPU exceptions): kept in the OS's
// own table; a fault in the guest stops the runtime with its own report. The
// one for floating-point exceptions (16, OS_ERROR_FPE) is called: installing
// it turns them on in every thread (MSR FE0 and FE1, FPSCR's enables from
// __OSFpscrEnableBits, with non-IEEE mode), as the SDK does, and the lifted
// code's FP enabled exception reaches it (fpe_exception) with the thread's
// context, as __OSUnhandledException hands it over; the program goes on after
// the instruction with the FPSCR the handler leaves in the context.
namespace {
void fpe_exception(Cpu& c, uint32_t pc) {
    const uint32_t handler = rt::peek32(build::at("__OSErrorTable") + 4 * 16);
    if (!handler) {
        c.hooks->trap(c, pc, "floating-point enabled exception (FPSCR[FEX] with MSR[FE0/FE1] set) and no handler for it");
        return;
    }
    static unsigned said = 0;
    if (said++ < 5) rt::log("a floating-point exception at %08X (FPSCR %08X): the game's handler %08X", pc, c.fpscr, handler);
    // The context as the exception saved it: the thread's own (its OSThread starts with it).
    const uint32_t ctx = current_context();
    if (ctx) {
        for (unsigned i = 0; i < 32; ++i) rt::poke32(ctx + 4 * i, c.r[i]);
        rt::poke32(ctx + 0x80, c.cr), rt::poke32(ctx + 0x84, c.lr), rt::poke32(ctx + 0x88, c.ctr), rt::poke32(ctx + 0x8C, c.xer());
        for (unsigned i = 0; i < 32; ++i) {
            const uint64_t f = std::bit_cast<uint64_t>(c.ps0[i]), g = std::bit_cast<uint64_t>(c.ps1[i]);
            rt::poke32(ctx + 0x90 + 8 * i, uint32_t(f >> 32)), rt::poke32(ctx + 0x94 + 8 * i, uint32_t(f));
            rt::poke32(ctx + 0x1C8 + 8 * i, uint32_t(g >> 32)), rt::poke32(ctx + 0x1CC + 8 * i, uint32_t(g));
        }
        rt::poke32(ctx + 0x194, c.fpscr);
        rt::poke32(ctx + 0x198, pc);
        rt::poke32(ctx + 0x19C, c.msr | 0x00100000u);  // SRR1: a floating-point enabled program exception
    }
    const uint32_t r6 = c.r[6];
    c.r[6] = 0;  // dar (r5: dsisr, 0 as well)
    guest_callback(c, handler, 16, ctx, 0);
    c.r[6] = r6;
    // On after the instruction, with the FPSCR the handler left (cleared causes, or the exception again).
    if (ctx) rt::fp::write_fpscr(c, rt::peek32(ctx + 0x194), 0xFFFFFFFFu);
}
[[maybe_unused]] const bool g_fpe_hooked = (rt::fp::g_enabled_exception = fpe_exception, true);
}  // namespace

void OSSetErrorHandler(Cpu& c) {  // (error, handler) -> the previous handler
    const uint32_t e = c.r[3] & 0xFFFFu;
    if (e >= 17) rt::fatal(&c, "OSSetErrorHandler for error %u", e);
    const uint32_t table = build::at("__OSErrorTable");
    const uint32_t was = rt::peek32(table + 4 * e);
    rt::poke32(table + 4 * e, c.r[4]);
    if (e == 16 && (c.r[4] != 0) != (was != 0)) {
        const uint32_t enables = rt::peek32(build::at("__OSFpscrEnableBits")) & 0xF8u;
        set_fp_exceptions(c.r[4] != 0, enables);
        rt::log("the game %s its handler for floating-point exceptions (enable bits %02X)", c.r[4] ? "installs" : "takes away", enables);
    }
    c.r[3] = was;
}

// ---- CPU registers (base)
uint32_t g_hid2 = 0xA0000000u;  // load/store quantised and paired singles on (__OSPSInit)
uint32_t g_msr = 0x00002032u;   // FP available, the rest as the OS runs; EE is g_enabled
void PPCMfmsr(Cpu& c) { c.r[3] = g_msr | (g_enabled ? 0x8000u : 0); }
void PPCMtmsr(Cpu& c) {
    g_msr = c.r[3] & ~0x8000u;
    g_enabled = (c.r[3] & 0x8000u) != 0;
    deliver_interrupts(c);
}
void PPCSync(Cpu&) {}
void PPCHalt(Cpu&) {  // where exit() ends
    rt::log("the game exited");
    before_exit();
    rt::flush_log();
    std::fflush(nullptr);
    std::_Exit(0);  // other guest threads are parked on host threads: no static destructors
}
void PPCMfhid2(Cpu& c) { c.r[3] = g_hid2; }
void PPCMthid2(Cpu& c) { g_hid2 = c.r[3]; }

// ---- interrupts
std::deque<std::function<void(Cpu&)>> g_pending;
struct Timer {
    std::function<void()> poll;
    std::function<uint64_t()> deadline;
    bool exact;
};
std::vector<Timer> g_timers;
bool g_in_interrupt = false;
void OSDisableInterrupts(Cpu& c) {
    c.r[3] = g_enabled;
    g_enabled = false;
}
void OSEnableInterrupts(Cpu& c) {
    const bool was = g_enabled;
    g_enabled = true;
    deliver_restored(c);
    c.r[3] = was;
}
void OSRestoreInterrupts(Cpu& c) {
    const bool was = g_enabled;
    g_enabled = c.r[3] != 0;
    deliver_restored(c);
    c.r[3] = was;
}

// ---- interrupt handlers, by the OS's numbering (__OSDispatchInterrupt,
// 801D5D14): 0-4 memory protection, 5 audio DMA, 6 ARAM, 7 DSP, 8 audio
// streaming, 9-16 EXI (three for each of channels 0 and 1, two for channel
// 2), 17 CP, 18 PE token, 19 PE finish, 20 SI, 21 DVD, 22 the reset switch, 23
// PI error, 24 VI, 25 debugger, 26 high-speed port. The table is the OS's own,
// in low memory; a mask bit per interrupt, bit 31 for interrupt 0.
void __OSSetInterruptHandler(Cpu& c) {  // (interrupt, handler) -> the previous handler
    const uint32_t n = c.r[3] & 0xFFFFu;
    if (n >= 32) rt::fatal(&c, "__OSSetInterruptHandler(%u)", n);
    const uint32_t was = rt::peek32(kInterruptTable + 4 * n);
    rt::poke32(kInterruptTable + 4 * n, c.r[4]);
    c.r[3] = was;
}
void __OSGetInterruptHandler(Cpu& c) {
    const uint32_t n = c.r[3] & 0xFFFFu;
    c.r[3] = n < 32 ? rt::peek32(kInterruptTable + 4 * n) : 0;
}
// The OS keeps the devices' own enables in step with its mask: for the DSP
// group (5 audio DMA, 6 ARAM, 7 DSP) those are bits of the DSP control register.
void __OSMaskInterrupts(Cpu& c) {  // (mask) -> the mask before
    const uint32_t was = rt::peek32(kUserMask);
    set_mask(was | c.r[3]);
    c.r[3] = was;
}
uint32_t g_held = 0;  // raised while masked: the hardware's line stays up, so they arrive when unmasked
void __OSUnmaskInterrupts(Cpu& c) {
    const uint32_t was = rt::peek32(kUserMask);
    set_mask(was & ~c.r[3]);
    for (uint32_t due = g_held & ~g_mask, n = 0; due; ++n)
        if (due & (0x80000000u >> n)) {
            due &= ~(0x80000000u >> n), g_held &= ~(0x80000000u >> n);
            raise_interrupt(n);
        }
    c.r[3] = was;
}

// ---- contexts: the guest's thread switching is native, so only the words in
// low memory are left, which lifted interrupt handlers set around their callbacks.
void OSSetCurrentContext(Cpu& c) {
    rt::poke32(kCurrentContext, c.r[3]);
    rt::poke32(kCurrentContextPhysical, c.r[3] & 0x3FFFFFFFu);
}
void OSGetCurrentContext(Cpu& c) { c.r[3] = rt::peek32(kCurrentContext); }
void OSClearContext(Cpu& c) {  // mode and state (+0x1A0, +0x1A2); it no longer owns the FPU
    rt::poke16(c.r[3] + 0x1A0, 0);
    rt::poke16(c.r[3] + 0x1A2, 0);
    if (rt::peek32(kFpuContext) == c.r[3]) rt::poke32(kFpuContext, 0);
}
void OSGetStackPointer(Cpu& c) { c.r[3] = c.r[1]; }

// The write-gather pipe's address register: writing it resets the pipe, as on
// the hardware (Dolphin: GPFifo::ResetGatherPipe).
void (*g_wpar_reset)() = nullptr;
void PPCMtwpar(Cpu&) {
    if (g_wpar_reset) g_wpar_reset();
}


// ---- the locked cache: 16 KB at 0xE0000000 (the runtime backs it). Its DMA
// is a copy, done at once, so there's never a queue to wait for. Enabling it
// sets HID2's LCE bit for PPCMfhid2. The game enables it for its own scratch
// (80214F48). The movie module reads HID2 itself (mfspr at 80EEF590, lifted),
// which lifted code answers from Cpu::hid2: never set, so the module takes
// its path without the locked cache, and its dcbz_l loops (80EEF400,
// 80EEF618), which would trap with HID0's data cache off, don't run.
constexpr uint32_t kHid2Lce = 0x10000000u;
void LCEnable(Cpu&) { g_hid2 |= kHid2Lce; }
void LCDisable(Cpu&) { g_hid2 &= ~kHid2Lce; }

// ---- time: the time base counts at a quarter of the bus clock, from 1 January 2000 (time_base).
void OSGetTime(Cpu& c) {
    const uint64_t t = ai_step_time(time_base());  // (the sound library's timing of its chip at the start)
    c.r[3] = static_cast<uint32_t>(t >> 32);
    c.r[4] = static_cast<uint32_t>(t);
}
void OSGetTick(Cpu& c) { c.r[3] = static_cast<uint32_t>(time_base()); }
void __OSGetSystemTime(Cpu& c) {  // the time base plus the offset in low memory (0 since boot)
    const uint64_t t = time_base() + (uint64_t{rt::peek32(kSystemTimeOffset)} << 32 | rt::peek32(kSystemTimeOffset + 4));
    c.r[3] = static_cast<uint32_t>(t >> 32);
    c.r[4] = static_cast<uint32_t>(t);
}

// OSTicksToCalendarTime(ticks (r3:r4), OSCalendarTime* (r5)): the time base
// (from 1 January 2000) as a date. OSCalendarTime is ten words: sec, min,
// hour, mday (1-31), mon (0-11), year, wday (0 = Sunday), yday (0-365), msec,
// usec.
void OSTicksToCalendarTime(Cpu& c) {
    const int64_t ticks = static_cast<int64_t>(uint64_t(c.r[3]) << 32 | c.r[4]);
    const uint32_t td = c.r[5];
    constexpr int64_t kPerSecond = int64_t(kTimerHz), kPerDay = kPerSecond * 86400;
    int64_t days = ticks / kPerDay, rest = ticks % kPerDay;
    if (rest < 0) rest += kPerDay, --days;
    const int64_t secs = rest / kPerSecond, sub = rest % kPerSecond;
    const int64_t z = days + days_from_civil(2000, 1, 1);
    int64_t year;
    unsigned mon, mday;
    civil_from_days(z, year, mon, mday);
    const auto put = [&](unsigned field, int64_t v) { rt::poke32(td + 4 * field, static_cast<uint32_t>(v)); };
    put(0, secs % 60);
    put(1, secs / 60 % 60);
    put(2, secs / 3600);
    put(3, mday);
    put(4, mon - 1);
    put(5, year);
    put(6, ((z % 7) + 11) % 7);  // 1970-01-01 was a Thursday
    put(7, z - days_from_civil(year, 1, 1));
    put(8, sub * 1000 / kPerSecond);
    put(9, sub * 1000000 / kPerSecond % 1000);
}

// ---- reset. The game registers functions to run before a reset
// (OSRegisterResetFunction: an OSResetFunctionInfo is the function at +0 and
// its priority at +4); OSResetSystem (801D7274) calls each with FALSE until
// all return TRUE, then each with TRUE, and resets. Here a hot reset or a
// restart starts the program again; a reset to the console's menu closes it.
std::vector<uint32_t> g_reset_functions;  // guest OSResetFunctionInfo, by priority
void OSRegisterResetFunction(Cpu& c) {
    const uint32_t info = c.r[3], priority = rt::peek32(info + 4);
    // One registered again (a library initialised twice: OSInit and the game both call some) is the
    // one entry: it was called twice at each step of the reset.
    if (std::find(g_reset_functions.begin(), g_reset_functions.end(), info) != g_reset_functions.end()) return;
    auto at = g_reset_functions.begin();
    while (at != g_reset_functions.end() && rt::peek32(*at + 4) <= priority) ++at;
    g_reset_functions.insert(at, info);
}
bool call_reset_functions(Cpu& c, bool final) {
    bool all = true;
    for (const uint32_t info : std::vector(g_reset_functions)) {
        c.r[3] = final;
        rt::call(c, rt::peek32(info));
        if (!c.r[3]) all = false;
    }
    return all;
}
[[noreturn]] void leave(const char* why) {
    rt::log("the game chose %s: closing", why);
    before_exit();
    rt::flush_log();
    std::fflush(nullptr);
    std::_Exit(0);  // guest threads are parked on host threads: no static destructors
}
void OSResetSystem(Cpu& c) {  // (reset: 0 restart, 1 hot reset, 2 shutdown; resetCode; forceMenu)
    const uint32_t reset = c.r[3], code = c.r[4], menu = c.r[5];
    if (reset > 2) rt::fatal(&c, "OSResetSystem(%u, %08X, %u): there is no such reset (0 restart, 1 hot reset, 2 shutdown)", reset, code, menu);
    const Cpu saved = c;
    // As the OS's first call: no other thread runs while the reset functions
    // do, though interrupts come (what they wait for), at a lifted loop too.
    rt::call(c, build::at("OSDisableScheduler"));
    // Then the sound stops, as __OSStopAudioSystem stops the DSP and the audio DMA: the last
    // buffers played on (looping, or the music going on) through every wait below.
    set_audio_sink(nullptr, nullptr);
    // And every controller's motor, as the reset function PAD registers stops them (it recalibrates
    // every port: pad.cpp's PADInit says why that one isn't registered): a controller rumbling as the
    // player reset went on through every wait below, a card's write the longest.
    for (int port = 0; port < 4; ++port) gc_rumble(port, false);
    // Given ten seconds of the game's time, not a count of waits: each wait ends at the next timer's
    // deadline, which can be microseconds away (the audio counter's steps, dsp.cpp), so ten thousand
    // of them could pass in a fraction of a second on one machine and not on another.
    const uint64_t give_up = time_base() + 10 * kTimerHz;
    while (!call_reset_functions(c, false)) {
        if (time_base() >= give_up) {
            // The player's reset goes ahead all the same, as a console's switch would have it: it
            // stopped the game with an error, the reset not done.
            rt::log("OSResetSystem: a reset function isn't ready after 10 s: resetting all the same");
            break;
        }
        poll_loop(c);  // what it waits for arrives as an interrupt
    }
    // A memory card write still under way (committed when its time is up, card.cpp) is let finish,
    // as the SDK's own card reset function would have it (CARDInit's, which card.cpp's replaces):
    // reset during "Saving..." lost the save. (A write takes a second or so.)
    // (Up to ten seconds of the game's time, as above: ten thousand waits could be over before the
    // write, the reset then cutting the save short, wherever the next deadline was close.) With
    // interrupts off nothing could end it: no wait, it is written now.
    if (interrupts_enabled())
        for (const uint64_t card_give_up = time_base() + 10 * kTimerHz; card_busy() && time_base() < card_give_up;) poll_loop(c);
    // What is still under way is written now, whole (each change is complete in memory when it is
    // asked): the new process reads the card as it would after the card's own time. It was lost.
    if (const unsigned written = card_finish_now())
        rt::log("OSResetSystem: %u memory card change%s still under way written before the reset", written, written == 1 ? "" : "s");
    set_interrupts_enabled(false);
    call_reset_functions(c, true);
    c = saved;
    // A shutdown switches the console off: the program closes, its saves done (it stopped with an
    // error before, as a reset this didn't model).
    if (reset == 2) leave("to switch the console off");
    if (reset == 1 && menu) leave("the console's menu");
    rt::log("the game chose to reset (code %08X): starting again", code);
    rt::flush_log();
    std::fflush(nullptr);
    // What the program started next reads from OSGetResetCode: a hot reset's code as the processor
    // interface's reset register keeps it (29 bits), a restart's with the top bit, as the OS's reboot
    // parameters give it. It read 0, a cold boot, whatever the reset.
    restart_program(reset == 1 ? code & 0x1FFFFFFFu : 0x80000000u | code);
}
// What the reset that started this run passed on (restart.cpp), else 0: a cold boot.
const uint32_t g_reset_code = [] {
    const char* text = std::getenv(kResetCodeVariable);
    return text ? rt::parse_integer<uint32_t>(text, 16).value_or(0) : 0;
}();
void OSGetResetCode(Cpu& c) { c.r[3] = g_reset_code; }
// The reset switch: the host says when it's held (os.hpp's g_reset_button).
void OSGetResetButtonState(Cpu& c) { c.r[3] = g_reset_button.load(std::memory_order_relaxed) ? 1 : 0; }

const build::Native kReplacements[] = {
    // db.c
    {"DBInit", DBInit},
    {"DBPrintf", nothing},
    // OS.c
    {"OSInit", OSInit},
    {"OSGetConsoleType", OSGetConsoleType},
    {"OSRegisterVersion", OSRegisterVersion},
    // EXIUart.c and the debugger's console behind MSL's __write_console
    {"InitializeUART", InitializeUART},
    {"WriteUARTN", WriteUARTN},
    {"__TRK_write_console", returns_zero, "__TRK_write_console (no debugger)"},
    {"__read_console", returns_one, "__read_console (no debugger: an I/O error)"},  // stdin's read procedure, in MSL's FILE tables
    // OSError.c (OSFont.c is lifted: the game draws with the IPL font; Billy links nothing of OSMemory.c it calls)
    {"OSPanic", OSPanic},
    {"OSSetErrorHandler", OSSetErrorHandler},
    // PPCArch.c
    {"PPCMfmsr", PPCMfmsr},
    {"PPCMtmsr", PPCMtmsr},
    {"PPCSync", PPCSync},
    {"PPCHalt", PPCHalt},
    {"PPCMfhid2", PPCMfhid2},
    {"PPCMthid2", PPCMthid2},
    {"PPCMtwpar", PPCMtwpar},
    // OSInterrupt.c
    {"OSDisableInterrupts", OSDisableInterrupts},
    {"OSEnableInterrupts", OSEnableInterrupts},
    {"OSRestoreInterrupts", OSRestoreInterrupts},
    {"__OSSetInterruptHandler", __OSSetInterruptHandler},
    {"__OSGetInterruptHandler", __OSGetInterruptHandler},
    {"__OSMaskInterrupts", __OSMaskInterrupts},
    {"__OSUnmaskInterrupts", __OSUnmaskInterrupts},
    // OSCache.c
    {"DCEnable", nothing},
    {"DCInvalidateRange", nothing},
    {"DCFlushRange", nothing},
    {"DCStoreRange", nothing},
    {"DCFlushRangeNoSync", nothing},
    {"DCStoreRangeNoSync", nothing},
    {"ICInvalidateRange", nothing},
    {"ICFlashInvalidate", nothing},
    {"ICEnable", nothing},
    {"LCEnable", LCEnable},
    {"LCDisable", LCDisable},
    // OSContext.c
    {"OSSetCurrentContext", OSSetCurrentContext},
    {"OSGetCurrentContext", OSGetCurrentContext},
    {"OSGetStackPointer", OSGetStackPointer},
    {"OSClearContext", OSClearContext},
    // OSReset.c, OSResetSW.c
    {"OSRegisterResetFunction", OSRegisterResetFunction},
    {"OSResetSystem", OSResetSystem},
    {"OSGetResetCode", OSGetResetCode},
    {"OSGetResetButtonState", OSGetResetButtonState},
    // OSRtc.c
    {"__OSReadROM", __OSReadROM},
    {"__OSLockSram", __OSLockSram},
    {"__OSLockSramEx", __OSLockSramEx},
    {"__OSUnlockSram", __OSUnlockSram},
    {"__OSUnlockSramEx", __OSUnlockSramEx},
    {"__OSSyncSram", __OSSyncSram},
    {"OSGetSoundMode", OSGetSoundMode},
    {"OSSetSoundMode", OSSetSoundMode},
    {"OSGetProgressiveMode", OSGetProgressiveMode, nullptr, true},  // (NTSC's SDK)
    {"OSSetProgressiveMode", OSSetProgressiveMode, nullptr, true},
    {"OSGetEuRgb60Mode", OSGetEuRgb60Mode, nullptr, true},  // (PAL's SDK: sdk::pal_settings finds them)
    {"OSSetEuRgb60Mode", OSSetEuRgb60Mode, nullptr, true},
    {"OSGetLanguage", OSGetLanguage, nullptr, true},
    {"OSGetWirelessID", OSGetWirelessID},
    {"OSSetWirelessID", OSSetWirelessID},
    {"OSGetGbsMode", OSGetGbsMode},
    {"OSSetGbsMode", OSSetGbsMode},
    // OSTime.c
    {"OSGetTime", OSGetTime},
    {"OSGetTick", OSGetTick},
    {"__OSGetSystemTime", __OSGetSystemTime},
    {"OSTicksToCalendarTime", OSTicksToCalendarTime},
};

// (Billy Hatcher links OSGetFontEncode, 801D5120, and leaves it lifted with the rest of OSFont: it reads
// the TV format and VI's select register, which boot.cpp and hw.cpp answer as the console would.)

}  // namespace

void set_console(unsigned language, bool stereo, bool progressive, bool eurgb60) {
    // A language the disc hasn't (German on the USA disc) reads as its default.
    const qilin::Build& b = build::current();
    g_language = b.offers_language(language) ? language : b.default_language;
    g_stereo = stereo;
    // Progressive scan counts on an NTSC console, the 60 Hz mode on a PAL one.
    g_progressive = b.video == qilin::Video::Ntsc && progressive;
    g_eurgb60 = b.video == qilin::Video::Pal && eurgb60;
}

std::span<const rt::Provided> os_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}

void post_interrupt(std::function<void(Cpu&)> work) { g_pending.push_back(std::move(work)); }

bool call_interrupt_handler(Cpu& c, uint32_t n) {
    if (g_mask & (0x80000000u >> n)) return false;
    const uint32_t h = rt::peek32(kInterruptTable + 4 * n);
    if (!h) {
        // The OS's dispatcher returns to what was interrupted when nothing handles it (a handler
        // taken away, __OSSetInterruptHandler(n, NULL), while its device still finished something):
        // dropped, said once a source. It stopped the game.
        static uint32_t said = 0;
        if (!(said & (1u << n))) rt::log("interrupt %u has no handler: dropped, as the console's OS drops it", n);
        said |= 1u << n;
        return true;
    }
    guest_callback(c, h, n, rt::peek32(kCurrentContext));
    return true;
}
void raise_interrupt(uint32_t n) {
    post_interrupt([n](Cpu& c) {
        if (!call_interrupt_handler(c, n)) g_held |= 0x80000000u >> n;  // masked: held until it's unmasked
    });
}
bool interrupts_enabled() { return g_enabled; }
uint32_t interrupt_mask() { return g_mask; }

namespace {
const auto g_boot = std::chrono::steady_clock::now();
// On the console the time base counts from 1 January 2000, 00:00 local time
// (the boot ROM sets it from the clock chip and SRAM's counter bias), so
// OSGetTime is the date.
// Here: the PC's local time at start-up, then a steady clock.
const uint64_t g_epoch = [] {
    const std::time_t now = std::time(nullptr);
    // (No local time for a clock it can't convert: time() failing, or a date MSVC refuses, as one
    // before 1970. The console's clock then starts at 2000, not a crash before the window opens.)
    const std::tm* const converted = now == std::time_t(-1) ? nullptr : std::localtime(&now);  // before any other thread
    if (!converted) return uint64_t{0};
    const std::tm local = *converted;
    const int64_t days = days_from_civil(local.tm_year + 1900, unsigned(local.tm_mon + 1), unsigned(local.tm_mday)) -
                         days_from_civil(2000, 1, 1);
    const int64_t seconds = days * 86400 + local.tm_hour * 3600 + local.tm_min * 60 + std::min(local.tm_sec, 59);
    return static_cast<uint64_t>(std::max<int64_t>(seconds, 0)) * kTimerHz;
}();
}  // namespace

// Days since 1970-01-01 of a date in the proleptic Gregorian calendar, and back
// (Howard Hinnant's algorithms: exact for every date, no tables).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}
void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<int64_t>(yoe) + era * 400 + (m <= 2);
}

namespace {
// The time base's clock: the host's, less the menu's pauses and the stretches
// the host didn't run us (guest_clock.hpp).
GuestClock g_clock;
[[maybe_unused]] const bool g_clock_logged = (g_clock.on_gap = [](int64_t gap_ns) {
    rt::log("the host's clock moved %.1f s with nothing of the game running (the PC asleep, or the program stopped): "
            "the game's clock goes on from where it was", double(gap_ns) / 1e9);
}, true);
double g_speed = 1.0;  // set_clock_speed (tests): the guest's clock against the host's
int64_t host_ns() {
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_boot).count();
    return g_speed == 1.0 ? ns : int64_t(double(ns) * g_speed);
}
// A wait of `ns` of the guest's time, in the host's.
uint64_t host_wait(uint64_t ns) { return g_speed == 1.0 ? ns : uint64_t(double(ns) / g_speed); }
std::atomic<bool> g_pause_asked{false};  // for any reason below
bool g_menu_pause = false, g_background_pause = false, g_focus_pause = false;  // under g_pause_lock
// Never destroyed: a guest thread parked on them at exit (the window closed
// from the menu) would block glibc's pthread_cond_destroy (see gpu.cpp).
std::mutex& g_pause_lock = *new std::mutex;
std::condition_variable& g_pause_cv = *new std::condition_variable;
bool g_parked = false;  // under g_pause_lock
}  // namespace

// ---- BILLY_DETERMINISTIC (os.hpp's set_deterministic): the guest's own clock, in ns.
namespace {
std::atomic<bool>& g_det = g_deterministic;
std::atomic<int64_t> g_det_ns{0};
std::atomic<bool>& g_det_due = rt::g_poll_work;  // poll_point's work due at the next back edge (det_crossed, wake_idle)
thread_local bool tl_guest = false;
// What one reading of the clock by the game's thread costs it. Small against a frame (the game
// reads it some hundreds of times in one), large enough that a loop timing itself by the clock
// (OSGetTick until n ticks have passed) gets there in a few thousand passes.
constexpr int64_t kDetReadStep = 40;
// 1 January 2004, 12:00: the calendar of every deterministic run (seconds since 2000).
constexpr uint64_t kDetEpoch = (uint64_t{1461} * 86400 + 12 * 3600) * kTimerHz;
void det_crossed(int64_t ns);  // (below, beside the poll clock's deadline)
int64_t det_read() {
    if (!tl_guest) return g_det_ns.load(std::memory_order_relaxed);
    const int64_t v = g_det_ns.fetch_add(kDetReadStep, std::memory_order_relaxed) + kDetReadStep;
    det_crossed(v);
    return v;
}
}  // namespace

void set_deterministic() {
    g_det.store(true, std::memory_order_relaxed);
    rt::log("deterministic run (BILLY_DETERMINISTIC: tests only): the game's clock is its own, its calendar 2004-01-01");
}
void mark_guest_thread() { tl_guest = true; }

uint64_t time_base() {
    if (g_det.load(std::memory_order_relaxed)) return kDetEpoch + static_cast<uint64_t>(det_read()) * 81u / 2000u;
    return g_epoch + static_cast<uint64_t>(g_clock.read(host_ns)) * 81u / 2000u;  // 40.5 MHz
}
}  // namespace billy

namespace billy {
namespace {
// Lifted code's time base is this one (system.cpp's time_base), from before the first guest instruction.
[[maybe_unused]] const bool g_time_base_shared = (rt::set_time_base_source(time_base), true);
}  // namespace

void set_clock_speed(double speed) {
    g_speed = std::clamp(speed, 1.0, 16.0);  // (never slower: the clock must not go back)
    rt::log("the game's clock runs at %.2f times the host's (BILLY_SPEED: tests only)", g_speed);
}

uint64_t steady_ns_at(uint64_t t) {
    // (Deterministic: the guest's clock runs ahead of the host's by at most the host's wait for it.)
    int64_t since_boot = g_det.load(std::memory_order_relaxed) ? static_cast<int64_t>((t - std::min(t, kDetEpoch)) * 2000u / 81u)
                                                               : g_clock.host_at(static_cast<int64_t>((t - g_epoch) * 2000u / 81u));
    if (g_speed != 1.0) since_boot = int64_t(double(since_boot) / g_speed);
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(g_boot.time_since_epoch()).count() + since_boot);
}

uint64_t calendar_lag_ticks() {
    if (g_det.load(std::memory_order_relaxed)) return 0;
    const int64_t host = host_ns(), guest = g_clock.read([host] { return host; });
    return host > guest ? static_cast<uint64_t>(host - guest) * 81u / 2000u : 0;
}

namespace {
void ask_pause(bool& reason, bool on) {
    {
        std::lock_guard l(g_pause_lock);
        reason = on;
        g_pause_asked.store(g_menu_pause || g_background_pause || g_focus_pause, std::memory_order_relaxed);
    }
    g_pause_cv.notify_all();
}
}  // namespace

void request_pause(bool on) { ask_pause(g_menu_pause, on); }
namespace {
std::atomic<uint32_t> g_pause_at{UINT32_MAX};
}  // namespace
void request_pause_at(uint32_t frames) { g_pause_at.store(frames, std::memory_order_relaxed); }
bool take_pause_at(uint32_t frames) {
    uint32_t at = g_pause_at.load(std::memory_order_relaxed);
    if (at == UINT32_MAX || frames < at) return false;
    return g_pause_at.compare_exchange_strong(at, UINT32_MAX, std::memory_order_relaxed);
}
void request_background_pause(bool on) { ask_pause(g_background_pause, on); }
void request_focus_pause(bool on) { ask_pause(g_focus_pause, on); }

bool game_parked() {
    std::lock_guard l(g_pause_lock);
    return g_parked;
}

void park_if_requested() {
    if (!g_pause_asked.load(std::memory_order_relaxed)) return;
    std::unique_lock l(g_pause_lock);
    const bool froze = g_clock.freeze(host_ns());  // the time base stands still meanwhile
    g_parked = true;
    g_pause_cv.wait(l, [] { return !g_pause_asked.load(std::memory_order_relaxed); });
    g_parked = false;
    if (froze) g_clock.thaw(host_ns());
}

void add_timer_source(std::function<void()> poll, std::function<uint64_t()> deadline, bool exact) {
    g_timers.push_back({std::move(poll), std::move(deadline), exact});
}
void on_wpar_write(void (*reset)()) { g_wpar_reset = reset; }

namespace {
// The yielding before an exact deadline, timed for the report (idle_spin_ns).
std::atomic<uint64_t> g_spin_ns{0};
struct Spin {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~Spin() {
        g_spin_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                            std::memory_order_relaxed);
    }
};
}  // namespace
uint64_t idle_spin_ns() { return g_spin_ns.load(std::memory_order_relaxed); }

#if defined(_WIN32)
// Windows: an event for wakes and, per thread, a high-resolution waitable
// timer (Windows 10 1803 and later) for the deadline: it ends within about
// half a millisecond of the time asked, where a condition variable's wait
// ends on the 1 ms timer tick, up to 2 ms late. So the yielding before a
// retrace is 0.5 ms of a core instead of 1.5.
namespace {
std::atomic<bool> g_idle_woken{false};
HANDLE idle_event() {
    static const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // auto-reset
    return e;
}
struct IdleTimer {
    HANDLE h = nullptr;
    bool fine = false;
    IdleTimer() {
        h = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        fine = h != nullptr;
        if (!h) h = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);  // older Windows: the 1 ms tick's
    }
    ~IdleTimer() {  // (a guest thread that ends: its timer goes with it, not a handle left each time)
        if (h) CloseHandle(h);
    }
    IdleTimer(const IdleTimer&) = delete;
    IdleTimer& operator=(const IdleTimer&) = delete;
};
}  // namespace
static void idle_sleep_for(uint64_t ns, bool on_time) {
    using clock = std::chrono::steady_clock;
    const auto end = clock::now() + std::chrono::nanoseconds(ns);
    if (g_idle_woken.exchange(false, std::memory_order_acq_rel)) return;
    thread_local IdleTimer timer;
    const auto slack = timer.fine ? std::chrono::microseconds(500) : std::chrono::microseconds(1500);
    const auto os_end = on_time ? end - slack : end;
    const HANDLE event = idle_event();
    for (auto now = clock::now(); now < os_end; now = clock::now()) {
        DWORD r = WAIT_FAILED;
        if (timer.h && event) {
            LARGE_INTEGER due;
            due.QuadPart = -std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(os_end - now).count() / 100);
            if (SetWaitableTimer(timer.h, &due, 0, nullptr, nullptr, FALSE)) {
                const HANDLE both[2] = {event, timer.h};
                r = WaitForMultipleObjects(2, both, FALSE, INFINITE);
            }
        }
        // Without a timer (none could be made, or it couldn't be set) the wait is the event's own,
        // to the millisecond, or a plain sleep: it went straight to the yielding below, or (not on
        // time) returned at once, and the idle loop kept a core busy.
        if (r == WAIT_FAILED && event) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(os_end - clock::now()).count();
            r = WaitForSingleObject(event, static_cast<DWORD>(std::clamp<int64_t>(left, 0, 1000)));
        }
        if (r == WAIT_FAILED) {
            std::this_thread::sleep_until(os_end);
            break;
        }
        if (g_idle_woken.exchange(false, std::memory_order_acq_rel)) return;
        if (r != WAIT_OBJECT_0) break;  // the timer or the timeout: on to the last stretch
        // The event without the flag: a wake already taken. Wait on.
    }
    if (!on_time) return;
    const Spin spin;
    while (clock::now() < end) {  // the last stretch, as below
        if (g_idle_woken.exchange(false, std::memory_order_acq_rel)) return;
        rt::cpu_pause();  // (yielded, the core comes back milliseconds later on a busy computer)
    }
}
void wake_idle() {
    rt::g_poll_due.store(true, std::memory_order_relaxed);  // (a guest thread busy in a loop sees it at its next back edge)
    g_det_due.store(true, std::memory_order_relaxed);
    g_idle_woken.store(true, std::memory_order_release);
    if (const HANDLE e = idle_event()) SetEvent(e);
}
#else
namespace {
// Never destroyed: a guest thread idling at exit waits on them (see gpu.cpp).
std::mutex& g_idle_lock = *new std::mutex;
std::condition_variable& g_idle_cv = *new std::condition_variable;
std::atomic<bool> g_idle_woken{false};  // written under g_idle_lock; read without it while yielding
// How early an OS sleep may end up late: within ~100 us.
constexpr auto kSleepSlack = std::chrono::microseconds(250);
}  // namespace
static void idle_sleep_for(uint64_t ns, bool on_time) {
    using clock = std::chrono::steady_clock;
    const auto end = clock::now() + std::chrono::nanoseconds(ns);
    {
        std::unique_lock l(g_idle_lock);
        const auto os_end = on_time ? end - kSleepSlack : end;
        if (clock::now() < os_end)
            g_idle_cv.wait_until(l, os_end, [] { return g_idle_woken.load(std::memory_order_relaxed); });
        if (g_idle_woken.exchange(false, std::memory_order_relaxed) || !on_time) return;
    }
    // The last stretch: spin until the deadline or a wake. A retrace posted
    // a millisecond late is a frame paced a millisecond late; this costs at
    // most kSleepSlack of a core per deadline.
    const Spin spin;
    while (clock::now() < end) {
        if (g_idle_woken.load(std::memory_order_relaxed)) {
            std::lock_guard l(g_idle_lock);
            g_idle_woken.store(false, std::memory_order_relaxed);
            return;
        }
        rt::cpu_pause();  // (yielded, the core comes back milliseconds later on a busy computer)
    }
}
void wake_idle() {
    rt::g_poll_due.store(true, std::memory_order_relaxed);  // (a guest thread busy in a loop sees it at its next back edge)
    g_det_due.store(true, std::memory_order_relaxed);
    {
        std::lock_guard l(g_idle_lock);
        g_idle_woken.store(true, std::memory_order_relaxed);
    }
    g_idle_cv.notify_all();
}
#endif

namespace {
std::atomic<uint64_t> g_idle_ns{0};
}
void idle_sleep(uint64_t ns, bool on_time) {
    const auto t0 = std::chrono::steady_clock::now();
    if (g_det.load(std::memory_order_relaxed)) {
        // The guest's clock goes straight on to the end of the wait, whatever wakes the host meanwhile;
        // the host waits for its own clock (times BILLY_SPEED) to catch up, so the game keeps its pace.
        const int64_t target = g_det_ns.load(std::memory_order_relaxed) + static_cast<int64_t>(ns);
        const int64_t host = host_ns();
        if (target > host) {
            const DetHostWait pacing;
            idle_sleep_for(host_wait(static_cast<uint64_t>(target - host)), false);
        }
        int64_t was = g_det_ns.load(std::memory_order_relaxed);
        while (was < target && !g_det_ns.compare_exchange_weak(was, target, std::memory_order_relaxed)) {
        }
        det_crossed(target);
        g_idle_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                            std::memory_order_relaxed);
        return;
    }
    idle_sleep_for(host_wait(ns), on_time);
    g_idle_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                        std::memory_order_relaxed);
}
uint64_t idle_time_ns() { return g_idle_ns.load(std::memory_order_relaxed); }

// ---- the poll clock (start_poll_clock): its thread sets rt::g_poll_due for
// lifted loops when the next deadline comes. The guest's thread publishes the
// deadline wherever it works it out; the clock waits for it, woken early if a
// sooner one is published.
namespace {
std::atomic<uint64_t> g_poll_points{0}, g_clock_sets{0};
std::atomic<uint64_t> g_due_at{UINT64_MAX};  // the next deadline, as the guest's thread last published it
std::atomic<uint64_t> g_published_at{0};     // when (time base)
std::atomic<uint64_t> g_clock_until{0};      // what the clock waits for
std::atomic<bool> g_clock_running{false};
#if defined(_WIN32)
HANDLE clock_event() {
    static const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // auto-reset
    return e;
}
void wake_clock() {
    if (const HANDLE e = clock_event()) SetEvent(e);
}
#else
// Never destroyed: the clock thread is detached and may be waiting on them at
// exit, where glibc's pthread_cond_destroy would block (see gpu.cpp).
std::mutex& g_clock_lock = *new std::mutex;
std::condition_variable& g_clock_cv = *new std::condition_variable;
bool g_clock_woken = false;  // under g_clock_lock
void wake_clock() {
    {
        std::lock_guard l(g_clock_lock);
        g_clock_woken = true;
    }
    g_clock_cv.notify_one();
}
#endif
void publish_deadline(uint64_t t, uint64_t now) {
    // Woken only for a deadline sooner than its wait. The clock stores its wait and then reads
    // the deadline again, this exchanges the deadline and then reads the wait (all four
    // sequentially consistent): one of the two sees the other's, so no sooner deadline is
    // missed. A wake made before the clock's wait starts stays set.
    const uint64_t was = g_due_at.exchange(t);
    g_published_at.store(now, std::memory_order_relaxed);
    if (t < was && t < g_clock_until.load() && g_clock_running.load(std::memory_order_relaxed)) wake_clock();
}
// Deterministic runs have no poll clock: the game's own reading of its clock past the next
// deadline raises the flag, at the same instruction every run.
//
// In a deterministic run every lifted back edge comes to poll_point (the flag stays set), which
// counts them and does its work only when this says (g_det_due) or a loop is found spinning.
void det_crossed(int64_t ns) {
    const uint64_t due = g_due_at.load(std::memory_order_relaxed);
    if (due != UINT64_MAX && kDetEpoch + static_cast<uint64_t>(ns) * 81u / 2000u >= due) g_det_due.store(true, std::memory_order_relaxed);
}
// A loop that never reads the clock and was never found to be one that waits (recomp's idle
// loops) would spin for ever with nothing due. The game's own back edges find it: kDetSpinEdges
// of them with the guest's clock standing still and the game's thread not waiting on the host,
// and the safe point moves the clock on to the next deadline, as an idle wait would; while only
// those moves move it (a loop waiting out a load, a second of the game's time and 60 retraces),
// every kDetStillEdges. Counted, not timed, the move comes at the same instruction every run.
// (Timed on the host, 250 ms and then 50 ms apart, a load's wait stood the run still for 14 to 17
// seconds, and where the move came depended on the host's speed.)
std::atomic<bool> g_det_kick{false};
std::atomic<int64_t> g_det_after_kick{-1};  // the clock just after the last kick's move
constexpr uint32_t kDetEdgeLook = 4096;                   // back edges between looks at the clock
constexpr uint32_t kDetSpinLooks = 1024, kDetStillLooks = 64;  // 4 M back edges, then 256 K
// The guest's threads run one at a time (threads.cpp): these are only ever the running one's.
uint32_t g_det_edges = 0, g_det_still = 0;
int64_t g_det_seen = -1;
// Whether the clock stands where the last kick left it: within kDetKickNear of it, for the loop,
// or what it called, reads the clock a few times after a kick before it spins still again (each
// read moves it kDetReadStep). Compared for equality, the loop waiting out a load always took
// the 4 M edges, never the 256 K.
constexpr int64_t kDetKickNear = 50'000;  // ns: 1250 reads
bool det_near_kick(int64_t now) {
    const int64_t kick = g_det_after_kick.load(std::memory_order_relaxed);
    return kick >= 0 && now >= kick && now - kick < kDetKickNear;
}
// A back edge in a deterministic run: true when poll_point's work is due (an interrupt's time
// came, or the loop spins and the clock is to move on: g_det_kick).
bool det_back_edge() {
    if (g_det_due.load(std::memory_order_relaxed)) {
        g_det_due.store(false, std::memory_order_relaxed);
        return true;
    }
    if (++g_det_edges < kDetEdgeLook) [[likely]] return false;
    g_det_edges = 0;
    const int64_t now = g_det_ns.load(std::memory_order_relaxed);
    if (now != g_det_seen) {
        g_det_seen = now;
        g_det_still = 0;
        return false;
    }
    const bool still_spinning = det_near_kick(now);
    if (++g_det_still < (still_spinning ? kDetStillLooks : kDetSpinLooks)) return false;
    g_det_still = 0;
    if (g_det_host_waits.load(std::memory_order_relaxed) != 0) return false;
    g_det_kick.store(true, std::memory_order_relaxed);
    return true;
}
// The last resort, on the host's clock, for a wait that makes no back edges at all: the clock
// standing still for two seconds with the game's thread not waiting on the host.
void det_watch() {
    rt::set_thread_role("the deterministic clock's watchdog");
    constexpr auto kDetStuck = std::chrono::seconds(2);
    int64_t last = -1;
    for (;;) {
        std::this_thread::sleep_for(kDetStuck);
        const int64_t now = g_det_ns.load(std::memory_order_relaxed);
        if (now == last && g_det_host_waits.load(std::memory_order_relaxed) == 0 && !game_parked()) {
            static unsigned said = 0;
            if (said++ < 3) rt::log("deterministic run: the clock stood still for 2 s of the host's time with no back edge spinning: moved on (this run may not repeat exactly)");
            g_det_kick.store(true, std::memory_order_relaxed);
            g_det_due.store(true, std::memory_order_relaxed);
        }
        last = now;
    }
}
}  // namespace


void note_deadline(uint64_t t) {
    if (t < g_due_at.load(std::memory_order_relaxed)) publish_deadline(t, time_base());
}

uint64_t next_timer_deadline(bool& exact) {
    uint64_t t = UINT64_MAX, t_exact = UINT64_MAX;
    for (const auto& timer : g_timers) {
        const uint64_t d = timer.deadline();
        t = std::min(t, d);
        if (timer.exact) t_exact = std::min(t_exact, d);
    }
    // An inexact one just before an exact one is met on time too: a wake as late as the OS's
    // slack (up to a couple of milliseconds) would make the exact one late with it.
    exact = t_exact != UINT64_MAX && t_exact - t <= kTimerHz / 500;
    publish_deadline(t, time_base());
    return t;
}
uint64_t next_timer_deadline() {
    bool exact;
    return next_timer_deadline(exact);
}
bool has_pending_interrupts() { return !g_pending.empty(); }
void set_interrupts_enabled(bool on) { g_enabled = on; }
bool in_interrupt() { return g_in_interrupt; }

namespace {
void poll_timers() {
    for (const auto& timer : g_timers) timer.poll();
}

bool run_pending(Cpu& c) {
    poll_timers();
    bool ran = false;
    while (!g_pending.empty()) {
        auto work = std::move(g_pending.front());
        g_pending.pop_front();
        g_enabled = false;  // handlers run with interrupts off
        g_in_interrupt = true;
        work(c);
        g_in_interrupt = false;
        g_enabled = true;
        ran = true;
    }
    if (ran) next_timer_deadline();  // handlers set timers (the next audio DMA): published for the poll clock
    return ran;
}
}  // namespace

void deliver_interrupts(Cpu& c) {
    if (!g_enabled || g_in_interrupt) return;
    if (run_pending(c)) preempt(c);
}

// The timer sources publish when the next of them is due, and whatever comes from another thread
// sets g_poll_due (wake_idle). Before the one and without the other there is nothing to ask them,
// but for something set without a word: hence once in a quarter of a millisecond all the same.
// (Asking them reads the host's clock several times, which was a fifth of a sound thread's work.)
// A deterministic run asks every time: there each reading of the clock moves it on.
namespace {
void (*g_between_polls)() = nullptr;
uint64_t g_sources_asked = 0;  // when deliver_restored last asked them (the guest's threads run one at a time)
}  // namespace
void set_between_polls(void (*work)()) { g_between_polls = work; }
void deliver_restored(Cpu& c) {
    if (!g_enabled || g_in_interrupt) return;
    if (g_det.load(std::memory_order_relaxed) || rt::g_poll_due.load(std::memory_order_relaxed) || has_pending_interrupts()) return deliver_interrupts(c);
    const uint64_t now = time_base();
    if (now < g_due_at.load(std::memory_order_relaxed) && now - g_sources_asked < kTimerHz / 4000) {
        if (g_between_polls) g_between_polls();
        return;
    }
    g_sources_asked = now;
    if (run_pending(c)) preempt(c);
    else next_timer_deadline();  // (published anew: the next calls go by it)
}

namespace {
std::atomic<bool> g_masked_poll_report{false};
}  // namespace
void request_masked_poll_report(bool on) { g_masked_poll_report.store(on, std::memory_order_release); }

void poll_loop(Cpu& c) {
    if (g_enabled && !g_in_interrupt) {
        if (run_pending(c)) {
            preempt(c);
            return;
        }
    } else {
        poll_timers();  // the hardware's state moves on; delivery waits
        // A game standing still in a loop with interrupts off (the AI library's timing of the sample
        // counter: a black window for good on Linux before 0.5.0) never takes the retrace that would
        // report it: said here.
        if (g_masked_poll_report.load(std::memory_order_relaxed) && g_masked_poll_report.exchange(false, std::memory_order_acq_rel)) {
            rt::log("the game's thread is in a loop polling the hardware with interrupts %s (lr %08X); its threads:",
                    g_in_interrupt ? "being handled" : "off", c.lr);
            log_threads();
        }
    }
    // Nothing came: wait for the next timed event, a millisecond at most, rather than spin.
    // Only a timer's own deadline needs meeting on time; the millisecond is a bound. Every
    // timer's, exact or not: a loop polling the hardware may be timing it (the SDK's AI
    // initialisation measures the sample counter's steps, and retries for seconds while
    // they come late).
    // A loop timing the AI's sample counter (AIInit's __AI_SRC_INIT) wakes at its next step, on
    // time: a millisecond late, the SDK took every measurement as wrong and tried again for 30 s
    // or more before the game drew anything (ai_counter_next_step).
    const uint64_t now = time_base(), timer = std::min(next_timer_deadline(), ai_counter_next_step());
    const uint64_t next = std::min(timer, now + kTimerHz / 1000);
    if (next > now) idle_sleep((next - now) * 2000 / 81, next == timer);
}

// The boot's wait for its first files (8000F05C) asks DVDGetDriveStatus over and over in a
// loop of calls far too large for the lifter's idle loops (recomp/src/idle.cpp): a core
// spun for two seconds. The question (the caller's return address, LR, which that loop asks
// from two places, and `what`, a command block's address) asked again within a millisecond
// is that loop; a status asked once a frame, or of each of several blocks in turn, never
// waits here.
void status_poll(Cpu& c, uint32_t what) {
    struct Asked {
        uint32_t lr = 0, what = 0;
        uint64_t at = 0;
    };
    static Asked recent[4];
    static unsigned next = 0;
    const uint64_t now = time_base();
    Asked* same = nullptr;
    for (Asked& a : recent)
        if (a.lr == c.lr && a.what == what) same = &a;
    if (same && now - same->at < kTimerHz / 1000) poll_loop(c);
    else deliver_interrupts(c);
    if (!same) same = &recent[next++ % 4], same->lr = c.lr, same->what = what;
    same->at = time_base();
}

uint64_t poll_point_count() { return g_poll_points.load(std::memory_order_relaxed); }
uint64_t poll_clock_count() { return g_clock_sets.load(std::memory_order_relaxed); }

void poll_point(Cpu& c) {
    if (g_det.load(std::memory_order_relaxed)) {
        if (!det_back_edge()) return;  // (the flag stays set: every back edge is counted)
    } else {
        rt::g_poll_due.store(false, std::memory_order_relaxed);
    }
    g_poll_points.fetch_add(1, std::memory_order_relaxed);
    bool kicked = false;
    if (g_det_kick.exchange(false, std::memory_order_relaxed)) {  // (det_back_edge: a loop spinning on nothing)
        const uint64_t now = time_base(), next = next_timer_deadline();
        if (next != UINT64_MAX && next > now) {
            static unsigned said = 0, spins = 0;
            const bool again = det_near_kick(g_det_ns.load(std::memory_order_relaxed));
            if (!again) ++spins;
            if (said++ < 5)
                rt::log("deterministic run: the game's thread (in a function called from %08X) spun with its clock standing still "
                        "(%u back edges): on to the next deadline, as an interrupt's wait would (spin %u)",
                        c.lr, kDetEdgeLook * (again ? kDetStillLooks : kDetSpinLooks), spins);
            idle_sleep((next - now) * 2000 / 81, true);
            kicked = true;
        }
    }
    if (g_enabled && !g_in_interrupt) deliver_interrupts(c);
    else poll_timers();
    next_timer_deadline();  // published: the clock's next wait
    // (After the interrupts it let in: their handlers' reads are the kick's too, not the loop's.)
    if (kicked) g_det_after_kick.store(g_det_ns.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

namespace {
// Wait until the time base reaches `until`, or wake_clock.
void clock_wait(uint64_t until) {
    const uint64_t now = time_base();
    if (until <= now) return;
    const int64_t ns = static_cast<int64_t>(host_wait(std::min<uint64_t>(until - now, kTimerHz) * 2000 / 81));
#if defined(_WIN32)
    // A high-resolution waitable timer (as idle_sleep_for's): within half a
    // millisecond of the deadline, where a sleep ends on the 1 ms tick.
    thread_local IdleTimer timer;
    const HANDLE event = clock_event();
    LARGE_INTEGER due;
    due.QuadPart = -std::max<int64_t>(1, ns / 100);
    if (timer.h && event && SetWaitableTimer(timer.h, &due, 0, nullptr, nullptr, FALSE)) {
        const HANDLE both[2] = {event, timer.h};
        if (WaitForMultipleObjects(2, both, FALSE, INFINITE) != WAIT_FAILED) return;
    }
    // A normal event wait still notices a new deadline if the timer is unavailable.
    const auto milliseconds = static_cast<DWORD>((ns + 999999) / 1000000);
    if (event && WaitForSingleObject(event, milliseconds) != WAIT_FAILED) return;
    std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
#else
    std::unique_lock l(g_clock_lock);
    g_clock_cv.wait_for(l, std::chrono::nanoseconds(ns), [] { return g_clock_woken; });
    g_clock_woken = false;
#endif
}

void clock_main() {
    set_this_thread_priority(Priority::clock);  // late, it makes a deadline late
    rt::set_thread_role("the poll clock");
    constexpr uint64_t kRetry = kTimerHz / 1000, kStale = kTimerHz / 250;  // 1 ms, 4 ms
    const auto set = [] {
        rt::g_poll_due.store(true, std::memory_order_relaxed);
        g_clock_sets.fetch_add(1, std::memory_order_relaxed);
    };
    for (uint64_t flagged_stale = UINT64_MAX;;) {
        const uint64_t now = time_base(), due = g_due_at.load(std::memory_order_relaxed);
        const uint64_t published = g_published_at.load(std::memory_order_relaxed);
        uint64_t until;
        if (now >= due) {
            // Due: the flag, and again a millisecond after the guest takes it
            // while it stays undelivered (the guest has interrupts off). Not
            // taken: the guest's thread is asleep or parked, and wakes itself.
            if (rt::g_poll_due.load(std::memory_order_relaxed)) {
                until = now + kStale;
            } else {
                set();
                until = now + kRetry;
            }
        } else if (now >= published + kStale && flagged_stale != published) {
            // Nothing published for 4 ms: a timer may have been set since
            // without a word (an audio DMA started by the game's own code).
            set();
            flagged_stale = published;
            until = due;
        } else {
            until = flagged_stale == published ? due : std::min(due, published + kStale);
        }
        g_clock_until.store(until);
        // A deadline published meanwhile that ends the wait sooner (publish_deadline). Against
        // `until`, not `due`: when already due the wait runs past it.
        if (const uint64_t d = g_due_at.load(); d != due && d < until) continue;
        clock_wait(until);
    }
}
}  // namespace

void start_poll_clock() {
    // BILLY_POLL=0: no safe points in loops, as before them; BILLY_POLL=ms: the
    // flag every millisecond, deadline or not (development: to measure against).
    const char* mode = std::getenv("BILLY_POLL");
    if (mode && std::strcmp(mode, "0") == 0) return;
    // (Anything else is the clock as normal, said: "10" or "00" turned it off, a typing mistake
    // leaving lifted loops without safe points.)
    if (mode && *mode && std::strcmp(mode, "ms") != 0) rt::log("BILLY_POLL=%s: expected 0 or ms; the poll clock as normal", mode);
    if (mode && std::strcmp(mode, "ms") == 0) {
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                rt::g_poll_due.store(true, std::memory_order_relaxed);
                g_clock_sets.fetch_add(1, std::memory_order_relaxed);
            }
        }).detach();
        return;
    }
    if (g_det.load(std::memory_order_relaxed)) {  // (the game's own readings say what's due: det_crossed, det_back_edge)
        rt::g_poll_counted.store(true, std::memory_order_relaxed);
        rt::g_poll_due.store(true, std::memory_order_relaxed);
        std::thread(det_watch).detach();
        return;
    }
    g_clock_running.store(true, std::memory_order_relaxed);
    rt::needed_thread("the game's clock", clock_main).detach();
}

bool deliver_interrupts_idle(Cpu& c) {
    const bool was = g_enabled;
    g_enabled = true;
    const bool ran = run_pending(c);
    g_enabled = was;
    return ran;
}

void guest_callback(Cpu& c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) {
    const Cpu saved = c;
    // A frame of its own below the interrupted code's, chained to it for backtraces.
    c.r[1] = (saved.r[1] - 0x100u) & ~15u;
    rt::poke32(c.r[1], saved.r[1]);
    c.r[3] = a0;
    c.r[4] = a1;
    c.r[5] = a2;
    c.lr = 0;
    rt::call(c, fn);
    c = saved;
}
void guest_callback(Cpu& c, uint32_t fn, uint32_t a0, uint32_t a1) { guest_callback(c, fn, a0, a1, c.r[5]); }

}  // namespace billy
