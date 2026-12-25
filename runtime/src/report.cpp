// The crash handler (report.hpp): signals on POSIX, the unhandled-exception
// filter on Windows, and std::terminate. What it does isn't async-signal-safe
// (formatting, stdio), but the program is ending either way. A fault on the
// thread already reporting ends the program at once (begin_report sees it, or
// the signal is blocked there while its handler runs); one on another thread
// waits for the first report to end the program.
#include "qilin/rt/report.hpp"
#include "qilin/rt/writes_under_way.hpp"

#include <cstdint>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <psapi.h>

#include <csignal>
#include <cstdint>
#include <cstring>
#else
#include <csignal>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace qilin::rt {

bool guest_address_of(const void* host, uint32_t& guest);  // (system.cpp)

namespace {
// One report at a time. A second thread crashing while the first reports (a fault on the GPU
// thread as the guest's thread faults on the same bad data) mixed its lines into the first's, or,
// with the handler reset after one signal, ended the program halfway through the first. It waits
// now, for as long as the first takes (its box may be up: show_stop). A crash inside the report on
// its own thread ends the program at once: the report would only fail again.
std::atomic<bool> g_reporting{false};
std::atomic<bool> g_box_up{false};
thread_local bool tl_reporting = false;
void begin_report() {
    if (tl_reporting) {
        std::fputs("(crashed again while reporting a crash)\n", stderr);
        std::_Exit(70);
    }
    tl_reporting = true;
    if (g_reporting.exchange(true, std::memory_order_acq_rel)) {
        for (int i = 0; i < 150 || g_box_up.load(std::memory_order_relaxed); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::_Exit(70);  // (the first report never finished)
    }
}
// The whole of a crash's report, then the program's end.
[[noreturn]] void report_and_end(const char* what) {
    report_crash(what);
    (void)settle_writes();  // (a save another thread is writing isn't lost with this one)
    show_stop(what);
    std::_Exit(70);
}

// The guest function a crash in lifted code was in, added to `what`. The guest's registers in the
// report are as that function last wrote them back, so the function itself is the better clue.
void name_lifted_function(char* what, size_t size, const void* code) {
    const uint32_t f = lifted_function_near(code);
    const size_t used = std::strlen(what);
    if (f && used + 1 < size)
        std::snprintf(what + used, size - used, ", in the lifted code of guest function %08X (judged by the nearest lifted entry below)", f);
}

// Memory the system refuses is asked for again for up to two seconds before `new` throws: a loaded
// PC often has some again within a moment (Windows refuses while it makes its page file larger, or
// until a compiler beside the game ends), and nearly nothing in the game can go on without.
// Once the two seconds have passed in vain, the next ten don't wait: whoever catches bad_alloc
// (a texture pack's picture, the settings menu) goes on without, and shouldn't stop the game each time.
// Nothing is logged here: the log needs memory of its own, and a lock its caller may hold.
constexpr int kMemoryTries = 40;
constexpr auto kMemoryPause = std::chrono::milliseconds(50);
std::atomic<int64_t> g_memory_refused{INT64_MIN};  // when the last wait ended in vain (steady clock, ms)
std::atomic<unsigned> g_memory_waits{0};
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void wait_for_memory() {
    thread_local int tries = 0;
    thread_local int64_t last = 0;
    const int64_t now = steady_ms(), refused = g_memory_refused.load(std::memory_order_relaxed);
    if (refused != INT64_MIN && now - refused < 10'000) throw std::bad_alloc();
    if (now - last > 1000) tries = 0;  // (another request: this one's calls are 50 ms apart)
    if (++tries > kMemoryTries) {
        tries = 0;
        g_memory_refused.store(now, std::memory_order_relaxed);
        throw std::bad_alloc();
    }
    g_memory_waits.fetch_add(1, std::memory_order_relaxed);
    std::this_thread::sleep_for(kMemoryPause);
    last = steady_ms();
}
// What a crash for want of memory adds: how much the system has left, where that is known.
void describe_memory(char* text, size_t room) {
#if defined(_WIN32)
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (GlobalMemoryStatusEx(&m)) {
        std::snprintf(text, room, "; the PC refused memory with %llu MB left of %llu, the page file's among them (asked again %u times)",
                      static_cast<unsigned long long>(m.ullAvailPageFile >> 20), static_cast<unsigned long long>(m.ullTotalPageFile >> 20),
                      g_memory_waits.load(std::memory_order_relaxed));
        return;
    }
#endif
    std::snprintf(text, room, "; the system refused memory (asked again %u times)", g_memory_waits.load(std::memory_order_relaxed));
}

// A fault's address as the guest's, where it is one: lifted code that follows a bad pointer of
// the game's faults inside the guest's reservation, and the host address alone (the reservation's
// base plus it, different every run) didn't say which guest address was touched.
void name_guest_address(char* what, size_t size, const void* address) {
    uint32_t guest = 0;
    if (!address || !guest_address_of(address, guest)) return;
    const size_t used = std::strlen(what);
    if (used + 1 < size) std::snprintf(what + used, size - used, ": guest address %08X, not mapped or not to be written", guest);
}

[[noreturn]] void on_terminate() {
    begin_report();
    const char* what = "an error nothing caught (std::terminate)";
    char text[400];
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::bad_alloc& x) {
            char memory[160];
            describe_memory(memory, sizeof memory);
            std::snprintf(text, sizeof text, "an exception nothing caught: %s%s", x.what(), memory);
            what = text;
        } catch (const std::exception& x) {
            std::snprintf(text, sizeof text, "an exception nothing caught: %s", x.what());
            what = text;
        } catch (...) {
            what = "an exception nothing caught";
        }
    }
    report_and_end(what);
}

#if defined(_WIN32)
#if defined(_MSC_VER) && defined(_WIN64)
// A C++ exception nothing caught reaches the filter below before std::terminate, as a code
// (E06D7363) and pointers: its type's name (as the compiler writes it) and, where the type
// derives from std::exception, what it says. False if the record isn't one this can read.
bool describe_cpp_exception(const EXCEPTION_RECORD& r, char* text, size_t room) {
    constexpr DWORD kCppException = 0xE06D7363;
    if (r.ExceptionCode != kCppException || r.NumberParameters < 4 || (r.ExceptionInformation[0] & ~ULONG_PTR{15}) != 0x19930520) return false;
    // (all 32-bit places in the module that threw)
    struct Thrown { uint32_t attributes; int32_t unwind, forward, types; };
    struct Type { uint32_t properties; int32_t descriptor, displacement, vbtable, vdisplacement; };
    struct Descriptor { const void* vtable; void* spare; char name[1]; };
    const auto* const module = reinterpret_cast<const char*>(r.ExceptionInformation[3]);
    const auto* const thrown = reinterpret_cast<const Thrown*>(r.ExceptionInformation[2]);
    const auto* const object = reinterpret_cast<const char*>(r.ExceptionInformation[1]);
    if (!module || !thrown || !object || !thrown->types) return false;
    const auto* const types = reinterpret_cast<const int32_t*>(module + thrown->types);  // how many, then each
    const char *name = nullptr, *says = "";
    for (int32_t i = 0; i < types[0] && i < 32; ++i) {
        const auto* const type = reinterpret_cast<const Type*>(module + types[1 + i]);
        const char* const n = reinterpret_cast<const Descriptor*>(module + type->descriptor)->name;
        if (!name) name = n;  // (the type itself comes first, then its bases)
        if (type->vbtable < 0 && std::strcmp(n, ".?AVexception@std@@") == 0)
            says = reinterpret_cast<const std::exception*>(object + type->displacement)->what();
    }
    if (!name) return false;
    char memory[160] = "";
    if (std::strstr(name, "bad_alloc")) describe_memory(memory, sizeof memory);
    std::snprintf(text, room, "an exception nothing caught: %s (%s) at %p%s", says, name, r.ExceptionAddress, memory);
    return true;
}
#endif
// Where the fault is: the module's file name and the place in it. The addresses change with every
// start of the PC or the program, and a fault in one of the system's libraries (its heap, most of
// all) is another matter than one in ours. Asked of the kernel, which needs no lock of the loader's
// or the heap's, one of which the thread may hold. Empty if the address is in no module.
void describe_place(const void* address, char* text, size_t room) {
    if (room) text[0] = 0;
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(address, &m, sizeof m) || m.State != MEM_COMMIT || m.Type != MEM_IMAGE) return;
    char path[MAX_PATH] = "";  // (a device's path)
    const DWORD length = K32GetMappedFileNameA(GetCurrentProcess(), const_cast<void*>(address), path, sizeof path - 1);
    if (!length || length >= sizeof path) return;
    path[length] = 0;
    const char* const slash = std::strrchr(path, '\\');
    std::snprintf(text, room, " (%s+0x%llX)", slash ? slash + 1 : path,
                  static_cast<unsigned long long>(static_cast<const char*>(address) - static_cast<const char*>(m.AllocationBase)));
}
LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
#if defined(_MSC_VER) && defined(_WIN64)
    char cpp[480];
    begin_report();
    if (describe_cpp_exception(r, cpp, sizeof cpp)) report_and_end(cpp);
