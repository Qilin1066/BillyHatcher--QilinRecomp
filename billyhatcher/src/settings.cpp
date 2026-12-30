#include "settings.hpp"

#include <mutex>
#include <map>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <locale>
#include <set>
#include <span>
#include <sstream>
#include <system_error>

#include "qilin/host/cache_file.hpp"
#include "qilin/host/file_worker.hpp"
#include "qilin/host/pad.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/system.hpp"

namespace billy {
namespace host = qilin::host;

namespace {

constexpr const char* kControlNames[kControlCount] = {"a", "b", "x", "y", "z", "l", "r", "start", "up", "down", "left", "right",
                                                      "stick_up", "stick_down", "stick_left", "stick_right",
                                                      "c_up", "c_down", "c_left", "c_right"};
constexpr const char* kControlLabels[kControlCount] = {
    "A", "B", "X", "Y", "Z", "L (trigger)", "R (trigger)", "Start", "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Stick up", "Stick down", "Stick left", "Stick right", "C-stick up", "C-stick down", "C-stick left", "C-stick right"};
struct PadName {
    const char* name;   // in the file
    const char* label;  // in the menu
    uint32_t bit;
};
constexpr PadName kPadNames[] = {
    {"Up", "Pad Up", host::kPadUp},       {"Down", "Pad Down", host::kPadDown},  {"Left", "Pad Left", host::kPadLeft},
    {"Right", "Pad Right", host::kPadRight}, {"A", "Pad A", host::kPadA},           {"B", "Pad B", host::kPadB},
    {"X", "Pad X", host::kPadX},          {"Y", "Pad Y", host::kPadY},           {"Start", "Pad Start", host::kPadStart},
    {"Back", "Pad Back", host::kPadBack}, {"Guide", "Pad Guide", host::kPadGuide},
    {"LB", "Pad LB", host::kPadLB},       {"RB", "Pad RB", host::kPadRB},        {"LT", "Pad LT", host::kPadLT},
    {"RT", "Pad RT", host::kPadRT},       {"L3", "Pad L3", host::kPadL3},        {"R3", "Pad R3", host::kPadR3},
    {"LSUp", "Left stick up", host::kPadLSUp},       {"LSDown", "Left stick down", host::kPadLSDown},
    {"LSLeft", "Left stick left", host::kPadLSLeft}, {"LSRight", "Left stick right", host::kPadLSRight},
    {"RSUp", "Right stick up", host::kPadRSUp},       {"RSDown", "Right stick down", host::kPadRSDown},
    {"RSLeft", "Right stick left", host::kPadRSLeft}, {"RSRight", "Right stick right", host::kPadRSRight},
    {"Misc", "Pad Share", host::kPadMisc},           {"P1", "Pad paddle P1", host::kPadP1},  {"P2", "Pad paddle P2", host::kPadP2},
    {"P3", "Pad paddle P3", host::kPadP3},           {"P4", "Pad paddle P4", host::kPadP4},  {"Touchpad", "Pad touchpad", host::kPadTouchpad},
};
constexpr const char* kPadList =
    "Up Down Left Right A B X Y Start Back Guide LB RB LT RT L3 R3 LSUp LSDown LSLeft LSRight RSUp RSDown RSLeft RSRight Misc P1 P2 P3 "
    "P4 Touchpad";

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool parse_binding(const std::string& text, Binding& b, std::string& why) {
    const std::string t = trim(text);
    const std::string l = lower(t);
    if (l == "mouse") {
        b = {Binding::kMouse, 0, {}};
        return true;
    }
    const size_t colon = t.find(':');
    if (colon == std::string::npos) {
        why = "'" + t + "' isn't an input: write pad:<input>, key:<key> or mouse";
        return false;
    }
    const std::string kind = lower(trim(t.substr(0, colon))), name = trim(t.substr(colon + 1));
    if (kind == "pad") {
        for (const PadName& p : kPadNames)
            if (lower(name) == lower(p.name)) {
                b = {Binding::kPad, p.bit, {}};
                return true;
            }
        why = "'" + name + "' isn't a pad input (" + kPadList + ")";
        return false;
    }
    if (kind == "key") {
        if (name.empty()) {
            why = "key: needs a key's name";
            return false;
        }
        if (key_reserved(name)) {
            why = "key:" + name + " is kept for the program (Escape and F1 open the settings menu, F3 the frame times, F9 "
                  "captures frames for a report, F11 is full screen)";
            return false;
        }
        b = {Binding::kKey, 0, name};
        return true;
    }
    why = "'" + kind + "' isn't a kind of input (pad, key, mouse)";
    return false;
}

// A list of inputs split at its commas. The comma key is written key:, (the settings menu binds it
// by its SDL name): a "key:" that a comma ends, with nothing but spaces before the next comma or
// the end, takes that comma as its name. So does "key:Keypad" (the keypad's comma is "Keypad ,").
std::vector<std::string> input_items(const std::string& value) {
    std::vector<std::string> items;
    for (size_t at = 0;;) {
        size_t comma = value.find(',', at);
        std::string item = value.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (comma != std::string::npos && (lower(trim(item)) == "key:" || lower(trim(item)) == "key:keypad")) {
            const size_t next = value.find(',', comma + 1);
            if (trim(value.substr(comma + 1, next == std::string::npos ? std::string::npos : next - comma - 1)).empty())
                item += ',', comma = next;
        }
        items.push_back(std::move(item));
        if (comma == std::string::npos) return items;
        at = comma + 1;
    }
}

// A comma-separated list of inputs (empty items skipped).
bool parse_bindings(const std::string& value, std::vector<Binding>& out, std::string& why) {
    std::vector<Binding> list;  // (all or nothing: a bad list leaves the control as it was)
    for (const std::string& item : input_items(value)) {
        if (trim(item).empty()) continue;
        Binding b;
        if (!parse_binding(item, b, why)) return false;
        list.push_back(b);
    }
    out = std::move(list);
    return true;
}

Binding pad(uint32_t bit) { return {Binding::kPad, bit, {}}; }
Binding key(const char* name) { return {Binding::kKey, 0, name}; }

const char* scaling_name(host::Scaling s) {
    switch (s) {
        case host::Scaling::integer: return "integer";
        case host::Scaling::stretch: return "stretch";
        case host::Scaling::fit: break;
    }
    return "fit";
}
// A LOD bias in quarters as the file writes it: "0", "-0.5", "1.25".
std::string lod_text(int quarters) {
    char text[16];
    std::snprintf(text, sizeof text, "%g", quarters / 4.0);
    return text;
}
// In their enumerations' order.
constexpr const char* kFsr3Modes[] = {"off", "native", "quality", "balanced", "performance"};
constexpr const char* kFrameRates[] = {"original", "60", "display", "unlimited"};
constexpr const char* kHuds[] = {"edges", "middle", "stretched"};
constexpr const char* kHudPlacements[] = {"original", "custom"};
constexpr const char* kColourAids[] = {"off", "protan", "deutan", "tritan"};
constexpr const char* kOutputs[] = {"stereo", "surround", "device"};

}  // namespace

const char* control_name(Control c) { return kControlNames[c]; }
const char* control_label(Control c) { return kControlLabels[c]; }

const char* pad_button_name(uint32_t bit) {
    for (const PadName& p : kPadNames)
        if (p.bit == bit) return p.name;
    return nullptr;
}

bool key_reserved(const std::string& name) {
    const std::string l = lower(trim(name));
    return l == "escape" || l == "f1" || l == "f3" || l == "f9" || l == "f11";
}

std::string binding_text(const Binding& b) {
    switch (b.kind) {
        case Binding::kMouse: return "mouse";
        case Binding::kKey: return "key:" + b.key;
        case Binding::kPad:
            if (const char* n = pad_button_name(b.pad)) return std::string("pad:") + n;
    }
    return "?";
}

std::string binding_label(const Binding& b) {
    switch (b.kind) {
        case Binding::kMouse: return "Mouse";
        case Binding::kKey: return b.key;
        case Binding::kPad:
            for (const PadName& p : kPadNames)
                if (p.bit == b.pad) return p.label;
    }
    return "?";
}

// The pad by where its buttons are, not by their letters: the GameCube's A is
// the large button under the thumb (an Xbox pad's A), B below and to its left
// (X), X to its right (B), Y above (Y); Z is a shoulder button, L and R the
// triggers. A Nintendo controller with other letters (Switch Pro, Joy-Cons) is read by its
// letters instead, so its A is A and its B is B (pad.hpp, face_buttons). The keyboard plays the
// first port.
void default_controls(Settings& s, unsigned player) {
    auto& c = s.players[player].controls;
    const bool keys = player == 0;
    const auto set = [&](Control which, std::initializer_list<uint32_t> pads, const char* name) {
        c[which].clear();
        for (uint32_t bit : pads) c[which].push_back(pad(bit));
        if (keys) c[which].push_back(key(name));
    };
    set(kCtlA, {host::kPadA}, "X");
    set(kCtlB, {host::kPadX}, "Z");
    set(kCtlX, {host::kPadB}, "C");
    set(kCtlY, {host::kPadY}, "S");
    set(kCtlZ, {host::kPadRB, host::kPadLB}, "D");
    set(kCtlL, {host::kPadLT}, "A");
    set(kCtlR, {host::kPadRT}, "Space");
    set(kCtlStart, {host::kPadStart}, "Return");
    set(kCtlUp, {host::kPadUp}, "T");
    set(kCtlDown, {host::kPadDown}, "G");
    set(kCtlLeft, {host::kPadLeft}, "F");
    set(kCtlRight, {host::kPadRight}, "H");
    set(kCtlStickUp, {host::kPadLSUp}, "Up");
    set(kCtlStickDown, {host::kPadLSDown}, "Down");
    set(kCtlStickLeft, {host::kPadLSLeft}, "Left");
    set(kCtlStickRight, {host::kPadLSRight}, "Right");
    set(kCtlCUp, {host::kPadRSUp}, "I");
    set(kCtlCDown, {host::kPadRSDown}, "K");
    set(kCtlCLeft, {host::kPadRSLeft}, "J");
    set(kCtlCRight, {host::kPadRSRight}, "L");
}

Settings default_settings() {
    Settings s;
#if defined(QILIN_ANDROID)
    s.frame_rate = FrameRate::original;  // (pictures between frames are more than many phones can draw)
#endif
    for (unsigned p = 0; p < kPlayers; ++p) default_controls(s, p);
    return s;
}

void picture_defaults(Settings& s) {
    const Settings d = default_settings();
    s.aspect_w = d.aspect_w, s.aspect_h = d.aspect_h;
    s.hud = d.hud, s.hud_placement = d.hud_placement, s.hud_inset_x = d.hud_inset_x, s.hud_inset_y = d.hud_inset_y;
    s.scaling = d.scaling, s.smooth = d.smooth, s.smaa = d.smaa, s.fsr = d.fsr, s.sharpness = d.sharpness;
    s.look = d.look, s.scanlines = d.scanlines, s.mask = d.mask;
    s.brightness = d.brightness, s.contrast = d.contrast, s.gamma = d.gamma, s.saturation = d.saturation;
    s.colour_aid = d.colour_aid, s.colour_aid_strength = d.colour_aid_strength;
    s.scale = d.scale, s.anisotropy = d.anisotropy, s.msaa = d.msaa, s.fsr3 = d.fsr3, s.fsr3_frame_generation = d.fsr3_frame_generation;
    s.draw_distance = d.draw_distance, s.lod_bias = d.lod_bias, s.true_color = d.true_color;
    s.vsync = d.vsync, s.low_latency = d.low_latency, s.match_refresh = d.match_refresh, s.variable_refresh = d.variable_refresh;
    s.frame_rate = d.frame_rate, s.frame_rate_hz = d.frame_rate_hz, s.interpolation_delay = d.interpolation_delay;
}

void picture_preset(Settings& s, bool desktop) {
    s.scale = desktop ? 0 : 1;
    s.aspect_w = desktop ? 0 : 4, s.aspect_h = desktop ? 0 : 3;
    s.anisotropy = desktop ? 16 : 1;
    s.msaa = desktop ? 4 : 1;
    s.draw_distance = 1;
    s.smaa = s.fsr = s.fsr3_frame_generation = false;
    s.fsr3 = Fsr3::off;
    s.look = host::Look::plain;
    s.frame_rate = desktop ? FrameRate::display : FrameRate::original;
}

void balanced_picture(Settings& s) {
    picture_preset(s, true);
    s.scale = 2, s.anisotropy = 4, s.msaa = 2;
}

void least_delay(Settings& s) {
    s.fsr3_frame_generation = false;
    s.interpolation_delay = 0;  // (pictures between frames carried on past the newest, not held for the next)
    s.vsync = false;
    s.low_latency = true;       // (for when vsync is put back)
}

void set_original_display(Settings& s, bool original) {
    if (original == bool(s.enhanced_display)) return;
    if (original) {
        s.enhanced_display = std::make_shared<Settings>(s);
        if (s.scaling == host::Scaling::stretch) s.scaling = host::Scaling::fit;
        s.anisotropy = 1;
        s.smaa = false;
        s.fsr = false;
        s.smooth = false;
        s.look = qilin::host::Look::plain;
        s.scale = 1;
        s.msaa = 1;
        s.fsr3 = Fsr3::off;
        s.fsr3_frame_generation = false;
        s.true_color = false;
        s.lod_bias = 0;
        s.frame_rate = FrameRate::original;
        s.brightness = s.contrast = s.gamma = s.saturation = 100;  // (the colour aid stays: who needs it can't compare without)
        s.texture_load = false;
        s.aspect_w = 4;
        s.aspect_h = 3;
        s.hud_placement = Settings{}.hud_placement;
        s.draw_distance = 1;  // (the console's: Original showed the extended draw distance)
        return;
    }
    const auto enhanced = std::move(s.enhanced_display);
    s.scaling = enhanced->scaling;
    s.anisotropy = enhanced->anisotropy;
    s.smaa = enhanced->smaa;
    s.fsr = enhanced->fsr;
    s.smooth = enhanced->smooth;
    s.look = enhanced->look;
    s.scale = enhanced->scale;
    s.msaa = enhanced->msaa;
    s.fsr3 = enhanced->fsr3;
    s.fsr3_frame_generation = enhanced->fsr3_frame_generation;
    s.true_color = enhanced->true_color;
    s.lod_bias = enhanced->lod_bias;
    s.frame_rate = enhanced->frame_rate;
    s.brightness = enhanced->brightness, s.contrast = enhanced->contrast, s.gamma = enhanced->gamma, s.saturation = enhanced->saturation;
    s.texture_load = enhanced->texture_load;
    s.aspect_w = enhanced->aspect_w;
    s.aspect_h = enhanced->aspect_h;
    s.hud_placement = enhanced->hud_placement;
    s.draw_distance = enhanced->draw_distance;
}

// Expand preset keys from older settings files.
static bool read_legacy_preset(Settings& s, const std::string& name) {
    if (name == "original" || name == "low-end") {  // the console's picture: 1x, its filtering
        // low-end is what a Raspberry Pi 4-class board (four Cortex-A72s, a V3D 4.2 GPU sharing
        // their memory) should run. Its GPU is bound by pixels filled and memory bandwidth, and its
        // CPU by the game's own thread: so the console's own 640x480 drawn once a frame, nothing
        // added after. 1x (the native resolution, never less: it is the game's own); no SMAA (a
        // full-screen pass of three, each reading the picture again) and no FSR (two more); 1x
        // filtering (anisotropic taps multiply texture reads); no CRT look (a pass of its own).
        // The game's frame rate: pictures between frames (on a display faster than 60 Hz) draw
        // each frame's scene again for every extra refresh, and pair its matrices on the CPU.
        // The picture's shape stays the player's (a wider one is more pixels to fill). The
        // renderer's cheaper path needs no choosing: pipelines specialised to each draw replace
        // the ubershader once built and are kept across runs, so the ubershader runs only until then.
        s.scale = 1, s.anisotropy = 1, s.msaa = 1, s.vsync = true, s.smaa = false, s.fsr = false;
        s.true_color = name == "low-end";  // original: the console's 18-bit colour and its dither; low-end: 24 bits (no cost)
        s.frame_rate = FrameRate::original;
        if (name == "original") s.aspect_w = 4, s.aspect_h = 3;  // and the console's shape: no enhancement at all
        else s.look = host::Look::plain;
    } else if (name == "desktop") {  // a desktop GPU: the window's resolution, 16x anisotropic, 4x MSAA
        s.scale = 0, s.anisotropy = 16, s.msaa = 4, s.vsync = true;
        s.true_color = true;
    } else {
        return false;
    }
    return true;
}

host::Picture picture_of(const Settings& s) {
    host::Picture p;
    p.scaling = s.scaling;
    p.smooth = s.smooth;
    p.smaa = s.smaa;
    p.fsr = s.fsr;
    p.sharpness = float(s.sharpness) / 100.0f;
    p.look = s.look;
    p.scanlines = float(s.scanlines) / 100.0f;
    p.mask = float(s.mask) / 100.0f;
    p.vsync = s.vsync;
    p.low_latency = s.low_latency;
    p.brightness = uint8_t(s.brightness), p.contrast = uint8_t(s.contrast), p.gamma = uint8_t(s.gamma), p.saturation = uint8_t(s.saturation);
    p.colour_aid = host::ColourAid(std::min(s.colour_aid, 3u)), p.colour_aid_strength = uint8_t(s.colour_aid_strength);
    p.match_refresh = s.match_refresh;
    p.variable_refresh = s.variable_refresh;
    return p;
}

float aspect_ratio(const Settings& s, float screen) {
    constexpr float original = 4.0f / 3.0f;
    if (s.aspect_w == 0 || s.aspect_h == 0) return screen > original ? (screen < 4.0f ? screen : 4.0f) : original;
    return float(s.aspect_w) / float(s.aspect_h);
}

void hud_insets(const Settings& s, float& across, float& down) {
    const bool custom = s.hud_placement == HudPlacement::custom;
    across = custom ? float(std::min(s.hud_inset_x, kHudInsetMost)) / 100.0f : 0.0f;
    down = custom ? float(std::min(s.hud_inset_y, kHudInsetMost)) / 100.0f : 0.0f;
}

unsigned render_scale(const Settings& s, int height_pixels, int width_pixels, float aspect) {
    if (s.scale) return s.scale < 8 ? s.scale : 8;
#if defined(QILIN_ANDROID)
    // A phone's display says little about what its GPU can draw: at 1440 lines auto asked for 9 times the pixels.
    (void)height_pixels, (void)width_pixels, (void)aspect;
    return 1;
#else
    if (height_pixels <= 0) return 3;
    if (s.scaling == host::Scaling::integer) {
        // (The smallest multiple that fills the window was drawn a size larger than whole multiples
        // show it: 3x's 1440 lines shown at 2x's 960 in a 1080-line window, scaled down by a
        // fraction, blurring the sharpest scaling and drawing twice the pixels for nothing.)
        int k = height_pixels / 480;
        const long across = std::lround(480.0 * double(std::isfinite(aspect) && aspect > 0 ? aspect : 4.0f / 3.0f));
        if (width_pixels > 0 && across > 0) k = std::min<int>(k, int(width_pixels / across));
        return unsigned(k < 1 ? 1 : k > 8 ? 8 : k);
    }
    const int k = height_pixels / 480 + (height_pixels % 480 != 0);
    return unsigned(k < 1 ? 1 : k > 8 ? 8 : k);
#endif
}

float fsr3_ratio(Fsr3 mode) {
    switch (mode) {
        case Fsr3::off: return 0.0f;
        case Fsr3::native: return 1.0f;
        case Fsr3::quality: return 1.5f;
        case Fsr3::balanced: return 1.7f;
        case Fsr3::performance: return 2.0f;
    }
    return 0.0f;
}

unsigned fsr3_min_scale(Fsr3 mode) { return mode == Fsr3::off ? 1u : unsigned(std::ceil(2.0f * fsr3_ratio(mode) - 0.001f)); }

Fsr3 fsr3_in_effect(const Settings& s, unsigned scale) { return scale >= fsr3_min_scale(s.fsr3) ? s.fsr3 : Fsr3::off; }

namespace {

// Every line; a bad one stops it, or with keep_going is said and skipped (the rest still read).
bool parse_lines(const std::string& text, Settings& out, std::vector<std::string>& errors, bool keep_going) {
    Settings s = default_settings();
    std::istringstream in(text);
    std::string line, section;
    std::set<std::string> seen;
    for (int n = 1; std::getline(in, line); ++n) {
        if (section == "?" && !trim(line).starts_with('[')) continue;
        auto new_key = seen.end();
      const auto one = [&]() -> bool {
        const auto fail = [&](const std::string& why) {
            errors.push_back("line " + std::to_string(n) + ": " + why);
            return false;
        };
        if (line.find('\0') != std::string::npos) return fail("a setting contains a NUL character");
        if (n == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        // A # starts a comment, except inside a value written in double quotes (a display or a
        // sound device can be called "Speakers #2"); there, "" is a quote.
        std::string value;
        if (const size_t hash = line.find('#'), eq = line.find('='); eq != std::string::npos && (hash == std::string::npos || eq < hash)) {
            const std::string rest = trim(line.substr(eq + 1));
            if (!rest.empty() && rest.front() == '"') {
                size_t at = 1;
                for (;; ++at) {
                    if (at >= rest.size()) return fail("a value that opens with a quote needs its closing quote");
                    if (rest[at] != '"') value += rest[at];
                    else if (at + 1 < rest.size() && rest[at + 1] == '"') value += '"', ++at;
                    else break;
                }
                const std::string after = trim(rest.substr(at + 1));
                if (!after.empty() && after.front() != '#') return fail("unexpected text after the closing quote");
            } else {
                value = trim(rest.substr(0, rest.find('#')));
            }
            line.erase(eq + 1);
        } else if (hash != std::string::npos) {
            line.erase(hash);
        }
        line = trim(line);
        if (line.empty()) return true;
        if (line.front() == '[') {
            if (line.back() != ']') return fail("a section is written [name]");
            section = lower(trim(line.substr(1, line.size() - 2)));
            if (section != "display" && section != "sound" && section != "controls" && section != "console" &&
                !(section.size() == 7 && section.starts_with("player") && section[6] >= '1' && section[6] <= '4'))
                return fail("there's no section [" + section + "] (display, sound, controls, player1 to player4, console)");
            return true;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return fail("expected name = value");
        const std::string name = lower(trim(line.substr(0, eq)));
        if (section.empty()) return fail("'" + name + "' comes before any [section]");
        const auto [key, inserted] = seen.insert(section + "." + name);
        if (!inserted) return fail("'" + name + "' is set twice");
        new_key = key;
        const std::string v = lower(value);
        bool ok = true;
        const auto boolean = [&](bool& to) {
            if (v == "true") to = true;
            else if (v == "false") to = false;
            else ok = false;
            return ok ? true : fail(name + " is true or false");
        };
        // A whole number; `unit`, if given, may follow it, as the menu shows it ("volume = 80%",
        // "anisotropy = 16x", "latency = 40 ms"), so a value copied from there reads.
        const auto number = [&](unsigned& to, unsigned lo, unsigned hi, const char* unit = nullptr) {
            std::string digits = v;
            if (unit && digits.ends_with(unit)) digits = trim(digits.substr(0, digits.size() - std::char_traits<char>::length(unit)));
            unsigned x = 0;
            ok = !digits.empty() && digits.size() <= 4;
            for (char ch : digits) ok = ok && std::isdigit(static_cast<unsigned char>(ch)), x = x * 10 + unsigned(ch - '0');
            if (!ok || x < lo || x > hi) return fail(name + " is a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
            to = x;
            return true;
        };
        // One of `names` (in the enumeration's order): its index.
        const auto choice = [&](std::span<const char* const> names, unsigned& to) {
            std::string list;
            for (size_t i = 0; i < names.size(); ++i) {
                if (v == names[i]) {
                    to = unsigned(i);
                    return true;
                }
                list += (i == 0 ? "" : i + 1 == names.size() ? " or " : ", ") + std::string(names[i]);
            }
            return fail(name + " is " + list);
        };
        if (section == "display") {
            unsigned pick = 0;
            if (name == "preset") {
                if (!read_legacy_preset(s, v)) return fail("the presets are original, low-end and desktop");
            } else if (name == "fullscreen") {
                if (!boolean(s.fullscreen)) return false;
            } else if (name == "monitor") {
                s.monitor = value;
            } else if (name == "window") {
                // WxH, as the game last left it; default: the game's own size.
                const size_t x = v.find('x');
                unsigned w = 0, h = 0;
                bool good = v == "default";
                if (!good && x != std::string::npos && x >= 1 && x <= 5 && v.size() > x + 1 && v.size() <= x + 6) {
                    good = true;
                    for (size_t i = 0; good && i < v.size(); ++i) {
                        if (i == x) continue;
                        good = std::isdigit(static_cast<unsigned char>(v[i])) != 0;
                        unsigned& part = i < x ? w : h;
                        if (good) part = part * 10 + unsigned(v[i] - '0');
                    }
                    good = good && w >= 160 && h >= 120 && w <= 16384 && h <= 16384;
                }
                if (!good) return fail("window is default or width x height, such as 1280x960 (160x120 to 16384x16384)");
                s.window_w = w, s.window_h = h;
            } else if (name == "window_x" || name == "window_y") {
                int& to = name == "window_x" ? s.window_x : s.window_y;
                if (v == "center") {
                    to = Settings::kWindowCentered;
                } else {
                    // A whole number, maybe negative (a display left of or above the main one).
                    const bool negative = !v.empty() && v.front() == '-';
                    const std::string digits = negative ? v.substr(1) : v;
                    bool good = !digits.empty() && digits.size() <= 5;
                    int at = 0;
                    for (size_t i = 0; good && i < digits.size(); ++i) {
                        good = std::isdigit(static_cast<unsigned char>(digits[i])) != 0;
                        if (good) at = at * 10 + (digits[i] - '0');
                    }
                    if (!good || at > 32767) return fail(name + " is center or a whole number from -32767 to 32767");
                    to = negative ? -at : at;
                }
            } else if (name == "window_maximized") {
                if (!boolean(s.window_maximized)) return false;
            } else if (name == "pause_unfocused") {
                if (!boolean(s.pause_unfocused)) return false;
            } else if (name == "pause_asleep") {
                if (!boolean(s.pause_asleep)) return false;
            } else if (name == "aspect") {
                if (v == "auto") {
                    s.aspect_w = s.aspect_h = 0;
                } else {
                    // W:H, whole numbers of up to four digits; from 4:3 (the game's own) to 4:1.
                    const size_t colon = v.find(':');
                    unsigned w = 0, h = 0;
                    bool good = colon != std::string::npos && colon >= 1 && colon <= 4 && v.size() >= colon + 2 && v.size() <= colon + 5;
                    for (size_t i = 0; good && i < v.size(); ++i) {
                        if (i == colon) continue;
                        good = std::isdigit(static_cast<unsigned char>(v[i])) != 0;
                        unsigned& part = i < colon ? w : h;
                        if (good) part = part * 10 + unsigned(v[i] - '0');
                    }
                    if (!good || w == 0 || h == 0 || w * 3 < h * 4 || w > h * 4)
                        return fail("aspect is auto or width:height, from 4:3 to 4:1 (16:10, 16:9, 21:9, 32:9)");
                    s.aspect_w = w, s.aspect_h = h;
                }
            } else if (name == "hud") {
                if (!choice(kHuds, pick)) return false;
                s.hud = Hud(pick);
            } else if (name == "hud_placement") {
                if (!choice(kHudPlacements, pick)) return false;
                s.hud_placement = HudPlacement(pick);
            } else if (name == "hud_inset_x") {
                if (!number(s.hud_inset_x, 0, kHudInsetMost, "%")) return false;
            } else if (name == "hud_inset_y") {
                if (!number(s.hud_inset_y, 0, kHudInsetMost, "%")) return false;
            } else if (name == "scaling") {
                if (v == "integer") s.scaling = host::Scaling::integer;
                else if (v == "fit") s.scaling = host::Scaling::fit;
                else if (v == "stretch") s.scaling = host::Scaling::stretch;
                else return fail("scaling is integer, fit or stretch");
            } else if (name == "smooth") {
                if (!boolean(s.smooth)) return false;
            } else if (name == "smaa") {
                if (!boolean(s.smaa)) return false;
            } else if (name == "fsr") {
                if (!boolean(s.fsr)) return false;
            } else if (name == "sharpness") {
                if (!number(s.sharpness, 0, 100, "%")) return false;
            } else if (name == "fsr3") {
                if (!choice(kFsr3Modes, pick)) return false;
                s.fsr3 = Fsr3(pick);
            } else if (name == "fsr3_frame_generation") {
                if (!boolean(s.fsr3_frame_generation)) return false;
            } else if (name == "look") {
                if (v == "plain") s.look = host::Look::plain;
                else if (v == "crt") s.look = host::Look::crt;
                else return fail("look is plain or crt");
            } else if (name == "scanlines") {
                if (!number(s.scanlines, 0, 100, "%")) return false;
            } else if (name == "brightness") {
                if (!number(s.brightness, 50, 150, "%")) return false;
            } else if (name == "contrast") {
                if (!number(s.contrast, 50, 150, "%")) return false;
            } else if (name == "gamma") {
                if (!number(s.gamma, 50, 200, "%")) return false;
            } else if (name == "saturation") {
                if (!number(s.saturation, 0, 200, "%")) return false;
            } else if (name == "colour_aid") {
                if (!choice(kColourAids, s.colour_aid)) return false;
            } else if (name == "colour_aid_strength") {
                if (!number(s.colour_aid_strength, 0, 100, "%")) return false;
            } else if (name == "mask") {
                if (!number(s.mask, 0, 100, "%")) return false;
            } else if (name == "render_resolution") {
                if (v == "auto" || v == "0") s.scale = 0;
                else if (!number(s.scale, 1, 8, "x")) return false;
            } else if (name == "anisotropy") {
                unsigned a = 0;  // (kept only once it has passed: a rejected line leaves nothing behind)
                if (!number(a, 1, 16, "x")) return false;
                if (a & (a - 1)) return fail("anisotropy is 1, 2, 4, 8 or 16");
                s.anisotropy = a;
            } else if (name == "msaa") {
                unsigned m = 1;  // (kept only once it has passed, as anisotropy)
                if (v != "off") {
                    const size_t said = errors.size();
                    const bool whole = number(m, 1, 8, "x");
                    errors.resize(said);  // (number's own words: this setting has its own)
                    if (!whole || (m & (m - 1))) return fail("msaa is off, 2, 4 or 8");
                }
                s.msaa = m;
            } else if (name == "draw_distance") {
                unsigned distance = 0;
                if (!number(distance, 1, 16, "x")) return false;
                if (distance & (distance - 1)) return fail("draw_distance is 1, 2, 4, 8 or 16");
                s.draw_distance = distance;
            } else if (name == "texture_lod_bias") {
                // A decimal in quarters, -2 to +2: "-0.5", "1", "0.25".
                std::istringstream input(v);
                input.imbue(std::locale::classic());
                double bias = 0;
                const bool parsed = static_cast<bool>(input >> bias) && input.peek() == std::char_traits<char>::eof();
                const double q = bias * 4.0;
                if (!parsed || !(q >= -8.0 && q <= 8.0) || q != std::floor(q))
                    return fail("texture_lod_bias is -2 to 2, in quarters (-0.5, 0, 0.25, 1)");
                s.lod_bias = int(q);
            } else if (name == "true_color") {
                if (!boolean(s.true_color)) return false;
            } else if (name == "vsync") {
                if (!boolean(s.vsync)) return false;
            } else if (name == "frame_rate") {
                // A word, "60", or any other number of pictures a second in custom's range.
                const bool digits = !v.empty() && v.size() <= 4 && std::all_of(v.begin(), v.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
                const unsigned hz = digits ? unsigned(std::stoul(v)) : 0;
                const auto word = std::find(std::begin(kFrameRates), std::end(kFrameRates), v);
                if (digits && hz != 60 && hz >= kFrameRateLeast && hz <= kFrameRateMost)
                    s.frame_rate = FrameRate::custom, s.frame_rate_hz = hz;
                else if (word != std::end(kFrameRates))
                    s.frame_rate = FrameRate(word - std::begin(kFrameRates));
                else
                    return fail("frame_rate is original, 60, display, unlimited or a number of pictures a second from " +
                                std::to_string(kFrameRateLeast) + " to " + std::to_string(kFrameRateMost));
            } else if (name == "interpolation_delay") {
                if (!number(s.interpolation_delay, 0, 100, "%")) return false;
            } else if (name == "low_latency") {
                if (!boolean(s.low_latency)) return false;
            } else if (name == "gpu") {
                s.gpu = value;
            } else if (name == "menu_language") {
                bool known = value == "system";
                if (known) s.menu_language = 0;
                for (unsigned i = 0; i < std::size(kMenuLanguages); ++i)
                    if (value == kMenuLanguages[i]) s.menu_language = i + 1, known = true;
                if (!known) return fail("menu_language is system, english, german, french, spanish or italian");
            } else if (name == "menu_scale") {
                if (!number(s.menu_scale, kMenuScaleLeast, kMenuScaleMost)) return false;
            } else if (name == "performance_overlay") {
                if (!boolean(s.performance_overlay)) return false;
            } else if (name == "match_refresh") {
                if (!boolean(s.match_refresh)) return false;
            } else if (name == "variable_refresh") {
                if (!boolean(s.variable_refresh)) return false;
            } else if (name == "texture_dump") {
                if (!boolean(s.texture_dump)) return false;
            } else if (name == "texture_load") {
                if (!boolean(s.texture_load)) return false;
            } else {
                return fail("[display] has no '" + name +
                            "' (fullscreen monitor window aspect hud hud_placement hud_inset_x hud_inset_y scaling smooth smaa fsr sharpness fsr3 "
                            "fsr3_frame_generation look scanlines mask brightness contrast gamma saturation colour_aid colour_aid_strength "
                            "render_resolution anisotropy msaa draw_distance texture_lod_bias true_color vsync low_latency frame_rate interpolation_delay gpu performance_overlay menu_scale menu_language "
                            "match_refresh variable_refresh texture_dump texture_load window_x window_y window_maximized pause_unfocused pause_asleep)");
            }
            return true;
        }
        if (section == "sound") {
            unsigned pick = 0;
            if (name == "volume") {
                if (!number(s.volume, 0, 100, "%")) return false;
            } else if (name == "muted") {
                if (!boolean(s.muted)) return false;
            } else if (name == "mono") {
                if (!boolean(s.mono)) return false;
            } else if (name == "night") {
                if (!boolean(s.night)) return false;
            } else if (name == "balance") {
                const bool negative = !value.empty() && value.front() == '-';
                const std::string digits = negative ? value.substr(1) : value;
                bool good = !digits.empty() && digits.size() <= 3;
                int x = 0;
                for (char ch : digits) good = good && ch >= '0' && ch <= '9', x = x * 10 + (ch - '0');
                if (!good || x > 100) return fail("balance is a whole number from -100 (left only) to 100 (right only)");
                s.balance = negative ? -x : x;
            } else if (name == "mute_unfocused") {
                if (!boolean(s.mute_unfocused)) return false;
            } else if (name == "output") {
                if (!choice(kOutputs, pick)) return false;
                s.sound_output = host::SoundOutput(pick);
            } else if (name == "device") {
                s.sound_device = value;
            } else if (name == "exclusive") {
                if (!boolean(s.sound_exclusive)) return false;
            } else if (name == "latency") {
                if (!number(s.sound_latency_ms, host::AudioOut::kLeastLatencyMs, host::AudioOut::kMostLatencyMs, "ms")) return false;
            } else {
                return fail("[sound] has no '" + name + "' (volume muted mute_unfocused mono balance night output device latency exclusive)");
            }
            return true;
        }
        if (section == "console") {
            if (name == "language") {
                // Any of the European disc's: the file is shared, and a disc without it reads its own
                // default (os.cpp's set_console: English on the USA and Japanese discs).
                bool known = false;
                for (unsigned code = 0; code < kLanguageNames.size(); ++code)
                    if (v == kLanguageNames[code]) s.language = code, known = true;
                if (!known) return fail("language is english, german, french, spanish or italian");
            } else if (name == "pal60") {
                if (!boolean(s.eu_rgb60)) return false;
            } else if (name == "disc_speed") {
                if (v == "console" || v == "1x" || v == "1") s.disc_speed = 1;
                else if (v == "2x" || v == "2") s.disc_speed = 2;
                else if (v == "4x" || v == "4") s.disc_speed = 4;
                else if (v == "8x" || v == "8") s.disc_speed = 8;
                else if (v == "instant" || v == "0") s.disc_speed = 0;
                else return fail("disc_speed is console, 2x, 4x, 8x or instant");
            } else if (name == "sound") {
                if (v == "mono") s.sound = 0;
                else if (v == "stereo") s.sound = 1;
                else return fail("sound is mono or stereo");
            } else if (name == "progressive" || name == "component_cable" || name == "ask_progressive") {
                // (Earlier versions' keys: progressive scan is always on now. Read past, and gone at the next save.)
            } else {
                return fail("[console] has no '" + name + "' (language sound pal60 disc_speed)");
            }
            return true;
        }
        if (section == "controls") {
            if (name == "stick_deadzone") {
                if (!number(s.stick_deadzone, 0, 50, "%")) return false;
            } else if (name == "stick_threshold") {
                if (!number(s.stick_threshold, 5, 95, "%")) return false;
            } else if (name == "trigger_threshold") {
                if (!number(s.trigger_threshold, 5, 95, "%")) return false;
            } else if (name == "rumble_strength") {
                if (!number(s.rumble_strength, 0, 100, "%")) return false;
            } else if (name == "phone_rumble") {
                if (!boolean(s.phone_rumble)) return false;
            } else if (name == "pause_on_disconnect") {
                if (!boolean(s.pause_on_disconnect)) return false;
            } else if (name == "reset") {
                std::string why;
                if (!parse_bindings(value, s.reset, why)) return fail(why);
            } else if (name == "mute") {
                std::string why;
                if (!parse_bindings(value, s.mute, why)) return fail(why);
            } else {
                return fail("[controls] has no '" + name +
                            "' (stick_deadzone stick_threshold trigger_threshold rumble_strength phone_rumble pause_on_disconnect reset mute; a player's controls are in "
                            "[player1] to [player4])");
            }
            return true;
        }
        // [player1] to [player4]
        Player& p = s.players[section[6] - '1'];
        if (name == "controller") {
            p.controller = v == "none" ? "none" : value;
            return true;
        }
        if (name == "rumble") {
            if (!boolean(p.rumble)) return false;
            return true;
        }
        unsigned c = 0;
        while (c < kControlCount && name != kControlNames[c]) ++c;
        if (c == kControlCount)
            return fail("'" + name + "' isn't one of a GameCube controller's controls (a b x y z l r start up down left right "
                        "stick_up stick_down stick_left stick_right c_up c_down c_left c_right), controller or rumble");
        std::string why;
        if (!parse_bindings(value, p.controls[c], why)) return fail(why);
        return true;
      };
        if (!one()) {
            if (!keep_going) return false;
            if (new_key != seen.end()) seen.erase(new_key);  // a failed value does not block a valid later line
            // (A section that isn't one: what follows it belongs to none, until the next.)
            if (trim(line).starts_with('[')) section = "?";
        }
    }
    for (unsigned a = 0; a < kPlayers; ++a)
        for (unsigned b = a + 1; b < kPlayers; ++b)
            if (!s.players[a].controller.empty() && s.players[a].controller != "none" &&
                s.players[a].controller == s.players[b].controller) {
                errors.push_back("players " + std::to_string(a + 1) + " and " + std::to_string(b + 1) +
                                 " cannot use the same explicit controller");
                if (!keep_going) return false;
                s.players[b].controller.clear();  // (the later one: automatic)
            }
    out = std::move(s);
    return errors.empty();
}

}  // namespace

bool parse_settings(const std::string& text, Settings& out, std::string& error) {
    std::vector<std::string> errors;
    Settings s;
    if (!parse_lines(text, s, errors, false)) {
        error = errors.empty() ? std::string("unreadable") : errors.front();
        return false;
    }
    error.clear();
    out = std::move(s);
    return true;
}

Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors) {
    errors.clear();
    Settings s;
    parse_lines(text, s, errors, true);
    return s;
}

std::string settings_text(const Settings& s) {
    if (s.enhanced_display) {
        Settings saved = s;
        set_original_display(saved, false);
        return settings_text(saved);
    }
    const auto b = [](bool v) { return v ? "true" : "false"; };
    // A value as the file holds it: in quotes where it has a # (else a comment), opens with a
    // quote, or begins or ends with white space (a tab too), which reading would trim. A line
    // break can't be kept in a line: a name with one (from a driver) is written with spaces.
    const auto q = [](std::string v) {
        std::replace_if(v.begin(), v.end(), [](char ch) { return ch == '\n' || ch == '\r'; }, ' ');
        const auto space = [](char ch) { return std::isspace(static_cast<unsigned char>(ch)) != 0; };
        if (v.find('#') == std::string::npos && (v.empty() || (v.front() != '"' && !space(v.front()) && !space(v.back())))) return v;
        std::string out = "\"";
        for (char ch : v) out += ch == '"' ? std::string("\"\"") : std::string(1, ch);
        return out + "\"";
    };
    std::string t =
        "# Billy Hatcher and the Giant Egg QilinRecomp settings. The settings menu (F1 or Esc in the game) changes these and saves\n"
        "# them here; any text editor works too. Delete the file to get the defaults back.\n"
        "# Each line is name = value; # starts a comment. A value with a # in it is written in double\n"
        "# quotes (device = \"Speakers #2\"), and a quote inside those twice.\n"
        "\n"
        "[display]\n"
        "# Borderless full screen (F11 or Alt+Enter switch it), and on which display (its name; empty: the main one).\n"
        "fullscreen = " + std::string(b(s.fullscreen)) + "\n"
        "monitor = " + q(s.monitor) + "\n"
        "# The window's size as the game was last left (width x height), or default.\n"
        "window = " + (s.window_w && s.window_h ? std::to_string(s.window_w) + "x" + std::to_string(s.window_h) : std::string("default")) + "\n"
        "# Where it was (center, or the top left corner's place on the desktop) and whether it was maximized.\n"
        "window_x = " + (s.window_x == Settings::kWindowCentered ? std::string("center") : std::to_string(s.window_x)) + "\n"
        "window_y = " + (s.window_y == Settings::kWindowCentered ? std::string("center") : std::to_string(s.window_y)) + "\n"
        "window_maximized = " + b(s.window_maximized) + "\n"
        "# Pause the game while another window has the focus (it goes on when this one has it again), and once\n"
        "# the computer has slept (the settings menu is open when it wakes).\n"
        "pause_unfocused = " + b(s.pause_unfocused) + "\n"
        "pause_asleep = " + b(s.pause_asleep) + "\n"
        "# The picture's shape, width:height: 4:3 is the original; a wider one (16:10, 16:9, 21:9, 32:9, any up to\n"
        "# 4:1) shows more at the sides; auto is the screen's own. hud: where the game's HUD goes on a wider\n"
        "# picture: edges, middle (the middle 4:3) or stretched. Menus, loading screens and movies stay 4:3.\n"
        "aspect = " + (s.aspect_w && s.aspect_h ? std::to_string(s.aspect_w) + ":" + std::to_string(s.aspect_h) : std::string("auto")) + "\n"
        "hud = " + kHuds[unsigned(s.hud)] + "\n"
        "# Where the HUD sits in play: original (where the game puts it) or custom, its parts at the sides moved in\n"
        "# from the screen's edges by hud_inset_x percent of the picture's width, and those also at the top or bottom\n"
        "# by hud_inset_y percent of its height (0 to 25 each); what is in the middle stays.\n"
        "hud_placement = " + kHudPlacements[unsigned(s.hud_placement)] + "\n"
        "hud_inset_x = " + std::to_string(s.hud_inset_x) + "\n"
        "hud_inset_y = " + std::to_string(s.hud_inset_y) + "\n"
        "# The picture's size: integer (whole multiples of the console's, the sharpest), fit (the largest that\n"
        "# keeps its shape) or stretch (the whole window). smooth: filtered; false: nearest pixel.\n"
        "scaling = " + scaling_name(s.scaling) + "\n"
        "smooth = " + b(s.smooth) + "\n"
        "# smaa: SMAA anti-aliasing (smooths jagged edges). fsr: AMD FSR 1 upscaling where the picture is shown\n"
        "# larger than it's drawn (not at whole multiples), with its sharpening, 0 to 100.\n"
        "smaa = " + b(s.smaa) + "\n"
        "fsr = " + b(s.fsr) + "\n"
        "sharpness = " + std::to_string(s.sharpness) + "\n"
        "# AMD FSR 3 on the 3D scene, before the effects and the HUD: off; native (temporal anti-aliasing at the\n"
        "# render resolution); quality, balanced or performance (the scene drawn 1.5, 1.7 or 2 times smaller and\n"
        "# upscaled). It needs the scene it's given at twice the console's resolution or more: render_resolution 2\n"
        "# for native, 3 for quality, 4 for balanced and performance; below that, and with pictures between frames\n"
        "# (frame_rate display above 60 Hz, unlimited or custom), msaa is used instead. Its sharpening is\n"
        "# sharpness's. fsr3_frame_generation: a frame made between each two of the game's, for a display of\n"
        "# 120 Hz or more.\n"
        "fsr3 = " + kFsr3Modes[unsigned(s.fsr3)] + "\n"
        "fsr3_frame_generation = " + b(s.fsr3_frame_generation) + "\n"
        "# Its look: plain, or crt (a CRT television: raster lines and phosphor stripes). For crt, how dark the\n"
        "# gaps between lines are and how strong the stripes, 0 to 100.\n"
        "look = " + (s.look == host::Look::crt ? "crt" : "plain") + "\n"
        "scanlines = " + std::to_string(s.scanlines) + "\n"
        "mask = " + std::to_string(s.mask) + "\n"
        "# The picture's colours, in percent, 100 the game's own: brightness and contrast 50 to 150, gamma 50 to 200\n"
        "# (higher: lighter middle tones), saturation 0 to 200. colour_aid: off, or protan, deutan or tritan for\n"
        "# eyes weak in red, green or blue, which moves what they miss into the colours they tell apart, by\n"
        "# colour_aid_strength, 0 to 100.\n"
        "brightness = " + std::to_string(s.brightness) + "\n"
        "contrast = " + std::to_string(s.contrast) + "\n"
        "gamma = " + std::to_string(s.gamma) + "\n"
        "saturation = " + std::to_string(s.saturation) + "\n"
        "colour_aid = " + kColourAids[std::min(s.colour_aid, 3u)] + "\n"
        "colour_aid_strength = " + std::to_string(s.colour_aid_strength) + "\n"
        "# The resolution the game is drawn at, as a multiple of the GameCube's 640x480: 1 to 8, or auto (the\n"
        "# smallest that fills the window line for line, following the window's size; 1 on Android). Higher is sharper and\n"
        "# needs a faster GPU: the work grows with the square (8x is 64 times 1x's pixels). BILLY_SCALE in the\n"
        "# environment overrides it.\n"
        "render_resolution = " + (s.scale ? std::to_string(s.scale) : std::string("auto")) + "\n"
        "# Texture filtering at an angle: 1 (the console's), 2, 4, 8 or 16.\n"
        "anisotropy = " + std::to_string(s.anisotropy) + "\n"
        "# Multisample anti-aliasing: off (the console's), 2, 4 or 8 samples a pixel, at most what the GPU has.\n"
        "# It smooths polygons' edges, for GPU time and memory (more at a high render_resolution).\n"
        "msaa = " + (s.msaa > 1 ? std::to_string(s.msaa) : std::string("off")) + "\n"
        "# Texture LOD bias, added to each mipmapped texture's own: -2 to 2 in quarters (0, the game's; below 0,\n"
        "# sharper in the distance and maybe shimmering; above, blurrier).\n"
        "texture_lod_bias = " + lod_text(s.lod_bias) + "\n"
        "# Draw distance multiplier: 1 (original), 2, 4, 8 or 16.\n"
        "draw_distance = " + std::to_string(s.draw_distance) + "\n"
        "# Colour depth: true, 24-bit colour (smooth gradients); false, the console's 18 bits with its dither\n"
        "# pattern where the game draws that way.\n"
        "true_color = " + b(s.true_color) + "\n"
        "# vsync: true, no tearing; false, the lowest latency. low_latency: with vsync, at most one frame\n"
        "# waiting for the display.\n"
        "vsync = " + b(s.vsync) + "\n"
        "low_latency = " + b(s.low_latency) + "\n"
        "# Frames a second: original or 60 (the same here: each of the game's frames is shown as it comes),\n"
        "# display (pictures drawn between the game's frames, one for each refresh of a faster display),\n"
        "# unlimited (as fast as they draw, without vsync) or a number from 31 to 1000 (that many pictures\n"
        "# between them a second: 120, 144, 240; vsync, if on, still waits for the display). The game itself\n"
        "# always runs at 59.94; all but the first two show it one frame (17 ms) later.\n"
        "frame_rate = " + (s.frame_rate == FrameRate::custom ? std::to_string(s.frame_rate_hz) : std::string(kFrameRates[unsigned(s.frame_rate)])) + "\n"
        "# With pictures between frames: how far behind the game's newest frame they are, 0 to 100 percent of a\n"
        "# frame. 100, all between its two newest (the smoothest; a frame, 17 ms, later); less, sooner, and\n"
        "# carried on past the newest as things were moving (a little overshoot where they stop or turn).\n"
        "interpolation_delay = " + std::to_string(s.interpolation_delay) + "\n"
        "# The graphics device, by name (empty: the best one).\n"
        "gpu = " + q(s.gpu) + "\n"
        "# Frame rate, 1% and 0.1% lows and recent frame times in a corner (F3 switches it).\n"
        "performance_overlay = " + b(s.performance_overlay) + "\n"
        "# The size of the settings menu and of what is written over the picture, 75 to 200 percent.\n"
        "menu_scale = " + std::to_string(s.menu_scale) + "\n"
        "# The menu's own language: system, english, german, french, spanish or italian.\n"
        "menu_language = " + std::string(s.menu_language >= 1 && s.menu_language <= std::size(kMenuLanguages) ? kMenuLanguages[s.menu_language - 1] : "system") + "\n"
        "# Fullscreen on a display whose refresh isn't a multiple of 60 Hz (75, 144, 165 Hz): switch to the\n"
        "# highest refresh at the same resolution that is (120 Hz on a 144 Hz monitor), so frames are even.\n"
        "match_refresh = " + b(s.match_refresh) + "\n"
        "# A G-Sync, FreeSync or VRR display with it on in its driver: no switch and no locking to the\n"
        "# refresh; the display follows the game's own 59.94 frames a second.\n"
        "variable_refresh = " + b(s.variable_refresh) + "\n"
        "# Texture packs. texture_dump: save each texture the game draws, once, as a PNG file in textures/dump\n"
        "# in this folder (named <hash>_<format>_<width>x<height>.png). texture_load: draw each PNG file so\n"
        "# named in textures/load (or a folder inside it) in that texture's place, at any size. An empty\n"
        "# textures/load costs nothing.\n"
        "texture_dump = " + b(s.texture_dump) + "\n"
        "texture_load = " + b(s.texture_load) + "\n"
        "\n"
        "[sound]\n"
        "# Playback volume, 0 to 100, and optional muting while another window has the focus.\n"
        "volume = " + std::to_string(s.volume) + "\n"
        "mute_unfocused = " + b(s.mute_unfocused) + "\n"
        "# muted: no sound at all, the volume kept. mono: the same on both sides. balance: -100 (left only) to\n"
        "# 100 (right only). night: loud moments quieter and quiet ones louder.\n"
        "muted = " + b(s.muted) + "\n"
        "mono = " + b(s.mono) + "\n"
        "balance = " + std::to_string(s.balance) + "\n"
        "night = " + b(s.night) + "\n"
        "# output, from the next start: stereo; surround (5.1 decoded from a Dolby Surround signal, where the\n"
        "# game's sound carries one); or device (surround where the device has six\n"
        "# speakers or more, else stereo). device: the playback device by its name (empty: the system's\n"
        "# default, followed when it changes).\n"
        "output = " + kOutputs[unsigned(s.sound_output)] + "\n"
        "device = " + q(s.sound_device) + "\n"
        "# latency: the sound queued ahead of the device, in milliseconds, 10 to 200 (from the next start).\n"
        "# Less: sound closer to the picture; too little for the PC: gaps (the log's 5-second report counts\n"
        "# them as \"ran dry\"). A device that can't be kept fed with that little gets what it needs.\n"
        "latency = " + std::to_string(s.sound_latency_ms) + "\n"
        "# exclusive, Windows only (ignored on Linux and macOS), from the next start: the device for the game\n"
        "# alone (WASAPI's exclusive mode: its shortest period, a few milliseconds less behind the picture;\n"
        "# other programs are silent meanwhile). Where it's refused (another program has it, Windows'\n"
        "# sound settings forbid it, no format the device takes) the device is shared, and the log says why.\n"
        "exclusive = " + b(s.sound_exclusive) + "\n"
        "\n"
        "[controls]\n"
        "# stick_deadzone: how much of a stick's travel from its centre reads as the centre, 0-50 percent.\n"
        "# stick_threshold: where a stick's direction counts as pressed when it's bound to a button, 5-95.\n"
        "# trigger_threshold: where L and R click (the press at the end of the GameCube's triggers), 5-95 percent\n"
        "# of a trigger's travel. Releases are 5 points lower to resist jitter. rumble_strength: 0-100.\n"
        "stick_deadzone = " + std::to_string(s.stick_deadzone) + "\n"
        "stick_threshold = " + std::to_string(s.stick_threshold) + "\n"
        "trigger_threshold = " + std::to_string(s.trigger_threshold) + "\n"
        "rumble_strength = " + std::to_string(s.rumble_strength) + "\n"
        "# phone_rumble (Android): the phone itself rumbles while you play by touch.\n"
        "phone_rumble = " + b(s.phone_rumble) + "\n"
        "# Open the settings menu (pausing the game) when a controller that was playing is disconnected.\n"
        "pause_on_disconnect = " + b(s.pause_on_disconnect) + "\n"
        "# reset: the console's reset button, held while any of these inputs is (written as a player's controls\n"
        "# are, below; a pad's input on any controller). The game's own reset follows: back to its start. None\n"
        "# by default, as a stray press loses anything not yet saved.\n"
        "reset =" + [&] {
            std::string list;
            for (size_t i = 0; i < s.reset.size(); ++i) list += (i ? ", " : "") + binding_text(s.reset[i]);
            return list.empty() ? std::string() : " " + q(list);
        }() + "\n"
        "# mute: inputs that turn the sound off, and on again at the next press; none by default.\n"
        "mute =" + [&] {
            std::string list;
            for (size_t i = 0; i < s.mute.size(); ++i) list += (i ? ", " : "") + binding_text(s.mute[i]);
            return list.empty() ? std::string() : " " + q(list);
        }() + "\n"
        "\n"
        "# The four controller ports. controller: which controller plays the port: empty, automatic (the\n"
        "# controllers take the ports in the order each first has a button pressed); a device's identity, as\n"
        "# the settings menu writes it; or none. rumble: the controller's rumble, true or false.\n"
        "# Each of the GameCube controller's controls takes a list of inputs, separated by commas; an empty\n"
        "# list leaves it unused. The settings menu's Controls page sets them by pressing them.\n"
        "#   pad:<input>   the port's controller, by an Xbox pad's names: A B X Y (by position: bottom, right,\n"
        "#                 left, top; on a Switch controller by the GameCube's letters: its A is A, B is X,\n"
        "#                 X is B, Y is Y) Start Back Guide LB RB LT RT L3 R3, the D-pad Up Down Left Right, the left\n"
        "#                 stick LSUp LSDown LSLeft LSRight and the right stick RSUp RSDown RSLeft RSRight; where the\n"
        "#                 controller has them, Misc (Share, Capture), the back paddles P1 P2 P3 P4 and Touchpad\n"
        "#   key:<name>    a key, as SDL names it: A-Z, 0-9, Up, Down, Left, Right, Space, Return, Backspace,\n"
        "#                 Tab, Left Shift, Right Ctrl, F2 ... (not Escape, F1, F3, F9 or F11: the program's)\n"
        "#   mouse         the mouse's left button\n"
        "# A stick or a trigger bound to the stick's directions, the C-stick's or L and R is analogue; a key or\n"
        "# a button there presses all the way. A port with keys is always connected; the others while their\n"
        "# controller is.\n";
    for (unsigned p = 0; p < kPlayers; ++p) {
        const Player& pl = s.players[p];
        t += "\n[player" + std::to_string(p + 1) + "]\n";
        t += "controller = " + q(pl.controller) + "\n";
        t += std::string("rumble = ") + b(pl.rumble) + "\n";
        for (unsigned c = 0; c < kControlCount; ++c) {
            std::string list;
            for (size_t i = 0; i < pl.controls[c].size(); ++i) list += (i ? ", " : "") + binding_text(pl.controls[c][i]);
            t += kControlNames[c];
            t += list.empty() ? " =" : " = " + q(list);  // (a key can be called #)
            t += "\n";
        }
    }
    t += "\n"
         "[console]\n"
         "# What the game reads as the GameCube's own settings, from the next start.\n"
         "# language: english, german, french, spanish or italian (the European disc's; the USA and\n"
         "# Japanese discs have one each, and read any other as theirs).\n"
         "language = " + std::string(kLanguageNames[s.language < kLanguageNames.size() ? s.language : 0]) + "\n"
         "# sound: mono or stereo.\n"
         "sound = " + std::string(s.sound == 0 ? "mono" : "stereo") + "\n"
         "# pal60: the European disc's 60 Hz (EuRGB60) rather than 50 Hz: true or false (the game sets it too).\n"
         "pal60 = " + std::string(s.eu_rgb60 ? "true" : "false") + "\n"
         "# disc_speed: how fast the disc drive reads: console (its loading times), 2x, 4x, 8x, or instant (as\n"
         "# fast as this device reads the image). Faster loads sooner; takes effect at once.\n"
         "disc_speed = " + (s.disc_speed == 1 ? std::string("console") : s.disc_speed == 0 ? std::string("instant") : std::to_string(s.disc_speed) + "x") + "\n"
         "# (The USA disc's picture is always progressive scan, 480p: the game never asks.)\n";
    return t;
}

std::string settings_changed_text(const Settings& s) {
    const auto lines = [](const std::string& text) {
        std::vector<std::pair<std::string, std::string>> out;
        std::string section;
        for (size_t at = 0; at < text.size();) {
            const size_t end = std::min(text.find('\n', at), text.size());
            const std::string line = text.substr(at, end - at);
            at = end + 1;
            if (line.empty() || line[0] == '#') continue;
            if (line[0] == '[') section = line.substr(1, line.size() - 2) + ".";
            else if (const size_t eq = line.find(" ="); eq != std::string::npos) out.emplace_back(section + line.substr(0, eq), line.substr(std::min(eq + 3, line.size())));
        }
        return out;
    };
    const auto now = lines(settings_text(s)), before = lines(settings_text(default_settings()));
    std::string out;
    for (size_t i = 0; i < now.size() && i < before.size(); ++i) {  // (the same keys in the same order)
        if (now[i] == before[i]) continue;
        const std::string& key = now[i].first;
        const bool named = key == "sound.device" || key == "display.monitor" || key.ends_with(".controller");
        out += (out.empty() ? "" : ", ") + key + " = " + (named && now[i].second != "none" ? std::string("(set)") : now[i].second);
    }
    return out.empty() ? "none" : out;
}

std::filesystem::path settings_file(const std::filesystem::path& folder) { return folder / "billy.ini"; }

namespace {
// Each settings file's bytes as this program last read or wrote them (save_settings runs on the file thread too).
std::mutex g_seen_lock;
std::map<std::filesystem::path, std::string>& last_seen() {
    static auto* const seen = new std::map<std::filesystem::path, std::string>;  // (never destroyed: the file thread may outlive main)
    return *seen;
}
void seen(const std::filesystem::path& file, const std::string& bytes) {
    const std::lock_guard l(g_seen_lock);
    last_seen()[file] = bytes;
}
}  // namespace

bool save_settings(const std::filesystem::path& folder, const Settings& s) {
    const std::filesystem::path file = settings_file(folder);
    const std::string text = settings_text(s);
    if (std::string there; qilin::rt::read_file(file, there)) {
        if (there == text) {  // (not written anew each time the menu closes: a synced folder sent it again)
            seen(file, text);
            return true;
        }
        // Changed by someone else since it was read: a player editing the file with the game open lost
        // the edit without a word at the next F3 or visit to the menu. It is kept beside it.
        bool edited = false;
        {
            const std::lock_guard l(g_seen_lock);
            const auto at = last_seen().find(file);
            edited = at != last_seen().end() && at->second != there;
        }
        std::filesystem::path aside = file;
        aside += ".edited";
        if (edited && qilin::rt::write_file_atomically(aside, there))
            qilin::rt::log("settings: %s was changed while the game ran; that copy is kept as %s", qilin::utf8_path(file).c_str(),
                           qilin::utf8_path(aside).c_str());
    }
    if (!host::cache_file::write(file, text)) return false;
    seen(file, text);
    return true;
}

void save_settings_later(const std::filesystem::path& folder, const Settings& s) {
    qilin::host::file_writes().post(
        [folder, copy = s]() -> std::string {
            if (save_settings(folder, copy)) return {};
            const std::string where = qilin::utf8_path(settings_file(folder));
            qilin::rt::log("the settings can't be saved to %s", where.c_str());
            // (On screen too: a full disk, or the file held by a sync client or a virus scanner.)
            return "The settings couldn't be saved to " + where + ": they last until the game closes. Change one again to retry.";
        },
        qilin::host::kSettingsFileSlot);
}

bool save_settings_after_others(const std::filesystem::path& folder, const Settings& s) {
    qilin::host::file_writes().wait();  // (an older copy waiting isn't written after this one)
    return save_settings(folder, s);
}

std::string settings_text_from_file(const std::string& bytes) {
    std::string text;
    const bool le = bytes.starts_with("\xFF\xFE"), be = bytes.starts_with("\xFE\xFF");
    if (le || be) {
        // (Notepad's "Unicode": every line held NUL bytes, each was refused, and the file was
        // rewritten with the defaults, every setting the player made gone.)
        const auto unit = [&](size_t at) -> uint32_t {
            const auto lo = static_cast<unsigned char>(bytes[at + (be ? 1 : 0)]), hi = static_cast<unsigned char>(bytes[at + (be ? 0 : 1)]);
            return uint32_t{lo} | uint32_t{hi} << 8;
        };
        for (size_t at = 2; at + 1 < bytes.size(); at += 2) {
            uint32_t c = unit(at);
            if (c >= 0xD800 && c < 0xDC00 && at + 3 < bytes.size() && unit(at + 2) >= 0xDC00 && unit(at + 2) < 0xE000)
                c = 0x10000 + ((c - 0xD800) << 10) + (unit(at + 2) - 0xDC00), at += 2;
            else if (c >= 0xD800 && c < 0xE000)
                c = 0xFFFD;  // (half a pair)
            if (c < 0x80) {
                text += static_cast<char>(c);
            } else if (c < 0x800) {
                text += static_cast<char>(0xC0 | c >> 6);
                text += static_cast<char>(0x80 | (c & 0x3F));
            } else if (c < 0x10000) {
                text += static_cast<char>(0xE0 | c >> 12);
                text += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
                text += static_cast<char>(0x80 | (c & 0x3F));
            } else {
                text += static_cast<char>(0xF0 | c >> 18);
                text += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
                text += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
                text += static_cast<char>(0x80 | (c & 0x3F));
            }
        }
    } else {
        text = bytes;
    }
    // (A file of CR alone, an old Mac editor's, was one line: its first section's first setting and nothing else.)
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r') out += text[i];
        else if (i + 1 >= text.size() || text[i + 1] != '\n') out += '\n';
    }
    return out;
}

namespace {
std::filesystem::path good_copy(const std::filesystem::path& file) {
    std::filesystem::path copy = file;
    copy += ".good";
    return copy;
}
// What a power cut or a full disk leaves of a file: nothing, blanks, or zeros. (Lines that merely don't read
// are the player's, and are told of one by one.)
bool emptied(const std::string& raw) { return raw.find_first_not_of(std::string_view("\0 \t\r\n", 5)) == std::string::npos; }
// A part of the file lost that way: zeros in it (text has none, but for a file kept as UTF-16, which begins with
// its mark), or the last good copy cut short within a line.
bool torn(const std::string& raw, const std::string& good) {
    const bool wide = raw.starts_with("\xFF\xFE") || raw.starts_with("\xFE\xFF");
    if (!wide && raw.contains('\0')) return true;
    return good.size() > raw.size() && !raw.ends_with('\n') && good.starts_with(raw);
}
}  // namespace

Settings load_settings(const std::filesystem::path& folder, std::vector<std::string>* problems) {
    const std::filesystem::path file = settings_file(folder);
    std::string raw;  // (the file's bytes; `text` below, as the text they hold)
    errno = 0;
    const bool read = qilin::rt::read_file(file, raw);
    const int read_errno = errno;
    if (read) {
        seen(file, raw);
        // An emptied file read as "every setting at its default", and the next save made that last. The copy of
        // the last file that read whole is taken instead.
        if (std::string last; emptied(raw) || raw.contains('\0') || !raw.ends_with('\n')) {
            Settings s;
            std::string error;
            if (qilin::rt::read_file(good_copy(file), last) && !emptied(last) && (emptied(raw) || torn(raw, last)) &&
                parse_settings(settings_text_from_file(last), s, error)) {
                const bool kept = save_settings(folder, s);
                qilin::rt::log("settings: %s was empty or cut short: the last good copy is used%s", qilin::utf8_path(file).c_str(), kept ? " and written back" : "");
                if (problems) problems->push_back(std::string("billy.ini") + " was damaged (a power cut or a full disk): the settings are those of its last good copy.");
                return s;
            }
        }
        const std::string text = settings_text_from_file(raw);
        Settings s;
        std::string error;
        if (parse_settings(text, s, error)) {
            qilin::rt::log("settings: read %s", qilin::utf8_path(file).c_str());
            if (!emptied(raw))  // (on the file thread: the start doesn't wait for a disk's sync)
                qilin::host::file_writes().post([copy = good_copy(file), raw = std::move(raw)]() -> std::string {
                    if (std::string there; !qilin::rt::read_file(copy, there) || there != raw) (void)qilin::rt::write_file_atomically(copy, raw);
                    return {};
                });
            return s;
        }
        // A mistake in the file (an edit, a setting from another version) needn't stop the game: the
        // lines that read are kept, the others go back to their defaults, and the file as it was is
        // kept beside it as billy.ini.bad. (As Mario Kart: Double Dash!! QilinRecomp's.)
        std::vector<std::string> errors;
        s = parse_settings_keeping_going(text, errors);
        std::filesystem::path bad = file;
        bad += ".bad";
        const bool backed_up = qilin::rt::write_file_atomically(bad, raw);  // (as it was, in its own encoding)
        for (const std::string& e : errors) qilin::rt::log("settings: %s, %s: left at its default", qilin::utf8_path(file).c_str(), e.c_str());
        const bool kept = backed_up && save_settings(folder, s);
        qilin::rt::log("settings: %zu line%s of %s didn't read%s", errors.size(), errors.size() == 1 ? "" : "s", qilin::utf8_path(file).c_str(),
                       kept ? " (the file as it was is billy.ini.bad; the rest is kept)" : "");
        if (problems) {
            problems->push_back("billy.ini: " + std::to_string(errors.size()) + (errors.size() == 1 ? " line" : " lines") +
                                " didn't read and went back to the default" + (backed_up ? " (the old file is billy.ini.bad)" : "") + ":");
            if (!kept) problems->push_back("  The settings file could not be repaired on disk.");
            for (size_t i = 0; i < errors.size() && i < 3; ++i) problems->push_back("  " + errors[i]);
            if (errors.size() > 3) problems->push_back("  ... (the log has the rest)");
        }
        return s;
    }
    std::error_code read_ec;
    const auto status = std::filesystem::status(file, read_ec);
    // Why, so the player can put it right: a folder in the file's place, or the system's reason (a
    // file held by another program, no permission). Before, only "cannot read".
    if (std::filesystem::is_directory(status))
        qilin::rt::fatal(nullptr, "%s is a folder, not the settings file: move it out of the way and start the game again",
                         qilin::utf8_path(file).c_str());
    // If a parent component is a regular file, billy.ini cannot exist there either.
    if (std::filesystem::exists(status) ||
        (read_ec && read_ec != std::errc::no_such_file_or_directory && read_ec != std::errc::not_a_directory))
        qilin::rt::fatal(nullptr, "cannot read %s (%s): the settings in it have been left as they are; close any program that "
                         "has it open, or check its permissions, and start the game again",
                         qilin::utf8_path(file).c_str(),
                         read_errno ? std::generic_category().message(read_errno).c_str() : read_ec ? read_ec.message().c_str() : "an I/O error");
    Settings s = default_settings();
    s.first_start = true;
    // A folder that can't be written (read-only, full) needn't stop the game: the defaults, said so.
    if (!save_settings(folder, s))
        qilin::rt::log("settings: %s can't be written (a read-only or full folder?): playing with the defaults, and changes "
                       "made in the menu won't be kept", qilin::utf8_path(file).c_str());
    else
        qilin::rt::log("settings: wrote the defaults to %s", qilin::utf8_path(file).c_str());
    return s;
}

}  // namespace billy
