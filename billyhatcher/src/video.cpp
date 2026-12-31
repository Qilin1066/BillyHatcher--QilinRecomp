// Frames from the guest to the window (video.hpp).
//
// VI names an external frame buffer; the renderer's EFB copy to that address
// is shown (main.cpp). Without one (no renderer, or a frame buffer the CPU
// wrote), the frame buffer in guest memory is converted on the CPU: YUV
// 4:2:2 (Y0 U Y1 V per pair of pixels, BT.601 studio range).
#include "video.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include "gx.hpp"
#include "qilin/rt/system.hpp"

namespace billy {
namespace rt = qilin::rt;

namespace {
std::mutex g_lock;
std::condition_variable g_cv;
uint64_t g_sequence = 0;
std::atomic<uint64_t> g_sequence_seen{0};  // g_sequence, for xfb_sequence
uint32_t g_xfb = 0, g_width = 0, g_height = 0;

uint8_t clamp(int v) { return static_cast<uint8_t>(std::clamp(v, 0, 255)); }
}  // namespace

void show_frame(uint32_t xfb, uint32_t width, uint32_t height) {
    {
        std::lock_guard l(g_lock);
        g_xfb = xfb;
        g_width = width;
        g_height = height;
        ++g_sequence;
        g_sequence_seen.store(g_sequence, std::memory_order_release);
    }
    g_cv.notify_one();
    // The main thread may be waiting for the renderer's next frame, not for this (main.cpp): it
    // shows this picture now, not when a frame comes or its wait ends (up to 4 ms later).
    gx::wake_frame_waiter();
}

uint64_t xfb_sequence() { return g_sequence_seen.load(std::memory_order_acquire); }

bool take_xfb(uint64_t* sequence, unsigned timeout_ms, uint32_t& xfb, uint32_t& width, uint32_t& height) {
    std::unique_lock l(g_lock);
    if (!g_cv.wait_for(l, std::chrono::milliseconds(timeout_ms), [&] { return g_sequence != *sequence; })) return false;
    *sequence = g_sequence;
    xfb = g_xfb;
    width = g_width;
    height = g_height;
    return true;
}

bool take_frame(uint64_t* sequence, unsigned timeout_ms, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) {
    uint32_t xfb;
    {
        std::unique_lock l(g_lock);
        if (!g_cv.wait_for(l, std::chrono::milliseconds(timeout_ms), [&] { return g_sequence != *sequence; })) return false;
        *sequence = g_sequence;
        xfb = g_xfb;
        width = g_width;
        height = g_height;
    }
    const uint32_t va = (xfb & 0x3FFFFFFFu) | 0x80000000u;  // physical or uncached: the cached view
    // VI reads a line every 16 pixels' words (VIConfigure's words per line, (width + 15) / 16), as the
    // copy to the frame buffer writes it: a width that isn't a multiple of 16 has a line longer
    // than its pixels, and reading the lines packed slanted the picture.
    const uint64_t stride = (uint64_t{width} + 15) / 16 * 32;
    // (The size is the game's render mode's, up to 65535 each way: read only inside MEM1. One that runs
    // past its end is shown black, said once; it ended the game.)
    const bool outside = xfb != 0 && height != 0 && uint64_t{va} + stride * (height - 1) + uint64_t{width} * 2 > 0x81800000u;
    if (outside) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) rt::log("VI shows a %ux%u frame buffer at %08X, past the end of MEM1: black", width, height, xfb);
    }
    if (xfb == 0 || width == 0 || height == 0 || width % 2 || outside) {  // black
        width = width ? width : 640;
        height = height ? height : 480;
        rgba.assign(size_t{width} * height * 4, 0);
        for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
        return true;
    }
    rgba.resize(size_t{width} * height * 4);
    uint8_t* out = rgba.data();
    for (uint32_t row = 0; row < height; ++row) {
        const uint8_t* src = rt::guest_ptr(va) + stride * row;
        for (uint32_t x = 0; x < width; x += 2, src += 4, out += 8) {
            const int u = src[1] - 128, v = src[3] - 128;
            for (int k = 0; k < 2; ++k) {
                const int y = 298 * (src[2 * k] - 16);  // 1.164 in 8.8
                out[4 * k] = clamp((y + 409 * v + 128) >> 8);
                out[4 * k + 1] = clamp((y - 100 * u - 208 * v + 128) >> 8);
                out[4 * k + 2] = clamp((y + 516 * u + 128) >> 8);
                out[4 * k + 3] = 255;
            }
        }
    }
    return true;
}

}  // namespace billy
