// The thread model (billyhatcher/src/threads.cpp, os.cpp) without the game.
//
// The real scheduler and interrupt layer run "guest" functions written here
// in C++, entered through a function table as lifted code would be. Each test
// is a small program in the OS's API, and the order of events it records is
// checked against what the GameCube's OS does: priorities and preemption,
// sleeping on thread queues, priorities changed on the fly, suspend counts,
// exit values, the scheduler switched off, alarms, the interrupt mask, SRAM.
// (Billy Hatcher links no OSMutex, OSMessage, OSJoinThread, OSYieldThread,
// OSDetachThread or OSIsThreadTerminated: the tests wait as its code does, on
// a thread queue, and read a thread's state where the game would.)
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "audio.hpp"
#include "boot.hpp"
#include "build.hpp"
#include "os.hpp"
#include "threads.hpp"
#include "builds.hpp"

namespace rt = qilin::rt;
using rt::Cpu;

namespace billy {
void dsp_interrupt_enables(uint32_t) {}  // no DSP here
// Its sample counter alone, while test_counter_timing has it run (dsp.cpp's own: audio_dma_test).
unsigned g_counter_rate = 0;
uint64_t g_counter_from = 0;
uint64_t counter_now() { return (rt::time_base() - g_counter_from) * g_counter_rate / kTimerHz; }
uint64_t ai_counter_next_step() {
    if (!g_counter_rate) return UINT64_MAX;
    return g_counter_from + ((counter_now() + 1) * kTimerHz + g_counter_rate - 1) / g_counter_rate;
}
uint64_t g_step_time = 0;
uint64_t ai_step_time(uint64_t now) { return g_step_time ? g_step_time : now; }
bool card_busy() { return false; }      // nor memory cards
unsigned card_finish_now() { return 0; }
void set_audio_sink(AudioSink, void*) {}  // nor sound
void gc_rumble(int, bool) {}              // nor controllers
}  // namespace billy

namespace {

// The OS functions, at their addresses in the supported build (threads.cpp, os.cpp, build.hpp;
// main checks each against its replacement's name).
constexpr uint32_t kCreateThread = 0x801D8CD4u, kResumeThread = 0x801D915Cu, kSuspendThread = 0x801D93E4u,
                   kCancelThread = 0x801D8FA0u, kExitThread = 0x801D8EBCu, kSleepThread = 0x801D9554u,
                   kWakeupThread = 0x801D9640u, kInitThreadQueue = 0x801D877Cu, kDisableScheduler = 0x801D8798u,
                   kEnableScheduler = 0x801D87D8u, kGetCurrentThread = 0x801D878Cu, kSetThreadPriority = 0x801D9744u,
                   kGetThreadPriority = 0x801D9804u, kInitAlarm = 0x801D298Cu, kCreateAlarm = 0x801D29D8u,
                   kSetAlarm = 0x801D2C38u, kCancelAlarm = 0x801D2CA0u, kGetTime = 0x801D98B8u,
                   kTicksToCalendarTime = 0x801D9AD8u, kResetSystem = 0x801D7274u, kRegisterResetFunction = 0x801D7138u,
                   kSetInterruptHandler = 0x801D5888u, kMaskInterrupts = 0x801D5C04u, kUnmaskInterrupts = 0x801D5C8Cu,
                   kDisableInterrupts = 0x801D583Cu, kRestoreInterrupts = 0x801D5864u, kGetSoundMode = 0x801D810Cu,
                   kSetSoundMode = 0x801D818Cu, kLockSram = 0x801D7B9Cu, kUnlockSram = 0x801D7F90u,
                   kReschedule = 0x801D8CA4u, kReadRom = 0x801D7FE8u, kGetResetCode = 0x801D752Cu;
// (GEZE8P's OSInit and the four it calls: builds.cpp's OSInit, EXIInit, SIInit, DVDInit and __OSInitAudioSystem)
constexpr uint32_t kOSInit = 0x801D2154u, kEXIInit = 0x8023DB40u, kSIInit = 0x8023B390u, kDVDInit = 0x801DC6B8u,
                   kInitAudioSystem = 0x801D36F8u;
// GEZP8P's own, in main's stand-in for its description: the 60 Hz ones where GEZE8P has progressive scan's.
constexpr uint32_t kGetLanguage = 0x801D8220u, kGetEuRgb60 = 0x801D8230u, kSetEuRgb60 = 0x801D82A0u;
struct Named {
    uint32_t address;
    const char* name;
};
constexpr Named kNamed[] = {
    {kCreateThread, "OSCreateThread"}, {kResumeThread, "OSResumeThread"}, {kSuspendThread, "OSSuspendThread"},
    {kCancelThread, "OSCancelThread"}, {kExitThread, "OSExitThread"}, {kSleepThread, "OSSleepThread"},
    {kWakeupThread, "OSWakeupThread"}, {kInitThreadQueue, "OSInitThreadQueue"}, {kDisableScheduler, "OSDisableScheduler"},
    {kEnableScheduler, "OSEnableScheduler"}, {kGetCurrentThread, "OSGetCurrentThread"},
    {kSetThreadPriority, "OSSetThreadPriority"}, {kGetThreadPriority, "OSGetThreadPriority"}, {kInitAlarm, "OSInitAlarm"},
    {kCreateAlarm, "OSCreateAlarm"}, {kSetAlarm, "OSSetAlarm"}, {kCancelAlarm, "OSCancelAlarm"}, {kGetTime, "OSGetTime"},
    {kTicksToCalendarTime, "OSTicksToCalendarTime"}, {kResetSystem, "OSResetSystem"},
    {kRegisterResetFunction, "OSRegisterResetFunction"}, {kSetInterruptHandler, "__OSSetInterruptHandler"},
    {kMaskInterrupts, "__OSMaskInterrupts"}, {kUnmaskInterrupts, "__OSUnmaskInterrupts"},
    {kDisableInterrupts, "OSDisableInterrupts"}, {kRestoreInterrupts, "OSRestoreInterrupts"},
    {kGetSoundMode, "OSGetSoundMode"}, {kSetSoundMode, "OSSetSoundMode"}, {kLockSram, "__OSLockSram"},
    {kUnlockSram, "__OSUnlockSram"}, {kReadRom, "__OSReadROM"}, {kReschedule, "__OSReschedule"}, {kOSInit, "OSInit"},
    {kGetResetCode, "OSGetResetCode"},
};

// Guest memory the tests use (MEM1, clear of the addresses the OS fixes).
constexpr uint32_t kThreadA = 0x80100000u, kThreadB = 0x80100400u, kStackA = 0x80110000u, kStackB = 0x80120000u,
                   kStackSize = 0x8000u, kQueue = 0x80130200u, kAlarm = 0x80130400u, kAlarm2 = 0x80130440u,
                   kCalendar = 0x80130600u,
                   kSleepQueue = 0x80130700u, kResetInfo = 0x80130800u, kBi2 = 0x80140000u;

std::vector<std::string> g_log;
int g_failures = 0;

void note(const std::string& s) {
    g_log.push_back(s);
    if (std::getenv("THREADS_TEST_VERBOSE")) std::printf("  .. %s\n", s.c_str());
}

uint32_t os(Cpu& c, uint32_t fn, uint32_t a = 0, uint32_t b = 0, uint32_t d = 0, uint32_t e = 0, uint32_t f = 0,
            uint32_t g = 0, uint32_t h = 0) {
    c.r[3] = a, c.r[4] = b, c.r[5] = d, c.r[6] = e, c.r[7] = f, c.r[8] = g, c.r[9] = h;
    rt::call(c, fn);
    return c.r[3];
}
void create(Cpu& c, uint32_t thread, uint32_t entry, uint32_t param, uint32_t stack, int priority, bool detached = false) {
    if (!os(c, kCreateThread, thread, entry, param, stack, kStackSize, static_cast<uint32_t>(priority), detached))
        rt::fatal(&c, "OSCreateThread failed");
}

// A thread's state (+0x2C8): moribund (8) once it has ended, 0 once it has
// also left the list of active threads.
bool terminated(uint32_t thread) {
    const uint16_t state = rt::peek16(thread + 0x2C8);
    return state == 8 || state == 0;
}
// Wait for a thread to end, as OSJoinThread would: asleep on its join queue
// (+0x2E8), which its exit wakes; then its exit value (+0x2D8).
uint32_t join(Cpu& c, uint32_t thread) {
    while (!terminated(thread)) os(c, kSleepThread, thread + 0x2E8);
    return rt::peek32(thread + 0x2D8);
}

void expect(const char* test, const std::vector<std::string>& want) {
    if (g_log == want) {
        std::printf("ok   %s\n", test);
    } else {
        ++g_failures;
        std::printf("FAIL %s\n  want:", test);
        for (const auto& s : want) std::printf(" %s", s.c_str());
        std::printf("\n  got: ");
        for (const auto& s : g_log) std::printf(" %s", s.c_str());
        std::printf("\n");
    }
    g_log.clear();
}

// ---- the guest functions, at made-up addresses in the function table.
constexpr uint32_t kFnHigh = 0x80004000u, kFnLowWaker = 0x80004010u, kFnCounter = 0x80004030u, kFnExiter = 0x80004040u,
                   kFnSelf = 0x80004060u, kFnCancelled = 0x800040A0u, kFnWake = 0x800040B0u, kFnInterrupt = 0x800040C0u,
                   kFnNothing = 0x800040F0u, kFnResumeA = 0x80004100u, kFnLoopingHandler = 0x80004110u,
                   kFnReset = 0x80004120u, kFnRanInReset = 0x80004130u, kFnCancelledAlarm = 0x80004140u,
                   kFnRaiser = 0x80004150u, kFnRescheduler = 0x80004160u, kFnWhichAlarm = 0x80004170u,
                   kFnCancelInterrupted = 0x80004180u, kFnCancelledByAlarm = 0x80004190u, kFnSleeper = 0x800041A0u,
                   kFnIdleLook = 0x800041B0u, kFnResumeCaller = 0x800041C0u;

// A lifted loop as qilin lift emits it: each time round its back edge tests
// the poll flag and, when it's set, calls the poll hook (a safe point).
void lifted_loop(Cpu& c, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end)
        if (rt::poll_due()) c.hooks->poll(c);
}
// The same loop until the log holds `awaited` (a thread an alarm readied has run at a safe point).
// A fixed 100 ms window failed when this thread or the poll clock got no core for that long (a
// computer busy with builds); 30 s only bounds a hang. The order of the notes is still checked.
void lifted_loop_until(Cpu& c, const std::string& awaited) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    const auto seen = [&] { return std::find(g_log.begin(), g_log.end(), awaited) != g_log.end(); };
    while (!seen() && std::chrono::steady_clock::now() < end)
        if (rt::poll_due()) c.hooks->poll(c);
}

