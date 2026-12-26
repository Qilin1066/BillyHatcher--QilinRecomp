#version 450
#extension GL_GOOGLE_include_directive : require
// Every GX draw's pixels: the texture environment (TEV) with its indirect textures, then what the
// console does with the result: Z texture, alpha test, fog, dither. In whole numbers wherever the
// console's are.
//
// One source, several modules (tools/build_shaders.py):
//   (nothing)      any draw: the registers are read, and the stages looped over, as it runs
//   STAGES=n       draws of n stages whose registers are specialization constants, so that what a draw
//                  doesn't use isn't there: the stages are written out and nothing depends on a register
//   ZTEX_DEPTH     also writes the depth: a Z texture's, or one of sixteen bits
//   COVERAGE       makes the alpha test for each sample (multisampling)
// The first and the last can be given the constants too (SHAPE_KNOWN).
//
// Sources: YAGCD 5.11.1 for the registers, US patents 7,034,828 (TEV), 7,002,591 (indirect
// textures), 6,580,430 (fog), 6,664,958 (Z textures) and 7,061,502 (alpha test), and libogc's gx.h
// and gx.c. What no source says is marked "observed": this renderer has always done so.
#include "state.glsl"

layout(location = 0) in vec4 lit0;
layout(location = 1) in vec4 lit1;
layout(location = 2) in vec3 coord[8];
layout(location = 0) out vec4 target;
layout(location = 1) out vec4 factor;  // the TEV's alpha in all four, to blend by (renderer.cpp may make it a second source)

layout(set = 1, binding = 0) uniform sampler2D maps[8];

// ---- the registers that shape the pixel: a draw's gx::ShapeWords, or read from its state

#define K(id, name) layout(constant_id = id) const uint name = 0u;
K(0, SHAPE_KNOWN)
K(1, K_COUNTS)
K(2, K_INDIRECT0) K(3, K_INDIRECT1) K(4, K_INDIRECT2) K(5, K_INDIRECT3)
K(6, K_INDIRECT4) K(7, K_INDIRECT5) K(8, K_INDIRECT6) K(9, K_INDIRECT7)
K(10, K_INDIRECT8) K(11, K_INDIRECT9) K(12, K_INDIRECT10) K(13, K_INDIRECT11)
K(14, K_INDIRECT12) K(15, K_INDIRECT13) K(16, K_INDIRECT14) K(17, K_INDIRECT15)
K(18, K_SHIFTS0) K(19, K_SHIFTS1) K(20, K_LOOKUPS)
K(21, K_ORDER0) K(22, K_ORDER1) K(23, K_ORDER2) K(24, K_ORDER3)
K(25, K_ORDER4) K(26, K_ORDER5) K(27, K_ORDER6) K(28, K_ORDER7)
K(29, K_COLOR0) K(30, K_ALPHA0) K(31, K_COLOR1) K(32, K_ALPHA1) K(33, K_COLOR2) K(34, K_ALPHA2) K(35, K_COLOR3) K(36, K_ALPHA3)
K(37, K_COLOR4) K(38, K_ALPHA4) K(39, K_COLOR5) K(40, K_ALPHA5) K(41, K_COLOR6) K(42, K_ALPHA6) K(43, K_COLOR7) K(44, K_ALPHA7)
K(45, K_COLOR8) K(46, K_ALPHA8) K(47, K_COLOR9) K(48, K_ALPHA9) K(49, K_COLOR10) K(50, K_ALPHA10) K(51, K_COLOR11) K(52, K_ALPHA11)
K(53, K_COLOR12) K(54, K_ALPHA12) K(55, K_COLOR13) K(56, K_ALPHA13) K(57, K_COLOR14) K(58, K_ALPHA14) K(59, K_COLOR15) K(60, K_ALPHA15)
K(61, K_ZTEXTURE)
K(62, K_SELECT0) K(63, K_SELECT1) K(64, K_SELECT2) K(65, K_SELECT3) K(66, K_SELECT4) K(67, K_SELECT5) K(68, K_SELECT6) K(69, K_SELECT7)
K(70, K_ALPHA_TEST)
#ifdef STAGES
K(71, K_OUTPUT)
K(72, K_FLAGS)
#endif
#ifdef COVERAGE
layout(constant_id = 73) const uint SAMPLES = 4u;
#endif

