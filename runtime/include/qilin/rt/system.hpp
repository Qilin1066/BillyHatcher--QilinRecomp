// The guest machine the lifted program runs on: its memory, the function
// table the dispatcher searches, the registry of native replacements, and the
// one way the runtime stops when something isn't handled: fatal(), which names
// what was reached and prints the guest call stack.
//
// One guest per process, so this is a set of free functions over one state.
//
// Runtime code: no std::format here (macOS 10.15, see CMakeLists.txt).
#pragma once

#include <cstdint>
#include <span>

#include "qilin/rt/cpu.hpp"

#if defined(__GNUC__) || defined(__clang__)
#define QILIN_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define QILIN_PRINTF(f, a)
#endif

namespace qilin::rt {

// What qilin lift generates (functions.hpp, table.cpp, replaced.cpp).
struct FunctionEntry {
    uint32_t address;
    GuestFn fn;
};
struct ReplacedEntry {
    uint32_t address;
    const char* library;
    bool dropped;  // dropped code never runs; replaced code runs natively
};
struct Program {
    std::span<const FunctionEntry> functions;  // sorted by address
    std::span<const ReplacedEntry> replaced;   // sorted by address
    // Functions the plan wraps: the address is the runtime's, as a replaced one's is (direct and
    // indirect calls reach the native wrapper), and the lifted original is here for it to call.
    std::span<const FunctionEntry> wrapped = {};  // sorted by address
};

// A native replacement for a guest function: arguments in r3-r10 and f1-f8,
// results in r3 (r4) or f1, as the PowerPC EABI passes them.
using Replacement = void (*)(Cpu&);
struct Provided {
    uint32_t address;
    const char* name;
    Replacement fn;
};

// Reserve the 4 GB guest address space and back the GameCube's MEM1
// (0x80000000, 24 MB) and locked cache (0xE0000000, 16 KB). Fails loudly.
void init(const Program& program);

// Register replacements. Each address must be one the program replaces or
// drops: registering a lifted function is a mistake and stops the runtime.
void provide(std::span<const Provided> replacements);

// Hardware register accesses and the CPU's of the EFB (its colour from
// 0xC8000000, its depth from 0xC8400000) go to these callbacks.
using MmioRead = uint32_t (*)(Cpu&, uint32_t address, unsigned size);
using MmioWrite = void (*)(Cpu&, uint32_t address, uint32_t value, unsigned size);
void set_mmio(MmioRead read, MmioWrite write);

// Lifted poll loops (a branch back over only loads and compares) call this on
// every pass, with the registers written back: where interrupts can arrive.
// Without one, they spin.
using IdleHook = void (*)(Cpu&);
void set_idle(IdleHook hook);
// Every other lifted loop tests rt::g_poll_due on its way round (cpu.hpp) and
// calls this when it is set: the hook clears the flag and delivers what's due.
// Whoever keeps time sets the flag (from any thread). Without a hook, nothing.
void set_poll(IdleHook hook);

// A Cpu for a new guest thread: zeroed registers, guest memory and the hooks.
Cpu new_cpu();
// The GameCube time base runs at one quarter of the bus clock (40.5 MHz).
uint64_t time_base();
// Where the program keeps the game's own clock, lifted code's time base (mftb, the decrementer)
// reads that instead (set before any guest code runs).
void set_time_base_source(uint64_t (*source)());
uint8_t* guest_base();

// The lifted original of a function the plan wraps (plan.tsv's `wrap`), for its
// native wrapper to call around its own work. Fatal if the plan doesn't wrap `address`.
GuestFn wrapped(uint32_t address);

// Call the guest function at `address` (lifted, or replaced): fatal if there's none.
void call(Cpu& c, uint32_t address);
// Calls to [actual, actual + size) go to the function lifted at lifted + (address - actual):
// a module the game linked elsewhere than its code was lifted for. size 0 removes it.
void set_code_alias(uint32_t actual, uint32_t size, uint32_t lifted);
// The start of the function holding `address`, or 0.
uint32_t function_containing(uint32_t address);

[[noreturn]] void fatal(Cpu* c, const char* format, ...) QILIN_PRINTF(2, 3);
void log(const char* format, ...) QILIN_PRINTF(1, 2);

// Guest memory from native code, in the guest's byte order.
inline uint8_t* guest_ptr(uint32_t a) { return guest_base() + a; }
inline uint32_t peek32(uint32_t a) {
    uint32_t v;
    std::memcpy(&v, guest_ptr(a), 4);
    return std::byteswap(v);
}
inline uint16_t peek16(uint32_t a) {
    uint16_t v;
    std::memcpy(&v, guest_ptr(a), 2);
    return std::byteswap(v);
}
inline void poke32(uint32_t a, uint32_t v) {
    v = std::byteswap(v);
    std::memcpy(guest_ptr(a), &v, 4);
}
inline void poke16(uint32_t a, uint16_t v) {
    v = std::byteswap(v);
    std::memcpy(guest_ptr(a), &v, 2);
}
inline void poke8(uint32_t a, uint8_t v) { *guest_ptr(a) = v; }

}  // namespace qilin::rt
