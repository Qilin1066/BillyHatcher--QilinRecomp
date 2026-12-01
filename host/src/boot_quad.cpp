#include "boot_quad.hpp"

#include <cmath>
#include <numeric>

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

// The startup scenery uses one light on RGB with a clamped diffuse term.
using Vec3 = std::array<float, 3>;

float dot3(const Vec3& a, const Vec3& b) {
    return std::inner_product(a.begin(), a.end(), b.begin(), 0.f);
}

Vec3 xf_vec3(const BootGx& gx, unsigned address) {
    return {xf_float(gx, address), xf_float(gx, address + 1), xf_float(gx, address + 2)};
}

Vec3 read_xyz(const uint8_t* bytes, bool fixed, float scale) {
    if (!fixed) return {be_float(bytes), be_float(bytes + 4), be_float(bytes + 8)};
    return {float(std::bit_cast<int16_t>(be16(bytes))) * scale,
            float(std::bit_cast<int16_t>(be16(bytes + 2))) * scale,
            float(std::bit_cast<int16_t>(be16(bytes + 4))) * scale};
}

float diffuse_light(const BootGx& gx, unsigned normal_index, const Vec3& source, const Vec3& position, bool spot) {
    const auto normal_row = [&](unsigned row) {
        return xf_vec3(gx, 0x400u + ((normal_index + row) & 31u) * 3u);
    };
    const Vec3 transformed{dot3(normal_row(0), source), dot3(normal_row(1), source), dot3(normal_row(2), source)};
    const auto light = xf_vec3(gx, 0x60A);
    Vec3 direction{light[0] - position[0], light[1] - position[1], light[2] - position[2]};
    const float distance_squared = dot3(direction, direction);
    const float distance = std::sqrt(distance_squared);
    const float normal_length = std::sqrt(dot3(transformed, transformed));
    if (!std::isfinite(normal_length) || normal_length == 0.f || !std::isfinite(distance)) return 0.f;
    if (distance == 0.f) return spot ? 0.f : 1.f;
    for (auto& component : direction) component /= distance;
    const float facing = std::clamp(dot3(direction, transformed) / normal_length, 0.f, 1.f);
    if (!spot) return facing;
    const float angle = std::max(0.f, dot3(direction, xf_vec3(gx, 0x60D)));
    const float cone = std::max(0.f, dot3(xf_vec3(gx, 0x604), {1.f, angle, angle * angle}));
    const float falloff = dot3(xf_vec3(gx, 0x607), {1.f, distance, distance_squared});
    const float scale = facing * cone / falloff;
    return std::isfinite(scale) ? std::clamp(scale, 0.f, 255.f) : 0.f;
}

} // namespace

namespace {
struct TextureTile {
    unsigned width, height, bytes;
};

TextureTile texture_tile(BootTexture::Format format) {
    using Format = BootTexture::Format;
    switch (format) {
    case Format::i8: case Format::ia4: case Format::c8: return {8, 4, 32};
    case Format::rgb565: case Format::rgb5a3: case Format::ia8: return {4, 4, 32};
    case Format::rgba8_tiles: return {4, 4, 64};
    default: return {8, 8, 32};
    }
}
} // namespace

std::size_t texture_size(BootTexture::Format format, uint32_t width, uint32_t height, uint32_t levels) {
    using Format = BootTexture::Format;
    if (format == Format::rgba8) return std::size_t{width} * height * 4;

    const auto [tile_width, tile_height, tile_bytes] = texture_tile(format);
    std::size_t bytes = 0;
    for (uint32_t level = 0; level < levels; ++level) {
        bytes += std::size_t{(width + tile_width - 1) / tile_width} * ((height + tile_height - 1) / tile_height) * tile_bytes;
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
uint8_t expand5(unsigned value) { return static_cast<uint8_t>((value << 3) | (value >> 2)); }

std::array<uint8_t, 4> unpack_rgb565(uint16_t value) {
    const auto green = (value >> 5) & 63u;
    return {expand5(value >> 11), static_cast<uint8_t>((green << 2) | (green >> 4)),
            expand5(value & 31u), 255u};
}

std::array<uint8_t, 4> unpack_rgb5a3(uint16_t value) {
    if (value & 0x8000u)
        return {expand5((value >> 10) & 31u), expand5((value >> 5) & 31u), expand5(value & 31u), 255u};
    const auto alpha = (value >> 12) & 7u;
    return {static_cast<uint8_t>(((value >> 8) & 15u) * 17u),
            static_cast<uint8_t>(((value >> 4) & 15u) * 17u),
            static_cast<uint8_t>((value & 15u) * 17u),
            static_cast<uint8_t>((alpha << 5) | (alpha << 2) | (alpha >> 1))};
}
} // namespace

std::vector<uint8_t> decode_rgb5a3(std::span<const uint8_t> bytes, uint32_t width, uint32_t height) {
    std::vector<uint8_t> rgba(std::size_t{width} * height * 4);
    const auto row_tiles = (width + 3u) / 4u;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const auto tile = ((y / 4) * row_tiles + x / 4) * 32;
            const auto value = be16(bytes.data() + tile + 2 * ((y % 4) * 4 + x % 4));
            std::ranges::copy(unpack_rgb5a3(value), rgba.data() + (std::size_t{y} * width + x) * 4);
        }
    }
    return rgba;
}

