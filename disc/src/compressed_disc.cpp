// Compressed disc images (compressed_disc.hpp). Written from the formats'
// descriptions (the header's), not from another reader's code. Runtime code:
// no std::format.
#include "compressed_disc.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include <LzmaDec.h>  // the LZMA SDK's decoder (libchdr's copy): LZMA, and LZMA2's chunks below
#include <bzlib.h>    // WIA and RVZ bzip2 streams
#include <miniz.h>    // zlib streams (GCZ)
#include <zstd.h>     // RVZ's Zstandard

// Exported by LzmaDec.c (LZMA2's decoder resets the state with it) but not
// declared in its header. Declared after it on purpose: libchdr's LzmaDec.h
// renames the LZMA SDK's functions by macro (CHDR_LzmaDec_InitDicAndState,
// the symbol chdr-lzma exports), and this name goes through that macro too.
extern "C" void LzmaDec_InitDicAndState(CLzmaDec* p, BoolInt initDic, BoolInt initState);

namespace qilin::compressed {

namespace {

constexpr uint64_t kWiiBlock = 0x8000, kWiiBlockData = 0x7C00;  // a Wii disc block, and its data without hashes
constexpr uint64_t kExceptionSpan = 0x200000;  // the data one hash-exception list covers (WIA)
constexpr uint32_t kExceptionSize = 22;        // an exception: a u16 offset and a SHA-1
constexpr uint32_t kMaxExceptions = 52 * 64;   // per list: enough for every hash and its padding
constexpr uint64_t kPartitionTable = 0x40000;
constexpr size_t kCacheEntries = 16;
constexpr uint64_t kCacheBytes = 96ull << 20;
constexpr uint64_t kMaxChunk = 64ull << 20;    // larger chunks than any tool makes are refused
constexpr uint64_t kMaxTable = 256ull << 20;   // the same for the tables
constexpr uint64_t kMaxDisc = 16ull << 30;     // the largest disc, a Wii's of two layers, is 8.5 GB

enum Method : uint32_t { kNone = 0, kPurge = 1, kBzip2 = 2, kLzma = 3, kLzma2 = 4, kZstd = 5 };

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) {
    return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]};
}
uint64_t be64(const uint8_t* p) { return uint64_t{be32(p)} << 32 | be32(p + 4); }
uint32_t le32(const uint8_t* p) {
    return uint32_t{p[0]} | uint32_t{p[1]} << 8 | uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24;
}
uint64_t le64(const uint8_t* p) { return uint64_t{le32(p)} | uint64_t{le32(p + 4)} << 32; }

std::unexpected<std::string> fail(std::string message) { return std::unexpected(std::move(message)); }

std::string hex(uint64_t value) {
    static const char digits[] = "0123456789ABCDEF";
    std::string text;
    do {
        text.insert(text.begin(), digits[value & 15]);
        value >>= 4;
    } while (value);
    return "0x" + text;
}
std::string num(uint64_t value) { return std::to_string(value); }

std::string_view method_name(uint32_t method) {
    switch (method) {
    case kNone: return "none";
    case kPurge: return "purge";
    case kBzip2: return "bzip2";
    case kLzma: return "LZMA";
    case kLzma2: return "LZMA2";
    case kZstd: return "Zstandard";
    }
    return "unknown";
}

// ---------------------------------------------------------------- decompressors

void* lzma_alloc(ISzAllocPtr, size_t size) { return std::malloc(size); }
void lzma_free(ISzAllocPtr, void* address) { std::free(address); }
const ISzAlloc kLzmaAlloc = {lzma_alloc, lzma_free};

// An LZMA decoder whose dictionary is the output itself (it all fits in memory).
struct Lzma {
    CLzmaDec dec;
    Lzma() { LzmaDec_CONSTRUCT(&dec); }
    ~Lzma() { LzmaDec_FreeProbs(&dec, &kLzmaAlloc); }
    Lzma(const Lzma&) = delete;
    Lzma& operator=(const Lzma&) = delete;
    bool init(const uint8_t props[5], std::span<uint8_t> out) {
        if (LzmaDec_AllocateProbs(&dec, props, 5, &kLzmaAlloc) != SZ_OK) return false;
        dec.dic = out.data();
        dec.dicBufSize = out.size();
        LzmaDec_Init(&dec);
        return true;
    }
};

// LZMA (the SDK's five property bytes): up to out.size() bytes; how many came out.
Result<size_t> unlzma(std::span<const uint8_t> in, const uint8_t props[5], std::span<uint8_t> out) {
    Lzma lzma;
    if (!lzma.init(props, out)) return fail("its LZMA properties are invalid");
    SizeT in_size = in.size();
    ELzmaStatus status;
    // An error after some output is where the data ends: a stream without an
    // end marker, decoded on into its last bytes. The caller checks the length.
    if (LzmaDec_DecodeToDic(&lzma.dec, out.size(), in.data(), &in_size, LZMA_FINISH_ANY, &status) != SZ_OK && lzma.dec.dicPos == 0)
        return fail("its LZMA data is damaged");
    return lzma.dec.dicPos;
}

