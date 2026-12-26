// Maxwell (GM20B) shader translation to Metal Shading Language (macOS) or Vulkan GLSL (Windows; compiled to
// SPIR-V at runtime with shaderc). ShaderKey.glsl selects the dialect; the MSL output does not depend on it.
//
// GLSL contract (what the Vulkan renderer binds):
//  - `#version 460`, entry point `main`. Descriptor set: vertex 0, fragment 1, compute 0.
//  - hardware cbuf k -> binding k: `layout(std140, set=S, binding=k) uniform CB<k> { uvec4 cb<k>[N]; };`
//    (anonymous block). N = max(cbuf_size[k] / 16, highest constant-index vec4 + 1), and at least 4096 when
//    cbuf_dynamic has bit k (the renderer binds up to 64 KB). Register-indexed reads are clamped to N - 1.
//  - global memory (LDG/STG) -> binding GMEM_BUFFER_INDEX (17):
//    `layout(std430, set=S, binding=17) [readonly] buffer GMem { uint w[]; } gmem_;`, 32-bit words relative to
//    maxwell_gmem_base. `readonly` unless the shader stores (needs vertexPipeline/fragmentStoresAndAtomics then);
//    byte / short stores are atomicAnd + atomicOr on the containing word.
//  - rscale table -> binding 18: `uniform RScale { vec4 rscale[65]; };` (std140, the MSL buffer 18 contents).
//  - per-draw tint -> binding 19: `uniform Tint { vec4 ltint[2]; };` (fragment, when uses_tint).
//  - texture slot i (ShaderInfo.tex[i]) -> binding 32 + i, a combined image sampler: sampler1D/2D/3D/Cube/
//    1DArray/2DArray/CubeArray, or its *Shadow variant when tex[i].shadow.
//  - vertex inputs `layout(location=i) in vec4|ivec4|uvec4 a<i>;` (key->attr_kind); varyings: location i =
//    generic attribute i, `vec4 v<i>` (fragment side flat / noperspective as in MSL); `invariant gl_Position`;
//    gl_PointSize when writes_point_size. Fragment outputs `layout(location=rt) out vec4|ivec4|uvec4 c<rt>;`,
//    gl_FragDepth when writes_depth.
//  - clip space exactly as the MSL output (key->flip_y / depth_minus_one epilogue unchanged): the renderer uses
//    a negative-height viewport so Vulkan matches Metal's y-up NDC, clip z in [0, 1].
//  - compute: `layout(local_size_x_id = 0, local_size_y_id = 1, local_size_z_id = 2) in;` (spec constants 0..2).
//  - extensions: GL_EXT_shader_explicit_arithmetic_types_int64 (64-bit carry / address math -> shaderInt64),
//    GL_KHR_shader_subgroup_basic/_shuffle/_shuffle_relative (SHFL, FSWZADD lane: fragment/compute subgroup
//    support), GL_EXT_texture_shadow_lod (explicit-LOD array / cube shadow lookups).
//  - not in GLSL: the maxwell_dbg_vs position dump (buffer 29) is MSL only.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { STAGE_VERTEX = 0, STAGE_FRAGMENT = 1, STAGE_GEOMETRY = 2, STAGE_TESS_CTRL = 3, STAGE_TESS_EVAL = 4,
       STAGE_COMPUTE = 5 };

enum { TEXTYPE_1D, TEXTYPE_2D, TEXTYPE_3D, TEXTYPE_CUBE, TEXTYPE_2D_ARRAY, TEXTYPE_CUBE_ARRAY, TEXTYPE_1D_ARRAY,
       TEXTYPE_BUFFER, TEXTYPE_2D_MS };

typedef struct {
    uint8_t attr_kind[32];  // vertex inputs: 0 float, 1 signed int, 2 unsigned int
    uint8_t rt_kind[8];     // fragment outputs: 0 float, 1 signed int, 2 unsigned int
    bool depth_minus_one;   // NVN depth mode [-1,1]: remap clip z
    bool flip_y;            // lower-left window origin
    bool flip_x;            // mirror the image left to right (mirror mode's scene composite). (In the padding
                            // after flip_y: keys without it hash as before - shader caches stay valid.)
    // (GLSL fragment / compute) texture slots 0-31 bound to buffer textures (NVN target 10, fetched with TLDS 1D):
    // read from the guest heap (gmem) - see glsl_buffer_fetch. A bit mask over buf_mask0..3, in padding bytes as flip_x.
    uint8_t buf_mask0;
    uint32_t vs_out_mask;   // fragment: varyings the vertex shader provides
    uint8_t glsl;           // emit Vulkan GLSL (see the contract above) instead of MSL
    uint8_t buf_mask1, buf_mask2, buf_mask3;
} ShaderKey;
_Static_assert(sizeof(ShaderKey) == 52, "ShaderKey: new fields only in padding (cached program hashes)");
static inline uint32_t key_buf_mask(const ShaderKey *k) {
    return k->buf_mask0 | (uint32_t)k->buf_mask1 << 8 | (uint32_t)k->buf_mask2 << 16 | (uint32_t)k->buf_mask3 << 24;
}
static inline void key_set_buf_mask(ShaderKey *k, uint32_t m) {
    k->buf_mask0 = (uint8_t)m; k->buf_mask1 = (uint8_t)(m >> 8); k->buf_mask2 = (uint8_t)(m >> 16); k->buf_mask3 = (uint8_t)(m >> 24);
}