void fn_high(Cpu& c) {  // runs as soon as it's resumed, and returns a value
    note("high " + std::to_string(c.r[3]));
    c.r[3] = 42;
}
void fn_low_waker(Cpu& c) {  // runs only when main sleeps; main preempts it on the wake-up
    note("low");
    os(c, kWakeupThread, kQueue);
    note("low-done");
    c.r[3] = 0;
}
void fn_counter(Cpu& c) {  // the sound library's way: a thread that raises another above itself
    note("counter " + std::to_string(os(c, kGetThreadPriority, os(c, kGetCurrentThread))));
    os(c, kSetThreadPriority, kThreadB, 10);  // B, ready at 20, now outranks it: runs at once
    note("counter-done");
    c.r[3] = 0;
}
void fn_exiter(Cpu& c) {  // OSExitThread from deep inside
    note("exiter");
    os(c, kExitThread, 99);
    note("not reached");
}
void fn_self(Cpu& c) {  // suspends itself; main resumes it
    note("self-suspend");
    os(c, kSuspendThread, os(c, kGetCurrentThread));
    note("self-resumed");
    c.r[3] = 0;
}
void fn_raiser(Cpu& c) {  // lowers itself below main: main runs before it goes on
    note("raiser");
    os(c, kSetThreadPriority, os(c, kGetCurrentThread), 24);
    note("raiser-done");
    c.r[3] = 0;
}
void fn_cancelled(Cpu& c) {
    note("cancel-me");
    os(c, kSuspendThread, os(c, kGetCurrentThread));
    note("FAIL cancelled thread resumed");
}
void fn_wake(Cpu& c) {  // an alarm handler that wakes the sleep queue's threads
    note("alarm-wakes");
    os(c, kWakeupThread, kSleepQueue);
}
void fn_resume_caller(Cpu& c) {  // resumes the thread it is given
    note("resumer");
    os(c, kResumeThread, c.r[3]);
}
void fn_cancelled_alarm(Cpu&) { note("FAIL a cancelled alarm fired"); }
void fn_rescheduler(Cpu& c) {  // an interrupt's callback as the GBA library's: readies A, then asks for the switch
    os(c, kResumeThread, kThreadA);
    os(c, kReschedule);
    note("handler-done");
}
void fn_interrupt(Cpu& c) {  // an interrupt handler: (interrupt, context)
    note("interrupt " + std::to_string(c.r[3]) + (billy::interrupts_enabled() ? " on" : " off"));
}
void fn_which_alarm(Cpu& c) {  // an alarm handler that says which alarm fired
    note(c.r[3] == kAlarm ? "alarm A" : "alarm B");
}
void fn_nothing(Cpu&) {}
void fn_idle_look(Cpu& c) {  // an alarm handler that says what the OS's words in low memory show, then wakes main
    note(rt::peek32(0x800000E4u) == 0 ? "no current thread" : "a current thread");
    note(rt::peek32(0x800000D4u) == 0x802875C8u && c.r[4] == 0x802875C8u ? "idle context" : "another context");
    os(c, kWakeupThread, kSleepQueue);
}
void fn_cancel_interrupted(Cpu& c) {  // an alarm handler that cancels the thread it interrupted (its context)
    note("alarm-cancels");
    os(c, kCancelThread, c.r[4]);
    note("handler-done");
}
void fn_cancelled_by_alarm(Cpu& c) {  // loops until an alarm's handler cancels it
    note("looping");
    os(c, kCreateAlarm, kAlarm2);
    c.r[3] = kAlarm2, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(billy::kTimerHz / 500), c.r[7] = kFnCancelInterrupted;
    rt::call(c, kSetAlarm);
    lifted_loop(c, 5000);
    note("FAIL a thread cancelled by an interrupt ran on");
}
void fn_sleeper(Cpu& c) {  // sleeps on the queue it's given, then says it woke
    const uint32_t queue = c.r[3];
    note("sleeps");
    os(c, kSleepThread, queue);
    note("woke");
    c.r[3] = 0;
}
void fn_resume_a(Cpu& c) {  // an alarm handler that readies thread A
    os(c, kResumeThread, kThreadA);
}
void fn_looping_handler(Cpu& c) {  // one that readies A, then loops: nothing may switch inside it
    os(c, kResumeThread, kThreadA);
    lifted_loop(c, 10);
    note("handler-done");
}
// A reset function (OSRegisterResetFunction): on its first call it readies a
// thread above main's and loops; none may run while the reset functions do.
void fn_reset(Cpu& c) {
    if (!c.r[3]) {
        create(c, kThreadA, kFnRanInReset, 0, kStackA, 8);
        os(c, kResumeThread, kThreadA);
        lifted_loop(c, 5);
    }
    c.r[3] = 1;
}
void fn_ran_in_reset(Cpu&) {
    std::printf("FAIL a thread ran while the reset functions did\n");
    std::fflush(nullptr);
}

