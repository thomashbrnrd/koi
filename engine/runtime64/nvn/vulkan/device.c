// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include "../../front/sdl/front_sdl.h"  // (input_handle_event, the menu hooks: the desktop front end)
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../las_compat.h"


#include "vk.h"
#include "ngx_vk.h"
extern const char g_game_title[];  // (nxnative: the window title, from the generated modules.c)
#include "../capture.h"
#include "../fps_overlay.h"
#include "../output_scale.h"
#include "../renderer.h"

VkG g_vk;
static SDL_Window *window;
// hosted by nxhub (runtime64/host64.c, hub/nxhost.h): frames go into nxhub's shared textures, not a swapchain
#include "../../../hub/nxhost.h"
#ifdef _WIN32
#define HOST_QUEUE_FAMILY VK_QUEUE_FAMILY_EXTERNAL  // (nxhub's D3D11 device)
#else
#define HOST_QUEUE_FAMILY VK_QUEUE_FAMILY_FOREIGN_EXT  // (dmabufs: nxhub's EGL / GL)
#endif
extern NxHost *g_nxhost;
bool host_device_matches(VkPhysicalDevice pd);
void host_create_images(VkImage *images, VkImageView *views);
bool host_resize(VkImage *images, VkImageView *views, VkExtent2D *extent);  // (host64.c: nxhub's window changed size)
int host_acquire_slot(void);
void host_frame_submitted(int slot, uint64_t seq);
void host_start(void);
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    static int n;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && n++ < 500) LOG("[vk] %s\n", d->pMessage);
    return VK_FALSE;
}

// NX_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers; vcpkg's: also
// VK_ADD_LAYER_PATH=%VCPKG_ROOT%\installed\x64-windows\bin, where VkLayer_khronos_validation.json is)
static void create_instance(void) {
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = g_fc_replay ? NULL : SDL_Vulkan_GetInstanceExtensions(&n_sdl);  // (a frame replay: no window)
    const char *ext[32];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 13; i++) ext[n_ext++] = sdl_ext[i];
    // a portability driver (MoltenVK: Vulkan on Metal) is only listed when the instance asks for those
    VkInstanceCreateFlags flags = 0;
    uint32_t n_inst = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n_inst, NULL);
    VkExtensionProperties *ie = calloc(n_inst ? n_inst : 1, sizeof *ie);
    vkEnumerateInstanceExtensionProperties(NULL, &n_inst, ie);
    for (uint32_t i = 0; i < n_inst; i++)
        if (!strcmp(ie[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            ext[n_ext++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
            flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
    bool validate = getenv("NX_VK_VALIDATION") != NULL;
    {   // what real DLSS needs (ngx_vk.cpp), those this driver has
        uint32_t ni, nd;
        const char **ie_ngx = NULL, **de_ngx = NULL;
        ngx_required_extensions(&ni, &ie_ngx, &nd, &de_ngx);
        for (uint32_t i = 0; i < ni && n_ext < 28; i++) {
            bool have = false, dup = false;
            for (uint32_t k = 0; k < n_inst; k++) have |= !strcmp(ie[k].extensionName, ie_ngx[i]);
            for (uint32_t k = 0; k < n_ext; k++) dup |= !strcmp(ext[k], ie_ngx[i]);
            if (have && !dup) ext[n_ext++] = ie_ngx[i];
        }
    }
    free(ie);
    if (validate) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "nxnative",
                             .pEngineName = "nxnative", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .flags = flags, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    VkResult r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        ci.enabledExtensionCount--;
        validate = false;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS) FATAL("vkCreateInstance: %d (is a Vulkan 1.3 driver installed?)\n", r);
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
    }
}

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Discrete GPU first (NX_GPU=<index> picks one), needs Vulkan 1.3 and a queue that can present.
static void pick_device(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    if (!n) FATAL("no Vulkan device\n");
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
    int want = getenv("NX_GPU") ? atoi(getenv("NX_GPU")) : -1, best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if ((int)i == want) score = 100;
        if (g_nxhost) score = host_device_matches(pd[i]) ? 200 : -1;  // (nxhub's adapter, or no sharing)
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) FATAL("no Vulkan 1.3 device%s\n", g_nxhost ? " on nxhub's GPU" : "");
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = !g_vk.surface;  // (no window: any graphics queue)
        if (g_vk.surface) vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) { g_vk.qfam = i; break; }
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) FATAL("no graphics+present queue\n");
    LOG("[vk] using %s\n", g_vk.props.deviceName);
}