// LZMA2: chunks, each starting with a control byte. 0x00 ends the stream;
// 0x01 and 0x02 are a stored chunk (0x01 resetting the dictionary) of a
// big-endian u16 + 1 bytes; 0x80 to 0xFF an LZMA chunk: the unpacked size's
// top bits in the control's low five, a big-endian u16 (unpacked size - 1,
// low bits) and another (packed size - 1), then, if it says so, a property
// byte (lc, lp, pb as LZMA's first). Bits 5 and 6 of the control say what is
// reset first: 0 nothing (only the range coder), 1 the state, 2 the state
// and the properties, 3 those and the dictionary.
Result<size_t> unlzma2(std::span<const uint8_t> in, uint8_t dict_prop, std::span<uint8_t> out) {
    if (dict_prop > 40) return fail("its LZMA2 dictionary size is invalid");
    const uint32_t dict_size = dict_prop == 40 ? 0xFFFFFFFFu : (2u | (dict_prop & 1u)) << (dict_prop / 2 + 11);
    // Probabilities for the most literal context bits LZMA2 allows (lc + lp = 4).
    const uint8_t props[5] = {4, static_cast<uint8_t>(dict_size), static_cast<uint8_t>(dict_size >> 8),
                              static_cast<uint8_t>(dict_size >> 16), static_cast<uint8_t>(dict_size >> 24)};
    Lzma lzma;
    if (!lzma.init(props, out)) return fail("its LZMA2 dictionary size is invalid");
    CLzmaDec& dec = lzma.dec;
    bool need_dictionary = true, need_properties = true;
    size_t at = 0;
    for (;;) {
        if (at >= in.size()) return fail("its LZMA2 data ends without an end marker");
        const uint8_t control = in[at++];
        if (control == 0) return dec.dicPos;
        if (control == 1 || control == 2) {
            if (in.size() - at < 2) return fail("its LZMA2 data ends inside a chunk header");
            const size_t size = size_t{be16(&in[at])} + 1;
            at += 2;
            if (control == 2 && need_dictionary) return fail("its LZMA2 data starts without a dictionary reset");
            need_dictionary = false;
            if (in.size() - at < size) return fail("its LZMA2 data ends inside a stored chunk");
            if (out.size() - dec.dicPos < size) return fail("its LZMA2 data is longer than a chunk");
            LzmaDec_InitDicAndState(&dec, control == 1, 0);
            std::memcpy(out.data() + dec.dicPos, in.data() + at, size);
            dec.dicPos += size;
            if (dec.checkDicSize == 0 && dec.prop.dicSize - dec.processedPos <= size) dec.checkDicSize = dec.prop.dicSize;
            dec.processedPos += static_cast<UInt32>(size);
            at += size;
            continue;
        }
        if (control < 0x80) return fail("its LZMA2 data has an invalid control byte " + hex(control));
        if (in.size() - at < 4) return fail("its LZMA2 data ends inside a chunk header");
        const unsigned reset = (control >> 5) & 3;
        const size_t unpacked = ((size_t{control} & 0x1F) << 16) + be16(&in[at]) + 1;
        const size_t packed = size_t{be16(&in[at + 2])} + 1;
        at += 4;
        if (reset >= 2) {
            if (at >= in.size()) return fail("its LZMA2 data ends inside a chunk header");
            unsigned d = in[at++];
            if (d >= 9 * 5 * 5) return fail("its LZMA2 properties are invalid");
            const unsigned lc = d % 9;
            d /= 9;
            const unsigned lp = d % 5, pb = d / 5;
            if (lc + lp > 4) return fail("its LZMA2 properties are invalid");
            dec.prop.lc = static_cast<Byte>(lc);
            dec.prop.lp = static_cast<Byte>(lp);
            dec.prop.pb = static_cast<Byte>(pb);
            need_properties = false;
        } else if (need_properties) {
            return fail("its LZMA2 data starts without properties");
        }
        if (reset == 3) need_dictionary = false;
        else if (need_dictionary) return fail("its LZMA2 data starts without a dictionary reset");
        if (in.size() - at < packed) return fail("its LZMA2 data ends inside a chunk");
        if (out.size() - dec.dicPos < unpacked) return fail("its LZMA2 data is longer than a chunk");
        LzmaDec_InitDicAndState(&dec, reset == 3, reset > 0);
        SizeT in_size = packed;
        ELzmaStatus status;
        const SizeT target = dec.dicPos + unpacked;
        if (LzmaDec_DecodeToDic(&dec, target, in.data() + at, &in_size, LZMA_FINISH_ANY, &status) != SZ_OK ||
            dec.dicPos != target || in_size != packed)
            return fail("its LZMA2 data is damaged");
        at += packed;
    }
}

Result<size_t> unbzip2(std::span<const uint8_t> in, std::span<uint8_t> out) {
    if (in.size() > std::numeric_limits<unsigned int>::max() || out.size() > std::numeric_limits<unsigned int>::max())
        return fail("its bzip2 chunk exceeds libbzip2's size limit");
    unsigned int size = static_cast<unsigned int>(out.size());
    const int status = BZ2_bzBuffToBuffDecompress(reinterpret_cast<char*>(out.data()), &size,
                                                 const_cast<char*>(reinterpret_cast<const char*>(in.data())),
                                                 static_cast<unsigned int>(in.size()), 0, 0);
    if (status == BZ_OUTBUFF_FULL) return fail("its bzip2 data exceeds the expected output size");
    if (status != BZ_OK) return fail("its bzip2 data is damaged (libbzip2 status " + std::to_string(status) + ")");
    return size;
}

Result<size_t> unzstd(std::span<const uint8_t> in, std::span<uint8_t> out) {
    const size_t n = ZSTD_decompress(out.data(), out.size(), in.data(), in.size());
    if (ZSTD_isError(n)) return fail("its Zstandard data is damaged");  // (this build of the library has no names for its errors)
    return n;
}

// ---------------------------------------------------------------- RVZ's padding

