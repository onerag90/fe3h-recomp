// Temporal upscalers: AMD FSR 3 / FSR 4 (FidelityFX SDK 2.4, amd_fidelityfx_upscaler_vk.dll: both in one signed DLL,
// picked by version override, through AMD's MIT-licensed API headers in third_party/fidelityfx) and NVIDIA DLSS (only
// in builds made with NVIDIA's DLSS SDK: UPS_DLSS, see below). Neither vendor's DLLs are in the repository or the
// releases: tools/fetch_ffx_sdk.sh / tools/fetch_dlss_sdk.sh fetch them after their licence is accepted. How the
// game's frame is turned into their inputs: upscale.h. Windows only (the DLLs); elsewhere nothing is selected and the
// callers keep their own path. (Jack's work, upstream of this project's own changes: upscaling.md.)
#include <SDL3/SDL_timer.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../../rt.h"
#include "../../platform.h"
#include "../../paths.h"
#include "../../settings.h"
#include "shaders.h"
#include "upscale.h"

#ifdef _WIN32
#include <windows.h>
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "vk/ffx_api_vk.h"
#include "ffx_upscale.h"
#ifdef UPS_DLSS
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_vk.h"
#endif
#endif

bool renderer_texture_presented(NvnTexture *t);
uint32_t nvn_depth_mode(void);
VkSampler vk_default_sampler(bool linear);

