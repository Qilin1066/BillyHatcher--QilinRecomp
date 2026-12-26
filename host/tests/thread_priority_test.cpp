// The threads a picture waits for (thread_priority.hpp): how often the desktop is asked, by a clock of the test's own;
// and on this system, a thread raised once, with a stand-in for the desktop, and QILIN_PRIORITY=normal (its argument).
#include "qilin/host/thread_priority.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#if defined(__linux__)
#include <sys/resource.h>
#endif

using namespace qilin::host;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAILED: %s\n", what);
    ++g_failed;
}
std::atomic<int> g_asked{0};
std::atomic<bool> g_grant{true};
}  // namespace

int main(int argc, char** argv) {
    using namespace std::chrono_literals;
    const DesktopBudget::Clock::time_point t0{};
    {
        DesktopBudget b;
        for (int k = 0; k < DesktopBudget::kAsks; ++k) {
            check(b.may_ask(t0 + 1s * k), "the first requests are made");
            b.answered(true);
            if (k >= 4) b.ended();  // (a thread come and gone)
        }
        check(!b.may_ask(t0 + 19s), "no more of them within 20 seconds");
        check(b.may_ask(t0 + 20s), "and again after those");
        b.answered(true);
        int more = 0;
        while (more < 100 && b.may_ask(t0 + 41s)) b.answered(true), ++more;
        check(more == DesktopBudget::kThreads - 5, "up to its number of threads");
        check(!b.may_ask(t0 + 100s), "no more threads than its number at a time");
        b.ended();
        check(b.may_ask(t0 + 101s), "one that ended makes room");
        b.answered(false);
        b.ended();
        check(!b.may_ask(t0 + 1000s), "not again after a refusal");
    }
    const bool off = argc > 1 && std::strcmp(argv[1], "off") == 0;
    check(priorities_raised() != off, "QILIN_PRIORITY=normal turns it off");
    set_desktop_raise([](int64_t, int) {
        ++g_asked;
        return g_grant.load();
    });
    for (const ThreadRole role : {ThreadRole::game, ThreadRole::clock})
        std::thread([&] {
#if defined(__linux__)
            const int before = getpriority(PRIO_PROCESS, 0);
#endif
            const int asked = g_asked.load();
            const bool raised = raise_this_thread(role);
            check(raise_this_thread(role) == raised, "the same answer again");
            check(g_asked.load() - asked <= 1, "asked once");
            if (off) check(!raised && g_asked.load() == asked, "nothing done when turned off");
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
            else check(raised, "raised");
#endif
#if defined(__linux__)
            if (off || g_asked.load() != asked) check(getpriority(PRIO_PROCESS, 0) == before, "left as it was, but by the desktop");
            else check(getpriority(PRIO_PROCESS, 0) < before || before <= -10, "above the others");
#endif
        }).join();
    report_game_work(16'683'350);  // (off Android nothing)
    report_game_work(0);
    if (!g_failed) std::printf("thread_priority_test: ok (the desktop asked %d times)\n", g_asked.load());
    return g_failed ? 1 : 0;
}
