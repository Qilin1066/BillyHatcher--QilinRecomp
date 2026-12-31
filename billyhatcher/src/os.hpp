// What the replacements share: the interrupt model and calls into guest code.
//
// The guest's interrupt handlers (a DVD read finishing, an alarm, the
// retrace) run its callbacks on whichever thread was interrupted, with
// interrupts off. Here, completions are queued and delivered at safe points:
// whenever the guest enables interrupts, and inside every replacement that
// waits or polls. Only replaced calls can see a delivery, and each one is
// entered with the guest's registers written back, which makes a delivery the
// same as an interrupt arriving at that instruction.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

#include "qilin/rt/system.hpp"

namespace billy {

// Run just before the program ends without destructors (the game leaving,
// a reset, the window closing): main.cpp saves the pipeline cache there.
inline void (*g_before_exit)() = nullptr;
// The same for the sound dump (BILLY_AUDIO_DUMP, dsp_trace.cpp): its WAV header finished, as the
// atexit it registered never runs past std::_Exit (up to 5 s of sound were left out of the header).
inline void (*g_before_exit_audio)() = nullptr;
// The same for the files written in play on the file thread (the settings, an F9 capture, an F12
// screenshot): main.cpp waits for them there, so a change or a capture asked for just before isn't lost.
inline void (*g_before_exit_files)() = nullptr;
inline void before_exit() {
    if (g_before_exit) g_before_exit();
    if (g_before_exit_audio) g_before_exit_audio();
    if (g_before_exit_files) g_before_exit_files();
}
// Run as the program starts itself again (restart.cpp), after before_exit: main.cpp lets go of
// the data folder's lock there, which the new process waits for.
inline void (*g_before_restart)() = nullptr;

// The refresh of the display the window is on, in Hz (0 when unknown or
// without vsync), and whether the retraces are locked to it: for the F3 overlay.
inline std::atomic<double> g_display_hz{0};
// The phone or tablet saves its battery (host/power_saving.hpp; looked at every five seconds).
inline std::atomic<bool> g_saves_power{false};

// Queue an interrupt's work; it runs with interrupts off, at the next safe point.
void post_interrupt(std::function<void(qilin::rt::Cpu&)> work);
// A source of timed interrupts (the retrace, alarms): `poll` is called at
// every safe point to post whatever has come due by the host clock;
// `deadline` says when the next one is due (UINT64_MAX: none), so a wait with
// every thread blocked knows how long to sleep. `exact`: with every thread
// blocked, its deadline is met to within tens of microseconds (idle_sleep's
// on_time: the retrace that paces frames, the game's alarms); the others (a
// DMA's end, a sample of the pads) may then come as late as the OS's timer
// slack, which spares a core the yielding before each. (A lifted loop polling
// the hardware, poll_loop, meets every deadline on time: it may be timing it.)
void add_timer_source(std::function<void()> poll, std::function<uint64_t()> deadline, bool exact = false);
uint64_t next_timer_deadline();
uint64_t next_timer_deadline(bool& exact);  // and whether the soonest is an exact one's
// (It also publishes that deadline to the poll clock: start_poll_clock.)
// Sleep up to `ns` while every guest thread waits, or until another host
// thread calls wake_idle because it has something for a timer source to
// post (the GPU thread, reaching a draw-done command). `on_time`: the end is a
// timer's deadline (a retrace), so it is met to within tens of microseconds:
// the OS sleeps until shortly before it, and the rest is spent yielding.
// Otherwise the end is only an upper bound and the OS's timer slack is fine.
void idle_sleep(uint64_t ns, bool on_time = true);
void wake_idle();
// The time spent in idle_sleep so far (the guest with nothing to run), for the report: the rest is work.
uint64_t idle_time_ns();
// Of that, the time spent yielding just before exact deadlines (a core kept busy), for the report.
uint64_t idle_spin_ns();

// Called when the guest writes WPAR (PPCMtwpar), which resets the write-gather
// pipe; the GPU (gpu.cpp) installs it.
void on_wpar_write(void (*reset)());
// The guest's time base: 40.5 MHz (a quarter of the bus clock), counted from
// 1 January 2000, 00:00 local time as on the console, less the time the game
// spent paused and the stretches the host didn't run it (asleep, stopped in a
// debugger): guest_clock.hpp.
uint64_t time_base();
// A time-base value as the steady clock's (ns since its epoch): what the guest's timers mean on the host.
uint64_t steady_ns_at(uint64_t time_base_value);
// How far the time base has fallen behind the calendar, in its ticks: the time the game's clock
// stood still (the settings menu's pauses, the PC asleep). For what the console stamps with the
// date from its clock chip (a memory card file's time); 0 while nothing was left out.
uint64_t calendar_lag_ticks();
// Tests only (BILLY_SPEED, runs without a window or sound): the guest's clock
// runs `speed` times the host's, and every wait for a guest deadline is that
// much shorter, so a scripted run reaches a stage sooner. The game sees the
// same frames; only the host does their work faster than real time. Set
// before the clock is first read (the boot).
void set_clock_speed(double speed);
// Tests only (BILLY_DETERMINISTIC, runs without a window or sound): the guest's clock is the
// guest's own, so a scripted run shows the same pictures every time. It stands still while the
// game works, but for a fixed step at each reading of it by the game's thread, and moves on only
// when every guest thread waits, straight to the next deadline (the retrace, an alarm, a disc
// read's end); the host then waits until its own clock (times BILLY_SPEED) has caught up, so
// pictures still come at the console's pace. The calendar starts at a fixed date. With it the
// GPU's commands are decoded on the guest's thread (gpu.cpp), the scripts are played where the
// game reads its pads (input.hpp's set_pad_source), and the EFB's depth peeks read far. Set
// before the clock is first read (the boot).
void set_deterministic();
inline std::atomic<bool> g_deterministic{false};  // (set_deterministic's; inline: the tests' builds link no os.cpp)
inline bool deterministic() { return g_deterministic.load(std::memory_order_relaxed); }
// A host thread that runs guest code (the boot's, each guest thread's): its readings of the clock
// are the game's own (set_deterministic's step).
void mark_guest_thread();
// Held while the game's thread waits on another host thread (the drawing thread reaching a
// copy the CPU reads, the recorder's room): the deterministic clock's watchdog doesn't take that
// stillness for a loop spinning on nothing.
inline std::atomic<int> g_det_host_waits{0};
struct DetHostWait {
    DetHostWait() { g_det_host_waits.fetch_add(1, std::memory_order_relaxed); }
    ~DetHostWait() { g_det_host_waits.fetch_sub(1, std::memory_order_relaxed); }
    DetHostWait(const DetHostWait&) = delete;
    DetHostWait& operator=(const DetHostWait&) = delete;
};
// Whether a component cable is plugged in (VIGetDTVStatus): always, as progressive scan is
// always on (vi.cpp, ask_progressive).
inline std::atomic<bool> g_component_cable{true};
// The disc drive's speed against the console's (the menu's Disc speed; dvd.cpp asks it as each read
// starts): 1, 2, 4, 8, or 0 for reads that take only as long as this device does.
inline std::atomic<unsigned> g_disc_speed{1};
// SRAM's sound mode once the game itself changed it (OSSetSoundMode): 0 or 1 once it has, -1
// otherwise. The main loop takes it (exchange with -1) and writes it to the settings file, as the
// console keeps it in SRAM.
inline std::atomic<int> g_game_set_stereo{-1};
// The same for SRAM's EuRGB60 flag (OSSetEuRgb60Mode: a PAL build's 50 or 60 Hz).
inline std::atomic<int> g_game_set_eurgb60{-1};
// The console's reset switch, held or not: the host sets it; the game reads
// it through OSGetResetSwitchState.
inline std::atomic<bool> g_reset_button{false};

// Pausing the game for the settings menu. The main thread asks; the guest's
// running thread parks at the next retrace (vi.cpp), and since only one
// guest thread runs at a time the whole game stands still. The time base
// stops while it's parked, so its clock, alarms and audio go on from where
// they were.
void request_pause(bool on);
// The same, asked ahead for the first retrace once the game has set `frames` frame buffers
// (frame_count): taken on the game's own thread (vi.cpp, take_pause_at), so a deterministic run
// parks on the same frame every run, whatever the host's timing (a scripted menu's open@).
void request_pause_at(uint32_t frames);
bool take_pause_at(uint32_t frames);  // the guest's retrace: true (once) when that pause is due
// The same for the app in the background (iPadOS: main.cpp), a reason of its
// own: the game stays parked until none asks.
void request_background_pause(bool on);
// And for the window without the focus ([display] pause_unfocused).
void request_focus_pause(bool on);
bool game_parked();
void park_if_requested();  // the guest's thread, at each retrace
// Days since 1970-01-01 of a Gregorian date, and back.
int64_t days_from_civil(int64_t y, unsigned m, unsigned d);
void civil_from_days(int64_t days, int64_t& y, unsigned& m, unsigned& d);

// Start the program again with its original command line (the game's reset).
// main sets it up; it doesn't return. `reset_code` is what OSGetResetCode answers in the
// program started (0: as after a cold boot), carried to it in the environment variable below;
// an Android or iPad app, opened again by the player, starts cold.
void set_command_line(int argc, char** argv);
[[noreturn]] void restart_program(uint32_t reset_code = 0);
inline constexpr const char* kResetCodeVariable = "BILLY_RESET_CODE";  // (hexadecimal)
inline constexpr uint64_t kTimerHz = 40500000;
// A safe point: run what's queued if interrupts are on, then switch threads
// if that woke one of higher priority (threads.cpp).
void deliver_interrupts(qilin::rt::Cpu& c);
// The same, for the game's own OSRestoreInterrupts and OSEnableInterrupts, which come in their
// thousands (each small call on a voice of the sound library has one): one look at the clock where
// nothing can have come due, rather than asking every timer source.
void deliver_restored(qilin::rt::Cpu& c);
// What deliver_restored does where it asks no timer source (nothing until it is set).
void set_between_polls(void (*work)());
// The same with interrupts taken as on, without switching: for the wait loop
// that runs while every thread is blocked. True if anything ran.
bool deliver_interrupts_idle(qilin::rt::Cpu& c);
bool has_pending_interrupts();
// The back edge of a lifted poll loop (rt::set_idle): deliver what's due, or
// sleep until the next timed event (a millisecond at most).
void poll_loop(qilin::rt::Cpu& c);
// The watchdog's (main.cpp): the next such pass with interrupts off says so in the log, with the game's threads
// (false: not any more, the game goes on).
void request_masked_poll_report(bool on = true);
// A status the game polls (DVDGetDriveStatus, DVDGetCommandBlockStatus): a safe
// point, and where the same caller asks the same again within a millisecond (`what`:
// the block asked about, or 0), a loop of the game's own waiting on it: poll_loop's
// wait then, not a spin.
void status_poll(qilin::rt::Cpu& c, uint32_t what = 0);
// The back edge of any other lifted loop, when rt::g_poll_due is set
// (rt::set_poll): a safe point like the others, so a loop that calls nothing
// (a file being decompressed, a movie frame decoded) can't hold the sound's
// interrupt back. start_poll_clock's thread sets the flag when the next timer
// deadline the guest's thread published (next_timer_deadline publishes it)
// has come, every millisecond while it stays due undelivered, and 4 ms after
// the last publication in case a timer was set since; BILLY_POLL=ms sets it
// every millisecond instead, BILLY_POLL=0 never.
void poll_point(qilin::rt::Cpu& c);
// A timer due at `t` was just set (an alarm): the poll clock hears of it now
// if it's sooner than what it waits for.
void note_deadline(uint64_t t);
uint64_t poll_point_count();  // how many times it has run (the report's)
uint64_t poll_clock_count();  // how many times the clock has set the flag
void start_poll_clock();
bool interrupts_enabled();
uint32_t interrupt_mask();  // the OS's: bit 31-n set masks interrupt n
void set_interrupts_enabled(bool on);  // a thread switch restores the new thread's
bool in_interrupt();                   // inside an interrupt's work

// Raise OS interrupt `n` (__OS_INTERRUPT_*, listed in os.cpp: 5 audio DMA,
// 6 ARAM, 7 DSP, 9-16 EXI, 17 CP, 18 PE token, 19 PE finish, 20 SI ...): its
// registered handler runs as an interrupt, if unmasked; a masked one is held
// until the OS unmasks it.
void raise_interrupt(uint32_t n);
// Inside an interrupt's work: run OS interrupt `n`'s handler now. False if
// the OS has it masked (nothing ran). For level-triggered sources (the DSP).
bool call_interrupt_handler(qilin::rt::Cpu& c, uint32_t n);

// threads.cpp: after an interrupt's work, switch if it readied a thread of
// higher priority than the one running.
void preempt(qilin::rt::Cpu& c);

// Call guest function `fn` with r3, r4 as if from an interrupt: on a fresh
// frame below the current stack, with every register restored afterwards.
void guest_callback(qilin::rt::Cpu& c, uint32_t fn, uint32_t a0, uint32_t a1);
// The same with r5 too (the serial interface's transfer callbacks: channel, status, context).
void guest_callback(qilin::rt::Cpu& c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2);

// pad.cpp: at each retrace, the serial interface's polling handlers (SIRegisterPollingHandler), as
// the hardware's interrupt for the polled controllers' data calls them once a field.
void si_field(qilin::rt::Cpu& c);

}  // namespace billy