// What one stage reads of them.
struct Stage {
    uint color, alpha;  // the two combiners
    uint order;         // map, coordinate, rasterised colour (only the low 10 bits)
    uint konst;         // the konstants chosen: colour's, then alpha's, five bits each
    uint indirect;
};
#define EVEN(color, alpha, order, select, indirect) Stage(color, alpha, order, select >> 4u, indirect)
#define ODD(color, alpha, order, select, indirect) Stage(color, alpha, order >> 12u, select >> 14u, indirect)
#define STAGE_0 EVEN(K_COLOR0, K_ALPHA0, K_ORDER0, K_SELECT0, K_INDIRECT0)
#define STAGE_1 ODD(K_COLOR1, K_ALPHA1, K_ORDER0, K_SELECT0, K_INDIRECT1)
#define STAGE_2 EVEN(K_COLOR2, K_ALPHA2, K_ORDER1, K_SELECT1, K_INDIRECT2)
#define STAGE_3 ODD(K_COLOR3, K_ALPHA3, K_ORDER1, K_SELECT1, K_INDIRECT3)
#define STAGE_4 EVEN(K_COLOR4, K_ALPHA4, K_ORDER2, K_SELECT2, K_INDIRECT4)
#define STAGE_5 ODD(K_COLOR5, K_ALPHA5, K_ORDER2, K_SELECT2, K_INDIRECT5)
#define STAGE_6 EVEN(K_COLOR6, K_ALPHA6, K_ORDER3, K_SELECT3, K_INDIRECT6)
#define STAGE_7 ODD(K_COLOR7, K_ALPHA7, K_ORDER3, K_SELECT3, K_INDIRECT7)
#define STAGE_8 EVEN(K_COLOR8, K_ALPHA8, K_ORDER4, K_SELECT4, K_INDIRECT8)
#define STAGE_9 ODD(K_COLOR9, K_ALPHA9, K_ORDER4, K_SELECT4, K_INDIRECT9)
#define STAGE_10 EVEN(K_COLOR10, K_ALPHA10, K_ORDER5, K_SELECT5, K_INDIRECT10)
#define STAGE_11 ODD(K_COLOR11, K_ALPHA11, K_ORDER5, K_SELECT5, K_INDIRECT11)
#define STAGE_12 EVEN(K_COLOR12, K_ALPHA12, K_ORDER6, K_SELECT6, K_INDIRECT12)
#define STAGE_13 ODD(K_COLOR13, K_ALPHA13, K_ORDER6, K_SELECT6, K_INDIRECT13)
#define STAGE_14 EVEN(K_COLOR14, K_ALPHA14, K_ORDER7, K_SELECT7, K_INDIRECT14)
#define STAGE_15 ODD(K_COLOR15, K_ALPHA15, K_ORDER7, K_SELECT7, K_INDIRECT15)

// The output word's bits (0-3 are the fog's projection and curve).
const uint OUT_FOG_RANGE = 0x10u, OUT_RGBA6 = 0x20u, OUT_DITHER = 0x40u, OUT_ALPHA = 0x80u, OUT_RGB565 = 0x100u;

#ifdef STAGES

// The rest of a draw's state, in a uniform buffer of its own: gx.hpp's DrawConstants.
layout(set = 0, binding = 1, std140) uniform Constants {
    ivec4 sizes[8];
    ivec4 tev[4];
    ivec4 konst[4];
    ivec4 indirect[6];
    ivec4 fog_b;
    ivec4 fog_color;
    vec4 fog;
    vec4 fog_range[3];
    uvec4 lod[2];     // BP 0x80-0x83, 0xA0-0xA3: the samplers have what these say
    uvec4 output_bp;  // BP 0x41, 0x42, 0x43, 0xE8
    uvec4 last_bp;    // BP 0xF1, 0xF3, 0xF4
} constants;

ivec4 sizes(uint i) { return constants.sizes[i]; }
ivec4 tev_start(uint i) { return constants.tev[i]; }
ivec4 konst(uint i) { return constants.konst[i]; }
ivec4 indirect_row(uint i) { return constants.indirect[i]; }
ivec2 fog_b() { return constants.fog_b.xy; }
ivec3 fog_color() { return constants.fog_color.rgb; }
vec4 fog_terms() { return constants.fog; }
vec4 fog_range(uint i) { return constants.fog_range[i]; }
uint alpha_references() { return constants.last_bp.y; }
uint constant_alpha() { return constants.output_bp.y; }
uint ztexture_bias() { return constants.last_bp.z; }

uint shape(uint known, uint reg) { return known; }
uint output_shape() { return K_OUTPUT; }
uint output_flags() { return K_FLAGS; }

