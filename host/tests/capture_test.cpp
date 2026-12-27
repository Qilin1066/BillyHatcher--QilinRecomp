// A capture's files (capture.hpp): the PNG's structure and checksums read
// back, and the tar's headers, by an independent reading of each format.
#include <set>
#include <array>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "qilin/host/capture.hpp"
#include "../src/png_write.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
// CRC-32 bit by bit (the writer uses a table).
uint32_t crc_slow(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

// A deflate stream read back by RFC 1951, a bit at a time (the writer goes by whole words): false if anything in
// it is out of place. `at`: where it begins, then the byte after it.
bool inflate(const std::vector<uint8_t>& in, size_t& at, std::vector<uint8_t>& out) {
    size_t bit = at * 8;
    bool ok = true;
    const auto bits = [&](unsigned n) {
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i, ++bit) {
            if (bit / 8 >= in.size()) return ok = false, 0u;
            v |= uint32_t(in[bit / 8] >> (bit % 8) & 1) << i;
        }
        return v;
    };
    struct Table {
        std::vector<uint8_t> length;
        // The symbol whose code (first bit highest) of `n` bits is `code`, or -1.
        std::vector<std::array<int, 3>> codes;  // length, code, symbol
        bool full = false;
        void make() {
            uint32_t next = 0, used = 0;
            for (int n = 1; n <= 15; ++n, next <<= 1)
                for (size_t s = 0; s < length.size(); ++s)
                    if (length[s] == n) codes.push_back({n, int(next++), int(s)}), used += 1u << (15 - n);
            full = used == 1u << 15;
        }
    };
    const auto symbol = [&](const Table& t) {
        int code = 0, n = 0;
        for (const auto& c : t.codes) {
            while (n < c[0]) code = code << 1 | int(bits(1)), ++n;
            if (code == c[1]) return c[2];
        }
        ok = false;
        return 0;
    };
    for (bool last = false; ok && !last;) {
        last = bits(1) != 0;
        if (bits(2) != 2) return false;  // (the writer makes no other kind)
        const size_t literals = bits(5) + 257, distances = bits(5) + 1, metas = bits(4) + 4;
        const int order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        Table meta, lit, dist;
        meta.length.resize(19);
        for (size_t i = 0; i < metas; ++i) meta.length[size_t(order[i])] = uint8_t(bits(3));
        meta.make();
        std::vector<uint8_t> lengths;
        while (ok && lengths.size() < literals + distances) {
            const int s = symbol(meta);
            if (s < 16) lengths.push_back(uint8_t(s));
            else if (s == 16 && lengths.empty()) return false;
            else {
                const uint8_t what = s == 16 ? lengths.back() : uint8_t{0};
                const size_t times = s == 16 ? 3 + bits(2) : s == 17 ? 3 + bits(3) : 11 + bits(7);
                lengths.insert(lengths.end(), times, what);
            }
        }
        if (!ok || lengths.size() != literals + distances) return false;
        lit.length.assign(lengths.begin(), lengths.begin() + std::ptrdiff_t(literals));
        dist.length.assign(lengths.begin() + std::ptrdiff_t(literals), lengths.end());
        lit.make(), dist.make();
        if (!meta.full || !lit.full || !dist.full || !lit.length[256]) return false;
        while (ok) {
            const int s = symbol(lit);
            if (s == 256) break;
            if (s < 256) {
                out.push_back(uint8_t(s));
                continue;
            }
            size_t length = 3;
            if (s == 285) length = 258;
            else {
                for (int k = 257; k < s; ++k) length += size_t{1} << (k < 265 ? 0 : (k - 261) / 4);
                length += bits(s < 265 ? 0 : unsigned(s - 261) / 4);
            }
            const int d = symbol(dist);
            size_t distance = 1;
            for (int k = 0; k < d; ++k) distance += size_t{1} << (k < 4 ? 0 : k / 2 - 1);
            distance += bits(d < 4 ? 0 : unsigned(d) / 2 - 1);
            if (distance > out.size() || distance > 32768) return false;
            for (size_t k = 0; k < length; ++k) out.push_back(out[out.size() - distance]);
        }
    }
    at = (bit + 7) / 8;
    return ok;
}

