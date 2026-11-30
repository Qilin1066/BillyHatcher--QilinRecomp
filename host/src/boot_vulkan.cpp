#include "boot_vulkan.hpp"

#include <algorithm>
#include <format>
#include <stdexcept>
#include <vector>

namespace qilin {
namespace {
constexpr VkExtent3D efb_size{640, 528, 1};
constexpr VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;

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
        return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        return {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
    default: return {};
    }
}
} // namespace

BootVulkan::~BootVulkan() {
    if (device_) {
        if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
        destroy_image(xfb_);
        destroy_image(depth_);
        destroy_image(color_);
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_) vkDestroyInstance(instance_, nullptr);
}

void BootVulkan::init() {
    require(volkInitialize(), "Loading Vulkan");
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3)
        throw std::runtime_error("The Vulkan loader must support Vulkan 1.3");

    const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Billy Hatcher QilinRecomp", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo create{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
#ifdef __APPLE__
    const char* portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    create.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    create.enabledExtensionCount = 1;
    create.ppEnabledExtensionNames = &portability;
#endif
    require(vkCreateInstance(&create, nullptr, &instance_), "vkCreateInstance");
    volkLoadInstance(instance_);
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
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
        std::vector<VkQueueFamilyProperties> queues(families);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, queues.data());
        for (family = 0; family < families; ++family) {
            if (!queues[family].queueCount || !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            selected = physical;
            break;
        }
        if (selected) break;
    }
    if (!selected)
        throw std::runtime_error("No Vulkan 1.3 graphics queue with dynamic rendering and synchronization2");

    vkGetPhysicalDeviceMemoryProperties(selected, &memory_);
    const float priority = 1.f;
    const VkDeviceQueueCreateInfo queue{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan13Features enabled{};
    enabled.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    enabled.synchronization2 = VK_TRUE;
    enabled.dynamicRendering = VK_TRUE;
    VkDeviceCreateInfo device{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &enabled, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue};
#ifdef __APPLE__
    const char* subset = "VK_KHR_portability_subset";
    device.enabledExtensionCount = 1;
    device.ppEnabledExtensionNames = &subset;
#endif
    require(vkCreateDevice(selected, &device, nullptr, &device_), "vkCreateDevice");
    volkLoadDevice(device_);
    vkGetDeviceQueue(device_, family, 0, &queue_);
    const VkCommandPoolCreateInfo pool{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    require(vkCreateCommandPool(device_, &pool, nullptr, &pool_), "vkCreateCommandPool");
    const VkCommandBufferAllocateInfo allocation{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool_,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    require(vkAllocateCommandBuffers(device_, &allocation, &command_), "vkAllocateCommandBuffers");
    create_image(color_, color_format, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    create_image(depth_, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    create_image(xfb_, color_format, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
}

uint32_t BootVulkan::memory_type(uint32_t bits, VkMemoryPropertyFlags required) const {
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & required) == required) return i;
    throw std::runtime_error("No suitable Vulkan memory type");
}

void BootVulkan::create_image(Image& target, VkFormat format, VkImageAspectFlags aspect, VkImageUsageFlags usage) {
    const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = efb_size, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    require(vkCreateImage(device_, &info, nullptr, &target.image), "vkCreateImage");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, target.image, &requirements);
    const VkMemoryAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size, .memoryTypeIndex = memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    require(vkAllocateMemory(device_, &alloc, nullptr, &target.memory), "vkAllocateMemory (image)");
    require(vkBindImageMemory(device_, target.image, target.memory, 0), "vkBindImageMemory");
    target.aspect = aspect;
    if (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = target.image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
            .subresourceRange = {aspect, 0, 1, 0, 1}};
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
        .image = target.image, .subresourceRange = {target.aspect, 0, 1, 0, 1}};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(command_, &dependency);
    target.layout = next;
}

void BootVulkan::begin() {
    require(vkResetCommandPool(device_, pool_, 0), "vkResetCommandPool");
    const VkCommandBufferBeginInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    require(vkBeginCommandBuffer(command_, &info), "vkBeginCommandBuffer");
}

void BootVulkan::submit() {
    require(vkEndCommandBuffer(command_), "vkEndCommandBuffer");
    const VkCommandBufferSubmitInfo command{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = command_, .deviceMask = 1};
    const VkSubmitInfo2 info{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .commandBufferInfoCount = 1, .pCommandBufferInfos = &command};
    require(vkQueueSubmit2(queue_, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit2");
    require(vkQueueWaitIdle(queue_), "vkQueueWaitIdle");
}

void BootVulkan::render_clear(VkRect2D area, const VkClearValue* color, const VkClearValue* depth) {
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

const char* BootVulkan::copy(const BootGx::EfbCopy& copy, size_t mem1_size) {
    if (!copy.to_xfb) return "EFB-to-texture copy needs a texture backend";
    if (!copy.width || !copy.height || copy.x >= efb_size.width || copy.y >= efb_size.height ||
        copy.width > efb_size.width - copy.x || copy.height > efb_size.height - copy.y)
        return "EFB copy rectangle is outside the boot image";
    const auto row_bytes = copy.width * 2u;
    if (copy.stride < row_bytes || uint64_t{copy.destination} + uint64_t{copy.height - 1} * copy.stride + row_bytes > mem1_size)
        return "XFB copy destination is outside MEM1";
    if ((copy.control & 0x0380u) || ((copy.control & 0x0400u) && (copy.y_scale & 0x1FFu) != 256u))
        return "XFB copy requires scaling or gamma correction";
    if (copy.pixel_format != 0u && copy.pixel_format != 1u)
        return "EFB copy pixel format is outside the boot backend";
    const bool clear_rgb = copy.clear && (copy.blend & 8u);
    const bool clear_alpha = copy.clear && copy.pixel_format == 1u && (copy.blend & 16u);
    if (copy.pixel_format == 1u && clear_rgb != clear_alpha)
        return "EFB copy requires a masked color clear";
    const bool clear_z = copy.clear && (copy.depth_mode & 16u);
    const auto to_float = [](uint32_t value) { return float(value & 255u) / 255.f; };
    const VkClearValue color{.color = {{to_float(copy.clear_ar), to_float(copy.clear_gb >> 8),
                                      to_float(copy.clear_gb), copy.pixel_format == 1u ? to_float(copy.clear_ar >> 8) : 1.f}}};
    const VkClearValue depth{.depthStencil = {float(copy.clear_z & 0xFFFFFFu) / 16777216.f, 0}};
    if (!device_) init();
    begin();
    if (color_.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        const VkClearValue black{.color = {{0.f, 0.f, 0.f, 1.f}}};
        const VkClearValue far_depth{.depthStencil = {1.f, 0}};
        render_clear({{0, 0}, {efb_size.width, efb_size.height}}, &black, &far_depth);
    }

    transition(color_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(xfb_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageCopy region{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffset = {int32_t(copy.x), int32_t(copy.y), 0}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .extent = {copy.width, copy.height, 1}};
    vkCmdCopyImage(command_, color_.image, color_.layout, xfb_.image, xfb_.layout, 1, &region);
    if (clear_rgb || clear_z) {
        render_clear({{int32_t(copy.x), int32_t(copy.y)}, {copy.width, copy.height}},
                     clear_rgb ? &color : nullptr, clear_z ? &depth : nullptr);
    }
    submit();
    xfb_width_ = copy.width;
    xfb_height_ = copy.height;
    return nullptr;
}

std::array<uint8_t, 4> BootVulkan::read_xfb_pixel(uint32_t x, uint32_t y) {
    if (!device_ || x >= xfb_width_ || y >= xfb_height_)
        throw std::runtime_error("Invalid XFB readback");
    struct Readback {
        VkDevice device;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        ~Readback() {
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
        }
    } staging{device_};
    std::array<uint8_t, 4> result{};
    const VkBufferCreateInfo buffer{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = result.size(), .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    require(vkCreateBuffer(device_, &buffer, nullptr, &staging.buffer), "vkCreateBuffer");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, staging.buffer, &requirements);
    const VkMemoryAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    require(vkAllocateMemory(device_, &alloc, nullptr, &staging.memory), "vkAllocateMemory (readback)");
    require(vkBindBufferMemory(device_, staging.buffer, staging.memory, 0), "vkBindBufferMemory");
    begin();
    transition(xfb_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy region{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {int32_t(x), int32_t(y), 0}, .imageExtent = {1, 1, 1}};
    vkCmdCopyImageToBuffer(command_, xfb_.image, xfb_.layout, staging.buffer, 1, &region);
    const VkMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(command_, &dependency);
    submit();
    void* pixels = nullptr;
    require(vkMapMemory(device_, staging.memory, 0, result.size(), 0, &pixels), "vkMapMemory");
    std::copy_n(static_cast<const uint8_t*>(pixels), result.size(), result.begin());
    vkUnmapMemory(device_, staging.memory);
    return result;
}
} // namespace qilin
