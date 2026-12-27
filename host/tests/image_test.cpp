#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "qilin/host/image.hpp"

#include <SDL3/SDL.h>

int main() {
    namespace fs = std::filesystem;
    using namespace qilin::host;
    auto root = fs::temp_directory_path() / ("qilin-image-test-" + std::to_string(std::random_device{}()));
    fs::create_directory(root);
    const std::array<uint8_t, 8> original{1, 2, 3, 4, 5, 6, 7, 8}, replacement{8, 7, 6, 5, 4, 3, 2, 1};
    const auto png = root / "sample.png";
    std::string error;
    unsigned failures = 0;
    const auto check = [&](bool ok, const char* message) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", message);
        if (!ok) {
            std::fprintf(stderr, "%s\n", error.c_str());
            ++failures;
        }
    };
    const auto matches = [&](const fs::path& file, const auto& expected) {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> pixels;
        return load_png(file, w, h, pixels, error) && w == 2 && h == 1 &&
               pixels == std::vector<uint8_t>(expected.begin(), expected.end());
    };

    check(save_png(png, 2, 1, original.data(), error) && matches(png, original), "RGBA PNG round trip");
    auto malformed = png.native();
    malformed.push_back(fs::path::value_type{});
    malformed += fs::path(".bad").native();
    uint32_t w = 6, h = 7;
    std::vector<uint8_t> pixels{8};
    const bool rejected = !load_png(malformed, w, h, pixels, error) && w == 6 && h == 7 && pixels == std::vector<uint8_t>{8};
    check(rejected, "an embedded NUL cannot make PNG loading use another file");
    check(save_new_png(malformed, 2, 1, replacement.data(), error) == NewPng::failed,
          "an embedded NUL cannot make dump publication report an unrelated file");
    check(matches(png, original), "the original PNG is unchanged");

    // The fast reader against SDL's own, on every filter, in RGB and RGBA, whole and damaged.
    const auto by_sdl = [&](const fs::path& file, uint32_t& sw, uint32_t& sh) {
        std::vector<uint8_t> all;
        SDL_Surface* read = SDL_LoadPNG(file.string().c_str());
        SDL_Surface* as = read ? SDL_ConvertSurface(read, SDL_PIXELFORMAT_RGBA32) : nullptr;
        if (as) {
            sw = uint32_t(as->w), sh = uint32_t(as->h);
            for (int y = 0; y < as->h; ++y) {
                const auto* row = static_cast<const uint8_t*>(as->pixels) + size_t(y) * size_t(as->pitch);
                all.insert(all.end(), row, row + size_t(as->w) * 4);
            }
        }
        SDL_DestroySurface(as);
        SDL_DestroySurface(read);
        return all;
    };
    std::minstd_rand noise(5);
    for (const size_t channels : {size_t{3}, size_t{4}}) {
        constexpr uint32_t kW = 37, kH = 23;
        std::vector<uint8_t> raw;
        for (uint32_t y = 0; y < kH; ++y) {
            raw.push_back(uint8_t((y + 4) % 5));  // (the first row's is Paeth's)
            for (size_t i = 0; i < kW * channels; ++i) raw.push_back(uint8_t(noise() >> 8));
        }
        std::vector<uint8_t> made{137, 80, 78, 71, 13, 10, 26, 10};
        const auto put32 = [&](uint32_t v) { for (int i = 24; i >= 0; i -= 8) made.push_back(uint8_t(v >> i)); };
        const auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
            put32(uint32_t(data.size()));
            const size_t from = made.size();
            made.insert(made.end(), type, type + 4);
            made.insert(made.end(), data.begin(), data.end());
            uint32_t crc = SDL_crc32(0, made.data() + from, made.size() - from);
            put32(crc);
        };
        chunk("IHDR", {0, 0, 0, uint8_t(kW), 0, 0, 0, uint8_t(kH), 8, uint8_t(channels == 4 ? 6 : 2), 0, 0, 0});
        std::vector<uint8_t> z{0x78, 0x01, 1, uint8_t(raw.size()), uint8_t(raw.size() >> 8), uint8_t(~raw.size()), uint8_t(~raw.size() >> 8)};
        z.insert(z.end(), raw.begin(), raw.end());
        uint32_t a = 1, b = 0;
        for (const uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
        for (const uint32_t v : {b >> 8, b, a >> 8, a}) z.push_back(uint8_t(v));
        const auto half = z.begin() + 400;
        chunk("IDAT", {z.begin(), half});
        chunk("IDAT", {half, z.end()});
        chunk("IEND", {});
        const auto file = root / (channels == 4 ? "rgba.png" : "rgb.png");
        const auto put = [&](const fs::path& to, const std::vector<uint8_t>& data) {
            std::ofstream(to, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
        };
        put(file, made);
        uint32_t sw = 0, sh = 0, lw = 0, lh = 0;
        std::vector<uint8_t> got;
        const auto expected = by_sdl(file, sw, sh);
        check(load_png(file, lw, lh, got, error) && lw == kW && lh == kH && sw == kW && got == expected,
              channels == 4 ? "every filter, RGBA, as SDL reads it" : "every filter, RGB, as SDL reads it");
    }
    {   // Packed: long and short copies, noise and flat parts.
        constexpr uint32_t kW = 301, kH = 211;
        std::vector<uint8_t> picture(size_t{kW} * kH * 4);
        for (size_t i = 0; i < picture.size(); ++i)
            picture[i] = i < 60000 ? uint8_t(noise() >> 9) : i < 120000 ? uint8_t(i / 4 % 7) : i < 180000 ? uint8_t(i >> 9) : uint8_t{9};
        const auto file = root / "packed.png", bad = root / "bad.png";
        uint32_t lw = 0, lh = 0;
        std::vector<uint8_t> got;
        check(save_png(file, kW, kH, picture.data(), error) && load_png(file, lw, lh, got, error) && got == picture, "a packed picture");
        std::vector<char> whole(static_cast<size_t>(fs::file_size(file)));
        std::ifstream(file, std::ios::binary).read(whole.data(), std::streamsize(whole.size()));
        bool sane = true;
        for (int round = 0; round < 60; ++round) {  // (whatever comes of it: no crash, and never pixels of another size)
            auto damaged = whole;
            if (round % 3 == 0) damaged.resize(33 + noise() % (damaged.size() - 33));
            else for (int n = 0; n < 1 + round % 4; ++n) damaged[33 + noise() % (round < 30 ? 200 : damaged.size() - 33)] = char(noise() >> 7);
            std::ofstream(bad, std::ios::binary).write(damaged.data(), std::streamsize(damaged.size()));
            got.assign(1, 0);
            if (load_png(bad, lw, lh, got, error)) sane = sane && got.size() == picture.size();
        }
        check(sane, "damaged pictures do no harm");
    }

#ifdef _WIN32
    auto unpaired = root / fs::path(std::wstring(1, wchar_t{0xD800}) + L".png");
    check(save_png(unpaired, 2, 1, original.data(), error) && matches(unpaired, original),
          "native UTF-16 filenames are used directly for both writing and reading");
#endif
#if defined(_WIN32)
    {
        const auto deep = root / std::wstring(180, L'a') / std::wstring(180, L'b');
        auto native_dir = deep;
        native_dir.make_preferred();
        const fs::path extended(L"\\\\?\\" + native_dir.native());
        const auto image = deep / fs::path(u8"long-\u4fdd\u5b58.png");
        std::error_code setup;
        fs::create_directories(extended, setup);
        const std::vector<uint8_t> sample{17, 34, 51, 127};
        std::vector<uint8_t> came;
        std::string why;
        uint32_t loaded_width = 0, loaded_height = 0;
        const bool roundtrip = !setup && save_png(image, 1, 1, sample.data(), why) &&
            load_png(image, loaded_width, loaded_height, came, why) && loaded_width == 1 && loaded_height == 1 && came == sample;
        if (!roundtrip) std::fprintf(stderr, "long PNG: %s\n", why.c_str());
        check(roundtrip, "PNG round trip past the Windows path limit");
        fs::remove_all(extended.parent_path(), setup);
    }
#endif
    fs::remove_all(root);
    return failures != 0;
}
