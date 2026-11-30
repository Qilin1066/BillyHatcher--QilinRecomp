// Exercise the same offscreen framebuffer path used by the boot probe.
#include "boot_vulkan.hpp"

#include <print>
#include <stdexcept>

namespace {
void check_indexed_draw_decoder() {
    qilin::BootGx gx;
    std::array<uint8_t, 1024> mem{};
    std::vector<uint8_t> fifo;
    const auto push_word = [](auto& bytes, uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8) bytes.push_back(static_cast<uint8_t>(value >> shift));
    };
    const auto cp = [&](uint8_t reg, uint32_t value) {
        fifo.insert(fifo.end(), {0x08, reg});
        push_word(fifo, value);
    };
    const auto bp = [&](uint8_t reg, uint32_t value) {
        fifo.push_back(0x61);
        push_word(fifo, (uint32_t{reg} << 24) | value);
    };
    const auto xf = [&](uint16_t reg, uint32_t value) {
        fifo.push_back(0x10);
        push_word(fifo, reg);
        push_word(fifo, value);
    };
    const auto submit = [&] {
        fifo.resize((fifo.size() + 31u) & ~std::size_t{31});
        for (auto byte : fifo)
            if (!gx.write(0xCC008000u, 1, byte, mem)) throw std::runtime_error("Synthetic GX register setup failed");
        fifo.clear();
    };
    if (!gx.write(0xCC003010u, 4, 32, mem) || !gx.write(0xCC000002u, 2, 0x11, mem))
        throw std::runtime_error("Synthetic GX FIFO setup failed");
    cp(0x30, (3u << 6) | (6u << 12));
    cp(0x50, 0x600);
    cp(0x60, 3);
    cp(0x70, 0x50F77009);
    cp(0xA0, 0x100);
    cp(0xA4, 0x180);
    bp(0, 0x4412);
    bp(0x28, 0x3CD040);
    for (auto reg : std::array<uint8_t, 4>{0x30, 0x31, 0x32, 0x33}) bp(reg, 7);
    bp(0x40, 0x17);
    bp(0x41, 0x4BC);
    bp(0x42, 0x110);
    bp(0x43, 0x41);
    bp(0x80, 0x90);
    bp(0x88, 0x1C07);
    bp(0x94, 0x18);
    bp(0xA1, 0x90);
    bp(0xA9, 0x1C07);
    bp(0xB5, 0x19);
    bp(0xC0, 0x08F8AF);
    bp(0xC1, 0x08F2F0);
    bp(0xC2, 0x080F8F);
    bp(0xC3, 0x08FF80);
    bp(0xF3, 0x3F0000);
    xf(0x1009, 1);
    xf(0x100C, 0x11223344);
    xf(0x1026, 1);
    xf(0x103F, 2);
    xf(0x1040, 0x282);
    xf(0x1041, 6);
    for (auto reg : std::array<uint16_t, 8>{0, 5, 10, 12, 17, 22, 24, 29}) xf(reg, 0x3F800000);
    xf(35, 0x40000000);
    submit();

    std::vector<uint8_t> position;
    for (float x : {0.25f, 0.5f, -0.5f}) push_word(position, std::bit_cast<uint32_t>(x));
    std::ranges::copy(position, mem.begin() + 0x100);
    mem[0x181] = 128;
    mem[0x183] = 64;
    constexpr qilin::BootGx::Draw draw{3, 4, 0x98};
    constexpr std::array<uint8_t, 12> packet{};
    const auto decoded = qilin::decode_boot_quads(gx, draw, packet, mem);
    if (!decoded || decoded->projected_texture.bytes.data() != mem.data() + 0x320 ||
        decoded->vertices[0].color != std::array<uint8_t, 4>{17, 34, 51, 68} ||
        decoded->vertices[0].texture != std::array{0.5f, 0.25f, 1.f} ||
        decoded->vertices[0].projected_texture != std::array{0.25f, 0.5f, 2.f})
        throw std::runtime_error("Indexed material-color or projected texgen decode was incorrect");

