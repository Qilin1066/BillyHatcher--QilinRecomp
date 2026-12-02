// Pictures between two frames (interp.hpp): the pairing and the maths.
//
// Matrices are three rows of four (GX's Mtx), a point's rotation and scale in
// the left 3x3 and its translation in the last column.
#include "interp.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace billy::interp {

namespace {

// ---- small matrix maths

void multiply(const float a[12], const float b[12], float out[12]) {  // a after b
    float r[12];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) r[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j];
        r[4 * i + 3] = a[4 * i] * b[3] + a[4 * i + 1] * b[7] + a[4 * i + 2] * b[11] + a[4 * i + 3];
    }
    std::memcpy(out, r, sizeof r);
}
// The inverse of a rotation and a translation (a camera's view matrix).
void invert_rigid(const float m[12], float out[12]) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) out[4 * i + j] = m[4 * j + i];
        out[4 * i + 3] = -(m[i] * m[3] + m[4 + i] * m[7] + m[8 + i] * m[11]);
    }
}
// The inverse of a matrix's 3x3; false if it has none.
bool invert3(const float m[12], float out[9]) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (!(std::fabs(det) > 1e-20f)) return false;
    const float k = 1.0f / det;
    out[0] = (e * i - f * h) * k, out[1] = (c * h - b * i) * k, out[2] = (b * f - c * e) * k;
    out[3] = (f * g - d * i) * k, out[4] = (a * i - c * g) * k, out[5] = (c * d - a * f) * k;
    out[6] = (d * h - e * g) * k, out[7] = (b * g - a * h) * k, out[8] = (a * e - b * d) * k;
    return true;
}

void quaternion_of(const float r[9], float q[4]) {  // r: a rotation, by rows; q: x, y, z, w
    const float trace = r[0] + r[4] + r[8];
    if (trace > 0) {
        const float s = std::sqrt(trace + 1.0f) * 2;
        q[3] = 0.25f * s, q[0] = (r[7] - r[5]) / s, q[1] = (r[2] - r[6]) / s, q[2] = (r[3] - r[1]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        const float s = std::sqrt(1.0f + r[0] - r[4] - r[8]) * 2;
        q[3] = (r[7] - r[5]) / s, q[0] = 0.25f * s, q[1] = (r[1] + r[3]) / s, q[2] = (r[2] + r[6]) / s;
    } else if (r[4] > r[8]) {
        const float s = std::sqrt(1.0f + r[4] - r[0] - r[8]) * 2;
        q[3] = (r[2] - r[6]) / s, q[0] = (r[1] + r[3]) / s, q[1] = 0.25f * s, q[2] = (r[5] + r[7]) / s;
    } else {
        const float s = std::sqrt(1.0f + r[8] - r[0] - r[4]) * 2;
        q[3] = (r[3] - r[1]) / s, q[0] = (r[2] + r[6]) / s, q[1] = (r[5] + r[7]) / s, q[2] = 0.25f * s;
    }
}
void rotation_of(const float q[4], float r[9]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    r[0] = 1 - 2 * (y * y + z * z), r[1] = 2 * (x * y - z * w), r[2] = 2 * (x * z + y * w);
    r[3] = 2 * (x * y + z * w), r[4] = 1 - 2 * (x * x + z * z), r[5] = 2 * (y * z - x * w);
    r[6] = 2 * (x * z - y * w), r[7] = 2 * (y * z + x * w), r[8] = 1 - 2 * (x * x + y * y);
}
// From a to b by t, the short way round.
void slerp(const float a[4], const float b[4], float t, float out[4]) {
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    const float sign = dot < 0 ? -1.0f : 1.0f;
    dot *= sign;
    float wa = 1 - t, wb = t;
    if (dot < 0.9995f) {
        const float angle = std::acos(dot), s = std::sin(angle);
        wa = std::sin((1 - t) * angle) / s, wb = std::sin(t * angle) / s;
    }
    float n = 0;
    for (int i = 0; i < 4; ++i) out[i] = wa * a[i] + wb * sign * b[i], n += out[i] * out[i];
    n = 1.0f / std::sqrt(n);
    for (int i = 0; i < 4; ++i) out[i] *= n;
}

}  // namespace

// ---- poses

namespace {

struct PoseParts {
    float q[4], s[3], t[3];
    bool rigid;
};
// A matrix as rotation, scale along its own axes, and translation; not rigid
// when its axes aren't at right angles (a shear) or one has no length.
PoseParts parts_of(const float m[12]) {
    PoseParts p{};
    float axis[3][3];
    p.rigid = true;
    for (int c = 0; c < 3; ++c) {
        const float x = m[c], y = m[4 + c], z = m[8 + c];
        p.s[c] = std::sqrt(x * x + y * y + z * z);
        if (!(p.s[c] > 1e-12f)) {
            p.rigid = false;
            return p;
        }
        axis[c][0] = x / p.s[c], axis[c][1] = y / p.s[c], axis[c][2] = z / p.s[c];
    }
    const auto dot = [&](int a, int b) { return axis[a][0] * axis[b][0] + axis[a][1] * axis[b][1] + axis[a][2] * axis[b][2]; };
    if (std::fabs(dot(0, 1)) > 2e-3f || std::fabs(dot(0, 2)) > 2e-3f || std::fabs(dot(1, 2)) > 2e-3f) {
        p.rigid = false;
        return p;
    }
    // A mirrored matrix: the mirror goes into the third axis's scale.
    const float det = axis[0][0] * (axis[1][1] * axis[2][2] - axis[1][2] * axis[2][1]) -
                      axis[0][1] * (axis[1][0] * axis[2][2] - axis[1][2] * axis[2][0]) +
                      axis[0][2] * (axis[1][0] * axis[2][1] - axis[1][1] * axis[2][0]);
    if (det < 0) {
        p.s[2] = -p.s[2];
        for (float& v : axis[2]) v = -v;
    }
    const float r[9] = {axis[0][0], axis[1][0], axis[2][0], axis[0][1], axis[1][1], axis[2][1], axis[0][2], axis[1][2], axis[2][2]};
    quaternion_of(r, p.q);
    p.t[0] = m[3], p.t[1] = m[7], p.t[2] = m[11];
    return p;
}
void matrix_of(const float q[4], const float s[3], const float t[3], float m[12]) {
    float r[9];
    rotation_of(q, r);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) m[4 * i + j] = r[3 * i + j] * s[j];
        m[4 * i + 3] = t[i];
    }
}

}  // namespace

