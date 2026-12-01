#include "boot_vulkan.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <format>
#include <stdexcept>
#include <vector>

namespace qilin {
namespace {
#include "../shaders/boot_quad_vert.inc"
#include "../shaders/boot_quad_frag.inc"
#include "../shaders/boot_quad_frag_early.inc"
#include "../shaders/boot_quad_frag_dual.inc"
constexpr VkExtent3D efb_size{640, 528, 1};
constexpr VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;

struct PixelState {
    uint32_t alpha_reference, rgba6, alpha_write, alpha_only;
    uint32_t fog_color, fog_b, fog_shift, perspective_fog;
    float fog_a, fog_c;
    uint32_t projected_texture, texture_alpha_reference, texture_alpha_pass;
    uint32_t indirect_texture, indirect_scale, indirect_color_mix, indirect_mask, indirect_mask_color;
    std::array<uint32_t, 3> indirect_matrix;
};

void require(VkResult result, const char* operation) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::format("{} failed with VkResult {}", operation, int(result)));
}

struct ImageAccess {
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
};

ImageAccess access_for(VkImageLayout layout) {
    switch (layout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
    default: return {};
    }
}
} // namespace

BootVulkan::~BootVulkan() {
    if (device_) {
        if (swapchain_) {
            vkDeviceWaitIdle(device_);
            vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        }
        vkDestroyFence(device_, acquire_fence_, nullptr);
        if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
        for (auto pipeline : quad_pipelines_) vkDestroyPipeline(device_, pipeline, nullptr);
        vkDestroyPipelineLayout(device_, quad_layout_, nullptr);
        vkDestroyDescriptorPool(device_, descriptors_, nullptr);
        vkDestroyDescriptorSetLayout(device_, texture_layout_, nullptr);
        for (const auto sampler : samplers_) vkDestroySampler(device_, sampler, nullptr);
        destroy_upload();
        for (const auto& texture : textures_) destroy_image(texture.image);
        for (const auto& texture : retired_textures_) destroy_image(texture);
        for (const auto& frame : xfbs_) destroy_image(frame.image);
        destroy_image(depth_);
        destroy_image(color_);
        vkDestroyDevice(device_, nullptr);
    }
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (instance_) vkDestroyInstance(instance_, nullptr);
}

void BootVulkan::init() {
    require(volkInitialize(), "Loading Vulkan");
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3)
        throw std::runtime_error("The Vulkan loader must support Vulkan 1.3");

    const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Billy Hatcher QilinRecomp", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo create{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    std::array<const char*, 3> instance_extensions{};
    if (output_.create_surface) {
        instance_extensions[create.enabledExtensionCount++] = VK_KHR_SURFACE_EXTENSION_NAME;
        instance_extensions[create.enabledExtensionCount++] = output_.extension;
    }