    xf(24, 0x7FC00000);
    submit();
    const auto invalid = qilin::decode_boot_quads(gx, draw, packet, mem);
    if (!invalid || !invalid->invalid_projected_texture || !invalid->projected_texture.bytes.empty())
        throw std::runtime_error("Invalid projected matrix did not preserve the base draw");

    cp(0x50, 0x5400);
    cp(0x60, 2);
    cp(0xA1, 0x200);
    cp(0xA2, 0x1A0);
    cp(0xB0, 32);
    cp(0xB1, 16);
    cp(0xB2, 8);
    cp(0xB4, 4);
    bp(0, 0x11);
    bp(0x40, 0x13);
    bp(0xF3, 0x3C00BF);
    xf(0x100E, 0x707);
    xf(0x1010, 1);
    xf(0x103F, 1);
    xf(0x1040, 0x280);
    for (auto reg : {0x400, 0x404, 0x408, 0x604, 0x607, 0x60F})
        xf(static_cast<uint16_t>(reg), 0x3F800000);
    xf(0x603, 0x808080FF);
    xf(0x60A, 0x3E800000);
    xf(0x60B, 0x3F000000);
    xf(0x60C, 0x3F000000);
    submit();

    std::ranges::copy(position, mem.begin() + 0x120);
    mem[0x248] = 0x3F;
    mem[0x249] = 0x80;
    std::ranges::copy(std::array<uint8_t, 4>{200, 100, 50, 210}, mem.begin() + 0x1B8);
    mem[0x195] = 128;
    mem[0x197] = 64;
    constexpr std::array<uint8_t, 12> lit_packet{1, 4, 3, 5, 1, 4, 3, 5, 1, 4, 3, 5};
    const auto check_lit = [&](qilin::BootGx::Draw lit_draw, std::span<const uint8_t> vertex_bytes) {
        const auto lit = qilin::decode_boot_quads(gx, lit_draw, vertex_bytes, mem);
        if (!lit || !lit->early_depth || lit->blend || lit->additive ||
            lit->vertices[0].color != std::array<uint8_t, 4>{100, 50, 25, 210} ||
            lit->vertices[0].texture != std::array{0.5f, 0.25f, 1.f})
            throw std::runtime_error("Indexed position, normal, color, UV or spotlight decode was incorrect");
    };
    check_lit({3, 4, 0x90}, lit_packet);
    check_lit({3, 4, 0x98}, lit_packet);

    cp(0x50, 0x7E00);
    cp(0x60, 3);
    submit();
    std::array<uint8_t, 24> wide_packet{};
    for (std::size_t i = 0; i < lit_packet.size(); ++i) wide_packet[2 * i + 1] = lit_packet[i];
    check_lit({3, 8, 0x98}, wide_packet);

    cp(0x50, 0x1400);
    cp(0x60, 2);
    cp(0x70, 0x50F76C87);
    xf(0x100C, 0xC86432D2);
    xf(0x100E, 0x706);
    xf(0x1010, 0);
    submit();
    std::ranges::copy(std::array<uint8_t, 6>{0, 64, 0, 128, 255, 128}, mem.begin() + 0x120);
    std::ranges::copy(std::array<uint8_t, 6>{0, 0, 0, 0, 64, 0}, mem.begin() + 0x240);
    constexpr std::array<uint8_t, 9> packed_packet{1, 4, 5, 1, 4, 5, 1, 4, 5};
    check_lit({3, 3, 0x98}, packed_packet);
    cp(0x60, 3);
    submit();
    constexpr std::array<uint8_t, 12> mixed_packet{1, 4, 0, 5, 1, 4, 0, 5, 1, 4, 0, 5};
    check_lit({3, 4, 0x98}, mixed_packet);