// What qilin lift generates for a replaced function: a stub in the function
// table that hands the call to the runtime's registry.
template <uint32_t A>
void replaced(Cpu& c) {
    c.hooks->replaced(c, A);
}
#define STUB(a) {a, replaced<a>}

const rt::FunctionEntry kFunctions[] = {  // sorted at start-up
    {kFnHigh, fn_high},
    {kFnLowWaker, fn_low_waker},
    {kFnCounter, fn_counter},
    {kFnExiter, fn_exiter},
    {kFnSelf, fn_self},
    {kFnCancelled, fn_cancelled},
    {kFnWake, fn_wake},
    {kFnResumeCaller, fn_resume_caller},
    {kFnInterrupt, fn_interrupt},
    {kFnNothing, fn_nothing},
    {kFnResumeA, fn_resume_a},
    {kFnLoopingHandler, fn_looping_handler},
    {kFnReset, fn_reset},
    {kFnRanInReset, fn_ran_in_reset},
    {kFnCancelledAlarm, fn_cancelled_alarm},
    {kFnRaiser, fn_raiser},
    {kFnRescheduler, fn_rescheduler},
    {kFnWhichAlarm, fn_which_alarm},
    {kFnCancelInterrupted, fn_cancel_interrupted},
    {kFnCancelledByAlarm, fn_cancelled_by_alarm},
    {kFnSleeper, fn_sleeper},
    {kFnIdleLook, fn_idle_look},
    {kDVDInit, fn_nothing},  // OSInit calls these four: other libraries', or lifted
    {kInitAudioSystem, fn_nothing},
    {kEXIInit, fn_nothing},
    {kSIInit, fn_nothing},
    STUB(kOSInit),
    STUB(kReadRom),
    STUB(kCreateThread),
    STUB(kResumeThread),
    STUB(kSuspendThread),
    STUB(kCancelThread),
    STUB(kExitThread),
    STUB(kSleepThread),
    STUB(kWakeupThread),
    STUB(kInitThreadQueue),
    STUB(kDisableScheduler),
    STUB(kEnableScheduler),
    STUB(kGetCurrentThread),
    STUB(kSetThreadPriority),
    STUB(kGetThreadPriority),
    STUB(kInitAlarm),
    STUB(kCreateAlarm),
    STUB(kSetAlarm),
    STUB(kCancelAlarm),
    STUB(kGetTime),
    STUB(kTicksToCalendarTime),
    STUB(kResetSystem),
    STUB(kRegisterResetFunction),
    STUB(kSetInterruptHandler),
    STUB(kMaskInterrupts),
    STUB(kUnmaskInterrupts),
    STUB(kDisableInterrupts),
    STUB(kRestoreInterrupts),
    STUB(kGetSoundMode),
    STUB(kSetSoundMode),
    STUB(kLockSram),
    STUB(kGetLanguage),
    STUB(kGetEuRgb60),
    STUB(kSetEuRgb60),
    STUB(kUnlockSram),
    STUB(kReschedule),
    STUB(kGetResetCode),
};
#undef STUB

// ---- the tests, run in order by the main thread (priority 16).
void test_preemption(Cpu& c) {
    create(c, kThreadA, kFnHigh, 1, kStackA, 8);
    note("created");
    os(c, kResumeThread, kThreadA);  // outranks main: runs before this returns
    note("back");
    note("joined " + std::to_string(join(c, kThreadA)));
    expect("a higher priority thread runs as soon as it is resumed", {"created", "high 1", "back", "joined 42"});
}

void test_thread_queue(Cpu& c) {
    rt::poke32(kQueue, 0xDEADBEEFu), rt::poke32(kQueue + 4, 0xDEADBEEFu);
    os(c, kInitThreadQueue, kQueue);
    note(rt::peek32(kQueue) == 0 && rt::peek32(kQueue + 4) == 0 ? "empty" : "not empty");
    create(c, kThreadA, kFnLowWaker, 0, kStackA, 20);
    os(c, kResumeThread, kThreadA);  // lower priority: main goes on
    note("main");
    os(c, kSleepThread, kQueue);  // the waker runs; its wake-up readies main, which preempts it
    note("woken");
    join(c, kThreadA);
    note("joined");
    expect("sleeping on a queue runs a lower thread, and the wake-up preempts it", {"empty", "main", "low", "woken", "low-done", "joined"});
}

// OSSetThreadPriority and OSGetThreadPriority (Billy Hatcher's sound library uses them).
void test_set_priority(Cpu& c) {
    create(c, kThreadA, kFnHigh, 10, kStackA, 20);
    os(c, kResumeThread, kThreadA);  // below main: waits
    note(std::to_string(os(c, kGetThreadPriority, kThreadA)) + " " + std::to_string(os(c, kGetThreadPriority, os(c, kGetCurrentThread))));
    note(std::to_string(os(c, kSetThreadPriority, kThreadA, 8)));  // now above main: runs before this returns
    note("back " + std::to_string(rt::peek32(kThreadA + 0x2D4)));
    join(c, kThreadA);
    note(std::to_string(os(c, kSetThreadPriority, os(c, kGetCurrentThread), 32)) + " " +
         std::to_string(os(c, kGetThreadPriority, os(c, kGetCurrentThread))));  // out of range: refused, unchanged
    expect("raising a ready thread above the caller runs it at once; 32 is refused",
           {"20 16", "high 10", "1", "back 8", "0 16"});

    // A thread lowering itself below main gives way; one raising another above itself gives way to it.
    create(c, kThreadA, kFnRaiser, 0, kStackA, 8);
    os(c, kResumeThread, kThreadA);
    note("main");
    join(c, kThreadA);
    create(c, kThreadA, kFnCounter, 0, kStackA, 12);
    create(c, kThreadB, kFnHigh, 11, kStackB, 20);
    os(c, kResumeThread, kThreadB);  // waits below main
    os(c, kResumeThread, kThreadA);  // runs at once, and raises B above itself
    note("main-again");
    join(c, kThreadA);
    join(c, kThreadB);
    // Main lowering itself below a ready thread runs that thread.
    create(c, kThreadA, kFnHigh, 12, kStackA, 20);
    os(c, kResumeThread, kThreadA);
    note("lowering");
    os(c, kSetThreadPriority, os(c, kGetCurrentThread), 24);
    note("main-lowered");
    os(c, kSetThreadPriority, os(c, kGetCurrentThread), 16);
    join(c, kThreadA);
    expect("a thread's own priority change gives the CPU to whoever is now best",
           {"raiser", "main", "raiser-done", "counter 12", "high 11", "counter-done", "main-again", "lowering", "high 12", "main-lowered"});
}

void test_suspend(Cpu& c) {
    // Suspend counts: a created thread starts at 1; two suspends need two more resumes.
    create(c, kThreadA, kFnHigh, 3, kStackA, 8);
    note(std::to_string(os(c, kSuspendThread, kThreadA)));
    note(std::to_string(os(c, kResumeThread, kThreadA)));
    note(std::to_string(os(c, kResumeThread, kThreadA)));  // 1 -> 0: runs before the call returns
    join(c, kThreadA);
    // A thread suspending itself runs again only once resumed.
    create(c, kThreadA, kFnSelf, 0, kStackA, 8);
    os(c, kResumeThread, kThreadA);
    note("main");
    os(c, kResumeThread, kThreadA);
    join(c, kThreadA);
    expect("suspend counts", {"1", "2", "high 3", "1", "self-suspend", "main", "self-resumed"});
}

