// The runtime's file helpers (file.hpp) and option parsing (options.hpp), on
// their own: what the saves, the settings, the frame dumps and every BILLY_*
// variable rest on.
//  - write_file_atomically: the new bytes whole, or the old file as it was,
//    and no temporary left either way; read_file changes nothing on failure.
//  - write_ppm: a centred crop of an RGBA readback; sizes that don't agree refused.
//  - parse_integer, parse_hex_offset, parse_finite_real: trimmed, checked,
//    nothing half-read.
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"

namespace {

namespace fs = std::filesystem;
namespace rt = qilin::rt;

int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

fs::path scratch;
void remove_scratch() {
    std::error_code ec;
    fs::remove_all(scratch, ec);
}

size_t files_in(const fs::path& folder) {
    size_t n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) ++n;
    return n;
}

void test_files() {
    const fs::path file = scratch / "settings.ini";
    std::string text = "unchanged";
    CHECK(!rt::read_file(file, text) && text == "unchanged");  // missing: nothing changed

    std::error_code ec;
    CHECK(rt::write_file_atomically(file, "first", &ec) && !ec);
    CHECK(rt::read_file(file, text) && text == "first");
    CHECK(rt::write_file_atomically(file, std::string(100000, 'x')));
    CHECK(rt::read_file(file, text) && text == std::string(100000, 'x'));
    CHECK(rt::write_file_atomically(file, ""));
    CHECK(rt::read_file(file, text) && text.empty());
    CHECK(files_in(scratch) == 1);  // no temporary left beside it

    // Into a folder that isn't there: an error, and nothing made.
    ec.clear();
    CHECK(!rt::write_file_atomically(scratch / "missing" / "a.ini", "x", &ec) && ec);
    CHECK(!fs::exists(scratch / "missing"));
    // Over a folder: refused, the folder kept and no temporary left.
    fs::create_directory(scratch / "a folder");
    ec.clear();
    CHECK(!rt::write_file_atomically(scratch / "a folder", "x", &ec) && ec);
    CHECK(fs::is_directory(scratch / "a folder") && files_in(scratch) == 2);
    // No path at all.
    ec.clear();
    CHECK(!rt::write_file_atomically({}, "x", &ec) && ec == std::errc::invalid_argument);

    // A name outside ASCII (the user folder of a player named in Japanese).
    const fs::path unicode = scratch / fs::path(u8"セーブ été.ini");
    CHECK(rt::write_file_atomically(unicode, "saved") && rt::read_file(unicode, text) && text == "saved");

    // rename_file replaces what is there.
    const fs::path from = scratch / "new.tmp", to = scratch / "old.bin";
    CHECK(rt::write_file_atomically(from, "new") && rt::write_file_atomically(to, "old"));
    ec.clear();
    rt::rename_file(from, to, ec);
    CHECK(!ec && !fs::exists(from) && rt::read_file(to, text) && text == "new");
}

