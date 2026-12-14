// PNG files of RGBA8 pictures (image.hpp).
#include "qilin/host/image.hpp"
#include "qilin/host/capture.hpp"

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace qilin::host {

namespace {

// SDL takes UTF-8 names (on Windows too: it widens them itself).
std::string utf8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

constexpr uint32_t kLargest = 16384;

// A PNG's size from its header (the signature, then IHDR's width and height), read before it's
// decoded: a picture too large is refused without decoding gigabytes for it first. False: no
// PNG header there (left to SDL to say what it is).
bool png_size(const char* file, uint32_t& width, uint32_t& height) {
    SDL_IOStream* io = SDL_IOFromFile(file, "rb");
    if (!io) return false;
    uint8_t b[24];
    const bool ok = SDL_ReadIO(io, b, sizeof b) == sizeof b && std::memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0 && std::memcmp(b + 12, "IHDR", 4) == 0;
    SDL_CloseIO(io);
    const auto be32 = [](const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; };
    if (ok) width = be32(b + 16), height = be32(b + 20);
    return ok;
}

}  // namespace

static size_t SDLCALL write_staged_png(void* context, const void* data, size_t size, SDL_IOStatus* status) {
    const auto written = std::fwrite(data, 1, size, static_cast<std::FILE*>(context));
    if (written != size) {
        *status = SDL_IO_STATUS_ERROR;
        SDL_SetError("Could not write complete PNG data");
    }
    return written;
}

static bool save_png_impl(const std::filesystem::path& file, uint32_t width, uint32_t height, const uint8_t* rgba, std::string& error, bool create) {
    if (width == 0 || height == 0 || width > kLargest || height > kLargest) return error = "an empty or too large picture", false;
    if (!rgba) return error = "missing picture pixels", false;
    SDL_Surface* s = SDL_CreateSurfaceFrom(static_cast<int>(width), static_cast<int>(height), SDL_PIXELFORMAT_RGBA32,
                                           const_cast<uint8_t*>(rgba), static_cast<int>(width * 4));
    if (!s) return error = SDL_GetError(), false;
    error.clear();
    bool encoded = false;
    const bool ok = create ? write_new_capture(file, [&](std::FILE* staged) {
        SDL_IOStreamInterface writer;
        SDL_INIT_INTERFACE(&writer);
        writer.write = write_staged_png;
        auto* stream = SDL_OpenIO(&writer, staged);
        encoded = stream && SDL_SavePNG_IO(s, stream, true) && std::ferror(staged) == 0;
        if (!encoded) error = SDL_GetError();
        return encoded;
    }) : SDL_SavePNG(s, utf8(file).c_str());
    if (!ok && error.empty()) error = create ? "Could not publish PNG: " + utf8(file) : SDL_GetError();
    SDL_DestroySurface(s);
    return ok;
}

bool save_png(const std::filesystem::path& file, uint32_t width, uint32_t height, const uint8_t* rgba, std::string& error) {
    return save_png_impl(file, width, height, rgba, error, false);
}

NewPng save_new_png(const std::filesystem::path& file, uint32_t width, uint32_t height, const uint8_t* rgba, std::string& error) {
    const auto exists = [&] {
        std::error_code ec;
        return std::filesystem::exists(std::filesystem::symlink_status(file, ec));
    };
    if (exists()) { error.clear(); return NewPng::kept; }
    if (save_png_impl(file, width, height, rgba, error, true)) return NewPng::written;
    if (exists()) { error.clear(); return NewPng::kept; }
    return NewPng::failed;
}

bool load_png(const std::filesystem::path& file, uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba, std::string& error) {
    const std::string name = utf8(file);
    if (uint32_t w = 0, h = 0; png_size(name.c_str(), w, h) && (w == 0 || h == 0 || w > kLargest || h > kLargest))
        return error = "an empty or too large picture (" + std::to_string(w) + "x" + std::to_string(h) + "; at most 16384 pixels each way)", false;
    SDL_Surface* loaded = SDL_LoadPNG(name.c_str());
    if (!loaded) return error = SDL_GetError(), false;
    SDL_Surface* s = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);  // (palettes, grey, RGB without alpha: all to RGBA8)
    SDL_DestroySurface(loaded);
    if (!s) return error = SDL_GetError(), false;
    const bool ok = s->w > 0 && s->h > 0 && uint32_t(s->w) <= kLargest && uint32_t(s->h) <= kLargest;
    if (ok) {
        width = uint32_t(s->w), height = uint32_t(s->h);
        rgba.resize(size_t{width} * height * 4);
        const auto* row = static_cast<const uint8_t*>(s->pixels);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(rgba.data() + size_t{y} * width * 4, row + size_t{y} * size_t(s->pitch), size_t{width} * 4);
    } else {
        error = "an empty or too large picture (at most 16384 pixels each way)";
    }
    SDL_DestroySurface(s);
    return ok;
}

}  // namespace qilin::host
