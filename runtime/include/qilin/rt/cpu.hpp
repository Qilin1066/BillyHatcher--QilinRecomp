// The guest CPU state and memory access that lifted code compiles against.
//
// Lifted functions take a `Cpu&`. Inside a function the guest registers live in
// host locals; they are written back to the Cpu, and read again, only around
// calls and returns, where another function can see them
// (docs/recompiler-core.md, "Lifter").
//
// Runtime code: no std::format here (macOS 10.15, see CMakeLists.txt).
#pragma once

#include <atomic>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>  // __cpuid, __iso_volatile_load8
#if defined(__AVX2__) || defined(_M_X64)
#include <immintrin.h>  // fused(): MSVC's std::fma is a call even with /arch:AVX2
#endif
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>  // SSE2
#endif
// Single mode's paired singles as vectors (ps::V, at the end): which implementation.
#if defined(QILIN_PS_SCALAR)
#define QILIN_PS_IMPL 0
#elif defined(QILIN_PS_NEON_SHIM) || defined(__aarch64__) || defined(_M_ARM64)
#define QILIN_PS_IMPL 2
#elif defined(__x86_64__) || defined(_M_X64)
#define QILIN_PS_IMPL 1
#else
#define QILIN_PS_IMPL 0
#endif
#if QILIN_PS_IMPL == 1
#include <emmintrin.h>
#if defined(__SSE4_1__) || defined(__AVX__)
#define QILIN_PS_SSE41 1
#include <smmintrin.h>
#endif
#if defined(__FMA__)
#include <immintrin.h>  // (MSVC's comes in above)
#endif
#elif QILIN_PS_IMPL == 2 && !defined(QILIN_PS_NEON_SHIM)  // (the shim: the NEON code run on x86 by tests)
#include <arm_neon.h>
#endif

// The lifted code's hottest helpers are forced inline: in a large lifted
// function the compiler's own limits otherwise leave a call (and its register
// spills) behind every load and store. Their rare paths stay out of line.
#if defined(_MSC_VER) && !defined(__clang__)
#define QILIN_INLINE __forceinline
#define QILIN_OUTLINE __declspec(noinline) inline
#define QILIN_COLD_OUTLINE __declspec(noinline) inline  // MSVC has no "cold"
#else
#define QILIN_INLINE [[gnu::always_inline]] inline
#define QILIN_OUTLINE [[gnu::noinline]] inline
#define QILIN_COLD_OUTLINE [[gnu::noinline, gnu::cold]] inline
#endif
// The floating-point helpers' rare paths (a NaN, a denormal, a tie), called from every
// check in single-mode code. With the usual convention such a call clobbers every
// vector register (all of them on x86-64 SysV, all but d8-d15's low halves on ARM64),
// so the lifted function keeps its floats on the stack around each of hundreds of
// checks, though the call almost never happens. Clang's preserve_all makes the rare
// path save what it uses instead. (GCC and MSVC have no such convention; Windows x64
// keeps xmm6-xmm15 anyway. Apple's Clang is left out until checked.)
// A single-mode function's double version (lift.cpp): taken only when a register
// holds a double where floats were expected, which no profile of the game has
// caught happening; a quarter of the lifted code. Out of the hot code's way, and
// built for size where the compiler can be told so per function (GCC's cold
// implies it; MSVC has no such attribute).
#if defined(__clang__)
#define QILIN_TWIN [[gnu::cold, clang::minsize]]
#elif defined(__GNUC__)
#define QILIN_TWIN [[gnu::cold]]
#else
#define QILIN_TWIN
#endif
// Not on x86-64 with AVX: Clang (17 to 23 at least) saves the ymm registers such a function
// uses, as preserve_all asks, then ends it with a vzeroupper all the same, which zeroes the
// upper halves of every ymm register its caller kept across the call (the sequence test's
// stmw stored zeros for guest registers held there). The usual
// convention there, under its own mangled name (abi_tag), so that a caller built with AVX
// never links to a copy from a file built without it, which keeps the other convention.
// (Without AVX only from Clang 22 on: 19 and 21 at least end such a function with a "pop rcx" that
// should only move the stack pointer, and the caller's value in rcx is gone. Seen in read16_any.)
#if defined(__clang__) && !defined(__apple_build_version__) && __clang_major__ >= 17 && defined(__x86_64__) && defined(__AVX__)
#define QILIN_RARE [[gnu::abi_tag("avx")]] QILIN_COLD_OUTLINE
#elif defined(__clang__) && !defined(__apple_build_version__) && ((defined(__x86_64__) && __clang_major__ >= 22) || (defined(__aarch64__) && __clang_major__ >= 17))
#define QILIN_RARE [[clang::preserve_all]] QILIN_COLD_OUTLINE
#else
#define QILIN_RARE QILIN_COLD_OUTLINE
#endif

namespace qilin::rt {

static_assert(std::endian::native == std::endian::little, "hosts are little-endian; the guest is big-endian");

struct Cpu;
using GuestFn = void (*)(Cpu&);

// Called for an access outside cached MEM1 (hardware registers, the
// write-gather pipe, uncached mirrors, the locked cache), for an indirect call,
// when guest code traps, and when a replaced or dropped function is called
// (the runtime runs its native replacement). Each must not return if it can't
// handle the case.
struct CpuHooks {
    uint32_t (*read)(Cpu&, uint32_t addr, unsigned size);
    void (*write)(Cpu&, uint32_t addr, uint32_t value, unsigned size);
    void (*call)(Cpu&, uint32_t target);  // bctrl / bctr / blrl to a computed address
    void (*trap)(Cpu&, uint32_t pc, const char* why);  // must not return
    void (*replaced)(Cpu&, uint32_t function);         // a function the plan replaces or drops was called
    void (*idle)(Cpu&);  // the back edge of a poll loop: a chance for interrupts to arrive (registers written back)
    void (*poll)(Cpu&);  // the back edge of any other loop, when g_poll_due is set: likewise, with only r1 written back
    uint64_t (*time_base)();
};

// Safe points in long loops. Interrupts reach lifted code only where it lets
// them (a replaced call, a poll loop); a loop that calls nothing (decompressing
// a file, decoding a movie frame) would hold them back for as long as it runs,
// and the sound's DMA interrupt can't wait 40 ms. So every backward branch
// tests this flag, one load and a branch that is never taken until the
// runtime's clock sets it (about every millisecond, and whenever something
// is due), and then calls hooks->poll. The hook must leave the Cpu as it found
// it (an interrupt's handler saves and restores it; a thread switch comes back
// to the same one): the function's registers stay in its locals, and only the
// stack pointer is written back first, for the handler's frame to go below.
inline std::atomic<bool> g_poll_due{false};
QILIN_INLINE bool poll_due() {
#if defined(_MSC_VER) && !defined(__clang__)
    // (What a relaxed load is on MSVC, as its <atomic> has it: std::atomic's own load is left a call in a large function.)
    return __iso_volatile_load8(reinterpret_cast<const volatile char*>(&g_poll_due)) != 0;
#else
    return g_poll_due.load(std::memory_order_relaxed);
#endif
}
// A host that counts back edges (Billy Hatcher's deterministic runs) keeps g_poll_due set, so
// every one reaches hooks->poll, and says in g_poll_work what g_poll_due otherwise means: work is
// due at the next. Native paths that leave a loop's safe points out (native_memory.hpp) ask this.
inline std::atomic<bool> g_poll_counted{false}, g_poll_work{false};
inline bool poll_work_due() {
    return g_poll_counted.load(std::memory_order_relaxed) ? g_poll_work.load(std::memory_order_relaxed) : poll_due();
}

// State visible to guest startup code. The host still uses fixed memory mappings
// and coherent memory; these fields do not schedule interrupts or cache DMA.
struct Cpu {
    static constexpr uint32_t kProblemState = 1u << 14;
    static constexpr uint32_t kFloatingPointAvailable = 1u << 13;
    static constexpr uint32_t kInstructionCacheInvalidate = 1u << 11;
    static constexpr uint32_t kHid2Writable = 0xF0FF0000u;
    static constexpr uint32_t kHid2QueueLength = 0x0F000000u;
    uint32_t r[32] = {};
    uint32_t cr = 0;  // CR0 in the top four bits, as mfcr reads it
    uint32_t lr = 0, ctr = 0;
    // L2 invalidation is immediate with coherent host memory.
    uint32_t msr = 0, hid0 = 0, hid2 = 0, l2cr = 0;
    // Startup can clear or freeze the counters. No performance events are generated.
    static constexpr uint32_t kPerformanceFreeze = 0x80000000u;
    uint32_t dec_value = 0xFFFFFFFFu;
    uint64_t dec_written_at = 0;
    uint32_t read_decrementer() const {
        return dec_value - static_cast<uint32_t>(hooks->time_base() - dec_written_at);
    }
    void write_decrementer(uint32_t value) {
        dec_written_at = hooks->time_base();
        dec_value = value;
    }
    uint32_t mmcr0 = 0;
    uint32_t pmc[4] = {};
    void set_l2cr(uint32_t value) { l2cr = value & ~1u; } // L2IP is read-only.
    // The locked cache's DMA registers (DMA_U, SPR 922; DMA_L, SPR 923): lock_dma, below.
    uint32_t dmau = 0, dmal = 0;
    uint32_t xer_so = 0, xer_ov = 0, xer_ca = 0, xer_bc = 0;  // XER's bits, one per word
    uint32_t gqr[8] = {};
    double ps0[32] = {}, ps1[32] = {};  // FPRs: ps0 is the double the FP instructions use, ps1 the paired-single half
    uint32_t fpscr = 0;
    uint32_t reserve = 0, reserved = 0;  // lwarx's reservation
    uint8_t* mem = nullptr;              // base of the 4 GB guest address space
    const CpuHooks* hooks = nullptr;

