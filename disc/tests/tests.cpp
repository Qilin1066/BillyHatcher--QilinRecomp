// The disc library against discs made here: one synthetic disc written as a
// plain image, a CISO with absent blocks and an extracted folder must read the
// same in every way; malformed ones must be refused with a message that says
// what is wrong. No game files (runs in CI).
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <print>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include "archive_test.hpp"
#include "compressed_disc_test.hpp"
#include "container.hpp"
#include "file.hpp"
#include "qilin/disc/disc.hpp"
#include "qilin/disc/image_check.hpp"
#include "unpack.hpp"

using namespace qilin::disc;
namespace fs = std::filesystem;

namespace {

int failures = 0;
#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::println(stderr, "{}:{}: CHECK failed: {}", __FILE__, __LINE__, #cond); \
            ++failures;                                                                 \
        }                                                                               \
    } while (0)

// The test's folder, removed however the test ends (an early return or exit included).
fs::path scratch;
void remove_scratch() {
    std::error_code ec;
    fs::remove_all(scratch, ec);
}

using Bytes = std::vector<uint8_t>;

void put32(Bytes& d, size_t at, uint32_t v) {
    d[at] = static_cast<uint8_t>(v >> 24);
    d[at + 1] = static_cast<uint8_t>(v >> 16);
    d[at + 2] = static_cast<uint8_t>(v >> 8);
    d[at + 3] = static_cast<uint8_t>(v);
}
uint32_t get32(const Bytes& d, size_t at) {
    return uint32_t{d[at]} << 24 | uint32_t{d[at + 1]} << 16 | uint32_t{d[at + 2]} << 8 | uint32_t{d[at + 3]};
}
void put(Bytes& d, size_t at, std::string_view text) { std::memcpy(d.data() + at, text.data(), text.size()); }

// Never zero, so a present byte is told from a gap.
Bytes pattern(size_t n, unsigned seed) {
    Bytes v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>((i * 31 + seed * 17) % 255 + 1);
    return v;
}

void write(const fs::path& file, std::span<const uint8_t> bytes) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        std::println(stderr, "cannot write a test file");
        std::exit(1);
    }
}

// ---------------------------------------------------------------- the synthetic disc

struct Node {
    std::string name;
    bool directory = false;
    uint32_t offset = 0;
    Bytes data;
    std::vector<Node> children;
};

Node make_file(std::string name, uint32_t offset, Bytes data) { return {std::move(name), false, offset, std::move(data), {}}; }
Node make_folder(std::string name, std::vector<Node> children) { return {std::move(name), true, 0, {}, std::move(children)}; }

constexpr uint32_t kDolAt = 0x2600, kFstAt = 0x3000, kManyAt = 0x10000, kMany = 80, kManySize = 33;

Node tree() {
    std::vector<Node> many;
    for (unsigned i = 0; i < kMany; ++i)  // more than the folder reader keeps open; each touching the next
        many.push_back(make_file("f" + std::to_string(i) + ".bin", kManyAt + i * kManySize, pattern(kManySize, 100 + i)));
    return make_folder("", {
        make_file("a.bin", 0x4000, pattern(100, 1)),
        make_file("empty.bin", 0x4064, {}),              // zero bytes, at the offset of the next
        make_file("b.bin", 0x4064, pattern(5000, 2)),    // touches a.bin
        make_folder("Course", {
            make_file("Luigi.arc", 0x6000, pattern(0x3000, 3)),  // after a gap
            make_folder("Deep", {make_file("zero.dat", 0xA000, Bytes(0x5000))}),  // all zero: whole CISO blocks absent
            make_folder("Empty", {}),
        }),
        make_folder("many", std::move(many)),
        make_file("z_last.txt", 0x11000, pattern(7, 4)),
    });
}

void flatten(const Node& node, uint32_t parent, Bytes& entries, Bytes& names) {
    const size_t at = entries.size();
    const uint32_t index = static_cast<uint32_t>(at / 12);
    entries.resize(at + 12);
    put32(entries, at, static_cast<uint32_t>(names.size()) | (node.directory ? 1u << 24 : 0));
    names.insert(names.end(), node.name.begin(), node.name.end());
    names.push_back(0);
    if (!node.directory) {
        put32(entries, at + 4, node.offset);
        put32(entries, at + 8, static_cast<uint32_t>(node.data.size()));
        return;
    }
    put32(entries, at + 4, parent);
    for (const Node& child : node.children) flatten(child, index, entries, names);
    put32(entries, at + 8, static_cast<uint32_t>(entries.size() / 12));
}

void place(const Node& node, Bytes& image) {
    if (node.directory) {
        for (const Node& child : node.children) place(child, image);
    } else if (!node.data.empty()) {
        if (image.size() < node.offset + node.data.size()) image.resize(node.offset + node.data.size());
        std::ranges::copy(node.data, image.begin() + node.offset);
    }
}

// The whole disc as a plain image, cut after its last file.
Bytes build(const Node& root) {
    Bytes image(0x4000);
    put(image, 0, "GTSE01");
    image[6] = 1;  // disc number
    image[7] = 2;  // revision
    put32(image, 0x1C, kMagic);
    put(image, 0x20, "Synthetic \"Disc\"");
    std::ranges::copy(pattern(kBi2Size, 9), image.begin() + kBi2Offset);
    // Apploader: 0x20 of header, 0x40 of code, 0x20 of trailer.
    put(image, kApploaderOffset, "2026/11/25");
    put32(image, kApploaderOffset + 0x14, 0x40);
    put32(image, kApploaderOffset + 0x18, 0x20);
    std::ranges::copy(pattern(0x60, 7), image.begin() + kApploaderOffset + 0x20);
    // DOL: text0 and data0, the entry point at the start of the text.
    put32(image, kDolAt + 0x00, 0x100), put32(image, kDolAt + 0x48, 0x80003100), put32(image, kDolAt + 0x90, 0x20);
    put32(image, kDolAt + 0x1C, 0x120), put32(image, kDolAt + 0x64, 0x80004000), put32(image, kDolAt + 0xAC, 0x10);
    put32(image, kDolAt + 0xE0, 0x80003100);
    std::ranges::copy(pattern(0x30, 5), image.begin() + kDolAt + 0x100);

    Bytes fst, names;
    flatten(root, 0, fst, names);
    fst.insert(fst.end(), names.begin(), names.end());
    if (fst.size() > 0x1000) std::println(stderr, "the test's FST outgrew its place"), std::exit(1);
    std::ranges::copy(fst, image.begin() + kFstAt);
    put32(image, 0x420, kDolAt);
    put32(image, 0x424, kFstAt);
    put32(image, 0x428, static_cast<uint32_t>(fst.size()));
    put32(image, 0x42C, static_cast<uint32_t>(fst.size()));
    place(root, image);
    return image;
}

constexpr uint32_t kBlock = 0x1000;  // far smaller than any real CISO's, so a small disc has holes