std::vector<uint8_t> decode_ia8(std::span<const uint8_t> bytes, uint32_t width, uint32_t height) {
    std::vector<uint8_t> rgba(std::size_t{width} * height * 4);
    const auto row_tiles = (width + 3u) / 4u;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const auto src = ((y / 4) * row_tiles + x / 4) * 32 + 2 * ((y % 4) * 4 + x % 4);
            const auto dst = (std::size_t{y} * width + x) * 4;
            std::fill_n(rgba.data() + dst, 3, bytes[src + 1]);
            rgba[dst + 3] = bytes[src];
        }
    }
    return rgba;
}

std::vector<uint8_t> decode_direct_texture(BootTexture::Format format, std::span<const uint8_t> pixels,
                                           uint32_t width, uint32_t height) {
    using Format = BootTexture::Format;
    const auto [tile_width, tile_height, tile_bytes] = texture_tile(format);
    const auto row_tiles = (width + tile_width - 1u) / tile_width;
    std::vector<uint8_t> rgba(std::size_t{width} * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const auto* tile = pixels.data() + ((y / tile_height) * row_tiles + x / tile_width) * tile_bytes;
            const auto i = (y % tile_height) * tile_width + x % tile_width;
            std::array<uint8_t, 4> pixel{};
            switch (format) {
            case Format::i8:
                pixel.fill(tile[i]);
                break;
            case Format::ia4: {
                const auto intensity = static_cast<uint8_t>((tile[i] & 15u) * 17u);
                pixel = {intensity, intensity, intensity, static_cast<uint8_t>((tile[i] >> 4) * 17u)};
                break;
            }
            case Format::rgb565:
                pixel = unpack_rgb565(be16(tile + i * 2u));
                break;
            case Format::rgba8_tiles:
                pixel = {tile[i * 2u + 1u], tile[32u + i * 2u], tile[33u + i * 2u], tile[i * 2u]};
                break;
            default: break;
            }
            std::ranges::copy(pixel, rgba.data() + (std::size_t{y} * width + x) * 4);
        }
    }
    return rgba;
}

std::vector<uint8_t> decode_indexed_texture(const BootTexture& texture, std::span<const uint8_t> pixels,
                                            uint32_t width, uint32_t height) {
    const bool c4 = texture.format == BootTexture::Format::c4;
    const auto entries = c4 ? 16u : 256u;
    std::array<std::array<uint8_t, 4>, 256> palette{};
    for (unsigned i = 0; i < entries; ++i) {
        const auto* word = texture.palette.data() + i * 2u;
        const auto value = be16(word);
        switch (texture.palette_format) {
        case BootTexture::Palette::ia8:
            palette[i] = {word[1], word[1], word[1], word[0]};
            break;
        case BootTexture::Palette::rgb565:
            palette[i] = unpack_rgb565(value);
            break;
        case BootTexture::Palette::rgb5a3:
            palette[i] = unpack_rgb5a3(value);
            break;
        }
    }

    std::vector<uint8_t> rgba(std::size_t{width} * height * 4);
    const auto tile_height = c4 ? 8u : 4u;
    const auto row_tiles = (width + 7u) / 8u;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const auto tile = ((y / tile_height) * row_tiles + x / 8u) * 32u;
            const auto texel = (y % tile_height) * 8u + x % 8u;
            const auto index = c4 ? (pixels[tile + texel / 2u] >> ((texel & 1u) ? 0u : 4u)) & 15u :
                                    pixels[tile + texel];
            std::ranges::copy(palette[index], rgba.data() + (std::size_t{y} * width + x) * 4);
        }
    }
    return rgba;
}

