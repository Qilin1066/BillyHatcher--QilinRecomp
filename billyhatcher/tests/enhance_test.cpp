#include <random>
#include <array>
// The widened picture without the game (enhance.cpp, hud.cpp): the aspect the
// perspective setter's wrapper passes on, which frames are shown wide, cameras
// narrowed back in the others, and the HUD's placing on frames recorded through
// the real recorder from GX register writes. No window, no GPU: the frames are
// inspected, not drawn.
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "hash_bytes.hpp"
#include "enhance.hpp"
#include "gx.hpp"
#include "hud.hpp"
#include "qilin/rt/system.hpp"
#include "recorder.hpp"
#include "texture.hpp"
#include "builds.hpp"

namespace {

namespace rt = qilin::rt;
namespace gx = billy::gx;
namespace hud = billy::hud;
namespace enhance = billy::enhance;

int g_failures = 0;
void check(bool ok, const std::string& what) {
    if (!ok) ++g_failures, std::printf("FAILED: %s\n", what.c_str());
}
bool close(float a, float b, float tolerance = 0.02f) { return std::fabs(a - b) <= tolerance; }
uint32_t f2u(float f) { return std::bit_cast<uint32_t>(f); }

// ---- The HUD, through the recorder ----

// GX's registers as gpu.cpp keeps them, set up as the game's 2D: a viewport and a
// scissor box in the 640x480 frame, an orthographic projection over a box of
// the game's 2D coordinates, coloured quads through position matrix 0 (identity).
struct Gx {
    uint32_t cp[256] = {}, xf[0x1058] = {}, bp[256] = {};
    Gx() { bp[0x53] = 0x595000, bp[0x54] = 0x15; }
    gx::Registers regs() const { return {cp, xf, bp}; }
    void BP(uint32_t reg, uint32_t v) { bp[reg] = v, gx::bp_written(reg, v, true); }
    void XF(uint32_t a, uint32_t v) { xf[a] = v, gx::state_changed(); }
    void XFf(uint32_t a, float v) { XF(a, f2u(v)); }
    void CP(uint32_t reg, uint32_t v) { cp[reg] = v, gx::state_changed(); }

