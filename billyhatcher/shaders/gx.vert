#version 450
#extension GL_GOOGLE_include_directive : require
// Every GX draw's vertices: what the console's transform unit (XF) does with one. The position, the
// four colour channels with their lights, and up to eight texture coordinates, all from the XF
// registers and memory in the draw's state (state.glsl). Then what the console's setup unit does with
// the finished vertices of a line, a point or a co-planar decal.
//
// Sources: YAGCD 5.11.3-5.11.4 for the registers, US patents 6,639,595 (lighting) and 7,307,640
// (emboss), and libogc's gx.h and gx.c. What no source says is marked "observed": this renderer has
// always done so.
#include "state.glsl"

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec3 tangent;
layout(location = 3) in vec3 binormal;
layout(location = 4) in vec4 color0;
layout(location = 5) in vec4 color1;
layout(location = 6) in vec2 texcoord[8];
layout(location = 14) in uvec3 matrix_rows;  // nine bytes: the position's row, then each texture coordinate's

layout(location = 0) out vec4 lit0;
layout(location = 1) out vec4 lit1;
layout(location = 2) out vec3 coord[8];  // s, t, q: divided by q for each pixel
invariant gl_Position;

float dot_self(vec3 v) { return dot(v, v); }
// v at length one; a zero vector stays zero (no source says what the console makes of it).
vec3 unit(vec3 v) {
    float d = dot_self(v);
    return d > 0.0 ? v * inversesqrt(d) : vec3(0.0);
}

// ---- normals

struct Surface {
    vec3 at;        // the vertex in eye space
    vec3 normal;    // the unit normal there
    uint row;       // the position matrix's row
};

// One index selects both matrices: the normal matrix's rows are 32 to memory, and wrap (observed).
vec3 turned(const bool tabled, uint row, vec3 v) {
    return vec3(dot(uintBitsToFloat(state_in(tabled, 1u, AT_NORMAL_MATRICES + (row & 31u))).xyz, v),
                dot(uintBitsToFloat(state_in(tabled, 1u, AT_NORMAL_MATRICES + ((row + 1u) & 31u))).xyz, v),
                dot(uintBitsToFloat(state_in(tabled, 1u, AT_NORMAL_MATRICES + ((row + 2u) & 31u))).xyz, v));
}

// ---- lights

// A channel's control register.
const uint LIT = 0x2u, MATERIAL_VERTEX = 0x1u, AMBIENT_VERTEX = 0x40u;
const uint ATTENUATED = 0x200u, SPOT = 0x400u;
const uint LIGHT_BITS = 0x7FBCu;  // the lights and how they shine: all but the material's and ambient's sources
uint lights_of(uint control) { return ((control >> 2u) & 0xFu) | ((control >> 7u) & 0xF0u); }

vec4 light_vector(const bool tabled, uint light, uint k) { return uintBitsToFloat(state(tabled, AT_LIGHTS + 5u * light + k)); }

// max(0, c0 + c1 x + c2 x^2) over a second polynomial, as a number whatever they are: a light's
// share is a small integer in the end, so a limit far above any that shows is no loss.
const float BRIGHTEST = 100000.0;
float falloff(vec3 above, float x, vec3 below, float y) {
    float top = max(0.0, above.x + x * (above.y + x * above.z));
    float bottom = below.x + y * (below.y + y * below.z);
    if (bottom == 0.0) return top > 0.0 ? BRIGHTEST : 0.0;
    return clamp(top / bottom, -BRIGHTEST, BRIGHTEST);
}

