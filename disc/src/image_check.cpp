// The whole-image check (image_check.hpp).
#include "qilin/disc/image_check.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <optional>
#include <utility>

#include "compressed_disc.hpp"
#include "container.hpp"
#include "file.hpp"

namespace qilin::disc {

namespace {

constexpr size_t kStep = 1u << 20;       // read at a time
constexpr size_t kPiece = 32u << 10;     // and, where that fails, at a time to find how far the damage goes
constexpr size_t kMaxFailures = 512;     // pieces that can't be read before the check gives up
constexpr size_t kMaxNamed = 5;          // files named for one damaged part
constexpr uint32_t kPurge = 1;           // WIA's compression method

std::string num(uint64_t n) { return std::to_string(n); }
uint32_t le32(const uint8_t* p) { return uint32_t{p[3]} << 24 | uint32_t{p[2]} << 16 | uint32_t{p[1]} << 8 | uint32_t{p[0]}; }
uint64_t le64(const uint8_t* p) { return uint64_t{le32(p + 4)} << 32 | le32(p); }
uint64_t be64(const uint8_t* p) { return uint64_t{be32(p)} << 32 | be32(p + 4); }

uint32_t adler32(std::span<const uint8_t> bytes) {
    uint32_t a = 1, b = 0;
    while (!bytes.empty()) {
        const auto part = bytes.first(std::min<size_t>(bytes.size(), 5552));  // (as many as can't overflow)
        for (const uint8_t c : part) a += c, b += a;
        a %= 65521, b %= 65521;
        bytes = bytes.subspan(part.size());
    }
    return b << 16 | a;
}

struct Crc32 {
    uint32_t value = 0xFFFFFFFFu;
    void add(std::span<const uint8_t> bytes) {
        static const std::array<uint32_t, 256> table = [] {
            std::array<uint32_t, 256> t{};
            for (uint32_t i = 0; i < 256; ++i) {
                t[i] = i;
                for (int k = 0; k < 8; ++k) t[i] = t[i] & 1 ? 0xEDB88320u ^ t[i] >> 1 : t[i] >> 1;
            }
            return t;
        }();
        for (const uint8_t c : bytes) value = table[(value ^ c) & 0xFF] ^ value >> 8;
    }
    uint32_t get() const { return ~value; }
};

struct Checker {
    const ImageFile& image;
    const Progress& progress;
    ImageCheck& result;
    uint64_t done = 0, total = 0;

    void advance(uint64_t bytes) {
        done += bytes;
        if (progress) progress(std::min(done, total), total);
    }

    // The whole image file's CRC-32; nothing if it can't all be read (which is said).
    std::optional<uint32_t> crc() {
        Crc32 sum;
        std::vector<uint8_t> buffer(kStep);
        const uint64_t size = image.size();
        for (uint64_t at = 0; at < size;) {
            const auto part = std::span(buffer).first(static_cast<size_t>(std::min<uint64_t>(kStep, size - at)));
            if (auto r = image.read_at(at, part); !r) {
                result.problems.push_back(r.error());
                advance(size - at);
                return std::nullopt;
            }
            sum.add(part);
            at += part.size();
            advance(part.size());
        }
        return sum.get();
    }

    // GCZ: 32 bytes of header, a pointer per block, an Adler-32 per block of its stored bytes, the blocks.
    void gcz(const uint8_t* header) {
        constexpr uint64_t kStored = 1ull << 63;
        const uint64_t size = le64(header + 8);
        const uint32_t block_size = le32(header + 24), count = le32(header + 28);
        // (Disc::open has checked these against the file's size, and each block's place.)
        std::vector<uint8_t> tables(size_t{count} * 12), block;
        if (auto r = image.read_at(32, tables); !r) {
            result.problems.push_back(r.error());
            return;
        }
        const uint64_t data = 32 + uint64_t{count} * 12;
        uint32_t wrong = 0, first = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t pointer = le64(&tables[size_t{i} * 8]), start = pointer & ~kStored;
            // (Up to the next block's place, as the reader takes it: a last block may be stored padded to a whole one.)
            const uint64_t end = i + 1 < count ? le64(&tables[size_t{i + 1} * 8]) & ~kStored : size;
            bool right = end >= start && end - start <= 2 * uint64_t{block_size} + 1024;
            if (right) {
                block.resize(static_cast<size_t>(end - start));
                right = image.read_at(data + start, block) && adler32(block) == le32(&tables[size_t{count} * 8 + size_t{i} * 4]);
                advance(block.size());
            }
            if (!right && !wrong++) first = i;
        }
        if (wrong)
            result.problems.push_back(num(wrong) + " of the image's " + num(count) + " blocks don't match their checksums; the first holds the disc's bytes from " +
                                      hex(uint64_t{first} * block_size));
        else result.checked.push_back("all " + num(count) + " blocks match their checksums");
    }

