// Textures from guest memory (texture.hpp).
//
// The formats, tiling and colour expansions are the hardware's, as YAGCD
// and Dolphin's TextureDecoder_Generic.cpp document them: 8x8, 8x4 or 4x4
// tiles of 32 bytes (RGBA8: 64, in two halves, AR then GB); 4-bit, 8-bit
// and 14-bit indices into a palette in TMEM; CMPR as 2x2 DXT1-like blocks
// with the console's own blends.
#include "texture.hpp"
#include "recorder.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>
#include <tuple>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "qilin/rt/system.hpp"

namespace billy::gx {
namespace rt = qilin::rt;

namespace {

uint8_t g_tmem[1024 * 1024];  // TMEM: palettes live here (offsets in 512-byte units)

constexpr uint8_t c3(unsigned v) { return static_cast<uint8_t>((v << 5) | (v << 2) | (v >> 1)); }
constexpr uint8_t c4(unsigned v) { return static_cast<uint8_t>(v * 17); }
constexpr uint8_t c5(unsigned v) { return static_cast<uint8_t>((v << 3) | (v >> 2)); }
constexpr uint8_t c6(unsigned v) { return static_cast<uint8_t>((v << 2) | (v >> 4)); }

void put(uint8_t* p, unsigned r, unsigned g, unsigned b, unsigned a) {
    p[0] = static_cast<uint8_t>(r);
    p[1] = static_cast<uint8_t>(g);
    p[2] = static_cast<uint8_t>(b);
    p[3] = static_cast<uint8_t>(a);
}
void rgb565(uint8_t* p, uint16_t v) { put(p, c5(v >> 11), c6((v >> 5) & 63), c5(v & 31), 255); }
void rgb5a3(uint8_t* p, uint16_t v) {
    if (v & 0x8000) put(p, c5((v >> 10) & 31), c5((v >> 5) & 31), c5(v & 31), 255);
    else put(p, c4((v >> 8) & 15), c4((v >> 4) & 15), c4(v & 15), c3((v >> 12) & 7));
}
void ia8(uint8_t* p, uint8_t a, uint8_t i) { put(p, i, i, i, a); }
void palette(uint8_t* p, const uint8_t* tlut, unsigned index, unsigned format) {
    const uint8_t* e = tlut + 2 * index;
    const uint16_t v = static_cast<uint16_t>((e[0] << 8) | e[1]);
    switch (format) {
        case 0: ia8(p, e[0], e[1]); break;
        case 1: rgb565(p, v); break;
        default: rgb5a3(p, v); break;
    }
}

struct Layout {
    unsigned bw, bh, block;  // tile size in pixels, bytes per tile
};
Layout layout(unsigned format) {
    switch (format) {
        case 0: case 8: case 14: return {8, 8, 32};  // I4, C4, CMPR
        case 1: case 2: case 9: return {8, 4, 32};   // I8, IA4, C8
        case 6: return {4, 4, 64};                   // RGBA8
        default: return {4, 4, 32};                  // IA8, RGB565, RGB5A3, C14X2
    }
}

}  // namespace

uint32_t texture_bytes(unsigned format, uint32_t w, uint32_t h) {
    const Layout l = layout(format);  // (tiles of 4 or 8: shifts, not divisions, for every mip level of every lookup)
    const unsigned sx = l.bw == 8 ? 3 : 2, sy = l.bh == 8 ? 3 : 2;
    return ((w + l.bw - 1) >> sx) * ((h + l.bh - 1) >> sy) * l.block;
}

void decode_texture(unsigned format, const uint8_t* src, uint32_t w, uint32_t h, const uint8_t* tlut, unsigned tf,
                    uint8_t* out) {
    const Layout l = layout(format);
    const uint32_t tiles_x = (w + l.bw - 1) / l.bw, tiles_y = (h + l.bh - 1) / l.bh;
    const auto px = [&](uint32_t x, uint32_t y) -> uint8_t* {
        static uint8_t sink[4];
        return (x < w && y < h) ? out + (size_t(y) * w + x) * 4 : sink;
    };
    for (uint32_t ty = 0; ty < tiles_y; ++ty)
        for (uint32_t tx = 0; tx < tiles_x; ++tx, src += l.block) {
            const uint32_t x0 = tx * l.bw, y0 = ty * l.bh;
            switch (format) {
                case 0:  // I4
                    for (unsigned i = 0; i < 64; ++i) {
                        const unsigned v = (src[i / 2] >> ((i & 1) ? 0 : 4)) & 15;
                        put(px(x0 + i % 8, y0 + i / 8), c4(v), c4(v), c4(v), c4(v));
                    }
                    break;
                case 1:  // I8
                    for (unsigned i = 0; i < 32; ++i) put(px(x0 + i % 8, y0 + i / 8), src[i], src[i], src[i], src[i]);
                    break;
                case 2:  // IA4: alpha in the high nibble
                    for (unsigned i = 0; i < 32; ++i) {
                        const uint8_t a = c4(src[i] >> 4), v = c4(src[i] & 15);
                        put(px(x0 + i % 8, y0 + i / 8), v, v, v, a);
                    }
                    break;
                case 3:  // IA8: alpha, then intensity
                    for (unsigned i = 0; i < 16; ++i) ia8(px(x0 + i % 4, y0 + i / 4), src[2 * i], src[2 * i + 1]);
                    break;
                case 4:  // RGB565
                    for (unsigned i = 0; i < 16; ++i) rgb565(px(x0 + i % 4, y0 + i / 4), uint16_t((src[2 * i] << 8) | src[2 * i + 1]));
                    break;
                case 5:  // RGB5A3
                    for (unsigned i = 0; i < 16; ++i) rgb5a3(px(x0 + i % 4, y0 + i / 4), uint16_t((src[2 * i] << 8) | src[2 * i + 1]));
                    break;
                case 6:  // RGBA8: AR pairs, then GB pairs
                    for (unsigned i = 0; i < 16; ++i)
                        put(px(x0 + i % 4, y0 + i / 4), src[2 * i + 1], src[32 + 2 * i], src[32 + 2 * i + 1], src[2 * i]);
                    break;
                case 8:  // C4
                    for (unsigned i = 0; i < 64; ++i) palette(px(x0 + i % 8, y0 + i / 8), tlut, (src[i / 2] >> ((i & 1) ? 0 : 4)) & 15, tf);
                    break;
                case 9:  // C8
                    for (unsigned i = 0; i < 32; ++i) palette(px(x0 + i % 8, y0 + i / 8), tlut, src[i], tf);
                    break;
                case 10:  // C14X2
                    for (unsigned i = 0; i < 16; ++i) palette(px(x0 + i % 4, y0 + i / 4), tlut, ((src[2 * i] << 8) | src[2 * i + 1]) & 0x3FFF, tf);
                    break;
                case 14:  // CMPR: four 4x4 blocks, in reading order
                    for (unsigned b = 0; b < 4; ++b) {
                        const uint8_t* s = src + 8 * b;
                        const unsigned v1 = (s[0] << 8) | s[1], v2 = (s[2] << 8) | s[3];
                        int c[4][4];
                        const auto ex = [](unsigned v, int* o) { o[0] = c5(v >> 11); o[1] = c6((v >> 5) & 63); o[2] = c5(v & 31); o[3] = 255; };
                        ex(v1, c[0]);
                        ex(v2, c[1]);
                        for (int k = 0; k < 3; ++k) {
                            if (v1 > v2) {  // 3/8 and 5/8, as the console blends
                                c[2][k] = (c[1][k] * 3 + c[0][k] * 5) >> 3;
                                c[3][k] = (c[0][k] * 3 + c[1][k] * 5) >> 3;
                            } else {
                                c[2][k] = c[3][k] = (c[0][k] + c[1][k]) / 2;
                            }
                        }
                        c[2][3] = 255;
                        c[3][3] = v1 > v2 ? 255 : 0;  // the average, transparent: not black
                        const uint32_t bx = x0 + (b & 1) * 4, by = y0 + (b >> 1) * 4;
                        for (unsigned y = 0; y < 4; ++y)
                            for (unsigned x = 0; x < 4; ++x) {
                                const int* k = c[(s[4 + y] >> (6 - 2 * x)) & 3];
                                put(px(bx + x, by + y), k[0], k[1], k[2], k[3]);
                            }
                    }
                    break;
                default: rt::fatal(nullptr, "texture format %u: not a GX texture format", format);
            }
        }
}

// ---- texture memory watched for writes (texture.hpp's PageWatch)
//
// The fault handler finds the watch a faulting address is in among those started (a fixed table,
// read without locks: a handler may not allocate or block). For a write to a protected page it
// marks the page written, then makes it writable, both under the watch's spin lock, and the write
// is retried. Marking first means no write can land unseen: a write that doesn't fault comes after
// the mark. protect() takes the same lock, so a page is never protected between the two steps.
// The whole run of pages one protect() call protected (a texture) goes with its first fault, each
// page marked: a texture the CPU rewrites (a movie's frame, 140 pages) takes one fault, not one a
// page, and is made again as it would be for any one of them.
namespace {
constexpr unsigned kWatches = 4;
std::atomic<PageWatch*> g_watches[kWatches];

bool os_protect(uint8_t* p, size_t bytes, bool writable) {
#if defined(_WIN32)
    DWORD old;
    return VirtualProtect(p, bytes, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
#else
    return mprotect(p, bytes, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
#endif
}

bool fault_ours(const void* address) {
    for (auto& w : g_watches)
        if (PageWatch* p = w.load(std::memory_order_acquire); p && p->fault(address)) return true;
    return false;
}

#if defined(_WIN32)
LONG CALLBACK on_access_violation(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 && r->ExceptionInformation[0] == 1 &&
        fault_ours(reinterpret_cast<const void*>(r->ExceptionInformation[1])))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;  // (report.cpp's crash report, in the end)
}
#else
struct sigaction g_old_segv, g_old_bus;
void on_fault(int sig, siginfo_t* info, void* context) {
    if (info && fault_ours(info->si_addr)) return;
    // Not ours: whatever handled it before (report.cpp's crash report), or the default.
    const struct sigaction& old = sig == SIGBUS ? g_old_bus : g_old_segv;
    if ((old.sa_flags & SA_SIGINFO) && old.sa_sigaction) return old.sa_sigaction(sig, info, context);
    if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) return old.sa_handler(sig);
    signal(sig, SIG_DFL);  // (returning runs the access again, which now ends the program)
}
#endif

bool install_handler() {
    static const bool installed = [] {
#if defined(_WIN32)
        return AddVectoredExceptionHandler(1, on_access_violation) != nullptr;
#else
        struct sigaction sa;
        std::memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        return sigaction(SIGSEGV, &sa, &g_old_segv) == 0 && sigaction(SIGBUS, &sa, &g_old_bus) == 0;
#endif
    }();
    return installed;
}

constexpr bool kSanitized =
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
    true;
#else
    false;
#endif
#else
    false;
#endif

// One page of its own, protected and written: whether the handler sees it and lets the write on.
bool self_test() {
    const size_t page = PageWatch::page_size();
#if defined(_WIN32)
    auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    void* m = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    auto* p = m == MAP_FAILED ? nullptr : static_cast<uint8_t*>(m);
#endif
    if (!p) return false;
    bool ok = false;
    {
        PageWatch w;
        if (w.start(p, page)) {
            const uint64_t mark = w.protect(p, page);
            *reinterpret_cast<volatile uint8_t*>(p + 7) = 0x5A;
            ok = w.written_since(p, page, mark) && w.faults() == 1 && p[7] == 0x5A;
            w.stop();
        }
    }
#if defined(_WIN32)
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, page);
#endif
    return ok;
}
}  // namespace