    uint32_t xer() const { return xer_so << 31 | xer_ov << 30 | xer_ca << 29 | (xer_bc & 0x7F); }
    void set_xer(uint32_t v) {
        xer_so = v >> 31;
        xer_ov = (v >> 30) & 1;
        xer_ca = (v >> 29) & 1;
        xer_bc = v & 0x7F;
    }
};

// The guest is a GameCube: cached MEM1 (0x80000000, 24 MB) and the 16 KB
// locked cache (0xE0000000) are plain host memory at mem + address, kept in
// the guest's byte order; there is no MEM2. Accesses from 0xC0000000 to
// 0xDFFFFFFF take the slow branch: the uncached mirror of MEM1 and the
// write-gather pipe are handled there, the rest (the hardware registers at
// 0xCC000000) by the hooks. Anywhere else nothing backs, so an access faults
// and the crash report names the address.
constexpr uint32_t kSlowFrom = 0xC0000000u, kSlowSize = 0x20000000u;
QILIN_INLINE bool is_slow(uint32_t a) { return a - kSlowFrom < kSlowSize; }

// The write-gather pipe (0xCC008000-0xCC00801F), if the game's runtime set
// one: stores there go straight to it instead of through the hooks and the
// hardware-register table. A game streams megabytes a second through it, four
// bytes at a time. Only the stores' slow branch looks at it.
using PipeWrite = void (*)(Cpu&, uint32_t value, unsigned size);
inline PipeWrite g_pipe_write = nullptr;

// A relocatable module lifted at one placement and linked by the game at another: how far
// its own sections (0) and its BSS (1) moved. Lifted code adds them where it forms those
// addresses (rel.hpp's ha_relocations); the host sets them when the game links the module.
inline uint32_t g_rel_delta[2] = {0, 0};
inline bool is_pipe(uint32_t a) { return (a & ~31u) == 0xCC008000u; }
// What the pipe has gathered and not yet sent on: it goes 32 bytes at a time, so between two
// instructions fewer than that wait here. The lifter writes the stores it knows to be the pipe's,
// and that follow each other, into this straight (lift.cpp, pipe_runs): from pipe_at, one after
// the other through a local pointer, and pipe_end takes note of them. Hence the room past 32.
// g_pipe_send sends the whole bursts gathered and leaves the rest.
inline constexpr unsigned kPipeBurst = 32, kPipeRun = 128;  // (a run's most bytes)
inline uint8_t g_pipe_bytes[kPipeBurst + kPipeRun];
inline unsigned g_pipe_fill = 0;
using PipeSend = void (*)(Cpu&);
QILIN_OUTLINE void pipe_send_plain(Cpu& c) {  // without a pipe set: each word to the hooks, as any hardware store
    uint8_t bytes[sizeof g_pipe_bytes];
    const unsigned n = g_pipe_fill & ~3u, rest = g_pipe_fill - n;
    std::memcpy(bytes, g_pipe_bytes, g_pipe_fill);
    std::memcpy(g_pipe_bytes, bytes + n, rest), g_pipe_fill = rest;
    for (unsigned i = 0; i < n; i += 4)
        c.hooks->write(c, 0xCC008000u, uint32_t{bytes[i]} << 24 | uint32_t{bytes[i + 1]} << 16 | uint32_t{bytes[i + 2]} << 8 | bytes[i + 3], 4);
}
inline PipeSend g_pipe_send = pipe_send_plain;
QILIN_INLINE uint8_t* pipe_at() { return g_pipe_bytes + g_pipe_fill; }
QILIN_INLINE void pipe_put8(uint8_t*& pipe, uint32_t v) { *pipe++ = static_cast<uint8_t>(v); }
QILIN_INLINE void pipe_put16(uint8_t*& pipe, uint32_t v) {
    const uint16_t s = std::byteswap(static_cast<uint16_t>(v));
    std::memcpy(pipe, &s, 2), pipe += 2;
}
QILIN_INLINE void pipe_put32(uint8_t*& pipe, uint32_t v) {
    const uint32_t s = std::byteswap(v);
    std::memcpy(pipe, &s, 4), pipe += 4;
}
QILIN_INLINE void pipe_put64(uint8_t*& pipe, uint64_t v) {
    const uint64_t s = std::byteswap(v);
    std::memcpy(pipe, &s, 8), pipe += 8;
}
QILIN_INLINE void pipe_end(Cpu& c, const uint8_t* pipe) {
    if ((g_pipe_fill = static_cast<unsigned>(pipe - g_pipe_bytes)) >= kPipeBurst) g_pipe_send(c);
}
QILIN_OUTLINE uint8_t* pipe_pause(Cpu& c, const uint8_t* pipe) {
    pipe_end(c, pipe);
    return pipe_at();
}
// Before any access to memory inside a run: the bursts that are full go first, as they would have
// (a burst is a write to memory itself, and with FIT_GPU_THREAD=0 the GPU reads memory as it
// takes one), and where the access may be a hardware register's, everything is noted too.
QILIN_INLINE void pipe_before(Cpu& c, uint8_t*& pipe) {
    if (pipe - g_pipe_bytes >= std::ptrdiff_t{kPipeBurst}) pipe = pipe_pause(c, pipe);
}
QILIN_INLINE void pipe_before(Cpu& c, uint8_t*& pipe, uint32_t a) {
    if (int(pipe - g_pipe_bytes >= std::ptrdiff_t{kPipeBurst}) | int(a - (kSlowFrom - 7) < kSlowSize + 7)) [[unlikely]] pipe = pipe_pause(c, pipe);
}
// After a store that may have been a hardware register's: it can have been the pipe's own, or its reset.
QILIN_INLINE void pipe_after(uint8_t*& pipe, uint32_t a) {
    if (a - (kSlowFrom - 7) < kSlowSize + 7) [[unlikely]] pipe = pipe_at();
}

// Plain memory in the slow range, for an access wholly inside it: the uncached
// mirror of MEM1 (0xC0000000), the same memory as 0x80000000. The address in
// mem, else 0 (the hooks take it: hardware).
inline uint32_t plain_memory(uint32_t a, unsigned size) {
    if (a - 0xC0000000u <= 0x01800000u - size) return a - 0x40000000u;
    return 0;
}

// The slow branch of a load or store: the plain memory there (the uncached
// mirrors), the write-gather pipe, or the hooks. One function per size, so that
// each of the hundreds of thousands of places that may take it passes no more
// than the address (and the value).
template <unsigned N>
QILIN_OUTLINE uint32_t read_slow(Cpu& c, uint32_t a) {
    const uint32_t m = plain_memory(a, N);
    if (!m) return c.hooks->read(c, a, N);
    if constexpr (N == 1) {
        return c.mem[m];
    } else if constexpr (N == 2) {
        uint16_t v;
        std::memcpy(&v, c.mem + m, 2);
        return std::byteswap(v);
    } else {
        uint32_t v;
        std::memcpy(&v, c.mem + m, 4);
        return std::byteswap(v);
    }
}
template <unsigned N>
QILIN_OUTLINE void write_slow(Cpu& c, uint32_t a, uint32_t v) {
    if constexpr (N == 1) v &= 0xFFu;
    if constexpr (N == 2) v &= 0xFFFFu;
    if (is_pipe(a) && g_pipe_write) return g_pipe_write(c, v, N);
    const uint32_t m = plain_memory(a, N);
    if (!m) return c.hooks->write(c, a, v, N);
    if constexpr (N == 1) {
        c.mem[m] = static_cast<uint8_t>(v);
    } else if constexpr (N == 2) {
        const uint16_t s = std::byteswap(static_cast<uint16_t>(v));
        std::memcpy(c.mem + m, &s, 2);
    } else {
        const uint32_t s = std::byteswap(v);
        std::memcpy(c.mem + m, &s, 4);
    }
}

// Lifted code reaches guest memory through `Mem`, the base it took from the Cpu on entry. A
// store through `c.mem + a` could, for all the compiler knows, change the Cpu itself (it's
// a byte store), so with the Cpu's own field every access after a store would load the
// base again first. The base never changes once the runtime has set it.
struct Mem {
    uint8_t* base;
    Cpu& c;
};
QILIN_INLINE uint32_t read8(Mem m, uint32_t a) {
    if (is_slow(a)) [[unlikely]] return read_slow<1>(m.c, a);
    return m.base[a];
}
QILIN_INLINE uint32_t read16(Mem m, uint32_t a) {
    if (is_slow(a)) [[unlikely]] return read_slow<2>(m.c, a);
    uint16_t v;
    std::memcpy(&v, m.base + a, 2);
    return std::byteswap(v);
}
QILIN_INLINE uint32_t read32(Mem m, uint32_t a) {
    if (is_slow(a)) [[unlikely]] return read_slow<4>(m.c, a);
    uint32_t v;
    std::memcpy(&v, m.base + a, 4);
    return std::byteswap(v);
}
// Several bytes as one host access where none of them is in the slow range: one
// check, then plain loads and stores (eight bytes for lfd, stfd and a pair of
// floats; up to 128 for lmw and stmw). The guest's reservation reaches past 4 GB
// (memory.cpp), so an access running off the very top faults as the single ones would.
QILIN_INLINE bool is_slow_n(uint32_t a, uint32_t n) {
#if defined(__aarch64__) || defined(_M_ARM64)
    // (ARM64 can't take the constants below as immediates.) The last byte's test alone: an access
    // from the very end of the slow range into the locked cache (0xDFFFFFF9 on, for 8 bytes) then
    // faults on the unbacked slow range, where the hooks would have stopped the runtime as loudly.
    return is_slow(a + (n - 1));
#else
    return a - (kSlowFrom - (n - 1)) < kSlowSize + (n - 1);
#endif
}
QILIN_INLINE bool is_slow8(uint32_t a) { return is_slow_n(a, 8); }
QILIN_OUTLINE uint64_t read64_slow(Cpu& c, uint32_t a) {
    const Mem m{c.mem, c};
    return uint64_t{read32(m, a)} << 32 | read32(m, a + 4);
}
QILIN_INLINE uint64_t read64(Mem m, uint32_t a) {
    if (is_slow8(a)) [[unlikely]] return read64_slow(m.c, a);
    uint64_t v;
    std::memcpy(&v, m.base + a, 8);
    return std::byteswap(v);
}
QILIN_INLINE void write8(Mem m, uint32_t a, uint32_t v) {
    if (is_slow(a)) [[unlikely]] return write_slow<1>(m.c, a, v);
    m.base[a] = static_cast<uint8_t>(v);
}
QILIN_INLINE void write16(Mem m, uint32_t a, uint32_t v) {
    if (is_slow(a)) [[unlikely]] return write_slow<2>(m.c, a, v);
    const uint16_t s = std::byteswap(static_cast<uint16_t>(v));
    std::memcpy(m.base + a, &s, 2);
}
QILIN_INLINE void write32(Mem m, uint32_t a, uint32_t v) {
    if (is_slow(a)) [[unlikely]] return write_slow<4>(m.c, a, v);
    const uint32_t s = std::byteswap(v);
    std::memcpy(m.base + a, &s, 4);
}
QILIN_OUTLINE void write64_slow(Cpu& c, uint32_t a, uint64_t v) {
    const Mem m{c.mem, c};
    write32(m, a, static_cast<uint32_t>(v >> 32));
    write32(m, a + 4, static_cast<uint32_t>(v));
}
QILIN_INLINE void write64(Mem m, uint32_t a, uint64_t v) {
    if (is_slow8(a)) [[unlikely]] return write64_slow(m.c, a, v);
    const uint64_t s = std::byteswap(v);
    std::memcpy(m.base + a, &s, 8);
}
QILIN_INLINE void zero_block(Mem m, uint32_t a) {  // dcbz: the 32-byte block holding a
    a &= ~31u;
    if (is_slow(a)) [[unlikely]] {
        for (uint32_t k = 0; k < 32; k += 4) m.c.hooks->write(m.c, a + k, 0, 4);
        return;
    }
    std::memset(m.base + a, 0, 32);
}
// lmw and stmw: the words from register `first` to r31, at a. After is_slow_n, plain memory
// (get32/put32); else these, from and to the Cpu's registers, which the lifted code writes
// back first or reads again after.
QILIN_INLINE uint32_t get32(Mem m, uint32_t a) {
    uint32_t v;
    std::memcpy(&v, m.base + a, 4);
    return std::byteswap(v);
}
QILIN_INLINE void put32(Mem m, uint32_t a, uint32_t v) {
    const uint32_t s = std::byteswap(v);
    std::memcpy(m.base + a, &s, 4);
}
QILIN_INLINE uint32_t read16_plain(Mem m, uint32_t a) {
    uint16_t v;
    std::memcpy(&v, m.base + a, 2);
    return std::byteswap(v);
}
QILIN_INLINE void write16_plain(Mem m, uint32_t a, uint32_t v) {
    const uint16_t s = std::byteswap(static_cast<uint16_t>(v));
    std::memcpy(m.base + a, &s, 2);
}
QILIN_OUTLINE void load_words_slow(Cpu& c, uint32_t a, unsigned first) {
    const Mem m{c.mem, c};
    for (unsigned r = first; r < 32; ++r) c.r[r] = read32(m, a + 4 * (r - first));
}
QILIN_OUTLINE void store_words_slow(Cpu& c, uint32_t a, unsigned first) {
    const Mem m{c.mem, c};
    for (unsigned r = first; r < 32; ++r) write32(m, a + 4 * (r - first), c.r[r]);
}
// Through the stack pointer (r1 plus a displacement, as the lifter emits them): plain memory,
// without the test for the slow range. The stack is in MEM1 (or the locked cache); were r1
// ever in the slow range, the access would fault on the unbacked mirror, as loudly as the hooks
// would stop there, and the crash report names it. The lifter uses them for the small data
// bases (r2, r13) as well, on the same terms.
QILIN_INLINE uint32_t read8_stack(Mem m, uint32_t a) { return m.base[a]; }
QILIN_INLINE uint32_t read16_stack(Mem m, uint32_t a) { return read16_plain(m, a); }
QILIN_INLINE uint32_t read32_stack(Mem m, uint32_t a) { return get32(m, a); }
QILIN_INLINE uint64_t read64_stack(Mem m, uint32_t a) {
    uint64_t v;
    std::memcpy(&v, m.base + a, 8);
    return std::byteswap(v);
}
QILIN_INLINE void write8_stack(Mem m, uint32_t a, uint32_t v) { m.base[a] = static_cast<uint8_t>(v); }
QILIN_INLINE void write16_stack(Mem m, uint32_t a, uint32_t v) { write16_plain(m, a, v); }
QILIN_INLINE void write32_stack(Mem m, uint32_t a, uint32_t v) { put32(m, a, v); }
QILIN_INLINE void write64_stack(Mem m, uint32_t a, uint64_t v) {
    const uint64_t s = std::byteswap(v);
    std::memcpy(m.base + a, &s, 8);
}
// lmw and stmw through the stack pointer: never the slow way.
QILIN_INLINE constexpr bool is_slow_stack(uint32_t, uint32_t) { return false; }
// The same from the Cpu, for native code.
QILIN_INLINE uint32_t read8(Cpu& c, uint32_t a) { return read8(Mem{c.mem, c}, a); }
QILIN_INLINE uint32_t read16(Cpu& c, uint32_t a) { return read16(Mem{c.mem, c}, a); }
QILIN_INLINE uint32_t read32(Cpu& c, uint32_t a) { return read32(Mem{c.mem, c}, a); }
QILIN_INLINE uint64_t read64(Cpu& c, uint32_t a) { return read64(Mem{c.mem, c}, a); }
QILIN_INLINE void write8(Cpu& c, uint32_t a, uint32_t v) { write8(Mem{c.mem, c}, a, v); }
QILIN_INLINE void write16(Cpu& c, uint32_t a, uint32_t v) { write16(Mem{c.mem, c}, a, v); }
QILIN_INLINE void write32(Cpu& c, uint32_t a, uint32_t v) { write32(Mem{c.mem, c}, a, v); }
QILIN_INLINE void write64(Cpu& c, uint32_t a, uint64_t v) { write64(Mem{c.mem, c}, a, v); }
QILIN_INLINE void zero_block(Cpu& c, uint32_t a) { zero_block(Mem{c.mem, c}, a); }

// CR0 after a record form ("."): the sign of the result, and XER's SO.
QILIN_INLINE uint32_t record(uint32_t v, uint32_t so) {
    const int32_t s = static_cast<int32_t>(v);
    return (s < 0 ? 8u : s > 0 ? 4u : 2u) | so;
}
QILIN_INLINE uint32_t compare_signed(int32_t a, int32_t b, uint32_t so) { return (a < b ? 8u : a > b ? 4u : 2u) | so; }
QILIN_INLINE uint32_t compare_unsigned(uint32_t a, uint32_t b, uint32_t so) { return (a < b ? 8u : a > b ? 4u : 2u) | so; }

// a + b + carry_in, and the carry out.
QILIN_INLINE uint32_t add_carry(uint32_t a, uint32_t b, uint32_t cin, uint32_t& cout) {
    const uint64_t t = uint64_t{a} + b + cin;
    cout = static_cast<uint32_t>(t >> 32);
    return static_cast<uint32_t>(t);
}

QILIN_INLINE uint32_t sraw(uint32_t s, uint32_t n, uint32_t& ca) {
    n &= 63;
    const int32_t v = static_cast<int32_t>(s);
    if (n >= 32) {
        ca = v < 0;
        return v < 0 ? 0xFFFFFFFFu : 0;
    }
    ca = v < 0 && n && (s & ((1u << n) - 1));
    return static_cast<uint32_t>(v >> n);
}
// rlwnm, and rlwinm/rlwimi where the mask isn't a shift's (MSVC leaves std::rotl a call in a large function).
QILIN_INLINE uint32_t rotl32(uint32_t v, uint32_t n) { return (v << (n & 31)) | (v >> ((32 - n) & 31)); }
QILIN_INLINE uint32_t slw(uint32_t s, uint32_t n) { return (n & 32) ? 0 : s << (n & 31); }
QILIN_INLINE uint32_t srw(uint32_t s, uint32_t n) { return (n & 32) ? 0 : s >> (n & 31); }

// divw and divwu (750CL User's Manual): the quotient cut toward zero. The manual leaves a division by
// zero and 0x80000000 / -1 undefined; the results for them here: observed, no public source.
QILIN_INLINE uint32_t divw(uint32_t a, uint32_t b) {
    if (b + 1u <= 1u) [[unlikely]] {  // 0 or -1: the only divisors that can trap the host
        if (b != 0 && a != 0x80000000u) return 0u - a;
        return (a >> 31) ? 0xFFFFFFFFu : 0u;
    }
    return static_cast<uint32_t>(static_cast<int32_t>(a) / static_cast<int32_t>(b));
}
QILIN_INLINE uint32_t divwu(uint32_t a, uint32_t b) {
    if (b == 0) [[unlikely]] return 0;
    return a / b;
}
QILIN_INLINE uint32_t mulhw(uint32_t a, uint32_t b) {
    return static_cast<uint32_t>(static_cast<uint64_t>(int64_t{static_cast<int32_t>(a)} * static_cast<int32_t>(b)) >> 32);
}
QILIN_INLINE uint32_t mulhwu(uint32_t a, uint32_t b) { return static_cast<uint32_t>((uint64_t{a} * b) >> 32); }

// The overflow-enable forms ("o"): XER[OV] for them, which also sets the sticky XER[SO].
// x + y (+ a carry in, of 0 or 1) overflowed as a signed sum when x and y have one sign and the
// 32-bit result r the other (subf and its kin add the complement of rA: the same rule).
QILIN_INLINE uint32_t add_overflow(uint32_t x, uint32_t y, uint32_t r) { return (~(x ^ y) & (x ^ r)) >> 31; }
QILIN_INLINE uint32_t mullw_overflow(uint32_t a, uint32_t b) {
    const int64_t p = int64_t{static_cast<int32_t>(a)} * static_cast<int32_t>(b);
    return p < INT32_MIN || p > INT32_MAX;
}
QILIN_INLINE uint32_t divw_overflow(uint32_t a, uint32_t b) { return b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu); }

// lswi, lswx, stswi and stswx: one register's share of a string, n bytes of it at a (four or
// more: the whole word), in the register's high bytes first; a short last share leaves the
// register's low bytes zero, and stores only its own bytes.
QILIN_INLINE uint32_t string_word(Mem m, uint32_t a, uint32_t n) {
    if (n >= 4) return read32(m, a);
    uint32_t v = 0;
    for (uint32_t k = 0; k < n; ++k) v |= read8(m, a + k) << (24 - 8 * k);
    return v;
}
QILIN_INLINE void string_put(Mem m, uint32_t a, uint32_t v, uint32_t n) {
    if (n >= 4) return write32(m, a, v);
    for (uint32_t k = 0; k < n; ++k) write8(m, a + k, v >> (24 - 8 * k));
}

// The locked cache's DMA (the SDK's LCLoadBlocks and LCStoreBlocks): DMA_U holds the memory
// address (bits 5-31, physical) and the length's high five bits; DMA_L the locked cache address
// (bits 5-31), DMA_LD (16: memory to the locked cache, else back), the length's low two bits
// (bits 2-3; a length of 0 lines is 128) and the trigger, T (2). A write of DMA_L with T moves the
// lines at once and clears T, so the queue (HID2's DMAQL, kept 0) is empty when the SDK asks.
// Anything not wholly in MEM1 and the 16 KB locked cache stops with the trap hook.
QILIN_OUTLINE void lock_dma(Cpu& c, uint32_t pc, uint32_t value) {
    c.dmal = value & ~2u;
    if (!(value & 2u)) return;
    uint32_t lines = (c.dmau & 31u) << 2 | ((value >> 2) & 3u);
    if (lines == 0) lines = 128;
    const uint32_t bytes = 32 * lines;
    const uint32_t memory = (c.dmau & ~31u) & 0x0FFFFFFFu, cache = value & ~31u;
    if (memory > 0x01800000u - bytes || cache - 0xE0000000u > 0x4000u - bytes)
        return c.hooks->trap(c, pc, "locked-cache DMA outside MEM1 or the locked cache");
    uint8_t* const ram = c.mem + 0x80000000u + memory;
    uint8_t* const lc = c.mem + cache;
    if (value & 16u) std::memcpy(lc, ram, bytes);
    else std::memcpy(ram, lc, bytes);
}

