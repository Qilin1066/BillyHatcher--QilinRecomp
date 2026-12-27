// The host Vulkan layer, headless: a frame presented into a 64x36 target at a
// 2:1 aspect must land letterboxed, with black bars above and below.
// Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <memory>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include <SDL3/SDL.h>

#include "qilin/host/controller_history.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"

namespace {
bool vulkan_13_device() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return false;
    volkLoadInstance(inst);
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(inst, &n, devs.data());
    bool ok = false;
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        ok |= p.apiVersion >= VK_API_VERSION_1_3;
    }
    vkDestroyInstance(inst, nullptr);
    return ok;
}

// A gamecontrollerdb.txt in the folder use_controller_db is given: SDL reads its lines as it starts
// (a controller it had no layout for then has this one); without one, nothing is read.
int controller_db_test() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path dir = fs::temp_directory_path(ec) / "qilin-vktest-controller-db";
    dir += "-" + std::to_string(std::random_device{}());  // this run's own: runs at once can't share it
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::u8string u8 = (dir / "").u8string();  // (ending in its separator, as SDL_GetBasePath's)
    const std::string folder(u8.begin(), u8.end());
    int failures = 0;
    if (qilin::host::use_controller_db(folder.c_str())) std::puts("vktest: a folder without gamecontrollerdb.txt was taken"), ++failures;
    const char* const guid = "03000000ff0000007e51000000000000";
    std::ofstream(dir / "gamecontrollerdb.txt") << "# a test\n" << guid << ",Qilin Test Pad,a:b0,b:b1,x:b2,y:b3,platform:" << SDL_GetPlatform() << ",\n";
    if (!qilin::host::use_controller_db(folder.c_str())) std::puts("vktest: the folder's gamecontrollerdb.txt wasn't taken"), ++failures;
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        std::printf("vktest: SDL can't start its gamepads: %s\n", SDL_GetError());
        ++failures;
    } else {
        char* mapping = SDL_GetGamepadMappingForGUID(SDL_StringToGUID(guid));
        if (!mapping || !std::strstr(mapping, "Qilin Test Pad")) std::printf("vktest: the file's layout isn't SDL's: %s\n", mapping ? mapping : "none"), ++failures;
        SDL_free(mapping);
        SDL_Quit();
    }
    SDL_ResetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE);
    // The same saved by Notepad as "Unicode" (UTF-16) or "UTF-8 with BOM": SDL alone finds no layout, or not the first.
    const std::string line = std::string(guid) + ",Qilin Test Pad,a:b0,b:b1,x:b2,y:b3,platform:" + SDL_GetPlatform() + ",\r\n";
    std::string wide = "\xFF\xFE";
    for (const char ch : line) (wide += ch) += '\0';
    for (const std::string& bytes : {wide, "\xEF\xBB\xBF" + line}) {
        std::ofstream(dir / "gamecontrollerdb.txt", std::ios::binary) << bytes;
        const bool taken = qilin::host::use_controller_db(folder.c_str()) && SDL_Init(SDL_INIT_GAMEPAD);
        char* mapping = taken ? SDL_GetGamepadMappingForGUID(SDL_StringToGUID(guid)) : nullptr;
        if (!mapping || !std::strstr(mapping, "Qilin Test Pad")) std::puts("vktest: a gamecontrollerdb.txt saved with a mark has no layout"), ++failures;
        SDL_free(mapping);
        SDL_Quit();
        SDL_ResetHint(SDL_HINT_GAMECONTROLLERCONFIG);
        SDL_ResetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE);
    }
    fs::remove_all(dir, ec);
    return failures;
}
// Two identical controllers without serials (one family), at two USB ports: unplugged and plugged in
// again in the other order, each takes its own number back. Without a path, or with its number in use,
// the lowest free one; another family's number at the same path isn't taken.
int controller_key_test() {
    using qilin::host::controller_key;
    std::map<std::string, std::string> last;
    std::vector<std::string> open;
    const auto plug = [&](const std::string& family, const char* path) {
        std::string key = controller_key(family, path, open, last);
        if (path && *path) last[key] = path;
        open.push_back(key);
        return key;
    };
    int failures = 0;
    const auto expect = [&](const std::string& got, const char* want, const char* what) {
        if (got != want) std::printf("vktest: controller keys: %s is %s, not %s\n", what, got.c_str(), want), ++failures;
    };
    expect(plug("pad", "usb1"), "pad:0", "the first");
    expect(plug("pad", "usb2"), "pad:1", "the second");
    open.clear();
    expect(plug("pad", "usb2"), "pad:1", "the second, back first");
    expect(plug("pad", "usb1"), "pad:0", "the first, back second");
    open.clear();
    expect(plug("pad", nullptr), "pad:0", "one without a path");
    expect(plug("pad", "usb1"), "pad:1", "the first, its number in use");
    expect(plug("other", "usb2"), "other:0", "another kind at the second's port");
    expect(plug("pa", "usb2"), "pa:0", "a kind whose name begins the other's");
    // The next start (controller_history.hpp), the second listed first: it has its own number, and the
    // first's isn't taken by a third while the first is still to be opened. At ports not known before,
    // the lowest free, as without a history.
    using qilin::host::controller_path_fingerprint;
    const std::filesystem::path folder = (std::filesystem::temp_directory_path() / "qilin_vktest_controllers").concat("-" + std::to_string(std::random_device{}()));
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    const std::string one = controller_path_fingerprint("usb1"), two = controller_path_fingerprint("usb2"), three = controller_path_fingerprint("usb3");
    if (!qilin::host::remember_controller_path(folder, "pad:0", one) || !qilin::host::remember_controller_path(folder, "pad:1", two) ||
        !qilin::host::remember_controller_path(folder, "pad:1", two) || qilin::host::remember_controller_path(folder, "pad/1", two))
        std::printf("vktest: controller keys: not kept as they should be\n"), ++failures;
    std::ofstream(folder / "other.txt") << "something else\n";
    const auto kept = qilin::host::load_controller_paths(folder);
    if (kept != qilin::host::ControllerPaths{{"pad:0", one}, {"pad:1", two}}) std::printf("vktest: controller keys: not read back\n"), ++failures;
    std::filesystem::remove_all(folder, ec);
    const std::vector<std::string> there{two, three, one}, none;
    expect(qilin::host::controller_key("pad", two.c_str(), none, kept, there), "pad:1", "the second, listed first at the next start");
    expect(qilin::host::controller_key("pad", three.c_str(), {"pad:1"}, kept, there), "pad:2", "a third before the first");
    expect(qilin::host::controller_key("pad", one.c_str(), {"pad:1", "pad:2"}, kept, there), "pad:0", "the first, last");
    expect(qilin::host::controller_key("pad", three.c_str(), none, kept, {three}), "pad:0", "one alone at another port");
    return failures;
}

