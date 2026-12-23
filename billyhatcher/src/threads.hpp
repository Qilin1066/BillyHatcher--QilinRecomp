// The thread model (threads.cpp).
#pragma once

#include <cstdint>
#include <span>

#include "qilin/rt/system.hpp"

namespace billy {

// The main thread: the OS's default thread, running on `main_cpu`.
void init_threads(qilin::rt::Cpu& main_cpu);
std::span<const qilin::rt::Provided> thread_replacements();

// Sleep the running thread on a queue (a guest OSThreadQueue's address, or a
// key of the runtime's own below 0x80000000), and wake every thread on one.
void wait_on(qilin::rt::Cpu& c, uint32_t queue);
void wake_all(qilin::rt::Cpu& c, uint32_t queue);

// Development: log every guest thread with its state, priority, what it
// sleeps on and its call stack (the return addresses up its back chain). Call
// from the guest's running thread. BILLY_THREADS=<seconds>[,<seconds>...] does it at
// that much game time (vi.cpp), to see what a game that stands still waits for.
void log_threads();
// OSSetErrorHandler for floating-point exceptions (OS_ERROR_FPE) put in or taken away: every
// thread's floating-point exceptions on or off as the SDK turns them (MSR FE0 and FE1, FPSCR's
// enables `enables` with non-IEEE mode), in its host CPU and in its guest context alike.
void set_fp_exceptions(bool on, uint32_t enables);
// The running thread's guest context (its OSThread), 0 while none runs.
uint32_t current_context();
// How many times the guest CPU has gone from one thread's host thread to another's (the report's).
uint64_t thread_switches();

// Run fn(arg) on a new host thread with a stack big enough for lifted code
// (16 MB), detached.
void run_on_host_thread(void (*fn)(void*), void* arg);

// A guest thread's function returned or it called OSExitThread: hand the guest
// CPU on. Returns once another thread runs; its host thread then ends.
void finish_thread(qilin::rt::Cpu& c, uint32_t value);

}  // namespace billy