    cp(0x60, 2);
    cp(0x70, 0x50F77009);
    bp(0x40, 3);
    bp(0x41, 0x4BD);
    bp(0x43, 1);
    bp(0x88, 0x500000);
    xf(0x100E, 0x506);
    xf(0x604, 0);
    submit();
    std::ranges::copy(position, mem.begin() + 0x120);
    std::fill_n(mem.begin() + 0x240, 12, 0);
    mem[0x248] = 0x3F;
    mem[0x249] = 0x80;
    const auto directional = qilin::decode_boot_quads(gx, {3, 3, 0x90}, packed_packet, mem);
    if (!directional || !directional->depth_less || directional->depth_write ||
        !directional->blend || directional->destination_alpha != 16 ||
        directional->texture.format != qilin::BootTexture::Format::rgb5a3 ||
        directional->vertices[0].color != std::array<uint8_t, 4>{100, 50, 25, 210})
        throw std::runtime_error("Directional material light, RGB5A3 or read-only depth was decoded incorrectly");

    cp(0x50, 0xA200);
    cp(0x60, 1);
    cp(0x74, 0x41377009);
    bp(0, 0x4021);
    bp(0x40, 6);
    bp(0xC0, 0x08FFF2);
    bp(0xC1, 0x3B98F0);
    bp(0xE2, 128u << 12);
    bp(0xE2, 0x800000u);
    bp(0xE5, 0x800000u | (64u << 12));
    bp(0xE5, 0);
    bp(0xF6, 22u << 9);
    xf(0x1009, 2);
    for (auto reg : {0x100E, 0x100F, 0x1010, 0x1011}) xf(static_cast<uint16_t>(reg), 1);
    submit();
    const std::array<uint8_t, 112> direct_packet{};
    const auto compared = qilin::decode_boot_quads(gx, {4, 28, 0x84}, direct_packet, mem);
    if (!compared || compared->texture_alpha_reference != 64 || compared->texture_alpha_pass != 128 ||
        compared->cull != qilin::BootQuad::Cull::back)
        throw std::runtime_error("Texture alpha compare was decoded incorrectly across TEV banks");
}
} // namespace

