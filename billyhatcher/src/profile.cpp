// A sampling profiler for development: BILLY_PROFILE=<file> (Linux, Windows).
//
// Linux: SIGPROF fires every millisecond of CPU time the process uses, on
// whichever thread is running; the handler records the interrupted instruction
// address. It needs no ptrace or perf events, which sandboxes often lack.
// Windows: a thread of its own wakes 1000 times a second and, for each other
// thread that has used a millisecond of CPU time since it was last sampled
// (QueryThreadCycleTime), suspends it, reads its instruction address and
// resumes it, so the counts are CPU time there too. A thread found waiting in
// a system call keeps its time for when it is next found running
// (in_system_call). BILLY_PROFILE_WALL=1 samples every thread every
// millisecond instead, waiting or not (where the time goes in real time: a
// thread blocked shows its wait).
//
// Every five seconds the addresses so far are written to <file>, one hex
// address per line with its count, for tools/analysis/profile_report.py to
// resolve against the executable (Windows: its PDB, -DQILIN_PROFILE_SYMBOLS=ON);
// the first line gives its load address.
//
// Each sample carries its thread: "thread <n> <tid> <name>" lines name them,
// and an address line is "<n>:<hexaddress> <count>" (Windows names a thread
// by its description, rt::set_thread_role's, or else "start@<address>", the
// function it started in). "map <start> <end> <offset> <path>" lines list the
// executable mappings (Windows: the modules), for samples in libraries.
// BILLY_PROFILE_FROM=<seconds of game time> drops the samples before that (to
// profile one scene of a scripted run).
#include "profile.hpp"

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <link.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "qilin/rt/system.hpp"
#include "video.hpp"

namespace billy {
namespace {

constexpr size_t kRing = 1u << 20;  // samples between flushes (5 s at 1 kHz is 5,000 per thread)
uintptr_t g_ring[kRing];            // the thread's slot in the top 8 bits, the address below
std::atomic<size_t> g_head{0};
constexpr unsigned kThreads = 128;
std::atomic<int> g_tids[kThreads];

// The calling thread's slot: found or claimed without locks (a signal handler runs this).
uintptr_t thread_slot() {
    const int tid = static_cast<int>(syscall(SYS_gettid));
    for (unsigned i = 0; i < kThreads; ++i) {
        int have = g_tids[i].load(std::memory_order_relaxed);
        if (have == tid) return i;
        if (have == 0 && g_tids[i].compare_exchange_strong(have, tid, std::memory_order_relaxed)) return i;
        if (have == tid) return i;
    }
    return kThreads - 1;  // more threads than slots: the last one takes the rest
}

void on_sample(int, siginfo_t*, void* context) {
    const auto* uc = static_cast<const ucontext_t*>(context);
#if defined(__x86_64__)
    const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
#else
    const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
#endif
    g_ring[g_head.fetch_add(1, std::memory_order_relaxed) % kRing] = (pc & 0x00FFFFFFFFFFFFFFull) | thread_slot() << 56;
}

}  // namespace

void start_profiler() {
    const char* path = std::getenv("BILLY_PROFILE");
    if (!path || !*path) return;
    struct sigaction sa = {};
    sa.sa_sigaction = on_sample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, nullptr) != 0) qilin::rt::fatal(nullptr, "BILLY_PROFILE: can't install the SIGPROF handler");
    const itimerval every_ms = {{0, 1000}, {0, 1000}};
    if (setitimer(ITIMER_PROF, &every_ms, nullptr) != 0) qilin::rt::fatal(nullptr, "BILLY_PROFILE: can't start the profiling timer");
    // The writer: counts accumulate here and the whole table is rewritten, so
    // the file is complete whenever the game stops.
    // The executable's load address (the first object dl_iterate_phdr lists),
    // so the report can resolve addresses in a position-independent build.
    uintptr_t base = 0;
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* out) {
        *static_cast<uintptr_t*>(out) = info->dlpi_addr;
        return 1;
    }, &base);
    const char* from_text = std::getenv("BILLY_PROFILE_FROM");
    const double from = from_text ? std::atof(from_text) : 0.0;
    std::thread([out = std::string(path), base, from] {
        std::unordered_map<uintptr_t, uint64_t> counts;
        size_t done = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(from > 0 ? 250 : 5000));
            const size_t head = g_head.load(std::memory_order_relaxed);
            if (head - done > kRing) done = head - kRing;  // overrun: keep the newest
            if (frame_count() / 60.0 < from) {  // not yet: these samples don't count
                done = head;
                continue;
            }
            for (; done < head; ++done) ++counts[g_ring[done % kRing]];
            if (FILE* f = std::fopen((out + ".tmp").c_str(), "w")) {
                std::fprintf(f, "base %zx\n", static_cast<size_t>(base));
                for (unsigned i = 0; i < kThreads; ++i)
                    if (const int tid = g_tids[i].load(std::memory_order_relaxed)) {
                        char name[64] = "?", path_comm[64];
                        std::snprintf(path_comm, sizeof path_comm, "/proc/self/task/%d/comm", tid);
                        if (FILE* c = std::fopen(path_comm, "r")) {
                            if (std::fgets(name, sizeof name, c)) name[std::strcspn(name, "\n")] = 0;
                            std::fclose(c);
                        }
                        std::fprintf(f, "thread %u %d %s\n", i, tid, name);
                    }
                if (FILE* m = std::fopen("/proc/self/maps", "r")) {
                    char line[1024];
                    while (std::fgets(line, sizeof line, m)) {
                        unsigned long long a, b, off;
                        char perms[8], file[768] = "";
                        if (std::sscanf(line, "%llx-%llx %7s %llx %*s %*s %767s", &a, &b, perms, &off, file) >= 4 && perms[2] == 'x' && file[0] == '/')
                            std::fprintf(f, "map %llx %llx %llx %s\n", a, b, off, file);
                    }
                    std::fclose(m);
                }
                for (const auto& [pc, n] : counts)
                    std::fprintf(f, "%u:%zx %llu\n", static_cast<unsigned>(pc >> 56), static_cast<size_t>(pc & 0x00FFFFFFFFFFFFFFull),
                                 static_cast<unsigned long long>(n));
                std::fclose(f);
                std::rename((out + ".tmp").c_str(), out.c_str());
            }
        }
    }).detach();
    qilin::rt::log("profiling to %s (SIGPROF, 1 kHz of CPU time)", path);
}

}  // namespace billy

