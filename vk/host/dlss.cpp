// Thin C wrapper around NVIDIA NGX / DLSS for the hta-vk Vulkan host.
// The SDK (headers, libnvsdk_ngx.a, libnvidia-ngx-dlss.so) is NOT part of this repository: download it
// from https://github.com/NVIDIA/DLSS (NVIDIA license) into ext/dl/dlss. Without it the host builds
// with dlss_stub.c and DLSS is simply unavailable.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vulkan/vulkan.h>
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers_vk.h"

extern "C" {

static NVSDK_NGX_Parameter *g_params;
static NVSDK_NGX_Handle *g_feature;
static int g_ok;
static unsigned g_rw, g_rh, g_ow, g_oh;

/* extensions DLSS needs on the instance / device (call before creating them) */
int hta_dlss_required_extensions(unsigned *ni, const char ***inst, unsigned *nd, const char ***devx)
{
    return NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_RequiredExtensions(ni, inst, nd, devx)) ? 1 : 0;
}

/* feature_dir: folder with libnvidia-ngx-dlss.so.*, data_dir: writable folder for NGX logs */
int hta_dlss_init(VkInstance inst, VkPhysicalDevice pd, VkDevice dev, PFN_vkGetInstanceProcAddr gipa,
                  PFN_vkGetDeviceProcAddr gdpa, const char *feature_dir, const char *data_dir)
{
    static wchar_t wfeat[1024], wdata[1024];
    mbstowcs(wfeat, feature_dir, 1023);
    mbstowcs(wdata, data_dir, 1023);
    static const wchar_t *paths[1];
    paths[0] = wfeat;
    NVSDK_NGX_FeatureCommonInfo info;
    memset(&info, 0, sizeof info);
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID("e15f8f83-d183-4598-8022-3871ae9269c6", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "0.2",
                                                              wdata, inst, pd, dev, gipa, gdpa, &info);
    if (NVSDK_NGX_FAILED(r)) { fprintf(stderr, "dlss: NGX init failed (0x%x)\n", (unsigned)r); return 0; }
    r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&g_params);
    if (NVSDK_NGX_FAILED(r)) { fprintf(stderr, "dlss: no capability parameters (0x%x)\n", (unsigned)r); return 0; }
    int avail = 0;
    NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    if (!avail) { fprintf(stderr, "dlss: DLSS not available on this GPU/driver\n"); return 0; }
    g_ok = 1;
    fprintf(stderr, "dlss: NGX ready\n");
    return 1;
}

int hta_dlss_available(void) { return g_ok; }

/* (re)create the feature for render -> output size; quality: 0 DLAA/max quality .. 4 ultra performance */
int hta_dlss_create(VkCommandBuffer cb, unsigned rw, unsigned rh, unsigned ow, unsigned oh, int quality)
{
    if (!g_ok) return 0;
    if (g_feature && rw == g_rw && rh == g_rh && ow == g_ow && oh == g_oh) return 1;
    if (g_feature) { NVSDK_NGX_VULKAN_ReleaseFeature(g_feature); g_feature = nullptr; }
    static const NVSDK_NGX_PerfQuality_Value q[5] = {NVSDK_NGX_PerfQuality_Value_DLAA, NVSDK_NGX_PerfQuality_Value_MaxQuality,
                                                     NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf,
                                                     NVSDK_NGX_PerfQuality_Value_UltraPerformance};
    NVSDK_NGX_DLSS_Create_Params cp;
    memset(&cp, 0, sizeof cp);
    cp.Feature.InWidth = rw;
    cp.Feature.InHeight = rh;
    cp.Feature.InTargetWidth = ow;
    cp.Feature.InTargetHeight = oh;
    cp.Feature.InPerfQualityValue = q[quality < 0 ? 0 : quality > 4 ? 4 : quality];
    /* low-res motion vectors in pixels, regular (non-inverted) depth, LDR input */
    cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    NVSDK_NGX_Result r = NGX_VULKAN_CREATE_DLSS_EXT(cb, 1, 1, &g_feature, g_params, &cp);
    if (NVSDK_NGX_FAILED(r)) { fprintf(stderr, "dlss: create feature failed (0x%x)\n", (unsigned)r); g_feature = nullptr; return 0; }
    g_rw = rw; g_rh = rh; g_ow = ow; g_oh = oh;
    fprintf(stderr, "dlss: feature %ux%u -> %ux%u (quality %d)\n", rw, rh, ow, oh, quality);
    return 1;
}

static NVSDK_NGX_Resource_VK res(VkImage img, VkImageView view, VkFormat fmt, unsigned w, unsigned h, VkImageAspectFlags aspect, bool rw)
{
    VkImageSubresourceRange sr = {aspect, 0, 1, 0, 1};
    return NVSDK_NGX_Create_ImageView_Resource_VK(view, img, sr, fmt, w, h, rw);
}

/* all images must already be in GENERAL or SHADER_READ layouts as NGX expects (we use GENERAL) */
int hta_dlss_eval(VkCommandBuffer cb, VkImage color, VkImageView color_v, VkFormat color_f, VkImage depth, VkImageView depth_v, VkFormat depth_f,
                  VkImage mv, VkImageView mv_v, VkFormat mv_f, VkImage out, VkImageView out_v, VkFormat out_f, float jx, float jy, int reset,
                  float sharpness)
{
    if (!g_feature) return 0;
    NVSDK_NGX_Resource_VK rc = res(color, color_v, color_f, g_rw, g_rh, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NVSDK_NGX_Resource_VK rd = res(depth, depth_v, depth_f, g_rw, g_rh, VK_IMAGE_ASPECT_DEPTH_BIT, false);
    NVSDK_NGX_Resource_VK rm = res(mv, mv_v, mv_f, g_rw, g_rh, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NVSDK_NGX_Resource_VK ro = res(out, out_v, out_f, g_ow, g_oh, VK_IMAGE_ASPECT_COLOR_BIT, true);
    NVSDK_NGX_VK_DLSS_Eval_Params ep;
    memset(&ep, 0, sizeof ep);
    ep.Feature.pInColor = &rc;
    ep.Feature.pInOutput = &ro;
    ep.Feature.InSharpness = sharpness;
    ep.pInDepth = &rd;
    ep.pInMotionVectors = &rm;
    ep.InJitterOffsetX = jx;
    ep.InJitterOffsetY = jy;
    ep.InRenderSubrectDimensions.Width = g_rw;
    ep.InRenderSubrectDimensions.Height = g_rh;
    ep.InReset = reset;
    static float mvs = getenv("HTA_DLSS_MVSCALE") ? (float)atof(getenv("HTA_DLSS_MVSCALE")) : 1.0f; /* test: 0 / -1 */
    ep.InMVScaleX = mvs;
    ep.InMVScaleY = mvs;
    NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT(cb, g_feature, g_params, &ep);
    if (NVSDK_NGX_FAILED(r)) { static int once; if (!once++) fprintf(stderr, "dlss: evaluate failed (0x%x)\n", (unsigned)r); return 0; }
    return 1;
}

void hta_dlss_shutdown(VkDevice dev)
{
    if (g_feature) NVSDK_NGX_VULKAN_ReleaseFeature(g_feature);
    if (g_params) NVSDK_NGX_VULKAN_DestroyParameters(g_params);
    if (g_ok) NVSDK_NGX_VULKAN_Shutdown1(dev);
    g_feature = nullptr; g_params = nullptr; g_ok = 0;
}
}
