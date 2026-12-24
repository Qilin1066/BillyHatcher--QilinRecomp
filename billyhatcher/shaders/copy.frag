// Copies out of the EFB: to the frame buffer, or to a texture as sampling that texture reads it back;
// and the EFB's own picture when its pixel format changes. The order of the steps is US 7,184,059's
// (figures 9 and 12): the box filter, the vertical filter, gamma, luma, the texture's format. Formats
// are libogc's GX_TF_* and GX_CTF_* and YAGCD's texture formats. "Observed" marks what no source has.
//
// All but the numbers is in the specialization constants: the driver drops what a copy doesn't use.
#version 450
layout(location = 0) in vec2 uv;  // in the EFB, 0..1
layout(location = 0) out vec4 result;
layout(set = 0, binding = 0) uniform sampler2D efb;  // its colour (linear), or its depth (nearest)

// The part of renderer.cpp's FullscreenPush read here.
layout(push_constant) uniform Push {
    layout(offset = 44) float gamma;
    layout(offset = 48) uvec3 weights;  // of the line above, the line, the line below; 64 is one
    layout(offset = 60) float lowest;   // the first and the last v the outer lines may be read at
    layout(offset = 64) float highest;
    layout(offset = 68) float line;     // one of the console's lines, in v
} pc;

layout(constant_id = 0) const uint FORMAT = 0xFFFFu;
layout(constant_id = 1) const uint FLAGS = 0u;
layout(constant_id = 2) const uint FILTERED = 1u;  // 0: the outer weights are zero

const uint TO_FRAME_BUFFER = 0xFFFFu, RGB8_TO_RGBA6 = 0xFFFEu, RGBA6_TO_RGB8 = 0xFFFDu;
const bool HALF_SCALE = (FLAGS & 1u) != 0u;
const bool OF_DEPTH = (FLAGS & 2u) != 0u;
const bool HAS_ALPHA = (FLAGS & 4u) != 0u;
const bool TRUE_COLOR = (FLAGS & 8u) != 0u;
const bool SIX_BITS = HAS_ALPHA && !OF_DEPTH && !TRUE_COLOR;  // RGBA6: the image holds n / 63
const bool FIVE_SIX_FIVE = (FLAGS & 16u) != 0u && !OF_DEPTH && !TRUE_COLOR;  // RGB565: n / 31, n / 63, n / 31
const bool INTENSITY = FORMAT < RGBA6_TO_RGB8 && (FORMAT & 0x100u) != 0u;

// ---- reading

uint depth_at(float u, float v) { return min(uint(texture(efb, vec2(u, v)).r * 16777216.0), 0xFFFFFFu); }

uvec4 color_at(float u, float v) {
    uvec4 bytes = uvec4(texture(efb, vec2(u, v)) * 255.0 + 0.5);
    if (SIX_BITS) bytes >>= 2u;
    if (FIVE_SIX_FIVE) {  // (each channel's top bits again below it, and at half scale before the average: observed)
        uvec3 kept = bytes.rgb >> uvec3(3u, 2u, 3u);
        bytes.rgb = (kept << uvec3(3u, 2u, 3u)) | (kept >> uvec3(2u, 4u, 2u));
    }
    return bytes;
}

// A pixel in eight bits a channel. At half scale it is the box of four texels in the columns `u` and
// the rows `v`; otherwise the texel at the first of each.
uvec4 pixel(vec2 u, vec2 v) {
    if (OF_DEPTH) {
        // The 24-bit number's bytes, highest first (libogc: Z8, Z8M, Z8L). At half scale the numbers
        // are averaged, not their bytes, and the fraction dropped (observed).
        uint z = depth_at(u.x, v.x);
        if (HALF_SCALE) z = (z + depth_at(u.y, v.x) + depth_at(u.x, v.y) + depth_at(u.y, v.y)) >> 2u;
        return uvec4(z >> 16u, (z >> 8u) & 255u, z & 255u, 255u);
    }
    uvec4 c = color_at(u.x, v.x);
    if (HALF_SCALE) {
        c += color_at(u.y, v.x) + color_at(u.x, v.y) + color_at(u.y, v.y);
        // Four sixes add up to eight bits, 252 at most, and their top two are added below so that
        // full stays full; of eight bits the average, its fraction dropped (both observed).
        c = SIX_BITS ? c + (c >> 6u) : c >> 2u;
    } else if (SIX_BITS) {
        c = (c << 2u) | (c >> 4u);  // (the top two bits again below them: US 7,184,059)
    }
    if (!HAS_ALPHA) c.a = 255u;
    return c;
}