size_t PageWatch::page_size() {
    static const size_t size = [] {
#if defined(_WIN32)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return size_t(si.dwPageSize);
#else
        return size_t(sysconf(_SC_PAGESIZE));
#endif
    }();
    return size;
}

bool PageWatch::start(uint8_t* base, size_t bytes) {
    const size_t page = page_size();
    if (on() || kSanitized || !base || page == 0 || bytes == 0 || reinterpret_cast<uintptr_t>(base) % page || bytes % page) return false;
    if (!install_handler()) return false;
    pages_ = bytes / page, page_ = page;
    written_ = std::make_unique<std::atomic<uint64_t>[]>(pages_);
    protected_ = std::make_unique<std::atomic<uint8_t>[]>(pages_);
    run_ = std::make_unique<Run[]>(pages_);
    for (size_t i = 0; i < pages_; ++i) written_[i].store(0), protected_[i].store(0), run_[i] = {uint32_t(i), uint32_t(i)};
    for (auto& w : g_watches) {
        PageWatch* none = nullptr;
        if (w.compare_exchange_strong(none, this)) {
            base_ = base;
            return true;
        }
    }
    return false;  // (all in use)
}

void PageWatch::stop() {
    if (!on()) return;
    while (lock_.test_and_set(std::memory_order_acquire)) {}
    os_protect(base_, pages_ * page_, true);
    for (size_t i = 0; i < pages_; ++i) protected_[i].store(0, std::memory_order_relaxed);
    lock_.clear(std::memory_order_release);
    for (auto& w : g_watches) {
        PageWatch* me = this;
        w.compare_exchange_strong(me, nullptr);
    }
    base_ = nullptr;
}

