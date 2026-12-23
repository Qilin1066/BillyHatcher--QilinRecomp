// GX's transform unit: position and normal matrices, the projection, the
// two lighting channels and texture coordinate generation, as Dolphin's
// vertex ubershader computes them (UberShaderVertex.cpp, UberShaderCommon.cpp).
#version 450
#extension GL_GOOGLE_include_directive : require
#include "state.glsl"

layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_normal;
layout(location = 2) in vec3 a_tangent;
layout(location = 3) in vec3 a_binormal;
layout(location = 4) in vec4 a_color0;
layout(location = 5) in vec4 a_color1;
layout(location = 6) in vec2 a_uv[8];
layout(location = 14) in uvec3 a_mtx;

layout(location = 0) out vec4 colors_0;
layout(location = 1) out vec4 colors_1;
layout(location = 2) out vec3 tex[8];

const uint HAS_COL0 = 16u;
// pc.flags: the draw's lines (EXPAND_LINES) or points (EXPAND_POINTS) drawn as quads (gx.hpp's
// Draw::expand): pc.point_size holds the half extents, as two halves (gx.hpp's expand_extents).
const uint EXPAND_LINES = 0x800u, EXPAND_POINTS = 0x1000u;

uint mtx_index(uint i) {  // 0: position, 1-8: texture matrices
    return (a_mtx[i >> 2] >> ((i & 3u) * 8u)) & 0xFFu;
}

ivec4 lighting(uint index, uint attnfunc, uint diffusefunc, vec3 pos, vec3 normal) {
    vec3 ldir, cosAttn, distAttn;
    float dist, dist2, attn;
    Light L = st_light(index);
    switch (attnfunc) {
    case 0u:  // none
    case 2u:  // directional
        ldir = L.pos.xyz - pos;
        attn = 1.0;
        ldir = dot(ldir, ldir) == 0.0 ? normal : normalize(ldir);  // (a light at the vertex: along the normal)
        break;
    case 1u:  // specular
        ldir = L.pos.xyz - pos;
        ldir = dot(ldir, ldir) == 0.0 ? normal : normalize(ldir);  // (as above: no NaN at the vertex)
        attn = (dot(normal, ldir) >= 0.0) ? max(0.0, dot(normal, L.dir.xyz)) : 0.0;
        cosAttn = L.cosatt.xyz;
        distAttn = diffusefunc == 0u || dot(L.distatt.xyz, L.distatt.xyz) == 0.0 ? L.distatt.xyz : normalize(L.distatt.xyz);
        attn = max(0.0, dot(cosAttn, vec3(1.0, attn, attn * attn))) / dot(distAttn, vec3(1.0, attn, attn * attn));
        break;
    case 3u:  // spot
        ldir = L.pos.xyz - pos;
        dist2 = dot(ldir, ldir);
        dist = sqrt(dist2);
        ldir = dist2 == 0.0 ? normal : ldir / dist;  // (a light at the vertex: along the normal, not 0/0)
        attn = max(0.0, dot(ldir, L.dir.xyz));
        attn = max(0.0, L.cosatt.x + L.cosatt.y * attn + L.cosatt.z * attn * attn) / dot(L.distatt.xyz, vec3(1.0, dist, dist2));
        break;
    default:
        attn = 1.0;
        ldir = normal;
        break;
    }
    switch (diffusefunc) {
    case 0u: return ivec4(round(attn * L.color));
    case 1u: return ivec4(round(attn * dot(ldir, normal) * L.color));
    case 2u: return ivec4(round(attn * max(0.0, dot(ldir, normal)) * L.color));
    default: return ivec4(0);
    }
}

// The same vertex must land at exactly the same depth in every pipeline: GX
// games draw a surface again with the depth test EQUAL (multipass lighting,
// shadows, decals), and a driver may otherwise compile the position's maths
// differently per pipeline (fusing a multiply-add in one and not another),
// so the second pass fails in bands and triangles.
invariant gl_Position;

// Where a position lands, as vertex_main places it (x, y and w: a line's other end, for its direction).
vec3 placed(vec3 raw, uint posidx) {
    vec4 rawpos = vec4(raw, 1.0);
    vec4 pos = vec4(dot(st_posmtx(posidx), rawpos), dot(st_posmtx(posidx + 1u), rawpos), dot(st_posmtx(posidx + 2u), rawpos), 1.0);
    vec4 o = vec4(dot(st_projection(0), pos), dot(st_projection(1), pos), 0.0, dot(st_projection(3), pos));
    o.xy *= sign(st_pixel_center().xy * vec2(1.0, -1.0));
    o.xy = o.xy - o.w * st_pixel_center().xy;
    return vec3(o.x, -o.y, o.w);
}

