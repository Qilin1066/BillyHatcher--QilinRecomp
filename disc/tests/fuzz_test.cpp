// The disc library against damaged and made-up images: every format it reads, from one small disc made
// here, altered over a thousand times (fuzz.hpp). Whatever is in a file, the reader reads it or says in
// words why not: no crash, no read out of place (CI's sanitizers), no gigabytes. No game files.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "archive_test.hpp"
#include "compressed_disc_test.hpp"
#include "container.hpp"
#include "fuzz.hpp"
#include "qilin/disc/disc.hpp"
#include "unpack.hpp"

namespace fs = std::filesystem;
namespace disc = qilin::disc;
namespace packed = qilin::compressed;
namespace made = qilin::compressed::testing;
using fuzz::Bytes;

namespace {

int failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s%s%s\n", what, detail.empty() ? "" : ": ", detail.c_str());
}

constexpr uint32_t kDolAt = 0x2600, kFstAt = 0x2800, kFilesAt = 0x3000;

// Header, bi2, apploader, a main.dol of one section, a table of two files and a folder with one.
Bytes make_disc() {
    Bytes d(0x4000, 0);
    std::memcpy(d.data(), "GQLE01", 6);
    made::put32(d, 0x1C, disc::kMagic);
    std::memcpy(d.data() + 0x20, "FUZZ", 4);
    std::memcpy(d.data() + disc::kApploaderOffset, "2003/04/17", 10);
    made::put32(d, disc::kApploaderOffset + 0x14, 0x40);
    made::put32(d, kDolAt, 0x100);
    made::put32(d, kDolAt + 0x48, 0x80003100);
    made::put32(d, kDolAt + 0x90, 0x20);
    made::put32(d, kDolAt + 0xE0, 0x80003100);
    struct Row {
        uint32_t type, name, offset, size;
    };
    static constexpr std::string_view names("a.bin\0folder\0b.bin\0c.bin\0", 25);
    static constexpr Row rows[] = {{1, 0, 0, 5}, {0, 0, kFilesAt, 0x300}, {1, 6, 0, 4}, {0, 13, kFilesAt + 0x400, 0x700}, {0, 19, kFilesAt + 0xC00, 0x3F0}};
    size_t at = kFstAt;
    for (const Row& r : rows) {
        made::put32(d, at, r.type << 24 | r.name), made::put32(d, at + 4, r.offset), made::put32(d, at + 8, r.size);
        at += 12;
    }
    std::memcpy(d.data() + at, names.data(), names.size());
    made::put32(d, 0x420, kDolAt), made::put32(d, 0x424, kFstAt);
    made::put32(d, 0x428, static_cast<uint32_t>(sizeof rows + names.size())), made::put32(d, 0x42C, static_cast<uint32_t>(sizeof rows + names.size()));
    for (size_t i = kFilesAt; i < d.size(); ++i) d[i] = static_cast<uint8_t>(i * 7 + (i >> 8));
    return d;
}

Bytes make_ciso(const Bytes& image) {
    constexpr size_t kBlock = 0x800;
    Bytes out(0x8000, 0);
    std::memcpy(out.data(), "CISO", 4);
    out[5] = kBlock >> 8;
    for (size_t at = 0; at < image.size(); at += kBlock) {
        const auto from = image.begin() + static_cast<std::ptrdiff_t>(at);
        if (std::all_of(from, from + kBlock, [](uint8_t b) { return b == 0; })) continue;
        out[8 + at / kBlock] = 1;
        out.insert(out.end(), from, from + kBlock);
    }
    return out;
}

