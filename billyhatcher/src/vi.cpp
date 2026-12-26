// The video interface's replacements (dolphin/vi): the retrace, as a timed
// interrupt from the host clock, and the frame buffer the game hands over each
// frame, which the renderer presents.
//
// The console is the build's (builds.hpp). NTSC: 59.94 fields a second,
// interlaced (480i), or the same number of whole frames with progressive scan
// (480p), which is what it always is here: the game's question about it is
// answered yes at start-up, unasked (ask_progressive, below). PAL (the
// European release, found by shape): 50 fields a second (PAL 576i, TV format
// 1), or EuRGB60's 59.94 (TV format 5), as the game configures it.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>
#include <atomic>

#include "qilin/host/thread_priority.hpp"
#include "qilin/rt/options.hpp"

#include "build.hpp"
#include "boot.hpp"
#include "recorder.hpp"
#include "audio.hpp"
#include "gpu.hpp"
#include "video.hpp"
#include "os.hpp"
#include "threads.hpp"
#include "texture.hpp"

namespace billy {
namespace rt = qilin::rt;
using rt::Cpu;

void set_pal50(bool on);  // (below: the field rate of a PAL console showing PAL)

namespace {
std::atomic<bool> g_stuck_report{false};  // request_stuck_report: at the next retrace

constexpr uint64_t kRetraceTicks = kTimerHz * 1001 / 60000;  // 59.94 Hz until the main thread matches it to the display
// The retrace period in time-base ticks: set by the main thread, read by the game's.
std::atomic<uint64_t> g_period{kRetraceTicks};
constexpr uint32_t kRetraceQueue = 0x00000100u;  // threads in VIWaitForRetrace (a key of our own)

uint32_t g_post_cb = 0;
uint32_t g_retraces = 0;       // VIGetRetraceCount
uint64_t g_next_retrace = 0;   // time base of the next retrace
uint64_t g_vi_start = 0;       // time base at VIInit: BILLY_THREADS counts its seconds of game time from there
bool g_retrace_pending = false;
std::atomic<uint64_t> g_next_retrace_seen{0};  // the same, for the main thread (next_retrace_ns)
// What the game has set, what VIFlush has passed on for the next retrace, and
// what is on the screen: the hardware's registers change only at a retrace,
// and only after a flush.
struct Picture {
    uint32_t fb = 0;      // the frame buffer (VISetNextFrameBuffer)
    bool black = true;    // VISetBlack
    uint32_t width = 0, height = 0;  // the frame buffer's size (VIConfigure)
    bool progressive = false;
    uint32_t tv = 0;      // the TV format: 0 NTSC, 1 PAL (50 Hz), 5 EuRGB60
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
    rt::log("%u retraces: %u frame buffers shown, %llu draws, %llu vertices, %llu display lists (%llu copied as called), %llu XFB and %llu texture copies, %llu KB of commands (last 5 s)",
            g_retraces, g_frames - last_frames, static_cast<unsigned long long>(s.draws - last.draws),
            static_cast<unsigned long long>(s.vertices - last.vertices), static_cast<unsigned long long>(s.display_lists - last.display_lists),
            static_cast<unsigned long long>(s.display_lists_copied - last.display_lists_copied),
            static_cast<unsigned long long>(s.xfb_copies - last.xfb_copies), static_cast<unsigned long long>(s.texture_copies - last.texture_copies),
            static_cast<unsigned long long>((s.fifo_bytes - last.fifo_bytes) / 1024));
    last = s;
    last_frames = g_frames;
    audio_report();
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
        static uint64_t idle_last = 0, fifo_last = 0, waits_last = 0, polls_last = 0, sets_last = 0, spin_last = 0, switches_last = 0;
        static uint32_t retraces_last = 0;
        const auto t = std::chrono::steady_clock::now();
        const uint64_t idle = idle_time_ns(), fifo = fifo_wait_ns(), waits = fifo_waits(), polls = poll_point_count(), sets = poll_clock_count(), spin = idle_spin_ns(),
                       switches = thread_switches();
        const double n = double(std::max<uint32_t>(1, g_retraces - retraces_last));
        const double wall = std::chrono::duration<double, std::milli>(t - t_last).count();
        const double busy = std::max(0.0, wall - double(idle - idle_last) / 1e6);
        rt::log("  the game's threads: %.2f ms of work a retrace (%.0f%% of one), of which waiting for the GPU thread %.2f ms (%.1f times); "
                "%.1f safe points taken inside loops a retrace, the poll clock raising the flag %.1f times; idle, %.2f ms yielding "
                "before deadlines a retrace; %.1f thread switches a retrace",
                busy / n, busy / wall * 100.0, double(fifo - fifo_last) / 1e6 / n, double(waits - waits_last) / n, double(polls - polls_last) / n, double(sets - sets_last) / n,
                double(spin - spin_last) / 1e6 / n, double(switches - switches_last) / n);
        t_last = t, idle_last = idle, fifo_last = fifo, waits_last = waits, polls_last = polls, sets_last = sets, spin_last = spin, switches_last = switches, retraces_last = g_retraces;
    }
    // Drawing: per frame, the guest thread's recording and the main thread's drawing.
    struct Drawing {
        uint64_t frames, record, wait, lookups, hash, decoded, bytes, decode, rendered, render, gpu, made, gpu_ns, gpu_timed;
        uint64_t faults, uploaded;  // writes the texture watch caught; bytes the main thread wrote to the GPU's buffers
    };
    const gx::RecorderStats& g = gx::recorder_stats();
    const auto rd = [](const std::atomic<uint64_t>& v) { return v.load(std::memory_order_relaxed); };
    const Drawing now{rd(g.frames),   rd(g.record_ns), rd(g.wait_ns), rd(g.texture_lookups), rd(g.hash_ns),
                      rd(g.textures_decoded), rd(g.texture_bytes), rd(g.decode_ns), rd(g.rendered), rd(g.render_ns), rd(g.gpu_wait_ns), rd(g.images_made),
                      rd(g.gpu_ns), rd(g.gpu_timed), gx::texture_watch_faults(), rd(g.upload_bytes)};
    static Drawing d_last{};
    if (now.frames != d_last.frames) {
        const double frames = double(now.frames - d_last.frames), rendered = double(std::max<uint64_t>(1, now.rendered - d_last.rendered));
        const auto ms = [&](uint64_t later, uint64_t earlier, double n) { return double(later - earlier) / 1e6 / n; };
        rt::log("  drawing, per frame: recording %.2f ms (checking %.0f textures %.2f ms, decoding %.1f %.2f ms), "
                "waiting for the main thread %.2f ms; the main thread drawing %.2f ms, of which waiting for the GPU %.2f ms; "
                "%llu KB of textures decoded, %.1f writes to watched texture pages caught; %llu KB written to the GPU's buffers; "
                "%llu textures on the GPU, %llu spare, %llu images made",
                ms(now.record, d_last.record, frames), double(now.lookups - d_last.lookups) / frames, ms(now.hash, d_last.hash, frames),
                double(now.decoded - d_last.decoded) / frames, ms(now.decode, d_last.decode, frames), ms(now.wait, d_last.wait, frames),
                ms(now.render, d_last.render, rendered), ms(now.gpu, d_last.gpu, rendered), static_cast<unsigned long long>((now.bytes - d_last.bytes) / 1024),
                double(now.faults - d_last.faults) / frames, static_cast<unsigned long long>((now.uploaded - d_last.uploaded) / 1024 / uint64_t(rendered)),
                static_cast<unsigned long long>(rd(g.gpu_textures)), static_cast<unsigned long long>(rd(g.gpu_spares)),
                static_cast<unsigned long long>(now.made - d_last.made));
        if (now.gpu_timed != d_last.gpu_timed)
            rt::log("  the GPU's own time per frame: %.2f ms",
                    ms(now.gpu_ns, d_last.gpu_ns, double(now.gpu_timed - d_last.gpu_timed)));
        static gx::PackStats p_last{};
        if (const gx::PackStats p = gx::texture_pack_stats(); p.hashed != p_last.hashed || p.dumped != p_last.dumped) {
            const auto n = [](uint64_t later, uint64_t earlier) { return static_cast<unsigned long long>(later - earlier); };
            rt::log("  texture packs: %llu replacements; %.1f textures hashed a frame, %.3f ms a frame; %llu drawn replaced, %llu dumped "
                    "(%llu there already, %llu skipped as changing, %llu dropped)",
                    static_cast<unsigned long long>(p.files), double(p.hashed - p_last.hashed) / frames, ms(p.hash_ns, p_last.hash_ns, frames),
                    n(p.replaced, p_last.replaced), n(p.dumped, p_last.dumped), n(p.kept, p_last.kept), n(p.skipped, p_last.skipped),
                    n(p.dropped, p_last.dropped));
            p_last = p;
        }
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
        qilin::host::report_game_work(static_cast<int64_t>(period * 1000000 / (kTimerHz / 1000)));  // (Android: what the frame took)
        if (late >= period) {  // a whole frame behind: start again from now
            ++g_late.resyncs;
            g_next_retrace = now + period;
            g_next_retrace_seen.store(g_next_retrace, std::memory_order_relaxed);
        } else {
            g_next_retrace += period;
            g_next_retrace_seen.store(g_next_retrace, std::memory_order_relaxed);
        }
        // Keep counting deadlines while a masked retrace waits for delivery.
        if (g_retrace_pending) return;
        g_retrace_pending = true;
        post_interrupt([](Cpu& c) {
            if (take_pause_at(g_frames)) request_pause(true);  // (a scripted menu's, asked ahead: os.hpp)
            park_if_requested();  // the settings menu's pause: here, between frames
            // Acknowledged first, as the SDK's handler clears the display interrupt before its
            // callbacks: a retrace that comes while they run is posted again, not dropped.
            g_retrace_pending = false;
            ++g_retraces;
            static const std::vector<double> threads_at = [] {  // BILLY_THREADS (threads.hpp): one time, or several with commas
                // Each a number of seconds, in order. One that isn't (a typing mistake) read as 0 and
                // listed the threads at once, and a time before the last at the next retrace: said and
                // left out instead.
                std::vector<double> times;
                const char* e = std::getenv("BILLY_THREADS");
                for (std::string_view text = e ? e : ""; !text.empty();) {
                    const size_t comma = text.find(',');
                    const std::string_view item = text.substr(0, comma);
                    text = comma == text.npos ? std::string_view{} : text.substr(comma + 1);
                    const auto seconds = rt::parse_finite_real(item);
                    if (!seconds || *seconds < 0 || (!times.empty() && *seconds <= times.back()))
                        rt::log("BILLY_THREADS: \"%.*s\" isn't a time in seconds after the one before: left out", int(item.size()), item.data());
                    else
                        times.push_back(*seconds);
                }
                return times;
            }();
            // The watchdog's report of a game that stands still (request_stuck_report).
            if (g_stuck_report.exchange(false, std::memory_order_acq_rel)) {
                rt::log("the game's threads, %u retraces in (what a game that stands still waits for):", g_retraces);
                log_threads();
                log_dvd_state();
            }
            // By the game's clock (its time base, which the menu's pauses leave out), not frames counted at
            // 60 a second: a PAL console's 50, or a game drawing at 30, listed them at a time well past the
            // one asked for.
            static size_t threads_said = 0;
            const double seconds = double(time_base() - g_vi_start) / double(kTimerHz);
            if (threads_said < threads_at.size() && seconds >= threads_at[threads_said]) {
                ++threads_said;
                rt::log("guest threads at %.1f s of game time:", seconds);
                log_threads();
                // BILLY_PEEK=<address>:<words> (hex): that much guest memory with it.
                unsigned at = 0, words = 0;
                if (const char* e = std::getenv("BILLY_PEEK"); e && std::sscanf(e, "%x:%x", &at, &words) == 2 && at >= 0x80000000u && at < 0x81800000u)
                    for (unsigned i = 0; i < words && at + 4 * i < 0x81800000u - 16; i += 4)
                        rt::log("%08X: %08X %08X %08X %08X", at + 4 * i, rt::peek32(at + 4 * i), rt::peek32(at + 4 * i + 4), rt::peek32(at + 4 * i + 8),
                                rt::peek32(at + 4 * i + 12));
            }
            if (g_retraces % 300 == 0) report();
            if (g_flush_pending) {
                const bool new_rate = g_flushed.tv != g_shown.tv && (g_flushed.tv == 1) != (g_shown.tv == 1);
                g_shown = g_flushed, g_flush_pending = false;
                if (new_rate) {
                    // The field rate changes with the mode shown, and the field beginning here is the
                    // new mode's first: the next retrace is a field of the new length away. (It came at
                    // the old one's, the first field after a change of 50 and 60 Hz the wrong length.)
                    set_pal50(g_shown.tv == 1);
                    g_next_retrace = time_base() + g_period.load(std::memory_order_relaxed);
                    g_next_retrace_seen.store(g_next_retrace, std::memory_order_relaxed);
                    note_deadline(g_next_retrace);
                }
            }
            show_frame(g_shown.black ? 0 : g_shown.fb, g_shown.width, g_shown.height);
            if (g_post_cb) guest_callback(c, g_post_cb, g_retraces, 0);
            // The controllers polled this field have sent their data: the serial interface's interrupt
            // for it (SI, OS interrupt 20), unless the OS has it masked.
            if (!(interrupt_mask() & (0x80000000u >> 20))) si_field(c);
            wake_all(c, kRetraceQueue);
        });
    }
}

void VIInit(Cpu&) {
    if (g_next_retrace) return;
    // Until the game configures VI, it runs in the mode the boot ROM left (800000CC): a PAL
    // console's at 50 fields a second, its lines PAL's (VIGetCurrentLine), not NTSC's 59.94.
    const uint32_t tv = build::current().video == qilin::Video::Pal ? 1u : 0u;
    g_set.tv = g_flushed.tv = g_shown.tv = tv;
    set_pal50(tv == 1);
    g_vi_start = time_base();
    g_next_retrace = g_vi_start + g_period.load(std::memory_order_relaxed);
    g_next_retrace_seen.store(g_next_retrace, std::memory_order_relaxed);  // (the main thread's pacing: from the first)
    add_timer_source(poll_retrace, [] { return g_next_retrace; }, true);  // it paces the frames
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
// frame buffer's width at +4 and height at +8. An NTSC console takes format 0;
// a PAL one 1 (PAL, 50 Hz) and 5 (EuRGB60).
void VIConfigure(Cpu& c) {
    const uint32_t mode = c.r[3], tv = rt::peek32(mode), format = tv >> 2;
    if (build::current().video == qilin::Video::Ntsc) {
        if (format != 0) rt::fatal(&c, "VIConfigure for TV format %u: this is an NTSC console (0)", format);
    } else if (format != 1 && format != 5) {
        rt::fatal(&c, "VIConfigure for TV format %u: this is a PAL console (1, or 5 for EuRGB60)", format);
    }
    g_set.width = rt::peek16(mode + 4);
    g_set.height = rt::peek16(mode + 8);
    g_set.progressive = (tv & 3) == 2;
    g_set.tv = format;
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
void VISetBlack(Cpu& c) { g_set.black = c.r[3] != 0; }
void VIGetRetraceCount(Cpu& c) { c.r[3] = g_retraces; }
// The field after the one being shown: they alternate with the retraces. With
// progressive scan too: the hardware's line counter still runs through two
// "fields" (each then a whole picture; the progressive timing's 1050 half
// lines are one of them, VIGetNextField 801E0E64 with the current timing's
// table), and the game counts on the two alternating: 801BEB60 acts only
// when the next field is the second, and the frame end (80214D18) and
// 80015434 ask too.
void VIGetNextField(Cpu& c) { c.r[3] = (g_retraces & 1) ^ 1; }
// The line the beam is on within its field: the time since the last retrace
// over the period, in the mode's lines (262 a field interlaced, 525 a picture
// progressive: half the timing tables' 525 and 1050 half lines, 801E0F00).
void VIGetCurrentLine(Cpu& c) {
    const uint64_t period = g_period.load(std::memory_order_relaxed), now = time_base();
    const uint64_t since = g_next_retrace > now ? period - std::min(period, g_next_retrace - now) : period - 1;
    const uint64_t half_lines = g_shown.progressive ? 1050 : g_shown.tv == 1 ? 625 : 525;  // (PAL: 625 lines, 312.5 a field)
    c.r[3] = static_cast<uint32_t>(since * half_lines / period / 2);
}
// VI_NTSC 0, VI_PAL 1, VI_EURGB60 5: the mode last configured, else the console's own.
void VIGetTvFormat(Cpu& c) {
    c.r[3] = g_set.width ? g_set.tv : build::current().video == qilin::Video::Pal ? 1u : 0u;
}
void VIGetDTVStatus(Cpu& c) { c.r[3] = g_component_cable.load(std::memory_order_relaxed); }

// The game's "ask about progressive scan?" (8000F59C, the plan's wrap; called once at start-up,
// from 8000F0F8): true with a component cable in and SRAM's progressive flag on or B held on the
// first controller (its held buttons at 80279820, bit 0x200), and then the question comes up
// (80181D0C's scene 2: 8016C0B8). Its yes (8016C1F0) sets SRAM's flag, the 480p render mode
// (80271074, which the frame end reads each frame) and configures VI. Progressive scan is never a
// choice: the cable is always in and the flag always on, and whatever the test says (B held or not)
// its yes is taken now and the answer is false, so neither the question nor the confirmation after
// it ever comes up.
void ask_progressive(Cpu& c) {
    rt::wrapped(build::at("game_AskProgressive"))(c);
    rt::log("vi: progressive scan (480p), without the game's question");
    rt::call(c, build::at("game_ProgressiveYes"));
    c.r[3] = 0;
}

const build::Native kReplacements[] = {
    {"VISetPostRetraceCallback", VISetPostRetraceCallback},
    {"VIInit", VIInit},
    {"VIWaitForRetrace", VIWaitForRetrace},
    {"VIConfigure", VIConfigure},
    {"VIFlush", VIFlush},
    {"VISetNextFrameBuffer", VISetNextFrameBuffer},
    {"VISetBlack", VISetBlack},
    {"VIGetRetraceCount", VIGetRetraceCount},
    {"VIGetNextField", VIGetNextField},
    {"VIGetCurrentLine", VIGetCurrentLine},
    {"VIGetTvFormat", VIGetTvFormat},
    {"VIGetDTVStatus", VIGetDTVStatus, nullptr, true},  // (NTSC's SDK)
    {"game_AskProgressive", ask_progressive, "the progressive-scan question's test (wrapped: 480p, never asked)", true},
};

}  // namespace

void request_stuck_report() { g_stuck_report.store(true, std::memory_order_release); }

std::span<const rt::Provided> vi_replacements() {
    static std::vector<rt::Provided> at;  // (the running build's addresses)
    return build::resolve(kReplacements, at);
}

uint32_t frame_count() { return g_frames_seen.load(std::memory_order_relaxed); }

namespace {
std::atomic<double> g_base_period{double(kRetraceTicks)};  // the rate's period, before set_retrace_speed
std::atomic<double> g_speed{1.0};
std::atomic<bool> g_pal50{false};  // a PAL console showing PAL (50 Hz): its own rate, whatever the display's
void apply_period() {
    const double base = g_pal50.load(std::memory_order_relaxed) ? double(kTimerHz) / 50.0 : g_base_period.load(std::memory_order_relaxed);
    g_period.store(uint64_t(base / g_speed.load(std::memory_order_relaxed) + 0.5), std::memory_order_relaxed);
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
void set_pal50(bool on) {
    if (g_pal50.exchange(on, std::memory_order_relaxed) == on) return;
    rt::log("VI: %s", on ? "PAL, 50 fields a second" : "60 fields a second (59.94)");
    apply_period();
}
void set_retrace_speed(double speed) {
    g_speed.store(std::clamp(speed, 0.99, 1.01), std::memory_order_relaxed);
    apply_period();
}

}  // namespace billy
