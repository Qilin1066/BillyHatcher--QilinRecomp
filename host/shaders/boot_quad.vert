#version 450
layout(location = 0) in vec4 position;
layout(location = 1) in vec3 stq;
layout(location = 2) in vec4 primary;
layout(location = 3) in vec4 secondary;
layout(location = 4) in vec3 projected_stq;
layout(location = 5) in vec3 indirect_stq;
layout(location = 0) out vec3 texcoord;
layout(location = 1) out vec4 color0;
layout(location = 2) out vec4 color1;
layout(location = 3) out vec3 projected_texcoord;
layout(location = 4) out vec3 indirect_texcoord;

void main() {
    gl_Position = position;
    texcoord = stq;
    color0 = primary;
    color1 = secondary;
    projected_texcoord = projected_stq;
    indirect_texcoord = indirect_stq;
}
