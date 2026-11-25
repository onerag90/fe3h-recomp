// Included by upscale.c on Windows so XeSS uses the same image passes and SEH handling as the other providers.
#include "../../../third_party/xess/include/xess/xess_vk.h"

static struct {
    HMODULE dll;
    bool skipped, disabled, missing, negotiated, faulted;
    const char *failure;
    const char *frame_failure;
    xess_version_t version;
    uint32_t api;
    xess_context_handle_t ctx;
    xess_vk_init_params_t active;
    struct {
        xess_2d_t output, optimal, min, max;
        xess_quality_settings_t quality;
    } size;
    __typeof__(&xessGetVersion) version_fn;
    __typeof__(&xessVKGetRequiredInstanceExtensions) instance_extensions;
    __typeof__(&xessVKGetRequiredDeviceExtensions) device_extensions;
    __typeof__(&xessVKGetRequiredDeviceFeatures) device_features;
    __typeof__(&xessVKCreateContext) create;
    __typeof__(&xessGetOptimalInputResolution) optimal_size;
    __typeof__(&xessVKInit) init;
    __typeof__(&xessVKExecute) execute;
    __typeof__(&xessDestroyContext) destroy;
} xs;

void ups_xess_reject(const char *reason) {
    if (!xs.failure) {
        xs.failure = reason;
        LOG("[xess] %s\n", reason);
    }
}

static void xess_fault(const char *phase, DWORD code) {
    xs.faulted = true;
    char detail[400];
    seh_phase = phase;
    seh_describe(detail, sizeof detail);
    LOG("[xess] exception %#lx in %s (%s)\n", (unsigned long)code, phase, detail);
    ups_xess_reject("XeSS faulted inside its library");
}