// A line's or point's quad (gx.hpp's kExpandUv): this vertex moved out to its corner, as GX's setup
// unit widens them. A line is widened across its minor axis: up and down where it runs more across
// the screen than down it (in pixels), else left and right, half its width each way, its ends not
// extended; a point is a square of its size about its vertex. With BP 0x22 bit 22 (GXSetFieldMode's
// half aspect ratio: each EFB line shown twice) the height is halved. Texture coordinates whose
// SU_SSIZE says so (bit 18 for lines, 19 for points) grow across the quad by BP 0x22's offset (bits
// 16-18 for lines, 19-21 for points): a line's s on its far side, a point's s and t to its right and
// bottom, as the hardware's point sprites.
void expand(inout vec4 position, inout vec3 o_tex[8]) {
    bool points = (pc.flags & EXPAND_POINTS) != 0u;
    uint code = uint(a_uv[7].y);
    uint corner = code >> 6;
    vec2 ext = unpackHalf2x16(floatBitsToUint(pc.point_size));
    uint lp = bp_dyn(0x22u);
    float down = bits(lp, 22u, 1u) != 0u ? ext.y * 0.5 : ext.y;
    vec2 offset, grow;
    if (points) {
        vec2 c = vec2(float(corner & 1u), float(corner >> 1));
        offset = (c * 2.0 - 1.0) * vec2(ext.x, down);
        grow = c;
    } else {
        vec3 other = placed(vec3(a_uv[6], a_uv[7].x), code & 63u);
        // The direction in device coordinates, times both ends' w (the signs of the two agree; only
        // the two components' sizes are compared, in pixels: ext is a pixel's share of each axis).
        vec2 d = other.xy * position.w - position.xy * other.z;
        float side = (corner & 1u) != 0u ? 1.0 : -1.0;
        offset = abs(d.x) * ext.y >= abs(d.y) * ext.x ? vec2(0.0, side * down) : vec2(side * ext.x, 0.0);
        grow = vec2(float(corner & 1u), 0.0);
    }
    position.xy += offset * position.w;
    const float kOffsets[8] = float[8](0.0, 1.0 / 16.0, 1.0 / 8.0, 1.0 / 4.0, 1.0 / 2.0, 1.0, 1.0, 1.0);
    float amount = kOffsets[points ? bits(lp, 19u, 3u) : bits(lp, 16u, 3u)];
    uint enable = points ? 19u : 18u;
    for (uint i = 0u; i < 8u; i++)
        if (bits(bp_dyn(0x30u + 2u * i), enable, 1u) != 0u) o_tex[i].xy += grow * amount;
}

// A point of an object as vertex_main places it in clip space, under position matrix row `posidx`.
vec4 clip_position(vec3 raw, uint posidx) {
    vec4 rawpos = vec4(raw, 1.0);
    vec4 pos = vec4(dot(st_posmtx(posidx), rawpos), dot(st_posmtx(posidx + 1u), rawpos), dot(st_posmtx(posidx + 2u), rawpos), 1.0);
    vec4 o = vec4(dot(st_projection(0), pos), dot(st_projection(1), pos), dot(st_projection(2), pos), dot(st_projection(3), pos));
    o.z = o.w * st_pixel_center().w - o.z * st_pixel_center().z;
    o.xy *= sign(st_pixel_center().xy * vec2(1.0, -1.0));
    o.xy = o.xy - o.w * st_pixel_center().xy;
    return vec4(o.x, -o.y, o.z, o.w);
}

// GXSetCoPlanar (BP 0x00 bit 19, zfreeze): the draw's depth is the reference triangle's, the last
// drawn before it was set (state.glsl's st_zfreeze: its corners, in the object space of position
// matrix row `row`), as the setup unit keeps that triangle's plane of depth for the decals after
// it. Each vertex takes the plane's depth where it lands on the screen; the rasteriser interpolates
// depth linearly across the screen, so every pixel between gets the plane's own. A reference behind
// the eye or seen edge on has no plane: the draw keeps its own depth.
void freeze_depth(inout vec4 position, uint row) {
    vec4 a = clip_position(st_zfreeze(0u).xyz, row), b = clip_position(st_zfreeze(1u).xyz, row), c = clip_position(st_zfreeze(2u).xyz, row);
    if (!(a.w > 0.0 && b.w > 0.0 && c.w > 0.0 && position.w > 0.0)) return;
    vec3 A = a.xyz / a.w, B = b.xyz / b.w, C = c.xyz / c.w;
    vec3 n = cross(B - A, C - A);
    if (!(abs(n.z) > 1e-20)) return;
    vec2 p = position.xy / position.w;
    position.z = (A.z - (n.x * (p.x - A.x) + n.y * (p.y - A.y)) / n.z) * position.w;
}

