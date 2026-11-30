// Exercise the same offscreen framebuffer path used by the boot probe.
#include "boot_vulkan.hpp"

#include <print>
#include <stdexcept>

int main() {
    try {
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

        qilin::BootVulkan host;
        qilin::BootGx::EfbCopy copy{.x = 3, .y = 2, .width = 8, .height = 4, .destination = 32, .stride = 32,
            .to_xfb = true, .clear = true, .control = 0x4800, .y_scale = 256, .pixel_format = 0,
            .blend = 8, .depth_mode = 16, .clear_ar = 0xFF11, .clear_gb = 0x7FCD, .clear_z = 0x345678};
        const auto expect_copy = [&] {
            if (const auto* error = host.copy(copy, 4096)) throw std::runtime_error(error);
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
        draw.width = draw.height = 1;
        draw.left = draw.top = 32;
        draw.right = 608;
        draw.bottom = 496;
        std::array<uint8_t, 4> texel{160, 60, 20, 255};
        draw.texture = texel;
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
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(320, 264) != std::array<uint8_t, 4>{88, 70, 33, 255} ||
            host.read_xfb_pixel(1, 1) != std::array<uint8_t, 4>{0, 0, 0, 255})
            throw std::runtime_error("Textured quad, alpha test, culling or scissor did not match expected pixels");

        // RGBA6 stores a constant six-bit alpha, while RGB blends with TEV alpha.
        copy.pixel_format = 1;
        copy.clear = true;
        copy.blend = 24;
        copy.clear_ar = 0xA103;
        copy.clear_gb = 0x070B;
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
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
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        const auto blended = host.read_xfb_pixel(320, 264);
        if (blended[0] < 125 || blended[0] > 128 || blended[1] != 2 || blended[2] != 4 || blended[3] != 16 ||
            host.read_xfb_pixel(1, 1) != std::array<uint8_t, 4>{0, 4, 8, 162})
            throw std::runtime_error("RGBA6 clear, source-alpha blending or constant destination alpha was incorrect");

        draw.alpha_reference = 0;
        draw.destination_alpha = 252;
        texel = {2, 2, 2, 255};
        host.draw(draw);
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        constexpr std::array<uint8_t, 4> low{0, 0, 0, 255}, high{4, 4, 4, 255};
        if (host.read_xfb_pixel(320, 264) != low || host.read_xfb_pixel(321, 264) != high ||
            host.read_xfb_pixel(320, 265) != high || host.read_xfb_pixel(321, 265) != low)
            throw std::runtime_error("RGBA6 dither pattern did not match the expected pixels");

        copy.clear = true;
        copy.clear_z = 0xFFFFFFu;
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        copy.clear = false;
        draw.triangle_strip = draw.depth_test = true;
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
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        const auto fogged_a = host.read_xfb_pixel(160, 220);
        const auto fogged_b = host.read_xfb_pixel(480, 300);
        if (fogged_a != std::array<uint8_t, 4>{190, 0, 60, 16} || fogged_b != fogged_a)
            throw std::runtime_error("Strip winding, linear fog, opaque alpha or depth ordering was incorrect");

        draw.cmpr = true;
        draw.wrap_s = draw.wrap_t = qilin::BootQuad::Wrap::repeat;
        draw.width = draw.height = 4;
        draw.mip_levels = 3;
        std::array<uint8_t, 96> mip_chain{};
        mip_chain[0] = 0xF8;
        mip_chain[32] = 0xF8;
        mip_chain[65] = 0x1F;
        draw.texture = mip_chain;
        for (auto& vertex : draw.vertices) {
            vertex.position[2] = 0.125f;
            vertex.texture = {vertex.position[0] * 1024.f, vertex.position[1] * 1024.f, 1.f};
        }
        host.draw(draw);
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(320, 264) != std::array<uint8_t, 4>{0, 0, 255, 16})
            throw std::runtime_error("CMPR mip selection did not use the uploaded last level");

        // A late alpha test must suppress both depth and the constant-alpha replay.
        draw.texture = texel;
        draw.cmpr = false;
        draw.width = draw.height = draw.mip_levels = 1;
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
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        const auto blend = host.read_xfb_pixel(320, 264);
        if (blend[0] != 128 || blend[1] != 0 || blend[2] < 126 || blend[2] > 128 || blend[3] != 81)
            throw std::runtime_error("Blended strip's late alpha test or depth-tested alpha replay was incorrect");

        const auto& props = host.properties();
        std::println("Vulkan {}.{}.{} on {}: RGBA6, triangle strip depth and fog, CMPR mip sampling, and XFB readback passed.",
            VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
            VK_API_VERSION_PATCH(props.apiVersion), props.deviceName);
        return 0;
    } catch (const std::exception& error) {
        std::println(stderr, "{}", error.what());
        return 1;
    }
}
