// Archives and other wrappings of a disc image, written for the tests: .7z, .xz, .gz, .bz2, .tgc and
// NKit's format, from the same descriptions the readers are (unpack.hpp, disc.cpp). The LZMA is
// compressed_disc_test.hpp's: literals only.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "compressed_disc_test.hpp"

namespace qilin::disc::testing {

namespace packed = qilin::compressed::testing;
using Bytes = std::vector<uint8_t>;

// The cache goes into the test's own folder.
inline void set_cache(const std::filesystem::path& folder) {
#if defined(_WIN32)
    _wputenv_s(L"BILLY_DISC_CACHE", folder.c_str());
#else
    setenv("BILLY_DISC_CACHE", folder.c_str(), 1);
#endif
}

inline uint32_t crc32(const Bytes& data) {
    uint32_t c = ~0u;
    for (const uint8_t b : data) {
        c ^= b;
        for (int i = 0; i < 8; ++i) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}
inline void le(Bytes& to, uint64_t v, int n) {
    for (int i = 0; i < n; ++i) to.push_back(static_cast<uint8_t>(v >> 8 * i));
}
inline void add(Bytes& to, const Bytes& more) { to.insert(to.end(), more.begin(), more.end()); }
inline void add(Bytes& to, std::string_view more) { to.insert(to.end(), more.begin(), more.end()); }

// ---- .7z ----
enum class Coder { copy, lzma, lzma2, bzip2, zstd, aes };
inline void number7(Bytes& to, uint64_t v) {
    if (v < 0x80) return to.push_back(static_cast<uint8_t>(v));
    to.push_back(0xFF);
    le(to, v, 8);
}
inline Bytes pack7(Coder coder, const Bytes& data) {
    switch (coder) {
    case Coder::lzma: return packed::lzma(data);
    case Coder::lzma2: return packed::lzma2(data);
    case Coder::bzip2: return packed::compress({false, packed::kBzip2, 0x200000}, data);
    case Coder::zstd: return packed::zstd_raw(data);
    default: return data;
    }
}
// PackInfo and UnpackInfo of one folder of one coder.
inline void streams7(Bytes& h, Coder coder, uint64_t at, uint64_t stored, uint64_t size, const uint32_t* crc) {
    h.push_back(6), number7(h, at), number7(h, 1), h.push_back(9), number7(h, stored), h.push_back(0);
    h.push_back(7), h.push_back(11), number7(h, 1), h.push_back(0), number7(h, 1);
    switch (coder) {
    case Coder::copy: h.insert(h.end(), {0x01, 0x00}); break;
    case Coder::lzma: h.insert(h.end(), {0x23, 3, 1, 1, 5}), h.insert(h.end(), std::begin(packed::kLzmaProps), std::end(packed::kLzmaProps)); break;
    case Coder::lzma2: h.insert(h.end(), {0x21, 0x21, 1, packed::kLzma2DictProp}); break;
    case Coder::bzip2: h.insert(h.end(), {0x03, 4, 2, 2}); break;
    case Coder::zstd: h.insert(h.end(), {0x04, 4, 0xF7, 0x11, 0x01}); break;
    case Coder::aes: h.insert(h.end(), {0x04, 6, 0xF1, 7, 1}); break;
    }
    h.push_back(12), number7(h, size);
    if (crc) h.push_back(10), h.push_back(1), le(h, *crc, 4);
    h.push_back(0);
}
// The files, all in one stream (a "solid" archive), its list packed too if `packed_list`.
inline Bytes write_7z(const std::vector<std::pair<std::string, Bytes>>& files, Coder coder, bool packed_list = false) {
    Bytes all;
    for (const auto& [name, data] : files) add(all, data);
    Bytes body = pack7(coder, all), h{1, 4};
    streams7(h, coder, 0, body.size(), all.size(), nullptr);
    h.push_back(8), h.push_back(13), number7(h, files.size());
    if (files.size() > 1) {
        h.push_back(9);
        for (size_t i = 0; i + 1 < files.size(); ++i) number7(h, files[i].second.size());
    }
    h.push_back(10), h.push_back(1);
    for (const auto& [name, data] : files) le(h, crc32(data), 4);
    h.push_back(0), h.push_back(0);
    Bytes names{0};
    for (const auto& [name, data] : files) {
        for (const char c : name) names.push_back(static_cast<uint8_t>(c)), names.push_back(0);
        le(names, 0, 2);
    }
    h.push_back(5), number7(h, files.size()), h.push_back(17), number7(h, names.size()), add(h, names), h.push_back(0), h.push_back(0);
    if (packed_list) {
        const uint32_t crc = crc32(h);
        const Bytes small = packed::lzma(h);
        Bytes outer{0x17};
        streams7(outer, Coder::lzma, body.size(), small.size(), h.size(), &crc);
        outer.push_back(0);
        add(body, small);
        h = outer;
    }
    Bytes start;
    le(start, body.size(), 8), le(start, h.size(), 8), le(start, crc32(h), 4);
    Bytes out{'7', 'z', 0xBC, 0xAF, 0x27, 0x1C, 0, 4};
    le(out, crc32(start), 4), add(out, start), add(out, body), add(out, h);
    return out;
}

// ---- .xz: one stream, a block for each part of the data, CRC-32s ----
inline Bytes write_xz(const Bytes& data, size_t block = 0x9000) {
    Bytes flags{0, 1}, out{0xFD, '7', 'z', 'X', 'Z', 0}, records;
    const auto vli = [](Bytes& to, uint64_t v) {
        for (; v >= 0x80; v >>= 7) to.push_back(static_cast<uint8_t>(v | 0x80));
        to.push_back(static_cast<uint8_t>(v));
    };
    add(out, flags), le(out, crc32(flags), 4);
    size_t blocks = 0;
    for (size_t at = 0; at < data.size(); at += block, ++blocks) {
        const Bytes part(data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(std::min(data.size(), at + block)));
        Bytes head{2, 0, 0x21, 1, packed::kLzma2DictProp, 0, 0, 0};
        le(head, crc32(head), 4);
        const Bytes body = packed::lzma2(part);
        vli(records, head.size() + body.size() + 4), vli(records, part.size());
        add(out, head), add(out, body);
        while (out.size() % 4) out.push_back(0);
        le(out, crc32(part), 4);
    }
    Bytes index{0};
    vli(index, blocks), add(index, records);
    while (index.size() % 4) index.push_back(0);
    le(index, crc32(index), 4);
    add(out, index);
    Bytes foot;
    le(foot, index.size() / 4 - 1, 4), add(foot, flags);
    le(out, crc32(foot), 4), add(out, foot), out.push_back('Y'), out.push_back('Z');
    return out;
}

// ---- .gz of a deflated body, with a name in it ----
inline Bytes write_gzip(const Bytes& data, const Bytes& deflated) {
    Bytes out{0x1F, 0x8B, 8, 8, 0, 0, 0, 0, 0, 3};
    add(out, "disc.iso"), out.push_back(0), add(out, deflated), le(out, crc32(data), 4), le(out, data.size(), 4);
    return out;
}

// ---- one block of deflate64's fixed codes: runs of zeros as one long match, the rest literals ----
struct Deflate64 {
    Bytes out;
    uint32_t bits = 0;
    int count = 0;
    Deflate64() { put(1, 1), put(1, 2); }
    void put(uint32_t value, int n) {
        for (int i = 0; i < n; ++i) {
            bits |= (value >> i & 1) << count;
            if (++count == 8) out.push_back(static_cast<uint8_t>(bits)), bits = 0, count = 0;
        }
    }
    void code(uint32_t value, int n) {
        for (int i = n; i-- > 0;) put(value >> i & 1, 1);
    }
    void literal(uint8_t b) { b < 144 ? code(0x30u + b, 8) : code(0x190u + b - 144u, 9); }
    // `length` from 3 to 65538; `place`: the distance's code, `extra` its bits.
    void match(uint32_t length, uint32_t place, uint32_t extra, int n) { code(0xC5, 8), put(length - 3, 16), code(place, 5), put(extra, n); }
    Bytes end() {
        code(0, 7);
        if (count) put(0, 8 - count);
        return out;
    }
};
inline Bytes deflate64(const Bytes& data) {
    Deflate64 d;
    for (size_t i = 0; i < data.size();) {
        size_t run = 0;
        while (i + run < data.size() && data[i + run] == 0 && run < 60'000) ++run;
        d.literal(data[i]);
        if (run > 300) d.match(static_cast<uint32_t>(run - 1), 0, 0, 0), i += run;
        else ++i;
    }
    return d.end();
}

// ---- .tgc and NKit, from a plain image ----
inline uint32_t get32(const Bytes& b, size_t at) { return uint32_t{b[at]} << 24 | uint32_t{b[at + 1]} << 16 | uint32_t{b[at + 2]} << 8 | b[at + 3]; }
// Calls `each` with the place in the image of every file's row in the table.
template <class Each>
void each_file(const Bytes& image, Each each) {
    const uint32_t fst = get32(image, 0x424), n = get32(image, fst + 8);
    for (uint32_t i = 1; i < n; ++i)
        if (image[fst + 12 * i] == 0) each(size_t{fst} + 12 * i);
}
inline Bytes write_tgc(const Bytes& image, uint32_t files_were) {
    constexpr uint32_t kStart = 0x8000;
    const uint32_t fst = get32(image, 0x424), fst_size = get32(image, 0x428), dol = get32(image, 0x420), dol_size = files_were - dol;
    Bytes out(kStart, 0);
    out.insert(out.end(), image.begin(), image.begin() + 0x2600);  // boot.bin, bi2.bin, the apploader
    const uint32_t fst_at = static_cast<uint32_t>(out.size());
    out.insert(out.end(), image.begin() + fst, image.begin() + fst + fst_size);
    out.resize((out.size() + 0xFF) & ~size_t{0xFF});
    const uint32_t dol_at = static_cast<uint32_t>(out.size());
    out.insert(out.end(), image.begin() + dol, image.begin() + files_were);
    const uint32_t files_at = static_cast<uint32_t>(out.size());
    out.insert(out.end(), image.begin() + files_were, image.end());
    const uint32_t fields[] = {0xAE0F38A2u, 0, kStart, 0x100000, fst_at, fst_size, fst_size, dol_at, dol_size, files_at, static_cast<uint32_t>(image.size()) - files_were, 0, 0, files_were};
    for (size_t i = 0; i < std::size(fields); ++i) packed::put32(out, 4 * i, fields[i]);
    return out;
}
// The files put one after another from `files_at`, 32 KB apart for none, each followed by the four bytes that
// stand for a gap; the file's CRC-32 is made the one its header gives the image it came from.
inline Bytes write_nkit(const Bytes& image, uint32_t files_at) {
    Bytes out(image.begin(), image.begin() + files_at);
    each_file(image, [&](size_t row) {
        const uint32_t from = get32(image, row + 4), size = get32(image, row + 8);
        packed::put32(out, row + 4, static_cast<uint32_t>(out.size()));
        out.insert(out.end(), image.begin() + from, image.begin() + from + size);
        out.resize((out.size() + 3) & ~size_t{3});
        packed::append32(out, 0x100);
    });
    std::string_view mark = "NKIT v01";
    std::copy(mark.begin(), mark.end(), out.begin() + 0x200);
    packed::put32(out, 0x208, crc32(image));
    packed::put32(out, 0x210, static_cast<uint32_t>(image.size()));
    // The four bytes at 0x20C that make the CRC-32 so: worked back from the end.
    uint32_t table[256];
    for (uint32_t i = 0; i < 256; ++i) {
        table[i] = i;
        for (int k = 0; k < 8; ++k) table[i] = table[i] & 1 ? 0xEDB88320u ^ table[i] >> 1 : table[i] >> 1;
    }
    uint32_t front = ~0u, back = ~crc32(image);
    for (size_t i = 0; i < 0x20C; ++i) front = table[(front ^ out[i]) & 0xFF] ^ front >> 8;
    const auto undo = [&](uint32_t c, uint8_t b) {
        uint32_t i = 0;
        while (table[i] >> 24 != c >> 24) ++i;
        return (c ^ table[i]) << 8 | (i ^ b);
    };
    for (size_t i = out.size(); i-- > 0x210;) back = undo(back, out[i]);
    for (int i = 4; i-- > 0;) back = undo(back, 0);
    const uint32_t patch = front ^ back;
    for (size_t i = 0; i < 4; ++i) out[0x20C + i] = static_cast<uint8_t>(patch >> 8 * i);
    return out;
}

}  // namespace qilin::disc::testing
