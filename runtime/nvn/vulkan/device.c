// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../paths.h"
#include "../../platform.h"
#include "../../settings.h"
#include "../../ui/menu.h"
#include "../../ui/window_output.h"
#include "vk.h"
#include "../../debug/fe3h_debug.h"
#ifdef _WIN32
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif
#include "upscale.h"
#include "../output_scale.h"
#include "../renderer.h"

VkG g_vk;
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;
static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name);
#ifdef _WIN32
static bool surface_caps2_enabled;
static PFN_vkGetPhysicalDeviceSurfacePresentModes2EXT borderless_present_modes;
#endif

static bool extension_enabled(const char *const *list, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(list[i], name)) return true;
    return false;
}

static bool append_xess_extensions(const char **ext, uint32_t *count, const char *const *required, uint32_t n,
                                   VkExtensionProperties *available, uint32_t na) {
    uint32_t end = *count;
    for (uint32_t i = 0; i < n; i++) {
        const char *name = required[i];
        if (extension_enabled(ext, end, name)) continue;
        if (!has_ext(available, na, name)) {
            LOG("[xess] required Vulkan extension %s missing\n", name);
            ups_xess_reject("XeSS Vulkan extension is missing");
            return false;
        }
        ext[end++] = name;
    }
    *count = end;
    return true;
}

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    static int n;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && n++ < 500) LOG("[vk] %s\n", d->pMessage);
    return VK_FALSE;
}

