#version 450
layout(push_constant) uniform P { mat4 m; vec4 k; } pc;
layout(location = 0) in vec3 pos;
layout(location = 0) out float f;
void main() {
  gl_Position = pc.m * vec4(pos, 1.0);
  f = pc.k.x;
  if (pc.k.y > 0.5) { gl_Position.x += 1.0; return; }
  gl_Position.y += 1.0;
}