uint64_t PageWatch::protect(const uint8_t* p, size_t bytes) {
    const size_t first = size_t(p - base_) / page_, last = (size_t(p - base_) + std::max<size_t>(bytes, 1) - 1) / page_;
    while (lock_.test_and_set(std::memory_order_acquire)) {}
    const uint64_t mark = ticks_.load(std::memory_order_relaxed);
    for (size_t i = first; i <= last && i < pages_;) {  // (runs of pages not yet protected, a call each)
        if (protected_[i].load(std::memory_order_relaxed)) {
            ++i;
            continue;
        }
        size_t end = i;
        const Run run{uint32_t(first), uint32_t(std::min(last, pages_ - 1))};
        while (end <= last && end < pages_ && !protected_[end].load(std::memory_order_relaxed))
            protected_[end].store(1, std::memory_order_relaxed), run_[end++] = run;
        if (!os_protect(base_ + i * page_, (end - i) * page_, false))
            rt::fatal(nullptr, "the texture cache can't write-protect guest memory (pages %zu-%zu): BILLY_TEXTURE_WATCH=0 hashes instead", i, end - 1);
        i = end;
    }
    lock_.clear(std::memory_order_release);
    return mark;
}

bool PageWatch::written_since(const uint8_t* p, size_t bytes, uint64_t mark) const {
    const size_t first = size_t(p - base_) / page_, last = (size_t(p - base_) + std::max<size_t>(bytes, 1) - 1) / page_;
    for (size_t i = first; i <= last && i < pages_; ++i)
        if (written_[i].load(std::memory_order_acquire) > mark) return true;
    return false;
}