// The window's pixel format: 8-bit UNORM where offered, a 10-bit UNORM one on a display offering only
// that and _SRGB formats (never an _SRGB one: the picture would be encoded twice, pale), the first otherwise.
int surface_format_test() {
    using F = VkSurfaceFormatKHR;
    constexpr VkColorSpaceKHR srgb = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, hdr = VK_COLOR_SPACE_HDR10_ST2084_EXT;
    int failures = 0;
    const auto expect = [&](const std::vector<F>& offered, VkFormat want, const char* what) {
        const F got = qilin::host::choose_surface_format(offered);
        if (got.format != want || (want != VK_FORMAT_UNDEFINED && got.colorSpace != srgb))
            std::printf("vktest: the window's format, %s: %d (colour space %d)\n", what, int(got.format), int(got.colorSpace)), ++failures;
    };
    expect({{VK_FORMAT_B8G8R8A8_SRGB, srgb}, {VK_FORMAT_B8G8R8A8_UNORM, srgb}, {VK_FORMAT_A2B10G10R10_UNORM_PACK32, srgb}},
           VK_FORMAT_B8G8R8A8_UNORM, "8-bit among others");
    expect({{VK_FORMAT_B8G8R8A8_SRGB, srgb}, {VK_FORMAT_A2B10G10R10_UNORM_PACK32, srgb}}, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
           "10-bit and sRGB-encoded only");
    expect({{VK_FORMAT_A2B10G10R10_UNORM_PACK32, hdr}, {VK_FORMAT_R16G16B16A16_SFLOAT, srgb}}, VK_FORMAT_R16G16B16A16_SFLOAT,
           "HDR10's colour space and a float format");
    expect({{VK_FORMAT_B8G8R8A8_UNORM, hdr}, {VK_FORMAT_B8G8R8A8_UNORM, srgb}}, VK_FORMAT_B8G8R8A8_UNORM, "8-bit in two colour spaces");
    expect({{VK_FORMAT_B8G8R8A8_SRGB, srgb}, {VK_FORMAT_R16G16B16A16_SFLOAT, srgb}}, VK_FORMAT_R16G16B16A16_SFLOAT, "sRGB-encoded or float");
    expect({}, VK_FORMAT_UNDEFINED, "none");
    expect({{VK_FORMAT_UNDEFINED, srgb}}, VK_FORMAT_B8G8R8A8_UNORM, "any format (a single UNDEFINED)");
    expect({{VK_FORMAT_UNDEFINED, srgb}, {VK_FORMAT_B8G8R8A8_SRGB, srgb}}, VK_FORMAT_B8G8R8A8_SRGB, "UNDEFINED among others is none");
    return failures;
}

