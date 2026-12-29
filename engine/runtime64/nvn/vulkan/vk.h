// Vulkan backend for the NVN layer (Windows, Linux; macOS through MoltenVK, a portability driver: device.c).
// Files: device.c (instance, window, swapchain, present, screenshots, ImGui hooks), textures.c (images, uploads,
// views), exec.c (command execution: passes, draws, clears, copies, compute), shaders.c (offline-translated programs
// from shaders.pak, built-in shaders, descriptor layouts). Mirrors the Metal backend's behaviour; differences are noted where they happen.
//
// Synchronisation model: every image lives in VK_IMAGE_LAYOUT_GENERAL, and a full memory barrier separates
// render passes, copies and dispatches (Metal tracks these hazards itself). Submissions are numbered; a timeline
// semaphore signals each number, which is what NVN fences (renderer_fence_seq / renderer_wait_seq) wait for.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __APPLE__
#define VK_ENABLE_BETA_EXTENSIONS  // (VK_KHR_portability_subset: MoltenVK)
#endif
#include <vulkan/vulkan.h>
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>  // (Debian / Ubuntu libvulkan-memory-allocator-dev)
#endif

#include "../nvn.h"

#include "../shaders.h"  // (stages, texture view types, programs from shaders.pak)
#include "../las_compat.h"

void vk_device_fault_report(void);
void vk_dl_mark(VkCommandBuffer cb, const char *fmt, ...);  // (exec.c: a noted operation + its checkpoint, NX_VK_DEVLOST_TRACE)
#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { if (r_ == VK_ERROR_DEVICE_LOST) vk_device_fault_report(); \
    FATAL("%s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); } } while (0)

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VmaAllocator vma;
    VkPhysicalDeviceProperties props;
    VkPipelineCache pcache;  // (vk_pcache(): made on a thread of its own at start)
    VkSemaphore timeline;      // value = last completed submission number
    VkCommandPool pool;        // render thread only
    bool custom_border, divisor, host_import;
    bool bda;                  // bufferDeviceAddress
    bool pass_barrier;         // dynamicRenderingLocalRead: a barrier within a pass (exec.c pass_barrier)
    bool cache_control;        // pipelineCreationCacheControl: a pipeline creation that fails rather than compiles
    bool depth_clamp;          // depthClamp: SetDepthClamp can be honoured (else it is a red line)
    bool cube_array;           // imageCubeArray: cubes read through cube-array samplers (else a red line)
    bool geometry;             // geometryShader: draws with a geometry stage (else skipped)
    bool occl_precise;         // occlusionQueryPrecise: SAMPLES_PASSED counters count exactly (exec.c occlusion)
    // VK_EXT_conditional_rendering (NULL: none - SetRenderEnableConditional draws anyway, a red line)
    PFN_vkCmdBeginConditionalRenderingEXT begin_cond;
    PFN_vkCmdEndConditionalRenderingEXT end_cond;
    bool view2d3d;  // VK_EXT_image_2d_view_of_3d
    PFN_vkCmdDrawMeshTasksEXT draw_mesh;  // (VK_EXT_mesh_shader; NULL: task and mesh programs draw nothing)
    // VK_NV_device_diagnostic_checkpoints (NULL: none): exec.c dl_cp marks the traced operations, vk_devlost_dump reads them back
    PFN_vkCmdSetCheckpointNV set_checkpoint;
    PFN_vkGetQueueCheckpointDataNV get_checkpoints;
    VkShaderStageFlags subgroup32;  // stages whose subgroup size can be pinned to 32 (the translation assumes 32)
    // window
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat sc_format;
    VkExtent2D sc_extent;
    uint32_t sc_count;
    VkImage sc_images[8];
    VkImageView sc_views[8];
} VkG;
extern VkG g_vk;

// ---- submissions (exec.c)
// Work is recorded into the current command buffer; uploads go into a separate one that runs first.
VkCommandBuffer vk_cmd(void);         // current command buffer (outside any rendering unless exec.c began one)
VkCommandBuffer vk_upload_cmd(void);  // upload command buffer of the pending submission
uint64_t vk_pending_seq(void);        // number the pending submission will get
uint64_t vk_completed_seq(void);
void vk_wait_seq(uint64_t seq);
void vk_full_barrier(VkCommandBuffer cb);
void vk_end_pass(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra);  // submit + one more cb (present)

// Transient GPU-visible memory that lives until the submission it was allocated for completes.
typedef struct { VkBuffer buf; uint64_t off; void *ptr; } VkSpan;
VkSpan vk_transient(uint64_t size, uint64_t align);
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align);
VkSpan vk_readback(uint64_t size);  // host-cached GPU -> CPU staging (read right after the copy completes)
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout);

