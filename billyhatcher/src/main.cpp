// billyhatcher: the recompiled game.
//
//   billyhatcher [--headless | --offscreen] <the disc: an image (.iso, .gcm, .ciso, .gcz, .wia, .rvz) or an extracted folder (sys/, files/)>
//
// The guest runs on threads of its own (threads.cpp); this thread owns the
// window and the GPU: it handles the window's events, draws the frames the
// guest records (renderer.cpp) and shows the frame buffer VI names.
// --headless runs without a window, GPU or sound; --offscreen draws without a
// window (with BILLY_DUMP=<folder>, every 60th frame shown is saved there as
// PPM; BILLY_DUMP_EVERY=n changes the 60, BILLY_DUMP_FROM=s starts at s seconds of game time,
// BILLY_DUMP_AT=s:count[:every],... dumps several windows of pictures and leaves after the last).
// BILLY_DETERMINISTIC=1 (offscreen or headless, no sound) runs the game on a clock of its own, so
// two runs show the same pictures at the same time; BILLY_MENU=open@s;page:Game;shot:name;...
// drives the settings menu in an offscreen run and saves its pictures (menu.hpp).
// billy.ini in the game's data folder holds the settings (settings.hpp),
// which the settings menu (F1 or Esc, menu.hpp) changes; BILLY_SCALE
// overrides the render resolution.
// BILLY_INPUT plays the first controller port on a schedule, for runs without
// a player (BILLY_INPUT2 to BILLY_INPUT4 the others; a port with a script is
// connected from the start): "Start@12,A@14.5,Stick:-100:0@20+3" holds each
// for a fifth of a second, or for the seconds after a +, from that many
// seconds of game time (the game's frames over 60, so a slow GPU doesn't
// shift them); input_map.hpp has the whole of it.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "boot.hpp"
#include "tuning.hpp"
#include "qilin/disc/disc.hpp"
#include "audio.hpp"
#include "background.hpp"
#include "hw.hpp"
#include "gx.hpp"
#include "gpu.hpp"
#include "enhance.hpp"
#include "hud.hpp"
#include "interp.hpp"
#include "between_load.hpp"
#include "input.hpp"
#include "input_map.hpp"
#include "latency.hpp"
#include "card.hpp"
#include "menu.hpp"
#include "os.hpp"
#include "priority.hpp"
#include "profile.hpp"
#include "settings.hpp"
#include "save_history.hpp"
#include "build.hpp"
#include "qilin/host/computer.hpp"
#include "qilin/host/file_worker.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/host/player_language.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/pause.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"
#include "renderer.hpp"
#include "recorder.hpp"
#include "texture.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/game_mode.hpp"
#include "qilin/host/pacing.hpp"
#include "qilin/host/phone_motor.hpp"
#include "qilin/host/power_saving.hpp"
#include "qilin/host/screen_rest.hpp"
#include "qilin/host/quit_request.hpp"
#include "qilin/host/start_mark.hpp"
#include "qilin/host/thread_priority.hpp"
#include <SDL3/SDL_hints.h>
#if defined(__ANDROID__)
#include <malloc.h>
#endif
#include <SDL3/SDL_messagebox.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include "threads.hpp"
#include "video.hpp"
#if defined(QILIN_IOS)
// iPadOS and iOS: SDL's own main starts UIKit and calls this file's main
// (renamed SDL_main) on the main thread; the disc comes from the app's
// Documents (disc_in_documents, at the end).
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <cctype>
#include <exception>
#include "qilin/host/ios.hpp"
#include "qilin/rt/memory.hpp"
#endif
#if defined(QILIN_ANDROID)
// Android: SDL's Java activity (the kit's GameActivity) loads the app's library
// and calls this file's main (renamed SDL_main), which runs the game on a
// thread of its own (at the end); the touch controller (android_touch.hpp).
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <exception>
#include <pthread.h>
#include "android_touch.hpp"
#endif
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#endif

#ifndef BILLY_VERSION  // (CMake's project version)
#define BILLY_VERSION "?"
#endif

// The lifted code's tables (qilin lift's table.cpp and replaced.cpp), declared
// here rather than through its functions.hpp, so this file builds without the
// lifted code (the Windows download's prebuilt part, tools/player-kit).
namespace qilin::gen {
extern const ::qilin::rt::FunctionEntry kFunctions[];
extern const unsigned kFunctionCount;
extern const ::qilin::rt::ReplacedEntry kReplaced[];
extern const unsigned kReplacedCount;
extern const ::qilin::rt::FunctionEntry kWrapped[];
extern const unsigned kWrappedCount;
}  // namespace qilin::gen

namespace {
bool g_display_locked = false;  // the retraces run at the display's refresh (or a whole fraction of it)

// Vblank steering (Beat the Beat's, Windows): with the retraces locked to the
// display, nudge their speed (within 0.2%) so each frame is presented a few
// ms before a vblank, every frame alike: shown as soon after it's drawn as the
// display allows, without the slow drift between the two clocks bringing
// spells where a frame waits most of a refresh. A PI loop on the time from
// the present to the next vblank (the slack), against a target of 1 ms plus
// four standard deviations of its spread, at least 3 ms.
struct VblankSteer {
    double mean = 0, var = 0, integral = 0, delta = 0;
    uint64_t last = 0, frames = 0, late = 0, slack_count = 0;
    double slack_sum = 0, target = 0;
} g_vbl;
void steer_to_vblank() {
    uint64_t vblank = 0, period = 0;
    if (!g_display_locked || !billy::display_vblank(vblank, period)) return;
    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const double dt = g_vbl.last ? double(now - g_vbl.last) : 0;
    g_vbl.last = now;
    if (dt <= 0 || dt > 4.0 * 1e9 / 59.0) {  // a long gap (loading, the menu): start the averages again
        g_vbl.frames = 0;
        return;
    }
    const double p = double(period);
    double since = std::fmod(double(int64_t(now - vblank)), p);
    if (since < 0) since += p;
    const double slack = p - since;  // to the next vblank
    // (Above 166 Hz half a refresh is under the 3 ms floor: half a refresh then. std::clamp with
    // its floor above its ceiling is undefined.)
    g_vbl.target = std::clamp(1e6 + 4.0 * std::sqrt(g_vbl.var), std::min(3.0e6, p / 2), p / 2);
    double e = slack - g_vbl.target;
    if (e > p / 2) e -= p;
    if (e < -p / 2) e += p;
    if (g_vbl.frames >= 16 && std::abs(g_vbl.mean) < 0.5e6 && slack > p - 0.5e6) ++g_vbl.late;  // just missed one
    ++g_vbl.frames;
    constexpr double a = 1.0 / 16;  // about a quarter of a second
    if (g_vbl.frames == 1) g_vbl.mean = e, g_vbl.var = 0;
    const double d = e - g_vbl.mean;
    g_vbl.mean += a * d;
    g_vbl.var = (1 - a) * (g_vbl.var + a * d * d);
    if (g_vbl.frames < 16) return;
    g_vbl.slack_sum += slack, ++g_vbl.slack_count;
    // Presenting early (slack above the target) slows the game a little. Kp 1/s, Ki 0.25/s^2.
    const double es = g_vbl.mean / 1e9, dts = dt / 1e9;
    g_vbl.integral = std::clamp(g_vbl.integral + 0.25 * es * dts, -0.001, 0.001);
    g_vbl.delta = std::clamp(-(1.0 * es + g_vbl.integral), -0.002, 0.002);
    if (g_vbl.frames % 4 == 0) billy::set_retrace_speed(1.0 + g_vbl.delta);
}

// The retrace rate for the display the window is on (video.hpp's
// set_retrace_rate), as host/pacing.hpp chooses it: the display's refresh, or
// a whole fraction of it, when that is the console's 59.94 Hz to within half
// a percent; otherwise, without vsync and on a variable-refresh display
// (which follows the game on its own), the console's own 59.94 Hz by the
// clock. Logged when it changes.
void match_retrace_to_display(qilin::host::Display& display) {
    namespace rt = qilin::rt;
    static uint64_t chosen = 0;  // num << 32 | den
    uint32_t n = 0, d = 0;
    auto* window = static_cast<SDL_Window*>(display.sdl_window());
    if (const SDL_DisplayMode* m = window ? SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)) : nullptr) {
        n = static_cast<uint32_t>(m->refresh_rate_numerator), d = static_cast<uint32_t>(m->refresh_rate_denominator);
        if (n == 0 || d == 0) n = static_cast<uint32_t>(std::lround(m->refresh_rate * 1000.0)), d = 1000;
    }
    const double display_hz = n && d ? double(n) / double(d) : 0;
    const qilin::host::RetraceRate r = qilin::host::retrace_rate(n, d, display.picture().vsync, display.picture().variable_refresh);
    g_display_locked = r.locked;
    billy::g_display_hz.store(display_hz, std::memory_order_relaxed);
    billy::interp::set_retrace_hz(r.hz());  // (the pictures between frames go by the game's tick)
    const uint64_t key = uint64_t(r.num) << 32 | r.den;
    if (key == chosen) return;
    chosen = key;
    billy::set_retrace_rate(r.num, r.den);
    if (r.locked)
        rt::log("retraces at %.3f Hz, matching the display's %.3f Hz refresh (a frame every %u)", r.hz(), display_hz, r.every);
    else
        rt::log("retraces at %.3f Hz, the console's own%s", r.hz(),
                !display.picture().vsync              ? " (no vsync)"
                : display.picture().variable_refresh ? " (variable refresh)"
                : display_hz > 0                     ? " (the display's refresh isn't near a multiple of it: frames are uneven)"
                                                     : "");
}
#if defined(QILIN_ANDROID)
// Once a second: tells GameActivity the rate the screen is asked to follow (host/pacing.hpp's wished_refresh), when it changed.
static void wish_refresh(bool between_frames, double own_hz, double game_hz) {
    static int told = 0;
    if (const int rate = qilin::host::wished_refresh(between_frames, own_hz, game_hz); rate != told && SDL_SendAndroidMessage(0x8001, rate)) {
        told = rate;
        qilin::rt::log("display: asked Android for %d pictures a second (0: as the screen does)", rate);
    }
}
#endif
}  // namespace

// Passes of the main loop, for the watchdog, and what the loop is doing (a phrase that lives
// for the program), for its report of a loop that has stopped.
static std::atomic<uint64_t> g_main_passes{0};
static std::atomic<const char*> g_main_doing{"starting"};
static void main_doing(const char* what) { g_main_doing.store(what, std::memory_order_relaxed); }

// A thread that only watches: says in the log when the game draws no new
// frame for 10 s while not paused (stuck, or a long load), and when the main
// loop (input, drawing, presenting) stops for 5 s, and when each goes again.
// It changes nothing: the log is for working out what happened.
static void start_watchdog() {
    std::thread watch;
    if (!qilin::rt::try_thread(watch, [] {
        namespace rt = qilin::rt;
        billy::set_this_thread_priority(billy::Priority::background);
        rt::set_thread_role("the watchdog");
        uint32_t frames = billy::frame_count();
        uint64_t passes = g_main_passes.load(std::memory_order_relaxed);
        unsigned game_still = 0, main_still = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const uint32_t f = billy::frame_count();
            if (f != frames || billy::game_parked()) {
                if (game_still >= 10) {
                    rt::log("watchdog: the game draws again, after %u s without a new frame", game_still);
                    billy::request_masked_poll_report(false);
                }
                frames = f, game_still = 0;
            } else if (++game_still == 10 || game_still == 60) {
                // With what the game was doing: its threads and the drive at the next retrace
                // (vi.cpp), the last file it opened, and the main loop's state. (The line alone
                // said nothing of where a player's game had stopped.)
                rt::log("watchdog: the game has drawn no new frame for %u s (stuck, or a long load); %s; the main loop: %s", game_still,
                        billy::dvd_last_open().c_str(), g_main_doing.load(std::memory_order_relaxed));
                billy::request_stuck_report();
                billy::request_masked_poll_report();  // (a loop with interrupts off, where no retrace comes)
            }
            const uint64_t p = g_main_passes.load(std::memory_order_relaxed);
            if (p != passes) {
                if (main_still >= 5) rt::log("watchdog: the main loop runs again, after %u s stopped", main_still);
                passes = p, main_still = 0;
            } else if (++main_still == 5) {
                rt::log("watchdog: the main loop (input, drawing, presenting) has been stopped for 5 s, at: %s",
                        g_main_doing.load(std::memory_order_relaxed));
            }
        }
    })) return;  // (the game does without it)
    watch.detach();
}

// Pictures presented (the game's frames, and those between them), for the readout.
static std::atomic<uint64_t> g_pictures_shown{0};
// Whether the main loop is drawing pictures between frames (its `between`: the setting, and a
// display faster than the game). The readout and the log went by the setting alone, and on a
// 60 Hz display spoke of pairing that wasn't being done, with the last pair's numbers.
static bool g_between_shown = false;
static void picture_presented() {
    if (g_pictures_shown.fetch_add(1, std::memory_order_relaxed) == 0) qilin::rt::log("first game picture presented");
    qilin::host::start_shows(std::chrono::steady_clock::now());
}

// The F3 readout's details (each second) and the timing log (each 5 s).
// The paced presents (pictures between frames without vsync): how long before the present the wait
// for a frame gives up, its timeout being coarse (a condition variable's wait on Windows ends on
// the 1 ms timer tick, up to 2 ms late; elsewhere within about 0.1 ms), and the wait for the rest.
#if defined(_WIN32)
constexpr uint64_t kPresentSlackNs = 2'000'000;
#else
constexpr uint64_t kPresentSlackNs = 250'000;
#endif
// Until `target_ns` (steady_clock's nanoseconds), as closely as the OS allows, looking for a frame
// every quarter of a millisecond: one that comes is handed back at once (null: the time came), so
// that its arrival is timed as before. On Windows the slices are a high-resolution waitable timer's
// (Windows 10 1803 on; within about 0.1 ms, where a plain sleep ends on the 1 ms tick), elsewhere
// OS sleeps; the last 0.3 ms is spun (yielded, the core may come back milliseconds late). A present on time to a fraction of a millisecond is a
// picture whose phase is what is seen, not one up to 2 ms off.
static std::unique_ptr<billy::gx::Frame> present_wait_until(uint64_t target_ns) {
    const auto now_ns = [] {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    constexpr uint64_t kSliceNs = 250'000, kSpinNs = 300'000;
#if defined(_WIN32)
    struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        ~Timer() {
            if (h) CloseHandle(h);
        }
    };
    static Timer timer;  // (the main thread's alone)
#endif
    for (uint64_t now = now_ns(); now < target_ns; now = now_ns()) {
        if (auto f = billy::gx::next_frame_us(0)) return f;
        if (now + kSpinNs >= target_ns) {
            qilin::rt::cpu_pause();
            continue;
        }
        const uint64_t slice = std::min(kSliceNs, target_ns - kSpinNs - now);
#if defined(_WIN32)
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(std::max<uint64_t>(1, slice / 100));
        if (!timer.h || !SetWaitableTimer(timer.h, &due, 0, nullptr, nullptr, FALSE) || WaitForSingleObject(timer.h, INFINITE) != WAIT_OBJECT_0)
            std::this_thread::yield();
#else
        std::this_thread::sleep_for(std::chrono::nanoseconds(slice));
#endif
    }
    return nullptr;
}

// Main-thread statistics for deciding how many optional pictures to submit.
static billy::interp::BetweenLoad between_load;
static double requested_picture_hz = 0.0;
static uint64_t between_ns_before = 0, between_timed_before = 0;