// The present mode: FIFO with vsync; without, immediate on a variable-refresh display (mailbox turns it off),
// else mailbox, else immediate, else FIFO.
int present_mode_test() {
    using qilin::host::present_mode;
    constexpr VkPresentModeKHR fifo = VK_PRESENT_MODE_FIFO_KHR, mailbox = VK_PRESENT_MODE_MAILBOX_KHR, immediate = VK_PRESENT_MODE_IMMEDIATE_KHR;
    int failures = 0;
    const auto expect = [&](const std::vector<VkPresentModeKHR>& offered, bool vsync, bool vrr, VkPresentModeKHR want, const char* what) {
        if (const VkPresentModeKHR got = present_mode(offered, vsync, vrr); got != want)
            std::printf("vktest: the present mode, %s: %d, not %d\n", what, int(got), int(want)), ++failures;
    };
    expect({fifo, mailbox, immediate}, true, false, fifo, "vsync");
    expect({fifo, mailbox, immediate}, true, true, fifo, "vsync, variable refresh");
    expect({fifo, mailbox, immediate}, false, false, mailbox, "no vsync");
    expect({fifo, mailbox, immediate}, false, true, immediate, "no vsync, variable refresh");
    expect({fifo, mailbox}, false, true, mailbox, "no vsync, variable refresh, no immediate");
    expect({fifo, immediate}, false, false, immediate, "no vsync, no mailbox");
    expect({fifo}, false, false, fifo, "FIFO alone");
    return failures;
}
}  // namespace

// Saving the pipelines into a folder that can't take them: told once, at the third failure in a row,
// then never tried again; a save that works in between starts the count again.
int save_failures_test() {
    qilin::host::SaveFailures s;
    int failures = 0;
    const bool told[] = {s.record(false), s.record(true), s.record(false), s.record(false), s.record(false), s.record(false), s.record(true)};
    const bool want[] = {false, false, false, false, true, false, false};
    for (size_t i = 0; i < std::size(told); ++i)
        if (told[i] != want[i]) std::printf("vktest: save %zu: told %d\n", i, int(told[i])), ++failures;
    if (!s.given_up()) std::puts("vktest: saving goes on after three failures in a row"), ++failures;
    return failures;
}

// A Vulkan list that grows between counting and filling (VK_INCOMPLETE) is read again whole; one that
// never settles fails, the list given before kept; an error is passed on.
int enumeration_test() {
    using qilin::host::detail::enumerate;
    int failures = 0;
    std::vector<uint32_t> entries{99};
    unsigned counts = 0;
    const auto grows = [&](uint32_t* count, uint32_t* values) {
        if (!values) {
            *count = ++counts;
            return VK_SUCCESS;
        }
        values[0] = 10;
        if (*count < 2) return VK_INCOMPLETE;
        values[1] = 20;
        return VK_SUCCESS;
    };
    if (enumerate(entries, grows) != VK_SUCCESS || entries != std::vector<uint32_t>{10, 20} || counts != 2)
        std::puts("vktest: a list that grew between counting and filling wasn't read again"), ++failures;
    const auto unstable = [](uint32_t* count, uint32_t* values) {
        *count = 1;
        return values ? VK_INCOMPLETE : VK_SUCCESS;
    };
    if (enumerate(entries, unstable) != VK_INCOMPLETE || entries != std::vector<uint32_t>{10, 20})
        std::puts("vktest: a list that never settles isn't refused"), ++failures;
    const auto failed = [](uint32_t* count, uint32_t* values) {
        *count = 1;
        return values ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
    };
    if (enumerate(entries, failed) != VK_ERROR_OUT_OF_HOST_MEMORY) std::puts("vktest: a list's error is lost"), ++failures;
    const auto empty = [](uint32_t* count, uint32_t*) {
        *count = 0;
        return VK_SUCCESS;
    };
    if (enumerate(entries, empty) != VK_SUCCESS || !entries.empty()) std::puts("vktest: an empty list isn't empty"), ++failures;
    return failures;
}

