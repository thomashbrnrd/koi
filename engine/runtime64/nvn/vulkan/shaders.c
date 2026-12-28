// Shaders for the Vulkan backend: modules, descriptor layouts and built-in shaders (the programs: ../shaders.c).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "shaders.h"
#include "builtin_spv.inc"  // (tools/builtin_spv.py: runtime64/nvn/vulkan/builtin/*.glsl compiled at build time)

void vk_shaders_init(void) { nx_shaders_init(); }

// ================================================================== modules, layouts
VkShaderModule vk_module(const uint32_t *spv, size_t nwords) {
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nwords * 4, .pCode = spv};
    VkShaderModule m;
    return vkCreateShaderModule(g_vk.dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set) {
    VkDescriptorSetLayoutBinding lb[128];
    uint32_t k = 0;
    for (int i = 0; i < n && k < 128; i++)
        if (b[i].set == set) lb[k++] = (VkDescriptorSetLayoutBinding){b[i].binding, b[i].type, b[i].count, b[i].stages, NULL};
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = k, .pBindings = lb};
    VkDescriptorSetLayout l;
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static VkDescriptorType tex_descriptor(const NxTexture *t) {
    bool buffer = (t->type & 0xFF) == RYU_TEX_BUFFER;
    if (t->is_image) return buffer ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (buffer) return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    if ((t->type & 0xFF) == 0) return VK_DESCRIPTOR_TYPE_SAMPLER;  // (SamplerType.None: a separate sampler)
    return t->separate ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

int nx_stage_bindings(const NxStage *s, uint32_t set, VkShaderStageFlags stages, VkBindingInfo *out, int max) {
    int n = 0;
    for (int i = 0; i < s->ncbuf && n < max; i++)
        out[n++] = (VkBindingInfo){set, s->cbuf[i].binding, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, stages};
    for (int i = 0; i < s->nsbuf && n < max; i++)
        out[n++] = (VkBindingInfo){set, s->sbuf[i].binding, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, stages};
    for (int i = 0; i < s->ntex && n < max; i++)
        out[n++] = (VkBindingInfo){set, s->tex[i].binding, s->tex[i].array, tex_descriptor(&s->tex[i]), stages};
    return n;
}

// ================================================================== built-in shaders
VkShaderModule vk_builtin_shader(const char *name) {
    static struct { const char *name; VkShaderModule m; } cache[64];
    static int n;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n; i++)
        if (!strcmp(cache[i].name, name)) { VkShaderModule m = cache[i].m; pthread_mutex_unlock(&lock); return m; }
    VkShaderModule m = VK_NULL_HANDLE;
    const char *known = NULL;  // (the table's name: the caller's may be a buffer)
    for (size_t i = 0; i < sizeof builtin_spv / sizeof builtin_spv[0] && !m; i++)
        if (!strcmp(builtin_spv[i].name, name)) { m = vk_module(builtin_spv[i].spv, builtin_spv[i].nwords); known = builtin_spv[i].name; }
    if (!m) FATAL("no built-in shader %s\n", name);
    if (n < 64) { cache[n].name = known; cache[n++].m = m; }
    pthread_mutex_unlock(&lock);
    return m;
}