// The pseudo-random padding of GameCube and Wii discs: a lagged Fibonacci
// generator (xor, j = 32, k = 521) whose 521 words are filled from a 17-word
// seed, advanced four times before the first byte, and once more after each
// 521 words. A word gives its bytes from bits 24, 18 (sic), 8 and 0.
class Padding {
public:
    explicit Padding(const uint8_t seed[68]) {
        for (size_t i = 0; i < 17; ++i) words_[i] = be32(seed + 4 * i);
        for (size_t i = 17; i < kK; ++i) words_[i] = (words_[i - 17] << 23) ^ (words_[i - 16] >> 9) ^ words_[i - 1];
        for (int i = 0; i < 4; ++i) advance();
    }
    void skip(uint64_t bytes) {
        position_ += bytes;
        while (position_ >= kK * 4) {
            advance();
            position_ -= kK * 4;
        }
    }
    // A word at a time where it can: padding runs fill most of a packed chunk,
    // and a division and a shift per byte made regenerating them the slow part.
    void fill(uint8_t* out, size_t n) {
        static constexpr unsigned kShift[4] = {24, 18, 8, 0};
        while (n) {
            if (position_ == kK * 4) {
                advance();
                position_ = 0;
            }
            size_t at = static_cast<size_t>(position_);
            const size_t end = at + std::min<size_t>(n, kK * 4 - at);
            n -= end - at;
            for (; at < end && at % 4; ++at) *out++ = static_cast<uint8_t>(words_[at / 4] >> kShift[at % 4]);
            for (; end - at >= 4; at += 4, out += 4) {
                const uint32_t word = words_[at / 4];
                out[0] = static_cast<uint8_t>(word >> 24);
                out[1] = static_cast<uint8_t>(word >> 18);
                out[2] = static_cast<uint8_t>(word >> 8);
                out[3] = static_cast<uint8_t>(word);
            }
            for (; at < end; ++at) *out++ = static_cast<uint8_t>(words_[at / 4] >> kShift[at % 4]);
            position_ = at;
        }
    }

private:
    static constexpr size_t kK = 521, kJ = 32;
    void advance() {
        for (size_t i = 0; i < kJ; ++i) words_[i] ^= words_[i + kK - kJ];
        for (size_t i = kJ; i < kK; ++i) words_[i] ^= words_[i - kJ];
    }
    uint32_t words_[kK];
    uint64_t position_ = 0;
};

// RVZ packing: runs, each a big-endian u32 size, its top bit set for padding
// (a 68-byte seed follows) or clear for that many bytes as they are.
// `offset` is where `out` starts (on the disc, or in a partition's data):
// padding is generated from the 32 KiB boundary before it.
Result<void> unpack(std::span<const uint8_t> in, std::span<uint8_t> out, uint64_t offset) {
    size_t at = 0, done = 0;
    while (done < out.size()) {
        if (in.size() - at < 4) return fail("its RVZ-packed data ends early");
        uint32_t size = be32(&in[at]);
        at += 4;
        const bool padding = size & 0x80000000u;
        size &= 0x7FFFFFFFu;
        if (size > out.size() - done) return fail("its RVZ-packed data is longer than its chunk");
        if (padding) {
            if (in.size() - at < 68) return fail("its RVZ-packed data ends inside a seed");
            Padding generator(&in[at]);
            at += 68;
            generator.skip((offset + done) % kWiiBlock);
            generator.fill(out.data() + done, size);
        } else {
            if (in.size() - at < size) return fail("its RVZ-packed data ends early");
            std::memcpy(out.data() + done, in.data() + at, size);
            at += size;
        }
        done += size;
    }
    return {};
}

using Chunk = std::shared_ptr<const std::vector<uint8_t>>;

}  // namespace

std::string_view name(Format format) {
    switch (format) {
    case Format::gcz: return "GCZ";
    case Format::wia: return "WIA";
    case Format::rvz: return "RVZ";
    }
    return "?";
}

std::optional<Format> detect(std::span<const uint8_t> b) {
    if (b.size() < 4) return std::nullopt;
    if (le32(b.data()) == 0xB10BC001u) return Format::gcz;
    if (std::memcmp(b.data(), "WIA\x01", 4) == 0) return Format::wia;
    if (std::memcmp(b.data(), "RVZ\x01", 4) == 0) return Format::rvz;
    return std::nullopt;
}

// ---------------------------------------------------------------- Image

struct Image::Impl {
    ReadFn read;
    uint64_t file_size = 0;
    Format format = Format::gcz;
    std::vector<uint8_t> header;
    uint64_t disc_size = 0;
    std::vector<Partition> partitions;

    // GCZ
    uint32_t block_size = 0;
    uint64_t data_start = 0, compressed_size = 0;
    std::vector<uint64_t> blocks;
    std::vector<uint32_t> hashes;  // each block's Adler-32, of its bytes as stored

    // WIA and RVZ
    uint32_t method = kNone, chunk_size = 0;
    uint8_t method_data[7] = {};
    struct Group {
        uint64_t file_offset = 0;
        uint32_t stored = 0;       // its size in the file; 0: all zero
        bool compressed = false;   // with `method` (RVZ: its own flag; WIA: unless the method is none or purge)
        uint32_t packed = 0;       // RVZ: its size before unpacking; 0 if not packed
        uint64_t offset = 0;       // where its data starts: on the disc, or in its partition's data
        uint32_t size = 0;         // its data's size
        bool partition = false;    // a partition's (hash-exception lists come first)
        bool used = false;
    };
    std::vector<Group> groups;
    struct Area {
        uint64_t start = 0, end = 0;  // on the disc (raw), or in the partition's data
        uint32_t first = 0, count = 0;
        uint64_t chunk = 0;           // the data per group
        uint64_t from = 0;            // raw: where its entry's data begins (start is that rounded down to a block)
    };
    std::vector<Area> raw;  // sorted by start
    std::vector<std::vector<Area>> partition_areas;  // by partition

    // Decompressed groups (GCZ blocks), the least recently used dropped first.
    struct Cached {
        uint64_t key = 0;
        Chunk data;
        uint64_t used = 0;
    };
    mutable std::mutex mutex;
    mutable std::vector<Cached> cache;
    mutable uint64_t cache_bytes = 0;  // the sizes of the cached chunks, summed
    mutable uint64_t tick = 0;

    Result<std::vector<uint8_t>> file(uint64_t offset, uint64_t size) const {
        if (offset > file_size || size > file_size - offset)
            return fail("the image is cut short: " + num(size) + " bytes at " + hex(offset) + " lie beyond its end (" +
                        hex(file_size) + ")");
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        if (!bytes.empty() && !read(offset, bytes)) return fail("can't read " + num(size) + " bytes at " + hex(offset) + " of the image");
        return bytes;
    }