#else

ivec4 sizes(uint i) { return ivec4(state(false, AT_SIZES + i)); }
ivec4 tev_start(uint i) { return ivec4(state(false, AT_TEV + i)); }
ivec4 konst(uint i) { return ivec4(state(false, AT_KONST + i)); }
ivec4 indirect_row(uint i) { return ivec4(state(false, AT_INDIRECT + i)); }
ivec2 fog_b() { return ivec2(state(false, AT_FOG_B).xy); }
ivec3 fog_color() { return ivec3(state(false, AT_FOG_COLOR).rgb); }
vec4 fog_terms() { return uintBitsToFloat(state(false, AT_FOG)); }
vec4 fog_range(uint i) { return uintBitsToFloat(state(false, AT_FOG_RANGE + i)); }
uint alpha_references() { return bp(0xF3u); }
uint constant_alpha() { return bp(0x42u); }
uint ztexture_bias() { return bp(0xF4u); }

uint shape(uint known, uint reg) {
    if (SHAPE_KNOWN != 0u) return known;
    return bp(reg);
}
// The word gx.hpp's out_shape makes of the registers for K_OUTPUT.
uint output_shape() {
    uint word = 0u, fog = bp(0xF1u);
    if ((fog & 0xE00000u) != 0u) word = ((fog >> 20u) & 0xFu) | (((bp(0xE8u) >> 10u) & 1u) << 4u);
    uint format = bp(0x43u) & 7u;
    if (format == 1u || format == 2u) word |= (format == 1u ? OUT_RGBA6 : OUT_RGB565) | (((bp(0x41u) >> 2u) & 1u) << 6u);
    return word | (((bp(0x42u) >> 8u) & 1u) << 7u);
}
// The draw's flags as K_FLAGS has them (and FLAG_POINTS, which it hasn't: every module reads that
// one from `draw`): with a second output to blend by, the constant alpha can always be written.
uint output_flags() { return (draw.flags & FLAG_DUAL_SOURCE) != 0u ? draw.flags & ~FLAG_BLENDS_BY_ALPHA : draw.flags; }

Stage stage_of(uint n) {
    if (SHAPE_KNOWN != 0u) {
        switch (n) {  // (not an array: until the loop is unrolled it would be held in registers)
        case 0u: return STAGE_0;
        case 1u: return STAGE_1;
        case 2u: return STAGE_2;
        case 3u: return STAGE_3;
        case 4u: return STAGE_4;
        case 5u: return STAGE_5;
        case 6u: return STAGE_6;
        case 7u: return STAGE_7;
        case 8u: return STAGE_8;
        case 9u: return STAGE_9;
        case 10u: return STAGE_10;
        case 11u: return STAGE_11;
        case 12u: return STAGE_12;
        case 13u: return STAGE_13;
        case 14u: return STAGE_14;
        default: return STAGE_15;
        }
    }
    uvec4 combiners = state(false, AT_BP + ((0xC0u + 2u * n) >> 2u));
    uvec2 pair = (n & 1u) == 0u ? combiners.xy : combiners.zw;
    uint order = bp(0x28u + (n >> 1u)), select = bp(0xF6u + (n >> 1u)), indirect = bp(0x10u + n);
    return (n & 1u) == 0u ? EVEN(pair.x, pair.y, order, select, indirect) : ODD(pair.x, pair.y, order, select, indirect);
}

#endif

uint swap_table(uint n) {  // two bits a component, red's lowest
    uint red_green = n == 0u ? shape(K_SELECT0, 0xF6u) : n == 1u ? shape(K_SELECT2, 0xF8u) : n == 2u ? shape(K_SELECT4, 0xFAu) : shape(K_SELECT6, 0xFCu);
    uint blue_alpha = n == 0u ? shape(K_SELECT1, 0xF7u) : n == 1u ? shape(K_SELECT3, 0xF9u) : n == 2u ? shape(K_SELECT5, 0xFBu) : shape(K_SELECT7, 0xFDu);
    return (red_green & 0xFu) | ((blue_alpha & 0xFu) << 4u);
}
ivec4 swapped(ivec4 v, uint n) {
    uint t = swap_table(n);
    if (t == 0xE4u) return v;  // (each component itself)
    return ivec4(v[t & 3u], v[(t >> 2u) & 3u], v[(t >> 4u) & 3u], v[t >> 6u]);
}

// ---- what stages hand on