// ---------------------------------------------------------------- floating point
//
// The FPU's results, bit for bit, on doubles (each half of an FPR): arithmetic, rounding to single,
// conversions to integers, compares, the estimates, and the quantised paired-single moves.
// Gekko, Broadway and the 750CL agree on all of it. The games run in non-IEEE mode (FPSCR[NI]
// = 1) with every floating-point exception disabled; NI and the rounding direction can change
// (t_mode, below), and the host's own direction is always the guest's.
// Sources: IBM's PowerPC 750CL User's Manual and The Programming Environments (the architecture),
// IEEE 754, and Andrew Church's ppc750cl.s; "observed" marks what none of them says.
namespace fp {

constexpr uint64_t kSign = 0x8000000000000000ull, kExp = 0x7FF0000000000000ull, kFrac = 0x000FFFFFFFFFFFFFull;
constexpr uint64_t kQuiet = 0x0008000000000000ull, kDefaultNan = 0x7FF8000000000000ull;

QILIN_INLINE uint64_t bits(double d) { return std::bit_cast<uint64_t>(d); }
QILIN_INLINE double from_bits(uint64_t b) { return std::bit_cast<double>(b); }
// The double an lfd reads back from two words the lifted code stored (lift.cpp, find_forwards):
// the int-to-float idiom's slot. Where both words are constants (lis and a stored constant),
// the compiler would know the double and fold the arithmetic on it as if in round to nearest:
// GCC and Clang fold an exact cancellation to +0 even with the rounding mode honoured
// (-frounding-math, FENV_ACCESS), where round toward -infinity makes it -0. The words go
// through an empty asm, so the value is only known at run time and the host's rounding applies.
QILIN_INLINE double from_words(uint32_t high, uint32_t low) {
    uint64_t b = (uint64_t{high} << 32) | low;
#if defined(__GNUC__) || defined(__clang__)
    __asm__("" : "+r"(b));
#endif
    return std::bit_cast<double>(b);
}

// FPSCR[RN] (bits 0-1: nearest, toward zero, toward +infinity, toward -infinity) and FPSCR[NI]
// (bit 2) as this host thread runs them. The SDK's settings until the guest writes the FPSCR.
constexpr unsigned kModeRn = 3u, kModeNi = 4u, kModeBits = 7u;
inline thread_local unsigned t_mode = kModeNi;
// The host's rounding direction for an RN.
QILIN_COLD_OUTLINE void set_host_rounding(unsigned rn) {
    static constexpr int kDirection[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    std::fesetround(kDirection[rn & kModeRn]);
}
// RN and NI from an FPSCR value, for this host thread.
QILIN_COLD_OUTLINE void set_mode(uint32_t fpscr) {
    const unsigned mode = fpscr & kModeBits;
    if ((mode ^ t_mode) & kModeRn) set_host_rounding(mode);
    t_mode = mode;
}
// Keeps the compiler from moving floating-point arithmetic across a change of the rounding
// direction (lifted code isn't built to honour the floating-point environment): the lifter
// passes the function's FPRs through this around an FPSCR write that may change RN.
QILIN_INLINE void pin(double& d) {
    volatile double v = d;
    d = v;
}

// FPSCR[FEX]: an exception whose enable is set (VE, OE, UE, ZE, XE, bits 24-28, against VX, OX,
// UX, ZX and XX). VX must be summed first.
constexpr bool enabled_exception_bits(uint32_t f) {
    return ((f & 0x20000000u) && (f & 0x80u)) || ((f & 0x10000000u) && (f & 0x40u)) || ((f & 0x08000000u) && (f & 0x20u)) ||
           ((f & 0x04000000u) && (f & 0x10u)) || ((f & 0x02000000u) && (f & 0x08u));
}

// mtfsf, mtfsfi, mtfsb0 and mtfsb1. FEX and VX are summaries the instruction can't set itself:
// worked out again from what it wrote. The exception enables are kept like the rest (the SDK's
// OSSetErrorHandler for OS_ERROR_FPE sets them); whether the write leaves an enabled exception
// pending that the MSR lets through is exception_pending's to say, after it.
inline void write_fpscr(Cpu& cpu, uint32_t value, uint32_t mask, bool sticky = false) {
    constexpr uint32_t kInvalidCauses = 0x01F80700u;
    constexpr uint32_t kExceptionCauses = kInvalidCauses | 0x1E000000u;
    constexpr uint32_t kReservedAndSummaries = 0x60000800u;
    uint32_t next = (cpu.fpscr & ~mask) | (value & mask);
    if (sticky && (next & ~cpu.fpscr & kExceptionCauses)) next |= 0x80000000u;
    next &= ~kReservedAndSummaries;
    if (next & kInvalidCauses) next |= 0x20000000u;
    if (enabled_exception_bits(next)) next |= 0x40000000u;
    cpu.fpscr = next;
    if ((next & kModeBits) != t_mode) [[unlikely]] set_mode(next);
}

// A floating-point enabled exception: FPSCR[FEX] set while MSR[FE0] or MSR[FE1] asks for the
// program exception (with both clear, the 750's "ignore exceptions" mode, nothing is taken and
// the instruction's results stand). The lifted code checks after an FPSCR write and after any
// instruction that works out the FPSCR (the record forms; arithmetic where the FPSCR is read
// back), with its registers written back, and goes on after the instruction if this returns.
constexpr uint32_t kMsrFE0 = 0x00000800u, kMsrFE1 = 0x00000100u;
QILIN_INLINE bool exception_pending(const Cpu& c) { return (c.fpscr & 0x40000000u) && (c.msr & (kMsrFE0 | kMsrFE1)); }
// The runtime's program-exception path for it (the guest's OS_ERROR_FPE handler, as the SDK's
// __OSUnhandledException calls it); with none set, the trap hook reports it and stops.
using EnabledExceptionHook = void (*)(Cpu&, uint32_t pc);
inline EnabledExceptionHook g_enabled_exception = nullptr;
QILIN_COLD_OUTLINE void enabled_exception(Cpu& c, uint32_t pc) {
    if (g_enabled_exception) return g_enabled_exception(c, pc);
    c.hooks->trap(c, pc, "floating-point enabled exception (FPSCR[FEX] with MSR[FE0/FE1] set) and no handler for it");
}
// mcrfs: FPSCR field `field` (0-7) for a CR field. The exception bits it copied are cleared (FX
// and the exception causes; FEX and VX are summaries, VX worked out again), the rest stay.
inline uint32_t move_fpscr_field(Cpu& cpu, unsigned field) {
    constexpr uint32_t kCleared = 0x9FF80700u, kInvalidCauses = 0x01F80700u;
    const unsigned shift = 28 - 4 * field;
    const uint32_t value = (cpu.fpscr >> shift) & 15u;
    uint32_t next = cpu.fpscr & ~((15u << shift) & kCleared);
    next = (next & ~0x20000000u) | ((next & kInvalidCauses) ? 0x20000000u : 0u);
    // FEX summarises too: clearing an enabled exception's cause clears it (and the next
    // record form's CR1 with it).
    next = (next & ~0x40000000u) | (enabled_exception_bits(next) ? 0x40000000u : 0u);
    cpu.fpscr = next;
    return value;
}
// (Compares, not bit tests, wherever the two say the same: MSVC takes a double's bits through memory.)
QILIN_INLINE bool is_nan(double d) { return d != d; }
QILIN_INLINE double quiet(double d) { return from_bits(bits(d) | kQuiet); }

// An operation's NaN result: its first NaN operand in the order frA, frB, frC, made quiet (The
// Programming Environments, chapter 3); with none, an invalid operation's default NaN, which is
// positive (the host's own may not be: x86's is negative).
inline double nan2(double a, double b) {
    if (is_nan(a)) return quiet(a);
    if (is_nan(b)) return quiet(b);
    return from_bits(kDefaultNan);
}
inline double nan3(double a, double b, double c) {
    if (is_nan(a)) return quiet(a);
    return nan2(b, c);
}
// The same as calls, for the arithmetic below: small where they are used, and nearly never taken.
QILIN_RARE double nan2_rare(double a, double b) { return nan2(a, b); }
QILIN_RARE double nan3_rare(double a, double b, double c) { return nan3(a, b, c); }

// A double-precision result: under NI a subnormal becomes zero (750CL User's Manual, table 2-25), of
// its own sign (observed, no public source); with NI clear it stays, as IEEE 754 has it.
QILIN_RARE double flush_tiny(double d) { return (t_mode & kModeNi) ? from_bits(bits(d) & kSign) : d; }
QILIN_INLINE double flush(double d) {
    if (std::fabs(d) < 0x1p-1022 && d != 0.0) [[unlikely]] return flush_tiny(d);
    return d;
}

// Rounding to single: frsp, and every single-precision result. Under NI what is below the smallest
// normal single before rounding becomes zero (750CL User's Manual, table 2-25, note 1), of its own
// sign (observed, no public source). The rest is the host's conversion: IEEE 754's rounding, in the
// host's direction, and for a NaN what frsp gives as well (x86 and ARM64 both make it quiet and keep
// the fraction's top 23 bits).
QILIN_RARE double single_tiny(double v) {
    return (t_mode & kModeNi) ? from_bits(bits(v) & kSign) : static_cast<double>(static_cast<float>(v));
}
QILIN_INLINE double single(double v) {
    if (std::fabs(v) < 0x1p-126 && v != 0.0) [[unlikely]] return single_tiny(v);
    return static_cast<double>(static_cast<float>(v));
}

// A single-precision multiply takes its frC operand at 25 significant bits: the bit after them says
// whether the magnitude goes up, whatever FPSCR's rounding direction (Andrew Church's ppc750cl.s,
// fmuls and fmadds). A subnormal's 25 count from its first one. NaNs and infinities are left alone.
QILIN_RARE double round25_subnormal(uint64_t i) {  // any operand that is no normal number
    const uint64_t sign = i & kSign, magnitude = i ^ sign;
    const int spare = static_cast<int>(std::bit_width(magnitude)) - 25;
    if (magnitude >= kExp || spare <= 0) return from_bits(i);
    const uint64_t half = uint64_t{1} << (spare - 1);
    return from_bits(sign | ((magnitude + half) & ~(2 * half - 1)));  // (a carry out of the fraction makes the smallest normal)
}
QILIN_INLINE double round25(double d) {
    constexpr uint64_t kOne = uint64_t{1} << 52, kHalf = uint64_t{1} << 27;  // the exponent's unit; half of the last bit kept
    const uint64_t i = bits(d);
    // One more in the exponent leaves 1 there for a zero or subnormal, 0 for an infinity or NaN.
    if (((i + kOne) & kExp) <= kOne) [[unlikely]] return d == 0.0 ? d : round25_subnormal(i);
    return from_bits((i + kHalf) & ~(2 * kHalf - 1));  // (the carry may run into the exponent, as it should)
}

// a * b + c with one rounding: the FMA instruction where the build has it
// (GCC and Clang inline std::fma then; MSVC needs the intrinsic). An x86-64
// build for every CPU asks the CPU once instead and uses the instruction where
// it is there: the library's fma is a call at best, and software in MinGW's
// (80 ns against 5, measured), which is what a Windows player's build has.
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__FMA__) && !(defined(_MSC_VER) && !defined(__clang__) && defined(__AVX2__))
#define QILIN_FMA_AT_RUN_TIME 1
#if defined(_MSC_VER) && !defined(__clang__)
inline bool detect_fma() {
    int r[4];
    __cpuid(r, 1);
    if (!(r[2] & (1 << 12)) || !(r[2] & (1 << 27)) || !(r[2] & (1 << 28))) return false;  // FMA, OSXSAVE, AVX
    return (_xgetbv(0) & 6) == 6;                                                         // the OS keeps the registers
}
QILIN_INLINE double fma_instruction(double a, double b, double c) { return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c))); }
QILIN_INLINE float fma_instruction(float a, float b, float c) { return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c))); }
#else
// (cpuid itself: not every runtime library fills in __builtin_cpu_supports. And not by <cpuid.h>, whose macro __cpuid
// breaks MinGW's <intrin.h> in every file that includes it, or SDL.h, after this one.)
inline bool detect_fma() {
    unsigned a = 0, b, c = 0, d;
    __asm__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));  // the highest leaf there is
    if (a < 1) return false;
    a = 1, c = 0;
    __asm__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(c & (1u << 12)) || !(c & (1u << 27)) || !(c & (1u << 28))) return false;  // FMA, OSXSAVE, AVX
    __asm__("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    return (a & 6) == 6;  // the OS keeps the registers
}
// (An asm statement inlines; a function with a target attribute can't be inlined into code built without it.)
QILIN_INLINE double fma_instruction(double a, double b, double c) {
    __asm__("vfmadd213sd %2, %1, %0" : "+x"(a) : "x"(b), "x"(c));  // a = b * a + c
    return a;
}
QILIN_INLINE float fma_instruction(float a, float b, float c) {
    __asm__("vfmadd213ss %2, %1, %0" : "+x"(a) : "x"(b), "x"(c));
    return a;
}
#endif
inline const bool g_fma = detect_fma();
#endif
QILIN_INLINE double fused(double a, double b, double c) {
#if defined(QILIN_FMA_AT_RUN_TIME)
    return g_fma ? fma_instruction(a, b, c) : std::fma(a, b, c);
#elif defined(_MSC_VER) && !defined(__clang__) && defined(__AVX2__)
    return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c)));
#else
    return std::fma(a, b, c);
#endif
}

// IEEE 754's operations, rounded to double; the caller applies flush() or single(). A NaN result is
// chosen as nan2 and nan3 say, whichever operand the host would have taken.
QILIN_INLINE double add(double a, double b) {
    const double r = a + b;
    if (is_nan(r)) [[unlikely]] return nan2_rare(a, b);
    return r;
}
QILIN_INLINE double sub(double a, double b) {
    const double r = a - b;
    if (is_nan(r)) [[unlikely]] return nan2_rare(a, b);
    return r;
}
QILIN_INLINE double mul(double a, double b) {  // (b is frC, through round25 already for single precision)
    const double r = a * b;
    if (is_nan(r)) [[unlikely]] return nan2_rare(a, b);
    return r;
}
QILIN_INLINE double div(double a, double b) {
    const double r = a / b;
    if (is_nan(r)) [[unlikely]] return nan2_rare(a, b);
    return r;
}
// a * c + b (or - b), rounded once. A NaN operand's order is frA, frB, frC, and frB's keeps its sign.
QILIN_INLINE double madd(double a, double c, double b, bool subtract) {
    const double r = fused(a, c, subtract ? -b : b);
    if (is_nan(r)) [[unlikely]] return nan3_rare(a, b, c);
    return r;
}
// The single-precision a * c + b (or - b) is rounded once, to single; here it is rounded to double
// and then (single()) to single. The two differ only where the double, `r`, lies half way between two
// singles and isn't exact: then the side the exact value is on decides, and the second rounding can't
// see it. This gives r if it is exact (a true tie, for single() to take to even), else its neighbour
// on the exact value's side. `cr` is c at 25 bits, `bs` b with the sign it is added with.
QILIN_RARE double madd_single_tie(double a, double cr, double bs, double r) {
    double error;  // of its sign: the exact value less r
    if (r == bs) {
        // The product was too small to count, and is the whole error; its own bits may be below a double's.
        if (a == 0.0 || cr == 0.0) return r;
        error = (a < 0.0) != (cr < 0.0) ? -1.0 : 1.0;
    } else {
        // Boldo and Muller, "Exact and approximated error of the FMA": the product as two doubles, and
        // each sum with what its rounding lost. (volatile: the compiler may otherwise fuse the product
        // into a sum below.)
        const volatile double rounded_product = a * cr;
        const double p = rounded_product, p_rest = fused(a, cr, -p);
        const auto lost = [](double x, double y, double sum) {
            const double y_in = sum - x;
            return (x - (sum - y_in)) + (y - y_in);
        };
        const double low = bs + p_rest, low_rest = lost(bs, p_rest, low);
        const double high = p + low, high_rest = lost(p, low, high);
        error = ((high - r) + high_rest) + low_rest;
    }
    if (error > 0.0) return from_bits(r > 0.0 ? bits(r) + 1 : bits(r) - 1);
    if (error < 0.0) return from_bits(r > 0.0 ? bits(r) - 1 : bits(r) + 1);
    return r;
}
// For single() to round: fmadds, fmsubs and the paired singles' (NaNs as madd's).
QILIN_INLINE double madd_single(double a, double c, double b, bool subtract) {
    const double cr = round25(c), bs = subtract ? -b : b, r = fused(a, cr, bs);
    if (is_nan(r)) [[unlikely]] return nan3(a, b, c);
    if ((bits(r) & 0x1FFFFFFFu) == 0x10000000u) [[unlikely]] return madd_single_tie(a, cr, bs, r);  // half way between singles
    return r;
}
// fnmadd, fnmsub and the paired ones negate the rounded result, but a NaN keeps its sign (750CL
// User's Manual, fnmadd).
QILIN_INLINE double neg_unless_nan(double d) { return is_nan(d) ? d : -d; }

// fctiw and fctiwz: the integer in the low word; NaNs and what is below the range give 0x80000000,
// what is above it 0x7FFFFFFF, both judged after rounding (The Programming Environments). The high
// word, which the manuals leave undefined, is 0xFFF80000, with its lowest bit set for -0 (Andrew
// Church's ppc750cl.s); set too for a negative number that becomes 0: observed, no public source.
QILIN_INLINE double int_pattern(uint32_t n, double b) {
    const uint64_t low = n;  // (low - 1 has its top bit only for 0)
    return from_bits(0xFFF8000000000000ull | ((low - 1) & bits(b)) >> 63 << 32 | low);
}
QILIN_INLINE double int_pattern_clamped(int64_t n, double b) {
    return int_pattern(n > INT32_MAX ? 0x7FFFFFFFu : n < INT32_MIN ? 0x80000000u : static_cast<uint32_t>(n), b);
}
// A number below 2^51 rounded to an integer in the FPU's own direction: from 2^52 a double's last bit
// is worth 1, so adding 2^52, of the number's sign, rounds, and taking it off again is exact.
QILIN_INLINE double round_to_integer(double b) {
#if defined(__aarch64__)
    return std::nearbyint(b);  // (one instruction)
#else
    const double unit = b < 0.0 ? -0x1p52 : 0x1p52;
    return (b + unit) - unit;
#endif
}
QILIN_COLD_OUTLINE double to_int_any(double b, bool truncate) {
    int64_t n;
    if (std::fabs(b) < 0x1p32) n = static_cast<int64_t>(truncate ? b : round_to_integer(b));
    else n = b > 0.0 ? INT64_MAX : INT64_MIN;  // (a NaN goes low)
    return int_pattern_clamped(n, b);
}
// (In range: the low word by the FPU's direction.)
QILIN_INLINE uint32_t round_to_int(double b) { return static_cast<uint32_t>(static_cast<int32_t>(round_to_integer(b))); }
QILIN_INLINE double to_int(double b, bool truncate) {
    // Up to here no rounding leaves the range. One comparison, and it is false for a NaN.
    if (!(std::fabs(b) < 2147483647.0)) [[unlikely]] return to_int_any(b, truncate);
#if QILIN_PS_IMPL == 1
    // int_pattern without leaving the vector registers (MSVC would go through memory, twice).
    const __m128d v = _mm_set_sd(b);
    const __m128i n = truncate ? _mm_cvttpd_epi32(v) : _mm_cvtpd_epi32(v);  // (by MXCSR's direction)
    const __m128i is_zero = _mm_cmpeq_epi32(n, _mm_setzero_si128()), sign = _mm_srli_epi64(_mm_castpd_si128(v), 63);
    const __m128i high = _mm_or_si128(_mm_slli_epi64(_mm_and_si128(is_zero, sign), 32), _mm_set1_epi64x(static_cast<long long>(0xFFF8000000000000ull)));
    return _mm_cvtsd_f64(_mm_castsi128_pd(_mm_or_si128(n, high)));
#else
    return int_pattern(truncate ? static_cast<uint32_t>(static_cast<int32_t>(b)) : round_to_int(b), b);
#endif
}

// fcmpu, fcmpo and the paired compares: the CR field, less, greater, equal or (a NaN) unordered.
QILIN_INLINE uint32_t compare(double a, double b) { return a < b ? 8u : a > b ? 4u : a == b ? 2u : 1u; }

// lfs of a NaN: the same sign and fraction, with the fraction's new low bits zero.
QILIN_RARE double load_single_nan(uint32_t x) {
    return from_bits(uint64_t{x & 0x80000000u} << 32 | kExp | uint64_t{x & 0x7FFFFFu} << 29);
}
// lfs: the same number as a double. A NaN is found by its bits and moved as bits: the host's
// conversion would make a signalling one quiet.
QILIN_INLINE double load_single(uint32_t x) {
    if ((x << 1) > 0xFF000000u) [[unlikely]] return load_single_nan(x);
    return static_cast<double>(std::bit_cast<float>(x));
}
// stfs moves bits, it doesn't round (750CL User's Manual, table 2-44): the sign and the exponent's
// top bit, then the exponent's low seven bits and the fraction's first 23, whatever the value: a NaN
// stays signalling, and a number too large for a single isn't made an infinity. Only a value that is
// a subnormal single (exponent field 874 to 896: 2^-149 up to 2^-126) has its fraction, with the one
// before it, moved to its place. The manual doesn't say what a smaller one gives; here, the same bits
// as a larger one.
QILIN_INLINE uint32_t single_word(uint64_t i) {
    return (static_cast<uint32_t>(i >> 32) & 0xC0000000u) | (static_cast<uint32_t>(i >> 29) & 0x3FFFFFFFu);
}
QILIN_INLINE uint32_t store_single(double d) {
    const uint64_t i = bits(d);
    const uint32_t e = static_cast<uint32_t>(i >> 52) & 0x7FFu;
    if (e - 874u <= 896u - 874u) [[unlikely]]
        return (static_cast<uint32_t>(i >> 32) & 0x80000000u) | static_cast<uint32_t>(((i & kFrac) | (kFrac + 1)) >> (926u - e));
    return single_word(i);
}