// The context is used on the renderer thread. Startup queries run before that thread begins.
#define XESS_CALL(result, fn, ...) do { \
    result = XESS_RESULT_ERROR_UNKNOWN; \
    __try { result = xs.fn(__VA_ARGS__); } \
    __except (seh_note(GetExceptionInformation())) { xess_fault(#fn, GetExceptionCode()); } \
} while (0)

static bool xess_dll_path(wchar_t *path, DWORD capacity) {
    DWORD n = GetModuleFileNameW(NULL, path, capacity);
    wchar_t *file = n && n < capacity ? wcsrchr(path, L'\\') : NULL;
    static const wchar_t name[] = L"libxess.dll";
    if (!file || (size_t)(file + 1 - path) + sizeof name / sizeof *name > capacity) return false;
    memcpy(file + 1, name, sizeof name);
    return true;
}

static bool xess_dll_present(const wchar_t *path) {
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static bool xess_load(void) {
    wchar_t path[4096];
    if (!xess_dll_path(path, sizeof path / sizeof *path)) {
        ups_xess_reject("Can't locate the XeSS install folder");
        return false;
    }
    if (!xess_dll_present(path)) {
        xs.missing = true;
        ups_xess_reject("libxess.dll is missing");
        return false;
    }
    __try {
        xs.dll = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    } __except (seh_note(GetExceptionInformation())) {
        xess_fault("LoadLibraryExW", GetExceptionCode());
        return false;
    }
    if (!xs.dll) {
        LOG("[xess] libxess.dll load error %lu\n", (unsigned long)GetLastError());
        ups_xess_reject("libxess.dll could not be loaded");
        return false;
    }
#define XESS_BIND(field, fn) do { \
    xs.field = (__typeof__(xs.field))GetProcAddress(xs.dll, #fn); \
    if (!xs.field) { \
        LOG("[xess] libxess.dll has no %s\n", #fn); \
        ups_xess_reject("libxess.dll is missing a required export"); \
        return false; \
    } \
} while (0)
    XESS_BIND(version_fn, xessGetVersion);
    XESS_BIND(instance_extensions, xessVKGetRequiredInstanceExtensions);
    XESS_BIND(device_extensions, xessVKGetRequiredDeviceExtensions);
    XESS_BIND(device_features, xessVKGetRequiredDeviceFeatures);
    XESS_BIND(create, xessVKCreateContext);
    XESS_BIND(optimal_size, xessGetOptimalInputResolution);
    XESS_BIND(init, xessVKInit);
    XESS_BIND(execute, xessVKExecute);
    XESS_BIND(destroy, xessDestroyContext);
#undef XESS_BIND
    xess_result_t result;
    XESS_CALL(result, version_fn, &xs.version);
    LOG("[xess] libxess.dll runtime %u.%u.%u (version query %d)\n",
        xs.version.major, xs.version.minor, xs.version.patch, result);
    // The installer pins SDK 3.0.2. The SR runtime has its own ABI version.
    if (result != XESS_RESULT_SUCCESS || xs.version.major != 2) {
        ups_xess_reject("libxess.dll has an incompatible XeSS-SR ABI");
        return false;
    }
    return true;
}

bool ups_xess_instance_requirements(const char *const **exts, uint32_t *count, uint32_t *api) {
    const char *disabled = getenv("LARECOMP_NO_XESS");
    xs.disabled = disabled && !strcmp(disabled, "1");
    xs.skipped = g_settings.upscaler != UPSCALE_XESS;
    if (xs.skipped) return false;
    if (xs.disabled) {
        ups_xess_reject("XeSS blocked by LARECOMP_NO_XESS");
        return false;
    }
    if (!xess_load()) return false;
    xess_result_t result;
    XESS_CALL(result, instance_extensions, count, exts, &xs.api);
    if (result < 0 || !xs.api || (*count && !*exts)) {
        LOG("[xess] instance requirements query returned %d\n", result);
        ups_xess_reject("XeSS Vulkan instance requirements unavailable");
        return false;
    }
    *api = xs.api;
    LOG("[xess] Vulkan %u.%u.%u and %u instance extensions requested\n", VK_API_VERSION_MAJOR(*api),
        VK_API_VERSION_MINOR(*api), VK_API_VERSION_PATCH(*api), *count);
    return true;
}

bool ups_xess_device_requirements(const char *const **exts, uint32_t *count) {
    if (xs.failure || !xs.dll) return false;
    if (g_vk.props.apiVersion < xs.api) {
        ups_xess_reject("GPU Vulkan version is too old for XeSS");
        return false;
    }
    xess_result_t result;
    XESS_CALL(result, device_extensions, g_vk.inst, g_vk.phys, count, exts);
    if (result < 0 || (*count && !*exts)) {
        LOG("[xess] device requirements query returned %d\n", result);
        ups_xess_reject("XeSS Vulkan device extensions unavailable");
        return false;
    }
    return true;
}

// Each VkPhysicalDevice*Features structure stores its feature flags in a contiguous array
// of VkBool32 fields. First verify every requested flag before enabling any of them.
static bool xess_features_supported(const void *requested, const void *available, size_t size) {
    const VkBool32 *req = requested, *have = available;
    for (size_t i = 0; i < size / sizeof *req; i++)
        if (req[i] && !have[i]) return false;
    return true;
}

static void xess_enable_features(void *enabled, const void *requested, size_t size) {
    VkBool32 *use = enabled;
    const VkBool32 *req = requested;
    for (size_t i = 0; i < size / sizeof *req; i++)
        if (req[i]) use[i] = VK_TRUE;
}

#define XESS_FIELDS(type, first, last) (offsetof(type, last) - offsetof(type, first) + sizeof(VkBool32))
bool ups_xess_device_features(VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan12Features *f12,
                              VkPhysicalDeviceVulkan13Features *f13,
                              VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT *md, bool mutable_ext) {
    VkPhysicalDeviceVulkan13Features r13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features r12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &r13};
    VkPhysicalDeviceFeatures2 req = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &r12};
    void *chain = &req;
    xess_result_t result;
    XESS_CALL(result, device_features, g_vk.inst, g_vk.phys, &chain);
    if (result < 0) {
        LOG("[xess] device feature query returned %d\n", result);
        ups_xess_reject("XeSS Vulkan device features unavailable");
        return false;
    }
    // Allow the SDK to add its extension feature. The promoted float16/int8 and dot-product
    // variants must instead use the existing Vulkan 1.2/1.3 structures in vkCreateDevice.
    bool found_base = false, found_12 = false, found_13 = false, found_md = false;
    unsigned remaining = 6;
    for (const VkBaseInStructure *p = chain; p; p = p->pNext) {
        if (!remaining--) goto unknown;
        switch (p->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
            if (found_base || (const void *)p != &req) goto unknown;
            found_base = true;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
            if (found_12 || (const void *)p != &r12) goto unknown;
            found_12 = true;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            if (found_13 || (const void *)p != &r13) goto unknown;
            found_13 = true;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT:
            if (found_md) goto unknown;
            found_md = true;
            md->mutableDescriptorType = ((const VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT *)p)->mutableDescriptorType;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: {
            const VkPhysicalDeviceShaderFloat16Int8Features *r = (const void *)p;
            r12.shaderInt8 |= r->shaderInt8;
            r12.shaderFloat16 |= r->shaderFloat16;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES:
            r13.shaderIntegerDotProduct |= ((const VkPhysicalDeviceShaderIntegerDotProductFeatures *)p)->shaderIntegerDotProduct;
            break;
        default:
            LOG("[xess] unhandled device feature struct %d\n", p->sType);
            goto unknown;
        }
    }
    if (!found_base || !found_12 || !found_13 || (md->mutableDescriptorType && !mutable_ext)) goto unknown;
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT hmd = {.sType = md->sType};
    VkPhysicalDeviceVulkan13Features h13 = {.sType = r13.sType, .pNext = md->mutableDescriptorType ? &hmd : NULL};
    VkPhysicalDeviceVulkan12Features h12 = {.sType = r12.sType, .pNext = &h13};
    VkPhysicalDeviceFeatures2 have = {.sType = req.sType, .pNext = &h12};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);

    const size_t n12 = XESS_FIELDS(VkPhysicalDeviceVulkan12Features, samplerMirrorClampToEdge, subgroupBroadcastDynamicId);
    const size_t n13 = XESS_FIELDS(VkPhysicalDeviceVulkan13Features, robustImageAccess, maintenance4);
    if (!xess_features_supported(&req.features, &have.features, sizeof req.features) ||
        !xess_features_supported(&r12.samplerMirrorClampToEdge, &h12.samplerMirrorClampToEdge, n12) ||
        !xess_features_supported(&r13.robustImageAccess, &h13.robustImageAccess, n13) ||
        (md->mutableDescriptorType && !hmd.mutableDescriptorType)) {
        ups_xess_reject("GPU lacks a required XeSS Vulkan device feature");
        return false;
    }
    xess_enable_features(&f->features, &req.features, sizeof req.features);
    xess_enable_features(&f12->samplerMirrorClampToEdge, &r12.samplerMirrorClampToEdge, n12);
    xess_enable_features(&f13->robustImageAccess, &r13.robustImageAccess, n13);
    if (md->mutableDescriptorType) { md->pNext = f->pNext; f->pNext = md; }
    LOG("[xess] device features: storage read/write without format %u/%u, mutable descriptors %u, int8 %u, dot product %u\n",
        f->features.shaderStorageImageReadWithoutFormat, f->features.shaderStorageImageWriteWithoutFormat,
        md->mutableDescriptorType, f12->shaderInt8, f13->shaderIntegerDotProduct);
    return true;

unknown:
    ups_xess_reject("XeSS requested an unrecognized Vulkan feature chain");
    return false;
}
#undef XESS_FIELDS

void ups_xess_device_ready(void) {
    xs.negotiated = true;
    LOG("[xess] Vulkan device negotiated\n");
}

static bool xess_create(void) {
    if (xs.failure || !xs.negotiated) return false;
    if (xs.ctx) return true;
    xess_result_t result;
    XESS_CALL(result, create, g_vk.inst, g_vk.phys, g_vk.dev, &xs.ctx);
    if (result < 0 || !xs.ctx) {
        LOG("[xess] Vulkan context creation returned %d\n", result);
        ups_xess_reject("XeSS Vulkan context creation failed");
        return false;
    }
    return true;
}

static xess_quality_settings_t xess_quality(int q) {
    static const xess_quality_settings_t quality[UPQ_N] = {
        [UPQ_NATIVE] = XESS_QUALITY_SETTING_AA, [UPQ_QUALITY] = XESS_QUALITY_SETTING_QUALITY,
        [UPQ_BALANCED] = XESS_QUALITY_SETTING_BALANCED, [UPQ_PERFORMANCE] = XESS_QUALITY_SETTING_PERFORMANCE,
        [UPQ_ULTRA] = XESS_QUALITY_SETTING_ULTRA_PERFORMANCE,
    };
    return quality[q >= 0 && q < UPQ_N ? q : UPQ_QUALITY];
}

bool ups_xess_input_size(uint32_t ow, uint32_t oh, int quality, uint32_t *iw, uint32_t *ih) {
    if (!ow || !oh || !xess_create()) return false;
    xess_quality_settings_t q = xess_quality(quality);
    if (xs.size.output.x != ow || xs.size.output.y != oh || xs.size.quality != q) {
        xess_2d_t output = {ow, oh}, optimal = {0}, min = {0}, max = {0};
        xess_result_t result;
        XESS_CALL(result, optimal_size, xs.ctx, &output, q, &optimal, &min, &max);
        if (result < 0) {
            LOG("[xess] input resolution query for %ux%u, preset %d returned %d\n", ow, oh, q, result);
            optimal = min = max = (xess_2d_t){0};
        } else {
            LOG("[xess] preset %d input %ux%u (range %ux%u to %ux%u) -> %ux%u\n",
                q, optimal.x, optimal.y, min.x, min.y, max.x, max.y, ow, oh);
        }
        xs.size.output = output;
        xs.size.quality = q;
        xs.size.optimal = optimal;
        xs.size.min = min;
        xs.size.max = max;
    }
    if (!xs.size.optimal.x || !xs.size.optimal.y || xs.size.optimal.x > ow || xs.size.optimal.y > oh) return false;
    *iw = xs.size.optimal.x;
    *ih = xs.size.optimal.y;
    return true;
}

static bool xess_wait_last_use(void) {
    if (!xess_last_use) return true;
    // An SDK dispatch at the scene cut may still be recorded in the current command buffer.
    if (xess_last_use >= vk_pending_seq()) return false;
    VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                .pSemaphores = &g_vk.timeline, .pValues = &xess_last_use};
    VkResult result = vkWaitSemaphores(g_vk.dev, &wait, 10ull * 1000000000ull);
    if (result != VK_SUCCESS)
        LOG("[xess] submission %llu wait returned %d\n", (unsigned long long)xess_last_use, result);
    return result == VK_SUCCESS;
}

