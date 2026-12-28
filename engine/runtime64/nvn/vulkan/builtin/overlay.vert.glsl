#version 450
// F11's overlay (../../fps_overlay.h): one rectangle, blended over the window image. pc.r: its corners in NDC
// (x0, y0, x1, y1), pc.c: its colour (alpha: how much of it covers what is under it).
layout(push_constant) uniform P { vec4 r; vec4 c; } pc;
layout(location = 0) flat out vec4 col;
void main() {
  vec2 p = vec2((gl_VertexIndex & 1) != 0 ? pc.r.z : pc.r.x, (gl_VertexIndex & 2) != 0 ? pc.r.w : pc.r.y);
  gl_Position = vec4(p, 0.0, 1.0);
  col = pc.c;
}