    void setup() {
        BP(0x00, 1u << 4);
        BP(0x59, (342u >> 1) | ((342u >> 1) << 10));
        for (uint32_t row = 0; row < 3; ++row) XFf(row * 4 + row, 1.0f);
        CP(0x30, 30u << 6);
        XF(0x1009, 1), XF(0x100E, 1), XF(0x1010, 1), XF(0x103F, 0);
        BP(0x28, 0);
        BP(0xC0, 10u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
        BP(0xC1, (5u << 4) | (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19));
        for (uint32_t s = 0; s < 4; ++s) BP(0xF6 + 2 * s, 0 | (1u << 2)), BP(0xF7 + 2 * s, 2 | (3u << 2));
        BP(0xF3, (7u << 16) | (7u << 19));
        BP(0x40, 1u | (3u << 1) | (1u << 4));
        BP(0x41, 1u << 3);
        BP(0x43, 0);
        CP(0x50, (1u << 9) | (1u << 13));  // position and colour, direct
        CP(0x60, 0);
        CP(0x70, 1u | (4u << 1) | (5u << 14));  // xyz f32, RGBA8
        view(0, 0, 640, 480);
        scissor(0, 0, 640, 480);
        ortho(0, 640, 0, 480);
    }
    void view(float x, float y, float w, float h) {
        XFf(0x101A, w / 2), XFf(0x101B, -h / 2), XFf(0x101C, 16777215.0f);
        XFf(0x101D, 342.0f + x + w / 2), XFf(0x101E, 342.0f + y + h / 2), XFf(0x101F, 16777215.0f);
    }
    void scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
        BP(0x20, (342u + y) | ((342u + x) << 12));
        BP(0x21, (342u + y + h - 1) | ((342u + x + w - 1) << 12));
    }
    void ortho(float l, float r, float t, float b) {  // C_MTXOrtho, near 0, far 1
        XFf(0x1020, 2 / (r - l)), XFf(0x1021, -(r + l) / (r - l)), XFf(0x1022, 2 / (t - b)), XFf(0x1023, -(t + b) / (t - b));
        XFf(0x1024, -1.0f), XFf(0x1025, -1.0f), XF(0x1026, 1);
    }
    // A perspective projection of aspect `aspect` (C_MTXPerspective's terms; y scale 1.3).
    void perspective(float aspect = 1.3f) { XFf(0x1020, 1.3f / aspect), XFf(0x1021, 0.0f), XFf(0x1022, 1.3f), XFf(0x1023, 0.0f), XF(0x1026, 0); }
    // The 3D scene behind the 2D, as the game's camera draws it: the whole frame, the setter's
    // 4:3 times the widening. Its own draw, after everything else.
    void backdrop(float widening) {
        view(0, 0, 640, 480), scissor(0, 0, 640, 480);
        perspective(4.0f / 3.0f * widening);
        quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);
    }
    // A quad; `own_draw`: as a pane with its own matrix load (else it joins the draw before it).
    void quad(float x0, float y0, float x1, float y1, bool own_draw = true, float z = 0) {
        if (own_draw) gx::state_changed();
        std::vector<uint8_t> data;
        const float v[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
        for (const auto& p : v) {
            for (float c : {p[0], p[1], z})
                for (int i = 3; i >= 0; --i) data.push_back(uint8_t(f2u(c) >> (8 * i)));
            data.insert(data.end(), {255, 255, 255, 255});
        }
        gx::record_primitive(regs(), 0x80, data.data(), 4);
    }
    // An EFB copy to a texture, as an effect capturing its work area.
    void copy_texture(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
        BP(0x49, x | (y << 10)), BP(0x4A, (w - 1) | ((h - 1) << 10)), BP(0x4B, 0x00400000u >> 5);
        const uint32_t cmd = 3u << 3;
        BP(0x52, cmd);
        gx::record_copy(regs(), cmd);
    }
    // The copy to the XFB that ends the frame; the frame as the renderer would get it.
    std::unique_ptr<gx::Frame> end() {
        BP(0x49, 0), BP(0x4A, 639u | (479u << 10)), BP(0x4B, 0x00500000u >> 5), BP(0x4D, 640 / 16), BP(0x4E, 256);
        const uint32_t cmd = 1u << 14;
        BP(0x52, cmd);
        gx::record_copy(regs(), cmd);
        std::unique_ptr<gx::Frame> f = gx::next_frame(0), more;
        while ((more = gx::next_frame(0))) f = std::move(more);
        return f;
    }
};

// Where draw `i` of a frame lands across the EFB, in pixels (the test's quads go
// through the identity matrix, so the projection's first row and the viewport say).
struct Span {
    float x0 = 1e30f, x1 = -1e30f;
};
Span span_of(const gx::Frame& f, size_t i) {
    Span s;
    const gx::Draw& d = f.draws[i];
    const gx::State st = f.states[d.state];  // (a copy: the frame keeps its states as blocks)
    const float* row = st.projection[0];
    const float* wrow = st.projection[3];  // (1 for flat drawing; the depth for the game's screen-space 2D)
    const auto one = [&](const float* pos) {
        const float x = row[0] * pos[0] + row[1] * pos[1] + row[2] * pos[2] + row[3];
        const float w = wrow[0] * pos[0] + wrow[1] * pos[1] + wrow[2] * pos[2] + wrow[3];
        const float px = d.viewport[0] + (x / w + 1) * 0.5f * d.viewport[2];
        s.x0 = std::min(s.x0, px), s.x1 = std::max(s.x1, px);
    };
    for (uint32_t k = 0; k < d.index_count; ++k) {
        const uint32_t v = d.direct ? d.first_index + k : f.indices[d.first_index + k];
        one(d.pipeline.small_vertices == gx::kLayoutGround ? f.ground[v].pos
            : d.pipeline.small_vertices == gx::kLayoutLit  ? f.lit[v].pos
            : d.pipeline.small_vertices == gx::kLayoutTiny ? f.tiny[v].pos : d.pipeline.small_vertices ? f.small[v].pos : f.vertices[v].pos);
    }
    return s;
}

float g_test_widening = 1.0f;

// One scene recorded twice, unwidened and widened: draw `i` must have gone from
// its own span to that span squeezed about `anchor` (NaN: left exactly as it was).
struct Expect {
    size_t draw;
    float anchor;
    const char* what;
    bool clipped = false;  // its scissor is a pane's clip: squeezed about the same anchor
};
template <class Scene>
void scene(const char* name, hud::Place place, float aspect, Scene&& draw, std::initializer_list<Expect> expects, size_t draws) {  // (draws: the scene's own, without the backdrop)
    const float w = aspect / (4.0f / 3.0f);
    hud::set_place(place);
    Gx g;
    g_test_widening = 1.0f;
    g.setup(), draw(g), g.backdrop(1.0f);
    auto plain = g.end();
    g_test_widening = w;
    g.setup(), draw(g), g.backdrop(w);
    auto wide = g.end();
    ++draws;
    const std::string at = std::string(name) + " at " + std::to_string(aspect).substr(0, 4) + ": ";
    if (!plain || !wide || plain->draws.size() != draws || wide->draws.size() != draws) {
        check(false, at + "the scene records " + std::to_string(draws) + " draws (got " + std::to_string(wide ? wide->draws.size() : 0) + ")");
        return;
    }
    for (const Expect& e : expects) {
        const Span o = span_of(*plain, e.draw), n = span_of(*wide, e.draw);
        if (std::isnan(e.anchor)) {
            check(n.x0 == o.x0 && n.x1 == o.x1 && wide->draws[e.draw].state == plain->draws[e.draw].state,
                  at + e.what + " is left as drawn (" + std::to_string(n.x0) + ".." + std::to_string(n.x1) + ")");
            continue;
        }
        const float x0 = e.anchor + (o.x0 - e.anchor) / w, x1 = e.anchor + (o.x1 - e.anchor) / w;
        check(close(n.x0, x0) && close(n.x1, x1),
              at + e.what + ": " + std::to_string(o.x0) + ".." + std::to_string(o.x1) + " about " + std::to_string(e.anchor) + " should be " +
                  std::to_string(x0) + ".." + std::to_string(x1) + ", is " + std::to_string(n.x0) + ".." + std::to_string(n.x1));
        // What the squeeze is for: shown `w` times as wide, the part has the width it had at 4:3.
        check(close((n.x1 - n.x0) * w, o.x1 - o.x0, 0.05f), at + e.what + " keeps its 4:3 width on screen");
        const int32_t* os = plain->draws[e.draw].scissor;
        const int32_t* ns = wide->draws[e.draw].scissor;
        if (e.clipped) {
            const float s0 = e.anchor + (float(os[0]) - e.anchor) / w, s1 = e.anchor + (float(os[0] + os[2]) - e.anchor) / w;
            check(std::abs(float(ns[0]) - s0) <= 0.5f && std::abs(float(ns[0] + ns[2]) - s1) <= 1.0f && ns[1] == os[1] && ns[3] == os[3],
                  at + e.what + "'s clip goes with it: " + std::to_string(ns[0]) + "+" + std::to_string(ns[2]) + ", about " + std::to_string(s0) + ".." +
                      std::to_string(s1));
        } else {
            check(std::equal(os, os + 4, ns), at + e.what + "'s scissor (a view) is left as it was");
        }
    }
    gx::recycle_frame(std::move(plain));
    gx::recycle_frame(std::move(wide));
}

constexpr float kLeave = std::numeric_limits<float>::quiet_NaN();

void test_hud() {
    hud::set_widening_source([] { return g_test_widening; });
    hud::set_follows_world(nullptr);
    for (const float aspect : {16.0f / 9.0f, 64.0f / 27.0f, 32.0f / 9.0f}) {
        // One view, the whole screen.
        const auto one_view = [](Gx& g) {
            g.quad(20, 20, 120, 60);      // 0: top left
            g.quad(488, 20, 588, 60);     // 1: top right
            g.quad(254, 200, 354, 240);   // 2: the middle
            g.quad(0, 0, 640, 480);       // 3: a fade
            g.quad(0, 300, 640, 330);     // 4: a bar across the width (a short one stopping short of the sides is a panel)
            g.quad(170, 100, 220, 120);   // 5, 6: two pieces of a line; the first alone would go left,
            g.quad(222, 100, 282, 120);   //       together their centre (226) is in the middle third
            g.quad(150, 400, 200, 420);   // 7: a piece like the first, on a line of its own
            g.quad(20, 150, 60, 170);     // 8: two quads in one draw (a text line's glyphs)
            g.quad(70, 150, 110, 170, false);
            g.perspective();
            g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);  // 9: 3D
        };
        scene("one view, edges", hud::Place::edges, aspect, one_view,
              {{0, 0, "a part at the left"}, {1, 640, "a part at the right"}, {2, 320, "a part in the middle third"},
               {3, kLeave, "a full-screen fade"}, {4, kLeave, "a bar across the screen"},
               {5, 320, "the first piece of a line"}, {6, 320, "the second piece of a line"}, {7, 0, "a piece on its own line"},
               {8, 0, "a draw of two quads"}, {9, kLeave, "a 3D draw"}},
              10);
        scene("one view, middle", hud::Place::middle, aspect, one_view,
              {{0, 320, "a part at the left"}, {1, 320, "a part at the right"}, {2, 320, "a part in the middle"},
               {3, kLeave, "a full-screen fade"}, {5, 320, "a piece of a line"}, {8, 320, "a draw of two quads"}, {9, kLeave, "a 3D draw"}},
              10);
        // A dialogue box (wide, short of the sides) and its button icon inside it, at the right:
        // both about the middle, at their proportions (as a backdrop, the box was stretched across
        // the picture and the icon went to its edge, out of the box).
        scene("a dialogue box, edges", hud::Place::edges, aspect,
              [](Gx& g) {
                  g.quad(24, 380, 616, 460);   // 0: the box
                  g.quad(580, 430, 604, 452);  // 1: its icon
                  g.quad(560, 20, 620, 60);    // 2: a part at the right, outside it
              },
              {{0, 320, "the box"}, {1, 320, "the icon in it"}, {2, 640, "a part outside it"}}, 3);
        // Billy's own, as the game draws it (BILLY_HUD_LOG): the box and its B icon one draw, 10 and
        // 4.9 pixels in from the sides; its text another; a full-screen backdrop behind them.
        scene("Billy's dialogue box, edges", hud::Place::edges, aspect,
              [](Gx& g) {
                  g.quad(0, 0, 640, 480);              // 0: the backdrop
                  g.quad(10.14f, 304, 635.09f, 448);   // 1: the box (and its icon)
                  g.quad(48, 336, 318, 382);           // 2: the text
              },
              {{0, kLeave, "the backdrop"}, {1, 320, "the box"}, {2, 320, "the text"}}, 3);
        // Billy's battle timer: its line across the screen and the dark oval behind the numbers are
        // one draw (BILLY_HUD_LOG). Widened, the draw is cut in two: the line left across, the oval
        // about the middle with the numbers, at their proportions (as one bar, the oval stood stretched).
        {
            const float w = aspect / (4.0f / 3.0f);
            const auto timer = [](Gx& g) {
                g.quad(0, 236, 640, 244);          // 0: the line
                g.quad(266, 214, 374, 266, false);  //    and the oval, the same draw
                g.quad(275, 222, 365, 258);        // 1: the numbers
            };
            hud::set_place(hud::Place::edges);
            Gx g;
            g_test_widening = 1.0f;
            g.setup(), timer(g), g.backdrop(1.0f);
            auto plain = g.end();
            g_test_widening = w;
            g.setup(), timer(g), g.backdrop(w);
            auto wide = g.end();
            const std::string at = "the battle timer at " + std::to_string(aspect).substr(0, 4) + ": ";
            if (!plain || !wide || plain->draws.size() != 3 || wide->draws.size() != 4) {
                check(false, at + "the line and oval's draw is cut in two (draws: " + std::to_string(wide ? wide->draws.size() : 0) + ")");
            } else {
                const Span line = span_of(*wide, 0), oval = span_of(*wide, 3), numbers = span_of(*wide, 1);
                check(plain->draws[0].index_count == 12 && wide->draws[0].index_count == 6 && wide->draws[3].index_count == 6,
                      at + "each piece keeps its own triangles");
                check(close(line.x0, 0) && close(line.x1, 640), at + "the line stays across the screen");
                check(close(oval.x0, 320 + (266 - 320) / w) && close(oval.x1, 320 + (374 - 320) / w), at + "the oval is squeezed about the middle");
                check(close(numbers.x0, 320 + (275 - 320) / w) && close(numbers.x1, 320 + (365 - 320) / w), at + "the numbers go with it");
                // The oval's packet right after the line's: drawn in the game's order.
                const auto first = std::find_if(wide->packets.begin(), wide->packets.end(),
                                                [](const gx::Packet& pk) { return pk.kind == gx::Packet::kDraw && pk.index == 0; });
                check(first != wide->packets.end() && first + 1 != wide->packets.end() && (first + 1)->kind == gx::Packet::kDraw && (first + 1)->index == 3,
                      at + "the oval is drawn straight after the line");
            }
            gx::recycle_frame(std::move(plain));
            gx::recycle_frame(std::move(wide));
        }
        scene("one view, stretched", hud::Place::stretched, aspect, one_view,
              {{0, kLeave, "a part at the left"}, {1, kLeave, "a part at the right"}, {2, kLeave, "a part in the middle"}, {5, kLeave, "a line"}},
              10);

        // Two lines whose pieces are drawn by turns (a text's glyphs, line after line by column):
        // each line's pieces still go together, about the middle their line reaches (each first
        // piece alone is in the left third and would go to the left edge).
        const auto by_turns = [](Gx& g) {
            g.quad(170, 100, 220, 120);  // 0: the first line's first piece
            g.quad(170, 300, 220, 320);  // 1: the second line's
            g.quad(222, 100, 282, 120);  // 2: the first line's second piece
            g.quad(222, 300, 282, 320);  // 3: the second line's
            g.quad(20, 200, 60, 220);    // 4: a part of its own between them, at the left
        };
        scene("lines drawn by turns, edges", hud::Place::edges, aspect, by_turns,
              {{0, 320, "the first line's first piece"}, {1, 320, "the second line's first piece"}, {2, 320, "the first line's second piece"},
               {3, 320, "the second line's second piece"}, {4, 0, "a part between the lines"}},
              5);

        // Two views, one above the other, each the screen's width: the 2D box is
        // still the whole screen, cut by a scissor.
        const auto two_views = [](Gx& g) {
            g.scissor(0, 0, 640, 239);
            g.quad(20, 20, 120, 60);     // 0
            g.quad(500, 180, 590, 210);  // 1
            g.scissor(0, 241, 640, 239);
            g.quad(20, 261, 120, 301);   // 2
            g.quad(500, 400, 590, 430);  // 3
            g.quad(0, 241, 640, 480);    // 4: the lower view's fade
        };
        scene("two views, edges", hud::Place::edges, aspect, two_views,
              {{0, 0, "the upper view's left part"}, {1, 640, "the upper view's right part"}, {2, 0, "the lower view's left part"},
               {3, 640, "the lower view's right part"}, {4, kLeave, "a view's fade"}},
              5);
        scene("two views, middle", hud::Place::middle, aspect, two_views, {{0, 320, "the upper view's left part"}, {3, 320, "the lower view's right part"}}, 5);

        // Four views by scissor boxes in the whole screen's 2D box.
        const auto four_scissors = [](Gx& g) {
            g.scissor(0, 0, 319, 239);
            g.quad(10, 10, 60, 40);        // 0: top-left view, its left
            g.quad(240, 10, 290, 40);      // 1: top-left view, its right (by the divider)
            g.quad(126, 100, 176, 130);    // 2: top-left view, its middle
            g.scissor(321, 241, 319, 239);
            g.quad(336, 256, 396, 286);    // 3: bottom-right view, its left (by the divider)
            g.quad(572, 256, 632, 286);    // 4: bottom-right view, its right
            g.quad(321, 241, 640, 480);    // 5: that view's fade
            g.scissor(250, 100, 50, 30);   // 6: a pane in the first quarter, clipped to its own box
            g.quad(248, 98, 302, 132);
        };
        scene("four views by scissor, edges", hud::Place::edges, aspect, four_scissors,
              {{0, 0, "a quarter's left part"}, {1, 319, "a quarter's right part"}, {2, 159.5f, "a quarter's middle part"},
               {3, 321, "the last quarter's left part"}, {4, 640, "the last quarter's right part"}, {5, kLeave, "a quarter's fade"},
               {6, 319, "a clipped pane at a quarter's right", true}},
              7);
        scene("four views by scissor, middle", hud::Place::middle, aspect, four_scissors,
              {{0, 159.5f, "a quarter's left part"}, {1, 159.5f, "a quarter's right part"}, {3, 480.5f, "the last quarter's left part"},
               {4, 480.5f, "the last quarter's right part"}, {6, 159.5f, "a clipped pane", true}},
              7);

        // Panes clipped to their own boxes: a window's frame, and an item filling its slot's
        // scissor. The item is no view of its own: it goes with the frame.
        const auto item_window = [](Gx& g) {
            g.quad(60, 20, 200, 80);       // 0: the window's frame (full-screen scissor)
            g.scissor(70, 28, 60, 44);     // 1: the item, its slot's box as the scissor
            g.quad(70, 28, 130, 72);
            g.scissor(140, 28, 50, 44);    // 2: the second slot's item, larger than its box
            g.quad(130, 20, 200, 80);
            g.scissor(400, 20, 160, 60);   // 3: a pane at the right, clipped
            g.quad(400, 20, 560, 80);
            g.scissor(0, 300, 640, 40);    // 4: a banner pane across the screen
            g.quad(0, 300, 640, 340);
            g.scissor(0, 0, 640, 480);
        };
        scene("the item window, edges", hud::Place::edges, aspect, item_window,
              {{0, 0, "the item window's frame"}, {1, 0, "the item in its slot", true}, {2, 0, "an item larger than its slot", true},
               {3, 640, "a clipped pane at the right", true}, {4, kLeave, "a banner pane across the screen"}},
              5);
        scene("the item window, middle", hud::Place::middle, aspect, item_window,
              {{0, 320, "the item window's frame"}, {1, 320, "the item in its slot", true}}, 5);

        // Four views by viewports, each with a 2D box of its own (640 wide, mapped to 319 pixels).
        const auto four_viewports = [](Gx& g) {
            g.view(321, 0, 319, 239), g.scissor(321, 0, 319, 239);
            g.quad(20, 20, 120, 60);     // 0: at pixels 331..381
            g.quad(488, 20, 588, 60);    // 1: at pixels 564..614
            g.quad(0, 0, 640, 480);      // 2
        };
        scene("four views by viewport, edges", hud::Place::edges, aspect, four_viewports,
              {{0, 321, "a quarter's left part"}, {1, 640, "a quarter's right part"}, {2, kLeave, "a quarter's fade"}}, 3);
        scene("four views by viewport, middle", hud::Place::middle, aspect, four_viewports,
              {{0, 480.5f, "a quarter's left part"}, {1, 480.5f, "a quarter's right part"}}, 3);

        // An effect's work area: flat draws a texture copy then reads are no HUD.
        scene("a captured area", hud::Place::edges, aspect,
              [](Gx& g) {
                  g.quad(20, 20, 100, 60);  // 0: inside what's copied
                  g.copy_texture(0, 0, 128, 128);
                  g.quad(20, 300, 100, 340);  // 1: drawn after, elsewhere
                  g.quad(20, 20, 100, 60);    // 2: drawn after the copy, in the same place
              },
              {{0, kLeave, "a draw a copy reads back"}, {1, 0, "a part drawn after the copy"}, {2, 0, "a part drawn over the copied area later"}}, 3);

        // A mark that follows something in the scene, placed by the game at the 4:3 picture's
        // pixels about the middle (the lock-on cursor), goes about the middle onto its target,
        // whatever the HUD's place.
        hud::set_follows_world([](const gx::Frame&, const gx::Draw& d) { return d.primitive == 777; });
        const auto marked = [](Gx& g) {
            gx::set_primitive_serial(777);
            g.quad(40, 100, 80, 120);  // 0: in the left third
            gx::set_primitive_serial(0);
            g.quad(40, 300, 80, 320);  // 1: an ordinary part beside it
        };
        scene("a mark over an object", hud::Place::edges, aspect, marked, {{0, 320, "a mark at the left"}, {1, 0, "a part at the left"}}, 2);
        scene("a mark over an object, middle", hud::Place::middle, aspect, marked,
              {{0, 320, "a mark at the left"}, {1, 320, "a part at the left"}}, 2);
        scene("a mark over an object, stretched", hud::Place::stretched, aspect, marked,
              {{0, 320, "a mark at the left"}, {1, kLeave, "a part at the left"}}, 2);
        hud::set_follows_world(nullptr);

        // The game's 2D: a perspective projection through a screen-space matrix (here the identity, at
        // depth 1) is flat drawing, squeezed as such; and no scene.
        hud::set_screen_space([](const gx::Draw& d) { return d.primitive == 888; });
        scene("screen-space 2D", hud::Place::edges, aspect,
              [](Gx& g) {
                  g.perspective(1.3f);
                  gx::set_primitive_serial(888);
                  g.quad(-0.8f, -0.2f, -0.6f, 0.2f, true, -1);  // 0: pixels 64..128, the left third
                  g.quad(0.6f, -0.2f, 0.8f, 0.2f, true, -1);    // 1: pixels 512..576, the right third
                  gx::set_primitive_serial(0);
              },
              {{0, 0, "a screen-space part at the left"}, {1, 640, "a screen-space part at the right"}}, 2);
        hud::set_screen_space(nullptr);
    }
    // At 4:3 nothing is touched at all.
    scene("4:3", hud::Place::edges, 4.0f / 3.0f, [](Gx& g) { g.quad(20, 20, 120, 60); }, {{0, kLeave, "a part"}}, 1);

