// Pictures between two frames (interp.hpp): the pairing and the maths.
//
// Matrices are three rows of four (GX's Mtx), a point's rotation and scale in
// the left 3x3 and its translation in the last column.
#include "interp.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_map>

#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/system.hpp"

namespace billy::interp {

namespace {

}  // namespace

bool scene_state(const gx::Frame& f, size_t state) {  // (a perspective projection)
    float projection[4][4];
    f.states.read(state, offsetof(gx::State, projection), sizeof projection, projection);
    return projection[3][2] == -1.0f;
}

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
// From a to b by t, the short way round: the arc (once a pair of frames), then a point on it (each picture).
SlerpArc arc_of(const float a[4], const float b[4]) {
    SlerpArc arc{};
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    arc.sign = dot < 0 ? -1.0f : 1.0f;
    dot *= arc.sign;
    arc.straight = !(dot < 0.9995f);
    if (!arc.straight) arc.angle = std::acos(dot), arc.sin = std::sin(arc.angle);
    return arc;
}
void slerp(const float a[4], const float b[4], const SlerpArc& arc, float t, float out[4]) {
    const float sign = arc.sign;
    float wa = 1 - t, wb = t;
    if (!arc.straight) {
        const float angle = arc.angle, s = arc.sin;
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

namespace {

// A sheared matrix's 3x3 as a rotation and a stretch (the polar decomposition, by Newton's
// iteration to the nearest rotation): m = r * first = last * r, both stretches symmetric.
// A mirrored matrix's mirror goes into the stretches. False: flat, or not finite.
struct Polar {
    float q[4], first[9], last[9];
    bool mirrored;
};
bool polar_of(const float m[12], Polar& p) {
    double a[9], r[9], size = 0;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) a[3 * i + j] = double(m[4 * i + j]), size = std::max(size, std::fabs(a[3 * i + j]));
    if (!(size > 1e-12) || !std::isfinite(size)) return false;
    for (int i = 0; i < 9; ++i) r[i] = a[i] / size;
    for (int step = 0;; ++step) {
        // (The cofactors over the determinant are the inverse's transpose.)
        const double c[9] = {r[4] * r[8] - r[5] * r[7], r[5] * r[6] - r[3] * r[8], r[3] * r[7] - r[4] * r[6],
                             r[2] * r[7] - r[1] * r[8], r[0] * r[8] - r[2] * r[6], r[1] * r[6] - r[0] * r[7],
                             r[1] * r[5] - r[2] * r[4], r[2] * r[3] - r[0] * r[5], r[0] * r[4] - r[1] * r[3]};
        const double det = r[0] * c[0] + r[1] * c[1] + r[2] * c[2];
        if (!(std::fabs(det) > 1e-6) || step == 24) return false;
        const double grow = 1.0 / std::cbrt(std::fabs(det));  // (a rotation has a determinant of 1: fewer steps)
        double change = 0;
        for (int i = 0; i < 9; ++i) {
            const double next = 0.5 * (r[i] * grow + c[i] / (det * grow));
            change = std::max(change, std::fabs(next - r[i])), r[i] = next;
        }
        if (change < 1e-9) {
            p.mirrored = det < 0;
            break;
        }
    }
    float turn[9];
    for (int i = 0; i < 9; ++i) {
        if (p.mirrored) r[i] = -r[i];
        turn[i] = float(r[i]);
    }
    quaternion_of(turn, p.q);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            p.first[3 * i + j] = float(r[i] * a[j] + r[3 + i] * a[3 + j] + r[6 + i] * a[6 + j]);
            p.last[3 * i + j] = float(a[3 * i] * r[3 * j] + a[3 * i + 1] * r[3 * j + 1] + a[3 * i + 2] * r[3 * j + 2]);
        }
    return true;
}

}  // namespace

void motion_of(const float a[12], const float b[12], Motion& o) {
    std::memcpy(o.m[0], a, sizeof o.m[0]), std::memcpy(o.m[1], b, sizeof o.m[1]);
    const PoseParts parts[2] = {parts_of(a), parts_of(b)};
    if (parts[0].rigid && parts[1].rigid) {
        o.kind = Motion::Kind::axes;
        for (int k = 0; k < 2; ++k) std::memcpy(o.q[k], parts[k].q, sizeof o.q[k]), std::memcpy(o.s[k], parts[k].s, sizeof parts[k].s);
        o.arc = arc_of(o.q[0], o.q[1]);
        return;
    }
    // A shear: a scale with a turn on both sides of it. (Mario Kart: Double Dash's wheels are such,
    // a spin and a slight lean inside a kart's own scale. Blended entry by entry they shrank to under
    // half their size in the middle of a turn of 125 degrees.)
    Polar p[2]{};
    if (!polar_of(a, p[0]) || !polar_of(b, p[1]) || p[0].mirrored != p[1].mirrored) {
        o.kind = Motion::Kind::entries;
        return;
    }
    // What turns is inside the scale (a wheel) or outside it (a tumbling stretched model): on
    // its side the stretch is the same in both frames, on the other it turns too.
    float first = 0, last = 0;
    for (int i = 0; i < 9; ++i) {
        const float f = p[1].first[i] - p[0].first[i], l = p[1].last[i] - p[0].last[i];
        first += f * f, last += l * l;
    }
    o.kind = first < last ? Motion::Kind::stretch_first : Motion::Kind::stretch_last;
    for (int k = 0; k < 2; ++k)
        std::memcpy(o.q[k], p[k].q, sizeof o.q[k]), std::memcpy(o.s[k], first < last ? p[k].first : p[k].last, sizeof o.s[k]);
    o.arc = arc_of(o.q[0], o.q[1]);
}

void motion_at(const Motion& o, float t, float out[12]) {
    if (o.kind == Motion::Kind::entries) {
        for (int i = 0; i < 12; ++i) out[i] = o.m[0][i] + (o.m[1][i] - o.m[0][i]) * t;
        return;
    }
    float q[4], s[9], tr[3];
    slerp(o.q[0], o.q[1], o.arc, t, q);
    for (int i = 0; i < 3; ++i) tr[i] = o.m[0][4 * i + 3] + (o.m[1][4 * i + 3] - o.m[0][4 * i + 3]) * t;
    const int scales = o.kind == Motion::Kind::axes ? 3 : 9;
    for (int i = 0; i < scales; ++i) s[i] = o.s[0][i] + (o.s[1][i] - o.s[0][i]) * t;
    if (o.kind == Motion::Kind::axes) {
        matrix_of(q, s, tr, out);
        return;
    }
    float r[9];
    rotation_of(q, r);
    const float* const x = o.kind == Motion::Kind::stretch_first ? r : s;
    const float* const y = o.kind == Motion::Kind::stretch_first ? s : r;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) out[4 * i + j] = x[3 * i] * y[j] + x[3 * i + 1] * y[3 + j] + x[3 * i + 2] * y[6 + j];
        out[4 * i + 3] = tr[i];
    }
}