// The seven taps of US 7,184,059's vertical filter, summed by the CPU into a weight a line; libogc's
// weights add up to 64. The fraction is dropped, and alpha isn't filtered (both observed).
uvec4 filtered_pixel() {
    vec2 u = uv.xx, v = uv.yy;
    if (HALF_SCALE) {  // (uv is the corner the four texels share)
        vec2 texel = 0.5 / vec2(textureSize(efb, 0));
        u += vec2(-texel.x, texel.x);
        v += vec2(-texel.y, texel.y);
    }
    uvec4 here = pixel(u, v);
    uvec3 sum = here.rgb * pc.weights.y;
    if (FILTERED != 0u) {
        // (Each row read is held within the limits, so that a box never reaches past them.)
        sum += pixel(u, clamp(v - pc.line, pc.lowest, pc.highest)).rgb * pc.weights.x;
        sum += pixel(u, clamp(v + pc.line, pc.lowest, pc.highest)).rgb * pc.weights.z;
    }
    // Nine bits are kept: 512 is 0 (observed). Only weights of 129 and more in all get there.
    return uvec4(min((sum >> 6u) & 511u, uvec3(255u)), here.a);
}

// ---- writing

// A byte's top `bits` bits (three at least), and those again below them until the byte is full: what a
// texture of the game's own with the same bits reads as (texture.cpp).
uvec3 widened(uvec3 top, uint bits) { return top | (top >> bits) | (top >> (2u * bits)); }
vec3 narrow(uvec3 bytes, uint bits) { return vec3(widened((bytes >> (8u - bits)) << (8u - bits), bits)) / 255.0; }
float narrow(uint byte, uint bits) { return narrow(uvec3(byte), bits).r; }

vec4 as_texture(uvec4 c) {
    vec4 whole = vec4(c) / 255.0;
    switch (FORMAT & 0xFFu) {
    case 0u: return vec4(narrow(c.r, 4u));                              // I4
    case 1u: case 8u: return whole.rrrr;                                // I8
    case 2u: return vec4(vec3(narrow(c.r, 4u)), narrow(c.a, 4u));       // IA4
    case 3u: return OF_DEPTH ? whole.gggr : whole.rrra;                 // IA8; Z16 (its bytes' order observed)
    case 4u:                                                            // RGB565
        return TRUE_COLOR ? vec4(whole.rgb, 1.0) : vec4(narrow(c.r, 5u), narrow(c.g, 6u), narrow(c.b, 5u), 1.0);
    case 5u:                                                            // RGB5A3: opaque in fives (YAGCD), from 224 on (observed)
        return TRUE_COLOR ? whole : mix(vec4(narrow(c.rgb, 4u), narrow(c.a, 3u)), vec4(narrow(c.rgb, 5u), 1.0), bvec4(c.a >= 224u));
    case 7u: return whole.aaaa;                                         // A8
    case 9u: return whole.gggg;                                         // G8
    case 10u: return whole.bbbb;                                        // B8
    case 11u: return OF_DEPTH ? whole.gggr : whole.rrrg;                // RG8, in IA8; Z16 again, as the SDK asks for it
    case 12u: return OF_DEPTH ? whole.bbbg : whole.gggb;                // GB8, in IA8; Z16L (its bytes' order observed)
    default: return whole;                                              // RGBA8, Z24X8
    }
}

// The EFB's 24 bits a pixel read in its other format: three bytes, or four sixes, the first channel
// highest (the order observed).
vec4 reinterpreted() {
    uvec4 c = uvec4(texelFetch(efb, ivec2(gl_FragCoord.xy), 0) * 255.0 + 0.5);
    if (FORMAT == RGB8_TO_RGBA6) {
        uint bits = (c.r << 16u) | (c.g << 8u) | c.b;
        return vec4((uvec4(bits) >> uvec4(18u, 12u, 6u, 0u)) & 63u) / 63.0;
    }
    c >>= 2u;
    uint bits = (c.r << 18u) | (c.g << 12u) | (c.b << 6u) | c.a;
    return vec4(vec3((uvec3(bits) >> uvec3(16u, 8u, 0u)) & 255u) / 255.0, 1.0);
}

void main() {
    if (FORMAT == RGB8_TO_RGBA6 || FORMAT == RGBA6_TO_RGB8) {
        result = reinterpreted();
        return;
    }
    uvec4 c = filtered_pixel();
    // Gamma 1.7 or 2.2 (US 7,184,059), to the nearest byte (observed). At 1.0 the bytes as they were,
    // whatever a GPU's pow makes of them.
    uvec3 curved = uvec3(pow(vec3(c.rgb) / 255.0, vec3(1.0 / pc.gamma)) * 255.0 + 0.5);
    c.rgb = mix(c.rgb, curved, bvec3(pc.gamma != 1.0));
    if (FORMAT == TO_FRAME_BUFFER) {
        result = vec4(vec3(c.rgb) / 255.0, 1.0);
        return;
    }
    // Luma (US 7,184,059; ITU-R BT.601): 0.257 R + 0.504 G + 0.098 B + 16, in 256ths, to the nearest
    // (observed). 235 at most.
    if (INTENSITY) c.r = (66u * c.r + 129u * c.g + 25u * c.b + 4096u + 128u) >> 8u;
    result = as_texture(c);
}