void test_exit(Cpu& c) {
    create(c, kThreadA, kFnExiter, 0, kStackA, 8);
    os(c, kResumeThread, kThreadA);
    note("state " + std::to_string(rt::peek16(kThreadA + 0x2C8)) + " value " + std::to_string(join(c, kThreadA)));
    // The list of active threads (0x800000DC, linked at +0x2FC): a finished
    // thread stays on it, unless it was created detached.
    const auto active = [](uint32_t thread) {
        for (uint32_t t = rt::peek32(0x800000DCu); t; t = rt::peek32(t + 0x2FC))
            if (t == thread) return true;
        return false;
    };
    note(active(kThreadA) ? "listed" : "unlisted");
    create(c, kThreadA, kFnHigh, 4, kStackA, 8, true);  // detached from the start: gone as it ends
    create(c, kThreadB, kFnHigh, 5, kStackB, 20);
    note(active(kThreadA) && active(kThreadB) ? "both listed" : "missing");
    os(c, kResumeThread, kThreadA);
    note(std::string(active(kThreadA) ? "listed" : "unlisted") + " state " + std::to_string(rt::peek16(kThreadA + 0x2C8)));
    os(c, kCancelThread, kThreadB);  // never run: ends where it stands
    note("cancelled state " + std::to_string(rt::peek16(kThreadB + 0x2C8)) + (active(kThreadB) ? " listed" : " unlisted"));
    expect("OSExitThread ends a thread with its value; a detached one leaves the active list as it ends",
           {"exiter", "state 8 value 99", "listed", "both listed", "high 4", "unlisted state 0", "cancelled state 8 listed"});
}

// OSCancelThread on a thread that has ended does nothing, as the OS's does (its switch on the
// state returns for any but ready, running and waiting). A detached one already left the
// active list as it ended: unlinking it again from the neighbours it had then would cut the
// list where they have changed since.
void test_cancel_ended(Cpu& c) {
    constexpr uint32_t kThreadC = 0x80100800u, kStackC = 0x80128000u;
    const auto active = [](uint32_t thread) {
        for (uint32_t t = rt::peek32(0x800000DCu); t; t = rt::peek32(t + 0x2FC))
            if (t == thread) return true;
        return false;
    };
    create(c, kThreadA, kFnHigh, 1, kStackA, 8, true);  // detached
    create(c, kThreadB, kFnHigh, 2, kStackB, 20);
    create(c, kThreadC, kFnHigh, 3, kStackC, 20);
    os(c, kResumeThread, kThreadA);  // runs and ends: off the list, between its neighbours of then
    os(c, kCancelThread, kThreadB);  // never run: moribund, listed
    create(c, kThreadB, kFnHigh, 2, kStackB, 20);  // again: off the list and back on at its end, after C
    os(c, kCancelThread, kThreadA);  // ended: nothing
    note(std::string(active(kThreadB) ? "B" : "-") + (active(kThreadC) ? "C" : "-") + " state " + std::to_string(rt::peek16(kThreadA + 0x2C8)));
    os(c, kCancelThread, kThreadB), os(c, kCancelThread, kThreadC);
    expect("OSCancelThread on a thread that has ended changes nothing", {"high 1", "BC state 0"});
}

// With the scheduler off, the running thread keeps the CPU whatever it readies.
void test_scheduler_off(Cpu& c) {
    create(c, kThreadA, kFnHigh, 6, kStackA, 8);
    note(std::to_string(os(c, kDisableScheduler)));
    os(c, kResumeThread, kThreadA);  // outranks main, but can't run yet
    note("still-main");
    note(std::to_string(os(c, kEnableScheduler)));
    note("enabled");  // enabling doesn't switch by itself, as on the OS
    join(c, kThreadA);
    note("after");
    expect("OSDisableScheduler holds back a higher thread until the scheduler is on again",
           {"0", "still-main", "1", "enabled", "high 6", "after"});
}

// With the scheduler off, SelectThread (801D8A7C) returns at once: a thread that sleeps or
// suspends itself runs on, in that state, and leaves the CPU at the first switch after the
// scheduler is on again; woken or resumed before then, it never leaves.
void test_scheduler_off_self(Cpu& c) {
    const uint32_t me = os(c, kGetCurrentThread);
    const auto state = [me] { return std::to_string(rt::peek16(me + 0x2C8)) + "/" + std::to_string(rt::peek32(me + 0x2CC)); };
    create(c, kThreadA, kFnWake, 0, kStackA, 20);  // below main: waits
    os(c, kResumeThread, kThreadA);
    os(c, kDisableScheduler);
    os(c, kSleepThread, kSleepQueue);
    note("slept " + state());
    os(c, kEnableScheduler);
    note("enabled");
    os(c, kReschedule);  // A runs, and its wake-up gives main the CPU back
    note("back " + state());
    join(c, kThreadA);
    expect("with the scheduler off, a sleeping thread runs on until the scheduler next switches",
           {"slept 4/0", "enabled", "alarm-wakes", "back 2/0"});

    create(c, kThreadA, kFnWake, 0, kStackA, 20);
    os(c, kResumeThread, kThreadA);
    os(c, kDisableScheduler);
    os(c, kSleepThread, kSleepQueue);
    os(c, kWakeupThread, kSleepQueue);  // woken before it left
    note("woken " + state());
    os(c, kEnableScheduler);
    os(c, kReschedule);  // main is still the best: it stays
    note("stayed " + state());
    os(c, kDisableScheduler);
    const uint32_t suspended = os(c, kSuspendThread, me);  // no switch
    note(std::to_string(suspended) + " " + state());
    const uint32_t resumed = os(c, kResumeThread, me);
    note(std::to_string(resumed) + " " + state());
    os(c, kEnableScheduler);
    os(c, kReschedule);
    note("resumed " + state());
    join(c, kThreadA);  // A runs only now, and wakes no one
    expect("woken or resumed while the scheduler is off, it keeps the CPU",
           {"woken 1/0", "stayed 2/0", "0 1/1", "1 1/0", "resumed 2/0", "alarm-wakes"});
}

// __OSReschedule: outside an interrupt it switches to a higher thread readied while the
// scheduler was off; inside one (the GBA library's SI callback) it leaves the switch to the
// interrupt's end.
void test_reschedule(Cpu& c) {
    create(c, kThreadA, kFnHigh, 7, kStackA, 8);
    os(c, kDisableScheduler);
    os(c, kResumeThread, kThreadA);
    os(c, kEnableScheduler);
    note("enabled");
    os(c, kReschedule);
    note("rescheduled");
    join(c, kThreadA);
    create(c, kThreadA, kFnHigh, 9, kStackA, 8);
    os(c, kSetInterruptHandler, 19, kFnRescheduler);
    os(c, kUnmaskInterrupts, 0x80000000u >> 19);
    const uint32_t was = os(c, kDisableInterrupts);
    billy::raise_interrupt(19);
    os(c, kRestoreInterrupts, was);  // arrives here
    note("back");
    join(c, kThreadA);
    os(c, kMaskInterrupts, 0x80000000u >> 19);
    expect("__OSReschedule switches to a readied higher thread, and leaves it to an interrupt's end inside one",
           {"enabled", "high 7", "rescheduled", "handler-done", "high 9", "back"});
}

void test_cancellation(Cpu& c) {
    // The native thread must keep its object alive while it unwinds even if
    // the guest address is reused at once.
    for (int i = 0; i < 64; ++i) {
        create(c, kThreadA, kFnCancelled, 0, kStackA, 8);
        os(c, kResumeThread, kThreadA);
        os(c, kCancelThread, kThreadA);
        create(c, kThreadA, kFnHigh, 5, kStackA, 8);
        os(c, kResumeThread, kThreadA);
        join(c, kThreadA);
    }
    std::vector<std::string> expected;
    for (int i = 0; i < 64; ++i) { expected.push_back("cancel-me"); expected.push_back("high 5"); }
    expect("cancelled threads' addresses can be reused immediately", expected);
}