// The pipeline cache's bytes for saving: a cache that grew between sizing and filling is asked
// again (it was a failed save, and three stopped saving for the session); an empty one is nothing
// to save, not a failure; a driver's error is.
int pipeline_cache_bytes_test() {
    using qilin::host::pipeline_cache_bytes;
    int failures = 0;
    std::vector<char> out;
    size_t grown = 4;
    unsigned asks = 0;
    const auto growing = [&](size_t* size, void* data) {
        ++asks;
        if (!data) {
            *size = grown;
            return VK_SUCCESS;
        }
        if (*size < grown + 2) {  // (two more bytes by the time it's filled, the first time)
            std::memset(data, 'a', *size);
            grown += 2;
            return VK_INCOMPLETE;
        }
        std::memset(data, 'b', grown);
        *size = grown;
        return VK_SUCCESS;
    };
    grown = 4;
    const auto settles = [&](size_t* size, void* data) {
        if (!data) {
            *size = grown;
            return VK_SUCCESS;
        }
        if (asks++ == 0) {
            std::memset(data, 'a', *size);
            grown += 2;
            return VK_INCOMPLETE;
        }
        std::memset(data, 'b', grown);
        *size = grown;
        return VK_SUCCESS;
    };
    asks = 0;
    if (!pipeline_cache_bytes(out, settles) || out != std::vector<char>(6, 'b'))
        std::puts("vktest: a pipeline cache that grew while it was read wasn't read again"), ++failures;
    grown = 4, asks = 0;
    if (!pipeline_cache_bytes(out, growing) || out.empty() || out.size() > grown)
        std::puts("vktest: a pipeline cache that keeps growing isn't saved as far as it got"), ++failures;
    const auto nothing = [](size_t* size, void*) {
        *size = 0;
        return VK_SUCCESS;
    };
    if (!pipeline_cache_bytes(out, nothing) || !out.empty()) std::puts("vktest: an empty pipeline cache counts as a failed save"), ++failures;
    const auto broken = [](size_t* size, void* data) {
        *size = 8;
        return data ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
    };
    if (pipeline_cache_bytes(out, broken) || !out.empty()) std::puts("vktest: a driver's error reading the cache is taken for bytes"), ++failures;
    return failures;
}

// Vulkan's results by name in the fatal message, not "an unknown result" for one a driver commonly gives.
int result_name_test() {
    int failures = 0;
    for (const VkResult r : {VK_ERROR_UNKNOWN, VK_ERROR_FRAGMENTATION, VK_ERROR_INVALID_EXTERNAL_HANDLE, VK_ERROR_DEVICE_LOST})
        if (std::strncmp(qilin::host::result_name(r), "VK_", 3) != 0) std::printf("vktest: result %d has no name\n", int(r)), ++failures;
    return failures;
}

// An image that is drawn into, made just after buffers in the memory the CPU writes the GPU's through,
// keeps what is drawn into it, whether or not images may share memory (ImageMemory: a driver that lost it).
static int drawn_into_images_test() {
    using namespace qilin::host;
    Gpu gpu = Gpu::create({}, false);
    constexpr uint32_t kSide = 64, kRounds = 6;
    constexpr VkDeviceSize kBytes = VkDeviceSize(kSide) * kSide * 4;
    ImageMemory shared;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = gpu.family;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<Image> images;
    std::vector<std::pair<VkBuffer, VkDeviceMemory>> buffers;
    Buffer back = Buffer::host_visible(gpu, kBytes * kRounds, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    int failures = vkCreateCommandPool(gpu.device, &pci, nullptr, &pool) != VK_SUCCESS;
    for (uint32_t round = 0; round < kRounds && !failures; ++round) {
        constexpr VkMemoryPropertyFlags kBoth = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        for (const VkDeviceSize size : {VkDeviceSize(3) << 20, VkDeviceSize(1) << 20, VkDeviceSize(256) << 10}) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = size, bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
            VkBuffer buffer = VK_NULL_HANDLE;
            if (vkCreateBuffer(gpu.device, &bci, nullptr, &buffer) != VK_SUCCESS) continue;
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(gpu.device, buffer, &req);
            VkDeviceMemory memory = VK_NULL_HANDLE;
            for (uint32_t i = 0; i < gpu.memory.memoryTypeCount && !memory; ++i) {
                if (!(req.memoryTypeBits & (1u << i)) || (gpu.memory.memoryTypes[i].propertyFlags & kBoth) != kBoth) continue;
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                mai.allocationSize = req.size, mai.memoryTypeIndex = i;
                if (vkAllocateMemory(gpu.device, &mai, nullptr, &memory) != VK_SUCCESS) memory = VK_NULL_HANDLE;
            }
            if (memory) (void)vkBindBufferMemory(gpu.device, buffer, memory, 0);
            buffers.emplace_back(buffer, memory);
        }
        constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        images.push_back(Image::create(gpu, kSide, kSide, VK_FORMAT_R8G8B8A8_UNORM, kUsage, 1, VK_SAMPLE_COUNT_1_BIT, &shared));
        const Image& im = images.back();
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool, cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, cai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        if (vkAllocateCommandBuffers(gpu.device, &cai, &cmd) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
            ++failures;
            break;
        }
        transition(cmd, im.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo red{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        red.imageView = im.view, red.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        red.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, red.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        red.clearValue.color.float32[0] = red.clearValue.color.float32[3] = 1.0f;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = {kSide, kSide}, ri.layerCount = 1, ri.colorAttachmentCount = 1, ri.pColorAttachments = &red;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdEndRendering(cmd);
        transition(cmd, im.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.bufferOffset = kBytes * round;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kSide, kSide, 1};
        vkCmdCopyImageToBuffer(cmd, im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &copy);
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &dep);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1, si.pCommandBuffers = &cmd;
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS || vkQueueSubmit(gpu.queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(gpu.queue) != VK_SUCCESS) {
            ++failures;
            break;
        }
        const auto* px = static_cast<const uint8_t*>(back.mapped) + size_t(kBytes) * round;
        if (px[0] != 255 || px[1] != 0 || px[2] != 0 || px[3] != 255) {
            std::printf("vktest: image %u lost what was drawn into it: %u,%u,%u,%u\n", round, px[0], px[1], px[2], px[3]);
            ++failures;
        }
    }
    vkDeviceWaitIdle(gpu.device);
    for (Image& im : images) im.destroy(gpu);
    for (const auto& [buffer, memory] : buffers) {
        vkDestroyBuffer(gpu.device, buffer, nullptr);
        vkFreeMemory(gpu.device, memory, nullptr);
    }
    back.destroy(gpu);
    shared.destroy(gpu);
    vkDestroyCommandPool(gpu.device, pool, nullptr);
    gpu.destroy();
    return failures;
}

// After a lost device: the display lets go of it and waits for a card (wait_for_card), here one that
// isn't there at the first look; a wait can be ended, and the next display draws.
static int card_wait_test() {
    using qilin::host::Display;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) std::printf("vktest: the wait for a card: %s\n", what), ++failures;
    };