    // The rule on its own.
    float a = 0;
    check(hud::anchor_of(hud::Place::edges, 0, 640, 100, 200, false, a) && a == 0, "centre 150 of 640: the left edge");
    check(hud::anchor_of(hud::Place::edges, 0, 640, 190, 250, false, a) && a == 320, "centre 220: the middle, as the rest of the middle third");
    check(hud::anchor_of(hud::Place::edges, 0, 640, 100, 200, true, a) && a == 320, "a mark over an object: the middle");
    check(hud::anchor_of(hud::Place::stretched, 0, 640, 100, 200, true, a) && a == 320, "... stretched too");
    check(hud::anchor_of(hud::Place::edges, 0, 640, 420, 520, false, a) && a == 640, "centre 470: the right edge");
    check(hud::anchor_of(hud::Place::edges, 0, 640, 80, 306, false, a) && a == 320, "centre 193 but reaching the middle: the middle");
    check(hud::anchor_of(hud::Place::edges, 0, 640, 334, 560, false, a) && a == 320, "... and from the right");
    check(hud::fills_view(0, 640, 0, 480, 0, 640, 0, 480), "a full-screen fade fills the view");
    check(hud::fills_view(0, 640, 0, 480, 0.5f, 639.5f, 300, 330), "a bar to within a pixel of each side fills it");
    check(!hud::fills_view(0, 640, 0, 480, 10.14f, 635.09f, 304, 448), "Billy's dialogue box (10 and 4.9 pixels in, 30% high) is a panel");
    check(hud::fills_view(0, 640, 0, 480, 32, 608, 0, 480), "576 of 640 wide (90%) and the full height: a backdrop");
    check(!hud::fills_view(0, 640, 0, 480, 33, 607, 0, 480), "574 of 640 doesn't");
    check(!hud::fills_view(0, 640, 0, 480, 24, 616, 380, 460), "a dialogue box 24 pixels in and a sixth of the height is a panel");
    check(hud::fills_view(0, 640, 0, 480, -200, 800, 10, 20), "wider than the view fills it");
    check(hud::anchor_of(hud::Place::edges, 0, 640, 24, 616, false, a) && a == 320, "a panel: about the middle");
    check(!hud::anchor_of(hud::Place::stretched, 0, 640, 100, 200, false, a), "stretched: nothing is placed");
}

