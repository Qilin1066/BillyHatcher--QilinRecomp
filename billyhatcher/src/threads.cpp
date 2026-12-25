// Threads and alarms (dolphin/os's OSThread and OSAlarm), natively. (Billy
// Hatcher links no OSMutex or OSMessage.)
//
// Each guest thread runs on a host thread of its own, with its own registers
// (a Cpu), and exactly one of them runs at a time: the scheduler hands the
// guest CPU over where the guest OS would switch, namely when the running thread
// blocks or yields, or when it wakes a thread of higher priority. Interrupts
// arrive at safe points (os.hpp), so preemption by an interrupt's wake-up
// happens there too. The rules are the OS's: priorities 0 (highest) to 31,
// first come first served within one, suspend counts, threads created
// suspended.
//
// Guest structures stay up to date where the game can read them: an OSThread's
// state, suspend count, priority, exit value and the queue it waits on, the
// current thread at 0x800000E4 and its context at 0x800000D4, the list of
// active threads from 0x800000DC, and each OSThreadQueue a thread sleeps on
// (its head and tail, and the sleepers' links at +0x2E0, in the OS's order: by
// priority, first come first served within one). Who waits on what is kept
// here, by the guest address of the queue waited on, and the guest's copy is
// written from it whenever it changes.
//
// The scheduler's own structures are kept the same way, as OSThread.c lays them
// out: the run queues (RunQueue, one OSThreadQueue a priority, the ready threads
// linked through +0x2E0 with +0x2DC naming their queue), the bits of the queues
// with a thread in them and the hint that one was added (RunQueueBits,
// RunQueueHint), OSDisableScheduler's count (Reschedule); and OSAlarm.c's queue
// of armed alarms (AlarmQueue, linked through each alarm's +0x10 and +0x14 in
// the order they fire). While every thread waits, the current thread reads
// NULL and the current context is the idle loop's (IdleContext), as the OS's
// idle leaves them: a debugger, a crash report or lifted code walking them sees
// what the scheduler here holds.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX  // windows.h's min and max macros would break std::min
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "boot.hpp"
#include "build.hpp"
#include "os.hpp"
#include "threads.hpp"
#include "priority.hpp"
#include "qilin/rt/report.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

// OSThread (0x318 bytes), as OSCreateThread (801D8CD4) and __OSThreadInit
// (801D8624) fill it: its OSContext (0x2C8 bytes), then these.
constexpr uint32_t kState = 0x2C8, kAttr = 0x2CA, kSuspend = 0x2CC, kPriority = 0x2D0, kBase = 0x2D4, kVal = 0x2D8,
                   kQueue = 0x2DC, kLinkNext = 0x2E0, kLinkPrev = 0x2E4, kQueueJoin = 0x2E8, kActiveNext = 0x2FC,
                   kActivePrev = 0x300, kStackBase = 0x304, kStackEnd = 0x308;
// Its OSContext, as OSInitContext fills it for a new thread: the registers (+0), LR (+0x84),
// the FPRs (+0x90), FPSCR (+0x194), SRR0 and SRR1 (+0x198, +0x19C), its state (+0x1A2), the
// paired singles' second halves (+0x1C8).
constexpr uint32_t kContextSize = 0x2C8, kContextLr = 0x84, kContextFprs = 0x90, kContextFpscr = 0x194, kContextSrr0 = 0x198,
                   kContextSrr1 = 0x19C, kContextState = 0x1A2, kContextPsfs = 0x1C8;
// The priority a sleeper holds in its queue while it is suspended, as OSSuspendThread leaves it:
// past every real one (31 is the lowest), so it sorts last.
constexpr int kSuspendedPriority = 32;
enum : uint16_t { kReady = 1, kRunning = 2, kWaiting = 4, kMoribund = 8 };
constexpr uint32_t kCurrentThread = 0x800000E4u, kDefaultThreadPtr = 0x800000D8u;
constexpr uint32_t kCurrentContext = 0x800000D4u, kCurrentContextPhysical = 0x800000C0u;
constexpr uint32_t kActiveHead = 0x800000DCu, kActiveTail = 0x800000E0u;
// The running build's (builds.cpp): OSThread.c's default thread, OSExitThread (a new thread's
// return address, OSCreateThread 801D8D60), and the floating-point error handler's slot of
// __OSErrorTable (OSCreateThread fills FPRs with -1 when one is set).
uint32_t default_thread() { return build::at("DefaultThread"); }
uint32_t os_exit_thread() { return build::at("OSExitThread"); }
uint32_t fpe_handler() { return build::at("__OSErrorTable") + 4 * 16; }
constexpr size_t kHostStack = 16u << 20;
// The scheduler's data in the running build (builds.cpp), or 0 where its description has none (then
// it isn't published).
uint32_t place(std::string_view name) {
    const qilin::Build* b = qilin::running_build();
    return b ? b->address(name) : 0;
}
uint32_t run_queues() {
    static const uint32_t a = place("RunQueue");
    return a;
}

// A guest object's one address: MEM1 named through its uncached mirror (0xC0000000) is the same
// memory as its cached view, so a queue, a thread or an alarm named either way is one object. (A
// thread asleep on a queue's uncached address was never woken by a wake-up of its cached one.)
uint32_t object_address(uint32_t address, unsigned size) {
    if (const uint32_t cached = rt::plain_memory(address, size)) return cached;
    return address;
}
constexpr unsigned kThreadSize = 0x318, kThreadQueueSize = 8, kAlarmSize = 0x28;
// A key wait_on is given is a guest OSThreadQueue (whose head and tail the guest can read) when it's
// in MEM1; the runtime's own keys are below 0x80000000.
bool guest_queue(uint32_t queue) { return queue >= 0x80000000u && queue <= 0x81800000u - kThreadQueueSize; }

struct ThreadCancelled {};

struct ThreadExit {
    uint32_t value;
    bool keep_value = false;  // OSCancelThread of itself: the exit value stays as it was (-1 unless it exited)
};