// LARECOMP_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static void create_instance(void) {
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    uint32_t na = 0;
    VK_CHECK(vkEnumerateInstanceExtensionProperties(NULL, &na, NULL));
    VkExtensionProperties *ia = calloc(na ? na : 1, sizeof *ia);
    const char **ext = calloc((size_t)n_sdl + na + 1, sizeof *ext);
    if (!ia || !ext) FATAL("Vulkan instance extension allocation failed\n");
    VK_CHECK(vkEnumerateInstanceExtensionProperties(NULL, &na, ia));
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl; i++) ext[n_ext++] = sdl_ext[i];
#ifdef _WIN32
    if (!extension_enabled(ext, n_ext, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&
        has_ext(ia, na, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME))
        ext[n_ext++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
#endif
    {   // what NVIDIA DLSS needs (upscale.c; none without an NVIDIA driver), when the driver has it
        const char *ue[32];
        int nu = ups_instance_extensions(ue, 32);
        for (int i = 0; i < nu; i++)
            if (!extension_enabled(ext, n_ext, ue[i]) && has_ext(ia, na, ue[i])) ext[n_ext++] = ue[i];
    }
    bool validate = getenv("LARECOMP_VK_VALIDATION") != NULL;
    bool debug_ext = validate && !extension_enabled(ext, n_ext, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (debug_ext) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "LARecomp",
                             .pEngineName = "LARecomp", .apiVersion = VK_API_VERSION_1_3};
    uint32_t base_count = n_ext, xess_count = 0, xess_api = 0;
    const char *const *xess_ext = NULL;
    bool xess = ups_xess_instance_requirements(&xess_ext, &xess_count, &xess_api);
    if (xess && xess_api > app.apiVersion) {
        uint32_t loader_api = 0;
        if (vkEnumerateInstanceVersion(&loader_api) != VK_SUCCESS || loader_api < xess_api) {
            ups_xess_reject("Vulkan loader version is too old for XeSS");
            xess = false;
        }
    }
    if (xess) xess = append_xess_extensions(ext, &n_ext, xess_ext, xess_count, ia, na);
    if (xess && xess_api > app.apiVersion) app.apiVersion = xess_api;
    free(ia);
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    VkResult r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    if (r == VK_ERROR_LAYER_NOT_PRESENT && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        validate = false;
        if (debug_ext && !(xess && extension_enabled(xess_ext, xess_count, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))) {
            memmove(ext + base_count - 1, ext + base_count, (ci.enabledExtensionCount - base_count) * sizeof *ext);
            base_count--;
            ci.enabledExtensionCount--;
        }
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS && xess) {
        LOG("[xess] vkCreateInstance returned %d, retrying baseline\n", r);
        ups_xess_reject("Vulkan instance creation with XeSS failed");
        ci.enabledExtensionCount = base_count;
        app.apiVersion = VK_API_VERSION_1_3;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        if (debug_ext) ci.enabledExtensionCount--;
        validate = false;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
#ifdef _WIN32
    surface_caps2_enabled = extension_enabled(ext, ci.enabledExtensionCount, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
#endif
    free(ext);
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

// The guest heap in chunks imported as the game uses them, instead of one import of all of it (exec.c gc_*)? On
// Mesa's AMD driver (RADV: Steam Deck, Linux; also under Proton, which passes it through) an imported host pointer is
// a userptr buffer, and amdgpu checks every page of it again at each submission that uses it: one 3.2 GB import cost
// a Deck ~22 ms a submission, ~10 fps even on the title screen. AMD's Windows driver on integrated GPUs accepts one
// import of the whole heap and then faults on it (LAS Recomp 8e5bb83). Chunks need buffer device addresses (the
// shaders' chunk table). LARECOMP_VK_GMEM_LAZY=1 / =0 forces them on / off (=1: to test the path on any GPU).
static bool gmem_lazy_wanted(bool bda) {
    if (!g_vk.host_import || getenv("LARECOMP_VK_NO_GMEM")) return false;
    const char *e = getenv("LARECOMP_VK_GMEM_LAZY");
    bool want;
    if (e && *e) want = atoi(e) != 0;
    else if (g_vk.props.vendorID != 0x1002) want = false;
    else if (g_vk.radv) want = true;
#ifdef _WIN32
    else want = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
#else
    else want = false;
#endif
    if (want && !bda) {
        LOG("[vk] guest heap: no buffer device addresses, so one import instead of chunks\n");
        return false;
    }
    return want;
}

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Discrete GPU first (LARECOMP_GPU=<index> picks one), needs Vulkan 1.3 and a queue that can present.
static void pick_device(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    if (!n) FATAL("no Vulkan device\n");
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
    int want = getenv("LARECOMP_GPU") ? atoi(getenv("LARECOMP_GPU")) : -1, best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if ((int)i == want) score = 100;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) FATAL("no Vulkan 1.3 device\n");
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) { g_vk.qfam = i; break; }
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) FATAL("no graphics+present queue\n");
    LOG("[vk] using %s\n", g_vk.props.deviceName);
}

static bool g_fault_ext;

// LARECOMP_VK_SHADER_STATS=1: each pipeline's statistics from the driver (VK_KHR_pipeline_executable_properties), for
// tuning shaders: registers, spills and the like, as the driver names them. Upstream LAS Recomp e14dc7a.
bool g_vk_shader_stats;
void vk_pipeline_stats(VkPipeline p, const char *label) {
    PFN_vkGetPipelineExecutablePropertiesKHR props =
        (PFN_vkGetPipelineExecutablePropertiesKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetPipelineExecutablePropertiesKHR");
    PFN_vkGetPipelineExecutableStatisticsKHR stats =
        (PFN_vkGetPipelineExecutableStatisticsKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetPipelineExecutableStatisticsKHR");
    if (!props || !stats) return;
    VkPipelineInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = p};
    VkPipelineExecutablePropertiesKHR ep[8];
    uint32_t ne = 8;
    for (uint32_t i = 0; i < ne; i++)
        ep[i] = (VkPipelineExecutablePropertiesKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR};
    if (props(g_vk.dev, &pi, &ne, ep) < 0) return;
    for (uint32_t e = 0; e < ne; e++) {
        VkPipelineExecutableInfoKHR ei = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = p,
                                          .executableIndex = e};
        VkPipelineExecutableStatisticKHR st[32];
        uint32_t ns = 32;
        for (uint32_t i = 0; i < ns; i++)
            st[i] = (VkPipelineExecutableStatisticKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR};
        if (stats(g_vk.dev, &ei, &ns, st) < 0) continue;
        char line[1024];
        int l = snprintf(line, sizeof line, "[stats] %s | %s:", label, ep[e].name);
        for (uint32_t i = 0; i < ns && l < (int)sizeof line - 48; i++) {
            switch (st[i].format) {
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
                l += snprintf(line + l, sizeof line - l, " %s=%u", st[i].name, st[i].value.b32); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
                l += snprintf(line + l, sizeof line - l, " %s=%lld", st[i].name, (long long)st[i].value.i64); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
                l += snprintf(line + l, sizeof line - l, " %s=%llu", st[i].name, (unsigned long long)st[i].value.u64); break;
            default: l += snprintf(line + l, sizeof line - l, " %s=%.3f", st[i].name, st[i].value.f64);
            }
        }
        LOG("%s\n", line);
    }
}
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

// Each memory heap: its size, the driver's budget for this process (smaller when other programs hold that memory),
// this process's use and the part we allocated through VMA. Logged at start, a minute in and every 10 minutes after,
// and when an allocation fails. (Upstream LAS Recomp da0bd09 / c8501c7, their issue #45: out of device memory on a
// 6 GB GTX 1060 - our own use, or other programs'?)
void vk_log_memory(const char *why) {
    if (!g_vk.vma) return;
    const VkPhysicalDeviceMemoryProperties *mp;
    vmaGetMemoryProperties(g_vk.vma, &mp);
    VmaBudget b[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(g_vk.vma, b);
    for (uint32_t i = 0; i < mp->memoryHeapCount; i++)
        LOG("[vk] memory (%s) heap %u %s: %llu MB, budget %llu MB, in use %llu MB, ours %llu MB in %u allocations\n", why,
            i, mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "device-local" : "system",
            (unsigned long long)(mp->memoryHeaps[i].size >> 20), (unsigned long long)(b[i].budget >> 20),
            (unsigned long long)(b[i].usage >> 20), (unsigned long long)(b[i].statistics.allocationBytes >> 20),
            b[i].statistics.allocationCount);
}

// ---- pipeline cache file (cache/vk_pipelines.bin)
static size_t pcache_saved;  // bytes of the last save (or load)
// One file per device setup: with pipeline libraries on (LARECOMP_VK_GPL) the device has other extensions and
// features, and on an RX 9070 (driver 26.11.2) a pipeline cache filled that way, loaded without them, made the
// start screen draw black and the game fault the GPU (and every later save carried it on).
static const char *pcache_path(bool tmp) {
    if (g_vk.gpl) return tmp ? "cache/vk_pipelines-gpl.bin.tmp" : "cache/vk_pipelines-gpl.bin";
    return tmp ? "cache/vk_pipelines.bin.tmp" : "cache/vk_pipelines.bin";
}
void vk_pipeline_cache_save(void);
static void *pipeline_cache_saver(void *a) {  // every 3 minutes, when it changed
    (void)a;
    for (;;) {
        SDL_Delay(180000);
        vk_pipeline_cache_save();
    }
    return NULL;
}

static void create_device(void) {
    uint32_t ne = 0;
    VK_CHECK(vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL));
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    const char **ext = calloc((size_t)ne + 1, sizeof *ext);
    if (!ep || !ext) FATAL("Vulkan device extension allocation failed\n");
    VK_CHECK(vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep));
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#ifdef _WIN32
    borderless_present_modes = NULL;
    if (surface_caps2_enabled && has_ext(ep, ne, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME)) {
        borderless_present_modes = (PFN_vkGetPhysicalDeviceSurfacePresentModes2EXT)
            vkGetInstanceProcAddr(g_vk.inst, "vkGetPhysicalDeviceSurfacePresentModes2EXT");
        if (borderless_present_modes) ext[n_ext++] = VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME;
    }
#endif
    // (the output-resolution UI's one-pass depth / stencil copy, upscale.c: enabled wherever offered, since the menu can
    // turn that UI on during a session; an enabled extension changes nothing by itself)
    bool stencil_export = has_ext(ep, ne, VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    if (stencil_export) ext[n_ext++] = VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME;
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    bool budget = has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);  // (real per-heap budgets: vk_log_memory, the ring)
    if (budget) ext[n_ext++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    bool dbc_ext = has_ext(ep, ne, VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME);
    g_fault_ext = fault;
    const char *sse = getenv("LARECOMP_VK_SHADER_STATS");
    bool pexec_ext = sse && atoi(sse) && has_ext(ep, ne, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
    if (sse && atoi(sse) && !pexec_ext) LOG("[vk] LARECOMP_VK_SHADER_STATS: this driver offers no pipeline statistics\n");

    // features the backend relies on (all present on current desktop drivers)
    VkPhysicalDeviceDepthBiasControlFeaturesEXT dbc_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features f12_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                 .pNext = dbc_ext ? &dbc_have : NULL};
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12_have};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
    {   // which driver: Mesa's RADV is told by its driver ID (a Steam Deck under one Proton reported "AMD VANGOGH",
        // under another "AMD Custom GPU 0932 (RADV VANGOGH)")
        VkPhysicalDeviceDriverProperties dp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 pp2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &pp2);
        g_vk.radv = dp.driverID == VK_DRIVER_ID_MESA_RADV || strstr(g_vk.props.deviceName, "RADV");
        LOG("[vk] driver: %s %s%s\n", dp.driverName, dp.driverInfo, g_vk.radv ? " (RADV)" : "");
        {   // Use unpackHalf2x16 by default only on AMD's native Windows driver; LARECOMP_H2F=hw|fscs|soft overrides.
            bool hw_default = false;
#ifdef _WIN32
            hw_default = dp.driverID == VK_DRIVER_ID_AMD_PROPRIETARY && !plat_wine_version();
#endif
            const char *h2f = getenv("LARECOMP_H2F");
            bool override = true;
            if (h2f && !strcmp(h2f, "hw")) maxwell_glsl_hw_h2f = MAXWELL_H2F_HW;
            else if (h2f && !strcmp(h2f, "fscs")) maxwell_glsl_hw_h2f = MAXWELL_H2F_FSCS;
            else if (h2f && !strcmp(h2f, "soft")) maxwell_glsl_hw_h2f = MAXWELL_H2F_SOFT;
            else {
                override = false;
                maxwell_glsl_hw_h2f = hw_default ? MAXWELL_H2F_HW : MAXWELL_H2F_SOFT;
                if (h2f && *h2f) LOG("[vk] unknown LARECOMP_H2F=%s (expected hw, fscs, or soft); using default\n", h2f);
            }
            const char *desc = maxwell_glsl_hw_h2f == MAXWELL_H2F_HW     ? "hardware (unpackHalf2x16)"
                               : maxwell_glsl_hw_h2f == MAXWELL_H2F_FSCS ? "hardware in fragment/compute, software in vertex"
                                                                         : "software (integer)";
            LOG("[vk] half -> float: %s%s\n", desc, override ? " (LARECOMP_H2F)" : "");
        }
#ifdef _WIN32
        g_vk.cs_tested = (dp.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY || dp.driverID == VK_DRIVER_ID_AMD_PROPRIETARY) &&
                         !plat_wine_version();
#endif
    }
    g_vk.gmem_lazy = gmem_lazy_wanted(f12_have.bufferDeviceAddress);
    // Depth bias in 24-bit units on float depth (DEPTH24 formats stand in as D32 on AMD): the constant term of a float
    // depth format scales with the depth's exponent, far smaller than 2^-24 - Three Houses' outlines, pushed back by
    // bias, came through thin geometry (cloaks) as black shards
    g_vk.bias_unorm = dbc_ext && dbc_have.depthBiasControl && dbc_have.leastRepresentableValueForceUnormRepresentation;
    g_vk.bias_exact = g_vk.bias_unorm && dbc_have.depthBiasExact;
    if (g_vk.bias_unorm) ext[n_ext++] = VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME;
    {   // NVIDIA DLSS's (upscale.c: those the driver lists as needed and the device has)
        const char *ue[32];
        int nu = ups_device_extensions(g_vk.phys, ue, 32);
        for (int i = 0; i < nu; i++)
            if (!extension_enabled(ext, n_ext, ue[i])) ext[n_ext++] = ue[i];
    }
    LOG("[vk] depth bias control: %s%s\n", g_vk.bias_unorm ? "yes" : "no", g_vk.bias_exact ? " (exact)" : "");
    // (test) LARECOMP_VK_GPL=1 / 2: pipeline libraries enabled (exec.c), only where they link fast; chained into the
    // device's features below
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, .graphicsPipelineLibrary = VK_TRUE};
    bool radv_color_write_mask = false;
    {   // ways around building a whole pipeline per render state, for the first-run
        // stutter work: pipeline libraries (shader stages compiled once, linked per state), shader objects, and
        // extended dynamic state 3 (blend and write-mask state set at draw time: fewer pipelines per program)
        bool gpl_ext = has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                       has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        bool so_ext = has_ext(ep, ne, VK_EXT_SHADER_OBJECT_EXTENSION_NAME);
        bool eds3_ext = has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplf = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
        VkPhysicalDeviceShaderObjectFeaturesEXT sof = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT};
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT e3f = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
        void *fchain = NULL;
        if (gpl_ext) { gplf.pNext = fchain; fchain = &gplf; }
        if (so_ext) { sof.pNext = fchain; fchain = &sof; }
        if (eds3_ext) { e3f.pNext = fchain; fchain = &e3f; }
        VkPhysicalDeviceFeatures2 lf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fchain};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &lf);
        radv_color_write_mask = g_vk.radv && eds3_ext && e3f.extendedDynamicState3ColorWriteMask;
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gplp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 lp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = gpl_ext ? &gplp : NULL};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &lp);
        bool gpl = gpl_ext && gplf.graphicsPipelineLibrary;
        LOG("[vk] pipeline libraries: %s%s%s; shader objects: %s; dynamic blend / write mask (EDS3): %s\n",
            gpl ? "yes" : "no", gpl ? (gplp.graphicsPipelineLibraryFastLinking ? ", fast linking" : ", no fast linking") : "",
            gpl && gplp.graphicsPipelineLibraryIndependentInterpolationDecoration ? ", independent interpolation" : "",
            so_ext && sof.shaderObject ? "yes" : "no",
            eds3_ext && e3f.extendedDynamicState3ColorBlendEnable && e3f.extendedDynamicState3ColorBlendEquation &&
                    e3f.extendedDynamicState3ColorWriteMask
                ? "yes"
                : "no");
        const char *ge = getenv("LARECOMP_VK_GPL");
        int want = ge && *ge ? atoi(ge) : 0;
        if (want == 1 || want == 2) {
            // (independent interpolation: the vertex and fragment libraries are compiled apart, and the translated
            // vertex shaders don't repeat their fragment shaders' flat / noperspective decorations)
            if (gpl && gplp.graphicsPipelineLibraryFastLinking && gplp.graphicsPipelineLibraryIndependentInterpolationDecoration) {
                g_vk.gpl = want;
                // (ext holds one slot per offered extension: never one twice)
                if (!extension_enabled(ext, n_ext, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME))
                    ext[n_ext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
                if (!extension_enabled(ext, n_ext, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME))
                    ext[n_ext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
                LOG("[vk] pipeline libraries on (LARECOMP_VK_GPL=%d): new pipelines are linked%s\n", want,
                    want == 1 ? ", then replaced by a full build in the background"
                              : " only (no full builds this session; the next one's prewarm builds them in full)");
            } else LOG("[vk] LARECOMP_VK_GPL=%d ignored: this GPU / driver lacks pipeline libraries with fast linking and "
                       "independent interpolation\n", want);
        }
    }
    VkPhysicalDeviceDepthBiasControlFeaturesEXT dbc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT,
                                                       .depthBiasControl = VK_TRUE,
                                                       .leastRepresentableValueForceUnormRepresentation = VK_TRUE,
                                                       .depthBiasExact = g_vk.bias_exact};
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    {   // 32-lane subgroups for compute: guest shaders use warp-sized ballots / lane ids / shuffles (an AMD wave64 would
        // split one warp's work across bits the 32-bit ballot results cannot hold)
        VkPhysicalDeviceVulkan13Features q13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 qf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q13};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &qf);
        VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceVulkan11Properties p11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = &p13};
        VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p11};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &pp);
        g_vk.cs_subgroup32 = q13.subgroupSizeControl && p13.minSubgroupSize <= 32 && p13.maxSubgroupSize >= 32 &&
                             (p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) && !getenv("LARECOMP_NO_SUBGROUP32");
        extern bool maxwell_glsl_warp64;  // (no 32-lane compute: each half of a 64-lane subgroup plays a warp)
        maxwell_glsl_warp64 = !g_vk.cs_subgroup32 && p11.subgroupSize > 32 && !getenv("LARECOMP_NO_WARP64");
        const char *scf = getenv("LARECOMP_SCF"), *scf_only = getenv("LARECOMP_SCF_ONLY");  // (maxwell/scf.h)
        // On by default: structured code let the battle lighting shader run in ~1.8 ms instead of ~3.05 on an RX 9070
        // (its jump-table form keeps a branch stack in a dynamically indexed array). LARECOMP_SCF=0: the jump table.
        maxwell_scf = !(scf && !atoi(scf)) || scf_only;
        for (const char *q = scf_only; q && *q && maxwell_scf_nonly < 16;) {
            maxwell_scf_only[maxwell_scf_nonly++] = strtoull(q, (char **)&q, 16);
            while (*q == ',' || *q == ' ') q++;
        }
        {   // (test) LARECOMP_YDIR=0: SR_Y_DIRECTION always -1, as before 0.1.6 (the battle maps' paths disappear again)
            const char *yd = getenv("LARECOMP_YDIR");
            if (yd && *yd && !atoi(yd)) { maxwell_ydir_fix = false; LOG("[shader] y direction always -1 (LARECOMP_YDIR=0)\n"); }
        }
        {   // (diagnostic) LARECOMP_AUDIT=1: list the shaders that use direction-sensitive operations (translate.c Ctx.audit)
            const char *au = getenv("LARECOMP_AUDIT");
            if (au && *au && atoi(au)) {
                maxwell_audit = true;
                LOG("[audit] on: direction-sensitive shader operations are listed (run with LARECOMP_VK_NO_XLAT_CACHE=1 so every shader is translated)\n");
            }
        }
        const char *ns = getenv("LARECOMP_NAN_SCRUB");  // (diagnostic) "1" / "all", or <hash>[,<hash>...]
        if (ns && *ns && strcmp(ns, "0")) {
            maxwell_nan_scrub = true;
            if (strcmp(ns, "1") && strcmp(ns, "all") && strcmp(ns, "find"))
                for (const char *q = ns; *q && maxwell_nan_nonly < 16;) {
                    maxwell_nan_only[maxwell_nan_nonly++] = strtoull(q, (char **)&q, 16);
                    while (*q == ',' || *q == ' ') q++;
                }
            maxwell_nan_find = !strcmp(ns, "find");  // (every shader, and each reports: exec.c vk_nan_report)
            if (maxwell_nan_find) maxwell_nan_nonly = 0;
            LOG("[nan] fragment shaders write 0 for NaN / infinity: %s%s\n", maxwell_nan_nonly ? "listed shaders" : "every shader",
                maxwell_nan_find ? ", and name themselves when they do" : "");
        }
        const char *stats = getenv("LARECOMP_SHADER_STATS");  // (maxwell/shader.h): "all" or <hash>[,<hash>...]
        if (stats && !strcmp(stats, "all")) maxwell_stats_all = true;
        for (const char *q = maxwell_stats_all ? NULL : stats; q && *q && maxwell_stats_nonly < 16;) {
            const char *start = q;
            uint64_t hv = strtoull(q, (char **)&q, 16);
            if (q == start) break;  // (not a hash)
            maxwell_stats_only[maxwell_stats_nonly++] = hv;
            while (*q == ',' || *q == ' ') q++;
        }
        if (maxwell_scf) LOG("[scf] structured control flow on (%s)\n", maxwell_scf_nonly ? "listed shaders" : "every shader");
        {   // LARECOMP_SCF_BAR=1 / 0: compute shaders with barriers can be structured too (maxwell/scf.h scf_bar). On by
            // default where it's tested (cs_tested); so is SCF_BRX below
            extern bool scf_bar;
            const char *sb = getenv("LARECOMP_SCF_BAR");
            scf_bar = maxwell_scf && (sb && *sb ? atoi(sb) != 0 : g_vk.cs_tested);
            if (scf_bar) LOG("[scf] barriers: structured where every lane reaches them together (LARECOMP_SCF_BAR=0: off)\n");
        }
        {   // LARECOMP_SCF_BRX=1 / 0: programs with BRX jump tables can be structured too (maxwell/scf.h scf_brx)
            // LARECOMP_SCF_BRX=<hash>[,<hash>...]: only those shaders (finding which one goes wrong)
            extern bool scf_brx;
            extern uint64_t scf_brx_only[16];
            extern int scf_brx_nonly;
            const char *sx = getenv("LARECOMP_SCF_BRX");
            bool list = sx && strlen(sx) > 2;
            scf_brx = maxwell_scf && (sx && *sx ? list || atoi(sx) != 0 : g_vk.cs_tested);
            for (const char *q = list ? sx : NULL; q && *q && scf_brx_nonly < 16;) {
                const char *start = q;
                uint64_t hv = strtoull(q, (char **)&q, 16);
                if (q == start) break;
                scf_brx_only[scf_brx_nonly++] = hv;
                while (*q == ',' || *q == ' ') q++;
            }
            if (scf_brx) LOG("[scf] BRX: structured where its jump table was read, in %s (LARECOMP_SCF_BRX=0: off)\n",
                             scf_brx_nonly ? "the listed shaders" : "every shader");
        }
        {   // (test) LARECOMP_SCF_DUP=1: code reached with different flow stacks (a subroutine called from two places)
            // is copied instead of keeping the switch loop (maxwell/scf.h scf_dup)
            extern bool scf_dup;
            const char *sd = getenv("LARECOMP_SCF_DUP");
            scf_dup = maxwell_scf && sd && atoi(sd) != 0;
            if (scf_dup) LOG("[scf] copies: code reached with different flow stacks is copied (LARECOMP_SCF_DUP=1)\n");
        }
        LOG("[vk] subgroups: %u lanes (%u..%u)%s\n", p11.subgroupSize, p13.minSubgroupSize, p13.maxSubgroupSize,
            g_vk.cs_subgroup32 ? ", compute at 32" : maxwell_glsl_warp64 ? ", compute as two 32-lane warps per subgroup" : "");
    }
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .subgroupSizeControl = g_vk.cs_subgroup32,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE,
                                            .shaderDemoteToHelperInvocation = VK_TRUE, .shaderTerminateInvocation = VK_TRUE,
                                            .maintenance4 = VK_TRUE,
                                            .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .timelineSemaphore = VK_TRUE, .shaderInt8 = VK_TRUE, .samplerMirrorClampToEdge = VK_TRUE,
                                            .uniformAndStorageBuffer8BitAccess = VK_TRUE, .storageBuffer8BitAccess = VK_TRUE,
                                            .scalarBlockLayout = VK_TRUE, .bufferDeviceAddress = g_vk.gmem_lazy, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .storageBuffer16BitAccess = VK_TRUE, .pNext = &f12};
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE,
                                           .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&ff : (void *)&f11};
    if (g_vk.bias_unorm) { dbc.pNext = f.pNext; f.pNext = &dbc; }
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT color_write_mask = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
        .extendedDynamicState3ColorWriteMask = VK_TRUE};
    if (g_vk.gpl) { gpl_on.pNext = f.pNext; f.pNext = &gpl_on; }
    else if (radv_color_write_mask) {
        // Mesa 26.3.1 RADV can use a fragment shader epilog for dynamic depth before its cache is initialized (#48).
        // Enabling this feature initializes the cache when pipeline libraries are off.
        if (!extension_enabled(ext, n_ext, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME))
            ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
        color_write_mask.pNext = f.pNext;
        f.pNext = &color_write_mask;
    }
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    g_vk.sampler_anisotropy = h->samplerAnisotropy == VK_TRUE;
    b->textureCompressionBC = h->textureCompressionBC;
    b->shaderInt64 = h->shaderInt64;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    g_vk.depth_clamp = h->depthClamp == VK_TRUE;
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    b->shaderClipDistance = h->shaderClipDistance;
    b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;  // (SUST: compute image stores)
    g_vk.storage_images = h->shaderStorageImageWriteWithoutFormat;
    if (!g_vk.storage_images) LOG("[vk] warning: no shaderStorageImageWriteWithoutFormat (compute image stores skipped)\n");
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
#if defined(__linux__) && defined(FSR3_NATIVE_LINUX)
    // Native MIT AMD FSR 3.1.6 (Vulkan): check required features and storage/sampled format features before enabling them.
    {
        bool fsr3_ok = h->shaderStorageImageExtendedFormats == VK_TRUE &&
                       h->shaderStorageImageWriteWithoutFormat == VK_TRUE;
        const char *fsr3_why = fsr3_ok ? NULL
                                       : !h->shaderStorageImageExtendedFormats
                                           ? "missing shaderStorageImageExtendedFormats"
                                           : "missing shaderStorageImageWriteWithoutFormat";
        if (fsr3_ok && f12_have.shaderFloat16 && !h->shaderInt16) {
            fsr3_ok = false;
            fsr3_why = "shaderFloat16 without shaderInt16";
        }
        if (fsr3_ok) {
            enum {
                FSR3_UAV_LIN = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT,
                FSR3_UAV_ATOMIC = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT |
                                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
            };
            static const struct { VkFormat fmt; VkFormatFeatureFlags req; } fsr3_fmts[] = {
                {VK_FORMAT_R16G16B16A16_UNORM,  VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT},
                {VK_FORMAT_R16G16B16A16_SFLOAT, FSR3_UAV_LIN},
                {VK_FORMAT_R16G16_SFLOAT,       FSR3_UAV_LIN},
                {VK_FORMAT_R16_SFLOAT,          FSR3_UAV_LIN},
                {VK_FORMAT_R32_SFLOAT,          FSR3_UAV_LIN},
                {VK_FORMAT_R8_UNORM,            FSR3_UAV_LIN},
                {VK_FORMAT_R8G8B8A8_UNORM,      FSR3_UAV_LIN},
                {VK_FORMAT_R32_UINT,            FSR3_UAV_ATOMIC},
                {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
                {VK_FORMAT_R16_SNORM,           VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT},
                {VK_FORMAT_R32G32_SFLOAT,       VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
            };
            for (size_t i = 0; i < sizeof fsr3_fmts / sizeof fsr3_fmts[0]; i++) {
                VkFormatProperties fp;
                vkGetPhysicalDeviceFormatProperties(g_vk.phys, fsr3_fmts[i].fmt, &fp);
                if ((fp.optimalTilingFeatures & fsr3_fmts[i].req) != fsr3_fmts[i].req) {
                    fsr3_ok = false;
                    fsr3_why = "missing required storage or linear-sampled format support";
                    break;
                }
            }
        }
        g_vk.native_fsr3_supported = fsr3_ok;
        if (fsr3_ok) {
            f12.shaderFloat16 = f12_have.shaderFloat16;
            b->shaderInt16 = h->shaderInt16;
            b->shaderStorageImageExtendedFormats = VK_TRUE;
        } else {
            LOG("[fsr] native AMD FSR 3 disabled on this Vulkan device: %s\n", fsr3_why);
        }
    }
#endif
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pexec = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, .pipelineExecutableInfo = VK_TRUE};
    if (pexec_ext) {
        pexec.pNext = f.pNext, f.pNext = &pexec;
        ext[n_ext++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
        g_vk_shader_stats = true;
        LOG("[vk] shader statistics on (LARECOMP_VK_SHADER_STATS): one [stats] line per pipeline stage, pipelines not cached\n");
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
                                  .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    uint32_t xess_count = 0;
    const char *const *xess_ext = NULL;
    VkPhysicalDeviceFeatures2 base_f = f;
    VkPhysicalDeviceVulkan12Features base_f12 = f12;
    VkPhysicalDeviceVulkan13Features base_f13 = f13;
    bool xess = ups_xess_device_requirements(&xess_ext, &xess_count);
    if (xess) xess = append_xess_extensions(ext, &n_ext, xess_ext, xess_count, ep, ne);
    free(ep);
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT md = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT,
    };
    if (xess) {
        bool mutable_ext = extension_enabled(ext, n_ext, VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME) ||
                           extension_enabled(ext, n_ext, VK_VALVE_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME);
        xess = ups_xess_device_features(&f, &f12, &f13, &md, mutable_ext);
    }
    VkResult result = VK_SUCCESS;
    if (xess) {
        VkDeviceCreateInfo xdi = di;
        xdi.enabledExtensionCount = n_ext;
        result = vkCreateDevice(g_vk.phys, &xdi, NULL, &g_vk.dev);
        if (result == VK_SUCCESS) ups_xess_device_ready();
        else {
            LOG("[xess] vkCreateDevice returned %d, retrying baseline\n", result);
            ups_xess_reject("Vulkan device creation with XeSS failed");
        }
    }
    if (!xess || result != VK_SUCCESS) {
        f = base_f;
        f12 = base_f12;
        f13 = base_f13;
        VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
    }
    if (!g_vk.gpl && radv_color_write_mask)
        LOG("[vk] RADV: colour write mask feature on (#48 workaround)\n");
    free(ext);
    g_vk.shader_stencil_export = stencil_export;
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    {   // keep 32-bit denormals in translated shaders where the GPU can (maxwell/shader.h maxwell_glsl_denorm_preserve)
        extern bool maxwell_glsl_denorm_preserve;
        VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        maxwell_glsl_denorm_preserve = p12.shaderDenormPreserveFloat32 && !getenv("LARECOMP_NO_DENORM_PRESERVE");
        LOG("[vk] fp32 denormals: %s%s\n", p12.shaderDenormPreserveFloat32 ? "can preserve" : "flushed (no DenormPreserve)",
            maxwell_glsl_denorm_preserve ? ", preserving" : "");
        // NaN / infinity in float render targets: written to 0 by default where fp32 denormals are flushed. On an RTX 3050
        // Ti four fragment shaders (G-buffer and character ones: 991d1be5df7b0f7f, 375c569be8fa4586, bb0d7676c3a9cd19,
        // d97d07b9bf52f796) wrote some, which the game's blurs spread into black squares over characters; AMD GPUs, which
        // keep denormals, never showed them. LARECOMP_NAN_SCRUB=0: off; =1: everywhere (see the switch above).
        if (!getenv("LARECOMP_NAN_SCRUB") && !maxwell_glsl_denorm_preserve) {
            maxwell_nan_scrub = true;
            LOG("[nan] fragment shaders write 0 for NaN / infinity (default: fp32 denormals are flushed here)\n");
        }
    }
    if (g_vk.bias_unorm) {
        g_vk.set_bias2 = (PFN_vkCmdSetDepthBias2EXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetDepthBias2EXT");
        if (!g_vk.set_bias2) g_vk.bias_unorm = false;
    }

    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = VK_API_VERSION_1_3,
                                 .flags = (g_vk.gmem_lazy ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT : 0) |
                                          (budget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0)};
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));
    vk_log_memory("start");

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    // pipeline cache: cache/vk_pipelines.bin, or vk_pipelines-gpl.bin (written by vk_pipeline_cache_save).
    // LARECOMP_VK_PIPELINE_CACHE=0 (test): start with an empty one, for a cold run without renaming the cache folder;
    // the saved one is written over as usual. Upstream LAS Recomp 164b5b5.
    size_t sz = 0;
    void *data = NULL;
    const char *pce = getenv("LARECOMP_VK_PIPELINE_CACHE");
    bool pc_load = !(pce && !atoi(pce));
    if (!pc_load) LOG("[vk] pipeline cache: starting empty (LARECOMP_VK_PIPELINE_CACHE=0)\n");
    FILE *fp = pc_load ? fopen(pcache_path(false), "rb") : NULL;
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(sz);
        if (fread(data, 1, sz, fp) != sz) sz = 0;
        fclose(fp);
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
        LOG("[vk] pipeline cache: the saved one wasn't accepted (another driver?): starting a new one\n");
    } else if (sz) {
        LOG("[vk] pipeline cache: loaded %zu bytes\n", sz);
    }
    free(data);
    pcache_saved = pc.initialDataSize;
    pthread_t t;  // (kept every few minutes while it grows, not only at a clean exit: a crash used to lose a session's)
    if (!pthread_create(&t, NULL, pipeline_cache_saver, NULL)) pthread_detach(t);
}

