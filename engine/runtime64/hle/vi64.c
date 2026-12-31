// nn::vi (display / layer), nv:: (graphics driver setup) and the NVN entry point, implemented on the host
// (ported from runtime/hle/vi.c and nvn_boot.c; 64-bit names: size_t mangles as m).
#include "../kernel64.h"
#include "../nvn/las_compat.h"  // (g_settings: the Video tab)

static uint32_t vsync_r, vsync_w;
static KEvent *vsync_event;
volatile uint64_t g_vsync_count;
uint64_t g_native_window;

static void vsync_thread(void *arg) {
    (void)arg;
    const uint64_t period = 16666667;
    uint64_t next = os_now_ns();
    for (;;) {
        next += period;
        uint64_t now = os_now_ns();
        if (next > now) os_sleep_ns(next - now);
        else if (now > next + period * 3) next = now;  // (don't burst-signal to catch up)
        __atomic_add_fetch(&g_vsync_count, 1, __ATOMIC_RELAXED);
        os_mutex_lock(&g_klock);
        kernel_signal(vsync_event);
        os_mutex_unlock(&g_klock);
    }
}

HLE_FUNC("_ZN2nn2vi10InitializeEv", vi_initialize) { (void)c; }
HLE_FUNC("_ZN2nn2vi8FinalizeEv", vi_finalize) { (void)c; }

HLE_FUNC("_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", vi_open_default_display) {
    STPTR(c->x[0], H2G(hle_alloc(0x100)));
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi11OpenDisplayEPPNS0_7DisplayEPKc", vi_open_display) {
    STPTR(c->x[0], H2G(hle_alloc(0x100)));
    c->x[0] = 0;
}
// DisplayInfo: name (0x40), has a layer limit, that limit, width, height. One display, "Default" (GRID Autosport opens it by name)
HLE_FUNC("_ZN2nn2vi12ListDisplaysEPNS0_11DisplayInfoEi", vi_list_displays) {
    uint8_t *d = G2H(c->x[0]);
    if ((int32_t)c->x[1] < 1) { c->x[0] = 0; return; }
    memset(d, 0, 0x60);
    memcpy(d, "Default", 7);
    d[0x40] = 1;
    *(int64_t *)(d + 0x48) = 1;
    *(int64_t *)(d + 0x50) = 1920;
    *(int64_t *)(d + 0x58) = 1080;
    c->x[0] = 1;
}
HLE_FUNC("_ZN2nn2vi12CloseDisplayEPNS0_7DisplayE", vi_close_display) { (void)c; }

HLE_FUNC("_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", vi_create_layer) {
    STPTR(c->x[0], H2G(hle_alloc(0x100)));
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi12DestroyLayerEPNS0_5LayerE", vi_destroy_layer) { (void)c; }
HLE_FUNC("_ZN2nn2vi12SetLayerCropEPNS0_5LayerEiiii", vi_set_layer_crop) { c->x[0] = 0; }

// Newer SDKs (Switch 2 Fire Emblem): the display's largest buffer resolution and HDR. The SDK's own versions go
// through the vi2 objects behind a real Layer (ours is a blank one: a call through a null pointer). The largest
// buffer: 0-3 = 720p, 1080p, 1440p, 2160p (main's table) - 1080p, what the window is; no HDR output.
HLE_FUNC("_ZN2nn2vi31QueryDisplayBufferMaxResolutionEPNS0_19BufferMaxResolutionEPKNS0_7DisplayE", vi_query_max_res) {
    // Video tab "Internal resolution" at 2x or more: 1440p (Fire Emblem Fortune's Weave then renders its 3D at 1280x720 for
    // a 2560x1440 image instead of 960x540 for 1080p - sharper, and heavier: ~26 fps on its battle map where 1080p ran
    // ~45). Asked once at boot: a change takes a restart. NX_DISPLAY_MAX_RES=0-3 overrides.
    const char *e = getenv("NX_DISPLAY_MAX_RES");
    uint32_t v = g_settings.res_mode >= 2 && g_settings.res_mode <= 8 ? 2 : 1;
    ST32(c->x[0], e && *e >= '0' && *e <= '3' ? (uint32_t)(*e - '0') : v);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi21QueryDisplayHdrStatusEPbPNS0_15HdrOutputFormatEPtPKNS0_7DisplayE", vi_query_hdr_status) {
    ST8(c->x[0], 0);
    ST32(c->x[1], 0);
    ST16(c->x[2], 0);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi25QueryDisplayHdrPaperWhiteEPtPKNS0_7DisplayE", vi_query_hdr_paper_white) {
    ST16(c->x[0], 203);  // (nits: the BT.2408 reference white)
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi52SetLayerNextHdrStandardContentLuminanceRangeMetadataEPNS0_5LayerEtt", vi_set_hdr_std) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn2vi52SetLayerNextHdrExtendedContentLuminanceRangeMetadataEPNS0_5LayerEtt", vi_set_hdr_ext) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn2vi35SetLayerNextHdrContentGamutMetadataEPNS0_5LayerENS0_15HdrContentGamutE", vi_set_hdr_gamut) {
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi39SetLayerNextHdrToSdrToneMappingMetadataEPNS0_5LayerENS0_14HdrToneMappingE", vi_set_hdr_tonemap) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn2vi19SetLayerScalingModeEPNS0_5LayerENS0_11ScalingModeE", vi_set_layer_scaling) { c->x[0] = 0; }

