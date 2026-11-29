// Validate the Vulkan host requirements before adding the GameCube GX renderer.
#include <volk.h>

#include <cstdint>
#include <print>
#include <vector>

namespace {
struct VulkanHost {
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;

    VulkanHost() = default;
    VulkanHost(const VulkanHost&) = delete;
    VulkanHost& operator=(const VulkanHost&) = delete;

    ~VulkanHost() {
        if (device) {
            if (pool) vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }
};

int failure(const char* step, VkResult result) {
    std::println(stderr, "{} failed with VkResult {}.", step, static_cast<int>(result));
    return 1;
}

int submit_test(VulkanHost& host, uint32_t family) {
    const VkCommandPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    if (const auto res = vkCreateCommandPool(host.device, &pool_info, nullptr, &host.pool); res != VK_SUCCESS)
        return failure("vkCreateCommandPool", res);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    const VkCommandBufferAllocateInfo allocation{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = host.pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (const auto res = vkAllocateCommandBuffers(host.device, &allocation, &cmd); res != VK_SUCCESS)
        return failure("vkAllocateCommandBuffers", res);
    const VkCommandBufferBeginInfo begin{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (const auto res = vkBeginCommandBuffer(cmd, &begin); res != VK_SUCCESS)
        return failure("vkBeginCommandBuffer", res);
    const VkRenderingInfo rendering{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {1, 1}}, .layerCount = 1};
    vkCmdBeginRendering(cmd, &rendering);
    vkCmdEndRendering(cmd);
    if (const auto res = vkEndCommandBuffer(cmd); res != VK_SUCCESS)
        return failure("vkEndCommandBuffer", res);
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(host.device, family, 0, &queue);
    const VkCommandBufferSubmitInfo command{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cmd, .deviceMask = 1};
    const VkSubmitInfo2 submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &command};
    if (const auto res = vkQueueSubmit2(queue, 1, &submit, VK_NULL_HANDLE); res != VK_SUCCESS)
        return failure("vkQueueSubmit2", res);
    if (const auto res = vkQueueWaitIdle(queue); res != VK_SUCCESS)
        return failure("vkQueueWaitIdle", res);
    return 0;
}
} // namespace

int main() {
    if (const auto res = volkInitialize(); res != VK_SUCCESS)
        return failure("Loading Vulkan", res);
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        std::println(stderr, "The Vulkan loader must support Vulkan 1.3.");
        return 1;
    }

    VulkanHost host;
    const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Billy Hatcher QilinRecomp", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo create{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
#ifdef __APPLE__
    const char* portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    create.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    create.enabledExtensionCount = 1;
    create.ppEnabledExtensionNames = &portability;
#endif
    if (const auto res = vkCreateInstance(&create, nullptr, &host.instance); res != VK_SUCCESS)
        return failure("vkCreateInstance", res);
    volkLoadInstance(host.instance);
    uint32_t count = 0;
    if (const auto res = vkEnumeratePhysicalDevices(host.instance, &count, nullptr); res != VK_SUCCESS)
        return failure("vkEnumeratePhysicalDevices", res);
    std::vector<VkPhysicalDevice> devices(count);
    if (const auto res = vkEnumeratePhysicalDevices(host.instance, &count, devices.data()); res != VK_SUCCESS)
        return failure("vkEnumeratePhysicalDevices", res);

    for (auto physical : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(physical, &props);
        if (props.apiVersion < VK_API_VERSION_1_3) continue;
        VkPhysicalDeviceVulkan13Features supported{};
        supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        VkPhysicalDeviceFeatures2 features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &supported};
        vkGetPhysicalDeviceFeatures2(physical, &features);
        if (!supported.dynamicRendering || !supported.synchronization2) continue;
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
        std::vector<VkQueueFamilyProperties> queues(families);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, queues.data());
        for (uint32_t family = 0; family < families; ++family) {
            if (!queues[family].queueCount || !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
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
            if (const auto res = vkCreateDevice(physical, &device, nullptr, &host.device); res != VK_SUCCESS)
                return failure("vkCreateDevice", res);
            volkLoadDevice(host.device);
            if (const int res = submit_test(host, family); res != 0) return res;
            std::println("Vulkan {}.{}.{} on {}: dynamic rendering and synchronization2 passed.",
                VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                VK_API_VERSION_PATCH(props.apiVersion), props.deviceName);
            return 0;
        }
    }
    std::println(stderr, "No Vulkan 1.3 device with a graphics queue, dynamic rendering and synchronization2 was found.");
    return 1;
}
