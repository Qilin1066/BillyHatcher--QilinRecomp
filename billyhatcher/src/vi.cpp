// The video interface's replacements (dolphin/vi): the retrace, as a timed
// interrupt from the host clock, and the frame buffer the game hands over each
// frame, which the renderer presents.
//
// The console is NTSC: 59.94 fields a second, interlaced (480i), or the same
// number of whole frames with progressive scan (480p), which the game offers
// when a component cable is there (the settings' component_cable) and SRAM's
// progressive flag or the player says so.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <atomic>

#include "boot.hpp"
#include "recorder.hpp"
#include "audio.hpp"
#include "gpu.hpp"
#include "video.hpp"
#include "os.hpp"
#include "threads.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

namespace {

constexpr uint64_t kRetraceTicks = kTimerHz * 1001 / 60000;  // 59.94 Hz until the main thread matches it to the display
// The retrace period in time-base ticks: set by the main thread, read by the game's.
std::atomic<uint64_t> g_period{kRetraceTicks};
constexpr uint32_t kRetraceQueue = 0x00000100u;  // threads in VIWaitForRetrace (a key of our own)

uint32_t g_pre_cb = 0, g_post_cb = 0;
uint32_t g_retraces = 0;       // VIGetRetraceCount
uint64_t g_next_retrace = 0;   // time base of the next retrace
std::atomic<uint64_t> g_next_retrace_seen{0};  // the same, for the main thread (next_retrace_ns)
// What the game has set, what VIFlush has passed on for the next retrace, and
// what is on the screen: the hardware's registers change only at a retrace,
// and only after a flush.
struct Picture {
    uint32_t fb = 0;      // the frame buffer (VISetNextFrameBuffer)
    bool black = true;    // VISetBlack
    uint32_t width = 0, height = 0;  // the frame buffer's size (VIConfigure)
    bool progressive = false;
};
Picture g_set, g_flushed, g_shown;
bool g_flush_pending = false;
uint32_t g_frames = 0;  // frame buffers handed over
std::atomic<uint32_t> g_frames_seen{0};  // the same, for other threads

// How on time the retraces are (the host's timers and the guest's load decide):
// for the five-second report, and the frame-time overlay.
struct Lateness {
    uint64_t retraces = 0, late_1ms = 0, late_4ms = 0, resyncs = 0;
    uint64_t worst_us = 0, total_us = 0;
};
Lateness g_late;

// Every five seconds: what the GPU's front end has seen.
void report() {
    static Stats last;
    static uint32_t last_frames = 0;
    const Stats& s = gpu_stats();
    rt::log("%u retraces: %u frame buffers shown, %llu draws, %llu vertices, %llu display lists, %llu XFB and %llu texture copies, %llu KB of commands (last 5 s)",
            g_retraces, g_frames - last_frames, static_cast<unsigned long long>(s.draws - last.draws),
            static_cast<unsigned long long>(s.vertices - last.vertices), static_cast<unsigned long long>(s.display_lists - last.display_lists),
            static_cast<unsigned long long>(s.xfb_copies - last.xfb_copies), static_cast<unsigned long long>(s.texture_copies - last.texture_copies),
            static_cast<unsigned long long>((s.fifo_bytes - last.fifo_bytes) / 1024));
    last = s;
    last_frames = g_frames;
    static AudioStats a_last;
    const AudioStats& a = audio_stats();
    rt::log("  sound: %llu DMA buffers, %llu command lists, %llu voice-frames, %llu mails in and %llu out",
            static_cast<unsigned long long>(a.dma_periods - a_last.dma_periods), static_cast<unsigned long long>(a.command_lists - a_last.command_lists),
            static_cast<unsigned long long>(a.voices - a_last.voices), static_cast<unsigned long long>(a.mails_in - a_last.mails_in),
            static_cast<unsigned long long>(a.mails_out - a_last.mails_out));
    a_last = a;
    if (g_late.retraces) {
        rt::log("  retraces on time: average %.2f ms late, worst %.2f ms; %llu over 1 ms late, %llu over 4 ms; %llu a frame behind (restarted)",
                double(g_late.total_us) / 1000.0 / double(g_late.retraces), double(g_late.worst_us) / 1000.0,
                static_cast<unsigned long long>(g_late.late_1ms), static_cast<unsigned long long>(g_late.late_4ms),
                static_cast<unsigned long long>(g_late.resyncs));
        g_late = {};
    }
    // The game's own work a retrace: all the time its threads weren't idle. Near a
    // retrace's 16.7 ms, the game can't keep up and retraces come late.
    {
        static auto t_last = std::chrono::steady_clock::now();
        static uint64_t idle_last = 0, fifo_last = 0, polls_last = 0, sets_last = 0;
        static uint32_t retraces_last = 0;
        const auto t = std::chrono::steady_clock::now();
        const uint64_t idle = idle_time_ns(), fifo = fifo_wait_ns(), polls = poll_point_count(), sets = poll_clock_count();
        const double n = double(std::max<uint32_t>(1, g_retraces - retraces_last));
        const double wall = std::chrono::duration<double, std::milli>(t - t_last).count();
        const double busy = std::max(0.0, wall - double(idle - idle_last) / 1e6);
        rt::log("  the game's threads: %.2f ms of work a retrace (%.0f%% of one), of which waiting for the GPU thread %.2f ms; "
                "%.1f safe points taken inside loops a retrace, the poll clock raising the flag %.1f times",
                busy / n, busy / wall * 100.0, double(fifo - fifo_last) / 1e6 / n, double(polls - polls_last) / n, double(sets - sets_last) / n);
        t_last = t, idle_last = idle, fifo_last = fifo, polls_last = polls, sets_last = sets, retraces_last = g_retraces;
    }
    // Drawing: per frame, the guest thread's recording and the main thread's drawing.
    struct Drawing {
        uint64_t frames, record, wait, lookups, hash, decoded, bytes, decode, rendered, render, gpu, made, gpu_ns, gpu_timed;
    };
    const gx::RecorderStats& g = gx::recorder_stats();
    const auto rd = [](const std::atomic<uint64_t>& v) { return v.load(std::memory_order_relaxed); };
    const Drawing now{rd(g.frames),   rd(g.record_ns), rd(g.wait_ns), rd(g.texture_lookups), rd(g.hash_ns),
                      rd(g.textures_decoded), rd(g.texture_bytes), rd(g.decode_ns), rd(g.rendered), rd(g.render_ns), rd(g.gpu_wait_ns), rd(g.images_made),
                      rd(g.gpu_ns), rd(g.gpu_timed)};
    static Drawing d_last{};
    if (now.frames != d_last.frames) {
        const double frames = double(now.frames - d_last.frames), rendered = double(std::max<uint64_t>(1, now.rendered - d_last.rendered));
        const auto ms = [&](uint64_t later, uint64_t earlier, double n) { return double(later - earlier) / 1e6 / n; };
        rt::log("  drawing, per frame: recording %.2f ms (checking %.0f textures %.2f ms, decoding %.1f %.2f ms), "
                "waiting for the main thread %.2f ms; the main thread drawing %.2f ms, of which waiting for the GPU %.2f ms; "
                "%llu KB of textures decoded; %llu textures on the GPU, %llu spare, %llu images made",
                ms(now.record, d_last.record, frames), double(now.lookups - d_last.lookups) / frames, ms(now.hash, d_last.hash, frames),
                double(now.decoded - d_last.decoded) / frames, ms(now.decode, d_last.decode, frames), ms(now.wait, d_last.wait, frames),
                ms(now.render, d_last.render, rendered), ms(now.gpu, d_last.gpu, rendered), static_cast<unsigned long long>((now.bytes - d_last.bytes) / 1024),
                static_cast<unsigned long long>(rd(g.gpu_textures)), static_cast<unsigned long long>(rd(g.gpu_spares)),
                static_cast<unsigned long long>(now.made - d_last.made));
        if (now.gpu_timed != d_last.gpu_timed)
            rt::log("  the GPU's own time per frame: %.2f ms",
                    ms(now.gpu_ns, d_last.gpu_ns, double(now.gpu_timed - d_last.gpu_timed)));
    }
    d_last = now;
}

// Post the retrace once the host clock reaches it. One at a time: after a
// stall of more than a frame the schedule starts again from now instead of
// posting the missed ones back to back, which would run several game frames
// at once and then stall (one hitch becoming a stagger). The game then runs
// a little behind the wall clock; its frames stay evenly spaced.
void poll_retrace() {
    if (g_next_retrace == 0) return;  // before VIInit
    const uint64_t now = time_base();
    const uint64_t period = g_period.load(std::memory_order_relaxed);
    if (now >= g_next_retrace) {
        const uint64_t late = now - g_next_retrace;
        const uint64_t late_us = late * 1000000 / kTimerHz;
        ++g_late.retraces, g_late.total_us += late_us;
        g_late.worst_us = std::max(g_late.worst_us, late_us);
        if (late_us >= 1000) ++g_late.late_1ms;
        if (late_us >= 4000) ++g_late.late_4ms;
        if (late >= period) {  // a whole frame behind: start again from now
            ++g_late.resyncs;
            g_next_retrace = now + period;
            g_next_retrace_seen.store(g_next_retrace, std::memory_order_relaxed);
        } else {
            g_next_retrace += period;
            g_next_retrace_seen.store(g_next_retrace, std::memory_order_relaxed);
        }
        post_interrupt([](Cpu& c) {
            park_if_requested();  // the settings menu's pause: here, between frames
            ++g_retraces;
            static const std::vector<double> threads_at = [] {  // BILLY_THREADS (threads.hpp): one time, or several with commas
                std::vector<double> times;
                for (const char* e = std::getenv("BILLY_THREADS"); e && *e;) {
                    char* end = nullptr;
                    times.push_back(std::strtod(e, &end));
                    e = *end == ',' ? end + 1 : "";
                }
                return times;
            }();
            static size_t threads_said = 0;
            if (threads_said < threads_at.size() && g_frames >= threads_at[threads_said] * 60) {
                ++threads_said;
                rt::log("guest threads at %.0f s of game time:", double(g_frames) / 60.0);
                log_threads();
                // BILLY_PEEK=<address>:<words> (hex): that much guest memory with it.
                unsigned at = 0, words = 0;
                if (const char* e = std::getenv("BILLY_PEEK"); e && std::sscanf(e, "%x:%x", &at, &words) == 2 && at >= 0x80000000u && at < 0x81800000u)
                    for (unsigned i = 0; i < words && at + 4 * i < 0x81800000u - 16; i += 4)
                        rt::log("%08X: %08X %08X %08X %08X", at + 4 * i, rt::peek32(at + 4 * i), rt::peek32(at + 4 * i + 4), rt::peek32(at + 4 * i + 8),
                                rt::peek32(at + 4 * i + 12));
            }
            if (g_retraces % 300 == 0) report();
            if (g_pre_cb) guest_callback(c, g_pre_cb, g_retraces, 0);
            if (g_flush_pending) g_shown = g_flushed, g_flush_pending = false;
            show_frame(g_shown.black ? 0 : g_shown.fb, g_shown.width, g_shown.height);
            if (g_post_cb) guest_callback(c, g_post_cb, g_retraces, 0);
            wake_all(c, kRetraceQueue);
        });
    }
}

void VIInit(Cpu&) {
    if (g_next_retrace) return;
    g_next_retrace = time_base() + g_period.load(std::memory_order_relaxed);
    add_timer_source(poll_retrace, [] { return g_next_retrace; });
}

void VISetPreRetraceCallback(Cpu& c) {
    const uint32_t was = g_pre_cb;
    g_pre_cb = c.r[3];
    c.r[3] = was;
}
void VISetPostRetraceCallback(Cpu& c) {
    const uint32_t was = g_post_cb;
    g_post_cb = c.r[3];
    c.r[3] = was;
}

// Until the retrace count changes: the thread sleeps, others run, and the
// retrace interrupt wakes it.
void VIWaitForRetrace(Cpu& c) {
    const uint32_t start = g_retraces;
    while (g_retraces == start) wait_on(c, kRetraceQueue);
}

// VIConfigure(GXRenderModeObj*): the TV mode at +0 (format in the bits above
// the two of the scan mode: 0 interlaced, 1 double-strike, 2 progressive), the
// frame buffer's width at +4 and height at +8.
void VIConfigure(Cpu& c) {
    const uint32_t mode = c.r[3], tv = rt::peek32(mode);
    if (tv >> 2 != 0) rt::fatal(&c, "VIConfigure for TV format %u: this is an NTSC console (0)", tv >> 2);
    g_set.width = rt::peek16(mode + 4);
    g_set.height = rt::peek16(mode + 8);
    g_set.progressive = (tv & 3) == 2;
}
void VIFlush(Cpu&) {
    g_flushed = g_set;
    g_flush_pending = true;
}
void VISetNextFrameBuffer(Cpu& c) {
    g_set.fb = c.r[3];
    ++g_frames;
    g_frames_seen.store(g_frames, std::memory_order_relaxed);
}
void VIGetNextFrameBuffer(Cpu& c) { c.r[3] = g_set.fb; }
void VIGetCurrentFrameBuffer(Cpu& c) { c.r[3] = g_shown.fb; }
void VISetBlack(Cpu& c) { g_set.black = c.r[3] != 0; }
void VIGetRetraceCount(Cpu& c) { c.r[3] = g_retraces; }
// The field after the one being shown: they alternate with the retraces. With
// progressive scan too: the hardware's line counter still runs through two
// "fields" (each then a whole picture; the progressive timing's 1050 half
// lines are one of them, VIGetNextField 801E0E64 with the table at 80345AA0),
// and the movie player counts on it, taking a frame of its 59.94-a-second
// movie only when the next field is the one it expects, which it flips after
// each (THPPlayer's PlayControl, 801B4400).
void VIGetNextField(Cpu& c) { c.r[3] = (g_retraces & 1) ^ 1; }
// The line the beam is on within its field: the time since the last retrace
// over the period, in the mode's lines (262 a field interlaced, 525 a picture
// progressive: half the timing tables' 525 and 1050 half lines, 801E0F00).
void VIGetCurrentLine(Cpu& c) {
    const uint64_t period = g_period.load(std::memory_order_relaxed), now = time_base();
    const uint64_t since = g_next_retrace > now ? period - std::min(period, g_next_retrace - now) : period - 1;
    const uint64_t half_lines = g_shown.progressive ? 1050 : 525;
    c.r[3] = static_cast<uint32_t>(since * half_lines / period / 2);
}
void VIGetTvFormat(Cpu& c) { c.r[3] = 0; }  // VI_NTSC
void VIGetDTVStatus(Cpu& c) { c.r[3] = g_component_cable.load(std::memory_order_relaxed); }

// JFWDisplay::endRender (8007AE78, the plan's wrap): the pass's drawing ends in it, with
// a draw done; the recorder ends its frame there (recorder.hpp's request_frame_end).
void JFWDisplay_endRender(Cpu& c) {
    // The copy filter the next beginRender will set: GXSetCopyFilter(rmode->aa,
    // rmode->sample_pattern, GX_TRUE, rmode->vfilter) at 8007AC0C, the render mode being
    // JUTVideo::sManager's (803CAD40, +4); its seven vertical taps at +0x32.
    int vfilter = -1;
    if (const uint32_t video = rt::peek32(0x803CAD40u))
        if (const uint32_t mode = rt::peek32(video + 4)) {
            const uint8_t* t = rt::guest_ptr(mode + 0x32);
            vfilter = (t[0] + t[1]) | ((t[2] + t[3] + t[4]) << 8) | ((t[5] + t[6]) << 16);
        }
    gx::request_frame_end(vfilter);
    rt::wrapped(0x8007AE78u)(c);
}

// LogoApp::calc (801CFB24, the plan's wrap): progressive scan without the question. At
// its start-up state the game sets mShowDialog (+0x10) to 1 when a component cable is
// in and SRAM's progressive flag is on or B is held (801CFBE0 on), and that brings up
// "display in progressive scan mode?" after the logos. The game's own value 3 (read
// at 801CFF54: mcDialogApplyOption) applies progressive scan without asking, and with
// the flag already on goes straight on to the movie. So a 1 that comes from the
// saved flag alone becomes 3; holding B at start-up still asks (the way to say no).
// mShowDialog is first read in mcDolbyFadeIn, seconds later; restart() comes back
// through the start-up state, which this sees again.
void LogoApp_calc(Cpu& c) {
    const uint32_t self = c.r[3];
    rt::wrapped(0x801CFB24u)(c);
    constexpr uint32_t kShowDialog = 0x10, kPad1Buttons = 0x803B4428u, kButtonB = 0x200;  // gGamePad1P's held buttons (801CFBF4)
    if (rt::peek32(self + kShowDialog) == 1 && !(rt::peek32(kPad1Buttons) & kButtonB)) rt::poke32(self + kShowDialog, 3);
}

const rt::Provided kReplacements[] = {
    {0x801DF71Cu, "VISetPostRetraceCallback", VISetPostRetraceCallback},
    {0x801DFA00u, "VIInit", VIInit},
    {0x801DFEB0u, "VIWaitForRetrace", VIWaitForRetrace},
    {0x801E0378u, "VIConfigure", VIConfigure},
    {0x801E0BA0u, "VIFlush", VIFlush},
    {0x801E0CD0u, "VISetNextFrameBuffer", VISetNextFrameBuffer},
    {0x801E0D3Cu, "VISetBlack", VISetBlack},
    {0x801E0DB8u, "VIGetRetraceCount", VIGetRetraceCount},
    {0x801E0E64u, "VIGetNextField", VIGetNextField},
    {0x801E0F00u, "VIGetCurrentLine", VIGetCurrentLine},
    {0x801E0F98u, "VIGetTvFormat", VIGetTvFormat},
    {0x801E1000u, "VIGetDTVStatus", VIGetDTVStatus},
};

// Mario Kart's, kept from the seed and not registered: JFWDisplay_endRender and LogoApp_calc wrap
// Mario Kart's code at Mario Kart's addresses. Listed so that GCC and Clang see them used.
[[maybe_unused]] const rt::Replacement kUnregistered[] = {VISetPreRetraceCallback, VIGetNextFrameBuffer, VIGetCurrentFrameBuffer, JFWDisplay_endRender, LogoApp_calc};

}  // namespace

std::span<const rt::Provided> vi_replacements() { return kReplacements; }

uint32_t frame_count() { return g_frames_seen.load(std::memory_order_relaxed); }

namespace {
std::atomic<double> g_base_period{double(kRetraceTicks)};  // the rate's period, before set_retrace_speed
std::atomic<double> g_speed{1.0};
void apply_period() {
    g_period.store(uint64_t(g_base_period.load(std::memory_order_relaxed) / g_speed.load(std::memory_order_relaxed) + 0.5),
                   std::memory_order_relaxed);
}
}  // namespace

void set_retrace_rate(uint32_t num, uint32_t den) {
    if (num == 0 || den == 0) num = 60000, den = 1001;  // the console's own
    g_base_period.store(double(kTimerHz) * double(den) / double(num), std::memory_order_relaxed);
    apply_period();
}
uint64_t next_retrace_ns() {
    const uint64_t t = g_next_retrace_seen.load(std::memory_order_relaxed);
    return t ? steady_ns_at(t) : 0;
}
void set_retrace_speed(double speed) {
    g_speed.store(std::clamp(speed, 0.99, 1.01), std::memory_order_relaxed);
    apply_period();
}

}  // namespace billy
