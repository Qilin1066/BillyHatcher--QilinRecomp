// The renderer (renderer.hpp).
//
// The EFB is an RGBA8 colour image and a depth image at `scale` times the
// console's 640x528; both stay in the GENERAL layout, drawn to with dynamic
// rendering and read by EFB copies. Draws use one pipeline layout and the GX
// shaders (billy/shaders/), with the frame's states in a storage buffer;
// a pipeline is made for each blend and topology combination the game uses
// (the rest is dynamic state). EFB copies become textures (sampled later by
// the id the recorder gave them) or external frame buffers, kept by address
// for VI to show.
//
// With multisampling (set_msaa) the draws go into a multisampled twin of each (efb_ms,
// efb_depth_ms), which keeps its samples from one EFB pass to the next; a pass that something
// reads the EFB after (a copy, a conversion, the depth kept for the CPU) resolves into the two
// above at its end, in the pass (a tiled GPU writes the resolved pixels from its tile memory):
// colour averaged, depth from sample 0. Every reader reads those as without.
//
// Copies end the EFB's rendering, several times a frame, and a pass that loads and stores the
// whole of both images each time costs a phone's GPU (which draws in its own small memory) more
// than the draws. The EFB's passes are therefore planned (begin_planned): one begins only when
// something is drawn, covers only that, starts from the clear the last copy asked for instead of
// loading, and leaves unwritten what the next copy clears unread. With multisampling it resolves
// only what it covers, joined with what the next copy reads that isn't resolved yet (`stale`). (From
// Mario Kart: Double Dash QilinRecomp's renderer.)
//
// Three frames are in flight at most (BILLY_GPU_SLOTS=2 for two): each has its own command
// buffer, fence, buffers and descriptor pool, and frees what the guest released once its fence
// says the GPU is done with it. With two, a GPU that took longer than usual over one frame (a
// busy GPU: other programs, a high internal resolution) had the main thread wait for it before
// it could record the next, the GPU thread wait for the main thread, and the game for the GPU
// thread; at 60 frames a second with the GPU keeping up the third is never filled, so it adds
// no latency. (From Punch-Out!! Wii QilinRecomp's renderer.)
//
// Runtime code: no std::format (macOS 10.15).
#include "renderer.hpp"
#include "qilin/host/cache_file.hpp"
#include "qilin/host/phone_cores.hpp"
#include "interp.hpp"
#include "kept_geometry.hpp"
#include "recorder.hpp"
#include "priority.hpp"
#include "texture.hpp"
#include "fsr3/fsr3_fg.hpp"
#include "fsr3/fsr3_inputs.hpp"
#include "fsr3/fsr3_upscale.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string_view>
#include <span>
#include <new>
#include <optional>
#include <set>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "qilin/host/paths.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/system.hpp"
#include "qilin/rt/thread.hpp"
#include "shaders.inc"
#include "pipeline_seed.inc"  // kPipelineSeed: pipelines.keys as this build's runs left it

