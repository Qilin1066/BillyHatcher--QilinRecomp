// FSR 3's motion vectors (renderer.cpp, "FSR 3"): a draw of the 3D scene
// drawn again into the motion image, placed by this frame's position matrices
// and projection exactly as gx.vert places it (so it meets its own depth),
// and by last frame's (the matrices paired with this frame's, interp.hpp's
// Blender at phase 0: the camera's motion and the object's alike). The
// states' buffer here is Slot::before: the frame's blocks, then last frame's
// as a picture between frames has them, with their table at pc.table. Both
// clip positions go to fsr3_object_motion.frag. Compiled to SPIR-V by
// tools/gen/fsr3_motion_spirv.sh.
#version 450
#extension GL_GOOGLE_include_directive : require
#include "state.glsl"

layout(location = 0) in vec3 a_pos;
layout(location = 14) in uvec3 a_mtx;

layout(location = 0) out vec4 now;
layout(location = 1) out vec4 then;

// The same maths as gx.vert's, for the same depth.
invariant gl_Position;

vec4 placed() {
    vec4 rawpos = vec4(a_pos, 1.0);
    uint posidx = a_mtx[0] & 0xFFu;
    vec4 P0 = st_posmtx(posidx), P1 = st_posmtx(posidx + 1u), P2 = st_posmtx(posidx + 2u);
    vec4 pos = vec4(dot(P0, rawpos), dot(P1, rawpos), dot(P2, rawpos), 1.0);
    vec4 o_pos = vec4(dot(st_projection(0), pos), dot(st_projection(1), pos), dot(st_projection(2), pos), dot(st_projection(3), pos));
    o_pos.z = o_pos.w * st_pixel_center().w - o_pos.z * st_pixel_center().z;
    o_pos.xy *= sign(st_pixel_center().xy * vec2(1.0, -1.0));
    o_pos.xy = o_pos.xy - o_pos.w * st_pixel_center().xy;
    return vec4(o_pos.x, -o_pos.y, o_pos.z, o_pos.w);
}

void main() {
    g_table = false;  // this frame's
    gl_Position = placed();
    now = gl_Position;
    g_table = true;  // last frame's
    then = placed();
}
