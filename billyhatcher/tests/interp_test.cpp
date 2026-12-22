// billyhatcher_interp_test: which of the older frame's states a state's texture matrices are
// blended from (interp.cpp's pair_textures), on frames made by hand: no window, no GPU, no game
// data. Two materials under one position load each scroll from their own older state, never from
// the other's; a material that came or went, another order, another image, texgen, coordinate
// scale or post-transform matrix leaves the newer frame's matrix as it is. Blender::place (what
// the renderer hands the GPU) is held to Blender::states for each case. (The cases are Mario Kart:
// Double Dash!! QilinRecomp's.)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "interp.hpp"
#include "builds.hpp"

// Only the Blender is exercised: no game matrix loader is installed.
namespace billy::mtxtag {
bool installed() { return false; }
}  // namespace billy::mtxtag

namespace {
namespace gx = billy::gx;
namespace interp = billy::interp;
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}
void identity(float* m) {
    std::fill(m, m + 12, 0.0f);
    m[0] = m[5] = m[10] = 1.0f;
}
gx::StateInfo info(uint16_t view, uint32_t load) {
    gx::StateInfo i{};
    std::fill(std::begin(i.load), std::end(i.load), gx::kNoLoad);
    i.view = view;
    i.load[0] = load;
    return i;
}
void add_view(gx::Frame& f) {
    gx::View v{};
    identity(v.m);
    v.has_projection = true;
    v.projection[0] = v.projection[2] = 2.0f;
    v.projection[4] = -1.0f / 399.0f;
    v.projection[5] = -400.0f / 399.0f;
    f.views.push_back(v);
}
// A model at x under the view: one load, and a state drawn with it through a perspective projection.
void add_model(gx::Frame& f, uint16_t view, float x) {
    gx::Load l{};
    l.tag = 0x80001000u;
    l.view = view;
    identity(l.mv);
    l.mv[3] = x;
    gx::State s{};
    std::memcpy(s.posmtx, l.mv, sizeof l.mv);
    s.nrmmtx[0][0] = s.nrmmtx[1][1] = s.nrmmtx[2][2] = 1.0f;
    const auto& p = f.views[view].projection;
    s.projection[0][0] = p[0], s.projection[1][1] = p[2];
    s.projection[2][2] = p[4], s.projection[2][3] = p[5];
    s.projection[3][2] = -1.0f;
    f.state_info.push_back(info(view, uint32_t(f.loads.size())));
    f.loads.push_back(l);
    f.states.push(s);
}
// The model's one state made two materials': texture matrix 0 scrolled to `a` with one image, to `b` with another.
void materials(gx::Frame& f, float a, float b) {
    auto s = f.states[0];
    f.states.clear();
    s.posmtx[30][0] = s.posmtx[31][1] = s.posmtx[32][2] = 1.0f;
    s.posmtx[30][3] = a;
    s.bp[0x94 / 4][0x94 % 4] = 0x100;
    f.states.push(s);
    s.posmtx[30][3] = b;
    s.bp[0x94 / 4][0x94 % 4] = 0x200;
    f.states.push(s);
    f.state_info.push_back(f.state_info[0]);
}
// The blended states at `phase`, whole; and the same as blocks (place) are those bytes.
std::vector<gx::State> blended(interp::Blender& b, const gx::Frame& cur, float phase, const char* what) {
    std::vector<gx::State> out(cur.states.size());
    b.states(cur, phase, out.data());
    b.place(cur, phase);
    const size_t own = cur.states.blocks();
    size_t differ = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        const auto* want = reinterpret_cast<const uint8_t*>(&out[i]);
        const uint32_t* at = b.placed(i);
        for (size_t k = 0; k < gx::States::kBlocks; ++k) {
            const size_t bytes = std::min(gx::States::kBlock, sizeof(gx::State) - k * gx::States::kBlock);
            const uint8_t* got = at[k] < own ? cur.states.block_bytes(at[k]) : b.made()[at[k] - own].bytes;
            differ += std::memcmp(got, want + k * gx::States::kBlock, bytes) != 0;
        }
    }
    if (differ) std::printf("FAIL %s: %zu blocks placed differ from the whole states\n", what, differ), ++failures;
    return out;
}

void texture_materials() {
    gx::Frame prev, cur;
    add_view(prev), add_view(cur);
    add_model(prev, 0, 0), add_model(cur, 0, 0.2f);
    materials(prev, 0.1f, 0.2f);
    materials(cur, 0.12f, 0.22f);
    interp::Blender b;
    check(b.pair(prev, cur) && b.counts().textures == 2, "a model of two materials pairs, both texture matrices blended");
    auto out = blended(b, cur, 0.5f, "two materials");
    check(std::fabs(out[0].posmtx[0][3] - 0.1f) < 1e-5f, "the model is half way");
    check(std::fabs(out[0].posmtx[30][3] - 0.11f) < 1e-5f, "the first material scrolls from its own older state");
    check(std::fabs(out[1].posmtx[30][3] - 0.21f) < 1e-5f, "the second material scrolls from its own, never from the first's");
    const auto first = cur.states[0];
    // One material fewer: which is which isn't known by their order.
    const auto only = cur.states[1];
    cur.states.clear();
    cur.states.push(only);
    cur.state_info.resize(1);
    b.pair(prev, cur);
    out = blended(b, cur, 0.5f, "a material gone");
    check(out[0].posmtx[30][3] == 0.22f && b.counts().textures == 0, "as many materials in one frame as the other, or the newer frame's matrix stays");
    // As many again, in the other order: the images say they aren't the same materials.
    cur.states.push(first);
    cur.state_info.push_back(cur.state_info[0]);
    b.pair(prev, cur);
    out = blended(b, cur, 0.5f, "materials in another order");
    check(out[0].posmtx[30][3] == 0.22f && out[1].posmtx[30][3] == 0.12f, "materials in another order (other images) aren't blended into each other");
}

