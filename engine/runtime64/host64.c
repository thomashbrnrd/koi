// Hosted mode: the game runs inside nxhub's window (hub/nxhost.h has the protocol). Started as
// `<game>.exe --hosted <mapping name>`: no window of its own (device.c keeps a hidden one for SDL), frames go into
// the shared textures (Windows: nxhub's D3D11 textures; Linux: dmabufs of our own that nxhub imports), the keyboard
// comes from nxhub, and nxhub can take the game to the HOME screen and freeze it (and thaw it) at any time.
//
// A thread of its own here: replays nxhub's keyboard as SDL events, publishes finished frames, answers commands.
// macOS has no nxhub hosting (the Metal backend): there a game is never hosted (the end of this file).
#if defined(_WIN32) || defined(__linux__)
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>  // (the SDL front end: nxhub's keys go in as SDL events)

#include "nvn/vulkan/vk.h"
#ifdef _WIN32
#include <vulkan/vulkan_win32.h>
#endif

#include "../hub/nxhost.h"
#include "rt64.h"

NxHost *g_nxhost;  // NULL: not hosted
static void host_thread(void *arg);

static bool cas(volatile int32_t *v, int32_t from, int32_t to) {
    return __atomic_compare_exchange_n(v, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
static void set_state(volatile int32_t *v, int32_t to) { __atomic_store_n(v, to, __ATOMIC_SEQ_CST); }
static void fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

static void nap(void) {  // (the host thread's beat: 1 ms)
#ifdef _WIN32
    Sleep(1);
#else
    usleep(1000);
#endif
}

static VkDeviceMemory g_mems[NXH_SLOTS];

#ifdef _WIN32
// ---- Windows: a named file mapping; nxhub's D3D11 textures, their NT handles duplicated into us
static HANDLE g_hub;

static NxHost *map_block(const char *name) {
    HANDLE m = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!m) FATAL("--hosted %s: no such mapping (%lu)\n", name, GetLastError());
    // (only the fields Windows uses: an nxhub from before the Linux ones made its mapping that size)
    NxHost *h = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, offsetof(NxHost, render_dev));
    if (h) g_hub = OpenProcess(SYNCHRONIZE, FALSE, h->hub_pid);
    return h;
}

static bool hub_gone(void) { return g_hub && WaitForSingleObject(g_hub, 0) == WAIT_OBJECT_0; }

// the Vulkan device nxhub's textures can be shared with: the same adapter
bool host_device_matches(VkPhysicalDevice pd) {
    VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
    vkGetPhysicalDeviceProperties2(pd, &p);
    LUID l = {g_nxhost->adapter_luid_low, g_nxhost->adapter_luid_high};
    return id.deviceLUIDValid && !memcmp(id.deviceLUID, &l, sizeof l);
}

const char *const g_host_device_exts[] = {"VK_KHR_external_memory_win32", NULL};  // (device.c)

// nxhub's textures as Vulkan images (B8G8R8A8, imported with their D3D11 handles)
void host_create_images(VkImage *images, VkImageView *views) {
    PFN_vkGetMemoryWin32HandlePropertiesKHR props_fn =
        (PFN_vkGetMemoryWin32HandlePropertiesKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryWin32HandlePropertiesKHR");
    if (!props_fn) FATAL("[host] no VK_KHR_external_memory_win32\n");
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    for (int i = 0; i < NXH_SLOTS; i++) {
        HANDLE h = (HANDLE)(uintptr_t)g_nxhost->handles[i];
        VkExternalMemoryImageCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                               .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT};
        VkImageCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {g_nxhost->width, g_nxhost->height, 1}, .mipLevels = 1,
            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VK_CHECK(vkCreateImage(g_vk.dev, &ci, NULL, &images[i]));
        VkMemoryWin32HandlePropertiesKHR hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        VK_CHECK(props_fn(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, h, &hp));
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(g_vk.dev, images[i], &req);
        uint32_t bits = req.memoryTypeBits & hp.memoryTypeBits, type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++)  // (device-local first)
            if (bits >> t & 1 && (type == UINT32_MAX || mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                type = t;
                if (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) break;
            }
        if (type == UINT32_MAX) FATAL("[host] no memory type for nxhub's texture %d\n", i);
        VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = images[i]};
        VkImportMemoryWin32HandleInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, .pNext = &ded,
                                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, .handle = h};
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
                                   .allocationSize = req.size, .memoryTypeIndex = type};
        VkDeviceMemory mem;
        VK_CHECK(vkAllocateMemory(g_vk.dev, &ai, NULL, &mem));
        VK_CHECK(vkBindImageMemory(g_vk.dev, images[i], mem, 0));
        g_mems[i] = mem;
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &views[i]));
    }
    LOG("[host] %d frame textures imported\n", NXH_SLOTS);
}

