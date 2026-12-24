// iPadOS and iOS (QILIN_IOS builds only, CMakeLists.txt): what the system
// needs that the desktops don't, as Toy Commander QilinRecomp's port has it.
// The game's side is in billyhatcher/src/main.cpp (the disc from Documents,
// the self test); the kit and the app are tools/player-kit/ios*.
//
// Runtime code: no std::format.
#pragma once

#if defined(QILIN_IOS)
#include <TargetConditionals.h>
#if !defined(__APPLE__) || !TARGET_OS_IOS
#error "QILIN_IOS is for iPadOS and iOS builds only (CMAKE_SYSTEM_NAME=iOS)"
#endif
#endif

#include <cstddef>
#include <filesystem>

namespace qilin::host::ios {

// First thing in main: SDL's hints for a full-screen game (landscape, the
// home indicator hidden and the screen's edges kept for the game), SDL's
// video (for messages before the window opens), the data folder made, and
// stderr moved into it as billy.log (the last start's is billy.old.log),
// unless BILLY_LOG=console. Returns the log's path (empty: stderr kept).
std::filesystem::path start();

// QILIN_IOS_SELFTEST=1 (CI, in the Simulator): the start-up runs as far as
// it can without a disc, logging instead of showing messages, then opens the
// window and draws with MoltenVK (self_test_display).
bool self_test();

// The app's Documents folder: what the Files app shows as On My iPad, Billy
// Hatcher. The disc image goes there.
std::filesystem::path documents();

// A message with one button, waited for. In the self test: logged only.
void tell(const char* title, const char* text);
// A message with two buttons: true for `yes`. In the self test: logged, false.
bool ask(const char* title, const char* text, const char* yes, const char* no);
// For rt::on_fatal and the host's die(): what stopped the game, shown before
// the app ends (nobody sees an app's stderr).
void show_fatal(const char* message);

// Asks the system for time to finish something as the app leaves the front (UIKit's background task;
// without it the app is suspended shortly after), and gives it back (`on` false), as soon as it can: UIKit
// ends an app that keeps it past the time it has. Asked for as the app stops being the active one, which
// is before it is in the background: UIKit grants it a little later. Main thread.
void background_time(bool on);

// The main thread's stack is 1 MB on iOS (the desktops give it 8 or 16 MB):
// runs body(arg) on a stack of `bytes` of its own, still on the main thread
// (UIKit's and SDL's), and returns what it returns. body must not throw.
int run_on_big_stack(int (*body)(void*), void* arg, size_t bytes);

// The self test's second half: the window, MoltenVK's device and a few
// frames presented. Ends the program (exit code 0), or through die().
[[noreturn]] void self_test_display();

}  // namespace qilin::host::ios
