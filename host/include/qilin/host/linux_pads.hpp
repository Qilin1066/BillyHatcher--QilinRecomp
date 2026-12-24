// The controllers in Linux's own list of input devices
// (/proc/bus/input/devices), for the ones SDL can't open and so doesn't
// mention (display.cpp). The list's text is read on every system, for the tests.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#if defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <unistd.h>
#endif

namespace qilin::host {

struct ListedPad {
    std::string name;
    std::string event;  // its device's name in /dev/input: "event7"
};

// A block a device, its name before its handlers, and those before the keys
// it has. A controller: one the kernel gives a "js", with a joystick's or a
// gamepad's first button and no letter A (keyboards and mice get a "js" too).
inline std::vector<ListedPad> listed_pads(std::string_view text) {
    std::vector<ListedPad> out;
    ListedPad now;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = text.substr(at, end - at);
        at = end + 1;
        if (line.starts_with("I:")) {
            now = {};
        } else if (line.starts_with("N: Name=\"")) {
            now.name = line.substr(9, line.rfind('"') - 9);
        } else if (line.starts_with("H: Handlers=")) {
            const size_t event = line.find("event");
            if (line.find("js") != std::string_view::npos && event != std::string_view::npos)
                now.event = line.substr(event, line.find(' ', event) - event);
        } else if (line.starts_with("B: KEY=") && !now.event.empty()) {
            // Words of 64 bits in hexadecimal, the highest first.
            std::vector<uint64_t> words;
            for (size_t from = 7; from < line.size();) {
                const size_t to = std::min(line.find(' ', from), line.size());
                if (to > from) words.push_back(std::strtoull(std::string(line.substr(from, to - from)).c_str(), nullptr, 16));
                from = to + 1;
            }
            const auto has = [&](size_t key) { return key / 64 < words.size() && (words[words.size() - 1 - key / 64] >> (key % 64) & 1) != 0; };
            if ((has(0x120) || has(0x130)) && !has(30)) out.push_back(now);
        }
    }
    return out;
}

#if defined(__linux__) && !defined(__ANDROID__)
// Those this account may not read (no udev rule for them), by name, looked at again every three
// seconds at most. The window's thread.
inline const std::vector<std::string>& refused_pads() {
    using clock = std::chrono::steady_clock;
    static std::vector<std::string> refused;
    static clock::time_point next{};
    if (const auto now = clock::now(); now < next) return refused;
    else next = now + std::chrono::seconds(3);
    refused.clear();
    std::string list;
    if (std::FILE* const f = std::fopen("/proc/bus/input/devices", "r")) {  // (no size to read it by)
        char part[4096];
        for (size_t got; (got = std::fread(part, 1, sizeof part, f)) > 0;) list.append(part, got);
        std::fclose(f);
    }
    for (const ListedPad& pad : listed_pads(list))
        if (::access(("/dev/input/" + pad.event).c_str(), R_OK) != 0 && errno == EACCES &&
            std::find(refused.begin(), refused.end(), pad.name) == refused.end())
            refused.push_back(pad.name);
    return refused;
}
#endif

}  // namespace qilin::host