// ---- Which frames are wide, and cameras narrowed back ----

std::vector<std::pair<uint64_t, float>> g_told;  // what the sink was told

// Where draw `i` lands down the EFB, in pixels (as hud.cpp finds a flat draw's extent).
Span span_down(const gx::Frame& f, size_t i) {
    Span s;
    const gx::Draw& d = f.draws[i];
    const gx::State st = f.states[d.state];
    const float* row = st.projection[1];
    const float* wrow = st.projection[3];
    const float flip = st.pixel_center[1] < 0 ? 1.0f : -1.0f;
    for (uint32_t k = 0; k < d.index_count; ++k) {
        const uint32_t v = d.direct ? d.first_index + k : f.indices[d.first_index + k];
        const float* pos = d.pipeline.small_vertices == gx::kLayoutGround ? f.ground[v].pos
                           : d.pipeline.small_vertices == gx::kLayoutLit  ? f.lit[v].pos
                           : d.pipeline.small_vertices == gx::kLayoutTiny ? f.tiny[v].pos
                           : d.pipeline.small_vertices                    ? f.small[v].pos
                                                                          : f.vertices[v].pos;
        const float y = row[0] * pos[0] + row[1] * pos[1] + row[2] * pos[2] + row[3];
        const float w = wrow[0] * pos[0] + wrow[1] * pos[1] + wrow[2] * pos[2] + wrow[3];
        const float py = d.viewport[1] + (1 - flip * y / w) * 0.5f * d.viewport[3];
        s.x0 = std::min(s.x0, py), s.x1 = std::max(s.x1, py);
    }
    return s;
}

// The HUD moved in from the screen's edges (a custom placement): the rule, then frames at the
// game's own shape and widened.
void test_insets() {
    float dx = 0, dy = 0;
    check(hud::inset_of(0, 640, 0, 480, 20, 120, 20, 60, 0.1f, 0.05f, dx, dy) && close(dx, 64) && close(dy, 24),
          "insets: a part at the top left moves right and down");
    check(hud::inset_of(0, 640, 0, 480, 500, 600, 420, 460, 0.1f, 0.05f, dx, dy) && close(dx, -64) && close(dy, -24),
          "insets: a part at the bottom right moves left and up");
    check(hud::inset_of(0, 640, 0, 480, 20, 120, 220, 260, 0.1f, 0.05f, dx, dy) && close(dx, 64) && dy == 0,
          "insets: a part at the left halfway down moves across only");
    check(!hud::inset_of(0, 640, 0, 480, 270, 370, 20, 60, 0.1f, 0.05f, dx, dy), "insets: a part in the middle third stays");
    check(!hud::inset_of(0, 640, 0, 480, 20, 330, 20, 60, 0.1f, 0.05f, dx, dy), "insets: a part reaching the middle from a side stays");
    check(!hud::inset_of(0, 640, 0, 480, 0, 640, 0, 40, 0.1f, 0.05f, dx, dy), "insets: a bar across the view stays");
    check(!hud::inset_of(0, 640, 0, 480, 20, 120, 20, 60, 0, 0, dx, dy), "insets: none, nothing moves");

    hud::set_widening_source([] { return g_test_widening; });
    hud::set_follows_world(nullptr);
    hud::set_place(hud::Place::edges);
    const auto parts = [](Gx& g) {
        g.quad(20, 20, 120, 60);     // 0: top left
        g.quad(488, 420, 588, 460);  // 1: bottom right
        g.quad(254, 20, 354, 60);    // 2: top middle
        g.quad(20, 220, 120, 260);   // 3: the left, halfway down
    };
    for (const float aspect : {4.0f / 3.0f, 16.0f / 9.0f}) {
        const float w = aspect / (4.0f / 3.0f);
        Gx g;
        g_test_widening = w;
        hud::set_insets(0, 0);
        g.setup(), parts(g), g.backdrop(w);
        auto plain = g.end();
        hud::set_insets(0.1f, 0.05f);
        g.setup(), parts(g), g.backdrop(w);
        auto moved = g.end();
        hud::set_insets(0, 0);
        const std::string at = "insets at " + std::to_string(aspect).substr(0, 4) + ": ";
        if (!plain || !moved || plain->draws.size() != 5 || moved->draws.size() != 5) {
            check(false, at + "the scene records 5 draws");
            continue;
        }
        const struct {
            size_t draw;
            float dx, dy;
            const char* what;
        } expects[] = {{0, 64, 24, "the top left part"}, {1, -64, -24, "the bottom right part"}, {2, 0, 0, "the top middle part"},
                       {3, 64, 0, "the left part halfway down"}};
        for (const auto& e : expects) {
            const Span ox = span_of(*plain, e.draw), nx = span_of(*moved, e.draw);
            const Span oy = span_down(*plain, e.draw), ny = span_down(*moved, e.draw);
            check(close(nx.x0 - ox.x0, e.dx, 0.05f) && close(nx.x1 - ox.x1, e.dx, 0.05f) && close(ny.x0 - oy.x0, e.dy, 0.05f) &&
                      close(ny.x1 - oy.x1, e.dy, 0.05f),
                  at + e.what + " moves by " + std::to_string(e.dx) + ", " + std::to_string(e.dy) + " (is " + std::to_string(nx.x0 - ox.x0) + ", " +
                      std::to_string(ny.x0 - oy.x0) + ")");
        }
        gx::recycle_frame(std::move(plain));
        gx::recycle_frame(std::move(moved));
    }
    {
        // The HUD in the middle 4:3 of a wider picture: its sides are that box's, so a part moves
        // in by a share of the 4:3's width (at 16:9, three quarters of the whole picture's share).
        hud::set_place(hud::Place::middle);
        g_test_widening = 4.0f / 3.0f;
        Gx g;
        hud::set_insets(0, 0);
        g.setup(), parts(g), g.backdrop(g_test_widening);
        auto plain = g.end();
        hud::set_insets(0.1f, 0.05f);
        g.setup(), parts(g), g.backdrop(g_test_widening);
        auto moved = g.end();
        hud::set_insets(0, 0);
        const bool recorded = plain && moved && plain->draws.size() == 5 && moved->draws.size() == 5;
        check(recorded && close(span_of(*moved, 0).x0 - span_of(*plain, 0).x0, 48, 0.05f) &&
                  close(span_down(*moved, 0).x0 - span_down(*plain, 0).x0, 24, 0.05f),
              "insets in the middle 4:3 at 16:9: the top left part moves by a share of the 4:3's width (48, 24)");
        if (plain) gx::recycle_frame(std::move(plain));
        if (moved) gx::recycle_frame(std::move(moved));
        hud::set_place(hud::Place::edges);
    }
    g_test_widening = 1.0f;
}

