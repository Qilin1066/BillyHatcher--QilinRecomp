#include "boot_quad.hpp"

#include <cmath>

namespace qilin {
namespace {
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((uint16_t{p[0]} << 8) | p[1]); }

float be_float(const uint8_t* p) {
    return std::bit_cast<float>((uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3]);
}

const uint8_t* indexed_attribute(const BootGx& gx, std::span<const uint8_t> mem1,
                                 unsigned array, uint16_t index, unsigned size) {
    const auto base = gx.cp_state(static_cast<uint8_t>(0xA0 + array)) & 0x03FFFFFFu;
    const auto stride = gx.cp_state(static_cast<uint8_t>(0xB0 + array)) & 255u;
    const auto address = base + index * stride;
    if (address > mem1.size() || size > mem1.size() - address) return nullptr;
    return mem1.data() + address;
}

float xf_float(const BootGx& gx, unsigned reg) { return std::bit_cast<float>(gx.xf_state(reg)); }

float transform(const BootGx& gx, unsigned column, const std::array<float, 4>& p) {
    return xf_float(gx, column) * p[0] + xf_float(gx, column + 1) * p[1] +
           xf_float(gx, column + 2) * p[2] + xf_float(gx, column + 3) * p[3];
}

} // namespace

std::size_t cmpr_size(uint32_t width, uint32_t height, uint32_t levels) {
    std::size_t bytes = 0;
    for (uint32_t level = 0; level < levels; ++level) {
        bytes += std::size_t{(width + 7) / 8} * ((height + 7) / 8) * 32;
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
    return bytes;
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

std::vector<uint8_t> decode_i4(std::span<const uint8_t> bytes, uint32_t width, uint32_t height) {
    std::vector<uint8_t> rgba(std::size_t{width} * height * 4);
    const auto row_tiles = (width + 7u) / 8u;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const auto tile = ((y / 8) * row_tiles + x / 8) * 32;
            const auto packed = bytes[tile + (y % 8) * 4 + (x % 8) / 2];
            const auto i = static_cast<uint8_t>(((x & 1u) ? packed & 15u : packed >> 4) * 17u);
            std::fill_n(rgba.data() + (std::size_t{y} * width + x) * 4, 4, i);
        }
    }
    return rgba;
}

namespace {
std::expected<BootTexture, const char*> texture_at(const BootGx& gx, std::span<const uint8_t> mem1, unsigned map) {
    const auto unit = (map & 3u) + (map >= 4u ? 0x20u : 0u);
    const auto image = gx.bp_state(static_cast<uint8_t>(0x88 + unit));
    BootTexture result;
    result.width = (image & 0x3FFu) + 1u;
    result.height = ((image >> 10) & 0x3FFu) + 1u;
    const auto mode0 = gx.bp_state(static_cast<uint8_t>(0x80 + unit));
    const auto mode1 = gx.bp_state(static_cast<uint8_t>(0x84 + unit));
    const auto wrap_s = mode0 & 3u, wrap_t = (mode0 >> 2) & 3u;
    const auto filter = mode0 & ~15u;
    const bool mipmapped = filter == 0xD0u && (mode1 & 0xFFFu) == 0;
    if (wrap_s == 3 || wrap_t == 3 || (!mipmapped && (filter != 0x90u || mode1 != 0u)))
        return std::unexpected("GX draw requires an unsupported texture sampler");
    const auto format = image >> 20;
    if (format != 14 && format != 0)
        return std::unexpected("GX draw requires an unsupported texture format");
    result.format = format == 14 ? BootTexture::Format::cmpr : BootTexture::Format::i4;
    result.wrap_s = static_cast<BootTexture::Wrap>(wrap_s);
    result.wrap_t = static_cast<BootTexture::Wrap>(wrap_t);
    if (mipmapped)
        result.mip_levels = std::min(1u + (mode1 >> 12), uint32_t(std::bit_width(std::max(result.width, result.height))));
    const auto address = (gx.bp_state(static_cast<uint8_t>(0x94 + unit)) & 0x1FFFFFu) << 5;
    // I4 and CMPR both store 32 bytes per 8 by 8 tile at each level.
    const auto bytes = cmpr_size(result.width, result.height, result.mip_levels);
    if (address > mem1.size() || bytes > mem1.size() - address)
        return std::unexpected("GX draw texture is outside MEM1");
    result.bytes = mem1.subspan(address, bytes);
    return result;
}
} // namespace

