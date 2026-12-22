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
// state, suspend count, priority and exit value, the current thread at
// 0x800000E4 and its context at 0x800000D4, the list of active threads from
// 0x800000DC. Who waits on
// what is kept here, by the guest address of the queue waited on.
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
                   kQueue = 0x2DC, kQueueJoin = 0x2E8, kActiveNext = 0x2FC, kActivePrev = 0x300, kStackBase = 0x304,
                   kStackEnd = 0x308;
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

void store(Thread* t) {
    // A finished thread reads as moribund until it's detached, then as 0.
    rt::poke16(t->guest + kState, t->state == kMoribund && t->detached ? 0 : t->state);
    rt::poke32(t->guest + kSuspend, static_cast<uint32_t>(t->suspend));
    rt::poke32(t->guest + kPriority, static_cast<uint32_t>(t->priority));
    rt::poke32(t->guest + kQueue, t->waiting_on);
}

Thread* thread_at(Cpu& c, uint32_t guest) {
    const auto it = g_threads.find(guest);
    if (it == g_threads.end()) rt::fatal(&c, "%08X isn't a thread OSCreateThread made", guest);
    return it->second.get();
}

void make_ready(Thread* t) {
    t->state = kReady;
    t->waiting_on = 0;
    if (t->suspend == 0) g_ready[t->priority].push_back(t);
    store(t);
}
void unready(Thread* t) {
    auto& q = g_ready[t->priority];
    for (auto it = q.begin(); it != q.end(); ++it)
        if (*it == t) {
            q.erase(it);
            return;
        }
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
    rt::poke32(kCurrentThread, next->guest);
    rt::poke32(kCurrentContext, next->guest);  // its OSContext is its first member
    rt::poke32(kCurrentContextPhysical, next->guest & 0x3FFFFFFFu);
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
    if (t->cancel_pending && !in_interrupt()) throw ThreadExit{0, true};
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
                end_if_cancelled(me);
                return;
            }
            switch_to(next, leaving);
            if (!leaving) end_if_cancelled(me);
            return;
        }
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
    for (Thread* t : woken)
        if (t->state == kWaiting) make_ready(t);
    return true;
}

void leave_queue(Thread* t) {
    if (!t->waiting_on) return;
    auto& q = g_waiters[t->waiting_on];
    for (auto it = q.begin(); it != q.end(); ++it)
        if (*it == t) {
            q.erase(it);
            break;
        }
}

// The running thread waits on `queue`; it leaves the CPU only if `block_now`.
void enqueue_self(Cpu& c, uint32_t queue, bool block_now) {
    Thread* me = g_current;
    unready(me);     // woken earlier while the scheduler was off, and so on the run queue
    leave_queue(me);
    me->state = kWaiting;
    me->waiting_on = queue;
    store(me);
    g_waiters[queue].push_back(me);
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
    uint64_t generation = 0;
    uint64_t order = 0;  // when it went into the OS's alarm queue (g_order)
};
std::map<uint32_t, Alarm> g_alarms;
uint64_t g_generation = 0, g_order = 0;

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
        const uint32_t handler = al.handler, alarm = a;
        due.push_back({al.fire, al.order, {}});
        al.handler = 0;  // disarmed before its handler runs
        due.back().work = [alarm, handler, gen](Cpu& c) {
            const auto it = g_alarms.find(alarm);
            if (it == g_alarms.end() || it->second.generation != gen) return;  // cancelled or set again since
            g_alarms.erase(it);
            rt::poke32(alarm, 0);
            guest_callback(c, handler, alarm, g_current ? g_current->guest : 0);
        };
    }
    std::ranges::sort(due, [](const Due& x, const Due& y) { return x.fire != y.fire ? x.fire < y.fire : x.order < y.order; });
    for (Due& d : due) post_interrupt(std::move(d.work));
}
uint64_t alarm_deadline() {
    uint64_t t = UINT64_MAX;
    for (const auto& [a, al] : g_alarms)
        if (al.handler) t = std::min(t, al.fire);
    return t;
}

void arm(uint32_t a, uint64_t fire, uint32_t handler) {
    Alarm& al = g_alarms[a];
    al = {fire, handler, ++g_generation, ++g_order};
    note_deadline(fire);  // for a lifted loop running when it comes (the poll clock)
    rt::poke32(a, handler);
    rt::poke32(a + 8, static_cast<uint32_t>(fire >> 32));
    rt::poke32(a + 12, static_cast<uint32_t>(fire));
    rt::poke32(a + 0x18, 0);  // no period
    rt::poke32(a + 0x1C, 0);
}
uint64_t arg64(const Cpu& c, unsigned r) { return uint64_t{c.r[r]} << 32 | c.r[r + 1]; }

