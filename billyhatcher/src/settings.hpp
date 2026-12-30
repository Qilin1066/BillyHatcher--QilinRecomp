// The settings file: billy.ini in the game's data folder (host/paths.hpp),
// as the other Qilin recomps keep theirs: [display], [sound], [controls],
// [player1] to [player4] and [console] sections, written with every key and
// its comments the first time the game runs. The settings menu (F1 or Esc in
// the game) changes them and saves them back; the file can be edited by hand
// too. A line that can't be read stops the program, naming the
// line, rather than being ignored.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <climits>
#include <array>
#include <cstdint>
#include <memory>
#include <filesystem>
#include <string>
#include <vector>

#include "qilin/host/audio.hpp"
#include "qilin/host/picture.hpp"

namespace billy {

inline constexpr unsigned kPlayers = 4;  // the GameCube's controller ports
// [console] language's names, by the OS's code (OSGetLanguage): the European disc's five.
inline constexpr std::array<const char*, 5> kLanguageNames = {"english", "german", "french", "spanish", "italian"};

// The GameCube controller's controls, in the menu's order. L and R are the
// analogue triggers (with the click at their end); the stick and C-stick
// directions are analogue too. A key or a button on one presses it fully.
enum Control : unsigned {
    kCtlA, kCtlB, kCtlX, kCtlY, kCtlZ, kCtlL, kCtlR, kCtlStart,
    kCtlUp, kCtlDown, kCtlLeft, kCtlRight,                      // the D-pad
    kCtlStickUp, kCtlStickDown, kCtlStickLeft, kCtlStickRight,  // the main stick
    kCtlCUp, kCtlCDown, kCtlCLeft, kCtlCRight,                  // the C-stick
    kControlCount
};
const char* control_name(Control c);   // as the file names it: "stick_up"
const char* control_label(Control c);  // as the menu shows it: "Stick up"

// One input that presses a control.
struct Binding {
    enum Kind { kPad, kKey, kMouse } kind = kPad;
    uint32_t pad = 0;  // kPad: a qilin::host::PadButton bit (a button, a trigger or a stick's direction)
    std::string key;   // kKey: the key's name, as SDL names keys ("X", "Space", "Left")
    // A key by its name in any case, as SDL reads key names: a key written key:space in the file is
    // the menu's Space, and pressing it in the menu moves it rather than binding it twice.
    bool operator==(const Binding& o) const {
        if (kind != o.kind || pad != o.pad || key.size() != o.key.size()) return false;
        for (size_t i = 0; i < key.size(); ++i) {
            const auto fold = [](char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch; };
            if (fold(key[i]) != fold(o.key[i])) return false;
        }
        return true;
    }
};
// As the file writes it ("pad:A", "key:Space", "mouse"), and as the menu
// shows it ("Pad A", "Space", "Mouse").
std::string binding_text(const Binding& b);
std::string binding_label(const Binding& b);
// The pad inputs that can be bound, by the file's names.
const char* pad_button_name(uint32_t bit);  // null if it isn't one
// Keys kept for the program: Escape and F1 (the menu), F3 (frame times), F9
// (a capture for a report), F11 (full screen).
bool key_reserved(const std::string& name);

// One controller port.
struct Player {
    // The controller that plays it: empty, automatic (the controllers in the
    // order each first had a button pressed); a device's identity, that one;
    // "none", no controller (the port's keys still play it).
    std::string controller;
    bool rumble = true;
    std::vector<Binding> controls[kControlCount];
};

// Frames a second: the game's own 59.94 (original and sixty are the same
// for this game: each frame is shown as it comes), the display's refresh
// rate, as many as the computer draws, or a number of its own (custom:
// Settings::frame_rate_hz). Above the game's own they are pictures drawn
// between its frames (interp.hpp).
enum class FrameRate : uint8_t { original, sixty, display, unlimited, custom };
// AMD FSR 3 (docs/design.md, "FSR 3"): off; native, temporal anti-aliasing of the 3D scene at the
// render resolution; quality, balanced and performance, the scene drawn 1.5, 1.7 or 2 times
// smaller and upscaled to it.
enum class Fsr3 : uint8_t { off, native, quality, balanced, performance };
inline constexpr unsigned kFrameRateLeast = 31, kFrameRateMost = 1000;  // custom's range
// The HUD where the picture is wider than 4:3: at the screen's edges, in the
// middle 4:3, or stretched with the picture.
enum class Hud : uint8_t { edges, middle, stretched };
// The HUD's place on the screen: as the game puts it, or moved in from the
// screen's edges by Settings::hud_inset_x and hud_inset_y (hud.hpp's insets).
enum class HudPlacement : uint8_t { original, custom };
inline constexpr unsigned kHudInsetMost = 25;  // percent of the picture's width or height

inline constexpr unsigned kMenuScaleLeast = 75, kMenuScaleMost = 200;

// [display] menu_language's names (menu_text.hpp's languages).
inline constexpr const char* kMenuLanguages[] = {"english", "german", "french", "spanish", "italian"};

struct Settings {
    // [display]
    std::shared_ptr<const Settings> enhanced_display;  // set only during Original comparison
    bool fullscreen = false;          // borderless, at the desktop's mode (F11 or Alt+Enter switch it)
    std::string monitor;              // the display's name (empty: the main one)
    // The window's size as last left, in the system's units (not full screen); 0, 0: the default.
    unsigned window_w = 0, window_h = 0;
    // Where it was (the top left corner, on the desktop of all displays), and whether maximized.
    static constexpr int kWindowCentered = INT_MIN;
    int window_x = kWindowCentered, window_y = kWindowCentered;
    bool window_maximized = false;
#if defined(QILIN_ANDROID)
    bool pause_unfocused = true;      // the game paused while another app has the focus (split screen, the notifications, a call's screen)
#else
    bool pause_unfocused = false;     // the game paused while another window has the focus
#endif
    bool pause_asleep = true;         // the settings menu opens (pausing) once the computer has slept
    // The picture's shape, width:height: 4:3 the original, wider ones show more
    // at the sides (up to 4:1); 0:0 is "auto", the screen's own shape. Frames
    // without a 3D scene stay 4:3 (enhance.hpp).
    unsigned aspect_w = 0, aspect_h = 0;
    Hud hud = Hud::edges;
    // custom: the HUD's parts at the sides moved in by hud_inset_x percent of the picture's width,
    // and those also at the top or bottom by hud_inset_y percent of its height (0-25 each); the
    // middle stays where it is. In play only (frames holding a 3D scene).
    HudPlacement hud_placement = HudPlacement::original;
    unsigned hud_inset_x = 0, hud_inset_y = 0;
    qilin::host::Scaling scaling = qilin::host::Scaling::fit;
    bool smooth = true;               // bilinear; off: nearest pixel
    bool smaa = false;                // SMAA 1x anti-aliasing
    bool fsr = false;                 // AMD FSR 1 where the picture is shown larger than it's drawn
    unsigned sharpness = 80;          // FSR's sharpening, 0-100 (FSR 1's and FSR 3's)
    Fsr3 fsr3 = Fsr3::off;            // AMD FSR 3 on the 3D scene (fsr3_in_effect: only at a render resolution high enough)
    bool fsr3_frame_generation = false;  // with FSR 3: a frame made between each two (a display of 120 Hz or more)
    qilin::host::Look look = qilin::host::Look::plain;
    unsigned scanlines = 60;          // CRT: the gaps between raster lines, 0-100 (percent dark)
    unsigned mask = 30;               // CRT: the phosphor stripes, 0-100
    unsigned scale = 0;               // render_resolution: 1-8x the console's 640x480; 0: auto (follows the window's size, main.cpp)
    unsigned anisotropy = 1;          // texture filtering: 1 (the console's), 2, 4, 8 or 16
    unsigned msaa = 1;                // multisampling, samples a pixel: 1 (off, the console's), 2, 4 or 8
    unsigned draw_distance = 1;     // camera and object visibility multiplier
    int lod_bias = 0;                 // texture_lod_bias in quarters (-8 to 8: -2 to +2), added to each mipmapped texture's own
    // The picture's colours in percent, 100 the game's own: brightness and contrast 50-150, gamma 50-200 (above 100
    // lighter middle tones, black and white kept), saturation 0-200.
    unsigned brightness = 100, contrast = 100, gamma = 100, saturation = 100;
    // For eyes that see some colours alike: 0 off, 1 weak red (protan), 2 weak green (deutan), 3 weak blue (tritan), and
    // how much of it, 0-100.
    unsigned colour_aid = 0, colour_aid_strength = 100;
    bool true_color = true;           // 24-bit colour; false: the console's 18 bits, dithered (Original comparison)
    bool vsync = true;                // at the display's refresh (no tearing); off: the lowest latency
    FrameRate frame_rate = FrameRate::display;
    unsigned frame_rate_hz = 120;     // custom: pictures a second, kFrameRateLeast-kFrameRateMost (the file's frame_rate = 144)
    // Pictures between frames: how far they trail the game's newest frame, percent of a frame (0-100).
    // 100, all between the two newest (the smoothest; a frame later); less, sooner, carried on past the
    // newest as things were moving (interp.hpp's phase).
    unsigned interpolation_delay = 100;
    bool low_latency = true;          // with vsync: at most one frame waiting for the display
    std::string gpu;                  // the graphics device's name (empty: the best one)
    bool performance_overlay = false; // frame rate, 1% and 0.1% lows and frame times in a corner (F3 switches it)
    unsigned menu_scale = 100;        // the menu's and the overlay's size, percent of the usual (kMenuScaleLeast-kMenuScaleMost)
    unsigned menu_language = 0;       // the settings menu's own words: 0 the system's language, else 1 + its place in kMenuLanguages
    bool match_refresh = true;        // fullscreen: a refresh that's a multiple of 60 Hz when the desktop's isn't
    bool variable_refresh = false;    // a G-Sync/FreeSync/VRR display: no mode switch, no locking to the refresh
    bool texture_dump = false;        // texture packs: every texture the game draws saved to textures/dump in the data folder
    bool texture_load = true;         // ... the replacements in textures/load drawn in their place
    // [sound]
    unsigned volume = 100;            // 0-100
    bool muted = false;               // no sound at all, the volume kept
    bool mute_unfocused = false;
    bool mono = false;                // both sides alike (one earbud, hearing on one side)
    int balance = 0;                  // -100 (left only) to 100 (right only)
    bool night = false;               // loud moments quieter, quiet ones louder
    qilin::host::SoundOutput sound_output = qilin::host::SoundOutput::stereo;
    std::string sound_device;         // the playback device by its name; empty: the system's default
    bool sound_exclusive = false;     // Windows: the device for the game alone (WASAPI exclusive mode); ignored elsewhere
    unsigned sound_latency_ms = qilin::host::AudioOut::kDefaultLatencyMs;  // queued ahead of the device, 10-200 (raised to what it can be kept fed with)
    // [controls]
    unsigned stick_deadzone = 15;     // both sticks: this much of their travel from the centre reads as the centre, 0-50
    unsigned stick_threshold = 50;    // a stick's direction bound to a button presses it past this, 5-95
    unsigned trigger_threshold = 50;  // L and R click (their digital press) past this much of a trigger's travel, 5-95
    unsigned rumble_strength = 100;   // 0-100
    bool phone_rumble = false;        // Android: ... on the phone itself while playing by touch
    bool pause_on_disconnect = false; // the settings menu opens (pausing) when a playing controller is unplugged
    // The console's reset button, held while one of these is (a pad's input on any controller).
    // None by default: a stray press throws away anything not yet saved.
    std::vector<Binding> reset;
    std::vector<Binding> mute;        // the sound off and on again, at each press (any controller's; none by default)
    Player players[kPlayers];         // [player1] to [player4]
    // [console]: what the game reads as the GameCube's own settings (its SRAM). The os layer
    // answers OSGetLanguage, OSGetSoundMode, OSGetProgressiveMode and OSGetEuRgb60Mode from these;
    // component_cable is the console's hardware, not SRAM (VIGetDTVStatus).
    unsigned language = 0;            // OS_LANG_*: 0 English to 4 Italian (kLanguageNames); a disc without it reads its own
    unsigned sound = 1;               // OSGetSoundMode: 0 mono, 1 stereo
    unsigned disc_speed = 1;          // the disc drive's speed against the console's: 1, 2, 4, 8; 0: as fast as this device reads
    bool eu_rgb60 = false;            // OSGetEuRgb60Mode ("pal60"): the European disc's 60 Hz; NTSC discs ignore it
    bool first_start = false;         // this run made the file: not a setting (the hint shown once, menu.cpp)
};

Settings default_settings();
// One player's controls back to the defaults: the pad's for
// every player, the keyboard's for the first.
void default_controls(Settings& s, unsigned player);
void set_original_display(Settings& s, bool original);
// The picture's settings back to their defaults: not the window, the display, the graphics device,
// the texture packs or the menu's size.
void picture_defaults(Settings& s);
// Every enhancement at once: `desktop` for a computer with a graphics card of its own, else for a weak one.
void picture_preset(Settings& s, bool desktop);
// Between the two: twice the console's resolution, 4x filtering and 2x MSAA.
void balanced_picture(Settings& s);
// The least time from a press to the picture that shows it; how the picture is drawn stays.
void least_delay(Settings& s);
// The picture as the display takes it.
qilin::host::Picture picture_of(const Settings& s);
// The shape asked for: width over height, or `screen` (the screen's own, at
// least 4:3) for auto.
float aspect_ratio(const Settings& s, float screen);
// The HUD's insets across and down as fractions of the picture (hud.hpp's
// set_insets): 0, 0 for the original placement.
void hud_insets(const Settings& s, float& across, float& down);
// The render resolution for a window `height_pixels` high: the setting, or
// for auto the smallest whole multiple whose 480 lines fill it (1-8). With
// whole-multiple scaling, auto is the multiple the picture is shown at (the
// largest whose 480 lines, and `aspect` times them across, fit a window
// `width_pixels` wide, if given), so it is drawn a pixel for each pixel shown.
unsigned render_scale(const Settings& s, int height_pixels, int width_pixels = 0, float aspect = 4.0f / 3.0f);
// FSR 3's ratio, the render resolution over the scene's: 0 (off), 1 (native), 1.5, 1.7 or 2.
float fsr3_ratio(Fsr3 mode);
// The render resolution an FSR 3 mode needs (the console's is 1): the scene FSR 3 is given must
// have at least twice the console's lines, so native needs 2x, quality 3x, balanced and
// performance 4x.
unsigned fsr3_min_scale(Fsr3 mode);
// The FSR 3 mode in effect at render resolution `scale`: the chosen one, or off below its
// minimum (the anti-aliasing chosen besides, MSAA, is used then).
Fsr3 fsr3_in_effect(const Settings& s, unsigned scale);

// What `s` has otherwise than the defaults, as the file's lines ("display.vsync = false, ..."; "none"), for
// the log. Devices are only said to be set: their names and identities are the player's own.
std::string settings_changed_text(const Settings& s);

// Read settings from text. On a problem: false, with `error` saying what
// and where ("line 12: ...").
bool parse_settings(const std::string& text, Settings& out, std::string& error);
// The same, reading on past problems: each bad line said in `errors` and left
// out (its setting stays the default), every good one kept.
Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors);

