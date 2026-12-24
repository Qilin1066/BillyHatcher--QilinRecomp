// Packed streams, .7z and .xz (unpack.hpp). Runtime code: no std::format.
#include "unpack.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <string_view>
#include <utility>

#include <LzmaDec.h>  // the LZMA SDK's decoder (libchdr's copy)
#include <bzlib.h>
#include <miniz.h>    // its CRC-32
#include <zstd.h>

// (As in compressed_disc.cpp: exported by LzmaDec.c, not declared in its header.)
extern "C" void LzmaDec_InitDicAndState(CLzmaDec* p, BoolInt initDic, BoolInt initState);

namespace qilin::compressed {

namespace {

constexpr size_t kInput = 256 * 1024;
constexpr uint64_t kMaxUnpacked = 16ull << 30;  // more than any disc
constexpr uint64_t kMaxHeader = 64ull << 20;    // a .7z's list of files, an .xz's index
constexpr uint64_t kMaxDictionary = 1536ull << 20;  // the largest 7-Zip packs with
constexpr size_t kMaxFiles = 1u << 20;

uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return uint32_t{le16(p)} | uint32_t{le16(p + 2)} << 16; }
uint64_t le64(const uint8_t* p) { return uint64_t{le32(p)} | uint64_t{le32(p + 4)} << 32; }
std::unexpected<std::string> fail(std::string message) { return std::unexpected(std::move(message)); }
std::string num(uint64_t n) { return std::to_string(n); }

uint32_t crc32_of(std::span<const uint8_t> bytes) {
    return static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, bytes.data(), bytes.size()));
}

const std::string kCut = "its packed data is cut short (an unfinished download or copy?)";
const std::string kDamaged = "its packed data is damaged";

// The packed bytes, a buffer at a time.
class Feed {
public:
    explicit Feed(Packed in) : in_(std::move(in)) {}
    // What is at hand, never empty but at the end.
    Result<std::span<const uint8_t>> bytes() {
        if (from_ == buffer_.size() && in_.size) {
            buffer_.resize(static_cast<size_t>(std::min<uint64_t>(kInput, in_.size)));
            from_ = 0;
            if (!in_.read(in_.at, buffer_)) {
                buffer_.clear();
                return fail("the file can't be read (is the drive it is on still there?)");
            }
            in_.at += buffer_.size();
            in_.size -= buffer_.size();
        }
        return std::span<const uint8_t>(buffer_).subspan(from_);
    }
    void used(size_t n) { from_ += n; }
    // All of `out`, or an error.
    Result<void> take(std::span<uint8_t> out) {
        while (!out.empty()) {
            const auto have = bytes();
            if (!have) return fail(have.error());
            if (have->empty()) return fail(kCut);
            const size_t n = std::min(out.size(), have->size());
            std::memcpy(out.data(), have->data(), n);
            used(n);
            out = out.subspan(n);
        }
        return {};
    }

private:
    Packed in_;
    std::vector<uint8_t> buffer_;
    size_t from_ = 0;
};

class Stored final : public Unpacker {
public:
    explicit Stored(Packed in) : feed_(std::move(in)) {}
    Result<size_t> next(std::span<uint8_t> out) override {
        const auto have = feed_.bytes();
        if (!have) return fail(have.error());
        const size_t n = std::min(out.size(), have->size());
        if (n) std::memcpy(out.data(), have->data(), n);
        feed_.used(n);
        return n;
    }

private:
    Feed feed_;
};

// ---------------------------------------------------------------- LZMA

void* lzma_alloc(ISzAllocPtr, size_t size) { return std::malloc(size); }
void lzma_free(ISzAllocPtr, void* address) { std::free(address); }
const ISzAlloc kLzmaAlloc = {lzma_alloc, lzma_free};

// The SDK's decoder over a dictionary that is written round and round.
class LzmaBase : public Unpacker {
public:
    LzmaBase(Packed in, std::optional<uint64_t> unpacked) : feed_(std::move(in)), left_(unpacked) { LzmaDec_CONSTRUCT(&dec_); }
    ~LzmaBase() override { LzmaDec_FreeProbs(&dec_, &kLzmaAlloc); }
    LzmaBase(const LzmaBase&) = delete;
    LzmaBase& operator=(const LzmaBase&) = delete;

    Result<void> init(const uint8_t props[5]) {
        if (LzmaDec_AllocateProbs(&dec_, props, LZMA_PROPS_SIZE, &kLzmaAlloc) != SZ_OK) return fail("its LZMA properties are invalid");
        // No byte is ever fetched from further back than all there is.
        const uint64_t size = std::max<uint64_t>(4096, std::min<uint64_t>(le32(props + 1), left_.value_or(kMaxUnpacked)));
        if (size <= kMaxDictionary) dictionary_.reset(new (std::nothrow) uint8_t[static_cast<size_t>(size)]);
        if (!dictionary_) return fail("it was packed with a setting that needs " + num((size + (1u << 20) - 1) >> 20) + " MB of memory to unpack: unpack it with 7-Zip first");
        dec_.dic = dictionary_.get();
        dec_.dicBufSize = static_cast<SizeT>(size);
        LzmaDec_Init(&dec_);
        return {};
    }

protected:
    // Where the next bytes go: as many as `most`, to the dictionary's end at the furthest.
    size_t room(size_t most) {
        if (dec_.dicPos == dec_.dicBufSize) dec_.dicPos = 0;
        return std::min<size_t>(most, dec_.dicBufSize - dec_.dicPos);
    }
    Feed feed_;
    std::optional<uint64_t> left_;  // to unpack
    CLzmaDec dec_;
    std::unique_ptr<uint8_t[]> dictionary_;
};

class Lzma final : public LzmaBase {
public:
    using LzmaBase::LzmaBase;
    Result<size_t> next(std::span<uint8_t> out) override {
        while (!done_ && !out.empty()) {
            if (left_ && *left_ == 0) break;
            const size_t want = room(static_cast<size_t>(std::min<uint64_t>(out.size(), left_.value_or(out.size()))));
            const auto have = feed_.bytes();
            if (!have) return fail(have.error());
            static constexpr uint8_t kNone = 0;
            const SizeT before = dec_.dicPos;
            SizeT in = have->size();
            ELzmaStatus status;
            const SRes result = LzmaDec_DecodeToDic(&dec_, before + want, have->empty() ? &kNone : have->data(), &in, LZMA_FINISH_ANY, &status);
            const bool ended = have->empty();
            feed_.used(in);
            const size_t got = dec_.dicPos - before;
            if (got) std::memcpy(out.data(), dec_.dic + before, got);
            if (left_) *left_ -= got;
            if (result != SZ_OK) return fail(kDamaged);
            if (status == LZMA_STATUS_FINISHED_WITH_MARK) done_ = true;
            if (got) return got;
            if (!done_ && in == 0) return fail(ended ? kCut : kDamaged);
        }
        return size_t{0};
    }

private:
    bool done_ = false;
};

