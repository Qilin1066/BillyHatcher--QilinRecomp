// The renderer end to end, without the game: GX register writes as a game
// makes them go through the real recorder (billy/src/recorder.cpp) and
// renderer (renderer.cpp) on a Vulkan device, and the frame copied to the
// external frame buffer is read back and checked pixel by pixel.
//
// Covers what the game's boot screens don't reach: logic ops (with the GPU's
// own and with the blending approximation), line widths and point sizes (and
// their one-pixel fallbacks), Z textures (late and early Z), EFB copies of
// depth, and the RG8/GB8 copy formats; and, case by case, the arithmetic of the
// GX shaders (lights, texture coordinates, the TEV, fog, copies). Exit 77 (skipped) without a Vulkan 1.3
// device.
#include <algorithm>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_MSC_VER) && defined(_M_X64)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#undef near  // (windows.h's, which the checks below use as a name)
#undef far
#endif

#include "gpu.hpp"
#include "gx.hpp"
#include "hud.hpp"
#include "hw.hpp"
#include "kept_geometry.hpp"
#include "os.hpp"
#include "recorder.hpp"
#include "renderer.hpp"
#include "texture.hpp"
#include "pack_names.hpp"
#include "video.hpp"
#include "fsr3/fsr3_inputs.hpp"
#include "shaders.inc"
#include "qilin/host/display.hpp"
#include "qilin/host/image.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/rt/memory_fault.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/system.hpp"
#include "builds.hpp"

namespace rt = qilin::rt;
namespace host = qilin::host;
namespace gx = billy::gx;

// The command decoder (gpu.cpp) is linked in whole, for the scenarios that go
// through it; what it asks of the OS and the hardware layer isn't there. Its
// registers are never mapped here and its GPU thread never started, so these
// only have to exist; the draw-done and token events it queues go nowhere.
namespace billy {
uint64_t g_time = 0;                 // (--pe moves the clock on)
std::vector<uint32_t> g_raised;      // the interrupts raised, in order (--pe)
std::function<void()> g_poll_pe;     // gpu.cpp's timer source (--pe)
uint64_t time_base() { return g_time; }
void wake_idle() {}
void raise_interrupt(uint32_t n) { g_raised.push_back(n); }
void add_timer_source(std::function<void()> poll, std::function<uint64_t()>, bool) { g_poll_pe = std::move(poll); }
void set_between_polls(void (*)()) {}
void on_wpar_write(void (*)()) {}
std::vector<MmioRange> g_mapped;  // (--mtxtag writes the FIFO's registers through these)
void map_mmio(const MmioRange& range) { g_mapped.push_back(range); }
uint32_t frame_count() { return 0; }
}  // namespace billy

namespace {

int g_failures = 0;
// BILLY_MSAA=n: the renderers here multisample (Renderer::set_msaa), as the setting would.
unsigned env_msaa() {
    const char* e = std::getenv("BILLY_MSAA");
    return e ? unsigned(std::clamp(std::atoi(e), 1, 8)) : 1u;
}

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout);  // (kept if a later scenario stops the program)
    if (!ok) ++g_failures;
}

uint32_t f2u(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

constexpr uint32_t kXfb = 0x00500000u, kTexI8 = 0x00300000u, kCopyTex = 0x00400000u, kScratch = 0x00600000u;

// GX's registers, as gpu.cpp keeps them, and the writes it makes.
struct Gx {
    uint32_t cp[256] = {}, xf[0x1058] = {}, bp[256] = {};
    // Where clears copy to. The recorder's copies are global, so a second
    // renderer in the same run uses its own address (a texture one renderer
    // made, the other never did).
    uint32_t scratch = kScratch;
    // What GXInit leaves: the copy filter's default weights, 21/22/21 on the
    // line itself (64: unchanged), none on the lines above and below.
    Gx() { bp[0x53] = 0x595000, bp[0x54] = 0x15; }
    gx::Registers regs() const { return {cp, xf, bp}; }
    void BP(uint32_t reg, uint32_t v) {
        bp[reg] = v;
        gx::bp_written(reg, v, true);
    }
    void XF(uint32_t a, uint32_t v) {
        xf[a] = v;
        gx::state_changed();
    }
    void XFf(uint32_t a, float v) { XF(a, f2u(v)); }
    void CP(uint32_t reg, uint32_t v) {
        cp[reg] = v;
        gx::state_changed();
    }

    // What a 2D game sets up: a 640x528 viewport and scissor, an orthographic
    // projection with z in [-1, 0], one colour channel from the vertices, one
    // TEV stage passing the rasterised colour, depth test LEQUAL with updates.
    void setup() {
        BP(0x00, (1u << 4));                                    // genmode: 1 colour channel, 1 TEV stage, no culling
        BP(0x20, 342u | (342u << 12));                           // scissor top-left (+342)
        BP(0x21, (342u + 527u) | ((342u + 639u) << 12));         // scissor bottom-right
        BP(0x59, (342u >> 1) | ((342u >> 1) << 10));             // scissor offset
        XFf(0x101A, 320.0f), XFf(0x101B, -264.0f), XFf(0x101C, 16777215.0f);  // viewport: half sizes, z range
        XFf(0x101D, 342.0f + 320.0f), XFf(0x101E, 342.0f + 264.0f), XFf(0x101F, 16777215.0f);  // origin, far
        // Ortho over (0,0)-(640,528), near 0 and far 1 (GX's C_MTXOrtho).
        XFf(0x1020, 2.0f / 640.0f), XFf(0x1021, -1.0f), XFf(0x1022, 2.0f / -528.0f), XFf(0x1023, 1.0f);
        XFf(0x1024, -1.0f), XFf(0x1025, -1.0f), XF(0x1026, 1);
        for (uint32_t row = 0; row < 3; ++row) XFf(row * 4 + row, 1.0f);  // position matrix 0: identity
        for (uint32_t row = 0; row < 3; ++row) XFf((30 + row) * 4 + row, 1.0f);  // texture matrix 30: identity
        CP(0x30, 30u << 6);                                      // matrix indices: position 0, texture 0 -> 30
        XF(0x1009, 1), XF(0x100E, 1), XF(0x1010, 1);             // 1 colour channel, material from the vertex
        XF(0x103F, 0);                                           // no texgens
        BP(0x28, 0);                                             // stage 0: no texture, colour channel 0
        color_from(10, 5);                                       // rasterised colour and alpha
        for (uint32_t s = 0; s < 4; ++s) BP(0xF6 + 2 * s, 0 | (1u << 2)), BP(0xF7 + 2 * s, 2 | (3u << 2));  // identity swaps
        BP(0xF3, (7u << 16) | (7u << 19));                       // alpha test: always
        BP(0x40, 1u | (3u << 1) | (1u << 4));                    // Z: on, LEQUAL, updates
        BP(0x41, 1u << 3);                                       // colour updates, no blending
        BP(0x43, 0);                                             // RGB8_Z24, Z after texturing
        // Vertex format 0: position xyz f32, colour RGBA8, both direct.
        CP(0x50, (1u << 9) | (1u << 13));
        CP(0x60, 0);
        CP(0x70, 1u | (4u << 1) | (5u << 14));
        clear();
    }
    // TEV stage 0's colour and alpha outputs: input d (colour 10 rasc, 8 texc; alpha 5 rasa, 4 texa).
    void color_from(uint32_t c, uint32_t a) {
        BP(0xC0, c | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        BP(0xC1, (a << 4) | (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19));
    }
    // Texture map 0 sampled by stage 0 from texgen 0 (texture coordinate 0).
    void texture(uint32_t address, uint32_t w, uint32_t h, uint32_t format) {
        BP(0x80, 0), BP(0x84, 0);                                // clamp, nearest, no mips
        BP(0x88, (w - 1) | ((h - 1) << 10) | (format << 20));
        BP(0x94, address >> 5);
        BP(0x30, w - 1), BP(0x31, h - 1);                        // texture coordinate scale
        XF(0x103F, 1);
        XF(0x1040, 5u << 7);                                     // texgen 0: from texture coordinate 0, ST
        BP(0x28, 1u << 6);                                       // stage 0: texture map 0, coordinate 0, colour 0
        CP(0x50, (1u << 9) | (1u << 13));
        CP(0x60, 1u);                                            // texture coordinate 0 direct
        CP(0x70, 1u | (4u << 1) | (5u << 14) | (1u << 21) | (4u << 22));  // + tc0: s,t f32
    }
    void no_texture() {
        XF(0x103F, 0);
        BP(0x28, 0);
        CP(0x60, 0);
        CP(0x70, 1u | (4u << 1) | (5u << 14));
    }
    // A clear of the whole EFB (black, far), by a copy as games make them.
    void clear() {
        BP(0x4F, 0), BP(0x50, 0), BP(0x51, 0xFFFFFF);
        BP(0x49, 0), BP(0x4A, 639u | (527u << 10));
        BP(0x4B, scratch >> 5);
        const uint32_t cmd = (1u << 11) | (3u << 3);             // clear, RGBA8 texture copy
        BP(0x52, cmd);
        gx::record_copy(regs(), cmd);
    }
};

struct V {
    float x, y, z;
    uint8_t r, g, b, a;
    float s = 0, t = 0;
};
void put_be32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 3; i >= 0; --i) out.push_back(uint8_t(v >> (8 * i)));
}
void draw(Gx& g, uint8_t opcode, std::initializer_list<V> vs, bool tex = false) {
    std::vector<uint8_t> data;
    for (const V& v : vs) {
        put_be32(data, f2u(v.x)), put_be32(data, f2u(v.y)), put_be32(data, f2u(v.z));
        data.insert(data.end(), {v.r, v.g, v.b, v.a});
        if (tex) put_be32(data, f2u(v.s)), put_be32(data, f2u(v.t));
    }
    gx::record_primitive(g.regs(), opcode, data.data(), uint32_t(vs.size()));
}
void quad(Gx& g, float x0, float y0, float x1, float y1, float z, uint8_t r, uint8_t gr, uint8_t b, bool tex = false) {
    draw(g, 0x80, {{x0, y0, z, r, gr, b, 255, 0, 0}, {x1, y0, z, r, gr, b, 255, 1, 0}, {x1, y1, z, r, gr, b, 255, 1, 1},
                   {x0, y1, z, r, gr, b, 255, 0, 1}},
         tex);
}

// The Vulkan side: render each frame the recorder hands over, read the XFB back.
struct Target {
    host::Gpu& gpu;
    billy::Renderer renderer;
    Target(host::Gpu& g, unsigned scale = 1) : gpu(g), renderer(g, scale, 1, env_msaa()) {}

    std::vector<uint8_t> finish(Gx& g, bool clear_after = true) {
        g.BP(0x49, 0), g.BP(0x4A, 639u | (527u << 10));
        g.BP(0x4B, kXfb >> 5), g.BP(0x4D, 640 / 16), g.BP(0x4E, 256);
        const uint32_t cmd = 1u << 14;
        g.BP(0x52, cmd);
        gx::record_copy(g.regs(), cmd);  // ends the frame
        auto px = shown();
        if (clear_after) g.clear();  // the next scenario starts black and far
        return px;
    }
    size_t last_draws = 0;  // the draws of the frame shown() drew last
    // The frames recorded are drawn, and the frame buffer read back.
    // `hold`: the renderer keeps the frame, for pictures between it and the one before.
    std::vector<uint8_t> shown(bool hold = false) {
        while (auto f = gx::next_frame(0)) {
            last_draws = f->draws.size();
            if (hold) {
                renderer.render_held(std::move(f));
            } else {
                renderer.render(*f);
                gx::recycle_frame(std::move(f));
            }
        }
        return read(renderer.xfb(kXfb));
    }
    // The picture between the two frames held, at `phase`; empty if the renderer gives none.
    std::vector<uint8_t> between(float phase) {
        const host::Image* x = renderer.render_between(phase);
        return x ? read(x) : std::vector<uint8_t>{};
    }
    std::vector<uint8_t> read(const host::Image* x) { return read_image(gpu, x); }
    static std::vector<uint8_t> read_image(host::Gpu& gpu, const host::Image* x) {
        vkDeviceWaitIdle(gpu.device);
        if (!x) rt::fatal(nullptr, "render_test: no XFB image");
        const VkImage image = x->image;
        const uint32_t w = x->width, h = x->height;
        host::Buffer buf = host::Buffer::host_visible(gpu, VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = gpu.family;
        VkCommandPool pool;
        vkCreateCommandPool(gpu.device, &pci, nullptr, &pool);
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer cmdbuf;
        vkAllocateCommandBuffers(gpu.device, &cai, &cmdbuf);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmdbuf, &bi);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {w, h, 1};
        vkCmdCopyImageToBuffer(cmdbuf, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf.buffer, 1, &r);
        vkEndCommandBuffer(cmdbuf);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmdbuf;
        vkQueueSubmit(gpu.queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(gpu.queue);
        std::vector<uint8_t> px(static_cast<const uint8_t*>(buf.mapped), static_cast<const uint8_t*>(buf.mapped) + size_t(w) * h * 4);
        vkDestroyCommandPool(gpu.device, pool, nullptr);
        buf.destroy(gpu);
        return px;
    }
};

const uint8_t* at(const std::vector<uint8_t>& px, int x, int y) { return &px[size_t(y * 640 + x) * 4]; }
std::string rgb(const uint8_t* p) {
    char s[32];
    std::snprintf(s, sizeof s, "%u,%u,%u", p[0], p[1], p[2]);
    return s;
}
bool near(const uint8_t* p, int r, int g, int b, int tolerance = 2) {
    return std::abs(p[0] - r) <= tolerance && std::abs(p[1] - g) <= tolerance && std::abs(p[2] - b) <= tolerance;
}
// How many pixels in a window are lit.
int lit(const std::vector<uint8_t>& px, int x0, int y0, int x1, int y1) {
    int n = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) n += at(px, x, y)[0] > 128;
    return n;
}
// The light in a window, in whole pixels' worth of white (the red channel).
double light(const std::vector<uint8_t>& px, int x0, int y0, int x1, int y1) {
    double sum = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) sum += at(px, x, y)[0] / 255.0;
    return sum;
}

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

// ---- the scenarios

// Multisampling (Renderer::set_msaa): 4x mixes the pixels along a diagonal edge, which 1x never
// does, and along an alpha test's edge; a quad on pixel edges is the same either way. A change
// carries the EFB's picture over, both ways (from the samples, into the samples).
void multisampling(Target& t, Gx& g) {
    const unsigned before = t.renderer.msaa();
    t.renderer.set_msaa(4);
    const unsigned four = t.renderer.msaa();
    check(four == std::min(4u, t.renderer.max_msaa()) && four <= 4, "multisampling: 4x, or the device's most below it (" + std::to_string(four) + ")");
    const auto drawn = [&](unsigned n, int& mixed) {
        t.renderer.set_msaa(n);
        quad(g, 100, 100, 300, 300, -0.5f, 255, 255, 255);  // (on pixel edges)
        draw(g, 0x90, {{400, 100, -0.5f, 255, 255, 255, 255}, {600, 300, -0.5f, 255, 255, 255, 255}, {400, 300, -0.5f, 255, 255, 255, 255}});
        const auto px = t.finish(g);
        mixed = 0;
        for (int y = 90; y < 310; ++y)
            for (int x = 390; x < 610; ++x) mixed += at(px, x, y)[0] > 0 && at(px, x, y)[0] < 255;
        return px;
    };
    int mixed1 = 0, mixed4 = 0;
    const auto one = drawn(1, mixed1), more = drawn(4, mixed4);
    bool same = true;
    for (int y = 90; y < 310; ++y)
        for (int x = 90; x < 310; ++x) same = same && std::memcmp(at(one, x, y), at(more, x, y), 3) == 0;
    check(mixed1 == 0, "multisampling off: no pixel between the colours on a diagonal edge (" + std::to_string(mixed1) + ")");
    if (four > 1) {
        check(mixed4 >= 150 && mixed4 <= 260, "multisampling: a 200-pixel diagonal edge's pixels mixed (" + std::to_string(mixed4) + ")");
        // The middle of a mixed pixel: about half (at 4x a pixel the edge crosses through its centre has 2 of 4, or 1 or 3).
        check(at(more, 500, 200)[0] > 40 && at(more, 500, 200)[0] < 215, "multisampling: a pixel on the edge is between the colours (" + rgb(at(more, 500, 200)) + ")");
    }
    check(same, "multisampling: a quad on pixel edges is the same as without");
    // A cut-out's edge (the alpha test, gx.frag's COVERAGE): a band whose alpha rises 10.75 a line down
    // and 40 across its 500 columns (from 0 at its top left), drawn where it passes "greater than 128":
    // a shallow slope. Without multisampling the edge is hard; with it, the pixels it crosses between
    // their samples are mixed (the test made for each sample), and nothing else is.
    const auto cut = [&](unsigned n, int& mixed) {
        t.renderer.set_msaa(n);
        g.BP(0xF3, 128u | (4u << 16) | (7u << 19));
        draw(g, 0x80, {{100, 200, -0.5f, 255, 255, 255, 0}, {600, 200, -0.5f, 255, 255, 255, 40}, {600, 220, -0.5f, 255, 255, 255, 255},
                       {100, 220, -0.5f, 255, 255, 255, 215}});
        g.BP(0xF3, (7u << 16) | (7u << 19));
        const auto px = t.finish(g);
        mixed = 0;
        for (int y = 190; y < 230; ++y)
            for (int x = 90; x < 610; ++x) mixed += at(px, x, y)[0] > 0 && at(px, x, y)[0] < 255;
        return px;
    };
    int cut1 = 0, cut4 = 0;
    const auto hard = cut(1, cut1), soft = cut(4, cut4);
    check(cut1 == 0 && near(at(hard, 300, 203), 0, 0, 0) && near(at(hard, 300, 217), 255, 255, 255),
          "multisampling off: the alpha test's edge is hard (" + std::to_string(cut1) + " pixels mixed)");
    if (four > 1)
        check(cut4 >= 200 && cut4 <= 1000 && near(at(soft, 300, 203), 0, 0, 0) && near(at(soft, 300, 217), 255, 255, 255),
              "multisampling: the alpha test's edge is smoothed, one pixel deep (" + std::to_string(cut4) + " pixels mixed)");
    // Centroid inputs (renderer.cpp's with_centroid): two triangles sharing a diagonal edge, both white,
    // the first from a texture whose texture coordinate reaches the black half's border at the edge, steeply,
    // and would cross it a little way past. A pixel whose centre is past the edge but some of whose
    // samples are inside is shaded from inside: no grey along the edge, at 1x or at 4x.
    const auto seam = [&](unsigned n) {
        t.renderer.set_msaa(n);
        constexpr uint32_t kSeamTex = 0x009B0000u;
        uint8_t* tile = rt::guest_ptr(0x80000000u | kSeamTex);  // I8, one 8x4 tile: white left of u 0.5, black right
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 8; ++x) tile[y * 8 + x] = x < 4 ? 255 : 0;
        g.texture(kSeamTex, 8, 4, 1);
        g.color_from(8, 4);  // texture colour
        draw(g, 0x90, {{100, 100, -0.5f, 255, 255, 255, 255, -60.0f, 0.5f}, {300, 100, -0.5f, 255, 255, 255, 255, 0.49f, 0.5f},
                       {100, 300, -0.5f, 255, 255, 255, 255, 0.49f, 0.5f}}, true);
        draw(g, 0x90, {{300, 100, -0.5f, 255, 255, 255, 255, 0.25f, 0.5f}, {300, 300, -0.5f, 255, 255, 255, 255, 0.25f, 0.5f},
                       {100, 300, -0.5f, 255, 255, 255, 255, 0.25f, 0.5f}}, true);
        g.no_texture();
        g.color_from(10, 5);
        const auto px = t.finish(g);
        int grey = 0;
        for (int y = 102; y < 298; ++y)
            for (int x = 102; x < 298; ++x) grey += at(px, x, y)[0] < 250;
        return grey;
    };
    const int seam1 = seam(1), seam4 = four > 1 ? seam(4) : 0;
    check(seam1 == 0 && seam4 == 0, "multisampling: no colour from past a triangle's edge along a shared edge (" + std::to_string(seam1) + " at 1x, " +
                                         std::to_string(seam4) + " at 4x)");
    // Carried over: a frame left in the EFB (not cleared), the samples changed, half of it drawn over.
    const auto carried = [&](unsigned to, const char* how) {
        quad(g, 0, 0, 640, 528, -0.5f, 200, 40, 90);
        t.finish(g, false);
        t.renderer.set_msaa(to);
        quad(g, 0, 0, 320, 528, -0.5f, 10, 220, 30);
        const auto px = t.finish(g);
        check(near(at(px, 160, 264), 10, 220, 30) && near(at(px, 480, 264), 200, 40, 90) && near(at(px, 639, 527), 200, 40, 90),
              std::string("multisampling: the EFB's picture is carried over ") + how + " (" + rgb(at(px, 480, 264)) + ")");
    };
    t.renderer.set_msaa(1);
    carried(4, "into the samples");
    carried(1, "from the samples");
    t.renderer.set_msaa(before);
}

void sanity(Target& t, Gx& g) {
    quad(g, 0, 0, 640, 528, -0.5f, 200, 40, 90);
    const auto px = t.finish(g);
    check(near(at(px, 320, 264), 200, 40, 90), "a quad's colour reaches the frame buffer (" + rgb(at(px, 320, 264)) + ")");
}

// Range fog (GXSetFogRangeAdj, GXInitFogAdjTable): the eye's depth is multiplied by the table's
// factor for the pixel's distance from the centre column; entry i (4.8 fixed point, 256 = 1, the
// SDK's 256 * sqrt(1 + (x / z)^2)) is the factor 32 * (i + 1) pixels out. A black quad under white
// linear fog, orthographic (ze = A * z), drawn without and then with the adjustment.
void range_fog(Target& t, Gx& g) {
    const auto fog_bits = [](float v) { return f2u(v) >> 12; };
    const float c = 0.25f;
    g.BP(0xEE, fog_bits(1.0f));                         // A = 1
    g.BP(0xF1, fog_bits(c) | (1u << 20) | (2u << 21));  // C, orthographic, linear
    g.BP(0xF2, 0xFFFFFF);                               // white
    uint32_t entry[10];
    for (uint32_t i = 0; i < 10; ++i) entry[i] = 256 + 13 * (i + 1);  // 1.05 at 32 pixels ... 1.51 at 320
    for (uint32_t k = 0; k < 5; ++k) g.BP(0xE9 + k, entry[2 * k] | (entry[2 * k + 1] << 12));
    g.BP(0xE8, 320u + 342u);  // centre 320, off
    quad(g, 0, 0, 640, 528, -0.5f, 0, 0, 0);
    const auto off = t.finish(g);
    g.BP(0xE8, (320u + 342u) | (1u << 10));  // on
    quad(g, 0, 0, 640, 528, -0.5f, 0, 0, 0);
    const auto on = t.finish(g);
    g.BP(0xE8, 0), g.BP(0xF1, 0);
    const int base = at(off, 320, 264)[0];
    check(base > 20 && base < 200 && near(at(off, 0, 264), base, base, base, 1),
          "fog without range adjustment is the same across the screen (" + rgb(at(off, 320, 264)) + " and " + rgb(at(off, 0, 264)) + ")");
    const float ze = float(base) / 256.0f + c;
    const auto want = [&](float factor) { return int(std::lround(std::clamp(ze * factor - c, 0.0f, 1.0f) * 256.0f)); };
    const float edge = (float(entry[8]) + (float(entry[9]) - float(entry[8])) * (319.5f / 32.0f - 9.0f)) / 256.0f;
    struct Where {
        int x, want;
        const char* name;
    } wheres[] = {
        {320, want(1.0f), "at the centre column: unchanged"},
        {480, want(float(entry[4]) / 256.0f), "160 pixels right: entry 4's factor"},
        {159, want(float(entry[4]) / 256.0f), "160 pixels left: the same"},
        {0, want(edge), "at the left edge: the last entries' factor"},
    };
    for (const Where& w : wheres) {
        const uint8_t* p = at(on, w.x, 264);
        check(std::abs(p[0] - w.want) <= 3, std::string("range fog ") + w.name + " (" + rgb(p) + ", want " + std::to_string(w.want) + ")");
    }
}

// The scale changed between two frames (Renderer::request_scale): the next frame is drawn at
// the new size, over the picture the EFB held; and back.
// The phase of each picture presented between two frames (interp::phase), as main.cpp's loop
// asks for it: the newest frame came at 0, pictures are seen at the display's vblanks (the
// first 3 ms later, as vblank steering leaves it; 5 ms for a display the game's clock can't
// follow). On a display at a whole multiple n of the game's rate: n even steps, the frame
// itself last; elsewhere, the share of the tick gone by.
void presented_phases() {
    using billy::FrameRate;
    namespace interp = billy::interp;
    const double tick = 1e9 * 1.001 / 60.0;
    const uint64_t came = 5'000'000'000ull;
    // The phases of the pictures seen during one tick on a display at `hz`, the first `first_ms` after the frame came.
    const auto shown = [&](FrameRate rate, double hz, double first_ms) {
        interp::set_frame_rate(rate, hz);
        std::vector<double> out;
        for (double at = first_ms * 1e6; at < tick; at += 1e9 / hz) out.push_back(interp::phase(came, came + uint64_t(at)));
        return out;
    };
    const auto is = [](const std::vector<double>& got, std::initializer_list<double> want) {
        if (got.size() != want.size()) return false;
        size_t i = 0;
        for (double w : want)
            if (std::fabs(got[i++] - w) > 1e-3) return false;
        return true;
    };
    const double least = 1.0 / 64.0;  // "the frame before": never quite 0
    check(is(shown(FrameRate::display, 120.0, 3.0), {least, 0.5}), "120 Hz: the frame before and the half-way picture, each tick");
    check(is(shown(FrameRate::display, 120000.0 / 1001.0, 3.0), {least, 0.5}), "119.88 Hz: the same");
    check(is(shown(FrameRate::display, 180.0, 2.0), {least, 1.0 / 3, 2.0 / 3}), "180 Hz: thirds");
    check(is(shown(FrameRate::display, 240.0, 3.0), {0.25, 0.5, 0.75, 1.0}), "240 Hz: quarters (first seen more than half a step after the frame came: a step on, as even)");
    check(is(shown(FrameRate::display, 240.0, 1.0), {least, 0.25, 0.5, 0.75}) && is(shown(FrameRate::display, 240.0, 2.0), {least, 0.25, 0.5, 0.75}),
          "240 Hz: the same steps wherever in the first half-step the frame came (jitter doesn't show)");
    check(is(shown(FrameRate::display, 360.0, 1.0), {least, 1.0 / 6, 2.0 / 6, 3.0 / 6, 4.0 / 6, 5.0 / 6}), "360 Hz: sixths");
    check(is(shown(FrameRate::custom, 240.0, 1.0), {least, 0.25, 0.5, 0.75}) && is(shown(FrameRate::custom, 180.0, 2.0), {least, 1.0 / 3, 2.0 / 3}),
          "a rate of the player's own that is a multiple of the game's: the same even steps");
    {
        // 144 and 165 Hz aren't multiples: each picture is where the tick has got to when it is seen.
        const auto p144 = shown(FrameRate::display, 144.0, 5.0);
        check(is(p144, {5.0 / 16.6833, (5.0 + 6.9444) / 16.6833}), "144 Hz: the share of the tick gone by");
        const auto p165 = shown(FrameRate::display, 165.0, 5.0);
        check(p165.size() == 2 && std::fabs(p165[1] - p165[0] - 6.0606 / 16.6833) < 1e-3 && p165[1] < 1.0, "165 Hz: evenly spaced in time");
        const auto free_run = shown(FrameRate::unlimited, 0.0 + 1000.0, 0.5);  // (a picture every millisecond)
        bool rising = free_run.size() == 17;
        for (size_t i = 1; i < free_run.size(); ++i) rising = rising && free_run[i] > free_run[i - 1];
        check(rising && free_run.back() < 1.0, "unlimited: every picture further on than the last");
    }
    interp::set_frame_rate(FrameRate::display, 120.0);
    check(interp::phase(came, came + uint64_t(tick) + 3'000'000) == 1.0 && interp::phase(came, came + 10 * uint64_t(tick)) == 1.0,
          "a tick after it came, and for as long as nothing newer comes (a load, a stall), the frame itself");
    check(interp::phase(came, came - 1'000'000) == least, "a picture timed before the frame came is the frame before");
    interp::set_frame_rate(FrameRate::display, 0.0);
    check(std::fabs(interp::phase(came, came + uint64_t(tick / 4)) - 0.25) < 1e-3, "a display whose rate isn't known: the share of the tick");
    {
        // interpolation_delay below 100%: the same steps, that much further on, past the newest frame.
        interp::set_delay(0.25);
        check(is(shown(FrameRate::display, 240.0, 1.0), {0.75, 1.0, 1.25, 1.5}), "a quarter of a frame's delay at 240 Hz: from 3/4 on to 1 1/2");
        check(interp::phase(came, came + uint64_t(tick) + 3'000'000) == 1.75 && interp::phase(came, came + 10 * uint64_t(tick)) == 1.75,
              "a quarter's delay: carried on no further than 1 3/4, and held there once the next is late");
        interp::set_delay(1.0);
        check(is(shown(FrameRate::display, 240.0, 1.0), {least, 0.25, 0.5, 0.75}), "a whole frame's delay: as before");
    }
    interp::set_frame_rate(FrameRate::original, 120.0);
    check(!interp::between_frames(), "original: no pictures between");
    interp::set_frame_rate(FrameRate::sixty, 240.0);
    check(!interp::between_frames() && !interp::unlimited(), "60: none either");
}

void scale_change(Target& t, Gx& g) {
    quad(g, 0, 0, 640, 528, -0.5f, 200, 40, 90);
    const auto one = t.finish(g, false);  // (not cleared: the next frame draws over it)
    t.renderer.request_scale(2);
    check(t.renderer.scale() == 1, "a scale asked for waits for the next frame");
    quad(g, 0, 0, 320, 528, -0.5f, 10, 220, 30);
    const auto two = t.finish(g);
    const bool doubled = t.renderer.scale() == 2 && one.size() == size_t(640) * 528 * 4 && two.size() == one.size() * 4;
    const auto px2 = [&](int x, int y) { return two.data() + (size_t(y) * 1280 + size_t(x)) * 4; };
    check(doubled, "then the frame buffer is twice the size each way");
    check(doubled && near(px2(320, 528), 10, 220, 30), "what is drawn then is drawn at the new scale");
    check(doubled && near(px2(960, 528), 200, 40, 90) && near(px2(1270, 1050), 200, 40, 90), "and the picture the EFB held came with it");
    t.renderer.request_scale(1);
    quad(g, 0, 0, 640, 528, -0.5f, 30, 30, 200);
    const auto back = t.finish(g);
    check(back.size() == one.size() && near(at(back, 320, 264), 30, 30, 200), "and back again");
    // No graphics memory for the larger frame buffer: the game goes on at the scale it has.
    host::g_refuse_from.store(1280 * 1056), host::g_refuse_images.store(1000);
    t.renderer.request_scale(2);
    quad(g, 0, 0, 640, 528, -0.5f, 90, 60, 30);
    const auto same = t.finish(g);
    check(t.renderer.scale() == 1 && same.size() == one.size() && near(at(same, 320, 264), 90, 60, 30), "with no memory for 2x, the frame is drawn at 1x");
    check(t.renderer.take_short() == 2 && t.renderer.take_short() == 0, "and the player is told once");
    host::g_refuse_images.store(0), host::g_refuse_from.store(0);
    t.renderer.request_scale(1);
    quad(g, 0, 0, 640, 528, -0.5f, 90, 60, 30);
    (void)t.finish(g);
    t.renderer.request_scale(2);
    quad(g, 0, 0, 640, 528, -0.5f, 90, 60, 30);
    check(t.finish(g).size() == one.size() * 4 && t.renderer.scale() == 2, "asked for again when there is room, it is made");
    t.renderer.request_scale(1);
    quad(g, 0, 0, 640, 528, -0.5f, 30, 30, 200);
    (void)t.finish(g);
}

// Indirect texturing (GXSetIndTexMtx, GXSetTevIndirect): TEV stage 0 reads a 64x4 I8 texture (texels
// 0-7 black, 8-31 grey, 32-63 white, clamped) one texel a pixel, its coordinate offset through
// indirect stage 0 (an I8 texture of one value on map 1, the same coordinate) and matrix 0. At pixel 2
// the offset picks the colour: none black, 8 texels grey, 32 or more white.
void indirect(Target& t, Gx& g) {
    constexpr uint32_t kMain = 0x00390000u, kMip = 0x00390400u, kInd = 0x00390800u;
    uint8_t* main_tex = rt::guest_ptr(0x80000000u | kMain);
    std::memset(main_tex, 0x00, 32), std::memset(main_tex + 32, 0x80, 96), std::memset(main_tex + 128, 0xFF, 128);
    uint8_t* levels = rt::guest_ptr(0x80000000u | kMip);
    std::memset(levels, 0xFF, 256), std::memset(levels + 256, 0x00, 64), std::memset(levels + 320, 0x80, 32);  // 16x16 white, 8x8 black, 4x4 grey
    uint32_t next_ind = kInd;
    // One draw: the indirect texture's value, TEV stage 0's indirect command, matrix 0's top-left
    // element (in 1/1024) and its scale (the exponent plus 17, six bits over the three registers).
    const auto run = [&](uint8_t value, uint32_t tevind, uint32_t m00, uint32_t scale, bool mips) {
        std::memset(rt::guest_ptr(0x80000000u | next_ind), value, 32);
        const uint32_t w = mips ? 16 : 64, h = mips ? 16 : 4;
        g.texture(mips ? kMip : kMain, w, h, 1);
        if (mips) g.BP(0x80, 1u | (1u << 2) | (1u << 5)), g.BP(0x84, 32u << 8);  // repeat, the nearest level, levels 0-2
        g.BP(0x81, 1u | (1u << 2)), g.BP(0x85, 0);                                // map 1: repeat, nearest, no mips
        g.BP(0x89, 7u | (3u << 10) | (1u << 20)), g.BP(0x95, next_ind >> 5);    // 8x4 I8
        next_ind += 32;
        g.BP(0x00, 1u | (1u << 4) | (1u << 16));  // 1 texgen, 1 colour channel, 1 TEV stage, 1 indirect stage
        g.BP(0x27, 1u);                            // indirect stage 0: map 1, coordinate 0
        g.BP(0x25, 0);                             // its coordinate unscaled
        g.BP(0x06, (m00 & 0x7FF) | ((scale & 3) << 22));
        g.BP(0x07, ((scale >> 2) & 3) << 22);
        g.BP(0x08, ((scale >> 4) & 3) << 22);
        g.BP(0x10, tevind);
        g.color_from(8, 4);
        const float right = float(w), bottom = float(h);
        draw(g, 0x80, {{0, 0, -0.5f, 255, 255, 255, 255, 0, 0}, {right, 0, -0.5f, 255, 255, 255, 255, 1, 0},
                       {right, bottom, -0.5f, 255, 255, 255, 255, 1, 1}, {0, bottom, -0.5f, 255, 255, 255, 255, 0, 1}},
             true);
        const auto px = t.finish(g);
        g.BP(0x10, 0), g.BP(0x06, 0), g.BP(0x07, 0), g.BP(0x08, 0), g.BP(0x27, 0), g.BP(0x00, 1u << 4);
        g.BP(0x80, 0), g.BP(0x84, 0);
        g.color_from(10, 5);
        g.no_texture();
        return int(at(px, mips ? 4 : 2, 2)[0]);
    };
    constexpr uint32_t kMtx0 = 1u << 9;  // matrix 0, format 8 bits, no bias
    const int none = run(1, kMtx0, 8, 17, false);
    check(none == 0, "indirect: an offset of 1/128 texel leaves the texel (" + std::to_string(none) + ", want 0)");
    // Exponent 15 (scale 32: only the third register's bits): 8/1024 * 1 << 15 is 256 texels, clamped to the last.
    const int high = run(1, kMtx0, 8, 32, false);
    check(high == 255, "indirect: a matrix scale of 2^15, its top bit in the third register, offsets 256 texels (" + std::to_string(high) +
                           ", want 255)");
    // Exponent 46 (scale 63): everything shifted out of the 24 bits a coordinate keeps.
    const int top = run(1, kMtx0, 8, 63, false);
    check(top == 0, "indirect: a matrix scale of 2^46 leaves no offset in the coordinate's 24 bits (" + std::to_string(top) + ", want 0)");
    // GX_ITF_5: the offset is a component's high 5 bits (0x0D: 1), the bump alpha the 3 below (libogc); 0.5 * 1 * 2^4 = 8
    // texels. (By the low 5 bits it would be 13 times that, and white.)
    const int five = run(0x0D, kMtx0 | (1u << 2), 512, 21, false);
    check(five == 0x80, "indirect: the 5-bit format offsets by the high 5 bits (" + std::to_string(five) + ", want 128)");
    // The S dynamic matrix (5) of matrix 0's scale 2^2: the coordinate plus about 4 times itself, the
    // level of detail about 2.3 (level 2, grey); with utc_lod (bit 19), from the unmodified coordinate (level 0, white).
    const int warped = run(0xFF, 5u << 9, 0, 19, true);
    const int utc = run(0xFF, (5u << 9) | (1u << 19), 0, 19, true);
    check(warped != 255 && utc == 255, "indirect: utc_lod takes the level of detail from the unmodified coordinate (" + std::to_string(warped) +
                                           " without, " + std::to_string(utc) + " with; want not 255, then 255)");
}

// The copy filter: deflicker weights 16/32/16 (above, the line, below)
// blend the line where white meets black, as the hardware's integer maths:
// the last white line (16*255 + 32*255) / 64 = 191, the first black one
// 16*255 / 64 = 63; lines further away are unchanged.
void copy_filter(Target& t, Gx& g) {
    quad(g, 0, 0, 640, 264, -0.5f, 255, 255, 255);
    g.BP(0x53, 8u | (8u << 6) | (10u << 12) | (12u << 18));
    g.BP(0x54, 10u | (8u << 6) | (8u << 12));
    const auto px = t.finish(g);
    g.BP(0x53, 0x595000), g.BP(0x54, 0x15);  // GXInit's again
    const int a = at(px, 320, 262)[1], b = at(px, 320, 263)[1], c = at(px, 320, 264)[1], d = at(px, 320, 265)[1];
    check(a == 255 && std::abs(b - 191) <= 1 && std::abs(c - 63) <= 1 && d == 0,
          "the copy filter blends the lines around an edge: " + std::to_string(a) + " " + std::to_string(b) + " " +
              std::to_string(c) + " " + std::to_string(d) + " (255 191 63 0)");
}

// At 2x the frame buffer copy's deflicker filter keeps to the line itself: an edge across the
// console's lines stays sharp (from Wii Sports QilinRecomp).
void scaled_copy_filter(host::Gpu& gpu) {
    Target t(gpu, 2);
    Gx g;
    g.setup();
    quad(g, 0, 0, 640, 264, -0.5f, 255, 255, 255);
    g.BP(0x53, 8u | (8u << 6) | (10u << 12) | (12u << 18));
    g.BP(0x54, 10u | (8u << 6) | (8u << 12));
    const auto px = t.finish(g, false);
    g.BP(0x53, 0x595000), g.BP(0x54, 0x15);  // GXInit's again
    const host::Image* image = t.renderer.xfb(kXfb);
    check(image && image->width == 1280 && image->height == 1056, "a 2x copy keeps its full resolution");
    if (!image || image->width != 1280 || image->height != 1056) return;
    const auto green = [&](unsigned y) { return px[(size_t(y) * 1280 + 640) * 4 + 1]; };
    check(green(527) == 255 && green(528) == 0,
          "at 2x the copy filter keeps an edge across the console's lines sharp: " + std::to_string(green(527)) + " " + std::to_string(green(528)));
}

// dst (255,0,255) op src (255,255,0), per channel on 0/255.
uint8_t logic(unsigned op, uint8_t s, uint8_t d) {
    const unsigned S = s ? 1 : 0, D = d ? 1 : 0;
    const unsigned nS = 1 - S, nD = 1 - D;
    const unsigned table[16] = {0, S & D, S & nD, S, nS & D, D, S ^ D, S | D, 1 - (S | D), 1 - (S ^ D), nD, S | nD, nS, nS | D, 1 - (S & D), 1};
    return table[op] ? 255 : 0;
}
void logic_ops(Target& t, Gx& g, bool exact_only, const char* how) {
    static const char* names[16] = {"clear", "and", "and-reverse", "copy", "and-inverted", "no-op", "xor", "or", "nor",
                                    "equivalent", "invert", "or-reverse", "copy-inverted", "or-inverted", "nand", "set"};
    for (unsigned op = 0; op < 16; ++op) {
        // By blending, all are exact on black and white but or-reverse and nand (renderer.cpp's kLogicBlend).
        if (exact_only && (op == 11 || op == 14)) continue;
        quad(g, 0, 0, 640, 528, -0.5f, 255, 0, 255);
        quad(g, 0, 0, 100, 100, -0.5f, 0, 0, 0);
        g.BP(0x41, (1u << 1) | (1u << 3) | (op << 12));  // logic op on, colour updates
        quad(g, 0, 0, 640, 528, -0.5f, 255, 255, 0);
        g.BP(0x41, 1u << 3);
        const auto px = t.finish(g);
        const uint8_t* p = at(px, 320, 264);
        const int r = logic(op, 255, 255), gg = logic(op, 255, 0), b = logic(op, 0, 255);
        check(near(p, r, gg, b), std::string("logic op ") + names[op] + " (" + how + "): " + rgb(p));
        const uint8_t* const black = at(px, 50, 50);  // the same source over black
        check(near(black, gg, gg, logic(op, 0, 0)), std::string("logic op ") + names[op] + " (" + how + ") over black: " + rgb(black));
    }
}

// Lines and points are quads (gx.vert), on any GPU: GX's widths, a line across the screen widened up
// and down and one down it left and right, wider than many GPUs' widest lines too.
void lines_and_points(Target& t, Gx& g, const char* how) {
    g.BP(0x22, 36u | (60u << 8));                        // lines 6 pixels wide, points 10 pixels
    draw(g, 0xA8, {{100.0f, 200.0f, -0.5f, 255, 255, 255, 255}, {540.0f, 200.0f, -0.5f, 255, 255, 255, 255}});
    draw(g, 0xA8, {{60.0f, 100.0f, -0.5f, 255, 255, 255, 255}, {60.0f, 500.0f, -0.5f, 255, 255, 255, 255}});
    draw(g, 0xB8, {{320.0f, 400.0f, -0.5f, 255, 255, 255, 255}});
    g.BP(0x22, 240u | (6u << 8));                        // a line 40 pixels wide
    draw(g, 0xA8, {{400.0f, 60.0f, -0.5f, 255, 255, 255, 255}, {600.0f, 70.0f, -0.5f, 255, 255, 255, 255}});
    g.BP(0x22, 6u | (6u << 8));
    const auto px = t.finish(g);
    // (In pixels' worth of light: multisampled, an edge's pixels are partly covered.)
    const double line = light(px, 320, 180, 321, 220);   // the line's thickness, down one column
    const double down = light(px, 40, 300, 80, 301);     // the line down the screen's, across one row
    const double point = light(px, 300, 380, 340, 420);  // the point's area
    const double wide = light(px, 500, 20, 501, 120);    // the wide line's, down one column
    check(std::fabs(line - 6) <= 1, "a line 6 pixels wide is " + std::to_string(line) + " (" + how + ")");
    check(std::fabs(down - 6) <= 1, "a line 6 pixels wide down the screen is " + std::to_string(down) + " across (" + how + ")");
    check(std::fabs(point - 100) <= 21, "a point 10 pixels across covers " + std::to_string(point) + " pixels (" + how + ")");
    check(std::fabs(wide - 40) <= 1, "a line 40 pixels wide is " + std::to_string(wide) + " (" + how + ")");
}

// A copy's clear of the colour without the alpha (RGBA6 with alpha updates off) is drawn by the clear
// pipeline, whose topology is dynamic as the draws' is: after lines or points it still covers
// its whole rectangle (left as theirs, it drew a line, or three points). (An RGB8 EFB's clears
// take the GPU's own clear: its alpha is never read.)
void clear_after_lines(Target& t, Gx& g) {
    g.BP(0x43, 1);
    for (const uint8_t opcode : {uint8_t(0xA8), uint8_t(0xB8)}) {
        quad(g, 0, 0, 640, 528, -0.5f, 255, 255, 255);
        draw(g, opcode, {{100.0f, 200.0f, -0.5f, 255, 255, 255, 255}, {540.0f, 200.0f, -0.5f, 255, 255, 255, 255}});
        g.clear();
        const auto px = t.finish(g);
        const int left = lit(px, 0, 0, 640, 528);
        check(left == 0, std::string("a clear after ") + (opcode == 0xA8 ? "lines" : "points") + " covers the frame buffer: " +
                             std::to_string(left) + " pixels left lit");
    }
    g.BP(0x43, 0);
}

// The EFB's passes (renderer.cpp's begin_planned): one covers only what is drawn, starts from the
// clear before it, and leaves unwritten what the next clear wipes. What is outside, or not
// cleared, must be there afterwards all the same, from one frame to the next.
void planned_passes(Target& t, Gx& g) {
    const char* const how = std::getenv("BILLY_EFB_PASSES");
    const bool whole = how && std::strcmp(how, "whole") == 0;  // (nothing is planned: the pictures alone are checked)
    if (whole) std::printf("skip the passes' counts and bytes: BILLY_EFB_PASSES=whole\n");
    const auto copy = [&](uint32_t dest, uint32_t y, uint32_t height, uint32_t cmd) {
        g.BP(0x49, y << 10), g.BP(0x4A, 639u | ((height - 1) << 10));
        g.BP(0x4B, dest >> 5), g.BP(0x4D, 640 / 16), g.BP(0x4E, 256);
        g.BP(0x52, cmd);
        gx::record_copy(g.regs(), cmd);
    };
    const auto scissor = [&](uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
        g.BP(0x20, (342u + y0) | ((342u + x0) << 12)), g.BP(0x21, (342u + y1 - 1) | ((342u + x1 - 1) << 12));
    };
    const auto is = [](const uint8_t* p, int r, int gr, int b) { return std::abs(p[0] - r) <= 1 && std::abs(p[1] - gr) <= 1 && std::abs(p[2] - b) <= 1; };
    constexpr uint32_t kToXfb = 1u << 14, kClears = 1u << 11, kTexture = 3u << 3;
    g.BP(0x4F, 0), g.BP(0x50, 0), g.BP(0x51, 0xFFFFFF);
    // A frame of white at half depth, whose copy clears the first 448 lines (black, far); then one that
    // draws a small square in them, further away than the white.
    quad(g, 0, 0, 640, 528, -0.5f, 255, 255, 255);
    copy(kXfb, 0, 448, kToXfb | kClears);
    t.shown();
    scissor(100, 100, 200, 200);
    quad(g, 0, 0, 640, 528, -0.8f, 200, 0, 0);
    scissor(0, 0, 640, 528);
    copy(kXfb, 0, 528, kToXfb);
    auto px = t.shown();
    check(is(at(px, 150, 150), 200, 0, 0) && is(at(px, 50, 50), 0, 0, 0) && is(at(px, 400, 440), 0, 0, 0) && is(at(px, 400, 480), 255, 255, 255),
          "a clear of part of the EFB, carried into the next frame: drawn " + rgb(at(px, 150, 150)) + ", cleared " + rgb(at(px, 50, 50)) +
              ", below it as it was " + rgb(at(px, 400, 480)));
    // Two copies with nothing drawn between: the second reads what the first cleared, and the one after
    // finds only the colour cleared (BP 0x40's update bit: the depth), so a quad behind stays hidden.
    g.clear();
    quad(g, 0, 0, 640, 528, -0.5f, 0, 0, 255);
    const uint32_t zmode = g.bp[0x40], blend = g.bp[0x41];
    g.BP(0x40, zmode & ~(1u << 4));
    copy(g.scratch, 0, 528, kTexture | kClears);
    copy(g.scratch, 0, 528, kTexture);
    g.BP(0x40, zmode);
    quad(g, 0, 0, 320, 528, -0.8f, 0, 255, 0);  // (behind the blue's depth)
    quad(g, 320, 0, 640, 528, -0.2f, 0, 255, 0);
    copy(kXfb, 0, 528, kToXfb);
    px = t.shown();
    check(is(at(px, 160, 264), 0, 0, 0) && is(at(px, 480, 264), 0, 255, 0),
          "a clear of the colour alone keeps the depth for the next pass: behind " + rgb(at(px, 160, 264)) + ", in front " + rgb(at(px, 480, 264)));
    // Clears of different parts one after another, of the depth alone and of the colour alone, with
    // nothing drawn between: each holds where the later ones don't reach. (White at half depth; the
    // depth of the upper half cleared to far, the colour of the lower half to red, then the depth of
    // the first 100 lines to near: a green quad at 0.8 shows in lines 100 to 263 only.)
    g.clear();
    quad(g, 0, 0, 640, 528, -0.5f, 255, 255, 255);
    g.BP(0x41, blend & ~(3u << 3));
    copy(g.scratch, 0, 264, kTexture | kClears);
    g.BP(0x41, blend), g.BP(0x40, zmode & ~(1u << 4));
    g.BP(0x4F, 255);
    copy(g.scratch, 264, 264, kTexture | kClears);
    g.BP(0x40, zmode), g.BP(0x41, blend & ~(3u << 3)), g.BP(0x51, 0);
    copy(g.scratch, 0, 100, kTexture | kClears);
    g.BP(0x41, blend), g.BP(0x4F, 0), g.BP(0x51, 0xFFFFFF);
    quad(g, 0, 0, 640, 528, -0.8f, 0, 255, 0);
    copy(kXfb, 0, 528, kToXfb);
    px = t.shown();
    check(is(at(px, 320, 50), 255, 255, 255) && is(at(px, 320, 180), 0, 255, 0) && is(at(px, 320, 400), 255, 0, 0),
          "clears of different parts, nothing drawn between: " + rgb(at(px, 320, 50)) + " | " + rgb(at(px, 320, 180)) + " | " + rgb(at(px, 320, 400)));
    // What it is for: a frame that draws over a cleared EFB reads none of it back, and writes only
    // the colour, the depth being cleared by the frame's copy. (With multisampling only the resolved
    // colour: the samples are never read again.)
    g.clear();
    quad(g, 0, 0, 640, 528, -0.5f, 0, 0, 255);
    copy(kXfb, 0, 528, kToXfb | kClears);
    t.shown();
    const billy::EfbTraffic before = t.renderer.efb_traffic();
    quad(g, 0, 0, 640, 528, -0.5f, 0, 0, 255);
    copy(kXfb, 0, 528, kToXfb | kClears);
    px = t.shown();
    const billy::EfbTraffic after = t.renderer.efb_traffic();
    const uint64_t passes = after.passes - before.passes, read = after.read - before.read, written = after.written - before.written;
    const uint64_t one = uint64_t{640} * 528 * 4 * t.renderer.scale() * t.renderer.scale();
    check(is(at(px, 320, 264), 0, 0, 255) && (whole || (passes == 1 && read == 0 && written == one)),
          "a frame over a cleared EFB: " + std::to_string(passes) + " pass, " + std::to_string(read) + " bytes read, " + std::to_string(written) +
              " written (" + std::to_string(one) + ")");
    g.clear();
    // With multisampling, a copy reads what the passes before the last one drew too, though a pass resolves
    // only what it covers: a red band, a copy of the depth (which resolves no colour), then a small green
    // quad far from it, and the copy of the colour.
    const unsigned samples_before = t.renderer.msaa();
    for (const unsigned n : {2u, 4u}) {
        t.renderer.set_msaa(n);
        quad(g, 0, 0, 640, 528, -0.5f, 0, 0, 255);
        copy(kXfb, 0, 528, kToXfb | kClears);
        t.shown();
        const uint32_t pixels = g.bp[0x43];
        quad(g, 0, 100, 640, 200, -0.5f, 255, 0, 0);
        g.BP(0x43, 3);
        copy(g.scratch, 0, 528, kTexture);
        g.BP(0x43, pixels);
        scissor(100, 400, 200, 500);
        quad(g, 100, 400, 200, 500, -0.5f, 0, 255, 0);
        copy(kXfb, 0, 528, kToXfb);
        px = t.shown();
        check(is(at(px, 320, 150), 255, 0, 0) && is(at(px, 150, 450), 0, 255, 0) && is(at(px, 320, 450), 0, 0, 0),
              "multisampling, a copy reads what two passes drew: " + rgb(at(px, 320, 150)) + " | " + rgb(at(px, 150, 450)) + " | " + rgb(at(px, 320, 450)));
        // (Nothing is cleared, and the frame drew nothing into the band: its next one goes on from it.)
        scissor(300, 300, 340, 340);
        quad(g, 300, 300, 340, 340, -0.5f, 255, 255, 0);
        copy(kXfb, 0, 528, kToXfb | kClears);
        px = t.shown();
        check(is(at(px, 320, 150), 255, 0, 0) && is(at(px, 150, 450), 0, 255, 0) && is(at(px, 320, 320), 255, 255, 0),
              "multisampling, a frame that draws a part over the last one's picture: " + rgb(at(px, 320, 150)) + " | " + rgb(at(px, 320, 320)));
        // A copy narrower than the picture, which it clears: its pass resolves that part and lets its samples
        // go, so the copy mustn't resolve them again. Three passes: blue everywhere, red in the part, and
        // what the last copy reads (the part cleared, the blue around it).
        scissor(0, 0, 640, 528);
        const uint64_t passes_before = t.renderer.efb_traffic().passes;
        quad(g, 0, 0, 640, 528, -0.5f, 0, 0, 255);
        g.BP(0x43, 3);
        copy(g.scratch, 0, 528, kTexture);
        g.BP(0x43, pixels);
        scissor(0, 0, 608, 448);
        quad(g, 0, 0, 608, 448, -0.5f, 255, 0, 0);
        g.BP(0x49, 0), g.BP(0x4A, 607u | (447u << 10)), g.BP(0x4B, g.scratch >> 5), g.BP(0x4D, 608 / 16), g.BP(0x52, kTexture | kClears);
        gx::record_copy(g.regs(), kTexture | kClears);
        copy(kXfb, 0, 528, kToXfb | kClears);
        px = t.shown();
        const uint64_t made = t.renderer.efb_traffic().passes - passes_before;
        check(is(at(px, 300, 200), 0, 0, 0) && is(at(px, 624, 200), 0, 0, 255) && is(at(px, 300, 500), 0, 0, 255) && (whole || made == 3),
              "multisampling, a copy of a part that it clears: " + rgb(at(px, 300, 200)) + " | " + rgb(at(px, 624, 200)) + " | " + rgb(at(px, 300, 500)) + ", " +
                  std::to_string(made) + " passes");
        scissor(0, 0, 640, 528);
    }
    t.renderer.set_msaa(samples_before);
    g.clear();
}

// Triangle strips and lists are drawn as Vulkan strips and lists, without
// indices: a strip's alternate triangles must keep GX's winding (with culling
// on, all of the strip shows, or none), and a list's triangles all show.
void strips_and_lists(Target& t, Gx& g) {
    const uint32_t genmode = g.bp[0x00];
    int shown[3] = {};
    for (unsigned cull = 0; cull < 3; ++cull) {  // none, back, front
        g.BP(0x00, (genmode & ~(3u << 14)) | (cull << 14));
        draw(g, 0x98, {{100, 100, -0.5f, 255, 255, 255, 255}, {100, 300, -0.5f, 255, 255, 255, 255},
                       {200, 100, -0.5f, 255, 255, 255, 255}, {200, 300, -0.5f, 255, 255, 255, 255},
                       {300, 100, -0.5f, 255, 255, 255, 255}, {300, 300, -0.5f, 255, 255, 255, 255}});
        const auto px = t.finish(g);
        shown[cull] = lit(px, 100, 100, 300, 300);
    }
    g.BP(0x00, genmode);
    const int all = 200 * 200;
    check(std::abs(shown[0] - all) <= 400, "a triangle strip covers its band: " + std::to_string(shown[0]) + " of " + std::to_string(all));
    const bool one_way = (std::abs(shown[1] - all) <= 400 && shown[2] == 0) || (std::abs(shown[2] - all) <= 400 && shown[1] == 0);
    check(one_way, "culling keeps or drops a whole strip (its triangles wind alike): back " + std::to_string(shown[1]) + ", front " +
                       std::to_string(shown[2]));
    draw(g, 0x90, {{100, 100, -0.5f, 255, 255, 255, 255}, {100, 300, -0.5f, 255, 255, 255, 255}, {300, 100, -0.5f, 255, 255, 255, 255},
                   {300, 100, -0.5f, 255, 255, 255, 255}, {100, 300, -0.5f, 255, 255, 255, 255}, {300, 300, -0.5f, 255, 255, 255, 255}});
    const auto px = t.finish(g);
    const int list = lit(px, 100, 100, 300, 300);
    check(std::abs(list - all) <= 400, "a triangle list covers its square: " + std::to_string(list) + " of " + std::to_string(all));
}

// A texture of one I8 value, 8x4 (one tile), in guest memory.
void i8_texture(uint32_t phys, uint8_t value) { std::memset(rt::guest_ptr(0x80000000u | phys), value, 32); }

// A display list's run of primitives kept decoded (record_kept_run), in each of the compact vertex
// layouts, with normals of its own and without: from its second time it comes from the geometry kept for
// all frames, with the vertices and the picture decoding it gives; one whose array elements or commands
// were written is decoded anew, and kept again some frames later; and a vertex without a normal has the
// last one sent, kept or not.
void kept_runs(Target& t, Gx& g) {
    const char* const off = std::getenv("BILLY_KEEP_LISTS");
    const bool full = std::getenv("BILLY_FULL_VERTICES") != nullptr, keeps = !(off && *off == '0') && !full;
    constexpr uint32_t kPlaces = 0x00680000u, kNormals = 0x00682000u, kColours = 0x00684000u;
    const auto word = [](uint32_t at_, uint32_t w) {
        for (uint32_t b = 0; b < 4; ++b) rt::guest_ptr(0x80000000u | at_)[b] = uint8_t(w >> (24 - 8 * b));
    };
    struct Kind {
        uint8_t layout;
        const char* name;
    };
    int sent = 0;
    for (const Kind kind : {Kind{gx::kLayoutLit, "lit"}, Kind{gx::kLayoutGround, "ground"}, Kind{gx::kLayoutTiny, "tiny"}, Kind{gx::kLayoutSmall, "small"}}) {
        const std::string of = std::string(" (") + kind.name + ")";
        const bool lit = kind.layout == gx::kLayoutLit, ground = kind.layout == gx::kLayoutGround, small = kind.layout == gx::kLayoutSmall;
        g.setup();
        // A perspective projection that lands what is half a unit ahead where setup's flat one does.
        g.XFf(0x1020, 1.0f / 640.0f), g.XFf(0x1021, 1.0f), g.XFf(0x1022, -1.0f / 528.0f), g.XFf(0x1023, -1.0f);
        g.XFf(0x1024, 0.0f), g.XFf(0x1025, -0.25f), g.XF(0x1026, 0);
        // Position by an 8-bit index; lit: a normal and the colour so too; ground: the colour; the others: the
        // colour direct, and three texture coordinates of two bytes for the small one.
        g.CP(0x50, (2u << 9) | (lit ? 2u << 11 : 0u) | (lit || ground ? 2u << 13 : 1u << 13));
        g.CP(0x60, small ? 1u | (1u << 2) | (1u << 4) : 0u);
        g.CP(0x70, 1u | (4u << 1) | (4u << 10) | (5u << 14) | (1u << 21));
        g.CP(0x80, 1u | (1u << 9));
        g.CP(0xA0, kPlaces), g.CP(0xB0, 12), g.CP(0xA1, kNormals), g.CP(0xB1, 12), g.CP(0xA2, kColours), g.CP(0xB2, 4);
        const auto place = [&](uint32_t i, float x, float y) { word(kPlaces + 12 * i, f2u(x)), word(kPlaces + 12 * i + 4, f2u(y)), word(kPlaces + 12 * i + 8, f2u(-0.5f)); };
        // Four squares side by side, a primitive each.
        std::vector<uint8_t> list;
        size_t each = 0;
        for (uint32_t q = 0; q < 4; ++q) {
            const float x = 40.0f + 100.0f * float(q);
            place(4 * q, x, 40), place(4 * q + 1, x + 60, 40), place(4 * q + 2, x + 60, 100), place(4 * q + 3, x, 100);
            const uint8_t red = uint8_t(50 * (q + 1));
            word(kColours + 4 * q, uint32_t{red} << 24 | 0x641EFFu);
            const size_t begin = list.size();
            list.insert(list.end(), {0x80, 0, 4});
            for (uint32_t v = 0; v < 4; ++v) {
                word(kNormals + 12 * (4 * q + v), f2u(float(v))), word(kNormals + 12 * (4 * q + v) + 4, f2u(float(q))), word(kNormals + 12 * (4 * q + v) + 8, f2u(1.0f));
                list.push_back(uint8_t(4 * q + v));
                if (lit) list.push_back(uint8_t(4 * q + v));
                if (lit || ground) list.push_back(uint8_t(q));
                else list.insert(list.end(), {red, 100, 30, 255});
                if (small) list.insert(list.end(), {uint8_t(v), 1, 2, uint8_t(q), 4, 5});
            }
            each = list.size() - begin;
        }
        // A frame of the run, every byte its draws give the vertex shader in `bytes`.
        uint32_t serial = 1000;
        std::vector<uint8_t> bytes;
        const auto frame = [&](bool may_keep, bool& kept) {
            gx::RunDrawn run{};
            kept = may_keep && gx::record_kept_run(g.regs(), list.data(), list.size(), 0x00690000u, ++serial, run);
            if (kept) check(run.bytes == list.size() && run.primitives == 4 && run.vertices == 16, "a kept run is its four primitives" + of);
            else
                for (size_t at_ = 0; at_ < list.size(); at_ += each) gx::record_primitive(g.regs(), list[at_], &list[at_ + 3], 4);
            g.BP(0x49, 0), g.BP(0x4A, 639u | (527u << 10)), g.BP(0x4B, kXfb >> 5), g.BP(0x4D, 640 / 16), g.BP(0x4E, 256), g.BP(0x52, 1u << 14);
            gx::record_copy(g.regs(), 1u << 14);
            bytes.clear();
            const auto add = [&](const void* p, size_t n) { bytes.insert(bytes.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
            std::vector<uint8_t> px;
            while (auto f = gx::next_frame(0)) {
                for (const gx::Draw& d : f->draws) {
                    if (d.index_count != 24) continue;  // (the clear's)
                    check(d.pipeline.small_vertices == (full ? gx::kLayoutFull : kind.layout) && (d.kept != 0) == kept, "the run's draw is of its layout" + of);
                    gx::with_vertices(*f, d, [&](const auto* v) {
                        for (uint32_t i = 0; i < d.index_count; ++i) add(&v[gx::indices_of(*f, d)[d.first_index + i]], sizeof *v);
                    });
                    add(&d.constants, sizeof d.constants);
                }
                t.renderer.render(*f);
                gx::recycle_frame(std::move(f));
            }
            px = t.read(t.renderer.xfb(kXfb));
            g.clear();
            return px;
        };
        const auto same = [&](const std::vector<uint8_t>& px, const char* what) {
            const std::vector<uint8_t> had = bytes;
            bool kept;
            check(px == frame(false, kept), std::string("the picture of ") + what + " is the one decoding gives" + of);
            check(had == bytes && !bytes.empty(), std::string("the vertices of ") + what + " are the ones decoding gives" + of);
        };
        bool kept;
        auto px = frame(true, kept);
        check(!kept && near(at(px, 70, 70), 50, 100, 30) && near(at(px, 370, 70), 200, 100, 30), "a run's first time is decoded" + of);
        frame(true, kept), frame(true, kept);  // (the kept geometry makes its first room, for vertices and then for indices)
        for (int i = 0; i < 3; ++i) {
            px = frame(true, kept);
            check(kept == keeps, "a run's next times come from the kept geometry" + of);
        }
        same(px, "a kept run");
        // Another normal sent before it: the vertices without one have it, and what is kept isn't wrong.
        // (One no run before this had: a run is kept for each of a few normals.)
        for (int times = 0; times < 2; ++times) {
            const float n = float(++sent) / 16.0f;
            const uint32_t vcd[2] = {g.cp[0x50], g.cp[0x60]};
            g.CP(0x50, (2u << 9) | (2u << 11) | (1u << 13)), g.CP(0x60, 0);
            word(kNormals + 12 * 100, f2u(n));
            std::vector<uint8_t> one = {0x90, 0, 3};
            for (int v = 0; v < 3; ++v) one.insert(one.end(), {0, 100, 0, 0, 0, 0});  // (a triangle of no size)
            gx::record_primitive(g.regs(), one[0], &one[3], 3);
            g.CP(0x50, vcd[0]), g.CP(0x60, vcd[1]);
            frame(true, kept);
            check(!kept || lit || ground, "a run whose vertices hold the last normal isn't drawn with another" + of);
            for (int i = 0; i < 3; ++i) px = frame(true, kept);
            check(kept == keeps, "and is kept with it" + of);
            same(px, "a run after another normal");
        }
        // One place moved down: this frame already shows it.
        place(2, 100, 200), place(3, 40, 200);
        px = frame(true, kept);
        check(!kept && near(at(px, 70, 150), 50, 100, 30), "a run whose array was written is decoded anew" + of);
        for (int i = 0; i < 4; ++i) px = frame(true, kept);
        check(kept == keeps && near(at(px, 70, 150), 50, 100, 30), "and kept again some frames later" + of);
        same(px, "the run kept again");
        // Its first primitive names the second square's places instead.
        for (uint32_t v = 0; v < 4; ++v) list[3 + v * ((each - 3) / 4)] = uint8_t(4 + v);
        px = frame(true, kept);
        check(!kept && near(at(px, 70, 70), 0, 0, 0), "a run whose commands changed is decoded anew" + of);
        for (int i = 0; i < 6; ++i) px = frame(true, kept);
        check(kept == keeps, "and kept again" + of);
        same(px, "the run with new commands");
        // Room for more than there is: the renderer makes its buffers anew.
        if (keeps) {
            gx::kept_geometry().place(gx::KeptGeometry::row_of(kind.layout), 1u << 16);
            for (int k = 0; k < 4; ++k) check(frame(true, kept) == px && kept, "a kept run as its room grows, and after" + of);
        }
        // A decal (GXSetCoPlanar): its depth is the triangle's before it, primitive by primitive.
        g.BP(0x00, (1u << 4) | (1u << 19));
        gx::RunDrawn run{};
        const auto again = [&] { return gx::record_kept_run(g.regs(), list.data(), list.size(), 0x00690000u, ++serial, run); };
        check(!again(), "a decal's run isn't kept" + of);
        g.BP(0x00, 1u << 4);
        const uint32_t matrix[12] = {f2u(1), 0, 0, 0, 0, f2u(1), 0, 0, 0, 0, f2u(1), 0};
        gx::matrix_loaded(0, matrix, 0x80055556u, nullptr);
        check(again() == keeps, "a run under a tagged matrix is kept" + of);
        billy::hud::set_screen_space([](const gx::Draw& d) { return gx::draw_tag(d) == 0x80055556u; });
        check(!again(), "a run of the game's 2D through the perspective isn't kept" + of);
        billy::hud::set_screen_space(nullptr);
        g.XF(0x1026, 1);
        check(!again(), "a flat run isn't kept" + of);
        gx::record_copy(g.regs(), 1u << 14);  // (what those drew: a frame nobody looks at)
        while (auto f = gx::next_frame(0)) t.renderer.render(*f), gx::recycle_frame(std::move(f));
    }
    g.CP(0x80, 0);
}

// A log of several frames played again by one thread, which takes them only at its end: it doesn't wait for
// another to take them (it would have for ever, at the third).
void frames_alone(Target& t, Gx& g) {
    gx::set_rendering(true, true);
    g.setup();
    for (int i = 0; i < 4; ++i) {
        g.BP(0x49, 0), g.BP(0x4A, 639u | (527u << 10)), g.BP(0x4B, kXfb >> 5), g.BP(0x4D, 640 / 16), g.BP(0x4E, 256), g.BP(0x52, 1u << 14);
        gx::record_copy(g.regs(), 1u << 14);
    }
    int frames = 0;
    while (auto f = gx::next_frame(0)) ++frames, t.renderer.render(*f), gx::recycle_frame(std::move(f));
    check(frames == 4, "four frames recorded and then taken by one thread: " + std::to_string(frames));
    gx::set_rendering(true);
}

void z_textures(Target& t, Gx& g) {
    for (int early = 0; early < 2; ++early) {
        i8_texture(kTexI8, 0x10);
        g.texture(kTexI8, 8, 4, 1);                       // I8: alpha 0x10
        g.color_from(10, 5);                              // draw the vertex colour; the texture is sampled all the same
        g.BP(0x43, early ? (1u << 6) : 0u);
        g.BP(0xF4, 0x100000), g.BP(0xF5, 0u | (2u << 2));  // Z texture: u8, replace: z = 0x100010, near
        quad(g, 0, 0, 640, 528, -0.5f, 0, 255, 0, true);   // green, at mid depth by its vertices
        g.BP(0xF5, 0), g.BP(0x43, 0);
        g.no_texture();
        quad(g, 0, 0, 640, 528, -0.5f, 255, 0, 0);         // red at mid depth, LEQUAL: hidden only if the green wrote 0x100010
        const auto px = t.finish(g);
        const uint8_t* p = at(px, 320, 264);
        if (!early) check(near(p, 0, 255, 0), "a Z texture (replace, Z after texturing) writes depth: " + rgb(p));
        else check(near(p, 255, 0, 0), "a Z texture with the Z test before texturing leaves depth alone: " + rgb(p));
    }
}

void depth_copy(Target& t, Gx& g) {
    // Depth 0.3 of the way: 0x4CCCCC, so Z8 (the high byte) is 0x4C and Z8M (the
    // middle byte) 0xCC. Z8M is what shows the bytes are split: reading the
    // depth image as a colour gets the high byte about right by itself.
    const uint32_t z = uint32_t(0.3 * 16777215.0);
    struct Case { uint32_t fmt4; const char* name; int want; };
    const Case cases[] = {{1, "Z8 (the high byte)", int(z >> 16)}, {3, "Z8M (the middle byte)", int((z >> 8) & 255)}};
    for (const Case& k : cases) {
        quad(g, 0, 0, 640, 528, -0.3f, 0, 0, 0);
        g.BP(0x43, 3);                                    // Z24: the copy reads depth
        g.BP(0x49, 0), g.BP(0x4A, 63u | (63u << 10));
        g.BP(0x4B, kCopyTex >> 5), g.BP(0x4D, 64 / 32);
        const uint32_t cmd = k.fmt4 << 3;                 // texture copy: R8 (8) or G8 (9)
        g.BP(0x52, cmd);
        gx::record_copy(g.regs(), cmd);
        g.BP(0x43, 0);
        g.texture(kCopyTex, 64, 64, 1);                   // sampled as I8
        g.color_from(8, 4);                               // texture colour
        quad(g, 0, 0, 640, 528, -0.1f, 255, 255, 255, true);
        g.no_texture();
        g.color_from(10, 5);
        const auto px = t.finish(g);
        const uint8_t* p = at(px, 320, 264);
        char want[8];
        std::snprintf(want, sizeof want, "0x%02X", k.want);
        check(near(p, k.want, k.want, k.want, 2), std::string("an EFB copy of depth as ") + k.name + " is " + want + ": " + rgb(p));
    }
}

// An EFB copy is drawn from while the memory under it holds what it did then (the copy itself
// isn't written there): the CPU writing past its first 4 KB, the texture is drawn from memory.
void copy_memory_rewritten(Target& t, Gx& g) {
    uint8_t* const m = rt::guest_ptr(0x80000000u | kCopyTex);
    std::memset(m, 0x20, 128 * 128);
    quad(g, 0, 0, 640, 528, -0.3f, 0, 0, 0);
    g.BP(0x43, 3);                                        // Z24: a Z8 copy, 0x4C, at 128x128 I8 (16 KB)
    g.BP(0x49, 0), g.BP(0x4A, 127u | (127u << 10));
    g.BP(0x4B, kCopyTex >> 5), g.BP(0x4D, 128 / 32);
    g.BP(0x52, 1u << 3);
    gx::record_copy(g.regs(), 1u << 3);
    g.BP(0x43, 0);
    const auto drawn = [&] {
        g.texture(kCopyTex, 128, 128, 1);
        g.color_from(8, 4);
        quad(g, 0, 0, 640, 528, -0.1f, 255, 255, 255, true);
        g.no_texture();
        g.color_from(10, 5);
        return t.finish(g);
    };
    const auto copied = drawn();
    std::memset(m + 8192, 0xFF, 8192);                    // the copy's lower half, by the CPU
    const auto rewritten = drawn();
    check(near(at(copied, 320, 400), 0x4C, 0x4C, 0x4C) && near(at(rewritten, 320, 100), 0x20, 0x20, 0x20) &&
              near(at(rewritten, 320, 400), 255, 255, 255),
          "a copy's memory rewritten past its first 4 KB is drawn as written: " + rgb(at(copied, 320, 400)) + " then " +
              rgb(at(rewritten, 320, 100)) + " | " + rgb(at(rewritten, 320, 400)));
}

void rg8_gb8(Target& t, Gx& g) {
    for (int gb = 0; gb < 2; ++gb) {
        quad(g, 0, 0, 640, 528, -0.5f, 0x40, 0x80, 0xC0);
        g.BP(0x49, 0), g.BP(0x4A, 63u | (63u << 10));
        g.BP(0x4B, kCopyTex >> 5), g.BP(0x4D, 64 / 16);
        const uint32_t fmt4 = gb ? 9u : 7u;               // RG8 = 11, GB8 = 12: fmt/2 + (fmt & 1) * 8
        const uint32_t cmd = fmt4 << 3;
        g.BP(0x52, cmd);
        gx::record_copy(g.regs(), cmd);
        g.texture(kCopyTex, 64, 64, 3);                   // sampled as IA8
        g.color_from(8, 4);
        quad(g, 0, 0, 640, 528, -0.25f, 255, 255, 255, true);
        g.no_texture();
        g.color_from(10, 5);
        const auto px = t.finish(g);
        const uint8_t* p = at(px, 320, 264);
        const int want = gb ? 0x80 : 0x40;
        check(near(p, want, want, want), std::string(gb ? "GB8" : "RG8") + " copies sample with intensity from " +
                                             (gb ? "green" : "red") + ": " + rgb(p));
    }
}

// ---- through the command decoder (gpu.cpp): commands as bytes, as the game's
// GX and J3D write them to the pipe.
struct Stream {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint32_t v) { b.push_back(uint8_t(v >> 8)), b.push_back(uint8_t(v)); }
    void u32(uint32_t v) { put_be32(b, v); }
    void bp(uint32_t reg, uint32_t v) { u8(0x61), u32((reg << 24) | (v & 0xFFFFFFu)); }
    void cp(uint32_t reg, uint32_t v) { u8(0x08), u8(uint8_t(reg)), u32(v); }
    void xf(uint32_t address, std::initializer_list<uint32_t> words) {
        u8(0x10), u32((uint32_t(words.size() - 1) << 16) | address);
        for (uint32_t w : words) u32(w);
    }
    void xff(uint32_t address, std::initializer_list<float> words) {
        u8(0x10), u32((uint32_t(words.size() - 1) << 16) | address);
        for (float w : words) u32(f2u(w));
    }
    void call(uint32_t physical, uint32_t bytes) { u8(0x40), u32(physical), u32(bytes); }
    // A position matrix load with its tag and view, as mtxtag.cpp's loaders make them.
    static inline uint64_t sent = 0;  // bytes given to the decoder so far, by every Stream
    void tagged(uint32_t address, const float mv[12], uint32_t tag, const float view[12], uint8_t context = 0) {
        billy::tag_matrix_at(sent + b.size(), tag, view, 0, context);
        u8(0x10), u32((11u << 16) | address);
        for (int i = 0; i < 12; ++i) u32(f2u(mv[i]));
    }
    // The viewport and scissor of a w x h rectangle at (x, y), with an orthographic projection over it in pixels.
    void port(float x, float y, float w, float h) {
        xff(0x101A, {w / 2, -h / 2, 16777215.0f, 342.0f + x + w / 2, 342.0f + y + h / 2, 16777215.0f});
        xff(0x1020, {2.0f / w, -1.0f, 2.0f / -h, 1.0f, -1.0f, -1.0f});
        xf(0x1026, {1});
        bp(0x20, (342u + uint32_t(y)) | ((342u + uint32_t(x)) << 12));
        bp(0x21, (342u + uint32_t(y + h) - 1) | ((342u + uint32_t(x + w) - 1) << 12));
        bp(0x59, (342u >> 1) | ((342u >> 1) << 10));
    }
    // Gx::setup's state, as commands.
    void setup() {
        bp(0x00, 1u << 4);
        port(0, 0, 640, 528);
        xff(0x0000, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});            // position matrix 0: identity
        xff(30 * 4, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});            // texture matrix 30: identity
        cp(0x30, 30u << 6), cp(0x40, 0);
        xf(0x1009, {1}), xf(0x100E, {1}), xf(0x1010, {1}), xf(0x103F, {0});
        bp(0x28, 0);
        bp(0xC0, 10u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        bp(0xC1, (5u << 4) | (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19));
        for (uint32_t s = 0; s < 4; ++s) bp(0xF6 + 2 * s, 0 | (1u << 2)), bp(0xF7 + 2 * s, 2 | (3u << 2));
        bp(0xF3, (7u << 16) | (7u << 19));
        bp(0x40, 1u | (3u << 1) | (1u << 4));
        bp(0x41, 1u << 3);
        bp(0x43, 0);
        bp(0x53, 0x595000), bp(0x54, 0x15);
        bp(0x22, 6u | (6u << 8));
    }
    // Texture map 0 on stage 0 from texture coordinate 0, colour = texture x rasterised.
    void texture(uint32_t address, uint32_t w, uint32_t h, uint32_t format) {
        bp(0x80, 0), bp(0x84, 0);
        bp(0x88, (w - 1) | ((h - 1) << 10) | (format << 20));
        bp(0x94, address >> 5);
        bp(0x30, w - 1), bp(0x31, h - 1);
        xf(0x103F, {1}), xf(0x1040, {5u << 7});
        bp(0x28, 1u << 6);
        bp(0xC0, 15u | (8u << 4) | (10u << 8) | (15u << 12) | (1u << 19));   // a 0, b texc, c rasc, d 0
    }
    // The copy of the w x h EFB to the frame buffer, clearing: the frame's end.
    void end_frame(uint32_t w = 640, uint32_t h = 528) {
        bp(0x4F, 0), bp(0x50, 0), bp(0x51, 0xFFFFFF);
        bp(0x49, 0), bp(0x4A, (w - 1) | ((h - 1) << 10));
        bp(0x4B, kXfb >> 5), bp(0x4D, w / 16), bp(0x4E, 256);
        bp(0x52, (1u << 14) | (1u << 11));
    }
    void send() {
        billy::decode_commands(b.data(), b.size());
        sent += b.size();
        b.clear();
    }
};

// A frame shaped like one of Mario Kart: Double Dash!!'s races (the renderer was written for it
// and seeded here; a Billy Hatcher scene is lighter), from what its models hold (the
// disc's course and kart models: every attribute by a 16-bit index, positions
// as floats, normals and texture coordinates as 16-bit fractions, triangle
// strips of five vertices on average, a display list a shape): per player a
// course of 20 shapes and 25,000 vertices and 48 kart and object shapes of
// 300, each shape with its own material and matrices.
struct RaceFrame {
    static constexpr uint32_t kLists = 0x00800000u, kPos = 0x00A00000u, kNrm = 0x00A40000u, kCol = 0x00A80000u, kUv = 0x00AC0000u,
                              kTex = 0x00B00000u;
    static constexpr uint32_t kElements = 4096, kTextures = 16;
    struct List {
        uint32_t at, bytes;
    };
    std::vector<List> course, karts;
    uint32_t next = kLists;
    uint8_t* mem(uint32_t physical) { return rt::guest_ptr(0x80000000u | physical); }
    void be32(uint32_t physical, uint32_t v) {
        uint8_t* p = mem(physical);
        p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
    }
    // A display list of `strips` strips of `each` vertices, three 16-bit indices a vertex.
    List list(uint32_t strips, uint32_t each, uint32_t seed) {
        const uint32_t at = next;
        uint8_t* p = mem(at);
        uint32_t n = 0, x = seed * 2654435761u + 1;
        for (uint32_t s = 0; s < strips; ++s) {
            p[n++] = 0x98, p[n++] = uint8_t(each >> 8), p[n++] = uint8_t(each);
            x = x * 1664525u + 1013904223u;
            const uint32_t base = (x >> 8) % (kElements - 2 * each);
            for (uint32_t v = 0; v < each; ++v)
                for (int a = 0; a < 3; ++a) p[n++] = uint8_t((base + v) >> 8), p[n++] = uint8_t(base + v);
        }
        while (n % 32) p[n++] = 0;
        next += n;
        return {at, n};
    }
    explicit RaceFrame(uint32_t each = 5) {
        // The arrays: positions in a grid of small triangles over the picture, so strips cover a few pixels each.
        for (uint32_t i = 0; i < kElements; ++i) {
            const float x = float((i * 37u) % 600u) + ((i & 1) ? 6.0f : 0.0f), y = float((i * 91u) % 440u) + ((i & 2) ? 6.0f : 0.0f);
            be32(kPos + 12 * i, f2u(x)), be32(kPos + 12 * i + 4, f2u(y)), be32(kPos + 12 * i + 8, f2u(-0.5f - float(i % 100) / 400.0f));
            uint8_t* nr = mem(kNrm + 6 * i);
            nr[0] = 0, nr[1] = 0, nr[2] = 0, nr[3] = 0, nr[4] = 0x40, nr[5] = 0;
            be32(kCol + 4 * i, 0x80C0FFFFu ^ (i * 0x01010100u));
            uint8_t* uv = mem(kUv + 4 * i);
            uv[0] = uint8_t(i >> 4), uv[1] = uint8_t(i << 4), uv[2] = uint8_t(i >> 6), uv[3] = uint8_t(i << 2);
        }
        for (uint32_t t = 0; t < kTextures; ++t)
            for (uint32_t i = 0; i < 64 * 64; ++i) mem(kTex + t * 4096)[i] = uint8_t(i * (t + 3) + (i >> 6) * 5);
        for (uint32_t s = 0; s < 20; ++s) course.push_back(list(1250 / each, each, s));
        for (uint32_t s = 0; s < 48; ++s) karts.push_back(list(300 / each, each, 100 + s));
    }
    // One player's view into `rect` (x, y, w, h).
    void view(Stream& st, const float rect[4], uint32_t frame) {
        st.port(rect[0], rect[1], rect[2], rect[3]);
        // A perspective projection that lands the arrays' pixel coordinates where the orthographic
        // one did, for points ten units ahead (flat drawing isn't blended between frames).
        st.xff(0x1020, {20.0f / rect[2], 1.0f, -20.0f / rect[3], -1.0f, -1.0f / 99.0f, -100.0f / 99.0f});
        st.xf(0x1026, {0});
        const float camera[12] = {1, 0, 0, rect[0] + 0.25f * float(frame % 4), 0, 1, 0, rect[1], 0, 0, 1, 0};
        st.cp(0xA0, kPos), st.cp(0xB0, 12), st.cp(0xA1, kNrm), st.cp(0xB1, 6), st.cp(0xA2, kCol), st.cp(0xB2, 4);
        st.cp(0xA4, kUv), st.cp(0xB4, 4);
        const float sx = rect[2] / 608.0f, sy = rect[3] / 448.0f;
        uint32_t material = 0;
        const auto shape = [&](const List& l, bool lit) {
            // The material: its texture, a konstant and a TEV colour; then the shape's matrices and format.
            st.texture(kTex + (material % kTextures) * 4096, 64, 64, 1);
            st.bp(0xE0, (material * 7) & 0xFF), st.bp(0xE1, (material * 13) & 0xFF);
            st.bp(0xF3, (7u << 16) | (7u << 19) | (material & 0xFF));
            const float mv[12] = {sx, 0, 0, float(material % 8 + frame % 4), 0, sy, 0, float(material % 5), 0, 0, 1, -10};
            st.tagged(0x0000, mv, 0x80300000u + 64 * material, camera);
            st.xff(0x0400, {1, 0, 0, 0, 1, 0, 0, 0, 1});
            st.cp(0x50, lit ? (3u << 9) | (3u << 11) : (3u << 9) | (3u << 13));
            st.cp(0x60, 3u);
            st.cp(0x70, 1u | (4u << 1) | (3u << 10) | (1u << 13) | (5u << 14) | (1u << 21) | (3u << 22) | (8u << 25));
            st.call(l.at, l.bytes);
            ++material;
        };
        for (const List& l : course) shape(l, false);
        for (const List& l : karts) shape(l, true);
    }
    void frame(Stream& st, unsigned players, uint32_t n) {
        static constexpr float kRects[3][4][4] = {{{0, 0, 608, 448}},
                                                  {{0, 0, 608, 224}, {0, 224, 608, 224}},
                                                  {{0, 0, 304, 224}, {304, 0, 304, 224}, {0, 224, 304, 224}, {304, 224, 304, 224}}};
        const unsigned layout = players == 1 ? 0 : players == 2 ? 1 : 2;
        st.bp(0x66, 0);  // GXInvalidateTexAll, as the game's frames begin
        for (unsigned p = 0; p < players; ++p) view(st, kRects[layout][p], n);
        st.end_frame(608, 448);
    }
};

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// ---- scenarios through the decoder: what GX games' code and models do, most of them first met in
// Mario Kart: Double Dash!! (whose renderer this is; its docs/graphics.md)

// Direct vertices as Gx's draw(): position xyz f32, colour RGBA8, and with `tex` s,t f32.
void stream_format(Stream& st, bool tex) {
    st.cp(0x50, (1u << 9) | (1u << 13)), st.cp(0x60, tex ? 1u : 0u);
    st.cp(0x70, 1u | (4u << 1) | (5u << 14) | (1u << 21) | (4u << 22));
}
void stream_quad(Stream& st, float x0, float y0, float x1, float y1, float z, uint32_t rgba, bool tex = false, float s1 = 1, float t1 = 1) {
    stream_format(st, tex);
    st.u8(0x80), st.u16(4);
    const float xy[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}, uv[4][2] = {{0, 0}, {s1, 0}, {s1, t1}, {0, t1}};
    for (int i = 0; i < 4; ++i) {
        st.u32(f2u(xy[i][0])), st.u32(f2u(xy[i][1])), st.u32(f2u(z)), st.u32(rgba);
        if (tex) st.u32(f2u(uv[i][0])), st.u32(f2u(uv[i][1]));
    }
}
// Every scenario starts from setup()'s state, whatever the one before left.
void stream_begin(Stream& st) {
    gx::state_changed();
    st.setup();
    st.xf(0x103F, {0});
    st.bp(0xF4, 0), st.bp(0xF5, 0), st.bp(0x42, 0);
}
uint8_t* guest(uint32_t physical) { return rt::guest_ptr(0x80000000u | physical); }

// A model's display list as J3D's are: strips, a fan and quads of 16-bit
// indices, one after another with no state between them. They become one
// draw, and with culling on show whole or not at all (a joined strip's
// triangles wind as GX's).
void joined_primitives(Target& t, Stream& st) {
    constexpr uint32_t kList = 0x00900000u, kPos = 0x00910000u, kCol = 0x00920000u;
    // A grid of points from (20, 100), 50 apart across and 100 down: column c, row r is element 3 * c + r.
    for (uint32_t c = 0; c < 12; ++c)
        for (uint32_t r = 0; r < 3; ++r) {
            const float p[3] = {20.0f + 50.0f * float(c), 100.0f + 100.0f * float(r), -0.5f};
            for (int k = 0; k < 3; ++k) {
                const uint32_t v = f2u(p[k]);
                uint8_t* m = guest(kPos + 12 * (3 * c + r) + 4 * k);
                m[0] = uint8_t(v >> 24), m[1] = uint8_t(v >> 16), m[2] = uint8_t(v >> 8), m[3] = uint8_t(v);
            }
        }
    std::memset(guest(kCol), 255, 4);
    std::vector<uint8_t> dl;
    const auto prim = [&](uint8_t op, std::initializer_list<uint32_t> elements) {
        dl.push_back(op), dl.push_back(0), dl.push_back(uint8_t(elements.size()));
        for (uint32_t e : elements) dl.insert(dl.end(), {uint8_t(e >> 8), uint8_t(e), 0, 0});  // position, colour 0
    };
    // Rows 0-1, columns 0-4 as two strips; columns 4-6 as a fan; columns 6-8 as two quads; then
    // rows 1-2, columns 0-2 as a triangle list. All wound alike (clockwise on screen).
    prim(0x98, {0, 1, 3, 4, 6, 7});
    prim(0x98, {6, 7, 9, 10, 12, 13});
    prim(0xA0, {12, 13, 16, 19, 18, 15});
    prim(0x80, {18, 19, 22, 21, 21, 22, 25, 24});
    prim(0x90, {1, 2, 4, 4, 2, 5, 4, 5, 7, 7, 5, 8});
    while (dl.size() % 32) dl.push_back(0);
    std::memcpy(guest(kList), dl.data(), dl.size());
    int shown[3] = {};
    size_t draws = 0;
    for (unsigned cull = 0; cull < 3; ++cull) {
        stream_begin(st);
        st.bp(0x00, (1u << 4) | (cull << 14));
        st.cp(0x50, (3u << 9) | (3u << 13)), st.cp(0x60, 0), st.cp(0x70, 1u | (4u << 1) | (5u << 14));
        st.cp(0xA0, kPos), st.cp(0xB0, 12), st.cp(0xA2, kCol), st.cp(0xB2, 4);
        st.call(kList, uint32_t(dl.size()));
        st.end_frame();
        st.send();
        const auto px = t.shown();
        draws = t.last_draws;
        shown[cull] = lit(px, 20, 100, 420, 200) + lit(px, 20, 200, 120, 300);
    }
    const int all = 400 * 100 + 100 * 100;
    check(draws == 1, "a display list's primitives with one state are one draw: " + std::to_string(draws));
    check(std::abs(shown[0] - all) <= 600, "strips, a fan, quads and a list from 16-bit indices cover their area: " + std::to_string(shown[0]) +
                                               " of " + std::to_string(all));
    const bool one_way = (std::abs(shown[1] - all) <= 600 && shown[2] == 0) || (std::abs(shown[2] - all) <= 600 && shown[1] == 0);
    check(one_way, "culling keeps or drops all of the joined primitives: back " + std::to_string(shown[1]) + ", front " +
                       std::to_string(shown[2]));
}

// JFWDisplay::clearEfb, each frame of Mario Kart: a quad with a 4x4 Z24X8 texture of 0x00FFFFFF as a
// Z texture (replace), the Z test after texturing and always passing, a constant destination alpha.
// It must reset the depth to far whatever its own vertices' depth is.
void clear_by_z_texture(Target& t, Stream& st) {
    constexpr uint32_t kZ = 0x00930000u;
    for (uint32_t i = 0; i < 64; ++i) guest(kZ)[i] = (i % 4) ? 0xFF : 0x00;
    stream_begin(st);
    st.bp(0x43, 1), st.bp(0x41, (1u << 3) | (1u << 4));           // RGBA6_Z24, colour and alpha updates
    stream_quad(st, 0, 0, 640, 528, -0.01f, 0xFF0000FFu);         // red, nearly at the near plane
    st.texture(kZ, 4, 4, 6);
    st.bp(0xC0, 10u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));  // the rasterised colour all the same
    st.bp(0xF4, 0), st.bp(0xF5, 2u | (2u << 2));                  // Z texture: 24 bits, replace
    st.bp(0x40, 1u | (7u << 1) | (1u << 4));                      // Z: always, updates
    st.bp(0x42, 0x40u | (1u << 8));                               // destination alpha 0x40
    stream_quad(st, 0, 0, 640, 528, -0.01f, 0x000000FFu, true);   // the clear: black
    st.bp(0xF5, 0), st.bp(0x42, 0), st.bp(0x40, 1u | (3u << 1) | (1u << 4));
    st.xf(0x103F, {0}), st.bp(0x28, 0);
    stream_quad(st, 0, 0, 320, 528, -0.9f, 0x00FF00FFu);          // green, far: shows only if the depth was reset
    // The EFB's alpha, as Mario Kart's shadows and ghosts read it: an A8 copy at half scale, drawn as a texture.
    st.bp(0x49, 0), st.bp(0x4A, 63u | (63u << 10)), st.bp(0x4B, kCopyTex >> 5), st.bp(0x4D, 32 / 32);
    st.bp(0x49, 400u | (100u << 10));
    st.bp(0x52, (14u << 3) | (1u << 9));
    st.texture(kCopyTex, 32, 32, 1);
    st.bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
    stream_quad(st, 400, 300, 500, 400, -0.95f, 0xFFFFFFFFu, true);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    check(near(at(px, 100, 264), 0, 255, 0), "the game's EFB clear (a Z24X8 Z texture, replace, Z always) resets the depth: " + rgb(at(px, 100, 264)));
    check(near(at(px, 350, 100), 0, 0, 0), "... and writes its colour: " + rgb(at(px, 350, 100)));
    // 0x40 in six bits is 16, which reads back as 0x41.
    check(near(at(px, 450, 350), 0x41, 0x41, 0x41, 3), "a constant destination alpha reaches an A8 copy at half scale (0x41): " + rgb(at(px, 450, 350)));
}

// Depth copies with Mario Kart's deflicker weights set, as they are all frame
// (half the line above, half the line): Z16 at half scale, sampled as IA8
// (the heat shimmer), and 2x2 pixels as Z24X8 that the CPU reads (the
// players' marks, the lens flare). The top of the picture is at depth
// 0x3FFFFF, the rest at 0x4CCCCC; just below the edge a copy must hold the
// lower depth's own bytes, not a blend.
void depth_copies(Target& t, Stream& st) {
    constexpr uint32_t kZTile = 0x00940000u;
    std::memset(guest(kZTile), 0xFF, 64);
    stream_begin(st);
    st.bp(0x53, 32u | (32u << 12)), st.bp(0x54, 0);
    stream_quad(st, 0, 0, 640, 200, -0.25f, 0x000000FFu);
    stream_quad(st, 0, 200, 640, 528, -0.3f, 0x000000FFu);
    st.bp(0x43, 3);                                               // as GXCopyTex does for a Z format
    st.bp(0x49, 0u | (200u << 10)), st.bp(0x4A, 63u | (63u << 10)), st.bp(0x4B, kCopyTex >> 5), st.bp(0x4D, 32 / 16);
    st.bp(0x52, (6u << 3) | (1u << 9));                           // Z16, half scale
    st.bp(0x49, 100u | (200u << 10)), st.bp(0x4A, 1u | (1u << 10)), st.bp(0x4B, kZTile >> 5), st.bp(0x4D, 1);
    st.bp(0x52, 12u << 3);                                        // Z24X8, 2x2
    st.bp(0x43, 0);
    st.texture(kCopyTex, 32, 32, 3);
    st.bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));  // the texture's colour
    stream_quad(st, 0, 0, 320, 528, -0.1f, 0xFFFFFFFFu, true, 1.0f, 1.0f / 32.0f);  // its first line
    st.bp(0xC0, 9u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));  // the texture's alpha
    stream_quad(st, 320, 0, 640, 528, -0.1f, 0xFFFFFFFFu, true, 1.0f, 1.0f / 32.0f);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    t.renderer.finish_copies();
    const uint8_t* i = at(px, 160, 264), *a = at(px, 480, 264);
    check(near(i, 0xCC, 0xCC, 0xCC, 1), "a Z16 copy's intensity is the depth's middle byte, unfiltered (204): " + rgb(i));
    check(near(a, 0x4C, 0x4C, 0x4C, 1), "... and its alpha the high byte (76): " + rgb(a));
    const uint8_t* m = guest(kZTile);
    char got[40];
    std::snprintf(got, sizeof got, "%02X %02X %02X", m[1], m[32], m[33]);
    check(m[1] == 0x4C && m[32] == 0xCC && std::abs(int(m[33]) - 0xCC) <= 1 && m[3] == 0x4C && m[9] == 0x4C && m[4] == 0xFF,
          std::string("a 2x2 Z24X8 copy reaches guest memory for the CPU (4C CC CC): ") + got);
}

// The Z the CPU reads, on time (ZCaptureNode::getZValue, texture.hpp's await_cpu_copy): the
// renderer runs on a thread of its own, as in the game, and starts late; the game's read,
// made straight after the frame is handed over, waits until the copy is in memory, and finds
// the frame's own depth there, not what the memory held. The order is what's checked: the
// renderer is held until the frame has been handed over and memory still holds the old bytes,
// then let go; the read's limit is a hang guard of 30 s, not the game's quarter second, so a
// loaded or slow machine (validation layers, a software GPU) can't fail it.
void z_on_time(Target& t, Stream& st) {
    constexpr uint32_t kZTile = 0x00990000u;
    constexpr uint64_t kHangGuard = 30'000'000'000ull;
    std::memset(guest(kZTile), 0xFF, 64);
    std::atomic<bool> stop{false}, go{false};
    std::thread drawer([&] {
        while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // (late: the read is waiting by then)
        while (!stop.load())
            if (auto f = gx::next_frame(1)) {
                t.renderer.render(*f);
                gx::recycle_frame(std::move(f));
            }
    });
    stream_begin(st);
    stream_quad(st, 0, 0, 640, 528, -0.3f, 0x000000FFu);           // depth 0x4CCCCC
    st.bp(0x43, 3);
    st.bp(0x49, 100u | (200u << 10)), st.bp(0x4A, 1u | (1u << 10)), st.bp(0x4B, kZTile >> 5), st.bp(0x4D, 1);
    st.bp(0x52, 12u << 3);                                          // Z24X8, 2x2
    st.bp(0x43, 0);
    stream_quad(st, 0, 0, 640, 528, -0.6f, 0x000000FFu);           // after the copy: not in it
    st.end_frame();
    st.send();
    const uint8_t* m = guest(kZTile);
    const bool untouched = m[1] == 0xFF && m[32] == 0xFF && m[33] == 0xFF;  // (nothing draws yet)
    const uint64_t t0 = gx::now_ns();
    go.store(true);
    const bool answered = gx::await_cpu_copy(kZTile, kHangGuard);
    const double waited = double(gx::now_ns() - t0) / 1e6;
    char got[64];
    std::snprintf(got, sizeof got, "%02X %02X %02X after %.0f ms", m[1], m[32], m[33], waited);
    check(untouched && answered && m[1] == 0x4C && m[32] == 0xCC && std::abs(int(m[33]) - 0xCC) <= 1,
          std::string("the game's read of a 2x2 Z copy waits for it and finds the frame's depth (4C CC CC): ") + got +
              (untouched ? "" : " (memory changed before the renderer ran)"));
    stop.store(true);
    drawer.join();
    check(gx::await_cpu_copy(kZTile), "... and a read with nothing on its way doesn't wait");
}

// A copy for the CPU that half scale leaves without a pixel (1x1 halved): nothing to copy back
// (Vulkan takes no copy of no regions), nothing written, and a read of it doesn't wait.
void empty_cpu_copy(Target& t, Stream& st) {
    constexpr uint32_t kZTile = 0x00992000u;
    std::memset(guest(kZTile), 0xAB, 64);
    stream_begin(st);
    stream_quad(st, 0, 0, 640, 528, -0.3f, 0x000000FFu);
    st.bp(0x43, 3);
    st.bp(0x49, 100u | (200u << 10)), st.bp(0x4A, 0), st.bp(0x4B, kZTile >> 5), st.bp(0x4D, 1);
    st.bp(0x52, (12u << 3) | (1u << 9));  // Z24X8, 1x1 at half scale
    st.bp(0x43, 0);
    st.end_frame();
    st.send();
    t.shown();
    t.renderer.finish_copies();
    const uint8_t* m = guest(kZTile);
    check(gx::await_cpu_copy(kZTile) && m[0] == 0xAB && m[1] == 0xAB && m[63] == 0xAB,
          "a 1x1 copy for the CPU at half scale writes nothing and isn't waited for");
}

// The EFB's depth as the CPU peeks it (GXPeekZ, texture.hpp's peek_z): once the game has peeked,
// a frame keeps its depth at its draw sync token (what was drawn after it isn't in it), and the
// CPU reads it at console pixels whatever the scale and widening, in GX's 24 bits.
void z_peeks(Target& t, Stream& st) {
    uint32_t z = 0;
    gx::peek_z(0, 0, z);  // (the first peek: frames keep their depth from now on)
    struct Case { unsigned scale; float times; };
    for (const Case k : {Case{1, 1.0f}, Case{2, 1.5f}}) {
        t.renderer.request_scale(k.scale), t.renderer.request_widening(k.times);
        stream_begin(st);
        stream_quad(st, 0, 0, 320, 528, -0.3f, 0x000000FFu);       // depth 0x4CCCCC
        stream_quad(st, 320, 0, 640, 528, -0.6f, 0x000000FFu);     // 0x999999
        st.bp(0x48, 0x1234);                                       // GXSetDrawSync
        st.bp(0x47, 0x1234);
        stream_quad(st, 0, 0, 640, 528, -0.1f, 0x000000FFu);       // after the token: not kept
        st.end_frame();
        st.send();
        t.shown();
        t.renderer.finish_copies();
        uint32_t left = 0, right = 0, edge = 0, past = 0;
        const bool kept = gx::peek_z(160, 264, left) && gx::peek_z(480, 264, right) && gx::peek_z(319, 527, edge) && gx::peek_z(320, 0, past);
        char got[96];
        std::snprintf(got, sizeof got, "%06X %06X %06X %06X at %ux, %.1f wide", left, right, edge, past, k.scale, double(k.times));
        const auto close = [](uint32_t v, uint32_t want) { return std::abs(int(v) - int(want)) <= 2; };
        check(kept && close(left, 0x4CCCCC) && close(right, 0x999999) && close(edge, 0x4CCCCC) && close(past, 0x999999),
              std::string("the CPU peeks the depth a frame kept at its draw sync (4CCCCC 999999 4CCCCC 999999): ") + got);
    }
    t.renderer.request_scale(1), t.renderer.request_widening(1.0f);
}

// GX's constant destination alpha (BP 0x42) beside a blend by the pixel's own alpha: the colour
// is blended by the TEV's alpha, the alpha written is the constant, and only where the draw
// wrote its colour (not where the depth test or the alpha test dropped it). With dual-source
// blending one pass does it; without (`how`: a GPU like the Pi 4's), a second pass by stencil.
// Red at the back, then a blue bar in front over the top, then a green quad over everything
// behind it: TEV alpha 0x80 on the left half, 0 on the right (the alpha test drops it), the
// constant 0x40. The EFB's alpha is read through A8 copies drawn as intensity at the bottom.
void constant_alpha(Target& t, Stream& st, const char* how, uint32_t copies = kCopyTex) {  // (copies: a renderer's own addresses)
    stream_begin(st);
    st.bp(0x43, 1), st.bp(0x41, (1u << 3) | (1u << 4));                   // RGBA6_Z24, colour and alpha, no blending
    stream_quad(st, 0, 0, 640, 528, -0.9f, 0xFF0000FFu);                  // red, alpha 0xFF
    stream_quad(st, 0, 0, 640, 100, -0.2f, 0x0000FFFFu);                  // blue, nearer, alpha 0xFF
    st.bp(0x41, 1u | (1u << 3) | (1u << 4) | (5u << 5) | (4u << 8));      // blend: source alpha, inverse source alpha
    st.bp(0x42, 0x40u | (1u << 8));                                       // constant alpha 0x40
    st.bp(0xF3, 0x10u | (4u << 16) | (7u << 19));                         // alpha test: greater than 0x10
    stream_quad(st, 0, 0, 320, 528, -0.5f, 0x00FF0080u);
    stream_quad(st, 320, 0, 640, 528, -0.5f, 0x00FF0000u);
    st.bp(0x42, 0), st.bp(0xF3, (7u << 16) | (7u << 19)), st.bp(0x41, (1u << 3) | (1u << 4));
    constexpr uint32_t kAt[3][2] = {{100, 200}, {400, 200}, {100, 20}};   // left, right, under the bar
    for (uint32_t i = 0; i < 3; ++i) {
        st.bp(0x49, kAt[i][0] | (kAt[i][1] << 10)), st.bp(0x4A, 63u | (63u << 10)), st.bp(0x4B, (copies + 0x1000 * i) >> 5), st.bp(0x4D, 1);
        st.bp(0x52, (14u << 3) | (1u << 9));                              // A8, half scale
    }
    st.bp(0x40, 1u | (7u << 1) | (1u << 4));
    for (uint32_t i = 0; i < 3; ++i) {
        st.texture(copies + 0x1000 * i, 32, 32, 1);
        st.bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        stream_quad(st, 20.0f + 120.0f * float(i), 450, 80.0f + 120.0f * float(i), 500, -0.01f, 0xFFFFFFFFu, true);
    }
    st.end_frame();
    st.send();
    const auto px = t.shown();
    const uint8_t *left = at(px, 150, 300), *right = at(px, 450, 300), *top = at(px, 150, 50);
    check(near(left, 125, 129, 0, 8) && near(right, 255, 0, 0) && near(top, 0, 0, 255),
          std::string(how) + ": a blend by the TEV's alpha under a constant alpha blends by the TEV's (125,129,0): " + rgb(left) + " | dropped " +
              rgb(right) + " | behind " + rgb(top));
    const uint8_t *a_left = at(px, 50, 475), *a_right = at(px, 170, 475), *a_top = at(px, 290, 475);
    check(near(a_left, 0x41, 0x41, 0x41, 3) && near(a_right, 255, 255, 255, 3) && near(a_top, 255, 255, 255, 3),
          std::string(how) + ": ... and writes the constant alpha (0x41) only where it drew: " + rgb(a_left) + " | dropped by the alpha test " +
              rgb(a_right) + " | by the depth test " + rgb(a_top));
}

// A frame buffer the CPU writes (JUTDirectPrint, JUTException's crash screen: the GPU stopped,
// pixels straight into memory): once copies to it have stopped for a tenth of a second and its
// memory isn't what it was, VI's frame buffer in memory is the picture (Renderer::cpu_wrote_xfb);
// while copies come, or the memory is untouched, the copy's.
void cpu_frame_buffer(Target& t, Stream& st) {
    const auto frame = [&] {
        stream_begin(st);
        stream_quad(st, 0, 0, 640, 528, -0.5f, 0x408020FFu);
        st.end_frame();
        st.send();
        t.shown();
    };
    const auto wait = [] { std::this_thread::sleep_for(std::chrono::milliseconds(120)); };
    frame();
    const bool copying = t.renderer.cpu_wrote_xfb(kXfb);
    wait();
    const bool untouched = t.renderer.cpu_wrote_xfb(kXfb);
    for (uint32_t i = 0; i < 64; ++i) guest(kXfb + 20000)[i] ^= 0xFF;  // a few pixels of text
    const bool written = t.renderer.cpu_wrote_xfb(kXfb);
    frame();
    const bool again = t.renderer.cpu_wrote_xfb(kXfb);
    wait();
    const bool settled = t.renderer.cpu_wrote_xfb(kXfb);
    check(!copying && !untouched && written && !again && !settled,
          std::string("a frame buffer the CPU wrote once copies stopped is shown from memory: ") + (copying ? "copying " : "") +
              (untouched ? "untouched " : "") + (written ? "" : "not-seen ") + (again ? "again " : "") + (settled ? "settled" : ""));
}

// Four players: each view's viewport and scissor take a quarter of the 608x448
// picture, and a quad larger than the view stays inside it.
void split_screen(Target& t, Stream& st) {
    stream_begin(st);
    static constexpr uint32_t kColors[4] = {0xFF0000FFu, 0x00FF00FFu, 0x0000FFFFu, 0xFFFF00FFu};
    for (unsigned p = 0; p < 4; ++p) {
        st.port(float(p % 2) * 304.0f, float(p / 2) * 224.0f, 304, 224);
        stream_quad(st, -50, -50, 400, 300, -0.5f, kColors[p]);
    }
    st.end_frame();
    st.send();
    const auto px = t.shown();
    const bool ok = near(at(px, 303, 223), 255, 0, 0) && near(at(px, 304, 223), 0, 255, 0) && near(at(px, 303, 224), 0, 0, 255) &&
                    near(at(px, 304, 224), 255, 255, 0) && near(at(px, 0, 0), 255, 0, 0) && near(at(px, 607, 447), 255, 255, 0) &&
                    near(at(px, 608, 100), 0, 0, 0) && near(at(px, 100, 448), 0, 0, 0);
    check(ok, "four views meet at the middle of 608x448 and stay inside it: " + rgb(at(px, 303, 223)) + " | " + rgb(at(px, 304, 223)) +
                  " | " + rgb(at(px, 303, 224)) + " | " + rgb(at(px, 304, 224)));
}

// XF's viewport left wild (not a number, or millions of pixels across: past what a device's viewport
// can be): the draw is skipped, as one with an empty viewport, and the draws around it are as ever.
void wild_viewports(Target& t, Stream& st) {
    stream_begin(st);
    st.port(0, 0, 640, 528);
    stream_quad(st, 0, 0, 640, 528, -0.5f, 0xFF0000FFu);
    const float nan = std::numeric_limits<float>::quiet_NaN(), mid_x = 342.0f + 320.0f, mid_y = 342.0f + 264.0f;
    st.xff(0x101A, {nan, -264.0f, 16777215.0f, mid_x, mid_y, 16777215.0f});
    stream_quad(st, 0, 0, 640, 528, -0.4f, 0x00FF00FFu);
    st.xff(0x101A, {320.0f, -264.0f, nan, mid_x, mid_y, nan});  // (the depth range)
    stream_quad(st, 0, 0, 640, 528, -0.4f, 0x00FF00FFu);
    st.xff(0x101A, {5.0e6f, -264.0f, 16777215.0f, mid_x, mid_y, 16777215.0f});
    stream_quad(st, 0, 0, 640, 528, -0.4f, 0x0000FFFFu);
    st.xff(0x101A, {320.0f, -264.0f, 16777215.0f, mid_x - 4.0e6f, mid_y, 16777215.0f});
    stream_quad(st, 0, 0, 640, 528, -0.4f, 0x0000FFFFu);
    st.port(0, 0, 640, 528);
    stream_quad(st, 100, 100, 200, 200, -0.3f, 0xFFFF00FFu);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    const bool ok = near(at(px, 50, 50), 255, 0, 0) && near(at(px, 600, 500), 255, 0, 0) && near(at(px, 320, 264), 255, 0, 0) &&
                    near(at(px, 150, 150), 255, 255, 0);
    check(ok, "a draw with a viewport that's not a number or past the device's is skipped, the others drawn: " + rgb(at(px, 50, 50)) +
                  " | " + rgb(at(px, 320, 264)) + " | " + rgb(at(px, 150, 150)));
}

// J3D loads a shape's matrices by index from its own arrays (commands 0x20 and
// 0x28, which the SDK's API never writes here): a position matrix that moves
// the quad 200 to the right.
void indexed_matrices(Target& t, Stream& st) {
    constexpr uint32_t kMatrices = 0x00950000u;
    const float m[12] = {1, 0, 0, 200, 0, 1, 0, 0, 0, 0, 1, 0};
    for (int i = 0; i < 12; ++i) {
        const uint32_t v = f2u(m[i]);
        uint8_t* p = guest(kMatrices + 48 + 4 * uint32_t(i));     // the array's element 1
        p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
    }
    stream_begin(st);
    st.cp(0xAC, kMatrices), st.cp(0xBC, 48);
    st.u8(0x20), st.u16(1), st.u16(0xB000u | 12u);                // element 1, twelve words to XF 0x00C: matrix 1
    st.cp(0x30, 3u | (30u << 6));                                 // position matrix at row 3
    stream_quad(st, 0, 100, 100, 200, -0.5f, 0xFFFFFFFFu);
    st.cp(0x30, 30u << 6);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    check(lit(px, 200, 100, 300, 200) == 10000 && lit(px, 0, 100, 200, 200) == 0,
          "a position matrix loaded by index from an array moves the quad: " + std::to_string(lit(px, 200, 100, 300, 200)) + " lit of 10000");
}

// The matrix indices of vertices without their own: XF's registers 0x1018 and 0x1019 set them as
// the CP's 0x30 and 0x40 do, the last written of either counting (as Dolphin's XF state has it).
void xf_matrix_indices(Target& t, Stream& st) {
    stream_begin(st);
    st.xff(3 * 4, {1, 0, 0, 200, 0, 1, 0, 0, 0, 0, 1, 0});          // the position matrix at row 3: 200 to the right
    st.xf(0x1018, {3u | (30u << 6)});                               // XF: the position matrix at row 3
    stream_quad(st, 0, 100, 100, 200, -0.5f, 0xFFFFFFFFu);
    st.cp(0x30, 30u << 6);                                          // the CP's again: matrix 0
    stream_quad(st, 0, 300, 100, 400, -0.5f, 0xFFFFFFFFu);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    const int moved = lit(px, 200, 100, 300, 200), stayed = lit(px, 0, 300, 100, 400);
    check(moved == 10000 && lit(px, 0, 100, 200, 200) == 0 && stayed == 10000 && lit(px, 200, 300, 300, 400) == 0,
          "matrix indices written to XF's registers, then to the CP's: the last written is the vertices' (" + std::to_string(moved) + " and " +
              std::to_string(stayed) + " lit of 10000)");
}

// GXSetZCompLoc: with Z compared before texturing a pixel the alpha test drops
// has written its depth all the same (24 of Mario Kart's alpha-tested materials
// are set so); compared after, it hasn't. A green quad that fails its alpha
// test, nearer than the red one drawn next.
void z_before_alpha_test(Target& t, Stream& st) {
    int red[2] = {};
    for (int before = 0; before < 2; ++before) {
        stream_begin(st);
        st.bp(0x43, before ? 1u << 6 : 0u);
        st.bp(0xF3, (0u << 16) | (7u << 19));                      // alpha test: never and always
        stream_quad(st, 0, 0, 640, 528, -0.2f, 0x00FF00FFu);
        st.bp(0xF3, (7u << 16) | (7u << 19));
        stream_quad(st, 0, 0, 640, 528, -0.5f, 0xFF0000FFu);
        st.end_frame();
        st.send();
        const auto px = t.shown();
        red[before] = at(px, 320, 264)[0];
        if (at(px, 320, 264)[1] != 0) red[before] = -1;           // the green was drawn: the alpha test didn't drop it
    }
    check(red[0] == 255 && red[1] == 0, "a pixel dropped by the alpha test writes depth only with Z before texturing: red behind it " +
                                            std::to_string(red[0]) + " after, " + std::to_string(red[1]) + " before");
}

// A texture's LOD bias (a fifth of Mario Kart's course textures have one): drawn one texel a
// pixel, a bias of +1 takes the second level (black here; the first is white).
void lod_bias(Target& t, Stream& st) {
    constexpr uint32_t kMip = 0x00960000u;
    std::memset(guest(kMip), 0xFF, 256), std::memset(guest(kMip + 256), 0x00, 64);  // I8 16x16, then 8x8
    std::memset(guest(kMip + 320), 0x80, 32);                                       // and 4x4 (one 8x4 tile)
    int got[2] = {};
    for (int biased = 0; biased < 2; ++biased) {
        stream_begin(st);
        st.texture(kMip, 16, 16, 1);
        st.bp(0x80, 1u | (1u << 2) | (1u << 5) | (biased ? 32u << 9 : 0u));  // repeat; the nearest level, nearest texel
        st.bp(0x84, 32u << 8);                                            // levels 0 to 2
        st.bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        stream_quad(st, 0, 0, 320, 320, -0.5f, 0xFFFFFFFFu, true, 20.0f, 20.0f);
        st.end_frame();
        st.send();
        // (Off the quad's diagonal: multisampled, the pixels along the edge its two triangles share
        // take their texture coordinates at a covered sample, not the centre, which upsets the
        // level of detail there; one texel a pixel is just where a slip picks the next level.)
        got[biased] = at(t.shown(), 80, 240)[0];
    }
    check(got[0] == 255 && got[1] == 0, "a LOD bias of +1 samples the next mip level (once, not the third): " + std::to_string(got[0]) + " without, " +
                                            std::to_string(got[1]) + " with");
}

// ---- pictures between frames (interp.hpp)

// A perspective projection for the scenes below: x and y of a point ten units ahead reach the
// picture's edge at 5; near 1, far 400 (the cut and jump rules are in shares of the far
// distance: a camera step over 1.56 here is a cut, a model's over 3.1 a jump).
void perspective(Stream& st) {
    st.xff(0x1020, {2.0f, 0.0f, 2.0f, 0.0f, -1.0f / 399.0f, -400.0f / 399.0f});
    st.xf(0x1026, {0});
}
struct Mat {
    float m[12];
};
Mat camera_at(float x) { return {{1, 0, 0, -x, 0, 1, 0, 0, 0, 0, 1, 0}}; }
// A model turned `degrees` about the axis towards the camera, at (x, y) ten units ahead.
Mat model_at(float x, float y, float degrees = 0) {
    const float a = degrees * 3.14159265f / 180.0f, c = std::cos(a), s = std::sin(a);
    return {{c, -s, 0, x, s, c, 0, y, 0, 0, 1, -10}};
}
// A white rectangle (half sizes w, h) drawn with the model matrix under the view, loaded with `tag`.
void object(Stream& st, const Mat& view, const Mat& model, uint32_t tag, float w = 0.25f, float h = 0.25f) {
    Mat mv = model;
    for (int r = 0; r < 3; ++r) mv.m[4 * r + 3] += view.m[4 * r + 3];  // the cameras here only move
    st.tagged(0, mv.m, tag, view.m);
    stream_quad(st, -w, h, w, -h, 0, 0xFFFFFFFFu);
}
// The middle of what is lit in a window, and its extent.
struct Blob {
    double x = 0, y = 0;
    int n = 0, w = 0, h = 0;
};
Blob blob(const std::vector<uint8_t>& px, int x0, int y0, int x1, int y1) {
    Blob b;
    int lx = 1 << 20, hx = -1, ly = 1 << 20, hy = -1;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            if (at(px, x, y)[0] > 128) b.x += x + 0.5, b.y += y + 0.5, ++b.n, lx = std::min(lx, x), hx = std::max(hx, x), ly = std::min(ly, y), hy = std::max(hy, y);
    if (b.n) b.x /= b.n, b.y /= b.n, b.w = hx - lx + 1, b.h = hy - ly + 1;
    return b;
}
std::string num(double v) {
    char s[32];
    std::snprintf(s, sizeof s, "%.1f", v);
    return s;
}

// Two frames, the camera moving 0.4 to the right between them: an object that
// moves, one that turns 170 degrees, one that jumps, one only in the newer
// frame and one only in the older. Screen x of world x under a camera at e:
// 320 + 64 (x - e).
void between_frames(Target& t, Stream& st) {
    const auto frame = [&](int n) {
        stream_begin(st);
        perspective(st);
        const Mat cam = camera_at(n ? 0.4f : 0.0f);
        object(st, cam, model_at(n ? -1.0f : -2.0f, 3.0f), 0x80100000u);              // moves one unit
        object(st, cam, model_at(2.0f, 3.0f, n ? 170.0f : 0.0f), 0x80100040u, 0.5f, 0.05f);  // a bar, turning
        object(st, cam, model_at(n ? 3.0f : -3.0f, -1.5f), 0x80100080u);              // jumps six units
        if (n) object(st, cam, model_at(0.0f, -3.5f), 0x801000C0u);                   // new in the second frame
        else object(st, cam, model_at(3.0f, -3.5f), 0x80100100u);                     // gone from the second
        st.end_frame();
        st.send();
        return t.shown(true);
    };
    const auto a = frame(0), b = frame(1);
    const auto& pc = t.renderer.pairing();
    check(pc.paired == 2 && pc.jumped == 1 && pc.alone == 2 && pc.cuts == 0,
          "matrices pair by tag: " + std::to_string(pc.paired) + " paired, " + std::to_string(pc.jumped) + " jumped, " +
              std::to_string(pc.alone) + " alone (2, 1, 2)");
    const auto one = t.between(1.0f), zero = t.between(0.0f), half = t.between(0.5f);
    check(!one.empty() && one == b, "the picture at phase 1 is the frame's own, pixel for pixel");
    if (half.empty()) return check(false, "no picture between the two frames");
    // At 0.5 the camera is at 0.2. The mover is at -1.5: x = 320 + 64 * -1.7 = 211.2 (the frames: 192 and 230.4).
    const Blob mover = blob(half, 100, 20, 300, 130);
    // (Over 800 pixels as drawn without multisampling; with 2x those half covered at its edges are half white, not lit.)
    check(std::abs(mover.x - 211.2) < 1.0 && mover.n > 700, "half way, a moving object is half way: x " + num(mover.x) + " (211.2)");
    // The bar is 64 pixels long: at 85 degrees it stands (blending the matrices' entries would leave a speck).
    const Blob bar = blob(half, 380, 20, 520, 150);
    check(bar.h > 45 && bar.w < 20 && std::abs(bar.x - (320 + 64 * 1.8)) < 1.5, "half way through a half turn, a bar stands on end: " +
                                                                                   std::to_string(bar.w) + " x " + std::to_string(bar.h) + " at x " + num(bar.x));
    // The jumper is where the newer frame has it (3), seen from 0.2: 499.2. Nothing at the place half way.
    const Blob jumper = blob(half, 420, 300, 600, 400), midway = blob(half, 250, 300, 400, 400);
    check(std::abs(jumper.x - 499.2) < 1.0 && midway.n == 0, "an object that jumps isn't shown half way: x " + num(jumper.x) + " (499.2), " +
                                                                 std::to_string(midway.n) + " pixels in between");
    // The new object stays put in the world (0) under the blended camera: 307.2. The one that left is gone.
    const Blob fresh = blob(half, 200, 420, 420, 528), gone = blob(half, 440, 420, 640, 528);
    check(std::abs(fresh.x - 307.2) < 1.0 && gone.n == 0, "an object new in the frame stands still in the world, one gone from it isn't drawn: x " +
                                                              num(fresh.x) + " (307.2), " + std::to_string(gone.n) + " pixels of the other");
    // Phase 0 with everything paired is the frame before (the same draws, its matrices).
    const auto pair = [&](int n) {
        stream_begin(st);
        perspective(st);
        const Mat cam = camera_at(n ? 0.4f : 0.0f);
        object(st, cam, model_at(n ? -1.0f : -2.0f, 3.0f), 0x80100000u);
        object(st, cam, model_at(2.0f, -2.0f, n ? 50.0f : 0.0f), 0x80100040u, 0.5f, 0.05f);
        st.end_frame();
        st.send();
        return t.shown(true);
    };
    const auto a2 = pair(0);
    pair(1);
    check(t.between(0.0f) == a2, "the picture at phase 0 is the frame before, pixel for pixel");
    (void)a, (void)zero;
    // A cut: the camera 30 units away in a tick. No picture between; the caller shows the frame.
    stream_begin(st);
    perspective(st);
    object(st, camera_at(30.4f), model_at(30.0f, 0.0f), 0x80100000u);
    st.end_frame();
    st.send();
    t.shown(true);
    check(t.between(0.5f).empty() && t.renderer.pairing().cuts == 1, "a camera cut gives no picture between");
}

// The frames held are history only while each follows the last: a frame drawn at the game's own
// rate, a change of the frame rate's mode and a change of the texture filtering each let them go
// (the filtering's destroys the samplers and texture sets the held frame's recorded draws bind),
// and pictures between start again with the second frame held after it. (As Mario Kart: Double
// Dash!! QilinRecomp's.)
void replay_changes(Target& t, Stream& st, bool anisotropy) {
    const auto frame = [&](float x, bool held) {
        stream_begin(st);
        perspective(st);
        object(st, camera_at(0), model_at(x, 0), 0x80100000u);
        st.end_frame();
        st.send();
        t.shown(held);
    };
    frame(0, true), frame(0.2f, true);
    check(!t.between(0.5f).empty(), "two frames held in a row give a picture between");
    frame(0.4f, false);
    check(!t.renderer.held() && t.between(0.5f).empty(), "a frame drawn at the game's own rate lets the frames held go");
    frame(0.6f, true);
    check(t.between(0.5f).empty(), "the first frame held again isn't blended from one before the gap");
    frame(0.8f, true);
    check(!t.between(0.5f).empty(), "the second frame held again gives a picture between");
    t.renderer.discard_held();
    check(!t.renderer.held() && t.between(0.5f).empty(), "a change of mode lets the frames held go before a new one comes");
    frame(1.0f, true), frame(1.2f, true);
    check(!t.between(0.5f).empty(), "pictures between before the LOD bias changes");
    t.renderer.set_lod_bias(-0.5f);
    check(!t.renderer.held() && t.between(0.5f).empty(), "a new LOD bias lets go the frame whose draws bind the old samplers");
    t.renderer.set_lod_bias(0.0f);
    if (anisotropy) {
        frame(1.4f, true), frame(1.6f, true);
        check(!t.between(0.5f).empty(), "pictures between before the filtering changes");
        t.renderer.set_anisotropy(2);
        check(!t.renderer.held() && t.between(0.5f).empty(), "new filtering lets go the frame whose draws bind the old samplers");
        t.renderer.set_anisotropy(1);
    }
    frame(1.8f, true), frame(2.0f, true);
    check(!t.between(0.5f).empty(), "and pictures between come back after it");
}

// Four views of one model (one tag, drawn four times): each view's camera is
// blended by itself, and the one that cuts shows the newer frame's view.
void between_four_views(Target& t, Stream& st) {
    static constexpr float kMove[4] = {0.4f, 0.8f, 3.0f, -0.4f};  // each camera's step; the third's is a cut
    const auto frame = [&](int n) {
        stream_begin(st);
        for (unsigned v = 0; v < 4; ++v) {
            st.port(float(v % 2) * 304.0f, float(v / 2) * 224.0f, 304, 224);
            perspective(st);
            object(st, camera_at(0.001f * float(v) + (n ? kMove[v] : 0.0f)), model_at(0.0f, 0.0f), 0x80200000u);  // (no two cameras alike)
        }
        st.end_frame();
        st.send();
        return t.shown(true);
    };
    frame(0), frame(1), frame(0);                    // (each camera has made a step before the one tested)
    frame(1);
    const auto half = t.between(0.5f);
    bool ok = !half.empty();
    std::string got;
    for (unsigned v = 0; ok && v < 4; ++v) {
        const int x0 = int(v % 2) * 304, y0 = int(v / 2) * 224;
        const Blob b = blob(half, x0, y0, x0 + 304, y0 + 224);
        // A view is 304 wide: 30.4 pixels a unit. Half the step, or all of it for the cut.
        const double want = x0 + 152 - 30.4 * (v == 2 ? kMove[v] : kMove[v] / 2);
        ok = ok && b.n > 100 && std::abs(b.x - want) < 1.0;
        got += num(b.x - x0) + " ";
    }
    check(ok && t.renderer.pairing().cuts == 1, "four views blend each by its own camera, and the one that cuts doesn't: x " + got +
                                                    "(145.9 139.8 60.8 158.1)");
}

// Copies of one model (one tag, one id) drawn in another order in the newer frame, as when one is
// culled or comes into view: each pairs with its own nearest in the frame before, not with the
// one drawn in its place. And the game's 2D through the perspective (its screen-space matrix's
// tag) stays where the newer frame has it while the camera moves.
void between_copies_and_screen(Target& t, Stream& st) {
    const auto frame = [&](int n) {
        stream_begin(st);
        perspective(st);
        const Mat cam = camera_at(n ? 0.4f : 0.0f);
        const Mat left = model_at(n ? -1.8f : -2.0f, 2.0f), right = model_at(n ? 2.2f : 2.0f, 2.0f);
        object(st, cam, n ? right : left, 0x80300000u);
        object(st, cam, n ? left : right, 0x80300000u);
        object(st, cam, model_at(n ? 0.6f : 0.0f, -3.0f), billy::mtxtag::screen_space_tag());  // (on the screen: no camera to take off)
        st.end_frame();
        st.send();
        return t.shown(true);
    };
    frame(0);
    const auto b = frame(1);
    const auto& pc = t.renderer.pairing();
    check(pc.paired == 2 && pc.jumped == 0, "copies of one model drawn in another order pair with their own: " + std::to_string(pc.paired) +
                                                " paired, " + std::to_string(pc.jumped) + " jumped (2, 0)");
    const auto half = t.between(0.5f);
    if (half.empty()) return check(false, "no picture between the two frames");
    // At 0.5 the camera is at 0.2 and the copies at -1.9 and 2.1: x 320 + 64 * (-2.1, 1.9) = 185.6, 441.6.
    const Blob l = blob(half, 100, 20, 320, 200), r = blob(half, 320, 20, 560, 200);
    check(std::abs(l.x - 185.6) < 1.0 && std::abs(r.x - 441.6) < 1.0, "each copy half way: x " + num(l.x) + " " + num(r.x) + " (185.6 441.6)");
    const Blob s1 = blob(b, 0, 300, 640, 528), s = blob(half, 0, 300, 640, 528);
    check(s.n > 800 && s.n == s1.n && s.x == s1.x, "the game's 2D drawn through the perspective stays where the newer frame has it: x " +
                                                       num(s.x) + " (" + num(s1.x) + ")");
}

// Between frames, a frame ended early whose foretold copy was wrong (a movie's start or end
// changes the copy filter after endRender): once the real copy comes, the held frame's own
// picture and its pictures between are drawn with the real one. White over black, the edge at
// line 264; the real copy filters it 16/32/16 (copy_filter: 255 191 63 0), the foretold didn't.
void between_real_copy(Target& t, Stream& st) {
    gx::set_copy_kept(false);  // (as main.cpp has it between frames)
    const auto scene = [&](float camera) {
        stream_begin(st);
        stream_quad(st, 0, 0, 640, 264, -0.5f, 0xFFFFFFFFu);
        perspective(st);
        object(st, camera_at(camera), model_at(-4.0f, -3.0f), 0x80400000u);  // something that pairs
    };
    for (int i = 0; i < 4; ++i) scene(0.0f), st.end_frame(), st.send(), t.shown(true);  // (the frame buffers' rotation: one)
    scene(0.1f);
    gx::request_frame_end(64 << 8);  // JFWDisplay::endRender: the filter foretold, none
    st.bp(0x45, 2);                  // its draw done: the frame ends, its copy foretold
    st.send();
    const auto foretold = t.shown(true);
    st.bp(0x53, 8u | (8u << 6) | (10u << 12) | (12u << 18)), st.bp(0x54, 10u | (8u << 6) | (8u << 12));
    st.end_frame();                  // the real copy, filtered: not the one foretold
    st.send();
    t.renderer.take_real_copy();
    const auto own = t.read(t.renderer.xfb(kXfb)), half = t.between(0.5f);
    st.bp(0x53, 0x595000), st.bp(0x54, 0x15), st.send();
    const auto lines = [](const std::vector<uint8_t>& px) {
        return px.empty() ? std::string("none") : std::to_string(at(px, 320, 263)[1]) + " " + std::to_string(at(px, 320, 264)[1]);
    };
    const auto filtered = [](const std::vector<uint8_t>& px) {
        return !px.empty() && std::abs(at(px, 320, 263)[1] - 191) <= 1 && std::abs(at(px, 320, 264)[1] - 63) <= 1;
    };
    check(at(foretold, 320, 263)[1] == 255 && at(foretold, 320, 264)[1] == 0 && filtered(own) && filtered(half),
          "a wrong foretold copy: once the real one comes, the frame's picture and those between have its filter (191 63): " + lines(own) +
              " | between " + lines(half) + " | as foretold " + lines(foretold));
}

// A scrolling texture between frames (water, conveyor arrows): its texture matrix (row 30,
// GX_TEXMTX0) is blended like the model's position matrix, so the texture moves part of the way
// too; one whose scroll wrapped (0.9 to 0.05) is drawn as the newer frame has it. A model 256
// pixels wide from x 192, white for the first half of an 8-texel repeating texture: the edge is
// at x 192 + 256 (0.5 - scroll).
void between_textures(Target& t, Stream& st) {
    constexpr uint32_t kStripes = 0x009A0000u;
    for (uint32_t i = 0; i < 32; ++i) guest(kStripes)[i] = (i % 8) < 4 ? 0xFF : 0x00;  // I8 8x4: four white columns, four black
    const auto frame = [&](float scroll) {
        stream_begin(st);
        perspective(st);
        st.xff(30 * 4, {1, 0, 0, scroll, 0, 1, 0, 0, 0, 0, 1, 0});
        st.texture(kStripes, 8, 4, 1);
        st.bp(0x80, 1u | (1u << 2));                                   // repeat, nearest
        st.bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        const Mat cam = camera_at(0.0f), model = model_at(0.0f, 0.0f);
        st.tagged(0, model.m, 0x80300000u, cam.m);
        stream_quad(st, -2.0f, 0.5f, 2.0f, -0.5f, 0, 0xFFFFFFFFu, true);
        st.end_frame();
        st.send();
        return t.shown(true);
    };
    const auto edge = [](const std::vector<uint8_t>& px) {  // the first white-to-black step from the model's left
        for (int x = 193; x < 448; ++x)
            if (at(px, x - 1, 264)[0] > 128 && at(px, x, 264)[0] <= 128) return x;
        return -1;
    };
    frame(0.0f), frame(0.2f);
    const unsigned blended = t.renderer.pairing().textures;
    const auto half = t.between(0.5f);
    const int e = half.empty() ? -1 : edge(half);
    check(blended == 1 && std::abs(e - 294) <= 1, "between frames a scrolling texture is half way: edge at x " + std::to_string(e) +
                                                     " (294; the frames: 320, 269), " + std::to_string(blended) + " texture matrix blended");
    frame(0.9f);
    const auto newer = frame(0.05f);
    const unsigned snapped = t.renderer.pairing().texture_snaps;
    // (Nothing else moved, so no picture is made between: the newer frame itself is shown.)
    const bool still = t.renderer.pairing().still;
    const auto wrapped = still ? newer : t.between(0.5f);
    check(snapped == 1 && !wrapped.empty() && edge(wrapped) == edge(newer) && edge(newer) > 0,
          "... and one that wrapped is drawn as the newer frame has it: edge at " + std::to_string(wrapped.empty() ? -1 : edge(wrapped)) + " (" +
              std::to_string(edge(newer)) + ")");
}

// The blended states as blocks (Blender::place: what the renderer hands the GPU for a picture
// between) are the whole states (Blender::states) byte for byte, at phases from 0 to 1: draws
// sharing a matrix (their states share its blocks), models that move, turn, jump and appear, a
// scrolling texture matrix, and flat drawing after the scene; only blocks blending changes are
// made anew, each once.
void between_blocks(Stream& st) {
    std::vector<std::unique_ptr<gx::Frame>> frames;
    const auto frame = [&](int n) {
        stream_begin(st);
        perspective(st);
        const Mat cam = camera_at(n ? 0.4f : 0.0f);
        Mat mv = model_at(n ? -1.0f : -2.0f, 3.0f);
        for (int r = 0; r < 3; ++r) mv.m[4 * r + 3] += cam.m[4 * r + 3];
        st.tagged(0, mv.m, 0x80100000u, cam.m);
        for (uint32_t k = 0; k < 3; ++k) st.bp(0xE0, 40 * k), stream_quad(st, -0.25f, 0.25f, 0.25f, -0.25f, 0, 0xFFFFFFFFu);
        object(st, cam, model_at(2.0f, 3.0f, n ? 170.0f : 0.0f), 0x80100040u, 0.5f, 0.05f);
        object(st, cam, model_at(n ? 3.0f : -3.0f, -1.5f), 0x80100080u);
        if (n) object(st, cam, model_at(0.0f, -3.5f), 0x801000C0u);
        else object(st, cam, model_at(3.0f, -3.5f), 0x80100100u);
        st.xff(30 * 4, {1, 0, 0, n ? 0.2f : 0.0f, 0, 1, 0, 0, 0, 0, 1, 0});
        object(st, cam, model_at(0.0f, 0.0f), 0x80300000u);
        st.bp(0xE0, 7), stream_quad(st, -0.25f, 0.25f, 0.25f, -0.25f, 0, 0xFFFFFFFFu);
        st.port(0, 0, 640, 480);
        stream_quad(st, 10, 10, 20, 20, 0, 0xFFFFFFFFu);
        st.end_frame();
        st.send();
        while (auto f = gx::next_frame(0)) frames.push_back(std::move(f));
    };
    frame(0), frame(1);
    if (frames.size() != 2) return check(false, "between as blocks: two frames recorded (" + std::to_string(frames.size()) + ")");
    const gx::Frame& cur = *frames[1];
    billy::interp::Blender b;
    const bool paired = b.pair(*frames[0], cur);
    const auto& c = b.counts();
    check(paired && c.paired >= 3 && c.textures == 2,  // (the texture matrix in the model's state and the next)
          "between as blocks: the scene pairs (" + std::to_string(c.paired) + " matrices, " + std::to_string(c.textures) + " texture matrix; loads " +
              std::to_string(c.loads) + ", alone " + std::to_string(c.alone) + ", views " + std::to_string(c.views) + ", cuts " + std::to_string(c.cuts) + ")");
    const size_t n = cur.states.size(), own = cur.states.blocks();
    std::vector<gx::State> whole(n);
    for (float phase : {0.0f, 0.3f, 0.5f, 0.999f, 1.0f, 1.5f}) {
        b.states(cur, phase, whole.data());
        b.place(cur, phase);
        size_t differ = 0;
        const size_t made = b.made().size();
        for (size_t i = 0; i < n; ++i) {
            const auto* want = reinterpret_cast<const uint8_t*>(&whole[i]);
            const uint32_t* at = b.placed(i);
            for (size_t k = 0; k < gx::States::kBlocks; ++k) {
                const size_t bytes = std::min(gx::States::kBlock, sizeof(gx::State) - k * gx::States::kBlock);
                const uint8_t* got = at[k] < own ? cur.states.block_bytes(at[k]) : b.made()[at[k] - own].bytes;
                differ += std::memcmp(got, want + k * gx::States::kBlock, bytes) != 0;
            }
        }
        std::set<std::vector<uint8_t>> distinct;
        for (const auto& m : b.made()) distinct.insert(std::vector<uint8_t>(m.bytes, m.bytes + gx::States::kBlock));
        check(differ == 0 && distinct.size() == made && (phase != 1.0f) == (made > 0),
              "between as blocks at " + std::to_string(phase).substr(0, 5) + ": " + std::to_string(n) + " states, " + std::to_string(differ) +
                  " blocks differ from the whole states, " + std::to_string(made) + " made anew (" + std::to_string(distinct.size()) + " different)");
    }
    for (auto& f : frames) gx::recycle_frame(std::move(f));
}

// A camera's step is weighed against its step in the pair just before only: after frames that
// weren't paired, a step that would be a cut with none known before is one, whatever an older
// pair's step was (a camera stepping 1 a tick, then 5 four frames on: 5 is beyond the 1.56 of
// the far distance, and under six times the old step).
void between_skipped(Stream& st) {
    std::vector<std::unique_ptr<gx::Frame>> frames;
    for (float eye : {0.0f, 1.0f, 10.0f, 15.0f}) {
        stream_begin(st);
        perspective(st);
        object(st, camera_at(eye), model_at(eye, 0.0f), 0x80100000u);
        st.end_frame();
        st.send();
        while (auto f = gx::next_frame(0)) frames.push_back(std::move(f));
    }
    if (frames.size() != 4) return check(false, "between after a frame not paired: four frames recorded (" + std::to_string(frames.size()) + ")");
    billy::interp::Blender b;
    const bool first = b.pair(*frames[0], *frames[1]);
    const uint32_t first_cuts = b.counts().cuts;
    b.pair(*frames[2], *frames[3]);
    check(first && first_cuts == 0 && b.counts().cuts == 1,
          "a camera's step after frames not paired is weighed as the first one: cuts " + std::to_string(first_cuts) + ", " +
              std::to_string(b.counts().cuts) + " (0, 1)");
    for (auto& f : frames) gx::recycle_frame(std::move(f));
}

// A picture shown wider than drawn for (16:9 and 21:9 on the game's 4:3) gets more columns
// than lines: enough whole ones for the stretch (Renderer::request_widening). The console's
// pixel positions must hold in them: a copy's rectangle, the Z the CPU reads, the dither's
// grid; and a one-pixel line stays as wide as the lines are high, not as the columns are many.
void widened(Target& t, Stream& st) {
    constexpr uint32_t kZTile = 0x00970000u;
    struct Case { float times; unsigned scale, columns; const char* name; };
    static constexpr Case kCases[] = {{4.0f / 3.0f, 1, 2, "16:9 at 1x"}, {1.75f, 1, 2, "21:9 at 1x"}, {4.0f / 3.0f, 2, 3, "16:9 at 2x"}, {1.75f, 2, 4, "21:9 at 2x"}};
    for (const Case& k : kCases) {
        t.renderer.request_scale(k.scale), t.renderer.request_widening(k.times);
        const unsigned xs = k.columns, ys = k.scale;
        std::memset(guest(kZTile), 0xFF, 64);
        stream_begin(st);
        stream_quad(st, 0, 0, 101, 528, -0.3f, 0xFF0000FFu);            // red, depth 0x4CCCCC, up to column 101
        stream_quad(st, 101, 0, 640, 528, -0.6f, 0x0000FFFFu);          // blue, depth 0x999999
        st.bp(0x49, 64u | (200u << 10)), st.bp(0x4A, 63u | (63u << 10)), st.bp(0x4B, kCopyTex >> 5), st.bp(0x4D, 64 / 16);
        st.bp(0x52, 8u << 3);                                           // RGB565, 64x64 from (64, 200)
        st.bp(0x43, 3);
        st.bp(0x49, 100u | (200u << 10)), st.bp(0x4A, 1u | (1u << 10)), st.bp(0x4B, kZTile >> 5), st.bp(0x4D, 1);
        st.bp(0x52, 12u << 3);                                          // Z24X8, 2x2 at (100, 200): one pixel of each depth
        st.bp(0x43, 0);
        st.texture(kCopyTex, 64, 64, 4);
        st.bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        stream_quad(st, 300, 300, 364, 364, -0.1f, 0xFFFFFFFFu, true);  // the copy, a texel a pixel
        st.xf(0x103F, {0}), st.bp(0x28, 0);
        st.bp(0xC0, 10u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        st.cp(0x50, (1u << 9) | (1u << 13)), st.cp(0x60, 0), st.cp(0x70, 1u | (4u << 1) | (5u << 14));
        st.u8(0xA8), st.u16(2);                                         // a line one pixel wide, down the picture at x 500
        for (float y : {50.0f, 150.0f}) st.u32(f2u(500.5f)), st.u32(f2u(y)), st.u32(f2u(-0.05f)), st.u32(0xFFFFFFFFu);
        st.end_frame();
        st.send();
        const auto px = t.shown();
        t.renderer.finish_copies();
        const uint32_t w = 640 * xs, h = 528 * ys;
        const bool sized = t.renderer.width_scale() == xs && px.size() == size_t(w) * h * 4;
        check(sized, std::string(k.name) + ": the frame buffer has " + std::to_string(xs) + " columns for each of the console's and " +
                         std::to_string(ys) + " lines (" + std::to_string(px.size() / 4 / (528 * ys)) + " wide)");
        if (!sized) continue;
        const auto at2 = [&](unsigned x, unsigned y, unsigned sub = 0) { return px.data() + (size_t(y * ys + ys / 2) * w + x * xs + sub) * 4; };
        // (What it covers in all: with multisampling its edges may each take part of a column.)
        int line = 0;
        for (unsigned c = 495 * xs; c < 506 * xs; ++c) line += px[(size_t(100 * ys) * w + c) * 4 + 1];
        line = (line + 127) / 255;
        check(line == int(ys), std::string(k.name) + ": a one-pixel line is " + std::to_string(line) + " columns wide (" + std::to_string(ys) + ")");
        // The copy's edge was at column 101, 37 texels into it: red up to 336, blue from 337, in every column of each.
        // Multisampled, the last column before the edge may hold up to half blue: GX's pixel centre
        // (7/12 of a pixel: recorder.cpp's pixel_center) moves the edge a twelfth of a console pixel
        // left, past a sample or two of that column where the columns are a half or a third as wide.
        // (Red and blue are five bits each in the copy: half and half, with 2x, is 123 and 123.)
        const auto edge_mix = [&](const uint8_t* p) { return p[1] <= 8 && std::abs(p[0] + p[2] - 255) <= 10 && p[2] <= 136; };
        bool edge = true;
        for (unsigned sub = 0; sub < xs; ++sub)
            edge = edge && (near(at2(336, 330, sub), 255, 0, 0, 8) || (t.renderer.msaa() > 1 && sub == xs - 1 && edge_mix(at2(336, 330, sub)))) &&
                   near(at2(337, 330, sub), 0, 0, 255, 8);
        check(edge, std::string(k.name) + ": a texture copy holds the console's pixels: " + rgb(at2(336, 330)) + " | " + rgb(at2(337, 330)));
        const uint8_t* m = guest(kZTile);
        char got[24];
        std::snprintf(got, sizeof got, "%02X %02X", m[1], m[3]);
        check(m[1] == 0x4C && m[3] == 0x99, std::string(k.name) + ": the Z read back is each column's own (4C 99): " + got);
        // The dither's grid is the console's pixels: 129 less its top two bits is 127, plus 0 to 3 by
        // position: one pixel in four stays under 128, the top-left of each 2x2.
        stream_begin(st);
        st.bp(0x43, 1), st.bp(0x41, (1u << 2) | (1u << 3) | (1u << 4));
        stream_quad(st, 0, 0, 640, 528, -0.5f, 0x818181FFu);
        st.end_frame();
        st.send();
        const auto dp = t.shown();
        bool grid = dp.size() == px.size();
        for (unsigned y = 100; grid && y < 104; ++y)
            for (unsigned x = 200; grid && x < 204; ++x)
                for (unsigned sy = 0; grid && sy < ys; ++sy)
                    for (unsigned sx = 0; grid && sx < xs; ++sx) {
                        const int v = dp[(size_t(y * ys + sy) * w + x * xs + sx) * 4];
                        grid = (v < 128) == ((x & 1) == 0 && (y & 1) == 0);
                    }
        check(grid, std::string(k.name) + ": the dither repeats every two of the console's pixels each way");
    }
    t.renderer.request_scale(1), t.renderer.request_widening(1.0f);
    stream_begin(st), st.end_frame(), st.send();
    t.shown();
    check(t.renderer.width_scale() == 1 && t.renderer.scale() == 1, "and back to one column a pixel");
}

// A palette load and a texture whose address registers have a bit set above the 21 that
// hold an address: the console reads the address below it. (A Grand Prix's start loads its
// character icons' palette so, BP 0x64 = 831280; taken whole it was an address outside
// memory and stopped the game.)
void address_bits(Target& t, Stream& st) {
    constexpr uint32_t kIndices = 0x00980000u, kPalette = 0x00981000u;
    std::memset(guest(kIndices), 5, 32);                              // C8, 8x4: every pixel entry 5
    std::memset(guest(kPalette), 0, 512);
    guest(kPalette)[10] = 0x07, guest(kPalette)[11] = 0xE0;           // entry 5: RGB565 green
    stream_begin(st);
    st.bp(0x64, (kPalette >> 5) | 0x800000u);
    st.bp(0x65, 0x200u | (16u << 10));                                // 256 entries to TMEM
    st.texture(kIndices, 8, 4, 9);
    st.bp(0x94, (kIndices >> 5) | 0x800000u);
    st.bp(0x98, 0x200u | (1u << 10));                                 // its palette: there, RGB565
    st.bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
    stream_quad(st, 0, 0, 640, 528, -0.5f, 0xFFFFFFFFu, true);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    check(near(at(px, 320, 264), 0, 255, 0), "address registers with a bit above the address set still reach the palette and the texture: " + rgb(at(px, 320, 264)));
}

// The HUD on a picture shown wider than drawn for (16:9, the HUD at the edges): a flat part
// near a side is squeezed towards that side, but one whose matrix was loaded under the
// "follows the 3D scene" context (gx::kContextFollowsWorld: the lock-on cursor's, placed by the
// game at the 4:3 picture's pixels about the middle) is squeezed about the middle, onto what it marks.
void marks_follow(Target& t, Stream& st) {
    billy::hud::set_place(billy::hud::Place::edges);
    billy::hud::set_widening_source([]() -> float { return 4.0f / 3.0f; });
    billy::hud::set_follows_world(billy::mtxtag::follows_world);
    const float one[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    stream_begin(st);
    st.tagged(0, one, 0x80045686u, one);                               // a J2D picture's load, as any on the screen
    stream_quad(st, 40, 100, 80, 140, -0.5f, 0xFFFFFFFFu);
    st.tagged(0, one, 0x80045686u, one, gx::kContextFollowsWorld);     // the same with a marker's context
    stream_quad(st, 40, 300, 80, 340, -0.5f, 0xFFFFFFFFu);
    // The scene that makes the frame wide (hud.cpp): a camera across the frame, its quad off the screen.
    st.xff(0x1020, {1.0f, 0.0f, 1.3f, 0.0f, -1.0f, -1.0f}), st.xf(0x1026, {0});
    stream_quad(st, 600, 500, 601, 501, -0.5f, 0xFFFFFFFFu);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    billy::hud::set_widening_source([]() -> float { return 1.0f; });
    const Blob plain = blob(px, 0, 100, 200, 140), mark = blob(px, 0, 300, 200, 340);
    check(std::abs(plain.x - 45.0) < 1.0 && plain.w == 30, "a flat part near the left of a 16:9 picture is squeezed towards the edge: x " +
                                                               num(plain.x) + ", " + std::to_string(plain.w) + " wide (45, 30)");
    check(std::abs(mark.x - 125.0) < 1.0 && mark.w == 30, "a mark that follows the 3D scene is squeezed about the middle: x " + num(mark.x) + ", " +
                                                              std::to_string(mark.w) + " wide (125, 30)");
}

// GXSetClipMode(GX_CLIP_DISABLE) (XF 0x1005, JPA's particles): a quad nearer than the near plane is cut
// away with clipping on, and drawn with it off (its depth clamped), where the GPU can clamp depth.
void clip_off(Target& t, Stream& st, bool clamps) {
    stream_begin(st);
    st.bp(0x40, 0);  // no depth test: only the clipping decides
    stream_quad(st, 100, 100, 200, 200, 0.5f, 0xFF0000FFu);  // z 0.5: in front of the near plane (0)
    st.xf(0x1005, {1});
    stream_quad(st, 300, 100, 400, 200, 0.5f, 0x00FF00FFu);
    stream_quad(st, 300, 300, 400, 400, -2.0f, 0x0000FFFFu);  // and beyond the far plane (-1)
    st.xf(0x1005, {0});
    st.end_frame();
    st.send();
    const auto px = t.shown();
    check(near(at(px, 150, 150), 0, 0, 0), "with clipping on, a quad nearer than the near plane is cut away: " + rgb(at(px, 150, 150)));
    if (!clamps) {
        std::printf("skip clipping off: this GPU has no depth clamp (drawn clipped, as above)\n");
        return;
    }
    check(near(at(px, 350, 150), 0, 255, 0), "with clipping off, a quad nearer than the near plane is drawn: " + rgb(at(px, 350, 150)));
    check(near(at(px, 350, 350), 0, 0, 255), "with clipping off, a quad beyond the far plane is drawn: " + rgb(at(px, 350, 350)));
}

// The recorder alone: the viewport, scissor and depth range it gives a draw for registers written
// here, and the lights in its state. Coordinates in the registers are 342 more than the pixel's,
// the box offset (342 + offset) / 2 (libogc's GX_SetViewport, GX_SetScissor, GX_SetScissorBoxOffset).
void recorded_places(Stream& st) {
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    constexpr float kFar = 16777215.0f, kOne = 16777215.0f / 16777216.0f;
    struct Case {
        const char* what;
        float half_w, half_h, range, mid_x, mid_y, far_z;
        uint32_t x0, y0, x1, y1;        // the scissor's first and last pixels, as registers
        uint32_t box_x, box_y;          // its offset's fields
        float viewport[6];
        int32_t scissor[4];
    };
    const Case cases[] = {
        {"the whole screen", 320, -240, kFar, 662, 582, kFar, 342, 342, 981, 821, 171, 171, {0, 0, 640, 480, kOne, 0}, {0, 0, 640, 480}},
        {"a part, scissor smaller than the viewport", 50, -40, kFar, 492, 422, kFar, 452, 392, 461, 411, 171, 171, {100, 40, 100, 80, kOne, 0}, {110, 50, 10, 20}},
        // A size turned over covers the same pixels.
        {"negative sizes", -50, 40, kFar, 492, 422, kFar, 342, 342, 981, 869, 171, 171, {100, 40, 100, 80, kOne, 0}, {0, 0, 640, 528}},
        {"a scissor past the picture on every side", 320, -264, kFar, 662, 606, kFar, 332, 322, 1041, 941, 171, 171, {0, 0, 640, 528, kOne, 0}, {0, 0, 640, 528}},
        {"a scissor whose last pixel is before its first", 320, -264, kFar, 662, 606, kFar, 400, 342, 399, 869, 171, 171, {0, 0, 640, 528, kOne, 0}, {0, 0, 0, 0}},
        {"a scissor off the picture", 320, -264, kFar, 662, 606, kFar, 342, 870, 981, 900, 171, 171, {0, 0, 640, 528, kOne, 0}, {0, 0, 0, 0}},
        // An offset of 100, 60: fields 221 and 201. Both move back by it.
        {"a box offset", 50, -40, kFar, 492, 422, kFar, 442, 402, 541, 481, 221, 201, {0, -20, 100, 80, kOne, 0}, {0, 0, 100, 80}},
        // 0 to 99 less 974 is -974, and 1024 on 50.
        {"a box a repeat away", 50, -264, kFar, 50, 606, kFar, 0, 342, 99, 869, 487, 171, {50, 0, 100, 528, kOne, 0}, {50, 0, 100, 528}},
        // 1536 pixels from 0 show twice: 0 to 639, and from 1024 on 0 to 511. The viewport says which.
        {"a box that shows twice, the viewport in the second", 50, -264, kFar, 1074, 606, kFar, 0, 342, 1535, 869, 0, 171, {0, 0, 100, 528, kOne, 0}, {0, 0, 512, 528}},
        {"a box that shows twice, the viewport in the first", 50, -264, kFar, 60, 606, kFar, 0, 342, 1535, 869, 0, 171, {10, 0, 100, 528, kOne, 0}, {0, 0, 640, 528}},
        {"a box that shows twice, the viewport in neither: the longer", 50, -264, kFar, 750, 606, kFar, 0, 342, 1535, 869, 0, 171, {700, 0, 100, 528, kOne, 0}, {0, 0, 640, 528}},
        // Depth: 12582912 is three quarters of 2^24, less a half a quarter. Near comes first.
        {"part of the depth", 320, -264, 8388608, 662, 606, 12582912, 342, 342, 981, 869, 171, 171, {0, 0, 640, 528, 0.75f, 0.25f}, {0, 0, 640, 528}},
        {"no depth at all", 320, -264, 0, 662, 606, 0, 342, 342, 981, 869, 171, 171, {0, 0, 640, 528, 0, 0}, {0, 0, 640, 528}},
        {"a range nearer than 0", 320, -264, 12582912, 662, 606, 8388608, 342, 342, 981, 869, 171, 171, {0, 0, 640, 528, kOne, 0}, {0, 0, 640, 528}},
        {"a range past the farthest", 320, -264, 8388608, 662, 606, 16777216, 342, 342, 981, 869, 171, 171, {0, 0, 640, 528, kOne, 0}, {0, 0, 640, 528}},
        {"a range turned round", 320, -264, -8388608, 662, 606, 4194304, 342, 342, 981, 869, 171, 171, {0, 0, 640, 528, 0, kOne}, {0, 0, 640, 528}},
        {"a range that's no number", 320, -264, nan, 662, 606, kFar, 342, 342, 981, 869, 171, 171, {0, 0, 640, 528, kOne, 0}, {0, 0, 640, 528}},
        {"a size that's no number: the scissor stands", nan, -264, kFar, 662, 606, kFar, 342, 342, 981, 869, 171, 171, {nan, 0, nan, 528, kOne, 0}, {0, 0, 640, 528}},
    };
    stream_begin(st);
    for (const Case& c : cases) {
        st.xff(0x101A, {c.half_w, c.half_h, c.range, c.mid_x, c.mid_y, c.far_z});
        st.bp(0x20, c.y0 | (c.x0 << 12)), st.bp(0x21, c.y1 | (c.x1 << 12)), st.bp(0x59, c.box_x | (c.box_y << 10));
        stream_quad(st, 0, 0, 8, 8, -0.5f, 0xFFFFFFFFu);
    }
    // Lights 0 to 3; the words not named are left as numbers that would show if they were taken.
    st.port(0, 0, 640, 528);
    const auto light = [&](uint32_t n, uint32_t rgba, std::initializer_list<float> rest) {
        st.xff(0x0600 + 16 * n, {9e9f, 9e9f, 9e9f}), st.xf(0x0603 + 16 * n, {rgba}), st.xff(0x0604 + 16 * n, rest);
    };
    light(0, 0x10203040u, {1, 2, 3, 4, 5, 6, 7, 8, 9, 3, 0, -4});
    light(1, 0xFF00FF00u, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    light(2, 0, {0, 0, 0, 0, 0, 0.25f, 0, 0, 0, inf, 1, 0});
    light(7, 0, {0, 0, 0, 0, 0, 1e-12f, 0, 0, 0, 1e30f, 0, 0});  // (its square is past a float's)
    stream_quad(st, 0, 0, 8, 8, -0.5f, 0xFFFFFFFFu);
    st.end_frame(), st.send();
    std::vector<std::unique_ptr<gx::Frame>> frames;
    while (auto f = gx::next_frame(0)) frames.push_back(std::move(f));
    if (frames.size() != 1 || frames[0]->draws.size() != std::size(cases) + 1)
        return check(false, "recorded places: a frame of " + std::to_string(std::size(cases) + 1) + " draws (" +
                                std::to_string(frames.empty() ? 0 : frames[0]->draws.size()) + ")");
    const gx::Frame& f = *frames[0];
    size_t right = 0;
    for (size_t i = 0; i < std::size(cases); ++i) {
        const Case& c = cases[i];
        const gx::Draw& d = f.draws[i];
        bool same = std::memcmp(d.scissor, c.scissor, sizeof d.scissor) == 0;
        for (int k = 0; k < 6; ++k) same = same && (std::isnan(c.viewport[k]) ? std::isnan(d.viewport[k]) : d.viewport[k] == c.viewport[k]);
        right += same;
        if (same) continue;
        std::string got;
        for (float v : d.viewport) got += " " + std::to_string(v);
        got += " |";
        for (int32_t v : d.scissor) got += " " + std::to_string(v);
        check(false, std::string("recorded places: ") + c.what + ":" + got);
    }
    check(right == std::size(cases), "viewports and scissors as recorded: " + std::to_string(right) + " of " + std::to_string(std::size(cases)));

    const gx::State s = f.states[f.draws.back().state];
    const auto is = [](const float* v, std::initializer_list<float> want) { return std::equal(want.begin(), want.end(), v); };
    const auto& a = s.lights[0];
    check(is(a.color, {16, 32, 48, 64}) && is(a.cosatt, {1, 2, 3}) && is(a.distatt, {4, 5, 6}) && is(a.pos, {7, 8, 9}) && is(a.dir, {0.6f, 0, -0.8f}),
          "a light's words, its direction at length one");
    const auto &none = s.lights[1], &odd = s.lights[2], &far_off = s.lights[7];
    check(is(none.color, {255, 0, 255, 0}) && is(none.dir, {0, 0, 0}) && none.distatt[0] > 0 && 1.0f / 255 / none.distatt[0] > 100000.0f && none.distatt[0] * none.distatt[0] > 0 && none.distatt[1] == 0 && none.distatt[2] == 0,
          "a light of zeros has no direction, and a small constant distance coefficient");
    check(is(odd.distatt, {0, 0, 0.25f}) && is(odd.dir, {0, 0, 0}), "one distance coefficient is enough; an infinite direction is none");
    check(is(far_off.distatt, {0, 0, 1e-12f}) && is(far_off.dir, {1, 0, 0}), "a tiny distance coefficient is kept as it is; a direction of 1e30 is one");
    for (auto& g : frames) gx::recycle_frame(std::move(g));
}

// The swap tables on the rasterised colour and on a texture's, and the konstants: a whole one added
// in the second stage, one component of one, and one of the fixed fractions.
void konst_and_swap(Target& t, Stream& st) {
    constexpr uint32_t kTex = 0x009F8000u;
    for (uint32_t i = 0; i < 16; ++i) guest(kTex)[2 * i] = 0xC3, guest(kTex)[2 * i + 1] = 0x26;  // RGB565: 198, 101, 49
    constexpr uint32_t kPass = (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19), kPassAlpha = (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19);
    stream_begin(st);
    st.bp(0xF8, 2u), st.bp(0xF9, 1u | (3u << 2));                           // table 1: blue, red, green, alpha
    st.bp(0xE2, 0x800000u | 10u | (255u << 12)), st.bp(0xE3, 0x800000u | 30u | (20u << 12));  // K1: 10, 20, 30
    st.bp(0xF6, (1u << 2) | (13u << 14));                                   // stage 1's konstant: K1
    st.bp(0x00, (1u << 4) | (1u << 10));                                    // two stages
    st.bp(0xC0, 10u | kPass), st.bp(0xC1, (5u << 4) | kPassAlpha | 1u);     // the rasterised colour through table 1
    st.bp(0xC2, 0u | (15u << 4) | (15u << 8) | (14u << 12) | (1u << 19)), st.bp(0xC3, kPassAlpha);  // plus the konstant
    stream_quad(st, 0, 0, 100, 100, -0.1f, 0xC86432FFu);                    // 200, 100, 50
    st.bp(0x00, 1u << 4);
    st.bp(0xC0, 14u | kPass), st.bp(0xC1, (5u << 4) | kPassAlpha);
    st.bp(0xF6, (1u << 2) | (21u << 4));                                    // K1's green
    stream_quad(st, 100, 0, 200, 100, -0.1f, 0xFFFFFFFFu);
    st.bp(0xF6, (1u << 2) | (2u << 4));                                     // three quarters
    stream_quad(st, 200, 0, 300, 100, -0.1f, 0xFFFFFFFFu);
    st.bp(0xF6, 1u << 2);
    st.texture(kTex, 4, 4, 4);
    st.bp(0xC0, 8u | kPass), st.bp(0xC1, (5u << 4) | kPassAlpha | (1u << 2));  // the texture through table 1
    stream_quad(st, 300, 0, 400, 100, -0.1f, 0xFFFFFFFFu, true);
    st.end_frame();
    st.send();
    const auto px = t.shown();
    const uint8_t *added = at(px, 50, 50), *component = at(px, 150, 50), *fraction = at(px, 250, 50), *texture = at(px, 350, 50);
    check(near(added, 60, 220, 130, 1), "a swapped rasterised colour plus a konstant in the second stage (60,220,130): " + rgb(added));
    check(near(component, 20, 20, 20, 1) && near(fraction, 191, 191, 191, 1), "one component of a konstant, and a fraction: " + rgb(component) + " | " + rgb(fraction));
    check(near(texture, 49, 198, 101, 1), "a texture through a swap table (49,198,101): " + rgb(texture));
}

// ---- the graphics chip's arithmetic, case by case
//
// Many small tiles a picture, each one flat colour whose value is worked out by hand from the chip's
// documentation (the working is beside it), not from the shaders. A tile's name says what it is.
// "Observed", "as this renderer has it": no published source has it.
struct Tiles {
    static constexpr int kSize = 40, kAcross = 640 / kSize;
    Target& t;
    Stream& st;
    struct Want {
        std::string what;
        int r, g, b, tolerance;
    };
    std::vector<Want> wants;
    Tiles(Target& target, Stream& stream) : t(target), st(stream) { stream_begin(st); }
    float x() const { return float(int(wants.size()) % kAcross * kSize); }
    float y() const { return float(int(wants.size()) / kAcross * kSize); }
    void want(std::string what, int r, int g, int b, int tolerance = 0) { wants.push_back({std::move(what), r, g, b, tolerance}); }
    // The next tile, one colour and one texture coordinate all over it. `normal`: three floats, or nine
    // with a tangent and a binormal (`normals` of them).
    void tile(uint32_t rgba = 0xFFFFFFFFu, bool tex = false, float s = 0, float v = 0, const float* normal = nullptr, int normals = 0, float z = -0.1f) {
        st.cp(0x50, (1u << 9) | (normal ? 1u << 11 : 0u) | (1u << 13)), st.cp(0x60, tex ? 1u : 0u);
        st.cp(0x70, 1u | (4u << 1) | (normals == 9 ? 1u << 9 : 0u) | (4u << 10) | (5u << 14) | (1u << 21) | (4u << 22));
        st.u8(0x80), st.u16(4);
        const float x0 = x(), y0 = y(), n = float(kSize), xy[4][2] = {{x0, y0}, {x0 + n, y0}, {x0 + n, y0 + n}, {x0, y0 + n}};
        for (const auto& p : xy) {
            st.u32(f2u(p[0])), st.u32(f2u(p[1])), st.u32(f2u(z));
            for (int i = 0; i < normals; ++i) st.u32(f2u(normal[i]));
            st.u32(rgba);
            if (tex) st.u32(f2u(s)), st.u32(f2u(v));
        }
    }
    void finish(const char* group) {
        st.end_frame();
        st.send();
        const auto px = t.shown();
        int wrong = 0;
        for (size_t i = 0; i < wants.size(); ++i) {
            const Want& w = wants[i];
            const int cx = int(i) % kAcross * kSize + kSize / 2, cy = int(i) / kAcross * kSize + kSize / 2;
            const uint8_t* p = at(px, cx, cy);
            if (near(p, w.r, w.g, w.b, w.tolerance)) continue;
            ++wrong;
            check(false, std::string(group) + ": " + w.what + ": " + rgb(p) + ", not " + std::to_string(w.r) + "," + std::to_string(w.g) + "," + std::to_string(w.b));
        }
        check(wrong == 0, std::string(group) + ": " + std::to_string(wants.size() - size_t(wrong)) + " of " + std::to_string(wants.size()) + " cases");
        stream_begin(st);
        wants.clear();
    }
};

// The lights: XF's colour channels (US 6,639,595; YAGCD 0x100A-0x1011 and 0x0600). A material of 255
// under light l shows (255 (l + (l > 127))) / 256: 80 gives 79, 200 gives 200.
void lighting(Target& t, Stream& st) {
    constexpr uint32_t kLit = 2, kVertex = 1, kAmbientVertex = 0x40, kSigned = 1u << 7, kClamped = 2u << 7, kSpecular = 1u << 9, kSpot = 3u << 9;
    const auto on = [](uint32_t light) { return light < 4 ? 4u << light : 0x80u << light; };
    const float up[3] = {0, 0, 1}, down[3] = {0, 0, -1};
    Tiles c(t, st);
    st.xff(0x0400, {1, 0, 0, 0, 1, 0, 0, 0, 1});  // normal matrix 0
    const auto light = [&](uint32_t n, uint32_t rgba, float x, float y, float z, std::initializer_list<float> cosine = {1, 0, 0},
                           std::initializer_list<float> distance = {1, 0, 0}, std::initializer_list<float> direction = {0, 0, 1}) {
        st.xf(0x0603 + 16 * n, {rgba});
        st.xff(0x0604 + 16 * n, cosine), st.xff(0x0607 + 16 * n, distance), st.xff(0x060A + 16 * n, {x, y, z}), st.xff(0x060D + 16 * n, direction);
    };
    // Straight above the tile's middle by 10: 30 from each corner (20, 20, 10), at a cosine of 1/3 to the vertical.
    const auto above = [&](uint32_t n, uint32_t rgba, std::initializer_list<float> cosine = {1, 0, 0}, std::initializer_list<float> distance = {1, 0, 0}) {
        light(n, rgba, c.x() + 20, c.y() + 20, 9.9f, cosine, distance);
    };
    const auto channel = [&](uint32_t control, uint32_t ambient, uint32_t material = 0xFFFFFFFFu) {
        st.xf(0x100E, {control}), st.xf(0x100A, {ambient}), st.xf(0x100C, {material});
    };
    const auto tile = [&](const char* what, const float* normal, int r, int g, int b, uint32_t rgba = 0xFFFFFFFFu) {
        c.tile(rgba, false, 0, 0, normal, normal ? 3 : 0), c.want(what, r, g, b, 1);
    };

    channel(0, 0, 0x40506070u);
    tile("no lighting: the material's register", up, 0x40, 0x50, 0x60);
    channel(kLit, 0x6496C8FFu, 0xFF8040FFu);  // 255 x 100 / 256, 128 x 151 / 256, 64 x 201 / 256
    tile("ambient light alone", up, 99, 75, 50);
    light(0, 0x643219FFu, 0, 0, 1000);
    channel(kLit | on(0), 0x0A0A0AFFu);  // 110, 60, 35
    tile("a light with no diffuse function adds its colour", down, 109, 59, 34);
    above(0, 0xF0783CFFu);  // a third: 80, 40, 20
    channel(kLit | on(0) | kSigned, 0);
    tile("signed diffuse, facing", up, 79, 39, 19);
    above(0, 0xF0783CFFu);  // 100 less them: 20, 60, 80
    channel(kLit | on(0) | kSigned, 0x646464FFu);
    tile("signed diffuse, turned away: light is taken off", down, 19, 59, 79);
    above(0, 0xF0783CFFu);
    channel(kLit | on(0) | kClamped, 0x646464FFu);
    tile("clamped diffuse, turned away: nothing", down, 99, 99, 99);
    above(0, 0xF0783CFFu);
    channel(kLit | on(0) | kClamped, 0x646464FFu);  // 180, 140, 120
    tile("clamped diffuse, facing", up, 180, 140, 119);
    light(0, 0xC8C8C8FFu, 0, 0, 1e6f), light(5, 0xC8C8C8FFu, 0, 0, 1e6f), light(7, 0xC8C8C8FFu, 0, 0, -1e6f);
    channel(kLit | on(0) | on(5) | on(7) | kSigned, 0);  // 200 + 200 - 200 (clamped light by light: 55)
    tile("two lights and one that takes away, clamped at the end", up, 200, 200, 200);
    channel(kLit | on(0) | on(5) | kSigned, 0);
    tile("two lights past white", up, 255, 255, 255);
    // Spot: the cosine to the light's direction is a third, the distance 30.
    above(0, 0xC8C8C8FFu, {0, 0, 9}, {1, 0.1f, 0});  // 9 / 9 over 1 + 3: 50
    channel(kLit | on(0) | kSpot, 0);
    tile("spot: an angle's square, and distance", up, 49, 49, 49);
    above(0, 0xC8C8C8FFu, {0.5f, 0.75f, 0}, {0, 0, 1.0f / 450.0f});  // 0.75 over 2: 75
    tile("spot: an angle, and distance squared", up, 74, 74, 74);
    above(0, 0xF0F0F0FFu, {1, 0, 0}, {0.5f, 0, 0});  // a third of 240, doubled: 160
    channel(kLit | on(0) | kSpot | kClamped, 0);
    tile("spot with a diffuse function", up, 160, 160, 160);
    above(0, 0xC8C8C8FFu, {-1, 0, 0}, {1, 0, 0});
    channel(kLit | on(0) | kSpot, 0x202020FFu);
    tile("spot: outside the cone nothing, not less", up, 31, 31, 31);
    // Specular: the half-angle's cosine is 0.8, in both polynomials.
    light(0, 0xC8C8C8FFu, 0, 0, 1e6f, {0, 0, 1}, {0, 2, 0}, {0, 0.6f, 0.8f});  // 0.64 / 1.6: 80
    channel(kLit | on(0) | kSpecular, 0);
    tile("specular", up, 79, 79, 79);
    light(0, 0xC8C8C8FFu, 0, 0, 1e6f, {0.25f, 1, 0}, {1, 0, 0}, {0, 0.6f, 0.8f});  // turned away the cosine is 0: a0 over k0, 50
    tile("specular, turned away", down, 49, 49, 49);
    light(0, 0xC8C8C8FFu, 0, 0, 1e6f, {0, 0, 1}, {0, 2, 0}, {0, 0.6f, 0.8f});  // k at length one is 0, 1, 0: 0.64 / 0.8, 160
    channel(kLit | on(0) | kSpecular | kClamped, 0);
    tile("specular with a diffuse function (as this renderer has it: no source)", up, 160, 160, 160);

    channel(kLit | kVertex, 0x646464FFu);  // half the light's 100 of 200: 200 x 100 / 256
    tile("the vertex's colour as material", up, 78, 39, 19, 0xC86432FFu);
    channel(kLit | kAmbientVertex, 0);
    tile("the vertex's colour as ambient", up, 200, 99, 49, 0xC86432FFu);
    // Alpha, shown as grey, has a control of its own.
    st.bp(0xC0, 11u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
    light(0, 0x000000C8u, 0, 0, 1e6f);
    channel(kLit | on(0) | kSigned, 0, 0xFFFFFFFFu), st.xf(0x1010, {kVertex});
    tile("alpha from the vertex, colour lit", up, 0x81, 0x81, 0x81, 0xFFFFFF81u);
    st.xf(0x1010, {kLit | on(0) | kSigned});
    tile("alpha lit by the light's alpha", up, 200, 200, 200);
    st.xf(0x1010, {kLit}), st.xf(0x100A, {0x00000050u});
    tile("alpha lit by its ambient alone", up, 79, 79, 79);
    st.bp(0xC0, 10u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
    channel(kVertex, 0), st.xf(0x1010, {1}), st.xf(0x1009, {0});
    tile("no colour channels: black", up, 0, 0, 0);
    st.xf(0x1009, {1}), st.xf(0x100F, {0}), st.xf(0x100D, {0xFFFFFFFFu});
    st.bp(0x28, 1u << 7);
    tile("one colour channel: the second is black", up, 0, 0, 0);
    st.xf(0x1009, {2});
    tile("two colour channels", up, 255, 255, 255);
    st.xf(0x1009, {1});
    c.finish("lighting");
}

constexpr uint32_t combiner_bits(uint32_t bias, uint32_t minus, uint32_t scale, uint32_t clamped, uint32_t to = 0) {
    return bias << 16 | minus << 18 | clamped << 19 | scale << 20 | to << 22;
}
// A TEV register's four components; `konst`: a constant's.
void tev_register(Stream& st, uint32_t n, int r, int g, int b, int a, bool konst = false) {
    const uint32_t k = konst ? 0x800000u : 0u;
    st.bp(0xE0 + 2 * n, k | (uint32_t(r) & 0x7FFu) | (uint32_t(a) & 0x7FFu) << 12);
    st.bp(0xE1 + 2 * n, k | (uint32_t(b) & 0x7FFu) | (uint32_t(g) & 0x7FFu) << 12);
}

// The TEV's sums (US 7,034,828): (d + bias +- lerp(a, b, c)) x scale, in whole numbers.
void tev_sums(Target& t, Stream& st) {
    constexpr uint32_t kZero = 15u << 4 | 15u << 8 | 15u << 12, kZeroAlpha = 7u << 7 | 7u << 10 | 7u << 13, kClamp = 1u << 19;
    // a, b, c, d from C0, C1, C2, PREV; and what is to come out. In 256ths the lerp is 256 a + (b - a) c', c' one more
    // than c from 128 up; the sum of a scale of one, two or four rounds it with 128 (127 to take it off), a half's not at all.
    // Alpha is the other way about: a half's is rounded so, and at the other scales its fraction is dropped (observed, no public source).
    struct Case { int a, b, c, d; uint32_t bias, minus, scale; int want; const char* what; int alpha = -1; };  // alpha: where it differs
    static constexpr Case kCases[] = {
        {0, 1, 128, 0, 0, 0, 0, 1, "129/256 rounds up", 0},
        {0, 1, 127, 0, 0, 0, 0, 0, "127/256 rounds down"},
        {0, 2, 64, 0, 0, 0, 0, 1, "a half, added, rounds up", 0},
        {0, 2, 64, 10, 0, 1, 0, 10, "a half, taken off, rounds down"},
        {0, 1, 128, 10, 0, 1, 0, 9, "129/256 taken off", 10},
        {100, 200, 128, 0, 0, 0, 0, 150, "halfway"},              // 25600 + 12900 = 38500, 150.4
        {100, 200, 255, 0, 0, 0, 0, 200, "c of 255 is all of b"},
        {200, 100, 0, 0, 0, 0, 0, 200, "c of 0 is all of a"},
        {255, 0, 64, 0, 0, 0, 0, 191, "downwards"},               // 65280 - 16320 = 48960, 191.25
        {0, 0, 0, 10, 1, 0, 0, 138, "bias of a half"},
        {0, 0, 0, 200, 2, 0, 0, 72, "bias of a half off"},
        {0, 0, 0, 200, 2, 0, 1, 144, "the bias is scaled too"},
        {0, 1, 128, 10, 0, 0, 1, 21, "twice: 258/256"},
        {0, 1, 64, 10, 0, 0, 1, 21, "twice: 128/256, up", 20},
        {0, 1, 64, 10, 0, 1, 1, 20, "twice: 128/256 off, down"},
        {0, 1, 128, 10, 0, 0, 2, 42, "four times: 516/256"},
        {0, 1, 160, 10, 0, 0, 2, 43, "four times: 644/256", 42},
        {0, 1, 160, 10, 0, 1, 2, 37, "four times: 644/256 off", 38},
        {0, 3, 128, 10, 0, 0, 3, 5, "half: 387/256 isn't rounded, but for alpha", 6},  // (10 + 1) / 2; alpha (10 + 2) / 2
        {0, 3, 128, 10, 0, 1, 3, 4, "half: 387/256 off"},            // (10 - 1) / 2; alpha (10 - 2) / 2
        {0, 3, 128, 11, 0, 1, 3, 5, "half: 387/256 off 11", 4},      // (11 - 1) / 2; alpha (11 - 2) / 2
        {0, 2, 64, 10, 0, 1, 3, 5, "half: 128/256 off, down"},       // (with 128 alpha would be (10 - 1) / 2)
        {200, 200, 0, 55, 0, 0, 3, 127, "half of 255"},
        {200, 200, 0, 100, 0, 0, 0, 255, "over white is white"},
        {200, 200, 0, 100, 0, 1, 0, 0, "under black is black"},
        {-1, -1, 0, 0, 0, 0, 0, 255, "a of -1 is 255"},
        {256, 256, 0, 7, 0, 0, 0, 7, "a of 256 is 0"},
        {0, 100, 511, 0, 0, 0, 0, 100, "c of 511 is 255"},
        {50, 50, 0, -20, 0, 0, 0, 30, "d keeps its sign"},
        {50, 50, 0, 300, 0, 1, 0, 250, "d keeps what is over 255"},
    };
    Tiles c(t, st);
    for (const Case& k : kCases) {
        const uint32_t how = combiner_bits(k.bias, k.minus, k.scale, 1);
        tev_register(st, 0, k.d, k.d, k.d, k.d), tev_register(st, 1, k.a, k.a, k.a, k.a);
        tev_register(st, 2, k.b, k.b, k.b, k.b), tev_register(st, 3, k.c, k.c, k.c, k.c);
        st.bp(0xC0, 2u << 12 | 4u << 8 | 6u << 4 | 0u | how), st.bp(0xC1, kZeroAlpha | 7u << 4 | kClamp);
        st.bp(0x00, 1u << 4);
        c.tile(), c.want(std::string("colour, ") + k.what, k.want, k.want, k.want);
        // Alpha, through a second stage that shows it.
        st.bp(0xC0, kZero | 15u | kClamp), st.bp(0xC1, 1u << 13 | 2u << 10 | 3u << 7 | 0u << 4 | how);
        st.bp(0xC2, kZero | 1u | kClamp), st.bp(0xC3, kZeroAlpha | kClamp);
        st.bp(0x00, 1u << 4 | 1u << 10);
        const int alpha = k.alpha < 0 ? k.want : k.alpha;
        c.tile(), c.want(std::string("alpha, ") + k.what, alpha, alpha, alpha);
    }
    c.finish("TEV sums");

    // Results left unclamped: eleven bits and a sign, read back whole as d and as a byte as a.
    // Each case is a row of stages: d is PREV, a (and so the lerp) as given, added or taken off.
    struct Step { uint32_t a; bool minus, clamped; };  // a: 2 C0, 12 one (255), 0 PREV, 15 zero
    struct Chain { const char* what; int prev, c0; std::vector<Step> steps; int want; bool d_zero_last; };
    const std::vector<Chain> chains = {
        {"-10 read as a is 246", 10, 20, {{2, true, false}, {0, false, true}}, 246, true},
        {"-10 read as d is under black", 10, 20, {{2, true, false}, {15, false, true}}, 0, false},
        {"-10 read as d, and 20", 10, 20, {{2, true, false}, {2, false, true}}, 10, false},
        {"400 read as a is 144", 200, 200, {{2, false, false}, {0, false, true}}, 144, true},
        {"400 read as d, less 255", 200, 200, {{2, false, false}, {12, true, true}}, 145, false},
        {"no higher than 1023", 1000, 20, {{12, false, false}, {12, true, false}, {12, true, false}, {12, true, false}, {2, true, true}}, 238, false},
        {"no lower than -1024", -1000, 20, {{12, true, false}, {12, false, false}, {12, false, false}, {12, false, false}, {12, false, false}, {2, false, true}}, 16, false},
        {"a last result of -10 is shown as its byte", 10, 20, {{2, true, false}}, 246, false},
        {"a last result of 400 is shown as its byte", 200, 200, {{2, false, false}}, 144, false},
    };
    for (const Chain& k : chains) {
        tev_register(st, 0, k.prev, k.prev, k.prev, k.prev), tev_register(st, 1, k.c0, k.c0, k.c0, k.c0);
        for (uint32_t i = 0; i < k.steps.size(); ++i) {
            const Step& s = k.steps[i];
            const uint32_t d = k.d_zero_last && i + 1 == k.steps.size() ? 15u : 0u;
            st.bp(0xC0 + 2 * i, s.a << 12 | s.a << 8 | 15u << 4 | d | combiner_bits(0, s.minus, 0, s.clamped)), st.bp(0xC1 + 2 * i, kZeroAlpha | kClamp);
        }
        st.bp(0x00, 1u << 4 | uint32_t(k.steps.size() - 1) << 10);
        c.tile(), c.want(k.what, k.want, k.want, k.want);
    }
    // The registers a stage writes, colour and alpha apart: C1's colour and C2's alpha, added up by the next.
    tev_register(st, 1, 10, 20, 30, 40);
    st.bp(0xC0, kZero | 2u | combiner_bits(0, 0, 0, 1, 2)), st.bp(0xC1, kZeroAlpha | 1u << 4 | combiner_bits(0, 0, 0, 1, 3));
    st.bp(0xC2, 7u << 12 | 7u << 8 | 15u << 4 | 4u | kClamp), st.bp(0xC3, kZeroAlpha | kClamp);
    st.bp(0x00, 1u << 4 | 1u << 10);
    c.tile(), c.want("results to C1 and to C2's alpha", 50, 60, 70);
    c.finish("TEV registers");
}

// Compare mode: d, and c where a is above (or equal to) b, by one byte, two, three, or each its own.
void tev_compares(Target& t, Stream& st) {
    constexpr uint32_t kZero = 15u << 4 | 15u << 8 | 15u << 12, kZeroAlpha = 7u << 7 | 7u << 10 | 7u << 13, kClamp = 1u << 19;
    struct Colors { int a[3], b[3]; };
    static constexpr Colors kColors[3] = {{{10, 20, 30}, {10, 21, 29}}, {{0, 22, 30}, {255, 21, 30}}, {{9, 8, 7}, {9, 8, 7}}};
    // Which components pass, red in bit 0. First: red equal, green below, blue above. Second: red below,
    // green above, blue equal, so as two bytes and as three a is above. Third: all equal.
    static constexpr int kPass[3][8] = {{0, 7, 0, 0, 7, 0, 4, 1}, {0, 0, 7, 0, 7, 0, 2, 4}, {0, 7, 0, 7, 0, 7, 0, 7}};
    static const char* const kNames[8] = {"red above", "red equal", "green and red above", "green and red equal", "all above", "all equal", "each above", "each equal"};
    Tiles c(t, st);
    tev_register(st, 0, 5, 5, 5, 5), tev_register(st, 3, 128, 128, 128, 128);  // d; c (which stays 128, not 129)
    for (int set = 0; set < 3; ++set) {
        const Colors& k = kColors[set];
        const bool alpha_above = set == 0, alpha_equal = set == 1;
        tev_register(st, 1, k.a[0], k.a[1], k.a[2], 50), tev_register(st, 2, k.b[0], k.b[1], k.b[2], alpha_above ? 40 : alpha_equal ? 50 : 60);
        for (uint32_t op = 0; op < 8; ++op) {
            const uint32_t how = combiner_bits(3, op & 1, op >> 1, 1);
            const std::string name = std::string(kNames[op]) + ", colours " + std::to_string(set + 1);
            const int pass = kPass[set][op];
            st.bp(0xC0, 2u << 12 | 4u << 8 | 6u << 4 | 0u | how), st.bp(0xC1, kZeroAlpha | 7u << 4 | kClamp);
            st.bp(0x00, 1u << 4);
            c.tile(), c.want("colour, " + name, pass & 1 ? 133 : 5, pass & 2 ? 133 : 5, pass & 4 ? 133 : 5);
            // Alpha compares the colours' a and b, but for the last two: its own.
            const bool passes = op == 6 ? alpha_above : op == 7 ? alpha_equal : pass != 0;
            st.bp(0xC0, 2u << 12 | 4u << 8 | 15u << 4 | 15u | kClamp), st.bp(0xC1, 1u << 13 | 2u << 10 | 3u << 7 | 0u << 4 | how);
            st.bp(0xC2, kZero | 1u | kClamp), st.bp(0xC3, kZeroAlpha | kClamp);
            st.bp(0x00, 1u << 4 | 1u << 10);
            c.tile(), c.want("alpha, " + name, passes ? 133 : 5, passes ? 133 : 5, passes ? 133 : 5);
        }
    }
    c.finish("TEV compares");
}

// One stage to sixteen, each adding ten and each reading a constant of its own choosing.
void stage_counts(Target& t, Stream& st) {
    Tiles c(t, st);
    for (uint32_t k = 0; k < 4; ++k) tev_register(st, k, int(k) + 9, int(k) + 9, int(k) + 9, 255, true);  // K0-K3: 9 to 12
    for (uint32_t i = 0; i < 8; ++i) {  // stage n's constant: K(n mod 4), whole
        const uint32_t even = 12 + 2 * i % 4, odd = 12 + (2 * i + 1) % 4;
        st.bp(0xF6 + i, (i % 2 ? 2u | 3u << 2 : 0u | 1u << 2) | even << 4 | odd << 14);
    }
    int sum = 0;
    for (uint32_t n = 0; n < 16; ++n) {
        st.bp(0xC0 + 2 * n, 14u << 12 | 14u << 8 | 15u << 4 | (n ? 0u : 15u) | 1u << 19), st.bp(0xC1 + 2 * n, 7u << 4 | 7u << 7 | 7u << 10 | 7u << 13 | 1u << 19);
        st.bp(0x00, 1u << 4 | n << 10);
        sum += int(n % 4) + 9;
        c.tile(), c.want(std::to_string(n + 1) + " stages", sum, sum, sum);
    }
    c.finish("TEV stages");
}

// A 16x16 texture whose texel in column x of row y is 16 y + x.
constexpr uint32_t kNumbers = 0x009C0000u;
void numbered_texture(Stream& st) {
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x) guest(kNumbers)[(y / 4 * 2 + x / 8) * 32 + y % 4 * 8 + x % 8] = uint8_t(16 * y + x);
    st.texture(kNumbers, 16, 16, 1);
    st.bp(0xC0, 8u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19);
}
constexpr float texels(float n) { return n / 16.0f; }

// Texture coordinates made from the vertex (YAGCD 0x1040-0x1057). Each case ends on texel (5, 2), number 37, unless it says otherwise.
void texture_coordinates(Target& t, Stream& st) {
    Tiles c(t, st);
    numbered_texture(st);
    const auto rows = [&](std::initializer_list<float> twelve) { st.xff(30 * 4, twelve); };
    const auto identity = [&] { rows({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}); };
    const auto tile = [&](const char* what, float s, float v, int want = 37) { c.tile(0xFFFFFFFFu, true, texels(s), texels(v)), c.want(what, want, want, want); };
    constexpr uint32_t kThree = 2, kABC = 4, kUv0 = 5u << 7;
    tile("two rows", 5.5f, 2.5f);
    rows({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 2});
    tile("two rows leave the third alone", 5.5f, 2.5f);
    st.xf(0x1040, {kThree | kUv0});
    tile("three rows: divided by q", 11, 5);
    rows({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0});
    tile("no q: halved, not divided", 11, 5);
    st.bp(0x80, 1u | 1u << 2);  // repeat
    tile("no q: halved, and no further than one", 43, 5, 32);  // 21.5 texels would be column 5; 16 is column 0
    st.bp(0x80, 0);
    rows({0, 0, texels(5.5f), 0, 0, 0, texels(2.5f), 0, 0, 0, 1, 0});
    st.xf(0x1040, {kABC | kUv0});
    tile("a texture coordinate's third component is one", 1, 1);
    st.xf(0x1040, {kABC | 0u << 7});  // z is -0.1
    rows({0, 0, texels(-55), 0, 0, 0, texels(-25), 0, 0, 0, 1, 0});
    tile("from the position", 0, 0);
    st.xf(0x1040, {0u << 7});
    rows({0, 0, texels(5.5f), 0, 0, 0, texels(2.5f), 0, 0, 0, 1, 0});
    tile("from the position's first two components", 0, 0);
    st.xf(0x1040, {kABC | 8u << 7});  // texture coordinate 3, which the vertex hasn't: (0, 0, 1, 1)
    rows({9, 9, texels(5), texels(0.5f), 9, 9, texels(2), texels(0.5f), 0, 0, 1, 0});
    tile("from an attribute the vertex hasn't", 3, 3);
    st.xf(0x1040, {kABC | 1u << 7});
    rows({texels(5.5f), 0, 0, 0, 0, texels(2.5f), 0, 0, 0, 0, 1, 0});
    const float ones[3] = {1, 1, 1};
    c.tile(0xFFFFFFFFu, true, 0, 0, ones, 3), c.want("from the normal, as the vertex has it", 37, 37, 37);
    identity();

    // Transformed twice.
    st.xf(0x1040, {kUv0}), st.xf(0x1012, {1}), st.xf(0x1050, {61});
    st.xff(0x0500 + 61 * 4, {0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0});
    tile("a second matrix: s and t changed over", 2.5f, 5.5f);
    st.xff(0x0500 + 61 * 4, {0, 0, texels(5), texels(0.5f), 0, 0, texels(2), texels(0.5f), 0, 0, 0, 1});
    tile("a second matrix has q and one to work with", 1, 1);
    rows({3 * 16, 0, 0, 0, 0, 4 * 16, 0, 0, 0, 0, 0, 0});  // from (1, 1) texels: (3, 4, 0), at length one (0.6, 0.8, 0)
    st.xf(0x1040, {kThree | kUv0}), st.xf(0x1050, {61u | 0x100u});
    st.xff(0x0500 + 61 * 4, {texels(5.5f) / 0.6f, 0, 0, 0, 0, texels(2.5f) / 0.8f, 0, 0, 0, 0, 0, 1});
    tile("made unit length before the second matrix", 1, 1);
    st.xf(0x1012, {0});
    identity();

    // From the colours: 88/255 is 5.5 texels, 40/255 2.5.
    st.xf(0x1040, {2u << 4});
    c.tile(0x582863FFu, true, 0, 0), c.want("from colour 0's red and green", 37, 37, 37);
    st.xf(0x1040, {3u << 4}), st.xf(0x100F, {0}), st.xf(0x100D, {0x582863FFu});
    tile("from colour 1, of one channel", 0, 0);

    // Emboss: coordinate 1 is coordinate 0 moved along tangent and binormal by the light's direction, (0.6, 0.8, 0) here.
    st.xf(0x103F, {2}), st.xf(0x1040, {kUv0, 1u << 4 | 0u << 12 | 3u << 15});
    st.bp(0x32, 15), st.bp(0x33, 15), st.bp(0x28, 1u << 6 | 1u << 3);
    st.xff(0x0400, {1, 0, 0, 0, 1, 0, 0, 0, 1});
    st.xff(0x060A + 16 * 3, {6e6f, 8e6f, 0});
    const float nbt[9] = {0, 0, 1, texels(5), 0, 0, 0, texels(2.5f), 0};  // 5 x 0.6 is 3 texels, 2.5 x 0.8 is 2
    c.tile(0xFFFFFFFFu, true, texels(2.5f), texels(0.5f), nbt, 9), c.want("emboss", 37, 37, 37);
    c.finish("texture coordinates");
}

// Indirect textures (US 7,002,591): the texel of map 1 (alpha, blue and green are s, t and u) moves the
// coordinate stage 0 samples the numbered texture at. A matrix element of 512 is a half.
void indirect_cases(Target& t, Stream& st) {
    constexpr uint32_t kMoves = 0x009C2000u;
    uint32_t textures = 0;
    Tiles c(t, st);
    numbered_texture(st);
    st.bp(0x00, 1u | 1u << 4 | 1u << 16), st.bp(0x27, 1u), st.bp(0x25, 0);
    st.bp(0x81, 0), st.bp(0x85, 0), st.bp(0x89, 3u | 3u << 10 | 6u << 20);  // map 1: RGBA8, 4x4
    const auto moves = [&](uint32_t s, uint32_t tt, uint32_t u) {
        const uint32_t where = kMoves + 64 * textures++;
        for (uint32_t i = 0; i < 16; ++i) guest(where)[2 * i] = uint8_t(s), guest(where)[2 * i + 1] = 0, guest(where)[32 + 2 * i] = uint8_t(u), guest(where)[33 + 2 * i] = uint8_t(tt);
        st.bp(0x95, where >> 5);
    };
    // Matrix 0: its two rows and the stored scale (17 more than the exponent).
    const auto matrix = [&](std::initializer_list<int> six, uint32_t scale) {
        const int* m = six.begin();
        for (uint32_t k = 0; k < 3; ++k) st.bp(0x06 + k, (uint32_t(m[k]) & 0x7FFu) | (uint32_t(m[3 + k]) & 0x7FFu) << 11 | (scale >> (2 * k) & 3u) << 22);
    };
    const auto tile = [&](const std::string& what, uint32_t word, float s, float v, int want = 37) {
        st.bp(0x10, word), c.tile(0xFFFFFFFFu, true, texels(s), texels(v)), c.want(what, want, want, want);
    };
    constexpr uint32_t kMatrix0 = 1u << 9, kBiasS = 1u << 4, kBiasT = 2u << 4;
    // A half, times 1/8 (the seven bits of fraction, less the matrix's ten), times 2: 128, a texel.
    matrix({512, 0, 0, 0, 512, 0}, 18);
    moves(3, 1, 200), tile("8-bit offsets", kMatrix0, 2.5f, 1.5f);
    tile("no matrix, no offset", 1u << 7, 5.5f, 2.5f);
    moves(131, 129, 0), tile("8-bit offsets less 128", kMatrix0 | kBiasS | kBiasT, 2.5f, 1.5f);
    moves(2 << 3 | 7, 1 << 3 | 7, 0), tile("5-bit offsets, s one more", 1u << 2 | kMatrix0 | kBiasS, 2.5f, 1.5f);
    moves(2 << 4 | 15, 1 << 4 | 15, 0), tile("4-bit offsets, s one more", 2u << 2 | kMatrix0 | kBiasS, 2.5f, 1.5f);
    moves(2 << 5 | 31, 1 << 5 | 31, 0), tile("3-bit offsets, s one more", 3u << 2 | kMatrix0 | kBiasS, 2.5f, 1.5f);
    matrix({0, 0, 512, 512, 0, 0}, 18);
    moves(1, 9, 3), tile("s from u, t from s", kMatrix0, 2.5f, 1.5f);
    matrix({-512, 0, 0, 0, 512, 0}, 18);
    moves(3, 1, 0), tile("a negative element", kMatrix0, 8.5f, 1.5f);
    matrix({512, 0, 0, 0, 512, 0}, 16);
    moves(12, 4, 0), tile("a smaller scale", kMatrix0, 2.5f, 1.5f);
    matrix({32, 0, 0, 0, 32, 0}, 22);  // 1/32, times 32: a texel
    moves(3, 1, 0), tile("a larger scale", kMatrix0, 2.5f, 1.5f);
    // The matrices made of the coordinate: it, times an offset's 256ths. 2.5 and 1.5 times 1.5 are 3.75 and 2.25.
    matrix({0, 0, 0, 0, 0, 0}, 17);
    moves(128, 0, 0), tile("the S matrix", kMatrix0 | 1u << 11, 2.5f, 1.5f, 35);
    moves(0, 128, 0), tile("the T matrix", kMatrix0 | 2u << 11, 2.5f, 1.5f, 35);
    // The direct coordinate's wrap, where the sampler would clamp.
    for (uint32_t mode = 1; mode <= 5; ++mode) {
        const float size = float(512 >> mode);
        tile("s wrapped at " + std::to_string(512 >> mode), mode << 13, size + 5.5f, 2.5f);
        tile("t wrapped at " + std::to_string(512 >> mode), mode << 16, 5.5f, size + 2.5f);
    }
    matrix({512, 0, 0, 0, 512, 0}, 18);
    moves(5, 2, 0), tile("the direct coordinate dropped", kMatrix0 | 6u << 13 | 6u << 16, 9.5f, 9.5f);
    // The lookup's own coordinate, halved: texel (5, 1) of the numbers, 21, where unhalved it is (10, 2), 42.
    // Offsets of 21/16 texel from 10.5 and 2.5: 11.8 and 3.8.
    st.bp(0x27, 0), st.bp(0x25, 0x11), matrix({64, 0, 0, 0, 64, 0}, 17);
    tile("the lookup's coordinate halved", kMatrix0, 10.5f, 2.5f, 3 * 16 + 11);
    // Two lookups, the second (map 2) used.
    st.bp(0x25, 0), st.bp(0x27, 1u | 2u << 6), st.bp(0x00, 1u | 1u << 4 | 2u << 16), matrix({512, 0, 0, 0, 512, 0}, 18);
    moves(3, 1, 0), st.bp(0x82, 0), st.bp(0x86, 0), st.bp(0x8A, 3u | 3u << 10 | 6u << 20), st.bp(0x96, (kMoves + 64 * (textures - 1)) >> 5);
    moves(9, 9, 9), tile("the second lookup", 1u | kMatrix0, 2.5f, 1.5f);
    tile("a lookup that isn't there moves nothing", 2u | kMatrix0, 5.5f, 2.5f);
    // Bump alpha, as a stage's rasterised colour, and with its top bits repeated below.
    st.bp(0x27, 1u);
    struct Bump { uint32_t format, byte; int plain, whole; };
    for (const Bump& b : {Bump{0, 0xFF, 0xF8, 0xFF}, Bump{1, 0x05, 0xA0, 0xA5}, Bump{2, 0x3A, 0xA0, 0xA5}, Bump{3, 0xF5, 0xA8, 0xAD}}) {
        st.bp(0xC0, 10u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19);
        moves(b.byte, 0, 0), st.bp(0x28, 1u << 6 | 5u << 7), tile("bump alpha of format " + std::to_string(b.format), b.format << 2 | 1u << 7, 0, 0, b.plain);
        st.bp(0x28, 1u << 6 | 6u << 7), tile("bump alpha, normalised, of format " + std::to_string(b.format), b.format << 2 | 1u << 7, 0, 0, b.whole);
    }
    moves(0, 0x80, 0), st.bp(0x28, 1u << 6 | 5u << 7), tile("bump alpha from t", 2u << 7, 0, 0, 0x80);
    moves(0, 0, 0x40), tile("bump alpha from u", 3u << 7, 0, 0, 0x40);
    // A second stage that adds the first's coordinate to its own: twice (2.75, 1.25), and with its own dropped, once.
    st.bp(0x28, 1u << 6 | 1u << 18), st.bp(0x00, 1u | 1u << 4 | 1u << 10);
    st.bp(0xC2, 8u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19), st.bp(0xC3, 7u << 4 | 7u << 7 | 7u << 10 | 7u << 13 | 1u << 19);
    st.bp(0x11, 1u << 20), tile("the stage before's coordinate added", 0, 2.75f, 1.25f);
    st.bp(0x11, 1u << 20 | 6u << 13 | 6u << 16), tile("the stage before's coordinate alone", 0, 5.5f, 2.5f);
    st.bp(0x10, 0), st.bp(0x11, 0), st.bp(0x00, 1u << 4);
    c.finish("indirect textures");
}

// Fog (US 6,580,430) in perspective: A / (B - z), z shifted, less C. Here z is a half, halved again: 1/4 over 3/4 - 1/4
// is a half, less 1/8: 3/8. Then the five curves of 3/8, and red mixed with blue in 256ths.
void fog_curves(Target& t, Stream& st) {
    Tiles c(t, st);
    const auto top20 = [](float v) { return f2u(v) >> 12; };
    st.bp(0xEE, top20(0.25f)), st.bp(0xEF, 0xC00000), st.bp(0xF0, 1), st.bp(0xF2, 0x0000FF);
    struct Curve { uint32_t kind; int part; const char* what; };
    static constexpr Curve kCurves[] = {{0, 0, "none"}, {2, 96, "linear"}, {4, 224, "exponential"},  // 1 - 2^-3
                                        {5, 139, "exponential squared"},                                // 1 - 2^-1.125 = 0.5415
                                        {6, 8, "backward exponential"},                                 // 2^-5
                                        {7, 29, "backward exponential squared"}};                       // 2^-3.125 = 0.1146
    for (const Curve& k : kCurves) {
        st.bp(0xF1, top20(0.125f) | k.kind << 21);
        c.tile(0xFF0000FFu, false, 0, 0, nullptr, 0, -0.5f), c.want(std::string("perspective, ") + k.what, 255 * (256 - k.part) / 256, 0, 255 * k.part / 256, 1);
    }
    st.bp(0xEF, 0x800000), st.bp(0xF0, 0), st.bp(0xEE, top20(1.0f)), st.bp(0xF1, 2u << 21);
    c.tile(0xFF0000FFu, false, 0, 0, nullptr, 0, -0.9f), c.want("past B: below nothing, so none", 255, 0, 0, 1);
    st.bp(0xF1, 0);
    c.finish("fog");
}

// Z textures (US 6,664,958): the depth a green tile writes, by whether a red one at a half then hides it.
void ztexture_cases(Target& t, Stream& st) {
    constexpr uint32_t kI8 = 0x009C4000u, kIA8 = 0x009C4040u, kColor = 0x009C4080u;
    Tiles c(t, st);
    std::memset(guest(kI8), 0x10, 32);
    for (uint32_t i = 0; i < 16; ++i) {
        guest(kIA8)[2 * i] = 0x01, guest(kIA8)[2 * i + 1] = 0xFF;                              // alpha 1, intensity FF: 01FF
        guest(kColor)[2 * i] = 0xFF, guest(kColor)[2 * i + 1] = 0x7F, guest(kColor)[32 + 2 * i] = 0x80, guest(kColor)[33 + 2 * i] = 0x90;  // 7F8090
    }
    struct Case { const char* what; uint32_t texture, format, kind, how, bias; float z; bool nearer; };
    static constexpr Case kCases[] = {
        {"8 bits in place of the depth", kI8, 1, 0, 2, 0x7FFFE0, -0.9f, true},          // 7FFFF0
        {"8 bits in place, behind", kI8, 1, 0, 2, 0x800000, -0.1f, false},              // 800010
        {"8 bits added to the depth", kI8, 1, 0, 1, 0x300000, -0.25f, true},            // 700010
        {"8 bits added, behind", kI8, 1, 0, 1, 0x500000, -0.25f, false},                // 900010 (in place: 500010)
        {"a sum past 24 bits starts again", kI8, 1, 0, 1, 0xF00000, -0.25f, true},      // 300010
        {"16 bits: alpha is the high byte", kIA8, 3, 1, 2, 0x7FFD00, -0.9f, true},      // 7FFEFF (the other way 80FC01)
        {"24 bits: red is the high byte", kColor, 6, 2, 2, 0, -0.9f, true},             // 7F8090
        {"24 bits, behind", kColor, 6, 2, 2, 0x010000, -0.1f, false},                   // 808090
    };
    for (const Case& k : kCases) {
        st.texture(k.texture, k.format == 1 ? 8 : 4, 4, k.format);
        st.bp(0xC0, 10u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19);
        st.bp(0xF4, k.bias), st.bp(0xF5, k.kind | k.how << 2);
        c.tile(0x00FF00FFu, true, 0.5f, 0.5f, nullptr, 0, k.z);
        st.bp(0xF5, 0), st.xf(0x103F, {0}), st.bp(0x28, 0);
        c.tile(0xFF0000FFu, false, 0, 0, nullptr, 0, -0.5f);
        c.want(k.what, k.nearer ? 0 : 255, k.nearer ? 255 : 0, 0);
    }
    c.finish("Z textures");
}

// What becomes of the TEV's result: an alpha of one, six bits a channel, the dither.
void pixel_output(Target& t, Stream& st) {
    {
        Tiles c(t, st);
        const auto added = [&](uint32_t alpha, int want, const char* what) {
            st.bp(0x41, 1u << 3), c.tile(0x646464FFu);
            st.bp(0x41, 1u | 1u << 3 | 1u << 5 | 4u << 8);  // the source by its alpha, added
            c.tile(0xFFFFFF00u | alpha), c.want(what, want, want, want);
            st.bp(0x41, 1u << 3);
        };
        added(0, 100, "an alpha of 0 adds nothing");
        added(1, 100, "an alpha of 1 adds nothing (as this renderer has it: no source)");
        added(2, 102, "an alpha of 2 adds two");
        c.finish("alpha to the blend");
    }
    {
        Tiles c(t, st);
        st.bp(0x43, 1);
        c.tile(0x818181FFu), c.want("129 at six bits", 130, 130, 130, 1);  // 32/63, stored in eight bits
        c.tile(0x7F0304FFu), c.want("127, 3 and 4 at six bits", 125, 0, 4, 1);
        c.tile(0xFFFFFFFFu), c.want("white at six bits", 255, 255, 255);
        // Dithered: 122 less its top two bits' 1, with 0, 2, 3 and 1 added by the pixel: only 124 is a step up, at
        // even columns of odd lines.
        st.bp(0x41, 1u << 2 | 1u << 3);
        stream_quad(st, 0, 480, 640, 528, -0.1f, 0x7A7A7AFFu);
        st.end_frame(), st.send();
        const auto px = t.shown();
        bool ok = true;
        for (int y = 500; y < 504; ++y)
            for (int x = 300; x < 304; ++x) ok = ok && (at(px, x, y)[0] >= 124) == (x % 2 == 0 && y % 2 == 1);
        check(ok, "the dither's four pixels: " + rgb(at(px, 300, 500)) + " | " + rgb(at(px, 301, 500)) + " | " + rgb(at(px, 300, 501)) + " | " + rgb(at(px, 301, 501)));
        for (size_t i = 0; i < c.wants.size(); ++i)
            check(near(at(px, int(i) * Tiles::kSize + 20, 20), c.wants[i].r, c.wants[i].g, c.wants[i].b, c.wants[i].tolerance), c.wants[i].what + ": " + rgb(at(px, int(i) * Tiles::kSize + 20, 20)));
        stream_begin(st);
        st.bp(0x43, 0), st.bp(0x41, 1u << 3);
    }
}

// The alpha test by sample at 2x and 8x too: along the test's edge the pixels take as many values
// between as there are samples to a pixel, no more, and elsewhere none.
void cover_counts(Target& t, Gx& g) {
    const unsigned before = t.renderer.msaa();
    for (const unsigned n : {2u, 8u}) {
        t.renderer.set_msaa(n);
        if (t.renderer.msaa() != n) continue;  // (the device hasn't it)
        g.BP(0xF3, 128u | (4u << 16) | (7u << 19));
        draw(g, 0x80, {{100, 200, -0.5f, 255, 255, 255, 0}, {600, 200, -0.5f, 255, 255, 255, 40}, {600, 220, -0.5f, 255, 255, 255, 255},
                       {100, 220, -0.5f, 255, 255, 255, 215}});
        g.BP(0xF3, (7u << 16) | (7u << 19));
        const auto px = t.finish(g);
        int mixed = 0, odd = 0;
        for (int y = 201; y < 219; ++y)
            for (int x = 110; x < 590; ++x) {
                const int v = at(px, x, y)[0];
                mixed += v > 0 && v < 255;
                const double samples = v * double(n) / 255.0;
                odd += std::abs(samples - std::round(samples)) > 0.05 * n / 8.0 + 0.02;
            }
        check(mixed >= 100 && mixed <= 1500 && odd == 0, "the alpha test by sample at " + std::to_string(n) + "x: " + std::to_string(mixed) + " pixels mixed, " +
                                                             std::to_string(odd) + " of them by no whole number of samples");
    }
    t.renderer.set_msaa(before);
}

// A cut-out whose alpha rises steeply to 255 under a test of "greater than 79 and at most 255", as games
// write a one-sided test. The second half can't fail, alpha having eight bits; but a sample's alpha is
// reckoned from the pixel's and its slope, and may come out past 255. Every pixel at 255 has all its samples: beside
// one at 0 the least of them is at 255 - 255 x 7/16 = 143. So it is white, not grey.
void steep_cutout(Target& t, Gx& g) {
    const unsigned before = t.renderer.msaa();
    for (const unsigned n : {2u, 4u, 8u}) {
        t.renderer.set_msaa(n);
        if (t.renderer.msaa() != n) continue;  // (the device hasn't it)
        g.BP(0xF3, 0x1CFF4Fu);
        g.BP(0xC1, (5u << 4) | (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19) | (2u << 20));  // four times the vertices' alpha, limited
        // Eight pixels long, the vertices' alpha rising by 10 to 31 a pixel; rightwards from even and odd columns, then downwards.
        constexpr int kLong = 8, kWide = 20;
        const auto step = [](int i) { return 10 + 3 * i; };
        const auto across = [](int i) { return 100 + 50 * i + (i & 1); };
        const auto down = [](int i) { return 300 + (i & 1); };
        for (int i = 0; i < 8; ++i) {
            const uint8_t top = uint8_t(step(i) * kLong);
            const float x = float(across(i)), y = float(down(i));
            draw(g, 0x80, {{x, 200, -0.5f, 255, 255, 255, 0}, {x + kLong, 200, -0.5f, 255, 255, 255, top}, {x + kLong, 200 + kWide, -0.5f, 255, 255, 255, top},
                           {x, 200 + kWide, -0.5f, 255, 255, 255, 0}});
            draw(g, 0x80, {{x, y, -0.5f, 255, 255, 255, 0}, {x + kWide, y, -0.5f, 255, 255, 255, 0}, {x + kWide, y + kLong, -0.5f, 255, 255, 255, top},
                           {x, y + kLong, -0.5f, 255, 255, 255, top}});
        }
        g.BP(0xF3, (7u << 16) | (7u << 19));
        g.color_from(10, 5);
        const auto px = t.finish(g);
        int full = 0, lost = 0;
        for (int i = 0; i < 8; ++i)
            for (int k = 0; k < kLong - 1; ++k) {  // (not the last: the console's sample, 1/12 on, leaves an 8x one outside the edge)
                if (4 * step(i) * (2 * k + 1) / 2 < 255 + 4) continue;  // (the pixel's middle is short of 255, or nearly)
                for (int w = 1; w < kWide - 1; ++w)
                    for (const uint8_t* p : {at(px, across(i) + k, 200 + w), at(px, across(i) + w, down(i) + k)}) ++full, lost += p[0] != 255;
            }
        check(full > 0 && lost == 0, "a steep cut-out tested \"at most 255\" loses no sample at " + std::to_string(n) + "x: " + std::to_string(lost) + " of " +
                                         std::to_string(full) + " pixels lack some");
    }
    t.renderer.set_msaa(before);
}

// Constant alpha (BP 0x42) with every kind of blending, over a depth that hides the draw on the right: the colour
// blends by the TEV's alpha, and the EFB's alpha is the constant where the draw is seen, there alone. Colours are in
// red; then green is added by the EFB's alpha, which shows it (six bits: 90 is 89). `exact` false: a device without
// dual-source blending, where a blend by the source's alpha keeps that alpha (64 is 65).
void constant_alpha_ways(Target& t, Gx& g, bool exact, const char* how) {
    constexpr uint32_t kOn = 1u << 3 | 1u << 4;  // colour and alpha written
    struct Way {
        const char* name;
        uint32_t blend;
        int red;
        bool by_source;
    };
    constexpr Way kWays[] = {{"no blending", 0, 100, false},
                             {"added", 1u | 1u << 5 | 1u << 8, 150, false},
                             {"by the source's alpha", 1u | 5u << 5 | 4u << 8, 62, true},
                             {"by both alphas", 1u | 7u << 5 | 4u << 8, 45, true},
                             {"subtracted", 1u | 1u << 11, 0, false}};
    const auto rect = [&](float x0, float x1, float z, uint8_t r, uint8_t gr, uint8_t a) {
        draw(g, 0x80, {{x0, 100, z, r, gr, 0, a}, {x1, 100, z, r, gr, 0, a}, {x1, 200, z, r, gr, 0, a}, {x0, 200, z, r, gr, 0, a}});
    };
    for (const Way& w : kWays) {
        g.BP(0x43, 1), g.BP(0x41, kOn);  // RGBA6_Z24
        rect(100, 300, -0.5f, 48, 0, 150), rect(200, 300, -0.1f, 48, 0, 150);
        g.BP(0x42, 1u << 8 | 90u), g.BP(0x41, kOn | w.blend);
        rect(100, 300, -0.3f, 100, 0, 64);
        g.BP(0x42, 0), g.BP(0x40, 0), g.BP(0x41, 1u | 1u << 3 | 1u << 5 | 6u << 8);  // by the EFB's alpha, added
        rect(100, 300, -0.3f, 0, 255, 255);
        g.BP(0x40, 1u | 3u << 1 | 1u << 4), g.BP(0x41, 1u << 3), g.BP(0x43, 0);
        const auto px = t.finish(g);
        const uint8_t *seen = at(px, 150, 150), *hidden = at(px, 250, 150);
        check(near(seen, w.red, exact || !w.by_source ? 89 : 65, 0, 5) && near(hidden, 48, 150, 0, 5),
              std::string("a constant alpha, ") + w.name + ", " + how + ": " + rgb(seen) + " | behind " + rgb(hidden));
    }
}

// Frames that end with nothing drawn or copied since the one before: the picture stays, and what comes after is drawn.
void nothing_drawn(Target& t, Gx& g) {
    quad(g, 100, 100, 200, 200, -0.5f, 10, 200, 30);
    const auto first = t.finish(g, false), second = t.finish(g, false), third = t.finish(g, true);
    check(near(at(first, 150, 150), 10, 200, 30) && first == second && second == third, "two frames in a row with nothing drawn keep the picture");
    quad(g, 100, 100, 200, 200, -0.5f, 200, 10, 30);
    const auto after = t.finish(g);
    check(near(at(after, 150, 150), 200, 10, 30) && near(at(after, 50, 150), 0, 0, 0), "and the next is drawn");
}

// A cut-out whose depth is tested, and written, before texturing (BP 0x43 bit 6).
void early_edge(Target& t, Gx& g) {
    const unsigned before = t.renderer.msaa();
    // The test's edge along a slope of alpha, on black: the same picture wherever Z is, smoothed with multisampling and
    // hard without. With red behind it, none shows through where Z came first: the dropped samples kept their depth.
    // (Hard with it too, so unlike, where Renderer::early_cover says no: Metal.)
    for (const unsigned samples : {1u, 2u, 4u, 8u}) {
        t.renderer.set_msaa(samples);
        if (t.renderer.msaa() != samples) continue;
        const auto edge = [&](bool early, bool behind) {
            g.BP(0x43, early ? 1u << 6 : 0u), g.BP(0xF3, 128u | (4u << 16) | (7u << 19));
            draw(g, 0x80, {{100, 200, -0.2f, 0, 255, 0, 0}, {600, 200, -0.2f, 0, 255, 0, 40}, {600, 220, -0.2f, 0, 255, 0, 255}, {100, 220, -0.2f, 0, 255, 0, 215}});
            g.BP(0x43, 0), g.BP(0xF3, (7u << 16) | (7u << 19));
            if (behind) quad(g, 100, 200, 600, 220, -0.5f, 255, 0, 0);
            return t.finish(g);
        };
        const auto late = edge(false, false), first = edge(true, false), over = edge(true, true);
        int mixed = 0, differ = 0, red = 0;
        for (int y = 201; y < 219; ++y)
            for (int x = 101; x < 599; ++x) {
                mixed += at(first, x, y)[1] > 0 && at(first, x, y)[1] < 255;
                differ += std::memcmp(at(late, x, y), at(first, x, y), 3) != 0;
                red += at(over, x, y)[0] > 0;
            }
        const bool smooth = samples > 1 && billy::Renderer::early_cover();
        check((smooth ? mixed >= 100 && mixed <= 1500 : mixed <= (samples > 1 ? 10 : 0)) && (differ == 0 || (samples > 1 && !smooth)) && red == 0,
              "a cut-out's edge with Z before the TEV, " + std::to_string(samples) + "x: " + std::to_string(mixed) + " pixels mixed, " + std::to_string(differ) +
                  " unlike Z after it, " + std::to_string(red) + " with red from behind");
    }
    t.renderer.set_msaa(before);
}

// FSR 3's motion pass draws the scene's triangles over the scene's own depth, by another vertex shader:
// its positions must be gx.vert's to the last bit. Here gx.vert writes the depth of a few hundred
// overlapping triangles under matrices with no round numbers, and the motion pass must then find
// every pixel of them at exactly that depth ("equal", harder than the renderer's "less or equal").
// The table names the same blocks, so the scene stands still: the motion is zero wherever it drew.
// With the table's switch on, gx.vert takes its own blocks through the table, and must still agree.
void motion_pass(host::Gpu& gpu) {
    constexpr uint32_t kSize = 512;
    const VkDevice dev = gpu.device;
    struct Push {
        uint32_t blocks[20], state = 0, has = 0, flags = 0;
        float scale_y = 1, point_size = 1, scale_x = 1;
        uint32_t table = 0, unused = 0;
        float half[2] = {kSize / 2.0f, kSize / 2.0f};
    } push;
    static_assert(sizeof(Push) == 120);
    // A state (its blocks in reverse order), then the table and its one row.
    constexpr uint32_t kTable = 320;
    host::Buffer states = host::Buffer::host_visible(gpu, (kTable + 6) * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    std::memset(states.mapped, 0, (kTable + 6) * 16);
    for (uint32_t b = 0; b < 20; ++b) push.blocks[b] = (19 - b) * 16;
    push.table = kTable;
    const auto put = [&](uint32_t vector, std::initializer_list<float> v) {
        std::memcpy(static_cast<uint8_t*>(states.mapped) + (push.blocks[vector / 16] + vector % 16) * 16, v.begin(), v.size() * 4);
    };
    put(14, {0.8137f, -0.5711f, 0.1093f, 0.3171f}), put(15, {0.5533f, 0.8019f, 0.2251f, -0.2113f});  // the position matrix, across two blocks
    put(16, {-0.2163f, -0.1229f, 0.9687f, -7.3177f});
    put(200, {1.7321f, 0, 0.0131f, 0}), put(201, {0, 1.7321f, -0.0177f, 0}), put(202, {0, 0, -0.0010011f, -0.100091f}), put(203, {0, 0, -1, 0});
    put(204, {0.000325f, -0.000325f, 1, 0});
    uint32_t* const table = static_cast<uint32_t*>(states.mapped) + size_t(kTable) * 4;
    for (uint32_t b = 0; b < 20; ++b) table[4 + b] = 19 - b;

    std::vector<gx::Vertex> vertices(3 * 300);
    uint32_t seed = 12345;
    const auto random = [&] { return seed = seed * 1664525u + 1013904223u, float(seed >> 8) / float(1 << 24); };
    for (gx::Vertex& v : vertices) {
        v = {};
        for (float& p : v.pos) p = random() * 7.0f - 3.5f;
        v.matrices[0] = 14;
    }
    host::Buffer vb = host::Buffer::host_visible(gpu, vertices.size() * sizeof(gx::Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    std::memcpy(vb.mapped, vertices.data(), vertices.size() * sizeof(gx::Vertex));
    host::Buffer out = host::Buffer::host_visible(gpu, kSize * kSize * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    host::Image color = host::Image::create(gpu, kSize, kSize, VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    host::Image depth = host::Image::create(gpu, kSize, kSize, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);

    const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stages, nullptr};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 1, dl.pBindings = &binding;
    VkDescriptorSetLayout set_layout;
    vkCreateDescriptorSetLayout(dev, &dl, nullptr, &set_layout);
    const VkPushConstantRange range{stages, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1, pl.pSetLayouts = &set_layout, pl.pushConstantRangeCount = 1, pl.pPushConstantRanges = &range;
    VkPipelineLayout layout;
    vkCreatePipelineLayout(dev, &pl, nullptr, &layout);
    const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 1, dp.poolSizeCount = 1, dp.pPoolSizes = &pool_size;
    VkDescriptorPool sets;
    vkCreateDescriptorPool(dev, &dp, nullptr, &sets);
    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    da.descriptorPool = sets, da.descriptorSetCount = 1, da.pSetLayouts = &set_layout;
    VkDescriptorSet set;
    vkAllocateDescriptorSets(dev, &da, &set);
    const VkDescriptorBufferInfo info{states.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set, write.descriptorCount = 1, write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, write.pBufferInfo = &info;
    vkUpdateDescriptorSets(dev, 1, &write, 0, nullptr);

    const auto module = [&](const uint32_t* code, size_t bytes) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = bytes, ci.pCode = code;
        VkShaderModule m;
        vkCreateShaderModule(dev, &ci, nullptr, &m);
        return m;
    };
    size_t vs_bytes = 0, fs_bytes = 0;
    const uint32_t* const vs_code = qilin::gfx::fsr3::object_motion_vertex_shader(&vs_bytes);
    const uint32_t* const fs_code = qilin::gfx::fsr3::object_motion_shader(&fs_bytes);
    const VkShaderModule scene_vs = module(kGxVert, sizeof kGxVert), motion_vs = module(vs_code, vs_bytes), motion_fs = module(fs_code, fs_bytes);
    // Two pipelines: gx.vert for the depth alone, and the motion pass, at an equal depth.
    const auto pipeline = [&](bool motion) {
        const VkPipelineShaderStageCreateInfo ss[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, motion ? motion_vs : scene_vs, "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, motion_fs, "main", nullptr}};
        const VkVertexInputBindingDescription bind{0, sizeof(gx::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
        std::vector<VkVertexInputAttributeDescription> attrs = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::Vertex, pos)},
                                                                {14, 0, VK_FORMAT_R32G32B32_UINT, offsetof(gx::Vertex, matrices)}};
        if (!motion) {  // (what else gx.vert reads)
            for (uint32_t i = 1; i < 4; ++i) attrs.push_back({i, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(gx::Vertex, normal)) + 12 * (i - 1)});
            for (uint32_t i = 0; i < 2; ++i) attrs.push_back({4 + i, 0, VK_FORMAT_R8G8B8A8_UNORM, uint32_t(offsetof(gx::Vertex, color0)) + 4 * i});
            for (uint32_t i = 0; i < 8; ++i) attrs.push_back({6 + i, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(gx::Vertex, uv)) + 8 * i});
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = 1, vi.pVertexBindingDescriptions = &bind;
        vi.vertexAttributeDescriptionCount = uint32_t(attrs.size()), vi.pVertexAttributeDescriptions = attrs.data();
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport viewport{0, 0, float(kSize), float(kSize), 0, 1};
        const VkRect2D scissor{{0, 0}, {kSize, kSize}};
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1, vp.pViewports = &viewport, vp.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = VK_TRUE, ds.depthWriteEnable = !motion, ds.depthCompareOp = motion ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_LESS;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = motion ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT : 0u;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1, cb.pAttachments = &blend;
        VkPipelineRenderingCreateInfo rc{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rc.colorAttachmentCount = 1, rc.pColorAttachmentFormats = &color.format, rc.depthAttachmentFormat = depth.format;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.pNext = &rc, ci.stageCount = 2, ci.pStages = ss, ci.pVertexInputState = &vi, ci.pInputAssemblyState = &ia, ci.pViewportState = &vp;
        ci.pRasterizationState = &rs, ci.pMultisampleState = &ms, ci.pDepthStencilState = &ds, ci.pColorBlendState = &cb, ci.layout = layout;
        VkPipeline p = VK_NULL_HANDLE;
        vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p);
        return p;
    };
    const VkPipeline scene_pipeline = pipeline(false), motion_pipeline = pipeline(true);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = gpu.family;
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, nullptr, &pool);
    for (const uint32_t tabled : {0u, 1u}) {
        table[0] = tabled;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool, cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, cai.commandBufferCount = 1;
        VkCommandBuffer cmd;
        vkAllocateCommandBuffers(dev, &cai, &cmd);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd, &bi);
        host::transition(cmd, color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        host::transition(cmd, depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, za{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = color.view, ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color.float32[0] = ca.clearValue.color.float32[1] = 99.0f;
        za.imageView = depth.view, za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        za.clearValue.depthStencil.depth = 1.0f;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = {kSize, kSize}, ri.layerCount = 1, ri.colorAttachmentCount = 1, ri.pColorAttachments = &ca, ri.pDepthAttachment = &za;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, layout, stages, 0, sizeof push, &push);
        const VkDeviceSize zero = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb.buffer, &zero);
        for (const VkPipeline p : {scene_pipeline, motion_pipeline}) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            vkCmdDraw(cmd, uint32_t(vertices.size()), 1, 0, 0);
        }
        vkCmdEndRendering(cmd);
        host::transition(cmd, color.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, r.imageExtent = {kSize, kSize, 1};
        vkCmdCopyImageToBuffer(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &r);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1, si.pCommandBuffers = &cmd;
        vkQueueSubmit(gpu.queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(gpu.queue);
        // The triangles overlap to cover the middle of the picture whole: no pixel there may be left out.
        const float* const m = static_cast<const float*>(out.mapped);
        int drawn = 0, missing = 0;
        float moved = 0;  // the most, in pixels (the division, fused, may leave a last bit)
        for (uint32_t y = 0; y < kSize; ++y)
            for (uint32_t x = 0; x < kSize; ++x) {
                const float mx = m[(y * kSize + x) * 2], my = m[(y * kSize + x) * 2 + 1];
                const bool here = mx != 99.0f;
                drawn += here;
                if (here) moved = std::max({moved, std::fabs(mx), std::fabs(my)});
                const float dx = float(x) - kSize / 2.0f, dy = float(y) - kSize / 2.0f;
                missing += !here && dx * dx + dy * dy < 80.0f * 80.0f;
            }
        check(drawn > 20000 && missing == 0 && moved < 0.001f,
              std::string("FSR 3's motion pass draws at exactly the scene's depth") + (tabled ? ", the scene's through the table" : "") + ": " + std::to_string(drawn) +
                  " pixels, " + std::to_string(missing) + " missing in the middle, moved by " + std::to_string(moved * 1e6f) + " millionths of a pixel");
    }
    vkDestroyCommandPool(dev, pool, nullptr);
    for (const VkPipeline p : {scene_pipeline, motion_pipeline}) vkDestroyPipeline(dev, p, nullptr);
    for (const VkShaderModule s : {scene_vs, motion_vs, motion_fs}) vkDestroyShaderModule(dev, s, nullptr);
    vkDestroyDescriptorPool(dev, sets, nullptr);
    vkDestroyPipelineLayout(dev, layout, nullptr);
    vkDestroyDescriptorSetLayout(dev, set_layout, nullptr);
    for (host::Buffer* b : {&states, &vb, &out}) b->destroy(gpu);
    color.destroy(gpu), depth.destroy(gpu);
}

// ---- copies out of the EFB, value by value (US 7,184,059; libogc's GX_TF_* and GX_CTF_*), and what becomes of the
// viewport's terms. "Observed": no published source has it.

// One frame paints patches of the EFB and copies 32x32 pixels out of them; a second shows a texel of each copy as
// two tiles, its colour and its alpha.
struct CopyCases {
    static constexpr uint32_t kBase = 0x00E00000u, kPatch = 40, kSide = 32;
    static constexpr uint32_t kHalf = 1u << 9, kIntensity = 1u << 15, kGamma17 = 1u << 7, kGamma22 = 2u << 7, kClampTop = 1, kClampBottom = 2;  // the command's bits
    Target& t;
    Stream& st;
    uint32_t pixels;  // the EFB's format: 0 RGB8, 1 RGBA6
    bool of_depth = false;
    uint32_t patches = 0, copies = 0;
    struct Look {
        std::string what;
        uint32_t address, side, format;
        float s, v;
        int r, g, b, a, tolerance;
    };
    std::vector<Look> looks;
    Look last{};  // the copy made last
    CopyCases(Target& target, Stream& stream, uint32_t pixel_format) : t(target), st(stream), pixels(pixel_format) {
        stream_begin(st);
        st.bp(0x43, pixels), st.bp(0x41, 1u << 3 | 1u << 4), st.bp(0x40, 1u | 7u << 1 | 1u << 4);  // alpha written too, Z always
    }
    // The copied square's corner is 4 pixels into its patch, so that there is something around it.
    uint32_t left() const { return (patches - 1) % 16 * kPatch + 4; }
    uint32_t top() const { return (patches - 1) / 16 * kPatch + 4; }
    void paint(int dx, int dy, int w, int h, uint32_t rgba, float z = -0.5f) {
        const float x0 = float(int(left()) + dx), y0 = float(int(top()) + dy);
        stream_quad(st, x0, y0, x0 + float(w), y0 + float(h), z, rgba);
    }
    void patch(uint32_t rgba, float z = -0.5f) { ++patches, paint(-4, -4, int(kPatch), int(kPatch), rgba, z); }
    // Copy format `kind` (0-12), sampled as the texture format with its layout.
    void copy(uint32_t kind, uint32_t more = 0) {
        static constexpr uint32_t kSampled[13] = {0, 1, 2, 3, 4, 5, 6, 1, 1, 1, 1, 3, 3};
        last = {};
        last.address = kBase + 0x1000 * copies++, last.side = (more & kHalf) ? kSide / 2 : kSide, last.format = kSampled[kind];
        const uint32_t across = last.format <= 2 ? last.side / 8 : last.format == 6 ? last.side / 2 : last.side / 4;  // 32 bytes each
        if (of_depth) st.bp(0x43, 3);
        st.bp(0x49, left() | top() << 10), st.bp(0x4A, (kSide - 1) | (kSide - 1) << 10), st.bp(0x4B, last.address >> 5), st.bp(0x4D, across);
        st.bp(0x52, (kind < 8 ? 2 * kind : 2 * (kind - 8) + 1) << 3 | more);
        if (of_depth) st.bp(0x43, pixels);
    }
    // What texel (x, y) of the last copy reads as.
    void look(const std::string& what, int r, int g, int b, int a, uint32_t x = 4, uint32_t y = 4, int tolerance = 0) {
        Look l = last;
        l.what = what, l.r = r, l.g = g, l.b = b, l.a = a, l.tolerance = tolerance;
        l.s = (float(x) + 0.5f) / float(l.side), l.v = (float(y) + 0.5f) / float(l.side);
        looks.push_back(l);
    }
    // The copy filter: the weights of the line above, the line and the line below, over its seven taps (2, 3, 2).
    void weights(uint32_t above, uint32_t line, uint32_t below) {
        uint32_t tap[7] = {};
        const auto share = [&](uint32_t from, uint32_t to, uint32_t weight) {
            for (uint32_t i = from; i < to; ++i) tap[i] = std::min(weight, 63u), weight -= tap[i];
        };
        share(0, 2, above), share(2, 5, line), share(5, 7, below);
        st.bp(0x53, tap[0] | tap[1] << 6 | tap[2] << 12 | tap[3] << 18), st.bp(0x54, tap[4] | tap[5] << 6 | tap[6] << 12);
    }
    void finish(const char* group) {
        weights(0, 64, 0);
        st.end_frame();
        st.send();
        t.shown();
        Tiles c(t, st);
        for (const Look& l : looks) {
            st.texture(l.address, l.side, l.side, l.format);
            st.bp(0xC0, 8u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19);  // the texture's colour
            c.tile(0xFFFFFFFFu, true, l.s, l.v), c.want(l.what, l.r, l.g, l.b, l.tolerance);
            st.bp(0xC0, 9u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19);  // and its alpha
            c.tile(0xFFFFFFFFu, true, l.s, l.v), c.want(l.what + " (alpha)", l.a, l.a, l.a, l.tolerance);
        }
        c.finish(group);
    }
};

// Every copy format. A narrower channel keeps its top bits, and those again below them.
void copy_formats(Target& t, Stream& st) {
    {
        // 183, 109, 42 = B7 6D 2A. Four bits: 11, 6, 2 -> 187, 102, 34. Five: 22, 13, 5 -> 180.97, 106.9, 41.1. Six: G 27 -> 109.3.
        CopyCases c(t, st, 0);
        c.patch(0xB76D2AFFu);
        c.copy(0), c.look("I4: red's four bits", 187, 187, 187, 187);
        c.copy(1), c.look("R8", 183, 183, 183, 183);
        c.copy(2), c.look("IA4, no alpha in the EFB", 187, 187, 187, 255);
        c.copy(3), c.look("IA8, no alpha in the EFB", 183, 183, 183, 255);
        c.copy(4), c.look("RGB565", 181, 109, 41, 255);
        c.copy(5), c.look("RGB5A3, opaque", 181, 107, 41, 255);
        c.copy(6), c.look("RGBA8", 183, 109, 42, 255);
        c.copy(7), c.look("A8, no alpha in the EFB", 255, 255, 255, 255);
        c.copy(8), c.look("I8", 183, 183, 183, 183);
        c.copy(9), c.look("G8", 109, 109, 109, 109);
        c.copy(10), c.look("B8", 42, 42, 42, 42);
        c.copy(11), c.look("RG8", 183, 183, 183, 109);
        c.copy(12), c.look("GB8", 109, 109, 109, 42);
        c.finish("copies of RGB8");
    }
    {
        // Six bits a channel: 45, 27, 10, 36, whose top two bits are repeated below: 182, 109, 40, 146.
        CopyCases c(t, st, 1);
        c.patch(0xB46C2890u);
        c.copy(0), c.look("I4", 187, 187, 187, 187);
        c.copy(1), c.look("R8", 182, 182, 182, 182);
        c.copy(2), c.look("IA4", 187, 187, 187, 153);         // alpha 9 of 15
        c.copy(3), c.look("IA8", 182, 182, 182, 146);
        c.copy(4), c.look("RGB565 has no alpha", 181, 109, 41, 255);
        c.copy(5), c.look("RGB5A3, by its alpha", 187, 102, 34, 146);  // 11, 6, 2 of 15 and 4 of 7: 145.7
        c.copy(6), c.look("RGBA8", 182, 109, 40, 146);
        c.copy(7), c.look("A8", 146, 146, 146, 146);
        c.copy(11), c.look("RG8", 182, 182, 182, 109);
        c.copy(12), c.look("GB8", 109, 109, 109, 40);
        c.patch(0xB46C28DCu);                                  // 55 of 63: 220 + 3 = 223, whose top three bits are 6 of 7: 218.6
        c.copy(5), c.look("RGB5A3, alpha 223", 187, 102, 34, 219);
        c.patch(0xB46C28E0u);                                  // 56: 224 + 3 = 227, all three set
        c.copy(5), c.look("RGB5A3, alpha 227: opaque, in fives (observed)", 181, 107, 41, 255);
        c.finish("copies of RGBA6");
    }
}

// A copy in sixteen bits reads as a texture of the game's own with the same bits does, in every value of every channel:
// 32 x 32 pixels a format, each its own colour, the copy and the texture beside each other.
void copies_as_textures(Target& t, Stream& st) {
    constexpr uint32_t kSide = 32, kCopies = 0x00E40000u, kOwn = 0x00E50000u;
    struct Case { const char* what; uint32_t format, pixels; };  // (pixels: the EFB's format, 0 RGB8, 1 RGBA6)
    static constexpr Case kCases[] = {{"RGB565", 4, 0}, {"RGB5A3, opaque", 5, 0}, {"RGB5A3, seen through", 5, 1}};
    const auto top = [](uint32_t value, uint32_t bits) { return value << (8 - bits); };
    uint32_t number = 0;
    for (const Case& k : kCases) {
        const uint32_t copied = kCopies + 0x1000 * number, own = kOwn + 0x1000 * number;
        ++number;
        stream_begin(st);
        st.bp(0x43, k.pixels), st.bp(0x41, 1u << 3 | 1u << 4), st.bp(0x40, 1u | 7u << 1 | 1u << 4);  // alpha written too, Z always
        for (uint32_t y = 0; y < kSide; ++y)
            for (uint32_t x = 0; x < kSide; ++x) {
                uint32_t rgba, bits;
                if (k.format == 4) {
                    const uint32_t r = x, g = 2 * y + x % 2, b = 31 - x;
                    rgba = top(r, 5) << 24 | top(g, 6) << 16 | top(b, 5) << 8 | 255u, bits = r << 11 | g << 5 | b;
                } else if (!k.pixels) {
                    const uint32_t r = x, g = y, b = 31 - x;
                    rgba = top(r, 5) << 24 | top(g, 5) << 16 | top(b, 5) << 8 | 255u, bits = 0x8000u | r << 10 | g << 5 | b;
                } else {
                    const uint32_t r = x % 16, g = y % 16, b = 15 - r, a = (x / 16 + 2 * (y / 16) + y) % 7;  // (an alpha of 7 is opaque)
                    rgba = top(r, 4) << 24 | top(g, 4) << 16 | top(b, 4) << 8 | top(a, 3), bits = a << 12 | r << 8 | g << 4 | b;
                }
                stream_quad(st, float(x), float(y), float(x + 1), float(y + 1), -0.5f, rgba);
                uint8_t* const p = guest(own + 32 * (y / 4 * (kSide / 4) + x / 4)) + 2 * (y % 4 * 4 + x % 4);  // tiles of 4 x 4
                p[0] = uint8_t(bits >> 8), p[1] = uint8_t(bits);
            }
        st.bp(0x49, 0), st.bp(0x4A, (kSide - 1) | (kSide - 1) << 10), st.bp(0x4B, copied >> 5), st.bp(0x4D, kSide / 4);
        st.bp(0x52, 2 * k.format << 3);
        st.end_frame(), st.send();
        t.shown();
        stream_begin(st);
        for (uint32_t i = 0; i < 4; ++i) {  // the copy and the texture: their colours, then their alphas
            st.texture(i % 2 ? own : copied, kSide, kSide, k.format);
            st.bp(0xC0, (i < 2 ? 8u : 9u) | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19);
            stream_quad(st, float(100 * i), 0, float(100 * i + kSide), float(kSide), -0.5f, 0xFFFFFFFFu, true);
        }
        st.end_frame(), st.send();
        const auto px = t.shown();
        int wrong = 0;
        std::string first;
        for (int y = 0; y < int(kSide); ++y)
            for (int x = 0; x < int(kSide); ++x)
                for (int i = 0; i < 4; i += 2) {
                    const uint8_t *copy = at(px, 100 * i + x, y), *texture = at(px, 100 * i + 100 + x, y);
                    if (near(copy, texture[0], texture[1], texture[2], 0)) continue;
                    if (!wrong++) first = ": " + rgb(copy) + ", not " + rgb(texture);
                }
        const uint8_t* const last = at(px, 131, 31);  // (something was drawn)
        check(wrong == 0 && last[0] + last[1] > 200, std::string("a copy in ") + k.what + " reads as a texture of the same bits: " + std::to_string(wrong) + " texels differ" + first);
    }
    stream_begin(st);
}

// Luma in red's place: (66 R + 129 G + 25 B) / 256 + 16, to the nearest (the rounding observed).
void copy_intensity(Target& t, Stream& st) {
    constexpr uint32_t kY = CopyCases::kIntensity;
    {
        CopyCases c(t, st, 0);
        c.patch(0xB76D2AFFu);                                  // 12078 + 14061 + 1050 = 27189: 106.2 + 16
        c.copy(0, kY), c.look("I4", 119, 119, 119, 119);       // 122 is 7 of 15
        c.copy(1, kY), c.look("I8", 122, 122, 122, 122);
        c.copy(3, kY), c.look("IA8", 122, 122, 122, 255);
        c.patch(0xC86432FFu), c.copy(1, kY);                   // 13200 + 12900 + 1250 = 27350: 106.8 + 16
        c.look("I8, rounded up", 123, 123, 123, 123);
        c.patch(0xFFFFFFFFu), c.copy(1, kY);                   // 220 x 255 = 56100: 219.1 + 16
        c.look("I8 of white", 235, 235, 235, 235);
        c.patch(0x000000FFu), c.copy(1, kY);
        c.look("I8 of black", 16, 16, 16, 16);
        c.finish("intensity copies of RGB8");
    }
    {
        CopyCases c(t, st, 1);
        c.patch(0xB46C2890u);                                  // 182, 109, 40, 146: 12012 + 14061 + 1000 = 27073: 105.75 + 16
        c.copy(2, kY), c.look("IA4", 119, 119, 119, 153);
        c.copy(3, kY), c.look("IA8: alpha as it was", 122, 122, 122, 146);
        c.finish("intensity copies of RGBA6");
    }
}

// Half scale: the average of two pixels by two, its fraction dropped (observed).
void copy_half_scale(Target& t, Stream& st) {
    constexpr uint32_t kHalf = CopyCases::kHalf;
    const auto four = [](CopyCases& c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {  // the first box's
        c.paint(0, 0, 1, 1, a), c.paint(1, 0, 1, 1, b), c.paint(0, 1, 1, 1, d), c.paint(1, 1, 1, 1, e);
    };
    {
        CopyCases c(t, st, 0);
        c.patch(0xC86432FFu);
        four(c, 0x0AFF00FFu, 0x14FF00FFu, 0x1EFF00FFu, 0x29FE03FFu);
        c.copy(6, kHalf);
        c.look("four pixels: 101 / 4, 1019 / 4, 3 / 4", 25, 254, 0, 255, 0, 0);
        c.look("four alike", 200, 100, 50, 255);
        c.look("the box beside them", 200, 100, 50, 255, 1, 0), c.look("the last", 200, 100, 50, 255, 15, 15);
        c.finish("half scale copies of RGB8");
    }
    {
        // In sixes the four are added and the sum's top two bits added to it. R 1 + 2 + 3 + 4 = 10, G 4 x 63 = 252 + 3,
        // B 3 x 32 + 33 = 129 + 2, A 3 x 16 + 17 = 65 + 1.
        CopyCases c(t, st, 1);
        c.patch(0xFCFCFCFCu);
        four(c, 0x04FC8040u, 0x08FC8040u, 0x0CFC8040u, 0x10FC8444u);
        c.copy(6, kHalf);
        c.look("four pixels in sixes", 10, 255, 131, 66, 0, 0);
        c.look("full stays full", 255, 255, 255, 255);
        c.finish("half scale copies of RGBA6");
    }
}

constexpr float depth_z(uint32_t depth) { return -float(depth) / 16777215.0f; }  // (the vertex's z that gives it, here)

// Copies of depth: its 24 bits as three bytes, R the highest. The low byte may be off by the floats' last bits.
void copy_depths(Target& t, Stream& st) {
    CopyCases c(t, st, 0);
    c.of_depth = true;
    c.patch(0x000000FFu, depth_z(0x4C8030));
    c.copy(0), c.look("Z4", 68, 68, 68, 68);                   // 4 of 15
    c.copy(1), c.look("R8 of depth", 0x4C, 0x4C, 0x4C, 0x4C);
    c.copy(3), c.look("Z16: the high byte is alpha (observed)", 0x80, 0x80, 0x80, 0x4C);
    c.copy(11), c.look("Z16 as format 11, the SDK's: the same", 0x80, 0x80, 0x80, 0x4C);
    c.copy(6), c.look("Z24X8", 0x4C, 0x80, 0x30, 255, 4, 4, 4);
    c.copy(8), c.look("Z8", 0x4C, 0x4C, 0x4C, 0x4C);
    c.copy(9), c.look("Z8M", 0x80, 0x80, 0x80, 0x80);
    c.copy(10), c.look("Z8L", 0x30, 0x30, 0x30, 0x30, 4, 4, 4);
    c.copy(12), c.look("Z16L: the middle byte is alpha (observed)", 0x30, 0x30, 0x30, 0x80, 4, 4, 4);
    // At half scale the numbers are averaged, not their bytes (observed): 40F080 and 411080 are 410080 (by bytes 408080).
    c.patch(0x000000FFu, depth_z(0x40F080));
    c.paint(0, 0, 1, 2, 0x000000FFu, depth_z(0x411080));
    c.copy(8, CopyCases::kHalf), c.look("Z8 at half scale", 0x41, 0x41, 0x41, 0x41, 0, 0);
    c.copy(6, CopyCases::kHalf), c.look("Z24X8 at half scale", 0x41, 0x00, 0x80, 255, 0, 0, 4);
    c.look("Z24X8 at half scale, four alike", 0x40, 0xF0, 0x80, 255, 4, 4, 4);
    c.finish("copies of depth");
}

// The vertical filter: 64ths of the line above, the line and the line below, the fraction dropped (observed).
void copy_filters(Target& t, Stream& st) {
    {
        CopyCases c(t, st, 0);
        c.patch(0x000000FFu);
        c.paint(-4, 10, 40, 1, 0x6400FFFFu), c.paint(-4, 11, 40, 1, 0xC800FFFFu), c.paint(-4, 12, 40, 1, 0x3900FFFFu);  // red 100, 200, 57
        c.weights(20, 30, 14), c.copy(6);
        c.look("the first of three lines", 90, 0, 175, 255, 4, 10);   // 3000 + 2800 = 5800 / 64 = 90.6; 255 x 44 / 64 = 175.3
        c.look("the middle one", 137, 0, 255, 255, 4, 11);            // 2000 + 6000 + 798 = 8798 / 64 = 137.5
        c.look("the last", 89, 0, 199, 255, 4, 12);                   // 4000 + 1710 = 5710 / 64 = 89.2; 255 x 50 / 64 = 199.2
        c.look("the line after them", 17, 0, 79, 255, 4, 13);         // 1140 / 64 = 17.8; 255 x 20 / 64 = 79.7
        c.weights(0, 32, 0), c.copy(6);
        c.look("the line alone, by a half", 100, 0, 127, 255, 4, 11);  // 200 x 32 / 64, 255 x 32 / 64 = 127.5
        c.patch(0xFFFFFFFFu);
        c.weights(40, 40, 20), c.copy(6), c.look("100 of 64: limited", 255, 255, 255, 255);  // 398
        c.weights(40, 60, 40), c.copy(6), c.look("140 of 64: nine bits kept (observed)", 45, 45, 45, 255);  // 35700 / 64 = 557 - 512
        // 240 around a black square: a quarter of it reaches the first and the last line, unless they are the limit.
        c.patch(0xF0F0F0FFu), c.paint(0, 0, 32, 32, 0x000000FFu);
        c.weights(16, 32, 16);
        struct Limit { uint32_t bits; int first, last; const char* what; };
        for (const Limit& l : {Limit{0, 60, 60, "no limits"}, Limit{CopyCases::kClampTop, 0, 60, "limited above"},
                               Limit{CopyCases::kClampBottom, 60, 0, "limited below"}, Limit{3, 0, 0, "limited both ways"}}) {
            c.copy(6, l.bits);
            c.look(std::string(l.what) + ", first line", l.first, l.first, l.first, 255, 4, 0);
            c.look(std::string(l.what) + ", second line", 0, 0, 0, 255, 4, 1);
            c.look(std::string(l.what) + ", last line", l.last, l.last, l.last, 255, 4, 31);
        }
        // At half scale the lines are the console's still: a texel's box of lines 0 and 1 is mixed with those of -1 and 0 and of
        // 1 and 2. Here 240 above the square, then 80, 160 and black: (80 + 160) / 2 = 120 by 32, (160 + 0) / 2 = 80 by 16, and
        // above (240 + 80) / 2 = 160 by 16. Limited, line 0 stands for line -1 (read so: the limit is each line's): 80 by 16.
        c.patch(0xF0F0F0FFu), c.paint(-4, 0, 40, 36, 0x000000FFu), c.paint(-4, 0, 40, 1, 0x505050FFu), c.paint(-4, 1, 40, 1, 0xA0A0A0FFu);
        c.copy(6, CopyCases::kHalf);
        c.look("half scale", 120, 120, 120, 255, 4, 0);          // 2560 + 3840 + 1280 = 7680 / 64
        c.look("half scale, the next", 20, 20, 20, 255, 4, 1);   // 80 x 16 / 64
        c.copy(6, CopyCases::kHalf | CopyCases::kClampTop);
        c.look("half scale, limited above", 100, 100, 100, 255, 4, 0);  // 1280 + 3840 + 1280 = 6400 / 64
        // Limited both ways, nothing outside the square is read: one colour in it is the copy's, to the edge lines. (The last
        // texel's lines are 30 and 31, and below them 31 and 32, which is read as 31.) Without limits the edges take a quarter
        // of a box half outside: 144 x 16 + 48 x 48 = 4608, by 64 is 72; 160 x 16 + 80 x 48 = 6400, 100; 128 x 16 + 16 x 48 = 2816, 44.
        c.patch(0xF0F0F0FFu), c.paint(0, 0, 32, 32, 0x305010FFu);
        c.copy(6, CopyCases::kHalf | CopyCases::kClampTop | CopyCases::kClampBottom);
        for (uint32_t y = 0; y < 16; ++y) c.look("half scale, limited both ways, line " + std::to_string(y), 48, 80, 16, 255, y % 2 ? 15 : 0, y);
        c.copy(6, CopyCases::kHalf);
        for (uint32_t y : {0u, 15u}) c.look("half scale, no limits, line " + std::to_string(y), 72, 100, 44, 255, 4, y);
        c.finish("the copy filter");
    }
    {
        // In sixes: 25 and 50 read 101 and 203 before they are mixed; alpha 40, read 162, isn't mixed with 10 (observed).
        CopyCases c(t, st, 1);
        c.patch(0x64646428u), c.paint(-4, 11, 40, 1, 0xC8C8C8A0u);
        c.weights(32, 32, 0), c.copy(6), c.look("six bits a channel", 152, 152, 152, 162, 4, 11);  // 304 / 2
        c.finish("the copy filter on RGBA6");
    }
}

// Gamma: the shader's curve, seen in copies to the frame buffer; a texture copy's command has the same bits, which the recorder
// leaves out.
void copy_gamma(Target& t, Stream& st) {
    {
        CopyCases c(t, st, 0);
        c.patch(0x1E64C8FFu);
        c.copy(6), c.look("1.0", 30, 100, 200, 255);
        c.copy(6, CopyCases::kGamma17), c.look("1.7's bits", 30, 100, 200, 255);
        c.copy(6, CopyCases::kGamma22), c.look("2.2's bits", 30, 100, 200, 255);
        c.finish("texture copies, which have no gamma");
    }
    struct Case { const char* what; uint32_t bits; int r, g, b, mixed; };
    for (const Case& k : {Case{"1.0", 0, 30, 100, 200, 100}, Case{"1.7", CopyCases::kGamma17, 72, 147, 221, 147}, Case{"2.2", CopyCases::kGamma22, 96, 167, 228, 167}}) {
        CopyCases c(t, st, 0);
        stream_quad(st, 0, 0, 100, 100, -0.5f, 0x1E64C8FFu), stream_quad(st, 100, 0, 200, 100, -0.5f, 0x00FF00FFu);
        // After the filter: 200 and black by halves is 100, then 167 at 2.2 (the other way 114).
        stream_quad(st, 200, 50, 300, 51, -0.5f, 0xC8C8C8FFu), c.weights(32, 32, 0);
        st.bp(0x49, 0), st.bp(0x4A, 639u | (527u << 10)), st.bp(0x4B, kXfb >> 5), st.bp(0x4D, 640 / 16), st.bp(0x4E, 256);
        st.bp(0x52, 1u << 14 | 1u << 11 | k.bits);
        c.weights(0, 64, 0);
        st.send();
        const auto px = t.shown();
        check(near(at(px, 50, 50), k.r, k.g, k.b, 0) && near(at(px, 150, 50), 0, 255, 0, 0) && near(at(px, 250, 50), k.mixed, k.mixed, k.mixed, 0),
              std::string("a frame buffer copy with gamma ") + k.what + ": " + rgb(at(px, 50, 50)) + ", nothing and all " + rgb(at(px, 150, 50)) +
                  ", after the filter " + rgb(at(px, 250, 50)));
    }
    stream_begin(st);
}

// True colour (Renderer::set_true_color): RGBA6 keeps eight bits, and the copies in 16 bits aren't narrowed.
void copy_true_color(Target& t, Stream& st) {
    t.renderer.set_true_color(true);
    CopyCases c(t, st, 1);
    c.patch(0xB76D2A93u);
    c.copy(6), c.look("RGBA8", 183, 109, 42, 147);
    c.copy(4), c.look("RGB565", 183, 109, 42, 255);
    c.copy(5), c.look("RGB5A3", 183, 109, 42, 147);
    c.copy(3), c.look("IA8", 183, 183, 183, 147);
    c.copy(0), c.look("I4 is four bits all the same", 187, 187, 187, 187);
    c.paint(0, 0, 1, 1, 0x0AFF0001u), c.paint(1, 0, 1, 1, 0x14FF0002u), c.paint(0, 1, 1, 1, 0x1EFF0003u), c.paint(1, 1, 1, 1, 0x29FE0305u);
    c.copy(6, CopyCases::kHalf), c.look("half scale, in eight bits", 25, 254, 0, 2, 0, 0);  // alpha 11 / 4
    c.finish("copies in true colour");
    t.renderer.set_true_color(false);
}

// The EFB's pixel format changed with a picture in it: the same 24 bits a pixel, read the other way (the order observed).
// 12 34 56 is 000100 100011 010001 010110: 4, 35, 17, 22 of 63, which a copy reads as 16, 142, 69, 89.
void pixel_formats(Target& t, Stream& st) {
    {
        CopyCases c(t, st, 0);
        c.patch(0x123456FFu), c.patch(0xFFFFFFFFu);
        st.bp(0x43, c.pixels = 1);
        c.copy(6), c.look("white", 255, 255, 255, 255);
        c.patches = 1, c.copy(6), c.look("123456", 16, 142, 69, 89);
        c.finish("RGB8 read as RGBA6");
    }
    {
        CopyCases c(t, st, 1);
        c.patch(0x108C4458u), c.patch(0xFCFCFC00u);            // 63, 63, 63, 0: FF FF C0
        st.bp(0x43, c.pixels = 0);
        c.copy(6), c.look("white, alpha 0", 255, 255, 192, 255);
        c.patches = 1, c.copy(6), c.look("4, 35, 17, 22", 0x12, 0x34, 0x56, 255);
        c.finish("RGBA6 read as RGB8");
    }
}

// The depth is far + range x clip z, whatever GXSetViewport's registers make of the range (libogc): inside 0..1 it is the host's
// viewport's doing, elsewhere the vertex shader's. Clip z is -1 at a vertex z of 0 and 0 at -1. Each is read by a Z24X8 copy.
void depth_ranges(Target& t, Stream& st) {
    CopyCases c(t, st, 0);
    c.of_depth = true;
    const auto range = [&](const char* what, float size, float far_end, float z, int r, int g, int b) {
        st.xff(0x101C, {size}), st.xff(0x101F, {far_end});
        c.patch(0x000000FFu, z), c.copy(6), c.look(what, r, g, b, 255, 4, 4, 4);
        st.port(0, 0, 640, 528);
    };
    range("a part of the depth", float(0x404040), float(0x90A0C0), -0.5f, 0x70, 0x80, 0xA0);              // 90A0C0 - 202020
    range("a range larger than its far end", float(0x808080), float(0x40A0C0), -0.75f, 0x20, 0x80, 0xA0);  // 40A0C0 - 202020
    range("a range turned round", -float(0x404040), float(0x40A0C0), -0.5f, 0x60, 0xC0, 0xE0);            // 40A0C0 + 202020
    range("both past 24 bits", float(0x1004040), float(0x120A0C0), -0.5f, 0xA0, 0x80, 0xA0);              // 120A0C0 - 802020
    c.finish("depth ranges");
}

// The console samples 7/12 = 0.583 into a pixel (observed), the host half way: a quad from 0.54 covers its first pixel, one from
// 0.62 doesn't. In a small view as in a large one: the shift is in pixels.
void pixel_centre(Target& t, Stream& st) {
    if (t.renderer.msaa() > 1) return;  // (many samples a pixel: no yes or no)
    stream_begin(st);
    stream_quad(st, 400.54f, 100.54f, 450, 200, -0.5f, 0xFFFFFFFFu);
    stream_quad(st, 500.62f, 100.62f, 550, 200, -0.5f, 0xFFFFFFFFu);
    st.port(340, 300, 200, 100);
    stream_quad(st, 10.54f, 10.54f, 50, 50, -0.5f, 0xFFFFFFFFu);
    stream_quad(st, 110.62f, 10.62f, 150, 50, -0.5f, 0xFFFFFFFFu);
    // The same view with its width, its height or both negative and the projection turned round to match: the same places.
    // (Screen x is mid + half * ndc: mirrored twice it is the same, and the sample's place doesn't mirror. A correction that
    // did would be 2/12 out, and take the corner at .54 as past .58 or that at .62 as before it.)
    for (uint32_t m = 1; m < 4; ++m) {
        const float across = m & 1 ? -1.0f : 1.0f, down = m & 2 ? -1.0f : 1.0f, y = 100.0f * float(m);
        st.port(0, y - 100, 200, 100);
        st.xff(0x101A, {across * 100, down * -50}), st.xff(0x1020, {across * 2.0f / 200, -across, down * -2.0f / 100, down});
        stream_quad(st, 10.54f, 10.54f, 50, 50, -0.5f, 0xFFFFFFFFu);
        stream_quad(st, 60.62f, 10.62f, 95, 50, -0.5f, 0xFFFFFFFFu);
        stream_quad(st, 10.46f, 60.46f, 50, 95, -0.5f, 0xFFFFFFFFu);
    }
    st.end_frame();
    st.send();
    const auto px = t.shown();
    const auto on = [&](int x, int y) { return at(px, x, y)[0] > 128; };
    const auto corner = [&](int x, int y, bool covered) {  // the pixel the quad's corner is in, along both of its edges
        return on(x, y + 20) == covered && on(x + 20, y) == covered && on(x + 1, y + 1) && !on(x - 1, y + 20) && !on(x + 20, y - 1);
    };
    check(corner(400, 100, true) && corner(500, 100, false), "a pixel is sampled 7/12 into it each way");
    check(corner(350, 310, true) && corner(450, 310, false), "... in a small view too");
    const char* const mirrored[] = {"width", "height", "width and height"};
    for (int m = 0; m < 3; ++m)
        check(corner(10, 100 * m + 10, true) && corner(60, 100 * m + 10, false) && corner(10, 100 * m + 60, true),
              std::string("... and in one with a negative ") + mirrored[m]);
}

// Clipping at the planes themselves (state.glsl's clip_position): a depth past one by no more than
// the arithmetic's rounding is on it, anything further is cut away.
void clip_rounding(Target& t, Stream& st) {
    Tiles c(t, st);
    st.bp(0x40, 0);  // no depth test: only the clipping decides
    const auto tile = [&](const char* what, float z, bool shown) { c.tile(0xFFFFFFFFu, false, 0, 0, nullptr, 0, z), c.want(what, shown * 255, shown * 255, shown * 255); };
    // A flat picture's projection: z' = -0.001 z - 1 and w = 1, so near is at 0 and far at -1000. A float step
    // past 1 is 0.00000012; near, the terms add up to 1 and the slack is 0.00000024; far, to 2, and
    // it is 0.00000048.
    st.xff(0x1024, {-0.001f, -1.0f});
    tile("on the near plane", 0.0f, true);
    tile("0.0001 in front of it: one step", 0.0001f, true);
    tile("0.001 in front of it: eight steps, outside", 0.001f, false);
    tile("on the far plane", -1000.0f, true);
    tile("0.0001 behind it", -1000.0001f, true);
    tile("0.001 behind it, outside", -1000.001f, false);
    // Perspective, near 1 and far 100000, the quad `e` away and as large as it has to be there.
    const auto away = [&](float e) {
        st.xff(0x1020, {2 * e / 640, 1, -2 * e / 528, -1, -1.0f / 99999.0f, -100000.0f / 99999.0f}), st.xf(0x1026, {0});
    };
    away(100000), tile("perspective, on the far plane", -100000, true);
    away(101000), tile("perspective, a hundredth past the far plane", -101000, false);
    away(1), tile("perspective, on the near plane", -1, true);
    away(0.9999f), tile("perspective, a ten-thousandth in front of the near plane", -0.9999f, false);
    c.finish("clipping at the planes");
}

// The Z texture is the last stage's texel, whatever the stages before it sampled: 10 and 90 over 7FFF80 are in front
// of a red tile at a half and behind it; a last stage without a texture counts as FF, behind.
void last_ztexture(Target& t, Stream& st) {
    constexpr uint32_t kNear = 0x009C4100u, kFar = 0x009C4120u;
    std::memset(guest(kNear), 0x10, 32), std::memset(guest(kFar), 0x90, 32);
    Tiles c(t, st);
    struct Case { const char* what; uint32_t first, last; bool nearer; };  // (last: 0 for none)
    for (const Case& k : {Case{"the second of two stages, behind", kNear, kFar, false}, Case{"the second of two stages, in front", kFar, kNear, true},
                          Case{"a last stage with no texture", kNear, 0, false}}) {
        st.texture(k.first, 8, 4, 1);
        st.bp(0x81, 0), st.bp(0x85, 0), st.bp(0x89, 7u | 3u << 10 | 1u << 20), st.bp(0x95, (k.last ? k.last : kNear) >> 5);  // map 1
        st.bp(0x28, 1u << 6 | (k.last ? 1u | 1u << 6 : 0u) << 12);
        st.bp(0x00, 1u | 1u << 4 | 1u << 10);
        for (uint32_t stage = 0; stage < 2; ++stage)
            st.bp(0xC0 + 2 * stage, 10u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19), st.bp(0xC1 + 2 * stage, 5u << 4 | 7u << 7 | 7u << 10 | 7u << 13 | 1u << 19);
        st.bp(0xF4, 0x7FFF80), st.bp(0xF5, 0u | 2u << 2);
        c.tile(0x00FF00FFu, true, 0.5f, 0.5f, nullptr, 0, k.nearer ? -0.9f : -0.1f);
        st.bp(0xF5, 0), st.bp(0x00, 1u << 4), st.xf(0x103F, {0}), st.bp(0x28, 0);
        c.tile(0xFF0000FFu, false, 0, 0, nullptr, 0, -0.5f);
        c.want(k.what, k.nearer ? 0 : 255, k.nearer ? 255 : 0, 0);
    }
    c.finish("the last stage's Z texture");
}

// Dither comes after the fog (as this renderer has it): a black quad wholly in fog of 122 shows the pattern of
// pixel_output's 122, 124 at even columns of odd lines. Dithered first, the fog would cover it.
void fog_then_dither(Target& t, Stream& st) {
    stream_begin(st);
    const auto top20 = [](float v) { return f2u(v) >> 12; };
    st.bp(0xEE, top20(4.0f)), st.bp(0xF1, 1u << 20 | 2u << 21), st.bp(0xF2, 0x7A7A7A);  // orthographic, linear: 4 x 0.5
    st.bp(0x43, 1), st.bp(0x41, 1u << 2 | 1u << 3);
    stream_quad(st, 0, 0, 640, 528, -0.5f, 0x000000FFu);
    st.end_frame(), st.send();
    const auto px = t.shown();
    bool ok = true;
    for (int y = 300; y < 304; ++y)
        for (int x = 300; x < 304; ++x) ok = ok && near(at(px, x, y), x % 2 == 0 && y % 2 == 1 ? 125 : 121, x % 2 == 0 && y % 2 == 1 ? 125 : 121, x % 2 == 0 && y % 2 == 1 ? 125 : 121, 1);
    check(ok, "fog is dithered: " + rgb(at(px, 300, 300)) + " | " + rgb(at(px, 301, 300)) + " | " + rgb(at(px, 300, 301)) + " | " + rgb(at(px, 301, 301)));
    st.bp(0xF1, 0);
    stream_begin(st);
}

// An EFB in RGB565_Z16 (GX_PF_RGB565_Z16): five, six and five bits a channel, read back with their top bits repeated
// below them; and sixteen of depth.
void rgb565_drawn(Target& t, Stream& st) {
    {
        // 183, 109, 42: 22, 27 and 5, which read 176 + 5, 108 + 1 and 40 + 1.
        CopyCases c(t, st, 2);
        c.patch(0xB76D2A40u);
        c.copy(6), c.look("RGBA8, no alpha in the EFB", 181, 109, 41, 255);
        c.copy(4), c.look("RGB565", 181, 109, 41, 255);
        c.copy(1), c.look("R8", 181, 181, 181, 181);
        c.patch(0xFFFFFFFFu), c.copy(6), c.look("white", 255, 255, 255, 255);
        // Half scale: red 1, 2, 3, 4 of 31 read 8, 16, 24, 33: 81 / 4. Green 1, 1, 1, 2 of 63 read 4, 4, 4, 8: 20 / 4.
        c.paint(0, 0, 1, 1, 0x0807FFFFu), c.paint(1, 0, 1, 1, 0x1007FFFFu), c.paint(0, 1, 1, 1, 0x1807FFFFu), c.paint(1, 1, 1, 1, 0x200BFFFFu);
        c.copy(6, CopyCases::kHalf), c.look("half scale: widened, then averaged (observed)", 20, 5, 255, 255, 0, 0);
        // Dithered: red and blue 122 less 3, with twice 0, 2, 3 and 1 added by the pixel: 119, 123, 125, 121, so 14 of 31
        // and then 15. Green 122 less 1, with them once: 121, 123, 124, 122: 30 of 63, and 31 on the third.
        st.bp(0x41, 1u << 2 | 1u << 3);
        c.patch(0x7A7A7AFFu), c.copy(6);
        c.look("dithered, the first pixel", 115, 121, 115, 255, 4, 4), c.look("dithered, beside it", 123, 121, 123, 255, 5, 4);
        c.look("dithered, below it", 123, 125, 123, 255, 4, 5), c.look("dithered, across", 123, 121, 123, 255, 5, 5);
        c.patch(0xFFFFFFFFu), c.copy(6);
        for (uint32_t i = 0; i < 4; ++i) c.look("dithered, white stays white", 255, 255, 255, 255, 4 + i % 2, 4 + i / 2);
        c.finish("an RGB565 EFB");
    }
    {
        CopyCases c(t, st, 2);
        c.of_depth = true;
        c.patch(0x000000FFu, depth_z(0x4C80A0)), c.copy(6), c.look("sixteen bits of depth", 0x4C, 0x80, 0, 255);
        c.patch(0x000000FFu, depth_z(0x4C80F0)), c.copy(6), c.look("... cut, not rounded (observed)", 0x4C, 0x80, 0, 255);
        c.finish("an RGB565 EFB's depth");
    }
    t.renderer.set_true_color(true);
    CopyCases c(t, st, 2);
    c.patch(0xB76D2AFFu), c.copy(6), c.look("eight bits a channel kept", 183, 109, 42, 255);
    c.finish("an RGB565 EFB in true colour");
    t.renderer.set_true_color(false);
}

// GXSetCoPlanar (BP 0x00 bit 19): what is drawn with it takes the depth plane of the last triangle before it, whatever its own
// depth: in front of the sloping quad under it or behind. Read by copies of the depth, seen flat on and in perspective.
void frozen_decals(Target& t, Stream& st) {
    for (const bool perspective : {false, true}) {
        CopyCases c(t, st, 0);
        c.of_depth = true;
        if (perspective) st.xff(0x1020, {2.0f / 64, 1, -2.0f / 52.8f, -1, -1.0f / 99.0f, -100.0f / 99.0f}), st.xf(0x1026, {0});  // near 1, far 100; a pixel is a pixel at 10
        // A quad over the patch: in perspective at the distances `left` and `right` from the eye, else at those depths.
        const auto over = [&](float left, float right, uint32_t rgba) {
            stream_format(st, false);
            st.u8(0x80), st.u16(4);
            const float x0 = float(c.left()) - 4, y0 = float(c.top()) - 4, x1 = x0 + float(CopyCases::kPatch), y1 = y0 + float(CopyCases::kPatch);
            const float corners[4][3] = {{x0, y0, left}, {x1, y0, right}, {x1, y1, right}, {x0, y1, left}};
            for (const auto& p : corners) {
                const float far_off = perspective ? p[2] / 10 : 1;
                st.u32(f2u(perspective ? p[0] * far_off : p[0])), st.u32(f2u(p[1] * far_off)), st.u32(f2u(-p[2])), st.u32(rgba);
            }
        };
        const float left = perspective ? 4.0f : 0.3f, right = perspective ? 8.0f : 0.6f;
        struct Decal { bool drawn, frozen; float depth; };
        for (const Decal& d : {Decal{false, false, 0}, Decal{true, true, perspective ? 2.0f : 0.05f}, Decal{true, true, perspective ? 50.0f : 0.95f},
                               Decal{true, false, perspective ? 2.0f : 0.05f}}) {
            ++c.patches;
            over(left, right, 0xFF0000FFu);
            if (d.frozen) st.bp(0x00, 1u << 4 | 1u << 19);
            if (d.drawn) over(d.depth, d.depth, 0x00FF00FFu);
            st.bp(0x00, 1u << 4);
            c.copy(6);
        }
        st.end_frame(), st.send();
        t.shown();
        // Two texels of each copy, their colours a depth.
        Tiles tiles(t, st);
        for (uint32_t i = 0; i < 4; ++i)
            for (const float x : {4.5f, 27.5f}) {
                st.texture(CopyCases::kBase + 0x1000 * i, CopyCases::kSide, CopyCases::kSide, 6);
                st.bp(0xC0, 8u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19);
                tiles.tile(0xFFFFFFFFu, true, x / 32, 16.5f / 32), tiles.want("", 0, 0, 0);
            }
        st.end_frame(), st.send();
        const auto px = t.shown();
        int depth[4][2];
        for (int i = 0; i < 8; ++i) {
            const uint8_t* const p = at(px, i * Tiles::kSize + 20, 20);
            depth[i / 2][i % 2] = p[0] << 16 | p[1] << 8 | p[2];
        }
        const auto same = [&](int i) { return std::abs(depth[i][0] - depth[0][0]) <= 32 && std::abs(depth[i][1] - depth[0][1]) <= 32; };
        const std::string how = perspective ? " in perspective" : " seen flat on";
        const auto say = [&](int i) { return std::to_string(depth[i][0]) + " and " + std::to_string(depth[i][1]); };
        check(depth[0][1] - depth[0][0] > 0x10000, "the quad under the decals slopes" + how + ": " + say(0));
        check(same(1), "a co-planar decal in front has the depth under it" + how + ": " + say(1));
        check(same(2), "a co-planar decal behind has it too" + how + ": " + say(2));
        check(!same(3), "without GXSetCoPlanar it has its own" + how + ": " + say(3));
        stream_begin(st);
        st.port(0, 0, 640, 528);
    }
}

struct Place { float x, y; };
// A line or a point of the stream's: position, colour and texture coordinate 0; with `seventh` a texture coordinate 7 too, which
// the renderer draws with Vulkan's own lines and points.
void stream_ends(Stream& st, uint8_t opcode, std::initializer_list<Place> places, bool seventh = false) {
    stream_format(st, true);
    if (seventh) st.cp(0x60, 1u | 1u << 14), st.cp(0x90, 1u << 23 | 4u << 24);
    st.u8(opcode), st.u16(uint32_t(places.size()));
    for (const auto& [x, y] : places) {
        st.u32(f2u(x)), st.u32(f2u(y)), st.u32(f2u(-0.5f)), st.u32(0xFFFFFFFFu), st.u32(0), st.u32(0);
        if (seventh) st.u32(0), st.u32(0);
    }
}

// GXSetFieldMode's half aspect (BP 0x22 bit 22) makes a line half as high, so that one across the screen is half as thick and one
// down it as wide as ever; a point keeps its size (libogc).
void half_aspect(Target& t, Stream& st) {
    double across[2], down[2], length[2], point[2], thin = 0;
    for (const uint32_t half : {0u, 1u}) {
        stream_begin(st);
        st.bp(0x22, 72u | 120u << 8 | half << 22);  // 12 and 20 pixels
        stream_ends(st, 0xA8, {{100, 100}, {300, 100}, {100, 200}, {100, 400}});
        stream_ends(st, 0xB8, {{500, 300}});
        st.bp(0x22, 6u | 6u << 8 | half << 22);
        stream_ends(st, 0xA8, {{350, 100}, {450, 100}});
        st.bp(0x22, 6u | 6u << 8);
        st.end_frame(), st.send();
        const auto px = t.shown();
        across[half] = light(px, 200, 80, 201, 120), down[half] = light(px, 80, 300, 120, 301), length[half] = light(px, 100, 150, 101, 450);
        point[half] = light(px, 470, 270, 530, 330), thin = light(px, 400, 90, 401, 110);
    }
    const auto both = [](const double* v) { return std::to_string(v[0]) + ", with half aspect " + std::to_string(v[1]); };
    check(std::fabs(across[0] - 12) <= 1 && std::fabs(across[1] - 6) <= 1, "a line 12 pixels wide across the screen: " + both(across));
    check(std::fabs(down[0] - 12) <= 1 && std::fabs(down[1] - 12) <= 1, "... and down it: " + both(down));
    check(std::fabs(length[0] - 200) <= 1 && std::fabs(length[1] - 200) <= 1, "... and its length: " + both(length));
    check(std::fabs(point[0] - 400) <= 41 && std::fabs(point[1] - 400) <= 41, "a point 20 pixels across covers: " + both(point));
    check(std::fabs(thin - 1) <= 0.2, "a line a pixel wide stays one with half aspect: " + std::to_string(thin));
}

// GXSetLineWidth's and GXSetPointSize's texture offsets (BP 0x22 bits 16-21) with GXEnableTexOffsets (BP 0x30 bits 18, 19), over the
// numbered texture (16 y + x at texel x, y), every vertex at its corner: sixteen pixels of a point or across a line are its
// sixteen texels with an offset of one, eight of them with a half, and none without the coordinate's bit.
void coordinates_across(Target& t, Stream& st, bool large_points) {
    struct Case { const char* what; uint32_t code, enabled; int step; };  // step: texels, in halves, a pixel
    for (const Case& k : {Case{"by one", 5, 1, 2}, Case{"by a half", 4, 1, 1}, Case{"not enabled", 5, 0, 0}}) {
        stream_begin(st);
        numbered_texture(st);
        st.bp(0x00, 1u | 1u << 4);
        st.bp(0x30, 15u | k.enabled << 18 | k.enabled << 19);
        st.bp(0x22, 96u | 96u << 8 | k.code << 16 | k.code << 19);  // both 16 pixels
        stream_ends(st, 0xB8, {{100, 100}});
        stream_ends(st, 0xB8, {{200, 100}}, true);
        stream_ends(st, 0xA8, {{300, 100}, {400, 100}, {500, 50}, {500, 150}});
        st.cp(0x60, 0), st.bp(0x22, 6u | 6u << 8), st.bp(0x30, 15);
        st.end_frame(), st.send();
        const auto px = t.shown();
        int wrong[4] = {};
        for (int i = 1; i < 15; ++i) {
            const int n = i * k.step / 2;
            const auto is = [&](int x, int y, int want) { return at(px, x, y)[0] == want; };
            for (int j = 1; j < 15; ++j) wrong[0] += !is(92 + i, 92 + j, n + 16 * (j * k.step / 2)), wrong[1] += !is(192 + i, 92 + j, n + 16 * (j * k.step / 2));
            wrong[2] += !is(350, 92 + i, n), wrong[3] += !is(492 + i, 100, n);
        }
        const auto tell = [&](const char* thing, int i, int x, int y) {
            check(wrong[i] == 0, std::string("a texture coordinate across ") + thing + ", " + k.what + ": " + std::to_string(wrong[i]) + " pixels wrong (" +
                                     rgb(at(px, x, y)) + " near the end)");
        };
        tell("a point", 0, 106, 106);
        if (large_points) tell("one of Vulkan's points", 1, 206, 106);
        tell("a line across the screen", 2, 350, 106), tell("a line down it", 3, 506, 100);
    }
    stream_begin(st);
}

// billy_render_test --bench [players] [frames] [vertices a strip] [pictures between]: what such a frame costs to decode and record,
// and to draw (the renderer's own time on the CPU, and the GPU's where it has timestamps).
int bench(host::Gpu& gpu, unsigned players, unsigned frames, unsigned strip, unsigned pictures) {
    Target t(gpu);
    RaceFrame race(strip);
    Stream st;
    st.setup();
    st.bp(0x43, 1), st.bp(0x41, (1u << 3) | (1u << 4));  // RGBA6_Z24, colour and alpha updates
    st.send();
    std::vector<double> record_ms, render_ms, between_ms;
    size_t paired = 0;
    size_t draws = 0, vertices = 0, states = 0, bytes = 0;
    auto& stats = gx::recorder_stats();
    uint64_t gpu0 = 0, timed0 = 0;
    for (unsigned n = 0; n < frames + 10; ++n) {
        if (n == 10) gpu0 = stats.gpu_ns.load(), timed0 = stats.gpu_timed.load();  // ten to warm up (pipelines, caches)
        race.frame(st, players, n);
        bytes = st.b.size();
        const uint64_t t0 = gx::now_ns();
        st.send();
        const uint64_t t1 = gx::now_ns();
        double drawn = 0;
        while (auto f = gx::next_frame(0)) {
            draws = f->draws.size(), vertices = f->vertices.size() + f->small.size() + f->tiny.size() + f->ground.size() + f->lit.size(), states = f->states.size();
            const uint64_t r0 = gx::now_ns();
            if (pictures) {  // held, and that many pictures between it and the frame before
                t.renderer.render_held(std::move(f));
                drawn += double(gx::now_ns() - r0) / 1e6;
                paired = t.renderer.pairing().paired;
                for (unsigned k = 1; k <= pictures; ++k) {
                    const uint64_t b0 = gx::now_ns();
                    const bool made = t.renderer.render_between(float(k) / float(pictures + 1)) != nullptr;
                    if (n >= 10 && made) between_ms.push_back(double(gx::now_ns() - b0) / 1e6);
                }
            } else {
                t.renderer.render(*f);
                drawn += double(gx::now_ns() - r0) / 1e6;
                gx::recycle_frame(std::move(f));
            }
        }
        if (n >= 10) record_ms.push_back(double(t1 - t0) / 1e6), render_ms.push_back(drawn);
    }
    vkDeviceWaitIdle(gpu.device);
    const uint64_t timed = stats.gpu_timed.load() - timed0;
    std::printf("bench: %u player%s, %u frames on %s: %llu bytes of commands a frame; %llu draws, %llu vertices, %llu states\n"
                "  decoding and recording %.3f ms a frame (median; fastest %.3f), drawing %.3f ms on the CPU (fastest %.3f), %.3f ms on the GPU\n",
                players, players == 1 ? "" : "s", frames, gpu.name.c_str(), static_cast<unsigned long long>(bytes),
                static_cast<unsigned long long>(draws), static_cast<unsigned long long>(vertices),
                static_cast<unsigned long long>(states), median(record_ms), *std::min_element(record_ms.begin(), record_ms.end()), median(render_ms),
                *std::min_element(render_ms.begin(), render_ms.end()),
                timed ? double(stats.gpu_ns.load() - gpu0) / 1e6 / double(timed) : 0.0);
    if (pictures && !between_ms.empty())
        std::printf("  %u picture%s between frames: %.3f ms each on the CPU (median; fastest %.3f), %.3f ms on the GPU; %llu matrices paired\n",
                    pictures, pictures == 1 ? "" : "s", median(between_ms), *std::min_element(between_ms.begin(), between_ms.end()),
                    t.renderer.between_gpu_ms(), static_cast<unsigned long long>(paired));
    else if (pictures) std::printf("  no pictures between frames were made\n");
    return 0;
}

// billy_render_test --bench-draws [draws] [frames]: what a frame of many small draws, each with a state of its own,
// costs to decode and record (F-Zero GX's race: 1,080 draws of 25 vertices, 1,076 states, 3.3 blocks a state).
// No GPU. Each draw is a display list of one strip with its matrices and its material before it, written as
// a game's library does: whole, though most of it is what it was. A line for each kind of change alone, and all.
int bench_draws(unsigned draws, unsigned frames) {
    RaceFrame lists(5);
    std::vector<RaceFrame::List> parts;
    for (unsigned i = 0; i < 270; ++i) parts.push_back(lists.list(1, 25, 1000 + i));  // (each four times a frame)
    Stream st;
    enum : unsigned { kMatrix = 1, kNormal = 2, kColor = 4, kTexture = 8, kStages = 16 };
    const float camera[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const auto frame = [&](unsigned changes, unsigned n) {
        st.bp(0x66, 0);
        st.xff(0x1020, {0.03f, 0, -0.04f, 0, -1.0f / 99.0f, -100.0f / 99.0f}), st.xf(0x1026, {0});
        st.cp(0xA0, RaceFrame::kPos), st.cp(0xB0, 12), st.cp(0xA1, RaceFrame::kNrm), st.cp(0xB1, 6), st.cp(0xA4, RaceFrame::kUv), st.cp(0xB4, 4);
        for (unsigned d = 0; d < draws; ++d) {
            const auto of = [&](unsigned kind, uint32_t every = 1) { return changes & kind ? d / every : 0; };
            const float move = float(of(kMatrix) + (changes & kMatrix ? n % 4 : 0)), turn = float(of(kNormal) % 100) / 100.0f;
            const float mv[12] = {1, 0, 0, move, 0, 1, 0, move / 2, 0, 0, 1, -10};
            st.tagged(0x0000, mv, 0x80300000u + 64 * d, camera);
            st.xff(0x0400, {1, turn, 0, -turn, 1, 0, 0, 0, 1});
            // The material: colours by the channels and the TEV's registers, a texture, the first of two stages.
            const uint32_t color = of(kColor), stages = of(kStages, 4) % 5;
            st.xf(0x100A, {0x202020FFu, 0x202020FFu, 0x808080FFu + (color << 8), 0xFFFFFFFFu});
            st.bp(0x00, 1u | (1u << 4) | (1u << 10)), st.bp(0x40, 1u | (3u << 1) | (1u << 4)), st.bp(0x41, 1u << 3), st.bp(0xF3, (7u << 16) | (7u << 19));
            for (uint32_t c = 0; c < 4; ++c) st.bp(0xE0 + 2 * c, 0x800000u | ((color + c) & 0xFF)), st.bp(0xE1 + 2 * c, 0x800000u | (color * 3 & 0xFF));
            st.texture(RaceFrame::kTex + (of(kTexture) % RaceFrame::kTextures) * 4096, 64, 64, 1);
            st.bp(0xC1, (5u << 4) | (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19));
            st.bp(0xC2, 15u | (15u << 4) | (15u << 8) | (stages << 12) | (1u << 19)), st.bp(0xC3, (7u << 4) | (7u << 7) | (7u << 10) | (1u << 19));
            for (uint32_t s = 0; s < 4; ++s) st.bp(0xF6 + 2 * s, 0 | (1u << 2)), st.bp(0xF7 + 2 * s, 2 | (3u << 2));
            st.cp(0x50, (3u << 9) | (3u << 11)), st.cp(0x60, 3u);
            st.cp(0x70, 1u | (4u << 1) | (3u << 10) | (1u << 13) | (5u << 14) | (1u << 21) | (3u << 22) | (8u << 25));
            const RaceFrame::List& l = parts[d % parts.size()];
            st.call(l.at, l.bytes);
        }
        st.end_frame(608, 448);
    };
    static constexpr struct {
        const char* name;
        unsigned changes;
    } kKinds[] = {{"nothing changes", 0}, {"position matrix", kMatrix}, {"both matrices", kMatrix | kNormal}, {"colours", kColor},
                  {"texture", kTexture}, {"stages", kStages}, {"matrices and texture", kMatrix | kNormal | kTexture}, {"all", 31}};
    gx::set_rendering(true, true);
    st.setup(), st.send();
    for (const auto& kind : kKinds) {
        std::vector<double> ms;
        size_t made = 0, states = 0, blocks = 0;
        for (unsigned n = 0; n < frames + 10; ++n) {
            frame(kind.changes, n);
            const uint64_t t0 = gx::now_ns();
            st.send();
            const uint64_t t1 = gx::now_ns();
            while (auto f = gx::next_frame(0)) made = f->draws.size(), states = f->states.size(), blocks = f->states.blocks(), gx::recycle_frame(std::move(f));
            if (n >= 10) ms.push_back(double(t1 - t0) / 1e6);
        }
        std::printf("%-22s %.3f ms a frame (median; fastest %.3f); %llu draws, %llu states of %.2f new blocks\n", kind.name, median(ms),
                    *std::min_element(ms.begin(), ms.end()), static_cast<unsigned long long>(made), static_cast<unsigned long long>(states),
                    double(blocks) / double(std::max<size_t>(1, states)));
    }
    return 0;
}

// billy_render_test --mtxtag: the bytes mtxtag.cpp's two loaders write to the FIFO for a fixed
// set of matrices and slots, in hex, for tools/check/mtxtag_check.py to compare with what the
// game's own code writes for the same.
int mtxtag_bytes() {
    constexpr uint32_t kMatrix = 0x80600000u, kFifo = 0x00700000u;
    billy::init_gpu();
    rt::Cpu c = rt::new_cpu();
    const auto reg = [&](uint32_t address, uint32_t value) {
        for (const billy::MmioRange& r : billy::g_mapped)
            if (address >= r.begin && address < r.end) return r.write(c, address, value, 4);
        rt::fatal(nullptr, "render_test: register %08X isn't mapped", address);
    };
    reg(0xCC00300Cu, kFifo), reg(0xCC003010u, kFifo + 0xFFE0u), reg(0xCC003014u, kFifo);  // the CPU's FIFO, not linked to the GPU
    static constexpr uint32_t kSlots[4] = {0, 3, 27, 30};
    for (uint32_t k = 0; k < 4; ++k)
        for (uint32_t i = 0; i < 12; ++i) rt::poke32(kMatrix + 64 * k + 4 * i, 0x3F800000u + 0x00010203u * (k * 12 + i + 1));
    for (const rt::Provided& p : billy::mtxtag::replacements())
        for (uint32_t k = 0; k < 4 && p.address == 0x801F7A6Cu; ++k) {  // (the loader; the look-at is a wrapper)
            c.r[3] = kMatrix + 64 * k, c.r[4] = kSlots[k], c.lr = 0x80001234u;
            p.fn(c);
        }
    for (int i = 0; i < 32; ++i) rt::g_pipe_write(c, 0, 1);  // the last burst out
    std::printf("mtxtag: ");
    for (uint32_t i = 0; i < 2 * 4 * 53; ++i) std::printf("%02x", *rt::guest_ptr(0x80000000u + kFifo + i));
    std::printf("\n");
    return 0;
}

// The lock-on cursor's lifted draw, for mtxtag_check: notes the context its loads would carry.
uint8_t g_cursor_context = 0;
void cursor_original(rt::Cpu&) {
    g_cursor_context = billy::set_matrix_context(0);
    billy::set_matrix_context(g_cursor_context);
}

// billy_render_test --mtxtag-check: the tagging GXLoadPosMtxImm (mtxtag.cpp) writes the original's bytes,
// from a model's draw (802132DC's call, the model kept in r30) and from elsewhere. (The look-at's wrapper,
// which only reads the view the original leaves, needs the lifted original: not here.) And the lock-on
// cursor's draw runs its original (here a stand-in that notes it) with its loads following the scene.
int mtxtag_check() {
    constexpr uint32_t kMatrix = 0x80600000u, kFifo = 0x00700000u;
    billy::init_gpu();
    rt::Cpu c = rt::new_cpu();
    const auto reg = [&](uint32_t address, uint32_t value) {
        for (const billy::MmioRange& r : billy::g_mapped)
            if (address >= r.begin && address < r.end) return r.write(c, address, value, 4);
        rt::fatal(nullptr, "render_test: register %08X isn't mapped", address);
    };
    reg(0xCC00300Cu, kFifo), reg(0xCC003010u, kFifo + 0xFFE0u), reg(0xCC003014u, kFifo);
    for (uint32_t i = 0; i < 12; ++i) rt::poke32(kMatrix + 4 * i, 0x3F800000u + i);
    const auto replacements = billy::mtxtag::replacements();
    const rt::Provided* loader = nullptr;
    for (const rt::Provided& p : replacements)
        if (p.address == 0x801F7A6Cu) loader = &p;
    const rt::Provided* cursor = nullptr;
    for (const rt::Provided& p : replacements)
        if (p.address == 0x800308D4u) cursor = &p;
    if (!loader || !cursor || replacements.size() != 3)
        return std::puts("FAIL mtxtag: GXLoadPosMtxImm, the look-at's wrapper and the lock-on cursor's"), 1;
    g_cursor_context = 0xFF;
    cursor->fn(c);
    const uint8_t after = billy::set_matrix_context(0);
    if (g_cursor_context != gx::kContextFollowsWorld || after != gx::kContextNone)
        return std::printf("FAIL mtxtag: the lock-on cursor's loads carry context %u (and %u after it)\n", g_cursor_context, after), 1;
    c.r[3] = kMatrix, c.r[4] = 0, c.lr = 0x801F0650u;
    loader->fn(c);
    c.r[3] = kMatrix, c.r[4] = 3, c.lr = 0x80213304u, c.r[30] = 0x80700000u;
    loader->fn(c);
    for (int i = 0; i < 32; ++i) rt::g_pipe_write(c, 0, 1);  // the last burst out
    int failures = 0;
    for (uint32_t k = 0; k < 2; ++k) {
        const uint8_t* b = rt::guest_ptr(0x80000000u + kFifo + 53 * k);
        const uint32_t head = uint32_t(b[1]) << 24 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 8 | b[4];
        bool ok = b[0] == 0x10 && head == (0x000B0000u | (k ? 12u : 0u));
        for (uint32_t i = 0; i < 12 && ok; ++i) {
            const uint8_t* w = b + 5 + 4 * i;
            ok = (uint32_t(w[0]) << 24 | uint32_t(w[1]) << 16 | uint32_t(w[2]) << 8 | w[3]) == 0x3F800000u + i;
        }
        if (!ok) ++failures, std::printf("FAIL mtxtag: load %u (%s) isn't GXLoadPosMtxImm's bytes\n", k, k ? "a model's" : "another caller's");
    }
    if (!failures) std::puts("mtxtag: the tagging loader writes the original's bytes");
    return failures ? 1 : 0;
}

// billy_render_test --bench-dff <file.dff> [times]: billy --bench-record without the game (the recorder's
// cost on a captured frame). With BILLY_PROFILE=1 on Windows, a sampler (another thread stopping this one
// every few hundred microseconds) prints where the time goes, by function (inlined ones too) and by line;
// it needs the build's program database (built with /Zi, linked with /DEBUG): Visual Studio's build only
// (MinGW's DbgHelp header lacks the inline-frame calls).
#if defined(_MSC_VER) && defined(_M_X64)
struct Sampler {
    HANDLE target = nullptr;
    std::atomic<bool> stop{false};
    std::thread thread;
    // (Room made beforehand: nothing may allocate while the other thread is stopped, it may hold the heap's lock.)
    std::vector<uint64_t> pcs = std::vector<uint64_t>(1u << 22);
    size_t taken = 0;
    void start() {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &target, 0, FALSE, DUPLICATE_SAME_ACCESS);
        thread = std::thread([this] {
            while (!stop.load(std::memory_order_relaxed) && taken < pcs.size()) {
                if (SuspendThread(target) != DWORD(-1)) {
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_CONTROL;
                    const bool got = GetThreadContext(target, &c);
                    ResumeThread(target);
                    if (got) pcs[taken++] = c.Rip;
                }
                const uint64_t until = gx::now_ns() + 250'000;
                while (gx::now_ns() < until) std::this_thread::yield();
            }
        });
    }
    void report() {
        stop = true;
        thread.join();
        std::unordered_map<uint64_t, uint64_t> counts;
        for (size_t i = 0; i < taken; ++i) ++counts[pcs[i]];
        const HANDLE p = GetCurrentProcess();
        SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
        SymInitialize(p, nullptr, TRUE);
        std::unordered_map<std::string, uint64_t> by_function, by_line;
        uint64_t total = 0;
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 512];
        for (const auto& [pc, n] : counts) {
            total += n;
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
            std::memset(buf, 0, sizeof buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO), sym->MaxNameLen = 511;
            DWORD64 disp = 0;
            std::string name = "?";
            DWORD context = 0, frame = 0;
            if (SymAddrIncludeInlineTrace(p, pc) && SymQueryInlineTrace(p, pc, 0, pc, pc, &context, &frame) &&
                SymFromInlineContext(p, pc, context, &disp, sym))
                name = sym->Name;
            else if (SymFromAddr(p, pc, &disp, sym)) name = sym->Name;
            by_function[name] += n;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof line;
            DWORD ldisp = 0;
            std::string where = "?";
            if (SymGetLineFromInlineContext(p, pc, context, 0, &ldisp, &line) || SymGetLineFromAddr64(p, pc, &ldisp, &line)) {
                const char* file = std::strrchr(line.FileName, '\\');
                where = std::string(file ? file + 1 : line.FileName) + ":" + std::to_string(line.LineNumber);
            }
            by_line[where + " " + name] += n;
        }
        const auto top = [&](const std::unordered_map<std::string, uint64_t>& m, const char* what, size_t k) {
            std::vector<std::pair<uint64_t, std::string>> v;
            for (const auto& [s, n] : m) v.emplace_back(n, s);
            std::sort(v.rbegin(), v.rend());
            std::printf("profile: %llu samples, by %s\n", static_cast<unsigned long long>(total), what);
            for (size_t i = 0; i < v.size() && i < k; ++i) std::printf("  %5.1f%%  %s\n", 100.0 * double(v[i].first) / double(total), v[i].second.c_str());
        };
        top(by_function, "function", 40);
        top(by_line, "line", 60);
    }
};
#endif
int bench_dff(const char* path, unsigned times) {
#if defined(_MSC_VER) && defined(_M_X64)
    std::unique_ptr<Sampler> sampler;
    if (const char* e = std::getenv("BILLY_PROFILE"); e && *e && *e != '0') sampler = std::make_unique<Sampler>(), sampler->start();
    const int code = billy::bench_recording(path, times);
    if (sampler) sampler->report();
    return code;
#else
    return billy::bench_recording(path, times);
#endif
}

// billy_render_test --hash-dff <file.dff> [loops]: a hash of every frame the replay records, member by
// member (vertices, indices, states, draws, copies, textures): for checking that a recorder change
// records the same frames, a stronger test than the picture.
struct FrameHash {
    uint64_t h = 0xCBF29CE484222325ull;
    void bytes(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
    }
    template <class T>
    void value(const T& v) { bytes(&v, sizeof v); }
};
int hash_dff(const char* path, unsigned loops) {
    unsigned n = 0;
    billy::replay_dff(path, loops, [&](gx::Frame& f) {
        FrameHash v, ix, st, dr, rest;
        v.bytes(f.vertices.data(), f.vertices.size() * sizeof(gx::Vertex));
        v.bytes(f.small.data(), f.small.size() * sizeof(gx::SmallVertex));
        v.bytes(f.tiny.data(), f.tiny.size() * sizeof(gx::TinyVertex));
        v.bytes(f.ground.data(), f.ground.size() * sizeof(gx::GroundVertex));
        v.bytes(f.lit.data(), f.lit.size() * sizeof(gx::LitVertex));
        ix.bytes(f.indices.data(), f.indices.size() * 4);
        for (size_t i = 0; i < f.states.size(); ++i) {
            const gx::State s = f.states[i];
            st.value(s);
        }
        for (const gx::StateInfo& i : f.state_info) st.value(i.load), st.value(i.view);
        for (const gx::Draw& d : f.draws) {
            dr.value(d.state), dr.value(d.has), dr.value(d.first_index), dr.value(d.index_count), dr.value(d.direct);
            const gx::PipelineKey& k = d.pipeline;
            for (uint8_t b : {k.topology, k.blend, k.src, k.dst, k.src_alpha, k.dst_alpha, k.op, k.op_alpha, k.write_mask, k.logic, k.depth_out,
                              k.small_vertices, k.no_clip})
                dr.value(b);
            dr.value(d.shape), dr.value(d.cull), dr.value(d.depth_test), dr.value(d.depth_write), dr.value(d.depth_func);
            dr.value(d.viewport), dr.value(d.scissor), dr.value(d.line_width), dr.value(d.point_size), dr.value(d.textures);
            for (const gx::Sampler& s : d.samplers)
                for (int b : {int(s.wrap_s), int(s.wrap_t), int(s.mag_linear), int(s.min_linear), int(s.mip), int(s.lod_bias), int(s.min_lod),
                              int(s.max_lod), int(s.max_aniso)})
                    dr.value(b);
            dr.value(d.primitive), dr.value(d.tag), dr.value(d.context);
            if (d.pipeline.small_vertices == gx::kLayoutGround || d.pipeline.small_vertices == gx::kLayoutLit) dr.value(d.constants);
        }
        for (const gx::Copy& c : f.copies) {
            rest.value(c.src), rest.value(c.dest), rest.value(c.dest_width), rest.value(c.dest_height), rest.value(c.format);
            for (bool b : {c.to_xfb, c.half_scale, c.from_depth, c.to_memory, c.efb_alpha, c.clear, c.clear_color, c.clear_alpha, c.clear_depth,
                           c.clamp_top, c.clamp_bottom})
                rest.value(b);
            rest.value(c.texture), rest.value(c.clear_rgba), rest.value(c.clear_z), rest.value(c.gamma), rest.value(c.filter);
        }
        for (const gx::Packet& p : f.packets) rest.value(uint8_t(p.kind)), rest.value(p.index);
        for (const gx::Texture& t : f.textures) rest.value(t.id), rest.value(t.width), rest.value(t.height), rest.value(t.levels), rest.bytes(t.rgba.data(), t.rgba.size());
        rest.bytes(f.released.data(), f.released.size() * 4);
        for (const gx::Load& l : f.loads) rest.value(l.tag), rest.value(l.id), rest.value(l.context), rest.value(l.slot), rest.value(l.view), rest.value(l.mv);
        for (const gx::View& w : f.views) rest.value(w.m), rest.value(w.projection), rest.value(w.has_projection);
        rest.value(f.alpha_target), rest.value(f.z_at);
        char ground[48] = "";  // (only where there are any: hashes of frames without stay as they were)
        if (!f.ground.empty()) std::snprintf(ground, sizeof ground, " ground %zu", f.ground.size());
        if (!f.lit.empty()) std::snprintf(ground + std::strlen(ground), sizeof ground - std::strlen(ground), " lit %zu", f.lit.size());
        std::printf("frame %u: vertices %016llX (%zu %zu %zu%s) indices %016llX (%zu) states %016llX (%zu) draws %016llX (%zu) rest %016llX\n", n++,
                    static_cast<unsigned long long>(v.h), f.vertices.size(), f.small.size(), f.tiny.size(), ground, static_cast<unsigned long long>(ix.h),
                    f.indices.size(), static_cast<unsigned long long>(st.h), f.states.size(), static_cast<unsigned long long>(dr.h), f.draws.size(),
                    static_cast<unsigned long long>(rest.h));
    });
    return 0;
}

// billy_render_test --watch-test: texture.hpp's PageWatch, which tells the texture cache which
// pages of guest memory were written since it last read them (by protecting them and taking the
// fault of the first write): a write after protect() is seen, pages not written stay clean, and
// with writers on other threads while pages are protected again and again, no write is missed.
int watch_test() {
    const size_t page = gx::PageWatch::page_size();
    constexpr size_t kPages = 9;
    std::vector<uint8_t> memory((kPages + 1) * page);  // (whole pages of its own inside it)
    uint8_t* const base = memory.data() + (page - reinterpret_cast<uintptr_t>(memory.data()) % page) % page;
    gx::PageWatch w;
    if (!w.start(base, kPages * page)) {
        std::puts("watch: write protection can't be used here: skipped");
        return 77;
    }
    check(gx::PageWatch::page_size() % 4096 == 0, "watch: the page size is the system's (" + std::to_string(page) + " bytes)");
    uint64_t m = 0;
    for (size_t i = 0; i < kPages; ++i) m = w.protect(base + i * page, page);  // (a run each: a write marks its page alone)
    check(!w.written_since(base, kPages * page, m), "watch: nothing written, nothing seen");
    uint8_t sum = 0;
    for (size_t i = 0; i < kPages * page; i += 64) sum = uint8_t(sum + base[i]);  // (reading protected pages doesn't fault)
    check(w.faults() == 0 && sum == 0, "watch: reads don't fault");
    reinterpret_cast<volatile uint8_t*>(base)[2 * page + 5] = 7;
    check(base[2 * page + 5] == 7 && w.faults() == 1, "watch: a write to a protected page goes on after its fault");
    check(w.written_since(base + 2 * page + 100, 8, m) && w.written_since(base, kPages * page, m), "watch: the write is seen");
    check(!w.written_since(base, 2 * page, m) && !w.written_since(base + 3 * page, 6 * page, m), "watch: pages not written stay clean");
    reinterpret_cast<volatile uint8_t*>(base)[2 * page + 6] = 8;
    check(w.faults() == 1, "watch: a page written since its fault is writable until protected again");
    const uint64_t m2 = w.protect(base + 2 * page, 1);
    check(!w.written_since(base + 2 * page, page, m2) && w.written_since(base + 2 * page, page, m), "watch: protected again, clean from the new mark");
    // Four writers, two pages each (page 8 left alone), while this thread protects every page again
    // and again and reads it, as the texture cache hashes: a page found clean since its mark must
    // hold what was read then.
    constexpr unsigned kWriters = 4;
    std::atomic<bool> go{false}, done{false};
    std::vector<std::thread> writers;
    for (unsigned t = 0; t < kWriters; ++t)
        writers.emplace_back([&, t] {
            while (!go.load()) std::this_thread::yield();
            for (uint64_t n = 1; n <= 20000; ++n) {
                const size_t at = (2 * t + (n & 1)) * page + 8 * (n % 16);
                std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(base + at)).store(n * kWriters + t, std::memory_order_relaxed);
                if (n % 64 == 0) std::this_thread::yield();
            }
        });
    struct Seen {
        uint64_t mark;
        uint64_t words[16];
    } seen[kPages];
    const auto read = [&](size_t p, Seen& s) {
        s.mark = w.protect(base + p * page, page);
        for (unsigned k = 0; k < 16; ++k) s.words[k] = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(base + p * page + 8 * k)).load(std::memory_order_relaxed);
    };
    for (size_t p = 0; p < kPages; ++p) read(p, seen[p]);
    go = true;
    unsigned missed = 0, rounds = 0;
    const auto check_all = [&] {
        for (size_t p = 0; p < kPages; ++p) {
            // The words first, then whether the page was written: a write that lands before the words
            // are read was marked before it landed.
            uint64_t now[16];
            for (unsigned k = 0; k < 16; ++k) now[k] = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(base + p * page + 8 * k)).load(std::memory_order_seq_cst);
            if (!w.written_since(base + p * page, page, seen[p].mark)) {
                for (unsigned k = 0; k < 16; ++k) missed += now[k] != seen[p].words[k];
            } else {
                read(p, seen[p]);
            }
        }
    };
    // A store that faulted is made again when the handler returns, and a page protected again before
    // that faults it once more. Protected without end by a thread that never waits, the writers can stand
    // still for as long as it wins that race. So the pages are protected a bounded number of times, with
    // a pause between the rounds: every store lands.
    std::thread watcher([&] {
        constexpr unsigned kRounds = 2000;
        while (!done.load() && rounds < kRounds) check_all(), ++rounds, std::this_thread::yield();
    });
    for (auto& t : writers) t.join();
    done = true;
    watcher.join();
    check_all();
    check(missed == 0, "watch: four writers on other threads, pages protected again " + std::to_string(rounds) + " times: no write missed (" +
                           std::to_string(w.faults()) + " faults)");
    check(!w.written_since(base + 8 * page, page, m), "watch: the page no writer touched stays clean");
    w.stop();
    const uint64_t faults = w.faults();
    base[3] = 1, base[5 * page] = 1;
    check(w.faults() == faults, "watch: stopped, the pages are writable without faults");
    // What start refuses, and two watches at once.
    check(!w.start(base + 1, page) && !w.start(base, page + 1) && !w.start(base, 0) && !w.on(),
          "watch: a region not of whole pages isn't watched");
    check(w.start(base, 4 * page) && !w.start(base, 4 * page), "watch: started again after stopping; not twice");
    gx::PageWatch other;
    check(other.start(base + 4 * page, 4 * page), "watch: a second watch over other pages");
    const uint64_t a = w.protect(base + page - 8, 16), o = other.protect(base + 4 * page, 4 * page);  // (16 bytes across pages 0 and 1)
    reinterpret_cast<volatile uint8_t*>(base)[page + 3] = 9;
    reinterpret_cast<volatile uint8_t*>(base)[6 * page] = 9;
    check(w.written_since(base + page - 8, 16, a) && w.written_since(base + page, 1, a) && w.written_since(base, page, a) &&
              !w.written_since(base + 2 * page, page, a),
          "watch: a range across a page boundary protects both pages, one run: a write to the second marks both");
    check(other.written_since(base + 6 * page, page, o) && other.written_since(base + 4 * page, 4 * page, o) && other.faults() == 1,
          "watch: the second watch sees its own write");
    const uint64_t faults_before = other.faults();
    for (size_t i = 4; i < 8; ++i) reinterpret_cast<volatile uint8_t*>(base)[i * page + 1] = 3;
    check(other.faults() == faults_before, "watch: the run's first write made all of it writable: one fault for the run");
    // A run whose pages were protected again one by one: a write marks the page's own run alone.
    const uint64_t o2 = other.protect(base + 4 * page, 2 * page), o3 = other.protect(base + 6 * page, page);
    reinterpret_cast<volatile uint8_t*>(base)[6 * page + 2] = 4;
    check(other.written_since(base + 6 * page, page, o3) && !other.written_since(base + 4 * page, 2 * page, o2),
          "watch: runs protected apart are marked apart");
    check(!w.fault(base + 4 * page) && !w.fault(base - 1) && !other.fault(base + 3 * page), "watch: a fault outside a watch isn't its");
    reinterpret_cast<volatile uint8_t*>(base)[2 * page] = 9;
    check(!w.written_since(base + 2 * page, page, a), "watch: a page never protected isn't marked when written");
    // Two threads can write to a page at once: the first opens it, and the second's fault may be told long after, on a
    // busy computer. It is still the watch's, and changes nothing.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const uint64_t told = other.faults();
    check(other.fault(base + 6 * page + 2) && other.fault(base + 6 * page + 2) && other.faults() == told, "watch: a fault told late, its page open by then, is the watch's");
    using rt::FaultAccess;
    check(rt::x86_fault(0x7) == FaultAccess::write && rt::x86_fault(0x5) == FaultAccess::other && rt::x86_fault(0x15) == FaultAccess::other && rt::x86_fault(0) == FaultAccess::other,
          "watch: x86-64's store is told from its load, fetch or misaligned access");
    check(rt::arm64_fault(0x9200004F) == FaultAccess::write && rt::arm64_fault(0x9200000F) == FaultAccess::other && rt::arm64_fault(0x8200000F) == FaultAccess::other &&
              rt::arm64_fault(0x92000061) == FaultAccess::other && rt::arm64_fault(0x9200014F) == FaultAccess::other,
          "watch: ARM64's store is told from its load, fetch, misaligned atomic or cache maintenance");
    check(rt::arm32_fault(0x80F) == FaultAccess::write && rt::arm32_fault(0x00F) == FaultAccess::other && rt::arm32_fault(0x8000080F) == FaultAccess::other,
          "watch: 32-bit ARM's store is told from its load or fetch");
    other.stop(), w.stop();
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

// billy_render_test --pack-test: texture packs (texture.hpp), without a GPU. Names: the same bytes
// give the same name, another palette or format another; names read back. PNG files round trip.
// Then through the texture cache: textures dumped once each, as decoded; a replacement in a folder
// of the load folder drawn in its texture's place once read (the original until then), with its
// mip levels and LOD shift; the folder read again (files added, edited, removed: only those textures
// made again); a place whose texture changes every frame no longer dumped; packs off, the original again.
int pack_test() {
    namespace fs = std::filesystem;
    // Names.
    std::vector<uint8_t> bytes(512), palette_a(32), palette_b(32);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = uint8_t(i * 7 + 3);
    for (size_t i = 0; i < palette_a.size(); ++i) palette_a[i] = uint8_t(i), palette_b[i] = uint8_t(i);
    palette_b[5] ^= 0x10;
    const gx::PackId a = gx::pack_id(8, 32, 32, 1, bytes.data(), bytes.size(), palette_a.data(), 32, 2);
    const gx::PackId a2 = gx::pack_id(8, 32, 32, 1, std::vector<uint8_t>(bytes).data(), bytes.size(), std::vector<uint8_t>(palette_a).data(), 32, 2);
    const gx::PackId b = gx::pack_id(8, 32, 32, 1, bytes.data(), bytes.size(), palette_b.data(), 32, 2);
    const gx::PackId b_format = gx::pack_id(8, 32, 32, 1, bytes.data(), bytes.size(), palette_a.data(), 32, 1);
    check(a == a2 && gx::pack_name(a, 8, 32, 32) == gx::pack_name(a2, 8, 32, 32), "packs: the same bytes and palette, the same name");
    check(a.texture == b.texture && a.palette != b.palette && gx::pack_name(a, 8, 32, 32) != gx::pack_name(b, 8, 32, 32),
          "packs: another palette, another name (" + gx::pack_name(a, 8, 32, 32) + ", " + gx::pack_name(b, 8, 32, 32) + ")");
    check(a.palette != b_format.palette, "packs: the palette's format counts");
    const gx::PackId i8 = gx::pack_id(1, 32, 16, 1, bytes.data(), bytes.size(), nullptr, 0, 0);
    check(i8.texture != a.texture && i8.palette == 0 && gx::pack_id(1, 16, 32, 1, bytes.data(), bytes.size(), nullptr, 0, 0).texture != i8.texture &&
              gx::pack_id(1, 32, 16, 2, bytes.data(), bytes.size(), nullptr, 0, 0).texture != i8.texture,
          "packs: the format, the shape and the level count count");
    bytes[300] ^= 1;
    check(gx::pack_id(1, 32, 16, 1, bytes.data(), bytes.size(), nullptr, 0, 0).texture != i8.texture, "packs: one bit of the data counts");
    bytes[300] ^= 1;
    // Fixed values: the names are a file format (texture.hpp: pack_id never changes).
    const std::string fixed = gx::pack_name(i8, 1, 32, 16);
    std::printf("     (the fixed name: %s)\n", fixed.c_str());
    check(fixed == "d78e48d37721e809_I8_32x16.png", "packs: the hash is the one it always was (" + fixed + ")");
    gx::PackId parsed;
    const std::string name_a = gx::pack_name(a, 8, 32, 32);
    std::string upper = name_a;
    for (char& c : upper) c = char(std::toupper(static_cast<unsigned char>(c)));
    check(gx::parse_pack_name(name_a, parsed) && parsed == a && gx::parse_pack_name(upper, parsed) && parsed == a &&
              gx::parse_pack_name(fixed, parsed) && parsed == i8,
          "packs: names read back (any case)");
    check(!gx::parse_pack_name("c4b1ffd06c9b3d39_I8_32x16.jpg", parsed) && !gx::parse_pack_name("c4b1ffd06c9b3d3_I8_32x16.png", parsed) &&
              !gx::parse_pack_name("c4b1ffd06c9b3d39_I9_32x16.png", parsed) && !gx::parse_pack_name("c4b1ffd06c9b3d39_I8_32y16.png", parsed) &&
              !gx::parse_pack_name("c4b1ffd06c9b3d39_C8_32x16.png", parsed) && !gx::parse_pack_name("c4b1ffd06c9b3d39_I8_32x16_0000000000000000.png", parsed) &&
              !gx::parse_pack_name("c4b1ffd06c9b3d39_I8_4294967297x16.png", parsed) &&
              !gx::parse_pack_name("c4b1ffd06c9b3d39_I8_32x4294967297.png", parsed) &&
              !gx::parse_pack_name("c4b1ffd06c9b3d39_I8_+32x16.png", parsed) && !gx::parse_pack_name("c4b1ffd06c9b3d39_I8_32x16x.png", parsed) && !gx::parse_pack_name("notes.txt", parsed),
          "packs: other names aren't a texture's");

    // PNG files.
    const fs::path root = fs::current_path() / "pack_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "load" / "folder", ec);
    std::vector<uint8_t> px(3 * 2 * 4);
    for (size_t i = 0; i < px.size(); ++i) px[i] = uint8_t(i * 37 + 1);
    std::string error;
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> back;
    check(host::save_png(root / "round.png", 3, 2, px.data(), error) && host::load_png(root / "round.png", w, h, back, error) && w == 3 && h == 2 &&
              back == px,
          "packs: a PNG file reads back as written, alpha too " + error);
#if defined(_WIN32)
    // Native file access reads a PNG even when a folder's UTF-16 name has no UTF-8 spelling.
    {
        const fs::path odd = root / fs::path(L"half-\xD83D");
        const bool made = fs::create_directories(odd, ec) && fs::copy_file(root / "round.png", odd / "round.png", ec);
        std::string opened, missing;
        const bool read = host::load_png(odd / "round.png", w, h, back, opened) && w == 3 && h == 2 && back == px;
        const bool refused = !host::load_png(odd / "none.png", w, h, back, missing);
        check(made && read && refused && missing.find("half-\xEF\xBF\xBD") != std::string::npos,
              "packs: PNG loading uses the native path and reports a missing file: " + missing);
        fs::remove_all(odd, ec);
    }
#endif
    // A PNG whose header says 20000 x 20000 is refused by that, before any of it is decoded (a real one
    // would take 1.6 GB, twice, first).
    if (std::FILE* f = std::fopen((root / "huge.png").string().c_str(), "wb")) {
        static constexpr unsigned char kHeader[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R',
                                                    0, 0, 0x4e, 0x20, 0, 0, 0x4e, 0x20, 8, 6, 0, 0, 0};
        std::fwrite(kHeader, 1, sizeof kHeader, f);
        std::fclose(f);
    }
    error.clear();
    check(!host::load_png(root / "huge.png", w, h, back, error) && error.find("too large picture (20000x20000;") != std::string::npos,
          "packs: a 20000x20000 PNG is refused by its header: " + error);

    // Through the texture cache: an I8 texture with five levels, and a C4 one under two palettes.
    constexpr uint32_t kI8 = 0x00300000, kC4 = 0x00310000, kPalA = 0x00320000, kPalB = 0x00320100;
    uint32_t i8_bytes = 0;
    for (uint32_t l = 0, s = 16; l < 5; ++l, s = std::max(1u, s / 2)) i8_bytes += gx::texture_bytes(1, s, s);
    for (uint32_t i = 0; i < i8_bytes; ++i) rt::guest_ptr(0x80000000u | kI8)[i] = uint8_t(i * 13);
    for (uint32_t i = 0; i < 32; ++i) rt::guest_ptr(0x80000000u | kC4)[i] = uint8_t(i * 29 + 5);
    for (uint32_t i = 0; i < 32; ++i) rt::guest_ptr(0x80000000u | kPalA)[i] = uint8_t(i * 11), rt::guest_ptr(0x80000000u | kPalB)[i] = uint8_t(255 - i * 11);
    gx::load_tlut(kPalA, 0x40000, 32);
    gx::load_tlut(kPalB, 0x40200, 32);
    uint32_t bp[256] = {};
    const auto map_i8 = [&] {
        bp[0x80] = 1 << 5, bp[0x84] = (3 * 16 + 8) << 8;  // mipmapped, LOD up to 3.5: five levels (the fifth blended in)
        bp[0x88] = 15 | 15 << 10 | 1u << 20, bp[0x94] = kI8 >> 5;
    };
    const auto map_c4 = [&](uint32_t tmem) {
        bp[0x80] = 0, bp[0x84] = 0;
        bp[0x88] = 7 | 7 << 10 | 8u << 20, bp[0x94] = kC4 >> 5, bp[0x98] = (tmem >> 9) | 2u << 10;  // RGB5A3 palette
    };
    gx::Frame frame;
    const auto texture = [&](int32_t id) -> const gx::Texture* {
        for (const gx::Texture& t : frame.textures)
            if (t.id == id) return &t;
        return nullptr;
    };
    const auto end_frame = [&] {
        gx::wait_texture_packs();
        frame.clear();
        gx::textures_end_frame(frame);
    };
    gx::set_texture_packs({}, root / "dump");
    end_frame();
    map_i8();
    const int32_t id_i8 = gx::texture_for(bp, 0, frame, w, h);
    const gx::Texture* t = texture(id_i8);
    const std::vector<uint8_t> original = t ? std::vector<uint8_t>(t->rgba.begin(), t->rgba.begin() + 16 * 16 * 4) : std::vector<uint8_t>{};
    check(t && t->levels == 5 && t->lod_shift == 0, "packs: the I8 texture decoded, five levels");
    map_c4(0x40000);
    const int32_t id_a = gx::texture_for(bp, 0, frame, w, h);
    map_c4(0x40200);
    const int32_t id_b = gx::texture_for(bp, 0, frame, w, h);
    check(id_a != id_b, "packs: the C4 texture under two palettes is two textures");
    end_frame();
    map_i8();
    gx::texture_for(bp, 0, frame, w, h);  // (not decoded again: not dumped again)
    end_frame();
    std::vector<fs::path> dumped;
    for (const auto& e : fs::directory_iterator(root / "dump", ec)) dumped.push_back(e.path());
    std::sort(dumped.begin(), dumped.end());
    const gx::PackStats after_dump = gx::texture_pack_stats();
    check(dumped.size() == 3 && after_dump.dumped == 3, "packs: three textures, three files dumped (" + std::to_string(dumped.size()) + ")");
    const gx::PackId id_i8_pack = gx::pack_id(1, 16, 16, 5, rt::guest_ptr(0x80000000u | kI8), i8_bytes, nullptr, 0, 0);
    const fs::path i8_file = root / "dump" / gx::pack_name(id_i8_pack, 1, 16, 16);
    check(host::load_png(i8_file, w, h, back, error) && w == 16 && h == 16 && back == original,
          "packs: the I8 texture's file is its first level as decoded (" + i8_file.filename().string() + ")");
    unsigned palette_files = 0;
    for (const fs::path& p : dumped) palette_files += p.filename().string().find("_C4_8x8_") != std::string::npos;
    check(palette_files == 2, "packs: the C4 texture's two files, a palette hash each");

    // A replacement, 32x32 (twice the size: a level more, the LOD range one up), in a folder of the load folder.
    std::vector<uint8_t> yellow(32 * 32 * 4);
    for (size_t i = 0; i < yellow.size(); i += 4) yellow[i] = 250, yellow[i + 1] = 210, yellow[i + 2] = 20, yellow[i + 3] = 255;
    check(host::save_png(root / "load" / "folder" / gx::pack_name(id_i8_pack, 1, 16, 16), 32, 32, yellow.data(), error), "packs: a replacement written");
    gx::set_texture_packs(root / "load", {});
    end_frame();  // (the folder read: every texture released, to be made again)
    map_i8();
    const int32_t first = gx::texture_for(bp, 0, frame, w, h);
    t = texture(first);
    check(t && t->width == 16 && t->rgba.size() >= original.size() && std::equal(original.begin(), original.end(), t->rgba.begin()),
          "packs: the original drawn while its replacement is read");
    end_frame();  // (the replacement arrived: the texture released)
    map_i8();
    const int32_t replaced = gx::texture_for(bp, 0, frame, w, h);
    t = texture(replaced);
    size_t levels_bytes = 0;
    for (uint32_t s = 32; s >= 1; s /= 2) levels_bytes += size_t(s) * s * 4;
    check(replaced != first && t && t->width == 32 && t->height == 32 && t->levels == 6 && t->lod_shift == 1 && t->rgba.size() == levels_bytes &&
              t->rgba[0] == 250 && t->rgba[levels_bytes - 4] == 250 && t->rgba[levels_bytes - 2] == 20,
          "packs: the replacement drawn in its place, six levels, the LOD range one up");
    check(w == 16 && h == 16, "packs: the texture's size as the game has it is the original's");
    map_c4(0x40000);
    t = texture(gx::texture_for(bp, 0, frame, w, h));
    check(t && t->width == 8 && gx::texture_pack_stats().files == 1, "packs: a texture with no replacement is itself");

    // The folder read again (the menu's Reload): a file added is drawn, a file edited is read again,
    // a file removed gives the original back, and a texture whose file is unchanged isn't made again.
    const gx::PackId id_a_pack = gx::pack_id(8, 8, 8, 1, rt::guest_ptr(0x80000000u | kC4), 32, rt::guest_ptr(0x80000000u | kPalA), 32, 2);
    const fs::path c4_file = root / "load" / gx::pack_name(id_a_pack, 8, 8, 8);
    std::vector<uint8_t> green(8 * 8 * 4), blue(64 * 64 * 4);
    for (size_t i = 0; i < green.size(); i += 4) green[i] = 10, green[i + 1] = 200, green[i + 2] = 30, green[i + 3] = 255;
    for (size_t i = 0; i < blue.size(); i += 4) blue[i] = 5, blue[i + 1] = 40, blue[i + 2] = 240, blue[i + 3] = 255;
    check(host::save_png(c4_file, 8, 8, green.data(), error), "packs: a second replacement written");
    gx::set_texture_packs(root / "load", {});
    end_frame();  // (read again: the C4 texture released, the I8 one kept)
    map_i8();
    check(gx::texture_for(bp, 0, frame, w, h) == replaced && gx::texture_pack_stats().files == 2,
          "packs: read again, a texture whose file didn't change kept as it was");
    map_c4(0x40000);
    gx::texture_for(bp, 0, frame, w, h);
    end_frame();
    map_c4(0x40000);
    const int32_t green_id = gx::texture_for(bp, 0, frame, w, h);
    t = texture(green_id);
    check(t && t->width == 8 && t->rgba.size() >= 4 && t->rgba[1] == 200, "packs: read again, a file added drawn");
    const fs::path i8_load = root / "load" / "folder" / gx::pack_name(id_i8_pack, 1, 16, 16);
    check(host::save_png(i8_load, 64, 64, blue.data(), error), "packs: a replacement edited");
    fs::remove(c4_file, ec);
    gx::set_texture_packs(root / "load", {});
    end_frame();
    map_c4(0x40000);
    const int32_t c4_back = gx::texture_for(bp, 0, frame, w, h);
    t = texture(c4_back);
    check(c4_back != green_id && t && t->width == 8 && t->rgba.size() >= 4 && t->rgba[1] != 200 && gx::texture_pack_stats().files == 1,
          "packs: read again, a file removed gives the original back");
    map_i8();
    gx::texture_for(bp, 0, frame, w, h);  // (the edited file asked for)
    end_frame();
    map_i8();
    t = texture(gx::texture_for(bp, 0, frame, w, h));
    check(t && t->width == 64 && t->levels == 7 && t->lod_shift == 2 && t->rgba[2] == 240, "packs: read again, a file edited drawn as it now is");
    // A replacement larger than the GPU's textures may be (here 32 each way): halved until it fits.
    gx::set_largest_texture(32);
    std::vector<uint8_t> wide(128 * 64 * 4);
    for (size_t i = 0; i < wide.size(); i += 4) wide[i] = 5, wide[i + 1] = 180, wide[i + 2] = 60, wide[i + 3] = 255;
    check(host::save_png(i8_load, 128, 64, wide.data(), error), "packs: a replacement too large for the GPU written");
    gx::set_texture_packs(root / "load", {});
    end_frame();
    map_i8();
    gx::texture_for(bp, 0, frame, w, h);
    end_frame();
    map_i8();
    t = texture(gx::texture_for(bp, 0, frame, w, h));
    check(t && t->width == 32 && t->height == 16 && t->rgba.size() >= 4 && t->rgba[1] == 180,
          "packs: a replacement too large for the GPU halved to fit (" + std::to_string(t ? t->width : 0) + "x" + std::to_string(t ? t->height : 0) + ")");
    gx::set_largest_texture(0);

    // A place whose texture changes every frame: dumped a few times, then not while it does.
    gx::set_texture_packs({}, root / "dump2");
    end_frame();
    const uint64_t skipped = gx::texture_pack_stats().skipped;
    for (unsigned n = 0; n < 8; ++n) {
        rt::guest_ptr(0x80000000u | kC4)[0] = uint8_t(100 + n);
        gx::textures_invalidated();
        map_c4(0x40000);
        gx::texture_for(bp, 0, frame, w, h);
        end_frame();
    }
    size_t dump2 = 0;
    for (const auto& e : fs::directory_iterator(root / "dump2", ec)) dump2 += e.is_regular_file();
    check(dump2 == 3 && gx::texture_pack_stats().skipped - skipped == 5,
          "packs: a texture changing every frame dumped three times, then skipped (" + std::to_string(dump2) + " files)");

    // A replacement that isn't a PNG: said in the log, and the game's own texture drawn, not a stop.
    fs::create_directories(root / "load_bad", ec);
    {
        std::FILE* bad = std::fopen((root / "load_bad" / gx::pack_name(id_i8_pack, 1, 16, 16)).string().c_str(), "wb");
        if (bad) std::fputs("not a PNG", bad), std::fclose(bad);
    }
    gx::set_texture_packs(root / "load_bad", {});
    end_frame();
    map_i8();
    gx::texture_for(bp, 0, frame, w, h);
    end_frame();  // (its file tried and failed)
    map_i8();
    t = texture(gx::texture_for(bp, 0, frame, w, h));
    check(t && t->width == 16 && t->levels == 5 && std::equal(original.begin(), original.end(), t->rgba.begin()),
          "packs: a file that can't be read leaves the original");

    // A pack with Dolphin's names (pack_names.hpp), its file added while the game runs: found by the Reload.
    fs::create_directories(root / "load_names", ec);
    check(host::save_png(root / "load_names" / gx::pack_name(id_a_pack, 8, 8, 8), 8, 8, green.data(), error), "packs: another folder");
    gx::set_texture_packs(root / "load_names", {});
    end_frame();
    map_i8();
    t = texture(gx::texture_for(bp, 0, frame, w, h));
    check(t && t->width == 16, "packs: no file for the texture yet");
    char foreign[64];
    std::snprintf(foreign, sizeof foreign, "tex1_16x16_m_%016llx_1.png",
                  static_cast<unsigned long long>(gx::xxh64(rt::guest_ptr(0x80000000u | kI8), gx::texture_bytes(1, 16, 16))));
    check(host::save_png(root / "load_names" / foreign, 32, 32, yellow.data(), error), "packs: a file with Dolphin's name added");
    gx::set_texture_packs(root / "load_names", {});
    end_frame();
    map_i8();
    gx::texture_for(bp, 0, frame, w, h);  // (asked for)
    end_frame();
    map_i8();
    t = texture(gx::texture_for(bp, 0, frame, w, h));
    check(t && t->width == 32 && t->rgba.size() >= 4 && t->rgba[0] == 250, "packs: a file with Dolphin's name drawn after a Reload");

    // Packs off: the original again.
    gx::set_texture_packs({}, {});
    end_frame();
    map_i8();
    t = texture(gx::texture_for(bp, 0, frame, w, h));
    check(t && t->width == 16 && t->levels == 5 && std::equal(original.begin(), original.end(), t->rgba.begin()), "packs: off, the original again");

    // The cache's bound (texture.hpp): a palette changed every frame (a fade) makes a texture each
    // time. Small ones, six a frame: no more than kCacheEntries kept; large ones, one a frame: no
    // more than kCacheBytes; the one just drawn is still cached.
    {
        constexpr uint32_t kTex = 0x00400000, kPal = 0x00500000, kTmem = 0x60000;
        std::map<int32_t, size_t> live;  // made and not released: id -> bytes
        const auto churn = [&](uint32_t size, unsigned frames, unsigned per_frame) {
            for (uint32_t i = 0; i < size * size; ++i) rt::guest_ptr(0x80000000u | kTex)[i] = uint8_t(i * 7);
            bp[0x80] = 0, bp[0x84] = 0;
            bp[0x88] = (size - 1) | (size - 1) << 10 | 9u << 20, bp[0x94] = kTex >> 5, bp[0x98] = (kTmem >> 9) | 2u << 10;  // C8
            int32_t last = -1;
            for (unsigned f = 0, n = 0; f < frames; ++f) {
                for (unsigned k = 0; k < per_frame; ++k, ++n) {
                    uint8_t* pal = rt::guest_ptr(0x80000000u | kPal);
                    for (uint32_t e = 0; e < 512; e += 2) pal[e] = uint8_t(n >> 8), pal[e + 1] = uint8_t(n);
                    gx::load_tlut(kPal, kTmem, 512);
                    last = gx::texture_for(bp, 0, frame, w, h);
                }
                for (const gx::Texture& x : frame.textures) live[x.id] = x.rgba.size();
                for (int32_t id : frame.released) live.erase(id);
                frame.clear();
                gx::textures_end_frame(frame);
                for (int32_t id : frame.released) live.erase(id);
                frame.clear();
            }
            const int32_t again = gx::texture_for(bp, 0, frame, w, h);
            check(again == last && frame.textures.empty(), "cache: the texture drawn last is still cached");
            return live.size();
        };
        const size_t small = churn(8, 500, 6);
        check(small <= gx::kCacheEntries, "cache: 3000 palettes in 500 frames keep " + std::to_string(small) + " textures");
        live.clear();
        churn(1024, 200, 1);
        size_t kept = 0;
        for (const auto& [id, size] : live) kept += size;
        check(kept <= gx::kCacheBytes, "cache: 200 large textures in 200 frames keep " + std::to_string(kept >> 20) + " MB");
        frame.clear();
    }
    fs::remove_all(root, ec);
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

// billy_render_test --decode-test: vertices through the command decoder (gpu.cpp) and the
// recorder's decoders, without a GPU. Each layout below (Billy Hatcher's own, which have decoders
// compiled for them, and others the general decoder takes: every component and colour format,
// both colours, matrix indices, eight texture coordinates, NBT) draws one primitive of random
// vertices, direct or by 8- and 16-bit indices into arrays with gaps between elements; the frame
// it ends must hold them, in the layout the rules choose (GroundVertex, LitVertex, TinyVertex, SmallVertex
// or Vertex), decoded as worked out here from the hardware's formats. The commands go in pieces
// of random sizes (a command split between two calls waits for the rest), with NOP runs and
// vertex-cache invalidations between them, every third primitive from a display list, and one
// position matrix by an indexed load. Run again with BILLY_CHECK_DECODE=1 (the compiled decoders
// checked against the per-vertex one, byte for byte) and BILLY_FULL_VERTICES=1 (every draw in
// the full layout).
namespace decode {

enum Kind : uint8_t { kPm, kTm, kPos, kNrm, kCol, kUv };
constexpr uint8_t kD = 1, kI8 = 2, kI16 = 3;                       // inline, 8- or 16-bit index
constexpr uint8_t kU8 = 0, kS8 = 1, kU16 = 2, kS16 = 3, kF32 = 4;  // component formats
struct Attr {
    uint8_t kind, how, fmt, n, slot, shift;  // n: position 2 or 3, normal 1 or 3 (NBT), coordinates 1 or 2
};
constexpr Attr PM{kPm, kD, 0, 0, 0, 0};
constexpr Attr TM(uint8_t slot) { return {kTm, kD, 0, 0, slot, 0}; }
constexpr Attr P(uint8_t how, uint8_t fmt, uint8_t n = 3, uint8_t shift = 0) { return {kPos, how, fmt, n, 0, shift}; }
constexpr Attr N(uint8_t how, uint8_t fmt, uint8_t n = 1) { return {kNrm, how, fmt, n, 0, 0}; }
constexpr Attr C(uint8_t slot, uint8_t how, uint8_t fmt) { return {kCol, how, fmt, 0, slot, 0}; }
constexpr Attr U(uint8_t slot, uint8_t how, uint8_t fmt, uint8_t n = 2, uint8_t shift = 0) { return {kUv, how, fmt, n, slot, shift}; }
struct Layout {
    const char* name;
    std::vector<Attr> attrs;
    bool ground = false;  // one of recorder.cpp's kFused that GroundVertex holds
    bool dequant = false, nbt3 = false;
    bool lit = false;  // one of kFused that LitVertex holds (a normal, no matrix index or colour 1)
};

unsigned component_bytes(unsigned fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : 4; }
unsigned color_bytes(unsigned fmt) { return fmt == 0 || fmt == 3 ? 2 : fmt == 1 || fmt == 4 ? 3 : 4; }
unsigned element_bytes(const Attr& a) {
    switch (a.kind) {
        case kPos: case kUv: return component_bytes(a.fmt) * a.n;
        case kNrm: return component_bytes(a.fmt) * 3 * a.n;
        case kCol: return color_bytes(a.fmt);
        default: return 1;
    }
}
unsigned array_of(const Attr& a) { return a.kind == kPos ? 0 : a.kind == kNrm ? 1 : a.kind == kCol ? 2 + a.slot : 4 + a.slot; }

uint32_t be(const uint8_t* p, unsigned n) {
    uint32_t v = 0;
    for (unsigned i = 0; i < n; ++i) v = v << 8 | p[i];
    return v;
}
// A component as the vertex attribute table describes it (bytes scaled only with BYTEDEQUANT).
float component(const uint8_t* p, unsigned fmt, unsigned shift, bool dequant) {
    const float scale = 1.0f / float(1u << shift);
    switch (fmt) {
        case kU8: return dequant ? float(p[0]) * scale : float(p[0]);
        case kS8: return dequant ? float(int8_t(p[0])) * scale : float(int8_t(p[0]));
        case kU16: return float(be(p, 2)) * scale;
        case kS16: return float(int16_t(be(p, 2))) * scale;
        default: return std::bit_cast<float>(be(p, 4));
    }
}
// A normal's: the fraction is the type's (6 bits for s8, 14 for s16; u8 7, u16 15).
float normal_component(const uint8_t* p, unsigned fmt) {
    switch (fmt) {
        case kU8: return float(p[0]) / 128.0f;
        case kS8: return float(int8_t(p[0])) / 64.0f;
        case kU16: return float(be(p, 2)) / 32768.0f;
        case kS16: return float(int16_t(be(p, 2))) / 16384.0f;
        default: return std::bit_cast<float>(be(p, 4));
    }
}
uint8_t expand(unsigned v, unsigned bits) { return uint8_t((v << (8 - bits)) | (v >> (2 * bits - 8))); }
void color(const uint8_t* p, unsigned fmt, uint8_t out[4]) {
    switch (fmt) {
        case 0: { const unsigned v = be(p, 2); out[0] = expand(v >> 11, 5), out[1] = expand((v >> 5) & 63, 6), out[2] = expand(v & 31, 5), out[3] = 255; break; }
        case 1: case 2: out[0] = p[0], out[1] = p[1], out[2] = p[2], out[3] = 255; break;
        case 3: { const unsigned v = be(p, 2); for (int i = 0; i < 4; ++i) out[i] = uint8_t(((v >> (12 - 4 * i)) & 15) * 17); break; }
        case 4: { const unsigned v = be(p, 3); for (int i = 0; i < 4; ++i) out[i] = expand((v >> (18 - 6 * i)) & 63, 6); break; }
        default: std::memcpy(out, p, 4); break;
    }
}

struct Random {
    uint32_t s;
    uint32_t next() { return s = s * 1664525u + 1013904223u, s >> 8; }
};
// Random element bytes: floats small and exact (so a wrong conversion shows), integers anything.
void fill(Random& r, const Attr& a, uint8_t* p) {
    const unsigned n = element_bytes(a);
    if (a.kind != kCol && a.fmt == kF32) {
        for (unsigned i = 0; i < n; i += 4) {
            const uint32_t f = f2u(float(int(r.next() % 4096) - 2048) / 256.0f);
            p[i] = uint8_t(f >> 24), p[i + 1] = uint8_t(f >> 16), p[i + 2] = uint8_t(f >> 8), p[i + 3] = uint8_t(f);
        }
    } else {
        for (unsigned i = 0; i < n; ++i) p[i] = uint8_t(r.next());
    }
}

const std::vector<Layout>& layouts() {
    static const std::vector<Layout> all = {
        // recorder.cpp's kFused, in its order.
        {"ground: indexed f32 position, RGBA8, s16 coordinates", {P(kI16, kF32), C(0, kI16, 5), U(0, kI16, kS16, 2, 10)}, true},
        {"title scenery: 8-bit indices", {P(kI8, kF32), N(kI8, kF32), C(0, kI8, 5), U(0, kI8, kS16, 2, 8)}, false, false, false, true},
        {"16-bit indices, normal", {P(kI16, kF32), N(kI16, kF32), C(0, kI16, 5), U(0, kI16, kS16, 2, 12)}, false, false, false, true},
        {"16-bit indices, 8-bit coordinate index", {P(kI16, kF32), N(kI16, kF32), C(0, kI16, 5), U(0, kI8, kS16, 2, 7)}, false, false, false, true},
        {"16-bit indices, no coordinates", {P(kI16, kF32), N(kI16, kF32), C(0, kI16, 5)}, false, false, false, true},
        {"character: s16 position and normal", {P(kI16, kS16, 3, 9), N(kI16, kS16), U(0, kI16, kS16, 2, 11)}, false, false, false, true},
        {"character, 8-bit coordinate index", {P(kI16, kS16, 3, 6), N(kI16, kS16), U(0, kI8, kS16, 2, 13)}, false, false, false, true},
        {"character, 8-bit position index", {P(kI8, kS16, 3, 4), N(kI8, kS16), U(0, kI16, kS16, 2, 10)}, false, false, false, true},
        {"character, 8-bit indices", {P(kI8, kS16, 3, 12), N(kI8, kS16), U(0, kI8, kS16, 2, 9)}, false, false, false, true},
        {"8-bit indices, f32 normal, coordinates", {P(kI8, kF32), N(kI8, kF32), U(0, kI8, kS16, 2, 6)}, false, false, false, true},
        {"8-bit indices, f32 normal", {P(kI8, kF32), N(kI8, kF32)}, false, false, false, true},
        {"8-bit indices, colour, coordinates", {P(kI8, kF32), C(0, kI8, 5), U(0, kI8, kS16, 2, 10)}, true},
        {"8-bit indices, 16-bit coordinate index", {P(kI8, kF32), N(kI8, kF32), C(0, kI8, 5), U(0, kI16, kS16, 2, 8)}, false, false, false, true},
        {"8-bit indices, colour, no coordinates", {P(kI8, kF32), N(kI8, kF32), C(0, kI8, 5)}, false, false, false, true},
        {"matrix index, inline position and normal", {PM, P(kD, kF32), N(kD, kF32)}},
        {"matrix index, inline position", {PM, P(kD, kF32)}},
        {"16-bit indices, coordinates", {P(kI16, kF32), U(0, kI16, kS16, 2, 10)}, true},
        {"16-bit indices, normal, coordinates", {P(kI16, kF32), N(kI16, kF32), U(0, kI16, kS16, 2, 10)}, false, false, false, true},
        {"2D: inline position, indexed f32 coordinates", {P(kD, kF32), U(0, kI8, kF32)}, true},
        {"2D: inline position and coordinates", {P(kD, kF32), U(0, kD, kF32)}, true},
        {"2D: inline, colour, s16 coordinates", {P(kD, kF32), C(0, kD, 5), U(0, kD, kS16, 2, 8)}, true},
        {"2D: inline, colour, f32 coordinates", {P(kD, kF32), C(0, kD, 5), U(0, kD, kF32)}, true},
        {"2D: inline, colour", {P(kD, kF32), C(0, kD, 5)}, true},
        {"2D: inline, colour, indexed coordinates", {P(kD, kF32), C(0, kD, 5), U(0, kI8, kF32)}, true},
        {"2D: matrix index, colour, indexed coordinates", {PM, P(kD, kF32), C(0, kD, 5), U(0, kI8, kF32)}},
        {"2D: two colours", {P(kD, kF32), C(0, kD, 5), C(1, kD, 5), U(0, kD, kF32)}},
        {"8-bit indices, colour", {P(kI8, kF32), C(0, kI8, 5)}, true},
        {"8-bit indices, normal, 16-bit coordinate index", {P(kI8, kF32), N(kI8, kF32), U(0, kI16, kS16, 2, 7)}, false, false, false, true},
        {"s16 position and normal, no coordinates", {P(kI16, kS16, 3, 10), N(kI16, kS16)}, false, false, false, true},
        {"inline position and normal", {P(kD, kF32), N(kD, kF32)}, false, false, false, true},
        {"2D: inline (x, y), colour, f32 coordinates", {P(kD, kF32, 2), C(0, kD, 5), U(0, kD, kF32)}, true},
        {"2D: matrix index, inline, colour, f32 coordinates", {PM, P(kD, kF32), C(0, kD, 5), U(0, kD, kF32)}},
        // The general decoder's: every format of each attribute.
        {"u8 position (x, y), RGB565, one u8 coordinate", {P(kD, kU8, 2, 3), C(0, kD, 0), U(0, kD, kU8, 1, 2)}},
        {"s8 position, bytes scaled", {P(kI8, kS8, 3, 5), N(kD, kS8), C(0, kI8, 1), U(0, kD, kS8, 2, 3)}, false, true},
        {"u16 position, u16 normal, RGBX8", {P(kI16, kU16, 3, 7), N(kI16, kU16), C(0, kD, 2), U(0, kI16, kU16, 2, 15)}},
        {"u8 normal, RGBA4, s8 coordinates unscaled", {P(kD, kS16, 3, 14), N(kD, kU8), C(0, kI16, 3), U(0, kD, kS8, 2, 4)}},
        {"RGBA6, colour 1 only", {P(kD, kF32), C(1, kD, 4), U(0, kD, kF32, 1)}},
        {"two colours, different formats", {P(kD, kF32), C(0, kI8, 4), C(1, kI16, 3)}},
        {"three coordinates (SmallVertex)", {P(kD, kF32), C(0, kD, 5), U(0, kD, kF32), U(1, kI8, kS16, 2, 9), U(2, kI16, kU16, 1, 3)}},
        {"coordinate 3 alone (SmallVertex)", {P(kD, kF32), U(3, kD, kS16, 2, 10)}},
        {"texture matrix indices", {PM, TM(0), TM(2), TM(7), P(kD, kF32), U(0, kD, kF32), U(1, kD, kF32)}},
        {"eight coordinates (full)", {P(kD, kF32), U(0, kD, kF32), U(1, kD, kS16, 2, 1), U(2, kD, kU8, 2, 0), U(3, kI8, kU16, 2, 2),
                                      U(4, kD, kS16, 2, 3), U(5, kI16, kF32, 1), U(6, kD, kS8, 2, 5), U(7, kD, kS16, 2, 15)}},
        // Colour formats 6 and 7, which GX doesn't define: four bytes each, read as RGBA8, by the command
        // decoder as by the recorder (the decoder took none, and lost its place after the primitive).
        {"colour formats 6 and 7", {P(kD, kF32), C(0, kD, 6), C(1, kD, 7)}},
        // NBT last: tangents sent once are read by later draws (emboss), so from then on every draw is full.
        {"NBT, inline s16", {P(kD, kF32), N(kD, kS16, 3), U(0, kD, kF32)}},
        {"NBT, three indices (the general decoder only)", {P(kI16, kF32), N(kI16, kS8, 3), C(0, kD, 5)}, false, false, true},
    };
    return all;
}

constexpr uint32_t kArrays = 0x00C00000u, kList = 0x00D00000u, kMatrices = 0x00D80000u;
uint8_t* mem(uint32_t physical) { return rt::guest_ptr(0x80000000u | physical); }

// The commands so far, given to the decoder in pieces of 1-40 bytes.
void send_in_pieces(Stream& st, Random& r) {
    size_t at = 0;
    while (at < st.b.size()) {
        const size_t n = std::min<size_t>(st.b.size() - at, 1 + r.next() % 40);
        billy::decode_commands(st.b.data() + at, n);
        at += n;
    }
    Stream::sent += st.b.size();
    st.b.clear();
}
void filler(Stream& st, Random& r) {
    for (uint32_t n = r.next() % 4 == 0 ? r.next() % 20 : 0; n; --n) st.u8(0x00);
    if (r.next() % 4 == 0) st.u8(0x48);
}

}  // namespace decode

// A primitive too short to draw anything (a triangle list of two vertices) after a change of state:
// the new state is recorded for it, and the primitive after it must not join the draw before the
// change, which has the old state.
void degenerate_after_change() {
    Stream st;
    stream_begin(st);
    const auto triangles = [&](uint16_t n, float x) {
        stream_format(st, false);
        st.u8(0x90), st.u16(n);
        for (uint16_t i = 0; i < n; ++i) st.u32(f2u(x + float(i))), st.u32(f2u(float(i % 2))), st.u32(f2u(-0.5f)), st.u32(0xFFFFFFFFu);
    };
    triangles(3, 10);
    st.bp(0xF3, (7u << 16) | (7u << 19) | 0x40);  // the alpha test: another state
    triangles(2, 20);
    triangles(3, 30);
    st.end_frame();
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    const size_t draws = f ? f->draws.size() : 0;
    check(draws == 2 && f->draws[0].state != f->draws[1].state,
          "decode: a primitive after a change of state and one with nothing to draw is a draw of its own, with the new state (" +
              std::to_string(draws) + " draws)");
    if (f) gx::recycle_frame(std::move(f));
}

// BP 0x41's subtract bit blends (dst - src) whether or not its enable bit is set, ahead of the
// logic op; and a copy to the frame buffer scaled down the screen has the hardware's count of
// lines: the first, then one each 256 / scale of the rest.
void subtract_and_scaled_copy() {
    Stream st;
    stream_begin(st);
    st.bp(0x41, (1u << 3) | (1u << 11) | (1u << 1) | (5u << 12));  // colour on, subtract, a logic op (no-op), no enable
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu);
    st.bp(0x41, 1u << 3);
    st.bp(0x4F, 0), st.bp(0x50, 0), st.bp(0x51, 0xFFFFFF);
    st.bp(0x49, 0), st.bp(0x4A, 639u | (447u << 10));
    st.bp(0x4B, kXfb >> 5), st.bp(0x4D, 640 / 16), st.bp(0x4E, 199);
    st.bp(0x52, (1u << 14) | (1u << 11) | (1u << 10));  // to the frame buffer, clearing, scaled
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    const bool one = f && f->draws.size() == 1;
    check(one && f->draws[0].pipeline.blend == 1 && f->draws[0].pipeline.op == 2 && f->draws[0].pipeline.logic == 0,
          "decode: the subtract bit blends dst - src without the blend enable bit, and before the logic op");
    uint32_t lines = 0;
    if (f)
        for (const gx::Copy& c : f->copies)
            if (c.to_xfb) lines = c.dest_height;
    check(lines == 576, "decode: 448 lines copied at a scale of 256 / 199 make 576 in the frame buffer (" + std::to_string(lines) + ")");
    if (f) gx::recycle_frame(std::move(f));
}

// An EFB in RGB565_Z16 (BP 0x43 format 2): its draws' shape says so (gx.frag keeps five, six and
// five bits) and so do its copies (copy.frag widens them again).
void rgb565_efb() {
    Stream st;
    stream_begin(st);
    st.bp(0x43, 2);
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu);
    st.bp(0x49, 0), st.bp(0x4A, 639u | (447u << 10));
    st.bp(0x4B, kXfb >> 5), st.bp(0x4D, 640 / 16), st.bp(0x4E, 256);
    st.bp(0x52, (1u << 14) | (1u << 11));  // to the frame buffer, clearing
    st.bp(0x43, 0);
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    const bool one = f && f->draws.size() == 1;
    check(one && (gx::shape_words(f->draws[0].shape)[gx::kShapeWords - 1] & gx::kOutRgb565) != 0,
          "decode: a draw into an RGB565 EFB has the shape that keeps five, six and five bits");
    bool rgb565 = false, alpha = true;
    if (f)
        for (const gx::Copy& c : f->copies)
            if (c.to_xfb) rgb565 = c.efb_rgb565, alpha = c.efb_alpha;
    check(rgb565 && !alpha, "decode: a copy from an RGB565 EFB says so, and has no alpha");
    if (f) gx::recycle_frame(std::move(f));
}

// Lines and points are drawn as quads (gx::Draw::expand): four full-layout vertices a segment or a
// point, each its end (or the point) with its corner and the other end's position and position
// matrix row in texture coordinates 6 and 7 (gx.vert widens them from there), two triangles each,
// not culled; a format that sends texture coordinate 7 itself keeps Vulkan's own lines.
void lines_as_quads() {
    Stream st;
    stream_begin(st);
    st.bp(0x00, (1u << 4) | (1u << 14));  // culling back faces: not lines' or points'
    st.bp(0x22, 36u | (60u << 8));
    st.cp(0x50, (1u << 9) | (1u << 13)), st.cp(0x60, 0), st.cp(0x70, 1u | (4u << 1) | (5u << 14));
    const auto vertex = [&](float x, float y, float z) { st.u32(f2u(x)), st.u32(f2u(y)), st.u32(f2u(z)), st.u32(0xFFFFFFFFu); };
    st.u8(0xB0), st.u16(3);  // a line strip: two segments
    vertex(10, 20, -0.5f), vertex(110, 20, -0.25f), vertex(110, 220, -0.75f);
    st.u8(0xB8), st.u16(2);  // two points
    vertex(300, 300, -0.5f), vertex(400, 310, -0.5f);
    st.cp(0x60, 1u << 14), st.cp(0x90, (1u << 23) | (4u << 24));  // texture coordinate 7, s and t as floats
    st.u8(0xA8), st.u16(2);  // lines, of a format with texture coordinate 7
    for (int i = 0; i < 2; ++i) vertex(float(10 + 100 * i), 400, -0.5f), st.u32(f2u(0.5f)), st.u32(f2u(0.25f));
    st.bp(0x00, 1u << 4);
    st.end_frame();
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    if (!f || f->draws.size() != 3) {
        check(false, "decode: a line strip, points and lines of texture coordinate 7 make three draws (" + std::to_string(f ? f->draws.size() : 0) + ")");
        if (f) gx::recycle_frame(std::move(f));
        return;
    }
    const gx::Draw &strip = f->draws[0], &points = f->draws[1], &lines = f->draws[2];
    check(strip.expand == gx::kExpandLines && strip.pipeline.topology == 0 && strip.pipeline.small_vertices == gx::kLayoutFull &&
              !strip.direct && strip.index_count == 12 && strip.cull == 0 && strip.line_width == 36,
          "decode: a line strip of three vertices is two quads of triangles, full layout, not culled");
    check(points.expand == gx::kExpandPoints && points.index_count == 12 && points.point_size == 60 && points.cull == 0,
          "decode: two points are two quads");
    check(lines.expand == 0 && lines.pipeline.topology == 1 && lines.direct == 1 && lines.index_count == 2,
          "decode: lines of a format with texture coordinate 7 stay Vulkan's lines");
    // The strip's second segment (110,20 to 110,220): corners 0 and 1 at its first end, 2 and 3 at its last.
    bool corners = strip.index_count == 12;
    const uint32_t base = corners ? f->indices[strip.first_index + 6] : 0;
    for (uint32_t c = 0; corners && c < 4; ++c) {
        const gx::Vertex& v = f->vertices[base + c];
        const float self_y = c & 2 ? 220.0f : 20.0f, other_y = c & 2 ? 20.0f : 220.0f, other_z = c & 2 ? -0.25f : -0.75f;
        corners = v.pos[1] == self_y && v.uv[gx::kExpandUv][0] == 110.0f && v.uv[gx::kExpandUv][1] == other_y &&
                  v.uv[gx::kExpandUv + 1][0] == other_z && v.uv[gx::kExpandUv + 1][1] == float(64 * c) && v.color0[0] == 255;
    }
    const uint32_t* ix = f->indices.data() + strip.first_index + 6;
    corners = corners && ix[1] == base + 1 && ix[2] == base + 2 && ix[3] == base + 2 && ix[4] == base + 1 && ix[5] == base + 3;
    check(corners, "decode: a segment's quad has its ends' copies with their corners and the other end, as two triangles");
    bool point_corners = points.index_count == 12;
    const uint32_t pbase = point_corners ? f->indices[points.first_index + 6] : 0;
    for (uint32_t c = 0; point_corners && c < 4; ++c) {
        const gx::Vertex& v = f->vertices[pbase + c];
        point_corners = v.pos[0] == 400.0f && v.pos[1] == 310.0f && v.uv[gx::kExpandUv][0] == 400.0f && v.uv[gx::kExpandUv + 1][1] == float(64 * c);
    }
    check(point_corners, "decode: a point's quad is four copies of it, one a corner");
    gx::recycle_frame(std::move(f));
}

// The half extents a quad drawn draw hands gx.vert: a width over the viewport's, as halves, at
// least a target pixel's.
void quad_extents() {
    const auto value = [](uint16_t h) {  // (IEEE half to float: normal and subnormal values)
        const int e = (h >> 10) & 31, m = h & 1023;
        return e ? std::ldexp(1.0f + float(m) / 1024.0f, e - 15) : std::ldexp(float(m), -24);
    };
    const uint32_t six = gx::expand_extents(6.0f, 640.0f, 528.0f, 1280.0f, 1056.0f);
    const float x = value(uint16_t(six)), y = value(uint16_t(six >> 16));
    check(std::fabs(x - 6.0f / 640.0f) < 1e-5f && std::fabs(y - 6.0f / 528.0f) < 1e-5f,
          "decode: a 6-pixel line's half extents are its width over the viewport's (" + std::to_string(x) + ", " + std::to_string(y) + ")");
    const uint32_t thin = gx::expand_extents(0.0f, 640.0f, 528.0f, 2560.0f, 2112.0f);
    check(std::fabs(value(uint16_t(thin)) - 1.0f / 2560.0f) < 1e-6f && std::fabs(value(uint16_t(thin >> 16)) - 1.0f / 2112.0f) < 1e-6f,
          "decode: a line of width 0 is a target pixel wide");
    check(gx::expand_extents(6.0f, 0.0f, 528.0f, 0.0f, 1056.0f) == 0, "decode: an empty viewport has no extents");
}

// A texture copy's command can carry gamma bits too; only the copy to the frame buffer applies them.
// An RGB565 EFB with dithering on has the shape that dithers it. A game in RGB8 that copies depth
// (Z24) and then draws in RGBA6 has its picture turned into RGBA6's reading of it; one in RGBA6
// that copies depth and comes back isn't.
void gamma_dither_and_formats() {
    Stream st;
    stream_begin(st);
    st.bp(0x43, 2), st.bp(0x41, (1u << 3) | (1u << 2));  // RGB565, dithered
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu);
    st.bp(0x41, 1u << 3), st.bp(0x43, 0);
    st.bp(0x49, 0), st.bp(0x4A, 63u | (63u << 10)), st.bp(0x4B, kCopyTex >> 5);
    st.bp(0x52, (12u << 3) | (2u << 7));      // an RGBA8 texture copy, with gamma 2.2's bits
    st.bp(0x43, 3), st.bp(0x43, 1);           // RGB8, a depth copy's format, then RGBA6: turned
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu);
    st.bp(0x43, 3), st.bp(0x43, 1);           // RGBA6 again after Z24: as it was
    st.bp(0x43, 0);                           // back to RGB8: turned
    st.bp(0x4F, 0), st.bp(0x50, 0), st.bp(0x51, 0xFFFFFF);
    st.bp(0x49, 0), st.bp(0x4A, 639u | (527u << 10));
    st.bp(0x4B, kXfb >> 5), st.bp(0x4D, 640 / 16), st.bp(0x4E, 256);
    st.bp(0x52, (1u << 14) | (1u << 11) | (2u << 7));  // to the frame buffer, gamma 2.2
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    if (!f) {
        check(false, "decode: a frame of copies and format changes");
        return;
    }
    float texture_gamma = 0, xfb_gamma = 0;
    for (const gx::Copy& c : f->copies) (c.to_xfb ? xfb_gamma : texture_gamma) = c.gamma;
    check(texture_gamma == 1.0f && xfb_gamma == 2.2f, "decode: gamma is the frame buffer copy's alone (texture " + std::to_string(texture_gamma) +
                                                          ", frame buffer " + std::to_string(xfb_gamma) + ")");
    check(!f->draws.empty() && (gx::shape_words(f->draws[0].shape)[gx::kShapeWords - 1] & (gx::kOutRgb565 | gx::kOutDither)) ==
                                   (gx::kOutRgb565 | gx::kOutDither),
          "decode: a dithered RGB565 EFB's draw has the shape that dithers");
    std::vector<uint32_t> turns;
    for (const gx::Packet& p : f->packets)
        if (p.kind == gx::Packet::kConvert) turns.push_back(p.index);
    check(turns.size() == 2 && turns[0] == 0 && turns[1] == 1,
          "decode: RGB8, Z24, RGBA6 turns the picture once, and back to RGB8 once (" + std::to_string(turns.size()) + " turns)");
    gx::recycle_frame(std::move(f));
}

// An RGB565_Z16 EFB keeps sixteen bits of depth: its draws compare and write depth from the shader
// (PipelineKey::depth_out 1, gx.frag narrowing it) and a copy's clear keeps the top sixteen bits; an
// RGB8 EFB's draws keep the GPU's own depth.
void z16_depth() {
    Stream st;
    stream_begin(st);
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu);
    st.bp(0x43, 2);
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu);
    st.bp(0x4F, 0), st.bp(0x50, 0), st.bp(0x51, 0x123456);
    st.bp(0x49, 0), st.bp(0x4A, 639u | (527u << 10));
    st.bp(0x4B, kXfb >> 5), st.bp(0x4D, 640 / 16), st.bp(0x4E, 256);
    st.bp(0x52, (1u << 14) | (1u << 11));  // to the frame buffer, clearing
    st.bp(0x43, 0);
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    const bool two = f && f->draws.size() == 2;
    check(two && f->draws[0].pipeline.depth_out == 0 && f->draws[1].pipeline.depth_out == 1,
          "decode: a Z16 EFB's draw writes its depth from the shader; an RGB8 one's doesn't");
    uint32_t z = 0;
    if (f)
        for (const gx::Copy& c : f->copies) z = c.clear_z;
    check(z == 0x123400u, "decode: a Z16 EFB's clear keeps the top sixteen bits of its depth (" + std::to_string(z) + ")");
    if (f) gx::recycle_frame(std::move(f));
}

// Fog's range adjustment: the centre in EFB pixels (BP 0xE8 less the scissor's offset, BP 0x59) and
// the table's factors over 256, as gx.frag multiplies the eye's depth by them.
void fog_range_terms() {
    Stream st;
    stream_begin(st);
    st.bp(0x59, ((342u + 100u) >> 1) | ((342u >> 1) << 10));
    st.bp(0xE8, (342u + 320u) | (1u << 10));
    st.bp(0xE9, 250u | (240u << 12)), st.bp(0xED, 200u | (180u << 12));
    st.bp(0xF1, 2u << 21);  // linear fog
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu);
    st.bp(0xF1, 0), st.bp(0xE8, 0);
    st.end_frame();
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    if (!f || f->draws.empty()) {
        check(false, "decode: a fogged draw");
        if (f) gx::recycle_frame(std::move(f));
        return;
    }
    const gx::State s = f->states[f->draws[0].state];
    check(s.fog[0][2] == 220.0f && s.fog_range[0][0] == 250.0f / 256.0f && s.fog_range[0][1] == 240.0f / 256.0f &&
              s.fog_range[2][0] == 200.0f / 256.0f && s.fog_range[2][1] == 180.0f / 256.0f,
          "decode: the fog's range centre is in EFB pixels and its factors over 256 (centre " + std::to_string(s.fog[0][2]) + ")");
    check((gx::shape_words(f->draws[0].shape)[gx::kShapeWords - 1] & 0x10u) != 0, "decode: a ranged fog's draw has the shape that adjusts it");
    gx::recycle_frame(std::move(f));
}

// GXPreLoadEntireTexture (BP 0x60-0x63) and a map read from TMEM (TEXIMAGE1 bit 21): an I8 texture
// copied whole to the even bank, an RGBA8 one split between the banks, each decoding as the same
// bytes in memory would.
void tmem_preload() {
    constexpr uint32_t kI8 = 0x00990000u, kRgba = 0x00990100u;
    for (uint32_t i = 0; i < 32; ++i) guest(kI8)[i] = uint8_t(i * 7 + 3);
    for (uint32_t i = 0; i < 64; ++i) guest(kRgba)[i] = uint8_t(i * 13 + 1);
    Stream st;
    stream_begin(st);
    st.bp(0x60, kI8 >> 5), st.bp(0x61, 0x2000u >> 5), st.bp(0x62, 0), st.bp(0x63, 1);
    st.texture(0, 8, 4, 1);
    st.bp(0x8C, (0x2000u >> 5) | (1u << 21));  // preloaded, at TMEM 0x2000
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu, true);
    st.bp(0x60, kRgba >> 5), st.bp(0x61, 0x3000u >> 5), st.bp(0x62, 0x84000u >> 5), st.bp(0x63, 1u | (3u << 15));
    st.texture(0, 4, 4, 6);
    st.bp(0x8C, (0x3000u >> 5) | (1u << 21)), st.bp(0x90, 0x84000u >> 5);
    stream_quad(st, 10, 10, 50, 50, -0.5f, 0xFFFFFFFFu, true);
    st.bp(0x8C, 0), st.bp(0x90, 0);
    st.end_frame();
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    if (!f) {
        check(false, "decode: a frame with preloaded textures");
        return;
    }
    std::vector<uint8_t> i8(8 * 4 * 4), rgba(4 * 4 * 4);
    gx::decode_texture(1, guest(kI8), 8, 4, nullptr, 0, i8.data());
    gx::decode_texture(6, guest(kRgba), 4, 4, nullptr, 0, rgba.data());
    bool got_i8 = false, got_rgba = false;
    for (const gx::Texture& t : f->textures) {
        if (t.width == 8 && t.height == 4 && t.rgba == i8) got_i8 = true;
        if (t.width == 4 && t.height == 4 && t.rgba == rgba) got_rgba = true;
    }
    check(got_i8, "decode: a texture preloaded into TMEM's even bank is drawn from there");
    check(got_rgba, "decode: an RGBA8 texture preloaded across both banks is drawn as its bytes in memory");
    gx::recycle_frame(std::move(f));
}

// GXSetCoPlanar (BP 0x00 bit 19): a decal's state carries the last triangle drawn before it (here a
// quad's second triangle, under the identity), in its own position matrix's object space, with that
// matrix's row plus one; a draw after it is cleared again has none.
void zfreeze_reference() {
    Stream st;
    stream_begin(st);
    stream_quad(st, 10, 20, 50, 60, -0.25f, 0xFFFFFFFFu);
    st.bp(0x00, (1u << 4) | (1u << 19));
    stream_quad(st, 15, 25, 30, 40, -0.75f, 0xFFFFFFFFu);
    st.bp(0x00, 1u << 4);
    stream_quad(st, 15, 25, 30, 40, -0.75f, 0xFFFFFFFFu);
    st.end_frame();
    st.send();
    std::unique_ptr<gx::Frame> f = gx::next_frame(0);
    if (!f || f->draws.size() != 3) {
        check(false, "decode: a surface, a decal on it and a draw after make three draws (" + std::to_string(f ? f->draws.size() : 0) + ")");
        if (f) gx::recycle_frame(std::move(f));
        return;
    }
    const gx::State decal = f->states[f->draws[1].state], after = f->states[f->draws[2].state], before = f->states[f->draws[0].state];
    const float want[3][3] = {{10, 20, -0.25f}, {50, 60, -0.25f}, {10, 60, -0.25f}};
    bool corners = decal.zfreeze[0][3] == 1.0f;
    for (int k = 0; k < 3; ++k)
        for (int j = 0; j < 3; ++j) corners = corners && std::fabs(decal.zfreeze[k][j] - want[k][j]) < 1e-4f;
    check(corners, "decode: a decal's state carries the reference triangle's corners and its matrix row");
    check(before.zfreeze[0][3] == 0.0f && after.zfreeze[0][3] == 0.0f, "decode: draws without zfreeze carry no reference");
    gx::recycle_frame(std::move(f));
}

// Register writes of what is there already (the decoder passes over them): a colour register and a konstant
// share an address, a write under a mask touches only its bits, and the mask is gone after any write.
void repeated_writes() {
    Stream st;
    stream_begin(st);
    const auto draw = [&] { stream_quad(st, 0, 0, 8, 8, -0.5f, 0xFFFFFFFFu); };
    const uint32_t konst = 0x800000u | 0x11u, color = 0x22u;
    st.bp(0xE0, konst), st.bp(0xE0, color), draw();
    st.bp(0xE0, color), st.bp(0xE0, konst + 1), st.bp(0xE0, konst + 1), draw();
    st.bp(0xE0, color + 1), st.bp(0xE0, color + 1), draw();
    st.bp(0xF4, 0x123456u), draw();
    st.bp(0xFE, 0x0000FFu), st.bp(0xF4, 0xABCDEFu), draw();                       // one byte of it
    st.bp(0xFE, 0x0000FFu), st.bp(0xF4, 0x1234EFu), st.bp(0xF4, 0x654321u), draw();  // nothing new, but the mask is used up
    st.bp(0xFE, 0), st.bp(0xF4, 0x111111u), st.bp(0xE0, color + 2), draw();        // none of it (the colour: a draw of its own)
    st.bp(0xFE, 0), st.bp(0xF4, 0x654321u), st.bp(0xF4, 0x222222u), draw();        // nor here, and used up as well
    st.end_frame();
    st.send();
    const auto f = gx::next_frame(0);
    if (!f || f->draws.size() != 8) return check(false, "repeated register writes: eight draws");
    struct Want {
        int32_t color, konst;
        uint32_t z;
    };
    static constexpr Want wants[8] = {{0x22, 0x11, 0}, {0x22, 0x12, 0}, {0x23, 0x12, 0}, {0x23, 0x12, 0x123456}, {0x23, 0x12, 0x1234EF}, {0x23, 0x12, 0x654321},
                                    {0x24, 0x12, 0x654321}, {0x24, 0x12, 0x222222}};
    bool right = true;
    for (size_t i = 0; i < 8; ++i) {
        const gx::State s = f->states[f->draws[i].state];
        right &= s.tev_regs[0][0] == wants[i].color && s.konst[0][0] == wants[i].konst && s.bp[0xF4 / 4][0xF4 % 4] == wants[i].z;
    }
    check(right, "register writes of what is there already change nothing, and masks and shared addresses hold");
}

// What a game leaves behind in the registers when it frees a scene: a texture, a palette, a preload, matrices and
// vertices of addresses outside memory, and vertices with no position. The console's GPU goes on, and so do we: the
// quad after them all is drawn. And the CPU's own reads and writes of the EFB (GXPeekARGB, GXPokeARGB, GXPokeZ).
void stale_pointers() {
    constexpr uint32_t kGone = 0x01FFF000u;  // physical, past MEM1
    Stream st;
    stream_begin(st);
    st.texture(kGone, 64, 64, 1);
    stream_quad(st, 0, 0, 8, 8, -0.5f, 0xFFFFFFFFu, true);
    st.bp(0x64, kGone >> 5), st.bp(0x65, (1u << 10) | 0x200u);                                          // a palette
    st.bp(0x60, kGone >> 5), st.bp(0x61, 0), st.bp(0x62, 0x200), st.bp(0x63, 16u | (1u << 15));         // a preload
    st.cp(0xAC, kGone), st.cp(0xBC, 48), st.u8(0x20), st.u16(1), st.u16((11u << 12) | 0x00u);            // a matrix
    stream_format(st, false);
    st.cp(0x50, (3u << 9) | (1u << 13)), st.cp(0xA0, kGone), st.cp(0xB0, 12);                           // vertices
    st.u8(0x80), st.u16(4);
    for (uint32_t i = 0; i < 4; ++i) st.u16(i), st.u32(0xFFFFFFFFu);
    st.cp(0x50, 1u << 13);                                                                             // no position
    st.u8(0x80), st.u16(4);
    for (int i = 0; i < 4; ++i) st.u32(0xFFFFFFFFu);
    st.bp(0xE0, 0x55u);
    stream_quad(st, 100, 100, 200, 200, -0.5f, 0x12345678u);
    st.end_frame();
    st.send();
    const auto f = gx::next_frame(0);
    check(f && !f->draws.empty() && gx::State(f->states[f->draws.back().state]).tev_regs[0][0] == 0x55, "stale pointers: the draw after them is there");
    const auto unseen = [&] {  // (no texture at all is drawn plain white)
        if (!f || f->draws.empty() || f->draws.front().textures[0] < 0) return false;
        for (const gx::Texture& t : f->textures)
            if (t.id == f->draws.front().textures[0]) return !t.rgba.empty() && std::all_of(t.rgba.begin(), t.rgba.end(), [](uint8_t b) { return b == 0; });
        return false;
    };
    check(unseen(), "a texture that isn't in memory reads as zeros, not white");
    rt::Cpu cpu{};
    unsigned colour = 0;
    for (const billy::MmioRange& m : billy::g_mapped)
        if (m.begin == 0xC8000000u && m.end == 0xC8400000u) {
            ++colour;
            m.write(cpu, 0xC8001004u, 0xFFFFFFFFu, 4);
            check(m.read(cpu, 0xC8001004u, 4) == 0xFF000000u, "a pixel of the EFB reads opaque black");
        } else if (m.begin == 0xC8400000u) {
            m.write(cpu, 0xC8401004u, 0xFFFFFFu, 4);
        }
    check(colour == 1, "the EFB's colour is there to be read and written");
}

int decode_test() {
    using namespace decode;
    const bool force_full = [] { const char* e = std::getenv("BILLY_FULL_VERTICES"); return e && *e && *e != '0'; }();
    billy::init_gpu();
    gx::set_rendering(true);
    repeated_writes();
    stale_pointers();
    Random r{2026};
    float last[3][3] = {{0, 0, 1}};  // the last normal, tangent and binormal sent (before any: +z, the recorder's)
    unsigned index = 0, layouts_seen[gx::kLayouts] = {};
    for (const Layout& l : layouts()) {
        const unsigned vat = index % 8;
        Stream st;
        stream_begin(st);
        // The format.
        uint32_t lo = 0, hi = 0, a = 0, b = 0, c = 0;
        if (l.dequant) a |= 1u << 30;
        if (l.nbt3) a |= 1u << 31;
        unsigned max_uv = 0;
        bool any_uv = false;
        for (const Attr& x : l.attrs) {
            switch (x.kind) {
                case kPm: lo |= 1; break;
                case kTm: lo |= 2u << x.slot; break;
                case kPos: lo |= uint32_t(x.how) << 9, a |= (x.n == 3 ? 1u : 0u) | uint32_t(x.fmt) << 1 | uint32_t(x.shift) << 4; break;
                case kNrm: lo |= uint32_t(x.how) << 11, a |= (x.n == 3 ? 1u << 9 : 0u) | uint32_t(x.fmt) << 10; break;
                case kCol: lo |= uint32_t(x.how) << (13 + 2 * x.slot), a |= (1u | uint32_t(x.fmt) << 1) << (13 + 4 * x.slot); break;
                case kUv: {
                    hi |= uint32_t(x.how) << (2 * x.slot);
                    const uint32_t cnt = x.n == 2 ? 1u : 0u, fmt = x.fmt, sh = x.shift;
                    switch (x.slot) {
                        case 0: a |= cnt << 21 | fmt << 22 | sh << 25; break;
                        case 1: b |= cnt | fmt << 1 | sh << 4; break;
                        case 2: b |= cnt << 9 | fmt << 10 | sh << 13; break;
                        case 3: b |= cnt << 18 | fmt << 19 | sh << 22; break;
                        case 4: b |= cnt << 27 | fmt << 28, c |= sh; break;
                        case 5: c |= cnt << 5 | fmt << 6 | sh << 9; break;
                        case 6: c |= cnt << 14 | fmt << 15 | sh << 18; break;
                        default: c |= cnt << 23 | fmt << 24 | sh << 27; break;
                    }
                    max_uv = std::max<unsigned>(max_uv, x.slot), any_uv = true;
                    break;
                }
            }
        }
        // The default matrix indices: position, then texture 0-7.
        uint8_t defaults[9];
        for (uint8_t& d : defaults) d = uint8_t(r.next() % 64);
        uint32_t m30 = defaults[0], m40 = 0;
        for (int i = 0; i < 4; ++i) m30 |= uint32_t(defaults[1 + i]) << (6 + 6 * i), m40 |= uint32_t(defaults[5 + i]) << (6 * i);
        st.cp(0x30, m30), st.cp(0x40, m40);
        st.cp(0x50, lo), st.cp(0x60, hi), st.cp(0x70 + vat, a), st.cp(0x80 + vat, b), st.cp(0x90 + vat, c);
        filler(st, r);
        // Arrays: elements with a gap after each, at different places for every layout.
        uint32_t base_of[12] = {}, stride_of[12] = {};
        uint32_t next = kArrays + (index % 4) * 0x4000;
        for (const Attr& x : l.attrs) {
            if (x.how == kD || x.kind == kPm || x.kind == kTm) continue;
            const unsigned arr = array_of(x);
            stride_of[arr] = element_bytes(x) + 4 * (1 + r.next() % 3);
            base_of[arr] = next;
            next += stride_of[arr] * 1024 + 64;
            st.cp(0xA0 + arr, base_of[arr] | (index % 2 ? 0x80000000u : 0u));  // (the GPU ignores the top bits)
            st.cp(0xB0 + arr, stride_of[arr]);
        }
        // An indexed position matrix load (array 12) before the first draw.
        uint32_t loaded_from = 0;
        float loaded[12];
        if (index == 0) {
            loaded_from = kMatrices + 48 * 5;
            for (int i = 0; i < 12; ++i) loaded[i] = float(i + 1) * 0.5f, rt::poke32(0x80000000u | (loaded_from + 4 * uint32_t(i)), f2u(loaded[i]));
            st.cp(0xAC, kMatrices), st.cp(0xBC, 48);
            st.u8(0x20), st.u32(5u << 16 | 11u << 12 | 3 * 4);  // element 5, 12 words, to position matrix 1
        }
        // The vertices, and what they decode to.
        constexpr uint32_t kCount = 6;
        std::vector<uint8_t> data;
        std::vector<gx::Vertex> want(kCount);
        for (uint32_t v = 0; v < kCount; ++v) {
            gx::Vertex& w = want[v];
            std::memset(&w, 0, sizeof w);
            uint8_t mtx[9];
            std::memcpy(mtx, defaults, 9);
            uint8_t col[2][4] = {{255, 255, 255, 255}, {255, 255, 255, 255}};
            bool has_col[2] = {}, has_nrm = false, has_nbt = false;
            for (const Attr& x : l.attrs) {
                if (x.kind == kPm || x.kind == kTm) {
                    const uint8_t m = uint8_t(r.next() % 64);
                    data.push_back(m);
                    mtx[x.kind == kPm ? 0 : 1 + x.slot] = m;
                    continue;
                }
                // The element(s): one, or for NBT3 by index three, each read for its own vector.
                const unsigned elems = l.nbt3 && x.kind == kNrm ? 3 : 1, eb = element_bytes(x);
                uint8_t bytes[3][64];
                for (unsigned k = 0; k < elems; ++k) {
                    fill(r, x, bytes[k]);
                    if (x.how == kD) {
                        data.insert(data.end(), bytes[k], bytes[k] + eb);
                    } else {
                        const unsigned arr = array_of(x);
                        const uint32_t i = x.how == kI8 ? 1 + v * 37 + k * 7 : 300 + v * 101 + k * 13;  // (16-bit ones past 255)
                        std::memcpy(mem(base_of[arr] + i * stride_of[arr]), bytes[k], eb);
                        if (x.how == kI8) data.push_back(uint8_t(i));
                        else data.push_back(uint8_t(i >> 8)), data.push_back(uint8_t(i));
                    }
                }
                const unsigned cs = component_bytes(x.fmt);
                switch (x.kind) {
                    case kPos:
                        for (unsigned k = 0; k < x.n; ++k) w.pos[k] = component(bytes[0] + k * cs, x.fmt, x.shift, l.dequant);
                        break;
                    case kNrm: {
                        float* to[3] = {w.normal, w.tangent, w.binormal};
                        for (unsigned k = 0; k < x.n; ++k)
                            for (unsigned j = 0; j < 3; ++j) to[k][j] = normal_component(bytes[elems == 3 ? k : 0] + (3 * k + j) * cs, x.fmt);
                        has_nrm = true, has_nbt = x.n == 3;
                        break;
                    }
                    case kCol: color(bytes[0], x.fmt, col[x.slot]), has_col[x.slot] = true; break;
                    default:
                        for (unsigned k = 0; k < x.n; ++k) w.uv[x.slot][k] = component(bytes[0] + k * cs, x.fmt, x.shift, l.dequant);
                        break;
                }
            }
            if (has_nrm) std::memcpy(last[0], w.normal, 12);
            else std::memcpy(w.normal, last[0], 12);
            if (has_nbt) std::memcpy(last[1], w.tangent, 12), std::memcpy(last[2], w.binormal, 12);
            else std::memcpy(w.tangent, last[1], 12), std::memcpy(w.binormal, last[2], 12);
            if (has_col[0] && !has_col[1]) std::memcpy(col[1], col[0], 4);
            if (has_col[1] && !has_col[0]) std::memcpy(col[0], col[1], 4);
            std::memcpy(w.color0, col[0], 4), std::memcpy(w.color1, col[1], 4);
            w.matrices[0] = mtx[0] | uint32_t(mtx[1]) << 8 | uint32_t(mtx[2]) << 16 | uint32_t(mtx[3]) << 24;
            w.matrices[1] = mtx[4] | uint32_t(mtx[5]) << 8 | uint32_t(mtx[6]) << 16 | uint32_t(mtx[7]) << 24;
            w.matrices[2] = mtx[8];
        }
        // The primitive (triangles), inline or from a display list padded with NOPs to 32 bytes.
        const uint8_t opcode = uint8_t(0x90 | vat);
        if (index % 3 == 2) {
            std::vector<uint8_t> dl = {opcode, 0, uint8_t(kCount)};
            dl.insert(dl.end(), data.begin(), data.end());
            while (dl.size() % 32) dl.push_back(0);
            std::memcpy(mem(kList), dl.data(), dl.size());
            st.call(0x80000000u | kList, uint32_t(dl.size()));
        } else {
            st.u8(opcode), st.u16(kCount);
            st.b.insert(st.b.end(), data.begin(), data.end());
        }
        filler(st, r);
        st.end_frame();
        send_in_pieces(st, r);
        // The frame it ended.
        std::unique_ptr<gx::Frame> f = gx::next_frame(0);
        const std::string name = std::string("decode: ") + l.name;
        if (!f || f->draws.size() != 1) {
            check(false, name + ": a frame of one draw (" + (f ? std::to_string(f->draws.size()) + " draws" : "no frame") + ")");
            if (f) gx::recycle_frame(std::move(f));
            ++index;
            continue;
        }
        const gx::Draw& d = f->draws[0];
        const bool nbt_now = l.attrs.end() != std::find_if(l.attrs.begin(), l.attrs.end(), [](const Attr& x) { return x.kind == kNrm && x.n == 3; });
        bool nbt_before = false;
        for (int k = 1; k < 3; ++k)
            for (int j = 0; j < 3; ++j) nbt_before |= last[k][j] != 0;
        uint8_t layout = !any_uv ? gx::kLayoutTiny : max_uv >= 4 ? gx::kLayoutFull : max_uv >= 2 ? gx::kLayoutSmall : gx::kLayoutTiny;
        if (force_full || nbt_now || nbt_before) layout = gx::kLayoutFull;
        if (layout == gx::kLayoutTiny && l.ground) layout = gx::kLayoutGround;
        if (layout == gx::kLayoutTiny && l.lit) layout = gx::kLayoutLit;
        ++layouts_seen[layout];
        bool same = d.pipeline.small_vertices == layout;
        std::string why = same ? "" : " (layout " + std::to_string(d.pipeline.small_vertices) + ", not " + std::to_string(layout) + ")";
        const auto eq = [](const void* x, const void* y, size_t n) { return std::memcmp(x, y, n) == 0; };
        for (uint32_t v = 0; v < kCount && same; ++v) {
            const gx::Vertex& w = want[v];
            const uint32_t at = d.first_index + v;
            bool ok;
            switch (layout) {
                case gx::kLayoutFull: ok = at < f->vertices.size() && eq(&f->vertices[at], &w, sizeof w); break;
                case gx::kLayoutSmall: {
                    if (!(ok = at < f->small.size())) break;
                    const gx::SmallVertex& s = f->small[at];
                    ok = eq(s.pos, w.pos, 12) && eq(s.normal, w.normal, 12) && eq(s.color0, w.color0, 4) &&
                         eq(s.color1, w.color1, 4) && eq(s.uv, w.uv, sizeof s.uv) && eq(s.matrices, w.matrices, 12);
                    break;
                }
                case gx::kLayoutTiny: {
                    if (!(ok = at < f->tiny.size())) break;
                    const gx::TinyVertex& t = f->tiny[at];
                    ok = eq(t.pos, w.pos, 12) && eq(t.normal, w.normal, 12) && eq(t.color0, w.color0, 4) &&
                         eq(t.color1, w.color1, 4) && eq(t.uv, w.uv, sizeof t.uv) && eq(t.matrices, w.matrices, 12);
                    break;
                }
                case gx::kLayoutLit: {
                    if (!(ok = at < f->lit.size())) break;
                    const gx::LitVertex& g = f->lit[at];
                    static constexpr float kZero2[2] = {};
                    ok = eq(g.pos, w.pos, 12) && eq(g.normal, w.normal, 12) && eq(g.color0, w.color0, 4) && eq(g.uv[0], w.uv[0], 8) &&
                         eq(w.color1, w.color0, 4) && eq(w.uv[1], kZero2, 8) && eq(d.constants.matrices, w.matrices, 12);
                    break;
                }
                default: {
                    if (!(ok = at < f->ground.size())) break;
                    const gx::GroundVertex& g = f->ground[at];
                    static constexpr float kZero2[2] = {};
                    ok = eq(g.pos, w.pos, 12) && eq(g.color0, w.color0, 4) && eq(g.uv[0], w.uv[0], 8) &&
                         eq(w.color1, w.color0, 4) && eq(w.uv[1], kZero2, 8) && eq(d.constants.normal, w.normal, 12) &&
                         eq(d.constants.matrices, w.matrices, 12);
                    break;
                }
            }
            if (!ok) same = false, why = " (vertex " + std::to_string(v) + " differs)";
        }
        check(same, name + why);
        if (loaded_from) {
            bool found = false;
            for (const gx::Load& ld : f->loads) found |= ld.tag == (loaded_from | 1u) && ld.slot == 1 && eq(ld.mv, loaded, sizeof loaded);
            check(found, "decode: an indexed position matrix load (LOAD_INDX_A) is recorded, tagged by its source");
        }
        gx::recycle_frame(std::move(f));
        ++index;
    }
    degenerate_after_change();
    subtract_and_scaled_copy();
    rgb565_efb();
    lines_as_quads();
    quad_extents();
    gamma_dither_and_formats();
    z16_depth();
    fog_range_terms();
    tmem_preload();
    zfreeze_reference();
    check(force_full ? layouts_seen[gx::kLayoutFull] == layouts().size()
                     : layouts_seen[0] && layouts_seen[1] && layouts_seen[2] && layouts_seen[3] && layouts_seen[4],
          "decode: every vertex layout was met (full " + std::to_string(layouts_seen[0]) + ", small " + std::to_string(layouts_seen[1]) +
              ", tiny " + std::to_string(layouts_seen[2]) + ", ground " + std::to_string(layouts_seen[3]) +
              ", lit " + std::to_string(layouts_seen[4]) + ")");
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

// billy_render_test --zwait-dff <file.dff> [loops]: what answering the copies the CPU reads costs
// on a captured frame. Each loop's frame is drawn while another thread, as the game's would,
// waits for every one of them (texture.hpp); the times from the start of drawing to the last
// copy in memory, to the end of the renderer's recording, and to the GPU's end of the frame.
int zwait_dff(host::Gpu& gpu, const char* path, unsigned loops) {
    billy::Renderer renderer(gpu, 1);
    std::vector<double> answer, recorded, finished;
    size_t copies = 0, full = 0, small = 0, tiny = 0;
    billy::replay_dff(path, loops, [&](gx::Frame& f) {
        full = f.vertices.size(), small = f.small.size(), tiny = f.tiny.size();
        std::vector<uint32_t> dests;
        for (const gx::Copy& c : f.copies)
            if (c.to_memory && !c.to_xfb) dests.push_back(c.dest);
        copies = dests.size();
        const uint64_t t0 = gx::now_ns();
        std::atomic<uint64_t> t_answer{0};
        std::thread reader([&] {
            for (uint32_t d : dests) gx::await_cpu_copy(d);
            t_answer.store(gx::now_ns());
        });
        renderer.render(f);
        const uint64_t t1 = gx::now_ns();
        vkDeviceWaitIdle(gpu.device);
        const uint64_t t2 = gx::now_ns();
        reader.join();
        answer.push_back(double(t_answer.load() - t0) / 1e6), recorded.push_back(double(t1 - t0) / 1e6), finished.push_back(double(t2 - t0) / 1e6);
    });
    renderer.finish_copies();
    if (answer.size() > 5) answer.erase(answer.begin(), answer.begin() + 5), recorded.erase(recorded.begin(), recorded.begin() + 5),
        finished.erase(finished.begin(), finished.begin() + 5);  // (the first loops compile pipelines)
    std::printf("%s: %zu copies for the CPU a frame; from the start of drawing: all in memory %.3f ms (median; fastest %.3f), "
                "recording done %.3f ms, the GPU done %.3f ms\n",
                path, copies, median(answer), *std::min_element(answer.begin(), answer.end()), median(recorded), median(finished));
    std::printf("vertices: %zu full (%zu bytes each), %zu small (%zu), %zu tiny (%zu): %zu KB\n", full, sizeof(gx::Vertex), small, sizeof(gx::SmallVertex), tiny,
                sizeof(gx::TinyVertex), (full * sizeof(gx::Vertex) + small * sizeof(gx::SmallVertex) + tiny * sizeof(gx::TinyVertex)) / 1024);
    return 0;
}

// billy_render_test --picture-dff <file.dff> <out.ppm> [loops] [scale] [widening]: the frame's picture as our renderer
// draws it (the last loop's copy to the frame buffer, at the EFB's scale, as it stands), for
// comparing two builds byte for byte.
int picture_dff(host::Gpu& gpu, const char* path, const char* out, unsigned loops, unsigned scale, float widening) {
    Target t(gpu);
    t.renderer.request_scale(scale), t.renderer.request_widening(widening);
    static float shown_wider = 1.0f;  // (the HUD's placing on a widened picture, as in the game: hud.hpp)
    shown_wider = widening;
    billy::hud::set_widening_source([]() -> float { return shown_wider; });
    uint32_t xfb = 0;
    billy::replay_dff(path, loops, [&](gx::Frame& f) {
        f.captured = std::getenv("BILLY_PROBE") != nullptr;  // (BILLY_PROBE follows a pixel through it)
        t.renderer.render(f);
        for (const gx::Copy& c : f.copies)
            if (c.to_xfb) xfb = c.dest;
    });
    const host::Image* x = t.renderer.xfb(xfb);
    if (!x) return std::puts("no picture"), 1;
    const auto px = t.read(x);
    FILE* fp = std::fopen(out, "wb");
    if (!fp) return 1;
    std::fprintf(fp, "P6\n%u %u\n255\n", x->width, x->height);
    for (size_t k = 0; k + 3 < px.size(); k += 4) std::fwrite(&px[k], 1, 3, fp);
    std::fclose(fp);
    return 0;
}

// billy_render_test --pipe [bench]: stores of every size to the write-gather pipe, at any address
// in its block, through the stores lifted code makes (cpu.hpp), reach the CPU's FIFO in memory as
// their bytes in order, bursts crossed or not. With bench, what a word store costs.
int pipe_bytes(bool bench) {
    constexpr uint32_t kFifo = 0x00700000u;
    billy::init_gpu();
    rt::Cpu c = rt::new_cpu();
    const auto reg = [&](uint32_t address, uint32_t value) {
        for (const billy::MmioRange& r : billy::g_mapped)
            if (address >= r.begin && address < r.end) return r.write(c, address, value, 4);
        rt::fatal(nullptr, "render_test: register %08X isn't mapped", address);
    };
    reg(0xCC00300Cu, kFifo), reg(0xCC003010u, kFifo + 0xFFE0u), reg(0xCC003014u, kFifo);  // the CPU's FIFO, not linked to the GPU
    std::vector<uint8_t> want;
    uint32_t seed = 12345;
    const auto next = [&] { return seed = seed * 1664525u + 1013904223u; };
    for (int i = 0; i < 2000 || want.size() % 32 != 0; ++i) {
        const uint32_t r = next(), v = next(), a = 0xCC008000u + ((r >> 8) & 31);
        const unsigned size = i >= 2000 ? 1 : (r >> 16) % 4 == 0 ? 1 : (r >> 16) % 4 == 1 ? 2 : 4;  // (words most, as GX)
        if (size == 1) rt::write8(c, a, v);
        else if (size == 2) rt::write16(c, a, v);
        else rt::write32(c, a, v);
        for (unsigned k = 0; k < size; ++k) want.push_back(uint8_t(v >> (8 * (size - 1 - k))));
    }
    const bool same = std::memcmp(rt::guest_ptr(0x80000000u + kFifo), want.data(), want.size()) == 0;
    check(same, "pipe: " + std::to_string(want.size()) + " bytes of byte, half-word and word stores reach the FIFO in order");
    if (bench) {  // as lifted code stores, and the slow branch called directly
        constexpr uint32_t kStores = 20'000'000;
        for (int round = 0; round < 3; ++round) {
            uint64_t t0 = gx::now_ns();
            for (uint32_t i = 0; i < kStores; ++i) rt::write32(c, 0xCC008000u, i);
            uint64_t t1 = gx::now_ns();
            for (uint32_t i = 0; i < kStores; ++i) rt::write_slow<4>(c, 0xCC008000u, i);
            uint64_t t2 = gx::now_ns();
            std::printf("pipe: a word store %.2f ns as lifted code makes it, %.2f ns by the slow branch (bursts to memory included)\n",
                        double(t1 - t0) / kStores, double(t2 - t1) / kStores);
        }
    }
    return g_failures ? 1 : 0;
}

// billy_render_test --render-dff <file.dff> <out.ppm> [loops]: billy --render-dff without the game (main.cpp's,
// the same steps): the frame replayed through the recorder, drawn, shown a pixel for a pixel and written.
// BILLY_SCALE sets the EFB's scale. For checking that a recorder change leaves the pictures as they were.
int render_dff(const char* path, const char* out, unsigned loops) {
    constexpr uint32_t kReadW = 640, kReadH = 528;
    host::Display::Options o;
    o.title = "billy_render_test";
    o.headless = true;
    o.width = kReadW, o.height = kReadH;
    o.picture.scaling = host::Scaling::integer;
    o.picture.smooth = false;
    host::Display display(o);
    unsigned scale = 1;
    if (const char* e = std::getenv("BILLY_SCALE")) scale = static_cast<unsigned>(std::clamp(std::atoi(e), 1, 8));
    billy::Renderer renderer(display.gpu(), scale, 1, env_msaa());
    renderer.set_true_color(std::getenv("BILLY_TRUE_COLOR") != nullptr);
    if (const char* e = std::getenv("BILLY_LOD_BIAS")) renderer.set_lod_bias(float(std::atof(e)));  // (the setting's, to compare)
    uint32_t shown_w = 0, shown_h = 0;
    billy::replay_dff(path, loops, [&](gx::Frame& f) {
        f.captured = true;
        renderer.render(f);
        for (const auto& c : f.copies)
            if (const host::Image* x = c.to_xfb ? renderer.xfb(c.dest) : nullptr) {
                shown_w = x->width / scale, shown_h = x->height / scale;
                display.present_image(x->image, x->view, x->width, x->height, float(shown_w) / float(shown_h), shown_h);
            }
    });
    if (!shown_w || shown_w > kReadW || shown_h > kReadH) rt::fatal(nullptr, "--render-dff: %s has no picture that fits", path);
    const std::vector<uint8_t> px = display.read_back();
    if (const billy::EfbTraffic e = renderer.efb_traffic(); e.frames)
        std::printf("the EFB's passes, a frame: %.1f, reading %.2f MB and writing %.2f MB of it\n", double(e.passes) / double(e.frames),
                    double(e.read) / double(e.frames) / 1048576.0, double(e.written) / double(e.frames) / 1048576.0);
    FILE* fp = std::fopen(out, "wb");
    if (!fp) rt::fatal(nullptr, "--render-dff: %s can't be written", out);
    std::fprintf(fp, "P6\n%u %u\n255\n", shown_w, shown_h);
    const uint32_t x0 = (kReadW - shown_w) / 2, y0 = (kReadH - shown_h) / 2;
    for (uint32_t y = 0; y < shown_h; ++y)
        for (uint32_t x = 0; x < shown_w; ++x) std::fwrite(&px[(size_t(y0 + y) * kReadW + x0 + x) * 4], 1, 3, fp);
    std::fclose(fp);
    rt::flush_log();
    std::fflush(nullptr);
    std::_Exit(0);  // (as main.cpp: the renderer's threads aren't waited for)
}

// billy_render_test --bench-render-dff <file.dff> [times]: the main thread's cost of drawing the captured
// frame (Renderer::render, its waits for the GPU left out), and of that the writing of vertices, indices and
// states to the GPU's buffers, with the bytes written; and the GPU's own time (timestamps). The frame is
// recorded again for every loop (the recording isn't timed: --bench-dff times that).
int bench_render_dff(const char* path, unsigned times) {
    host::Display::Options o;
    o.title = "billy_render_test";
    o.headless = true;
    o.width = 640, o.height = 528;
    host::Display display(o);
    unsigned scale = 1;
    if (const char* e = std::getenv("BILLY_SCALE")) scale = static_cast<unsigned>(std::clamp(std::atoi(e), 1, 8));
    billy::Renderer renderer(display.gpu(), scale, 1, env_msaa());
    auto& st = gx::recorder_stats();
    std::vector<double> cpu, upload;
    uint64_t bytes = 0, state_bytes = 0, gpu_ns = 0, gpu_timed = 0, frames = 0;
    unsigned loop = 0;
    billy::replay_dff(path, times + 5, [&](gx::Frame& f) {
        const uint64_t w0 = st.gpu_wait_ns.load(), u0 = st.upload_ns.load(), b0 = st.upload_bytes.load(), s0 = st.upload_state_bytes.load();
        const uint64_t g0 = st.gpu_ns.load(), n0 = st.gpu_timed.load();
        const uint64_t t0 = gx::now_ns();
        renderer.render(f);
        const uint64_t t1 = gx::now_ns();
        if (loop++ < 5) return;  // (warming up: pipelines made, buffers grown)
        cpu.push_back(double(t1 - t0 - (st.gpu_wait_ns.load() - w0)) / 1e6);
        upload.push_back(double(st.upload_ns.load() - u0) / 1e6);
        bytes += st.upload_bytes.load() - b0, state_bytes += st.upload_state_bytes.load() - s0;
        gpu_ns += st.gpu_ns.load() - g0, gpu_timed += st.gpu_timed.load() - n0;
        ++frames;
    });
    if (!frames) rt::fatal(nullptr, "--bench-render-dff: %s made no frames", path);
    std::sort(cpu.begin(), cpu.end()), std::sort(upload.begin(), upload.end());
    std::printf("rendering %s, %llu frames: median %.3f ms, fastest %.3f (main thread, waits left out); writing to the GPU "
                "median %.3f ms, %llu KB a frame (states %llu KB); GPU %.3f ms a frame\n",
                path, static_cast<unsigned long long>(frames), cpu[cpu.size() / 2], cpu.front(), upload[upload.size() / 2],
                static_cast<unsigned long long>(bytes / frames / 1024), static_cast<unsigned long long>(state_bytes / frames / 1024),
                gpu_timed ? double(gpu_ns) / 1e6 / double(gpu_timed) : 0.0);
    std::fflush(nullptr);
    if (std::getenv("BILLY_PROFILE")) std::exit(0);  // (the sampler reports at exit)
    std::_Exit(0);  // (as render_dff)
}

// billy_render_test --bench-between-dff <file.dff> [times]: the cost of a picture between frames
// (Renderer::render_between, interp.hpp) on the captured frame: the frame is replayed and held
// three times (the frames, the same, pair), then pictures at phase 0.5 are drawn `times` times, the
// GPU left idle after each. The main thread's time a picture (no waits), and the GPU's own time.
int bench_between_dff(const char* path, unsigned times) {
    host::Display::Options o;
    o.title = "billy_render_test";
    o.headless = true;
    o.width = 640, o.height = 528;
    host::Display display(o);
    unsigned scale = 1;
    if (const char* e = std::getenv("BILLY_SCALE")) scale = static_cast<unsigned>(std::clamp(std::atoi(e), 1, 8));
    billy::Renderer renderer(display.gpu(), scale, 1, env_msaa());
    // (A capture keeps no views or tags, mtxtag.cpp's: one still view is given, and every load a tag
    // of its own under it, so the frames pair load for load, as a stage's still frames would.)
    billy::replay_dff(path, 3, [&](gx::Frame& f) {
        f.views.assign(1, gx::View{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, {}, false});
        for (size_t i = 0; i < f.loads.size(); ++i) f.loads[i].tag = 1, f.loads[i].id = uint32_t(i), f.loads[i].view = 0;
        renderer.render_held(std::make_unique<gx::Frame>(std::move(f)));
    });
    std::vector<double> cpu;
    for (unsigned i = 0; i < times + 5; ++i) {
        const uint64_t t0 = gx::now_ns();
        if (!renderer.render_between(0.5f)) rt::fatal(nullptr, "--bench-between-dff: %s gives no picture between", path);
        const uint64_t t1 = gx::now_ns();
        if (i >= 5) cpu.push_back(double(t1 - t0) / 1e6);
        renderer.finish_copies();  // (the GPU idle before the next: no wait inside the time)
    }
    std::sort(cpu.begin(), cpu.end());
    std::printf("pictures between, %s, %u: median %.3f ms, fastest %.3f (main thread); GPU %.3f ms a picture\n", path,
                times, cpu[cpu.size() / 2], cpu.front(), renderer.between_gpu_ms());
    std::fflush(nullptr);
    if (std::getenv("BILLY_PROFILE")) std::exit(0);  // (the sampler reports at exit)
    std::_Exit(0);  // (as render_dff)
}

// billy_render_test --place-dff <file.dff> [times] [scroll]: Blender::place alone (the main thread's share of a
// picture between frames) on the captured frame, as --between-picture-dff holds it (three frames, the
// camera a little to the right each time, so every matrix is blended): first place() is checked
// against the whole states (Blender::states) byte for byte at several phases, then timed at phases
// a quarter apart, and with pair() before each (a frame's whole cost, at 120 Hz). No GPU. `scroll`:
// the older frame's texture matrices moved to the left, by one of 61 steps by state (the most there
// is to blend: every material's own); `together`: all by the same step, as a matrix the game loads
// once a frame leaves them (the states go on sharing their blocks).
int place_dff(const char* path, unsigned times, bool scroll, bool together = false) {
    std::vector<std::unique_ptr<gx::Frame>> frames;
    float step = 0.0f;
    billy::replay_dff(path, 3, [&](gx::Frame& f) {
        f.views.assign(1, gx::View{{1, 0, 0, step, 0, 1, 0, 0, 0, 0, 1, 0}, {}, false});
        step += 0.25f;
        for (size_t i = 0; i < f.loads.size(); ++i) f.loads[i].tag = 1, f.loads[i].id = uint32_t(i), f.loads[i].view = 0;
        frames.push_back(std::make_unique<gx::Frame>(std::move(f)));
    });
    if (frames.size() < 2) return std::puts("--place-dff: fewer than two frames"), 1;
    gx::Frame& prev = *frames[frames.size() - 2];
    const gx::Frame& cur = *frames.back();
    if (scroll || together) {
        gx::States moved;
        for (size_t i = 0; i < prev.states.size(); ++i) {
            gx::State s = prev.states[i];
            for (unsigned r = 30; r < 60; ++r) s.posmtx[r][3] -= 0.001f * float(together ? 7 : 1 + i % 61);
            moved.push(s);
        }
        prev.states = std::move(moved);
    }
    billy::interp::Blender b;
    if (!b.pair(prev, cur)) return std::puts("--place-dff: the frames don't pair"), 1;
    const size_t n = cur.states.size(), own = cur.states.blocks();
    std::vector<gx::State> whole(n);
    size_t differ = 0, made = 0;
    for (float phase : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f, 1.5f}) {
        b.states(cur, phase, whole.data());
        b.place(cur, phase);
        made += b.made().size();
        for (size_t i = 0; i < n; ++i) {
            const auto* want = reinterpret_cast<const uint8_t*>(&whole[i]);
            const uint32_t* at = b.placed(i);
            for (size_t k = 0; k < gx::States::kBlocks; ++k) {
                const size_t bytes = std::min(gx::States::kBlock, sizeof(gx::State) - k * gx::States::kBlock);
                const uint8_t* got = at[k] < own ? cur.states.block_bytes(at[k]) : b.made()[at[k] - own].bytes;
                differ += std::memcmp(got, want + k * gx::States::kBlock, bytes) != 0;
            }
        }
    }
    const auto& c = b.counts();
    std::printf("place, %s: %zu states, %u loads (%u paired), %u texture matrices, %zu blocks made over 6 phases, %zu differ from the whole states\n",
                path, n, c.loads, c.paired, c.textures, made, differ);
    std::vector<double> ms;
    for (unsigned i = 0; i < times + 20; ++i) {
        const float phase = 0.25f * float(1 + i % 3);
        const uint64_t t0 = gx::now_ns();
        b.place(cur, phase);
        const uint64_t t1 = gx::now_ns();
        if (i >= 20) ms.push_back(double(t1 - t0) / 1e6);
    }
    std::sort(ms.begin(), ms.end());
    std::printf("place, %s, %u: median %.4f ms, fastest %.4f\n", path, times, ms[ms.size() / 2], ms.front());
    ms.clear();
    for (unsigned i = 0; i < times / 4 + 5; ++i) {
        const uint64_t t0 = gx::now_ns();
        b.pair(prev, cur);
        b.place(cur, 0.5f);
        const uint64_t t1 = gx::now_ns();
        if (i >= 5) ms.push_back(double(t1 - t0) / 1e6);
    }
    std::sort(ms.begin(), ms.end());
    std::printf("pair and place, %s, %u: median %.4f ms, fastest %.4f\n", path, times / 4, ms[ms.size() / 2], ms.front());
    std::fflush(nullptr);
    for (auto& f : frames) gx::recycle_frame(std::move(f));
    return differ ? 1 : 0;
}

// billy_render_test --between-picture-dff <file.dff> <out.ppm> [phase] [scale]: a picture between
// frames of the captured frame, as a PPM: the frame replayed and held three times, each under a
// camera a little to the right of the one before (so the picture's matrices are blended, its
// blocks made anew), then the picture at `phase` (0.5) between the last two, then the same again.
int between_picture_dff(const char* path, const char* out, float phase, unsigned scale) {
    host::Display::Options o;
    o.title = "billy_render_test";
    o.headless = true;
    o.width = 640, o.height = 528;
    host::Display display(o);
    billy::Renderer renderer(display.gpu(), scale, 1, env_msaa());
    float step = 0.0f;
    billy::replay_dff(path, 3, [&](gx::Frame& f) {
        f.views.assign(1, gx::View{{1, 0, 0, step, 0, 1, 0, 0, 0, 0, 1, 0}, {}, false});
        step += 0.25f;
        for (size_t i = 0; i < f.loads.size(); ++i) f.loads[i].tag = 1, f.loads[i].id = uint32_t(i), f.loads[i].view = 0;
        renderer.render_held(std::make_unique<gx::Frame>(std::move(f)));
    });
    const host::Image* x = nullptr;
    for (int i = 0; i < 3; ++i) x = renderer.render_between(phase);  // (both slots' and the first again)
    if (!x) return std::puts("no picture between"), 1;
    renderer.finish_copies();
    const auto px = Target::read_image(display.gpu(), x);
    FILE* fp = std::fopen(out, "wb");
    if (!fp) return 1;
    std::fprintf(fp, "P6\n%u %u\n255\n", x->width, x->height);
    for (size_t k = 0; k + 3 < px.size(); k += 4) std::fwrite(&px[k], 1, 3, fp);
    std::fclose(fp);
    rt::flush_log();
    std::fflush(nullptr);
    std::_Exit(0);  // (as render_dff)
}

const rt::FunctionEntry kNoFunctions[] = {{0x80004000u, [](rt::Cpu&) {}}};
const rt::FunctionEntry kWrapped[] = {{0x800308D4u, cursor_original}};  // (mtxtag_check)

}  // namespace

// billyhatcher_render_test --pe: the pixel engine's interrupts are levels until GX acknowledges them, as on the
// console. Two tokens and two draw-dones that arrive before one timer poll raise one token and one
// finish interrupt (the handler reads the later token once), not one each; after the acknowledgement
// the next token raises another, and while it's unacknowledged one more raises none.
int pe_interrupts() {
    billy::init_gpu();
    rt::Cpu c = rt::new_cpu();
    const auto reg = [&](uint32_t address, uint32_t value) {
        for (const billy::MmioRange& r : billy::g_mapped)
            if (address >= r.begin && address < r.end) return r.write(c, address, value, 2);
        rt::fatal(nullptr, "render_test: register %08X isn't mapped", address);
    };
    const auto read = [&](uint32_t address) -> uint32_t {
        for (const billy::MmioRange& r : billy::g_mapped)
            if (address >= r.begin && address < r.end) return r.read(c, address, 2);
        rt::fatal(nullptr, "render_test: register %08X isn't mapped", address);
    };
    constexpr uint32_t kPeCtrl = 0xCC00100Au, kPeToken = 0xCC00100Eu;
    reg(kPeCtrl, 0xF);  // both interrupts on, both acknowledged (as GXInit)
    const auto bp = [](std::vector<uint8_t>& v, uint32_t r, uint32_t value) {
        v.insert(v.end(), {0x61, uint8_t(r), uint8_t(value >> 16), uint8_t(value >> 8), uint8_t(value)});
    };
    std::vector<uint8_t> cmds;
    bp(cmds, 0x48, 0x1111), bp(cmds, 0x48, 0x2222), bp(cmds, 0x45, 2), bp(cmds, 0x45, 2);
    billy::decode_commands(cmds.data(), cmds.size());
    billy::g_time += 1'000'000;  // (past the GPU's latency)
    billy::g_poll_pe();
    check(billy::g_raised == std::vector<uint32_t>{18, 19}, "pe: two tokens and two draw-dones in one poll raise one token and one finish interrupt");
    check(read(kPeToken) == 0x2222 && (read(kPeCtrl) & 0xC) == 0xC, "pe: the token register holds the later token; both are pending");
    reg(kPeCtrl, 0x3 | 4);  // the token handler's acknowledgement
    cmds.clear(), bp(cmds, 0x48, 0x3333), bp(cmds, 0x45, 2);
    billy::decode_commands(cmds.data(), cmds.size());
    billy::g_time += 1'000'000;
    billy::g_poll_pe();
    check(billy::g_raised == std::vector<uint32_t>{18, 19, 18} && read(kPeToken) == 0x3333,
          "pe: after its acknowledgement a token raises again; the unacknowledged finish none");
    reg(kPeCtrl, 0xC);  // both acknowledged, neither enabled
    billy::g_raised.clear();
    billy::decode_commands(cmds.data(), cmds.size());
    billy::g_time += 1'000'000;
    billy::g_poll_pe();
    check(billy::g_raised.empty() && (read(kPeCtrl) & 0xC) == 0xC, "pe: a token and a draw-done with their interrupts off are pending");
    reg(kPeCtrl, 0x3);
    check(billy::g_raised == std::vector<uint32_t>{18, 19}, "pe: enabled while they are pending, both interrupts come");
    reg(kPeCtrl, 0x3);
    check(billy::g_raised.size() == 2, "pe: enabled again, no second ones");
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

// billy_render_test --list-copy: a display list the game clears after sending the call to it, before
// the GPU thread gets there (a list freed at a scene change), is decoded as it was when called. Two
// calls with an XF load between them (the guest's side follows the commands' lengths to find the
// second), each list an indexed load padded with NOPs; both lists are cleared to NOPs before the
// bursts are handed to the GPU thread. Read from memory, neither load would be seen. Before the
// calls the FIFO sets the vertex descriptor through its alias 0x58 (the CP reads 0x50-0x5F as one
// register: positions by 8-bit index, one byte a vertex) and draws a triangle whose indices, 1 2 3,
// aren't commands: sized by the descriptor as it was, the decoder and the scan both read them as such.
int list_copy_test() {
    constexpr uint32_t kFifo = 0x00700000u, kList1 = 0x80300100u, kList2 = 0x80300200u;
    billy::init_gpu();
    rt::Cpu c = rt::new_cpu();
    const auto reg = [&](uint32_t address, uint32_t value, unsigned size) {
        for (const billy::MmioRange& r : billy::g_mapped)
            if (address >= r.begin && address < r.end) return r.write(c, address, value, size);
        rt::fatal(nullptr, "render_test: register %08X isn't mapped", address);
    };
    reg(0xCC00300Cu, kFifo, 4), reg(0xCC003010u, kFifo + 0xFFE0u, 4), reg(0xCC003014u, kFifo, 4);
    reg(0xCC000002u, 0x10, 2);  // the CPU's FIFO linked to the GPU
    const uint8_t list[32] = {0x20, 0x00, 0x00, 0x05, 0x00};  // LOAD_INDX_A: one word into XF 0x500
    std::memcpy(rt::guest_ptr(kList1), list, sizeof list);
    std::memcpy(rt::guest_ptr(kList2), list, sizeof list);
    billy::sync_decoder();
    const billy::Stats before = billy::gpu_stats();
    const auto byte = [&](uint32_t v) { rt::write8(c, 0xCC008000u, v); };
    const auto word = [&](uint32_t v) { rt::write32(c, 0xCC008000u, v); };
    byte(0x08), byte(0x58), word(2u << 9);                      // LOAD_CP_REG 0x58: position by 8-bit index
    byte(0x90), byte(0x00), byte(0x03), byte(1), byte(2), byte(3);  // a triangle in format 0
    byte(0x40), word(kList1 & 0x03FFFFFFu), word(32);
    byte(0x10), word(0x00010510u), word(0), word(0);  // LOAD_XF_REG: two words (0, as XF holds) at 0x510
    byte(0x40), word(kList2 & 0x03FFFFFFu), word(32);
    for (int i = 0; i < 21; ++i) byte(0x00);  // (NOPs to the second burst's end)
    std::memset(rt::guest_ptr(kList1), 0, 32);
    std::memset(rt::guest_ptr(kList2), 0, 32);
    billy::sync_decoder();
    const billy::Stats after = billy::gpu_stats();
    check(after.display_lists - before.display_lists == 2, "list copy: both display lists called are decoded once each");
    check(after.display_lists_copied - before.display_lists_copied == 2, "list copy: both from the copies made as the calls were sent");
    check(after.indexed_loads - before.indexed_loads == 2, "list copy: each as it was when called (its indexed load), not cleared");
    check(after.draws - before.draws == 1 && after.vertices - before.vertices == 3,
          "list copy: the triangle's vertices sized by the descriptor written through its alias 0x58 (" +
              std::to_string(after.vertices - before.vertices) + " vertices)");
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

// A count of times (loops, frames) given to a benchmark or replay: a whole number from 1, or the
// default without one. Before, atoi read "0" (an empty set of times: a median of nothing, a
// division by zero), "-1" (four billion loops) and "ten" (0) as given.
unsigned count_argument(int argc, char** argv, int at, unsigned fallback) {
    if (argc <= at) return fallback;
    const auto n = rt::parse_integer<unsigned>(argv[at]);
    if (!n || *n == 0) {
        std::fprintf(stderr, "render_test %s: \"%s\" isn't a count: give a whole number from 1\n", argv[1], argv[at]);
        std::exit(2);
    }
    return *n;
}

// The device lost (Renderer::lose_device stands in for the driver): thrown to a caller that asked for it, the renderer
// taken down, the frame recorded with its textures dropped, and the same picture from one made after it.
namespace {
void lost_device(host::Gpu& gpu) {
    const auto scene = [](Gx& g) {
        g.setup();
        g.clear();
        for (int i = 0; i < 6; ++i) quad(g, float(i) * 100, 40, float(i) * 100 + 90, 400, -0.5f, uint8_t(40 * i), uint8_t(255 - 40 * i), 90);
    };
    std::vector<uint8_t> beside;
    {
        Target t(gpu);
        Gx g;
        g.scratch = 0x00740000u;  // (its own: Gx's comment)
        scene(g);
        beside = t.finish(g);
        scene(g);
        t.renderer.lose_device();
        const bool before = host::throw_lost(true);
        bool thrown = false;
        try {
            t.finish(g, false);
        } catch (const host::DeviceLost&) {
            thrown = true;
        }
        host::throw_lost(before);
        check(thrown, "a lost device is thrown to a caller that asked for it");
        gx::textures_lost();
        gx::record_copy(g.regs(), 1u << 14);
        while (auto f = gx::next_frame(0)) {
            check(f->textures_age != gx::textures_age(), "a frame with the textures of the renderer before says so");
            gx::frame_dropped(*f), gx::recycle_frame(std::move(f));
        }
    }
    Target t(gpu);
    Gx g;
    scene(g);
    check(t.finish(g, false) == beside, "a renderer made after a lost device draws the same");
}
// As on a GPU without dual-source blending: the EFB's depth has a stencil beside it, for the constant
// alpha's second pass. What reads the depth and what draws with that pass, once more, with the samples
// BILLY_MSAA says (the test of its own that runs it says 4).
int without_dual_source(const host::Gpu& gpu) {
    host::Gpu without = gpu;
    without.dual_src_blend = false;
    Target t(without);
    Gx g;
    g.setup();
    planned_passes(t, g);
    depth_copy(t, g);
    t.finish(g, false);
    Stream st;
    depth_copies(t, st);
    z_on_time(t, st);
    z_peeks(t, st);
    constant_alpha(t, st, "a second pass by stencil");
    copy_depths(t, st);
    pixel_formats(t, st);
    stream_begin(st), st.end_frame(), st.send();
    t.shown();
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    qilin::set_running_build(qilin::pinned_build());  // (the places of GEZE8P, the build these tests are written for: builds.cpp)
    if (argc >= 2 && std::strcmp(argv[1], "--watch-test") == 0) return watch_test();  // (no GPU needed)
    rt::init({kNoFunctions, {}, kWrapped});  // guest memory, for textures
    // (These need no GPU either.)
    if (argc >= 2 && std::strcmp(argv[1], "--decode-test") == 0) return decode_test();
    if (argc >= 2 && std::strcmp(argv[1], "--pe") == 0) return pe_interrupts();
    if (argc >= 2 && std::strcmp(argv[1], "--list-copy") == 0) return list_copy_test();
    if (argc >= 2 && std::strcmp(argv[1], "--pack-test") == 0) return pack_test();
    if (argc >= 2 && std::strcmp(argv[1], "--mtxtag") == 0) return mtxtag_bytes();
    if (argc >= 2 && std::strcmp(argv[1], "--mtxtag-check") == 0) return mtxtag_check();
    if (argc >= 2 && std::strcmp(argv[1], "--bench-draws") == 0) return bench_draws(count_argument(argc, argv, 2, 1080), count_argument(argc, argv, 3, 300));
    if (argc >= 2 && std::strcmp(argv[1], "--pipe") == 0) return pipe_bytes(argc >= 3 && std::strcmp(argv[2], "bench") == 0);
    if (!vulkan_13_device()) {
        std::puts("render_test: no Vulkan 1.3 device here: skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--bench-dff") == 0) {
        gx::set_rendering(true);
        return bench_dff(argv[2], count_argument(argc, argv, 3, 200));
    }
    if (argc >= 3 && std::strcmp(argv[1], "--place-dff") == 0) {
        gx::set_rendering(true);
#if defined(_MSC_VER) && defined(_M_X64)
        if (const char* e = std::getenv("BILLY_PROFILE"); e && *e && *e != '0') {  // (as --bench-dff's)
            static Sampler sampler;
            sampler.start();
            std::atexit([] { sampler.report(); });
        }
#endif
        const int code = place_dff(argv[2], count_argument(argc, argv, 3, 2000), argc >= 5 && std::strcmp(argv[4], "scroll") == 0,
                                   argc >= 5 && std::strcmp(argv[4], "together") == 0);
        if (std::getenv("BILLY_PROFILE")) std::exit(code);
        std::_Exit(code);
    }
    if (argc >= 3 && std::strcmp(argv[1], "--hash-dff") == 0) {
        gx::set_rendering(true);
        return hash_dff(argv[2], count_argument(argc, argv, 3, 3));
    }
    if (argc >= 3 && std::strcmp(argv[1], "--bench-pipe") == 0) {  // gpu.hpp's bench_handover, the GPU thread running
        const unsigned times = count_argument(argc, argv, 3, 200);  // (before the GPU thread starts)
        billy::init_gpu();
        const int code = billy::bench_handover(argv[2], times);
        std::fflush(nullptr);
        std::_Exit(code);  // (the GPU thread is detached and waiting)
    }
    if (argc >= 3 && std::strcmp(argv[1], "--bench-render-dff") == 0) {
#if defined(_MSC_VER) && defined(_M_X64)
        if (const char* e = std::getenv("BILLY_PROFILE"); e && *e && *e != '0') {  // (as --bench-dff's)
            static Sampler sampler;
            sampler.start();
            std::atexit([] { sampler.report(); });
        }
#endif
        return bench_render_dff(argv[2], count_argument(argc, argv, 3, 200));
    }
    if (argc >= 3 && std::strcmp(argv[1], "--bench-between-dff") == 0) {
#if defined(_MSC_VER) && defined(_M_X64)
        if (const char* e = std::getenv("BILLY_PROFILE"); e && *e && *e != '0') {  // (as --bench-dff's)
            static Sampler sampler;
            sampler.start();
            std::atexit([] { sampler.report(); });
        }
#endif
        return bench_between_dff(argv[2], count_argument(argc, argv, 3, 200));
    }
    if (argc >= 4 && std::strcmp(argv[1], "--between-picture-dff") == 0)
        return between_picture_dff(argv[2], argv[3], argc >= 5 ? float(std::atof(argv[4])) : 0.5f,
                                   argc >= 6 ? unsigned(std::clamp(std::atoi(argv[5]), 1, 8)) : 1u);
    if (argc >= 4 && std::strcmp(argv[1], "--render-dff") == 0)
        return render_dff(argv[2], argv[3], count_argument(argc, argv, 4, 1));
    host::Gpu gpu = host::Gpu::create({}, false);
    std::printf("device: %s (logic ops %s, wide lines %s, large points %s)\n", gpu.name.c_str(), gpu.logic_op ? "yes" : "no",
                gpu.wide_lines ? "yes" : "no", gpu.large_points ? "yes" : "no");
    gx::set_rendering(true);
    if (argc >= 2 && std::strcmp(argv[1], "--no-dual-source-test") == 0) {
        const int code = without_dual_source(gpu);
        gpu.destroy();
        return code;
    }
    if (argc >= 2 && std::strcmp(argv[1], "--scaled-copy-test") == 0) {  // (a renderer at 2x of its own, in its own run)
        scaled_copy_filter(gpu);
        gpu.destroy();
        return g_failures ? 1 : 0;
    }
    if (argc >= 2 && std::strcmp(argv[1], "--lost-device") == 0) {
        lost_device(gpu);
        gpu.destroy();
        return g_failures ? 1 : 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "--zwait-dff") == 0) {
        const int code = zwait_dff(gpu, argv[2], count_argument(argc, argv, 3, 50));
        gpu.destroy();
        return code;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--picture-dff") == 0) {
        const int code = picture_dff(gpu, argv[2], argv[3], argc >= 5 ? unsigned(std::atoi(argv[4])) : 1, argc >= 6 ? unsigned(std::atoi(argv[5])) : 1,
                                     argc >= 7 ? float(std::atof(argv[6])) : 1.0f);
        gpu.destroy();
        return code;
    }
    if (argc >= 2 && std::strcmp(argv[1], "--bench") == 0) {
        const int code = bench(gpu, count_argument(argc, argv, 2, 1), count_argument(argc, argv, 3, 200),
                               argc >= 5 ? unsigned(std::atoi(argv[4])) : 5, argc >= 6 ? unsigned(std::atoi(argv[5])) : 0);
        gpu.destroy();
        return code;
    }
    {
        Target t(gpu);
        Gx g;
        g.setup();
        sanity(t, g);
        scale_change(t, g);
        multisampling(t, g);
        presented_phases();
        copy_filter(t, g);
        if (gpu.logic_op) logic_ops(t, g, false, "the GPU's");
        lines_and_points(t, g, "the GPU's");
        clear_after_lines(t, g);
        planned_passes(t, g);
        strips_and_lists(t, g);
        kept_runs(t, g);  // (before any vertex has a tangent: the ones after it carry it on, and none is kept)
        g.setup();
        frames_alone(t, g);
        g.setup();
        z_textures(t, g);
        depth_copy(t, g);
        copy_memory_rewritten(t, g);
        rg8_gb8(t, g);
        range_fog(t, g);
        indirect(t, g);
        t.finish(g, false);  // everything this renderer's textures are in, drawn by it
        Stream st;
        joined_primitives(t, st);
        clear_by_z_texture(t, st);
        depth_copies(t, st);
        z_on_time(t, st);
        empty_cpu_copy(t, st);
        z_peeks(t, st);
        cpu_frame_buffer(t, st);
        if (gpu.dual_src_blend) constant_alpha(t, st, "dual-source blending");
        split_screen(t, st);
        wild_viewports(t, st);
        indexed_matrices(t, st);
        xf_matrix_indices(t, st);
        lod_bias(t, st);
        z_before_alpha_test(t, st);
        address_bits(t, st);
        between_frames(t, st);
        replay_changes(t, st, gpu.max_anisotropy >= 2.0f);
        between_four_views(t, st);
        between_copies_and_screen(t, st);
        between_textures(t, st);
        between_blocks(st);
        between_skipped(st);
        between_real_copy(t, st);
        widened(t, st);
        marks_follow(t, st);
        clip_off(t, st, gpu.depth_clamp);
        recorded_places(st);
        konst_and_swap(t, st);
        lighting(t, st);
        tev_sums(t, st);
        tev_compares(t, st);
        stage_counts(t, st);
        texture_coordinates(t, st);
        indirect_cases(t, st);
        fog_curves(t, st);
        ztexture_cases(t, st);
        last_ztexture(t, st);
        pixel_output(t, st);
        fog_then_dither(t, st);
        copy_formats(t, st);
        copies_as_textures(t, st);
        copy_intensity(t, st);
        copy_half_scale(t, st);
        copy_depths(t, st);
        copy_filters(t, st);
        copy_gamma(t, st);
        copy_true_color(t, st);
        pixel_formats(t, st);
        rgb565_drawn(t, st);
        depth_ranges(t, st);
        pixel_centre(t, st);
        clip_rounding(t, st);
        frozen_decals(t, st);
        half_aspect(t, st);
        coordinates_across(t, st, gpu.large_points && gpu.max_point_size >= 16.0f);
        cover_counts(t, g);
        steep_cutout(t, g);
        early_edge(t, g);
        constant_alpha_ways(t, g, true, "as the device blends");
        nothing_drawn(t, g);
        motion_pass(gpu);
        stream_begin(st), st.end_frame(), st.send();
        t.shown();
    }
    lost_device(gpu);
    {
        // As on a GPU without the optional features (Apple's, through MoltenVK).
        host::Gpu without = gpu;
        without.logic_op = without.wide_lines = without.large_points = false;
        without.max_line_width = without.max_point_size = 1.0f;
        Target t(without);
        Gx g;
        g.scratch = 0x00700000u;
        g.setup();
        logic_ops(t, g, true, "approximated");
        lines_and_points(t, g, "without wide lines and large points");
        t.finish(g, false);
    }
    {
        // As on a GPU without dual-source blending (a Pi 4's).
        host::Gpu without = gpu;
        without.dual_src_blend = false;
        Target t(without);
        Stream st;
        constant_alpha(t, st, "a second pass by stencil", 0x00C00000u);
        stream_begin(st), st.end_frame(), st.send();
        t.shown();
    }
    {
        // As on a GPU whose images are 4096 pixels each way at most (a Pi 4's): 8x (528 x 8 = 4224
        // lines) can't be made, so the renderer takes the largest that fits (7x is 3696 lines but
        // 4480 across; 6x is 3840 by 3168).
        host::Gpu small = gpu;
        small.properties.limits.maxImageDimension2D = small.properties.limits.maxFramebufferWidth =
            small.properties.limits.maxFramebufferHeight = 4096;
        billy::Renderer renderer(small, 8, 1);
        check(renderer.scale() == 6 && renderer.requested_scale() == 8, "an 8x EFB past the GPU's 4096 pixels is made at 6x");
    }
    gpu.destroy();
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