static void report_timing(qilin::host::Display* display, billy::Menu* menu, qilin::host::AudioOut* audio, billy::Renderer* renderer = nullptr) {
    namespace rt = qilin::rt;
    using clock = std::chrono::steady_clock;
    static auto next = clock::now() + std::chrono::seconds(1);
    static unsigned seconds = 0;
    const auto t = clock::now();
    if (t < next) return;
    next = t + std::chrono::seconds(1);
    // Per frame over the last second: the game's recording, the main thread's
    // drawing, the GPU's own time, and waiting to present.
    struct Totals {
        uint64_t frames, record, rendered, render, gpu_ns, gpu_timed;
    };
    const billy::gx::RecorderStats& g = billy::gx::recorder_stats();
    const auto rd = [](const std::atomic<uint64_t>& v) { return v.load(std::memory_order_relaxed); };
    const Totals now{rd(g.frames), rd(g.record_ns), rd(g.rendered), rd(g.render_ns), rd(g.gpu_ns), rd(g.gpu_timed)};
    static Totals last = now;
    const auto per = [](uint64_t a, uint64_t b, uint64_t n) { return n ? double(a - b) / 1e6 / double(n) : 0.0; };
    const double record = per(now.record, last.record, now.frames - last.frames);
    const double draw = per(now.render, last.render, now.rendered - last.rendered);
    const double gpu_ms = per(now.gpu_ns, last.gpu_ns, now.gpu_timed - last.gpu_timed);
    const unsigned logic_fps = unsigned(now.rendered - last.rendered);  // the game's frames drawn in this second
    last = now;
    // Pictures between frames: how many were shown, and what the newest frame's matrices paired with.
    static uint64_t shown_last = 0;
    const uint64_t shown_now = g_pictures_shown.load(std::memory_order_relaxed);
    const unsigned shown_fps = unsigned(shown_now - shown_last);
    shown_last = shown_now;
    const uint64_t between_ns = renderer ? renderer->between_gpu_ns() : 0;
    const uint64_t between_timed = renderer ? renderer->between_timed() : 0;
    const uint64_t ns_before = std::exchange(between_ns_before, between_ns);
    const uint64_t timed_before = std::exchange(between_timed_before, between_timed);
    billy::interp::BetweenLoad::Second sample;
    sample.between = renderer && requested_picture_hz > 0 && between_ns >= ns_before && between_timed >= timed_before;
    sample.frames = logic_fps;
    sample.tick_hz = billy::interp::game_hz();  // (a PAL game's 50, whatever the retraces are made at)
    sample.picture_hz = requested_picture_hz;
    sample.pictures = shown_fps;
    // The primary renderer's timestamps exclude synthesis for the pictures between frames.
    if (sample.between && logic_fps && gpu_ms > 0) sample.gpu_ms = gpu_ms + double(between_ns - ns_before) / 1e6 / logic_fps;
    if (sample.between && between_timed > timed_before) sample.picture_ms = double(between_ns - ns_before) / 1e6 / double(between_timed - timed_before);
    if (between_load.second(sample)) {
        if (between_load.off()) rt::log("GPU load: using the game's own frame rate for now");
        else rt::log("GPU load: showing one picture in %u at the requested display rate", between_load.share());
    }
    const bool between = renderer && g_between_shown;
    const billy::interp::Blender::Counts pairs = between ? renderer->pairing() : billy::interp::Blender::Counts{};
    double present_wait = 0.0;
    if (display) {
        const auto ps = display->take_present_stats();
        present_wait = ps.presents ? ps.wait_ms / ps.presents : 0.0;
    }
    // Sound: kept over the 5 s for the log.
    static qilin::host::AudioOut::Stats sound{};
    static uint64_t sound_pushes = 0;
    static double sound_sum = 0;
    double sound_now = 0;
    if (audio) {
        const auto a = audio->take_stats();
        sound_now = a.average_ms;
        sound_sum += a.average_ms * a.pushes, sound_pushes += a.pushes;
        sound.max_ms = std::max(sound.max_ms, a.max_ms);
        sound.empty += a.empty, sound.dropped += a.dropped, sound.dropped_ms += a.dropped_ms, sound.ratio = a.ratio;
    }
    if (menu && menu->frame_times_shown()) {
        char a[96], b[96];
        std::snprintf(a, sizeof a, "game %.1f ms  draw %.1f ms  GPU %.1f ms", record, draw, gpu_ms);
        std::snprintf(b, sizeof b, "present wait %.1f ms  sound %.0f ms queued", present_wait, sound_now);
        char c[128];
        if (between)
            std::snprintf(c, sizeof c, "logic %u fps  shown %u fps  matrices: %u of %u paired, %u alone, %u jumped; %u cuts", logic_fps,
                          shown_fps, pairs.paired, pairs.loads, pairs.alone, pairs.jumped, pairs.cuts);
        else
            std::snprintf(c, sizeof c, "logic %u fps  shown %u fps", logic_fps, shown_fps);
        std::vector<std::string> lines{a, b, c};
        if (const auto l = billy::what_limits(logic_fps, billy::interp::game_hz(), gpu_ms, record, draw); l != billy::Limit::none)
            lines.emplace_back(billy::limit_text(l));
        menu->set_frame_details(std::move(lines));
    }
    static unsigned logic_sum = 0, shown_sum = 0;
    logic_sum += logic_fps, shown_sum += shown_fps;
    if (++seconds % 5) return;
    const auto ft = display ? display->frame_times().summary() : qilin::host::FrameTimes::Summary{};
    if (ft.frames)
        rt::log("  frame times (last %.0f s): %.1f fps (%.2f ms), 1%% low %.1f fps, 0.1%% low %.1f fps, worst %.1f ms; waiting to present %.2f ms a frame",
                ft.average_ms * double(ft.frames) / 1000.0, ft.fps, ft.average_ms, ft.low1_fps, ft.low01_fps, ft.worst_ms, present_wait);
    if (between)
        rt::log("  pictures between frames: logic %.1f fps, shown %.1f fps; the newest frame's matrices: %u of %u paired, %u alone, %u jumped; "
                "%u views, %u cuts; %.2f ms of GPU a picture",
                logic_sum / 5.0, shown_sum / 5.0, pairs.paired, pairs.loads, pairs.alone, pairs.jumped, pairs.views, pairs.cuts,
                renderer->between_gpu_ms());
    logic_sum = shown_sum = 0;
    if (g_vbl.slack_count) {
        rt::log("  vblank steering: presented %.2f ms before the vblank on average (target %.2f), %llu just missed; game clock %+.3f%%",
                g_vbl.slack_sum / double(g_vbl.slack_count) / 1e6, g_vbl.target / 1e6, static_cast<unsigned long long>(g_vbl.late),
                g_vbl.delta * 100.0);
        g_vbl.slack_sum = 0, g_vbl.slack_count = 0, g_vbl.late = 0;
    }
    // (Said whenever the device ran dry, pushes or not: a game stalled for the whole 5 s too.)
    if (audio && (sound_pushes || sound.empty || sound.dropped)) {
        const double queued = sound_pushes ? sound_sum / double(sound_pushes) : 0.0;
        rt::log("  sound: %.1f ms queued on average (aiming for %.0f), %.1f at most, then the device's %.1f ms: about %.0f ms behind the game; "
                "played at %.4fx; ran dry %u times, dropped %.0f ms in %u times%s",
                queued, audio->target_ms(), sound.max_ms, audio->device_period_ms(), queued + audio->device_period_ms(), sound.ratio,
                sound.empty, sound.dropped_ms, sound.dropped, sound.empty ? " (ran dry: a gap heard each time; a larger [sound] latency avoids them)" : "");
        sound = {}, sound_sum = 0, sound_pushes = 0;
    }
}

#if defined(QILIN_IOS)
static std::filesystem::path g_ios_log;  // billy.log, where ios::start put stderr (empty: kept on stderr)
#endif
#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
static int run(int argc, char** argv) {  // (main is at the end: iOS's disc from Documents, both on a big stack)
#else
int main(int argc, char** argv) {
#endif
    namespace rt = qilin::rt;
    // The build (rt::build: the game, its version and the platform), first in the log and on a
    // command-line error, and named in a fatal error's or a crash's report from here on (which may be
    // sent on its own, or be all that is left of a log past its 64 MiB).
    rt::set_build("Billy Hatcher and the Giant Egg QilinRecomp " BILLY_VERSION);
    billy::set_command_line(argc, argv);  // for the game's reset
    billy::start_profiler();              // BILLY_PROFILE, for development
#if defined(_WIN32)
    // Windows' timers tick every 15.6 ms unless a program asks for finer: then a
    // sleep to a retrace could end a whole frame late. Ended with the process.
    timeBeginPeriod(1);
#endif
    billy::tune_process();  // Windows 11: no throttling when the window is hidden or covered
    qilin::host::raise_through_desktop();  // (Linux: where the player has no right to one)
    // The main loop presents frames: ahead of shader compiles and cache saves.
    billy::set_this_thread_priority(billy::Priority::high);
    bool headless = false, offscreen = false;
    const auto scale_override = rt::env_integer<int>("BILLY_SCALE");
    const char* folder = nullptr;
    // --bench-record <file.dff> [times]: time the recorder on a captured frame (gpu.hpp).
    const char* bench_dff = nullptr;
    unsigned bench_times = 200;
    if (argc >= 3 && std::strcmp(argv[1], "--bench-record") == 0) {
        bench_dff = argv[2];
        if (argc >= 4) {
            const auto times = rt::parse_integer<int>(argv[3]);
            if (!times) {
                std::fprintf(stderr, "%s\n--bench-record: invalid count: %s\n", rt::build(), argv[3]);
                return 2;
            }
            bench_times = static_cast<unsigned>(std::max(1, *times));
        }
        folder = argv[2];
        argc = 1;  // nothing else to read
    }
    // --render-dff <file.dff> <out.ppm> [loops]: draw a captured frame with our renderer (below).
    const char* render_dff = nullptr;
    const char* render_out = nullptr;
    unsigned render_loops = 1;
    if (argc >= 4 && std::strcmp(argv[1], "--render-dff") == 0) {
        render_dff = argv[2], render_out = argv[3];
        if (argc >= 5) {
            const auto loops = rt::parse_integer<int>(argv[4]);
            if (!loops) {
                std::fprintf(stderr, "%s\n--render-dff: invalid count: %s\n", rt::build(), argv[4]);
                return 2;
            }
            render_loops = static_cast<unsigned>(std::max(1, *loops));
        }
        folder = argv[2];
        argc = 1;
    }
    constexpr const char* kUsage =
        "usage: billyhatcher [--headless | --offscreen] <the disc: an image (.iso, .gcm, .ciso, .gcz, .wia, .rvz) or an extracted folder (sys/, files/)>\n"
        "       billyhatcher --bench-record <file.dff> [times] | --render-dff <file.dff> <out.ppm> [loops]\n"
        "       billyhatcher --help | --version\n";
    // What is wrong with the command line, said before the usage (empty: only the usage).
    std::string usage_error;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--headless") headless = true;
        else if (arg == "--offscreen") offscreen = true;
        else if (arg == "--help" || arg == "-h") {
            // (Asked for: on stdout, and not an error. Before, --help was taken for the disc's name.)
            std::printf("%s\n%s", rt::build(), kUsage);
            return 0;
        } else if (arg == "--version") {
            std::printf("%s\n", rt::build());
            return 0;
        } else if (std::error_code exists_ec; arg.size() > 1 && arg[0] == '-' && !std::filesystem::exists(qilin::native_path(arg), exists_ec)) {
            // An option this program hasn't (a typing mistake, an emulator's): said as such, rather than
            // looked for as a disc image called "--fullscreen". (A file that is called so is still taken.)
            usage_error = arg == "--bench-record" || arg == "--render-dff" ? std::string(arg) + " needs its file names"
                                                                           : "unknown option " + std::string(arg);
            folder = nullptr;
            break;
        } else if (!folder) folder = argv[i];
        else {
            usage_error = "one disc at a time: " + std::string(folder) + " and " + std::string(arg) + " were both given";
            folder = nullptr;
            break;
        }
    }
    if (usage_error.empty() && headless && offscreen) usage_error = "--headless and --offscreen are one or the other";
    if (!folder || !usage_error.empty()) {
        std::fprintf(stderr, "%s\n", rt::build());
        if (!usage_error.empty()) std::fprintf(stderr, "billyhatcher: %s\n", usage_error.c_str());
        std::fprintf(stderr, "%s", kUsage);
        return 2;
    }
#if !defined(QILIN_IOS)
    // One copy of the game to a data folder (paths.hpp), taken before the log is turned over. A
    // copy started again by the game's reset (restart.cpp) waits for the old one to let go.
    // (Side-by-side test runs give each its own folder: BILLY_SAVE_DIR.)
    if (!bench_dff && !render_dff && !qilin::host::lock_user_folder(3000)) {
        const std::string text = "Billy Hatcher is already running with the data folder " + qilin::utf8_path(qilin::host::user_folder()) +
                                 ". Close it first: two copies would overwrite each other's saves and settings.";
        std::fprintf(stderr, "%s\nbillyhatcher: %s\n", rt::build(), text.c_str());
        if (!headless && !offscreen) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Billy Hatcher", text.c_str(), nullptr);
        return 3;
    }
    billy::g_before_restart = [] { qilin::host::unlock_user_folder(); };
#endif
    // The log, beside the settings: billy.log for this run, billy.old.log
    // the run before. On Windows the console closes with the game, so after
    // a crash the file is what's left to read (or send).
    rt::install_crash_handler();
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)  // (these show every fatal error already: on_fatal)
    if (!headless && !offscreen && !bench_dff && !render_dff)
        rt::tell_stops("Billy Hatcher", "Billy Hatcher has to close. What the game last saved is safe. The log, billy.log in the game's data "
                                        "folder, says more: send it along with a report.");
#endif
    rt::set_thread_role("the main thread (the window, drawing, presenting)");
    // The host layer's fatal errors (Vulkan, SDL, the sound device) go through rt::fatal: into the log too.
    qilin::host::set_fatal_handler([](const char* message) { rt::fatal(nullptr, "%s", message); });
#if defined(QILIN_IOS)
    // stderr is the log already (ios::start: billy.log in the data folder).
    static const std::string ios_log = qilin::utf8_path(g_ios_log);
    if (!ios_log.empty()) rt::set_log_path(ios_log.c_str());
#else
    if (!bench_dff && !render_dff) {  // (a benchmark or a replay leaves the game's log alone)
        const std::filesystem::path dir = qilin::host::user_folder(), log = dir / "billy.log";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // The run before's log is kept even when that run is still ending: a reset (restart.cpp)
        // starts this copy before the old one has closed its log, and a rename then fails while it
        // is open (SHARING_VIOLATION), so the "w" below emptied the old run's log, the reset's
        // reason with it. rename_file waits up to a second for it to be let go.
        qilin::rt::rename_file(log, dir / "billy.old.log", ec);
        // Held longer than that (a log viewer, a virus scanner), the old log is added to rather than
        // emptied: it may be the crash report the player is about to send. (Not a large one.)
        std::error_code size_ec;
        const bool append = ec && std::filesystem::file_size(log, size_ec) < (uint64_t{32} << 20) && !size_ec;
        static const std::string log_path = qilin::utf8_path(log);
        errno = 0;
        if (std::FILE* f = qilin::rt::open_file(log, append ? "a" : "w")) {
            rt::set_log_file(f);  // open until the process ends
            rt::set_log_path(log_path.c_str());
            if (append)
                std::fputs("\n---- the run before's log (above) couldn't be kept as billy.old.log (held by another program); "
                           "this run's follows\n\n", f);
        } else {
            const int error = errno ? errno : EIO;
            std::fprintf(stderr, "billyhatcher: the log %s can't be written (%s): only here\n", log_path.c_str(),
                         std::generic_category().message(error).c_str());
        }
    }