struct Thread {
    uint32_t guest = 0;
    Cpu* cpu = nullptr;          // the main thread's lives in start_game
    std::unique_ptr<Cpu> own;    // other threads' here
    int priority = 16;           // the one it runs at: its own (no mutexes lend one here)
    int base = 16;               // its own
    int suspend = 0;
    uint16_t state = kReady;
    bool detached = false;
    bool enabled = true;         // its interrupt-enable flag while it isn't running
    uint32_t waiting_on = 0;     // the queue it sleeps on, or 0
    bool on_run = false;         // in g_ready[priority]: ready, not suspended, not running
    uint32_t entry = 0;
    bool started = false, go = false;
    bool cancelled = false;  // under g_lock: wake a parked host so it can unwind
    bool cancel_pending = false;  // cancelled by an interrupt's handler while it ran: it ends when the interrupt is over
    std::condition_variable cv;
    uint64_t ran_ns = 0;            // the time it has had the guest CPU, less idle waits (log_threads)
};

// Never destroyed: parked guest threads wait on their condition variables to the end, and
// glibc's pthread_cond_destroy blocks on one with a waiter if anything runs static destructors.
std::mutex& g_lock = *new std::mutex;  // guards the hand-over (go flags, condition variables)
std::map<uint32_t, std::shared_ptr<Thread>>& g_threads = *new std::map<uint32_t, std::shared_ptr<Thread>>;
Thread* g_current = nullptr;
std::deque<Thread*> g_ready[32];
std::map<uint32_t, std::deque<Thread*>> g_waiters;
int g_scheduler_off = 0;     // OSDisableScheduler's count: no switch while it's above 0
std::atomic<uint64_t> g_switches{0};  // switch_to's hand-overs (thread_switches)

// The OS's list of active threads (__OSActiveThreadQueue), through each
// thread's link at +0x2FC: appended on creation, left on exit once detached.
void active_add(uint32_t t) {
    const uint32_t tail = rt::peek32(kActiveTail);
    if (tail) rt::poke32(tail + kActiveNext, t);
    else rt::poke32(kActiveHead, t);
    rt::poke32(t + kActivePrev, tail);
    rt::poke32(t + kActiveNext, 0);
    rt::poke32(kActiveTail, t);
}
void active_remove(uint32_t t) {
    const uint32_t next = rt::peek32(t + kActiveNext), prev = rt::peek32(t + kActivePrev);
    if (next) rt::poke32(next + kActivePrev, prev);
    else rt::poke32(kActiveTail, prev);
    if (prev) rt::poke32(prev + kActiveNext, next);
    else rt::poke32(kActiveHead, next);
}

// The priority a thread has in the queue it sleeps on (and at +0x2D0 meanwhile).
int queue_priority(const Thread* t) { return t->state == kWaiting && t->suspend > 0 ? kSuspendedPriority : t->priority; }

// The run queue of a priority in guest memory (RunQueue[priority]), or 0 without the place.
uint32_t run_queue(int priority) { return run_queues() ? run_queues() + kThreadQueueSize * static_cast<uint32_t>(priority) : 0; }

void store(Thread* t) {
    // A finished thread reads as moribund until it's detached, then as 0.
    rt::poke16(t->guest + kState, t->state == kMoribund && t->detached ? 0 : t->state);
    rt::poke32(t->guest + kSuspend, static_cast<uint32_t>(t->suspend));
    rt::poke32(t->guest + kPriority, static_cast<uint32_t>(queue_priority(t)));
    // The queue it is in: the one it sleeps on, or a ready thread's run queue (SetRun's
    // thread->queue); the running thread and a suspended one are in none.
    rt::poke32(t->guest + kQueue, t->waiting_on ? t->waiting_on : t->on_run ? run_queue(t->priority) : 0);
}

// The scheduler's words: which run queues have a thread (bit 31 - priority), and
// OSDisableScheduler's count. A thread readied sets the hint until the next choice.
void publish_bits() {
    static const uint32_t bits_at = place("RunQueueBits");
    if (!bits_at) return;
    uint32_t bits = 0;
    for (int p = 0; p < 32; ++p)
        if (!g_ready[p].empty()) bits |= 0x80000000u >> p;
    rt::poke32(bits_at, bits);
}
void publish_hint(bool on) {
    static const uint32_t hint_at = place("RunQueueHint");
    if (hint_at) rt::poke32(hint_at, on ? 1 : 0);
}
void publish_scheduler() {
    static const uint32_t at = place("Reschedule");
    if (at) rt::poke32(at, static_cast<uint32_t>(g_scheduler_off));
}
// RunQueue[priority] as the OS's AddTail and RemoveHead leave it: head and tail, and each ready
// thread's links and queue. (It stood empty with threads ready: a look at what would run next found
// nothing, and a ready thread's +0x2DC read 0.)
void publish_run(int priority) {
    const uint32_t queue = run_queue(priority);
    if (!queue) return;
    uint32_t prev = 0;
    for (const Thread* t : g_ready[priority]) {
        rt::poke32(t->guest + kLinkPrev, prev);
        rt::poke32(prev ? prev + kLinkNext : queue, t->guest);
        rt::poke32(t->guest + kQueue, queue);
        prev = t->guest;
    }
    if (prev) rt::poke32(prev + kLinkNext, 0);
    else rt::poke32(queue, 0);
    rt::poke32(queue + 4, prev);
    publish_bits();
}
void run_push(Thread* t) {
    g_ready[t->priority].push_back(t);
    t->on_run = true;
    publish_run(t->priority);
    publish_hint(true);  // (SetRun's RunQueueHint)
}
// Off its run queue (chosen to run, suspended, its priority changed): its links and queue cleared.
void run_remove(Thread* t) {
    auto& q = g_ready[t->priority];
    const auto it = std::find(q.begin(), q.end(), t);
    if (it == q.end()) return;
    q.erase(it);
    t->on_run = false;
    rt::poke32(t->guest + kLinkNext, 0);
    rt::poke32(t->guest + kLinkPrev, 0);
    rt::poke32(t->guest + kQueue, t->waiting_on);
    publish_run(t->priority);
}