static bool temporal(int u) { return u == UPSCALE_FSR3 || u == UPSCALE_FSR4 || u == UPSCALE_DLSS; }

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
    uint32_t last_rw, last_rh, last_ow, last_oh;
    uint64_t t_prev;
    NvnTexture *gdepth;           // the G-buffer's depth (the scene depth)
    uint32_t gw, gh;              // the G-buffer's size this frame (camera draws there are jittered)
    int n_gb, n_gb_cam;           // (trace) G-buffer draws, those jittered
    char seq[512];                // (trace) this frame's draws into the presented image
    int nseq;
    bool seq_cut;
    bool up_ok;                   // the upscaler ran at this frame's cut (to up_ow x up_oh)
    uint32_t up_ow, up_oh, out_w, out_h;  // (out_: the last present's window size)
    int used_idx;                 // (trace) the jitter index the first jittered draw took (-1: none yet)
} g;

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
//  2. Decides whether the draw is jittered: camera draws at the scene's size before the cut. true = exec.c adds
//     ups_jitter_px() to the draw's viewport (the way the sub-pixel jitter reaches the image).
//  3. Detects the cut: the draw after the first draw into the presented image (the tonemap) calls ups_capture(), so
//     everything drawn later (3D overlays, the UI) is drawn unjittered over the already upscaled scene.
bool ups_draw(NvnTexture *color0, int ncolor, NvnTexture *depth, const UpsUbo *ubos, int n) {
    if (!ups_temporal_selected()) return false;
    // the camera: the G-buffer pass (3+ colour targets and a depth buffer), its first draw's cbuf 3. Battle maps have
    // the view-projection at its start; the monastery's exploration has a vec4 before it (byte 16).
    int vpo = -1;
    if (!g.vp_ok && ncolor >= 3 && depth && n > 0 && ubos[0].p)
        for (int o = 0; o <= 4 && vpo < 0; o += 4)
            if (ubos[0].size >= (uint64_t)(o + 16) * 4 && is_perspective(ubos[0].p + o)) vpo = o;
    if (vpo >= 0) {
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
    if (!g.gw && ncolor >= 3 && depth) { g.gw = depth->width; g.gh = depth->height; g.gdepth = depth; }  // (the scene's size, depth)
    bool cam = false;
    for (int i = 0; i < n && !cam; i++)
        if (ubos[i].p) cam = find_vp(ubos[i].p, (ubos[i].size < 1024 ? ubos[i].size : 1024) / 4) >= 0;
    NvnTexture *t = color0 ? color0 : depth;
    // jittered: camera draws at the scene's size before the cut (G-buffer, lighting's transparents), not shadow maps,
    // offscreen views or anything drawn into the presented image after the tonemap
    bool jit = cam && !g.armed && g.jitter_on && t && t->width == g.gw && t->height == g.gh;
    if (ncolor >= 3 && depth) { g.n_gb++; g.n_gb_cam += jit; }
    if (!color0 || !renderer_texture_presented(color0)) return jit;
    if (g.nseq < (int)sizeof g.seq - 2) {  // (trace) draws into the presented image: 3 camera, 2 not
        if (g.cut && !g.seq_cut) { g.seq[g.nseq++] = '|'; g.seq_cut = true; }
        g.seq[g.nseq++] = cam ? '3' : '2';
    }
    // The cut: right after the first draw into the presented image (the tonemap of the lit scene). Everything after
    // it - the 3D overlays (unit portraits, circles, tiles: drawn in a different order each frame, mixed with 2D
    // draws) and the UI - is drawn unjittered over the upscaled scene. (Cutting at the first 2D draw instead put some
    // overlays through the upscaler on some frames and not on others: they flickered between soft and sharp.)
    if (!g.armed) {
        if (g.gdepth && color0->width == g.gw && color0->height == g.gh) { g.armed = true; g.scene = color0; g.depth = g.gdepth; }
        return jit;
    }
    if (!g.cut && color0 == g.scene) {
        void ups_capture(void);
        ups_capture();
    }
    return false;
}

// This frame's jitter in render pixels (+y down), for the viewport of a jittered draw (see ups_draw).
void ups_jitter_px(float *x, float *y) {
    if (g.used_idx < 0) g.used_idx = (int)g.jidx;
    *x = g.jx; *y = g.jy;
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
enum { IMG_SNAP, IMG_MV, IMG_DEPTH, IMG_MASK, IMG_OUT, IMG_COMP, IMG_BG, IMG_N };  // (5: the upscaled scene + the UI)
static TexBackend imgs[IMG_N];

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
        if (i != IMG_SNAP) u |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (i == IMG_MV || i == IMG_DEPTH || i == IMG_MASK || i == IMG_COMP) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = u};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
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

static VkPipelineLayout pl;
static VkDescriptorSetLayout sl;

// fullscreen pass `fs` writing n colour targets of the given formats
static VkPipeline ups_pipeline(const char *fs, int n, const VkFormat *fmt) {
    static struct { const char *fs; VkPipeline p; } cache[4];
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].fs == fs) return cache[i].p;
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
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].p = p; break; }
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
void ups_capture(void) {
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

// Whether a DLL sits next to fe3hrecomp.exe, without loading it (the menu asks before the first upscaled frame).
static bool present_next_to_exe(const char *name) {
    char p[1100];
    if (!plat_exe_path(p, sizeof p - 64)) return true;  // (can't tell: say nothing)
    char *s = strrchr(p, '\\'), *f = strrchr(p, '/');
    if (f > s) s = f;
    if (!s) return true;
    snprintf(s + 1, sizeof p - (size_t)(s + 1 - p), "%s", name);
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
}

static VkFormat rgba_unorm(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f; }

// ---------------------------------------------------------------- AMD FSR 3 / 4 (FidelityFX API)
static struct {
    HMODULE dll;
    bool tried, ok;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    ffxContext ctx;
    int kind;                 // UPSCALE_FSR3 / UPSCALE_FSR4 the context was made for
    uint32_t ow, oh, rw, rh, flags;
    bool fsr4_ok, fsr4_checked;
    bool faulted;  // a call into the DLL raised an exception (ffx_run_guarded)
    char ver[32];
} fx;

static void ffx_msg(uint32_t type, const wchar_t *m) { LOG("[fsr] %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", m); }

// Loads amd_fidelityfx_upscaler_vk.dll and its four entry points, once. false: FSR 3 / FSR 4 unavailable.
static bool ffx_load(void) {
    if (fx.tried) return fx.ok;
    fx.tried = true;
    fx.dll = load_next_to_exe("amd_fidelityfx_upscaler_vk.dll");
    if (!fx.dll) { LOG("[fsr] amd_fidelityfx_upscaler_vk.dll not found\n"); return false; }
    fx.create = (PfnFfxCreateContext)(void *)GetProcAddress(fx.dll, "ffxCreateContext");
    fx.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(fx.dll, "ffxDestroyContext");
    fx.query = (PfnFfxQuery)(void *)GetProcAddress(fx.dll, "ffxQuery");
    fx.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(fx.dll, "ffxDispatch");
    fx.ok = fx.create && fx.destroy && fx.query && fx.dispatch;
    if (!fx.ok) LOG("[fsr] amd_fidelityfx_upscaler_vk.dll: entry points missing\n");
    return fx.ok;
}

// the provider version id for FSR `major` (3 or 4), 0 when the DLL has none
static uint64_t ffx_version(int major, char *name, size_t nn) {
    VkDeviceContext dc = {g_vk.dev, g_vk.phys, vkGetDeviceProcAddr};
    uint64_t n = 0;
    struct ffxQueryDescGetVersions q = {.header = {.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS},
                                        .createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, .device = &dc, .outputCount = &n};
    if (fx.query(NULL, &q.header) != FFX_API_RETURN_OK || !n) return 0;
    uint64_t ids[16];
    const char *names[16] = {0};
    if (n > 16) n = 16;
    q.versionIds = ids;
    q.versionNames = names;
    if (fx.query(NULL, &q.header) != FFX_API_RETURN_OK) return 0;
    static bool logged;
    for (uint64_t i = 0; i < n && !logged; i++) LOG("[fsr] provider %s\n", names[i] ? names[i] : "?");
    logged = true;
    for (uint64_t i = 0; i < n; i++)
        if (names[i] && names[i][0] == '0' + major) { snprintf(name, nn, "%s", names[i]); return ids[i]; }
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
// The jitter is handed over in render pixels with the sign of the viewport shift; motion vectors are in uv units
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

#ifdef UPS_DLSS
// ---------------------------------------------------------------- NVIDIA DLSS (NGX, through NVIDIA's SDK library)
// Built only with NVIDIA's DLSS SDK in third_party/DLSS (tools/fetch_dlss_sdk.sh, after accepting NVIDIA's licence):
// NVIDIA's static library nvsdk_ngx_d.lib loads the driver's NGX core and nvngx_dlss.dll (next to the exe). It is an
// MSVC library; platform/ngx_msvc_shim.c supplies the few MSVC runtime pieces it needs. Release builds (make dist)
// never have it: NVIDIA's files are NVIDIA's, and builds made with them are not shared.
static struct {
    bool tried, ok, init_tried, init_ok;
    NVSDK_NGX_Parameter *caps;    // capability parameters (NGX owns them)
    NVSDK_NGX_Parameter *params;  // the feature's parameters (ours: NVSDK_NGX_VULKAN_AllocateParameters)
    NVSDK_NGX_Handle *feat;
    uint32_t rw, rh, ow, oh;
    int flags;
    int q;         // the feature's NVSDK_NGX_PerfQuality_Value
    // crash guard (see above)
    wchar_t core_file[MAX_PATH];  // the driver's NGX core (only its fingerprint is used: NVIDIA's library loads it)
    char fp[48];                  // its fingerprint (size - last write time): a driver update changes it
    int fail;                     // NG_*: why DLSS is off (for the menu)
    bool guard_done, guard_pending;
} ng;
enum { NG_NONE, NG_NO_CORE, NG_DISABLED, NG_BLOCKED, NG_FAULT };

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
    ng.feat = NULL;  // (its state is unknown: not released)
    guard_write("blocked");
}

// NGX's required Vulkan extensions, guarded. false: unavailable (blocked, faulted, or an error return).
typedef struct { unsigned ni, nd; const char **ie, **de; int r; } ExtArgs;
static void ngx_req_ext_thunk(void *p) {
    ExtArgs *a = p;
    seh_phase = "RequiredExtensions";
    a->r = NVSDK_NGX_VULKAN_RequiredExtensions(&a->ni, &a->ie, &a->nd, &a->de);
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
    return a->r == NVSDK_NGX_Result_Success;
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


// Finds the driver's NGX core (registry) for the crash guard's fingerprint, once. false: not an NVIDIA driver (NGX is
// then never called), or DLSS switched off.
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
    {
        extern int ngx_guard_pointers_fix(void);  // (platform/ngx_msvc_shim.c)
        int f = ngx_guard_pointers_fix();
        if (f) LOG("[dlss] Control Flow Guard pointers pointed at data (MinGW runtime): replaced (%d)\n", f);
    }
    ng.ok = true;
    return true;
}

static void p_setf(const char *k, float v) { NVSDK_NGX_Parameter_SetF(ng.params, k, v); }
static void p_setui(const char *k, unsigned v) { NVSDK_NGX_Parameter_SetUI(ng.params, k, v); }
static void p_seti(const char *k, int v) { NVSDK_NGX_Parameter_SetI(ng.params, k, v); }
static void p_setp(const char *k, void *v) { NVSDK_NGX_Parameter_SetVoidPointer(ng.params, k, v); }

static void ngx_log(const char *m, NVSDK_NGX_Logging_Level l, NVSDK_NGX_Feature f) { (void)l; (void)f; LOG("[ngx] %s", m); }

// Initialises NGX (with a project id of our own and the custom engine type, as NVIDIA asks of projects without an
// NVIDIA-issued application id) and checks that super sampling is available.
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
    static const wchar_t *paths[1];  // (nvngx_dlss.dll: next to the exe)
    paths[0] = exe_dir;
    NVSDK_NGX_FeatureCommonInfo fi = {0};
    fi.PathListInfo.Path = paths;
    fi.PathListInfo.Length = 1;
    fi.LoggingInfo.LoggingCallback = ngx_log;
    fi.LoggingInfo.MinimumLoggingLevel = getenv("LARECOMP_DLSS_LOG") ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_OFF;
    fault_test("init");
    seh_phase = "NVSDK_NGX_VULKAN_Init_with_ProjectID";
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID("6f3e2c1a-4b7d-4e8a-9c5f-fe3d0b1a7c42", NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                              "1.0", data, g_vk.inst, g_vk.phys, g_vk.dev, vkGetInstanceProcAddr,
                                                              vkGetDeviceProcAddr, &fi, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) { LOG("[dlss] NGX init failed: %#x\n", (unsigned)r); return false; }
    seh_phase = "GetCapabilityParameters";
    r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&ng.caps);
    if (NVSDK_NGX_FAILED(r) || !ng.caps) { LOG("[dlss] no NGX capability parameters: %#x\n", (unsigned)r); return false; }
    seh_phase = "AllocateParameters";
    r = NVSDK_NGX_VULKAN_AllocateParameters(&ng.params);
    if (NVSDK_NGX_FAILED(r) || !ng.params) { LOG("[dlss] no NGX parameters: %#x\n", (unsigned)r); return false; }
    int avail = 0, upd = 0;
    seh_phase = "capability queries";
    NVSDK_NGX_Parameter_GetI(ng.caps, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    NVSDK_NGX_Parameter_GetI(ng.caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &upd);
    LOG("[dlss] super sampling %s%s\n", avail ? "available" : "not available", upd ? " (needs a newer driver)" : "");
    ng.init_ok = avail != 0;
    return ng.init_ok;
}

