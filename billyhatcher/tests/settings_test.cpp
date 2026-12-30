// The settings file (billyhatcher/src/settings.cpp): what it writes reads back
// the same, edits are read, and mistakes are reported with their line.
#include <array>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <limits>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "settings.hpp"
#include "qilin/host/file_worker.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/host/pad.hpp"

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}

bool same(const billy::Settings& a, const billy::Settings& b) {
    if ( a.fullscreen != b.fullscreen || a.window_w != b.window_w || a.window_h != b.window_h || a.window_x != b.window_x || a.window_y != b.window_y ||
        a.window_maximized != b.window_maximized || a.pause_unfocused != b.pause_unfocused || a.pause_asleep != b.pause_asleep ||
        a.pause_on_disconnect != b.pause_on_disconnect || a.monitor != b.monitor || a.aspect_w != b.aspect_w ||
        a.aspect_h != b.aspect_h || a.hud != b.hud || a.hud_placement != b.hud_placement || a.hud_inset_x != b.hud_inset_x ||
        a.hud_inset_y != b.hud_inset_y || a.scaling != b.scaling || a.smooth != b.smooth || a.smaa != b.smaa ||
        a.fsr != b.fsr || a.sharpness != b.sharpness || a.fsr3 != b.fsr3 || a.fsr3_frame_generation != b.fsr3_frame_generation || a.look != b.look || a.scanlines != b.scanlines || a.mask != b.mask ||
        a.scale != b.scale || a.anisotropy != b.anisotropy || a.msaa != b.msaa || a.lod_bias != b.lod_bias || a.true_color != b.true_color || a.vsync != b.vsync ||
        a.frame_rate != b.frame_rate || a.frame_rate_hz != b.frame_rate_hz || a.interpolation_delay != b.interpolation_delay || a.low_latency != b.low_latency || a.gpu != b.gpu ||
        a.performance_overlay != b.performance_overlay || a.menu_scale != b.menu_scale || a.menu_language != b.menu_language || a.match_refresh != b.match_refresh ||
        a.variable_refresh != b.variable_refresh || a.volume != b.volume || a.muted != b.muted || a.mono != b.mono || a.balance != b.balance || a.night != b.night || a.mute != b.mute ||
        a.brightness != b.brightness || a.contrast != b.contrast || a.gamma != b.gamma || a.saturation != b.saturation || a.colour_aid != b.colour_aid ||
        a.colour_aid_strength != b.colour_aid_strength || a.mute_unfocused != b.mute_unfocused ||
        a.sound_output != b.sound_output || a.sound_device != b.sound_device || a.sound_latency_ms != b.sound_latency_ms || a.sound_exclusive != b.sound_exclusive || a.stick_deadzone != b.stick_deadzone ||
        a.stick_threshold != b.stick_threshold || a.trigger_threshold != b.trigger_threshold ||
        a.rumble_strength != b.rumble_strength || a.phone_rumble != b.phone_rumble || a.language != b.language || a.sound != b.sound ||
        a.eu_rgb60 != b.eu_rgb60 || a.disc_speed != b.disc_speed || a.reset != b.reset ||
        a.texture_dump != b.texture_dump || a.texture_load != b.texture_load)
        return false;
    for (unsigned p = 0; p < billy::kPlayers; ++p) {
        if (a.players[p].controller != b.players[p].controller || a.players[p].rumble != b.players[p].rumble) return false;
        for (unsigned c = 0; c < billy::kControlCount; ++c)
            if (a.players[p].controls[c] != b.players[p].controls[c]) return false;
    }
    return true;
}

// The error a text gives, or "" if it reads.
std::string error_of(const std::string& text) {
    billy::Settings s;
    std::string e;
    return billy::parse_settings(text, s, e) ? "" : e;
}
bool error_has(const std::string& text, const char* part) { return error_of(text).find(part) != std::string::npos; }

#include "settings_locale_regressions.inc"

