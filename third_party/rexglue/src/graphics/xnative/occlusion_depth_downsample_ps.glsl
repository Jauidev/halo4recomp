#version 450

// Xcompiler (Halo 4, rend53, 2026-12-06): Halo 4 tests its occlusion shapes (the type 2 object
// boxes, sub_8260CC80, and the type 4 light spheres, sub_8226CDF0) against a 640x360 depth
// (400D8E10) at the same EDRAM base as the 1280x720 scene depth the prepass just wrote: on the
// console it is that depth seen four samples to a pixel. Here it is an image of its own, and it was
// never written: every shape passed and the title drew everything. This fills it from the scene
// depth, each pixel with the farthest of its 2x2 samples, so a shape that would pass any of the
// four still passes (a box is never hidden where the console would see it).
layout(set = 0, binding = 0) uniform sampler2D source_depth;
layout(push_constant) uniform DownsampleConstants {
  uint farthest_is_max;  // 0: reversed Z (far 0, GEQUAL tests), 1: far 1 (LEQUAL tests)
} constants;

void main() {
  ivec2 source = ivec2(gl_FragCoord.xy) * 2;
  float d0 = texelFetch(source_depth, source, 0).x;
  float d1 = texelFetch(source_depth, source + ivec2(1, 0), 0).x;
  float d2 = texelFetch(source_depth, source + ivec2(0, 1), 0).x;
  float d3 = texelFetch(source_depth, source + ivec2(1, 1), 0).x;
  gl_FragDepth = constants.farthest_is_max != 0u ? max(max(d0, d1), max(d2, d3))
                                                 : min(min(d0, d1), min(d2, d3));
}