// ---- fres, frsqrte, ps_res and ps_rsqrte
//
// The console estimates 1/x and 1/sqrt(x) to one part in 4096 (750CL User's Manual, chapter 12):
// the exponent by integer arithmetic, the fraction from a straight line over a short segment of x.
// Its lines are the best fits of 2/x on [1, 2) and 2/sqrt(x) on [1, 4), a segment's chord lowered
// by half of its largest gap, rounded to 14 or 15 bits; so they are worked out here, at compile
// time. The unit test compares all 64 with the values Andrew Church published with tests validated
// on a Wii U's processor (sources: docs/provenance.md).
struct EstimateLine { uint32_t start, step; };  // the fraction where the segment begins, and what each step of x takes off it
struct EstimateLines { EstimateLine res[32], rsqrt[32]; };

consteval double estimate_root(double x) {  // Newton's method, for x in [1, 4]
    double r = x;
    for (int i = 0; i < 8; ++i) r = (r + x / r) / 2;
    return r;
}
// The line for a convex function's values at a segment's ends and middle, in units of 1/scale; `lines` segments share it.
consteval EstimateLine estimate_fit(double first, double middle, double last, double scale, int lines = 1) {
    const double gap = (first + last) / 2 - middle;
    return {static_cast<uint32_t>((first - 1 - gap / 2) * scale + 0.5), static_cast<uint32_t>((first - last) * scale / lines + 0.5)};
}
consteval EstimateLines estimate_lines() {
    EstimateLines t{};
    // 2/x: 32 segments of 1024 steps. From the 23rd on, one line serves two of them.
    for (int i = 0; i < 32;) {
        const int n = i < 22 ? 1 : 2;
        const double a = 1 + i / 32.0, c = 1 + (i + n) / 32.0;
        const EstimateLine whole = estimate_fit(2 / a, 4 / (a + c), 2 / c, 0x1p14, n);
        uint32_t left = whole.start;
        for (int k = 0; k < n; ++k, ++i) {
            const uint32_t step = whole.step < left ? whole.step : left;  // the last line stops at 1.0
            t.res[i] = {left << 10, step};
            left -= step;
        }
    }
    // 2/sqrt(x): 16 segments of 2048 steps an octave, [1, 2) to one bit less than [2, 4). They are
    // kept in the order of a double's bits 48 to 52, where 1.0 (an odd exponent) comes second.
    for (int i = 0; i < 32; ++i) {
        const double octave = i < 16 ? 1 : 2, a = octave * (1 + i % 16 / 16.0), c = a + octave / 16;
        const uint32_t unit = i < 16 ? 2 : 1;
        const EstimateLine l = estimate_fit(2 / estimate_root(a), 2 / estimate_root((a + c) / 2), 2 / estimate_root(c), 0x1p15 / unit);
        t.rsqrt[i ^ 16] = {(l.start * unit) << 11, (l.step < l.start ? l.step : l.start) * unit};
    }
    return t;
}
inline constexpr EstimateLines kEstimateLines = estimate_lines();

// Operands whose reciprocal is no normal single: zero, infinity, NaN; below 2^-128 the largest
// single; from 2^126 a zero (the result would be subnormal, and FPSCR[NI] is set).
QILIN_RARE double estimate_reciprocal_special(uint64_t b) {
    const uint64_t sign = b & kSign, magnitude = b ^ sign;
    if (magnitude > kExp) return from_bits(b | kQuiet);
    if (magnitude == 0) return from_bits(sign | kExp);
    return from_bits(magnitude < 0x37F0000000000000ull ? sign | 0x47EFFFFFE0000000ull : sign);
}
inline double estimate_reciprocal(double v) {
    const uint64_t b = bits(v);
    const uint32_t e = static_cast<uint32_t>(b >> 52) & 0x7FFu;
    if (e - 895u >= 254u) [[unlikely]] return estimate_reciprocal_special(b);
    const EstimateLine& l = kEstimateLines.res[(b >> 47) & 31];
    const uint32_t fraction = l.start - l.step * (static_cast<uint32_t>(b >> 37) & 1023u);  // 24 bits, the last one dropped
    return from_bits((b & kSign) | uint64_t{2045u - e} << 52 | uint64_t{fraction >> 1} << 29);
}

// A positive number: its exponent field `e` (zero or less for a subnormal, normalised), and `b`
// with the fraction and, in bit 52, the exponent's lowest bit.
QILIN_INLINE double estimate_rsqrt_line(int32_t e, uint64_t b) {
    const EstimateLine& l = kEstimateLines.rsqrt[(b >> 48) & 31];
    const uint32_t fraction = l.start - l.step * (static_cast<uint32_t>(b >> 37) & 2047u);  // 26 bits
    return from_bits(uint64_t{static_cast<uint32_t>(3068 - e) >> 1} << 52 | uint64_t{fraction} << 26);
}
QILIN_RARE double estimate_rsqrt_special(uint64_t b) {
    const uint64_t magnitude = b & ~kSign;
    if (magnitude > kExp) return from_bits(b | kQuiet);
    if (magnitude == 0) return from_bits(b | kExp);
    if (b & kSign) return from_bits(kDefaultNan);
    if (b == kExp) return 0.0;
    const int32_t shift = std::countl_zero(b) - 11, e = 1 - shift;
    return estimate_rsqrt_line(e, ((b << shift) & kFrac) | uint64_t{static_cast<uint32_t>(e) & 1u} << 52);
}
inline double estimate_rsqrt(double v) {
    const uint64_t b = bits(v);
    if (b - (uint64_t{1} << 52) >= kExp - (uint64_t{1} << 52)) [[unlikely]] return estimate_rsqrt_special(b);  // not a positive normal number
    return estimate_rsqrt_line(static_cast<int32_t>(b >> 52), b);
}

// ---- paired singles: GQR quantisation (psq_l / psq_st)
// A GQR holds the store type (bits 0-2) and scale (8-13), and the load type
// (16-18) and scale (24-29). Types: 0 float, 4 u8, 5 u16, 6 s8, 7 s16; 1-3 are
// invalid. The 6-bit scale s is a power of two: loads multiply by 2^-s and
// stores by 2^s, with s read as signed (32-63 mean -32..-1).
enum class Quant : unsigned { kFloat = 0, kU8 = 4, kU16 = 5, kS8 = 6, kS16 = 7 };
inline bool quant_valid(unsigned type) { return type == 0 || type - 4u < 4u; }
// An element's bytes (a reserved type is taken as a float, should its trap ever return).
inline unsigned quant_size(unsigned type) { return type < 4 ? 4u : 1u + (type & 1u); }
QILIN_INLINE float pow2f(int e) { return std::bit_cast<float>(static_cast<uint32_t>(127 + e) << 23); }  // 2^e, for a normal single
QILIN_INLINE int signed_scale(unsigned s) { return static_cast<int>((s & 63u) ^ 32u) - 32; }

// psq_l's element: the integer times 2^-scale, always exact; a float as lfs, without the scale
// (750CL User's Manual, table 2-47).
inline double dequantize(unsigned type, unsigned scale, uint32_t raw) {
    int32_t n;
    switch (type) {
    case 4: n = static_cast<uint8_t>(raw); break;
    case 5: n = static_cast<uint16_t>(raw); break;
    case 6: n = static_cast<int8_t>(raw); break;
    case 7: n = static_cast<int16_t>(raw); break;
    default: return load_single(raw);
    }
    return static_cast<double>(n) * static_cast<double>(pow2f(-signed_scale(scale)));
}

// psq_st's float: as stfs, but what would be a subnormal single, or is smaller, is a zero of its sign.
QILIN_INLINE uint32_t store_single_ftz(double d) {
    const uint64_t i = bits(d);
    if ((i & kExp) <= uint64_t{896} << 52) return static_cast<uint32_t>(i >> 32) & 0x80000000u;
    return single_word(i);
}

// psq_st's integers: the single times k = 2^scale, clamped to the type's range and cut toward zero;
// an infinity or a NaN gives the end its sign points to (750CL User's Manual, "Paired-Single Load and
// Store Instructions"; Andrew Church's ppc750cl.s). Without branches: as signed integers, a positive
// float's bits (a NaN's above infinity's) are in order and a negative one's are all below them, so an
// integer minimum with `hi` is right for everything positive and leaves the rest alone; then of the
// floats' maximum with `lo` a NaN, by now a negative one, is the operand not chosen.
#if QILIN_PS_IMPL == 1
QILIN_INLINE int32_t scale_and_clamp(float value, float k, float lo, float hi) {
    const __m128i x = _mm_castps_si128(_mm_mul_ss(_mm_set_ss(value), _mm_set_ss(k))), top = _mm_castps_si128(_mm_set_ss(hi));
#if defined(QILIN_PS_SSE41)
    const __m128i low = _mm_min_epi32(x, top);
#else
    const __m128i over = _mm_cmpgt_epi32(x, top);
    const __m128i low = _mm_or_si128(_mm_and_si128(over, top), _mm_andnot_si128(over, x));
#endif
    return _mm_cvttss_si32(_mm_max_ss(_mm_castsi128_ps(low), _mm_set_ss(lo)));  // (maxss gives its second operand for a NaN)
}
#else
QILIN_INLINE int32_t scale_and_clamp(float value, float k, float lo, float hi) {
    const int32_t x = std::bit_cast<int32_t>(value * k), top = std::bit_cast<int32_t>(hi);
    const float low = std::bit_cast<float>(x < top ? x : top);
    return static_cast<int32_t>(low > lo ? low : lo);
}
#endif
inline uint32_t quantize(unsigned type, unsigned scale, double value) {
    if (type < 4) return store_single_ftz(value);  // a float: the scale doesn't count
    const float v = static_cast<float>(value), k = pow2f(signed_scale(scale));
    switch (type) {
    case 4: return static_cast<uint32_t>(scale_and_clamp(v, k, 0.0f, 255.0f));
    case 5: return static_cast<uint32_t>(scale_and_clamp(v, k, 0.0f, 65535.0f));
    case 6: return static_cast<uint32_t>(scale_and_clamp(v, k, -128.0f, 127.0f)) & 0xFFu;
    default: return static_cast<uint32_t>(scale_and_clamp(v, k, -32768.0f, 32767.0f)) & 0xFFFFu;
    }
}

// ---- single mode: an FPR half kept as a float.
//
// A function whose floating point is all single precision (lfs, psq_l, the
// paired-single and "s" instructions: an engine's vector code) is lifted with
// its FPRs as float locals instead of doubles (lift.cpp). A float f stands
// for the double load_single(bits of f): exactly what the register would hold,
// as every single-precision result is such a double. Each operation below
// gives, bit for bit, what the double helpers above give for those doubles:
// the host's own float arithmetic where the result is an ordinary number
// (IEEE's rounding of a float operation is the single rounding Broadway does,
// and two floats' product or sum is exact enough in a double for that to hold
// there too), and the double helpers themselves for everything else (NaNs,
// infinities, results at or below the smallest normal single, where NI mode
// and the NaN rules differ from the host's). Tested against the double
// helpers on random and edge operands (qilin_tests), and with them against
// the reference interpreter (qilin_difftest).
QILIN_INLINE uint32_t fbits(float f) { return std::bit_cast<uint32_t>(f); }
QILIN_INLINE float ffrom(uint32_t b) { return std::bit_cast<float>(b); }
QILIN_INLINE double to_d(float f) {
    return load_single(fbits(f));
}
QILIN_INLINE float to_f(double d) { return ffrom(store_single(d)); }
// A register's double as a float, and whether that loses nothing (it holds a single-precision value).
QILIN_COLD_OUTLINE bool to_f_exact_bits(double d, float& f) {  // the manual's conversion, bit for bit
    const uint32_t b = store_single(d);
    f = ffrom(b);
    return bits(load_single(b)) == bits(d);
}
QILIN_INLINE bool to_f_exact(double d, float& f) {
    // The host's conversion where it is exact: then it is the manual's too, and keeps the value
    // (and the sign); an inexact one changes it. A NaN, an infinity or anything beyond a
    // single's range the manual's way (rare; the host's conversion would also quiet a NaN).
    if (!(std::fabs(d) <= 0x1.fffffep127)) [[unlikely]] return to_f_exact_bits(d, f);
    f = static_cast<float>(d);
    return static_cast<double>(f) == d;
}
// ordinary(), below, split in two for the common path: a normal number well inside the range (one comparison,
// taken almost always), then the rest of ordinary (zero, and on ARM64 the lowest exponent's
// tail), tested only where the first fails. As one expression the compiler computes both
// with flags and an OR at every check; so the first gets a branch of its own. (Plain code
// at each, not a helper taking the rare path as a lambda: MSVC takes many minutes over a large
// lifted function with thousands of those.)
QILIN_INLINE bool ordinary_normal(float r) {
#if defined(__aarch64__) || defined(_M_ARM64)
    // ARM64 can't take the constants below as immediates, and in a large function rebuilds
    // both at every check (four instructions): the exponent field instead, from 2 to 254.
    return ((fbits(r) >> 23) & 0xFFu) - 2u < 253u;
#else
    // The bits without the sign: 0x00800001 to 0x7F7FFFFF. One compare.
    return (fbits(r) << 1) - 0x01000002u <= 0xFDFFFFFCu;
#endif
}
QILIN_INLINE bool ordinary_rest(float r) {
    const uint32_t u = fbits(r) << 1;
#if defined(__aarch64__) || defined(_M_ARM64)
    // Exponent 1 above its smallest value (0x00800001 to 0x00FFFFFF) is ordinary as well, so the
    // answer is exactly the x86 form's.
    return u == 0 || u - 0x01000002u < 0x00FFFFFEu;
#else
    return u == 0;
#endif
}
// A result the host's arithmetic gave as Broadway would: zero, or a normal
// number above the smallest normal single (at it, the value before rounding
// may have been below it: a zero in NI mode).
QILIN_INLINE bool ordinary(float r) { return ordinary_normal(r) || ordinary_rest(r); }
// A single-precision result from the double helpers (single mode's instructions on a double in
// the Cpu: the int-to-float idiom's fsubs on two lfd'd doubles above all) as its float:
// to_f(single(v)), bit for bit. Where the host's rounding of v is a normal single above the
// smallest, that is the answer (single() rounds the same way, and to_f() of a normal single's
// double is that single); anything else (zero, NI mode's zeros, infinities, NaNs) the long way.
QILIN_INLINE float single_to_f(double v) {
    const float f = static_cast<float>(v);
    if (ordinary_normal(f)) [[likely]] return f;
    return to_f(single(v));
}
QILIN_RARE float add_s_rare(float a, float b) { return to_f(single(add(to_d(a), to_d(b)))); }
QILIN_RARE float sub_s_rare(float a, float b) { return to_f(single(sub(to_d(a), to_d(b)))); }
QILIN_RARE float mul_s_rare(float a, float c) { return to_f(single(mul(to_d(a), round25(to_d(c))))); }
QILIN_RARE float div_s_rare(float a, float b) { return to_f(single(div(to_d(a), to_d(b)))); }
QILIN_RARE float madd_s_rare(float a, float c, float b, bool subtract) {
    return to_f(single(madd_single(to_d(a), to_d(c), to_d(b), subtract)));
}
QILIN_INLINE float add_s(float a, float b) {
    const float r = a + b;
    if (ordinary_normal(r)) [[likely]] return r;
    return ordinary_rest(r) ? r : add_s_rare(a, b);
}
QILIN_INLINE float sub_s(float a, float b) {
    const float r = a - b;
    if (ordinary_normal(r)) [[likely]] return r;
    return ordinary_rest(r) ? r : sub_s_rare(a, b);
}
QILIN_INLINE float mul_s(float a, float c) {  // (a single frC is its own 25-bit rounding)
    const float r = a * c;
    if (ordinary_normal(r)) [[likely]] return r;
    return ordinary_rest(r) ? r : mul_s_rare(a, c);
}
QILIN_INLINE float div_s(float a, float b) {
    const float r = a / b;
    if (ordinary_normal(r)) [[likely]] return r;
    return ordinary_rest(r) ? r : div_s_rare(a, b);
}
// a * c + b (or - b), rounded once. Without a fused multiply-add: the product
// is exact as a double and the sum rounds once to double; rounding that to
// single is the single rounding of the exact value unless the double sits
// exactly halfway between two singles and the sum's own rounding put it there
// (it didn't if the sum was exact, which its error term tells: a weight of 1
// or a half times a float, plus a float, is such a sum, and often a true
// tie). Then the careful way decides. `fast` is false when it's needed.
QILIN_INLINE float madd_by_double(float a, float c, float b, bool subtract, bool& fast) {
    const double p = static_cast<double>(a) * static_cast<double>(c), bs = static_cast<double>(subtract ? -b : b);
    const double d = p + bs;
    const float r = static_cast<float>(d);
    fast = ordinary(r);
    if ((bits(d) & 0x1FFFFFFFull) == 0x10000000ull) {
        const double bb = d - p;
        if ((p - (d - bb)) + (bs - bb) != 0.0) fast = false;  // the sum was rounded: two roundings
    }
    return r;
}
#if defined(__FMA__) || defined(__aarch64__) || defined(_M_ARM64) || (defined(_MSC_VER) && !defined(__clang__) && defined(__AVX2__))
#define QILIN_FUSED_FLOAT 1
QILIN_INLINE float madd_fused(float a, float c, float b, bool subtract) {
#if defined(_MSC_VER) && !defined(__clang__) && defined(__AVX2__)
    return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(c), _mm_set_ss(subtract ? -b : b)));
#else
    return std::fma(a, c, subtract ? -b : b);