// LZMA2: its chunks are described at compressed_disc.cpp's unlzma2.
class Lzma2 final : public LzmaBase {
public:
    using LzmaBase::LzmaBase;
    Result<size_t> next(std::span<uint8_t> out) override {
        if (out.empty()) return size_t{0};
        while (!chunk_left_) {
            if (done_) return size_t{0};
            if (auto r = begin(); !r) return fail(r.error());
        }
        // (The dictionary may be no larger than what it should unpack to: never written past that.)
        if (left_ && *left_ == 0) return fail(kDamaged);
        const size_t want = room(static_cast<size_t>(std::min<uint64_t>(std::min(out.size(), chunk_left_), left_.value_or(out.size()))));
        if (left_) *left_ -= want;
        const SizeT before = dec_.dicPos;
        if (stored_) {
            if (auto r = feed_.take(std::span(dec_.dic + before, want)); !r) return fail(r.error());
            dec_.dicPos += want;
            if (dec_.checkDicSize == 0 && dec_.prop.dicSize - dec_.processedPos <= want) dec_.checkDicSize = dec_.prop.dicSize;
            dec_.processedPos += static_cast<UInt32>(want);
        } else {
            SizeT in = packed_.size() - packed_at_;
            ELzmaStatus status;
            if (LzmaDec_DecodeToDic(&dec_, before + want, packed_.data() + packed_at_, &in, LZMA_FINISH_ANY, &status) != SZ_OK ||
                dec_.dicPos != before + want)
                return fail(kDamaged);
            packed_at_ += in;
        }
        chunk_left_ -= want;
        if (!chunk_left_ && !stored_ && packed_at_ != packed_.size()) return fail(kDamaged);
        std::memcpy(out.data(), dec_.dic + before, want);
        return want;
    }

private:
    // The next chunk's header (and an LZMA one's packed bytes), or the end.
    Result<void> begin() {
        uint8_t control = 0, h[5] = {};
        if (auto r = feed_.take(std::span(&control, 1)); !r) return r;
        if (control == 0) {
            done_ = true;
            return {};
        }
        if (control < 0x80) {
            if (control > 2 || (control == 2 && need_dictionary_)) return fail(kDamaged);
            if (auto r = feed_.take(std::span(h, 2)); !r) return r;
            need_dictionary_ = false;
            stored_ = true;
            chunk_left_ = (size_t{h[0]} << 8 | h[1]) + 1;
            LzmaDec_InitDicAndState(&dec_, control == 1, 0);
            return {};
        }
        const unsigned reset = control >> 5 & 3;
        if (auto r = feed_.take(std::span(h, reset >= 2 ? 5 : 4)); !r) return r;
        if (reset >= 2) {
            unsigned d = h[4];
            if (d >= 9 * 5 * 5) return fail(kDamaged);
            const unsigned lc = d % 9;
            d /= 9;
            if (lc + d % 5 > 4) return fail(kDamaged);
            dec_.prop.lc = static_cast<Byte>(lc), dec_.prop.lp = static_cast<Byte>(d % 5), dec_.prop.pb = static_cast<Byte>(d / 5);
            need_properties_ = false;
        }
        if (reset == 3) need_dictionary_ = false;
        if (need_properties_ || need_dictionary_) return fail(kDamaged);
        stored_ = false;
        chunk_left_ = ((size_t{control} & 0x1F) << 16 | size_t{h[0]} << 8 | h[1]) + 1;
        packed_.resize((size_t{h[2]} << 8 | h[3]) + 1);
        packed_at_ = 0;
        LzmaDec_InitDicAndState(&dec_, reset == 3, reset > 0);
        return feed_.take(packed_);
    }
    std::vector<uint8_t> packed_;
    size_t packed_at_ = 0, chunk_left_ = 0;
    bool stored_ = false, done_ = false, need_dictionary_ = true, need_properties_ = true;
};

// ---------------------------------------------------------------- bzip2, Zstandard

class Bzip2 final : public Unpacker {
public:
    explicit Bzip2(Packed in) : feed_(std::move(in)) {}
    ~Bzip2() override { BZ2_bzDecompressEnd(&stream_); }
    Bzip2(const Bzip2&) = delete;
    Bzip2& operator=(const Bzip2&) = delete;
    Result<size_t> next(std::span<uint8_t> out) override {
        if (out.empty()) return size_t{0};
        for (;;) {
            const auto have = feed_.bytes();
            if (!have) return fail(have.error());
            if (!open_) {  // (several streams one after another are one file: pbzip2 writes such)
                if (have->empty()) return any_ ? Result<size_t>(size_t{0}) : fail(kCut);
                stream_ = {};
                if (BZ2_bzDecompressInit(&stream_, 0, 0) != BZ_OK) return fail("there is no memory to unpack it");
                open_ = any_ = true;
            }
            stream_.next_in = const_cast<char*>(reinterpret_cast<const char*>(have->data()));
            stream_.avail_in = static_cast<unsigned>(have->size());
            const size_t want = std::min<size_t>(out.size(), 1u << 30);
            stream_.next_out = reinterpret_cast<char*>(out.data());
            stream_.avail_out = static_cast<unsigned>(want);
            const int status = BZ2_bzDecompress(&stream_);
            const size_t in = have->size() - stream_.avail_in, got = want - stream_.avail_out;
            feed_.used(in);
            if (status == BZ_STREAM_END) {
                BZ2_bzDecompressEnd(&stream_);
                stream_ = {};
                open_ = false;
            } else if (status != BZ_OK) {
                return fail(kDamaged);
            }
            if (got) return got;
            if (open_ && in == 0) return fail(have->empty() ? kCut : kDamaged);
        }
    }

private:
    Feed feed_;
    bz_stream stream_{};
    bool open_ = false, any_ = false;
};