#if defined(_WIN32)
    _putenv_s("QILIN_TEST_NO_CARD", "1");
#else
    setenv("QILIN_TEST_NO_CARD", "1", 1);
#endif
    Display::Options o;
    o.headless = true;
    o.width = 64, o.height = 36;
    unsigned steps = 0, missing = 0;
    {
        Display lost(o);
        const auto end = lost.wait_for_card([&](unsigned none_yet) {
            ++steps, missing = std::max(missing, none_yet);
            return true;
        });
        check(end == Display::CardWait::Back && missing == 1 && steps > 10, "it goes on once there is one, having asked again");
    }
    Display next(o);
    check(next.gpu().device != VK_NULL_HANDLE, "the next display has a device");
    check(next.wait_for_card([](unsigned) { return false; }) == Display::CardWait::Closed, "it ends when it is told to");
    return failures;
}

int main() {
    if (const int failures = controller_db_test() + save_failures_test() + controller_key_test() + surface_format_test() + present_mode_test() +
                             enumeration_test() + pipeline_cache_bytes_test() + result_name_test())
        return failures;
    if (!vulkan_13_device()) {
        std::puts("vktest: no Vulkan 1.3 device here: skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    if (const int failures = drawn_into_images_test()) return failures;
    if (const int failures = card_wait_test()) return failures;
    qilin::host::Display::Options o;
    o.headless = true;
    o.width = 64;
    o.height = 36;
    qilin::host::Display d(o);
    d.present_again();  // Before the first game picture, the startup overlay has a black background.
    const auto startup = d.read_back();
    if (startup.size() != 64 * 36 * 4 || startup[0] || startup[1] || startup[2]) {
        std::puts("vktest: the startup picture is not black");
        return 1;
    }
    std::vector<uint8_t> frame(8 * 4 * 4);
    for (size_t i = 0; i < frame.size(); i += 4) frame[i] = 255, frame[i + 1] = 0, frame[i + 2] = 0, frame[i + 3] = 255;  // red
    if (!d.present(8, 4, frame.data(), 2.0f, 4)) {  // 64x32 inside 64x36: bars of 2 rows
        std::puts("vktest: the first game picture was rejected");
        return 1;
    }
    const std::vector<uint8_t> px = d.read_back();
    auto at = [&](int x, int y) { return &px[static_cast<size_t>(y * 64 + x) * 4]; };
    int failures = 0;
    auto expect = [&](int x, int y, uint8_t r, const char* what) {
        if (at(x, y)[0] != r || at(x, y)[1] != 0 || at(x, y)[2] != 0) {
            std::printf("vktest: %s at (%d,%d) is %u,%u,%u\n", what, x, y, at(x, y)[0], at(x, y)[1], at(x, y)[2]);
            ++failures;
        }
    };
    expect(32, 0, 0, "the top bar");
    expect(32, 35, 0, "the bottom bar");
    expect(32, 18, 255, "the frame");
    expect(0, 2, 255, "the frame's corner");

    // Fill the window: no bars.
    qilin::host::Picture pic;
    pic.scaling = qilin::host::Scaling::stretch;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), 2.0f, 4);
    {
        const std::vector<uint8_t> s = d.read_back();
        if (s[0] != 255 || s[(35 * 64 + 32) * 4] != 255) {
            std::puts("vktest: stretched, the picture doesn't reach the corners");
            ++failures;
        }
    }
    // Whole multiples: a 4-line, 2:1 picture is 8x4; 64x36 holds it 8 times (64x32), so it's
    // 64x32 again; with 6 lines (12x6), 5 times: 60x30, from (2,3).
    pic.scaling = qilin::host::Scaling::integer;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), 2.0f, 6);
    {
        const std::vector<uint8_t> s = d.read_back();
        auto red = [&](int x, int y) { return s[static_cast<size_t>(y * 64 + x) * 4] == 255; };
        if (red(1, 18) || !red(2, 18) || !red(61, 18) || red(62, 18) || red(32, 2) || !red(32, 3) || !red(32, 32) || red(32, 33)) {
            std::puts("vktest: whole multiples: the picture isn't at 60x30 from (2,3)");
            ++failures;
        }
    }
    // A CRT: mid grey on 4 raster lines into 36 rows (9 a line, enough for the
    // gaps to show): a line's centre is bright, the gap between two dark.
    // (Bright lines spread to nearly fill their gaps, as a tube's do.)
    pic.scaling = qilin::host::Scaling::stretch;
    pic.look = qilin::host::Look::crt;
    pic.scanlines = 1.0f;
    pic.mask = 0.0f;
    d.set_picture(pic);
    std::vector<uint8_t> grey(8 * 4 * 4, 128);
    d.present(8, 4, grey.data(), 2.0f, 4);
    {
        const std::vector<uint8_t> s = d.read_back();
        auto g = [&](int y) { return int(s[static_cast<size_t>(y * 64 + 32) * 4 + 1]); };
        // 36 rows, 9 a line: centres at 4.5, 13.5 ...; the gap at 9.
        // crt.frag's beams worked out by hand for grey 128: 148 at a centre, 103 in the gap.
        if (std::abs(g(4) - 148) > 3 || std::abs(g(13) - 148) > 3 || std::abs(g(9) - 103) > 3) {
            std::printf("vktest: CRT: line centre %d, gap %d, next centre %d\n", g(4), g(9), g(13));
            ++failures;
        }
    }
    // A capture: the last picture as it was shown (the CRT's, here), at the target's size.
    {
        const std::vector<uint8_t> shown = d.read_back();
        uint32_t cw = 0, ch = 0;
        const std::vector<uint8_t> shot = d.capture(cw, ch);
        if (cw != 64 || ch != 36 || shot != shown) {
            std::printf("vktest: a capture is %ux%u, %s the picture shown\n", cw, ch, shot == shown ? "and" : "and not");
            ++failures;
        }
    }
    // SMAA: a staircase edge (white where x > y) shown pixel for pixel. Without it every pixel is
    // black or white; with it the steps are blended and the flat areas are untouched.
    pic = qilin::host::Picture{};
    pic.scaling = qilin::host::Scaling::stretch;
    pic.smooth = false;
    std::vector<uint8_t> stairs(64 * 36 * 4, 255);
    for (int y = 0; y < 36; ++y)
        for (int x = 0; x < 64; ++x)
            if (x <= y)
                for (int c = 0; c < 3; ++c) stairs[static_cast<size_t>(y * 64 + x) * 4 + static_cast<size_t>(c)] = 0;
    const auto shades = [&](bool smaa, bool& flat_kept) {
        pic.smaa = smaa;
        d.set_picture(pic);
        d.present(64, 36, stairs.data(), 64.0f / 36.0f, 36);
        const std::vector<uint8_t> s = d.read_back();
        int between = 0;
        for (size_t i = 0; i < s.size(); i += 4) between += s[i] > 8 && s[i] < 247;
        flat_kept = s[(30 * 64 + 2) * 4] == 0 && s[(2 * 64 + 60) * 4] == 255;  // far below and far above the edge
        return between;
    };
    {
        bool flat_plain = false, flat_smaa = false;
        const int plain = shades(false, flat_plain), smoothed = shades(true, flat_smaa);
        if (plain != 0 || smoothed < 20 || !flat_plain || !flat_smaa) {
            std::printf("vktest: SMAA: %d blended pixels without it, %d with it (the flat areas %s)\n", plain, smoothed,
                        flat_plain && flat_smaa ? "kept" : "changed");
            ++failures;
        }
        // And once more without: the pass is really off again.
        if (shades(false, flat_plain) != 0) {
            std::puts("vktest: SMAA stays on after it's switched off");
            ++failures;
        }
    }
    // FSR 1: a 16x9 picture, black on the left half and white on the right, shown four times its
    // size. Flat areas stay as they are, and the edge is sharper than bilinear filtering leaves it.
    if (d.fsr_available()) {
        std::vector<uint8_t> halves(16 * 9 * 4, 255);
        for (int y = 0; y < 9; ++y)
            for (int x = 0; x < 8; ++x)
                for (int c = 0; c < 3; ++c) halves[static_cast<size_t>(y * 16 + x) * 4 + static_cast<size_t>(c)] = 0;
        const auto row = [&](bool fsr) {
            pic = qilin::host::Picture{};
            pic.scaling = qilin::host::Scaling::stretch;
            pic.fsr = fsr;
            pic.sharpness = 0.8f;
            d.set_picture(pic);
            d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
            const std::vector<uint8_t> s = d.read_back();
            std::vector<int> out(64);
            for (int x = 0; x < 64; ++x) out[static_cast<size_t>(x)] = s[static_cast<size_t>(18 * 64 + x) * 4];
            return out;
        };
        const std::vector<int> soft = row(false), sharp = row(true);
        // Bilinear: 32 and 223 a pixel and a half either side of the edge (x = 30, 33).
        const bool soft_ok = std::abs(soft[30] - 32) <= 3 && std::abs(soft[33] - 223) <= 3;
        const bool flat = sharp[4] == 0 && sharp[20] == 0 && sharp[44] == 255 && sharp[60] == 255;
        const bool sharper = sharp[30] + (255 - sharp[33]) < soft[30] + (255 - soft[33]) - 20;
        if (!soft_ok || !flat || !sharper) {
            std::printf("vktest: FSR: across the edge bilinear gives %d %d %d %d, FSR %d %d %d %d; flat areas %d %d %d %d\n", soft[30], soft[31],
                        soft[32], soft[33], sharp[30], sharp[31], sharp[32], sharp[33], sharp[4], sharp[20], sharp[44], sharp[60]);
            ++failures;
        }
        // At whole multiples FSR stands aside (the pixels are the point): exactly the plain picture.
        pic.scaling = qilin::host::Scaling::integer, pic.smooth = false, pic.fsr = false;
        d.set_picture(pic);
        d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
        const std::vector<uint8_t> whole = d.read_back();
        pic.fsr = true;
        d.set_picture(pic);
        d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
        if (d.read_back() != whole) {
            std::puts("vktest: FSR changes the picture at whole multiples");
            ++failures;
        }
        // Both together, then a capture of it: the passes run for a capture as for a present.
        pic.scaling = qilin::host::Scaling::stretch, pic.smaa = true, pic.fsr = true;
        d.set_picture(pic);
        d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
        const std::vector<uint8_t> both = d.read_back();
        uint32_t cw = 0, ch = 0;
        if (d.capture(cw, ch) != both || both[(18 * 64 + 4) * 4] != 0 || both[(18 * 64 + 60) * 4] != 255) {
            std::puts("vktest: SMAA and FSR together: the capture isn't the picture shown, or the flat areas changed");
            ++failures;
        }
    } else {
        std::puts("vktest: this device's queue has no compute shaders: FSR not tested");
    }
    // A window a pixel wide and a 4:1 picture: a quarter of a pixel high, it's still drawn (a pixel),
    // not given a viewport with no height.
    {
        qilin::host::Display::Options thin;
        thin.headless = true;
        thin.width = 1;
        thin.height = 36;
        qilin::host::Display t(thin);
        t.present(8, 4, frame.data(), 4.0f, 4);
        const std::vector<uint8_t> s = t.read_back();
        if (s.size() != 36 * 4 || s[17 * 4] != 255) {
            std::puts("vktest: a picture under a pixel high isn't shown in a window a pixel wide");
            ++failures;
        }
    }
    // The player's colours: as worked out from colours_of, whichever pass draws the picture; and a plain grey stays grey
    // whatever the aid.
    {
        using qilin::host::ColourAid;
        qilin::host::Display t(o);
        std::vector<uint8_t> flat(64 * 36 * 4);
        for (size_t i = 0; i < flat.size(); i += 4) flat[i] = 180, flat[i + 1] = 90, flat[i + 2] = 40, flat[i + 3] = 255;
        const struct {
            uint8_t bright, contrast, gamma, saturation;
            ColourAid aid;
        } wishes[] = {{100, 100, 100, 100, ColourAid::none}, {120, 80, 140, 100, ColourAid::none}, {100, 100, 100, 0, ColourAid::none},
                      {90, 120, 80, 150, ColourAid::protan}, {100, 100, 100, 100, ColourAid::deutan}, {100, 100, 100, 100, ColourAid::tritan}};
        for (const auto& wish : wishes)
            for (int way = 0; way < 6; ++way) {  // the picture's own size, larger, smaller (the area filter), a CRT, SMAA, FSR
                pic = qilin::host::Picture{};
                pic.scaling = qilin::host::Scaling::stretch;
                pic.look = way == 3 ? qilin::host::Look::crt : qilin::host::Look::plain;
                pic.scanlines = pic.mask = 0;
                pic.smaa = way == 4, pic.fsr = way == 5;
                const uint32_t w = way == 1 || way == 5 ? 32 : 64, h = way == 1 || way == 5 ? 18 : 36;
                qilin::host::Display::Options half = o;
                half.width = 32, half.height = 18;
                std::unique_ptr<qilin::host::Display> smaller;
                if (way == 2) smaller = std::make_unique<qilin::host::Display>(half);
                qilin::host::Display& on = smaller ? *smaller : t;
                on.set_picture(pic);
                on.present(w, h, flat.data(), 16.0f / 9.0f, h);
                const std::vector<uint8_t> plain = on.read_back();
                pic.brightness = wish.bright, pic.contrast = wish.contrast, pic.gamma = wish.gamma, pic.saturation = wish.saturation;
                pic.colour_aid = wish.aid;
                on.set_picture(pic);
                on.present(w, h, flat.data(), 16.0f / 9.0f, h);
                const std::vector<uint8_t> s = on.read_back();
                const qilin::host::Colours want = qilin::host::colours_of(pic);
                const size_t at_middle = (size_t{smaller ? 9u : 18u} * (smaller ? 32u : 64u) + 16u) * 4;
                for (size_t i = 0; i < 3; ++i) {
                    float v = want.rows[i][3];
                    for (size_t j = 0; j < 3; ++j) v += want.rows[i][j] * float(plain[at_middle + j]) / 255.0f;
                    const float out = want.any ? std::pow(std::clamp(v, 0.0f, 1.0f), want.power) * 255.0f : float(plain[at_middle + i]);
                    if (std::abs(float(s[at_middle + i]) - out) > 1.6f)
                        std::printf("vktest: colours: way %d, gamma %d, aid %d: %zu is %d, not %.1f\n", way, wish.gamma, int(wish.aid), i,
                                    s[at_middle + i], double(out)), ++failures;
                }
            }
        for (const ColourAid aid : {ColourAid::protan, ColourAid::deutan, ColourAid::tritan}) {
            pic = qilin::host::Picture{};
            pic.colour_aid = aid;
            for (const auto& row : qilin::host::colours_of(pic).rows)
                if (std::abs(row[0] + row[1] + row[2] - 1.0f) > 1e-4f) std::puts("vktest: colours: an aid tints greys"), ++failures;
        }
    }
    std::printf("vktest: %s on %s\n", failures ? "FAILED" : "passed", d.device_name().c_str());
    // Saved pipeline cache data: the device's own fits; another device's or driver's (its cache
    // UUID), a cut-off header or none doesn't.
    {
        const qilin::host::Gpu& g = d.gpu();
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        VkPipelineCache cache;
        qilin::host::check(vkCreatePipelineCache(g.device, &ci, nullptr, &cache), "vkCreatePipelineCache");
        size_t n = 0;
        vkGetPipelineCacheData(g.device, cache, &n, nullptr);
        std::vector<uint8_t> own(n);
        vkGetPipelineCacheData(g.device, cache, &n, own.data());
        vkDestroyPipelineCache(g.device, cache, nullptr);
        std::vector<uint8_t> other = own, cut(own.begin(), own.begin() + std::min<size_t>(own.size(), 31));
        if (other.size() > 16) other[16] ^= 1;
        if (!g.pipeline_cache_fits(own.data(), own.size()) || g.pipeline_cache_fits(other.data(), other.size()) ||
            g.pipeline_cache_fits(cut.data(), cut.size()) || g.pipeline_cache_fits(nullptr, 0)) {
            std::puts("vktest: the pipeline cache's header isn't told apart");
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
