// Vulkan backend for the NVN layer (Windows; macOS uses runtime/nvn/metal.m + renderer.m).
// Files: device.c (instance, window, swapchain, present, screenshots, ImGui hooks), textures.c (images, uploads,
// views), exec.c (command execution: passes, draws, clears, copies, compute), shaders.c (GLSL -> SPIR-V, programs,
// pipelines). Mirrors the Metal backend's behaviour; differences are noted where they happen.
//
// Synchronisation model: every image lives in VK_IMAGE_LAYOUT_GENERAL, and a full memory barrier separates
// render passes, copies and dispatches (Metal tracks these hazards itself). Submissions are numbered; a timeline
// semaphore signals each number, which is what NVN fences (renderer_fence_seq / renderer_wait_seq) wait for.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>  // (Debian / Ubuntu libvulkan-memory-allocator-dev)
#endif

#include "../nvn.h"
#include "../maxwell/shader.h"

void vk_device_fault_report(void);
#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { if (r_ == VK_ERROR_DEVICE_LOST) vk_device_fault_report(); \
    FATAL("%s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); } } while (0)

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VmaAllocator vma;
    VkPhysicalDeviceProperties props;
    VkPipelineCache pcache;
    VkSemaphore timeline;      // value = last completed submission number
    VkCommandPool pool;        // render thread only
    bool custom_border, divisor, host_import;
    bool sampler_anisotropy;  // physical device supports samplerAnisotropy
    bool depth_clamp;         // physical device supports depthClamp (enabled when it does)
    bool shader_stencil_export;  // enabled VK_EXT_shader_stencil_export for output UI depth copies
    bool radv;       // Mesa's AMD driver (driver ID; Proton passes it through, and its device name may lack "RADV")
    bool cs_tested;  // NVIDIA's or AMD's own driver on Windows: compute shaders structured with barriers and jump tables,
                     // and prebuilt from the game's program (tested there: 0184; elsewhere only with the switches)
    bool gmem_lazy;  // the guest heap imported in chunks as the game uses them (exec.c gc_*; device.c gmem_lazy_wanted)
    // VK_EXT_depth_bias_control: depth bias in 24-bit units on the float depth that stands in for DEPTH24 (exec.c)
    bool bias_unorm, bias_exact;
    bool storage_images;  // shaderStorageImageWriteWithoutFormat: compute shaders can store to images (SUST)
    bool native_fsr3_supported;  // native Linux MIT FSR 3.1.6 device features & storage formats verified
    bool cs_subgroup32;  // compute pipelines run with 32-lane subgroups (as the Switch's warps; VK 1.3 size control)
    // (test) LARECOMP_VK_GPL: graphics pipelines linked from per-shader libraries (exec.c "pipeline libraries").
    // 0 off (default), 1 linked then replaced by a full build in the background, 2 linked only
    int gpl;
    PFN_vkCmdSetDepthBias2EXT set_bias2;
    // window
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat sc_format;
    VkExtent2D sc_extent;
    uint32_t sc_count;
    VkImage sc_images[8];
    VkImageView sc_views[8];
} VkG;
void vk_log_memory(const char *why);  // (device.c: per-heap budget and use, at start and on allocation failures)
extern VkG g_vk;
// LARECOMP_VK_SHADER_STATS=1 (test): pipelines are built with the driver's statistics captured, and without the pipeline
// cache; vk_pipeline_stats logs one [stats] line per stage (registers, spills, ... as the driver names them). device.c
extern bool g_vk_shader_stats;
void vk_pipeline_stats(VkPipeline p, const char *label);

// ---- submissions (exec.c)
// Work is recorded into the current command buffer; uploads go into a separate one that runs first.
VkCommandBuffer vk_cmd(void);         // current command buffer (outside any rendering unless exec.c began one)
VkCommandBuffer vk_upload_cmd(void);  // upload command buffer of the pending submission
uint64_t vk_pending_seq(void);        // number the pending submission will get
uint64_t vk_completed_seq(void);
void vk_wait_seq(uint64_t seq);
void vk_full_barrier(VkCommandBuffer cb);
void vk_end_pass(void);
void vk_sync_pending_for_present(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra);  // submit + one more cb (present)
bool vk_shaders_busy(void);  // true while startup prewarm or a burst of background shader builds is running