    // Data compressed with the image's method, `size` bytes of it at most
    // (`exact`: no fewer either).
    Result<std::vector<uint8_t>> decompress(std::span<const uint8_t> in, uint64_t size, bool exact) const {
        std::vector<uint8_t> out(static_cast<size_t>(size));
        Result<size_t> n = in.size();
        switch (method) {
        case kNone:
            n = std::min<size_t>(in.size(), out.size());
            std::memcpy(out.data(), in.data(), *n);
            break;
        case kBzip2: n = unbzip2(in, out); break;
        case kLzma: {
            uint8_t props[5];
            std::memcpy(props, method_data, 5);
            n = unlzma(in, props, out);
            break;
        }
        case kLzma2: n = unlzma2(in, method_data[0], out); break;
        case kZstd: n = unzstd(in, out); break;
        default: return fail("its chunks are compressed with " + std::string(method_name(method)) + ", which this can't read");
        }
        if (!n) return fail(std::move(n.error()));
        if (exact && *n != size) return fail("a chunk decompresses to " + num(*n) + " bytes, not " + num(size));
        out.resize(*n);
        return out;
    }

    // PURGE: the zero runs left out; segments (a big-endian offset and size,
    // then the bytes) in order, then a SHA-1 of what precedes it.
    static Result<void> unpurge(std::span<const uint8_t> in, std::span<uint8_t> out) {
        if (in.size() < 20) return fail("a purged chunk is shorter than its hash");
        in = in.first(in.size() - 20);
        std::ranges::fill(out, uint8_t{0});
        size_t at = 0;
        while (at < in.size()) {
            if (in.size() - at < 8) return fail("a purged chunk ends inside a segment's header");
            const uint32_t offset = be32(&in[at]), size = be32(&in[at + 4]);
            at += 8;
            if (in.size() - at < size || offset > out.size() || size > out.size() - offset)
                return fail("a purged chunk has a segment outside it");
            std::memcpy(out.data() + offset, in.data() + at, size);
            at += size;
        }
        return {};
    }

    // A table (raw data, groups), compressed as the chunks are.
    Result<std::vector<uint8_t>> table(uint64_t offset, uint64_t stored, uint64_t size) const {
        if (size > kMaxTable) return fail("its tables are too large (" + num(size) + " bytes)");
        auto bytes = file(offset, stored);
        if (!bytes) return bytes;
        if (method == kNone) {
            if (bytes->size() < size) return fail("a table is cut short");
            bytes->resize(static_cast<size_t>(size));
            return bytes;
        }
        if (method == kPurge) {
            std::vector<uint8_t> out(static_cast<size_t>(size));
            if (auto r = unpurge(*bytes, out); !r) return fail(std::move(r.error()));
            return out;
        }
        return decompress(*bytes, size, true);
    }

    // Skips a partition group's hash-exception lists at `at`.
    static Result<size_t> skip_exceptions(std::span<const uint8_t> data, size_t at, uint64_t lists) {
        for (uint64_t k = 0; k < lists; ++k) {
            if (data.size() - at < 2) return fail("a chunk ends inside its hash exceptions");
            const size_t n = be16(&data[at]);
            at += 2 + n * kExceptionSize;
            if (at > data.size()) return fail("a chunk ends inside its hash exceptions");
        }
        return at;
    }

    Result<Chunk> load_group(uint32_t index) const {
        const Group& g = groups[index];
        auto out = std::make_shared<std::vector<uint8_t>>(g.size);
        if (g.stored == 0) return out;  // all zero
        auto stored = file(g.file_offset, g.stored);
        if (!stored) return fail(std::move(stored.error()));
        const uint64_t lists = g.partition ? std::max<uint64_t>(1, chunk_size / kExceptionSpan) : 0;
        const uint64_t lists_max = lists * (2 + uint64_t{kMaxExceptions} * kExceptionSize);
        std::span<const uint8_t> data;
        std::vector<uint8_t> decompressed;
        const auto at = [&](std::span<const uint8_t> whole, bool aligned) -> Result<void> {
            auto after = skip_exceptions(whole, 0, lists);
            if (!after) return fail(std::move(after.error()));
            size_t start = *after;
            if (aligned && lists) start = (start + 3) & ~size_t{3};
            if (start > whole.size()) return fail("a chunk ends inside its hash exceptions");
            data = whole.subspan(start);
            return {};
        };
        if (method == kPurge) {
            if (auto r = at(*stored, true); !r) return fail(std::move(r.error()));
            if (g.packed) return fail("a WIA chunk claims RVZ packing");
            if (auto r = unpurge(data, *out); !r) return fail(std::move(r.error()));
            return out;
        }
        if (!g.compressed) {
            if (auto r = at(*stored, true); !r) return fail(std::move(r.error()));
        } else {
            const uint64_t capacity = lists_max + std::max<uint64_t>(g.size, g.packed);
            auto d = decompress(*stored, capacity, false);
            if (!d) return fail(std::move(d.error()));
            decompressed = std::move(*d);
            if (auto r = at(decompressed, false); !r) return fail(std::move(r.error()));
        }
        if (g.packed) {
            if (data.size() > g.packed) data = data.first(g.packed);
            if (auto r = unpack(data, *out, g.offset); !r) return fail(std::move(r.error()));
            return out;
        }
        if (data.size() < g.size) return fail("a chunk holds " + num(data.size()) + " bytes, not " + num(g.size));
        std::memcpy(out->data(), data.data(), g.size);
        return out;
    }

