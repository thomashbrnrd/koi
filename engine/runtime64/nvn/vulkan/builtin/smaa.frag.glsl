#version 450
// SMAA 1x (third_party/smaa): the reference SMAA.hlsl in its GLSL mode, High preset, one entry point per pass
// (tools/builtin_spv.py compiles smaa_edge / smaa_weight / smaa_blend with PASS 0 / 1 / 2). pc.a = SMAA_RT_METRICS
// (1 / size, size). The vertex-stage offset helpers run per pixel here. Luma edges (t0 = colour) -> blending
// weights (t0 = edges, t1 = area, t2 = search) -> neighbourhood blending (t0 = colour, t1 = weights). Vulkan's
// texture origin is top-left, as SMAA expects (no flips).
#extension GL_GOOGLE_include_directive : require
layout(push_constant) uniform P { vec4 a; vec4 b; } pc;
#define SMAA_RT_METRICS pc.a
#define SMAA_GLSL_4
#define SMAA_PRESET_HIGH
#include "SMAA.hlsl"
layout(location = 0) out vec4 o;
#if PASS == 0
layout(set = 0, binding = 0) uniform sampler2D t0;
void main() {
  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;
  vec4 off[3];
  SMAAEdgeDetectionVS(uv, off);
  o = vec4(SMAALumaEdgeDetectionPS(uv, off, t0), 0.0, 0.0);
}
#elif PASS == 1
layout(set = 0, binding = 0) uniform sampler2D t0;
layout(set = 0, binding = 1) uniform sampler2D t1;
layout(set = 0, binding = 2) uniform sampler2D t2;
void main() {
  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy, pix;
  vec4 off[3];
  SMAABlendingWeightCalculationVS(uv, pix, off);
  o = SMAABlendingWeightCalculationPS(uv, pix, off, t0, t1, t2, vec4(0.0));
}
#else
layout(set = 0, binding = 0) uniform sampler2D t0;
layout(set = 0, binding = 1) uniform sampler2D t1;
void main() {
  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;
  vec4 off;
  SMAANeighborhoodBlendingVS(uv, off);
  o = vec4(SMAANeighborhoodBlendingPS(uv, off, t0, t1).rgb, 1.0);
}
#endif