bool texture_turn(const float a[2][4], const float b[2][4], TextureTurn& out) {
    // Made from a texture coordinate (S, T, 1, 1) alone; one made from a normal has a third column.
    if (a[0][2] != 0 || a[1][2] != 0 || b[0][2] != 0 || b[1][2] != 0) return false;
    const float det = a[0][0] * a[1][1] - a[0][1] * a[1][0];
    if (!(std::fabs(det) > 1e-9f)) return false;
    // What takes the older frame's coordinates to the newer's: a turn, or something else.
    const float k = 1.0f / det;
    const float c = (b[0][0] * a[1][1] - b[0][1] * a[1][0]) * k, s = (b[1][0] * a[1][1] - b[1][1] * a[1][0]) * k;
    const float c1 = (b[1][1] * a[0][0] - b[1][0] * a[0][1]) * k, s1 = (b[0][0] * a[0][1] - b[0][1] * a[0][0]) * k;
    if (!(std::fabs(c - c1) < 2e-3f && std::fabs(s - s1) < 2e-3f && std::fabs(c * c + s * s - 1) < 4e-3f)) return false;
    if (!(c < 0.995f)) return false;  // under 6 degrees the entries do as well (and the point is ill known)
    if (!(c > 0.5f)) return false;    // over 60 it may as well be one picture put for another, by a quarter turn or a half
    out.angle = std::atan2(s, c);
    const float x = b[0][3] - (c * a[0][3] - s * a[1][3]), y = b[1][3] - (s * a[0][3] + c * a[1][3]);
    // The point p with p = turn(p) + (x, y).
    const float d = 2 * (1 - c);
    out.at[0] = ((1 - c) * x - s * y) / d, out.at[1] = (s * x + (1 - c) * y) / d;
    return std::fabs(out.at[0]) < 2 && std::fabs(out.at[1]) < 2;  // (further off it is a scroll too, or a jump)
}
void texture_turned(const float a[2][4], const TextureTurn& turn, float t, float out[2][4]) {
    const float c = std::cos(turn.angle * t), s = std::sin(turn.angle * t);
    for (int k = 0; k < 4; ++k) {
        const float x = a[0][k] - (k == 3 ? turn.at[0] : 0.0f), y = a[1][k] - (k == 3 ? turn.at[1] : 0.0f);
        out[0][k] = c * x - s * y + (k == 3 ? turn.at[0] : 0.0f), out[1][k] = s * x + c * y + (k == 3 ? turn.at[1] : 0.0f);
    }
}