uint32_t crc32_of(const Bytes& data) {
    uint32_t c = ~0u;
    for (const uint8_t b : data) {
        c ^= b;
        for (int i = 0; i < 8; ++i) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}

// `image` as disc.iso in a .zip: as it is, or as one deflate block of the fixed codes, literals only.
Bytes make_zip(const Bytes& image, bool deflate) {
    Bytes body = image;
    if (deflate) {
        body.clear();
        uint32_t bits = 0;
        int count = 0;
        const auto put = [&](uint32_t value, int n) {
            bits |= value << count, count += n;
            for (; count >= 8; count -= 8, bits >>= 8) body.push_back(static_cast<uint8_t>(bits));
        };
        const auto code = [&](uint32_t value, int n) {
            for (int i = n; i-- > 0;) put(value >> i & 1, 1);
        };
        put(1, 1), put(1, 2);
        for (const uint8_t b : image) b < 144 ? code(0x30u + b, 8) : code(0x190u + b - 144u, 9);
        code(0, 7);
        if (count) put(0, 8 - count);
    }
    constexpr std::string_view name = "disc.iso";
    const auto le = [](Bytes& to, uint64_t v, int n) {
        for (int i = 0; i < n; ++i) to.push_back(static_cast<uint8_t>(v >> 8 * i));
    };
    const auto fields = [&](Bytes& to) {
        le(to, 20, 2), le(to, 0, 2), le(to, deflate ? 8 : 0, 2), le(to, 0, 4), le(to, crc32_of(image), 4);
        le(to, body.size(), 4), le(to, image.size(), 4), le(to, name.size(), 2);
    };
    Bytes out;
    le(out, 0x04034B50, 4), fields(out), le(out, 0, 2);
    out.insert(out.end(), name.begin(), name.end());
    out.insert(out.end(), body.begin(), body.end());
    const size_t directory = out.size();
    le(out, 0x02014B50, 4), le(out, 20, 2), fields(out), le(out, 0, 2), le(out, 0, 8), le(out, 0, 2), le(out, 0, 4);
    out.insert(out.end(), name.begin(), name.end());
    const size_t length = out.size() - directory;
    le(out, 0x06054B50, 4), le(out, 0, 4), le(out, 1, 2), le(out, 1, 2), le(out, length, 4), le(out, directory, 4), le(out, 0, 2);
    return out;
}

void write(const fs::path& file, const Bytes& bytes) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        std::fputs("cannot write a test file\n", stderr);
        std::exit(1);
    }
}

// An image as Disc::open is given it, read all over if it opens. (True: it opened.)
bool try_disc(const fs::path& file, const Bytes& bytes) {
    write(file, bytes);
    const auto d = disc::Disc::open(file);
    if (!d) {
        check(!d.error().empty(), "a refusal says why");
        return false;
    }
    Bytes part(0x5000);
    for (const uint64_t at : {uint64_t{0}, uint64_t{0x2FF3}, d->size() / 2, d->size() - part.size()}) (void)d->read(at, part);
    check(!d->read(d->size(), std::span(part).first(1)) && !d->read(~uint64_t{0}, part), "a read past the disc's end is refused");
    (void)d->dol();
    (void)disc::verify(*d);
    for (const disc::Entry& e : d->entries())
        if (!e.directory && e.size && e.size <= part.size()) (void)d->read_file(e, 0, std::span(part).first(e.size));
    return true;
}

// A compressed image alone, from memory.
void try_image(const Bytes& bytes) {
    const auto image = packed::Image::open(made::reader(bytes), bytes.size());
    if (!image) return check(!image.error().empty(), "a refusal says why");
    Bytes part(0x9000);
    const uint64_t size = image->disc_size();
    for (const uint64_t at : {uint64_t{0}, uint64_t{0x7FF1}, size / 2, size - std::min<uint64_t>(size, part.size())}) (void)image->read_disc(at, part);
    for (size_t p = 0; p < image->partitions().size(); ++p) (void)image->read_partition(p, 0, part);
}