void blend_matrix(const float a[12], const float b[12], float t, float out[12]) {
    const PoseParts pa = parts_of(a), pb = parts_of(b);
    if (!pa.rigid || !pb.rigid) {
        for (int i = 0; i < 12; ++i) out[i] = a[i] + (b[i] - a[i]) * t;
        return;
    }
    float q[4], s[3], tr[3];
    slerp(pa.q, pb.q, t, q);
    for (int i = 0; i < 3; ++i) s[i] = pa.s[i] + (pb.s[i] - pa.s[i]) * t, tr[i] = pa.t[i] + (pb.t[i] - pa.t[i]) * t;
    matrix_of(q, s, tr, out);
}

// ---- BILLY_INTERP_LOG=<file>: what pairing finds, every 600 frames (ten seconds): how many
// loads pair and why the rest don't, how far views and models move in a tick as a share of the
// view's depth (the cut and jump rules are in those units), and the tags that pair worst.
namespace {
struct Probe {
    FILE* out = nullptr;
    uint64_t frames = 0, blendable = 0, loads = 0, paired = 0, jumped = 0, fresh = 0, miscounted = 0, other_view = 0, untagged = 0,
             views = 0, cuts = 0, view_changes = 0, textures = 0, texture_snaps = 0;
    uint32_t view_step[14] = {}, view_turn[8] = {}, model_move[14] = {};
    double far_sum = 0;
    float far_max = 0, step_max = 0;
    struct Tag {
        uint32_t paired = 0, miscounted = 0, fresh = 0, jumped = 0;
    };
    std::unordered_map<uint32_t, Tag> tags;
    static unsigned bucket(float ratio) {  // [2^(i-15), 2^(i-14)); 0 below, 13 above 1/4
        if (!(ratio > 0)) return 0;
        if (!(ratio < 0.25f)) return 13;  // (infinity too: its log2 has no int)
        return unsigned(std::clamp(int(std::floor(std::log2(ratio))) + 15, 0, 13));
    }
    void turn(float dot) {
        const float degrees = 2.0f * std::acos(std::min(dot, 1.0f)) * 57.29578f;
        static constexpr float kEdges[7] = {0.5f, 1, 2, 5, 10, 20, 45};
        unsigned b = 0;
        while (b < 7 && degrees >= kEdges[b]) ++b;
        ++view_turn[b];
    }
    void flush() {
        std::fprintf(out, "frames %llu (blendable %llu, view-count changes %llu): a frame %.1f loads: paired %.1f, jumped %.2f, new %.1f, "
                          "count differs %.1f, view cut or other %.1f, untagged %.1f; views %.2f, cuts %llu\n",
                     (unsigned long long)frames, (unsigned long long)blendable, (unsigned long long)view_changes, double(loads) / double(frames),
                     double(paired) / double(frames), double(jumped) / double(frames), double(fresh) / double(frames),
                     double(miscounted) / double(frames), double(other_view) / double(frames), double(untagged) / double(frames),
                     double(views) / double(frames), (unsigned long long)cuts);
        std::fprintf(out, "  texture matrices a frame: blended %.1f, wrapped or jumped %.2f\n", double(textures) / double(frames), double(texture_snaps) / double(frames));
        const auto row = [&](const char* name, const uint32_t* h, unsigned n) {
            std::fprintf(out, "  %s:", name);
            for (unsigned i = 0; i < n; ++i) std::fprintf(out, " %u", h[i]);
            std::fprintf(out, "\n");
        };
        std::fprintf(out, "  far: mean %.0f, largest %.0f; largest view step %.1f\n", views ? far_sum / double(views) : 0.0, double(far_max), double(step_max));
        row("view step / far, by powers of two from 2^-15 (first: none; last: over 1/4)", view_step, 14);
        row("view turn, degrees <0.5 <1 <2 <5 <10 <20 <45 more", view_turn, 8);
        row("model move / far, the same buckets", model_move, 14);
        std::vector<std::pair<uint32_t, Tag>> worst(tags.begin(), tags.end());
        std::sort(worst.begin(), worst.end(), [](const auto& a, const auto& b) {
            return a.second.miscounted + a.second.fresh + a.second.jumped > b.second.miscounted + b.second.fresh + b.second.jumped;
        });
        for (size_t i = 0; i < worst.size() && i < 12; ++i) {
            const Tag& t = worst[i].second;
            if (t.miscounted + t.fresh + t.jumped == 0) break;
            std::fprintf(out, "  tag %08X (%s): paired %u, count differs %u, new %u, jumped %u\n", worst[i].first,
                         (worst[i].first & 1) ? "indexed" : (worst[i].first & 2) ? "caller" : "packet", t.paired, t.miscounted, t.fresh, t.jumped);
        }
        std::fprintf(out, "  %llu tags in all\n", (unsigned long long)tags.size());
        std::fflush(out);
        const auto keep = out;
        *this = Probe{};
        out = keep;
    }
};
Probe* const g_probe = [] () -> Probe* {
    const char* path = std::getenv("BILLY_INTERP_LOG");
    FILE* f = path && *path ? std::fopen(path, "w") : nullptr;
    if (!f) return nullptr;
    auto* p = new Probe;
    p->out = f;
    return p;
}();
}  // namespace