// A file made read-only (copied from a disc or an archive) is replaced like any other: on Windows its
// attribute refused every rename over it.
void test_read_only() {
    const fs::path path = scratch / "read-only.ini";
    CHECK(rt::write_file_atomically(path, "before"));
    fs::permissions(path, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
    std::string bytes;
    CHECK(rt::write_file_atomically(path, "after") && rt::read_file(path, bytes) && bytes == "after");
    std::error_code ec;
    fs::permissions(path, fs::perms::owner_write, fs::perm_options::add, ec);
}

void test_ppm() {
    // 4x2 RGBA, each pixel's red its x, green its y.
    std::vector<uint8_t> rgba;
    for (uint8_t y = 0; y < 2; ++y)
        for (uint8_t x = 0; x < 4; ++x) rgba.insert(rgba.end(), {x, y, 7, 255});
    const fs::path ppm = scratch / "frame.ppm";
    std::string text;
    CHECK(rt::write_ppm(ppm, rgba, 4, 2, 2, 1) && rt::read_file(ppm, text));
    // The centre: x 1 and 2 of row 0, alpha dropped.
    CHECK(text == std::string("P6\n2 1\n255\n") + std::string("\x01\x00\x07\x02\x00\x07", 6));
    CHECK(rt::write_ppm(ppm, rgba, 4, 2, 4, 2) && rt::read_file(ppm, text) && text.size() == 11 + 4 * 2 * 3);
    // Sizes that don't agree with the readback, or a crop larger than it: nothing written.
    CHECK(!rt::write_ppm(scratch / "no1.ppm", rgba, 4, 2, 5, 2));
    CHECK(!rt::write_ppm(scratch / "no2.ppm", rgba, 4, 3, 4, 2));
    CHECK(!rt::write_ppm(scratch / "no3.ppm", rgba, 4, 2, 0, 2));
    CHECK(!rt::write_ppm(scratch / "no4.ppm", rgba, 4, 0, 4, 0));
    CHECK(!rt::write_ppm(scratch / "no5.ppm", std::span(rgba).first(rgba.size() - 1), 4, 2, 4, 2));
    CHECK(!fs::exists(scratch / "no1.ppm") && !fs::exists(scratch / "no5.ppm"));
}

void test_options() {
    CHECK(rt::parse_integer<int>("42") == 42);
    CHECK(rt::parse_integer<int>("  -7\t") == -7);
    CHECK(rt::parse_integer<uint32_t>("+9") == 9u);
    CHECK(!rt::parse_integer<uint32_t>("-1"));  // not wrapped round
    CHECK(!rt::parse_integer<int>("+-1") && !rt::parse_integer<int>("") && !rt::parse_integer<int>("  "));
    CHECK(!rt::parse_integer<int>("12abc") && !rt::parse_integer<int>("1 2") && !rt::parse_integer<int>("0x10"));
    CHECK(!rt::parse_integer<uint8_t>("256") && rt::parse_integer<uint8_t>("255") == 255);
    CHECK(rt::parse_integer<uint32_t>("0x1F", 16) == 0x1Fu && rt::parse_integer<uint32_t>("ff", 16) == 0xFFu);
    CHECK(!rt::parse_integer<uint32_t>("0x", 16));

    CHECK(rt::parse_hex_offset("10") == 0x10u);
    CHECK(rt::parse_hex_offset(" -10 ") == 0xFFFFFFF0u);
    CHECK(rt::parse_hex_offset("-0x4") == 0xFFFFFFFCu);
    CHECK(!rt::parse_hex_offset("-") && !rt::parse_hex_offset("--4") && !rt::parse_hex_offset("-+4") && !rt::parse_hex_offset("- 4"));

    CHECK(rt::parse_finite_real("1.5") == 1.5 && rt::parse_finite_real(" -2 ") == -2.0 && rt::parse_finite_real("1e3") == 1000.0);
    CHECK(!rt::parse_finite_real("") && !rt::parse_finite_real("x") && !rt::parse_finite_real("1.5s"));
    CHECK(!rt::parse_finite_real("inf") && !rt::parse_finite_real("nan") && !rt::parse_finite_real("1e999"));
}

}  // namespace

void set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// The env_ helpers: a value read, nothing for unset or empty, and a value that doesn't read is
// nothing and said (qilin_rt_option_messages_test looks for the lines on stderr).
void test_environment() {
    set_environment("QILIN_TEST_COUNT", " 12 ");
    CHECK(rt::env_integer<int>("QILIN_TEST_COUNT") == 12);
    set_environment("QILIN_TEST_COUNT", "");
    CHECK(!rt::env_integer<int>("QILIN_TEST_COUNT"));
    set_environment("QILIN_TEST_COUNT", "10s");
    CHECK(!rt::env_integer<unsigned>("QILIN_TEST_COUNT"));
    set_environment("QILIN_TEST_SPEED", "2.5");
    CHECK(rt::env_finite_real("QILIN_TEST_SPEED") == 2.5);
    set_environment("QILIN_TEST_SPEED", "fast");
    CHECK(!rt::env_finite_real("QILIN_TEST_SPEED"));
    CHECK(!rt::env_integer<int>("QILIN_TEST_NOT_SET_AT_ALL"));
}

int main() {
    scratch = fs::temp_directory_path() / ("qilin-rt-file-test-" + std::to_string(std::random_device{}()));
    std::atexit(remove_scratch);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    test_files();
    test_read_only();
    test_ppm();
    test_options();
    test_environment();
    remove_scratch();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("runtime file and option tests: all passed\n");
    return 0;
}