    Result<Chunk> load_block(uint32_t index) const {
        const uint64_t pointer = blocks[index], start = pointer & ~(1ull << 63);
        const uint64_t size = std::min<uint64_t>(block_size, disc_size - uint64_t{index} * block_size);
        uint64_t end = compressed_size;
        if (index + 1 < blocks.size()) end = blocks[index + 1] & ~(1ull << 63);
        if (end < start || end - start > kMaxChunk) return fail("block " + num(index) + "'s place in the image is invalid");
        auto bytes = file(data_start + start, end - start);
        if (!bytes) return fail(std::move(bytes.error()));
        // The block's Adler-32, of its bytes as stored: the only check a block stored as it is
        // gets (a zlib stream has its own too), so a damaged one isn't read as the disc's bytes.
        const auto hash = static_cast<uint32_t>(mz_adler32(MZ_ADLER32_INIT, bytes->data(), bytes->size()));
        if (hash != hashes[index])
            return fail("block " + num(index) + " is damaged (its checksum is " + hex(hash) + ", the image's table gives " +
                        hex(hashes[index]) + ")");
        if (pointer >> 63) {
            // Stored as it is: the disc's bytes (the last block perhaps padded to a whole one).
            if (bytes->size() < size) return fail("block " + num(index) + " is stored cut short");
            bytes->resize(static_cast<size_t>(size));
            return std::make_shared<const std::vector<uint8_t>>(std::move(*bytes));
        }
        // The last block of a disc that isn't a whole number of blocks may be stored cut to the
        // disc's end or padded to a whole block (as a writer compressing whole blocks leaves it):
        // both are taken, the padding dropped.
        auto out = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(block_size));
        mz_ulong out_size = static_cast<mz_ulong>(block_size);
        const int r = mz_uncompress(out->data(), &out_size, bytes->data(), static_cast<mz_ulong>(bytes->size()));
        if (r != MZ_OK || (out_size != size && out_size != block_size))
            return fail("block " + num(index) + " is damaged (its zlib data doesn't decompress)");
        out->resize(static_cast<size_t>(size));
        return out;
    }

    // A group (or GCZ block), from the cache or decompressed now. Two threads
    // wanting the same one may both decompress it: the work is not shared.
    Chunk cached(uint32_t index) const {  // under the mutex
        for (Cached& c : cache)
            if (c.key == index) {
                c.used = ++tick;
                return c.data;
            }
        return {};
    }

    Result<Chunk> chunk(uint32_t index) const {
        {
            const std::lock_guard lock(mutex);
            if (Chunk hit = cached(index)) return hit;
        }
        auto loaded = format == Format::gcz ? load_block(index) : load_group(index);
        if (!loaded) return loaded;
        const std::lock_guard lock(mutex);
        // Another thread may have decompressed the same one meanwhile: one copy is kept, not two
        // (which took two of the cache's places and pushed out a chunk still wanted).
        if (Chunk hit = cached(index)) return hit;
        const uint64_t size = (*loaded)->size();
        while (!cache.empty() && (cache.size() >= kCacheEntries || cache_bytes + size > kCacheBytes)) {
            const auto oldest = std::ranges::min_element(cache, {}, &Cached::used);
            cache_bytes -= oldest->data->size();
            cache.erase(oldest);
        }
        cache.push_back(Cached{index, *loaded, ++tick});
        cache_bytes += size;
        return loaded;
    }

    // GCZ: a run of blocks stored as they are, lying one after another in the file and each
    // wanted whole, read straight into the caller's bytes with one file read (a stored block
    // went through the cache before: a copy per block, and a whole disc's worth of them pushed
    // every decompressed block out). Each block's checksum is still checked. 0: not such a
    // run (fewer than two blocks), the caller goes block by block.
    Result<size_t> read_stored_run(uint32_t index, std::span<uint8_t> out) const {
        constexpr uint64_t kStored = 1ull << 63;
        if (!(blocks[index] & kStored)) return size_t{0};
        const uint64_t first = blocks[index] & ~kStored;
        uint64_t bytes = 0;
        uint32_t end_block = index;
        for (uint32_t b = index; b < blocks.size() && (blocks[b] & kStored); ++b) {
            const uint64_t start = blocks[b] & ~kStored;
            const uint64_t size = std::min<uint64_t>(block_size, disc_size - uint64_t{b} * block_size);
            const uint64_t end = b + 1 < blocks.size() ? blocks[b + 1] & ~kStored : compressed_size;
            // (A block stored padded, or out of order, takes the ordinary way.)
            if (start != first + bytes || end < start || end - start != size || size > out.size() - bytes) break;
            bytes += size;
            end_block = b + 1;
        }
        if (end_block - index < 2) return size_t{0};
        const auto run = out.first(static_cast<size_t>(bytes));
        if (data_start + first > file_size || bytes > file_size - data_start - first)
            return fail("the image is cut short: " + num(bytes) + " bytes at " + hex(data_start + first) + " lie beyond its end");
        if (!read(data_start + first, run)) return fail("can't read " + num(bytes) + " bytes at " + hex(data_start + first) + " of the image");
        size_t at = 0;
        for (uint32_t b = index; b < end_block; ++b) {
            const size_t size = static_cast<size_t>(std::min<uint64_t>(block_size, disc_size - uint64_t{b} * block_size));
            const auto hash = static_cast<uint32_t>(mz_adler32(MZ_ADLER32_INIT, run.data() + at, size));
            if (hash != hashes[b])
                return fail("block " + num(b) + " is damaged (its checksum is " + hex(hash) + ", the image's table gives " +
                            hex(hashes[b]) + ")");
            at += size;
        }
        return run.size();
    }

    // From areas of groups: what lies outside them reads as zero.
    Result<void> read_areas(std::span<const Area> areas, uint64_t offset, std::span<uint8_t> out) const {
        while (!out.empty()) {
            const auto area = std::ranges::upper_bound(areas, offset, {}, [](const Area& a) { return a.end; });
            if (area == areas.end() || area->start > offset) {
                const uint64_t gap = area == areas.end() ? out.size() : std::min<uint64_t>(out.size(), area->start - offset);
                std::fill_n(out.begin(), static_cast<size_t>(gap), uint8_t{0});
                offset += gap;
                out = out.subspan(static_cast<size_t>(gap));
                continue;
            }
            const uint64_t k = (offset - area->start) / area->chunk, within = (offset - area->start) % area->chunk;
            const uint32_t index = area->first + static_cast<uint32_t>(k);
            uint64_t n = 0;
            if (format == Format::gcz && within == 0 && out.size() > block_size) {
                auto direct = read_stored_run(index, out);
                if (!direct) return fail(std::move(direct.error()));
                if (*direct) {
                    offset += *direct;
                    out = out.subspan(*direct);
                    continue;
                }
            }
            if (format != Format::gcz && groups[index].stored == 0) {
                // A chunk of zeros: filled here, rather than made, cached and copied, pushing a
                // chunk with data out of the cache (a disc's empty stretches are long).
                n = std::min<uint64_t>(out.size(), groups[index].size - std::min<uint64_t>(within, groups[index].size));
                if (n == 0) return fail("a chunk is shorter than its place on the disc");
                std::fill_n(out.begin(), static_cast<size_t>(n), uint8_t{0});
            } else {
                auto data = chunk(index);
                if (!data) return fail(std::move(data.error()));
                n = std::min<uint64_t>(out.size(), (*data)->size() - std::min<uint64_t>(within, (*data)->size()));
                if (n == 0) return fail("a chunk is shorter than its place on the disc");
                std::memcpy(out.data(), (*data)->data() + within, static_cast<size_t>(n));
            }
            offset += n;
            out = out.subspan(static_cast<size_t>(n));
        }
        return {};
    }

    Result<void> open_gcz();
    Result<void> open_wia();
    Result<void> read_partition_table();
};

