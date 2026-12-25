// The computer the game runs on (computer.hpp; the log's line from Grabbed by the Ghoulies QilinRecomp).
#include "qilin/host/computer.hpp"

#include <cstring>
#include <atomic>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <time.h>
#else
#include <sys/utsname.h>
#include <time.h>
#endif

namespace qilin::host {

namespace {
#if defined(__APPLE__)
std::string sysctl_text(const char* name) {
    char text[128] = {};
    size_t size = sizeof text - 1;
    return sysctlbyname(name, text, &size, nullptr, 0) == 0 ? std::string(text) : std::string();
}
#elif !defined(_WIN32)
// The value of a "name = value" or "name : value" line of a system's file.
std::string line_of(const char* file, const char* name) {
    std::string value;
    if (std::FILE* f = std::fopen(file, "r")) {
        char line[256];
        const std::string wanted = name;
        while (value.empty() && std::fgets(line, sizeof line, f)) {
            std::string l = line;
            if (!l.starts_with(wanted)) continue;
            l.erase(0, wanted.size());
            const auto junk = [](char c) { return c == ' ' || c == '\t' || c == ':' || c == '=' || c == '"' || c == '\n' || c == '\r'; };
            while (!l.empty() && junk(l.front())) l.erase(0, 1);
            while (!l.empty() && junk(l.back())) l.pop_back();
            value = l;
        }
        std::fclose(f);
    }
    return value;
}
#endif

std::string system_name() {
#if defined(_WIN32)
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto entry = [&](const char* name) { return ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, name)) : nullptr; };
    using GetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    using WineVersion = const char*(__cdecl*)();
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    std::string name = "Windows";
    // (Not GetVersionEx, which answers Windows 8 to a program with no manifest for a later one.)
    if (const auto get = reinterpret_cast<GetVersion>(entry("RtlGetVersion")); get && get(&v) == 0)
        name += " " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." + std::to_string(v.dwBuildNumber);
    if (const auto wine = reinterpret_cast<WineVersion>(entry("wine_get_version"))) name += std::string(" (Wine ") + wine() + ")";
    return name;
#elif defined(__APPLE__)
    return std::string(SDL_GetPlatform()) + " " + sysctl_text("kern.osproductversion");
#else
    utsname u{};
    const std::string kernel = uname(&u) == 0 ? std::string(u.sysname) + " " + u.release : std::string("Linux");
    const std::string name = line_of("/etc/os-release", "PRETTY_NAME");
    return name.empty() ? kernel : name + " (" + kernel + ")";
#endif
}

std::string processor_name() {
    std::string name;
#if defined(_WIN32)
    wchar_t text[128] = L"";
    DWORD size = sizeof text;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", RRF_RT_REG_SZ, nullptr,
                     text, &size) == ERROR_SUCCESS)
        for (const wchar_t* p = text; *p; ++p) name += *p < 0x80 ? static_cast<char>(*p) : '?';
#elif defined(__APPLE__)
    name = sysctl_text("machdep.cpu.brand_string");
#else
    name = line_of("/proc/cpuinfo", "model name");
    if (name.empty()) name = line_of("/proc/cpuinfo", "Hardware");
#endif
    while (!name.empty() && name.back() == ' ') name.pop_back();
    return name.empty() ? "unknown processor" : name;
}

#if !defined(_WIN32)
uint64_t clock_ms(clockid_t clock) {
    timespec t{};
    return clock_gettime(clock, &t) == 0 ? static_cast<uint64_t>(t.tv_sec) * 1000 + static_cast<uint64_t>(t.tv_nsec) / 1'000'000 : 0;
}
#endif
}  // namespace

std::string computer_line() {
    int percent = -1;
    const SDL_PowerState power = SDL_GetPowerInfo(nullptr, &percent);
    return system_name() + ", " + processor_name() + ", " + std::to_string(SDL_GetNumLogicalCPUCores()) + " threads, " +
           std::to_string(SDL_GetSystemRAM()) + " MB of memory" + (power == SDL_POWERSTATE_ON_BATTERY ? ", on battery" : "");
}

uint64_t slept_ms() {
    // One clock that counts sleep, less one that doesn't.
#if defined(_WIN32)
    ULONGLONG awake = 0;
    const ULONGLONG all = GetTickCount64();
    if (!QueryUnbiasedInterruptTime(&awake)) return 0;
    awake /= 10'000;
    return all > awake ? all - awake : 0;
#elif defined(__APPLE__)
    const uint64_t awake = clock_ms(CLOCK_UPTIME_RAW), all = clock_ms(CLOCK_MONOTONIC_RAW);
    return all > awake ? all - awake : 0;
#else
    const uint64_t awake = clock_ms(CLOCK_MONOTONIC), all = clock_ms(CLOCK_BOOTTIME);
    return all > awake ? all - awake : 0;
#endif
}

#if defined(_WIN32)
namespace {
std::atomic<bool> g_dark{false}, g_lit{false};
// On a thread of the system's. How it is now is told at once: dark from the start, it isn't one gone dark.
ULONG CALLBACK on_power(void*, ULONG type, void* setting) {
    const auto* const now = static_cast<const POWERBROADCAST_SETTING*>(setting);
    if (type != PBT_POWERSETTINGCHANGE || !now || now->DataLength < sizeof(DWORD)) return 0;
    DWORD state = 1;  // 0: off, 1: on, 2: dimmed
    std::memcpy(&state, now->Data, sizeof state);
    const bool was_lit = g_lit.exchange(state != 0);
    if (state != 0) g_dark = false;
    else if (was_lit) g_dark = true;
    return 0;
}
}  // namespace
#endif
bool screen_dark() {
#if defined(_WIN32)
    static const bool asked = [] {
        // GUID_SESSION_DISPLAY_STATUS and powrprof.h's subscription, from Windows 8 on. (The message comes to the
        // window's own procedure alone, which is SDL's.)
        static constexpr GUID kDisplay{0x2B84C20E, 0xAD23, 0x4DDF, {0x93, 0xDB, 0x05, 0xFF, 0xBD, 0x7E, 0xFC, 0xA5}};
        struct Subscribe {
            ULONG(CALLBACK* callback)(void*, ULONG, void*);
            void* context;
        };
        static Subscribe subscribe{on_power, nullptr};
        const HMODULE library = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) return false;
        using Register = DWORD(WINAPI*)(const GUID*, DWORD, HANDLE, void**);
        const auto ask = reinterpret_cast<Register>(reinterpret_cast<void*>(GetProcAddress(library, "PowerSettingRegisterNotification")));
        static void* registered = nullptr;  // (for as long as the program runs)
        constexpr DWORD kCallback = 2;      // DEVICE_NOTIFY_CALLBACK
        return ask && ask(&kDisplay, kCallback, &subscribe, &registered) == ERROR_SUCCESS;
    }();
    return asked && g_dark.load(std::memory_order_relaxed);
#else
    return false;
#endif
}

}  // namespace qilin::host
