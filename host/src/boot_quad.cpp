#include "boot_quad.hpp"

#include <cmath>

namespace qilin {
namespace {
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((uint16_t{p[0]} << 8) | p[1]); }

float be_float(const uint8_t* p) {
    return std::bit_cast<float>((uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3]);
}

float xf_float(const BootGx& gx, unsigned reg) { return std::bit_cast<float>(gx.xf_state(reg)); }

float transform(const BootGx& gx, unsigned column, const std::array<float, 4>& p) {
    return xf_float(gx, column) * p[0] + xf_float(gx, column + 1) * p[1] +
           xf_float(gx, column + 2) * p[2] + xf_float(gx, column + 3) * p[3];
}

} // namespace

std::size_t cmpr_size(uint32_t width, uint32_t height) {
    return std::size_t{(width + 7) / 8} * ((height + 7) / 8) * 32;
}

// CMPR tiles are two-by-two groups of 4x4 blocks. Their interpolation
// weights and transparent color differ from Vulkan's standard BC1.
std::vector<uint8_t> decode_cmpr(std::span<const uint8_t> data, uint32_t w, uint32_t h) {
    std::vector<uint8_t> result(std::size_t{w} * h * 4);
    const auto rgb565 = [](uint16_t v) -> std::array<unsigned, 4> {
        const auto r = v >> 11, g = (v >> 5) & 63, b = v & 31;
        return {unsigned((r << 3) | (r >> 2)), unsigned((g << 2) | (g >> 4)), unsigned((b << 3) | (b >> 2)), 255};
    };
    for (uint32_t ty = 0; ty < h; ty += 8) {
        for (uint32_t tx = 0; tx < w; tx += 8) {
            for (uint32_t sub = 0; sub < 4; ++sub, data = data.subspan(8)) {
                const auto first = be16(data.data()), second = be16(data.data() + 2);
                const auto x0 = tx + 4 * (sub & 1u), y0 = ty + 4 * (sub >> 1);
                if (x0 >= w || y0 >= h) continue;
                std::array<std::array<unsigned, 4>, 4> colors{rgb565(first), rgb565(second), {}, {}};
                for (unsigned i = 0; i < 3; ++i) {
                    const auto a = colors[0][i], b = colors[1][i];
                    colors[2][i] = first > second ? (5 * a + 3 * b) / 8 : (a + b) / 2;
                    colors[3][i] = first > second ? (3 * a + 5 * b) / 8 : colors[2][i];
                }
                colors[2][3] = 255;
                colors[3][3] = first > second ? 255 : 0;
                for (unsigned y = 0; y < 4 && y0 + y < h; ++y) {
                    for (unsigned x = 0; x < 4 && x0 + x < w; ++x) {
                        const auto& color = colors[(data[4 + y] >> (6 - 2 * x)) & 3];
                        const auto index = (std::size_t{y0 + y} * w + x0 + x) * 4;
                        for (unsigned c = 0; c < 4; ++c) result[index + c] = static_cast<uint8_t>(color[c]);
                    }
                }
            }
        }
    }
    return result;
}

