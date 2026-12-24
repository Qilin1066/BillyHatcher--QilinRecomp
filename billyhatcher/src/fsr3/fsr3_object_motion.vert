#version 450
#extension GL_GOOGLE_include_directive : require
// FSR 3's motion vectors (renderer.cpp, "FSR 3"): the scene's triangles once more, with where each
// vertex is this frame and where last frame's matrices have it; fsr3_object_motion.frag takes the
// difference. Drawn over the scene's own depth with a less-or-equal test, so gl_Position is made by
// the same code as gx.vert's (state.glsl). Compiled by tools/gen/fsr3_motion_spirv.sh.
#include "state.glsl"

layout(location = 0) in vec3 position;
layout(location = 14) in uvec3 matrix_rows;  // (the lowest byte is the position's)

layout(location = 0) out vec4 now;
layout(location = 1) out vec4 then;
invariant gl_Position;

void main() {
    uint row = matrix_rows.x & 0xFFu;
    gl_Position = clip_position(false, eye_position(false, position, row));
    now = gl_Position;
    // The states' buffer bound here always has a table, and what it names are last frame's blocks.
    then = clip_position(true, eye_position(true, position, row));
}
