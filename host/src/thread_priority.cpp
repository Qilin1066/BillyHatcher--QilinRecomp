// The threads a picture waits for (thread_priority.hpp).
#include "qilin/host/thread_priority.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#if defined(__ANDROID__)
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#include <vector>
#endif

namespace qilin::host {

bool priorities_raised() {
    static const bool raised = [] {
        const char* e = std::getenv("QILIN_PRIORITY");
        return !(e && std::strcmp(e, "normal") == 0);
    }();
    return raised;
}

namespace {

std::atomic<bool (*)(int64_t, int)> g_desktop_raise{nullptr};

#if defined(__linux__)
int64_t this_thread() { return static_cast<int64_t>(syscall(SYS_gettid)); }
#endif

#if defined(__linux__) && !defined(__ANDROID__)
constexpr int kNice = -10;  // (nine tenths of a core against one busy thread of another program)
std::mutex g_budget_lock;
DesktopBudget g_budget;

// The time slice this thread asks of the scheduler, 0.1 ms: it has done its work by then, and is let run before threads
// with longer ones. The rest of its scheduling as it is. (The kernel's own structure, its first version: the C library
// has had it only since 2024. Kernels before 6.12 take the call and leave the slice.)
void ask_short_slice() {
    struct Attributes {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t priority;
        uint64_t runtime, deadline, period;
    } a{};
    static_assert(sizeof a == 48);
    if (syscall(SYS_sched_getattr, 0, &a, sizeof a, 0) != 0 || a.policy != 0) return;  // (0: the usual policy)
    a.size = sizeof a;
    a.flags &= 1;  // (whether children start afresh)
    a.runtime = 100'000;
    a.deadline = a.period = 0;
    (void)syscall(SYS_sched_setattr, 0, &a, 0);
}
#endif

#if defined(__ANDROID__)
// Android 13's performance hint session (libandroid's APerformanceHint_*; setThreads is Android 14's: before it, a
// session is made anew when the threads change).
template <class F>
bool look_up(F& f, const char* name) {
    static void* const lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    f = lib ? reinterpret_cast<F>(dlsym(lib, name)) : nullptr;
    return f != nullptr;
}
struct Session {
    struct Member {
        int32_t thread;
        clockid_t clock;  // its own CPU time
        int64_t worked;   // at the last report
    };
    void* (*get_manager)() = nullptr;
    void* (*create)(void*, const int32_t*, size_t, int64_t) = nullptr;
    int (*set_target)(void*, int64_t) = nullptr;
    int (*report)(void*, int64_t) = nullptr;
    void (*close)(void*) = nullptr;
    int (*set_threads)(void*, const int32_t*, size_t) = nullptr;
    std::mutex lock;
    void* manager = nullptr;
    void* session = nullptr;
    std::vector<Member> members;
    int64_t target = 0;
    unsigned refused = 0;
    bool changed = false, tried = false, usable = false;
};
Session& session() {
    static Session& s = *new Session;  // (never destroyed: threads end after the program's statics)
    return s;
}
int64_t cpu_ns(clockid_t clock) {
    timespec t{};
    return clock_gettime(clock, &t) == 0 ? int64_t{t.tv_sec} * 1'000'000'000 + t.tv_nsec : -1;
}
void join_session() {
    clockid_t clock{};
    if (pthread_getcpuclockid(pthread_self(), &clock) != 0) return;
    Session& s = session();
    const std::lock_guard l(s.lock);
    s.members.push_back({static_cast<int32_t>(this_thread()), clock, cpu_ns(clock)});
    s.changed = true;
}
void leave_session() {
    Session& s = session();
    const auto me = static_cast<int32_t>(this_thread());
    const std::lock_guard l(s.lock);
    if (std::erase_if(s.members, [me](const Session::Member& m) { return m.thread == me; })) s.changed = true;
}
#endif

// What the calling thread was given, given back as it ends.
struct Raised {
    bool asked = false, answer = false;
    bool by_desktop = false, in_session = false;
    ~Raised() {
#if defined(__ANDROID__)
        if (in_session) leave_session();
#elif defined(__linux__)
        if (!by_desktop) return;
        const std::lock_guard l(g_budget_lock);
        g_budget.ended();
#endif
    }
};
thread_local Raised t_raised;

bool raise(ThreadRole role) {
#if defined(_WIN32)
    return role == ThreadRole::game || SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST) != 0;
#elif defined(__APPLE__)
    (void)role;
    return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
#elif defined(__ANDROID__)
    if (role == ThreadRole::game) join_session(), t_raised.in_session = true;
    return setpriority(PRIO_PROCESS, static_cast<id_t>(this_thread()), -8) == 0;  // (an app may, its own threads)
#elif defined(__linux__)
    const auto me = this_thread();
    bool raised = setpriority(PRIO_PROCESS, static_cast<id_t>(me), kNice) == 0;
    if (const auto ask = g_desktop_raise.load(std::memory_order_acquire); !raised && ask) {
        const std::lock_guard l(g_budget_lock);  // (asked one at a time)
        if (g_budget.may_ask(DesktopBudget::Clock::now())) {
            raised = t_raised.by_desktop = ask(me, kNice);
            g_budget.answered(raised);
        }
    }
    if (role == ThreadRole::clock) ask_short_slice();
    return raised;
#else
    (void)role;
    return false;
#endif
}

}  // namespace