bool PageWatch::fault(const void* address) {
    const auto* a = static_cast<const uint8_t*>(address);
    uint8_t* base = base_;
    if (!base || a < base || a >= base + pages_ * page_) return false;
    const size_t i = size_t(a - base) / page_;
    while (lock_.test_and_set(std::memory_order_acquire)) {}
    if (protected_[i].load(std::memory_order_relaxed)) {
        // Marked first, then writable (see above): the page's run, each page of it still protected.
        const Run run = run_[i];
        const uint64_t tick = ticks_.fetch_add(1, std::memory_order_relaxed) + 1;
        for (size_t k = run.first; k <= run.last; ++k)
            if (protected_[k].load(std::memory_order_relaxed)) written_[k].store(tick, std::memory_order_release);
        faults_.fetch_add(1, std::memory_order_relaxed);
        for (size_t k = run.first; k <= run.last; ++k) protected_[k].store(0, std::memory_order_relaxed);
        if (!os_protect(base + run.first * page_, (run.last - run.first + 1) * page_, true)) {
            lock_.clear(std::memory_order_release);
            return false;  // (the crash report then says where)
        }
    }
    lock_.clear(std::memory_order_release);
    return true;  // (made writable here, or by another thread's fault just before: the write goes on)
}

namespace {
// The texture cache's watch over MEM1, started at its first use (BILLY_TEXTURE_WATCH=0: never).
PageWatch g_watch;
bool watching() {
    static const bool on = [] {
        const char* e = std::getenv("BILLY_TEXTURE_WATCH");
        if (e && *e == '0') return false;
        if (!self_test()) {
            rt::log("textures: write protection can't be used here; textures are hashed again after each cache invalidation");
            return false;
        }
        if (!g_watch.start(rt::guest_ptr(0x80000000u), kMem1Size)) {
            rt::log("textures: guest memory can't be watched for writes; textures are hashed again after each cache invalidation");
            return false;
        }
        return true;
    }();
    return on;
}
}  // namespace

uint64_t texture_watch_faults() { return g_watch.faults(); }

namespace {

// Whether texture data changed: four independent lanes of 8 bytes, so the
// multiplies overlap (about 3x a single chain); every single-bit change
// changes the result.
uint64_t hash_bytes(const uint8_t* p, size_t n) {
    constexpr uint64_t k = 0x9E3779B97F4A7C15ull, m = 0xFF51AFD7ED558CCDull;
    uint64_t a = k ^ n, b = ~k, c = k * 3, d = n;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        std::memcpy(v, p + i, 32);
        a = (a ^ v[0]) * m;
        a ^= a >> 32;
        b = (b ^ v[1]) * m;
        b ^= b >> 32;
        c = (c ^ v[2]) * m;
        c ^= c >> 32;
        d = (d ^ v[3]) * m;
        d ^= d >> 32;
    }
    uint64_t h = a ^ (b * 31) ^ (c * 131) ^ (d * 1031);
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    h ^= h >> 33;
    h *= m;
    h ^= h >> 33;
    return h;
}

