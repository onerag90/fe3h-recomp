// fe3h-dlss.dll: the bridge between the game and NVIDIA DLSS. The game itself contains no NVIDIA code; this small
// library is built from fe3h_dlss.c + msvc_shim.c and NVIDIA's NGX library (nvsdk_ngx_d.lib, from NVIDIA's DLSS SDK)
// on the player's own PC, after they accept NVIDIA's licence (runtime/addons.c, "Get NVIDIA DLSS"), or by `make` in
// a checkout that has the SDK (tools/fetch_dlss_sdk.sh). runtime/nvn/vulkan/upscale.c loads it if it is next to the
// exe. Our own interface: plain C types only, no NVIDIA or Vulkan headers needed to use it. Every function returns 0
// on success, else NGX's result code (or -1 for a bad call).
#pragma once
#include <stdint.h>
#include <wchar.h>

#define FE3H_DLSS_API_VERSION 1  // fe3h_dlss_api() must return this (else the library is from another build: unused)

typedef struct {
    uint64_t image, view;  // VkImage, VkImageView
    int32_t format;        // VkFormat
    uint32_t width, height;
} Fe3hDlssImage;

typedef struct {
    void *instance, *physical_device, *device;  // VkInstance, VkPhysicalDevice, VkDevice
    void *get_instance_proc, *get_device_proc;  // vkGetInstanceProcAddr, vkGetDeviceProcAddr
    const wchar_t *dll_dir;                     // where nvngx_dlss.dll is (kept: NGX may keep the pointer)
    const wchar_t *data_dir;                    // NGX's own files (logs, caches)
    void (*log)(const char *line);              // NGX's log lines (NULL: none)
    int verbose;                                // NGX's verbose logging
} Fe3hDlssInit;

enum { FE3H_DLSS_DLAA, FE3H_DLSS_QUALITY, FE3H_DLSS_BALANCED, FE3H_DLSS_PERFORMANCE, FE3H_DLSS_ULTRA_PERFORMANCE };

typedef struct {
    Fe3hDlssImage color, output, depth, motion;
    float jitter_x, jitter_y;  // in render pixels
    float mv_scale_x, mv_scale_y;
    uint32_t render_w, render_h;
    int reset;
    float frame_ms;
} Fe3hDlssEval;

// The exported functions (fe3h-dlss.dll), as the game looks them up
typedef int (*Fe3hDlssApiFn)(void);
typedef const char *(*Fe3hDlssSdkFn)(void);  // the DLSS SDK it was built with ("310.9.16")
typedef int (*Fe3hDlssGuardFixFn)(void);     // msvc_shim.c ngx_guard_pointers_fix: call before anything else
typedef int (*Fe3hDlssRequiredExtensionsFn)(unsigned *n_instance, const char *const **instance, unsigned *n_device,
                                            const char *const **device);
typedef int (*Fe3hDlssInitFn)(const Fe3hDlssInit *in, int *available, int *needs_newer_driver);
typedef int (*Fe3hDlssCreateFn)(void *command_buffer, uint32_t render_w, uint32_t render_h, uint32_t out_w,
                                uint32_t out_h, int quality, int inverted_depth);
typedef int (*Fe3hDlssEvaluateFn)(void *command_buffer, const Fe3hDlssEval *e);
typedef void (*Fe3hDlssReleaseFn)(void);  // the feature (the caller waits for the GPU first)
