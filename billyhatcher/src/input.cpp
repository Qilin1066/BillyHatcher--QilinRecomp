// The controller ports (input.hpp) and the bindings that fill them (input_map.hpp).
#include "input.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <iterator>

#include "input_map.hpp"
#include "qilin/host/analog.hpp"
#include "qilin/host/script_timing.hpp"

namespace billy {
namespace host = qilin::host;

namespace {

// A port's pad in one word, so a reader never sees half of one: buttons (bit
// 15, which the SDK doesn't use, is "connected"), then the six analogue bytes.
std::atomic<uint64_t> g_pads[kGcPorts];
std::atomic<bool> g_motor[kGcPorts];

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

// A stick's two axes for the console, from how far each direction is pressed.
void gc_stick(float right, float up, int8_t& x, int8_t& y) {
    const float m = std::sqrt(right * right + up * up);
    if (m <= 0.0f) {
        x = y = 0;
        return;
    }
    // (Two keys held make a diagonal of length 1.4: the corner, at the edge's distance.)
    const float reach = float(kGcStickDead) + std::min(m, 1.0f) * float(kGcStickFull - kGcStickDead);
    x = int8_t(std::clamp(std::lround(right / m * reach), -128L, 127L));
    y = int8_t(std::clamp(std::lround(up / m * reach), -128L, 127L));
}

}  // namespace

GcPad gc_pad(int port) {
    if (port < 0 || port >= kGcPorts) return GcPad{};
    return unpack(g_pads[port].load(std::memory_order_relaxed));
}
void gc_rumble(int port, bool on) {
    if (port >= 0 && port < kGcPorts) g_motor[port].store(on, std::memory_order_relaxed);
}
void set_gc_pad(int port, const GcPad& pad) {
    if (port >= 0 && port < kGcPorts) g_pads[port].store(pack(pad), std::memory_order_relaxed);
}
bool gc_rumble_wanted(int port) { return port >= 0 && port < kGcPorts && g_motor[port].load(std::memory_order_relaxed); }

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
    gc_stick(amount(kCtlStickRight) - amount(kCtlStickLeft), amount(kCtlStickUp) - amount(kCtlStickDown), out.stick_x, out.stick_y);
    gc_stick(amount(kCtlCRight) - amount(kCtlCLeft), amount(kCtlCUp) - amount(kCtlCDown), out.c_x, out.c_y);
    const float press = float(std::clamp(trigger_threshold, 5u, 95u)) / 100.0f;
    const auto trigger = [&](Control c, uint8_t held, uint16_t bit, uint8_t& value) {
        const float t = amount(c);
        value = t < 0.02f ? uint8_t(0) : uint8_t(std::lround(float(kGcTriggerDead) + t * float(kGcTriggerFull - kGcTriggerDead)));
        if (t > ((clicks & held) ? press - 0.05f : press) || t >= 1.0f) clicks |= held, out.buttons |= bit;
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
        const std::string item = text.substr(at, end - at);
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
            const std::string rest_text = what.substr(colon == std::string::npos ? what.size() : colon + 1);
            const size_t eq = rest_text.find('=');
            const bool unequal = head == "Mark" && eq != std::string::npos && eq > 0 && rest_text[eq - 1] == '!';
            char* stop = nullptr;
            const std::string address = eq == std::string::npos ? "" : rest_text.substr(0, unequal ? eq - 1 : eq);
            const std::string value = eq == std::string::npos ? "" : rest_text.substr(eq + 1);
            if (address.empty() || value.empty()) return fail("a mark is Mark:address=value or Mark:address!=value, a poke Poke:address=value, in hexadecimal");
            step.mark_address = uint32_t(std::strtoul(address.c_str(), &stop, 16));
            // A mark's address may go on through pointers (as BILLY_WATCH): 807372F8>10 is the word 0x10
            // past where the word at 807372F8 points.
            while (head == "Mark" && *stop == '>' && step.mark_depth < std::size(step.mark_offsets)) {
                const char* offset = stop + 1;
                step.mark_offsets[step.mark_depth++] = uint32_t(std::strtoul(offset, &stop, 16));
                if (stop == offset) break;
            }
            if (*stop) return fail("a mark is Mark:address=value or Mark:address!=value (the address may go on >offset through pointers, up to 3), a poke Poke:address=value, in hexadecimal");
            step.mark_value = uint32_t(std::strtoul(value.c_str(), &stop, 16));
            if (*stop) return fail("a mark is Mark:address=value or Mark:address!=value, a poke Poke:address=value, in hexadecimal");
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
    if (s.after < 0) return true;
    const double came = script[size_t(s.after)].came;
    start += came;
    return came >= 0;
}
}  // namespace

bool update_script_marks(std::vector<ScriptStep>& script, double now, uint32_t (*peek)(uint32_t), void (*poke)(uint32_t, uint32_t)) {
    bool any = false;
    for (ScriptStep& s : script) {
        double start;
        if (!(s.mark || (s.poke && poke)) || s.came >= 0 || !step_start(script, s, start) || now < start) continue;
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
            const float dx = s.to[0] - world->at[0], dz = s.to[1] - world->at[1], d = std::sqrt(dx * dx + dz * dz);
            if (d > s.near) steer(dx / d, dz / d, 100.0f);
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