// A thread queue as the guest sees it while threads sleep on it (head +0, tail +4, each sleeper's
// links at +0x2E0 and +0x2E4, the queue at +0x2DC, the priority at +0x2D0): by priority, a
// suspended sleeper last at priority 32, a sleeper given another priority moved, and all of it
// empty again once they are woken.
void test_queue_structure(Cpu& c) {
    constexpr uint32_t kThreadC = 0x80100800u, kStackC = 0x80128000u, kQueue2 = 0x80130280u;
    const auto order = [](uint32_t queue) {
        std::string out;
        uint32_t prev = 0;
        for (uint32_t t = rt::peek32(queue); t; prev = t, t = rt::peek32(t + 0x2E0)) {
            if (rt::peek32(t + 0x2E4) != prev || rt::peek32(t + 0x2DC) != queue) return out + "broken";
            out += t == kThreadA ? "A" : t == kThreadB ? "B" : t == kThreadC ? "C" : "?";
        }
        return rt::peek32(queue + 4) == prev ? out : out + " bad-tail";
    };
    const auto prio = [](uint32_t t) { return std::to_string(rt::peek32(t + 0x2D0)); };
    os(c, kInitThreadQueue, kQueue2);
    create(c, kThreadA, kFnSleeper, kQueue2, kStackA, 12);
    create(c, kThreadB, kFnSleeper, kQueue2, kStackB, 8);
    create(c, kThreadC, kFnSleeper, kQueue2, kStackC, 12);
    os(c, kResumeThread, kThreadA);  // each above main: runs at once, and sleeps
    os(c, kResumeThread, kThreadB);
    os(c, kResumeThread, kThreadC);
    note(order(kQueue2));  // B (8) first; A and C (12) in the order they came
    os(c, kSuspendThread, kThreadB);
    note(order(kQueue2) + " " + prio(kThreadB) + " " + std::to_string(os(c, kGetThreadPriority, kThreadB)));
    os(c, kResumeThread, kThreadB);
    note(order(kQueue2) + " " + prio(kThreadB));
    os(c, kSetThreadPriority, kThreadC, 4);
    note(order(kQueue2));
    os(c, kWakeupThread, kQueue2);  // all three run before this returns (C, B, A)
    note(order(kQueue2).empty() && rt::peek32(kQueue2 + 4) == 0 && rt::peek32(kThreadA + 0x2E0) == 0 && rt::peek32(kThreadB + 0x2E4) == 0
             ? "empty"
             : "left " + order(kQueue2));
    join(c, kThreadA), join(c, kThreadB), join(c, kThreadC);
    expect("a thread queue's head, tail and links follow its sleepers, in the OS's order",
           {"sleeps", "sleeps", "sleeps", "BAC", "ACB 32 8", "BAC 8", "CBA", "woke", "woke", "woke", "empty"});

    // The same queue named by its uncached address is the one queue.
    create(c, kThreadA, kFnSleeper, 0xC0000000u | (kQueue2 & 0x01FFFFFFu), kStackA, 12);
    os(c, kResumeThread, kThreadA);
    note(rt::peek32(kQueue2) == kThreadA ? "on it" : "not on it");
    os(c, kWakeupThread, kQueue2);
    join(c, kThreadA);
    expect("a sleeper on a queue's uncached address is woken by its cached one", {"sleeps", "on it", "woke"});
}

// A new thread's context, as OSInitContext makes it: its entry (SRR0), stack, argument, return
// to OSExitThread, MSR; and a detached thread's exit value is left as it was.
// The scheduler's structures in guest memory as the SDK lays them out (GEZE8P's places, builds.cpp):
// the run queues and their bits, the current thread, the alarm queue.
void test_published_structures(Cpu& c) {
    constexpr uint32_t kRunQueue = 0x80286E98u, kBits = 0x802C5D88u, kHint = 0x802C5D8Cu, kAlarmQueue = 0x802C5D00u;
    const uint32_t main_thread = os(c, kGetCurrentThread);
    note(main_thread && rt::peek32(0x800000E4u) == main_thread ? "main is current" : "no current thread");
    create(c, kThreadA, kFnNothing, 0, kStackA, 20);
    create(c, kThreadB, kFnNothing, 0, kStackB, 20);
    os(c, kResumeThread, kThreadA), os(c, kResumeThread, kThreadB);  // both below main: ready, not run
    const uint32_t q = kRunQueue + 20 * 8;
    note(rt::peek32(q) == kThreadA && rt::peek32(q + 4) == kThreadB && rt::peek32(kThreadA + 0x2E0) == kThreadB &&
                 rt::peek32(kThreadB + 0x2E4) == kThreadA && rt::peek32(kThreadA + 0x2DC) == q && rt::peek32(kThreadB + 0x2DC) == q
             ? "run queue 20: A, B"
             : "run queue 20 wrong");
    note((rt::peek32(kBits) & (0x80000000u >> 20)) && rt::peek32(kHint) == 1 ? "bit 20 set, hint set" : "bits wrong");
    join(c, kThreadA), join(c, kThreadB);
    note(rt::peek32(q) == 0 && rt::peek32(q + 4) == 0 && !(rt::peek32(kBits) & (0x80000000u >> 20)) ? "run queue 20 empty"
                                                                                                    : "run queue 20 not empty");

    // Two alarms: the queue in time order, each linked by the address it was set by.
    const uint64_t ms = billy::kTimerHz / 1000;
    constexpr uint32_t kAlarmB = kAlarm + 0x40;
    for (const auto& [alarm, ticks] : {std::pair{kAlarm, 300 * ms}, std::pair{kAlarmB, 200 * ms}}) {
        os(c, kCreateAlarm, alarm);
        c.r[3] = alarm, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(ticks), c.r[7] = kFnCancelledAlarm;
        rt::call(c, kSetAlarm);
    }
    note(rt::peek32(kAlarmQueue) == kAlarmB && rt::peek32(kAlarmQueue + 4) == kAlarm && rt::peek32(kAlarmB + 0x14) == kAlarm &&
                 rt::peek32(kAlarm + 0x10) == kAlarmB && rt::peek32(kAlarmB + 0x10) == 0 && rt::peek32(kAlarm + 0x14) == 0
             ? "alarm queue: B, A"
             : "alarm queue wrong");
    os(c, kCancelAlarm, kAlarmB);
    note(rt::peek32(kAlarmQueue) == kAlarm && rt::peek32(kAlarmQueue + 4) == kAlarm && rt::peek32(kAlarm + 0x10) == 0 ? "alarm queue: A"
                                                                                                                       : "alarm queue wrong");
    os(c, kCancelAlarm, kAlarm);
    note(rt::peek32(kAlarmQueue) == 0 && rt::peek32(kAlarmQueue + 4) == 0 ? "alarm queue empty" : "alarm queue not empty");

    // Every thread asleep: no current thread, the idle loop's context, as an interrupt then finds them.
    os(c, kCreateAlarm, kAlarm);
    c.r[3] = kAlarm, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(2 * ms), c.r[7] = kFnIdleLook;
    rt::call(c, kSetAlarm);
    os(c, kSleepThread, kSleepQueue);
    note(rt::peek32(0x800000E4u) == main_thread && rt::peek32(0x800000D4u) == main_thread ? "main is current again" : "current wrong");
    expect("the run queues, the current thread and the alarm queue are in guest memory as the OS keeps them",
           {"main is current", "run queue 20: A, B", "bit 20 set, hint set", "run queue 20 empty", "alarm queue: B, A", "alarm queue: A",
            "alarm queue empty", "no current thread", "idle context", "main is current again"});
}