ivec4 prev, reg0, reg1, reg2;  // the four registers, eleven bits and a sign's worth a component
ivec4 combined;                // what the last stage run put in its registers
ivec2 moved = ivec2(0);        // its texture coordinate
int bump = 0;                  // the last bump alpha an indirect texture gave
ivec4 texel;                   // the texel it sampled, before its swap table

// ---- texture coordinates, in 1/128 texel

// Coordinate i, 0 to 1 across the texture.
vec2 coordinate(uint i) {
    vec3 c = coord[i];
    // Across one of Vulkan's points, whose corners the vertex shader has no say in, a coordinate
    // may move by the place in the point (gx.vert does it for points made into quads).
    if ((draw.flags & FLAG_POINTS) != 0u && moves_across(i, 19u)) c.xy += gl_PointCoord * across_amount((bp(0x22u) >> 19u) & 7u);
    return c.z == 0.0 ? c.xy : c.xy / c.z;  // (no q, no division: observed)
}

const float FURTHEST = 1073741824.0;  // (what an int surely holds)
ivec2 direct_coordinate(uint i) {
    return ivec2(clamp(coordinate(i) * (128.0 * vec2(sizes(i).zw)), vec2(-FURTHEST), vec2(FURTHEST)));
}

// The LOD bias of a map where the device's samplers have none (0 where they do): the game's, in 1/32
// from BP 0x80-0x83 and 0xA0-0xA3, and the player's. Without mipmaps the sampler's range leaves level 0.
#ifdef STAGES
uint lod_register(uint map) { return constants.lod[map >> 2u][map & 3u]; }
#else
uint lod_register(uint map) { return bp((map < 4u ? 0x80u : 0x9Cu) + map); }
#endif
float lod_bias(uint map) {
    if ((draw.flags & FLAG_LOD_BIAS) == 0u) return 0.0;
    uint mode = lod_register(map);
    float players = (mode & 0x60u) != 0u ? (float((draw.flags >> LOD_BIAS_AT) & 31u) - 8.0) / 4.0 : 0.0;  // (with mipmaps)
    return float(bitfieldExtract(int(mode), 9, 8)) / 32.0 + players;
}

ivec4 sampled(uint map, ivec2 at) {
    // By the console's size of the map, which an enlarged copy's or a replacement's isn't.
    return ivec4(texture(maps[map], vec2(at) / (128.0 * vec2(sizes(map).xy)), lod_bias(map)) * 255.0 + 0.5);
}
// The same, its level of detail that of coordinate i as the vertices have it (GXSetTevIndirect's
// utcLod): an indirect texture's jumps don't take the texel from a smaller level.
ivec4 sampled_unmodified(uint map, ivec2 at, uint i) {
    vec2 size = vec2(sizes(map).xy), plain = coordinate(i) * vec2(sizes(i).zw) / size;
    float wider = exp2(lod_bias(map));
    return ivec4(textureGrad(maps[map], vec2(at) / (128.0 * size), dFdx(plain) * wider, dFdy(plain) * wider) * 255.0 + 0.5);
}

// The direct coordinate's low bits, down to a modulus of 256, 128 .. 16 texels.
int wrapped(int x, uint mode) { return mode == 0u ? x : mode < 6u ? x & ((0x10000 >> mode) - 1) : 0; }  // (7: observed)

