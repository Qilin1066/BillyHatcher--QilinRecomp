// Vulkan 1.3: the instance, the one device we draw with, and small helpers.
//
// The baseline (docs/roadmap-and-design-targets.md, "Vulkan baseline"): 1.3
// core, and of its optional features only what Mesa's v3dv driver gives a
// Raspberry Pi 4. Anything required is checked when the device is created, and
// a missing piece stops the program with its name: there are no fallbacks.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <volk.h>
#if defined(__APPLE__)
#include <vulkan/vulkan_beta.h>  // VK_KHR_portability_subset
#endif

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <mutex>
#include <string>
#include <vector>

namespace qilin::host {

struct Gpu;
[[noreturn]] void die(const char* format, ...);
void check(VkResult r, const char* what);  // dies with the call's name and the error, by name
const char* result_name(VkResult r);       // "VK_ERROR_DEVICE_LOST", or "an unknown result"
// VK_ERROR_DEVICE_LOST (the driver stopped or reset the GPU) as check throws it on a thread that asked
// for that with throw_lost(true): its caller makes the device again (main.cpp) or ends its thread's
// work. On any other thread it ends the program, as every other error does. throw_lost gives back
// what the thread had asked for before.
struct DeviceLost {
    const char* call;  // the call that said so (a literal)
};
bool throw_lost(bool on);
// vkWaitForFences with an end (after Ridge Racer 7 QilinRecomp's): said in the log after 5 seconds, and after 30
// the game stops naming what holds a GPU up. Without one a hung driver or another program's overlay left a frozen
// window for good, with nothing said. For fences the GPU signals within a frame or so.
void wait_fences(const Gpu& gpu, uint32_t count, const VkFence* fences, const char* what);
inline void wait_fence(const Gpu& gpu, VkFence fence, const char* what) { wait_fences(gpu, 1, &fence, what); }
// One vkQueueSubmit2 on the GPU's queue. Refused for want of memory (another program has filled the card), it is
// tried again for three seconds, once the frames before are done and `make_room` has given back what it can.
void queue_submit(const Gpu& gpu, const VkSubmitInfo2& info, VkFence fence, const std::function<void()>& make_room = {});
// A line of the log (stderr, which the program's log takes in).
void note(const char* format, ...);
// Where die's message goes instead of only stderr: the program's own fatal
// path (its log), which doesn't return. Unset, die writes to stderr and exits.
void set_fatal_handler(void (*handler)(const char* message));

namespace detail {
// A Vulkan list (devices, extensions, a surface's formats): counted, then filled. A driver's list
// can grow between the two calls (VK_INCOMPLETE: a device or display plugged in meanwhile), which
// was taken for a failure or left the list cut short: counted and filled again, a few times, the
// partial list never used. (As Toy Commander QilinRecomp's host.)
template <typename T, typename Query>
VkResult enumerate(std::vector<T>& entries, Query query) {
    std::vector<T> pending;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint32_t count = 0;
        const VkResult counted = query(&count, nullptr);
        if (counted != VK_SUCCESS) return counted;
        pending.resize(count);
        if (count != 0) {
            const VkResult result = query(&count, pending.data());
            if (result == VK_INCOMPLETE) continue;
            if (result != VK_SUCCESS) return result;
            if (count > pending.size()) return VK_ERROR_INITIALIZATION_FAILED;
            pending.resize(count);
        }
        entries.swap(pending);
        return VK_SUCCESS;
    }
    return VK_INCOMPLETE;
}
}  // namespace detail

// vkGetPipelineCacheData's bytes (`get` is that call on the cache), for saving. The cache can grow
// between the call that sizes it and the one that fills it while pipelines are still compiling:
// that answer (VK_INCOMPLETE) was counted as a failed save, and three in a row stopped the
// pipelines being saved for the session, blamed on the folder. Asked again a few times; the last
// time what fits is taken (Vulkan: data written by an incomplete call is a valid cache too). An
// empty cache (nothing compiled yet, or a driver that keeps none) is nothing to save, not a
// failure: `out` is left empty. False only when the driver fails.
template <typename Get>
bool pipeline_cache_bytes(std::vector<char>& out, Get get) {
    out.clear();
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        size_t size = 0;
        if (get(&size, nullptr) != VK_SUCCESS) return false;
        if (size == 0) return true;
        out.resize(size);
        const VkResult filled = get(&size, out.data());
        if (filled == VK_SUCCESS || (filled == VK_INCOMPLETE && attempt == 3)) {
            out.resize(std::min(size, out.size()));
            return true;
        }
        if (filled != VK_INCOMPLETE) break;
    }
    out.clear();
    return false;
}

