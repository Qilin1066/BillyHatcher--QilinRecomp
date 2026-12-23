// A frame's shape and the HUD's place on a widened picture. The game's cameras
// are widened (enhance.cpp) and its 640x480 frame is shown stretched; the 3D
// comes out right, and whatever is drawn flat (an orthographic projection, or
// the game's own 2D: a perspective one through a screen-space matrix, which
// lands on the same pixels whatever the aspect) is too wide by the same factor.
// A flat draw is squeezed across by k = 1/widening about an anchor, through a
// copy of its state's projection that only it uses: row 0 becomes k row 0 +
// anchor (1 - k) row 3, so x' = k x + anchor (1 - k) w in clip space (w is 1 in
// an orthographic projection).
//
// Which frames are wide: those holding a scene, perspective drawing whose
// viewports reach across nine tenths of the frame (one camera, or split
// screen's views side by side), each viewport at least two fifths of the
// frame both ways (the shadows' 128x128 frustum doesn't count). Any other
// frame (menus, loading screens, movies, a menu's model in a small window) is
// shown 4:3, and a camera the perspective setter widened in it is narrowed
// back the same way, its projection's first row times the widening.
//
// What's left alone: draws that fill their view's width (fades, wipes, the
// screen effects' quads, letterbox bars, backgrounds: nine tenths or more),
// and draws a later texture copy of the frame reads back (an effect's work
// area, not the HUD).
//
// A view is the draw's viewport cut by its scissor box, so a player's HUD in
// a half or a quarter of the screen keeps to it. A small scissor is a clip,
// not a view (a 2D layout scissoring a pane to its box): such a draw is
// measured against the view it lies in (a port: a scissor covering most of
// its viewport both ways, from any draw of the frame), only its part inside
// the clip counts, and the clip is squeezed with it.
//
// Draws on one line (most of their height shared, no more than 3% of the
// view's width apart) are one part and move together, so a line of text or
// an icon and its number aren't pulled apart.
//
// The HUD moved in from the screen's edges (the settings' custom placement,
// as Simpsons Road Rage QilinRecomp has it): in a frame holding a scene, at
// the game's own shape or widened, a part at a side of its view (not reaching
// its middle) is moved toward the middle by a share of the view's width, and
// one also in the top or bottom third by a share of its height, through the
// same copy of the projection (a translation added to rows 0 and 1).
#include "hud.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>