#include "settings_cross_regressions.inc"

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--billy-ini-is-a-folder") {
        // billyhatcher_settings_folder_test: a folder where billy.ini goes stops the game saying so
        // (it said only "cannot read"), rather than playing on and writing over what is there.
        const std::filesystem::path folder = std::filesystem::temp_directory_path() / "billy-settings-folder-test";
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        std::filesystem::create_directories(folder / "billy.ini", ec);
        (void)billy::load_settings(folder);
        std::puts("FAIL: a folder called billy.ini was read as settings");
        return 1;
    }
    {
        billy::Settings display;
        display.scale = 3;
        display.anisotropy = 8;
        display.scaling = qilin::host::Scaling::stretch;
        const std::string saved = billy::settings_text(display);
        billy::set_original_display(display, true);
        check(display.scaling == qilin::host::Scaling::fit, "Original keeps the console picture's shape");
        check(display.scale == 1 && display.anisotropy == 1, "Original uses native resolution and filtering");
        check(billy::settings_text(display) == saved, "Original does not change the saved picture settings");
        billy::set_original_display(display, false);
        check(display.scaling == qilin::host::Scaling::stretch, "leaving Original restores stretch scaling");
        check(display.scale == 3 && display.anisotropy == 8, "leaving Original restores the enhanced settings");
        display.draw_distance = 4;
        const std::string far = billy::settings_text(display);
        billy::set_original_display(display, true);
        check(display.draw_distance == 1 && billy::settings_text(display) == far, "Original shows the console's draw distance, the setting kept");
        billy::set_original_display(display, false);
        check(display.draw_distance == 4, "leaving Original restores the draw distance");
    }
    test_cross_game_settings();
    {
        std::vector<std::string> errors;
        const auto settings = billy::parse_settings_keeping_going("[display]\nvsync = invalid\nvsync = false\nvsync = true\n", errors);
        check(!settings.vsync && errors.size() == 2 && errors.back().find("set twice") != std::string::npos,
              "settings recovery keeps the first valid declaration of a key");
        errors.clear();
        const auto recovered = billy::parse_settings_keeping_going("[old]\nfuture = \"unterminated\n  [display]\nvsync = false\n", errors);
        check(!recovered.vsync && errors.size() == 1, "recovery skips unknown section contents until the next header");
    }
    test_settings_locale();
    using billy::Binding;
    namespace host = qilin::host;
    const billy::Settings d = billy::default_settings();

    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings(billy::settings_text(d), s, e) && same(s, d), "the defaults read back as written");
    }
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("", s, e) && same(s, d), "an empty file means the defaults");
    }
    {
        // The defaults themselves (docs/runtime.md's tables).
        const auto& one = d.players[0].controls;
        const auto& four = d.players[3].controls;
        check(one[billy::kCtlA].size() == 2 && one[billy::kCtlA][0] == Binding{Binding::kPad, host::kPadA, {}} &&
                  one[billy::kCtlA][1] == Binding{Binding::kKey, 0, "X"},
              "player one's A: pad A and the X key");
        check(one[billy::kCtlB][0].pad == host::kPadX && one[billy::kCtlX][0].pad == host::kPadB && one[billy::kCtlY][0].pad == host::kPadY,
              "the face buttons by position: pad X is B, pad B is X");
        check(one[billy::kCtlZ].size() == 3 && one[billy::kCtlL][0].pad == host::kPadLT && one[billy::kCtlR][0].pad == host::kPadRT,
              "Z on both shoulder buttons, L and R on the triggers");
        check(one[billy::kCtlStickUp][0].pad == host::kPadLSUp && one[billy::kCtlCLeft][0].pad == host::kPadRSLeft &&
                  one[billy::kCtlUp][0].pad == host::kPadUp,
              "the stick, the C-stick and the D-pad each on their own");
        bool keys = false;
        for (unsigned c = 0; c < billy::kControlCount; ++c)
            for (const Binding& b : four[c]) keys = keys || b.kind != Binding::kPad;
        check(!keys && four[billy::kCtlA].size() == 1 && four[billy::kCtlA][0].pad == host::kPadA,
              "the other players have the pad's defaults and no keys");
        check(d.language == 0 && d.sound == 1 && !d.eu_rgb60, "the console's defaults: English, stereo");
        check(d.reset.empty(), "the reset button isn't bound by default");
        check(d.frame_rate == billy::FrameRate::display && d.aspect_w == 0 && d.hud == billy::Hud::edges && d.low_latency && !d.smaa && !d.fsr,
              "the display's defaults");
    }
    {
        billy::Settings s;
        std::string e;
        const bool ok = billy::parse_settings(
            "[Display]\n"
            "render_resolution = 3   # sharper\n"
            "\n"
            "[Player2]\n"
            "  Z = pad:Y , KEY:Right Shift,mouse\n"
            "start =\n"
            "stick_up = pad:lsup, key:W\n",
            s, e);
        check(ok && s.scale == 3, "render_resolution is read, sections and names in any case");
        const auto& c = s.players[1].controls;
        check(ok && c[billy::kCtlZ].size() == 3 && c[billy::kCtlZ][0].pad == host::kPadY && c[billy::kCtlZ][1].kind == Binding::kKey &&
                  c[billy::kCtlZ][1].key == "Right Shift" && c[billy::kCtlZ][2].kind == Binding::kMouse,
              "a control takes pads, keys with spaces in their names, and the mouse");
        check(ok && c[billy::kCtlStart].empty(), "an empty list leaves a control unused");
        check(ok && c[billy::kCtlStickUp].size() == 2 && c[billy::kCtlStickUp][0].pad == host::kPadLSUp, "a stick's direction by name");
        billy::Settings untouched = s;
        untouched.scale = d.scale;
        for (unsigned k : {unsigned(billy::kCtlZ), unsigned(billy::kCtlStart), unsigned(billy::kCtlStickUp)})
            untouched.players[1].controls[k] = d.players[1].controls[k];
        check(ok && same(untouched, d), "controls not mentioned, and the other players, keep their defaults");
    }
    check(error_of("[player1]\njab = pad:A\n").rfind("line 2: 'jab' isn't one of a GameCube controller's controls", 0) == 0,
          "an unknown control is reported with its line");
    check(error_of("[player1]\na = pad:Q\n").rfind("line 2: 'Q' isn't a pad input", 0) == 0, "an unknown pad input");
    check(error_of("[player1]\na = Z\n").rfind("line 2: 'Z' isn't an input", 0) == 0, "an input without its kind");
    check(error_of("[player1]\na = wheel:3\n").rfind("line 2: 'wheel' isn't a kind of input", 0) == 0, "an unknown kind of input");
    check(error_has("[player1]\na = key:\n", "needs a key's name"), "a key without a name");
    {  // the comma key, as the menu binds it (SDL names it ","), is written key:, and read back
        billy::Settings s = billy::default_settings(), back;
        s.players[0].controls[billy::kCtlA] = {Binding{Binding::kKey, 0, ","}, Binding{Binding::kPad, host::kPadB, {}}};
        s.players[0].controls[billy::kCtlB] = {Binding{Binding::kPad, host::kPadA, {}}, Binding{Binding::kKey, 0, ","}};
        s.players[0].controls[billy::kCtlX] = {Binding{Binding::kKey, 0, "Keypad ,"}, Binding{Binding::kPad, host::kPadX, {}}};  // the keypad's
        s.players[0].controls[billy::kCtlY] = {Binding{Binding::kPad, host::kPadY, {}}, Binding{Binding::kKey, 0, "Keypad ,"}};
        std::string e;
        check(billy::parse_settings(billy::settings_text(s), back, e) &&
                  back.players[0].controls[billy::kCtlA] == s.players[0].controls[billy::kCtlA] &&
                  back.players[0].controls[billy::kCtlB] == s.players[0].controls[billy::kCtlB] &&
                  back.players[0].controls[billy::kCtlX] == s.players[0].controls[billy::kCtlX] &&
                  back.players[0].controls[billy::kCtlY] == s.players[0].controls[billy::kCtlY],
              "the comma key reads back from the file, first or last in a list");
        check(error_has("[player1]\na = key:, pad:B\n", "needs a key's name"), "but key: followed by another input is still a key without a name");
    }
    check(error_has("[player5]\na = pad:A\n", "there's no section [player5]") && error_has("[player0]\n", "no section") &&
              error_has("[player12]\n", "no section") && error_has("[players]\n", "no section"),
          "four players, no more");
    check(error_has("[controls]\na = pad:A\n", "[controls] has no 'a'"), "a control outside a player's section says where they go");
    for (const char* k : {"f1", "escape", "F3", "F9", "f11"})
        check(error_has(std::string("[player1]\nstart = key:") + k + "\n", "kept for the program"), "a key of the program's can't be bound");
    check(error_of("[player1]\na = pad:A\na = pad:B\n").rfind("line 3: 'a' is set twice", 0) == 0, "a control set twice");
    check(error_of("[player1]\na = pad:A\n[player2]\na = pad:A\n").empty(), "the same control in two players' sections is two settings");
    check(error_of("[player1]\r\na = pad:A\r\n").empty(), "Windows line endings");
    check(error_has("[player1]\ncontroller = same\n[player3]\ncontroller = same\n", "players 1 and 3 cannot use the same explicit controller"),
          "one device cannot be assigned to two players");
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[player1]\ncontroller = None\n[player2]\ncontroller = none\n[player3]\ncontroller =\nrumble = false\n", s, e) &&
                  s.players[0].controller == "none" && s.players[1].controller == "none" && s.players[2].controller.empty() &&
                  !s.players[2].rumble && s.players[0].rumble,
              "no controller for two players isn't a clash; automatic; rumble per player");
    }
    check(error_has("[player2]\nrumble = maybe\n", "rumble is true or false"), "a boolean that isn't");

    // [display]
    check(error_of("[display]\nrender_resolution = 9\n").rfind("line 2: render_resolution is a whole number from 1 to 8", 0) == 0,
          "a resolution out of range");
    check(error_has("[display]\nrender_resolution = 2y\n", "whole number") && error_has("[display]\nrender_resolution = -1\n", "whole number") &&
              error_has("[display]\nrender_resolution =\n", "whole number") && error_has("[display]\nrender_resolution = 99999\n", "whole number"),
          "a resolution that isn't a number");
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[display]\nrender_resolution = auto\nmatch_refresh = false\nvariable_refresh = true\n", s, e) &&
                  s.scale == 0 && !s.match_refresh && s.variable_refresh,
              "auto resolution and the refresh switches");
        check(billy::render_scale(s, 480) == 1 && billy::render_scale(s, 481) == 2 && billy::render_scale(s, 1080) == 3 &&
                  billy::render_scale(s, 2160) == 5 && billy::render_scale(s, 9000) == 8 && billy::render_scale(s, 0) == 3,
              "auto: the smallest multiple of 480 lines that fills the window, 1 to 8");
        s.scale = 4;
        check(billy::render_scale(s, 480) == 4, "a set resolution is itself");
        s.scale = 0, s.scaling = qilin::host::Scaling::integer;
        check(billy::render_scale(s, 1080) == 2 && billy::render_scale(s, 1440) == 3 && billy::render_scale(s, 2160) == 4 &&
                  billy::render_scale(s, 400) == 1 && billy::render_scale(s, 9000) == 8,
              "auto with whole multiples: the multiple the picture is shown at, 1 to 8");
        check(billy::render_scale(s, 1440, 1280) == 2 && billy::render_scale(s, 1440, 2560, 16.0f / 9.0f) == 3 &&
                  billy::render_scale(s, 1440, 2558, 16.0f / 9.0f) == 2,
              "auto with whole multiples: a narrow window limits the multiple too");
    }
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[display]\nwindow_x = -32767\nwindow_y = center\n", s, e) && s.window_x == -32767 &&
                  s.window_y == billy::Settings::kWindowCentered && error_has("[display]\nwindow_x = 40000\n", "center or a whole number") &&
                  error_has("[display]\nwindow_y = -\n", "center or a whole number"),
              "where the window was");
        check(billy::parse_settings("[display]\nwindow = 1600x1200\n", s, e) && s.window_w == 1600 && s.window_h == 1200, "a window size");
        billy::Settings back;
        check(billy::parse_settings(billy::settings_text(s), back, e) && back.window_w == 1600 && back.window_h == 1200,
              "a window size is written back");
        billy::Settings plain;
        check(billy::parse_settings(billy::settings_text(plain), back, e) && back.window_w == 0 && back.window_h == 0 &&
                  billy::settings_text(plain).find("window = default") != std::string::npos,
              "no window size: default");
        for (const char* bad : {"1600", "x1200", "1600x", "16x12", "1600x1200x2", "+1600x1200", "99999x1200", "1600 1200"})
            check(!billy::parse_settings(std::string("[display]\nwindow = ") + bad + "\n", s, e), (std::string("a window size that isn't one: ") + bad).c_str());
    }
    {
        // The controller's extra buttons can be bound, and read back.
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[player1]\na = pad:P1, pad:Misc\nb = pad:P4, pad:Touchpad\n", s, e) &&
                  s.players[0].controls[billy::kCtlA].size() == 2 && s.players[0].controls[billy::kCtlA][0].pad == qilin::host::kPadP1 &&
                  s.players[0].controls[billy::kCtlA][1].pad == qilin::host::kPadMisc &&
                  s.players[0].controls[billy::kCtlB][0].pad == qilin::host::kPadP4 &&
                  s.players[0].controls[billy::kCtlB][1].pad == qilin::host::kPadTouchpad,
              ("back paddles, Share and the touchpad bind (" + e + ")").c_str());
        billy::Settings back;
        check(billy::parse_settings(billy::settings_text(s), back, e) &&
                  back.players[0].controls[billy::kCtlA] == s.players[0].controls[billy::kCtlA] &&
                  back.players[0].controls[billy::kCtlB] == s.players[0].controls[billy::kCtlB],
              "back paddles, Share and the touchpad are written back");
    }
    {
        billy::Settings s;
        std::string e;
        check(!billy::default_settings().texture_dump && billy::default_settings().texture_load &&
                  billy::parse_settings("[display]\ntexture_dump = true\ntexture_load = false\n", s, e) && s.texture_dump && !s.texture_load &&
                  error_has("[display]\ntexture_dump = yes\n", "texture_dump is true or false"),
              "texture packs: dumping off and loading on by default, both switches read");
    }
    {  // AMD FSR 3: off by default; each mode only where the scene it takes has twice the console's lines
        billy::Settings s;
        std::string e;
        check(billy::Settings{}.fsr3 == billy::Fsr3::off && !billy::Settings{}.fsr3_frame_generation, "FSR 3 is off by default");
        check(billy::parse_settings("[display]\nfsr3 = quality\nfsr3_frame_generation = true\n", s, e) && s.fsr3 == billy::Fsr3::quality &&
                  s.fsr3_frame_generation && billy::settings_text(s).find("\nfsr3 = quality\n") != std::string::npos,
              "fsr3 and fsr3_frame_generation are read and written back");
        check(error_has("[display]\nfsr3 = ultra\n", "fsr3"), "an FSR 3 mode that isn't one");
        check(billy::fsr3_min_scale(billy::Fsr3::native) == 2 && billy::fsr3_min_scale(billy::Fsr3::quality) == 3 &&
                  billy::fsr3_min_scale(billy::Fsr3::balanced) == 4 && billy::fsr3_min_scale(billy::Fsr3::performance) == 4,
              "FSR 3's modes need render resolution 2x (native), 3x (quality), 4x (balanced, performance)");
        check(billy::fsr3_in_effect(s, 2) == billy::Fsr3::off && billy::fsr3_in_effect(s, 3) == billy::Fsr3::quality,
              "below its render resolution a mode isn't in effect (MSAA is used)");
        check(billy::fsr3_ratio(billy::Fsr3::off) == 0.0f && billy::fsr3_ratio(billy::Fsr3::native) == 1.0f &&
                  billy::fsr3_ratio(billy::Fsr3::performance) == 2.0f,
              "FSR 3's ratios");
    }
    {
        billy::Settings s;
        std::string e;
        const bool ok = billy::parse_settings("[display]\npreset = desktop\nanisotropy = 4\n", s, e);
        check(ok && s.scale == 0 && s.anisotropy == 4, "a preset, then a key that overrides it");
        check(!billy::parse_settings("[display]\npreset = huge\n", s, e) && e.find("presets are") != std::string::npos,
              "an unknown preset");
        check(error_has("[display]\nanisotropy = 3\n", "1, 2, 4, 8 or 16") && error_has("[display]\nanisotropy = 32\n", "from 1 to 16"),
              "anisotropy is a power of two up to 16");
        check(s.msaa == 4 && billy::Settings{}.msaa == 1, "multisampling: off by default, 4x in the desktop preset");
        check(billy::parse_settings("[display]\nmsaa = off\n", s, e) && s.msaa == 1 && billy::parse_settings("[display]\nmsaa = 2\n", s, e) &&
                  s.msaa == 2 && billy::settings_text(s).find("\nmsaa = 2\n") != std::string::npos &&
                  billy::settings_text(billy::Settings{}).find("\nmsaa = off\n") != std::string::npos,
              "msaa: off, 2, 4 or 8, written back as read");
        check(error_has("[display]\nmsaa = 3\n", "msaa is off, 2, 4 or 8") && error_has("[display]\nmsaa = 16\n", "msaa is off, 2, 4 or 8"),
              "msaa that isn't off or a power of two up to 8");
        billy::Settings o, l, t;
        std::string eo;
        check(billy::parse_settings("[display]\npreset = original\n", o, eo) && !o.true_color && o.scale == 1 &&
                  billy::parse_settings("[display]\npreset = low-end\n", l, eo) && l.true_color &&
                  billy::parse_settings("[display]\npreset = original\ntrue_color = true\n", t, eo) && t.true_color && s.true_color,
              "true colour: off in the original preset alone, and a key of its own");
        check(billy::parse_settings("[display]\nsmaa = true\nfsr = true\npreset = original\n", o, eo) && !o.smaa && !o.fsr &&
                  billy::parse_settings("[display]\npreset = original\nsmaa = true\n", o, eo) && o.smaa,
              "the original preset turns SMAA and FSR off; a key after it turns one on");
        check(billy::parse_settings("[display]\naspect = 16:9\nframe_rate = display\npreset = original\n", o, eo) &&
                  o.aspect_w == 4 && o.aspect_h == 3 && o.frame_rate == billy::FrameRate::original &&
                  billy::parse_settings("[display]\npreset = low-end\n", l, eo) && l.aspect_w == 0 &&
                  l.frame_rate == billy::FrameRate::original && l.look == host::Look::plain,
              "the original preset is 4:3 at the console's frame rate; low-end leaves the shape alone, not the rate");
        // What each preset gives the renderer and the display, from settings that asked for more.
        const std::string more = "[display]\nrender_resolution = 4\nanisotropy = 16\nsmaa = true\nfsr = true\naspect = 21:9\n"
                                 "frame_rate = unlimited\nvsync = false\n";
        check(billy::parse_settings(more + "preset = original\n", o, eo) && billy::render_scale(o, 2160) == 1 && o.anisotropy == 1 &&
                  o.vsync && billy::aspect_ratio(o, 21.0f / 9.0f) == 4.0f / 3.0f && !billy::picture_of(o).smaa && !billy::picture_of(o).fsr,
              "original on a 4K 21:9 screen: drawn at 1x, 4:3, unfiltered, with vsync");
        check(billy::parse_settings(more + "preset = low-end\n", l, eo) && billy::render_scale(l, 2160) == 1 && l.anisotropy == 1 &&
                  l.vsync && !l.smaa && !l.fsr && l.aspect_w == 21 && l.aspect_h == 9 && l.frame_rate == billy::FrameRate::original &&
                  billy::picture_of(l).look == host::Look::plain,
              "low-end: the native resolution (1x, never less), no extra passes, the game's frame rate; the shape kept");
        billy::Settings k;
        check(billy::parse_settings(more + "preset = desktop\n", k, eo) && billy::render_scale(k, 1080) == 3 && billy::render_scale(k, 480) == 1 &&
                  k.anisotropy == 16 && k.smaa && k.frame_rate == billy::FrameRate::unlimited,
              "desktop: the window's resolution (1080 lines: 3x), 16x filtering; what it doesn't set is kept");
        for (const char* p : {"original", "low-end", "desktop"}) {
            billy::Settings a = billy::default_settings(), back;
            check(billy::parse_settings(std::string("[display]\npreset = ") + p + "\n", a, eo), "loads a legacy preset");
            check(billy::parse_settings(billy::settings_text(a), back, eo) && same(back, a),
                  (std::string("the ") + p + " preset reads back as written").c_str());
        }
    }
    {
        // The picture's shape.
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[display]\naspect = 16:9\nhud = middle\n", s, e) && s.aspect_w == 16 && s.aspect_h == 9 &&
                  s.hud == billy::Hud::middle,
              "an aspect ratio and the HUD's place");
        check(billy::aspect_ratio(s, 2.0f) > 1.777f && billy::aspect_ratio(s, 2.0f) < 1.778f, "a set shape is itself");
        check(billy::parse_settings("[display]\naspect = AUTO\n", s, e) && s.aspect_w == 0 && s.aspect_h == 0, "auto");
        check(billy::aspect_ratio(s, 16.0f / 9.0f) > 1.777f && billy::aspect_ratio(s, 1.25f) > 1.333f && billy::aspect_ratio(s, 1.25f) < 1.334f &&
                  billy::aspect_ratio(s, 6.0f) == 4.0f,
              "auto is the screen's shape, no narrower than 4:3 and no wider than 4:1");
        check(billy::parse_settings("[display]\naspect = 4:3\n", s, e) && billy::parse_settings("[display]\naspect = 64:27\n", s, e) &&
                  billy::parse_settings("[display]\naspect = 32:9\n", s, e) && billy::parse_settings("[display]\naspect = 4:1\n", s, e) &&
                  billy::parse_settings("[display]\naspect = 2560:1080\n", s, e),
              "4:3 to 4:1, by any whole numbers");
        for (const char* bad : {"5:4", "1:1", "9:16", "5:1", "16:0", "0:9", "16", "16:", ":9", "16:9:1", "16x9", "1.78:1", "-16:9", "16:99999", "wide"})
            check(error_has(std::string("[display]\naspect = ") + bad + "\n", "aspect is auto or width:height"), "a shape that isn't one is refused");
        check(error_has("[display]\nhud = centre\n", "hud is edges, middle or stretched"), "an unknown HUD place");
    }
    {
        // The HUD moved in from the screen's edges.
        billy::Settings s;
        std::string e;
        float across = 1, down = 1;
        billy::hud_insets(s, across, down);
        check(s.hud_placement == billy::HudPlacement::original && s.hud_inset_x == 0 && s.hud_inset_y == 0 && across == 0 && down == 0,
              "the HUD is where the game puts it by default");
        check(billy::parse_settings("[display]\nhud_placement = custom\nhud_inset_x = 5\nhud_inset_y = 25\n", s, e) &&
                  s.hud_placement == billy::HudPlacement::custom && s.hud_inset_x == 5 && s.hud_inset_y == 25,
              "a custom HUD placement and its insets");
        billy::hud_insets(s, across, down);
        check(across > 0.0499f && across < 0.0501f && down > 0.2499f && down < 0.2501f, "the insets as fractions of the picture");
        s.hud_placement = billy::HudPlacement::original;
        billy::hud_insets(s, across, down);
        check(across == 0 && down == 0, "the original placement moves nothing, whatever the insets");
        check(error_has("[display]\nhud_placement = moved\n", "hud_placement is original or custom"), "an unknown HUD placement");
        check(error_has("[display]\nhud_inset_x = 26\n", "hud_inset_x is a whole number from 0 to 25"), "an inset over 25%");
        check(error_has("[display]\nhud_inset_y = -1\n", "hud_inset_y is a whole number from 0 to 25"), "a negative inset");
    }
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[display]\nframe_rate = original\n", s, e) && s.frame_rate == billy::FrameRate::original &&
                  billy::parse_settings("[display]\nframe_rate = 60\n", s, e) && s.frame_rate == billy::FrameRate::sixty &&
                  billy::parse_settings("[display]\nframe_rate = Display\n", s, e) && s.frame_rate == billy::FrameRate::display &&
                  billy::parse_settings("[display]\nframe_rate = unlimited\nlow_latency = false\n", s, e) &&
                  s.frame_rate == billy::FrameRate::unlimited && !s.low_latency,
              "the frame rates, and low latency");
        check(error_has("[display]\nframe_rate = fast\n", "frame_rate is original, 60, display, unlimited or a number"), "a frame rate that isn't offered");
        check(error_has("[display]\nlow_latency = 1\n", "low_latency is true or false"), "low latency is a switch");
        check(error_has("[display]\nsmaa = on\n", "smaa is true or false") && error_has("[display]\nfsr = yes\n", "fsr is true or false"),
              "SMAA and FSR are switches");
        check(error_has("[display]\nsharpness = 101\n", "from 0 to 100") && error_has("[display]\nsharpness = sharp\n", "from 0 to 100"),
              "sharpness out of range");
        check(billy::parse_settings("[display]\nsmaa = true\nfsr = true\nsharpness = 0\n", s, e) && s.smaa && s.fsr && s.sharpness == 0,
              "SMAA, FSR and its sharpness");
        const host::Picture p = billy::picture_of(s);
        check(p.smaa && p.fsr && p.sharpness == 0.0f && p.low_latency == s.low_latency && p.vsync, "and the display is told");
    }
    check(error_has("[display]\nlook = vhs\n", "look is plain or crt"), "an unknown look");
    check(error_has("[display]\nscanlines = 101\n", "from 0 to 100") && error_has("[display]\nmask = 101\n", "from 0 to 100"),
          "scanlines and mask out of range");
    check(error_has("[display]\nscaling = zoom\n", "scaling is integer, fit or stretch"), "an unknown scaling");
    check(error_has("[display]\ninternal_scale = 2\n", "[display] has no 'internal_scale'"), "a key that isn't one is named");
    check(error_has("[display]\nvsync = true\nVSYNC = false\n", "set twice"), "duplicate scalar settings rejected");
    check(error_of("\xEF\xBB\xBF[display]\nrender_resolution = AUTO\n").empty(), "BOM and case-insensitive auto");

    // [sound]
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[sound]\nvolume = 65\nmute_unfocused = true\noutput = surround\ndevice = Speakers (USB Audio #2)\n", s, e) &&
                  s.volume == 65 && s.mute_unfocused && s.sound_output == host::SoundOutput::surround && s.sound_device == "Speakers (USB Audio",
              "volume, muting, output; without quotes a # starts a comment, in a value too");
        check(billy::parse_settings("[sound]\ndevice = \"Speakers (USB Audio #2)\"   # the second one\n[display]\nmonitor = \"  LG \"\"27\"\" #1 \"\n", s, e) &&
                  s.sound_device == "Speakers (USB Audio #2)" && s.monitor == "  LG \"27\" #1 ",
              "in double quotes a value keeps its #, its spaces, and a quote written twice");
        check(billy::parse_settings("[display]\ngpu = \"\"\nmonitor = \"plain\"\nvsync = \"false\" # quoted anything\n[player2]\na = \"key:#, pad:B\"\n", s, e) &&
                  s.gpu.empty() && s.monitor == "plain" && !s.vsync && s.players[1].controls[billy::kCtlA].size() == 2 &&
                  s.players[1].controls[billy::kCtlA][0].key == "#",
              "any value may be quoted: an empty one, a switch, a list with the # key");
        check(billy::parse_settings("# device = \"x\n[sound] # volume = 3\n  # [display]\nvolume = 7 # = \"\n", s, e) && s.volume == 7,
              "comments with quotes and equals signs in them are comments");
        check(billy::parse_settings("[sound]\noutput = device\n", s, e) && s.sound_output == host::SoundOutput::device &&
                  billy::parse_settings("[sound]\noutput = stereo\n", s, e) && s.sound_output == host::SoundOutput::stereo,
              "the other outputs");
    }
    check(error_has("[sound]\nvolume = 101\n", "from 0 to 100") && error_has("[sound]\nvolume = loud\n", "from 0 to 100"), "volume range");
    check(error_has("[sound]\noutput = 7.1\n", "output is stereo, surround or device"), "an unknown output");
    check(error_has("[sound]\nmute_unfocused = sometimes\n", "true or false"), "muting is a switch");
    check(error_has("[sound]\nbalance = -101\n", "-100") && error_has("[sound]\nbalance = left\n", "-100"), "a balance out of its range");
    check(error_has("[display]\nbrightness = 40\n", "from 50 to 150") && error_has("[display]\ncolour_aid = red\n", "protan"), "the picture's colours out of their ranges");
    {
        billy::Settings s = d;
        billy::balanced_picture(s);
        check(s.scale == 2 && s.msaa == 2 && s.anisotropy == 4 && s.frame_rate == billy::FrameRate::display, "the balanced preset");
        s.brightness = 120, s.colour_aid = 1;
        billy::set_original_display(s, true);
        const bool original = s.brightness == 100 && s.colour_aid == 1;
        billy::set_original_display(s, false);
        check(original && s.brightness == 120, "Original shows the game's own colours, the aid kept");
        billy::least_delay(s);
        check(!s.vsync && s.interpolation_delay == 0 && s.scale == 2, "least delay leaves how the picture is drawn");
    }
    check(error_has("[sound]\nbass = 3\n", "[sound] has no 'bass'"), "an unknown sound setting");
    {
        billy::Settings s;
        std::string e;
        check(s.sound_latency_ms == 40 && billy::parse_settings("[sound]\nlatency = 12\n", s, e) && s.sound_latency_ms == 12,
              "sound latency: 40 ms by default (as before the setting), any from 10");
        check(!s.sound_exclusive && billy::parse_settings("[sound]\nexclusive = true\n", s, e) && s.sound_exclusive,
              "exclusive sound: off by default, a switch");
    }
    check(error_has("[sound]\nlatency = 9\n", "from 10 to 200") && error_has("[sound]\nlatency = 201\n", "from 10 to 200"), "sound latency's range");
    check(error_of("[sound]\ndevice = \"Speakers #2\n").rfind("line 2: a value that opens with a quote needs its closing quote", 0) == 0 &&
              error_has("[sound]\ndevice = \"a\"\"\n", "closing quote"),
          "a quote left open is an error, not a guess");
    check(error_has("[sound]\ndevice = \"Speakers\" 2\n", "unexpected text after the closing quote"), "text after a closing quote");

    // [controls]
    check(error_has("[controls]\nstick_threshold = 0\n", "from 5 to 95") && error_has("[controls]\ntrigger_threshold = 96\n", "from 5 to 95"),
          "threshold ranges");
    check(error_has("[controls]\nstick_deadzone = 51\n", "from 0 to 50") && error_has("[controls]\nrumble_strength = 101\n", "from 0 to 100"),
          "dead zone and rumble strength ranges");
    {
        // The phone's own motor: off, also for a file from before the switch, until it is ticked.
        billy::Settings s, back;
        std::string e;
        check(!s.phone_rumble && billy::parse_settings("[controls]\nrumble_strength = 60\n[player1]\nrumble = true\n", s, e) && !s.phone_rumble,
              "the phone's own rumble is off by default and in an older file");
        check(billy::parse_settings("[controls]\nphone_rumble = true\n", s, e) && s.phone_rumble &&
                  billy::parse_settings(billy::settings_text(s), back, e) && back.phone_rumble,
              "switched on, it is kept");
        check(error_has("[controls]\nphone_rumble = maybe\n", "phone_rumble is true or false"), "and is true or false");
    }
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[controls]\nstick_deadzone = 0\nstick_threshold = 20\ntrigger_threshold = 95\nrumble_strength = 0\n", s, e) &&
                  s.stick_deadzone == 0 && s.stick_threshold == 20 && s.trigger_threshold == 95 && s.rumble_strength == 0,
              "and their ends");
    }

    // [console]
    {
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[console]\nlanguage = English\nsound = mono\n", s, e) && s.language == 0 && s.sound == 0,
              "the console's settings");
    }
    {
        // The European disc's languages: the file is shared between the releases (a disc without
        // the one chosen reads its own: os.cpp's set_console).
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[console]\nlanguage = german\npal60 = true\n", s, e) && s.language == 1 && s.eu_rgb60,
              "a European language and the 60 Hz mode");
    }
    check(error_has("[console]\nlanguage = dutch\n", "language is english, german"), "a language no disc has");
    check(error_has("[console]\nlanguage = 1\n", "language is english, german"), "nor a number for one");
    {
        // The disc drive's speed: the console's unless asked, only those the menu offers, and each written as it is read.
        billy::Settings s, back;
        std::string e;
        check(s.disc_speed == 1 && error_has("[console]\ndisc_speed = 3x\n", "disc_speed is console, 2x") && error_has("[console]\ndisc_speed = -1\n", "disc_speed is console"),
              "the disc's speed: the console's, and no speed the menu hasn't");
        for (const unsigned speed : {1u, 2u, 4u, 8u, 0u}) {
            s.disc_speed = speed;
            check(billy::parse_settings(billy::settings_text(s), back, e) && back.disc_speed == speed, "each disc speed comes back from the file");
        }
    }
    check(error_has("[console]\nsound = surround\n", "sound is mono or stereo"), "the console's sound is mono or stereo");
    {
        // Progressive scan is always on (vi.cpp): an earlier version's keys for it are read past,
        // whatever they say, and not written again.
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[console]\nprogressive = false\ncomponent_cable = no\nask_progressive = 1\nsound = mono\n", s, e) &&
                  s.sound == 0,
              "the old progressive-scan keys are read past");
        const std::string text = billy::settings_text(s);
        check(text.find("progressive =") == std::string::npos && text.find("component_cable") == std::string::npos &&
                  text.find("ask_progressive") == std::string::npos,
              "and not written again");
    }
    {
        // frame_rate: the words, "60", or a number of pictures a second from 31 to 1000.
        billy::Settings s, back;
        std::string e;
        check(billy::parse_settings("[display]\nframe_rate = 60\n", s, e) && s.frame_rate == billy::FrameRate::sixty, "frame_rate 60 is the game's own");
        check(billy::parse_settings("[display]\nframe_rate = 144\n", s, e) && s.frame_rate == billy::FrameRate::custom &&
                  s.frame_rate_hz == 144 && billy::parse_settings(billy::settings_text(s), back, e) && same(s, back) &&
                  billy::settings_text(s).find("\nframe_rate = 144\n") != std::string::npos,
              "a number of pictures a second reads, and reads back as written");
        check(billy::parse_settings("[display]\nframe_rate = 31\n", s, e) && s.frame_rate_hz == 31 &&
                  billy::parse_settings("[display]\nframe_rate = 1000\n", s, e) && s.frame_rate_hz == 1000,
              "custom frame rates from 31 to 1000");
        check(billy::parse_settings("[display]\nframe_rate = unlimited\n", s, e) && s.frame_rate == billy::FrameRate::unlimited,
              "frame_rate's words still read");
    }
    {
        billy::Settings s, back;
        std::string e;
        check(d.interpolation_delay == 100, "pictures between frames trail the newest by a whole frame by default");
        check(billy::parse_settings("[display]\ninterpolation_delay = 25\n", s, e) && s.interpolation_delay == 25 &&
                  billy::parse_settings(billy::settings_text(s), back, e) && back.interpolation_delay == 25,
              "interpolation_delay reads and reads back as written");
        check(error_has("[display]\ninterpolation_delay = 101\n", "from 0 to 100"), "interpolation_delay is a percentage");
    }
    {
        billy::Settings s, back;
        std::string e;
        check(d.lod_bias == 0 && billy::settings_text(d).find("\ntexture_lod_bias = 0\n") != std::string::npos, "no LOD bias by default");
        check(billy::parse_settings("[display]\ntexture_lod_bias = -0.75\n", s, e) && s.lod_bias == -3 &&
                  billy::parse_settings(billy::settings_text(s), back, e) && back.lod_bias == -3 &&
                  billy::settings_text(s).find("\ntexture_lod_bias = -0.75\n") != std::string::npos,
              "texture_lod_bias reads in quarters, and reads back as written");
        check(billy::parse_settings("[display]\ntexture_lod_bias = 2\n", s, e) && s.lod_bias == 8, "a whole number of levels");
        for (const char* bad : {"0.3", "2.25", "-3", "x", "nan", ""})
            check(error_has(std::string("[display]\ntexture_lod_bias = ") + bad + "\n", "in quarters"), "a LOD bias out of range or between quarters");
    }
    for (const char* bad : {"30", "1001", "0", "12a", "-50"})
        check(error_has(std::string("[display]\nframe_rate = ") + bad + "\n", "from 31 to 1000"), "a frame rate out of range or not a number");
    {
        // The reset button: a list of inputs, as a player's control.
        billy::Settings s;
        std::string e;
        check(billy::parse_settings("[controls]\nreset = key:Backspace, pad:Back\n", s, e) && s.reset.size() == 2 &&
                  s.reset[0] == Binding{Binding::kKey, 0, "Backspace"} && s.reset[1] == Binding{Binding::kPad, host::kPadBack, {}},
              "the reset button takes a key and a pad's button");
        check(billy::parse_settings("[controls]\nreset =\n", s, e) && s.reset.empty(), "an empty list leaves it unbound");
        check(error_has("[controls]\nreset = key:F1\n", "kept for the program"), "not on a key the program keeps");
        check(error_has("[controls]\nreset = pad:Select\n", "isn't a pad input"), "an unknown pad input is named");
        check(error_has("[controls]\nreset = Backspace\n", "isn't an input"), "an input needs its kind");
        billy::Settings back;
        check(billy::parse_settings(billy::settings_text(s), back, e) && back.reset.empty(), "unbound reads back unbound");
    }
    check(error_has("[console]\nwidescreen = true\n", "[console] has no 'widescreen'"), "the GameCube has no widescreen setting");

    // The file's shape.
    check(error_of("scale = 2\n").rfind("line 1: 'scale' comes before any [section]", 0) == 0, "a setting outside a section");
    check(error_of("[audio]\n").rfind("line 1: there's no section [audio]", 0) == 0, "an unknown section");
    check(error_has("[display\n", "a section is written [name]"), "a section left open");
    check(error_has("[display]\nmenu_scale = 70\n", "menu_scale"), "a menu too small to read");
    check(error_has("[display]\nmenu_language = klingon\n", "menu_language"), "a language the menu doesn't have");
    {
        billy::Settings s = d;
        billy::picture_preset(s, true);
        check(s.msaa == 4 && s.anisotropy == 16 && s.scale == 0, "the desktop preset");
        billy::picture_preset(s, false);
        check(s.msaa == 1 && s.scale == 1 && s.aspect_w == 4 && s.frame_rate == billy::FrameRate::original, "the low-end one");
        s.sharpness = 3, s.interpolation_delay = 4, s.match_refresh = false, s.scanlines = 1;
        billy::picture_defaults(s);
        check(same(s, d), "the picture back to the defaults");
        s.fullscreen = true, s.menu_scale = 150, s.menu_language = 3;
        billy::picture_defaults(s);
        check(s.fullscreen && s.menu_scale == 150 && s.menu_language == 3, "but not the window or the menu's size and language");
    }
    check(error_has("[display]\nfullscreen\n", "expected name = value"), "a line that isn't a setting");
    {
        billy::Settings s = d;
        s.window_w = 1280, s.window_h = 800, s.window_x = -1200, s.window_y = 40, s.window_maximized = true;
        s.pause_unfocused = true, s.pause_asleep = false, s.pause_on_disconnect = true;
        s.fullscreen = true, s.monitor = "\"Odd\" #1 monitor ", s.aspect_w = 64, s.aspect_h = 27, s.hud = billy::Hud::stretched;
        s.hud_placement = billy::HudPlacement::custom, s.hud_inset_x = 7, s.hud_inset_y = 9;
        s.scaling = host::Scaling::integer, s.smooth = false, s.smaa = true, s.fsr = true, s.sharpness = 35, s.look = host::Look::crt;
        s.fsr3 = billy::Fsr3::balanced, s.fsr3_frame_generation = true;
        s.scanlines = 80, s.mask = 0, s.scale = 5, s.anisotropy = 8, s.draw_distance = 16, s.msaa = 8, s.true_color = false, s.vsync = false;
        s.frame_rate = billy::FrameRate::unlimited, s.low_latency = false, s.gpu = "AMD Radeon RX 6600", s.performance_overlay = true, s.menu_scale = 150, s.menu_language = 4;
        s.match_refresh = false, s.variable_refresh = true;
        s.texture_dump = true, s.texture_load = false;
        s.muted = s.mono = s.night = true, s.balance = -35, s.mute = {{Binding::kKey, 0, "M"}, {Binding::kPad, host::kPadL3, {}}};
        s.brightness = 50, s.contrast = 150, s.gamma = 200, s.saturation = 0, s.colour_aid = 3, s.colour_aid_strength = 40;
        s.volume = 65, s.mute_unfocused = true, s.sound_output = host::SoundOutput::device, s.sound_device = "Speakers (Realtek Audio) #2"; s.sound_latency_ms = 15, s.sound_exclusive = true;
        s.stick_deadzone = 5, s.stick_threshold = 20, s.trigger_threshold = 30, s.rumble_strength = 45, s.phone_rumble = true;
        s.lod_bias = -3; s.interpolation_delay = 25;
        for (unsigned p = 0; p < billy::kPlayers; ++p) {  // every control of every player away from its default
            s.players[p].rumble = false;
            for (unsigned c = 0; c < billy::kControlCount; ++c) s.players[p].controls[c] = {{Binding::kKey, 0, "Keypad " + std::to_string(100 * p + c)}};
        }
        s.players[2].controller = "guid:n:70616433:0";
        s.players[0].controller = "guid:n:70616431:0", s.players[1].controller = "guid:n:70616432:0", s.players[3].controller = "none";
        s.players[2].rumble = false;
        s.players[0].controls[billy::kCtlR] = {{Binding::kPad, host::kPadRB, {}}, {Binding::kKey, 0, "Left Shift"}};
        s.players[3].controls[billy::kCtlCUp] = {{Binding::kMouse, 0, {}}, {Binding::kPad, host::kPadRSDown, {}}, {Binding::kKey, 0, "#"}};
        s.players[3].controller = "guid:n:23#:0", s.gpu = " #GPU";
        s.players[2].controls[billy::kCtlStart].clear();
        s.sound = 0, s.language = 3, s.eu_rgb60 = true, s.disc_speed = 0;
        s.reset = {{Binding::kKey, 0, "Right Ctrl"}, {Binding::kPad, host::kPadGuide, {}}, {Binding::kMouse, 0, {}}};
        billy::Settings back;
        std::string e;
        check(billy::parse_settings(billy::settings_text(s), back, e) && same(back, s), "every setting reads back as written");
        // ... every one: each key the file has is written otherwise for s than for the defaults (a key
        // added to the file and not to s above would read back unchecked).
        const auto keys = [](const std::string& text) {
            std::map<std::string, std::string> out;
            std::string section;
            std::istringstream in(text);
            for (std::string l; std::getline(in, l);) {
                if (l.empty() || l[0] == '#') continue;
                if (l[0] == '[') section = l;
                else if (const size_t eq = l.find(" ="); eq != std::string::npos) out[section + l.substr(0, eq)] = l.substr(eq);
            }
            return out;
        };
        const auto written = keys(billy::settings_text(s)), defaults = keys(billy::settings_text(d));
        std::string unchanged;
        for (const auto& [key, value] : defaults)
            if (!written.contains(key) || written.at(key) == value) unchanged += " " + key;
        check(!defaults.empty() && unchanged.empty(), ("every key of the file is in that check (unchanged:" + unchanged + ")").c_str());
        check(billy::settings_text(back) == billy::settings_text(s), "and every one is written back as it was read");
    }
    {
        // Names from drivers can end in a tab: quoted, so reading doesn't trim it (found by fuzzing
        // Mario Kart: Double Dash!! QilinRecomp's parser, which this one was).
        billy::Settings s = billy::default_settings(), back;
        s.sound_device = "\tUSB Audio\t", s.monitor = "Dell\v";
        std::string e;
        check(billy::parse_settings(billy::settings_text(s), back, e) && back.sound_device == s.sound_device && back.monitor == s.monitor,
              "white space other than a space at a name's ends reads back");
    }
    {
        // A rejected line leaves nothing behind: reading on past it, the setting is the default's.
        std::vector<std::string> errors;
        const billy::Settings s = billy::parse_settings_keeping_going("[display]\nanisotropy = 3\nmsaa = 3\n[player1]\na = key:Q, pad:Nope\n", errors);
        check(errors.size() == 3 && s.anisotropy == d.anisotropy && s.msaa == d.msaa &&
                  s.players[0].controls[billy::kCtlA] == d.players[0].controls[billy::kCtlA],
              "a value read and then refused isn't kept, nor half a list of inputs");
    }
    {
        // The data folder's file: written with the defaults, then kept.
        // (Named outside the code page, as a Japanese or accented user name makes
        // %LOCALAPPDATA%; this test has no UTF-8 manifest.)
        std::filesystem::path dir = std::filesystem::temp_directory_path() / u8"billy_settings_test_設定_Ærø";
        dir += "-" + std::to_string(std::random_device{}());  // this run's own: runs at once can't share it
        qilin::host::file_writes().wait();
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const billy::Settings s = billy::load_settings(dir);
        check(same(s, d) && std::filesystem::exists(dir / "billy.ini"), "a missing billy.ini is written with the defaults");
        billy::Settings changed = s;
        changed.look = host::Look::crt;
        changed.players[1].controls[billy::kCtlA] = {{Binding::kKey, 0, "Q"}};
        const billy::Settings again = billy::save_settings(dir, changed) ? billy::load_settings(dir) : s;
        {   // The last good copy, for a file a power cut emptied; a file the player removed is still the defaults.
            const auto waited = [] { qilin::host::file_writes().wait(); };
            const auto same_text = [](const billy::Settings& a, const billy::Settings& b) { return billy::settings_text(a) == billy::settings_text(b); };
            waited();
            check(std::filesystem::exists(dir / "billy.ini.good"), "a file that read whole is kept as the last good one");
            const std::string whole = billy::settings_text(changed);
            const std::string holed = whole.substr(0, 4096) + std::string(whole.size() - 4096, '\0'), cut = whole.substr(0, whole.find("[player1]") - 7);
            for (const std::string& left : {std::string(), std::string(4096, '\0'), std::string("\r\n"), holed, cut}) {
                check(qilin::rt::write_file_atomically(dir / "billy.ini", left), "an emptied file");
                std::vector<std::string> told;
                check(same_text(billy::load_settings(dir, &told), changed) && told.size() == 1 && same_text(billy::load_settings(dir), changed),
                      "an emptied or cut billy.ini is read from its last good copy, and written back");
                waited();
            }
        }
        check(again.look == host::Look::crt && same(again, changed), "saving, then loading, keeps a change");
        check(!std::filesystem::exists(dir / "billy.ini.tmp"), "the temporary file is gone");
        check(s.first_start && !again.first_start, "the start that writes the file is the first, the next isn't");
        check(billy::settings_changed_text(d) == "none" && billy::settings_changed_text(changed).find("look = crt") != std::string::npos,
              "what a player changed is named for a report, and nothing else");
        {
            // Edited by the player while the game runs, then saved by the game: the edit is kept beside it.
            const auto aside = dir / "billy.ini.edited";
            check(!std::filesystem::exists(aside), "the game's own saves leave no copy");
            { std::ofstream(dir / "billy.ini", std::ios::binary | std::ios::app) << "# mine\n"; }
            check(billy::save_settings(dir, changed), "saved over an edited file");
            std::ifstream kept(aside, std::ios::binary);
            const std::string bytes{std::istreambuf_iterator<char>(kept), {}};
            check(bytes.ends_with("# mine\n"), "the edited file is kept as billy.ini.edited");
        }
        {
            const auto legacy_stage = dir / "billy.ini.tmp";
            { std::ofstream(legacy_stage, std::ios::binary) << "another writer"; }
            const bool saved = billy::save_settings(dir, changed);
            {
                std::ifstream staged(legacy_stage, std::ios::binary);
                const std::string bytes{std::istreambuf_iterator<char>(staged), {}};
                check(saved && bytes == "another writer", "a settings save leaves another writer's staging file untouched");
            }
            std::filesystem::remove(legacy_stage);

            const auto old_temporary = dir / "billy.ini.tmp";
            std::filesystem::create_directory(old_temporary);
            check(billy::save_settings(dir, changed) && std::filesystem::is_directory(old_temporary),
                  "saving uses a fresh temporary without consuming an existing .tmp path");
            std::filesystem::remove(old_temporary);
        }
        {
            // billy.ini held for a moment while it's replaced (a virus scanner or the search indexer reading
            // it, as they do a file just written; the C runtime's open doesn't share deletion, as theirs
            // don't): the save waits for it. (It failed at once.)
            auto held = std::make_unique<std::ifstream>(dir / "billy.ini", std::ios::binary);
            check(held->is_open(), "billy.ini is opened as a scanner would");
            std::thread release([&held] {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                held.reset();
            });
            billy::Settings held_change = changed;
            held_change.volume = 37;
            const bool saved = billy::save_settings(dir, held_change);
            release.join();
            check(saved && billy::load_settings(dir).volume == 37 && !std::filesystem::exists(dir / "billy.ini.tmp"),
                  "a save over billy.ini held for a moment waits for it and is written");
            check(billy::save_settings(dir, changed), "(and the change before it is written back)");
        }
        // A folder nothing can be written in (here: "inside" a file): the defaults, and the game goes on.
        { std::ofstream(dir / "not-a-folder") << "x"; }
        const billy::Settings unwritable = billy::load_settings(dir / "not-a-folder");
        check(same(unwritable, d), "a folder that can't be written: the defaults, without stopping");
        check(!billy::save_settings(dir / "not-a-folder", changed), "and saving there says it failed");
        // A file with mistakes: the game starts, the good lines kept, the bad ones at their defaults.
        const std::string broken = "[display]\nlook = crt\nvsync = maybe\nanisotropy = 3\n[nonsense]\nvolume = 3\n[sound]\nvolume = 40\n"
                                   "[player1]\na = key:Q, pad:Nope\nb = key:W\n[player2]\ncontroller = same\n[player3]\ncontroller = same\n";
        { std::ofstream(dir / "billy.ini", std::ios::binary) << broken; }
        std::vector<std::string> problems;
        const billy::Settings kept = billy::load_settings(dir, &problems);
        check(kept.look == host::Look::crt && kept.vsync == d.vsync && kept.anisotropy == d.anisotropy && kept.volume == 40 &&
                  kept.players[0].controls[billy::kCtlA] == d.players[0].controls[billy::kCtlA] &&
                  kept.players[0].controls[billy::kCtlB] == std::vector<Binding>{{Binding::kKey, 0, "W"}} &&
                  kept.players[1].controller == "same" && kept.players[2].controller.empty(),
              "a file with mistakes keeps every line that reads; the others (and a whole unknown section) are the defaults");
        check(!problems.empty() && problems[0].find("5 lines") != std::string::npos, "and the problems are told: five of them");
        check(std::filesystem::exists(dir / "billy.ini.bad") && [&] {
                  std::ifstream in(dir / "billy.ini.bad", std::ios::binary);
                  return std::string(std::istreambuf_iterator<char>(in), {}) == broken;
              }(),
              "the file as it was is kept as billy.ini.bad");
        std::string e;
        billy::Settings reread;
        check([&] {
                  std::ifstream in(dir / "billy.ini", std::ios::binary);
                  return billy::parse_settings(std::string(std::istreambuf_iterator<char>(in), {}), reread, e) && same(reread, kept);
              }(),
              "and billy.ini is written back clean");
        {
            // Values with the units the menu shows them in ("80%", "4x", "40 ms") read; a wrong unit doesn't.
            billy::Settings units;
            std::string why;
            check(billy::parse_settings("[display]\nanisotropy = 4x\nmsaa = 2x\nrender_resolution = 3x\nsharpness = 70 %\n"
                                        "[sound]\nvolume = 80%\nlatency = 40 ms\n",
                                        units, why) &&
                      units.anisotropy == 4 && units.msaa == 2 && units.scale == 3 && units.sharpness == 70 && units.volume == 80 &&
                      units.sound_latency_ms == 40,
                  "values with the menu's units read");
            check(!billy::parse_settings("[sound]\nvolume = 80x\n", units, why) && !billy::parse_settings("[display]\nanisotropy = 4%\n", units, why) &&
                      !billy::parse_settings("[sound]\nvolume = %\n", units, why),
                  "a wrong unit, or a unit alone, doesn't");
        }
        {
            // Saved by Notepad as "Unicode" (UTF-16, either byte order, with its mark), or with CR alone
            // between lines: read as the same settings, not every line refused and the defaults written.
            const std::string plain = "[display]\r\nlook = crt\r\n[sound]\r\nvolume = 40\r\n# \xC3\x84 comment\r\n";
            const auto utf16 = [&](bool big) {
                std::string out = big ? std::string("\xFE\xFF") : std::string("\xFF\xFE");
                const std::u16string wide = u"[display]\r\nlook = crt\r\n[sound]\r\nvolume = 40\r\n# \u00C4 comment\r\n";
                for (const char16_t c : wide) {
                    const char lo = static_cast<char>(c & 0xFF), hi = static_cast<char>(c >> 8);
                    out += big ? hi : lo;
                    out += big ? lo : hi;
                }
                return out;
            };
            check(billy::settings_text_from_file(utf16(false)) == billy::settings_text_from_file(plain) &&
                      billy::settings_text_from_file(utf16(true)) == billy::settings_text_from_file(plain),
                  "UTF-16 (either byte order) reads as the same text as UTF-8");
            check(billy::settings_text_from_file("a\rb\r\nc\r") == "a\nb\nc\n", "CR alone and CR LF both end a line");
            check(billy::settings_text_from_file(std::string("\xFF\xFE\x3D\xD8\x00\xDE", 6)) == "\xF0\x9F\x98\x80" &&
                      billy::settings_text_from_file(std::string("\xFF\xFE\x3D\xD8", 4)) == "\xEF\xBF\xBD",
                  "a surrogate pair is one character; half of one is U+FFFD");
            for (const std::string& file : {utf16(false), utf16(true), std::string("[display]\rlook = crt\r[sound]\rvolume = 40\r")}) {
                { std::ofstream(dir / "billy.ini", std::ios::binary) << file; }
                std::vector<std::string> encoding_problems;
                const billy::Settings read = billy::load_settings(dir, &encoding_problems);
                std::ifstream after(dir / "billy.ini", std::ios::binary);
                check(read.look == host::Look::crt && read.volume == 40 && encoding_problems.empty() &&
                          std::string(std::istreambuf_iterator<char>(after), {}) == file,
                      "billy.ini in UTF-16 or with CR line ends is read, and left as it is");
            }
        }
        qilin::host::file_writes().wait();
        std::filesystem::remove_all(dir);
    }
    {
        // A controller's face buttons by the letters printed on them (pad.hpp, face_buttons; given
        // south, east, west, north). SDL's buttons are by position only.
        using L = host::FaceLabel;
        using Faces = std::array<uint32_t, 4>;
        const Faces by_position{host::kPadA, host::kPadB, host::kPadX, host::kPadY};
        check(host::face_buttons({L::a, L::b, L::x, L::y}) == by_position, "an Xbox pad's buttons are by position");
        check(host::face_buttons({L::b, L::a, L::y, L::x}) == Faces{host::kPadX, host::kPadA, host::kPadY, host::kPadB},
              "a Switch controller's by their letters: B (south) is the GameCube's B, A (east) its A");
        check(host::face_buttons({L::a, L::x, L::b, L::y}) == by_position,
              "a GameCube controller's letters are where the defaults put them: by position, unchanged");
        check(host::face_buttons({L::other, L::other, L::other, L::other}) == by_position &&
                  host::face_buttons({L::unknown, L::unknown, L::unknown, L::unknown}) == by_position &&
                  host::face_buttons({L::a, L::b, L::x, L::unknown}) == by_position,
              "a PlayStation pad's shapes, or letters not known, are by position");
        check(host::face_buttons({L::b, L::a, L::a, L::x}) == by_position, "a letter twice: by position");
        // The defaults on a Switch controller: each GameCube letter on the button with that letter.
        billy::Settings s = billy::default_settings();
        billy::default_controls(s, 1);
        const auto& c = s.players[1].controls;
        const Faces sw = host::face_buttons({L::b, L::a, L::y, L::x});  // south, east, west, north
        const auto on = [&](billy::Control k, std::size_t face) { return !c[k].empty() && c[k][0].kind == Binding::kPad && c[k][0].pad == sw[face]; };
        check(on(billy::kCtlA, 1) && on(billy::kCtlB, 0) && on(billy::kCtlX, 3) && on(billy::kCtlY, 2),
              "the defaults put the GameCube's A on a Switch controller's A (east), B on B (south), X on X (north), Y on Y (west)");
    }
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