void blend_matrix(const float a[12], const float b[12], float t, float out[12]) {
    Motion o{};
    motion_of(a, b, o);
    motion_at(o, t, out);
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
    // (A path, not the variable's bytes: one outside the ANSI code page opens on Windows too. And
    // one that can't be written is said, rather than no log and no word why.)
    const auto path = qilin::rt::environment_path("BILLY_INTERP_LOG");
    if (path.empty()) return nullptr;
    FILE* f = qilin::rt::open_file(path, "w");
    if (!f) {
        qilin::rt::log("BILLY_INTERP_LOG: can't write %s: no interpolation log", qilin::utf8_path(path).c_str());
        return nullptr;
    }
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

namespace {
// A cut the camera's place and turn don't show: its field of view (either way) more than a
// quarter wider or narrower in a tick, or its depth range more than twice or half as deep (a cut
// to another shot from the same place, a zoom cut; another area's far plane). A boost or a
// camera's own zoom moves them a few percent a tick. Blended across such a cut, the pictures
// between grew or shrank the whole scene through a tick.
constexpr float kCutZoom = 1.25f, kCutDepth = 2.0f;
}  // namespace

bool projection_jump(const gx::View& a, const gx::View& b) {
    if (!a.has_projection || !b.has_projection) return false;
    const auto apart = [](float x, float y, float most) {
        const float r = x != 0 && y != 0 ? std::fabs(y / x) : 1.0f;
        return std::isfinite(r) && (r > most || r * most < 1.0f);
    };
    const auto depth = [](const float* p) { return p[4] != 0 ? std::fabs(p[5] / p[4]) : 0.0f; };
    const float da = depth(a.projection), db = depth(b.projection);
    return apart(a.projection[0], b.projection[0], kCutZoom) || apart(a.projection[2], b.projection[2], kCutZoom) ||
           (da > 0 && db > 0 && apart(da, db, kCutDepth));
}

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
        std::memcpy(o.q, p.q, sizeof o.q), std::memcpy(o.t, p.t, sizeof o.t);
    };
    bool any = false, stirred = false;
    for (size_t v = 0; v < views; ++v) {
        ViewPair& vp = views_[v];
        const gx::View& a = prev.views[v], &b = cur.views[v];
        invert_rigid(b.m, vp.inverse);
        vp.has_projection = a.has_projection && b.has_projection;
        std::memcpy(vp.projection[0], a.projection, 24), std::memcpy(vp.projection[1], b.projection, 24);
        const PoseParts pa = parts_of(a.m), pb = parts_of(b.m);
        from_parts(pa, vp.from), from_parts(pb, vp.to);
        stirred |= std::memcmp(a.m, b.m, sizeof a.m) != 0 || std::memcmp(a.projection, b.projection, sizeof a.projection) != 0;
        float eye_a[12];
        invert_rigid(a.m, eye_a);
        for (int i = 0; i < 3; ++i) vp.from.t[i] = eye_a[4 * i + 3], vp.to.t[i] = vp.inverse[4 * i + 3];  // the eyes, not the translations
        // A cut: a turn of more than 20 degrees in a tick, or the eye moving far beyond its last
        // step and beyond a hundredth of the view's depth. Then this view isn't blended.
        const float far_z = b.has_projection && b.projection[4] != 0 ? std::fabs(b.projection[5] / b.projection[4]) : 0.0f;
        float step = 0;
        for (int i = 0; i < 3; ++i) step += (vp.to.t[i] - vp.from.t[i]) * (vp.to.t[i] - vp.from.t[i]);
        step = std::sqrt(step);
        const float dot = std::fabs(pa.q[0] * pb.q[0] + pa.q[1] * pb.q[1] + pa.q[2] * pb.q[2] + pa.q[3] * pb.q[3]);
        const bool rigid = pa.rigid && pb.rigid && std::fabs(pa.s[0] - 1) < 1e-2f && std::fabs(pb.s[0] - 1) < 1e-2f && pa.s[2] > 0 && pb.s[2] > 0;
        const bool cut = !rigid || dot < kCutTurn || (step > kCutStep * far_z && last_step_[v] >= 0 && step > 6.0f * last_step_[v]) ||
                         (last_step_[v] < 0 && far_z > 0 && step > kCutStep * far_z) || projection_jump(a, b);
        if (g_probe) {
            g_probe->far_sum += far_z, g_probe->far_max = std::max(g_probe->far_max, far_z), g_probe->step_max = std::max(g_probe->step_max, step);
            ++g_probe->view_step[far_z > 0 ? Probe::bucket(step / far_z) : 0];
            g_probe->turn(dot);
            g_probe->cuts += cut;
        }
        last_step_[v] = cut ? -1.0f : step;
        vp.blend = !cut;
        if (!cut) vp.arc = arc_of(vp.from.q, vp.to.q);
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
    // (The older frame was the newer one of the pair before, as a rule: its keys are those.)
    if (prev.serial == keyed_serial_ && cur_models_.size() == 12 * prev.loads.size()) {
        std::swap(prev_keys_, cur_keys_), std::swap(prev_models_, cur_models_);
    } else {
        keys_of(prev, prev_keys_, prev_models_);
    }
    keys_of(cur, cur_keys_, cur_models_);
    keyed_serial_ = cur.serial;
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
            std::memcpy(pr.motion.m[1], m1, sizeof pr.motion.m[1]);
            pr.how = 2;
            if (match_[i] != kNone) {
                const uint32_t pj = prev_keys_[p + match_[i]].index;
                const float* m0 = prev_models_.data() + 12 * size_t(pj);
                motion_of(m0, m1, pr.motion);
                std::memcpy(pr.mv0, prev.loads[pj].mv, sizeof pr.mv0);
                stirred |= std::memcmp(prev.loads[pj].mv, l1.mv, sizeof l1.mv) != 0;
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
    if (counts_.paired + counts_.alone == 0) return false;
    // Nothing moved (a paused scene, a still menu over a 3D backdrop, a held results screen): every
    // camera, projection and paired matrix as the frame before had them and no texture scrolling.
    // Each picture between would be the frame drawn again, bit for bit, at a whole frame's GPU cost.
    if (!stirred && tex_.empty()) {  // (a load that jumped is drawn where the newer frame has it)
        counts_.still = true;
        return false;
    }
    return true;
}

// A texture matrix whose translation moves by more than a quarter of the texture in a tick has
// wrapped (a scroll kept in 0..1) or jumped: it is drawn as the newer frame has it.
constexpr float kTextureJump = 0.25f;
constexpr size_t kTexRows = offsetof(gx::State, posmtx) + 30 * sizeof(float[4]), kTexBytes = 30 * sizeof(float[4]);

// Whether a block of the newer frame's states and one of the older's hold the same bytes: asked of
// the bytes once for each pair (states share their blocks, and most of a scene's are the same in
// both frames).
bool Blender::same_block(const gx::Frame& prev, const gx::Frame& cur, uint32_t older, uint32_t newer) {
    BlockPair& e = block_same_[newer];
    if (e.older != older)
        e.older = older, e.same = std::memcmp(prev.states.block_bytes(older), cur.states.block_bytes(newer), gx::States::kBlock) == 0;
    return e.same;
}

namespace {
// What says two states draw the same material, as the parts of each block of a state they are in:
// its images and palettes (BP 0x88-0x8B, 0x94-0x9B and 0xA8-0xAB, 0xB4-0xBB), its texgens' sources
// and post-transform choices (State::xf's words 5 and 6 and rows 2 to 5), the post-transform
// matrices, and the coordinates' scales. (None in a state's last block, which is cut short.)
struct MaterialParts {
    struct Part {
        uint16_t at, bytes;  // in the block
    };
    struct InBlock {
        uint8_t block, first, count;  // parts[first .. first + count)
    };
    Part parts[24];
    InBlock blocks[gx::States::kBlocks];
    unsigned block_count = 0;
};
constexpr MaterialParts material_parts() {
    constexpr size_t kBlock = gx::States::kBlock;
    struct Field {
        size_t at, bytes;
    };
    const Field fields[] = {
        {gx::bp_offset(0x88), 16}, {gx::bp_offset(0x94), 16}, {gx::bp_offset(0x98), 16}, {gx::bp_offset(0xA8), 16},
        {gx::bp_offset(0xB4), 16}, {gx::bp_offset(0xB8), 16},
        {offsetof(gx::State, xf) + 5 * sizeof(uint32_t), 2 * sizeof(uint32_t)}, {offsetof(gx::State, xf) + 2 * sizeof(uint32_t[4]), 4 * sizeof(uint32_t[4])},
        {offsetof(gx::State, postmtx), sizeof(gx::State::postmtx)}, {offsetof(gx::State, texdims), sizeof(gx::State::texdims)},
    };
    MaterialParts m{};
    unsigned used = 0;
    for (size_t b = 0; b + 1 < gx::States::kBlocks; ++b) {
        MaterialParts::InBlock in{uint8_t(b), uint8_t(used), 0};
        for (const Field& f : fields) {
            const size_t lo = std::max(f.at, b * kBlock), hi = std::min(f.at + f.bytes, (b + 1) * kBlock);
            if (lo < hi) m.parts[used++] = {uint16_t(lo - b * kBlock), uint16_t(hi - lo)}, ++in.count;
        }
        if (in.count) m.blocks[m.block_count++] = in;
    }
    return m;
}
constexpr MaterialParts kMaterial = material_parts();
static_assert(offsetof(gx::State, texdims) + sizeof(gx::State::texdims) <= (gx::States::kBlocks - 1) * gx::States::kBlock,
              "a material's parts are all in whole blocks");
}  // namespace

// The same material in a state of the newer frame and one of the older: each pair of blocks asked
// once, whole first (a scene's are mostly the same in both frames), then only the material's parts
// of it (the block may differ in a colour that fades).
bool Blender::same_material(const gx::Frame& prev, const gx::Frame& cur, const uint32_t* older, const uint32_t* newer) {
    for (unsigned k = 0; k < kMaterial.block_count; ++k) {
        const MaterialParts::InBlock& in = kMaterial.blocks[k];
        BlockPair& e = block_same_[newer[in.block]];
        if (e.older != older[in.block]) {
            const uint8_t* x = prev.states.block_bytes(older[in.block]);
            const uint8_t* y = cur.states.block_bytes(newer[in.block]);
            e.older = older[in.block];
            e.same = e.material = std::memcmp(x, y, gx::States::kBlock) == 0;
            if (!e.same) {
                e.material = true;
                for (unsigned p = in.first; p < unsigned(in.first) + in.count; ++p)
                    e.material = e.material && std::memcmp(x + kMaterial.parts[p].at, y + kMaterial.parts[p].at, kMaterial.parts[p].bytes) == 0;
            }
        }
        if (!e.material) return false;
    }
    return true;
}

// Each of the newer frame's states takes its texture matrices' older values from the state of the
// older frame that drew the same material: under one position load a model's materials come one
// after another, each with its own state, so the states under a paired load pair in their order,
// where both frames have as many and the two draw with the same images, palettes, texgens,
// post-transform matrices and coordinate scales. (The first state under the load for all of them
// made a later material's texture move towards another's matrix. As Mario Kart: Double Dash!!
// QilinRecomp's, 0.1.2 and 0.1.4.)
void Blender::pair_textures(const gx::Frame& prev, const gx::Frame& cur) {
    tex_.clear(), tex_from_.clear();
    if (!counts_.paired || prev.state_info.size() != prev.states.size()) return;
    constexpr size_t kBlock = gx::States::kBlock;
    constexpr size_t kW = offsetof(gx::State, projection) + 14 * sizeof(float);  // projection[3][2]: -1 for a perspective one
    const auto flat = [](const gx::States& states, size_t i) {  // (flat drawing isn't blended)
        float w;
        std::memcpy(&w, states.block_bytes(states.blocks_of(i)[kW / kBlock]) + kW % kBlock, sizeof w);
        return w != -1.0f;
    };
    // The older frame's states under each of its paired loads (the first paired one a state has), in order.
    const size_t older_loads = prev.loads.size();
    tex_loads_.assign(older_loads, TexLoad{});
    for (const Prepared& pr : prepared_)
        if (pr.how == 1 && pr.prev < older_loads) tex_loads_[pr.prev].paired = true;
    tex_next_.resize(prev.states.size());
    for (size_t j = 0; j < prev.states.size(); ++j) {
        if (flat(prev.states, j)) continue;
        for (uint32_t l : prev.state_info[j].load)
            if (l < older_loads && tex_loads_[l].paired) {
                TexLoad& tl = tex_loads_[l];
                if (tl.count++ == 0) tl.next = uint32_t(j);
                else tex_next_[tl.last] = uint32_t(j);
                tl.last = uint32_t(j);
                break;
            }
    }
    // The newer frame's, by the older load theirs pairs with: how many, then each with the older
    // frame's next.
    tex_under_.assign(cur.states.size(), kNone);
    for (size_t i = 0; i < cur.states.size(); ++i) {
        if (flat(cur.states, i)) continue;
        for (uint32_t l : cur.state_info[i].load)
            if (l != gx::kNoLoad && prepared_[l].how == 1 && prepared_[l].prev < older_loads) {
                tex_under_[i] = prepared_[l].prev, ++tex_loads_[prepared_[l].prev].newer;
                break;
            }
    }
    block_same_.assign(cur.states.blocks(), BlockPair{});
    from_by_block_.assign(prev.states.blocks(), FromOf{});
    constexpr size_t kFirst = kTexRows / kBlock, kLast = (kTexRows + kTexBytes - 1) / kBlock;
    static_assert(kLast - kFirst == 2, "FromOf::rest holds the two blocks after the first");
    // A state with the same texture matrix blocks as the state before, from an older state with the
    // same as that one's, comes out as it did.
    uint32_t last_new[3] = {}, last_old[3] = {}, last_from = kNone, last_groups = 0, last_turns = 0, last_textures = 0, last_snaps = 0;
    bool last = false;
    float from[30][4], to[30][4];
    for (size_t i = 0; i < cur.states.size(); ++i) {
        const uint32_t load = tex_under_[i];
        if (load == kNone) continue;
        TexLoad& tl = tex_loads_[load];
        if (tl.newer != tl.count) continue;  // (materials came or went: which is which isn't known)
        const uint32_t j = tl.next;
        tl.next = tex_next_[j];
        const uint32_t* older = prev.states.blocks_of(j);
        const uint32_t* newer = cur.states.blocks_of(i);
        // Nothing moved (most states, and all there is to ask of them): the texture matrices' blocks
        // the same, or what they hold of them (the first and last hold other matrices too).
        bool moved = false;
        for (size_t b = kFirst; b <= kLast && !moved; ++b) {
            if (same_block(prev, cur, older[b], newer[b])) continue;
            const size_t lo = std::max(kTexRows, b * kBlock), hi = std::min(kTexRows + kTexBytes, (b + 1) * kBlock);
            moved = std::memcmp(prev.states.block_bytes(older[b]) + (lo - b * kBlock), cur.states.block_bytes(newer[b]) + (lo - b * kBlock), hi - lo) != 0;
        }
        if (!moved || !same_material(prev, cur, older, newer)) continue;
        if (last && std::equal(last_new, last_new + 3, newer + kFirst) && std::equal(last_old, last_old + 3, older + kFirst)) {
            counts_.textures += last_textures, counts_.texture_snaps += last_snaps;
            if (last_groups) tex_.push_back({uint32_t(i), last_groups, last_from, last_turns});
            continue;
        }
        std::copy(newer + kFirst, newer + kFirst + 3, last_new), std::copy(older + kFirst, older + kFirst + 3, last_old);
        last = true, last_from = kNone, last_groups = last_turns = last_textures = last_snaps = 0;
        prev.states.read(j, kTexRows, kTexBytes, from);
        cur.states.read(i, kTexRows, kTexBytes, to);
        for (unsigned g = 0; g < 10; ++g) {
            if (std::memcmp(from[3 * g], to[3 * g], 3 * sizeof(float[4])) == 0) continue;
            bool jump = false;
            for (unsigned r = 3 * g; r < 3 * g + 3; ++r) jump |= !(std::fabs(to[r][3] - from[r][3]) <= kTextureJump);
            if (TextureTurn turn; texture_turn(from + 3 * g, to + 3 * g, turn)) jump = false, last_turns |= 1u << g;
            if (jump) ++last_snaps;
            else last_groups |= 1u << g, ++last_textures;
        }
        counts_.textures += last_textures, counts_.texture_snaps += last_snaps;
        if (!last_groups) continue;
        // The older frame's matrices, kept once for the states whose blocks hold them (place's groups key on which).
        FromOf& known = from_by_block_[older[kFirst]];
        if (known.from == kNone || known.rest[0] != older[kFirst + 1] || known.rest[1] != older[kFirst + 2]) {
            known.from = uint32_t(tex_from_.size());
            known.rest[0] = older[kFirst + 1], known.rest[1] = older[kFirst + 2];
            std::memcpy(tex_from_.emplace_back().rows, from, sizeof from);
        }
        last_from = known.from;
        tex_.push_back({uint32_t(i), last_groups, last_from, last_turns});
    }
}

// ---- a picture's states

// The views and the paired loads at the picture's phase, once a picture (blended_: twelve floats
// a load, then two matrices a view: the view blended, and that times the newer view's inverse).
// False: the picture is the newer frame's own. Above 1 (interp::set_delay), the same blend
// carried on past it.
bool Blender::begin_picture(const gx::Frame& cur, float phase) {
    // (Up to 2 itself: with no delay at all the pictures go on to 2 and stay there while the next frame
    // is late, and 2 refused drew the newest frame's own picture, everything jumping back a tick.)
    if (phase == 1.0f || !(phase <= 2.0f) || prepared_.size() != cur.loads.size() || views_.size() != cur.views.size()) return false;
    const float t = std::max(phase, 0.0f);
    t_ = t;
    const size_t loads = cur.loads.size(), views = views_.size();
    blended_.resize(12 * (loads + 2 * views));
    float* const view_at = blended_.data() + 12 * loads;
    for (size_t v = 0; v < views; ++v) {
        const ViewPair& vp = views_[v];
        if (!vp.blend) continue;
        float q[4], eye[3], r[9];
        slerp(vp.from.q, vp.to.q, vp.arc, t, q);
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
            std::memcpy(model, pr.motion.m[1], sizeof model);
        } else {
            motion_at(pr.motion, t, model);
        }
        multiply(view, model, blended_.data() + 12 * i);
    }
    // Each blended load's 3x3 inverse, for the normal matrices of every state it is in (blend_matrices).
    inverse_.resize(10 * loads);
    for (size_t i = 0; i < loads; ++i)
        if (prepared_[i].how == 1 || prepared_[i].how == 2)
            inverse_[10 * i + 9] = invert3(blended_.data() + 12 * i, inverse_.data() + 10 * i) ? 1.0f : 0.0f;
    return true;
}

