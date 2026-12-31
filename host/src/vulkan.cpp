// Vulkan 1.3 device setup (vulkan.hpp).
#include "qilin/host/vulkan.hpp"
#include "qilin/host/device_fault.hpp"
#include "qilin/host/display_names.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#if defined(QILIN_IOS)
#include "qilin/host/ios.hpp"
#endif

namespace qilin::host {

#if defined(QILIN_IOS)
PFN_vkGetInstanceProcAddr moltenvk_loader();  // moltenvk.cpp
#endif

namespace {
std::atomic<void (*)(const char*)> g_fatal{nullptr};
}  // namespace

void set_fatal_handler(void (*handler)(const char* message)) { g_fatal.store(handler, std::memory_order_release); }

void die(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (const auto handler = g_fatal.load(std::memory_order_acquire)) handler(text);  // (doesn't return)
    std::fprintf(stderr, "billy: %s\n", text);
    std::fflush(nullptr);
#if defined(QILIN_IOS)
    ios::show_fatal(text);  // before the game's own fatal path is set: nobody sees an app's stderr (from Punch-Out!!)
#endif
    std::_Exit(70);
}

const char* result_name(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_INCOMPLETE: return "VK_INCOMPLETE";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
    case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
    // (Said only as "an unknown result" before: VK_ERROR_UNKNOWN is what many drivers answer a
    // failure they don't classify with, and the others are core 1.1 and 1.2 results.)
    case VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
    case VK_ERROR_FRAGMENTATION: return "VK_ERROR_FRAGMENTATION";
    case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
    case VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS: return "VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS";
    case VK_PIPELINE_COMPILE_REQUIRED: return "VK_PIPELINE_COMPILE_REQUIRED";
    case VK_ERROR_INVALID_SHADER_NV: return "VK_ERROR_INVALID_SHADER_NV";
    case VK_ERROR_VALIDATION_FAILED_EXT: return "VK_ERROR_VALIDATION_FAILED_EXT";
    default: return "an unknown result";
    }
}

thread_local bool tl_throw_lost = false;
bool throw_lost(bool on) {
    const bool was = tl_throw_lost;
    tl_throw_lost = on;
    return was;
}

void check(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return;
    if (r == VK_ERROR_DEVICE_LOST)
        if (const std::string why = device_fault::report(); !why.empty()) note("Vulkan: the device was lost (%s): %s", what, why.c_str());
    if (r == VK_ERROR_DEVICE_LOST && tl_throw_lost) throw DeviceLost{what};
    // What a player can do about the commonest: a driver that stopped is the driver's (or the
    // GPU's) failure, not something a restart of this program alone prevents next time.
    const char* hint = r == VK_ERROR_DEVICE_LOST
                           ? ": the graphics driver stopped or reset the GPU (a driver crash or timeout, the GPU removed, or "
                             "the PC woken from sleep with a driver that loses its devices). Start the game again; if it "
                             "happens again, update the graphics driver"
                       : r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY
                           ? ": out of memory (a lower render resolution in the settings, F1, needs less)"
                           : "";
    die("Vulkan: %s failed with %s (%d)%s", what, result_name(r), static_cast<int>(r), hint);
}

