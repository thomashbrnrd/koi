// SMAA 1x (Jimenez et al., MIT: third_party/smaa/LICENSE.txt) for the Video tab's "Anti-aliasing": its two
// precomputed lookup textures, for the Vulkan passes (exec.c; the shader is compiled at build time from
// runtime64/nvn/vulkan/builtin/smaa.frag.glsl + third_party/smaa/SMAA.hlsl).
#include "AreaTex.h"    // 160 x 560, R8G8
#include "SearchTex.h"  // 64 x 16, R8

const unsigned char *smaa_area_tex(void) { return areaTexBytes; }      // AREATEX_WIDTH x AREATEX_HEIGHT, 2 bytes each
const unsigned char *smaa_search_tex(void) { return searchTexBytes; }  // SEARCHTEX_WIDTH x SEARCHTEX_HEIGHT, 1 byte