// ---- pairing

// The rules for what isn't blended, from Mario Kart's attract-mode demo races (its interpolation
// log, 2026-11-26), as shares of the view's far distance:
// a camera's eye moves about 1/4000 of it a tick in a race and never 1/500, and turns under
// 10 degrees; at the demos' cuts it moves 1/64 to 1/16 or turns over 45 degrees. A model's
// own movement is mostly under 1/2000 and tails off by 1/250; what is beyond is a rescue, a
// cannon, or the n-th load of a tag not being the thing it was (two objects swapping places
// in the draw order), and both are better drawn where the newer frame has them.
constexpr float kCutTurn = 0.9848078f;   // the quaternions' dot at a turn of 20 degrees
constexpr float kCutStep = 1.0f / 256.0f;
constexpr float kJump = 1.0f / 128.0f;

bool Blender::pair(const gx::Frame& prev, const gx::Frame& cur) {
    ++pairs_;
    counts_ = {};
    tex_.clear();
    const size_t loads = cur.loads.size(), views = cur.views.size();
    prepared_.resize(loads);
    for (Prepared& p : prepared_) p.how = 0;
    views_.resize(views);
    for (ViewPair& v : views_) v.blend = false;
    counts_.loads = uint32_t(loads), counts_.views = uint32_t(views);
    if (g_probe) {
        if (g_probe->frames >= 600) g_probe->flush();
        ++g_probe->frames, g_probe->loads += loads, g_probe->views += views;
        for (const gx::Load& l : cur.loads) g_probe->untagged += l.tag == 0 || l.view == gx::kNoView;
        if (prev.views.size() != views) ++g_probe->view_changes;
    }
    if (cur.state_info.size() != cur.states.size()) {
        // Every state the recorder or the HUD's placing (hud.cpp) adds has its info; one without is
        // a state added by something else that should give it one.
        static bool told = false;
        if (!told) told = true, qilin::rt::log("pictures between frames: a frame's states and their infos differ in number (%zu, %zu): none drawn",
                                              cur.states.size(), cur.state_info.size());
        return false;
    }
    if (views == 0) return false;
    // Views pair by their order in the frame, which holds while there are as
    // many: a camera a player, drawn in the same order every frame. Another
    // count is a change of scene.
    if (prev.views.size() != views) {
        last_step_.assign(views, -1.0f);
        counts_.cuts = uint32_t(views);
        return false;
    }
    // A step is known only from the pair just before, ending at this pair's older frame: after a
    // frame that wasn't paired (the renderer had no pictures between for it, or it returned above)
    // the step before is a frame or more older, and its rule would let a cut through.
    if (last_step_.size() != views || prev.serial != stepped_serial_) last_step_.assign(views, -1.0f);
    const auto from_parts = [](const PoseParts& p, Pose& o) {
        std::memcpy(o.q, p.q, sizeof o.q), std::memcpy(o.s, p.s, sizeof o.s), std::memcpy(o.t, p.t, sizeof o.t);
        o.rigid = p.rigid;
    };
    bool any = false;
    for (size_t v = 0; v < views; ++v) {
        ViewPair& vp = views_[v];
        const gx::View& a = prev.views[v], &b = cur.views[v];
        invert_rigid(b.m, vp.inverse);
        vp.has_projection = a.has_projection && b.has_projection;
        std::memcpy(vp.projection[0], a.projection, 24), std::memcpy(vp.projection[1], b.projection, 24);
        const PoseParts pa = parts_of(a.m), pb = parts_of(b.m);
        from_parts(pa, vp.from), from_parts(pb, vp.to);
        float eye_a[12];
        invert_rigid(a.m, eye_a);
        for (int i = 0; i < 3; ++i) vp.from.t[i] = eye_a[4 * i + 3], vp.to.t[i] = vp.inverse[4 * i + 3];  // the eyes, not the translations
        // A cut: a turn of more than 60 degrees in a tick, or the eye moving far beyond its last
        // step and beyond a hundredth of the view's depth. Then this view isn't blended.
        const float far_z = b.has_projection && b.projection[4] != 0 ? std::fabs(b.projection[5] / b.projection[4]) : 0.0f;
        float step = 0;
        for (int i = 0; i < 3; ++i) step += (vp.to.t[i] - vp.from.t[i]) * (vp.to.t[i] - vp.from.t[i]);
        step = std::sqrt(step);
        const float dot = std::fabs(pa.q[0] * pb.q[0] + pa.q[1] * pb.q[1] + pa.q[2] * pb.q[2] + pa.q[3] * pb.q[3]);
        const bool rigid = pa.rigid && pb.rigid && std::fabs(pa.s[0] - 1) < 1e-2f && std::fabs(pb.s[0] - 1) < 1e-2f && pa.s[2] > 0 && pb.s[2] > 0;
        const bool cut = !rigid || dot < kCutTurn || (step > kCutStep * far_z && last_step_[v] >= 0 && step > 6.0f * last_step_[v]) ||
                         (last_step_[v] < 0 && far_z > 0 && step > kCutStep * far_z);
        if (g_probe) {
            g_probe->far_sum += far_z, g_probe->far_max = std::max(g_probe->far_max, far_z), g_probe->step_max = std::max(g_probe->step_max, step);
            ++g_probe->view_step[far_z > 0 ? Probe::bucket(step / far_z) : 0];
            g_probe->turn(dot);
            g_probe->cuts += cut;
        }
        last_step_[v] = cut ? -1.0f : step;
        vp.blend = !cut;
        if (cut) ++counts_.cuts;
        any |= !cut;
    }
    stepped_serial_ = cur.serial;
    if (!any) return false;
    if (g_probe) ++g_probe->blendable;
    // Loads pair by tag, id and slot. Of several of one kind (one model drawn many times, a
    // bone of each of several enemies) each takes the older frame's nearest not yet taken, by
    // where its own matrix (the view taken off) puts it in the world, nearest pairs first: the
    // order they are drawn in changes whenever one is culled or comes into view, and copies of
    // one model standing still find themselves exactly. Nothing pairs beyond a jump (below).
    // Matrices drawn on the screen (mtxtag::on_screen: the game's 2D through the perspective)
    // are left as loaded.
    const auto keys_of = [](const gx::Frame& f, std::vector<Key>& keys, std::vector<float>& models) {
        keys.clear();
        models.resize(12 * f.loads.size());
        for (size_t i = 0; i < f.loads.size(); ++i) {
            const gx::Load& l = f.loads[i];
            if (l.tag == 0 || l.view == gx::kNoView || l.view >= f.views.size() || mtxtag::on_screen(l.tag)) continue;
            keys.push_back({(uint64_t(l.tag) << 32) | l.id, l.slot, uint32_t(i)});
            float inverse[12];
            invert_rigid(f.views[l.view].m, inverse);
            multiply(inverse, l.mv, models.data() + 12 * i);
        }
        std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
            return a.key != b.key ? a.key < b.key : a.slot != b.slot ? a.slot < b.slot : a.index < b.index;
        });
    };
    keys_of(prev, prev_keys_, prev_models_), keys_of(cur, cur_keys_, cur_models_);
    for (size_t i = 0; i < loads; ++i)
        if (mtxtag::on_screen(cur.loads[i].tag)) prepared_[i].how = 3;
    // A jump (a respawn, a cannon, a teleport): more than a 128th of the view's depth in
    // a tick. It keeps its new place.
    const auto reach = [&](uint16_t view) {
        const ViewPair& vp = views_[view];
        const float far_z = vp.has_projection && vp.projection[1][4] != 0 ? std::fabs(vp.projection[1][5] / vp.projection[1][4]) : 0.0f;
        return far_z > 0 ? kJump * far_z : std::numeric_limits<float>::infinity();
    };
    const auto distance2 = [&](uint32_t c, uint32_t p) {
        const float* a = cur_models_.data() + 12 * size_t(c), *b = prev_models_.data() + 12 * size_t(p);
        float d = 0;
        for (int k = 0; k < 3; ++k) d += (a[4 * k + 3] - b[4 * k + 3]) * (a[4 * k + 3] - b[4 * k + 3]);
        return d;
    };
    size_t p = 0;
    for (size_t c = 0; c < cur_keys_.size();) {
        const uint64_t key = cur_keys_[c].key;
        const uint32_t slot = cur_keys_[c].slot;
        const auto before = [&](const Key& k) { return k.key != key ? k.key < key : k.slot < slot; };
        const auto same_kind = [&](const Key& k) { return k.key == key && k.slot == slot; };
        size_t c_end = c;
        while (c_end < cur_keys_.size() && same_kind(cur_keys_[c_end])) ++c_end;
        while (p < prev_keys_.size() && before(prev_keys_[p])) ++p;
        size_t p_end = p;
        while (p_end < prev_keys_.size() && same_kind(prev_keys_[p_end])) ++p_end;
        const size_t n = c_end - c, m = p_end - p;
        // match_[i]: the older frame's key paired with cur_keys_[c + i] (or none).
        match_.assign(n, kNone);
        if (m > 0) {
            candidates_.clear();
            const bool nearest = n * m <= kNearestMost;
            for (size_t i = 0; i < n; ++i) {
                const uint32_t ci = cur_keys_[c + i].index;
                const uint16_t view = cur.loads[ci].view;
                if (!views_[view].blend) continue;
                const float most = reach(view);
                for (size_t j = nearest ? 0 : i; j < (nearest ? m : std::min(i + 1, m)); ++j) {
                    const uint32_t pj = prev_keys_[p + j].index;
                    if (prev.loads[pj].view != view) continue;
                    const float d = distance2(ci, pj);
                    if (d <= most * most) candidates_.push_back({d, uint32_t(i), uint32_t(j)});
                }
            }
            std::sort(candidates_.begin(), candidates_.end(), [](const Candidate& a, const Candidate& b) {
                return a.d != b.d ? a.d < b.d : a.i != b.i ? a.i < b.i : a.j < b.j;
            });
            taken_.assign(m, 0);
            for (const Candidate& k : candidates_)
                if (match_[k.i] == kNone && !taken_[k.j]) match_[k.i] = k.j, taken_[k.j] = 1;
        }
        for (size_t i = 0; i < n; ++i) {
            const uint32_t ci = cur_keys_[c + i].index;
            const gx::Load& l1 = cur.loads[ci];
            const ViewPair& vp = views_[l1.view];
            if (!vp.blend) {
                if (g_probe) ++g_probe->other_view;
                continue;
            }
            Prepared& pr = prepared_[ci];
            const float* m1 = cur_models_.data() + 12 * size_t(ci);
            std::memcpy(pr.to.m, m1, sizeof pr.to.m);
            pr.how = 2;
            if (match_[i] != kNone) {
                const uint32_t pj = prev_keys_[p + match_[i]].index;
                const float* m0 = prev_models_.data() + 12 * size_t(pj);
                from_parts(parts_of(m0), pr.from), from_parts(parts_of(m1), pr.to);
                std::memcpy(pr.from.m, m0, sizeof pr.from.m);
                std::memcpy(pr.mv0, prev.loads[pj].mv, sizeof pr.mv0);
                pr.prev = pj;
                pr.how = 1;
                ++counts_.paired;
            } else {
                ++counts_.alone;
                if (m > 0) ++counts_.jumped;
            }
            if (g_probe) {
                Probe::Tag& t = g_probe->tags[l1.tag];
                if (pr.how == 1) {
                    ++g_probe->paired, ++t.paired;
                    const float far_z = vp.has_projection && vp.projection[1][4] != 0 ? std::fabs(vp.projection[1][5] / vp.projection[1][4]) : 0.0f;
                    if (far_z > 0) ++g_probe->model_move[Probe::bucket(std::sqrt(distance2(ci, pr.prev)) / far_z)];
                } else if (m == 0) {
                    ++g_probe->fresh, ++t.fresh;
                } else {
                    ++g_probe->jumped, ++t.jumped;
                }
                if (n != m) ++g_probe->miscounted, ++t.miscounted;
            }
        }
        c = c_end;
    }
    pair_textures(prev, cur);
    if (g_probe) g_probe->textures += counts_.textures, g_probe->texture_snaps += counts_.texture_snaps;
    // Nothing to move (a movie, a menu: flat drawing only): the picture between would be the frame.
    return counts_.paired + counts_.alone > 0;
}

