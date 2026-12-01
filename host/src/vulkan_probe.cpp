// Exercise the same offscreen framebuffer path used by the boot probe.
#include "boot_vulkan.hpp"

#include <cmath>
#include <print>
#include <stdexcept>
#include <string_view>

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

    cp(0x30, (3u << 6) | (6u << 12) | (3u << 18));
    cp(0x50, 0x5400);
    cp(0x60, 2);
    bp(0, 0x10413);
    bp(6, 0xC00200);
    bp(7, 0xD00000);
    bp(0x11, 0x270);
    bp(0x27, 0x12);
    bp(0x28, 0x3C9040);
    bp(0x40, 3);
    bp(0x88, 0x1C07);
    bp(0x81, 0x90);
    bp(0x89, 0x1C07);
    bp(0x95, 0x19);
    bp(0x82, 0x90);
    bp(0x8A, 0x300000);
    bp(0x96, 0x1A);
    bp(0xC0, 0x08F8AF);
    bp(0xC1, 0x08F2F0);
    bp(0xC2, 0x0808EF);
    bp(0xF6, 4u << 14);
    xf(24, 0x3F800000);
    xf(0x1009, 1);
    xf(0x100E, 0x507);
    xf(0x103F, 3);
    xf(0x1042, 0x280);
    submit();
    for (auto opcode : {uint8_t{0x90}, uint8_t{0x98}}) {
        const auto indirect = qilin::decode_boot_quads(gx, {3, 4, opcode}, lit_packet, mem);
        if (!indirect) throw std::runtime_error(indirect.error());
        if (indirect->indirect.texture.bytes.data() != mem.data() + 0x340 ||
            indirect->indirect.texture.format != qilin::BootTexture::Format::ia8 ||
            indirect->indirect.matrix != std::array{0xC00200u, 0xD00000u, 0u} ||
            indirect->indirect.color_mix != 0x808080u ||
            indirect->vertices[0].projected_texture != std::array{0.25f, 0.5f, 2.f} ||
            indirect->vertices[0].indirect_texture != std::array{0.5f, 0.25f, 1.f})
            throw std::runtime_error("GX indirect registers or independent texture coordinates were decoded incorrectly");
    }

    bp(0, 0x10813);
    bp(0x29, 0x3D3);
    bp(0x40, 0x13);
    bp(0x41, 0x4BC);
    bp(0x43, 0x41);
    bp(0x83, 0x90);
    bp(0x8B, 0x300000);
    bp(0x97, 0x1B);
    bp(0xC4, 0x0CEF90);
    bp(0xC5, 0x08FF80);
    bp(0xE2, 0x800020);
    bp(0xF7, 17u << 4);
    submit();
    const auto masked = qilin::decode_boot_quads(gx, draw, lit_packet, mem);
    if (!masked) throw std::runtime_error(masked.error());
    if (masked->indirect.mask.bytes.data() != mem.data() + 0x360 ||
        masked->indirect.mask_color != 0x202020u || !masked->early_depth || masked->blend)
        throw std::runtime_error("GX indirect mask or early depth state was decoded incorrectly");

    cp(0x50, 0x4400);
    bp(0, 0x11);
    bp(0x40, 3);
    bp(0x41, 0x43D);
    bp(0x43, 1);
    xf(0x100A, 0x80);
    xf(0x100E, 0x705);
    xf(0x1010, 0x403);
    xf(0x103F, 1);
    submit();
    constexpr std::array<uint8_t, 9> additive_packet{1, 3, 5, 1, 3, 5, 1, 3, 5};
    const auto ambient_alpha = qilin::decode_boot_quads(gx, {3, 3, 0x98}, additive_packet, mem);
    if (!ambient_alpha) throw std::runtime_error(ambient_alpha.error());
    if (!ambient_alpha->additive || !ambient_alpha->depth_less || ambient_alpha->depth_write ||
        ambient_alpha->vertices[0].color != std::array<uint8_t, 4>{200, 100, 50, 105})
        throw std::runtime_error("Ambient-only alpha or read-only additive depth was decoded incorrectly");

    cp(0x50, 0xA200);
    cp(0x60, 1);
    bp(0, 0x421);
    bp(0x28, 0x080040);
    bp(0xC2, 0x08FAC0);
    xf(0x1009, 2);
    xf(0x100E, 1);
    xf(0x1010, 1);
    submit();
    const auto flare = qilin::decode_boot_quads(gx, {4, 28, 0x84}, direct_packet, mem);
    if (!flare) throw std::runtime_error(flare.error());
    if (!flare->additive || !flare->depth_test || !flare->depth_less || flare->depth_write)
        throw std::runtime_error("Additive flare quad did not select a read-only strict depth test");
    bp(0x40, 0xF);
    submit();
    const auto unoccluded = qilin::decode_boot_quads(gx, {4, 28, 0x84}, direct_packet, mem);
    if (!unoccluded) throw std::runtime_error(unoccluded.error());
    if (!unoccluded->additive || unoccluded->depth_test || unoccluded->depth_write)
        throw std::runtime_error("Always-pass additive quad unexpectedly enabled a depth test");

    cp(0x30, 9u << 6);
    cp(0x50, 0x2201);
    cp(0x60, 2);
    cp(0x77, 0x41377009);
    cp(0xB4, 8);
    bp(0, 0x11);
    bp(0x40, 3);
    bp(0x41, 0x4AD);
    bp(0xF3, 0x3F0000);
    xf(0x1009, 1);
    xf(0x101A, 0x43A00000);
    xf(0x101D, 0x43A00000);
    xf(0x1020, 0x3F800000);
    for (auto reg : {15, 36, 41}) xf(static_cast<uint16_t>(reg), 0x3F800000);
    submit();
    const std::array<uint8_t, 8> float_uv{0x3F, 0, 0, 0, 0x3E, 0x80, 0, 0};
    std::ranges::copy(float_uv, mem.begin() + 0x190);
    std::array<uint8_t, 72> matrix_packet{};
    matrix_packet[18] = 3;
    for (std::size_t i = 17; i < matrix_packet.size(); i += 18) matrix_packet[i] = 2;
    const auto per_vertex = qilin::decode_boot_quads(gx, {4, 18, 0x87}, matrix_packet, mem);
    if (!per_vertex) throw std::runtime_error(per_vertex.error());
    if (per_vertex->destination_alpha != 256 || !per_vertex->depth_test || per_vertex->depth_write ||
        std::abs(per_vertex->vertices[1].position[0] - per_vertex->vertices[0].position[0] - 1.f) > 0.000001f ||
        per_vertex->vertices[1].texture != std::array{0.5f, 0.25f, 1.f})
        throw std::runtime_error("GX position-matrix and float UV indices did not select independent arrays");

    cp(0x50, 0x2200);
    cp(0x70, 0x41377009);
    bp(0x41, 0x43D);
    bp(0xF3, 0x3CFF08);
    submit();
    std::array<uint8_t, 68> uv_packet{};
    for (std::size_t i = 16; i < uv_packet.size(); i += 17) uv_packet[i] = 2;
    const auto indexed_uv = qilin::decode_boot_quads(gx, {4, 17, 0x80}, uv_packet, mem);
    if (!indexed_uv) throw std::runtime_error(indexed_uv.error());
    if (!indexed_uv->additive || indexed_uv->alpha_reference != 8 ||
        indexed_uv->vertices[0].texture != std::array{0.5f, 0.25f, 1.f})
        throw std::runtime_error("GX indexed UV without matrix or GREATER alpha reference was decoded incorrectly");

    cp(0x60, 0);
    cp(0x74, 0x41377009);
    bp(0, 0x4010);
    bp(0x28, 0x080000);
    bp(0x40, 0x03);
    bp(0x41, 0x4BD);
    bp(0x42, 0x110);
    bp(0xC0, 0x08FFFA);
    bp(0xC1, 0x08FFD0);
    bp(0xF3, 0x3C0000);
    xf(0x103F, 0);
    submit();
    std::array<uint8_t, 64> color_packet{};
    color_packet[12] = 0x20;
    color_packet[13] = 0x40;
    color_packet[14] = 0x60;
    color_packet[15] = 0x80;
    auto color = *invalid;
    color.vertices.reserve(8);
    const auto* vertex_storage = color.vertices.data();
    if (const auto reused = qilin::decode_boot_quads(gx, {4, 16, 0x84}, color_packet, mem, color); !reused)
        throw std::runtime_error(reused.error());
    if (!color.depth_test || !color.depth_less || color.depth_write || !color.blend ||
        color.destination_alpha != 16 || color.texture.width != 1 ||
        color.vertices[0].color != std::array<uint8_t, 4>{0x20, 0x40, 0x60, 0x80})
        throw std::runtime_error("GX untextured color quad lost vertex color or read-only depth state");
    if (color.vertices.data() != vertex_storage || color.invalid_projected_texture)
        throw std::runtime_error("GX decoder did not reuse storage and reset draw state");

    cp(0x60, 1);
    cp(0x70, 0x50F77009);
    bp(0, 0x4011);
    bp(0x28, 0x080040);
    bp(0x30, 7);
    bp(0x31, 7);
    bp(0x40, 0xF);
    bp(0x88, 0x801C07);
    bp(0x94, 0x18);
    bp(0x98, 1u);
    bp(0x64, 0x1Au);
    bp(0x65, (1u << 10) | 1u);
    bp(0xC0, 0x08F8AF);
    bp(0xC1, 0x08F2F0);
    xf(0x1012, 0);
    xf(0x1018, 9u << 6);
    xf(0x103F, 1);
    xf(0x1040, 0x280);
    mem[0x340] = 0xFF;
    mem[0x341] = 0xE0;
    submit();
    std::array<uint8_t, 80> signed_uv{};
    signed_uv[16] = 0xFF;
    signed_uv[17] = 0x80;
    signed_uv[18] = 1;
    const auto menu = qilin::decode_boot_quads(gx, {4, 20, 0x80}, signed_uv, mem);
    if (!menu) throw std::runtime_error(menu.error());
    if (menu->alpha_reference != 0 || menu->cull != qilin::BootQuad::Cull::back ||
        menu->texture.format != qilin::BootTexture::Format::c4 ||
        menu->texture.palette.size() != 32 || menu->texture.palette[1] != 0xE0 ||
        menu->vertices[0].texture != std::array{-0.5f, 1.f, 1.f})
        throw std::runtime_error("GX menu quad did not decode signed direct UVs and its uploaded C4 palette");
}
} // namespace