// Texture data hashed, by address and length. Watching (PageWatch), a hash
// holds until a page under the data is written. Else it holds until the GPU's
// texture cache is invalidated (BP 0x66) or the frame ends: the GPU keeps what
// it fetched until told to drop it, so a game that changes a texture in memory
// invalidates before drawing with it again, and until then the data the GPU
// would use is the data hashed.
struct Hashed {
    uint64_t hash, mark;  // mark: the watch's, when it was hashed
    uint64_t frame;       // last used (watching: kept ten seconds unused)
};
std::unordered_map<uint64_t, Hashed> g_hashed;
uint64_t g_hash_frame = 0;
uint64_t hash_texture(uint32_t address, const uint8_t* src, uint32_t bytes) {
    const uint64_t key = uint64_t(address) << 32 | bytes;
    const bool watch = watching();
    if (const auto it = g_hashed.find(key); it != g_hashed.end() && (!watch || !g_watch.written_since(src, bytes, it->second.mark))) {
        it->second.frame = g_hash_frame;
        return it->second.hash;
    }
    const uint64_t mark = watch ? g_watch.protect(src, bytes) : 0;  // (before reading: a write from now on is seen)
    recorder_stats().hashed_bytes.fetch_add(bytes, std::memory_order_relaxed);
    const uint64_t h = hash_bytes(src, bytes);
    g_hashed[key] = {h, mark, g_hash_frame};
    return h;
}

// `map`: the texture map it is for (0-7), for the report; 8: a palette load's source; 9: an EFB copy's destination.
const uint8_t* guest(uint32_t phys, uint32_t size, unsigned map) {
    const uint32_t a = phys & 0x03FFFFFFu;
    if (in_memory(a, size)) [[likely]] return rt::guest_ptr(0x80000000u | a);
    const uint32_t reg = map < 8 ? (map < 4 ? 0x94u : 0xB4u) + map % 4 : map == 8 ? 0x64u : 0x4Bu;
    char from[96] = "unknown";
    if (g_bp_source) g_bp_source(reg, from, sizeof from);
    rt::fatal(static_cast<rt::Cpu*>(g_decoding_cpu), "%s %u: %u bytes at %08X are outside MEM1 (BP %02X, written from %s)",
              map < 8 ? "texture map" : map == 8 ? "the palette load" : "the memory under an EFB copy", map < 8 ? map : 0u, size, phys, reg, from);
}

using Key = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t>;  // address, format, w, h, levels, palette
struct Entry {
    int32_t id;
    uint64_t hash;
    uint64_t used;
};
std::map<Key, Entry> g_cache;
struct CopyEntry {
    int32_t id;
    uint32_t width, height;
    uint32_t bits;  // a texel's, in memory (copy_bits)
    uint64_t ram;  // a hash of the memory under it when it was made
    uint64_t used;
};
std::map<uint32_t, CopyEntry> g_copies;

// The answers given since what texture_for reads may last have changed (a cache invalidation, BP
// 0x66; a palette load; an EFB copy; a new frame: each a new epoch), by the map's registers, which
// are all the answer depends on besides: a frame's draws use a few dozen textures, each many times,
// and moving between them (a stage's frame: 300 lookups, a quarter of them new) shouldn't cost a
// lookup in the cache. A table of 256, by a hash of the registers; an entry of an older epoch is empty.
struct Memo {
    uint32_t regs[5];  // mode0, mode1, image0, image3, tlut
    int32_t id;
    uint32_t w, h;
    uint64_t epoch;
};
Memo g_memo[256];
uint64_t g_epoch = 1;  // textures_epoch (the table's zeroed entries are of epoch 0)
void forget_memo() { ++g_epoch; }
int32_t g_next_id = 1;
uint64_t g_frame = 0;

// The bits a texel a copy of format `format` (Copy::format) writes to memory: R4 4; R8, RA4,
// A8, I8, G8, B8 8; RA8, RGB565, RGB5A3, RG8, GB8 16; RGBA8 32. 0: none known.
uint32_t copy_bits(uint32_t format) {
    switch (format & 0xFF) {
        case 0: return 4;
        case 1: case 2: case 7: case 8: case 9: case 10: return 8;
        case 3: case 4: case 5: case 11: case 12: return 16;
        case 6: return 32;
        default: return 0;
    }
}
// A texture format's bits a texel.
uint32_t texture_bits(unsigned format) { return texture_bytes(format, 8, 8) / 8; }

uint64_t ram_hash(uint32_t address, uint32_t w, uint32_t h) {
    const uint32_t n = std::min<uint32_t>(texture_bytes(6, w, h), 4096);  // its first 4 KB says enough
    return hash_bytes(guest(address, n, 9), n);
}

}  // namespace