#elif defined(__MINGW32__)
    // MinGW's C++ exception ("CCG "), raised so that it may be gone on from: then its library finds
    // that nothing catches it and calls std::terminate, and on_terminate can say what it is.
    constexpr DWORD kGnuException = 0x20474343;
    if (r.ExceptionCode == kGnuException && !(r.ExceptionFlags & EXCEPTION_NONCONTINUABLE)) return EXCEPTION_CONTINUE_EXECUTION;
    begin_report();
#else
    begin_report();
#endif
    const char* kind = r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION        ? "an access violation"
                       : r.ExceptionCode == EXCEPTION_STACK_OVERFLOW        ? "a stack overflow"
                       : r.ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION   ? "an illegal instruction"
                       : r.ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO    ? "an integer division by zero"
                       : r.ExceptionCode == EXCEPTION_IN_PAGE_ERROR         ? "a page that couldn't be read in"
                                                                            : "an exception";
    char place[MAX_PATH + 32], what[MAX_PATH + 384];
    describe_place(r.ExceptionAddress, place, sizeof place);
    // (The first parameter: 0 a read, 1 a write, 8 code run from memory that may not run it, DEP's.)
    const ULONG_PTR access = r.NumberParameters >= 1 ? r.ExceptionInformation[0] : 0;
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2)
        std::snprintf(what, sizeof what, "%s (%s address %p) at %p%s", kind, access == 1 ? "writing" : access == 8 ? "running code at" : "reading",
                      reinterpret_cast<void*>(r.ExceptionInformation[1]), r.ExceptionAddress, place);
    else
        std::snprintf(what, sizeof what, "%s (code %08lX) at %p%s", kind, static_cast<unsigned long>(r.ExceptionCode), r.ExceptionAddress, place);
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2 && access != 8)
        name_guest_address(what, sizeof what, reinterpret_cast<void*>(r.ExceptionInformation[1]));
    name_lifted_function(what, sizeof what, r.ExceptionAddress);
    report_and_end(what);
}
// abort() (a failed check in a library, a pure virtual call) and the C runtime's check of its
// arguments end the program without an exception the filter above sees: before these, such an end
// left no report and no line in the log.
void on_abort(int) {
    begin_report();
    report_and_end("an abort (abort() was called: a check that failed, or a pure virtual call)");
}
#if defined(_MSC_VER) || defined(_UCRT)
void on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    begin_report();
    report_and_end("an invalid argument given to the C runtime");
}
#endif
#if defined(_MSC_VER)
// (A fast fail in Microsoft's library, which no exception filter sees.)
void __cdecl on_purecall() {
    begin_report();
    report_and_end("a pure virtual function called (an object used while it was being made or destroyed)");
}
#endif
#else
// What si_code adds to the signal: for a fault on memory, whether nothing was mapped there or the
// mapping refused the access, which tell a stray pointer from a write to read-only data.
const char* signal_detail(int sig, int code) {
    switch (sig) {
        case SIGSEGV:
            return code == SEGV_MAPERR ? "nothing mapped there" : code == SEGV_ACCERR ? "the mapping refuses that access" : nullptr;
        case SIGBUS:
            return code == BUS_ADRALN   ? "a misaligned address"
                   : code == BUS_ADRERR ? "no such physical address"
                   : code == BUS_OBJERR ? "the object behind the mapping failed (a mapped file cut short?)"
                                        : nullptr;
        case SIGILL:
            return code == ILL_ILLOPC || code == ILL_ILLOPN ? "an instruction this CPU hasn't got (a build for a newer CPU?)"
                   : code == ILL_PRVOPC                    ? "a privileged instruction"
                                                           : nullptr;
        case SIGFPE:
            return code == FPE_INTDIV   ? "an integer division by zero"
                   : code == FPE_INTOVF ? "an integer overflow"
                   : code == FPE_FLTDIV ? "a floating-point division by zero"
                   : code == FPE_FLTINV ? "an invalid floating-point operation"
                                        : nullptr;
        default: return nullptr;
    }
}
// The instruction that faulted, from the signal's context where this platform's layout is known
// (Linux and Android on x86-64 and ARM64, Apple's systems on both), else nullptr.
const void* fault_pc(const void* context) {
    if (!context) return nullptr;
    const auto* uc = static_cast<const ucontext_t*>(context);
#if defined(__linux__) && defined(__x86_64__)
    return reinterpret_cast<const void*>(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
    return reinterpret_cast<const void*>(uc->uc_mcontext.pc);
#elif defined(__APPLE__) && defined(__x86_64__)
    return reinterpret_cast<const void*>(uc->uc_mcontext->__ss.__rip);
#elif defined(__APPLE__) && defined(__aarch64__)
#if defined(__darwin_arm_thread_state64_get_pc)
    return reinterpret_cast<const void*>(__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss));
#else
    return reinterpret_cast<const void*>(uc->uc_mcontext->__ss.__pc);
#endif
#else
    (void)uc;
    return nullptr;
#endif
}
void on_signal(int sig, siginfo_t* info, void* context) {
    begin_report();
    const char* kind = sig == SIGSEGV ? "a segmentation fault"
                       : sig == SIGBUS ? "a bus error"
                       : sig == SIGILL ? "an illegal instruction"
                       : sig == SIGFPE ? "an arithmetic fault"
                       : sig == SIGTRAP ? "a trap instruction (a check compiled into the program failed)"
                                       : "an abort";
    const char* const detail = info ? signal_detail(sig, info->si_code) : nullptr;
    const void* const pc = sig == SIGABRT ? nullptr : fault_pc(context);
    char what[512];
    std::snprintf(what, sizeof what, "%s (%s%saddress %p) at %p", kind, detail ? detail : "", detail ? ", " : "", info ? info->si_addr : nullptr, pc);
    if (info && (sig == SIGSEGV || sig == SIGBUS)) name_guest_address(what, sizeof what, info->si_addr);
    name_lifted_function(what, sizeof what, pc);
    report_and_end(what);
}
#endif
}  // namespace