#endif
    rt::log("%s", rt::build());  // (the build, first in the log)
    rt::log("the computer: %s", qilin::host::computer_line().c_str());
    // BILLY_SCALE overrides the render resolution (1 to 8): a value that isn't one was used without
    // a word (ignored, or clamped), and the picture wasn't what was asked for.
    // (One that isn't a number at all is said by env_integer.)
    if (const char* text = std::getenv("BILLY_SCALE"); text && scale_override && (*scale_override < 1 || *scale_override > 8))
        rt::log("BILLY_SCALE=%s isn't a render resolution from 1 to 8: %s", text, *scale_override < 1 ? "1 is used" : "8 is used");
    rt::init({std::span(qilin::gen::kFunctions, qilin::gen::kFunctionCount),
              std::span(qilin::gen::kReplaced, qilin::gen::kReplacedCount),
              std::span(qilin::gen::kWrapped, qilin::gen::kWrappedCount)});
    // BILLY_SPEED=n: the game's clock at n times the host's, for scripted test runs (os.hpp); never with a window or sound.
    if (const auto speed = rt::env_finite_real("BILLY_SPEED"); speed && (headless || offscreen) && !std::getenv("BILLY_AUDIO"))
        billy::set_clock_speed(*speed);
    // BILLY_DETERMINISTIC=1: the game's clock its own, for frame-dump checks that repeat exactly (os.hpp); the same limits.
    if (const char* e = std::getenv("BILLY_DETERMINISTIC"); e && *e && std::strcmp(e, "0") != 0) {
        if ((headless || offscreen) && !std::getenv("BILLY_AUDIO")) billy::set_deterministic();
        else rt::log("BILLY_DETERMINISTIC is for runs without a window or sound (--offscreen, --headless): the clock is the host's");
    }
    billy::init_hardware();
    // A recording replayed with no game (--bench-dff) is read with GEZE8P's places (its matrix
    // tags name them); a game's build is chosen by its main.dol (load_game).
    if (bench_dff) qilin::set_running_build(qilin::pinned_build());
    if (bench_dff) {  // then out at once: the GPU thread is waiting, and exit's destructors would wait for it
        const int code = billy::bench_recording(bench_dff, bench_times);
        rt::flush_log();
        std::fflush(nullptr);
        std::_Exit(code);
    }
    if (render_dff) {
        // The read back's size: the largest frame buffer a GameCube has (640x528, PAL's), so any
        // picture fits at its own size.
        constexpr uint32_t kReadW = 640, kReadH = 528;
        // A frame captured with BILLY_DFF, replayed through the recorder and drawn by the
        // renderer with no game running: our picture of the very commands Dolphin's FIFO player
        // draws from the same file (tools/check/picture_check.py compares the two), starting as
        // the player starts and looping as it loops (replay_dff).
        qilin::host::Display::Options o;
        o.title = "Billy Hatcher and the Giant Egg";
        o.headless = true;
        o.width = kReadW, o.height = kReadH;
        o.picture.scaling = qilin::host::Scaling::integer;  // a pixel for a pixel
        o.picture.smooth = false;
        qilin::host::Display display(o);
        unsigned scale = 1;
        if (scale_override) scale = static_cast<unsigned>(std::clamp(*scale_override, 1, 8));
        billy::Renderer renderer(display.gpu(), scale, 1);
        renderer.set_true_color(std::getenv("BILLY_TRUE_COLOR") != nullptr);  // (the console's 18 bits unless asked)
        // Shown at its own size, a pixel for a pixel (the game's frame buffer, in the middle of the
        // read back), and written so: Dolphin dumps the same pixels at its raw resolution, and the
        // two compare without either being resampled.
        uint32_t shown_w = 0, shown_h = 0;
        billy::replay_dff(render_dff, render_loops, [&](billy::gx::Frame& f) {
            f.captured = true;  // (BILLY_PROBE follows a pixel through a replayed frame too)
            renderer.render(f);
            for (const auto& c : f.copies)
                if (const qilin::host::Image* x = c.to_xfb ? renderer.xfb(c.dest) : nullptr) {
                    shown_w = x->width / scale, shown_h = x->height / scale;
                    display.present_image(x->image, x->view, x->width, x->height, float(shown_w) / float(shown_h), shown_h);
                }
        });
        if (!shown_w) rt::fatal(nullptr, "--render-dff: %s has no copy to the screen", render_dff);
        // The GPU's own time a frame, of those whose times have come back (a benchmark: [loops]).
        if (const uint64_t timed = billy::gx::recorder_stats().gpu_timed.load(std::memory_order_relaxed))
            rt::log("--render-dff: the GPU's own time %.3f ms a frame (%llu frames timed)",
                    double(billy::gx::recorder_stats().gpu_ns.load(std::memory_order_relaxed)) / 1e6 / double(timed),
                    static_cast<unsigned long long>(timed));
        if (shown_w > kReadW || shown_h > kReadH)
            rt::fatal(nullptr, "--render-dff: a %ux%u picture doesn't fit the %ux%u read back", shown_w, shown_h, kReadW, kReadH);
        const std::vector<uint8_t> px = display.read_back();
        if (!rt::write_ppm(qilin::native_path(render_out), px, kReadW, kReadH, shown_w, shown_h))
            rt::fatal(nullptr, "--render-dff: %s can't be written", render_out);
        rt::flush_log();
        std::fflush(nullptr);
        std::_Exit(0);
    }
    // A save restore chosen in the menu, done before anything reads the card. One that can't be done
    // stopped the game with it (and every start after, when its request couldn't be set aside
    // either): the saves on the card are untouched by a failed restore, so the game plays on with
    // them, and says so on screen with the settings' notes (below).
    std::string restore_error;
    std::vector<std::string> start_notes;
    if (!billy::apply_save_restore(qilin::host::user_folder(), restore_error)) {
        // (Still waiting, as the save was held by another program: the next start tries again, unless the
        // game has saved by then, which is newer than what was chosen over.)
        const bool waiting = billy::save_restore_pending(qilin::host::user_folder());
        rt::log("save recovery: %s%s", restore_error.c_str(), waiting ? " (it is tried again at the next start)" : "");
        start_notes.push_back("Restoring the chosen save: " + restore_error +
                              (waiting ? ". It is tried again at the next start; the settings menu (Save recovery) cancels it." : "."));
    }
    billy::load_game(folder);
    // The natives, at the places of the build main.dol has chosen (load_game; build.hpp).
    rt::provide(billy::os_replacements());
    rt::provide(billy::dvd_replacements());
    rt::provide(billy::vi_replacements());
    rt::provide(billy::thread_replacements());
    rt::provide(billy::pad_replacements());
    billy::g_card_off_thread = true;
    rt::provide(billy::card_replacements());
    rt::provide(billy::exi_replacements());
    rt::provide(billy::ar_replacements());
    rt::provide(billy::rel_replacements());  // the movie module, wherever the game links it
    rt::provide(billy::enhance::replacements());  // the cameras' aspect (a wider picture)
    rt::provide(billy::mtxtag::replacements());   // tagged matrix loads (pictures between frames)

    const std::filesystem::path data = qilin::host::user_folder();
    std::vector<std::string> settings_problems = std::move(start_notes);  // (billy.ini's lines that didn't read: said on screen once the menu is there)
    billy::Settings settings = billy::load_settings(data, &settings_problems);
    rt::log("settings changed from the defaults: %s", billy::settings_changed_text(settings).c_str());
    // The files written in play on the file thread (the settings, F9 captures, F12 screenshots) are waited for at every way out.
    billy::g_before_exit_files = [] { (void)qilin::host::file_writes().wait(std::chrono::seconds(10)); };
    rt::on_fatal_exit([] { (void)qilin::host::file_writes().wait(std::chrono::seconds(5)); });
    billy::enhance::set_draw_distance(settings.draw_distance);
    // No settings yet: the game in the computer's own language, if this disc has it.
    if (settings.first_start && !headless && !offscreen) {
        const qilin::Build& disc = billy::build::current();
        const int own = qilin::host::players_language({"en", "de", "fr", "es", "it", "nl"}, [&](unsigned code) { return disc.offers_language(code); });
        if (own >= 0 && unsigned(own) != settings.language) {
            settings.language = unsigned(own);
            billy::save_settings(data, settings);
            rt::log("settings: the first start, in this computer's language (%d)", own);
        }
    }
    // SRAM's language and sound mode; progressive scan always on an NTSC build (its flag on, a component
    // cable in: vi.cpp takes the yes), the saved 50 or 60 Hz on a PAL one.
    billy::set_console(settings.language, settings.sound != 0, true, settings.eu_rgb60);
    billy::g_disc_speed.store(settings.disc_speed, std::memory_order_relaxed);
    // --offscreen's picture, which BILLY_DUMP saves: 1280x960, or BILLY_DUMP_SIZE=<w>x<h> (a wide
    // one, 1706x960, has the frames dumped at the shape the settings' auto aspect then takes, for
    // the wider picture's checks).
    struct DumpSize {
        uint32_t w = 1280, h = 960;
    };
    const DumpSize dump_size = [&] {
        DumpSize size;
        const char* text = offscreen ? std::getenv("BILLY_DUMP_SIZE") : nullptr;
        if (!text || !*text) return size;
        unsigned w = 0, h = 0;
        char tail = 0;
        if (std::sscanf(text, "%ux%u%c", &w, &h, &tail) == 2 && w >= 160 && h >= 120 && w <= 7680 && h <= 4320) return DumpSize{w, h};
        rt::log("BILLY_DUMP_SIZE=%s isn't a size from 160x120 to 7680x4320 (such as 1706x960): 1280x960 is used", text);
        return size;
    }();
    // The picture's shape (enhance.hpp: the cameras' aspect widened); 4:3 by default.
    float aspect = 4.0f / 3.0f;
    std::unique_ptr<qilin::host::Display> display;
    std::unique_ptr<billy::Renderer> renderer;
    std::unique_ptr<billy::Menu> menu;
    // Texture packs (texture.hpp): textures/load and textures/dump in the data folder, as the settings
    // say; told again only when they change or `again` (the menu's Reload): telling reads the load folder again.
    auto apply_texture_packs = [&, told = -1](bool again = false) mutable {
        const int now = (settings.texture_load ? 1 : 0) | (settings.texture_dump ? 2 : 0);
        if (!renderer || (now == told && !again)) return;
        told = now;
        billy::gx::set_texture_packs(settings.texture_load ? data / "textures" / "load" : std::filesystem::path{},
                                     settings.texture_dump ? data / "textures" / "dump" : std::filesystem::path{});
    };
    unsigned renderer_scale = 1;
    // What the system's sound mixer and the like call the game (before SDL starts its video or sound).
    SDL_SetHint(SDL_HINT_APP_NAME, "Billy Hatcher and the Giant Egg");
    // What was compiled since the last save, kept for next time (before_exit, from any thread).
    static std::atomic<billy::Renderer*> pipelines_of{nullptr};
    // The window, the device and what draws with it: at the start, and again after the device was lost
    // (draw_again, below), when `again`.
    const auto start_drawing = [&](bool again) {
        qilin::host::Gpu::prefer(settings.gpu);
        qilin::host::Display::Options o;
        o.title = "Billy Hatcher and the Giant Egg";
        o.headless = offscreen;
        if (offscreen) o.width = dump_size.w, o.height = dump_size.h;  // what BILLY_DUMP saves: the picture as shown (1280x960 unless BILLY_DUMP_SIZE)
        else if (settings.window_w && settings.window_h) o.width = settings.window_w, o.height = settings.window_h;  // as last left
        o.fullscreen = settings.fullscreen;
        o.monitor = settings.monitor;
        o.x = settings.window_x == billy::Settings::kWindowCentered ? o.kCentered : settings.window_x;
        o.y = settings.window_y == billy::Settings::kWindowCentered ? o.kCentered : settings.window_y;
        o.maximized = settings.window_maximized;
        o.picture = billy::picture_of(settings);
        if (!offscreen) o.controller_history = data / "controller-paths";
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
        if (!offscreen && !again)
            if (const std::string why = qilin::host::begin_start(data); !why.empty())
                rt::log("other programs' Vulkan overlays are left out of this run: %s (QILIN_VULKAN_LAYERS=on keeps them)", why.c_str());
#endif
        rt::log("starting Vulkan (%s)", offscreen ? "offscreen" : "windowed output");
        display = std::make_unique<qilin::host::Display>(o);
        if (!offscreen && !again) qilin::host::watch_session_end();  // (after SDL's video: it sets the program's DPI awareness first)
        if (!display->mode_note().empty()) rt::log("%s", display->mode_note().c_str());
        if (auto* w = static_cast<SDL_Window*>(display->sdl_window())) {
            if (const char* backend = SDL_GetCurrentVideoDriver()) rt::log("SDL video driver: %s", backend);
            if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w)))
                rt::log("display: %dx%d at %.2f Hz%s", m->w, m->h, double(m->refresh_rate), settings.variable_refresh ? " (variable refresh)" : "");
        }
        // The render resolution: auto is the smallest whole multiple whose 480 picture lines fill the
        // window as it is now (full screen: the screen). The renderer keeps it for the run.
        int window_w = 0, window_h = 0;
        if (auto* w = static_cast<SDL_Window*>(display->sdl_window())) SDL_GetWindowSizeInPixels(w, &window_w, &window_h);
        else window_w = int(o.width), window_h = int(o.height);  // offscreen: its picture's (2x for 960 lines, not the 3x of no size)
        unsigned scale = billy::render_scale(settings, window_h, window_w,
                                             billy::aspect_ratio(settings, window_h > 0 ? float(window_w) / float(window_h) : 4.0f / 3.0f));
        if (settings.scale == 0) rt::log("render resolution auto: %ux for a window %d pixels high", scale, window_h);
        if (billy::enhance::aspect_supported()) {
            aspect = billy::aspect_ratio(settings, window_h > 0 ? float(window_w) / float(window_h) : 4.0f / 3.0f);
            billy::enhance::set_aspect(aspect, settings.hud);
        }
        {  // the HUD moved in from the screen's edges (a custom placement)
            float across = 0, down = 0;
            billy::hud_insets(settings, across, down);
            billy::hud::set_insets(across, down);
        }
        billy::hud::set_log_clock([] { return billy::frame_count() / 60.0; });  // (BILLY_HUD_LOG's)
        if (billy::enhance::frame_rate_supported()) billy::enhance::set_frame_rate(settings.frame_rate, 0);
        else rt::log("frame rate: the game's own (pictures between frames aren't in this build)");
        if (scale_override) scale = static_cast<unsigned>(std::clamp(*scale_override, 1, 8));
        rt::log("initialising the renderer on %s", display->device_name().c_str());
        renderer = std::make_unique<billy::Renderer>(display->gpu(), scale, settings.anisotropy, settings.msaa);
        pipelines_of = renderer.get();
        display->set_pipeline_cache(renderer->pipeline_cache());  // (the window's own pipelines kept with the game's)
        if (display->sdl_window()) {
            menu = std::make_unique<billy::Menu>(*display, settings, data, renderer->pipeline_cache());
            if (menu->ok()) {
                menu->set_starting(!again);
                menu->tick();
                display->present_again();  // Show the starting screen before audio initialises.
            }
        } else if (offscreen && std::getenv("BILLY_MENU")) {  // a scripted menu, drawn into the offscreen picture (menu.hpp)
            menu = std::make_unique<billy::Menu>(*display, settings, data, renderer->pipeline_cache());
            if (!menu->ok()) menu.reset();
        }
        billy::g_before_exit = [] {
            if (billy::Renderer* r = pipelines_of) r->save_now();
        };
        billy::gx::set_rendering(true);
        scale = renderer->scale();  // (lower than asked where the GPU can't make an EFB that large)
        rt::log("drawing with %s, the EFB at %ux%s%s", display->device_name().c_str(), scale,
                display->gpu().dynamic_blend ? "; blend state set per draw (no pipeline to build for a new one)" : "",
                display->gpu().present_wait ? "; waits for each frame to reach the screen" : "");
        if (!again) {  // what a report needs: the driver, and the other programs' layers that load into every game
            const qilin::host::Gpu& gpu = display->gpu();
            rt::log("graphics driver: %s", gpu.driver.c_str());
            std::string overlays;
            for (const std::string& layer : gpu.layers)
                if (qilin::host::Gpu::overlay_layer(layer)) overlays += (overlays.empty() ? "" : ", ") + layer;
            if (!overlays.empty())
                rt::log("Vulkan layers of other programs: %s%s", overlays.c_str(),
                        qilin::host::Gpu::overlays_left_out() ? " (left out)" : " (QILIN_VULKAN_LAYERS=off leaves them out)");
            if (gpu.software) {
                rt::log("this graphics device is a program, not a graphics card: the game will be slow (is the card's driver installed?)");
                settings_problems.push_back("Drawing with " + gpu.name + ", a program and not a graphics card: the game will be slow. Install the graphics card's driver.");
            }
        }
        renderer_scale = scale;
        if (menu) {
            menu->set_running_scale(scale);
            if (!again && !settings_problems.empty()) {
                std::string text;
                for (const std::string& line : settings_problems) text += (text.empty() ? "" : "\n") + line;
                menu->notify(text);
            }
        }
        if (!again) apply_texture_packs();
    };
    if (!headless) start_drawing(false);
    std::unique_ptr<qilin::host::AudioOut> audio;
    // (BILLY_AUDIO=1: sound without a window too, to test its queue; SDL_AUDIO_DRIVER=dummy plays to nowhere.)
    if ((!headless && !offscreen) || std::getenv("BILLY_AUDIO")) {
        // (With no window nothing reads SDL's events, so SDL mustn't turn Ctrl+C or a kill into one.)
        if (headless) SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        qilin::host::AudioOut::Options ao;
        ao.device = settings.sound_device, ao.output = settings.sound_output, ao.latency_ms = settings.sound_latency_ms;
        ao.exclusive = settings.sound_exclusive;
        rt::log("opening the sound device");
        audio = std::make_unique<qilin::host::AudioOut>(ao);
        rt::log("sound: %s, %s; %.0f ms queued ahead of a %.1f ms device period%s", audio->device_name().c_str(),
                audio->surround() ? "5.1 decoded from Dolby Surround" : "stereo", audio->target_ms(), audio->device_period_ms(),
                audio->latency_raised() ? " (the latency asked for is less than this device can be kept fed with: raised)" : "");
        billy::set_audio_sink([](const int16_t* lr, size_t frames, unsigned rate, void* out) {
            static_cast<qilin::host::AudioOut*>(out)->push(lr, frames, rate);
        }, audio.get());
    }
    // From now on Ctrl+C, the console window closed, the session ending or a signal end the game as its
    // window's close does: the save under way finished, the settings and the pipelines kept.
    qilin::host::take_quit_requests(!headless && !offscreen);
    billy::run_on_host_thread([](void*) { billy::start_game(); }, nullptr);

    // Each port's controls, with each key's name looked up once (again when the menu changes them).
    billy::BoundControls bound[billy::kPlayers];
    uint32_t bound_for[billy::kPlayers] = {};  // the controller each is fitted to (fit_controls), by its id
    std::vector<billy::BoundInput> bound_reset;  // the console's reset button
    std::vector<billy::BoundInput> bound_mute;   // the sound off and on
    bool mute_was_held = false;
    const auto look_up_controls = [&] {
        const auto look_up_shared = [&](const std::vector<billy::Binding>& from, const char* name, std::vector<billy::BoundInput>& to) {
            to.clear();
            for (const billy::Binding& b : from) {
                int key = -1;
                if (b.kind == billy::Binding::kKey && display && display->sdl_window() && (key = display->key_code(b.key.c_str())) < 0) {
                    // (A key this keyboard layout or SDL version doesn't name: left out, not a reason to stop.)
                    rt::log("billy.ini: [controls] %s = key:%s, but there's no key called '%s' here: left out", name, b.key.c_str(), b.key.c_str());
                    continue;
                }
                to.push_back({b.kind, b.pad, key});
            }
        };
        look_up_shared(settings.reset, "reset", bound_reset);
        look_up_shared(settings.mute, "mute", bound_mute);
        for (unsigned p = 0; p < billy::kPlayers; ++p) {
            bound[p] = {};
            for (unsigned c = 0; c < billy::kControlCount; ++c)
                for (const billy::Binding& b : settings.players[p].controls[c]) {
                    int key = -1;
                    if (b.kind == billy::Binding::kKey && display && display->sdl_window() && (key = display->key_code(b.key.c_str())) < 0) {
                        rt::log("billy.ini: [player%u] %s = key:%s, but there's no key called '%s' here: left out", p + 1,
                                billy::control_name(static_cast<billy::Control>(c)), b.key.c_str(), b.key.c_str());
                        continue;
                    }
                    if (b.kind != billy::Binding::kPad) bound[p].has_keys = true;
                    bound[p].controls[c].push_back({b.kind, b.pad, key});
                }
            if (SDL_Gamepad* const g = bound_for[p] ? SDL_GetGamepadFromID(bound_for[p]) : nullptr) {
                // (An arcade stick for a console reports a stick at rest that isn't there.)
                billy::fit_controls(bound[p], {SDL_GetJoystickTypeForID(bound_for[p]) != SDL_JOYSTICK_TYPE_ARCADE_STICK && SDL_GamepadHasAxis(g, SDL_GAMEPAD_AXIS_LEFTX),
                                              SDL_GamepadHasAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) || SDL_GamepadHasAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)});
            }
        }
    };
    look_up_controls();
    // BILLY_INPUT, BILLY_INPUT2 ... BILLY_INPUT4: a script for each port (input_map.hpp).
    std::vector<billy::ScriptStep> scripts[billy::kPlayers];
    bool scripted[billy::kPlayers] = {};
    for (unsigned p = 0; p < billy::kPlayers; ++p) {
        const std::string variable = p ? "BILLY_INPUT" + std::to_string(p + 1) : std::string("BILLY_INPUT");
        const char* text = std::getenv(variable.c_str());
        std::string error;
        scripted[p] = text != nullptr;
        if (text && !billy::parse_input_script(text, scripts[p], error)) rt::fatal(nullptr, "%s: %s", variable.c_str(), error.c_str());
    }
    // Deterministic runs: the scripts are played on the game's thread, where it reads its pads, at its own frame.
    if (billy::deterministic() && std::any_of(scripted, scripted + billy::kPlayers, [](bool on) { return on; })) {
        static std::vector<billy::ScriptStep>* s_scripts = scripts;
        static bool* s_scripted = scripted;
        billy::set_pad_source([](int port, billy::GcPad& pad) {
            if (port < 0 || port >= int(billy::kPlayers) || !s_scripted[port]) return false;
            const double now = billy::frame_count() / 60.0;
            static double marked_at[billy::kPlayers] = {-1.0, -1.0, -1.0, -1.0};
            if (marked_at[port] != now) {
                marked_at[port] = now;
                if (billy::update_script_marks(
                        s_scripts[port], now, [](uint32_t a) { return a >= 0x80000000u && a < 0x817FFFFCu ? rt::peek32(a) : 0u; },
                        [](uint32_t a, uint32_t v) {
                            if (a >= 0x80000000u && a < 0x817FFFFCu) rt::poke32(a, v);
                        }))
                    rt::log("input script %d: a mark came or a poke was written at %.2f s", port + 1, now);
                bool reset = false;
                for (unsigned p = 0; p < billy::kPlayers; ++p) reset = reset || billy::script_reset(s_scripts[p], now);
                if (billy::g_reset_button.exchange(reset, std::memory_order_relaxed) != reset)
                    rt::log("the reset button %s", reset ? "pressed" : "let go");
            }
            billy::ScriptWorld world;
            world.camera = billy::mtxtag::camera_heading(world.heading[0], world.heading[1]);
            world.player = billy::mtxtag::player_position(world.at[0], world.at[1]);
            pad = billy::GcPad{true, 0, 0, 0, 0, 0, 0, 0};
            billy::apply_input_script(s_scripts[port], now, pad, &world);
            return true;
        });
    }

    const auto dump = offscreen ? rt::environment_path("BILLY_DUMP") : std::filesystem::path{};
    // (Said: set with a window or --headless, nothing was dumped and nothing said why.)
    if (!offscreen && !rt::environment_path("BILLY_DUMP").empty())
        rt::log("BILLY_DUMP is only for --offscreen runs (the pictures are read back from its target): nothing is dumped");
    std::ofstream dump_index;
    if (!dump.empty()) {
        // (The error_code form: the throwing one ended the program with an uncaught exception, no
        // message, for a folder that can't be made: a read-only drive, a file of that name.)
        std::error_code dump_ec;
        std::filesystem::create_directories(dump, dump_ec);
        if (dump_ec)
            rt::fatal(nullptr, "BILLY_DUMP: can't make the folder %s: %s", qilin::utf8_path(dump).c_str(), dump_ec.message().c_str());
        dump_index.open(dump / "frames.csv", std::ios::trunc);
        if (!dump_index) rt::fatal(nullptr, "BILLY_DUMP: can't write %s", qilin::utf8_path(dump / "frames.csv").c_str());
        dump_index << "file,vi_retrace,game_seconds,phase,window\n";
    }
    // What is dumped: windows of pictures, each from a time of the game's (seconds, converted to frames without
    // overflowing uint32_t), `count` of them (0: on and on) taken `every` pictures shown. BILLY_DUMP_FROM,
    // BILLY_DUMP_EVERY and BILLY_DUMP_COUNT make one; BILLY_DUMP_AT=<seconds>:<count>[:<every>],... several, in
    // order of time, for checking several points of one scripted run (tools/frame_dump): the run leaves once
    // the last is dumped. BILLY_DUMP_COUNT=n: leave once n pictures are dumped (a check's run that would
    // otherwise go on until it is stopped from outside, the card's write perhaps cut short).
    struct DumpWindow {
        uint32_t from;
        uint64_t count, every;
    };
    const auto to_frames = [](double seconds) { return static_cast<uint32_t>(std::clamp(seconds * 60.0, 0.0, double(UINT32_MAX))); };
    std::vector<DumpWindow> dump_windows;
    bool leave_after_windows = false;
    if (!dump.empty()) {
        if (const char* at = std::getenv("BILLY_DUMP_AT"); at && *at) {
            for (std::string_view text = at; !text.empty();) {
                const size_t comma = text.find(',');
                const std::string item(text.substr(0, comma));
                text = comma == text.npos ? std::string_view{} : text.substr(comma + 1);
                double seconds = 0;
                unsigned long long count = 0, step = 1;
                const int got = std::sscanf(item.c_str(), "%lf:%llu:%llu", &seconds, &count, &step);
                if (got < 2 || !std::isfinite(seconds) || seconds < 0 || count == 0 || step == 0 ||
                    (!dump_windows.empty() && to_frames(seconds) < dump_windows.back().from))
                    rt::fatal(nullptr, "BILLY_DUMP_AT: \"%s\" isn't <seconds>:<count>[:<every>] after the one before", item.c_str());
                dump_windows.push_back({to_frames(seconds), count, step});
            }
            leave_after_windows = true;
        } else {
            const uint64_t count = rt::env_integer<uint64_t>("BILLY_DUMP_COUNT").value_or(0);
            dump_windows.push_back({to_frames(rt::env_finite_real("BILLY_DUMP_FROM").value_or(0.0)), count,
                                    std::max<uint64_t>(1, rt::env_integer<uint64_t>("BILLY_DUMP_EVERY").value_or(60))});
            leave_after_windows = count != 0;
        }
    }
    bool leave_once_scripted = false;                       // the windows dumped: leave once a scripted menu is done
    size_t dump_window = 0;                                 // the window being dumped
    uint64_t window_shown = 0, window_dumped = 0, dumped = 0;  // pictures shown and dumped in it, and dumped in all
    const uint32_t dump_w = dump_size.w, dump_h = dump_size.h;  // the offscreen target's size (above)
    const uint32_t dump_burst = [] {  // BILLY_DUMP_BURST=n: see the dump, at the end of the loop
        return static_cast<uint32_t>(std::clamp(rt::env_integer<int>("BILLY_DUMP_BURST").value_or(1), 1, 16));
    }();
    // Pictures between frames (interp.hpp): when the newest frame came, what VI shows, and the
    // clock for presents that nothing else paces. BILLY_PRESENT_HZ stands in for a display's
    // refresh where there is none (--offscreen), for tests.
    const double present_hz_override = [] {
        const auto hz = rt::env_finite_real("BILLY_PRESENT_HZ");
        return hz ? std::clamp(*hz, 1.0, 1000.0) : 0.0;
    }();
    const auto clock_ns = [] {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    uint64_t arrived_ns = 0, next_present_ns = 0;
    qilin::host::SeenAt seen_at;                       // the vblank each picture between takes
    uint32_t vi_xfb = 0, vi_h = 0;
    bool was_between = false, was_unlimited = false;
    double shown_phase = 1.0;
    uint8_t trigger_clicks[billy::kPlayers] = {};
    billy::LetGo let_go;  // after the menu: what is held then isn't the game's
    bool reset_hangs = false;
    uint64_t sequence = 0;
    // The wait for a frame to draw ends at VI's next retrace too, which is then shown at once: a
    // retrace while the main thread waited showed its picture only when a frame came or the wait
    // ran out (4 ms, or the input's time before the next retrace), as Punch-Out!! Wii
    // QilinRecomp's did before the same change.
    static const uint64_t* vi_seen = nullptr;
    vi_seen = &sequence;
    const auto vi_ahead = +[] { return billy::xfb_sequence() != *vi_seen; };
    uint64_t taken = 0;                                // frames taken from the recorder, numbered as it hands them over
    std::unordered_map<uint32_t, uint64_t> xfb_frame;  // the frame that last copied to each XFB (BILLY_LATENCY)
    uint32_t newest_xfb = 0;                           // the frame buffer the newest frame copied to
    std::unique_ptr<billy::gx::Frame> waiting_frame;    // taken while waiting to present, drawn next pass
    uint64_t waiting_since = 0;                        // when it was taken (its arrival, for the pictures between)
    bool newest_foretold = false;                      // the newest frame's copy is foretold, its real one not yet come
    bool vi_pending = false;                           // a retrace waiting for that real copy, until confirm_by
    uint32_t pending_xfb = 0, pending_w = 0, pending_h = 0;
    uint64_t confirm_by = 0;
    bool window_closed = false;                        // (seen by a look at the input between passes)
    // Quitting (the window closed, the menu's Quit) while the game writes to a memory card: the
    // write is committed when the card's time is up, in game time, which stands still while the game
    // is parked or once the program has ended, so leaving at once dropped the save. The game runs on
    // (the menu closed, frames shown) until the card has been quiet a moment, a few seconds at most.
    std::optional<std::chrono::steady_clock::time_point> quit_by;
    constexpr uint64_t kCardQuietNs = billy::kCardQuietNs;
    const auto leave = [&](const char* why) {
        bool soon = false;  // (the system ends the program itself in about five seconds)
        (void)qilin::host::quit_requested(&soon);
        // (As it does to an app swiped away while in the background, on Android: the game is parked there by then, and runs
        // no more. What it had under way is made whole at once.)
        const bool put_away = display && display->in_background(), still = put_away && billy::game_parked();
        soon = soon || put_away;
        if (still) (void)billy::card_finish_now();
        if (!still && !quit_by && billy::card_saving(kCardQuietNs)) {
            rt::log("%s while the game is saving: it finishes first", why);
            if (menu) menu->drop_restart();  // (one waiting for the same save would start the game again at its end)
            quit_by = std::chrono::steady_clock::now() + std::chrono::seconds(soon ? 3 : 5);
            if (menu && menu->is_open()) menu->close_now();
            return;
        }
        if (!still && quit_by && billy::card_saving(kCardQuietNs)) {
            const auto now = std::chrono::steady_clock::now();
            if (now < *quit_by) {
                if (menu && menu->is_open()) menu->close_now();  // (opened again meanwhile: the save would stand still)
                return;
            }
            // A change to the card still under way (a slow drive's) is made whole with the game parked, as a
            // restart from the menu does it: left so, it was dropped.
            billy::request_background_pause(true);
            if (!billy::game_parked() && now < *quit_by + std::chrono::milliseconds(soon ? 700 : 2000)) return;
            const unsigned made = billy::game_parked() ? billy::card_finish_now() : 0;
            rt::log("the save didn't finish in time: leaving anyway (%u memory card change%s under way made first)", made, made == 1 ? "" : "s");
        } else if (quit_by) {
            rt::log("the save is done");
        } else {
            rt::log("%s", why);
        }
        // (A window closed at once may have been black: only the menu's own Quit says that the player saw it.)
        if (menu && menu->quit_requested()) qilin::host::start_done();
        // The window's size and place kept for the next start (each start opened at 960x720 again).
        if (display && billy::remember_window(*display, settings) && !(menu && menu->is_open())) billy::save_settings_later(data, settings);  // (before_exit waits for it)
        // The menu's changes saved, as its own Close saves them: the menu's Quit and the window
        // closed with the menu open lost them.
        if (menu && menu->is_open()) menu->close_now();
        if (menu) menu->finish_pending_capture();  // (F9 just before: with the pictures it has)
        // Closed for the player now: the pipelines' last save goes on behind it.
        if (audio) audio->set_paused(true);
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
        if (display && display->sdl_window()) SDL_HideWindow(static_cast<SDL_Window*>(display->sdl_window()));
#endif
        billy::before_exit();
        rt::flush_log();
        std::fflush(nullptr);
        qilin::host::quit_done();  // (Windows, signing out, waits for this)
        std::_Exit(0);  // guest threads are parked on host threads: no static destructors
    };
    // Put away, the app may be ended without another word (iPadOS, Android): the menu's changes and the log's last lines
    // are written before the system hears that it is ready for it, and iPadOS is asked for the time a save under way needs.
    // The system ends the largest apps first: what the game can do without is given back when memory is short.
    const auto give_back = [&] {
        billy::gx::textures_low_memory();
        if (renderer) renderer->give_back();
#if defined(__ANDROID__)
        mallopt(M_PURGE, 0);  // (what the program itself has freed, which its allocator keeps for later)
#endif
    };
    const auto put_away_step = [&] {
#if defined(QILIN_IOS)
        qilin::host::ios::background_time(true);
#endif
        give_back();  // (the system ends the largest apps first)
        if (menu && menu->is_open()) menu->save_now();
        (void)qilin::host::file_writes().wait(std::chrono::seconds(1));
        rt::flush_log();
    };
    if (display) display->set_background_step(put_away_step);
    const uint64_t input_lead_ns = [] {
        return uint64_t(std::max(0, rt::env_integer<int>("BILLY_INPUT_LEAD_US").value_or(2000))) * 1000;
    }();
    std::vector<uint8_t> rgba;
    if (display) start_watchdog();
#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
    billy::Background background;  // the app in the background: the game parked once its save is done, its sound paused
    std::deque<std::unique_ptr<billy::gx::Frame>> background_frames;  // the game's frames meanwhile
#endif
    bool focus_paused = false;     // pause_unfocused: the game parked while the window hasn't the focus
    int joined_pads = 0;           // controllers that had joined, as last looked at (pause_on_disconnect)
    uint64_t slept = qilin::host::slept_ms(), next_sleep_look = 0;  // pause_asleep
    bool was_dark = false;
    // Every controller at rest (and still plugged in: the game mustn't see them go).
    const auto rest_pads = [] {
        billy::g_reset_button.store(false, std::memory_order_relaxed);
        for (unsigned p = 0; p < billy::kPlayers; ++p) {
            billy::GcPad rest = billy::gc_pad(int(p));
            rest = billy::GcPad{rest.connected, 0, 0, 0, 0, 0, 0, 0};
            billy::set_gc_pad(int(p), rest);
        }
    };
    // The device lost while the game runs (the driver stopped or reset the GPU: a driver's fault or
    // update, a graphics card overheating, the PC woken from sleep). Any call that draws throws
    // host::DeviceLost on this thread, which ends the loop's pass; here the game is parked at its
    // next retrace, a save under way let finish first, everything that drew made again on a new
    // device, and the game goes on. Its textures are decoded again; pictures it had copied from the
    // EFB before are gone until it copies them again. While no card is there, the window waits
    // for one. Lost again and again (kLosses in two minutes): the player is told, and the program ends.
    constexpr size_t kLosses = 3;
    std::vector<std::chrono::steady_clock::time_point> losses;
    uint32_t drawing_again_at = 0;  // the retrace it went on at
    const bool windowed = display && display->sdl_window();
    std::function<void()> live_step;        // the window held by the mouse (below)
    const char* lost_while_held = nullptr;  // the device lost during it
    const auto drop_frames = [] {
        while (auto f = billy::gx::next_frame(0)) billy::gx::frame_dropped(*f), billy::gx::recycle_frame(std::move(f));
    };
    const auto draw_again = [&](const char* call) {
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(losses, [now](auto t) { return now - t > std::chrono::minutes(2); });
        losses.push_back(now);
        rt::log("%s: VK_ERROR_DEVICE_LOST: the graphics driver stopped or reset the GPU (%zu in the last two minutes)", call, losses.size());
        main_doing("starting to draw again after the graphics device was lost");
        qilin::host::throw_lost(false);   // (no second one is caught while what is left of the first is cleared)
        billy::gx::set_rendering(false);  // the game's frames are dropped, so nothing of it waits here
        waiting_frame.reset(), waiting_since = 0;
#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
        background_frames.clear();
#endif
        if (display) display->rumble_off();
        rest_pads();
        if (menu && menu->is_active()) menu->close_now();  // (also one asked for and not open yet: its pause outlived it)
        const auto pass_until = [&](std::chrono::seconds most, const auto& done) {
            const auto end = std::chrono::steady_clock::now() + most;
            while (!done() && std::chrono::steady_clock::now() < end) {
                drop_frames();
                g_main_passes.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };
        pass_until(std::chrono::seconds(5), [] { return !billy::card_saving(kCardQuietNs); });
        billy::request_background_pause(true);
        if (audio) audio->set_paused(true);
        pass_until(std::chrono::seconds(2), [] { return billy::game_parked(); });
        // (One that takes longer is made now: the program may end below. Its callback still comes in its time.)
        if (billy::game_parked()) (void)billy::card_finish_now();
        drop_frames();
        pipelines_of = nullptr;
        if (menu) menu->restart_if_waiting();  // (the player asked for one: the program started next has a device of its own)
        menu.reset();
        if (display) display->set_pipeline_cache(VK_NULL_HANDLE);
        renderer.reset();
        between_load.reset();
        between_ns_before = between_timed_before = 0;
        // The driver may be away for a while (being updated): the window waits for it, and can be closed.
        if (display && losses.size() < kLosses) {
            main_doing("waiting for a graphics card after the device was lost");
            unsigned told = 0;
            const auto waited = display->wait_for_card([&](unsigned none_yet) {
                drop_frames();
                g_main_passes.fetch_add(1, std::memory_order_relaxed);
                if (none_yet && !std::exchange(told, none_yet)) rt::log("no graphics card can be drawn with just now: the game waits until one can");
                return !qilin::host::quit_requested();
            });
            if (waited == qilin::host::Display::CardWait::Closed) {
                rt::log("closed, or asked to end, while waiting for the graphics driver");
                for (;; SDL_Delay(20)) leave("the game ends here (saves are kept)");  // (doesn't return, once the memory card is quiet)
            }
            if (waited == qilin::host::Display::CardWait::None) rt::log("no graphics card in 90 seconds");
        }
        if (display && billy::remember_window(*display, settings)) billy::save_settings_later(data, settings);  // (the window made again as large)
        if (display) display->leave_pads();  // (the players keep their controllers and places)
        display.reset();
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)  // (these show every fatal error already)
        // No device, or one lost as it is made: the end, by rt::fatal; the player sees why.
        if (windowed)
            rt::on_fatal([](const char* message) {
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Billy Hatcher and the Giant Egg",
                                         (std::string("The graphics driver stopped, and the game can't go on drawing. Your saves are safe: start the "
                                                      "game again. If it keeps happening, update the graphics driver, or lower the render "
                                                      "resolution in the settings.\n\n") + message).c_str(), nullptr);
            });
#endif
        if (losses.size() >= kLosses) {
            billy::before_exit();
            rt::fatal(nullptr, "the graphics device was lost %zu times in two minutes: the game ends here (saves are kept)", losses.size());
        }
        start_drawing(true);
        billy::gx::textures_lost();  // (after it, so that no frame bringing the textures anew is dropped before frames are taken again)
#if !defined(QILIN_IOS) && !defined(QILIN_ANDROID)
        rt::on_fatal(nullptr);
#endif
        if (windowed) display->set_live_resize(live_step);
        display->set_background_step(put_away_step);
        lost_while_held = nullptr;
        look_up_controls();
        xfb_frame.clear();
        newest_xfb = 0, newest_foretold = vi_pending = was_between = was_unlimited = false;
        arrived_ns = next_present_ns = 0, seen_at.forget();
        billy::interp::restart_cadence();
        let_go.ask();
        drawing_again_at = billy::frame_count();
        if (audio && !focus_paused) audio->set_paused(false);
        billy::request_background_pause(false);
        if (menu) menu->notify("The graphics driver stopped and was started again. The game goes on where it was.");
        rt::log("drawing again after the lost device, %.1f s later", std::chrono::duration<double>(std::chrono::steady_clock::now() - now).count());
        qilin::host::throw_lost(true);
    };
    // BILLY_TEST_DEVICE_LOST=<seconds of game time> (tests): there, the driver's answer to a frame is taken for a lost device.
    double lose_at = rt::env_finite_real("BILLY_TEST_DEVICE_LOST").value_or(-1.0);
    if (display) qilin::host::throw_lost(true);
    // A frame of the game drawn outside the pass below that times and shows it.
    const auto draw_apart = [&](std::unique_ptr<billy::gx::Frame> f) {
        if (f->textures_age != billy::gx::textures_age()) {  // (recorded before the device was lost, with its textures)
            billy::gx::frame_dropped(*f);
            billy::gx::recycle_frame(std::move(f));
            return;
        }
        if (!f->confirming) ++taken;
        const uint64_t came = f->confirming ? 0 : billy::interp::frame_arrived(clock_ns());
        billy::enhance::frame_taken(f->serial);
        for (const auto& c : f->copies)
            if (c.to_xfb) xfb_frame[c.dest & 0x1FFFFFFFu] = taken, newest_xfb = c.dest, newest_foretold = f->foretold;
        if (was_between) {
            renderer->render_held(std::move(f));
            if (came) arrived_ns = came;
        } else {
            renderer->render(*f);
            renderer->keep_for_motion(std::move(f));
        }
        billy::latency::frame_drawn(taken);
    };
    // While the window is moved or resized (Display::set_live_resize: Windows holds poll meanwhile), the
    // frames the game sends are drawn in order and what VI shows is presented, as a pass would: the game,
    // its pictures and its sound stood still for as long as the window was held.
    // Run from inside SDL's event pump, which no exception may cross: a lost device waits for the poll's end.
    live_step = [&] {
        if (!display || !renderer || lost_while_held) return;
        g_main_passes.fetch_add(1, std::memory_order_relaxed);
        try {
            if (menu && menu->is_open()) {
                display->present_again();
                return;
            }
            for (int k = 0; k < 2; ++k) {
                auto f = waiting_frame ? std::move(waiting_frame) : billy::gx::next_frame_us(0);
                if (!f) break;
                waiting_since = 0;
                draw_apart(std::move(f));
            }
            uint32_t xfb = 0, w = 0, h = 0;
            if (!billy::take_xfb(&sequence, 0, xfb, w, h)) return;
            vi_xfb = xfb, vi_h = h, vi_pending = false;
            if (const qilin::host::Image* x = xfb && !renderer->cpu_wrote_xfb(xfb) ? renderer->xfb(xfb) : nullptr) {
                renderer->set_shown(x);
                if (display->present_image(x->image, x->view, x->width, x->height, billy::enhance::shown_aspect(), h)) picture_presented();
            }
        } catch (const qilin::host::DeviceLost& lost) {
            lost_while_held = lost.call;
        }
    };
    if (display && renderer) display->set_live_resize(live_step);
    for (;;) try {
        g_main_passes.fetch_add(1, std::memory_order_relaxed);
        main_doing("the window's events, input and settings");
        if (lose_at >= 0 && renderer && billy::frame_count() / 60.0 >= lose_at) lose_at = -1.0, renderer->lose_device();
        {  // What the game itself set in SRAM (os.hpp) goes into the settings file, as the console keeps it.
            const int stereo = billy::g_game_set_stereo.exchange(-1, std::memory_order_relaxed);
            const bool sound_changed = stereo >= 0 && settings.sound != unsigned(stereo);
            if (sound_changed) {
                settings.sound = unsigned(stereo);
                rt::log("the game changed the console's sound mode: %s (saved)", settings.sound ? "stereo" : "mono");
                billy::save_settings_later(data, settings);  // (on the file thread: this one presents)
            }
            const int pal60 = billy::g_game_set_eurgb60.exchange(-1, std::memory_order_relaxed);  // (a PAL build's 50 or 60 Hz)
            if (pal60 >= 0 && settings.eu_rgb60 != (pal60 != 0)) {
                settings.eu_rgb60 = pal60 != 0;
                rt::log("the game changed the console's video mode: %s (saved)", settings.eu_rgb60 ? "60 Hz (EuRGB60)" : "50 Hz");
                billy::save_settings_later(data, settings);  // (on the file thread: this one presents)
            }
        }
        if (display) {
            std::array<std::string, qilin::host::kPlayerPlaces> chosen;
            for (unsigned p = 0; p < billy::kPlayers; ++p) chosen[p] = settings.players[p].controller;
            display->set_player_controllers(chosen);
            display->set_input_thresholds(settings.stick_threshold, settings.trigger_threshold);
            display->set_rumble_strength(settings.rumble_strength);
        }
        billy::g_disc_speed.store(settings.disc_speed, std::memory_order_relaxed);  // (the menu's choice, live)
        if (audio) {
            audio->set_shape({settings.mono, settings.night, settings.balance});
            audio->set_volume(settings.volume, settings.muted || (settings.mute_unfocused && display && display->sdl_window() && !display->focused()));
        }
        if (audio)  // a sound device unplugged: on to the default one
            if (const std::string note = audio->keep_playing(); !note.empty()) rt::log("%s", note.c_str());
        if (display && (window_closed || !display->poll())) {
            window_closed = false;
            if (!quit_by) leave("window closed");
        }
        if (display && display->take_low_memory()) give_back();
        if (lost_while_held) throw qilin::host::DeviceLost{lost_while_held};
        if (!quit_by && qilin::host::quit_requested()) leave("asked to end by the system (Ctrl+C, a signal, or the session ending)");
        if (quit_by) leave("");  // (gone once the save is)
#if defined(QILIN_IOS) || defined(QILIN_ANDROID)
        // The app in the background (the display saw it at its poll): its sound pauses and nothing is
        // drawn (the system allows no GPU work there). A save under way is let finish first, three seconds
        // at the most (background.hpp), the frames of the game meanwhile kept and drawn on the way back, as
        // each holds textures the next ones go on using; then the game parks at its next retrace with its
        // time stopped (os.hpp). In front again, it goes on where it was (the display makes its images
        // again at the next present). The settings menu, if open, keeps its own pause.
        if (display) {
            const billy::Background::Act act =
                background.look({display->in_background(), billy::card_saving(kCardQuietNs), billy::game_parked(), SDL_GetTicks()});
            if (act.enter) {  // (the menu's changes are saved already: put_away_step)
                if (renderer) renderer->save_soon();
                if (audio) audio->set_paused(true);
                display->rumble_off();
                rest_pads();
                if (act.go_on) rt::log("the app is in the background while the game is saving: it finishes first");
            }
            if (act.park) billy::request_background_pause(true);
            if (act.finish) {
                if (const unsigned made = billy::card_finish_now()) rt::log("in the background: %u memory card change%s under way made", made, made == 1 ? "" : "s");
                if (billy::Renderer* r = pipelines_of) r->save_now();  // (what was compiled since the last save)
                rt::flush_log();
            }
#if defined(QILIN_IOS)
            // (Also with the app gone and back within one poll, which nothing here saw.)
            if (act.over || !display->in_background()) qilin::host::ios::background_time(false);
#endif
            if (display->in_background()) {
                if (background.going_on() && renderer && background_frames.size() < 180)
                    if (auto f = waiting_frame ? std::move(waiting_frame) : billy::gx::next_frame_us(0)) background_frames.push_back(std::move(f));
                SDL_Delay(background.going_on() ? 5 : 50);  // the system suspends the app meanwhile: this only runs on the way in and out
                continue;
            }
            if (act.back) {
                slept = qilin::host::slept_ms();  // (a phone asleep with the app away: not a computer that slept)
                billy::request_background_pause(false);
                if (audio && !focus_paused) audio->set_paused(false);
                let_go.ask();
                if (!background_frames.empty()) {
                    for (; !background_frames.empty(); background_frames.pop_front()) draw_apart(std::move(background_frames.front()));
                    renderer->discard_held();  // (no history for the pictures to come)
                    arrived_ns = next_present_ns = 0, seen_at.forget();
                    billy::interp::restart_cadence();
                }
            }
        }
#endif
        // Full screen as last left (F11, Alt+Enter), kept for the next start.
        if (display && display->take_fullscreen_changed() && !qilin::host::steam_game_mode() && display->fullscreen() != settings.fullscreen) {
            settings.fullscreen = display->fullscreen();
            billy::save_settings_later(data, settings);  // (on the file thread: this one presents)
        }
        if (display && menu && !quit_by && !menu->scripted()) {
            // A controller that was playing unplugged (its battery, a cable): the settings menu opens over
            // the paused game, rather than the level going on without the player ([controls] pause_on_disconnect).
            int joined = 0;
            for (unsigned p = 0; p < billy::kPlayers; ++p) joined += display->pad_connected(int(p));
            if (joined < joined_pads && settings.pause_on_disconnect && !menu->is_active()) {
                rt::log("a controller that was playing was disconnected: the settings menu opens (pause_on_disconnect)");
                menu->pause_for("A controller was disconnected: the game is paused. Connect it again, then close this menu (Esc).");
            }
            joined_pads = joined;
            // The computer slept: the player comes back to a paused game ([display] pause_asleep).
            if (const uint64_t now_ms = SDL_GetTicks(); now_ms >= next_sleep_look) {
                next_sleep_look = now_ms + 250;
                const uint64_t all = qilin::host::slept_ms();
                if (all > slept + 5000) {
                    rt::log("the computer slept for %.0f s", double(all - slept) / 1000.0);
                    if (settings.pause_asleep) menu->pause_for("Paused: the computer slept.");
                }
                slept = all;
                // Dark screens (a lid closed, a tablet's sleep with the processor on): nobody sees the game go on.
                const bool dark = qilin::host::screen_dark();
                if (dark && !was_dark && settings.pause_asleep && !menu->is_active()) {
                    rt::log("the screens went dark");
                    menu->pause_for("Paused: the screen was off.");
                }
                was_dark = dark;
            }
        }
        if (menu) {
#if defined(QILIN_ANDROID)
            if (billy::android_touch::take_menu_request()) menu->request_toggle();  // (its Settings button)
#endif
            // No picture from the game yet: "Starting..." over the black (presented below).
            menu->set_starting(g_pictures_shown.load(std::memory_order_relaxed) == 0);
            menu->tick();
#if defined(QILIN_ANDROID)
            // The touch controller gives the game nothing while the menu is up, nor until it is let go after.
            billy::android_touch::update_ui(menu->is_active(), menu->is_active() || let_go.waiting());
#endif
            // A save the host couldn't write (card.cpp): why, on screen, as the game says only that it failed.
            if (const std::string problem = billy::take_card_problem(); !problem.empty()) menu->notify(problem);
            if (menu->quit_requested() && !quit_by) leave("quit from the settings menu");
            if (menu->take_controls_changed()) look_up_controls();
            if (menu->take_reload_textures()) apply_texture_packs(true);  // (read now; drawn from once the menu closes)
            qilin::host::rest_screen(menu->is_open() || focus_paused);  // (the game and its sound wait: the screen may go off)
            if (menu->is_open()) {  // the game is parked: the last picture, with the menu over it
                if (renderer) renderer->save_soon();
                let_go.ask();
                rest_pads();
                display->rumble_off();
                if (menu->resting()) {  // nothing to show anew: until the next input, or the menu's next look
                    display->rest(100);
                    continue;
                }
                display->present_again();
                // A scripted menu's picture (BILLY_MENU's shot), beside BILLY_DUMP's.
                if (const std::string shot = menu->take_shot(); !shot.empty()) {
                    const auto out = rt::environment_path("BILLY_DUMP");
                    uint32_t sw = 0, sh = 0;
                    display->target_size(sw, sh);
                    const auto path = (out.empty() ? data : out) / ("menu_" + shot + ".ppm");
                    if (rt::write_ppm(path, display->read_back(), sw, sh, sw, sh)) rt::log("BILLY_MENU: %s written", qilin::utf8_path(path).c_str());
                    else rt::log("BILLY_MENU: can't write %s", qilin::utf8_path(path).c_str());
                }
                // Without vsync the menu needn't spin: the display's own (Unlimited turns it off whatever
                // the setting says, and the menu was drawn as fast as the GPU could).
                if (!display->picture().vsync) SDL_Delay(8);
                continue;
            }
        }
#if !defined(QILIN_IOS)  // (iPadOS: out of the front is the background, above)
        // [display] pause_unfocused: another window (Android: another app) has the focus, the game parks (its time stopped, its
        // sound paused) as for the menu, the last picture kept on screen; back when it has the focus again
        // (the controls held then are let go first). Not before the first picture, nor while a save is waited for.
        if (display && display->sdl_window()) {
            const bool away = settings.pause_unfocused && !display->focused() && !quit_by && !(menu && menu->restart_waits()) && g_pictures_shown.load(std::memory_order_relaxed) != 0;
            if (away != focus_paused) {
                focus_paused = away;
                billy::request_focus_pause(away);
                if (audio) audio->set_paused(away);
                // (Said on the picture too: a game standing still for no reason to be seen looked hung.)
#if defined(QILIN_ANDROID)
                if (menu && away) menu->pause_note("Paused: another app is in front. Touch the picture to go on.");
#else
                if (menu && away) menu->pause_note("Paused: another window is in front.");
#endif
                if (menu && !away) menu->pause_note({});
                rt::log(away ? "the window lost the focus: the game is paused (pause_unfocused)" : "the window has the focus: the game goes on");
            }
            if (focus_paused) {
                let_go.ask();
                rest_pads();
                display->rumble_off();
                display->present_again();
                display->rest(500);  // (a still picture: twice a second, and at once when something comes)
                continue;
            }
        }
#endif
        if (renderer) renderer->set_anisotropy(settings.anisotropy);  // the menu's, once it's closed (unchanged: nothing to do)
        billy::enhance::set_draw_distance(settings.draw_distance);
        if (renderer) renderer->set_lod_bias(float(settings.lod_bias) / 4.0f);
        if (renderer) renderer->set_true_color(settings.true_color);
        apply_texture_packs();
        if (display && billy::enhance::aspect_supported()) {  // the picture's shape and the HUD's place, as they are now
            int ww = 0, wh = 0;
            if (auto* w = static_cast<SDL_Window*>(display->sdl_window())) SDL_GetWindowSizeInPixels(w, &ww, &wh);
            else ww = int(dump_size.w), wh = int(dump_size.h);  // (offscreen: its target's shape, as at the start)
            aspect = billy::aspect_ratio(settings, wh > 0 ? float(ww) / float(wh) : 4.0f / 3.0f);
            billy::enhance::set_aspect(aspect, settings.hud);
        }
        // The EFB's columns follow the picture's shape from the next frame (looked at once a second,
        // a new shape chosen in the menu was drawn blurred, or too narrow for it, for up to a second).
        if (renderer) renderer->request_widening(billy::enhance::widening());
        {
            float across = 0, down = 0;
            billy::hud_insets(settings, across, down);
            // A phone's notch, punch-hole camera or rounded corners (SDL's safe area; the whole
            // window on a desktop): the HUD at the picture's edges is moved in at least clear of
            // them where the picture reaches under them (a wide picture on a 20:9 screen), rather
            // than the parts there being cut off.
            if (auto* w = display ? static_cast<SDL_Window*>(display->sdl_window()) : nullptr) {
                int ww = 0, wh = 0;
                SDL_Rect safe{};
                if (SDL_GetWindowSize(w, &ww, &wh) && ww > 0 && wh > 0 && SDL_GetWindowSafeArea(w, &safe) && safe.w > 0 && safe.h > 0 &&
                    (safe.x > 0 || safe.y > 0 || safe.w < ww || safe.h < wh)) {
                    // The picture's place in the window as Fit shows it (Stretch fills the window;
                    // Whole multiples sit further in, so this is the most they can need).
                    const float shape = aspect > 0 ? aspect : 4.0f / 3.0f;
                    float pw = float(ww), ph = float(ww) / shape;
                    if (settings.scaling == qilin::host::Scaling::stretch) ph = float(wh);
                    else if (ph > float(wh)) ph = float(wh), pw = float(wh) * shape;
                    const float px = (float(ww) - pw) / 2, py = (float(wh) - ph) / 2;
                    const float cut_x = std::max(float(safe.x) - px, (px + pw) - float(safe.x + safe.w));
                    const float cut_y = std::max(float(safe.y) - py, (py + ph) - float(safe.y + safe.h));
                    if (cut_x > 0) across = std::max(across, std::min(cut_x / pw, 0.25f));
                    if (cut_y > 0) down = std::max(down, std::min(cut_y / ph, 0.25f));
                }
            }
            billy::hud::set_insets(across, down);
        }
        const auto sample_input = [&] {  // (without a display, --headless: the scripts alone)
            // The four controller ports (input.hpp), each from its player's bindings: the controller
            // at its place (display.hpp: by name, or in the order the controllers joined), and the
            // keyboard and mouse where the player has keys. The first port is always connected, as a
            // console with a controller in it; the others while their controller is, or with keys or
            // a script.
            billy::KeySource keys;
            if (display && display->sdl_window()) {
                // (The keyboard looked at once a pass: each key asked of the display asks SDL
                // for the window's focus again.)
                int count = 0;
                const bool* down = display->keys_down(count);
                keys.key_down = [down, count](int code) { return down && code >= 0 && code < count && down[code]; };
                keys.mouse = (display->buttons() & qilin::host::kPadClick) != 0;
            }
            const double now = billy::frame_count() / 60.0;  // game time: see the top
            billy::GcPad pads[billy::kPlayers];
            qilin::host::PadState states[billy::kPlayers];
            bool any = false, analog = false;
            // Held, for the gate after the menu, means past the player's own press thresholds (analog.hpp's
            // axis_pressed), as for a stick's direction or a trigger bound to a button: a stick drifting just
            // past its dead zone or a trigger resting a little in never reads as pressed. In the console's
            // units: a stick's travel past its dead zone (gc_stick), a trigger's from 0 (map_gc_pad).
            const float stick_zone = float(std::min(settings.stick_deadzone, 95u)) / 100.0f;
            const float stick_press = float(std::clamp(settings.stick_threshold, 5u, 95u)) / 100.0f;
            const float stick_held = std::max(0.0f, (stick_press - stick_zone) / (1.0f - stick_zone));
            const float trigger_held = float(std::clamp(settings.trigger_threshold, 5u, 95u)) / 100.0f;
            const auto stick_moved = [&](int8_t x, int8_t y, int full) {
                const float r = std::hypot(float(x), float(y));
                if (r <= 0.0f) return false;
                const float travel = (r - float(billy::kGcStickDead)) / float(full - billy::kGcStickDead);
                return std::max(std::fabs(float(x)), std::fabs(float(y))) / r * travel > stick_held;  // (its longer axis)
            };
            const auto trigger_moved = [&](uint8_t v) {
                return v && float(v - billy::kGcTriggerDead) / float(billy::kGcTriggerFull - billy::kGcTriggerDead) > trigger_held;
            };
            for (unsigned p = 0; p < billy::kPlayers; ++p) {
                const qilin::host::PadState pad = states[p] = display ? display->pad_state(int(p)) : qilin::host::PadState{};
                if (pad.id != bound_for[p]) bound_for[p] = pad.id, look_up_controls();
                pads[p] = billy::map_gc_pad(bound[p], pad, keys, settings.stick_deadzone, settings.trigger_threshold, trigger_clicks[p]);
                pads[p].connected = p == 0 || pad.connected || bound[p].has_keys || scripted[p];
                any = any || pads[p].buttons;
                analog = analog || stick_moved(pads[p].stick_x, pads[p].stick_y, billy::kGcStickFull) || stick_moved(pads[p].c_x, pads[p].c_y, billy::kGcCStickFull) ||
                         trigger_moved(pads[p].l) || trigger_moved(pads[p].r);
            }
#if defined(QILIN_ANDROID)
            any = any || billy::android_touch::manual_held();  // (added to the first port at PADRead)
#endif
            // The reset button, held while its input is; the game's own reset (ResetAgent) does the rest.
            bool reset = billy::reset_held(bound_reset, states, billy::kPlayers, keys);
            for (unsigned p = 0; p < billy::kPlayers; ++p) {
                if (billy::deterministic() && scripted[p]) continue;  // (played on the game's thread: set_pad_source above)
                if (billy::update_script_marks(
                        scripts[p], now, [](uint32_t a) { return a >= 0x80000000u && a < 0x817FFFFCu ? rt::peek32(a) : 0u; },
                        [](uint32_t a, uint32_t v) {
                            if (a >= 0x80000000u && a < 0x817FFFFCu) rt::poke32(a, v);
                        }))
                    rt::log("input script %u: a mark came or a poke was written at %.2f s", p + 1, now);
                reset = reset || billy::script_reset(scripts[p], now);
            }
            const bool mute_held = billy::reset_held(bound_mute, states, billy::kPlayers, keys);
            if (mute_held && !mute_was_held && !let_go.waiting()) {
                settings.muted = !settings.muted;
                if (menu) menu->notify(settings.muted ? "Sound off" : "Sound on", 2000);
                billy::save_settings_later(data, settings);
            }
            mute_was_held = mute_held;
            any = any || reset || mute_held;
            // After the menu: nothing reaches the game until everything is let go (the press that closed it).
            // Only for so long (LetGo): a stick that rests off centre, or a key that hangs, would otherwise keep
            // every control from the game until the menu reopened. The reset button alone is never taken so.
            if (let_go.waiting()) {
                (void)let_go.look(any || analog, SDL_GetTicks());
                if (!let_go.waiting() && (any || analog)) rt::log("controls: one is still held after the menu: the game reads it as it is");
                reset_hangs = reset;
            }
            reset_hangs = reset_hangs && reset;
            if (let_go.waiting() || reset_hangs) reset = false;
            if (!billy::deterministic() && billy::g_reset_button.exchange(reset, std::memory_order_relaxed) != reset)
                rt::log("the reset button %s", reset ? "pressed" : "let go");
            billy::ScriptWorld world;  // (a script's Walk and Goto)
            if (std::any_of(scripted, scripted + billy::kPlayers, [](bool s) { return s; })) {
                world.camera = billy::mtxtag::camera_heading(world.heading[0], world.heading[1]);
                world.player = billy::mtxtag::player_position(world.at[0], world.at[1]);
            }
            for (unsigned p = 0; p < billy::kPlayers; ++p) {
                if (let_go.waiting()) pads[p] = billy::GcPad{pads[p].connected, 0, 0, 0, 0, 0, 0, 0};
                if (!billy::deterministic() || !scripted[p]) billy::apply_input_script(scripts[p], now, pads[p], &world);
                if (p == 0) billy::latency::sample(pads[p], now);  // BILLY_LATENCY: the probe's press
                billy::set_gc_pad(int(p), pads[p]);
                if (display) display->rumble_pad(int(p), settings.players[p].rumble && billy::gc_rumble_wanted(int(p)));
            }
#if defined(QILIN_ANDROID)
            // Played by touch, without a controller: the phone's own motor ([controls] phone_rumble).
            if (display)
                qilin::host::rumble_phone(settings.phone_rumble && !let_go.waiting() && billy::android_touch::enabled() && !display->pad_connected(0) && settings.players[0].rumble && billy::gc_rumble_wanted(0),
                                          settings.rumble_strength);
#endif
        };
        sample_input();
        // The input again just before the next retrace, after which the game's pass reads the
        // pads (PADRead): what it reads is then at most about this old, rather than as old as
        // the main loop's last pass (BILLY_INPUT_LEAD_US, 0: not). Waits below end there.
        const uint64_t input_due = input_lead_ns && renderer ? [&]() -> uint64_t {
            const uint64_t r = billy::next_retrace_ns();
            return r > input_lead_ns ? r - input_lead_ns : 0;
        }() : 0;
        const auto sample_late = [&] {
            if (display && !display->poll()) window_closed = true;
            sample_input();
        };
        if (!renderer) {  // headless: nothing shows the frames, so they're only waited for, not converted
            if (audio) report_timing(nullptr, nullptr, audio.get());  // (BILLY_AUDIO: the sound queue's numbers)
            uint32_t xfb, w, h;
            billy::take_xfb(&sequence, 10, xfb, w, h);
            continue;
        }
        // BILLY_SPECIALIZE_FROM=<seconds of game time>: the ubershader until
        // then (for comparing the two on the same scene).
        static const double specialize_from = [] {
            return rt::env_finite_real("BILLY_SPECIALIZE_FROM").value_or(-1.0);
        }();
        if (specialize_from >= 0) renderer->set_specialization(billy::frame_count() / 60.0 >= specialize_from);
        // The frame rate (enhance.hpp): the game's own, or pictures between its frames at the
        // display's rate (or as fast as they draw, without vsync). The display's refresh as last
        // looked at (below), or the stand-in.
        // A frame rate of the player's own (custom) is the rate presents are made at instead.
        const double display_hz = present_hz_override > 0 ? present_hz_override : billy::g_display_hz.load(std::memory_order_relaxed);
        // While the phone saves its battery or is hot, no pictures between the game's beyond 60 a second: each of its own as it comes.
        const bool saving = billy::g_saves_power.load(std::memory_order_relaxed);
        const billy::FrameRate requested_rate = saving && settings.frame_rate != billy::FrameRate::sixty && (settings.frame_rate != billy::FrameRate::custom || settings.frame_rate_hz > 60)
                                           ? billy::FrameRate::original : settings.frame_rate;
        const bool adaptive = display->sdl_window() && requested_rate != billy::FrameRate::unlimited &&
                              requested_rate != billy::FrameRate::original && billy::enhance::frame_rate_supported();
        double full_picture_hz = requested_rate == billy::FrameRate::custom ? double(settings.frame_rate_hz) : display_hz;
        if (requested_rate == billy::FrameRate::sixty) full_picture_hz = 0.0;
        if (display->picture().vsync && display_hz > 0) full_picture_hz = std::min(full_picture_hz, display_hz);
        requested_picture_hz = adaptive && full_picture_hz > billy::interp::game_hz() * 1.01 ? full_picture_hz : 0.0;
        const auto request = std::pair{requested_rate, requested_picture_hz};
        static auto previous_request = request;
        if (previous_request != request) {
            previous_request = request;
            between_load.reset();
            next_present_ns = 0;
            seen_at.forget();
        }
        const unsigned adaptive_share = requested_picture_hz > 0 && !between_load.off() ? between_load.share() : 1;
        static unsigned previous_share = 1;
        if (std::exchange(previous_share, adaptive_share) != adaptive_share) {
            next_present_ns = 0;
            seen_at.forget();
        }
        const bool reduced = adaptive_share > 1;
        const billy::FrameRate rate_now = requested_picture_hz > 0 && between_load.off() ? billy::FrameRate::original : requested_rate;
        const bool custom_rate = rate_now == billy::FrameRate::custom;
        const double chosen_hz = custom_rate ? double(settings.frame_rate_hz) : display_hz;
        const double present_hz = reduced ? requested_picture_hz / adaptive_share : chosen_hz;
        // The rate pictures are really presented at, which their phases step by: a number of the
        // player's own above the display's, with vsync, is presented once a refresh (below). Told
        // the number itself, the phases stepped by its fractions of a tick at the display's rate
        // (240 on a 144 Hz display: quarter ticks, a step held for one refresh and two by turns).
        const bool vsync_now = display && display->sdl_window() && display->picture().vsync;
        const double paced_hz = custom_rate && vsync_now && display_hz > 0 && present_hz > display_hz + 0.5 ? display_hz : present_hz;
        if (billy::enhance::frame_rate_supported()) billy::enhance::set_frame_rate(reduced ? billy::FrameRate::custom : rate_now, paced_hz);
        billy::interp::set_delay(settings.interpolation_delay / 100.0);
        // (At the display's rate on a display no faster than the game there is nothing to put
        // between: the frames as they come, with no tick of latency added.)
        // (Above the game's own rate by more than 1%: a PAL game's 50 on a 60 Hz display has pictures
        // between its frames too, rather than every fifth frame shown twice.)
        const bool between = billy::interp::between_frames() &&
                             (billy::interp::unlimited() || billy::interp::custom() || present_hz > billy::interp::game_hz() * 1.01);
        if (between != was_between) {
            // (The frames held before are no history for the pictures to come, nor are their times.)
            renderer->discard_held();
            arrived_ns = next_present_ns = 0, seen_at.forget();
            billy::interp::restart_cadence();
            vi_pending = false;
            rt::log(between ? "frame rate: pictures between the game's frames (%s)" : "frame rate: the game's own%s",
                    !between ? "" : billy::interp::unlimited() ? "unlimited, no vsync" : billy::interp::custom() ? "a number of the player's own" : "the display's refresh rate");
            was_between = between;
            g_between_shown = between;
        }
        {
            // AMD FSR 3 (renderer.hpp): at the game's own frame rate and a render resolution high
            // enough for its mode (settings.hpp's fsr3_in_effect), in MSAA's place; frame generation
            // with a display of twice the game's rate or more.
            const billy::Fsr3 fsr3 = between ? billy::Fsr3::off : billy::fsr3_in_effect(settings, renderer->scale());
            renderer->set_fsr3(billy::fsr3_ratio(fsr3), settings.fsr3_frame_generation && !saving && present_hz > 90.0, float(settings.sharpness) / 100.0f);
            renderer->set_msaa(fsr3 != billy::Fsr3::off ? 1 : settings.msaa);  // (applied between two frames, when changed)
        }
        if (billy::interp::unlimited() && display->picture().vsync) {  // unlimited presents without waiting for the retrace
            qilin::host::Picture p = display->picture();
            p.vsync = false;
            display->set_picture(p);
            was_unlimited = true;
        } else if (!billy::interp::unlimited() && was_unlimited) {  // and back to the settings' own
            display->set_picture(billy::picture_of(settings));
            was_unlimited = false;
        }
        bool frame_came = false;
        billy::gx::set_copy_kept(!between);  // (the game's own rate: the picture shown is always the real copy's)
        // Draw what the guest recorded, then show what VI shows.
        for (int i = 0; i < 2; ++i)  // what's queued (two at most), then on to showing
            if (auto f = waiting_frame ? std::move(waiting_frame) : billy::gx::next_frame_us(between ? 0 : i == 0 ? [&]() -> uint64_t {
                    // Up to 4 ms, ending at the input's time before the retrace if that comes first;
                    // at a retrace waiting for a foretold copy's real one, until that wait ends.
                    const uint64_t now = clock_ns();
                    if (vi_pending) return confirm_by > now ? (confirm_by - now) / 1000 : 0;
                    return input_due > now && input_due - now < 4'000'000 ? (input_due - now) / 1000 : 4000;
                }() : 0, vi_ahead)) {
                if (f->textures_age != billy::gx::textures_age()) {  // (recorded before the device was lost, with its textures)
                    billy::gx::frame_dropped(*f);  // (else the game waits at each read of its copies, ever after)
                    billy::gx::recycle_frame(std::move(f));
                    waiting_since = 0;
                    continue;
                }
                if (!f->confirming) ++taken;  // (BILLY_LATENCY numbers the passes' frames)
                // When it came: taken now, or while the last pass waited to present. Before it is
                // drawn (the time drawing takes, a pipeline's compile, moved every picture until the
                // next frame), and held to the game's cadence (interp.hpp's frame_arrived). Every
                // frame's, so the game's rate is known before pictures between frames start.
                const uint64_t came = f->confirming ? 0 : billy::interp::frame_arrived(waiting_since ? waiting_since : clock_ns());
                waiting_since = 0;
                main_doing("drawing a frame of the game (the GPU, or compiling a pipeline new to this run)");
                billy::enhance::frame_taken(f->serial);  // (its shape: 4:3, or wide with a scene in it)
                for (const auto& c : f->copies)
                    if (c.to_xfb) xfb_frame[c.dest & 0x1FFFFFFFu] = taken, newest_xfb = c.dest, newest_foretold = f->foretold;
                if (between) {  // drawn as ever, and kept: the pictures until the next one are blended towards it
                    billy::gx::Frame* kept = f.get();
                    renderer->render_held(std::move(f));
                    billy::latency::frame_drawn(taken);
                    if (came) arrived_ns = came, frame_came = true;
                    if (kept->captured) rt::log("BILLY_DFF: no picture of the captured frame while pictures between frames are on (frame_rate)");
                    continue;
                }
                renderer->render(*f);
                billy::latency::frame_drawn(taken);
                if (billy::latency::hashing_frames() && display && !display->sdl_window())  // BILLY_PICTURE_HASHES: each frame's own picture
                    for (const auto& c : f->copies)
                        if (const qilin::host::Image* x = c.to_xfb && &c == &f->copies.back() ? renderer->xfb(c.dest) : nullptr) {
                            renderer->set_shown(x);
                            display->present_image(x->image, x->view, x->width, x->height, billy::enhance::shown_aspect(), x->height / renderer_scale);
                            billy::latency::hash_picture(display->read_back(), billy::frame_count() / 60.0,
                                                        f->foretold ? "foretold" : f->confirming ? "real" : "frame");
                        }
                if (f->captured && display) {  // BILLY_DFF: our picture of the captured frame, beside it
                    for (const auto& c : f->copies)
                        if (const qilin::host::Image* x = c.to_xfb ? renderer->xfb(c.dest) : nullptr) {
                            renderer->set_shown(x);
                            display->present_image(x->image, x->view, x->width, x->height, billy::enhance::shown_aspect(), x->height / renderer_scale);
                            const std::vector<uint8_t> px = display->read_back();
                            std::string name = qilin::utf8_path(rt::environment_path("BILLY_DFF"));
                            name = name.substr(0, name.rfind('@')) + ".ppm";
                            if (rt::write_ppm(qilin::native_path(name), px, dump_w, dump_h, dump_w, dump_h))
                                rt::log("BILLY_DFF: our picture of the frame: %s", name.c_str());
                            else
                                rt::log("BILLY_DFF: can't write %s", name.c_str());
                        }
                }
                renderer->keep_for_motion(std::move(f));  // (FSR 3 pairs the next frame's matrices with its; else recycled)
            }
            else break;
        // Until the game's first picture, the window isn't left empty: the menu's "Starting..."
        // with its seconds, over black, four times a second. (The game's start-up can take a
        // minute or more before it draws anything, and a black window looked like a hang.)
        if (menu && menu->ok() && g_pictures_shown.load(std::memory_order_relaxed) == 0) {
            static uint64_t next_starting_ms = 0;
            if (const uint64_t now_ms = SDL_GetTicks(); now_ms >= next_starting_ms) {
                next_starting_ms = now_ms + 250;
                display->present_again();
            }
        }
        // Every second: the retrace rate follows the display (it may have moved, or changed mode).
        if (display) {
            static auto next_match = std::chrono::steady_clock::time_point{};
            if (const auto t = std::chrono::steady_clock::now(); t >= next_match) {
                next_match = t + std::chrono::seconds(1);
#if defined(QILIN_ANDROID) || defined(QILIN_IOS)
                static unsigned looks = 0;
                if (looks++ % 5 == 0) billy::g_saves_power.store(qilin::host::saves_power(), std::memory_order_relaxed);
#endif
#if defined(QILIN_ANDROID)
                // (Twice the game's with FSR 3's frames between: made on a screen fast enough only.)
                const bool generated = settings.fsr3_frame_generation && !saving && billy::fsr3_in_effect(settings, renderer->scale()) != billy::Fsr3::off;
                wish_refresh(rate_now != billy::FrameRate::original,
                             rate_now == billy::FrameRate::sixty ? 60.0 : rate_now == billy::FrameRate::custom ? double(settings.frame_rate_hz) : 0.0, (generated ? 2 : 1) * 60);
#endif
                match_retrace_to_display(*display);
                // And the render resolution follows the settings and, on auto, the window (looked at
                // once a second, so a window being dragged to a new size settles first).
                if (!scale_override) {
                    int ww = 0, wh = 0;
                    if (auto* w = static_cast<SDL_Window*>(display->sdl_window())) SDL_GetWindowSizeInPixels(w, &ww, &wh);
                    const unsigned want = wh > 0 || settings.scale ? billy::render_scale(settings, wh, ww, aspect) : renderer->requested_scale();
                    // (Against the scale asked for: one the GPU can't make is lowered, and isn't asked for again every second.)
                    if (want != renderer->requested_scale()) {
                        rt::log("render resolution: %ux (was %ux)", want, renderer->scale());
                        renderer->request_scale(want);
                        renderer_scale = want;
                        if (menu) menu->set_running_scale(want);
                    }
                }
            }
        }
        // A render resolution the graphics memory has no room for: the game goes on at the one it had.
        if (const unsigned refused = renderer ? renderer->take_short() : 0u) {
            const unsigned kept = renderer->scale();
            rt::log("render resolution: not enough graphics memory for %ux: the game is drawn at %ux", refused, kept);
            renderer_scale = kept;
            if (menu) {
                menu->set_running_scale(kept);
                menu->notify("Not enough graphics memory for " + std::to_string(refused) + "x the console's resolution: the game is drawn at " +
                             std::to_string(kept) + "x. A lower render resolution, or less multisampling, needs less.");
            }
        }
        // Every second: where a frame's time goes, for the F3 readout; every
        // 5 s, the log has it with how evenly frames reached the screen.
        if (display) report_timing(display.get(), menu.get(), audio.get(), renderer.get());
        uint32_t xfb, w, h;
        bool vi_new = billy::take_xfb(&sequence, 0, xfb, w, h);
        if (vi_new) vi_xfb = xfb, vi_h = h;
        if (!between) {
            // The game's own rate with the early frame end: a retrace whose newest frame's copy
            // was foretold waits (3 ms at most) for the real copy, whose picture is the one shown;
            // without it in time, VI's picture (what the console would show). Billy Hatcher never
            // ends a frame early (recorder.hpp's request_frame_end), so no copy is foretold and each
            // retrace is shown at once; a line in the log would mean something now does.
            if (vi_new) vi_pending = true, pending_xfb = xfb, pending_w = w, pending_h = h, confirm_by = clock_ns() + 3'000'000;
            if (vi_pending && newest_foretold && clock_ns() < confirm_by) continue;
            if (vi_pending) {
                static uint64_t late = 0;
                if (newest_foretold && ++late <= 5)
                    rt::log("early frame end: a retrace without the real copy of a foretold frame in time (%llu so far)",
                            static_cast<unsigned long long>(late));
                vi_new = true, xfb = pending_xfb, w = pending_w, h = pending_h, vi_pending = false;
            }
        }
        // Pictures between frames: one a pass, each at the phase of the moment it will be seen,
        // from the frame before (just above 0) to the newest (1, a tick after it came). Not while
        // VI shows black or before a frame is held: then, and with the game's own rate, the path
        // below, which shows each frame as VI shows it and nothing else.
        const billy::gx::Frame* newest = between ? renderer->held() : nullptr;
        bool presented_now = false;  // (a picture presented this pass: BILLY_DUMP)
        if (newest) renderer->take_real_copy();  // (a wrong foretold copy's real one, once it has come)
        // A frame buffer the CPU wrote (the crash screen), copies having stopped: VI's, from memory.
        const bool cpu_xfb = vi_xfb && renderer->cpu_wrote_xfb(vi_xfb);
        main_doing("showing the picture (presenting to the display)");
        if (newest && vi_xfb && !cpu_xfb) {
            const bool vsynced = display->sdl_window() && display->picture().vsync;
            const qilin::host::SeenAt seen_before = seen_at;  // (a pass that shows nothing takes no vblank)
            uint64_t now = clock_ns(), seen = now;
            // A rate of the player's own below the display's is paced by the clock below, vsync or not.
            const bool clocked = billy::interp::custom() && (display_hz <= 0 || present_hz < display_hz - 0.5);
            if (billy::interp::unlimited()) {
                // as fast as they draw
            } else if (vsynced && !clocked) {
                // The present itself waits for the display; the picture is seen at the next vblank.
                uint64_t vblank = 0, period = 0;
                if (display->picture().variable_refresh && display_hz > 0) seen = seen_at.at_once(now, uint64_t(1e9 / display_hz));  // (the display follows the pictures)
                else if (billy::display_vblank(vblank, period)) seen = seen_at(qilin::host::next_vblank(now, vblank, period), period);
            } else {
                // No vsync, or no window, or a rate of the player's own: a clock at the display's rate
                // (59.94 if that isn't known) or the player's.
                const uint64_t period = static_cast<uint64_t>(1e9 / (present_hz > 0 ? present_hz : 59.94));
                if (next_present_ns == 0 || now > next_present_ns + 4 * period) next_present_ns = now;  // the start, or after a stall
                // Until the present: a frame that comes meanwhile is drawn at once (the pass again,
                // the present still at its time), and the input is looked at before the retrace.
                if (input_due > now && input_due < next_present_ns) {
                    if ((waiting_frame = billy::gx::next_frame_us((input_due - now) / 1000))) {
                        waiting_since = clock_ns();
                        continue;
                    }
                    sample_late();
                    now = clock_ns();
                }
                if (now + kPresentSlackNs < next_present_ns &&
                    (waiting_frame = billy::gx::next_frame_us((next_present_ns - kPresentSlackNs - now) / 1000))) {
                    waiting_since = clock_ns();
                    continue;
                }
                if ((waiting_frame = present_wait_until(next_present_ns))) {
                    waiting_since = clock_ns();
                    continue;
                }
                seen = next_present_ns;
                next_present_ns += period;
                uint64_t vblank = 0, refresh = 0;  // (with vsync, a clocked present is seen at the vblank after it)
                if (vsynced && billy::display_vblank(vblank, refresh)) seen = qilin::host::next_vblank(seen, vblank, refresh);
            }
            const double phase = billy::interp::phase(arrived_ns, seen);
            const qilin::host::Image* x = phase != 1.0 ? renderer->render_between(float(phase)) : nullptr;
            if (!x) {  // the newest frame itself (its phase has come, or it can't be blended): its own picture
                uint32_t at = vi_xfb;
                for (const auto& c : newest->copies)
                    if (c.to_xfb) at = c.dest;
                x = renderer->xfb(at);
                if (!x) x = renderer->xfb(vi_xfb);
                shown_phase = 1.0;
            } else {
                shown_phase = phase;
            }
            if (!x) {  // (no picture of it yet)
                seen_at = seen_before;
                continue;
            }
            renderer->set_shown(x);  // (kept for the menu and a capture: renderer.hpp)
            if (!display->present_image(x->image, x->view, x->width, x->height, billy::enhance::shown_aspect(),
                                        vi_h ? vi_h : x->height / renderer->scale())) {
                seen_at = seen_before;
                continue;
            }
            billy::latency::presented(taken);  // (blended or whole, the newest frame is in it)
            if ((billy::latency::checking() || billy::latency::hashing()) && !display->sdl_window()) {
                const std::vector<uint8_t> px = display->read_back();
                if (billy::latency::checking()) billy::latency::check_picture(px, dump_w, dump_h);
                if (billy::latency::hashing()) billy::latency::hash_picture(px, billy::frame_count() / 60.0, "shown");
            }
            picture_presented(), presented_now = true;
            if (frame_came) steer_to_vblank();
            if (menu) menu->frame_shown();  // (F9: a capture takes it)
        } else {
            if (!vi_new) {
                if (between) std::this_thread::sleep_for(std::chrono::milliseconds(1));  // (frames aren't waited for above)
                continue;
            }
            shown_phase = 1.0;
            // The newest frame's picture: its copy to the frame buffer, made just after this
            // retrace, which VI would show at the next one: a tick sooner, the frame itself drawn
            // already (the early frame end, recorder.hpp). With that off, VI's own.
            const bool cpu_wrote = xfb && renderer->cpu_wrote_xfb(xfb);
            if (xfb && newest_xfb && !newest_foretold && billy::gx::early_frame_end() && !cpu_wrote) xfb = newest_xfb;
            if (const qilin::host::Image* x = xfb && !cpu_wrote ? renderer->xfb(xfb) : nullptr) {
                // FSR 3's frame generation: the frame made between the last one and this, a refresh before it.
                if (const qilin::host::Image* m = renderer->take_made(xfb)) {
                    renderer->set_shown(m);
                    if (display->present_image(m->image, m->view, m->width, m->height, billy::enhance::shown_aspect(), h))
                        picture_presented(), presented_now = true;
                }
                renderer->set_shown(x);
                if (!display->present_image(x->image, x->view, x->width, x->height, billy::enhance::shown_aspect(), h)) continue;
                if (const auto it = xfb_frame.find(xfb & 0x1FFFFFFFu); it != xfb_frame.end()) billy::latency::presented(it->second);
                if ((billy::latency::checking() || billy::latency::hashing()) && !display->sdl_window()) {
                    const std::vector<uint8_t> px = display->read_back();
                    if (billy::latency::checking()) billy::latency::check_picture(px, dump_w, dump_h);
                    if (billy::latency::hashing()) billy::latency::hash_picture(px, billy::frame_count() / 60.0, "shown");
                }
                picture_presented(), presented_now = true;
                steer_to_vblank();
                if (menu) menu->frame_shown();  // (F9: a capture takes it)
            } else {
                // (Just after a lost device: this frame buffer's picture isn't drawn again yet, and
                // memory has none of it.)
                if (!losses.empty() && !cpu_wrote && billy::frame_count() - drawing_again_at < 60) continue;
                uint64_t s2 = sequence - 1;
                if (billy::take_frame(&s2, 0, rgba, w, h)) {
                    renderer->set_shown(nullptr);
                    // What the CPU drew into the frame buffer (the game's own error and crash screens):
                    // flat, the console's 4:3. At the last frame's shape it was stretched across a wide one.
                    if (!display->present(w, h, rgba.data(), 4.0f / 3.0f, h)) continue;
                    picture_presented(), presented_now = true;
                    if (menu) menu->frame_shown();
                }
            }
        }
        // Counted from BILLY_DUMP_FROM, and only passes that presented a picture: the dumps land at the
        // same point of the game however many pictures came before (pictures between frames on or
        // off, a slower start), and a pass that showed nothing new isn't dumped as a picture of its own.
        // The first is the one at the window's start (counted after, it came `every` pictures late:
        // a second late with BILLY_DUMP_EVERY's 60, where frame_dump.py looks for it at the start).
        if (!dump.empty() && presented_now && dump_window < dump_windows.size() && billy::frame_count() >= dump_windows[dump_window].from &&
            window_shown++ % dump_windows[dump_window].every == 0) {
            ++dumped;
            const auto write = [&](const char* name, const std::vector<uint8_t>& px, double phase) {
                const auto path = dump / name;
                if (!rt::write_ppm(path, px, dump_w, dump_h, dump_w, dump_h))
                    rt::fatal(nullptr, "cannot write capture frame %s", qilin::utf8_path(path).c_str());
                char line[80];
                std::snprintf(line, sizeof line, ",%.3f,%.3f,%zu", billy::frame_count() / 60.0, phase, dump_window);
                dump_index << name << ',' << sequence << line << '\n';
                dump_index.flush();
                if (!dump_index) rt::fatal(nullptr, "capture frame index write failed");
                rt::log("dumped %s at %.1f s of game time (phase %.3f)", name, billy::frame_count() / 60.0, phase);
            };
            char name[80];
            std::snprintf(name, sizeof name, "frame%05llu.ppm", static_cast<unsigned long long>(dumped));
            write(name, display->read_back(), shown_phase);
            // BILLY_DUMP_BURST=n, with pictures between frames: the same two frames at phases 1/n to
            // n/n as well (whatever the clock says), for comparing a picture between with its
            // neighbours: frame00012_1of4.ppm ... The last is the newest frame itself.
            if (const billy::gx::Frame* held = between && dump_burst > 1 && vi_xfb ? renderer->held() : nullptr) {
                for (uint32_t k = 1; k <= dump_burst; ++k) {
                    const double phase = double(k) / double(dump_burst);
                    const qilin::host::Image* x = k < dump_burst ? renderer->render_between(float(phase)) : nullptr;
                    const bool blended = x != nullptr;
                    if (!x) {
                        uint32_t at = vi_xfb;
                        for (const auto& c : held->copies)
                            if (c.to_xfb) at = c.dest;
                        x = renderer->xfb(at);
                    }
                    if (!x) break;
                    renderer->set_shown(x);
                    display->present_image(x->image, x->view, x->width, x->height, billy::enhance::shown_aspect(),
                                           vi_h ? vi_h : x->height / renderer->scale());
                    std::snprintf(name, sizeof name, "frame%05llu_%uof%u%s.ppm", static_cast<unsigned long long>(dumped), k,
                                  dump_burst, blended || k == dump_burst ? "" : "_unblended");
                    write(name, display->read_back(), phase);
                }
            }
            if (dump_windows[dump_window].count && ++window_dumped >= dump_windows[dump_window].count) {
                ++dump_window, window_shown = window_dumped = 0;
                if (dump_window == dump_windows.size() && leave_after_windows) leave_once_scripted = true;
            }
        }
        // (A scripted menu still to come or showing: its pictures are asked for too, so the run waits for it.)
        if (leave_once_scripted && (!menu || !menu->scripted() || menu->script_finished()))
            leave("BILLY_DUMP_COUNT: the pictures asked for are dumped");
    } catch (const qilin::host::DeviceLost& lost) {
        draw_again(lost.call);
    }
}