void refused(const fs::path& file, const Bytes& bytes, std::string_view why) {
    write(file, bytes);
    const auto d = disc::Disc::open(file);
    check(!d && d.error().find(why) != std::string::npos, std::string(why).c_str(), d ? "it opened" : d.error());
}

}  // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("qilin-disc-fuzz-" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const fs::path file = dir / "altered.img";
    disc::testing::set_cache(dir / "cache");
    const auto forget = [] {  // (what a changed archive unpacked to: a kind's worth at a time)
        for (const disc::UnpackedImage& u : disc::unpacked_images()) fs::remove(u.path);
    };
    fuzz::Random random(0x51494C494E);
    const Bytes image = make_disc();
    made::Source source;
    source.iso = image;

    struct Kind {
        const char* name;
        Bytes good;
        size_t head;
    };
    const Kind kinds[] = {
        {"iso", image, 0x2900},
        {"ciso", make_ciso(image), 0x20},
        {"gcz", made::write_gcz(image, 0x800), 0xA0},
        {"wia none", made::write_wia(source, {false, made::kNone, 0x200000}), 0x124},
        {"wia purge", made::write_wia(source, {false, made::kPurge, 0x200000}), 0x124},
        {"wia bzip2", made::write_wia(source, {false, made::kBzip2, 0x200000}), 0x124},
        {"wia lzma2", made::write_wia(source, {false, made::kLzma2, 0x200000}), 0x124},
        {"rvz lzma", made::write_wia(source, {true, made::kLzma, 0x8000}), 0x124},
        {"rvz zstd", made::write_wia(source, {true, made::kZstd, 0x8000}), 0x124},
        {"zip stored", make_zip(image, false), 0x30},
        {"zip deflated", make_zip(image, true), 0x30},
        {"7z lzma2", disc::testing::write_7z({{"disc.iso", image}}, disc::testing::Coder::lzma2), image.size() + 0x200},
        {"7z packed list", disc::testing::write_7z({{"a.txt", Bytes(100, 'a')}, {"disc.iso", image}}, disc::testing::Coder::lzma, true), 0x40},
        {"xz", disc::testing::write_xz(image, 0x1800), 0x40},
        {"bz2", disc::testing::pack7(disc::testing::Coder::bzip2, image), 0x40},
        {"tgc", disc::testing::write_tgc(image, kFilesAt), 0x38},
        {"nkit", disc::testing::write_nkit(image, kFilesAt), 0x2900},
    };
    for (const Kind& k : kinds) {
        check(try_disc(file, k.good), k.name, "the image it is all made from doesn't open");
        int opened = 0;
        for (int i = 0; i < 8; ++i) opened += try_disc(file, fuzz::altered(k.good, k.head, random));
        std::printf("%s: %d of 8 altered images open\n", k.name, opened);
        forget();
    }
    // A .7z's own checksums find nearly every change before its list is looked at: the list again, with them put right.
    {
        const Bytes good = disc::testing::write_7z({{"a.txt", Bytes(100, 'a')}, {"disc.iso", image}}, disc::testing::Coder::copy);
        const size_t list = 32 + 100 + image.size();
        for (int i = 0; i < 60; ++i) {
            Bytes b(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(list));
            const Bytes changed = fuzz::altered(Bytes(good.begin() + static_cast<std::ptrdiff_t>(list), good.end()), good.size(), random);
            Bytes start;
            disc::testing::le(start, list - 32, 8), disc::testing::le(start, changed.size(), 8), disc::testing::le(start, crc32_of(changed), 4);
            std::copy(start.begin(), start.end(), b.begin() + 12);
            Bytes sum;
            disc::testing::le(sum, crc32_of(start), 4);
            std::copy(sum.begin(), sum.end(), b.begin() + 8);
            disc::testing::add(b, changed);
            try_disc(file, b);
        }
        forget();
    }
    // deflate64 from anything at all.
    for (int i = 0; i < 300; ++i) {
        const Bytes b = fuzz::altered(disc::testing::deflate64(Bytes(image.begin() + 0x2F00, image.end())), 64, random);
        auto from = packed::unpack_deflate({made::reader(b), 0, b.size()}, i % 2 == 0);
        Bytes out(100'000);
        size_t all = 0;
        for (auto n = (*from)->next(out); n && *n && all < 10'000'000; n = (*from)->next(out)) all += *n;
    }
    // A .zip's directory is at its end.
    for (const size_t k : {size_t{9}, size_t{10}})
        for (int i = 0; i < 8; ++i) {
            Bytes b = kinds[k].good;
            const size_t from = b.size() - 0x4C;  // the directory's one entry, then its end
            const Bytes tail = fuzz::altered(Bytes(b.begin() + static_cast<std::ptrdiff_t>(from), b.end()), 0x4C, random);
            b.resize(from);
            b.insert(b.end(), tail.begin(), tail.end());
            try_disc(file, b);
        }

    // The compressed formats alone, from memory: discs with padding runs and zero stretches, and a Wii's partition.
    const made::Source gamecube = made::gamecube_sample(), wii = made::wii_sample();
    const std::pair<Bytes, size_t> images[] = {
        {made::write_gcz(gamecube.iso, 0x4000), 0x140},
        {made::write_wia(gamecube, {false, made::kPurge, 0x200000}), 0x124},
        {made::write_wia(gamecube, {true, made::kZstd, 0x8000}), 0x124},
        {made::write_wia(gamecube, {true, made::kLzma2, 0x8000}), 0x124},
        {made::write_wia(gamecube, {true, made::kNone, 0x8000}), 0x124},
        {made::write_wia(gamecube, {false, made::kBzip2, 0x200000}), 0x124},
        {made::write_wia(wii, {false, made::kPurge, 0x200000}), 0x154},
        {made::write_wia(wii, {true, made::kLzma, 0x10000}), 0x154},
        {made::write_wia(wii, {true, made::kZstd, 0x8000}), 0x154},
    };
    for (const auto& [good, head] : images)
        for (int i = 0; i < 12; ++i) try_image(fuzz::altered(good, head, random));

    // The file table alone.
    const Bytes table(image.begin() + kFstAt, image.begin() + kFstAt + 12 * 5 + 25);
    check(disc::parse_fst(table).has_value(), "the table it is all made from reads");
    for (int i = 0; i < 1000; ++i) {
        const auto entries = disc::parse_fst(fuzz::altered(table, table.size(), random));
        check(entries ? !entries->empty() && entries->front().directory : !entries.error().empty(), "a table reads, or a refusal says why");
    }

    // Small files that ask for far more than they are.
    {
        Bytes shared(12, 0);  // 40,000 files, all of one name of 4,000 letters
        constexpr uint32_t kFiles = 40'000;
        shared[0] = 1, made::put32(shared, 8, kFiles + 1);
        shared.resize(12 * (size_t{kFiles} + 1), 0);
        shared.insert(shared.end(), 4000, 'n');
        shared.push_back(0);
        const auto entries = disc::parse_fst(shared);
        check(!entries && entries.error().find("paths come to more than") != std::string::npos, "a table whose paths would take gigabytes is refused",
              entries ? "it was read" : entries.error());
    }
    {
        Bytes ciso = make_ciso(image);
        ciso[5] = 0, ciso[7] = 0x40, ciso[0x7FFF] = 1;  // blocks of 1 GB, the last of them there: 32 TB of disc
        refused(file, ciso, "more than any disc holds");
    }
    Bytes rvz = made::write_wia(source, {true, made::kZstd, 0x8000});
    made::put32(rvz, 0x48 + 0xC4, 1u << 24);
    refused(file, rvz, "more than its disc");
    rvz = made::write_wia(source, {true, made::kZstd, 0x8000});
    rvz[0x24] = 0x10;
    refused(file, rvz, "more than any disc holds");
    Bytes gcz = made::write_gcz(image, 0x800);
    gcz[16 + 6] = 1;
    refused(file, gcz, "more than any disc holds");

    check(fuzz::memory_stayed_under(700), "no image made it take gigabytes");
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::printf("%s\n", failures ? "FAILED" : "disc fuzz test: all passed");
    return failures ? 1 : 0;
}
