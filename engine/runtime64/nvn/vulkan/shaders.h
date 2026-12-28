// Shaders for the Vulkan backend (shaders.c): modules, descriptor layouts, built-in shaders. The programs themselves
// come from shaders.pak (../shaders.h).
//
// Bindings (tools/ryuxlate): set 0 = Ryujinx's support buffer (binding 0, every stage) + the vertex or compute stage's
// resources, set 1 = the fragment stage's. Binding numbers are unique within a program.
#pragma once
#include <stddef.h>

#include "vk.h"
#include "../shaders.h"

typedef struct { uint32_t set, binding, count; VkDescriptorType type; VkShaderStageFlags stages; } VkBindingInfo;

void vk_shaders_init(void);
VkShaderModule vk_module(const uint32_t *spv, size_t nwords);
VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set);
// The descriptor bindings of a program's stage (set: 0 vertex / compute, 1 fragment); the support buffer is added
// by the caller.
int nx_stage_bindings(const NxStage *s, uint32_t set, VkShaderStageFlags stages, VkBindingInfo *out, int max);
