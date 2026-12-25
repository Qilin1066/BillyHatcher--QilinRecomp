// Starting the program again, for the game's reset (OSRestart, os.cpp): a new
// process with the original command line replaces this one. The game's state,
// threads, window and sound go with the old process; saves are already on disk
// (card.cpp writes each change whole, and flushed, when the card's call ends).
#include <algorithm>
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
#include <fcntl.h>
#include <unistd.h>
#endif

#include "os.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"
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

// The reset code for the program started next (os.hpp's kResetCodeVariable), or none: set or
// taken away each time, so a cold restart (the menu's save restore) never passes on an old one.
void pass_reset_code(uint32_t code) {
    char text[16];
    std::snprintf(text, sizeof text, "%08X", code);
#if defined(_WIN32)
    // The process's own environment block, which CreateProcessW hands the new process.
    SetEnvironmentVariableA(kResetCodeVariable, code ? text : nullptr);
#else
    if (code) setenv(kResetCodeVariable, text, 1);
    else unsetenv(kResetCodeVariable);
#endif
}
}  // namespace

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

void restart_program(uint32_t reset_code) {
    before_exit();  // the pipeline cache, for the program started next
    // What is still buffered goes out first: the log's last lines (the save restore asked for from
    // the menu, which comes here without the reset's own flush) were lost with the process, and on
    // Linux and macOS an exec drops what the C library still holds.
    qilin::rt::flush_log();
    std::fflush(nullptr);
    pass_reset_code(reset_code);  // (an Android or iPad app opened again by the player starts cold)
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
    qilin::rt::flush_log();
    std::fflush(nullptr);
    std::_Exit(0);  // guest threads are parked on host threads: no static destructors
#elif defined(QILIN_IOS)
    // An app can't start itself again: the player opens it again (a save
    // restore asked for from the menu is written already, and done then).
    qilin::rt::log("reset: an iPad app can't start itself again: closing, to be opened again");
    qilin::host::ios::tell("Billy Hatcher", "The game is starting again: it closes now. Open it again from the Home Screen.");
    qilin::rt::flush_log();
    std::fflush(nullptr);
    std::_Exit(0);  // guest threads are parked on host threads: no static destructors
#elif defined(_WIN32)
    // The command line exactly as this process got it: arguments with spaces
    // (game folders often have them) stay quoted as the user quoted them.
    std::wstring line = GetCommandLineW();
    // The program by its own file, not by the command line's first word: that is limited to
    // MAX_PATH, so a game installed deeper started and its first reset failed.
    std::wstring self(32768, L'\0');
    const DWORD self_length = GetModuleFileNameW(nullptr, self.data(), DWORD(self.size()));
    self.resize(self_length < self.size() ? self_length : 0);
    if (self.size() >= MAX_PATH && !self.starts_with(L"\\\\?\\"))
        self = self.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + self.substr(2) : L"\\\\?\\" + self;  // (a network folder's own form)
    // The same output as this process's: the launcher sends the game's to its run.log, and everything
    // after a reset (its fatal message too) was missing there. Only these handles are handed on.
    STARTUPINFOEXW start{};
    start.StartupInfo.cb = sizeof start;
    start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    start.StartupInfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    start.StartupInfo.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    start.StartupInfo.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    std::vector<HANDLE> handed;
    for (HANDLE h : {start.StartupInfo.hStdInput, start.StartupInfo.hStdOutput, start.StartupInfo.hStdError})
        if (h && h != INVALID_HANDLE_VALUE && std::find(handed.begin(), handed.end(), h) == handed.end() &&
            SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
            handed.push_back(h);
    SIZE_T room = 0;
    if (!handed.empty()) InitializeProcThreadAttributeList(nullptr, 1, 0, &room);
    std::vector<unsigned char> attributes(room);
    auto* const list = room ? reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data()) : nullptr;
    if (list && InitializeProcThreadAttributeList(list, 1, 0, &room) &&
        UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handed.data(), handed.size() * sizeof(HANDLE), nullptr, nullptr))
        start.lpAttributeList = list;
    PROCESS_INFORMATION pi{};
    // The data folder's lock goes first: the new process starts before this one ends, and
    // waits for the lock (main.cpp).
    if (g_before_restart) g_before_restart();
    const wchar_t* const program = self.empty() ? nullptr : self.c_str();
    STARTUPINFOW plain{};
    plain.cb = sizeof plain;
    if (!(start.lpAttributeList && CreateProcessW(program, line.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                                  &start.StartupInfo, &pi)) &&
        !CreateProcessW(program, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &plain, &pi))
        qilin::rt::fatal(nullptr, "reset: cannot start the program again (Windows error %lu): start the game again yourself",
                         GetLastError());
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    qilin::rt::flush_log();
    std::_Exit(0);
#else
    if (g_args.empty()) qilin::rt::fatal(nullptr, "reset: the command line wasn't recorded");
    // Nothing of this process's own is handed on: every descriptor it opened without close-on-exec
    // (the old log, the GPU's device, the sound device, the disc image) stayed open in the program
    // started, one more set at every reset, and a sound device opened exclusively stayed busy.
    // (Descriptors 0-2 stay: the terminal it was started from.)
    {
        long most = sysconf(_SC_OPEN_MAX);
        if (most < 0 || most > 65536) most = 65536;
        for (int fd = 3; fd < most; ++fd)
            if (const int flags = fcntl(fd, F_GETFD); flags >= 0 && !(flags & FD_CLOEXEC)) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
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