// What one light adds to a channel, RGBA in 1/255ths.
ivec4 shine(const bool tabled, uint light, uint control, Surface s) {
    vec3 way = light_vector(tabled, light, 3u).xyz - s.at;
    float squared = min(dot_self(way), 3e38);  // (never infinite: lights that only have a direction are put very far away)
    bool attenuated = (control & ATTENUATED) != 0u;
    // From the vertex to the light. With the light in the vertex there is no direction: the normal
    // if nothing else asks for one (observed), else none.
    vec3 toward = squared > 0.0 ? way * inversesqrt(squared) : attenuated ? vec3(0.0) : s.normal;
    float facing = dot(s.normal, toward);

    uint diffuse = (control >> 7u) & 3u;
    float strength = diffuse == 0u ? 1.0 : diffuse == 1u ? facing : diffuse == 2u ? max(0.0, facing) : 0.0;  // (3: observed)

    if (attenuated) {
        vec3 cosine = light_vector(tabled, light, 1u).xyz, distances = light_vector(tabled, light, 2u).xyz;
        vec3 direction = light_vector(tabled, light, 4u).xyz;
        if ((control & SPOT) != 0u) {
            strength *= falloff(cosine, max(0.0, dot(toward, direction)), distances, sqrt(squared));
        } else {
            // Specular: `direction` is the half-angle vector, and both polynomials take the same cosine.
            // (The patent's "faces the light" is a cosine above zero.)
            float c = facing > 0.0 ? max(0.0, dot(s.normal, direction)) : 0.0;
            // Observed, and in no source: with a diffuse function too, which libogc never sets, the
            // second polynomial's coefficients are taken at length one.
            if (diffuse != 0u) distances = unit(distances);
            strength *= falloff(cosine, c, distances, c);
        }
    }
    return ivec4(roundEven(strength * light_vector(tabled, light, 0u)));  // (to the nearest: observed)
}

// a x b / 255 as the console has it (observed): b counts one more from 128 up, so 255 is one.
ivec4 scaled(ivec4 a, ivec4 b) { return (a * (b + (b >> 7))) >> 8; }

// The channels' colours, 0-255. Colour and alpha have a control register each, and mostly the same
// lights: then the sum found for the one serves the other.
void light_channels(const bool tabled, Surface s, uvec4 controls, uint channels, out ivec4 result[2]) {
    uint summed = 0u;  // the light bits `sum` is for
    ivec4 sum = ivec4(0);
    for (uint n = 0u; n < 4u; ++n) {
        uint c = n >> 1u;
        bool alpha = (n & 1u) != 0u;
        if (c >= channels) {
            if (!alpha) result[c] = ivec4(0);
            continue;
        }
        uint control = controls[n];
        ivec4 vertex = ivec4(roundEven((c == 0u ? color0 : color1) * 255.0));
        ivec4 material = (control & MATERIAL_VERTEX) != 0u ? vertex : ivec4(state(tabled, AT_MATERIALS + 2u + c));
        ivec4 light = ivec4(255);
        if ((control & LIT) != 0u) {
            if ((control & LIGHT_BITS) != summed) {
                summed = control & LIGHT_BITS;
                sum = ivec4(0);
                uint on = lights_of(control);
                for (uint l = 0u; l < 8u; ++l)
                    if (((on >> l) & 1u) != 0u) sum += shine(tabled, l, control, s);
            }
            ivec4 ambient;
            if ((control & AMBIENT_VERTEX) != 0u) {
                ambient = vertex;
                // (Without a colour 0, location 4 holds colour 1: as an alpha it isn't asked for. Observed.)
                if (c == 0u && (draw.has & HAS_COLOR0) == 0u) ambient.a = 255;
            } else {
                ambient = ivec4(state(tabled, AT_MATERIALS + c));
            }
            // Clamped once, at the end: lights that take away count.
            light = clamp(ambient + sum, ivec4(0), ivec4(255));
        }
        ivec4 shaded = scaled(material, light);
        if (alpha) result[c].a = shaded.a;
        else result[c] = shaded;
    }
}

// ---- texture coordinates

const uint TEXGEN_REGULAR = 0u, TEXGEN_EMBOSS = 1u, TEXGEN_COLOR0 = 2u, TEXGEN_COLOR1 = 3u;
uint texgen_kind(uint reg) { return (reg >> 4u) & 7u; }

float number(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) > 0x7F800000u ? 1.0 : x; }  // a NaN is 1 (observed)

// A texgen's input, from the attribute as the vertex has it; (0, 0, 1) where it has none (observed).
vec3 texgen_input(uint reg) {
    uint source = (reg >> 7u) & 31u;
    vec3 v = vec3(0.0, 0.0, 1.0);
    if (source == 0u) v = position;
    else if (source == 1u) { if ((draw.has & HAS_NORMAL) != 0u) v = normal; }
    else if (source == 3u) { if ((draw.has & HAS_TANGENT) != 0u) v = tangent; }
    else if (source == 4u) { if ((draw.has & HAS_BINORMAL) != 0u) v = binormal; }
    else if (source >= 5u && source < 13u && (draw.has & (HAS_TEXCOORD0 << (source - 5u))) != 0u) v = vec3(texcoord[source - 5u], 1.0);
    if ((reg & 4u) == 0u) v.z = 1.0;
    return vec3(number(v.x), number(v.y), number(v.z));
}