static int32_t texture_lookup(const uint32_t* bp, unsigned map, Frame& frame, uint32_t& w, uint32_t& h, uint32_t mode0,
                              uint32_t mode1, uint32_t image0, uint32_t image3, uint32_t tlut);

void load_tlut(uint32_t source, uint32_t tmem_address, uint32_t bytes) {
    if (tmem_address + bytes > sizeof g_tmem) rt::fatal(nullptr, "a palette load runs past TMEM (%u bytes at %X)", bytes, tmem_address);
    std::memcpy(g_tmem + tmem_address, guest(source, bytes, 8), bytes);
    forget_memo();
    if (g_dff_use) [[unlikely]] dff_use_memory(source, bytes);
}

int32_t texture_for(const uint32_t* bp, unsigned map, Frame& frame, uint32_t& w, uint32_t& h) {
    const unsigned set = map / 4, i = map % 4;
    const uint32_t mode0 = bp[(set ? 0xA0 : 0x80) + i], mode1 = bp[(set ? 0xA4 : 0x84) + i];
    const uint32_t image0 = bp[(set ? 0xA8 : 0x88) + i], image3 = bp[(set ? 0xB4 : 0x94) + i];
    const uint32_t tlut = bp[(set ? 0xB8 : 0x98) + i];
    const uint32_t regs[5] = {mode0, mode1, image0, image3, tlut};
    uint64_t k = 0;
    for (uint32_t v : regs) k = (k ^ v) * 0x9E3779B97F4A7C15ull;
    Memo& memo = g_memo[k >> 56];
    if (memo.epoch == g_epoch && std::memcmp(memo.regs, regs, sizeof regs) == 0) {
        w = memo.w, h = memo.h;
        return memo.id;
    }
    const int32_t id = texture_lookup(bp, map, frame, w, h, mode0, mode1, image0, image3, tlut);
    std::memcpy(memo.regs, regs, sizeof regs);
    memo.id = id, memo.w = w, memo.h = h, memo.epoch = g_epoch;
    return id;
}

static int32_t texture_lookup(const uint32_t*, unsigned map, Frame& frame, uint32_t& w, uint32_t& h, uint32_t mode0, uint32_t mode1,
                       uint32_t image0, uint32_t image3, uint32_t tlut) {
    const uint32_t address = bp_address(image3);
    w = (image0 & 0x3FF) + 1;
    h = ((image0 >> 10) & 0x3FF) + 1;
    const unsigned format = (image0 >> 20) & 15;
    if (address == 0) return -1;

    if (auto c = g_copies.find(address); c != g_copies.end()) {  // an EFB copy, if memory still holds what it did
        // Of the same depth too: memory the game reused (a heap's) for a texture of its own
        // (a glyph sheet the CPU draws into) may hash as it did under a copy of the same size.
        if (c->second.width == w && c->second.height == h && c->second.bits == texture_bits(format) &&
            c->second.ram == ram_hash(address, w, h)) {
            c->second.used = g_frame;
            return c->second.id;
        }
    }
    // Mip levels: as many as the sampler can reach.
    uint32_t levels = 1;
    if (((mode0 >> 5) & 3) != 0) {
        const uint32_t max_lod = (mode1 >> 8) & 0xFF;
        levels = std::min<uint32_t>(max_lod / 16 + 1, std::bit_width(std::max(w, h)));
    }
    uint32_t bytes = 0;
    for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2))
        bytes += texture_bytes(format, lw, lh);
    const uint8_t* src = guest(address, bytes, map);
    if (g_dff_use) [[unlikely]] dff_use_memory(address, bytes);
    const uint8_t* palette = nullptr;
    uint64_t palette_hash = 0;
    const unsigned tf = (tlut >> 10) & 3;
    if (format >= 8 && format <= 10) {
        palette = g_tmem + ((tlut & 0x3FF) << 9);
        const uint32_t entries = format == 8 ? 16 : format == 9 ? 256 : 16384;
        if ((tlut & 0x3FF) * 512u + entries * 2 > sizeof g_tmem) rt::fatal(nullptr, "a palette runs past TMEM");
        static bool said = false;  // (format 3 isn't one of GX's: decoded as RGB5A3, as 2)
        if (tf == 3 && !said) said = true, rt::log("textures: a palette in format 3, not one of GX's (IA8, RGB565, RGB5A3): read as RGB5A3");
        palette_hash = hash_bytes(palette, entries * 2) ^ tf;
    }
    RecorderStats& st = recorder_stats();
    st.texture_lookups.fetch_add(1, std::memory_order_relaxed);
    const uint64_t h0 = now_ns();
    const uint64_t hash = hash_texture(address, src, bytes);
    st.hash_ns.fetch_add(now_ns() - h0, std::memory_order_relaxed);
    const Key key{address, format, w, h, levels, palette_hash};
    auto it = g_cache.find(key);
    if (it != g_cache.end() && it->second.hash == hash) {
        it->second.used = g_frame;
        return it->second.id;
    }
    Texture t;
    t.id = g_next_id++;
    t.width = w;
    t.height = h;
    t.levels = levels;
    size_t total = 0;
    for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2)) total += size_t(lw) * lh * 4;
    t.rgba.resize(total);
    const uint64_t d0 = now_ns();
    size_t at = 0;
    for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2)) {
        decode_texture(format, src, lw, lh, palette, tf, t.rgba.data() + at);
        src += texture_bytes(format, lw, lh);
        at += size_t(lw) * lh * 4;
    }
    st.decode_ns.fetch_add(now_ns() - d0, std::memory_order_relaxed);
    st.textures_decoded.fetch_add(1, std::memory_order_relaxed);
    st.texture_bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (it != g_cache.end()) frame.released.push_back(it->second.id);
    g_cache[key] = {t.id, hash, g_frame};
    frame.textures.push_back(std::move(t));
    return g_cache[key].id;
}

