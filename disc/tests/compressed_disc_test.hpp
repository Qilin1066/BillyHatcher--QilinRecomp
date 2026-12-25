// Tests of compressed_disc.hpp with small synthetic images the tests write
// themselves: GCZ, WIA (none, purge, LZMA, LZMA2) and RVZ (none, LZMA, LZMA2,
// Zstandard, packing with the discs' pseudo-random padding), of a GameCube
// disc and of a Wii disc's partition (hash-exception lists included). The
// same file in every project that carries compressed_disc.hpp: each project's
// test program calls run_compressed_disc_tests(), and may use the writers for
// tests of its own (a Wii disc's extraction, a GameCube disc read through
// its disc library).
//
// The writers compress for real but simply: LZMA with literals only (a range
// coder and the literal coder, no matches), LZMA2 as such LZMA chunks and
// stored ones, Zstandard as raw blocks, zlib as stored blocks. The decoders
// are the libraries' own; the real images Dolphin writes are checked by hand
// (docs say how).
#pragma once

#include <algorithm>
#include <bzlib.h>
#include <cstdlib>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "compressed_disc.hpp"

namespace qilin::compressed::testing {

using Bytes = std::vector<uint8_t>;

inline void put16(Bytes& b, size_t at, uint32_t v) {
    b[at] = static_cast<uint8_t>(v >> 8);
    b[at + 1] = static_cast<uint8_t>(v);
}
inline void put32(Bytes& b, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[at + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}
inline void put64(Bytes& b, size_t at, uint64_t v) {
    put32(b, at, static_cast<uint32_t>(v >> 32));
    put32(b, at + 4, static_cast<uint32_t>(v));
}
inline void append32(Bytes& b, uint32_t v) {
    b.resize(b.size() + 4);
    put32(b, b.size() - 4, v);
}
inline void append(Bytes& b, const uint8_t* p, size_t n) { b.insert(b.end(), p, p + n); }

// ---------------------------------------------------------------- the padding, as the discs have it

// A 32 KiB window of the discs' padding from a 68-byte seed, written out
// plainly from the format's description (an independent check of the reader's).
inline Bytes padding_window(const std::array<uint8_t, 68>& seed) {
    std::vector<uint32_t> w(521);
    for (size_t i = 0; i < 17; ++i)
        w[i] = uint32_t{seed[4 * i]} << 24 | uint32_t{seed[4 * i + 1]} << 16 | uint32_t{seed[4 * i + 2]} << 8 | seed[4 * i + 3];
    for (size_t i = 17; i < 521; ++i) w[i] = (w[i - 17] << 23) ^ (w[i - 16] >> 9) ^ w[i - 1];
    const auto forward = [&] {
        for (size_t i = 0; i < 32; ++i) w[i] ^= w[i + 521 - 32];
        for (size_t i = 32; i < 521; ++i) w[i] ^= w[i - 32];
    };
    for (int i = 0; i < 4; ++i) forward();
    Bytes out;
    size_t k = 0;
    while (out.size() < 0x8000) {
        if (k == 521) {
            forward();
            k = 0;
        }
        out.push_back(static_cast<uint8_t>(w[k] >> 24));
        out.push_back(static_cast<uint8_t>(w[k] >> 18));
        out.push_back(static_cast<uint8_t>(w[k] >> 8));
        out.push_back(static_cast<uint8_t>(w[k]));
        ++k;
    }
    return out;
}

// A run of padding in a disc (or a partition's data), within one 32 KiB window.
struct Junk {
    uint64_t offset = 0;
    uint32_t size = 0;
    std::array<uint8_t, 68> seed{};
};

inline Junk make_junk(Bytes& into, uint64_t offset, uint32_t size, uint8_t salt) {
    Junk j{offset, size, {}};
    for (size_t i = 0; i < 68; ++i) j.seed[i] = static_cast<uint8_t>(i * 37 + salt * 11 + 5);
    const Bytes window = padding_window(j.seed);
    std::memcpy(into.data() + offset, window.data() + offset % 0x8000, size);
    return j;
}

// ---------------------------------------------------------------- compressors

// LZMA with literals only (lc 3, lp 0, pb 2): state 0 throughout.
struct LiteralLzma {
    std::vector<uint16_t> is_match = std::vector<uint16_t>(4, 1024);
    std::vector<uint16_t> literal = std::vector<uint16_t>(0x300 * 8, 1024);
    uint64_t low = 0;
    uint32_t range = 0xFFFFFFFFu;
    uint8_t cache = 0;
    uint64_t cache_size = 1;
    Bytes out;

    void reset_probabilities() {
        std::ranges::fill(is_match, uint16_t{1024});
        std::ranges::fill(literal, uint16_t{1024});
    }
    void reset_coder() {
        low = 0;
        range = 0xFFFFFFFFu;
        cache = 0;
        cache_size = 1;
        out.clear();
    }
    void shift_low() {
        if (static_cast<uint32_t>(low) < 0xFF000000u || (low >> 32) != 0) {
            uint8_t carry = cache;
            do {
                out.push_back(static_cast<uint8_t>(carry + static_cast<uint8_t>(low >> 32)));
                carry = 0xFF;
            } while (--cache_size != 0);
            cache = static_cast<uint8_t>(low >> 24);
        }
        ++cache_size;
        low = (low & 0x00FFFFFFu) << 8;
    }
    void bit(uint16_t& p, unsigned b) {
        const uint32_t bound = (range >> 11) * p;
        if (b == 0) {
            range = bound;
            p = static_cast<uint16_t>(p + ((2048 - p) >> 5));
        } else {
            low += bound;
            range -= bound;
            p = static_cast<uint16_t>(p - (p >> 5));
        }
        while (range < (1u << 24)) {
            range <<= 8;
            shift_low();
        }
    }
    // `position` counts from the last dictionary reset; `previous` is the byte before.
    void encode(const uint8_t* data, size_t n, uint64_t& position, uint8_t& previous) {
        for (size_t i = 0; i < n; ++i, ++position) {
            bit(is_match[position & 3], 0);
            uint16_t* probs = literal.data() + 0x300 * (previous >> 5);
            unsigned symbol = 1;
            for (int b = 7; b >= 0; --b) {
                const unsigned v = (data[i] >> b) & 1;
                bit(probs[symbol], v);
                symbol = symbol << 1 | v;
            }
            previous = data[i];
        }
    }
    Bytes finish() {
        for (int i = 0; i < 5; ++i) shift_low();
        return out;
    }
};

inline const uint8_t kLzmaProps[5] = {0x5D, 0x00, 0x00, 0x10, 0x00};  // lc 3, lp 0, pb 2; 1 MiB
inline constexpr uint8_t kLzma2DictProp = 16;                            // 1 MiB

inline Bytes lzma(const Bytes& data) {
    LiteralLzma e;
    uint64_t position = 0;
    uint8_t previous = 0;
    e.encode(data.data(), data.size(), position, previous);
    return e.finish();
}

// LZMA2: LZMA chunks of at most 24 KiB, every third piece a stored chunk instead.
inline Bytes lzma2(const Bytes& data) {
    Bytes out;
    LiteralLzma e;
    uint64_t position = 0;
    uint8_t previous = 0;
    bool first = true, after_stored = false;
    size_t piece = 0;
    for (size_t at = 0; at < data.size(); ++piece) {
        const size_t n = std::min<size_t>(data.size() - at, 0x6000);
        if (piece % 3 == 2) {
            out.push_back(first ? 1 : 2);
            out.push_back(static_cast<uint8_t>((n - 1) >> 8));
            out.push_back(static_cast<uint8_t>(n - 1));
            append(out, data.data() + at, n);
            position += n;
            previous = data[at + n - 1];
            after_stored = true;
        } else {
            const unsigned reset = first ? 3 : after_stored ? 1 : 0;
            if (reset) e.reset_probabilities();
            if (first) position = 0, previous = 0;
            e.reset_coder();
            e.encode(data.data() + at, n, position, previous);
            const Bytes packed = e.finish();
            out.push_back(static_cast<uint8_t>(0x80 | reset << 5 | ((n - 1) >> 16)));
            out.push_back(static_cast<uint8_t>((n - 1) >> 8));
            out.push_back(static_cast<uint8_t>(n - 1));
            out.push_back(static_cast<uint8_t>((packed.size() - 1) >> 8));
            out.push_back(static_cast<uint8_t>(packed.size() - 1));
            if (reset >= 2) out.push_back(0x5D);
            out.insert(out.end(), packed.begin(), packed.end());
            after_stored = false;
        }
        first = false;
        at += n;
    }
    out.push_back(0);
    return out;
}

// Zstandard: one frame (its size given) of raw blocks.
inline Bytes zstd_raw(const Bytes& data) {
    Bytes out = {0x28, 0xB5, 0x2F, 0xFD, 0xA0};  // the magic, then: one segment, a 4-byte content size
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(data.size() >> (8 * i)));
    size_t at = 0;
    do {
        const size_t n = std::min<size_t>(data.size() - at, 0x20000);
        const uint32_t block = static_cast<uint32_t>(n << 3) | (at + n == data.size() ? 1u : 0u);  // raw, last?
        for (int i = 0; i < 3; ++i) out.push_back(static_cast<uint8_t>(block >> (8 * i)));
        append(out, data.data() + at, n);
        at += n;
    } while (at < data.size());
    return out;
}

// zlib: stored blocks, and the Adler-32 it ends with.
inline Bytes zlib_stored(const Bytes& data) {
    Bytes out = {0x78, 0x01};
    size_t at = 0;
    do {
        const size_t n = std::min<size_t>(data.size() - at, 0xFFFF);
        out.push_back(at + n == data.size() ? 1 : 0);
        out.push_back(static_cast<uint8_t>(n));
        out.push_back(static_cast<uint8_t>(n >> 8));
        out.push_back(static_cast<uint8_t>(~n));
        out.push_back(static_cast<uint8_t>(~n >> 8));
        append(out, data.data() + at, n);
        at += n;
    } while (at < data.size());
    uint32_t a = 1, b = 0;
    for (const uint8_t c : data) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    append32(out, b << 16 | a);
    return out;
}

// WIA's purge: the non-zero runs as segments, then a SHA-1 of them: this one's, if a test gives it
// (compressed_disc.cpp doesn't check it), else a made-up value.
inline std::array<uint8_t, 20> (*purge_hash)(std::span<const uint8_t> segments) = nullptr;
inline Bytes purge(const Bytes& data) {
    Bytes out;
    for (size_t at = 0; at < data.size();) {
        if (data[at] == 0) {
            ++at;
            continue;
        }
        size_t end = at;
        while (end < data.size() && !(data[end] == 0 && (end + 8 >= data.size() || data[end + 8] == 0))) ++end;
        append32(out, static_cast<uint32_t>(at));
        append32(out, static_cast<uint32_t>(end - at));
        append(out, data.data() + at, end - at);
        at = end;
    }
    std::array<uint8_t, 20> hash;
    hash.fill(0xAB);
    if (purge_hash) hash = purge_hash(out);
    append(out, hash.data(), hash.size());
    return out;
}

// ---------------------------------------------------------------- writers

enum Method : uint32_t { kNone = 0, kPurge = 1, kBzip2 = 2, kLzma = 3, kLzma2 = 4, kZstd = 5 };

struct Spec {
    bool rvz = false;
    uint32_t method = kNone;
    uint32_t chunk = 0x200000;
};

// A disc as an ISO holds it, and for a Wii disc its game partition's
// decrypted data (`iso` holds anything at that data's place: it isn't stored).
struct Source {
    Bytes iso;
    std::vector<Junk> junk;  // in iso
    bool wii = false;
    uint64_t partition = 0, data_offset = 0;  // a Wii disc's partition and its data, on the disc
    Bytes data;                               // a multiple of 0x7C00 bytes
    std::vector<Junk> data_junk;              // in data
    uint32_t split = 0;                       // the sectors in the partition's first data entry (0: one entry)
    uint64_t raw_split = 0;                   // GameCube: a second raw data entry starts here (0: one entry)
};

inline Bytes compress(const Spec& spec, const Bytes& in) {
    switch (spec.method) {
    case kBzip2: {
        Bytes compressed(in.size() + in.size() / 100 + 600);
        auto size = static_cast<unsigned int>(compressed.size());
        if (BZ2_bzBuffToBuffCompress(reinterpret_cast<char*>(compressed.data()), &size,
                                    const_cast<char*>(reinterpret_cast<const char*>(in.data())),
                                    static_cast<unsigned int>(in.size()), 1, 0, 0) != BZ_OK)
            std::abort();
        compressed.resize(size);
        return compressed;
    }
    case kLzma: return lzma(in);
    case kLzma2: return lzma2(in);
    case kZstd: return zstd_raw(in);
    case kPurge: return purge(in);
    default: return in;
    }
}

struct Group {
    Bytes stored;
    bool compressed = false;
    uint32_t packed = 0;
};

// One group: `data` from `offset` (on the disc, or in the partition's data).
// The modes vary with `index` so that every path is taken.
inline Group encode_group(const Spec& spec, const Bytes& data, uint64_t offset, const std::vector<Junk>& junk, uint32_t lists,
                          uint32_t index) {
    Group g;
    if (std::ranges::all_of(data, [](uint8_t c) { return c == 0; }) && index % 2 == 0) return g;  // stored as nothing
    Bytes payload;
    if (spec.rvz) {
        // Packed when padding lies within it.
        uint64_t at = offset;
        for (const Junk& j : junk) {
            if (j.offset < offset || j.offset + j.size > offset + data.size()) continue;
            if (j.offset > at) {
                append32(payload, static_cast<uint32_t>(j.offset - at));
                append(payload, data.data() + (at - offset), j.offset - at);
            }
            append32(payload, 0x80000000u | j.size);
            append(payload, j.seed.data(), 68);
            at = j.offset + j.size;
        }
        if (!payload.empty()) {
            if (at < offset + data.size()) {
                append32(payload, static_cast<uint32_t>(offset + data.size() - at));
                append(payload, data.data() + (at - offset), offset + data.size() - at);
            }
            g.packed = static_cast<uint32_t>(payload.size());
        }
    }
    if (payload.empty()) payload = data;
    Bytes exceptions;
    for (uint32_t k = 0; k < lists; ++k) {
        const uint32_t n = (index + k) % 3;
        exceptions.push_back(0);
        exceptions.push_back(static_cast<uint8_t>(n));
        for (uint32_t e = 0; e < n * 22; ++e) exceptions.push_back(static_cast<uint8_t>(e * 3 + index));
    }
    const bool stored_plain = spec.method == kNone || (spec.rvz && index % 3 == 1);
    if (stored_plain || spec.method == kPurge) {
        g.stored = exceptions;
        while (lists && g.stored.size() % 4) g.stored.push_back(0);
        const Bytes body = stored_plain ? payload : purge(payload);
        g.stored.insert(g.stored.end(), body.begin(), body.end());
        return g;
    }
    exceptions.insert(exceptions.end(), payload.begin(), payload.end());
    g.stored = compress(spec, exceptions);
    g.compressed = true;
    return g;
}

inline Bytes write_wia(const Source& source, const Spec& spec) {
    std::vector<Group> groups;
    struct Area {
        uint64_t offset, size;
        uint32_t first, count;
    };
    std::vector<Area> raw, data_areas;
    const auto areas = [&](const Bytes& bytes, uint64_t start, uint64_t end, uint64_t chunk, const std::vector<Junk>& junk, uint32_t lists,
                           uint64_t base) {
        Area a{start, end - start, static_cast<uint32_t>(groups.size()), 0};
        for (uint64_t at = start / 0x8000 * 0x8000 - base; at + base < end; at += chunk) {
            const uint64_t n = std::min<uint64_t>(chunk, end - base - at);
            const Bytes piece(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + n));
            groups.push_back(encode_group(spec, piece, at, junk, lists, static_cast<uint32_t>(groups.size())));
            ++a.count;
        }
        return a;
    };
    const uint64_t disc = source.iso.size();
    uint32_t pd_values[2][4] = {};  // per data entry: first sector, sectors, first group, groups
    if (!source.wii && source.raw_split) {
        // Two entries, the second starting inside a block: its first chunk starts at the block.
        raw.push_back(areas(source.iso, 0x80, source.raw_split, spec.chunk, source.junk, 0, 0));
        raw.push_back(areas(source.iso, source.raw_split, disc, spec.chunk, source.junk, 0, 0));
    } else if (!source.wii) {
        raw.push_back(areas(source.iso, 0x80, disc, spec.chunk, source.junk, 0, 0));
    } else {
        raw.push_back(areas(source.iso, 0x80, source.data_offset, spec.chunk, source.junk, 0, 0));
        const uint64_t sectors = source.data.size() / 0x7C00, chunk_data = spec.chunk / 0x8000 * 0x7C00;
        const uint32_t lists = std::max<uint32_t>(1, spec.chunk / 0x200000);
        const uint64_t split = source.split ? source.split : sectors;
        const uint64_t first_sector = source.data_offset / 0x8000;
        uint64_t sector = 0;
        for (int e = 0; e < 2 && sector < sectors; ++e) {
            const uint64_t n = e == 0 ? split : sectors - split;
            const uint32_t first = static_cast<uint32_t>(groups.size());
            for (uint64_t at = sector * 0x7C00; at < (sector + n) * 0x7C00; at += chunk_data) {
                const uint64_t size = std::min<uint64_t>(chunk_data, (sector + n) * 0x7C00 - at);
                const Bytes piece(source.data.begin() + static_cast<std::ptrdiff_t>(at),
                                  source.data.begin() + static_cast<std::ptrdiff_t>(at + size));
                groups.push_back(encode_group(spec, piece, at, source.data_junk, lists, static_cast<uint32_t>(groups.size())));
            }
            pd_values[e][0] = static_cast<uint32_t>(first_sector + sector);
            pd_values[e][1] = static_cast<uint32_t>(n);
            pd_values[e][2] = first;
            pd_values[e][3] = static_cast<uint32_t>(groups.size() - first);
            sector += n;
        }
        const uint64_t data_end = source.data_offset + sectors * 0x8000;
        if (data_end < disc) raw.push_back(areas(source.iso, data_end, disc, spec.chunk, source.junk, 0, 0));
    }