void install_crash_handler() {
    std::set_terminate(on_terminate);
#if defined(_WIN32)
    SetUnhandledExceptionFilter(on_exception);
    std::signal(SIGABRT, on_abort);
#if defined(_MSC_VER) || defined(_UCRT)
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);  // (no dialog, no Watson: the report is ours)
    _set_invalid_parameter_handler(on_invalid_parameter);
#endif
#if defined(_MSC_VER)
    _set_purecall_handler(on_purecall);
#endif
#else
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal;
    // Not reset after the first: another thread crashing meanwhile must reach begin_report and wait,
    // not end the program halfway through the first report.
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;  // (on prepare_crash_stack's stack where the thread has one)
    sigemptyset(&sa.sa_mask);
    // SIGTRAP too: on ARM64 a trap the compiler or a library puts in (__builtin_trap, a hardened
    // library's bounds check) is a brk instruction, which raises it (x86-64's ud2 is SIGILL).
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(sig, &sa, nullptr);
#if !defined(__APPLE__) || !TARGET_OS_IPHONE  // (host/src/ios.cpp has its own way with it)
    // The terminal or the launcher the log is written to closed: a line there then fails, and nothing
    // more. The signal's default ended the game, perhaps while it saved.
    std::signal(SIGPIPE, SIG_IGN);