// Saved when it changed (temp file + rename: a crash mid-write leaves the previous one); one save at a time (the
// saver thread, exit). (Upstream LAS Recomp 5e6e0c3 / 086a205, without their cache tags: ours has its own keys.)
void vk_pipeline_cache_save(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) == VK_SUCCESS && sz && sz != pcache_saved) {
        void *data = malloc(sz);
        if (data && vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
            mkdir("cache", 0755);
            FILE *f = fopen(pcache_path(true), "wb");
            if (f) {
                bool ok = fwrite(data, 1, sz, f) == sz;
                ok = fclose(f) == 0 && ok;
                if (ok) {  // (replaced in one step: no moment without a cache file)
                    plat_replace_file(pcache_path(true), pcache_path(false));
                    pcache_saved = sz;
                    LOG("[vk] pipeline cache: saved %zu bytes\n", sz);
                }
            }
        }
        free(data);
    }
    pthread_mutex_unlock(&lock);
}

// ================================================================== swapchain
static VkPresentModeKHR present_mode(const VkPhysicalDeviceSurfaceInfo2KHR *surface_info) {
    // MAILBOX by default: the game paces itself (vi.c's emulated 60 Hz vsync), and with FIFO every submission
    // queued behind the one waiting for a window image, so the game's fence waits followed the presentation engine:
    // a throttled / captured / busy compositor slowed the whole game (4-21 fps with the GPU mostly idle; mailbox:
    // 60). No tearing. LARECOMP_VK_PRESENT=fifo|immediate|mailbox to choose.
    const char *e = getenv("LARECOMP_VK_PRESENT");
    if (!e) e = g_settings.vsync == VSYNC_OFF ? "immediate" : g_settings.vsync == VSYNC_ON ? "fifo" : "mailbox";
    VkPresentModeKHR want = !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR m[16];
    uint32_t n = sizeof m / sizeof *m;
    VkResult result;
#ifdef _WIN32
    if (surface_info) result = borderless_present_modes(g_vk.phys, surface_info, &n, m);
    else
#else
    (void)surface_info;
#endif
        result = vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) return want;
    return VK_PRESENT_MODE_FIFO_KHR;
}