void test_frames() {
    hud::set_place(hud::Place::edges);
    hud::set_shown_sink([](uint64_t serial, float w) { g_told.emplace_back(serial, w); });
    const float w = 4.0f / 3.0f;  // 16:9
    g_test_widening = w;
    const auto x_scale = [](const gx::Frame& f, size_t i) { return f.states[f.draws[i].state].projection[0][0]; };
    {
        // A scene: shown wide (the recorder placed it as it ended), its camera left widened.
        Gx g;
        g_told.clear();
        g.setup(), g.quad(20, 20, 120, 60), g.backdrop(w);
        auto f = g.end();
        check(f && !g_told.empty() && g_told.back().first == f->serial && g_told.back().second == w,
              "a frame with a camera across it is shown wide (the sink hears so, by its serial)");
        check(f && close(x_scale(*f, 1), 1.3f / (4.0f / 3.0f * w), 1e-5f), "... and its camera stays widened");
        if (f) gx::recycle_frame(std::move(f));
    }
    {
        // A menu: flat drawing and a model in a small window, its camera widened by the setter;
        // and a shadow's square frustum in a corner. Shown 4:3, the model narrowed back.
        Gx g;
        g_told.clear();
        g.setup(), g.quad(20, 20, 120, 60);
        g.view(400, 200, 200, 150), g.scissor(400, 200, 200, 150);
        g.perspective(200.0f / 150.0f * w), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);  // 1
        g.view(0, 0, 128, 128), g.scissor(0, 0, 128, 128);
        g.perspective(1.0f), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);  // 2
        auto f = g.end();
        check(f && f->draws.size() == 3, "the menu records 3 draws");
        if (f && f->draws.size() == 3) {
            check(!g_told.empty() && g_told.back().second == 1.0f, "a frame without a scene is shown 4:3");
            check(close(x_scale(*f, 1), 1.3f / (200.0f / 150.0f), 1e-5f), "a widened camera in it is narrowed back to its viewport's shape");
            check(close(x_scale(*f, 2), 1.3f, 1e-6f), "the shadow's square frustum is left alone");
            check(close(span_of(*f, 0).x0, 20) && close(span_of(*f, 0).x1, 120), "flat drawing is left alone");
        }
        if (f) gx::recycle_frame(std::move(f));
    }
    {
        // A frame of the game's 2D alone (a menu through the screen-space matrix, its projection from
        // the widened setter): no scene, and not narrowed (its matrix already makes up for the aspect).
        hud::set_screen_space([](const gx::Draw& d) { return d.primitive == 888; });
        Gx g;
        g_told.clear();
        g.setup(), g.perspective(4.0f / 3.0f * w);
        gx::set_primitive_serial(888);
        g.quad(-0.5f, -0.5f, 0.5f, 0.5f, true, -1);
        gx::set_primitive_serial(0);
        auto f = g.end();
        check(f && !g_told.empty() && g_told.back().second == 1.0f, "a frame of screen-space 2D alone is shown 4:3");
        check(f && close(x_scale(*f, 0), 1.3f / (4.0f / 3.0f * w), 1e-6f), "... and its projection isn't narrowed");
        if (f) gx::recycle_frame(std::move(f));
        hud::set_screen_space(nullptr);
    }
    {
        // A menu's model through a full-screen viewport, clipped by its scissor to a panel (a
        // preview in a window): no scene, so the menu is shown 4:3 and the model narrowed back.
        Gx g;
        g_told.clear();
        g.setup(), g.quad(20, 20, 120, 60);
        g.view(0, 0, 640, 480), g.scissor(400, 200, 200, 150);
        g.perspective(4.0f / 3.0f * w), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);  // 1
        auto f = g.end();
        check(f && f->draws.size() == 2, "the menu with a clipped model records 2 draws");
        if (f && f->draws.size() == 2) {
            check(!g_told.empty() && g_told.back().second == 1.0f, "a model clipped to a panel is no scene: the frame is shown 4:3");
            check(close(x_scale(*f, 1), 1.3f / (4.0f / 3.0f), 1e-5f), "... and its camera is narrowed back");
        }
        if (f) gx::recycle_frame(std::move(f));
    }
    {
        // Split screen, one view above the other, each clipped to its half: together a scene.
        Gx g;
        g_told.clear();
        g.setup();
        g.view(0, 0, 640, 480), g.scissor(0, 0, 640, 239), g.perspective(4.0f / 3.0f * w), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);
        g.scissor(0, 241, 640, 239), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);
        auto f = g.end();
        check(f && !g_told.empty() && g_told.back().second == w, "two players' halves, one above the other, make a scene");
        if (f) gx::recycle_frame(std::move(f));
    }
    {
        // Two views side by side, half the frame each: together a scene.
        Gx g;
        g_told.clear();
        g.setup();
        g.view(0, 0, 320, 480), g.perspective(320.0f / 480.0f * w), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);
        g.view(320, 0, 320, 480), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);
        auto f = g.end();
        check(f && !g_told.empty() && g_told.back().second == w, "two views side by side make a scene");
        if (f) gx::recycle_frame(std::move(f));
    }
    {
        // At 4:3 nothing is decided: shown 4:3, the states as recorded.
        g_test_widening = 1.0f;
        Gx g;
        g_told.clear();
        g.setup(), g.view(400, 200, 200, 150), g.perspective(2.0f), g.quad(-0.2f, -0.2f, 0.2f, 0.2f, true, -1);
        auto f = g.end();
        check(f && !g_told.empty() && g_told.back().second == 1.0f && close(x_scale(*f, 0), 1.3f / 2.0f, 1e-6f), "at 4:3 nothing changes");
        if (f) gx::recycle_frame(std::move(f));
    }
    hud::set_shown_sink(nullptr);

    // The rule that tells a widened camera.
    check(hud::was_widened(1.3f / (4.0f / 3.0f * w), 1.3f, 640, 480, w), "4:3 times the widening in a 4:3 viewport: widened");
    check(!hud::was_widened(1.3f / (4.0f / 3.0f), 1.3f, 640, 480, w), "4:3 in a 4:3 viewport: not");
    check(!hud::was_widened(1.0f, 1.0f, 128, -128, w), "a square frustum in a square viewport: not");
    check(!hud::was_widened(0.0f, 1.0f, 640, 480, w), "no x scale: not");
}

// ---- The game's side ----

void test_game_side() {
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
    check(enhance::widened(4.0f / 3.0f) == 4.0f / 3.0f && enhance::widening() == 1.0f, "at 4:3 the setter's aspect is its own");
    enhance::set_aspect(16.0f / 9.0f, billy::Hud::edges);
    check(close(enhance::widened(4.0f / 3.0f), 16.0f / 9.0f, 1e-6f), "at 16:9, 4:3 becomes 16:9");
    check(close(enhance::widened(8.0f / 3.0f), 32.0f / 9.0f, 1e-6f), "and any other aspect widens as much");
    enhance::set_aspect(64.0f / 27.0f, billy::Hud::edges);
    check(close(enhance::widening(), 16.0f / 9.0f, 1e-6f), "21:9 is 16/9 times 4:3");
    enhance::set_aspect(8.0f, billy::Hud::edges);
    check(enhance::widening() == 3.0f, "wider than 4:1 is held to 4:1");
    enhance::set_aspect(1.0f, billy::Hud::edges);
    check(enhance::widening() == 1.0f, "narrower than 4:3 is 4:3");
    {
        const auto r = enhance::replacements();
        check(r.size() == 5 && r[0].address == 0x8020CD80u && r[1].address == 0x800070E0u && r[2].address == 0x8004C128u &&
                  r[3].address == 0x8004FEA8u && r[4].address == 0x801DA638u,
              "five wrappers: the perspective setter, the visibility test, the life bars, the doorways' frustum, C_MTXLightPerspective");
    }

    // A frame's shape travels by its serial: placed by the recorder, taken by the main thread.
    enhance::set_aspect(16.0f / 9.0f, billy::Hud::edges);  // (gives hud enhance's own widening and sink)
    Gx g;
    g.setup(), g.backdrop(enhance::widening());
    auto wide = g.end();
    g.setup(), g.quad(20, 20, 120, 60);
    auto flat = g.end();
    check(wide && flat && wide->serial != flat->serial, "two frames with serials");
    if (wide && flat) {
        enhance::frame_taken(wide->serial);
        check(close(enhance::shown_aspect(), 16.0f / 9.0f, 1e-5f), "the scene is shown 16:9");
        enhance::frame_taken(flat->serial);
        check(close(enhance::shown_aspect(), 4.0f / 3.0f, 1e-5f), "the flat frame 4:3");
        enhance::frame_taken(flat->serial + 1000);
        check(close(enhance::shown_aspect(), 4.0f / 3.0f, 1e-5f), "a frame never placed keeps the shape before");
    }
    if (wide) gx::recycle_frame(std::move(wide));
    if (flat) gx::recycle_frame(std::move(flat));
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
}

// The cameras' visibility test (800070E0) sees the current camera's tangent and aspect widened
// as the picture is, through its lifted original (here a stand-in that notes what it reads), and
// they are as they were once it returns; at 4:3 it reads the camera's own.
constexpr uint32_t kCameras = 0x80300000u;
float g_seen_tangent = 0, g_seen_aspect = 0;
uint32_t g_seen_r3 = 0;
void visibility_original(rt::Cpu& c) {
    const uint32_t cam = kCameras + 0x20 + 0x98 * rt::peek32(kCameras + 0x3E4);
    g_seen_tangent = std::bit_cast<float>(rt::peek32(cam + 0x48));
    g_seen_aspect = std::bit_cast<float>(rt::peek32(cam + 0x4C));
    g_seen_r3 = c.r[3];
    c.r[3] = 1;  // (in sight)
}

void test_visibility() {
    const float tangent = 0.57735f, aspect = 4.0f / 3.0f;
    for (uint32_t n = 0; n < 4; ++n) {  // four cameras; the second is the current one
        const uint32_t cam = kCameras + 0x20 + 0x98 * n;
        rt::poke32(cam + 0x48, f2u(tangent * float(n + 1)));
        rt::poke32(cam + 0x4C, f2u(aspect));
    }
    rt::poke32(kCameras + 0x3E4, 1);
    const uint32_t cam = kCameras + 0x20 + 0x98;
    check(enhance::current_camera(kCameras) == cam, "the current camera is the block's +0x3E4th, 0x98 bytes each from +0x20");
    rt::poke32(kCameras + 0x3E4, 4);
    check(enhance::current_camera(kCameras) == 0, "a camera number past the four: none");
    rt::poke32(kCameras + 0x3E4, 1);
    check(enhance::current_camera(0x1000u) == 0, "a block outside main memory: none");

    const auto test = enhance::replacements()[1].fn;
    const auto run = [&] {
        rt::Cpu c{};
        c.r[3] = kCameras;
        g_seen_tangent = g_seen_aspect = 0;
        test(c);
        return c.r[3];
    };
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
    check(run() == 1 && g_seen_r3 == kCameras, "the original runs with the game's arguments and gives its answer");
    check(g_seen_tangent == tangent * 2 && g_seen_aspect == aspect, "at 4:3 the test sees the camera's own tangent and aspect");

    enhance::set_aspect(64.0f / 27.0f, billy::Hud::edges);
    const float w = enhance::widening();
    run();
    check(close(g_seen_tangent, tangent * 2 * w, 1e-6f), "at 21:9 the bound across is the tangent times the widening");
    check(close(g_seen_tangent / g_seen_aspect, tangent * 2 / aspect, 1e-6f), "and the bound up and down is as it was");
    check(rt::peek32(cam + 0x48) == f2u(tangent * 2) && rt::peek32(cam + 0x4C) == f2u(aspect),
          "the camera's own numbers are put back, bit for bit");
    check(rt::peek32(kCameras + 0x20 + 0x48) == f2u(tangent) && rt::peek32(kCameras + 0x20 + 0x98 * 2 + 0x48) == f2u(tangent * 3),
          "the other cameras are not touched");
    check(enhance::widened_tangent(1.0f, w) == w, "the tangent widens as the picture does");
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
}

