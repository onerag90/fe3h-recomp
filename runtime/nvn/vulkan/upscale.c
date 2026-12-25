// Temporal upscalers: AMD FSR 3 / FSR 4 (FidelityFX SDK 2.4, amd_fidelityfx_upscaler_vk.dll: both in one signed DLL,
// picked by version override, through AMD's MIT-licensed API headers in third_party/fidelityfx) and NVIDIA DLSS
// (through fe3h-dlss.dll, a bridge built from NVIDIA's SDK on the player's PC: runtime/dlss/). Neither vendor's files
// are in the repository or the releases: the menu's "Get AMD FSR" / "Get NVIDIA DLSS" (runtime/addons.c) fetch them
// after their licence is accepted, as do tools/fetch_ffx_sdk.sh / tools/fetch_dlss_sdk.sh for builds from source. How
// the game's frame is turned into their inputs: upscale.h. Windows only (the DLLs); elsewhere nothing is selected and the
// callers keep their own path. (Jack's work, upstream of this project's own changes: upscaling.md.)
#include <SDL3/SDL_timer.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "../../rt.h"
#include "../../platform.h"
#include "../../paths.h"
#include "../../settings.h"
#include "shaders.h"
#include "upscale.h"

#if defined(__linux__) && defined(FSR3_NATIVE_LINUX)
#define HAS_NATIVE_FSR3 1
#endif
#if defined(_WIN32) || defined(HAS_NATIVE_FSR3)
#define HAS_FFX 1
#endif

#ifdef _WIN32
#include <windows.h>
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "vk/ffx_api_vk.h"
#include "ffx_upscale.h"
#include "../../addons.h"
#include "../../dlss/fe3h_dlss.h"
#elif defined(HAS_NATIVE_FSR3)
#define __declspec(x)
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "vk/ffx_api_vk.h"
#include "ffx_upscale.h"
#undef __declspec
#endif

bool renderer_texture_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
uint32_t nvn_depth_mode(void);
VkSampler vk_default_sampler(bool linear);

static bool temporal(int u) { return u == UPSCALE_FSR3 || u == UPSCALE_FSR4 || u == UPSCALE_DLSS || u == UPSCALE_XESS; }
static int temporal_quality(void) { return g_settings.upscaler == UPSCALE_XESS ? g_settings.xess_quality : g_settings.ups_quality; }
// ================================================================== per-frame tracking (camera, jitter, the cut)
static struct {
    float vp[16];            // this frame's camera view-projection (unjittered, column-major), valid: vp_ok
    bool vp_ok;
    double prev[16];         // the previous upscaled frame's
    bool prev_ok;
    bool jitter_on;          // patches applied this frame
    float jx, jy;            // jitter in render pixels (+x right, +y down), this frame's
    float jnx, jny;          // the same as an NDC offset (y up)
    uint32_t jidx;
    bool armed, cut;         // a camera draw reached the presented image; the scene was captured
    NvnTexture *scene, *depth;
    uint32_t rw, rh;         // render size of the captured scene
    bool inverted, infinite; // depth convention, from the matrix
    float near_, fov;
    bool last_upscaled;      // the previous frame went through the upscaler (else history reset)
    bool xess_reversed_depth;
    int last_upscaler;
    uint32_t last_rw, last_rh, last_ow, last_oh;
    uint64_t t_prev;
    NvnTexture *gdepth;           // the G-buffer's depth (the scene depth)
    uint32_t gw, gh;              // the G-buffer's size this frame (camera draws there are jittered)
    int n_gb, n_gb_cam;           // (trace) G-buffer draws, those jittered
    char seq[512];                // (trace) this frame's draws into the presented image
    int nseq;
    bool seq_cut;
    bool late_cut;                // (trace) the revised boundary governed the cut
    unsigned kept, kept_jittered, eligible_after_cut;
    bool up_ok;                   // the upscaler ran at this frame's cut (to up_ow x up_oh)
    int up_selection;             // selection at the actual dispatch
    VkImage up_image;             // guest backing that supplied the scene
    uint32_t up_ow, up_oh, out_w, out_h;  // (out_: the last present's window size)
    uint32_t ui_w, ui_h;          // full attachment extent implied by the last present's fitted viewport and crop
    bool ui_nearest;
    int used_idx;                 // (trace) the jitter index the first jittered draw took (-1: none yet)
} g;

static VkImageCreateInfo ui_image_info(const TexBackend *src, uint32_t w, uint32_t h) {
    bool color = src->aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    usage |= color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    return (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .flags = color ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                               .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                               .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
}

// The image type and tiling are fixed by ui_image_info. Cache exact format/usage/flag limits, since
// the draw path can check the same color and depth attachments many times per frame.
static VkExtent2D ui_format_extent(const VkImageCreateInfo *ci) {
    static VkPhysicalDevice physical_device;
    static struct {
        VkFormat format;
        VkImageUsageFlags usage;
        VkImageCreateFlags flags;
        VkExtent2D extent;
    } cache[8];
    static unsigned count;
    if (physical_device != g_vk.phys) {
        physical_device = g_vk.phys;
        count = 0;
    }
    for (unsigned i = 0; i < count; i++)
        if (cache[i].format == ci->format && cache[i].usage == ci->usage && cache[i].flags == ci->flags)
            return cache[i].extent;

    VkPhysicalDeviceImageFormatInfo2 info = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                           .format = ci->format, .type = ci->imageType, .tiling = ci->tiling,
                                           .usage = ci->usage, .flags = ci->flags};
    VkImageFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    VkResult result = vkGetPhysicalDeviceImageFormatProperties2(g_vk.phys, &info, &properties);
    VkExtent2D extent = {0};
    if (result == VK_SUCCESS && (properties.imageFormatProperties.sampleCounts & VK_SAMPLE_COUNT_1_BIT)) {
        extent.width = properties.imageFormatProperties.maxExtent.width;
        extent.height = properties.imageFormatProperties.maxExtent.height;
    }
    if ((result == VK_SUCCESS || result == VK_ERROR_FORMAT_NOT_SUPPORTED) && count < sizeof cache / sizeof cache[0]) {
        cache[count].format = ci->format;
        cache[count].usage = ci->usage;
        cache[count].flags = ci->flags;
        cache[count].extent = extent;
        count++;
    }
    return extent;
}

static bool ui_target_supported(const TexBackend *src, uint32_t w, uint32_t h) {
    const VkPhysicalDeviceLimits *limits = &g_vk.props.limits;
    if (!g_vk.phys || !w || !h || src->format == VK_FORMAT_UNDEFINED ||
        w > limits->maxImageDimension2D || h > limits->maxImageDimension2D ||
        w > limits->maxFramebufferWidth || h > limits->maxFramebufferHeight ||
        w > limits->maxViewportDimensions[0] || h > limits->maxViewportDimensions[1] ||
        (double)w > limits->viewportBoundsRange[1] || (double)h > limits->viewportBoundsRange[1])
        return false;

    VkImageCreateInfo ci = ui_image_info(src, w, h);
    VkExtent2D extent = ui_format_extent(&ci);
    return w <= extent.width && h <= extent.height;
}

static bool ui_extent_supported(const TexBackend *c) {
    return c && c->width < g.out_w && c->height < g.out_h && ui_target_supported(c, g.out_w, g.out_h);
}

static bool ui_enlarges(const TexBackend *c, uint32_t w, uint32_t h) {
    if (!c || !w || !h) return false;
    // Leave room for the rounding of a fitted viewport in either direction.
    return c->width <= (uint64_t)w + 1 && c->height <= (uint64_t)h + 1 &&
           ((uint64_t)c->width + 1 < w || (uint64_t)c->height + 1 < h) && ui_target_supported(c, w, h);
}

static void ups_capture(void);

static bool ups_trace_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("LARECOMP_UPS_TRACE") != NULL;
    return enabled;
}

static bool late_cut_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("LARECOMP_UPS_LATE_CUT");
        enabled = !env || strcmp(env, "0") != 0;
        if (!enabled) LOG("[ups] late cut disabled by LARECOMP_UPS_LATE_CUT=0\n");
    }
    return enabled;
}

// The current evaluate occurs at the cut. A successfully presented native-size
// or subnative scene can qualify the next frame to move its cut.
static struct {
    int requested_provider, quality;
    bool ready;
} scene_boundary;

void ups_scene_boundary_reset(void) { scene_boundary.ready = false; }

static bool scene_boundary_ready(const TexBackend *c) {
    return late_cut_enabled() && c && scene_boundary.ready && scene_boundary.requested_provider == g_settings.upscaler &&
           scene_boundary.quality == temporal_quality() &&
           g.last_rw == c->width && g.last_rh == c->height && g.last_ow == g.out_w && g.last_oh == g.out_h;
}

static bool scene_draw_eligible(NvnTexture *depth, UpsDrawState state) {
    // A zero front-face stencil comparison mask marks the boundary even with depth testing enabled.
    return depth == g.depth && (state.stencil_test ? state.stencil_compare != 0 : state.depth_test);
}

// Does this block of 16 floats look like a perspective view-projection (a w row that carries depth), as
// opposed to the 2D UI's orthographic transform?
static bool is_perspective(const float *m) {
    // the w row (m[3], m[7], m[11]) carries depth: a perspective camera, not a 2D / orthographic transform
    float w = fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]);
    return w > 1e-4f && isfinite(m[15]) && isfinite(m[0]) && fabsf(m[0]) > 1e-6f;
}

// the camera matrix at a 16-byte boundary in the first `max` floats of p (index, or -1)
static int find_vp(const float *p, uint64_t nfloats) {
    if (!g.vp_ok) return -1;
    for (uint64_t i = 0; i + 16 <= nfloats; i += 4)
        if (p[i] == g.vp[0] && p[i + 5] == g.vp[5] && !memcmp(p + i, g.vp, sizeof g.vp)) return (int)i;
    return -1;
}

// Entry point, called by exec.c draw_() for every draw before its render pass begins. It does three jobs:
//  1. Finds this frame's camera: the first G-buffer draw (3+ colour targets and a depth buffer) holds the view-projection
//     in its uniform buffer 3 (at float 0 on battle maps, float 4 in the monastery). The matrix gives the depth convention
//     (inverted / infinite), near plane and field of view.
//  2. Decides whether the draw is jittered: camera draws at the scene's size before the cut. true = exec.c shifts the
//     draw by ups_jitter_px() in clip space (the way the sub-pixel jitter reaches the image; upscale.h).
//  3. Detects the cut after tonemap, before the first draw that should use the already upscaled scene.
bool ups_draw(NvnTexture *color0, int ncolor, NvnTexture *depth, const UpsUbo *ubos, int n, UpsDrawState state) {
    // the camera: the G-buffer pass (3+ colour targets and a depth buffer), its first draw's cbuf 3. Battle maps have
    // the view-projection at its start; the monastery's exploration has a vec4 before it (byte 16).
    int vpo = -1;
    if (!g.vp_ok && ncolor >= 3 && depth && n > 0 && ubos[0].p)
        for (int o = 0; o <= 4 && vpo < 0; o += 4)
            if (ubos[0].size >= (uint64_t)(o + 16) * 4 && is_perspective(ubos[0].p + o)) vpo = o;
    if (vpo >= 0) {
        ups_ui_access(NULL, "3D camera appeared after menu draws");
        memcpy(g.vp, ubos[0].p + vpo, sizeof g.vp);
        g.vp_ok = true;
        // depth convention: an inverted infinite projection has z + w constant (GL depth: window depth = c / 2w)
        const float *m = g.vp;
        float zw = fabsf(m[2] + m[3]) + fabsf(m[6] + m[7]) + fabsf(m[10] + m[11]), wl = fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]);
        g.inverted = g.infinite = zw < 1e-3f * wl;
        bool minus_one = nvn_depth_mode() == 0;
        float c = m[14] + m[15];
        g.near_ = g.inverted ? (minus_one ? 0.5f * c : c) : 1.0f;
        if (!(g.near_ > 0)) g.near_ = 1.0f;
        float ly = sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]);  // |projection y scale| (rotation keeps lengths)
        g.fov = ly > 1e-6f ? 2.0f * atanf(1.0f / ly) : 1.0f;
    }
    if (!g.vp_ok) return false;
    bool use_temporal = ups_temporal_selected();
    if (!use_temporal && !ups_ui_requested()) return false;
    if (!g.gw && ncolor >= 3 && depth) { g.gw = depth->width; g.gh = depth->height; g.gdepth = depth; }  // (the scene's size, depth)
    bool cam = false;
    if (use_temporal)
        for (int i = 0; i < n && !cam; i++)
            if (ubos[i].p) cam = find_vp(ubos[i].p, (ubos[i].size < 1024 ? ubos[i].size : 1024) / 4) >= 0;
    NvnTexture *t = color0 ? color0 : depth;
    // jittered: camera draws at the scene's size before the cut (G-buffer, lighting's transparents), not shadow maps,
    // offscreen views or anything drawn into the presented image after the tonemap
    bool jit = use_temporal && cam && !g.armed && g.jitter_on && t && t->width == g.gw && t->height == g.gh;
    if (ncolor >= 3 && depth) { g.n_gb++; g.n_gb_cam += jit; }
    if (!color0) return jit;
    bool scene = g.armed && color0 == g.scene;
    bool delay_cut = scene && !g.cut && (use_temporal ? scene_boundary_ready(color0->backend)
                                                    : ui_enlarges(color0->backend, g.ui_w, g.ui_h));
    bool trace = ups_trace_enabled();
    if (trace && scene && g.cut && g.late_cut && scene_draw_eligible(depth, state)) {
        if (g.eligible_after_cut++ == 0)
            LOG("[ups] warning: frame %llu eligible scene draw after the late cut: depth_test %d stencil_test %d stencil_compare %#x camera_match %d\n",
                (unsigned long long)renderer_present_count() + 1, state.depth_test, state.stencil_test,
                (unsigned)state.stencil_compare, cam);
    }
    if (!delay_cut && !renderer_texture_presented(color0)) return jit;
    if (trace && g.nseq < (int)sizeof g.seq - 2) {  // (trace) draws into the presented image: 3 camera, 2 not
        if (g.cut && !g.seq_cut) { g.seq[g.nseq++] = '|'; g.seq_cut = true; }
        g.seq[g.nseq++] = cam ? '3' : '2';
    }
    // The first draw into the presented image is the tonemap of the lit scene.
    if (!g.armed) {
        if (g.gdepth && color0->width == g.gw && color0->height == g.gh) { g.armed = true; g.scene = color0; g.depth = g.gdepth; }
        return jit;
    }
    if (scene && !g.cut) {
        if (trace && use_temporal) g.late_cut = delay_cut;
        if (delay_cut && scene_draw_eligible(depth, state)) {
            bool jitter = use_temporal && cam && g.jitter_on;
            if (trace && use_temporal) { g.kept++; g.kept_jittered += jitter; }
            return jitter;
        }
        if (use_temporal) ups_capture();
        else g.cut = true;
    }
    return false;
}