int32_t texture_from_copy(uint32_t address, uint32_t w, uint32_t h, uint32_t format, Frame& frame) {
    forget_memo();
    auto& e = g_copies[address & 0x03FFFFFFu];
    if (e.id) frame.released.push_back(e.id);
    e = {g_next_id++, w, h, copy_bits(format), ram_hash(address, w, h), g_frame};
    return e.id;
}

uint64_t textures_epoch() { return g_epoch; }
void textures_invalidated() {
    if (!watching()) g_hashed.clear();  // (watching: a hash holds until its pages are written)
    forget_memo();
}

// ---- copies the CPU reads (texture.hpp)
namespace {
constexpr uint32_t cpu_key(uint32_t dest) { return dest & 0x01FFFFFFu; }
struct CpuCopy {
    uint32_t dest;
    uint64_t ticket;
    const uint8_t* rgba;
    uint32_t width, height;
};
// Never destroyed: the guest's threads may wait on them as static destructors run.
std::mutex& g_cpu_lock = *new std::mutex;
std::condition_variable& g_cpu_cv = *new std::condition_variable;
std::unordered_map<uint32_t, uint32_t> g_cpu_outstanding;  // by destination: handed to the renderer, not yet in memory
std::deque<CpuCopy> g_cpu_submitted;                       // in the order submitted
TicketWait g_ticket_wait = nullptr;
void* g_ticket_context = nullptr;
uint64_t g_cpu_waits = 0, g_cpu_wait_ns = 0;

// As the console writes a copy in RGBA8's layout (Z24X8's too: X, Z high | Z middle, low):
// a 4x4 tile, alpha and red of each pixel, then green and blue. (Under g_cpu_lock.)
void write_tile(const CpuCopy& c) {
    uint8_t* tile = rt::guest_ptr(0x80000000u | cpu_key(c.dest));
    for (uint32_t y = 0; c.rgba && y < c.height; ++y)  // (null: one the renderer couldn't read back)
        for (uint32_t x = 0; x < c.width; ++x) {
            const uint32_t i = y * 4 + x;
            const uint8_t* px = c.rgba + 4 * i;
            tile[2 * i] = px[3], tile[2 * i + 1] = px[0];
            tile[32 + 2 * i] = px[1], tile[32 + 2 * i + 1] = px[2];
        }
    if (auto it = g_cpu_outstanding.find(cpu_key(c.dest)); it != g_cpu_outstanding.end() && --it->second == 0) g_cpu_outstanding.erase(it);
}
void reach(uint64_t ticket) {  // (under g_cpu_lock)
    const size_t before = g_cpu_submitted.size();
    std::erase_if(g_cpu_submitted, [&](const CpuCopy& c) {  // (in order: a destination's copies are written oldest first)
        if (c.ticket > ticket) return false;
        write_tile(c);
        return true;
    });
    if (g_cpu_submitted.size() != before) g_cpu_cv.notify_all();
}
}  // namespace

