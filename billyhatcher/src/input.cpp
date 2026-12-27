// The controller ports (input.hpp) and the bindings that fill them (input_map.hpp).
#include "input.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <utility>
#include <iterator>
#include <mutex>
#include <string_view>

#include "input_map.hpp"
#include "qilin/host/analog.hpp"
#include "qilin/host/script_timing.hpp"
#include "qilin/rt/options.hpp"

namespace billy {
namespace host = qilin::host;

namespace {

// A port's pad in one word, so a reader never sees half of one: buttons (bit
// 15, which the SDK doesn't use, is "connected"), then the six analogue bytes.
std::atomic<uint64_t> g_pads[kGcPorts];
constexpr uint8_t kMotorOn = 1, kMotorUnseen = 2;  // (the second until the main loop has looked: gc_rumble_wanted)
std::atomic<uint8_t> g_motor[kGcPorts];
// The presses between two reads (input.hpp): the buttons last written, those pressed since the
// last read and when the first of them was, and the triggers' farthest with their clicks.
struct Presses {
    std::mutex lock;
    uint16_t held = 0, pressed = 0;
    uint8_t l = 0, r = 0;
    std::chrono::steady_clock::time_point since{};
};
Presses g_presses[kGcPorts];
constexpr auto kPressKept = std::chrono::milliseconds(100);

uint64_t pack(const GcPad& p) {
    return uint64_t((p.buttons & 0x7FFFu) | (p.connected ? 0x8000u : 0u)) | uint64_t(uint8_t(p.stick_x)) << 16 |
           uint64_t(uint8_t(p.stick_y)) << 24 | uint64_t(uint8_t(p.c_x)) << 32 | uint64_t(uint8_t(p.c_y)) << 40 |
           uint64_t(p.l) << 48 | uint64_t(p.r) << 56;
}
GcPad unpack(uint64_t v) {
    GcPad p{};
    p.connected = (v & 0x8000u) != 0;
    p.buttons = uint16_t(v & 0x7FFFu);
    p.stick_x = int8_t(uint8_t(v >> 16)), p.stick_y = int8_t(uint8_t(v >> 24));
    p.c_x = int8_t(uint8_t(v >> 32)), p.c_y = int8_t(uint8_t(v >> 40));
    p.l = uint8_t(v >> 48), p.r = uint8_t(v >> 56);
    return p;
}

constexpr struct {
    Control control;
    uint16_t bit;
} kButtons[] = {{kCtlA, kGcA}, {kCtlB, kGcB}, {kCtlX, kGcX}, {kCtlY, kGcY}, {kCtlZ, kGcZ}, {kCtlStart, kGcStart},
                {kCtlUp, kGcUp}, {kCtlDown, kGcDown}, {kCtlLeft, kGcLeft}, {kCtlRight, kGcRight}};

// How far a pad's input is pressed, 0 to 1: a trigger or a stick's direction by its travel
// (the sticks with their dead zone gone), a button all or nothing.
float pad_amount(uint32_t bit, const host::PadState& pad, float lx, float ly, float rx, float ry) {
    switch (bit) {
        case host::kPadLT: return pad.lt;
        case host::kPadRT: return pad.rt;
        case host::kPadLSUp: return std::max(ly, 0.0f);
        case host::kPadLSDown: return std::max(-ly, 0.0f);
        case host::kPadLSLeft: return std::max(-lx, 0.0f);
        case host::kPadLSRight: return std::max(lx, 0.0f);
        case host::kPadRSUp: return std::max(ry, 0.0f);
        case host::kPadRSDown: return std::max(-ry, 0.0f);
        case host::kPadRSLeft: return std::max(-rx, 0.0f);
        case host::kPadRSRight: return std::max(rx, 0.0f);
        default: return (pad.buttons & bit) ? 1.0f : 0.0f;
    }
}

// A stick's two axes for the console, from how far each direction is pressed, out to `full`.
void gc_stick(float right, float up, int8_t& x, int8_t& y, int full) {
    const float m = std::sqrt(right * right + up * up);
    if (m <= 0.0f) {
        x = y = 0;
        return;
    }
    // (Two keys held make a diagonal of length 1.4: the corner, at the edge's distance.)
    const float reach = float(kGcStickDead) + std::min(m, 1.0f) * float(full - kGcStickDead);
    x = int8_t(std::clamp(std::lround(right / m * reach), -128L, 127L));
    y = int8_t(std::clamp(std::lround(up / m * reach), -128L, 127L));
}

}  // namespace

namespace {
std::atomic<PadSource> g_pad_source{nullptr};
}  // namespace
void set_pad_source(PadSource source) { g_pad_source.store(source, std::memory_order_release); }

GcPad gc_pad(int port) {
    if (port < 0 || port >= kGcPorts) return GcPad{};
    if (const PadSource source = g_pad_source.load(std::memory_order_acquire)) {
        GcPad pad{};
        if (source(port, pad)) return pad;
    }
    return unpack(g_pads[port].load(std::memory_order_relaxed));
}
void gc_rumble(int port, bool on) {
    if (port < 0 || port >= kGcPorts) return;
    if (on) g_motor[port].store(kMotorOn | kMotorUnseen, std::memory_order_relaxed);
    else g_motor[port].fetch_and(uint8_t(~kMotorOn), std::memory_order_relaxed);  // (an unseen one stays to be felt)
}
GcPad consume_gc_pad(int port) {
    if (port < 0 || port >= kGcPorts) return GcPad{};
    if (const PadSource source = g_pad_source.load(std::memory_order_acquire)) {  // (its presses are its own: no taps to keep)
        GcPad pad{};
        if (source(port, pad)) return pad;
    }
    Presses& in = g_presses[port];
    const std::lock_guard lock(in.lock);
    GcPad pad = gc_pad(port);
    const uint16_t pressed = std::exchange(in.pressed, uint16_t{0});
    const uint8_t l = std::exchange(in.l, uint8_t{0}), r = std::exchange(in.r, uint8_t{0});
    if (!pad.connected || !pressed || std::chrono::steady_clock::now() - in.since > kPressKept) return pad;
    // A trigger clicked and let go between the reads: its click, and how far it went.
    if ((pressed & kGcL) && !(pad.buttons & kGcL)) pad.l = std::max(pad.l, l);
    if ((pressed & kGcR) && !(pad.buttons & kGcR)) pad.r = std::max(pad.r, r);
    pad.buttons = uint16_t(pad.buttons | pressed);
    return pad;
}
void set_gc_pad(int port, const GcPad& pad) {
    if (port < 0 || port >= kGcPorts) return;
    Presses& in = g_presses[port];
    const std::lock_guard lock(in.lock);
    if (pad.connected) {
        const uint16_t buttons = uint16_t(pad.buttons & 0x7FFFu), fresh = uint16_t(buttons & ~in.held);
        const auto now = std::chrono::steady_clock::now();
        if (in.pressed && now - in.since > kPressKept) in.pressed = 0, in.l = in.r = 0;  // (no read came for them)
        if (fresh && !in.pressed) in.since = now;
        in.held = buttons;
        in.pressed = uint16_t(in.pressed | fresh);
        if (fresh & kGcL) in.l = std::max(in.l, pad.l);
        if (fresh & kGcR) in.r = std::max(in.r, pad.r);
    } else {
        in.held = in.pressed = 0, in.l = in.r = 0;
    }
    g_pads[port].store(pack(pad), std::memory_order_relaxed);
}
bool gc_rumble_wanted(int port) {
    if (port < 0 || port >= kGcPorts) return false;
    using clock = std::chrono::steady_clock;
    static clock::time_point until[kGcPorts];
    const uint8_t motor = g_motor[port].fetch_and(uint8_t(~kMotorUnseen), std::memory_order_relaxed);
    if (motor & kMotorOn) return until[port] = {}, true;
    if (motor & kMotorUnseen) return until[port] = clock::now() + std::chrono::milliseconds(17), true;
    return until[port] != clock::time_point{} && clock::now() < until[port];
}

void fit_controls(BoundControls& bound, const PadShape& shape) {
    // An input at its default place goes to another control.
    const auto move = [&](Control from, uint32_t bit, Control to) {
        const auto same = [bit](const BoundInput& in) { return in.kind == Binding::kPad && in.pad == bit; };
        if (std::erase_if(bound.controls[from], same)) bound.controls[to].push_back({Binding::kPad, bit, -1});
    };
    if (!shape.stick) {
        move(kCtlUp, host::kPadUp, kCtlStickUp);
        move(kCtlDown, host::kPadDown, kCtlStickDown);
        move(kCtlLeft, host::kPadLeft, kCtlStickLeft);
        move(kCtlRight, host::kPadRight, kCtlStickRight);
    }
    if (!shape.triggers) move(kCtlZ, host::kPadRB, kCtlR);
}

GcPad map_gc_pad(const BoundControls& bound, const host::PadState& pad, const KeySource& keys, unsigned stick_deadzone,
                 unsigned trigger_threshold, uint8_t& clicks) {
    float lx = pad.lx, ly = pad.ly, rx = pad.rx, ry = pad.ry;
    host::stick_deadzone(lx, ly, stick_deadzone);
    host::stick_deadzone(rx, ry, stick_deadzone);
    // How far a control is pressed: the furthest of its inputs.
    const auto amount = [&](Control c) {
        float most = 0.0f;
        for (const BoundInput& in : bound.controls[c]) {
            const float a = in.kind == Binding::kPad     ? (pad.connected ? pad_amount(in.pad, pad, lx, ly, rx, ry) : 0.0f)
                            : in.kind == Binding::kMouse ? (keys.mouse ? 1.0f : 0.0f)
                                                         : (keys.key_down && in.key >= 0 && keys.key_down(in.key) ? 1.0f : 0.0f);
            most = std::max(most, a);
        }
        return std::min(most, 1.0f);
    };
    GcPad out{};
    // A button: a stick's direction or a trigger bound to one presses it where the display says it's
    // pressed (its threshold and hysteresis), which is what pad.buttons holds.
    for (const auto& b : kButtons)
        for (const BoundInput& in : bound.controls[b.control]) {
            const bool on = in.kind == Binding::kPad     ? pad.connected && (pad.buttons & in.pad) != 0
                            : in.kind == Binding::kMouse ? keys.mouse
                                                         : keys.key_down && in.key >= 0 && keys.key_down(in.key);
            if (on) out.buttons |= b.bit;
        }
    gc_stick(amount(kCtlStickRight) - amount(kCtlStickLeft), amount(kCtlStickUp) - amount(kCtlStickDown), out.stick_x, out.stick_y,
             kGcStickFull);
    gc_stick(amount(kCtlCRight) - amount(kCtlCLeft), amount(kCtlCUp) - amount(kCtlCDown), out.c_x, out.c_y, kGcCStickFull);
    const float press = float(std::clamp(trigger_threshold, 5u, 95u)) / 100.0f;
    const auto trigger = [&](Control c, uint8_t held, uint16_t bit, uint8_t& value) {
        const float t = amount(c);
        value = t < 0.02f ? uint8_t(0) : uint8_t(std::lround(float(kGcTriggerDead) + t * float(kGcTriggerFull - kGcTriggerDead)));
        // (Let go five points below the press, or at half a low one: a threshold of 5% let go only
        // at 0, so a trigger resting a point in, as worn ones do, kept its click held for good.)
        if (t > ((clicks & held) ? host::axis_release(press, 1.0f) : press) || t >= 1.0f) clicks |= held, out.buttons |= bit;
        else clicks &= uint8_t(~held);
    };
    trigger(kCtlL, 1, kGcL, out.l);
    trigger(kCtlR, 2, kGcR, out.r);
    return out;
}

bool parse_input_script(const std::string& text, std::vector<ScriptStep>& out, std::string& error) {
    static constexpr struct {
        const char* name;
        uint16_t bit;
    } kNames[] = {{"A", kGcA}, {"B", kGcB}, {"X", kGcX}, {"Y", kGcY}, {"Z", kGcZ}, {"L", kGcL}, {"R", kGcR}, {"Start", kGcStart},
                  {"Up", kGcUp}, {"Down", kGcDown}, {"Left", kGcLeft}, {"Right", kGcRight}};
    if (text.find('\0') != std::string::npos) {
        error = "input script contains an embedded NUL";
        return false;
    }
    std::vector<ScriptStep> parsed;
    size_t at = 0;
    int mark = -1;  // the last Mark read
    while (at < text.size()) {
        const size_t end = std::min(text.find(',', at), text.size());
        // (Spaces around an item are allowed: "Start@12, A@14" was refused, its second item " A".)
        const std::string item(qilin::rt::trim_number(std::string_view(text).substr(at, end - at)));
        at = end + 1;
        if (item.empty()) continue;
        const auto fail = [&](const char* why) {
            error = "\"" + item + "\": " + why;
            return false;
        };
        const size_t sep = item.find('@');
        if (sep == std::string::npos || sep == 0) return fail("expected what@seconds");
        ScriptStep step;
        char* rest = nullptr;
        step.at = std::strtod(item.c_str() + sep + 1, &rest);
        if (rest == item.c_str() + sep + 1 || !std::isfinite(step.at) || step.at < 0) return fail("expected a time in seconds after @");
        if (*rest == '+') {
            const char* from = rest + 1;
            step.duration = std::strtod(from, &rest);
            if (rest == from || !std::isfinite(step.duration) || step.duration <= 0) return fail("expected a duration in seconds after +");
        }
        // A repeat: *n/gap, n presses `gap` seconds apart, the first at the time given.
        unsigned repeats = 1;
        double gap = 0;
        if (*rest == '*') {
            const char* from = rest + 1;
            const long n = std::strtol(from, &rest, 10);
            if (rest == from || n < 1 || n > 10000 || *rest != '/') return fail("a repeat is *count/seconds apart");
            from = rest + 1;
            gap = std::strtod(from, &rest);
            if (rest == from || !std::isfinite(gap) || gap <= 0) return fail("a repeat is *count/seconds apart");
            repeats = unsigned(n);
        }
        if (*rest) return fail("unexpected text after the time");
        if (!std::isfinite(step.at + (repeats - 1) * gap + step.duration)) return fail("the last press must end at a finite time");
        const std::string what = item.substr(0, sep);
        // A whole number in a range, from `from` up to a ':' or the end.
        const auto number = [&](size_t from, long lo, long hi, long& value, size_t& next) {
            char* stop = nullptr;
            if (from >= what.size()) return false;
            value = std::strtol(what.c_str() + from, &stop, 10);
            next = size_t(stop - what.c_str());
            return stop != what.c_str() + from && value >= lo && value <= hi;
        };
        const size_t colon = what.find(':');
        const std::string head = what.substr(0, colon);
        if (head == "Mark" || head == "Poke") {
            const std::string_view rest_text = std::string_view(what).substr(colon == what.npos ? what.size() : colon + 1);
            const size_t eq = rest_text.find('=');
            constexpr auto syntax = "a mark is Mark:address=value or Mark:address!=value, a poke Poke:address=value, in hexadecimal";
            if (eq == rest_text.npos) return fail(syntax);
            const bool unequal = head == "Mark" && eq > 0 && rest_text[eq - 1] == '!';
            auto path = rest_text.substr(0, unequal ? eq - 1 : eq);
            auto next = path.find('>');
            const auto address = qilin::rt::parse_integer<uint32_t>(path.substr(0, next), 16);
            const auto value = qilin::rt::parse_hex_offset(rest_text.substr(eq + 1));
            if (!address || !value) return fail(syntax);
            step.mark_address = *address;
            // A mark's address may go on through pointers (as BILLY_WATCH): 807372F8>10 is the word 0x10
            // past where the word at 807372F8 points.
            while (next != path.npos) {
                if (head != "Mark" || step.mark_depth == std::size(step.mark_offsets))
                    return fail("only a mark can follow pointers with >offset, up to 3");
                path.remove_prefix(next + 1);
                next = path.find('>');
                const auto offset = qilin::rt::parse_hex_offset(path.substr(0, next));
                if (!offset) return fail("a mark's pointer offsets must be hexadecimal");
                step.mark_offsets[step.mark_depth++] = *offset;
            }
            step.mark_value = *value;
            (head == "Mark" ? step.mark : step.poke) = true;
            step.mark_unequal = unequal;
            step.duration = 0;
        } else if (head == "Walk") {
            long deg = 0, n = 100;
            size_t next = 0;
            if (!number(colon + 1, -360, 360, deg, next) || (next != what.size() && (what[next] != ':' || !number(next + 1, 0, 127, n, next) ||
                                                                                      next != what.size())))
                return fail("a walk is Walk:degrees or Walk:degrees:how-far, -360 to 360 and 0 to 127");
            step.walk = true;
            step.yaw = float(deg) * 0.017453292f;
            step.x = int8_t(n);
        } else if (head == "Goto") {
            long gx = 0, gz = 0, r = 15;
            size_t next = 0;
            if (!number(colon + 1, -100000, 100000, gx, next) || next >= what.size() || what[next] != ':' ||
                !number(next + 1, -100000, 100000, gz, next) ||
                (next != what.size() && (what[next] != ':' || !number(next + 1, 1, 100000, r, next) || next != what.size())))
                return fail("a goto is Goto:x:z or Goto:x:z:within, whole numbers");
            step.go = true;
            step.to[0] = float(gx), step.to[1] = float(gz), step.near = float(r);
        } else if (what == "Reset") {
            step.reset = true;
        } else if (colon == std::string::npos) {
            for (const auto& n : kNames)
                if (what == n.name) step.buttons = n.bit;
            if (!step.buttons) return fail("isn't a button (A B X Y Z L R Start Up Down Left Right), Stick:x:y, C:x:y, LT:n, RT:n, Walk:deg, Goto:x:z, Mark:address=value, Poke:address=value or Reset");
        } else if (head == "Stick" || head == "C") {
            long x = 0, y = 0;
            size_t next = 0;
            if (!number(colon + 1, -128, 127, x, next) || next >= what.size() || what[next] != ':' ||
                !number(next + 1, -128, 127, y, next) || next != what.size())
                return fail("a stick is Stick:x:y or C:x:y, each from -128 to 127");
            (head == "C" ? step.c : step.stick) = true;
            step.x = int8_t(x), step.y = int8_t(y);
        } else if (head == "LT" || head == "RT") {
            long n = 0;
            size_t next = 0;
            if (!number(colon + 1, 0, 255, n, next) || next != what.size()) return fail("a trigger is LT:n or RT:n, from 0 to 255");
            (head == "LT" ? step.lt : step.rt) = true;
            step.trigger = uint8_t(n);
        } else {
            return fail("isn't a button (A B X Y Z L R Start Up Down Left Right), Stick:x:y, C:x:y, LT:n, RT:n, Walk:deg, Goto:x:z, Mark:address=value, Poke:address=value or Reset");
        }
        step.after = mark;  // (a Mark's own time counts from the Mark before it)
        if (step.mark) {
            if (repeats != 1) return fail("a mark can't repeat");
            mark = int(parsed.size());
        }
        const double first = step.at;
        for (unsigned i = 0; i < repeats; ++i) {
            const double start = std::fma(double(i), gap, first);
            if (!std::isfinite(start) || (i != 0 && start <= step.at))
                return fail("repeat times must be finite and strictly increasing");
            if (step.duration != 0.0 && !qilin::input::valid_press_interval(start, step.duration))
                return fail("the press must end at a finite time after it starts");
            step.at = start;
            parsed.push_back(step);
        }
    }
    out = std::move(parsed);
    error.clear();
    return true;
}

namespace {
// When a step starts, its Mark's time added; false while its Mark hasn't come.
bool step_start(const std::vector<ScriptStep>& script, const ScriptStep& s, double& start) {
    start = s.at;
    if (s.after < 0) return std::isfinite(start);
    const size_t index = static_cast<size_t>(s.after);
    if (index >= script.size() || !script[index].mark) return false;
    const double came = script[index].came;
    start += came;
    return came >= 0 && std::isfinite(start);
}
}  // namespace

bool update_script_marks(std::vector<ScriptStep>& script, double now, uint32_t (*peek)(uint32_t), void (*poke)(uint32_t, uint32_t)) {
    if (!std::isfinite(now)) return false;
    bool any = false;
    for (ScriptStep& s : script) {
        double start;
        if (!(s.mark ? peek != nullptr : s.poke && poke) || s.came >= 0 || !step_start(script, s, start) || now < start) continue;
        if (s.poke) poke(s.mark_address, s.mark_value), s.came = now, any = true;
        else {
            uint32_t a = s.mark_address;
            for (uint8_t i = 0; i < s.mark_depth; ++i) a = peek(a) + s.mark_offsets[i];  // (peek reads a wild address as 0)
            if ((peek(a) != s.mark_value) == s.mark_unequal) s.came = now, any = true;
        }
    }
    return any;
}

void apply_input_script(const std::vector<ScriptStep>& script, double now, GcPad& pad, const ScriptWorld* world) {
    // A direction in the world (x, z, normalised) against the camera's: ahead is the heading,
    // right is it turned a quarter clockwise seen from above (y up, x right, z toward the viewer).
    const auto steer = [&](float dx, float dz, float how_far) {
        const float* h = world->heading;
        const float ahead = dx * h[0] + dz * h[1], right = dz * h[0] - dx * h[1];
        if (!std::isfinite(ahead) || !std::isfinite(right)) return;
        pad.stick_x = int8_t(std::lround(std::clamp(right * how_far, -128.0f, 127.0f)));
        pad.stick_y = int8_t(std::lround(std::clamp(ahead * how_far, -128.0f, 127.0f)));
    };
    uint16_t scripted_buttons = 0;
    for (const ScriptStep& s : script) {
        double start;
        if (!step_start(script, s, start) || !(now >= start && now < start + s.duration)) continue;
        scripted_buttons |= s.buttons;
        if (s.stick) pad.stick_x = s.x, pad.stick_y = s.y;
        if (s.walk && world && world->camera) steer(std::sin(s.yaw), std::cos(s.yaw), float(s.x));
        if (s.go && world && world->camera && world->player) {
            const double dx = double{s.to[0]} - world->at[0], dz = double{s.to[1]} - world->at[1];
            const double d = std::hypot(dx, dz);
            if (std::isfinite(d) && d > std::max(0.0f, s.near))
                steer(static_cast<float>(dx / d), static_cast<float>(dz / d), 100.0f);
        }
        if (s.c) pad.c_x = s.x, pad.c_y = s.y;
        if (s.lt) pad.l = s.trigger;
        if (s.rt) pad.r = s.trigger;
    }
    pad.buttons |= scripted_buttons;
    // A scripted trigger click uses full travel even when a partial pull overlaps it.
    if (scripted_buttons & kGcL) pad.l = 255;
    if (scripted_buttons & kGcR) pad.r = 255;
}

bool script_reset(const std::vector<ScriptStep>& script, double now) {
    for (const ScriptStep& s : script) {
        double start;
        if (s.reset && step_start(script, s, start) && now >= start && now < start + s.duration) return true;
    }
    return false;
}

bool reset_held(const std::vector<BoundInput>& bound, const host::PadState* pads, unsigned count, const KeySource& keys) {
    for (const BoundInput& in : bound) {
        if (in.kind == Binding::kMouse && keys.mouse) return true;
        if (in.kind == Binding::kKey && keys.key_down && in.key >= 0 && keys.key_down(in.key)) return true;
        if (in.kind == Binding::kPad)
            for (unsigned p = 0; p < count; ++p)
                if (pads[p].connected && (pads[p].buttons & in.pad)) return true;
    }
    return false;
}

}  // namespace billy