namespace billy::hud {
namespace {

std::atomic<Place> g_place{Place::edges};
std::atomic<float> g_inset_across{0.0f}, g_inset_down{0.0f};  // fractions of the view (set_insets)
// Set on the main thread (enhance.cpp's set_aspect, whenever the settings change), read on the
// recording thread at each frame's end: atomic.
std::atomic<float (*)()> g_widening{nullptr};
std::atomic<void (*)(uint64_t, float)> g_shown{nullptr};
std::atomic<bool (*)(const gx::Frame&, const gx::Draw&)> g_follows{nullptr};
std::atomic<bool (*)(const gx::Draw&)> g_screen{nullptr};
std::atomic<double (*)()> g_log_clock{nullptr};
// BILLY_HUD_LOG (hud.hpp): whether this frame is logged. Asked once per frame, on the recording thread.
bool g_logging = false;
bool log_this_frame() {
    struct Wanted {
        double from = -1;
        unsigned frames = 0;
    };
    static const Wanted wanted = [] {
        Wanted w;
        if (const char* text = std::getenv("BILLY_HUD_LOG"); text && *text) {
            unsigned n = 1;
            if (std::sscanf(text, "%lf:%u", &w.from, &n) >= 1 && std::isfinite(w.from)) w.frames = std::clamp(n, 1u, 8u);
            else std::fprintf(stderr, "BILLY_HUD_LOG=%s: expected <seconds>[:<frames>]; nothing is logged\n", text);
        }
        return w;
    }();
    static unsigned logged = 0;
    if (logged >= wanted.frames) return false;
    const auto clock = g_log_clock.load(std::memory_order_relaxed);
    if (!clock || clock() < wanted.from) return false;
    ++logged;
    return true;
}
// Drawn flat: an orthographic projection, or a perspective one through a screen-space matrix.
bool flat(const gx::State& s, const gx::Draw& d) {
    if (s.projection[3][3] == 1.0f) return true;
    const auto screen = g_screen.load(std::memory_order_relaxed);
    return screen && screen(d);
}

constexpr float kFills = 0.9f;     // of the view's width: not a part of the HUD (where it reaches the sides, or is tall)
// EFB pixels: this near a side reaches it. Fades, wipes and bars are drawn to the view's edges or
// past them; Billy's dialogue box, 97.6% of the width, stands 10 pixels in at the left and 4.9 at
// the right (BILLY_HUD_LOG), so a share of the width (3%) took it for a bar.
constexpr float kSidePx = 1.0f;
constexpr float kLineGap = 0.03f;  // of the view's width: pieces of one line
constexpr float kReaches = 0.05f;  // of the view's width: a part this near the middle reaches it
constexpr float kPort = 0.45f;     // of the viewport, both ways: a scissor this large bounds a view (a quarter is 0.498)

// A state made from another for some of its draws, added to the frame: its info (the matrices it
// holds and its view, for pictures between frames) is that one's. Returns its index.
uint32_t push_like(gx::Frame& f, const gx::State& s, uint32_t from) {
    const uint32_t to = uint32_t(f.states.size());
    f.states.push(s);
    if (f.state_info.size() == to && from < to) {
        const gx::StateInfo info = f.state_info[from];
        f.state_info.push_back(info);
    }
    return to;
}

struct Box {
    float x0, y0, x1, y1;  // EFB pixels
};

// The draw's viewport, and that cut by its scissor box.
Box viewport_of(const gx::Draw& d) {
    const float x = d.viewport[0], y = d.viewport[1], w = d.viewport[2], h = d.viewport[3];
    return {std::min(x, x + w), std::min(y, y + h), std::max(x, x + w), std::max(y, y + h)};
}
Box cut(const Box& v, const gx::Draw& d) {
    return {std::max(v.x0, float(d.scissor[0])), std::max(v.y0, float(d.scissor[1])), std::min(v.x1, float(d.scissor[0] + d.scissor[2])),
            std::min(v.y1, float(d.scissor[1] + d.scissor[3]))};
}
// Whether the draw's scissor bounds a view (the screen, a half, a quarter) rather than clipping a pane.
bool is_port(const gx::Draw& d) {
    const Box v = viewport_of(d);
    return float(d.scissor[2]) >= kPort * (v.x1 - v.x0) && float(d.scissor[3]) >= kPort * (v.y1 - v.y0);
}

struct Flat {
    uint32_t draw;
    float left, right;     // the view, EFB pixels
    float top, bottom;
    float x0, x1, y0, y1;  // the draw's extent (inside its clip), EFB pixels
    float sign;            // the vertex shader's flip of x (the viewport's width negative)
    float flip;            // and of y (as the extent's y is found)
    bool follows;
    bool clip;             // its scissor clips a pane: squeezed with it
};

// The extent of a draw's vertices as the vertex shader places them (of `count` of its indices from
// `from`, where given: a piece of it).
template <class V>
void extent(const gx::Frame& f, const gx::Draw& d, const gx::State& s, const V* v, float lo[2], float hi[2], uint32_t from = 0,
            uint32_t count = ~0u) {
    const auto one = [&](const V& p) {
        const uint32_t row = gx::vertex_matrices(d, p)[0] & 63u;
        float view[4] = {0, 0, 0, 1};
        for (unsigned k = 0; k < 3; ++k) {
            const float* m = s.posmtx[std::min(row + k, 63u)];
            view[k] = m[0] * p.pos[0] + m[1] * p.pos[1] + m[2] * p.pos[2] + m[3];
        }
        const float* q = s.projection[3];  // w: 1 in an orthographic projection; a screen-space draw's is its depth
        const float w = q[0] * view[0] + q[1] * view[1] + q[2] * view[2] + q[3];
        if (!(w > 0)) return;
        for (unsigned a = 0; a < 2; ++a) {
            const float* r = s.projection[a];
            const float c = (r[0] * view[0] + r[1] * view[1] + r[2] * view[2] + r[3]) / w;
            lo[a] = std::min(lo[a], c), hi[a] = std::max(hi[a], c);
        }
    };
    const uint32_t end = from + std::min(count, d.index_count - std::min(from, d.index_count));
    if (d.direct)
        for (uint32_t i = from; i < end; ++i) one(v[d.first_index + i]);
    else
        for (uint32_t i = from; i < end; ++i) one(v[f.indices[d.first_index + i]]);
}
// The same for any of the vertex layouts.
void extent_of(const gx::Frame& f, const gx::Draw& d, const gx::State& s, float lo[2], float hi[2], uint32_t from = 0, uint32_t count = ~0u) {
    if (d.pipeline.small_vertices == gx::kLayoutGround) extent(f, d, s, f.ground.data(), lo, hi, from, count);
    else if (d.pipeline.small_vertices == gx::kLayoutLit) extent(f, d, s, f.lit.data(), lo, hi, from, count);
    else if (d.pipeline.small_vertices == gx::kLayoutTiny) extent(f, d, s, f.tiny.data(), lo, hi, from, count);
    else if (d.pipeline.small_vertices) extent(f, d, s, f.small.data(), lo, hi, from, count);
    else extent(f, d, s, f.vertices.data(), lo, hi, from, count);
}

}  // namespace

void set_place(Place p) { g_place.store(p, std::memory_order_relaxed); }
void set_insets(float across, float down) {
    g_inset_across.store(std::clamp(across, 0.0f, 0.25f), std::memory_order_relaxed);
    g_inset_down.store(std::clamp(down, 0.0f, 0.25f), std::memory_order_relaxed);
}

bool inset_of(float left, float right, float top, float bottom, float x0, float x1, float y0, float y1, float across, float down,
              float& dx, float& dy) {
    dx = dy = 0;
    const float width = right - left, height = bottom - top;
    if (!(width > 0) || !(height > 0) || !(across > 0 || down > 0)) return false;
    if (std::min(x1, right) - std::max(x0, left) >= kFills * width) return false;  // (wide: a panel, about the middle, or filling the view)
    const float centre = 0.5f * (x0 + x1), middle = 0.5f * (left + right), reach = kReaches * width;
    // At a side, and not reaching the middle (anchor_of keeps such a part about the middle).
    if (centre < left + width / 3 && x1 < middle - reach) dx = across * width;
    else if (centre > right - width / 3 && x0 > middle + reach) dx = -across * width;
    else return false;
    const float level = 0.5f * (y0 + y1);
    if (level < top + height / 3) dy = down * height;
    else if (level > bottom - height / 3) dy = -down * height;
    return dx != 0 || dy != 0;
}
void set_widening_source(float (*source)()) { g_widening.store(source, std::memory_order_relaxed); }
void set_shown_sink(void (*sink)(uint64_t, float)) { g_shown.store(sink, std::memory_order_relaxed); }
void set_follows_world(bool (*source)(const gx::Frame&, const gx::Draw&)) { g_follows.store(source, std::memory_order_relaxed); }
void set_screen_space(bool (*source)(const gx::Draw&)) { g_screen.store(source, std::memory_order_relaxed); }

bool anchor_of(Place p, float left, float right, float x0, float x1, bool follows_world, float& anchor) {
    const float width = right - left;
    if (!(width > 0)) return false;
    const float centre = 0.5f * (x0 + x1), middle = 0.5f * (left + right), reach = kReaches * width;
    // A mark over something in the scene (the lock-on cursor): the game places it at the 4:3
    // picture's pixels about the view's middle, where what it marks is drawn at 4:3. Squeezed
    // about the middle it lands where that is drawn on the wider picture, at its own proportions,
    // whatever the HUD's place (stretched or about its own centre, it stood off its target).
    if (follows_world) {
        anchor = middle;
        return true;
    }
    if (p == Place::stretched) return false;
    if (p == Place::middle) anchor = middle;
    // Mostly at a side but reaching the view's middle (Mario Kart's countdown: speed lines trail its number
    // from the left to the middle): about the middle, so the inner end stays where it was drawn and
    // what it leads to (the number: perspective, never squeezed) keeps it. Pulled to the edge, the
    // lines were left as stray bands across the view.
    else if (centre < left + width / 3) anchor = x1 >= middle - reach ? middle : left;
    else if (centre > right - width / 3) anchor = x0 <= middle + reach ? middle : right;
    // In the middle third: about the view's middle, so what is laid out around it stays
    // together. About each part's own centre, parts kept their stretched places and drifted
    // apart (Mario Kart's end-of-race menu: its stars, each with its trail, stood far out from the text).
    else anchor = middle;
    return true;
}

bool fills_view(float left, float right, float top, float bottom, float x0, float x1, float y0, float y1) {
    const float width = right - left, height = bottom - top;
    if (!(width > 0) || std::min(x1, right) - std::max(x0, left) < kFills * width) return false;
    // Across the view, side to side (a fade, a wipe, a letterbox bar), or most of its height (a backdrop).
    return (x0 <= left + kSidePx && x1 >= right - kSidePx) || std::min(y1, bottom) - std::max(y0, top) >= 0.5f * height;
}

bool was_widened(float p00, float p11, float width, float height, float widening) {
    if (!(p00 != 0) || !(height != 0) || !(width != 0)) return false;
    const float drawn = std::fabs(p11 / p00), port = std::fabs(width / height);  // aspects: the projection's, the viewport's
    return std::fabs(std::log(drawn / (port * widening))) < std::fabs(std::log(drawn / port));
}

namespace {

// The frame's size: its copy to the frame buffer's source (else the console's 640x480).
void frame_size(const gx::Frame& f, float& width, float& height) {
    width = 640.0f, height = 480.0f;
    for (const gx::Copy& c : f.copies)
        if (c.to_xfb && c.src[2] > 0 && c.src[3] > 0) width = float(c.src[2]), height = float(c.src[3]);
}

// Whether the frame holds a scene: perspective drawing whose views (each viewport as its scissor
// box lets it be drawn), each two fifths of the frame both ways or more, reach across nine tenths
// of its width. (By the viewport alone, a model drawn through a full-screen viewport but clipped
// by its scissor to a menu's panel, a preview in a window, made the whole menu a scene: shown
// wide, its 2D placed as a HUD and the model stretched.)
bool has_scene(const gx::Frame& f) {
    float width, height;
    frame_size(f, width, height);
    float lo = 1e30f, hi = -1e30f;
    thread_local gx::State s;
    uint32_t s_at = ~0u;
    for (const gx::Draw& d : f.draws) {
        const Box v = cut(viewport_of(d), d);
        const float vw = v.x1 - v.x0, vh = v.y1 - v.y0;
        if (!(vw >= 0.4f * width) || !(vh >= 0.4f * height)) continue;
        if (v.x0 >= lo && v.x1 <= hi) continue;  // (inside what's found: no need to look at its state)
        if (d.state != s_at) f.states.resolve(d.state, s), s_at = d.state;
        if (flat(s, d)) continue;
        lo = std::min(lo, v.x0), hi = std::max(hi, v.x1);
        if (hi - lo >= 0.9f * width) return true;
    }
    return false;
}

// A frame shown 4:3: each camera the perspective setter widened in it narrowed back (a copy of
// its state with the projection's first row times the widening).
void narrow(gx::Frame& f, float w) {
    struct Made {
        uint32_t from, to;
    };
    thread_local std::vector<Made> made;
    made.clear();
    thread_local gx::State s;
    uint32_t s_at = ~0u;
    for (gx::Draw& d : f.draws) {
        const auto same = std::find_if(made.begin(), made.end(), [&](const Made& m) { return m.from == d.state; });
        if (same != made.end()) {
            d.state = same->to;
            continue;
        }
        if (d.state != s_at) f.states.resolve(d.state, s), s_at = d.state;
        if (flat(s, d) || !was_widened(s.projection[0][0], s.projection[1][1], d.viewport[2], d.viewport[3], w)) continue;
        gx::State narrowed = f.states[d.state];
        for (unsigned c = 0; c < 4; ++c) narrowed.projection[0][c] *= w;
        const uint32_t to = push_like(f, narrowed, d.state);
        made.push_back({d.state, to});
        d.state = to;
    }
}

// A clip-space extent in EFB pixels, as the vertex shader and the viewport place it.
Box efb_box(const gx::Draw& d, const gx::State& s, const float lo[2], const float hi[2]) {
    const float sign = s.pixel_center[0] < 0 ? -1.0f : 1.0f, flip = s.pixel_center[1] < 0 ? 1.0f : -1.0f;
    const float a = d.viewport[0] + (sign * lo[0] + 1) * 0.5f * d.viewport[2], b = d.viewport[0] + (sign * hi[0] + 1) * 0.5f * d.viewport[2];
    const float ya = d.viewport[1] + (1 - flip * lo[1]) * 0.5f * d.viewport[3], yb = d.viewport[1] + (1 - flip * hi[1]) * 0.5f * d.viewport[3];
    return {std::min(a, b), std::min(ya, yb), std::max(a, b), std::max(ya, yb)};
}

// A flat draw that fills its view but is pieces apart, one of them a bar across it and another
// something short of the sides: each piece its own draw, so the bar is left alone and the rest is
// the HUD's. (The battle timer's backing, a dark oval about the middle, is one draw with the blue
// line between the two players' halves: as a bar the whole draw was left stretched, and at 21:9 the
// oval stood 1.75 times as wide as the numbers on it.) Pieces are runs of triangles each sharing a
// corner with the one before; only triangle lists are cut (a strip's triangles share their
// neighbours' vertices).
void split_bars(gx::Frame& f) {
    constexpr uint32_t kMostTriangles = 64, kMostPieces = 8;
    struct Piece {
        uint32_t from, count;
        Box box;
    };
    thread_local std::vector<Piece> pieces;
    thread_local gx::State s;
    uint32_t s_at = ~0u;
    for (uint32_t pi = 0; pi < f.packets.size(); ++pi) {
        if (f.packets[pi].kind != gx::Packet::kDraw) continue;
        const uint32_t di = f.packets[pi].index;
        {
            const gx::Draw& d = f.draws[di];
            if (d.pipeline.topology != 0 || d.direct == 2 || d.index_count < 6 || d.index_count % 3 != 0 || d.index_count / 3 > kMostTriangles ||
                !is_port(d))
                continue;
            if (d.state != s_at) f.states.resolve(d.state, s), s_at = d.state;
            if (!flat(s, d)) continue;
            const Box view = cut(viewport_of(d), d);
            float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
            extent_of(f, d, s, lo, hi);
            if (!std::isfinite(lo[0]) || !std::isfinite(hi[0]) || !std::isfinite(lo[1]) || !std::isfinite(hi[1])) continue;
            const Box all = efb_box(d, s, lo, hi);
            if (!fills_view(view.x0, view.x1, view.y0, view.y1, all.x0, all.x1, all.y0, all.y1)) continue;
            pieces.clear();
            bool too_many = false;
            float before[3][2] = {};  // the last triangle's corners, clip space
            for (uint32_t t = 0; t < d.index_count && !too_many; t += 3) {
                float corner[3][2];
                float tlo[2] = {1e30f, 1e30f}, thi[2] = {-1e30f, -1e30f};
                for (uint32_t k = 0; k < 3 && !too_many; ++k) {
                    float plo[2] = {1e30f, 1e30f}, phi[2] = {-1e30f, -1e30f};
                    extent_of(f, d, s, plo, phi, t + k, 1);
                    if (!std::isfinite(plo[0]) || !std::isfinite(plo[1])) too_many = true;  // (a vertex behind the eye: not measured, not cut)
                    corner[k][0] = plo[0], corner[k][1] = plo[1];
                    tlo[0] = std::min(tlo[0], plo[0]), tlo[1] = std::min(tlo[1], plo[1]);
                    thi[0] = std::max(thi[0], plo[0]), thi[1] = std::max(thi[1], plo[1]);
                }
                if (too_many) break;
                const Box b = efb_box(d, s, tlo, thi);
                // One piece while each triangle shares a corner with the one before (a quad's two do;
                // the battle timer's oval lies over its line but shares none of its corners).
                bool shares = false;
                for (const auto& c : corner)
                    for (const auto& e : before) shares = shares || (std::fabs(c[0] - e[0]) < 1e-5f && std::fabs(c[1] - e[1]) < 1e-5f);
                std::memcpy(before, corner, sizeof before);
                if (!pieces.empty() && shares) {
                    Box& last = pieces.back().box;
                    last = {std::min(last.x0, b.x0), std::min(last.y0, b.y0), std::max(last.x1, b.x1), std::max(last.y1, b.y1)};
                    pieces.back().count += 3;
                    continue;
                }
                if (pieces.size() == kMostPieces) too_many = true;
                else pieces.push_back({t, 3, b});
            }
            if (g_logging && !too_many)
                for (const Piece& q : pieces)
                    std::fprintf(stderr, "hud:  draw %u's piece at index %u (%u): %.2f-%.2f x %.2f-%.2f\n", di, q.from, q.count, q.box.x0, q.box.x1, q.box.y0,
                                 q.box.y1);
            if (too_many || pieces.size() < 2) continue;
            const auto fills = [&](const Piece& q) { return fills_view(view.x0, view.x1, view.y0, view.y1, q.box.x0, q.box.x1, q.box.y0, q.box.y1); };
            if (std::none_of(pieces.begin(), pieces.end(), fills) || std::all_of(pieces.begin(), pieces.end(), fills)) continue;
            if (g_logging)
                std::fprintf(stderr, "hud:  draw %u (packet %u) is %zu pieces, a bar among them: cut\n", di, pi, pieces.size());
        }
        // The first piece keeps the draw; the others follow it as draws and packets of their own.
        const uint32_t whole_first = f.draws[di].first_index;
        f.draws[di].index_count = pieces[0].count;
        for (uint32_t k = 1; k < pieces.size(); ++k) {
            gx::Draw piece = f.draws[di];
            piece.first_index = whole_first + pieces[k].from;
            piece.index_count = pieces[k].count;
            const uint32_t at = uint32_t(f.draws.size());
            f.draws.push_back(piece);
            f.packets.insert(f.packets.begin() + pi + k, gx::Packet{gx::Packet::kDraw, at});
            if (f.z_at > int32_t(pi)) ++f.z_at;  // (the depth kept after the same draws)
        }
        pi += uint32_t(pieces.size()) - 1;
    }
}

// The flat parts placed: squeezed back to their proportions on a picture `w` times wider than the
// game drew it for (1: not widened), and moved in by the insets (fractions of the view).
void squeeze(gx::Frame& f, float w, Place p, float across, float down) {
    split_bars(f);

    // The frame's views: what any draw's scissor bounds when it covers most of its viewport.
    thread_local std::vector<Box> ports;
    ports.clear();
    for (const gx::Packet& pk : f.packets) {
        if (pk.kind != gx::Packet::kDraw) continue;
        const gx::Draw& d = f.draws[pk.index];
        if (!is_port(d)) continue;
        const Box b = cut(viewport_of(d), d);
        if (!(b.x1 > b.x0) || !(b.y1 > b.y0)) continue;
        if (std::none_of(ports.begin(), ports.end(), [&](const Box& q) { return q.x0 == b.x0 && q.y0 == b.y0 && q.x1 == b.x1 && q.y1 == b.y1; }))
            ports.push_back(b);
    }

    // The texture copies (an effect reading back its work area), by their packets: looked at for
    // the flat draws before each (once each, not the frame's every packet for every flat draw).
    struct Read {
        uint32_t packet;
        float x0, y0, x1, y1;
    };
    thread_local std::vector<Read> reads;
    reads.clear();
    for (uint32_t pj = 0; pj < f.packets.size(); ++pj) {
        if (f.packets[pj].kind != gx::Packet::kCopy) continue;
        const gx::Copy& c = f.copies[f.packets[pj].index];
        if (!c.to_xfb && !c.from_depth)
            reads.push_back({pj, float(c.src[0]), float(c.src[1]), float(c.src[0] + c.src[2]), float(c.src[1] + c.src[3])});
    }

    thread_local std::vector<Flat> flats;
    flats.clear();
    thread_local gx::State s;  // the draw's state (the frame keeps them as blocks)
    uint32_t s_at = ~0u;
    for (uint32_t pi = 0; pi < f.packets.size(); ++pi) {
        if (f.packets[pi].kind != gx::Packet::kDraw) continue;
        const gx::Draw& d = f.draws[f.packets[pi].index];
        if (d.state != s_at) f.states.resolve(d.state, s), s_at = d.state;
        if (!flat(s, d) || d.index_count == 0) continue;  // perspective: the cameras' business
        float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
        extent_of(f, d, s, lo, hi);
        if (!std::isfinite(lo[0]) || !std::isfinite(hi[0]) || !std::isfinite(lo[1]) || !std::isfinite(hi[1])) continue;
        Flat fl{};
        fl.draw = f.packets[pi].index;
        fl.sign = s.pixel_center[0] < 0 ? -1.0f : 1.0f;
        const float vx = d.viewport[0], vw = d.viewport[2];
        const float a = vx + (fl.sign * lo[0] + 1) * 0.5f * vw, b = vx + (fl.sign * hi[0] + 1) * 0.5f * vw;
        fl.x0 = std::min(a, b), fl.x1 = std::max(a, b);
        const float flip = s.pixel_center[1] < 0 ? 1.0f : -1.0f;  // (the shader's, then Vulkan's y down)
        fl.flip = flip;
        const float ya = d.viewport[1] + (1 - flip * lo[1]) * 0.5f * d.viewport[3], yb = d.viewport[1] + (1 - flip * hi[1]) * 0.5f * d.viewport[3];
        fl.y0 = std::min(ya, yb), fl.y1 = std::max(ya, yb);
        fl.clip = !is_port(d);
        Box view = cut(viewport_of(d), d);
        if (fl.clip) {
            // A pane's clip: what shows of the draw is inside it, and its view is the smallest port
            // holding the clip's centre (else its viewport).
            fl.x0 = std::max(fl.x0, view.x0), fl.x1 = std::min(fl.x1, view.x1);
            fl.y0 = std::max(fl.y0, view.y0), fl.y1 = std::min(fl.y1, view.y1);
            if (!(fl.x1 > fl.x0) || !(fl.y1 > fl.y0)) continue;  // nothing of it shows
            const float cx = 0.5f * (view.x0 + view.x1), cy = 0.5f * (view.y0 + view.y1);
            Box in = viewport_of(d);
            float area = 1e30f;
            for (const Box& q : ports)
                if (q.x0 <= cx && cx <= q.x1 && q.y0 <= cy && cy <= q.y1 && (q.x1 - q.x0) * (q.y1 - q.y0) < area)
                    in = q, area = (q.x1 - q.x0) * (q.y1 - q.y0);
            view = in;
        }
        fl.left = view.x0, fl.right = view.x1;
        fl.top = view.y0, fl.bottom = view.y1;
        if (!(fl.right > fl.left)) continue;
        if (g_logging)
            std::fprintf(stderr, "hud:  draw %u (packet %u, %u indices): view %.1f-%.1f x %.1f-%.1f, extent %.2f-%.2f x %.2f-%.2f%s\n", fl.draw, pi,
                         d.index_count, fl.left, fl.right, fl.top, fl.bottom, fl.x0, fl.x1, fl.y0, fl.y1, fl.clip ? " (clipped)" : "");
        if (fills_view(fl.left, fl.right, fl.top, fl.bottom, fl.x0, fl.x1, fl.y0, fl.y1)) {
            if (g_logging) std::fprintf(stderr, "hud:    left alone: fills its view (side to side, or most of its height)\n");
            continue;
        }
        // Read back by a texture copy later in the frame: something's work area.
        const auto later = std::upper_bound(reads.begin(), reads.end(), pi, [](uint32_t at, const Read& r) { return at < r.packet; });
        if (std::any_of(later, reads.end(), [&](const Read& r) { return r.x0 < fl.x1 && r.x1 > fl.x0 && r.y0 < fl.y1 && r.y1 > fl.y0; })) {
            if (g_logging) std::fprintf(stderr, "hud:    left alone: a later texture copy reads it back\n");
            continue;
        }
        const auto follows = g_follows.load(std::memory_order_relaxed);
        fl.follows = follows && follows(f, d);
        flats.push_back(fl);
    }
    if (flats.empty()) return;

    // Lines: a part is the draws that sit side by side in one view.
    thread_local std::vector<uint32_t> part;
    part.resize(flats.size());
    std::iota(part.begin(), part.end(), 0u);
    const auto root = [&](uint32_t i) {
        while (part[i] != i) i = part[i] = part[part[i]];
        return i;
    };
    // Each draw against those after it in its view by their tops, only as far as they start above
    // its bottom (nothing below it shares any of its height): a screen of text, a draw a glyph,
    // compared every draw with every other, thousands of times thousands, on the recording thread.
    thread_local std::vector<uint32_t> order;
    order.resize(flats.size());
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&](uint32_t i, uint32_t j) {
        const Flat& a = flats[i];
        const Flat& b = flats[j];
        if (a.left != b.left) return a.left < b.left;
        if (a.right != b.right) return a.right < b.right;
        return a.y0 != b.y0 ? a.y0 < b.y0 : i < j;
    });
    for (uint32_t oi = 0; oi < order.size(); ++oi) {
        const Flat& a = flats[order[oi]];
        if (a.follows) continue;
        for (uint32_t oj = oi + 1; oj < order.size(); ++oj) {
            const Flat& b = flats[order[oj]];
            if (a.left != b.left || a.right != b.right || !(b.y0 < a.y1)) break;
            if (b.follows) continue;
            const float shared = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
            if (shared < 0.5f * std::min(a.y1 - a.y0, b.y1 - b.y0) || !(shared > 0)) continue;
            if (std::max(a.x0, b.x0) - std::min(a.x1, b.x1) > kLineGap * (a.right - a.left)) continue;
            part[root(order[oi])] = root(order[oj]);
        }
    }
    thread_local std::vector<float> x0, x1, y0, y1;
    x0.assign(flats.size(), 1e30f), x1.assign(flats.size(), -1e30f);
    y0.assign(flats.size(), 1e30f), y1.assign(flats.size(), -1e30f);
    for (uint32_t i = 0; i < flats.size(); ++i) {
        const uint32_t r = root(i);
        x0[r] = std::min(x0[r], flats[i].x0), x1[r] = std::max(x1[r], flats[i].x1);
        y0[r] = std::min(y0[r], flats[i].y0), y1[r] = std::max(y1[r], flats[i].y1);
    }

