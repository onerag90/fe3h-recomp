// fe3h-dlss.dll (see fe3h_dlss.h): NVIDIA DLSS through the NGX C API of NVIDIA's DLSS SDK. Built on the player's PC
// with the zig compiler shipped with the game (runtime/addons.c), or by the Makefile when the SDK is in
// third_party/DLSS. Only C headers of our own and NVIDIA's NGX headers: no Windows or Vulkan SDK headers (the zig
// shipped with the game has only the few C headers sys.h names; the Vulkan types NGX's headers use are declared below).
#include "sys.h"
#include "fe3h_dlss.h"

// ---- the Vulkan types NVIDIA's headers use (as vulkan_core.h declares them on 64-bit)
typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkCommandBuffer_T *VkCommandBuffer;
typedef struct VkImage_T *VkImage;
typedef struct VkImageView_T *VkImageView;
typedef struct VkBuffer_T *VkBuffer;
typedef int32_t VkFormat;
typedef uint32_t VkFlags;
typedef VkFlags VkImageUsageFlags, VkBufferUsageFlags, VkImageAspectFlags;
typedef struct {
    VkImageAspectFlags aspectMask;
    uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount;
} VkImageSubresourceRange;
typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} VkExtensionProperties;
typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (*PFN_vkGetDeviceProcAddr)(VkDevice, const char *);

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_vk.h"

#define EXPORT __declspec(dllexport)

int ngx_guard_pointers_fix(void);  // (msvc_shim.c)

static struct {
    NVSDK_NGX_Parameter *caps, *params;
    NVSDK_NGX_Handle *feat;
    VkDevice dev;
    void (*log)(const char *);
    const wchar_t *paths[1];
} s;

static int res(NVSDK_NGX_Result r) { return NVSDK_NGX_FAILED(r) ? (int)r : 0; }

EXPORT int fe3h_dlss_api(void) { return FE3H_DLSS_API_VERSION; }
EXPORT const char *fe3h_dlss_sdk(void) { return "310.9.16"; }
EXPORT int fe3h_dlss_guard_fix(void) { return ngx_guard_pointers_fix(); }

EXPORT int fe3h_dlss_required_extensions(unsigned *ni, const char *const **ie, unsigned *nd, const char *const **de) {
    const char **i = NULL, **d = NULL;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_RequiredExtensions(ni, &i, nd, &d);
    *ie = (const char *const *)i;
    *de = (const char *const *)d;
    return res(r);
}

static void ngx_log(const char *m, NVSDK_NGX_Logging_Level l, NVSDK_NGX_Feature f) {
    (void)l; (void)f;
    if (s.log) s.log(m);
}

// NGX with a project id of our own and the custom engine type, as NVIDIA asks of projects without an NVIDIA-issued
// application id; then whether super sampling is available.
EXPORT int fe3h_dlss_init(const Fe3hDlssInit *in, int *available, int *needs_driver) {
    *available = *needs_driver = 0;
    s.log = in->log;
    s.dev = (VkDevice)in->device;
    s.paths[0] = in->dll_dir;
    NVSDK_NGX_FeatureCommonInfo fi;
    memset(&fi, 0, sizeof fi);
    fi.PathListInfo.Path = s.paths;
    fi.PathListInfo.Length = 1;
    fi.LoggingInfo.LoggingCallback = ngx_log;
    fi.LoggingInfo.MinimumLoggingLevel = in->verbose ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_OFF;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID(
        "6f3e2c1a-4b7d-4e8a-9c5f-fe3d0b1a7c42", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", in->data_dir, (VkInstance)in->instance,
        (VkPhysicalDevice)in->physical_device, s.dev, (PFN_vkGetInstanceProcAddr)in->get_instance_proc,
        (PFN_vkGetDeviceProcAddr)in->get_device_proc, &fi, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) return (int)r;
    r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&s.caps);
    if (NVSDK_NGX_FAILED(r) || !s.caps) return NVSDK_NGX_FAILED(r) ? (int)r : -1;
    r = NVSDK_NGX_VULKAN_AllocateParameters(&s.params);
    if (NVSDK_NGX_FAILED(r) || !s.params) return NVSDK_NGX_FAILED(r) ? (int)r : -1;
    NVSDK_NGX_Parameter_GetI(s.caps, NVSDK_NGX_Parameter_SuperSampling_Available, available);
    NVSDK_NGX_Parameter_GetI(s.caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, needs_driver);
    return 0;
}