// The guest's copy of a queue: its head and tail, and each sleeper's link to the ones before and
// after it, as the OS's AddPrio and RemoveItem leave them. (A walk of a queue's sleepers, the OS's
// own checks of its threads, read it; it stood empty however many slept there.)
void publish_queue(uint32_t queue) {
    if (!guest_queue(queue)) return;
    const auto it = g_waiters.find(queue);
    uint32_t prev = 0;
    if (it != g_waiters.end())
        for (const Thread* t : it->second) {
            rt::poke32(t->guest + kLinkPrev, prev);
            rt::poke32(prev ? prev + kLinkNext : queue, t->guest);
            prev = t->guest;
        }
    if (prev) rt::poke32(prev + kLinkNext, 0);
    else rt::poke32(queue, 0);
    rt::poke32(queue + 4, prev);
}
// A sleeper goes in after every one of its priority or better (AddPrio).
void insert_waiter(std::deque<Thread*>& q, Thread* t) {
    auto at = q.begin();
    while (at != q.end() && queue_priority(*at) <= queue_priority(t)) ++at;
    q.insert(at, t);
}
// A sleeper whose priority in its queue changed (resumed, suspended, given another) moves to
// where the OS puts it: a suspended one to the tail (OSSuspendThread's AddTail), any other after
// the ones of its priority or better (UpdatePriority's, OSResumeThread's AddPrio).
void requeue(Thread* t) {
    if (t->state != kWaiting || !t->waiting_on) return;
    const auto it = g_waiters.find(t->waiting_on);
    if (it == g_waiters.end()) return;
    auto& q = it->second;
    const auto at = std::find(q.begin(), q.end(), t);
    if (at == q.end()) return;
    q.erase(at);
    if (queue_priority(t) == kSuspendedPriority) q.push_back(t);
    else insert_waiter(q, t);
    publish_queue(t->waiting_on);
}

Thread* thread_at(Cpu& c, uint32_t guest) {
    const auto it = g_threads.find(object_address(guest, kThreadSize));
    if (it == g_threads.end()) rt::fatal(&c, "%08X isn't a thread OSCreateThread made", guest);
    return it->second.get();
}

void make_ready(Thread* t) {
    t->state = kReady;
    t->waiting_on = 0;
    rt::poke32(t->guest + kLinkNext, 0);  // (out of the queue it slept on: a run queue's links follow)
    rt::poke32(t->guest + kLinkPrev, 0);
    if (t->suspend == 0 && !t->on_run) run_push(t);
    store(t);
}
void unready(Thread* t) { run_remove(t); }

// The current thread and context in low memory: a thread's own, or, with `t` null, none and the
// idle loop's context, as the OS's idle loop leaves them (SelectThread: __OSCurrentThread NULL,
// OSSetCurrentContext(&IdleContext)) while every thread waits.
void publish_current(const Thread* t) {
    static const uint32_t idle = place("IdleContext");
    const uint32_t thread = t ? t->guest : 0, context = t ? t->guest : idle;  // (a thread's context is its first member)
    rt::poke32(kCurrentThread, thread);
    if (!context) return;
    rt::poke32(kCurrentContext, context);
    rt::poke32(kCurrentContextPhysical, context & 0x3FFFFFFFu);
}
Thread* best_ready() {
    for (auto& q : g_ready)
        if (!q.empty()) return q.front();
    return nullptr;
}

void host_main(Thread* t);

void start_host(Thread* t) {
    t->started = true;
    // A cancelled guest address can be reused before its old host has unwound.
    // The host keeps its own reference until it has stopped touching the thread.
    auto* lifetime = new std::shared_ptr<Thread>(g_threads.at(t->guest));
    run_on_host_thread([](void* p) {
        std::shared_ptr<Thread> keep = std::move(*static_cast<std::shared_ptr<Thread>*>(p));
        delete static_cast<std::shared_ptr<Thread>*>(p);
        host_main(keep.get());
    }, lifetime);
}

// The running thread's time so far goes to its account (for log_threads).
std::chrono::steady_clock::time_point g_running_since = std::chrono::steady_clock::now();
uint64_t g_idle_then = 0;
void account(Thread* t) {
    const auto now = std::chrono::steady_clock::now();
    const uint64_t idle = idle_time_ns(), wall = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - g_running_since).count());
    t->ran_ns += wall - std::min(wall, idle - g_idle_then);
    g_running_since = now, g_idle_then = idle;
}

// Hand the guest CPU to `next`; unless `leaving`, wait until it comes back.
void switch_to(Thread* next, bool leaving = false) {
    // Keep the notified condition variable alive even if the other host
    // finishes and its guest address is immediately reused before we park.
    const auto keep_next = g_threads.at(next->guest);
    next = keep_next.get();
    Thread* me = g_current;
    account(me);
    g_switches.fetch_add(1, std::memory_order_relaxed);
    me->enabled = interrupts_enabled();
    unready(next);
    next->state = kRunning;
    store(next);
    g_current = next;
    publish_current(next);
    publish_hint(false);  // (SelectThread's choice made)
    if (!next->started) start_host(next);
    {
        std::lock_guard l(g_lock);
        next->go = true;
    }
    next->cv.notify_one();
    if (leaving) return;
    std::unique_lock l(g_lock);
    me->cv.wait(l, [me] { return me->go || me->cancelled; });
    if (me->cancelled) throw ThreadCancelled{};
    me->go = false;
    l.unlock();
    set_interrupts_enabled(me->enabled);
}

// A thread an interrupt's handler cancelled while it ran (OSCancelThread) ends as it gets the CPU
// back with the interrupt over, its exit value left as it was, as the OS's cancel leaves it.
void end_if_cancelled(Thread* t) {
    if (!t->cancel_pending || in_interrupt()) return;
    t->cancel_pending = false;  // (once: what its end runs isn't cancelled again)
    throw ThreadExit{0, true};
}