int main() {
    try {
        check_indexed_draw_decoder();
        constexpr std::array<uint8_t, 32> cmpr_tile{
            0xF8, 0, 0, 0x1F, 0x1B, 0, 0, 0,
            0x07, 0xE0, 0, 0, 0, 0, 0, 0,
            0, 0x1F, 0xF8, 0, 0xC0, 0, 0, 0,
        };
        const auto decoded = qilin::decode_cmpr(cmpr_tile, 5, 5);
        const auto cmpr_pixel = [&](std::size_t x, std::size_t y) {
            const auto at = (y * 5 + x) * 4;
            return std::array{decoded[at], decoded[at + 1], decoded[at + 2], decoded[at + 3]};
        };
        if (decoded.size() != 100 || cmpr_pixel(2, 0) != std::array<uint8_t, 4>{159, 0, 95, 255} ||
            cmpr_pixel(4, 0) != std::array<uint8_t, 4>{0, 255, 0, 255} ||
            cmpr_pixel(0, 4) != std::array<uint8_t, 4>{127, 0, 127, 0})
            throw std::runtime_error("CMPR tile order, interpolation, or transparent color was incorrect");

        constexpr auto rgb5a3_format = qilin::BootTexture::Format::rgb5a3;
        std::array<uint8_t, 128> rgb5a3_tiles{};
        rgb5a3_tiles[0] = 0xA8;
        rgb5a3_tiles[32] = 0x4F;
        rgb5a3_tiles[33] = 0x08;
        rgb5a3_tiles[96] = 0x80;
        rgb5a3_tiles[97] = 0x1F;
        const auto import = qilin::decode_rgb5a3(rgb5a3_tiles, 5, 5);
        const auto pixel_5a3 = [&](std::size_t x, std::size_t y) {
            const auto at = 4 * (y * 5 + x);
            return std::array{import[at], import[at + 1], import[at + 2], import[at + 3]};
        };
        if (qilin::texture_size(rgb5a3_format, 5, 5, 3) != 192 ||
            pixel_5a3(0, 0) != std::array<uint8_t, 4>{82, 0, 0, 255} ||
            pixel_5a3(4, 0) != std::array<uint8_t, 4>{255, 0, 136, 146} ||
            pixel_5a3(4, 4) != std::array<uint8_t, 4>{0, 0, 255, 255})
            throw std::runtime_error("RGB5A3 tile packing, opacity or mip sizing was incorrect");

        qilin::BootVulkan host;
        std::vector<uint8_t> mem1(1024 * 1024);
        qilin::BootGx::EfbCopy copy{.x = 3, .y = 2, .width = 8, .height = 4, .destination = 32, .stride = 32,
            .to_xfb = true, .clear = true, .control = 0x4800, .y_scale = 256, .pixel_format = 0,
            .blend = 8, .depth_mode = 16, .clear_ar = 0xFF11, .clear_gb = 0x7FCD, .clear_z = 0x345678};
        const auto expect_copy = [&] {
            if (const auto* error = host.copy(copy, std::span{mem1}.first(4096))) throw std::runtime_error(error);
        };
        expect_copy();
        if (host.read_xfb_pixel(0, 0) != std::array<uint8_t, 4>{0, 0, 0, 255})
            throw std::runtime_error("XFB should hold the EFB contents from before the clear");

        copy.x = copy.y = 0;
        copy.clear = false;
        expect_copy();
        if (host.read_xfb_pixel(3, 2) != std::array<uint8_t, 4>{17, 127, 205, 255} ||
            host.read_xfb_pixel(2, 2) != std::array<uint8_t, 4>{0, 0, 0, 255})
            throw std::runtime_error("EFB clear did not preserve pixels outside the copy rectangle");

        qilin::BootQuad draw;
        draw.texture.width = draw.texture.height = 1;
        draw.left = draw.top = 32;
        draw.right = 608;
        draw.bottom = 496;
        std::array<uint8_t, 4> texel{160, 60, 20, 255};
        draw.texture.bytes = texel;
        for (const auto& point : std::array<std::array<float, 2>, 4>{{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}})
            draw.vertices.push_back({{point[0], point[1], 0.5f, 1.f}, {0.5f, 0.5f, 1.f},
                                     {128, 255, 255, 255}, {7, 10, 13, 0}});
        host.draw(draw);
        texel = {255, 255, 255, 0};
        host.draw(draw);
        texel = {160, 60, 20, 255};
        host.draw(draw);
        draw.alpha_reference = 120;
        texel = {0, 0, 255, 100};
        host.draw(draw);
        draw.alpha_reference = 0;
        draw.cull = qilin::BootQuad::Cull::front;
        texel = {0, 0, 255, 255};
        host.draw(draw);
        copy.width = 640;
        copy.height = 528;
        copy.stride = 1280;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(320, 264) != std::array<uint8_t, 4>{88, 70, 33, 255} ||
            host.read_xfb_pixel(1, 1) != std::array<uint8_t, 4>{0, 0, 0, 255})
            throw std::runtime_error("Textured quad, alpha test, culling or scissor did not match expected pixels");

        // RGBA6 stores a constant six-bit alpha, while RGB blends with TEV alpha.
        copy.pixel_format = 1;
        copy.clear = true;
        copy.blend = 24;
        copy.clear_ar = 0xA103;
        copy.clear_gb = 0x070B;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        copy.clear = false;
        draw.cull = qilin::BootQuad::Cull::none;
        draw.rgba6 = true;
        draw.destination_alpha = 16;
        draw.alpha_reference = 100;
        texel = {255, 0, 0, 128};
        for (auto& vertex : draw.vertices) {
            vertex.color = {255, 255, 255, 255};
            vertex.secondary = {};
        }
        host.draw(draw);
        draw.destination_alpha = 240;
        draw.alpha_reference = 128;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        const auto blended = host.read_xfb_pixel(320, 264);
        if (blended[0] < 125 || blended[0] > 128 || blended[1] != 2 || blended[2] != 4 || blended[3] != 16 ||
            host.read_xfb_pixel(1, 1) != std::array<uint8_t, 4>{0, 4, 8, 162})
            throw std::runtime_error("RGBA6 clear, source-alpha blending or constant destination alpha was incorrect");

        draw.alpha_reference = 0;
        draw.destination_alpha = 252;
        texel = {2, 2, 2, 255};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        constexpr std::array<uint8_t, 4> low{0, 0, 0, 255}, high{4, 4, 4, 255};
        if (host.read_xfb_pixel(320, 264) != low || host.read_xfb_pixel(321, 264) != high ||
            host.read_xfb_pixel(320, 265) != high || host.read_xfb_pixel(321, 265) != low)
            throw std::runtime_error("RGBA6 dither pattern did not match the expected pixels");

        copy.clear = true;
        copy.clear_z = 0xFFFFFFu;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        copy.clear = false;
        draw.primitive = qilin::BootQuad::Primitive::strip;
        draw.depth_test = true;
        draw.blend = false;
        draw.alpha_reference = 256;
        draw.destination_alpha = 16;
        draw.fog_a = 1.f;
        draw.fog_color = 0x10000FFu;
        texel = {255, 0, 0, 128};
        std::swap(draw.vertices[1], draw.vertices[3]);
        std::swap(draw.vertices[2], draw.vertices[3]);
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.25f;
        host.draw(draw);
        draw.fog_color = 0;
        texel = {0, 255, 0, 255};
        draw.cull = qilin::BootQuad::Cull::back;
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.125f;
        host.draw(draw);
        draw.cull = qilin::BootQuad::Cull::none;
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.75f;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        const auto fogged_a = host.read_xfb_pixel(160, 220);
        const auto fogged_b = host.read_xfb_pixel(480, 300);
        if (fogged_a != std::array<uint8_t, 4>{190, 0, 60, 16} || fogged_b != fogged_a)
            throw std::runtime_error("Strip winding, linear fog, opaque alpha or depth ordering was incorrect");

        draw.texture.format = qilin::BootTexture::Format::cmpr;
        draw.texture.wrap_s = draw.texture.wrap_t = qilin::BootTexture::Wrap::repeat;
        draw.texture.width = draw.texture.height = 4;
        draw.texture.mip_levels = 3;
        std::array<uint8_t, 96> mip_chain{};
        mip_chain[0] = 0xF8;
        mip_chain[32] = 0xF8;
        mip_chain[65] = 0x1F;
        draw.texture.bytes = mip_chain;
        for (auto& vertex : draw.vertices) {
            vertex.position[2] = 0.125f;
            vertex.texture = {vertex.position[0] * 1024.f, vertex.position[1] * 1024.f, 1.f};
        }
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(320, 264) != std::array<uint8_t, 4>{0, 0, 255, 16})
            throw std::runtime_error("CMPR mip selection did not use the uploaded last level");

        // A late alpha test must suppress both depth and the constant-alpha replay.
        draw.texture.bytes = texel;
        draw.texture.format = qilin::BootTexture::Format::rgba8;
        draw.texture.width = draw.texture.height = draw.texture.mip_levels = 1;
        draw.alpha_reference = 120;
        draw.destination_alpha = 80;
        draw.blend = true;
        texel = {255, 0, 0, 80};
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.03125f;
        host.draw(draw);
        texel = {255, 0, 0, 128};
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.0625f;
        host.draw(draw);
        draw.destination_alpha = 160;
        texel = {0, 255, 0, 128};
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.09375f;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        const auto blend = host.read_xfb_pixel(320, 264);
        if (blend[0] != 128 || blend[1] != 0 || blend[2] < 126 || blend[2] > 128 || blend[3] != 81)
            throw std::runtime_error("Blended strip's late alpha test or depth-tested alpha replay was incorrect");

        std::array<uint8_t, 128> i4_tiles{};
        i4_tiles[0] = 0x1F;
        i4_tiles[32] = 0x80;
        i4_tiles[64] = 0x20;
        i4_tiles[96] = 0xC0;
        const auto intensity = qilin::decode_i4(i4_tiles, 9, 9);
        if (intensity.size() != 9 * 9 * 4 || intensity[0] != 17 || intensity[3] != 17 || intensity[4] != 255 ||
            intensity[8 * 4] != 136 || intensity[8 * 9 * 4] != 34 || intensity[(8 * 9 + 8) * 4] != 204)
            throw std::runtime_error("I4 tile or nibble order did not match the expected layout");

        std::array<uint8_t, 32> mask{};
        for (unsigned row = 0; row < 8; ++row) mask[row * 4 + 2] = mask[row * 4 + 3] = 0xFF;
        draw.projected_texture = {.bytes = mask, .format = qilin::BootTexture::Format::i4, .width = 8, .height = 8};
        draw.blend = false;
        draw.alpha_reference = 256;
        draw.destination_alpha = 16;
        texel = {255, 0, 0, 255};
        for (auto& vertex : draw.vertices) {
            vertex.position[2] = 0.015625f;
            vertex.projected_texture = {1.f + vertex.position[0], 1.f, 2.f};
        }
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 264) != std::array<uint8_t, 4>{255, 0, 0, 16} ||
            host.read_xfb_pixel(480, 264) != std::array<uint8_t, 4>{0, 0, 0, 16})
            throw std::runtime_error("Projected I4 texture did not darken the expected half of the strip");

        copy.clear = true;
        copy.clear_ar = copy.clear_gb = 0;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        copy.clear = false;
        draw.projected_texture = {};
        draw.primitive = qilin::BootQuad::Primitive::triangles;
        draw.blend = draw.additive = draw.depth_less = true;
        draw.rgba6 = false;
        draw.alpha_reference = 120;
        draw.destination_alpha = 64;
        const auto strip = draw.vertices;
        draw.vertices = {strip[0], strip[1], strip[2], strip[2], strip[1], strip[3]};
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.25f;
        texel = {64, 0, 0, 128};
        host.draw(draw);

        draw.destination_alpha = 192;
        texel = {0, 0, 64, 128};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{32, 0, 0, 65})
            throw std::runtime_error("Equal-depth additive triangles changed RGB or destination alpha");

        for (auto& vertex : draw.vertices) vertex.position[2] = 0.0625f;
        texel = {0, 0, 64, 80};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{32, 0, 0, 65})
            throw std::runtime_error("Alpha-rejected additive triangles changed RGB or destination alpha");

        for (auto& vertex : draw.vertices) vertex.position[2] = 0.125f;
        draw.destination_alpha = 128;
        texel = {0, 64, 0, 128};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{32, 32, 0, 130})
            throw std::runtime_error("Passing additive triangles did not retain RGB and update destination alpha");

        draw.additive = draw.blend = false;
        draw.early_depth = true;
        draw.destination_alpha = 192;
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.0625f;
        texel = {0, 0, 64, 80};
        host.draw(draw);
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.09375f;
        texel = {0, 0, 64, 128};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{32, 32, 0, 130})
            throw std::runtime_error("Early depth did not retain depth from the alpha-rejected fragment");

        for (auto& vertex : draw.vertices) vertex.position[2] = 0.03125f;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{0, 0, 64, 195})
            throw std::runtime_error("Passing early-depth draw did not replace RGB and destination alpha");

        draw.early_depth = false;
        draw.blend = true;
        draw.destination_alpha = 64;
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.015625f;
        texel = {64, 0, 0, 128};
        host.draw(draw);
        draw.destination_alpha = 128;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{32, 0, 32, 65})
            throw std::runtime_error("Strict-less source-alpha blending or destination alpha was incorrect");

        draw.primitive = qilin::BootQuad::Primitive::strip;
        draw.vertices = strip;
        draw.depth_less = draw.depth_write = false;
        draw.destination_alpha = 256;
        draw.alpha_reference = 256;
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.0078125f;
        texel = {0, 64, 0, 128};
        host.draw(draw);
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.01171875f;
        texel = {64, 0, 0, 128};
        host.draw(draw);
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.0625f;
        texel = {0, 0, 255, 255};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{40, 16, 8, 65})
            throw std::runtime_error("RGB-only blended strips failed to preserve depth or destination alpha");

        draw.depth_less = true;
        draw.destination_alpha = 128;
        draw.alpha_reference = 120;
        std::array<uint8_t, 32> rgb5a3{};
        for (std::size_t i = 0; i < rgb5a3.size(); i += 2) rgb5a3[i] = 0xA8;
        draw.texture = {.bytes = rgb5a3, .format = qilin::BootTexture::Format::rgb5a3, .width = 4, .height = 4};
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.015625f;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{40, 16, 8, 65})
            throw std::runtime_error("Strict read-only depth admitted an equal-depth RGB5A3 draw");
        for (auto& vertex : draw.vertices) vertex.position[2] = 0.01171875f;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{82, 0, 0, 130})
            throw std::runtime_error("RGB5A3 blend or constant alpha upload did not reach the framebuffer");

        copy.x = 3;
        copy.y = 2;
        copy.width = 8;
        copy.height = 4;
        copy.destination = 32;
        copy.stride = 32;
        copy.control = 0x4800;
        copy.clear = true;
        copy.clear_ar = 0x80FC;
        copy.clear_gb = 0;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        copy.y = 6;
        copy.clear_ar = 0xFC00;
        copy.clear_gb = 0xFC00;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);

        copy.y = 2;
        copy.height = 8;
        copy.destination = 128;
        copy.stride = 96;
        copy.control = 0x853;
        copy.to_xfb = false;
        copy.clear_gb = 0x00FC;
        copy.filter_low = (16u << 6) | (32u << 12);
        copy.filter_high = 16u << 6;
        std::fill_n(mem1.begin() + 128, 160, 0xAA);
        if (!host.copy(copy, std::span{mem1}.first(287)))
            throw std::runtime_error("RGB5A3 copy accepted a truncated destination");
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        const auto copy_word = [&](std::size_t at) { return (uint32_t{mem1[at]} << 8) | mem1[at + 1]; };
        if (copy_word(128) != 0x4F00 || copy_word(160) != 0x4F00 || copy_word(152) != 0x4B30 ||
            copy_word(192) != 0xAAAA || copy_word(224) != 0x9EE0 || copy_word(248) != 0x83E0)
            throw std::runtime_error("RGB5A3 copy filter, guest tile order, stride or clear timing was incorrect");

        copy.to_xfb = true;
        copy.clear = false;
        copy.control = 0x4000;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(0, 0) != std::array<uint8_t, 4>{0, 0, 255, 255})
            throw std::runtime_error("RGB5A3 copy did not clear the framebuffer after transfer");

        copy.x = copy.y = 0;
        copy.width = 640;
        copy.height = 528;
        copy.stride = 1280;
        copy.clear = true;
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        copy.clear = false;
        draw.depth_test = draw.depth_less = false;
        draw.alpha_reference = 0;
        draw.texture_alpha_reference = 128;
        draw.texture_alpha_pass = 128;
        draw.destination_alpha = 64;
        draw.texture = {.bytes = texel, .width = 1, .height = 1};
        for (auto& vertex : draw.vertices) vertex.color = {0, 0, 0, 0};
        texel = {64, 0, 0, 128};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{0, 0, 255, 255})
            throw std::runtime_error("TEV alpha comparison admitted an equal texture alpha");
        texel[3] = 255;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{32, 0, 127, 65})
            throw std::runtime_error("TEV alpha comparison or direct texture color did not reach the framebuffer");

        const auto& props = host.properties();
        std::println("Vulkan {}.{}.{} on {}: RGBA6, triangle strip depth and fog, CMPR mips, projected I4, additive triangles, read-only and early depth, RGB5A3 copies, and XFB readback passed.",
            VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
            VK_API_VERSION_PATCH(props.apiVersion), props.deviceName);
        return 0;
    } catch (const std::exception& error) {
        std::println(stderr, "{}", error.what());
        return 1;
    }
}