// ---- textures (textures.c)
typedef struct TexBackend {
    VkImage image;
    VmaAllocation mem;
    VkFormat format;
    VkImageViewType base_type;
    uint32_t width, height, depth, layers, levels, samples;
    VkImageAspectFlags aspect;
    bool unbacked;  // a sparse image without memory (create_image)
    uint32_t sparse_id;  // (sparse.c: 1 + its index)
    uint32_t sparse_shift;  // levels dropped from the top (ASTC decodes to 16 times its size: this image is level 1 up)
    bool gpu_owned, uploaded, dynamic;
    uint64_t data_hash, sample_hash, checked_frame, full_frame;
    uint32_t wgen;  // page write tracking generation at the last upload check (textures.c)
    bool ahead;     // uploaded before its first draw (upload_ahead), which checks that its memory hasn't changed since
    bool recheck;   // (a frame replay: made from the captured state) the next upload check hashes it whole
    bool scalable, presented;
    uint64_t touched_frame, frame_cleared;
    uint64_t rt_last, rt_prev;  // present counts + 1 of the last two frames it was a render target (exec.c draw_must_wait)
    uint64_t wseq;  // (a texture with shared_storage) when the GPU last wrote it, in exec.c storage_written's sequence
    uint64_t used_frame;  // present count at its last use (vk_tex): backend_textures_trim releases idle shared-storage images
    uint32_t level_gen;
    float sx, sy;
    void *pending_rgba;  // host-produced pixels (video) waiting to be uploaded on the render thread
    uint32_t pending_w, pending_h, pending_stride;
    uint8_t astc_bw, astc_bh;  // ASTC without GPU support: decoded to RGBA8 on upload (runtime/nvn/astc.c)
    bool astc_srgb;
    bool astc_bc;  // the decoded texels are stored as BC3 (astc.c): a quarter of RGBA8
    int tp;              // runtime/nvn/texpatch.c: 0 not checked yet, -1 none, else known UI texture + 1
    uint32_t tp_gen;     // texpatch_generation() it was last uploaded with
    int reg;  // slot in textures.c's live list + 1 (a reboot destroys them all)
    uint64_t replaced;    // texture pack (textures.c): data hash of the guest contents a pack image replaces, 0 none
    float rep_sx, rep_sy;  // the pack image's size over the guest's (texelFetch / textureSize scale like a render target)
    bool rep_raw;          // a one / two channel pack image (BC4 / BC5): the texture's own channels, viewed with its swizzle
    uint8_t rep_sel[4];    // the channel selectors the pack image has baked in (pack's selectors.txt); 0000: the texture's own
    uint64_t pack_wait;    // the data hash whose pack image the loader threads are reading (textures.c), 0 none
    uint64_t pack_l0;  // (texpack_key, NX_TEXPACK_LEVEL0: the hash of level 0)
    bool pack_never;       // written by buffer -> texture copies: the guest's image for good (no pack image)
    bool storage;          // created with STORAGE usage (an NVN image: vk_storage_view)
    uint32_t usage;        // its VkImageUsageFlags (a view in a format that can't be stored to leaves STORAGE out)
    struct TexBackend *ctwin;  // (a depth image) the colour image passes draw into it through (vk_color_twin), NULL none yet
} TexBackend;

TexBackend *vk_tex(NvnTexture *t, bool for_render);  // backend image (uploads CPU contents unless for_render)
VkFormat vk_format(uint32_t nvn_format);
bool vk_format_alpha_one(uint32_t nvn_format);
// View of t (optionally through an NVN texture view) for rendering or sampling.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype);
VkImageView vk_view_layered(NvnTexture *t, const NvnTextureView *v, bool has_view, uint32_t *n);  // (a target's layers)
// level + 1 a sampled view leaves out (0: none): a draw that samples its own target at another level - mipmaps drawn
// from the level above - reads the image itself, through a view that doesn't contain the level being written
extern uint32_t g_vk_view_skip_level;
VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect);
VkImageView vk_dummy_view(int textype);
VkImageView vk_dummy_depth_view(int textype);  // a shadow sampler's stand-in: a 1x1 depth image holding 1.0 (a colour view
                                               // sampled with depth comparison is undefined: it lost the device on NVIDIA)
// a texture bound as an image (stored to / loaded from): one level, identity swizzle, a storage format; NULL if it
// wasn't created for that (its NVN flags lacked IMAGE) or there is none
VkImageView vk_storage_view(NvnTexture *t, const NvnTextureView *v, bool has_view, int want_textype, bool formatless, bool written);
// a depth image's colour twin - the same size and texel bytes (D16 as R16_UNORM, D32F as R32_SFLOAT) - for a pass that
// draws into the depth texture as a colour target; NULL if its format has none (exec.c copies between the two)
TexBackend *vk_color_twin(TexBackend *b);
VkSampler vk_sampler(NvnSamplerDesc *d);
VkSampler vk_default_sampler(bool linear);
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect);
// Destruction once every submission that may use the object has completed.
void vk_defer_image(VkImage img, VmaAllocation mem);
void vk_defer_view(VkImageView v);
void vk_defer_buffer_view(VkBufferView v);
void vk_views_forget(TexBackend *b);  // drop (deferred) the cached views of an image being replaced
uint64_t vk_frame_counter(void);

// ---- shaders / pipelines (shaders.c)
VkShaderModule vk_builtin_shader(const char *name);  // internal shaders (clear, copy, present)

// ---- device / window (device.c)
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);

VkPipelineCache vk_pcache(void);  // the pipeline cache, once loaded (device.c: waits for it at start)
VkFormat vk_depth24_stencil8(void);  // (textures.c)