std::expected<BootQuad, const char*> decode_boot_quads(
    const BootGx& gx, const BootGx::Draw& draw, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1) {
    const bool strip = (draw.opcode & 0xF8u) == 0x98u;
    if ((!strip && ((draw.opcode & 0xF0u) != 0x80u || draw.count % 4 || !draw.count)) ||
        (strip && draw.count < 3))
        return std::unexpected("GX primitive is outside the boot renderer");
    const auto vat = gx.cp_state(static_cast<uint8_t>(0x70 + (draw.opcode & 7u)));
    constexpr uint32_t used_vat_fields = 0x01FDC00Fu;
    constexpr uint32_t float_xyz_rgba8_rgba8_float_st = 0x01354009u;
    const auto vcd = gx.cp_state(0x50);
    const bool two_colors = vcd == 0xA200u;
    const bool material_only = strip && vcd == 0x600u;
    constexpr uint32_t indexed_vat_fields = 0x7FE1E00Fu;
    constexpr uint32_t float_xyz_rgba8_s16_st = 0x50E16009u;
    const bool supported_layout = strip ?
        ((material_only || vcd == 0x6600u) && gx.cp_state(0x60) == 3u && draw.stride == (material_only ? 4u : 6u) &&
         (vat & indexed_vat_fields) == (float_xyz_rgba8_s16_st & indexed_vat_fields)) :
        ((two_colors || vcd == 0x2200u) && gx.cp_state(0x60) == 1u &&
         (vat & used_vat_fields) == float_xyz_rgba8_rgba8_float_st && draw.stride == (two_colors ? 28u : 24u));
    if (!supported_layout || vertices.size() != std::size_t{draw.count} * draw.stride)
        return std::unexpected("GX vertex layout is outside the boot renderer");

    // The startup shader handles texture modulation, a secondary RGB
    // add when enabled, and direct raster color.
    const auto alpha = gx.bp_state(0xF3);
    const auto color_combine = gx.bp_state(0xC0), alpha_combine = gx.bp_state(0xC1);
    const bool textured = color_combine == 0x08F8AFu && alpha_combine == 0x08F2F0u;
    const auto gen_mode = gx.bp_state(0);
    const bool alpha_always = (alpha & 0xFFFF00u) == 0x3F0000u;
    const auto order = gx.bp_state(0x28);
    const bool projected = strip && (gen_mode & ~0xC000u) == 0x412u;
    if (strip) {
        const bool valid_stages = projected ?
            ((order >> 12) & ~7u) == 0x3C8u && gx.bp_state(0xC2) == 0x080F8Fu && gx.bp_state(0xC3) == 0x08FF80u :
            (gen_mode & ~0xC000u) == 0x11u;
        if (!valid_stages || (order & 0x3FFu) != 0x40u ||
            !textured || (!alpha_always && (alpha & 0xFFFF00u) != 0x3C0000u))
            return std::unexpected("GX strip requires an unsupported TEV program");
    } else if (two_colors) {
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
    const bool rgba6 = (pe & 7u) == 1u;
    // Logic mode is ignored when blending is enabled.
    const auto blend = gx.bp_state(0x41) & 0xFFFu;
    const bool supported_pixel = strip ?
        (gx.bp_state(0x40) == 0x17u &&
         (alpha_always ? blend == 0x4BCu && pe == 0x41u : blend == 0x4BDu && pe == 1u)) :
        (gx.bp_state(0x40) == 0xFu && blend == 0x4BDu && pe <= 1u);
    if (!supported_pixel || (!rgba6 && destination_alpha != 0u) ||
        (rgba6 && (destination_alpha & ~255u) != 0x100u))
        return std::unexpected("GX draw requires unsupported EFB, depth or blend state");

    if ((gx.xf_state(0x1009) & 3u) != (two_colors ? 2u : 1u) || (gx.xf_state(0x103F) & 15u) != (projected ? 2u : 1u) ||
        (projected && ((gx.xf_state(0x1041) & 0xFFEu) != 6u || (gx.xf_state(0x1051) & 0x100u))) ||
        (gx.xf_state(0x1040) & 0xFFEu) != (strip ? 0x282u : 0x280u) || (gx.xf_state(0x1050) & 0x100u) ||
        gx.xf_state(0x1026) > 1u)
        return std::unexpected("GX quad requires unsupported XF state");
    const auto color_source = gx.xf_state(0x100E) & 3u, alpha_source = gx.xf_state(0x1010) & 3u;
    if ((color_source | alpha_source) & 2u)
        return std::unexpected("GX draw requires lighting");
    if ((!strip && (color_source != 1u || alpha_source != 1u)) ||
        (two_colors && ((gx.xf_state(0x100F) & 3u) != 1u || (gx.xf_state(0x1011) & 3u) != 1u)) ||
        (material_only && (color_source || alpha_source)))
        return std::unexpected("GX draw requires an unsupported material source");
    const auto material = gx.xf_state(0x100C);

    BootQuad result;
    using Cull = BootQuad::Cull;
    constexpr std::array strip_cull{Cull::none, Cull::back, Cull::front, Cull::both};
    result.cull = strip ? strip_cull[(gen_mode >> 14) & 3u] : (two_colors ? Cull::none : Cull::front);
    result.triangle_strip = strip;
    result.depth_test = strip;
    result.blend = (blend & 1u) != 0;
    result.alpha_reference = alpha_always ? 256u : alpha & 255u;
    result.rgba6 = rgba6;
    if (rgba6) result.destination_alpha = destination_alpha & 255u;
    const auto fog = gx.bp_state(0xF1);
    if (strip && (fog >> 21) != 0) {
        if ((fog >> 21) != 2 || (gx.bp_state(0xE8) & 0x400u))
            return std::unexpected("GX strip requires an unsupported fog mode");
        result.fog_a = std::bit_cast<float>((gx.bp_state(0xEE) & 0xFFFFFu) << 12);
        result.fog_c = std::bit_cast<float>((fog & 0xFFFFFu) << 12);
        result.fog_b = gx.bp_state(0xEF);
        result.fog_shift = gx.bp_state(0xF0) & 31u;
        result.fog_color = gx.bp_state(0xF2) | 0x1000000u;
        result.perspective_fog = !(fog & 0x100000u);
        if (!std::isfinite(result.fog_a) || !std::isfinite(result.fog_c))
            return std::unexpected("GX fog contains non-finite coefficients");
    }
    if (textured) {
        auto texture = texture_at(gx, mem1, 0);
        if (!texture) return std::unexpected(texture.error());
        result.texture = *texture;
    } else {
        static constexpr std::array<uint8_t, 4> white{255, 255, 255, 255};
        result.texture = {.bytes = white, .width = 1, .height = 1};
    }
    if (projected) {
        auto texture = texture_at(gx, mem1, (order >> 12) & 7u);
        if (!texture) return std::unexpected(texture.error());
        result.projected_texture = *texture;
    }

    const auto scissor_offset = gx.bp_state(0x59);
    const int32_t x_bias = int32_t((scissor_offset & 0x3FFu) * 2u);
    const int32_t y_bias = int32_t(((scissor_offset >> 10) & 0x3FFu) * 2u);
    const auto tl = gx.bp_state(0x20), br = gx.bp_state(0x21);
    result.left = int32_t((tl >> 12) & 0x7FFu) - x_bias;
    result.top = int32_t(tl & 0x7FFu) - y_bias;
    result.right = int32_t((br >> 12) & 0x7FFu) - x_bias + 1;
    result.bottom = int32_t(br & 0x7FFu) - y_bias + 1;

    const auto matrices = strip ? gx.cp_state(0x30) : gx.xf_state(0x1018);
    const auto pm = (matrices & 63u) * 4u;
    const auto tm = ((matrices >> 6) & 63u) * 4u;
    const auto tm1 = ((matrices >> 12) & 63u) * 4u;
    if (pm > 61u * 4u || (textured && tm > (strip ? 61u : 62u) * 4u) || (projected && tm1 > 61u * 4u))
        return std::unexpected("GX quad matrix extends past XF position storage");
    const bool perspective = gx.xf_state(0x1026) == 0;
    const bool dual = gx.xf_state(0x1012) & 1u;
    const auto scale = [&](unsigned coord, const BootTexture& texture) {
        return std::array{float((gx.bp_state(static_cast<uint8_t>(0x30 + 2 * coord)) & 0xFFFFu) + 1u) / float(texture.width),
                          float((gx.bp_state(static_cast<uint8_t>(0x31 + 2 * coord)) & 0xFFFFu) + 1u) / float(texture.height)};
    };
    const auto scale0 = scale(0, result.texture);
    const auto scale1 = projected ? scale(1, result.projected_texture) : std::array{1.f, 1.f};
    const auto texgen = [&](unsigned matrix, unsigned coord, const std::array<float, 4>& source,
                            bool stq, const std::array<float, 2>& scale_st) {
        const std::array st{transform(gx, matrix, source), transform(gx, matrix + 4, source),
                            stq ? transform(gx, matrix + 8, source) : 1.f, 1.f};
        const auto post = gx.xf_state(0x1050 + coord) & 63u;
        const auto component = [&](unsigned row) {
            return dual ? transform(gx, 0x500u + ((post + row) & 63u) * 4u, st) : st[row];
        };
        return std::array{scale_st[0] * component(0), scale_st[1] * component(1), component(2)};
    };
    constexpr float center = 0.5f - 7.f / 12.f;
    const auto vx = xf_float(gx, 0x101A), vy = xf_float(gx, 0x101B);
    const auto zrange = xf_float(gx, 0x101C), far_z = xf_float(gx, 0x101F);
    const auto x_origin = xf_float(gx, 0x101D) - float(x_bias) + center;
    const auto y_origin = xf_float(gx, 0x101E) - float(y_bias) + center;

    result.vertices.reserve(draw.count);
    for (unsigned i = 0; i < draw.count; ++i) {
        const auto* raw = vertices.data() + i * draw.stride;
        const auto* xyz = strip ? indexed_attribute(gx, mem1, 0, be16(raw), 12) : raw;
        const auto* rgba = strip ? nullptr : raw + 12;
        // The indexed color slot can be absent when both channels use XF material color.
        if (strip && (color_source || alpha_source)) rgba = indexed_attribute(gx, mem1, 2, be16(raw + 2), 4);
        const auto* texcoord = strip ? indexed_attribute(gx, mem1, 4, be16(raw + (material_only ? 2 : 4)), 4) :
                                      raw + (two_colors ? 20 : 16);
        if (!xyz || (!rgba && (color_source || alpha_source)) || !texcoord)
            return std::unexpected("GX indexed vertex attribute is outside MEM1");
        const std::array position{be_float(xyz), be_float(xyz + 4), be_float(xyz + 8), 1.f};
        const auto x = transform(gx, pm, position), y = transform(gx, pm + 4, position), z = transform(gx, pm + 8, position);
        const auto w = perspective ? -z : 1.f;
        const auto translate = perspective ? z : 1.f;
        const auto cx = xf_float(gx, 0x1020) * x + xf_float(gx, 0x1021) * translate;
        const auto cy = xf_float(gx, 0x1022) * y + xf_float(gx, 0x1023) * translate;
        const auto cz = xf_float(gx, 0x1024) * z + xf_float(gx, 0x1025);
        const auto fixed_st = [&](const uint8_t* p) {
            return float(std::bit_cast<int16_t>(be16(p))) / float(1u << ((vat >> 25) & 31u));
        };
        const std::array uv{strip ? fixed_st(texcoord) : be_float(texcoord),
                            strip ? fixed_st(texcoord + 2) : be_float(texcoord + 4), 1.f, 1.f};

        BootQuad::Vertex vertex{
            {(2.f * vx / 640.f) * cx + (2.f * x_origin / 640.f - 1.f) * w,
             (2.f * vy / 528.f) * cy + (2.f * y_origin / 528.f - 1.f) * w,
             (far_z * w + zrange * cz) / 16777216.f, w},
            texgen(tm, 0, uv, strip, scale0), {}, {},
            projected ? texgen(tm1, 1, position, true, scale1) : std::array{0.f, 0.f, 1.f}};
        const auto finite = [](float v) { return std::isfinite(v); };
        if (!std::ranges::all_of(vertex.position, finite) || !std::ranges::all_of(vertex.texture, finite))
            return std::unexpected("GX draw contains non-finite position or primary texture coordinates");
        if (!std::ranges::all_of(vertex.projected_texture, finite)) {
            // The title draws before initializing its light-view matrix.
            // Use the base color for this diagnostic draw, since a Vulkan
            // sampler cannot give a portable result for those coordinates.
            result.invalid_projected_texture = true;
            vertex.projected_texture = {0.f, 0.f, 1.f};
        }
        for (unsigned c = 0; c < 4; ++c)
            vertex.color[c] = (c == 3 ? alpha_source : color_source) ? rgba[c] : uint8_t(material >> (24 - 8 * c));
        if (two_colors) std::copy_n(raw + 16, 4, vertex.secondary.begin());
        result.vertices.push_back(vertex);
    }
    if (result.invalid_projected_texture) result.projected_texture = {};
    return result;
}

} // namespace qilin