void vertex_main() {
    vec4 rawpos = vec4(a_pos, 1.0);
    uint posidx = mtx_index(0u);
    vec4 P0 = st_posmtx(posidx), P1 = st_posmtx(posidx + 1u), P2 = st_posmtx(posidx + 2u);
    uint normidx = posidx >= 32u ? posidx - 32u : posidx;
    vec3 N0 = st_nrmmtx(normidx).xyz, N1 = st_nrmmtx((normidx + 1u) & 31u).xyz, N2 = st_nrmmtx((normidx + 2u) & 31u).xyz;

    vec4 pos = vec4(dot(P0, rawpos), dot(P1, rawpos), dot(P2, rawpos), 1.0);
    vec4 o_pos = vec4(dot(st_projection(0), pos), dot(st_projection(1), pos), dot(st_projection(2), pos), dot(st_projection(3), pos));

    vec3 _normal = vec3(dot(N0, a_normal), dot(N1, a_normal), dot(N2, a_normal));
    if (dot(_normal, _normal) != 0.0) _normal = normalize(_normal);  // (a zero normal lights as zero, not as NaN)
    vec3 _tangent = vec3(dot(N0, a_tangent), dot(N1, a_tangent), dot(N2, a_tangent));
    vec3 _binormal = vec3(dot(N0, a_binormal), dot(N1, a_binormal), dot(N2, a_binormal));

    // Lighting: two channels, colour and alpha each with its own control.
    vec4 vertex_color[2] = vec4[2](a_color0, a_color1);
    vec4 lit[2];
    for (uint chan = 0u; chan < 2u; chan++) {
        uint colorreg = chan == 0u ? st_xf(0).y : st_xf(0).z;
        uint alphareg = chan == 0u ? st_xf(0).w : st_xf(1).x;
        ivec4 mat = st_materials(chan + 2u);
        ivec4 lacc = ivec4(255);
        if (bits(colorreg, 0u, 1u) != 0u) mat.xyz = ivec3(round(vertex_color[chan].xyz * 255.0));
        if (bits(alphareg, 0u, 1u) != 0u) mat.w = int(round(vertex_color[chan].w * 255.0));
        else mat.w = st_materials(chan + 2u).w;
        if (bits(colorreg, 1u, 1u) != 0u) {
            if (bits(colorreg, 6u, 1u) != 0u) lacc.xyz = ivec3(round(vertex_color[chan].xyz * 255.0));
            else lacc.xyz = st_materials(chan).xyz;
            uint mask = bits(colorreg, 2u, 4u) | (bits(colorreg, 11u, 4u) << 4u);
            uint attn = bits(colorreg, 9u, 2u), diffuse = bits(colorreg, 7u, 2u);
            for (uint l = 0u; l < 8u; l++)
                if ((mask & (1u << l)) != 0u) lacc.xyz += lighting(l, attn, diffuse, pos.xyz, _normal).xyz;
        }
        if (bits(alphareg, 1u, 1u) != 0u) {
            if (bits(alphareg, 6u, 1u) != 0u) {
                if ((pc.has & (HAS_COL0 << chan)) != 0u) lacc.w = int(round(vertex_color[chan].w * 255.0));
                else if ((pc.has & HAS_COL0) != 0u) lacc.w = int(round(vertex_color[0].w * 255.0));
                else lacc.w = 255;
            } else {
                lacc.w = st_materials(chan).w;
            }
            uint mask = bits(alphareg, 2u, 4u) | (bits(alphareg, 11u, 4u) << 4u);
            uint attn = bits(alphareg, 9u, 2u), diffuse = bits(alphareg, 7u, 2u);
            for (uint l = 0u; l < 8u; l++)
                if ((mask & (1u << l)) != 0u) lacc.w += lighting(l, attn, diffuse, pos.xyz, _normal).w;
        }
        lacc = clamp(lacc, 0, 255);
        lit[chan] = vec4((mat * (lacc + (lacc >> 7))) >> 8) / 255.0;
    }
    vec4 o_colors_0 = lit[0], o_colors_1 = lit[1];

    // Texture coordinate generation.
    vec3 o_tex[8];
    for (uint i = 0u; i < 8u; i++) o_tex[i] = vec3(0.0);
    uint num_texgen = st_xf(1).z;
    for (uint texgen = 0u; texgen < num_texgen; texgen++) {
        uint info = st_xf(2u + (texgen >> 2))[texgen & 3u];
        vec4 coord = vec4(0.0, 0.0, 1.0, 1.0);
        uint source = bits(info, 7u, 5u);
        if (source == 0u) coord.xyz = rawpos.xyz;
        else if (source == 1u) { if ((pc.has & 2u) != 0u) coord.xyz = a_normal; }
        else if (source == 3u) { if ((pc.has & 4u) != 0u) coord.xyz = a_tangent; }
        else if (source == 4u) { if ((pc.has & 8u) != 0u) coord.xyz = a_binormal; }
        else if (source >= 5u && source <= 12u) {
            uint t = source - 5u;
            if ((pc.has & (64u << t)) != 0u) coord = vec4(a_uv[t], 1.0, 1.0);
        }
        if (bits(info, 2u, 1u) == 0u) coord.z = 1.0;  // AB11 input form
        if (isnan(coord.x)) coord.x = 1.0;
        if (isnan(coord.y)) coord.y = 1.0;
        if (isnan(coord.z)) coord.z = 1.0;

        uint type = bits(info, 4u, 3u);
        vec3 out_tex;
        if (type == 1u) {  // emboss
            uint light = bits(info, 15u, 3u), src = bits(info, 12u, 3u);
            out_tex = src < texgen ? o_tex[src] : vec3(0.0);
            vec3 ldir = st_light(light).pos.xyz - pos.xyz;
            if (dot(ldir, ldir) != 0.0) ldir = normalize(ldir);  // (a light at the vertex shifts nothing)
            out_tex += vec3(dot(ldir, _tangent), dot(ldir, _binormal), 0.0);
        } else if (type == 2u) {
            out_tex = vec3(o_colors_0.x, o_colors_0.y, 1.0);
        } else if (type == 3u) {
            out_tex = vec3(o_colors_1.x, o_colors_1.y, 1.0);
        } else {
            uint m = mtx_index(1u + texgen);
            if (bits(info, 1u, 1u) != 0u)  // STQ
                out_tex = vec3(dot(coord, st_posmtx(m)), dot(coord, st_posmtx(m + 1u)), dot(coord, st_posmtx(m + 2u)));
            else
                out_tex = vec3(dot(coord, st_posmtx(m)), dot(coord, st_posmtx(m + 1u)), 1.0);
        }
        if (type == 0u && st_xf(1).y != 0u) {  // dual texture transform (of regular texture coordinates only)
            uint post = st_xf(4u + (texgen >> 2))[texgen & 3u];
            uint base = bits(post, 0u, 6u);
            vec4 Q0 = st_postmtx(base & 63u), Q1 = st_postmtx((base + 1u) & 63u), Q2 = st_postmtx((base + 2u) & 63u);
            // (Normalised first if asked: a zero vector, an environment map's coordinate from a zero
            // normal, stays zero rather than NaN, which sampled black or garbage.)
            if (bits(post, 8u, 1u) != 0u && dot(out_tex, out_tex) != 0.0) out_tex = normalize(out_tex);
            out_tex = vec3(dot(Q0.xyz, out_tex) + Q0.w, dot(Q1.xyz, out_tex) + Q1.w, dot(Q2.xyz, out_tex) + Q2.w);
        }
        if (type == 0u && out_tex.z == 0.0)
            out_tex.xy = clamp(out_tex.xy / 2.0, vec2(-1.0), vec2(1.0));
        o_tex[texgen] = out_tex;
    }

    uint num_chans = st_xf(0).x;
    if (num_chans == 0u) o_colors_0 = vec4(0.0);
    if (num_chans <= 1u) o_colors_1 = vec4(0.0);

    // Depth into Vulkan's range, the half-pixel offset, Vulkan's y.
    o_pos.z = o_pos.w * st_pixel_center().w - o_pos.z * st_pixel_center().z;
    o_pos.xy *= sign(st_pixel_center().xy * vec2(1.0, -1.0));
    o_pos.xy = o_pos.xy - o_pos.w * st_pixel_center().xy;

    vec4 position = vec4(o_pos.x, -o_pos.y, o_pos.z, o_pos.w);
    if ((pc.flags & (EXPAND_LINES | EXPAND_POINTS)) != 0u) expand(position, o_tex);
    else if (st_zfreeze(0u).w != 0.0) freeze_depth(position, uint(st_zfreeze(0u).w) - 1u);
    colors_0 = o_colors_0;
    colors_1 = o_colors_1;
    tex = o_tex;
    gl_Position = position;
    gl_PointSize = pc.point_size;  // used only when drawing points
}

// Two copies, each with g_table a constant once the driver inlines them: a frame drawn for itself
// (pc.table 0, no pictures between) reads its blocks straight from the push constants, as fast as
// before there were tables; a held frame's drawing and its pictures (renderer.cpp's segments) see
// whether this is a picture.
void main() {
    if (pc.table == 0u) {
        g_table = false;
        vertex_main();
    } else if (st[pc.table].x == 0u) {
        g_table = false;
        vertex_main();
    } else {
        g_table = true;
        vertex_main();
    }
}