// An enemy's life bar (8004C128) reads the current camera's tangent and aspect and the render
// mode's frame width: while the picture is wider it sees all three widened by the width's own
// factor, so its test's bound across and the sides it keeps inside follow the picture while the
// pixels a unit (half the width over the tangent) and the bound up and down stay; all three are
// put back. At 4:3, or with no camera, it sees the game's own.
constexpr uint32_t kMode = 0x80310000u;
float g_bar_tangent = 0, g_bar_aspect = 0;
uint32_t g_bar_width = 0;
void life_bar_original(rt::Cpu& c) {
    g_bar_width = rt::peek16(rt::peek32(enhance::render_mode()) + 4);
    const uint32_t block = rt::peek32(enhance::camera_block());
    c.r[3] = 0;  // (no camera: not shown, as the game's)
    if (block != kCameras) return;
    const uint32_t cam = block + 0x20 + 0x98 * rt::peek32(block + 0x3E4);
    g_bar_tangent = std::bit_cast<float>(rt::peek32(cam + 0x48));
    g_bar_aspect = std::bit_cast<float>(rt::peek32(cam + 0x4C));
    c.r[3] = 1;
}

void test_life_bar() {
    const float tangent = 0.57735f, aspect = 4.0f / 3.0f;
    const uint32_t cam = kCameras + 0x20 + 0x98;  // (the second, current one)
    rt::poke32(kCameras + 0x3E4, 1);
    rt::poke32(cam + 0x48, f2u(tangent)), rt::poke32(cam + 0x4C, f2u(aspect));
    rt::poke32(enhance::camera_block(), kCameras);
    rt::poke32(enhance::render_mode(), kMode);
    rt::poke16(kMode + 4, 640), rt::poke16(kMode + 6, 480), rt::poke16(kMode + 8, 480);
    const auto bar = enhance::replacements()[2].fn;
    const auto run = [&] {
        rt::Cpu c{};
        g_bar_tangent = g_bar_aspect = 0, g_bar_width = 0;
        bar(c);
        return c.r[3];
    };
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
    check(run() == 1 && g_bar_tangent == tangent && g_bar_aspect == aspect && g_bar_width == 640, "at 4:3 the life bar sees the camera's own and the frame's 640");

    for (const float shape : {16.0f / 9.0f, 64.0f / 27.0f}) {
        enhance::set_aspect(shape, billy::Hud::edges);
        const float w = enhance::widening();
        const std::string at = shape < 2 ? "at 16:9 " : "at 21:9 ";
        run();
        check(g_bar_width == uint32_t(std::lround(640 * w)), at + "the bar's frame is the picture's width: " + std::to_string(g_bar_width));
        check(close(g_bar_tangent, tangent * w, tangent / 640), at + "its bound across follows the picture");
        check(close(g_bar_tangent / g_bar_aspect, tangent / aspect, 1e-6f), at + "its bound up and down stays");
        check(close(0.5f * float(g_bar_width) / g_bar_tangent, 320.0f / tangent, 1e-3f), at + "its pixels a unit stay (they go through the widened projection)");
        check(rt::peek32(cam + 0x48) == f2u(tangent) && rt::peek32(cam + 0x4C) == f2u(aspect) && rt::peek16(kMode + 4) == 640,
              at + "the camera's numbers and the frame width are put back");
    }
    rt::poke32(enhance::camera_block(), 0);
    check(run() == 0 && g_bar_width == 640 && rt::peek32(cam + 0x48) == f2u(tangent), "with no cameras the bar sees the game's own");
    rt::poke32(enhance::camera_block(), kCameras);
    check(enhance::widened_width(640, 3.0f) == 1920 && enhance::widened_width(40000, 3.0f) == 0, "a frame width past the halfword: none");
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
}

// The doorways' frustum (8004FEA8, the camera's aspect in f1) and C_MTXLightPerspective (801DA638,
// the camera's aspect in f2) see the aspect widened as the setter does, both halves of the
// register; the other arguments as they were.
double g_seen[2][3];
void doorways_original(rt::Cpu& c) { g_seen[0][0] = c.ps0[1], g_seen[0][1] = c.ps1[1], g_seen[0][2] = c.ps0[2]; }
void texgen_original(rt::Cpu& c) { g_seen[1][0] = c.ps0[2], g_seen[1][1] = c.ps1[2], g_seen[1][2] = c.ps0[1]; }

void test_aspects() {
    const auto r = enhance::replacements();
    const auto run = [&](size_t i, unsigned reg, unsigned other) {
        rt::Cpu c{};
        c.ps0[reg] = c.ps1[reg] = double(4.0f / 3.0f);
        c.ps0[other] = c.ps1[other] = 0.5;
        r[i].fn(c);
    };
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
    run(3, 1, 2), run(4, 2, 1);
    for (unsigned k = 0; k < 2; ++k)
        check(g_seen[k][0] == double(4.0f / 3.0f) && g_seen[k][1] == g_seen[k][0] && g_seen[k][2] == 0.5,
              std::string(k ? "C_MTXLightPerspective" : "the doorways' frustum") + " at 4:3: the camera's own aspect");
    enhance::set_aspect(64.0f / 27.0f, billy::Hud::edges);
    run(3, 1, 2), run(4, 2, 1);
    for (unsigned k = 0; k < 2; ++k)
        check(close(float(g_seen[k][0]), 64.0f / 27.0f, 1e-5f) && g_seen[k][1] == g_seen[k][0] && g_seen[k][2] == 0.5,
              std::string(k ? "C_MTXLightPerspective" : "the doorways' frustum") + " at 21:9: the picture's aspect");
    enhance::set_aspect(4.0f / 3.0f, billy::Hud::edges);
}