// A state's position matrices (with the normal matrices following) and texture matrices, in place:
// each slot's rows are read before they are written.
void Blender::blend_matrices(gx::State& s, const gx::StateInfo& info, const TexBlend* tb) const {
    for (unsigned slot = 0; slot < gx::kMatrixSlots; ++slot) {
        const uint32_t l = info.load[slot];
        if (l == gx::kNoLoad || prepared_[l].how == 0 || prepared_[l].how == 3) continue;
        const float* m = blended_.data() + 12 * size_t(l);
        float (*rows)[4] = s.posmtx + 3 * slot;
        // The normal matrix follows: the inverse transpose of what was done to the position matrix.
        const float* inv = inverse_.data() + 10 * size_t(l);
        if (inv[9] != 0.0f) {
            float e[9];  // the old 3x3 times the new one's inverse
            for (int a = 0; a < 3; ++a)
                for (int b = 0; b < 3; ++b) e[3 * a + b] = rows[a][0] * inv[b] + rows[a][1] * inv[3 + b] + rows[a][2] * inv[6 + b];
            float (*nr)[4] = s.nrmmtx + 3 * slot;
            float to[3][3];
            for (int a = 0; a < 3; ++a)
                for (int b = 0; b < 3; ++b) to[a][b] = e[a] * nr[0][b] + e[3 + a] * nr[1][b] + e[6 + a] * nr[2][b];
            for (int a = 0; a < 3; ++a)
                for (int b = 0; b < 3; ++b) nr[a][b] = to[a][b];
        }
        std::memcpy(rows, m, 48);
    }
    if (!tb) return;
    float (*rows)[4] = s.posmtx + 30;
    const float (*from)[4] = tex_from_[tb->from].rows;
    const float t = t_;
    for (unsigned g = 0; g < 10; ++g)
        if ((tb->groups >> g) & 1) {
            float turned[2][4];
            TextureTurn turn{};
            const bool turns = ((tb->turns >> g) & 1) && texture_turn(from + 3 * g, rows + 3 * g, turn);
            if (turns) texture_turned(from + 3 * g, turn, t, turned);
            for (unsigned r = 3 * g; r < 3 * g + 3; ++r)
                for (unsigned k = 0; k < 4; ++k) rows[r][k] = from[r][k] + (rows[r][k] - from[r][k]) * t;
            if (turns) std::memcpy(rows + 3 * g, turned, sizeof turned);
        }
}