#endif
}
#endif
QILIN_INLINE float madd_s(float a, float c, float b, bool subtract) {
#if defined(QILIN_FUSED_FLOAT)
    const float r = madd_fused(a, c, b, subtract);
    if (ordinary_normal(r)) [[likely]] return r;
    return ordinary_rest(r) ? r : madd_s_rare(a, c, b, subtract);
#else
    bool fast;
#if defined(QILIN_FMA_AT_RUN_TIME)
    // (One fused operation where the CPU has it, in place of a double product, a sum and the tie's check.)
    float r;
    if (g_fma) {
        r = fma_instruction(a, c, subtract ? -b : b);
        fast = ordinary(r);
    } else {
        r = madd_by_double(a, c, b, subtract, fast);
    }
#else
    const float r = madd_by_double(a, c, b, subtract, fast);
#endif
    return fast ? r : madd_s_rare(a, c, b, subtract);
#endif
}
QILIN_INLINE float neg_s(float f) { return ffrom(fbits(f) ^ 0x80000000u); }
QILIN_INLINE float abs_s(float f) { return ffrom(fbits(f) & 0x7FFFFFFFu); }
QILIN_INLINE float nabs_s(float f) { return ffrom(fbits(f) | 0x80000000u); }
QILIN_INLINE float neg_unless_nan_s(float f) { return f != f ? f : -f; }
// frsp on a single (and ps_sum's moved half): itself, but a denormal becomes a signed zero and a signalling NaN quiet.
QILIN_INLINE float single_s(float f) {
    const uint32_t m = fbits(f) & 0x7FFFFFFFu;
    return (m == 0 || m - 0x00800000u < 0x7F000000u) ? f : to_f(single(to_d(f)));
}
QILIN_INLINE float res_s(float f) { return to_f(estimate_reciprocal(to_d(f))); }
QILIN_INLINE float rsqrte_s(float f) { return to_f(single(estimate_rsqrt(to_d(f)))); }
QILIN_INLINE uint32_t compare_s(float a, float b) { return a < b ? 8u : a > b ? 4u : a == b ? 2u : 1u; }

// ---- the FPSCR's exception bits where an instruction sets them
//
// Lifted arithmetic leaves the FPSCR alone (above): tracking it would cost every operation.
// Three places set it all the same, as Broadway does with every exception disabled (results
// are those of disabled exceptions throughout: an enabled invalid operation or zero divide,
// which would leave frD unchanged, writes it as a disabled one does), out of line and for
// nothing on the common path: a compare with a NaN operand; the record forms (fadd. and the rest, ps_add. and the rest), which copy FX,
// FEX, VX and OX to CR1 and so must know what the instruction itself raised; and, in a function
// that reads the FPSCR back (mffs, mcrfs, a record form), every instruction that sets it, so
// what it reads is what the instructions before it left (lift.cpp).
constexpr uint32_t kFpscrFX = 0x80000000u, kFpscrFEX = 0x40000000u, kFpscrVX = 0x20000000u, kFpscrOX = 0x10000000u;
constexpr uint32_t kFpscrUX = 0x08000000u, kFpscrZX = 0x04000000u, kFpscrXX = 0x02000000u, kFpscrVXSNAN = 0x01000000u;
constexpr uint32_t kFpscrVXISI = 0x00800000u, kFpscrVXIDI = 0x00400000u, kFpscrVXZDZ = 0x00200000u, kFpscrVXIMZ = 0x00100000u;
constexpr uint32_t kFpscrVXVC = 0x00080000u, kFpscrFR = 0x00040000u, kFpscrFI = 0x00020000u, kFpscrFPRF = 0x0001F000u;
constexpr uint32_t kFpscrVXSQRT = 0x00000200u, kFpscrVXCVI = 0x00000100u;
constexpr uint32_t kFpscrExceptions = 0x1FF80700u;  // OX to VXVC, VXSOFT, VXSQRT, VXCVI: FX rises with a new one
constexpr uint32_t kFpscrInvalid = 0x01F80700u;     // VX sums these

QILIN_INLINE bool is_snan(double d) { return is_nan(d) && !(bits(d) & kQuiet); }

// The new FPSCR: `raised` (exception bits, and FR and FI where `rounding`) merged in. Exception
// bits are sticky and FX rises with any new one; FR, FI and FPRF are the instruction's own
// where it defines them; VX and FEX are summaries. CR1's value after it is returned.
inline uint32_t merge_fpscr(uint32_t& fpscr, uint32_t raised, bool rounding, bool sets_fprf, uint32_t fprf) {
    uint32_t f = fpscr;
    if (raised & kFpscrExceptions & ~f) f |= kFpscrFX;
    f |= raised & kFpscrExceptions;
    if (rounding) f = (f & ~(kFpscrFR | kFpscrFI)) | (raised & (kFpscrFR | kFpscrFI));
    if (sets_fprf) f = (f & ~kFpscrFPRF) | fprf;
    f = (f & ~kFpscrVX) | ((f & kFpscrInvalid) ? kFpscrVX : 0u);
    f = (f & ~kFpscrFEX) | (enabled_exception_bits(f) ? kFpscrFEX : 0u);
    fpscr = f;
    return f >> 28;
}

// fcmpu and fcmpo with a NaN operand: VXSNAN for a signalling one; fcmpo (and ps_cmpo0/1) also
// VXVC, for any NaN (with VE clear, as it always is here). Ordered results set nothing.
QILIN_COLD_OUTLINE uint32_t compare_unordered(uint32_t& fpscr, double a, double b, bool ordered) {
    uint32_t e = (is_snan(a) || is_snan(b)) ? kFpscrVXSNAN : 0u;
    if (ordered) e |= kFpscrVXVC;
    merge_fpscr(fpscr, e, false, false, 0);
    return 1;
}
QILIN_INLINE uint32_t compare(uint32_t& fpscr, double a, double b, bool ordered) {
    const uint32_t r = compare(a, b);
    if (r == 1u) [[unlikely]] return compare_unordered(fpscr, a, b, ordered);
    return r;
}
QILIN_INLINE uint32_t compare_s(uint32_t& fpscr, float a, float b, bool ordered) {
    const uint32_t r = compare_s(a, b);
    if (r == 1u) [[unlikely]] return compare_unordered(fpscr, to_d(a), to_d(b), ordered);
    return r;
}
// A compare also writes its result to FPSCR[FPCC] (FPRF but its C bit). Kept only where the
// function reads the FPSCR back (mffs, mcrfs, a record form: lift.cpp), where the store costs nothing.
QILIN_INLINE uint32_t compare_fpcc(uint32_t& fpscr, double a, double b, bool ordered) {
    const uint32_t r = compare(fpscr, a, b, ordered);
    fpscr = (fpscr & ~0x0000F000u) | (r << 12);
    return r;
}

// The record forms. What an instruction computed, for working out what it raised:
enum class Rec : uint8_t {
    kAdd, kSub, kMul, kDiv,  // a op b (kMul: a * c)
    kMadd, kMsub,            // a * c + b, a * c - b (fnmadd and fnmsub: the same, `negated`)
    kRound,                  // frsp of b (and ps_sum's moved half)
    kRes, kRsqrte,           // the estimates of b
    kToInt, kToIntZ,         // fctiw and fctiwz of b
    kMove,                   // fmr, fneg, fabs, fnabs, fsel, the merges: no FPSCR change
};

// FPRF: the result's class and sign (C and FPCC), by single precision's ranges for a single result.
inline uint32_t fprf_of(double v, bool is_single) {
    uint32_t k;
    const bool neg = std::signbit(v);
    if (is_nan(v)) k = 0x11u;
    else if (std::isinf(v)) k = neg ? 0x09u : 0x05u;
    else if (v == 0.0) k = neg ? 0x12u : 0x02u;
    else if (std::fabs(v) < (is_single ? 0x1p-126 : 0x1p-1022)) k = neg ? 0x18u : 0x14u;
    else k = neg ? 0x08u : 0x04u;
    return k << 12;
}

// The exact result's excess over the double the host rounded it to (r), by error-free
// transformations: its sign tells which way r was rounded, and zero that it is exact. Finite
// operands and a finite r only.
inline double rounding_excess(Rec op, double a, double b, double cc, double r) {
    switch (op) {
    case Rec::kAdd: case Rec::kSub: {
        const double y = op == Rec::kSub ? -b : b, yy = r - a;
        return (a - (r - yy)) + (y - yy);
    }
    case Rec::kMul: return fused(a, cc, -r);
    case Rec::kDiv: {
        const double rem = fused(-r, b, a);  // a - r * b, exactly; the excess has its sign over b's
        return std::signbit(b) ? -rem : rem;
    }
    case Rec::kMadd: case Rec::kMsub: {
        const double y = op == Rec::kMsub ? -b : b;
        const double p = a * cc, pe = fused(a, cc, -p);  // a * c = p + pe
        const double s = p + y, yy = s - p, se = (p - (s - yy)) + (y - yy);  // p + y = s + se
        return ((s - r) + se) + pe;
    }
    default: return 0.0;
    }
}
// Near the bottom of the range the transformations' own error terms would underflow (a product
// that lost bits below the smallest subnormal looked exact, and one that came out zero looked
// like a zero): a tiny result's excess is worked out with the operands scaled up by 2^600
// (exactly: a power of two; with frA below 2^400, nothing overflows), where it can't.
inline double rounding_excess_any(Rec op, double a, double b, double cc, double r) {
    if (std::fabs(r) < 0x1p-900 && std::fabs(a) < 0x1p400) {
        constexpr double k = 0x1p600;
        switch (op) {
        case Rec::kMul: return rounding_excess(op, a * k, b, cc, r * k);
        case Rec::kDiv: return rounding_excess(op, a * k, b, cc, r * k);
        case Rec::kMadd: case Rec::kMsub:
            if (std::fabs(a * cc) < 0x1p-300 && std::fabs(b) < 0x1p-300) return rounding_excess(op, a * k, b * k, cc, r * k);
            break;
        default: break;  // (a sum this small is exact: its operands are multiples of the smallest subnormal)
        }
    }
    return rounding_excess(op, a, b, cc, r);
}
// The same under any rounding direction: the transformations above are error-free only when
// rounding to nearest, so under another one they run with the host's rounding set to nearest
// for the while (operands and result through volatiles: the compiler can't move the arithmetic
// across the changes of direction).
inline double excess_nearest(Rec op, double a, double b, double cc, double r) {
    if (!(t_mode & kModeRn)) return rounding_excess_any(op, a, b, cc, r);
    volatile double va = a, vb = b, vc = cc, vr = r;
    set_host_rounding(0);
    volatile double vx = rounding_excess_any(op, va, vb, vc, vr);
    set_host_rounding(t_mode);
    return vx;
}

// What one instruction raised (exception bits, FR and FI), from its operands (zero where it
// has none) and its result as written: `negated` for fnmadd and fnmsub, whose result is the
// negation of the rounded one.
QILIN_COLD_OUTLINE uint32_t raised(Rec op, bool is_single, double a, double b, double cc, double r, bool negated) {
    constexpr uint32_t kInexact = kFpscrXX | kFpscrFI;
    if (negated) r = neg_unless_nan(r);
    switch (op) {
    case Rec::kMove: return 0;
    case Rec::kToInt: case Rec::kToIntZ: {
        const uint32_t e = is_snan(b) ? kFpscrVXSNAN : 0u;
        if (is_nan(b)) return e | kFpscrVXCVI;
        const double t = op == Rec::kToIntZ ? std::trunc(b) : std::nearbyint(b);
        if (t >= 2147483648.0 || t < -2147483648.0) return e | kFpscrVXCVI;
        return t == b ? e : e | kInexact | (std::fabs(t) > std::fabs(b) ? kFpscrFR : 0u);
    }
    case Rec::kRes: case Rec::kRsqrte: {
        if (is_nan(b)) return is_snan(b) ? kFpscrVXSNAN : 0u;
        if (b == 0.0) return kFpscrZX;
        if (op == Rec::kRsqrte) return b < 0.0 ? kFpscrVXSQRT : 0u;
        const double m = std::fabs(b);
        if (m < 0x1p-128) return kFpscrOX | kInexact;  // the reciprocal is beyond a single: the largest one
        if (m >= 0x1p126 && !std::isinf(b)) return kFpscrUX | kInexact;  // below the smallest normal single: zero
        return 0;
    }
    case Rec::kRound: {
        if (is_nan(b)) return is_snan(b) ? kFpscrVXSNAN : 0u;
        if (std::isinf(b)) return 0;
        // (Toward zero, or away from b's sign, an overflow is the largest single, not infinity:
        // anything from 2^128 up overflows whichever the direction.)
        if (std::isinf(r) || std::fabs(b) >= 0x1p128) return kFpscrOX | kInexact;
        if (r == 0.0 && b != 0.0) return kFpscrUX | kInexact;  // NI: below the smallest normal, zero
        if (r == b) return 0u;
        // NI clear: a subnormal single that lost bits underflowed too.
        return kInexact | (std::fabs(r) > std::fabs(b) ? kFpscrFR : 0u) | (std::fabs(r) < 0x1p-126 ? kFpscrUX : 0u);
    }
    default: break;
    }
    // The arithmetic. frC of a single multiply is rounded to 25 bits first, as the result was.
    const bool uses_c = op == Rec::kMul || op == Rec::kMadd || op == Rec::kMsub, uses_b = op != Rec::kMul;
    const double cv = uses_c && is_single ? round25(cc) : cc;
    if ((is_snan(a) || (uses_b && is_snan(b)) || (uses_c && is_snan(cc)))) return kFpscrVXSNAN;
    if (is_nan(a) || (uses_b && is_nan(b)) || (uses_c && is_nan(cc))) return 0;  // a quiet NaN goes through
    const bool ia = std::isinf(a), ib = std::isinf(b), ic = std::isinf(cv);
    switch (op) {
    case Rec::kAdd: case Rec::kSub:
        if (ia && ib && ((std::signbit(a) != std::signbit(b)) == (op == Rec::kAdd))) return kFpscrVXISI;
        if (ia || ib) return 0;
        break;
    case Rec::kMul:
        if ((a == 0.0 && ic) || (ia && cv == 0.0)) return kFpscrVXIMZ;
        if (ia || ic) return 0;
        break;
    case Rec::kDiv:
        if (a == 0.0 && b == 0.0) return kFpscrVXZDZ;
        if (ia && ib) return kFpscrVXIDI;
        if (b == 0.0) return ia ? 0u : kFpscrZX;
        if (ia || ib) return 0;
        break;
    default: {  // the multiply-adds
        if ((a == 0.0 && ic) || (ia && cv == 0.0)) return kFpscrVXIMZ;
        const bool product_negative = std::signbit(a) != std::signbit(cv), addend_negative = std::signbit(b) != (op == Rec::kMsub);
        if ((ia || ic) && ib && product_negative != addend_negative) return kFpscrVXISI;
        if (ia || ib || ic) return 0;
        break;
    }
    }
    // Finite operands: the host's rounding of the exact result to a double, then the
    // instruction's own (NI's flush; single precision).
    const double raw = op == Rec::kAdd ? a + b : op == Rec::kSub ? a - b : op == Rec::kMul ? a * cv : op == Rec::kDiv ? a / b
                     : fused(a, cv, op == Rec::kMsub ? -b : b);
    // An overflow: infinity, or (toward zero, or away from the result's sign) the largest finite
    // value. A single's from 2^128 up whichever the direction; a double's where the exact result
    // is 2^1024 or more, an excess over the largest double of its last place (2^971) or more.
    if (std::isinf(raw) || std::isinf(r) || (is_single && std::fabs(raw) >= 0x1p128)) return kFpscrOX | kInexact;
    const double x = excess_nearest(op, a, b, cv, raw);
    if (!is_single && std::fabs(raw) == std::numeric_limits<double>::max() &&
        (is_nan(x) || (std::fabs(x) >= 0x1p971 && std::signbit(x) == std::signbit(raw))))
        return kFpscrOX | kInexact;
    if (r == 0.0 && (raw != 0.0 || x != 0.0)) return kFpscrUX | kInexact;  // a tiny result made zero
    uint32_t e = 0;
    if (r != raw) e = kInexact | (std::fabs(r) > std::fabs(raw) ? kFpscrFR : 0u);
    else if (x != 0.0) e = kInexact | (std::signbit(x) != std::signbit(r) ? kFpscrFR : 0u);
    // NI clear: a subnormal result that lost bits underflowed too (with UE clear, tiny and inexact).
    if (e && std::fabs(r) < (is_single ? 0x1p-126 : 0x1p-1022)) e |= kFpscrUX;
    return e;
}

// A record form of a scalar instruction: the FPSCR (the Cpu's) as it leaves it, and CR1.
QILIN_COLD_OUTLINE uint32_t record(uint32_t& fpscr, Rec op, bool is_single, double a, double b, double cc, double r, bool negated = false) {
    if (op == Rec::kMove) return fpscr >> 28;
    const bool sets_fprf = op != Rec::kToInt && op != Rec::kToIntZ;  // (fctiw leaves FPRF undefined: unchanged)
    return merge_fpscr(fpscr, raised(op, is_single, a, b, cc, r, negated), true, sets_fprf, sets_fprf ? fprf_of(r, is_single) : 0u);
}
// A paired one: both halves' exceptions; FR, FI and FPRF are ps0's.
QILIN_COLD_OUTLINE uint32_t record_pair(uint32_t& fpscr, Rec op0, double a0, double b0, double c0, double r0, Rec op1, double a1, double b1,
                                        double c1, double r1, bool negated = false) {
    if (op0 == Rec::kMove && op1 == Rec::kMove) return fpscr >> 28;
    const uint32_t e0 = raised(op0, true, a0, b0, c0, r0, negated), e1 = raised(op1, true, a1, b1, c1, r1, negated);
    return merge_fpscr(fpscr, e0 | (e1 & kFpscrExceptions), true, true, fprf_of(r0, true));
}

}  // namespace fp