Result<void> Image::Impl::open_gcz() {
    auto head = file(0, 32);
    if (!head) return fail(std::move(head.error()));
    const uint8_t* h = head->data();
    compressed_size = le64(h + 8);
    disc_size = le64(h + 16);
    block_size = le32(h + 24);
    const uint32_t count = le32(h + 28);
    if (block_size == 0 || block_size > kMaxChunk) return fail("a GCZ image with a block size of " + num(block_size) + " bytes");
    if (disc_size > kMaxDisc) return fail("it says its disc is " + num(disc_size) + " bytes, more than any disc holds: its header is damaged");
    if (uint64_t{count} * block_size < disc_size || (count && uint64_t{count - 1} * block_size >= disc_size))
        return fail("a GCZ image whose " + num(count) + " blocks of " + num(block_size) + " bytes don't make its " + num(disc_size) +
                    " bytes");
    data_start = 32 + uint64_t{count} * 12;
    if (data_start > file_size || compressed_size > file_size - data_start)
        return fail("a GCZ image cut short: its tables and data need " + num(data_start + compressed_size) + " bytes, the file has " +
                    num(file_size));
    auto table = file(32, uint64_t{count} * 12);
    if (!table) return fail(std::move(table.error()));
    blocks.resize(count);
    hashes.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        blocks[i] = le64(table->data() + 8 * i);
        hashes[i] = le32(table->data() + 8 * size_t{count} + 4 * i);
        if ((blocks[i] & ~(1ull << 63)) > compressed_size) return fail("a GCZ image whose block " + num(i) + " lies outside its data");
    }
    header.resize(kHeaderSize);
    if (disc_size < kHeaderSize) return fail("a GCZ image too small to hold a disc");
    // The whole disc is one area of blocks: kept, so that a read doesn't build it again.
    raw.push_back(Area{0, disc_size, 0, count, block_size, 0});
    return read_areas(raw, 0, header);
}

