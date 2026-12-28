// nxnative: stands in for eden's src/common/settings.h. The translator reads a few emulator settings; nxnative's are
// fixed, so a translation depends on the code and the job alone (the pak made ahead of time and the runtime's fallback
// translate the same):
//   - loop safety checks on (a loop that never ends would hang the GPU; eden's default),
//   - eden's resolution scaling off: nxnative scales by its own per-texture render scales (the support buffer,
//     backend/spirv nxnative: changes),
//   - no bloom hack, no debug verification.
#pragma once

#include "common/common_types.h"

namespace Settings {
struct NxFlag {
    bool value;
    bool GetValue() const { return value; }
};
struct ResolutionScalingInfo {
    bool active{false};
    u32 up_scale{1};
    u32 down_shift{0};
    f32 up_factor{1.0f};
    f32 down_factor{1.0f};
};
struct Values {
    bool disable_shader_loop_safety_checks{false};
    NxFlag fix_bloom_effects{false};
    ResolutionScalingInfo resolution_info{};
    bool renderer_debug{false};
};
inline const Values values{};
} // namespace Settings