// This frame's jitter in render pixels (+y down), for a jittered draw (see ups_draw).
void ups_jitter_px(float *x, float *y) {
    if (g.used_idx < 0) g.used_idx = (int)g.jidx;
    *x = g.jx; *y = g.jy;
}

// Negative texture mip LOD bias for sub-native temporal upscaling, scoped to jittered 3D scene draws.
float ups_mip_lod_bias(uint32_t rw, uint32_t rh) {
    if (!g.jitter_on || !ups_temporal_selected()) return 0.0f;
    static int bias_enabled = -1;
    if (bias_enabled < 0) {
        const char *setting = getenv("LARECOMP_MIP_BIAS");
        bias_enabled = !setting || strcmp(setting, "0") != 0;
        if (!bias_enabled) LOG("[upscale] extra temporal mip LOD bias disabled by LARECOMP_MIP_BIAS=0\n");
    }
    if (!bias_enabled) return 0.0f;
    float scale = 1.0f;
    if (g.out_w && g.out_h && rw && rh) {
        float sx = (float)rw / (float)g.out_w;
        float sy = (float)rh / (float)g.out_h;
        scale = sx < sy ? sx : sy;
    } else {
        scale = (float)ups_quality_scale_for(g_settings.upscaler, temporal_quality());
    }
    if (!(scale > 0.0f) || scale >= 0.995f) return 0.0f;
    return log2f(scale);
}

// Halton(2, 3) sample i (1-based), centred: (-0.5, 0.5)
static float halton(uint32_t i, uint32_t b) {
    float f = 1, r = 0;
    while (i) { f /= (float)b; r += f * (float)(i % b); i /= b; }
    return r - 0.5f;
}

// ================================================================== GPU passes: images, pipelines
// Images of their own: 0 snapshot (the presented image's format), 1 motion vectors (RG16F), 2 depth (R32F),
// 3 UI mask (R8), 4 output (RGBA8, storage)
enum { IMG_SNAP, IMG_MV, IMG_DEPTH, IMG_MASK, IMG_OUT, IMG_COMP, IMG_BG, IMG_XESS_IN, IMG_XESS_OUT, IMG_N };
static TexBackend imgs[IMG_N];
static uint64_t xess_last_use;  // timeline value of the last recorded use of the XeSS context or linear images

// One of this module's own images (imgs[]): created on first use, recreated when the size or format changes.
static TexBackend *ups_image(int i, uint32_t w, uint32_t h, VkFormat f) {
    TexBackend *d = &imgs[i];
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (i != IMG_SNAP && i != IMG_BG && i != IMG_XESS_IN) u |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (i == IMG_MV || i == IMG_DEPTH || i == IMG_MASK || i == IMG_OUT || i == IMG_COMP || i == IMG_XESS_IN)
            u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = u};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkResult result = vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL);
        if (result != VK_SUCCESS && (i == IMG_XESS_IN || i == IMG_XESS_OUT)) {
            LOG("[xess] linear %s image allocation at %ux%u returned %d\n",
                i == IMG_XESS_IN ? "input" : "output", w, h, result);
            d->image = VK_NULL_HANDLE;
            d->mem = VK_NULL_HANDLE;
            return NULL;
        }
        VK_CHECK(result);
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// A view of one of our images (or of a game depth image, with VK_IMAGE_ASPECT_DEPTH_BIT).
static VkImageView view_of(TexBackend *b, VkImageAspectFlags aspect) {
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, aspect);
}

// The XeSS post pass returns gamma-encoded RGBA8 for scanout and legacy composition.
// Blitting into an sRGB attachment uses the SDK's linear output because Vulkan encodes it automatically.
static TexBackend *ups_scene_blit_source(VkFormat dst) {
    if (g_settings.upscaler == UPSCALE_XESS && (dst == VK_FORMAT_R8G8B8A8_SRGB || dst == VK_FORMAT_B8G8R8A8_SRGB)) {
        xess_last_use = vk_pending_seq();
        return &imgs[IMG_XESS_OUT];
    }
    return &imgs[IMG_OUT];
}

// ================================================================== output-resolution game UI
// Keep the game's low-resolution images intact. Only attachment views after the scene cut are redirected;
// sampled textures retain their own sizes/scales (glyph atlases must not inherit the scene's scale).
// Late 3D overlays remain in order with 2D draws and use a nearest-resampled copy of BOTH depth and stencil.
// Restricted to single-sample, single-layer, base-level attachments; LARECOMP_OUTPUT_UI=1 opts in.
#define UI_DEPTHS 4
typedef enum { UI_MENU, UI_SPATIAL, UI_TEMPORAL } UiSceneResult;
static struct {
    NvnTexture *color, *depth[UI_DEPTHS];
    VkImage base_image, depth_base[UI_DEPTHS];
    uint32_t base_w, base_h;
    bool depth_stale[UI_DEPTHS];
    const UiDepthCopy *depth_copy[UI_DEPTHS];
    TexBackend image, ds[UI_DEPTHS];
    bool active, blocked;
    bool nearest_seed;
    UiSceneResult result;
    int selection, quality, antialias, sharpness, spatial_mode;
    VkImage synced_scene;   // guest image written with this frame's composed scene
    VkImage filtered_base;  // a drawless re-present can still use the composed guest image
    const char *reason;
    char depth_reason[96];
    unsigned nd, draws;
    bool dirty, retained;
} ui;

bool ups_ui_active(void) { return ui.active; }
bool ups_ui_pending(void) {
    return ui.active || ui.retained || ui.synced_scene || (!ui.dirty && ui.filtered_base) || g.vp_ok || g.last_upscaled;
}
void ups_ui_touch(void) { ui.dirty = true; }
void ups_ui_color_replaced(VkImage image) {
    if (ui.synced_scene == image) ui.synced_scene = VK_NULL_HANDLE;
    if (ui.filtered_base == image) ui.filtered_base = VK_NULL_HANDLE;
}

// Settings > Video "Sharp menus and text" (g_settings.output_ui, default off), read each time so the menu toggles it
// live; LARECOMP_OUTPUT_UI=1 / =0 overrides it for the session (testers), LARECOMP_UPS_SHIFT turns it off.
int ups_ui_forced(void) {  // 1 / 0: set by the environment for this session; -1: the setting decides
    static int forced = -2;  // (read once: environment lookups are costly on the renderer hot path)
    if (forced == -2) {
        const char *value = getenv("LARECOMP_OUTPUT_UI");
        forced = getenv("LARECOMP_UPS_SHIFT") ? 0 : value && *value ? strcmp(value, "0") != 0 : -1;
        if (forced >= 0) LOG("[output-ui] %s for this session (LARECOMP_OUTPUT_UI / LARECOMP_UPS_SHIFT)\n", forced ? "on" : "off");
    }
    return forced;
}

bool ups_ui_requested(void) {
    int f = ups_ui_forced();
    return f >= 0 ? f != 0 : g_settings.output_ui;
}

bool ups_ui_enabled(void) {
    return ups_ui_requested() && (!g.vp_ok || (g.armed && g.cut));
}

static const char *ui_image_restriction(const TexBackend *b) {
    if (!b || !b->image) return "missing image";
    if (b->samples != 1) return "requires a single sample";
    if (b->layers != 1) return "requires a single layer";
    if (b->depth != 1) return "requires image depth of 1";
    if (b->levels != 1) return "requires a single mip level";
    if (b->base_type != VK_IMAGE_VIEW_TYPE_2D) return "requires a 2D image view";
    return NULL;
}

static VkFormatFeatureFlags ui_format_features(const TexBackend *b) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &p);
    return p.optimalTilingFeatures;
}

static bool ui_blittable(const TexBackend *b) {
    if (ui_image_restriction(b)) return false;
    VkFormatFeatureFlags want = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (b->aspect == VK_IMAGE_ASPECT_COLOR_BIT) want |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (ui_format_features(b) & want) == want;
}

static bool ui_image(TexBackend *b, TexBackend *src, uint32_t w, uint32_t h) {
    if (!ui_target_supported(src, w, h)) return false;
    if (b->image && (b->width != w || b->height != h || b->format != src->format)) {
        vk_views_forget(b);
        vk_defer_image(b->image, b->mem);
        b->image = VK_NULL_HANDLE; b->mem = VK_NULL_HANDLE;
    }
    if (b->image) return true;
    VkImageCreateInfo ci = ui_image_info(src, w, h);
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL) != VK_SUCCESS) return false;
    b->image_generation = 0;
    b->width = w; b->height = h; b->format = src->format; b->aspect = src->aspect;
    b->depth = b->layers = b->levels = b->samples = 1; b->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_cmd(), b->image, b->aspect);
    return true;
}

static bool ui_base_matches(const TexBackend *base) {
    return base && base->image && base->image == ui.base_image && base->width == ui.base_w && base->height == ui.base_h;
}

static bool ui_depth_matches(unsigned slot, const TexBackend *depth) {
    return depth && depth->image && depth->image == ui.depth_base[slot] &&
           depth->width == ui.base_w && depth->height == ui.base_h;
}

// Keep the guest copies coherent without resolving or recreating a backing. A replacement may hold newer draws.
static bool ui_sync(void) {
    if (!ui.active) return true;
    TexBackend *base = ui.color->backend;
    if (!ui_base_matches(base)) return false;
    vk_end_pass();
    vk_ui_blit(&ui.image, base, VK_FILTER_LINEAR);
    if (ui.result != UI_MENU) ui.synced_scene = base->image;
    bool ok = true;
    for (unsigned i = 0; i < ui.nd; i++) {
        if (ui.depth_stale[i]) continue;
        TexBackend *depth = ui.depth[i]->backend;
        ok &= ui_depth_matches(i, depth) && vk_ui_depth_copy(ui.depth_copy[i], &ui.ds[i], depth);
    }
    return ok;
}

static void ui_legacy_state(const char *reason) {
    ui.active = false; ui.blocked = true;
    ui.reason = reason;
    extern uint32_t vk_view_gen;
    vk_view_gen++;
}

static void ui_use_legacy(const char *reason) {
    ui_sync();
    ui_legacy_state(reason);
}

static void ui_fallback(const char *reason) {
    if (ui.blocked) return;
    ui_use_legacy(reason);
    static unsigned logs;
    if (logs++ < 12) LOG("[output-ui] legacy fallback: %s\n", reason);
}

static bool ui_depth_reject(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(ui.depth_reason, sizeof ui.depth_reason, format, args);
    va_end(args);
    ui_use_legacy(ui.depth_reason);

    // Give depth problems a separate allowance and log each distinct reason once.
    static char logged[16][sizeof ui.depth_reason];
    static size_t count;
    for (size_t i = 0; i < count; i++)
        if (!strcmp(logged[i], ui.depth_reason)) return false;
    if (count < sizeof logged / sizeof logged[0]) {
        memcpy(logged[count++], ui.depth_reason, sizeof ui.depth_reason);
        LOG("[output-ui] legacy fallback: %s\n", ui.depth_reason);
    }
    return false;
}