class Zstd final : public Unpacker {
public:
    explicit Zstd(Packed in) : feed_(std::move(in)), context_(ZSTD_createDCtx()) {
        // (zstd's own program refuses the largest windows without being told; they only cost memory.)
        if (context_) ZSTD_DCtx_setParameter(context_, ZSTD_d_windowLogMax, 30);
    }
    ~Zstd() override { ZSTD_freeDCtx(context_); }
    Zstd(const Zstd&) = delete;
    Zstd& operator=(const Zstd&) = delete;
    Result<size_t> next(std::span<uint8_t> out) override {
        if (!context_) return fail("there is no memory to unpack it");
        if (out.empty()) return size_t{0};
        for (;;) {
            const auto have = feed_.bytes();
            if (!have) return fail(have.error());
            if (have->empty() && whole_) return size_t{0};
            ZSTD_inBuffer in{have->data(), have->size(), 0};
            ZSTD_outBuffer to{out.data(), out.size(), 0};
            const size_t hint = ZSTD_decompressStream(context_, &to, &in);
            if (ZSTD_isError(hint)) return fail(kDamaged);
            feed_.used(in.pos);
            whole_ = hint == 0;  // (at a frame's end; another may follow)
            if (to.pos) return to.pos;
            if (in.pos == 0 && !whole_) return fail(have->empty() ? kCut : kDamaged);
        }
    }

private:
    Feed feed_;
    ZSTD_DCtx* context_;
    bool whole_ = false;
};

// ---------------------------------------------------------------- deflate and deflate64

// RFC 1951's codes, looked up whole.
class Codes {
public:
    bool make(std::span<const uint8_t> lengths) {
        std::array<uint16_t, 16> count{}, next{};
        for (const uint8_t n : lengths) ++count[n];
        count[0] = 0;
        bits_ = 0;
        uint32_t code = 0, filled = 0;
        for (unsigned n = 1; n < 16; ++n) {
            code = (code + count[n - 1]) << 1;
            next[n] = static_cast<uint16_t>(code);
            filled += uint32_t{count[n]} << (15 - n);
            if (count[n]) bits_ = n;
        }
        if (filled > 1u << 15) return false;  // more codes than there can be
        table_.assign(size_t{1} << bits_, 0);
        for (size_t symbol = 0; symbol < lengths.size(); ++symbol) {
            const unsigned n = lengths[symbol];
            if (!n) continue;
            uint32_t value = next[n]++, turned = 0;
            for (unsigned i = 0; i < n; ++i) turned |= (value >> i & 1) << (n - 1 - i);
            for (size_t at = turned; at < table_.size(); at += size_t{1} << n) table_[at] = static_cast<uint16_t>(symbol << 4 | n);
        }
        return true;
    }
    unsigned bits() const { return bits_; }
    // The symbol and its length in the bits; 0: no such code.
    uint16_t find(uint32_t bits) const { return table_[bits & (table_.size() - 1)]; }

private:
    std::vector<uint16_t> table_{0};
    unsigned bits_ = 0;
};

class Inflate final : public Unpacker {
public:
    Inflate(Packed in, bool deflate64) : feed_(std::move(in)), wide_(deflate64), window_(size_t{1} << 16) {}
    Result<size_t> next(std::span<uint8_t> out) override {
        size_t n = 0;
        while (n < out.size()) {
            if (match_) {
                const size_t run = std::min<size_t>(match_, out.size() - n);
                for (size_t i = 0; i < run; ++i) out[n++] = keep(window_[(at_ - distance_) & 0xFFFF]);
                match_ -= static_cast<uint32_t>(run);
            } else if (state_ == State::Done) {
                break;
            } else if (state_ == State::Header) {
                if (!header()) return fail(why_);
            } else if (state_ == State::Stored) {
                if (!left_) {
                    state_ = last_ ? State::Done : State::Header;
                    continue;
                }
                uint32_t byte = 0;
                if (!take(8, byte)) return fail(why_);
                out[n++] = keep(static_cast<uint8_t>(byte));
                --left_;
            } else {
                uint32_t symbol = 0;
                if (!decode(literals_, symbol)) return fail(why_);
                if (symbol < 256) out[n++] = keep(static_cast<uint8_t>(symbol));
                else if (symbol == 256) state_ = last_ ? State::Done : State::Header;
                else if (!copy(symbol - 257)) return fail(why_);
            }
        }
        return n;
    }

private:
    enum class State { Header, Stored, Coded, Done };
    uint8_t keep(uint8_t byte) {
        window_[at_++ & 0xFFFF] = byte;
        return byte;
    }
    bool bad(const std::string& why) {
        why_ = why;
        return false;
    }
    // At least `n` bits at hand, unless the data ends before (then as many as there are).
    bool fill(unsigned n) {
        while (have_ < n) {
            const auto bytes = feed_.bytes();
            if (!bytes) return bad(bytes.error());
            if (bytes->empty()) return true;
            size_t used = 0;
            while (have_ <= 56 && used < bytes->size()) held_ |= uint64_t{(*bytes)[used++]} << have_, have_ += 8;
            feed_.used(used);
        }
        return true;
    }
    bool take(unsigned n, uint32_t& value) {
        if (!fill(n)) return false;
        if (have_ < n) return bad(kCut);
        value = static_cast<uint32_t>(held_ & ((uint64_t{1} << n) - 1));
        held_ >>= n, have_ -= n;
        return true;
    }
    bool decode(const Codes& codes, uint32_t& symbol) {
        if (!fill(codes.bits())) return false;
        const uint16_t found = codes.find(static_cast<uint32_t>(held_));
        const unsigned n = found & 15;
        if (!n) return bad(kDamaged);
        if (n > have_) return bad(kCut);
        held_ >>= n, have_ -= n;
        symbol = found >> 4;
        return true;
    }
    bool copy(uint32_t symbol) {
        static constexpr uint16_t kLength[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227};
        uint32_t extra = 0, place = 0;
        if (symbol < 28) {
            if (!take(symbol < 8 ? 0 : (symbol - 4) / 4, extra)) return false;
            match_ = kLength[symbol] + extra;
        } else if (symbol == 28) {  // deflate64: any length to 65538
            if (wide_ && !take(16, extra)) return false;
            match_ = wide_ ? 3 + extra : 258;
        } else {
            return bad(kDamaged);
        }
        if (!decode(distances_, place)) return false;
        if (place > (wide_ ? 31u : 29u)) return bad(kDamaged);
        const unsigned bits = place < 4 ? 0 : place / 2 - 1;
        if (!take(bits, extra)) return false;
        distance_ = (place < 4 ? place : (2u | (place & 1)) << bits) + 1 + extra;
        return distance_ <= at_ || bad(kDamaged);
    }
    bool header() {
        uint32_t value = 0;
        if (!take(3, value)) return false;
        last_ = value & 1;
        std::array<uint8_t, 320> lengths{};
        switch (value >> 1) {
        case 0: {
            uint32_t inverse = 0;
            if (!take(have_ % 8, value) || !take(16, left_) || !take(16, inverse)) return false;
            if ((left_ ^ inverse) != 0xFFFF) return bad(kDamaged);
            state_ = State::Stored;
            return true;
        }
        case 1:
            for (size_t i = 0; i < 288; ++i) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            literals_.make(std::span(lengths).first(288));
            std::fill_n(lengths.begin(), 32, uint8_t{5});
            distances_.make(std::span(lengths).first(32));
            state_ = State::Coded;
            return true;
        case 2: break;
        default: return bad(kDamaged);
        }
        uint32_t literals = 0, distances = 0, orders = 0;
        if (!take(5, literals) || !take(5, distances) || !take(4, orders)) return false;
        literals += 257, distances += 1, orders += 4;
        static constexpr uint8_t kOrder[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        for (uint32_t i = 0; i < orders; ++i) {
            if (!take(3, value)) return false;
            lengths[kOrder[i]] = static_cast<uint8_t>(value);
        }
        Codes order;
        if (!order.make(std::span(lengths).first(19))) return bad(kDamaged);
        lengths.fill(0);
        for (uint32_t i = 0; i < literals + distances;) {
            if (!decode(order, value)) return false;
            if (value < 16) {
                lengths[i++] = static_cast<uint8_t>(value);
                continue;
            }
            if (value == 16 && i == 0) return bad(kDamaged);
            const uint8_t repeated = value == 16 ? lengths[i - 1] : uint8_t{0};
            uint32_t more = 0;
            if (!take(value == 16 ? 2 : value == 17 ? 3 : 7, more)) return false;
            more += value == 18 ? 11 : 3;
            if (more > literals + distances - i) return bad(kDamaged);
            for (; more; --more) lengths[i++] = repeated;
        }
        if (!literals_.make(std::span(lengths).first(literals)) || !distances_.make(std::span(lengths).subspan(literals, distances))) return bad(kDamaged);
        state_ = State::Coded;
        return true;
    }

    Feed feed_;
    bool wide_, last_ = false;
    std::vector<uint8_t> window_;
    uint64_t at_ = 0, held_ = 0;
    unsigned have_ = 0;
    uint32_t left_ = 0, match_ = 0, distance_ = 0;
    State state_ = State::Header;
    Codes literals_, distances_;
    std::string why_;
};

class Exactly final : public Unpacker {
public:
    Exactly(UnpackerRef from, uint64_t skip, uint64_t size, std::optional<uint32_t> crc) : from_(std::move(from)), skip_(skip), left_(size), crc_(crc) {}
    Result<size_t> next(std::span<uint8_t> out) override {
        std::vector<uint8_t> past;
        while (skip_) {
            past.resize(static_cast<size_t>(std::min<uint64_t>(skip_, 1u << 20)));
            const auto n = from_->next(past);
            if (!n) return n;
            if (!*n) return fail(kCut);
            skip_ -= *n;
        }
        if (!left_ || out.empty()) return size_t{0};
        const auto n = from_->next(out.first(static_cast<size_t>(std::min<uint64_t>(out.size(), left_))));
        if (!n) return n;
        if (!*n) return fail(kCut);
        left_ -= *n;
        if (crc_) sum_ = mz_crc32(sum_, out.data(), *n);
        if (crc_ && !left_ && static_cast<uint32_t>(sum_) != *crc_) return fail(kDamaged + " (its CRC-32 doesn't match)");
        return n;
    }

private:
    UnpackerRef from_;
    uint64_t skip_, left_;
    std::optional<uint32_t> crc_;
    mz_ulong sum_ = MZ_CRC32_INIT;
};

}  // namespace

