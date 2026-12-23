// The response-time probe (latency.hpp).
#include "latency.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"
#include "qilin/rt/system.hpp"

namespace billy::latency {
namespace rt = qilin::rt;

namespace {
// Pseudo-buttons of the probe's own: the main stick held down or up (menus that go by the stick).
constexpr uint16_t kStickDown = 0x8000, kStickUp = 0x4000, kStick = kStickDown | kStickUp;
void apply(GcPad& pad, uint16_t held) {
    if (held & kStickDown) pad.stick_y = -100;
    if (held & kStickUp) pad.stick_y = 100;
    pad.buttons |= held & ~kStick;
}
struct Config {
    bool on = false;
    double start = 0;
    uint16_t fixed = 0;  // a button named, or 0: Down and Up in turn
    unsigned ahead = 2;  // frames after the one being read's: the first that can show it
};
const Config& config() {
    static const Config c = [] {
        Config cfg;
        const char* option = std::getenv("BILLY_LATENCY");
        if (!option) return cfg;
        const std::string_view text(option);
        const size_t colon = text.find(':');
        const auto start_text = text.substr(0, colon);
        if (!start_text.empty()) {
            const auto start = rt::parse_finite_real(start_text);
            if (!start || *start < 0) {
                rt::log("BILLY_LATENCY: expected nonnegative seconds");
                return cfg;
            }
            cfg.start = *start;
        }
        if (colon != text.npos) {
            constexpr struct {
                std::string_view name;
                uint16_t bit;
            } buttons[] = {
                {"Stick", kStick}, {"A", kGcA}, {"B", kGcB}, {"Start", kGcStart},
                {"Left", kGcLeft}, {"Right", kGcRight}, {"Up", kGcUp}, {"Down", kGcDown},
            };
            const auto name = text.substr(colon + 1);
            for (const auto& button : buttons)
                if (button.name == name) cfg.fixed = button.bit;
            if (!cfg.fixed) {
                rt::log("BILLY_LATENCY: unknown button name");
                return cfg;
            }
        }
        cfg.on = true;
        cfg.ahead = rt::env_integer<unsigned>("BILLY_LATENCY_AHEAD").value_or(cfg.ahead);
        return cfg;
    }();
    return c;
}

// One press, followed (times in host ns; 0 not yet).
struct Press {
    uint16_t bit = 0;
    uint64_t at = 0, sampled = 0, read = 0, handed = 0, drawn = 0, presented = 0;
    uint64_t frame = 0;  // the first frame that can show it
};
std::mutex g_lock;
Press g_press;              // the one in flight
uint64_t g_next = 0, g_release = 0, g_last_look = 0;
unsigned g_count = 0;
bool g_down_next = true;
std::atomic<uint16_t> g_held{0};
std::atomic<uint64_t> g_handed{0}, g_pictures{0};
std::atomic<bool> g_following{false};
std::atomic<uint64_t> g_check_tail{0};  // (BILLY_LATENCY_CHECK: pictures looked at after a press's)
std::vector<Press> g_done;
std::mt19937_64 g_random{0x1A7E9C};

void finish_locked() {
    const Press& p = g_press;
    const auto ms = [](uint64_t a, uint64_t b) { return double(b - a) / 1e6; };
    rt::log("latency: press %u (%s): sampled +%.2f, read +%.2f, frame %llu handed +%.2f, drawn +%.2f, presented +%.2f: %.2f ms in all", g_count,
            p.bit == kGcDown ? "Down" : p.bit == kGcUp ? "Up" : "button", ms(p.at, p.sampled), ms(p.sampled, p.read),
            static_cast<unsigned long long>(p.frame), ms(p.read, p.handed), ms(p.handed, p.drawn), ms(p.drawn, p.presented), ms(p.at, p.presented));
    g_done.push_back(p);
    if (g_done.size() % 20 == 0) {
        // The median and the 95th percentile beside the average: one press held up by a load or
        // a hitch moved the average and the range alone, and hid what a press usually takes.
        const auto stat = [&](const char* what, auto get) {
            std::vector<double> v;
            v.reserve(g_done.size());
            double sum = 0;
            for (const Press& q : g_done) sum += v.emplace_back(get(q));
            std::sort(v.begin(), v.end());
            const auto at = [&](size_t per_cent) { return v[std::min(v.size() - 1, (v.size() * per_cent + 99) / 100 - 1)]; };
            rt::log("latency:   %-10s %6.2f ms on average, median %.2f, 95%% within %.2f (%.2f to %.2f)", what, sum / double(v.size()),
                    at(50), at(95), v.front(), v.back());
        };
        rt::log("latency: over %zu presses", g_done.size());
        stat("sampled", [&](const Press& q) { return ms(q.at, q.sampled); });
        stat("read", [&](const Press& q) { return ms(q.sampled, q.read); });
        stat("handed", [&](const Press& q) { return ms(q.read, q.handed); });
        stat("drawn", [&](const Press& q) { return ms(q.handed, q.drawn); });
        stat("presented", [&](const Press& q) { return ms(q.drawn, q.presented); });
        stat("in all", [&](const Press& q) { return ms(q.at, q.presented); });
    }
    g_press = {};
    g_following.store(false, std::memory_order_relaxed);
    g_check_tail.store(g_pictures.load(std::memory_order_relaxed) + 3, std::memory_order_relaxed);
}
}  // namespace

bool enabled() { return config().on; }
uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint64_t pictures() { return g_pictures.load(std::memory_order_relaxed); }

void sample(GcPad& pad, double game_seconds) {
    const Config& c = config();
    if (!c.on || game_seconds < c.start) return;
    const uint64_t now = now_ns();
    std::lock_guard l(g_lock);
    if (g_next == 0) g_next = now + 1'000'000'000;
    if (g_release && now >= g_release) g_release = 0, g_held.store(0, std::memory_order_relaxed);
    // A press the game never read, or never showed (a pause, a load, the menu open, the window
    // minimised so nothing is presented): given up after 3 s. Followed for ever, it stopped the
    // probe, no press after it.
    if (g_press.at && now - g_press.sampled > 3'000'000'000ull) {
        rt::log("latency: press %u not %s within 3 s: left out", g_count, g_press.read ? "shown" : "read by the game");
        g_press = {};
        g_following.store(false, std::memory_order_relaxed);
    }
    // After a gap in the looks (the main loop held up: a load, the menu), the next press is made
    // from now on: its time lay in the gap, when nothing was looked at, and counted the gap as latency.
    if (g_last_look && now - g_last_look > 100'000'000 && g_next < now) g_next = now;
    const uint64_t last_look = std::exchange(g_last_look, now);
    if (!g_press.at && !g_following.load(std::memory_order_relaxed) && now >= g_next) {
        // A moment the input changed, anywhere in the time since the last look: as a thumb's would.
        g_press = {};
        g_press.bit = c.fixed == kStick ? (g_down_next ? kStickDown : kStickUp)
                    : c.fixed           ? c.fixed
                    : g_down_next       ? uint16_t{kGcDown}
                                        : uint16_t{kGcUp};
        g_down_next = !g_down_next;
        // (Since the last look: a press due while the one before was still followed, a slow one
        // taking over a second to show, had its time back then, and counted the wait for the press
        // before it as this one's latency. It is then a moment since the last look, as any other.)
        g_press.at = g_next > last_look || now <= last_look
                         ? g_next
                         : last_look + std::uniform_int_distribution<uint64_t>(1, now - last_look)(g_random);
        g_press.sampled = now;
        ++g_count;
        g_held.store(g_press.bit, std::memory_order_relaxed);
        g_release = now + 200'000'000;
        g_next = g_press.at + 1'000'000'000 + std::uniform_int_distribution<uint64_t>(0, 50'000'000)(g_random);
        g_following.store(true, std::memory_order_relaxed);
    }
    apply(pad, g_held.load(std::memory_order_relaxed));
}

void pad_read(const GcPad& pad) {
    if (!g_following.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_lock);
    const bool seen = g_press.bit == kStickDown ? pad.stick_y < -50 : g_press.bit == kStickUp ? pad.stick_y > 50 : (pad.buttons & g_press.bit) != 0;
    if (g_press.read || !seen) return;
    g_press.read = now_ns();
    g_press.frame = g_handed.load(std::memory_order_relaxed) + config().ahead;
}

void frame_handed(uint64_t number) {
    g_handed.store(number, std::memory_order_relaxed);
    if (!g_following.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_lock);
    if (g_press.read && !g_press.handed && number >= g_press.frame) g_press.handed = now_ns();
}
void frame_drawn(uint64_t number) {
    if (!g_following.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_lock);
    if (g_press.handed && !g_press.drawn && number >= g_press.frame) g_press.drawn = now_ns();
}
void presented(uint64_t newest) {
    g_pictures.fetch_add(1, std::memory_order_relaxed);
    if (!g_following.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_lock);
    if (g_press.drawn && newest >= g_press.frame) {
        g_press.presented = now_ns();
        rt::log("latency: press %u shown in picture %llu", g_count, static_cast<unsigned long long>(g_pictures.load()));
        finish_locked();
    }
}

}  // namespace billy::latency

