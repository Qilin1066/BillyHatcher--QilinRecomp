// The guest machine: memory, dispatcher, replacement registry, fatal errors.
// Runtime code: no std::format (macOS 10.15, see CMakeLists.txt).
#include "qilin/rt/system.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/writes_under_way.hpp"
#include "guest_clock.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "qilin/rt/memory.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(__ANDROID__)
#include <android/log.h>
#endif
#if defined(__APPLE__)
#include <pthread.h>  // pthread_main_np
#endif

namespace qilin::rt {
namespace {

std::atomic<std::FILE*> g_log_file{nullptr};
std::atomic<void (*)(const char*)> g_show_fatal{nullptr};  // on_fatal
std::atomic<void (*)()> g_finish_fatal{nullptr};  // on_fatal_exit
thread_local Cpu* tl_cpu = nullptr;
thread_local const char* tl_role = nullptr;  // set_thread_role
std::string g_log_path;
std::atomic<const char*> g_build{nullptr};  // set_build: g_build_text, once written
char g_build_text[256];
// The log file stops taking ordinary lines at 64 MiB (said there once), so that a message repeated
// without end can't fill the disk; a fatal error or a crash is still written (tl_last_words).
constexpr uint64_t kLogMost = uint64_t{64} << 20;
std::atomic<uint64_t> g_log_bytes{0};
thread_local bool tl_last_words = false;

// The log's two outlets, each written by a thread of its own (Sink). A line was written and flushed
// to stderr and to the log file by the thread that said it: the main thread's five-second report,
// the GPU thread's and the game's own lines all waited for the console, which is slow to take text
// (the Play .bat files' window), and stopped dead while a selection was being made in it (Windows'
// QuickEdit holds every write until it ends). Now a line is queued and the caller goes on.
// A console that stops taking text drops lines past 1 MiB queued (the log file has them, and the
// console is told how many); a log file falling 8 MiB behind holds the callers back, so the file
// stays whole. A fatal error's and a crash's last words wait for what was queued (a second for
// each outlet at most), then are written straight out; flush_log waits likewise before an exit.
// Without a thread to be had, the lines are written by whoever says them, as before.
class Sink {
public:
    Sink(bool is_file, size_t most) : file_(is_file), most_(most) {}