Result<UnpackerRef> stored(Packed in) { return std::make_unique<Stored>(std::move(in)); }
Result<UnpackerRef> unpack_lzma(Packed in, std::span<const uint8_t> props, std::optional<uint64_t> unpacked) {
    if (props.size() != LZMA_PROPS_SIZE) return fail("its LZMA properties are invalid");
    auto made = std::make_unique<Lzma>(std::move(in), unpacked);
    if (auto r = made->init(props.data()); !r) return fail(r.error());
    return made;
}
Result<UnpackerRef> unpack_lzma2(Packed in, uint8_t dictionary, std::optional<uint64_t> unpacked) {
    if (dictionary > 40) return fail("its LZMA2 properties are invalid");
    const uint32_t size = dictionary == 40 ? 0xFFFFFFFFu : (2u | (dictionary & 1u)) << (dictionary / 2 + 11);
    // (4: lc + lp is no more in LZMA2, and the SDK's decoder has its tables made for that.)
    const uint8_t props[5] = {4, static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8), static_cast<uint8_t>(size >> 16), static_cast<uint8_t>(size >> 24)};
    auto made = std::make_unique<Lzma2>(std::move(in), unpacked);
    if (auto r = made->init(props); !r) return fail(r.error());
    return made;
}
Result<UnpackerRef> unpack_bzip2(Packed in) { return std::make_unique<Bzip2>(std::move(in)); }
Result<UnpackerRef> unpack_zstd(Packed in) { return std::make_unique<Zstd>(std::move(in)); }
Result<UnpackerRef> unpack_deflate(Packed in, bool deflate64) { return std::make_unique<Inflate>(std::move(in), deflate64); }
Result<UnpackerRef> unpack_zip_lzma(Packed in, uint64_t unpacked) {
    uint8_t head[9];  // the LZMA SDK's version (2 bytes), the properties' size (2), the properties
    if (in.size < sizeof head) return fail(kCut);
    if (!in.read(in.at, head)) return fail("the file can't be read (is the drive it is on still there?)");
    if (le16(head + 2) != LZMA_PROPS_SIZE) return fail("its LZMA properties are invalid");
    in.at += sizeof head, in.size -= sizeof head;
    return unpack_lzma(std::move(in), std::span(head).subspan(4), unpacked);
}
UnpackerRef exactly(UnpackerRef from, uint64_t skip, uint64_t size, std::optional<uint32_t> crc) {
    return std::make_unique<Exactly>(std::move(from), skip, size, crc);
}

// ---------------------------------------------------------------- which file is the disc

std::string plain_name(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c < 0x20 || c > 0x7E) c = '?';
    return out;
}

