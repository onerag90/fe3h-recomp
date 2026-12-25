// Temporal upscalers (Video tab "Upscaler": AMD FSR 3, AMD FSR 4, NVIDIA DLSS) for the Vulkan backend: upscale.c.
// The game gives none of their inputs, so they are made here from what its draws show (FE3H, deferred renderer):
//   - camera: the view-projection the G-buffer pass's vertex uniform buffer (cbuf 3) starts with, each frame
//   - jitter: a sub-pixel clip-space offset that every translated vertex shader adds last (exec.c draw_ pushes it,
//     translate.c UJit), for every draw that uses that camera at the scene's size (whatever matrices the shaders use -
//     patching the camera matrix itself moved nothing: the game's vertex shaders take their own), so the 3D scene and
//     its 3D overlays jitter, the 2D UI, fullscreen passes and shadow maps do not. (Not by moving the viewport: its
//     clip edges moved with it and left the image's last row / column empty. LARECOMP_JITTER_VIEWPORT=1 does that.)
//   - the cut: after tonemap, snapshot the scene and make depth and camera motion vectors. After a successful
//     subnative temporal frame, keep depth/stencil-tested scene draws before the cut.
//   - at the present: the upscaler runs on the snapshot (the scene alone, render size -> window size); pixels the UI
//     changed since the snapshot form a mask, and there the final image (scaled up bilinearly) is laid over the result.
//     (Feeding it the whole image, UI included, shook the UI by the jitter it never had.)
//   - with LARECOMP_OUTPUT_UI=1, supported subnative draws after the scene cut use output-size attachments.
//     The original composition path handles unsupported passes.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "vk.h"

// A vertex-stage uniform buffer bound for a draw (guest memory, read only)
typedef struct { const float *p; uint64_t size; } UpsUbo;

typedef struct {
    bool depth_test, stencil_test;
    uint8_t stencil_compare;  // front-face comparison mask
} UpsDrawState;

// exec.c draw(), before the pass begins: what the draw writes and the vertex stage's uniform buffers. true: jitter
// this draw by ups_jitter_px (render pixels, +y down; exec.c turns it into the clip-space offset)
bool ups_draw(NvnTexture *color0, int ncolor, NvnTexture *depth, const UpsUbo *ubos, int n, UpsDrawState state);
void ups_jitter_px(float *x, float *y);
float ups_mip_lod_bias(uint32_t rw, uint32_t rh);
// Output-resolution attachments for pure 2D menus and supported post-cut UI / late overlays.
// prepare(false) validates clears/pass changes; prepare(true) may start the path before a draw.
void ups_ui_prepare(NvnTexture *color, int ncolor, NvnTexture *depth, bool plain_views, bool draw);
TexBackend *ups_ui_attachment(NvnTexture *t, NvnTexture *color, int ncolor);
bool ups_ui_active(void);
bool ups_ui_pending(void);  // track/sync a frame even if its mode changed while drawing
bool ups_ui_enabled(void);
bool ups_ui_requested(void);  // Settings > Video "Sharp menus and text", or LARECOMP_OUTPUT_UI (off with LARECOMP_UPS_SHIFT)
int ups_ui_forced(void);  // LARECOMP_OUTPUT_UI=1 / =0 overrides the setting for the session: 1 / 0, else -1
void ups_ui_unavailable(void);  // discard output-UI state when post_process skips the temporal path
void ups_ui_reject(const char *reason);
TexBackend *ups_ui_sample(NvnTexture *t);  // promoted image for sampling / feedback snapshots, otherwise NULL
void ups_ui_touch(void);  // new guest rendering invalidates a cached re-present (e.g. the native text-entry dialog)
void ups_ui_color_replaced(VkImage image);  // a full base-color overwrite discards a synchronized scene result
// Copies / storage accesses use the legacy path; ordinary sampling and feedback snapshots support output images.
void ups_ui_access(NvnTexture *t, const char *reason);
void ups_texture_destroyed(NvnTexture *t);  // backend lock held, before releasing the guest backing
// Scene extent ow/oh uses the normal viewport. Pure 2D uses ui_ow/ui_oh, the full image extent
// implied by the actual fitted viewport and crop, with its sampling policy for the color seed.
// Native menus and prefiltered FSR1 skip later post effects.
VkImageView ups_present(VkCommandBuffer cb, TexBackend *b, uint32_t ow, uint32_t oh,
                        uint32_t ui_ow, uint32_t ui_oh, bool ui_nearest, bool *skip_post);
// exec.c scanout helpers shared with pre-HUD scene seeding.
VkImageView vk_raw_color_view(TexBackend *b);
void vk_seed_gameplay_ui(VkCommandBuffer cb, TexBackend *b, TexBackend *dst, TexBackend *reconstructed,
                         uint32_t ow, uint32_t oh, bool nearest, int spatial_mode);
bool ups_tracks_draws(void);
// a temporal upscaler is chosen (Video tab) and its library loaded
bool ups_temporal_selected(void);
// native Linux MIT AMD FSR 3.1.6 is compiled in and supported by the active Vulkan device
bool ups_native_fsr3_supported(void);
// an NVIDIA GPU without a usable fe3h-dlss.dll: the menu offers Get NVIDIA DLSS (runtime/addons.c)
bool ups_dlss_needs_files(void);
// DLSS crashed (this run, or blocked after a crash with this driver): the menu offers Set up NVIDIA DLSS again
bool ups_dlss_crashed(void);
bool ups_xess_needs_files(void);
bool ups_xess_needs_restart(void);
bool ups_xess_input_size(uint32_t ow, uint32_t oh, int quality, uint32_t *iw, uint32_t *ih);
// what the menu shows: "" when the chosen upscaler works here, else why not (static string)
const char *ups_status(int upscaler);
// What scales the image: the chosen upscaler, or UPSCALE_FSR1 when a temporal one is chosen but unavailable (missing DLL,
// no NVIDIA driver, DLSS blocked after a crash, a fault inside a library): exec.c post_process uses this to fall back
int ups_effective_upscaler(void);
// Upscaler overlay (--upscaler-overlay): active reconstruction, accepted output UI or fallback reason.
const char *ups_overlay_line(void);
void ups_scene_boundary_reset(void);  // discard prior cut readiness when temporal presentation is skipped
void ups_guest_reset(void);
// device.c: extensions DLSS needs (NVIDIA only; none elsewhere). Returns the count written to out (max).
int ups_instance_extensions(const char **out, int max);
int ups_device_extensions(VkPhysicalDevice pd, const char **out, int max);
// XeSS startup negotiation. Extension arrays belong to the loaded SDK.
bool ups_xess_instance_requirements(const char *const **exts, uint32_t *count, uint32_t *api);
bool ups_xess_device_requirements(const char *const **exts, uint32_t *count);
bool ups_xess_device_features(VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan12Features *f12,
                              VkPhysicalDeviceVulkan13Features *f13,
                              VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT *md, bool mutable_ext);
void ups_xess_device_ready(void);
void ups_xess_reject(const char *reason);
void ups_xess_reset(void);
void ups_xess_retire_inactive(void);  // after submission, outside rendering