struct Gpu {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;  // graphics, transfer and (with a surface) present
    uint32_t family = 0;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory{};
    std::string name;
    // Optional features, enabled where the device has them (the renderer
    // approximates without them, and says so once): GX's logic ops, its line
    // widths and its point sizes; depth clamping, for GX's clipping turned off
    // (XF 0x1005: nothing is cut at the near and far planes).
    bool logic_op = false, wide_lines = false, large_points = false, depth_clamp = false;
    // Dual-source blending: a second colour output for the blend factors (GX's constant
    // destination alpha beside blending by the pixel's own alpha; not on a Pi 4).
    bool dual_src_blend = false;
    // Storage images read and written without a format in the shader (FSR 3's passes need both).
    bool storage_without_format = false;
    float max_line_width = 1.0f, max_point_size = 1.0f;
    // VK_KHR_present_id + VK_KHR_present_wait: the display can wait until a
    // frame is on screen, to keep at most one queued behind it (latency).
    bool present_wait = false;
    // VK_EXT_swapchain_maintenance1: a fence for each present, signalled once the presentation
    // engine is done with what it waits on (the display destroys those only then).
    bool present_fences = false;
    // VK_EXT_extended_dynamic_state3's blend enable, equation and write mask:
    // one pipeline serves every blend state, set per draw instead of compiled
    // in (no pipeline to build when the game uses a new one). dynamic_logic:
    // the logic op too (with VK_EXT_extended_dynamic_state2's). QILIN_NO_DYNAMIC_BLEND=1: off.
    bool dynamic_blend = false, dynamic_logic = false;
    // Anisotropic texture filtering: the most the device allows, or 1 without it.
    float max_anisotropy = 1.0f;
    // Whether a sampler's LOD bias has an effect. Metal's samplers have none (VK_KHR_portability_subset's
    // samplerMipLodBias): the shader adds it there.
    bool sampler_lod_bias = true;
    // Every device here that could draw (the settings menu offers them).
    std::vector<std::string> usable;
    // The driver's name and version, the device's Vulkan version and the loader's, for the log (reports).
    std::string driver;
    std::string preferred_why;  // why the device asked for (prefer) isn't the one in use (empty: it is, or none was)
    // The Vulkan layers the loader offers (other programs' overlays and recorders among them), for the log.
    std::vector<std::string> layers;
    bool software = false;  // a software renderer (llvmpipe, WARP): slow, and said so

    // `instance_extensions`: what the window system needs (none when headless).
    // `surface`: if given, the queue must be able to present to it.
    static Gpu create(std::span<const char* const> instance_extensions, bool want_swapchain,
                      VkSurfaceKHR (*make_surface)(VkInstance, void*) = nullptr, void* surface_arg = nullptr,
                      VkSurfaceKHR* surface_out = nullptr);
    void destroy();
    // Whether a graphics card takes work just now: after a lost device its driver may be away for a while
    // (being updated, or started again). `software`: the processor counts too (it drew before). Asked
    // with an instance of its own, so not while a Gpu is in use. QILIN_TEST_NO_CARD=<n> (tests): the
    // first n answers are no.
    static bool offered(bool software);

    // The device to use when it's there (by its name; empty: the best one).
    // Set before create.
    static void prefer(const std::string& name);

    // Other programs' implicit layers (Steam's, OBS's, RivaTuner's...) load into every Vulkan program unasked, and
    // one that misbehaves can stop the game before its first picture. Whether a layer by this name is one of those,
    // and leaving them out: set before create, for this process only.
    static bool overlay_layer(const std::string& name);
    static void leave_out_overlays();
    static bool overlays_left_out();

    // How much a device is wanted: the settings' first, a software renderer last.
    static int device_score(VkPhysicalDeviceType type, bool preferred);

    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;
    // Whether saved pipeline cache data (vkGetPipelineCacheData's) is this device's and driver's, by its
    // header: Vulkan takes only such data, and some drivers fail badly on another's or a damaged one.
    bool pipeline_cache_fits(const void* data, size_t size) const;
};

// Saving the pipeline cache and its keys: a save that fails is tried again later, but once
// kTries in a row have failed (a read-only or full folder) not again this session.
struct SaveFailures {
    static constexpr int kTries = 3;
    int in_a_row = 0;
    bool given_up() const { return in_a_row >= kTries; }
    // Counts a save; true for the failure that gives up (to be told once).
    bool record(bool saved) {
        if (given_up()) return false;
        in_a_row = saved ? 0 : in_a_row + 1;
        return given_up();
    }
};

// A buffer or image with its own memory (the renderer will pool these).
struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
    // Mapped, coherent; with TRANSFER_DST (read back by the CPU) in cached memory where there is such.
    static Buffer host_visible(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage);
    void destroy(const Gpu& gpu);
};
// Memory for small images, taken from the driver in blocks. A driver's allocation costs it a good
// part of a millisecond, and a game's new scene brings dozens of textures in one frame.
// Any thread (destroy: once no other uses it).
class ImageMemory {
public:
    static constexpr VkDeviceSize kBlock = 32u << 20, kLargest = 4u << 20;  // a larger image has memory of its own
    // Room for an image: false if it is too large, or the driver has no block left to give.
    bool take(const Gpu& gpu, const VkMemoryRequirements& req, uint32_t type, VkDeviceMemory& memory, VkDeviceSize& at);
    void give(const Gpu& gpu, VkDeviceMemory memory, VkDeviceSize at);
    void destroy(const Gpu& gpu);  // (its images destroyed)

private:
    struct Place {
        VkDeviceSize at, size;
    };
    struct Block {
        VkDeviceMemory memory;
        uint32_t type;
        std::vector<Place> used;  // in order
    };
    std::mutex lock_;
    std::vector<Block> blocks_;
};

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, levels = 1;
    ImageMemory* pool = nullptr;  // whose `memory` is, from pool_at; none: its own
    VkDeviceSize pool_at = 0;
    // Depth formats get a depth view; others a colour view of every level. `samples`: a
    // multisampled image's, for drawing into (one level).
    static Image create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                        uint32_t levels = 1, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, ImageMemory* pool = nullptr);
    // The same, but with no memory left for it false and `out` an Image of nulls (and why), for what can be
    // done without (create stops the game). Any other failure stops it as create's does.
    static bool try_create(Image& out, const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                           uint32_t levels = 1, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, ImageMemory* pool = nullptr,
                           VkResult* why = nullptr);
    void destroy(const Gpu& gpu);
};

// One layout transition with synchronization2, for everything the image needs
// (and an execution and memory dependency on all earlier work on the queue).
void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);
bool is_depth(VkFormat format);
// Tests: the next this many try_create calls of an image at least `g_refuse_from` pixels large find no memory.
extern std::atomic<int> g_refuse_images;
extern std::atomic<uint32_t> g_refuse_from;

}  // namespace qilin::host
