#version 450
// Present: fullscreen triangle into the swapchain image. pc.a.x: flip (lower-left origin), pc.crop: uv crop (origin, size).
// Vulkan NDC y points down.
layout(push_constant) uniform P { vec4 a; vec4 crop; } pc;
layout(location = 0) out vec2 uv;
void main() {
  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
  vec2 u = vec2(p.x, pc.a.x > 0.5 ? 1.0 - p.y : p.y);
  uv = pc.crop.xy + u * pc.crop.zw;
}
