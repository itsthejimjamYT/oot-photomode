#version 450
layout(set = 0, binding = 0) uniform U { mat4 mvp; } u;
layout(location = 0) in vec3 pos;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec2 vuv;
void main() { vuv = uv; gl_Position = u.mvp * vec4(pos, 1.0); }
