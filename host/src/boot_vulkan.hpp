#pragma once

#include "boot_gx.hpp"

#include <volk.h>

namespace qilin {

// Offscreen color and depth for the boot probe, with the latest XFB on the GPU.
class BootVulkan {
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageAspectFlags aspect = 0;
    };

    VkInstance instance_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer command_ = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties_{};
    VkPhysicalDeviceMemoryProperties memory_{};
    Image color_, depth_, xfb_;
    uint32_t xfb_width_ = 0, xfb_height_ = 0;

    void init();
    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags required) const;
    void create_image(Image&, VkFormat, VkImageAspectFlags, VkImageUsageFlags);
    void destroy_image(const Image&);
    void transition(Image&, VkImageLayout);
    void begin();
    void submit();
    void render_clear(VkRect2D, const VkClearValue* color, const VkClearValue* depth);

public:
    BootVulkan() = default;
    BootVulkan(const BootVulkan&) = delete;
    BootVulkan& operator=(const BootVulkan&) = delete;
    ~BootVulkan();

    const char* copy(const BootGx::EfbCopy&, size_t mem1_size);
    std::array<uint8_t, 4> read_xfb_pixel(uint32_t x, uint32_t y);
    const VkPhysicalDeviceProperties& properties() const { return properties_; }
};

} // namespace qilin