// Refresh rate and VRR (Switch 2 Ocarina of Time): a fixed 60 Hz display without VRR. RefreshRate is a u32 in Hz, the bool
// says VRR is active. With VRR off the game only clears the extended swap interval, which its own layer can't do (vi2).
HLE_FUNC("_ZN2nn2vi30QueryDisplayCurrentRefreshRateEPNS0_11RefreshRateEPbPKNS0_7DisplayE", vi_query_refresh_rate) {
    ST32(c->x[0], 60);
    ST8(c->x[1], 0);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi24QueryDisplayVrrSupportedEPbPKNS0_7DisplayE", vi_query_vrr_supported) {
    ST8(c->x[0], 0);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn2vi36SetDisplay120HzRefreshRateCapabilityEPNS0_7DisplayEb", vi_set_120hz) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn2vi23SetDisplayVrrCapabilityEPNS0_7DisplayEb", vi_set_vrr) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn2vi28SetLayerExtendedSwapIntervalEPNS0_5LayerEii", vi_set_ext_swap) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn2vi30ClearLayerExtendedSwapIntervalEPNS0_5LayerE", vi_clear_ext_swap) { c->x[0] = 0; }

// int ListFrameHistory(FrameInfo *out (0x28 bytes each), int count, const Layer *): the presentation timestamps of the
// layer's last frames, asked of its producer object (layer+0x10, a vtable call) - which our layer doesn't have. None (lm3).
HLE_FUNC("_ZN2nn2vi16ListFrameHistoryEPNS0_9FrameInfoEiPKNS0_5LayerE", vi_list_frame_history) { c->x[0] = 0; }

// Result GetLatestFrameNumber(uint64_t *out, const Layer *): the number of the layer's last queued frame, asked of its
// android Surface (layer+0x10 - our layer has none: chickenrun's frame pacing crashed on it). The frames presented.
uint32_t nvn_present_count(void);
HLE_FUNC("_ZN2nn2vi20GetLatestFrameNumberEPmPKNS0_5LayerE", vi_get_latest_frame_number) {
    if (c->x[0]) ST64(c->x[0], nvn_present_count());
    c->x[0] = 0;
}

HLE_FUNC("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", vi_get_native_window) {
    if (!g_native_window) g_native_window = H2G(hle_alloc(0x100));
    STPTR(c->x[0], g_native_window);
    c->x[0] = 0;
}

HLE_FUNC("_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", vi_get_vsync_event) {
    if (!vsync_event) {
        vsync_event = kernel_create_event_pair(&vsync_w, &vsync_r);
        os_thread_create(vsync_thread, NULL, 1 << 20);
    }
    // nn::os::AttachReadableHandleToSystemEvent(event, handle, managed=false, clear_mode=AutoClear)
    static uint64_t attach;
    if (!attach) attach = loader_find_symbol("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE");
    if (!attach) FATAL("nn::os::AttachReadableHandleToSystemEvent not found\n");
    c->x[1] = vsync_r;
    c->x[2] = 0;
    c->x[3] = 1;
    guest_call(c, attach);
    c->x[0] = 0;
}

HLE_FUNC("_ZN2nv18InitializeGraphicsEPvm", nv_initialize_graphics) {
    LOG("[nv] InitializeGraphics(%llx, %llx)\n", (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
}
HLE_FUNC("_ZN2nv16FinalizeGraphicsEv", nv_finalize_graphics) { (void)c; }
HLE_FUNC("_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_set_allocator) { (void)c; }
HLE_FUNC("_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_set_dt_allocator) { (void)c; }

// ---- NVN: every entry point is looked up by name and bound to a host function (none yet: they log and return 0)
static uint64_t nvn_proc(const char *name) {
    if (!name || !*name) return 0;
    return hle_register(name, hle_lookup_impl(name));
}
// NX_NVN_RESOLVE=<name>,...: (reverse engineering) where the game's own NVN driver has these functions - its
// nvnBootstrapLoader asked once, at the first lookup (Switch 2: the SDK's NVN2 driver finds names by hash, no strings)
static void nvn_resolve_real(Cpu *c) {
    static int done;
    const char *e = getenv("NX_NVN_RESOLVE");
    if (done++ || !e) return;
    uint64_t real = loader_find_symbol("nvnBootstrapLoader");
    char *s = hle_alloc(256);
    uint64_t saved[2] = {c->x[0], c->x[30]};
    for (const char *p = e; *p;) {
        size_t n = strcspn(p, ",");
        snprintf(s, 256, "%.*s", (int)n, p);
        c->x[0] = H2G(s);
        guest_call(c, real);
        LOG("[nvn] real %s = %llx\n", s, (unsigned long long)c->x[0]);
        p += n + (p[n] == ',');
    }
    c->x[0] = saved[0], c->x[30] = saved[1];
}
HLE_FUNC("nvnBootstrapLoader", nvn_bootstrap_loader) {
    nvn_resolve_real(c);
    c->x[0] = nvn_proc(G2H(c->x[0]));
}
HLE_FUNC("nvnDeviceGetProcAddress", nvn_device_get_proc_address) { c->x[0] = nvn_proc(G2H(c->x[1])); }
