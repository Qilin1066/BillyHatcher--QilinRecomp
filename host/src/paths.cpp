// Where this port keeps what it writes (paths.hpp).
#include "qilin/host/paths.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <system_error>
#include <algorithm>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"
#if defined(QILIN_ANDROID)
#include <SDL3/SDL_system.h>
#endif
#if defined(QILIN_IOS)
#include "qilin/host/ios.hpp"
#endif

namespace qilin::host {

namespace {
std::filesystem::path user_data_base() {
#if defined(_WIN32)
    // Wide: a narrow getenv gives it in the ANSI code page, which can't hold every user name
    // (Japanese on an English Windows, say) where the UTF-8 manifest isn't in effect (Windows
    // before 10 version 1903, a program built without it).
    if (const wchar_t* p = _wgetenv(L"LOCALAPPDATA"); p && *p) return p;
    // (A program that starts the game with an environment of its own may leave LOCALAPPDATA out:
    // the profile's own AppData\Local is the same folder. Before, the game stopped at once.)
    if (const wchar_t* p = _wgetenv(L"USERPROFILE"); p && *p) return std::filesystem::path(p) / L"AppData" / L"Local";
#elif defined(QILIN_ANDROID)
    // The app's own files folder (Context.getFilesDir): private to it, and gone with it.
    if (const char* p = SDL_GetAndroidInternalStoragePath(); p && *p) return p;
#elif defined(QILIN_IOS)
    // The app's Documents, which the Files app shows (UIFileSharingEnabled):
    // the player can copy saves and the log out, and backups include them.
    return ios::documents();
#elif defined(__APPLE__)
    if (const char* p = std::getenv("HOME"); p && *p) return std::filesystem::path(p) / "Library" / "Application Support";
#else
    // Only an absolute XDG_DATA_HOME counts (the XDG Base Directory spec: a relative one is ignored);
    // one relative to wherever the game was started from would put the saves somewhere else each time.
    if (const char* p = std::getenv("XDG_DATA_HOME"); p && *p == '/') return p;
    if (const char* p = std::getenv("HOME"); p && *p) return std::filesystem::path(p) / ".local" / "share";
#endif
    return {};
}
}  // namespace

std::filesystem::path user_folder() {
    static const std::filesystem::path folder = [] {
        std::filesystem::path p;
        std::error_code ec;
        // BILLY_SAVE_DIR, or QILIN_SAVE_DIR, which the player kit's launcher takes for the same folder
        // (tools/player-kit/launcher/kit.hpp): its disc choice and build cache stay beside the saves.
#if defined(_WIN32)
        const wchar_t* env = _wgetenv(L"BILLY_SAVE_DIR");  // (wide, as LOCALAPPDATA above)
        if (!env || !*env) env = _wgetenv(L"QILIN_SAVE_DIR");
#else
        const char* env = std::getenv("BILLY_SAVE_DIR");
        if (!env || !*env) env = std::getenv("QILIN_SAVE_DIR");
#endif
        if (env && *env) {
            p = env;
        } else {
            const std::filesystem::path base = user_data_base();
#if defined(_WIN32)
            if (base.empty()) die("can't find a folder for saves: no LOCALAPPDATA or USERPROFILE in the environment (or set BILLY_SAVE_DIR)");
#else
            if (base.empty()) die("can't find a folder for saves: no HOME or XDG_DATA_HOME in the environment (or set BILLY_SAVE_DIR)");
#endif
            p = base / "qilin" / "billy";
        }
        std::filesystem::create_directories(p, ec);
        if (ec) die("can't create %s: %s", utf8_path(p).c_str(), ec.message().c_str());
        return p;
    }();
    return folder;
}

namespace {
#if defined(_WIN32)
HANDLE g_lock = INVALID_HANDLE_VALUE;  // billy.lock, opened unshared
#else
int g_lock = -1;  // billy.lock, under flock (closed on exec: restart.cpp's execvp takes it again)
#endif
std::mutex g_lock_mutex;
}  // namespace

bool lock_user_folder(unsigned wait_ms) {
    const std::filesystem::path path = user_folder() / "billy.lock";
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    for (;;) {
        std::unique_lock lock(g_lock_mutex);
#if defined(_WIN32)
        // No sharing: a second open fails with a sharing violation while this handle lives. Deleted
        // when the handle closes (unlock_user_folder, or the system's at the process's end, however it
        // ends): billy.lock was left in the data folder after every run, where a player took it for
        // a sign the game hadn't closed properly. (One an earlier release left is opened and goes too.)
        const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            g_lock = h;
            return true;
        }
        const DWORD error = GetLastError();
        // (Access denied, or delete pending, is also the last copy's lock still being deleted, held a
        // moment by a virus scanner or the indexer as that copy closed: tried again within the wait,
        // not taken at once for a folder that can't be locked, the game then running unlocked.)
        const bool retry = (error == ERROR_ACCESS_DENIED || error == ERROR_DELETE_PENDING) && std::chrono::steady_clock::now() < until;
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && !retry) {
            std::fprintf(stderr, "billy: %s can't be opened (error %lu): another copy of the game on this folder won't be noticed\n",
                         utf8_path(path).c_str(), static_cast<unsigned long>(error));
            return true;
        }
#else
        int fd;
        do { fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644); } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            std::fprintf(stderr, "billy: %s can't be opened (%s): another copy of the game on this folder won't be noticed\n",
                         path.c_str(), std::strerror(errno));
            return true;
        }
        int result;
        do { result = flock(fd, LOCK_EX | LOCK_NB); } while (result != 0 && errno == EINTR);
        if (result == 0) {
            g_lock = fd;
            return true;
        }
        const int error = errno;
        close(fd);
        if (error != EWOULDBLOCK && error != EAGAIN) {
            std::fprintf(stderr, "billy: %s can't be locked (%s): another copy of the game on this folder won't be noticed\n",
                         path.c_str(), std::strerror(error));
            return true;
        }
#endif
        lock.unlock();
        const auto now = std::chrono::steady_clock::now();
        if (now >= until) return false;
        std::this_thread::sleep_until(std::min(until, now + std::chrono::milliseconds(50)));
    }
}

void unlock_user_folder() {
    const std::lock_guard lock(g_lock_mutex);
#if defined(_WIN32)
    if (g_lock != INVALID_HANDLE_VALUE) CloseHandle(g_lock), g_lock = INVALID_HANDLE_VALUE;
#else
    if (g_lock >= 0) close(g_lock), g_lock = -1;
#endif
}

}  // namespace qilin::host