// The running thread can't go on (it waits, is suspended, or has exited): run
// another, or, with none ready, act as the OS's idle loop until an interrupt
// readies one. Returns when this thread runs again (never if `leaving`).
void block(Cpu& c, bool leaving = false) {
    Thread* me = g_current;
    for (;;) {
        if (Thread* next = best_ready()) {
            if (next == me) {  // woken while still on its own host thread
                unready(me);
                me->state = kRunning;
                store(me);
                publish_current(me);
                publish_hint(false);
                end_if_cancelled(me);
                return;
            }
            switch_to(next, leaving);
            if (!leaving) end_if_cancelled(me);
            return;
        }
        // Every thread waits: the OS's idle loop, no thread current, the idle context the
        // interrupted one (what an interrupt's handler is given, and OSGetCurrentThread's NULL).
        publish_current(nullptr);
        if (deliver_interrupts_idle(c)) continue;
        bool exact;
        const uint64_t deadline = next_timer_deadline(exact);
        if (deadline == UINT64_MAX && !has_pending_interrupts())
            rt::fatal(&c, "every guest thread is waiting, and nothing is left to wake one (deadlock)");
        const uint64_t now = time_base();
        if (deadline > now)  // (a second at most: no deadline, only an interrupt pending, mustn't overflow the product)
            idle_sleep(std::min<uint64_t>(deadline - now, kTimerHz) * 1000000000 / kTimerHz, exact && deadline - now <= kTimerHz);
    }
}

void host_main(Thread* t) {
    {
        std::unique_lock l(g_lock);
        t->cv.wait(l, [t] { return t->go || t->cancelled; });
        if (t->cancelled) return;
        t->go = false;
    }
    set_interrupts_enabled(true);  // a new thread's context has interrupts on
    rt::set_thread_cpu(t->cpu);    // for a crash report's call stack
    mark_guest_thread();
    {  // (a name for the profiler's report and a debugger: the guest's OSThread and where it starts)
        thread_local char role[64];  // (kept: the report's role is this pointer)
        std::snprintf(role, sizeof role, "a guest thread (OSThread %08X, from %08X)", t->guest, t->entry);
        rt::set_thread_role(role);
    }
    uint32_t value;
    try {
        rt::call(*t->cpu, t->entry);
        value = t->cpu->r[3];
    } catch (const ThreadCancelled&) {
        return;  // cancellation already released locks and handed on the guest CPU
    } catch (const ThreadExit& e) {
        value = e.keep_value ? rt::peek32(t->guest + kVal) : e.value;
    }
    finish_thread(*t->cpu, value);
}

// Ready every thread sleeping on `queue`, without switching. True if any.
bool wake_waiters(uint32_t queue) {
    const auto it = g_waiters.find(queue);
    if (it == g_waiters.end() || it->second.empty()) return false;
    std::deque<Thread*> woken = std::move(it->second);
    g_waiters.erase(it);
    publish_queue(queue);  // (empty: OSWakeupThread takes every sleeper off it)
    for (Thread* t : woken)
        if (t->state == kWaiting) make_ready(t);
    return true;
}

void leave_queue(Thread* t) {
    if (!t->waiting_on) return;
    const auto it = g_waiters.find(t->waiting_on);
    if (it == g_waiters.end()) return;
    auto& q = it->second;
    for (auto at = q.begin(); at != q.end(); ++at)
        if (*at == t) {
            q.erase(at);
            break;
        }
    if (q.empty()) g_waiters.erase(it);
    publish_queue(t->waiting_on);
    rt::poke32(t->guest + kLinkNext, 0);
    rt::poke32(t->guest + kLinkPrev, 0);
}

// The running thread waits on `queue`; it leaves the CPU only if `block_now`.
void enqueue_self(Cpu& c, uint32_t queue, bool block_now) {
    Thread* me = g_current;
    unready(me);     // woken earlier while the scheduler was off, and so on the run queue
    leave_queue(me);
    me->state = kWaiting;
    me->waiting_on = queue;
    store(me);
    insert_waiter(g_waiters[queue], me);
    publish_queue(queue);
    if (block_now) block(c);
}
void sleep_on(Cpu& c, uint32_t queue) { enqueue_self(c, queue, true); }

// Switch to a thread readied by the running one, if it outranks it.
void reschedule(Cpu& c) {
    if (in_interrupt() || g_scheduler_off > 0) return;  // the interrupt's end switches (preempt)
    Thread* me = g_current;
    if (me->state != kRunning) {  // it slept or suspended itself while the scheduler was off
        block(c);
        return;
    }
    Thread* best = best_ready();
    if (best && best->priority < me->priority) {
        make_ready(me);
        switch_to(best);
    }
    (void)c;
}

// ---- alarms: by guest address; an OSAlarm keeps its handler at +0, the time
// it fires at +8 and its period at +0x18 (OSSetAlarm, 801D2C38: 0; Billy Hatcher links
// no OSSetPeriodicAlarm), for code that reads them.
struct Alarm {
    uint64_t fire = 0;
    uint32_t handler = 0;
    uint32_t given = 0;  // the address it was set by, which its handler receives (either view of MEM1)
    uint64_t generation = 0;
    uint64_t order = 0;  // when it went into the OS's alarm queue (g_order)
};
std::map<uint32_t, Alarm> g_alarms;
uint64_t g_generation = 0, g_order = 0;

