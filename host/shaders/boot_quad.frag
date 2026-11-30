#version 450
#ifdef QILIN_EARLY_DEPTH
layout(early_fragment_tests) in;
#endif
layout(set = 0, binding = 0) uniform sampler2D tex[2];
layout(location = 0) in vec3 texcoord;
layout(location = 1) in vec4 color0;
layout(location = 2) in vec4 color1;
layout(location = 3) in vec3 projected_texcoord;
layout(location = 0) out vec4 pixel;
layout(push_constant) uniform PixelState {
    uint alpha_reference;
    uint rgba6;
    uint alpha_write;
    uint alpha_only;
    uint fog_color;
    uint fog_b;
    uint fog_shift;
    uint perspective_fog;
    float fog_a;
    float fog_c;
    uint projected_texture;
    uint texture_alpha_reference;
    uint texture_alpha_pass;
} state;

vec2 projected_uv(vec3 stq) {
    return stq.z == 0.0 ? clamp(stq.xy * 0.5, -1.0, 1.0) : stq.xy / stq.z;
}

void main() {
    ivec4 t = ivec4(round(texture(tex[0], projected_uv(texcoord)) * 255.0));
    ivec4 a = ivec4(round(color0 * 255.0));
    ivec4 prev = (t * (a + (a >> 7)) + 128) >> 8;
    if (state.texture_alpha_reference < 256u) {
        int compared = uint(t.a) > state.texture_alpha_reference ? int(state.texture_alpha_pass) : 0;
        prev = ivec4(t.rgb, compared);
    }
    if (state.alpha_reference < 256u && uint(prev.a) <= state.alpha_reference) discard;
    if (state.alpha_write < 256u) {
        uint alpha6 = state.alpha_write >> 2;
        prev.a = int((alpha6 << 2) | (alpha6 >> 4));
        if (state.alpha_only != 0u) {
            pixel = vec4(0.0, 0.0, 0.0, float(prev.a) / 255.0);
            return;
        }
    }
    prev.rgb = min(prev.rgb + ivec3(round(color1.rgb * 255.0)), ivec3(255));
    if (state.projected_texture != 0u) {
        ivec3 mask = ivec3(round(texture(tex[1], projected_uv(projected_texcoord)).rgb * 255.0));
        prev.rgb = (prev.rgb * (256 - mask - (mask >> 7)) + 128) >> 8;
    }
    if (state.rgba6 != 0u) {
        ivec2 p = ivec2(gl_FragCoord.xy) & 1;
        int dither = (p.x ^ p.y) * 2 + p.y;
        prev.rgb = prev.rgb - (prev.rgb >> 6) + dither;
    }
    if (state.fog_color != 0u) {
        int z = int(clamp(gl_FragCoord.z * 16777216.0, 0.0, 16777215.0));
        float distance = state.perspective_fog != 0u ?
            state.fog_a * 16777216.0 / float(int(state.fog_b) - (z >> state.fog_shift)) :
            state.fog_a * float(z) / 16777216.0;
        int factor = int(round(clamp(distance - state.fog_c, 0.0, 1.0) * 256.0));
        ivec3 fog_rgb = ivec3(state.fog_color >> 16, state.fog_color >> 8, state.fog_color) & 255;
        prev.rgb = (prev.rgb * (256 - factor) + fog_rgb * factor) >> 8;
    }
    if (state.rgba6 != 0u) {
        ivec3 rgb6 = prev.rgb >> 2;
        prev.rgb = (rgb6 << 2) | (rgb6 >> 4);
    }
    pixel = vec4(prev) / 255.0;
}