// The file's text for the given settings, with comments explaining each part.
std::string settings_text(const Settings& s);

// billy.ini in `folder`: read it, or write the defaults there if it's
// missing. Lines that don't read are left at their defaults: the file as it
// was is copied to billy.ini.bad, the rest written back, and what was wrong
// added to `problems` (for the screen) and the log. A file that can't be
// read at all stops the program, so that it isn't overwritten.
Settings load_settings(const std::filesystem::path& folder, std::vector<std::string>* problems = nullptr);
// The file's bytes as the text parse_settings reads: UTF-16 (with its byte-order mark, either
// order, as Notepad's "Unicode" saves it) made UTF-8, and line ends of CR alone (an old Mac
// editor's) or CR LF made LF. Others as they are.
std::string settings_text_from_file(const std::string& bytes);
// Write it back (through a temporary file, so a failure leaves the old one);
// false if it can't be written. A file that already says the same isn't written again, and one changed
// by someone else since it was read or written here is kept as billy.ini.edited first.
bool save_settings(const std::filesystem::path& folder, const Settings& s);
// The same on the file thread (qilin/host/file_worker.hpp), for a save asked for in play (F3, F11,
// closing the menu, the game's own console settings): a copy of `s` now; of several waiting, only
// the newest is written. A failure is logged and said on screen (the worker's notes, shown by the menu).
void save_settings_later(const std::filesystem::path& folder, const Settings& s);
// Waits for those, then saves here: for a caller that must know the file was written (a restart).
bool save_settings_after_others(const std::filesystem::path& folder, const Settings& s);
std::filesystem::path settings_file(const std::filesystem::path& folder);

}  // namespace billy