// A position matrix written in part (here its translation, and the next slot's first word with
// it) is no longer the matrix its slot's load named: the draws after it have no load to pair by,
// until a whole load names one again. (As Mario Kart: Double Dash!! QilinRecomp's.)
void test_partial_matrix() {
    Gx g;
    g.setup();
    const float view[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    gx::matrix_loaded(0, g.xf, 0x80001000, view);
    g.quad(20, 20, 100, 60);
    gx::matrix_loaded(12, g.xf, 0x80002000, view);
    g.xf[11] = f2u(3);
    gx::xf_changed(11, 2);
    g.quad(120, 20, 200, 60);
    gx::matrix_loaded(0, g.xf, 0x80003000, view);
    g.quad(220, 20, 300, 60);
    const auto f = g.end();
    check(f && f->draws.size() == 3, "a matrix written in part: three draws, each with its state");
    if (!f || f->draws.size() != 3) return;
    const auto& before = f->state_info[f->draws[0].state];
    const auto& partial = f->state_info[f->draws[1].state];
    const auto& after = f->state_info[f->draws[2].state];
    check(before.load[0] != gx::kNoLoad && f->loads[before.load[0]].tag == 0x80001000, "the draw before it keeps its load");
    check(partial.load[0] == gx::kNoLoad && partial.load[1] == gx::kNoLoad && f->draws[1].tag == 0,
          "a write in part takes the load from every slot it reaches");
    check(after.load[0] != gx::kNoLoad && f->loads[after.load[0]].tag == 0x80003000, "a whole load after it names the slot's load again");
}

const rt::FunctionEntry kNoFunctions[] = {{0x80004000u, [](rt::Cpu&) {}}};
const rt::FunctionEntry kWrapped[] = {
    {0x800070E0u, visibility_original}, {0x8004C128u, life_bar_original}, {0x8004FEA8u, doorways_original}, {0x801DA638u, texgen_original}};

void test_texture_expiry() {
    gx::Frame frame;
    uint32_t bp[256]{};
    bp[0x88] = (6u << 20) | (3u << 10) | 3u;  // a 4x4 RGBA8 texture
    const auto use = [&](uint32_t address) {
        bp[0x94] = address >> 5;
        uint32_t width = 0, height = 0;
        return gx::texture_for(bp, 0, frame, width, height);
    };
    const auto released = [&](int32_t id) {
        return std::find(frame.released.begin(), frame.released.end(), id) != frame.released.end();
    };
    constexpr uint32_t kBase = 0x54000;
    const int32_t idle = use(kBase), active = use(kBase + 64);
    const int32_t idle_copy = gx::texture_from_copy(kBase + 128, 4, 4, 6, frame);
    const int32_t active_copy = gx::texture_from_copy(kBase + 192, 4, 4, 6, frame);
    for (unsigned i = 0; i < 300; ++i) gx::textures_end_frame(frame);
    check(use(kBase + 64) == active && use(kBase + 192) == active_copy, "a later cache hit refreshes both kinds of texture");
    for (unsigned i = 0; i < 300; ++i) gx::textures_end_frame(frame);
    check(!released(idle) && !released(idle_copy), "unused texture entries are retained for 600 frames");
    gx::textures_end_frame(frame);
    check(released(idle), "unused texture entries are released on frame 601");
    // An EFB copy exists only on the GPU (its memory never got the copy's texels): unused, it stays
    // while its memory holds what it did.
    check(!released(idle_copy), "an unused EFB copy whose memory is unchanged is kept");
    check(!released(active) && !released(active_copy), "refreshed texture entries keep their own deadline");
    for (unsigned i = 0; i < 299; ++i) gx::textures_end_frame(frame);
    check(!released(active) && !released(active_copy), "refreshed entries remain until 600 frames after their hit");
    gx::textures_end_frame(frame);
    check(released(active), "refreshed entries expire on their new deadline");
    check(!released(active_copy), "a refreshed EFB copy with unchanged memory is kept past its deadline");
    for (unsigned i = 0; i < 1200; ++i) gx::textures_end_frame(frame);
    check(!released(idle_copy) && !released(active_copy), "unchanged EFB copies are kept however long they go unused");
    // The game writes over one copy's memory: it can never be found again, so it goes at a sweep.
    rt::guest_ptr(0x80000000u | (kBase + 192))[5] ^= 0x5Au;
    for (unsigned i = 0; i < 601; ++i) gx::textures_end_frame(frame);
    check(released(active_copy), "an unused EFB copy goes once its memory has changed");
    check(!released(idle_copy), "...and only that one");
    check(use(kBase + 128) == idle_copy, "an EFB copy kept unused is found again at its address");
}

void test_indexed_tiles() {
    // Exercise the expanded palette with right and bottom clipped tiles,
    // including a C4 row whose last pixel uses only the high nibble.
    for (unsigned format : {8u, 9u}) {
        const bool four_bit = format == 8;
        const unsigned tile_height = four_bit ? 8 : 4;
        const unsigned row_bytes = four_bit ? 4 : 8;
        const unsigned width = four_bit ? 11 : 35;
        const unsigned height = four_bit ? 9 : 31;
        const unsigned tile_columns = (width + 7) / 8;
        std::vector<uint8_t> src(gx::texture_bytes(format, width, height));
        for (unsigned i = 0; i < src.size(); ++i) src[i] = uint8_t(i * 47 + 17);
        std::array<uint8_t, 512> palette{};
        for (unsigned i = 0; i < 256; ++i) {
            palette[2 * i] = uint8_t(255 - i);
            palette[2 * i + 1] = uint8_t(i);
        }
        std::vector<uint8_t> image(width * height * 4 + 8, 0xCB);
        gx::decode_texture(format, src.data(), width, height, palette.data(), 0, image.data() + 4);
        bool match = true;
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                const unsigned tile = (y / tile_height) * tile_columns + x / 8;
                const unsigned row = tile * 32 + (y % tile_height) * row_bytes;
                const unsigned value = four_bit ? (src[row + (x % 8) / 2] >> ((x & 1) ? 0 : 4)) & 15
                                                : src[row + x % 8];
                const uint8_t index = uint8_t(value);
                const uint8_t expected[] = {index, index, index, uint8_t(255 - index)};
                match &= std::memcmp(expected, image.data() + 4 + (y * width + x) * 4, sizeof expected) == 0;
            }
        }
        check(match, four_bit ? "GX C4 clipped tile palette lookup" : "GX C8 clipped tile palette lookup");
        for (unsigned i = 0; i < 4; ++i)
            check(image[i] == 0xCB && image[image.size() - i - 1] == 0xCB,
                  "GX indexed decode stays inside the output rectangle");
    }
}

void test_cmpr_palette_modes() {
    // A 7x5 tile clips the right and bottom blocks. The selector row visits
    // all four palette entries, including the transparent averaged colour.
    const std::array<uint8_t, 32> src{
        0xf8, 0x00, 0x00, 0x1f, 0x1b, 0x1b, 0x1b, 0x1b,
        0x00, 0x1f, 0xf8, 0x00, 0x1b, 0x1b, 0x1b, 0x1b,
        0x07, 0xe0, 0x07, 0xe0, 0x1b, 0x1b, 0x1b, 0x1b,
        0x00, 0x1f, 0xf8, 0x00, 0xff, 0xff, 0xff, 0xff,
    };
    constexpr uint8_t colors[4][4][4] = {
        {{255, 0, 0, 255}, {0, 0, 255, 255}, {159, 0, 95, 255}, {95, 0, 159, 255}},
        {{0, 0, 255, 255}, {255, 0, 0, 255}, {127, 0, 127, 255}, {127, 0, 127, 0}},
        {{0, 255, 0, 255}, {0, 255, 0, 255}, {0, 255, 0, 255}, {0, 255, 0, 0}},
        {{127, 0, 127, 0}, {127, 0, 127, 0}, {127, 0, 127, 0}, {127, 0, 127, 0}},
    };
    std::array<uint8_t, 7 * 5 * 4 + 2> image{};
    image.front() = 0xa5;
    image.back() = 0x5a;
    gx::decode_texture(14, src.data(), 7, 5, nullptr, 0, image.data() + 1);
    bool match = true;
    for (unsigned y = 0; y < 5; ++y) {
        for (unsigned x = 0; x < 7; ++x) {
            const unsigned block = (y / 4) * 2 + x / 4;
            match &= std::memcmp(image.data() + 1 + (y * 7 + x) * 4, colors[block][x % 4], 4) == 0;
        }
    }
    check(match, "CMPR opaque and transparent palette modes in clipped blocks");
    check(image.front() == 0xa5 && image.back() == 0x5a, "CMPR decode stays inside the output rectangle");
}

void test_rgb16_tiles() {
    // Each 4x4 block has the same four source words, shifted by one entry
    // between blocks. Compare the whole 7x5 image, including clipped edges.
    constexpr std::array<uint16_t, 4> words{0xf800, 0x07e0, 0x481f, 0x8000};
    constexpr uint8_t expected[2][4][4] = {
        {{255, 0, 0, 255}, {0, 255, 0, 255}, {74, 0, 255, 255}, {132, 0, 0, 255}},
        {{247, 0, 0, 255}, {119, 238, 0, 0}, {136, 17, 255, 146}, {0, 0, 0, 255}},
    };
    std::array<uint8_t, 128> src{};
    for (unsigned block = 0; block < 4; ++block) {
        for (unsigned i = 0; i < 16; ++i) {
            const uint16_t word = words[(block + i) % words.size()];
            src[block * 32 + i * 2] = uint8_t(word >> 8);
            src[block * 32 + i * 2 + 1] = uint8_t(word);
        }
    }
    for (unsigned format = 4; format <= 5; ++format) {
        std::array<uint8_t, 7 * 5 * 4 + 2> image{};
        image.front() = 0xa5;
        image.back() = 0x5a;
        gx::decode_texture(format, src.data(), 7, 5, nullptr, 0, image.data() + 1);
        bool match = true;
        for (unsigned y = 0; y < 5; ++y) {
            for (unsigned x = 0; x < 7; ++x) {
                const unsigned block = (y / 4) * 2 + x / 4;
                const unsigned index = (block + x) % 4;
                match &= std::memcmp(image.data() + 1 + (y * 7 + x) * 4, expected[format - 4][index], 4) == 0;
            }
        }
        check(match, format == 4 ? "RGB565 full and clipped tiles" : "RGB5A3 full and clipped tiles");
        check(image.front() == 0xa5 && image.back() == 0x5a, "16-bit texture decode stays inside the output rectangle");
    }
}

void test_rgba8_tiles() {
    // A 7x6 image has one full tile and three clipped tiles. Fill the AR and
    // GB planes with different bytes and check every channel and output guard.
    constexpr unsigned width = 7, height = 6;
    std::array<uint8_t, 4 * 64> src{};
    for (unsigned i = 0; i < src.size(); ++i) src[i] = uint8_t(i);
    std::array<uint8_t, width * height * 4 + 2> image{};
    image.front() = 0xD1;
    image.back() = 0xE2;
    gx::decode_texture(6, src.data(), width, height, nullptr, 0, image.data() + 1);

    bool pixels_match = true;
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const unsigned tile = (y / 4) * 2 + x / 4;
            const unsigned ar = tile * 64 + ((y % 4) * 4 + x % 4) * 2;
            const uint8_t expected[] = {src[ar + 1], src[ar + 32], src[ar + 33], src[ar]};
            pixels_match &= std::memcmp(expected, image.data() + 1 + (y * width + x) * 4, sizeof expected) == 0;
        }
    }
    check(pixels_match, "full and clipped GX RGBA8 tiles produce the same channel order");
    check(image.front() == 0xD1 && image.back() == 0xE2, "GX RGBA8 decode stays inside the output rectangle");
}