Result<void> Image::Impl::open_wia() {
    const bool rvz = format == Format::rvz;
    auto head = file(0, 0x48);
    if (!head) return fail(std::move(head.error()));
    const uint8_t* h = head->data();
    const uint32_t version = be32(h + 4), compatible = be32(h + 8), disc_struct = be32(h + 12);
    if (compatible > 0x01000000u)
        return fail(std::string("an ") + (rvz ? "RVZ" : "WIA") + " image of a newer version (" + hex(compatible) +
                    ") than this reads");
    // The oldest versions whose layout is the one read here (RVZ before 0.3, Dolphin's betas,
    // packed its chunks otherwise): such an image would read as wrong bytes, not fail.
    if (version < (rvz ? 0x00030000u : 0x00080000u))
        return fail(std::string("an ") + (rvz ? "RVZ" : "WIA") + " image of an early version (" + hex(version) +
                    ") whose layout differs: convert it again with a current Dolphin");
    disc_size = be64(h + 0x24);
    if (disc_size > kMaxDisc) return fail("it says its disc is " + num(disc_size) + " bytes, more than any disc holds: its header is damaged");
    if (disc_struct < 0xD5) return fail("its disc header is too short");
    // wia_disc_t, at 0x48: as long as it says, zeros for what it doesn't hold.
    auto d_bytes = file(0x48, std::min<uint64_t>(disc_struct, 0x1000));
    if (!d_bytes) return fail(std::move(d_bytes.error()));
    d_bytes->resize(std::max<size_t>(d_bytes->size(), 0xDC), 0);
    const uint8_t* d = d_bytes->data();
    method = be32(d + 4);
    chunk_size = be32(d + 0xC);
    header.assign(d + 0x10, d + 0x10 + kHeaderSize);
    const uint32_t n_parts = be32(d + 0x90), part_size = be32(d + 0x94);
    const uint64_t parts_at = be64(d + 0x98);
    const uint32_t n_raw = be32(d + 0xB4);
    const uint64_t raw_at = be64(d + 0xB8);
    const uint32_t raw_stored = be32(d + 0xC0);
    const uint32_t n_groups = be32(d + 0xC4);
    const uint64_t groups_at = be64(d + 0xC8);
    const uint32_t groups_stored = be32(d + 0xD0);
    const uint8_t data_len = std::min<uint8_t>(d[0xD4], 7);
    std::memcpy(method_data, d + 0xD5, data_len);

    const std::string kind = rvz ? "RVZ" : "WIA";
    if (method > kZstd || (rvz ? method == kPurge : method == kZstd))
        return fail("a " + kind + " image compressed with method " + num(method) + ", which " + kind + " doesn't have");
    if (method == kLzma && data_len < 5) return fail("its LZMA properties are missing");
    if (method == kLzma2 && data_len < 1) return fail("its LZMA2 properties are missing");
    const bool chunk_ok = rvz ? chunk_size >= 0x8000 && (chunk_size < kExceptionSpan ? (chunk_size & (chunk_size - 1)) == 0
                                                                                     : chunk_size % kExceptionSpan == 0)
                              : chunk_size >= kExceptionSpan && chunk_size % kExceptionSpan == 0;
    if (!chunk_ok || chunk_size > kMaxChunk) return fail("a " + kind + " image with chunks of " + num(chunk_size) + " bytes");
    if (n_parts && part_size < 0x30) return fail("its partition entries are too short (" + num(part_size) + " bytes)");
    if (n_groups > (1u << 24) || n_raw > (1u << 20) || n_parts > 64) return fail("a " + kind + " image with implausible table sizes");
    // Each chunk covers its own part of the disc, whole but at the ends of an area: a count far beyond
    // that (a damaged header) would have the tables ask for hundreds of megabytes before anything in
    // them is looked at. Twice what the disc has room for is let through.
    if (n_groups > 2 * (disc_size / chunk_size) + 2 * uint64_t{n_raw} + 4 * uint64_t{n_parts} + 16)
        return fail("it lists " + num(n_groups) + " chunks, more than its disc of " + num(disc_size) + " bytes has room for: its header is damaged");

    // The groups.
    const uint32_t group_size = rvz ? 12 : 8;
    auto group_table = table(groups_at, groups_stored, uint64_t{n_groups} * group_size);
    if (!group_table) return fail(std::move(group_table.error()));
    groups.resize(n_groups);
    for (uint32_t i = 0; i < n_groups; ++i) {
        const uint8_t* g = group_table->data() + size_t{i} * group_size;
        Group& group = groups[i];
        group.file_offset = uint64_t{be32(g)} * 4;
        const uint32_t size = be32(g + 4);
        group.stored = rvz ? size & 0x7FFFFFFFu : size;
        group.compressed = rvz ? (size >> 31) != 0 : method != kNone && method != kPurge;
        if (rvz && group.compressed && method == kNone) return fail("an RVZ chunk claims compression in an uncompressed image");
        group.packed = rvz ? be32(g + 8) : 0;
        if (group.stored > kMaxChunk + (8u << 20) || group.packed > kMaxChunk + (8u << 20))
            return fail("chunk " + num(i) + " is implausibly large");
    }
    const auto take = [&](uint32_t first, uint32_t count, uint64_t start, uint64_t end, uint64_t chunk, bool partition,
                          std::vector<Area>& into) -> Result<void> {
        if (end <= start) return {};
        if (first > n_groups || count > n_groups - first || uint64_t{count} * chunk < end - start ||
            (count && uint64_t{count - 1} * chunk >= end - start))
            return fail("an area of the disc (" + hex(start) + " to " + hex(end) + ") doesn't match its chunks");
        for (uint32_t k = 0; k < count; ++k) {
            Group& g = groups[first + k];
            if (g.used) return fail("chunk " + num(first + k) + " is used twice");
            g.used = true;
            g.offset = start + uint64_t{k} * chunk;
            g.size = static_cast<uint32_t>(std::min<uint64_t>(chunk, end - g.offset));
            g.partition = partition;
        }
        into.push_back(Area{start, end, first, count, chunk, start});
        return {};
    };

    // The areas outside partitions: as they are on the disc.
    auto raw_table = table(raw_at, raw_stored, uint64_t{n_raw} * 24);
    if (!raw_table) return fail(std::move(raw_table.error()));
    for (uint32_t i = 0; i < n_raw; ++i) {
        const uint8_t* r = raw_table->data() + size_t{i} * 24;
        const uint64_t offset = be64(r), size = be64(r + 8);
        if (offset > disc_size || size > disc_size - offset) return fail("raw data entry " + num(i) + " lies outside the disc");
        const uint64_t start = offset / kWiiBlock * kWiiBlock;  // (the first starts at 0x80 but holds the header too)
        const size_t before = raw.size();
        if (auto t = take(be32(r + 16), be32(r + 20), start, offset + size, chunk_size, false, raw); !t) return t;
        if (raw.size() > before) raw.back().from = offset;
    }
    // An entry starting inside a block has its first chunk start at the block (holding the disc's
    // bytes before it too), which may lie inside the entry before it: that is not an overlap (such
    // an image was refused). The entries themselves must not overlap; the bytes they share are
    // read from the earlier one.
    std::ranges::sort(raw, {}, &Area::from);
    for (size_t i = 1; i < raw.size(); ++i)
        if (raw[i].from < raw[i - 1].end) return fail("its raw data entries overlap");

    // The partitions: their data decrypted, hashes left out.
    if (n_parts) {
        if (auto r = read_partition_table(); !r) return r;
        auto part_bytes = file(parts_at, uint64_t{n_parts} * part_size);
        if (!part_bytes) return fail(std::move(part_bytes.error()));
        partition_areas.resize(partitions.size());
        const uint64_t data_chunk = chunk_size / kWiiBlock * kWiiBlockData;
        for (uint32_t i = 0; i < n_parts; ++i) {
            uint8_t p[48] = {};
            std::memcpy(p, part_bytes->data() + size_t{i} * part_size, std::min<size_t>(part_size, 48));
            const uint64_t first_sector = be32(p + 16);
            // Its partition: the one whose data starts at its first sector.
            size_t which = partitions.size();
            for (size_t k = 0; k < partitions.size(); ++k)
                if (partitions[k].data_offset == first_sector * kWiiBlock) which = k;
            if (which == partitions.size())
                return fail("partition data " + num(i) + " (at " + hex(first_sector * kWiiBlock) +
                            ") belongs to no partition in the disc's partition table");
            Partition& partition = partitions[which];
            if (partition.readable) return fail("a partition's data is stored twice");
            partition.readable = true;
            for (int s = 0; s < 2; ++s) {
                const uint8_t* pd = p + 16 + 16 * s;
                const uint64_t sector = be32(pd), sectors = be32(pd + 4);
                if (sectors == 0) continue;
                if (sector < first_sector || (sector + sectors) * kWiiBlock > partition.data_offset + partition.data_size)
                    return fail("partition data " + num(i) + " lies outside its partition");
                const uint64_t start = (sector - first_sector) * kWiiBlockData;
                if (auto t = take(be32(pd + 8), be32(pd + 12), start, start + sectors * kWiiBlockData, data_chunk, true,
                                  partition_areas[which]);
                    !t)
                    return t;
            }
            auto& areas = partition_areas[which];
            std::ranges::sort(areas, {}, &Area::start);
            for (size_t k = 1; k < areas.size(); ++k)
                if (areas[k].start < areas[k - 1].end) return fail("a partition's data entries overlap");
        }
    }
    for (const Group& g : groups)
        if (g.used && g.stored && (g.file_offset > file_size || g.stored > file_size - g.file_offset))
            return fail("the image is cut short: a chunk at " + hex(g.file_offset) + " lies beyond its end");
    return {};
}

