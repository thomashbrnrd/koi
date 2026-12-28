// The one copy of the FP / SIMD out-of-line paths (simd_fp_slow.h) that the game's generated code and the rest of the
// runtime call: they are compiled with SIMD_OUTLINE (cmake) and see only the declarations (simd.h, SO). This file alone
// includes the bodies, so a change to them rebuilds it and nothing else.
#undef SIMD_OUTLINE
#define SIMD_SLOW_DEFINE
#include "simd.h"