static bool ui_depth_supported(unsigned slot, const NvnTexture *depth, const NvnTexture *color,
                               const TexBackend *d, const TexBackend *c) {
    if (slot == UI_DEPTHS) return ui_depth_reject("depth slot limit (%u of %u used)", slot, (unsigned)UI_DEPTHS);
    if (depth->width != color->width || depth->height != color->height)
        return ui_depth_reject("depth guest extent %ux%u, expected %ux%u", depth->width, depth->height,
                               color->width, color->height);
    const char *restriction = ui_image_restriction(d);
    if (restriction) return ui_depth_reject("depth image %s", restriction);
    if (d->width != c->width || d->height != c->height)
        return ui_depth_reject("depth backing extent %ux%u, expected %ux%u", d->width, d->height, c->width, c->height);
    if (!(d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
        return ui_depth_reject("depth VkFormat %d lacks a depth aspect (0x%x)", d->format, d->aspect);
    VkFormatFeatureFlags features = ui_format_features(d);
    ui.depth_copy[slot] = vk_ui_depth_plan(d->format, d->aspect, features);
    if (ui.depth_copy[slot]) return true;
    VkFormatFeatureFlags missing = (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT) & ~features;
    if (missing) {
        const char *features = missing == VK_FORMAT_FEATURE_BLIT_SRC_BIT ? "BLIT_SRC" :
                               missing == VK_FORMAT_FEATURE_BLIT_DST_BIT ? "BLIT_DST" : "BLIT_SRC and BLIT_DST";
        return ui_depth_reject("depth VkFormat %d missing %s", d->format, features);
    }
    return ui_depth_reject("depth VkFormat %d has no usable transfer", d->format);
}

void ups_ui_reject(const char *reason) { if (ui.active || ups_ui_enabled()) ui_fallback(reason); }

void ups_ui_access(NvnTexture *t, const char *reason) {
    ui.dirty = true;
    if (!ui.active) return;
    if (!t) { ui_fallback(reason); return; }
    if (t == ui.color) { ui_fallback(reason); return; }
    for (unsigned i = 0; i < ui.nd; i++)
        if (t == ui.depth[i]) { ui_fallback(reason); return; }
}

void ups_texture_destroyed(NvnTexture *t) {
    if (ui.active) {
        bool used = ui.color == t;
        for (unsigned i = 0; i < ui.nd; i++) used |= ui.depth[i] == t;
        if (used) ups_ui_access(t, "promoted texture finalized");
    }
    const TexBackend *b = t->backend;
    if (b) {
        if (ui.base_image == b->image) ui.retained = false;
        ups_ui_color_replaced(b->image);
    }
    if (ui.color == t) ui.color = NULL;
    if (g.scene == t || g.depth == t) {
        g.scene = g.depth = NULL;
        g.armed = g.cut = g.up_ok = false;
    }
    if (g.gdepth == t) {
        g.gdepth = NULL;
        g.gw = g.gh = 0;
    }
}

void ups_ui_prepare(NvnTexture *color, int ncolor, NvnTexture *depth, bool plain_views, bool draw) {
    if (draw) ui.dirty = true;
    if (!ups_ui_enabled()) { if (ui.active) ui_fallback("output UI unavailable"); return; }
    if (ui.blocked) return;
    if (!color || !renderer_texture_presented(color)) {
        // The game also clears/reuses this depth in depth-only or offscreen passes. Let those keep their own
        // target size, synchronize before them, then reload before the next output-size overlay uses it.
        for (unsigned i = 0; ui.active && i < ui.nd; i++)
            if (depth == ui.depth[i] && !ui.depth_stale[i]) {
                vk_end_pass();
                TexBackend *d = depth->backend;
                if (!ui_depth_matches(i, d) || !vk_ui_depth_copy(ui.depth_copy[i], &ui.ds[i], d)) {
                    ui_depth_reject("depth VkFormat %d cannot sync for offscreen pass", ui.ds[i].format);
                    return;
                }
                ui.depth_stale[i] = true;
                extern uint32_t vk_view_gen; vk_view_gen++;
            }
        return;
    }
    bool gameplay = g.vp_ok;
    if (!ui.active && (!draw || (gameplay && g.scene != color))) return;
    if (ncolor != 1 || !plain_views) { ui_fallback(ncolor != 1 ? "multiple color attachments" : "attachment view"); return; }
    if (ui.active && color != ui.color) { ui_fallback("second presented target"); return; }
    TexBackend *c = vk_tex(color, true);
    if (ui.active && !ui_base_matches(c)) { ui_fallback("scene backing changed"); return; }
    uint32_t w = g.ui_w, h = g.ui_h;
    if (!ui_enlarges(c, w, h)) return;
    bool reconstructed = gameplay && g.up_ok;
    if (reconstructed && (c->image != g.up_image || !ui_extent_supported(c) || g.up_ow != w || g.up_oh != h ||
                          g.up_selection != g_settings.upscaler)) return;
    bool start = !ui.active;
    if (start) {
        if (!ui_blittable(c) || c->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { ui_fallback("unsupported color image"); return; }
        if (gameplay && c->format != VK_FORMAT_R8G8B8A8_UNORM && c->format != VK_FORMAT_B8G8R8A8_UNORM &&
            c->format != VK_FORMAT_R8G8B8A8_SRGB && c->format != VK_FORMAT_B8G8R8A8_SRGB) {
            ui_fallback("unsupported gameplay color format");
            return;
        }
        vk_end_pass();
        if (!ui_image(&ui.image, c, w, h)) { ui_fallback("color allocation"); return; }
        ui.nd = ui.draws = 0;
    }
    if (depth) {
        unsigned i = 0;
        while (i < ui.nd && ui.depth[i] != depth) i++;
        if (i == ui.nd) {
            TexBackend *d = vk_tex(depth, true);
            if (!ui_depth_supported(i, depth, color, d, c)) return;
            vk_end_pass();
            if (!ui_image(&ui.ds[i], d, w, h)) {
                ui_depth_reject("depth allocation failed for VkFormat %d at %ux%u", d->format, w, h);
                return;
            }
            if (!vk_ui_depth_copy(ui.depth_copy[i], d, &ui.ds[i])) {
                ui_depth_reject("depth VkFormat %d cannot copy into UI attachment", d->format);
                return;
            }
            ui.ds[i].image_generation = 0;  // the slot may have held another texture even at the same extent
            ui.depth[i] = depth;
            ui.depth_base[i] = d->image;
            ui.depth_stale[i] = false;
            ui.nd++;
            extern uint32_t vk_view_gen;
            vk_view_gen++;
        }
        else {
            TexBackend *d = depth->backend;
            if (!ui_depth_matches(i, d)) {
                ui_depth_reject("depth backing changed");
                return;
            }
            if (ui.depth_stale[i]) {
                vk_end_pass();
                if (!vk_ui_depth_copy(ui.depth_copy[i], d, &ui.ds[i])) {
                    ui_depth_reject("depth VkFormat %d cannot reload UI attachment", ui.ds[i].format);
                    return;
                }
                ui.ds[i].image_generation = 0;
                ui.depth_stale[i] = false;
                extern uint32_t vk_view_gen; vk_view_gen++;
            }
        }
    }
    if (start) {
        ui.result = !gameplay ? UI_MENU : reconstructed ? UI_TEMPORAL : UI_SPATIAL;
        ui.nearest_seed = g.ui_nearest;
        ui.selection = g_settings.upscaler;
        ui.quality = temporal_quality();
        ui.antialias = g_settings.antialias;
        ui.sharpness = g_settings.sharpness;
        ui.spatial_mode = ui.result == UI_SPATIAL ? ups_effective_upscaler() : 0;
        if (gameplay)
            vk_seed_gameplay_ui(vk_cmd(), c, &ui.image, reconstructed ? &imgs[IMG_OUT] : NULL,
                                g.out_w, g.out_h, ui.nearest_seed, ui.spatial_mode);
        else
            vk_ui_blit(c, &ui.image, ui.nearest_seed ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        ui.image.image_generation = 0;
        ui.color = color;
        ui.base_image = c->image;
        ui.base_w = c->width;
        ui.base_h = c->height;
        ui.active = true;
        static bool format_logged[UI_TEMPORAL + 1];
        if (!format_logged[ui.result]) {
            const char *path = ui.result == UI_MENU ? "menu" : reconstructed ? "gameplay temporal" : "gameplay spatial";
            LOG("[output-ui] %s promotion: guest VkFormat %d, present view %s\n",
                path, c->format, gameplay ? "raw colour" : "guest colour");
            format_logged[ui.result] = true;
        }
        extern uint32_t vk_view_gen;
        vk_view_gen++;
    }
    if (draw) ui.draws++;
}

TexBackend *ups_ui_attachment(NvnTexture *t, NvnTexture *color, int ncolor) {
    if (!ui.active || ncolor != 1 || color != ui.color || !t || !ui_base_matches(ui.color->backend)) return NULL;
    if (t == ui.color) return &ui.image;
    for (unsigned i = 0; i < ui.nd; i++)
        if (t == ui.depth[i] && ui_depth_matches(i, t->backend)) return &ui.ds[i];
    return NULL;
}

TexBackend *ups_ui_sample(NvnTexture *t) {
    for (unsigned i = 0; ui.active && i < ui.nd; i++)
        if (t == ui.depth[i] && ui.depth_stale[i]) return NULL;
    return ups_ui_attachment(t, ui.color, 1);
}

static VkPipelineLayout pl;
static VkDescriptorSetLayout sl;

// fullscreen pass `fs` writing n colour targets of the given formats
static VkPipeline ups_pipeline(const char *fs, int n, const VkFormat *fmt) {
    static struct { const char *fs; VkPipeline p; } cache[6];
    for (size_t i = 0; i < sizeof cache / sizeof *cache; i++)
        if (cache[i].p && !strcmp(cache[i].fs, fs)) return cache[i].p;
    if (!pl) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &sl));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 96};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &pl));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba[2] = {{.colorWriteMask = 0xF}, {.colorWriteMask = 0xF}};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = (uint32_t)n, .pAttachments = cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = (uint32_t)n,
                                        .pColorAttachmentFormats = fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pl};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (size_t i = 0; i < sizeof cache / sizeof *cache; i++)
        if (!cache[i].p) { cache[i].fs = fs; cache[i].p = p; break; }
    return p;
}

// fullscreen pass: srcs (bindings 0, 1) -> dst[0..n-1] (all the same size), push constants pc (96 bytes)
static void ups_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int nsrc, TexBackend **dst, int n, const float *pc,
                     bool linear) {
    VkFormat fmt[2] = {dst[0]->format, n > 1 ? dst[1]->format : VK_FORMAT_UNDEFINED};
    VkPipeline pipe = ups_pipeline(fs, n, fmt);
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca[2];
    for (int i = 0; i < n; i++)
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view_of(dst[i], VK_IMAGE_ASPECT_COLOR_BIT),
                                            .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst[0]->width, dst[0]->height}},
                          .layerCount = 1, .colorAttachmentCount = (uint32_t)n, .pColorAttachments = ca};
    vkCmdBeginRendering(cb, &ri);
    VkDescriptorSet set = vk_alloc_set(sl);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < 3; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(linear), srcs[i < nsrc ? i : 0], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, 3, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)dst[0]->width, (float)dst[0]->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst[0]->width, dst[0]->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 96, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
}

static void inverse4(const double *m, double *o) {  // column-major 4x4 (cofactors)
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    det = det != 0 ? 1.0 / det : 0;
    for (int i = 0; i < 16; i++) o[i] = inv[i] * det;
}

static bool ups_run_at_cut(VkCommandBuffer cb, TexBackend *c);  // (below the backends)

// The cut (ups_draw): the scene image snapshotted (for the UI mask), its depth copied to R32F and camera motion
// vectors made, before the first UI draw records.
static void ups_capture(void) {
    g.cut = true;
    TexBackend *c = g.scene ? vk_tex(g.scene, true) : NULL, *d = g.depth ? vk_tex(g.depth, true) : NULL;
    if (!c || !c->image || !d || !d->image || !(d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || d->width != c->width || d->height != c->height) {
        g.armed = false;  // (not a scene we can use: this frame goes the plain way)
        return;
    }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    TexBackend *snap = ups_image(IMG_SNAP, c->width, c->height, c->format);
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {c->width, c->height, 1}};
    vkCmdCopyImage(cb, c->image, VK_IMAGE_LAYOUT_GENERAL, snap->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    // motion: (uv, depth) -> this frame's world -> the previous frame's clip -> its uv; mv = previous - current
    double cur[16], icur[16], r[16];
    for (int i = 0; i < 16; i++) cur[i] = g.vp[i];
    inverse4(cur, icur);
    const double *prev = g.prev_ok ? g.prev : cur;
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++) {
            double s = 0;
            for (int k = 0; k < 4; k++) s += prev[k * 4 + row] * icur[col * 4 + k];
            r[col * 4 + row] = s;
        }
    float pc[24] = {0};
    for (int i = 0; i < 16; i++) pc[i] = (float)r[i];
    pc[16] = nvn_depth_mode() == 0 ? 1.0f : 0.0f;
    int u = g_settings.upscaler;
    if (u == UPSCALE_XESS) {
        pc[17] = 1.0f;  // XeSS consumes camera motion in render pixels; FSR and DLSS keep backward UV deltas.
        // On the camera axis z_clip = a * w_clip + b, so z_ndc = a + b / w_clip.
        // A positive b means depth decreases with distance, including finite reverse-Z projections.
        double zw = cur[2] * cur[3] + cur[6] * cur[7] + cur[10] * cur[11];
        double ww = cur[3] * cur[3] + cur[7] * cur[7] + cur[11] * cur[11];
        g.xess_reversed_depth = ww > 0.0 && cur[14] - (zw / ww) * cur[15] > 0.0;
    }
    pc[18] = 1.0f / (float)c->width;
    pc[19] = 1.0f / (float)c->height;
    TexBackend *mv = ups_image(IMG_MV, c->width, c->height, VK_FORMAT_R16G16_SFLOAT);
    TexBackend *dc = ups_image(IMG_DEPTH, c->width, c->height, VK_FORMAT_R32_SFLOAT);
    VkImageView in[1] = {view_of(d, VK_IMAGE_ASPECT_DEPTH_BIT)};
    TexBackend *out[2] = {mv, dc};
    ups_pass(cb, "ups_mv.frag", in, 1, out, 2, pc, false);
    g.rw = c->width;
    g.rh = c->height;
    g.up_ok = ups_run_at_cut(cb, c);
}