static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log.
void vk_device_fault_report(void) {
    static int once;
    if (once++ || !g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    if (get(g_vk.dev, &c, &info) != VK_SUCCESS && 0) return;
    LOG("[vk] device fault: %s\n", info.description);
    static const char *const kind[] = {"none", "read invalid", "write invalid", "execute invalid", "ip unknown", "ip invalid", "ip valid"};
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address %s %#llx (precision %#llx)\n", addr[i].addressType < 7 ? kind[addr[i].addressType] : "?",
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

// The pipeline cache (cache/vk_pipelines.bin, written by vk_pipeline_cache_save): read and handed to the driver on a
// thread of its own - Smash's is 180 MB, 112 ms to read and 110 ms in vkCreatePipelineCache, all of it in the window
// setup the game waited for. The read starts with the window (pcache_start in ui_window_init), the cache is made once
// the device is; the first pipeline waits for it in vk_pcache (the game's first pipelines come seconds later).
static OsMutex pc_mx = OS_MUTEX_INIT;
static OsCond pc_cv = OS_COND_INIT;
static bool pc_dev_ready, pc_started;
static _Atomic bool pc_ready;

static void *pcache_read(const char *path, size_t *sz) {
    *sz = 0;
    void *data = NULL;
    FILE *fp = fopen(path, "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        *sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(*sz);
        if (!data || fread(data, 1, *sz, fp) != *sz) *sz = 0;
        fclose(fp);
    }
    return data;
}

static void pcache_thread(void *arg) {
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();
    size_t sz = 0, more_sz = 0;
    void *data = pcache_read("cache/vk_pipelines.bin", &sz);
    // (the other working folder's cache, left here by build.sync_playdir: merged in, gone with the next save)
    void *more = pcache_read("cache/vk_pipelines.more.bin", &more_sz);
    uint64_t t1 = SDL_GetTicksNS();
    os_mutex_lock(&pc_mx);
    while (!pc_dev_ready) os_cond_wait(&pc_cv, &pc_mx, -1);
    os_mutex_unlock(&pc_mx);
    uint64_t t2 = SDL_GetTicksNS();
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
    }
    free(data);
    if (more_sz) {
        VkPipelineCacheCreateInfo mc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = more_sz, .pInitialData = more};
        VkPipelineCache other;
        if (vkCreatePipelineCache(g_vk.dev, &mc, NULL, &other) == VK_SUCCESS) {
            VkResult r = vkMergePipelineCaches(g_vk.dev, g_vk.pcache, 1, &other);
            vkDestroyPipelineCache(g_vk.dev, other, NULL);
            LOG("[boot] (beside the window) pipeline cache: merged %.1f MB from the other working folder: %d\n", more_sz / 1048576.0, r);
        }
    }
    free(more);
    LOG("[boot] (beside the window) pipeline cache: %.1f MB, read %.0f ms, vkCreatePipelineCache %.0f ms\n",
        sz / 1048576.0, (t1 - t0) / 1e6, (SDL_GetTicksNS() - t2) / 1e6);
    os_mutex_lock(&pc_mx);
    atomic_store(&pc_ready, true);
    os_cond_broadcast(&pc_cv);
    os_mutex_unlock(&pc_mx);
}

static void pcache_start(void) {
    os_mutex_lock(&pc_mx);
    bool go = !pc_started;
    pc_started = true;
    os_mutex_unlock(&pc_mx);
    if (go) os_thread_create(pcache_thread, NULL, 1 << 20);
}

VkPipelineCache vk_pcache(void) {
    if (!atomic_load(&pc_ready)) {
        uint64_t t0 = SDL_GetTicksNS();
        os_mutex_lock(&pc_mx);
        while (!atomic_load(&pc_ready)) os_cond_wait(&pc_cv, &pc_mx, -1);
        os_mutex_unlock(&pc_mx);
        static int n;
        if (n++ < 3) LOG("[vk] waited %.0f ms for the pipeline cache\n", (SDL_GetTicksNS() - t0) / 1e6);
    }
    return g_vk.pcache;
}

static void create_device(void) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    const char *ext[48];
    uint32_t n_ext = 0;
    if (!g_fc_replay) ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;  // (a frame replay: no window)
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR flr = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR};
    if (has_ext(ep, ne, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME) && !getenv("NX_VK_NO_PASS_BARRIER")) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &flr};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        g_vk.pass_barrier = flr.dynamicRenderingLocalRead;
        if (g_vk.pass_barrier) ext[n_ext++] = VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME;
    }
    bool cond = has_ext(ep, ne, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME);  // (SetRenderEnableConditional: exec.c)
    if (cond) ext[n_ext++] = VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME;
    bool meshx = has_ext(ep, ne, VK_EXT_MESH_SHADER_EXTENSION_NAME);  // (Switch 2 task and mesh programs: exec.c draw_mesh)
    if (meshx) ext[n_ext++] = VK_EXT_MESH_SHADER_EXTENSION_NAME;
    // (textures.c: a slice of a 3D texture read as 2D. Off: with it Mario Kart World lost the device in Crown City, twice at the same spot)
    g_vk.view2d3d = getenv("NX_VK_2D_OF_3D") && has_ext(ep, ne, VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME);
    if (g_vk.view2d3d) ext[n_ext++] = VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME;
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    g_fault_ext = fault;
    // NVIDIA's answer to "which command was the GPU running": after a device loss, the last checkpoint each stage reached
    bool checkpoints = has_ext(ep, ne, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);  // (exec.c dl_cp, NX_VK_DEVLOST_TRACE)
    if (checkpoints) ext[n_ext++] = VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME;
    extern const char *const g_host_device_exts[];  // (host64.c: nxhub's textures, or dmabufs for it)
    for (int i = 0; g_nxhost && g_host_device_exts[i]; i++)  // (those the driver has: host64.c copes without some)
        if (has_ext(ep, ne, g_host_device_exts[i])) ext[n_ext++] = g_host_device_exts[i];
    // NVN's -1..1 clip depth: the translated shaders leave it to the viewport (tools/ryuxlate QueryHostSupportsDepthClipControl)
    if (!has_ext(ep, ne, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME))
        FATAL("this GPU / driver lacks VK_EXT_depth_clip_control, which the offline-translated shaders need (update the driver)\n");
    ext[n_ext++] = VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME;