    // Panels: parts nearly as wide as their view but short of its sides and of half its height (a
    // dialogue box). Such a part is the HUD's, kept about the middle at its proportions; and a part
    // inside one (a button icon drawn on its own) stays with it rather than going to a side. (As
    // backgrounds, Billy's dialogue box and its B icon were stretched across a 21:9 picture while
    // the text stayed in the middle 4:3.)
    thread_local std::vector<uint32_t> panels;
    thread_local std::vector<uint8_t> in_panel;
    panels.clear();
    in_panel.assign(flats.size(), 0);
    for (uint32_t i = 0; i < flats.size(); ++i) {
        const Flat& fl = flats[i];
        if (root(i) == i && x1[i] - x0[i] >= kFills * (fl.right - fl.left) && !fills_view(fl.left, fl.right, fl.top, fl.bottom, x0[i], x1[i], y0[i], y1[i]))
            panels.push_back(i);
    }
    for (uint32_t i = 0; i < flats.size(); ++i) {
        if (root(i) != i || flats[i].follows) continue;
        for (uint32_t q : panels)
            if (q != i && flats[q].left == flats[i].left && flats[q].right == flats[i].right && x0[i] >= x0[q] - 1 && x1[i] <= x1[q] + 1 &&
                y0[i] >= y0[q] - 1 && y1[i] <= y1[q] + 1) {
                in_panel[i] = 1;
                break;
            }
    }