#ifdef __APPLE__
    create.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    instance_extensions[create.enabledExtensionCount++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
#endif
    create.ppEnabledExtensionNames = instance_extensions.data();
    require(vkCreateInstance(&create, nullptr, &instance_), "vkCreateInstance");
    volkLoadInstance(instance_);
    if (output_.create_surface) surface_ = output_.create_surface(output_.context, instance_);
    uint32_t count = 0;
    require(vkEnumeratePhysicalDevices(instance_, &count, nullptr), "vkEnumeratePhysicalDevices");
    std::vector<VkPhysicalDevice> devices(count);
    require(vkEnumeratePhysicalDevices(instance_, &count, devices.data()), "vkEnumeratePhysicalDevices");

    VkPhysicalDevice selected = VK_NULL_HANDLE;
    uint32_t family = 0;
    for (auto physical : devices) {
        vkGetPhysicalDeviceProperties(physical, &properties_);
        if (properties_.apiVersion < VK_API_VERSION_1_3) continue;
        VkPhysicalDeviceVulkan13Features supported{};
        supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &supported};
        vkGetPhysicalDeviceFeatures2(physical, &features);
        if (!supported.dynamicRendering || !supported.synchronization2) continue;
        if (surface_) {
            uint32_t extensions = 0;
            require(vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensions, nullptr),
                    "vkEnumerateDeviceExtensionProperties");
            std::vector<VkExtensionProperties> advertised(extensions);
            require(vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensions, advertised.data()),
                    "vkEnumerateDeviceExtensionProperties");
            if (!std::ranges::any_of(advertised, [](const VkExtensionProperties& entry) {
                    return std::string_view{entry.extensionName} == VK_KHR_SWAPCHAIN_EXTENSION_NAME;
                })) continue;
        }
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
        std::vector<VkQueueFamilyProperties> queues(families);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, queues.data());
        for (family = 0; family < families; ++family) {
            if (!queues[family].queueCount || !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            if (surface_) {
                VkBool32 present = VK_FALSE;
                require(vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface_, &present),
                        "vkGetPhysicalDeviceSurfaceSupportKHR");
                if (!present) continue;
            }
            selected = physical;
            dual_source_ = permit_dual_source_ && features.features.dualSrcBlend;
            break;
        }
        if (selected) break;
    }
    if (!selected)
        throw std::runtime_error("No Vulkan 1.3 graphics queue with dynamic rendering and synchronization2");

    physical_ = selected;
    vkGetPhysicalDeviceMemoryProperties(selected, &memory_);
    const float priority = 1.f;
    const VkDeviceQueueCreateInfo queue{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan13Features enabled{};
    enabled.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    enabled.synchronization2 = VK_TRUE;
    enabled.dynamicRendering = VK_TRUE;
    const VkPhysicalDeviceFeatures core_features{.dualSrcBlend = dual_source_};
    VkDeviceCreateInfo device{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &enabled, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .pEnabledFeatures = &core_features};
    std::array<const char*, 2> device_extensions{};
    if (surface_) device_extensions[device.enabledExtensionCount++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#ifdef __APPLE__
    device_extensions[device.enabledExtensionCount++] = "VK_KHR_portability_subset";
#endif
    device.ppEnabledExtensionNames = device_extensions.data();
    require(vkCreateDevice(selected, &device, nullptr, &device_), "vkCreateDevice");
    volkLoadDevice(device_);
    vkGetDeviceQueue(device_, family, 0, &queue_);
    if (surface_) {
        const VkFenceCreateInfo fence{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        require(vkCreateFence(device_, &fence, nullptr, &acquire_fence_), "vkCreateFence (swapchain acquire)");
    }
    const VkCommandPoolCreateInfo pool{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    require(vkCreateCommandPool(device_, &pool, nullptr, &pool_), "vkCreateCommandPool");
    const VkCommandBufferAllocateInfo allocation{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool_,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    require(vkAllocateCommandBuffers(device_, &allocation, &command_), "vkAllocateCommandBuffers");
    create_image(color_, efb_size, color_format, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    constexpr auto required_depth = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    for (auto format : {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT}) {
        VkFormatProperties supported{};
        vkGetPhysicalDeviceFormatProperties(selected, format, &supported);
        if ((supported.optimalTilingFeatures & required_depth) == required_depth) {
            depth_format_ = format;
            break;
        }
    }
    if (depth_format_ == VK_FORMAT_UNDEFINED) throw std::runtime_error("No Vulkan depth and stencil attachment format");
    create_image(depth_, efb_size, depth_format_, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                 VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
}

bool BootVulkan::update_swapchain() {
    const auto client = output_.extent(output_.context);
    if (!client.width || !client.height) return false;
    if (swapchain_ && swapchain_extent_.width && swapchain_client_.width == client.width &&
        swapchain_client_.height == client.height) return true;
    VkSurfaceCapabilitiesKHR caps{};
    const auto surface_result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps);
    if (surface_result == VK_ERROR_OUT_OF_DATE_KHR) return false;
    require(surface_result, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    const auto extent = caps.currentExtent.width == UINT32_MAX ?
        VkExtent2D{std::clamp(client.width, caps.minImageExtent.width, caps.maxImageExtent.width),
                   std::clamp(client.height, caps.minImageExtent.height, caps.maxImageExtent.height)} : caps.currentExtent;
    if (!extent.width || !extent.height) return false;
    swapchain_client_ = client;
    if (swapchain_ && swapchain_extent_.width == extent.width && swapchain_extent_.height == extent.height) return true;
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        throw std::runtime_error("Vulkan surface images cannot receive framebuffer blits");

    uint32_t count = 0;
    require(vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, nullptr),
            "vkGetPhysicalDeviceSurfaceFormatsKHR");
    std::vector<VkSurfaceFormatKHR> formats(count);
    require(vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, formats.data()),
            "vkGetPhysicalDeviceSurfaceFormatsKHR");
    VkSurfaceFormatKHR format{};
    for (auto candidate : formats) {
        if (candidate.format == VK_FORMAT_UNDEFINED) candidate.format = VK_FORMAT_B8G8R8A8_UNORM;
        if (candidate.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR ||
            (candidate.format != VK_FORMAT_B8G8R8A8_UNORM && candidate.format != color_format)) continue;
        VkFormatProperties supported{};
        vkGetPhysicalDeviceFormatProperties(physical_, candidate.format, &supported);
        if (supported.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) {
            format = candidate;
            break;
        }
    }
    if (format.format == VK_FORMAT_UNDEFINED)
        throw std::runtime_error("No compatible 8-bit Vulkan surface format");

    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount) image_count = std::min(image_count, caps.maxImageCount);
    const auto alpha = static_cast<VkCompositeAlphaFlagBitsKHR>(1u << std::countr_zero(caps.supportedCompositeAlpha));
    const VkSwapchainCreateInfoKHR info{.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface_, .minImageCount = image_count, .imageFormat = format.format,
        .imageColorSpace = format.colorSpace, .imageExtent = extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha, .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE, .oldSwapchain = swapchain_};
    VkSwapchainKHR replacement = VK_NULL_HANDLE;
    if (swapchain_) require(vkQueueWaitIdle(queue_), "vkQueueWaitIdle (recreate swapchain)");
    const auto created = vkCreateSwapchainKHR(device_, &info, nullptr, &replacement);
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = replacement;
    swapchain_extent_ = {};
    swapchain_images_.clear();
    if (created == VK_ERROR_OUT_OF_DATE_KHR) return false;
    require(created, "vkCreateSwapchainKHR");
    require(vkGetSwapchainImagesKHR(device_, swapchain_, &count, nullptr), "vkGetSwapchainImagesKHR");
    std::vector<VkImage> images(count);
    require(vkGetSwapchainImagesKHR(device_, swapchain_, &count, images.data()), "vkGetSwapchainImagesKHR");
    for (auto image : images) swapchain_images_.push_back({.image = image, .aspect = VK_IMAGE_ASPECT_COLOR_BIT});
    swapchain_extent_ = extent;
    return true;
}

std::optional<uint32_t> BootVulkan::acquire_window_image() {
    if (!surface_ || !update_swapchain()) return std::nullopt;
    uint32_t index = 0;
    require(vkResetFences(device_, 1, &acquire_fence_), "vkResetFences (swapchain acquire)");
    const auto result = vkAcquireNextImageKHR(device_, swapchain_, 100000000, VK_NULL_HANDLE, acquire_fence_, &index);
    if (result == VK_TIMEOUT || result == VK_NOT_READY) return std::nullopt;
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        swapchain_extent_ = {};
        return std::nullopt;
    }
    if (result != VK_SUBOPTIMAL_KHR) require(result, "vkAcquireNextImageKHR");
    require(vkWaitForFences(device_, 1, &acquire_fence_, VK_TRUE, UINT64_MAX), "vkWaitForFences (swapchain acquire)");
    return index;
}

void BootVulkan::blit_window_frame(uint32_t index, Xfb& frame) {
    auto& output = swapchain_images_[index];
    const auto [width, height] = frame.extent;
    transition(frame.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const auto target_width = swapchain_extent_.width;
    const auto target_height = swapchain_extent_.height;
    const auto scale = std::min(float(target_width) / width, float(target_height) / height);
    const int32_t present_width = std::max(1, int32_t(width * scale));
    const int32_t present_height = std::max(1, int32_t(height * scale));
    const int32_t x = (int32_t(target_width) - present_width) / 2;
    const int32_t y = (int32_t(target_height) - present_height) / 2;
    if (x || y || uint32_t(present_width) != target_width || uint32_t(present_height) != target_height) {
        const VkClearColorValue black{{0.f, 0.f, 0.f, 1.f}};
        const VkImageSubresourceRange layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(command_, output.image, output.layout, &black, 1, &layers);
        transition(output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    constexpr VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const VkImageBlit blit{.srcSubresource = layers, .srcOffsets = {{}, {int32_t(width), int32_t(height), 1}},
        .dstSubresource = layers, .dstOffsets = {{x, y, 0}, {x + present_width, y + present_height, 1}}};
    vkCmdBlitImage(command_, frame.image.image, frame.image.layout, output.image, output.layout, 1, &blit, VK_FILTER_NEAREST);
    transition(output, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}

bool BootVulkan::present_window_frame(uint32_t index) {
    const VkPresentInfoKHR present{.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .swapchainCount = 1, .pSwapchains = &swapchain_, .pImageIndices = &index};
    const auto result = vkQueuePresentKHR(queue_, &present);
    if (result == VK_SUBOPTIMAL_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) swapchain_extent_ = {};
    else require(result, "vkQueuePresentKHR");
    if (result == VK_ERROR_OUT_OF_DATE_KHR) return false;
    ++presented_frames_;
    return true;
}

BootVulkan::Xfb* BootVulkan::find_xfb(uint32_t address) {
    const auto found = std::ranges::find_if(xfbs_, [address](const Xfb& frame) {
        return frame.generation && frame.address == address;
    });
    return found == xfbs_.end() ? nullptr : &*found;
}

BootVulkan::Xfb& BootVulkan::prepare_xfb(uint32_t address) {
    if (auto* existing = find_xfb(address)) return *existing;
    auto& frame = *std::ranges::min_element(xfbs_, {}, &Xfb::generation);
    if (!frame.image.image)
        create_image(frame.image, efb_size, color_format, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    frame.address = address;
    return frame;
}

bool BootVulkan::select_scanout(std::optional<uint32_t> address) {
    if (!surface_) return false;
    scanout_address_ = address;
    auto* frame = address ? find_xfb(*address) : latest_xfb_;
    if (!frame) return false;
    if (frame->generation == presented_generation_) return address.has_value();
    if (auto image = acquire_window_image()) {
        begin();
        end_draws();
        blit_window_frame(*image, *frame);
        submit();
        if (present_window_frame(*image)) {
            presented_generation_ = frame->generation;
            return address.has_value();
        }
    }
    return false;
}

uint32_t BootVulkan::memory_type(uint32_t bits, VkMemoryPropertyFlags required) const {
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & required) == required) return i;
    throw std::runtime_error("No suitable Vulkan memory type");
}

void BootVulkan::create_image(Image& target, VkExtent3D extent, VkFormat format, VkImageAspectFlags aspect, VkImageUsageFlags usage, uint32_t levels) {
    const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = extent, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    require(vkCreateImage(device_, &info, nullptr, &target.image), "vkCreateImage");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, target.image, &requirements);
    const VkMemoryAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size, .memoryTypeIndex = memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    require(vkAllocateMemory(device_, &alloc, nullptr, &target.memory), "vkAllocateMemory (image)");
    require(vkBindImageMemory(device_, target.image, target.memory, 0), "vkBindImageMemory");
    target.aspect = aspect;
    target.levels = levels;
    if (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
        const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = target.image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
            .subresourceRange = {aspect, 0, levels, 0, 1}};
        require(vkCreateImageView(device_, &view, nullptr, &target.view), "vkCreateImageView");
    }
}

void BootVulkan::destroy_image(const Image& image) {
    vkDestroyImageView(device_, image.view, nullptr);
    vkDestroyImage(device_, image.image, nullptr);
    vkFreeMemory(device_, image.memory, nullptr);
}

void BootVulkan::transition(Image& target, VkImageLayout next) {
    const auto source = access_for(target.layout);
    const auto destination = access_for(next);
    const VkImageMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = source.stage, .srcAccessMask = source.access,
        .dstStageMask = destination.stage, .dstAccessMask = destination.access,
        .oldLayout = target.layout, .newLayout = next,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = target.image, .subresourceRange = {target.aspect, 0, target.levels, 0, 1}};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(command_, &dependency);
    target.layout = next;
}

void BootVulkan::begin() {
    if (recording_) return;
    require(vkResetCommandPool(device_, pool_, 0), "vkResetCommandPool");
    const VkCommandBufferBeginInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    require(vkBeginCommandBuffer(command_, &info), "vkBeginCommandBuffer");
    recording_ = true;
    bound_textures_ = VK_NULL_HANDLE;
    bound_pipeline_ = VK_NULL_HANDLE;
}

void BootVulkan::end_draws() {
    if (!drawing_) return;
    vkCmdEndRendering(command_);
    drawing_ = false;
}

void BootVulkan::submit() {
    if (!recording_) return;
    end_draws();
    require(vkEndCommandBuffer(command_), "vkEndCommandBuffer");
    const VkCommandBufferSubmitInfo command{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = command_, .deviceMask = 1};
    const VkSubmitInfo2 info{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .commandBufferInfoCount = 1, .pCommandBufferInfos = &command};
    require(vkQueueSubmit2(queue_, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit2");
    require(vkQueueWaitIdle(queue_), "vkQueueWaitIdle");
    recording_ = false;
    batch_draws_ = batch_texture_sets_ = batch_xfb_copies_ = 0;
    upload_used_ = 0;
    ++submissions_;
    for (const auto& texture : retired_textures_) destroy_image(texture);
    retired_textures_.clear();
}

void BootVulkan::make_transfer_host_visible() {
    const VkMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(command_, &dependency);
}

void BootVulkan::render_clear(VkRect2D area, const VkClearValue* color, const VkClearValue* depth) {
    end_draws();
    if (color) transition(color_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (depth) transition(depth_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo color_info{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = color_.view, .imageLayout = color_.layout,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingAttachmentInfo depth_info{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = depth_.view, .imageLayout = depth_.layout,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    if (color) color_info.clearValue = *color;
    if (depth) depth_info.clearValue = *depth;
    const VkRenderingInfo info{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = area, .layerCount = 1, .colorAttachmentCount = color ? 1u : 0u,
        .pColorAttachments = color ? &color_info : nullptr, .pDepthAttachment = depth ? &depth_info : nullptr};
    vkCmdBeginRendering(command_, &info);
    vkCmdEndRendering(command_);
}

const char* BootVulkan::copy(const BootGx::EfbCopy& copy, std::span<uint8_t> mem1) {
    if (!copy.width || !copy.height || copy.x >= efb_size.width || copy.y >= efb_size.height ||
        copy.width > efb_size.width - copy.x || copy.height > efb_size.height - copy.y)
        return "EFB copy rectangle is outside the boot image";
    if (copy.to_xfb) {
        if ((copy.control & 0x0380u) || ((copy.control & 0x0400u) && (copy.y_scale & 0x1FFu) != 256u))
            return "XFB copy requires scaling or gamma correction";
    } else if (((copy.control >> 4) & 7u) != 5u || (copy.control & 0x8388u) ||
               (copy.width % 4u) || (copy.height % 4u)) {
        return "EFB texture copy format, scaling or coverage is outside the boot backend";
    }
    const unsigned row_bytes = copy.to_xfb ? copy.width * 2u : copy.width * 8u;
    const unsigned rows = copy.to_xfb ? copy.height : copy.height / 4u;
    if (copy.stride < row_bytes || uint64_t{copy.destination} + uint64_t{rows - 1} * copy.stride + row_bytes > mem1.size())
        return "EFB copy destination is outside MEM1";
    if (copy.pixel_format != 0u && copy.pixel_format != 1u)
        return "EFB copy pixel format is outside the boot backend";
    const bool clear_rgb = copy.clear && (copy.blend & 8u);
    const bool clear_alpha = copy.clear && copy.pixel_format == 1u && (copy.blend & 16u);
    if (copy.pixel_format == 1u && clear_rgb != clear_alpha)
        return "EFB copy requires a masked color clear";
    const bool clear_z = copy.clear && (copy.depth_mode & 16u);
    const auto to_float = [rgba6 = copy.pixel_format == 1u](uint32_t value) {
        value &= 255u;
        if (rgba6) value = (value & 252u) | (value >> 6);
        return float(value) / 255.f;
    };
    const VkClearValue color{.color = {{to_float(copy.clear_ar), to_float(copy.clear_gb >> 8),
                                      to_float(copy.clear_gb), copy.pixel_format == 1u ? to_float(copy.clear_ar >> 8) : 1.f}}};
    const VkClearValue depth{.depthStencil = {float(copy.clear_z & 0xFFFFFFu) / 16777216.f, 0}};
    if (!device_) init();
    const unsigned last_row = copy.y + copy.height - 1;
    const unsigned first_sample = (copy.control & 1u) || copy.y == 0 ? copy.y : copy.y - 1;
    const unsigned last_sample = (copy.control & 2u) ? last_row : std::min(last_row + 1, efb_size.height - 1);
    const unsigned sample_height = last_sample - first_sample + 1;
    auto* frame = copy.to_xfb ? &prepare_xfb(copy.destination) : nullptr;
    const bool display_copy = frame && (!scanout_address_ || *scanout_address_ == copy.destination);
    const auto window_image = display_copy ? acquire_window_image() : std::nullopt;
    const auto readback = copy.to_xfb ? 0 : reserve_upload(VkDeviceSize{copy.width} * sample_height * 4);
    begin();
    initialize_efb();
    end_draws();

    transition(color_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    constexpr VkImageSubresourceLayers color_subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    if (frame) {
        frame->extent = {copy.width, copy.height};
        transition(frame->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkImageCopy region{.srcSubresource = color_subresource, .srcOffset = {int32_t(copy.x), int32_t(copy.y), 0},
            .dstSubresource = color_subresource, .extent = {copy.width, copy.height, 1}};
        vkCmdCopyImage(command_, color_.image, color_.layout, frame->image.image, frame->image.layout, 1, &region);
    } else {
        const VkBufferImageCopy region{.bufferOffset = readback, .imageSubresource = color_subresource,
            .imageOffset = {int32_t(copy.x), int32_t(first_sample), 0}, .imageExtent = {copy.width, sample_height, 1}};
        vkCmdCopyImageToBuffer(command_, color_.image, color_.layout, upload_, 1, &region);
        make_transfer_host_visible();
    }
    if (clear_rgb || clear_z) {
        render_clear({{int32_t(copy.x), int32_t(copy.y)}, {copy.width, copy.height}},
                     clear_rgb ? &color : nullptr, clear_z ? &depth : nullptr);
    }
    if (window_image) blit_window_frame(*window_image, *frame);
    // A GPU-only copy can share the next scanout submission. Bound the
    // pending copies even if VI never selects one of the retained addresses.
    const bool wait_for_scanout = frame && surface_ && scanout_address_ && !window_image &&
                                  ++batch_xfb_copies_ < xfbs_.size();
    if (!wait_for_scanout) submit();
    if (frame) {
        frame->generation = ++xfb_generation_;
        latest_xfb_ = frame;
        if (window_image && present_window_frame(*window_image)) presented_generation_ = frame->generation;
        return nullptr;
    }

    const uint64_t filter = uint64_t{copy.filter_low} | (uint64_t{copy.filter_high} << 24);
    const auto tap = [&](unsigned i) { return unsigned((filter >> (6 * i)) & 63u); };
    const unsigned above = tap(0) + tap(1), middle = tap(2) + tap(3) + tap(4), below = tap(5) + tap(6);
    const bool rgba6 = copy.pixel_format == 1u;
    const auto expand = [rgba6](unsigned c) { return rgba6 ? (c & 252u) | (c >> 6) : c; };
    for (unsigned y = copy.y; y <= last_row; ++y) {
        const auto line = [&](unsigned row) { return upload_data_ + readback + std::size_t{row - first_sample} * copy.width * 4; };
        const auto* top = line(y > first_sample ? y - 1 : first_sample);
        const auto* mid = line(y);
        const auto* bottom = line(std::min(y + 1, last_sample));
        const unsigned dy = y - copy.y;
        auto* dest_row = mem1.data() + copy.destination + std::size_t{dy / 4} * copy.stride + (dy % 4) * 8;
        for (unsigned x = 0; x < copy.width; ++x) {
            const auto offset = x * 4;
            const auto channel = [&](unsigned c) {
                const auto sum = above * expand(top[offset + c]) + middle * expand(mid[offset + c]) + below * expand(bottom[offset + c]);
                return std::min((sum >> 6) & 511u, 255u);
            };
            const auto r = channel(0), g = channel(1), b = channel(2);
            const unsigned a = rgba6 ? expand(mid[offset + 3]) : 255u;
            const unsigned packed = a >= 224u ? 0x8000u | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3) :
                                                ((a >> 5) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
            auto* dest = dest_row + (x / 4) * 32 + (x % 4) * 2;
            dest[0] = static_cast<uint8_t>(packed >> 8);
            dest[1] = static_cast<uint8_t>(packed);
        }
    }
    return nullptr;
}


void BootVulkan::initialize_efb() {
    if (color_.layout != VK_IMAGE_LAYOUT_UNDEFINED) return;
    const VkClearValue black{.color = {{0.f, 0.f, 0.f, 1.f}}};
    const VkClearValue far_depth{.depthStencil = {1.f, 0}};
    render_clear({{0, 0}, {efb_size.width, efb_size.height}}, &black, &far_depth);
}

void BootVulkan::begin_draws() {
    if (drawing_) return;
    transition(color_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    transition(depth_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    const VkRenderingAttachmentInfo depth{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = depth_.view, .imageLayout = depth_.layout,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    const VkRenderingAttachmentInfo color{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = color_.view, .imageLayout = color_.layout,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    const VkRenderingAttachmentInfo stencil{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = depth_.view, .imageLayout = depth_.layout,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
    const VkRenderingInfo rendering{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {efb_size.width, efb_size.height}}, .layerCount = 1, .colorAttachmentCount = 1,
        .pColorAttachments = &color, .pDepthAttachment = &depth, .pStencilAttachment = &stencil};
    vkCmdBeginRendering(command_, &rendering);
    const VkViewport viewport{0.f, 0.f, float(efb_size.width), float(efb_size.height), 0.f, 1.f};
    vkCmdSetViewport(command_, 0, 1, &viewport);
    drawing_ = true;
    ++draw_passes_;
}

void BootVulkan::create_quad_pipeline() {
    const VkDescriptorSetLayoutBinding binding{.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                               .descriptorCount = texture_slots, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    const VkDescriptorSetLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding};
    require(vkCreateDescriptorSetLayout(device_, &layout, nullptr, &texture_layout_), "vkCreateDescriptorSetLayout");
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_slots * batch_draw_limit};
    const VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = batch_draw_limit, .poolSizeCount = 1, .pPoolSizes = &size};
    require(vkCreateDescriptorPool(device_, &pool, nullptr, &descriptors_), "vkCreateDescriptorPool");
    std::array<VkDescriptorSetLayout, batch_draw_limit> layouts{};
    layouts.fill(texture_layout_);
    const VkDescriptorSetAllocateInfo set{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptors_, .descriptorSetCount = batch_draw_limit, .pSetLayouts = layouts.data()};
    require(vkAllocateDescriptorSets(device_, &set, texture_sets_.data()), "vkAllocateDescriptorSets");
    const VkPushConstantRange pixel_state{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PixelState)};
    const VkPipelineLayoutCreateInfo pipeline_layout{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &texture_layout_, .pushConstantRangeCount = 1, .pPushConstantRanges = &pixel_state};
    require(vkCreatePipelineLayout(device_, &pipeline_layout, nullptr, &quad_layout_), "vkCreatePipelineLayout");

    struct Modules {
        VkDevice device;
        VkShaderModule vertex = VK_NULL_HANDLE, fragment = VK_NULL_HANDLE;
        VkShaderModule fragment_early = VK_NULL_HANDLE, fragment_dual = VK_NULL_HANDLE;
        ~Modules() {
            vkDestroyShaderModule(device, vertex, nullptr);
            vkDestroyShaderModule(device, fragment, nullptr);
            vkDestroyShaderModule(device, fragment_early, nullptr);
            vkDestroyShaderModule(device, fragment_dual, nullptr);
        }
    } modules{device_};
    const VkShaderModuleCreateInfo vs{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof kBootQuadVertex, .pCode = kBootQuadVertex};
    const VkShaderModuleCreateInfo fs{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof kBootQuadFragment, .pCode = kBootQuadFragment};
    require(vkCreateShaderModule(device_, &vs, nullptr, &modules.vertex), "vkCreateShaderModule (vertex)");
    require(vkCreateShaderModule(device_, &fs, nullptr, &modules.fragment), "vkCreateShaderModule (fragment)");
    const VkShaderModuleCreateInfo fs_early{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof kBootQuadFragmentEarly, .pCode = kBootQuadFragmentEarly};
    require(vkCreateShaderModule(device_, &fs_early, nullptr, &modules.fragment_early), "vkCreateShaderModule (early depth)");
    VkPipelineShaderStageCreateInfo stages[]{
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = modules.vertex, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = modules.fragment, .pName = "main"},
    };
    const VkVertexInputBindingDescription vertex_binding{0, sizeof(BootQuad::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attributes[]{
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(BootQuad::Vertex, position)},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(BootQuad::Vertex, texture)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(BootQuad::Vertex, color)},
        {3, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(BootQuad::Vertex, secondary)},
        {4, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(BootQuad::Vertex, projected_texture)},
        {5, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(BootQuad::Vertex, indirect_texture)},
    };
    const VkPipelineVertexInputStateCreateInfo vertices{.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vertex_binding,
        .vertexAttributeDescriptionCount = static_cast<uint32_t>(std::size(attributes)), .pVertexAttributeDescriptions = attributes};
    const VkPipelineInputAssemblyStateCreateInfo topology{.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineViewportStateCreateInfo viewport{.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.f};
    const VkPipelineMultisampleStateCreateInfo multisample{.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blend{.blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
    const VkPipelineColorBlendStateCreateInfo color_blend{.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blend};
    const VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
                                  VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
    const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = static_cast<uint32_t>(std::size(states)), .pDynamicStates = states};
    VkPipelineDepthStencilStateCreateInfo depth{.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    const VkPipelineRenderingCreateInfo rendering{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &color_format,
        .depthAttachmentFormat = depth_format_, .stencilAttachmentFormat = depth_format_};
    const VkGraphicsPipelineCreateInfo pipeline{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering, .stageCount = 2, .pStages = stages, .pVertexInputState = &vertices, .pInputAssemblyState = &topology,
        .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pDepthStencilState = &depth, .pColorBlendState = &color_blend, .pDynamicState = &dynamic, .layout = quad_layout_};
    constexpr auto rgb_mask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    const auto create = [&](Pipeline variant, const char* name) {
        require(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &pipeline, nullptr, &quad_pipelines_[variant]), name);
    };
    create(blended, "vkCreateGraphicsPipelines (RGB blend)");
    blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    create(additive_color, "vkCreateGraphicsPipelines (additive RGB)");
    blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.blendEnable = VK_FALSE;
    blend.colorWriteMask = VK_COLOR_COMPONENT_A_BIT;
    create(alpha_only, "vkCreateGraphicsPipelines (alpha only)");

    depth.depthTestEnable = VK_TRUE;
    blend.colorWriteMask |= rgb_mask;
    create(opaque_depth, "vkCreateGraphicsPipelines (opaque depth)");
    stages[1].module = modules.fragment_early;
    create(opaque_early_depth, "vkCreateGraphicsPipelines (opaque early depth)");
    stages[1].module = modules.fragment;
    blend.blendEnable = VK_TRUE;
    blend.colorWriteMask = rgb_mask;
    create(blended_depth, "vkCreateGraphicsPipelines (RGB blend and depth)");
    blend.blendEnable = VK_FALSE;
    blend.colorWriteMask = VK_COLOR_COMPONENT_A_BIT;
    create(alpha_depth, "vkCreateGraphicsPipelines (alpha only and depth)");

    // Preserve the exact coverage of the strict-less depth and late alpha tests
    // so that replay cannot mark pixels rejected on equal depth.
    depth.stencilTestEnable = VK_TRUE;
    depth.front = depth.back = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP,
                               VK_COMPARE_OP_ALWAYS, 1u, 1u, 1u};
    blend.blendEnable = VK_TRUE;
    blend.colorWriteMask = rgb_mask;
    create(blended_mark, "vkCreateGraphicsPipelines (RGB blend with coverage)");
    blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    create(additive_mark, "vkCreateGraphicsPipelines (additive with coverage)");
    depth.depthTestEnable = VK_FALSE;
    depth.front = depth.back = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                               VK_COMPARE_OP_EQUAL, 1u, 0u, 1u};
    blend.blendEnable = VK_FALSE;
    blend.colorWriteMask = VK_COLOR_COMPONENT_A_BIT;
    create(alpha_marked, "vkCreateGraphicsPipelines (alpha from coverage)");

    if (dual_source_) {
        const VkShaderModuleCreateInfo fs_dual{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof kBootQuadFragmentDual, .pCode = kBootQuadFragmentDual};
        require(vkCreateShaderModule(device_, &fs_dual, nullptr, &modules.fragment_dual), "vkCreateShaderModule (dual source)");
        stages[1].module = modules.fragment_dual;
        depth.stencilTestEnable = VK_FALSE;
        blend.colorWriteMask |= rgb_mask;
        blend.blendEnable = VK_TRUE;
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        create(blended_dual, "vkCreateGraphicsPipelines (dual-source RGB and alpha)");
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        create(additive_dual, "vkCreateGraphicsPipelines (dual-source additive)");
        depth.depthTestEnable = VK_TRUE;
        create(additive_depth_dual, "vkCreateGraphicsPipelines (dual-source additive and depth)");
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        create(blended_depth_dual, "vkCreateGraphicsPipelines (dual-source RGB, alpha and depth)");
    }
}

void BootVulkan::bind_pipeline(Pipeline variant) {
    const auto pipeline = quad_pipelines_[variant];
    if (bound_pipeline_ == pipeline) return;
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    bound_pipeline_ = pipeline;
}

void BootVulkan::destroy_upload() {
    if (upload_data_) vkUnmapMemory(device_, upload_memory_);
    vkDestroyBuffer(device_, upload_, nullptr);
    vkFreeMemory(device_, upload_memory_, nullptr);
    upload_ = VK_NULL_HANDLE;
    upload_memory_ = VK_NULL_HANDLE;
    upload_data_ = nullptr;
    upload_capacity_ = 0;
}

VkSampler BootVulkan::choose_sampler(const BootTexture& quad) {
    constexpr VkSamplerAddressMode modes[]{VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT};
    const auto s = static_cast<unsigned>(quad.wrap_s), t = static_cast<unsigned>(quad.wrap_t);
    const bool mipmapped = quad.mip_levels > 1;
    auto& sampler = samplers_[s * 3 + t + (mipmapped ? 9 : 0)];
    if (!sampler) {
        const VkSamplerCreateInfo info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
            .mipmapMode = mipmapped ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = modes[s], .addressModeV = modes[t], .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .maxLod = mipmapped ? VK_LOD_CLAMP_NONE : 0.f};
        require(vkCreateSampler(device_, &info, nullptr, &sampler), "vkCreateSampler");
    }
    return sampler;
}

BootVulkan::Texture& BootVulkan::choose_texture(const BootTexture& quad) {
    for (auto& entry : textures_) {
        if (entry.extent.width == quad.width && entry.extent.height == quad.height && entry.image.levels == quad.mip_levels &&
            entry.format == quad.format && entry.palette_format == quad.palette_format &&
            std::ranges::equal(entry.source, quad.bytes) && std::ranges::equal(entry.palette, quad.palette)) {
            entry.last_used = ++draw_serial_;
            return entry;
        }
    }
    auto& entry = *std::ranges::min_element(textures_, {}, &Texture::last_used);
    if (entry.extent.width != quad.width || entry.extent.height != quad.height || entry.image.levels != quad.mip_levels) {
        // Recorded draws can still reference the old view and its memory.
        if (recording_ && entry.image.image) retired_textures_.push_back(entry.image);
        else destroy_image(entry.image);
        entry.image = {};
        create_image(entry.image, {quad.width, quad.height, 1}, color_format, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, quad.mip_levels);
        entry.extent = {quad.width, quad.height};
    }
    entry.format = quad.format;
    entry.palette_format = quad.palette_format;
    // Leave a miss distinguishable until the GPU upload has completed.
    entry.source.clear();
    entry.last_used = ++draw_serial_;
    return entry;
}

void BootVulkan::ensure_upload(VkDeviceSize bytes) {
    if (bytes <= upload_capacity_) return;
    destroy_upload();
    const VkBufferCreateInfo buffer{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    require(vkCreateBuffer(device_, &buffer, nullptr, &upload_), "vkCreateBuffer (draw upload)");
    VkMemoryRequirements memory{};
    vkGetBufferMemoryRequirements(device_, upload_, &memory);
    const VkMemoryAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = memory.size,
        .memoryTypeIndex = memory_type(memory.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    require(vkAllocateMemory(device_, &alloc, nullptr, &upload_memory_), "vkAllocateMemory (draw upload)");
    require(vkBindBufferMemory(device_, upload_, upload_memory_, 0), "vkBindBufferMemory (draw upload)");
    void* mapped = nullptr;
    require(vkMapMemory(device_, upload_memory_, 0, bytes, 0, &mapped), "vkMapMemory (draw upload)");
    upload_data_ = static_cast<uint8_t*>(mapped);
    upload_capacity_ = bytes;
}

VkDeviceSize BootVulkan::reserve_upload(VkDeviceSize bytes) {
    constexpr VkDeviceSize arena_size = 4 * 1024 * 1024;
    bytes = (bytes + 3u) & ~VkDeviceSize{3};
    if (bytes > upload_capacity_ - upload_used_) {
        submit();
        ensure_upload(std::max(arena_size, bytes));
    }
    const auto offset = upload_used_;
    upload_used_ += bytes;
    return offset;
}

void BootVulkan::draw(const BootQuad& quad) {
    const auto left = std::clamp(quad.left, 0, int32_t(efb_size.width));
    const auto top = std::clamp(quad.top, 0, int32_t(efb_size.height));
    const auto right = std::clamp(quad.right, 0, int32_t(efb_size.width));
    const auto bottom = std::clamp(quad.bottom, 0, int32_t(efb_size.height));
    if (left >= right || top >= bottom) return;
    using Primitive = BootQuad::Primitive;
    const bool strip = quad.primitive == Primitive::strip;
    const bool triangles = quad.primitive == Primitive::triangles;
    const auto count = static_cast<uint32_t>(quad.vertices.size());
    if (quad.vertices.size() > UINT16_MAX || (strip ? count < 3 : (!count || count % (triangles ? 3u : 4u))))
        throw std::runtime_error("Invalid clipped GX batch");

    using Format = BootTexture::Format;
    struct Binding {
        const BootTexture* source;
        Texture* cached = nullptr;
        std::array<VkBufferImageCopy, 11> uploads;
        uint32_t upload_levels = 0;
    };
    const bool projected = !quad.projected_texture.bytes.empty();
    const bool indirect = !quad.indirect.texture.bytes.empty();
    const bool indirect_mask = !quad.indirect.mask.bytes.empty();
    if ((indirect && !projected) || (indirect_mask && !indirect))
        throw std::runtime_error("GX indirect draw needs a projected texture and displacement map");
    Binding bindings[]{{.source = &quad.texture}, {.source = &quad.projected_texture},
                       {.source = &quad.indirect.texture}, {.source = &quad.indirect.mask}};
    const auto bound = std::span(bindings).first(indirect_mask ? 4u : indirect ? 3u : projected ? 2u : 1u);
    for (const auto& entry : bound) {
        const auto& src = *entry.source;
        const bool tiled = src.format != Format::rgba8;
        if (!src.width || !src.height || src.width > 1024 || src.height > 1024 ||
            !src.mip_levels || src.mip_levels > uint32_t(std::bit_width(std::max(src.width, src.height))) ||
            (!tiled && src.mip_levels != 1))
            throw std::runtime_error("Invalid GX texture dimensions or mip count");
        const auto expected = texture_size(src.format, src.width, src.height, src.mip_levels);
        if (src.bytes.size() != expected) throw std::runtime_error("Invalid GX texture size");
        const auto palette_size = src.format == Format::c4 ? 32u : src.format == Format::c8 ? 512u : 0u;
        if (src.palette.size() != palette_size) throw std::runtime_error("Invalid GX texture palette size");
    }

    if (!device_) init();
    if (!quad_pipelines_[0]) create_quad_pipeline();
    VkDeviceSize vertex_offset = 0;
    std::array<VkDescriptorImageInfo, texture_slots> images{};
    for (std::size_t i = 0; i < bound.size(); ++i) {
        auto& entry = bound[i];
        const auto& src = *entry.source;
        entry.cached = &choose_texture(src);
        images[i] = {choose_sampler(src), entry.cached->image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        if (!entry.cached->source.empty()) continue;

        entry.upload_levels = src.mip_levels;
        uint32_t width = src.width, height = src.height;
        for (uint32_t level = 0; level < entry.upload_levels; ++level) {
            entry.uploads[level] = {.bufferOffset = vertex_offset,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1}, .imageExtent = {width, height, 1}};
            vertex_offset += VkDeviceSize{width} * height * 4;
            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
        }
    }
    for (std::size_t i = bound.size(); i < images.size(); ++i) images[i] = images[0];

    const auto index_count = triangles ? 0u : strip ? (count - 2) * 3u : count / 4u * 6u;
    const VkDeviceSize index_start = vertex_offset + count * sizeof(BootQuad::Vertex);
    const auto upload_offset = reserve_upload(index_start + index_count * sizeof(uint16_t));
    const auto index_offset = upload_offset + index_start;
    vertex_offset += upload_offset;
    for (auto& entry : bound) {
        auto source = entry.source->bytes;
        for (uint32_t level = 0; level < entry.upload_levels; ++level) {
            auto& upload = entry.uploads[level];
            upload.bufferOffset += upload_offset;
            const auto width = upload.imageExtent.width, height = upload.imageExtent.height;
            auto* destination = upload_data_ + upload.bufferOffset;
            if (entry.source->format == Format::rgba8) {
                std::memcpy(destination, source.data(), source.size());
            } else {
                const auto format = entry.source->format;
                const auto size = texture_size(format, width, height);
                const auto pixels = source.first(size);
                std::vector<uint8_t> rgba;
                switch (format) {
                case Format::cmpr: rgba = decode_cmpr(pixels, width, height); break;
                case Format::i4: rgba = decode_i4(pixels, width, height); break;
                case Format::rgb5a3: rgba = decode_rgb5a3(pixels, width, height); break;
                case Format::ia8: rgba = decode_ia8(pixels, width, height); break;
                case Format::c4: case Format::c8: rgba = decode_indexed_texture(*entry.source, pixels, width, height); break;
                case Format::i8: case Format::ia4: case Format::rgb565: case Format::rgba8_tiles:
                    rgba = decode_direct_texture(format, pixels, width, height);
                    break;
                case Format::rgba8: break;
                }
                std::memcpy(destination, rgba.data(), rgba.size());
                source = source.subspan(size);
            }
        }
    }
    const auto same_binding = [](const VkDescriptorImageInfo& a, const VkDescriptorImageInfo& b) {
        return a.imageView == b.imageView && a.sampler == b.sampler;
    };
    auto binding = batch_texture_sets_;
    const auto oldest = batch_texture_sets_ - std::min(binding_history, batch_texture_sets_);
    for (auto candidate = batch_texture_sets_; candidate > oldest; --candidate) {
        const auto index = candidate - 1;
        if (std::ranges::equal(images, recent_bindings_[index % binding_history], same_binding)) {
            binding = index;
            break;
        }
    }
    const auto texture_set = texture_sets_[binding];
    if (binding == batch_texture_sets_) {
        // A set already referenced by this command buffer cannot be rewritten.
        const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = texture_set, .descriptorCount = texture_slots,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = images.data()};
        vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
        recent_bindings_[binding % binding_history] = images;
        ++batch_texture_sets_;
        ++descriptor_updates_;
    }
    std::memcpy(upload_data_ + vertex_offset, quad.vertices.data(), count * sizeof(BootQuad::Vertex));
    if (strip) {
        for (uint32_t i = 0; i < count - 2; ++i) {
            const auto parity = i & 1u;
            const uint16_t indices[]{uint16_t(i + parity), uint16_t(i + 1u - parity), uint16_t(i + 2u)};
            std::memcpy(upload_data_ + index_offset + i * sizeof indices, indices, sizeof indices);
        }
    } else if (!triangles) {
        for (uint32_t i = 0; i < count; i += 4) {
            const auto base = static_cast<uint16_t>(i);
            const uint16_t indices[]{base, uint16_t(base + 1), uint16_t(base + 2),
                                     base, uint16_t(base + 2), uint16_t(base + 3)};
            std::memcpy(upload_data_ + index_offset + i / 4 * sizeof indices, indices, sizeof indices);
        }
    }

    begin();
    initialize_efb();
    for (const auto& entry : bound) {
        if (!entry.upload_levels) continue;
        end_draws();
        auto& image = entry.cached->image;
        transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(command_, upload_, image.image, image.layout, entry.upload_levels, entry.uploads.data());
        transition(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    begin_draws();
    const bool constant_alpha_blend = quad.blend && quad.destination_alpha < 256;
    const bool dual = dual_source_ && constant_alpha_blend;
    const bool marked_blend = !dual && constant_alpha_blend && quad.depth_less;
    const VkRect2D scissor{{left, top}, {uint32_t(right - left), uint32_t(bottom - top)}};
    vkCmdSetScissor(command_, 0, 1, &scissor);
    if (marked_blend) {
        const VkClearAttachment stencil{.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT, .clearValue = {.depthStencil = {0.f, 0}}};
        const VkClearRect area{.rect = scissor, .layerCount = 1};
        vkCmdClearAttachments(command_, 1, &stencil, 1, &area);
    }
    PixelState state{quad.alpha_reference, quad.rgba6, quad.blend && !dual ? 256u : quad.destination_alpha, 0,
                     quad.fog_color, quad.fog_b, quad.fog_shift, quad.perspective_fog, quad.fog_a, quad.fog_c, projected,
                     quad.texture_alpha_reference, quad.texture_alpha_pass,
                     indirect, quad.indirect.scale, quad.indirect.color_mix, indirect_mask,
                     quad.indirect.mask_color, quad.indirect.matrix};
    constexpr VkCullModeFlags cull_modes[]{VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT,
                                           VK_CULL_MODE_FRONT_AND_BACK};
    vkCmdSetCullMode(command_, cull_modes[static_cast<unsigned>(quad.cull)]);
    auto pipeline = blended;
    if (quad.depth_test)
        pipeline = quad.blend ? blended_depth : opaque_depth;
    if (quad.early_depth) pipeline = opaque_early_depth;
    if (quad.additive) pipeline = quad.depth_test ? additive_mark : additive_color;
    else if (marked_blend) pipeline = blended_mark;
    if (dual) {
        if (quad.depth_test) pipeline = quad.additive ? additive_depth_dual : blended_depth_dual;
        else pipeline = quad.additive ? additive_dual : blended_dual;
    }
    bind_pipeline(pipeline);
    vkCmdSetDepthWriteEnable(command_, quad.depth_test && quad.depth_write);
    vkCmdSetDepthCompareOp(command_, quad.depth_less ? VK_COMPARE_OP_LESS : VK_COMPARE_OP_LESS_OR_EQUAL);
    vkCmdPushConstants(command_, quad_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(state), &state);
    if (bound_textures_ != texture_set) {
        vkCmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_GRAPHICS, quad_layout_, 0, 1, &texture_set, 0, nullptr);
        bound_textures_ = texture_set;
    }
    vkCmdBindVertexBuffers(command_, 0, 1, &upload_, &vertex_offset);
    if (!triangles) vkCmdBindIndexBuffer(command_, upload_, index_offset, VK_INDEX_TYPE_UINT16);
    const auto draw = [&] {
        if (triangles) vkCmdDraw(command_, count, 1, 0, 0);
        else vkCmdDrawIndexed(command_, index_count, 1, 0, 0, 0);
    };
    draw();
    if (constant_alpha_blend && !dual) {
        // The RGB pass needs the TEV alpha for blending. Replay the same
        // coverage and alpha test with an alpha-only color mask. Strict-less
        // draws use the stencil coverage recorded during the RGB pass.
        state.alpha_write = quad.destination_alpha;
        state.alpha_only = 1;
        const auto alpha_pipeline = marked_blend ? alpha_marked : quad.depth_test ? alpha_depth : alpha_only;
        bind_pipeline(alpha_pipeline);
        vkCmdSetDepthWriteEnable(command_, VK_FALSE);
        vkCmdPushConstants(command_, quad_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(state), &state);
        draw();
    }
    for (const auto& entry : bound) {
        if (!entry.upload_levels) continue;
        entry.cached->source.assign(entry.source->bytes.begin(), entry.source->bytes.end());
        entry.cached->palette.assign(entry.source->palette.begin(), entry.source->palette.end());
    }
    if (++batch_draws_ == batch_draw_limit) submit();
}

std::span<const uint8_t> BootVulkan::read_image(Image& image, VkImageAspectFlags aspect,
                                                 VkOffset3D origin, VkExtent3D extent) {
    const std::size_t bytes = std::size_t{extent.width} * extent.height * 4;
    const auto readback = reserve_upload(bytes);
    begin();
    initialize_efb();
    end_draws();
    transition(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy region{.bufferOffset = readback, .imageSubresource = {aspect, 0, 0, 1},
        .imageOffset = origin, .imageExtent = extent};
    vkCmdCopyImageToBuffer(command_, image.image, image.layout, upload_, 1, &region);
    make_transfer_host_visible();
    submit();
    return {upload_data_ + readback, bytes};
}

std::optional<BootVulkan::Frame> BootVulkan::capture_xfb(std::optional<uint32_t> address) {
    auto* frame = address ? find_xfb(*address) : latest_xfb_;
    if (!frame) return std::nullopt;
    const auto [width, height] = frame->extent;
    const auto rgba = read_image(frame->image, VK_IMAGE_ASPECT_COLOR_BIT, {}, {width, height, 1});
    return Frame{width, height, {rgba.begin(), rgba.end()}};
}

uint32_t BootVulkan::read_efb_depth(uint32_t x, uint32_t y) {
    if (x >= efb_size.width || y >= efb_size.height) return 0;
    if (!device_) init();
    const auto bytes = read_image(depth_, VK_IMAGE_ASPECT_DEPTH_BIT, {int32_t(x), int32_t(y), 0}, {1, 1, 1});
    uint32_t bits = 0;
    std::memcpy(&bits, bytes.data(), sizeof(bits));
    constexpr uint32_t far_depth = 0xFFFFFFu;
    if (depth_format_ == VK_FORMAT_D24_UNORM_S8_UINT)
        return bits & far_depth;
    const float depth = std::bit_cast<float>(bits);
    return std::min(far_depth, static_cast<uint32_t>(std::clamp(depth, 0.f, 1.f) * 16777216.f));
}

std::array<uint8_t, 4> BootVulkan::read_xfb_pixel(uint32_t x, uint32_t y) {
    if (!latest_xfb_ || x >= latest_xfb_->extent.width || y >= latest_xfb_->extent.height)
        throw std::runtime_error("Invalid XFB readback");
    const auto pixel = read_image(latest_xfb_->image, VK_IMAGE_ASPECT_COLOR_BIT, {int32_t(x), int32_t(y), 0}, {1, 1, 1});
    return {pixel[0], pixel[1], pixel[2], pixel[3]};
}
} // namespace qilin