// A texture matrix whose translation moves by more than a quarter of the texture in a tick has
// wrapped (a scroll kept in 0..1) or jumped: it is drawn as the newer frame has it.
constexpr float kTextureJump = 0.25f;
constexpr size_t kTexRows = offsetof(gx::State, posmtx) + 30 * sizeof(float[4]), kTexBytes = 30 * sizeof(float[4]);

void Blender::pair_textures(const gx::Frame& prev, const gx::Frame& cur) {
    tex_.clear();
    if (!counts_.paired || prev.state_info.size() != prev.states.size()) return;
    prev_state_of_.assign(prev.loads.size(), gx::kNoLoad);
    for (size_t j = 0; j < prev.state_info.size(); ++j)
        for (uint32_t l : prev.state_info[j].load)
            if (l < prev_state_of_.size() && prev_state_of_[l] == gx::kNoLoad) prev_state_of_[l] = uint32_t(j);
    float to[30][4];
    for (size_t i = 0; i < cur.states.size(); ++i) {
        float w;  // projection[3][2]: -1 for a perspective projection (flat drawing isn't blended)
        cur.states.read(i, offsetof(gx::State, projection) + 14 * sizeof(float), sizeof w, &w);
        if (w != -1.0f) continue;
        uint32_t j = gx::kNoLoad;
        for (uint32_t l : cur.state_info[i].load)
            if (l != gx::kNoLoad && prepared_[l].how == 1 && prepared_[l].prev < prev_state_of_.size()) {
                j = prev_state_of_[prepared_[l].prev];
                break;
            }
        if (j == gx::kNoLoad) continue;
        TexBlend& tb = tex_.emplace_back();
        tb.state = uint32_t(i), tb.groups = 0;
        prev.states.read(j, kTexRows, kTexBytes, tb.from);
        cur.states.read(i, kTexRows, kTexBytes, to);
        for (unsigned g = 0; g < 10; ++g) {
            if (std::memcmp(tb.from[3 * g], to[3 * g], 3 * sizeof(float[4])) == 0) continue;
            bool jump = false;
            for (unsigned r = 3 * g; r < 3 * g + 3; ++r) jump |= !(std::fabs(to[r][3] - tb.from[r][3]) <= kTextureJump);
            if (jump) ++counts_.texture_snaps;
            else tb.groups |= 1u << g, ++counts_.textures;
        }
        if (!tb.groups) tex_.pop_back();
    }
}