static bool xess_initialize(uint32_t w, uint32_t h, xess_quality_settings_t q, bool *reset) {
    uint32_t flags = XESS_INIT_FLAG_LDR_INPUT_COLOR | (g.xess_reversed_depth ? XESS_INIT_FLAG_INVERTED_DEPTH : 0);
    if (xs.active.outputResolution.x == w && xs.active.outputResolution.y == h &&
        xs.active.qualitySetting == q && xs.active.initFlags == flags) return true;

    // Re-initialization can free SDK history. If the last use has only been recorded,
    // let the frame submit normally before reinitializing on a later frame.
    if (!xess_wait_last_use()) {
        xs.frame_failure = "XeSS waiting for previous frame";
        return false;
    }
    xess_vk_init_params_t init = {.outputResolution = {w, h}, .qualitySetting = q, .initFlags = flags};
    xess_result_t result;
    XESS_CALL(result, init, xs.ctx, &init);
    if (result < 0) {
        LOG("[xess] Vulkan initialization %ux%u, preset %d returned %d\n", w, h, q, result);
        ups_xess_reject("XeSS Vulkan initialization failed");
        return false;
    }
    xs.active = init;
    *reset = true;
    LOG("[xess] initialized %ux%u, preset %d, reverse depth %d, result %d\n", w, h, q, g.xess_reversed_depth, result);
    return true;
}