// A stage's coordinate moved by an indirect texture.
ivec2 moved_coordinate(uint word, ivec2 direct) {
    uint source = word & 3u, format = (word >> 2u) & 3u, matrix = (word >> 9u) & 3u, kind = (word >> 11u) & 3u;
    bool there = source < ((shape(K_COUNTS, 0u) >> 16u) & 7u);

    ivec3 stu = ivec3(0);  // the texel's alpha, blue and green (observed)
    if (there) {
        uint lookup = shape(K_LOOKUPS, 0x27u) >> (6u * source);
        uint shifts = (source < 2u ? shape(K_SHIFTS0, 0x25u) : shape(K_SHIFTS1, 0x26u)) >> (8u * (source & 1u));
        stu = sampled(lookup & 7u, direct_coordinate((lookup >> 3u) & 7u) >> ivec2(shifts & 15u, (shifts >> 4u) & 15u)).abg;
    }

    // The bump alpha is five bits at most, from the byte's low end but for the 8-bit format, at the top of a byte.
    uint which = (word >> 7u) & 3u;
    if (which != 0u) {
        int byte = which == 1u ? stu.x : which == 2u ? stu.y : stu.z;
        bump = format == 0u ? byte & 0xF8 : (byte << (format == 1u ? 5 : format == 2u ? 4 : 3)) & 0xFF;
    }

    // The offsets, from its high end.
    ivec2 offset = ivec2(0);
    if (there && matrix != 0u && kind != 3u) {  // (3: observed)
        if (format != 0u) stu >>= int(format) + 2;
        stu += ivec3((uvec3(word) >> uvec3(4u, 5u, 6u)) & 1u) * (format == 0u ? -128 : 1);
        ivec4 row = indirect_row(2u * matrix - 2u);
        if (kind == 0u) {
            ivec3 second = indirect_row(2u * matrix - 1u).xyz;
            offset = ivec2(row.x * stu.x + row.y * stu.y + row.z * stu.z, second.x * stu.x + second.y * stu.y + second.z * stu.z) >> 3;
        } else {
            offset = (direct * (kind == 1u ? stu.x : stu.y)) >> 8;
        }
        // By the matrix's scale, 2^-17 to 2^46. (From 2^24 on nothing is left in 24 bits; GLSL has no
        // shift by 32 and more.)
        offset = row.w >= 0 ? offset >> row.w : row.w > -24 ? offset << -row.w : ivec2(0);
    }

    ivec2 sum = ivec2(wrapped(direct.x, (word >> 13u) & 7u), wrapped(direct.y, (word >> 16u) & 7u)) + offset;
    if ((word & 0x100000u) != 0u) sum += moved;
    return (sum << 8) >> 8;  // 24 bits with a sign (observed)
}

// ---- a stage's inputs

ivec4 rasterised(uint choice, uint table) {
    if (choice < 2u) return swapped(ivec4(clamp(choice == 0u ? lit0 : lit1, 0.0, 1.0) * 255.0 + 0.5), table);
    return ivec4(choice == 5u ? bump : choice == 6u ? bump | (bump >> 5) : 0);
}

ivec4 konstant(uint color, uint alpha) {
    ivec4 v = ivec4(0);  // (what no selection gives: observed)
    if (color < 8u) v.rgb = ivec3((int(8u - color) * 255 + 4) >> 3);  // eighths, to the nearest (observed)
    else if (color >= 12u) {
        ivec4 k = konst(color & 3u);
        v.rgb = color < 16u ? k.rgb : ivec3(k[(color >> 2u) & 3u]);
    }
    if (alpha < 8u) v.a = (int(8u - alpha) * 255 + 4) >> 3;
    else if (alpha >= 16u) v.a = konst(alpha & 3u)[(alpha >> 2u) & 3u];
    return v;
}

struct Inputs { ivec4 tex, ras, konst; };

ivec4 held(uint n) { return n == 0u ? prev : n == 1u ? reg0 : n == 2u ? reg1 : reg2; }
ivec3 color_input(uint n, Inputs i) {
    if (n >= 12u) return n == 12u ? ivec3(255) : n == 13u ? ivec3(128) : n == 14u ? i.konst.rgb : ivec3(0);
    ivec4 v = n < 8u ? held(n >> 1u) : n < 10u ? i.tex : i.ras;
    return (n & 1u) == 0u ? v.rgb : v.aaa;
}
int alpha_input(uint n, Inputs i) {
    return n < 4u ? held(n).a : n == 4u ? i.tex.a : n == 5u ? i.ras.a : n == 6u ? i.konst.a : 0;
}

// ---- a stage

// Compare mode: is A above (or equal to) B? The first three operations look at the colour's
// components as one number, of one, two or three bytes; the fourth at each by itself.
bvec4 compared(uint word, ivec4 a, ivec4 b) {
    uint size = (word >> 20u) & 3u;
    bool equal_to = (word & 0x40000u) != 0u;
    if (size == 3u) return equal_to ? equal(a, b) : greaterThan(a, b);
    int mask = size == 0u ? 0xFF : size == 1u ? 0xFFFF : 0xFFFFFF;
    int x = (a.r | (a.g << 8) | (a.b << 16)) & mask, y = (b.r | (b.g << 8) | (b.b << 16)) & mask;
    return bvec4(equal_to ? x == y : x > y);
}