// ---- a picture's states

// The views and the paired loads at the picture's phase, once a picture (blended_: twelve floats
// a load, then two matrices a view: the view blended, and that times the newer view's inverse).
// False: the picture is the newer frame's own. Above 1 (interp::set_delay), the same blend
// carried on past it.
bool Blender::begin_picture(const gx::Frame& cur, float phase) {
    if (phase == 1.0f || !(phase < 2.0f) || prepared_.size() != cur.loads.size() || views_.size() != cur.views.size()) return false;
    const float t = std::max(phase, 0.0f);
    t_ = t;
    const size_t loads = cur.loads.size(), views = views_.size();
    blended_.resize(12 * (loads + 2 * views));
    float* const view_at = blended_.data() + 12 * loads;
    for (size_t v = 0; v < views; ++v) {
        const ViewPair& vp = views_[v];
        if (!vp.blend) continue;
        float q[4], eye[3], r[9];
        slerp(vp.from.q, vp.to.q, t, q);
        for (int i = 0; i < 3; ++i) eye[i] = vp.from.t[i] + (vp.to.t[i] - vp.from.t[i]) * t;
        rotation_of(q, r);
        float* m = view_at + 24 * v;
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) m[4 * i + j] = r[3 * i + j];
            m[4 * i + 3] = -(r[3 * i] * eye[0] + r[3 * i + 1] * eye[1] + r[3 * i + 2] * eye[2]);
        }
        multiply(m, vp.inverse, m + 12);
    }
    for (size_t i = 0; i < loads; ++i) {
        const Prepared& pr = prepared_[i];
        if (pr.how == 0 || pr.how == 3) continue;
        if (pr.how == 1 && t <= 0.0f) {
            std::memcpy(blended_.data() + 12 * i, pr.mv0, 48);
            continue;
        }
        const float* view = view_at + 24 * cur.loads[i].view;
        float model[12];
        if (pr.how == 2) {
            std::memcpy(model, pr.to.m, sizeof model);
        } else if (!pr.from.rigid || !pr.to.rigid) {
            for (int k = 0; k < 12; ++k) model[k] = pr.from.m[k] + (pr.to.m[k] - pr.from.m[k]) * t;
        } else {
            float q[4], s[3], tr[3];
            slerp(pr.from.q, pr.to.q, t, q);
            for (int k = 0; k < 3; ++k) s[k] = pr.from.s[k] + (pr.to.s[k] - pr.from.s[k]) * t, tr[k] = pr.from.t[k] + (pr.to.t[k] - pr.from.t[k]) * t;
            matrix_of(q, s, tr, model);
        }
        multiply(view, model, blended_.data() + 12 * i);
    }
    return true;
}