// A state's lights and projection under its view, blended in place.
void Blender::blend_scene(gx::State& s, uint16_t view) const {
    const ViewPair& vp = views_[view];
    // Lights are in view space: they move with the camera.
    const float* move = blended_.data() + 12 * (prepared_.size() + 2 * size_t(view)) + 12;
    for (size_t k = 0; k < 8; ++k) {
        auto& light = s.lights[k];
        const float p[3] = {light.pos[0], light.pos[1], light.pos[2]}, d[3] = {light.dir[0], light.dir[1], light.dir[2]};
        for (int a = 0; a < 3; ++a) {
            light.pos[a] = move[4 * a] * p[0] + move[4 * a + 1] * p[1] + move[4 * a + 2] * p[2] + move[4 * a + 3];
            light.dir[a] = move[4 * a] * d[0] + move[4 * a + 1] * d[1] + move[4 * a + 2] * d[2];
        }
    }
    // The projection (a boost widens the field of view), where it is the view's own.
    if (vp.has_projection) {
        const float now[6] = {s.projection[0][0], s.projection[0][2], s.projection[1][1], s.projection[1][2], s.projection[2][2], s.projection[2][3]};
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
        // (Blended in a copy of the frame's own state: `out` may be the GPU's memory, slow to read back.)
        thread_local gx::State s;  // (the frame keeps its states as blocks)
        cur.states.resolve(i, s);
        const TexBlend* tb = next_tex < tex_.size() && tex_[next_tex].state == i ? &tex_[next_tex++] : nullptr;
        if (s.projection[3][2] != kPerspective) continue;
        const gx::StateInfo& info = cur.state_info[i];
        blend_matrices(s, info, tb);
        if (!slots_of(info).on_screen && info.view != gx::kNoView && views_[info.view].blend) blend_scene(s, info.view);
        std::memcpy(&out[i], &s, sizeof s);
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
constexpr unsigned kSceneFirst = unsigned(std::countr_zero(kSceneBlocks));  // (three blocks from it: place's scene groups)
static_assert(kSceneBlocks == 7u << kSceneFirst);
static_assert((kMatrixBlocks & kSceneBlocks) == 0 && ((kSceneBlocks >> (kFlatAt / kBlock)) & 1) != 0);
static_assert((kMatrixBlocks | kSceneBlocks) == kBlendedBlocks, "interp.hpp's kBlendedBlocks (and state.glsl's TABLE_BLOCKS)");
// state.glsl reads the post-transform matrices and everything from the XF registers on without a
// picture's table: none of them may be blended.
static_assert((kBlendedBlocks & (blocks_over(offsetof(gx::State, postmtx), sizeof(gx::State::postmtx)) |
                                 blocks_over(offsetof(gx::State, xf), sizeof(gx::State) - offsetof(gx::State, xf)))) == 0);
// The renderer keeps the frame's draw constants for its pictures (renderer.cpp): none is blended.
static_assert(((kMatrixBlocks | kSceneBlocks) & gx::kConstantBlocks) == 0);
}  // namespace

// Blocks blended (now_'s): each that comes out changed is made anew, or shared with the one made at
// its place for an earlier group when that has the same bytes.
void Blender::emit(const gx::States& states, const uint8_t* block, uint32_t count, const uint32_t* from, uint32_t* out, uint32_t own) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&now_);
    for (uint32_t k = 0; k < count; ++k) {
        const unsigned b = block[k];
        const uint8_t* now = bytes + b * kBlock;
        if (std::memcmp(now, states.block_bytes(from[k]), kBlock) == 0) {
            out[k] = from[k];
            continue;
        }
        const uint32_t last = last_made_[b];
        if (last != kNone && std::memcmp(made_[last].bytes, now, kBlock) == 0) {
            out[k] = own + last;
            continue;
        }
        last_made_[b] = uint32_t(made_.size());
        out[k] = own + uint32_t(made_.size());
        std::memcpy(made_.emplace_back().bytes, now, kBlock);
    }
}