// (d + bias +- lerp(a, b, c)) x scale, on whole numbers; the four components at once, the colour's
// register deciding for three of them and alpha's for the last.
ivec4 mixed(uint color, uint alpha, ivec4 a, ivec4 b, ivec4 c, ivec4 d) {
    uvec4 word = uvec4(uvec3(color), alpha);
    uvec4 bias = (word >> 16u) & 3u, scale = (word >> 20u) & 3u;
    bvec4 minus = notEqual(word & 0x40000u, uvec4(0u)), halved = equal(scale, uvec4(3u));
    ivec4 up = ivec4(mix(scale, uvec4(0u), halved));
    // 256ths: 255 is to count as one, so c is one more from 128 up. A colour is taken to the nearest but
    // for a halved one, whose fraction is dropped; alpha the other way about (observed, no public source).
    ivec4 part = (a << 8) + (b - a) * (c + (c >> 7));
    ivec4 nearly = mix(ivec4(128), ivec4(127), minus);
    ivec4 rounding = mix(nearly, ivec4(0), bvec4(halved.rgb, !halved.a));
    part = ((part << up) + rounding) >> 8;
    ivec4 base = (d + ivec4(bias & 1u) * 128 - ivec4(bias >> 1u) * 128) << up;
    return (base + mix(part, -part, minus)) >> ivec4(halved);
}

void run(Stage s) {
    uint map = s.order & 7u, from = (s.order >> 3u) & 7u, choice = (s.order >> 7u) & 7u;
    ivec2 at = direct_coordinate(from);
    if (s.indirect != 0u) at = moved_coordinate(s.indirect, at);
    moved = at;

    Inputs i;
    i.tex = texel = ivec4(255);  // (no texture: observed)
    if ((s.order & 0x40u) != 0u) {
        texel = (s.indirect & 0x80000u) != 0u ? sampled_unmodified(map, at, from) : sampled(map, at);
        i.tex = swapped(texel, (s.alpha >> 2u) & 3u);
    }
    i.ras = rasterised(choice, s.alpha & 3u);
    i.konst = konstant(s.konst & 31u, (s.konst >> 5u) & 31u);

    // A, B and C are bytes, whatever the register holds; D is all of it.
    ivec4 a = ivec4(color_input((s.color >> 12u) & 15u, i), alpha_input((s.alpha >> 13u) & 7u, i)) & 0xFF;
    ivec4 b = ivec4(color_input((s.color >> 8u) & 15u, i), alpha_input((s.alpha >> 10u) & 7u, i)) & 0xFF;
    ivec4 c = ivec4(color_input((s.color >> 4u) & 15u, i), alpha_input((s.alpha >> 7u) & 7u, i)) & 0xFF;
    ivec4 d = ivec4(color_input(s.color & 15u, i), alpha_input((s.alpha >> 4u) & 7u, i));

    bool color_compares = (s.color & 0x30000u) == 0x30000u, alpha_compares = (s.alpha & 0x30000u) == 0x30000u;
    ivec4 r = ivec4(0);
    if (!color_compares || !alpha_compares) r = mixed(s.color, s.alpha, a, b, c, d);
    if (color_compares) r.rgb = d.rgb + mix(ivec3(0), c.rgb, compared(s.color, a, b).rgb);
    if (alpha_compares) r.a = d.a + (compared(s.alpha, a, b).a ? c.a : 0);
    r.rgb = (s.color & 0x80000u) != 0u ? clamp(r.rgb, 0, 255) : clamp(r.rgb, -1024, 1023);
    r.a = (s.alpha & 0x80000u) != 0u ? clamp(r.a, 0, 255) : clamp(r.a, -1024, 1023);

    uint color_to = (s.color >> 22u) & 3u, alpha_to = (s.alpha >> 22u) & 3u;
    if (color_to == 0u) prev.rgb = r.rgb;
    else if (color_to == 1u) reg0.rgb = r.rgb;
    else if (color_to == 2u) reg1.rgb = r.rgb;
    else reg2.rgb = r.rgb;
    if (alpha_to == 0u) prev.a = r.a;
    else if (alpha_to == 1u) reg0.a = r.a;
    else if (alpha_to == 2u) reg1.a = r.a;
    else reg2.a = r.a;
    combined = r;
}