void test_new_thread(Cpu& c) {
    std::memset(rt::guest_ptr(kThreadA), 0xA5, 0x2C8);
    create(c, kThreadA, kFnHigh, 77, kStackA, 8);
    const auto word = [](uint32_t at) { return rt::peek32(kThreadA + at); };
    note(word(0x198) == kFnHigh && word(4) == kStackA - 8 && word(12) == 77 && word(0x84) == kExitThread && (word(0x19C) & ~0x900u) == 0x9032u &&
                 word(0) == 0 && word(0x80) == 0 && word(0x88) == 0
             ? "context"
             : "bad context");
    os(c, kResumeThread, kThreadA);
    join(c, kThreadA);
    create(c, kThreadA, kFnHigh, 5, kStackA, 8, true);  // detached: runs and ends at once
    os(c, kResumeThread, kThreadA);
    note("state " + std::to_string(rt::peek16(kThreadA + 0x2C8)) + (rt::peek32(kThreadA + 0x2D8) == 0xFFFFFFFFu ? " value -1" : " value set"));
    // An alarm cancelled through the other view of memory doesn't fire.
    os(c, kCreateAlarm, kAlarm2);
    c.r[3] = kAlarm2, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(billy::kTimerHz / 1000), c.r[7] = kFnCancelledAlarm;
    rt::call(c, kSetAlarm);
    os(c, kCancelAlarm, 0xC0000000u | (kAlarm2 & 0x01FFFFFFu));
    lifted_loop(c, 5);
    // An interrupt whose handler was taken away is dropped, as the OS's dispatcher drops it.
    os(c, kSetInterruptHandler, 18, 0);
    os(c, kUnmaskInterrupts, 0x80000000u >> 18);
    const uint32_t was = os(c, kDisableInterrupts);
    billy::raise_interrupt(18);
    os(c, kRestoreInterrupts, was);
    os(c, kMaskInterrupts, 0x80000000u >> 18);
    note("dropped");
    expect("a new thread's context, a detached thread's exit value, an alarm cancelled uncached, a handler-less interrupt",
           {"context", "high 77", "high 5", "state 0 value -1", "dropped"});
}

// An alarm's handler cancels the thread it interrupted: the thread ends once the interrupt is over
// (its joiner reads -1), and interrupts go on being delivered after it.
void test_cancel_from_interrupt(Cpu& c) {
    create(c, kThreadA, kFnCancelledByAlarm, 0, kStackA, 8);
    os(c, kResumeThread, kThreadA);  // above main: it runs at once, until the alarm's handler cancels it
    const uint32_t value = join(c, kThreadA);
    note(value == 0xFFFFFFFFu ? "joined -1" : "joined " + std::to_string(value));
    os(c, kCreateAlarm, kAlarm);
    c.r[3] = kAlarm, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(billy::kTimerHz / 1000), c.r[7] = kFnWhichAlarm;
    rt::call(c, kSetAlarm);
    lifted_loop_until(c, "alarm A");
    expect("a thread cancelled by an interrupt's handler ends when the interrupt is over; interrupts go on",
           {"looping", "alarm-cancels", "handler-done", "joined -1", "alarm A"});
}

// Alarms due together (no safe point came between their times) fire in the order of their times,
// as the OS's alarm queue has them, whatever their addresses.
void test_alarm_order(Cpu& c) {
    const uint64_t ms = billy::kTimerHz / 1000;
    constexpr uint32_t kAlarmB = kAlarm + 0x40;
    const auto set = [&](uint32_t alarm, uint64_t ticks) {
        os(c, kCreateAlarm, alarm);
        c.r[3] = alarm, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(ticks), c.r[7] = kFnWhichAlarm;
        rt::call(c, kSetAlarm);
    };
    const uint32_t was = os(c, kDisableInterrupts);
    set(kAlarm, 3 * ms);
    set(kAlarmB, 2 * ms);  // the later address, the earlier time
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    os(c, kRestoreInterrupts, was);  // both arrive here
    expect("alarms due together fire in their times' order", {"alarm B", "alarm A"});
}

void test_alarm_and_sleep(Cpu& c) {
    // OSInitAlarm (Billy Hatcher's EXI code calls it again) leaves the alarms working. An
    // alarm in 5 ms wakes main, asleep on a thread queue with nothing else to run: its
    // handler runs while every thread waits, as an interrupt. One cancelled never fires.
    const uint64_t ms = billy::kTimerHz / 1000;
    os(c, kInitAlarm);
    const auto t0 = std::chrono::steady_clock::now();
    os(c, kCreateAlarm, kAlarm);
    os(c, kCreateAlarm, kAlarm2);
    c.r[3] = kAlarm2, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(2 * ms), c.r[7] = kFnCancelledAlarm;
    rt::call(c, kSetAlarm);
    c.r[3] = kAlarm, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(5 * ms), c.r[7] = kFnWake;
    rt::call(c, kSetAlarm);
    note(rt::peek32(kAlarm) == kFnWake ? "armed" : "not armed");
    os(c, kCancelAlarm, kAlarm2);
    note(rt::peek32(kAlarm2) == 0 ? "cancelled" : "still armed");
    os(c, kInitAlarm);
    os(c, kSleepThread, kSleepQueue);
    const auto took = std::chrono::steady_clock::now() - t0;
    note("slept");
    note(took >= std::chrono::milliseconds(5) ? "on time" : "early");
    note(rt::peek32(kAlarm) == 0 ? "disarmed" : "armed");  // a one-shot alarm clears its handler
    expect("an alarm fires while every thread waits, on time, and wakes the sleeper; a cancelled one doesn't",
           {"armed", "cancelled", "alarm-wakes", "slept", "on time", "disarmed"});
}

// Interrupts by the OS's numbers: a handler runs with interrupts off at the
// next safe point; while the CPU has them off it waits; one the OS has masked
// is held until it's unmasked, as the hardware's line stays up.
void test_interrupts(Cpu& c) {
    os(c, kSetInterruptHandler, 19, kFnInterrupt);
    os(c, kSetInterruptHandler, 7, kFnInterrupt);
    os(c, kUnmaskInterrupts, 0x80000000u >> 19);
    const uint32_t was = os(c, kDisableInterrupts);
    billy::raise_interrupt(19);
    note("raised");
    os(c, kRestoreInterrupts, was);  // arrives here
    billy::raise_interrupt(7);        // masked since OSInit
    os(c, kRestoreInterrupts, 1);
    note("masked");
    note(os(c, kUnmaskInterrupts, 0x80000000u >> 7) == (0xFFFFFFE0u & ~(0x80000000u >> 19)) ? "mask-was-right" : "mask-was-wrong");
    os(c, kRestoreInterrupts, 1);
    note(os(c, kMaskInterrupts, 0x80000000u >> 7) & (0x80000000u >> 7) ? "still-masked" : "unmasked");
    expect("interrupts wait for the CPU's enable and the OS's mask", {"raised", "interrupt 19 off", "masked", "mask-was-right", "interrupt 7 off", "unmasked"});
}

// Safe points in lifted loops (poll_point, with the poll clock): an alarm
// that readies a higher thread switches to it inside a loop that calls
// nothing; not while interrupts are off, nor inside a handler that loops.
void test_safe_points(Cpu& c) {
    const uint64_t ms = billy::kTimerHz / 1000;
    const auto alarm_in = [&](uint64_t ticks, uint32_t handler) {
        os(c, kCreateAlarm, kAlarm);
        c.r[3] = kAlarm, c.r[4] = 0, c.r[5] = 0, c.r[6] = static_cast<uint32_t>(ticks), c.r[7] = handler;
        rt::call(c, kSetAlarm);
    };
    create(c, kThreadA, kFnHigh, 7, kStackA, 8);
    alarm_in(3 * ms, kFnResumeA);
    note("looping");
    lifted_loop_until(c, "high 7");
    note("loop-done");
    join(c, kThreadA);
    expect("a loop's back edge is a safe point: an alarm's thread runs inside it", {"looping", "high 7", "loop-done"});

    create(c, kThreadA, kFnHigh, 8, kStackA, 8);
    const uint32_t was = os(c, kDisableInterrupts);
    alarm_in(3 * ms, kFnResumeA);
    lifted_loop(c, 30);
    note("loop-done");
    os(c, kRestoreInterrupts, was);  // the alarm arrives here
    note("restored");
    join(c, kThreadA);
    expect("with interrupts off, a loop takes nothing", {"loop-done", "high 8", "restored"});

    create(c, kThreadA, kFnHigh, 9, kStackA, 8);
    alarm_in(3 * ms, kFnLoopingHandler);
    note("looping");
    lifted_loop_until(c, "high 9");
    note("loop-done");
    join(c, kThreadA);
    expect("a handler's loop switches nothing: the thread it readied runs after it",
           {"looping", "handler-done", "high 9", "loop-done"});
}