// A state's position matrices (with the normal matrices following) and texture matrices: from
// `was` into `s`, which holds was's bytes there to begin with.
void Blender::blend_matrices(const gx::State& was, gx::State& s, const gx::StateInfo& info, const TexBlend* tb) const {
    for (unsigned slot = 0; slot < gx::kMatrixSlots; ++slot) {
        const uint32_t l = info.load[slot];
        if (l == gx::kNoLoad || prepared_[l].how == 0 || prepared_[l].how == 3) continue;
        const float* m = blended_.data() + 12 * size_t(l);
        const float (*rows)[4] = was.posmtx + 3 * slot;
        // The normal matrix follows: the inverse transpose of what was done to the position matrix.
        float inv[9];
        if (invert3(m, inv)) {
            float e[9];  // the old 3x3 times the new one's inverse
            for (int a = 0; a < 3; ++a)
                for (int b = 0; b < 3; ++b) e[3 * a + b] = rows[a][0] * inv[b] + rows[a][1] * inv[3 + b] + rows[a][2] * inv[6 + b];
            const float (*nr)[4] = was.nrmmtx + 3 * slot;
            float (*to)[4] = s.nrmmtx + 3 * slot;
            for (int a = 0; a < 3; ++a)
                for (int b = 0; b < 3; ++b) to[a][b] = e[a] * nr[0][b] + e[3 + a] * nr[1][b] + e[6 + a] * nr[2][b];
        }
        std::memcpy(s.posmtx + 3 * slot, m, 48);
    }
    if (!tb) return;
    const float (*to)[4] = was.posmtx + 30;
    float (*rows)[4] = s.posmtx + 30;
    const float t = t_;
    for (unsigned g = 0; g < 10; ++g)
        if ((tb->groups >> g) & 1)
            for (unsigned r = 3 * g; r < 3 * g + 3; ++r)
                for (unsigned k = 0; k < 4; ++k) rows[r][k] = tb->from[r][k] + (to[r][k] - tb->from[r][k]) * t;
}

// A state's lights and projection under its view, blended: from `was` into `s`.
void Blender::blend_scene(const gx::State& was, gx::State& s, uint16_t view) const {
    const ViewPair& vp = views_[view];
    // Lights are in view space: they move with the camera.
    const float* move = blended_.data() + 12 * (prepared_.size() + 2 * size_t(view)) + 12;
    for (size_t k = 0; k < 8; ++k) {
        auto& light = s.lights[k];
        const auto& old = was.lights[k];
        const float p[3] = {old.pos[0], old.pos[1], old.pos[2]}, d[3] = {old.dir[0], old.dir[1], old.dir[2]};
        for (int a = 0; a < 3; ++a) {
            light.pos[a] = move[4 * a] * p[0] + move[4 * a + 1] * p[1] + move[4 * a + 2] * p[2] + move[4 * a + 3];
            light.dir[a] = move[4 * a] * d[0] + move[4 * a + 1] * d[1] + move[4 * a + 2] * d[2];
        }
    }
    // The projection (a boost widens the field of view), where it is the view's own.
    if (vp.has_projection) {
        const float now[6] = {was.projection[0][0], was.projection[0][2], was.projection[1][1], was.projection[1][2], was.projection[2][2], was.projection[2][3]};
        if (std::memcmp(now, vp.projection[1], sizeof now) == 0 && std::memcmp(vp.projection[0], vp.projection[1], sizeof now) != 0) {
            const float t = t_;
            float p[6];
            for (int k = 0; k < 6; ++k) p[k] = vp.projection[0][k] + (vp.projection[1][k] - vp.projection[0][k]) * t;
            s.projection[0][0] = p[0], s.projection[0][2] = p[1], s.projection[1][1] = p[2], s.projection[1][2] = p[3];
            s.projection[2][2] = p[4], s.projection[2][3] = p[5];
        }
    }
}

// What a state's matrix slots hold, for a picture: whether any is blended, and whether any is the
// game's 2D (then its lights and projection aren't the scene's to move).
Blender::Slots Blender::slots_of(const gx::StateInfo& info) const {
    Slots r{};
    for (unsigned slot = 0; slot < gx::kMatrixSlots; ++slot) {
        const uint32_t l = info.load[slot];
        if (l == gx::kNoLoad) continue;
        const uint8_t how = prepared_[l].how;
        r.on_screen |= how == 3;
        r.moved |= how == 1 || how == 2;
    }
    return r;
}