Result<size_t> pick_disc(const std::string& archive, std::span<const ArchiveFile> files) {
    constexpr uint64_t kLeast = 0x2460;  // shorter than any disc's header
    std::vector<size_t> named;
    size_t largest = files.size();
    uint64_t all = 0;
    bool extracted = false;
    for (size_t i = 0; i < files.size(); ++i) {
        const std::string_view name = files[i].name;
        if (name.empty() || name.back() == '/' || name.back() == '\\' || name.starts_with("__MACOSX/")) continue;
        const size_t slash = name.find_last_of("/\\");
        std::string leaf(slash == name.npos ? name : name.substr(slash + 1));
        if (leaf.starts_with("._")) continue;  // (macOS's companions of the files)
        for (char& c : leaf)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        extracted |= leaf == "boot.bin" || leaf == "main.dol";
        all += files[i].size;
        if (files[i].size >= kLeast && (largest == files.size() || files[i].size > files[largest].size)) largest = i;
        const size_t dot = leaf.rfind('.');
        static constexpr std::string_view kDiscs[] = {"iso", "gcm", "ciso", "gcz", "wia", "rvz", "tgc"};
        if (dot != leaf.npos && dot != 0 && std::ranges::find(kDiscs, std::string_view(leaf).substr(dot + 1)) != std::end(kDiscs)) named.push_back(i);
    }
    if (named.size() == 1) return named.front();
    if (named.size() > 1)
        return fail(archive + " with " + num(named.size()) + " disc images in it (" + plain_name(files[named[0]].name) + ", " + plain_name(files[named[1]].name) +
                    (named.size() > 2 ? ", ..." : "") + "): unpack the one you want");
    if (extracted) return fail(archive + " with an extracted disc in it: unpack it, then choose the folder that holds sys and files");
    if (largest != files.size() && files[largest].size > all / 2) return largest;
    return fail(archive + " with no disc image in it (.iso, .gcm, .ciso, .gcz, .wia or .rvz)");
}

// ---------------------------------------------------------------- .7z

namespace {

const std::string k7z = "a .7z";
const std::string k7zDamaged = "a .7z whose list of files is damaged";

// The header's bytes, read in order; once past the end, `ok` stays false and everything reads as 0.
struct Reader {
    std::span<const uint8_t> bytes;
    size_t at = 0;
    bool ok = true;

