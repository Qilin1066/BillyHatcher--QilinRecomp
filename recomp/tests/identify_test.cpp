// `qilin identify` (recomp/src/identify.hpp), the downloads' launcher's
// contract, against disc images made here: the supported build as a plain
// image and as a CISO (exit 0), another revision, region, game and a changed
// main.dol, a Wii disc and the wrong known build (exit 3), the supported
// build and others as GCZ, WIA and RVZ images (written by
// compressed_disc_test.hpp), and what can't be read: a damaged
// image, a folder, a missing file, a two-byte file with a Unicode name, a
// cut-short image and an unknown --build (exit 2).
// Every message is a sentence without the file's path. No game files (runs in CI).
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "archive_test.hpp"
#include "compressed_disc_test.hpp"
#include "container.hpp"
#include "identify.hpp"
#include "qilin/disc/disc.hpp"
#include "sha256.hpp"

using namespace qilin;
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

using Bytes = std::vector<uint8_t>;

void put32(Bytes& d, size_t at, uint32_t v) {
    d[at] = static_cast<uint8_t>(v >> 24);
    d[at + 1] = static_cast<uint8_t>(v >> 16);
    d[at + 2] = static_cast<uint8_t>(v >> 8);
    d[at + 3] = static_cast<uint8_t>(v);
}
void put(Bytes& d, size_t at, std::string_view text) { std::memcpy(d.data() + at, text.data(), text.size()); }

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

constexpr uint32_t kDolAt = 0x2600, kDolSize = 0x130, kFstAt = 0x3000;

