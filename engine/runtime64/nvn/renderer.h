// What the NVN layer and the input code ask of the graphics backend (nvn/vulkan, nvn/metal).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "nvn.h"

bool renderer_is_gpu_owned(NvnTexture *t);
void renderer_flush(void);  // finish all recorded GPU work
bool renderer_origin_lower_left(void);
const char *renderer_stats(void);
bool renderer_format_is_depth(uint32_t f);
bool renderer_format_has_stencil(uint32_t f);
void renderer_mark_gpu_owned(NvnTexture *t);
void renderer_get_scale(float *sx, float *sy);  // render-target scale (output_scale.c sets it)
void renderer_set_scale(float sx, float sy);
