#pragma once

#include "boot_gx.hpp"

#include <expected>

namespace qilin {

struct BootQuad {
    struct Vertex {
        std::array<float, 4> position;
        std::array<float, 3> texture;
        std::array<uint8_t, 4> color, secondary;
    };
    std::vector<Vertex> vertices;
    std::span<const uint8_t> texture;
    bool cmpr = false;
    bool triangle_strip = false;
    enum class Wrap : uint8_t { clamp, repeat, mirror };
    Wrap wrap_s = Wrap::clamp, wrap_t = Wrap::clamp;
    bool depth_test = false;
    bool blend = true;
    uint32_t mip_levels = 1;
    enum class Cull { none, front, back, both };
    Cull cull = Cull::none;
    uint32_t alpha_reference = 0;
    uint32_t destination_alpha = 256;  // 256 leaves the EFB alpha untouched.
    bool rgba6 = false;
    uint32_t fog_color = 0, fog_b = 0, fog_shift = 0;
    float fog_a = 0.f, fog_c = 0.f;
    bool perspective_fog = false;
    uint32_t width = 0, height = 0;
    int32_t left = 0, top = 0, right = 0, bottom = 0;
};

std::size_t cmpr_size(uint32_t width, uint32_t height, uint32_t levels = 1);
std::vector<uint8_t> decode_cmpr(std::span<const uint8_t>, uint32_t width, uint32_t height);

std::expected<BootQuad, const char*> decode_boot_quads(
    const BootGx&, const BootGx::Draw&, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1);

} // namespace qilin