// Every state's slots_of, made once a pair() (a frame's thousands of states, ten slots each,
// for each picture between it and the next).
const Blender::Slots* Blender::frame_slots(const gx::Frame& cur) {
    if (slots_pair_ != pairs_ || state_slots_.size() != cur.state_info.size()) {
        state_slots_.resize(cur.state_info.size());
        for (size_t i = 0; i < state_slots_.size(); ++i) state_slots_[i] = slots_of(cur.state_info[i]);
        slots_pair_ = pairs_;
    }
    return state_slots_.data();
}

namespace {
constexpr float kPerspective = -1.0f;  // projection[3][2] of a perspective projection (flat drawing isn't blended)
constexpr size_t kFlatAt = offsetof(gx::State, projection) + 14 * sizeof(float);
}  // namespace

void Blender::states(const gx::Frame& cur, float phase, gx::State* out) {
    const size_t n = cur.states.size();
    cur.states.resolve_all(out);
    if (!begin_picture(cur, phase)) return;
    size_t next_tex = 0;
    for (size_t i = 0; i < n; ++i) {
        // (Read from the frame's own states: `out` may be the GPU's memory, slow to read back.)
        thread_local gx::State was;  // (the frame keeps its states as blocks)
        cur.states.resolve(i, was);
        gx::State& s = out[i];
        const TexBlend* tb = next_tex < tex_.size() && tex_[next_tex].state == i ? &tex_[next_tex++] : nullptr;
        if (was.projection[3][2] != kPerspective) continue;
        const gx::StateInfo& info = cur.state_info[i];
        blend_matrices(was, s, info, tb);
        if (slots_of(info).on_screen || info.view == gx::kNoView || !views_[info.view].blend) continue;
        blend_scene(was, s, info.view);
    }
}

// ---- the same as blocks

namespace {
constexpr size_t kBlock = gx::States::kBlock, kBlocks = gx::States::kBlocks;
constexpr uint32_t blocks_over(size_t offset, size_t bytes) {
    uint32_t m = 0;
    for (size_t b = offset / kBlock; b <= (offset + bytes - 1) / kBlock; ++b) m |= 1u << b;
    return m;
}
// What blend_matrices reads and writes (position and texture matrices: XF rows 0-59; normal
// matrices: the first 30 rows), and what blend_scene does (the lights, the projection).
constexpr uint32_t kMatrixBlocks = blocks_over(offsetof(gx::State, posmtx), 60 * 16) | blocks_over(offsetof(gx::State, nrmmtx), 30 * 16);
constexpr uint32_t kSceneBlocks = blocks_over(offsetof(gx::State, lights), sizeof(gx::State::lights)) |
                                  blocks_over(offsetof(gx::State, projection), sizeof(gx::State::projection));
static_assert((kMatrixBlocks & kSceneBlocks) == 0 && ((kSceneBlocks >> (kFlatAt / kBlock)) & 1) != 0);
static_assert((kMatrixBlocks | kSceneBlocks) == kBlendedBlocks, "interp.hpp's kBlendedBlocks (and state.glsl's BLENDED)");
// state.glsl reads the post-transform matrices and everything from the XF registers on without a
// picture's table: none of them may be blended.
static_assert((kBlendedBlocks & (blocks_over(offsetof(gx::State, postmtx), sizeof(gx::State::postmtx)) |
                                 blocks_over(offsetof(gx::State, xf), sizeof(gx::State) - offsetof(gx::State, xf)))) == 0);
// The renderer keeps the frame's draw constants for its pictures (renderer.cpp): none is blended.
static_assert(((kMatrixBlocks | kSceneBlocks) & gx::kConstantBlocks) == 0);
}  // namespace

// A group of blocks blended: each that comes out changed is made anew, or shared with the one
// made at its place for an earlier state when that has the same bytes.
void Blender::emit(const gx::States& states, uint32_t mask, const gx::State& s, uint32_t* row, uint32_t own) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&s);
    for (uint32_t m = mask; m; m &= m - 1) {
        const unsigned b = unsigned(std::countr_zero(m));
        const uint8_t* now = bytes + b * kBlock;
        if (std::memcmp(now, states.block_bytes(row[b]), kBlock) == 0) continue;  // (row[b] is still the frame's own)
        const uint32_t last = last_made_[b];
        if (last != kNone && std::memcmp(made_[last].bytes, now, kBlock) == 0) {
            row[b] = own + last;
            continue;
        }
        last_made_[b] = uint32_t(made_.size());
        row[b] = own + uint32_t(made_.size());
        std::memcpy(made_.emplace_back().bytes, now, kBlock);
    }
}

