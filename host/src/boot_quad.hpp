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
    bool cull_front = false;
    uint32_t alpha_reference = 0;
    uint32_t destination_alpha = 256;  // 256 leaves the EFB alpha untouched.
    bool rgba6 = false;
    uint32_t width = 0, height = 0;
    int32_t left = 0, top = 0, right = 0, bottom = 0;
};

std::size_t cmpr_size(uint32_t width, uint32_t height);
std::vector<uint8_t> decode_cmpr(std::span<const uint8_t>, uint32_t width, uint32_t height);

std::expected<BootQuad, const char*> decode_boot_quads(
    const BootGx&, const BootGx::Draw&, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1);

} // namespace qilin