std::expected<BootQuad, const char*> decode_boot_quads(
    const BootGx& gx, const BootGx::Draw& draw, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1) {
    if ((draw.opcode & 0xF0u) != 0x80u || draw.count % 4 || !draw.count)
        return std::unexpected("GX primitive is outside the boot quad renderer");
    const auto vat = gx.cp_state(static_cast<uint8_t>(0x70 + (draw.opcode & 7u)));
    constexpr uint32_t used_vat_fields = 0x01FDC00Fu;
    constexpr uint32_t float_xyz_rgba8_rgba8_float_st = 0x01354009u;
    const auto vcd = gx.cp_state(0x50);
    const bool two_colors = vcd == 0xA200u;
    if ((!two_colors && vcd != 0x2200u) || gx.cp_state(0x60) != 1u ||
        (vat & used_vat_fields) != float_xyz_rgba8_rgba8_float_st ||
        draw.stride != (two_colors ? 28u : 24u) || vertices.size() != std::size_t{draw.count} * draw.stride)
        return std::unexpected("GX quad vertex layout is outside the boot renderer");

    // The startup shader handles texture modulation, a secondary RGB
    // add when enabled, and direct raster color.
    const auto alpha = gx.bp_state(0xF3);
    const auto color_combine = gx.bp_state(0xC0), alpha_combine = gx.bp_state(0xC1);
    const bool textured = color_combine == 0x08F8AFu && alpha_combine == 0x08F2F0u;
    if (two_colors) {
        if (gx.bp_state(0) != 0x421u || gx.bp_state(0x28) != 0x080040u ||
            !textured ||
            gx.bp_state(0xC2) != 0x08FAC0u || gx.bp_state(0xC3) != 0x08FF80u ||
            (alpha & 0xFFFF00u) != 0x3C0000u)
            return std::unexpected("GX textured quad requires an unsupported TEV program");
    } else if (gx.bp_state(0) != 0x4011u || (gx.bp_state(0x28) & 0x3FFu) != 0x40u ||
               (!textured && (color_combine != 0x08FFFAu || alpha_combine != 0x08FFD0u)) ||
               (alpha & 0xFFFF00u) != 0x1CFF00u) {
        return std::unexpected("GX single-stage quad requires an unsupported TEV program");
    }
    const auto pe = gx.bp_state(0x43), destination_alpha = gx.bp_state(0x42);
    const bool rgba6 = pe == 1u;
    // Logic mode is ignored when blending is enabled.
    if (gx.bp_state(0x40) != 0xFu || (gx.bp_state(0x41) & 0xFFFu) != 0x4BDu ||
        (!rgba6 && (pe != 0u || destination_alpha != 0u)) ||
        (rgba6 && (destination_alpha & ~255u) != 0x100u))
        return std::unexpected("GX quad requires unsupported EFB or blend state");

    if ((gx.xf_state(0x1009) & 3u) != (two_colors ? 2u : 1u) || (gx.xf_state(0x103F) & 15u) != 1u ||
        (gx.xf_state(0x1040) & 0xFFEu) != 0x280u || (gx.xf_state(0x1050) & 0x100u) ||
        gx.xf_state(0x1026) > 1u)
        return std::unexpected("GX quad requires unsupported XF state");
    for (unsigned i = 0; i < (two_colors ? 2u : 1u); ++i)
        if ((gx.xf_state(0x100E + i) & 3u) != 1u || (gx.xf_state(0x1010 + i) & 3u) != 1u)
            return std::unexpected("GX quad requires lighting or a material register");

    BootQuad result;
    result.cull_front = !two_colors;
    result.alpha_reference = alpha & 255u;
    result.rgba6 = rgba6;
    if (rgba6) result.destination_alpha = destination_alpha & 255u;
    if (textured) {
        const auto image = gx.bp_state(0x88);
        result.width = (image & 0x3FFu) + 1u;
        result.height = ((image >> 10) & 0x3FFu) + 1u;
        if ((image >> 20) != 14u || gx.bp_state(0x80) != 0x90u || gx.bp_state(0x84) != 0u)
            return std::unexpected("GX quad requires an unsupported texture or sampler");
        const auto address = (gx.bp_state(0x94) & 0x1FFFFFu) << 5;
        const auto bytes = cmpr_size(result.width, result.height);
        if (address > mem1.size() || bytes > mem1.size() - address)
            return std::unexpected("GX quad texture is outside MEM1");
        result.texture = mem1.subspan(address, bytes);
        result.cmpr = true;
    } else {
        static constexpr std::array<uint8_t, 4> white{255, 255, 255, 255};
        result.width = result.height = 1;
        result.texture = white;
    }

    const auto scissor_offset = gx.bp_state(0x59);
    const int32_t x_bias = int32_t((scissor_offset & 0x3FFu) * 2u);
    const int32_t y_bias = int32_t(((scissor_offset >> 10) & 0x3FFu) * 2u);
    const auto tl = gx.bp_state(0x20), br = gx.bp_state(0x21);
    result.left = int32_t((tl >> 12) & 0x7FFu) - x_bias;
    result.top = int32_t(tl & 0x7FFu) - y_bias;
    result.right = int32_t((br >> 12) & 0x7FFu) - x_bias + 1;
    result.bottom = int32_t(br & 0x7FFu) - y_bias + 1;

    const auto matrices = gx.xf_state(0x1018);
    const auto pm = (matrices & 63u) * 4u;
    const auto tm = ((matrices >> 6) & 63u) * 4u;
    if (pm > 61u * 4u || (textured && tm > 62u * 4u))
        return std::unexpected("GX quad matrix extends past XF position storage");
    const auto post = gx.xf_state(0x1050) & 63u;
    const bool perspective = gx.xf_state(0x1026) == 0;
    const bool dual = gx.xf_state(0x1012) & 1u;
    const float u_scale = float((gx.bp_state(0x30) & 0xFFFFu) + 1u) / float(result.width);
    const float v_scale = float((gx.bp_state(0x31) & 0xFFFFu) + 1u) / float(result.height);
    constexpr float center = 0.5f - 7.f / 12.f;
    constexpr float depth_range = 16777215.0f;
    const auto vx = xf_float(gx, 0x101A), vy = xf_float(gx, 0x101B);
    const auto zrange = xf_float(gx, 0x101C), far_z = xf_float(gx, 0x101F);
    const auto x_origin = xf_float(gx, 0x101D) - float(x_bias) + center;
    const auto y_origin = xf_float(gx, 0x101E) - float(y_bias) + center;

    result.vertices.reserve(draw.count);
    for (unsigned i = 0; i < draw.count; ++i) {
        const auto* raw = vertices.data() + i * draw.stride;
        const std::array position{be_float(raw), be_float(raw + 4), be_float(raw + 8), 1.f};
        const auto x = transform(gx, pm, position), y = transform(gx, pm + 4, position), z = transform(gx, pm + 8, position);
        const auto w = perspective ? -z : 1.f;
        const auto translate = perspective ? z : 1.f;
        const auto cx = xf_float(gx, 0x1020) * x + xf_float(gx, 0x1021) * translate;
        const auto cy = xf_float(gx, 0x1022) * y + xf_float(gx, 0x1023) * translate;
        const auto cz = xf_float(gx, 0x1024) * z + xf_float(gx, 0x1025);
        const auto* texcoord = raw + (two_colors ? 20 : 16);
        const std::array uv{be_float(texcoord), be_float(texcoord + 4), 1.f, 1.f};
        const std::array stq{transform(gx, tm, uv), transform(gx, tm + 4, uv), 1.f, 1.f};
        const auto post_component = [&](unsigned row) { return transform(gx, 0x500u + ((post + row) & 63u) * 4u, stq); };

        BootQuad::Vertex vertex{
            {(2.f * vx / 640.f) * cx + (2.f * x_origin / 640.f - 1.f) * w,
             (2.f * vy / 528.f) * cy + (2.f * y_origin / 528.f - 1.f) * w,
             ((depth_range - far_z) * w - zrange * cz) / depth_range, w},
            {(dual ? post_component(0) : stq[0]) * u_scale, (dual ? post_component(1) : stq[1]) * v_scale,
             dual ? post_component(2) : stq[2]}, {}, {}};
        if (!std::ranges::all_of(vertex.position, [](float v) { return std::isfinite(v); }) ||
            !std::ranges::all_of(vertex.texture, [](float v) { return std::isfinite(v); }))
            return std::unexpected("GX quad contains non-finite projected attributes");
        std::copy_n(raw + 12, 4, vertex.color.begin());
        if (two_colors) std::copy_n(raw + 16, 4, vertex.secondary.begin());
        result.vertices.push_back(vertex);
    }
    return result;
}

} // namespace qilin