#ifdef VK_KHR_portability_subset
    // a portability driver (MoltenVK) lists what it can't do; the extension must be enabled, with what it can
    bool portability = has_ext(ep, ne, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
    if (portability) ext[n_ext++] = VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME;
#endif

    // features the backend relies on (all present on current desktop drivers)
    {   // what real DLSS needs (ngx_vk.cpp), those this GPU has (buffer device address: core, enabled below)
        uint32_t ni, nd;
        const char **ie_ngx = NULL, **de_ngx = NULL;
        ngx_required_extensions(&ni, &ie_ngx, &nd, &de_ngx);
        for (uint32_t i = 0; i < nd && n_ext < 46; i++) {
            bool dup = strstr(de_ngx[i], "buffer_device_address") != NULL;
            for (uint32_t k = 0; k < n_ext; k++) dup |= !strcmp(ext[k], de_ngx[i]);
            if (!dup && has_ext(ep, ne, de_ngx[i])) ext[n_ext++] = de_ngx[i];
        }
    }
    free(ep);
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT,
                                                       .depthClipControl = VK_TRUE,
                                                       .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL};
    VkPhysicalDeviceVulkan13Features have13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features have12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &have13};
    VkPhysicalDeviceFeatures2 have2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &have12};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have2);
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE,
                                            .shaderDemoteToHelperInvocation = VK_TRUE, .shaderTerminateInvocation = VK_TRUE,
                                            .maintenance4 = VK_TRUE, .subgroupSizeControl = have13.subgroupSizeControl,
                                            .pipelineCreationCacheControl = have13.pipelineCreationCacheControl,
                                            .pNext = &dcc};
    g_vk.cache_control = have13.pipelineCreationCacheControl;  // (exec.c: pipelines from the cache built at once)
    VkPhysicalDeviceConditionalRenderingFeaturesEXT crf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT,
                                                           .conditionalRendering = VK_TRUE, .pNext = f13.pNext};
    if (cond) f13.pNext = &crf;
    VkPhysicalDeviceMeshShaderFeaturesEXT msf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT, .taskShader = VK_TRUE,
                                                 .meshShader = VK_TRUE, .pNext = f13.pNext};
    if (meshx) f13.pNext = &msf;
    VkPhysicalDeviceImage2DViewOf3DFeaturesEXT v23 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT, .image2DViewOf3D = VK_TRUE,
                                                      .sampler2DViewOf3D = VK_TRUE, .pNext = f13.pNext};
    if (g_vk.view2d3d) f13.pNext = &v23;
    g_vk.bda = have12.bufferDeviceAddress;
    // The translated shaders assume subgroups of 32 (warp votes / shuffles): pinned where the device can
    VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    VkPhysicalDeviceSubgroupProperties psg = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, .pNext = &p13};
    VkPhysicalDeviceProperties2 pp2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &psg};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &pp2);
    if (have13.subgroupSizeControl && p13.minSubgroupSize <= 32 && p13.maxSubgroupSize >= 32 && psg.subgroupSize != 32)
        g_vk.subgroup32 = p13.requiredSubgroupSizeStages;
    if (psg.subgroupSize != 32 && !g_vk.subgroup32)
        LOG("[vk] warning: subgroups of %u, not pinnable to 32: shaders using warp votes / shuffles may misbehave\n", psg.subgroupSize);
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .timelineSemaphore = VK_TRUE, .shaderInt8 = VK_TRUE, .samplerMirrorClampToEdge = VK_TRUE,
                                            .uniformAndStorageBuffer8BitAccess = VK_TRUE, .storageBuffer8BitAccess = VK_TRUE,
                                            .scalarBlockLayout = VK_TRUE, .bufferDeviceAddress = g_vk.bda,
                                            .shaderOutputLayer = have12.shaderOutputLayer, .shaderOutputViewportIndex = have12.shaderOutputViewportIndex,
                                            .shaderSampledImageArrayNonUniformIndexing = have12.shaderSampledImageArrayNonUniformIndexing,
                                            .shaderStorageImageArrayNonUniformIndexing = have12.shaderStorageImageArrayNonUniformIndexing,
                                            .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .storageBuffer16BitAccess = VK_TRUE, .shaderDrawParameters = VK_TRUE, .pNext = &f12};
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE,
                                           .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&ff : (void *)&f11};
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    b->sparseBinding = h->sparseBinding;  // (Mario Kart World's virtual textures: textures.c)
    b->sparseResidencyImage2D = h->sparseResidencyImage2D;
    b->sparseResidencyAliased = h->sparseResidencyAliased;
    b->textureCompressionBC = h->textureCompressionBC;
    b->shaderInt64 = h->shaderInt64;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    g_vk.depth_clamp = h->depthClamp;
    b->occlusionQueryPrecise = h->occlusionQueryPrecise;
    g_vk.occl_precise = h->occlusionQueryPrecise;
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    g_vk.cube_array = h->imageCubeArray;
    b->geometryShader = h->geometryShader;  // (Unreal's colour grading LUT: one draw into a 3D target, a layer each)
    g_vk.geometry = h->geometryShader;
    b->sampleRateShading = h->sampleRateShading;
    b->shaderImageGatherExtended = h->shaderImageGatherExtended;  // (TLD4 with offsets: textureGatherOffset)
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    b->shaderClipDistance = h->shaderClipDistance;
    b->shaderCullDistance = h->shaderCullDistance;
    b->shaderFloat64 = h->shaderFloat64;      // (the translator declares Float64 for double-precision guest code)
    b->shaderInt16 = h->shaderInt16;
    b->shaderResourceMinLod = h->shaderResourceMinLod;
    b->shaderStorageImageExtendedFormats = h->shaderStorageImageExtendedFormats;
    b->shaderStorageImageReadWithoutFormat = h->shaderStorageImageReadWithoutFormat;  // (formatless image loads)
    b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
    if (g_vk.pass_barrier) flr.pNext = f.pNext, f.pNext = &flr;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
                                  .queueCount = 1, .pQueuePriorities = &prio};