    Bytes file(0x124, 0);
    std::memcpy(file.data(), spec.rvz ? "RVZ\x01" : "WIA\x01", 4);
    put32(file, 4, 0x01000000u);
    put32(file, 8, spec.rvz ? 0x00030000u : 0x00090000u);
    put32(file, 12, 0xDC);
    put64(file, 0x24, disc);
    const size_t d = 0x48;
    put32(file, d, source.wii ? 2 : 1);
    put32(file, d + 4, spec.method);
    put32(file, d + 0xC, spec.chunk);
    std::memcpy(file.data() + d + 0x10, source.iso.data(), 0x80);
    if (spec.method == kLzma) {
        file[d + 0xD4] = 5;
        std::memcpy(file.data() + d + 0xD5, kLzmaProps, 5);
    } else if (spec.method == kLzma2) {
        file[d + 0xD4] = 1;
        file[d + 0xD5] = kLzma2DictProp;
    }
    if (source.wii) {
        put32(file, d + 0x90, 1);
        put32(file, d + 0x94, 48);
        put64(file, d + 0x98, file.size());
        Bytes part(48, 0);
        for (int e = 0; e < 2; ++e)
            for (int k = 0; k < 4; ++k) put32(part, 16 + 16 * e + 4 * k, pd_values[e][k]);
        file.insert(file.end(), part.begin(), part.end());
    }
    // The groups' data, each at a multiple of 4.
    Bytes group_table;
    for (const Group& g : groups) {
        while (file.size() % 4) file.push_back(0);
        const size_t entry = group_table.size();
        group_table.resize(entry + (spec.rvz ? 12 : 8));
        put32(group_table, entry, g.stored.empty() ? 0 : static_cast<uint32_t>(file.size() / 4));
        put32(group_table, entry + 4, static_cast<uint32_t>(g.stored.size()) | (spec.rvz && g.compressed ? 0x80000000u : 0));
        if (spec.rvz) put32(group_table, entry + 8, g.packed);
        file.insert(file.end(), g.stored.begin(), g.stored.end());
    }
    Bytes raw_table;
    for (const Area& a : raw) {
        const size_t entry = raw_table.size();
        raw_table.resize(entry + 24);
        put64(raw_table, entry, a.offset);
        put64(raw_table, entry + 8, a.size);
        put32(raw_table, entry + 16, a.first);
        put32(raw_table, entry + 20, a.count);
    }
    // The tables, compressed as the groups are (purge included).
    const Bytes raw_stored = compress(spec, raw_table), groups_stored = compress(spec, group_table);
    while (file.size() % 4) file.push_back(0);
    put32(file, d + 0xB4, static_cast<uint32_t>(raw.size()));
    put64(file, d + 0xB8, file.size());
    put32(file, d + 0xC0, static_cast<uint32_t>(raw_stored.size()));
    file.insert(file.end(), raw_stored.begin(), raw_stored.end());
    put32(file, d + 0xC4, static_cast<uint32_t>(groups.size()));
    put64(file, d + 0xC8, file.size());
    put32(file, d + 0xD0, static_cast<uint32_t>(groups_stored.size()));
    file.insert(file.end(), groups_stored.begin(), groups_stored.end());
    put64(file, 0x2C, file.size());
    return file;
}