// ================================================================== backends
#ifdef _WIN32
// LoadLibrary of a DLL that sits next to fe3hrecomp.exe (the FSR provider DLL, copied there by the Makefile).
static HMODULE load_next_to_exe(const char *name) {
    char p[1100];
    if (plat_exe_path(p, sizeof p - 64)) {
        char *s = strrchr(p, '\\'), *f = strrchr(p, '/');
        if (f > s) s = f;
        if (s) { snprintf(s + 1, sizeof p - (size_t)(s + 1 - p), "%s", name); HMODULE h = LoadLibraryA(p); if (h) return h; }
    }
    return LoadLibraryA(name);
}

static bool next_to_exe_attributes(const char *name, DWORD *attributes) {
    char p[1100];
    if (!plat_exe_path(p, sizeof p - 64)) return false;
    char *s = strrchr(p, '\\'), *f = strrchr(p, '/');
    if (f && (!s || f > s)) s = f;
    if (!s) return false;
    snprintf(s + 1, sizeof p - (size_t)(s + 1 - p), "%s", name);
    *attributes = GetFileAttributesA(p);
    return true;
}

// The settings UI only reports a missing file when its location is known.
static bool present_next_to_exe(const char *name) {
    DWORD attributes;
    return !next_to_exe_attributes(name, &attributes) || attributes != INVALID_FILE_ATTRIBUTES;
}

static VkFormat rgba_unorm(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f; }
#endif  // _WIN32

#ifdef HAS_FFX
// ---------------------------------------------------------------- AMD FSR 3 / 4 (FidelityFX API)
static struct {
#ifdef _WIN32
    HMODULE dll;
#endif
    bool tried, ok;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    ffxContext ctx;
    int kind;                 // UPSCALE_FSR3 / UPSCALE_FSR4 the context was made for
    uint32_t ow, oh, rw, rh, flags;
    bool fsr4_ok, fsr4_checked;
    bool fsr4_absent;           // a complete provider enumeration found no 4.x version
    int last_requested, last_result;  // the most recent scene attempt and its actual upscaler
    bool faulted;  // a call into the DLL raised an exception (ffx_run_guarded)
    char ver[32];
} fx;

#ifdef _WIN32
// After the menu's Get AMD FSR put the DLL in (runtime/addons.c), a run that found none tries it again.
static int fx_gen;
static void ffx_retry_check(void) {
    if (fx.tried && !fx.ok && !fx.faulted && !fx.dll && addons_generation(ADDON_FSR) != fx_gen) {
        LOG("[fsr] amd_fidelityfx_upscaler_vk.dll is there now: trying it\n");
        fx.tried = false;
    }
}
#endif

static void ffx_msg(uint32_t type, const wchar_t *m) { LOG("[fsr] %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", m); }

// Loads amd_fidelityfx_upscaler_vk.dll (Windows) or binds the statically linked MIT FSR 3.1.6 library (Linux).
static bool ffx_load(void) {
    if (fx.tried) return fx.ok;
    fx.fsr4_absent = false;
    fx.tried = true;
#ifdef _WIN32
    fx_gen = addons_generation(ADDON_FSR);
    fx.dll = load_next_to_exe("amd_fidelityfx_upscaler_vk.dll");
    if (!fx.dll) { LOG("[fsr] amd_fidelityfx_upscaler_vk.dll not found\n"); return false; }
    fx.create = (PfnFfxCreateContext)(void *)GetProcAddress(fx.dll, "ffxCreateContext");
    fx.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(fx.dll, "ffxDestroyContext");
    fx.query = (PfnFfxQuery)(void *)GetProcAddress(fx.dll, "ffxQuery");
    fx.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(fx.dll, "ffxDispatch");
    fx.ok = fx.create && fx.destroy && fx.query && fx.dispatch;
    if (!fx.ok) LOG("[fsr] amd_fidelityfx_upscaler_vk.dll: entry points missing\n");
#else
    fx.create = ffxCreateContext;
    fx.destroy = ffxDestroyContext;
    fx.query = ffxQuery;
    fx.dispatch = ffxDispatch;
    fx.ok = true;
#endif
    return fx.ok;
}

// the provider version id for FSR `major` (3 or 4), 0 when no usable match was found
static uint64_t ffx_version(int major, char *name, size_t nn) {
    if (major == 4) fx.fsr4_absent = false;
    VkDeviceContext dc = {g_vk.dev, g_vk.phys, vkGetDeviceProcAddr};
    uint64_t n = 0;
    struct ffxQueryDescGetVersions q = {.header = {.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS},
                                        .createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, .device = &dc, .outputCount = &n};
    if (fx.query(NULL, &q.header) != FFX_API_RETURN_OK || !n) return 0;
    uint64_t ids[16] = {0};
    const char *names[16] = {0};
    uint64_t available = n, capacity = n > 16 ? 16 : n;
    n = capacity;
    q.versionIds = ids;
    q.versionNames = names;
    if (fx.query(NULL, &q.header) != FFX_API_RETURN_OK) return 0;
    bool complete = available == n && n <= capacity;
    if (n > capacity) n = capacity;
    static bool logged;
    for (uint64_t i = 0; i < n && !logged; i++) LOG("[fsr] provider %s\n", names[i] ? names[i] : "?");
    logged = true;
    for (uint64_t i = 0; i < n; i++) {
        const char *version = names[i];
        if (version && version[0] == '0' + major) { snprintf(name, nn, "%s", version); return ids[i]; }
        if (major == 4 && complete)
            complete = ids[i] && version && version[0] >= '0' && version[0] <= '9' && version[1] == '.';
    }
    if (major == 4) fx.fsr4_absent = complete;
    return 0;
}

// Destroys the FidelityFX upscale context (waits for the GPU first).
static void ffx_destroy(void) {
    if (!fx.ctx) return;
    vkDeviceWaitIdle(g_vk.dev);
    fx.destroy(&fx.ctx, NULL);
    fx.ctx = NULL;
}

// The FidelityFX context for this upscaler kind, output size, render size and flags; (re)created when any of them
// changes. FSR 4 asks for the 4.x provider, FSR 3 for the 3.x one. (The render size too: a quality change replaces the
// input images, and FSR 4 kept running on a context from before crashed inside the DLL going from Balanced back to
// Quality - RX 9070, 2026-11-14. Guess: a new image with an old one's handle. A quality change now costs a context.)
static bool ffx_context(int kind, uint32_t ow, uint32_t oh, uint32_t rw, uint32_t rh, uint32_t flags) {
    if (fx.ctx && fx.kind == kind && fx.ow == ow && fx.oh == oh && fx.rw == rw && fx.rh == rh && fx.flags == flags)
        return true;
    ffx_destroy();
    char name[32] = "";
    uint64_t id = ffx_version(kind == UPSCALE_FSR4 ? 4 : 3, name, sizeof name);
    if (!id) { LOG("[fsr] no FSR %d provider in the DLL\n", kind == UPSCALE_FSR4 ? 4 : 3); return false; }
    struct ffxOverrideVersion ov = {.header = {.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION}, .versionId = id};
    struct ffxCreateContextDescUpscaleVersion ver = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, .pNext = &ov.header},
                                                     .version = FFX_UPSCALER_VERSION};
    struct ffxCreateBackendVKDesc be = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, .pNext = &ver.header},
                                        .deviceContext = {g_vk.dev, g_vk.phys, vkGetDeviceProcAddr}};
    struct ffxCreateContextDescUpscale cd = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, .pNext = &be.header},
                                             .flags = flags, .maxRenderSize = {ow, oh}, .maxUpscaleSize = {ow, oh}, .fpMessage = ffx_msg};
    ffxReturnCode_t r = fx.create(&fx.ctx, &cd.header, NULL);
    if (r != FFX_API_RETURN_OK) {
        LOG("[fsr] FSR %s: context creation failed (%u)\n", name, r);
        fx.ctx = NULL;
        return false;
    }
    fx.kind = kind; fx.ow = ow; fx.oh = oh; fx.rw = rw; fx.rh = rh; fx.flags = flags;
    snprintf(fx.ver, sizeof fx.ver, "%s", name);
    LOG("[fsr] FSR %s context: %ux%u -> %ux%u\n", name, rw, rh, ow, oh);
    return true;
}

// Vulkan image format -> FidelityFX surface format.
static uint32_t ffx_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8A8_SRGB: return FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_UNORM: return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
    case VK_FORMAT_R16G16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
    case VK_FORMAT_R32_SFLOAT: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
    case VK_FORMAT_R8_UNORM: return FFX_API_SURFACE_FORMAT_R8_UNORM;
    default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

// Wraps one of our images as a FidelityFX resource (uav: the upscaler writes it).
static struct FfxApiResource ffx_res(TexBackend *b, bool uav) {
    struct FfxApiResource r = {.resource = (void *)b->image, .state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS};
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffx_format(b->format);
    r.description.width = b->width;
    r.description.height = b->height;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.usage = uav ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
    return r;
}

// Runs FSR 3 / FSR 4 from the scene snapshot into `out` (window size), recording into the game's command buffer.
// The jitter is handed over in render pixels with the sign of the image shift (exec.c draw_); motion vectors are in uv units
// scaled by the render size; the UI is not part of the input (it is drawn over the result afterwards).
static bool ffx_run(VkCommandBuffer cb, int kind, TexBackend *color, TexBackend *out, bool reset, float dt_ms) {
    if (!ffx_load()) return false;
    uint32_t flags = (g.inverted ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0) | (g.infinite ? FFX_UPSCALE_ENABLE_DEPTH_INFINITE : 0) |
                     FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
    if (!ffx_context(kind, out->width, out->height, g.rw, g.rh, flags)) return false;
    struct ffxDispatchDescUpscale d = {.header = {.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE}, .commandList = cb};
    d.color = ffx_res(color, false);
    d.depth = ffx_res(&imgs[IMG_DEPTH], false);
    d.motionVectors = ffx_res(&imgs[IMG_MV], false);
    // (no reactive mask: the input is the scene alone, the UI is laid over the result - ups_comp)
    d.output = ffx_res(out, true);
    const char *jf = getenv("LARECOMP_UPS_JFLIP");  // (test) "x" / "y" / "xy": the jitter handed over negated
    d.jitterOffset.x = jf && strchr(jf, 'x') ? -g.jx : g.jx;
    d.jitterOffset.y = jf && strchr(jf, 'y') ? -g.jy : g.jy;
    d.motionVectorScale.x = (float)g.rw;
    d.motionVectorScale.y = (float)g.rh;
    d.renderSize.width = g.rw;
    d.renderSize.height = g.rh;
    d.upscaleSize.width = out->width;
    d.upscaleSize.height = out->height;
    d.enableSharpening = false;  // (exec.c's RCAS: Video tab "Sharpening")
    d.frameTimeDelta = dt_ms;
    d.preExposure = 1.0f;
    d.reset = reset;
    d.cameraNear = g.near_;
    d.cameraFar = g.infinite ? 1e9f : g.near_ * 1e5f;
    d.cameraFovAngleVertical = g.fov;
    d.viewSpaceToMetersFactor = 0.01f;  // (the game's units look like centimetres)
    d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    ffxReturnCode_t r = fx.dispatch(&fx.ctx, &d.header);
    if (r != FFX_API_RETURN_OK) {
        static int n;
        if (n++ < 5) LOG("[fsr] dispatch failed (%u)\n", r);
        return false;
    }
    return true;
}
#endif  // HAS_FFX