void changed_texgen() {
    for (unsigned mode = 0; mode < 4; ++mode) {
        gx::Frame prev, cur;
        add_view(prev), add_view(cur);
        add_model(prev, 0, 0), add_model(cur, 0, 0.2f);
        materials(prev, 0.1f, 0.2f), materials(cur, 0.12f, 0.22f);
        auto s = cur.states[0];
        if (mode == 0) s.xf[2][0] = 1;           // a texgen's source
        if (mode == 1) s.xf[4][0] = 1;           // its post-transform matrix's choice
        if (mode == 2) s.texdims[0][2] = 128;    // the coordinate's scale
        if (mode == 3) s.postmtx[0][3] = 0.5f;   // a post-transform matrix
        const auto other = cur.states[1];
        cur.states.clear(), cur.states.push(s), cur.states.push(other);
        interp::Blender b;
        check(b.pair(prev, cur), "another texgen doesn't stop the model's pairing");
        const auto out = blended(b, cur, 0.5f, "another texgen");
        check(out[0].posmtx[30][3] == 0.12f, "a material whose texture coordinates are made another way keeps its new matrix");
        check(std::fabs(out[1].posmtx[30][3] - 0.21f) < 1e-5f, "and the material beside it still scrolls");
    }
}

// Many models of three materials each, as a stage has them: every state from its own older state,
// with the states that share texture matrices (the second and third material here) sharing the
// result.
void many_models() {
    gx::Frame prev, cur;
    add_view(prev), add_view(cur);
    for (gx::Frame* f : {&prev, &cur}) {
        const float t = f == &cur ? 0.02f : 0.0f;
        for (uint32_t m = 0; m < 40; ++m) {
            gx::Load l{};
            l.tag = 0x80002000u, l.id = m, l.view = 0;
            identity(l.mv);
            l.mv[3] = float(m) + 10 * t, l.mv[11] = -5.0f;
            gx::State s{};
            std::memcpy(s.posmtx, l.mv, sizeof l.mv);
            s.projection[3][2] = -1.0f;
            s.posmtx[30][0] = s.posmtx[31][1] = s.posmtx[32][2] = 1.0f;
            for (uint32_t k = 0; k < 3; ++k) {
                s.posmtx[30][3] = k == 0 ? 0.0f : 0.5f + t * float(1 + m % 5);  // the first stands still, the others scroll together
                s.bp[0x94 / 4][0x94 % 4] = 0x100 * (k + 1);
                f->states.push(s);
                f->state_info.push_back(info(0, uint32_t(f->loads.size())));
            }
            f->loads.push_back(l);
        }
    }
    interp::Blender b;
    check(b.pair(prev, cur) && b.counts().paired == 40 && b.counts().textures == 80, "forty models of three materials: two of each scroll");
    const auto out = blended(b, cur, 0.5f, "forty models");
    bool right = true;
    for (uint32_t m = 0; m < 40; ++m) {
        const float want = 0.5f + 0.01f * float(1 + m % 5);
        right = right && out[3 * m].posmtx[30][3] == 0.0f && std::fabs(out[3 * m + 1].posmtx[30][3] - want) < 1e-5f &&
                std::fabs(out[3 * m + 2].posmtx[30][3] - want) < 1e-5f;
    }
    check(right, "each from its own older state: the still one still, the others half way");
}
}  // namespace

// The pictures' phase as the next frame comes late: held where the last went, never back.
void late_phase() {
    using billy::interp::phase;
    constexpr double tick = 1e9 * 1.001 / 60.0;
    const auto at = [&](double ticks) { return uint64_t(ticks * tick); };
    billy::interp::set_frame_rate(billy::FrameRate::unlimited, 0);
    billy::interp::set_delay(0.5);
    check(std::fabs(phase(0, at(0.25)) - 0.75) < 1e-6, "half a tick's delay: a quarter tick on is three quarters of the way");
    check(std::fabs(phase(0, at(1.2)) - 1.5) < 1e-6, "carried on past the newest up to 2 - delay");
    check(std::fabs(phase(0, at(1.6)) - 1.5) < 1e-6 && std::fabs(phase(0, at(5.0)) - 1.5) < 1e-6,
          "the next frame late: held at the furthest, not back to the newest's own picture");
    billy::interp::set_delay(0.0);
    check(phase(0, at(1.6)) == 2.0, "no delay: held a whole tick past the newest (2, which a picture may be drawn at)");
    billy::interp::set_delay(1.0);
    check(phase(0, at(1.6)) == 1.0 && std::fabs(phase(0, at(0.5)) - 0.5) < 1e-6, "the whole delay: late is the newest frame itself");
    billy::interp::set_frame_rate(billy::FrameRate::original, 0);
}

int main() {
    qilin::set_running_build(qilin::pinned_build());
    late_phase();  // (the places of GEZE8P, the build these tests are written for: builds.cpp)
    texture_materials();
    changed_texgen();
    many_models();
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