inline void append32le(Bytes& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

// GCZ: every other block stored as it is (the pointer's top bit), the rest as zlib streams
// (`all_stored`: every block stored as it is).
inline Bytes write_gcz(const Bytes& iso, uint32_t block, bool all_stored = false) {
    const uint32_t count = static_cast<uint32_t>((iso.size() + block - 1) / block);
    Bytes data;
    std::vector<uint64_t> pointers;
    std::vector<uint32_t> hashes;  // Adler-32 of each block as stored
    const auto adler = [](const uint8_t* p, size_t n) {
        uint32_t a = 1, b = 0;
        for (size_t k = 0; k < n; ++k) {
            a = (a + p[k]) % 65521;
            b = (b + a) % 65521;
        }
        return b << 16 | a;
    };
    for (uint32_t i = 0; i < count; ++i) {
        const size_t at = size_t{i} * block, n = std::min<size_t>(block, iso.size() - at);
        const Bytes piece(iso.begin() + static_cast<std::ptrdiff_t>(at), iso.begin() + static_cast<std::ptrdiff_t>(at + n));
        const size_t from = data.size();
        if (i % 2 || all_stored) {
            pointers.push_back(data.size() | 1ull << 63);
            data.insert(data.end(), piece.begin(), piece.end());
        } else {
            pointers.push_back(data.size());
            const Bytes z = zlib_stored(piece);
            data.insert(data.end(), z.begin(), z.end());
        }
        hashes.push_back(adler(data.data() + from, data.size() - from));
    }
    Bytes file(32, 0);
    const auto le = [&](size_t at, uint64_t v, int n) {
        for (int i = 0; i < n; ++i) file[at + i] = static_cast<uint8_t>(v >> (8 * i));
    };
    le(0, 0xB10BC001u, 4);
    le(8, data.size(), 8);
    le(16, iso.size(), 8);
    le(24, block, 4);
    le(28, count, 4);
    for (const uint64_t p : pointers) {
        file.resize(file.size() + 8);
        for (int i = 0; i < 8; ++i) file[file.size() - 8 + i] = static_cast<uint8_t>(p >> (8 * i));
    }
    for (const uint32_t h : hashes) append32le(file, h);
    file.insert(file.end(), data.begin(), data.end());
    return file;
}

// ---------------------------------------------------------------- sample discs

// A GameCube disc of `size` bytes: a header, patterned bytes, zero stretches
// (whole chunks among them) and padding runs.
inline Source gamecube_sample(uint64_t size = 0x60000) {
    Source s;
    s.iso.assign(size, 0);
    for (uint64_t i = 0x80; i < size; ++i) s.iso[i] = static_cast<uint8_t>((i * 131 + (i >> 9) * 7) ^ (i >> 13));
    const char id[] = "GQLE01";
    std::memcpy(s.iso.data(), id, 6);
    s.iso[7] = 2;
    std::memcpy(s.iso.data() + 0x20, "QILIN SAMPLE", 12);
    put32(s.iso, 0x1C, kGameCubeMagic);
    std::fill(s.iso.begin() + 0x10000, s.iso.begin() + 0x20000, uint8_t{0});  // whole chunks of zeros
    std::fill(s.iso.begin() + 0x2A000, s.iso.begin() + 0x2A100, uint8_t{0});
    s.junk.push_back(make_junk(s.iso, 0x30123, 0x2000, 1));
    s.junk.push_back(make_junk(s.iso, 0x48000, 0x8000, 2));
    s.junk.push_back(make_junk(s.iso, 0x52000, 0x5FFC, 3));
    return s;
}

// A Wii disc whose game partition holds a small file system: boot.bin
// (offsets >> 2), bi2.bin, an apploader, main.dol, the FST and its files,
// padding between them. `files` gets each file's path and bytes.
struct WiiFile {
    std::string path;
    uint64_t offset = 0;  // in the partition's data
    uint32_t size = 0;
};
inline Source wii_sample(std::vector<WiiFile>* files = nullptr) {
    Source s;
    s.wii = true;
    s.partition = 0x50000;
    s.data_offset = 0x70000;
    s.split = 3;
    const uint64_t sectors = 8;
    s.iso.assign(s.data_offset + sectors * 0x8000, 0);
    for (uint64_t i = 0x80; i < s.iso.size(); ++i) s.iso[i] = static_cast<uint8_t>(i * 29 + (i >> 11));
    std::fill(s.iso.begin() + 0x40000, s.iso.begin() + 0x50000, uint8_t{0});
    std::memcpy(s.iso.data(), "RQLE01", 6);
    s.iso[7] = 1;
    std::memcpy(s.iso.data() + 0x20, "QILIN WII SAMPLE", 16);
    put32(s.iso, 0x18, kWiiMagic);
    put32(s.iso, 0x40000, 1);                  // one partition in the first table...
    put32(s.iso, 0x40004, 0x40020 >> 2);       // ...listed at 0x40020
    put32(s.iso, 0x40020, static_cast<uint32_t>(s.partition >> 2));
    put32(s.iso, 0x40024, 0);                  // the game's
    std::memcpy(s.iso.data() + 0x4E000, "\0\0\0\x01region", 10);
    const uint64_t p = s.partition;
    std::fill(s.iso.begin() + static_cast<std::ptrdiff_t>(p), s.iso.begin() + static_cast<std::ptrdiff_t>(s.data_offset), uint8_t{0});
    for (uint64_t i = 0; i < 0x2A4; ++i) s.iso[p + i] = static_cast<uint8_t>(i + 1);      // the ticket
    put32(s.iso, p + 0x2A4, 0x208);                                                       // the TMD
    put32(s.iso, p + 0x2A8, 0x2C0 >> 2);
    put32(s.iso, p + 0x2AC, 0x400);                                                       // the certificates
    put32(s.iso, p + 0x2B0, 0x500 >> 2);
    put32(s.iso, p + 0x2B4, 0x8000 >> 2);                                                 // the H3 table
    put32(s.iso, p + 0x2B8, static_cast<uint32_t>((s.data_offset - p) >> 2));
    put32(s.iso, p + 0x2BC, static_cast<uint32_t>(sectors * 0x8000 >> 2));
    for (uint64_t i = 0x2C0; i < 0x900; ++i) s.iso[p + i] = static_cast<uint8_t>(i * 5);
    for (uint64_t i = 0x8000; i < 0x20000; ++i) s.iso[p + i] = static_cast<uint8_t>(i >> 4);
    s.junk.push_back(make_junk(s.iso, 0x6C010, 0x3FF0, 4));

    Bytes& d = s.data;
    d.assign(sectors * 0x7C00, 0);
    std::memcpy(d.data(), "RQLE01", 6);
    std::memcpy(d.data() + 0x20, "QILIN WII SAMPLE", 16);
    put32(d, 0x18, kWiiMagic);
    for (uint64_t i = 0x440; i < 0x2440; ++i) d[i] = static_cast<uint8_t>(i * 3);  // bi2.bin
    std::memcpy(d.data() + 0x2440, "2026/12/17", 10);                            // the apploader
    put32(d, 0x2440 + 0x14, 0x200);
    put32(d, 0x2440 + 0x18, 0x10);
    for (uint64_t i = 0x2460; i < 0x2670; ++i) d[i] = static_cast<uint8_t>(i * 7 + 1);
    // main.dol at 0x4000: one text section of 0x400 bytes.
    put32(d, 0x4000, 0x100);
    put32(d, 0x4000 + 0x48, 0x80003100u);
    put32(d, 0x4000 + 0x90, 0x400);
    put32(d, 0x4000 + 0xE0, 0x80003100u);
    for (uint64_t i = 0x4100; i < 0x4500; ++i) d[i] = static_cast<uint8_t>(i * 11);
    // The files.
    std::vector<WiiFile> list = {{"opening.bnr", 0x6800, 0x40}, {"data/big.bin", 0x7000, 0x12345}, {"data/empty.txt", 0, 0},
                                 {"readme.txt", 0x2A000, 777}};
    for (const WiiFile& f : list)
        for (uint64_t i = 0; i < f.size; ++i) d[f.offset + i] = static_cast<uint8_t>((i * 13) ^ (f.offset >> 8) ^ (i >> 7));
    // The FST at 0x6000: root, opening.bnr, data/, data/big.bin, data/empty.txt, readme.txt.
    Bytes fst(6 * 12, 0);
    Bytes names;
    names.reserve(64);
    const auto entry = [&](size_t i, bool dir, const char* name, uint32_t a, uint32_t b) {
        put32(fst, i * 12, (dir ? 0x01000000u : 0) | static_cast<uint32_t>(names.size()));
        put32(fst, i * 12 + 4, a);
        put32(fst, i * 12 + 8, b);
        // (One at a time: GCC 14 warns of an overflow in the range's insert that can't happen.)
        for (const char* c = name; *c; ++c) names.push_back(static_cast<uint8_t>(*c));
        names.push_back(0);
    };
    entry(0, true, "", 0, 6);
    names.clear();
    entry(1, false, "opening.bnr", 0x6800 >> 2, 0x40);
    entry(2, true, "data", 0, 5);
    entry(3, false, "big.bin", 0x7000 >> 2, 0x12345);
    entry(4, false, "empty.txt", 0, 0);
    entry(5, false, "readme.txt", 0x2A000 >> 2, 777);
    put32(fst, 0, 0x01000000u);  // the root's name: none
    fst.insert(fst.end(), names.begin(), names.end());
    while (fst.size() % 4) fst.push_back(0);
    std::memcpy(d.data() + 0x6000, fst.data(), fst.size());
    put32(d, 0x420, 0x4000 >> 2);
    put32(d, 0x424, 0x6000 >> 2);
    put32(d, 0x428, static_cast<uint32_t>(fst.size() >> 2));
    put32(d, 0x42C, static_cast<uint32_t>(fst.size() >> 2));
    s.data_junk.push_back(make_junk(d, 0x22100, 0x3000, 5));
    s.data_junk.push_back(make_junk(d, 0x30010, 0x7FF0, 6));
    if (files) *files = list;
    return s;
}

// ---------------------------------------------------------------- the tests

struct Checker {
    int failures = 0;
    void check(bool ok, const char* what, const std::string& detail = {}) {
        if (ok) return;
        ++failures;
        std::fprintf(stderr, "compressed_disc: FAILED %s%s%s\n", what, detail.empty() ? "" : ": ", detail.c_str());
    }
};

inline ReadFn reader(const Bytes& file) {
    return [&file](uint64_t offset, std::span<uint8_t> out) {
        if (offset > file.size() || out.size() > file.size() - offset) return false;
        std::memcpy(out.data(), file.data() + offset, out.size());
        return true;
    };
}

// Reads of `expected` through `read`: whole, and in odd pieces across chunk boundaries.
template <class Read>
inline bool reads_back(const Bytes& expected, Read read, std::string& why) {
    Bytes got(expected.size());
    if (auto r = read(0, std::span(got)); !r) return why = r.error(), false;
    if (got != expected) {
        const size_t at = static_cast<size_t>(std::ranges::mismatch(got, expected).in1 - got.begin());
        return why = "differs at " + std::to_string(at), false;
    }
    uint64_t seed = 12345;
    for (int k = 0; k < 40; ++k) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        const uint64_t offset = (seed >> 20) % expected.size();
        const uint64_t n = std::min<uint64_t>((seed >> 44) % 0x9000 + 1, expected.size() - offset);
        Bytes piece(static_cast<size_t>(n));
        if (auto r = read(offset, std::span(piece)); !r) return why = r.error(), false;
        if (!std::equal(piece.begin(), piece.end(), expected.begin() + static_cast<std::ptrdiff_t>(offset)))
            return why = "a read at " + std::to_string(offset) + " differs", false;
    }
    return true;
}