typedef struct {
    uint32_t handle_offset;  // byte offset of the texture handle in the bound texture cbuf
    uint8_t type;            // TEXTYPE_*
    bool shadow, is_array, is_image, bindless;
    uint32_t bindless_cbuf, bindless_offset;
} ShaderTexture;

typedef struct {
    int stage;
    char *msl;              // complete MSL or GLSL source (MSL entry "main0", GLSL "main"); NULL on failure
    uint32_t cbuf_mask;     // hardware constant buffers read
    uint32_t cbuf_size[18];
    uint32_t cbuf_dynamic;  // cbufs indexed with a register: bind the whole buffer
    int ntex;
    ShaderTexture tex[64];
    uint32_t attr_mask;     // vertex: input attributes; fragment: input varyings
    uint32_t out_mask;      // vertex: output varyings; fragment: render targets written
    bool writes_depth, uses_discard, writes_point_size;
    bool uses_gmem;         // global memory access: bind the guest heap at GMEM_BUFFER_INDEX
    bool uses_gmem_map;     // (GLSL compute only) gmem loads look their address up in GMap (uniform, binding
                            // GMAP_BUFFER_INDEX) and read GFast (storage, GFAST_BUFFER_INDEX) - a device-local copy of the
                            // dispatch's storage buffers - when found, stores too (copied back after the dispatch).
                            // runtime/nvn/vulkan/exec.c
    bool uses_gmem_store;   // writes global memory (STG)
    bool uses_tint;        // fragment: reads the per-draw tint (buffer 19, float4[2]) applied to color target 0
    bool uses_rscale;       // reads the resolution-scale table (fragment/compute buffer 18): float4 [0] = render
                            // target scale, [1 + i] = allocation scale of texture i
    uint32_t local_mem;     // bytes of local memory
    uint32_t num_insts;
    char error[256];        // set when translation fails
    uint64_t scf_hash;      // (LARECOMP_SCF) the shader's hash as LARECOMP_SCF_ONLY takes it (fragment: as in the logs)
    char scf_note[96];      // (LARECOMP_SCF) structured, or why not; empty when it wasn't tried
    char stats[256];        // (LARECOMP_SHADER_STATS) counts of what the translated code does; empty when not asked
} ShaderInfo;

// Global memory (LDG/STG) is addressed through one buffer that wraps the guest heap.
#define GMEM_BUFFER_INDEX 17
// (GLSL compute, Vulkan) the fast copy of a dispatch's storage buffers: its address table and its data
#define GMAP_BUFFER_INDEX 20
#define GFAST_BUFFER_INDEX 21
#define GMAP_MAX 16  // ranges in the table (GMap { uvec4 gmap[GMAP_MAX + 1]; }: [i] = addr lo, addr hi, size, word offset;
                     // [GMAP_MAX].x = count)