void make_coordinates(const bool tabled, Surface s, ivec4 lit[2]) {
    uint count = state(tabled, AT_XF + 1u).z;
    bool dual = (state(tabled, AT_XF + 1u).y & 1u) != 0u;
    for (uint i = 0u; i < 8u; ++i) {
        if (i >= count) {
            coord[i] = vec3(0.0);
            continue;
        }
        uint reg = state(tabled, AT_XF + 2u + (i >> 2u))[i & 3u];
        uint kind = texgen_kind(reg);
        vec3 c;
        if (kind == TEXGEN_EMBOSS) {
            // An earlier coordinate, moved along the surface towards the light.
            uint from = (reg >> 12u) & 7u;
            c = from < i ? coord[from] : vec3(0.0);  // (no earlier one: observed)
            vec3 toward = unit(light_vector(tabled, (reg >> 15u) & 7u, 3u).xyz - s.at);
            // (Tangent and binormal keep the length the matrix gives them: it is the effect's strength.)
            c.xy += vec2(dot(toward, turned(tabled, s.row, tangent)), dot(toward, turned(tabled, s.row, binormal)));
        } else if (kind == TEXGEN_COLOR0 || kind == TEXGEN_COLOR1) {
            c = vec3(vec2(lit[kind - TEXGEN_COLOR0].rg) / 255.0, 1.0);
        } else {
            vec3 v = texgen_input(reg);
            uint row = matrix_rows[(i + 1u) >> 2u] >> (8u * ((i + 1u) & 3u));
            c = vec3(times_point(matrix_row(tabled, row), v), times_point(matrix_row(tabled, row + 1u), v), 1.0);
            if ((reg & 2u) != 0u) c.z = times_point(matrix_row(tabled, row + 2u), v);
        }
        if (dual) {
            uint second = state(tabled, AT_XF + 4u + (i >> 2u))[i & 3u];
            if ((second & 0x100u) != 0u) c = unit(c);
            c = vec3(times_point(uintBitsToFloat(state(tabled, AT_DUAL_MATRICES + (second & 63u))), c),
                     times_point(uintBitsToFloat(state(tabled, AT_DUAL_MATRICES + ((second + 1u) & 63u))), c),
                     times_point(uintBitsToFloat(state(tabled, AT_DUAL_MATRICES + ((second + 2u) & 63u))), c));
        }
        // Observed: a transformed coordinate that ends with no q.
        if (kind == TEXGEN_REGULAR && c.z == 0.0) c.xy = clamp(c.xy * 0.5, vec2(-1.0), vec2(1.0));
        coord[i] = c;
    }
}

// ---- co-planar decals (GXSetCoPlanar, BP 0x00 bit 19): a part of its own, which only shade()'s end calls

// The depth of the reference triangle's plane, in place of the vertex's own. The recorder left the
// triangle's corners in the object space of the decal's matrix, so they are placed as the decal's
// vertices are, and move with it in a picture between two frames. Depth after the divide by w is
// interpolated straight across the screen, so vertices on the plane put every pixel on it. Where
// that can't be worked out (behind the eye, a plane seen edge on) the vertex keeps its depth.
void lay_on_reference(const bool tabled) {
    vec4 first = uintBitsToFloat(state(tabled, AT_FROZEN));
    if (first.w == 0.0) return;
    uint row = uint(first.w) - 1u;
    vec4 a = clip_position(tabled, eye_position(tabled, first.xyz, row));
    vec4 b = clip_position(tabled, eye_position(tabled, uintBitsToFloat(state(tabled, AT_FROZEN + 1u)).xyz, row));
    vec4 c = clip_position(tabled, eye_position(tabled, uintBitsToFloat(state(tabled, AT_FROZEN + 2u)).xyz, row));
    vec4 here = gl_Position;
    if (!all(greaterThan(vec4(a.w, b.w, c.w, here.w), vec4(0.0)))) return;
    vec3 corner = a.xyz / a.w;
    vec3 across = cross(b.xyz / b.w - corner, c.xyz / c.w - corner);  // the plane's normal
    if (!(abs(across.z) > 1e-20)) return;
    float depth = (corner.z - dot(across.xy, here.xy / here.w - corner.xy) / across.z) * here.w;
    if ((floatBitsToUint(depth) & 0x7F800000u) != 0x7F800000u) gl_Position.z = depth;
}