inline int run_compressed_disc_tests() {
    Checker c;
    std::string why;
    const auto label = [](const char* kind, const Spec& spec) {
        static const char* methods[] = {"none", "purge", "bzip2", "LZMA", "LZMA2", "zstd"};
        return std::string(kind) + (spec.rvz ? " RVZ " : " WIA ") + methods[spec.method] + " chunk " + std::to_string(spec.chunk);
    };

    // A GameCube disc in every method.
    const Source gc = gamecube_sample();
    const Spec gc_specs[] = {{false, kNone, 0x200000}, {false, kPurge, 0x200000}, {false, kLzma, 0x200000}, {false, kLzma2, 0x200000},
                             {true, kNone, 0x8000},    {true, kZstd, 0x8000},     {true, kLzma, 0x10000},   {true, kLzma2, 0x8000},
                             {true, kZstd, 0x400000}, {false, kBzip2, 0x200000}, {true, kBzip2, 0x8000}};
    for (const Spec& spec : gc_specs) {
        const std::string name = label("GameCube", spec);
        const Bytes file = write_wia(gc, spec);
        auto image = Image::open(reader(file), file.size());
        c.check(image.has_value(), name.c_str(), image ? "" : image.error());
        if (!image) continue;
        c.check(image->format() == (spec.rvz ? Format::rvz : Format::wia) && image->disc_type() == DiscType::gamecube &&
                    image->disc_size() == gc.iso.size() && image->partitions().empty() &&
                    std::equal(image->header().begin(), image->header().end(), gc.iso.begin()),
                (name + ": header").c_str());
        c.check(reads_back(gc.iso, [&](uint64_t o, std::span<uint8_t> out) { return image->read_disc(o, out); }, why), name.c_str(), why);
        uint8_t past[2];
        c.check(!image->read_disc(gc.iso.size() - 1, past), (name + ": a read past the end fails").c_str());
        // Cut short: an error, not a crash.
        const Bytes cut(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(file.size() * 2 / 3));
        auto short_image = Image::open(reader(cut), cut.size());
        if (short_image) {
            Bytes all(gc.iso.size());
            c.check(!short_image->read_disc(0, all), (name + ": cut short").c_str());
        }
    }
    {
        const Bytes file = write_gcz(gc.iso, 0x4000);
        auto image = Image::open(reader(file), file.size());
        c.check(image.has_value(), "GameCube GCZ", image ? "" : image.error());
        if (image) {
            c.check(image->format() == Format::gcz && image->disc_type() == DiscType::gamecube && image->disc_size() == gc.iso.size(),
                    "GameCube GCZ: header");
            c.check(reads_back(gc.iso, [&](uint64_t o, std::span<uint8_t> out) { return image->read_disc(o, out); }, why), "GameCube GCZ",
                    why);
        }
        Bytes damaged = file;
        damaged[32 + 12 * ((gc.iso.size() + 0x3FFF) / 0x4000) + 100] ^= 0x55;  // inside the first block, a zlib stream
        auto bad = Image::open(reader(damaged), damaged.size());
        if (bad) {
            Bytes all(gc.iso.size());
            c.check(!bad->read_disc(0, all), "GameCube GCZ: a damaged block is an error");
        }
        // A block stored as it is (block 1) has only its checksum to show it damaged.
        Bytes flipped = file;
        const size_t blocks = (gc.iso.size() + 0x3FFF) / 0x4000;
        uint64_t second = 0;
        for (int i = 0; i < 8; ++i) second |= uint64_t{file[32 + 8 + i]} << (8 * i);
        flipped[32 + 12 * blocks + static_cast<size_t>(second & ~(1ull << 63)) + 7] ^= 0x01;
        auto bad_stored = Image::open(reader(flipped), flipped.size());
        if (bad_stored) {
            uint8_t b[16];
            const auto r = bad_stored->read_disc(0x4000, b);
            c.check(!r && r.error().find("damaged") != std::string::npos, "GameCube GCZ: a damaged stored block is an error");
            c.check(bad_stored->read_disc(0x8000, b).has_value(), "GameCube GCZ: the blocks around it still read");
        }
    }
    {
        // Every block stored as it is: long reads go straight to the file, checksums still checked.
        const Bytes file = write_gcz(gc.iso, 0x4000, true);
        auto image = Image::open(reader(file), file.size());
        c.check(image.has_value(), "GameCube GCZ stored", image ? "" : image.error());
        if (image)
            c.check(reads_back(gc.iso, [&](uint64_t o, std::span<uint8_t> out) { return image->read_disc(o, out); }, why),
                    "GameCube GCZ stored", why);
        Bytes flipped = file;
        const size_t blocks = (gc.iso.size() + 0x3FFF) / 0x4000;
        flipped[32 + 12 * blocks + 3 * 0x4000 + 9] ^= 0x10;  // inside block 3
        auto bad = Image::open(reader(flipped), flipped.size());
        if (bad) {
            Bytes run(0x10000);
            const auto r = bad->read_disc(0x4000, run);
            c.check(!r && r.error().find("block 3 is damaged") != std::string::npos,
                    "GameCube GCZ stored: a damaged block in a long read is an error", r ? "" : r.error());
            c.check(bad->read_disc(0x14000, run).has_value(), "GameCube GCZ stored: the run after it still reads");
        }
    }
    {
        // A second raw data entry starting inside a block, its first chunk overlapping the first entry's last.
        Source split = gc;
        split.raw_split = 0x9010;
        for (const Spec& spec : {Spec{false, kNone, 0x200000}, Spec{true, kZstd, 0x8000}}) {
            const std::string name = label("GameCube split", spec);
            const Bytes file = write_wia(split, spec);
            auto image = Image::open(reader(file), file.size());
            c.check(image.has_value(), name.c_str(), image ? "" : image.error());
            if (image)
                c.check(reads_back(gc.iso, [&](uint64_t o, std::span<uint8_t> out) { return image->read_disc(o, out); }, why),
                        name.c_str(), why);
        }
    }
    {
        // An RVZ from before version 0.3 (Dolphin's betas) is refused, not read as other bytes.
        Bytes early = write_wia(gc, {true, kZstd, 0x8000});
        put32(early, 4, 0x00020000u);
        put32(early, 8, 0x00020000u);
        auto image = Image::open(reader(early), early.size());
        c.check(!image && image.error().find("early version") != std::string::npos, "RVZ: an early version is refused");
    }
    {
        const Bytes file = write_wia(gc, {false, kBzip2, 0x200000});
        const Bytes junk = {'N', 'O', 'P', 'E', 0, 0, 0, 0};
        c.check(!Image::open(reader(junk), junk.size()), "not an image");
        c.check(detect(std::span(file).first(4)) == Format::wia && !detect(std::span(junk)), "detect");
    }

    // A Wii disc: its game partition decrypted, the rest as it is.
    const Source wii = wii_sample();
    const Spec wii_specs[] = {{false, kNone, 0x200000}, {false, kPurge, 0x200000}, {false, kLzma2, 0x200000}, {false, kLzma, 0x400000},
                              {true, kZstd, 0x8000},    {true, kNone, 0x8000},     {true, kLzma2, 0x10000},  {true, kZstd, 0x400000}};
    const Bytes outside(wii.iso.begin(), wii.iso.begin() + static_cast<std::ptrdiff_t>(wii.data_offset));
    for (const Spec& spec : wii_specs) {
        const std::string name = label("Wii", spec);
        const Bytes file = write_wia(wii, spec);
        auto image = Image::open(reader(file), file.size());
        c.check(image.has_value(), name.c_str(), image ? "" : image.error());
        if (!image) continue;
        c.check(image->disc_type() == DiscType::wii && image->partitions().size() == 1 && image->data_partition() == 0u,
                (name + ": partitions").c_str());
        if (image->partitions().size() != 1) continue;
        const Partition& p = image->partitions()[0];
        c.check(p.offset == wii.partition && p.type == 0 && p.data_offset == wii.data_offset && p.size() == wii.data.size() && p.readable,
                (name + ": the partition").c_str());
        c.check(reads_back(wii.data, [&](uint64_t o, std::span<uint8_t> out) { return image->read_partition(0, o, out); }, why),
                (name + ": partition data").c_str(), why);
        c.check(reads_back(outside, [&](uint64_t o, std::span<uint8_t> out) { return image->read_disc(o, out); }, why),
                (name + ": outside the partition").c_str(), why);
        uint8_t encrypted[16];
        c.check(!image->read_disc(wii.data_offset + 0x100, encrypted), (name + ": no encrypted data").c_str());
        c.check(!image->read_partition(0, wii.data.size() - 4, encrypted), (name + ": a read past the partition fails").c_str());
    }
    {
        const Bytes file = write_gcz(wii.iso, 0x8000);
        auto image = Image::open(reader(file), file.size());
        c.check(image && image->disc_type() == DiscType::wii && image->partitions().size() == 1 && !image->partitions()[0].readable,
                "Wii GCZ: encrypted partition", image ? "" : image.error());
        if (image) {
            c.check(reads_back(wii.iso, [&](uint64_t o, std::span<uint8_t> out) { return image->read_disc(o, out); }, why), "Wii GCZ", why);
            uint8_t b[4];
            c.check(!image->read_partition(0, 0, b), "Wii GCZ: no decrypted data");
        }
    }
    return c.failures;
}

}  // namespace qilin::compressed::testing
