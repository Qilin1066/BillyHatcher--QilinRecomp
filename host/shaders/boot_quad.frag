#version 450
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec3 texcoord;
layout(location = 1) in vec4 color0;
layout(location = 2) in vec4 color1;
layout(location = 0) out vec4 pixel;
layout(push_constant) uniform PixelState {
    uint alpha_reference;
    uint rgba6;
    uint alpha_write;
} state;

void main() {
    vec2 uv = texcoord.z == 0.0 ? clamp(texcoord.xy * 0.5, -1.0, 1.0) : texcoord.xy / texcoord.z;
    ivec4 t = ivec4(round(texture(tex, uv) * 255.0));
    ivec4 a = ivec4(round(color0 * 255.0));
    ivec4 prev = (t * (a + (a >> 7)) + 128) >> 8;
    if (uint(prev.a) <= state.alpha_reference) discard;
    if (state.alpha_write < 256u) {
        uint alpha6 = state.alpha_write >> 2;
        pixel = vec4(0.0, 0.0, 0.0, float((alpha6 << 2) | (alpha6 >> 4)) / 255.0);
        return;
    }
    prev.rgb = min(prev.rgb + ivec3(round(color1.rgb * 255.0)), ivec3(255));
    if (state.rgba6 != 0u) {
        ivec2 p = ivec2(gl_FragCoord.xy) & 1;
        int dither = (p.x ^ p.y) * 2 + p.y;
        ivec3 rgb6 = (prev.rgb - (prev.rgb >> 6) + dither) >> 2;
        prev.rgb = (rgb6 << 2) | (rgb6 >> 4);
    }
    pixel = vec4(prev) / 255.0;
}