    uint8_t byte() {
        if (at >= bytes.size()) return ok = false, uint8_t{0};
        return bytes[at++];
    }
    // As many leading ones in the first byte as bytes follow; the rest of it is the number's top.
    uint64_t number() {
        const uint8_t first = byte();
        uint64_t value = 0;
        uint8_t mask = 0x80;
        for (unsigned i = 0; i < 8; ++i, mask = static_cast<uint8_t>(mask >> 1)) {
            if (!(first & mask)) return value | uint64_t{static_cast<uint8_t>(first & (mask - 1))} << (8 * i);
            value |= uint64_t{byte()} << (8 * i);
        }
        return value;
    }
    // A number of things, each of which takes a byte at least, somewhere: no more than there are bytes.
    size_t count() {
        const uint64_t n = number();
        if (n > kMaxFiles) return ok = false, size_t{0};
        return static_cast<size_t>(n);
    }
    std::span<const uint8_t> take(uint64_t n) {
        if (n > bytes.size() - at) return ok = false, std::span<const uint8_t>();
        const auto part = bytes.subspan(at, static_cast<size_t>(n));
        at += part.size();
        return part;
    }
    uint32_t u32() {
        const auto b = take(4);
        return ok ? le32(b.data()) : 0;
    }
    std::vector<bool> bits(size_t n) {
        std::vector<bool> out(n);
        const auto b = take((n + 7) / 8);
        for (size_t i = 0; ok && i < n; ++i) out[i] = b[i / 8] >> (7 - i % 8) & 1;
        return out;
    }
    std::vector<bool> all_or_bits(size_t n) {
        if (byte()) return std::vector<bool>(ok ? n : 0, true);
        return bits(n);
    }
    std::vector<std::optional<uint32_t>> digests(size_t n) {
        std::vector<std::optional<uint32_t>> out(n);
        const auto there = all_or_bits(n);
        for (size_t i = 0; ok && i < n; ++i)
            if (there[i]) out[i] = u32();
        return out;
    }
};

struct Coder {
    uint64_t id = 0;
    std::vector<uint8_t> props;
};
struct Folder {
    std::vector<Coder> coders;
    size_t streams = 0;                 // packed ones
    size_t outputs = 0, main_output = 0;
    uint64_t size = 0;                  // unpacked
    std::optional<uint32_t> crc;
    uint64_t at = 0, packed = 0;        // its first packed stream in the file
    std::vector<uint64_t> files;        // the sizes of the files in it
    std::vector<std::optional<uint32_t>> file_crcs;
};

constexpr uint64_t kCopy = 0x00, kLzma2Id = 0x21, kLzmaId = 0x030101, kDeflateId = 0x040108, kDeflate64Id = 0x040109, kBzip2Id = 0x040202,
                   kZstdId = 0x04F71101, kAesId = 0x06F10701;

Folder read_folder(Reader& in) {
    Folder f;
    const size_t coders = in.count();
    if (coders == 0 || coders > 32) return in.ok = false, f;
    size_t inputs = 0;
    for (size_t i = 0; in.ok && i < coders; ++i) {
        const uint8_t flags = in.byte();
        Coder c;
        if ((flags & 15) > 8) return in.ok = false, f;
        for (const uint8_t b : in.take(flags & 15)) c.id = c.id << 8 | b;
        const size_t ins = flags & 0x10 ? in.count() : 1, outs = flags & 0x10 ? in.count() : 1;
        if (ins > 32 || outs > 32) return in.ok = false, f;
        inputs += ins, f.outputs += outs;
        if (flags & 0x20) {
            const auto props = in.take(in.number());
            c.props.assign(props.begin(), props.end());
        }
        f.coders.push_back(std::move(c));
    }
    if (!in.ok || f.outputs == 0 || inputs < f.outputs - 1) return in.ok = false, f;
    std::vector<bool> bound(f.outputs);
    for (size_t i = 1; in.ok && i < f.outputs; ++i) {
        (void)in.count();
        const size_t out = in.count();
        if (out >= f.outputs) return in.ok = false, f;
        bound[out] = true;
    }
    f.main_output = static_cast<size_t>(std::ranges::find(bound, false) - bound.begin());
    if (f.main_output == f.outputs) return in.ok = false, f;
    f.streams = inputs - (f.outputs - 1);
    if (f.streams == 0) return in.ok = false, f;
    if (f.streams > 1)
        for (size_t i = 0; i < f.streams; ++i) (void)in.count();
    return f;
}

std::vector<Folder> read_streams(Reader& in, uint64_t data_end) {
    std::vector<uint64_t> packed;
    std::vector<Folder> folders;
    uint64_t at = 32, id = in.number();
    if (id == 6) {  // PackInfo
        at += in.number();
        const size_t n = in.count();
        while (in.ok && (id = in.number()) != 0) {
            if (id == 9) for (size_t i = 0; in.ok && i < n; ++i) packed.push_back(in.number());
            else if (id == 10) (void)in.digests(n);
            else in.ok = false;
        }
        if (packed.size() != n) in.ok = false;
        id = in.number();
    }
    if (in.ok && id == 7) {  // UnpackInfo
        if (in.number() != 11) in.ok = false;
        const size_t n = in.count();
        if (in.byte() != 0) in.ok = false;  // (described elsewhere: no program writes that)
        for (size_t i = 0; in.ok && i < n; ++i) folders.push_back(read_folder(in));
        if (in.number() != 12) in.ok = false;
        for (Folder& f : folders)
            for (size_t i = 0; in.ok && i < f.outputs; ++i) {
                const uint64_t size = in.number();
                if (i == f.main_output) f.size = size;
            }
        while (in.ok && (id = in.number()) != 0) {
            if (id != 10) in.ok = false;
            else {
                const auto crcs = in.digests(folders.size());
                for (size_t i = 0; in.ok && i < folders.size(); ++i) folders[i].crc = crcs[i];
            }
        }
        id = in.number();
    }
    // Where each folder's packed bytes are.
    size_t stream = 0;
    for (Folder& f : folders) {
        if (!in.ok || f.streams > packed.size() - stream) return in.ok = false, folders;
        f.at = at, f.packed = packed[stream];
        for (size_t i = 0; i < f.streams; ++i) {
            const uint64_t size = packed[stream++];
            if (at > data_end || size > data_end - at) return in.ok = false, folders;
            at += size;
        }
        f.files = {f.size}, f.file_crcs = {f.crc};
    }
    if (in.ok && id == 8) {  // SubStreamsInfo
        id = in.number();
        size_t total = folders.size();
        if (id == 13) {
            total = 0;
            for (Folder& f : folders) {
                const size_t n = in.count();
                if (!in.ok || (total += n) > kMaxFiles) return in.ok = false, folders;
                f.files.assign(n, 0);
                f.file_crcs.assign(n, std::nullopt);
                if (n == 1) f.files[0] = f.size, f.file_crcs[0] = f.crc;
            }
            id = in.number();
        }
        for (Folder& f : folders) {
            if (f.files.size() < 2) continue;
            if (id != 9) return in.ok = false, folders;
            uint64_t left = f.size;
            for (size_t i = 0; in.ok && i + 1 < f.files.size(); ++i) {
                f.files[i] = in.number();
                if (f.files[i] > left) return in.ok = false, folders;
                left -= f.files[i];
            }
            f.files.back() = left;
        }
        if (id == 9) id = in.number();
        if (id == 10) {
            std::vector<std::optional<uint32_t>*> unknown;
            for (Folder& f : folders)
                for (auto& crc : f.file_crcs)
                    if (!crc) unknown.push_back(&crc);
            const auto crcs = in.digests(unknown.size());
            for (size_t i = 0; in.ok && i < unknown.size(); ++i) *unknown[i] = crcs[i];
            id = in.number();
        }
        if (id != 0) in.ok = false;
        id = in.number();
    }
    if (id != 0) in.ok = false;
    return folders;
}

Result<UnpackerRef> unpack_folder(const Folder& f, const ReadFn& read, const std::string& what) {
    for (const Coder& c : f.coders)
        if (c.id == kAesId) return fail(k7z + " whose " + what + " is encrypted with a password: unpack it first");
    if (f.size > kMaxUnpacked) return fail(k7zDamaged);
    Packed in{read, f.at, f.packed};
    if (f.coders.size() == 1) {
        const Coder& c = f.coders.front();
        switch (c.id) {
        case kCopy: return stored(std::move(in));
        case kLzmaId: return unpack_lzma(std::move(in), c.props, f.size);
        case kLzma2Id:
            if (c.props.size() == 1) return unpack_lzma2(std::move(in), c.props[0], f.size);
            break;
        case kDeflateId: return unpack_deflate(std::move(in), false);
        case kDeflate64Id: return unpack_deflate(std::move(in), true);
        case kBzip2Id: return unpack_bzip2(std::move(in));
        case kZstdId: return unpack_zstd(std::move(in));
        default: break;
        }
    }
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string methods;
    for (const Coder& c : f.coders) {
        methods += methods.empty() ? "" : " + ";
        std::string id;
        for (uint64_t v = c.id; v || id.empty(); v >>= 4) id.insert(id.begin(), kDigits[v & 15]);
        methods += id;
    }
    return fail(k7z + " whose " + what + " is packed with a method not read here (" + methods + "): unpack it first");
}

Result<std::vector<uint8_t>> unpack_header(const Folder& f, const ReadFn& read) {
    if (f.size > kMaxHeader) return fail(k7zDamaged);
    auto from = unpack_folder(f, read, "list of files");
    if (!from) return fail(from.error());
    const UnpackerRef whole = exactly(std::move(*from), 0, f.size, f.crc);
    std::vector<uint8_t> out;
    while (out.size() < f.size) {  // (grown as it comes: a damaged size asks for nothing)
        const size_t at = out.size();
        out.resize(static_cast<size_t>(std::min<uint64_t>(f.size, at + (1u << 20))));
        const auto n = whole->next(std::span(out).subspan(at));
        if (!n || !*n) return fail(k7zDamaged);
        out.resize(at + *n);
    }
    return out;
}

std::string utf8(std::span<const uint8_t> utf16) {  // (little-endian; a lone surrogate as '?')
    std::string out;
    for (size_t i = 0; i + 1 < utf16.size(); i += 2) {
        uint32_t c = le16(&utf16[i]);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < utf16.size()) {
            const uint32_t low = le16(&utf16[i + 2]);
            if (low >= 0xDC00 && low < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00), i += 2;
        }
        if (c >= 0xD800 && c < 0xE000) c = '?';
        const auto put = [&](uint32_t b) { out += static_cast<char>(b); };
        if (c < 0x80) put(c);
        else if (c < 0x800) put(0xC0 | c >> 6), put(0x80 | (c & 63));
        else if (c < 0x10000) put(0xE0 | c >> 12), put(0x80 | (c >> 6 & 63)), put(0x80 | (c & 63));
        else put(0xF0 | c >> 18), put(0x80 | (c >> 12 & 63)), put(0x80 | (c >> 6 & 63)), put(0x80 | (c & 63));
    }
    return out;
}

}  // namespace

