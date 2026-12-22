#version 450
// The frame as it is, scaled by the sampler (bilinear when smooth, else nearest).
//
// Shown smaller than it is drawn (a render resolution above what the window shows), one tap read
// only the texels nearest each pixel's centre and skipped those between: edges shimmered and fine
// detail aliased as things moved, the extra resolution wasted. There each pixel averages taps
// spread evenly over the texels it covers (up to 4 x 4 of them, each bilinear tap two texels
// wide); shown at its own size or larger, it is the one tap as before.
#extension GL_GOOGLE_include_directive : require
#include "present.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

void main() {
    const vec2 step_uv = fwidth(uv);                              // a window pixel, in texture coordinates
    const vec2 covered = step_uv * vec2(textureSize(frame, 0));  // texels it covers, each way
    const ivec2 taps = ivec2(clamp(ceil(covered * 0.5 - 0.01), vec2(1.0), vec2(4.0)));
    if (taps.x == 1 && taps.y == 1) {
        colour = vec4(textureLod(frame, uv, 0.0).rgb, 1.0);  // (one level: as texture() read it)
        return;
    }
    vec3 sum = vec3(0.0);
    for (int j = 0; j < taps.y; ++j)
        for (int i = 0; i < taps.x; ++i) {
            const vec2 at = uv + (vec2(float(i) + 0.5, float(j) + 0.5) / vec2(taps) - 0.5) * step_uv;
            sum += textureLod(frame, at, 0.0).rgb;
        }
    colour = vec4(sum / float(taps.x * taps.y), 1.0);
}
