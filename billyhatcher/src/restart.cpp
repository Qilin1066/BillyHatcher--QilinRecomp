// Starting the program again, for the game's reset (OSRestart, os.cpp): a new
// process with the original command line replaces this one. The game's state,
// threads, window and sound go with the old process; saves are already on disk
// (card.cpp writes each change whole, and flushed, when the card's call ends).
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "os.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/system.hpp"
#if defined(QILIN_IOS)
#include "qilin/host/ios.hpp"
#endif
#if defined(QILIN_ANDROID)
#include <SDL3/SDL_system.h>
#endif

namespace billy {
namespace {
std::vector<std::string> g_args;  // argv, with argv[0] made absolute if it was a path
}

void set_command_line(int argc, char** argv) {
    g_args.assign(argv, argv + argc);
    // A relative path to the program would break if anything changed folder;
    // a bare name is found on PATH again.
    // (The error_code form: the throwing one ended the program before its first line, with no message,
    // where the working folder can't be told, one deleted while a shell stood in it. Then it's kept as given.)
    if (!g_args.empty() && g_args[0].find_first_of("/\\") != std::string::npos) {
        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(qilin::native_path(g_args[0]), ec);
        if (!ec) g_args[0] = qilin::utf8_path(absolute);
    }
}

void restart_program() {
    before_exit();  // the pipeline cache, for the program started next
#if defined(QILIN_ANDROID)
    // Nor can an Android app start its process again: the game's process (the manifest's :game)
    // ends, and the launcher, in its own process, sees this file when it comes back in front and
    // opens the game again (LauncherActivity.restartMarker): the reset, or a save restore asked for
    // from the menu (written already, and done then), lands in the game, not on the launcher.
    if (const char* files = SDL_GetAndroidInternalStoragePath(); files && *files) {
        const std::string marker = std::string(files) + "/restart-game";
        if (std::FILE* f = std::fopen(marker.c_str(), "w")) {
            std::fputs("the game's reset\n", f);
            std::fclose(f);
        }
    }
    qilin::rt::log("reset: closing the game's Android process; the launcher opens it again");
    std::fflush(nullptr);
    std::_Exit(0);  // guest threads are parked on host threads: no static destructors
#elif defined(QILIN_IOS)
    // An app can't start itself again: the player opens it again (a save
    // restore asked for from the menu is written already, and done then).
    qilin::rt::log("reset: an iPad app can't start itself again: closing, to be opened again");
    qilin::host::ios::tell("Billy Hatcher", "The game is starting again: it closes now. Open it again from the Home Screen.");
    std::fflush(nullptr);
    std::_Exit(0);  // guest threads are parked on host threads: no static destructors
#elif defined(_WIN32)
    // The command line exactly as this process got it: arguments with spaces
    // (game folders often have them) stay quoted as the user quoted them.
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring line = GetCommandLineW();
    // The data folder's lock goes first: the new process starts before this one ends, and
    // waits for the lock (main.cpp).
    if (g_before_restart) g_before_restart();
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        qilin::rt::fatal(nullptr, "reset: cannot start the program again (Windows error %lu): start the game again yourself",
                         GetLastError());
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::_Exit(0);
#else
    if (g_args.empty()) qilin::rt::fatal(nullptr, "reset: the command line wasn't recorded");
    std::vector<char*> argv;
    for (std::string& a : g_args) argv.push_back(a.data());
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());  // returns only on failure
    // Why, for the player: a program moved or deleted while it ran (ENOENT), one no longer
    // executable (EACCES), a name not on PATH any more.
    const int error = errno;
    qilin::rt::fatal(nullptr, "reset: cannot start %s again: %s: start the game again yourself", argv[0], std::strerror(error));
#endif
}

}  // namespace billy