EXPORT void fe3h_dlss_release(void) {
    if (s.feat) NVSDK_NGX_VULKAN_ReleaseFeature(s.feat);
    s.feat = NULL;
}

EXPORT int fe3h_dlss_create(void *cb, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, int quality, int inverted) {
    if (!s.params) return -1;
    fe3h_dlss_release();
    static const int q[] = {NVSDK_NGX_PerfQuality_Value_DLAA, NVSDK_NGX_PerfQuality_Value_MaxQuality,
                            NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf,
                            NVSDK_NGX_PerfQuality_Value_UltraPerformance};
    if (quality < 0 || quality > 4) return -1;
    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | (inverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
    NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_Parameter_CreationNodeMask, 1);
    NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_Parameter_VisibilityNodeMask, 1);
    NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_Parameter_Width, rw);
    NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_Parameter_Height, rh);
    NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_Parameter_OutWidth, ow);
    NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_Parameter_OutHeight, oh);
    NVSDK_NGX_Parameter_SetI(s.params, NVSDK_NGX_Parameter_PerfQualityValue, q[quality]);
    NVSDK_NGX_Parameter_SetI(s.params, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
    NVSDK_NGX_Parameter_SetI(s.params, NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_CreateFeature1(s.dev, (VkCommandBuffer)cb, NVSDK_NGX_Feature_SuperSampling,
                                                         s.params, &s.feat);
    if (NVSDK_NGX_FAILED(r) || !s.feat) {
        s.feat = NULL;
        return NVSDK_NGX_FAILED(r) ? (int)r : -1;
    }
    return 0;
}

static NVSDK_NGX_Resource_VK image(const Fe3hDlssImage *i, bool rw) {
    NVSDK_NGX_Resource_VK r;
    memset(&r, 0, sizeof r);
    r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    r.ReadWrite = rw;
    r.Resource.ImageViewInfo.ImageView = (VkImageView)(uintptr_t)i->view;
    r.Resource.ImageViewInfo.Image = (VkImage)(uintptr_t)i->image;
    r.Resource.ImageViewInfo.SubresourceRange = (VkImageSubresourceRange){1 /* COLOR */, 0, 1, 0, 1};
    r.Resource.ImageViewInfo.Format = i->format;
    r.Resource.ImageViewInfo.Width = i->width;
    r.Resource.ImageViewInfo.Height = i->height;
    return r;
}

// No bias mask: the UI is not part of the input (the game draws it after).
EXPORT int fe3h_dlss_evaluate(void *cb, const Fe3hDlssEval *e) {
    if (!s.feat) return -1;
    NVSDK_NGX_Resource_VK rc = image(&e->color, false), ro = image(&e->output, true), rd = image(&e->depth, false),
                          rm = image(&e->motion, false);
    NVSDK_NGX_Parameter *p = s.params;
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_Parameter_Color, &rc);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_Parameter_Output, &ro);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_Parameter_Depth, &rd);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_Parameter_MotionVectors, &rm);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, NULL);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_Jitter_Offset_X, e->jitter_x);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_Jitter_Offset_Y, e->jitter_y);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_MV_Scale_X, e->mv_scale_x);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_MV_Scale_Y, e->mv_scale_y);
    NVSDK_NGX_Parameter_SetI(p, NVSDK_NGX_Parameter_Reset, e->reset ? 1 : 0);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_Sharpness, 0.0f);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, e->render_w);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, e->render_h);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, e->frame_ms);
    return res(NVSDK_NGX_VULKAN_EvaluateFeature_C((VkCommandBuffer)cb, s.feat, p, NULL));
}