namespace {
// The blocks a matrix slot's position and normal rows are in, and those of the texture matrix at row 30 + 3g.
constexpr auto kSlotBlocks = [] {
    std::array<uint32_t, gx::kMatrixSlots> m{};
    for (unsigned slot = 0; slot < gx::kMatrixSlots; ++slot)
        m[slot] = blocks_over(offsetof(gx::State, posmtx) + 48 * slot, 48) | blocks_over(offsetof(gx::State, nrmmtx) + 48 * slot, 48);
    return m;
}();
constexpr auto kTexBlocks = [] {
    std::array<uint32_t, 10> m{};
    for (unsigned g = 0; g < 10; ++g) m[g] = blocks_over(offsetof(gx::State, posmtx) + 48 * (10 + g), 48);
    return m;
}();
constexpr uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x9E3779B97F4A7C15ull; }
// A slot of an open table (plan's): the job with hash `h` that `same` takes, or a new one `make` adds.
template <class Same, class Make>
uint32_t find_or_add(std::vector<uint32_t>& table, uint64_t h, Same same, Make make) {
    const size_t mask = table.size() - 1;
    for (size_t at = size_t(h >> 40) & mask;; at = (at + 1) & mask) {
        if (table[at] == 0xFFFFFFFFu) return table[at] = make();
        if (same(table[at])) return table[at];
    }
}
}  // namespace