    struct Made {
        uint32_t from, to;
        float anchor, dx, dy;
    };
    thread_local std::vector<Made> made;  // states already copied for an anchor, this frame
    made.clear();
    const bool widened = w > 1.001f;
    for (uint32_t i = 0; i < flats.size(); ++i) {
        const Flat& fl = flats[i];
        const uint32_t r = root(i);
        if (fills_view(fl.left, fl.right, fl.top, fl.bottom, x0[r], x1[r], y0[r], y1[r])) continue;  // (a line grown into a bar)
        float at = 0;
        bool squeezed = widened && anchor_of(p, fl.left, fl.right, x0[r], x1[r], fl.follows, at);
        if (squeezed && in_panel[r]) at = 0.5f * (fl.left + fl.right);  // (its panel's anchor: panels are about the middle)
        float dx = 0, dy = 0;  // the insets' move, EFB pixels (a mark over the scene stays on what it marks)
        const bool moved =
            !fl.follows && !in_panel[r] && inset_of(fl.left, fl.right, fl.top, fl.bottom, x0[r], x1[r], y0[r], y1[r], across, down, dx, dy);
        if (g_logging)
            std::fprintf(stderr, "hud:  draw %u: part %u (%.2f-%.2f x %.2f-%.2f)%s, %s %.2f, moved %.2f, %.2f\n", fl.draw, r, x0[r], x1[r], y0[r], y1[r],
                         fl.follows ? " follows the scene" : "", squeezed ? "squeezed about" : "not squeezed", at, dx, dy);
        if (!squeezed && !moved) continue;
        const float k = squeezed ? 1.0f / w : 1.0f;
        // In the middle 4:3 the HUD's sides are that box's: moved in by a share of its width, not the
        // whole wide picture's (on 32:9 a part went 2.7 times as far, past the middle).
        if (squeezed && p == Place::middle) dx *= k;
        gx::Draw& d = f.draws[fl.draw];
        if (fl.clip) {  // the pane's clip goes with it (to whole EFB pixels, the scissor's unit)
            const int sl = int(std::lround(at + (float(d.scissor[0]) - at) * k + dx));
            const int sr = int(std::lround(at + (float(d.scissor[0] + d.scissor[2]) - at) * k + dx));
            d.scissor[0] = sl, d.scissor[2] = std::max(1, sr - sl);
            d.scissor[1] += int(std::lround(dy));
        }
        const float anchor = squeezed ? fl.sign * ((at - d.viewport[0]) / d.viewport[2] * 2 - 1) : 0.0f;  // in clip space, before the flip
        // The move in clip space: x = vx + (sign c + 1) vw / 2, y = vy + (1 - flip c) vh / 2.
        const float cdx = fl.sign * 2 * dx / d.viewport[2], cdy = -fl.flip * 2 * dy / d.viewport[3];
        const auto same = std::find_if(made.begin(), made.end(), [&](const Made& m) {
            return m.from == d.state && m.anchor == anchor && m.dx == cdx && m.dy == cdy;
        });
        if (same != made.end()) {
            d.state = same->to;
            continue;
        }
        gx::State placed = f.states[d.state];
        // x' = k x + anchor (1 - k) w + dx w: row 0 times k plus row 3 (w) times anchor (1 - k) + dx;
        // y' = y + dy w.
        float* row = placed.projection[0];
        float* row1 = placed.projection[1];
        const float* wrow = placed.projection[3];
        for (unsigned c = 0; c < 4; ++c) {
            row[c] = row[c] * k + wrow[c] * (anchor * (1 - k) + cdx);
            row1[c] += wrow[c] * cdy;
        }
        const uint32_t to = push_like(f, placed, d.state);
        made.push_back({d.state, to, anchor, cdx, cdy});
        d.state = to;
    }
}

}  // namespace