#ifdef VK_KHR_portability_subset
    VkPhysicalDevicePortabilitySubsetFeaturesKHR port = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR};
    if (portability) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &port};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);  // (all it has: the backend may use any of them)
        port.pNext = f.pNext;
        f.pNext = &port;
        LOG("[vk] portability subset: point polygons %d, sampler mip lod bias %d, triangle fans %d, image view "
            "swizzle %d\n", port.pointPolygons, port.samplerMipLodBias, port.triangleFans, port.imageViewFormatSwizzle);
    }
#endif
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    if (cond) {
        g_vk.draw_mesh = NULL;
        g_vk.begin_cond = (PFN_vkCmdBeginConditionalRenderingEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdBeginConditionalRenderingEXT");
        g_vk.end_cond = (PFN_vkCmdEndConditionalRenderingEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdEndConditionalRenderingEXT");
        if (!g_vk.begin_cond || !g_vk.end_cond) g_vk.begin_cond = NULL, g_vk.end_cond = NULL;
    }
    if (checkpoints) {
        g_vk.set_checkpoint = (PFN_vkCmdSetCheckpointNV)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetCheckpointNV");
        g_vk.get_checkpoints = (PFN_vkGetQueueCheckpointDataNV)vkGetDeviceProcAddr(g_vk.dev, "vkGetQueueCheckpointDataNV");
        if (!g_vk.set_checkpoint || !g_vk.get_checkpoints) g_vk.set_checkpoint = NULL, g_vk.get_checkpoints = NULL;
    }
    if (meshx) g_vk.draw_mesh = (PFN_vkCmdDrawMeshTasksEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdDrawMeshTasksEXT");
    LOG("[vk] conditional rendering %s, precise occlusion queries %s\n", g_vk.begin_cond ? "on" : "off (draws always render)",
        g_vk.occl_precise ? "yes" : "no");

    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = VK_API_VERSION_1_3,
                                 .preferredLargeHeapBlockSize = 64ull << 20};  // (256 MB by default, mostly empty)
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    // the pipeline cache: made on its own thread from the file it read meanwhile (vk_pcache waits for it)
    pcache_start();
    os_mutex_lock(&pc_mx);
    pc_dev_ready = true;
    os_cond_broadcast(&pc_cv);
    os_mutex_unlock(&pc_mx);
}

// Saved while the game runs (exec.c renderer_stats: every 10 s while pipelines appear) on a thread of its own: BotW's
// cache is 62 MB, and a save is 50 ms of the driver copying it out plus 110-270 ms of writing the file - on the
// backend's present path that was a 170-185 ms frame every 10 s. One save at a time (save_mx, also the one at exit);
// a request while one runs is kept for after it (once).
static OsMutex save_mx = OS_MUTEX_INIT, req_mx = OS_MUTEX_INIT;
static OsCond req_cv = OS_COND_INIT;
static bool save_req, saver_started;

static void pipeline_cache_save_locked(void);

void vk_pipeline_cache_save(void) {
    os_mutex_lock(&save_mx);
    pipeline_cache_save_locked();
    os_mutex_unlock(&save_mx);
}

static void pipeline_cache_saver(void *arg) {
    (void)arg;
    os_thread_set_name("vk pipeline cache saver");
    for (;;) {
        os_mutex_lock(&req_mx);
        while (!save_req) os_cond_wait(&req_cv, &req_mx, -1);
        save_req = false;
        os_mutex_unlock(&req_mx);
        vk_pipeline_cache_save();
    }
}

void vk_pipeline_cache_save_async(void) {
    os_mutex_lock(&req_mx);
    if (!saver_started) {
        saver_started = true;
        os_thread_create(pipeline_cache_saver, NULL, 1 << 20);
    }
    save_req = true;
    os_cond_signal(&req_cv);
    os_mutex_unlock(&req_mx);
}

static void pipeline_cache_save_locked(void) {
    extern void vk_programs_save(void);
    vk_programs_save();  // (exec.c: the programs to make ahead next time)
    uint64_t t0 = SDL_GetTicksNS();
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, vk_pcache(), &sz, NULL) != VK_SUCCESS || !sz) return;
    // (tens of MB - BotW's is 65 - and saved every 10 s while pipelines appear: under memory pressure the malloc
    // fails, and data == NULL is the size query again, so the fwrite below got NULL: a CRT invalid parameter, the
    // process gone with 0xC0000409 and nothing in the log. Skipped then; the next save or the one at exit keeps it.)
    void *data = malloc(sz);
    if (!data) {
        LOG("[vk] pipeline cache: no memory for its %zu bytes, not saved this time\n", sz);
        return;
    }
    uint64_t t1 = SDL_GetTicksNS(), t2 = t1;
    if (vkGetPipelineCacheData(g_vk.dev, vk_pcache(), &sz, data) == VK_SUCCESS) {
        t2 = SDL_GetTicksNS();
        mkdir("cache", 0755);
        FILE *f = fopen("cache/vk_pipelines.bin.tmp", "wb");
        if (f) {
            bool ok = fwrite(data, 1, sz, f) == sz;
            fclose(f);
            if (ok) {
                remove("cache/vk_pipelines.bin");
                rename("cache/vk_pipelines.bin.tmp", "cache/vk_pipelines.bin");
                remove("cache/vk_pipelines.more.bin");
            }
        }
    }
    free(data);
    uint64_t t3 = SDL_GetTicksNS();
    LOG("[vk] pipeline cache saved: %.1f MB in %.1f ms (alloc + size %.1f, driver copy %.1f, file %.1f)\n", sz / 1048576.0,
        (t3 - t0) / 1e6, (t1 - t0) / 1e6, (t2 - t1) / 1e6, (t3 - t2) / 1e6);
}

