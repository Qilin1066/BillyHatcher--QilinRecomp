// The renderer end to end, without the game: GX register writes as a game
// makes them go through the real recorder (billy/src/recorder.cpp) and
// renderer (renderer.cpp) on a Vulkan device, and the frame copied to the
// external frame buffer is read back and checked pixel by pixel.
//
// Covers what the game's boot screens don't reach: logic ops (with the GPU's
// own and with the blending approximation), line widths and point sizes (and
// their one-pixel fallbacks), Z textures (late and early Z), EFB copies of
// depth, and the RG8/GB8 copy formats. Exit 77 (skipped) without a Vulkan 1.3
// device.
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
#include "os.hpp"
#include "recorder.hpp"
#include "renderer.hpp"
#include "texture.hpp"
#include "video.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/image.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/rt/options.hpp"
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
    // GX_ITF_5: the offset is a component's low 5 bits (0x21: 1), the bump alpha the 3 above; 0.5 * 1 * 2^4 = 8 texels.
    const int five = run(0x21, kMtx0 | (1u << 2), 512, 21, false);
    check(five == 0x80, "indirect: the 5-bit format offsets by the low 5 bits (" + std::to_string(five) + ", want 128)");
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
        // The approximation is exact for these (Dolphin's list), and for xor, and and or on 0/255.
        const bool exact = op == 0 || op == 3 || op == 5 || op == 10 || op == 12 || op == 15 || op == 1 || op == 6 || op == 7;
        if (exact_only && !exact) continue;
        quad(g, 0, 0, 640, 528, -0.5f, 255, 0, 255);
        g.BP(0x41, (1u << 1) | (1u << 3) | (op << 12));  // logic op on, colour updates
        quad(g, 0, 0, 640, 528, -0.5f, 255, 255, 0);
        g.BP(0x41, 1u << 3);
        const auto px = t.finish(g);
        const uint8_t* p = at(px, 320, 264);
        const int r = logic(op, 255, 255), gg = logic(op, 255, 0), b = logic(op, 0, 255);
        check(near(p, r, gg, b), std::string("logic op ") + names[op] + " (" + how + "): " + rgb(p));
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
    check(std::abs(mover.x - 211.2) < 1.0 && mover.n > 800, "half way, a moving object is half way: x " + num(mover.x) + " (211.2)");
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
    const auto wrapped = t.between(0.5f);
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
        int line = 0;
        for (unsigned c = 495 * xs; c < 506 * xs; ++c) line += px[(size_t(100 * ys) * w + c) * 4 + 1] > 128;
        check(line == int(ys), std::string(k.name) + ": a one-pixel line is " + std::to_string(line) + " columns wide (" + std::to_string(ys) + ")");
        // The copy's edge was at column 101, 37 texels into it: red up to 336, blue from 337, in every column of each.
        // Multisampled, the last column before the edge may hold up to half blue: GX's pixel centre
        // (7/12 of a pixel: recorder.cpp's pixel_center) moves the edge a twelfth of a console pixel
        // left, past a sample or two of that column where the columns are a half or a third as wide.
        const auto edge_mix = [&](const uint8_t* p) { return p[1] <= 8 && std::abs(p[0] + p[2] - 255) <= 8 && p[2] <= 136; };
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
    std::thread watcher([&] {
        while (!done.load()) check_all(), ++rounds;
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

int decode_test() {
    using namespace decode;
    const bool force_full = [] { const char* e = std::getenv("BILLY_FULL_VERTICES"); return e && *e && *e != '0'; }();
    billy::init_gpu();
    gx::set_rendering(true);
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
    FILE* fp = std::fopen(out, "wb");
    if (!fp) rt::fatal(nullptr, "--render-dff: %s can't be written", out);
    std::fprintf(fp, "P6\n%u %u\n255\n", shown_w, shown_h);
    const uint32_t x0 = (kReadW - shown_w) / 2, y0 = (kReadH - shown_h) / 2;
    for (uint32_t y = 0; y < shown_h; ++y)
        for (uint32_t x = 0; x < shown_w; ++x) std::fwrite(&px[(size_t(y0 + y) * kReadW + x0 + x) * 4], 1, 3, fp);
    std::fclose(fp);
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
    if (argc >= 2 && std::strcmp(argv[1], "--scaled-copy-test") == 0) {  // (a renderer at 2x of its own, in its own run)
        scaled_copy_filter(gpu);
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
        strips_and_lists(t, g);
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
        stream_begin(st), st.end_frame(), st.send();
        t.shown();
    }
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
