// I3DL2 reverb apply on the host, over the SDK's I3dl2ReverbState (see i3dl2_sdk.c).
#pragma once
#include <stdint.h>

// state: the 0x380-byte state nn::audio::InitializeI3dl2ReverbEffect / UpdateI3dl2ReverbEffectParameter keep
// (its delay lines point into the effect's work buffer); channels: the parameter's channel count (+0x0e)
void nx_i3dl2_sdk_apply(void *state, uint16_t channels, int enabled, const int32_t *const *in, int32_t *const *out,
                        uint32_t n);