// ---- the API: threads
void OSGetCurrentThread(Cpu& c) { c.r[3] = g_current->guest; }

void OSCreateThread(Cpu& c) {  // (thread, func, param, stack, stackSize, priority, attr) -> BOOL
    const uint32_t t = c.r[3], func = c.r[4], param = c.r[5], stack = c.r[6], size = c.r[7], attr = c.r[9];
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
    // The guest's OSThread, as OSCreateThread fills it.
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
    if (t->suspend > 0 && --t->suspend == 0 && t->state == kReady) make_ready(t);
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
            store(t);
            if (g_scheduler_off > 0) return;  // SelectThread (801D8A7C) returns at once: it runs on
            block(c);
            c.r[3] = static_cast<uint32_t>(was);
            return;
        }
        if (t->state == kReady) unready(t);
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
            // the OS's reschedule at the interrupt's end leaves it; asleep in the idle loop, it wakes
            // to end.
            t->cancel_pending = true;
            if (t->state == kWaiting) {
                leave_queue(t);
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
void OSDisableScheduler(Cpu& c) { c.r[3] = static_cast<uint32_t>(g_scheduler_off++); }
void OSEnableScheduler(Cpu& c) { c.r[3] = static_cast<uint32_t>(g_scheduler_off--); }
// __OSReschedule (801D8CA4): the switch an interrupt handler asks for at its end, should it
// have readied a thread above the one it interrupted. Billy Hatcher's GBA library calls it
// from its SI callback (8023FD2C, every GBA command's answer, "no GBA" included) after the
// game's own callback. Inside an interrupt the end of the interrupt switches here, so this
// does only what OSResumeThread would outside one.
void OSReschedule(Cpu& c) { reschedule(c); }

// With the scheduler off, SelectThread (801D8A7C) returns at once (Reschedule > 0, 801D8A9C):
// a thread that sleeps or suspends itself runs on in that state until the scheduler, on again,
// next selects (RunQueueHint stays set), unless it is woken or resumed first.
void OSSleepThread(Cpu& c) { enqueue_self(c, c.r[3], g_scheduler_off <= 0); }
void OSWakeupThread(Cpu& c) { wake_all(c, c.r[3]); }
void OSInitThreadQueue(Cpu& c) {
    rt::poke32(c.r[3], 0);
    rt::poke32(c.r[3] + 4, 0);
}

void set_priority(Thread* t, int priority) {
    if (t->priority == priority) return;
    const bool queued = t->state == kReady && t->suspend == 0;
    if (queued) unready(t);
    t->priority = priority;
    if (queued) g_ready[priority].push_back(t);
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
void OSCreateAlarm(Cpu& c) {
    g_alarms.erase(c.r[3]);
    rt::poke32(c.r[3], 0);
    rt::poke32(c.r[3] + 4, 0);
}
void OSSetAlarm(Cpu& c) { arm(c.r[3], time_base() + arg64(c, 5), c.r[7]); }  // (alarm, ticks, handler)
void OSCancelAlarm(Cpu& c) {
    g_alarms.erase(c.r[3]);
    rt::poke32(c.r[3], 0);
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
    HANDLE h = CreateThread(nullptr, kHostStack, [](LPVOID p) -> DWORD {
        std::unique_ptr<Start> st(static_cast<Start*>(p));
        set_this_thread_priority(Priority::high);  // the game's threads pace its frames
        rt::prepare_crash_stack();                 // lifted calls nest deep: an overflow is reported too
        st->fn(st->arg);
        return 0;
    }, s, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) rt::fatal(nullptr, "cannot start a host thread");
    CloseHandle(h);
#else
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, kHostStack);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t id;
    if (pthread_create(&id, &a, [](void* p) -> void* {
            std::unique_ptr<Start> st(static_cast<Start*>(p));
            set_this_thread_priority(Priority::high);  // the game's threads pace its frames
            rt::prepare_crash_stack();                 // lifted calls nest deep: an overflow is reported too
            st->fn(st->arg);
            return nullptr;
        }, s) != 0)
        rt::fatal(nullptr, "cannot start a host thread");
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
    rt::poke32(me->guest + kVal, value);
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
