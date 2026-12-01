#version 450
#ifdef QILIN_EARLY_DEPTH
layout(early_fragment_tests) in;
#endif
layout(set = 0, binding = 0) uniform sampler2D tex[4];
layout(location = 0) in vec3 texcoord;
layout(location = 1) in vec4 color0;
layout(location = 2) in vec4 color1;
layout(location = 3) in vec3 projected_texcoord;
layout(location = 4) in vec3 indirect_texcoord;
layout(location = 0) out vec4 pixel;
#ifdef QILIN_DUAL_SOURCE
layout(location = 0, index = 1) out vec4 blend_source;
#endif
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
    uint indirect_texture;
    uint indirect_scale;
    uint indirect_color_mix;
    uint indirect_mask;
    uint indirect_mask_color;
    uint indirect_matrix[3];
} state;

vec2 projected_uv(vec3 stq) {
    return stq.z == 0.0 ? clamp(stq.xy * 0.5, -1.0, 1.0) : stq.xy / stq.z;
}

ivec2 fixed_texcoord(vec3 stq, vec2 units) {
    vec2 st = stq.z == 0.0 ? stq.xy : stq.xy / stq.z;
    return ivec2(clamp(st * units, -1073741824.0, 1073741824.0));
}

ivec3 indirect_sample() {
    vec2 map_units = vec2(textureSize(tex[2], 0)) * 128.0;
    ivec2 scale = ivec2(state.indirect_scale & 15u, state.indirect_scale >> 4);
    ivec2 uv = fixed_texcoord(indirect_texcoord, map_units) >> scale;
    ivec3 sample_abg = ivec3(round(texture(tex[2], vec2(uv) / map_units).abg * 255.0)) - 128;

    // Three BP words hold the signed 11-bit matrix columns and a shared scale.
    ivec2 offset = ivec2(0);
    uint exponent = 0u;
    for (int c = 0; c < 3; ++c) {
        int word = int(state.indirect_matrix[c]);
        offset += ivec2(bitfieldExtract(word, 0, 11), bitfieldExtract(word, 11, 11)) * sample_abg[c];
        exponent |= uint(word >> 22) << (2 * c);
    }
    int shift = 17 - int(exponent);
    offset = offset >> 3;
    offset = shift >= 0 ? offset >> shift : offset << ((-shift) & 31);
    vec2 image_units = vec2(textureSize(tex[1], 0)) * 128.0;
    ivec2 xy = (fixed_texcoord(projected_texcoord, image_units) + offset) << 8 >> 8;
    return ivec3(round(texture(tex[1], vec2(xy) / image_units).rgb * 255.0));
}

ivec3 unpack_rgb(uint packed) {
    return ivec3(uvec3(packed) >> uvec3(0, 8, 16)) & 255;
}

void main() {
    ivec4 t = ivec4(round(texture(tex[0], projected_uv(texcoord)) * 255.0));
    ivec4 a = ivec4(round(color0 * 255.0));
    ivec4 prev = (t * (a + (a >> 7)) + 128) >> 8;
    if (state.texture_alpha_reference < 256u) {
        int compared = uint(t.a) > state.texture_alpha_reference ? int(state.texture_alpha_pass) : 0;
        prev = ivec4(t.rgb, compared);
    }
    if (state.indirect_texture != 0u && state.alpha_only == 0u) {
        ivec3 captured = indirect_sample();
        ivec3 weight = unpack_rgb(state.indirect_color_mix);
        weight += weight >> 7;
        prev.rgb = (prev.rgb * (256 - weight) + captured * weight + 128) >> 8;
        if (state.indirect_mask != 0u) {
            vec2 map_units = vec2(textureSize(tex[2], 0)) * 128.0;
            vec2 mask_units = vec2(textureSize(tex[3], 0)) * 128.0;
            vec2 uv = vec2(fixed_texcoord(indirect_texcoord, map_units)) / mask_units;
            int alpha = int(round(texture(tex[3], uv).a * 255.0));
            int inverse = 256 - alpha - (alpha >> 7);
            ivec3 subtract = (unpack_rgb(state.indirect_mask_color) * inverse + 127) >> 8;
            prev.rgb = max(prev.rgb - subtract, ivec3(0));
        }
    }
    if (state.alpha_reference < 256u && uint(prev.a) <= state.alpha_reference) discard;
#ifdef QILIN_DUAL_SOURCE
    blend_source = vec4(float(prev.a) / 255.0);
#endif
    if (state.alpha_write < 256u) {
        uint alpha6 = state.alpha_write >> 2;
        prev.a = int((alpha6 << 2) | (alpha6 >> 4));
        if (state.alpha_only != 0u) {
            pixel = vec4(0.0, 0.0, 0.0, float(prev.a) / 255.0);
            return;
        }
    }
    prev.rgb = min(prev.rgb + ivec3(round(color1.rgb * 255.0)), ivec3(255));
    if (state.projected_texture != 0u && state.indirect_texture == 0u) {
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
