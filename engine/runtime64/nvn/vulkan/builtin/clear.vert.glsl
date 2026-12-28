#version 450
// Clears inside a pass: fullscreen triangle at depth pc.d.x.
layout(push_constant) uniform P { vec4 c; vec4 d; } pc;
void main() {
  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
  gl_Position = vec4(p * 2.0 - 1.0, pc.d.x, 1.0);
}