// A handler that suspends the thread it interrupted, or puts it to sleep: the handler runs to its
// end, and only then does another thread run (OSSuspendThread, OSSleepThread).
void test_interrupt_thread_calls(Cpu& c) {
    create(c, kThreadA, kFnResumeCaller, os(c, kGetCurrentThread), kStackA, 20);
    os(c, kResumeThread, kThreadA);
    billy::post_interrupt([](Cpu& cc) {
        os(cc, kSuspendThread, os(cc, kGetCurrentThread));
        note("handler-returned");
    });
    os(c, kRestoreInterrupts, 1);  // arrives here
    note("back");
    join(c, kThreadA);
    expect("a thread suspended by an interrupt's handler stops as the handler ends", {"handler-returned", "resumer", "back"});

    create(c, kThreadA, kFnWake, 0, kStackA, 20);
    os(c, kResumeThread, kThreadA);
    billy::post_interrupt([](Cpu& cc) {
        os(cc, kSleepThread, kSleepQueue);
        note("handler-returned");
    });
    os(c, kRestoreInterrupts, 1);
    note("back");
    join(c, kThreadA);
    expect("a thread put to sleep by an interrupt's handler sleeps as the handler ends", {"handler-returned", "alarm-wakes", "back"});
}

// SRAM's settings, as the game reads and writes them.
void test_sram(Cpu& c) {
    note(std::to_string(os(c, kGetSoundMode)));  // stereo: set_console's
    os(c, kSetSoundMode, 0);
    note(std::to_string(os(c, kGetSoundMode)));
    const uint32_t sram = os(c, kLockSram);
    note(billy::interrupts_enabled() ? "on" : "off");  // off while it's locked
    note(os(c, kLockSram) == 0 ? "locked" : "locked twice");
    // The checksum pair is over the four words from +0xC: the flags changed, so did it.
    uint16_t sum = 0, inverse = 0;
    for (uint32_t a = sram + 0x0C; a < sram + 0x14; a += 2) sum = uint16_t(sum + rt::peek16(a)), inverse = uint16_t(inverse + uint16_t(~rt::peek16(a)));
    note(sum == rt::peek16(sram) && inverse == rt::peek16(sram + 2) ? "checksum" : "bad checksum");
    os(c, kUnlockSram, 0);
    note(billy::interrupts_enabled() ? "on" : "off");
    expect("SRAM: the sound mode, the lock, the checksum", {"1", "0", "off", "locked", "checksum", "on"});
}

// What only the European disc's SDK has: the language and the 60 Hz mode, as set_console was told
// (main's --pal-sram).
void test_pal_sram(Cpu& c, unsigned language, unsigned expected) {
    note(std::to_string(os(c, kGetLanguage)));
    note(std::to_string(os(c, kGetEuRgb60)));
    os(c, kSetEuRgb60, 0);
    note(std::to_string(os(c, kGetEuRgb60)));
    note(std::to_string(os(c, kGetLanguage)));
    const std::string answer = std::to_string(expected), what = "SRAM: the European disc's language " + std::to_string(language) + " and 60 Hz";
    expect(what.c_str(), {answer, "1", "0", answer});
}

// OSTicksToCalendarTime and OSGetTime: dates from the time base, which
// counts from 1 January 2000 local time as on the console.
std::string calendar(Cpu& c, int64_t ticks) {
    c.r[3] = static_cast<uint32_t>(uint64_t(ticks) >> 32), c.r[4] = static_cast<uint32_t>(ticks), c.r[5] = kCalendar;
    rt::call(c, kTicksToCalendarTime);
    char out[96];
    const auto f = [](unsigned i) { return static_cast<int>(rt::peek32(kCalendar + 4 * i)); };
    std::snprintf(out, sizeof out, "%04d-%02d-%02d %02d:%02d:%02d.%03d%03d wday %d yday %d", f(5), f(4) + 1, f(3), f(2),
                  f(1), f(0), f(8), f(9), f(6), f(7));
    return out;
}

// The game's start-up times one step of the AI's sample counter at 32 and at 48 kHz, interrupts off,
// and does it again until the two are the right few microseconds apart (the audio library's set-up).
// A polling loop that slept a millisecond saw each step late: on Linux, whose sleeps end evenly, it
// went on for good, a black window. Whether the loop sees most steps on time, and gets out.
void test_counter_timing(Cpu& c) {
    billy::set_interrupts_enabled(false);
    const auto step = [&](unsigned rate) {
        billy::g_counter_rate = rate, billy::g_counter_from = rt::time_base();
        while (billy::counter_now() == 0) billy::poll_loop(c);
        return rt::time_base();
    };
    int tries = 0, right = 0;
    for (; tries < 400 && right < 20; ++tries) {
        const uint64_t at32 = step(32000), at48 = step(48000);
        const double us = double(at48 - at32) * 1e6 / double(billy::kTimerHz);
        right += us < 28.5 || (us >= 34.5 && us < 39.0);
    }
    billy::g_counter_rate = 0;
    billy::set_interrupts_enabled(true);
    if (right < 20) {
        std::printf("FAIL the sample counter's steps are seen late: %d of %d timings right\n", right, tries);
        ++g_failures;
    } else {
        std::printf("ok   the sample counter's steps are seen on time (%d of %d timings)\n", right, tries);
    }
}

void test_calendar(Cpu& c) {
    const int64_t s = int64_t(billy::kTimerHz), day = s * 86400;
    note(calendar(c, 0));
    note(calendar(c, -1 * s));  // a second before: 1999
    // 2024-02-29 (a leap day) 13:45:30.250128 (128 us is exactly 7776 ticks): 8825 days after 2000-01-01
    note(calendar(c, 8825 * day + (13 * 3600 + 45 * 60 + 30) * s + s / 4 + s * 128 / 1000000));
    note(calendar(c, 9819 * day));  // 2026-11-19
    expect("OSTicksToCalendarTime: dates, weekdays, leap days, before 2000",
           {"2000-01-01 00:00:00.000000 wday 6 yday 0", "1999-12-31 23:59:59.000000 wday 5 yday 364",
            "2024-02-29 13:45:30.250128 wday 4 yday 59", "2026-11-19 00:00:00.000000 wday 4 yday 322"});

    // The time base is the PC's local date and time.
    rt::call(c, kGetTime);
    const int64_t now = static_cast<int64_t>(uint64_t(c.r[3]) << 32 | c.r[4]);
    const std::string got = calendar(c, now).substr(0, 16);  // to the minute
    // To the minute, allowing the guest clock to trail the PC's by up to two
    // (a slow runner, or a minute that turns between the two readings).
    const std::time_t t = std::time(nullptr);
    char want[32];
    bool match = false;
    for (std::time_t back = 0; back <= 120 && !match; back += 60) {
        const std::time_t then = t - back;
        char minute[32];
        std::strftime(minute, sizeof minute, "%Y-%m-%d %H:%M", std::localtime(&then));
        if (back == 0) std::memcpy(want, minute, sizeof want);
        match = got == minute;
    }
    note(match ? "today" : got + " but it's " + want);
    expect("OSGetTime is the local date and time", {"today"});
    billy::g_step_time = 0x123456789ull;  // (dsp.cpp's answer to a loop timing the sound chip)
    rt::call(c, kGetTime);
    note(c.r[3] == 1 && c.r[4] == 0x23456789u ? "the step's" : "the clock's");
    billy::g_step_time = 0;
    expect("OSGetTime tells a loop timing the sample counter when it stepped", {"the step's"});
}