#elif defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "qilin/rt/system.hpp"
#include "video.hpp"

namespace billy {
namespace {

constexpr unsigned kThreads = 128;

std::string utf8(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

struct Sampled {
    DWORD tid;
    HANDLE handle;
    ULONG64 cycles;  // QueryThreadCycleTime at the last look
    ULONG64 credit;  // cycles run and not yet sampled
    unsigned slot;
};

// The name the report gives the thread: its description, or the function it started in.
std::string thread_name(HANDLE h) {
    using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    using QueryThread = LONG(WINAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
    static const auto get_description =
        reinterpret_cast<GetDescription>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
    static const auto query =
        reinterpret_cast<QueryThread>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
    std::string name;
    PWSTR text = nullptr;
    if (get_description && SUCCEEDED(get_description(h, &text)) && text) {
        name = utf8(text);
        LocalFree(text);
    }
    for (char& ch : name)
        if (ch == '\n' || ch == '\r') ch = ' ';
    if (name.empty() && query) {
        void* start = nullptr;
        if (query(h, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof start, nullptr) >= 0) {
            char at[32];
            std::snprintf(at, sizeof at, "start@%zx", reinterpret_cast<size_t>(start));
            name = at;
        }
    }
    return name.empty() ? "?" : name;
}

// The CPU's cycles (as QueryThreadCycleTime counts them) in a millisecond of one thread's
// CPU time: this thread's own, spinning for 20 ms.
ULONG64 cycles_per_ms() {
    ULONG64 c0 = 0, c1 = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c0);
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(20)) {
    }
    QueryThreadCycleTime(GetCurrentThread(), &c1);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return std::max<ULONG64>(1, static_cast<ULONG64>((c1 - c0) / ms));
}

constexpr ULONG64 kHold = 100;  // ms of a thread's CPU time kept back while it is found in a system call

// Whether a thread stopped there is in a system call: just after a `syscall` in ntdll or win32u
// (their stubs), where a thread waits in the kernel.
bool in_system_call(DWORD64 rip) {
    static const auto ranges = [] {
        std::vector<std::pair<uintptr_t, uintptr_t>> r;
        for (const wchar_t* name : {L"ntdll.dll", L"win32u.dll"}) {
            MODULEINFO mi{};
            if (HMODULE m = GetModuleHandleW(name); m && K32GetModuleInformation(GetCurrentProcess(), m, &mi, sizeof mi))
                r.emplace_back(reinterpret_cast<uintptr_t>(mi.lpBaseOfDll), reinterpret_cast<uintptr_t>(mi.lpBaseOfDll) + mi.SizeOfImage);
        }
        return r;
    }();
    for (const auto& [lo, hi] : ranges)
        if (rip >= lo + 2 && rip < hi) {
            const auto* code = reinterpret_cast<const unsigned char*>(rip);
            return code[-2] == 0x0F && code[-1] == 0x05;
        }
    return false;
}

void sampler(std::string out, double from, bool wall) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const ULONG64 per_ms = cycles_per_ms();
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    std::vector<Sampled> live;
    std::unordered_map<DWORD, unsigned> slots;       // thread id: its slot, kept after it ends
    std::vector<std::pair<DWORD, std::string>> names;  // a slot's thread id and last name
    std::unordered_map<uintptr_t, uint64_t> counts;  // the slot in the top 8 bits, the address below
    auto look_for_threads = [&] {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) return;
        THREADENTRY32 te{};
        te.dwSize = sizeof te;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || slots.count(te.th32ThreadID)) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            const unsigned slot = names.size() < kThreads ? static_cast<unsigned>(names.size()) : kThreads - 1;
            if (names.size() < kThreads) names.emplace_back(te.th32ThreadID, thread_name(h));
            slots[te.th32ThreadID] = slot;
            ULONG64 c = 0;
            QueryThreadCycleTime(h, &c);
            live.push_back({te.th32ThreadID, h, c, 0, slot});
        }
        CloseHandle(snap);
    };
    auto write = [&] {
        for (const Sampled& t : live)
            if (t.slot < names.size() && names[t.slot].first == t.tid) names[t.slot].second = thread_name(t.handle);
        FILE* f = std::fopen((out + ".tmp").c_str(), "w");
        if (!f) return;
        std::fprintf(f, "base %zx\n", reinterpret_cast<size_t>(GetModuleHandleW(nullptr)));
        for (unsigned i = 0; i < names.size(); ++i) std::fprintf(f, "thread %u %lu %s\n", i, static_cast<unsigned long>(names[i].first), names[i].second.c_str());
        HMODULE modules[1024];
        DWORD bytes = 0;
        if (K32EnumProcessModules(GetCurrentProcess(), modules, sizeof modules, &bytes)) {
            for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i) {
                MODULEINFO mi{};
                wchar_t path[MAX_PATH * 2];
                if (K32GetModuleInformation(GetCurrentProcess(), modules[i], &mi, sizeof mi) &&
                    GetModuleFileNameW(modules[i], path, static_cast<DWORD>(std::size(path))))
                    std::fprintf(f, "map %zx %zx 0 %s\n", reinterpret_cast<size_t>(mi.lpBaseOfDll),
                                 reinterpret_cast<size_t>(mi.lpBaseOfDll) + mi.SizeOfImage, utf8(path).c_str());
            }
        }
        for (const auto& [pc, n] : counts)
            std::fprintf(f, "%u:%zx %llu\n", static_cast<unsigned>(pc >> 56), static_cast<size_t>(pc & 0x00FFFFFFFFFFFFFFull),
                         static_cast<unsigned long long>(n));
        std::fclose(f);
        MoveFileExA((out + ".tmp").c_str(), out.c_str(), MOVEFILE_REPLACE_EXISTING);
    };
    look_for_threads();
    auto next_look = std::chrono::steady_clock::now(), next_write = next_look + std::chrono::seconds(5);
    for (;;) {
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -10000;  // 1 ms
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, INFINITE);
        } else {
            Sleep(1);  // (before Windows 10 1803; main.cpp's timeBeginPeriod makes it 1 ms)
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_look) {  // threads started since; those ended go
            for (size_t i = 0; i < live.size();) {
                if (WaitForSingleObject(live[i].handle, 0) == WAIT_OBJECT_0) {
                    CloseHandle(live[i].handle);
                    live[i] = live.back();
                    live.pop_back();
                } else {
                    ++i;
                }
            }
            look_for_threads();
            next_look = now + std::chrono::milliseconds(100);
        }
        const bool counting = frame_count() / 60.0 >= from;
        for (Sampled& t : live) {
            ULONG64 c = t.cycles;
            if (!QueryThreadCycleTime(t.handle, &c)) continue;
            t.credit += c - t.cycles;
            t.cycles = c;
            ULONG64 n = wall ? 1 : t.credit / per_ms;
            if (n == 0) continue;
            // Nothing between the suspend and the resume may take a lock the thread could hold
            // (the heap's): the count is added after.
            if (SuspendThread(t.handle) == static_cast<DWORD>(-1)) continue;
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            const BOOL got = GetThreadContext(t.handle, &ctx);
            ResumeThread(t.handle);
            if (!got) continue;
            // A thread that ran in short bursts is mostly found waiting in the kernel: its time is
            // kept for when it is caught running (a moment independent of what it runs, so the
            // place is a fair sample), up to kHold ms; past that it goes to the system call.
            if (!wall && in_system_call(ctx.Rip) && n < kHold) continue;
            t.credit = wall ? 0 : t.credit - n * per_ms;
            n = std::min<ULONG64>(n, kHold);
            if (counting) counts[(ctx.Rip & 0x00FFFFFFFFFFFFFFull) | uintptr_t{t.slot} << 56] += n;
        }
        if (now >= next_write) {
            write();
            next_write = now + std::chrono::seconds(5);
        }
    }
}

}  // namespace

void start_profiler() {
    const char* path = std::getenv("BILLY_PROFILE");
    if (!path || !*path) return;
    const char* from_text = std::getenv("BILLY_PROFILE_FROM");
    const char* wall_text = std::getenv("BILLY_PROFILE_WALL");
    const bool wall = wall_text && *wall_text && *wall_text != '0';
    std::thread(sampler, std::string(path), from_text ? std::atof(from_text) : 0.0, wall).detach();
    qilin::rt::log("profiling to %s (each thread suspended and sampled at 1 kHz of %s)", path, wall ? "real time" : "its CPU time");
}

}  // namespace billy

#else

#include <cstdlib>

#include "qilin/rt/system.hpp"

namespace billy {
void start_profiler() {
    if (const char* path = std::getenv("BILLY_PROFILE"); path && *path)
        qilin::rt::fatal(nullptr, "BILLY_PROFILE works on Linux (x86-64, ARM64) and Windows (x64) only");
}
}  // namespace billy

#endif
