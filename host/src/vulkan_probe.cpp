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
        draw.cull_front = true;
        texel = {0, 0, 255, 255};
        host.draw(draw);
        copy.width = 640;
        copy.height = 528;
        copy.stride = 1280;
        if (const auto* error = host.copy(copy, 1024 * 1024)) throw std::runtime_error(error);
        if (host.read_xfb_pixel(320, 264) != std::array<uint8_t, 4>{88, 70, 33, 255} ||
            host.read_xfb_pixel(1, 1) != std::array<uint8_t, 4>{0, 0, 0, 255})
            throw std::runtime_error("Textured quad, alpha test, culling or scissor did not match expected pixels");

        const auto& props = host.properties();
        std::println("Vulkan {}.{}.{} on {}: textured draw, EFB copy, rectangular clear and XFB readback passed.",
            VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
            VK_API_VERSION_PATCH(props.apiVersion), props.deviceName);
        return 0;
    } catch (const std::exception& error) {
        std::println(stderr, "{}", error.what());
        return 1;
    }
}