// a resize: the old set's handles go, the new set's (nxhub's new textures) take their place
static void release_handles(void) {
    for (int i = 0; i < NXH_SLOTS; i++) {
        CloseHandle((HANDLE)(uintptr_t)g_nxhost->handles[i]);
        g_nxhost->handles[i] = g_nxhost->new_handles[i];
    }
}
#else
// ---- Linux: a POSIX shared memory object; our own images, exported as dmabufs nxhub imports (pidfd_getfd)
static NxHost *map_block(const char *name) {
    int fd = shm_open(name, O_RDWR, 0);
    if (fd < 0) FATAL("--hosted %s: no such shared memory (%s)\n", name, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) || (size_t)st.st_size < sizeof(NxHost)) FATAL("--hosted %s: not an nxhub of this version\n", name);
    NxHost *h = mmap(NULL, sizeof(NxHost), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return h == MAP_FAILED ? NULL : h;
}

static bool hub_gone(void) { return getppid() != (pid_t)g_nxhost->hub_pid; }  // (nxhub started us: our parent)

static bool dev_has_ext(VkPhysicalDevice pd, const char *name) {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    VkExtensionProperties *e = calloc(n ? n : 1, sizeof *e);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e);
    bool has = false;
    for (uint32_t i = 0; i < n && !has; i++) has = !strcmp(e[i].extensionName, name);
    free(e);
    return has;
}

// the Vulkan device on nxhub's GPU: the same DRM render node (unknown to nxhub, or to the driver: any)
bool host_device_matches(VkPhysicalDevice pd) {
    uint64_t want = g_nxhost->render_dev;
    if (!want || !dev_has_ext(pd, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) return true;
    VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drm};
    vkGetPhysicalDeviceProperties2(pd, &p);
    return drm.hasRender && makedev(drm.renderMajor, drm.renderMinor) == want;
}

const char *const g_host_device_exts[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                          VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
                                          VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, NULL};  // (device.c)

#define FRAME_USAGE (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)

// The modifiers nxhub's EGL imports that we can render into, copy from and export, in one plane
static uint32_t usable_modifiers(uint64_t *out, uint32_t w, uint32_t h) {
    VkDrmFormatModifierPropertiesEXT mp[64];
    VkDrmFormatModifierPropertiesListEXT ml = {.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
                                               .drmFormatModifierCount = 64, .pDrmFormatModifierProperties = mp};
    VkFormatProperties2 fp = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &ml};
    vkGetPhysicalDeviceFormatProperties2(g_vk.phys, VK_FORMAT_B8G8R8A8_UNORM, &fp);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    uint32_t n = 0, offered = g_nxhost->dmabuf_nmods < 32 ? g_nxhost->dmabuf_nmods : 32;
    for (uint32_t k = 0; k < offered; k++)
        for (uint32_t j = 0; j < ml.drmFormatModifierCount; j++) {
            if (mp[j].drmFormatModifier != g_nxhost->dmabuf_mods[k] || mp[j].drmFormatModifierPlaneCount != 1 ||
                (mp[j].drmFormatModifierTilingFeatures & need) != need)
                continue;
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                .drmFormatModifier = mp[j].drmFormatModifier, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
            VkPhysicalDeviceExternalImageFormatInfo ei = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                                                          .pNext = &mi, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
            VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = &ei,
                                                   .format = VK_FORMAT_B8G8R8A8_UNORM, .type = VK_IMAGE_TYPE_2D,
                                                   .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = FRAME_USAGE};
            VkExternalImageFormatProperties ep = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 ip = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ep};
            if (vkGetPhysicalDeviceImageFormatProperties2(g_vk.phys, &fi, &ip) == VK_SUCCESS &&
                ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT &&
                ip.imageFormatProperties.maxExtent.width >= w && ip.imageFormatProperties.maxExtent.height >= h)
                out[n++] = mp[j].drmFormatModifier;
        }
    return n;
}

