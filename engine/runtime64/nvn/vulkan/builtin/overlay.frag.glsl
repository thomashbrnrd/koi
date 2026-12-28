#version 450
// F11's overlay: the rectangle's colour (blending: overlay.vert).
layout(location = 0) flat in vec4 col;
layout(location = 0) out vec4 o;
void main() { o = col; }