// psq_l and psq_st by GQR i, any type, through read and write (hardware included). Types 1 to 3 are
// reserved (750CL User's Manual) and trap. psq_l of one element makes ps1 1.0.
QILIN_OUTLINE void psq_load_quantized(Cpu& c, uint32_t ea, unsigned i, bool w, double& ps0, double& ps1) {
    const uint32_t g = c.gqr[i];
    const unsigned type = (g >> 16) & 7, scale = (g >> 24) & 63;
    if (!fp::quant_valid(type)) [[unlikely]] c.hooks->trap(c, ea, "psq_l with an invalid GQR load type");
    const unsigned size = fp::quant_size(type);
    const auto element = [&](uint32_t a) { return fp::dequantize(type, scale, size == 1 ? read8(c, a) : size == 2 ? read16(c, a) : read32(c, a)); };
    const double v0 = element(ea), v1 = w ? 1.0 : element(ea + size);
    ps0 = v0;
    ps1 = v1;
}
QILIN_OUTLINE void psq_store_quantized(Cpu& c, uint32_t ea, unsigned i, bool w, double ps0, double ps1) {
    const uint32_t g = c.gqr[i];
    const unsigned type = g & 7, scale = (g >> 8) & 63;
    if (!fp::quant_valid(type)) [[unlikely]] c.hooks->trap(c, ea, "psq_st with an invalid GQR store type");
    const unsigned size = fp::quant_size(type);
    const auto element = [&](uint32_t a, double value) {
        const uint32_t v = fp::quantize(type, scale, value);
        if (size == 1) write8(c, a, v);
        else if (size == 2) write16(c, a, v);
        else write32(c, a, v);
    };
    element(ea, ps0);
    if (!w) element(ea + size, ps1);
}
QILIN_INLINE void psq_load(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, double& ps0, double& ps1) {
    if (((g >> 16) & 7) == 0) [[likely]] {  // floats: lfs's conversion, two at a time
        if (w) {
            ps0 = fp::load_single(read32(m, ea)), ps1 = 1.0;
            return;
        }
        const uint64_t v = read64(m, ea);
        ps0 = fp::load_single(static_cast<uint32_t>(v >> 32)), ps1 = fp::load_single(static_cast<uint32_t>(v));
        return;
    }
    psq_load_quantized(m.c, ea, i, w, ps0, ps1);
}
QILIN_INLINE void psq_store(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, double ps0, double ps1) {
    if ((g & 7) == 0) [[likely]] {
        if (w) return write32(m, ea, fp::store_single_ftz(ps0));
        return write64(m, ea, uint64_t{fp::store_single_ftz(ps0)} << 32 | fp::store_single_ftz(ps1));
    }
    psq_store_quantized(m.c, ea, i, w, ps0, ps1);
}

// Single mode's psq_l and psq_st (fp's single mode, above): floats move as their bits.
// The quantised types in floats throughout: an integer times a power of two is
// the same float whichever way it's reached (never a denormal: the scale stops
// at 2^-32), and a float's own value is what the double helpers scale too. A
// movie's decoder loads every DCT coefficient this way.
QILIN_OUTLINE void psq_load_quantized_s(Cpu& c, uint32_t ea, unsigned i, bool w, float& ps0, float& ps1) {
    const uint32_t g = c.gqr[i];
    const unsigned type = (g >> 16) & 7;
    const float k = fp::pow2f(-fp::signed_scale((g >> 24) & 63));
    float v0, v1 = 1.0f;
    switch (type) {
    case 4:
        v0 = static_cast<float>(read8(c, ea)) * k;
        if (!w) v1 = static_cast<float>(read8(c, ea + 1)) * k;
        break;
    case 5:
        v0 = static_cast<float>(read16(c, ea)) * k;
        if (!w) v1 = static_cast<float>(read16(c, ea + 2)) * k;
        break;
    case 6:
        v0 = static_cast<float>(static_cast<int8_t>(read8(c, ea))) * k;
        if (!w) v1 = static_cast<float>(static_cast<int8_t>(read8(c, ea + 1))) * k;
        break;
    case 7:
        v0 = static_cast<float>(static_cast<int16_t>(read16(c, ea))) * k;
        if (!w) v1 = static_cast<float>(static_cast<int16_t>(read16(c, ea + 2))) * k;
        break;
    default: {  // an invalid type: traps, as the double version does
        double d0, d1;
        psq_load_quantized(c, ea, i, w, d0, d1);
        v0 = fp::to_f(d0), v1 = fp::to_f(d1);
    }
    }
    ps0 = v0;
    ps1 = v1;
}
// One integer of type T in plain memory at a, scaled by k.
template <typename T>
QILIN_INLINE float dequantize_at(Mem m, uint32_t a, float k) {
    if constexpr (sizeof(T) == 1) return static_cast<float>(static_cast<int32_t>(static_cast<T>(m.base[a]))) * k;
    else return static_cast<float>(static_cast<int32_t>(static_cast<T>(read16_plain(m, a)))) * k;
}
// psq_l of integers of type T, scaled by k, from plain memory; false (nothing read) in the slow range.
template <typename T>
QILIN_INLINE bool psq_load_ints(Mem m, uint32_t ea, float k, bool w, float& ps0, float& ps1) {
    constexpr uint32_t n = sizeof(T);
    if (is_slow_n(ea, w ? n : 2 * n)) [[unlikely]] return false;
    ps1 = w ? 1.0f : dequantize_at<T>(m, ea + n, k);
    ps0 = dequantize_at<T>(m, ea, k);
    return true;
}
QILIN_INLINE void psq_load_s(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, float& ps0, float& ps1) {
    if (((g >> 16) & 7) == 0) [[likely]] {
        if (w) {
            ps0 = fp::ffrom(read32(m, ea)), ps1 = 1.0f;
            return;
        }
        const uint64_t v = read64(m, ea);
        ps0 = fp::ffrom(static_cast<uint32_t>(v >> 32)), ps1 = fp::ffrom(static_cast<uint32_t>(v));
        return;
    }
    // The integer types here too where the GQR isn't the SDK's float pair (GQR0; `i` is a
    // constant, so the test costs nothing there): the SDK's "fast cast" of a short, and a movie
    // decoder's coefficients (s16) and pixels (u8). A pair is one check of the range and one
    // load; the slow range and the invalid types go the general way.
    if (i != 0) {
        const float k = fp::pow2f(-fp::signed_scale((g >> 24) & 63));
        switch ((g >> 16) & 7) {
        case 4: if (psq_load_ints<uint8_t>(m, ea, k, w, ps0, ps1)) return; break;
        case 5: if (psq_load_ints<uint16_t>(m, ea, k, w, ps0, ps1)) return; break;
        case 6: if (psq_load_ints<int8_t>(m, ea, k, w, ps0, ps1)) return; break;
        case 7: if (psq_load_ints<int16_t>(m, ea, k, w, ps0, ps1)) return; break;
        default: break;
        }
    }
    psq_load_quantized_s(m.c, ea, i, w, ps0, ps1);
}
// One element of an integer type for psq_st: k is 2^scale, lo and hi the type's ends.
QILIN_INLINE uint32_t quantize_s(float value, float k, float lo, float hi) {
    return static_cast<uint32_t>(fp::scale_and_clamp(value, k, lo, hi));
}
QILIN_OUTLINE void psq_store_quantized_s(Cpu& c, uint32_t ea, unsigned i, bool w, float ps0, float ps1) {
    const uint32_t g = c.gqr[i];
    const unsigned type = g & 7;
    const float k = fp::pow2f(fp::signed_scale((g >> 8) & 63));
    switch (type) {
    case 4:
        write8(c, ea, quantize_s(ps0, k, 0.0f, 255.0f));
        if (!w) write8(c, ea + 1, quantize_s(ps1, k, 0.0f, 255.0f));
        break;
    case 5:
        write16(c, ea, quantize_s(ps0, k, 0.0f, 65535.0f));
        if (!w) write16(c, ea + 2, quantize_s(ps1, k, 0.0f, 65535.0f));
        break;
    case 6:
        write8(c, ea, quantize_s(ps0, k, -128.0f, 127.0f));
        if (!w) write8(c, ea + 1, quantize_s(ps1, k, -128.0f, 127.0f));
        break;
    case 7:
        write16(c, ea, quantize_s(ps0, k, -32768.0f, 32767.0f));
        if (!w) write16(c, ea + 2, quantize_s(ps1, k, -32768.0f, 32767.0f));
        break;
    default: psq_store_quantized(c, ea, i, w, fp::to_d(ps0), w ? 0.0 : fp::to_d(ps1));  // an invalid type: traps
    }
}
QILIN_INLINE uint32_t psq_bits_s(float f) {  // a value in the single-subnormal range is stored as a signed zero
    const uint32_t b = fp::fbits(f);
    return (b & 0x7F800000u) ? b : b & 0x80000000u;
}
// psq_st of integers of type T, scaled by k, to plain memory; false (nothing written) in the slow range.
template <typename T>
QILIN_INLINE bool psq_store_ints(Mem m, uint32_t ea, float k, bool w, float ps0, float ps1) {
    constexpr uint32_t n = sizeof(T);
    constexpr float lo = static_cast<float>(std::numeric_limits<T>::min()), hi = static_cast<float>(std::numeric_limits<T>::max());
    if (is_slow_n(ea, w ? n : 2 * n)) [[unlikely]] return false;
    const uint32_t b0 = quantize_s(ps0, k, lo, hi);
    if constexpr (n == 1) {
        if (w) {
            m.base[ea] = static_cast<uint8_t>(b0);
            return true;
        }
        const uint16_t s = static_cast<uint16_t>((b0 & 0xFFu) | (quantize_s(ps1, k, lo, hi) & 0xFFu) << 8);  // (b0 at ea: memory order)
        std::memcpy(m.base + ea, &s, 2);
    } else {
        if (w) {
            write16_plain(m, ea, b0);
            return true;
        }
        put32(m, ea, (b0 & 0xFFFFu) << 16 | (quantize_s(ps1, k, lo, hi) & 0xFFFFu));
    }
    return true;
}
QILIN_INLINE void psq_store_s(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, float ps0, float ps1) {
    if ((g & 7) == 0) [[likely]] {
        if (w) return write32(m, ea, psq_bits_s(ps0));
        return write64(m, ea, uint64_t{psq_bits_s(ps0)} << 32 | psq_bits_s(ps1));
    }
    // The integer types here too where the GQR isn't the SDK's float pair (GQR0; `i` is a
    // constant, so the test costs nothing there): a movie's pixels (u8, 96 pairs in each decoded
    // row) and coefficients (s16), JSystem's GQR2. A pair is one check of the range and one
    // store; the slow range and the invalid types go the general way.
    if (i != 0) {
        const float k = fp::pow2f(fp::signed_scale((g >> 8) & 63));
        switch (g & 7) {
        case 4: if (psq_store_ints<uint8_t>(m, ea, k, w, ps0, ps1)) return; break;
        case 5: if (psq_store_ints<uint16_t>(m, ea, k, w, ps0, ps1)) return; break;
        case 6: if (psq_store_ints<int8_t>(m, ea, k, w, ps0, ps1)) return; break;
        case 7: if (psq_store_ints<int16_t>(m, ea, k, w, ps0, ps1)) return; break;
        default: break;
        }
    }
    psq_store_quantized_s(m.c, ea, i, w, ps0, ps1);
}

// psq_l and psq_st through the stack pointer (a prologue saving the halves it uses, the
// epilogue restoring them, with the SDK's GQR0 of floats): the float pairs as plain stack
// memory, anything else the general way.
QILIN_INLINE void psq_load_stack(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, double& ps0, double& ps1) {
    if (((g >> 16) & 7) == 0 && !w) [[likely]] {
        const uint64_t v = read64_stack(m, ea);
        ps0 = fp::load_single(static_cast<uint32_t>(v >> 32)), ps1 = fp::load_single(static_cast<uint32_t>(v));
        return;
    }
    psq_load(m, ea, i, g, w, ps0, ps1);
}
QILIN_INLINE void psq_store_stack(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, double ps0, double ps1) {
    if ((g & 7) == 0 && !w) [[likely]] return write64_stack(m, ea, uint64_t{fp::store_single_ftz(ps0)} << 32 | fp::store_single_ftz(ps1));
    psq_store(m, ea, i, g, w, ps0, ps1);
}
QILIN_INLINE void psq_load_s_stack(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, float& ps0, float& ps1) {
    if (((g >> 16) & 7) == 0 && !w) [[likely]] {
        const uint64_t v = read64_stack(m, ea);
        ps0 = fp::ffrom(static_cast<uint32_t>(v >> 32)), ps1 = fp::ffrom(static_cast<uint32_t>(v));
        return;
    }
    psq_load_s(m, ea, i, g, w, ps0, ps1);
}
QILIN_INLINE void psq_store_s_stack(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, float ps0, float ps1) {
    if ((g & 7) == 0 && !w) [[likely]] return write64_stack(m, ea, uint64_t{psq_bits_s(ps0)} << 32 | psq_bits_s(ps1));
    psq_store_s(m, ea, i, g, w, ps0, ps1);
}