namespace billy::latency {
bool checking() {
    static const bool on = std::getenv("BILLY_LATENCY_CHECK") != nullptr;
    return on && (g_following.load(std::memory_order_relaxed) || g_pictures.load(std::memory_order_relaxed) <= g_check_tail.load(std::memory_order_relaxed));
}
void check_picture(std::span<const uint8_t> rgba, uint32_t width, uint32_t height) {
    if (!width || !height || rgba.size() % 4 != 0 || rgba.size() / 4 != uint64_t{width} * height) return;
    static uint64_t last[64] = {};
    uint64_t cells[64] = {};
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            uint64_t& h = cells[(uint64_t{y} * 8 / height) * 8 + uint64_t{x} * 8 / width];
            uint32_t px;
            std::memcpy(&px, rgba.data() + (size_t{y} * width + x) * 4, 4);
            h = (h ^ px) * 0x100000001B3ull;
        }
    std::string changed;
    for (unsigned i = 0; i < 64; ++i) changed += cells[i] != last[i] ? 'x' : '.';
    std::memcpy(last, cells, sizeof last);
    rt::log("latency check: picture %llu, cells changed %s", static_cast<unsigned long long>(g_pictures.load()), changed.c_str());
}
}  // namespace billy::latency

namespace billy::latency {
bool hashing() {
    static const bool on = std::getenv("BILLY_PICTURE_HASHES") != nullptr;
    return on;
}
bool hashing_frames() {
    static const bool on = [] {
        const char* e = std::getenv("BILLY_PICTURE_HASHES");
        return e && std::strcmp(e, "shown") != 0;
    }();
    return on;
}
void hash_picture(const std::vector<uint8_t>& rgba, double game_seconds, const char* what) {
    if (rgba.empty() || rgba.size() % 4 != 0) return;
    uint64_t h = 0xCBF29CE484222325ull;
    for (const uint8_t b : rgba) h = (h ^ b) * 0x100000001B3ull;
    static uint64_t n = 0;
    rt::log("picture %llu (%s) at %.2f s: %016llX", static_cast<unsigned long long>(++n), what, game_seconds, static_cast<unsigned long long>(h));
    // BILLY_HASH_DUMP=<folder>:<from>:<to>: the pictures hashed between those game seconds, saved
    // by hash (raw RGBA, as read back), to look at where two runs' hashes part.
    static const struct Window {
        std::filesystem::path folder;
        double from = 0, to = -1;
    } dump = [] {
        Window w;
        const std::string s = qilin::utf8_path(rt::environment_path("BILLY_HASH_DUMP"));
        const size_t b = s.rfind(':'), a = b == std::string::npos || b == 0 ? std::string::npos : s.rfind(':', b - 1);
        if (a == std::string::npos || a == 0) return w;
        const auto from = rt::parse_finite_real(std::string_view(s).substr(a + 1, b - a - 1));
        const auto to = rt::parse_finite_real(std::string_view(s).substr(b + 1));
        if (!from || !to || *from < 0.0 || *to < *from) return w;
        w.folder = qilin::native_path(std::string_view(s).substr(0, a));
        w.from = *from;
        w.to = *to;
        // (A folder not there yet is made: each picture's write failed and was logged, none saved.)
        std::error_code ec;
        std::filesystem::create_directories(w.folder, ec);
        if (ec) rt::log("BILLY_HASH_DUMP: can't make %s: %s", qilin::utf8_path(w.folder).c_str(), ec.message().c_str());
        return w;
    }();
    static unsigned dump_failures = 0;
    if (game_seconds >= dump.from && game_seconds <= dump.to && dump_failures < 3) {
        char name[32];
        std::snprintf(name, sizeof name, "%016llX.rgba", static_cast<unsigned long long>(h));
        const auto path = dump.folder / name;
        // (Three failures in a row and it stops: a full or read-only folder wrote a line for every picture.)
        if (rt::write_file_atomically(path, {reinterpret_cast<const char*>(rgba.data()), rgba.size()})) {
            dump_failures = 0;
        } else {
            ++dump_failures;
            rt::log("BILLY_HASH_DUMP: can't write %s%s", qilin::utf8_path(path).c_str(), dump_failures == 3 ? " (not tried again)" : "");
        }
    }
}
}  // namespace billy::latency