void set_log_clock(double (*seconds)()) { g_log_clock.store(seconds, std::memory_order_relaxed); }

float place(gx::Frame& f) {
    const auto widening = g_widening.load(std::memory_order_relaxed);
    const float w = widening ? widening() : 1.0f;
    g_logging = log_this_frame();
    if (g_logging) {
        float width, height;
        frame_size(f, width, height);
        std::fprintf(stderr, "hud: frame %llu, %.0fx%.0f, widening %.3f, %s, %zu draws, %zu copies\n", static_cast<unsigned long long>(f.serial), width,
                     height, w, has_scene(f) ? "a scene" : "no scene", f.draws.size(), f.copies.size());
        // The perspective draws too (a panel drawn through a camera isn't the HUD's to place).
        gx::State s;
        for (uint32_t pi = 0; pi < f.packets.size(); ++pi) {
            if (f.packets[pi].kind == gx::Packet::kCopy) {
                const gx::Copy& c = f.copies[f.packets[pi].index];
                std::fprintf(stderr, "hud:  copy (packet %u) %d,%d %dx%d%s%s\n", pi, int(c.src[0]), int(c.src[1]), int(c.src[2]), int(c.src[3]),
                             c.to_xfb ? " to the frame buffer" : "", c.from_depth ? " of depth" : "");
                continue;
            }
            if (f.packets[pi].kind != gx::Packet::kDraw) continue;
            const gx::Draw& d = f.draws[f.packets[pi].index];
            f.states.resolve(d.state, s);
            if (flat(s, d)) continue;  // (squeeze logs those)
            std::fprintf(stderr, "hud:  draw %u (packet %u, %u indices): perspective, viewport %.1f,%.1f %.1fx%.1f, scissor %d,%d %dx%d\n",
                         f.packets[pi].index, pi, d.index_count, d.viewport[0], d.viewport[1], d.viewport[2], d.viewport[3], int(d.scissor[0]),
                         int(d.scissor[1]), int(d.scissor[2]), int(d.scissor[3]));
        }
    }
    float shown = 1.0f;
    const float across = g_inset_across.load(std::memory_order_relaxed), down = g_inset_down.load(std::memory_order_relaxed);
    const bool insets = across > 0 || down > 0;
    const Place p = g_place.load(std::memory_order_relaxed);
    if (w > 1.001f) {
        if (has_scene(f)) {
            shown = w;
            // (Stretched, only marks that follow the scene are placed, and the insets.)
            if (p != Place::stretched || g_follows.load(std::memory_order_relaxed) || insets) squeeze(f, w, p, across, down);
        } else {
            narrow(f, w);
        }
    } else if (insets && has_scene(f)) {
        squeeze(f, 1.0f, p, across, down);  // the game's own shape: only the insets
    }
    if (const auto sink = g_shown.load(std::memory_order_relaxed)) sink(f.serial, shown);
    return shown;
}

}  // namespace billy::hud
