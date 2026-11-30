#version 450
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec3 texcoord;
layout(location = 1) in vec4 color0;
layout(location = 2) in vec4 color1;
layout(location = 0) out vec4 pixel;
layout(push_constant) uniform AlphaTest { uint reference; } alpha_test;

void main() {
    vec2 uv = texcoord.z == 0.0 ? clamp(texcoord.xy * 0.5, -1.0, 1.0) : texcoord.xy / texcoord.z;
    ivec4 t = ivec4(round(texture(tex, uv) * 255.0));
    ivec4 a = ivec4(round(color0 * 255.0));
    ivec4 prev = (t * (a + (a >> 7)) + 128) >> 8;
    if (uint(prev.a) <= alpha_test.reference) discard;
    prev.rgb = min(prev.rgb + ivec3(round(color1.rgb * 255.0)), ivec3(255));
    pixel = vec4(prev) / 255.0;
}