#if defined(QILIN_IOS)
namespace {

// The iPadOS build finds the disc image or extracted folder in Documents, where the Mac
// app's "Play on iPad" copies it and the Files app shows it (On My iPad,
// Billy Hatcher). The game reads it as it plays, so it stays there. None, or
// more than one: a message saying what to do, and "Check again". Empty in
// the self test.
std::string disc_in_documents() {
    namespace fs = std::filesystem;
    const fs::path folder = qilin::host::ios::documents();
    for (;;) {
        std::vector<fs::path> found;
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = it->path().filename().string();
            std::string ext = it->path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
            // (Not "._" files: the Mac's resource forks, made by some copies.) An entry that can't be
            // looked at (a broken link) has an error of its own: in the listing's, it ended the
            // listing, and a disc image after it was never found.
            std::error_code entry_ec;
            if (name.empty() || name[0] == '.') continue;
            const bool image = it->is_regular_file(entry_ec) &&
                               (ext == ".iso" || ext == ".gcm" || ext == ".ciso" || ext == ".gcz" || ext == ".wia" || ext == ".rvz");
            bool extracted = false;
            if (it->is_directory(entry_ec)) {
                if (const auto boot = qilin::disc::extracted_boot_path(it->path()))
                    extracted = fs::is_regular_file(*boot, entry_ec);
            }
            if (image || extracted) found.push_back(it->path());
        }
        std::sort(found.begin(), found.end());
        if (found.size() == 1) return found[0].string();
        std::string text;
        if (found.empty()) {
            text = "No disc here yet. Put your Billy Hatcher disc image or extracted folder (sys and files) in this app's folder. "
                   "The Mac app's \"Play on iPad\" copies it there; or use the Files app "
                   "(On My iPad, Billy Hatcher). Then press Check again.";
        } else {
            text = "There's more than one disc in this app's folder:";
            for (const auto& f : found) text += " " + f.filename().string() + ",";
            text.back() = '.';
            text += " Leave only one there (the Files app: On My iPad, Billy Hatcher), then press Check again.";
        }
        if (qilin::host::ios::self_test()) {
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: no disc: %s\n", text.c_str());
            return {};
        }
        if (!qilin::host::ios::ask(found.empty() ? "No disc" : "More than one disc", text.c_str(), "Check again", "Quit")) {
            qilin::rt::flush_log();
            std::fflush(nullptr);
            std::_Exit(0);
        }
    }
}

