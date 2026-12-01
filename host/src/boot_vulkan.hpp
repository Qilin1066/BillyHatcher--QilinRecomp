#pragma once

#include "boot_quad.hpp"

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
        uint32_t levels = 1;
    };

    VkInstance instance_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer command_ = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties_{};
    VkPhysicalDeviceMemoryProperties memory_{};
    struct Texture {
        Image image;
        VkExtent2D extent{};
        std::vector<uint8_t> source;
        uint64_t last_used = 0;
        BootTexture::Format format = BootTexture::Format::rgba8;
    };

    Image color_, depth_, xfb_;
    VkFormat depth_format_ = VK_FORMAT_UNDEFINED;
    std::array<Texture, 4> textures_;
    std::vector<Image> retired_textures_;
    uint64_t draw_serial_ = 0;
    std::array<VkSampler, 18> samplers_{};
    VkDescriptorSetLayout texture_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptors_ = VK_NULL_HANDLE;
    static constexpr uint32_t batch_draw_limit = 64;
    std::array<VkDescriptorSet, batch_draw_limit> texture_sets_{};
    uint32_t batch_draws_ = 0;
    bool recording_ = false;
    uint64_t submissions_ = 0;
    VkPipelineLayout quad_layout_ = VK_NULL_HANDLE;
    enum Pipeline { blended, additive_color, alpha_only, opaque_depth, opaque_early_depth, blended_depth, alpha_depth, blended_mark, additive_mark, alpha_marked, pipeline_count };
    std::array<VkPipeline, pipeline_count> quad_pipelines_{};
    VkBuffer upload_ = VK_NULL_HANDLE;
    VkDeviceMemory upload_memory_ = VK_NULL_HANDLE;
    VkDeviceSize upload_capacity_ = 0, upload_used_ = 0;
    uint8_t* upload_data_ = nullptr;
    uint32_t xfb_width_ = 0, xfb_height_ = 0;

    void init();
    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags required) const;
    void create_image(Image&, VkExtent3D, VkFormat, VkImageAspectFlags, VkImageUsageFlags, uint32_t levels = 1);
    void create_quad_pipeline();
    Texture& choose_texture(const BootTexture&);
    VkSampler choose_sampler(const BootTexture&);
    void ensure_upload(VkDeviceSize);
    VkDeviceSize reserve_upload(VkDeviceSize);
    void destroy_upload();
    void initialize_efb();
    void destroy_image(const Image&);
    void transition(Image&, VkImageLayout);
    void begin();
    void submit();
    void make_transfer_host_visible();
    std::span<const uint8_t> read_image(Image&, VkImageAspectFlags, VkOffset3D, VkExtent3D);
    void render_clear(VkRect2D, const VkClearValue* color, const VkClearValue* depth);

public:
    BootVulkan() = default;
    BootVulkan(const BootVulkan&) = delete;
    BootVulkan& operator=(const BootVulkan&) = delete;
    ~BootVulkan();

    const char* copy(const BootGx::EfbCopy&, std::span<uint8_t> mem1);
    void draw(const BootQuad&);
    struct Frame {
        uint32_t width, height;
        std::vector<uint8_t> rgba;
    };
    std::optional<Frame> capture_xfb();
    uint32_t read_efb_depth(uint32_t x, uint32_t y);
    std::array<uint8_t, 4> read_xfb_pixel(uint32_t x, uint32_t y);
    uint64_t submissions() const { return submissions_; }
    const VkPhysicalDeviceProperties& properties() const { return properties_; }
};

} // namespace qilin