void Blender::place(const gx::Frame& cur, float phase) {
    const gx::States& states = cur.states;
    const size_t n = states.size();
    const uint32_t own = uint32_t(states.blocks());
    index_.resize(n * kBlocks);
    states.place_blocks(index_.data());
    made_.clear();
    if (!begin_picture(cur, phase)) return;
    for (uint32_t& m : last_made_) m = kNone;
    // A state whose blocks in a group, and what blends them, are the state before's comes out as
    // that did: its blocks are the ones made for it (most draws change a colour or a texture, not
    // a matrix or the camera).
    struct Memo {
        bool valid = false;
        uint32_t from[kBlocks], to[kBlocks];
        uint32_t loads[gx::kMatrixSlots];
        uint16_t view;
    } matrices, scene;
    const auto same_blocks = [](const Memo& memo, const uint32_t* row, uint32_t mask) {
        for (uint32_t m = mask; m; m &= m - 1)
            if (memo.from[std::countr_zero(m)] != row[std::countr_zero(m)]) return false;
        return true;
    };
    const auto remember = [](Memo& memo, const uint32_t* from, const uint32_t* row, uint32_t mask) {
        memo.valid = true;
        for (uint32_t m = mask; m; m &= m - 1) {
            const int b = std::countr_zero(m);
            memo.from[b] = from[b], memo.to[b] = row[b];
        }
    };
    const auto take = [](const Memo& memo, uint32_t* row, uint32_t mask) {
        for (uint32_t m = mask; m; m &= m - 1) row[std::countr_zero(m)] = memo.to[std::countr_zero(m)];
    };
    const auto load = [&states](gx::State& to, const uint32_t* row, uint32_t mask) {
        auto* bytes = reinterpret_cast<uint8_t*>(&to);
        for (uint32_t m = mask; m; m &= m - 1) {
            const int b = std::countr_zero(m);
            std::memcpy(bytes + b * kBlock, states.block_bytes(row[b]), kBlock);
        }
    };
    const Slots* const state_slots = frame_slots(cur);
    size_t next_tex = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t* row = index_.data() + i * kBlocks;
        const TexBlend* tb = next_tex < tex_.size() && tex_[next_tex].state == i ? &tex_[next_tex++] : nullptr;
        float w;
        std::memcpy(&w, states.block_bytes(row[kFlatAt / kBlock]) + kFlatAt % kBlock, sizeof w);
        if (w != kPerspective) continue;
        const gx::StateInfo& info = cur.state_info[i];
        const Slots slots = state_slots[i];
        uint32_t from[kBlocks];
        std::memcpy(from, row, sizeof from);
        if (tb || slots.moved) {
            if (!tb && matrices.valid && same_blocks(matrices, row, kMatrixBlocks) &&
                std::memcmp(matrices.loads, info.load, sizeof info.load) == 0) {
                take(matrices, row, kMatrixBlocks);
            } else {
                load(was_, row, kMatrixBlocks), load(now_, row, kMatrixBlocks);
                blend_matrices(was_, now_, info, tb);
                emit(states, kMatrixBlocks, now_, row, own);
                if (tb) {
                    matrices.valid = false;  // (the older frame's texture matrices are this state's alone)
                } else {
                    remember(matrices, from, row, kMatrixBlocks);
                    std::memcpy(matrices.loads, info.load, sizeof info.load);
                }
            }
        }
        if (slots.on_screen || info.view == gx::kNoView || !views_[info.view].blend) continue;
        if (scene.valid && scene.view == info.view && same_blocks(scene, row, kSceneBlocks)) {
            take(scene, row, kSceneBlocks);
        } else {
            load(was_, row, kSceneBlocks), load(now_, row, kSceneBlocks);
            blend_scene(was_, now_, info.view);
            emit(states, kSceneBlocks, now_, row, own);
            remember(scene, from, row, kSceneBlocks);
            scene.view = info.view;
        }
    }
}

// ---- pacing

namespace {
std::atomic<uint8_t> g_rate{uint8_t(FrameRate::original)};
std::atomic<double> g_display_hz{0.0};
std::atomic<double> g_delay{1.0};  // set_delay
constexpr double kTickNs = 1e9 * 1.001 / 60.0;  // the game's tick: NTSC's 59.94 a second
}  // namespace

// Offered wherever the tagged loader is in (mtxtag.cpp: the camera's view, 93-99% of a stage
// frame's loads paired at 120 Hz, the title and the stage's opening scenes looked at).
bool supported() { return mtxtag::installed(); }
void set_frame_rate(FrameRate rate, double present_hz) {
    g_rate.store(uint8_t(rate), std::memory_order_relaxed);
    g_display_hz.store(present_hz, std::memory_order_relaxed);
}
bool between_frames() {
    const FrameRate r = FrameRate(g_rate.load(std::memory_order_relaxed));
    return supported() && (r == FrameRate::display || r == FrameRate::unlimited || r == FrameRate::custom);
}
bool unlimited() { return supported() && FrameRate(g_rate.load(std::memory_order_relaxed)) == FrameRate::unlimited; }
bool custom() { return supported() && FrameRate(g_rate.load(std::memory_order_relaxed)) == FrameRate::custom; }
void set_delay(double delay) { g_delay.store(std::clamp(delay, 0.0, 1.0), std::memory_order_relaxed); }
double phase(uint64_t arrived_ns, uint64_t now_ns) {
    double p = now_ns > arrived_ns ? double(now_ns - arrived_ns) / kTickNs : 0.0;
    if (p > 1.5) return 1.0;  // the next frame is late: the newest as it is, not carried on further
    const double delay = g_delay.load(std::memory_order_relaxed);
    p += 1.0 - delay;
    if (const FrameRate r = FrameRate(g_rate.load(std::memory_order_relaxed)); r == FrameRate::display || r == FrameRate::custom) {
        // Presents at n times the game's rate (within half a percent): n even steps.
        const double per_tick = g_display_hz.load(std::memory_order_relaxed) * kTickNs / 1e9, n = std::round(per_tick);
        if (n >= 1 && std::fabs(per_tick - n) < 0.005 * n) p = std::ceil(p * n - 0.5) / n;
    }
    return std::clamp(p, 1.0 / 64.0, 2.0 - delay);
}

}  // namespace billy::interp