    // WIA and RVZ: wia_file_head_t (0x48 bytes), then wia_disc_t.
    void wia(const Disc& contents_of, const uint8_t* header) {
        const std::string kind = header[0] == 'R' ? "RVZ" : "WIA";
        bool right = true;
        const auto matches = [&](std::span<const uint8_t> bytes, const uint8_t* hash, const char* what) {
            const auto is = sha1(bytes);
            if (std::equal(is.begin(), is.end(), hash)) return;
            right = false;
            result.problems.push_back(std::string("the image's ") + what + " is damaged (its SHA-1 doesn't match)");
        };
        matches(std::span(header, 0x34), header + 0x34, "first header");
        if (const uint64_t whole = be64(header + 0x2C); whole != image.size()) {
            right = false;
            result.problems.push_back("the image file is " + num(image.size()) + " bytes, but was " + num(whole) + " when it was made: it is " +
                                      (image.size() < whole ? "cut short (an unfinished copy or download?)" : "longer than it should be"));
        }
        std::vector<uint8_t> disc(std::min<uint32_t>(be32(header + 0xC), 0x1000));  // (at least 0xD5: Disc::open)
        if (auto r = image.read_at(0x48, disc); !r) {
            result.problems.push_back(r.error());
            return;
        }
        matches(disc, header + 0x10, "second header");
        if (right) result.checked.push_back("the image's headers match their SHA-1s, and the file has the size it was made with");
        if (disc.size() >= 0xD4 && be32(&disc[4]) == kPurge) return purged(contents_of, disc);
        result.unproved.push_back(kind + " keeps no checksum of a GameCube disc's contents: damage to them shows as data that no longer unpacks, "
                                         "which most damage does, but not all");
    }

    // A purged chunk or table: segments (an offset and a size, then the bytes), then a SHA-1 of them.
    // Its segments, if that matches.
    std::optional<std::vector<uint8_t>> purged_at(uint64_t offset, uint64_t stored) const {
        if (stored < 20 || offset > image.size() || stored > image.size() - offset) return std::nullopt;
        std::vector<uint8_t> bytes(static_cast<size_t>(stored));
        if (!image.read_at(offset, bytes)) return std::nullopt;
        const auto is = sha1(std::span(bytes).first(bytes.size() - 20));
        if (!std::equal(is.begin(), is.end(), bytes.end() - 20)) return std::nullopt;
        bytes.resize(bytes.size() - 20);
        return bytes;
    }
    std::optional<std::vector<uint8_t>> purged_table(uint64_t offset, uint64_t stored, uint64_t size) const {
        const auto in = purged_at(offset, stored);
        if (!in) return std::nullopt;
        std::vector<uint8_t> out(static_cast<size_t>(size));  // (Disc::open has bounded it)
        for (size_t at = 0; at < in->size();) {
            if (in->size() - at < 8) return std::nullopt;
            const uint32_t to = be32(in->data() + at), n = be32(in->data() + at + 4);
            at += 8;
            if (n > in->size() - at || to > out.size() || n > out.size() - to) return std::nullopt;
            std::copy_n(in->begin() + static_cast<std::ptrdiff_t>(at), n, out.begin() + static_cast<std::ptrdiff_t>(to));
            at += n;
        }
        return out;
    }
    // A purged WIA: the one kind whose chunks have a hash each. `d` is its wia_disc_t.
    void purged(const Disc& contents_of, std::span<const uint8_t> d) {
        const uint64_t before = done;
        const uint32_t chunk = be32(&d[0xC]), n_raw = be32(&d[0xB4]), n_groups = be32(&d[0xC4]);
        const auto raw = purged_table(be64(&d[0xB8]), be32(&d[0xC0]), uint64_t{n_raw} * 24);
        const auto groups = purged_table(be64(&d[0xC8]), be32(&d[0xD0]), uint64_t{n_groups} * 8);
        if (!raw || !groups) {
            result.problems.push_back("one of the image's tables doesn't match its SHA-1");
        } else {
            uint64_t count = 0, wrong = 0;
            for (uint32_t i = 0; i < n_raw; ++i) {
                const uint8_t* const r = &(*raw)[size_t{i} * 24];
                const uint64_t start = be64(r) / 0x8000 * 0x8000, end = be64(r) + be64(r + 8);
                const uint32_t first = be32(r + 16);
                if (end <= start) continue;  // (it holds nothing: the image's reader hasn't looked at its chunks either)
                for (uint32_t k = 0; k < be32(r + 20) && uint64_t{first} + k < n_groups; ++k) {
                    const uint8_t* const g = &(*groups)[(size_t{first} + k) * 8];
                    const uint32_t stored = be32(g + 4);
                    if (!stored) continue;  // (all zero)
                    ++count;
                    advance(stored);
                    if (purged_at(uint64_t{be32(g)} * 4, stored)) continue;
                    if (++wrong > 8) continue;
                    const uint64_t from = start + uint64_t{k} * chunk, to = std::min(from + chunk, end);
                    result.problems.push_back("the disc from " + hex(from) + " to " + hex(to) + " doesn't match its SHA-1, " + touches(contents_of, from, to));
                }
            }
            if (wrong > 8) result.problems.push_back("and " + num(wrong - 8) + " more parts don't match theirs");
            if (!wrong) result.checked.push_back("all " + num(count) + " chunks match their SHA-1s");
        }
        if (done - before < image.size()) advance(image.size() - (done - before));
    }