#define DRM_FORMAT_MOD_LINEAR 0ull

void host_create_images(VkImage *images, VkImageView *views) {
    NxHost *x = g_nxhost;
    PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdKHR");
    if (!get_fd) FATAL("[host] no dmabuf export (VK_KHR_external_memory_fd)\n");
    // Without VK_EXT_image_drm_format_modifier (RADV before GFX9: Polaris and older): linear images, which nxhub
    // imports as DRM_FORMAT_MOD_LINEAR
    PFN_vkGetImageDrmFormatModifierPropertiesEXT get_mod = NULL;
    if (dev_has_ext(g_vk.phys, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME))
        get_mod = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetImageDrmFormatModifierPropertiesEXT");
    uint64_t mods[32];
    uint32_t nm = get_mod ? usable_modifiers(mods, x->width, x->height) : 0;
    if (get_mod && !nm) FATAL("[host] none of nxhub's %u dmabuf modifiers can be rendered into here\n", x->dmabuf_nmods);
    if (!get_mod) {
        bool linear = false;
        for (uint32_t k = 0; k < x->dmabuf_nmods && k < 32; k++) linear |= x->dmabuf_mods[k] == DRM_FORMAT_MOD_LINEAR;
        if (!linear) FATAL("[host] nxhub's EGL imports no linear dmabufs, and this driver has no format modifiers\n");
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    for (int i = 0; i < NXH_SLOTS; i++) {
        VkImageDrmFormatModifierListCreateInfoEXT ml = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
                                                        .drmFormatModifierCount = nm, .pDrmFormatModifiers = mods};
        VkExternalMemoryImageCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                               .pNext = get_mod ? &ml : NULL,
                                               .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkImageCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {x->width, x->height, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = get_mod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR, .usage = FRAME_USAGE,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VK_CHECK(vkCreateImage(g_vk.dev, &ci, NULL, &images[i]));
        VkImageDrmFormatModifierPropertiesEXT mprops = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
                                                        .drmFormatModifier = DRM_FORMAT_MOD_LINEAR};
        if (get_mod) VK_CHECK(get_mod(g_vk.dev, images[i], &mprops));
        VkImageSubresource sub = {get_mod ? VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        VkSubresourceLayout lay;
        vkGetImageSubresourceLayout(g_vk.dev, images[i], &sub, &lay);
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(g_vk.dev, images[i], &req);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++)  // (device-local first)
            if (req.memoryTypeBits >> t & 1 && (type == UINT32_MAX || mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                type = t;
                if (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) break;
            }
        if (type == UINT32_MAX) FATAL("[host] no memory type for frame image %d\n", i);
        VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = images[i]};
        VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                          .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &exp,
                                   .allocationSize = req.size, .memoryTypeIndex = type};
        VK_CHECK(vkAllocateMemory(g_vk.dev, &ai, NULL, &g_mems[i]));
        VK_CHECK(vkBindImageMemory(g_vk.dev, images[i], g_mems[i], 0));
        VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = g_mems[i],
                                   .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        int fd = -1;
        VK_CHECK(get_fd(g_vk.dev, &gi, &fd));
        x->handles[i] = (uint64_t)fd;  // (kept open until the next set: nxhub takes it from us with pidfd_getfd)
        x->dmabuf_offset[i] = (uint32_t)lay.offset;
        x->dmabuf_stride[i] = (uint32_t)lay.rowPitch;
        if (i == 0) x->dmabuf_mod = mprops.drmFormatModifier;
        else if (mprops.drmFormatModifier != x->dmabuf_mod) FATAL("[host] frame images got different modifiers\n");
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &views[i]));
    }
    __atomic_add_fetch(&x->images_serial, 1, __ATOMIC_SEQ_CST);  // (nxhub: take them)
    LOG("[host] %d frame images %ux%u exported (modifier %#llx%s, stride %u)\n", NXH_SLOTS, x->width, x->height,
        (unsigned long long)x->dmabuf_mod, get_mod ? "" : ": linear, the driver has no modifiers", x->dmabuf_stride[0]);
}