// A PNG of 8-bit RGB or RGBA read back: its rows with the filters undone, or nothing if it breaks the format.
std::vector<uint8_t> unpacked(const std::vector<uint8_t>& png, uint32_t w, uint32_t h) {
    std::vector<uint8_t> z, raw;
    size_t pixel = 0;
    for (size_t at = 8; at + 12 <= png.size();) {
        const size_t len = be32(&png[at]);
        if (at + 12 + len > png.size() || crc_slow(&png[at + 4], len + 4) != be32(&png[at + 8 + len])) return {};
        const std::string type(reinterpret_cast<const char*>(&png[at + 4]), 4);
        if (type == "IHDR") {
            if (be32(&png[at + 8]) != w || be32(&png[at + 12]) != h) return {};
            pixel = png[at + 17] == 6 ? 4 : png[at + 17] == 2 ? 3 : 0;
        }
        if (type == "IDAT") z.insert(z.end(), png.begin() + std::ptrdiff_t(at + 8), png.begin() + std::ptrdiff_t(at + 8 + len));
        at += 12 + len;
    }
    size_t at = 2;
    if (!pixel || z.size() < 6 || (z[0] * 256 + z[1]) % 31 || !inflate(z, at, raw)) return {};
    uint32_t a = 1, b = 0;
    for (const uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
    const size_t bytes = w * pixel;
    if (at + 4 != z.size() || be32(&z[at]) != (b << 16 | a) || raw.size() != (bytes + 1) * h) return {};
    std::vector<uint8_t> out(bytes * h);
    for (size_t y = 0; y < h; ++y)
        for (size_t x = 0; x < bytes; ++x) {
            const uint8_t* const line = &raw[y * (bytes + 1)];
            const int left = x >= pixel ? out[y * bytes + x - pixel] : 0, up = y ? out[(y - 1) * bytes + x] : 0;
            const int corner = x >= pixel && y ? out[(y - 1) * bytes + x - pixel] : 0;
            const int p = left + up - corner, pl = std::abs(p - left), pu = std::abs(p - up), pc = std::abs(p - corner);
            const int by = line[0] == 0   ? 0
                           : line[0] == 1 ? left
                           : line[0] == 2 ? up
                           : line[0] == 4 ? (pl <= pu && pl <= pc ? left : pu <= pc ? up : corner)
                                          : 1000;
            if (by == 1000) return {};
            out[y * bytes + x] = uint8_t(line[1 + x] + by);
        }
    return out;
}
}  // namespace