// Transient GPU-visible memory that lives until the submission it was allocated for completes.
typedef struct { VkBuffer buf; uint64_t off; void *ptr; } VkSpan;
VkSpan vk_transient(uint64_t size, uint64_t align);
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align);
VkSpan vk_readback(uint64_t size);  // host-cached GPU -> CPU staging (read right after the copy completes)
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout);

// ---- textures (textures.c)
typedef struct TexBackend {
    uint64_t image_generation;  // zero until used as a feedback source
    VkImage image;
    VmaAllocation mem;
    VkFormat format;
    VkImageViewType base_type;
    uint32_t width, height, depth, layers, levels, samples;
    VkImageAspectFlags aspect;
    bool gpu_owned, uploaded, dynamic;
    uint64_t data_hash, sample_hash, checked_frame, full_frame;
    uint32_t wgen;  // page write tracking generation at the last upload check (textures.c)
    bool scalable, presented;
    uint64_t debug_write, debug_presented;
    uint64_t touched_frame, frame_cleared;
    uint32_t level_gen;
    float sx, sy;          // allocated size / guest size (what drawing and sampling scale by: textures.c create_image)
    float req_sx, req_sy;  // the output scale it was made for (renderer_set_scale): a change reallocates it
    void *pending_rgba;  // host-produced pixels (video) waiting to be uploaded on the render thread
    uint32_t pending_w, pending_h, pending_stride;
    uint8_t astc_bw, astc_bh;  // ASTC without GPU support: decoded to RGBA8 on upload (runtime/nvn/astc.c)
    bool astc_srgb;
    int tp;              // runtime/nvn/texpatch.c: 0 not checked yet, -1 none, else known UI texture + 1
    uint32_t tp_gen;     // texpatch_generation() it was last uploaded with
    int reg;  // slot in textures.c's live list + 1 (a reboot destroys them all)
    VkFormat storage_fmt;  // NVN image textures (compute stores): the view format for that, else VK_FORMAT_UNDEFINED
    VkImageUsageFlags guest_usage;  // usage of the current guest image, including any allocation fallback
    bool cbt_deferred;  // whole-subresource copy_buffer_to_texture uploads in progress before any CPU upload
    uint64_t cbt_written_mask;  // bit (layer * levels + lv) set when subresource was fully overwritten
} TexBackend;

typedef struct UiDepthCopy UiDepthCopy;
const UiDepthCopy *vk_ui_depth_plan(VkFormat format, VkImageAspectFlags aspect, VkFormatFeatureFlags features);
bool vk_ui_depth_copy(const UiDepthCopy *plan, TexBackend *src, TexBackend *dst);
void vk_ui_blit(TexBackend *src, TexBackend *dst, VkFilter color_filter);

TexBackend *vk_tex(NvnTexture *t, bool for_render);  // backend image (uploads CPU contents unless for_render)
TexBackend *vk_tex_prepare(NvnTexture *t);  // ensure backend image exists without uploading CPU contents
void vk_tex_flush_deferred(NvnTexture *t, TexBackend *b);  // upload any CPU subresources not yet overwritten by copy_buffer_to_texture
void vk_tex_unscale(NvnTexture *t);  // a render target compute shaders store to: unscaled (textures.c)
VkFormat vk_format(uint32_t nvn_format);
bool vk_format_alpha_one(uint32_t nvn_format);
// View of t (optionally through an NVN texture view) for rendering or sampling.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype);
VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect);
VkImageView vk_dummy_view(int textype);
VkSampler vk_sampler(NvnSamplerDesc *d);
VkSampler vk_sampler_for(NvnSamplerDesc *d, float extra_bias, bool allow_af_override);
VkSampler vk_default_sampler(bool linear);
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect);
// Destruction once every submission that may use the object has completed.
void vk_defer_image(VkImage img, VmaAllocation mem);
void vk_defer_view(VkImageView v);
void vk_defer_pipeline(VkPipeline p);
void vk_views_forget(TexBackend *b);  // drop (deferred) the cached views of an image being replaced
void vk_texture_bindings_forget(NvnTexture *t);  // bound render targets and feedback (exec.c)
void vk_present_texture_forget(NvnTexture *t);   // drawless re-present (device.c)
uint64_t vk_frame_counter(void);

// ---- shaders / pipelines (shaders.c)
VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name);  // NULL on failure (logged)
VkShaderModule vk_builtin_shader(const char *name);  // internal shaders (clear, copy, present)

// ---- device / window (device.c)
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