namespace {
constexpr std::array tev_fractions{255u, 223u, 191u, 159u, 128u, 96u, 64u, 32u};

std::expected<uint32_t, const char*> tev_color(const BootGx& gx, unsigned selector) {
    if (selector >= 8u && selector < 12u)
        return std::unexpected("GX color combiner selects a reserved constant");
    uint32_t color = 0;
    for (unsigned c = 0; c < 3; ++c) {
        const auto value = selector < 8u ? tev_fractions[selector] :
            selector < 16u ? gx.tev_component(selector - 12u, c, true) :
                             gx.tev_component(selector & 3u, (selector - 16u) >> 2, true);
        color |= (value & 255u) << (c * 8);
    }
    return color;
}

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
    using Format = BootTexture::Format;
    switch (format) {
    case 0: result.format = Format::i4; break;
    case 1: result.format = Format::i8; break;
    case 2: result.format = Format::ia4; break;
    case 3: result.format = Format::ia8; break;
    case 4: result.format = Format::rgb565; break;
    case 5: result.format = Format::rgb5a3; break;
    case 6: result.format = Format::rgba8_tiles; break;
    case 8: result.format = Format::c4; break;
    case 9: result.format = Format::c8; break;
    case 14: result.format = Format::cmpr; break;
    default: return std::unexpected("GX draw requires an unsupported texture format");
    }
    if (result.format == Format::c4 || result.format == Format::c8) {
        const auto tlut = gx.bp_state(static_cast<uint8_t>(0x98 + unit));
        const auto encoding = (tlut >> 10) & 3u;
        if (encoding > 2u) return std::unexpected("GX palette selects an unsupported encoding");
        result.palette_format = static_cast<BootTexture::Palette>(encoding);
        const auto bytes = result.format == Format::c4 ? 32u : 512u;
        result.palette = gx.palette(tlut, bytes);
        if (result.palette.empty()) return std::unexpected("GX indexed image requires a loaded palette");
    }
    result.wrap_s = static_cast<BootTexture::Wrap>(wrap_s);
    result.wrap_t = static_cast<BootTexture::Wrap>(wrap_t);
    if (mipmapped)
        result.mip_levels = std::min(1u + (mode1 >> 12), uint32_t(std::bit_width(std::max(result.width, result.height))));
    const auto address = (gx.bp_state(static_cast<uint8_t>(0x94 + unit)) & 0x1FFFFFu) << 5;
    const auto bytes = texture_size(result.format, result.width, result.height, result.mip_levels);
    if (address > mem1.size() || bytes > mem1.size() - address)
        return std::unexpected("GX draw texture is outside MEM1");
    result.bytes = mem1.subspan(address, bytes);
    return result;
}
} // namespace

