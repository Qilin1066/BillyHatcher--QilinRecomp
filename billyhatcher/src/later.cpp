#include "later.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "os.hpp"
#include "qilin/rt/options.hpp"
#include "video.hpp"

namespace billy {
namespace rt = qilin::rt;

namespace {

// By time due, then by the order asked.
std::map<std::pair<uint64_t, uint64_t>, std::function<void(rt::Cpu&)>> g_due;
uint64_t g_sequence = 0;
bool g_source = false;

void poll() {
    const uint64_t now = time_base();
    while (!g_due.empty() && g_due.begin()->first.first <= now) {
        post_interrupt(std::move(g_due.begin()->second));
        g_due.erase(g_due.begin());
    }
}
uint64_t deadline() { return g_due.empty() ? UINT64_MAX : g_due.begin()->first.first; }

}  // namespace

void run_after(uint64_t ticks, std::function<void(rt::Cpu&)> work) {
    if (!g_source) {
        g_source = true;
        add_timer_source(poll, deadline);
    }
    const uint64_t at = time_base() + ticks;
    g_due.emplace(std::pair{at, g_sequence++}, std::move(work));
    note_deadline(at);  // the poll clock: a lifted loop running when it comes
}

uint64_t ticks_from_us(uint64_t us) { return us * kTimerHz / 1000000; }

bool devices_log() {
    static const bool on = [] { const char* e = std::getenv("BILLY_DEVICES_LOG"); return e && *e && *e != '0'; }();
    return on;
}

void watch_guest_values() {
    struct Watch {
        std::string text;
        std::vector<uint32_t> path;  // an address, then offsets from the pointer found there
        uint32_t size, last;
        bool seen, real;
    };
    static std::vector<Watch> watches = [] {
        std::vector<Watch> out;
        const char* e = std::getenv("BILLY_WATCH");
        for (std::string text = e ? e : ""; !text.empty();) {
            const size_t comma = text.find(',');
            const std::string item(rt::trim_number(std::string_view(text).substr(0, comma)));
            text = comma == std::string::npos ? "" : text.substr(comma + 1);
            if (item.empty()) continue;  // (a trailing comma, or spaces after one, as BILLY_INPUT takes them: not a fatal error)
            Watch w{item, {}, 4, 0, false, false};
            const size_t colon = item.find(':');
            std::string_view path = std::string_view(item).substr(0, colon);
            if (colon != item.npos) {
                const auto format = rt::trim_number(std::string_view(item).substr(colon + 1));
                if (format == "f") {
                    w.real = true;
                } else {
                    w.size = rt::parse_integer<uint32_t>(format).value_or(0);
                }
            }
            for (;;) {
                const size_t next = path.find('>');
                const auto part = path.substr(0, next);
                const auto value = w.path.empty() ? rt::parse_integer<uint32_t>(part, 16) : rt::parse_hex_offset(part);
                if (!value)
                    rt::fatal(nullptr, "BILLY_WATCH: \"%s\" isn't address[>offset...][:size], in hexadecimal", item.c_str());
                w.path.push_back(*value);
                if (next == path.npos) break;
                path.remove_prefix(next + 1);
            }
            if (w.size != 1 && w.size != 2 && w.size != 4) rt::fatal(nullptr, "BILLY_WATCH: \"%s\": expected 1, 2, 4 or f", item.c_str());
            out.push_back(std::move(w));
        }
        return out;
    }();
    static const uint32_t every = std::max(1u, rt::env_integer<uint32_t>("BILLY_WATCH_EVERY").value_or(1));
    if (watches.empty() || frame_count() % every != 0) return;
    const auto in_memory = [](uint32_t a, uint32_t size) { return a >= 0x80000000u && a <= 0x81800000u - size; };
    for (Watch& w : watches) {
        uint32_t a = w.path[0], v = 0xDEAD0000u;  // (a path through a null or wild pointer reads as this)
        bool ok = true;
        for (size_t i = 1; i < w.path.size(); ++i) {
            if (!in_memory(a, 4)) {
                ok = false;
                break;
            }
            a = rt::peek32(a) + w.path[i];
        }
        if (ok && in_memory(a, w.size)) v = w.size == 1 ? *rt::guest_ptr(a) : w.size == 2 ? rt::peek16(a) : rt::peek32(a);
        if (w.seen && v == w.last) continue;
        if (w.real) rt::log("watch %.2f: [%s] = %.3f", frame_count() / 60.0, w.text.c_str(), double(std::bit_cast<float>(v)));
        else rt::log("watch %.2f: [%s] = %08X", frame_count() / 60.0, w.text.c_str(), v);
        w.last = v, w.seen = true;
    }
}

}  // namespace billy