static xess_vk_image_view_info xess_image(TexBackend *b) {
    return (xess_vk_image_view_info){
        .imageView = view_of(b, VK_IMAGE_ASPECT_COLOR_BIT), .image = b->image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        .format = b->format, .width = b->width, .height = b->height,
    };
}

// The rest of the renderer keeps these images in GENERAL. Make only the three SDK inputs
// shader-read-only while XeSS records into our command buffer, then restore their layouts.
static void xess_layouts(VkCommandBuffer cb, bool reading, const xess_vk_execute_params_t *p) {
    VkImageMemoryBarrier2 b[3];
    const xess_vk_image_view_info *inputs[] = {&p->colorTexture, &p->velocityTexture, &p->depthTexture};
    for (size_t i = 0; i < sizeof inputs / sizeof *inputs; i++) {
        b[i] = (VkImageMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = reading ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = reading ? VK_ACCESS_2_MEMORY_WRITE_BIT : VK_ACCESS_2_SHADER_READ_BIT,
            .dstStageMask = reading ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = reading ? VK_ACCESS_2_SHADER_READ_BIT : VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
            .oldLayout = reading ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .newLayout = reading ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = inputs[i]->image, .subresourceRange = inputs[i]->subresourceRange,
        };
    }
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 3, .pImageMemoryBarriers = b};
    vkCmdPipelineBarrier2(cb, &dep);
}

