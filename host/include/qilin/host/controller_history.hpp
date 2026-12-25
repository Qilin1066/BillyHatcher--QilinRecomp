// Which of two identical controllers is whose, kept for the next start (after Mario Kart QilinRecomp's
// host). Controllers without a serial number are told apart by the port they are at (display.hpp's
// controller_key); known for the session only, two alike could change players at the next start, by the
// order the system listed them in. One small file for each controller a player has chosen, so that two
// windows of the game don't undo each other's: its key, and a fingerprint of its port's path.
#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <system_error>

#include "qilin/rt/file.hpp"

namespace qilin::host {

using ControllerPaths = std::map<std::string, std::string>;  // a controller's key: its path's fingerprint

// Of a path as SDL gives it: on Windows its case can differ from one start to the next.
inline std::string controller_path_fingerprint(std::string_view path) {
    uint64_t value = 14695981039346656037ull;
    for (char at : path) {
#if defined(_WIN32)
        if (at >= 'A' && at <= 'Z') at = static_cast<char>(at - 'A' + 'a');
#endif
        value = (value ^ static_cast<unsigned char>(at)) * 1099511628211ull;
    }
    std::string out(16, '0');
    for (size_t i = out.size(); i-- > 0; value >>= 4) out[i] = "0123456789abcdef"[value & 15];
    return out;
}

namespace controller_history_detail {
inline bool valid_key(std::string_view key) {
    return !key.empty() && key.size() <= 768 &&
           key.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ:") == key.npos;
}
inline bool valid_fingerprint(std::string_view text) { return text.size() == 16 && text.find_first_not_of("0123456789abcdef") == text.npos; }
}  // namespace controller_history_detail

// Those kept in `folder`: a file that isn't one of these is left alone.
inline ControllerPaths load_controller_paths(const std::filesystem::path& folder) {
    ControllerPaths out;
    if (folder.empty()) return out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end && out.size() < 1024; it.increment(ec)) {
        std::error_code each;
        if (it->path().extension() != ".txt" || !it->is_regular_file(each) || it->file_size(each) > 1024 || each) continue;
        std::string text;
        if (!rt::read_file(it->path(), text)) continue;
        const size_t line = text.find('\n');
        if (line == text.npos || !text.ends_with('\n')) continue;
        const std::string key = text.substr(0, line), at = text.substr(line + 1, text.size() - std::min(text.size(), line + 2));
        if (controller_history_detail::valid_key(key) && controller_history_detail::valid_fingerprint(at)) out.emplace(key, at);
    }
    return out;
}

// False: it couldn't be written.
inline bool remember_controller_path(const std::filesystem::path& folder, const std::string& key, const std::string& fingerprint) {
    if (folder.empty() || !controller_history_detail::valid_key(key) || !controller_history_detail::valid_fingerprint(fingerprint)) return false;
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::filesystem::path file = folder / (controller_path_fingerprint(key) + ".txt");
    const std::string text = key + "\n" + fingerprint + "\n";
    if (std::string there; rt::read_file(file, there) && there == text) return true;
    return rt::write_file_atomically(file, text);
}

}  // namespace qilin::host