    // What lies on this part of the disc, for a player to know what the damage touches.
    static std::string touches(const Disc& disc, uint64_t from, uint64_t to) {
        const auto meets = [&](uint64_t offset, uint64_t size) { return size && offset < to && offset + size > from; };
        std::vector<std::string> names;
        if (meets(0, uint64_t{kApploaderOffset} + disc.apploader_range().size) || meets(disc.fst_range().offset, disc.fst_range().size))
            names.push_back("the disc's own tables");
        if (meets(disc.dol_range().offset, disc.dol_range().size)) names.push_back("the game's program");
        for (const Entry& e : disc.entries())
            if (!e.directory && meets(e.offset, e.size)) names.push_back(e.path);
        if (names.empty()) return "no file is there, so the game shouldn't miss it";
        std::string out = "in ";
        for (size_t i = 0; i < std::min(names.size(), kMaxNamed); ++i) out += (i ? ", " : "") + names[i];
        if (names.size() > kMaxNamed) out += " and " + num(names.size() - kMaxNamed) + " more";
        return out;
    }

    // Every byte of the disc, as the game would be given it.
    void contents(const Disc& disc) {
        struct Damage {
            uint64_t from, to;
            std::string why;
        };
        std::vector<Damage> damage;
        std::vector<uint8_t> buffer(kStep);
        size_t failures = 0;
        for (uint64_t at = 0; at < disc.size() && failures < kMaxFailures;) {
            const auto part = std::span(buffer).first(static_cast<size_t>(std::min<uint64_t>(kStep, disc.size() - at)));
            if (!disc.read(at, part))
                for (uint64_t p = at; p < at + part.size() && failures < kMaxFailures; p += kPiece) {
                    const auto piece = part.first(static_cast<size_t>(std::min<uint64_t>(kPiece, at + part.size() - p)));
                    const auto r = disc.read(p, piece);
                    if (r) continue;
                    ++failures;
                    if (damage.empty() || damage.back().to != p) damage.push_back({p, p, r.error()});
                    damage.back().to = p + piece.size();
                }
            at += part.size();
            advance(part.size());
        }
        for (const Damage& d : damage)
            result.problems.push_back("the disc from " + hex(d.from) + " to " + hex(d.to) + " can't be read, " + touches(disc, d.from, d.to) + " (" + d.why + ")");
        if (failures >= kMaxFailures) result.problems.push_back("the check stopped there: too much can't be read");
        else if (damage.empty()) result.checked.push_back("all " + num(disc.size()) + " bytes of the disc could be read");
    }

    // (That no file lies past the image's end is Disc::open's business.)
    void end_left_out(uint64_t held) {
        if (held < kDiscSize) result.checked.push_back("the image leaves out the disc's end, where there are no files");
    }
};

}  // namespace

