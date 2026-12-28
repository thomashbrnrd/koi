// NVIDIA DLSS through NGX, on Vulkan (ngx_vk.cpp): what nvnCommandBufferEvaluateDlss asks for, done by the real network
// when this is an RTX GPU and the SDK was there at build time (build/sdk/DLSS). Otherwise ngx_evaluate says no and
// exec.c's dlss_resolve falls back to its temporal resolve + FSR 1.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { VkImage image; VkImageView view; VkFormat format; uint32_t w, h; VkImageAspectFlags aspect; } NgxImage;
typedef struct {
    NgxImage color, output, mv, depth;
    uint32_t in_x, in_y, in_w, in_h;  // the part of `color` this frame rendered
    float jitter[2], mv_scale[2];     // (input pixels)
    bool reset;
} NgxEval;
// The extensions NGX needs, before the instance and device are made (n = 0: no SDK, or NX_DLSS=0).
void ngx_required_extensions(uint32_t *n_inst, const char ***inst, uint32_t *n_dev, const char ***dev);
// Record the upscale into cb (outside a render pass). false: not available, nothing recorded.
bool ngx_evaluate(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cb, const NgxEval *e);
#ifdef __cplusplus
}
#endif