// ================================================================== swapchain
static VkPresentModeKHR present_mode(void) {
    // MAILBOX by default: the game paces itself (vi.c's emulated 60 Hz vsync), and with FIFO every submission
    // queued behind the one waiting for a window image, so the game's fence waits followed the presentation engine:
    // a throttled / captured / busy compositor slowed the whole game (4-21 fps with the GPU mostly idle; mailbox:
    // 60). No tearing. NX_VK_PRESENT=fifo|immediate|mailbox to choose.
    // A hidden window (nx.py run): IMMEDIATE - mailbox presents to it blocked ~9 ms a frame (Fire Emblem Fortune's
    // Weave's battle map: 46 fps there, 60 with immediate and in the player's window), so the agent's fps were wrong.
    const char *e = getenv("NX_VK_PRESENT");
    if (!e && getenv("NX_HIDDEN")) e = "immediate";
    VkPresentModeKHR want = !e || !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) return want;
    return VK_PRESENT_MODE_FIFO_KHR;
}

static void create_swapchain(void) {
    if (g_nxhost) {  // nxhub's textures, once, at the size nxhub asked for
        if (g_vk.sc_count) return;
        g_vk.sc_format = VK_FORMAT_B8G8R8A8_UNORM;
        g_vk.sc_extent = (VkExtent2D){g_nxhost->width, g_nxhost->height};
        g_vk.sc_count = NXH_SLOTS;
        host_create_images(g_vk.sc_images, g_vk.sc_views);
        return;
    }
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps));
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimised
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    // scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(), .clipped = VK_TRUE,
        .oldSwapchain = old};
    VK_CHECK(vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &g_vk.swapchain));
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    if (old) vkDestroySwapchainKHR(g_vk.dev, old, NULL);
    g_vk.sc_format = sf.format;
    g_vk.sc_extent = ext;
    g_vk.sc_count = 8;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
    }
}

static void recreate_swapchain(void) {
    vkDeviceWaitIdle(g_vk.dev);
    create_swapchain();
}

// ================================================================== frames (start screen and game)
// Acquire semaphores rotate per frame in flight; a slot is reused once the submission that waited on it is done.
#define FRAMES 3
static VkSemaphore acquire_sem[FRAMES], done_sem[8];
static uint64_t slot_seq[FRAMES];
static int slot;

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

typedef struct { uint32_t image; VkSemaphore acquired; bool ok; } Frame;
static Frame cur_frame;

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
static void hosted_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, uint32_t src_q, uint32_t dst_q) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = src_q, .dstQueueFamilyIndex = dst_q};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

uint64_t g_vk_acquire_ns, g_vk_present_ns;  // (NX_VK_PROF's stats: the window image's acquire, with the slot's wait, and present)
bool vk_frame_begin(const float clear[4]) {
    cur_frame.ok = false;
    if (g_nxhost) {  // one of nxhub's textures, taken over from it (the external queue family)
        host_resize(g_vk.sc_images, g_vk.sc_views, &g_vk.sc_extent);
        cur_frame.image = (uint32_t)host_acquire_slot();
        cur_frame.acquired = VK_NULL_HANDLE;
        hosted_barrier(vk_cmd(), g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, HOST_QUEUE_FAMILY, g_vk.qfam);
        goto render;
    }
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!w || !h) return false;  // minimised
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height) recreate_swapchain();
    if (!g_vk.swapchain) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("NX_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    uint64_t t_acq = SDL_GetTicksNS();
    vk_wait_seq(slot_seq[slot]);
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    g_vk_acquire_ns += SDL_GetTicksNS() - t_acq;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("[vk] acquire failed: %d\n", r); return false; }
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    image_barrier(vk_cmd(), g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
render:;
    VkCommandBuffer cb = vk_cmd();
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    cur_frame.ok = true;
    return true;
}

// Passes of their own between vk_frame_begin and vk_frame_end (exec.c post passes): end the window image's
// rendering, and begin it again keeping what was drawn.
void vk_frame_suspend(void) {
    if (cur_frame.ok) vkCmdEndRendering(vk_cmd());
}
void vk_frame_resume(void) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

VkExtent2D vk_frame_extent(void) { return g_vk.sc_extent; }
void *vk_frame_cmd(void) { return (void *)vk_cmd(); }