// Releases the DLSS feature (waits for the GPU first).
static void ngx_release(void) {
    if (!ng.feat) return;
    vkDeviceWaitIdle(g_vk.dev);
    NVSDK_NGX_VULKAN_ReleaseFeature(ng.feat);
    ng.feat = NULL;
}

// Wraps one of our images as an NGX resource (rw: DLSS writes it).
static NVSDK_NGX_Resource_VK ngx_res(TexBackend *b, bool rw) {
    NVSDK_NGX_Resource_VK r = {.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW, .ReadWrite = rw};
    r.Resource.ImageViewInfo.ImageView = view_of(b, VK_IMAGE_ASPECT_COLOR_BIT);
    r.Resource.ImageViewInfo.Image = b->image;
    r.Resource.ImageViewInfo.SubresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r.Resource.ImageViewInfo.Format = b->format;
    r.Resource.ImageViewInfo.Width = b->width;
    r.Resource.ImageViewInfo.Height = b->height;
    return r;
}

// Runs DLSS from the scene snapshot into `out` (window size). The feature is created when the sizes, flags or
// quality change; the preset follows the output / render ratio (DLAA at 1:1). Jitter and motion-vector scale are in
// render pixels, as in ffx_run(); no bias mask is given (the UI is not part of the input).
static bool ngx_run(VkCommandBuffer cb, TexBackend *color, TexBackend *out, bool reset, float dt_ms) {
    if (!ngx_init()) return false;
    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | (g.inverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
    if (!ng.feat || ng.ow != out->width || ng.oh != out->height || ng.rw != g.rw || ng.rh != g.rh || ng.flags != flags) {
        ngx_release();
        // quality: DLAA at the same size, else the preset nearest the ratio (the render size is the menu's own)
        float ratio = (float)out->width / (float)g.rw;
        int q = ratio < 1.05f ? NVSDK_NGX_PerfQuality_Value_DLAA : ratio < 1.6f ? NVSDK_NGX_PerfQuality_Value_MaxQuality :
                ratio < 1.85f ? NVSDK_NGX_PerfQuality_Value_Balanced : ratio < 2.5f ? NVSDK_NGX_PerfQuality_Value_MaxPerf :
                NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        seh_phase = "the feature's parameters";
        p_setui(NVSDK_NGX_Parameter_CreationNodeMask, 1);
        p_setui(NVSDK_NGX_Parameter_VisibilityNodeMask, 1);
        p_setui(NVSDK_NGX_Parameter_Width, g.rw);
        p_setui(NVSDK_NGX_Parameter_Height, g.rh);
        p_setui(NVSDK_NGX_Parameter_OutWidth, out->width);
        p_setui(NVSDK_NGX_Parameter_OutHeight, out->height);
        p_seti(NVSDK_NGX_Parameter_PerfQualityValue, q);
        p_seti(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        p_seti(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
        fault_test("create");
        seh_phase = "CreateFeature1";
        NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_CreateFeature1(g_vk.dev, cb, NVSDK_NGX_Feature_SuperSampling, ng.params, &ng.feat);
        if (NVSDK_NGX_FAILED(r) || !ng.feat) {
            LOG("[dlss] feature creation failed: %#x\n", (unsigned)r);
            ng.feat = NULL;
            ng.init_ok = false;  // (don't retry every frame)
            return false;
        }
        ng.rw = g.rw; ng.rh = g.rh; ng.ow = out->width; ng.oh = out->height; ng.flags = flags; ng.q = q;
        LOG("[dlss] %ux%u -> %ux%u (quality %d)\n", g.rw, g.rh, out->width, out->height, q);
        reset = true;
    }
    NVSDK_NGX_Resource_VK rc = ngx_res(color, false), ro = ngx_res(out, true), rd = ngx_res(&imgs[IMG_DEPTH], false),
                          rm = ngx_res(&imgs[IMG_MV], false);
    static float sign = 0;
    if (sign == 0) sign = getenv("LARECOMP_DLSS_JITTER_FLIP") ? -1.0f : 1.0f;
    p_setp(NVSDK_NGX_Parameter_Color, &rc);
    p_setp(NVSDK_NGX_Parameter_Output, &ro);
    p_setp(NVSDK_NGX_Parameter_Depth, &rd);
    p_setp(NVSDK_NGX_Parameter_MotionVectors, &rm);
    p_setp(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, NULL);  // (scene alone: the UI goes on after)
    p_setf(NVSDK_NGX_Parameter_Jitter_Offset_X, sign * g.jx);
    p_setf(NVSDK_NGX_Parameter_Jitter_Offset_Y, sign * g.jy);
    p_setf(NVSDK_NGX_Parameter_MV_Scale_X, (float)g.rw);
    p_setf(NVSDK_NGX_Parameter_MV_Scale_Y, (float)g.rh);
    p_seti(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);
    p_setf(NVSDK_NGX_Parameter_Sharpness, 0.0f);
    p_setui(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, g.rw);
    p_setui(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, g.rh);
    p_setf(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
    p_setf(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    p_setf(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, dt_ms);
    fault_test("eval");
    seh_phase = "EvaluateFeature_C";
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_EvaluateFeature_C(cb, ng.feat, ng.params, NULL);
    if (NVSDK_NGX_FAILED(r)) {
        static int n;
        if (n++ < 5) LOG("[dlss] evaluate failed: %#x\n", (unsigned)r);
        return false;
    }
    return true;
}
#endif  // UPS_DLSS
#endif  // _WIN32

static char g_dbg[128];  // the last present's upscale, for the upscaler overlay (ups_overlay_line)
const char *ups_overlay_line(void) {
    int u = g_settings.upscaler;
    if (temporal(u) && !ups_temporal_selected()) {  // (ups_present isn't called any more: say what runs instead)
        static char fb[64];
        snprintf(fb, sizeof fb, "fallback: AMD FSR 1 (%s off)", u == UPSCALE_DLSS ? "DLSS" : "FSR 3 / 4");
        return fb;
    }
    return g_dbg;
}

// A temporal upscaler (FSR 3 / FSR 4 / DLSS) is chosen and has not failed to load: exec.c and the menu ask this.
bool ups_temporal_selected(void) {
#ifdef _WIN32
    int u = g_settings.upscaler;
    if (!temporal(u)) return false;
#ifdef UPS_DLSS
    if (u == UPSCALE_DLSS) return !ng.init_tried || ng.init_ok;  // (decided on first use)
#else
    if (u == UPSCALE_DLSS) return false;  // (not in this build)
#endif
    return !fx.tried || fx.ok;
#else
    return false;
#endif
}

// Why the chosen upscaler can't be used here (shown in the menu and the upscaler overlay), or "" when it works.
const char *ups_status(int u) {
#ifdef _WIN32
    if (u == UPSCALE_DLSS) {
#ifndef UPS_DLSS
        return "NVIDIA DLSS isn't in this build: it needs NVIDIA's DLSS SDK when building from source (upscaling.md). "
               "AMD FSR 1 is used instead.";
#else
        if (ng.fail == NG_DISABLED) return "NVIDIA DLSS is turned off (LARECOMP_NO_DLSS). AMD FSR 1 is used instead.";
        if (ng.fail == NG_BLOCKED)
            return "NVIDIA DLSS crashed the last time it started with this driver, so it is off. AMD FSR 1 is used instead. "
                   "It is tried again after a driver update, or when cache\\dlss_guard.txt is deleted.";
        if (ng.fail == NG_FAULT) return "NVIDIA DLSS failed inside the driver and was switched off (see fe3hrecomp.log). AMD FSR 1 is used instead.";
        if (ng.tried && !ng.ok) return "NVIDIA DLSS needs an NVIDIA RTX GPU and driver. AMD FSR 1 is used instead.";
        if (ng.init_tried && !ng.init_ok) return "NVIDIA DLSS couldn't start on this GPU (see fe3hrecomp.log). AMD FSR 1 is used instead.";
#endif
    } else if (u == UPSCALE_FSR3 || u == UPSCALE_FSR4) {
        if (fx.faulted) return "AMD FSR 3 / 4 failed inside its DLL and was switched off (see fe3hrecomp.log). AMD FSR 1 is used instead.";
        if ((fx.tried && !fx.ok) || (!fx.tried && !present_next_to_exe("amd_fidelityfx_upscaler_vk.dll")))
            return "AMD FSR 3 / 4 need AMD's amd_fidelityfx_upscaler_vk.dll next to fe3hrecomp.exe. It isn't included (it's AMD's, "
                   "under AMD's licence): see upscaling.md. AMD FSR 1 is used instead.";
        if (u == UPSCALE_FSR4 && fx.fsr4_checked && !fx.fsr4_ok) return "AMD FSR 4 needs a supported AMD Radeon GPU: FSR 3 is used instead.";
    }
    return "";
#else
    (void)u;
    return temporal(u) ? "Not available on this platform." : "";
#endif
}

// What actually scales the image: the chosen upscaler, or AMD FSR 1 when it is a temporal one that isn't available
// (no DLL, no NVIDIA driver, DLSS blocked after a crash, a fault inside a library). exec.c post_process uses this for
// the FSR 1 path; the render size stays the chosen quality level's (output_scale.c), which FSR 1 then scales up.
int ups_effective_upscaler(void) {
    int u = g_settings.upscaler;
    if (!temporal(u)) return u;
    return ups_temporal_selected() ? u : UPSCALE_FSR1;
}

// ================================================================== the present
static void frame_end(bool upscaled, uint32_t ow, uint32_t oh) {
    if (upscaled && g.vp_ok) {
        for (int i = 0; i < 16; i++) g.prev[i] = g.vp[i];
        g.prev_ok = true;
    } else if (!upscaled) g.prev_ok = false;
    g.last_upscaled = upscaled;
    g.vp_ok = g.armed = g.cut = false;
    g.n_gb = g.n_gb_cam = 0;
    g.used_idx = -1;
    if (g.nseq && getenv("LARECOMP_UPS_TRACE")) { g.seq[g.nseq] = 0; LOG("[ups] draws %s\n", g.seq); }
    g.nseq = 0;
    g.seq_cut = false;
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
#ifdef UPS_DLSS
static void ngx_run_thunk(void *p) {
    RunArgs *a = p;
    a->ok = ngx_run(a->cb, a->color, a->out, a->reset, a->dt);
}
#endif
static void ffx_run_thunk(void *p) {
    RunArgs *a = p;
    fault_test("ffx");
    a->ok = ffx_run(a->cb, a->kind, a->color, a->out, a->reset, a->dt);
}

// ngx_run() under the crash guard: a fault inside the core switches DLSS off for good (ngx_fault), and the first
// frame that completes marks this core as proven in the guard file.
#ifdef UPS_DLSS
static bool ngx_run_guarded(VkCommandBuffer cb, TexBackend *color, TexBackend *out, bool reset, float dt) {
    RunArgs a = {cb, color, out, reset, dt, 0, false};
    DWORD code = 0;
    if (!seh_call(ngx_run_thunk, &a, &code)) { ngx_fault("run", code); return false; }
    if (a.ok && ng.guard_pending) { guard_write("ok"); ng.guard_pending = false; }
    return a.ok;
}
#else
static bool ngx_run_guarded(VkCommandBuffer cb, TexBackend *color, TexBackend *out, bool reset, float dt) {
    (void)cb; (void)color; (void)out; (void)reset; (void)dt;
    return false;
}
#endif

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
#ifdef _WIN32
    uint32_t ow = g.out_w, oh = g.out_h;
    if (!ow || !oh || c->width > ow + 1 || c->height > oh + 1 || getenv("LARECOMP_UPS_SHIFT")) return false;
    int u = g_settings.upscaler;
    TexBackend *out = ups_image(IMG_OUT, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
    bool reset = !g.last_upscaled || !g.prev_ok || g.rw != g.last_rw || g.rh != g.last_rh || ow != g.last_ow || oh != g.last_oh;
    static int trace = -1;  // LARECOMP_UPS_TRACE=1: each upscaled frame's inputs
    if (trace < 0) trace = getenv("LARECOMP_UPS_TRACE") != NULL;
    if (trace)
        LOG("[ups] reset %d (last %d prev %d) jitter %.3f %.3f (idx %u) gbuffer draws %d jittered %d drawn with idx %d\n", reset,
            g.last_upscaled, g.prev_ok, g.jx, g.jy, g.jidx, g.n_gb, g.n_gb_cam, g.used_idx);
    uint64_t now = SDL_GetTicksNS();
    float dt = g.t_prev ? (float)((now - g.t_prev) / 1e6) : 16.7f;
    g.t_prev = now;
    if (dt > 100) dt = 100;
    bool ok = false;
    if (u == UPSCALE_DLSS) ok = ngx_run_guarded(cb, &imgs[IMG_SNAP], out, reset, dt);
    else {
        int kind = u;
        if (kind == UPSCALE_FSR4 && !(fx.fsr4_checked && !fx.fsr4_ok)) {
            ok = ffx_run_guarded(cb, UPSCALE_FSR4, &imgs[IMG_SNAP], out, reset, dt);
            if (!fx.fsr4_checked) { fx.fsr4_checked = true; fx.fsr4_ok = ok; if (!ok) LOG("[fsr] FSR 4 unavailable: FSR 3 instead\n"); }
            if (!ok) kind = UPSCALE_FSR3;
        }
        if (kind == UPSCALE_FSR3) ok = ffx_run_guarded(cb, UPSCALE_FSR3, &imgs[IMG_SNAP], out, reset, dt);
    }
    vk_full_barrier(cb);
    if (!ok) return false;
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .dstOffsets = {{0, 0, 0}, {(int32_t)c->width, (int32_t)c->height, 1}}};
    vkCmdBlitImage(cb, out->image, VK_IMAGE_LAYOUT_GENERAL, c->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
    // what the game's image holds before the UI: the UI mask is what differs from it at the present
    TexBackend *bg = ups_image(IMG_BG, c->width, c->height, c->format);
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {c->width, c->height, 1}};
    vkCmdCopyImage(cb, c->image, VK_IMAGE_LAYOUT_GENERAL, bg->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    vk_full_barrier(cb);
    g.up_ow = ow;
    g.up_oh = oh;
    static uint32_t lw, lh, low, loh;
    static int lu = -1;
    if (lw != c->width || lh != c->height || low != ow || loh != oh || lu != u)
        LOG("[upscale] %s %ux%u -> %ux%u\n", u == UPSCALE_DLSS ? "dlss" : u == UPSCALE_FSR4 && fx.fsr4_ok ? "fsr4" : "fsr3",
            c->width, c->height, ow, oh);
    lw = c->width; lh = c->height; low = ow; loh = oh; lu = u;
    return true;
#else
    (void)cb; (void)c;
    return false;
#endif
}

// Called once per presented frame (exec.c post_process). Returns the frame: the game's own image at the same size
// (DLAA / Native AA, the upscaler already ran at the cut), or the UI composited over the upscaled scene. Returns
// VK_NULL_HANDLE for a frame with no 3D scene (menus, title): exec.c then takes its ordinary path. Ends the frame's
// tracking (frame_end) and records what ran for the upscaler overlay.
VkImageView ups_present(VkCommandBuffer cb, TexBackend *b, uint32_t ow, uint32_t oh) {
    VkImageView res = VK_NULL_HANDLE;
#ifdef _WIN32
    bool ok = false;
    if (ups_temporal_selected() && g.armed && b && !getenv("LARECOMP_UPS_SHIFT")) {
        if (!g.cut) ups_capture();  // (no UI after the scene this frame: the whole image is the scene)
        TexBackend *c = g.scene ? vk_tex(g.scene, true) : NULL;
        if (g.cut && g.armed && g.up_ok && c == b && g.up_ow == ow && g.up_oh == oh && g.rw == b->width && g.rh == b->height) {
            ok = true;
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
        if (g.cut && g.up_ok) { g.last_rw = g.rw; g.last_rh = g.rh; g.last_ow = g.up_ow; g.last_oh = g.up_oh; }
    }
    if (!ok && b) { g.last_rw = b->width; g.last_rh = b->height; }
    {   // (upscaler overlay: what ran this frame)
        int u = g_settings.upscaler;
        if (!ups_temporal_selected()) g_dbg[0] = 0;
        else if (!ok) snprintf(g_dbg, sizeof g_dbg, "idle (no 3D scene this frame)");
        else snprintf(g_dbg, sizeof g_dbg, "%s %ux%u -> %ux%u",
#ifdef UPS_DLSS
                      u == UPSCALE_DLSS ? (ng.q == NVSDK_NGX_PerfQuality_Value_DLAA ? "DLSS (DLAA)" : "DLSS")
#else
                      u == UPSCALE_DLSS ? "DLSS"
#endif
                                        : u == UPSCALE_FSR4 && fx.fsr4_ok ? "FSR 4" : "FSR 3",
                      g.rw, g.rh, ow, oh);
    }
    g.out_w = ow;  // (the next cut upscales to this)
    g.out_h = oh;
    if (!ok && getenv("LARECOMP_UPS_TRACE"))
        LOG("[ups] not upscaled: armed %d cut %d vp %d b %ux%u\n", g.armed, g.cut, g.vp_ok, b ? b->width : 0, b ? b->height : 0);
    frame_end(ok, ow, oh);
#else
    (void)cb; (void)b; (void)ow; (void)oh;
#endif
    return res;
}

// ================================================================== device extensions (DLSS)
int ups_instance_extensions(const char **out, int max) {
#if defined(UPS_DLSS) && defined(_WIN32)
    if (!ngx_load()) return 0;
    ExtArgs x;
    if (!ngx_required_extensions(&x)) return 0;
    unsigned ni = x.ni, nd = x.nd;
    const char **ie = x.ie, **de = x.de;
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
#if defined(UPS_DLSS) && defined(_WIN32)
    if (!ngx_load()) return 0;
    ExtArgs x;
    if (!ngx_required_extensions(&x)) return 0;
    unsigned nd = x.nd;
    const char **de = x.de;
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