// ---- single mode's paired singles as one vector ("vector mode", lift.cpp)
//
// A single-mode function with paired-single work keeps each FPR as one ps::V: ps0 in lane 0,
// ps1 in lane 1 (on x86 lanes 2 and 3 are never looked at). Every operation gives, bit for bit,
// what the scalar single-mode helpers above give for the two halves: the host's own vector
// arithmetic is, lane by lane, the host's scalar arithmetic those helpers start from, and where
// a lane's result is not ordinary (fp::ordinary: a NaN, an infinity, at or below the smallest
// normal single) both lanes are done again by the scalar helpers themselves. Everything else is
// moving bits (signs, merges, loads and stores). The Cpu keeps its doubles: only a lifted
// function's locals are vectors. Tested lane by lane against the scalar helpers (qilin_tests).
//
// Three implementations: SSE2 (SSE4.1 and FMA where the build has them, FMA also at run time
// as fp::fused), NEON on ARM64, and plain pairs of floats (QILIN_PS_SCALAR forces it).
// The rare paths' convention: on Windows x64 vectors go in registers only with __vectorcall.
#if QILIN_PS_IMPL == 1 && defined(_MSC_VER) && defined(_M_X64)
#define QILIN_VCALL __vectorcall
#else
#define QILIN_VCALL
#endif
namespace ps {
// (Each implementation in a namespace of its own: tests build the others beside the default.)
#if QILIN_PS_IMPL == 1
inline namespace sse {
#elif QILIN_PS_IMPL == 2
inline namespace neon {
#else
inline namespace pairs {
#endif

// psq_l and psq_st's integer types (T: uint8_t, int8_t, uint16_t, int16_t) at host bytes p, in
// guest order (big-endian), w: one element. The lanes as integers, for the implementations that
// gather them one at a time (NEON, pairs), and the bytes to write for two lanes' (or one's)
// quantised values, as psq_store_ints writes them.
template <typename T>
QILIN_INLINE int32_t int_at(const uint8_t* p) {
    if constexpr (sizeof(T) == 1) return static_cast<int32_t>(static_cast<T>(p[0]));
    else {
        uint16_t v;
        std::memcpy(&v, p, 2);
        return static_cast<int32_t>(static_cast<T>(std::byteswap(v)));
    }
}
template <typename T>
QILIN_INLINE void put_ints(uint8_t* p, uint32_t b0, uint32_t b1, bool w) {
    if constexpr (sizeof(T) == 1) {
        if (w) {
            p[0] = static_cast<uint8_t>(b0);
            return;
        }
        const uint16_t v = static_cast<uint16_t>((b0 & 0xFFu) | (b1 & 0xFFu) << 8);  // (b0 at p: memory order)
        std::memcpy(p, &v, 2);
    } else {
        if (w) {
            const uint16_t v = std::byteswap(static_cast<uint16_t>(b0));
            std::memcpy(p, &v, 2);
            return;
        }
        const uint32_t v = std::byteswap((b0 & 0xFFFFu) << 16 | (b1 & 0xFFFFu));
        std::memcpy(p, &v, 4);
    }
}
template <typename T>
inline constexpr float kIntLo = static_cast<float>(std::numeric_limits<T>::min());
template <typename T>
inline constexpr float kIntHi = static_cast<float>(std::numeric_limits<T>::max());

#if QILIN_PS_IMPL == 1
using V = __m128;
QILIN_INLINE V zero() { return _mm_setzero_ps(); }
QILIN_INLINE float lo(V q) { return _mm_cvtss_f32(q); }
QILIN_INLINE float hi(V q) { return _mm_cvtss_f32(_mm_shuffle_ps(q, q, 0x55)); }
QILIN_INLINE V make(float a, float b) { return _mm_unpacklo_ps(_mm_set_ss(a), _mm_set_ss(b)); }
QILIN_INLINE V splat(float a) { return _mm_set1_ps(a); }
QILIN_INLINE V set_lo(V q, float a) { return _mm_move_ss(q, _mm_set_ss(a)); }
QILIN_INLINE V set_hi(V q, float a) { return _mm_unpacklo_ps(q, _mm_set_ss(a)); }
QILIN_INLINE __m128i ibits(V q) { return _mm_castps_si128(q); }
QILIN_INLINE V fbits(__m128i q) { return _mm_castsi128_ps(q); }
// The lanes (bits 0 and 1) that aren't fp::ordinary_normal: (b << 1) - 0x01000002 <= 0xFDFFFFFC
// unsigned, as a signed comparison (both sides with the top bit flipped).
QILIN_INLINE __m128i shifted(V r) { return _mm_add_epi32(ibits(r), ibits(r)); }
QILIN_INLINE int not_normal(V r) {
    const __m128i t = _mm_add_epi32(shifted(r), _mm_set1_epi32(0x7EFFFFFE));
    return _mm_movemask_ps(fbits(_mm_cmpgt_epi32(t, _mm_set1_epi32(0x7DFFFFFC)))) & 3;
}
// ... and of those, the ones that aren't zero either (fp::ordinary_rest): not ordinary.
QILIN_INLINE int not_ordinary(V r) {
    const __m128i u = shifted(r);
    const __m128i bad = _mm_cmpgt_epi32(_mm_add_epi32(u, _mm_set1_epi32(0x7EFFFFFE)), _mm_set1_epi32(0x7DFFFFFC));
    return _mm_movemask_ps(fbits(_mm_andnot_si128(_mm_cmpeq_epi32(u, _mm_setzero_si128()), bad))) & 3;
}
QILIN_INLINE V add_fast(V a, V b) { return _mm_add_ps(a, b); }
QILIN_INLINE V sub_fast(V a, V b) { return _mm_sub_ps(a, b); }
QILIN_INLINE V mul_fast(V a, V b) { return _mm_mul_ps(a, b); }
QILIN_INLINE V div_fast(V a, V b) { return _mm_div_ps(a, b); }
QILIN_INLINE V sign() { return _mm_set1_ps(-0.0f); }
QILIN_INLINE V neg(V q) { return _mm_xor_ps(q, sign()); }
QILIN_INLINE V abs(V q) { return _mm_andnot_ps(sign(), q); }
QILIN_INLINE V nabs(V q) { return _mm_or_ps(q, sign()); }
QILIN_INLINE V neg_unless_nan(V q) { return _mm_xor_ps(q, _mm_and_ps(_mm_cmpord_ps(q, q), sign())); }
// a >= -0.0f ? c : b, per lane (false for a NaN, as the scalar comparison).
QILIN_INLINE V sel(V a, V c, V b) {
    const V m = _mm_cmple_ps(sign(), a);
#if defined(QILIN_PS_SSE41)
    return _mm_blendv_ps(b, c, m);
#else
    return _mm_or_ps(_mm_and_ps(m, c), _mm_andnot_ps(m, b));
#endif
}
QILIN_INLINE V merge00(V a, V b) { return _mm_unpacklo_ps(a, b); }
QILIN_INLINE V merge01(V a, V b) { return _mm_move_ss(b, a); }
QILIN_INLINE V merge10(V a, V b) { return _mm_unpacklo_ps(_mm_shuffle_ps(a, a, 0x55), b); }
QILIN_INLINE V merge11(V a, V b) {
    const V t = _mm_unpacklo_ps(a, b);
    return _mm_movehl_ps(t, t);
}
QILIN_INLINE V dup_lo(V q) { return _mm_shuffle_ps(q, q, 0x00); }
QILIN_INLINE V dup_hi(V q) { return _mm_shuffle_ps(q, q, 0x55); }
// Two big-endian words as read (ps0 the high one), and back: the low 64 bits hold ps1:ps0.
QILIN_INLINE V from_pair(uint64_t v) { return fbits(_mm_cvtsi64_si128(static_cast<long long>((v >> 32) | (v << 32)))); }
QILIN_INLINE uint64_t to_pair(V q) {
    const uint64_t v = static_cast<uint64_t>(_mm_cvtsi128_si64(ibits(q)));
    return (v >> 32) | (v << 32);
}
// psq_bits_s per lane: a value in the single-subnormal range keeps only its sign.
QILIN_INLINE V flush_subnormal(V q) {
    const __m128i b = ibits(q);
    const __m128i z = _mm_cmpeq_epi32(_mm_and_si128(b, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    return fbits(_mm_andnot_si128(_mm_and_si128(z, _mm_set1_epi32(0x7FFFFFFF)), b));
}
// a * c + b with one rounding, both lanes, where the host has the instruction.
#if defined(__FMA__) || (defined(_MSC_VER) && !defined(__clang__) && defined(__AVX2__))
#define QILIN_PS_FUSED 1
QILIN_INLINE V fma_fast(V a, V c, V b) { return _mm_fmadd_ps(a, c, b); }
#elif defined(QILIN_FMA_AT_RUN_TIME)
#define QILIN_PS_FUSED_AT_RUN_TIME 1
#if defined(_MSC_VER) && !defined(__clang__)
QILIN_INLINE V fma_fast(V a, V c, V b) { return _mm_fmadd_ps(a, c, b); }
#else
QILIN_INLINE V fma_fast(V a, V c, V b) {
    __asm__("vfmadd213ps %2, %1, %0" : "+x"(a) : "x"(c), "x"(b));  // a = c * a + b
    return a;
}
#endif
#endif
// psq_l of integers: the n (w) or 2n bytes at p to 32-bit lanes (SSE4.1's extensions and byte
// shuffle, or SSE2's unpacks and shifts), converted, times k: exact both ways (an integer of 16
// bits or fewer is a single, and so is its product by a power of two from 2^-31 to 2^32), so
// the same float as psq_load_ints's per element. Lane 1 is 1.0 for w.
template <typename T>
QILIN_INLINE V load_ints(const uint8_t* p, bool w, float k) {
    __m128i x;
    if constexpr (sizeof(T) == 1) {
        if (w) x = _mm_cvtsi32_si128(p[0]);
        else {
            uint16_t v;
            std::memcpy(&v, p, 2);
            x = _mm_cvtsi32_si128(v);
        }
    } else {
        if (w) {
            uint16_t v;
            std::memcpy(&v, p, 2);
            x = _mm_cvtsi32_si128(v);
        } else {
            int32_t v;
            std::memcpy(&v, p, 4);
            x = _mm_cvtsi32_si128(v);
        }
    }
    __m128i n;
    if constexpr (std::is_same_v<T, uint8_t>) {
#if defined(QILIN_PS_SSE41)
        n = _mm_cvtepu8_epi32(x);
#else
        n = _mm_unpacklo_epi16(_mm_unpacklo_epi8(x, _mm_setzero_si128()), _mm_setzero_si128());
#endif
    } else if constexpr (std::is_same_v<T, int8_t>) {
#if defined(QILIN_PS_SSE41)
        n = _mm_cvtepi8_epi32(x);
#else
        const __m128i t = _mm_unpacklo_epi8(x, x);
        n = _mm_srai_epi32(_mm_unpacklo_epi16(t, t), 24);
#endif
    } else {
        // Big-endian halves: each one's bytes swapped into a lane (the top half of it for the
        // signed type, then shifted down with its sign).
        constexpr bool s = std::is_same_v<T, int16_t>;
#if defined(QILIN_PS_SSE41)
        n = s ? _mm_srai_epi32(_mm_shuffle_epi8(x, _mm_setr_epi8(-1, -1, 1, 0, -1, -1, 3, 2, -1, -1, -1, -1, -1, -1, -1, -1)), 16)
              : _mm_shuffle_epi8(x, _mm_setr_epi8(1, 0, -1, -1, 3, 2, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1));
#else
        const __m128i h = _mm_or_si128(_mm_slli_epi16(x, 8), _mm_srli_epi16(x, 8));
        n = s ? _mm_srai_epi32(_mm_unpacklo_epi16(_mm_setzero_si128(), h), 16) : _mm_unpacklo_epi16(h, _mm_setzero_si128());
#endif
    }
    const V r = _mm_mul_ps(_mm_cvtepi32_ps(n), _mm_set1_ps(k));
    return w ? set_hi(r, 1.0f) : r;
}
// psq_st of integers, both lanes as fp::scale_and_clamp gives them. The conversion makes 0x80000000 of
// every lane outside an int32's range and of every NaN: right for the negative ones, and one less,
// 0x7FFFFFFF, is right for the positive ones (whose bits are above those of the last float below 2^31).
// The packs then clamp to the type.
template <typename T>
QILIN_INLINE void store_ints(uint8_t* p, V q, float k, bool w) {
    const V x = _mm_mul_ps(q, _mm_set1_ps(k));
    const __m128i over = _mm_cmpgt_epi32(ibits(x), _mm_set1_epi32(0x4EFFFFFF));
    const __m128i n = _mm_add_epi32(_mm_cvttps_epi32(x), over);
    if constexpr (sizeof(T) == 1) {
        const __m128i h = _mm_packs_epi32(n, n);
        const uint32_t v = static_cast<uint32_t>(_mm_cvtsi128_si32(std::is_same_v<T, uint8_t> ? _mm_packus_epi16(h, h) : _mm_packs_epi16(h, h)));
        std::memcpy(p, &v, w ? 1 : 2);
    } else {
        __m128i h;
        if constexpr (std::is_same_v<T, int16_t>) {
            h = _mm_packs_epi32(n, n);
        } else {
#if defined(QILIN_PS_SSE41)
            h = _mm_packus_epi32(n, n);
#else
            // (SSE2 packs signed halves only: negative lanes to 0, then through the signed range and back.)
            const __m128i m = _mm_sub_epi32(_mm_andnot_si128(_mm_srai_epi32(n, 31), n), _mm_set1_epi32(0x8000));
            h = _mm_xor_si128(_mm_packs_epi32(m, m), _mm_set1_epi16(-0x8000));
#endif
        }
        const uint32_t v = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_or_si128(_mm_slli_epi16(h, 8), _mm_srli_epi16(h, 8))));
        std::memcpy(p, &v, w ? 2 : 4);
    }
}

#elif QILIN_PS_IMPL == 2
using V = float32x2_t;
QILIN_INLINE V zero() { return vdup_n_f32(0.0f); }
QILIN_INLINE float lo(V q) { return vget_lane_f32(q, 0); }
QILIN_INLINE float hi(V q) { return vget_lane_f32(q, 1); }
QILIN_INLINE V make(float a, float b) { return vset_lane_f32(b, vdup_n_f32(a), 1); }
QILIN_INLINE V splat(float a) { return vdup_n_f32(a); }
QILIN_INLINE V set_lo(V q, float a) { return vset_lane_f32(a, q, 0); }
QILIN_INLINE V set_hi(V q, float a) { return vset_lane_f32(a, q, 1); }
QILIN_INLINE uint32x2_t ibits(V q) { return vreinterpret_u32_f32(q); }
QILIN_INLINE V fbits(uint32x2_t q) { return vreinterpret_f32_u32(q); }
QILIN_INLINE bool any(uint32x2_t m) { return vget_lane_u64(vreinterpret_u64_u32(m), 0) != 0; }
// The lanes that aren't fp::ordinary_normal, (b << 1) - 0x01000002 <= 0xFDFFFFFC (unsigned); and
// of those, the ones that aren't zero either: not ordinary.
QILIN_INLINE uint32x2_t normal(uint32x2_t u) { return vcle_u32(vsub_u32(u, vdup_n_u32(0x01000002u)), vdup_n_u32(0xFDFFFFFCu)); }
QILIN_INLINE int not_normal(V r) { return any(vmvn_u32(normal(vshl_n_u32(ibits(r), 1)))); }
QILIN_INLINE int not_ordinary(V r) {
    const uint32x2_t u = vshl_n_u32(ibits(r), 1);
    return any(vbic_u32(vmvn_u32(normal(u)), vceq_u32(u, vdup_n_u32(0))));
}
QILIN_INLINE V add_fast(V a, V b) { return vadd_f32(a, b); }
QILIN_INLINE V sub_fast(V a, V b) { return vsub_f32(a, b); }
QILIN_INLINE V mul_fast(V a, V b) { return vmul_f32(a, b); }
QILIN_INLINE V div_fast(V a, V b) { return vdiv_f32(a, b); }
// Signs as integer operations: bits only, whatever the lane holds.
QILIN_INLINE uint32x2_t sign() { return vdup_n_u32(0x80000000u); }
QILIN_INLINE V neg(V q) { return fbits(veor_u32(ibits(q), sign())); }
QILIN_INLINE V abs(V q) { return fbits(vbic_u32(ibits(q), sign())); }
QILIN_INLINE V nabs(V q) { return fbits(vorr_u32(ibits(q), sign())); }
QILIN_INLINE V neg_unless_nan(V q) { return fbits(veor_u32(ibits(q), vand_u32(vceq_f32(q, q), sign()))); }
QILIN_INLINE V sel(V a, V c, V b) { return vbsl_f32(vcge_f32(a, vdup_n_f32(-0.0f)), c, b); }
QILIN_INLINE V merge00(V a, V b) { return vzip1_f32(a, b); }
QILIN_INLINE V merge01(V a, V b) { return vset_lane_f32(vget_lane_f32(a, 0), b, 0); }
QILIN_INLINE V merge10(V a, V b) { return vext_f32(a, b, 1); }
QILIN_INLINE V merge11(V a, V b) { return vzip2_f32(a, b); }
QILIN_INLINE V dup_lo(V q) { return vdup_lane_f32(q, 0); }
QILIN_INLINE V dup_hi(V q) { return vdup_lane_f32(q, 1); }
QILIN_INLINE V from_pair(uint64_t v) { return vreinterpret_f32_u64(vcreate_u64((v >> 32) | (v << 32))); }
QILIN_INLINE uint64_t to_pair(V q) {
    const uint64_t v = vget_lane_u64(vreinterpret_u64_f32(q), 0);
    return (v >> 32) | (v << 32);
}
QILIN_INLINE V flush_subnormal(V q) {
    const uint32x2_t b = ibits(q);
    const uint32x2_t z = vceq_u32(vand_u32(b, vdup_n_u32(0x7F800000u)), vdup_n_u32(0));
    return fbits(vbic_u32(b, vand_u32(z, vdup_n_u32(0x7FFFFFFFu))));
}
#define QILIN_PS_FUSED 1
QILIN_INLINE V fma_fast(V a, V c, V b) { return vfma_f32(b, a, c); }  // b + a * c, one rounding
// psq_l of integers: the lanes gathered as integers, converted and scaled together (exact, as
// the SSE form says). Lane 1 is 1.0 for w.
template <typename T>
QILIN_INLINE V load_ints(const uint8_t* p, bool w, float k) {
    const uint32_t a = static_cast<uint32_t>(int_at<T>(p)), b = w ? 0u : static_cast<uint32_t>(int_at<T>(p + sizeof(T)));
    const V r = vmul_f32(vcvt_f32_s32(vreinterpret_s32_u64(vcreate_u64(uint64_t{b} << 32 | a))), vdup_n_f32(k));
    return w ? set_hi(r, 1.0f) : r;
}
// psq_st of integers, both lanes as fp::scale_and_clamp: the integer minimum, then the maximum that
// gives the number where the other operand is a NaN.
template <typename T>
QILIN_INLINE void store_ints(uint8_t* p, V q, float k, bool w) {
    const int32x2_t x = vreinterpret_s32_f32(vmul_f32(q, vdup_n_f32(k)));
    const V low = vreinterpret_f32_s32(vmin_s32(x, vreinterpret_s32_f32(vdup_n_f32(kIntHi<T>))));
    const uint64_t n = vget_lane_u64(vreinterpret_u64_s32(vcvt_s32_f32(vmaxnm_f32(low, vdup_n_f32(kIntLo<T>)))), 0);
    put_ints<T>(p, static_cast<uint32_t>(n), static_cast<uint32_t>(n >> 32), w);
}

#else
struct V {
    float a, b;
};
QILIN_INLINE V zero() { return {0.0f, 0.0f}; }
QILIN_INLINE float lo(V q) { return q.a; }
QILIN_INLINE float hi(V q) { return q.b; }
QILIN_INLINE V make(float a, float b) { return {a, b}; }
QILIN_INLINE V splat(float a) { return {a, a}; }
QILIN_INLINE V set_lo(V q, float a) { return {a, q.b}; }
QILIN_INLINE V set_hi(V q, float a) { return {q.a, a}; }
QILIN_INLINE V neg(V q) { return {fp::neg_s(q.a), fp::neg_s(q.b)}; }
QILIN_INLINE V abs(V q) { return {fp::abs_s(q.a), fp::abs_s(q.b)}; }
QILIN_INLINE V nabs(V q) { return {fp::nabs_s(q.a), fp::nabs_s(q.b)}; }
QILIN_INLINE V neg_unless_nan(V q) { return {fp::neg_unless_nan_s(q.a), fp::neg_unless_nan_s(q.b)}; }
QILIN_INLINE V sel(V a, V c, V b) { return {a.a >= -0.0f ? c.a : b.a, a.b >= -0.0f ? c.b : b.b}; }
QILIN_INLINE V merge00(V a, V b) { return {a.a, b.a}; }
QILIN_INLINE V merge01(V a, V b) { return {a.a, b.b}; }
QILIN_INLINE V merge10(V a, V b) { return {a.b, b.a}; }
QILIN_INLINE V merge11(V a, V b) { return {a.b, b.b}; }
QILIN_INLINE V dup_lo(V q) { return {q.a, q.a}; }
QILIN_INLINE V dup_hi(V q) { return {q.b, q.b}; }
QILIN_INLINE V from_pair(uint64_t v) { return {fp::ffrom(static_cast<uint32_t>(v >> 32)), fp::ffrom(static_cast<uint32_t>(v))}; }
QILIN_INLINE uint64_t to_pair(V q) { return uint64_t{fp::fbits(q.a)} << 32 | fp::fbits(q.b); }
QILIN_INLINE V flush_subnormal(V q) { return {fp::ffrom(psq_bits_s(q.a)), fp::ffrom(psq_bits_s(q.b))}; }
template <typename T>
QILIN_INLINE V load_ints(const uint8_t* p, bool w, float k) {
    return {static_cast<float>(int_at<T>(p)) * k, w ? 1.0f : static_cast<float>(int_at<T>(p + sizeof(T))) * k};
}
template <typename T>
QILIN_INLINE void store_ints(uint8_t* p, V q, float k, bool w) {
    put_ints<T>(p, quantize_s(q.a, k, kIntLo<T>, kIntHi<T>), w ? 0u : quantize_s(q.b, k, kIntLo<T>, kIntHi<T>), w);
}
#endif

// Both lanes by the scalar helpers: the rare paths, and the operations kept scalar.
QILIN_RARE V QILIN_VCALL add_rare(V a, V b) { return make(fp::add_s(lo(a), lo(b)), fp::add_s(hi(a), hi(b))); }
QILIN_RARE V QILIN_VCALL sub_rare(V a, V b) { return make(fp::sub_s(lo(a), lo(b)), fp::sub_s(hi(a), hi(b))); }
QILIN_RARE V QILIN_VCALL mul_rare(V a, V c) { return make(fp::mul_s(lo(a), lo(c)), fp::mul_s(hi(a), hi(c))); }
QILIN_RARE V QILIN_VCALL div_rare(V a, V b) { return make(fp::div_s(lo(a), lo(b)), fp::div_s(hi(a), hi(b))); }
QILIN_INLINE V madd_lanes(V a, V c, V b, bool subtract) {
    return make(fp::madd_s(lo(a), lo(c), lo(b), subtract), fp::madd_s(hi(a), hi(c), hi(b), subtract));
}
QILIN_RARE V QILIN_VCALL madd_rare(V a, V c, V b, bool subtract) { return madd_lanes(a, c, b, subtract); }

#if QILIN_PS_IMPL == 0
QILIN_INLINE V add(V a, V b) { return {fp::add_s(a.a, b.a), fp::add_s(a.b, b.b)}; }
QILIN_INLINE V sub(V a, V b) { return {fp::sub_s(a.a, b.a), fp::sub_s(a.b, b.b)}; }
QILIN_INLINE V mul(V a, V c) { return {fp::mul_s(a.a, c.a), fp::mul_s(a.b, c.b)}; }
QILIN_INLINE V div(V a, V b) { return {fp::div_s(a.a, b.a), fp::div_s(a.b, b.b)}; }
QILIN_INLINE V madd(V a, V c, V b, bool subtract) { return madd_lanes(a, c, b, subtract); }
#else
// The host's result where both lanes are ordinary (one test of both, a second for zeros only
// where the first fails, as the scalar helpers), else both lanes the scalar way.
QILIN_INLINE V add(V a, V b) {
    const V r = add_fast(a, b);
    if (not_normal(r)) [[unlikely]] {
        if (not_ordinary(r)) return add_rare(a, b);
    }
    return r;
}
QILIN_INLINE V sub(V a, V b) {
    const V r = sub_fast(a, b);
    if (not_normal(r)) [[unlikely]] {
        if (not_ordinary(r)) return sub_rare(a, b);
    }
    return r;
}
QILIN_INLINE V mul(V a, V c) {  // (a single frC is its own 25-bit rounding, as fp::mul_s)
    const V r = mul_fast(a, c);
    if (not_normal(r)) [[unlikely]] {
        if (not_ordinary(r)) return mul_rare(a, c);
    }
    return r;
}
QILIN_INLINE V div(V a, V b) {
    const V r = div_fast(a, b);
    if (not_normal(r)) [[unlikely]] {
        if (not_ordinary(r)) return div_rare(a, b);
    }
    return r;
}
// a * c + b (or - b), rounded once: the fused instruction where fp::madd_s uses it, with its
// check; else (no FMA on this CPU) fp::madd_s per lane.
QILIN_INLINE V madd(V a, V c, V b, bool subtract) {
#if defined(QILIN_PS_FUSED) || defined(QILIN_PS_FUSED_AT_RUN_TIME)
#if defined(QILIN_PS_FUSED_AT_RUN_TIME)
    if (!fp::g_fma) return madd_lanes(a, c, b, subtract);
#endif
    const V r = fma_fast(a, c, subtract ? neg(b) : b);
    if (not_normal(r)) [[unlikely]] {
        if (not_ordinary(r)) return madd_rare(a, c, b, subtract);
    }
    return r;
#else
    return madd_lanes(a, c, b, subtract);
#endif
}
#endif

// ps_sum0 and ps_sum1 (a dot product's last step, a few in every matrix routine): the sum
// a0 + b1 into one lane, the moved half of c into the other, with one check of both. Where
// both are ordinary (fp::ordinary) that is the scalar helpers' answer too: add_s's sum is the
// host's then, and single_s of an ordinary single is itself. Else both lanes the scalar way.
QILIN_RARE V QILIN_VCALL sum0_lanes(V a, V b, V c) { return make(fp::add_s(lo(a), hi(b)), fp::single_s(hi(c))); }
QILIN_RARE V QILIN_VCALL sum1_lanes(V a, V b, V c) { return make(fp::single_s(lo(c)), fp::add_s(lo(a), hi(b))); }
#if QILIN_PS_IMPL == 0
QILIN_INLINE V sum0(V a, V b, V c) { return make(fp::add_s(lo(a), hi(b)), fp::single_s(hi(c))); }
QILIN_INLINE V sum1(V a, V b, V c) { return make(fp::single_s(lo(c)), fp::add_s(lo(a), hi(b))); }
#else
QILIN_INLINE V sum0(V a, V b, V c) {
#if QILIN_PS_IMPL == 1
    const V r = _mm_unpacklo_ps(add_fast(a, dup_hi(b)), dup_hi(c));  // a0 + b1, c1
#else
    const V r = vzip1_f32(add_fast(a, dup_hi(b)), dup_hi(c));
#endif
    if (not_normal(r)) [[unlikely]] {
        if (not_ordinary(r)) return sum0_lanes(a, b, c);
    }
    return r;
}
QILIN_INLINE V sum1(V a, V b, V c) {
#if QILIN_PS_IMPL == 1
    const V r = _mm_unpacklo_ps(c, add_fast(a, dup_hi(b)));  // c0, a0 + b1
#else
    const V r = vzip1_f32(c, add_fast(a, dup_hi(b)));
#endif
    if (not_normal(r)) [[unlikely]] {
        if (not_ordinary(r)) return sum1_lanes(a, b, c);
    }
    return r;
}
#endif
// ps_res and ps_rsqrte: the scalar helpers per lane (rare in hot code).
QILIN_INLINE V res(V b) { return make(fp::res_s(lo(b)), fp::res_s(hi(b))); }
QILIN_INLINE V rsqrte(V b) { return make(fp::rsqrte_s(lo(b)), fp::rsqrte_s(hi(b))); }

// A register's double into a lane, and whether that loses nothing (fp::to_f_exact).
QILIN_INLINE bool fetch_lo(double d, V& q) {
    float f;
    const bool exact = fp::to_f_exact(d, f);
    q = set_lo(q, f);
    return exact;
}
QILIN_INLINE bool fetch_hi(double d, V& q) {
    float f;
    const bool exact = fp::to_f_exact(d, f);
    q = set_hi(q, f);
    return exact;
}
// Both lanes back to a register's halves as doubles (fp::to_d, each): one conversion of the
// pair, where neither is a NaN (the host's conversion is the manual's then, a denormal coming
// out normalised); a NaN keeps its bits the scalar way. A vector-mode function writes its
// registers back so at every call and way out: a dozen of them at a time.
QILIN_RARE void QILIN_VCALL put_lanes(double& d0, double& d1, V q) {
    d0 = fp::to_d(lo(q));
    d1 = fp::to_d(hi(q));
}
QILIN_INLINE void put(double& d0, double& d1, V q) {
#if QILIN_PS_IMPL == 1
    if (_mm_movemask_ps(_mm_cmpunord_ps(q, q)) & 3) [[unlikely]] return put_lanes(d0, d1, q);
    const __m128d d = _mm_cvtps_pd(q);
    _mm_store_sd(&d0, d);
    _mm_storeh_pd(&d1, d);
#elif QILIN_PS_IMPL == 2
    if (vget_lane_u64(vreinterpret_u64_u32(vceq_f32(q, q)), 0) != ~uint64_t{0}) [[unlikely]] return put_lanes(d0, d1, q);
    const float64x2_t d = vcvt_f64_f32(q);
    d0 = vgetq_lane_f64(d, 0);
    d1 = vgetq_lane_f64(d, 1);
#else
    d0 = fp::to_d(q.a);
    d1 = fp::to_d(q.b);
#endif
}

}  // inline namespace
}  // namespace ps

// psq_l and psq_st of a vector: psq_load_s and psq_store_s, with the float pairs as one move, and
// the integer types (where psq_load_s and psq_store_s take them inline: a GQR other than 0, and
// plain memory) converted, scaled and clamped as one vector. The rest the general way.
template <typename T>
QILIN_INLINE bool psq_load_ints_v(Mem m, uint32_t ea, float k, bool w, ps::V& q) {
    if (is_slow_n(ea, w ? sizeof(T) : 2 * sizeof(T))) [[unlikely]] return false;
    q = ps::load_ints<T>(m.base + ea, w, k);
    return true;
}
template <typename T>
QILIN_INLINE bool psq_store_ints_v(Mem m, uint32_t ea, float k, bool w, ps::V q) {
    if (is_slow_n(ea, w ? sizeof(T) : 2 * sizeof(T))) [[unlikely]] return false;
    ps::store_ints<T>(m.base + ea, q, k, w);
    return true;
}
QILIN_INLINE void psq_load_v(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, ps::V& q) {
    const unsigned type = (g >> 16) & 7;
    if (type == 0) [[likely]] {
        if (!w) q = ps::from_pair(read64(m, ea));
        else q = ps::make(fp::ffrom(read32(m, ea)), 1.0f);
        return;
    }
    if (i != 0) {
        const float k = fp::pow2f(-fp::signed_scale((g >> 24) & 63));
        switch (type) {
        case 4: if (psq_load_ints_v<uint8_t>(m, ea, k, w, q)) return; break;
        case 5: if (psq_load_ints_v<uint16_t>(m, ea, k, w, q)) return; break;
        case 6: if (psq_load_ints_v<int8_t>(m, ea, k, w, q)) return; break;
        case 7: if (psq_load_ints_v<int16_t>(m, ea, k, w, q)) return; break;
        default: break;
        }
    }
    float a, b;
    psq_load_quantized_s(m.c, ea, i, w, a, b);
    q = ps::make(a, b);
}
QILIN_INLINE void psq_store_v(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, ps::V q) {
    const unsigned type = g & 7;
    if (type == 0) [[likely]] {
        if (!w) write64(m, ea, ps::to_pair(ps::flush_subnormal(q)));
        else write32(m, ea, psq_bits_s(ps::lo(q)));
        return;
    }
    if (i != 0) {
        const float k = fp::pow2f(fp::signed_scale((g >> 8) & 63));
        switch (type) {
        case 4: if (psq_store_ints_v<uint8_t>(m, ea, k, w, q)) return; break;
        case 5: if (psq_store_ints_v<uint16_t>(m, ea, k, w, q)) return; break;
        case 6: if (psq_store_ints_v<int8_t>(m, ea, k, w, q)) return; break;
        case 7: if (psq_store_ints_v<int16_t>(m, ea, k, w, q)) return; break;
        default: break;
        }
    }
    psq_store_quantized_s(m.c, ea, i, w, ps::lo(q), w ? 0.0f : ps::hi(q));
}
QILIN_INLINE void psq_load_v_stack(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, ps::V& q) {
    if (((g >> 16) & 7) == 0 && !w) [[likely]] {
        q = ps::from_pair(read64_stack(m, ea));
        return;
    }
    psq_load_v(m, ea, i, g, w, q);
}
// psq_st to the write-gather pipe inside a run of stores to it (pipe_at): floats, which is what a
// matrix is sent as, straight on; another type (the GQR says, at run time) the general way.
QILIN_INLINE void psq_pipe(Mem m, uint8_t*& pipe, uint32_t ea, unsigned i, uint32_t g, bool w, double ps0, double ps1) {
    if ((g & 7) == 0) [[likely]] {
        pipe_put32(pipe, fp::store_single_ftz(ps0));
        if (!w) pipe_put32(pipe, fp::store_single_ftz(ps1));
        return;
    }
    pipe_end(m.c, pipe);
    psq_store(m, ea, i, g, w, ps0, ps1);
    pipe = pipe_at();
}
QILIN_INLINE void psq_pipe_s(Mem m, uint8_t*& pipe, uint32_t ea, unsigned i, uint32_t g, bool w, float ps0, float ps1) {
    if ((g & 7) == 0) [[likely]] {
        pipe_put32(pipe, psq_bits_s(ps0));
        if (!w) pipe_put32(pipe, psq_bits_s(ps1));
        return;
    }
    pipe_end(m.c, pipe);
    psq_store_s(m, ea, i, g, w, ps0, ps1);
    pipe = pipe_at();
}
QILIN_INLINE void psq_pipe_v(Mem m, uint8_t*& pipe, uint32_t ea, unsigned i, uint32_t g, bool w, ps::V q) {
    if ((g & 7) == 0) [[likely]] {
        if (!w) pipe_put64(pipe, ps::to_pair(ps::flush_subnormal(q)));
        else pipe_put32(pipe, psq_bits_s(ps::lo(q)));
        return;
    }
    pipe_end(m.c, pipe);
    psq_store_v(m, ea, i, g, w, q);
    pipe = pipe_at();
}
QILIN_INLINE void psq_store_v_stack(Mem m, uint32_t ea, unsigned i, uint32_t g, bool w, ps::V q) {
    if ((g & 7) == 0 && !w) [[likely]] return write64_stack(m, ea, ps::to_pair(ps::flush_subnormal(q)));
    psq_store_v(m, ea, i, g, w, q);
}

// psq_l and psq_st with GQR0 in a program that never writes it (LiftInput::gqr0_float): it holds
// the SDK's 0, floats without a scale, from reset on, so the type needn't be looked at (nor the
// quantised types' way kept beside the float pair's, with the call that clobbers registers). Each
// is its general form's float path, for doubles (lfs's conversion), floats and vectors.
QILIN_INLINE void psq_load0(Mem m, uint32_t ea, bool w, double& ps0, double& ps1) {
    if (w) {
        ps0 = fp::load_single(read32(m, ea)), ps1 = 1.0;
        return;
    }
    const uint64_t v = read64(m, ea);
    ps0 = fp::load_single(static_cast<uint32_t>(v >> 32)), ps1 = fp::load_single(static_cast<uint32_t>(v));
}
QILIN_INLINE void psq_store0(Mem m, uint32_t ea, bool w, double ps0, double ps1) {
    if (w) return write32(m, ea, fp::store_single_ftz(ps0));
    write64(m, ea, uint64_t{fp::store_single_ftz(ps0)} << 32 | fp::store_single_ftz(ps1));
}
QILIN_INLINE void psq_load_s0(Mem m, uint32_t ea, bool w, float& ps0, float& ps1) {
    if (w) {
        ps0 = fp::ffrom(read32(m, ea)), ps1 = 1.0f;
        return;
    }
    const uint64_t v = read64(m, ea);
    ps0 = fp::ffrom(static_cast<uint32_t>(v >> 32)), ps1 = fp::ffrom(static_cast<uint32_t>(v));
}
QILIN_INLINE void psq_store_s0(Mem m, uint32_t ea, bool w, float ps0, float ps1) {
    if (w) return write32(m, ea, psq_bits_s(ps0));
    write64(m, ea, uint64_t{psq_bits_s(ps0)} << 32 | psq_bits_s(ps1));
}
QILIN_INLINE void psq_load_v0(Mem m, uint32_t ea, bool w, ps::V& q) {
    if (!w) q = ps::from_pair(read64(m, ea));
    else q = ps::make(fp::ffrom(read32(m, ea)), 1.0f);
}
QILIN_INLINE void psq_store_v0(Mem m, uint32_t ea, bool w, ps::V q) {
    if (!w) write64(m, ea, ps::to_pair(ps::flush_subnormal(q)));
    else write32(m, ea, psq_bits_s(ps::lo(q)));
}
// The same to the pipe's buffer (psq_pipe).
QILIN_INLINE void psq_pipe0(Mem, uint8_t*& pipe, uint32_t, bool w, double ps0, double ps1) {
    pipe_put32(pipe, fp::store_single_ftz(ps0));
    if (!w) pipe_put32(pipe, fp::store_single_ftz(ps1));
}
QILIN_INLINE void psq_pipe_s0(Mem, uint8_t*& pipe, uint32_t, bool w, float ps0, float ps1) {
    pipe_put32(pipe, psq_bits_s(ps0));
    if (!w) pipe_put32(pipe, psq_bits_s(ps1));
}
QILIN_INLINE void psq_pipe_v0(Mem, uint8_t*& pipe, uint32_t, bool w, ps::V q) {
    if (!w) pipe_put64(pipe, ps::to_pair(ps::flush_subnormal(q)));
    else pipe_put32(pipe, psq_bits_s(ps::lo(q)));
}
// The same through the stack pointer (plain memory, as read32_stack and the rest).
QILIN_INLINE void psq_load0_stack(Mem m, uint32_t ea, bool w, double& ps0, double& ps1) {
    if (w) {
        ps0 = fp::load_single(read32_stack(m, ea)), ps1 = 1.0;
        return;
    }
    const uint64_t v = read64_stack(m, ea);
    ps0 = fp::load_single(static_cast<uint32_t>(v >> 32)), ps1 = fp::load_single(static_cast<uint32_t>(v));
}
QILIN_INLINE void psq_store0_stack(Mem m, uint32_t ea, bool w, double ps0, double ps1) {
    if (w) return write32_stack(m, ea, fp::store_single_ftz(ps0));
    write64_stack(m, ea, uint64_t{fp::store_single_ftz(ps0)} << 32 | fp::store_single_ftz(ps1));
}
QILIN_INLINE void psq_load_s0_stack(Mem m, uint32_t ea, bool w, float& ps0, float& ps1) {
    if (w) {
        ps0 = fp::ffrom(read32_stack(m, ea)), ps1 = 1.0f;
        return;
    }
    const uint64_t v = read64_stack(m, ea);
    ps0 = fp::ffrom(static_cast<uint32_t>(v >> 32)), ps1 = fp::ffrom(static_cast<uint32_t>(v));
}
QILIN_INLINE void psq_store_s0_stack(Mem m, uint32_t ea, bool w, float ps0, float ps1) {
    if (w) return write32_stack(m, ea, psq_bits_s(ps0));
    write64_stack(m, ea, uint64_t{psq_bits_s(ps0)} << 32 | psq_bits_s(ps1));
}
QILIN_INLINE void psq_load_v0_stack(Mem m, uint32_t ea, bool w, ps::V& q) {
    if (!w) q = ps::from_pair(read64_stack(m, ea));
    else q = ps::make(fp::ffrom(read32_stack(m, ea)), 1.0f);
}
QILIN_INLINE void psq_store_v0_stack(Mem m, uint32_t ea, bool w, ps::V q) {
    if (!w) write64_stack(m, ea, ps::to_pair(ps::flush_subnormal(q)));
    else write32_stack(m, ea, psq_bits_s(ps::lo(q)));
}

}  // namespace qilin::rt