#endif
#endif
    prepare_crash_stack();
    std::set_new_handler(wait_for_memory);
}

void prepare_crash_stack() {
    // Microsoft's runtime keeps the terminate handler per thread (the standard's is the
    // program's): each thread that asks gets it (found by Rhythm Heaven Fever's exception test).
    std::set_terminate(on_terminate);
#if defined(_WIN32)
    // What is left for the handler once the stack has overflowed: without it, a
    // report of the overflow would overflow again and end the program silently.
    ULONG reserve = 64u << 10;
    SetThreadStackGuarantee(&reserve);
#else
    struct AltStack {
        stack_t s{};
        AltStack() {
            s.ss_size = 64u << 10;
            s.ss_sp = std::malloc(s.ss_size);
            if (s.ss_sp && sigaltstack(&s, nullptr) != 0) std::free(s.ss_sp), s.ss_sp = nullptr;
        }
        ~AltStack() {  // the thread ends: the stack goes with it
            if (!s.ss_sp) return;
            stack_t off{};
            off.ss_flags = SS_DISABLE;
            sigaltstack(&off, nullptr);
            std::free(s.ss_sp);
        }
    };
    thread_local AltStack stack;
    (void)stack;
#endif
}

namespace {
char g_stop_title[128], g_stop_sentence[512];
std::atomic<bool> g_tell_stops{false};
#if defined(_WIN32)
// Whether somebody reads stderr: a file or a pipe (the launcher, a test), or a console that
// another program has open too (a command prompt; not the one made for this program alone, which
// closes with it).
bool stderr_seen() {
    const HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (!GetConsoleMode(out, &mode)) return true;
    DWORD processes[2] = {};
    return GetConsoleProcessList(processes, 2) > 1;
}
DWORD WINAPI stop_box(void* why) {
    g_box_up = true;
    // (Fixed room: after a crash the heap may be what broke. Not owned by the game's window, whose
    // thread may be the one that stopped; above it, as it may fill the screen.)
    static char text[2048];
    static wchar_t wide[2048], title[128];
    std::snprintf(text, sizeof text, "%s\n\n%s\n\n%s", g_stop_sentence, static_cast<const char*>(why), build() ? build() : "");
    if (!MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, 2048)) wide[2047] = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, g_stop_title, -1, title, 128)) title[127] = 0;
    MessageBoxW(nullptr, wide, title, MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}