static uint64_t debug_swapchain_generation;
static VkPresentModeKHR debug_vk_present_mode;
// Track the preference separately so a FIFO fallback does not trigger a rebuild every frame.
static int swapchain_vsync;

static void create_swapchain(void) {
    const VkPhysicalDeviceSurfaceInfo2KHR *surface_info = NULL;
#ifdef _WIN32
    // Keep drivers that offer implicit fullscreen exclusive on the borderless path as well.
    VkSurfaceFullScreenExclusiveInfoEXT borderless = {
        .sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT,
        .fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT};
    VkPhysicalDeviceSurfaceInfo2KHR info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, .pNext = &borderless, .surface = g_vk.surface};
    if (borderless_present_modes) surface_info = &info;
#endif
    VkSurfaceCapabilitiesKHR caps;
#ifdef _WIN32
    if (surface_info) {
        VkSurfaceCapabilities2KHR caps2 = {.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR};
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilities2KHR(g_vk.phys, surface_info, &caps2));
        caps = caps2.surfaceCapabilities;
    } else
#endif
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps));
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimised
    VkSurfaceFormatKHR fmts[64];
    uint32_t nf = sizeof fmts / sizeof *fmts;
    VkResult formats_result;
#ifdef _WIN32
    if (surface_info) {
        VkSurfaceFormat2KHR fmts2[64] = {0};
        for (uint32_t i = 0; i < nf; i++) fmts2[i].sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR;
        formats_result = vkGetPhysicalDeviceSurfaceFormats2KHR(g_vk.phys, surface_info, &nf, fmts2);
        if (formats_result == VK_SUCCESS || formats_result == VK_INCOMPLETE)
            for (uint32_t i = 0; i < nf; i++) fmts[i] = fmts2[i].surfaceFormat;
    } else