    // False: it couldn't be queued (no thread): the caller writes it.
    bool put(const char* text, size_t length) {
        std::unique_lock l(lock_);
        if (!started_) {
            try {
                std::thread([this] { loop(); }).detach();
            } catch (const std::exception&) {
                return false;  // (asked for again at the next line)
            }
            started_ = true;
        }
        if (pending_.size() + length > most_) {
            if (!file_) {
                ++dropped_;
                return true;
            }
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);  // (a disk that stopped: on, past the limit)
            room_.wait_until(l, until, [&] { return pending_.size() + length <= most_; });
        }
        pending_.append(text, length);
        ++queued_;
        l.unlock();
        work_.notify_one();
        return true;
    }
    // Wait until what was queued before this call is written, up to `most`. Never blocks on the
    // lock for long (a crash's handler may run while a thread holds it): tried, then given up.
    void drain(std::chrono::milliseconds most) {
        const auto until = std::chrono::steady_clock::now() + most;
        uint64_t target = 0;
        for (;;) {
            if (std::unique_lock l(lock_, std::try_to_lock); l.owns_lock()) {
                target = queued_;
                break;
            }
            if (std::chrono::steady_clock::now() >= until) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        while (written_.load(std::memory_order_acquire) < target && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

private:
    void loop() {
        std::string out;
        for (;;) {
            uint64_t upto = 0;
            size_t dropped = 0;
            {
                std::unique_lock l(lock_);
                work_.wait(l, [&] { return !pending_.empty() || dropped_ != 0; });
                out.swap(pending_);
                pending_.clear();
                upto = queued_;
                dropped = std::exchange(dropped_, size_t{0});
            }
            room_.notify_all();
            if (std::FILE* f = file_ ? g_log_file.load(std::memory_order_acquire) : stderr) {
                std::fputs(out.c_str(), f);
                if (dropped) std::fprintf(f, "(%zu lines not shown here while this window wasn't taking text: they are in the log file)\n", dropped);
                std::fflush(f);
            }
            out.clear();
            written_.store(upto, std::memory_order_release);
        }
    }
    const bool file_;
    const size_t most_;
    std::mutex lock_;
    std::condition_variable work_, room_;
    std::string pending_;
    uint64_t queued_ = 0;  // lines queued in all (under lock_)
    size_t dropped_ = 0;   // lines the console was too far behind for (under lock_)
    bool started_ = false;
    std::atomic<uint64_t> written_{0};  // queued_ as of the last write
};
// Never destroyed: their threads are detached and may be writing at exit.
Sink& g_console = *new Sink(false, size_t{1} << 20);
Sink& g_file_sink = *new Sink(true, size_t{8} << 20);
// Ordinary lines queued, or written at once (QILIN_LOG_DIRECT=1).
const bool g_log_direct = [] {
    const char* e = std::getenv("QILIN_LOG_DIRECT");
    return e && *e && *e != '0';
}();
// This thread's last words from here on: what was queued is written first, so they come after it.
void begin_last_words() {
    if (std::exchange(tl_last_words, true)) return;
    g_console.drain(std::chrono::milliseconds(1000));
    g_file_sink.drain(std::chrono::milliseconds(1000));
}

// One line (or more) to stderr and the log file.
void vemit(const char* format, va_list args) {
    char small[1024];
    va_list again;
    va_copy(again, args);
    const int n = std::vsnprintf(small, sizeof small, format, args);
    std::string big;
    const char* text = small;
    if (n >= static_cast<int>(sizeof small)) {
        big.resize(static_cast<size_t>(n) + 1);
        std::vsnprintf(big.data(), big.size(), format, again);
        text = big.c_str();
    }
    va_end(again);
    if (n < 0) text = format;
    const size_t length = std::strlen(text);
    const bool now = tl_last_words || g_log_direct;
    if (!now) {  // (a program that returns from main or calls exit writes what is queued first)
        static const bool at_exit = [] { return std::atexit([] { flush_log(); }) == 0; }();
        (void)at_exit;
    }
    if (now || !g_console.put(text, length)) std::fputs(text, stderr);
#if defined(__ANDROID__)
    // An app's stderr goes nowhere on Android: the log's lines go to logcat as well, so what was
    // said before billy.log opened (or where it can't be written) and a crash's last words can be
    // read (adb logcat). (liblog: the app links it.)
    __android_log_write(tl_last_words ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO, "billy", text);
#endif
    if (std::FILE* f = g_log_file.load(std::memory_order_acquire)) {
        const uint64_t before = g_log_bytes.fetch_add(length, std::memory_order_relaxed);
        const char* const line = before + length <= kLogMost || tl_last_words ? text
                                 : before <= kLogMost
                                     ? "(the log has reached 64 MiB: what follows is only on stderr, but for a fatal error or a crash)\n"
                                     : nullptr;
        if (line && (now || !g_file_sink.put(line, std::strlen(line)))) std::fputs(line, f);
    }
}
void emit(const char* format, ...) QILIN_PRINTF(1, 2);
void emit(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vemit(format, args);
    va_end(args);
}
void flush_all() {
    if (!tl_last_words && !g_log_direct) return;  // (queued lines: their threads flush them)
    std::fflush(stderr);
    if (std::FILE* f = g_log_file.load(std::memory_order_acquire)) std::fflush(f);
}

constexpr uint32_t kMem1 = 0x80000000u, kMem1Size = 24u << 20;
constexpr uint32_t kLockedCache = 0xE0000000u, kLockedCacheSize = 16u << 10;
static_assert(kMem1Size == 0x01800000u && kLockedCache == 0xE0000000u && kLockedCacheSize == 0x4000u,
              "cpu.hpp's plain_memory has the RAM size too, and its fast path takes the locked cache as plain memory");

struct Registered {
    uint32_t address;
    const char* name;
    Replacement fn;
};

constexpr uint64_t kTimeBaseHz = 40'500'000u;
uint64_t initial_time_base() {
    using namespace std::chrono;
    const auto now = std::time(nullptr);
    const auto* local = std::localtime(&now);  // Called only at init, before guest threads.
    if (!local) return 0;
    const auto date = year{local->tm_year + 1900} / (local->tm_mon + 1) / local->tm_mday;
    const auto days_since_2000 = sys_days(date) - sys_days(year{2000}/1/1);
    const auto seconds = duration_cast<std::chrono::seconds>(
        days_since_2000 + hours(local->tm_hour) + minutes(local->tm_min) + std::chrono::seconds(std::min(local->tm_sec, 59)));
    return static_cast<uint64_t>(std::max<int64_t>(seconds.count(), 0)) * kTimeBaseHz;
}

struct State {
    GuestMemory memory;
    const std::chrono::steady_clock::time_point clock_start = std::chrono::steady_clock::now();
    const uint64_t time_base_start = initial_time_base();
    GuestClock clock;
    Program program;
    std::vector<Registered> registered;  // sorted by address
    bool trace = false;  // BILLYHATCHER_TRACE=1: log every call into a replacement
    MmioRead mmio_read = nullptr;
    MmioWrite mmio_write = nullptr;
};
State* g = nullptr;
const FunctionEntry* g_function_table = nullptr;  // g->program.functions' data (call's cached hits: one load fewer)

void vreport(Cpu* c, const char* format, va_list args);

// The uncached mirror of MEM1 is the same memory, and the locked cache is
// 16 KB of memory of its own; hardware registers (the GameCube's, at
// 0xCC000000-0xCC008FFF) and what the CPU reads and writes of the EFB go
// to the MMIO handlers; anything else stops the runtime.
uint8_t* slow_ptr(Cpu& c, uint32_t a, unsigned size) {
    const uint64_t end = uint64_t{a} + size;
    if (a >= 0xC0000000u && end <= 0xC0000000u + kMem1Size)
        return c.mem + (a - 0x40000000u);
    if (a >= kLockedCache && end <= kLockedCache + kLockedCacheSize) return c.mem + a;
    return nullptr;
}
bool is_hardware(uint32_t a) { return a >= 0xCC000000u && a < 0xCC009000u; }
bool is_efb(uint32_t a) { return a - 0xC8000000u < 0x00800000u; }  // the frame being drawn: its colour, then its depth
uint32_t on_read(Cpu& c, uint32_t a, unsigned size) {
    if (const uint8_t* p = slow_ptr(c, a, size))
        return size == 1 ? p[0] : size == 2 ? uint32_t{p[0]} << 8 | p[1] : uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
    if ((is_hardware(a) || is_efb(a)) && g->mmio_read)
        return g->mmio_read(c, a, size);
    fatal(&c, "load of %u bytes from %08X: nothing is there", size, a);
}
void on_write(Cpu& c, uint32_t a, uint32_t v, unsigned size) {
    if (uint8_t* p = slow_ptr(c, a, size)) {
        for (unsigned i = 0; i < size; ++i) p[i] = static_cast<uint8_t>(v >> (8 * (size - 1 - i)));
        return;
    }
    if ((is_hardware(a) || is_efb(a)) && g->mmio_write) return g->mmio_write(c, a, v, size);
    fatal(&c, "store of %u bytes (%08X) to %08X: nothing is there", size, v, a);
}
void on_call(Cpu& c, uint32_t target) { call(c, target); }
void on_trap(Cpu& c, uint32_t pc, const char* why) { fatal(&c, "guest trap at %08X: %s", pc, why); }
// Calls into replaced functions (the SDK's, thousands a frame) go through a direct-mapped cache
// of the registrations in front of the binary search, as indirect calls do (call): an entry is
// the address and the registration's index plus one, in one word; the index is into
// g_replacement_fns, the registrations' functions alone (a few kilobytes, kept warm).
// provide() empties it.
std::atomic<uint64_t> g_replaced_cache[1024];
std::vector<Replacement> g_replacement_fns;  // g->registered's functions, in its order
void on_replaced(Cpu& c, uint32_t f) {
    std::atomic<uint64_t>& slot = g_replaced_cache[(f >> 2) & 1023];
    const uint64_t cached = slot.load(std::memory_order_relaxed);
    if (uint32_t(cached >> 32) == f && uint32_t(cached) != 0) [[likely]] return g_replacement_fns[uint32_t(cached) - 1](c);
    const auto it = std::lower_bound(g->registered.begin(), g->registered.end(), f,
                                     [](const Registered& r, uint32_t a) { return r.address < a; });
    if (it != g->registered.end() && it->address == f) [[likely]] {
        if (g->trace) [[unlikely]]
            emit("trace: %s (r3=%08X r4=%08X) from %08X\n", it->name, c.r[3], c.r[4], c.lr);
        else  // (traced calls stay off the cache: each is logged)
            slot.store(uint64_t{f} << 32 | uint32_t(it - g->registered.begin() + 1), std::memory_order_relaxed);
        it->fn(c);
        return;
    }
    const auto& rep = g->program.replaced;
    const auto e = std::lower_bound(rep.begin(), rep.end(), f, [](const ReplacedEntry& r, uint32_t a) { return r.address < a; });
    if (e != rep.end() && e->address == f && e->dropped)
        fatal(&c, "dropped code was called: %08X (%s), called from %08X", f, e->library, c.lr);
    fatal(&c, "no replacement yet for %08X (%s), called from %08X", f,
          e != rep.end() && e->address == f ? e->library : "?", c.lr);
}

IdleHook g_idle = nullptr;
void on_idle(Cpu& c) {
    if (g_idle) g_idle(c);
}

IdleHook g_poll = nullptr;
void on_poll(Cpu& c) {
    if (g_poll) g_poll(c);
    else g_poll_due.store(false, std::memory_order_relaxed);
}

const CpuHooks kHooks{on_read, on_write, on_call, on_trap, on_replaced, on_idle, on_poll, time_base};

bool in_ram(uint32_t a, uint32_t n) {
    return a >= kMem1 && a - kMem1 + n <= kMem1Size;
}

// The guest's call stack from its back chain: each frame's first word points
// to the caller's frame, whose second word holds the saved LR.
void backtrace(const Cpu& c) {
    emit("  r1=%08X lr=%08X (in %08X) r3=%08X r4=%08X r5=%08X\n", c.r[1], c.lr,
                 function_containing(c.lr), c.r[3], c.r[4], c.r[5]);
    uint32_t sp = c.r[1];
    for (int depth = 0; depth < 48 && in_ram(sp, 8); ++depth) {
        const uint32_t back = peek32(sp);
        if (back == 0xFFFFFFFFu || back == 0 || !in_ram(back, 8) || back <= sp) break;
        const uint32_t lr = peek32(back + 4);
        emit("  #%-2d %08X (in %08X)\n", depth, lr, function_containing(lr));
        sp = back;
    }
}

void vreport(Cpu* c, const char* format, va_list args) {
    std::string line = "billyhatcher: ";
    line += format;
    line += '\n';
    vemit(line.c_str(), args);
    if (c) backtrace(*c);
    flush_all();
}

}  // namespace

void init(const Program& program) {
    if (g) fatal(nullptr, "init called twice");
    g = new State;
    g->program = program;
    g_function_table = g->program.functions.data();
    const char* t = std::getenv("BILLYHATCHER_TRACE");
    g->trace = t && *t && *t != '0';
    if (!g->memory.reserve()) fatal(nullptr, "cannot reserve 4 GB of address space for the guest");
    if (!g->memory.commit(kMem1, kMem1Size) || !g->memory.commit(kLockedCache, kLockedCacheSize))
        fatal(nullptr, "cannot commit the guest's MEM1 and locked cache");
    for (size_t i = 1; i < program.functions.size(); ++i)
        if (program.functions[i - 1].address >= program.functions[i].address) fatal(nullptr, "function table isn't sorted");
}

void provide(std::span<const Provided> replacements) {
    const auto& rep = g->program.replaced;
    for (const Provided& p : replacements) {
        const auto e = std::lower_bound(rep.begin(), rep.end(), p.address,
                                        [](const ReplacedEntry& r, uint32_t a) { return r.address < a; });
        if (e == rep.end() || e->address != p.address)
            fatal(nullptr, "replacement %s at %08X: the plan lifts that function, or it isn't one", p.name, p.address);
        if (e->dropped) fatal(nullptr, "replacement %s at %08X: the plan drops that function", p.name, p.address);
        g->registered.push_back({p.address, p.name, p.fn});
    }
    std::sort(g->registered.begin(), g->registered.end(), [](const Registered& a, const Registered& b) { return a.address < b.address; });
    g_replacement_fns.clear();
    for (const Registered& r : g->registered) g_replacement_fns.push_back(r.fn);
    for (auto& slot : g_replaced_cache) slot.store(0, std::memory_order_relaxed);  // (indices into the list sorted again)
    for (size_t i = 1; i < g->registered.size(); ++i)
        if (g->registered[i - 1].address == g->registered[i].address)
            fatal(nullptr, "%08X is replaced twice (%s, %s)", g->registered[i].address, g->registered[i - 1].name, g->registered[i].name);
}

void set_idle(IdleHook hook) { g_idle = hook; }
void set_poll(IdleHook hook) { g_poll = hook; }
void set_mmio(MmioRead read, MmioWrite write) {
    g->mmio_read = read;
    g->mmio_write = write;
}

// The clock the game's own code keeps (os.cpp's time_base: from the local date, paused while the
// settings menu has the game parked, BILLY_SPEED's rate), where the program sets one: lifted code
// reading the time base (mftb, the decrementer) then reads the same clock as OSGetTime and the
// alarms. Without it the two ran apart: an offset of the start-up's length, the menu's pauses, and
// a different rate under BILLY_SPEED, so code timing itself by both saw time jump or run backwards.
std::atomic<uint64_t (*)()> g_time_base_source{nullptr};
void set_time_base_source(uint64_t (*source)()) { g_time_base_source.store(source, std::memory_order_release); }

uint64_t time_base() {
    if (const auto source = g_time_base_source.load(std::memory_order_acquire)) return source();
    using namespace std::chrono;
    const auto ns = static_cast<uint64_t>(g->clock.read([] {
        return duration_cast<nanoseconds>(steady_clock::now() - g->clock_start).count();
    }));
    // 40.5 MHz = 81 ticks per 2000 ns. Split the quotient to avoid overflow.
    return g->time_base_start + (ns / 2000u) * 81u + (ns % 2000u) * 81u / 2000u;
}

Cpu new_cpu() {
    Cpu c;
    c.mem = g->memory.base();
    c.hooks = &kHooks;
    return c;
}

uint8_t* guest_base() { return g->memory.base(); }

// For a crash report (report.cpp): the guest address a host one is, where it lies in the guest's
// reservation (4 GB and the guard page above it).
bool guest_address_of(const void* host, uint32_t& guest) {
    if (!g || !g->memory.base()) return false;
    const auto at = reinterpret_cast<uintptr_t>(host), base = reinterpret_cast<uintptr_t>(g->memory.base());
    if (at < base || at - base >= (uintptr_t{1} << 32)) return false;
    guest = static_cast<uint32_t>(at - base);
    return true;
}

uint32_t lifted_function_near(const void* host_code) {
    if (!g || !host_code) return 0;
    const auto pc = reinterpret_cast<uintptr_t>(host_code);
    uintptr_t best = 0;
    uint32_t address = 0;
    // (A scan, not a search: the table is sorted by guest address, and the compiler placed the
    // host functions in an order of its own. Once, at a crash.)
    for (const FunctionEntry& e : g->program.functions) {
        const auto fn = reinterpret_cast<uintptr_t>(e.fn);
        if (fn <= pc && fn > best) best = fn, address = e.address;
    }
    // Further than a megabyte from any entry: not lifted code at all (the runtime, a library).
    return best && pc - best < (uintptr_t{1} << 20) ? address : 0;
}

// Indirect calls (virtual functions, callbacks) go through a direct-mapped
// cache of recent targets in front of the binary search over every function:
// one compare for a target called before. An entry is one 64-bit word (the
// address, and the function's index in the table), read and written whole, so
// it's never seen half-updated whichever thread calls.
namespace {
std::atomic<uint64_t> g_call_cache[4096];  // address << 32 | (index + 1); 0: empty
struct CodeAlias {
    uint32_t actual = 0, size = 0, lifted = 0;
};
CodeAlias g_alias;  // (one module at a time: set before its code runs, by the thread linking it)
}  // namespace

void set_code_alias(uint32_t actual, uint32_t size, uint32_t lifted) {
    g_alias = {actual, size, lifted};
    for (auto& slot : g_call_cache) slot.store(0, std::memory_order_relaxed);  // entries for the old placement
}

void call(Cpu& c, uint32_t address) {
    const auto& f = g->program.functions;
    std::atomic<uint64_t>& slot = g_call_cache[(address >> 2) & 4095];
    const uint64_t e = slot.load(std::memory_order_relaxed);
    if (uint32_t(e >> 32) == address && uint32_t(e) != 0) [[likely]] return g_function_table[uint32_t(e) - 1].fn(c);
    const uint32_t lifted = address - g_alias.actual < g_alias.size ? address - g_alias.actual + g_alias.lifted : address;
    const auto it = std::lower_bound(f.begin(), f.end(), lifted, [](const FunctionEntry& x, uint32_t a) { return x.address < a; });
    if (it == f.end() || it->address != lifted) [[unlikely]]
        fatal(&c, "call to %08X, which isn't the start of a function (from %08X)", address, c.lr);
    slot.store(uint64_t{address} << 32 | uint32_t(it - f.begin() + 1), std::memory_order_relaxed);
    it->fn(c);
}

GuestFn wrapped(uint32_t address) {
    const auto& w = g->program.wrapped;
    const auto it = std::lower_bound(w.begin(), w.end(), address, [](const FunctionEntry& x, uint32_t a) { return x.address < a; });
    if (it == w.end() || it->address != address) fatal(nullptr, "%08X isn't a wrapped function: the plan (plan.tsv) has no wrap range for it", address);
    return it->fn;
}

uint32_t function_containing(uint32_t address) {
    if (!g) return 0;
    const auto& f = g->program.functions;
    const auto it = std::upper_bound(f.begin(), f.end(), address, [](uint32_t a, const FunctionEntry& e) { return a < e.address; });
    return it == f.begin() ? 0 : std::prev(it)->address;
}

void flush_log() {
    g_console.drain(std::chrono::milliseconds(2000));
    g_file_sink.drain(std::chrono::milliseconds(2000));
    std::fflush(stderr);
    if (std::FILE* f = g_log_file.load(std::memory_order_acquire)) std::fflush(f);
}

void set_log_file(std::FILE* file) {
    g_file_sink.drain(std::chrono::milliseconds(5000));  // (the old file's lines in it, before it is let go)
    g_log_bytes.store(0, std::memory_order_relaxed);
    g_log_file.store(file, std::memory_order_release);
}
void set_thread_cpu(Cpu* c) { tl_cpu = c; }
Cpu* thread_cpu() { return tl_cpu; }
void set_log_path(const char* path) { g_log_path = path ? path : ""; }
void set_build(const char* text) {
    std::snprintf(g_build_text, sizeof g_build_text, "%s (%s)", text, platform());
    g_build.store(g_build_text, std::memory_order_release);
}
const char* build() { return g_build.load(std::memory_order_acquire); }

void set_thread_role(const char* role) {
    tl_role = role;
#if defined(_WIN32)
    // Also the thread's description, which debuggers and BILLY_PROFILE's report show
    // (SetThreadDescription: Windows 10 1607 and newer).
    using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const auto set_description =
        reinterpret_cast<SetDescription>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")));
    wchar_t wide[128];
    if (set_description && MultiByteToWideChar(CP_UTF8, 0, role, -1, wide, 128) > 0) set_description(GetCurrentThread(), wide);
#endif
}

void report_crash(const char* what) {
    begin_last_words();
    emit("billyhatcher: crashed: %s\n", what);
    if (tl_cpu && g) {
        emit("  the guest's thread here:\n");
        backtrace(*tl_cpu);
    } else {
        emit("  (not on a guest thread: on %s)\n", tl_role ? tl_role : "a host thread of its own");
    }
    if (const char* build = g_build.load(std::memory_order_acquire)) emit("  build: %s\n", build);
    if (!g_log_path.empty()) emit("  this is in the log: %s\n", g_log_path.c_str());
    flush_all();
}

void on_fatal(void (*show)(const char* message)) { g_show_fatal.store(show, std::memory_order_release); }
void on_fatal_exit(void (*finish)()) { g_finish_fatal.store(finish, std::memory_order_release); }

// One fatal error's report at a time: two threads faulting together (the GPU thread's error and
// the game's, on the same bad data) mixed their lines in the log, each showed a message, and the
// first one closed ended the program under the other.
static std::timed_mutex g_fatal_report;

void fatal(Cpu* c, const char* format, ...) {
    thread_local bool in_fatal = false;
    if (std::exchange(in_fatal, true)) std::_Exit(70);  // (an error while this thread was reporting one)
    struct Unwound {  // a test's on_fatal throws: that report is over
        ~Unwound() { in_fatal = false; }
    } unwound;
    begin_last_words();
    va_list args;
    va_start(args, format);
    const auto show = g_show_fatal.load(std::memory_order_acquire);
    char text[1024] = "";
    {
        va_list again;
        va_copy(again, args);
        std::vsnprintf(text, sizeof text, format, again);
        va_end(again);
    }
    // Held until the program ends: a second thread's error waits here, and writes no second report.
    std::unique_lock hold(g_fatal_report, std::defer_lock);
#if defined(__APPLE__)
    // (But for the main thread: there every message is shown through it, so waiting for another thread's
    // to be closed it waited for itself, and the game hung without a word.)
    if (pthread_main_np()) (void)hold.try_lock_for(std::chrono::seconds(2));
    else hold.lock();
#else
    hold.lock();
#endif
    vreport(c, format, args);
    va_end(args);
    if (!c && tl_role) emit("  (on %s)\n", tl_role);
    if (const char* build = g_build.load(std::memory_order_acquire)) emit("  build: %s\n", build);
    if (!g_log_path.empty()) emit("  this is in the log: %s\n", g_log_path.c_str());
    std::fflush(nullptr);
    if (show) show(text);
    else show_stop(text);
    if (const auto finish = g_finish_fatal.load(std::memory_order_acquire)) finish();
    (void)settle_writes();  // (a save the game's thread is writing as another thread stops)
    std::_Exit(70);  // EX_SOFTWARE; other guest threads may be parked: no static destructors
}

void log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vreport(nullptr, format, args);
    va_end(args);
}

}  // namespace qilin::rt