std::string g_program, g_disc;
char* g_args[3];

}  // namespace

int main(int argc, char** argv) {
    g_ios_log = qilin::host::ios::start();
    qilin::rt::on_fatal(qilin::host::ios::show_fatal);  // nobody sees the log: the message is shown too
    g_disc = disc_in_documents();
    if (qilin::host::ios::self_test()) {
        // What the game needs of the system before its window: the guest's
        // 4 GB of address space (rt::init's), MEM1 backed in it.
        qilin::rt::GuestMemory memory;
        if (memory.reserve() && memory.commit(0x80000000u, 24u << 20))
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: guest memory: 4 GB reserved, MEM1 backed\n");
        else
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: guest memory: can't reserve 4 GB of address space\n");
        qilin::host::ios::self_test_display();
    }
    g_program = argc > 0 && argv[0] ? argv[0] : "billyhatcher";
    g_args[0] = g_program.data(), g_args[1] = g_disc.data(), g_args[2] = nullptr;
    // The window, drawing and presenting on a stack as large as Windows gives
    // the desktop game's main thread (iOS gives it 1 MB). The guest's own
    // threads have 16 MB stacks of their own (threads.cpp).
    return qilin::host::ios::run_on_big_stack([](void*) {
        try {
            return run(2, g_args);
        } catch (const std::exception& e) {  // nothing may be thrown past the stack's switch
            qilin::rt::fatal(nullptr, "%s", e.what());
        } catch (...) {
            qilin::rt::fatal(nullptr, "an exception nobody caught");
        }
    }, nullptr, 16u << 20);
}
#endif