std::array<uint8_t, 20> sha1(std::span<const uint8_t> bytes) {
    std::array<uint32_t, 5> h{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    const auto block = [&](const uint8_t* p) {
        uint32_t w[80];
        for (size_t i = 0; i < 16; ++i) w[i] = be32(p + 4 * i);
        for (size_t i = 16; i < 80; ++i) w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        auto [a, b, c, d, e] = h;
        for (size_t i = 0; i < 80; ++i) {
            const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
            const uint32_t k = i < 20 ? 0x5A827999u : i < 40 ? 0x6ED9EBA1u : i < 60 ? 0x8F1BBCDCu : 0xCA62C1D6u;
            const uint32_t t = std::rotl(a, 5) + f + e + k + w[i];
            e = d, d = c, c = std::rotl(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    };
    const uint64_t bits = uint64_t{bytes.size()} * 8;
    for (; bytes.size() >= 64; bytes = bytes.subspan(64)) block(bytes.data());
    uint8_t last[128] = {};
    if (!bytes.empty()) std::memcpy(last, bytes.data(), bytes.size());
    last[bytes.size()] = 0x80;
    const size_t size = bytes.size() < 56 ? 64 : 128;
    for (size_t i = 0; i < 8; ++i) last[size - 1 - i] = static_cast<uint8_t>(bits >> (8 * i));
    block(last);
    if (size == 128) block(last + 64);
    std::array<uint8_t, 20> out{};
    for (size_t i = 0; i < 20; ++i) out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
    return out;
}

Result<ImageCheck> check_image(const std::filesystem::path& path, const Progress& progress) {
    const auto disc = Disc::open(path);
    if (!disc) return fail(disc.error());
    ImageCheck result;
    if (disc->format() == Format::folder) {
        result.unproved.push_back("an extracted folder has no checksums: its files are all there and have the right sizes, but could still be changed");
        struct None final : ImageFile {
            uint64_t size() const override { return 0; }
            Result<void> read_at(uint64_t, std::span<uint8_t>) const override { return fail("a folder"); }
        } none;
        Checker check{none, progress, result, 0, disc->size()};
        check.contents(*disc);
        return result;
    }

    const auto container = open_container(path);
    if (!container) return fail(container.error());
    const ImageFile& image = *container->file;
    Checker check{image, progress, result, 0, disc->size()};
    uint8_t header[0x48] = {};
    if (auto r = image.read_at(0, std::span(header, static_cast<size_t>(std::min<uint64_t>(sizeof header, image.size())))); !r) return fail(r.error());

    const bool gcz = disc->format() == Format::gcz, wia = disc->format() == Format::wia || disc->format() == Format::rvz;
    // NKit gives its whole image file the CRC-32 of the disc it was made from, and that is in its header.
    // (Of one packed again by another program it isn't: not a sign of damage there.)
    const bool nkit = disc->nkit() && (gcz || disc->format() == Format::iso);
    if (container->crc || nkit) check.total += image.size();
    if (gcz) check.total += le64(header + 8);
    uint8_t method[4] = {};  // (wia_disc_t's second word)
    if (wia && image.read_at(0x4C, method) && be32(method) == kPurge) check.total += image.size();
    bool proved = container->checked;
    if (container->parts > 1) result.checked.push_back("the image's " + num(container->parts) + " parts are there");
    if (container->checked) result.checked.push_back("the " + container->kind + "'s checksum of the image matched when it was unpacked");
    if (container->crc || nkit) {
        const auto crc = check.crc();
        if (crc && container->crc) {
            if (*crc != *container->crc) result.problems.push_back("the image inside the " + container->kind + " isn't the one that was put in it (its CRC-32 doesn't match)");
            else result.checked.push_back("the " + container->kind + "'s CRC-32 of the image matches"), proved = true;
        }
        if (crc && nkit) {
            if (*crc == be32(&disc->boot_bin()[0x208])) result.checked.push_back("the image file's CRC-32 is the one NKit gave it"), proved = true;
            else if (!gcz && !proved) result.problems.push_back("the image file isn't as NKit made it (its CRC-32 doesn't match)");
        }
    }
    if (gcz) check.gcz(header), check.end_left_out(le64(header + 16));
    else if (wia) check.wia(*disc, header), check.end_left_out(be64(header + 0x24));
    else if (disc->format() == Format::iso && !disc->nkit()) check.end_left_out(image.size());
    if (disc->nkit()) result.checked.push_back("an NKit image: the padding between the files is left out, which no game reads");
    if (!gcz && !wia && !proved && result.problems.empty())
        result.unproved.push_back("this kind of image has no checksums: a byte changed in it can't be noticed");
    check.contents(*disc);
    return result;
}

}  // namespace qilin::disc