#ifdef _WIN32
// ---------------------------------------------------------------- crash guard
// A fault inside NVIDIA's or AMD's code must not take the game down; a failed upscaler falls back to AMD FSR 1
// (ups_effective_upscaler). Two layers:
//  1. every call into NGX or the FSR DLL runs under structured exception handling (seh_call): a hardware exception
//     (access violation, illegal instruction, ...) or a C++ exception thrown out of the library switches the upscaler
//     off for the rest of the run, with a log line and a menu message;
//  2. (DLSS) a marker file, <data root>\cache\dlss_guard.txt, for what SEH can't catch (a hang, a corrupted stack,
//     abort()): "running <fingerprint>" is written before the first call into NGX with a driver this machine hasn't
//     proved yet, and replaced by "ok <fingerprint>" after the first frame DLSS completes. If the next start finds
//     "running" for the same driver, the last start died inside NGX: it writes "blocked <fingerprint>" and DLSS stays
//     off - until the driver (its NGX core's fingerprint) changes, or the file is deleted.
// LARECOMP_NO_DLSS=1 switches DLSS off outright. Test hooks: LARECOMP_NGX_FAULT_TEST=init|create|eval|ffx faults on
// purpose at that call (an access violation), =hard ends the process inside init (what a crash that SEH can't catch
// leaves behind).
static LONG seh_filter(DWORD c) {
    switch (c) {
    case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_IN_PAGE_ERROR: case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION: case EXCEPTION_INT_DIVIDE_BY_ZERO: case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_DATATYPE_MISALIGNMENT: case 0xE06D7363:  // (a C++ exception out of the library)
        return EXCEPTION_EXECUTE_HANDLER;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }
}

// Where the last caught exception happened, for the log line (seh_describe): the faulting instruction and, for an
// access violation, what it tried to do; seh_phase names the call that was running (set before each one).
static void *seh_pc;
static ULONG_PTR seh_av[2];
static DWORD seh_navi;
static const char *seh_phase = "";
static LONG seh_note(EXCEPTION_POINTERS *e) {
    seh_pc = e->ExceptionRecord->ExceptionAddress;
    seh_navi = e->ExceptionRecord->NumberParameters >= 2 ? 2 : 0;
    if (seh_navi) seh_av[0] = e->ExceptionRecord->ExceptionInformation[0], seh_av[1] = e->ExceptionRecord->ExceptionInformation[1];
    return seh_filter(e->ExceptionRecord->ExceptionCode);
}
static void seh_describe(char *out, size_t n) {
    char m[MAX_PATH] = "?";
    plat_module_name((uint64_t)(uintptr_t)seh_pc, m, sizeof m);
    const char *base = m;
    for (const char *q = m; *q; q++) if (*q == '\\' || *q == '/') base = q + 1;
    HMODULE h = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)seh_pc, &h);
    int k = snprintf(out, n, "during %s, at %s+%#llx", seh_phase, base,
                     (unsigned long long)((uintptr_t)seh_pc - (uintptr_t)h));
    if (seh_navi && k > 0 && (size_t)k < n)
        snprintf(out + k, n - (size_t)k, " (%s %#llx)", seh_av[0] == 1 ? "writing" : seh_av[0] == 8 ? "executing" : "reading",
                 (unsigned long long)seh_av[1]);
}

// Runs fn(arg). false: it raised a hardware or C++ exception (its code in *code); the library's state is then unknown
// and the caller must not call it again.
static bool seh_call(void (*fn)(void *), void *arg, DWORD *code) {
    DWORD c = 0;
    __try {
        fn(arg);
        return true;
    } __except (c = GetExceptionCode(), seh_note(GetExceptionInformation())) {
        if (code) *code = c;
        return false;
    }
}

static void fault_test(const char *where) {  // (test hook, see above)
    static const char *want = (const char *)1;
    if (want == (const char *)1) want = getenv("LARECOMP_NGX_FAULT_TEST");
    if (!want || strcmp(want, where)) {
        if (want && !strcmp(want, "hard") && !strcmp(where, "init")) TerminateProcess(GetCurrentProcess(), 0x7e57);
        return;
    }
    LOG("[dlss] fault test: crashing at %s on purpose\n", where);
    *(volatile int *)0 = 1;
}

// ---------------------------------------------------------------- NVIDIA DLSS (through fe3h-dlss.dll)
// The game has no NVIDIA code in it. fe3h-dlss.dll (runtime/dlss/: our own bridge, linked with NVIDIA's NGX library
// from NVIDIA's DLSS SDK) is built on the player's PC after they accept NVIDIA's licence (the menu's "Get NVIDIA
// DLSS", runtime/addons.c), or by the Makefile when the SDK is in third_party/DLSS. It is loaded at start-up if it is
// next to the exe, with nvngx_dlss.dll (NVIDIA's DLSS itself); NGX needs Vulkan extensions when the device is made,
// so DLSS fetched during a run is used from the next start.
static struct {
    bool tried, ok, init_tried, init_ok;
    HMODULE dll;
    Fe3hDlssGuardFixFn guard_fix;
    Fe3hDlssRequiredExtensionsFn req_ext;
    Fe3hDlssInitFn init;
    Fe3hDlssCreateFn create;
    Fe3hDlssEvaluateFn evaluate;
    Fe3hDlssReleaseFn release;
    bool feat;
    uint32_t rw, rh, ow, oh;
    int inverted;
    int q;         // the feature's FE3H_DLSS_* quality
    // crash guard (see above)
    wchar_t core_file[MAX_PATH];  // the driver's NGX core (only its fingerprint is used: NVIDIA's library loads it)
    char fp[48];                  // its fingerprint (size - last write time): a driver update changes it
    int fail;                     // NG_*: why DLSS is off (for the menu)
    bool guard_done, guard_pending;
} ng;
enum { NG_NONE, NG_NO_CORE, NG_DISABLED, NG_BLOCKED, NG_FAULT, NG_NO_BRIDGE, NG_OLD_BRIDGE };

static void guard_file(char *out, size_t n) { snprintf(out, n, "%s\\cache\\dlss_guard.txt", rt_data_root()); }

static void guard_write_raw(const char *state, const char *fp) {
    char p[1100];
    guard_file(p, sizeof p);
    char dir[1100];
    snprintf(dir, sizeof dir, "%s\\cache", rt_data_root());
    CreateDirectoryA(dir, NULL);
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fprintf(f, "%s %s\n", state, fp);
    fclose(f);
}
static void guard_write(const char *state) { guard_write_raw(state, ng.fp); }
static void guard_remove(void) {
    char p[1100];
    guard_file(p, sizeof p);
    DeleteFileA(p);
}