namespace billy {
namespace host = qilin::host;
namespace rt = qilin::rt;
using host::Buffer;
using host::check;
using host::Image;

namespace {

constexpr uint32_t kEfbWidth = 640, kEfbHeight = 528;
constexpr VkFormat kColor = VK_FORMAT_R8G8B8A8_UNORM;

// What a ground draw's vertices have besides their gx::GroundVertex (gx::Draw::Constants; a lit draw's
// the same, but for the normal, which its gx::LitVertex has), and zeros
// for the attributes none of them has: binding 1, one an instance.
struct GroundConstants {
    float normal[3];
    uint32_t matrices[3];
    float zeros[3];
};

struct Push {
    uint32_t blocks[gx::States::kBlocks];  // where the draw's state's blocks are in the states' buffer (state.glsl)
    uint32_t state;                        // the draw's state: its row of a picture's table
    uint32_t has, flags;
    float scale;
    float point_size;
    float scale_x;
    uint32_t table;  // the vector saying whether a picture's table follows, in the states' buffer
};
static_assert(gx::States::kBlocks == 20 && offsetof(Push, state) == 80, "state.glsl's Push: the blocks as five vectors");
// FSR 3's motion (fsr3_object_motion.vert, .frag): a draw's push constants, then the viewport's half size.
struct MotionPush {
    Push p;
    uint32_t unused;
    float half[2];
};
static_assert(offsetof(MotionPush, half) == 112 && sizeof(MotionPush) <= 128, "fsr3_object_motion.frag's half_size");
// A state's row of a picture's table (state.glsl): its blocks, as Blender::placed has them.
constexpr size_t kTableRow = gx::States::kBlocks * 4;

// GX's logic ops as blending, for GPUs without logic ops. On single bits each op is a polynomial in
// the source s and the destination d (and is s d; xor is s (1 - d) + d (1 - s)), and blending makes
// s times one factor plus d times another. So each op's factors are its polynomial's, for alpha as for
// colour; where it needs another source than s, the shader puts it out (help: 1 zero, 2 one, 3 the
// inverse of s). `subtract` is Vulkan's reverse subtract, which none of them needs.
//
// Exact for clear, copy, no-op, invert, copy-inverted and set. The others are exact where a channel
// is all zeros or all ones, and between those in between, but for or-reverse and nand: with d = 0
// both are one whatever s is, so that s would have to be put out as a one and be lost where d = 1.
// They are drawn as the copy that is right in three of the four cases.
struct LogicBlend {
    bool blend, subtract;
    VkBlendFactor src, dst;
    uint32_t help;
};
constexpr LogicBlend kLogicBlend[16] = {
    {false, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, 1},                                        // clear: 0
    {true, false, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ZERO, 0},                                   // and: s d
    {true, false, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_ZERO, 0},                         // and reverse: s (1 - d)
    {false, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, 0},                                        // copy: s
    {true, false, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, 0},                         // and inverted: d (1 - s)
    {true, false, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, 0},                                         // no-op: d
    {true, false, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, 0},          // xor: s (1 - d) + d (1 - s)
    {true, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, 0},                          // or: s + d (1 - s)
    {true, false, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_ZERO, 3},                         // nor: s' (1 - d), s' = 1 - s
    {true, false, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, 3},          // equivalent: s' xor d
    {true, false, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_ZERO, 2},                         // invert: 1 - d
    {false, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, 0},                                        // or reverse: as copy (wrong for s = d = 0)
    {false, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, 3},                                        // copy inverted: s'
    {true, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, 3},                          // or inverted: s' + d (1 - s')
    {false, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, 3},                                        // nand: as copy inverted (wrong for s = 1, d = 0)
    {false, false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, 2},                                        // set: 1
};

// Once per run: something drawn differently from the console on this GPU.
void approximated(bool& said, const char* what) {
    if (said) return;
    said = true;
    rt::log("render: %s", what);
}
struct FullscreenPush {
    float src[4];
    float color[4];
    float depth;
    uint32_t format, flags;
    float gamma;
    uint32_t filter[3];   // copies: the copy filter's weights for the line above, the line, the line below
    float clamp_top, clamp_bottom;  // copies: the lines the filter may read, in the EFB's 0..1
    float line;           // copies: one line of the console's EFB, in the EFB's 0..1
};

// An image no longer in use, kept to be used again rather than destroyed:
// creating and destroying images every frame (EFB copies, textures that
// change) costs more than drawing them.
struct Spare {
    Image image;
    VkImageUsageFlags usage = 0;
    uint64_t since = 0;  // the frame it became spare
    int8_t lod_shift = 0;  // a texture pack's replacement: its draws' LOD range moves by this (gx::Texture::lod_shift)
};
constexpr VkImageUsageFlags kUploaded = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kCopied = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;  // read back by BILLY_PROBE
constexpr VkImageUsageFlags kEfbUsage =
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kXfb = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;  // sampled: the window draws it through a look
constexpr uint64_t kSpareFrames = 120;  // spares unused for two seconds are destroyed
constexpr size_t kMaxSpares = 64;
constexpr unsigned kMaxSlots = 3;  // frames in flight at most (slot_count: 3, or BILLY_GPU_SLOTS's 2)
unsigned slot_count() {
    static const unsigned n = [] {
        const char* e = std::getenv("BILLY_GPU_SLOTS");
        return e && std::atoi(e) == 2 ? 2u : kMaxSlots;
    }();
    return n;
}

// Where one of a slot's frame buffers is (Impl::ensure): in the GPU's mapped memory once a frame
// needed a big one, and how many frames since have needed little of it.
struct Placement {
    bool on_gpu = false;
    uint32_t small_frames = 0;
};

struct Slot {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    Buffer vertices, indices, states, staging;
    std::vector<Buffer> old_buffers;  // kept geometry's this frame outgrew, which frames before it may still read: gone once its fence has passed
    std::vector<Buffer> ahead_staging;  // make_ahead's, whose texels its frame's commands copy
    // FSR 3: the frame's blocks, then those of last frame's matrices and their table (the scene's motion).
    Buffer before;
    Placement vertices_place, indices_place, states_place, constants_place;
    // Each run of states' DrawConstants (gx.hpp), and which of them each state's are (kept for a
    // held frame's pictures between: blending changes none of them).
    Buffer constants;
    std::vector<uint32_t> constants_of;
    std::vector<uint32_t> constants_from;  // each of the constants' state (make_constants; write_buffers writes them)
    // Copies the CPU reads (gx::Copy::to_memory): four bytes a pixel in
    // `readback`, the work up to them submitted at once (submit_cpu_copies), and written to
    // guest memory when the GPU has passed them (texture.hpp).
    struct Readback {
        VkDeviceSize at;
        uint32_t dest, width, height;
    };
    Buffer readback;
    std::vector<Readback> readbacks;
    size_t readbacks_handed = 0;                // those of `readbacks` submitted
    std::vector<VkCommandBuffer> parts;         // a frame's command buffers after `cmd`, where it was split
    unsigned parts_used = 0;
    int z_buffer = -1;     // the depth for the CPU this frame keeps (Impl::z_buffers), or -1
    // A held frame's: bytes kept in `states` after its own blocks for the blocks a picture between
    // makes; then (every frame's) where the vector before a picture's table is (state.glsl).
    size_t between_room = 0, table_at = 0;
    // A held frame's drawing, recorded once into secondary command buffers that its pictures
    // between run too (Impl::render, draw_picture): a segment from the start, from each copy (it
    // begins with what that clears) and from where the depth is kept for the CPU, to the next.
    struct Segment {
        VkCommandBuffer cmd;
        int32_t xfb_copy;  // the copy to a frame buffer just before it (in Frame::copies), or -1
    };
    std::vector<Segment> segments;
    std::vector<VkCommandBuffer> secondaries;  // (made as needed, used again)
    size_t secondaries_used = 0;
    bool recorded = false;  // the frame was drawn as segments
    uint64_t z_frame = 0;  // ... and its frame (Impl::frames)
    bool z16 = false;      // ... of an EFB with sixteen bits of depth (gx::Frame::z16)
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    std::vector<Spare> garbage;  // images this frame stopped using: spare once its fence has passed
};

// Two objects' bytes the same, compared eight at a time inline (MSVC calls memcmp for these sizes:
// the drawing loop compares a few for every draw).
template <class T>
bool same_bytes(const T& a, const T& b) {
    static_assert(sizeof(T) >= 8 && std::is_trivially_copyable_v<T>);
    const auto* x = reinterpret_cast<const unsigned char*>(&a);
    const auto* y = reinterpret_cast<const unsigned char*>(&b);
    const auto word = [](const unsigned char* p) {
        uint64_t w;
        std::memcpy(&w, p, 8);
        return w;
    };
    uint64_t d = 0;
    size_t i = 0;
    for (; i + 8 <= sizeof(T); i += 8) d |= word(x + i) ^ word(y + i);
    if (i < sizeof(T)) d |= word(x + sizeof(T) - 8) ^ word(y + sizeof(T) - 8);  // (the last eight, overlapping)
    return d == 0;
}

struct SamplerKey {
    gx::Sampler s;
    bool operator<(const SamplerKey& o) const { return std::memcmp(&s, &o.s, sizeof s) < 0; }
};
// GX's three kinds of primitive as Vulkan lists (a pipeline's class).
constexpr VkPrimitiveTopology kTopologyLists[3] = {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                   VK_PRIMITIVE_TOPOLOGY_POINT_LIST};

// A draw's eight (view, sampler) pairs: its texture descriptor set's key.
struct TextureSetKey {
    std::array<uint64_t, 16> v;
    bool operator==(const TextureSetKey&) const = default;
};
struct TextureSetHash {
    size_t operator()(const TextureSetKey& k) const {
        uint64_t h = 1469598103934665603ull;  // FNV-1a over the words
        for (uint64_t w : k.v) h = (h ^ w) * 1099511628211ull;
        return size_t(h ^ (h >> 32));
    }
};
// A pipeline's key: the game's (pipelines.keys keeps these) and the samples a pixel it draws with
// (Renderer::set_msaa; the device's choice, not the game's, so not in the file).
struct PipelineKey {
    gx::PipelineKey k;
    uint32_t samples = 1;
    bool operator<(const PipelineKey& o) const {
        const int c = std::memcmp(&k, &o.k, sizeof k);
        return c != 0 ? c < 0 : samples < o.samples;
    }
};

// A pixel shader's SPIR-V with early fragment tests declared: the depth test
// and write come before the shader, and its discard then only keeps the
// colour from being written. (One more execution mode beside the entry
// point's own, rather than a second copy of every module in shaders.inc.)
std::vector<uint32_t> with_early_tests(const uint32_t* code, size_t bytes) {
    std::vector<uint32_t> out(code, code + bytes / 4);
    for (size_t i = 5; i < out.size();) {
        const uint32_t op = out[i] & 0xFFFFu, words = out[i] >> 16;
        if (words == 0) break;
        if (op == 16) {  // OpExecutionMode: entry point, mode
            const uint32_t early[3] = {(3u << 16) | 16u, out[i + 1], 9u};  // EarlyFragmentTests
            out.insert(out.begin() + long(i), early, early + 3);
            return out;
        }
        i += words;
    }
    rt::fatal(nullptr, "render: a pixel shader with no execution mode to put early tests beside");
}

// gx.frag's inputs (the colours and texture coordinates: every Input variable with a Location and
// not Flat) interpolated at the centroid, for multisampled draws: a pixel whose centre is outside
// the triangle but some of whose samples are inside is shaded from inside it, not from values
// carried past the edge (which, where a mesh's texture coordinates or colours jump at an edge,
// left dots of the wrong colour along it). One Centroid decoration a variable, beside its
// Location, rather than a second copy of every module in shaders.inc.
std::vector<uint32_t> with_centroid(std::vector<uint32_t> spv) {
    std::set<uint32_t> inputs, located, skip;
    size_t first_decorate = 0;
    for (size_t i = 5; i < spv.size() && (spv[i] >> 16);) {
        const uint32_t op = spv[i] & 0xFFFFu, words = spv[i] >> 16;
        if (op == 59 && i + 3 < spv.size() && spv[i + 3] == 1) inputs.insert(spv[i + 2]);  // OpVariable, Input
        if (op == 71 && words >= 3) {                                                     // OpDecorate
            if (!first_decorate) first_decorate = i;
            if (spv[i + 2] == 30) located.insert(spv[i + 1]);                              // Location
            if (spv[i + 2] == 14 || spv[i + 2] == 11 || spv[i + 2] == 16) skip.insert(spv[i + 1]);  // Flat, BuiltIn, Centroid already
        }
        i += words;
    }
    if (!first_decorate) rt::fatal(nullptr, "render: a pixel shader with no decorations to put centroid inputs beside");
    std::vector<uint32_t> add;
    for (uint32_t id : inputs)
        if (located.contains(id) && !skip.contains(id)) add.insert(add.end(), {(3u << 16) | 71u, id, 16u});  // OpDecorate Centroid
    spv.insert(spv.begin() + long(first_decorate), add.begin(), add.end());
    return spv;
}

// gx.frag's second output (`factor`, at location 1) moved to location 0, index 1: the
// blend's second source, with dual-source blending. (Its decoration is rewritten and an Index
// one added beside it, rather than a second copy of every module in shaders.inc.)
std::vector<uint32_t> with_second_output(std::vector<uint32_t> spv) {
    std::set<uint32_t> outputs;
    for (size_t i = 5; i < spv.size() && (spv[i] >> 16);) {
        if ((spv[i] & 0xFFFFu) == 59 && i + 3 < spv.size() && spv[i + 3] == 3) outputs.insert(spv[i + 2]);  // OpVariable, Output
        i += spv[i] >> 16;
    }
    for (size_t i = 5; i < spv.size() && (spv[i] >> 16);) {
        const uint32_t op = spv[i] & 0xFFFFu, words = spv[i] >> 16;
        if (op == 71 && words == 4 && spv[i + 2] == 30 && spv[i + 3] == 1 && outputs.contains(spv[i + 1])) {  // OpDecorate Location 1
            spv[i + 3] = 0;
            const uint32_t index[4] = {(4u << 16) | 71u, spv[i + 1], 32u, 1u};  // OpDecorate Index 1
            spv.insert(spv.begin() + long(i + 4), index, index + 4);
            return spv;
        }
        i += words;
    }
    rt::fatal(nullptr, "render: the pixel shader has no second output at location 1 to blend with");
}

VkShaderModule module(VkDevice dev, const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m;
    check(vkCreateShaderModule(dev, &ci, nullptr, &m), "vkCreateShaderModule");
    return m;
}

}  // namespace

struct Renderer::Impl {
    host::Gpu& gpu;
    unsigned scale;
    // The EFB's columns for each of the console's (`scale` lines for each line): more than
    // `scale` when the picture is shown wider than the game drew it for (request_widening), so
    // the stretch across the screen doesn't cost sharpness. A whole number, so pixel positions
    // stay exact. Lines' widths and points' sizes go by `scale`.
    unsigned xscale;
    float widening = 1.0f;
    // An EFB size and number of samples the graphics memory had no room for (apply_scale): kept as it was,
    // not tried again until another is asked for. `short_of`: the scale refused, not yet told (take_short).
    struct Refused {
        unsigned scale = 0, columns = 0;
        uint32_t samples = 0;
        bool operator==(const Refused&) const = default;
    } refused;
    unsigned short_of = 0;
    unsigned asked_scale = 0;  // the last scale asked for (request_scale; 0: the first), for fitting's log
    // The EFB's columns at `to` times the console's lines (request_widening).
    unsigned columns(unsigned to) const { return std::max(to, unsigned(std::ceil(float(to) * widening - 0.01f))); }
    // The largest scale, `to` at most, whose EFB the device can make and draw into: a Raspberry Pi's
    // GPU takes 4096 pixels each way and many phones' 8192, past which 8x (4224 lines), or a wide
    // picture's columns (3x at 21:9 is 640 x 6 = 3840 across, 8x at 16:9 is 7680), made no image
    // (vkCreateImage: the game stopped with a Vulkan error when the setting was raised).
    unsigned fitting(unsigned to) {
        const VkPhysicalDeviceLimits& l = gpu.properties.limits;
        const uint32_t most_w = std::min(l.maxImageDimension2D, l.maxFramebufferWidth);
        const uint32_t most_h = std::min(l.maxImageDimension2D, l.maxFramebufferHeight);
        unsigned fit = to;
        while (fit > 1 && (uint64_t{kEfbWidth} * columns(fit) > most_w || uint64_t{kEfbHeight} * fit > most_h)) --fit;
        if (fit < to && asked_scale != to)
            rt::log("render: %ux is larger than this GPU's images (%u x %u at most): %ux", to, most_w, most_h, fit);
        asked_scale = to;
        return fit;
    }
    // BILLY_PROBE: the captured frame's texture copies, read back as they're made.
    struct CopyDump {
        Buffer buf;
        uint32_t w, h, format;
    };
    std::vector<CopyDump>* copy_dumps = nullptr;
    float anisotropy = 1.0f;  // for filtered textures (set_anisotropy)
    float lod_bias = 0.0f;    // added to mipmapped textures' own (set_lod_bias)
    bool true_color = false;  // set_true_color: the shaders' flag
    VkFormat depth_format = VK_FORMAT_D32_SFLOAT;
    // GX's constant destination alpha with a blend that reads the pixel's own alpha (BP 0x42
    // beside a blend by source alpha): with dual-source blending the shader gives the blend
    // the TEV's alpha as a second output and writes the constant. Without (a Pi 4), the draw
    // marks the pixels it writes in a stencil buffer beside the depth, and a second pass writes
    // the constant alpha into exactly those (constant_alpha_pass). `stencil`: that buffer is
    // there; the EFB's depth images then have views of both aspects to draw into.
    bool dual = false;  // dual-source blending used (BILLY_NO_DUAL_SOURCE=1: not, as on a GPU without it)
    bool stencil = false;
    bool depth_resolves_alone = false;  // the depth's samples can be resolved without the stencil's (begin_pass)
    VkImageView efb_depth_rt = VK_NULL_HANDLE, efb_depth_between_rt = VK_NULL_HANDLE;
    uint32_t stencil_ref = 0;    // the last draw's mark (0: the stencil not cleared yet this pass)
    bool stencil_valid = false;  // the stencil's dynamic state is set on the command buffer
    bool efb_secondary = false;  // the EFB's rendering is begun for secondary command buffers (Slot::segments)
    Image efb, efb_depth, white;
    bool convert_said = false;
    Image efb_other;  // made at the first change of pixel format: convert() draws into it, and the two swap
    // Multisampling (set_msaa): `samples` a pixel (1: none). With more, the draws go into efb_ms and
    // efb_depth_ms (efb_depth_ms_rt: its view of both aspects, with a stencil), and an EFB pass
    // resolves into efb and efb_depth at its end what efb_resolve says (begin_efb: what reads the
    // EFB after it; nothing at a frame's end). The pictures between frames have twins of their own.
    static constexpr unsigned kResolveColor = 1, kResolveDepth = 2, kResolveAll = 3;
    uint32_t samples = 1, wanted_samples = 1, max_samples = 1;
    VkSampleCountFlags sample_counts = VK_SAMPLE_COUNT_1_BIT;  // the device's (create)
    Image efb_ms, efb_depth_ms, efb_ms_between, efb_depth_ms_between;
    VkImageView efb_depth_ms_rt = VK_NULL_HANDLE, efb_depth_ms_between_rt = VK_NULL_HANDLE;
    unsigned efb_resolve = 0;
    std::vector<uint8_t> resolve_need;  // render(): what each pass resolves (its own comment there)
    // The EFB's passes (begin_planned). `lazy`: this frame's are planned; if not (FSR 3's scene, the
    // probe, a frame held for the pictures between frames and those pictures), one is open all along but
    // for what interrupts it.
    // `owed_color`, `owed_depth`: what copies clear, not done yet: the next pass begins with it, in the
    // next frame if this one has none left. settle() does it without waiting for one.
    bool lazy = false, in_pass = false;
    std::optional<gx::Copy> owed_color, owed_depth;
    // With multisampling, where the samples may have been drawn since they were last resolved: a pass over
    // part of the EFB resolves only that part, so what is read has to be looked up here (need_resolved).
    // Exact, as rectangles that may overlap: a pass may leave the samples it has resolved unwritten, and
    // those must never be resolved again.
    struct Region {
        std::vector<VkRect2D> parts;
        void add(const VkRect2D& r) {
            if (!r.extent.width || !r.extent.height) return;
            std::erase_if(parts, [&](const VkRect2D& p) { return covers(r, p); });
            for (const VkRect2D& p : parts)
                if (covers(p, r)) return;
            parts.push_back(r);
            if (parts.size() > 32) parts = {within({{0, 0}, {INT32_MAX, INT32_MAX}})};  // (all of these have their samples)
        }
        void remove(const VkRect2D& r) {
            std::vector<VkRect2D> left;
            for (const VkRect2D& p : parts) {
                const VkRect2D both = shared_part(p, r);
                if (!both.extent.width) {
                    left.push_back(p);
                    continue;
                }
                const uint32_t above = uint32_t(both.offset.y - p.offset.y), before = uint32_t(both.offset.x - p.offset.x);
                const uint32_t below = p.extent.height - above - both.extent.height, after = p.extent.width - before - both.extent.width;
                if (above) left.push_back({p.offset, {p.extent.width, above}});
                if (below) left.push_back({{p.offset.x, both.offset.y + int32_t(both.extent.height)}, {p.extent.width, below}});
                if (before) left.push_back({{p.offset.x, both.offset.y}, {before, both.extent.height}});
                if (after) left.push_back({{both.offset.x + int32_t(both.extent.width), both.offset.y}, {after, both.extent.height}});
            }
            parts = std::move(left);
        }
        // The least rectangle around what of it is in `r`.
        VkRect2D within(const VkRect2D& r) const {
            VkRect2D all{};
            for (const VkRect2D& p : parts) all = joined(all, shared_part(p, r));
            return all;
        }
    };
    struct Stale {
        Region color, depth;
    };
    Stale stale, stale_between;  // (the second: the EFB's for pictures between frames)
    VkRect2D pass_area{};  // (of the pass begun last)
    EfbTraffic traffic;
    // The most samples at or below `n` the device has for the EFB's colour, depth and stencil.
    uint32_t supported_samples(unsigned n) const {
        uint32_t s = 1;
        for (uint32_t c = 2; c <= 8; c *= 2)
            if (c <= n && (sample_counts & c)) s = c;
        return s;
    }
    // Multisampled colour and depth for the EFB's size (none without multisampling), and their end.
    // The EFB's images for a size and a number of samples: an EFB, the one for pictures between frames.
    struct EfbImages {
        Image color, depth, color_ms, depth_ms;
        VkImageView depth_rt = VK_NULL_HANDLE, depth_ms_rt = VK_NULL_HANDLE;
    };
    // False, with nothing made, where there isn't the graphics memory for them all.
    bool make_efb(EfbImages& out, uint32_t w, uint32_t h, uint32_t n) {
        out = {};
        if (Image::try_create(out.color, gpu, w, h, kColor, kEfbUsage) && make_depth(out.depth, w, h, out.depth_rt) &&
            (n == 1 || (Image::try_create(out.color_ms, gpu, w, h, kColor,
                                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 1,
                                          VkSampleCountFlagBits(n)) &&
                        make_depth(out.depth_ms, w, h, out.depth_ms_rt, n))))
            return true;
        out.color.destroy(gpu), out.color_ms.destroy(gpu);
        destroy_depth(out.depth, out.depth_rt), destroy_depth(out.depth_ms, out.depth_ms_rt);
        return false;
    }
    void destroy_samples(Image& color, Image& depth, VkImageView& depth_rt) {
        if (color.image) color.destroy(gpu), destroy_depth(depth, depth_rt);
    }
    // Multisampled images just made, into GENERAL: the depth at the far plane, the colour `c`
    // (none: left for fill_samples). Nothing without them.
    void clear_samples(VkCommandBuffer cmd, Image& color, Image& depth, const VkClearColorValue* c) {
        if (!color.image) return;
        host::transition(cmd, color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        host::transition(cmd, depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, depth_aspects());
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (c) vkCmdClearColorImage(cmd, color.image, VK_IMAGE_LAYOUT_GENERAL, c, 1, &all);
        const VkClearDepthStencilValue far{1.0f, 0};
        const VkImageSubresourceRange d{depth_aspects(), 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(cmd, depth.image, VK_IMAGE_LAYOUT_GENERAL, &far, 1, &d);
    }
    // The resolved EFB's picture drawn into every sample of efb_ms (made anew at a change of scale
    // or of samples), so the next frame goes on from it: the copy shader's RGBA8 in true colour,
    // a byte for a byte. (Outside the EFB's rendering; `s`: the slot whose descriptors it takes.)
    void fill_samples(VkCommandBuffer cmd, Slot& s) {
        if (!efb_ms.image) return;
        barrier(cmd);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = efb_ms.view;
        color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {efb.width, efb.height}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        vkCmdBeginRendering(cmd, &ri);
        FullscreenPush p{};
        p.src[2] = p.src[3] = 1.0f;
        p.format = 6;     // RGBA8
        p.flags = 4 | 8;  // with alpha, all eight bits
        p.gamma = 1.0f;
        p.filter[1] = 64;
        p.line = 1.0f / float(kEfbHeight);
        p.clamp_bottom = 1.0f;
        bind_copy(cmd, s, VkDescriptorImageInfo{efb_sampler, efb.view, VK_IMAGE_LAYOUT_GENERAL}, p, samples);
        const VkViewport vp{0, 0, float(efb.width), float(efb.height), 0, 1};
        const VkRect2D sc{{0, 0}, {efb.width, efb.height}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        barrier(cmd);
    }
    Slot slots[kMaxSlots];
    unsigned slot = 0;
    // Copies the CPU reads: the GPU's progress through them (a timeline semaphore, its
    // value the last ticket passed) and the last ticket handed out.
    VkSemaphore cpu_timeline = VK_NULL_HANDLE;
    uint64_t cpu_ticket = 0;
    // The EFB's depth for the CPU's peeks (Frame::z_at, texture.hpp's peek_z): the depth drawn at
    // the console's 640x528 as copy.frag's depth bytes, read back into one of four buffers:
    // the one the CPU reads (z_shown), and one for each slot's frame in flight.
    Image z_image;
    Buffer z_buffers[kMaxSlots + 1];
    int z_shown = -1;
    uint64_t z_shown_frame = 0;
    // Pictures between frames (render_held, render_between): the two frames
    // held, how the newer one's draws were drawn (to draw them again), an EFB
    // of their own, command buffers and state buffers of their own, and three
    // pictures in turn (one may be on screen while the next is drawn).
    std::unique_ptr<gx::Frame> held, held_prev;
    bool keep_replay = false, can_blend = false;  // (keep_replay: the frame render() draws is to be held)
    bool can_replay = false;    // the held frame can be drawn again (it starts from the clear the frame before ended with)
    uint64_t real_taken = 0;    // the last frame the real copy of was taken (recorder.hpp's real_copy)
    int why_not = -1;
    interp::Blender blender;

    // ---- FSR 3 (fsr3/; docs/design.md, "FSR 3")
    // A frame's 3D scene, from its first packet to its last draw of the scene (interp's
    // scene_state: a perspective projection), is drawn moved by AMD's sub-pixel jitter and, upscaling, at the render size
    // (the EFB's over the ratio) in the EFB's top left: its viewports, scissors, clears and copies
    // alike. At its end the motion vectors are drawn (each draw of the scene again, placed by this
    // frame's matrices and by last frame's, paired as for the pictures between frames), FSR 3
    // makes the whole EFB from it, and what follows (the effects that copy the EFB, the HUD) is
    // drawn as ever.
    float fsr3_ratio = 0.0f;  // set_fsr3: 0 off, 1 anti-aliasing alone, above 1 upscaling
    bool fsr3_frame_generation = false;
    float fsr3_sharpness = -1.0f;
    int fsr3_ready = -1;  // made (1), not to be had on this device (0), not tried yet (-1)
    bool depth_blits = false;  // the depth's format can be scaled by a blit (upscaling needs it)
    qilin::gfx::fsr3::Inputs fsr3_inputs;  // the motion image and the upscaler's output
    struct Scene {
        bool on = false;       // the frame being drawn (or the last one) has one
        bool drawing = false;  // its packets are being recorded
        bool reset = true;     // the next one starts its history afresh
        bool paired = false;   // last frame's matrices were found
        size_t end = 0;        // its last packet
        uint32_t width = 0, height = 0;  // the render size
        float kx = 1.0f, ky = 1.0f;      // that over the EFB's
        float jitter_x = 0.0f, jitter_y = 0.0f;  // render pixels
        uint32_t index = 0;    // into the jitter's sequence
        uint32_t table = 0;    // the motion's table in Slot::before (in vectors)
        float near_z = 1.0f, far_z = 100000.0f, fov_y = 1.0f;
        std::vector<uint8_t> draws;  // by packet: 1 a draw of the scene, 3 one that writes depth (its motion is drawn)
        uint64_t frames = 0, motion_draws = 0, resets = 0;  // BILLY_FSR3_LOG
    } scene;
    std::unique_ptr<gx::Frame> motion_prev;  // the last frame with a scene (keep_for_motion)
    interp::Blender motion_blender;
    Image scene_depth;  // the scene's depth at the render size: the upscaler's, frame generation's, the upscaled depth's source
    VkPipelineLayout motion_layout = VK_NULL_HANDLE;
    VkShaderModule motion_vs = VK_NULL_HANDLE, motion_fs = VK_NULL_HANDLE;
    VkPipeline motion_pipelines[gx::kLayoutLit + 1] = {};  // by vertex layout
    bool motion_off = false;
    // Frame generation: after a frame whose scene FSR 3 made, the frame halfway between the one
    // before and it, from the scene before the HUD (fg_hudless) and the EFB at the copy to the
    // frame buffer (fg_with_hud); that copy made from it too (made_picture), shown first.
    int fg_ready = -1;
    bool fg_due = false;
    uint64_t fg_frame = 0, fg_made = 0;
    Image fg_hudless, fg_with_hud, fg_out, made_picture;
    uint32_t made_for = 0;  // the frame buffer's address it goes before (0: none waiting)
    qilin::gfx::Fsr3UpscaleInput fg_last{};

    static constexpr float kTickMs = 1000.0f / 59.94f;

    // FSR 3 made, the first time a frame is drawn with it on. Its pipelines (and frame generation's,
    // where that is on) on a thread of their own: made at the first 3D scene, they held it up for a
    // tenth of a second or more. Taken up (join_fsr3) before anything else of FSR 3's is called.
    std::thread fsr3_warm;
    int fg_warm = -1;
    std::string fg_warm_why;
    void start_fsr3() {
        if (fsr3_ready >= 0) return;
        std::string why;
        qilin::gfx::Fsr3UpscaleDevice dev;
        dev.gpu = gpu.physical, dev.device = gpu.device, dev.cache = pipeline_cache, dev.storage_without_format = gpu.storage_without_format;
        qilin::gfx::fsr3_upscale_init(dev);
        if (!qilin::gfx::fsr3_upscale_available(&why) && why.empty()) why = "no FSR 3 upscaler (its formats or features)";
        fsr3_ready = why.empty() && fsr3_inputs.init(gpu.physical, gpu.device, pipeline_cache, kMaxSlots, &why) ? 1 : 0;
        if (!fsr3_ready) {
            rt::log("render: FSR 3 is off: this device has %s", why.c_str());
            fsr3_inputs.destroy();
        }
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(gpu.physical, depth_format, &fp);
        const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        depth_blits = (fp.optimalTilingFeatures & blit) == blit && !stencil;
        if (fsr3_ready != 1) return;
        const bool generate = fsr3_frame_generation && fg_ready < 0;
        rt::try_thread(fsr3_warm, [this, generate] {  // (refused: made at the first scene)
            qilin::gfx::fsr3_upscale_prepare();
            if (generate) fg_warm = qilin::gfx::fsr3_fg_init(gpu.physical, gpu.device, pipeline_cache, kMaxSlots, &fg_warm_why) ? 1 : 0;
        });
    }
    void join_fsr3() {
        if (!fsr3_warm.joinable()) return;
        fsr3_warm.join();
        if (fg_warm < 0 || fg_ready >= 0) return;
        fg_ready = fg_warm;
        if (!fg_ready) rt::log("render: FSR 3 frame generation is off: %s", fg_warm_why.c_str());
    }

    // FSR 3's plan for a frame (render(), its states resolved): whether it has a scene and where
    // it ends, its render size and jitter, the camera's lens, and last frame's matrices.
    void plan_scene(const gx::Frame& f, Slot& s) {
        const bool was = scene.on;
        scene.drawing = false;
        if (fsr3_ratio <= 0.0f || keep_replay || samples > 1 || f.captured) {
            scene.on = false, scene.reset = true;
            return;
        }
        if (f.draws.empty()) return;  // a frame of copies alone (the real copy of a foretold one): the history stays
        start_fsr3();
        scene.on = false;
        scene.draws.assign(f.packets.size(), 0);
        size_t end = SIZE_MAX, last_state = 0;
        for (size_t i = 0; i < f.packets.size(); ++i) {
            if (f.packets[i].kind != gx::Packet::kDraw) continue;
            const gx::Draw& d = f.draws[f.packets[i].index];
            if (d.pipeline.topology != 0 || !d.depth_test || !interp::scene_state(f, d.state)) continue;
            scene.draws[i] = d.depth_write ? 3 : 1;
            end = i, last_state = d.state;
        }
        if (end == SIZE_MAX) {  // menus, movies: drawn as they are
            scene.reset = true;
            return;
        }
        if (fsr3_ready != 1) return;
        // Upscaling needs the depth scaled up after the scene (what follows reads and tests it).
        const float ratio = depth_blits ? std::clamp(fsr3_ratio, 1.0f, 3.0f) : 1.0f;
        const uint32_t w = std::max(uint32_t(float(efb.width) / ratio), 1u), h = std::max(uint32_t(float(efb.height) / ratio), 1u);
        if (!was || w != scene.width || h != scene.height) scene.reset = true;
        scene.width = w, scene.height = h;
        scene.kx = float(w) / float(efb.width), scene.ky = float(h) / float(efb.height);
        qilin::gfx::fsr3_upscale_jitter(int32_t(scene.index++), std::max(qilin::gfx::fsr3_upscale_phase_count(w, efb.width), 1), &scene.jitter_x,
                                        &scene.jitter_y);
        // The lens, from the scene's projection (GX's: a = -n / (f - n), b = -f n / (f - n)).
        float p[4][4];
        f.states.read(last_state, offsetof(gx::State, projection), sizeof p, p);
        const float a = p[2][2], b = p[2][3], fz = b / a, nz = b / (a - 1.0f), fov = 2.0f * std::atan(1.0f / p[1][1]);
        const bool lens = std::isfinite(fz) && std::isfinite(nz) && nz > 0.0f && fz > nz && std::isfinite(fov) && fov > 0.0f;
        scene.near_z = lens ? nz : 1.0f, scene.far_z = lens ? fz : 100000.0f, scene.fov_y = lens ? fov : 1.0f;
        // Last frame's matrices for this frame's draws: interp's pairing at phase 0 (the camera's
        // views and each model's own; what has no partner stays put in the world under last
        // frame's view). A cut or nothing paired: no motion, the history starts again.
        scene.paired = motion_prev && motion_blender.pair(*motion_prev, f) && motion_blender.counts().cuts == 0;
        if (!scene.paired) scene.reset = true;
        if (scene.paired) {  // as a picture between frames has them: the frame's blocks, the blocks made, the table
            motion_blender.place(f, 0.0f);
            const size_t own = f.states.gpu_bytes(), made = motion_blender.made().size() * gx::States::kBlock;
            ensure(s.before, own + made + 16 + f.states.size() * kTableRow, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            auto* out = static_cast<uint8_t*>(s.before.mapped);
            f.states.put(out);
            if (made) std::memcpy(out + own, motion_blender.made().data(), made);
            const uint32_t there[4] = {1, 0, 0, 0};
            std::memcpy(out + own + made, there, sizeof there);
            if (!f.states.empty()) std::memcpy(out + own + made + 16, motion_blender.placed(0), f.states.size() * kTableRow);
            scene.table = uint32_t((own + made) / 16);
        }
        scene.end = end;
        scene.on = scene.drawing = true;
        // BILLY_FSR3_LOG=1: what FSR 3 did, every 600 frames with a scene.
        static const bool log = [] { const char* e = std::getenv("BILLY_FSR3_LOG"); return e && *e && *e != '0'; }();
        if (log && ++scene.frames % 600 == 0)
            rt::log("render: FSR 3: %llu frames with a scene, %llu draws' motion drawn, %llu history restarts, %llu frames made; "
                    "render size %ux%u, jitter %.3f %.3f, near %.3g far %.3g fov %.3f",
                    static_cast<unsigned long long>(scene.frames), static_cast<unsigned long long>(scene.motion_draws),
                    static_cast<unsigned long long>(scene.resets), static_cast<unsigned long long>(fg_made), w, h, double(scene.jitter_x),
                    double(scene.jitter_y), double(scene.near_z), double(scene.far_z), double(scene.fov_y));
        else if (!log) ++scene.frames;
    }

    // A draw's viewport in the EFB: in FSR 3's scene, where the scene is drawn and moved by the jitter.
    bool scene_viewport(const gx::Draw& d, VkViewport& vp) const {
        if (!scene.drawing) return draw_viewport(d, float(xscale), float(scale), vp);
        if (!draw_viewport(d, float(xscale) * scene.kx, float(scale) * scene.ky, vp)) return false;
        vp.x += scene.jitter_x, vp.y += scene.jitter_y;
        return true;
    }

    bool make_motion() {
        VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(MotionPush)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &states_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        if (vkCreatePipelineLayout(gpu.device, &pli, nullptr, &motion_layout) != VK_SUCCESS) return false;
        size_t bytes = 0;
        const uint32_t* code = qilin::gfx::fsr3::object_motion_vertex_shader(&bytes);
        motion_vs = module(gpu.device, code, bytes);
        code = qilin::gfx::fsr3::object_motion_shader(&bytes);
        motion_fs = module(gpu.device, code, bytes);
        VkPipelineColorBlendAttachmentState b{};
        b.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;
        for (uint8_t layout = 0; layout <= gx::kLayoutLit; ++layout)
            motion_pipelines[layout] = make_pipeline(motion_vs, motion_fs, motion_layout, true, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, b, true, true, -1,
                                                     false, nullptr, layout, false, false, 1, VK_FORMAT_R16G16_SFLOAT);
        return true;
    }

    // The scene's motion: each of its draws that writes depth drawn again into the motion image
    // (which holds none elsewhere), tested less-or-equal against the depth it left (the same
    // position, rounded alike: fsr3_object_motion.vert), nothing written to the depth.
    void draw_motion(VkCommandBuffer cmd, Slot& s, const gx::Frame& f) {
        if (!motion_layout && !make_motion()) {
            rt::log("render: FSR 3: no motion vectors (their pipeline layout couldn't be made)");
            motion_off = true;
            return;
        }
        const VkDescriptorSet before_set = states_set_for(s, s.before, s.constants);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = fsr3_inputs.motion_view();
        color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depth = color;
        depth.imageView = stencil ? efb_depth_rt : efb_depth.view;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_NONE;  // (only tested)
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {scene.width, scene.height}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        ri.pDepthAttachment = &depth;
        if (stencil) ri.pStencilAttachment = &depth;
        vkCmdBeginRendering(cmd, &ri);
        const uint32_t at = 0;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motion_layout, 0, 1, &before_set, 1, &at);
        vkCmdSetDepthTestEnable(cmd, VK_TRUE);
        vkCmdSetDepthWriteEnable(cmd, VK_FALSE);
        vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_LESS_OR_EQUAL);
        set_stencil(cmd, Stencil::kOff, 0);
        int bound = -1, bound_geometry = -1;
        for (size_t pi = 0; pi <= scene.end; ++pi) {
            if (scene.draws[pi] != 3) continue;
            const gx::Draw& d = f.draws[f.packets[pi].index];
            VkViewport vp;
            if (!scene_viewport(d, vp) || d.scissor[2] <= 0 || d.scissor[3] <= 0) continue;
            const VkRect2D r = efb_rect(d.scissor);
            if (r.extent.width == 0 || r.extent.height == 0) continue;
            const uint8_t layout = std::min<uint8_t>(d.pipeline.small_vertices, gx::kLayoutLit);
            if (int(layout) != bound) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motion_pipelines[layout]);
                bound = layout;
            }
            if (geometry_of(d) != bound_geometry) bind_geometry(cmd, s, d), bind_indices(cmd, s, d), bound_geometry = geometry_of(d);
            vkCmdSetViewport(cmd, 0, 1, &vp);
            vkCmdSetScissor(cmd, 0, 1, &r);
            vkCmdSetCullMode(cmd, VkCullModeFlags(d.cull));
            MotionPush push{{{}, d.state, d.has, 0, float(scale) * scene.ky, 1.0f, float(xscale) * scene.kx, scene.table}, {}, {vp.width * 0.5f, vp.height * 0.5f}};
            f.states.place(d.state, push.p.blocks);
            vkCmdPushConstants(cmd, motion_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
            if (d.direct) {
                vkCmdSetPrimitiveTopology(cmd, d.direct == 2 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
                vkCmdDraw(cmd, d.index_count, 1, d.first_index, ground_instance[f.packets[pi].index]);
            } else {
                vkCmdSetPrimitiveTopology(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
                vkCmdDrawIndexed(cmd, d.index_count, 1, d.first_index, 0, ground_instance[f.packets[pi].index]);
            }
            ++scene.motion_draws;
        }
        vkCmdEndRendering(cmd);
        barrier(cmd);
    }

    // The end of FSR 3's scene (inside the EFB's rendering, which goes on after): its depth kept,
    // the motion vectors, the upscaler into the whole EFB, and upscaling, the depth scaled up.
    void finish_scene(VkCommandBuffer cmd, Slot& s, const gx::Frame& f) {
        join_fsr3();
        const uint32_t w = scene.width, h = scene.height;
        vkCmdEndRendering(cmd);
        barrier(cmd);
        if (fsr3_inputs.needs_images(w, h, efb.width, efb.height) || scene_depth.width != w || scene_depth.height != h) {
            vkDeviceWaitIdle(gpu.device);  // (the old images may be in use by a frame on its way)
            if (scene_depth.image) scene_depth.destroy(gpu);
            const bool room = Image::try_create(scene_depth, gpu, w, h, depth_format,
                                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            if (room) host::transition(cmd, scene_depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, depth_aspects());
            if (!room || !fsr3_inputs.make_images(cmd, w, h, efb.width, efb.height)) {
                rt::log("render: FSR 3 is off: its images couldn't be made");
                fsr3_ready = 0;
                scene.drawing = false;
                begin_efb(cmd);
                return;
            }
            scene.reset = true;
        }
        VkImageCopy dc{};
        dc.srcSubresource = dc.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        dc.extent = {w, h, 1};
        vkCmdCopyImage(cmd, efb_depth.image, VK_IMAGE_LAYOUT_GENERAL, scene_depth.image, VK_IMAGE_LAYOUT_GENERAL, 1, &dc);
        fsr3_inputs.motion(cmd, slot, scene_depth.view, VK_IMAGE_LAYOUT_GENERAL, nullptr, scene.jitter_x, scene.jitter_y);  // (none: zeros)
        barrier(cmd);
        if (scene.paired && !motion_off) draw_motion(cmd, s, f);
        scene.drawing = false;
        qilin::gfx::Fsr3UpscaleInput in{};
        in.color = efb.view, in.depth = scene_depth.view, in.motion = fsr3_inputs.motion_view(), in.output = fsr3_inputs.output_view();
        in.render_w = w, in.render_h = h, in.out_w = efb.width, in.out_h = efb.height;
        in.jitter_x = scene.jitter_x, in.jitter_y = scene.jitter_y;
        in.dt_ms = kTickMs;  // (the game's tick: it steps by retraces, not by the clock)
        in.near_z = scene.near_z, in.far_z = scene.far_z, in.fov_y = scene.fov_y;
        in.reset = scene.reset;
        in.hdr = false;
        in.sharpness = fsr3_sharpness;
        scene.resets += scene.reset;
        if (!qilin::gfx::fsr3_upscale_record(cmd, in)) {
            rt::log("render: FSR 3 is off: the upscaler failed");  // (from the next frame: this one's scene stays as drawn)
            fsr3_ready = 0;
            begin_efb(cmd);
            return;
        }
        scene.reset = false;
        barrier(cmd);
        VkImageBlit whole{};
        whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        whole.srcOffsets[1] = whole.dstOffsets[1] = {int32_t(efb.width), int32_t(efb.height), 1};
        vkCmdBlitImage(cmd, fsr3_inputs.output_image(), VK_IMAGE_LAYOUT_GENERAL, efb.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole, VK_FILTER_NEAREST);
        if (w != efb.width || h != efb.height) {  // the depth, for what follows (nearest: depths aren't blended)
            VkImageBlit db{};
            db.srcSubresource = db.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            db.srcOffsets[1] = {int32_t(w), int32_t(h), 1};
            db.dstOffsets[1] = {int32_t(efb.width), int32_t(efb.height), 1};
            vkCmdBlitImage(cmd, scene_depth.image, VK_IMAGE_LAYOUT_GENERAL, efb_depth.image, VK_IMAGE_LAYOUT_GENERAL, 1, &db, VK_FILTER_NEAREST);
        }
        if (fsr3_frame_generation && fg_ready != 0) {  // frame generation's scene before the HUD: the output as it is
            if (fg_hudless.width != efb.width || fg_hudless.height != efb.height) {
                vkDeviceWaitIdle(gpu.device);
                for (Image* im : {&fg_hudless, &fg_with_hud, &fg_out})
                    if (im->image) im->destroy(gpu);
                const VkImageUsageFlags use =
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                bool room = true;
                for (Image* im : {&fg_hudless, &fg_with_hud, &fg_out}) room = room && Image::try_create(*im, gpu, efb.width, efb.height, kColor, use);
                if (!room) {
                    rt::log("render: FSR 3 frame generation is off: not enough graphics memory");
                    fg_ready = 0;
                    for (Image* im : {&fg_hudless, &fg_with_hud, &fg_out}) im->destroy(gpu);
                    barrier(cmd);
                    begin_efb(cmd);
                    return;
                }
                for (Image* im : {&fg_hudless, &fg_with_hud, &fg_out}) {
                    host::transition(cmd, im->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                }
            }
            VkImageCopy c{};
            c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.extent = {efb.width, efb.height, 1};
            vkCmdCopyImage(cmd, fsr3_inputs.output_image(), VK_IMAGE_LAYOUT_GENERAL, fg_hudless.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            fg_due = true;
            fg_last = in;
        }
        barrier(cmd);
        begin_efb(cmd);
    }

    // FSR 3's frame generation, at the frame's copy to the frame buffer (inside the EFB's
    // rendering, which goes on after): the frame halfway between the last one and this one, made
    // from this one's EFB as it is now (the HUD drawn) and the scene before it, and that copy
    // made from it into made_picture, which main.cpp shows before this frame's.
    void make_frame_between(VkCommandBuffer cmd, Slot& s, const gx::Copy& c) {
        fg_due = false;
        join_fsr3();
        if (fg_ready < 0) {
            std::string why;
            fg_ready = qilin::gfx::fsr3_fg_init(gpu.physical, gpu.device, pipeline_cache, kMaxSlots, &why) ? 1 : 0;
            if (!fg_ready) rt::log("render: FSR 3 frame generation is off: %s", why.c_str());
        }
        if (fg_ready != 1 || !fg_hudless.image) return;
        vkCmdEndRendering(cmd);
        barrier(cmd);
        VkImageCopy ic{};
        ic.srcSubresource = ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.extent = {efb.width, efb.height, 1};
        vkCmdCopyImage(cmd, efb.image, VK_IMAGE_LAYOUT_GENERAL, fg_with_hud.image, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
        barrier(cmd);
        qilin::gfx::Fsr3FgInput in{};
        in.hudless = fg_hudless.image, in.with_hud = fg_with_hud.image, in.out = fg_out.image;
        in.hudless_v = fg_hudless.view, in.with_hud_v = fg_with_hud.view, in.out_v = fg_out.view;
        in.fmt = kColor;
        in.w = efb.width, in.h = efb.height;
        in.depth = scene_depth.view, in.motion = fsr3_inputs.motion_view();
        in.render_w = fg_last.render_w, in.render_h = fg_last.render_h;
        in.jitter_x = fg_last.jitter_x, in.jitter_y = fg_last.jitter_y;
        in.near_z = fg_last.near_z, in.far_z = fg_last.far_z, in.fov_y = fg_last.fov_y, in.dt_ms = fg_last.dt_ms;
        in.reset = fg_last.reset;
        in.frame_id = ++fg_frame;
        in.slot = slot;
        if (qilin::gfx::fsr3_fg_needs_images(in)) vkDeviceWaitIdle(gpu.device);
        const bool made = qilin::gfx::fsr3_fg_record(cmd, in);
        if (!made) {
            rt::log("render: FSR 3 frame generation is off: it failed");
            fg_ready = 0;
        }
        barrier(cmd);
        begin_efb(cmd);
        // Not after a reset (a cut, a new scene): nothing to go from.
        if (made && !in.reset) {
            copy(cmd, s, c, &made_picture, true, fg_out.view);
            made_for = c.dest & 0x1FFFFFFFu;
            ++fg_made;
        }
    }

    // The frame just drawn, for the next one's pairing (FSR 3's motion): kept while FSR 3 draws
    // scenes; the rest goes back to the recorder.
    void keep_for_motion(std::unique_ptr<gx::Frame> f) {
        if (f && f->draws.empty()) {  // (copies alone: the last scene's frame stays)
            gx::recycle_frame(std::move(f));
            return;
        }
        if (motion_prev) gx::recycle_frame(std::move(motion_prev));
        if (f && scene.on) motion_prev = std::move(f);
        else if (f) gx::recycle_frame(std::move(f));
    }
    gx::Copy between_clear{};    // the clearing copy the frame before ended with
    Slot between[2];
    unsigned between_slot = 0, between_next = 0;
    std::vector<VkCommandBuffer> picture_run;  // (draw_picture's segments, run together)
    Image efb_between, efb_depth_between, between_xfb[3];
    bool between_timed[2] = {};
    uint64_t between_gpu_ns = 0, between_gpu_timed = 0;
    uint64_t cost_frames = 0, cost_pictures = 0, cost_cpu_ns = 0, cost_gpu_ns = 0, cost_gpu_timed = 0;  // BILLY_INTERP_LOG
    uint64_t cost_wait_ns = 0, cost_place_ns = 0;  // of cost_cpu_ns: the fence waited for, Blender::place
    uint64_t cost_pair_ns = 0;                     // Blender::pair, once a frame
    // GPU time per frame: two timestamps a slot, where the queue has them.
    VkQueryPool timestamps = VK_NULL_HANDLE;
    double ns_per_tick = 0;
    uint64_t tick_mask = 0;
    bool timed[kMaxSlots] = {};
    uint64_t frames = 0;

    VkShaderModule gx_vert, gx_frag, gx_frag_depth, fs_vert, clear_frag, copy_frag;
    VkShaderModule gx_frag_stages[16];  // specialised, by TEV stage count
    VkShaderModule gx_frag_early, gx_frag_stages_early[16];  // the same with early tests (PipelineKey::depth_out 2)
    // The alpha test for each sample (build_gx), early tests or not: the ubershader's, and specialised
    // to 1-4 TEV stages (more: the ubershader's, specialised by its constants).
    static constexpr unsigned kCoverStages = 4;
    VkShaderModule gx_frag_cover, gx_frag_cover_early, gx_frag_cover_stages[kCoverStages], gx_frag_cover_stages_early[kCoverStages];
    // The plain modules with centroid inputs (with_centroid), for multisampled draws: the same four kinds.
    VkShaderModule gx_frag_ms, gx_frag_depth_ms, gx_frag_stages_ms[16], gx_frag_early_ms, gx_frag_stages_early_ms[16];
    VkDescriptorSetLayout states_layout, textures_layout, copy_set_layout;
    VkPipelineLayout gx_layout, clear_layout, copy_layout;
    std::map<PipelineKey, VkPipeline> pipelines;  // the ubershader's (main thread)
    // Pipelines specialised to a draw's shape (gx.hpp, gx.frag): compiled by
    // worker threads into a pipeline cache kept on disk, the ubershader's
    // pipeline drawing until each is ready, so a new shape never stalls a
    // frame. BILLY_UBERSHADER=1 keeps to the ubershader.
    //
    // The ubershader's own pipelines (one per blend, write mask, logic op,
    // topology and vertex layout) can't wait: a draw needs one. So every
    // pipeline the game has used is remembered in pipelines.keys beside the
    // cache (and those seen while making this build are built in,
    // pipeline_seed.inc): the ubershader's are built before the first frame,
    // the specialised ones by the workers as the game starts; from the
    // driver's cache after the first run, a few milliseconds each. A draw
    // only compiles on the drawing thread when its pipeline is new to every
    // run so far, and the log says how long it took.
    enum class Specialize { kOff, kAsync, kSync } specialize = Specialize::kAsync;
    bool specialize_on = true;  // set_specialization
    struct SpecKey {
        gx::PipelineKey k;
        uint32_t shape;
        uint32_t flags;  // out_flags: the draw's pc.flags as its specialised shader reads them
        uint32_t samples;  // (PipelineKey's)
        bool operator<(const SpecKey& o) const {
            const int c = std::memcmp(&k, &o.k, sizeof k);
            return c != 0 ? c < 0 : shape != o.shape ? shape < o.shape : flags != o.flags ? flags < o.flags : samples < o.samples;
        }
    };
    // The bits of a draw's pc.flags (DrawBlend::flags) that its shape's output reads, made the
    // specialised shader's constant K_FLAGS (gx.frag): the logic op's help; true colour only with
    // an EFB of six bits a channel or of RGB565; and with GX's constant alpha, whether it is written (bit 0
    // clear) or the TEV's (bit 0 set), so draws that differ only where nothing reads them share.
    static uint32_t out_flags(uint32_t flags, uint32_t out) {
        uint32_t f = flags & 0x30u;
        if (out & (gx::kOutRgba6 | gx::kOutRgb565)) f |= flags & 0x100u;
        if ((out & gx::kOutDstAlpha) && (flags & 1u) && !(flags & 0x200u)) f |= 1u;
        return f;
    }
    std::vector<uint32_t> shape_out;  // each shape's out_shape word, by id (main thread)
    uint32_t out_of(uint32_t shape) {
        if (shape >= shape_out.size()) {
            const size_t from = shape_out.size();
            shape_out.resize(shape + 1);
            for (size_t i = from; i <= shape; ++i) shape_out[i] = gx::shape_words(uint32_t(i))[gx::kShapeWords - 1];
        }
        return shape_out[shape];
    }
    std::map<SpecKey, VkPipeline> specialized;  // ready (main thread)
    std::set<SpecKey> requested;                 // asked of the worker (main thread)
    std::mutex spec_lock;
    std::condition_variable spec_wake;
    struct Job {
        bool uber;  // the ubershader's pipeline for key.k, or key specialised
        SpecKey key;
    };
    std::deque<Job> spec_queue;                                     // to compile
    // Shapes a draw is waiting for (drawn by the ubershader meanwhile): the
    // workers take these before the rest of the queue, so what's on screen now
    // (a new effect, the first time) is specialised first, not after the
    // remembered ones queued at start. A job taken from either is done once.
    std::deque<SpecKey> spec_urgent;
    std::set<SpecKey> spec_started;                                 // taken by a worker (under spec_lock)
    std::set<SpecKey> promoted;                                     // already sent to spec_urgent (main thread)
    std::vector<std::pair<SpecKey, VkPipeline>> spec_done;          // compiled, not yet taken
    std::vector<std::pair<PipelineKey, VkPipeline>> uber_done;      // the same, the ubershader's
    std::set<PipelineKey> uber_requested;                           // queued or built (main thread)
    bool spec_quit = false;
    std::vector<std::thread> spec_workers;
    // The frame's vertices, indices, states and draw constants are written to its buffers on a thread of their own
    // (write_buffers) while this one records the frame's commands; every submission waits for them.
    std::thread writer;
    std::mutex writer_lock;
    std::condition_variable writer_wake, writer_done;
    const gx::Frame* writer_frame = nullptr;  // (under writer_lock) the frame posted, until written
    Slot* writer_slot = nullptr;
    bool writer_stop = false;
    // pipelines.keys: what the game used, appended to as new ones appear.
    std::filesystem::path keys_path;
    // Records not yet handed to the saver (under spec_lock: the main thread adds them; the program
    // ending, on whichever thread, writes them with Renderer::save_now). keys_waiting: some are.
    std::vector<uint8_t> keys_new;
    std::atomic<bool> keys_waiting{false};
    std::mutex save_io;  // one writer of the files at a time (the saver, or the program ending)
    // Writing the cache and the keys: a thread of its own, at most every 20 s
    // (and at the end), never the drawing thread.
    std::thread saver;
    std::condition_variable save_wake;
    bool save_wanted = false, save_quit = false;
    std::atomic<bool> save_retry{false};
    host::SaveFailures save_failures;    // under spec_lock
    std::atomic<bool> saves_off{false};  // (save_failures gave up: nothing is written again)
    std::vector<uint8_t> keys_to_write;  // under spec_lock
    std::chrono::steady_clock::time_point last_save = std::chrono::steady_clock::now(), last_keys = last_save;
    // The driver hands the whole cache over as one piece, tens of megabytes to copy, hash and write: not while a
    // 3D scene is played (kLongestPlay at most) but in a menu, a film or a pause, and then at growing distances.
    // The keys, a few kilobytes, don't wait: with them the next start compiles what a crash lost.
    static constexpr std::chrono::minutes kLongestPlay{10};
    std::chrono::seconds save_every{20};
    bool save_cache_too = false;    // under spec_lock
    static inline thread_local bool tl_compile_worker = false;  // a pipeline refused for want of memory is left out here
    std::map<std::filesystem::path, size_t> cache_bytes;  // of each cache file, as read or last written (under save_io, after the start)
    uint64_t stalls = 0;      // pipelines compiled on the drawing thread
    double stall_ms = 0;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    std::filesystem::path cache_path;
    size_t cache_saved_at = 0;  // pipelines (both kinds) when the cache was last written
    uint64_t draws_specialized = 0, draws_total = 0;
    // This frame's compact vertices of each kind, zeros, and the ground and lit draws' constants, in the vertex buffer.
    VkDeviceSize small_at = 0, tiny_at = 0, ground_at = 0, lit_at = 0, zeros_at = 0, constants_at = 0;
    VkDeviceSize vertices_at(uint8_t layout) const {
        return layout == gx::kLayoutGround ? ground_at : layout == gx::kLayoutLit ? lit_at : layout == gx::kLayoutTiny ? tiny_at
             : layout == gx::kLayoutSmall ? small_at : 0;
    }
    static bool has_constants(uint8_t layout) { return layout == gx::kLayoutGround || layout == gx::kLayoutLit; }
    // What binding 1 reads: zeros, or for ground and lit draws their constants (by instance: the draw's firstInstance, ground_instance).
    VkDeviceSize second_at(uint8_t layout) const { return has_constants(layout) ? constants_at : zeros_at; }
    // The kept geometry (kept_geometry.hpp), a buffer a row, for the frames of every slot: what a frame's
    // draws name in it is never written while they may be drawn.
    Buffer kept[gx::KeptGeometry::kRows];
    gx::KeptGeometry::Held kept_held;
    // The buffers a draw's vertices (with binding 1's: second_at) and indices are in; and which of them, to
    // bind them only as it changes.
    void bind_geometry(VkCommandBuffer cmd, const Slot& s, const gx::Draw& d) const {
        const uint8_t layout = d.pipeline.small_vertices;
        const VkBuffer buffers[2] = {d.kept ? kept[gx::KeptGeometry::row_of(layout)].buffer : s.vertices.buffer, s.vertices.buffer};
        const VkDeviceSize offsets[2] = {d.kept ? 0 : vertices_at(layout), second_at(layout)};
        vkCmdBindVertexBuffers(cmd, 0, 2, buffers, offsets);
    }
    void bind_indices(VkCommandBuffer cmd, const Slot& s, const gx::Draw& d) const {
        vkCmdBindIndexBuffer(cmd, d.kept ? kept[gx::KeptGeometry::kIndices].buffer : s.indices.buffer, 0, VK_INDEX_TYPE_UINT32);
    }
    static uint8_t geometry_of(const gx::Draw& d) { return uint8_t(d.pipeline.small_vertices | d.kept << 4); }
    std::vector<uint32_t> ground_instance;  // this frame's draws': their constants' place (ground and lit draws; 0 for the rest)
    double spec_ms = 0;      // time the worker spent compiling (under spec_lock)
    uint64_t spec_count = 0;
    std::map<unsigned, VkPipeline> clear_pipelines;  // colour mask | depth write << 4 | samples << 8
    std::map<uint64_t, VkPipeline> copy_pipelines;  // by copy_kind and samples
    std::map<SamplerKey, VkSampler> samplers;
    struct RecentSampler {
        gx::Sampler key{};
        VkSampler value = VK_NULL_HANDLE;
    };
    std::array<RecentSampler, 32> recent_samplers{};
    VkSampler unused_sampler = VK_NULL_HANDLE;  // for texture slots a draw doesn't use (one of samplers)
    // The draws' texture descriptor sets, kept from frame to frame (a stage's frame made 140 anew,
    // a tenth of its main-thread time): a set names image views and samplers, so it holds until one
    // of them is destroyed (forget_texture_sets: a spare image destroyed, the samplers made again).
    struct TextureSet {
        VkDescriptorSet set;
        VkDescriptorPool pool;
    };
    std::unordered_map<TextureSetKey, TextureSet, TextureSetHash> texture_sets;
    std::vector<VkDescriptorPool> texture_pools;  // (each kTextureSetsAPool sets, freeable one by one)
    static constexpr uint32_t kTextureSetsAPool = 1024, kTextureSetsKept = 4096;
    VkSampler efb_sampler = VK_NULL_HANDLE, efb_depth_sampler = VK_NULL_HANDLE;  // linear for colour, nearest for depth

    std::unordered_map<int32_t, Spare> textures;  // by id, with the usage they were made for
    std::vector<Spare> spares;
    host::ImageMemory image_memory;  // the textures' and copies' (obtain, make_ahead)
    std::map<uint32_t, Image> xfbs;  // by guest address
    // The picture the display shows (Renderer::set_shown): never handed out again or destroyed
    // as a spare, since the display draws it again under the menu and for a capture.
    VkImage shown = VK_NULL_HANDLE;
    // Frame buffers the CPU writes (a crash screen or debug print: pixels straight
    // into guest memory, the GPU stopped). Our copies to a frame buffer don't write guest memory,
    // so the memory a copy went to keeps what it held then unless the CPU writes it: its hash is
    // taken at the first copy (and again at the first after a look), and looked at again only
    // when copies to it have stopped for a while (cpu_wrote_xfb). Normal drawing costs nothing.
    struct XfbWatch {
        uint64_t hash = 0, copied_ns = 0;
        uint32_t bytes = 0;
        bool baseline = false, looked = false;
    };
    std::map<uint32_t, XfbWatch> xfb_watch;
    static uint64_t hash_memory(uint32_t address, uint32_t bytes) {  // (four lanes, as texture.cpp's)
        const uint8_t* p = rt::guest_ptr(0x80000000u | address);
        uint64_t h[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
        size_t i = 0;
        for (; i + 32 <= bytes; i += 32)
            for (int k = 0; k < 4; ++k) {
                uint64_t v;
                std::memcpy(&v, p + i + 8 * k, 8);
                h[k] = (h[k] ^ v) * 0x100000001B3ull;
            }
        for (; i < bytes; ++i) h[0] = (h[0] ^ p[i]) * 0x100000001B3ull;
        return h[0] ^ (h[1] << 1) ^ (h[2] << 2) ^ (h[3] << 3);
    }
    void watch_xfb(const gx::Copy& c) {
        const uint32_t address = c.dest & 0x01FFFFFFu;
        XfbWatch& w = xfb_watch[address];
        w.copied_ns = gx::now_ns();
        w.bytes = std::min(c.dest_width * c.dest_height * 2, gx::kMem1Size - std::min(address, gx::kMem1Size));
        if (!w.baseline || w.looked) w.hash = hash_memory(address, w.bytes), w.baseline = true, w.looked = false;
    }
    bool cpu_wrote_xfb(uint32_t address) {
        const auto it = xfb_watch.find(address & 0x01FFFFFFu);
        if (it == xfb_watch.end()) return false;
        XfbWatch& w = it->second;
        if (gx::now_ns() - w.copied_ns < 100'000'000ull) return false;  // copies still coming: the GPU's picture
        w.looked = true;
        return hash_memory(address & 0x01FFFFFFu, w.bytes) != w.hash;
    }

    // ---- a new scene's textures, made beside the drawing
    //
    // The first frame of a scene brings its textures at once, a stage's hundreds. Making their images
    // held the main thread up, in which it showed no picture. The recorder's thread does it as the
    // frame ends (make_ahead, by gx::set_make_textures), before the frame is handed over; the main
    // thread only records the copies. A few textures (an animation's, a movie's) are left to it,
    // which has the spare images.
    static constexpr size_t kAheadTextures = 16, kAheadBytes = size_t(4) << 20;  // from this many, or this much
    // What a texture's pixels need: all four channels; one, which all four are (I4, I8); or grey and alpha (IA4,
    // IA8). A quarter or half the memory to keep and to read for the same samples.
    enum class Texels : uint8_t { kColour, kGrey, kGreyAlpha };
    static constexpr VkFormat kTexelFormats[3] = {kColor, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM};
    static constexpr size_t kTexelBytes[3] = {4, 1, 2};
    static Texels texels_of(std::span<const uint8_t> rgba) {
        uint32_t coloured = 0, apart = 0;
        for (size_t at = 0; at < rgba.size() && !coloured;) {  // (a colour texture is known by its first pixels, mostly)
            for (const size_t end = std::min(rgba.size(), at + 1024); at < end; at += 4) {
                uint32_t p;
                std::memcpy(&p, rgba.data() + at, sizeof p);
                coloured |= (p ^ (p >> 8)) & 0xFFFFu, apart |= (p ^ (p >> 24)) & 0xFFu;  // (little-endian: red lowest)
            }
        }
        return coloured ? Texels::kColour : apart ? Texels::kGreyAlpha : Texels::kGrey;
    }
    static void put_texels(uint8_t* to, std::span<const uint8_t> rgba, Texels texels) {
        const uint8_t* const from = rgba.data();
        const size_t n = rgba.size() / 4;
        if (texels == Texels::kColour) std::memcpy(to, from, rgba.size());
        else if (texels == Texels::kGrey) for (size_t i = 0; i < n; ++i) to[i] = from[4 * i];
        else for (size_t i = 0; i < n; ++i) to[2 * i] = from[4 * i], to[2 * i + 1] = from[4 * i + 3];
    }
    // The bytes a texture takes in an upload buffer, four at a time (never more than its own).
    static VkDeviceSize texel_room(const gx::Texture& t, Texels texels) {
        return (t.rgba.size() / 4 * kTexelBytes[size_t(texels)] + 3) & ~VkDeviceSize{3};
    }
    // A grey image's view, read as the four channels it stands for.
    void grey_view(Image& im, Texels texels) const {
        if (texels == Texels::kColour) return;
        vkDestroyImageView(gpu.device, im.view, nullptr);
        im.view = VK_NULL_HANDLE;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = im.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = kTexelFormats[size_t(texels)];
        vci.components = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                          texels == Texels::kGrey ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_G};
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im.levels, 0, 1};
        check(vkCreateImageView(gpu.device, &vci, nullptr, &im.view), "vkCreateImageView");
    }
    struct Ahead;
    struct AheadHome {  // what the Aheads share: outlives the renderer while frames hold any
        std::mutex lock;
        std::set<Ahead*> live;
        std::vector<Buffer> buffers;  // no longer in use: the next one's, else freed by make_ahead
        std::vector<Image> images;    // of frames never drawn, and spares not wanted again: freed likewise
    };
    struct Ahead {
        std::shared_ptr<AheadHome> home;
        Buffer staging;
        std::vector<Image> images;        // one for each of the frame's textures; none once upload has them
        std::vector<VkDeviceSize> at;     // where in `staging` each one's texels are
        std::vector<Texels> texels;       // and how they lie there
        explicit Ahead(std::shared_ptr<AheadHome> h) : home(std::move(h)) {
            std::lock_guard l(home->lock);
            home->live.insert(this);
        }
        ~Ahead() {
            std::lock_guard l(home->lock);
            home->live.erase(this);
            if (staging.buffer) home->buffers.push_back(staging);
            home->images.insert(home->images.end(), images.begin(), images.end());
        }
        Ahead(const Ahead&) = delete;
        Ahead& operator=(const Ahead&) = delete;
    };
    std::shared_ptr<AheadHome> ahead_home = std::make_shared<AheadHome>();
    bool ahead_on = false;  // make_ahead is called
    // The recorder's thread.
    void make_ahead(gx::Frame& f) {
        const bool before = host::throw_lost(true);
        try {
            make_textures(f);
        } catch (const host::DeviceLost&) {  // (the main thread says it, at its next call; this frame isn't drawn)
        }
        host::throw_lost(before);
    }
    void make_textures(gx::Frame& f) {
        size_t total = 0;
        for (const gx::Texture& t : f.textures) total += t.rgba.size();
        const bool many = total && (f.textures.size() >= kAheadTextures || total >= kAheadBytes);
        std::vector<Buffer> buffers;
        std::vector<Image> images;
        {
            std::lock_guard l(ahead_home->lock);
            buffers.swap(ahead_home->buffers), images.swap(ahead_home->images);
        }
        for (Image& im : images) im.destroy(gpu);
        Buffer staging;
        for (Buffer& b : buffers) {
            if (many && !staging.buffer && b.size >= total) staging = b;
            else b.destroy(gpu);
        }
        if (!many) return;
        auto made = std::make_shared<Ahead>(ahead_home);
        made->staging = staging;
        if (!staging.buffer) made->staging = Buffer::host_visible(gpu, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        made->images.reserve(f.textures.size()), made->at.reserve(f.textures.size()), made->texels.reserve(f.textures.size());
        VkDeviceSize at = 0;
        for (gx::Texture& t : f.textures) {
            Image im;
            const Texels texels = texels_of(t.rgba);
            const VkFormat format = kTexelFormats[size_t(texels)];
            while (!Image::try_create(im, gpu, t.width, t.height, format, kUploaded, t.levels, VK_SAMPLE_COUNT_1_BIT, &image_memory) && halve(t)) {}
            if (!im.image) im = Image::create(gpu, t.width, t.height, format, kUploaded, t.levels, VK_SAMPLE_COUNT_1_BIT, &image_memory);
            made->images.push_back(im);
            grey_view(made->images.back(), texels);
            put_texels(static_cast<uint8_t*>(made->staging.mapped) + at, t.rgba, texels);
            made->at.push_back(at), made->texels.push_back(texels);
            at += texel_room(t, texels);
        }
        gx::recorder_stats().images_made.fetch_add(f.textures.size(), std::memory_order_relaxed);
        for (gx::Texture& t : f.textures) std::vector<uint8_t>().swap(t.rgba);
        f.made_textures = std::move(made);
    }
    // A texture pack's replacement there is no graphics memory for made half as large each way (its
    // largest level dropped, or shrunk where it has one alone): true if it was, never below the size of
    // the game's own.
    static bool halve(gx::Texture& t) {
        if (t.lod_shift <= 0 || t.width < 2 || t.height < 2) return false;
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) rt::log("texture packs: not enough graphics memory: replacements that don't fit are drawn smaller");
        const uint32_t w = t.width / 2, h = t.height / 2;
        if (t.levels > 1) {
            t.rgba.erase(t.rgba.begin(), t.rgba.begin() + std::ptrdiff_t(size_t{t.width} * t.height * 4));
            --t.levels;
        } else {
            std::vector<uint8_t> small(size_t{w} * h * 4);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                    for (uint32_t c = 0; c < 4; ++c) {
                        const uint8_t* p = t.rgba.data() + (size_t{y} * 2 * t.width + x * 2) * 4 + c;
                        small[(size_t{y} * w + x) * 4 + c] = uint8_t((p[0] + p[4] + p[size_t{t.width} * 4] + p[size_t{t.width} * 4 + 4] + 2) / 4);
                    }
            t.rgba.swap(small);
        }
        t.width = w, t.height = h, --t.lod_shift;
        return true;
    }
    // The spare images given back to the driver, but for the one shown: whether there were any.
    bool give_back_spares() {
        const size_t had = spares.size();
        std::erase_if(spares, [&](Spare& sp) {
            if (sp.image.image == shown) return false;
            forget_texture_sets(sp.image.view);
            sp.image.destroy(gpu);
            return true;
        });
        return spares.size() != had;
    }
    // An image of this size and use: a spare one if there is one. `texture`: the one it is for, made
    // smaller where there is no room for it (halve; its own width, height and levels are then the image's).
    Image obtain(uint32_t w, uint32_t h, uint32_t levels, VkImageUsageFlags usage, gx::Texture* texture = nullptr, Texels texels = Texels::kColour) {
        const VkFormat format = kTexelFormats[size_t(texels)];
        Image made;
        for (;;) {
            for (size_t i = 0; i < spares.size(); ++i) {
                const Image& im = spares[i].image;
                if (spares[i].usage == usage && im.width == w && im.height == h && im.levels == levels && im.format == format && im.image != shown) {
                    Image found = im;
                    spares[i] = spares.back();
                    spares.pop_back();
                    return found;
                }
            }
            if (Image::try_create(made, gpu, w, h, format, usage, levels, VK_SAMPLE_COUNT_1_BIT, &image_memory)) break;
            if (give_back_spares()) continue;
            if (texture && halve(*texture)) {
                w = texture->width, h = texture->height, levels = texture->levels;
                continue;
            }
            made = Image::create(gpu, w, h, format, usage, levels, VK_SAMPLE_COUNT_1_BIT, &image_memory);  // (stops the program if there still isn't)
            break;
        }
        grey_view(made, texels);
        gx::recorder_stats().images_made.fetch_add(1, std::memory_order_relaxed);
        return made;
    }
    // A frame's garbage, its fence passed: spare now. Old spares go.
    void recycle(Slot& s) {
        if (!s.ahead_staging.empty()) {
            std::lock_guard l(ahead_home->lock);
            ahead_home->buffers.insert(ahead_home->buffers.end(), s.ahead_staging.begin(), s.ahead_staging.end());
            s.ahead_staging.clear();
        }
        // The cap: at least a frame's worth of what comes back. A fight makes
        // ~75 EFB copies a frame, each replacing last frame's image; capping
        // below that destroyed images every frame only to make them again.
        const size_t cap = std::max(kMaxSpares, 2 * s.garbage.size());
        for (Spare& g : s.garbage) {
            g.since = frames;
            spares.push_back(g);
        }
        s.garbage.clear();
        std::erase_if(spares, [this](Spare& sp) {
            if (frames - sp.since <= kSpareFrames || sp.image.image == shown) return false;
            forget_texture_sets(sp.image.view);
            if (!ahead_on) {
                sp.image.destroy(gpu);
                return true;
            }
            std::lock_guard l(ahead_home->lock);  // (hundreds after a change of scene)
            ahead_home->images.push_back(sp.image);
            return true;
        });
        while (spares.size() > cap) {  // the oldest first
            const auto age = [this](const Spare& sp) { return sp.image.image == shown ? UINT64_MAX : sp.since; };  // (the shown one stays)
            auto oldest = std::min_element(spares.begin(), spares.end(), [&](const Spare& a, const Spare& b) { return age(a) < age(b); });
            forget_texture_sets(oldest->image.view);
            oldest->image.destroy(gpu);
            *oldest = spares.back();
            spares.pop_back();
        }
    }

    explicit Impl(host::Gpu& g, unsigned s) : gpu(g), scale(s), xscale(s) {}
    unsigned wanted_scale = 0;  // Renderer::request_scale: applied by the next render (0: none)

    void set_anisotropy(unsigned level) {
        const float a = std::clamp(float(level), 1.0f, gpu.max_anisotropy);
        if (a == anisotropy) return;
        vkDeviceWaitIdle(gpu.device);  // the samplers may be in use
        discard_held();  // (its recorded draws bind the sets and samplers about to go)
        forget_all_texture_sets();
        for (auto& [k, v] : samplers) vkDestroySampler(gpu.device, v, nullptr);
        samplers.clear();
        recent_samplers = {};
        anisotropy = a;
    }
    // state.glsl's FLAG_LOD_BIAS and the player's bias in quarters, 8 more: for a device whose samplers have none.
    uint32_t shader_lod_bias() const { return (1u | uint32_t(std::lround(lod_bias * 4.0f) + 8) << 1) << 16; }
    void set_lod_bias(float bias) {
        const float b = std::clamp(bias, -2.0f, 2.0f);
        if (b == lod_bias) return;
        vkDeviceWaitIdle(gpu.device);  // the samplers may be in use
        discard_held();  // (its recorded draws bind the sets and samplers about to go)
        forget_all_texture_sets();
        for (auto& [k, v] : samplers) vkDestroySampler(gpu.device, v, nullptr);
        samplers.clear();
        recent_samplers = {};
        lod_bias = b;
    }

    // ---- setup

    // An EFB depth image, and with a stencil its view of both aspects for drawing into (the
    // image's own view, of the depth alone, is the one copies sample).
    // `n` samples: a multisampled one's (drawn into, cleared; never sampled). Either is cleared
    // whole with vkCmdClearDepthStencilImage (made, rescaled): a transfer destination.
    // False where there isn't the memory for it.
    bool make_depth(Image& im, uint32_t w, uint32_t h, VkImageView& both, uint32_t n = 1) {
        both = VK_NULL_HANDLE;
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                        (n > 1 ? VkImageUsageFlags{0} : VkImageUsageFlags{VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!Image::try_create(im, gpu, w, h, depth_format, usage, 1, VkSampleCountFlagBits(n))) return false;
        if (stencil) {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = im.image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = depth_format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
            check(vkCreateImageView(gpu.device, &vci, nullptr, &both), "vkCreateImageView");
        }
        return true;
    }
    void destroy_depth(Image& im, VkImageView& both) {
        if (both) vkDestroyImageView(gpu.device, both, nullptr);
        both = VK_NULL_HANDLE;
        im.destroy(gpu);
    }
    VkImageAspectFlags depth_aspects() const { return VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VkImageAspectFlags{VK_IMAGE_ASPECT_STENCIL_BIT} : VkImageAspectFlags{0}); }

    void create() {
        dual = gpu.dual_src_blend && !std::getenv("BILLY_NO_DUAL_SOURCE");
        start_specialization();
        {
            VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
            check(vkCreateSemaphore(gpu.device, &si, nullptr, &cpu_timeline), "vkCreateSemaphore (timeline)");
            gx::set_ticket_wait(wait_ticket, this);
            if (const char* e = std::getenv("BILLY_AHEAD"); !e || *e != '0')  // (=0: all by the main thread, to compare)
                ahead_on = true, gx::set_make_textures([](void* me, gx::Frame& f) { static_cast<Impl*>(me)->make_ahead(f); }, this);
        }
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(gpu.physical, VK_FORMAT_D32_SFLOAT, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) depth_format = VK_FORMAT_X8_D24_UNORM_PACK32;
        if (!dual) {  // the constant alpha's second pass needs a stencil buffer
            for (VkFormat f : {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT}) {
                vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &fp);
                const VkFormatFeatureFlags want = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                if ((fp.optimalTilingFeatures & want) == want) {
                    depth_format = f, stencil = true;
                    break;
                }
            }
            VkPhysicalDeviceDepthStencilResolveProperties alone{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &alone};
            vkGetPhysicalDeviceProperties2(gpu.physical, &p2);
            // (BILLY_STENCIL_RESOLVE=1: as on a device that resolves the two together or not at all.)
            const char* e = std::getenv("BILLY_STENCIL_RESOLVE");
            depth_resolves_alone = alone.independentResolveNone && !(e && *e == '1');
        }
        gx::set_largest_texture(gpu.properties.limits.maxImageDimension2D);  // (texture packs' replacements)
        {  // the samples the EFB's colour, depth and stencil can all have
            const VkPhysicalDeviceLimits& l = gpu.properties.limits;
            VkSampleCountFlags counts = l.framebufferColorSampleCounts & l.framebufferDepthSampleCounts;
            if (stencil) counts &= l.framebufferStencilSampleCounts;
            VkImageFormatProperties ip;
            const auto format_counts = [&](VkFormat f, VkImageUsageFlags usage) {
                return vkGetPhysicalDeviceImageFormatProperties(gpu.physical, f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &ip) == VK_SUCCESS
                           ? ip.sampleCounts : VkSampleCountFlags{VK_SAMPLE_COUNT_1_BIT};
            };
            counts &= format_counts(kColor, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            counts &= format_counts(depth_format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            sample_counts = counts | VK_SAMPLE_COUNT_1_BIT;
            for (uint32_t c = 2; c <= 8; c *= 2)
                if (counts & c) max_samples = c;
            if (max_samples > 1 && !l.standardSampleLocations)  // (gx.frag's COVERAGE assumes them: a cut-out's edge a little off)
                rt::log("render: the GPU's sample locations aren't Vulkan's standard ones: alpha-tested edges are smoothed as if they were");
            samples = wanted_samples = supported_samples(wanted_samples);
            if (samples > 1) rt::log("render: %ux multisampling (the device has up to %ux)", samples, max_samples);
        }
        scale = xscale = fitting(scale);
        // Short of graphics memory (a high render resolution kept in the settings, another program holding
        // the card's): the game starts without multisampling, then at a lower resolution, instead of not
        // at all, at every start.
        EfbImages made;
        while (!make_efb(made, kEfbWidth * xscale, kEfbHeight * scale, samples)) {
            if (scale == 1 && samples == 1) host::check(VK_ERROR_OUT_OF_DEVICE_MEMORY, "vkAllocateMemory (the EFB)");
            if (!refused.scale) refused = {scale, xscale, samples}, short_of = scale;
            if (samples > 1) samples = wanted_samples = 1;
            else xscale = --scale;
            rt::log("render: not enough graphics memory: %ux, multisampling %ux", scale, samples);
        }
        efb = made.color, efb_depth = made.depth, efb_depth_rt = made.depth_rt;
        efb_ms = made.color_ms, efb_depth_ms = made.depth_ms, efb_depth_ms_rt = made.depth_ms_rt;
        white = Image::create(gpu, 1, 1, kColor, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        {
            uint32_t qn = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &qn, nullptr);
            std::vector<VkQueueFamilyProperties> qs(qn);
            vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &qn, qs.data());
            const uint32_t bits = gpu.family < qn ? qs[gpu.family].timestampValidBits : 0;
            if (bits && gpu.properties.limits.timestampPeriod > 0) {
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qi.queryCount = 2 * kMaxSlots + 4;  // two a slot, and two for each of the slots pictures between frames use
                check(vkCreateQueryPool(gpu.device, &qi, nullptr, &timestamps), "vkCreateQueryPool");
                ns_per_tick = gpu.properties.limits.timestampPeriod;
                tick_mask = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
            }
        }
        for (Slot* each : {&slots[0], &slots[1], &slots[2], &between[0], &between[1]}) {
            Slot& s = *each;
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pci.queueFamilyIndex = gpu.family;
            check(vkCreateCommandPool(gpu.device, &pci, nullptr, &s.pool), "vkCreateCommandPool");
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = s.pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            check(vkAllocateCommandBuffers(gpu.device, &cai, &s.cmd), "vkAllocateCommandBuffers");
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            check(vkCreateFence(gpu.device, &fi, nullptr, &s.fence), "vkCreateFence");
            const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
                                                  {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 * 4096 + 256},
                                                  {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4}};
            VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            dpi.maxSets = 4096 + 260;
            dpi.poolSizeCount = 3;
            dpi.pPoolSizes = sizes;
            check(vkCreateDescriptorPool(gpu.device, &dpi, nullptr, &s.descriptors), "vkCreateDescriptorPool");
        }
        gx_vert = module(gpu.device, kGxVert, sizeof kGxVert);
        // The TEV's modules: with dual-source blending, their second output is the blend's second source.
        // `centroid`: for multisampled draws (with_centroid); the cover modules are only ever that.
        const auto tev = [&](const uint32_t* code, size_t bytes, bool early_tests, bool centroid = false) {
            std::vector<uint32_t> spv = early_tests ? with_early_tests(code, bytes) : std::vector<uint32_t>(code, code + bytes / 4);
            if (dual) spv = with_second_output(std::move(spv));
            if (centroid) spv = with_centroid(std::move(spv));
            return module(gpu.device, spv.data(), spv.size() * 4);
        };
        gx_frag = tev(kGxFrag, sizeof kGxFrag, false);
        gx_frag_depth = tev(kGxFragDepth, sizeof kGxFragDepth, false);
        static constexpr struct {
            const uint32_t* code;
            size_t bytes;
        } kStages[16] = {{kGxFragStages1, sizeof kGxFragStages1}, {kGxFragStages2, sizeof kGxFragStages2}, {kGxFragStages3, sizeof kGxFragStages3}, {kGxFragStages4, sizeof kGxFragStages4}, {kGxFragStages5, sizeof kGxFragStages5}, {kGxFragStages6, sizeof kGxFragStages6}, {kGxFragStages7, sizeof kGxFragStages7}, {kGxFragStages8, sizeof kGxFragStages8}, {kGxFragStages9, sizeof kGxFragStages9}, {kGxFragStages10, sizeof kGxFragStages10}, {kGxFragStages11, sizeof kGxFragStages11}, {kGxFragStages12, sizeof kGxFragStages12}, {kGxFragStages13, sizeof kGxFragStages13}, {kGxFragStages14, sizeof kGxFragStages14}, {kGxFragStages15, sizeof kGxFragStages15}, {kGxFragStages16, sizeof kGxFragStages16}};
        for (unsigned i = 0; i < 16; ++i) gx_frag_stages[i] = tev(kStages[i].code, kStages[i].bytes, false);
        gx_frag_early = tev(kGxFrag, sizeof kGxFrag, true);
        gx_frag_ms = tev(kGxFrag, sizeof kGxFrag, false, true);
        gx_frag_depth_ms = tev(kGxFragDepth, sizeof kGxFragDepth, false, true);
        gx_frag_early_ms = tev(kGxFrag, sizeof kGxFrag, true, true);
        for (unsigned i = 0; i < 16; ++i) {
            gx_frag_stages_ms[i] = tev(kStages[i].code, kStages[i].bytes, false, true);
            gx_frag_stages_early_ms[i] = tev(kStages[i].code, kStages[i].bytes, true, true);
        }
        gx_frag_cover = tev(kGxFragCoverage, sizeof kGxFragCoverage, false, true);
        gx_frag_cover_early = tev(kGxFragCoverage, sizeof kGxFragCoverage, true, true);
        static constexpr struct {
            const uint32_t* code;
            size_t bytes;
        } kCover[kCoverStages] = {{kGxFragCoverStages1, sizeof kGxFragCoverStages1}, {kGxFragCoverStages2, sizeof kGxFragCoverStages2},
                                  {kGxFragCoverStages3, sizeof kGxFragCoverStages3}, {kGxFragCoverStages4, sizeof kGxFragCoverStages4}};
        for (unsigned i = 0; i < kCoverStages; ++i) {
            gx_frag_cover_stages[i] = tev(kCover[i].code, kCover[i].bytes, false, true);
            gx_frag_cover_stages_early[i] = tev(kCover[i].code, kCover[i].bytes, true, true);
        }
        for (unsigned i = 0; i < 16; ++i) gx_frag_stages_early[i] = tev(kStages[i].code, kStages[i].bytes, true);
        fs_vert = module(gpu.device, kFullscreenVert, sizeof kFullscreenVert);
        clear_frag = module(gpu.device, kClearFrag, sizeof kClearFrag);
        copy_frag = module(gpu.device, kCopyFrag, sizeof kCopyFrag);
        // Layouts.
        // The states, and the draw's constants (gx::DrawConstants) at an offset each draw gives.
        const VkDescriptorSetLayoutBinding b0[2] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 2;
        li.pBindings = b0;
        check(vkCreateDescriptorSetLayout(gpu.device, &li, nullptr, &states_layout), "vkCreateDescriptorSetLayout");
        li.bindingCount = 1;
        VkDescriptorSetLayoutBinding b1{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        li.pBindings = &b1;
        check(vkCreateDescriptorSetLayout(gpu.device, &li, nullptr, &textures_layout), "vkCreateDescriptorSetLayout");
        VkDescriptorSetLayoutBinding b2{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        li.pBindings = &b2;
        check(vkCreateDescriptorSetLayout(gpu.device, &li, nullptr, &copy_set_layout), "vkCreateDescriptorSetLayout");
        const VkDescriptorSetLayout gx_sets[] = {states_layout, textures_layout};
        VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 2;
        pli.pSetLayouts = gx_sets;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        check(vkCreatePipelineLayout(gpu.device, &pli, nullptr, &gx_layout), "vkCreatePipelineLayout");
        VkPushConstantRange fpr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FullscreenPush)};
        pli.setLayoutCount = 0;
        pli.pPushConstantRanges = &fpr;
        check(vkCreatePipelineLayout(gpu.device, &pli, nullptr, &clear_layout), "vkCreatePipelineLayout");
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &copy_set_layout;
        check(vkCreatePipelineLayout(gpu.device, &pli, nullptr, &copy_layout), "vkCreatePipelineLayout");
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &efb_sampler), "vkCreateSampler");
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;  // depth: many GPUs can't filter D32
        check(vkCreateSampler(gpu.device, &sci, nullptr, &efb_depth_sampler), "vkCreateSampler");
        // First use: the EFB in GENERAL, cleared; the white texture filled.
        one_time([&](VkCommandBuffer cmd) {
            host::transition(cmd, efb.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            host::transition(cmd, efb_depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, depth_aspects());
            host::transition(cmd, white.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkClearColorValue black{{0, 0, 0, 1}}, one{{1, 1, 1, 1}};
            const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, efb.image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &all);
            vkCmdClearColorImage(cmd, white.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &one, 1, &all);
            const VkClearDepthStencilValue far{1.0f, 0};
            const VkImageSubresourceRange d{depth_aspects(), 0, 1, 0, 1};
            vkCmdClearDepthStencilImage(cmd, efb_depth.image, VK_IMAGE_LAYOUT_GENERAL, &far, 1, &d);
            host::transition(cmd, white.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            clear_samples(cmd, efb_ms, efb_depth_ms, &black);
        });
        start_warmup();
    }

    template <class F>
    void one_time(F&& record) {
        Slot& s = slots[0];
        host::wait_fences(gpu, 1, &s.fence, "a frame's drawing");
        check(vkResetFences(gpu.device, 1, &s.fence), "vkResetFences");
        check(vkResetCommandBuffer(s.cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(s.cmd, &bi), "vkBeginCommandBuffer");
        record(s.cmd);
        check(vkEndCommandBuffer(s.cmd), "vkEndCommandBuffer");
        submit(s);
    }

    bool lose_device = false;  // (Renderer::lose_device)
    void submit(Slot& s) { submit(s.cmd, s.fence); }
    // `ticket`: the value cpu_timeline takes when the GPU has done this (and all before it); 0: none.
    void submit(VkCommandBuffer cmd, VkFence fence, uint64_t ticket = 0) {
        finish_writing();
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = cmd;
        VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        signal.semaphore = cpu_timeline;
        signal.value = ticket;
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbi;
        if (ticket) si.signalSemaphoreInfoCount = 1, si.pSignalSemaphoreInfos = &signal;
        host::queue_submit(gpu, si, fence, [this] { (void)give_back_spares(); });
        if (lose_device) [[unlikely]] lose_device = false, check(VK_ERROR_DEVICE_LOST, "vkQueueSubmit2");
    }

    VkPipeline make_pipeline(VkShaderModule vs, VkShaderModule fs, VkPipelineLayout layout, bool vertices, VkPrimitiveTopology topology,
                             const VkPipelineColorBlendAttachmentState& blend, bool depth, bool depth_dynamic, int logic_op = -1,
                             bool line_width_dynamic = false, const VkSpecializationInfo* fs_constants = nullptr,
                             uint8_t vertex_layout = gx::kLayoutFull, bool blend_dynamic = false, bool depth_clamp = false,
                             uint32_t samples_here = 1, VkFormat color_format = kColor) {
        const VkPipelineShaderStageCreateInfo stages[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", fs_constants}};
        VkVertexInputBindingDescription binds[2] = {{0, sizeof(gx::Vertex), VK_VERTEX_INPUT_RATE_VERTEX},
                                                    {1, 0, VK_VERTEX_INPUT_RATE_VERTEX}};  // binding 1: zeros, stride 0
        std::vector<VkVertexInputAttributeDescription> attrs = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::Vertex, pos)},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::Vertex, normal)},
            {2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::Vertex, tangent)},
            {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::Vertex, binormal)},
            {4, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(gx::Vertex, color0)},
            {5, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(gx::Vertex, color1)},
        };
        for (uint32_t i = 0; i < 8; ++i)
            attrs.push_back({6 + i, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(gx::Vertex, uv) + 8 * i)});
        attrs.push_back({14, 0, VK_FORMAT_R32G32B32_UINT, offsetof(gx::Vertex, matrices)});
        // gx::SmallVertex and gx::TinyVertex: what they lack reads zeros.
        const auto compact = [&]<class V>(const V*) {
            constexpr uint32_t uvs = uint32_t(std::extent_v<decltype(V::uv)>);
            binds[0].stride = sizeof(V);
            attrs = {
                {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(V, pos)},
                {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(V, normal)},
                {2, 1, VK_FORMAT_R32G32B32_SFLOAT, 0},
                {3, 1, VK_FORMAT_R32G32B32_SFLOAT, 0},
                {4, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(V, color0)},
                {5, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(V, color1)},
            };
            for (uint32_t i = 0; i < uvs; ++i) attrs.push_back({6 + i, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(V, uv) + 8 * i)});
            for (uint32_t i = uvs; i < 8; ++i) attrs.push_back({6 + i, 1, VK_FORMAT_R32G32_SFLOAT, 0});
            attrs.push_back({14, 0, VK_FORMAT_R32G32B32_UINT, offsetof(V, matrices)});
        };
        if (vertex_layout == gx::kLayoutSmall) compact(static_cast<const gx::SmallVertex*>(nullptr));
        else if (vertex_layout == gx::kLayoutTiny) compact(static_cast<const gx::TinyVertex*>(nullptr));
        if (vertex_layout == gx::kLayoutGround) {
            // gx::GroundVertex, colour 1 being colour 0; the rest is the draw's (GroundConstants, one an
            // instance: each ground draw is drawn as instance n of one).
            binds[0].stride = sizeof(gx::GroundVertex);
            binds[1] = {1, sizeof(GroundConstants), VK_VERTEX_INPUT_RATE_INSTANCE};
            attrs = {
                {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::GroundVertex, pos)},
                {1, 1, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GroundConstants, normal)},
                {2, 1, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GroundConstants, zeros)},
                {3, 1, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GroundConstants, zeros)},
                {4, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(gx::GroundVertex, color0)},
                {5, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(gx::GroundVertex, color0)},
                {6, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(gx::GroundVertex, uv)},
            };
            for (uint32_t i = 1; i < 8; ++i) attrs.push_back({6 + i, 1, VK_FORMAT_R32G32_SFLOAT, offsetof(GroundConstants, zeros)});
            attrs.push_back({14, 1, VK_FORMAT_R32G32B32_UINT, offsetof(GroundConstants, matrices)});
        }
        if (vertex_layout == gx::kLayoutLit) {  // gx::LitVertex: the same but for the normal, which it has
            binds[0].stride = sizeof(gx::LitVertex);
            binds[1] = {1, sizeof(GroundConstants), VK_VERTEX_INPUT_RATE_INSTANCE};
            attrs = {
                {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::LitVertex, pos)},
                {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(gx::LitVertex, normal)},
                {2, 1, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GroundConstants, zeros)},
                {3, 1, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GroundConstants, zeros)},
                {4, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(gx::LitVertex, color0)},
                {5, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(gx::LitVertex, color0)},
                {6, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(gx::LitVertex, uv)},
            };
            for (uint32_t i = 1; i < 8; ++i) attrs.push_back({6 + i, 1, VK_FORMAT_R32G32_SFLOAT, offsetof(GroundConstants, zeros)});
            attrs.push_back({14, 1, VK_FORMAT_R32G32B32_UINT, offsetof(GroundConstants, matrices)});
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        if (vertices) {
            vi.vertexBindingDescriptionCount = vertex_layout != gx::kLayoutFull ? 2 : 1;
            vi.pVertexBindingDescriptions = binds;
            vi.vertexAttributeDescriptionCount = uint32_t(attrs.size());
            vi.pVertexAttributeDescriptions = attrs.data();
        }
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topology;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;
        rs.depthClampEnable = depth_clamp;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VkSampleCountFlagBits(samples_here);
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = depth;
        ds.depthWriteEnable = depth;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &blend;
        if (logic_op >= 0) {
            cb.logicOpEnable = VK_TRUE;
            cb.logicOp = VkLogicOp(logic_op);  // GX numbers its logic ops as Vulkan does
        }
        std::vector<VkDynamicState> dyn = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        if (line_width_dynamic) dyn.push_back(VK_DYNAMIC_STATE_LINE_WIDTH);
        if (blend_dynamic) {
            dyn.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT);
            dyn.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT);
            dyn.push_back(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
            if (gpu.dynamic_logic) {
                dyn.push_back(VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT);
                dyn.push_back(VK_DYNAMIC_STATE_LOGIC_OP_EXT);
            }
        }
        if (depth_dynamic) {  // the GX pipelines
            dyn.insert(dyn.end(), {VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                   VK_DYNAMIC_STATE_DEPTH_COMPARE_OP});
            dyn.push_back(VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY);  // list or strip (Vulkan 1.3: within the class)
            if (stencil)  // (set_stencil: the constant alpha's marks)
                dyn.insert(dyn.end(), {VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                       VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK});
        }
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = uint32_t(dyn.size());
        dy.pDynamicStates = dyn.data();
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &color_format;
        ri.depthAttachmentFormat = depth ? depth_format : VK_FORMAT_UNDEFINED;
        ri.stencilAttachmentFormat = depth && stencil ? depth_format : VK_FORMAT_UNDEFINED;
        VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        pci.stageCount = 2;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pDepthStencilState = &ds;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &dy;
        pci.layout = layout;
        VkPipeline p;
        const VkResult made = vkCreateGraphicsPipelines(gpu.device, pipeline_cache, 1, &pci, nullptr, &p);
        if (tl_compile_worker && (made == VK_ERROR_OUT_OF_HOST_MEMORY || made == VK_ERROR_OUT_OF_DEVICE_MEMORY)) {
            static std::atomic<bool> said{false};
            if (!said.exchange(true)) rt::log("render: no memory for a pipeline just now: the general one draws in its place");
            return VK_NULL_HANDLE;
        }
        check(made, "vkCreateGraphicsPipelines");
        return p;
    }

    // The blend state for a key, and its logic op (-1: none, or approximated
    // by blending where the GPU has no logic ops).
    VkPipelineColorBlendAttachmentState blend_for(const gx::PipelineKey& k, int& logic) const {
        VkPipelineColorBlendAttachmentState b{};
        b.blendEnable = k.blend;
        b.srcColorBlendFactor = VkBlendFactor(k.src);
        b.dstColorBlendFactor = VkBlendFactor(k.dst);
        b.colorBlendOp = VkBlendOp(k.op);
        b.srcAlphaBlendFactor = VkBlendFactor(k.src_alpha);
        b.dstAlphaBlendFactor = VkBlendFactor(k.dst_alpha);
        b.alphaBlendOp = VkBlendOp(k.op_alpha);
        b.colorWriteMask = k.write_mask;
        logic = -1;
        if (k.logic) {
            const unsigned op = k.logic - 1u;
            if (gpu.logic_op) {
                logic = int(op);
                b.blendEnable = VK_FALSE;
            } else {
                static bool said = false;
                approximated(said, "logic ops are approximated with blending: this GPU has none");
                const LogicBlend& l = kLogicBlend[op];
                b.blendEnable = l.blend;
                b.srcColorBlendFactor = b.srcAlphaBlendFactor = l.src;
                b.dstColorBlendFactor = b.dstAlphaBlendFactor = l.dst;
                b.colorBlendOp = b.alphaBlendOp = l.subtract ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD;
            }
        }
        return b;
    }

    // With dynamic blend state (Gpu::dynamic_blend), the part of a key that
    // still needs a pipeline of its own: the blend (and the logic op, where
    // it's dynamic too or only approximated by blending) is set per draw.
    // Without depth clamping, GX's clipping turned off is drawn clipped all the same (the
    // nearest the GPU comes: a vertex can't be moved without changing what's between).
    gx::PipelineKey base_key(gx::PipelineKey k) const {
        if (!gpu.depth_clamp) k.no_clip = 0;
        if (!gpu.dynamic_blend) return k;
        k.blend = k.src = k.dst = k.src_alpha = k.dst_alpha = k.op = k.op_alpha = 0;
        k.write_mask = 0xF;
        if (!gpu.logic_op || gpu.dynamic_logic) k.logic = 0;
        return k;
    }
    // Set a draw's blend state on the command buffer (dynamic blend only).
    void set_dynamic_blend(VkCommandBuffer cmd, const gx::PipelineKey& k) {
        int logic;
        const VkPipelineColorBlendAttachmentState b = blend_for(k, logic);
        const VkBool32 enable = b.blendEnable;
        vkCmdSetColorBlendEnableEXT(cmd, 0, 1, &enable);
        const VkColorBlendEquationEXT eq{b.srcColorBlendFactor, b.dstColorBlendFactor, b.colorBlendOp,
                                         b.srcAlphaBlendFactor, b.dstAlphaBlendFactor, b.alphaBlendOp};
        vkCmdSetColorBlendEquationEXT(cmd, 0, 1, &eq);
        const VkColorComponentFlags mask = b.colorWriteMask;
        vkCmdSetColorWriteMaskEXT(cmd, 0, 1, &mask);
        if (gpu.dynamic_logic) {
            vkCmdSetLogicOpEnableEXT(cmd, logic >= 0);
            if (logic >= 0) vkCmdSetLogicOpEXT(cmd, VkLogicOp(logic));
        }
    }

    // A GX pipeline: the ubershader's, or specialised to `shape`, drawing `n` samples a pixel (thread-safe).
    VkPipeline build_gx(const gx::PipelineKey& k, const gx::ShapeWords* shape, uint32_t flags, uint32_t n) {
        int logic;
        VkPipelineColorBlendAttachmentState b = blend_for(k, logic);
        if (gpu.dynamic_blend && gpu.dynamic_logic) logic = 0;  // logic op enable and op are dynamic: any value
        static constexpr VkPrimitiveTopology kTopology[3] = {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                              VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
        // Specialisation: constants 1-71 are the shape's words, 72 the draw's out_flags (constant
        // 0, the switch, is fixed on in the specialised modules; an entry for it is ignored), 73 the
        // samples (the cover modules').
        constexpr uint32_t kCount = 2 + gx::kShapeWords;
        uint32_t values[kCount + 1];
        VkSpecializationMapEntry entries[kCount + 1];
        VkSpecializationInfo info{};
        if (shape) {
            values[0] = 1;
            for (uint32_t i = 0; i < gx::kShapeWords; ++i) values[1 + i] = (*shape)[i];
            values[kCount - 1] = flags;
            for (uint32_t i = 0; i < kCount; ++i) entries[i] = {i, uint32_t(i * sizeof(uint32_t)), sizeof(uint32_t)};
            info = {kCount, entries, sizeof values, values};
        }
        // Multisampled, a draw whose alpha test can fail (by its shape; the ubershader's, any) makes
        // the test for each sample (gx.frag's COVERAGE): a cut-out's edges smoothed as a polygon's,
        // the TEV still run once a pixel. Z-texture depth writers (rare) keep the plain test.
        const auto test_passes = [](uint32_t f3) {  // BP 0xF3 bits 16-23 (recorder.cpp's alpha_test_passes)
            const uint32_t a = f3 & 7, c = (f3 >> 3) & 7;  // 7 always, 0 never
            switch ((f3 >> 6) & 3) {
                case 0: return a == 7 && c == 7;
                case 1: return a == 7 || c == 7;
                case 2: return (a == 7 && c == 0) || (a == 0 && c == 7);
                default: return (a == 7 && c == 7) || (a == 0 && c == 0);
            }
        };
        const bool early = k.depth_out == 2;
        const bool cover = n > 1 && k.depth_out != 1 && (k.depth_out == 0 || early_cover()) && (!shape || !test_passes((*shape)[gx::kShapeWords - 2]));
        if (cover) {
            values[kCount] = n;
            entries[kCount] = {73, uint32_t(kCount * sizeof(uint32_t)), sizeof(uint32_t)};
            info = shape ? VkSpecializationInfo{kCount + 1, entries, sizeof values, values} : VkSpecializationInfo{1, entries + kCount, sizeof values, values};
        }
        const unsigned stages = shape ? (((*shape)[0] >> 10) & 15) : 0;  // (less one)
        const VkShaderModule fs = cover ? shape && stages < kCoverStages ? (early ? gx_frag_cover_stages_early : gx_frag_cover_stages)[stages]
                                                                         : early ? gx_frag_cover_early : gx_frag_cover
                                  : n > 1 ? shape ? (early ? gx_frag_stages_early_ms : gx_frag_stages_ms)[stages]
                                            : k.depth_out == 1 ? gx_frag_depth_ms : early ? gx_frag_early_ms : gx_frag_ms
                                  : shape ? (early ? gx_frag_stages_early : gx_frag_stages)[stages]
                                  : k.depth_out == 1 ? gx_frag_depth : early ? gx_frag_early : gx_frag;
        return make_pipeline(gx_vert, fs, gx_layout, true, kTopology[k.topology], b, true, true, logic,
                             k.topology == 1 && gpu.wide_lines, shape || cover ? &info : nullptr, k.small_vertices, gpu.dynamic_blend,
                             k.no_clip != 0, n);
    }

    // pipelines.keys records: a kind byte (0 the ubershader's, 1 specialised),
    // the key, and for 1 the shape's words and the out_flags.
    static constexpr char kKeysMagic[8] = {'P', 'O', 'P', 'K', 'E', 'Y', 'S', '2'};
    static constexpr size_t kKeysHeader = sizeof kKeysMagic + 8;
    void remember(bool uber, const gx::PipelineKey& k, uint32_t shape, uint32_t flags = 0) {
        if (keys_path.empty()) return;
        std::lock_guard lock(spec_lock);
        keys_waiting.store(true, std::memory_order_relaxed);
        keys_new.push_back(uber ? 0 : 1);
        const auto* kb = reinterpret_cast<const uint8_t*>(&k);
        keys_new.insert(keys_new.end(), kb, kb + sizeof k);
        if (!uber) {
            const gx::ShapeWords w = gx::shape_words(shape);
            const auto* wb = reinterpret_cast<const uint8_t*>(w.data());
            keys_new.insert(keys_new.end(), wb, wb + sizeof w);
            const auto* fb = reinterpret_cast<const uint8_t*>(&flags);
            keys_new.insert(keys_new.end(), fb, fb + sizeof flags);
        }
    }
    // Queue every remembered pipeline (records after the header).
    void queue_remembered(const uint8_t* p, size_t n, std::deque<Job>& uber, std::deque<Job>& spec) {
        const size_t one = 1 + sizeof(gx::PipelineKey);
        while (n >= one) {
            const uint8_t kind = p[0];
            gx::PipelineKey k;
            std::memcpy(&k, p + 1, sizeof k);
            // A record cut short (the program stopped, or the disk full, mid-append) puts every one
            // appended after it out of step: its fields would index the tables here (kTopology,
            // kLogicBlend, the vertex layouts) and reach Vulkan as invalid enums. Stop there.
            const auto factor = [](uint8_t f) { return f <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; };
            if (k.topology >= 3 || k.blend > 1 || !factor(k.src) || !factor(k.dst) || !factor(k.src_alpha) || !factor(k.dst_alpha) ||
                k.op > VK_BLEND_OP_MAX || k.op_alpha > VK_BLEND_OP_MAX || k.write_mask > 15 || k.logic > 16 || k.depth_out > 2 ||
                k.small_vertices >= gx::kLayouts || k.no_clip > 1)
                return;
            k = base_key(k);
            const auto src1 = [](uint8_t f) { return f >= VK_BLEND_FACTOR_SRC1_COLOR && f <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; };
            if (!dual && (src1(k.src) || src1(k.dst))) k.src = k.dst = VK_BLEND_FACTOR_ONE;  // (remembered on a GPU with dual-source blending: not buildable here)
            if (kind == 0) {
                if (uber_requested.insert({k, samples}).second) uber.push_back({true, {k, 0, 0, samples}});
                p += one, n -= one;
            } else if (kind == 1 && n >= one + sizeof(gx::ShapeWords) + 4) {
                gx::ShapeWords w;
                uint32_t flags;
                std::memcpy(w.data(), p + one, sizeof w);
                std::memcpy(&flags, p + one + sizeof w, 4);
                const SpecKey key{k, gx::intern_shape(w), flags, samples};
                if (k.depth_out != 1 && requested.insert(key).second) spec.push_back({false, key});
                p += one + sizeof w + 4, n -= one + sizeof w + 4;
            } else {
                return;  // damaged: keep what was read
            }
        }
    }
    static bool keys_header_ok(const uint8_t* p, size_t n) {
        uint32_t key_size, words;
        if (n < kKeysHeader || std::memcmp(p, kKeysMagic, sizeof kKeysMagic) != 0) return false;
        std::memcpy(&key_size, p + 8, 4);
        std::memcpy(&words, p + 12, 4);
        return key_size == sizeof(gx::PipelineKey) && words == gx::kShapeWords;
    }

    // Start-up: the workers, then everything remembered queued for them (the
    // ubershader's pipelines first: draws need them; then the shapes).
    void start_warmup() {
        if (specialize == Specialize::kOff) return;
        keys_path = host::user_folder() / "pipelines.keys";
        std::deque<Job> uber, spec;
        if (keys_header_ok(kPipelineSeed, sizeof kPipelineSeed))
            queue_remembered(kPipelineSeed + kKeysHeader, sizeof kPipelineSeed - kKeysHeader, uber, spec);
        std::vector<uint8_t> file;
        if (FILE* f = rt::open_file(keys_path, "rb")) {
            uint8_t buf[65536];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) file.insert(file.end(), buf, buf + n);
            std::fclose(f);
        }
        if (keys_header_ok(file.data(), file.size())) {
            queue_remembered(file.data() + kKeysHeader, file.size() - kKeysHeader, uber, spec);
        } else {  // none yet, or from another build: start it again
            std::error_code ec;
            std::filesystem::remove(keys_path, ec);
            std::lock_guard lock(spec_lock);
            keys_waiting.store(true, std::memory_order_relaxed);
            keys_new.assign(kKeysMagic, kKeysMagic + sizeof kKeysMagic);
            const uint32_t key_size = sizeof(gx::PipelineKey), words = gx::kShapeWords;
            keys_new.insert(keys_new.end(), reinterpret_cast<const uint8_t*>(&key_size), reinterpret_cast<const uint8_t*>(&key_size) + 4);
            keys_new.insert(keys_new.end(), reinterpret_cast<const uint8_t*>(&words), reinterpret_cast<const uint8_t*>(&words) + 4);
        }
        if (gpu.dynamic_blend) {
            // Blend states are set per draw: the few pipelines left (each
            // topology, depth-writing or not, either vertex layout) are all
            // built now, so no draw ever waits for one.
            for (uint8_t topology = 0; topology < 3; ++topology)
                for (uint8_t depth_out = 0; depth_out < 3; ++depth_out)
                    for (uint8_t small = 0; small < gx::kLayouts; ++small)
                        for (uint8_t no_clip = 0; no_clip < 2; ++no_clip) {
                            gx::PipelineKey k{};
                            k.topology = topology, k.depth_out = depth_out, k.small_vertices = small, k.no_clip = no_clip;
                            k = base_key(k);
                            if (uber_requested.insert({k, samples}).second) uber.push_back({true, {k, 0, 0, samples}});
                        }
        }
        rt::log("pipelines: %llu of the ubershader's and %llu specialised remembered, compiling as the game starts",
                static_cast<unsigned long long>(uber.size()), static_cast<unsigned long long>(spec.size()));
        if (specialize == Specialize::kSync) {  // BILLY_SPECIALIZE_SYNC (the tests): each when first drawn, as before
            uber_requested.clear();
            requested.clear();
            return;
        }
        // The ubershader's now, before the first frame (a draw can't do without
        // one): a dozen or so, milliseconds each from the driver's cache after
        // the first run. The specialised ones go to the workers.
        const auto t0 = std::chrono::steady_clock::now();
        for (const Job& j : uber) pipelines[{j.key.k, j.key.samples}] = build_gx(j.key.k, nullptr, 0, j.key.samples);
        if (!uber.empty())
            rt::log("pipelines: the ubershader's %llu built in %.0f ms before the first frame", static_cast<unsigned long long>(uber.size()),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        {
            std::lock_guard lock(spec_lock);
            spec_queue.insert(spec_queue.end(), spec.begin(), spec.end());
        }
        spec_wake.notify_all();
    }

    // The pipeline for a draw: specialised if ready, else the ubershader's
    // while a worker compiles it.
    // The last draw's answer, reused while nothing new was made: most draws
    // share their neighbour's pipeline, and the maps compare whole keys.
    struct LastPipeline {
        gx::PipelineKey raw{};
        uint32_t shape = ~0u;
        uint32_t flags = 0;
        uint64_t version = ~0ull;
        VkPipeline p = VK_NULL_HANDLE;
        bool specialized = false;
    } last_pipeline;
    uint64_t pipelines_version = 0;  // bumped whenever a pipeline is added to either map

    // flags: the draw's pc.flags (DrawBlend::flags).
    VkPipeline gx_pipeline(const gx::PipelineKey& raw, uint32_t shape, uint32_t flags) {
        LastPipeline& lp = last_pipeline;
        if (lp.version == pipelines_version && lp.shape == shape && lp.flags == flags && same_bytes(lp.raw, raw) &&
            specialize_on == lp_specialize_on) {
            ++draws_total;
            if (lp.specialized) ++draws_specialized;
            return lp.p;
        }
        const uint64_t specialized_before = draws_specialized;
        VkPipeline p = gx_pipeline_lookup(raw, shape, flags);
        lp = {raw, shape, flags, pipelines_version, p, draws_specialized != specialized_before};
        lp_specialize_on = specialize_on;
        return p;
    }
    bool lp_specialize_on = true;

    VkPipeline gx_pipeline_lookup(const gx::PipelineKey& raw, uint32_t shape, uint32_t draw_flags) {
        ++draws_total;
        const gx::PipelineKey k = base_key(raw);
        if (specialize != Specialize::kOff && specialize_on && k.depth_out != 1) {  // depth-writing draws (rare) keep the ubershader
            const uint32_t flags = out_flags(draw_flags, out_of(shape));
            const SpecKey key{k, shape, flags, samples};
            if (auto it = specialized.find(key); it != specialized.end()) {
                ++draws_specialized;
                return it->second;
            }
            if (specialize == Specialize::kSync) {
                const gx::ShapeWords w = gx::shape_words(shape);
                ++draws_specialized;
                if (requested.insert(key).second) remember(false, raw, shape, flags);
                ++pipelines_version;
                return specialized[key] = build_gx(k, &w, flags, samples);
            }
            if (requested.insert(key).second) {
                remember(false, raw, shape, flags);
                std::lock_guard lock(spec_lock);
                spec_urgent.push_back(key);  // new and on screen now: ahead of the queue
                promoted.insert(key);
                spec_wake.notify_one();
            } else if (promoted.insert(key).second) {  // queued (remembered), not ready yet: needed now
                std::lock_guard lock(spec_lock);
                spec_urgent.push_back(key);
                spec_wake.notify_one();
            }
        }
        auto& p = pipelines[{k, samples}];
        if (!p) {
            take_done();  // a worker may have just finished it
            if (!p) {     // new to every run so far (or not reached yet): compile it here
                const auto t0 = std::chrono::steady_clock::now();
                p = build_gx(k, nullptr, 0, samples);
                ++pipelines_version;
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                ++stalls, stall_ms += ms;
                if (stalls <= 64)
                    rt::log("pipelines: the ubershader's pipeline for a new blend state compiled on the drawing thread in %.0f ms", ms);
                if (uber_requested.insert({k, samples}).second) remember(true, raw, 0);
            }
        }
        return p;
    }

    // A worker: compiles queued pipelines, in order.
    void compile_specialized() {
        set_this_thread_priority(Priority::background);  // the ubershaders cover it meanwhile
        tl_compile_worker = true;
        host::throw_lost(true);
        try {
            compile_queued();
        } catch (const host::DeviceLost&) {  // (the drawing thread says it, at its next call)
        }
    }
    void compile_queued() {
        for (;;) {
            Job job;
            {
                std::unique_lock lock(spec_lock);
                bool found = false;
                while (!found) {
                    spec_wake.wait(lock, [&] { return spec_quit || !spec_queue.empty() || !spec_urgent.empty(); });
                    if (spec_quit) return;
                    if (!spec_urgent.empty()) {
                        job = {false, spec_urgent.front()};
                        spec_urgent.pop_front();
                    } else {
                        job = spec_queue.front();
                        spec_queue.pop_front();
                    }
                    found = job.uber || spec_started.insert(job.key).second;  // the other copy of a promoted one: skip
                }
            }
            const auto t0 = std::chrono::steady_clock::now();
            VkPipeline p;
            if (job.uber) {
                p = build_gx(job.key.k, nullptr, 0, job.key.samples);
            } else {
                const gx::ShapeWords w = gx::shape_words(job.key.shape);
                p = build_gx(job.key.k, &w, job.key.flags, job.key.samples);
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (!p) continue;
            std::lock_guard lock(spec_lock);
            if (job.uber) {
                uber_done.push_back({{job.key.k, job.key.samples}, p});
            } else {
                spec_done.push_back({job.key, p});
                spec_ms += ms;
                ++spec_count;
            }
        }
    }

    // Main thread: take what the workers finished.
    void take_done() {
        std::lock_guard lock(spec_lock);
        if (!spec_done.empty() || !uber_done.empty()) ++pipelines_version;
        for (auto& [k, p] : spec_done) specialized[k] = p;
        spec_done.clear();
        for (auto& [k, p] : uber_done) {
            VkPipeline& mine = pipelines[k];
            if (mine) vkDestroyPipeline(gpu.device, p, nullptr);  // the drawing thread got there first
            else mine = p;
        }
        uber_done.clear();
    }

    // Main thread, each frame: take what the workers finished; now and then
    // have the cache and the new keys written, so the next run starts with
    // them compiled.
    // A frame of a 3D scene: a perspective projection in one of its states.
    static bool plays(const gx::Frame& f) {
        for (size_t i = 0; i < f.states.size(); ++i)
            if (interp::scene_state(f, i)) return true;
        return false;
    }
    void collect_specialized(const gx::Frame& f) {
        take_done();
        const size_t have = specialized.size() + pipelines.size();
        const auto now = std::chrono::steady_clock::now();
        const bool saving = !cache_path.empty() && !saves_off.load(std::memory_order_relaxed);
        const bool keys_due = saving && keys_waiting.load(std::memory_order_relaxed) && now - last_keys > std::chrono::seconds(20);
        const bool cache_due = saving && (have > cache_saved_at || save_retry.load(std::memory_order_relaxed)) && now - last_save > save_every &&
                               (now - last_save > kLongestPlay || !plays(f));
        if (keys_due || cache_due) {
            if (std::unique_lock lock(spec_lock, std::try_to_lock); lock.owns_lock()) {  // (else at the next frame)
                last_keys = now;
                if (cache_due) {
                    last_save = now, cache_saved_at = have, save_cache_too = true;
                    save_every = std::min(save_every * 2, std::chrono::seconds(320));
                }
                keys_to_write.insert(keys_to_write.end(), keys_new.begin(), keys_new.end());
                keys_new.clear();
                keys_waiting.store(false, std::memory_order_relaxed);
                save_wanted = true;
                save_wake.notify_all();
            }
        }
        if (frames % 600 == 0 && draws_total) {
            std::set<uint32_t> shapes;  // (the pipelines a shape has: its outputs' flags and blend keys)
            for (const auto& [k, p] : specialized) shapes.insert(k.shape);
            rt::log("pipelines: %llu specialised for %zu shapes (%.0f ms each to compile), %llu compiling; %.0f%% of draws specialised "
                    "(last 600 frames); %llu compiled on the drawing thread (%.0f ms in all)",
                    static_cast<unsigned long long>(specialized.size()), shapes.size(), spec_count ? spec_ms / double(spec_count) : 0.0,
                    static_cast<unsigned long long>(requested.size() - specialized.size()),
                    100.0 * double(draws_specialized) / double(draws_total), static_cast<unsigned long long>(stalls), stall_ms);
        }
        if (frames % 600 == 0) draws_specialized = draws_total = 0;
    }

    // The saver thread: the cache (vkGetPipelineCacheData needs no lock
    // against the workers' vkCreateGraphicsPipelines) and the new keys.
    void save_loop() {
        set_this_thread_priority(Priority::background);  // never ahead of a frame
        for (;;) {
            {
                std::unique_lock lock(spec_lock);
                save_wake.wait(lock, [&] { return save_wanted || save_quit; });
            }
            // The keys are taken and written under save_io, as Renderer::save_now does at the end:
            // pipelines.keys is rewritten whole with the records added, so two writers at once lost
            // one's batch, or put the header after records (a file the next start throws away).
            const std::lock_guard io(save_io);
            std::vector<uint8_t> keys;
            bool quit, cache_too;
            {
                std::lock_guard lock(spec_lock);
                quit = save_quit;
                cache_too = std::exchange(save_cache_too, false) || quit;
                keys.swap(keys_to_write);
                save_wanted = false;
                save_retry.store(false, std::memory_order_relaxed);
            }
            if (!saves_off.load(std::memory_order_relaxed)) {
                const auto [keys_written, cache_written] = save_now(keys, cache_too);
                std::lock_guard lock(spec_lock);
                if (save_failures.record(keys_written && cache_written)) {
                    saves_off.store(true, std::memory_order_relaxed);
                    rt::log("render: the pipelines can't be saved in %s (a read-only or full folder?): not tried again this session",
                            qilin::utf8_path(cache_path.parent_path()).c_str());
                } else if (!keys_written || !cache_written) {
                    if (!keys_written) keys_to_write.insert(keys_to_write.begin(), keys.begin(), keys.end());
                    save_retry.store(true, std::memory_order_relaxed);
                }
            }
            if (quit) return;
        }
    }
    std::pair<bool, bool> save_now(const std::vector<uint8_t>& keys, bool cache_too = true) {  // (under save_io)
        const bool keys_written = keys.empty() || keys_path.empty() ||
            host::cache_file::append(keys_path, {reinterpret_cast<const char*>(keys.data()), keys.size()});
        if (!cache_too) return {keys_written, true};
        return {keys_written, save_cache(pipeline_cache, cache_path)};
    }
    bool save_cache(VkPipelineCache cache, const std::filesystem::path& path) {  // (under save_io)
        if (path.empty()) return true;
        const auto get = [&](size_t* size, void* bytes) { return vkGetPipelineCacheData(gpu.device, cache, size, bytes); };
        // As large as the file's: nothing is new (a driver never drops what it was given), and the megabytes
        // needn't be fetched, hashed and written over themselves.
        size_t size = 0;
        if (get(&size, nullptr) == VK_SUCCESS && size != 0 && size == cache_bytes[path]) return true;
        try {
            std::vector<char> data;
            if (!host::pipeline_cache_bytes(data, get)) return false;
            if (data.empty()) return true;  // (nothing in it yet: the file there is kept)
            size = data.size();
            const uint64_t stamp = shaders_hash();
            data.insert(data.end(), reinterpret_cast<const char*>(&stamp), reinterpret_cast<const char*>(&stamp) + sizeof stamp);
            if (!host::cache_file::write_sealed(path, {data.data(), data.size()})) return false;
        } catch (const std::bad_alloc&) {
            return false;  // (no memory for the copy just now: tried again at the next save)
        }
        cache_bytes[path] = size;
        return true;
    }
    // This program's shaders: a cache of another version's holds nothing these can use, and would be read,
    // kept and written with this one's for good.
    static uint64_t shaders_hash() {
        static const uint64_t hash = [] {
            uint64_t h = 1469598103934665603ull;  // FNV-1a over the words
            const auto add = [&](std::span<const uint32_t> code) { for (const uint32_t w : code) h = (h ^ w) * 1099511628211ull; };
            add(kGxVert), add(kGxFrag), add(kGxFragDepth), add(kGxFragCoverage);
            add(kGxFragCoverStages1), add(kGxFragCoverStages2), add(kGxFragCoverStages3), add(kGxFragCoverStages4);
            add(kGxFragStages1), add(kGxFragStages2), add(kGxFragStages3), add(kGxFragStages4);
            add(kGxFragStages5), add(kGxFragStages6), add(kGxFragStages7), add(kGxFragStages8);
            add(kGxFragStages9), add(kGxFragStages10), add(kGxFragStages11), add(kGxFragStages12);
            add(kGxFragStages13), add(kGxFragStages14), add(kGxFragStages15), add(kGxFragStages16);
            add(kFullscreenVert), add(kClearFrag), add(kCopyFrag);
            return h;
        }();
        return hash;
    }
    // A saved cache without its stamp; nothing of another version's, or of one grown past all use (it is read
    // whole at each start, and kept in memory).
    static std::string_view of_these_shaders(std::string_view saved) {
        constexpr size_t kMostSaved = size_t{128} << 20;
        const uint64_t stamp = shaders_hash();
        if (saved.empty()) return saved;
        if (saved.size() <= sizeof stamp || std::memcmp(saved.data() + saved.size() - sizeof stamp, &stamp, sizeof stamp) != 0) {
            rt::log("render: the saved pipelines (%zu KB) are of another version's shaders: starting without them", saved.size() >> 10);
            return {};
        }
        saved.remove_suffix(sizeof stamp);
        if (saved.size() <= kMostSaved) return saved;
        rt::log("render: the saved pipelines are %zu MB: starting them again", saved.size() >> 20);
        return {};
    }
    // Images of a feature that hasn't been used for ten seconds (FSR 3 or the pictures between frames, switched
    // off in the menu) go: tens of megabytes at the higher render resolutions. Waits for the GPU, once.
    static constexpr uint64_t kUnusedFrames = 600;
    uint64_t between_used = 0, fsr3_used = 0, no_room_since = 0;  // the frame each last was
    bool short_of_memory = false;  // (Renderer::give_back)
    void give_back_unused() {
        if (fsr3_ratio > 0.0f) fsr3_used = frames;
        if (keep_replay || held) between_used = frames;
        // (Another program may have let go of the memory meanwhile.)
        if (!no_room_between) no_room_since = frames;
        else if (frames - no_room_since > 3 * kUnusedFrames) no_room_between = 0;
        const uint64_t unused = std::exchange(short_of_memory, false) ? 2 : kUnusedFrames;
        const bool fsr3 = scene_depth.image && frames - fsr3_used > unused;
        const bool pictures = efb_between.image && frames - between_used > unused;
        if (!fsr3 && !pictures) return;
        vkDeviceWaitIdle(gpu.device);
        const auto drop = [&](Image& im) {
            if (im.image && im.image != shown) im.destroy(gpu);
        };
        if (fsr3) {
            join_fsr3();
            qilin::gfx::fsr3_upscale_release();
            qilin::gfx::fsr3_fg_release();
            fsr3_inputs.release_images();
            for (Image* im : {&scene_depth, &fg_hudless, &fg_with_hud, &fg_out, &made_picture}) drop(*im);
            made_for = 0;
            scene.reset = true;
        }
        if (pictures) {
            efb_between.destroy(gpu), destroy_depth(efb_depth_between, efb_depth_between_rt);
            destroy_samples(efb_ms_between, efb_depth_ms_between, efb_depth_ms_between_rt);
            for (Image& x : between_xfb) drop(x);
        }
        rt::log("render: the graphics memory of %s given back", fsr3 && pictures ? "FSR 3 and the pictures between frames" : fsr3 ? "FSR 3" : "the pictures between frames");
    }
    // The app goes to the background, where the system may end it without a word, or the menu has the game
    // stand still: what play has put off is saved now, by the saver's own thread.
    void save_soon() {
        if (cache_path.empty() || saves_off.load(std::memory_order_relaxed) || std::chrono::steady_clock::now() - last_save < std::chrono::seconds(20)) return;
        last_save = last_keys = std::chrono::steady_clock::now();
        std::lock_guard lock(spec_lock);
        // (With the records of what was met since the last save: they waited 20 s more, or were lost with the app.)
        keys_to_write.insert(keys_to_write.end(), keys_new.begin(), keys_new.end());
        keys_new.clear();
        keys_waiting.store(false, std::memory_order_relaxed);
        save_wanted = save_cache_too = true;
        save_wake.notify_all();
    }

    // The pipeline cache, from disk if there (the driver checks it's its own
    // and ignores it otherwise), the workers and the saver.
    void start_specialization() {
        if (const char* u = std::getenv("BILLY_UBERSHADER"); u && *u && *u != '0') specialize = Specialize::kOff;
        if (const char* s = std::getenv("BILLY_SPECIALIZE_SYNC"); s && *s && *s != '0') specialize = Specialize::kSync;
        std::vector<char> data;
        if (specialize != Specialize::kOff) {
            const auto read = [&] {
                data.clear();
                FILE* const f = rt::open_file(cache_path, "rb");
                if (!f) return;
                char buf[65536];
                // (Up to 1 GB: a longer file is no cache of this game's, and cut there fails its hash or the driver's own look.)
                for (size_t n; data.size() < (1u << 30) && (n = std::fread(buf, 1, sizeof buf, f)) > 0;) data.insert(data.end(), buf, buf + n);
                std::fclose(f);
            };
            cache_path = host::user_folder() / "pipelines.bin";
            read();
            // Another card's: it stays for that one, and this one has a file of its own (a laptop's two, a
            // card chosen in the menu: each change threw the other's away, and the stutter of the first start
            // came back). Another driver's of the same card is written over.
            uint32_t header[4] = {};
            const std::string_view there = host::cache_file::unsealed({data.data(), data.size()}).value_or(std::string_view{});
            if (there.size() >= 32) std::memcpy(header, there.data(), sizeof header);
            if (header[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                (header[2] != gpu.properties.vendorID || header[3] != gpu.properties.deviceID)) {
                char own[40];
                std::snprintf(own, sizeof own, "pipelines-%04x-%04x.bin", gpu.properties.vendorID, gpu.properties.deviceID);
                cache_path = host::user_folder() / own;
                read();
            }
        }
        // (Its hash first: a driver looks at the header alone, and one given damaged data may crash, at every start.)
        std::string_view saved = host::cache_file::unsealed({data.data(), data.size()}).value_or(std::string_view{});
        if (!data.empty() && !gpu.pipeline_cache_fits(saved.data(), saved.size())) {
            rt::log("render: the saved pipelines are another GPU's or driver's, or damaged: starting without them");
            saved = {};
        }
        saved = of_these_shaders(saved);
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        ci.initialDataSize = saved.size();
        ci.pInitialData = saved.empty() ? nullptr : saved.data();
        if (vkCreatePipelineCache(gpu.device, &ci, nullptr, &pipeline_cache) != VK_SUCCESS) {
            ci.initialDataSize = 0;  // a damaged file: start empty
            ci.pInitialData = nullptr;
            check(vkCreatePipelineCache(gpu.device, &ci, nullptr, &pipeline_cache), "vkCreatePipelineCache");
        }
        cache_bytes[cache_path] = ci.initialDataSize;
        if (specialize == Specialize::kAsync) {
            // Leave a core each for the game and the drawing thread; at most 8.
            const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
            unsigned n = std::clamp(cores > 2 ? cores - 2 : 1u, 1u, 8u);
            if (const unsigned slower = qilin::host::background_cpu_count()) n = std::min(n, slower);  // (they share these: more would only take turns)
            // A thread the system won't give is done without: fewer compile; with none, the general
            // pipelines go on drawing everything.
            spec_workers.reserve(n);
            for (std::thread t; spec_workers.size() < n && rt::try_thread(t, [this] { compile_specialized(); });) spec_workers.push_back(std::move(t));
            if (spec_workers.size() < n) rt::log("render: the system gave %zu of %u threads to compile pipelines with", spec_workers.size(), n);
        }
        if (specialize != Specialize::kOff && !rt::try_thread(saver, [this] { save_loop(); }))
            rt::log("render: no thread to be had to save the pipelines with: they aren't kept for the next start");
    }
    void stop_specialization() {
        {
            std::lock_guard lock(spec_lock);
            spec_quit = true;
            spec_queue.clear(), spec_urgent.clear();
            keys_to_write.insert(keys_to_write.end(), keys_new.begin(), keys_new.end());
            keys_new.clear();
            keys_waiting.store(false, std::memory_order_relaxed);
        }
        spec_wake.notify_all();
        for (std::thread& t : spec_workers) t.join();
        take_done();
        {
            std::lock_guard lock(spec_lock);
            save_quit = true;  // final snapshot follows the compile workers
        }
        save_wake.notify_all();
        if (saver.joinable()) saver.join();  // writes the cache and the keys a last time
        for (auto& [k, p] : specialized) vkDestroyPipeline(gpu.device, p, nullptr);
        vkDestroyPipelineCache(gpu.device, pipeline_cache, nullptr);
    }
    VkPipeline clear_pipeline(unsigned mask, bool depth) {  // (into the EFB: its samples)
        auto& p = clear_pipelines[mask | (depth ? 16u : 0u) | samples << 8];
        if (p) return p;
        VkPipelineColorBlendAttachmentState b{};
        b.colorWriteMask = mask;
        p = make_pipeline(fs_vert, clear_frag, clear_layout, false, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, b, true, true, -1, false, nullptr,
                          gx::kLayoutFull, false, false, samples);
        return p;
    }

    VkSampler sampler(const gx::Sampler& s) {
        // The same few samplers tend to recur across different textures.
        static_assert(sizeof(gx::Sampler) == 9 && offsetof(gx::Sampler, max_aniso) == 8);
        uint64_t word;
        std::memcpy(&word, &s, sizeof word);
        const size_t bucket = ((word ^ (uint64_t(s.max_aniso) << 48)) * 0x9e3779b97f4a7c15ULL) >> 59;
        auto& recent = recent_samplers[bucket];
        if (recent.value && recent.key == s) return recent.value;

        auto& v = samplers[{s}];
        if (v) {
            recent = {s, v};
            return v;
        }
        static constexpr VkSamplerAddressMode kWrap[3] = {VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                                          VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT};
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = s.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.minFilter = s.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.mipmapMode = s.mip >= 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = kWrap[std::min<unsigned>(s.wrap_s, 2)];
        sci.addressModeV = kWrap[std::min<unsigned>(s.wrap_t, 2)];
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        // The LOD as the hardware's (and Dolphin's) rules: with mipmaps, the
        // game's bias (1/32 steps) and range, a minimum above the maximum
        // taking the maximum; without, level 0 only.
        sci.maxLod = s.mip ? float(s.max_lod) / 16.0f : 0.0f;
        sci.minLod = s.mip ? float(std::min(s.min_lod, s.max_lod)) / 16.0f : 0.0f;
        // The player's bias (set_lod_bias) on top of the game's, within what the device takes.
        const float most = gpu.properties.limits.maxSamplerLodBias;
        sci.mipLodBias = s.mip && gpu.sampler_lod_bias ? std::clamp(float(s.lod_bias) / 32.0f + lod_bias, -most, most) : 0.0f;
        // Anisotropic filtering: the game's own (GX filters up to 4x, a floor
        // at a grazing angle relies on it), or more as an enhancement. Linear
        // filtering throughout while it's on, as Dolphin has it. Not the player's for a texture
        // the game filters with neither filter (nearest both ways: text, a HUD's pixel art, a
        // lookup table), which it would blur: those keep the game's own.
        const bool nearest = !s.mag_linear && !s.min_linear;
        const float wanted = std::max(float(1u << s.max_aniso), nearest ? 1.0f : anisotropy);
        if (wanted > 1.0f && gpu.max_anisotropy > 1.0f) {
            sci.anisotropyEnable = VK_TRUE;
            sci.maxAnisotropy = std::min(wanted, gpu.max_anisotropy);
            sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
            if (s.mip) sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        }
        // Vulkan picks the magnifying or minifying filter by the LOD after its clamp, so with a range
        // of level 0 alone every pixel is magnified and GX's minifying filter (TEXMODE0 bit 7) was
        // never used: a little room above 0 lets a minified texture take it, still from level 0
        // (nearest of the levels below 0.5).
        if (sci.maxLod == 0.0f) sci.maxLod = 0.25f, sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &v), "vkCreateSampler");
        recent = {s, v};
        return v;
    }

    // A buffer of at least `size` bytes (half again, to grow less often). What the GPU reads while it
    // draws (vertices, indices, states, constants) goes in memory both on the GPU and mapped, where
    // there is such (a discrete GPU's window onto its own memory; an integrated GPU's memory is all
    // of it): read across the bus instead, a stage's frame took 0.43 ms of a GTX 1080 Ti's time at
    // 1x rather than 0.26, for 0.12 ms more of this thread's writing. Staging stays in the host's.
    // Only a big one, though: with little to draw (a boot screen: 50 draws, 14 KB a frame) a discrete
    // GPU idles at its lowest clocks, and writing across the bus then cost the main thread more (0.07
    // -> 0.15 ms a frame) than reading across it cost the GPU. So a buffer `where` places goes by the
    // bytes a frame writes to it (`written`; 0: all of it): to the GPU's memory when a frame writes
    // a big one's worth, back to the host's once its frames have written less than half that for
    // kBackAfter frames in a row (a stage left for a menu); between the two, it stays where it is.
    static constexpr VkDeviceSize kOnGpuFrom = 256 * 1024, kBackBelow = kOnGpuFrom / 2;
    static constexpr uint32_t kBackAfter = 120;  // a slot's frames: every other frame, four seconds
    bool no_gpu_mapped = false;  // (none of the GPU's memory is mapped, or it was full)
    void ensure(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage, Placement* where = nullptr, VkDeviceSize written = 0) {
        if (!written) written = size;
        bool want_gpu = false;
        if (where) {
            where->small_frames = written < kBackBelow ? where->small_frames + 1 : 0;
            want_gpu = !no_gpu_mapped && (where->on_gpu ? where->small_frames < kBackAfter : written + written / 2 >= kOnGpuFrom);
            if (b.size >= size && want_gpu == where->on_gpu) return;
        } else if (b.size >= size) {
            return;
        }
        b.destroy(gpu);
        size = std::max<VkDeviceSize>(size + size / 2, 65536);
        if (!where) want_gpu = size >= kOnGpuFrom;
        const bool on_gpu = want_gpu && !(usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) && on_gpu_mapped(b, size, usage);
        if (!on_gpu) b = Buffer::host_visible(gpu, size, usage);
        if (!where) return;
        if (where->on_gpu != on_gpu && moves_said < 16)
            ++moves_said, rt::log("render: a frame buffer (%llu KB) moves to the %s memory", static_cast<unsigned long long>(size >> 10), on_gpu ? "GPU's" : "host's");
        *where = {on_gpu, 0};
    }
    unsigned moves_said = 0;  // (the first few said)
    // (`for_frame`: a frame's buffer. One that finds no room says so, and none is tried after it.)
    bool on_gpu_mapped(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage, bool for_frame = true) {
        constexpr VkMemoryPropertyFlags kWant = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = size;
        bci.usage = usage;
        check(vkCreateBuffer(gpu.device, &bci, nullptr, &b.buffer), "vkCreateBuffer");
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(gpu.device, b.buffer, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = ~0u;
        for (uint32_t i = 0; i < gpu.memory.memoryTypeCount && mai.memoryTypeIndex == ~0u; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (gpu.memory.memoryTypes[i].propertyFlags & kWant) == kWant) mai.memoryTypeIndex = i;
        // (None, or that heap full, a small window shared with others: the host's memory, said once.)
        if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(gpu.device, &mai, nullptr, &b.memory) != VK_SUCCESS) {
            vkDestroyBuffer(gpu.device, b.buffer, nullptr);
            b = {};
            if (!for_frame) return false;
            no_gpu_mapped = true;
            rt::log("render: the GPU reads the frames' vertices and states from the host's memory from now on (none of its own is mapped, or it is full)");
            return false;
        }
        b.size = size;
        check(vkBindBufferMemory(gpu.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
        check(vkMapMemory(gpu.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
        return true;
    }

    // The kept geometry up to what `f` draws of it, into memory both on the GPU and mapped where there is
    // such, else the host's. Returns the bytes written: once a run, not once a frame. (A longer buffer is
    // written anew, and the one before goes when this slot comes round again: every frame that read it,
    // and every picture between, has been waited for by then.)
    size_t upload_kept(Slot& s, const gx::Frame& f) {
        for (Buffer& b : s.old_buffers) b.destroy(gpu);
        s.old_buffers.clear();
        uint8_t* to[gx::KeptGeometry::kRows];
        for (unsigned r = 0; r < gx::KeptGeometry::kRows; ++r) {
            const VkDeviceSize bytes = VkDeviceSize{f.kept[r]} * gx::KeptGeometry::kBytes[r];
            if (kept[r].size < bytes) {
                if (kept[r].size) s.old_buffers.push_back(kept[r]), kept[r] = {};
                const VkBufferUsageFlags usage = r == gx::KeptGeometry::kIndices ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
                if (no_gpu_mapped || !on_gpu_mapped(kept[r], bytes, usage, false)) kept[r] = Buffer::host_visible(gpu, bytes, usage);
                kept_held.room[r] = 0;
            }
            to[r] = static_cast<uint8_t*>(kept[r].mapped);
        }
        return gx::kept_geometry().copy(f, kept_held, to);
    }

    // ---- a frame

    // The frame's vertices (each layout's, then zeros, then the ground and lit draws' constants:
    // render() set the places), indices, states and draw constants (make_constants chose which),
    // into the slot's buffers.
    void write_buffers(const gx::Frame& f, Slot& s) {
        const uint64_t t0 = gx::now_ns();
        // (An empty vector's data() may be null, which memcpy mustn't be given even for no bytes.)
        const auto put = [](void* to, const void* from, size_t bytes) { if (bytes) std::memcpy(to, from, bytes); };
        auto* v = static_cast<uint8_t*>(s.vertices.mapped);
        put(v, f.vertices.data(), f.vertices.size() * sizeof(gx::Vertex));
        put(v + small_at, f.small.data(), f.small.size() * sizeof(gx::SmallVertex));
        put(v + tiny_at, f.tiny.data(), f.tiny.size() * sizeof(gx::TinyVertex));
        put(v + ground_at, f.ground.data(), f.ground.size() * sizeof(gx::GroundVertex));
        put(v + lit_at, f.lit.data(), f.lit.size() * sizeof(gx::LitVertex));
        std::memset(v + zeros_at, 0, 64);
        auto* c = reinterpret_cast<GroundConstants*>(v + constants_at);
        for (const gx::Draw& d : f.draws)
            if (has_constants(d.pipeline.small_vertices)) {
                GroundConstants g{};
                std::memcpy(g.normal, d.constants.normal, 12), std::memcpy(g.matrices, d.constants.matrices, 12);
                std::memcpy(c++, &g, sizeof g);
            }
        put(s.indices.mapped, f.indices.data(), f.indices.size() * 4);
        f.states.put(s.states.mapped);
        std::memset(static_cast<uint8_t*>(s.states.mapped) + s.table_at, 0, 16);  // (no table: the frame's own drawing)
        auto* out = static_cast<gx::DrawConstants*>(s.constants.mapped);
        for (const uint32_t i : s.constants_from) gx::draw_constants(f.states, i, *out++);
        gx::recorder_stats().upload_ns.fetch_add(gx::now_ns() - t0, std::memory_order_relaxed);
    }
    // write_buffers on the writer's thread (started the first time); the frame and the slot's
    // buffers are left alone until finish_writing.
    void post_writing(const gx::Frame& f, Slot& s) {
        if (!writer.joinable())
            writer = rt::needed_thread("the drawing", [this] {
                set_this_thread_priority(Priority::high);  // (a frame's submission waits for it)
                std::unique_lock lock(writer_lock);
                for (;;) {
                    writer_wake.wait(lock, [this] { return writer_frame || writer_stop; });
                    if (!writer_frame) return;
                    lock.unlock();
                    write_buffers(*writer_frame, *writer_slot);
                    lock.lock();
                    writer_frame = nullptr;
                    writer_done.notify_all();
                }
            });
        {
            std::lock_guard lock(writer_lock);
            writer_frame = &f, writer_slot = &s;
        }
        writer_wake.notify_one();
    }
    void finish_writing() {
        std::unique_lock lock(writer_lock);
        writer_done.wait(lock, [this] { return !writer_frame; });
    }

    static constexpr VkRect2D joined(const VkRect2D& a, const VkRect2D& b) {
        if (!a.extent.width || !a.extent.height) return b;
        if (!b.extent.width || !b.extent.height) return a;
        const int32_t x0 = std::min(a.offset.x, b.offset.x), y0 = std::min(a.offset.y, b.offset.y);
        const int32_t x1 = std::max(a.offset.x + int32_t(a.extent.width), b.offset.x + int32_t(b.extent.width));
        const int32_t y1 = std::max(a.offset.y + int32_t(a.extent.height), b.offset.y + int32_t(b.extent.height));
        return {{x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}};
    }
    static constexpr bool covers(const VkRect2D& outer, const VkRect2D& inner) {
        const VkRect2D both = joined(outer, inner);
        return both.offset.x == outer.offset.x && both.offset.y == outer.offset.y && both.extent.width == outer.extent.width &&
               both.extent.height == outer.extent.height;
    }
    static bool clears_color(const gx::Copy& c) { return c.clear_color && (c.clear_alpha || !c.efb_alpha); }  // (all four channels: clear_now)

    // What a pass does with the EFB's colour or depth: whether it has it at all, the copy whose clear
    // it starts from (none: what is in memory), and whether it is written back.
    struct PassUse {
        bool used = true;
        const gx::Copy* clear = nullptr;
        bool keep = true;
    };
    static constexpr VkRect2D shared_part(const VkRect2D& a, const VkRect2D& b) {
        const int32_t x0 = std::max(a.offset.x, b.offset.x), y0 = std::max(a.offset.y, b.offset.y);
        const int32_t x1 = std::min(a.offset.x + int32_t(a.extent.width), b.offset.x + int32_t(b.extent.width));
        const int32_t y1 = std::min(a.offset.y + int32_t(a.extent.height), b.offset.y + int32_t(b.extent.height));
        if (x1 <= x0 || y1 <= y0) return {};
        return {{x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}};
    }
    // What a copy may read of the EFB: its rectangle, and without the clamp bits lines above and below it.
    VkRect2D read_by(const gx::Copy& c) const {
        VkRect2D r = efb_rect(c.src);
        const int32_t above = c.clamp_top ? 0 : 4 * int32_t(scale), below = c.clamp_bottom ? 0 : 4 * int32_t(scale);
        r.offset.y -= above, r.extent.height += uint32_t(above + below);
        return shared_part(r, {{0, 0}, {efb.width, efb.height}});
    }
    // What a copy reads of the EFB, as efb_resolve has it.
    static unsigned reads_of(const gx::Copy& c) { return c.from_depth && !c.to_xfb ? kResolveDepth : kResolveColor; }
    // The part of the EFB a pass has to cover, besides what it draws, for `reads` (kResolve...) of `where` to
    // be resolved at its end.
    VkRect2D need_resolved(unsigned reads, const VkRect2D& where) const {
        if (samples == 1) return {};
        return joined(reads & kResolveColor ? stale.color.within(where) : VkRect2D{}, reads & kResolveDepth ? stale.depth.within(where) : VkRect2D{});
    }

    // A pass into the EFB over `area`. With multisampling, into the samples, and what efb_resolve
    // says is resolved at the end.
    // The stencil (the constant alpha's marks) is a planned pass's own: nothing of it is loaded or kept,
    // and its first mark clears it (begin_mark). Otherwise it goes with the depth, from pass to pass.
    // Its samples resolved but not stored made an Apple M1's copies and peeks of the depth read old values,
    // so it isn't resolved (nothing reads it), or where the depth can't be resolved alone, it is stored as
    // the depth is.
    void begin_pass(VkCommandBuffer cmd, const VkRect2D& area, const PassUse& of_color, const PassUse& of_depth) {
        const bool ms = samples > 1;
        const auto attachment = [](const PassUse& u, VkImageView view) {
            VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            a.imageView = view;
            a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            a.loadOp = u.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            a.storeOp = u.keep ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            return a;
        };
        VkRenderingAttachmentInfo color = attachment(of_color, ms ? efb_ms.view : efb.view);
        VkRenderingAttachmentInfo depth = attachment(of_depth, ms ? (stencil ? efb_depth_ms_rt : efb_depth_ms.view) : stencil ? efb_depth_rt : efb_depth.view);
        if (of_color.clear)
            for (int i = 0; i < 4; ++i) color.clearValue.color.float32[i] = clear_channel(*of_color.clear, i);
        if (of_depth.clear) depth.clearValue.depthStencil.depth = float(of_depth.clear->clear_z) / 16777216.0f;
        if (ms && (efb_resolve & kResolveColor)) {
            color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            color.resolveImageView = efb.view;
            color.resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        if (ms && (efb_resolve & kResolveDepth)) {  // (SAMPLE_ZERO, which every device allows for the stencil too)
            depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            depth.resolveImageView = stencil ? efb_depth_rt : efb_depth.view;
            depth.resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        VkRenderingAttachmentInfo marks = depth;
        if (depth_resolves_alone) marks.resolveMode = VK_RESOLVE_MODE_NONE, marks.resolveImageView = VK_NULL_HANDLE;
        if (lazy) marks.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, stencil_ref = 0;
        if (lazy && marks.resolveMode == VK_RESOLVE_MODE_NONE) marks.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.flags = efb_secondary ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0;
        ri.renderArea = area;
        ri.layerCount = 1;
        if (of_color.used) ri.colorAttachmentCount = 1, ri.pColorAttachments = &color;
        if (of_depth.used) ri.pDepthAttachment = &depth;
        if (of_depth.used && stencil) ri.pStencilAttachment = &marks;
        vkCmdBeginRendering(cmd, &ri);
        in_pass = true, pass_area = area, stencil_valid = false;
        const uint64_t bytes = uint64_t{area.extent.width} * area.extent.height * 4 * samples;  // (colour or depth)
        ++traffic.passes;
        for (const PassUse* u : {&of_color, &of_depth}) {
            if (u->used && !u->clear) traffic.read += bytes;
            if (u->used && u->keep) traffic.written += bytes;
        }
        if (!ms) return;
        // (A pixel is resolved whole: a quarter of 4x's bytes, half of 2x's.)
        const auto resolved = [&](const PassUse& u, unsigned which, Region& old) {
            if (!u.used) return;
            if (efb_resolve & which) old.remove(area), traffic.written += bytes / samples;
            else old.add(area);
        };
        resolved(of_color, kResolveColor, stale.color), resolved(of_depth, kResolveDepth, stale.depth);
    }
    void begin_efb(VkCommandBuffer cmd) { begin_pass(cmd, {{0, 0}, {efb.width, efb.height}}, {}, {}); }
    void end_efb(VkCommandBuffer cmd) {
        if (!lazy || in_pass) vkCmdEndRendering(cmd);
        in_pass = false;
    }
    // begin_pass, with what is owed of the colour and depth it has: as the pass begins where the clear
    // covers it all, else in it. (`area` holds the rectangles owed.)
    void begin_owed(VkCommandBuffer cmd, const VkRect2D& area, PassUse color, PassUse depth) {
        const auto now_color = color.used ? std::exchange(owed_color, std::nullopt) : std::nullopt;
        const auto now_depth = depth.used ? std::exchange(owed_depth, std::nullopt) : std::nullopt;
        if (now_color && clears_color(*now_color) && covers(efb_rect(now_color->src), area)) color.clear = &*now_color;
        if (now_depth && covers(efb_rect(now_depth->src), area)) depth.clear = &*now_depth;
        begin_pass(cmd, area, color, depth);
        if (now_color && !color.clear) clear_now(cmd, *now_color);
        if (now_depth && !depth.clear) clear_now(cmd, *now_depth);
    }
    // The pass for the draws from packet `at` of `f` to what next interrupts them, over their
    // scissors and what is owed. (Its state is all still to be set.)
    void begin_planned(VkCommandBuffer cmd, const gx::Frame& f, size_t at) {
        VkRect2D area = joined(owed_color ? efb_rect(owed_color->src) : VkRect2D{}, owed_depth ? efb_rect(owed_depth->src) : VkRect2D{});
        const gx::Copy* next = nullptr;  // the copy that ends it
        VkRect2D read{};  // (what ends it reads and isn't resolved yet)
        const size_t read_at = f.z_at > int32_t(at) ? size_t(f.z_at) : SIZE_MAX;  // (a depth the CPU reads: everything is written back for it)
        for (size_t i = at; i < f.packets.size() && i != read_at; ++i) {
            const gx::Packet& pk = f.packets[i];
            if (pk.kind == gx::Packet::kDraw) {
                const gx::Draw& d = f.draws[pk.index];
                if (d.scissor[2] > 0 && d.scissor[3] > 0) area = joined(area, efb_rect(d.scissor));
                continue;
            }
            if (pk.kind == gx::Packet::kCopy) next = &f.copies[pk.index];
            for (; i < f.packets.size() && i != read_at && f.packets[i].kind == gx::Packet::kCopy; ++i) {  // (what ends it reads: see resolve_need)
                const gx::Copy& c = f.copies[f.packets[i].index];
                read = joined(read, need_resolved(efb_resolve & reads_of(c), read_by(c)));
                if (c.clear) break;
            }
            break;
        }
        area = joined(area, next ? read : need_resolved(efb_resolve, {{0, 0}, {efb.width, efb.height}}));
        // What the next copy clears before anything else reads it needn't be written back, but
        // for what the copy itself reads (with multisampling, resolved in the pass: never the samples).
        const bool ends = next && next->clear && covers(efb_rect(next->src), area), reads_depth = next && next->from_depth && !next->to_xfb;
        PassUse color, depth;
        color.keep = !(ends && clears_color(*next) && (reads_depth || (efb_resolve & kResolveColor)));
        depth.keep = !(ends && next->clear_depth && (!reads_depth || (efb_resolve & kResolveDepth)));
        begin_owed(cmd, area, color, depth);
    }
    // The clears owed of the colour, the depth, done: before something other than a planned pass reads
    // it. Outside the EFB's rendering; what reads it waits for it with a barrier of its own.
    // With multisampling, `reads` (kResolve...) of `where` is resolved too, if it isn't yet.
    void settle(VkCommandBuffer cmd, bool color, bool depth, unsigned reads = 0, const VkRect2D& where = {}) {
        color = color && owed_color, depth = depth && owed_depth;
        const bool ms = samples > 1;
        const bool stale_color = ms && need_resolved(reads & kResolveColor, where).extent.width, stale_depth = ms && need_resolved(reads & kResolveDepth, where).extent.width;
        if (!color && !depth && !stale_color && !stale_depth) return;
        const bool drawn = color && !clears_color(*owed_color);  // (clear_now's pipeline has both)
        if (drawn) depth = owed_depth.has_value();
        const VkRect2D area = joined(joined(color ? efb_rect(owed_color->src) : VkRect2D{}, depth ? efb_rect(owed_depth->src) : VkRect2D{}), need_resolved(reads, where));
        const unsigned next_resolve = std::exchange(efb_resolve, ms ? reads : 0u);
        begin_owed(cmd, area, {.used = color || stale_color}, {.used = depth || drawn || stale_depth});
        vkCmdEndRendering(cmd);
        in_pass = false, efb_resolve = next_resolve;
    }
    // A secondary command buffer of the slot's, begun for the EFB's rendering (Slot::segments): it
    // may run in several primaries at once (the frame's, its pictures between).
    VkCommandBuffer begin_secondary(Slot& s) {
        if (s.secondaries_used == s.secondaries.size()) {
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = s.pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            cai.commandBufferCount = 1;
            check(vkAllocateCommandBuffers(gpu.device, &cai, &s.secondaries.emplace_back()), "vkAllocateCommandBuffers");
        }
        const VkCommandBuffer c = s.secondaries[s.secondaries_used++];
        const VkFormat color = kColor;
        VkCommandBufferInheritanceRenderingInfo ir{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
        ir.colorAttachmentCount = 1;
        ir.pColorAttachmentFormats = &color;
        ir.depthAttachmentFormat = depth_format;
        ir.stencilAttachmentFormat = stencil ? depth_format : VK_FORMAT_UNDEFINED;
        ir.rasterizationSamples = VkSampleCountFlagBits(samples);
        VkCommandBufferInheritanceInfo ii{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
        ii.pNext = &ir;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        bi.pInheritanceInfo = &ii;
        check(vkBeginCommandBuffer(c, &bi), "vkBeginCommandBuffer");  // (the pool resets it)
        return c;
    }
    // The stencil's state for the draws that follow (GX pipelines and clears, where the EFB has
    // a stencil): off, or a draw marking the pixels it writes with `ref`, or the second pass
    // writing where they are marked.
    enum class Stencil { kOff, kMark, kMarked };
    void set_stencil(VkCommandBuffer cmd, Stencil how, uint32_t ref) {
        if (!stencil) return;
        vkCmdSetStencilTestEnable(cmd, how != Stencil::kOff);
        const VkStencilFaceFlags both = VK_STENCIL_FACE_FRONT_AND_BACK;
        if (how == Stencil::kMarked) vkCmdSetStencilOp(cmd, both, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_EQUAL);
        else vkCmdSetStencilOp(cmd, both, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilReference(cmd, both, ref);
        vkCmdSetStencilCompareMask(cmd, both, 0xFF);
        vkCmdSetStencilWriteMask(cmd, both, how == Stencil::kMark ? 0xFFu : 0u);
        stencil_valid = how == Stencil::kOff;
    }
    // A draw with GX's constant destination alpha and a blend by source alpha, without dual-source
    // blending: it was drawn marking its pixels with the next mark (begin_mark, before it); now
    // its constant alpha goes into exactly those, over the alpha the blend left. Rounded as the
    // shader rounds it. (Inside the EFB's rendering; the state after is for set_stencil.)
    uint32_t begin_mark(VkCommandBuffer cmd) {
        if (stencil_ref == 0 || stencil_ref == 255) {  // the frame's or the planned pass's first, or the marks have run out: start again
            VkClearAttachment a{VK_IMAGE_ASPECT_STENCIL_BIT, 0, {}};
            a.clearValue.depthStencil = {0.0f, 0};
            const VkClearRect r{pass_area, 0, 1};
            vkCmdClearAttachments(cmd, 1, &a, 1, &r);
            stencil_ref = 0;
        }
        set_stencil(cmd, Stencil::kMark, ++stencil_ref);
        return stencil_ref;
    }
    // A GX draw's push constants: all of them where `all` (the first draw, or the first after
    // something with another layout was bound, or a new command buffer), else the words from the
    // first that differs from the last draw's to the last that does (the rest keep their values
    // across the GX pipelines, which share gx_layout); nothing if none differs. Most draws change a
    // block or two of their state's twenty.
    void push_draw(VkCommandBuffer cmd, const Push& p, bool all) {
        constexpr uint32_t kWords = sizeof(Push) / 4;
        uint32_t now[kWords];
        std::memcpy(now, &p, sizeof now);
        uint32_t first = 0, end = kWords;
        if (!all) {
            while (first < kWords && now[first] == last_push[first]) ++first;
            if (first == kWords) return;
            while (now[end - 1] == last_push[end - 1]) --end;
        }
        vkCmdPushConstants(cmd, gx_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, first * 4, (end - first) * 4, now + first);
        std::memcpy(last_push, now, sizeof now);
    }
    uint32_t last_push[sizeof(Push) / 4] = {};  // (what push_draw pushed last)
    // A BP register as a draw's state has it (read from the frame's blocks: the GPU's copy is slow to read back).
    static uint32_t state_bp(const gx::Frame& f, uint32_t state, unsigned reg) {
        uint32_t v;
        f.states.read(state, offsetof(gx::State, bp) + reg * 4, 4, &v);
        return v;
    }
    void constant_alpha_pass(VkCommandBuffer cmd, const gx::Frame& f, const gx::Draw& d, const VkRect2D& scissor) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, clear_pipeline(8u, false));  // (alpha alone, no blending)
        set_stencil(cmd, Stencil::kMarked, stencil_ref);
        vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
        vkCmdSetDepthTestEnable(cmd, VK_FALSE);
        vkCmdSetDepthWriteEnable(cmd, VK_FALSE);
        vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_ALWAYS);
        vkCmdSetPrimitiveTopology(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        const VkViewport vp{0, 0, float(efb.width), float(efb.height), 0, 1};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        const uint32_t a = state_bp(f, d.state, 0x42) & 0xFF;
        const bool rgba6 = (state_bp(f, d.state, 0x43) & 7) == 1 && !true_color;
        FullscreenPush q{};
        q.color[3] = rgba6 ? float(a >> 2) / 63.0f : float(a) / 255.0f;
        vkCmdPushConstants(cmd, clear_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof q, &q);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }
    // How a draw blends, as drawn here: its pipeline key (with dual-source blending, factors of
    // the second output where GX's constant alpha meets a blend by source alpha), the shader's
    // flags, and whether its constant alpha needs the second pass.
    struct DrawBlend {
        gx::PipelineKey key;
        uint32_t flags;
        bool second_pass;
    };
    DrawBlend draw_blend(const gx::Frame& f, const gx::Draw& d) const {
        DrawBlend b{d.pipeline, 0u, false};
        const auto reads_src_alpha = [](uint8_t factor) { return factor == VK_BLEND_FACTOR_SRC_ALPHA || factor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; };
        if (d.pipeline.blend && (reads_src_alpha(d.pipeline.src) || reads_src_alpha(d.pipeline.dst))) {
            b.flags |= 1u;
            const bool constant = ((state_bp(f, d.state, 0x42) >> 8) & 1) && (d.pipeline.write_mask & 8);
            if (constant && dual) {
                const auto second = [](uint8_t& factor) {
                    if (factor == VK_BLEND_FACTOR_SRC_ALPHA) factor = VK_BLEND_FACTOR_SRC1_ALPHA;
                    else if (factor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) factor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                };
                second(b.key.src), second(b.key.dst);
                b.flags |= 0x200u;
            } else if (constant && stencil && d.pipeline.depth_out != 2) {
                b.second_pass = true;
            } else if (constant) {
                static bool said = false;
                approximated(said, d.pipeline.depth_out == 2 ? "a constant alpha with blending by source alpha and Z before texturing isn't written: this GPU has no dual-source blending"
                                                             : "a constant alpha with blending by source alpha isn't written: this GPU has neither dual-source blending nor a stencil format");
            }
        }
        if (d.pipeline.logic && !gpu.logic_op) b.flags |= kLogicBlend[d.pipeline.logic - 1u].help << 4;
        if (true_color) b.flags |= 0x100u;
        if (!gpu.sampler_lod_bias) b.flags |= shader_lod_bias();
        return b;
    }

    static void barrier(VkCommandBuffer cmd) {  // everything before, before everything after
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &d);
    }

    void upload(VkCommandBuffer cmd, Slot& s, gx::Frame& f) {
        std::vector<gx::Texture>& list = f.textures;
        auto* const ahead = static_cast<Ahead*>(f.made_textures.get());
        if (ahead && ahead->home != ahead_home) rt::fatal(nullptr, "render: a frame whose textures another renderer made");
        const bool made = ahead && ahead->images.size() == list.size();
        VkDeviceSize total = 0;
        for (auto& t : list) total += t.rgba.size();
        if (list.empty() || (!total && !made)) return;
        if (!made) ensure(s.staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::vector<Image> images;
        images.reserve(list.size());
        std::vector<Texels> own;
        if (!made) for (const gx::Texture& t : list) own.push_back(texels_of(t.rgba));
        const std::vector<Texels>& texels = made ? ahead->texels : own;
        for (size_t i = 0; i < list.size(); ++i)
            images.push_back(made ? ahead->images[i] : obtain(list[i].width, list[i].height, list[i].levels, kUploaded, &list[i], texels[i]));
        // The images' layouts changed all at once, before the copies and after.
        std::vector<VkImageMemoryBarrier2> layouts(list.size());
        const auto change = [&](VkImageLayout from, VkImageLayout to) {
            for (size_t i = 0; i < list.size(); ++i) {
                VkImageMemoryBarrier2& b = layouts[i];
                b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                b.oldLayout = from, b.newLayout = to;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = images[i].image;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
            }
            VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            d.imageMemoryBarrierCount = uint32_t(layouts.size());
            d.pImageMemoryBarriers = layouts.data();
            vkCmdPipelineBarrier2(cmd, &d);
        };
        change(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkDeviceSize at = 0;
        std::vector<VkBufferImageCopy> regions;
        for (size_t i = 0; i < list.size(); ++i) {
            const gx::Texture& t = list[i];
            if (!made) put_texels(static_cast<uint8_t*>(s.staging.mapped) + at, t.rgba, texels[i]);
            regions.clear();
            VkDeviceSize off = made ? ahead->at[i] : at;
            for (uint32_t l = 0, w = t.width, h = t.height; l < t.levels; ++l, w = std::max(1u, w / 2), h = std::max(1u, h / 2)) {
                VkBufferImageCopy r{};
                r.bufferOffset = off;
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
                r.imageExtent = {w, h, 1};
                regions.push_back(r);
                off += VkDeviceSize(w) * h * kTexelBytes[size_t(texels[i])];
            }
            vkCmdCopyBufferToImage(cmd, made ? ahead->staging.buffer : s.staging.buffer, images[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   uint32_t(regions.size()), regions.data());
            at += texel_room(t, texels[i]);
        }
        change(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        for (size_t i = 0; i < list.size(); ++i) {
            const gx::Texture& t = list[i];
            auto old = textures.find(t.id);
            if (old != textures.end()) s.garbage.push_back(old->second);
            textures[t.id] = {images[i], kUploaded, 0, t.lod_shift};
        }
        if (made) {  // (its buffer goes back once the frame's fence passes: recycle)
            s.ahead_staging.push_back(ahead->staging);
            ahead->staging = {}, ahead->images.clear();
        }
    }

    // Each state's DrawConstants (gx.hpp) in s.constants: one for each run of states whose blocks
    // they come from are the same (a stage-1 frame's 1,165 states have a few hundred). Here where
    // each state's are (constants_of) and which state each is made from (constants_from):
    // write_buffers makes them.
    void make_constants(const gx::Frame& f, Slot& s) {
        const size_t n = f.states.size();
        s.constants_of.resize(n);
        s.constants_from.clear();
        uint32_t last[gx::States::kBlocks] = {};
        for (size_t i = 0; i < n; ++i) {
            uint32_t at[gx::States::kBlocks];
            f.states.place(i, at);
            bool same = i > 0;
            for (uint32_t m = gx::kConstantBlocks; m && same; m &= m - 1) same = at[std::countr_zero(m)] == last[std::countr_zero(m)];
            if (!same) s.constants_from.push_back(uint32_t(i));
            s.constants_of[i] = uint32_t(s.constants_from.size()) - 1;
            std::memcpy(last, at, sizeof last);
        }
        ensure(s.constants, std::max<size_t>(1, s.constants_from.size()) * sizeof(gx::DrawConstants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
               &s.constants_place);
        gx::recorder_stats().upload_bytes.fetch_add(s.constants_from.size() * sizeof(gx::DrawConstants), std::memory_order_relaxed);
    }
    // Set 0 of the GX pipelines: the states, and the draws' constants (bound at each draw's offset).
    VkDescriptorSet states_set_for(Slot& s, const Buffer& states, const Buffer& constants) {
        const VkDescriptorSet set = allocate(s, states_layout);
        const VkDescriptorBufferInfo infos[2] = {{states.buffer, 0, VK_WHOLE_SIZE}, {constants.buffer, 0, sizeof(gx::DrawConstants)}};
        VkWriteDescriptorSet wr[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (uint32_t i = 0; i < 2; ++i) {
            wr[i].dstSet = set;
            wr[i].dstBinding = i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            wr[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(gpu.device, 2, wr, 0, nullptr);
        return set;
    }

    // The texture set for these eight views and samplers, made the first time they're asked for.
    VkDescriptorSet texture_set(const TextureSetKey& key, const VkDescriptorImageInfo infos[8]) {
        TextureSet& t = texture_sets[key];
        if (t.set) return t.set;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &textures_layout;
        for (size_t i = 0; !t.set; ++i) {
            if (i == texture_pools.size()) {
                const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 * kTextureSetsAPool};
                VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
                dpi.maxSets = kTextureSetsAPool;
                dpi.poolSizeCount = 1;
                dpi.pPoolSizes = &size;
                VkDescriptorPool pool;
                check(vkCreateDescriptorPool(gpu.device, &dpi, nullptr, &pool), "vkCreateDescriptorPool");
                texture_pools.push_back(pool);
            }
            ai.descriptorPool = texture_pools[i];
            const VkResult r = vkAllocateDescriptorSets(gpu.device, &ai, &t.set);
            if (r == VK_SUCCESS) t.pool = texture_pools[i];
            else if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) check(r, "vkAllocateDescriptorSets");
            else if (i + 1 == texture_pools.size() && texture_pools.size() * kTextureSetsAPool > 2 * kTextureSetsKept)
                rt::fatal(nullptr, "render: %zu texture descriptor sets kept, and no room in their pools for one more", texture_sets.size());
        }
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = t.set;
        w.descriptorCount = 8;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = infos;
        vkUpdateDescriptorSets(gpu.device, 1, &w, 0, nullptr);
        return t.set;
    }
    // The sets naming `view`, which is about to be destroyed (and so no longer in use by the GPU, nor
    // are they). An image only copied to and from has no view, and no set names it.
    void forget_texture_sets(VkImageView view) {
        if (!view) return;
        const uint64_t v = reinterpret_cast<uint64_t>(view);
        std::erase_if(texture_sets, [&](const auto& e) {
            bool names = false;
            for (size_t m = 0; m < 8 && !names; ++m) names = e.first.v[2 * m] == v;
            if (names) check(vkFreeDescriptorSets(gpu.device, e.second.pool, 1, &e.second.set), "vkFreeDescriptorSets");
            return names;
        });
    }
    // All of them (the GPU idle).
    void forget_all_texture_sets() {
        for (const auto& e : texture_sets) check(vkFreeDescriptorSets(gpu.device, e.second.pool, 1, &e.second.set), "vkFreeDescriptorSets");
        texture_sets.clear();
    }

    VkDescriptorSet allocate(Slot& s, VkDescriptorSetLayout layout) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = s.descriptors;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        VkDescriptorSet set;
        const VkResult r = vkAllocateDescriptorSets(gpu.device, &ai, &set);
        if (r == VK_ERROR_OUT_OF_POOL_MEMORY || r == VK_ERROR_FRAGMENTED_POOL) rt::fatal(nullptr, "render: out of descriptor sets in a frame");
        check(r, "vkAllocateDescriptorSets");
        return set;
    }

    // The EFB's picture read as the other pixel format (gx::Packet::kConvert): drawn from
    // the EFB into its twin by the copy shader, pixel for pixel, and the twin is the EFB from
    // then on. (In the middle of the EFB's rendering, like a copy.) With multisampling, from
    // the resolved EFB into every sample of efb_ms (each pixel's converted average).
    void convert(VkCommandBuffer cmd, Slot& s, uint32_t kind) {
        end_efb(cmd);
        if (lazy) settle(cmd, true, false, kResolveColor, {{0, 0}, {efb.width, efb.height}});
        barrier(cmd);
        const bool ms = samples > 1;
        if (!ms && !efb_other.image) {
            if (!Image::try_create(efb_other, gpu, efb.width, efb.height, kColor, kEfbUsage)) {
                if (!std::exchange(convert_said, true)) rt::log("render: not enough graphics memory to read the EFB as another pixel format: left as it is");
                if (!lazy) begin_efb(cmd);
                return;
            }
            host::transition(cmd, efb_other.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = ms ? efb_ms.view : efb_other.view;
        color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {efb.width, efb.height}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        vkCmdBeginRendering(cmd, &ri);
        FullscreenPush p{};
        p.src[2] = p.src[3] = 1.0f;
        p.format = kind == 0 ? 0xFFFEu : 0xFFFDu;
        bind_copy(cmd, s, VkDescriptorImageInfo{efb_sampler, efb.view, VK_IMAGE_LAYOUT_GENERAL}, p, samples);
        const VkViewport vp{0, 0, float(efb.width), float(efb.height), 0, 1};
        const VkRect2D sc{{0, 0}, {efb.width, efb.height}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        if (!ms) std::swap(efb, efb_other);  // (with: the next pass that resolves makes efb anew)
        else stale.color.add({{0, 0}, {efb.width, efb.height}});
        ++traffic.passes, traffic.read += uint64_t{efb.width} * efb.height * 4, traffic.written += uint64_t{efb.width} * efb.height * 4 * samples;
        barrier(cmd);
        if (!lazy) begin_efb(cmd);
    }

    // The copy shader's pipeline for a copy of this kind (copy.frag's FORMAT, FLAGS and FILTERED, from
    // the push constants `p` the copy draws with) into `n` samples a pixel, made the first time one is drawn.
    VkPipeline copy_pipeline(const FullscreenPush& p, uint32_t n) {
        const uint32_t kind[3] = {p.format, p.flags, p.filter[0] != 0 || p.filter[2] != 0 ? 1u : 0u};
        VkPipeline& pipeline = copy_pipelines[uint64_t(kind[0]) | uint64_t(kind[1]) << 32 | uint64_t(kind[2]) << 40 | uint64_t(n) << 48];
        if (!pipeline) {
            const VkSpecializationMapEntry entries[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
            const VkSpecializationInfo si{3, entries, sizeof kind, kind};
            VkPipelineColorBlendAttachmentState b{};
            b.colorWriteMask = 0xF;
            pipeline = make_pipeline(fs_vert, copy_frag, copy_layout, false, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, b, false, false, -1, false, &si,
                                     gx::kLayoutFull, false, false, n);
        }
        return pipeline;
    }
    // The copy shader bound to read `ii`, with the push constants `p` (inside the copy's rendering, into `n` samples a pixel).
    void bind_copy(VkCommandBuffer cmd, Slot& s, const VkDescriptorImageInfo& ii, const FullscreenPush& p, uint32_t n = 1) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_pipeline(p, n));
        VkDescriptorSet set = allocate(s, copy_set_layout);
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = set;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &ii;
        vkUpdateDescriptorSets(gpu.device, 1, &wr, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, copy_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    }

    // `picture`: for a picture between frames (render_between): a texture copy only
    // clears, and the copy to the frame buffer goes to that picture.
    // `clear`: what it clears is cleared here (else by the segment after it: Slot::segments).
    // `from`: FSR 3's frame generation: the frame made, in the EFB's place (nothing cleared after).
    void copy(VkCommandBuffer cmd, Slot& s, const gx::Copy& c, Image* picture = nullptr, bool clear = true, VkImageView from = VK_NULL_HANDLE) {
        if (picture && !c.to_xfb) {
            if (clear) clear_after(cmd, c);
            return;
        }
        end_efb(cmd);
        if (lazy) {  // what it reads, and what is owed that its own clear won't cover
            const bool reads_depth = c.from_depth && !c.to_xfb;
            const auto left = [&](const std::optional<gx::Copy>& owed) { return owed && !covers(efb_rect(c.src), efb_rect(owed->src)); };
            settle(cmd, !reads_depth || (c.clear && (clears_color(c) ? left(owed_color) : c.clear_color || c.clear_alpha)),
                   reads_depth || (c.clear && c.clear_depth && left(owed_depth)), reads_depth ? kResolveDepth : kResolveColor, read_by(c));
        }
        barrier(cmd);
        const uint32_t w = std::max(1u, c.dest_width * xscale), h = std::max(1u, c.dest_height * scale);
        Image* target;
        if (c.to_xfb) {
            if (!picture) watch_xfb(c);
            Image& x = picture ? *picture : xfbs[c.dest & 0x1FFFFFFFu];
            if (x.width != w || x.height != h) {
                if (x.image) s.garbage.push_back({x, kXfb, 0});
                x = obtain(w, h, 1, kXfb);
            }
            target = &x;
        } else {
            auto old = textures.find(c.texture);
            if (old != textures.end()) s.garbage.push_back(old->second);
            textures[c.texture] = {obtain(w, h, 1, kCopied), kCopied, 0};
            target = &textures[c.texture].image;
        }
        host::transition(cmd, target->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = target->view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        vkCmdBeginRendering(cmd, &ri);
        const VkViewport vp{0, 0, float(w), float(h), 0, 1};
        const VkRect2D sc{{0, 0}, {w, h}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        FullscreenPush p{};
        p.src[0] = float(c.src[0]) / kEfbWidth;
        p.src[1] = float(c.src[1]) / kEfbHeight;
        p.src[2] = float(c.src[2]) / kEfbWidth;
        p.src[3] = float(c.src[3]) / kEfbHeight;
        p.format = c.to_xfb ? 0xFFFFu : c.format;
        p.flags = (c.half_scale ? 1u : 0u) | (c.from_depth && !c.to_xfb ? 2u : 0u) | (c.efb_alpha ? 4u : 0u) | (true_color ? 8u : 0u) |
                  (c.efb_rgb565 && !c.from_depth ? 16u : 0u);
        p.gamma = c.gamma;
        for (int i = 0; i < 3; ++i) p.filter[i] = c.filter[i];
        // The copy to the frame buffer's vertical (deflicker) filter weighs the console's lines, so at a
        // render resolution above 1x it blurs across several rows of the sharper picture: there it
        // keeps only the line itself. Copies with other weights (effects) and texture copies keep
        // theirs. (From Wii Sports QilinRecomp.)
        if (c.to_xfb && scale > 1 && c.filter[0] + c.filter[1] + c.filter[2] == 64) p.filter[0] = p.filter[2] = 0, p.filter[1] = 64;
        // Without the clamp bits the hardware reads past the rectangle, into the EFB around it.
        p.line = 1.0f / float(kEfbHeight);
        p.clamp_top = (float(c.clamp_top ? c.src[1] : 0) + 0.5f) / float(kEfbHeight);
        p.clamp_bottom = (float(c.clamp_bottom ? c.src[1] + c.src[3] : int(kEfbHeight)) - 0.5f) / float(kEfbHeight);
        if (scene.drawing) {  // FSR 3's scene: the EFB's pixels are where it is drawn, smaller
            p.src[0] *= scene.kx, p.src[2] *= scene.kx, p.src[1] *= scene.ky, p.src[3] *= scene.ky;
            p.line *= scene.ky, p.clamp_top *= scene.ky, p.clamp_bottom *= scene.ky;
        }
        bind_copy(cmd, s, c.from_depth && !c.to_xfb ? VkDescriptorImageInfo{efb_depth_sampler, efb_depth.view, VK_IMAGE_LAYOUT_GENERAL}
                                                    : VkDescriptorImageInfo{efb_sampler, from ? from : efb.view, VK_IMAGE_LAYOUT_GENERAL}, p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        host::transition(cmd, target->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         c.to_xfb ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (copy_dumps && !c.to_xfb) {  // BILLY_PROBE: this copy's texture, as the draws after it sample it
            CopyDump dmp{Buffer::host_visible(gpu, VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT), w, h, c.format};
            host::transition(cmd, target->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {w, h, 1};
            vkCmdCopyImageToBuffer(cmd, target->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dmp.buf.buffer, 1, &r);
            host::transition(cmd, target->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            copy_dumps->push_back(std::move(dmp));
        }
        if (c.to_memory && !c.to_xfb) read_back(cmd, s, c, *target);
        barrier(cmd);
        if (!lazy) begin_efb(cmd);
        if (clear && !from) clear_after(cmd, c);
    }
    // A copy's clear colour channel i as the EFB holds it: the console keeps only the top six bits a
    // channel of an RGBA6 EFB, and five, six and five of an RGB565 one, which gx.frag writes as n/63
    // and n/31 and copy.frag reads back so (in true colour, all eight bits, as drawing keeps them).
    float clear_channel(const gx::Copy& c, int i) const {
        const unsigned v = c.clear_rgba[i];
        if (true_color) return float(v) / 255.0f;
        if (c.efb_alpha) return float(v >> 2) / 63.0f;
        if (c.efb_rgb565 && i < 3) return i == 1 ? float(v >> 2) / 63.0f : float(v >> 3) / 31.0f;
        return float(v) / 255.0f;
    }
    // What a copy clears of the EFB once it is made: now, inside the EFB's rendering, or, planned, owed
    // to the next pass (copy() settled what this doesn't cover).
    void clear_after(VkCommandBuffer cmd, const gx::Copy& c) {
        if (!lazy) return clear_now(cmd, c);
        const VkRect2D r = efb_rect(c.src);
        if (!c.clear || !r.extent.width || !r.extent.height) return;
        if (c.clear_color || c.clear_alpha) owed_color = c, owed_color->clear_depth = false;
        if (c.clear_depth) owed_depth = c, owed_depth->clear_color = owed_depth->clear_alpha = false;
    }
    void clear_now(VkCommandBuffer cmd, const gx::Copy& c) {
        if (c.clear && (c.clear_color || c.clear_alpha || c.clear_depth)) {
            unsigned mask = (c.clear_color ? 7u : 0u) | (c.clear_alpha ? 8u : 0u);
            // An EFB without alpha (RGB8, RGB565, Z24) never has the alpha it holds read (its copies
            // read 255, blending 1, a change of format the colour alone): clearing it with the colour
            // lets the colour take the GPU's own clear rather than a draw over the rectangle (on a
            // tiled GPU, a Pi's or a phone's, nearly free where the draw costs a pass over it).
            if (!c.efb_alpha && mask == 7u) mask = 15u;
            if (mask == 15u || mask == 0u) {
                // All of the colour, or none, and the depth: the GPU's own clear (no
                // pixel shader; a GPU can clear a whole surface without writing it
                // pixel by pixel). Exactly the values the clear pipeline writes.
                VkRect2D cs = efb_rect(c.src);
                if (cs.extent.width && cs.extent.height) {
                    VkClearAttachment a[2];
                    uint32_t n = 0;
                    if (mask == 15u) {
                        a[n] = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
                        for (int i = 0; i < 4; ++i) a[n].clearValue.color.float32[i] = clear_channel(c, i);
                        ++n;
                    }
                    if (c.clear_depth) {
                        a[n] = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, {}};
                        a[n].clearValue.depthStencil = {float(c.clear_z) / 16777216.0f, 0};
                        ++n;
                    }
                    const VkClearRect r{cs, 0, 1};
                    if (n) vkCmdClearAttachments(cmd, n, a, 1, &r);
                }
                return;
            }
            VkRect2D cs = efb_rect(c.src);
            if (!cs.extent.width || !cs.extent.height) return;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, clear_pipeline(mask, c.clear_depth));
            set_stencil(cmd, Stencil::kOff, 0);
            vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
            vkCmdSetDepthTestEnable(cmd, c.clear_depth);
            vkCmdSetDepthWriteEnable(cmd, c.clear_depth);
            vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_ALWAYS);
            // (The topology is dynamic in the clear pipeline too: left alone it was the last draw's,
            // lines or points, or never set in a frame that starts with a clear: VUID-vkCmdDraw-None-07842.)
            vkCmdSetPrimitiveTopology(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
            // (The viewport is the clamped rectangle too: the same pixels, as the clear is one value, but
            // the raw one widened can pass the device's largest viewport, VUID-VkViewport-width-01771.)
            const VkViewport cv{float(cs.offset.x), float(cs.offset.y), float(cs.extent.width), float(cs.extent.height), 0, 1};
            vkCmdSetViewport(cmd, 0, 1, &cv);
            vkCmdSetScissor(cmd, 0, 1, &cs);
            FullscreenPush q{};
            for (int i = 0; i < 4; ++i) q.color[i] = clear_channel(c, i);
            q.depth = float(c.clear_z) / 16777216.0f;
            vkCmdPushConstants(cmd, clear_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof q, &q);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }
    }

    // A small copy for the CPU: one texel of each of its pixels (the middle
    // one, above the console's resolution) into the slot's buffer.
    void read_back(VkCommandBuffer cmd, Slot& s, const gx::Copy& c, const Image& target) {
        constexpr VkDeviceSize kRoom = 4096;  // 64 copies a frame
        if (c.dest_width == 0 || c.dest_height == 0) {  // (half scale of a line or a column: no pixel)
            gx::cpu_copy_submitted(c.dest, 0, nullptr, 0, 0);
            gx::cpu_copies_reached(0);
            return;
        }
        if (!s.readback.buffer) s.readback = Buffer::host_visible(gpu, kRoom, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const VkDeviceSize at = s.readbacks.empty() ? 0 : s.readbacks.back().at + 64;
        if (at + 64 > kRoom) {
            static bool said = false;
            approximated(said, "more than 64 EFB copies for the CPU in a frame: the rest aren't written to memory");
            gx::cpu_copy_submitted(c.dest, 0, nullptr, 0, 0);  // (not waited for)
            gx::cpu_copies_reached(0);
            return;
        }
        VkBufferImageCopy regions[16];
        uint32_t n = 0;
        for (uint32_t y = 0; y < c.dest_height; ++y)
            for (uint32_t x = 0; x < c.dest_width; ++x) {
                VkBufferImageCopy& r = regions[n++] = {};
                r.bufferOffset = at + 4 * (y * 4 + x);
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r.imageOffset = {int32_t(x * xscale + xscale / 2), int32_t(y * scale + scale / 2), 0};
                r.imageExtent = {1, 1, 1};
            }
        host::transition(cmd, target.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vkCmdCopyImageToBuffer(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.readback.buffer, n, regions);
        host::transition(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        s.readbacks.push_back({at, c.dest & 0x1FFFFFFFu, c.dest_width, c.dest_height});
    }
    // The copies for the CPU recorded since the last of them were handed over go to the GPU
    // now, in a submission of their own that signals the next ticket (`cpu_timeline`): the
    // game's thread waits for that to read them (texture.hpp), not for the rest of the frame,
    // which the next command buffer of the slot records. Inside the EFB's rendering; returns
    // the command buffer to go on with.
    VkCommandBuffer submit_cpu_copies(VkCommandBuffer cmd, Slot& s) {
        end_efb(cmd);
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};  // the read-back buffer, for the host
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &d);
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        submit(cmd, VK_NULL_HANDLE, ++cpu_ticket);
        hand_readbacks(s);
        if (s.parts_used == s.parts.size()) {
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = s.pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            VkCommandBuffer more;
            check(vkAllocateCommandBuffers(gpu.device, &cai, &more), "vkAllocateCommandBuffers");
            s.parts.push_back(more);
        }
        VkCommandBuffer next = s.parts[s.parts_used++];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(next, &bi), "vkBeginCommandBuffer");  // (the pool resets it)
        barrier(next);
        if (!lazy) begin_efb(next);
        return next;
    }
    // The slot's copies for the CPU not yet handed over: ready at the current ticket.
    void hand_readbacks(Slot& s) {
        for (; s.readbacks_handed < s.readbacks.size(); ++s.readbacks_handed) {
            const Slot::Readback& r = s.readbacks[s.readbacks_handed];
            gx::cpu_copy_submitted(r.dest, cpu_ticket, static_cast<const uint8_t*>(s.readback.mapped) + r.at, r.width, r.height);
        }
    }
    // The frame's depth at this point, for the CPU's peeks (Frame::z_at): drawn at the console's
    // resolution through the copy shader (a depth copy as RGBA8: Z's bytes, high first; one
    // sample a console pixel at any scale or widening), then read back into a buffer of its own.
    // Nothing waits for it: the CPU reads it once the frame's fence has passed (publish_z).
    // Inside the EFB's rendering, as a copy.
    void keep_z(VkCommandBuffer cmd, Slot& s, bool z16) {
        end_efb(cmd);
        if (lazy) settle(cmd, false, true, kResolveDepth, {{0, 0}, {efb.width, efb.height}});
        barrier(cmd);
        if (!z_image.image) z_image = Image::create(gpu, gx::kEfbZWidth, gx::kEfbZHeight, kColor, kCopied);
        const auto taken = [&](int i) {
            if (i == z_shown) return true;
            for (const Slot& t : slots)
                if (t.z_buffer == i) return true;
            return false;
        };
        int k = 0;
        while (taken(k)) ++k;  // (of one more than the slots, one is free)
        Buffer& b = z_buffers[k];
        if (!b.buffer) b = Buffer::host_visible(gpu, VkDeviceSize(gx::kEfbZWidth) * gx::kEfbZHeight * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        s.z_buffer = k, s.z_frame = frames, s.z16 = z16;
        host::transition(cmd, z_image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = z_image.view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {gx::kEfbZWidth, gx::kEfbZHeight}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        vkCmdBeginRendering(cmd, &ri);
        const VkViewport vp{0, 0, float(gx::kEfbZWidth), float(gx::kEfbZHeight), 0, 1};
        const VkRect2D sc{{0, 0}, {gx::kEfbZWidth, gx::kEfbZHeight}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        FullscreenPush p{};
        p.src[2] = p.src[3] = 1.0f;
        p.format = 6;  // RGBA8: the bytes as they are
        p.flags = 2;   // of depth
        p.gamma = 1.0f;
        p.filter[1] = 64;
        p.line = 1.0f / float(kEfbHeight);
        p.clamp_top = 0.5f / float(kEfbHeight);
        p.clamp_bottom = (float(kEfbHeight) - 0.5f) / float(kEfbHeight);
        bind_copy(cmd, s, VkDescriptorImageInfo{efb_depth_sampler, efb_depth.view, VK_IMAGE_LAYOUT_GENERAL}, p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        host::transition(cmd, z_image.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {gx::kEfbZWidth, gx::kEfbZHeight, 1};
        vkCmdCopyImageToBuffer(cmd, z_image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.buffer, 1, &r);
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};  // the buffer, for the host
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &d);
        barrier(cmd);
        if (!lazy) begin_efb(cmd);
        static bool said = false;
        if (!said) said = true, rt::log("render: keeping the EFB's depth for the CPU's peeks (from frame %llu)", static_cast<unsigned long long>(frames));
    }
    // Depth kept by frames the GPU has finished: the newest becomes the one the CPU reads.
    void publish_z() {
        Slot* order[kMaxSlots];
        for (unsigned i = 0; i < kMaxSlots; ++i) order[i] = &slots[i];
        std::sort(order, order + kMaxSlots, [](const Slot* x, const Slot* y) { return x->z_frame < y->z_frame; });
        for (Slot* each : order) {  // (oldest first, so the newest is shown)
            Slot& a = *each;
            if (a.z_buffer < 0 || vkGetFenceStatus(gpu.device, a.fence) != VK_SUCCESS) continue;
            if (z_shown < 0 || a.z_frame >= z_shown_frame) {
                gx::z_kept(static_cast<const uint8_t*>(z_buffers[a.z_buffer].mapped), a.z16);
                z_shown = a.z_buffer, z_shown_frame = a.z_frame;
            }
            a.z_buffer = -1;
        }
    }
    // Copies for the CPU the GPU has passed, without waiting for it: to guest memory (where the
    // game's thread hasn't put them already).
    void poll_readbacks() {
        uint64_t value = 0;
        if (cpu_timeline && vkGetSemaphoreCounterValue(gpu.device, cpu_timeline, &value) == VK_SUCCESS) gx::cpu_copies_reached(value);
    }
    static bool wait_ticket(void* context, uint64_t ticket, uint64_t timeout_ns) {
        const Impl& r = *static_cast<const Impl*>(context);
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &r.cpu_timeline;
        wi.pValues = &ticket;
        return vkWaitSemaphores(r.gpu.device, &wi, timeout_ns) == VK_SUCCESS;
    }

    // A draw's viewport at the internal scale (sx across, sy down); false where it's empty or one the
    // device can't take (VUIDs 01771-01777: wider or taller than maxViewportDimensions, past
    // viewportBoundsRange, or not a number, from XF registers left wild): that draw is skipped.
    bool draw_viewport(const gx::Draw& d, float sx, float sy, VkViewport& vp) const {
        vp = {d.viewport[0] * sx, d.viewport[1] * sy, d.viewport[2] * sx, d.viewport[3] * sy,
              std::clamp(d.viewport[4], 0.0f, 1.0f), std::clamp(d.viewport[5], 0.0f, 1.0f)};
        const VkPhysicalDeviceLimits& l = gpu.properties.limits;
        const float lo = l.viewportBoundsRange[0], hi = l.viewportBoundsRange[1];
        return vp.width > 0.0f && vp.height > 0.0f && vp.width <= float(l.maxViewportDimensions[0]) &&
               vp.height <= float(l.maxViewportDimensions[1]) && vp.x >= lo && vp.y >= lo && vp.x + vp.width <= hi &&
               vp.y + vp.height <= hi && vp.minDepth == vp.minDepth && vp.maxDepth == vp.maxDepth;  // (NaN fails each)
    }

    // A rectangle of the console's EFB pixels (x, y, width, height) in the EFB, clamped to it: in
    // FSR 3's scene, where the scene is drawn (its top left, smaller when upscaling).
    VkRect2D efb_rect(const int32_t* r) const {
        int64_t x0 = int64_t(r[0]) * xscale, y0 = int64_t(r[1]) * scale, x1 = x0 + int64_t(r[2]) * xscale, y1 = y0 + int64_t(r[3]) * scale;
        if (scene.drawing) {
            x0 = std::llround(double(x0) * scene.kx), x1 = std::llround(double(x1) * scene.kx);
            y0 = std::llround(double(y0) * scene.ky), y1 = std::llround(double(y1) * scene.ky);
        }
        const auto at = [](int64_t v) { return int32_t(std::clamp<int64_t>(v, INT32_MIN / 2, INT32_MAX / 2)); };
        VkRect2D out{{at(x0), at(y0)}, {uint32_t(std::max<int64_t>(0, at(x1) - at(x0))), uint32_t(std::max<int64_t>(0, at(y1) - at(y0)))}};
        clamp_rect(out);
        return out;
    }
    void clamp_rect(VkRect2D& r) const {
        const int32_t W = int32_t(efb.width), H = int32_t(efb.height);
        int32_t x0 = std::clamp(r.offset.x, 0, W), y0 = std::clamp(r.offset.y, 0, H);
        int32_t x1 = std::clamp(r.offset.x + int32_t(r.extent.width), 0, W), y1 = std::clamp(r.offset.y + int32_t(r.extent.height), 0, H);
        r = {{x0, y0}, {uint32_t(std::max(0, x1 - x0)), uint32_t(std::max(0, y1 - y0))}};
    }

    // BILLY_PROBE's log: every packet that changed the pixel (slot i+1 is
    // after packet i), with the draw's blend, depth, TEV and texture state.
    void report_probe(const gx::Frame& f, const uint8_t* data, size_t count) {
        const auto at = [&](size_t i) { return data + i * 8; };
        for (size_t i = 0; i < f.copies.size(); ++i) {
            const gx::Copy& c = f.copies[i];
            rt::log("copy %llu: %s src %d,%d %dx%d -> %ux%u format %X%s gamma %.1f filter %u/%u/%u%s%s%s%s texture %d at %08X", static_cast<unsigned long long>(i),
                    c.to_xfb ? "XFB" : "texture", c.src[0], c.src[1], c.src[2], c.src[3], c.dest_width, c.dest_height, c.format,
                    c.half_scale ? " half" : "", c.gamma, c.filter[0], c.filter[1], c.filter[2], c.from_depth ? " depth" : "",
                    c.efb_alpha ? " alpha" : "", c.clamp_top ? " clamp-top" : "", c.clamp_bottom ? " clamp-bottom" : "", c.texture, c.dest);
        }
        for (size_t i = 0; i + 1 <= count && i < f.packets.size(); ++i) {
            const uint8_t *a = at(i), *b = at(i + 1);
            if (std::memcmp(a, b, 8) == 0) continue;
            float za, zb;
            std::memcpy(&za, a + 4, 4), std::memcpy(&zb, b + 4, 4);
            const gx::Packet& pk = f.packets[i];
            if (pk.kind == gx::Packet::kConvert) {
                rt::log("probe #%llu the pixel format, %s: rgba %u,%u,%u,%u -> %u,%u,%u,%u", static_cast<unsigned long long>(i),
                        pk.index == 0 ? "RGB8 to RGBA6" : "RGBA6 to RGB8", a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
                continue;
            }
            if (pk.kind == gx::Packet::kCopy) {
                const gx::Copy& c = f.copies[pk.index];
                rt::log("probe #%llu copy%s: rgba %u,%u,%u,%u -> %u,%u,%u,%u  z %.7f -> %.7f", static_cast<unsigned long long>(i), c.clear ? " (clears)" : "",
                        a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], za, zb);
                continue;
            }
            const gx::Draw& d = f.draws[pk.index];
            const gx::State st = f.states[d.state];  // (a copy: the frame keeps its states as blocks)
            const auto& bp = st.bp;
            const auto reg = [&](unsigned r) { return bp[r / 4][r % 4]; };
            const unsigned stages = ((reg(0x00) >> 10) & 15) + 1;
            rt::log("probe #%llu draw %u (primitive %u): rgba %u,%u,%u,%u -> %u,%u,%u,%u  z %.7f -> %.7f", static_cast<unsigned long long>(i), pk.index, d.primitive, a[0], a[1], a[2], a[3], b[0], b[1],
                    b[2], b[3], za, zb);
            rt::log("    blend %u src %u dst %u op %u mask %X logic %u | z test %u write %u func %u | %u vertices, cull %u, has %X",
                    d.pipeline.blend, d.pipeline.src, d.pipeline.dst, d.pipeline.op, d.pipeline.write_mask, d.pipeline.logic,
                    d.depth_test, d.depth_write, d.depth_func, d.index_count, d.cull, d.has);
            rt::log("    genmode %06X zmode(40) %06X blend(41) %06X dstalpha(42) %06X pe(43) %06X alphacmp(F3) %06X fog(EE-F2) %06X %06X",
                    reg(0x00), reg(0x40), reg(0x41), reg(0x42), reg(0x43), reg(0xF3), reg(0xEE), reg(0xF2));
            for (int k = 0; k < 4; ++k)
                rt::log("    konst %d: %d,%d,%d,%d  reg %d: %d,%d,%d,%d", k, st.konst[k][0], st.konst[k][1], st.konst[k][2],
                        st.konst[k][3], k, st.tev_regs[k][0], st.tev_regs[k][1], st.tev_regs[k][2], st.tev_regs[k][3]);
            rt::log("    channels %u: color0 %06X alpha0 %06X color1 %06X alpha1 %06X  amb0 %d,%d,%d,%d mat0 %d,%d,%d,%d",
                    st.xf[0][0], st.xf[0][1], st.xf[0][3], st.xf[0][2], st.xf[1][0], st.materials[0][0], st.materials[0][1],
                    st.materials[0][2], st.materials[0][3], st.materials[2][0], st.materials[2][1], st.materials[2][2], st.materials[2][3]);
            for (int l = 0; l < 8; ++l) {
                const auto& L = st.lights[l];
                rt::log("    light %d: color %g,%g,%g,%g cosatt %g,%g,%g distatt %g,%g,%g pos %g,%g,%g dir %g,%g,%g", l, L.color[0],
                        L.color[1], L.color[2], L.color[3], L.cosatt[0], L.cosatt[1], L.cosatt[2], L.distatt[0], L.distatt[1],
                        L.distatt[2], L.pos[0], L.pos[1], L.pos[2], L.dir[0], L.dir[1], L.dir[2]);
            }
            for (unsigned t = 0; t < stages; ++t)
                rt::log("    stage %u: order %06X color %06X alpha %06X ind %06X ksel %06X", t,
                        (reg(0x28 + t / 2) >> (t % 2 ? 12 : 0)) & 0xFFF, reg(0xC0 + 2 * t), reg(0xC1 + 2 * t), reg(0x10 + t),
                        reg(0xF6 + t / 2));
            for (int m = 0; m < 8; ++m)
                if (d.textures[m] >= 0)
                    rt::log("    texmap %d: id %d, image0 %06X mode0 %06X mode1 %06X at %08X", m, d.textures[m], reg((m < 4 ? 0x88 : 0xA8) + m % 4),
                            reg((m < 4 ? 0x80 : 0xA0) + m % 4), reg((m < 4 ? 0x84 : 0xA4) + m % 4), (reg((m < 4 ? 0x94 : 0xB4) + m % 4) & 0xFFFFFF) << 5);
        }
    }

    // Renderer::request_scale and set_msaa, at a frame's start: nothing of ours is on the GPU once
    // it is idle, so the EFB (and its twin, made again when next needed) can be replaced. The colour
    // is carried over, filtered (from the samples resolved, into every new sample); the depth is
    // cleared to the far plane.
    void apply_scale() {
        const unsigned to = fitting(wanted_scale ? wanted_scale : asked_scale ? asked_scale : scale);
        wanted_scale = 0;
        // Across: enough whole columns for the widened picture (16:9 on the game's 4:3 is 1.33 times: 2 at 1x, 3 at 2x).
        const unsigned to_x = columns(to);
        if (to == scale && to_x == xscale && wanted_samples == samples) {
            refused = {};  // (what is asked for now fits: one refused before is tried again when it is asked for again)
            return;
        }
        if (refused == Refused{to, to_x, wanted_samples}) return;
        vkDeviceWaitIdle(gpu.device);
        poll_readbacks();  // (made at the old scale: finished with it)
        // The EFB for pictures between frames is made again at the new size when next needed; the
        // frame held was drawn at the old one (and its pipelines with the old samples), so it has no
        // more pictures between, nor is it drawn again (take_real_copy).
        if (efb_between.image) efb_between.destroy(gpu), destroy_depth(efb_depth_between, efb_depth_between_rt);
        destroy_samples(efb_ms_between, efb_depth_ms_between, efb_depth_ms_between_rt);
        can_blend = can_replay = false;
        // (Made before the old ones go: with no room for them the EFB stays as it is, and the player is told.)
        EfbImages made;
        if (!make_efb(made, kEfbWidth * to_x, kEfbHeight * to, wanted_samples)) {
            rt::log("render: not enough graphics memory for %ux (%u columns, multisampling %ux): still %ux", to, to_x, wanted_samples, scale);
            refused = {to, to_x, wanted_samples}, short_of = to;
            return;
        }
        refused = {};
        if (owed_color || owed_depth) one_time([&](VkCommandBuffer cmd) { barrier(cmd), settle(cmd, true, true); });  // (the picture goes on into the new images)
        Image old = efb, old_depth = efb_depth, old_ms = efb_ms, old_depth_ms = efb_depth_ms;
        VkImageView old_depth_rt = efb_depth_rt, old_depth_ms_rt = efb_depth_ms_rt;
        const bool new_samples = wanted_samples != samples;
        if (new_samples)
            rt::log("render: multisampling %ux (was %ux)", wanted_samples, samples);
        scale = to, xscale = to_x, samples = wanted_samples;
        efb = made.color, efb_depth = made.depth, efb_depth_rt = made.depth_rt;
        efb_ms = made.color_ms, efb_depth_ms = made.depth_ms, efb_depth_ms_rt = made.depth_ms_rt;
        one_time([&](VkCommandBuffer cmd) {
            if (old_ms.image) {  // (a frame's last pass resolves nothing: the picture is in the samples)
                const VkImageResolve whole{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {old.width, old.height, 1}};
                vkCmdResolveImage(cmd, old_ms.image, VK_IMAGE_LAYOUT_GENERAL, old.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
                barrier(cmd);
            }
            host::transition(cmd, efb.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            host::transition(cmd, efb_depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, depth_aspects());
            VkImageBlit whole{};
            whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            whole.srcOffsets[1] = {int32_t(old.width), int32_t(old.height), 1};
            whole.dstOffsets[1] = {int32_t(efb.width), int32_t(efb.height), 1};
            vkCmdBlitImage(cmd, old.image, VK_IMAGE_LAYOUT_GENERAL, efb.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole, VK_FILTER_LINEAR);
            const VkClearDepthStencilValue far{1.0f, 0};
            const VkImageSubresourceRange d{depth_aspects(), 0, 1, 0, 1};
            vkCmdClearDepthStencilImage(cmd, efb_depth.image, VK_IMAGE_LAYOUT_GENERAL, &far, 1, &d);
            clear_samples(cmd, efb_ms, efb_depth_ms, nullptr);
            fill_samples(cmd, slots[0]);
        });
        stale = {};  // (the same in both)
        vkDeviceWaitIdle(gpu.device);  // the old images were read by that
        old.destroy(gpu);
        destroy_depth(old_depth, old_depth_rt);
        destroy_samples(old_ms, old_depth_ms, old_depth_ms_rt);
        if (efb_other.image) efb_other.destroy(gpu);
        if (new_samples) requeue_pipelines();
    }
    // The pipelines for a new number of samples (apply_scale, the GPU idle): every one asked for so far
    // made again as at start-up, the ubershader's now and the specialised ones by the workers. Those
    // for the old number stay (a change back costs nothing).
    void requeue_pipelines() {
        ++pipelines_version;
        if (specialize != Specialize::kAsync) return;  // (made as draws need them)
        take_done();
        std::vector<gx::PipelineKey> uber;
        for (const PipelineKey& k : uber_requested)
            if (k.samples != samples) uber.push_back(k.k);
        std::vector<SpecKey> spec;
        for (const SpecKey& k : requested)
            if (k.samples != samples) spec.push_back({k.k, k.shape, k.flags, samples});
        const auto t0 = std::chrono::steady_clock::now();
        unsigned built = 0;
        for (const gx::PipelineKey& k : uber)
            if (uber_requested.insert({k, samples}).second) {
                VkPipeline& p = pipelines[{k, samples}];
                if (!p) p = build_gx(k, nullptr, 0, samples), ++built;
            }
        std::erase_if(spec, [this](const SpecKey& k) { return !requested.insert(k).second; });
        rt::log("pipelines: %u of the ubershader's built again for %ux multisampling in %.0f ms, %zu specialised queued", built, samples,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), spec.size());
        {
            std::lock_guard lock(spec_lock);
            for (const SpecKey& k : spec) spec_queue.push_back({false, k});
        }
        spec_wake.notify_all();
    }

    void render(gx::Frame& f) {
        if (!keep_replay) discard_held();  // (back to the game's own frames: the frames held are history no pair may start from)
        apply_scale();
        collect_specialized(f);
        give_back_unused();
        poll_readbacks();  // the last frame's, if the GPU is done with it
        publish_z();       // (likewise)
        // Pictures between frames read the slots' buffers, sets and images: none may be left drawing.
        if (held) {
            const VkFence fences[2] = {between[0].fence, between[1].fence};
            host::wait_fences(gpu, 2, fences, "a picture between frames");
        }
        slot = (slot + 1) % slot_count();
        Slot& s = slots[slot];
        const uint64_t w0 = gx::now_ns();  // the GPU finishing the frame slot_count() frames back
        host::wait_fences(gpu, 1, &s.fence, "a frame's drawing");
        poll_readbacks();  // (the slot's are all passed: its buffer is free again)
        publish_z();
        s.readbacks.clear(), s.readbacks_handed = 0, s.parts_used = 0;
        gx::recorder_stats().gpu_wait_ns.fetch_add(gx::now_ns() - w0, std::memory_order_relaxed);
        if (timed[slot]) {  // the frame this slot drew last: done (its fence passed)
            uint64_t t[2];
            if (vkGetQueryPoolResults(gpu.device, timestamps, slot * 2, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) ==
                VK_SUCCESS) {
                gx::recorder_stats().gpu_ns.fetch_add(static_cast<uint64_t>(double((t[1] - t[0]) & tick_mask) * ns_per_tick),
                                                      std::memory_order_relaxed);
                gx::recorder_stats().gpu_timed.fetch_add(1, std::memory_order_relaxed);
            }
            timed[slot] = false;
        }
        recycle(s);
        if (texture_sets.size() > kTextureSetsKept) {  // (seldom: a set lasts as long as its images)
            vkDeviceWaitIdle(gpu.device);  // (the other slots' frames and pictures between may use them)
            forget_all_texture_sets();
        }
        check(vkResetDescriptorPool(gpu.device, s.descriptors, 0), "vkResetDescriptorPool");
        const uint64_t upload0 = gx::now_ns();
        // One buffer: the full vertices, the compact ones of each kind, then zeros for the
        // attributes the compact layout lacks.
        const size_t full_bytes = f.vertices.size() * sizeof(gx::Vertex), small_bytes = f.small.size() * sizeof(gx::SmallVertex),
                     tiny_bytes = f.tiny.size() * sizeof(gx::TinyVertex), ground_bytes = f.ground.size() * sizeof(gx::GroundVertex),
                     lit_bytes = f.lit.size() * sizeof(gx::LitVertex);
        small_at = full_bytes;
        tiny_at = full_bytes + small_bytes;
        ground_at = tiny_at + tiny_bytes;
        lit_at = ground_at + ground_bytes;
        zeros_at = lit_at + lit_bytes;
        constants_at = zeros_at + 64;
        plan_scene(f, s);
        ground_instance.assign(f.draws.size(), 0);
        uint32_t grounds = 0;
        for (size_t i = 0; i < f.draws.size(); ++i)
            if (has_constants(f.draws[i].pipeline.small_vertices)) ground_instance[i] = grounds++;
        const size_t vertex_bytes = constants_at + size_t(grounds) * sizeof(GroundConstants);
        ensure(s.vertices, vertex_bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &s.vertices_place);
        ensure(s.indices, std::max<size_t>(1, f.indices.size()) * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &s.indices_place);
        // The states as the frame keeps them: each block once (each draw pushes where its state's are:
        // state.glsl). A held frame's then room for the blocks a picture between makes (at most every
        // blended block of every state: interp.hpp); every frame's then the vector saying whether a
        // picture's table follows, and a held frame's room for that.
        const size_t state_bytes = f.states.gpu_bytes();
        s.between_room = keep_replay ? f.states.size() * size_t(std::popcount(interp::kBlendedBlocks)) * gx::States::kBlock : 0;
        s.table_at = state_bytes + s.between_room;
        ensure(s.states, s.table_at + 16 + (keep_replay ? f.states.size() * kTableRow : 0),
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &s.states_place, state_bytes + 16);
        static_assert(sizeof(Push) <= 128, "push constants: Vulkan promises 128 bytes");
        make_constants(f, s);
        // A small frame (a menu's, a logo's: tens of KB) is written here: waking the writer and waiting
        // for it would cost more than the writing.
        constexpr size_t kWriteHere = 256 * 1024;
        if (vertex_bytes + f.indices.size() * 4 + state_bytes + 16 + s.constants_from.size() * sizeof(gx::DrawConstants) < kWriteHere)
            write_buffers(f, s);
        else
            post_writing(f, s);
        const size_t kept_bytes = upload_kept(s, f);
        {
            auto& st = gx::recorder_stats();
            st.upload_ns.fetch_add(gx::now_ns() - upload0, std::memory_order_relaxed);  // (this thread's part; write_buffers adds its own)
            st.upload_bytes.fetch_add(vertex_bytes + f.indices.size() * 4 + state_bytes + kept_bytes, std::memory_order_relaxed);
            st.upload_state_bytes.fetch_add(state_bytes, std::memory_order_relaxed);
        }

        check(vkResetFences(gpu.device, 1, &s.fence), "vkResetFences");
        check(vkResetCommandBuffer(s.cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkCommandBuffer cmd = s.cmd;
        check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        if (timestamps) {
            vkCmdResetQueryPool(cmd, timestamps, slot * 2, 2);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, timestamps, slot * 2);
        }
        upload(cmd, s, f);
        barrier(cmd);

        const VkDescriptorSet states_set = states_set_for(s, s.states, s.constants);
        uint32_t bound_constants = 0;  // the offset set 0 was last bound with (with need_bind: none yet)

        VkPipeline bound = VK_NULL_HANDLE;
        gx::PipelineKey blend_key{};  // the blend state last set (dynamic blend)
        bool blend_set = false;
        unused_sampler = sampler(gx::Sampler{});  // (samplers are remade when the anisotropy changes)
        VkDescriptorSet bound_textures = VK_NULL_HANDLE;
        // What the last draw set, so a draw that changes nothing records
        // nothing (most draws share their neighbours' textures and state).
        // Copies bind pipelines of their own: everything is set again after one.
        bool same_valid = false;
        int32_t last_textures[8]{};  // (read only once same_valid is set; zeroed so GCC sees no uninitialised read)
        gx::Sampler last_samplers[8]{};
        VkViewport last_viewport{};
        VkRect2D last_scissor{};
        uint8_t last_cull = 0, last_depth_test = 0, last_depth_write = 0, last_depth_func = 0;
        // The topology, dynamic within its class: strips and lists share pipelines.
        VkPrimitiveTopology last_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        bool topology_valid = false;
        bool need_bind = true;
        uint8_t bound_geometry = 0;  // (geometry_of; with need_bind: none yet)
        // BILLY_PROBE=x,y (EFB pixels, at 1x): for the frame BILLY_DFF
        // captured, read that pixel's colour and depth after every packet and
        // log the packets that change it, with their state. For finding which
        // draw makes a pixel differ from a reference render.
        static const int probe_x = [] { const char* e = std::getenv("BILLY_PROBE"); return e ? std::atoi(e) : -1; }();
        static const int probe_y = [] { const char* e = std::getenv("BILLY_PROBE"); const char* c = e ? std::strchr(e, ',') : nullptr; return c ? std::atoi(c + 1) : -1; }();
        const bool probing = f.captured && probe_x >= 0 && probe_y >= 0;
        // BILLY_PROBE_SOLO=<draw>: that draw of the captured frame unblended,
        // writing RGBA, so the probe shows what its pixel shader gives.
        static const int solo = [] { const char* e = std::getenv("BILLY_PROBE_SOLO"); return e ? std::atoi(e) : -1; }();
        if (probing) finish_writing();  // (before the draws are changed below)
        if (probing && solo >= 0 && size_t(solo) < f.draws.size()) {
            f.draws[size_t(solo)].pipeline.blend = 0;
            f.draws[size_t(solo)].pipeline.write_mask = 0xF;
            f.draws[size_t(solo)].pipeline.logic = 0;
            // BILLY_PROBE_SOLO_MODE: z = depth test ALWAYS (the last triangle on the pixel wins);
            // c adds culling off.
            if (const char* m = std::getenv("BILLY_PROBE_SOLO_MODE")) {
                if (std::strchr(m, 'z')) f.draws[size_t(solo)].depth_func = VK_COMPARE_OP_ALWAYS;
                if (std::strchr(m, 'c')) f.draws[size_t(solo)].cull = VK_CULL_MODE_NONE;
            }
        }
        Buffer probe_buf;
        if (probing) probe_buf = Buffer::host_visible(gpu, VkDeviceSize(f.packets.size() + 1) * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        size_t probe_i = 0;
        const auto probe = [&](size_t at_slot) {
            vkCmdEndRendering(cmd);
            barrier(cmd);
            VkBufferImageCopy r{};
            r.bufferOffset = VkDeviceSize(at_slot) * 8;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageOffset = {probe_x * int32_t(xscale), probe_y * int32_t(scale), 0};
            r.imageExtent = {1, 1, 1};
            vkCmdCopyImageToBuffer(cmd, efb.image, VK_IMAGE_LAYOUT_GENERAL, probe_buf.buffer, 1, &r);
            r.bufferOffset += 4;
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            vkCmdCopyImageToBuffer(cmd, efb_depth.image, VK_IMAGE_LAYOUT_GENERAL, probe_buf.buffer, 1, &r);
            barrier(cmd);
            begin_efb(cmd);
        };
        // A held frame's draws go into segments (Slot::segments), others straight into `cmd`.
        const bool segments = keep_replay && !probing;
        s.segments.clear(), s.secondaries_used = 0, s.recorded = segments;
        efb_secondary = segments;
        VkCommandBuffer rec = cmd;  // where the draws go
        const auto forget = [&] {   // (everything is set again for the next draw)
            bound = VK_NULL_HANDLE;
            blend_set = same_valid = topology_valid = false;
            bound_textures = VK_NULL_HANDLE;
            need_bind = true;
        };
        const auto open = [&](int32_t xfb_copy) {
            if (!segments) return;
            rec = begin_secondary(s);
            s.segments.push_back({rec, xfb_copy});
            forget(), stencil_valid = false;
        };
        const auto close = [&] {
            if (!segments) return;
            check(vkEndCommandBuffer(rec), "vkEndCommandBuffer");
            vkCmdExecuteCommands(cmd, 1, &rec);
        };
        const uint32_t table = keep_replay ? uint32_t(s.table_at / 16) : 0u;  // (0: none)
        // With multisampling, what each EFB pass resolves at its end: what reads the EFB next. An
        // EFB pass ends at each copy (its colour, or its depth), conversion (colour) and keeping of
        // the depth for the CPU (depth), and at the frame's end (nothing). resolve_need[i]: the
        // pass that ends at packet i or after, from after the depth kept at i (when z_at is i);
        // resolve_need[n]: the depth kept after the last packet, or nothing. The pass begun before
        // packet i, before the depth kept there, ends there if it is: resolve_from(i).
        // A copy (or conversion) right after another, with nothing drawn or cleared between them, has what it
        // reads resolved by the same pass, not by one of its own that draws nothing: an Apple M1 read old
        // depth after such a pass where the stencil had to be resolved with it (BILLY_STENCIL_RESOLVE=1).
        // BILLY_MSAA_RESOLVE_ALL=1: every pass resolves both (to check these against).
        static const bool resolve_all = [] { const char* e = std::getenv("BILLY_MSAA_RESOLVE_ALL"); return e && *e && *e != '0'; }();
        const size_t n_packets = f.packets.size();
        if (samples > 1) {
            resolve_need.resize(n_packets + 1);
            uint8_t next = f.z_at >= 0 && size_t(f.z_at) >= n_packets ? kResolveDepth : 0;
            resolve_need[n_packets] = next;
            uint8_t after = next;  // (what is read after packet i before anything is drawn or cleared)
            for (size_t i = n_packets; i-- > 0;) {
                const gx::Packet& pk = f.packets[i];
                if (pk.kind == gx::Packet::kCopy) {
                    const gx::Copy& c = f.copies[pk.index];
                    next = after = uint8_t(reads_of(c) | (c.clear ? 0u : after));
                } else if (pk.kind == gx::Packet::kConvert) {  // (it makes the colour anew)
                    next = after = uint8_t(kResolveColor | (after & kResolveDepth));
                } else {
                    after = 0;
                }
                resolve_need[i] = next;
                if (f.z_at == int32_t(i)) next = after = uint8_t(kResolveDepth | after);
            }
        }
        const auto resolve_from = [&](size_t i) {
            if (samples == 1) return;
            efb_resolve = probing || resolve_all ? kResolveAll
                        : i < n_packets && f.z_at == int32_t(i) ? kResolveDepth : resolve_need[std::min(i, n_packets)];
        };
        stencil_ref = 0;
        // BILLY_EFB_PASSES=whole: every pass loads and stores the whole EFB (to check begin_planned against).
        static const bool whole_passes = [] { const char* e = std::getenv("BILLY_EFB_PASSES"); return e && std::strcmp(e, "whole") == 0; }();
        lazy = !scene.on && !segments && !probing && !whole_passes;
        resolve_from(0);
        in_pass = false;
        if (!lazy) {
            if (owed_color || owed_depth) {  // (a planned frame's)
                efb_secondary = false;
                settle(cmd, true, true);
                barrier(cmd);
                efb_secondary = segments;
            }
            begin_efb(cmd);
        }
        open(-1);
        std::vector<CopyDump> dumps;
        if (probing) probe(probe_i), copy_dumps = &dumps;
        for (size_t pi = 0; pi < f.packets.size(); ++pi) {
            const gx::Packet& pk = f.packets[pi];
            if (scene.drawing && pi > scene.end) finish_scene(cmd, s, f), forget();
            if (probing && probe_i > 0) probe(probe_i);
            if (probing) ++probe_i;
            if (f.z_at == int32_t(pi)) {
                close();
                if (samples > 1) efb_resolve = probing || resolve_all ? kResolveAll : resolve_need[pi];
                keep_z(cmd, s, f.z16);
                forget();
                open(-1);
            }
            if (pk.kind != gx::Packet::kDraw) {
                close();
                resolve_from(pi + 1);
                if (pk.kind == gx::Packet::kCopy) {
                    if (fg_due && f.copies[pk.index].to_xfb) make_frame_between(cmd, s, f.copies[pk.index]);
                    copy(cmd, s, f.copies[pk.index], nullptr, !segments);
                    // The last of a run of copies the CPU reads: the work so far goes to the GPU now.
                    const auto for_cpu = [&](size_t i) {
                        return i < f.packets.size() && f.packets[i].kind == gx::Packet::kCopy && f.copies[f.packets[i].index].to_memory &&
                               !f.copies[f.packets[i].index].to_xfb;
                    };
                    if (for_cpu(pi) && !for_cpu(pi + 1) && s.readbacks_handed < s.readbacks.size()) cmd = submit_cpu_copies(cmd, s);
                } else {
                    convert(cmd, s, pk.index);
                }
                forget();
                rec = cmd;
                const bool copied = pk.kind == gx::Packet::kCopy;
                open(copied && f.copies[pk.index].to_xfb ? int32_t(pk.index) : -1);
                if (segments && copied) clear_after(rec, f.copies[pk.index]);
                continue;
            }
            const gx::Draw& d = f.draws[pk.index];
            VkViewport vp;
            if (!scene_viewport(d, vp) || d.scissor[2] <= 0 || d.scissor[3] <= 0) continue;
            const VkRect2D r = efb_rect(d.scissor);
            if (r.extent.width == 0 || r.extent.height == 0) continue;
            if (lazy && !in_pass) begin_planned(cmd, f, pi), forget();  // (the first draw since a copy, or of the frame)
            const bool push_all = need_bind;  // (set once anything else was bound: the push constants too)
            const DrawBlend db = draw_blend(f, d);
            VkPipeline p = gx_pipeline(db.key, d.shape, db.flags);
            if (p != bound) {
                vkCmdBindPipeline(rec, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
                bound = p;
            }
            if (gpu.dynamic_blend && (!blend_set || !same_bytes(db.key, blend_key))) {
                set_dynamic_blend(rec, db.key);  // kept across GX pipelines; copies and clears reset it below
                blend_key = db.key, blend_set = true;
            }
            if (need_bind || geometry_of(d) != bound_geometry) {
                if (need_bind || d.kept != bound_geometry >> 4) bind_indices(rec, s, d);
                bind_geometry(rec, s, d);
                bound_geometry = geometry_of(d);
            }
            if (const uint32_t at = s.constants_of[d.state] * uint32_t(sizeof(gx::DrawConstants)); need_bind || at != bound_constants) {
                vkCmdBindDescriptorSets(rec, VK_PIPELINE_BIND_POINT_GRAPHICS, gx_layout, 0, 1, &states_set, 1, &at);
                bound_constants = at, need_bind = false;
            }
            // The draw's textures, as a descriptor set (shared by draws with the
            // same ones). Unused slots get the white texture and one sampler, so
            // they don't split sets.
            if (!same_valid || !same_bytes(d.textures, last_textures) || !same_bytes(d.samplers, last_samplers)) {
                TextureSetKey key;
                VkDescriptorImageInfo infos[8];
                for (int m = 0; m < 8; ++m) {
                    VkImageView view = white.view;
                    VkSampler smp = unused_sampler;
                    if (d.textures[m] >= 0) {
                        int shift = 0;
                        if (auto it = textures.find(d.textures[m]); it != textures.end()) view = it->second.image.view, shift = it->second.lod_shift;
                        gx::Sampler sm = d.samplers[m];
                        if (shift && sm.mip) [[unlikely]]  // (a replacement larger or smaller by 2^shift: the same distances, the same detail)
                            sm.min_lod = uint8_t(std::clamp(sm.min_lod + 16 * shift, 0, 255)), sm.max_lod = uint8_t(std::clamp(sm.max_lod + 16 * shift, 0, 255));
                        smp = sampler(sm);
                    }
                    infos[m] = {smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    key.v[2 * m] = reinterpret_cast<uint64_t>(view);
                    key.v[2 * m + 1] = reinterpret_cast<uint64_t>(smp);
                }
                const VkDescriptorSet ts = texture_set(key, infos);
                if (ts != bound_textures) {
                    vkCmdBindDescriptorSets(rec, VK_PIPELINE_BIND_POINT_GRAPHICS, gx_layout, 1, 1, &ts, 0, nullptr);
                    bound_textures = ts;
                }
                std::memcpy(last_textures, d.textures, sizeof last_textures);
                std::memcpy(last_samplers, d.samplers, sizeof last_samplers);
            }
            const float sc = float(scale);
            if (!same_valid || !same_bytes(vp, last_viewport)) vkCmdSetViewport(rec, 0, 1, &vp), last_viewport = vp;
            if (!same_valid || !same_bytes(r, last_scissor)) vkCmdSetScissor(rec, 0, 1, &r), last_scissor = r;
            if (!same_valid || d.cull != last_cull) vkCmdSetCullMode(rec, VkCullModeFlags(d.cull)), last_cull = d.cull;
            if (!same_valid || d.depth_test != last_depth_test) vkCmdSetDepthTestEnable(rec, d.depth_test), last_depth_test = d.depth_test;
            if (!same_valid || d.depth_write != last_depth_write) vkCmdSetDepthWriteEnable(rec, d.depth_write), last_depth_write = d.depth_write;
            if (!same_valid || d.depth_func != last_depth_func)
                vkCmdSetDepthCompareOp(rec, VkCompareOp(d.depth_func)), last_depth_func = d.depth_func;
            // Lines and points: GX's widths are in sixths of an EFB pixel (in FSR 3's scene, of its
            // smaller pixels, as the viewport's).
            const float px = scene.drawing ? sc * scene.ky : sc;
            float point = 1.0f;
            uint32_t expand_flags = 0;
            if (d.expand) {
                // As quads (gx.vert): any width, on any GPU, widened as GX widens them. The half extents
                // go in point_size's place, as two halves; bit 11 lines, bit 12 points.
                const float size = float(d.expand == gx::kExpandLines ? d.line_width : d.point_size) / 6.0f;
                point = std::bit_cast<float>(gx::expand_extents(size, d.viewport[2], d.viewport[3], vp.width, vp.height));
                expand_flags = d.expand == gx::kExpandLines ? 0x800u : 0x1000u;
            } else if (d.pipeline.topology == 1) {
                const float width = float(d.line_width) / 6.0f * px;
                if (gpu.wide_lines) {
                    // Always: only line pipelines have it dynamic, so another
                    // pipeline in between forgets it (lines are rare).
                    vkCmdSetLineWidth(rec, std::clamp(width, 1.0f, gpu.max_line_width));
                } else if (d.line_width != 6) {
                    static bool said = false;
                    approximated(said, "lines are one pixel wide: this GPU has no wide lines");
                }
            } else if (d.pipeline.topology == 2) {
                point = std::clamp(float(d.point_size) / 6.0f * px, 1.0f, gpu.max_point_size);
                if (!gpu.large_points && d.point_size != 6) {
                    static bool said = false;
                    approximated(said, "points are one pixel: this GPU has no large points");
                }
            }
            if (d.pipeline.no_clip && !gpu.depth_clamp) {
                static bool said = false;
                approximated(said, "draws with clipping off are cut at the near and far planes: this GPU has no depth clamp");
            }
            // (In FSR 3's scene the EFB's pixels are smaller: the dither's grid and the fog's range go by them.)
            // (Bit 10 of the flags: a point, whose texture coordinates may be offset across it: gx.frag.)
            Push push{{}, d.state, d.has, db.flags | (d.pipeline.topology == 2 ? 0x400u : 0u) | expand_flags, px, point,
                      float(xscale) * (scene.drawing ? scene.kx : 1.0f), table};
            f.states.place(d.state, push.blocks);
            push_draw(rec, push, push_all);
            if (db.second_pass) begin_mark(rec);
            else if (!stencil_valid) set_stencil(rec, Stencil::kOff, 0);
            if (d.direct) {
                // Lists and strips need no indices: the topology says which.
                static constexpr VkPrimitiveTopology kList[3] = {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                                 VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
                static constexpr VkPrimitiveTopology kStrip[3] = {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                                                                  VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
                const VkPrimitiveTopology t = (d.direct == 2 ? kStrip : kList)[d.pipeline.topology];
                if (!topology_valid || t != last_topology) vkCmdSetPrimitiveTopology(rec, t), last_topology = t, topology_valid = true;
                vkCmdDraw(rec, d.index_count, 1, d.first_index, ground_instance[pk.index]);
            } else {
                const VkPrimitiveTopology t = kTopologyLists[d.pipeline.topology];
                if (!topology_valid || t != last_topology) vkCmdSetPrimitiveTopology(rec, t), last_topology = t, topology_valid = true;
                vkCmdDrawIndexed(rec, d.index_count, 1, d.first_index, 0, ground_instance[pk.index]);
            }
            same_valid = true;
            if (db.second_pass) {  // (its own pipeline and state: everything is set again for the next draw)
                constant_alpha_pass(rec, f, d, r);
                bound = VK_NULL_HANDLE, bound_textures = VK_NULL_HANDLE;
                blend_set = same_valid = topology_valid = false;
                need_bind = true;
            }
        }
        if (scene.drawing) finish_scene(cmd, s, f), forget();
        close();
        if (probing) probe(probe_i);
        efb_resolve = 0;  // (the frame's end: nothing reads it)
        if (f.z_at >= 0 && size_t(f.z_at) >= f.packets.size()) keep_z(cmd, s, f.z16);
        end_efb(cmd);
        ++traffic.frames;
        efb_secondary = false;
        if (timestamps) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, timestamps, slot * 2 + 1);
            timed[slot] = true;
        }
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        submit(cmd, s.fence, s.readbacks_handed < s.readbacks.size() ? ++cpu_ticket : 0);
        hand_readbacks(s);
        if (probing) {
            vkDeviceWaitIdle(gpu.device);
            report_probe(f, static_cast<const uint8_t*>(probe_buf.mapped), probe_i);
            probe_buf.destroy(gpu);
            copy_dumps = nullptr;
            // The texture copies as PAM files (RGBA), numbered in order as Dolphin's DumpEFBTarget numbers its.
            // (A path, so a folder outside the ANSI code page works on Windows, and one of any length.)
            const std::filesystem::path dir = rt::environment_path("BILLY_PROBE_DIR");
            for (size_t i = 0; i < dumps.size(); ++i) {
                CopyDump& dmp = dumps[i];
                if (!dir.empty()) {
                    char name[96];
                    std::snprintf(name, sizeof name, "copy_n%06u_%ux%u_%u.pam", unsigned(i), dmp.w, dmp.h, dmp.format & 0xFF);
                    if (FILE* fp = rt::open_file(dir / name, "wb")) {
                        std::fprintf(fp, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", dmp.w, dmp.h);
                        std::fwrite(dmp.buf.mapped, 1, size_t(dmp.w) * dmp.h * 4, fp);
                        std::fclose(fp);
                    }
                }
                dmp.buf.destroy(gpu);
            }
            rt::log("probe: %llu texture copies in the frame%s", static_cast<unsigned long long>(dumps.size()), dir.empty() ? "" : " (saved)");
        }
        // What the frame released, after drawing it: a texture can be made and
        // released in the same frame (two copies to one address), and draws
        // before the release still use it. Spare once this frame's fence passes.
        for (int32_t id : f.released) {
            auto it = textures.find(id);
            if (it == textures.end()) rt::fatal(nullptr, "render: texture %d released but never made", id);
            s.garbage.push_back(it->second);
            textures.erase(it);
        }
        gx::recorder_stats().gpu_textures.store(textures.size(), std::memory_order_relaxed);
        gx::recorder_stats().gpu_spares.store(spares.size(), std::memory_order_relaxed);
        ++frames;
    }

    // ---- pictures between frames (interp.hpp)

    // The frames held are let go (Renderer::discard_held): the held frame's recorded draws
    // (Slot::segments) bind texture sets and samplers and read its slot's buffers, so the pictures
    // made from them finish first, and none is made again until two frames in a row are held anew.
    void discard_held() {
        if (held) {
            const VkFence fences[2] = {between[0].fence, between[1].fence};
            host::wait_fences(gpu, 2, fences, "a picture between frames");
        }
        if (held_prev) gx::recycle_frame(std::move(held_prev));
        if (held) gx::recycle_frame(std::move(held));
        slots[slot].recorded = false;
        can_blend = can_replay = false;
        why_not = -1;
    }

    // render, for a caller that takes a lost device (host::DeviceLost): the frame is its again by
    // then, the writer's thread done with it.
    void render_whole(gx::Frame& f) {
        try {
            render(f);
        } catch (const host::DeviceLost&) {
            finish_writing();
            throw;
        }
    }

    // The frame just drawn is kept, with the one before it, for render_between.
    void render_held(std::unique_ptr<gx::Frame> f) {
        // BILLY_INTERP_LOG: what the pictures between cost, every 600 frames (with interp.cpp's lines in its file).
        static const bool costs = [] { const char* e = std::getenv("BILLY_INTERP_LOG"); return e && *e; }();
        if (costs && ++cost_frames >= 600) {
            const double each = cost_pictures ? 1e6 * double(cost_pictures) : 1.0;
            rt::log("render: pictures between frames, the last 600 frames: %llu pictures, %.3f ms each on this thread (waiting for the GPU %.3f, "
                    "blending %.3f), %.3f ms on the GPU, pairing %.3f ms a frame (%u views, %llu draws in the newest frame, %zu and %zu groups blended)",
                    static_cast<unsigned long long>(cost_pictures), double(cost_cpu_ns) / each, double(cost_wait_ns) / each, double(cost_place_ns) / each,
                    cost_gpu_timed ? double(cost_gpu_ns) / 1e6 / double(cost_gpu_timed) : 0.0, double(cost_pair_ns) / 6e8, blender.counts().views,
                    static_cast<unsigned long long>(held ? held->draws.size() : 0), blender.matrix_groups(), blender.scene_groups());
            cost_frames = cost_pictures = cost_cpu_ns = cost_gpu_ns = cost_gpu_timed = cost_wait_ns = cost_place_ns = cost_pair_ns = 0;
        }
        // A foretold copy already known to be wrong: the frame is drawn with the real one.
        if (const gx::RealCopy r = gx::real_copy(); f->foretold && !f->copies.empty() && r.serial == f->serial)
            take_copy(f->copies.back(), r.copy), real_taken = r.serial;
        keep_replay = true;
        render_whole(*f);
        keep_replay = false;
        if (held_prev) gx::recycle_frame(std::move(held_prev));
        held_prev = std::move(held);
        held = std::move(f);
        can_blend = can_replay = false;
        // Why a frame has no pictures between, said when the reason changes.
        const auto because = [this](int why, const char* text) {
            if (why != why_not) rt::log("render: pictures between frames: %s", text);
            why_not = why;
        };
        if (!held_prev || held_prev->copies.empty() || held->copies.empty()) return;
        // A picture between starts from what the frame started from. That is known
        // without keeping a copy of the EFB when the frame before ended by clearing
        // it (this game's always do); otherwise, and where the picture changes its
        // pixel format in mid-frame, there are no pictures between for this frame.
        const gx::Copy& last = held_prev->copies.back();
        if (!last.to_xfb || !last.clear || !last.clear_color || !last.clear_depth || !held->copies.back().to_xfb) {
            char text[160];
            std::snprintf(text, sizeof text, "none, the frame before didn't end by clearing the EFB (to the frame buffer %d, clear %d, colour %d, depth %d)",
                          last.to_xfb, last.clear, last.clear_color, last.clear_depth);
            return because(1 + last.to_xfb + 2 * last.clear + 4 * last.clear_color + 8 * last.clear_depth, text);
        }
        for (const gx::Packet& pk : held->packets)
            if (pk.kind == gx::Packet::kConvert) return because(20, "none, the frame changes the EFB's pixel format part way");
        between_clear = last;
        can_replay = true;
        const uint64_t pair0 = gx::now_ns();
        can_blend = blender.pair(*held_prev, *held);
        cost_pair_ns += gx::now_ns() - pair0;
        // (Nothing moved since the frame before: the frame is shown again, not drawn again. Not said:
        // a scene can stand still every other frame.)
        if (!can_blend && blender.counts().still) return;
        because(can_blend ? 0 : 21, can_blend ? "drawn" : "none, nothing pairs with the frame before (a change of scene)");
    }

    // The held frame's picture at `phase` between the frame before (0) and itself
    // (1): its draws again, into an EFB of their own, with the blended states.
    // Texture copies aren't made again (the frame's own, made when it was drawn,
    // are what its draws sample, and what the next frame finds): only what they
    // clear is cleared. Null when this frame can't be blended; the caller then
    // shows the frame's own picture.
    const Image* render_between(float phase) {
        take_real_copy();
        if (!held || !can_blend || no_room_between == efb.width) return nullptr;
        between_next = (between_next + 1) % 3;
        return draw_picture(phase, between_xfb[between_next]);
    }
    // A wrong foretold copy (a movie's start or end: the copy filter or the EFB's format changed
    // after the frame ended) whose real copy has come since the held frame was drawn: the frame's
    // copy is the real one from now on, for the pictures between and for its own picture, which
    // is drawn again (at phase 1, the frame as it was drawn) with it. Nothing waits for it.
    static void take_copy(gx::Copy& to, const gx::Copy& real) {
        std::memcpy(to.src, real.src, sizeof to.src);
        to.dest = real.dest, to.dest_width = real.dest_width, to.dest_height = real.dest_height;
        to.half_scale = real.half_scale, to.efb_alpha = real.efb_alpha, to.efb_rgb565 = real.efb_rgb565, to.gamma = real.gamma;
        std::memcpy(to.filter, real.filter, sizeof to.filter);
        to.clamp_top = real.clamp_top, to.clamp_bottom = real.clamp_bottom;
        // (Not what it clears: the EFB was cleared as foretold, and the next frame starts from that.)
    }
    uint32_t no_room_between = 0;  // the EFB's width at which there was no memory for its twin
    void swap_between() {  // the EFB's images and those for pictures between frames
        std::swap(efb, efb_between), std::swap(efb_depth, efb_depth_between), std::swap(efb_depth_rt, efb_depth_between_rt);
        std::swap(efb_ms, efb_ms_between), std::swap(efb_depth_ms, efb_depth_ms_between), std::swap(efb_depth_ms_rt, efb_depth_ms_between_rt);
        std::swap(stale, stale_between);
    }
    void take_real_copy() {
        if (!held || !held->foretold || held->copies.empty()) return;
        const gx::RealCopy r = gx::real_copy();
        if (r.serial != held->serial || r.serial == real_taken) return;
        real_taken = r.serial;
        take_copy(held->copies.back(), r.copy);
        if (can_replay && no_room_between != efb.width) draw_picture(1.0f, xfbs[held->copies.back().dest & 0x1FFFFFFFu]);
    }
    // The frame's own drawing (Slot::segments) run again into an EFB of its own, with a table of
    // where each state's blended blocks are (state.glsl): the table and the blocks blending made
    // anew go into this slot's staging, and the GPU copies them into the frame's buffer of states
    // when it draws the picture (after all that read them before: the frame, the pictures before).
    // Only the copies to the frame buffer are made again, into `picture`.
    const Image* draw_picture(float phase, Image& picture) {
        const uint64_t cost0 = gx::now_ns();
        const gx::Frame& f = *held;
        const Slot& drawn = slots[slot];
        if (!drawn.recorded) return nullptr;  // (drawn following a pixel: BILLY_PROBE)
        ++cost_pictures;
        between_slot ^= 1u;
        Slot& s = between[between_slot];
        host::wait_fences(gpu, 1, &s.fence, "a frame's drawing");
        const uint64_t waited = gx::now_ns();
        cost_wait_ns += waited - cost0;
        recycle(s);  // (a picture made again at a new size left its old image here)
        const unsigned q = 2 * kMaxSlots + 2 * between_slot;
        if (between_timed[between_slot]) {
            uint64_t t[2];
            if (vkGetQueryPoolResults(gpu.device, timestamps, q, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                between_gpu_ns += uint64_t(double((t[1] - t[0]) & tick_mask) * ns_per_tick), ++between_gpu_timed,
                    cost_gpu_ns += uint64_t(double((t[1] - t[0]) & tick_mask) * ns_per_tick), ++cost_gpu_timed;
            between_timed[between_slot] = false;
        }
        check(vkResetDescriptorPool(gpu.device, s.descriptors, 0), "vkResetDescriptorPool");
        const uint64_t place0 = gx::now_ns();
        blender.place(f, phase);
        cost_place_ns += gx::now_ns() - place0;
        const size_t own_bytes = f.states.gpu_bytes(), made_bytes = blender.made().size() * gx::States::kBlock;
        const size_t table_bytes = 16 + f.states.size() * kTableRow;
        if (made_bytes > drawn.between_room)
            rt::fatal(nullptr, "render: a picture between frames made %zu bytes of blocks, more than the room kept for every state's (%zu)",
                      made_bytes, drawn.between_room);
        ensure(s.staging, table_bytes + made_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        auto* out = static_cast<uint8_t*>(s.staging.mapped);
        const uint32_t there[4] = {1, 0, 0, 0};  // (a table follows)
        std::memcpy(out, there, sizeof there);
        if (!f.states.empty()) std::memcpy(out + 16, blender.placed(0), f.states.size() * kTableRow);
        if (made_bytes) std::memcpy(out + table_bytes, blender.made().data(), made_bytes);
        if (!efb_between.image) {
            EfbImages made_between;
            if (!make_efb(made_between, efb.width, efb.height, samples)) {
                rt::log("render: no pictures between frames at %ux: not enough graphics memory", scale);
                no_room_between = efb.width, can_blend = can_replay = false;
                return nullptr;
            }
            efb_between = made_between.color, efb_depth_between = made_between.depth, efb_depth_between_rt = made_between.depth_rt;
            efb_ms_between = made_between.color_ms, efb_depth_ms_between = made_between.depth_ms, efb_depth_ms_between_rt = made_between.depth_ms_rt;
            one_time([&](VkCommandBuffer c) {
                host::transition(c, efb_between.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                host::transition(c, efb_depth_between.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, depth_aspects());
                clear_samples(c, efb_ms_between, efb_depth_ms_between, nullptr);
            });
        }
        check(vkResetFences(gpu.device, 1, &s.fence), "vkResetFences");
        check(vkResetCommandBuffer(s.cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkCommandBuffer cmd = s.cmd;
        check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        if (timestamps) {
            vkCmdResetQueryPool(cmd, timestamps, q, 2);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, timestamps, q);
        }
        barrier(cmd);  // (what read them before)
        const VkBufferCopy regions[2] = {{0, drawn.table_at, table_bytes}, {table_bytes, own_bytes, made_bytes}};
        vkCmdCopyBuffer(cmd, s.staging.buffer, drawn.states.buffer, made_bytes ? 2 : 1, regions);
        swap_between();  // (copies and clears go by these)
        barrier(cmd);
        efb_secondary = true;
        // With multisampling, only the copies to the frame buffer read the EFB: each pass before one
        // resolves its colour.
        size_t xfb_left = 0;
        for (const Slot::Segment& g : drawn.segments) xfb_left += g.xfb_copy >= 0;
        efb_resolve = xfb_left ? kResolveColor : 0;
        lazy = false;  // (one pass but for its copies; what is owed stays the frame's own EFB's)
        begin_pass(cmd, {{0, 0}, {efb.width, efb.height}}, {.clear = &between_clear}, {.clear = &between_clear});
        // The segments, run together up to each copy to the frame buffer, which is made here.
        picture_run.clear();
        const auto run_now = [&] {
            if (!picture_run.empty()) vkCmdExecuteCommands(cmd, uint32_t(picture_run.size()), picture_run.data());
            picture_run.clear();
        };
        for (const Slot::Segment& g : drawn.segments) {
            if (g.xfb_copy >= 0) {
                run_now();
                efb_resolve = --xfb_left ? kResolveColor : 0;  // (for the pass the copy begins)
                copy(cmd, s, f.copies[size_t(g.xfb_copy)], &picture, false);
            }
            picture_run.push_back(g.cmd);
        }
        run_now();
        vkCmdEndRendering(cmd);
        efb_secondary = false;
        swap_between();
        if (timestamps) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, timestamps, q + 1);
            between_timed[between_slot] = true;
        }
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        submit(s);
        cost_cpu_ns += gx::now_ns() - cost0;
        return picture.image ? &picture : nullptr;
    }

    void destroy() {
        if (writer.joinable()) {
            {
                std::lock_guard lock(writer_lock);
                writer_stop = true;
            }
            writer_wake.notify_one();
            writer.join();
        }
        vkDeviceWaitIdle(gpu.device);
        poll_readbacks();
        gx::set_ticket_wait(nullptr, nullptr);
        gx::set_make_textures(nullptr, nullptr);
        {  // What frames not drawn yet, or kept, still hold goes with the device.
            std::lock_guard l(ahead_home->lock);
            for (Ahead* a : ahead_home->live) {
                if (a->staging.buffer) ahead_home->buffers.push_back(a->staging);
                ahead_home->images.insert(ahead_home->images.end(), a->images.begin(), a->images.end());
                a->staging = {}, a->images.clear();
            }
            for (Buffer& b : ahead_home->buffers) b.destroy(gpu);
            for (Image& im : ahead_home->images) im.destroy(gpu);
            ahead_home->buffers.clear(), ahead_home->images.clear();
        }
        gx::z_kept(nullptr);
        for (Buffer& b : z_buffers)
            if (b.buffer) b.destroy(gpu);
        if (z_image.image) z_image.destroy(gpu);
        vkDestroySemaphore(gpu.device, cpu_timeline, nullptr);
        for (Slot* each : {&slots[0], &slots[1], &slots[2], &between[0], &between[1]}) {
            Slot& s = *each;
            for (Spare& g : s.garbage) g.image.destroy(gpu);
            for (Buffer& b : s.ahead_staging) b.destroy(gpu);
            for (Buffer& b : s.old_buffers) b.destroy(gpu);
            s.vertices.destroy(gpu);
            s.indices.destroy(gpu);
            s.states.destroy(gpu);
            s.constants.destroy(gpu);
            s.staging.destroy(gpu);
            s.before.destroy(gpu);
            s.readback.destroy(gpu);
            vkDestroyDescriptorPool(gpu.device, s.descriptors, nullptr);
            vkDestroyFence(gpu.device, s.fence, nullptr);
            vkDestroyCommandPool(gpu.device, s.pool, nullptr);
        }
        for (Buffer& b : kept) b.destroy(gpu);
        for (VkDescriptorPool p : texture_pools) vkDestroyDescriptorPool(gpu.device, p, nullptr);
        for (auto& [k, t] : textures) t.image.destroy(gpu);
        if (efb_depth_sampler) vkDestroySampler(gpu.device, efb_depth_sampler, nullptr);
        for (Spare& sp : spares) sp.image.destroy(gpu);
        for (auto& [k, x] : xfbs) x.destroy(gpu);
        stop_specialization();
        for (auto& [k, p] : pipelines) vkDestroyPipeline(gpu.device, p, nullptr);
        for (auto& [k, p] : clear_pipelines) vkDestroyPipeline(gpu.device, p, nullptr);
        for (auto& [k, p] : copy_pipelines) vkDestroyPipeline(gpu.device, p, nullptr);
        for (auto& [k, v] : samplers) vkDestroySampler(gpu.device, v, nullptr);
        vkDestroySampler(gpu.device, efb_sampler, nullptr);
        for (VkPipelineLayout l : {gx_layout, clear_layout, copy_layout}) vkDestroyPipelineLayout(gpu.device, l, nullptr);
        for (VkDescriptorSetLayout l : {states_layout, textures_layout, copy_set_layout}) vkDestroyDescriptorSetLayout(gpu.device, l, nullptr);
        for (VkShaderModule m : {gx_vert, gx_frag, gx_frag_depth, fs_vert, clear_frag, copy_frag}) vkDestroyShaderModule(gpu.device, m, nullptr);
        for (VkShaderModule m : gx_frag_stages) vkDestroyShaderModule(gpu.device, m, nullptr);
        vkDestroyShaderModule(gpu.device, gx_frag_early, nullptr);
        vkDestroyShaderModule(gpu.device, gx_frag_cover, nullptr);
        vkDestroyShaderModule(gpu.device, gx_frag_cover_early, nullptr);
        for (VkShaderModule m : gx_frag_cover_stages) vkDestroyShaderModule(gpu.device, m, nullptr);
        for (VkShaderModule m : gx_frag_cover_stages_early) vkDestroyShaderModule(gpu.device, m, nullptr);
        for (VkShaderModule m : {gx_frag_ms, gx_frag_depth_ms, gx_frag_early_ms}) vkDestroyShaderModule(gpu.device, m, nullptr);
        for (VkShaderModule m : gx_frag_stages_ms) vkDestroyShaderModule(gpu.device, m, nullptr);
        for (VkShaderModule m : gx_frag_stages_early_ms) vkDestroyShaderModule(gpu.device, m, nullptr);
        for (VkShaderModule m : gx_frag_stages_early) vkDestroyShaderModule(gpu.device, m, nullptr);
        if (timestamps) vkDestroyQueryPool(gpu.device, timestamps, nullptr);
        efb.destroy(gpu);
        if (efb_between.image) efb_between.destroy(gpu), destroy_depth(efb_depth_between, efb_depth_between_rt);
        destroy_samples(efb_ms, efb_depth_ms, efb_depth_ms_rt);
        destroy_samples(efb_ms_between, efb_depth_ms_between, efb_depth_ms_between_rt);
        for (Image& x : between_xfb)
            if (x.image) x.destroy(gpu);
        if (efb_other.image) efb_other.destroy(gpu);
        destroy_depth(efb_depth, efb_depth_rt);
        white.destroy(gpu);
        join_fsr3();
        fsr3_inputs.destroy();
        qilin::gfx::fsr3_upscale_shutdown();
        qilin::gfx::fsr3_fg_shutdown();
        for (VkPipeline p : motion_pipelines)
            if (p) vkDestroyPipeline(gpu.device, p, nullptr);
        if (motion_layout) vkDestroyPipelineLayout(gpu.device, motion_layout, nullptr);
        for (VkShaderModule m : {motion_vs, motion_fs})
            if (m) vkDestroyShaderModule(gpu.device, m, nullptr);
        for (Image* im : {&scene_depth, &fg_hudless, &fg_with_hud, &fg_out, &made_picture})
            if (im->image) im->destroy(gpu);
        image_memory.destroy(gpu);
    }
};

void Renderer::set_specialization(bool on) { impl_->specialize_on = on; }
Renderer::Renderer(host::Gpu& gpu, unsigned scale, unsigned anisotropy, unsigned msaa) : impl_(std::make_unique<Impl>(gpu, scale)) {
    impl_->wanted_samples = msaa;  // (create keeps what the device has of it)
    impl_->create();
    impl_->set_anisotropy(anisotropy);
}
void Renderer::set_anisotropy(unsigned level) { impl_->set_anisotropy(level); }
void Renderer::set_lod_bias(float bias) { impl_->set_lod_bias(bias); }
void Renderer::set_shown(const host::Image* image) { impl_->shown = image ? image->image : VK_NULL_HANDLE; }
void Renderer::request_scale(unsigned scale) { impl_->wanted_scale = std::clamp(scale, 1u, 8u); }
unsigned Renderer::scale() const { return impl_->scale; }
unsigned Renderer::requested_scale() const { return impl_->wanted_scale ? impl_->wanted_scale : impl_->asked_scale ? impl_->asked_scale : impl_->scale; }
void Renderer::request_widening(float times) { impl_->widening = std::clamp(times, 1.0f, 3.0f); }
unsigned Renderer::width_scale() const { return impl_->xscale; }
void Renderer::set_true_color(bool on) { impl_->true_color = on; }
void Renderer::set_msaa(unsigned samples) { impl_->wanted_samples = impl_->supported_samples(samples); }
unsigned Renderer::samples() const { return impl_->samples; }
EfbTraffic Renderer::efb_traffic() const { return impl_->traffic; }
bool Renderer::early_cover() {
#if defined(__APPLE__)
    return false;
#else
    static const bool on = [] { const char* e = std::getenv("BILLY_EARLY_COVER"); return !e || std::strcmp(e, "0") != 0; }();
    return on;
#endif
}
unsigned Renderer::msaa() const { return impl_->wanted_samples; }
unsigned Renderer::max_msaa() const { return impl_->max_samples; }
VkPipelineCache Renderer::pipeline_cache() const { return impl_->pipeline_cache; }
void Renderer::save_soon() { impl_->save_soon(); }
void Renderer::save_now() {
    if (impl_->saves_off.load(std::memory_order_relaxed)) return;
    // The records the saver hasn't taken, and those the drawing thread hasn't handed it yet (the
    // pipelines first met in the last 20 s: they were lost when the game ended itself, and were
    // compiled again at the next start). Under save_io: a periodic save under way finishes first.
    const std::lock_guard io(impl_->save_io);
    std::vector<uint8_t> keys;
    {
        std::lock_guard lock(impl_->spec_lock);
        keys.swap(impl_->keys_to_write);
        keys.insert(keys.end(), impl_->keys_new.begin(), impl_->keys_new.end());
        impl_->keys_new.clear();
        impl_->keys_waiting.store(false, std::memory_order_relaxed);
    }
    impl_->save_now(keys);
}
Renderer::~Renderer() { impl_->destroy(); }
void Renderer::lose_device() { impl_->lose_device = true; }
void Renderer::render_held(std::unique_ptr<gx::Frame> frame) {
    const uint64_t t0 = gx::now_ns();
    impl_->render_held(std::move(frame));
    gx::RecorderStats& st = gx::recorder_stats();
    st.render_ns.fetch_add(gx::now_ns() - t0, std::memory_order_relaxed);
    st.rendered.fetch_add(1, std::memory_order_relaxed);
}
const host::Image* Renderer::render_between(float phase) { return impl_->render_between(phase); }
void Renderer::take_real_copy() { impl_->take_real_copy(); }
const gx::Frame* Renderer::held() const { return impl_->held.get(); }
void Renderer::discard_held() { impl_->discard_held(); }
const interp::Blender::Counts& Renderer::pairing() const { return impl_->blender.counts(); }
uint64_t Renderer::between_gpu_ns() const { return impl_->between_gpu_ns; }
uint64_t Renderer::between_timed() const { return impl_->between_gpu_timed; }
double Renderer::between_gpu_ms() const {
    return impl_->between_gpu_timed ? double(impl_->between_gpu_ns) / 1e6 / double(impl_->between_gpu_timed) : 0.0;
}
unsigned Renderer::take_short() { return std::exchange(impl_->short_of, 0u); }
void Renderer::finish_copies() {
    vkDeviceWaitIdle(impl_->gpu.device);
    impl_->poll_readbacks();
    impl_->publish_z();
}
void Renderer::render(gx::Frame& frame) {
    const uint64_t t0 = gx::now_ns();
    impl_->render_whole(frame);
    gx::RecorderStats& st = gx::recorder_stats();
    st.render_ns.fetch_add(gx::now_ns() - t0, std::memory_order_relaxed);
    st.rendered.fetch_add(1, std::memory_order_relaxed);
}
void Renderer::give_back() {
    impl_->short_of_memory = true;  // (the images of what isn't used: at the next frame)
    (void)impl_->give_back_spares();
}
bool Renderer::cpu_wrote_xfb(uint32_t address) { return impl_->cpu_wrote_xfb(address); }
void Renderer::set_fsr3(float ratio, bool frame_generation, float sharpness) {
    impl_->fsr3_ratio = ratio > 0.0f ? std::clamp(ratio, 1.0f, 3.0f) : 0.0f;
    impl_->fsr3_frame_generation = ratio > 0.0f && frame_generation;
    impl_->fsr3_sharpness = sharpness;
    if (!impl_->fsr3_frame_generation) impl_->made_for = 0;
}
void Renderer::keep_for_motion(std::unique_ptr<gx::Frame> frame) { impl_->keep_for_motion(std::move(frame)); }
const host::Image* Renderer::take_made(uint32_t address) {
    if (!impl_->made_for || impl_->made_for != (address & 0x1FFFFFFFu) || !impl_->made_picture.image) return nullptr;
    impl_->made_for = 0;
    return &impl_->made_picture;
}
Renderer::Fsr3Counts Renderer::fsr3_counts() const {
    return {impl_->scene.frames, impl_->scene.motion_draws, impl_->scene.resets, impl_->fg_made};
}
const host::Image* Renderer::xfb(uint32_t address) const {
    const auto it = impl_->xfbs.find(address & 0x1FFFFFFFu);
    return it == impl_->xfbs.end() ? nullptr : &it->second;
}

}  // namespace billy