#endif
}  // namespace

void tell_stops(const char* title, const char* sentence) {
    std::snprintf(g_stop_title, sizeof g_stop_title, "%s", title);
    std::snprintf(g_stop_sentence, sizeof g_stop_sentence, "%s", sentence);
    g_tell_stops.store(true, std::memory_order_release);
}

void show_stop([[maybe_unused]] const char* why) {
#if defined(_WIN32)
    if (!g_tell_stops.load(std::memory_order_acquire) || stderr_seen()) return;
    static std::atomic<bool> shown{false};
    if (shown.exchange(true)) Sleep(INFINITE);  // (one box: the first ends the program)
    // On a thread of its own: a box on the window's thread would run the window's messages, and
    // with them what has just failed.
    if (const HANDLE box = CreateThread(nullptr, 0, stop_box, const_cast<char*>(why), 0, nullptr)) {
        // (A thread can't start while the one that failed holds the system's loader lock: then
        // there's no box, and the game ends without it.)
        if (WaitForSingleObject(box, 5000) == WAIT_TIMEOUT && g_box_up) WaitForSingleObject(box, INFINITE);
        CloseHandle(box);
    }
#endif
}

// (Compiled into each platform's kit, and once for each architecture of the macOS one: the
// player's own build of the game says what it runs on.)
const char* platform() {
#if defined(_WIN32)
#define QILIN_PLATFORM_OS "Windows"
#elif defined(__ANDROID__)
#define QILIN_PLATFORM_OS "Android"
#elif defined(__APPLE__) && TARGET_OS_IPHONE
#define QILIN_PLATFORM_OS "iOS"
#elif defined(__APPLE__)
#define QILIN_PLATFORM_OS "macOS"
#else
#define QILIN_PLATFORM_OS "Linux"
#endif
#if defined(__x86_64__) || defined(_M_X64)
#define QILIN_PLATFORM_ARCH "x86-64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define QILIN_PLATFORM_ARCH "ARM64"
#else
#define QILIN_PLATFORM_ARCH "(another CPU)"
#endif
    return QILIN_PLATFORM_OS " " QILIN_PLATFORM_ARCH;
#undef QILIN_PLATFORM_OS
#undef QILIN_PLATFORM_ARCH
}

}  // namespace qilin::rt
