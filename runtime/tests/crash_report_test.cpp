// The crash handler writes a report (report.hpp), run by CTest once for each
// kind and judged by what it prints: a bad access on a named host thread, on Windows one in a
// library of the system's too (each with the module it is in), and
// a stack overflow, which needs the handler's own stack (prepare_crash_stack), an abort(), and a
// C++ exception nothing catches, which must be named with what it says; and one for want of
// memory, which must say so, and only after asking for a while.
// Two threads faulting at once must leave one whole report, a trap instruction one too.
// The log's lines are written by threads of their own: a reader of stderr that takes nothing must
// not hold the thread that logs, and one that has gone must not end the program.
// And the log file's size: it stops taking lines at 64 MiB, but a crash's report is still written.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <iterator>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>

#include "qilin/rt/writes_under_way.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/system.hpp"
#include "qilin/rt/thread.hpp"

#if !defined(_WIN32)
#include <unistd.h>
#endif
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#endif

namespace {
// stderr into a pipe: nobody reads it, or its reader has gone.
bool stderr_into_pipe(bool reader_gone) {
    int ends[2] = {-1, -1};
#if defined(_WIN32)
    if (_pipe(ends, 4096, _O_BINARY) != 0 || _dup2(ends[1], _fileno(stderr)) != 0) return false;
    if (reader_gone) _close(ends[0]);
#else
    if (pipe(ends) != 0 || dup2(ends[1], fileno(stderr)) < 0) return false;
    if (reader_gone) close(ends[0]);
#endif
    return true;
}
volatile bool g_stop = false;
volatile int g_sum = 0;
volatile int* volatile g_nowhere = nullptr;

#if defined(_MSC_VER)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
int deeper(int n) {
    volatile char frame[512];
    frame[0] = static_cast<char>(n);
    if (g_stop) return n;
    const int below = deeper(n + 1);  // (not a tail call: the frame is used after it)
    g_sum = g_sum + frame[0];
    return below + frame[0];
}
int writes() {  // writes_under_way.hpp's own rules
    namespace rt = qilin::rt;
    using Clock = std::chrono::steady_clock;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    const auto ms_since = [](Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    };
    using std::chrono::milliseconds;
    check(rt::settle_writes(), "nothing is being written");
    rt::write_posted();
    auto start = Clock::now();
    check(!rt::settle_writes(milliseconds(200)) && ms_since(start) >= 190 && ms_since(start) < 2000, "a write that never ends is waited for no longer than the limit");
    {
        const rt::WriteRunning running;
        start = Clock::now();
        check(!rt::settle_writes(milliseconds(5000)) && ms_since(start) < 2000, "the thread that crashed while it wrote doesn't wait for itself");
    }
    check(rt::settle_writes(), "and nothing is left after it");
    return failures ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv) {
    namespace rt = qilin::rt;
    if (argc != 2) {
        std::fprintf(stderr, "usage: qilin_crash_report_test overflow|fault|together|trap|library|abort|exception|memory|log|held|gone|threads|saving|writes\n");
        return 2;
    }
    if (std::strcmp(argv[1], "log") == 0) {
        // Named for this run: the sister projects' tests, run at once, wrote one file of that name.
        const std::filesystem::path path =
            std::filesystem::temp_directory_path() / ("qilin_log_size_test-" + std::to_string(std::random_device{}()) + ".log");
        std::FILE* log = rt::open_file(path, "wb");
        if (!log) return std::printf("FAIL the log can't be made\n"), 1;
        std::fflush(stderr);
#if defined(_WIN32)
        const char* nowhere = "NUL";
#else
        const char* nowhere = "/dev/null";
#endif
        // The console gets the lines too, 70 MiB of them: it goes nowhere.
        if (!std::freopen(nowhere, "w", stderr)) {
            std::fclose(log);
            return std::printf("FAIL stderr can't be sent nowhere\n"), 1;
        }
        rt::set_log_file(log);
        const std::string line(64 << 10, 'x');
        for (int i = 0; i < 1120; ++i) rt::log("%s", line.c_str());  // 70 MiB
        rt::report_crash("the test's last words");
        rt::set_log_file(nullptr);
        std::fclose(log);
        std::string text;
        {
            std::ifstream in(path, std::ios::binary);
            text.assign(std::istreambuf_iterator<char>(in), {});
        }
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const size_t full = text.find("the log has reached 64 MiB");
        const bool ok = text.size() <= (size_t{64} << 20) + 4096 && full != std::string::npos &&
                        text.find("the log has reached", full + 1) == std::string::npos &&
                        text.find("crashed: the test's last words", full) != std::string::npos;
        std::printf("%s the log stops at 64 MiB, said once, and a crash after it is still written (%zu bytes)\n", ok ? "ok" : "FAIL", text.size());
        return ok ? 0 : 1;
    }
    if (std::strcmp(argv[1], "held") == 0 || std::strcmp(argv[1], "gone") == 0) {
        const bool gone = argv[1][0] == 'g';
        rt::install_crash_handler();
        if (!stderr_into_pipe(gone)) return std::printf("FAIL no pipe\n"), 1;
        const std::string line(1000, 'x');
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 3000; ++i) rt::log("%s", line.c_str());  // 3 MB: more than waits for a console
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (gone) rt::flush_log();  // (the writes have failed by now, and the program is still here)
        std::printf("%s 3000 lines logged in %d ms with stderr's reader %s\n", ms < 2000 ? "ok" : "FAIL", int(ms), gone ? "gone" : "taking nothing");
        std::fflush(stdout);
        std::_Exit(ms < 2000 ? 0 : 1);  // (the console's thread may be waiting in its write)
    }
    if (std::strcmp(argv[1], "threads") == 0) {  // thread.hpp: the system refusing threads
        std::atomic<int> ran{0};
        std::thread t;
        rt::g_refuse_threads = 1;
        const bool refused = !rt::try_thread(t, [&] { ++ran; });
        rt::g_refuse_threads = 3;
        t = rt::needed_thread("the test", [&] { ++ran; });
        t.join();
        const bool ok = refused && ran == 1 && rt::g_refuse_threads == 0;
        std::printf("%s a refused thread is said, and a needed one asked for again\n", ok ? "ok" : "FAIL");
        return ok ? 0 : 1;
    }
    if (std::strcmp(argv[1], "writes") == 0) return writes();
    rt::install_crash_handler();
    if (std::strcmp(argv[1], "saving") == 0) {
        rt::write_posted();
        std::thread([] {
            const rt::WriteRunning running;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            std::fputs("the save is written\n", stderr);
            std::fflush(stderr);
        }).detach();
    }
    rt::set_build("the test's build 1.2.3");  // (named in the report, the platform after it)
    const bool overflow = std::strcmp(argv[1], "overflow") == 0, aborting = std::strcmp(argv[1], "abort") == 0,
               throwing = std::strcmp(argv[1], "exception") == 0, memory = std::strcmp(argv[1], "memory") == 0,
               library = std::strcmp(argv[1], "library") == 0, together = std::strcmp(argv[1], "together") == 0,
               trap = std::strcmp(argv[1], "trap") == 0;
    if (memory) {
        // What `new` does when the system refuses: it calls the handler until that gives up. Some
        // memory in time is a request met; none for two seconds is bad_alloc, then at once.
        const std::new_handler refused = std::get_new_handler();
        const auto gave_up = [&](int calls) {
            try {
                for (int i = 0; i < calls; ++i) refused();
            } catch (const std::bad_alloc&) {
                return true;
            }
            return false;
        };
        const auto ms_since = [](std::chrono::steady_clock::time_point t) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
        };
        if (!refused) return std::printf("FAIL no handler for memory refused\n"), 1;
        if (gave_up(3)) return std::printf("FAIL it gave up at once\n"), 1;
        const auto t0 = std::chrono::steady_clock::now();
        if (!gave_up(1000) || ms_since(t0) < 1000) return std::printf("FAIL it didn't ask for two seconds, then give up\n"), 1;
        const auto t1 = std::chrono::steady_clock::now();
        if (!gave_up(1) || ms_since(t1) > 1000) return std::printf("FAIL it waited again just after\n"), 1;
    }
    if (together) {
        std::atomic<int> ready{0};
        const auto fault = [&ready] {
            rt::set_thread_role("the test's thread");
            rt::prepare_crash_stack();
            for (++ready; ready < 2;) {}
            *g_nowhere = 1;
        };
        std::thread other(fault);
        fault();
        other.join();
    }
    std::thread([overflow, aborting, throwing, memory, library, trap] {
        rt::set_thread_role("the test's thread");
        rt::prepare_crash_stack();
        if (overflow) g_sum = deeper(0);
        else if (aborting) std::abort();
        else if (trap) {
#if defined(_MSC_VER)
            __debugbreak();
#else
            __builtin_trap();
#endif
        }
        else if (memory) throw std::bad_alloc();
        else if (throwing) throw std::runtime_error("what the test throws");
#if defined(_WIN32)
        else if (library) {  // the system's own code reads through null
            using Compare = SIZE_T(NTAPI*)(const void*, const void*, SIZE_T);
            const auto compare = reinterpret_cast<Compare>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlCompareMemory")));
            const int here = 0;
            if (compare) g_sum = static_cast<int>(compare(const_cast<const int*>(g_nowhere), &here, sizeof here));
        }
#else
        else if (library) return;
#endif
        else *g_nowhere = 1;
    }).join();
    std::printf("FAIL the fault was not taken\n");
    return 1;
}