extern uint64_t maxwell_gmem_base, maxwell_gmem_size;
// GLSL: the heap in chunks of 1 << MAXWELL_GMEM_CHUNK_SHIFT bytes, each imported when the game first uses it (exec.c
// gc_*, where one import of the whole heap is slow to submit: amdgpu re-checks every page of a userptr buffer at each
// submission - Steam Deck). Shaders reach a chunk through a table of device addresses (GL_EXT_buffer_reference).
#define MAXWELL_GMEM_CHUNK_SHIFT 24
extern bool maxwell_gmem_lazy;
// GLSL KIL as discard (terminate, the default) or demote (LARECOMP_KIL_DEMOTE=1; translate.c KIL)
extern bool maxwell_discard_terminate;
// (diagnostic, LARECOMP_TEX_LOD0=1) fragment shaders' implicit-LOD lookups read level 0 (bias as the level): no derivatives
extern bool maxwell_tex_lod0;
// Fragment positions that a shader passes into half-precision math are snapped to pixel + 0.25 first (translate.c
// snap_fp16_fragcoord): halves keep no fraction from 1024 up, and NVIDIA rounds x + 0.5 to the even neighbour where
// AMD truncates - 2x2 blocks right of x = 1024. 2 (default, ImJacksLackOfBeetus's original): wherever half math
// uses the position; 1: only where every use is half math (left the battle-map units blocky on an RTX 3050 Ti);
// 0: off. LARECOMP_FP16_SNAP.
extern int maxwell_fp16_snap;
// GLSL: keep 32-bit denormals (SPIR-V DenormPreserve). Maxwell shaders pass integers through float registers and
// varyings (a flat input read back with floatBitsToUint); small ones are denormal bit patterns, which a GPU that
// flushes denormals (AMD) turns into 0. Set by the backend when the device supports it.
extern bool maxwell_glsl_denorm_preserve;
// (GLSL) compute subgroups are 64 lanes (no 32-lane size control: GCN, e.g. an RX 580): each half of a subgroup
// plays one 32-lane warp - lane ids, lane masks, votes and shuffles are per half (runtime/nvn/vulkan/device.c sets it)
extern bool maxwell_glsl_warp64;
// (GLSL) half -> float mode (h2f / unpack_h2): software integer bit-twiddling, hardware unpackHalf2x16 in all stages,
// or hardware unpackHalf2x16 in fragment and compute shaders only (keeping vertex shaders on integer h2f).
// Set by runtime/nvn/vulkan/device.c by default only on AMD's native Windows driver; LARECOMP_H2F=hw|fscs|soft overrides.
enum { MAXWELL_H2F_SOFT = 0, MAXWELL_H2F_HW = 1, MAXWELL_H2F_FSCS = 2 };
extern int maxwell_glsl_hw_h2f;
static inline bool maxwell_glsl_use_hw_h2f(int stage) {
    return maxwell_glsl_hw_h2f == MAXWELL_H2F_HW ||
           (maxwell_glsl_hw_h2f == MAXWELL_H2F_FSCS && (stage == STAGE_FRAGMENT || stage == STAGE_COMPUTE));
}
// (GLSL) structured control flow (scf.h) instead of the switch (pc) loop: LARECOMP_SCF=1 for every shader it handles,
// LARECOMP_SCF_ONLY=<hash>[,...] only those (runtime/nvn/vulkan/device.c sets them)
extern bool maxwell_scf;
extern uint64_t maxwell_scf_only[16];
extern int maxwell_scf_nonly;
// (diagnostic, LARECOMP_NAN_SCRUB) fragment shaders write 0 instead of NaN / infinity to float render targets:
// all of them (maxwell_nan_scrub, no list) or those whose hash is listed
extern bool maxwell_nan_scrub;
// S2R SR_Y_DIRECTION from the draw's window origin (translate.c); LARECOMP_YDIR=0: always -1 (before 0.1.6)
extern bool maxwell_ydir_fix;
// (GLSL, LARECOMP_VK_RAW_ATTRIBS=1) vertex inputs read as raw integers and decoded per draw from a pushed format
// byte per input (translate.c vattr, exec.c raw_vertex_format): a vertex shader's translation no longer depends on
// the formats the game feeds it (ShaderKey attr_kind stays 0)
extern bool maxwell_vs_raw_attribs;
extern bool maxwell_audit;  // (LARECOMP_AUDIT) log the shaders that use direction-sensitive operations
extern bool maxwell_nan_find;  // (LARECOMP_NAN_SCRUB=find) and each scrubbing shader reports its hash (NANREP_BUFFER_INDEX)
#define NANREP_BUFFER_INDEX 23  // (GLSL, Vulkan) uint w[2 + 2 * NANREP_SLOTS]: a hash table of the reporting shaders' hashes
#define NANREP_SLOTS 61
extern uint64_t maxwell_nan_only[16];
extern int maxwell_nan_nonly;
// (GLSL) LARECOMP_SHADER_STATS=all|<hash>[,...]: count what those shaders' translated code does (ShaderInfo::stats)
extern bool maxwell_stats_all;
extern uint64_t maxwell_stats_only[16];
extern int maxwell_stats_nonly;
// Debug: when translating the shader whose code starts at maxwell_dbg_code, output register
// maxwell_dbg_reg as captured after the instruction at maxwell_dbg_pc (greyscale, all targets).
extern const uint8_t *maxwell_dbg_code;
extern uint32_t maxwell_dbg_pc;
extern int maxwell_dbg_reg;
// Debug: the vertex shader at maxwell_dbg_vs writes each vertex's position to buffer 18 (slot iid*8+vid).
extern const uint8_t *maxwell_dbg_vs;
#define DBG_VS_BUFFER_INDEX 29

// code: shader binary (with the 0x50-byte SPH header for graphics stages)
ShaderInfo *maxwell_translate(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key);
void maxwell_free(ShaderInfo *s);
// The bytes maxwell_translate reads of a program (header, SPH and code up to its end, as it finds it): what a cached
// translation is keyed on. 0 when the result also depends on bytes past that (a BRX jump table in the constants).
size_t maxwell_input_size(const uint8_t *blob, size_t max_size, int stage);
// The same for a program with a BRX: its size, with *h a hash of the jump-table entries the translator reads (in the
// constants at blob + max_size) - to key it together with the code. 0: not a program.
size_t maxwell_brx_input(const uint8_t *blob, size_t max_size, int stage, uint64_t *h);
// Disassemble for debugging (writes text to f).
void maxwell_disassemble(const uint8_t *code, size_t max_size, int stage, void *file);
