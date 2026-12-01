#pragma once

#include "boot_gx.hpp"

#include <expected>

namespace qilin {

struct BootTexture {
    enum class Format : uint8_t { rgba8, cmpr, i4, rgb5a3, ia8, c4, c8, i8, ia4, rgb565, rgba8_tiles };
    enum class Wrap : uint8_t { clamp, repeat, mirror };
    std::span<const uint8_t> bytes;
    Format format = Format::rgba8;
    Wrap wrap_s = Wrap::clamp, wrap_t = Wrap::clamp;
    uint32_t width = 0, height = 0, mip_levels = 1;
    enum class Palette : uint8_t { ia8, rgb565, rgb5a3 };
    Palette palette_format = Palette::ia8;
    std::span<const uint8_t> palette;
};

struct BootQuad {
    struct Vertex {
        std::array<float, 4> position;
        std::array<float, 3> texture;
        std::array<uint8_t, 4> color, secondary;
        std::array<float, 3> projected_texture{};
        std::array<float, 3> indirect_texture{};
    };
    std::vector<Vertex> vertices;
    BootTexture texture, projected_texture;
    struct Indirect {
        BootTexture texture, mask;
        std::array<uint32_t, 3> matrix{};
        uint32_t scale = 0;
        uint32_t color_mix = 0;
        uint32_t mask_color = 0;
    } indirect;
    enum class Primitive { quads, triangles, strip };
    Primitive primitive = Primitive::quads;
    bool invalid_projected_texture = false;
    bool depth_test = false;
    bool depth_write = true;
    bool early_depth = false;
    bool depth_less = false;
    bool blend = true;
    bool additive = false;
    enum class Cull { none, front, back, both };
    Cull cull = Cull::none;
    uint32_t alpha_reference = 0;
    uint32_t texture_alpha_reference = 256;
    uint32_t texture_alpha_pass = 0;
    uint32_t destination_alpha = 256;  // 256 leaves the EFB alpha untouched.
    bool rgba6 = false;
    uint32_t fog_color = 0, fog_b = 0, fog_shift = 0;
    float fog_a = 0.f, fog_c = 0.f;
    bool perspective_fog = false;
    int32_t left = 0, top = 0, right = 0, bottom = 0;
};

std::size_t texture_size(BootTexture::Format format, uint32_t width, uint32_t height, uint32_t levels = 1);
std::vector<uint8_t> decode_cmpr(std::span<const uint8_t>, uint32_t width, uint32_t height);
std::vector<uint8_t> decode_i4(std::span<const uint8_t>, uint32_t width, uint32_t height);
std::vector<uint8_t> decode_rgb5a3(std::span<const uint8_t>, uint32_t width, uint32_t height);
std::vector<uint8_t> decode_ia8(std::span<const uint8_t>, uint32_t width, uint32_t height);
std::vector<uint8_t> decode_direct_texture(BootTexture::Format, std::span<const uint8_t>, uint32_t width, uint32_t height);
std::vector<uint8_t> decode_indexed_texture(const BootTexture&, std::span<const uint8_t>, uint32_t width, uint32_t height);

std::expected<void, const char*> decode_boot_quads(
    const BootGx&, const BootGx::Draw&, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1, BootQuad& result);
std::expected<BootQuad, const char*> decode_boot_quads(
    const BootGx&, const BootGx::Draw&, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1);

} // namespace qilin