static void save_window_image(VkCommandBuffer cb, VkSpan *out) {
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    *out = vk_readback((uint64_t)w * h * 4);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

// End rendering into the window image and present it. shot_path: also save the window image as PNG.
void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vk_dl_mark(cb, "present: end rendering (window image %u)", cur_frame.image);
    vkCmdEndRendering(cb);
    VkSpan shot = {0};
    if (shot_path) save_window_image(cb, &shot);
    uint32_t img = cur_frame.image;
    uint64_t seq = vk_pending_seq();
    if (g_nxhost) {  // back to nxhub (the external queue family); host64.c shows it once the GPU is done
        hosted_barrier(cb, g_vk.sc_images[img], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       g_vk.qfam, HOST_QUEUE_FAMILY);
        vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
        host_frame_submitted((int)img, seq);
    } else {
        image_barrier(cb, g_vk.sc_images[img], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        vk_dl_mark(cb, "present: window image %u to PRESENT_SRC, submit with the acquire/done semaphores", img);
        if (!done_sem[img]) done_sem[img] = binary_semaphore();
        vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE);
        VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                               .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
        uint64_t t_pr = SDL_GetTicksNS();
        VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
        g_vk_present_ns += SDL_GetTicksNS() - t_pr;
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) recreate_swapchain();
    }
    cur_frame.ok = false;
    if (shot_path) {
        vk_wait_seq(seq);
        uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
        uint8_t *px = shot.ptr;
        bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
        for (uint64_t i = 0; bgr && i < (uint64_t)w * h; i++) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
        vk_save_png(shot_path, px, w, h);
    }
}

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    if (!s || !SDL_SaveBMP(s, path)) LOG(  // (BMP: SDL 3.2 has no PNG writer)
        "[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]);
void renderer_submit(void);
void renderer_set_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

static uint64_t frames, total_frames, g_frame_counter;
uint64_t renderer_present_count(void) { return total_frames; }
uint64_t vk_frame_counter(void) { return g_frame_counter; }
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;

// F11's frame-rate overlay (../fps_overlay.h) over everything else in the window image: its rectangles blended in
// order (exec.c vk_overlay_draw: the panel's background lets the game show through).
static void draw_fps_overlay(VkCommandBuffer cb) {
    if (!fps_overlay_on()) return;
    static FpsRect r[FPS_MAX_RECTS];
    static int32_t xywh[FPS_MAX_RECTS][4];
    static float rgba[FPS_MAX_RECTS][4];
    int n = fps_overlay_rects(g_vk.sc_extent.width, g_vk.sc_extent.height, r, FPS_MAX_RECTS);
    for (int i = 0; i < n; i++) {
        xywh[i][0] = r[i].x, xywh[i][1] = r[i].y, xywh[i][2] = r[i].w, xywh[i][3] = r[i].h;
        fps_overlay_color(r[i].color, rgba[i]);
    }
    extern void vk_overlay_draw(VkCommandBuffer cb, const int32_t (*rects)[4], const float (*colors)[4], int n);
    vk_overlay_draw(cb, (const int32_t (*)[4])xywh, (const float (*)[4])rgba, n);
}

const float *vk_shot_crop(void) { return g_shot_crop; }

void backend_present(NvnTexture *t);
void backend_represent(void) {
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
}

void backend_present(NvnTexture *t) {
    extern void vk_texel_check_present(void);
    vk_texel_check_present();  // (NX_TEXEL_CHECK)
    if (g_fc_on) fc_end(t);  // (F10's frame capture: this is its frame, finished)
    static unsigned npresent;
    if (ENV("NX_LOG_PRESENT") && npresent++ % 300 == 0)
        LOG("[present] texture %p %ux%u fmt %#x\n", (void *)t, t ? t->width : 0, t ? t->height : 0, t ? t->format : 0);
    g_last_presented = t;
    TexBackend *b = vk_tex(t, true);
    b->presented = true;
    vk_end_pass();
    extern void vk_thumbs_encode(TexBackend *b, uint64_t frame);
    vk_thumbs_encode(b, total_frames + 1);  // (exec.c: the feedback thumbnail ring, F10's last ~10 s)
    static const float black[4] = {0, 0, 0, 1};
    uint64_t t0 = SDL_GetTicksNS();
    bool have = vk_frame_begin(black);
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    if (have) {
        double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
        extern void widescreen_frame_end(uint64_t frame);
        widescreen_frame_end(total_frames);
        extern void widescreen_set_factor(float f);
        extern bool widescreen_allowed(void);
        // render scale + placement in the window: runtime/nvn/output_scale.c (Video tab "Internal resolution");
        // no GPU timer here (-1): dynamic resolution goes by the frame time
        OutScale os;
        output_scale(dw, dh, widescreen_allowed(), SDL_GetTicksNS() / 1e9, -1, &os);
        double sx = os.sx, sy = os.sy, vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh, shape = os.shape;
        // interiors / dungeons: their 16:9 centre, or the part inside a room wider than one screen
        extern void widescreen_present_crop(uint64_t, double, float *, double *, double *, double *, double *);
        float crop[4];  // uv origin and size
        widescreen_present_crop(total_frames, shape, crop, &vx, &vy, &vw, &vh);
        if (t && g_present_window_crop[2] > 0 && g_present_window_crop[3] > 0 && t->width && t->height) {
            // the window's crop (nvn.h g_present_window_crop) around the widescreen one
            float wc[4] = {(float)g_present_window_crop[0] / t->width, (float)g_present_window_crop[1] / t->height,
                           (float)g_present_window_crop[2] / t->width, (float)g_present_window_crop[3] / t->height};
            if (wc[2] < 1.0f || wc[3] < 1.0f || wc[0] > 0 || wc[1] > 0) {
                crop[0] = wc[0] + crop[0] * wc[2], crop[1] = wc[1] + crop[1] * wc[3];
                crop[2] *= wc[2], crop[3] *= wc[3];
            }
        }
        widescreen_set_factor((float)shape);
        renderer_set_scale((float)sx, (float)sy);
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        memcpy(g_shot_crop, crop, sizeof crop);
        {   // where the game image is in the window (swapchain pixels): input64.c maps the mouse onto the touch screen
            extern float g_present_rect[4], g_present_crop[4];
            g_present_rect[0] = (float)vx; g_present_rect[1] = (float)vy; g_present_rect[2] = (float)vw; g_present_rect[3] = (float)vh;
            memcpy(g_present_crop, crop, sizeof crop);
            fps_overlay_res((uint32_t)(b->width * crop[2] + 0.5f), (uint32_t)(b->height * crop[3] + 0.5f), (uint32_t)(vw + 0.5),
                            (uint32_t)(vh + 0.5));  // (F11's RES / WIN lines)
        }
        vk_present_draw(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, pv);
        static long menu_at = -1;
        if (menu_at < 0) menu_at = getenv("NX_MENU_AT") ? atol(getenv("NX_MENU_AT")) : 0;
        if (menu_at && (long)total_frames + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
        vk_dl_mark(cb, "present: menu");
        menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
        vk_dl_mark(cb, "present: fps overlay");
        draw_fps_overlay(cb);
        static long win_shot = -1;
        if (win_shot < 0) win_shot = getenv("NX_WINDOW_SHOT") ? atol(getenv("NX_WINDOW_SHOT")) : 0;
        bool shot = win_shot && (long)total_frames + 1 == win_shot;
        vk_frame_end(shot ? "build/window.png" : NULL);
        if (shot && getenv("NX_EXIT_AFTER_SHOT")) { fflush(stderr); _exit(0); }
    } else {
        renderer_submit();
    }
    extern void feedback_hold(uint64_t frame);
    feedback_hold(total_frames);  // (after an F10: paused on the captured frame while the player marks it)
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    fps_overlay_frame();
    frames++;
    total_frames++;
    g_frame_counter++;
    extern void vk_pace_frame(void);
    vk_pace_frame();  // (exec.c: the game's 30 fps mode when frames don't fit 60)
    extern void input_frame(uint64_t frame);
    input_frame(total_frames);
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("NX_SLOW_FRAME_MS") ? atol(getenv("NX_SLOW_FRAME_MS")) : 0;
    static long slow_until = -1;  // NX_SLOW_FRAME_UNTIL=<frame>: the stall ends there (frame pacing recovery tests)
    if (slow_until < 0) slow_until = getenv("NX_SLOW_FRAME_UNTIL") ? atol(getenv("NX_SLOW_FRAME_UNTIL")) : 0;
    if (slow_ms > 0 && total_frames > 2600 && (!slow_until || (long)total_frames < slow_until)) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(total_frames);
    extern void warp_frame(uint64_t frame);
    warp_frame(total_frames);
    extern void reboot_test_frame(uint64_t frame);  // runtime/main.c (NX_REBOOT_AT)
    reboot_test_frame(total_frames);
    extern void save_editor_frame(uint64_t frame);
    save_editor_frame(total_frames);
    extern void vk_level_change_check(void);
    vk_level_change_check();
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("NX_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("NX_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)total_frames + 1; }
    // NX_DEBUG_FRAMES=<n> (with NX_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("NX_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    {   // NX_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern void vk_gpuprof_report(void);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
        const char *e = getenv("NX_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
    }
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    {   // F10: the player's problem snapshot (feedback.c, nx.py play)
        extern const char *feedback_shot_path(uint64_t frame);
        const char *fp = feedback_shot_path(total_frames);
        if (fp) renderer_save_texture_tex(b, fp);
        if (fp && !getenv("NX_NO_FRAME_CAPTURE")) {  // the next frame, captured whole: snap_<n>/frame/ (../capture.c)
            extern const char *feedback_frame_dir(void);
            fc_begin(feedback_frame_dir());
        }
    }
    {   // NX_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("NX_SHOT_AT"); if (next) mkdir("build/frames", 0755); }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("NX_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[256];
                snprintf(path, sizeof path, "build/frames/frame_%05llu.png", (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
            if (*next == ',') next++;
        }
    }
    {   // (debug) NX_RESIZE_AT=<frame>:<w>x<h>[,...]: the window resized at those frames, as a player dragging it or
        // going full screen does - the swapchain and the render scale change mid-game (hidden runs too)
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("NX_RESIZE_AT"); }
        long at;
        int rw, rh, used;
        if (next && sscanf(next, "%ld:%dx%d%n", &at, &rw, &rh, &used) == 3 && (long)total_frames >= at) {
            LOG("[vk] NX_RESIZE_AT: frame %llu: window to %dx%d\n", (unsigned long long)total_frames, rw, rh);
            SDL_SetWindowSize(window, rw, rh);
            next += used;
            if (*next == ',') next++;
        }
    }
    {   // NX_CTL_DIR (nx.py run --live / ctl): the agent's shot request, status and quit (ctl64.c)
        extern const char *ctl_present(uint64_t frame);
        const char *cp = ctl_present(total_frames);
        if (cp) renderer_save_texture_tex(b, cp);
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("NX_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) mkdir("build/frames", 0755);
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        renderer_save_texture_tex(b, path);
        // a series (SCREENSHOT_FROM) runs on until NX_WINDOW_SHOT exits
        if (getenv("NX_EXIT_AFTER_SHOT") && !shot_from) { fflush(stderr); _exit(0); }
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("NX_FPS_INTERVAL") ? atof(getenv("NX_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        extern const char *game_level_name(void);
        // the CPU time of the thread translating and presenting, per frame (the backend thread with NX_ASYNC_SUBMIT):
        // what the translation costs - unlike the frame rate, hardly touched by what else the machine runs
        static uint64_t cpu0;
        uint64_t cpu = os_thread_cpu_ns();
        if (last_fps_time > 0)
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms backend cpu %.2f ms/frame level %s (%s)\n", now,
                (unsigned long long)total_frames, frames / (now - last_fps_time), max_gap * 1000.0,
                frames ? (double)(cpu - cpu0) / 1e6 / frames : 0.0, game_level_name(), renderer_stats());
        cpu0 = cpu;
        if (last_fps_time > 0) {
            extern const char *nx_waits_text(uint64_t frames);
            LOG("%s\n", nx_waits_text(frames));
        }
        max_gap = 0;
        frames = 0;
        last_fps_time = now;
    }
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
static void quick_exit_handler(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("NX_VK_TRACE") != NULL;
    if (trace) LOG("[vk] exit: waiting for the GPU\n");
    if (g_vk.dev) {
        vkDeviceWaitIdle(g_vk.dev);
        if (trace) LOG("[vk] exit: saving the pipeline cache\n");
        vk_pipeline_cache_save();
    }
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

// [boot] lines: how long each step of the window / Vulkan setup took (it runs on the UI thread while the game boots;
// backend_init says how long the game then waited for it)
static uint64_t boot_t;
static void boot_step(const char *what) {
    uint64_t now = SDL_GetTicksNS();
    LOG("[boot] %s: %.0f ms\n", what, (now - boot_t) / 1e6);
    boot_t = now;
}

// The Vulkan instance and device need no window (the queue's present support is checked once there is a surface):
// made on a thread of their own while the main thread creates the window - one after the other, the two were the
// whole wait the game had in backend_init.
static void vk_device_thread(void *arg) {
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();
    create_instance();
    uint64_t t1 = SDL_GetTicksNS();
    pick_device();
    create_device();
    LOG("[boot] (beside the window) Vulkan instance %.0f ms, device (with the pipeline cache) %.0f ms\n", (t1 - t0) / 1e6,
        (SDL_GetTicksNS() - t1) / 1e6);
}

void ui_window_init(void) {
    if (window) return;
    boot_t = SDL_GetTicksNS();
    pcache_start();  // (reading cache/vk_pipelines.bin from now on)
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
    // (the Vulkan thread after SDL's video: started before it, the two loaded their DLLs side by side - under the
    // loader lock, one after the other - and the instance took 400+ ms instead of 100: the game waited longer)
    if (!SDL_Init(SDL_INIT_VIDEO)) FATAL("SDL_Init: %s\n", SDL_GetError());
    if (front_launched()) front_listen();
    if (!SDL_Vulkan_LoadLibrary(NULL)) FATAL("SDL_Vulkan_LoadLibrary: %s\n", SDL_GetError());  // (the instance extensions)
    OsThread vk_thread = os_thread_create(vk_device_thread, NULL, 1 << 20);
    boot_step("SDL_Init (video) + the Vulkan loader");
    int win_w = 1280, win_h = 720;
    if (getenv("NX_WINDOW")) sscanf(getenv("NX_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("NX_HIDDEN") || g_nxhost) wflags |= SDL_WINDOW_HIDDEN;  // (hosted: nxhub's window shows the game)
    {   // scripted test runs (user input ignored: runtime/hle/input.c input_user_blocked) open without taking the
        // keyboard focus from whatever the player is doing
        const char *v = getenv("NX_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("NX_INPUT") || getenv("NX_DOORJUMP_TEST") || getenv("NX_PLACE") ||
                                            getenv("NX_HOST_INPUT") || getenv("NX_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow(g_game_title, win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
    if (g_settings.fullscreen && !getenv("NX_WINDOW") && !getenv("NX_HIDDEN") && !g_nxhost) SDL_SetWindowFullscreen(window, true);
    boot_step("window");
    os_thread_join(vk_thread);
    boot_step("waited for the Vulkan device");
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, g_vk.qfam, g_vk.surface, &present);
        if (!present) FATAL("[vk] queue family %u of %s can't present to the window\n", g_vk.qfam, g_vk.props.deviceName);
    }
    boot_step("surface");
    create_swapchain();
    boot_step("swapchain");
    vk_exec_init();
    vk_shaders_init();
    boot_step("exec + shaders init");
    host_start();
}

SDL_Window *ui_window(void) { return window; }

// (a frame replay, ../capture.c) the device without a window: no surface, no swapchain, no UI thread
bool vk_headless_init(void) {
    create_instance();
    pick_device();
    create_device();
    vk_exec_init();
    vk_shaders_init();
    return true;
}
void vk_set_frame_counts(uint64_t presents) { total_frames = g_frame_counter = presents; }

void backend_init(void) {
    uint64_t w0 = SDL_GetTicksNS();
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    LOG("[boot] the game waited %.0f ms for the window / Vulkan setup\n", (SDL_GetTicksNS() - w0) / 1e6);
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    if (!g_vk.dev) return;
    vkDeviceWaitIdle(g_vk.dev);
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    vk_textures_reset();
    vk_exec_reset();
    g_last_presented = NULL;
}
void backend_guest_memory_reset(void) {}  // (exec.c re-imports the heap on first use)
void backend_clear_window(void) {
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
}

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    // the gamepads once the game goes on (backend_init waited for ui_ready): enumerating HID devices takes ~200 ms, and
    // nothing reads a pad before the game runs
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) LOG("[ui] no gamepads: %s\n", SDL_GetError());
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();  // (runtime/main.c tears the game down)
        SDL_Event e;
        while (SDL_WaitEventTimeout(&e, 16)) {
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                exit(0);
            }
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing (as metal.m)
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        }
        menu_apply_window_requests(window);
        extern void feedback_ui(void);
        feedback_ui();
    }
}