int main(int argc, char** argv) {
    try {
        const bool stencil_fallback = argc == 2 && std::string_view{argv[1]} == "--stencil-fallback";
        if (argc != 1 && !stencil_fallback) {
            std::println(stderr, "usage: qilin-vulkan [--stencil-fallback]");
            return 2;
        }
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

        qilin::BootVulkan host({}, !stencil_fallback);
        std::vector<uint8_t> mem1(2 * 1024 * 1024);
        qilin::BootGx::EfbCopy copy{.x = 3, .y = 2, .width = 8, .height = 4, .destination = 32, .stride = 32,
            .to_xfb = true, .clear = true, .control = 0x4800, .y_scale = 256, .pixel_format = 0,
            .blend = 8, .depth_mode = 16, .clear_ar = 0xFF11, .clear_gb = 0x7FCD, .clear_z = 0x345678};
        const auto expect_copy = [&] {
            if (const auto* error = host.copy(copy, std::span{mem1}.first(4096))) throw std::runtime_error(error);
        };
        expect_copy();
        if (host.read_efb_depth(3, 2) != 0x345678u || host.read_efb_depth(2, 2) != 0xFFFFFFu ||
            host.read_efb_depth(640, 0) != 0)
            throw std::runtime_error("EFB depth peek did not return the cleared, untouched or out-of-bounds value");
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
        if (host.read_efb_depth(160, 220) != 0x400000u)
            throw std::runtime_error("EFB depth peek did not return the rendered fragment depth");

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

        draw.texture_alpha_reference = 256;
        draw.destination_alpha = 256;
        texel = {0, 80, 0, 255};
        constexpr std::array<uint8_t, 16> captured{100, 0, 0, 255, 0, 0, 96, 255,
                                                   20, 0, 10, 255, 40, 0, 160, 255};
        draw.projected_texture = {.bytes = captured, .width = 2, .height = 2};
        std::array<uint8_t, 32> displacement{};
        displacement[0] = 136;
        displacement[1] = 128;
        draw.indirect.texture = {.bytes = displacement, .format = qilin::BootTexture::Format::ia8, .width = 1, .height = 1};
        draw.indirect.matrix = {0xC00200u, 0xD00000u, 0};
        draw.indirect.color_mix = 0x808080u;
        for (auto& vertex : draw.vertices) {
            vertex.color = {255, 255, 255, 255};
            vertex.projected_texture = {0.5f, 0.5f, 2.f};
            vertex.indirect_texture = {0.5f, 0.5f, 1.f};
        }
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{0, 40, 48, 65})
            throw std::runtime_error("GX indirect alpha channel did not offset the horizontal framebuffer sample");

        displacement[0] = 120;
        displacement[1] = 136;
        for (auto& vertex : draw.vertices) vertex.projected_texture[0] = 1.5f;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{10, 40, 5, 65})
            throw std::runtime_error("GX signed horizontal or intensity-based vertical indirect offset was incorrect");

        constexpr std::array<uint8_t, 16> mask_texels{0, 0, 0, 128, 0, 0, 0, 255,
                                                      0, 0, 0, 255, 0, 0, 0, 255};
        draw.indirect.mask = {.bytes = mask_texels, .width = 2, .height = 2};
        draw.indirect.mask_color = 0x062814u;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{0, 20, 2, 65})
            throw std::runtime_error("GX indirect mask did not rescale UVs or subtract the TEV constant");

        draw.projected_texture = {};
        draw.indirect = {};
        draw.depth_test = true;
        draw.depth_write = draw.depth_less = draw.blend = false;
        draw.destination_alpha = 64;
        const auto before_batch = host.submissions();
        // Change image dimensions as well as bytes so recycled texture views
        // remain alive until all previously recorded draws are submitted.
        for (unsigned i = 0; i < 336; ++i) {
            std::array<uint8_t, 20> frame_texture{};
            const unsigned width = 1 + i % 5;
            for (unsigned x = 0; x < width; ++x) {
                frame_texture[x * 4] = static_cast<uint8_t>(i);
                frame_texture[x * 4 + 1] = static_cast<uint8_t>(i + 1);
                frame_texture[x * 4 + 2] = static_cast<uint8_t>(i + 2);
                frame_texture[x * 4 + 3] = 255;
            }
            draw.texture = {.bytes = std::span{frame_texture}.first(width * 4), .width = width, .height = 1};
            host.draw(draw);
        }
        if (host.submissions() != before_batch + 1)
            throw std::runtime_error("The Vulkan renderer did not submit exactly once across the 256-draw boundary");
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.submissions() != before_batch + 2 ||
            host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{79, 80, 81, 65})
            throw std::runtime_error("Framebuffer copy did not flush the final batch in draw order");

        const auto screenshot = host.capture_xfb();
        const auto center = 4 * (220 * 640 + 160);
        if (!screenshot || screenshot->width != 640 || screenshot->height != 528 ||
            screenshot->rgba.size() != 640 * 528 * 4 ||
            !std::ranges::equal(std::span{screenshot->rgba}.subspan(center, 4), std::array<uint8_t, 4>{79, 80, 81, 65}))
            throw std::runtime_error("Full XFB capture did not preserve the batched frame");

        texel = {33, 66, 99, 255};
        draw.texture = {.bytes = texel, .width = 1, .height = 1};
        const auto passes = host.draw_passes();
        const auto updates = host.descriptor_updates();
        const auto submissions = host.submissions();
        for (unsigned i = 0; i < 128; ++i) host.draw(draw);
        if (host.draw_passes() != passes + 1 || host.descriptor_updates() != updates + 1 ||
            host.submissions() != submissions)
            throw std::runtime_error("Consecutive draws with cached textures should share one unsubmitted pass and descriptor set");
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{33, 66, 99, 65})
            throw std::runtime_error("Persistent render pass was not completed before the framebuffer copy");

        const auto repeated_updates = host.descriptor_updates();
        std::array<uint8_t, 4> second_texel{66, 99, 33, 255};
        for (unsigned i = 0; i < 12; ++i) {
            draw.texture.bytes = second_texel;
            host.draw(draw);
            draw.texture.bytes = texel;
            host.draw(draw);
        }
        if (host.descriptor_updates() != repeated_updates + 2)
            throw std::runtime_error("Alternating cached textures should use two descriptor sets");
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{33, 66, 99, 65})
            throw std::runtime_error("Reusing an older descriptor set sampled the wrong texture");

        auto next_xfb = copy;
        next_xfb.destination += 0x100000;
        texel = {111, 112, 113, 255};
        host.draw(draw);
        if (const auto* error = host.copy(next_xfb, mem1)) throw std::runtime_error(error);
        const auto retained = host.capture_xfb(copy.destination);
        if (!retained || !std::ranges::equal(std::span{retained->rgba}.subspan(center, 4),
                                             std::array<uint8_t, 4>{33, 66, 99, 65}) ||
            host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{111, 112, 113, 65})
            throw std::runtime_error("Copying to a second guest XFB address changed the preceding framebuffer");

        std::array<uint8_t, 32> indices{};
        std::array<uint8_t, 512> palette{};
        palette[0] = 255;
        palette[1] = 84;
        draw.texture = {.bytes = indices, .format = qilin::BootTexture::Format::c8,
                        .width = 1, .height = 1, .palette = palette};
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{84, 84, 84, 65})
            throw std::runtime_error("C8 draw did not use the selected IA8 palette");
        palette[1] = 156;
        host.draw(draw);
        if (const auto* error = host.copy(copy, mem1)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(160, 220) != std::array<uint8_t, 4>{156, 156, 156, 65})
            throw std::runtime_error("C8 texture cache retained the old palette after a reload");

        indices[0] = 0x12;
        palette[2] = 0xF8;
        palette[3] = 0;
        palette[4] = 0;
        palette[5] = 0x1F;
        const qilin::BootTexture ci4{
            .bytes = indices, .format = qilin::BootTexture::Format::c4, .width = 2, .height = 1,
            .palette_format = qilin::BootTexture::Palette::rgb565, .palette = std::span{palette}.first(32)};
        if (qilin::decode_indexed_texture(ci4, indices, 2, 1) !=
            std::vector<uint8_t>{255, 0, 0, 255, 0, 0, 255, 255})
            throw std::runtime_error("C4 high and low indices did not decode consecutive RGB565 entries");

        using Format = qilin::BootTexture::Format;
        std::array<uint8_t, 64> two_planes{};
        two_planes[0] = 0xD2;
        two_planes[1] = 0xB5;
        two_planes[32] = 0x69;
        two_planes[33] = 0x48;
        if (qilin::decode_direct_texture(Format::i8, two_planes, 1, 1) != std::vector<uint8_t>(4, 0xD2) ||
            qilin::decode_direct_texture(Format::ia4, two_planes, 1, 1) != std::vector<uint8_t>{34, 34, 34, 221})
            throw std::runtime_error("GX intensity formats lost intensity or alpha");
        two_planes[2] = 0x07;
        two_planes[3] = 0xE0;
        const auto color565 = qilin::decode_direct_texture(Format::rgb565, two_planes, 2, 1);
        if (!std::ranges::equal(std::span{color565}.subspan(4), std::array<uint8_t, 4>{0, 255, 0, 255}) ||
            qilin::decode_direct_texture(Format::rgba8_tiles, two_planes, 1, 1) !=
            std::vector<uint8_t>{0xB5, 0x69, 0x48, 0xD2} ||
            qilin::texture_size(Format::i8, 9, 5) != 128 ||
            qilin::texture_size(Format::rgba8_tiles, 5, 5) != 256)
            throw std::runtime_error("GX direct texture layout or color conversion was incorrect");

        const auto& props = host.properties();
        std::println("Vulkan {}.{}.{} on {} ({}): RGBA6, triangle strip depth and fog, CMPR mips, projected I4, additive triangles, read-only and early depth, RGB5A3 copies, IA8 indirect texturing, EFB depth, draw batching, and XFB readback passed.",
            VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
            VK_API_VERSION_PATCH(props.apiVersion), props.deviceName,
            host.uses_dual_source() ? "dual-source blending" : "stencil fallback");
        return 0;
    } catch (const std::exception& error) {
        std::println(stderr, "{}", error.what());
        return 1;
    }
}