static void guard_read(char *state, size_t sn, char *fp, size_t fn) {
    state[0] = fp[0] = 0;
    char p[1100];
    guard_file(p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    char a[32] = "", b[64] = "";
    if (fscanf(f, "%31s %63s", a, b) >= 1) {
        snprintf(state, sn, "%s", a);
        snprintf(fp, fn, "%s", b);
    }
    fclose(f);
}

// Reads the guard file once. false: the last start died inside NGX with this same core (it is marked "blocked"), or it
// was blocked before: don't call into the core at all.
static bool ngx_guard_check(void) {
    if (ng.guard_done) return ng.fail != NG_BLOCKED;
    ng.guard_done = true;
    char st[16], fp[48];
    guard_read(st, sizeof st, fp, sizeof fp);
    bool same = !strcmp(fp, ng.fp);
    if (!strcmp(st, "running") && same) {
        LOG("[dlss] the last start died inside the NGX core (%s): DLSS stays off for this driver (delete %s\\cache\\dlss_guard.txt to try again)\n",
            ng.fp, rt_data_root());
        guard_write("blocked");
    }
    if ((!strcmp(st, "running") || !strcmp(st, "blocked")) && same) {
        if (strcmp(st, "running")) LOG("[dlss] off: blocked after a crash with this driver (%s); delete %s\\cache\\dlss_guard.txt to try again\n", ng.fp, rt_data_root());
        ng.fail = NG_BLOCKED;
        return false;
    }
    return true;
}

// Before the first call into the core that does real work (init): leaves "running" behind until the first frame
// completes (ngx_run_guarded) - unless this core is already proven on this machine ("ok" with its fingerprint).
static void ngx_guard_arm(void) {
    if (ng.guard_pending) return;
    char st[16], fp[48];
    guard_read(st, sizeof st, fp, sizeof fp);
    if (!(!strcmp(st, "ok") && !strcmp(fp, ng.fp))) {
        guard_write("running");
        ng.guard_pending = true;
    }
}

static void ngx_fault(const char *where, DWORD code) {
    char d[400];
    seh_describe(d, sizeof d);
    LOG("[dlss] exception %#lx inside NGX (%s, %s): DLSS is off, AMD FSR 1 is used instead\n", (unsigned long)code, where, d);
    ng.fail = NG_FAULT;
    ng.init_tried = true;
    ng.init_ok = false;
    ng.feat = false;  // (its state is unknown: not released)
    guard_write("blocked");
}

// NGX's required Vulkan extensions, guarded. false: unavailable (blocked, faulted, or an error return).
typedef struct { unsigned ni, nd; const char *const *ie, *const *de; int r; } ExtArgs;
static void ngx_req_ext_thunk(void *p) {
    ExtArgs *a = p;
    seh_phase = "RequiredExtensions";
    a->r = ng.req_ext(&a->ni, &a->ie, &a->nd, &a->de);
}
static bool ngx_required_extensions(ExtArgs *a) {
    memset(a, 0, sizeof *a);
    if (!ngx_guard_check()) return false;
    // (asked at every start, DLSS chosen or not: "running" only while this call is in flight, then the file is put
    // back as it was - a core that is never used must not end up marked as crashed)
    char st[16], fp[48];
    guard_read(st, sizeof st, fp, sizeof fp);
    bool proven = !strcmp(st, "ok") && !strcmp(fp, ng.fp);
    if (!proven && !ng.guard_pending) guard_write("running");
    DWORD code = 0;
    if (!seh_call(ngx_req_ext_thunk, a, &code)) { ngx_fault("required extensions", code); ng.ok = false; return false; }
    if (!proven && !ng.guard_pending) {
        if (st[0]) guard_write_raw(st, fp);
        else guard_remove();
    }
    return a->r == 0;
}

static bool ngx_core_path(wchar_t *out, DWORD n) {  // the NGX core's folder (registry, as NVIDIA's loader reads it)
    static const struct { const wchar_t *key, *val; } keys[] = {
        {L"System\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore", L"NGXPath"},
        {L"System\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath"},
        {L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath"}};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        HKEY k;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, keys[i].key, 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
        DWORD sz = n * sizeof(wchar_t), type = 0;
        LONG r = RegQueryValueExW(k, keys[i].val, NULL, &type, (BYTE *)out, &sz);
        RegCloseKey(k);
        if (r == ERROR_SUCCESS && type == REG_SZ && out[0]) return true;
    }
    return false;
}


// fe3h-dlss.dll next to the exe, if it is there (with nvngx_dlss.dll) and from this version of the bridge
// (FE3H_DLSS_API_VERSION). Loaded under the crash guard too, as RequiredExtensions is: NVIDIA's library runs its own
// start-up code then, so "running" is in the guard file while it loads (unless this core is proven), then put back.
static void ngx_bridge_thunk(void *p) {
    seh_phase = "loading fe3h-dlss.dll";
    *(HMODULE *)p = load_next_to_exe("fe3h-dlss.dll");
}
static bool ngx_bridge(void) {
    if (!present_next_to_exe("fe3h-dlss.dll") || !present_next_to_exe("nvngx_dlss.dll")) {
        ng.fail = NG_NO_BRIDGE;
        LOG("[dlss] fe3h-dlss.dll / nvngx_dlss.dll aren't there (the menu's Get NVIDIA DLSS sets them up)\n");
        return false;
    }
    if (!ngx_guard_check()) return false;
    char st[16], fp[48];
    guard_read(st, sizeof st, fp, sizeof fp);
    bool proven = !strcmp(st, "ok") && !strcmp(fp, ng.fp);
    if (!proven) guard_write("running");
    DWORD code = 0;
    if (!seh_call(ngx_bridge_thunk, &ng.dll, &code)) { ngx_fault("loading fe3h-dlss.dll", code); return false; }
    if (!proven) {
        if (st[0]) guard_write_raw(st, fp);
        else guard_remove();
    }
    if (!ng.dll) {
        ng.fail = NG_OLD_BRIDGE;
        LOG("[dlss] fe3h-dlss.dll doesn't load (error %lu): Get NVIDIA DLSS sets it up again\n", (unsigned long)GetLastError());
        return false;
    }
    Fe3hDlssApiFn api = (Fe3hDlssApiFn)(void *)GetProcAddress(ng.dll, "fe3h_dlss_api");
    Fe3hDlssSdkFn sdk = (Fe3hDlssSdkFn)(void *)GetProcAddress(ng.dll, "fe3h_dlss_sdk");
#define SYM(f, t, n) ng.f = (t)(void *)GetProcAddress(ng.dll, n)
    SYM(guard_fix, Fe3hDlssGuardFixFn, "fe3h_dlss_guard_fix");
    SYM(req_ext, Fe3hDlssRequiredExtensionsFn, "fe3h_dlss_required_extensions");
    SYM(init, Fe3hDlssInitFn, "fe3h_dlss_init");
    SYM(create, Fe3hDlssCreateFn, "fe3h_dlss_create");
    SYM(evaluate, Fe3hDlssEvaluateFn, "fe3h_dlss_evaluate");
    SYM(release, Fe3hDlssReleaseFn, "fe3h_dlss_release");
#undef SYM
    if (!api || api() != FE3H_DLSS_API_VERSION || !sdk || !ng.guard_fix || !ng.req_ext || !ng.init || !ng.create ||
        !ng.evaluate || !ng.release) {
        LOG("[dlss] fe3h-dlss.dll is from another version of the game (interface %d, this one %d): unused - Get NVIDIA DLSS "
            "builds it again\n", api ? api() : -1, FE3H_DLSS_API_VERSION);
        FreeLibrary(ng.dll);
        ng.dll = NULL;
        ng.fail = NG_OLD_BRIDGE;
        return false;
    }
    LOG("[dlss] fe3h-dlss.dll (DLSS SDK %s)\n", sdk());
    return true;
}

// Finds the driver's NGX core (registry) for the crash guard's fingerprint, then the bridge, once. false: not an
// NVIDIA driver (NGX is then never called), no bridge, or DLSS switched off.
static bool ngx_load(void) {
    if (ng.tried) return ng.ok;
    ng.tried = true;
    if (getenv("LARECOMP_NO_DLSS")) { ng.fail = NG_DISABLED; LOG("[dlss] off (LARECOMP_NO_DLSS)\n"); return false; }
    wchar_t dir[MAX_PATH];
    if (!ngx_core_path(dir, MAX_PATH)) { ng.fail = NG_NO_CORE; return false; }  // (not an NVIDIA driver)
    _snwprintf(ng.core_file, MAX_PATH, L"%ls\\_nvngx.dll", dir);
    if (GetFileAttributesW(ng.core_file) == INVALID_FILE_ATTRIBUTES) _snwprintf(ng.core_file, MAX_PATH, L"%ls\\nvngx.dll", dir);
    WIN32_FILE_ATTRIBUTE_DATA fad;  // the core's fingerprint: a driver update replaces the file (size and write time change)
    if (!GetFileAttributesExW(ng.core_file, GetFileExInfoStandard, &fad)) { ng.fail = NG_NO_CORE; return false; }
    snprintf(ng.fp, sizeof ng.fp, "%lx%08lx-%lx%08lx", (unsigned long)fad.nFileSizeHigh, (unsigned long)fad.nFileSizeLow,
             (unsigned long)fad.ftLastWriteTime.dwHighDateTime, (unsigned long)fad.ftLastWriteTime.dwLowDateTime);
    LOG("[dlss] NGX core %ls (%s)\n", ng.core_file, ng.fp);
    if (!ngx_bridge()) return false;
    int f = ng.guard_fix();
    if (f) LOG("[dlss] Control Flow Guard pointers pointed at data (MinGW runtime): replaced (%d)\n", f);
    ng.ok = true;
    return true;
}

static void ngx_log(const char *m) { LOG("[ngx] %s", m); }

// Initialises NGX (fe3h_dlss_init: our own project id) and checks that super sampling is available.
static bool ngx_init(void) {
    if (ng.init_tried) return ng.init_ok;
    ng.init_tried = true;
    if (!ngx_load()) return false;
    if (!ngx_guard_check()) return false;
    ngx_guard_arm();
    static wchar_t exe_dir[MAX_PATH] = L".", data[MAX_PATH];  // (static: NGX may keep the path list)
    GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
    wchar_t *s = wcsrchr(exe_dir, L'\\');
    if (s) *s = 0;
    _snwprintf(data, MAX_PATH, L"%ls\\cache", exe_dir);
    Fe3hDlssInit in = {g_vk.inst, g_vk.phys, g_vk.dev, (void *)vkGetInstanceProcAddr, (void *)vkGetDeviceProcAddr,
                       exe_dir, data, ngx_log, getenv("LARECOMP_DLSS_LOG") != NULL};
    fault_test("init");
    seh_phase = "Init_with_ProjectID";
    int avail = 0, upd = 0;
    int r = ng.init(&in, &avail, &upd);
    if (r) { LOG("[dlss] NGX init failed: %#x\n", (unsigned)r); return false; }
    LOG("[dlss] super sampling %s%s\n", avail ? "available" : "not available", upd ? " (needs a newer driver)" : "");
    ng.init_ok = avail != 0;
    return ng.init_ok;
}

// Releases the DLSS feature (waits for the GPU first).
static void ngx_release(void) {
    if (!ng.feat) return;
    vkDeviceWaitIdle(g_vk.dev);
    ng.release();
    ng.feat = false;
}

// One of our images, as the bridge takes it
static Fe3hDlssImage ngx_img(TexBackend *b) {
    return (Fe3hDlssImage){(uint64_t)(uintptr_t)b->image, (uint64_t)(uintptr_t)view_of(b, VK_IMAGE_ASPECT_COLOR_BIT),
                           (int32_t)b->format, b->width, b->height};
}

// Runs DLSS from the scene snapshot into `out` (window size). The feature is created when the sizes, flags or
// quality change; the preset follows the output / render ratio (DLAA at 1:1). Jitter and motion-vector scale are in
// render pixels, as in ffx_run(); no bias mask is given (the UI is not part of the input).
static bool ngx_run(VkCommandBuffer cb, TexBackend *color, TexBackend *out, bool reset, float dt_ms) {
    if (!ngx_init()) return false;
    int inv = g.inverted ? 1 : 0;
    if (!ng.feat || ng.ow != out->width || ng.oh != out->height || ng.rw != g.rw || ng.rh != g.rh || ng.inverted != inv) {
        ngx_release();
        // quality: DLAA at the same size, else the preset nearest the ratio (the render size is the menu's own)
        float ratio = (float)out->width / (float)g.rw;
        int q = ratio < 1.05f ? FE3H_DLSS_DLAA : ratio < 1.6f ? FE3H_DLSS_QUALITY : ratio < 1.85f ? FE3H_DLSS_BALANCED :
                ratio < 2.5f ? FE3H_DLSS_PERFORMANCE : FE3H_DLSS_ULTRA_PERFORMANCE;
        fault_test("create");
        seh_phase = "CreateFeature1";
        int r = ng.create(cb, g.rw, g.rh, out->width, out->height, q, inv);
        if (r) {
            LOG("[dlss] feature creation failed: %#x\n", (unsigned)r);
            ng.init_ok = false;  // (don't retry every frame)
            return false;
        }
        ng.feat = true;
        ng.rw = g.rw; ng.rh = g.rh; ng.ow = out->width; ng.oh = out->height; ng.inverted = inv; ng.q = q;
        LOG("[dlss] %ux%u -> %ux%u (quality %d)\n", g.rw, g.rh, out->width, out->height, q);
        reset = true;
    }
    static float sign = 0;
    if (sign == 0) sign = getenv("LARECOMP_DLSS_JITTER_FLIP") ? -1.0f : 1.0f;
    Fe3hDlssEval e = {ngx_img(color), ngx_img(out), ngx_img(&imgs[IMG_DEPTH]), ngx_img(&imgs[IMG_MV]),
                      sign * g.jx, sign * g.jy, (float)g.rw, (float)g.rh, g.rw, g.rh, reset, dt_ms};
    fault_test("eval");
    seh_phase = "EvaluateFeature_C";
    int r = ng.evaluate(cb, &e);
    if (r) {
        static int n;
        if (n++ < 5) LOG("[dlss] evaluate failed: %#x\n", (unsigned)r);
        return false;
    }
    return true;
}
#include "xess_backend.h"
#else
bool ups_xess_input_size(uint32_t ow, uint32_t oh, int q, uint32_t *iw, uint32_t *ih) {
    (void)ow; (void)oh; (void)q; (void)iw; (void)ih;
    return false;
}
bool ups_xess_instance_requirements(const char *const **exts, uint32_t *count, uint32_t *api) {
    (void)exts; (void)count; (void)api;
    return false;
}
bool ups_xess_device_requirements(const char *const **exts, uint32_t *count) {
    (void)exts; (void)count;
    return false;
}
bool ups_xess_device_features(VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan12Features *f12,
                              VkPhysicalDeviceVulkan13Features *f13, VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT *md,
                              bool mutable_ext) {
    (void)f; (void)f12; (void)f13; (void)md; (void)mutable_ext;
    return false;
}
void ups_xess_device_ready(void) {}
void ups_xess_reject(const char *reason) { (void)reason; }
void ups_xess_reset(void) {}
void ups_xess_retire_inactive(void) {}
#endif  // _WIN32

static char g_dbg[128];  // the last present's upscale, for the upscaler overlay (ups_overlay_line)
const char *ups_overlay_line(void) {
    int u = g_settings.upscaler;
    if (ui.retained && ups_ui_requested() && (ui.result == UI_MENU || ui.selection == u)) return g_dbg;
    if (!temporal(u)) return "";
    if (!ups_temporal_selected()) {
        static char fb[128];
#ifdef _WIN32
        if (u == UPSCALE_XESS) {
            const char *why = ups_xess_needs_restart() ? "restart required" : xs.failure;
            snprintf(fb, sizeof fb, "fallback: AMD FSR 1 (%s)", why ? why : "XeSS not ready");
            return fb;
        }
#endif
        snprintf(fb, sizeof fb, "fallback: AMD FSR 1 (%s off)", u == UPSCALE_DLSS ? "DLSS" : "FSR 3 / 4");
        return fb;
    }
#ifdef HAS_FFX
    if (u == fx.last_requested && fx.last_result == UPSCALE_FSR1)
        return "fallback: AMD FSR 1";
#endif
    return g_dbg;
}

#ifdef _WIN32
typedef enum { XESS_SETUP_NONE, XESS_SETUP_FILES, XESS_SETUP_RESTART, XESS_SETUP_PATH_ERROR } XessSetup;

static XessSetup xess_setup(void) {
    // A skipped or missing DLL can be offered on selection. Only startup can negotiate Vulkan for it.
    if (xs.disabled || (!xs.skipped && !xs.missing)) return XESS_SETUP_NONE;
    wchar_t path[4096];
    if (!xess_dll_path(path, sizeof path / sizeof *path)) return XESS_SETUP_PATH_ERROR;
    return xess_dll_present(path) ? XESS_SETUP_RESTART : XESS_SETUP_FILES;
}
#endif

bool ups_xess_needs_files(void) {
#ifdef _WIN32
    return xess_setup() == XESS_SETUP_FILES;
#else
    return false;
#endif
}

bool ups_xess_needs_restart(void) {
#ifdef _WIN32
    return xess_setup() == XESS_SETUP_RESTART;
#else
    return false;
#endif
}

// An NVIDIA GPU, but no fe3h-dlss.dll this game can use (none, another version's, or one that doesn't load): the
// menu offers Get NVIDIA DLSS (runtime/addons.c).
bool ups_dlss_needs_files(void) {
#ifdef _WIN32
    return ng.fail == NG_NO_BRIDGE || ng.fail == NG_OLD_BRIDGE;
#else
    return false;
#endif
}

// DLSS crashed (this run, or a start that died inside it: the guard file says "blocked" for this driver): the menu
// offers Set up NVIDIA DLSS again, the same setup as Get NVIDIA DLSS, which also clears the block (runtime/addons.c).
bool ups_dlss_crashed(void) {
#ifdef _WIN32
    return ng.fail == NG_BLOCKED || ng.fail == NG_FAULT;
#else
    return false;
#endif
}

bool ups_native_fsr3_supported(void) {
#ifdef HAS_NATIVE_FSR3
    return g_vk.native_fsr3_supported;
#else
    return false;
#endif
}

// A temporal upscaler (FSR 3 / FSR 4 / DLSS) is chosen and has not failed to load: exec.c and the menu ask this.
bool ups_temporal_selected(void) {
#ifdef _WIN32
    int u = g_settings.upscaler;
    if (!temporal(u)) return false;
    if (u == UPSCALE_XESS) return xs.negotiated && !xs.failure;
    if (u == UPSCALE_DLSS) return ng.ok && (!ng.init_tried || ng.init_ok);  // (loaded at start-up; started on first use)
    ffx_retry_check();
    return !fx.tried || fx.ok;
#elif defined(HAS_NATIVE_FSR3)
    return g_settings.upscaler == UPSCALE_FSR3 && g_vk.native_fsr3_supported && (!fx.tried || fx.ok);
#else
    return false;
#endif
}

// Why the chosen upscaler can't be used here (shown in the menu and the upscaler overlay), or "" when it works.
const char *ups_status(int u) {
#ifdef _WIN32
    if (u == UPSCALE_XESS) {
        XessSetup setup = xess_setup();
        if (setup == XESS_SETUP_RESTART)
            return "Restart the game to use Intel XeSS. Until then AMD FSR 1 is used.";
        if (setup == XESS_SETUP_FILES)
            return "libxess.dll is missing. AMD FSR 1 is used instead.";
        if (setup == XESS_SETUP_PATH_ERROR && !xs.failure)
            return "Can't locate the XeSS install folder. AMD FSR 1 is used instead.";
        if (xs.skipped && xs.disabled)
            return "XeSS blocked by LARECOMP_NO_XESS. AMD FSR 1 is used instead.";
        if (xs.failure) {
            static char reason[160];
            snprintf(reason, sizeof reason, "%s. AMD FSR 1 is used instead.", xs.failure);
            return reason;
        }
    } else if (u == UPSCALE_DLSS) {
        if (ng.fail == NG_DISABLED) return "NVIDIA DLSS is turned off (LARECOMP_NO_DLSS). AMD FSR 1 is used instead.";
        if ((ng.fail == NG_NO_BRIDGE || ng.fail == NG_OLD_BRIDGE || ng.fail == NG_BLOCKED || ng.fail == NG_FAULT) &&
            addons_generation(ADDON_DLSS))
            return "NVIDIA DLSS is set up: restart the game to use it. Until then AMD FSR 1 is used.";
        if (ng.fail == NG_BLOCKED)
            return "NVIDIA DLSS crashed the last time it started with this driver, so it is off. AMD FSR 1 is used instead. "
                   "Set up NVIDIA DLSS again (below) tries it once more; a driver update does too.";
        if (ng.fail == NG_FAULT)
            return "NVIDIA DLSS failed inside the driver and was switched off (see fe3hrecomp.log). AMD FSR 1 is used instead. "
                   "Set up NVIDIA DLSS again (below) tries it once more; a driver update does too.";
        if (ng.fail == NG_NO_BRIDGE)
            return "NVIDIA DLSS needs NVIDIA's DLSS files, which can't be included with the game. Get NVIDIA DLSS (below) "
                   "downloads them from NVIDIA and sets them up, once. Until then AMD FSR 1 is used.";
        if (ng.fail == NG_OLD_BRIDGE)
            return "NVIDIA DLSS was set up for another version of the game, or its files are damaged: Get NVIDIA DLSS (below) "
                   "sets it up again. "
                   "Until then AMD FSR 1 is used.";
        if (ng.fail == NG_NO_CORE || (ng.tried && !ng.ok)) return "NVIDIA DLSS needs an NVIDIA RTX GPU and driver. AMD FSR 1 is used instead.";
        if (ng.init_tried && !ng.init_ok) return "NVIDIA DLSS couldn't start on this GPU (see fe3hrecomp.log). AMD FSR 1 is used instead.";
    } else if (u == UPSCALE_FSR3 || u == UPSCALE_FSR4) {
        if (fx.faulted) return "AMD FSR 3 / 4 failed inside its DLL and was switched off (see fe3hrecomp.log). AMD FSR 1 is used instead.";
        if ((fx.tried && !fx.ok) || (!fx.tried && !present_next_to_exe("amd_fidelityfx_upscaler_vk.dll")))
            return "AMD FSR 3 / 4 need AMD's FidelityFX file, which can't be included with the game. Get AMD FSR (below) "
                   "downloads it from AMD and sets it up, once. Until then AMD FSR 1 is used.";
        if (u == fx.last_requested && fx.last_result == UPSCALE_FSR1)
            return "AMD FSR 3 / 4 couldn't upscale the scene. AMD FSR 1 is used instead.";
        if (u == UPSCALE_FSR4 && u == fx.last_requested && fx.last_result == UPSCALE_FSR3)
            return fx.fsr4_absent ? "AMD FSR 4 needs a supported AMD Radeon GPU: FSR 3 is used instead."
                                  : "AMD FSR 4 couldn't upscale the scene. AMD FSR 3 is used instead.";
    }
    return "";
#elif defined(HAS_NATIVE_FSR3)
    if (u == UPSCALE_FSR3) {
        if (!g_vk.native_fsr3_supported)
            return "Not supported on this GPU. AMD FSR 1 is used instead.";
        if (u == fx.last_requested && fx.last_result == UPSCALE_FSR1)
            return "AMD FSR 3 couldn't upscale the scene. AMD FSR 1 is used instead.";
        return "";
    }
    return temporal(u) ? "Not available on this platform. AMD FSR 1 is used instead." : "";
#else
    return temporal(u) ? "Not available on this platform. AMD FSR 1 is used instead." : "";
#endif
}

// What actually scales the image, including fallbacks. exec.c post_process uses this for the FSR 1 path;
// the render size stays the chosen quality level's (output_scale.c).
int ups_effective_upscaler(void) {
    int u = g_settings.upscaler;
#ifdef HAS_NATIVE_FSR3
    if (u == UPSCALE_FSR3 && !g_vk.native_fsr3_supported) return UPSCALE_FSR1;
#endif
#ifdef HAS_FFX
    // Keep the spatial fallback active while an add-on retry is waiting for its next scene cut.
    if (u == fx.last_requested && (fx.ok || fx.last_result == UPSCALE_FSR1))
        return fx.last_result;
#endif
    if (!temporal(u)) return u;
#ifdef _WIN32
    if (u == UPSCALE_XESS && xs.frame_failure) return UPSCALE_FSR1;
#endif
    return ups_temporal_selected() ? u : UPSCALE_FSR1;
}

bool ups_tracks_draws(void) {
    // Find the camera even for modes that do not jitter.
    if (ups_ui_requested()) return true;
    return ups_temporal_selected();
}

// ================================================================== the present
static void ui_frame_end(void) {
    if (ui.active) { extern uint32_t vk_view_gen; vk_view_gen++; }
    ui.active = ui.blocked = false;
    ui.color = NULL; ui.nd = ui.draws = 0;
    ui.reason = NULL;
}

void ups_guest_reset(void) {
    ui_frame_end();
    ui.retained = ui.dirty = false;
    ui.filtered_base = ui.synced_scene = VK_NULL_HANDLE;
    memset(&g, 0, sizeof g);
    g.used_idx = -1;
    g_dbg[0] = 0;
    ups_scene_boundary_reset();
}

void ups_ui_unavailable(void) {
    if (ui.active) ui_fallback("output UI unavailable");
    ui_frame_end();
    ui.retained = false;
    ui.synced_scene = VK_NULL_HANDLE;
    ui.filtered_base = VK_NULL_HANDLE;
    if (g_settings.upscaler == UPSCALE_XESS) g.prev_ok = g.last_upscaled = g.vp_ok = g.armed = g.cut = false;
}

static void frame_end(bool upscaled, uint32_t ow, uint32_t oh) {
    ui_frame_end();
    if (upscaled && g.vp_ok) {
        for (int i = 0; i < 16; i++) g.prev[i] = g.vp[i];
        g.prev_ok = true;
    } else if (!upscaled) g.prev_ok = false;
    g.last_upscaled = upscaled;
    g.last_upscaler = g_settings.upscaler;
    g.vp_ok = g.armed = g.cut = false;
    ui.synced_scene = VK_NULL_HANDLE;
    g.n_gb = g.n_gb_cam = 0;
    g.used_idx = -1;
    if (g.nseq && ups_trace_enabled()) {
        unsigned long long frame = (unsigned long long)renderer_present_count() + 1;
        g.seq[g.nseq] = 0;
        LOG("[ups] draws %s\n", g.seq);
        LOG("[ups] late cut frame %llu active %d kept %u jittered %u eligible_after %u\n",
            frame, g.late_cut, g.kept, g.kept_jittered, g.eligible_after_cut);
    }
    g.nseq = 0;
    g.seq_cut = false;
    g.late_cut = false;
    g.kept = g.kept_jittered = g.eligible_after_cut = 0;
    g.up_ok = false;
    g.gw = g.gh = 0;
    g.gdepth = NULL;
    g.scene = g.depth = NULL;
    // next frame's jitter (Halton 2, 3 over FSR's phase count for this ratio)
    g.jitter_on = ups_temporal_selected();
    if (g.jitter_on) {
        uint32_t rw = g.last_rw ? g.last_rw : ow, rh = g.last_rh ? g.last_rh : oh;
        float ratio = ow && rw ? (float)ow / (float)rw : 1.0f;
        uint32_t phases = (uint32_t)ceilf(8.0f * ratio * ratio);
        if (phases < 8) phases = 8;
        g.jidx = (g.jidx + 1) % phases;
        g.jx = halton(g.jidx + 1, 2);
        g.jy = halton(g.jidx + 1, 3);
        g.jnx = 2.0f * g.jx / (float)(rw ? rw : 1);
        g.jny = -2.0f * g.jy / (float)(rh ? rh : 1);
        const char *sh = getenv("LARECOMP_UPS_SHIFT");  // (test) "x,y": a fixed offset in render pixels, no upscaler
        if (sh) {
            g.jx = strtof(sh, (char **)&sh);
            g.jy = *sh == ',' ? strtof(sh + 1, NULL) : 0;
            g.jnx = 2.0f * g.jx / (float)(rw ? rw : 1);
            g.jny = -2.0f * g.jy / (float)(rh ? rh : 1);
        }
    }
}

// ---------------------------------------------------------------- guarded runs (see the crash guard above)
#ifdef _WIN32  // (seh_call, DWORD: Windows only, like the upscalers)
typedef struct { VkCommandBuffer cb; TexBackend *color, *out; bool reset; float dt; int kind; bool ok; } RunArgs;
static void ngx_run_thunk(void *p) {
    RunArgs *a = p;
    a->ok = ngx_run(a->cb, a->color, a->out, a->reset, a->dt);
}
static void ffx_run_thunk(void *p) {
    RunArgs *a = p;
    fault_test("ffx");
    a->ok = ffx_run(a->cb, a->kind, a->color, a->out, a->reset, a->dt);
}

// ngx_run() under the crash guard: a fault inside the core switches DLSS off for good (ngx_fault), and the first
// frame that completes marks this core as proven in the guard file.
static bool ngx_run_guarded(VkCommandBuffer cb, TexBackend *color, TexBackend *out, bool reset, float dt) {
    RunArgs a = {cb, color, out, reset, dt, 0, false};
    DWORD code = 0;
    if (!seh_call(ngx_run_thunk, &a, &code)) { ngx_fault("run", code); return false; }
    if (a.ok && ng.guard_pending) { guard_write("ok"); ng.guard_pending = false; }
    return a.ok;
}

// ffx_run() under SEH: a fault inside the FidelityFX DLL switches FSR 3 / FSR 4 off for the rest of the run.
static bool ffx_run_guarded(VkCommandBuffer cb, int kind, TexBackend *color, TexBackend *out, bool reset, float dt) {
    RunArgs a = {cb, color, out, reset, dt, kind, false};
    DWORD code = 0;
    if (!seh_call(ffx_run_thunk, &a, &code)) {
        char d[400];
        seh_phase = "the FidelityFX calls";
        seh_describe(d, sizeof d);
        LOG("[fsr] exception %#lx inside the FidelityFX DLL (%s): FSR 3 / FSR 4 are off, AMD FSR 1 is used instead\n",
            (unsigned long)code, d);
        fx.tried = true;  // (so ups_temporal_selected() sees it even if the fault came before the DLL was loaded)
        fx.ok = false;
        fx.faulted = true;
        fx.fsr4_absent = false;
        fx.ctx = NULL;  // (its state is unknown: not destroyed)
        return false;
    }
    return a.ok;
}

#endif  // _WIN32

// At the cut (ups_capture): the upscaler on the scene alone (render size -> the window size of the last present),
// and its result written back into the game's image, so the UI that follows blends over a still scene instead of a
// jittered one (semi-transparent UI edges shimmered when the UI was laid over the result afterwards).
static bool ups_run_at_cut(VkCommandBuffer cb, TexBackend *c) {
#ifdef HAS_FFX
    int u = g_settings.upscaler;
#ifdef _WIN32
    xs.frame_failure = NULL;
#endif
    uint32_t ow = g.out_w, oh = g.out_h;
    if (!ow || !oh || getenv("LARECOMP_UPS_SHIFT")) return false;
    if (c->width > ow + 1 || c->height > oh + 1) {
#ifdef _WIN32
        if (u == UPSCALE_XESS) xs.frame_failure = "input larger than XeSS output";
#endif
        return false;
    }
    TexBackend *out = ups_image(IMG_OUT, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
    bool reset = !g.last_upscaled || !g.prev_ok || g.rw != g.last_rw || g.rh != g.last_rh || ow != g.last_ow || oh != g.last_oh;
    if (u == UPSCALE_XESS) reset |= g.last_upscaler != u;
    if (ups_trace_enabled())
        LOG("[ups] reset %d (last %d prev %d) jitter %.3f %.3f (idx %u) gbuffer draws %d jittered %d drawn with idx %d\n", reset,
            g.last_upscaled, g.prev_ok, g.jx, g.jy, g.jidx, g.n_gb, g.n_gb_cam, g.used_idx);
    int quality = temporal_quality();
    uint64_t now = SDL_GetTicksNS();
    float dt = g.t_prev ? (float)((now - g.t_prev) / 1e6) : 16.7f;
    g.t_prev = now;
    if (dt > 100) dt = 100;
    bool ok = false;
#ifdef _WIN32
    if (u == UPSCALE_DLSS) ok = ngx_run_guarded(cb, &imgs[IMG_SNAP], out, reset, dt);
    else if (u == UPSCALE_XESS) ok = xess_run(cb, &imgs[IMG_SNAP], out, reset);
    else {
        if (u == UPSCALE_FSR4 && !(fx.fsr4_checked && !fx.fsr4_ok)) {
            ok = ffx_run_guarded(cb, UPSCALE_FSR4, &imgs[IMG_SNAP], out, reset, dt);
            // Cache the provider result only after loading the DLL, so installing the add-on can still enable FSR 4.
            if (!fx.fsr4_checked && fx.ok) {
                fx.fsr4_checked = true;
                fx.fsr4_ok = ok;
                if (!ok) LOG("[fsr] FSR 4 unavailable: trying FSR 3\n");
            }
        }
        // Retry FSR 3 on every scene frame while FSR 4 is unavailable.
        if (u == UPSCALE_FSR3 || (!ok && fx.ok))
            ok = ffx_run_guarded(cb, UPSCALE_FSR3, &imgs[IMG_SNAP], out, reset, dt);
        fx.last_requested = u;
        fx.last_result = ok ? fx.kind : UPSCALE_FSR1;
    }
#else
    if (u == UPSCALE_FSR3) {
        ok = ffx_run(cb, UPSCALE_FSR3, &imgs[IMG_SNAP], out, reset, dt);
        fx.last_requested = u;
        fx.last_result = ok ? fx.kind : UPSCALE_FSR1;
    }
#endif
    vk_full_barrier(cb);
    if (!ok) return false;
    scene_boundary.requested_provider = u;
    scene_boundary.quality = quality;
    g.up_selection = u;
    g.up_image = c->image;
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .dstOffsets = {{0, 0, 0}, {(int32_t)c->width, (int32_t)c->height, 1}}};
    TexBackend *scene = ups_scene_blit_source(c->format);
    vkCmdBlitImage(cb, scene->image, VK_IMAGE_LAYOUT_GENERAL, c->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
    // what the game's image holds before the UI: the UI mask is what differs from it at the present
    TexBackend *bg = ups_image(IMG_BG, c->width, c->height, c->format);
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {c->width, c->height, 1}};
    vkCmdCopyImage(cb, c->image, VK_IMAGE_LAYOUT_GENERAL, bg->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    vk_full_barrier(cb);
    g.up_ow = ow;
    g.up_oh = oh;
    if (u == UPSCALE_FSR4) u = fx.kind;  // log the FFX provider that dispatched
    static uint32_t lw, lh, low, loh;
    static int lu = -1;
    if (lw != c->width || lh != c->height || low != ow || loh != oh || lu != u)
        LOG("[upscale] %s %ux%u -> %ux%u\n", u == UPSCALE_XESS ? "xess" :
            u == UPSCALE_DLSS ? "dlss" : u == UPSCALE_FSR4 ? "fsr4" : "fsr3",
            c->width, c->height, ow, oh);
    lw = c->width; lh = c->height; low = ow; loh = oh; lu = u;
    return true;
#else
    (void)cb; (void)c;
    return false;
#endif
}

static bool ui_matches_present(uint32_t w, uint32_t h, bool nearest) {
    if (ui.image.width != w || ui.image.height != h || ui.nearest_seed != nearest) return false;
    if (ui.result == UI_MENU) return true;
    if (ui.selection != g_settings.upscaler || ui.sharpness != g_settings.sharpness) return false;
    if (ui.result == UI_TEMPORAL) return ui.quality == temporal_quality() && ups_temporal_selected();
    return ui.antialias == g_settings.antialias && ui.spatial_mode == ups_effective_upscaler();
}

static VkImageView ui_present_view(void) {
    return ui.result == UI_MENU ? view_of(&ui.image, VK_IMAGE_ASPECT_COLOR_BIT) : vk_raw_color_view(&ui.image);
}

// Returns a promoted attachment, the ordinary temporal result, or NULL for ordinary spatial scanout.
// Ends frame tracking and records the actual result for the overlay.
VkImageView ups_present(VkCommandBuffer cb, TexBackend *b, uint32_t ow, uint32_t oh,
                        uint32_t ui_ow, uint32_t ui_oh, bool ui_nearest, bool *skip_post) {
    VkImageView res = VK_NULL_HANDLE;
    *skip_post = false;
    // A paused re-present cannot qualify the next temporal scene.
    ups_scene_boundary_reset();
    // A paused game can re-present without new guest draws. The backing copy has lost raster detail.
    bool fitted = ui_base_matches(b) && ui_enlarges(b, ui_ow, ui_oh);
    if (ui.retained && !ui.dirty && ups_ui_requested() && fitted && ui_matches_present(ui_ow, ui_oh, ui_nearest)) {
        g.out_w = ow; g.out_h = oh;
        g.ui_w = ui_ow; g.ui_h = ui_oh;
        g.ui_nearest = ui_nearest;
        *skip_post = true;
        return ui_present_view();
    }
    ui.retained = false;
#ifdef _WIN32
    if (!g.cut && ui.dirty) xs.frame_failure = NULL;
#endif
    bool same_phase = (ui.result == UI_MENU) == !g.vp_ok;
    bool output_ui = ui.active && ups_ui_enabled() && fitted && ui.color->backend == b &&
                     same_phase && ui_matches_present(ui_ow, ui_oh, ui_nearest);
    if (!ui_sync()) {
        ui_legacy_state(ui_base_matches(ui.color->backend) ? "depth transfer failed at present" : "scene backing changed");
        output_ui = false;
    }
    bool synced_scene = b && b->image == ui.synced_scene;
    bool ok = false;
    if (g.armed && b && ups_temporal_selected() && !getenv("LARECOMP_UPS_SHIFT")) {
        if (!g.cut) ups_capture();  // (no UI after the scene this frame: the whole image is the scene)
        if (g.cut && g.armed && g.up_ok && g.scene && g.scene->backend == b && b->image == g.up_image &&
            g.up_selection == g_settings.upscaler && g.up_ow == ow && g.up_oh == oh &&
            g.rw == b->width && g.rh == b->height) {
            ok = true;
            if (!output_ui && !synced_scene) {
                vk_full_barrier(cb);
                static const VkComponentMapping id = {0};
                VkImageView fin = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
                if (b->width == ow && b->height == oh) res = fin;  // (DLAA / native AA: the game's image is the frame)
                else {  // the UI (what changed since the cut) over the upscaled scene, scaled up plainly
                    TexBackend *mask = ups_image(IMG_MASK, b->width, b->height, VK_FORMAT_R8_UNORM);
                    VkImageView in[2] = {fin, view_of(&imgs[IMG_BG], VK_IMAGE_ASPECT_COLOR_BIT)};
                    float pc[24] = {0};
                    TexBackend *mo[1] = {mask};
                    ups_pass(cb, "ups_mask.frag", in, 2, mo, 1, pc, false);
                    TexBackend *comp = ups_image(IMG_COMP, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
                    VkImageView ci[3] = {view_of(&imgs[IMG_OUT], VK_IMAGE_ASPECT_COLOR_BIT), fin, view_of(mask, VK_IMAGE_ASPECT_COLOR_BIT)};
                    TexBackend *co[1] = {comp};
                    ups_pass(cb, "ups_comp.frag", ci, 3, co, 1, pc, true);
                    res = view_of(comp, VK_IMAGE_ASPECT_COLOR_BIT);
                }
            }
        }
        if (g.cut && g.up_ok) { g.last_rw = g.rw; g.last_rh = g.rh; g.last_ow = g.up_ow; g.last_oh = g.up_oh; }
    }
    if (!ok && b) { g.last_rw = b->width; g.last_rh = b->height; }
    if (output_ui && ui.result == UI_TEMPORAL && !ok) {
        ui_legacy_state("temporal reconstruction unavailable");
        output_ui = false;
    }
    if (output_ui) res = ui_present_view();
    if (synced_scene) ui.filtered_base = b->image;
    else if (ui.dirty) ui.filtered_base = VK_NULL_HANDLE;
    *skip_post = output_ui || (!res && b && b->image == ui.filtered_base);
    {   // (upscaler overlay: what ran this frame)
        if (output_ui && ui.result == UI_MENU)
            snprintf(g_dbg, sizeof g_dbg, "native draws");
        else if (output_ui && ui.result == UI_SPATIAL)
            snprintf(g_dbg, sizeof g_dbg, "%s scene", ui.spatial_mode == UPSCALE_FSR1 ? "FSR 1"
                : ui.nearest_seed ? "Integer Scaling" : "bilinear");
        else if (!ups_temporal_selected()) g_dbg[0] = 0;
#ifdef _WIN32
        else {
            int u = g_settings.upscaler;
            if (!ok && u == UPSCALE_XESS && xs.frame_failure)
                snprintf(g_dbg, sizeof g_dbg, "fallback: AMD FSR 1 (%s)", xs.frame_failure);
            else if (!ok) snprintf(g_dbg, sizeof g_dbg, "idle (no 3D scene this frame)");
            else if (u == UPSCALE_XESS)
                snprintf(g_dbg, sizeof g_dbg, "XeSS-SR %u.%u.%u%s %ux%u -> %ux%u", xs.version.major, xs.version.minor,
                         xs.version.patch, xs.active.qualitySetting == XESS_QUALITY_SETTING_AA ? " (AA)" : "", g.rw, g.rh, ow, oh);
            else snprintf(g_dbg, sizeof g_dbg, "%s %ux%u -> %ux%u",
                          u == UPSCALE_DLSS ? (ng.q == FE3H_DLSS_DLAA ? "DLSS (DLAA)" : "DLSS")
                                            : fx.kind == UPSCALE_FSR4 ? "FSR 4" : "FSR 3",
                          g.rw, g.rh, ow, oh);
        }
#elif defined(HAS_NATIVE_FSR3)
        else if (!ok) snprintf(g_dbg, sizeof g_dbg, "idle (no 3D scene this frame)");
        else snprintf(g_dbg, sizeof g_dbg, "FSR 3 %ux%u -> %ux%u", g.rw, g.rh, ow, oh);
#else
        else g_dbg[0] = 0;
#endif
        if (output_ui) {
            size_t n = strlen(g_dbg);
            snprintf(g_dbg + n, sizeof g_dbg - n, "; UI %ux%u (%u draws)", ui_ow, ui_oh, ui.draws);
            static uint32_t lw, lh, lrw, lrh;
            static bool scene;
            bool scene_output = ui.result != UI_MENU;
            if (lw != ui_ow || lh != ui_oh || lrw != b->width || lrh != b->height || scene != scene_output)
                LOG("[output-ui] %s: scene %ux%u, UI attachment %ux%u, %u draws, %u depth/stencil copies\n",
                    scene_output ? "post-cut" : "menu", b->width, b->height, ui_ow, ui_oh, ui.draws, ui.nd);
            lw = ui_ow; lh = ui_oh; lrw = b->width; lrh = b->height; scene = scene_output;
        }
        else if (ui.blocked) {
            size_t n = strlen(g_dbg);
            snprintf(g_dbg + n, sizeof g_dbg - n, "; UI legacy: %s", ui.reason ? ui.reason : "unsupported pass");
        }
    }
    g.out_w = ow;  // (the next cut upscales to this)
    g.out_h = oh;
    g.ui_w = ui_ow; g.ui_h = ui_oh;
    g.ui_nearest = ui_nearest;
    scene_boundary.ready = ok && ((b->width < ow && b->height < oh) ||
                                  (b->width == ow && b->height == oh)) &&
                           scene_boundary.requested_provider == g_settings.upscaler &&
                           scene_boundary.quality == temporal_quality();
    ui.retained = output_ui;
    ui.dirty = false;
    if (!ok && ups_trace_enabled())
        LOG("[ups] not upscaled: armed %d cut %d vp %d b %ux%u\n", g.armed, g.cut, g.vp_ok, b ? b->width : 0, b ? b->height : 0);
    frame_end(ok, ow, oh);
    return res;
}

// ================================================================== device extensions (DLSS)
int ups_instance_extensions(const char **out, int max) {
#ifdef _WIN32
    if (!ngx_load()) return 0;
    ExtArgs x;
    if (!ngx_required_extensions(&x)) return 0;
    unsigned ni = x.ni, nd = x.nd;
    const char *const *ie = x.ie, *const *de = x.de;
    (void)nd; (void)de;
    int n = 0;
    for (unsigned i = 0; i < ni && n < max; i++) out[n++] = ie[i];
    return n;
#else
    (void)out; (void)max;
    return 0;
#endif
}

// The Vulkan device extensions DLSS asks for through NGX that this GPU also has (device.c adds them).
int ups_device_extensions(VkPhysicalDevice pd, const char **out, int max) {
#ifdef _WIN32
    if (!ngx_load()) return 0;
    ExtArgs x;
    if (!ngx_required_extensions(&x)) return 0;
    unsigned nd = x.nd;
    const char *const *de = x.de;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
    int n = 0;
    for (unsigned i = 0; i < nd && n < max; i++) {
        bool have = false;
        for (uint32_t j = 0; j < ne && !have; j++) have = !strcmp(ep[j].extensionName, de[i]);
        if (have) out[n++] = de[i];
        else LOG("[dlss] device extension %s missing\n", de[i]);
    }
    free(ep);
    return n;
#else
    (void)pd; (void)out; (void)max;
    return 0;
#endif
}
