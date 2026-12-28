#version 450
// Clears inside a pass: writes the push-constant colour to colour target IDX as TY (tools/builtin_spv.py compiles
// clear.frag.<f|i|u><0-7>: TY vec4 / ivec4 / uvec4, CV the colour reinterpreted to it). NONE: no colour output.
#ifndef NONE
layout(push_constant) uniform P { vec4 c; vec4 d; } pc;
layout(location = IDX) out TY o;
void main() { o = CV; }
#else
void main() {}
#endif