// The memory map as lifted code reaches it (cpu.hpp's loads and stores): the
// locked cache is plain memory of its own, the uncached mirror is MEM1 again,
// and both take any access size.
void test_memory_map(Cpu& c) {
    using namespace qilin::rt;
    char line[96];
    write32(c, 0xE0000010u, 0x11223344u);  // the locked cache
    write16(c, 0xE0003FFEu, 0xBEEFu);      // its last two bytes
    write8(c, 0xE0000014u, 0x5Au);
    std::snprintf(line, sizeof line, "%08X %04X %02X %02X", read32(c, 0xE0000010u), read16(c, 0xE0003FFEu), read8(c, 0xE0000014u),
                  read8(c, 0xE0000011u));
    note(line);
    write32(c, 0x80001000u, 0xCAFEF00Du);  // MEM1, read back through its uncached mirror
    write32(c, 0xC0001004u, 0x01020304u);  // and written through it
    std::snprintf(line, sizeof line, "%08X %08X %04X", read32(c, 0xC0001000u), read32(c, 0x80001004u), read16(c, 0xC0001006u));
    note(line);
    expect("the locked cache and the uncached mirror are plain memory", {"11223344 BEEF 5A 22", "CAFEF00D 01020304 0304"});
}

}  // namespace

int main(int argc, char** argv) {
    qilin::set_running_build(qilin::pinned_build());  // (the places of GEZE8P, the build these tests are written for: builds.cpp)
    // --pal-sram <language>: the European release, with GEZE8P's places and the three its SDK has of its own.
    static qilin::Build pal;
    static std::vector<qilin::Place> pal_places;
    const bool pal_sram = argc == 3 && std::strcmp(argv[1], "--pal-sram") == 0;
    const unsigned language = pal_sram ? static_cast<unsigned>(std::atoi(argv[2])) : 0;
    if (pal_sram) {
        for (const qilin::Place& p : qilin::pinned_build().places)
            if (p.name != "OSGetProgressiveMode" && p.name != "OSSetProgressiveMode") pal_places.push_back(p);
        pal_places.push_back({"OSGetLanguage", kGetLanguage, true});
        pal_places.push_back({"OSGetEuRgb60Mode", kGetEuRgb60, true});
        pal_places.push_back({"OSSetEuRgb60Mode", kSetEuRgb60, true});
        pal = *qilin::region_for("GEZP8P", 0);
        pal.places = pal_places;
        qilin::set_running_build(pal);
    }
    billy::set_command_line(argc, argv);
    // The addresses here are the replacements' own, by name.
    for (const Named& n : kNamed) {
        bool found = false;
        for (auto list : {billy::thread_replacements(), billy::os_replacements()})
            for (const auto& p : list) found |= p.address == n.address && std::strcmp(p.name, n.name) == 0;
        if (!found) {
            std::printf("FAIL %s isn't replaced at %08X\n", n.name, n.address);
            ++g_failures;
        }
    }
    // Every OS function the tests call is a replacement in the real build.
    static std::vector<rt::ReplacedEntry> replaced;
    for (auto list : {billy::thread_replacements(), billy::os_replacements()})
        for (const auto& p : list) replaced.push_back({p.address, "test", false});
    std::ranges::sort(replaced, {}, &rt::ReplacedEntry::address);
    static std::vector<rt::FunctionEntry> functions(std::begin(kFunctions), std::end(kFunctions));
    std::ranges::sort(functions, {}, &rt::FunctionEntry::address);
    rt::init({functions, replaced});
    rt::provide(billy::thread_replacements());
    rt::provide(billy::os_replacements());
    rt::set_poll(billy::poll_point);  // as the game's hardware layer does (hw.cpp)
    billy::start_poll_clock();

    static Cpu main_cpu = rt::new_cpu();
    main_cpu.r[1] = 0x80180000u;
    billy::init_threads(main_cpu);
    // OSInit, with the little of low memory it reads: an empty BI2.
    rt::poke32(0x800000F4u, kBi2);
    billy::set_console(language, true, false, pal_sram);
    Cpu& c = main_cpu;
    rt::call(c, kOSInit);
    if (pal_sram) {
        test_pal_sram(c, language, language < 5 ? language : 0);  // (5, Dutch, isn't on the disc: its default)
        std::printf("%s\n", g_failures ? "FAILED" : "all passed");
        std::fflush(nullptr);
        std::_Exit(g_failures ? 1 : 0);
    }

    // The game's way out, OSResetSystem: a hot reset to the console's menu
    // closes the program; a restart starts it again with the same command line.
    // Each is a ctest of its own (CMakeLists.txt): the first must exit cleanly,
    // the second must come back and pass.
    if (const char* mode = std::getenv("THREADS_TEST_LEAVE")) {
        if (std::strcmp(mode, "shutdown") == 0) {
            rt::poke32(kResetInfo, kFnReset), rt::poke32(kResetInfo + 4, 127);
            os(c, kRegisterResetFunction, kResetInfo);
            os(c, kResetSystem, 1, 0, 1);
        }
        if (std::strcmp(mode, "restart") == 0) {
#if defined(_WIN32)
            _putenv("THREADS_TEST_LEAVE=restarted");
#else
            setenv("THREADS_TEST_LEAVE", "restarted", 1);
#endif
            os(c, kResetSystem, 0, 0, 0);
        }
        if (std::strcmp(mode, "restarted") == 0) {
            std::printf("ok   OSResetSystem started the program again\n");
            // A restart's code, as the OS's reboot parameters give it: the top bit, then the code (0).
            if (os(c, kGetResetCode) != 0x80000000u) {
                std::printf("FAIL OSGetResetCode after a restart: %08X, not 80000000\n", c.r[3]);
                ++g_failures;
            }
        }
    } else if (os(c, kGetResetCode) != 0) {
        std::printf("FAIL OSGetResetCode at a cold start: %08X, not 0\n", c.r[3]);
        ++g_failures;
    }
    test_preemption(c);
    test_thread_queue(c);
    test_set_priority(c);
    test_suspend(c);
    test_exit(c);
    test_cancel_ended(c);
    test_scheduler_off(c);
    test_scheduler_off_self(c);
    test_reschedule(c);
    test_cancellation(c);
    test_cancel_from_interrupt(c);
    test_queue_structure(c);
    test_published_structures(c);
    test_new_thread(c);
    test_alarm_and_sleep(c);
    test_alarm_order(c);
    test_interrupts(c);
    test_safe_points(c);
    test_interrupt_thread_calls(c);
    test_sram(c);
    test_counter_timing(c);
    test_calendar(c);
    test_memory_map(c);

    constexpr uint32_t font = 0x81000000u, yay0 = 0x59617930u;
    for (const auto& [offset, size] : {std::pair{0x1AFF00u, 0x4D000u}, std::pair{0x1FCF00u, 0x3000u}}) {
        rt::poke8(font + size - 1, 0xFF);
        if (os(c, kReadRom, font, size, offset) != 1 || rt::peek32(font) != yay0 || *rt::guest_ptr(font + size - 1) != 0) {
            std::printf("FAIL the font window at %06X did not return a padded Yay0 image\n", offset);
            ++g_failures;
        }
    }
    // (In one line: ctest's expression for it, reaching over all the lines in between, hung when the test failed.)
    const char* const left = std::getenv("THREADS_TEST_LEAVE");
    const bool restarted = left && std::strcmp(left, "restarted") == 0;
    std::printf("%s%s\n", g_failures ? "FAILED" : "all passed", restarted ? " after OSResetSystem started the program again" : "");
    std::fflush(nullptr);
    std::_Exit(g_failures ? 1 : 0);  // other guest threads are parked on host threads
}
