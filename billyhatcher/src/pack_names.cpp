// See pack_names.hpp.
#include "pack_names.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>

namespace billy::gx {
namespace {

// XXH64, from its specification.
constexpr uint64_t k1 = 0x9E3779B185EBCA87ull, k2 = 0xC2B2AE3D27D4EB4Full, k3 = 0x165667B19E3779F9ull, k4 = 0x85EBCA77C2B2AE63ull,
                   k5 = 0x27D4EB2F165667C5ull;
uint64_t mix(uint64_t lane, uint64_t word) { return std::rotl(lane + word * k2, 31) * k1; }

template <typename T>
uint64_t word(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

constexpr uint64_t kAnyPalette = 0x2424242424242424ull;
constexpr bool has_palette(unsigned format) { return format >= 8 && format <= 10; }

// The size and format go into the identity, with a mark that keeps it apart from pack_id's.
PackId identity(unsigned format, uint32_t width, uint32_t height, uint64_t texture, uint64_t palette) {
    const uint64_t shape = 0x44ull << 56 | uint64_t(format) << 48 | uint64_t(width) << 24 | height;
    return {texture ^ shape * k1, has_palette(format) ? palette ^ k3 : 0};
}

bool whole(std::string_view text, unsigned most, unsigned& value) {
    const char* const end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end && value <= most;
}
bool hash_text(std::string_view text, uint64_t& value) {
    const char* const end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, 16);
    return text.size() == 16 && parsed.ec == std::errc{} && parsed.ptr == end;
}

}  // namespace

uint64_t xxh64(const uint8_t* p, size_t bytes) {
    static_assert(std::endian::native == std::endian::little);
    const uint8_t* const end = p + bytes;
    uint64_t h = k5;
    if (bytes >= 32) {
        uint64_t lanes[4] = {k1 + k2, k2, 0, 0 - k1};
        for (; end - p >= 32; p += 32)
            for (int i = 0; i < 4; ++i) lanes[i] = mix(lanes[i], word<uint64_t>(p + 8 * i));
        h = std::rotl(lanes[0], 1) + std::rotl(lanes[1], 7) + std::rotl(lanes[2], 12) + std::rotl(lanes[3], 18);
        for (const uint64_t lane : lanes) h = (h ^ mix(0, lane)) * k1 + k4;
    }
    h += bytes;
    for (; end - p >= 8; p += 8) h = std::rotl(h ^ mix(0, word<uint64_t>(p)), 27) * k1 + k4;
    if (end - p >= 4) h = std::rotl(h ^ word<uint32_t>(p) * k1, 23) * k2 + k3, p += 4;
    for (; p != end; ++p) h = std::rotl(h ^ *p * k5, 11) * k1;
    h = (h ^ h >> 33) * k2;
    h = (h ^ h >> 29) * k3;
    return h ^ h >> 32;
}

bool parse_foreign_pack_name(std::string_view name, PackId& id) {
    std::string text(name);
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    std::string_view s = text;
    if (!s.starts_with("tex1_") || !s.ends_with(".png")) return false;
    s.remove_prefix(5), s.remove_suffix(4);
    if (s.ends_with("_arb")) s.remove_suffix(4);  // (mip levels of the pack's own: only the first is taken)
    if (s.ends_with('_')) return false;
    // The next part, up to a "_" or the end; an empty one where there is none.
    const auto next = [&] {
        const std::string_view part = s.substr(0, s.find('_'));
        s.remove_prefix(std::min(s.size(), part.size() + 1));
        return part;
    };
    const std::string_view size = next();
    const size_t x = size.find('x');
    unsigned width = 0, height = 0, format = 0;
    if (x == size.npos || !whole(size.substr(0, x), 1024, width) || !whole(size.substr(x + 1), 1024, height) || !width || !height) return false;
    std::string_view part = next();
    if (part == "m") part = next();
    uint64_t texture = 0, palette = 0;
    if (!hash_text(part, texture)) return false;
    part = next();
    const bool named_palette = !s.empty();
    if (named_palette) {
        if (part == "$") palette = kAnyPalette;
        else if (!hash_text(part, palette)) return false;
        part = next();
    }
    if (!s.empty() || !whole(part, 14, format) || named_palette != has_palette(format)) return false;
    id = identity(format, width, height, texture, palette);
    return true;
}

PackId foreign_pack_id(unsigned format, uint32_t width, uint32_t height, const uint8_t* first, size_t bytes, const uint8_t* palette,
                       size_t palette_bytes) {
    uint64_t palette_hash = 0;
    if (has_palette(format) && palette && bytes) {
        uint32_t low = 0xFFFF, high = 0;
        const auto used = [&](uint32_t entry) { low = std::min(low, entry), high = std::max(high, entry); };
        if (format == 10)  // two bytes an index, the first the higher; 14 bits count
            for (size_t i = 0; i + 1 < bytes; i += 2) used((uint32_t{first[i]} << 8 | first[i + 1]) & 0x3FFF);
        else
            for (size_t i = 0; i < bytes; ++i) {
                if (format == 9) used(first[i]);
                else used(first[i] >> 4), used(first[i] & 15);
            }
        const size_t from = std::min<size_t>(size_t{low} * 2, palette_bytes), to = std::min<size_t>(size_t{high} * 2 + 2, palette_bytes);
        palette_hash = xxh64(palette + from, to - from);
    }
    return identity(format, width, height, xxh64(first, bytes), palette_hash);
}

PackId foreign_any_palette(PackId id) {
    if (id.palette) id.palette = kAnyPalette ^ k3;
    return id;
}

}  // namespace billy::gx