// a resize: our old set's descriptors go (nxhub holds its own); the new set is made at the new size
static void release_handles(void) {
    for (int i = 0; i < NXH_SLOTS; i++) close((int)g_nxhost->handles[i]);
}
#endif

bool host_attach(const char *name) {
    NxHost *h = map_block(name);
    if (!h || h->version != NXH_VERSION || h->size != NXH_SIZE_V1) FATAL("--hosted %s: not an nxhub of this version\n", name);
    g_nxhost = h;
    h->game_caps |= NXH_CAP_RESIZE;
    LOG("[host] hosted by nxhub (pid %u), frames %ux%u\n", h->hub_pid, h->width, h->height);
    // the thread from the start: HOME works while the game still loads (its commands, then, without the window)
    os_thread_create(host_thread, NULL, 256 << 10);
    return true;
}

// ---- frames
// Submitted, not yet known done on the GPU: published (READY) by the host thread once their submission is.
static struct { int slot; uint64_t seq; } pending[NXH_SLOTS];
static int npending;
static OsMutex pending_lock = OS_MUTEX_INIT;
static int64_t frame_no;

// nxhub's window changed size (nxhost.h, Resize): before the next frame (render thread), the new set of textures.
// true: images, views and extent are the new set's.
bool host_resize(VkImage *images, VkImageView *views, VkExtent2D *extent) {
    NxHost *x = g_nxhost;
    int32_t serial = x->resize_serial;
    if (serial == x->resize_done) return false;
    fence();
    vkDeviceWaitIdle(g_vk.dev);
    os_mutex_lock(&pending_lock);
    npending = 0;  // (frames of the old set: nxhub shows none of them now)
    os_mutex_unlock(&pending_lock);
    for (int i = 0; i < NXH_SLOTS; i++) {
        vkDestroyImageView(g_vk.dev, views[i], NULL);
        vkDestroyImage(g_vk.dev, images[i], NULL);
        vkFreeMemory(g_vk.dev, g_mems[i], NULL);
    }
    release_handles();
    x->width = x->new_width;
    x->height = x->new_height;
    for (int i = 0; i < NXH_SLOTS; i++) set_state(&x->slot_state[i], NXH_FREE);
    host_create_images(images, views);
    *extent = (VkExtent2D){x->width, x->height};
    fence();
    x->resize_done = serial;
    LOG("[host] resized to %ux%u\n", x->width, x->height);
    return true;
}

static bool take(int i, int32_t from) { return cas(&g_nxhost->slot_state[i], from, NXH_WRITING); }

// A slot to render the next frame into (render thread). Without a free one, our own oldest unshown frame.
int host_acquire_slot(void) {
    for (;;) {
        for (int i = 0; i < NXH_SLOTS; i++)
            if (g_nxhost->slot_state[i] == NXH_FREE && take(i, NXH_FREE)) return i;
        int old = -1;
        for (int i = 0; i < NXH_SLOTS; i++)
            if (g_nxhost->slot_state[i] == NXH_READY && (old < 0 || g_nxhost->slot_frame[i] < g_nxhost->slot_frame[old])) old = i;
        if (old >= 0 && take(old, NXH_READY)) return old;
        nap();  // (all held by nxhub or in flight: one comes back within a frame)
    }
}

void host_frame_submitted(int slot, uint64_t seq) {
    os_mutex_lock(&pending_lock);
    pending[npending].slot = slot;
    pending[npending++].seq = seq;
    os_mutex_unlock(&pending_lock);
}

static void publish_done(void) {
    if (!npending) return;
    uint64_t done = vk_completed_seq();
    os_mutex_lock(&pending_lock);
    int k = 0;
    for (int i = 0; i < npending; i++) {
        if (pending[i].seq <= done) {
            int s = pending[i].slot;
            g_nxhost->slot_frame[s] = ++frame_no;
            set_state(&g_nxhost->slot_state[s], NXH_READY);
        } else {
            pending[k++] = pending[i];
        }
    }
    npending = k;
    os_mutex_unlock(&pending_lock);
}