void cpu_copies_queued(const Frame& frame) {
    std::lock_guard l(g_cpu_lock);
    for (const Copy& c : frame.copies)
        if (c.to_memory && !c.to_xfb) ++g_cpu_outstanding[cpu_key(c.dest)];
}
void cpu_copy_submitted(uint32_t dest, uint64_t ticket, const uint8_t* rgba, uint32_t width, uint32_t height) {
    std::lock_guard l(g_cpu_lock);
    g_cpu_submitted.push_back({dest, ticket, rgba, width, height});
    g_cpu_cv.notify_all();
}
void cpu_copies_reached(uint64_t ticket) {
    std::lock_guard l(g_cpu_lock);
    reach(ticket);
}
void set_ticket_wait(TicketWait wait, void* context) {
    std::lock_guard l(g_cpu_lock);
    g_ticket_wait = wait, g_ticket_context = context;
    if (!wait) {  // the renderer is gone: what it never drew won't come
        g_cpu_submitted.clear();
        g_cpu_outstanding.clear();
        g_cpu_cv.notify_all();
    }
}
bool await_cpu_copy(uint32_t dest) {
    std::unique_lock l(g_cpu_lock);
    const uint32_t key = cpu_key(dest);
    if (!g_cpu_outstanding.contains(key)) return true;
    const uint64_t t0 = now_ns(), deadline = t0 + 250'000'000ull;
    bool ok = true;
    while (g_cpu_outstanding.contains(key)) {
        const uint64_t now = now_ns();
        if (now >= deadline || !g_ticket_wait) {
            ok = false;
            break;
        }
        uint64_t ticket = 0;
        for (const CpuCopy& c : g_cpu_submitted)
            if (cpu_key(c.dest) == key) {
                ticket = c.ticket;
                break;
            }
        if (!ticket) {  // the renderer hasn't reached it yet
            g_cpu_cv.wait_for(l, std::chrono::nanoseconds(deadline - now));
            continue;
        }
        const TicketWait wait = g_ticket_wait;
        void* context = g_ticket_context;
        l.unlock();
        const bool passed = wait(context, ticket, deadline - now);
        l.lock();
        if (passed) reach(ticket);
    }
    ++g_cpu_waits, g_cpu_wait_ns += now_ns() - t0;
    if (!ok) {
        static unsigned said = 0;
        if (++said <= 5) rt::log("render: a copy the CPU reads (to %08X) wasn't drawn within 250 ms: the game reads what memory held", dest);
    }
    return ok;
}
void cpu_copy_waits(uint64_t& waits, uint64_t& ns) {
    std::lock_guard l(g_cpu_lock);
    waits = g_cpu_waits, ns = g_cpu_wait_ns;
}

// ---- the EFB's depth as the CPU peeks it (texture.hpp)
//
// A frame or two stale, on purpose: the console's game reads the Z the GPU has just drawn (it
// waits on a draw sync token first), but waiting here for the renderer to reach that point
// would stall the game's thread on the drawing thread and the GPU each frame. The flare test
// this serves can't show the difference.
namespace {
std::mutex& g_z_lock = *new std::mutex;  // (never destroyed, as g_cpu_lock)
const uint8_t* g_z = nullptr;            // the frame kept (texture.hpp's z_kept)
std::atomic<uint64_t> g_last_peek_ns{0};
constexpr uint64_t kPeeksWanted = 2'000'000'000ull;  // keep depth for two seconds after a peek
}  // namespace

bool peek_z(uint32_t x, uint32_t y, uint32_t& z) {
    g_last_peek_ns.store(now_ns(), std::memory_order_relaxed);
    if (x >= kEfbZWidth || y >= kEfbZHeight) return false;
    std::lock_guard l(g_z_lock);
    if (!g_z) return false;
    const uint8_t* p = g_z + (size_t(y) * kEfbZWidth + x) * 4;
    z = uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2];
    return true;
}
bool z_peeks_wanted() {
    const uint64_t last = g_last_peek_ns.load(std::memory_order_relaxed);
    return last != 0 && now_ns() - last < kPeeksWanted;
}
void z_kept(const uint8_t* rgba) {
    std::lock_guard l(g_z_lock);
    g_z = rgba;
}

void textures_end_frame(Frame& frame) {
    ++g_frame;
    if (!watching()) g_hashed.clear();
    else std::erase_if(g_hashed, [](const auto& e) { return g_hash_frame - e.second.frame > 600; });
    ++g_hash_frame;
    forget_memo();
    constexpr uint64_t kKeep = 600;  // ten seconds unused
    for (auto it = g_cache.begin(); it != g_cache.end();)
        if (g_frame - it->second.used > kKeep) {
            frame.released.push_back(it->second.id);
            it = g_cache.erase(it);
        } else {
            ++it;
        }
    for (auto it = g_copies.begin(); it != g_copies.end();)
        if (g_frame - it->second.used > kKeep) {
            frame.released.push_back(it->second.id);
            it = g_copies.erase(it);
        } else {
            ++it;
        }
}

}  // namespace billy::gx