bool is_7z(std::span<const uint8_t> b) { return b.size() >= 6 && std::memcmp(b.data(), "7z\xBC\xAF\x27\x1C", 6) == 0; }

Result<SevenZipDisc> open_7z(const ReadFn& read, uint64_t file_size) {
    const std::string cut = "a .7z cut short (an unfinished download or copy?)";
    uint8_t start[32];
    if (file_size < sizeof start) return fail(cut);
    if (!read(0, start)) return fail("the .7z can't be read");
    if (crc32_of(std::span(start).subspan(12)) != le32(start + 8)) return fail("a .7z whose start is damaged, or that was never finished");
    const uint64_t offset = le64(start + 12), size = le64(start + 20);
    if (offset > file_size - 32 || size > file_size - 32 - offset) return fail(cut);
    if (size > kMaxHeader) return fail(k7zDamaged);
    std::vector<uint8_t> header(static_cast<size_t>(size));
    if (!header.empty() && !read(32 + offset, header)) return fail("the .7z can't be read");
    if (crc32_of(header) != le32(start + 28)) return fail(k7zDamaged);

    // The list of files, packed itself as a rule.
    for (int packed = 0; !header.empty() && header[0] == 0x17; ++packed) {
        Reader in{std::span(header).subspan(1)};
        const auto folders = read_streams(in, 32 + offset);
        if (!in.ok || folders.empty() || packed == 4) return fail(k7zDamaged);
        auto next = unpack_header(folders.front(), read);
        if (!next) return fail(next.error());
        header = std::move(*next);
    }
    std::vector<Folder> folders;
    std::vector<ArchiveFile> files;
    std::vector<bool> empty;
    if (!header.empty()) {
        Reader in{header};
        if (in.byte() != 1) return fail(k7zDamaged);
        uint64_t id = in.number();
        if (id == 2) {  // ArchiveProperties
            while (in.ok && in.number() != 0) (void)in.take(in.number());
            id = in.number();
        }
        if (id == 3) (void)read_streams(in, 32 + offset), id = in.number();  // AdditionalStreamsInfo
        if (in.ok && id == 4) folders = read_streams(in, 32 + offset), id = in.number();
        if (in.ok && id == 5) {  // FilesInfo
            const size_t n = in.count();
            if (n > header.size()) return fail(k7zDamaged);  // (each has two bytes of name at least)
            files.resize(n);
            empty.resize(n);
            while (in.ok && (id = in.number()) != 0) {
                Reader part{in.take(in.number())};
                if (!in.ok) break;
                if (id == 14) empty = part.bits(n);
                if (id != 17) continue;  // (the times, the attributes, padding)
                if (part.byte() != 0) return fail(k7zDamaged);
                for (ArchiveFile& f : files) {
                    const size_t from = part.at;
                    while (part.ok) {
                        const auto c = part.take(2);
                        if (part.ok && le16(c.data()) == 0) break;
                    }
                    if (!part.ok) return fail(k7zDamaged);
                    f.name = utf8(part.bytes.subspan(from, part.at - 2 - from));
                }
                if (!part.ok) in.ok = false;
            }
        }
        if (!in.ok) return fail(k7zDamaged);
    }

    // The files with bytes, in the folders' order.
    struct Place {
        size_t folder = 0;
        uint64_t skip = 0;
        std::optional<uint32_t> crc;
    };
    std::vector<Place> places(files.size());
    size_t folder = 0, within = 0;
    uint64_t skip = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (empty[i]) {
            if (!files[i].name.empty()) files[i].name += '/';  // (a folder or an empty file: neither is a disc)
            continue;
        }
        while (folder < folders.size() && within == folders[folder].files.size()) ++folder, within = 0, skip = 0;
        if (folder == folders.size()) return fail(k7zDamaged);
        const Folder& f = folders[folder];
        places[i] = {folder, skip, f.file_crcs[within]};
        files[i].size = f.files[within];
        skip += f.files[within++];
    }
    const auto which = pick_disc(k7z, files);
    if (!which) return fail(which.error());
    const Place& place = places[*which];
    const std::string name = plain_name(files[*which].name);
    if (files[*which].size > kMaxUnpacked) return fail(k7zDamaged);
    auto from = unpack_folder(folders[place.folder], read, name);
    if (!from) return fail(from.error());
    return SevenZipDisc{files[*which].name, files[*which].size, place.crc, exactly(std::move(*from), place.skip, files[*which].size, place.crc)};
}

// ---------------------------------------------------------------- .xz

namespace {

const std::string kXzDamaged = "an .xz whose index is damaged, or that is cut short (an unfinished download or copy?)";

struct XzBlock {
    uint64_t at = 0, unpadded = 0, size = 0;
    uint8_t check = 0;
};
size_t check_size(uint8_t check) {  // by the check's number, 0 to 15
    static constexpr uint8_t kSizes[] = {0, 4, 4, 4, 8, 8, 8, 16, 16, 16, 32, 32, 32, 64, 64, 64};
    return kSizes[check & 15];
}
uint64_t vli(Reader& in) {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 63; shift += 7) {
        const uint8_t b = in.byte();
        value |= uint64_t{b & 0x7Fu} << shift;
        if (!(b & 0x80)) return value;
    }
    return in.ok = false, 0;
}
uint64_t crc64(uint64_t crc, std::span<const uint8_t> bytes) {  // (ECMA-182, as .xz has it)
    static const std::array<uint64_t, 256> table = [] {
        std::array<uint64_t, 256> t{};
        for (uint64_t i = 0; i < 256; ++i) {
            uint64_t v = i;
            for (int k = 0; k < 8; ++k) v = v & 1 ? 0xC96C5795D7870F42u ^ v >> 1 : v >> 1;
            t[static_cast<size_t>(i)] = v;
        }
        return t;
    }();
    crc = ~crc;
    for (const uint8_t b : bytes) crc = table[static_cast<size_t>((crc ^ b) & 0xFF)] ^ crc >> 8;
    return ~crc;
}