void test_hashes() {
    std::mt19937 random(1);
    std::vector<uint8_t> bytes(1000);
    for (uint8_t& b : bytes) b = uint8_t(random());
    // The vector form makes the plain one's lanes.
    uint64_t vector[8] = {1, 2, 3, 4, 5, 6, 7, 8}, plain[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    billy::hash_detail::stripes(bytes.data() + 1, 15, vector), billy::hash_detail::stripes_plain(bytes.data() + 1, 15, plain);
    check(std::equal(std::begin(vector), std::end(vector), std::begin(plain)), "hash: SSE2 or NEON makes the lanes the plain form does");
    // Every bit counts, wherever it is; so does the length; so does the order of two pieces.
    unsigned missed = 0;
    for (const size_t n : {size_t{1}, size_t{63}, size_t{64}, size_t{65}, size_t{200}, size_t{1000}}) {
        const uint64_t h = billy::hash_bytes(bytes.data(), n);
        for (size_t bit = 0; bit < 8 * n; ++bit) {
            bytes[bit / 8] ^= uint8_t(1u << (bit % 8));
            missed += billy::hash_bytes(bytes.data(), n) == h;
            bytes[bit / 8] ^= uint8_t(1u << (bit % 8));
        }
    }
    check(missed == 0, "hash: a change of any one bit changes it");
    const std::vector<uint8_t> zeros(256);
    check(billy::hash_bytes(zeros.data(), 64) != billy::hash_bytes(zeros.data(), 128) && billy::hash_bytes(zeros.data(), 3) != billy::hash_bytes(zeros.data(), 4),
          "hash: zeros of another length are something else");
    std::vector<uint8_t> turned(bytes.begin() + 64, bytes.begin() + 128);
    turned.insert(turned.end(), bytes.begin(), bytes.begin() + 64);
    check(billy::hash_bytes(turned.data(), 128) != billy::hash_bytes(bytes.data(), 128), "hash: the same pieces in another order are something else");
}

// The intensity formats and the palettes' three, against a plain reading of each texel: whole tiles
// (taken many texels at a time) and clipped ones.
void test_tiles_against_texels() {
    constexpr unsigned width = 27, height = 21;
    const auto nibble = [](unsigned v) { return uint8_t((v & 15) * 17); };
    const auto five = [](unsigned v) { return uint8_t((v & 31) << 3 | (v & 31) >> 2); };
    const auto six = [](unsigned v) { return uint8_t((v & 63) << 2 | (v & 63) >> 4); };
    const auto three = [](unsigned v) { return uint8_t((v & 7) << 5 | (v & 7) << 2 | (v & 7) >> 1); };
    std::array<uint8_t, 512> palette{};
    uint32_t seed = 12345;
    const auto next = [&seed] { return uint8_t((seed = seed * 1664525u + 1013904223u) >> 24); };
    for (uint8_t& b : palette) b = next();
    for (const unsigned format : {0u, 1u, 2u, 3u, 8u, 9u})
        for (unsigned tf = 0; tf < (format >= 8 ? 3u : 1u); ++tf) {
            const unsigned tile_w = format == 3 ? 4 : 8, tile_h = format == 0 || format == 8 ? 8 : 4, across = (width + tile_w - 1) / tile_w;
            std::vector<uint8_t> src(gx::texture_bytes(format, width, height));
            for (uint8_t& b : src) b = next();
            std::vector<uint8_t> image(width * height * 4 + 2, 0x77);
            gx::decode_texture(format, src.data(), width, height, palette.data(), tf, image.data() + 1);
            unsigned wrong = 0;
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const uint8_t* tile = src.data() + 32 * (y / tile_h * across + x / tile_w);
                    const unsigned i = y % tile_h * tile_w + x % tile_w;
                    const unsigned four = tile[i / 2] >> (i & 1 ? 0 : 4) & 15;
                    uint8_t want[4];
                    const auto intensity = [&](uint8_t v, uint8_t a) { want[0] = want[1] = want[2] = v, want[3] = a; };
                    if (format == 0) intensity(nibble(four), nibble(four));
                    else if (format == 1) intensity(tile[i], tile[i]);
                    else if (format == 2) intensity(nibble(tile[i]), nibble(tile[i] >> 4u));
                    else if (format == 3) intensity(tile[2 * i + 1], tile[2 * i]);
                    else {
                        const unsigned index = format == 8 ? four : tile[i], v = unsigned(palette[2 * index]) << 8 | palette[2 * index + 1];
                        if (tf == 0) intensity(uint8_t(v), uint8_t(v >> 8));
                        else if (tf == 1) want[0] = five(v >> 11), want[1] = six(v >> 5), want[2] = five(v), want[3] = 255;
                        else if (v & 0x8000) want[0] = five(v >> 10), want[1] = five(v >> 5), want[2] = five(v), want[3] = 255;
                        else want[0] = nibble(v >> 8), want[1] = nibble(v >> 4), want[2] = nibble(v), want[3] = three(v >> 12);
                    }
                    wrong += std::memcmp(want, image.data() + 1 + 4 * (y * width + x), 4) != 0;
                }
            check(wrong == 0 && image.front() == 0x77 && image.back() == 0x77, "GX tiles decoded many texels at a time are the texels one by one");
        }
    // CMPR: four 4x4 blocks a tile, each two colours, two more made of them, and two bits a texel.
    const unsigned across = (width + 7) / 8;
    std::vector<uint8_t> src(gx::texture_bytes(14, width, height)), image(width * height * 4);
    for (uint8_t& b : src) b = next();
    gx::decode_texture(14, src.data(), width, height, nullptr, 0, image.data());
    unsigned wrong = 0;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            const uint8_t* block = src.data() + 32 * (y / 8 * across + x / 8) + 8 * (y % 8 / 4 * 2 + x % 8 / 4);
            const unsigned v0 = unsigned(block[0]) << 8 | block[1], v1 = unsigned(block[2]) << 8 | block[3];
            const unsigned index = unsigned(block[4 + y % 4]) >> (6 - 2 * (x % 4)) & 3;
            const uint8_t a[3] = {five(v0 >> 11), six(v0 >> 5), five(v0)}, b[3] = {five(v1 >> 11), six(v1 >> 5), five(v1)};
            uint8_t want[4] = {0, 0, 0, uint8_t(index == 3 && v0 <= v1 ? 0 : 255)};
            for (unsigned k = 0; k < 3; ++k)
                want[k] = index == 0 ? a[k] : index == 1 ? b[k] : v0 <= v1 ? uint8_t((a[k] + b[k]) / 2)
                        : index == 2 ? uint8_t((a[k] * 5 + b[k] * 3) / 8) : uint8_t((a[k] * 3 + b[k] * 5) / 8);
            wrong += std::memcmp(want, image.data() + 4 * (y * width + x), 4) != 0;
        }
    check(wrong == 0, "CMPR rows decoded together are the texels one by one");
}

}  // namespace

// The lines a scaled copy makes in the frame buffer, as the games' own library counts them (GXGetNumXfbLines):
// the first, then one each step / 256 of the rest, one more where a step between 128 and 256, halved until it
// is odd, divides the height, and at most 1024. Rounded, 448 lines became 529 for 528, and 228 became 456 for 455.
void test_frame_buffer_lines() {
    static constexpr struct {
        uint32_t height, step, lines;
    } kCases[] = {{448, 217, 528}, {228, 128, 455}, {480, 240, 512}, {480, 256, 480}, {528, 100, 1024}};
    for (const auto& k : kCases) {
        Gx g;
        g.setup();
        g.BP(0x49, 0), g.BP(0x4A, 639u | ((k.height - 1) << 10)), g.BP(0x4B, 0x00500000u >> 5), g.BP(0x4D, 640 / 16), g.BP(0x4E, k.step);
        const uint32_t cmd = (1u << 14) | (1u << 10);  // to the frame buffer, scaled
        g.BP(0x52, cmd);
        gx::record_copy(g.regs(), cmd);
        uint32_t lines = 0;
        while (auto f = gx::next_frame(0))
            for (const auto& c : f->copies)
                if (c.to_xfb) lines = c.dest_height;
        const std::string what = std::to_string(k.height) + " lines copied at a step of " + std::to_string(k.step) + "/256 make " +
                                 std::to_string(k.lines) + " (" + std::to_string(lines) + ")";
        check(lines == k.lines, what.c_str());
    }
}

int main() {
    qilin::set_running_build(qilin::pinned_build());  // (the places of GEZE8P, the build these tests are written for: builds.cpp)
    test_rgba8_tiles();
    test_hashes();
    test_tiles_against_texels();
    test_rgb16_tiles();
    test_cmpr_palette_modes();
    test_indexed_tiles();
    rt::init({kNoFunctions, {}, kWrapped});  // guest memory; the wrapped functions' stand-ins
    gx::set_rendering(true);       // (frames are kept for whoever takes them: here, the test)
    test_hud();
    test_insets();
    test_frames();
    test_game_side();
    test_visibility();
    test_life_bar();
    test_aspects();
    test_partial_matrix();
    test_texture_expiry();
    test_frame_buffer_lines();
    if (g_failures) {
        std::printf("enhance_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("enhance_test: all checks passed");
    return 0;
}