void set_desktop_raise(bool (*raise)(int64_t, int)) { g_desktop_raise.store(raise, std::memory_order_release); }

bool raise_this_thread(ThreadRole role) {
    Raised& mine = t_raised;
    if (mine.asked) return mine.answer;
    mine.asked = true;
    mine.answer = priorities_raised() && raise(role);
    return mine.answer;
}

void report_game_work(int64_t period_ns) {
#if defined(__ANDROID__)
    if (period_ns <= 0 || !priorities_raised()) return;
    Session& s = session();
    const std::unique_lock l(s.lock, std::try_to_lock);  // (not held up behind a thread joining: at the next blank)
    if (!l.owns_lock()) return;
    int64_t busy = 0;
    for (Session::Member& m : s.members) {
        const int64_t now = cpu_ns(m.clock);
        if (now < 0) continue;
        busy = std::max(busy, now - m.worked);
        m.worked = now;
    }
    if (!s.tried) {
        s.tried = true;
        s.usable = look_up(s.get_manager, "APerformanceHint_getManager") && look_up(s.create, "APerformanceHint_createSession") &&
                   look_up(s.set_target, "APerformanceHint_updateTargetWorkDuration") &&
                   look_up(s.report, "APerformanceHint_reportActualWorkDuration") && look_up(s.close, "APerformanceHint_closeSession");
        (void)look_up(s.set_threads, "APerformanceHint_setThreads");
        s.manager = s.usable ? s.get_manager() : nullptr;  // (none where the system has no such service)
        s.usable = s.manager != nullptr;
    }
    if (!s.usable) return;
    if (s.changed) {
        s.changed = false;
        std::vector<int32_t> threads;
        for (const Session::Member& m : s.members) threads.push_back(m.thread);
        if (threads.empty() || !s.session || !s.set_threads || s.set_threads(s.session, threads.data(), threads.size()) != 0) {
            if (s.session) s.close(s.session), s.session = nullptr;
            if (!threads.empty()) {
                s.session = s.create(s.manager, threads.data(), threads.size(), period_ns);
                s.target = period_ns;
                if (!s.session && ++s.refused >= 3) s.usable = false;
            }
        }
    }
    if (!s.session || busy <= 0) return;
    if (s.target != period_ns && s.set_target(s.session, period_ns) == 0) s.target = period_ns;
    (void)s.report(s.session, busy);
#else
    (void)period_ns;
#endif
}

}  // namespace qilin::host