// A CISO of the image: blocks that are all zero are left out. Returns how many were.
unsigned write_ciso(const fs::path& path, const Bytes& image, uint32_t block_size = kBlock) {
    Bytes out(0x8000);
    put(out, 0, "CISO");
    out[4] = static_cast<uint8_t>(block_size), out[5] = static_cast<uint8_t>(block_size >> 8);
    out[6] = static_cast<uint8_t>(block_size >> 16), out[7] = static_cast<uint8_t>(block_size >> 24);
    unsigned absent = 0;
    for (size_t block = 0; block * block_size < image.size(); ++block) {
        Bytes bytes(block_size);
        const size_t from = block * block_size, n = std::min<size_t>(block_size, image.size() - from);
        std::copy_n(image.begin() + static_cast<std::ptrdiff_t>(from), n, bytes.begin());
        if (block && std::ranges::all_of(bytes, [](uint8_t b) { return b == 0; })) {
            ++absent;
            continue;
        }
        out[8 + block] = 1;
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
    write(path, out);
    return absent;
}

void write_files(const fs::path& dir, const Node& node) {
    for (const Node& child : node.children) {
        if (child.directory) {
            fs::create_directory(dir / child.name);
            write_files(dir / child.name, child);
        } else {
            write(dir / child.name, child.data);
        }
    }
}

void write_folder(const fs::path& dir, const Bytes& image, const Node& root) {
    fs::remove_all(dir);
    fs::create_directories(dir / "sys");
    fs::create_directories(dir / "files");
    const std::span<const uint8_t> all(image);
    write(dir / "sys" / "boot.bin", all.subspan(0, kBootSize));
    write(dir / "sys" / "bi2.bin", all.subspan(kBi2Offset, kBi2Size));
    write(dir / "sys" / "apploader.img", all.subspan(kApploaderOffset, 0x80));
    write(dir / "sys" / "main.dol", all.subspan(kDolAt, 0x130));
    write(dir / "sys" / "fst.bin", all.subspan(kFstAt, get32(image, 0x428)));
    write_files(dir / "files", root);
}

// Every file and folder under dir, by its path from there.
std::map<std::string, Bytes> contents(const fs::path& dir) {
    std::map<std::string, Bytes> found;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(dir)) {
        const std::string key = entry.path().lexically_relative(dir).generic_string();
        if (entry.is_directory()) {
            found[key + "/"];
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        found[key] = Bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    return found;
}

std::string text(const fs::path& path) {
    const std::u8string u = path.u8string();
    return {u.begin(), u.end()};
}

// ---------------------------------------------------------------- the three forms agree

Bytes expected(const Bytes& image, uint64_t offset, size_t n) {
    Bytes out(n);
    for (size_t i = 0; i < n; ++i)
        if (offset + i < image.size()) out[i] = image[static_cast<size_t>(offset + i)];
    return out;
}

bool reads(const Disc& disc, const Bytes& image, uint64_t offset, size_t n) {
    Bytes got(n, 0xEE);
    const auto r = disc.read(offset, got);
    if (!r) {
        std::println(stderr, "read of {} at {:#x}: {}", n, offset, r.error());
        return false;
    }
    return got == expected(image, offset, n);
}

void check_same(const Disc& disc, const Disc& reference, const Bytes& image) {
    const Header& h = disc.header();
    CHECK(h.game_id == "GTSE01" && h.maker == "01" && h.disc_number == 1 && h.revision == 2);
    CHECK(h.magic == kMagic && h.title == "Synthetic \"Disc\"" && h.apploader_date == "2026/11/25");
    CHECK(h.dol_offset == kDolAt && h.fst_offset == kFstAt && h.fst_size == get32(image, 0x428));
    CHECK(disc.size() == kDiscSize);
    CHECK(std::ranges::equal(disc.boot_bin(), std::span(image).first(kBootSize)));
    CHECK(std::ranges::equal(disc.bi2_bin(), std::span(image).subspan(kBi2Offset, kBi2Size)));
    CHECK(std::ranges::equal(disc.apploader(), std::span(image).subspan(kApploaderOffset, 0x80)));
    CHECK(std::ranges::equal(disc.fst(), std::span(image).subspan(kFstAt, h.fst_size)));
    CHECK(disc.dol_range().offset == kDolAt && disc.dol_range().size == 0x130);
    CHECK(disc.apploader_range().offset == kApploaderOffset && disc.fst_range().size == h.fst_size);
    const auto dol = disc.dol();
    CHECK(dol && std::ranges::equal(*dol, std::span(image).subspan(kDolAt, 0x130)));

    CHECK(disc.file_count() == 6 + kMany && disc.file_bytes() == 100 + 5000 + 0x3000 + 0x5000 + kMany * kManySize + 7);
    CHECK(disc.entries().size() == reference.entries().size());
    for (size_t i = 0; i < disc.entries().size() && i < reference.entries().size(); ++i) {
        const Entry& a = disc.entries()[i];
        const Entry& b = reference.entries()[i];
        CHECK(a.directory == b.directory && a.name == b.name && a.path == b.path && a.parent == b.parent &&
              a.offset == b.offset && a.size == b.size && a.end == b.end);
    }

    // Paths: as written, in the other case, with a slash in front; directories; absent ones.
    const Entry* luigi = disc.find("Course/Luigi.arc");
    CHECK(luigi && !luigi->directory && luigi->offset == 0x6000 && luigi->size == 0x3000 && luigi->name == "Luigi.arc");
    CHECK(disc.find("/course/LUIGI.ARC") == luigi);
    const Entry* course = disc.find("Course");
    CHECK(course && course->directory && luigi && &disc.entries()[luigi->parent] == course);
    CHECK(disc.find("") == &disc.entries()[0] && disc.find("/") == &disc.entries()[0]);
    const Entry* empty_dir = disc.find("Course/Empty");
    CHECK(empty_dir && empty_dir->directory && empty_dir->end == static_cast<uint32_t>(empty_dir - disc.entries().data()) + 1);
    const Entry* zero = disc.find("Course/Deep/zero.dat");
    CHECK(zero && zero->path == "Course/Deep/zero.dat" && disc.entries()[zero->parent].path == "Course/Deep");
    const Entry* empty = disc.find("empty.bin");
    CHECK(empty && empty->size == 0 && empty->offset == 0x4064);
    CHECK(!disc.find("Course/Luigi") && !disc.find("Luigi.arc") && !disc.find("Course/") && !disc.find("nothing"));

    // By offset: within a file, across two that touch, into and out of gaps, absent blocks, the system areas.
    CHECK(reads(disc, image, 0, 0x4000));
    CHECK(reads(disc, image, 0x4000, 100));
    CHECK(reads(disc, image, 0x4060, 8));      // a.bin into b.bin
    CHECK(reads(disc, image, 0x3FF0, 0x2100)); // the FST's tail, a gap, a.bin, b.bin, a gap, Luigi.arc
    CHECK(reads(disc, image, 0x53E0, 0x40));   // b.bin's end into the gap
    CHECK(reads(disc, image, 0x5800, 0x100));  // only gap
    CHECK(reads(disc, image, 0x8FF0, 0x6100)); // Luigi.arc, zero.dat (absent in the CISO), the gap after
    CHECK(reads(disc, image, kManyAt - 5, kMany * kManySize + 10));  // 80 files in one read
    CHECK(reads(disc, image, 0x10FFE, 0x20));  // the last file and past the image's end
    CHECK(reads(disc, image, 0x11007, 0x1000));
    CHECK(reads(disc, image, 0, 0x12000));
    CHECK(reads(disc, image, 0x4000, 0));
    // The end of the disc: up to it reads (as zeros), across it does not.
    CHECK(reads(disc, image, kDiscSize - 16, 16));
    CHECK(reads(disc, image, kDiscSize, 0));
    uint8_t few[17];
    const auto across = disc.read(kDiscSize - 16, few);
    CHECK(!across && across.error().contains("past the end of the disc") && across.error().contains(text(disc.path())));
    CHECK(!disc.read(kDiscSize + 1, std::span<uint8_t>(few, size_t{0})) && !disc.read(~uint64_t{0}, few));

    // Within a file.
    Bytes part(0x100);
    CHECK(luigi && disc.read_file(*luigi, 0x2F00, part) && part == expected(image, 0x6000 + 0x2F00, 0x100));
    const auto beyond = luigi ? disc.read_file(*luigi, 0x2F01, part) : Result<void>{};
    CHECK(!beyond && beyond.error().contains("Course/Luigi.arc"));
    CHECK(course && !disc.read_file(*course, 0, std::span(part).first(0)));
    CHECK(empty && disc.read_file(*empty, 0, std::span(part).first(0)));

    // From several threads at once.
    std::vector<std::thread> threads;
    std::vector<int> wrong(4);
    for (unsigned t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            std::minstd_rand random(t + 1);
            for (int i = 0; i < 400; ++i) {
                const uint64_t offset = random() % 0x12000;
                const size_t n = random() % 0x900;
                wrong[t] += !reads(disc, image, offset, n);
            }
        });
    for (std::thread& thread : threads) thread.join();
    CHECK(wrong == std::vector<int>(4));

    CHECK(verify(disc).empty());
}

// ---------------------------------------------------------------- malformed discs

void refused(const fs::path& path, std::string_view why, int line) {
    const auto disc = Disc::open(path);
    if (disc) {
        std::println(stderr, "{}:{}: opened, though it should be refused ({})", __FILE__, line, why);
        ++failures;
    } else if (!disc.error().contains(why) || !disc.error().contains(text(path.filename()))) {
        std::println(stderr, "{}:{}: refused with \"{}\": expected the file's name and \"{}\"", __FILE__, line, disc.error(), why);
        ++failures;
    }
}
#define REFUSED(path, why) refused(path, why, __LINE__)

uint32_t index_of(const Disc& disc, std::string_view path) {
    return static_cast<uint32_t>(disc.find(path) - disc.entries().data());
}

void test_malformed(const fs::path& dir, const Bytes& good, const Node& root, const Disc& reference) {
    const fs::path iso = dir / "bad disc.iso";
    const auto with = [&](auto&& change) {
        Bytes image = good;
        change(image);
        write(iso, image);
    };
    const uint32_t count = static_cast<uint32_t>(reference.entries().size()), fst_size = get32(good, 0x428);
    const auto entry = [&](std::string_view path) { return kFstAt + 12 * index_of(reference, path); };

    // Not a disc, or not one read here.
    REFUSED(dir / "no such.iso", "no such file");
    with([](Bytes& d) { d[0x1C] ^= 0xFF; });
    REFUSED(iso, "magic at 0x1C");
    with([](Bytes& d) { put32(d, 0x18, 0x5D1C9EA3), put32(d, 0x1C, 0); });
    REFUSED(iso, "Wii disc");
    with([](Bytes& d) { put(d, 0x200, "NKIT v02"); });
    REFUSED(iso, "NKit");
    with([](Bytes& d) { d.resize(100); });
    REFUSED(iso, "too short");
    with([](Bytes& d) { d.clear(); });
    REFUSED(iso, "too short");
    with([](Bytes& d) { put(d, 0, "\x01\xC0\x0B\xB1"); });
    REFUSED(iso, "GCZ");
    with([](Bytes& d) { put(d, 0, "RVZ\x01"); });
    REFUSED(iso, "RVZ");
    with([](Bytes& d) { put(d, 0, "WIA\x01"); });
    REFUSED(iso, "WIA");
    with([](Bytes& d) { put(d, 0, "WBFS"); });
    REFUSED(iso, "WBFS");

    // The system areas.
    with([](Bytes& d) { d.resize(0x8000); });
    REFUSED(iso, "cut short");
    with([](Bytes& d) { put32(d, kApploaderOffset + 0x14, 0xFFFFFFFF); });
    REFUSED(iso, "apploader");
    with([](Bytes& d) { put32(d, kApploaderOffset + 0x14, 0x100000); });
    REFUSED(iso, "the apploader (at 0x2440");
    with([](Bytes& d) { put32(d, 0x420, 0x7FFFFFF0); });
    REFUSED(iso, "the DOL's header");
    with([](Bytes& d) { put32(d, kDolAt + 0x90, 0), put32(d, kDolAt + 0xAC, 0); });
    REFUSED(iso, "no sections");
    with([](Bytes& d) { put32(d, kDolAt + 0x90, 0x100000); });
    REFUSED(iso, "the DOL (at 0x2600");

    // The file system table.
    with([](Bytes& d) { put32(d, 0x424, 0x7FFFFFF0); });
    REFUSED(iso, "the file system table (at 0x7FFFFFF0");
    with([](Bytes& d) { put32(d, 0x428, 0xF0000000); });
    REFUSED(iso, "lies outside the image");
    with([](Bytes& d) { put32(d, 0x428, 4); });
    REFUSED(iso, "shorter than its root entry");
    with([](Bytes& d) { d[kFstAt] = 0; });
    REFUSED(iso, "root entry is not a directory");
    with([](Bytes& d) { put32(d, kFstAt + 8, 0x10000); });
    REFUSED(iso, "cannot hold them");
    with([](Bytes& d) { put32(d, kFstAt + 8, 0); });
    REFUSED(iso, "cannot hold them");
    with([](Bytes& d) { d[kFstAt + 12] = 2; });
    REFUSED(iso, "neither file nor directory");
    with([](Bytes& d) { put32(d, kFstAt + 12, 0x00FFFFFF); });
    REFUSED(iso, "its name is at 0xFFFFFF");
    with([&](Bytes& d) { put32(d, 0x428, fst_size - 1); });  // the last name loses its terminator
    REFUSED(iso, "not terminated");
    with([&](Bytes& d) { put32(d, kFstAt + 12, fst_size - 12 * count - 1); });  // the last name's terminator
    REFUSED(iso, "empty name");
    // Directories: an end at itself (a walk would never leave), before itself, past its parent's, past the table.
    const uint32_t course = index_of(reference, "Course"), deep = index_of(reference, "Course/Deep");
    with([&](Bytes& d) { put32(d, entry("Course") + 8, course); });
    REFUSED(iso, "must end after itself");
    with([&](Bytes& d) { put32(d, entry("Course") + 8, 1); });
    REFUSED(iso, "must end after itself");
    with([&](Bytes& d) { put32(d, entry("Course/Deep") + 8, reference.entries()[course].end + 1); });
    REFUSED(iso, "where its parent does");
    with([&](Bytes& d) { put32(d, entry("many") + 8, count + 5); });
    REFUSED(iso, "where its parent does");
    with([&](Bytes& d) { put32(d, entry("Course/Deep") + 4, deep); });  // its own parent
    REFUSED(iso, "as its parent");
    with([&](Bytes& d) { put32(d, entry("Course") + 4, 3); });
    REFUSED(iso, "as its parent");
    // Files outside the image.
    with([&](Bytes& d) { put32(d, entry("z_last.txt") + 8, 0x100000); });
    REFUSED(iso, "file z_last.txt");
    with([&](Bytes& d) { put32(d, entry("a.bin") + 4, 0xFFFFFFF0); });
    REFUSED(iso, "file a.bin");

    // Open, but verify() objects: files sharing bytes, the DOL's entry point and addresses, a name twice.
    const auto problems = [&](auto&& change) {
        with(change);
        const auto disc = Disc::open(iso);
        CHECK(disc);
        std::string all;
        if (disc)
            for (const std::string& problem : verify(*disc)) all += problem + "\n";
        return all;
    };
    CHECK(problems([&](Bytes& d) { put32(d, entry("b.bin") + 4, 0x4000); }).contains("file a.bin (0x4000 to 0x4064) and file b.bin"));
    CHECK(problems([&](Bytes& d) { put32(d, entry("a.bin") + 4, 0x3000); }).contains("the file system table (0x3000"));
    CHECK(problems([&](Bytes& d) { put32(d, entry("a.bin") + 4, 0x2610); }).contains("main.dol (0x2600 to 0x2730) and file a.bin"));
    CHECK(problems([](Bytes& d) { put32(d, kDolAt + 0xE0, 0x80004000); }).contains("entry point 0x80004000"));
    CHECK(problems([](Bytes& d) { put32(d, kDolAt + 0x48, 0x81800000); }).contains("text0 loads at 0x81800000"));
    CHECK(problems([](Bytes& d) { put32(d, kDolAt + 0x1C, 0x110); }).contains("overlap in the file"));
    CHECK(problems([](Bytes& d) { put32(d, kDolAt + 0x00, 0x80); }).contains("inside the header"));
    CHECK(problems([](Bytes& d) {
        put32(d, kDolAt + 0x04, 0x108);
        put32(d, kDolAt + 0x94, 4);
        put32(d, kDolAt + 0x1C, 0x110);
    }).contains("main.dol's text0 (0x100 to 0x120) and main.dol's data0"));
    with([](Bytes& d) {
        put32(d, kDolAt, 0xE0);
        put32(d, kDolAt + 0x1C, 0xF0);
    });
    REFUSED(iso, "no sections beyond its header");
    CHECK(problems([](Bytes& d) { put32(d, 0x42C, 16); }).contains("more than the maximum"));
    CHECK(problems([&](Bytes& d) { d[kFstAt + 12 * count + (get32(d, entry("b.bin")) & 0xFFFFFF)] = 'A'; }).contains("two entries are named"));
    {
        const auto disc = Disc::open(iso);
        const auto output = dir / "case collision";
        CHECK(disc);
        if (disc) {
            const auto done = extract(*disc, output);
            CHECK(!done && done.error().contains("without regard to case") && !fs::exists(output));
        }
    }
    // A file past a disc's end can only be told in a CISO (a plain image would have to be that long),
    // and one with blocks large enough for its map to reach there.
    {
        Bytes image = good;
        put32(image, entry("z_last.txt") + 4, 0x60000000);
        write_ciso(dir / "far.ciso", image, 0x10000);
        const auto disc = Disc::open(dir / "far.ciso");
        CHECK(disc && disc->size() == 0x60000000u + 7);
        const auto found = disc ? verify(*disc) : std::vector<std::string>{};
        CHECK(found.size() == 1 && found[0].contains("runs past the end of a GameCube disc"));
        uint8_t byte = 1;
        CHECK(disc && disc->read(0x60000000u + 6, std::span<uint8_t>(&byte, 1)) && byte == 0);
        CHECK(disc && reads(*disc, good, 0x3FF0, 0x2100));
    }

    // CISO.
    const fs::path ciso = dir / "bad disc.ciso";
    const auto ciso_with = [&](auto&& change) {
        write_ciso(ciso, good);
        Bytes file;
        {
            std::ifstream in(ciso, std::ios::binary);
            file.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        change(file);
        write(ciso, file);
    };
    ciso_with([](Bytes& d) { d.resize(0x100); });
    REFUSED(ciso, "block map is cut short");
    ciso_with([](Bytes& d) { d[4] = d[5] = 0; });
    REFUSED(ciso, "block size of 0");
    ciso_with([](Bytes& d) { d[8 + 3] = 2; });
    REFUSED(ciso, "block map holds 2 for block 3");
    ciso_with([](Bytes& d) { d.resize(d.size() - 0x800); });
    REFUSED(ciso, "cut short");
    ciso_with([](Bytes& d) { d[8] = 0; });  // the header's block absent: reads as zeros
    REFUSED(ciso, "magic at 0x1C");
    ciso_with([](Bytes& d) { d[0x8000 + 0x1C] ^= 1; });
    REFUSED(ciso, "magic at 0x1C");

    // Folders.
    const fs::path bad = dir / "bad folder";
    const auto folder_with = [&](auto&& change) {
        write_folder(bad, good, root);
        change();
    };
    const auto fst_with = [&](auto&& change) {
        Bytes fst(good.begin() + kFstAt, good.begin() + kFstAt + fst_size);
        change(fst);
        write(bad / "sys" / "fst.bin", fst);
    };
    const auto at = [&](std::string_view path) { return 12 * index_of(reference, path); };
    fs::create_directories(dir / "no disc here");
    REFUSED(dir / "no disc here", "no sys folder");
    {
        const auto mixed = dir / "mixed case folder";
        write_folder(mixed, good, root);
        const auto rename_case = [&](const fs::path& from, const fs::path& to) {
            const auto temporary = mixed / "case rename temporary";
            fs::rename(mixed / from, temporary);
            fs::rename(temporary, mixed / to);
        };
        rename_case("sys", "SYS");
        rename_case("SYS/boot.bin", "SYS/BOOT.BIN");
        rename_case("SYS/main.dol", "SYS/MAIN.DOL");
        rename_case("files", "FILES");
        rename_case("FILES/Course", "FILES/COURSE");
        rename_case("FILES/COURSE/Luigi.arc", "FILES/COURSE/LUIGI.ARC");
        const auto boot = extracted_boot_path(mixed);
        CHECK(boot && boot->filename() == "BOOT.BIN");
        {
            const auto disc = Disc::open(mixed);
            CHECK(disc);
            if (disc) check_same(*disc, reference, good);
        }
        if (!fs::exists(mixed / "FILES/COURSE/luigi.arc")) {
            fs::copy_file(mixed / "FILES/COURSE/LUIGI.ARC", mixed / "FILES/COURSE/luigi.arc");
            REFUSED(mixed, "more than one file or folder matches this name ignoring case");
            fs::copy_file(mixed / "FILES/COURSE/LUIGI.ARC", mixed / "FILES/COURSE/Luigi.arc");
            CHECK(Disc::open(mixed));
        }
        rename_case("FILES", "ROOT");
        const auto rooted = Disc::open(mixed);
        CHECK(rooted);
        if (rooted) check_same(*rooted, reference, good);
    }
    folder_with([&] { fs::remove(bad / "sys" / "boot.bin"); });
    REFUSED(bad, "boot.bin");
    folder_with([&] { write(bad / "sys" / "boot.bin", Bytes(100)); });
    REFUSED(bad, "is 100 bytes, not 1088");
    folder_with([&] { write(bad / "sys" / "bi2.bin", Bytes(100)); });
    REFUSED(bad, "bi2.bin");
    folder_with([&] { write(bad / "sys" / "apploader.img", Bytes(0x10)); });
    REFUSED(bad, "shorter than its header");
    folder_with([&] { write(bad / "sys" / "apploader.img", Bytes(0x30)); });
    REFUSED(bad, "is 48 bytes, not the 32 its header gives it");
    folder_with([&] { write(bad / "sys" / "main.dol", std::span(good).subspan(kDolAt, 0x120)); });
    REFUSED(bad, "its sections end at 304");
    folder_with([&] { write(bad / "sys" / "fst.bin", Bytes(40)); });
    REFUSED(bad, "boot.bin gives the file system table");
    folder_with([&] { fst_with([](Bytes& fst) { fst[0] = 0; }); });
    REFUSED(bad, "root entry is not a directory");
    folder_with([&] { fs::remove(bad / "files" / "Course" / "Luigi.arc"); });
    REFUSED(bad, "Luigi.arc");
    folder_with([&] { write(bad / "files" / "many" / "f7.bin", Bytes(5)); });
    REFUSED(bad, "is 5 bytes, not the 33");
    folder_with([&] { fs::remove_all(bad / "files" / "Course" / "Deep"); });
    REFUSED(bad, "zero.dat");
    folder_with([&] { fs::remove_all(bad / "files"); });
    REFUSED(bad, "no files folder");
    folder_with([&] { fs::remove_all(bad / "files"), write(bad / "files", Bytes(4)); });
    REFUSED(bad, "is a file, not the folder");
    folder_with([&] { fs::remove_all(bad / "files" / "Course" / "Deep"), write(bad / "files" / "Course" / "Deep", Bytes(4)); });
    REFUSED(bad, "lists it as a folder");
    folder_with([&] { fst_with([&](Bytes& fst) { put32(fst, at("b.bin") + 4, 0x4000); }); });
    REFUSED(bad, "overlap on the disc");
    folder_with([&] { fst_with([&](Bytes& fst) { put32(fst, at("a.bin") + 4, 0x100); }); });  // inside boot.bin
    REFUSED(bad, "sys/boot.bin");
    folder_with([&] { fst_with([&](Bytes& fst) { fst[12 * count + (get32(fst, at("a.bin")) & 0xFFFFFF)] = ':'; }); });
    REFUSED(bad, "cannot be a file's name");
    // The same name in an image: read, but not extracted.
    with([&](Bytes& d) { d[kFstAt + 12 * count + (get32(d, entry("a.bin")) & 0xFFFFFF)] = ':'; });
    {
        const auto disc = Disc::open(iso);
        CHECK(disc && disc->find(":.bin"));
        const auto done = disc ? extract(*disc, dir / "never") : Result<void>{};
        CHECK(!done && done.error().contains("cannot be a file's name") && !fs::exists(dir / "never"));
    }
    // Device names have the same restriction as other nonportable names.
    with([&](Bytes& d) {
        const size_t name = kFstAt + 12 * count + (get32(d, entry("a.bin")) & 0xFFFFFF);
        put(d, name, "NuL.x");
    });
    {
        const auto disc = Disc::open(iso);
        const auto output = dir / "device destination";
        CHECK(disc && disc->find("nul.x"));
        if (disc) {
            const auto done = extract(*disc, output);
            CHECK(!done && done.error().contains("cannot be a file's name") && !fs::exists(output));
        }
    }
    // Lazy file opens are rooted at the original directory.
    folder_with([] {});
    {
        const auto original = fs::current_path();
        fs::current_path(dir);
        const auto disc = Disc::open(bad.filename());
        fs::current_path(original);
        CHECK(disc && reads(*disc, good, 0x4000, 100) && reads(*disc, good, kDolAt, 32));
    }
    // Concurrent attempts to use the same empty folder must have one owner.
    {
        const auto output = dir / "parallel extraction";
        fs::create_directory(output);
        bool first = false, second = false;
        std::thread left([&] { first = extract(reference, output).has_value(); });
        std::thread right([&] { second = extract(reference, output).has_value(); });
        left.join();
        right.join();
        CHECK(first != second);
        const auto disc = Disc::open(output);
        CHECK(disc && reads(*disc, good, 0x4000, 100));
    }
    // A file that changes under an open folder is an error when read, not zeros.
    folder_with([] {});
    {
        const auto disc = Disc::open(bad);
        CHECK(disc);
        write(bad / "files" / "a.bin", Bytes(10));
        CHECK(disc && disc->read(0x4001, {}) && disc->read(disc->size(), {}) &&
              !disc->read(disc->size() + 1, {}));
        uint8_t bytes[100];
        const auto r = disc ? disc->read(0x4000, bytes) : Result<void>{};
        CHECK(!r && r.error().contains("a.bin"));
    }
    // A copy that fails partway leaves nothing behind to be taken for a whole one: write_dol's
    // main.dol, extract's new folder, or what it put in the empty folder it was given.
    folder_with([] {});
    {
        const auto disc = Disc::open(bad);
        CHECK(disc);
        write(bad / "sys" / "main.dol", Bytes(0x20));  // changed after it was opened: its reads fail
        const fs::path dol = dir / "partial main.dol";
        const auto written = disc ? write_dol(*disc, dol) : Result<void>{};
        CHECK(!written && written.error().contains("main.dol") && !fs::exists(dol));
        const fs::path fresh = dir / "partial extraction";
        const auto extracted = disc ? extract(*disc, fresh) : Result<void>{};
        CHECK(!extracted && extracted.error().contains("main.dol") && !fs::exists(fresh));
        // Nor the parents it made for a folder given deeper (only those: dir itself stays).
        const fs::path nested = dir / "new parent" / "deeper" / "partial extraction";
        const auto in_nested = disc ? extract(*disc, nested) : Result<void>{};
        CHECK(!in_nested && !fs::exists(dir / "new parent") && fs::is_directory(dir));
        // A main.dol already there is kept when the new copy fails.
        const fs::path kept = dir / "kept main.dol";
        write(kept, Bytes(5, 7));
        const auto over = disc ? write_dol(*disc, kept) : Result<void>{};
        CHECK(!over && fs::file_size(kept) == 5);
        // Nor is the folder's own main.dol written over (it was cut to nothing as the copy began).
        const auto own = disc ? write_dol(*disc, bad / "sys" / "main.dol") : Result<void>{};
        CHECK(!own && own.error().contains("somewhere else") && fs::file_size(bad / "sys" / "main.dol") == 0x20);
        const fs::path given = dir / "given empty folder";
        fs::create_directory(given);
        const auto into = disc ? extract(*disc, given) : Result<void>{};
        CHECK(!into && fs::is_directory(given) && fs::is_empty(given));
    }
    // An image another program holds open for writing (a download manager, a sync client) is read.
    {
        with([](Bytes&) {});
        std::ofstream writer(iso, std::ios::binary | std::ios::app);
        const auto disc = Disc::open(iso);
        if (!disc) std::println(stderr, "held open: {}", disc.error());
        CHECK(writer && disc && reads(*disc, good, 0x4000, 100));
    }
    // main.dol written over the image it comes from is refused, and the image is left whole.
    {
        with([](Bytes&) {});
        const auto disc = Disc::open(iso);
        const auto size = fs::file_size(iso);
        const auto r = disc ? write_dol(*disc, iso) : Result<void>{};
        CHECK(disc && !r && r.error().contains("own image") && fs::file_size(iso) == size && reads(*disc, good, 0x4000, 100));
    }
    // A compressed image of a disc too short for its header says the disc's size, not the file's.
    {
        namespace t = qilin::compressed::testing;
        Bytes tiny(good.begin(), good.begin() + 0x1000);
        const fs::path small = dir / "tiny.gcz";
        write(small, t::write_gcz(tiny, 0x800));
        REFUSED(small, "the disc in this image is 4096 bytes: too short");
    }
}

// A .zip of `files`, stored or deflated (one literal-only block of fixed codes: this test's own writer).
struct Zipped {
    std::string name;
    Bytes data;
    bool deflate = false;
};
uint32_t crc32_of(const Bytes& data) {
    uint32_t c = ~0u;
    for (const uint8_t b : data) {
        c ^= b;
        for (int i = 0; i < 8; ++i) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}
Bytes deflate_literals(const Bytes& data) {
    Bytes out;
    uint32_t bits = 0;
    int count = 0;
    const auto put_bits = [&](uint32_t value, int n) {  // least significant first
        bits |= value << count, count += n;
        for (; count >= 8; count -= 8, bits >>= 8) out.push_back(static_cast<uint8_t>(bits));
    };
    const auto code = [&](uint32_t value, int n) {  // Huffman codes go most significant bit first
        for (int i = n; i-- > 0;) put_bits(value >> i & 1, 1);
    };
    put_bits(1, 1), put_bits(1, 2);
    for (const uint8_t b : data) b < 144 ? code(0x30u + b, 8) : code(0x190u + b - 144, 9);
    code(0, 7);
    if (count) put_bits(0, 8 - count);
    return out;
}
Bytes write_zip(const std::vector<Zipped>& files, uint16_t flags = 0, uint16_t method = 0xFFFF, bool zip64 = false) {
    Bytes out, directory;
    const auto le = [](Bytes& to, uint64_t v, int n) {
        for (int i = 0; i < n; ++i) to.push_back(static_cast<uint8_t>(v >> 8 * i));
    };
    for (const Zipped& f : files) {
        const Bytes packed = f.deflate ? deflate_literals(f.data) : f.data;
        const uint16_t m = method != 0xFFFF ? method : f.deflate ? 8 : 0;
        const size_t at = out.size();
        const auto fields = [&](Bytes& to) {
            le(to, 20, 2), le(to, flags, 2), le(to, m, 2), le(to, 0, 4), le(to, crc32_of(f.data), 4);
            le(to, zip64 ? 0xFFFFFFFFu : packed.size(), 4), le(to, zip64 ? 0xFFFFFFFFu : f.data.size(), 4), le(to, f.name.size(), 2);
        };
        le(out, 0x04034B50, 4), fields(out), le(out, 0, 2);
        out.insert(out.end(), f.name.begin(), f.name.end());
        out.insert(out.end(), packed.begin(), packed.end());
        le(directory, 0x02014B50, 4), le(directory, 20, 2), fields(directory);
        le(directory, zip64 ? 28 : 0, 2), le(directory, 0, 2), le(directory, 0, 2), le(directory, 0, 2), le(directory, 0, 4);
        le(directory, zip64 ? 0xFFFFFFFFu : at, 4);
        directory.insert(directory.end(), f.name.begin(), f.name.end());
        if (zip64) le(directory, 1, 2), le(directory, 24, 2), le(directory, f.data.size(), 8), le(directory, packed.size(), 8), le(directory, at, 8);
    }
    const size_t at = out.size();
    out.insert(out.end(), directory.begin(), directory.end());
    if (zip64) {
        const size_t end64 = out.size();
        le(out, 0x06064B50, 4), le(out, 44, 8), le(out, 45, 2), le(out, 45, 2), le(out, 0, 4), le(out, 0, 4);
        le(out, files.size(), 8), le(out, files.size(), 8), le(out, directory.size(), 8), le(out, at, 8);
        le(out, 0x07064B50, 4), le(out, 0, 4), le(out, end64, 8), le(out, 1, 4);
    }
    le(out, 0x06054B50, 4), le(out, 0, 4), le(out, files.size(), 2), le(out, files.size(), 2);
    le(out, zip64 ? 0xFFFFFFFFu : directory.size(), 4), le(out, zip64 ? 0xFFFFFFFFu : at, 4), le(out, 0, 2);
    return out;
}

// A disc image inside a .zip reads as the image itself; what can't be read that way says why.
void test_zip(const fs::path& dir, const Bytes& image, const Disc& iso) {
    namespace t = qilin::compressed::testing;
    t::Source source;
    source.iso = image;
    const Bytes rvz = t::write_wia(source, {true, t::kZstd, 0x8000});
    const Zipped readme{"README.TXT", pattern(26, 3)}, companion{"__MACOSX/._game.iso", pattern(9, 4)};
    const std::tuple<const char*, Bytes, Format> good[] = {
        {"stored.zip", write_zip({readme, {"a folder/Game.ISO", image}}), Format::iso},
        {"deflated.zip", write_zip({companion, {"Game.iso", image, true}, readme}), Format::iso},
        {"rvz.zip", write_zip({{"Game (USA).rvz", rvz, true}, readme}), Format::rvz},
        {"zip64.zip", write_zip({readme, {"Game.rvz", rvz, true}}, 0, 0xFFFF, true), Format::rvz},
    };
    for (const auto& [name, bytes, format] : good) {
        write(dir / name, bytes);
        const auto disc = Disc::open(dir / name);
        if (!disc) std::println(stderr, "cannot open {}: {}", name, disc.error());
        CHECK(disc && disc->format() == format);
        if (disc) check_same(*disc, iso, image);
    }
    // Longer than the decoder's window and its noted states: read backwards, in pieces across them.
    {
        Bytes large = image;
        const Bytes tail = pattern(9u << 20, 11);
        large.insert(large.end(), tail.begin(), tail.end());
        write(dir / "large.zip", write_zip({{"g.iso", large, true}}));
        const auto disc = Disc::open(dir / "large.zip");
        CHECK(disc.has_value());
        for (size_t at = large.size() - 70'000; disc && at > 700'000; at -= 700'000) {
            Bytes part(70'000);
            CHECK(disc->read(at, part) && std::equal(part.begin(), part.end(), large.begin() + static_cast<ptrdiff_t>(at)));
        }
    }
    const auto no = [&](const char* name, const Bytes& bytes, std::string_view why) {
        write(dir / name, bytes);
        const auto disc = Disc::open(dir / name);
        CHECK(!disc && disc.error().contains(why) && disc.error().contains(name));
        if (!disc && !disc.error().contains(why)) std::println(stderr, "{}", disc.error());
    };
    no("none.zip", write_zip({readme}), "no disc image");
    no("empty.zip", write_zip({}), "no disc image");
    no("two.zip", write_zip({{"a.iso", image}, {"b.rvz", rvz}}), "2 disc images");
    no("locked.zip", write_zip({{"a.iso", image}}, 1), "password");
    no("method.zip", write_zip({{"a.iso", image}}, 0, 98), "(98)");
    no("folder.zip", write_zip({{"Game/sys/boot.bin", image}, {"Game/files/big.bin", image}}), "extracted disc");
    Bytes cut = write_zip({{"a.iso", image}});
    cut.resize(cut.size() / 2);
    no("cut.zip", cut, "cut short");
    // A byte changed inside: the disc's header is before it, so the damage shows in a read that covers it (the CRC).
    {
        Bytes hurt = write_zip({{"a.iso", image, true}});
        hurt[hurt.size() - 200] ^= 0x10;
        write(dir / "hurt.zip", hurt);
        const auto disc = Disc::open(dir / "hurt.zip");
        Bytes all(image.size());
        const auto read = disc ? disc->read(0, all) : std::unexpected(disc.error());
        CHECK(!read && read.error().contains("hurt.zip"));
    }
    no("game.7z", Bytes{'7', 'z', 0xBC, 0xAF, 0x27, 0x1C, 0, 4}, "a .7z cut short");
    no("game.rar", Bytes{'R', 'a', 'r', '!', 0x1A, 7, 1, 0}, "RAR");
    no("game.iso.gz", Bytes{0x1F, 0x8B, 8, 0, 0, 0, 0, 0}, "a .gz cut short");
}

// Every way a disc image comes: each gives the plain image's files and main.dol, or says what it is.
void test_containers(const fs::path& parent, const Bytes& image, const Disc& iso, const Node& root) {
    namespace m = qilin::disc::testing;
    namespace t = qilin::compressed::testing;
    const fs::path dir = parent / "containers";
    fs::create_directories(dir);
    const auto opens = [&](const fs::path& path, int line) {
        const auto disc = Disc::open(path);
        if (!disc) std::println(stderr, "{}: cannot open {}", line, disc.error());
        CHECK(disc.has_value());
        if (disc) check_same(*disc, iso, image);
        const auto look = Disc::open(path, {{}, false});  // (as identify does)
        const auto dol = look ? look->dol() : Result<Bytes>(std::unexpected(std::string()));
        CHECK(dol && *dol == *iso.dol());
        return disc.has_value();
    };
    const auto takes = [&](const char* name, const Bytes& bytes, int line) {
        write(dir / name, bytes);
        return opens(dir / name, line);
    };
#define TAKES(name, bytes) CHECK(takes(name, bytes, __LINE__))
    const auto unpacked = [] { return unpacked_images().size(); };

    // Longer than a disc's own size is nothing to it; and names that say nothing or something else.
    Bytes longer = image;
    longer.resize(image.size() + 5000);
    TAKES("longer.iso", longer);
    TAKES("no ending", image);
    TAKES("picture.JPG", image);
    {
        const fs::path deep = dir / fs::path(u8"R\u00E9gion \u65E5\u672C") / std::string(120, 'x') / std::string(120, 'y');
        fs::create_directories(native_path(deep));
        const fs::path file = deep / fs::path(u8"\u30C7\u30A3\u30B9\u30AF.ISO");
        write(native_path(file), image);
        CHECK(opens(file, __LINE__));
        std::error_code ec;
        fs::remove_all(native_path(dir / fs::path(u8"R\u00E9gion \u65E5\u672C")), ec);
    }

    // Read in place.
    TAKES("disc.iso.gz", m::write_gzip(image, deflate_literals(image)));
    t::Source source;
    source.iso = image;
    const Bytes rvz = t::write_wia(source, {true, t::kZstd, 0x8000});
    TAKES("disc.rvz.gz", m::write_gzip(rvz, deflate_literals(rvz)));
    TAKES("odd name.zip", write_zip({{"Game", image, true}, {"readme.txt", pattern(500, 3)}}));
    CHECK(unpacked() == 0);

    // Unpacked once.
    using m::Coder;
    const Bytes text = pattern(300, 5);
    TAKES("copy.7z", m::write_7z({{"disc.iso", image}}, Coder::copy));
    CHECK(unpacked() == 1);
    {
        const auto count = unpacked_images();
        const auto before = count.empty() ? fs::file_time_type() : fs::last_write_time(count[0].path);
        CHECK(opens(dir / "copy.7z", __LINE__) && unpacked() == 1 && !count.empty() && fs::last_write_time(count[0].path) == before);
    }
    TAKES("lzma.7z", m::write_7z({{"readme.txt", text}, {"a/DISC.ISO", image}, {"b.txt", text}}, Coder::lzma, true));
    TAKES("lzma2.7z", m::write_7z({{"disc.rvz", rvz}, {"b.txt", text}}, Coder::lzma2, true));
    TAKES("bzip2.7z", m::write_7z({{"disc", image}}, Coder::bzip2));
    TAKES("zstd.7z", m::write_7z({{"disc.gcm", image}}, Coder::zstd));
    TAKES("disc.iso.xz", m::write_xz(image));
    TAKES("disc.iso.bz2", m::pack7(Coder::bzip2, image));
    TAKES("disc.iso.zst", m::pack7(Coder::zstd, image));
    TAKES("inner.7z", m::write_7z({{"disc.iso", image}, {"x", text}}, Coder::lzma2));
    // A .zip's own rarer methods.
    const auto zipped = [&](uint16_t method, const Bytes& body) {
        // (write_zip stores what it is given: the size, CRC-32 and packed size are put right after.)
        Bytes zip = write_zip({{"disc.iso", body}}, 0, method);
        for (const size_t at : {size_t{14}, zip.size() - 22 - 46 - 8 + 16}) {
            const uint32_t crc = crc32_of(image), size = static_cast<uint32_t>(image.size());
            for (size_t i = 0; i < 4; ++i) zip[at + i] = static_cast<uint8_t>(crc >> 8 * i), zip[at + 8 + i] = static_cast<uint8_t>(size >> 8 * i);
        }
        return zip;
    };
    Bytes lzma{9, 20, 5, 0};
    lzma.insert(lzma.end(), std::begin(t::kLzmaProps), std::end(t::kLzmaProps));
    m::add(lzma, t::lzma(image));
    TAKES("deflate64.zip", zipped(9, m::deflate64(image)));
    TAKES("bzip2.zip", zipped(12, m::pack7(Coder::bzip2, image)));
    TAKES("lzma.zip", zipped(14, lzma));
    TAKES("zstd.zip", zipped(93, m::pack7(Coder::zstd, image)));
    TAKES("xz.zip", zipped(95, m::write_xz(image)));
    {   // deflate64's far distances: 50,000 bytes, then the same again.
        const Bytes half = pattern(50'000, 77);
        m::Deflate64 d;
        for (const uint8_t b : half) d.literal(b);
        d.match(50'000, 31, 50'000 - 49'153, 14);
        const Bytes body = d.end();
        auto out = qilin::compressed::unpack_deflate({t::reader(body), 0, body.size()}, true);
        Bytes got(100'001);
        const auto n = out ? (*out)->next(got) : Result<size_t>(size_t{0});
        CHECK(n && *n == 100'000 && std::equal(half.begin(), half.end(), got.begin()) && std::equal(half.begin(), half.end(), got.begin() + 50'000));
    }

    // In parts.
    const auto part = [&](const Bytes& all, size_t from, size_t to) { return Bytes(all.begin() + static_cast<ptrdiff_t>(from), all.begin() + static_cast<ptrdiff_t>(std::min(to, all.size()))); };
    const auto cut = [&](const Bytes& all, const std::vector<std::string>& names) {
        const size_t step = all.size() / names.size() + 1;
        for (size_t i = 0; i < names.size(); ++i) write(dir / names[i], part(all, i * step, (i + 1) * step));
    };
    cut(image, {"cut.iso.001", "cut.iso.002", "cut.iso.003"});
    CHECK(opens(dir / "cut.iso.001", __LINE__) && opens(dir / "cut.iso.003", __LINE__));
    cut(image, {"cut.part1.iso", "cut.part2.iso"});
    CHECK(opens(dir / "cut.part1.iso", __LINE__));
    cut(m::write_7z({{"disc.iso", image}}, Coder::lzma2, true), {"cut.7z.001", "cut.7z.002"});
    CHECK(opens(dir / "cut.7z.002", __LINE__));
    {   // A .zip in parts counts its offsets from the part they are in.
        Bytes zip = write_zip({{"disc.iso", image, true}});
        zip.insert(zip.begin(), {'P', 'K', 7, 8});
        const size_t end = zip.size() - 22, directory = end - 46 - 8, first = zip.size() / 2;
        const auto put16le = [&](size_t at, size_t v) { zip[at] = static_cast<uint8_t>(v), zip[at + 1] = static_cast<uint8_t>(v >> 8); };
        const auto put32le = [&](size_t at, size_t v) { put16le(at, v & 0xFFFF), put16le(at + 2, v >> 16); };
        put32le(directory + 42, 4);  // (its first part's fourth byte)
        put16le(end + 4, 1), put16le(end + 6, 1), put32le(end + 16, directory - first);
        write(dir / "parts.z01", part(zip, 0, first)), write(dir / "parts.zip", part(zip, first, zip.size()));
        CHECK(opens(dir / "parts.zip", __LINE__) && opens(dir / "parts.z01", __LINE__));
    }

    // A disc in a disc's file, and one shrunk by NKit: the same files, elsewhere on the disc.
    const auto same_files = [&](const char* name, const Bytes& bytes) {
        write(dir / name, bytes);
        const auto disc = Disc::open(dir / name);
        if (!disc) std::println(stderr, "cannot open {}", disc.error());
        CHECK(disc && disc->dol() == iso.dol() && disc->file_count() == iso.file_count());
        if (!disc) return false;
        for (const Entry& e : iso.entries()) {
            const Entry* const here = disc->find(e.path);
            Bytes a(e.size), b(e.size);
            CHECK(here && here->directory == e.directory && here->size == e.size && (e.directory || (iso.read_file(e, 0, a) && disc->read_file(*here, 0, b) && a == b)));
        }
        const auto problems = verify(*disc);
        for (const std::string& p : problems) std::println(stderr, "{}: {}", name, p);
        CHECK(problems.empty());
        return true;
    };
    const Bytes nkit = m::write_nkit(image, 0x4000), tgc = m::write_tgc(image, 0x4000);
    CHECK(same_files("disc.tgc", tgc));
    CHECK(same_files("disc.nkit.iso", nkit));
    CHECK(same_files("disc.nkit.gcz", t::write_gcz(nkit, 0x800)));
    CHECK(same_files("nkit.7z", m::write_7z({{"disc.nkit.iso", nkit}}, Coder::lzma)));
    CHECK(m::crc32(nkit) == m::crc32(image));
    if (const auto r = Disc::open(dir / "disc.nkit.iso"); r) {
        CHECK(r->nkit() && !iso.nkit());
        CHECK(extract(*r, dir / "from nkit") && contents(dir / "from nkit" / "files") == contents(parent / "folder" / "files") && Disc::open(dir / "from nkit"));
    }
    (void)root;

    // verify's words for them.
    const auto checked = [&](const char* name, std::string_view what, bool whole = true) {
        const auto r = check_image(dir / name);
        std::string said = r ? "" : r.error();
        if (r)
            for (const auto* list : {&r->problems, &r->checked, &r->unproved})
                for (const std::string& line : *list) said += line + "\n";
        CHECK(r && r->problems.empty() == whole && said.contains(what));
        if (!r || r->problems.empty() != whole || !said.contains(what)) std::println(stderr, "{}: {}", name, said);
    };
    checked("lzma.7z", "the .7z's checksum of the image matched");
    checked("disc.iso.gz", "the .gz's CRC-32 of the image matches");
    checked("cut.iso.001", "the image's 3 parts are there");
    checked("disc.nkit.iso", "is the one NKit gave it");
    Bytes hurt = nkit;
    hurt.back() ^= 1;
    write(dir / "hurt.nkit.iso", hurt);
    checked("hurt.nkit.iso", "isn't as NKit made it", false);

    // What can't be read, by name; and nothing of it stays in the cache.
    const size_t kept = unpacked();
    const auto no = [&](const char* name, const Bytes& bytes, std::string_view why) {
        write(dir / name, bytes);
        const auto disc = Disc::open(dir / name);
        CHECK(!disc && disc.error().contains(why) && disc.error().contains(name));
        if (disc) std::println(stderr, "{} opened", name);
        else if (!disc.error().contains(why)) std::println(stderr, "{}", disc.error());
    };
    const auto text_file = [](std::string_view s) { return Bytes(s.begin(), s.end()); };
    no("two.7z", m::write_7z({{"a.iso", image}, {"b.iso", image}}, Coder::copy), "2 disc images");
    no("none.7z", m::write_7z({{"a.txt", text}}, Coder::copy), "a .7z with no disc image");
    no("locked.7z", m::write_7z({{"a.iso", image}}, Coder::aes), "password");
    hurt = m::write_7z({{"a.iso", image}}, Coder::lzma2);
    hurt[hurt.size() / 2] ^= 0x40;
    no("hurt.7z", hurt, "can't be unpacked");
    hurt = m::write_7z({{"a.iso", image}}, Coder::copy);
    hurt[4000] ^= 0x40;
    no("hurt copy.7z", hurt, "CRC-32");
    hurt = m::write_xz(image);
    hurt.resize(hurt.size() - 40);
    no("cut.xz", hurt, "cut short");
    no("deep.gz", [&] {
        Bytes b = image;
        for (int i = 0; i < 5; ++i) b = m::write_gzip(b, deflate_literals(b));
        return b;
    }(), "archives inside archives");
    write(dir / "lost.iso.002", part(image, 0x100, 0x5000));
    CHECK(!Disc::open(dir / "lost.iso.002") && Disc::open(dir / "lost.iso.002").error().contains("lost.iso.001 isn't beside it"));
    // The next part missing, not the first: that, not a damaged image.
    const auto missing = [&](const char* first, const Bytes& bytes, const char* next) {
        write(dir / first, bytes);
        const auto disc = Disc::open(dir / first);
        CHECK(!disc && disc.error().contains(std::string(next) + " isn't beside it") && !disc.error().contains("cut short"));
        if (!disc && !disc.error().contains(next)) std::println(stderr, "{}", disc.error());
    };
    missing("first.iso.001", part(image, 0, 0x5000), "first.iso.002");
    missing("first.part1.iso", part(image, 0, 0x5000), "first.part2.iso");
    missing("first.gcz.001", part(t::write_gcz(image, 0x800), 0, 0x3000), "first.gcz.002");
    const Bytes packed = m::write_7z({{"a.iso", image}}, Coder::copy);
    missing("first.7z.001", part(packed, 0, 0x5000), "first.7z.002");
    write(dir / "third.iso.002", part(image, 0x5000, 0x5000));
    missing("third.iso.001", part(image, 0, 0x5000), "third.iso.003");
    // Another file cut short, and a whole image whose name ends in a number.
    write(dir / "cut.iso", part(image, 0, 0x5000));
    CHECK(!Disc::open(dir / "cut.iso") && Disc::open(dir / "cut.iso").error().contains("cut short"));
    write(dir / "whole.iso.001", image);
    CHECK(opens(dir / "whole.iso.001", __LINE__));
    write(dir / "alone.z01", part(image, 0x100, 0x5000));
    CHECK(!Disc::open(dir / "alone.z01") && Disc::open(dir / "alone.z01").error().contains("alone.zip"));
    // Two whole discs called part 1 and 2 aren't joined.
    write(dir / "both.part1.iso", image), write(dir / "both.part2.iso", image);
    CHECK(opens(dir / "both.part2.iso", __LINE__));
    no("game.cue", text_file("FILE \"game.bin\" BINARY\r\n  TRACK 01 MODE1/2352\r\n"), "a CUE sheet");
    no("game.gdi", text_file("3\n1 0 4 2352 track01.bin 0\n2 450 0 2352 track02.raw 0\n"), "a GDI sheet");
    no("page.iso", text_file("\n<!DOCTYPE html><html>"), "a web page");
    no("game.dol", *iso.dol(), "a program alone");
    Bytes b(0x400);
    put(b, 0, "\x7F" "ELF");
    no("game.elf", b, "a program alone");
    b.assign(0x400, 0), put(b, 257, "ustar");
    no("game.tar", b, "a tar archive");
    b.assign(0x400, 0), put(b, 0, "WII\1DISC");
    no("game.wdf", b, "a WDF image");
    b.assign(0x400, 0), put(b, 0, "CISO"), b[4] = 0x18;
    no("game.cso", b, "a CSO image");
    b.assign(0x400, 0), std::fill_n(b.begin() + 1, 10, uint8_t{0xFF});
    no("track01.bin", b, "a track of a CD or GD-ROM");
    b.assign(0x400, 0), put(b, 0, "MComprHD"), b[15] = 5;
    no("dvd.chd", b, "extractraw");
    b[55] = 0x80, put(b, 0x80, "CHGD");
    no("arcade.chd", b, "has no key");
    hurt = tgc, put32(hurt, 0x34, 0x7FFFFFFF);
    no("hurt.tgc", hurt, "damaged");
    CHECK(unpacked() == kept);

    // What isn't a disc is told from its front: nothing is unpacked for it, whatever its size.
    Bytes wii = image;
    put32(wii, 0x18, 0x5D1C9EA3), put32(wii, 0x1C, 0);
    no("wii.7z", m::write_7z({{"a.iso", wii}}, Coder::lzma2), "a Wii disc");
    no("wii.iso.zst", m::pack7(Coder::zstd, wii), "a Wii disc");
    no("zeros.bz2", m::pack7(Coder::bzip2, Bytes(200'000)), "isn't a GameCube disc image");
    no("page.7z", m::write_7z({{"a.iso", text_file(std::string("<!doctype html>") + std::string(20'000, ' '))}}, Coder::copy), "a web page");
    // An .xz with zeros after it, as is allowed; and nothing but zeros.
    Bytes padded = m::write_xz(image);
    padded.resize((padded.size() + 3) / 4 * 4 + 2'500'000);
    Bytes unfilled(padded.begin(), padded.begin() + 1000);
    unfilled.resize(3'000'001);
    no("unfilled.xz", unfilled, "cut short");
    CHECK(unpacked() == kept);
    {
        const auto r = qilin::compressed::open_xz(t::reader(padded), 0, padded.size());
        CHECK(r && r->size == image.size());
    }
    // Parts of two sets: .002 is of another length.
    cut(image, {"mixed.iso.001", "mixed.iso.002", "mixed.iso.003"});
    write(dir / "mixed.iso.002", part(image, 0x1000, 0x1800));
    CHECK(!Disc::open(dir / "mixed.iso.001") && Disc::open(dir / "mixed.iso.001").error().contains("mixed.iso.002 is 2048 bytes"));
    {   // An archive without a checksum, changed between its ends: not the one unpacked before.
        Bytes one = image;
        one.resize(image.size() + 400'000);
        const auto raw = [&](uint8_t mark) {
            one[image.size() + 100'000] = mark;
            Bytes b = m::pack7(Coder::zstd, one);
            b[4] &= 0xFB;  // (no checksum)
            return b;
        };
        const auto marked = [&] {
            const auto c = open_container(dir / "same.zst");
            uint8_t b = 0;
            return c && c->file->read_at(image.size() + 100'000, std::span(&b, 1)) ? b : uint8_t{0};
        };
        write(dir / "same.zst", raw(1));
        const auto date = fs::last_write_time(dir / "same.zst");
        CHECK(marked() == 1);
        write(dir / "same.zst", raw(2));
        fs::last_write_time(dir / "same.zst", date + std::chrono::seconds(5));
        CHECK(marked() == 2);
    }
    {   // The cache's folder may hold other files; what an unpacking left goes with the next one.
        const fs::path left = unpacked_folder() / "a-0123456789abcdef.image.999999999-1.partial", other = unpacked_folder() / "my own.image";
        write(left, text), write(other, text);
        const auto listed = unpacked_images();
        CHECK(std::ranges::none_of(listed, [&](const UnpackedImage& u) { return u.path == other; }));
        CHECK(std::ranges::any_of(listed, [&](const UnpackedImage& u) { return u.path == left; }));
        TAKES("next.7z", m::write_7z({{"next.iso", image}}, Coder::copy));
        CHECK(!fs::exists(left) && fs::exists(other));
    }

    // Into a file of one's own; and an image that needs none.
    CHECK(unpack_container(dir / "lzma.7z", dir / "out.iso", {}) == true && fs::file_size(dir / "out.iso") == image.size());
    CHECK(!unpack_container(dir / "lzma.7z", dir / "out.iso", {}));
    CHECK(unpack_container(dir / "longer.iso", dir / "none.iso", {}) == false && !fs::exists(dir / "none.iso"));
#undef TAKES
}

}  // namespace

// The whole-image check: a byte changed, or an end missing, in each kind of image that can show it.
void test_image_check(const fs::path& dir, const Bytes& disc) {
    namespace t = qilin::compressed::testing;
    const auto hex_of = [](std::string_view text) {
        std::string out;
        for (const uint8_t b : sha1(std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size()))) out += std::format("{:02x}", b);
        return out;
    };
    CHECK(hex_of("") == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    CHECK(hex_of("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK(hex_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "84983e441c3bd26ebaae4aa1f95129e5e54670f1");

    // `why` empty: nothing is wrong.
    const auto expect = [&](const char* name, const Bytes& bytes, std::string_view why) {
        write(dir / name, bytes);
        uint64_t last = 0, all = 0;
        const auto r = check_image(dir / name, [&](uint64_t done, uint64_t total) { CHECK(done >= last); last = done; all = total; });
        std::string problems = r ? "" : r.error();
        if (r)
            for (const std::string& p : r->problems) problems += p + "\n";
        const bool right = why.empty() ? r && r->problems.empty() && last == all && !r->checked.empty() : problems.contains(why);
        CHECK(right);
        if (!right) std::println(stderr, "{}: {}", name, problems);
    };
    // The writers leave the hashes, checksums and file size empty: filled in here.
    const auto seal = [](Bytes image) {
        const auto put_hash = [&](size_t at, size_t from, size_t size) {
            const auto h = sha1(std::span(image).subspan(from, size));
            std::ranges::copy(h, image.begin() + static_cast<ptrdiff_t>(at));
        };
        put_hash(0x10, 0x48, get32(image, 0xC));
        put32(image, 0x2C, 0), put32(image, 0x30, static_cast<uint32_t>(image.size()));
        put_hash(0x34, 0, 0x34);
        return image;
    };
    t::Source source;
    source.iso = disc;
    const Bytes rvz = seal(t::write_wia(source, {true, t::kZstd, 0x8000}));
    expect("whole.rvz", rvz, "");
    expect("whole.wia", seal(t::write_wia(source, {false, t::kLzma, 0x200000})), "");
    // WIA's purge: a byte changed inside a chunk still unpacks, and only the chunk's SHA-1 shows it.
    t::purge_hash = sha1;
    Bytes purged = seal(t::write_wia(source, {false, t::kPurge, 0x200000}));
    t::purge_hash = nullptr;
    expect("whole-purge.wia", purged, "");
    size_t tail = disc.size() - 16;  // the last 16 bytes of the disc with no zero among them: in a segment as they are
    while (tail && std::count(disc.begin() + static_cast<ptrdiff_t>(tail), disc.begin() + static_cast<ptrdiff_t>(tail + 16), uint8_t{0})) --tail;
    const auto place = std::search(purged.begin(), purged.end(), disc.begin() + static_cast<ptrdiff_t>(tail), disc.begin() + static_cast<ptrdiff_t>(tail + 16));
    CHECK(place != purged.end());
    if (place != purged.end()) *place ^= 1;
    expect("hurt-purge.wia", purged, "doesn't match its SHA-1");
    Bytes hurt = rvz;
    hurt[0x48 + 0x20] ^= 1;  // (the disc's title, in the image's own copy of its header)
    expect("header.rvz", hurt, "second header is damaged");
    hurt = rvz;
    hurt.push_back(0);
    expect("longer.rvz", hurt, "longer than it should be");
    // A chunk that no longer unpacks: a Zstandard frame loses its magic number (the last two are the tables).
    hurt = rvz;
    const uint8_t magic[] = {0x28, 0xB5, 0x2F, 0xFD};
    std::vector<size_t> frames;
    for (auto at = hurt.begin(); (at = std::search(at, hurt.end(), std::begin(magic), std::end(magic))) != hurt.end(); ++at)
        frames.push_back(static_cast<size_t>(at - hurt.begin()));
    CHECK(frames.size() >= 3);
    if (frames.size() >= 3) hurt[frames[frames.size() - 3]] ^= 0xFF;
    expect("chunk.rvz", hurt, "can't be read, ");

    // GCZ: one block's stored checksum, then the block.
    Bytes gcz = t::write_gcz(disc, 0x4000);
    const auto le = [&](size_t at, int bytes) {
        uint64_t v = 0;
        for (int i = bytes; i-- > 0;) v = v << 8 | gcz[at + static_cast<size_t>(i)];
        return v;
    };
    const size_t count = static_cast<size_t>(le(28, 4)), data = 32 + count * 12;
    const uint64_t kStored = 1ull << 63;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t pointer = le(32 + 8 * i, 8), start = pointer & ~kStored;
        const uint64_t end = pointer & kStored ? start + std::min<uint64_t>(0x4000, disc.size() - i * 0x4000)
                             : i + 1 < count   ? le(40 + 8 * i, 8) & ~kStored
                                               : le(8, 8);
        uint32_t a = 1, b = 0;
        for (uint64_t p = start; p < end; ++p) a = (a + gcz[data + static_cast<size_t>(p)]) % 65521, b = (b + a) % 65521;
        for (size_t k = 0; k < 4; ++k) gcz[32 + 8 * count + 4 * i + k] = static_cast<uint8_t>((b << 16 | a) >> (8 * k));
    }
    expect("whole.gcz", gcz, "");
    gcz.back() ^= 1;
    expect("hurt.gcz", gcz, "don't match their checksums");

    // An ISO shows only that it ends too soon; in a .zip, any change.
    expect("whole.iso", disc, "");
    expect("short.iso", Bytes(disc.begin(), disc.begin() + static_cast<ptrdiff_t>(disc.size() / 2)), "cut short");
    Bytes zip = write_zip({{"a.iso", disc}});
    expect("whole.zip", zip, "");
    zip[200 + disc.size() / 2] ^= 1;
    expect("hurt-stored.zip", zip, "CRC-32");
    zip = write_zip({{"a.iso", disc, true}});
    zip[zip.size() - 200] ^= 0x10;
    expect("hurt-deflated.zip", zip, "damaged");
}

int main() {
    // A name with a space and letters outside ASCII: paths must survive both. Its own to this run:
    // two letters (676 names) let runs at once, as parallel test runs of the sister projects are,
    // share it and remove each other's files.
    const std::string own = std::to_string(std::random_device{}());
    const fs::path dir = fs::temp_directory_path() / fs::path(u8"qilin disc tést 測 " + std::u8string(own.begin(), own.end()));
    scratch = dir;
    std::atexit(remove_scratch);
    fs::remove_all(dir);
    fs::create_directories(dir);

    const Node root = tree();
    const Bytes image = build(root);
    CHECK(image.size() == 0x11007);
    write(dir / "disc.iso", image);
    CHECK(write_ciso(dir / "disc.ciso", image) >= 5);  // zero.dat's blocks and the gaps
    CHECK(fs::file_size(dir / "disc.ciso") <= 0x8000 + (18 - 5) * kBlock);
    write_folder(dir / "folder", image, root);

#if defined(_WIN32)
    // Create the fixture using native paths, then open it with the ordinary
    // paths a player or installer would pass to the disc reader.
    const fs::path long_root = dir / "long input fixture";
    fs::path deep = long_root;
    while (deep.native().size() <= 280) deep /= L"disc files in a nested folder";
    const fs::path extended = fs::path(L"\\\\?\\" + deep.native());
    fs::create_directories(extended);
    write(extended / "disc.iso", image);
    write_folder(extended / "folder", image, root);
    {
        const auto long_iso = Disc::open(deep / "disc.iso");
        const auto long_folder = Disc::open(deep / "folder");
        CHECK(long_iso && reads(*long_iso, image, 0x4000, 100));
        CHECK(long_folder && reads(*long_folder, image, 0x4000, 100));
    }
    fs::remove_all(fs::path(L"\\\\?\\" + long_root.native()));
#endif

#if !defined(_WIN32)
    // A named pipe in the disc's place is refused at once (its open waited for a writer, forever).
    if (::mkfifo((dir / "pipe.iso").c_str(), 0600) == 0) {
        const auto pipe = Disc::open(dir / "pipe.iso");
        CHECK(!pipe && pipe.error().find("a pipe or a device") != std::string::npos);
        fs::remove(dir / "pipe.iso");
    }
#else
    // The same on Windows: a named pipe given as the disc (\\.\pipe\...) is refused at once by
    // File::open, whose reads would wait for the pipe's writer for ever. Several instances, so
    // each open (Disc::open's look at the path, then File::open) has one to connect to.
    {
        const std::wstring name = L"\\\\.\\pipe\\qilin-disc-test-" + std::to_wstring(GetCurrentProcessId());
        HANDLE servers[4];
        for (HANDLE& server : servers)
            server = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND, PIPE_TYPE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0,
                                      nullptr);
        CHECK(servers[0] != INVALID_HANDLE_VALUE);
        if (servers[0] != INVALID_HANDLE_VALUE) {
            const auto file = File::open(fs::path(name));
            CHECK(!file && file.error().contains("a pipe or a device"));
            CHECK(!Disc::open(fs::path(name)));
        }
        for (const HANDLE server : servers)
            if (server != INVALID_HANDLE_VALUE) CloseHandle(server);
    }
#endif

    {
        auto iso = Disc::open(dir / "disc.iso");
        auto ciso = Disc::open(dir / "disc.ciso");
        auto folder_disc = Disc::open(dir / "folder");
        if (!iso || !ciso || !folder_disc) {
            for (const auto* disc : {&iso, &ciso, &folder_disc})
                if (!*disc) std::println(stderr, "cannot open: {}", disc->error());
            return 1;
        }
        CHECK(iso->format() == Format::iso && ciso->format() == Format::ciso && folder_disc->format() == Format::folder);
        CHECK(name(iso->format()) == "iso" && name(ciso->format()) == "ciso" && name(folder_disc->format()) == "folder");
        CHECK(iso->path() == dir / "disc.iso");
        check_same(*iso, *iso, image);
        check_same(*ciso, *iso, image);
        check_same(*folder_disc, *iso, image);

        // The same disc as GCZ, WIA and RVZ images (written by compressed_disc_test.hpp), read
        // as the others are and extracted to the same folder; the reader's own tests first.
        {
            namespace t = qilin::compressed::testing;
            failures += t::run_compressed_disc_tests();
            t::Source source;
            source.iso = image;
            const std::pair<const char*, Bytes> packed[] = {{"disc.gcz", t::write_gcz(image, 0x4000)},
                                                            {"disc.wia", t::write_wia(source, {false, t::kLzma2, 0x200000})},
                                                            {"disc.rvz", t::write_wia(source, {true, t::kZstd, 0x8000})},
                                                            {"purged.wia", t::write_wia(source, {false, t::kPurge, 0x200000})},
                                                            {"lzma.rvz", t::write_wia(source, {true, t::kLzma, 0x10000})},
                                                            {"bzip2.wia", t::write_wia(source, {false, t::kBzip2, 0x200000})}};
            const Format formats[] = {Format::gcz, Format::wia, Format::rvz, Format::wia, Format::rvz, Format::wia};
            for (size_t k = 0; k < std::size(packed); ++k) {
                write(dir / packed[k].first, packed[k].second);
                const auto disc = Disc::open(dir / packed[k].first);
                if (!disc) {
                    std::println(stderr, "cannot open {}: {}", packed[k].first, disc.error());
                    ++failures;
                    continue;
                }
                CHECK(disc->format() == formats[k]);
                check_same(*disc, *iso, image);
                const fs::path out = dir / (std::string("extracted ") + packed[k].first);
                CHECK(extract(*disc, out) && contents(out) == contents(dir / "folder"));
            }
            CHECK(name(Format::gcz) == "gcz" && name(Format::wia) == "wia" && name(Format::rvz) == "rvz");
            // A GCZ whose last block (the disc ends 0x1007 bytes into it) was compressed whole,
            // padding and all: read as the disc, the padding dropped.
            {
                Bytes padded = image;
                padded.resize((image.size() + 0x3FFF) / 0x4000 * 0x4000, 0);
                Bytes gcz = t::write_gcz(padded, 0x4000);
                for (int i = 0; i < 8; ++i) gcz[16 + i] = static_cast<uint8_t>(uint64_t{image.size()} >> (8 * i));
                write(dir / "padded.gcz", gcz);
                // Stored as it is, padding and all: whole as well, and the check says so.
                Bytes plain = t::write_gcz(padded, 0x4000, true);
                for (int i = 0; i < 8; ++i) plain[16 + i] = static_cast<uint8_t>(uint64_t{image.size()} >> (8 * i));
                write(dir / "padded-stored.gcz", plain);
                const auto whole = check_image(dir / "padded-stored.gcz");
                CHECK(whole && whole->problems.empty());
                const auto disc = Disc::open(dir / "padded.gcz");
                if (!disc) std::println(stderr, "cannot open padded.gcz: {}", disc.error());
                CHECK(disc && disc->format() == Format::gcz);
                if (disc) check_same(*disc, *iso, image);
            }
            // An image that can't be read any more (cut short since it was opened, as a failing
            // drive or a copy still being written gives) says why, the system's reason too.
            {
                write(dir / "shrinks.gcz", packed[0].second);
                const auto disc = Disc::open(dir / "shrinks.gcz");
                CHECK(disc.has_value());
                std::error_code cut;  // (Windows may refuse to shorten a file that is open)
                if (disc) fs::resize_file(dir / "shrinks.gcz", 0x60, cut);  // (its header and tables only)
                if (disc && !cut) {
                    Bytes last(0x100);
                    const auto r = disc->read(image.size() - 0x100, last);
                    CHECK(!r && r.error().contains("shrinks.gcz") && r.error().contains("past the end of the file"));
                }
            }
            // A Wii disc in one is refused, as a Wii ISO is.
            write(dir / "wii.rvz", t::write_wia(t::wii_sample(), {true, t::kZstd, 0x8000}));
            const auto wii = Disc::open(dir / "wii.rvz");
            CHECK(!wii && wii.error().contains("Wii disc") && wii.error().contains("wii.rvz"));
        }

        test_zip(dir, image, *iso);
        qilin::disc::testing::set_cache(dir / "cache");
        test_containers(dir, image, *iso, root);
        test_image_check(dir, image);

        // Extracted from each, the folder is the one written here; and a disc moved is still a disc.
        const auto original = contents(dir / "folder");
        CHECK(original.size() == 5 + 6 + kMany + 2 + 4 && original.contains("files/Course/Empty/"));
        int n = 0;
        for (auto* disc : {&iso, &ciso, &folder_disc}) {
            const fs::path out = dir / ("extracted " + std::to_string(n++));
            const Disc moved = std::move(**disc);
            const auto done = extract(moved, out);
            if (!done) std::println(stderr, "extract: {}", done.error());
            CHECK(done && contents(out) == original);
            const auto again = extract(moved, out);
            CHECK(!again && again.error().contains("is not empty"));
            CHECK(write_dol(moved, dir / "main.dol") && contents(dir).at("main.dol") == original.at("sys/main.dol"));
        }

        const auto reference = Disc::open(dir / "disc.iso");
        if (!reference) return 1;
        test_malformed(dir, image, root, *reference);
    }

    // parse_fst on its own.
    CHECK(!parse_fst({}));
    const Bytes fst(image.begin() + kFstAt, image.begin() + kFstAt + get32(image, 0x428));
    const auto entries = parse_fst(fst);
    CHECK(entries && entries->size() == 6 + kMany + 4 + 1 && (*entries)[0].directory && (*entries)[0].end == entries->size());

    std::error_code ec;
    fs::remove_all(dir, ec);
    if (failures) {
        std::println(stderr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("disc tests: all passed");
    return 0;
}