static bool xess_run(VkCommandBuffer cb, TexBackend *color, TexBackend *out, bool reset) {
    const int q = g_settings.xess_quality;
    uint32_t iw, ih;
    bool has_size = ups_xess_input_size(out->width, out->height, q, &iw, &ih);
    if (xs.failure) return false;
    if (has_size && (color->width < xs.size.min.x || color->height < xs.size.min.y ||
                     color->width > xs.size.max.x || color->height > xs.size.max.y)) {
        // Resizing and preset changes can leave a scene at the old resolution for one frame.
        xs.frame_failure = "input size outside XeSS range";
        return false;
    }
    if (!xess_initialize(out->width, out->height, xess_quality(q), &reset)) return false;

    VkFormat f = VK_FORMAT_R16G16B16A16_SFLOAT;
    TexBackend *lin = ups_image(IMG_XESS_IN, color->width, color->height, f);
    // A newly allocated input already recorded a layout transition. Fence it even
    // if allocating the output fails before we can record an SDK dispatch.
    if (lin) xess_last_use = vk_pending_seq();
    TexBackend *lout = lin ? ups_image(IMG_XESS_OUT, out->width, out->height, f) : NULL;
    if (!lout) {
        ups_xess_reject("XeSS linear image allocation failed");
        return false;
    }
    float pc[24] = {0};
    pc[0] = rgba_unorm(color->format) != color->format ? 1.0f : 0.0f;
    const VkImageView cs = view_of(color, VK_IMAGE_ASPECT_COLOR_BIT);
    ups_pass(cb, "xess_linear.frag", &cs, 1, &lin, 1, pc, false);

    xess_vk_execute_params_t p = {
        .colorTexture = xess_image(lin), .velocityTexture = xess_image(&imgs[IMG_MV]),
        .depthTexture = xess_image(&imgs[IMG_DEPTH]), .outputTexture = xess_image(lout),
        .jitterOffsetX = g.used_idx >= 0 ? g.jx : 0.0f, .jitterOffsetY = g.used_idx >= 0 ? g.jy : 0.0f,
        .exposureScale = 1.0f, .resetHistory = reset, .inputWidth = color->width, .inputHeight = color->height,
    };
    xess_layouts(cb, true, &p);
    xess_result_t result;
    XESS_CALL(result, execute, xs.ctx, cb, &p);
    xess_layouts(cb, false, &p);
    if (result != XESS_RESULT_SUCCESS) {
        LOG("[xess] dispatch %ux%u -> %ux%u, preset %d returned %d\n",
            color->width, color->height, out->width, out->height, q, result);
        ups_xess_reject("XeSS Vulkan dispatch failed");
        return false;
    }
    if (reset)
        LOG("[xess] executed with reset: frame %llu, %ux%u -> %ux%u, preset %d, jitter %.3f %.3f\n",
            (unsigned long long)renderer_present_count() + 1, color->width, color->height, out->width, out->height,
            q, p.jitterOffsetX, p.jitterOffsetY);
    const VkImageView ls = p.outputTexture.imageView;
    ups_pass(cb, "xess_srgb.frag", &ls, 1, &out, 1, pc, false);
    return true;
}

static void xess_retire(void) {
    if (!xs.ctx && !imgs[IMG_XESS_IN].image && !imgs[IMG_XESS_OUT].image) return;
    if (!xess_wait_last_use()) return;
    if (xs.ctx && !xs.faulted) {
        xess_result_t result;
        XESS_CALL(result, destroy, xs.ctx);
        if (result < 0) {
            LOG("[xess] context teardown returned %d\n", result);
            ups_xess_reject("XeSS context teardown failed");
        }
    }
    xs.ctx = NULL;
    xs.active = (xess_vk_init_params_t){0};
    xs.size.output = (xess_2d_t){0};
    xs.frame_failure = NULL;
    for (int i = IMG_XESS_IN; i <= IMG_XESS_OUT; i++) {
        TexBackend *b = &imgs[i];
        if (b->image) {
            vk_views_forget(b);
            vk_defer_image(b->image, b->mem);
            *b = (TexBackend){0};
        }
    }
    LOG("[xess] retired context and linear images after submission %llu\n", (unsigned long long)xess_last_use);
    xess_last_use = 0;
    if (ui.ready_provider == UPSCALE_XESS) ui.ready_provider = 0;
    if (ui.retained_upscaler == UPSCALE_XESS) ui.retained = false;
    if (g.last_upscaler == UPSCALE_XESS) {
        g.prev_ok = g.last_upscaled = g.vp_ok = g.armed = g.cut = g.up_ok = false;
        g.scene = g.depth = g.gdepth = NULL;
        g.gw = g.gh = 0;
    }
}

void ups_xess_retire_inactive(void) {
    if (g_settings.upscaler != UPSCALE_XESS || xs.failure) xess_retire();
}

void ups_xess_reset(void) {
    // In-place reboot comes here after the guest threads stopped. Submit any last
    // recording before waiting for the timeline semaphore and destroying the context.
    if (xess_last_use && xess_last_use >= vk_pending_seq()) {
        extern void renderer_submit(void);
        renderer_submit();
    }
    xess_retire();
    if (g_settings.upscaler == UPSCALE_XESS)
        g.prev_ok = g.last_upscaled = g.vp_ok = g.armed = g.cut = g.up_ok = false;
}
#undef XESS_CALL