// The blocks blending changes and which states take them, once a pair: a state's matrix blocks are
// those its blended slots' position and normal rows and its blended texture matrices are in; states
// with the same such blocks and loads (most draws change a colour or a texture, not a matrix) take
// one group's, as states under one view with the same light and projection blocks take one scene's.
// With blended texture matrices, the older frame's (TexBlend::from) must be the same too.
void Blender::plan(const gx::Frame& cur) {
    const gx::States& states = cur.states;
    const size_t n = states.size();
    plan_pair_ = pairs_;
    index_.resize(n * kBlocks);
    states.place_blocks(index_.data());
    index_own_ = true;
    matrix_jobs_.clear(), scene_jobs_.clear(), uses_.clear();
    size_t room = 16;
    while (room < 2 * n) room *= 2;
    matrix_table_.assign(room, kNone), scene_table_.assign(room, kNone);
    size_t next_tex = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t* row = index_.data() + i * kBlocks;
        const uint32_t tex = next_tex < tex_.size() && tex_[next_tex].state == i ? uint32_t(next_tex++) : kNone;
        float w;
        std::memcpy(&w, states.block_bytes(row[kFlatAt / kBlock]) + kFlatAt % kBlock, sizeof w);
        if (w != kPerspective) continue;
        const gx::StateInfo& info = cur.state_info[i];
        const Slots slots = slots_of(info);
        Use use{uint32_t(i), kNone, kNone};
        if (tex != kNone || slots.moved) {
            uint32_t mask = 0;
            for (unsigned slot = 0; slot < gx::kMatrixSlots; ++slot) {
                const uint32_t l = info.load[slot];
                if (l != gx::kNoLoad && (prepared_[l].how == 1 || prepared_[l].how == 2)) mask |= kSlotBlocks[slot];
            }
            const TexBlend* tb = tex != kNone ? &tex_[tex] : nullptr;
            if (tb)
                for (unsigned g = 0; g < 10; ++g)
                    if ((tb->groups >> g) & 1) mask |= kTexBlocks[g];
            MatrixJob job{uint32_t(i), tex, 0, {}, {}, {}};
            uint64_t h = tb ? mix(tb->from, tb->groups) : 0;
            for (uint32_t m = mask; m; m &= m - 1) {
                const unsigned b = unsigned(std::countr_zero(m));
                job.block[job.count] = uint8_t(b), job.from[job.count++] = row[b];
                h = mix(h, (uint64_t(b) << 32) | row[b]);
            }
            for (uint32_t l : info.load) h = mix(h, l);
            const auto same = [&](uint32_t k) {
                const MatrixJob& o = matrix_jobs_[k];
                if ((o.tex == kNone) != (tex == kNone) || o.count != job.count || std::memcmp(o.block, job.block, job.count) != 0 ||
                    std::memcmp(o.from, job.from, job.count * sizeof(uint32_t)) != 0 ||
                    std::memcmp(cur.state_info[o.state].load, info.load, sizeof info.load) != 0)
                    return false;
                return !tb || (tex_[o.tex].from == tb->from && tex_[o.tex].groups == tb->groups);
            };
            use.matrices = find_or_add(matrix_table_, h, same, [&] {
                matrix_jobs_.push_back(job);
                return uint32_t(matrix_jobs_.size() - 1);
            });
        }
        if (!slots.on_screen && info.view != gx::kNoView && views_[info.view].blend) {
            const SceneJob job{{row[kSceneFirst], row[kSceneFirst + 1], row[kSceneFirst + 2]}, {}, info.view};
            const uint64_t h = mix(mix(mix(mix(0, job.from[0]), job.from[1]), job.from[2]), info.view);
            use.scene = find_or_add(
                scene_table_, h,
                [&](uint32_t k) { return scene_jobs_[k].view == job.view && std::memcmp(scene_jobs_[k].from, job.from, sizeof job.from) == 0; },
                [&] {
                    scene_jobs_.push_back(job);
                    return uint32_t(scene_jobs_.size() - 1);
                });
        }
        if (use.matrices != kNone || use.scene != kNone) uses_.push_back(use);
    }
}