// ---- the host thread
extern void am_set_focus(int state);  // services/am64.c
extern SDL_Window *ui_window(void);

static volatile bool g_ui;  // the (hidden) window is up: SDL events can be sent

static void replay_keys(void) {
    NxHost *h = g_nxhost;
    while (g_ui && h->key_tail != h->key_head) {
        NxhKey k = h->keys[h->key_tail % NXH_KEYS];
        fence();
        __atomic_add_fetch(&h->key_tail, 1, __ATOMIC_SEQ_CST);
        SDL_Event e = {0};
        e.type = k.type;
        e.key.timestamp = SDL_GetTicksNS();
        e.key.windowID = SDL_GetWindowID(ui_window());
        e.key.scancode = (SDL_Scancode)k.scancode;
        e.key.key = k.key;
        e.key.mod = k.mod;
        e.key.down = k.type == SDL_EVENT_KEY_DOWN;
        e.key.repeat = k.repeat;
        SDL_PushEvent(&e);
    }
}

static uint64_t frozen_host_ns;

static void suspend(void) {
    am_set_focus(3);  // Background: the game pauses itself (once it asks for messages: not while it loads)
    if (g_ui) {
        SDL_Event e = {.type = SDL_EVENT_WINDOW_FOCUS_LOST};  // (input64.c: held keys up)
        e.window.windowID = SDL_GetWindowID(ui_window());
        SDL_PushEvent(&e);
    }
    for (int i = 0; i < 150; i++) nap();  // (a few frames for the game to handle it)
    os_clock_freeze();
    frozen_host_ns = os_host_now_ns();
    g_nxhost->state = NXH_SUSPENDED;
    LOG("[host] suspended at guest time %.3f s\n", os_now_ns() / 1e9);
}

static void resume(void) {
    uint64_t before = os_now_ns();
    os_clock_thaw();
    g_nxhost->state = NXH_RUNNING;
    am_set_focus(1);
    LOG("[host] resumed after %.1f s away: guest time %.3f s -> %.3f s\n", (os_host_now_ns() - frozen_host_ns) / 1e9,
        before / 1e9, os_now_ns() / 1e9);
}

static void host_thread(void *arg) {
    (void)arg;
    NxHost *h = g_nxhost;
    h->state = NXH_RUNNING;
    LOG("[host] thread up\n");
    for (;;) {
        if (hub_gone()) {
            LOG("[host] nxhub is gone: exiting\n");
            exit(0);
        }
        replay_keys();
        publish_done();
        static uint64_t beat;
        if (ENV("NXHOST_TRACE") && os_host_now_ns() > beat) {  // (debug: slot states every 2 s)
            beat = os_host_now_ns() + 2000000000ull;
            LOG("[host] slots %d%d%d%d%d%d pending %d frame %lld\n", h->slot_state[0], h->slot_state[1], h->slot_state[2],
                h->slot_state[3], h->slot_state[4], h->slot_state[5], npending, (long long)frame_no);
        }
        int32_t serial = h->cmd_serial;
        if (serial != h->cmd_done) {
            fence();
            LOG("[host] command %d (serial %d)\n", h->cmd, serial);
            switch (h->cmd) {
            case NXH_CMD_SUSPEND: suspend(); break;
            case NXH_CMD_RESUME: resume(); break;
            case NXH_CMD_QUIT: LOG("[host] quit\n"); h->cmd_done = serial; exit(0);
            }
            fence();
            h->cmd_done = serial;
        }
        nap();
    }
}

// (device.c, once the window and Vulkan are up)
void host_start(void) { g_ui = true; }
#else
#include "../hub/nxhost.h"
#include "rt64.h"

NxHost *g_nxhost;  // (always NULL)
bool host_attach(const char *name) {
    LOG("[host] --hosted %s: no nxhub hosting here, running in a window of its own\n", name);
    return false;
}
int host_acquire_slot(void) { return -1; }
void host_frame_submitted(int slot, uint64_t seq) { (void)slot, (void)seq; }
void host_start(void) {}
#endif