#endif
        formats_result = vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    if (formats_result != VK_INCOMPLETE) VK_CHECK(formats_result);
    if (!nf) FATAL("Vulkan surface offers no formats\n");
    // scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .pNext = surface_info ? surface_info->pNext : NULL,
        .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(surface_info), .clipped = VK_TRUE,
        .oldSwapchain = old};
    VK_CHECK(vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &g_vk.swapchain));
    ++debug_swapchain_generation;
    debug_vk_present_mode = ci.presentMode;
    swapchain_vsync = g_settings.vsync;
    LOG("[vk] present mode: %s\n", ci.presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" :
                                  ci.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : "fifo");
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

static VkExtent2D game_output_extent(VkExtent2D drawable) {
#ifdef _WIN32
    OutputSize fixed = window_output_fullscreen_size();
    if (fixed.width && fixed.height) return (VkExtent2D){fixed.width, fixed.height};
#endif
    return drawable;
}

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
bool vk_frame_begin(const float clear[4]) {
    cur_frame.ok = false;
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!w || !h) return false;  // minimised
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height ||
        swapchain_vsync != g_settings.vsync) recreate_swapchain();
    if (!g_vk.swapchain) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    vk_wait_seq(slot_seq[slot]);
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("[vk] acquire failed: %d\n", r); return false; }
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    VkCommandBuffer cb = vk_cmd();
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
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
static void frame_end(const char *shot_path, DebugFrame *debug) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    VkSpan shot = {0};
    if (shot_path) save_window_image(cb, &shot);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    uint32_t img = cur_frame.image;
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    uint64_t seq = vk_pending_seq();
    vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE);
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    const uint64_t event = debug ? fe3h_debug_event_begin(DEBUG_EVENT_PRESENT, 0) : 0;
    if (debug) debug->present_begin_ns = plat_now_ns();
    VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
    if (debug) {
        debug->stamp_ns = plat_now_ns();
        debug->swapchain = debug_swapchain_generation;
        debug->result = r;
        debug->flags |= DEBUG_CALLED;
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) debug->flags |= DEBUG_SUCCESS;
        fe3h_debug_span(DEBUG_PRESENT, debug->stamp_ns - debug->present_begin_ns);
        fe3h_debug_event_end(event);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) recreate_swapchain();
    cur_frame.ok = false;
    extern void vk_gc_frame(void);
    vk_gc_frame();  // (the heap in chunks: the ones shaders missed this frame)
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