// A .zip holding one stored file.
Bytes zip_of(std::string_view name, const Bytes& data) {
    uint32_t crc = ~0u;
    for (const uint8_t b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    crc = ~crc;
    Bytes out, directory;
    const auto le = [](Bytes& to, uint64_t v, int n) {
        for (int i = 0; i < n; ++i, v >>= 8) to.push_back(static_cast<uint8_t>(v));
    };
    const auto fields = [&](Bytes& to) {
        le(to, 20, 2), le(to, 0, 8), le(to, crc, 4), le(to, data.size(), 4), le(to, data.size(), 4), le(to, name.size(), 2);
    };
    le(out, 0x04034B50, 4), fields(out), le(out, 0, 2);
    out.insert(out.end(), name.begin(), name.end());
    out.insert(out.end(), data.begin(), data.end());
    le(directory, 0x02014B50, 4), le(directory, 20, 2), fields(directory), le(directory, 0, 16);
    directory.insert(directory.end(), name.begin(), name.end());
    const size_t at = out.size();
    out.insert(out.end(), directory.begin(), directory.end());
    le(out, 0x06054B50, 4), le(out, 0, 4), le(out, 1, 2), le(out, 1, 2), le(out, directory.size(), 4), le(out, at, 4), le(out, 0, 2);
    return out;
}

// A small GameCube disc: its header, bi2, an apploader, a DOL (text0 and
// data0; `seed` makes its code, so its SHA-256) and a file system table with
// the root alone.
Bytes disc_image(std::string_view id, unsigned revision, unsigned seed, uint32_t magic_at_18 = 0) {
    Bytes image(0x4000);
    put(image, 0, id);
    image[7] = static_cast<uint8_t>(revision);
    if (magic_at_18) put32(image, 0x18, magic_at_18);
    else put32(image, 0x1C, disc::kMagic);
    put(image, 0x20, "Synthetic Kart");
    std::ranges::copy(pattern(disc::kBi2Size, 9), image.begin() + disc::kBi2Offset);
    put(image, disc::kApploaderOffset, "2026/11/28");
    put32(image, disc::kApploaderOffset + 0x14, 0x40);
    put32(image, disc::kApploaderOffset + 0x18, 0x20);
    std::ranges::copy(pattern(0x60, 7), image.begin() + disc::kApploaderOffset + 0x20);
    put32(image, kDolAt + 0x00, 0x100), put32(image, kDolAt + 0x48, 0x80003100), put32(image, kDolAt + 0x90, 0x20);
    put32(image, kDolAt + 0x1C, 0x120), put32(image, kDolAt + 0x64, 0x80004000), put32(image, kDolAt + 0xAC, 0x10);
    put32(image, kDolAt + 0xE0, 0x80003100);
    std::ranges::copy(pattern(0x30, seed), image.begin() + kDolAt + 0x100);
    // The root directory, one entry, and its empty name.
    put32(image, kFstAt, 1u << 24);
    put32(image, kFstAt + 4, 0);
    put32(image, kFstAt + 8, 1);
    put32(image, 0x420, kDolAt);
    put32(image, 0x424, kFstAt);
    put32(image, 0x428, disc::kFstEntrySize + 1);
    put32(image, 0x42C, disc::kFstEntrySize + 1);
    return image;
}

std::string dol_sha(const Bytes& image) { return sha256_hex(std::span(image).subspan(kDolAt, kDolSize)); }

// The image as a CISO: 0x1000-byte blocks, those all zero left out.
Bytes ciso(const Bytes& image) {
    constexpr uint32_t block = 0x1000;
    Bytes out(0x8000);
    put(out, 0, "CISO");
    out[5] = block >> 8;
    for (size_t b = 0; b * block < image.size(); ++b) {
        Bytes bytes(block);
        const size_t from = b * block, n = std::min<size_t>(block, image.size() - from);
        std::copy_n(image.begin() + static_cast<std::ptrdiff_t>(from), n, bytes.begin());
        if (b && std::ranges::all_of(bytes, [](uint8_t x) { return x == 0; })) continue;
        out[8 + b] = 1;
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
    return out;
}

bool has(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

// What every answer must be: the exit code agreeing with ok, a sentence
// ending with a full stop, no path in it, and JSON that names all five keys.
void check_shape(const Identity& i, const fs::path& scratch) {
    CHECK(i.ok == (i.code == 0));
    CHECK(i.code == 0 || i.code == 2 || i.code == 3);
    CHECK(!i.message.empty() && i.message.back() == '.');
    const std::u8string where = scratch.u8string();
    CHECK(!has(i.message, std::string(where.begin(), where.end())));
    const std::string json = to_json(i);
    CHECK(json.starts_with(i.ok ? "{\"ok\": true, " : "{\"ok\": false, ") && json.ends_with("}\n"));
    for (const char* key : {"\"title\": ", "\"id\": ", "\"version\": ", "\"checked\": ", "\"message\": "}) CHECK(has(json, key));
}

}  // namespace

namespace {
// The test's folder, removed however the test ends (write's exit included).
fs::path scratch;
void remove_scratch() {
    std::error_code ec;
    fs::remove_all(scratch, ec);
}
}  // namespace

int main() {
    // Its own to this run: rand() unseeded gave every run the same name, so runs at once (the sister
    // projects' test runs in parallel) removed each other's files.
    scratch = fs::temp_directory_path() / ("qilin-identify-test-" + std::to_string(std::random_device{}()));
    std::atexit(remove_scratch);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);

    const Bytes right = disc_image("GEZE8P", 0, 1);
    const Bytes rev1 = disc_image("GEZE8P", 1, 2);
    const Bytes europe = disc_image("GEZP8P", 0, 3);
    const Bytes europe1 = disc_image("GEZP8P", 1, 7);
    const Bytes other = disc_image("GALE01", 0, 4);
    const Bytes changed = disc_image("GEZE8P", 0, 5);
    const Bytes wii = disc_image("RMCE01", 0, 6, 0x5D1C9EA3u);
    const std::string right_sha = dol_sha(right), rev1_sha = dol_sha(rev1);
    // The builds this test's recompiler knows: the right one, and revision 1 for the wrong-build case.
    const KnownBuild builds[] = {
        {right_sha, "GEZE8P", 0, "Billy Hatcher and the Giant Egg (USA)"},
        {rev1_sha, "GEZE8P", 1, "Billy Hatcher and the Giant Egg (USA, Rev 1)"},
    };
    const std::string_view want = "Billy Hatcher and the Giant Egg (USA)";
    auto at = [&](const char* name, const Bytes& bytes) {
        const fs::path p = scratch / name;
        write(p, bytes);
        return p;
    };
    auto run = [&](const fs::path& p, std::string_view w = "Billy Hatcher and the Giant Egg (USA)") {
        const Identity i = identify(p, w, builds);
        check_shape(i, scratch);
        return i;
    };

    // The supported build: as a plain image (any name), and as a CISO.
    for (const fs::path& p : {at("right.iso", right), at("right.gcm", right), at("right.ciso", ciso(right))}) {
        const Identity i = run(p);
        CHECK(i.code == 0 && i.ok);
        CHECK(i.id == "GEZE8P" && i.version == "0" && i.title == want);
        CHECK(i.message == "This is Billy Hatcher and the Giant Egg (USA), disc GEZE8P revision 0: the right disc.");
    }
    // Without --build, any known build is right.
    CHECK(identify(scratch / "right.iso", "", builds).code == 0);
    {
        const Identity wrong_id = run(at("mixed-id.iso", disc_image("ZZZZ01", 0, 1)));
        const Identity wrong_revision = run(at("mixed-revision.iso", disc_image("GEZE8P", 2, 1)));
        CHECK(wrong_id.code == 3 && wrong_id.id == "ZZZZ01" && has(wrong_id.message, "but main.dol belongs to"));
        CHECK(wrong_revision.code == 3 && !wrong_revision.checked && wrong_revision.version == "2" && has(wrong_revision.message, "finds its places"));
    }
    // A known build, but not the one this download wants.
    {
        const Identity i = run(at("rev1.iso", rev1));
        CHECK(i.code == 3 && i.id == "GEZE8P" && i.version == "1");
        CHECK(has(i.message, "revision 1") && has(i.message, "This download is for Billy Hatcher and the Giant Egg (USA), disc GEZE8P revision 0."));
    }
    // Another revision this port doesn't know.
    {
        Bytes rev2 = disc_image("GEZE8P", 2, 7);
        const Identity i = run(at("rev2.iso", rev2));
        CHECK(i.code == 3 && i.version == "2");
        CHECK(!i.checked && has(i.message, "revision 2 (main.dol SHA-256 " + dol_sha(rev2) + ")"));
        CHECK(has(i.message, "finds its places by the shape of GEZE8P's code, but not all of them"));
    }
    // Another region, another game, a changed main.dol, a Wii disc.
    // A .zip: the image inside it, by the same rules; one with no image says so.
    {
        const Identity i = run(at("right.zip", zip_of("game.iso", right)));
        CHECK(i.code == 0 && i.checked && i.id == "GEZE8P");
        CHECK(run(at("other.zip", zip_of("game.iso", other))).code == 3);
        const Identity none = run(at("none.zip", zip_of("readme.txt", pattern(40, 2))));
        CHECK(none.code == 2 && has(none.message, "This .zip can't be read as a disc: "));
    }
    {
        // The European release is described without a map (builds.hpp): its places are looked for by
        // shape, which a synthetic main.dol hasn't, so it is refused naming what wasn't found.
        const Identity i = run(at("europe.iso", europe));
        CHECK(i.code == 3 && !i.checked && i.id == "GEZP8P" && i.title == "Billy Hatcher and the Giant Egg (Europe)");
        CHECK(has(i.message, "This is Billy Hatcher and the Giant Egg (Europe), disc GEZP8P revision 0 (main.dol SHA-256 " + dol_sha(europe) + ")"));
        CHECK(has(i.message, "finds its places by the shape of GEZE8P's code, but not all of them") && has(i.message, "Please report it"));
        // A different revision uses the same checks and retains its actual revision in the diagnostic.
        const Identity r1 = run(at("europe1.iso", europe1));
        CHECK(r1.code == 3 && !r1.checked && r1.id == "GEZP8P" && r1.version == "1");
        CHECK(has(r1.message, "disc GEZP8P revision 1 (main.dol SHA-256 " + dol_sha(europe1) + ")"));
        CHECK(has(r1.message, "finds its places by the shape of GEZE8P's code, but not all of them"));
        // The other releases' titles name this game's download.
        CHECK(run(at("europe.iso", europe), "Billy Hatcher and the Giant Egg (Europe)").code == 3);
        CHECK(run(at("right.iso", right), "Giant Egg: Billy Hatcher no Daibouken (Japan)").code == 0);
        CHECK(identify(at("right.iso", right), "Synthetic Kart (USA)", builds).code == 2);
    }
    {
        const Identity i = run(at("other.iso", other));
        CHECK(i.code == 3 && i.id == "GALE01" && i.title == "Synthetic Kart" && has(i.message, "another game"));
    }
    {
        const Identity i = run(at("changed.iso", changed));
        CHECK(i.code == 3 && has(i.message, "isn't that disc's") && has(i.message, dol_sha(changed)));
    }
    {
        const Identity i = run(at("wii.iso", wii));
        CHECK(i.code == 3 && i.id == "RMCE01" && has(i.message, "a Wii disc"));
    }
    {
        Bytes wbfs(0x1000);
        put(wbfs, 0, "WBFS");
        CHECK(run(at("game.wbfs", wbfs)).code == 3);
    }

    // GCZ, WIA and RVZ images: read as a plain image is.
    {
        namespace t = qilin::compressed::testing;
        t::Source source;
        source.iso = right;
        t::Source other_region;
        other_region.iso = europe;
        for (const fs::path& p : {at("right.gcz", t::write_gcz(right, 0x4000)), at("right.wia", t::write_wia(source, {false, t::kLzma2, 0x200000})),
                                  at("right.rvz", t::write_wia(source, {true, t::kZstd, 0x8000})),
                                  at("bzip2.wia", t::write_wia(source, {false, t::kBzip2, 0x200000}))}) {
            const Identity i = run(p);
            CHECK(i.code == 0 && i.ok && i.id == "GEZE8P" && i.version == "0" && i.title == want);
            CHECK(i.message == "This is Billy Hatcher and the Giant Egg (USA), disc GEZE8P revision 0: the right disc.");
        }
        const Identity e = run(at("europe.rvz", t::write_wia(other_region, {true, t::kZstd, 0x8000})));
        CHECK(e.code == 3 && e.id == "GEZP8P" && has(e.message, "Billy Hatcher and the Giant Egg (Europe), disc GEZP8P revision 0"));
        const Identity w = run(at("wii.rvz", t::write_wia(t::wii_sample(), {true, t::kZstd, 0x8000})));
        CHECK(w.code == 3 && w.id == "RQLE01" && has(w.message, "a Wii disc, as an RVZ image."));
        Bytes damaged = right;
        put(damaged, 0, std::string_view("RVZ\x01", 4));
        const Identity d = run(at("damaged.rvz", damaged));
        CHECK(d.code == 2 && has(d.message, "This RVZ image can't be read"));
    }
    {
        Bytes image = right;
        put(image, 0x200, "NKIT");
        CHECK(run(at("game.nkit.iso", image)).code == 2);  // (a version not known)
        put(image, 0x204, " v01");
        const Identity plain = run(at("plain.iso", right)), nkit = run(at("game.nkit.iso", image));
        CHECK(nkit.code == plain.code && nkit.id == plain.id && nkit.title == plain.title);
        // In archives and in parts: the same answer, and nothing is unpacked to the disk for it.
        namespace m = disc::testing;
        m::set_cache(scratch / "cache");
        const auto same = [&](const char* name, const Bytes& bytes, std::string_view as) {
            const Identity i = run(at(name, bytes));
            CHECK(i.code == plain.code && i.id == plain.id && i.title == plain.title && has(i.message, as));
            if (i.code != plain.code || !has(i.message, as)) std::println(stderr, "{}: {}", name, i.message);
        };
        same("game.7z", m::write_7z({{"readme.txt", Bytes(100, 'a')}, {"game.iso", right}}, m::Coder::lzma2, true), "");
        same("GAME", m::write_xz(right), "");
        const auto half = static_cast<std::ptrdiff_t>(right.size() / 2);
        at("game.iso.002", Bytes(right.begin() + half, right.end()));
        same("game.iso.001", Bytes(right.begin(), right.begin() + half), "");
        CHECK(disc::unpacked_images().empty());
        const auto says = [&](const char* name, const Bytes& bytes, std::string_view what) {
            const Identity i = run(at(name, bytes));
            CHECK(i.code == 2 && has(i.message, what));
            if (!has(i.message, what)) std::println(stderr, "{}: {}", name, i.message);
        };
        says("two.7z", m::write_7z({{"a.iso", right}, {"b.iso", right}}, m::Coder::copy), "This .7z can't be read as a disc: a .7z with 2 disc images in it");
        Bytes rar(0x400);
        put(rar, 0, "Rar!");
        says("game.rar", rar, "This is a RAR archive, which isn't read here: unpack it first");
        says("lost.iso.002", Bytes(right.begin() + half, right.end()), "This is one part of an image in several, and lost.iso.001 isn't beside it");
        says("first.iso.001", Bytes(right.begin(), right.begin() + half), "This is one part of an image in several, and first.iso.002 isn't beside it");
    }
    // A folder (an extracted disc's, or any), a missing file, a file that
    // isn't a disc (two bytes, with a Unicode name), an image cut short.
    {
        fs::create_directories(scratch / "extracted" / "sys");
        write(scratch / "extracted" / "sys" / "main.dol", std::span(right).subspan(kDolAt, kDolSize));
        const Identity i = run(scratch / "extracted");
        CHECK(i.code == 2 && has(i.message, "sys/boot.bin"));
        const auto extracted = scratch / "extracted";
        const auto bytes = std::span(right);
        write(extracted / "sys" / "boot.bin", bytes.first(disc::kBootSize));
        write(extracted / "sys" / "bi2.bin", bytes.subspan(disc::kBi2Offset, disc::kBi2Size));
        write(extracted / "sys" / "apploader.img", bytes.subspan(disc::kApploaderOffset, 0x80));
        write(extracted / "sys" / "fst.bin", bytes.subspan(kFstAt, disc::kFstEntrySize + 1));
        fs::create_directories(extracted / "files");
        CHECK(run(extracted).ok);
        fs::remove(extracted / "sys" / "bi2.bin");
        const Identity incomplete = run(extracted);
        CHECK(incomplete.code == 2 && has(incomplete.message, "bi2.bin"));
        fs::create_directories(scratch / "empty");
        CHECK(run(scratch / "empty").code == 2);
    }
    {
        const Identity i = run(scratch / "missing.iso");
        CHECK(i.code == 2 && has(i.message, "missing.iso") && has(i.message, "moved or deleted"));
#if defined(_WIN32)
        // Half a UTF-16 pair in its name (Windows allows it): an answer, not an exception.
        const Identity odd = run(scratch / fs::path(L"odd\xD83D.iso"));
        CHECK(odd.code == 2 && has(odd.message, "odd\xEF\xBF\xBD.iso"));
#endif
        // In a folder this account can't look into: not "moved or deleted" (it's there), but why.
        // (POSIX, by its mode; root may look anywhere, so the check is skipped for it. Windows: by
        // a deny entry, checked by hand.)
#if !defined(_WIN32)
        fs::create_directories(scratch / "closed");
        write(scratch / "closed" / "game.iso", right);
        fs::permissions(scratch / "closed", fs::perms::none);
        if (geteuid() != 0) {
            const Identity closed = run(scratch / "closed" / "game.iso");
            CHECK(closed.code == 2 && has(closed.message, "game.iso") && !has(closed.message, "moved or deleted") &&
                  has(closed.message, "allowed to open"));
        }
        fs::permissions(scratch / "closed", fs::perms::owner_all);
        // A named pipe given as the disc: said so, at once (reading it waited for a writer, forever).
        if (::mkfifo((scratch / "pipe.iso").c_str(), 0600) == 0) {
            const Identity pipe = run(scratch / "pipe.iso");
            CHECK(pipe.code == 2 && has(pipe.message, "a pipe or a device"));
        }
#endif
    }
    {
        const fs::path unicode = scratch / fs::path(u8"ディスク été.iso");
        write(unicode, Bytes{0x09, 0x00});
        const Identity i = run(unicode);
        CHECK(i.code == 2 && i.message.starts_with("This isn't a GameCube disc image.") &&
              has(i.message, "extracted folder with sys/ and files/"));
    }
    {
        const Bytes cut(right.begin(), right.begin() + 0x2610);  // the header and part of the DOL's header
        const Identity i = run(at("cut.iso", cut));
        CHECK(i.code == 2 && has(i.message, "can't be read"));
    }
    // A copy or download that never finished: an empty file, one of zeros (space set aside and
    // never written), a CISO with its block map and nothing after it.
    {
        const Identity empty = run(at("empty.iso", Bytes{}));
        CHECK(empty.code == 2 && has(empty.message, "empty (0 bytes)") && has(empty.message, "didn't finish"));
        const Identity zeros = run(at("zeros.iso", Bytes(0x10000)));
        CHECK(zeros.code == 2 && has(zeros.message, "only zeros") && has(zeros.message, "didn't finish"));
        Bytes map_only = ciso(right);
        map_only.resize(0x8000);
        const Identity cut = run(at("cut.ciso", map_only));
        CHECK(cut.code == 2 && has(cut.message, "CISO image is cut short") && has(cut.message, "didn't finish"));
        // A real disc's header isn't taken for one of these.
        CHECK(run(at("right again.iso", right)).code == 0);
    }
    // An unknown --build: a broken download, said plainly.
    CHECK(run(scratch / "right.iso", "Billy Hatcher and the Giant Egg (Mars)").code == 2);

    // JSON: quotes, backslashes and control characters escaped; UTF-8 kept.
    {
        Identity i;
        i.code = 3;
        i.title = "a \"b\" \\ c\n\t";
        i.message = "\xC3\xA9t\xC3\xA9.";
        CHECK(to_json(i) == "{\"ok\": false, \"title\": \"a \\\"b\\\" \\\\ c\\n\\t\", \"id\": \"\", \"version\": \"\", \"checked\": false, \"message\": \"\xC3\xA9t\xC3\xA9.\"}\n");
    }

    fs::remove_all(scratch, ec);
    if (failures) {
        std::println(stderr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("identify: all checks passed");
    return 0;
}