std::expected<void, const char*> decode_boot_quads(
    const BootGx& gx, const BootGx::Draw& draw, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1, BootQuad& result) {
    const bool strip = (draw.opcode & 0xF8u) == 0x98u;
    const bool triangles = (draw.opcode & 0xF8u) == 0x90u;
    const bool indexed = strip || triangles;
    if ((!indexed && ((draw.opcode & 0xF0u) != 0x80u || draw.count % 4 || !draw.count)) ||
        (indexed && draw.count < 3) || (triangles && draw.count % 3))
        return std::unexpected("GX primitive is outside the boot renderer");
    const auto vat = gx.cp_state(static_cast<uint8_t>(0x70 + (draw.opcode & 7u)));
    constexpr uint32_t used_vat_fields = 0x01FDC00Fu;
    constexpr uint32_t float_xyz_rgba8_rgba8_float_st = 0x01354009u;
    constexpr uint32_t float_xyz_rgba8_rgba8_s16_st = 0x00F54009u;
    const auto vcd = gx.cp_state(0x50);
    const bool two_colors = vcd == 0xA200u;
    const bool vertex_matrix = !indexed && vcd == 0x2201u;
    const bool quad_indexed_uv = !indexed && (vertex_matrix || vcd == 0x2200u) && gx.cp_state(0x60) == 2u;
    const bool color_quad = !indexed && vcd == 0x2200u && gx.cp_state(0x60) == 0u;
    const bool normal_material = indexed && vcd == 0x1400u;
    const bool fixed_xyz = normal_material && (vat & 15u) == 7u;
    const bool material_only = (strip && vcd == 0x600u) || normal_material;
    const bool normal_indexed = indexed && (normal_material || vcd == 0x5400u || vcd == 0x7E00u);
    constexpr uint32_t indexed_vat_fields = 0x7FE1E00Fu;
    constexpr uint32_t float_xyz_rgba8_s16_st = 0x50E16009u;
    const bool color8_indexed = indexed && vcd == 0x4400u;
    const bool byte_indices = normal_material || vcd == 0x5400u || color8_indexed;
    const unsigned index_size = byte_indices ? 1u : 2u;
    const auto texcoord_mode = gx.cp_state(0x60);
    const bool index_layout = normal_material ?
        ((texcoord_mode == 2u || texcoord_mode == 3u) && draw.stride == texcoord_mode + 1u &&
         (vat & 0x1E00u) == (fixed_xyz ? 0x0C00u : 0x1000u)) :
        texcoord_mode == index_size + 1u &&
        (normal_indexed ? draw.stride == 4u * index_size && (vat & 0x1E00u) == 0x1000u :
         color8_indexed ? draw.stride == 3u :
         strip && (material_only || vcd == 0x6600u) && draw.stride == (material_only ? 4u : 6u));
    const auto expected_indexed_vat = fixed_xyz ? 0x50E16007u : float_xyz_rgba8_s16_st;
    const auto quad_vat = vat & used_vat_fields;
    const bool direct_fixed_uv = !indexed && !quad_indexed_uv && texcoord_mode == 1u &&
                                 quad_vat == float_xyz_rgba8_rgba8_s16_st;
    const auto direct_quad_stride = (two_colors ? 20u : 16u) + (direct_fixed_uv ? 4u : 8u);
    const bool supported_layout = indexed ?
        (index_layout && (vat & indexed_vat_fields) == (expected_indexed_vat & indexed_vat_fields)) :
        color_quad ? (vat & 0x1E00Fu) == 0x16009u && draw.stride == 16u :
        ((two_colors || vcd == 0x2200u || vertex_matrix) &&
         (quad_indexed_uv || (!vertex_matrix && gx.cp_state(0x60) == 1u)) &&
         (quad_vat == float_xyz_rgba8_rgba8_float_st || direct_fixed_uv) &&
         draw.stride == (quad_indexed_uv ? 17u + unsigned(vertex_matrix) : direct_quad_stride));
    if (!supported_layout || vertices.size() != std::size_t{draw.count} * draw.stride)
        return std::unexpected("GX vertex layout is outside the boot renderer");

    // The startup shader handles texture modulation, a secondary RGB
    // add when enabled, and direct raster color.
    const auto alpha = gx.bp_state(0xF3);
    const auto color_combine = gx.bp_state(0xC0), alpha_combine = gx.bp_state(0xC1);
    const bool textured = color_combine == 0x08F8AFu && alpha_combine == 0x08F2F0u;
    const auto gen_mode = gx.bp_state(0);
    const bool alpha_always = (alpha >> 16) == 0x3Fu;
    const bool alpha_greater = (alpha >> 16) == 0x3Cu;
    const auto order = gx.bp_state(0x28);
    const bool projected = strip && (gen_mode & ~0xC000u) == 0x412u;
    const auto stages = gen_mode & ~0xC000u;
    const bool indirect_mask = indexed && stages == 0x10813u;
    const bool indirect = indexed && (indirect_mask || stages == 0x10413u);
    const bool second_texture = projected || indirect;
    const bool texture_alpha_compare = two_colors && (gen_mode & ~0xC000u) == 0x21u &&
        (order & 0x3FFu) == 0x40u && color_combine == 0x08FFF2u && alpha_combine == 0x3B98F0u;
    if (indexed) {
        const bool valid_stages = indirect ?
            (order >> 12) == 0x3C9u && gx.bp_state(0xC2) == 0x0808EFu && gx.bp_state(0xC3) == 0x08FF80u &&
            gx.bp_state(0x10) == 0u && gx.bp_state(0x11) == 0x270u && (gx.bp_state(0x27) & 63u) == 0x12u &&
            (!indirect_mask || ((gx.bp_state(0x29) & 0x3FFu) == 0x3D3u && gx.bp_state(0xC4) == 0x0CEF90u &&
                                gx.bp_state(0xC5) == 0x08FF80u && gx.bp_state(0x12) == 0u)) :
            projected ? ((order >> 12) & ~7u) == 0x3C8u && gx.bp_state(0xC2) == 0x080F8Fu && gx.bp_state(0xC3) == 0x08FF80u :
            (gen_mode & ~0xC000u) == 0x11u;
        if (!valid_stages || (order & 0x3FFu) != 0x40u ||
            !textured || (!alpha_always && !alpha_greater))
            return std::unexpected("GX indexed draw requires an unsupported TEV program");
    } else if (two_colors) {
        const bool add_secondary = gen_mode == 0x421u && order == 0x080040u && textured &&
            gx.bp_state(0xC2) == 0x08FAC0u && gx.bp_state(0xC3) == 0x08FF80u;
        if ((!texture_alpha_compare && !add_secondary) || !alpha_greater)
            return std::unexpected("GX textured quad requires an unsupported TEV program");
    } else if (color_quad) {
        if ((gen_mode & ~0xC000u) != 0x10u || (order & 0x3FFu) != 0u ||
            color_combine != 0x08FFFAu || alpha_combine != 0x08FFD0u || (!alpha_always && !alpha_greater))
            return std::unexpected("GX color quad requires an unsupported TEV program");
    } else if (quad_indexed_uv) {
        if ((gen_mode & ~0xC000u) != 0x11u || (order & 0x3FFu) != 0x40u || !textured ||
            (!alpha_always && !alpha_greater))
            return std::unexpected("GX quad with indexed UVs requires an unsupported TEV program");
    } else if (gx.bp_state(0) != 0x4011u || (gx.bp_state(0x28) & 0x3FFu) != 0x40u ||
               (!textured && (color_combine != 0x08FFFAu || alpha_combine != 0x08FFD0u)) ||
               (!alpha_greater && (alpha & 0xFFFF00u) != 0x1CFF00u)) {
        return std::unexpected("GX single-stage quad requires an unsupported TEV program");
    }
    const auto pe = gx.bp_state(0x43), destination_alpha = gx.bp_state(0x42);
    const bool rgba6 = (pe & 7u) == 1u;
    // Logic mode is ignored when blending is enabled.
    const auto blend = gx.bp_state(0x41) & 0xFFFu;
    const auto z_mode = gx.bp_state(0x40);
    const bool early_depth = normal_indexed && z_mode == 0x13u && blend == 0x4BCu && pe == 0x41u;
    const bool additive_depth = color8_indexed ? (z_mode == 0x13u || z_mode == 0x03u) :
        (quad_indexed_uv && z_mode == 0x03u) ||
        (two_colors && !texture_alpha_compare && (z_mode == 0x03u || z_mode == 0x0Fu));
    const bool additive = additive_depth && blend == 0x43Du && pe == 1u && !alpha_always;
    const bool strict_blend = normal_indexed && z_mode == 0x13u && blend == 0x4BDu && pe == 1u && !alpha_always;
    const bool read_only_blend = blend == 0x4ADu && alpha_always &&
        ((strip && z_mode == 0x07u && pe == 0x41u) || (quad_indexed_uv && z_mode == 0x03u && pe == 1u));
    const bool strict_read_only = (color_quad || normal_material || (normal_indexed && indirect)) && z_mode == 0x03u && blend == 0x4BDu && pe == 1u && !alpha_always;
    const bool supported_pixel = early_depth || additive || strict_blend || read_only_blend || strict_read_only || (strip ?
        (z_mode == 0x17u &&
         (alpha_always ? blend == 0x4BCu && pe == 0x41u : blend == 0x4BDu && pe == 1u)) :
        (!indexed && z_mode == (texture_alpha_compare ? 0x06u : 0x0Fu) && blend == 0x4BDu && pe <= 1u));
    if (!supported_pixel || (!rgba6 && destination_alpha != 0u) ||
        (rgba6 && (destination_alpha & ~255u) != 0x100u))
        return std::unexpected("GX draw requires unsupported EFB, depth or blend state");

    const bool primary_stq = strip && !normal_indexed && !color8_indexed;
    const auto texgen_count = color_quad ? 0u : indirect ? 3u : projected ? 2u : 1u;
    if ((gx.xf_state(0x1009) & 3u) != (two_colors ? 2u : 1u) || (gx.xf_state(0x103F) & 15u) != texgen_count ||
        (second_texture && ((gx.xf_state(0x1041) & 0xFFEu) != 6u || (gx.xf_state(0x1051) & 0x100u))) ||
        (indirect && ((gx.xf_state(0x1042) & 0xFFEu) != 0x280u || (gx.xf_state(0x1052) & 0x100u))) ||
        (texgen_count && ((gx.xf_state(0x1040) & 0xFFEu) != (primary_stq ? 0x282u : 0x280u) ||
                          (gx.xf_state(0x1050) & 0x100u))) ||
        gx.xf_state(0x1026) > 1u)
        return std::unexpected("GX quad requires unsupported XF state");
    const auto color_control = gx.xf_state(0x100E), alpha_control = gx.xf_state(0x1010);
    const auto light_mode = color_control & ~1u;
    constexpr uint32_t light_mask = 0x783Cu;
    const bool rgb_lit = (color_control & 2u) != 0u, alpha_lit = (alpha_control & 2u) != 0u;
    const bool rgb_lights = rgb_lit && (color_control & light_mask);
    const bool alpha_lights = alpha_lit && (alpha_control & light_mask);
    const bool directional_or_spot = normal_indexed && (light_mode == 0x706u || light_mode == 0x506u);
    if ((rgb_lights && !directional_or_spot) || alpha_lights)
        return std::unexpected("GX draw requires an unsupported lighting mode");
    const auto color_source = color_control & 1u, alpha_source = alpha_control & 1u;
    const bool rgb_ambient_vertex = rgb_lit && (color_control & 64u);
    const bool alpha_ambient_vertex = alpha_lit && (alpha_control & 64u);
    const bool needs_vertex_color = color_source || alpha_source || rgb_ambient_vertex || alpha_ambient_vertex;
    if ((!indexed && (color_source != 1u || alpha_source != 1u)) ||
        (two_colors && ((gx.xf_state(0x100F) & 3u) != 1u || (gx.xf_state(0x1011) & 3u) != 1u)) ||
        (material_only && needs_vertex_color))
        return std::unexpected("GX draw requires an unsupported material source");
    const auto material = gx.xf_state(0x100C);

    auto vertex_buffer = std::move(result.vertices);
    vertex_buffer.clear();
    result = BootQuad{.vertices = std::move(vertex_buffer)};
    using Cull = BootQuad::Cull;
    constexpr std::array indexed_cull{Cull::none, Cull::back, Cull::front, Cull::both};
    const bool decode_cull = indexed || color_quad || texture_alpha_compare || quad_indexed_uv || direct_fixed_uv;
    result.cull = decode_cull ? indexed_cull[(gen_mode >> 14) & 3u] : (two_colors ? Cull::none : Cull::front);
    using Primitive = BootQuad::Primitive;
    result.primitive = strip ? Primitive::strip : triangles ? Primitive::triangles : Primitive::quads;
    result.depth_test = indexed || color_quad || (additive && z_mode != 0x0Fu) || quad_indexed_uv;
    result.depth_write = (z_mode & 0x10u) != 0;
    result.early_depth = early_depth;
    result.depth_less = (z_mode & 0x0Eu) == 2u;
    result.blend = (blend & 1u) != 0;
    result.additive = additive;
    result.alpha_reference = alpha_always ? 256u : alpha & 255u;
    if (texture_alpha_compare) {
        const auto selector = (gx.bp_state(0xF6u) >> 9) & 31u;
        if (selector >= 8u && selector < 16u)
            return std::unexpected("GX alpha combiner selects a reserved constant");
        result.texture_alpha_reference = selector < 8u ? tev_fractions[selector] :
            gx.tev_component(selector & 3u, (selector - 16u) >> 2, true) & 255u;
        result.texture_alpha_pass = gx.tev_component(1, 3, false) & 255u;
    }
    result.rgba6 = rgba6;
    if (rgba6 && (blend & 0x10u)) result.destination_alpha = destination_alpha & 255u;
    const auto fog = gx.bp_state(0xF1);
    if ((result.depth_test || texture_alpha_compare || additive) && (fog >> 21) != 0) {
        if ((fog >> 21) != 2 || (gx.bp_state(0xE8) & 0x400u))
            return std::unexpected("GX indexed draw requires an unsupported fog mode");
        result.fog_a = std::bit_cast<float>((gx.bp_state(0xEE) & 0xFFFFFu) << 12);
        result.fog_c = std::bit_cast<float>((fog & 0xFFFFFu) << 12);
        result.fog_b = gx.bp_state(0xEF);
        result.fog_shift = gx.bp_state(0xF0) & 31u;
        result.fog_color = gx.bp_state(0xF2) | 0x1000000u;
        result.perspective_fog = !(fog & 0x100000u);
        if (!std::isfinite(result.fog_a) || !std::isfinite(result.fog_c))
            return std::unexpected("GX fog contains non-finite coefficients");
    }
    if (textured || texture_alpha_compare) {
        auto texture = texture_at(gx, mem1, 0);
        if (!texture) return std::unexpected(texture.error());
        result.texture = *texture;
    } else {
        static constexpr std::array<uint8_t, 4> white{255, 255, 255, 255};
        result.texture = {.bytes = white, .width = 1, .height = 1};
    }
    if (second_texture) {
        auto texture = texture_at(gx, mem1, (order >> 12) & 7u);
        if (!texture) return std::unexpected(texture.error());
        result.projected_texture = *texture;
    }
    if (indirect) {
        auto texture = texture_at(gx, mem1, 2);
        if (!texture) return std::unexpected(texture.error());
        result.indirect.texture = *texture;
        result.indirect.matrix = {gx.bp_state(6), gx.bp_state(7), gx.bp_state(8)};
        result.indirect.scale = gx.bp_state(0x25) & 255u;
        const auto mix = tev_color(gx, (gx.bp_state(0xF6) >> 14) & 31u);
        if (!mix) return std::unexpected(mix.error());
        result.indirect.color_mix = *mix;
        if (indirect_mask) {
            auto mask = texture_at(gx, mem1, 3);
            if (!mask) return std::unexpected(mask.error());
            result.indirect.mask = *mask;
            const auto color = tev_color(gx, (gx.bp_state(0xF7) >> 4) & 31u);
            if (!color) return std::unexpected(color.error());
            result.indirect.mask_color = *color;
        }
    }

    const auto scissor_offset = gx.bp_state(0x59);
    const int32_t x_bias = int32_t((scissor_offset & 0x3FFu) * 2u);
    const int32_t y_bias = int32_t(((scissor_offset >> 10) & 0x3FFu) * 2u);
    const auto tl = gx.bp_state(0x20), br = gx.bp_state(0x21);
    result.left = int32_t((tl >> 12) & 0x7FFu) - x_bias;
    result.top = int32_t(tl & 0x7FFu) - y_bias;
    result.right = int32_t((br >> 12) & 0x7FFu) - x_bias + 1;
    result.bottom = int32_t(br & 0x7FFu) - y_bias + 1;

    const auto matrices = (indexed || quad_indexed_uv) ? gx.cp_state(0x30) : gx.xf_state(0x1018);
    const auto pm = (matrices & 63u) * 4u;
    const auto tm = ((matrices >> 6) & 63u) * 4u;
    const auto tm1 = ((matrices >> 12) & 63u) * 4u;
    const auto tm2 = ((matrices >> 18) & 63u) * 4u;
    const auto normal_index = matrices & 31u;
    const auto ambient = gx.xf_state(0x100A), light_color = gx.xf_state(0x603);
    if ((!vertex_matrix && pm > 61u * 4u) || (textured && tm > (primary_stq ? 61u : 62u) * 4u) || (second_texture && tm1 > 61u * 4u) ||
        (indirect && tm2 > 62u * 4u))
        return std::unexpected("GX quad matrix extends past XF position storage");
    const bool perspective = gx.xf_state(0x1026) == 0;
    const bool dual = gx.xf_state(0x1012) & 1u;
    const auto scale = [&](unsigned coord, const BootTexture& texture) {
        return std::array{float((gx.bp_state(static_cast<uint8_t>(0x30 + 2 * coord)) & 0xFFFFu) + 1u) / float(texture.width),
                          float((gx.bp_state(static_cast<uint8_t>(0x31 + 2 * coord)) & 0xFFFFu) + 1u) / float(texture.height)};
    };
    const auto scale0 = scale(0, result.texture);
    const auto scale1 = second_texture ? scale(1, result.projected_texture) : std::array{1.f, 1.f};
    const auto scale2 = indirect ? scale(2, result.indirect.texture) : std::array{1.f, 1.f};
    if (projected) {
        // A non-finite matrix coefficient invalidates the projected coordinate
        // for every vertex, including under a dual-texture transform.
        for (unsigned i = 0; i < 12u; ++i) {
            if (!std::isfinite(xf_float(gx, tm1 + i))) {
                result.invalid_projected_texture = true;
                break;
            }
        }
    }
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

    const unsigned xyz_bytes = fixed_xyz ? 6u : 12u;
    const float position_scale = 1.f / float(1u << ((vat >> 4) & 31u));
    constexpr float normal_scale = 1.f / 16384.f;
    result.vertices.reserve(draw.count);
    for (unsigned i = 0; i < draw.count; ++i) {
        const auto* raw = vertices.data() + i * draw.stride;
        const auto attribute = [&](unsigned array, unsigned slot, unsigned size) {
            const auto* field = raw + slot * index_size;
            const bool byte_index = array == 4u ? texcoord_mode == 2u : byte_indices;
            return indexed_attribute(gx, mem1, array, byte_index ? uint16_t(*field) : be16(field), size);
        };
        const auto* xyz = indexed ? attribute(0, 0, xyz_bytes) : raw + unsigned(vertex_matrix);
        const auto position_matrix = vertex_matrix ? unsigned(raw[0] & 63u) * 4u : pm;
        if (position_matrix > 61u * 4u) return std::unexpected("GX vertex matrix extends past XF position storage");
        const auto* normal = rgb_lights ? attribute(1, 1, xyz_bytes) : nullptr;
        const unsigned color_slot = normal_indexed ? 2u : 1u;
        const auto* rgba = indexed ? nullptr : xyz + 12;
        if (indexed && needs_vertex_color) rgba = attribute(2, color_slot, 4);
        const unsigned texcoord_slot = material_only ? (normal_indexed ? 2u : 1u) : color_slot + 1u;
        const auto* texcoord = color_quad ? nullptr : indexed ? attribute(4, texcoord_slot, 4) :
            quad_indexed_uv ? indexed_attribute(gx, mem1, 4, xyz[16], 8) : raw + (two_colors ? 20 : 16);
        if (!xyz || (rgb_lights && !normal) || (!rgba && needs_vertex_color) || (!color_quad && !texcoord))
            return std::unexpected("GX indexed vertex attribute is outside MEM1");
        const auto object = read_xyz(xyz, fixed_xyz, position_scale);
        const std::array position{object[0], object[1], object[2], 1.f};
        const auto x = transform(gx, position_matrix, position), y = transform(gx, position_matrix + 4, position),
                   z = transform(gx, position_matrix + 8, position);
        const auto w = perspective ? -z : 1.f;
        const auto translate = perspective ? z : 1.f;
        const auto cx = xf_float(gx, 0x1020) * x + xf_float(gx, 0x1021) * translate;
        const auto cy = xf_float(gx, 0x1022) * y + xf_float(gx, 0x1023) * translate;
        const auto cz = xf_float(gx, 0x1024) * z + xf_float(gx, 0x1025);
        const auto fixed_st = [&](const uint8_t* p) {
            return float(std::bit_cast<int16_t>(be16(p))) / float(1u << ((vat >> 25) & 31u));
        };
        const bool fixed_uv = indexed || direct_fixed_uv;
        const auto uv = color_quad ? std::array{0.f, 0.f, 1.f, 1.f} :
            std::array{fixed_uv ? fixed_st(texcoord) : be_float(texcoord),
                       fixed_uv ? fixed_st(texcoord + 2) : be_float(texcoord + 4), 1.f, 1.f};

        BootQuad::Vertex vertex{
            {(2.f * vx / 640.f) * cx + (2.f * x_origin / 640.f - 1.f) * w,
             (2.f * vy / 528.f) * cy + (2.f * y_origin / 528.f - 1.f) * w,
             (far_z * w + zrange * cz) / 16777216.f, w},
            color_quad ? std::array{0.f, 0.f, 1.f} : texgen(tm, 0, uv, primary_stq, scale0), {}, {},
            second_texture && !result.invalid_projected_texture ? texgen(tm1, 1, position, true, scale1) :
                std::array{0.f, 0.f, 1.f},
            indirect ? texgen(tm2, 2, uv, false, scale2) : std::array{0.f, 0.f, 1.f}};
        const auto finite = [](float v) { return std::isfinite(v); };
        if (!std::ranges::all_of(vertex.position, finite) || !std::ranges::all_of(vertex.texture, finite))
            return std::unexpected("GX draw contains non-finite position or primary texture coordinates");
        const bool valid_projection = std::ranges::all_of(vertex.projected_texture, finite);
        if (indirect && (!valid_projection || !std::ranges::all_of(vertex.indirect_texture, finite)))
            return std::unexpected("GX indirect draw contains non-finite texture coordinates");
        if (!valid_projection) {
            // Use the base surface when Vulkan cannot sample the projected coordinates portably.
            result.invalid_projected_texture = true;
            vertex.projected_texture = {0.f, 0.f, 1.f};
        }
        float diffuse = 0.f;
        if (rgb_lights) {
            const auto direction = read_xyz(normal, fixed_xyz, normal_scale);
            diffuse = diffuse_light(gx, normal_index, direction, {x, y, z}, light_mode == 0x706u);
        }
        for (unsigned c = 0; c < 4; ++c) {
            const unsigned shift = 24 - 8 * c;
            const bool alpha_channel = c == 3;
            const auto base = (alpha_channel ? alpha_source : color_source) ? rgba[c] : uint8_t(material >> shift);
            int illumination = 255;
            if (alpha_channel ? alpha_lit : rgb_lit) {
                const auto amb = (alpha_channel ? alpha_ambient_vertex : rgb_ambient_vertex) ? rgba[c] : uint8_t(ambient >> shift);
                const int contribution = alpha_channel ? 0 : static_cast<int>(std::round(diffuse * uint8_t(light_color >> shift)));
                illumination = std::min(255, amb + contribution);
            }
            vertex.color[c] = static_cast<uint8_t>((base * (illumination + (illumination >> 7))) >> 8);
        }
        if (two_colors && !texture_alpha_compare) std::copy_n(raw + 16, 4, vertex.secondary.begin());
        result.vertices.push_back(vertex);
    }
    if (result.invalid_projected_texture) result.projected_texture = {};
    return {};
}

std::expected<BootQuad, const char*> decode_boot_quads(
    const BootGx& gx, const BootGx::Draw& draw, std::span<const uint8_t> vertices,
    std::span<const uint8_t> mem1) {
    BootQuad result;
    if (auto decoded = decode_boot_quads(gx, draw, vertices, mem1, result); !decoded)
        return std::unexpected(decoded.error());
    return result;
}

} // namespace qilin