void vk_frame_end(const char *shot_path) { frame_end(shot_path, NULL); }

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    if (!s || !SDL_SavePNG(s, path)) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh,
                            VkExtent2D output, float pv[8]);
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

const float *vk_shot_crop(void) { return g_shot_crop; }

static void backend_present_locked(NvnTexture *t, bool guest);
void backend_represent(void) {
    vk_backend_lock();
    bool have = g_last_presented != NULL;
    if (have) backend_present_locked(g_last_presented, false);
    vk_backend_unlock();
    if (!have) SDL_Delay(16);
}

void vk_present_texture_forget(NvnTexture *t) {
    if (g_last_presented == t) g_last_presented = NULL;  // backend mutex held
}

bool vk_backend_stop(uint64_t timeout_ms);
void vk_save_warm_bases(void);
void backend_present(NvnTexture *t) {
    vk_backend_lock();
    backend_present_locked(t, true);
    vk_backend_unlock();
}
// Upscalers (test tooling): LARECOMP_WINDOW_SHOT=<frame>[+<n>[*<stride>]] saves a series of window frames
// (build/window_1.png ...), used to compare consecutive frames for jitter.
static void backend_present_locked(NvnTexture *t, bool guest) {
    const unsigned epoch = fe3h_debug_epoch();
    const uint64_t render_start = epoch ? plat_now_ns() : 0;
    DebugFrame debug;
    if (epoch) {
        debug = (DebugFrame){.offer = total_frames + 1, .flags = guest ? DEBUG_GUEST : 0};
    }
    g_last_presented = t;
    TexBackend *b = vk_tex(t, true);
    b->presented = true;
    vk_end_pass();
    vk_sync_pending_for_present();
    static const float black[4] = {0, 0, 0, 1};
    uint64_t t0 = SDL_GetTicksNS();
    const uint64_t acquire = epoch ? fe3h_debug_event_begin(DEBUG_EVENT_ACQUIRE, 0) : 0;
    bool have = vk_frame_begin(black);
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (epoch) {
        fe3h_debug_event_end(acquire);
        fe3h_debug_span(DEBUG_ACQUIRE, nd);
    }
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    if (have) {
        VkExtent2D output = game_output_extent(g_vk.sc_extent);
        double dw = output.width, dh = output.height;
        extern void widescreen_frame_end(uint64_t frame);
        widescreen_frame_end(total_frames);
        extern void widescreen_set_factor(float f);
        extern bool widescreen_allowed(void);
        // render scale + placement in the window: runtime/nvn/output_scale.c (Video tab "Internal resolution");
        // no GPU timer here (-1): dynamic resolution goes by the frame time
        OutScale os;
        output_scale_set_dynamic_paused(vk_shaders_busy());
        output_scale(dw, dh, widescreen_allowed(), SDL_GetTicksNS() / 1e9, -1, &os);
        double sx = os.sx, sy = os.sy, vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh, shape = os.shape;
        // interiors / dungeons: their 16:9 centre, or the part inside a room wider than one screen
        extern void widescreen_present_crop(uint64_t, double, float *, double *, double *, double *, double *);
        float crop[4];  // uv origin and size
        widescreen_present_crop(total_frames, shape, crop, &vx, &vy, &vw, &vh);
        widescreen_set_factor((float)shape);
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        memcpy(g_shot_crop, crop, sizeof crop);
        vk_present_draw(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, output, pv);
        static long menu_at = -1;
        if (menu_at < 0) menu_at = getenv("LARECOMP_MENU_AT") ? atol(getenv("LARECOMP_MENU_AT")) : 0;
        if (menu_at && (long)total_frames + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
        menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
        // LARECOMP_WINDOW_SHOT=<frame>[+<n>[*<stride>]]: n shots (window_1.png..), every stride-th frame
        static long win_shot = -1, win_shots = 1, win_stride = 1;
        if (win_shot < 0) {
            const char *e = getenv("LARECOMP_WINDOW_SHOT");
            win_shot = e ? atol(e) : 0;
            const char *p = e ? strchr(e, '+') : NULL, *q = e ? strchr(e, '*') : NULL;
            if (p && atol(p + 1) > 1) win_shots = atol(p + 1);
            if (q && atol(q + 1) > 1) win_stride = atol(q + 1);
        }
        long k = (long)total_frames + 1 - win_shot;
        bool shot = win_shot && k >= 0 && k % win_stride == 0 && k / win_stride < win_shots;
        k /= win_stride;
        char sp[64];
        if (win_shots > 1) snprintf(sp, sizeof sp, "build/window_%ld.png", k + 1);
        frame_end(shot ? (win_shots > 1 ? sp : "build/window.png") : NULL, epoch ? &debug : NULL);
        if (epoch && guest && (debug.flags & DEBUG_SUCCESS) && b->debug_write) {
            debug.flags |= b->debug_write == b->debug_presented ? DEBUG_REUSED_SURFACE : DEBUG_SURFACE_WRITE;
            b->debug_presented = b->debug_write;
        }
        // The completed frame and its UI transfers still use the existing guest backing.
        renderer_set_scale((float)sx, (float)sy);
        ups_xess_retire_inactive();
        if (shot && k == win_shots - 1 && getenv("LARECOMP_EXIT_AFTER_SHOT")) { fflush(stderr); _exit(0); }
    } else {
        renderer_submit();
        ups_xess_retire_inactive();
    }
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    if (epoch) {
        if (!debug.stamp_ns) {
            debug.stamp_ns = plat_now_ns();
            debug.swapchain = debug_swapchain_generation;
        }
        if (menu_is_open()) debug.flags |= DEBUG_PAUSED;
        debug.renderer_wall_ns = debug.stamp_ns - render_start;
        extern uint64_t vk_debug_draw_count(void);
        debug.draws = vk_debug_draw_count();
        const DebugSettings settings = {.frame_rate = (unsigned)settings_frame_rate(),
            .internal_resolution = g_settings.res_mode, .upscaler = g_settings.upscaler,
            .upscaler_quality = g_settings.ups_quality, .anti_aliasing = g_settings.antialias,
            .present_mode = debug_vk_present_mode,
            .output_width = (int)g_vk.sc_extent.width, .output_height = (int)g_vk.sc_extent.height,
            .auto_hitch = g_debug_auto_hitch, .hitch_threshold_ms = g_debug_hitch_threshold,
            .event_timeline = g_debug_event_timeline || g_debug_auto_hitch};
        fe3h_debug_present(epoch, debug, &settings);
    }
    frames++;
    total_frames++;
    g_frame_counter++;
    extern void input_frame(uint64_t frame);
    input_frame(total_frames);
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("LARECOMP_SLOW_FRAME_MS") ? atol(getenv("LARECOMP_SLOW_FRAME_MS")) : 0;
    static long slow_until = -1;  // LARECOMP_SLOW_FRAME_UNTIL=<frame>: the stall ends there (frame pacing recovery tests)
    if (slow_until < 0) slow_until = getenv("LARECOMP_SLOW_FRAME_UNTIL") ? atol(getenv("LARECOMP_SLOW_FRAME_UNTIL")) : 0;
    if (slow_ms > 0 && total_frames > 2600 && (!slow_until || (long)total_frames < slow_until)) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(total_frames);
    extern void warp_frame(uint64_t frame);
    warp_frame(total_frames);
    extern void reboot_test_frame(uint64_t frame);  // runtime/main.c (LARECOMP_REBOOT_AT)
    reboot_test_frame(total_frames);
    extern void save_editor_frame(uint64_t frame);
    save_editor_frame(total_frames);
    extern void vk_level_change_check(void);
    vk_level_change_check();
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)total_frames + 1; }
    // LARECOMP_DEBUG_FRAMES=<n> (with LARECOMP_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    {   // LARECOMP_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern void vk_gpuprof_report(void);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
        const char *e = getenv("LARECOMP_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
    }
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    {   // LARECOMP_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("LARECOMP_SHOT_AT"); if (next) mkdir("build/frames", 0755); }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("LARECOMP_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[256];
                snprintf(path, sizeof path, "build/frames/frame_%05llu.png", (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
            if (*next == ',') next++;
        }
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) mkdir("build/frames", 0755);
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        renderer_save_texture_tex(b, path);
        // a series (SCREENSHOT_FROM) runs on until LARECOMP_WINDOW_SHOT exits
        if (getenv("LARECOMP_EXIT_AFTER_SHOT") && !shot_from) { fflush(stderr); _exit(0); }
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("LARECOMP_FPS_INTERVAL") ? atof(getenv("LARECOMP_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        extern const char *game_level_name(void);
        extern void vk_nan_report(void);
        vk_nan_report();
        if (last_fps_time > 0) {
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms level %s (%s)\n", now, (unsigned long long)total_frames,
                frames / (now - last_fps_time), max_gap * 1000.0, game_level_name(), renderer_stats());
            // (commit size, for out-of-memory reports (0xC000012D): every 10 s, and whenever it grew by 256 MB)
            uint64_t c, pk, sc, sl;
            static uint64_t logged_c;
            static double logged_t;
            if (plat_memory(&c, &pk, &sc, &sl) && (now - logged_t >= 10.0 || c > logged_c + (256ull << 20))) {
                LOG("[mem] t=%.1f commit %llu MB (peak %llu MB), system %.1f of %.1f GB\n", now,
                    (unsigned long long)(c >> 20), (unsigned long long)(pk >> 20), sc / 1073741824.0, sl / 1073741824.0);
                logged_c = c;
                logged_t = now;
            }
        }
        max_gap = 0;
        frames = 0;
        last_fps_time = now;
    }
    static double mem_at = 60.0;  // (memory in steady state: a minute in, then every 10 minutes)
    if (now >= mem_at) { vk_log_memory("playing"); mem_at = now + 600.0; }
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
static void quick_exit_handler(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (g_vk.dev) {
        if (vk_backend_stop(2000)) {
            if (trace) LOG("[vk] exit: waiting for the GPU\n");
            vkDeviceWaitIdle(g_vk.dev);
            if (trace) LOG("[vk] exit: saving the pipeline cache\n");
            vk_pipeline_cache_save();
            vk_save_warm_bases();
        } else if (trace) {
            LOG("[vk] exit: backend busy, skipping GPU wait and pipeline cache save\n");
        }
    }
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

void ui_window_init(void) {
    if (window) return;
#ifdef _WIN32
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    int win_w = 1280, win_h = 720;
    if (getenv("LARECOMP_WINDOW")) sscanf(getenv("LARECOMP_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("LARECOMP_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs (user input ignored: runtime/hle/input.c input_user_blocked) open without taking the
        // keyboard focus from whatever the player is doing
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_DOORJUMP_TEST") || getenv("LARECOMP_PLACE") ||
                                            getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow(RT_APP_NAME, win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
#ifdef _WIN32
    menu_apply_window_requests(window);
#else
    if (settings_fullscreen() && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) SDL_SetWindowFullscreen(window, true);
#endif
    create_instance();
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    pick_device();
    create_device();
    create_swapchain();
    vk_exec_init();
    vk_shaders_init();
    // atexit runs in reverse order. Wait and save the cache while the Vulkan layers are still alive.
    atexit(quick_exit_handler);
}

SDL_Window *ui_window(void) { return window; }

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    if (!g_vk.dev) return;
    vk_backend_lock();
    renderer_submit();  // close and submit any deferred uploads before waiting and destroying textures
    ups_xess_reset();
    vkDeviceWaitIdle(g_vk.dev);
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    ups_guest_reset();
    vk_textures_reset();
    vk_exec_reset();
    g_last_presented = NULL;
    vk_backend_unlock();
}
void backend_guest_memory_reset(void) {}  // (exec.c re-imports the heap on first use)
void backend_clear_window(void) {
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
}

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();  // (runtime/main.c tears the game down)
        SDL_Event e;
#ifdef _WIN32
        // Apply queued window changes even when continuous input leaves no 16 ms gap between events.
        const Uint64 deadline = SDL_GetTicks() + 16;
        Uint64 now;
        while ((now = SDL_GetTicks()) < deadline && SDL_WaitEventTimeout(&e, (Sint32)(deadline - now))) {
#else
        while (SDL_WaitEventTimeout(&e, 16)) {
#endif
            menu_window_event(&e);
            input_rumble_poll();
            input_pad_poll();  // (here too: a steady stream of events, e.g. mouse motion, never lets the wait time out)
            if (e.type == SDL_EVENT_QUIT) {
                input_rumble_stop();  // (the motors stop with the game)
                LOG("window closed\n");
#ifdef __linux__
                // Stop rendering before exit() can tear down Vulkan layer state still in use by a draw.
                quick_exit_handler();
#endif
                exit(0);
            }
            extern bool input_user_blocked(const SDL_Event *e);
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing (as metal.m)
            extern void input_mouse_sync(SDL_Window *w);
            input_mouse_sync(window);  // (the menu opening takes the cursor back before it sees the event)
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        }
        { extern void input_mouse_sync(SDL_Window *w); input_mouse_sync(window); }
        menu_apply_window_requests(window);
        input_rumble_poll();
        input_pad_poll();
    }
}