// OSAlarm.c's queue in guest memory: AlarmQueue's head and tail, and each armed alarm's prev (+0x10)
// and next (+0x14), in the order InsertAlarm keeps (by time; equal times in the order set), each link
// the address the alarm was set by. An alarm leaves it as it fires or is cancelled; its own links are
// left as they were, as the OS leaves them. (The queue read empty however many were armed.)
constexpr uint32_t kAlarmPrev = 0x10, kAlarmNext = 0x14;
void publish_alarms() {
    static const uint32_t queue = place("AlarmQueue");
    if (!queue) return;
    std::vector<std::pair<uint32_t, const Alarm*>> armed;
    for (const auto& [a, al] : g_alarms)
        if (al.handler) armed.emplace_back(a, &al);
    std::ranges::sort(armed, [](const auto& x, const auto& y) {
        return x.second->fire != y.second->fire ? x.second->fire < y.second->fire : x.second->order < y.second->order;
    });
    uint32_t prev = 0;
    for (const auto& [a, al] : armed) {
        rt::poke32(a + kAlarmPrev, prev);
        rt::poke32(a + kAlarmNext, 0);
        if (prev) rt::poke32(object_address(prev, kAlarmSize) + kAlarmNext, al->given);
        else rt::poke32(queue, al->given);
        prev = al->given;
    }
    if (!prev) rt::poke32(queue, 0);
    rt::poke32(queue + 4, prev);
}

void poll_alarms() {
    const uint64_t now = time_base();
    // What is due goes to the interrupts in the order the OS's alarm queue fires it: by time, and
    // among equal times in the order set (InsertAlarm puts an alarm after those of its time), not
    // by the alarms' addresses. (Several are due at once after a stretch with no safe point.)
    struct Due {
        uint64_t fire, order;
        std::function<void(Cpu&)> work;
    };
    std::vector<Due> due;
    for (auto& [a, al] : g_alarms) {
        if (al.handler == 0 || al.fire > now) continue;
        const uint64_t gen = al.generation;
        const uint32_t handler = al.handler, alarm = a, given = al.given;
        due.push_back({al.fire, al.order, {}});
        al.handler = 0;  // disarmed before its handler runs
        due.back().work = [alarm, handler, given, gen](Cpu& c) {
            const auto it = g_alarms.find(alarm);
            if (it == g_alarms.end() || it->second.generation != gen) return;  // cancelled or set again since
            g_alarms.erase(it);
            rt::poke32(alarm, 0);
            // (alarm, the context interrupted): the running thread's, or the idle loop's while every
            // thread waits, as the decrementer's handler passes it. (It was the sleeping thread's.)
            guest_callback(c, handler, given, rt::peek32(kCurrentContext));
        };
    }
    if (due.empty()) return;
    std::ranges::sort(due, [](const Due& x, const Due& y) { return x.fire != y.fire ? x.fire < y.fire : x.order < y.order; });
    for (Due& d : due) post_interrupt(std::move(d.work));
    publish_alarms();  // (taken off the queue as the decrementer's interrupt takes them)
}
uint64_t alarm_deadline() {
    uint64_t t = UINT64_MAX;
    for (const auto& [a, al] : g_alarms)
        if (al.handler) t = std::min(t, al.fire);
    return t;
}

void arm(uint32_t given, uint64_t fire, uint32_t handler) {
    const uint32_t a = object_address(given, kAlarmSize);
    Alarm& al = g_alarms[a];
    al = {fire, handler, given, ++g_generation, ++g_order};
    note_deadline(fire);  // for a lifted loop running when it comes (the poll clock)
    rt::poke32(a, handler);
    rt::poke32(a + 8, static_cast<uint32_t>(fire >> 32));
    rt::poke32(a + 12, static_cast<uint32_t>(fire));
    rt::poke32(a + 0x18, 0);  // no period
    rt::poke32(a + 0x1C, 0);
    publish_alarms();
}
uint64_t arg64(const Cpu& c, unsigned r) { return uint64_t{c.r[r]} << 32 | c.r[r + 1]; }

// ---- the API: threads
// The word in low memory, as the OS's reads it: NULL in an interrupt's handler run while every thread
// waits (the idle loop's), not the thread asleep whose host thread the handler borrows.
void OSGetCurrentThread(Cpu& c) { c.r[3] = rt::peek32(kCurrentThread); }

// A thread's FPSCR exception enables and non-IEEE mode set (FEX summarised again). Not through
// fp::write_fpscr, which sets the rounding mode of the host thread calling it: here, another's.
void set_enables(Cpu& cpu, uint32_t bits) {
    uint32_t f = (cpu.fpscr & ~0xFCu) | (bits & 0xFCu);
    f = rt::fp::enabled_exception_bits(f) ? f | 0x40000000u : f & ~0x40000000u;
    cpu.fpscr = f;
}

