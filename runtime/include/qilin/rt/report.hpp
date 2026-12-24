// Where the runtime's messages go, and what a crash says (system.cpp).
//
// Everything rt::log and rt::fatal print goes to stderr and, once a log file
// is set, to it too: on Windows the game's console closes with it, so the
// file is what's left to read after a crash. A crash the runtime didn't
// catch itself (an access violation, an illegal instruction) is reported by
// install_crash_handler's handler: what happened, and the guest's registers
// and call stack on the thread it happened on.
#pragma once

#include <cstdint>
#include <cstdio>

namespace qilin::rt {

struct Cpu;

// Mirror the messages to `file` (open for writing; nullptr: stderr only). What was said before
// is written to the old file first.
void set_log_file(std::FILE* file);
// Lines are queued and written by threads of their own (system.cpp): this waits (two seconds at
// most for each outlet) for what was said so far to be written and flushed. Before std::_Exit,
// which skips atexit.
void flush_log();
// The guest CPU this host thread runs (for a crash's call stack).
void set_thread_cpu(Cpu* c);
Cpu* thread_cpu();
// The log file's path, named after a fatal error or crash.
void set_log_path(const char* path);
// The game and its version ("<the game> QilinRecomp <version>"), once at the start: kept with
// the platform after it ("<the game> QilinRecomp <version> (Linux x86-64)"), the log's first line,
// and named in a fatal error's and a crash's report: a report sent on its own says which build it
// came from.
void set_build(const char* text);
// That line (nullptr before set_build).
const char* build();
// What this runtime was compiled for: "<OS> <arch>" ("Windows x86-64", "macOS ARM64").
const char* platform();
// Report a crash: `what`, then this thread's guest registers and call stack.
void report_crash(const char* what);
// For a crash report: the guest function whose lifted code holds this host code address, judged by
// the nearest lifted function at or below it (0: it isn't in lifted code).
uint32_t lifted_function_near(const void* host_code);
// A fatal error or a crash is also shown in a box of the system's (Windows), titled `title`, with
// `sentence` above what happened: a game started without the launcher just vanished. Never where
// stderr is a file or a pipe (the launcher, a test) or a console somebody else has open too.
void tell_stops(const char* title, const char* sentence);
// Show that box, where one is wanted (above), and wait for it.
void show_stop(const char* why);
// What this host thread is, for a crash or fatal error on it ("the GPU
// thread"): a string that lives as long as the program.
void set_thread_role(const char* role);
// Report crashes the program didn't catch, then end it (exit code 70, as
// fatal). Also an exception nothing caught (std::terminate). And memory the system refuses is
// asked for again for up to two seconds before `new` throws (std::set_new_handler).
void install_crash_handler();
// On POSIX, a stack of its own for the handler on this thread, so a stack
// overflow is reported too (the handler can't run on the stack that ran out).
// Each thread that may overflow calls it once; elsewhere it does nothing.
void prepare_crash_stack();
// Also given fatal's message, after it is written and before the program
// ends: where nobody sees stderr or the log (an iPad app), the host shows it.
// Unset (the desktops), nothing more happens.
void on_fatal(void (*show)(const char* message));
// Run by fatal after the message is out and shown, just before the program ends: the host waits
// there (a few seconds at most) for the files it was writing on a thread of its own.
void on_fatal_exit(void (*finish)());

}  // namespace qilin::rt