class Xz final : public Unpacker {
public:
    Xz(ReadFn read, std::vector<XzBlock> blocks) : read_(std::move(read)), blocks_(std::move(blocks)) {}
    Result<size_t> next(std::span<uint8_t> out) override {
        if (out.empty()) return size_t{0};
        for (;;) {
            if (!block_) {
                if (at_ == blocks_.size()) return size_t{0};
                if (auto r = begin(); !r) return fail(r.error());
            }
            const XzBlock& b = blocks_[at_];
            // (One more is asked for than is left: data that goes on is damaged, and the end has its marker.)
            const auto n = block_->next(out);
            if (!n) return n;
            if (*n > b.size - got_) return fail(kDamaged);
            got_ += *n;
            if (b.check == 1) crc32_ = mz_crc32(crc32_, out.data(), *n);
            if (b.check == 4) crc64_ = crc64(crc64_, out.first(*n));
            if (*n) return n;
            if (got_ != b.size) return fail(kDamaged);
            uint8_t check[8] = {};
            if (b.check == 1 || b.check == 4) {
                const size_t size = check_size(b.check);
                if (!read_(b.at + (b.unpadded - size + 3) / 4 * 4, std::span(check).first(size))) return fail("the file can't be read (is the drive it is on still there?)");
                if (b.check == 1 ? le32(check) != static_cast<uint32_t>(crc32_) : le64(check) != crc64_) return fail(kDamaged + " (its checksum doesn't match)");
            }
            block_.reset();
            ++at_;
        }
    }

private:
    Result<void> begin() {
        const XzBlock& b = blocks_[at_];
        got_ = 0, crc32_ = MZ_CRC32_INIT, crc64_ = 0;
        std::vector<uint8_t> h(1);
        if (!read_(b.at, h)) return fail("the file can't be read (is the drive it is on still there?)");
        const size_t size = (size_t{h[0]} + 1) * 4;
        if (h[0] == 0 || size + check_size(b.check) > b.unpadded) return fail(kDamaged);
        h.resize(size);
        if (!read_(b.at, h)) return fail("the file can't be read (is the drive it is on still there?)");
        if (crc32_of(std::span(h).first(size - 4)) != le32(&h[size - 4])) return fail(kDamaged);
        Reader in{std::span<const uint8_t>(h).first(size - 4), 1};
        const uint8_t flags = in.byte();
        if (flags & 0x40) (void)vli(in);
        if (flags & 0x80) (void)vli(in);
        const uint64_t filter = vli(in);
        const auto props = in.take(vli(in));
        if (!in.ok) return fail(kDamaged);
        if ((flags & 3) != 0 || filter != 0x21 || props.size() != 1) return fail("it is packed with a filter not read here: unpack it first");
        auto made = unpack_lzma2({read_, b.at + size, b.unpadded - size - check_size(b.check)}, props[0], b.size);
        if (!made) return fail(made.error());
        block_ = std::move(*made);
        return {};
    }
    ReadFn read_;
    std::vector<XzBlock> blocks_;
    size_t at_ = 0;
    UnpackerRef block_;
    uint64_t got_ = 0, crc64_ = 0;
    mz_ulong crc32_ = MZ_CRC32_INIT;
};

}  // namespace

bool is_xz(std::span<const uint8_t> b) { return b.size() >= 6 && std::memcmp(b.data(), "\xFD" "7zXZ\0", 6) == 0; }

Result<XzFile> open_xz(const ReadFn& read, uint64_t from, uint64_t file_size) {
    std::vector<XzBlock> blocks;  // from the last to the first
    XzFile out;
    out.checked = true;
    uint64_t end = file_size;  // of the stream looked at, from `from` on
    while (end) {
        uint8_t foot[12];
        if (end < 32) return fail(kXzDamaged);
        if (!read(from + end - 12, foot)) return fail("the .xz can't be read");
        if (std::all_of(foot + 8, foot + 12, [](uint8_t b) { return b == 0; })) {  // padding between streams
            // (A download's space set aside and never filled looks the same: gigabytes of it.)
            std::vector<uint8_t> zeros;
            for (bool more = true; more && end >= 4;) {
                zeros.resize(static_cast<size_t>(std::min<uint64_t>(end, 1u << 20)) & ~size_t{3});
                if (!read(from + end - zeros.size(), zeros)) return fail("the .xz can't be read");
                size_t left = zeros.size();
                while (left && !(zeros[left - 1] | zeros[left - 2] | zeros[left - 3] | zeros[left - 4])) left -= 4;
                end -= zeros.size() - left;
                more = left == 0;
            }
            continue;
        }
        if (foot[10] != 'Y' || foot[11] != 'Z' || foot[8] != 0 || foot[9] > 15 || crc32_of(std::span(foot).subspan(4, 6)) != le32(foot)) return fail(kXzDamaged);
        const uint64_t index_size = (uint64_t{le32(foot + 4)} + 1) * 4;
        if (index_size > kMaxHeader || index_size > end - 24) return fail(kXzDamaged);
        std::vector<uint8_t> index(static_cast<size_t>(index_size));
        if (!read(from + end - 12 - index_size, index)) return fail("the .xz can't be read");
        if (index[0] != 0 || crc32_of(std::span(index).first(index.size() - 4)) != le32(&index[index.size() - 4])) return fail(kXzDamaged);
        Reader in{std::span<const uint8_t>(index).first(index.size() - 4), 1};
        const uint64_t count = vli(in);
        if (!in.ok || count > index.size()) return fail(kXzDamaged);
        std::vector<XzBlock> here;
        uint64_t size = 0;
        for (uint64_t i = 0; i < count; ++i) {
            XzBlock b{size, vli(in), vli(in), foot[9]};
            if (!in.ok || b.unpadded == 0 || b.unpadded > end - 24 - index_size - size || b.size > kMaxUnpacked - out.size) return fail(kXzDamaged);
            size += (b.unpadded + 3) / 4 * 4;
            if (size > end - 24 - index_size) return fail(kXzDamaged);
            out.size += b.size;
            here.push_back(b);
        }
        const uint64_t start = end - 24 - index_size - size;
        uint8_t head[12];
        if (!read(from + start, head)) return fail("the .xz can't be read");
        if (!is_xz(head) || head[7] != foot[9]) return fail(kXzDamaged);
        if (foot[9] != 1 && foot[9] != 4) out.checked = false;
        for (XzBlock& b : here) b.at += from + start + 12;
        blocks.insert(blocks.end(), here.rbegin(), here.rend());
        end = start;
    }
    std::ranges::reverse(blocks);
    if (blocks.empty()) return fail("an empty .xz");
    out.unpacker = std::make_unique<Xz>(read, std::move(blocks));
    return out;
}

}  // namespace qilin::compressed
