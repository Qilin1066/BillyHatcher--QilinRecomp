#version 450
// The frame as it is, scaled by the sampler (bilinear when smooth, else nearest).
//
// Where the frame is drawn larger than it is shown (an internal resolution above the window's:
// supersampling), one tap per window pixel would read only a few of the frame's pixels under it
// and skip the rest, so edges would stay jagged and shimmer as they move. There each window
// pixel takes the average of the frame's pixels under it instead (an area filter), in linear
// light, so thin bright lines keep their brightness.
#extension GL_GOOGLE_include_directive : require
#include "present.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

void main() {
    // The frame's pixels per window pixel, across and down (uv runs 0..1 over the picture's place).
    const vec2 size = vec2(textureSize(frame, 0));
    const vec2 texels = abs(vec2(dFdx(uv.x), dFdy(uv.y))) * size;
    // (A hair over 1 is still 1:1: the derivatives round, and the average of one tap blurred a picture shown
    // at its own size through the power curve and back.)
    if (texels.x <= 1.001 && texels.y <= 1.001) {
        colour = vec4(textureLod(frame, uv, 0.0).rgb, 1.0);
        return;
    }
    // n taps a side, each at the centre of an equal share of the pixel's footprint (at most 8: an
    // 8x frame in a window of the console's size); a bilinear tap covers its share.
    const ivec2 n = ivec2(clamp(ceil(texels), vec2(1.0), vec2(8.0)));
    const vec2 step_ = max(texels, vec2(1.0)) / (vec2(n) * size);
    const vec2 first = uv - 0.5 * step_ * vec2(n - 1);
    vec3 sum = vec3(0.0);
    for (int y = 0; y < n.y; ++y)
        for (int x = 0; x < n.x; ++x) sum += pow(textureLod(frame, first + step_ * vec2(x, y), 0.0).rgb, vec3(2.2));
    colour = vec4(pow(sum / float(n.x * n.y), vec3(1.0 / 2.2)), 1.0);
}