void Blender::place(const gx::Frame& cur, float phase) {
    const gx::States& states = cur.states;
    const uint32_t own = uint32_t(states.blocks());
    made_.clear();
    if (!begin_picture(cur, phase)) {
        if (!index_own_ || index_.size() != states.size() * kBlocks) {
            index_.resize(states.size() * kBlocks);
            states.place_blocks(index_.data());
            index_own_ = true;
        }
        return;
    }
    if (plan_pair_ != pairs_ || index_.size() != states.size() * kBlocks) plan(cur);
    for (uint32_t& m : last_made_) m = kNone;
    auto* const bytes = reinterpret_cast<uint8_t*>(&now_);
    for (MatrixJob& job : matrix_jobs_) {
        for (uint32_t k = 0; k < job.count; ++k) std::memcpy(bytes + job.block[k] * kBlock, states.block_bytes(job.from[k]), kBlock);
        blend_matrices(now_, cur.state_info[job.state], job.tex != kNone ? &tex_[job.tex] : nullptr);
        emit(states, job.block, job.count, job.from, job.out, own);
    }
    static constexpr uint8_t kScene[3] = {kSceneFirst, kSceneFirst + 1, kSceneFirst + 2};
    for (SceneJob& job : scene_jobs_) {
        for (uint32_t k = 0; k < 3; ++k) std::memcpy(bytes + (kSceneFirst + k) * kBlock, states.block_bytes(job.from[k]), kBlock);
        blend_scene(now_, job.view);
        emit(states, kScene, 3, job.from, job.out, own);
    }
    for (const Use& use : uses_) {
        uint32_t* row = index_.data() + size_t(use.state) * kBlocks;
        if (use.matrices != kNone) {
            const MatrixJob& job = matrix_jobs_[use.matrices];
            for (uint32_t k = 0; k < job.count; ++k) row[job.block[k]] = job.out[k];
        }
        if (use.scene != kNone) std::memcpy(row + kSceneFirst, scene_jobs_[use.scene].out, sizeof scene_jobs_[use.scene].out);
    }
    index_own_ = false;
}

// ---- pacing

namespace {
std::atomic<uint8_t> g_rate{uint8_t(FrameRate::original)};
std::atomic<double> g_display_hz{0.0};
std::atomic<double> g_delay{1.0};  // set_delay
constexpr double kTickNs = 1e9 * 1.001 / 60.0;  // the game's tick: NTSC's 59.94 a second
constexpr double kPalTickNs = 1e9 / 50.0;       // a PAL console's, showing PAL
std::atomic<double> g_retrace_tick{kTickNs};    // set_retrace_hz's
std::atomic<double> g_tick{kTickNs};            // the tick in use (tick_ns)

// The frames' cadence (main thread): the arrivals of the last frames that came a tick apart, and
// the time the newest is timed from.
struct Cadence {
    static constexpr unsigned kRun = 16;
    uint64_t times[kRun] = {};
    unsigned run = 0;    // arrivals in a row a tick apart, the newest at times[(run - 1) % kRun]
    uint64_t raw = 0;    // the newest frame's own arrival
    double timed = 0;    // and the time it is timed from (0: none)
};
Cadence g_cadence;

// The tick the last kRun arrivals say (their span over the gaps: a frame's few milliseconds early
// or late doesn't count, as it would gap by gap): the retraces' own, or PAL's 50 where they are
// nearer that (within 4%).
void learn_tick() {
    const Cadence& c = g_cadence;
    if (c.run < Cadence::kRun) return;
    const double span = double(c.times[(c.run - 1) % Cadence::kRun] - c.times[c.run % Cadence::kRun]) / (Cadence::kRun - 1);
    const double nominal = g_retrace_tick.load(std::memory_order_relaxed);
    const auto off = [&](double tick) { return std::fabs(span - tick) / tick; };
    g_tick.store(off(kPalTickNs) < 0.04 && off(kPalTickNs) < off(nominal) ? kPalTickNs : nominal, std::memory_order_relaxed);
}
}  // namespace

void set_retrace_hz(double hz) {
    const double tick = hz > 1.0 && hz < 1000.0 ? 1e9 / hz : kTickNs;
    if (g_retrace_tick.exchange(tick, std::memory_order_relaxed) == tick) return;
    if (g_tick.load(std::memory_order_relaxed) != kPalTickNs) g_tick.store(tick, std::memory_order_relaxed);
    learn_tick();
}
double tick_ns() { return g_tick.load(std::memory_order_relaxed); }

void restart_cadence() {
    g_cadence.raw = 0;
    g_cadence.timed = 0;
    g_cadence.run = 0;
}

uint64_t frame_arrived(uint64_t now_ns) {
    Cadence& c = g_cadence;
    // A run of gaps of a game's own (40 to 125 frames a second); two frames taken at once, or a
    // stall, start it again.
    const double gap = c.raw && now_ns > c.raw ? double(now_ns - c.raw) : 0.0;
    if (!(gap > 8e6 && gap < 25e6)) c.run = 0;
    c.times[c.run % Cadence::kRun] = now_ns, ++c.run;
    if (c.run >= Cadence::kRun) learn_tick();
    c.raw = now_ns;
    const double tick = tick_ns(), now = double(now_ns);
    if (c.timed > 0) {
        const double due = c.timed + tick, early = now - due;
        if (std::fabs(early) < tick / 4) {
            c.timed = due + early / 16;  // (the cadence follows the frames' clock over a quarter second or so)
            return uint64_t(c.timed);
        }
    }
    c.timed = now;
    return now_ns;
}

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
    const double tick = tick_ns();
    double p = now_ns > arrived_ns ? double(now_ns - arrived_ns) / tick : 0.0;
    const double delay = g_delay.load(std::memory_order_relaxed);
    // The next frame is late: the picture stays where the last one went, the furthest it is carried
    // on (the newest itself with the whole delay). Going back to the newest frame's own picture here
    // would move everything back by up to a tick's travel, a jerk at every late frame.
    if (p > 1.5) return 2.0 - delay;
    p += 1.0 - delay;
    if (const FrameRate r = FrameRate(g_rate.load(std::memory_order_relaxed)); r == FrameRate::display || r == FrameRate::custom) {
        // Presents at n times the game's rate (within half a percent): n even steps.
        const double per_tick = g_display_hz.load(std::memory_order_relaxed) * tick / 1e9, n = std::round(per_tick);
        if (n >= 1 && std::fabs(per_tick - n) < 0.005 * n) p = std::ceil(p * n - 0.5) / n;
    }
    return std::clamp(p, 1.0 / 64.0, 2.0 - delay);
}

}  // namespace billy::interp