#if defined(QILIN_ANDROID)
int main(int argc, char** argv) {  // (SDL_main: SDL's Java side gives it the disc, GameActivity.getArguments)
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");  // the main loop parks the game and its sound in the background
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1");        // the settings menu tapped and dragged as ImGui's mouse
    qilin::rt::on_fatal([](const char* message) {         // nobody sees the log: the message is shown too
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Billy Hatcher", message, nullptr);
    });
    // SDL's thread, which Java made, has a small stack: the window, drawing and presenting on a
    // thread of 16 MB, as Windows gives the desktop game's main thread (and threads.cpp the guest's).
    struct Start {
        int argc;
        char** argv;
        int result = 1;
    } start{argc, argv};
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) qilin::rt::fatal(nullptr, "can't initialise the game's thread attributes");
    const int sized = pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t thread;
    const int created = sized == 0 ? pthread_create(&thread, &attr, [](void* arg) -> void* {
        auto& s = *static_cast<Start*>(arg);
        try {
            // SDL's video started here: its video, events and every Vulkan window call stay on this thread.
            if (!SDL_Init(SDL_INIT_VIDEO)) qilin::rt::fatal(nullptr, "SDL can't start: %s", SDL_GetError());
            s.result = run(s.argc, s.argv);
        } catch (const std::exception& e) {
            qilin::rt::fatal(nullptr, "%s", e.what());
        } catch (...) {
            qilin::rt::fatal(nullptr, "an exception nobody caught");
        }
        return nullptr;
    }, &start) : sized;
    pthread_attr_destroy(&attr);
    if (created != 0) qilin::rt::fatal(nullptr, "can't start the game's thread (error %d)", created);
    if (pthread_join(thread, nullptr) != 0) qilin::rt::fatal(nullptr, "can't wait for the game's thread");
    return start.result;
}
#endif