void OSCreateThread(Cpu& c) {  // (thread, func, param, stack, stackSize, priority, attr) -> BOOL
    const uint32_t t = object_address(c.r[3], kThreadSize), func = c.r[4], param = c.r[5], stack = c.r[6], size = c.r[7], attr = c.r[9];
    const int32_t prio = static_cast<int32_t>(c.r[8]);
    if (prio < 0 || prio > 31) {
        c.r[3] = 0;
        return;
    }
    if (auto it = g_threads.find(t); it != g_threads.end()) {
        if (it->second->state != kMoribund)
            rt::fatal(&c, "OSCreateThread on %08X, a thread that is still alive", t);
        if (!it->second->detached) active_remove(t);  // never joined or detached: the OS would leave it listed
        g_threads.erase(it);
    }
    auto th = std::make_shared<Thread>();
    th->guest = t;
    th->own = std::make_unique<Cpu>(rt::new_cpu());
    th->cpu = th->own.get();
    th->priority = th->base = prio;
    th->suspend = 1;
    th->state = kReady;
    th->detached = attr & 1;
    th->entry = func;
    Cpu& n = *th->cpu;
    const uint32_t top = stack & ~7u;
    rt::poke32(top - 8, 0);
    rt::poke32(top - 4, 0);
    n.r[1] = top - 8;
    n.r[2] = c.r[2];
    n.r[13] = c.r[13];
    n.r[3] = param;
    n.lr = os_exit_thread();
    if (rt::peek32(fpe_handler()) != 0)
        for (int i = 0; i < 32; ++i) n.ps0[i] = n.ps1[i] = std::bit_cast<double>(~uint64_t{0});
    // The guest's OSThread, as OSCreateThread fills it: first its context, as OSInitContext makes
    // it (left as whatever the memory held, a crash report's or a debugger's look at the thread
    // found no entry point, stack or return address there), with what the host's Cpu starts with.
    std::memset(rt::guest_ptr(t), 0, kContextSize);
    rt::poke32(t + 4 * 1, n.r[1]);
    rt::poke32(t + 4 * 2, n.r[2]);
    rt::poke32(t + 4 * 3, param);
    rt::poke32(t + 4 * 13, n.r[13]);
    rt::poke32(t + kContextLr, n.lr);
    rt::poke32(t + kContextSrr0, func);
    // MSR as a new thread runs: external interrupts, machine checks, translation and the
    // recoverable bit on; with a floating-point error handler, its exceptions too (FE0, FE1), its
    // enables in FPSCR (with non-IEEE mode) and every FPR -1, as above.
    uint32_t msr = 0x9032u;
    if (rt::peek32(fpe_handler()) != 0) {
        msr |= 0x900u;
        rt::poke32(t + kContextFpscr, (rt::peek32(build::at("__OSFpscrEnableBits")) & 0xF8u) | 0x4u);
        // The host CPU it runs on too: the lifted code raises the exception by its MSR and FPSCR, which
        // only the guest's context had (the handler was never reached).
        n.msr |= 0x900u;
        set_enables(n, (rt::peek32(build::at("__OSFpscrEnableBits")) & 0xF8u) | 0x4u);
        std::memset(rt::guest_ptr(t + kContextFprs), 0xFF, 32 * 8);
        std::memset(rt::guest_ptr(t + kContextPsfs), 0xFF, 32 * 8);
        rt::poke16(t + kContextState, 1);  // OS_CONTEXT_STATE_FPSAVED: the FPRs are in the context
    }
    rt::poke32(t + kContextSrr1, msr);
    std::memset(rt::guest_ptr(t + kState), 0, 0x318 - kState);
    rt::poke16(t + kAttr, static_cast<uint16_t>(attr & 1));
    rt::poke32(t + kBase, static_cast<uint32_t>(prio));
    rt::poke32(t + kVal, 0xFFFFFFFFu);
    rt::poke32(t + kStackBase, stack);
    rt::poke32(t + kStackEnd, stack - size);
    rt::poke32(stack - size, 0xDEADBABEu);
    Thread* p = th.get();
    g_threads[t] = std::move(th);
    store(p);
    active_add(t);
    c.r[3] = 1;
}

void OSResumeThread(Cpu& c) {  // (thread) -> the suspend count before
    Thread* t = thread_at(c, c.r[3]);
    const int was = t->suspend;
    if (t->suspend > 0 && --t->suspend == 0) {
        if (t->state == kReady) make_ready(t);
        else requeue(t);  // a sleeper takes its place among the others again (AddPrio)
    }
    store(t);
    c.r[3] = static_cast<uint32_t>(was);
    reschedule(c);
}

void OSSuspendThread(Cpu& c) {  // (thread) -> the suspend count before
    Thread* t = thread_at(c, c.r[3]);
    const int was = t->suspend++;
    c.r[3] = static_cast<uint32_t>(was);
    if (was == 0) {
        if (t == g_current) {
            if (t->state == kReady) unready(t);    // resumed while the scheduler was off
            if (t->state != kWaiting) t->state = kReady;  // ready, but held until resumed
            requeue(t);  // (asleep while the scheduler was off: to its queue's tail)
            store(t);
            // With the scheduler off SelectThread (801D8A7C) returns at once: it runs on. Likewise in an
            // interrupt's handler, whose end switches (preempt): switched here, the next thread ran as
            // if inside the interrupt, and none was delivered to it.
            if (g_scheduler_off > 0 || in_interrupt()) return;
            block(c);
            c.r[3] = static_cast<uint32_t>(was);
            return;
        }
        if (t->state == kReady) unready(t);
        requeue(t);  // a sleeper goes to its queue's tail, behind every other
    }
    store(t);
    reschedule(c);
}


void OSExitThread(Cpu& c) {
    if (g_current->guest == default_thread()) rt::fatal(&c, "the main thread called OSExitThread");
    throw ThreadExit{c.r[3]};
}

void OSCancelThread(Cpu& c) {
    Thread* t = thread_at(c, c.r[3]);
    // One that has ended: nothing, as the OS's switch on the state does. (A detached one left the
    // active list as it ended; unlinking it again would cut the list where its neighbours changed.)
    if (t->state == kMoribund) return;
    if (t == g_current) {
        // (As OSExitThread: the main thread has no host thread of its own to end, and the exception
        // would reach nothing that catches it, ending the program with no word of why.)
        if (t->guest == default_thread()) rt::fatal(&c, "the main thread called OSCancelThread on itself");
        if (in_interrupt()) {
            // An interrupt's handler (an alarm's) cancels the thread it interrupted. That thread's stack
            // is under the handler's: unwound from here, it took the interrupt's own end with it, and
            // none was delivered again (the game stood still). It ends when the interrupt is over, as
            // the OS's reschedule at the interrupt's end leaves it; asleep or suspended in the idle
            // loop, it wakes to end.
            t->cancel_pending = true;
            if (t->state != kRunning) {
                if (t->state == kReady) unready(t);
                leave_queue(t);
                t->suspend = 0;
                make_ready(t);
            }
            return;
        }
        throw ThreadExit{0, true};  // (the SDK's cancel leaves the exit value: a joiner reads -1)
    }
    if (t->state == kReady) unready(t);
    leave_queue(t);
    t->state = kMoribund;
    t->waiting_on = 0;
    if (t->detached) active_remove(t->guest);
    store(t);
    {
        std::lock_guard lock(g_lock);
        t->cancelled = true;
    }
    t->cv.notify_one();
    wake_waiters(t->guest + kQueueJoin);
    reschedule(c);
}



