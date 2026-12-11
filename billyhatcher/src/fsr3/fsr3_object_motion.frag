#version 450
// FSR 3's motion vectors (renderer.cpp, "FSR 3"): each pixel of a draw of
// the 3D scene gets last frame's place less this one's, in render pixels,
// from the two clip positions fsr3_object_motion.vert gives. Compiled to
// SPIR-V by tools/gen/fsr3_motion_spirv.sh.
layout(push_constant) uniform Object {
    layout(offset = 112) vec2 half_size;  // half the draw's viewport, render pixels (after gx.vert's push constants: renderer.cpp's MotionPush)
} pc;
layout(location = 0) in vec4 now;
layout(location = 1) in vec4 then;
layout(location = 0) out vec2 motion;
void main() {
    motion = then.w > 1e-6 && now.w > 1e-6 ? (then.xy / then.w - now.xy / now.w) * pc.half_size : vec2(0.0);
}
