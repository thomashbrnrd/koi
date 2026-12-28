// See ngx_vk.h. C++ because the SDK's Vulkan header is (default arguments); only this file sees it.
#include "ngx_vk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef NX_HAVE_NGX
#include <windows.h>
#include <nvsdk_ngx_helpers_vk.h>

static bool wanted(void) {
    static int on = -1;
    if (on < 0) on = !getenv("NX_DLSS") || atoi(getenv("NX_DLSS")) != 0;
    return on != 0;
}

void ngx_required_extensions(uint32_t *n_inst, const char ***inst, uint32_t *n_dev, const char ***dev) {
    unsigned ni = 0, nd = 0;
    *n_inst = *n_dev = 0;
    if (!wanted() || NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_RequiredExtensions(&ni, inst, &nd, dev))) return;
    *n_inst = ni, *n_dev = nd;
}

static void NVSDK_CONV ngx_log(const char *msg, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) { fprintf(stderr, "[ngx] %s", msg); }

static NVSDK_NGX_Parameter *params;
static bool init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev) {
    static int state;  // 0 not tried, 1 ready, -1 not available
    if (state) return state > 0;
    state = -1;
    if (!wanted()) return false;
    wchar_t dir[MAX_PATH];  // (nvngx_dlss.dll: beside the exe, which may have entered another working directory)
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    while (n && dir[n - 1] != L'\\' && dir[n - 1] != L'/') n--;
    dir[n] = 0;
    const wchar_t *paths[1] = {dir};
    NVSDK_NGX_FeatureCommonInfo info;
    memset(&info, 0, sizeof info);
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.LoggingCallback = ngx_log;
    info.LoggingInfo.MinimumLoggingLevel = getenv("NX_LOG_DLSS") ? NVSDK_NGX_LOGGING_LEVEL_ON : NVSDK_NGX_LOGGING_LEVEL_OFF;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init(0x4e584e4154ull, L".", inst, phys, dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, &info);
    if (NVSDK_NGX_FAILED(r)) {
        fprintf(stderr, "[dlss] NGX init failed: %#x\n", (unsigned)r);
        return false;
    }
    if (NVSDK_NGX_FAILED(r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&params))) {
        fprintf(stderr, "[dlss] NGX parameters failed: %#x\n", (unsigned)r);
        return false;
    }
    int available = 0, old_driver = 0, init_result = 0;
    unsigned major = 0, minor = 0;
    NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &old_driver);
    NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init_result);
    NVSDK_NGX_Parameter_GetUI(params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
    NVSDK_NGX_Parameter_GetUI(params, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
    fprintf(stderr, "[dlss] NGX: available %d, needs a newer driver %d (at least %u.%u), init result %#x\n", available, old_driver,
            major, minor, (unsigned)init_result);
    if (!available) return false;
    state = 1;
    return true;
}

bool ngx_evaluate(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cb, const NgxEval *e) {
    static NVSDK_NGX_Handle *feature;
    static uint32_t fw, fh, fow, foh;
    static bool failed;
    if (failed || !init(inst, phys, dev)) return false;
    if (!feature || fw != e->color.w || fh != e->color.h || fow != e->output.w || foh != e->output.h) {
        if (feature) {
            vkDeviceWaitIdle(dev);
            NVSDK_NGX_VULKAN_ReleaseFeature(feature);
            feature = NULL;
        }
        // (the input is the scene before tone mapping; NX_DLSS_FLAGS overrides, to test what the game's data needs)
        int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                    NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        if (getenv("NX_DLSS_FLAGS")) flags = (int)strtol(getenv("NX_DLSS_FLAGS"), NULL, 0);
        NVSDK_NGX_DLSS_Create_Params cp;
        memset(&cp, 0, sizeof cp);
        cp.Feature.InWidth = e->color.w, cp.Feature.InHeight = e->color.h;
        cp.Feature.InTargetWidth = e->output.w, cp.Feature.InTargetHeight = e->output.h;
        cp.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_MaxPerf;
        cp.InFeatureCreateFlags = flags;
        if (getenv("NX_DLSS_PRESET"))  // (the model, by number: 11 K, 13 M, ...: nvsdk_ngx_defs.h)
            NVSDK_NGX_Parameter_SetUI(params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, (unsigned)atoi(getenv("NX_DLSS_PRESET")));
        NVSDK_NGX_Result r = NGX_VULKAN_CREATE_DLSS_EXT1(dev, cb, 1, 1, &feature, params, &cp);
        fprintf(stderr, "[dlss] feature %ux%u -> %ux%u, flags %#x: %#x\n", e->color.w, e->color.h, e->output.w, e->output.h, (unsigned)flags, (unsigned)r);
        if (NVSDK_NGX_FAILED(r)) {
            failed = true;
            feature = NULL;
            return false;
        }
        fw = e->color.w, fh = e->color.h, fow = e->output.w, foh = e->output.h;
    }
    auto res = [](const NgxImage &i, bool rw) {
        VkImageSubresourceRange range = {i.aspect, 0, 1, 0, 1};
        return NVSDK_NGX_Create_ImageView_Resource_VK(i.view, i.image, range, i.format, i.w, i.h, rw);
    };
    NVSDK_NGX_Resource_VK color = res(e->color, false), out = res(e->output, true), mv = res(e->mv, false), depth = res(e->depth, false);
    NVSDK_NGX_VK_DLSS_Eval_Params ev;
    memset(&ev, 0, sizeof ev);
    ev.Feature.pInColor = &color;
    ev.Feature.pInOutput = &out;
    ev.pInDepth = &depth;
    ev.pInMotionVectors = &mv;
    static float js = 2;
    if (js == 2) js = getenv("NX_DLSS_JSIGN") ? (float)atof(getenv("NX_DLSS_JSIGN")) : 1;
    ev.InJitterOffsetX = e->jitter[0] * js, ev.InJitterOffsetY = e->jitter[1] * js;
    ev.InRenderSubrectDimensions.Width = e->in_w, ev.InRenderSubrectDimensions.Height = e->in_h;
    ev.InColorSubrectBase.X = e->in_x, ev.InColorSubrectBase.Y = e->in_y;
    ev.InReset = e->reset;
    ev.InMVScaleX = e->mv_scale[0], ev.InMVScaleY = e->mv_scale[1];
    NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT(cb, feature, params, &ev);
    if (NVSDK_NGX_FAILED(r)) {
        fprintf(stderr, "[dlss] evaluate failed: %#x (the stand-in from here on)\n", (unsigned)r);
        failed = true;
        return false;
    }
    return true;
}
#else
void ngx_required_extensions(uint32_t *n_inst, const char ***inst, uint32_t *n_dev, const char ***dev) {
    (void)inst, (void)dev;
    *n_inst = *n_dev = 0;
}
bool ngx_evaluate(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cb, const NgxEval *e) {
    (void)inst, (void)phys, (void)dev, (void)cb, (void)e;
    return false;
}
#endif