// The pixel the stages make: where the last one wrote, cut to bytes.
ivec4 combine() {
    prev = tev_start(0u), reg0 = tev_start(1u), reg1 = tev_start(2u), reg2 = tev_start(3u);
#ifdef STAGES
    run(STAGE_0);
#if STAGES > 1
    run(STAGE_1);
#endif
#if STAGES > 2
    run(STAGE_2);
#endif
#if STAGES > 3
    run(STAGE_3);
#endif
#if STAGES > 4
    run(STAGE_4);
#endif
#if STAGES > 5
    run(STAGE_5);
#endif
#if STAGES > 6
    run(STAGE_6);
#endif
#if STAGES > 7
    run(STAGE_7);
#endif
#if STAGES > 8
    run(STAGE_8);
#endif
#if STAGES > 9
    run(STAGE_9);
#endif
#if STAGES > 10
    run(STAGE_10);
#endif
#if STAGES > 11
    run(STAGE_11);
#endif
#if STAGES > 12
    run(STAGE_12);
#endif
#if STAGES > 13
    run(STAGE_13);
#endif
#if STAGES > 14
    run(STAGE_14);
#endif
#if STAGES > 15
    run(STAGE_15);
#endif
#else
    uint stages = ((shape(K_COUNTS, 0u) >> 10u) & 15u) + 1u;
    for (uint n = 0u; n < stages; ++n) run(stage_of(n));
#endif
    return combined & 0xFF;
}

// ---- the alpha test

// (Always and never first, so that a known one leaves nothing: a module that never discards keeps
// the GPU's early depth test.)
bool passes(uint how, int alpha, int reference) {
    if (how == 7u) return true;
    if (how == 0u) return false;
    uint is = alpha < reference ? 1u : alpha == reference ? 2u : 4u;  // the comparison's bits: less, equal, greater
    return (how & is) != 0u;
}
bool alpha_test(uint test, int alpha) {
    uint references = alpha_references();
    bool first = passes(test & 7u, alpha, int(references & 0xFFu)), second = passes((test >> 3u) & 7u, alpha, int((references >> 8u) & 0xFFu));
    uint join = (test >> 6u) & 3u;
    return join == 0u ? first && second : join == 1u ? first || second : join == 2u ? first != second : first == second;
}

#ifdef COVERAGE
// Vulkan's standard sample places, in sixteenths of a pixel, four bits a sample from the lowest.
ivec2 sample_place(uint i) {
    uint xs = SAMPLES == 2u ? 0x4Cu : SAMPLES == 4u ? 0xA2E6u : 0xFB135D79u;
    uint ys = SAMPLES == 2u ? 0x4Cu : SAMPLES == 4u ? 0xEA62u : 0x1F7D39B5u;
    return ivec2((xs >> (4u * i)) & 15u, (ys >> (4u * i)) & 15u);
}
// The samples whose own alpha passes.
int covered(uint test, int alpha) {
    vec2 slope = vec2(dFdx(float(alpha)), dFdy(float(alpha)));
    int mask = 0;
    for (uint i = 0u; i < SAMPLES; ++i) {
        float there = float(alpha) + dot(slope, vec2(sample_place(i) - 8) / 16.0);
        if (alpha_test(test, int(clamp(roundEven(there), 0.0, 255.0)))) mask |= 1 << i;
    }
    return mask;
}
#endif

// ---- depth and fog

const float DEPTHS = 16777216.0;  // 2^24
int pixel_depth() { return int(clamp(gl_FragCoord.z * DEPTHS, 0.0, DEPTHS - 1.0)); }

// The depth after a Z texture: the last stage's texel (US 6,664,958), as a number at the low end of 24
// bits, and a bias. (Before that stage's swap table: no source says which.)
int textured_depth(int depth) {
    uint word = shape(K_ZTEXTURE, 0xF5u), format = word & 3u, how = (word >> 2u) & 3u;
    if (how == 0u) return depth;
    // (Where the bytes are is this renderer's texture decoder's doing.)
    int z = format == 0u ? texel.a : format == 1u ? texel.r | (texel.a << 8) : (texel.r << 16) | (texel.g << 8) | texel.b;
    return (z + int(ztexture_bias() & 0xFFFFFFu) + (how == 1u ? depth : 0)) & 0xFFFFFF;
}

// What the fog's range adjustment multiplies the eye's depth by (US 6,580,430; libogc's
// GX_InitFogAdjTable and GX_SetFogRangeAdj): ten factors, for a pixel 32, 64 .. 320 console pixels to
// either side of the centre column, where it is one; straight lines between them, and the last beyond.
// (The console works it out for two by two pixels at a time: libogc. Here it is each pixel's.)
float range_factor(uint i) { return i == 0u ? 1.0 : fog_range((i - 1u) >> 2u)[(i - 1u) & 3u]; }
float range_adjustment(float centre) {
    float place = min(abs(gl_FragCoord.x / draw.scale_x - centre) / 32.0, 10.0);
    uint i = min(uint(place), 9u);
    return mix(range_factor(i), range_factor(i + 1u), place - float(i));
}

