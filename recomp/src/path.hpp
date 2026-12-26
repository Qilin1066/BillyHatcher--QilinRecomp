#pragma once
// UTF-8/native filesystem conversion, with no platform API headers.
#include <filesystem>
#include <string>
#include <string_view>

namespace qilin {
inline std::filesystem::path native_path(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}
inline std::string utf8_path(const std::filesystem::path& path) {
    // By hand on Windows, which takes any 16-bit words for a name: u8string() throws at half a UTF-16
    // pair, and one file so named in a folder of the player's ended the program. It has U+FFFD in its
    // place here, and no file is found by that. (Ghoulies' form.)
#if defined(_WIN32)
    std::string text;
    const std::wstring& name = path.native();
    text.reserve(name.size());
    for (size_t i = 0; i < name.size(); ++i) {
        char32_t c = char32_t(name[i]) & 0xFFFF;
        const bool pair = c >= 0xD800 && c < 0xDC00 && i + 1 < name.size() && (name[i + 1] & 0xFC00) == 0xDC00;
        if (pair) c = 0x10000 + ((c & 0x3FF) << 10) + (char32_t(name[++i]) & 0x3FF);
        else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        if (c < 0x80) {
            text += char(c);
            continue;
        }
        const int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
        text += char((0xFF00u >> (more + 1) & 0xFFu) | c >> (6 * more));
        for (int k = more - 1; k >= 0; --k) text += char(0x80u | (c >> (6 * k) & 0x3Fu));
    }
    return text;
#else
    const auto text = path.u8string();
    return {text.begin(), text.end()};
#endif
}

} // namespace qilin