// While the count is above 0 the running thread keeps the CPU whatever is
// readied; as on the OS, enabling again doesn't itself switch (the next
// interrupt's end, or the next call that would, does).
void OSDisableScheduler(Cpu& c) {
    c.r[3] = static_cast<uint32_t>(g_scheduler_off++);
    publish_scheduler();
}
void OSEnableScheduler(Cpu& c) {
    c.r[3] = static_cast<uint32_t>(g_scheduler_off--);
    publish_scheduler();
}
// __OSReschedule (801D8CA4): the switch an interrupt handler asks for at its end, should it
// have readied a thread above the one it interrupted. Billy Hatcher's GBA library calls it
// from its SI callback (8023FD2C, every GBA command's answer, "no GBA" included) after the
// game's own callback. Inside an interrupt the end of the interrupt switches here, so this
// does only what OSResumeThread would outside one.
void OSReschedule(Cpu& c) { reschedule(c); }

// With the scheduler off, SelectThread (801D8A7C) returns at once (Reschedule > 0, 801D8A9C):
// a thread that sleeps or suspends itself runs on in that state until the scheduler, on again,
// next selects (RunQueueHint stays set), unless it is woken or resumed first.
void OSSleepThread(Cpu& c) { enqueue_self(c, object_address(c.r[3], kThreadQueueSize), g_scheduler_off <= 0 && !in_interrupt()); }  // (in a handler: at its end)
void OSWakeupThread(Cpu& c) { wake_all(c, object_address(c.r[3], kThreadQueueSize)); }
void OSInitThreadQueue(Cpu& c) {
    const uint32_t queue = object_address(c.r[3], kThreadQueueSize);
    rt::poke32(queue, 0);
    rt::poke32(queue + 4, 0);
    // A queue made again where an old one was (a stack object): its sleepers aren't this one's.
    g_waiters.erase(queue);
}

void set_priority(Thread* t, int priority) {
    if (t->priority == priority) return;
    const bool queued = t->on_run;
    if (queued) run_remove(t);
    t->priority = priority;
    if (queued) run_push(t);  // (UpdatePriority's: to the tail of its new run queue)
    requeue(t);  // a sleeper moves within its queue, as the OS's UpdatePriority moves it
    store(t);
}

// OSSetThreadPriority(thread, priority) -> BOOL and OSGetThreadPriority(thread): Billy Hatcher's
// sound library changes its threads' priorities (801D9744, 801D9804). The base priority is the
// thread's own at +0x2D4; the one it runs at follows and the CPU goes
// to whoever is now best.
void OSSetThreadPriority(Cpu& c) {
    const uint32_t priority = c.r[4];
    if (priority > 31) {
        c.r[3] = 0;
        return;
    }
    Thread* t = thread_at(c, c.r[3]);
    if (t->base != static_cast<int>(priority)) {
        t->base = static_cast<int>(priority);
        rt::poke32(t->guest + kBase, priority);
        set_priority(t, t->base);
        reschedule(c);
    }
    c.r[3] = 1;
}
void OSGetThreadPriority(Cpu& c) { c.r[3] = static_cast<uint32_t>(thread_at(c, c.r[3])->base); }

// ---- alarms
// (An alarm named by its uncached address is the same alarm: one cancelled through the other view
// fired all the same.)
void OSCreateAlarm(Cpu& c) {
    const uint32_t a = object_address(c.r[3], kAlarmSize);
    const bool armed = g_alarms.erase(a) != 0;
    rt::poke32(a, 0);
    rt::poke32(a + 4, 0);
    if (armed) publish_alarms();
}
void OSSetAlarm(Cpu& c) { arm(c.r[3], time_base() + arg64(c, 5), c.r[7]); }  // (alarm, ticks, handler)
void OSCancelAlarm(Cpu& c) {
    const uint32_t a = object_address(c.r[3], kAlarmSize);
    const bool armed = g_alarms.erase(a) != 0;
    rt::poke32(a, 0);
    if (armed) publish_alarms();
}

const build::Native kReplacements[] = {
    // OSThread.c
    {"OSInitThreadQueue", OSInitThreadQueue},
    {"OSGetCurrentThread", OSGetCurrentThread},
    {"OSDisableScheduler", OSDisableScheduler},
    {"OSEnableScheduler", OSEnableScheduler},
    {"OSCreateThread", OSCreateThread},
    {"OSExitThread", OSExitThread},
    {"OSCancelThread", OSCancelThread},
    {"OSResumeThread", OSResumeThread},
    {"OSSuspendThread", OSSuspendThread},
    {"OSSleepThread", OSSleepThread},
    {"OSWakeupThread", OSWakeupThread},
    {"OSSetThreadPriority", OSSetThreadPriority},
    {"OSGetThreadPriority", OSGetThreadPriority},
    {"__OSReschedule", OSReschedule},
    // (Billy Hatcher links no OSMutex.c or OSMessage.c, nor OSYieldThread, OSDetachThread,
    // OSIsThreadTerminated or OSSetPeriodicAlarm.)
    // OSAlarm.c. OSInitAlarm (Billy Hatcher's EXI code calls it again) installs the decrementer's
    // handler and empties the queue: the alarms here are native and always ready.
    {"OSInitAlarm", [](Cpu&) {}},
    {"OSCreateAlarm", OSCreateAlarm},
    {"OSSetAlarm", OSSetAlarm},
    {"OSCancelAlarm", OSCancelAlarm},
};

}  // namespace

std::span<const rt::Provided> thread_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}