int main() {
    using namespace qilin::host;
    const uint32_t w = 300, h = 250;
    std::vector<uint8_t> rgba(size_t{w} * h * 4);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* p = &rgba[(size_t{y} * w + x) * 4];
            p[0] = uint8_t(x), p[1] = uint8_t(y), p[2] = uint8_t(x ^ y), p[3] = 7;
        }
    const std::vector<uint8_t> png = png_rgb(rgba, w, h);
    const uint8_t signature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    check(png_rgb({}, w, h).empty() && png_rgb(rgba, 0, h).empty() && png_rgb(rgba, UINT32_MAX, h).empty(),
          "invalid dimensions or missing pixels cannot create a PNG");
    check(png_rgb(std::span(rgba).first(rgba.size() - 1), w, h).empty() && png_rgb(rgba, 1, 1).empty(),
          "source pixels must match the dimensions");
    check(png.size() > 8 && std::memcmp(png.data(), signature, 8) == 0, "the PNG signature");
    // Walk the chunks: lengths and CRCs.
    bool chunks_ok = true, saw_end = false, saw_srgb = false;
    uint32_t pw = 0, ph = 0;
    for (size_t at = 8; at + 12 <= png.size();) {
        const uint32_t len = be32(&png[at]);
        if (at + 12 + len > png.size()) {
            chunks_ok = false;
            break;
        }
        chunks_ok = chunks_ok && crc_slow(&png[at + 4], len + 4) == be32(&png[at + 8 + len]);
        const std::string type(reinterpret_cast<const char*>(&png[at + 4]), 4);
        if (type == "IHDR") {
            pw = be32(&png[at + 8]), ph = be32(&png[at + 12]);
            chunks_ok = chunks_ok && len == 13 && png[at + 16] == 8 && png[at + 17] == 2;
        }
        if (type == "IEND") saw_end = at + 12 == png.size();
        if (type == "sRGB") saw_srgb = len == 1 && png[at + 8] == 0;
        at += 12 + len;
    }
    check(saw_srgb, "the PNG says its colours are sRGB's");
    check(chunks_ok && saw_end && pw == w && ph == h, "chunks: IHDR, IDAT, IEND, each CRC right");
    // The pictures themselves, of every kind the writer meets: a gradient, one colour, noise (which nothing makes
    // smaller, and whose rare codes pass 15 bits unless they are cut), a mix longer than the window, one pixel.
    const auto same = [&](std::span<const uint8_t> of, uint32_t iw, uint32_t ih) {
        std::vector<uint8_t> rgb;
        for (size_t i = 0; i < of.size(); i += 4) rgb.insert(rgb.end(), of.begin() + std::ptrdiff_t(i), of.begin() + std::ptrdiff_t(i + 3));
        return unpacked(png_file(of.data(), iw, ih, false), iw, ih) == rgb &&
               unpacked(png_file(of.data(), iw, ih, true), iw, ih) == std::vector<uint8_t>(of.begin(), of.end());
    };
    check(same(rgba, w, h), "a gradient reads back as given, with alpha and without");
    std::mt19937 random(20261225);
    std::vector<uint8_t> flat(size_t{640} * 200 * 4, 9), noise(size_t{200} * 300 * 4), mixed(size_t{500} * 400 * 4);
    for (uint8_t& v : noise) v = uint8_t(random());
    for (size_t i = 0; i < mixed.size(); ++i) {
        const size_t line = i / 2000, kind = line / 40 % 4;
        mixed[i] = kind == 0 ? uint8_t(random() % 3) : kind == 1 ? uint8_t(i / 4 * 5) : kind == 2 ? uint8_t(200) : line > 60 ? mixed[i - 2000 * 50] : uint8_t(random());
    }
    check(same(flat, 640, 200) && png_rgb(flat, 640, 200).size() < 2000, "one colour reads back, from a small file");
    check(same(noise, 200, 300) && png_rgb(noise, 200, 300).size() < noise.size() * 3 / 4 * 102 / 100, "noise reads back, from a file hardly larger than it");
    check(same(mixed, 500, 400) && same(std::span(mixed).first(4), 1, 1) && same(std::span(noise).first(1200), 300, 1) && same(std::span(noise).first(1200), 1, 300),
          "a mix, a pixel, a row and a column read back");

    // Named for this run: the sister projects' tests, run at once, wrote and removed one file of that name.
    const std::filesystem::path file =
        std::filesystem::temp_directory_path() / ("qilin_capture_test-" + std::to_string(std::random_device{}()) + ".tar");
    {
        TarWriter tar(file);
        tar.add("capture/info.txt", "hello\n", 6);
        tar.add("capture/empty", "", 0);
        const std::vector<uint8_t> block(512, 0x55);
        tar.add("capture/block.bin", block.data(), block.size());
        check(!std::filesystem::exists(file), "a capture is hidden until it is complete");
        check(tar.close(), "a tar is written");
        const bool closed = tar.close();
        check(closed, "closing a completed archive confirms the earlier result");
        if (closed) {
            tar.add("capture/late", "x", 1);
            check(!tar.add_file("capture/late-file", file) && tar.ok() && tar.close(),
                  "adding to a closed archive preserves the completed result");
        }
    }
    std::string t;
    {
        std::ifstream in(file, std::ios::binary);
        std::stringstream buf;
        buf << in.rdbuf();
        t = buf.str();
    }
    // 512 + 512, 512, 512 + 512, and the two empty blocks at the end.
    check(t.size() == 512 * 7, "headers, contents padded to 512, two empty blocks at the end");
    const auto header_ok = [&](size_t from, const char* name, unsigned long size) {
        if (from + 512 > t.size()) return false;
        const char* hd = t.data() + from;
        unsigned sum = 0;
        for (int i = 0; i < 512; ++i) sum += i >= 148 && i < 156 ? 0x20u : static_cast<unsigned char>(hd[i]);
        return std::strcmp(hd, name) == 0 && std::strtoul(hd + 124, nullptr, 8) == size && std::strtoul(hd + 148, nullptr, 8) == sum &&
               hd[156] == 0x30 && std::memcmp(hd + 257, "ustar", 6) == 0 && hd[263] == 0x30 && hd[264] == 0x30;
    };
    check(header_ok(0, "capture/info.txt", 6) && t.compare(512, 6, "hello\n") == 0, "the first file's header, checksum and contents");
    check(header_ok(1024, "capture/empty", 0) && header_ok(1536, "capture/block.bin", 512), "an empty file and one of exactly a block");
    const auto rejected = file.parent_path() / (file.filename().string() + ".rejected");
    {
        TarWriter tar(file);
        check(!tar.ok() && !tar.close(), "an existing capture is kept");
    }
    check(std::filesystem::exists(file) && std::filesystem::file_size(file) == t.size(),
          "refusing an existing capture preserves its bytes");

    auto invalid = file;
    invalid += ".invalid";
    {
        TarWriter tar(invalid);
        tar.add(std::string(101, 'n'), "x", 1);
        check(!tar.ok() && !tar.close(), "a name too long for the header is refused, not cut short");
    }
    check(!std::filesystem::exists(invalid), "failed captures are removed");
    {
        TarWriter tar(invalid);
        tar.add(std::string("x\0y", 3), "x", 1);
        check(!tar.ok() && !tar.close(), "an embedded NUL is refused");
    }
    for (const char* name : {"/absolute", "capture//empty", "capture/../above", "capture/./dot", "C:/drive", "a\\b", "control\n"}) {
        TarWriter tar(invalid);
        tar.add(name, "x", 1);
        check(!tar.ok() && !tar.close(), "ambiguous member paths are refused");
    }
    {
        TarWriter tar(invalid);
        tar.add("invalid", nullptr, 1);
        check(!tar.ok() && !tar.close(), "a missing data buffer is refused");
    }
    if constexpr (sizeof(size_t) >= 8) {
        TarWriter tar(invalid);
        tar.add("oversize", "x", static_cast<size_t>(uint64_t{1} << 33));
        check(!tar.ok() && !tar.close(), "a size too large for ustar is refused");
    }
    {
        TarWriter tar(invalid);
        check(!tar.add_file("directory", file.parent_path()) && tar.ok(), "a directory is skipped");
        check(tar.add_file("input.tar", file), "the source file is copied into the archive");
    }
    check(!std::filesystem::exists(invalid), "unfinished captures are removed");
    {
        TarWriter first(invalid), second(invalid);
        check(first.ok() && second.ok(), "two captures can stage independently");
        first.add("first", "x", 1);
        second.add("second", "y", 1);
        check(first.close() && !second.close(), "only the first publisher can claim the filename");
        std::ifstream in(invalid, std::ios::binary);
        char name[7]{};
        in.read(name, 6);
        check(in && std::strcmp(name, "first") == 0, "the second publisher preserves the completed archive");
    }
    {
        auto with_prefix = file;
        with_prefix += ".prefix";
        const std::string basename(100, 'n'), prefix(155, 'd');
        TarWriter arch(with_prefix);
        arch.add(basename, "x", 1);
        arch.add(prefix + "/" + basename, "y", 1);
        check(arch.close(), "ustar accepts full-length name and prefix fields");
        std::ifstream in(with_prefix, std::ios::binary);
        char header[512];
        in.read(header, sizeof header);
        check(in && std::string_view(header, 100) == basename && header[345] == '\0',
              "a full filename occupies the entire name field");
        in.seekg(1024);
        in.read(header, sizeof header);
        check(in && std::string_view(header, 100) == basename && std::string_view(header + 345, 155) == prefix,
              "the directory prefix and final name are written in their separate fields");
        in.close();
        std::filesystem::remove(with_prefix);
    }
    {
        auto parent = file.parent_path();
#ifdef _WIN32
        const auto native = parent.native();
        if (!native.starts_with(L"\\\\?\\"))
            parent = native.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + native.substr(2) : L"\\\\?\\" + native;
#endif
        auto name = file.stem().string();
        name.resize(250, 'z');
        const auto long_output = parent / (name + ".tar");
        TarWriter arch(long_output);
        arch.add("frame", "x", 1);
        check(arch.close() && std::filesystem::is_regular_file(long_output), "a valid long basename leaves space for staging");
        std::filesystem::remove(long_output);
    }
    {
        const auto original = std::filesystem::current_path();
        auto directory = file;
        directory += ".cwd";
        const auto first = directory / "first";
        const auto second = directory / "second";
        std::filesystem::create_directories(first);
        std::filesystem::create_directories(second);
        std::filesystem::current_path(first);
        TarWriter relative("capture.tar");
        {
            TarWriter unfinished("unfinished.tar");
            check(relative.ok() && unfinished.ok(), "relative captures stage in the starting directory");
            std::filesystem::current_path(second);
        }
        relative.add("frame", "x", 1);
        check(relative.close() && std::filesystem::is_regular_file(first / "capture.tar") &&
                  std::filesystem::is_empty(second),
              "a working-directory change preserves the intended archive destination");
        check(std::distance(std::filesystem::directory_iterator(first), std::filesystem::directory_iterator{}) == 1,
              "a working-directory change leaves no abandoned staging files");
        std::filesystem::current_path(original);
        std::filesystem::remove_all(directory);
    }

    {
        namespace fs = std::filesystem;
        auto prefix = file;
        prefix += ".nul-fixture";
        auto bad_name = prefix.native();
        bad_name.push_back(fs::path::value_type{});
        bad_name += fs::path("ignored").native();
        const fs::path bad_path(bad_name);
        {
            TarWriter archive(bad_path);
            check(!archive.ok() && !archive.close(), "a destination path with an embedded NUL is refused");
        }
        check(!fs::exists(prefix), "an invalid archive destination cannot create the file before its NUL");
        {
            std::ofstream payload(prefix, std::ios::binary);
            payload << "source bytes";
        }
        auto target = prefix;
        target += ".tar";
        TarWriter archive(target);
        check(archive.ok() && !archive.add_file("source", bad_path) && archive.ok(),
              "an invalid source path cannot read the file before its NUL");
        fs::remove(prefix);
    }
    {
        // F9's pictures kept raw and made into PNGs on the file thread (CaptureFrames): the archive is
        // byte for byte what encoding each picture as it was taken (the old way) wrote, past the raw
        // limit too, and the thread that presents spends next to nothing on a picture.
        const uint32_t fw = 1920, fh = 1080;
        std::vector<std::vector<uint8_t>> pictures(4);
        for (size_t n = 0; n < pictures.size(); ++n) {
            pictures[n].resize(size_t{fw} * fh * 4);
            for (size_t i = 0; i < pictures[n].size(); ++i) pictures[n][i] = uint8_t(i * 7 + n * 31 + (i >> 12));
        }
        const auto tar_bytes = [](const std::filesystem::path& archive, const std::vector<std::vector<uint8_t>>& pngs) {
            {
                TarWriter tar(archive);
                for (size_t i = 0; i < pngs.size(); ++i) tar.add("c/frame_" + std::to_string(i + 1) + ".png", pngs[i].data(), pngs[i].size());
                tar.add_text("c/info.txt", "the same\n");
                if (!tar.close()) return std::vector<uint8_t>{};
            }
            std::ifstream in(archive, std::ios::binary);
            std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            in.close();
            std::error_code gone;
            std::filesystem::remove(archive, gone);
            // Each header's time (and so its checksum) is when it was written: left out of the comparison.
            for (size_t at_header = 0; at_header + 512 <= bytes.size() && bytes[at_header];) {
                const uint64_t size = std::strtoull(std::string(reinterpret_cast<const char*>(&bytes[at_header + 124]), 11).c_str(), nullptr, 8);
                std::fill(bytes.begin() + std::ptrdiff_t(at_header + 136), bytes.begin() + std::ptrdiff_t(at_header + 156), uint8_t(0));
                at_header += 512 + (size + 511) / 512 * 512;
            }
            return bytes;
        };
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const std::string tag = std::to_string(std::random_device{}());
        std::vector<std::vector<uint8_t>> old_pngs;
        for (const auto& picture : pictures) old_pngs.push_back(png_rgb(picture, fw, fh));
        const std::vector<uint8_t> old_tar = tar_bytes(dir / ("qilin_capture_old-" + tag + ".tar"), old_pngs);
        for (const size_t limit : {CaptureFrames::kRawLimit, size_t{fw} * fh * 4 * 2 + 1}) {
            CaptureFrames frames(limit);
            std::vector<CaptureFrames::Kept> kept;
            for (const auto& picture : pictures) kept.push_back(frames.add(std::vector<uint8_t>(picture), fw, fh));
            const bool none_refused = frames.size() == pictures.size();
            const bool bounded = frames.raw_bytes() <= limit;
            std::vector<std::vector<uint8_t>> new_pngs;
            std::thread writer([&] { new_pngs = frames.take_pngs(); });  // (as the file thread does)
            writer.join();
            const std::vector<uint8_t> new_tar = tar_bytes(dir / ("qilin_capture_new-" + tag + ".tar"), new_pngs);
            const bool spilled = limit == CaptureFrames::kRawLimit
                                     ? kept == std::vector<CaptureFrames::Kept>(4, CaptureFrames::Kept::raw)
                                     : kept == std::vector<CaptureFrames::Kept>{CaptureFrames::Kept::raw, CaptureFrames::Kept::raw,
                                                                                CaptureFrames::Kept::first_encoded, CaptureFrames::Kept::encoded};
            check(none_refused && bounded && spilled && frames.empty() && frames.raw_bytes() == 0,
                  limit == CaptureFrames::kRawLimit ? "capture frames: all four 1080p pictures kept raw within the limit"
                                                    : "capture frames: past the raw limit the rest are encoded at once, said the first time");
            check(new_pngs == old_pngs && !old_tar.empty() && new_tar == old_tar,
                  limit == CaptureFrames::kRawLimit ? "capture frames: the PNGs made on the writer thread give the same archive bytes"
                                                    : "capture frames: with some encoded at once, the same archive bytes");
        }
        CaptureFrames refused;
        check(refused.add(std::vector<uint8_t>(15), 2, 2) == CaptureFrames::Kept::none &&
                  refused.add(std::vector<uint8_t>(16), 0, 4) == CaptureFrames::Kept::none && refused.empty(),
              "capture frames: what png_rgb would refuse isn't kept (no frame left out later)");
        // The main thread's time per capture: four PNGs made (before) against four pictures kept (now).
        double before_ms = 1e9, now_ms = 1e9;
        for (int round = 0; round < 3; ++round) {
            auto start = std::chrono::steady_clock::now();
            size_t made = 0;
            for (const auto& picture : pictures) made += png_rgb(picture, fw, fh).size();
            before_ms = std::min(before_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            std::vector<std::vector<uint8_t>> copies = pictures;  // (read back already, in the game: not timed)
            CaptureFrames frames;
            start = std::chrono::steady_clock::now();
            for (auto& copy : copies) frames.add(std::move(copy), fw, fh);
            now_ms = std::min(now_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            if (made == 0) before_ms = 0;
        }
        std::printf("note: four 1920x1080 F9 pictures on the presenting thread: %.2f ms encoded there, %.3f ms kept raw (best of 3)\n",
                    before_ms, now_ms);
    }
    std::error_code ec;
    std::filesystem::remove(file, ec);
    std::filesystem::remove(invalid, ec);
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