// ---- lines and points made into quads: a part of its own too, for a recorder that makes them (FLAG_QUAD_)
//
// The recorder makes four vertices of each segment or point (gx.hpp's Draw::expand); each is moved to
// its corner here. Coordinates 6 and 7 of such a vertex aren't texture coordinates: they hold the
// segment's other end, then that end's matrix row plus 64 times the corner's number.

void to_corner(const bool tabled) {
    bool line = (draw.flags & FLAG_QUAD_LINES) != 0u;
    uint word = uint(texcoord[7].y), corner = word >> 6u;
    // Half the line's width, or the point's size, across and down, in Vulkan's -1 to 1.
    vec2 extent = unpackHalf2x16(floatBitsToUint(draw.point_size));
    uint sizes = bp(0x22u);
    float second = (corner & 1u) != 0u ? 1.0 : -1.0;
    vec2 to;
    if (line) {
        // A line is widened up and down if it runs at least as far across as down, in pixels, and
        // left and right otherwise (observed); its ends aren't made longer. Both ends come to the
        // same answer: neither is divided by its w, and the products aren't fused with the
        // difference. (The extents are pixels over the viewport's size: each weighs the other axis.)
        vec4 other = clip_position(tabled, eye_position(tabled, vec3(texcoord[6], texcoord[7].x), word & 63u));
        precise vec2 run = gl_Position.xy * other.w - other.xy * gl_Position.w;
        precise vec2 pixels = abs(run) * extent.yx;
        // GXSetFieldMode's half aspect halves a line's height, not a point's (libogc); a pixel stays.
        if ((sizes & 0x400000u) != 0u) extent.y = max(extent.y * 0.5, 6.0 * abs(uintBitsToFloat(state(tabled, AT_CLIP)).y) / draw.scale_y);
        to = pixels.x >= pixels.y ? vec2(0.0, second * extent.y) : vec2(second * extent.x, 0.0);
    } else {
        to = vec2(second * extent.x, (corner & 2u) != 0u ? extent.y : -extent.y);
    }
    gl_Position.xy += to * gl_Position.w;

    // Texture coordinates that move across it: a point's s to the right and t down (libogc), a
    // line's s to its second side (observed).
    float amount = across_amount((sizes >> (line ? 16u : 19u)) & 7u);
    if (amount == 0.0) return;
    vec2 moved = vec2((corner & 1u) != 0u ? amount : 0.0, !line && (corner & 2u) != 0u ? amount : 0.0);
    for (uint i = 0u; i < 8u; ++i)
        if (moves_across(i, line ? 18u : 19u)) coord[i].xy += moved;
}

void shade(const bool tabled) {
    Surface s;
    s.row = matrix_rows.x & 0xFFu;
    s.at = eye_position(tabled, position, s.row);
    gl_Position = clip_position(tabled, s.at);

    uvec4 xf = state(tabled, AT_XF);
    // Colour 0, alpha 0, colour 1, alpha 1: their control registers.
    uvec4 controls = uvec4(xf.y, xf.w, xf.z, state(tabled, AT_XF + 1u).x);
    // (The normal is for the lights alone.)
    s.normal = ((controls.x | controls.y | controls.z | controls.w) & LIT) != 0u ? unit(turned(tabled, s.row, normal)) : vec3(0.0);

    // A channel past those the game asks for is black, but a texture coordinate made from it isn't
    // (observed): it is worked out if one is.
    bvec4 low = equal(state(tabled, AT_XF + 2u) & 0x60u, uvec4(0x20u)), high = equal(state(tabled, AT_XF + 3u) & 0x60u, uvec4(0x20u));
    ivec4 lit[2];
    light_channels(tabled, s, controls, any(low) || any(high) ? 2u : min(xf.x, 2u), lit);
    lit0 = xf.x > 0u ? vec4(lit[0]) / 255.0 : vec4(0.0);
    lit1 = xf.x > 1u ? vec4(lit[1]) / 255.0 : vec4(0.0);

    make_coordinates(tabled, s, lit);

    // (Decals are triangles: never both.)
    if ((draw.flags & (FLAG_QUAD_LINES | FLAG_QUAD_POINTS)) != 0u) to_corner(tabled);
    else lay_on_reference(tabled);
}

void main() {
    // One switch for the whole draw, looked at once: each side is compiled with a constant.
    if (draw.table != 0u && states.at[draw.table].x != 0u) shade(true);
    else shade(false);
    gl_PointSize = draw.point_size;
}