// How much of the fog's colour a pixel at this depth has, in 256ths.
int fog_density(uint word, int depth) {
    vec4 terms = fog_terms();  // A, C, and the range adjustment's centre
    float eye;
    if ((word & 1u) != 0u) {
        eye = terms.x * float(depth) / DEPTHS;
    } else {
        ivec2 b = fog_b();
        int below = b.x - (depth >> b.y);
        // (Nothing below the line: as far as can be. No source has it.)
        eye = below != 0 ? terms.x * DEPTHS / float(below) : sign(terms.x) * 1e30;
    }
    if ((word & OUT_FOG_RANGE) != 0u) eye *= range_adjustment(terms.z);
    float f = clamp(eye - terms.y, 0.0, 1.0);
    uint curve = (word >> 1u) & 7u;
    if (curve >= 4u) {
        bool backward = curve >= 6u;
        float t = backward ? 1.0 - f : f;
        if ((curve & 1u) != 0u) t *= t;
        t = exp2(-8.0 * t);
        f = backward ? t : 1.0 - t;
    }  // (else linear; 1 and 3 too: observed)
    return int(f * 256.0 + 0.5);
}

void main() {
    ivec4 pixel = combine();
    int depth = textured_depth(pixel_depth());

    uint test = shape(K_ALPHA_TEST, 0xF3u);
#ifndef STAGES
    if (SHAPE_KNOWN == 0u) test >>= 16u;  // (the constant is the register's bits from 16 up)
#endif
#ifdef COVERAGE
    int mask = covered(test, pixel.a);
    if (mask == 0) discard;
    gl_SampleMask[0] = mask;
#else
    if (!alpha_test(test, pixel.a)) discard;
#endif
    if (pixel.a == 1) pixel.a = 0;  // (observed; no source has it)

    uint word = output_shape(), flags = output_flags();
#ifdef ZTEX_DEPTH
    // (An RGB565 EFB has sixteen bits of depth. That they are the top ones, cut, is observed.)
    gl_FragDepth = float((word & OUT_RGB565) != 0u ? depth & 0xFFFF00 : depth) / DEPTHS;
#endif
    if ((word & 0xEu) != 0u) {
        int fog = fog_density(word, depth);
        pixel.rgb = (pixel.rgb * (256 - fog) + fog_color() * fog) >> 8;
    }

    // What the EFB keeps of it: eight bits a channel, six, or five, six and five.
    bool narrowed = (flags & FLAG_TRUE_COLOR) == 0u;
    bool six_bits = narrowed && (word & OUT_RGBA6) != 0u, five_six_five = narrowed && (word & OUT_RGB565) != 0u;
    if ((six_bits || five_six_five) && (word & OUT_DITHER) != 0u) {
        // Dither, after the fog: less than one step of what is kept, by the console's pixels in twos
        // (observed; libogc speaks of a pattern of four by four, which no source gives). A colour's own
        // top bits come off first, so white stays white. Five bits have steps twice as large.
        ivec2 at = ivec2(gl_FragCoord.xy / vec2(draw.scale_x, draw.scale_y)) & 1;
        int part = 2 * (at.x ^ at.y) + at.y;
        pixel.rgb += five_six_five ? ivec3(2, 1, 2) * part - (pixel.rgb >> ivec3(5, 6, 5)) : part - (pixel.rgb >> 6);
    }

    int stored = (word & OUT_ALPHA) != 0u && (flags & FLAG_BLENDS_BY_ALPHA) == 0u ? int(constant_alpha() & 0xFFu) : pixel.a;
    ivec4 bytes = ivec4(pixel.rgb, stored);
    target = six_bits ? vec4(bytes >> 2) / 63.0 : vec4(bytes) / 255.0;
    if (five_six_five) target.rgb = vec3(bytes.rgb >> ivec3(3, 2, 3)) / vec3(31.0, 63.0, 31.0);  // (alpha isn't kept)
    factor = vec4(six_bits ? float(pixel.a >> 2) / 63.0 : float(pixel.a) / 255.0);

    // Help for a logic op made by blending (renderer.cpp's kLogicBlend).
    uint help = (flags >> 4u) & 3u;
    if (help == 1u) target = vec4(0.0);
    else if (help == 2u) target = vec4(1.0);
    else if (help == 3u) target = 1.0 - target;
}
