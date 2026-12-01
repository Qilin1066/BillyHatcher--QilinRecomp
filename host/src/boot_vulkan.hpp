#pragma once

#include "boot_quad.hpp"

#include <volk.h>

namespace qilin {

// Offscreen color and depth for the boot probe, with the latest XFB on the GPU.
class BootVulkan {
public:
    struct Output {
        const char* extension = nullptr;
        void* context = nullptr;
        VkSurfaceKHR (*create_surface)(void*, VkInstance) = nullptr;
        VkExtent2D (*extent)(void*) = nullptr;
    };

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageAspectFlags aspect = 0;
        uint32_t levels = 1;
    };

    Output output_;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFence acquire_fence_ = VK_NULL_HANDLE;
    VkExtent2D swapchain_extent_{}, swapchain_client_{};
    std::vector<Image> swapchain_images_;
    uint64_t presented_frames_ = 0;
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
        BootTexture::Palette palette_format = BootTexture::Palette::ia8;
        std::vector<uint8_t> palette;
    };

    Image color_, depth_;
    struct Xfb {
        Image image;
        VkExtent2D extent{};
        uint32_t address = 0;
        uint64_t generation = 0;
    };
    std::array<Xfb, 4> xfbs_{};
    Xfb* latest_xfb_ = nullptr;
    uint64_t xfb_generation_ = 0, presented_generation_ = 0;
    std::optional<uint32_t> scanout_address_;
    VkFormat depth_format_ = VK_FORMAT_UNDEFINED;
    bool permit_dual_source_ = true, dual_source_ = false;
    std::array<Texture, 16> textures_;
    std::vector<Image> retired_textures_;
    uint64_t draw_serial_ = 0;
    std::array<VkSampler, 18> samplers_{};
    VkDescriptorSetLayout texture_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptors_ = VK_NULL_HANDLE;
    static constexpr uint32_t texture_slots = 4;
    static constexpr uint32_t batch_draw_limit = 256;
    std::array<VkDescriptorSet, batch_draw_limit> texture_sets_{};
    static constexpr uint32_t binding_history = 16;
    std::array<std::array<VkDescriptorImageInfo, texture_slots>, binding_history> recent_bindings_{};
    VkDescriptorSet bound_textures_ = VK_NULL_HANDLE;
    VkPipeline bound_pipeline_ = VK_NULL_HANDLE;
    uint32_t batch_draws_ = 0, batch_texture_sets_ = 0, batch_xfb_copies_ = 0;
    bool recording_ = false, drawing_ = false;
    uint64_t submissions_ = 0, draw_passes_ = 0, descriptor_updates_ = 0;
    VkPipelineLayout quad_layout_ = VK_NULL_HANDLE;
    enum Pipeline {
        blended, additive_color, alpha_only, opaque_depth, opaque_early_depth, blended_depth, alpha_depth,
        blended_mark, additive_mark, alpha_marked, blended_dual, additive_dual, blended_depth_dual, additive_depth_dual,
        pipeline_count
    };
    std::array<VkPipeline, pipeline_count> quad_pipelines_{};
    VkBuffer upload_ = VK_NULL_HANDLE;
    VkDeviceMemory upload_memory_ = VK_NULL_HANDLE;
    VkDeviceSize upload_capacity_ = 0, upload_used_ = 0;
    uint8_t* upload_data_ = nullptr;
    void init();
    Xfb* find_xfb(uint32_t address);
    Xfb& prepare_xfb(uint32_t address);
    std::optional<uint32_t> acquire_window_image();
    bool update_swapchain();
    void blit_window_frame(uint32_t index, Xfb& frame);
    bool present_window_frame(uint32_t index);
    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags required) const;
    void create_image(Image&, VkExtent3D, VkFormat, VkImageAspectFlags, VkImageUsageFlags, uint32_t levels = 1);
    void create_quad_pipeline();
    void bind_pipeline(Pipeline);
    Texture& choose_texture(const BootTexture&);
    VkSampler choose_sampler(const BootTexture&);
    void ensure_upload(VkDeviceSize);
    VkDeviceSize reserve_upload(VkDeviceSize);
    void destroy_upload();
    void initialize_efb();
    void destroy_image(const Image&);
    void transition(Image&, VkImageLayout);
    void begin();
    void begin_draws();
    void end_draws();
    void submit();
    void make_transfer_host_visible();
    std::span<const uint8_t> read_image(Image&, VkImageAspectFlags, VkOffset3D, VkExtent3D);
    void render_clear(VkRect2D, const VkClearValue* color, const VkClearValue* depth);

public:
    BootVulkan() = default;
    explicit BootVulkan(Output output, bool permit_dual_source = true)
        : output_(output), permit_dual_source_(permit_dual_source) {}
    BootVulkan(const BootVulkan&) = delete;
    BootVulkan& operator=(const BootVulkan&) = delete;
    ~BootVulkan();

    const char* copy(const BootGx::EfbCopy&, std::span<uint8_t> mem1);
    void draw(const BootQuad&);
    struct Frame {
        uint32_t width, height;
        std::vector<uint8_t> rgba;
    };
    bool select_scanout(std::optional<uint32_t> address);
    std::optional<Frame> capture_xfb(std::optional<uint32_t> address = std::nullopt);
    uint32_t read_efb_depth(uint32_t x, uint32_t y);
    std::array<uint8_t, 4> read_xfb_pixel(uint32_t x, uint32_t y);
    bool uses_dual_source() const { return dual_source_; }
    uint64_t descriptor_updates() const { return descriptor_updates_; }
    uint64_t draw_passes() const { return draw_passes_; }
    uint64_t submissions() const { return submissions_; }
    uint64_t presented_frames() const { return presented_frames_; }
    const VkPhysicalDeviceProperties& properties() const { return properties_; }
};

} // namespace qilin
