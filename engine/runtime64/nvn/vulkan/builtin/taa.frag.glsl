#version 450
// The DLSS stand-in's temporal resolve (exec.c dlss_resolve): this frame blended with the last result, at the input's
// size. Switch 2 games render effects in a checkerboard that alternates every frame (Fire Emblem Fortune's Weave's
// ambient occlusion) and leave combining frames to DLSS; shown raw it is a dot grid that flickers. The camera's
// sub-pixel jitter (DLSS's jitter offset) is taken out by sampling this frame where it moved the picture. With the
// game's motion vectors, the history is read where the pixel was last frame; a pixel that didn't move blends over many
// frames unclamped - a line thinner than a pixel, hit by the jittered samples only now and then, settles instead of
// jumping (as DLSS does). Moving ones (or no vectors): half and half, the history clamped to this frame's 3x3
// neighbourhood so moving edges don't smear.
// a.xy = the input's origin in its texture (texels), a.zw = its size; b.x = the history's weight (0: none), b.yz = the
// jitter to take out (input texels), b.w = 1: motion vectors bound; m.xy = their scale to input texels, m.zw = an input
// texel's position -> theirs.
layout(set = 0, binding = 0) uniform sampler2D cur;
layout(set = 0, binding = 1) uniform sampler2D hist;
layout(set = 0, binding = 2) uniform sampler2D mvt;
layout(push_constant) uniform P { vec4 a; vec4 b; vec4 m; vec4 n; } pc;
layout(location = 0) out vec4 o;
vec3 tap(ivec2 p) { return texelFetch(cur, ivec2(pc.a.xy) + clamp(p, ivec2(0), ivec2(pc.a.zw) - 1), 0).rgb; }
vec3 tapf(vec2 p) {  // (bilinear at a texel position: p = centre - 0.5)
  ivec2 i = ivec2(floor(p));
  vec2 f = p - vec2(i);
  return mix(mix(tap(i), tap(i + ivec2(1, 0)), f.x), mix(tap(i + ivec2(0, 1)), tap(i + ivec2(1, 1)), f.x), f.y);
}
vec3 htap(ivec2 p) { return texelFetch(hist, clamp(p, ivec2(0), ivec2(pc.a.zw) - 1), 0).rgb; }
vec3 htapf(vec2 p) {
  ivec2 i = ivec2(floor(p));
  vec2 f = p - vec2(i);
  return mix(mix(htap(i), htap(i + ivec2(1, 0)), f.x), mix(htap(i + ivec2(0, 1)), htap(i + ivec2(1, 1)), f.x), f.y);
}
void main() {
  ivec2 ip = ivec2(gl_FragCoord.xy);
  vec3 c = tapf(vec2(ip) + pc.b.yz), mn = c, mx = c;
  for (int y = -1; y <= 1; y++)
    for (int x = -1; x <= 1; x++) {
      vec3 s = tap(ip + ivec2(x, y));
      mn = min(mn, s);
      mx = max(mx, s);
    }
  vec2 mv = vec2(0.0);
  if (pc.b.w > 0.5) mv = texelFetch(mvt, ivec2((vec2(ip) + 0.5) * pc.m.zw), 0).xy * pc.m.xy;
  bool still = pc.b.w > 0.5 && dot(mv, mv) < 0.0004;  // (under 0.02 of a texel)
  vec2 prev = vec2(ip) + mv;
  bool inside = all(greaterThanEqual(prev, vec2(-0.5))) && all(lessThan(prev, pc.a.zw - 0.5));
  vec3 h = htapf(prev);
  float w = pc.b.x;
  if (!inside) w = 0.0;
  else if (still && w > 0.0) w = 0.9;
  else h = clamp(h, mn, mx);
  o = vec4(mix(c, h, w), 1.0);
}