void init_threads(Cpu& main_cpu) {
    auto th = std::make_shared<Thread>();
    th->guest = default_thread();
    th->cpu = &main_cpu;
    th->priority = 16;
    th->state = kRunning;
    th->detached = true;
    th->started = true;
    g_current = th.get();
    // As __OSThreadInit leaves the default thread.
    const uint32_t t = default_thread();
    std::memset(rt::guest_ptr(t + kState), 0, 0x318 - kState);
    rt::poke16(t + kAttr, 1);
    rt::poke32(t + kBase, 16);
    rt::poke32(t + kVal, 0xFFFFFFFFu);
    rt::poke32(t + kStackBase, build::at("_stack_addr"));
    rt::poke32(t + kStackEnd, build::at("_stack_end"));
    rt::poke32(build::at("_stack_end"), 0xDEADBABEu);
    rt::poke32(kDefaultThreadPtr, t);  // the FPU's owner
    rt::poke32(kCurrentThread, t);
    rt::poke32(kCurrentContext, t);
    rt::poke32(kCurrentContextPhysical, t & 0x3FFFFFFFu);
    rt::poke32(kActiveHead, 0);
    rt::poke32(kActiveTail, 0);
    active_add(t);
    store(th.get());
    g_threads[t] = std::move(th);
    // The scheduler's own, as __OSThreadInit leaves them: every run queue empty, no bit, no hint, the
    // scheduler on; and OSInitAlarm's empty alarm queue.
    for (int p = 0; p < 32; ++p) publish_run(p);
    publish_hint(false);
    publish_scheduler();
    publish_alarms();
    add_timer_source(poll_alarms, alarm_deadline, true);  // (a thread sleeping until then)
}

void log_threads() {
    account(g_current);
    for (const auto& [address, t] : g_threads) {
        std::string stack;
        uint32_t sp = t->cpu->r[1];
        for (int depth = 0; depth < 12 && sp >= 0x80000000u && sp < 0x81800000u - 8; ++depth) {
            const uint32_t next = rt::peek32(sp), lr = rt::peek32(sp + 4);
            if (depth) {  // (the innermost frame's own LR slot isn't written yet)
                char one[16];
                std::snprintf(one, sizeof one, " %08X", lr);
                stack += one;
            }
            if (next <= sp) break;
            sp = next;
        }
        rt::log("thread %08X%s: state %u, priority %d (own %d), suspended %d, sleeps on %08X, entry %08X, ran %.0f ms, lr %08X; stack:%s",
                address, t.get() == g_current ? " (running)" : "", t->state, t->priority, t->base, t->suspend, t->waiting_on, t->entry,
                double(t->ran_ns) / 1e6, t->cpu->lr, stack.c_str());
    }
}

void set_fp_exceptions(bool on, uint32_t enables) {
    const uint32_t fpscr_bits = on ? (enables & 0xF8u) | 0x4u : 0u;
    for (auto& [guest, t] : g_threads) {
        if (t->state == kMoribund) continue;
        Cpu& cpu = *t->cpu;
        cpu.msr = on ? cpu.msr | 0x900u : cpu.msr & ~0x900u;
        set_enables(cpu, fpscr_bits);
        rt::poke32(guest + kContextSrr1, on ? rt::peek32(guest + kContextSrr1) | 0x900u : rt::peek32(guest + kContextSrr1) & ~0x900u);
        rt::poke32(guest + kContextFpscr, (rt::peek32(guest + kContextFpscr) & ~0xFCu) | fpscr_bits);
    }
}
uint32_t current_context() { return g_current ? g_current->guest : 0; }

uint64_t thread_switches() { return g_switches.load(std::memory_order_relaxed); }

void wake_all(Cpu& c, uint32_t queue) {
    if (wake_waiters(queue)) reschedule(c);
}

void wait_on(Cpu& c, uint32_t queue) { sleep_on(c, queue); }

void run_on_host_thread(void (*fn)(void*), void* arg) {
    struct Start {
        void (*fn)(void*);
        void* arg;
    };
    auto* s = new Start{fn, arg};
#if defined(_WIN32)
    const auto start = [](LPVOID p) -> DWORD {
        std::unique_ptr<Start> st(static_cast<Start*>(p));
        set_this_thread_priority(Priority::high);  // the game's threads pace its frames
        rt::prepare_crash_stack();                 // lifted calls nest deep: an overflow is reported too
        st->fn(st->arg);
        return 0;
    };
    // (Refused, asked for again for five seconds: a PC short of memory often has some a moment later.)
    HANDLE h = nullptr;
    for (int tries = 0; tries < 100 && !(h = CreateThread(nullptr, kHostStack, start, s, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)); ++tries) Sleep(50);
    if (!h) rt::fatal(nullptr, "the system can't start a thread for the game (error %lu), usually for want of memory: close other programs, then start the game again", GetLastError());
    CloseHandle(h);
#else
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, kHostStack);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t id;
    const auto start = [](void* p) -> void* {
        std::unique_ptr<Start> st(static_cast<Start*>(p));
        set_this_thread_priority(Priority::high);  // the game's threads pace its frames
        rt::prepare_crash_stack();                 // lifted calls nest deep: an overflow is reported too
        st->fn(st->arg);
        return nullptr;
    };
    int error = 0;
    for (int tries = 0; tries < 100 && (error = pthread_create(&id, &a, start, s)) != 0; ++tries)  // (as above)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (error)
        rt::fatal(nullptr, "the system can't start a thread for the game (error %d), usually for want of memory: close other programs, then start the game again", error);
    pthread_attr_destroy(&a);
#endif
}

void preempt(Cpu& c) {
    if (!g_current) return;
    end_if_cancelled(g_current);  // (the interrupts' work is over here)
    if (g_scheduler_off > 0) return;
    if (g_current->state != kRunning) {  // it slept or suspended itself while the scheduler was off
        block(c);
        return;
    }
    Thread* best = best_ready();
    if (best && best->priority < g_current->priority) {
        make_ready(g_current);
        switch_to(best);
    }
    (void)c;
}

void finish_thread(Cpu& c, uint32_t value) {
    Thread* me = g_current;
    // A detached thread's exit value is left as it was, as OSExitThread leaves it: nobody joins it.
    if (!me->detached) rt::poke32(me->guest + kVal, value);
    // Wake without switching: a thread switched away from here would be put
    // back as ready, and a joiner would find it not yet finished.
    unready(me);  // (asleep or readied while the scheduler was off)
    leave_queue(me);
    me->waiting_on = 0;
    me->state = kMoribund;
    if (me->detached) active_remove(me->guest);
    store(me);
    wake_waiters(me->guest + kQueueJoin);
    block(c, true);  // the guest CPU belongs to another thread now; this host thread ends
}

}  // namespace billy