// On Windows a submission is where a card another program has filled says so: what it draws with doesn't
// fit all at once. Nothing of it has run then, and it may go through once the frames before are done, or
// in a moment; only after three seconds is it an error.
void queue_submit(const Gpu& gpu, const VkSubmitInfo2& info, VkFence fence, const std::function<void()>& make_room) {
    constexpr int kTries = 60;
    const auto short_of_memory = [](VkResult r) { return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY; };
    VkResult r = vkQueueSubmit2(gpu.queue, 1, &info, fence);
    for (int k = 0; short_of_memory(r) && k < kTries; ++k) {
        if (k == 0) {
            // (It can be so at every frame for as long as the other program holds the memory.)
            static std::atomic<int64_t> said{0};
            const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (const int64_t before = said.load(); before == 0 || now - before >= 60) {
                said = now;
                note("%s has no memory for a frame's work just now: trying again for %d seconds (said once a minute)", gpu.name.c_str(), kTries / 20);
            }
            (void)vkQueueWaitIdle(gpu.queue);
            if (make_room) make_room();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        r = vkQueueSubmit2(gpu.queue, 1, &info, fence);
    }
    check(r, "vkQueueSubmit2");
}

void note(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    std::fprintf(stderr, "billy: %s\n", text);
    std::fflush(stderr);
}

void wait_fences(const Gpu& gpu, uint32_t count, const VkFence* fences, const char* what) {
    // In one-second waits, counted (not the clock: a PC asleep part way through isn't the GPU's time).
    constexpr unsigned kSaid = 5, kGiveUp = 30;
    for (unsigned waited = 0;; ++waited) {
        const VkResult r = vkWaitForFences(gpu.device, count, fences, VK_TRUE, 1'000'000'000);
        if (r == VK_SUCCESS) {
            if (waited >= kSaid) std::fprintf(stderr, "billy: the GPU finished %s after %u s\n", what, waited);
            return;
        }
        if (r != VK_TIMEOUT) check(r, what);
        if (waited + 1 == kSaid) std::fprintf(stderr, "billy: the GPU hasn't finished %s in %u s (still waiting)\n", what, kSaid);
        if (waited + 1 == kGiveUp && gpu.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
            die("Vulkan: the GPU hasn't finished %s in %u s: the graphics driver has hung, or a Vulkan layer of another "
                "program's (an overlay or recorder: Steam's, OBS's, RivaTuner's...; the log lists them) holds the GPU. "
                "Start the game again; if it happens again, close those programs or start the game with "
                "QILIN_VULKAN_LAYERS=off, and update the graphics driver",
                what, kGiveUp);
    }
}

namespace {

// Other programs' implicit layers: overlays, recorders and shader caches that load into every Vulkan program (by their
// names' starts, any case), and the switches their makers give to keep them out of one (older loaders don't know
// VK_LOADER_LAYERS_DISABLE). Steam's are in by Steam, OBS's and RivaTuner's by their installers, and so on.
constexpr const char* kOverlayLayers[] = {
    "VK_LAYER_VALVE_steam_overlay", "VK_LAYER_VALVE_steam_fossilize", "VK_LAYER_OBS_HOOK",        "VK_LAYER_RTSS",
    "VK_LAYER_OW_OVERLAY",          "VK_LAYER_OW_OBS_HOOK",           "VK_LAYER_bandicam_helper", "VK_LAYER_reshade",
    "VK_LAYER_EOS_Overlay",         "VK_LAYER_MANGOHUD_overlay",
};
constexpr const char* kOverlaySwitches[] = {
    "DISABLE_VK_LAYER_VALVE_steam_overlay_1", "DISABLE_VK_LAYER_VALVE_steam_fossilize_1", "DISABLE_VULKAN_OBS_CAPTURE",
    "DISABLE_RTSS_LAYER", "DISABLE_MANGOHUD",
};
bool g_overlays_left_out = false;

void set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);  // (the C library's copy and the process's, which the loader reads)
#else
    setenv(name, value, 1);
#endif
}

bool has_extension(VkPhysicalDevice pd, const char* name) {
    std::vector<VkExtensionProperties> ext;
    if (detail::enumerate(ext, [&](uint32_t* n, VkExtensionProperties* out) { return vkEnumerateDeviceExtensionProperties(pd, nullptr, n, out); }) !=
        VK_SUCCESS)
        return false;  // (an optional extension: done without; a required one is said missing)
    for (const auto& e : ext)
        if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

// Why a device below 1.3 can't be used, for the message: its version, and which of what the
// renderer takes from 1.3 the driver doesn't offer as an extension either.
std::string older_than_1_3(VkPhysicalDevice device, uint32_t version) {
    std::string why = "its driver has Vulkan " + std::to_string(VK_API_VERSION_MAJOR(version)) + "." +
                      std::to_string(VK_API_VERSION_MINOR(version)) + "." + std::to_string(VK_API_VERSION_PATCH(version)) +
                      ", older than 1.3";
    std::string missing;
    for (const char* name : {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                             VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME})
        if (!has_extension(device, name)) missing += (missing.empty() ? "" : ", ") + std::string(name);
    if (!missing.empty()) why += " and without " + missing;
    return why;
}

// What the renderer requires beyond 1.3's mandatory features: each is in
// v3dv's set on a Pi 4. Missing one names it.
struct Requirement {
    const char* name;
    VkBool32 VkPhysicalDeviceVulkan13Features::* f13;
};
constexpr Requirement kRequired13[] = {
    {"dynamicRendering", &VkPhysicalDeviceVulkan13Features::dynamicRendering},
    {"synchronization2", &VkPhysicalDeviceVulkan13Features::synchronization2},
};

}  // namespace

namespace {
std::string g_preferred;
}  // namespace
void Gpu::prefer(const std::string& name) { g_preferred = name; }

bool Gpu::overlay_layer(const std::string& name) {
    for (const char* start : kOverlayLayers) {
        const size_t n = std::strlen(start);
        if (name.size() < n) continue;
        bool same = true;
        for (size_t i = 0; i < n && same; ++i)
            same = std::tolower(static_cast<unsigned char>(name[i])) == std::tolower(static_cast<unsigned char>(start[i]));
        if (same) return true;
    }
    return false;
}

void Gpu::leave_out_overlays() {
    // The loader's filter (1.3.234 and later): each name's start with a star after it, added to what is set already.
    std::string filter;
    if (const char* set = std::getenv("VK_LOADER_LAYERS_DISABLE"); set && *set) filter = set;
    for (const char* start : kOverlayLayers) {
        if (!filter.empty()) filter += ',';
        filter += start;
        filter += '*';
    }
    set_environment("VK_LOADER_LAYERS_DISABLE", filter.c_str());
    for (const char* name : kOverlaySwitches) set_environment(name, "1");
    g_overlays_left_out = true;
}

bool Gpu::overlays_left_out() { return g_overlays_left_out; }

int Gpu::device_score(VkPhysicalDeviceType type, bool preferred) {
    return preferred                                          ? 10
           : type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU   ? 3
           : type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
           : type == VK_PHYSICAL_DEVICE_TYPE_CPU            ? 0  // a software renderer: a few frames a second
                                                            : 1;
}

Gpu Gpu::create(std::span<const char* const> instance_extensions, bool want_swapchain,
                VkSurfaceKHR (*make_surface)(VkInstance, void*), void* surface_arg, VkSurfaceKHR* surface_out) {
#if defined(QILIN_IOS)
    volkInitializeCustom(moltenvk_loader());  // MoltenVK, linked in: nothing to look for
#else
    if (volkInitialize() != VK_SUCCESS)
        die("no Vulkan loader was found: install your GPU's Vulkan 1.3 driver (on macOS, MoltenVK)");
#endif
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3)
        die("the Vulkan loader is older than 1.3: update your GPU driver");

    Gpu g;
    // The layers the loader offers, for the log: another program's implicit layer comes into the game unasked, and one
    // that misbehaves can stop it starting with nothing said.
    {
        uint32_t count = 0;
        vkEnumerateInstanceLayerProperties(&count, nullptr);
        std::vector<VkLayerProperties> offered(count);
        if (count && vkEnumerateInstanceLayerProperties(&count, offered.data()) >= VK_SUCCESS) offered.resize(count);
        else offered.clear();
        for (const VkLayerProperties& l : offered)
            g.layers.push_back(std::string(l.layerName) + " (" + l.description + (overlay_layer(l.layerName) ? "; another program's overlay or recorder" : "") + ")");
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Billy Hatcher and the Giant Egg (BillyHatcher--QilinRecomp)";
    app.apiVersion = VK_API_VERSION_1_3;
    std::vector<const char*> ext(instance_extensions.begin(), instance_extensions.end());
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
#if defined(QILIN_IOS)
    // MoltenVK on its own (linked in, no Vulkan loader): the loader's
    // VK_KHR_portability_enumeration is asked for only if offered (Toy
    // Commander's Simulator check found MoltenVK refusing the instance
    // otherwise), and an extension the window needs but MoltenVK lacks is
    // named rather than a bare VK_ERROR_EXTENSION_NOT_PRESENT.
    {
        std::vector<VkExtensionProperties> offered;
        check(detail::enumerate(offered, [](uint32_t* count, VkExtensionProperties* out) {
                  return vkEnumerateInstanceExtensionProperties(nullptr, count, out);
              }),
              "vkEnumerateInstanceExtensionProperties");
        const auto offers = [&](const char* name) {
            return std::any_of(offered.begin(), offered.end(), [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
        };
        for (const char* name : ext)
            if (!offers(name)) die("Vulkan: MoltenVK has no %s, which the window needs", name);
        if (offers(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            ext.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
    }
#elif defined(__APPLE__)
    // MoltenVK is a portability implementation: through the Vulkan loader it's only listed if
    // asked for. MoltenVK on its own (the macOS download's app, which carries its dylib and no
    // loader) may not offer the loader's extension: asked for only if offered (as Mario Kart:
    // Double Dash!!, Toy Commander and Punch-Out!! QilinRecomp's).
    {
        std::vector<VkExtensionProperties> offered;
        check(detail::enumerate(offered, [](uint32_t* count, VkExtensionProperties* out) {
                  return vkEnumerateInstanceExtensionProperties(nullptr, count, out);
              }),
              "vkEnumerateInstanceExtensionProperties");
        for (const VkExtensionProperties& e : offered)
            if (std::strcmp(e.extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0) {
                ext.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
                ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
            }
    }
#endif
    // What VK_EXT_swapchain_maintenance1 (Gpu::present_fences) needs of the instance, where it's offered.
    // QILIN_NO_PRESENT_FENCES=1 leaves it off (a driver that misbehaves with it).
    bool surface_maintenance = false;
    if (const char* off = std::getenv("QILIN_NO_PRESENT_FENCES"); want_swapchain && !(off && *off && *off != '0')) {
        std::vector<VkExtensionProperties> offered;
        check(detail::enumerate(offered, [](uint32_t* count, VkExtensionProperties* out) {
                  return vkEnumerateInstanceExtensionProperties(nullptr, count, out);
              }),
              "vkEnumerateInstanceExtensionProperties");
        const auto offers = [&](const char* name) {
            return std::any_of(offered.begin(), offered.end(), [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
        };
        surface_maintenance = offers(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) && offers(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
        if (surface_maintenance)
            for (const char* name : {VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME})
                if (std::none_of(ext.begin(), ext.end(), [&](const char* e) { return std::strcmp(e, name) == 0; })) ext.push_back(name);
    }
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(ext.size());
    ici.ppEnabledExtensionNames = ext.data();
    check(vkCreateInstance(&ici, nullptr, &g.instance), "vkCreateInstance");
    volkLoadInstance(g.instance);

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    if (make_surface) {
        surface = make_surface(g.instance, surface_arg);
        if (surface_out) *surface_out = surface;
    }

    // The first device with 1.3, the features, a queue for graphics (and the
    // surface), preferring a discrete GPU, then an integrated one.
    std::vector<VkPhysicalDevice> devices;
    check(detail::enumerate(devices, [&](uint32_t* n, VkPhysicalDevice* out) { return vkEnumeratePhysicalDevices(g.instance, n, out); }),
          "vkEnumeratePhysicalDevices");
    std::string rejected, refusals, preferred_why;  // (why the settings' device can't be used, if it's here)
    // The best device whose driver starts (after Road Rage QilinRecomp's init): with a broken driver for one GPU
    // (often after an update) the game ended though another could draw it. One that wouldn't is left out of the
    // next choice, and the log and the message name it. QILIN_REFUSE_DEVICES=n (tests): the first n opened refuse.
    std::vector<VkPhysicalDevice> refused;
    // Two cards of one name are told apart: the second is "<name> (2)", in the menu and the settings. (A
    // name saved before is the first one's, as it was.)
    std::vector<std::string> names;
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd, &p);
        names.emplace_back(p.deviceName);
    }
    number_display_names(names, "Graphics device");
    const int pretend = [] { const char* e = std::getenv("QILIN_REFUSE_DEVICES"); return e ? std::atoi(e) : 0; }();
    const Gpu instance_only = g;
    bool faults = false;  // the device made tells why it was lost
    for (;;) {
        g = instance_only;
        rejected = refusals;
        int best_score = -1;
        for (size_t device = 0; device < devices.size(); ++device) {
            const VkPhysicalDevice pd = devices[device];
            const std::string& name = names[device];
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(pd, &p);
            auto reject = [&](const char* why) {
                rejected += "\n  " + name + ": " + why;
                if (!g_preferred.empty() && g_preferred == name) preferred_why = why;
            };
            if (std::find(refused.begin(), refused.end(), pd) != refused.end()) continue;  // (named when it refused)
            if (p.apiVersion < VK_API_VERSION_1_3) {
                reject(older_than_1_3(pd, p.apiVersion).c_str());
                continue;
            }
            VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
            vkGetPhysicalDeviceFeatures2(pd, &f2);
            const Requirement* missing = nullptr;
            for (const auto& r : kRequired13)
                if (!(f13.*r.f13)) missing = &r;
            if (missing) {
                reject((std::string("no ") + missing->name).c_str());
                continue;
            }
            if (want_swapchain && !has_extension(pd, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
                reject("no swapchain");
                continue;
            }
            uint32_t qn = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
            std::vector<VkQueueFamilyProperties> qs(qn);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qs.data());
            // One that computes too, if any of those that draw and present does (FSR 3 and frame
            // generation run there): a driver may list one that only draws before it.
            int family = -1;
            for (uint32_t k = 0; k < 2 * qn && family < 0; ++k) {
                const uint32_t i = k % qn;
                const VkQueueFlags wanted = VK_QUEUE_GRAPHICS_BIT | (k < qn ? VkQueueFlags{VK_QUEUE_COMPUTE_BIT} : VkQueueFlags{0});
                if ((qs[i].queueFlags & wanted) != wanted) continue;
                VkBool32 present = VK_TRUE;
                // (A failed question leaves the answer unknown: taken as "presents" from its first value,
                // a device that couldn't show the window was chosen, and the game stopped at its
                // swapchain instead of using the GPU that can.)
                if (surface && vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &present) != VK_SUCCESS) present = VK_FALSE;
                if (present) family = static_cast<int>(i);
            }
            if (family < 0) {
                reject("no queue that draws and presents");
                continue;
            }
            g.usable.push_back(name);
            const int score = device_score(p.deviceType, !g_preferred.empty() && g_preferred == name);
            if (score > best_score) {
                best_score = score;
                g.physical = pd;
                g.family = static_cast<uint32_t>(family);
                g.properties = p;
                g.name = name;
            }
        }
        if (!g.physical)
            die("no GPU here has what the renderer needs (Vulkan 1.3 with dynamic rendering and synchronization2)%s",
                rejected.empty() ? ": no Vulkan devices at all" : rejected.c_str());
        g.software = g.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        {
            // The driver as its maker numbers it ("NVIDIA 566.36"), the Vulkan it gives, and the loader's.
            VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp};
            vkGetPhysicalDeviceProperties2(g.physical, &p2);
            const uint32_t api = g.properties.apiVersion, loader = volkGetInstanceVersion(), v = g.properties.driverVersion;
            // The names are the driver's own (up to 256 bytes each): no fixed buffer to cut them short.
            std::string text = dp.driverName[0] ? std::string(dp.driverName) : std::string("a driver");
            if (dp.driverInfo[0]) text += std::string(" ") + dp.driverInfo;
            char numbers[128];
            std::snprintf(numbers, sizeof numbers, " (driver version %#x), Vulkan %u.%u.%u, loader %u.%u.%u", v, VK_API_VERSION_MAJOR(api),
                          VK_API_VERSION_MINOR(api), VK_API_VERSION_PATCH(api), VK_API_VERSION_MAJOR(loader), VK_API_VERSION_MINOR(loader),
                          VK_API_VERSION_PATCH(loader));
            g.driver = text + numbers;
        }
        // A device that is here but can't draw the game (too old a driver, a missing feature) is named
        // with why: it was said not to be here, and the player looked for a missing GPU.
        if (!g_preferred.empty() && g.name != g_preferred) {
            g.preferred_why = !preferred_why.empty() ? preferred_why : std::string("it isn't here");
            if (!preferred_why.empty())
                std::fprintf(stderr, "billy: the settings' graphics device \"%s\" can't draw the game (%s): using %s\n", g_preferred.c_str(),
                             preferred_why.c_str(), g.name.c_str());
            else
                std::fprintf(stderr, "billy: the settings' graphics device \"%s\" isn't here: using %s\n", g_preferred.c_str(), g.name.c_str());
        }
        vkGetPhysicalDeviceMemoryProperties(g.physical, &g.memory);

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = g.family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        // What `discard` becomes in shaders built for Vulkan 1.3. Every 1.3 device has it, but it has to
        // be asked for.
        f13.shaderTerminateInvocation = VK_TRUE;
        for (const auto& r : kRequired13) f13.*r.f13 = VK_TRUE;
        // The shaders' discard is SPIR-V's demote to a helper invocation (glslang's for Vulkan 1.3): a
        // feature every 1.3 device has, but one to enable (VUID-VkShaderModuleCreateInfo-pCode-08740).
        {
            VkPhysicalDeviceVulkan13Features has13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &has13};
            vkGetPhysicalDeviceFeatures2(g.physical, &q);
            f13.shaderDemoteToHelperInvocation = has13.shaderDemoteToHelperInvocation;
        }
        // Timeline semaphores (every 1.2 device has them): the renderer's copies the CPU reads.
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
        f12.timelineSemaphore = VK_TRUE;
        // Optional features: on where the device has them.
        VkPhysicalDeviceFeatures have{};
        vkGetPhysicalDeviceFeatures(g.physical, &have);
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
        f2.features.dualSrcBlend = have.dualSrcBlend;
        g.dual_src_blend = have.dualSrcBlend;
        f2.features.logicOp = have.logicOp;
        f2.features.wideLines = have.wideLines;
        f2.features.largePoints = have.largePoints;
        f2.features.depthClamp = have.depthClamp;
        f2.features.samplerAnisotropy = have.samplerAnisotropy;
        // FSR 3's compute passes (the renderer's), where the device has them.
        f2.features.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
        f2.features.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
        f2.features.shaderStorageImageExtendedFormats = have.shaderStorageImageExtendedFormats;
        g.storage_without_format = have.shaderStorageImageReadWithoutFormat && have.shaderStorageImageWriteWithoutFormat;
        if (have.samplerAnisotropy) g.max_anisotropy = g.properties.limits.maxSamplerAnisotropy;
        g.logic_op = have.logicOp;
        g.wide_lines = have.wideLines;
        g.large_points = have.largePoints;
        g.depth_clamp = have.depthClamp;
        if (g.wide_lines) g.max_line_width = g.properties.limits.lineWidthRange[1];
        if (g.large_points) g.max_point_size = g.properties.limits.pointSizeRange[1];
        std::vector<const char*> dext;
        if (want_swapchain) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        // Optional: waiting for a frame to reach the screen (see Gpu::present_wait).
        // QILIN_NO_PRESENT_WAIT=1 leaves it off (a driver that misbehaves with it).
        // Optional: blend state set per draw (see Gpu::dynamic_blend).
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT feds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
        VkPhysicalDeviceExtendedDynamicState2FeaturesEXT feds2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
        {
            const char* off = std::getenv("QILIN_NO_DYNAMIC_BLEND");
            if (!(off && *off && *off != '0') && has_extension(g.physical, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
                const bool has2 = has_extension(g.physical, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
                feds3.pNext = has2 ? &feds2 : nullptr;
                VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &feds3};
                vkGetPhysicalDeviceFeatures2(g.physical, &q);
                if (feds3.extendedDynamicState3ColorBlendEnable && feds3.extendedDynamicState3ColorBlendEquation &&
                    feds3.extendedDynamicState3ColorWriteMask) {
                    g.dynamic_blend = true;
                    g.dynamic_logic = g.logic_op && has2 && feds2.extendedDynamicState2LogicOp && feds3.extendedDynamicState3LogicOpEnable;
                    // Enable only what's used.
                    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT on3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
                    on3.extendedDynamicState3ColorBlendEnable = on3.extendedDynamicState3ColorBlendEquation =
                        on3.extendedDynamicState3ColorWriteMask = VK_TRUE;
                    on3.extendedDynamicState3LogicOpEnable = g.dynamic_logic;
                    feds3 = on3;
                    dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
                    if (g.dynamic_logic) {
                        VkPhysicalDeviceExtendedDynamicState2FeaturesEXT on2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
                        on2.extendedDynamicState2LogicOp = VK_TRUE;
                        feds2 = on2;
                        feds2.pNext = f13.pNext;
                        feds3.pNext = &feds2;
                        dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
                    } else {
                        feds3.pNext = f13.pNext;
                    }
                    f13.pNext = &feds3;
                }
            }
        }
        VkPhysicalDevicePresentIdFeaturesKHR fid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
        VkPhysicalDevicePresentWaitFeaturesKHR fwait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
        {
            const char* off = std::getenv("QILIN_NO_PRESENT_WAIT");
            if (want_swapchain && !(off && *off && *off != '0') && has_extension(g.physical, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
                has_extension(g.physical, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
                fid.pNext = &fwait;
                VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fid};
                vkGetPhysicalDeviceFeatures2(g.physical, &q);
                if (fid.presentId && fwait.presentWait) {
                    g.present_wait = true;
                    dext.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
                    dext.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
                    fwait.pNext = f13.pNext;
                    f13.pNext = &fid;  // into the device's feature chain
                }
            }
        }
        // Optional: a fence for each present (see Gpu::present_fences).
        VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT fsm1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
        if (surface_maintenance && has_extension(g.physical, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fsm1};
            vkGetPhysicalDeviceFeatures2(g.physical, &q);
            if (fsm1.swapchainMaintenance1) {
                g.present_fences = true;
                dext.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
                fsm1.pNext = f13.pNext;
                f13.pNext = &fsm1;
            }
        }
        // Optional: the driver's reason for a lost device, for the log (device_fault.hpp).
        VkPhysicalDeviceFaultFeaturesEXT ffault;
        const bool tells_faults = has_extension(g.physical, VK_EXT_DEVICE_FAULT_EXTENSION_NAME) && device_fault::offered(g.physical, ffault);
        if (tells_faults) {
            dext.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
            ffault.pNext = f13.pNext;
            f13.pNext = &ffault;
        }
#if defined(__APPLE__)
        // (Its structure type's name is only there with every beta extension on, which changes volk's tables.)
        VkPhysicalDevicePortabilitySubsetFeaturesKHR fsubset{static_cast<VkStructureType>(1000163000)};
        if (has_extension(g.physical, "VK_KHR_portability_subset")) {
            dext.push_back("VK_KHR_portability_subset");
            // What Metal has of it, all asked for: a feature left out counts as missing.
            VkPhysicalDeviceFeatures2 subset{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fsubset};
            vkGetPhysicalDeviceFeatures2(g.physical, &subset);
            g.sampler_lod_bias = fsubset.samplerMipLodBias == VK_TRUE;
            fsubset.pNext = f13.pNext;
            f13.pNext = &fsubset;
        }
#endif
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(dext.size());
        dci.ppEnabledExtensionNames = dext.data();
        const VkResult made = int(refused.size()) < pretend ? VK_ERROR_INITIALIZATION_FAILED : vkCreateDevice(g.physical, &dci, nullptr, &g.device);
        if (made == VK_SUCCESS) {
            faults = tells_faults;
            break;
        }
        // (Memory short or anything else: the same words, by name, for whichever is the last.)
        std::fprintf(stderr, "billy: %s can't be used: vkCreateDevice failed with %s\n", g.name.c_str(), result_name(made));
        refusals += "\n  " + g.name + ": its driver didn't start (" + result_name(made) + "): update or reinstall it";
        if (g.name == g_preferred) preferred_why = std::string("its driver didn't start: ") + result_name(made);
        refused.push_back(g.physical);
    }
    volkLoadDevice(g.device);
    if (faults) device_fault::watch(g.device);
    vkGetDeviceQueue(g.device, g.family, 0, &g.queue);
    return g;
}

// An instance done with. It stays until the next one is: NVIDIA's driver is unloaded with the last instance,
// also while a thread of its own is still busy with a device just ended, and the game crashed there.
static void let_go_of_instance(VkInstance instance) {
    static std::mutex lock;
    static VkInstance kept = VK_NULL_HANDLE;
    const std::lock_guard l(lock);
    if (const VkInstance before = std::exchange(kept, instance)) vkDestroyInstance(before, nullptr);
}

bool Gpu::offered([[maybe_unused]] bool software) {
    static int refused = [] {
        const char* n = std::getenv("QILIN_TEST_NO_CARD");
        return n ? std::atoi(n) : 0;
    }();
    if (refused > 0) return --refused, false;
#if defined(QILIN_IOS)
    return true;  // (linked in)
#else
    if (volkInitialize() != VK_SUCCESS) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
#if defined(__APPLE__)
    const char* const portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    std::vector<VkExtensionProperties> known;
    (void)detail::enumerate(known, [](uint32_t* count, VkExtensionProperties* entries) {
        return vkEnumerateInstanceExtensionProperties(nullptr, count, entries);
    });
    if (std::any_of(known.begin(), known.end(), [&](const auto& e) { return std::strcmp(e.extensionName, portability) == 0; })) {
        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        ici.enabledExtensionCount = 1;
        ici.ppEnabledExtensionNames = &portability;
    }
#endif
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
    volkLoadInstance(instance);
    bool found = false;
    std::vector<VkPhysicalDevice> cards;
    if (detail::enumerate(cards, [&](uint32_t* count, VkPhysicalDevice* entries) {
            return vkEnumeratePhysicalDevices(instance, count, entries);
        }) == VK_SUCCESS)
        for (const VkPhysicalDevice card : cards) {
            VkPhysicalDeviceProperties about;
            vkGetPhysicalDeviceProperties(card, &about);
            if (found || about.apiVersion < VK_API_VERSION_1_3 || (about.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && !software)) continue;
            // (A card may be listed before its driver takes work: a device is made on it to see.)
            const float priority = 1.0f;
            VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queue_info.queueCount = 1;
            queue_info.pQueuePriorities = &priority;
            VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            device_info.queueCreateInfoCount = 1;
            device_info.pQueueCreateInfos = &queue_info;
            VkDevice made = VK_NULL_HANDLE;
            if (vkCreateDevice(card, &device_info, nullptr, &made) != VK_SUCCESS) continue;
            found = true;
            if (const auto end = reinterpret_cast<PFN_vkDestroyDevice>(vkGetDeviceProcAddr(made, "vkDestroyDevice"))) end(made, nullptr);
        }
    let_go_of_instance(instance);
    return found;
#endif
}

void Gpu::destroy() {
    device_fault::forget(device);
    if (device) vkDestroyDevice(device, nullptr);
    if (instance) let_go_of_instance(instance);
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
}

uint32_t Gpu::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) return i;
    die("Vulkan: no memory type with properties %#x", static_cast<unsigned>(want));
}

bool Gpu::pipeline_cache_fits(const void* data, size_t size) const {
    // VkPipelineCacheHeaderVersionOne: its length and version, then the device and driver that made it.
    struct {
        uint32_t length, version, vendor, device;
        uint8_t uuid[VK_UUID_SIZE];
    } h;
    static_assert(sizeof h == 32);
    if (!data || size < sizeof h) return false;
    std::memcpy(&h, data, sizeof h);
    return h.length >= sizeof h && h.length <= size && h.version == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           h.vendor == properties.vendorID && h.device == properties.deviceID &&
           std::memcmp(h.uuid, properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

Buffer Buffer::host_visible(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer b;
    b.size = size;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    check(vkCreateBuffer(gpu.device, &bci, nullptr, &b.buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(gpu.device, b.buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    // What the GPU writes for the CPU to read (TRANSFER_DST: the copies the game reads back, the
    // picture for a capture or a test) in cached memory where the device has it coherent too: reading
    // the write-combined kind the first visible type mostly is goes a word at a time past the CPU's
    // caches, many times slower (a 1080p picture's 8 MB, or each frame's copies). Writes are as fast.
    constexpr VkMemoryPropertyFlags kVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mai.memoryTypeIndex = UINT32_MAX;
    if (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT)
        for (uint32_t i = 0; i < gpu.memory.memoryTypeCount && mai.memoryTypeIndex == UINT32_MAX; ++i)
            if ((req.memoryTypeBits & (1u << i)) &&
                (gpu.memory.memoryTypes[i].propertyFlags & (kVisible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) == (kVisible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
                mai.memoryTypeIndex = i;
    if (mai.memoryTypeIndex == UINT32_MAX) mai.memoryTypeIndex = gpu.memory_type(req.memoryTypeBits, kVisible);
    check(vkAllocateMemory(gpu.device, &mai, nullptr, &b.memory), "vkAllocateMemory");
    check(vkBindBufferMemory(gpu.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
    check(vkMapMemory(gpu.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
    return b;
}

void Buffer::destroy(const Gpu& gpu) {
    if (buffer) vkDestroyBuffer(gpu.device, buffer, nullptr);
    if (memory) vkFreeMemory(gpu.device, memory, nullptr);
    *this = {};
}

std::atomic<int> g_refuse_images{0};
std::atomic<uint32_t> g_refuse_from{0};

bool is_depth(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D16_UNORM ||
           f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

bool ImageMemory::take(const Gpu& gpu, const VkMemoryRequirements& req, uint32_t type, VkDeviceMemory& memory, VkDeviceSize& at) {
    if (req.size > kLargest) return false;
    std::lock_guard l(lock_);
    const auto fit = [&](Block& b) {  // the first gap it fits in
        VkDeviceSize from = 0;
        for (size_t i = 0; i <= b.used.size(); ++i) {
            const VkDeviceSize start = (from + req.alignment - 1) / req.alignment * req.alignment;
            if (start + req.size <= (i < b.used.size() ? b.used[i].at : kBlock)) {
                b.used.insert(b.used.begin() + std::ptrdiff_t(i), Place{start, req.size});
                memory = b.memory, at = start;
                return true;
            }
            if (i < b.used.size()) from = b.used[i].at + b.used[i].size;
        }
        return false;
    };
    for (Block& b : blocks_)
        if (b.type == type && fit(b)) return true;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = kBlock;
    mai.memoryTypeIndex = type;
    Block made{};
    made.type = type;
    if (vkAllocateMemory(gpu.device, &mai, nullptr, &made.memory) != VK_SUCCESS) return false;
    blocks_.push_back(std::move(made));
    return fit(blocks_.back());
}

void ImageMemory::give(const Gpu& gpu, VkDeviceMemory memory, VkDeviceSize at) {
    std::lock_guard l(lock_);
    const auto b = std::find_if(blocks_.begin(), blocks_.end(), [&](const Block& x) { return x.memory == memory; });
    if (b == blocks_.end()) return;
    std::erase_if(b->used, [&](const Place& p) { return p.at == at; });
    if (!b->used.empty()) return;
    // An empty block goes back to the driver, unless it is the only empty one: the next scene's.
    const auto empty = std::count_if(blocks_.begin(), blocks_.end(), [](const Block& x) { return x.used.empty(); });
    if (empty < 2) return;
    vkFreeMemory(gpu.device, b->memory, nullptr);
    blocks_.erase(b);
}

void ImageMemory::destroy(const Gpu& gpu) {
    for (const Block& b : blocks_) vkFreeMemory(gpu.device, b.memory, nullptr);
    blocks_.clear();
}

Image Image::create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t levels,
                    VkSampleCountFlagBits samples, ImageMemory* pool) {
    VkResult why = VK_SUCCESS;
    Image im;
    if (!try_create(im, gpu, width, height, format, usage, levels, samples, pool, &why)) check(why, "vkAllocateMemory");
    return im;
}

bool Image::try_create(Image& im, const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t levels,
                        VkSampleCountFlagBits samples, ImageMemory* pool, VkResult* why) {
    const auto short_of = [](VkResult r) { return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY; };
    im = {};
    const auto none = [&](VkResult r) {
        im.destroy(gpu);
        if (why) *why = r;
        return false;
    };
    if (g_refuse_images.load(std::memory_order_relaxed) > 0 && uint64_t{width} * height >= g_refuse_from.load(std::memory_order_relaxed)) {
        g_refuse_images.fetch_sub(1, std::memory_order_relaxed);
        return none(VK_ERROR_OUT_OF_DEVICE_MEMORY);
    }
    im.format = format;
    im.width = width;
    im.height = height;
    im.levels = levels;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {width, height, 1};
    ici.mipLevels = levels;
    ici.arrayLayers = 1;
    ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (const VkResult r = vkCreateImage(gpu.device, &ici, nullptr, &im.image); r != VK_SUCCESS) {
        im.image = VK_NULL_HANDLE;
        if (short_of(r)) return none(r);
        check(r, "vkCreateImage");
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(gpu.device, im.image, &req);
    const uint32_t type = gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    // (One drawn into never shares: with NVIDIA's 581.80 on a GTX 1080 Ti, one bound into a block already in
    // use, just after buffers were allocated, lost all that was drawn into it for as long as it lived. An
    // uploaded one doesn't. An allocation costs about 0.75 ms more, once an image: they are kept and used again.)
    if (pool && !(usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && pool->take(gpu, req, type, im.memory, im.pool_at)) {
        im.pool = pool;
    } else {
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;
        const VkResult r = vkAllocateMemory(gpu.device, &mai, nullptr, &im.memory);
        if (r != VK_SUCCESS) {
            im.memory = VK_NULL_HANDLE;
            if (short_of(r)) return none(r);
            check(r, "vkAllocateMemory");
        }
    }
    check(vkBindImageMemory(gpu.device, im.image, im.memory, im.pool_at), "vkBindImageMemory");
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = im.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {is_depth(format) ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, levels, 0, 1};
    check(vkCreateImageView(gpu.device, &vci, nullptr, &im.view), "vkCreateImageView");
    if (why) *why = VK_SUCCESS;
    return true;
}

void Image::destroy(const Gpu& gpu) {
    if (view) vkDestroyImageView(gpu.device, view, nullptr);
    if (image) vkDestroyImage(gpu.device, image, nullptr);
    if (pool) pool->give(gpu, memory, pool_at);
    else if (memory) vkFreeMemory(gpu.device, memory, nullptr);
    *this = {};
}

void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

}  // namespace qilin::host
