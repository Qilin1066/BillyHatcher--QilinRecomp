// The renderer (renderer.cpp): the guest's frames (gx.hpp) drawn with Vulkan
// on the main thread.
#pragma once

#include <cstdint>
#include <memory>

#include "gx.hpp"
#include "interp.hpp"
#include "qilin/host/vulkan.hpp"

namespace billy {

// The EFB's passes since the renderer was made: how many, and the bytes of the EFB's colour and depth
// they read from memory as they began and wrote back as they ended (calculated from the passes'
// areas: what a GPU that draws in tiles moves, but for its own compression).
struct EfbTraffic {
    uint64_t frames = 0, passes = 0, read = 0, written = 0;
};

class Renderer {
public:
    // `scale`: the EFB's resolution as a multiple of the console's 640x528. `msaa`: set_msaa's.
    Renderer(qilin::host::Gpu& gpu, unsigned scale, unsigned anisotropy = 1, unsigned msaa = 1);
    ~Renderer();  // (good on a lost device too: host::DeviceLost, which any call that draws may throw on a thread that asked for it)
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Draw a frame's work (submitted to the GPU on return).
    void render(gx::Frame& frame);
    // For pictures between frames (interp.hpp; docs/graphics.md, "Pictures between frames").
    // render_held: render(), and the frame is kept (with the one before it; the one before
    // that goes back to the recorder). Its own picture is xfb()'s as ever.
    void render_held(std::unique_ptr<gx::Frame> frame);
    // The held frame's picture at `phase`, above 0 (the frame before it) and up to 1 (itself;
    // above it, up to 2, carried on past it as things were moving: interp::set_delay),
    // submitted to the GPU on return; in TRANSFER_SRC_OPTIMAL layout like xfb()'s, and good
    // until the third call after this one. Null when this frame can't be blended (the first
    // frame, a frame that doesn't start from a cleared EFB, a change of scene): show xfb()'s.
    // At 1 it draws the frame again as it is, the same picture as xfb()'s: callers show that.
    const qilin::host::Image* render_between(float phase);
    // Between frames, a foretold copy that was wrong (recorder.hpp's real_copy): once the real one
    // has come, the held frame's own picture (xfb()) and its pictures between are drawn with it.
    // Each pass (render_between does it too); nothing waits for it.
    void take_real_copy();
    // The frame held (the newer), what the pairing of its matrices with the frame before's
    // found, and the GPU's time for a picture between, averaged over those timed so far.
    const gx::Frame* held() const;
    // The frames held are let go, once the pictures made from them are done: a change of the frame
    // rate's mode ends their history (the next pair is of two frames in a row), and so does
    // anything that destroys what the held frame's recorded draws bind (set_anisotropy,
    // set_lod_bias and render do it themselves).
    void discard_held();
    const interp::Blender::Counts& pairing() const;
    double between_gpu_ms() const;
    uint64_t between_gpu_ns() const;
    uint64_t between_timed() const;
    // The EFB's scale from the next frame drawn (1 to 8): it is made again at
    // the new size between two frames, with the picture it held (its depth
    // starts at the far plane, as the game's own clear leaves it). Copies made
    // before keep their size until the game makes them again. scale(): the
    // one in use.
    void request_scale(unsigned scale);
    unsigned scale() const;
    // The scale last asked for: scale() is lower where the GPU can't make an EFB that large.
    unsigned requested_scale() const;
    // The picture is shown `times` as wide as the game drew it for (1 to 3; enhance::widening()):
    // from the next frame drawn the EFB has enough whole columns for each of the console's that
    // the stretch doesn't blur it (scale x times, rounded up; width_scale() says how many).
    // Lines stay `scale`. As request_scale, it remakes the EFB between two frames.
    void request_widening(float times);
    unsigned width_scale() const;
    // Once after there wasn't the graphics memory for a scale (or its multisampling): the scale refused,
    // for the player to be told; scale() and samples() stayed as they were. Otherwise 0.
    unsigned take_short();
    // The latest external frame buffer copied to `address` (in
    // TRANSFER_SRC_OPTIMAL layout, sampled usage), or null if there's none.
    const qilin::host::Image* xfb(uint32_t address) const;
    // The picture last given to Display::present_image (xfb()'s or render_between()'s), which the
    // display draws again under the settings menu and for a capture (present_again, capture): it
    // isn't reused or destroyed until another takes its place. Null: the display shows its own.
    void set_shown(const qilin::host::Image* image);
    // The system is short of memory: the images kept for later go now, and those of features not in use at the next frame.
    void give_back();
    // The CPU has written the frame buffer at ddress since the last copy to it, and no copy
    // has come for a tenth of a second (a crash screen or debug print): show the
    // frame buffer in guest memory (video.hpp's take_frame), not xfb()'s picture.
    bool cpu_wrote_xfb(uint32_t address);
    // EFB copies the CPU reads (the small ones: gx::Copy::to_memory) reach
    // guest memory when a later render() finds their frame drawn; this waits
    // for the GPU and writes them now (the tests; the end of a replay). The EFB's depth a
    // frame kept for the CPU's peeks (Frame::z_at) is readable on return too.
    void finish_copies();
    // Anisotropic filtering for the game's textures: 1 (the console's), 2, 4,
    // 8 or 16, up to what the GPU allows. Waits for the GPU.
    void set_anisotropy(unsigned level);
    // Added to the LOD bias of each texture with mipmaps (the game's own, 1/32 steps), -2 to 2:
    // below 0 sharper in the distance. 0, the game's alone. Waits for the GPU when it changes.
    void set_lod_bias(float bias);
    // True colour: an EFB with alpha (six bits a channel on the console, dithered) keeps all
    // eight bits, with no dither. Off, the console's own colour depth. From the next frame.
    void set_true_color(bool on);
    // Multisampling (MSAA), an enhancement: `samples` a pixel, 1 (none, the console's), 2, 4 or 8,
    // at most what the device has (the most below or at it). Polygons' edges are smoothed; what the
    // game reads of the EFB (its copies, its depth) is the samples resolved. Applied as
    // request_scale is, between two frames (the GPU idle, the EFB made again with its picture).
    void set_msaa(unsigned samples);
    unsigned msaa() const;      // what set_msaa asked for, after the device's limit
    // Whether a cut-out whose depth is tested before texturing has its alpha test made for each sample too
    // (smoothed edges). Not on Apple's: with the early tests on, an M1 leaves the edges hard with it too.
    // BILLY_EARLY_COVER=0 takes their way elsewhere, to test it.
    static bool early_cover();
    unsigned samples() const;   // those drawn with (less than msaa() for want of graphics memory)
    unsigned max_msaa() const;  // the device's most (1: none)
    // AMD FSR 3 (docs/design.md, "FSR 3"): `ratio` 0 off, 1 anti-aliasing alone (native), 1.5,
    // 1.7 or 2 the 3D scene drawn that many times smaller and upscaled; `frame_generation` a
    // frame made between each two (take_made); `sharpness` RCAS's, 0 to 1 (below 0: none). From
    // the next frame; the caller asks for it at the game's own frame rate, without multisampling.
    void set_fsr3(float ratio, bool frame_generation, float sharpness);
    // The frame render() just drew, handed back: kept for FSR 3's motion (the next frame's
    // matrices pair with its) while FSR 3 draws scenes; otherwise it, and the one kept before,
    // go back to the recorder.
    void keep_for_motion(std::unique_ptr<gx::Frame> frame);
    // Frame generation: the picture made between the frame before and the one whose copy to the
    // frame buffer at `address` was drawn last, to be shown before that one's (TRANSFER_SRC_OPTIMAL,
    // as xfb()'s). Given once: null after, and when none was made.
    const qilin::host::Image* take_made(uint32_t address);
    // What FSR 3 has done: frames with a scene, draws whose motion was drawn, history restarts,
    // frames made between.
    struct Fsr3Counts {
        uint64_t frames = 0, motion_draws = 0, resets = 0, made = 0;
    };
    Fsr3Counts fsr3_counts() const;
    EfbTraffic efb_traffic() const;  // (the thread that renders)
    // Write the pipeline cache and the keys met since the last save, now (the
    // program is about to end without its destructors).
    void save_now();
    // The same by the saver's own thread, not waited for (the menu opened, the app gone to the background).
    void save_soon();
    // The cache kept on the disk, for the window's own pipelines (Display::set_pipeline_cache).
    VkPipelineCache pipeline_cache() const;
    // Tests: the next work given to the GPU is answered with VK_ERROR_DEVICE_LOST.
    void lose_device();
    // Whether draws may use pipelines specialised to their shape (on unless
    // BILLY_UBERSHADER is set); off, everything draws with the ubershader.
    void set_specialization(bool on);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace billy
