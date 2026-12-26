#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace qilin::host {

// A player's text file as UTF-8 with \n line ends: a UTF-8 byte order mark
// dropped; UTF-16 with its byte order mark, either order (Notepad's "Unicode"
// and "Unicode big endian"), converted (a lone surrogate, or an odd last byte,
// becomes U+FFFD); \r\n and a lone \r (an old Mac editor's) become \n. Every
// line read as garbage, then the file replaced by the defaults, before.
inline std::string text_as_utf8(std::string_view bytes) {
    std::string out;
    const auto put = [&out](uint32_t c) {
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6)), out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12)), out += char(0x80 | ((c >> 6) & 0x3F)), out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18)), out += char(0x80 | ((c >> 12) & 0x3F)), out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        }
    };
    const auto byte = [&bytes](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    std::string text;
    if (bytes.size() >= 2 && ((byte(0) == 0xFF && byte(1) == 0xFE) || (byte(0) == 0xFE && byte(1) == 0xFF))) {
        const bool little = byte(0) == 0xFF;
        const auto unit = [&](size_t i) -> uint32_t {
            return little ? uint32_t(byte(i)) | uint32_t(byte(i + 1)) << 8 : uint32_t(byte(i)) << 8 | uint32_t(byte(i + 1));
        };
        out.reserve(bytes.size());
        size_t i = 2;
        for (; i + 1 < bytes.size(); i += 2) {
            const uint32_t u = unit(i);
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < bytes.size()) {
                const uint32_t low = unit(i + 2);
                if (low >= 0xDC00 && low < 0xE000) {
                    put(0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00));
                    i += 2;
                    continue;
                }
            }
            put(u >= 0xD800 && u < 0xE000 ? 0xFFFD : u);
        }
        if (i < bytes.size()) put(0xFFFD);
        text.swap(out);
    } else {
        text.assign(bytes.size() >= 3 && byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF ? bytes.substr(3) : bytes);
    }
    out.clear();
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r') out += text[i];
        else if (i + 1 >= text.size() || text[i + 1] != '\n') out += '\n';
    }
    return out;
}

}  // namespace qilin::host