Result<void> Image::Impl::read_partition_table() {
    uint8_t table[32];
    if (auto r = read_areas(raw, kPartitionTable, table); !r) return r;
    for (int t = 0; t < 4; ++t) {
        const uint32_t count = be32(table + 8 * t);
        const uint64_t at = uint64_t{be32(table + 8 * t + 4)} << 2;
        if (count > 64) return fail("the disc's partition table lists " + num(count) + " partitions");
        std::vector<uint8_t> entries(size_t{count} * 8);
        if (auto r = read_areas(raw, at, entries); !r) return r;
        for (uint32_t k = 0; k < count; ++k) {
            Partition p;
            p.offset = uint64_t{be32(&entries[8 * k])} << 2;
            p.type = be32(&entries[8 * k + 4]);
            uint8_t head[8];
            if (auto r = read_areas(raw, p.offset + 0x2B8, head); !r) return r;
            p.data_offset = p.offset + (uint64_t{be32(head)} << 2);
            p.data_size = uint64_t{be32(head + 4)} << 2;
            if (p.data_offset > disc_size || p.data_size > disc_size - p.data_offset)
                return fail("partition " + num(partitions.size()) + " lies outside the disc");
            partitions.push_back(p);
        }
    }
    return {};
}

Image::Image(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Image::Image(Image&&) noexcept = default;
Image& Image::operator=(Image&&) noexcept = default;
Image::~Image() = default;

Result<Image> Image::open(ReadFn read, uint64_t file_size) {
    auto impl = std::make_unique<Impl>();
    impl->read = std::move(read);
    impl->file_size = file_size;
    auto magic = impl->file(0, std::min<uint64_t>(file_size, 4));
    if (!magic) return fail(std::move(magic.error()));
    const auto format = detect(*magic);
    if (!format) return fail("not a GCZ, WIA or RVZ image");
    impl->format = *format;
    if (auto r = *format == Format::gcz ? impl->open_gcz() : impl->open_wia(); !r) return fail(std::move(r.error()));
    Image image(std::move(impl));
    // A GCZ image of a Wii disc: its partition table is there, encrypted data and all.
    if (image.impl_->format == Format::gcz && image.disc_type() == DiscType::wii) {
        Impl& i = *image.impl_;
        if (!i.read_partition_table()) i.partitions.clear();  // (only informational here: the data is encrypted)
    }
    return image;
}

Format Image::format() const { return impl_->format; }

DiscType Image::disc_type() const {
    const uint8_t* h = impl_->header.data();
    if (be32(h + 0x18) == kWiiMagic) return DiscType::wii;
    if (be32(h + 0x1C) == kGameCubeMagic) return DiscType::gamecube;
    return DiscType::unknown;
}

std::span<const uint8_t> Image::header() const { return impl_->header; }
uint64_t Image::disc_size() const { return impl_->disc_size; }
const std::vector<Partition>& Image::partitions() const { return impl_->partitions; }

std::optional<size_t> Image::data_partition() const {
    for (size_t i = 0; i < impl_->partitions.size(); ++i)
        if (impl_->partitions[i].type == 0) return i;
    return std::nullopt;
}

Result<void> Image::read_disc(uint64_t offset, std::span<uint8_t> out) const {
    const Impl& i = *impl_;
    if (offset > i.disc_size || out.size() > i.disc_size - offset)
        return fail("a read of " + num(out.size()) + " bytes at " + hex(offset) + " runs past the end of the disc (" + hex(i.disc_size) + ")");
    if (out.empty()) return {};
    if (i.format == Format::gcz) return i.read_areas(i.raw, offset, out);
    // WIA and RVZ: the header from the image's own copy, the encrypted
    // partition data not at all.
    for (const Partition& p : i.partitions)
        if (offset < p.data_offset + p.data_size && offset + out.size() > p.data_offset)
            return fail("the bytes at " + hex(std::max(offset, p.data_offset)) + " are a partition's encrypted data, which a " +
                        std::string(name(i.format)) + " image keeps only decrypted");
    if (auto r = i.read_areas(i.raw, offset, out); !r) return r;
    if (offset < kHeaderSize)
        std::memcpy(out.data(), i.header.data() + offset, static_cast<size_t>(std::min<uint64_t>(out.size(), kHeaderSize - offset)));
    return {};
}

Result<void> Image::read_partition(size_t index, uint64_t offset, std::span<uint8_t> out) const {
    const Impl& i = *impl_;
    if (index >= i.partitions.size()) return fail("there is no partition " + num(index));
    const Partition& p = i.partitions[index];
    if (!p.readable) return fail("partition " + num(index) + "'s data is encrypted in this image");
    if (offset > p.size() || out.size() > p.size() - offset)
        return fail("a read of " + num(out.size()) + " bytes at " + hex(offset) + " runs past the end of partition " + num(index) + " (" +
                    hex(p.size()) + ")");
    if (out.empty()) return {};
    return i.read_areas(i.partition_areas[index], offset, out);
}

}  // namespace qilin::compressed
