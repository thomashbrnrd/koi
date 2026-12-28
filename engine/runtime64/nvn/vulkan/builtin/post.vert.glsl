#version 450
// Post passes before the present (Video tab "Anti-aliasing" / "Upscaler", exec.c vk_present_draw): a fullscreen
// triangle into an image the size of the pass's output; push constants: two vec4.
void main() {
  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
