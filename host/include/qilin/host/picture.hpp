// How the window shows the picture (display.hpp), apart from the display so
// the settings can name it without Vulkan's headers.
#pragma once

#include <cstddef>
#include <array>
#include <algorithm>
#include <cstdint>

namespace qilin::host {

// How the picture fills the window: whole multiples of the console's picture
// (the sharpest), the largest that keeps its shape, or the whole window.
enum class Scaling : uint8_t { integer, fit, stretch };
// What it's drawn through: as it is, or a CRT television's raster lines and
// phosphor stripes.
enum class Look : uint8_t { plain, crt };

// For players who see some colours alike: what red-weak (protan), green-weak (deutan) or blue-weak (tritan) eyes lose
// of the picture is moved into the colours they tell apart.
enum class ColourAid : uint8_t { none, protan, deutan, tritan };

struct Picture {
    Scaling scaling = Scaling::fit;
    bool smooth = true;       // bilinear; off: nearest pixel
    // Before the look (post.hpp): SMAA 1x anti-aliasing at the picture's own
    // size, then AMD FSR 1 (EASU, and RCAS at `sharpness`, 0..1) up to the
    // size it's shown at, where that is larger and the scaling isn't integer.
    bool smaa = false, fsr = false;
    float sharpness = 0.8f;
    Look look = Look::plain;
    float scanlines = 0.6f;   // CRT: how dark the gaps between raster lines are, 0..1
    float mask = 0.3f;        // CRT: the phosphor stripes' strength, 0..1
    bool vsync = true;        // at the display's refresh, no tearing; off: the lowest latency
    // With vsync, where the GPU can wait for a frame to reach the screen
    // (VK_KHR_present_wait): at most one frame waiting behind the one shown.
    bool low_latency = true;
    // Fullscreen on a display whose refresh isn't a whole multiple of 60 Hz
    // (75, 144, 165 Hz): switch to the highest mode at the same resolution
    // that is (120 Hz on a 144 Hz monitor), so every frame is shown alike.
    bool match_refresh = true;
    // A G-Sync, FreeSync or VRR display with it on in the driver: no mode
    // switch and no locking to the refresh; the display follows the game's
    // own rate. (No program can see the driver's setting, so it's a switch.)
    bool variable_refresh = false;
    // The player's own colours, in percent (100: as the game's; the settings menu over the picture stays as it is):
    // brightness 50-150, contrast 50-150, gamma 50-200 (above 100 lighter middle tones, black and white kept),
    // saturation 0-200, and the aid with its strength, 0-100.
    uint8_t brightness = 100, contrast = 100, gamma = 100, saturation = 100;
    ColourAid colour_aid = ColourAid::none;
    uint8_t colour_aid_strength = 100;
};

// The picture's colours as one step (shaders/grade.glsl): each result a mix of the three and an amount added, held
// to 0..1, then to a power.
struct Colours {
    std::array<std::array<float, 4>, 3> rows{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    float power = 1.0f;
    bool any = false;  // false: nothing to do
    bool operator==(const Colours&) const = default;
};
inline Colours colours_of(const Picture& p) {
    using Mat = std::array<std::array<float, 3>, 3>;
    Colours out;
    const auto percent = [](uint8_t v, int least, int most) { return float(std::clamp(int(v), least, most)) / 100.0f; };
    const float bright = percent(p.brightness, 50, 150), contrast = percent(p.contrast, 50, 150), gamma = percent(p.gamma, 50, 200);
    const float colour = percent(p.saturation, 0, 200), aid = p.colour_aid == ColourAid::none ? 0.0f : percent(p.colour_aid_strength, 0, 100);
    if (bright == 1 && contrast == 1 && gamma == 1 && colour == 1 && aid == 0) return out;
    const auto times = [](const Mat& a, const Mat& b) {
        Mat m{};
        for (size_t i = 0; i < 3; ++i)
            for (size_t j = 0; j < 3; ++j) m[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
        return m;
    };
    Mat m{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    if (aid > 0) {
        // How such eyes see it (Machado, Oliveira and Fernandes 2009, in full), and where what is lost goes
        // (Fidaner, Lin and Ozguven 2005). Each row of the first adds up to 1: greys stay grey.
        constexpr Mat kSeen[3] = {
            {{{0.152286f, 1.052583f, -0.204868f}, {0.114503f, 0.786281f, 0.099216f}, {-0.003882f, -0.048116f, 1.051998f}}},
            {{{0.367322f, 0.860646f, -0.227968f}, {0.280085f, 0.672501f, 0.047413f}, {-0.011820f, 0.042940f, 0.968881f}}},
            {{{1.255528f, -0.076749f, -0.178779f}, {-0.078411f, 0.930809f, 0.147602f}, {0.004733f, 0.691367f, 0.303900f}}}};
        constexpr Mat kFromRedGreen{{{0, 0, 0}, {0.7f, 1, 0}, {0.7f, 0, 1}}}, kFromBlue{{{1, 0, 0.7f}, {0, 1, 0.7f}, {0, 0, 0}}};
        const Mat& seen = kSeen[p.colour_aid == ColourAid::protan ? 0 : p.colour_aid == ColourAid::deutan ? 1 : 2];
        Mat lost{};
        for (size_t i = 0; i < 3; ++i)
            for (size_t j = 0; j < 3; ++j) lost[i][j] = (i == j ? 1.0f : 0.0f) - seen[i][j];
        const Mat moved = times(p.colour_aid == ColourAid::tritan ? kFromBlue : kFromRedGreen, lost);
        for (size_t i = 0; i < 3; ++i)
            for (size_t j = 0; j < 3; ++j) m[i][j] += aid * moved[i][j];
    }
    constexpr std::array<float, 3> kLuma{0.2126f, 0.7152f, 0.0722f};
    Mat s{};
    for (size_t i = 0; i < 3; ++i)
        for (size_t j = 0; j < 3; ++j) s[i][j] = (i == j ? colour : 0.0f) + (1.0f - colour) * kLuma[j];
    m = times(s, m);
    for (size_t i = 0; i < 3; ++i) {  // contrast about the middle grey, then brightness
        for (size_t j = 0; j < 3; ++j) out.rows[i][j] = m[i][j] * contrast * bright;
        out.rows[i][3] = 0.5f * (1.0f - contrast) * bright;
    }
    out.power = 1.0f / gamma;
    out.any = true;
    return out;
}

}  // namespace qilin::host
