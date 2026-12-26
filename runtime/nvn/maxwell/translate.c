// Maxwell (SM 5.x) shader binary -> Metal Shading Language, or Vulkan GLSL (key->glsl; contract in shader.h).
//
// The binary is an NVN header (0x30), the shader program header (SPH, 0x50; graphics stages), then
// instructions in groups of four 64-bit words (one scheduling word + three instructions).
// Registers are emitted as `uint` variables; float ops use as_type<> conversions. Shaders with
// branches become a `switch (pc)` state machine with explicit SSY/PBK/PCNT stacks.
//
// GLSL: the instruction body is generated in the MSL spelling and converted by glsl_rewrite() (a token-aware
// pass: as_type<T>() -> as_u/as_f overloads, float4 -> vec4, ulong -> uint64_t, char()/short() casts -> sx8/sx16,
// in.x / out.x stage I/O -> GLSL globals and built-ins), helpers with MSL names (saturate, fmin, clz, mulhi, ...)
// are defined in the GLSL prelude, and the structurally different constructs (texture lookups, global memory,
// half-float packing, subgroup shuffles, barriers, discard, declarations and entry point) are emitted per dialect.
// The MSL text is byte-identical to the MSL-only translator (tools/test_translate.c checks it).
#if defined(_WIN32)
#include <malloc.h>  // alloca
#endif
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "scf.h"
#include "shader.h"

#ifndef LOG  // (runtime/rt.h's; the translator is also built without the runtime)
#define LOG(...) fprintf(stderr, __VA_ARGS__)
#endif

// Ctx.audit bits (maxwell_audit, LARECOMP_AUDIT): operations that could see the image the wrong way up
enum {
    AU_SHFL_FS = 1,      // SHFL in a fragment shader
    AU_FSWZ_NONFS = 2,   // FSWZADD outside fragment shaders (a plain add)
    AU_FSWZ_FLIPY = 4,   // FSWZADD in a fragment shader of a lower-left-origin (flip_y) draw: rows not swapped
    AU_FSWZ_FS = 8,      // any FSWZADD in a fragment shader
    AU_GATHER = 16,      // texture gather
    AU_GATHER_OFF = 32,  // ... with an offset
    AU_TXD = 64,         // TXD
    AU_FRAGCOORD = 128,  // a fragment shader reads the fragment position
    AU_YDIR = 256        // S2R SR_Y_DIRECTION (we answer -1, lower-left, whatever the window origin)
};

uint64_t maxwell_gmem_base, maxwell_gmem_size;
bool maxwell_gmem_lazy;  // (shader.h)
bool maxwell_discard_terminate = true;  // (shader.h)
bool maxwell_tex_lod0;  // (shader.h)
int maxwell_fp16_snap = 2;  // (shader.h)
bool maxwell_glsl_denorm_preserve;
bool maxwell_glsl_warp64;
int maxwell_glsl_hw_h2f;
bool maxwell_scf;
uint64_t maxwell_scf_only[16];
int maxwell_scf_nonly;
bool maxwell_nan_scrub, maxwell_nan_find;
bool maxwell_audit;  // (LARECOMP_AUDIT) log the shaders that use direction-sensitive operations (Ctx.audit)
bool maxwell_vs_raw_attribs;  // (shader.h)
bool maxwell_ydir_fix = true;  // SR_Y_DIRECTION from the window origin (S2R 0x12); LARECOMP_YDIR=0: always -1, as before 0.1.6
uint64_t maxwell_nan_only[16];
int maxwell_nan_nonly;
bool maxwell_stats_all;
uint64_t maxwell_stats_only[16];
int maxwell_stats_nonly;
const uint8_t *maxwell_dbg_code;
uint32_t maxwell_dbg_pc;
int maxwell_dbg_reg;
const uint8_t *maxwell_dbg_vs;

#define RZ 255
#define LMEM_WORDS 256  // local memory per invocation (1 KB)
#define SMEM_WORDS 8192  // compute shared memory (32 KB: every desktop GPU has it; Maxwell allows 48 KB)
#define PT 7

typedef struct {
    char *buf;
    size_t len, cap;
} Str;

static void sp(Str *s, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (s->len + n + 1 > s->cap) {
        s->cap = (s->len + n + 1) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    vsnprintf(s->buf + s->len, n + 1, fmt, ap2);
    va_end(ap2);
    s->len += n;
}

typedef struct {
    const uint8_t *code;   // first instruction group
    size_t ninsts;         // number of 8-byte words to scan
    int stage;
    const ShaderKey *key;
    ShaderInfo *info;
    Str body;
    uint8_t reg_used[256];
    uint8_t pred_used[8];
    uint32_t in_attr_mask, out_attr_mask;
    uint32_t vs_in_comp[32];
    bool uses_branches, uses_cal, uses_cc, uses_local, uses_shared, uses_vid, uses_iid, uses_frag_coord, uses_front_facing, uses_lane;
    uint32_t audit;  // AU_* bits (maxwell_audit)
    bool uses_rscale;  // resolution-scale table (fragment/compute only)
    uint64_t buf_used;  // texture slots read as buffer textures (bfetch<slot>)
    uint32_t flat_mask;           // fragment inputs using constant (flat) interpolation
    uint32_t noperspective_mask;  // fragment inputs using pass (linear) interpolation
    uint32_t omap_target, omap_depth;
    int tex_slot[8192];           // texture index -> Metal slot + 1
    bool tex_weak[64];            // slot type only guessed (from a size query): the next sample decides
    bool fail;
    bool branchy;  // program uses the pc state machine
    bool bar_split;  // (GLSL compute with the pc state machine) BAR leaves the loop: barrier() where lanes have reconverged
    bool uses_bar_split;
    int ipa_mode;  // interpolation mode of the IPA being translated (-1 for plain loads)
    int ipa_mul;   // its multiplier register (mode 1: the result is the "pass" value attr/w times this register)
    // GLSL (fields kept last: the MSL path's layout, including its out-of-range reg_used writes, is unchanged)
    bool glsl;               // emit Vulkan GLSL: dialect-specific constructs here, the rest via glsl_rewrite()
    bool uses_gmem_store;    // STG present: the gmem buffer is not readonly
    uint32_t cbuf_need[18];  // highest constant vec4 index + 1 per cbuf (array size of the GLSL block)
    // (LARECOMP_SHADER_STATS) what the emitted instructions do, in total and inside loops (see emit_counted)
    bool stats_on;
    const bool *st_loop;     // per instruction index: inside a backward-branch range
    size_t st_nloop;
    uint32_t st_insns[2], st_branches;                    // [0] all, [1] in loops
    uint32_t st_cat[7][2];                                // ST_TEX..ST_CBUFDYN, [0] all, [1] in loops
    unsigned lmem_words;     // local memory array size (a power of two <= LMEM_WORDS): maxwell_translate
} Ctx;
enum { ST_TEX, ST_BFETCH, ST_GMEM, ST_I64, ST_MINMAX, ST_PRED, ST_CBUFDYN };

static uint64_t bits(uint64_t w, int lo, int n) { return (w >> lo) & ((n == 64) ? ~0ull : ((1ull << n) - 1)); }
static int64_t sbits(uint64_t w, int lo, int n) {
    int64_t v = (int64_t)bits(w, lo, n);
    return (v & (1ll << (n - 1))) ? v - (1ll << n) : v;
}

static void fail(Ctx *c, const char *fmt, ...) {
    if (c->fail) return;
    c->fail = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->info->error, sizeof c->info->error, fmt, ap);
    va_end(ap);
}

// Branch targets may point at a scheduling word; execution continues at the next instruction.
static uint32_t norm_target(int64_t t) {
    if (t >= 0 && ((t / 8) % 4) == 0) t += 8;
    return (uint32_t)t;
}

// ------------------------------------------------------------------ operands
static const char *reg(Ctx *c, int r, char *buf) {
    if (r == RZ) return "0u";
    c->reg_used[r] = 1;
    sprintf(buf, "r%d", r);
    return buf;
}

#define R(r) reg(c, (r), alloca(16))
#define F(expr) fmt_f(alloca(512), (expr))
static char *fmt_f(char *b, const char *e) { sprintf(b, "as_type<float>(%s)", e); return b; }

static const char *pred(Ctx *c, int p, bool neg, char *buf) {
    if (p == PT) return neg ? "false" : "true";
    c->pred_used[p] = 1;
    sprintf(buf, "%sp%d", neg ? "!" : "", p);
    return buf;
}
#define P(p, n) pred(c, (p), (n), alloca(16))

static const char *cbuf_ref(Ctx *c, int idx, int64_t off, const char *dyn, char *buf) {
    c->info->cbuf_mask |= 1u << idx;
    if (off + 16 > (int64_t)c->info->cbuf_size[idx]) c->info->cbuf_size[idx] = (uint32_t)((off + 16 + 255) & ~255);
    if (dyn) c->info->cbuf_dynamic |= 1u << idx;
    if (!dyn && idx < 18 && off >= 0 && (uint32_t)(off >> 4) + 1 > c->cbuf_need[idx]) c->cbuf_need[idx] = (uint32_t)(off >> 4) + 1;
    if (dyn) sprintf(buf, "cbr(cb%d, (%s) + %lldu)", idx, dyn, (long long)off);
    else sprintf(buf, "cb%d[%lld][%lld]", idx, (long long)(off >> 4), (long long)((off >> 2) & 3));
    return buf;
}

// Operand B in its register / constant buffer / immediate forms, selected by the opcode class.
typedef enum { B_REG, B_CBUF, B_IMM } BForm;

static BForm b_form(uint64_t w) {
    uint64_t top = w >> 60;
    if (top == 0x5) return B_REG;
    if (top == 0x4) return B_CBUF;
    return B_IMM;
}

static const char *operand_b(Ctx *c, uint64_t w, bool float_imm, char *buf) {
    switch (b_form(w)) {
    case B_REG: return reg(c, (int)bits(w, 20, 8), buf);
    case B_CBUF: return cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, buf);
    default: {
        uint32_t v = (uint32_t)bits(w, 20, 19) | ((uint32_t)bits(w, 56, 1) << 19);
        if (float_imm) v <<= 12;
        else if (v & 0x80000u) v |= 0xFFF00000u;  // sign-extend 20 bits
        sprintf(buf, "0x%08xu", v);
        return buf;
    }
    }
}
#define B(fi) operand_b(c, w, (fi), alloca(128))

// The "C" operand of three-source ops: REG_39, or the cbuf/reg swap form (0x51/0x53/... classes).
static const char *operand_c_for_ffma(Ctx *c, uint64_t w, char *buf, const char **b_out, char *bbuf) {
    uint64_t op8 = w >> 56;
    if ((op8 & 0xF8) == 0x50 && (op8 & 7) != 0) {  // e.g. 0x51: B = REG_39, C = cbuf
        *b_out = reg(c, (int)bits(w, 39, 8), bbuf);
        return cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, buf);
    }
    *b_out = operand_b(c, w, true, bbuf);
    return reg(c, (int)bits(w, 39, 8), buf);
}

static void set_reg(Ctx *c, int r, const char *expr) {
    if (r == RZ) return;
    c->reg_used[r] = 1;
    sp(&c->body, "    r%d = %s;\n", r, expr);
}

static const char *fneg_abs(const char *e, bool neg, bool abs_, char *buf) {
    if (abs_ && neg) sprintf(buf, "(-abs(%s))", e);
    else if (abs_) sprintf(buf, "abs(%s)", e);
    else if (neg) sprintf(buf, "(-%s)", e);
    else return e;
    return buf;
}
#define NA(e, n, a) fneg_abs((e), (n), (a), alloca(600))

static const char *fresult(const char *e, bool sat, char *buf) {
    if (sat) sprintf(buf, "as_type<uint>(saturate(%s))", e);
    else sprintf(buf, "as_type<uint>(%s)", e);
    return buf;
}
#define FRES(e, sat) fresult((e), (sat), alloca(700))

static const char *cmp_op(int op) {
    static const char *const ops[] = {"false", "<", "==", "<=", ">", "!=", ">=", "num", "nan",
                                      "<", "==", "<=", ">", "!=", ">=", "true"};
    return ops[op & 15];
}

// float comparison including unordered variants
static void fcmp_expr(char *out, int op, const char *a, const char *b) {
    switch (op) {
    case 0: strcpy(out, "false"); break;
    case 15: strcpy(out, "true"); break;
    case 7: sprintf(out, "(!isnan(%s) && !isnan(%s))", a, b); break;
    case 8: sprintf(out, "(isnan(%s) || isnan(%s))", a, b); break;
    default:
        if (op < 7) sprintf(out, "(%s %s %s)", a, cmp_op(op), b);
        else sprintf(out, "((%s %s %s) || isnan(%s) || isnan(%s))", a, cmp_op(op), b, a, b);
    }
}

static const char *bool_op(int op) { return op == 0 ? "&&" : op == 1 ? "||" : "!="; }

static void icmp_expr(char *out, int op, const char *a, const char *b, bool is_signed) {
    static const char *const ops[] = {"false", "<", "==", "<=", ">", "!=", ">=", "true"};
    if (op == 0) strcpy(out, "false");
    else if (op == 7) strcpy(out, "true");
    else if (is_signed) sprintf(out, "(int(%s) %s int(%s))", a, ops[op], b);
    else sprintf(out, "(%s %s %s)", a, ops[op], b);
}

// ------------------------------------------------------------------ attributes
// Maxwell attribute space: 0x70 position, 0x80 + 16*i generic attribute i, 0x2F8 instance id,
// 0x2FC vertex id, 0x3FC front facing, 0x6C point size.
static void attr_load(Ctx *c, int dst, uint32_t addr, const char *idx) {
    char e[256];
    if (idx) { fail(c, "indexed attribute load"); return; }
    if (c->stage == STAGE_VERTEX) {
        if (addr >= 0x80 && addr < 0x280) {
            int a = (addr - 0x80) >> 4, comp = (addr >> 2) & 3;
            c->in_attr_mask |= 1u << a;
            c->vs_in_comp[a] |= 1u << comp;
            int kind = c->key ? c->key->attr_kind[a] : 0;
            if (c->glsl && maxwell_vs_raw_attribs) sprintf(e, "va%d[%d]", a, comp);  // (raw: decoded once at the start, below)
            else if (kind == 0) sprintf(e, "as_type<uint>(in.a%d[%d])", a, comp);
            else sprintf(e, "as_type<uint>(in.a%d[%d])", a, comp);
        } else if (addr == 0x2F8) { c->uses_iid = true; strcpy(e, "iid"); }
        else if (addr == 0x2FC) { c->uses_vid = true; strcpy(e, "vid"); }
        else { sprintf(e, "0u /* attr %#x */", addr); }
    } else if (c->stage == STAGE_FRAGMENT) {
        if (addr >= 0x70 && addr < 0x80) {
            c->uses_frag_coord = true;
            if (c->glsl) c->audit |= AU_FRAGCOORD;
            int comp = (addr >> 2) & 3;
            if (comp == 0 && c->key && c->key->flip_x) {  // mirror mode's composite: x mirrored (rscale[65].x = width)
                c->uses_rscale = true;
                strcpy(e, "as_type<uint>(rscale[65][0] - (in.pos[0] - rscale[0][2]) / rscale[0][0])");
            } else if (comp < 2) {  // guest pixel units: the render target may be allocated larger
                c->uses_rscale = true;
                sprintf(e, "as_type<uint>((in.pos[%d] - rscale[0][%d]) / rscale[0][%d])", comp, comp + 2, comp);
            } else {
                sprintf(e, "as_type<uint>(in.pos[%d])", comp);
            }
        } else if (addr >= 0x80 && addr < 0x280) {
            int a = (addr - 0x80) >> 4, comp = (addr >> 2) & 3;
            // (MSL: a mask of 0 means unknown. GLSL: the renderer always passes the vertex shader's outputs, and
            // Vulkan requires every fragment input to be a vertex output, so 0 means none.)
            if (c->key && (c->key->vs_out_mask || c->key->glsl) && !(c->key->vs_out_mask & (1u << a))) {
                strcpy(e, comp == 3 ? "0x3f800000u" : "0u");  // not provided by the vertex shader
            } else {
                c->in_attr_mask |= 1u << a;
                // IPA "pass" yields attr/w (the shader multiplies by w itself); Metal gives attr. "multiply" is the
                // pass value times a register - usually w (from the pass of position w: Metal's attr again), but a
                // shader may pass its own (the Mysterious Woods mist: 1/(v4.w * pos.w), a projective screen lookup)
                if (c->ipa_mode == 0) sprintf(e, "as_type<uint>(in.v%d[%d] * in.pos.w)", a, comp);
                else if (c->ipa_mode == 1 && c->ipa_mul != RZ) {
                    char mb[16];
                    sprintf(e, "as_type<uint>(in.v%d[%d] * in.pos.w * as_type<float>(%s))", a, comp, reg(c, c->ipa_mul, mb));
                } else sprintf(e, "as_type<uint>(in.v%d[%d])", a, comp);
            }
        } else if (addr == 0x3FC) { c->uses_front_facing = true; strcpy(e, "(front_facing ? 0xFFFFFFFFu : 0u)"); }
        else if (addr == 0x2E0 || addr == 0x2E4) { sprintf(e, "as_type<uint>(point_coord[%d])", (addr >> 2) & 1); }
        else { sprintf(e, "0u /* attr %#x */", addr); }
    } else {
        sprintf(e, "0u /* attr %#x */", addr);
    }
    set_reg(c, dst, e);
}

// IPA with a register index (address = Ra + imm, Ra usually from AL2P): the attribute is only known at run time, so
// every input the vertex shader provides is a candidate, picked by its number; the component index stays dynamic.
// GLSL fragment shaders only (vs_out_mask names the candidates there).
static void ipa_indexed(Ctx *c, int d, const char *base, uint32_t addr, int mode, int mul) {
    uint32_t mask = c->key ? c->key->vs_out_mask : 0;
    sp(&c->body, "    { uint ad_ = %s + %uu; uint ix_ = (ad_ - 128u) >> 4; uint cx_ = (ad_ >> 2) & 3u; uint iv_ = 0u;\n", base,
       addr);
    char mb[16];
    for (int a = 0; a < 32; a++) {
        if (!(mask & (1u << a))) continue;
        c->in_attr_mask |= 1u << a;
        if (mode == 0) sp(&c->body, "      if (ix_ == %du) iv_ = as_type<uint>(in.v%d[cx_] * in.pos.w);\n", a, a);
        else if (mode == 1 && mul != RZ)
            sp(&c->body, "      if (ix_ == %du) iv_ = as_type<uint>(in.v%d[cx_] * in.pos.w * as_type<float>(%s));\n", a, a,
               reg(c, mul, mb));
        else sp(&c->body, "      if (ix_ == %du) iv_ = as_type<uint>(in.v%d[cx_]);\n", a, a);
    }
    if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = iv_;\n", d); }
    sp(&c->body, "    }\n");
}

static void attr_store(Ctx *c, int src, uint32_t addr) {
    char b[16];
    const char *v = reg(c, src, b);
    if (c->glsl && c->stage != STAGE_VERTEX) {  // no vertex outputs in this stage (MSL: undeclared `out`)
        if (addr >= 0x80 && addr < 0x280) c->out_attr_mask |= 1u << ((addr - 0x80) >> 4);
        if (addr == 0x6C) c->info->writes_point_size = true;
        sp(&c->body, "    /* store attr %#x */\n", addr);
        return;
    }
    if (addr >= 0x70 && addr < 0x80) {
        sp(&c->body, "    out.pos[%d] = as_type<float>(%s);\n", (addr >> 2) & 3, v);
    } else if (addr >= 0x80 && addr < 0x280) {
        int a = (addr - 0x80) >> 4;
        c->out_attr_mask |= 1u << a;
        sp(&c->body, "    out.v%d[%d] = as_type<float>(%s);\n", a, (addr >> 2) & 3, v);
    } else if (addr == 0x6C) {
        c->info->writes_point_size = true;
        sp(&c->body, "    out.psize = as_type<float>(%s);\n", v);
    } else {
        sp(&c->body, "    /* store attr %#x */\n", addr);
    }
}


// ------------------------------------------------------------------ half precision (SM53)
// Swizzle: 0 H1_H0 (both halves), 1 F32 (one f32 used for both lanes), 2 H0_H0, 3 H1_H1.
// Merge: 0 H1_H0 (pack both), 1 F32 (lane 0 as f32), 2 MRG_H0 (replace low half), 3 MRG_H1 (replace high half).
static const char *hsrc(Ctx *c, const char *v, int swz, bool neg, bool abs_, char *buf) {
    (void)c;
    char t[300];
    sprintf(t, "hx(%s, %du)", v, swz);
    if (abs_ && neg) sprintf(buf, "(-abs(%s))", t);
    else if (abs_) sprintf(buf, "abs(%s)", t);
    else if (neg) sprintf(buf, "(-%s)", t);
    else strcpy(buf, t);
    return buf;
}
#define HS(v, sw, n, ab) hsrc(c, (v), (sw), (n), (ab), alloca(400))

static void hstore(Ctx *c, int d, const char *expr, int merge, bool sat) {
    char t[2048], e[1700];
    if (sat) sprintf(e, "saturate(%s)", expr); else strcpy(e, expr);
    if (d == RZ) return;
    c->reg_used[d] = 1;
    sprintf(t, "hpack(%s, %du, r%d)", e, merge, d);
    set_reg(c, d, t);
}

// immediate halves: 9 bits of each half's top (the low 6 mantissa bits are zero) plus separate signs
static uint32_t himm(uint64_t w) {
    uint32_t lo = ((uint32_t)bits(w, 20, 9) << 6) | ((uint32_t)bits(w, 29, 1) << 15);
    uint32_t hi = ((uint32_t)bits(w, 30, 9) << 6) | ((uint32_t)bits(w, 56, 1) << 15);
    return lo | (hi << 16);
}

static bool emit_half(Ctx *c, uint64_t w) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8);
    char t[1800], ib[32], cb[256];
    uint16_t op = (uint16_t)(w >> 48);
    // ---- HADD2 / HMUL2 (reg 5d10/5d08, cbuf 7a8x/788x, imm 7a0x/780x, 32I 2c/2a)
    int kind = -1;  // 0 add, 1 mul
    int form = -1;  // 0 reg, 1 cbuf, 2 imm, 3 32i
    if ((op & 0xfff8) == 0x5d10) { kind = 0; form = 0; }
    else if ((op & 0xfff8) == 0x5d08) { kind = 1; form = 0; }
    else if ((op & 0xfe80) == 0x7a80) { kind = 0; form = 1; }
    else if ((op & 0xfe80) == 0x7a00) { kind = 0; form = 2; }
    else if ((op & 0xfe80) == 0x7880) { kind = 1; form = 1; }
    else if ((op & 0xfe80) == 0x7800) { kind = 1; form = 2; }
    else if ((op & 0xfe00) == 0x2c00) { kind = 0; form = 3; }
    else if ((op & 0xfe00) == 0x2a00) { kind = 1; form = 3; }
    if (kind >= 0) {
        int merge, swa, swb = 0;
        bool sat, nega, absa = false, negb = false, absb = false;
        const char *bv;
        if (form == 3) {
            merge = 0; sat = bits(w, 52, 1); swa = (int)bits(w, 53, 2); nega = kind == 0 ? bits(w, 56, 1) : false;
            sprintf(ib, "0x%08xu", (uint32_t)bits(w, 20, 32)); bv = ib;
        } else {
            // field layout per Ryujinx's InstDecoders (InstHadd2*/InstHmul2*)
            merge = (int)bits(w, 49, 2); swa = (int)bits(w, 47, 2); nega = bits(w, 43, 1); absa = bits(w, 44, 1);
            if (form == 0) {
                sat = bits(w, 32, 1); absb = bits(w, 30, 1); swb = (int)bits(w, 28, 2);
                if (kind == 0) negb = bits(w, 31, 1);
                else { nega = bits(w, 31, 1); negb = false; }  // HMUL2 reg: the negate bit is A's at 31
                bv = R((int)bits(w, 20, 8));
            } else if (form == 1) {
                sat = bits(w, 52, 1); negb = kind == 0 ? bits(w, 56, 1) : false; absb = bits(w, 54, 1); swb = 1;
                bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            } else {
                sat = bits(w, 52, 1); swb = 0;
                sprintf(ib, "0x%08xu", himm(w)); bv = ib;
            }
        }
        sprintf(t, kind == 0 ? "(%s + %s)" : "(%s * %s)", HS(R(a), swa, nega, absa), HS(bv, swb, negb, absb));
        hstore(c, d, t, merge, sat);
        return true;
    }
    // ---- HFMA2 (reg 5d00, cr 70xx|0x80, rc 60xx|0x80, imm 70xx, 32I 28)
    form = -1;
    if ((op & 0xfff8) == 0x5d00) form = 0;
    else if ((op & 0xf880) == 0x7080) form = 1;  // b = cbuf, c = reg
    else if ((op & 0xf880) == 0x6080) form = 2;  // b = reg, c = cbuf
    else if ((op & 0xf880) == 0x7000) form = 3;  // b = imm, c = reg
    else if ((op & 0xfe00) == 0x2800) form = 4;  // 32I: c = d
    if (form >= 0) {
        int merge, swa = (int)bits(w, 47, 2), swb = 0, swc = 0;
        bool sat, negb, negc;
        const char *bv, *cv;
        char cb2[256];
        switch (form) {  // field layout per Ryujinx's InstDecoders (InstHfma2*); NegA is applied to B (same product)
        case 0:
            merge = (int)bits(w, 49, 2); sat = bits(w, 32, 1); negb = bits(w, 31, 1); negc = bits(w, 30, 1);
            swb = (int)bits(w, 28, 2); swc = (int)bits(w, 35, 2);
            bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8));
            break;
        case 1:  // b = cbuf, c = reg
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = bits(w, 56, 1); negc = bits(w, 51, 1);
            swb = 1; swc = (int)bits(w, 53, 2);
            bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); cv = R((int)bits(w, 39, 8));
            break;
        case 2:  // b = reg (field at 39), c = cbuf
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = bits(w, 56, 1); negc = bits(w, 51, 1);
            swb = (int)bits(w, 53, 2); swc = 1;
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb2);
            break;
        case 3:  // b = imm, c = reg
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = false; negc = bits(w, 51, 1);
            swb = 0; swc = (int)bits(w, 53, 2);
            sprintf(ib, "0x%08xu", himm(w)); bv = ib; cv = R((int)bits(w, 39, 8));
            break;
        default:  // 32I: c = d
            merge = 0; sat = false; negb = false; negc = bits(w, 51, 1);
            swa = (int)bits(w, 47, 2); swb = 0; swc = 0;
            sprintf(ib, "0x%08xu", (uint32_t)bits(w, 20, 32)); bv = ib; cv = R(d);
            break;
        }
        sprintf(t, "fma(%s, %s, %s)", HS(R(a), swa, false, false), HS(bv, swb, negb, false), HS(cv, swc, negc, false));
        hstore(c, d, t, merge, sat);
        return true;
    }
    // ---- HSETP2 immediate (7e0x) / constant buffer (7e8x): B is two immediate halves (as HADD2's), or a cbuf value
    // read as one f32 (as HADD2's cbuf form, with its neg 56 / abs 54); the compare and HAnd move to 49 / 53
    if ((op & 0xfe80) == 0x7e00 || (op & 0xfe80) == 0x7e80) {
        const char *x = HS(R(a), (int)bits(w, 47, 2), bits(w, 43, 1), bits(w, 44, 1));
        const char *y;
        if ((op & 0xfe80) == 0x7e00) {
            sprintf(ib, "0x%08xu", himm(w));
            y = HS(ib, 0, false, false);
        } else {
            y = HS(cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb), 1, bits(w, 56, 1), bits(w, 54, 1));
        }
        int cop = (int)bits(w, 49, 4), bop = (int)bits(w, 45, 2);
        const char *pp = P((int)bits(w, 39, 3), bits(w, 42, 1));
        char lx[512], ly[512];
        sp(&c->body, "    { float2 hx_ = %s, hy_ = %s; bool pp = %s;\n", x, y, pp);
        fcmp_expr(lx, cop, "hx_.x", "hy_.x");
        fcmp_expr(ly, cop, "hx_.y", "hy_.y");
        sp(&c->body, "      bool l = %s, h = %s;\n", lx, ly);
        int pa = (int)bits(w, 3, 3), pb = (int)bits(w, 0, 3);
        if (bits(w, 53, 1)) sp(&c->body, "      l = l && h; h = !l;\n");
        if (pa != PT) { c->pred_used[pa] = 1; sp(&c->body, "      p%d = l %s pp;\n", pa, bool_op(bop)); }
        if (pb != PT) { c->pred_used[pb] = 1; sp(&c->body, "      p%d = h %s pp;\n", pb, bool_op(bop)); }
        sp(&c->body, "    }\n");
        return true;
    }
    // ---- HSETP2 / HSET2 (reg forms)
    if ((op & 0xfff8) == 0x5d20 || (op & 0xfff8) == 0x5d18) {
        bool setp = (op & 0xfff8) == 0x5d20;
        const char *x = HS(R(a), (int)bits(w, 47, 2), bits(w, 43, 1), bits(w, 44, 1));
        const char *y = HS(R((int)bits(w, 20, 8)), (int)bits(w, 28, 2), bits(w, 31, 1), bits(w, 30, 1));
        int cop = (int)bits(w, 35, 4), bop = (int)bits(w, 45, 2);
        const char *pp = P((int)bits(w, 39, 3), bits(w, 42, 1));
        char lx[512], ly[512];
        sp(&c->body, "    { float2 hx_ = %s, hy_ = %s; bool pp = %s;\n", x, y, pp);
        fcmp_expr(lx, cop, "hx_.x", "hy_.x");
        fcmp_expr(ly, cop, "hx_.y", "hy_.y");
        sp(&c->body, "      bool l = %s, h = %s;\n", lx, ly);
        if (setp) {
            int pa = (int)bits(w, 3, 3), pb = (int)bits(w, 0, 3);
            if (bits(w, 49, 1)) {  // .H_AND: each half is combined with the predicate first, then they're ANDed
                sp(&c->body, "      l = (l %s pp) && (h %s pp); h = !l;\n", bool_op(bop), bool_op(bop));
                if (pa != PT) { c->pred_used[pa] = 1; sp(&c->body, "      p%d = l;\n", pa); }
                if (pb != PT) { c->pred_used[pb] = 1; sp(&c->body, "      p%d = h;\n", pb); }
            } else {
                if (pa != PT) { c->pred_used[pa] = 1; sp(&c->body, "      p%d = l %s pp;\n", pa, bool_op(bop)); }
                if (pb != PT) { c->pred_used[pb] = 1; sp(&c->body, "      p%d = h %s pp;\n", pb, bool_op(bop)); }
            }
        } else {
            bool bf = bits(w, 49, 1);
            if (d != RZ) {
                c->reg_used[d] = 1;
                sp(&c->body, "      l = l %s pp; h = h %s pp;\n", bool_op(bop), bool_op(bop));
                sp(&c->body, bf ? "      r%d = (l ? 0x3c00u : 0u) | (h ? 0x3c000000u : 0u);\n"
                                : "      r%d = (l ? 0xFFFFu : 0u) | (h ? 0xFFFF0000u : 0u);\n", d);
            }
        }
        sp(&c->body, "    }\n");
        return true;
    }
    return false;
}

// ------------------------------------------------------------------ textures
static int tex_slot(Ctx *c, uint32_t index, int type, bool shadow, bool array) {
    if (index >= 8192) return 0;
    if (c->tex_slot[index]) {
        int s = c->tex_slot[index] - 1;
        if (type >= 0 && c->tex_weak[s]) {
            ShaderTexture *t = &c->info->tex[s];
            t->type = (uint8_t)type;
            t->shadow = shadow;
            t->is_array = array;
            c->tex_weak[s] = false;
        } else if (c->glsl && type >= 0 && (c->info->tex[s].type != type || c->info->tex[s].shadow != shadow)) {
            fail(c, "texture %u used as two types", index);  // one GLSL sampler type per binding
        }
        return s;
    }
    bool weak = type < 0;
    if (weak) type = TEXTYPE_2D;
    int s = c->info->ntex++;
    if (s >= 31) { fail(c, "too many textures"); return 0; }
    c->tex_slot[index] = s + 1;
    c->tex_weak[s] = weak;
    ShaderTexture *t = &c->info->tex[s];
    t->handle_offset = index * 4;
    t->type = (uint8_t)type;
    t->shadow = shadow;
    t->is_array = array;
    return s;
}

static const char *tex_type_name(int t) {
    switch (t) {
    case TEXTYPE_1D: return "1d";
    case TEXTYPE_3D: return "3d";
    case TEXTYPE_CUBE: return "cube";
    case TEXTYPE_2D_ARRAY: return "2d_array";
    case TEXTYPE_CUBE_ARRAY: return "cube_array";
    case TEXTYPE_1D_ARRAY: return "1d_array";
    default: return "2d";
    }
}

// Write texture results: component mask selects which of r,g,b,a go to consecutive registers.
static void write_tex_result(Ctx *c, int slot, const char *call, uint32_t mask, int d0, int d1, bool texs, bool f16) {
    sp(&c->body, "    { float4 t = %s;\n", call);
    (void)slot;
    if (f16) {
        // TEXS/TLDS .F16: components (in mask order) packed as half pairs into d0 (lo, hi) and d1 (lo, hi)
        int comps[4], n = 0;
        for (int comp = 0; comp < 4; comp++) if (mask & (1u << comp)) comps[n++] = comp;
        char v[4][16];
        for (int i = 0; i < 4; i++) { if (i < n) sprintf(v[i], "t[%d]", comps[i]); else strcpy(v[i], "0.0f"); }
        const char *pk = c->glsl ? "      r%d = packHalf2x16(vec2(%s, %s));\n" : "      r%d = as_type<uint>(half2(half(%s), half(%s)));\n";
        if (d0 != RZ) { c->reg_used[d0] = 1; sp(&c->body, pk, d0, v[0], v[1]); }
        if (d1 != RZ) { c->reg_used[d1] = 1; sp(&c->body, pk, d1, v[2], v[3]); }
        sp(&c->body, "    }\n");
        return;
    }
    int regs[4], n = 0;
    if (texs) {
        // TEXS: up to two components in d0/d0+1, two more in d1/d1+1
        int out[4] = {d0, d0 == RZ ? RZ : d0 + 1, d1, d1 == RZ ? RZ : d1 + 1};
        for (int i = 0; i < 4; i++) regs[i] = out[i];
    } else {
        for (int i = 0; i < 4; i++) regs[i] = d0 == RZ ? RZ : d0 + i;
    }
    for (int comp = 0; comp < 4; comp++) {
        if (!(mask & (1u << comp))) continue;
        int r = regs[n++];
        if (r != RZ) { c->reg_used[r] = 1; sp(&c->body, "      r%d = as_type<uint>(t[%d]);\n", r, comp); }
    }
    sp(&c->body, "    }\n");
}

// Integer texel coordinates in guest units -> the (possibly larger) allocation of texture slot `slot`.
static const char *RSC2(Ctx *c, int slot, const char *fmt, ...) {
    static char bufs[4][1024];
    static int bi;
    char *o = bufs[bi++ & 3];
    char inner[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(inner, sizeof inner, fmt, ap);
    va_end(ap);
    if (c->stage == STAGE_VERTEX) { snprintf(o, 1024, "%s", inner); return o; }
    c->uses_rscale = true;
    if (c->stage == STAGE_FRAGMENT) {  // (rscf: the texel under this fragment when the texture is flagged screen-sized)
        c->uses_frag_coord = true;
        if (c->key && c->key->flip_x)  // mirror mode's composite: guest x mirrored (as the attribute load)
            snprintf(o, 1024, "rscf(%s, rscale[%d], float2(rscale[65][0] - (in.pos[0] - rscale[0][2]) / rscale[0][0], "
                     "(in.pos[1] - rscale[0][3]) / rscale[0][1]))", inner, slot + 1);
        else
            snprintf(o, 1024, "rscf(%s, rscale[%d], float2((in.pos[0] - rscale[0][2]) / rscale[0][0], "
                     "(in.pos[1] - rscale[0][3]) / rscale[0][1]))", inner, slot + 1);
        return o;
    }
    snprintf(o, 1024, "rsc(%s, rscale[%d])", inner, slot + 1);
    return o;
}

// TEXS / TLDS: texture_info selects target and coordinate layout
static const char *alayer(Ctx *c, const char *r, int slot, char *buf) {
    if (c->glsl) sprintf(buf, "min(%s, uint(tsize%d(0).z) - 1u)", r, slot);
    else sprintf(buf, "min(%s, t%d.get_array_size() - 1u)", r, slot);
    return buf;
}
#define ALAYER(r, slot) alayer(c, (r), (slot), alloca(96))

// GLSL texture lookup on slot `slot` (its type is final here: a conflicting use fails in tex_slot).
// co: coordinate expressions (1 for 1D, 2 for 2D, 3 for 3D / cube), layer: uint expression or NULL, dref: depth
// reference or NULL, lod_kind 0 implicit / 1 level / 2 bias / 3 gradients (lod: "dPdx, dPdy"), off: ivec2 texel
// offset or NULL.
// GLSL offsets must be constants, so register offsets move the coordinates by offset / size of the level
// (level 0 for implicit-LOD lookups). Non-fragment stages have no implicit LOD: level 0 (+ bias).
static void glsl_sample(Ctx *c, char *out, int slot, const char *const *co, const char *layer, const char *dref,
                        int lod_kind, const char *lod, const char *off) {
    if (c->fail) { strcpy(out, "vec4(0.0f)"); return; }  // e.g. a type conflict: tex[slot] is not this lookup's type
    const ShaderTexture *t = &c->info->tex[slot];
    int type = t->type;
    bool cube = type == TEXTYPE_CUBE || type == TEXTYPE_CUBE_ARRAY;
    int n = (type == TEXTYPE_1D || type == TEXTYPE_1D_ARRAY) ? 1 : (type == TEXTYPE_2D || type == TEXTYPE_2D_ARRAY) ? 2 : 3;
    if (maxwell_tex_lod0 && c->stage == STAGE_FRAGMENT && (lod_kind == 0 || lod_kind == 2)) {  // (diagnostic: no derivatives)
        if (lod_kind == 0) lod = "0.0f";
        lod_kind = 1;
    }
    if (c->stage != STAGE_FRAGMENT && lod_kind != 1 && lod_kind != 3) {  // (explicit gradients work in any stage)
        if (lod_kind == 0) lod = "0.0f";
        lod_kind = 1;
    }
    if (t->shadow && type == TEXTYPE_3D) { fail(c, "3d shadow texture"); strcpy(out, "vec4(0.0f)"); return; }
    if (layer && type != TEXTYPE_1D_ARRAY && type != TEXTYPE_2D_ARRAY && type != TEXTYPE_CUBE_ARRAY) {
        fail(c, "array lookup on a 3d texture");  // TEX .3D with the array bit
        strcpy(out, "vec4(0.0f)");
        return;
    }
    char L[600], xs[1600], P[2000];
    if (lod_kind == 1) snprintf(L, sizeof L, "int(%s)", lod); else strcpy(L, "0");
    if (n == 1) {
        if (off) snprintf(xs, sizeof xs, "(%s + float((%s).x) / float(tsize%d(%s).x))", co[0], off, slot, L);
        else snprintf(xs, sizeof xs, "%s", co[0]);
    } else if (n == 2) {
        if (off) snprintf(xs, sizeof xs, "(vec2(%s, %s) + vec2(%s) / vec2(tsize%d(%s).xy))", co[0], co[1], off, slot, L);
        else snprintf(xs, sizeof xs, "vec2(%s, %s)", co[0], co[1]);
        // (2D draws above 1x: the edge clamp, ecl in the prelude; the renderer flags the slot)
        if (c->stage == STAGE_FRAGMENT && !t->shadow && slot < 64) {
            char cl[sizeof xs];
            snprintf(cl, sizeof cl, "ecl(%s, rscale[%d].w, vec2(tsize%d(0).xy), gl_FragCoord.w)", xs, slot + 1, slot);
            snprintf(xs, sizeof xs, "%s", cl);
            c->uses_rscale = true;
            c->uses_frag_coord = true;
        }
    } else {
        if (off && !cube) snprintf(xs, sizeof xs, "vec3(vec2(%s, %s) + vec2(%s) / vec2(tsize%d(%s).xy), %s)", co[0], co[1], off, slot, L, co[2]);
        else snprintf(xs, sizeof xs, "vec3(%s, %s, %s)", co[0], co[1], co[2]);  // cube lookups take no offset
    }
    const char *extra = NULL;  // separate compare argument (cube array shadow)
    if (!t->shadow) {
        if (layer) snprintf(P, sizeof P, "vec%d(%s, float(%s))", n + 1, xs, layer);
        else snprintf(P, sizeof P, "%s", xs);
    } else if (type == TEXTYPE_CUBE_ARRAY) {
        snprintf(P, sizeof P, "vec4(%s, float(%s))", xs, layer ? layer : "0u");
        extra = dref;
    } else if (type == TEXTYPE_1D) {
        snprintf(P, sizeof P, "vec3(%s, 0.0f, %s)", xs, dref);
    } else if (layer) {
        snprintf(P, sizeof P, "vec%d(%s, float(%s), %s)", n + 2, xs, layer, dref);
    } else {
        snprintf(P, sizeof P, "vec%d(%s, %s)", n + 1, xs, dref);
    }
    char e[2000], ex[300] = "";
    if (extra) snprintf(ex, sizeof ex, ", %s", extra);
    if (lod_kind == 0) snprintf(e, sizeof e, "texture(t%d, %s%s)", slot, P, ex);
    else if (lod_kind == 1) snprintf(e, sizeof e, "textureLod(t%d, %s%s, %s)", slot, P, ex, lod);
    else if (lod_kind == 3) snprintf(e, sizeof e, "textureGrad(t%d, %s%s, %s)", slot, P, ex, lod);
    else snprintf(e, sizeof e, "texture(t%d, %s%s, %s)", slot, P, ex, lod);
    if (t->shadow) sprintf(out, "vec4(%s)", e);
    else strcpy(out, e);
}

// Buffer textures (key buf_mask): whether texture slot `slot` is bound to a buffer texture.
static bool buf_tex(Ctx *c, int slot) {
    const ShaderKey *k = c->key;
    if (!k || !c->glsl || c->stage == STAGE_VERTEX || slot < 0 || slot >= 32) return false;
    return (key_buf_mask(k) >> slot) & 1;
}

// TLDS 1D on a buffer texture: Vulkan has no 1D image that long (FE3H's light index list: 1052640 texels), so the
// texels are read from the guest heap (gmem, the imported heap). The renderer puts the heap byte offset in
// rscale[slot + 1].z and texel count | NVN format << 24 in .w (exec.c stage_set); bfetch_at decodes the format and
// returns the raw bits as floats, like the other fetches (integer formats: the integers' bits).
static bool glsl_buffer_fetch(Ctx *c, int slot, const char *idx, char *call) {
    if (!buf_tex(c, slot)) return false;
    sprintf(call, "bfetch%d(int(%s))", slot, idx);
    c->buf_used |= 1ull << slot;
    c->uses_rscale = true;
    c->info->uses_gmem = true;
    return true;
}

static const char glsl_bfetch_at[] =
    "vec4 bfetch_at(vec4 r, int i) {\n"
    "  uint off = floatBitsToUint(r.z), cw = floatBitsToUint(r.w), n = cw & 0xFFFFFFu, f = cw >> 24;\n"
    "  if (off == 0xFFFFFFFFu || uint(i) >= n) return vec4(0.0f);\n"
    "  uint words = (f >= 0x2Eu && f <= 0x30u) ? 4u : (f >= 0x22u && f <= 0x24u) ? 3u : ((f >= 0x16u && f <= 0x18u) || f == 0x29u) ? 2u : 1u;\n"
    "  uint b = (off >> 2) + uint(i) * words;\n"
    "  uint w0 = GMR(b), w1 = words > 1u ? GMR(b + 1u) : 0u, w2 = words > 2u ? GMR(b + 2u) : 0u, w3 = words > 3u ? GMR(b + 3u) : 0u;\n"
    "  float one = ((f >= 0x0Bu && f <= 0x0Cu) || (f >= 0x17u && f <= 0x18u) || (f >= 0x23u && f <= 0x24u)) ? uintBitsToFloat(1u) : 1.0f;\n"
    "  if (f == 0x25u) return unpackUnorm4x8(w0);\n"
    "  if (f == 0x11u) return vec4(unpackHalf2x16(w0), 0.0f, 1.0f);\n"
    "  if (f == 0x29u) return vec4(unpackHalf2x16(w0), unpackHalf2x16(w1));\n"
    "  if (words == 1u) return vec4(uintBitsToFloat(w0), 0.0f, 0.0f, one);\n"
    "  if (words == 2u) return vec4(uintBitsToFloat(w0), uintBitsToFloat(w1), 0.0f, one);\n"
    "  if (words == 3u) return vec4(uintBitsToFloat(w0), uintBitsToFloat(w1), uintBitsToFloat(w2), one);\n"
    "  return vec4(uintBitsToFloat(w0), uintBitsToFloat(w1), uintBitsToFloat(w2), uintBitsToFloat(w3));\n"
    "}\n";

// TEXS / TLDS in GLSL (same slot allocation order and result layout as the MSL switch in emit_texs)
static bool glsl_texs(Ctx *c, uint64_t w, bool fetch, int *slot_out, char *call, const char *A, const char *A1,
                      const char *Bv, const char *B1) {
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int info = (int)bits(w, 53, 4);
    int slot;
    const char *co[3];
    char fa[64], fa1[64], fb[64], fb1[64];
    sprintf(fa, "as_type<float>(%s)", A); sprintf(fa1, "as_type<float>(%s)", A1);
    sprintf(fb, "as_type<float>(%s)", Bv); sprintf(fb1, "as_type<float>(%s)", B1);
    if (!fetch) {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false); co[0] = fa;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, "0.0f", NULL); break;
        case 3: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, fb, NULL); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb, 0, NULL, NULL); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb1, 1, fb, NULL); break;
        case 6: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb, 1, "0.0f", NULL); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, ALAYER(A, slot), NULL, 0, NULL, NULL); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, ALAYER(A, slot), NULL, 1, "0.0f", NULL); break;
        case 9: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, true, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, A, fb1, 1, "0.0f", NULL); break;
        case 10: slot = tex_slot(c, index, TEXTYPE_3D, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 11: slot = tex_slot(c, index, TEXTYPE_3D, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, "0.0f", NULL); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 13: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, fb1, NULL); break;
        default: fail(c, "texs info %d", info); return false;
        }
    } else {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            if (!glsl_buffer_fetch(c, slot, A, call)) sprintf(call, "texelFetch(t%d, int(%s), 0)", slot, A);
            break;
        case 1: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            if (!glsl_buffer_fetch(c, slot, A, call)) sprintf(call, "texelFetch(t%d, int(%s), int(%s))", slot, A, Bv);
            break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), 0)", slot, RSC2(c, slot, "uint2(%s, %s)", A, Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), 0)", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, Bv, Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), int(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A, A1), Bv); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "texelFetch(t%d, ivec3(%s, %s, %s), 0)", slot, A, A1, Bv); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "texelFetch(t%d, ivec3(ivec2(%s), int(%s)), 0)", slot, RSC2(c, slot, "uint2(%s, %s)", A1, Bv), A); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), int(%s))", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, B1, B1), Bv); break;
        default: fail(c, "tlds info %d", info); return false;
        }
    }
    *slot_out = slot;
    return true;
}

static void emit_texs(Ctx *c, uint64_t w, bool fetch) {
    int d0 = (int)bits(w, 0, 8), d1 = (int)bits(w, 28, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int info = (int)bits(w, 53, 4);
    int msel = (int)bits(w, 50, 3);
    uint32_t mask;
    if (d1 == RZ) {
        static const uint32_t m2[] = {1, 2, 4, 8, 3, 9, 10, 12};
        mask = m2[msel];
    } else {
        static const uint32_t m4[] = {7, 11, 13, 14, 15, 15, 15, 15};
        mask = m4[msel];
    }
    char ra[16], ra1[16], rb[16], rb1[16];
    const char *A = reg(c, a, ra), *A1 = reg(c, a == RZ ? RZ : a + 1, ra1), *Bv = reg(c, b, rb),
               *B1 = reg(c, b == RZ ? RZ : b + 1, rb1);
    char call[1024];
    int slot;
    if (c->glsl) {
        char gcall[4096];
        if (!glsl_texs(c, w, fetch, &slot, gcall, A, A1, Bv, B1)) return;
        write_tex_result(c, slot, gcall, mask, d0, d1, true, !bits(w, 59, 1));
        return;
    }
    if (!fetch) {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.sample(s%d, %s)", slot, slot, F(A)); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s))", slot, slot, F(A), F(Bv)); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), level(0))", slot, slot, F(A), F(Bv)); break;
        case 3: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), level(%s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, level(%s)))", slot, slot, F(A), F(A1), F(B1), F(Bv)); break;
        case 6: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, level(0)))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), %s)", slot, slot, F(A1), F(Bv), ALAYER(A, slot)); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), %s, level(0))", slot, slot, F(A1), F(Bv), ALAYER(A, slot)); break;
        case 9: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, true, true);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, %s, level(0)))", slot, slot, F(A1), F(Bv), A, F(B1)); break;
        case 10: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 11: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s), level(0))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 13: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s), level(%s))", slot, slot, F(A), F(A1), F(Bv), F(B1)); break;
        default: fail(c, "texs info %d", info); return;
        }
    } else {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.read(uint(%s))", slot, A); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.read(uint(%s), uint(%s))", slot, A, Bv); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s)", slot, RSC2(c, slot, "uint2(%s, %s)", A, Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s)", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, Bv, Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A, A1), Bv); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.read(uint3(%s, %s, %s))", slot, A, A1, Bv); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A1, Bv), A); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, B1, B1), Bv); break;
        default: fail(c, "tlds info %d", info); return;
        }
    }
    write_tex_result(c, slot, call, mask, d0, d1, true, !bits(w, 59, 1));  // 0xd0/0xd2: .F16 results
}

// TEX (full form): coordinates from consecutive registers at gpr8, extra parameters at gpr20.
static void emit_tex(Ctx *c, uint64_t w, bool bindless) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = bindless ? 0 : (uint32_t)bits(w, 36, 13);
    int target = (int)bits(w, 29, 2);
    bool array = bits(w, 28, 1), dc = bits(w, 50, 1), aoffi = bindless ? bits(w, 36, 1) : bits(w, 54, 1);
    uint32_t mask = (uint32_t)bits(w, 31, 4);
    int lod_mode = bindless ? (int)bits(w, 37, 3) : (int)bits(w, 55, 3);  // 0 none, 1 lz, 2 lb, 3 ll, 6 lba, 7 lla
    if (bindless) { fail(c, "bindless tex"); return; }
    int type = target == 0 ? (array ? TEXTYPE_1D_ARRAY : TEXTYPE_1D)
             : target == 1 ? (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D)
             : target == 2 ? TEXTYPE_3D
                           : (array ? TEXTYPE_CUBE_ARRAY : TEXTYPE_CUBE);
    int ncoord = target == 0 ? 1 : target == 1 ? 2 : 3;
    int slot = tex_slot(c, index, type, dc, array);
    if (c->glsl) {  // same register layout as below
        char cs[3][40], lay[96], lodv[48], offv[96], drv[48], gcall[4096];
        const char *co[3], *layp = NULL, *lodp = NULL, *offp = NULL, *drp = NULL;
        int ar2 = a, p2 = b, lk = 0;
        if (array) { sprintf(lay, "min(uint(r%d), uint(tsize%d(0).z) - 1u)", a, slot); c->reg_used[a] = 1; ar2 = a + 1; layp = lay; }
        for (int i = 0; i < ncoord; i++) { sprintf(cs[i], "as_type<float>(r%d)", ar2 + i); c->reg_used[ar2 + i] = 1; co[i] = cs[i]; }
        if (lod_mode == 2 || lod_mode == 3 || lod_mode == 6 || lod_mode == 7) {
            c->reg_used[p2] = 1;
            sprintf(lodv, "as_type<float>(r%d)", p2);
            lodp = lodv;
            lk = lod_mode == 2 || lod_mode == 6 ? 2 : 1;
            p2++;
        } else if (lod_mode == 1) {
            lk = 1;
            lodp = "0.0f";
        }
        if (aoffi) { c->reg_used[p2] = 1; sprintf(offv, "int2(int(r%d << 28) >> 28, int(r%d << 24) >> 28)", p2, p2); offp = offv; p2++; }
        if (dc) { c->reg_used[p2] = 1; sprintf(drv, "as_type<float>(r%d)", p2); drp = drv; p2++; }
        glsl_sample(c, gcall, slot, co, layp, drp, lk, lodp, offp);
        write_tex_result(c, slot, gcall, mask, d, RZ, false, false);
        return;
    }
    char coords[256] = "", layer[64] = "", tmp[64];
    int ar = a;
    // the hardware clamps the array index to the layer count
    if (array) { sprintf(layer, "min(uint(r%d), t%d.get_array_size() - 1u)", a, slot); c->reg_used[a] = 1; ar = a + 1; }
    for (int i = 0; i < ncoord; i++) {
        sprintf(tmp, "%sas_type<float>(r%d)", i ? ", " : "", ar + i);
        c->reg_used[ar + i] = 1;
        strcat(coords, tmp);
    }
    int pr = b;
    char lod[96] = "", dref[64] = "", off[128] = "";
    if (lod_mode == 2 || lod_mode == 3 || lod_mode == 6 || lod_mode == 7) {
        c->reg_used[pr] = 1;
        sprintf(lod, lod_mode == 2 || lod_mode == 6 ? ", bias(as_type<float>(r%d))" : ", level(as_type<float>(r%d))", pr);
        pr++;
    } else if (lod_mode == 1) {
        strcpy(lod, ", level(0)");
    }
    if (aoffi) {
        c->reg_used[pr] = 1;
        sprintf(off, ", int2(int(r%d << 28) >> 28, int(r%d << 24) >> 28)", pr, pr);
        pr++;
    }
    if (dc) { c->reg_used[pr] = 1; sprintf(dref, "as_type<float>(r%d)", pr); pr++; }
    const char *vec = ncoord == 1 ? "" : ncoord == 2 ? "float2" : "float3";
    char call[1024];
    if (dc)
        sprintf(call, "float4(t%d.sample_compare(s%d, %s(%s)%s%s, %s%s%s))", slot, slot, vec, coords, array ? ", " : "",
                layer, dref, lod, off);
    else
        sprintf(call, "t%d.sample(s%d, %s(%s)%s%s%s%s)", slot, slot, vec, coords, array ? ", " : "", layer, lod, off);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// TXD: lookup with explicit derivatives. Coordinates from consecutive registers at gpr8, then (array or .AOFFI) one
// more register: array layer in bits 0-15, texel offset x / y as signed 4-bit fields at bits 16 / 20. Derivatives at
// gpr20, per coordinate a (d/dx, d/dy) pair: 1D x.dx, x.dy; 2D x.dx, x.dy, y.dx, y.dy. 1D and 2D (array) only.
static void emit_txd(Ctx *c, uint64_t w, bool bindless) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), g = (int)bits(w, 20, 8), tt = (int)bits(w, 28, 3);
    uint32_t mask = (uint32_t)bits(w, 31, 4), index = (uint32_t)bits(w, 36, 13);
    bool aoffi = bits(w, 35, 1);
    if (c->glsl) c->audit |= AU_TXD;
    if (bindless) { fail(c, "bindless txd"); return; }
    if (bits(w, 50, 1)) { fail(c, "txd lod clamp"); return; }
    if (tt > 3) { fail(c, "txd target %d", tt); return; }
    bool array = tt & 1;
    int n = tt >= 2 ? 2 : 1;
    int type = n == 1 ? (array ? TEXTYPE_1D_ARRAY : TEXTYPE_1D) : (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D);
    int slot = tex_slot(c, index, type, false, array);
    int last = a + n;  // (array layer / offsets)
    for (int i = 0; i < n; i++) c->reg_used[a + i] = 1;
    for (int i = 0; i < 2 * n; i++) c->reg_used[g + i] = 1;
    if (array || aoffi) c->reg_used[last] = 1;
    char co0[40], co1[40], grad[256], lay[128], offv[96];
    sprintf(co0, "as_type<float>(r%d)", a);
    sprintf(co1, "as_type<float>(r%d)", a + 1);
    if (n == 1) sprintf(grad, "as_type<float>(r%d), as_type<float>(r%d)", g, g + 1);
    else if (c->glsl)
        sprintf(grad, "vec2(as_type<float>(r%d), as_type<float>(r%d)), vec2(as_type<float>(r%d), as_type<float>(r%d))",
                g, g + 2, g + 1, g + 3);
    else
        sprintf(grad, "gradient2d(float2(as_type<float>(r%d), as_type<float>(r%d)), float2(as_type<float>(r%d), as_type<float>(r%d)))",
                g, g + 2, g + 1, g + 3);
    if (aoffi) sprintf(offv, "int2(int(r%d << 12) >> 28, int(r%d << 8) >> 28)", last, last);
    if (c->glsl) {
        const char *co[2] = {co0, co1};
        char gcall[4096];
        if (array) sprintf(lay, "min(r%d & 0xFFFFu, uint(tsize%d(0).z) - 1u)", last, slot);
        glsl_sample(c, gcall, slot, co, array ? lay : NULL, NULL, 3, grad, aoffi ? offv : NULL);
        write_tex_result(c, slot, gcall, mask, d, RZ, false, false);
        return;
    }
    if (n == 1) { fail(c, "txd 1d (msl)"); return; }  // (Metal has no gradient lookups on 1D textures)
    char call[1024], off[128] = "";
    if (array) sprintf(lay, ", min(r%d & 0xFFFFu, t%d.get_array_size() - 1u)", last, slot); else lay[0] = 0;
    if (aoffi) sprintf(off, ", %s", offv);
    sprintf(call, "t%d.sample(s%d, float2(%s, %s)%s, %s%s)", slot, slot, co0, co1, lay, grad, off);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// ------------------------------------------------------------------ instruction translation
// (test) LARECOMP_REPLACE_WORDS=<old hex>:<new hex>[,...]: translate instruction word <old> as <new> wherever it occurs,
// e.g. to swap one instruction of a game shader for a MOV and see what that part of the shader does
static uint64_t replace_word(uint64_t w) {
    static uint64_t from[16], to[16];
    static int n = -1;
    if (n < 0) {
        n = 0;
        for (const char *p = getenv("LARECOMP_REPLACE_WORDS"); p && *p && n < 16;) {
            from[n] = strtoull(p, (char **)&p, 16);
            if (*p != ':') break;
            to[n++] = strtoull(p + 1, (char **)&p, 16);
            while (*p == ',') p++;
        }
    }
    for (int i = 0; i < n; i++) if (w == from[i]) return to[i];
    return w;
}

static void emit_insn(Ctx *c, uint64_t w, uint32_t pc) {
    w = replace_word(w);
    char t[2048], u[2048];
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8);
    int pr = (int)bits(w, 16, 3);
    bool prn = bits(w, 19, 1);
    uint16_t op13 = (uint16_t)(w >> 51);  // top 13 bits
    // predicate guard. SSY/PBK/PCNT/PRET take no predicate: those bits are zero in the encoding,
    // which would otherwise read as @P0.
    uint64_t top12 = w & 0xfff0000000000000ull;
    if (top12 == 0xe290000000000000ull || top12 == 0xe2a0000000000000ull || top12 == 0xe2b0000000000000ull ||
        top12 == 0xe270000000000000ull) {
        pr = PT;
        prn = false;
    }
    bool guarded = !(pr == PT && !prn);
    if (pr == PT && prn) return;  // @!pt: never executes
    if (guarded) sp(&c->body, "  if (%s) {\n", P(pr, prn));

#define OPM(val, mask) ((w & (uint64_t)(mask)) == (uint64_t)(val))
    if (OPM(0xe300000000000000ull, 0xfff0000000000000ull)) {  // EXIT
        sp(&c->body, c->branchy ? "    exit_now = true; break;\n" : "    break;\n");
    } else if (OPM(0xe330000000000000ull, 0xfff0000000000000ull)) {  // KIL
        c->info->uses_discard = true;
        if (getenv("LARECOMP_NO_DISCARD")) {
        } else if (!c->glsl) sp(&c->body, "    discard_fragment();\n");
        // GLSL: discard. Maxwell's KIL keeps the thread as a helper for derivatives, which is GLSL's demote (device.c
        // enables shaderDemoteToHelperInvocation); LARECOMP_KIL_DEMOTE=1 (maxwell_discard_terminate false) uses it.
        // Tried for the NVIDIA-only 2x2 blocks on battle-map units: no change there, and untested elsewhere, so not
        // the default.
        else if (c->stage == STAGE_FRAGMENT) sp(&c->body, maxwell_discard_terminate ? "    discard;\n" : "    demote;\n");
        else sp(&c->body, "    /* kil */\n");  // GLSL has discard in fragment shaders only
    } else if (OPM(0xe240000000000000ull, 0xfff0000000000020ull)) {  // BRA
        uint32_t target = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
        c->uses_branches = true;
        sp(&c->body, "    pc = %uu; continue;\n", target);
    } else if (OPM(0xe290000000000000ull, 0xfff0000000000020ull)) {  // SSY
        c->uses_branches = true;
        sp(&c->body, "    ssy[ssy_n++] = %uu;\n", norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xe2a0000000000000ull, 0xfff0000000000020ull)) {  // PBK
        c->uses_branches = true;
        sp(&c->body, "    pbk[pbk_n++] = %uu;\n", norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xe2b0000000000000ull, 0xfff0000000000020ull)) {  // PCNT
        c->uses_branches = true;
        sp(&c->body, "    pcnt[pcnt_n++] = %uu;\n", norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xf0f8000000000000ull, 0xfff8000000000000ull)) {  // SYNC
        sp(&c->body, "    pc = ssy[--ssy_n]; continue;\n");
    } else if (OPM(0xe260000000000000ull, 0xfff0000000000020ull)) {  // CAL: call a subroutine (relative), RET comes back
        c->uses_branches = true; c->uses_cal = true;
        sp(&c->body, "    if (cal_n < 16u) cal[cal_n++] = %uu; pc = %uu; continue;\n", norm_target((int64_t)pc + 8),
           norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xe270000000000000ull, 0xfff0000000000020ull)) {  // PRET: push a return address for a later RET
        c->uses_branches = true; c->uses_cal = true;
        sp(&c->body, "    if (cal_n < 16u) cal[cal_n++] = %uu;\n", norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xe320000000000000ull, 0xfff0000000000000ull)) {  // RET
        c->uses_cal = true;
        sp(&c->body, "    if (cal_n == 0u) { exit_now = true; break; } pc = cal[--cal_n]; continue;\n");
    } else if (OPM(0xe340000000000000ull, 0xfff0000000000000ull)) {  // BRK
        sp(&c->body, "    pc = pbk[--pbk_n]; continue;\n");
    } else if (OPM(0xe350000000000000ull, 0xfff0000000000000ull)) {  // CONT
        sp(&c->body, "    pc = pcnt[pcnt_n - 1]; continue;\n");
    } else if (OPM(0xf0f0000000000000ull, 0xfff8000000000000ull) || OPM(0x50b0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0xef98000000000000ull, 0xfff8000000000000ull)) {
        // DEPBAR / NOP / MEMBAR
    } else if (OPM(0xe00000000000ff00ull, 0xff0000400000ff00ull) || OPM(0xe000004000000000ull, 0xff00004000000000ull)) {
        // IPA: interpolate fragment input
        bool idx = bits(w, 38, 1);
        uint32_t addr = (uint32_t)bits(w, 28, 10);
        int mode = (int)bits(w, 54, 2);  // 0 pass, 1 multiply, 2 constant, 3 sc
        if (idx) {
            if (!c->glsl || c->stage != STAGE_FRAGMENT || mode == 2) fail(c, "ipa idx");
            else ipa_indexed(c, d, R(a), addr, mode, (int)bits(w, 20, 8));
        } else {
            if (addr >= 0x80 && addr < 0x280) {
                int at = (addr - 0x80) >> 4;
                if (mode == 2) c->flat_mask |= 1u << at;
            }
            c->ipa_mode = mode;
            c->ipa_mul = (int)bits(w, 20, 8);
            attr_load(c, d, addr, NULL);
            c->ipa_mode = -1;
        }
        if (bits(w, 51, 1) && d != RZ) sp(&c->body, "    r%d = as_type<uint>(saturate(as_type<float>(r%d)));\n", d, d);
    } else if (OPM(0xefd8000000000000ull, 0xfff8000000000000ull)) {  // LD attribute
        int n = 1 + (int)bits(w, 47, 2);
        uint32_t addr = (uint32_t)bits(w, 20, 10);
        int ia = (int)bits(w, 8, 8);
        if (ia != RZ) { fail(c, "indexed ld a[]"); }
        for (int i = 0; i < n; i++) attr_load(c, d + i, addr + 4 * i, NULL);
    } else if (OPM(0xeff0000000000000ull, 0xfff8000000000000ull)) {  // ST attribute
        int n = 1 + (int)bits(w, 47, 2);
        uint32_t addr = (uint32_t)bits(w, 20, 10);
        for (int i = 0; i < n; i++) attr_store(c, d + i, addr + 4 * i);
    } else if (OPM(0xefa0000000000000ull, 0xfff8000000000000ull)) {  // AL2P
        // attribute number to attribute address: Rd = Ra + imm11, read by an indexed IPA / LD a[] after it. The
        // destination predicate (an out-of-range flag) is never set.
        char t2[96];
        sprintf(t2, "(%s + %uu)", R(a), (uint32_t)bits(w, 20, 11));
        set_reg(c, d, t2);
        int dp = (int)bits(w, 44, 3);
        if (dp != PT) { c->pred_used[dp] = 1; sp(&c->body, "    p%d = false;\n", dp); }
    } else if (OPM(0xef90000000000000ull, 0xfff8000000000000ull)) {  // LD c[idx][reg + imm]
        int idx = (int)bits(w, 36, 5);
        int64_t off = (int64_t)bits(w, 20, 16);  // unsigned (Ryujinx InstLdc.CbufOffset)
        int sz = (int)bits(w, 48, 3);
        int n = sz == 5 ? 2 : 1;
        char rb[16];
        const char *dyn = a == RZ ? NULL : reg(c, a, rb);
        // LDC.64 into a pair that holds its own address register (LDC.64 R12, c[R12 + x]): the second word must still be
        // read at the address the instruction started with - so the address is taken once, before either write.
        // (Three Houses' outline vertex shader skins with exactly this: its x went to 0 for every bone loaded that way,
        // and the outlines grew black spikes.)
        bool overlap = dyn && n > 1 && a >= d && a < d + n;
        if (overlap) {
            sp(&c->body, "    { uint ldc_a_ = %s;\n", dyn);
            dyn = "ldc_a_";
        }
        for (int i = 0; i < n; i++) {
            char cb[256];
            cbuf_ref(c, idx, off + 4 * i, dyn, cb);
            if (dyn) c->info->cbuf_size[idx] = 0x10000;
            set_reg(c, d + i, cb);
        }
        if (overlap) sp(&c->body, "    }\n");
    } else if (OPM(0xd000000000000000ull, 0xf600000000000000ull)) {  // TEXS
        emit_texs(c, w, false);
    } else if (OPM(0xd200000000000000ull, 0xf600000000000000ull)) {  // TLDS
        emit_texs(c, w, true);
    } else if (OPM(0xc038000000000000ull, 0xfc38000000000000ull)) {  // TEX
        emit_tex(c, w, false);
    } else if (OPM(0xde38000000000000ull, 0xfffc000000000000ull)) {  // TXD
        emit_txd(c, w, false);
    } else if (OPM(0xde78000000000000ull, 0xfffc000000000000ull)) {  // TXD.B (bindless)
        emit_txd(c, w, true);
    } else if (OPM(0xdeb8000000000000ull, 0xfff8000000000000ull)) {  // TEX.B (bindless)
        emit_tex(c, w, true);
    } else if (OPM(0xdf48000000000000ull, 0xfff8000000000000ull)) {  // TXQ
        uint32_t index = (uint32_t)bits(w, 36, 13);
        int qt = (int)bits(w, 22, 6);
        uint32_t mask = (uint32_t)bits(w, 31, 4);
        int slot = tex_slot(c, index, -1, false, false);  // the type comes from a sample, if any
        if (qt == 1 && c->glsl) {  // tsize<slot>() is emitted with the slot's final type
            if (c->stage != STAGE_VERTEX) {
                c->uses_rscale = true;
                sp(&c->body, "    { uint lv = %s; uvec4 q = uvec4(uint(floor(float(tsize%d(int(lv)).x) / rscale[%d].x + 0.5f)), "
                   "uint(floor(float(tsize%d(int(lv)).y) / rscale[%d].y + 0.5f)), 1u, uint(textureQueryLevels(t%d)));\n",
                   R(a), slot, slot + 1, slot, slot + 1, slot);
            } else {
                sp(&c->body, "    { uint lv = %s; uvec4 q = uvec4(uint(tsize%d(int(lv)).x), uint(tsize%d(int(lv)).y), 1u, uint(textureQueryLevels(t%d)));\n",
                   R(a), slot, slot, slot);
            }
            int n = 0;
            for (int i = 0; i < 4; i++)
                if (mask & (1u << i)) { c->reg_used[d + n] = 1; sp(&c->body, "      r%d = q[%d];\n", d + n, i); n++; }
            sp(&c->body, "    }\n");
        } else if (qt == 1) {  // dimension
            if (c->stage != STAGE_VERTEX) {  // report the guest size of scaled allocations
                c->uses_rscale = true;
                sp(&c->body, "    { uint lv = %s; uint4 q = uint4(uint(round(float(t%d.get_width(lv)) / rscale[%d].x)), "
                   "uint(round(float(t%d.get_height(lv)) / rscale[%d].y)), 1, t%d.get_num_mip_levels());\n",
                   R(a), slot, slot + 1, slot, slot + 1, slot);
            } else {
                sp(&c->body, "    { uint lv = %s; uint4 q = uint4(t%d.get_width(lv), t%d.get_height(lv), 1, t%d.get_num_mip_levels());\n",
                   R(a), slot, slot, slot);
            }
            int n = 0;
            for (int i = 0; i < 4; i++)
                if (mask & (1u << i)) { c->reg_used[d + n] = 1; sp(&c->body, "      r%d = q[%d];\n", d + n, i); n++; }
            sp(&c->body, "    }\n");
        } else {
            fail(c, "txq type %d", qt);
        }
    } else if (OPM(0x5080000000000000ull, 0xfff8000000000000ull)) {  // MUFU
        int fn = (int)bits(w, 20, 4);
        const char *x = NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1));
        switch (fn) {
        case 0: sprintf(t, "cos(%s)", x); break;
        case 1: sprintf(t, "sin(%s)", x); break;
        case 2: sprintf(t, "exp2(%s)", x); break;
        case 3: sprintf(t, "log2(%s)", x); break;
        case 4: sprintf(t, "(1.0f / %s)", x); break;
        case 5: sprintf(t, "rsqrt(%s)", x); break;
        case 8: sprintf(t, "sqrt(%s)", x); break;
        default: fail(c, "mufu %d", fn); return;
        }
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x5c90000000000000ull, 0xfff8000000000000ull) || OPM(0x4c90000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3890000000000000ull, 0xfef8000000000000ull)) {  // RRO: range reduction (no-op for us)
        const char *x = NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1));
        set_reg(c, d, FRES(x, false));
    } else if (OPM(0x5c58000000000000ull, 0xfff8000000000000ull) || OPM(0x4c58000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3858000000000000ull, 0xfef8000000000000ull)) {  // FADD
        sprintf(t, "(%s + %s)", NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1)), NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1)));
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x0800000000000000ull, 0xfc00000000000000ull)) {  // FADD32I
        sprintf(u, "as_type<float>(0x%08xu)", (uint32_t)bits(w, 20, 32));
        sprintf(t, "(%s + %s)", NA(F(R(a)), bits(w, 56, 1), bits(w, 54, 1)), NA(u, bits(w, 53, 1), bits(w, 57, 1)));
        set_reg(c, d, FRES(t, false));
    } else if (OPM(0x5c68000000000000ull, 0xfff8000000000000ull) || OPM(0x4c68000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3868000000000000ull, 0xfef8000000000000ull)) {  // FMUL
        static const char *const scale[] = {"", " * 0.5f", " * 0.25f", " * 0.125f", " * 8.0f", " * 4.0f", " * 2.0f", ""};
        sprintf(t, "(%s * %s%s)", F(R(a)), NA(F(B(true)), bits(w, 48, 1), false), scale[bits(w, 41, 3)]);
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x1e00000000000000ull, 0xff00000000000000ull)) {  // FMUL32I
        sprintf(t, "(%s * as_type<float>(0x%08xu))", F(R(a)), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, FRES(t, bits(w, 55, 1)));
    } else if (OPM(0x5980000000000000ull, 0xff80000000000000ull) || OPM(0x4980000000000000ull, 0xff80000000000000ull) ||
               OPM(0x5180000000000000ull, 0xff80000000000000ull) || OPM(0x3280000000000000ull, 0xfe80000000000000ull)) {  // FFMA
        const char *bv;
        char cbuf_c[256], bbuf[256];
        const char *cv = operand_c_for_ffma(c, w, cbuf_c, &bv, bbuf);
        sprintf(t, "fma(%s, %s, %s)", F(R(a)), NA(F(bv), bits(w, 48, 1), false), NA(F(cv), bits(w, 49, 1), false));
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x0c00000000000000ull, 0xfc00000000000000ull)) {  // FFMA32I
        sprintf(u, "as_type<float>(0x%08xu)", (uint32_t)bits(w, 20, 32));
        sprintf(t, "fma(%s, %s, %s)", NA(F(R(a)), bits(w, 56, 1), false), u, NA(F(R(d)), bits(w, 57, 1), false));
        set_reg(c, d, FRES(t, bits(w, 55, 1)));
    } else if (OPM(0x5c60000000000000ull, 0xfff8000000000000ull) || OPM(0x4c60000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3860000000000000ull, 0xfef8000000000000ull)) {  // FMNMX
        const char *x = NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1)), *y = NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1));
        sprintf(t, "(%s ? fmin(%s, %s) : fmax(%s, %s))", P((int)bits(w, 39, 3), bits(w, 42, 1)), x, y, x, y);
        set_reg(c, d, FRES(t, false));
    } else if (OPM(0x5bb0000000000000ull, 0xfff0000000000000ull) || OPM(0x4bb0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36b0000000000000ull, 0xfef0000000000000ull)) {  // FSETP
        const char *x = NA(F(R(a)), bits(w, 43, 1), bits(w, 7, 1)), *y = NA(F(B(true)), bits(w, 6, 1), bits(w, 44, 1));
        char cmp[512];
        fcmp_expr(cmp, (int)bits(w, 48, 4), x, y);
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pc_ = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n      p%d = cmp %s pp;\n", cmp, pc_, p, bool_op(bo)); }
        else sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cmp, pc_);
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5800000000000000ull, 0xff00000000000000ull) || OPM(0x4800000000000000ull, 0xfe00000000000000ull) ||
               OPM(0x3000000000000000ull, 0xfe00000000000000ull)) {  // FSET
        const char *x = NA(F(R(a)), bits(w, 43, 1), bits(w, 54, 1)), *y = NA(F(B(true)), bits(w, 53, 1), bits(w, 44, 1));
        char cmp[512];
        fcmp_expr(cmp, (int)bits(w, 48, 4), x, y);
        sprintf(t, "((%s) %s %s)", cmp, bool_op((int)bits(w, 45, 2)), P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 52, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        set_reg(c, d, u);
    } else if (OPM(0x5ba0000000000000ull, 0xfff0000000000000ull) || OPM(0x4ba0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36a0000000000000ull, 0xfef0000000000000ull) || OPM(0x53a0000000000000ull, 0xfff0000000000000ull)) {  // FCMP
        char cmp[512], cb[256], bb[256];
        const char *bv, *cv;
        if (OPM(0x53a0000000000000ull, 0xfff0000000000000ull)) {
            bv = R((int)bits(w, 39, 8));
            cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
        } else {
            bv = operand_b(c, w, true, bb);
            cv = R((int)bits(w, 39, 8));
        }
        fcmp_expr(cmp, (int)bits(w, 48, 4), F(cv), "0.0f");
        sprintf(t, "(%s ? %s : %s)", cmp, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c98000000000000ull, 0xfff8000000000000ull) || OPM(0x4c98000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3898000000000000ull, 0xfef8000000000000ull)) {  // MOV
        set_reg(c, d, B(false));
    } else if (OPM(0x0100000000000000ull, 0xfff0000000000000ull)) {  // MOV32I
        sprintf(t, "0x%08xu", (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5ca0000000000000ull, 0xfff8000000000000ull) || OPM(0x4ca0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38a0000000000000ull, 0xfef8000000000000ull)) {  // SEL
        sprintf(t, "(%s ? %s : %s)", P((int)bits(w, 39, 3), bits(w, 42, 1)), R(a), B(false));
        set_reg(c, d, t);
    } else if (OPM(0x5cb0000000000000ull, 0xfff8000000000000ull) || OPM(0x4cb0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38b0000000000000ull, 0xfef8000000000000ull)) {  // F2I (src fmt bits 10-11: 1 F16; dst size bits 8-9)
        char srcv[512];
        if (bits(w, 10, 2) == 1 && c->glsl) sprintf(srcv, "h2f((%s >> %du) & 0xFFFFu)", B(false), 16 * (int)bits(w, 41, 1));
        else if (bits(w, 10, 2) == 1) sprintf(srcv, "float(as_type<half2>(%s)[%d])", B(false), (int)bits(w, 41, 1));
        else strcpy(srcv, F(B(true)));
        const char *x = NA(srcv, bits(w, 45, 1), bits(w, 49, 1));
        int rnd = (int)bits(w, 39, 2);
        bool sgn = bits(w, 12, 1), i16 = bits(w, 8, 2) == 1;
        static const char *const rf[] = {"rint", "floor", "ceil", "trunc"};
        if (i16)
            sprintf(t, sgn ? "uint(int(clamp(%s(%s), -32768.0f, 32767.0f)))" : "uint(clamp(%s(%s), 0.0f, 65535.0f))", rf[rnd], x);
        else
            sprintf(t, sgn ? "uint(int(clamp(%s(%s), -2147483648.0f, 2147483520.0f)))" : "uint(clamp(%s(%s), 0.0f, 4294967040.0f))", rf[rnd], x);
        set_reg(c, d, t);
    } else if (OPM(0x5cb8000000000000ull, 0xfff8000000000000ull) || OPM(0x4cb8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38b8000000000000ull, 0xfef8000000000000ull)) {  // I2F
        bool sgn = bits(w, 13, 1);
        int sz = (int)bits(w, 10, 2), sel = (int)bits(w, 41, 2);
        char src[256];
        const char *bv = B(false);
        if (sz == 0) sprintf(src, sgn ? "int(char((%s >> %d) & 0xFF))" : "((%s >> %d) & 0xFFu)", bv, sel * 8);
        else if (sz == 1) sprintf(src, sgn ? "int(short((%s >> %d) & 0xFFFF))" : "((%s >> %d) & 0xFFFFu)", bv, sel * 8);
        else sprintf(src, sgn ? "int(%s)" : "%s", bv);
        sprintf(u, "float(%s)", src);
        if (bits(w, 8, 2) == 1) {  // F16 result in the low half
            char h[700];
            snprintf(h, sizeof h, c->glsl ? "(packHalf2x16(vec2(%s, 0.0f)))" : "(uint(as_type<ushort>(half(%s))))",
                     NA(u, bits(w, 45, 1), bits(w, 49, 1)));
            set_reg(c, d, h);
        } else {
            set_reg(c, d, FRES(NA(u, bits(w, 45, 1), bits(w, 49, 1)), false));
        }
    } else if (OPM(0x5ca8000000000000ull, 0xfff8000000000000ull) || OPM(0x4ca8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38a8000000000000ull, 0xfef8000000000000ull)) {  // F2F (formats: 1 F16, 2 F32; bit 41 = high half)
        int dfmt = (int)bits(w, 8, 2), sfmt = (int)bits(w, 10, 2);
        char srcv[512];
        if (sfmt == 1 && c->glsl) sprintf(srcv, "h2f((%s >> %du) & 0xFFFFu)", B(false), 16 * (int)bits(w, 41, 1));
        else if (sfmt == 1) sprintf(srcv, "float(as_type<half2>(%s)[%d])", B(false), (int)bits(w, 41, 1));
        else strcpy(srcv, F(B(true)));
        const char *x = NA(srcv, bits(w, 45, 1), bits(w, 49, 1));
        int mode = (int)((bits(w, 39, 2)) | (bits(w, 42, 1) << 2));
        switch (mode) {
        case 4: sprintf(t, "rint(%s)", x); break;
        case 5: sprintf(t, "floor(%s)", x); break;
        case 6: sprintf(t, "ceil(%s)", x); break;
        case 7: sprintf(t, "trunc(%s)", x); break;
        default: sprintf(t, "%s", x);
        }
        if (dfmt == 1) {  // F16 result in the low half, high half zero
            char h[1100];
            snprintf(h, sizeof h, c->glsl ? "(packHalf2x16(vec2(%s, 0.0f)))" : "(uint(as_type<ushort>(half(%s))))",
                     bits(w, 50, 1) ? (sprintf(u, "saturate(%s)", t), u) : t);
            set_reg(c, d, h);
        } else {
            set_reg(c, d, FRES(t, bits(w, 50, 1)));
        }
    } else if (OPM(0x5c10000000000000ull, 0xfff8000000000000ull) || OPM(0x4c10000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3810000000000000ull, 0xfef8000000000000ull)) {  // IADD
        if (bits(w, 43, 1) || bits(w, 47, 1)) c->uses_cc = true;
        sprintf(t, "(%s%s + %s%s%s)", bits(w, 49, 1) ? "-" : "", R(a), bits(w, 48, 1) ? "-" : "", B(false),
                bits(w, 43, 1) ? " + cc" : "");
        if (bits(w, 47, 1)) {
            sp(&c->body, "    { uint s = %s%s; uint t2 = %s%s; uint res = s + t2%s; cc = (res < s) ? 1u : 0u;\n", bits(w, 49, 1) ? "-" : "",
               R(a), bits(w, 48, 1) ? "-" : "", B(false), bits(w, 43, 1) ? " + cc" : "");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "    }\n");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x1c00000000000000ull, 0xfe00000000000000ull)) {  // IADD32I (CC bit 52, X bit 53)
        bool wcc = bits(w, 52, 1), x = bits(w, 53, 1);
        if (wcc || x) c->uses_cc = true;
        sp(&c->body, "    { ulong sum = ulong(%s%s) + ulong(0x%08xu)%s;%s\n", bits(w, 56, 1) ? "-" : "", R(a), (uint32_t)bits(w, 20, 32),
           x ? " + ulong(cc)" : "", wcc ? " cc = uint(sum >> 32) & 1u;" : "");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5cc0000000000000ull, 0xfff0000000000000ull) || OPM(0x4cc0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x38c0000000000000ull, 0xfef0000000000000ull)) {  // IADD3
        bool wcc3 = bits(w, 47, 1), x3 = bits(w, 48, 1);
        if (wcc3 || x3) {  // carry in/out (64-bit address math)
            c->uses_cc = true;
            sp(&c->body, "    { ulong sum = ulong(%s%s) + ulong(%s%s) + ulong(%s%s)%s;\n", bits(w, 51, 1) ? "-" : "", R(a),
               bits(w, 50, 1) ? "-" : "", B(false), bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)), x3 ? " + ulong(cc)" : "");
            if (wcc3) sp(&c->body, "      cc = uint(sum >> 32) & 1u;\n");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
            sp(&c->body, "    }\n");
        } else {
            sprintf(t, "(%s%s + %s%s + %s%s)", bits(w, 51, 1) ? "-" : "", R(a), bits(w, 50, 1) ? "-" : "", B(false),
                    bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)));
            set_reg(c, d, t);
        }
    } else if (OPM(0x5c18000000000000ull, 0xfff8000000000000ull) || OPM(0x4c18000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3818000000000000ull, 0xfef8000000000000ull)) {  // ISCADD
        sprintf(t, "((%s%s << %du) + %s%s)", bits(w, 49, 1) ? "-" : "", R(a), (int)bits(w, 39, 5), bits(w, 48, 1) ? "-" : "",
                B(false));
        if (bits(w, 47, 1)) {  // .CC: carry out for a following IADD.X (64-bit address math)
            c->uses_cc = true;
            sp(&c->body, "    { uint s = %s%s << %du; uint t2 = %s%s; uint res = s + t2; cc = (res < s) ? 1u : 0u;\n",
               bits(w, 49, 1) ? "-" : "", R(a), (int)bits(w, 39, 5), bits(w, 48, 1) ? "-" : "", B(false));
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "    }\n");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x1400000000000000ull, 0xfc00000000000000ull)) {  // ISCADD32I
        sprintf(t, "((%s << %du) + 0x%08xu)", R(a), (int)bits(w, 53, 5), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5b60000000000000ull, 0xfff0000000000000ull) || OPM(0x4b60000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3660000000000000ull, 0xfef0000000000000ull)) {  // ISETP
        char cmp[512];
        icmp_expr(cmp, (int)bits(w, 49, 3), R(a), B(false), bits(w, 48, 1));
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pp = P((int)bits(w, 39, 3), bits(w, 42, 1));
        sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cmp, pp);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = cmp %s pp;\n", p, bool_op(bo)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5b50000000000000ull, 0xfff0000000000000ull) || OPM(0x4b50000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3650000000000000ull, 0xfef0000000000000ull)) {  // ISET
        char cmp[512];
        icmp_expr(cmp, (int)bits(w, 49, 3), R(a), B(false), bits(w, 48, 1));
        sprintf(t, "((%s) %s %s)", cmp, bool_op((int)bits(w, 45, 2)), P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 44, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        set_reg(c, d, u);
    } else if (OPM(0x5c20000000000000ull, 0xfff8000000000000ull) || OPM(0x4c20000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3820000000000000ull, 0xfef8000000000000ull)) {  // IMNMX
        bool sgn = bits(w, 48, 1);
        const char *x = R(a), *y = B(false), *p = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (sgn) sprintf(t, "uint(%s ? min(int(%s), int(%s)) : max(int(%s), int(%s)))", p, x, y, x, y);
        else sprintf(t, "(%s ? min(%s, %s) : max(%s, %s))", p, x, y, x, y);
        set_reg(c, d, t);
    } else if (OPM(0x5c48000000000000ull, 0xfff8000000000000ull) || OPM(0x4c48000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3848000000000000ull, 0xfef8000000000000ull)) {  // SHL
        const char *bv = B(false);
        if (bits(w, 39, 1)) sprintf(t, "(%s << (%s & 31u))", R(a), bv);
        else sprintf(t, "((%s) >= 32u ? 0u : (%s << (%s)))", bv, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c28000000000000ull, 0xfff8000000000000ull) || OPM(0x4c28000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3828000000000000ull, 0xfef8000000000000ull)) {  // SHR
        const char *bv = B(false);
        bool sgn = bits(w, 48, 1);
        if (sgn) sprintf(t, "uint(int(%s) >> min(%s, 31u))", R(a), bv);
        else sprintf(t, "((%s) >= 32u ? 0u : (%s >> (%s)))", bv, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c40000000000000ull, 0xfff8000000000000ull) || OPM(0x4c40000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3840000000000000ull, 0xfef8000000000000ull)) {  // LOP
        char x[64], y[256];
        sprintf(x, bits(w, 39, 1) ? "(~%s)" : "%s", R(a));
        sprintf(y, bits(w, 40, 1) ? "(~%s)" : "%s", B(false));
        static const char *const ops[] = {"&", "|", "^", ""};
        int op = (int)bits(w, 41, 2);
        if (op == 3) sprintf(t, "%s", y);
        else sprintf(t, "(%s %s %s)", x, ops[op], y);
        int pd = (int)bits(w, 48, 3);
        if (pd != PT) {
            c->pred_used[pd] = 1;
            int pop = (int)bits(w, 44, 2);
            sp(&c->body, "    { uint res = %s;\n", t);
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "      p%d = %s; }\n", pd, pop == 2 ? "(res == 0u)" : pop == 3 ? "(res != 0u)" : pop == 1 ? "true" : "false");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x0400000000000000ull, 0xfc00000000000000ull)) {  // LOP32I
        char x[64], y[64];
        sprintf(x, bits(w, 55, 1) ? "(~%s)" : "%s", R(a));
        sprintf(y, bits(w, 56, 1) ? "(~0x%08xu)" : "0x%08xu", (uint32_t)bits(w, 20, 32));
        static const char *const ops[] = {"&", "|", "^", ""};
        int op = (int)bits(w, 53, 2);
        if (op == 3) sprintf(t, "%s", y);
        else sprintf(t, "(%s %s %s)", x, ops[op], y);
        set_reg(c, d, t);
    } else if (OPM(0x5be0000000000000ull, 0xfff8000000000000ull) || OPM(0x3c00000000000000ull, 0xfc00000000000000ull) ||
               OPM(0x0200000000000000ull, 0xfe00000000000000ull)) {  // LOP3
        uint32_t lut;
        const char *bv, *cv;
        char bb[256];
        if ((w >> 56) == 0x5b) { lut = (uint32_t)bits(w, 28, 8); bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8)); }
        else if ((w >> 58) == 0xf) { lut = (uint32_t)bits(w, 48, 8); sprintf(bb, "0x%08xu", (uint32_t)((uint32_t)bits(w, 20, 19) | ((uint32_t)bits(w, 56, 1) << 19) | (bits(w, 56, 1) ? 0xFFF00000u : 0))); bv = bb; cv = R((int)bits(w, 39, 8)); }
        else { lut = (uint32_t)bits(w, 48, 8); bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, bb); cv = R((int)bits(w, 39, 8)); }
        char e[1024] = "0u";
        // sum of minterms
        int first = 1;
        for (int i = 0; i < 8; i++) {
            if (!(lut & (1u << i))) continue;
            char term[256];
            sprintf(term, "(%s%s & %s%s & %s%s)", (i & 4) ? "" : "~", R(a), (i & 2) ? "" : "~", bv, (i & 1) ? "" : "~", cv);
            if (first) { strcpy(e, term); first = 0; }
            else { strcat(e, " | "); strcat(e, term); }
        }
        sprintf(t, "(%s)", e);
        set_reg(c, d, t);
    } else if (OPM(0x5c00000000000000ull, 0xfff8000000000000ull) || OPM(0x4c00000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3800000000000000ull, 0xfef8000000000000ull)) {  // BFE
        const char *bv = B(false);
        bool sgn = bits(w, 48, 1);
        if (bits(w, 40, 1)) fail(c, "bfe brev");
        sprintf(t, sgn ? "bfe_s(%s, %s)" : "bfe_u(%s, %s)", R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5bf0000000000000ull, 0xfff8000000000000ull) || OPM(0x4bf0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x36f0000000000000ull, 0xfef8000000000000ull) || OPM(0x53f0000000000000ull, 0xfff8000000000000ull)) {  // BFI
        const char *bv, *cv;
        char cb[256];
        if (OPM(0x53f0000000000000ull, 0xfff8000000000000ull)) {
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            sprintf(t, "bfi(%s, %s, %s)", R(a), cv, bv);  // insert a into base (cbuf) with b = position/length
            // bfi with cbuf form: B = REG_39 as position/length, C = cbuf as base
            sprintf(t, "bfi(%s, %s, %s)", R(a), bv, cv);
        } else {
            bv = B(false); cv = R((int)bits(w, 39, 8));
            sprintf(t, "bfi(%s, %s, %s)", R(a), bv, cv);
        }
        set_reg(c, d, t);
    } else if (OPM(0x5b00000000000000ull, 0xffc0000000000000ull) || OPM(0x4e00000000000000ull, 0xfe00000000000000ull) ||
               OPM(0x3600000000000000ull, 0xfec0000000000000ull) || OPM(0x5100000000000000ull, 0xff80000000000000ull)) {  // XMAD
        // per Ryujinx's InstXmad* decoders and EmitXmad
        const char *bv, *cv;
        char cb[256], bb[256];
        bool hb, psl, mrg, ext, ha = bits(w, 53, 1);
        int cmode;
        uint64_t top = w >> 56;
        if (top == 0x5b) {  // reg, reg
            bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8));
            hb = bits(w, 35, 1); psl = bits(w, 36, 1); mrg = bits(w, 37, 1); ext = bits(w, 38, 1); cmode = (int)bits(w, 50, 3);
        } else if ((top & 0xfe) == 0x4e) {  // cbuf B
            bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); cv = R((int)bits(w, 39, 8));
            hb = bits(w, 52, 1); psl = bits(w, 55, 1); mrg = bits(w, 56, 1); ext = bits(w, 54, 1); cmode = (int)bits(w, 50, 2);
        } else if ((top & 0xfe) == 0x36) {  // imm16 B
            sprintf(bb, "0x%xu", (uint32_t)bits(w, 20, 16)); bv = bb; cv = R((int)bits(w, 39, 8));
            hb = false; psl = bits(w, 36, 1); mrg = bits(w, 37, 1); ext = bits(w, 38, 1); cmode = (int)bits(w, 50, 3);
        } else {  // 0x51: B = reg39, C = cbuf
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            hb = bits(w, 52, 1); psl = false; mrg = false; ext = bits(w, 54, 1); cmode = (int)bits(w, 50, 2);
        }
        bool sa = bits(w, 48, 1), sb = bits(w, 49, 1), wcc = bits(w, 47, 1);
        if (ext || wcc) c->uses_cc = true;
        sp(&c->body, "    { uint xa = (%s >> %d) & 0xFFFFu; uint xb = (%s >> %d) & 0xFFFFu; uint xbu = %s;\n", R(a), ha ? 16 : 0, bv, hb ? 16 : 0, bv);
        if (sa) sp(&c->body, "      xa = uint(int(short(xa)));\n");
        if (sb) sp(&c->body, "      xb = uint(int(short(xb)));\n");
        sp(&c->body, "      uint prod = xa * xb;%s\n", psl ? " prod <<= 16;" : "");
        switch (cmode) {
        case 1: sp(&c->body, "      uint cc_ = %s & 0xFFFFu;\n", cv); break;                                  // clo
        case 2: sp(&c->body, "      uint cc_ = %s >> 16;\n", cv); break;                                      // chi
        case 3: sp(&c->body, "      uint cc_ = %s - (((xa >> 31) << 16) + ((xb >> 31) << 16));\n", cv); break;  // csfu
        case 4: sp(&c->body, "      uint cc_ = %s + (xbu << 16);\n", cv); break;                              // cbcc
        default: sp(&c->body, "      uint cc_ = %s;\n", cv);                                                  // cfull
        }
        if (ext) sp(&c->body, "      uint res = prod + (cc & 1u);\n");
        else sp(&c->body, "      uint res = prod + cc_;\n");
        if (wcc) sp(&c->body, "      cc = (res < prod) ? 1u : 0u;\n");
        if (mrg) sp(&c->body, "      res = (res & 0xFFFFu) | (xbu << 16);\n");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5090000000000000ull, 0xfff8000000000000ull)) {  // PSETP
        const char *pa = P((int)bits(w, 12, 3), bits(w, 15, 1)), *pb = P((int)bits(w, 29, 3), bits(w, 32, 1));
        const char *pcc = P((int)bits(w, 39, 3), bits(w, 42, 1));
        int bo1 = (int)bits(w, 24, 2), bo2 = (int)bits(w, 45, 2);
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3);
        sp(&c->body, "    { bool v = (%s %s %s); bool pp = %s;\n", pa, bool_op(bo1), pb, pcc);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = v %s pp;\n", p, bool_op(bo2)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !v %s pp;\n", q, bool_op(bo2)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5088000000000000ull, 0xfff8000000000000ull)) {  // PSET
        const char *pa = P((int)bits(w, 12, 3), bits(w, 15, 1)), *pb = P((int)bits(w, 29, 3), bits(w, 32, 1));
        sprintf(t, "(((%s %s %s)) %s %s)", pa, bool_op((int)bits(w, 24, 2)), pb, bool_op((int)bits(w, 45, 2)),
                P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 44, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        set_reg(c, d, u);
    } else if (OPM(0xf0c8000000000000ull, 0xfff8000000000000ull)) {  // S2R
        int sr = (int)bits(w, 20, 8);
        bool w64 = c->glsl && c->stage == STAGE_COMPUTE && maxwell_glsl_warp64;  // (maxwell_glsl_warp64)
        switch (sr) {
        case 0x12:
            // y_direction: -1 for lower-left-origin draws (flip_y), +1 for upper-left ones - FE3H's (NVN window origin
            // mode 1). It was always -1: FE3H's ground decal pass (the battle maps' dirt paths) multiplies its quad-row
            // derivatives (FSWZADD) by it, so the ground seemed to face down and every decal was skipped. 0.1.6 swapped
            // the quad rows instead (the same result for that shader); this is what the hardware does.
            if (c->glsl) c->audit |= AU_YDIR;
            set_reg(c, d, maxwell_ydir_fix && !(c->key && c->key->flip_y) ? "0x3f800000u" : "0xbf800000u");
            break;
        case 0x21: set_reg(c, d, "tid.x"); break;
        case 0x22: set_reg(c, d, "tid.y"); break;
        case 0x23: set_reg(c, d, "tid.z"); break;
        case 0x25: set_reg(c, d, "ctaid.x"); break;
        case 0x26: set_reg(c, d, "ctaid.y"); break;
        case 0x27: set_reg(c, d, "ctaid.z"); break;
        case 0x00: set_reg(c, d, !c->glsl ? "0u" : w64 ? "(gl_SubgroupInvocationID & 31u)" : "gl_SubgroupInvocationID"); break;  // LANEID
        // lane masks (EQ LT LE GT GE): the warp's 32 lanes (compute runs 32-lane subgroups where the GPU allows; else
        // each half of a 64-lane one is a warp)
        case 0x38: if (c->glsl) { set_reg(c, d, w64 ? "W32M(gl_SubgroupEqMask)" : "gl_SubgroupEqMask.x"); break; } goto unknown_sr;
        case 0x39: if (c->glsl) { set_reg(c, d, w64 ? "W32M(gl_SubgroupLtMask)" : "gl_SubgroupLtMask.x"); break; } goto unknown_sr;
        case 0x3a: if (c->glsl) { set_reg(c, d, w64 ? "W32M(gl_SubgroupLeMask)" : "gl_SubgroupLeMask.x"); break; } goto unknown_sr;
        case 0x3b: if (c->glsl) { set_reg(c, d, w64 ? "W32M(gl_SubgroupGtMask)" : "gl_SubgroupGtMask.x"); break; } goto unknown_sr;
        case 0x3c: if (c->glsl) { set_reg(c, d, w64 ? "W32M(gl_SubgroupGeMask)" : "gl_SubgroupGeMask.x"); break; } goto unknown_sr;
        default:
        unknown_sr:
            sprintf(t, "0u /* sr %#x */", sr); set_reg(c, d, t);
        }
    } else if (OPM(0x5c30000000000000ull, 0xfff8000000000000ull) || OPM(0x4c30000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3830000000000000ull, 0xfef8000000000000ull)) {  // FLO
        const char *bv = B(false);
        sprintf(t, bits(w, 48, 1) ? "(int(%s) < 0 ? (31u - clz(~%s)) : (31u - clz(%s)))" : "(31u - clz(%s))", bv, bv, bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c08000000000000ull, 0xfff8000000000000ull) || OPM(0x4c08000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3808000000000000ull, 0xfef8000000000000ull)) {  // POPC
        sprintf(t, bits(w, 40, 1) ? "popcount(~%s)" : "popcount(%s)", B(false));
        set_reg(c, d, t);
    } else if (OPM(0x5c38000000000000ull, 0xfff8000000000000ull) || OPM(0x4c38000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3838000000000000ull, 0xfef8000000000000ull)) {  // IMUL
        if (bits(w, 39, 1)) sprintf(t, bits(w, 40, 1) ? "uint(mulhi(int(%s), int(%s)))" : "mulhi(%s, %s)", R(a), B(false));
        else sprintf(t, "(%s * %s)", R(a), B(false));
        set_reg(c, d, t);
    } else if (OPM(0x1f00000000000000ull, 0xff00000000000000ull)) {  // IMUL32I
        sprintf(t, "(%s * 0x%08xu)", R(a), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5ce0000000000000ull, 0xfff8000000000000ull) || OPM(0x4ce0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38e0000000000000ull, 0xfef8000000000000ull)) {  // I2I
        int dt = (int)((bits(w, 8, 2)) | (bits(w, 12, 1) << 2)), st = (int)((bits(w, 10, 2)) | (bits(w, 13, 1) << 2));
        int sel = (int)bits(w, 41, 2);
        char src[256];
        const char *bv = B(false);
        int ssz = st & 3;
        bool ssg = st & 4;
        if (ssz == 0) sprintf(src, ssg ? "int(char((%s >> %d) & 0xFFu))" : "int((%s >> %d) & 0xFFu)", bv, sel * 8);
        else if (ssz == 1) sprintf(src, ssg ? "int(short((%s >> %d) & 0xFFFFu))" : "int((%s >> %d) & 0xFFFFu)", bv, sel * 8);
        else sprintf(src, "int(%s)", bv);
        if (bits(w, 49, 1)) { sprintf(u, "abs(%s)", src); strcpy(src, u); }
        if (bits(w, 45, 1)) { sprintf(u, "(-%s)", src); strcpy(src, u); }
        int dsz = dt & 3;
        bool dsg = dt & 4, sat = bits(w, 50, 1);
        if (sat && !ssg) {  // .SAT from an unsigned source: compare unsigned (a U32 value above 0x7FFFFFFF isn't negative)
            static const char *const hi[2][3] = {{"0xFFu", "0xFFFFu", ""}, {"0x7Fu", "0x7FFFu", "0x7FFFFFFFu"}};
            if (dsz < 2 || dsg) sprintf(t, "min(uint(%s), %s)", src, hi[dsg][dsz < 2 ? dsz : 2]);
            else sprintf(t, "uint(%s)", src);
        } else if (dsz == 0) sprintf(t, sat ? (dsg ? "uint(clamp(%s, -128, 127))" : "uint(clamp(%s, 0, 255))") : "(uint(%s) & 0xFFu)", src);
        else if (dsz == 1) sprintf(t, sat ? (dsg ? "uint(clamp(%s, -32768, 32767))" : "uint(clamp(%s, 0, 65535))") : "(uint(%s) & 0xFFFFu)", src);
        else if (sat && !dsg) sprintf(t, "uint(max(%s, 0))", src);  // S32 -> U32 .SAT: negatives become 0
        else sprintf(t, "uint(%s)", src);
        set_reg(c, d, t);
        if (bits(w, 47, 1)) {  // .CC: zero/sign flags of the result
            c->uses_cc = true;
            sp(&c->body, "    { uint ccv = %s; ccz = ccv == 0u; ccs = int(ccv) < 0; }\n", t);
        }
    } else if (OPM(0x5bc0000000000000ull, 0xfff0000000000000ull) || OPM(0x4bc0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36c0000000000000ull, 0xfef0000000000000ull) || OPM(0x53c0000000000000ull, 0xfff0000000000000ull)) {  // PRMT
        const char *bv, *cv;
        char cb[256];
        if (OPM(0x53c0000000000000ull, 0xfff0000000000000ull)) { bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); }
        else { bv = B(false); cv = R((int)bits(w, 39, 8)); }
        if (bits(w, 48, 4)) fail(c, "prmt mode");
        sprintf(t, "prmt(%s, %s, %s)", R(a), cv, bv);
        set_reg(c, d, t);
    } else if (OPM(0x5cf8000000000000ull, 0xfff8000000000000ull) || OPM(0x38f8000000000000ull, 0xfef8000000000000ull) ||
               OPM(0x5bf8000000000000ull, 0xfff8000000000000ull) || OPM(0x36f8000000000000ull, 0xfef8000000000000ull)) {  // SHF
        // funnel shift of hi:lo (C:A). .W (bit 50) wraps the shift amount, otherwise it's clamped to the width;
        // bits 37-38: 2 .U64 / 3 .S64 shift the full 64 bits (width 64), else 32. The immediate is 6 bits (20-25:
        // bits 37-38 of the 19-bit B immediate are the width field).
        bool right = (w >> 56) == 0x5c || (w >> 57) == (0x38 >> 1);
        // (.CC / .X / .HI are ignored, as before this port: upstream fails the whole shader on them, and an FE3H shader
        //  failing to translate costs more than an approximate shift)
        char shb[16];
        const char *sh = ((w >> 60) == 3) ? (sprintf(shb, "%uu", (unsigned)bits(w, 20, 6)), shb) : R((int)bits(w, 20, 8));
        const char *hi = R((int)bits(w, 39, 8));
        int width = bits(w, 38, 1) ? 64 : 32;
        bool s64 = bits(w, 37, 2) == 3, wrap = bits(w, 50, 1);
        sp(&c->body, wrap ? "    { uint s = %s & %du; ulong v = (ulong(%s) << 32) | ulong(%s);\n"
                          : "    { uint s = min(%s, %du); ulong v = (ulong(%s) << 32) | ulong(%s);\n",
           sh, wrap ? width - 1 : width, hi, R(a));
        if (right && width == 64)
            sprintf(t, "s >= 64u ? %s : uint(%s >> s)", s64 ? "uint(int(v >> 32) >> 31)" : "0u", s64 ? "long(v)" : "v");
        else if (right) sprintf(t, "uint(v >> s)");
        else if (width == 64) sprintf(t, "s >= 64u ? 0u : uint((v << s) >> 32)");
        else sprintf(t, "uint((v << s) >> 32)");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = %s;\n", d, t); }
        sp(&c->body, "    }\n");
    } else if (OPM(0xeed0000000000000ull, 0xfff8000000000000ull) || OPM(0xeed8000000000000ull, 0xfff8000000000000ull)) {  // LDG / STG
        bool store = bits(w, 51, 1);
        bool wide = bits(w, 45, 1);
        int size = (int)bits(w, 48, 3);
        int64_t off = sbits(w, 20, 24);
        c->info->uses_gmem = true;
        char addr[256];
        if (a == RZ) sprintf(addr, "ulong(%lld)", (long long)off);
        else if (wide) sprintf(addr, "((ulong(%s) << 32 | ulong(%s)) + ulong(%lld))", R(a + 1), R(a), (long long)off);
        else sprintf(addr, "(ulong(%s) + ulong(%lld))", R(a), (long long)off);
        sp(&c->body, "    { ulong ga = %s - 0x%llxul; bool ok = ga < 0x%llxul;\n", addr,
           (unsigned long long)maxwell_gmem_base, (unsigned long long)maxwell_gmem_size);
        static const char *const ld_small[] = {"uint(gmem[ga])", "uint(int(char(gmem[ga])))",
                                               "uint(*(device ushort *)(gmem + ga))", "uint(int(*(device short *)(gmem + ga)))"};
        int nw = size == 5 ? 2 : size >= 6 ? 4 : 1;
        if (c->glsl && c->stage == STAGE_COMPUTE) {
            // Compute (Vulkan): the guest heap is host memory across PCIe on a discrete GPU, and a shader storing to
            // it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~4 ms a dispatch, ~0.07 ms without
            // the heap stores). The dispatch's storage buffers are copied to a device-local buffer (gfast_, address
            // table gmap: exec.c gfast_prepare) and back after it: loads and stores inside them use that copy.
            // Anything outside the table goes to the heap as before.
            c->info->uses_gmem_map = true;
            static const char *const gl_small[] = {
                "(%s >> (uint(ga & 3ul) * 8u)) & 0xFFu", "uint(sx8(%s >> (uint(ga & 3ul) * 8u)))",
                "(%s >> (uint(ga & 2ul) * 8u)) & 0xFFFFu", "uint(sx16(%s >> (uint(ga & 2ul) * 8u)))"};
            sp(&c->body, "      uint fw = ok ? gfind(uint(ga)) : 0xFFFFFFFFu;\n");
            if (!store) {
                if (size < 4) {
                    if (d != RZ) {
                        char fast[160], slow[160];
                        snprintf(fast, sizeof fast, gl_small[size], "gfast_.w[fw]");
                        snprintf(slow, sizeof slow, gl_small[size], "GMR(uint(ga >> 2))");
                        c->reg_used[d] = 1;
                        sp(&c->body, "      r%d = fw != 0xFFFFFFFFu ? %s : ok ? %s : 0u;\n", d, fast, slow);
                    }
                } else {
                    for (int k = 0; k < nw; k++)
                        if (d != RZ && d + k < RZ) {
                            c->reg_used[d + k] = 1;
                            sp(&c->body, "      r%d = fw != 0xFFFFFFFFu ? gfast_.w[fw + %du] : ok ? GMR(uint(ga >> 2) + %du) : 0u;\n",
                               d + k, k, k);
                        }
                }
            } else {
                c->uses_gmem_store = true;
                c->info->uses_gmem_store = true;
                if (size < 4) {
                    uint32_t m = size < 2 ? 0xFFu : 0xFFFFu;
                    const char *bm = size < 2 ? "3ul" : "2ul";
                    sp(&c->body, "      if (ok) { uint sh = uint(ga & %s) * 8u; uint v = (%s & 0x%xu) << sh;\n", bm, R(d), m);
                    sp(&c->body, "        if (fw != 0xFFFFFFFFu) { atomicAnd(gfast_.w[fw], ~(0x%xu << sh)); atomicOr(gfast_.w[fw], v); }\n", m);
                    sp(&c->body, "        else { atomicAnd(GML(uint(ga >> 2)), ~(0x%xu << sh)); atomicOr(GML(uint(ga >> 2)), v); } }\n", m);
                } else {
                    for (int k = 0; k < nw; k++)
                        sp(&c->body, "      if (fw != 0xFFFFFFFFu) gfast_.w[fw + %du] = %s; else if (ok) GML(uint(ga >> 2) + %du) = %s;\n", k,
                           R(d == RZ ? RZ : d + k), k, R(d == RZ ? RZ : d + k));
                }
            }
        } else if (c->glsl) {  // gmem_.w[]: 32-bit words; sub-word accesses within the containing word
            static const char *const gl_small[] = {
                "(GMR(uint(ga >> 2)) >> (uint(ga & 3ul) * 8u)) & 0xFFu",
                "uint(sx8(GMR(uint(ga >> 2)) >> (uint(ga & 3ul) * 8u)))",
                "(GMR(uint(ga >> 2)) >> (uint(ga & 2ul) * 8u)) & 0xFFFFu",
                "uint(sx16(GMR(uint(ga >> 2)) >> (uint(ga & 2ul) * 8u)))"};
            if (!store) {
                if (size < 4) {
                    if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      if (ok) r%d = %s; else r%d = 0u;\n", d, gl_small[size], d); }
                } else {
                    for (int k = 0; k < nw; k++)
                        if (d != RZ && d + k < RZ) {
                            c->reg_used[d + k] = 1;
                            sp(&c->body, "      if (ok) r%d = GMR(uint(ga >> 2) + %du); else r%d = 0u;\n", d + k, k, d + k);
                        }
                }
            } else {
                c->uses_gmem_store = true;
                c->info->uses_gmem_store = true;  // (the draw marks the pages it stores to: vertex cache copies go stale)
                if (size < 4)
                    sp(&c->body, "      if (ok) { uint wi = uint(ga >> 2); uint sh = uint(ga & %s) * 8u; atomicAnd(GML(wi), ~(0x%xu << sh)); "
                       "atomicOr(GML(wi), (%s & 0x%xu) << sh); }\n", size < 2 ? "3ul" : "2ul", size < 2 ? 0xFFu : 0xFFFFu, R(d),
                       size < 2 ? 0xFFu : 0xFFFFu);
                else
                    for (int k = 0; k < nw; k++)
                        sp(&c->body, "      if (ok) GML(uint(ga >> 2) + %du) = %s;\n", k, R(d == RZ ? RZ : d + k));
            }
        } else if (!store) {
            if (size < 4) {
                if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = ok ? %s : 0u;\n", d, ld_small[size]); }
            } else {
                for (int k = 0; k < nw; k++)
                    if (d != RZ && d + k < RZ) { c->reg_used[d + k] = 1; sp(&c->body, "      r%d = ok ? *(device uint *)(gmem + ga + %du) : 0u;\n", d + k, k * 4); }
            }
        } else {
            if (size == 0 || size == 1) sp(&c->body, "      if (ok) gmem[ga] = uchar(%s);\n", R(d));
            else if (size == 2 || size == 3) sp(&c->body, "      if (ok) *(device ushort *)(gmem + ga) = ushort(%s);\n", R(d));
            else
                for (int k = 0; k < nw; k++)
                    sp(&c->body, "      if (ok) *(device uint *)(gmem + ga + %du) = %s;\n", k * 4, R(d == RZ ? RZ : d + k));
        }
        sp(&c->body, "    }\n");
    } else if (emit_half(c, w)) {
    } else if (OPM(0x50f8000000000000ull, 0xfff8000000000000ull)) {  // FSWZADD
        // per quad lane (laneid & 3), 2 bits of the swizzle pick: a+b, b-a, a-b, b
        uint32_t swz = (uint32_t)bits(w, 28, 8);
        if (c->glsl) c->audit |= c->stage != STAGE_FRAGMENT ? AU_FSWZ_NONFS : AU_FSWZ_FS | (c->key && c->key->flip_y ? AU_FSWZ_FLIPY : 0);
        if (c->stage != STAGE_FRAGMENT) {
            sprintf(t, "as_type<uint>(%s + %s)", F(R(a)), F(R((int)bits(w, 20, 8))));
        } else {
            c->uses_lane = true;
            sprintf(t, "as_type<uint>(fswzadd(%s, %s, 0x%02xu, lane))", F(R(a)), F(R((int)bits(w, 20, 8))), swz);
        }
        set_reg(c, d, t);
    } else if (OPM(0x5b40000000000000ull, 0xfff0000000000000ull) || OPM(0x4b40000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3640000000000000ull, 0xfef0000000000000ull) || OPM(0x5340000000000000ull, 0xfff0000000000000ull)) {  // ICMP
        char cmp[512], cb[256], bb[256];
        const char *bv, *cv;
        if (OPM(0x5340000000000000ull, 0xfff0000000000000ull)) {
            bv = R((int)bits(w, 39, 8));
            cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
        } else {
            bv = operand_b(c, w, false, bb);
            cv = R((int)bits(w, 39, 8));
        }
        icmp_expr(cmp, (int)bits(w, 49, 3), cv, "0u", bits(w, 48, 1));
        sprintf(t, "(%s ? %s : %s)", cmp, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0xef40000000000000ull, 0xfff8000000000000ull) || OPM(0xef50000000000000ull, 0xfff8000000000000ull) ||
               OPM(0xef48000000000000ull, 0xfff8000000000000ull) || OPM(0xef58000000000000ull, 0xfff8000000000000ull)) {
        // LDL / STL: thread-private local memory, modelled as a word array (byte/short accesses within a word).
        // LDS / STS (same layout, bit 51): compute shared memory, the same way in a `shared` array (GLSL only).
        bool store = bits(w, 52, 1);
        bool shared_mem = bits(w, 51, 1);
        int size = (int)bits(w, 48, 3);
        int32_t off = (int32_t)sbits(w, 20, 24);
        const char *mem = "lmem";
        unsigned words = c->lmem_words ? c->lmem_words : LMEM_WORDS;
        if (shared_mem) {
            if (!c->glsl || c->stage != STAGE_COMPUTE) { fail(c, "LDS/STS outside a GLSL compute shader at %#x", pc); return; }
            c->uses_shared = true;
            mem = "smem";
            words = SMEM_WORDS;
        } else {
            c->uses_local = true;
        }
        char addr[128];
        if (a == RZ) sprintf(addr, "%du", off);
        else sprintf(addr, "(%s + %du)", R(a), (uint32_t)off);
        int nw = size == 5 ? 2 : size >= 6 ? 4 : 1;
        sp(&c->body, "    { uint la = %s;\n", addr);
        if (!store) {
            if (size < 4) {
                static const char *const ext[] = {"(v >> sh) & 0xFFu", "uint(int(char((v >> sh) & 0xFFu)))", "(v >> sh) & 0xFFFFu",
                                                  "uint(int(short((v >> sh) & 0xFFFFu)))"};
                if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      uint v = %s[(la >> 2) & %du]; uint sh = (la & 3u) * 8u; r%d = %s;\n", mem, words - 1, d, ext[size]); }
            } else {
                for (int k = 0; k < nw; k++)
                    if (d != RZ && d + k < RZ) { c->reg_used[d + k] = 1; sp(&c->body, "      r%d = %s[((la >> 2) + %du) & %du];\n", d + k, mem, k, words - 1); }
            }
        } else {
            if (size < 4) {
                uint32_t m = size < 2 ? 0xFFu : 0xFFFFu;
                sp(&c->body, "      uint sh = (la & 3u) * 8u; uint i = (la >> 2) & %du; %s[i] = (%s[i] & ~(0x%xu << sh)) | ((%s & 0x%xu) << sh);\n",
                   words - 1, mem, mem, m, R(d), m);
            } else {
                for (int k = 0; k < nw; k++)
                    sp(&c->body, "      %s[((la >> 2) + %du) & %du] = %s;\n", mem, k, words - 1, R(d == RZ ? RZ : d + k));
            }
        }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5bd0000000000000ull, 0xfff8000000000000ull) || OPM(0x4bd0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x36d0000000000000ull, 0xfef8000000000000ull)) {  // LEA (.LO): Rd = B + (A << scale)
        // B: register (20) / constant / immediate as other ALU ops; scale 39-43, .NEG 45 (A negated first)
        if (bits(w, 46, 1) || bits(w, 47, 1) || bits(w, 48, 3) != PT) { fail(c, "LEA .X / .CC / predicate out at %#x", pc); return; }
        const char *bv = B(false);
        sprintf(t, "(%s + (%s%s << %uu))", bv, bits(w, 45, 1) ? "-" : "", R(a), (unsigned)bits(w, 39, 5));
        set_reg(c, d, t);
    } else if (OPM(0x5bd8000000000000ull, 0xfff8000000000000ull) || OPM(0x1800000000000000ull, 0xfe00000000000000ull)) {  // LEA.HI
        // Rd = B + low word of ((C:A as 64 bits, negated with .NEG) >> (32 - scale)): the high word of a scaled 64-bit
        // address. Register form: B = R20, C = R39, scale 28-32, .NEG 37, .X 38; constant form: B = c[34][20],
        // C = R39, scale 51-55, .NEG 56, .X 57.
        bool rform = (w >> 56) == 0x5b;
        int scale = (int)(rform ? bits(w, 28, 5) : bits(w, 51, 5));
        bool neg = rform ? bits(w, 37, 1) : bits(w, 56, 1), x = rform ? bits(w, 38, 1) : bits(w, 57, 1);
        if (x || bits(w, 47, 1) || bits(w, 48, 3) != PT) { fail(c, "LEA.HI .X / .CC / predicate out at %#x", pc); return; }
        char cb[256];
        const char *bv = rform ? R((int)bits(w, 20, 8)) : cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
        const char *hi = R((int)bits(w, 39, 8));
        char off[160];
        sprintf(off, neg ? "(0ul - (ulong(%s) << 32 | ulong(%s)))" : "(ulong(%s) << 32 | ulong(%s))", hi, R(a));
        sprintf(t, "(%s + uint(%s >> %du))", bv, off, 32 - scale);
        set_reg(c, d, t);
    } else if (OPM(0xed00000000000000ull, 0xff00000000000000ull)) {  // ATOM (global memory)
        // Rd = old value at [Ra (+ Ra+1 << 32 with .E, 48) + imm20 (28)], combined with Rb; size 49-51, op 52-55.
        // 32-bit only, compute only: on the gfast copy when the address is in it, else the heap (as LDG / STG).
        if (!c->glsl || c->stage != STAGE_COMPUTE) { fail(c, "ATOM outside a GLSL compute shader at %#x", pc); return; }
        int size = (int)bits(w, 49, 3), aop = (int)bits(w, 52, 4);
        int64_t off = sbits(w, 28, 20);
        static const char *const fn[] = {"atomicAdd", "atomicMin", "atomicMax", NULL, NULL, "atomicAnd", "atomicOr", "atomicXor", "atomicExchange"};
        if (size > 1 || aop > 8 || !fn[aop] || (size == 1 && (aop == 1 || aop == 2))) {
            fail(c, "ATOM size %d op %d at %#x", size, aop, pc);
            return;
        }
        c->info->uses_gmem = c->info->uses_gmem_map = c->info->uses_gmem_store = true;
        c->uses_gmem_store = true;
        char addr[256];
        if (a == RZ) sprintf(addr, "ulong(%lld)", (long long)off);
        else if (bits(w, 48, 1)) sprintf(addr, "((ulong(%s) << 32 | ulong(%s)) + ulong(%lld))", R(a + 1), R(a), (long long)off);
        else sprintf(addr, "(ulong(%s) + ulong(%lld))", R(a), (long long)off);
        const char *bv = R((int)bits(w, 20, 8));
        sp(&c->body, "    { ulong ga = %s - 0x%llxul; bool ok = ga < 0x%llxul; uint ov_ = 0u;\n", addr,
           (unsigned long long)maxwell_gmem_base, (unsigned long long)maxwell_gmem_size);
        sp(&c->body, "      uint fw = ok ? gfind(uint(ga)) : 0xFFFFFFFFu;\n");
        sp(&c->body, "      if (fw != 0xFFFFFFFFu) ov_ = %s(gfast_.w[fw], %s); else if (ok) ov_ = %s(GML(uint(ga >> 2)), %s);\n",
           fn[aop], bv, fn[aop], bv);
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = ov_;\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0xebf8000000000000ull, 0xfff8000000000000ull)) {  // RED (global memory reduction: ATOM without a result)
        // value Rd (0), address Ra (8) (+ Ra+1 << 32 with .E, 48) + imm20 (28); size 20-22, op 23-25
        if (!c->glsl || c->stage != STAGE_COMPUTE) { fail(c, "RED outside a GLSL compute shader at %#x", pc); return; }
        int size = (int)bits(w, 20, 3), rop = (int)bits(w, 23, 3);
        int64_t off = sbits(w, 28, 20);
        static const char *const fn[] = {"atomicAdd", "atomicMin", "atomicMax", NULL, NULL, "atomicAnd", "atomicOr", "atomicXor"};
        if (size > 1 || !fn[rop] || (size == 1 && (rop == 1 || rop == 2))) { fail(c, "RED size %d op %d at %#x", size, rop, pc); return; }
        c->info->uses_gmem = c->info->uses_gmem_map = c->info->uses_gmem_store = true;
        c->uses_gmem_store = true;
        char addr[256];
        if (a == RZ) sprintf(addr, "ulong(%lld)", (long long)off);
        else if (bits(w, 48, 1)) sprintf(addr, "((ulong(%s) << 32 | ulong(%s)) + ulong(%lld))", R(a + 1), R(a), (long long)off);
        else sprintf(addr, "(ulong(%s) + ulong(%lld))", R(a), (long long)off);
        const char *v = R(d);
        sp(&c->body, "    { ulong ga = %s - 0x%llxul; bool ok = ga < 0x%llxul;\n", addr,
           (unsigned long long)maxwell_gmem_base, (unsigned long long)maxwell_gmem_size);
        sp(&c->body, "      uint fw = ok ? gfind(uint(ga)) : 0xFFFFFFFFu;\n");
        sp(&c->body, "      if (fw != 0xFFFFFFFFu) %s(gfast_.w[fw], %s); else if (ok) %s(GML(uint(ga >> 2)), %s);\n    }\n",
           fn[rop], v, fn[rop], v);
    } else if (OPM(0xeb20000000000000ull, 0xffe0000000000000ull)) {  // SUST (surface store)
        // .P (formatted, bit 52 clear): Rd.. (0) are the components in the mask (20-23), as floats; coordinates from
        // Ra (8); target 32-35 (0 1D, 6 2D, 8 2D array, 10 3D); the image: an immediate handle offset (bit 51, 36-48),
        // in the bound image handles after the textures' (exec.c image_object). GLSL compute only.
        if (!c->glsl || c->stage != STAGE_COMPUTE) { fail(c, "SUST outside a GLSL compute shader at %#x", pc); return; }
        if (bits(w, 52, 1)) { fail(c, "SUST.B at %#x", pc); return; }
        if (!bits(w, 51, 1)) { fail(c, "SUST with a register handle at %#x", pc); return; }
        int tgt = (int)bits(w, 32, 4), type;
        char co[160];
        switch (tgt) {
        case 0: type = TEXTYPE_1D; sprintf(co, "int(%s)", R(a)); break;
        case 6: type = TEXTYPE_2D; sprintf(co, "ivec2(int(%s), int(%s))", R(a), R(a + 1)); break;
        case 8: type = TEXTYPE_2D_ARRAY; sprintf(co, "ivec3(int(%s), int(%s), int(%s))", R(a), R(a + 1), R(a + 2)); break;
        case 10: type = TEXTYPE_3D; sprintf(co, "ivec3(int(%s), int(%s), int(%s))", R(a), R(a + 1), R(a + 2)); break;
        default: fail(c, "SUST target %d at %#x", tgt, pc); return;
        }
        int slot = tex_slot(c, (uint32_t)bits(w, 36, 13), type, false, tgt == 8);
        if (c->fail) return;
        c->info->tex[slot].is_image = true;
        uint32_t mask = (uint32_t)bits(w, 20, 4);
        char v[4][24];
        int k = 0;
        for (int i = 0; i < 4; i++) {
            if ((mask >> i) & 1) { sprintf(v[i], "uintBitsToFloat(%s)", d + k < RZ ? R(d + k) : "0u"); k++; }
            else strcpy(v[i], "0.0");
        }
        const char *cmp = tgt == 0 ? "uint(ic_) < uint(imageSize(t%d))" : tgt == 6 ? "all(lessThan(uvec2(ic_), uvec2(imageSize(t%d))))"
                                                                         : "all(lessThan(uvec3(ic_), uvec3(imageSize(t%d))))";
        char cond[96];
        sprintf(cond, cmp, slot);
        sp(&c->body, "    { %s ic_ = %s; if (%s) imageStore(t%d, ic_, vec4(%s, %s, %s, %s)); }\n",
           tgt == 0 ? "int" : tgt == 6 ? "ivec2" : "ivec3", co, cond, slot, v[0], v[1], v[2], v[3]);
    } else if (OPM(0xec00000000000000ull, 0xff00000000000000ull)) {  // ATOMS
        // atomic on compute shared memory: Rd = old value at [Ra + imm22 * 4], combined with Rb. 32-bit only.
        if (!c->glsl || c->stage != STAGE_COMPUTE) { fail(c, "ATOMS outside a GLSL compute shader at %#x", pc); return; }
        int size = (int)bits(w, 28, 2), aop = (int)bits(w, 52, 4);
        uint32_t off = (uint32_t)bits(w, 30, 22) * 4u;
        if (size > 1) { fail(c, "ATOMS size %d at %#x", size, pc); return; }
        static const char *const fn[] = {"atomicAdd", "atomicMin", "atomicMax", NULL, NULL, "atomicAnd", "atomicOr", "atomicXor", "atomicExchange"};
        if (aop > 8 || !fn[aop]) { fail(c, "ATOMS op %d at %#x", aop, pc); return; }
        c->uses_shared = true;
        char addr[128];
        if (a == RZ) sprintf(addr, "%uu", off);
        else sprintf(addr, "(%s + %uu)", R(a), off);
        const char *bv = R((int)bits(w, 20, 8));
        // (S32 min / max would compare signed: the shared array is uint, so those stay unsupported for now)
        if (size == 1 && (aop == 1 || aop == 2)) { fail(c, "ATOMS signed min/max at %#x", pc); return; }
        sp(&c->body, "    { uint ai_ = (%s >> 2) & %du;\n", addr, SMEM_WORDS - 1);
        sp(&c->body, "      uint ov_ = %s(smem[ai_], %s);\n", fn[aop], bv);
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = ov_;\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x50d8000000000000ull, 0xfff8000000000000ull)) {  // VOTE
        // mode (48): ALL / ANY / EQ of the source predicate across the warp, into a predicate (45); the ballot of it
        // into Rd. A subgroup is the warp here (it may be 64 wide: the ballot keeps the low 32 lanes).
        if (!c->glsl) { fail(c, "VOTE outside GLSL at %#x", pc); return; }
        int mode = (int)bits(w, 48, 2), vp = (int)bits(w, 45, 3);
        const char *src = P((int)bits(w, 39, 3), bits(w, 42, 1));
        static const char *const fn[] = {"subgroupAll", "subgroupAny", "subgroupAllEqual", "subgroupAll"};
        sp(&c->body, "    { bool vs_ = %s;\n", src);
        bool w64v = c->glsl && c->stage == STAGE_COMPUTE && maxwell_glsl_warp64;
        if (w64v) {  // (a 64-lane subgroup: this half's ballot, and the vote over the half's active lanes)
            sp(&c->body, "      uint vb_ = W32M(subgroupBallot(vs_)), va_ = W32M(subgroupBallot(true));\n");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = vb_;\n", d); }
            static const char *const ex[] = {"vb_ == va_", "vb_ != 0u", "vb_ == 0u || vb_ == va_", "vb_ == va_"};
            if (vp != PT) { c->pred_used[vp] = 1; sp(&c->body, "      p%d = %s;\n", vp, ex[mode]); }
            sp(&c->body, "    }\n");
        } else {
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = subgroupBallot(vs_).x;\n", d); }
        if (vp != PT) { c->pred_used[vp] = 1; sp(&c->body, "      p%d = %s(vs_);\n", vp, fn[mode]); }
        sp(&c->body, "    }\n");
        }
    } else if (OPM(0xef10000000000000ull, 0xfff8000000000000ull)) {  // SHFL
        int mode = (int)bits(w, 30, 2);
        char bb[32];
        const char *bv = bits(w, 28, 1) ? (sprintf(bb, "%uu", (unsigned)bits(w, 20, 5)), bb) : R((int)bits(w, 20, 8));
        int pd = (int)bits(w, 48, 3);
        if (c->glsl && c->stage == STAGE_FRAGMENT) c->audit |= AU_SHFL_FS;
        if (c->stage == STAGE_VERTEX) {
            set_reg(c, d, R(a));  // no SIMD-group functions in vertex functions: lane-local value
        } else if (c->glsl && c->stage == STAGE_COMPUTE && maxwell_glsl_warp64) {  // (within this lane's 32-lane half)
            static const char *const src[] = {
                "W32B | (uint(%s) & 31u)",
                "((gl_SubgroupInvocationID & 31u) >= uint(%s) ? gl_SubgroupInvocationID - uint(%s) : gl_SubgroupInvocationID)",
                "((gl_SubgroupInvocationID & 31u) + uint(%s) < 32u ? gl_SubgroupInvocationID + uint(%s) : gl_SubgroupInvocationID)",
                "(gl_SubgroupInvocationID ^ (uint(%s) & 31u))"};
            char idx[256];
            snprintf(idx, sizeof idx, src[mode], bv, bv);
            snprintf(t, sizeof t, "subgroupShuffle(%s, %s)", R(a), idx);
            set_reg(c, d, t);
        } else if (c->glsl) {  // a quad xor (lane mask < 4) is the subgroup xor within the quad
            static const char *const fn[] = {"subgroupShuffle", "subgroupShuffleUp", "subgroupShuffleDown", "subgroupShuffleXor"};
            sprintf(t, "%s(%s, uint(%s))", fn[mode], R(a), bv);
            set_reg(c, d, t);
        } else if (mode == 3) {
            bool quad = bits(w, 28, 1) && bits(w, 20, 5) < 4;
            sprintf(t, quad ? "quad_shuffle_xor(%s, ushort(%s))" : "simd_shuffle_xor(%s, ushort(%s))", R(a), bv);
            set_reg(c, d, t);
        } else {
            static const char *const fn[] = {"simd_shuffle", "simd_shuffle_up", "simd_shuffle_down"};
            sprintf(t, "%s(%s, ushort(%s))", fn[mode], R(a), bv);
            set_reg(c, d, t);
        }
        if (pd != PT) { c->pred_used[pd] = 1; sp(&c->body, "    p%d = true;\n", pd); }
    } else if (OPM(0x38f0000000000000ull, 0xfef8000000000000ull) || OPM(0x5cf0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x4cf0000000000000ull, 0xfff8000000000000ull)) {  // R2P
        if (bits(w, 40, 1)) { fail(c, "r2p cc"); }
        int shift = (int)bits(w, 41, 2) * 8;
        const char *mask = B(false);
        for (int i = 0; i < 7; i++) {
            c->pred_used[i] = 1;
            sp(&c->body, c->glsl ? "    if (((%s >> %du) & 1u) != 0u) p%d = ((%s >> %du) & 1u) != 0u;\n"
                                 : "    if ((%s >> %du) & 1u) p%d = ((%s >> %du) & 1u) != 0u;\n", mask, i, i, R(a), shift + i);
        }
    } else if (OPM(0x38e8000000000000ull, 0xfef8000000000000ull) || OPM(0x5ce8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x4ce8000000000000ull, 0xfff8000000000000ull)) {  // P2R
        int shift = (int)bits(w, 41, 2) * 8;
        const char *mask = B(false);
        if (bits(w, 40, 1)) {  // .CC: the flags Z, S, C, O as bits 0-3 (overflow isn't tracked: 0)
            c->uses_cc = true;
            sp(&c->body, "    { uint pr = (ccz ? 1u : 0u) | (ccs ? 2u : 0u) | ((cc & 1u) << 2);\n");
            sp(&c->body, "      uint m = (%s & 0xFu) << %du;\n", mask, shift);
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = (%s & ~m) | ((pr << %du) & m);\n", d, R(a), shift); }
            sp(&c->body, "    }\n");
            goto p2r_done;
        }
        sp(&c->body, "    { uint pr = 0u;\n");
        for (int i = 0; i < 7; i++) { c->pred_used[i] = 1; sp(&c->body, "      pr |= (p%d ? 1u : 0u) << %du;\n", i, i); }
        sp(&c->body, "      uint m = (%s & 0x7Fu) << %du;\n", mask, shift);
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = (%s & ~m) | ((pr << %du) & m);\n", d, R(a), shift); }
        sp(&c->body, "    }\n");
    p2r_done:;
    } else if (OPM(0xe250000000000000ull, 0xfff0000000000020ull)) {  // BRX reg + imm (relative)
        // computed targets can name a scheduling word; execution continues at the next slot (as for BRA)
        sp(&c->body, "    { uint t = %uu + %s + 0x%08xu; if (((t >> 3) & 3u) == 0u) t += 8u; pc = t; continue; }\n", pc + 8, R(a),
           (uint32_t)sbits(w, 20, 24));
    } else if (OPM(0x50a0000000000000ull, 0xfff8000000000000ull)) {  // CSETP (zero/sign flags only)
        int test = (int)bits(w, 8, 5);
        const char *cond;
        switch (test) {
        case 0: cond = "false"; break;
        case 15: cond = "true"; break;
        case 2: case 10: cond = "ccz"; break;
        case 5: case 13: cond = "!ccz"; break;
        case 1: case 9: cond = "ccs"; break;
        case 6: case 14: cond = "!ccs"; break;
        case 4: case 12: cond = "(!ccz && !ccs)"; break;
        case 3: case 11: cond = "(ccz || ccs)"; break;
        default: cond = "false"; fail(c, "csetp test %d", test);
        }
        c->uses_cc = true;
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pc_ = P((int)bits(w, 39, 3), bits(w, 42, 1));
        sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cond, pc_);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = cmp %s pp;\n", p, bool_op(bo)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5098000000000000ull, 0xfff8000000000000ull)) {  // CSET
        fail(c, "cset");
    } else if (OPM(0xf0a8000000000000ull, 0xfff8000000000000ull)) {  // BAR
        if (!c->glsl) sp(&c->body, "    threadgroup_barrier(mem_flags::mem_threadgroup);\n");
        else if (c->stage == STAGE_COMPUTE && c->bar_split) {
            // Inside the switch lanes of one subgroup can be at different instructions (diverged earlier, not yet back
            // at the same pc): a barrier() there runs once per group of lanes, so the workgroup's waves disagree on how
            // many barriers there were (FE3H's light culling read its light count before the other waves had added
            // theirs). Leave the loop instead - every lane comes here - and run the barrier after it, then resume.
            uint32_t next = pc + 8;
            if ((next / 8) % 4 == 0) next += 8;
            c->uses_bar_split = true;
            sp(&c->body, "    pc = %uu; bar_now = true; break;\n", next);
        } else if (c->stage == STAGE_COMPUTE) sp(&c->body, "    barrier();\n");
        else sp(&c->body, "    /* bar */\n");  // GLSL barrier() is compute / tessellation only
    } else {
        fail(c, "unknown instruction %016llx at %#x", (unsigned long long)w, pc);
    }
    (void)op13;
    if (guarded) sp(&c->body, "  }\n");
}

// ------------------------------------------------------------------ program assembly
static bool is_branch_target_op(uint64_t w) {
    return ((w & 0xfff0000000000020ull) == 0xe240000000000000ull);
}

// ------------------------------------------------------------------ GLSL output
static bool id_start(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; }
static bool id_char(char ch) { return id_start(ch) || (ch >= '0' && ch <= '9'); }

// MSL-spelled instruction body -> GLSL (token-aware; comments and numbers are copied as they are).
static void glsl_rewrite(Ctx *c, Str *o, const char *src) {
    static const char *const map[][2] = {
        {"float2", "vec2"}, {"float3", "vec3"}, {"float4", "vec4"}, {"int2", "ivec2"}, {"int3", "ivec3"},
        {"int4", "ivec4"}, {"uint2", "uvec2"}, {"uint3", "uvec3"}, {"uint4", "uvec4"}, {"bool2", "bvec2"},
        {"ulong", "uint64_t"}, {"long", "int64_t"}, {"rsqrt", "inversesqrt"}, {"rint", "roundEven"},
        {"front_facing", "gl_FrontFacing"}, {"point_coord", "gl_PointCoord"}, {"lane", "gl_SubgroupInvocationID"},
        {"vid", "uint(gl_VertexIndex)"}, {"iid", "uint(gl_InstanceIndex)"},
    };
    const char *p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '*') {
            const char *e = strstr(p + 2, "*/");
            e = e ? e + 2 : p + strlen(p);
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            const char *e = strchr(p, '\n');
            if (!e) e = p + strlen(p);
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (*p >= '0' && *p <= '9') {  // number (0x..u, 1.0f, ...)
            const char *e = p;
            while (id_char(*e) || *e == '.') e++;
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (!id_start(*p)) { sp(o, "%c", *p); p++; continue; }
        const char *e = p;
        while (id_char(*e)) e++;
        int n = (int)(e - p);
        char id[64];
        if (n >= (int)sizeof id || (p > src && p[-1] == '.')) {  // member / swizzle
            sp(o, "%.*s", n, p);
            p = e;
            continue;
        }
        memcpy(id, p, n);
        id[n] = 0;
        p = e;
        if (!strcmp(id, "as_type") && *p == '<') {
            const char *gt = strchr(p, '>');
            if (!gt) { fail(c, "glsl: bad as_type"); return; }
            int tn = (int)(gt - p - 1);
            if (tn == 5 && !strncmp(p + 1, "float", 5)) sp(o, "as_f");
            else if (tn == 4 && !strncmp(p + 1, "uint", 4)) sp(o, "as_u");
            else if (tn == 3 && !strncmp(p + 1, "int", 3)) sp(o, "as_i");
            else if (tn == 5 && !strncmp(p + 1, "half2", 5)) sp(o, "unpack_h2");
            else { fail(c, "glsl: as_type<%.*s>", tn, p + 1); return; }
            p = gt + 1;
            continue;
        }
        if ((!strcmp(id, "in") || !strcmp(id, "out")) && *p == '.') {  // stage I/O struct members
            const char *m = p + 1, *me = m;
            while (id_char(*me)) me++;
            char mem[32];
            snprintf(mem, sizeof mem, "%.*s", (int)(me - m), m);
            if (!strcmp(mem, "pos")) sp(o, c->stage == STAGE_FRAGMENT ? "gl_FragCoord" : "gl_Position");
            else if (!strcmp(mem, "psize")) sp(o, "gl_PointSize");
            else sp(o, "%s", mem);  // a<i> (vertex input), v<i> (varying)
            p = me;
            continue;
        }
        if ((!strcmp(id, "char") || !strcmp(id, "short")) && *p == '(') { sp(o, id[0] == 'c' ? "sx8" : "sx16"); continue; }
        if (!strcmp(id, "tid") || !strcmp(id, "ctaid")) {
            sp(o, c->stage != STAGE_COMPUTE ? "uvec3(0u)" : id[0] == 't' ? "gl_LocalInvocationID" : "gl_WorkGroupID");
            continue;
        }
        if (id[0] == 'r' && n > 1 && n < 6) {  // registers beyond r255 (RZ) come from out-of-range encodings
            bool num = true;
            for (int i = 1; i < n; i++) num = num && id[i] >= '0' && id[i] <= '9';
            if (num && atoi(id + 1) > 255) { fail(c, "register %s out of range", id); return; }
        }
        const char *rep = id;
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
            if (!strcmp(id, map[i][0])) { rep = map[i][1]; break; }
        sp(o, "%s", rep);
    }
}

static const char glsl_prelude[] =
    "#version 460\n"
    "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n"
    "#extension GL_KHR_shader_subgroup_basic : require\n"
    "#extension GL_KHR_shader_subgroup_shuffle : require\n"
    "#extension GL_KHR_shader_subgroup_shuffle_relative : require\n"
    "#extension GL_KHR_shader_subgroup_vote : require\n"
    "#extension GL_KHR_shader_subgroup_ballot : require\n"
    "#extension GL_EXT_texture_shadow_lod : require\n"
    "#extension GL_EXT_demote_to_helper_invocation : require\n"
    "#extension GL_EXT_spirv_intrinsics : require\n"
    "#define cbr(cb, off) cb[min((off) >> 4, uint(cb.length() - 1))][((off) >> 2) & 3u]\n"
    // (maxwell_glsl_warp64) a subgroup mask / ballot as the 32-lane warp of this lane's half, and that half's first lane
    "#define W32M(m) (gl_SubgroupInvocationID < 32u ? (m).x : (m).y)\n"
    "#define W32B (gl_SubgroupInvocationID & 32u)\n"
    "uint as_u(float x) { return floatBitsToUint(x); }\n"
    "uint as_u(uint x) { return x; }\n"
    "uint as_u(int x) { return uint(x); }\n"
    "float as_f(uint x) { return uintBitsToFloat(x); }\n"
    "float as_f(int x) { return intBitsToFloat(x); }\n"
    "float as_f(float x) { return x; }\n"
    "int as_i(uint x) { return int(x); }\n"
    "int as_i(float x) { return floatBitsToInt(x); }\n"
    "int sx8(uint v) { return bitfieldExtract(int(v), 0, 8); }\n"
    "int sx8(int v) { return bitfieldExtract(v, 0, 8); }\n"
    "int sx16(uint v) { return bitfieldExtract(int(v), 0, 16); }\n"
    "int sx16(int v) { return bitfieldExtract(v, 0, 16); }\n"
    // MSL semantics: saturate(NaN) = 0, fmin/fmax return the non-NaN operand
    "float saturate(float x) { return isnan(x) ? 0.0f : clamp(x, 0.0f, 1.0f); }\n"
    "vec2 saturate(vec2 x) { return vec2(saturate(x.x), saturate(x.y)); }\n"
    "float fmin(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : min(a, b)); }\n"
    "float fmax(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : max(a, b)); }\n"
    "uint clz(uint v) { return v == 0u ? 32u : uint(31 - findMSB(v)); }\n"
    "uint popcount(uint v) { return uint(bitCount(v)); }\n"
    "uint mulhi(uint a, uint b) { uint hi, lo; umulExtended(a, b, hi, lo); return hi; }\n"
    "int mulhi(int a, int b) { int hi, lo; imulExtended(a, b, hi, lo); return hi; }\n"
    "uint bfe_u(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return 0u; return bitfieldExtract(v, int(pos), int(min(len, 32u - pos))); }\n"
    "uint bfe_s(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return (int(v) < 0) ? 0xFFFFFFFFu : 0u; return uint(bitfieldExtract(int(v), int(pos), int(min(len, 32u - pos)))); }\n"
    "uint bfi(uint ins, uint ctl, uint base) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u || pos >= 32u) return base; return bitfieldInsert(base, ins, int(pos), int(min(len, 32u - pos))); }\n"
    "float fswzadd(float a, float b, uint swz, uint lane) { uint m = (swz >> ((lane & 3u) * 2u)) & 3u; float ma = m == 1u ? -1.0f : (m == 3u ? 0.0f : 1.0f); float mb = m == 2u ? -1.0f : 1.0f; return a * ma + b * mb; }\n"
    "uvec2 rsc(uvec2 c, vec4 s) { return (s.x == 1.0f && s.y == 1.0f) ? c : uvec2(floor((vec2(c) + 0.5f) * s.xy)); }\n"
    // rscf (fragment shaders): as rsc, but a texture flagged screen-sized (s.z = 1, exec.c binding 18) gives the texel
    // under the fragment inside the scaled block, not the block's centre: full-screen passes (deferred lighting) keep
    // the internal resolution. By ImJacksLackOfBeetus.
    "uvec2 rscf(uvec2 c, vec4 s, vec2 f) { return (s.x == 1.0f && s.y == 1.0f) ? c : uvec2(floor((vec2(c) + (s.z == 1.0f ? fract(f) : vec2(0.5f))) * s.xy)); }\n"
    // ecl (fragment shaders, 2D lookups): a texture flagged by the renderer (on = rscale[slot + 1].w: a repeating,
    // linearly filtered sampler while the target renders above 1x, exec.c binding 18) keeps coordinates that lie in
    // 0..1 half a texel inside its edges in 2D draws (w == 1), where 1x samples: at 2x the edge pixel sampled a quarter
    // texel from the edge, and the repeat blended in the texture's far side (a dark line in dialogue boxes).
    // Coordinates outside 0..1 (real tiling / scrolling) and 3D draws are left alone. By ImJacksLackOfBeetus.
    "vec2 ecl(vec2 c, float on, vec2 sz, float w) { if (on == 0.0f || w != 1.0f) return c; vec2 h = 0.5f / sz; "
    "return mix(c, clamp(c, h, 1.0f - h), bvec2(c.x >= 0.0f && c.x <= 1.0f, c.y >= 0.0f && c.y <= 1.0f)); }\n";

// half -> float by bits, not unpackHalf2x16: NVIDIA's driver recognises unpacked halves and runs some of the
// fp32 math after them in native fp16, differently per shader, so a depth pre-pass and its colour pass (EQUAL
// test) placed wind-animated foliage apart: black slashes / flicker (tools: notes/PLAN.md 2026-10-08)
// Branchless (selects only): the branchy version cost FE3H's battle lighting shader more than half its time.
// Rebias the exponent as an integer; take half denormals as float(mantissa) * 2^-24, which involves no fp32
// denormal, so the result is exact with or without DenormPreserve. Same bits as the branchy one for all 65536.
static const char glsl_h2f_soft[] =
    "float h2f(uint h) { uint m = (h & 0x7FFFu) << 13;"
    " uint n = m >= 0x0F800000u ? (m | 0x7F800000u) : (m + 0x38000000u);"
    " uint b = m < 0x00800000u ? floatBitsToUint(float(h & 0x3FFu) * 5.9604644775390625e-8) : n;"
    " return uintBitsToFloat(b | ((h & 0x8000u) << 16)); }\n"
    "vec2 unpack_h2(uint v) { return vec2(h2f(v & 0xFFFFu), h2f(v >> 16)); }\n";

// Hardware half -> float (maxwell_glsl_hw_h2f, default on AMD's native Windows driver; LARECOMP_H2F=hw|fscs|soft).
static const char glsl_h2f_hw[] =
    "float h2f(uint h) { return unpackHalf2x16(h).x; }\n"
    "vec2 unpack_h2(uint v) { return unpackHalf2x16(v); }\n";

static const char glsl_prelude_tail[] =
    "vec2 hx(uint v, uint swz) { if (swz == 1u) return vec2(uintBitsToFloat(v)); vec2 h = unpack_h2(v); return swz == 2u ? h.xx : (swz == 3u ? h.yy : h); }\n"
    // fp32 -> fp16 results of the half instructions: finite values past the fp16 range become +-65504, not infinity.
    // packHalf2x16 rounds to nearest on NVIDIA (overflow: infinity) and toward zero on AMD (overflow: 65504). FE3H's
    // character shadow mask turns light-space texel positions into halves; far outside the shadow map they overflow,
    // and on NVIDIA x - floor(x) = inf - inf = NaN, saturated to 0: everything past a plane in shadow, a hard line
    // across walls and floors. AMD (and the Switch) never showed it. NaN and infinity inputs pass through.
    "vec2 hsat(vec2 r) { return mix(clamp(r, vec2(-65504.0f), vec2(65504.0f)), r, bvec2(isnan(r.x) || isinf(r.x), isnan(r.y) || isinf(r.y))); }\n"
    "uint hpack(vec2 r, uint merge, uint old) { if (merge == 1u) return floatBitsToUint(r.x); r = hsat(r); uint lo = packHalf2x16(vec2(r.x, 0.0f)), hi = packHalf2x16(vec2(r.y, 0.0f)); if (merge == 2u) return (old & 0xFFFF0000u) | lo; if (merge == 3u) return (old & 0xFFFFu) | (hi << 16); return lo | (hi << 16); }\n"
    "uint prmt(uint a, uint b, uint sel) { uint r = 0u; for (uint i = 0u; i < 4u; i++) { uint s = (sel >> (i * 4u)) & 7u; uint bt = s < 4u ? (a >> (s * 8u)) & 0xFFu : (b >> ((s - 4u) * 8u)) & 0xFFu; r |= bt << (i * 8u); } return r; }\n";

static const char *glsl_sampler_type(const ShaderTexture *t) {
    static const char *const names[][2] = {
        {"sampler1D", "sampler1DShadow"}, {"sampler2D", "sampler2DShadow"}, {"sampler3D", "sampler3D"},
        {"samplerCube", "samplerCubeShadow"}, {"sampler2DArray", "sampler2DArrayShadow"},
        {"samplerCubeArray", "samplerCubeArrayShadow"}, {"sampler1DArray", "sampler1DArrayShadow"}};
    int ty = t->type <= TEXTYPE_1D_ARRAY ? t->type : TEXTYPE_2D;
    return names[ty][t->shadow ? 1 : 0];
}

// ------------------------------------------------------------------ LARECOMP_SHADER_STATS
static bool st_is_branch(uint64_t w) {  // BRA, BRX, SYNC, BRK, CONT
    return (w & 0xfff0000000000020ull) == 0xe240000000000000ull || (w & 0xfff0000000000000ull) == 0xe250000000000000ull ||
           (w & 0xfff8000000000000ull) == 0xf0f8000000000000ull || (w & 0xfff0000000000000ull) == 0xe340000000000000ull ||
           (w & 0xfff0000000000000ull) == 0xe350000000000000ull;
}

static bool st_has(const char *s, const char *const *needles) {
    for (; *needles; needles++) if (strstr(s, *needles)) return true;
    return false;
}

// emit_insn, and (stats on) count what it appended: each instruction once per category, in total and, when its pc lies in
// a loop (a backward BRA's range), in loops. The markers are the pre-glsl_rewrite text (ulong, saturate, cbr(...) as emitted).
static void emit_counted(Ctx *c, uint64_t w, uint32_t pc) {
    if (!c->stats_on) { emit_insn(c, w, pc); return; }
    size_t before = c->body.len;
    emit_insn(c, w, pc);
    const char *s = c->body.buf ? c->body.buf + before : "";  // (NUL-terminated: the tail is what was appended)
    static const char *const tex[] = {"texture(", "textureLod(", "textureGrad(", "texelFetch(", "textureGather(", NULL};
    static const char *const buf[] = {"bfetch", NULL};
    static const char *const gmem[] = {"gmem_", "gfast_", "GMR(", "GML(", NULL};
    static const char *const i64[] = {"ulong", "uint64_t", "int64_t", NULL};
    static const char *const mm[] = {"fmin(", "fmax(", "saturate(", NULL};
    static const char *const dyn[] = {"cbr(", NULL};
    bool hit[7] = {st_has(s, tex), st_has(s, buf), st_has(s, gmem), st_has(s, i64), st_has(s, mm),
                   strncmp(s, "  if (", 6) == 0, st_has(s, dyn)};
    int lp = (pc / 8) < c->st_nloop && c->st_loop[pc / 8] ? 1 : 0;
    c->st_insns[0]++; c->st_insns[1] += lp;
    if (st_is_branch(w)) c->st_branches++;
    for (int k = 0; k < 7; k++) if (hit[k]) { c->st_cat[k][0]++; c->st_cat[k][1] += lp; }
}

static void st_format(Ctx *c, const char *glsl) {
    const uint32_t(*n)[2] = c->st_cat;
    snprintf(c->info->stats, sizeof c->info->stats,
             "%u insns (loops %u) | tex %u (loops %u) | buffer fetch %u (loops %u) | gmem %u (loops %u) | "
             "64-bit math %u (loops %u) | nan-safe min/max %u (loops %u) | predicated %u (loops %u) | "
             "cbuf dyn %u (loops %u) | branches %u | glsl %zu KB",
             c->st_insns[0], c->st_insns[1], n[ST_TEX][0], n[ST_TEX][1], n[ST_BFETCH][0], n[ST_BFETCH][1], n[ST_GMEM][0],
             n[ST_GMEM][1], n[ST_I64][0], n[ST_I64][1], n[ST_MINMAX][0], n[ST_MINMAX][1], n[ST_PRED][0], n[ST_PRED][1],
             n[ST_CBUFDYN][0], n[ST_CBUFDYN][1], c->st_branches, strlen(glsl) / 1024);
}

// Fragment positions into half precision (maxwell_fp16_snap, shader.h). The fragment position load
//   rN = as_type<uint>((in.pos[C] - rscale[0][O]) / rscale[0][S]);
// becomes floor(...) + 0.25f when rN goes into half math (hx(rN, ...)) before its next assignment: pixel + 0.25 comes
// back from a half as the same whole pixel under any rounding, up to 2048 (guest pixels: 1920 at most). The texel
// under the fragment inside a scaled block is still chosen from the real position (rscf). Mode 1 (not the default)
// leaves a load whose register is also used some other way ("[fp16snap]" counts them). After ImJacksLackOfBeetus's
// snap_fp16_fragcoord.
static bool reg_token_at(const char *b, const char *q, const char *tok, size_t n) {
    return (q == b || !(isalnum((unsigned char)q[-1]) || q[-1] == '_')) && !(isalnum((unsigned char)q[n]) || q[n] == '_') &&
           !strncmp(q, tok, n);
}
static void snap_fp16_fragcoord(Ctx *c) {
    if (!maxwell_fp16_snap || c->stage != STAGE_FRAGMENT || !c->body.buf) return;
    static const char pre[] = " = as_type<uint>((in.pos[";
    char *b = c->body.buf;
    Str o = {0};
    size_t done = 0;
    int snapped = 0, mixed = 0;
    for (char *p = strstr(b, pre); p; p = strstr(p + 1, pre)) {
        char *r = p;  // "rN" before p
        while (r > b && r[-1] >= '0' && r[-1] <= '9') r--;
        if (r == p || r == b || r[-1] != 'r' || (r - 1 > b && (isalnum((unsigned char)r[-2]) || r[-2] == '_'))) continue;
        int reg = atoi(r);
        char *expr = p + 3 + strlen("as_type<uint>(");  // at "(in.pos["
        char *semi = strchr(expr, ';');
        if (!semi || semi - expr < 4 || semi[-1] != ')') continue;
        size_t elen = (size_t)(semi - 1 - expr);  // "(in.pos[C] - rscale[0][O]) / rscale[0][S]"
        char name[16], def[20], use[24];
        snprintf(name, sizeof name, "r%d", reg);
        snprintf(def, sizeof def, "r%d = ", reg);
        snprintf(use, sizeof use, "hx(r%d,", reg);
        size_t nl = strlen(name);
        // the register's uses up to its next assignment (and that assignment's own right-hand side)
        char *end = NULL;
        for (char *q = strstr(semi, def); q && !end; q = strstr(q + 1, def))
            if (q == b || !(isalnum((unsigned char)q[-1]) || q[-1] == '_')) end = q;
        char *scan_end = end ? strchr(end, ';') : NULL;
        if (!scan_end) scan_end = b + c->body.len;
        int half = 0, other = 0;
        for (char *q = strstr(semi, name); q && q < scan_end; q = strstr(q + 1, name)) {
            if (!reg_token_at(b, q, name, nl)) continue;
            if (q == end) continue;  // (the next assignment's target)
            // (hpack's old value, read only when merging into one half: not a use for the H1_H0 / F32 forms)
            if (q >= b + 6 && (!strncmp(q - 6, ", 0u, ", 6) || !strncmp(q - 6, ", 1u, ", 6)) && q[nl] == ')') continue;
            if (q >= b + 3 && !strncmp(q - 3, "hx(", 3) && !strncmp(q, use + 3, strlen(use) - 3)) half++;
            else other++;
        }
        if (!half) continue;
        if (other && maxwell_fp16_snap == 1) { mixed++; continue; }
        sp(&o, "%.*s(floor(%.*s) + 0.25f)", (int)(expr - (b + done)), b + done, (int)elen, expr);
        done = (size_t)(semi - 1 - b);
        snapped++;
    }
    if (snapped || mixed)
        LOG("[fp16snap] fs %016llx: %d position load(s) snapped, %d left (also used outside half math)\n",
            (unsigned long long)c->info->scf_hash, snapped, mixed);
    if (!o.buf) return;
    sp(&o, "%s", b + done);
    free(c->body.buf);
    c->body = o;
}

// Declarations + entry point around the (rewritten) body; mirrors the MSL assembly in maxwell_translate.
static ShaderInfo *glsl_finish(Ctx *c, bool any_branch, bool dbg) {
    ShaderInfo *info = c->info;
    const ShaderKey *key = c->key;
    int stage = c->stage;
    Str body = {0};
    snap_fp16_fragcoord(c);
    glsl_rewrite(c, &body, c->body.buf ? c->body.buf : "");
    if (info->uses_gmem && (info->cbuf_mask & (1u << GMEM_BUFFER_INDEX))) fail(c, "cbuf %d clashes with gmem", GMEM_BUFFER_INDEX);
    if (info->cbuf_mask >> 18) fail(c, "cbuf index out of range");
    for (int i = 0; i < info->ntex; i++)
        if (info->tex[i].shadow && info->tex[i].type == TEXTYPE_3D) fail(c, "3d shadow texture");
    if (c->fail) { free(body.buf); free(c->body.buf); free(c); return info; }
    int set = stage == STAGE_FRAGMENT ? 1 : 0;
    Str s = {0};
    bool lazy = info->uses_gmem && maxwell_gmem_lazy;
    if (lazy) sp(&s, "#version 460\n#extension GL_EXT_buffer_reference : require\n%s", glsl_prelude + sizeof "#version 460\n" - 1);
    else sp(&s, "%s", glsl_prelude);
    sp(&s, "%s%s", maxwell_glsl_use_hw_h2f(stage) ? glsl_h2f_hw : glsl_h2f_soft, glsl_prelude_tail);
    if (maxwell_glsl_denorm_preserve)  // (the declaration only brings in the DenormPreserve capability)
        sp(&s, "spirv_execution_mode(4459, 32);\n"
               "spirv_instruction(extensions = [\"SPV_KHR_float_controls\"], capabilities = [4464], id = 0) void denorm_cap_();\n");
    for (int i = 0; i < 18; i++) {
        if (!(info->cbuf_mask & (1u << i))) continue;
        uint32_t n = info->cbuf_size[i] / 16;
        if (c->cbuf_need[i] > n) n = c->cbuf_need[i];
        if ((info->cbuf_dynamic & (1u << i)) && n < 4096) n = 4096;
        if (!n) n = 1;
        sp(&s, "layout(std140, set = %d, binding = %d) uniform CB%d { uvec4 cb%d[%u]; };\n", set, i, i, i, n);
    }
    if (maxwell_nan_find && maxwell_nan_scrub && stage == STAGE_FRAGMENT && !dbg)  // (vk_nan_report)
        sp(&s, "layout(std430, set = %d, binding = %d) buffer NanRep { uint w[]; } nanrep_;\n", set, NANREP_BUFFER_INDEX);
    if (info->uses_gmem && !lazy) {
        sp(&s, "layout(std430, set = %d, binding = %d) %sbuffer GMem { uint w[]; } gmem_;\n", set, GMEM_BUFFER_INDEX,
           c->uses_gmem_store ? "" : "readonly ");
        sp(&s, "#define GMR(i) gmem_.w[i]\n#define GML(i) gmem_.w[i]\n");
    } else if (lazy) {
        // The heap in chunks imported as the game uses them (shader.h maxwell_gmem_lazy; exec.c gc_*): binding
        // GMEM_BUFFER_INDEX holds a table - per chunk its device address (x, y) and its size in words (z, 0: not
        // imported; the last chunk can be short), entry [n] a sink for stores that found no chunk - and a miss flag per
        // chunk, which the renderer reads each frame and imports. A read that finds no chunk gives 0 (as past the heap).
        // A fragment shader that doesn't store sets no flags: the atomic would turn early depth / stencil tests off,
        // and declaring them isn't safe here (alpha to coverage is pipeline state the translator doesn't see). It relies
        // on its chunks being brought in for it: bound storage buffers, buffer textures, other shaders' misses.
        int n = (int)(maxwell_gmem_size >> MAXWELL_GMEM_CHUNK_SHIFT), ws = MAXWELL_GMEM_CHUNK_SHIFT - 2;
        bool count = stage != STAGE_FRAGMENT || c->uses_gmem_store;
        sp(&s, "layout(std430, set = %d, binding = %d) %sbuffer GMem { uvec4 gchunk[%d]; uint gmiss[%d]; } gmem_;\n", set,
           GMEM_BUFFER_INDEX, count ? "" : "readonly ", n + 1, n);
        sp(&s, "layout(buffer_reference, std430, buffer_reference_align = 4) %sbuffer GW { uint w[]; };\n",
           c->uses_gmem_store ? "" : "readonly ");
        sp(&s, "uint64_t gmaddr_(uvec4 e) { return (uint64_t(e.y) << 32) | uint64_t(e.x); }\n");
        sp(&s, "uint GMR(uint i) { uint c = i >> %du; if (c < %du) { uvec4 e = gmem_.gchunk[c]; "
               "if ((i & 0x%xu) < e.z) return GW(gmaddr_(e)).w[i & 0x%xu];%s } return 0u; }\n",
           ws, n, (1u << ws) - 1, (1u << ws) - 1, count ? " atomicOr(gmem_.gmiss[c], 1u);" : "");
        if (c->uses_gmem_store) {
            sp(&s, "uint64_t gml_(uint i) { uint c = i >> %du; if (c < %du) { uvec4 e = gmem_.gchunk[c]; "
                   "if ((i & 0x%xu) < e.z) return gmaddr_(e);%s } return gmaddr_(gmem_.gchunk[%d]); }\n",
               ws, n, (1u << ws) - 1, count ? " atomicOr(gmem_.gmiss[c], 1u);" : "", n);
            sp(&s, "#define GML(i) GW(gml_(i)).w[(i) & 0x%xu]\n", (1u << ws) - 1);
        }
    }
    if (info->uses_gmem_map) {  // (compute) the dispatch's storage buffers, device-local: gmap[i] = heap offset, size, word
        sp(&s, "layout(std140, set = %d, binding = %d) uniform GMap { uvec4 gmap[%d]; };\n", set, GMAP_BUFFER_INDEX, GMAP_MAX + 1);
        sp(&s, "layout(std430, set = %d, binding = %d) %sbuffer GFast { uint w[]; } gfast_;\n", set, GFAST_BUFFER_INDEX,
           c->uses_gmem_store ? "" : "readonly ");
        sp(&s, "uint gfind(uint g) { uint n = gmap[%d].x; for (uint i = 0u; i < n; i++) { uint o = g - gmap[i].x; "
               "if (g >= gmap[i].x && o < gmap[i].y) return gmap[i].z + (o >> 2); } return 0xFFFFFFFFu; }\n", GMAP_MAX);
    }
    if (c->uses_rscale && stage != STAGE_VERTEX) {
        sp(&s, "layout(std140, set = %d, binding = 18) uniform RScale { vec4 rscale[%d]; };\n", set,
           key && key->flip_x ? 66 : 65);  // ([65]: mirror mode's render target width)
        info->uses_rscale = true;
    }
    bool tint = stage == STAGE_FRAGMENT && !dbg && (c->omap_target & 0x7) == 0x7 && (!key || key->rt_kind[0] == 0);
    if (tint) {
        sp(&s, "layout(std140, set = %d, binding = 19) uniform Tint { vec4 ltint[2]; };\n", set);
        info->uses_tint = true;
    }
    for (int i = 0; i < info->ntex; i++) {
        ShaderTexture *t = &info->tex[i];
        if (t->is_image) {  // (SUST: a storage image, written without a declared format)
            static const char *const it[] = {[TEXTYPE_1D] = "image1D", [TEXTYPE_2D] = "image2D", [TEXTYPE_2D_ARRAY] = "image2DArray",
                                             [TEXTYPE_3D] = "image3D"};
            const char *ty = t->type < (int)(sizeof it / sizeof *it) && it[t->type] ? it[t->type] : "image2D";
            sp(&s, "layout(set = %d, binding = %d) uniform writeonly %s t%d;\n", set, 32 + i, ty, i);
            continue;
        }
        sp(&s, "layout(set = %d, binding = %d) uniform %s t%d;\n", set, 32 + i, glsl_sampler_type(t), i);
        // size of level l as (width, height, depth or layers)
        switch (t->type) {
        case TEXTYPE_1D: sp(&s, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1, 1); }\n", i, i); break;
        case TEXTYPE_1D_ARRAY: sp(&s, "ivec3 tsize%d(int l) { ivec2 s = textureSize(t%d, l); return ivec3(s.x, 1, s.y); }\n", i, i); break;
        case TEXTYPE_3D: case TEXTYPE_2D_ARRAY: case TEXTYPE_CUBE_ARRAY:
            sp(&s, "ivec3 tsize%d(int l) { return textureSize(t%d, l); }\n", i, i); break;
        default: sp(&s, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1); }\n", i, i);
        }
    }
    if (c->buf_used) {
        sp(&s, "%s", glsl_bfetch_at);
        for (int i = 0; i < info->ntex && i < 64; i++)
            if (c->buf_used & (1ull << i)) sp(&s, "vec4 bfetch%d(int i) { return bfetch_at(rscale[%d], i); }\n", i, i + 1);
    }
    if (stage == STAGE_VERTEX) {
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            int kind = key ? key->attr_kind[i] : 0;
            sp(&s, "layout(location = %d) in %s a%d;\n", i,
               maxwell_vs_raw_attribs ? "uvec4" : kind == 1 ? "ivec4" : kind == 2 ? "uvec4" : "vec4", i);
        }
        // depth pre-pass + EQUAL test needs identical positions from different shaders: invariant, and precise so no
        // compiler fuses or reorders the math feeding it (MSL gets this from preserveInvariance; without it foliage
        // drawn twice flickered black)
        sp(&s, "invariant gl_Position;\nprecise gl_Position;\n");
        // temporal upscalers' jitter, as a clip-space offset (exec.c draw_ pushes it for every draw, 0 when not
        // jittered): shifting the viewport instead moved its clip edges too and left the image's last row / column empty
        if (!maxwell_vs_raw_attribs) sp(&s, "layout(push_constant) uniform UJit { vec4 ujit; };\n");
        else {
            // (raw vertex inputs) every input fetched as raw unsigned integers of its format's component size (exec.c
            // raw_vertex_format); the draw pushes a byte per input (ufmt) saying how to turn them into what the guest
            // shader reads: the integer itself, or a float's bits. Bits 0-3 the kind, 4-5 the components minus one
            // (missing ones read 0, and 1 / 1.0 for w, as the hardware fills them).
            sp(&s, "layout(push_constant) uniform UJit { vec4 ujit; uvec4 ufmt[2]; };\n"
                   "uint vfmt_(uint i) { return (ufmt[i >> 4u][(i >> 2u) & 3u] >> ((i & 3u) * 8u)) & 0xFFu; }\n"
                   "uint vuf_(uint b, uint mb) {  // unsigned small float (B10G11R11): 5-bit exponent, mb-bit mantissa\n"
                   "  uint e = b >> mb, m = b & ((1u << mb) - 1u);\n"
                   "  if (e == 31u) return m != 0u ? 0x7FC00000u : 0x7F800000u;\n"
                   "  float f = e == 0u ? ldexp(float(m), -14 - int(mb)) : ldexp(float(m | (1u << mb)), int(e) - 15 - int(mb));\n"
                   "  return floatBitsToUint(f);\n"
                   "}\n"
                   "uvec4 vattr4(uvec4 v, uint i) {  // the input as the guest shader reads it, all four components\n"
                   "  uint f = vfmt_(i), k = f & 15u, n = (f >> 4u) & 3u;\n"
                   "  uvec4 r = v;  // (0 32-bit float, 1 unsigned, 4 32-bit signed: the bits as they are)\n"
                   "  switch (k) {\n"
                   "  case 2u: r = uvec4(bitfieldExtract(ivec4(v), 0, 8)); break;\n"
                   "  case 3u: r = uvec4(bitfieldExtract(ivec4(v), 0, 16)); break;\n"
                   "  case 5u: r = floatBitsToUint(vec4(v) / 255.0f); break;\n"
                   "  case 6u: r = floatBitsToUint(vec4(v) / 65535.0f); break;\n"
                   "  case 7u: r = floatBitsToUint(max(vec4(bitfieldExtract(ivec4(v), 0, 8)) / 127.0f, vec4(-1.0f))); break;\n"
                   "  case 8u: r = floatBitsToUint(max(vec4(bitfieldExtract(ivec4(v), 0, 16)) / 32767.0f, vec4(-1.0f))); break;\n"
                   "  case 9u: r = floatBitsToUint(vec4(unpackHalf2x16(v.x).x, unpackHalf2x16(v.y).x, unpackHalf2x16(v.z).x,\n"
                   "                                    unpackHalf2x16(v.w).x)); break;\n"
                   "  case 10u: r = floatBitsToUint(vec4(float(bitfieldExtract(v.x, 0, 10)), float(bitfieldExtract(v.x, 10, 10)),\n"
                   "                                     float(bitfieldExtract(v.x, 20, 10)), float(v.x >> 30u)) / vec4(1023.0f, 1023.0f, 1023.0f, 3.0f)); break;\n"
                   "  case 11u: r = floatBitsToUint(max(vec4(float(bitfieldExtract(int(v.x), 0, 10)), float(bitfieldExtract(int(v.x), 10, 10)),\n"
                   "                                         float(bitfieldExtract(int(v.x), 20, 10)), float(int(v.x) >> 30))\n"
                   "                                    / vec4(511.0f, 511.0f, 511.0f, 1.0f), vec4(-1.0f))); break;\n"
                   "  case 12u: r = uvec4(vuf_(v.x & 0x7FFu, 6u), vuf_((v.x >> 11u) & 0x7FFu, 6u), vuf_(v.x >> 22u, 5u), 0x3F800000u); break;\n"
                   "  case 13u: r = uvec4(floatBitsToUint(ldexp(vec3(float(bitfieldExtract(v.x, 0, 9)), float(bitfieldExtract(v.x, 9, 9)),\n"
                   "                                                 float(bitfieldExtract(v.x, 18, 9))), ivec3(int(v.x >> 27u) - 24))),\n"
                   "                      0x3F800000u); break;\n"
                   "  default: break;\n"
                   "  }\n"
                   "  if (k < 10u) {  // components the format doesn't have: 0, and w 1 / 1.0 (integer / float kinds)\n"
                   "    if (n < 1u) r.y = 0u;\n"
                   "    if (n < 2u) r.z = 0u;\n"
                   "    if (n < 3u) r.w = k >= 1u && k <= 4u ? 1u : 0x3F800000u;\n"
                   "  }\n"
                   "  return r;\n"
                   "}\n");
        }
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "layout(location = %d) out vec4 v%d;\n", i, i);
    } else if (stage == STAGE_FRAGMENT) {
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            const char *interp = (c->flat_mask & (1u << i)) ? "flat " : (c->noperspective_mask & (1u << i)) ? "noperspective " : "";
            sp(&s, "layout(location = %d) %sin vec4 v%d;\n", i, interp, i);
        }
        for (int rt = 0; rt < 8; rt++) {
            if (!((c->omap_target >> (rt * 4)) & 0xF)) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            sp(&s, "layout(location = %d) out %s c%d;\n", rt, kind == 1 ? "ivec4" : kind == 2 ? "uvec4" : "vec4", rt);
        }
        if (c->omap_depth) info->writes_depth = true;
    } else {
        sp(&s, "layout(local_size_x_id = 0, local_size_y_id = 1, local_size_z_id = 2) in;\n");
        if (c->uses_shared) sp(&s, "shared uint smem[%d];\n", SMEM_WORDS);
    }
    sp(&s, "void main() {\n");
    if (stage == STAGE_VERTEX) {
        sp(&s, "  gl_Position = vec4(0, 0, 0, 1);\n");
        if (maxwell_vs_raw_attribs)  // (raw vertex inputs: each decoded once, read per component as va<i>[c])
            for (int i = 0; i < 32; i++)
                if (c->in_attr_mask & (1u << i)) sp(&s, "  uvec4 va%d = vattr4(a%d, %du);\n", i, i, i);
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  v%d = vec4(0, 0, 0, 1);\n", i);
        if (info->writes_point_size) sp(&s, "  gl_PointSize = 0.0f;\n");
    }
    for (int i = 0; i < 256; i++)
        if (c->reg_used[i]) sp(&s, "  uint r%d = 0u;\n", i);
    for (int i = 0; i < 7; i++)
        if (c->pred_used[i]) sp(&s, "  bool p%d = false;\n", i);
    if (c->uses_cc) sp(&s, "  uint cc = 0u; bool ccz = false, ccs = false;\n");
    if (c->uses_local) sp(&s, "  uint lmem[%u]; for (int li_ = 0; li_ < %u; li_++) lmem[li_] = 0u;\n", c->lmem_words, c->lmem_words);
    if (dbg) sp(&s, maxwell_dbg_pc == 0xffffffffu ? "  float dbgv = 1.0f;\n" : "  float dbgv = -1.0f;\n");
    if (any_branch) {
        sp(&s, "  uint pc = 8u; uint ssy[16]; uint ssy_n = 0u; uint pbk[16]; uint pbk_n = 0u; uint pcnt[16]; uint pcnt_n = 0u;%s\n", c->uses_cal ? " uint cal[16]; uint cal_n = 0u;" : "");
        sp(&s, "  bool exit_now = false;\n");
        if (c->uses_bar_split) sp(&s, "  bool bar_now = false;\n  for (uint bar_i = 0u; bar_i < 256u; bar_i++) {\n");
        sp(&s, "  for (uint guard = 0u; guard < 100000u; guard++) {\n  switch (pc) {\n");
        sp(&s, "%s", body.buf ? body.buf : "");
        sp(&s, "    exit_now = true; break;\n  default: exit_now = true; break;\n  }\n  if (exit_now%s) break;\n  }\n",
           c->uses_bar_split ? " || bar_now" : "");
        if (c->uses_bar_split) sp(&s, "  if (!bar_now) break;\n  bar_now = false;\n  barrier();\n  }\n");
    } else {
        sp(&s, "  do {\n%s  } while (false);\n", body.buf ? body.buf : "");
    }
    free(body.buf);
    if (stage == STAGE_VERTEX) {
        if (key && key->flip_y) sp(&s, "  gl_Position.y = -gl_Position.y;\n");
        if (key && key->flip_x) sp(&s, "  gl_Position.x = -gl_Position.x;\n");
        if (key && key->depth_minus_one) sp(&s, "  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;\n");
        // (after the flips: an offset in window space; only when jittered, so other draws keep their exact positions)
        sp(&s, "  if (ujit.x != 0.0f || ujit.y != 0.0f) gl_Position.xy += ujit.xy * gl_Position.w;\n");
    } else if (stage == STAGE_FRAGMENT) {
        int r = 0;
        for (int rt = 0; rt < 8; rt++) {
            uint32_t m = (c->omap_target >> (rt * 4)) & 0xF;
            if (!m) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            const char *cv = kind == 1 ? "int" : kind == 2 ? "uint" : "";
            for (int comp = 0; comp < 4; comp++) {
                if (!(m & (1u << comp))) continue;
                if (dbg) {
                    if (comp == 3) sp(&s, "  c%d[%d] = %s(1.0f);\n", rt, comp, cv);
                    else sp(&s, "  c%d[%d] = %s(dbgv);\n", rt, comp, cv);
                } else if (r < 256 && c->reg_used[r]) {
                    if (kind == 0) sp(&s, "  c%d[%d] = as_f(r%d);\n", rt, comp, r);
                    else sp(&s, "  c%d[%d] = %s(r%d);\n", rt, comp, cv, r);
                } else {
                    sp(&s, "  c%d[%d] = 0;\n", rt, comp);
                }
                r++;
            }
        }
        bool scrub = maxwell_nan_scrub && !dbg;
        if (scrub && maxwell_nan_nonly) {
            scrub = false;
            for (int k = 0; k < maxwell_nan_nonly; k++) scrub |= maxwell_nan_only[k] == info->scf_hash;
        }
        for (int rt = 0; scrub && rt < 8; rt++)  // (float targets: exponent all ones -> 0)
            if (((c->omap_target >> (rt * 4)) & 0xF) && !(key && key->rt_kind[rt])) {
                sp(&s, "  { bvec4 nb_ = equal(floatBitsToUint(c%d) & 0x7F800000u, uvec4(0x7F800000u));\n", rt);
                if (maxwell_nan_find)  // (this shader's hash into its slot: exec.c vk_nan_report)
                    sp(&s, "    if (any(nb_)) { uint s_ = 2u + %uu * 2u; nanrep_.w[s_] = 0x%08xu; nanrep_.w[s_ + 1u] = 0x%08xu; }\n",
                       (unsigned)(info->scf_hash % NANREP_SLOTS), (uint32_t)info->scf_hash, (uint32_t)(info->scf_hash >> 32));
                sp(&s, "    c%d = mix(c%d, vec4(0.0f), nb_); }\n", rt, rt);
            }
        if (tint)
            sp(&s, "  if (ltint[0].w > 0.0f) { vec3 g = c0.rgb; float l = dot(g, vec3(0.299f, 0.587f, 0.114f));\n"
                   "    c0.rgb = mix(g, ltint[0].rgb * pow(l, ltint[1].w) + ltint[1].rgb * l, ltint[0].w); }\n");
        if (c->omap_depth) {
            if (c->reg_used[r + 1]) sp(&s, "  gl_FragDepth = as_f(r%d);\n", r + 1);
            else sp(&s, "  gl_FragDepth = gl_FragCoord.z;\n");
        }
    }
    sp(&s, "}\n");
    info->msl = s.buf;
    if (c->stats_on) st_format(c, info->msl);
    info->attr_mask = c->in_attr_mask;
    info->out_mask = stage == STAGE_FRAGMENT ? c->omap_target : c->out_attr_mask;
    free(c->body.buf);
    free(c);
    return info;
}

// BRX (indirect branch, Vulkan / GLSL only): label just the targets its jump table can name. A BRX used to make every
// instruction a case of the dispatcher switch (any one may be a target): hundreds of cases falling into each other
// inside the dispatcher loop. Suspected of what AMD's Windows driver never finishes building (issue #237: the dialogue
// body text's vertex shader stayed "building", its draws skipped - Tarin's name showed, the message stayed blank).
// The compiler puts the table in the program's own constants (cb1, after the code: blob + const_offset), loaded into
// the BRX register by an LDC c[0x1][Rx + table] shortly before: BRX Ra, imm goes to pc + 8 + table[k] + imm. Entries
// are read until one isn't an instruction of this shader (the end of the table; a word past it that still looks like
// one only adds a harmless case). False: not that shape (the register set some other way, no constants, nothing
// valid) - the caller labels every instruction as before. LARECOMP_BRX_ALL_LABELS=1: always every instruction.
// Where the BRX at instruction i reads its jump table, as an offset into the constants; -1: not that shape (*why says
// what, *back how many instructions before the BRX the LDC was). The LDC is searched up to 256 instructions back
// (upstream LAS Recomp c77520a); past the first 32, a wider load whose registers cover ra also stops the search, and
// no branch in the program may land between the LDC and the BRX. LARECOMP_BRX_TABLES=0: within 32, as before.
static int brx_tables_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_BRX_TABLES") || atoi(getenv("LARECOMP_BRX_TABLES")) != 0;
    return on;
}
// how many registers an instruction may write from its destination field up: the loads with a size (LDG LDL LDS LDC:
// 64 / 128-bit; ALD: its count), 4 for any other load or texture fetch (LD, TEX..), else 1 (upstream c77520a)
static int brx_dst_regs(uint64_t w) {
    uint64_t t13 = w & 0xfff8000000000000ull;
    if (t13 == 0xeed0000000000000ull || t13 == 0xef40000000000000ull || t13 == 0xef48000000000000ull || t13 == 0xef90000000000000ull) {
        int size = (int)bits(w, 48, 3);
        return size == 5 ? 2 : size >= 6 ? 4 : 1;
    }
    if (t13 == 0xefd8000000000000ull) return (int)bits(w, 47, 2) + 1;
    int top = (int)(w >> 56);
    if ((top & 0xe0) == 0x80 || (top >= 0xc0 && top <= 0xdf)) return 4;
    return 1;
}
static int64_t brx_table_offset(const uint8_t *code, size_t i, size_t end, size_t const_offset, const char **why, int *back) {
    const char *why_ = "", **w_ = why ? why : &why_;
    int back_ = 0, *b_ = back ? back : &back_;
    *b_ = 0;
    // (exactly 0x10000: the renderer's "no constant offset known". Larger is a real offset: a compute program over
    // 64 KB of code - FE3H's battle-effect shaders of 6,574-17,905 instructions - whose tables were never read, so
    // every one of their instructions was a case of the state machine.)
    if (const_offset == 0x10000 || const_offset < 0x80) { *w_ = "no constants known"; return -1; }
    uint64_t brx = ((const uint64_t *)code)[i];
    int ra = (int)bits(brx, 8, 8);
    if (ra == RZ) { *w_ = "BRX on RZ"; return -1; }
    int span = brx_tables_on() ? 256 : 32;
    // the instruction that set ra: an LDC from cb1 before it, nothing else writing ra (or a branch) between
    for (size_t k = i, seen = 0; k-- > 0 && seen < (size_t)span;) {
        if (k % 4 == 0) continue;  // (scheduling words)
        seen++;
        uint64_t w = ((const uint64_t *)code)[k];
        if ((w & 0xfff0000000000000ull) >= 0xe200000000000000ull && (w & 0xfff0000000000000ull) <= 0xe350000000000000ull) {
            *w_ = "flow control before the table load";  // (not straight-line)
            return -1;
        }
        if ((w & 0xfff8000000000000ull) == 0xef90000000000000ull && (int)bits(w, 0, 8) == ra) {  // LDC ra, c[idx][Rx + off]
            if (bits(w, 36, 5) != 1 || bits(w, 48, 3) != 4) { *w_ = "loaded from another buffer or size"; return -1; }
            *b_ = (int)seen;
            if (seen > 32)  // (far: a branch into (LDC, BRX] would bring another ra)
                for (size_t q = 0; q < end; q++) {
                    uint64_t x = ((const uint64_t *)code)[q];
                    uint64_t op = x & 0xfff0000000000020ull;
                    if (q % 4 == 0 || (op != 0xe240000000000000ull && op != 0xe290000000000000ull && op != 0xe2a0000000000000ull &&
                                       op != 0xe2b0000000000000ull))
                        continue;
                    int64_t t = norm_target((int64_t)q * 8 + 8 + sbits(x, 20, 24));
                    if (t > (int64_t)k * 8 && t <= (int64_t)i * 8) { *w_ = "a branch lands between load and BRX"; return -1; }
                }
            *w_ = seen > 32 ? "found far back" : "found";
            return (int64_t)bits(w, 20, 16);
        }
        int d = (int)bits(w, 0, 8);
        if (d == ra) { *w_ = "register set by something else"; return -1; }  // (something else may write ra: unknown)
        if (seen > 32 && d < ra && d + brx_dst_regs(w) - 1 >= ra) { *w_ = "register covered by a wider load"; return -1; }
    }
    *w_ = brx_tables_on() ? "no table load within 256" : "no table load within 32";
    return -1;
}
// Where the BRX at i's jump table ends (a byte offset into the constants): at most 256 entries, and not into the next
// table another BRX of the program loads (compiled switches keep their tables back to back: read on, the first one
// takes the next one's entries as its own targets; upstream LAS Recomp 1028efb). LARECOMP_BRX_TABLES=0: 256 entries.
static int64_t brx_table_limit(const uint8_t *code, size_t i, size_t end, size_t const_offset, int64_t table) {
    int64_t limit = table + 4 * 256;
    for (size_t k = 0; brx_tables_on() && table >= 0 && k < end; k++) {
        if (k % 4 == 0 || k == i || (((const uint64_t *)code)[k] & 0xfff0000000000000ull) != 0xe250000000000000ull) continue;
        int64_t t2 = brx_table_offset(code, k, end, const_offset, NULL, NULL);
        if (t2 > table && t2 < limit) limit = t2;
    }
    return limit;
}
// Entry k of a jump table: the target's byte offset, -1 past the table's end (an entry that isn't an instruction here)
static int64_t brx_entry(const uint8_t *tab, int k, size_t i, int64_t imm, size_t end) {
    int32_t v;
    memcpy(&v, tab + 4 * k, 4);
    int64_t t = (int64_t)i * 8 + 8 + v + imm;
    if (t < 8 || (t & 7) || (size_t)(t / 8) >= end) return -1;
    t = norm_target(t);  // (as the BRX itself does at run time)
    if ((size_t)(t / 8) >= end) return -1;
    return t;
}
// *targets: the distinct targets its table names (0 when none); *why / *back: as brx_table_offset; *ends (may be
// NULL): why the table ended where it did, *read: the entries read (for LARECOMP_BRX_LOG)
static bool brx_table_labels(const uint8_t *code, size_t i, size_t end, const uint8_t *blob, size_t const_offset, uint8_t *label,
                             int *targets, const char **why, int *back, const char **ends, int *read) {
    const char *ends_ = "-";
    int read_ = 0;
    if (!ends) ends = &ends_;
    if (!read) read = &read_;
    *ends = "-", *read = 0;
    static int all = -1;
    if (all < 0) { const char *e = getenv("LARECOMP_BRX_ALL_LABELS"); all = e && atoi(e) != 0; }
    *targets = 0;
    if (all) { *why = "LARECOMP_BRX_ALL_LABELS"; *back = 0; return false; }
    int64_t table = brx_table_offset(code, i, end, const_offset, why, back);
    if (table < 0) return false;
    int64_t imm = sbits(((const uint64_t *)code)[i], 20, 24);
    const uint8_t *tab = blob + const_offset + table;
    int64_t limit = brx_table_limit(code, i, end, const_offset, table);
    uint8_t *mark = calloc(end + 4, 1);
    int n = 0;
    *ends = (limit - table) / 4 < 256 ? "at the next table" : "at 256 entries";
    for (int k = 0; k < (limit - table) / 4 && k < 256; k++) {
        int64_t t = brx_entry(tab, k, i, imm, end);
        if (t < 0) { *ends = "at an entry that isn't an instruction of this program"; break; }
        mark[t / 8] = 1;
        n++;
    }
    *read = n;
    if (n) for (size_t k = 0; k < end; k++) label[k] |= mark[k];
    for (size_t k = 0; k < end; k++) *targets += mark[k];
    free(mark);
    if (!n) *why = "table holds no target in this program";
    return n > 0;
}

// (LARECOMP_SCF_BRX) The distinct targets of the BRX at i's jump table, in table order, into out[256]: their count, 0
// when its table wasn't found (as brx_table_labels: then the program keeps the switch loop).
static int brx_targets(const uint8_t *code, size_t i, size_t end, const uint8_t *blob, size_t const_offset, uint32_t *out) {
    static int all = -1;
    if (all < 0) { const char *e = getenv("LARECOMP_BRX_ALL_LABELS"); all = e && atoi(e) != 0; }
    if (all) return 0;
    const char *why;
    int back;
    int64_t table = brx_table_offset(code, i, end, const_offset, &why, &back);
    if (table < 0) return 0;
    int64_t imm = sbits(((const uint64_t *)code)[i], 20, 24);
    const uint8_t *tab = blob + const_offset + table;
    int64_t limit = brx_table_limit(code, i, end, const_offset, table);
    int n = 0;
    for (int k = 0; k < (limit - table) / 4 && k < 256; k++) {
        int64_t t = brx_entry(tab, k, i, imm, end);
        if (t < 0) break;
        bool dup = false;
        for (int j = 0; j < n && !dup; j++) dup = out[j] == (uint32_t)t;
        if (!dup) out[n++] = (uint32_t)t;
    }
    return n;
}

// ------------------------------------------------------------------ structured control flow (scf.h)
// The structured program printed as GLSL. Every LOOP is a `for (;;) { ... break; }` and every BLOCK a
// `do { ... } while (false)`, so GLSL's break always leaves the innermost construct and continue restarts it when that is
// a LOOP. A jump further out (BREAK / CONTINUE past the innermost construct, or EXIT from inside one) sets jmp_ and
// breaks; after each construct a jump can pass, a dispatch either finishes it (it targets the construct now innermost)
// or breaks on. EXIT ends at glsl_finish's own do { } while (false) around the body (the outputs follow it).
typedef struct {
    Ctx *c;
    const ScfCfg *g;
    const uint64_t *code;
    const ScfNode *pool;
    bool *pass;      // per node: a far jump leaves this construct (a dispatch follows it)
    const ScfNode *stk[512];
    int nstk;
    bool jmp_used;
} Emit;

#define SCF_EXIT_CODE 0xFFFFFFFFu
static uint32_t jcode(int id, bool cont) { return (uint32_t)id * 2u + 1u + (cont ? 1u : 0u); }

// mark the constructs a far jump crosses
static void scf_mark(Emit *e, const ScfNode *n) {
    if (!n) return;
    switch (n->kind) {
    case SCF_N_SEQ: scf_mark(e, n->a); scf_mark(e, n->b); return;
    case SCF_N_IF: scf_mark(e, n->a); scf_mark(e, n->b); return;
    case SCF_N_LOOP: case SCF_N_BLOCK:
        e->stk[e->nstk++] = n;
        scf_mark(e, n->a);
        e->nstk--;
        return;
    case SCF_N_BREAK: case SCF_N_CONTINUE: case SCF_N_EXIT: {
        int cross = n->kind == SCF_N_EXIT ? e->nstk : n->depth;  // constructs left before reaching the target
        if (cross > 0) {
            e->jmp_used = true;
            for (int i = 0; i < cross && i < e->nstk; i++) e->pass[e->stk[e->nstk - 1 - i] - e->pool] = true;
        }
        return;
    }
    default: return;
    }
}

static void scf_emit(Emit *e, const ScfNode *n) {
    Ctx *c = e->c;
    if (!n || c->fail) return;
    switch (n->kind) {
    case SCF_N_SEQ: scf_emit(e, n->a); scf_emit(e, n->b); return;
    case SCF_N_CODE: {
        const ScfBlock *b = &e->g->b[n->block];
        for (uint32_t i = b->first; i <= b->last && !c->fail; i++) {
            if (i % 4 == 0) continue;
            uint64_t w = e->code[i];
            if (b->last == i && (w & 0xfff0000000000020ull) == 0xe250000000000000ull && b->term == SCF_GOTO &&
                b->succ[0] >= 0 && e->g->b[b->succ[0]].brx_pc) {  // BRX: where it goes, for the tests after it
                int p = (int)((w >> 16) & 7);
                bool ng = (w >> 19) & 1;
                uint32_t pc = i * 8, fall = (i + 1) % 4 ? pc + 8 : pc + 16;
                if (p != 7 || ng) sp(&c->body, "  brx_t = %uu;\n  if (%s)\n", fall, P(p, ng));
                sp(&c->body, "  { uint t = %uu + %s + 0x%08xu; if (((t >> 3) & 3u) == 0u) t += 8u; brx_t = t; }\n", pc + 8,
                   R((int)bits(w, 8, 8)), (uint32_t)sbits(w, 20, 24));
                if (c->stats_on) c->st_branches++;
                continue;
            }
            if (scf_insn_is_flow(e->code[i])) {  // (printed as if/for/break: no insn, but a branch for the stats)
                if (c->stats_on && st_is_branch(e->code[i])) c->st_branches++;
                continue;
            }
            emit_counted(c, e->code[i], i * 8);
            c->info->num_insts++;
        }
        return;
    }
    case SCF_N_IF: {
        const ScfBlock *b = &e->g->b[n->block];
        if (b->brx_pc) sp(&c->body, "  if (brx_t == %uu) {\n", b->brx_pc);
        else sp(&c->body, "  if (%s) {\n", P(b->pred, b->pred_neg));
        scf_emit(e, n->a);
        if (n->b) { sp(&c->body, "  } else {\n"); scf_emit(e, n->b); }
        sp(&c->body, "  }\n");
        return;
    }
    case SCF_N_LOOP: case SCF_N_BLOCK: {
        bool loop = n->kind == SCF_N_LOOP;
        sp(&c->body, loop ? "  for (;;) {\n" : "  do {\n");
        e->stk[e->nstk++] = n;
        scf_emit(e, n->a);
        e->nstk--;
        sp(&c->body, loop ? "  break;\n  }\n" : "  } while (false);\n");
        if (!e->pass[n - e->pool]) return;
        // a jump left it: finish here or keep leaving
        if (e->nstk == 0) { sp(&c->body, "  if (jmp_ != 0u) break;\n"); return; }
        const ScfNode *p = e->stk[e->nstk - 1];
        int id = (int)(p - e->pool);
        sp(&c->body, "  if (jmp_ != 0u) {\n    if (jmp_ == %uu) { jmp_ = 0u; break; }\n", jcode(id, false));
        if (p->kind == SCF_N_LOOP) sp(&c->body, "    if (jmp_ == %uu) { jmp_ = 0u; continue; }\n", jcode(id, true));
        sp(&c->body, "    break;\n  }\n");
        return;
    }
    case SCF_N_BREAK: case SCF_N_CONTINUE: {
        bool cont = n->kind == SCF_N_CONTINUE;
        if (n->depth == 0) { sp(&c->body, cont ? "  continue;\n" : "  break;\n"); return; }
        const ScfNode *t = e->stk[e->nstk - 1 - n->depth];
        sp(&c->body, "  jmp_ = %uu; break;\n", jcode((int)(t - e->pool), cont));
        return;
    }
    case SCF_N_EXIT:
        sp(&c->body, e->nstk ? "  jmp_ = %uu; break;\n" : "  break;\n", SCF_EXIT_CODE);
        return;
    }
}

static uint64_t scf_hash_of(const uint8_t *blob, size_t max_size, int stage) {
    const uint8_t *p = stage == STAGE_COMPUTE ? blob : blob + 0x30;  // (exec.c hashes fragment shaders this way)
    size_t n = stage == STAGE_COMPUTE && max_size < 0x200 ? max_size : 0x200;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}

// (LARECOMP_AUDIT) one "[audit]" line per (stage, shader hash) for a finished translation that used direction-sensitive
// operations. Translation may run on worker threads: the list of lines already given is under a lock.
static void audit_report(Ctx *c, const uint8_t *blob, size_t max_size, int stage) {
    if (!maxwell_audit || !c->audit || !c->glsl) return;
    uint64_t h = c->info->scf_hash ? c->info->scf_hash : scf_hash_of(blob, max_size, stage);  // (info->scf_hash stays as it was)
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct { uint64_t hash; int stage; } seen[4096];
    static int nseen;
    bool fresh = true;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nseen; i++) if (seen[i].hash == h && seen[i].stage == stage) fresh = false;
    if (fresh && nseen < 4096) { seen[nseen].hash = h; seen[nseen].stage = stage; nseen++; }
    pthread_mutex_unlock(&lock);
    if (!fresh) return;
    static const char *const order[] = {"shfl", "fswz", "fswz-flipy", "gather", "gather-off", "txd", "fragcoord", "fswz-nonfs", "ydir"};
    static const uint32_t bit[] = {AU_SHFL_FS, AU_FSWZ_FS, AU_FSWZ_FLIPY, AU_GATHER, AU_GATHER_OFF, AU_TXD, AU_FRAGCOORD, AU_FSWZ_NONFS, AU_YDIR};
    char list[160] = "";
    for (int k = 0; k < 9; k++)
        if (c->audit & bit[k]) { strcat(list, " "); strcat(list, order[k]); }
    const char *sn = stage == STAGE_COMPUTE ? "cs" : stage == STAGE_VERTEX ? "vs" : stage == STAGE_FRAGMENT ? "fs" :
                     stage == STAGE_GEOMETRY ? "gs" : stage == STAGE_TESS_CTRL ? "tcs" : "tes";
    LOG("[audit] %s %016llx:%s\n", sn, (unsigned long long)h, list);
}

// Translate the body as a structured program. False (with the reason in scf_note): nothing was emitted, the caller
// goes on with the switch loop.
static bool scf_translate(Ctx *c, const uint64_t *code, size_t end, const uint8_t *blob, size_t max_size) {
    ShaderInfo *info = c->info;
    ScfCfg g;
    char why[96];
    // (LARECOMP_SCF_BRX) each BRX whose jump table was read, with its targets
    ScfBrx *brx = NULL;
    uint32_t *tbuf = NULL;
    int nbrx = 0;
    bool brx_want = scf_brx && scf_brx_nonly == 0;
    for (int k = 0; scf_brx && k < scf_brx_nonly; k++) brx_want |= scf_brx_only[k] == info->scf_hash;
    if (brx_want) {
        int cap = 0;
        for (size_t i = 0; i < end; i++)
            if (i % 4 && (code[i] & 0xfff0000000000020ull) == 0xe250000000000000ull) cap++;
        if (cap) {
            brx = calloc((size_t)cap, sizeof *brx);
            tbuf = calloc((size_t)cap * 256, sizeof *tbuf);
        }
        for (size_t i = 0; brx && tbuf && i < end; i++) {
            if (!(i % 4 && (code[i] & 0xfff0000000000020ull) == 0xe250000000000000ull)) continue;
            uint32_t *t = tbuf + (size_t)nbrx * 256;
            int n = brx_targets((const uint8_t *)code, i, end, blob, max_size, t);
            if (n) brx[nbrx++] = (ScfBrx){.at = (uint32_t)i, .n = n, .targets = t};
        }
    }
    bool built = scf_build_cfg_brx(code, end, brx, nbrx, &g, why, sizeof why);
    free(brx);
    free(tbuf);
    if (!built) {
        snprintf(info->scf_note, sizeof info->scf_note, "switch loop kept: %s", why);
        return false;
    }
    ScfDom d;
    bool ok = scf_dominators(&g, &d);
    ScfNode *pool = NULL, *root = ok ? scf_build(&g, &d, &pool) : NULL;
    if (!root) {
        snprintf(info->scf_note, sizeof info->scf_note, "switch loop kept: %s",
                 ok && !d.reducible ? "irreducible branches" : "out of memory");
    } else {
        Emit e = {.c = c, .g = &g, .code = code, .pool = pool};
        e.pass = calloc((size_t)(8 * g.n + 8), 1);
        if (!e.pass) { root = NULL; snprintf(info->scf_note, sizeof info->scf_note, "switch loop kept: out of memory"); }
        else {
            scf_mark(&e, root);
            if (e.jmp_used) sp(&c->body, "  uint jmp_ = 0u;\n");
            int ntests = 0;
            for (int i = 0; i < g.n; i++) ntests += g.b[i].brx_pc != 0;
            if (ntests) sp(&c->body, "  uint brx_t = 0u;\n");
            scf_emit(&e, root);
            free(e.pass);
            int loops = 0;
            for (int i = 0; i < g.n; i++) loops += d.loop_header[i];
            snprintf(info->scf_note, sizeof info->scf_note, "structured (%d blocks, %d loops%s%s%s)", d.nreach, loops,
                     ntests ? ", with BRX" : "", *why ? "; " : "", why);
        }
    }
    free(pool);
    if (ok) scf_dom_free(&d);
    free(g.b);
    return root != NULL;
}

ShaderInfo *maxwell_translate(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key) {
    ShaderInfo *info = calloc(1, sizeof *info);
    info->stage = stage;
    Ctx *c = calloc(1, sizeof *c);
    c->info = info;
    c->key = key;
    c->stage = stage;
    c->ipa_mode = -1;
    c->glsl = key && key->glsl;
    const uint8_t *sph = blob + 0x30;
    const uint8_t *code = blob + 0x80;
    // compute programs have neither the 0x30-byte NVN header nor an SPH: code starts at the blob
    if (stage == STAGE_COMPUTE) code = blob;
    if (stage == STAGE_FRAGMENT) {
        c->omap_target = *(const uint32_t *)(sph + 0x48);
        c->omap_depth = (*(const uint32_t *)(sph + 0x4C) >> 1) & 1;
    }
    // find the end: the last EXIT followed by self-branch padding, or max_size
    size_t n = (max_size - (code - blob)) / 8;
    if (n > 65536) n = 65536;
    size_t end = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t w = ((const uint64_t *)code)[i];
        if (i % 4 == 0) continue;
        if ((w & 0xfff0000000000000ull) == 0xe240000000000000ull && sbits(w, 20, 24) == -8 && end) break;  // bra self
        if (w == 0 && i > 4) break;
        end = i + 1;
    }
    // Local memory (LDL / STL): as large as the program header says the program uses (local memory low + high size,
    // words 1 and 2 of the SPH), and at least what constant addresses reach - rounded up to a power of two (accesses
    // wrap within it). A dynamically indexed array can't live in registers, so a larger one than needed sits in slow
    // scratch memory, cleared for every invocation: the battle lighting shader used 4 words of the 256 it got, and
    // clearing 1 KB per pixel was most of its cost. Compute programs have no SPH: sized only when every access has a
    // constant, non-negative address (upstream LAS Recomp 3aa1c02), else LMEM_WORDS as before;
    // LARECOMP_CS_LMEM=0: always LMEM_WORDS.
    {
        static int cs_lmem = -1;
        if (cs_lmem < 0) cs_lmem = !getenv("LARECOMP_CS_LMEM") || atoi(getenv("LARECOMP_CS_LMEM")) != 0;
        uint32_t sph_need = 0, need = 0;
        bool dyn = false;  // (an address from a register: only the header can bound it)
        bool cs = stage == STAGE_COMPUTE, cs_wrap = false;  // (compute: a negative address wraps to a high one)
        if (!cs) sph_need = (*(const uint32_t *)(sph + 4) & 0xFFFFFF) + (*(const uint32_t *)(sph + 8) & 0xFFFFFF);
        need = sph_need;
        for (size_t i = 0; i < end && (!cs || cs_lmem); i++) {
            uint64_t w = ((const uint64_t *)code)[i];
            if (i % 4 == 0 || ((w & 0xffe8000000000000ull) != 0xef40000000000000ull)) continue;  // LDL / STL
            if (((w >> 8) & 0xFF) != RZ) { dyn = true; continue; }
            if (cs && sbits(w, 20, 24) < 0) cs_wrap = true;
            int64_t off = sbits(w, 20, 24) + 16;
            if (off > 0 && (uint64_t)off > need) need = (uint32_t)off;
        }
        bool sized = !cs ? need > 0 && !(dyn && sph_need == 0) : c->glsl && cs_lmem && need > 0 && !dyn && !cs_wrap;
        unsigned words = sized ? 4 : LMEM_WORDS;
        while (words < LMEM_WORDS && words * 4 < need) words *= 2;
        c->lmem_words = words;
    }
    // collect branch targets (labels)
    uint8_t *label = calloc(end + 4, 1);
    label[1] = 1;
    bool any_branch = false;
    // LARECOMP_BRX_LOG=1 (test): each BRX's jump table (found or why not, entries) and the program's case labels
    static int brx_log = -1;
    if (brx_log < 0) {
        brx_log = getenv("LARECOMP_BRX_LOG") && atoi(getenv("LARECOMP_BRX_LOG"));
        if (brx_log) LOG("[brx] logging BRX jump tables and labels (LARECOMP_BRX_LOG; tables: %s)\n",
                         brx_tables_on() ? "256 back, ending at the next" : "32 back, as before (LARECOMP_BRX_TABLES=0)");
    }
    int nbrx = 0;
    uint64_t brx_hash = 0;
    const char *sname = stage == STAGE_COMPUTE ? "cs" : stage == STAGE_VERTEX ? "vs" : stage == STAGE_FRAGMENT ? "fs" : "other";
    for (size_t i = 0; i < end; i++) {
        if (i % 4 == 0) continue;
        uint64_t w = ((const uint64_t *)code)[i];
        uint32_t pc = (uint32_t)(i * 8);
        bool is_flow = (w & 0xfff0000000000020ull) == 0xe240000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe260000000000000ull ||  // CAL (its return point: below)
                       (w & 0xfff0000000000020ull) == 0xe270000000000000ull ||  // PRET
                       (w & 0xfff0000000000020ull) == 0xe290000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe2a0000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe2b0000000000000ull;
        if (is_flow) {
            int64_t t = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
            if (t >= 0 && (size_t)(t / 8) < end) label[t / 8] = 1;
            any_branch = true;
        }
        if ((w & 0xfff0000000000000ull) == 0xe250000000000000ull) {  // BRX: its jump table's targets, else any instruction
            any_branch = true;
            int ents = 0, back = 0, read = 0;
            const char *why = "MSL", *ends = "-";
            if (!c->glsl || !brx_table_labels(code, i, end, blob, max_size, label, &ents, &why, &back, &ends, &read))
                memset(label, 1, end);
            if (brx_log && c->glsl) {
                if (!nbrx++) brx_hash = scf_hash_of(blob, max_size, stage);
                LOG("[brx] %s %016llx: BRX at %#x: %s%s, %d targets (%d entries, table ends %s)\n", sname,
                    (unsigned long long)brx_hash, pc, why, back > 32 ? " (more than 32 back)" : "", ents, read, ends);
            }
        }
        if ((w & 0xfff8000000000000ull) == 0xf0a8000000000000ull && i + 1 < end) {  // BAR: the next instruction resumes
            size_t j = i + 1;
            if (j % 4 == 0) j++;
            if (j < end) label[j] = 1;
        }
        if ((w & 0xfff8000000000000ull) == 0xf0f8000000000000ull || (w & 0xfff0000000000000ull) == 0xe340000000000000ull ||
            (w & 0xfff0000000000000ull) == 0xe350000000000000ull || (w & 0xfff0000000000000ull) == 0xe320000000000000ull)
            any_branch = true;
        if ((w & 0xfff0000000000020ull) == 0xe260000000000000ull) {  // CAL: RET resumes at the next instruction
            int64_t t = norm_target((int64_t)pc + 8);
            if (t >= 0 && (size_t)(t / 8) < end) label[t / 8] = 1;
        }
        (void)is_branch_target_op;
    }
    if (brx_log && nbrx) {
        size_t nl = 0, ni = 0;
        for (size_t i = 0; i < end; i++) if (i % 4) { ni++; nl += label[i] != 0; }
        LOG("[brx] %s %016llx: %zu case labels of %zu instructions; local memory array (if used) %u words\n", sname,
            (unsigned long long)brx_hash, nl, ni, c->lmem_words);
    }
    // translate
    bool dbg = maxwell_dbg_code && blob == maxwell_dbg_code && stage == STAGE_FRAGMENT;
    static int annotate = -1;
    if (annotate < 0) annotate = getenv("LARECOMP_SAVE_MSL") != NULL;
    bool *st_loop = NULL;  // (LARECOMP_SHADER_STATS) per instruction: inside a backward BRA's range [target, pc]
    if (c->glsl && (maxwell_stats_all || maxwell_stats_nonly)) {
        info->scf_hash = scf_hash_of(blob, max_size, stage);
        c->stats_on = maxwell_stats_all;
        for (int k = 0; k < maxwell_stats_nonly; k++) c->stats_on |= maxwell_stats_only[k] == info->scf_hash;
        if (c->stats_on) {
            st_loop = calloc(end + 4, 1);
            int *diff = calloc(end + 4, sizeof *diff);
            if (st_loop && diff) {
                for (size_t i = 0; i < end; i++) {
                    uint64_t w = ((const uint64_t *)code)[i];
                    if (i % 4 == 0 || (w & 0xfff0000000000020ull) != 0xe240000000000000ull) continue;
                    uint32_t pc = (uint32_t)(i * 8), t = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
                    if (t <= pc && t / 8 < end) { diff[t / 8]++; diff[i + 1]--; }
                }
                int depth = 0;
                for (size_t i = 0; i < end; i++) { depth += diff[i]; st_loop[i] = depth > 0; }
                c->st_loop = st_loop;
                c->st_nloop = end;
            }
            free(diff);
        }
    }
    if (c->glsl && stage == STAGE_FRAGMENT && !info->scf_hash)  // (its hash: the NaN list, the [fp16snap] line)
        info->scf_hash = scf_hash_of(blob, max_size, stage);
    if (maxwell_scf && c->glsl && any_branch && !dbg) {  // structured control flow (scf.h)
        info->scf_hash = scf_hash_of(blob, max_size, stage);
        bool want = maxwell_scf_nonly == 0;
        for (int k = 0; k < maxwell_scf_nonly; k++) want |= maxwell_scf_only[k] == info->scf_hash;
        if (want && scf_translate(c, (const uint64_t *)code, end, blob, max_size)) {
            free(label);
            free(st_loop);
            c->st_loop = NULL;
            if (c->fail) { free(c->body.buf); free(c); return info; }
            audit_report(c, blob, max_size, stage);
            return glsl_finish(c, false, dbg);
        }
        free(c->body.buf);  // (nothing emitted, but keep the switch loop's body clean)
        c->body = (Str){0};
        memset(c->st_insns, 0, sizeof c->st_insns); memset(c->st_cat, 0, sizeof c->st_cat); c->st_branches = 0;
    }
    c->branchy = any_branch;
    c->bar_split = any_branch && c->glsl && stage == STAGE_COMPUTE && !getenv("LARECOMP_NO_BAR_SPLIT");
    for (size_t i = 0; i < end && !c->fail; i++) {
        if (i % 4 == 0) continue;
        uint32_t pc = (uint32_t)(i * 8);
        if (any_branch && label[i]) sp(&c->body, "  case %uu:\n", pc);
        if (annotate) sp(&c->body, "    // pc %x: %016llx\n", pc, (unsigned long long)((const uint64_t *)code)[i]);
        emit_counted(c, ((const uint64_t *)code)[i], pc);
        if (dbg && pc == maxwell_dbg_pc) {
            int rr = maxwell_dbg_reg % 1000, half = maxwell_dbg_reg / 1000;  // +1000: low f16, +2000: high f16
            c->reg_used[rr] = 1;
            if (half) sp(&c->body, c->glsl ? "    dbgv = unpackHalf2x16(r%d)[%d];\n" : "    dbgv = float(as_type<half2>(r%d)[%d]);\n", rr, half - 1);
            else sp(&c->body, "    dbgv = as_type<float>(r%d);\n", rr);
        }
        info->num_insts++;
    }
    free(label);
    free(st_loop);
    c->st_loop = NULL;
    if (c->fail) { free(c->body.buf); free(c); return info; }
    if (c->glsl) {
        audit_report(c, blob, max_size, stage);
        return glsl_finish(c, any_branch, dbg);
    }

    // ---------------------------------------------------------- MSL source
    Str s = {0};
    sp(&s, "#include <metal_stdlib>\nusing namespace metal;\n");
    sp(&s, "static inline uint cbr(constant uint4 *cb, uint off) { return cb[off >> 4][(off >> 2) & 3]; }\n");
    sp(&s, "static inline uint bfe_u(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return 0u; return extract_bits(v, pos, min(len, 32u - pos)); }\n");
    sp(&s, "static inline uint bfe_s(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return (int(v) < 0) ? 0xFFFFFFFFu : 0u; return uint(extract_bits(int(v), pos, min(len, 32u - pos))); }\n");
    sp(&s, "static inline uint bfi(uint ins, uint ctl, uint base) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u || pos >= 32u) return base; return insert_bits(base, ins, pos, min(len, 32u - pos)); }\n");
    sp(&s, "static inline float fswzadd(float a, float b, uint swz, uint lane) { uint m = (swz >> ((lane & 3u) * 2u)) & 3u; float ma = m == 1u ? -1.0f : (m == 3u ? 0.0f : 1.0f); float mb = m == 2u ? -1.0f : 1.0f; return a * ma + b * mb; }\n");
    sp(&s, "static inline uint2 rsc(uint2 c, float4 s) { return (s.x == 1.0f && s.y == 1.0f) ? c : uint2(floor((float2(c) + 0.5f) * s.xy)); }\n");
    sp(&s, "static inline uint2 rscf(uint2 c, float4 s, float2 f) { return (s.x == 1.0f && s.y == 1.0f) ? c : uint2(floor((float2(c) + (s.z == 1.0f ? fract(f) : float2(0.5f))) * s.xy)); }\n");
    sp(&s, "static inline float2 hx(uint v, uint swz) { if (swz == 1u) return float2(as_type<float>(v)); float2 h = float2(as_type<half2>(v)); return swz == 2u ? h.xx : swz == 3u ? h.yy : h; }\n");
    // merges on half2 lanes rather than with integer masks: on an M1 (macOS 15.0.1) the Metal compiler miscompiled
    // (old & 0xFFFF0000u) | lo in Link's body shader - the merged low half read back as a constant 512.0 and Link
    // rendered white. Same bits either way.
    sp(&s, "static inline uint hpack(float2 r, uint merge, uint old) { if (merge == 1u) return as_type<uint>(r.x); half2 o = as_type<half2>(old), n = half2(r); if (merge == 2u) o.x = n.x; else if (merge == 3u) o.y = n.y; else o = n; return as_type<uint>(o); }\n");
    sp(&s, "static inline uint prmt(uint a, uint b, uint sel) { uint r = 0; for (uint i = 0; i < 4; i++) { uint s = (sel >> (i * 4)) & 7u; uint byte = s < 4 ? (a >> (s * 8)) & 0xFFu : (b >> ((s - 4) * 8)) & 0xFFu; r |= byte << (i * 8); } return r; }\n");

    // inputs/outputs
    if (stage == STAGE_VERTEX) {
        sp(&s, "struct VIn {\n");
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            int kind = key ? key->attr_kind[i] : 0;
            sp(&s, "  %s4 a%d [[attribute(%d)]];\n", kind == 1 ? "int" : kind == 2 ? "uint" : "float", i, i);
        }
        sp(&s, "};\n");
        sp(&s, "struct VOut {\n  float4 pos [[position, invariant]];\n");  // depth pre-pass + EQUAL test needs identical positions
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  float4 v%d [[user(locn%d)]];\n", i, i);
        if (info->writes_point_size) sp(&s, "  float psize [[point_size]];\n");
        sp(&s, "};\n");
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "struct FIn {\n  float4 pos [[position]];\n");
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            const char *interp = (c->flat_mask & (1u << i)) ? " [[flat]]" : (c->noperspective_mask & (1u << i)) ? " [[center_no_perspective]]" : "";
            sp(&s, "  float4 v%d [[user(locn%d)]]%s;\n", i, i, interp);
        }
        sp(&s, "};\n");
        sp(&s, "struct FOut {\n");
        for (int rt = 0; rt < 8; rt++) {
            if (!((c->omap_target >> (rt * 4)) & 0xF)) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            sp(&s, "  %s4 c%d [[color(%d)]];\n", kind == 1 ? "int" : kind == 2 ? "uint" : "float", rt, rt);
        }
        if (c->omap_depth) { sp(&s, "  float depth [[depth(any)]];\n"); info->writes_depth = true; }
        sp(&s, "};\n");
    }

    // entry point
    Str args = {0};
    for (int i = 0; i < 18; i++)
        if (info->cbuf_mask & (1u << i)) sp(&args, ", constant uint4 *cb%d [[buffer(%d)]]", i, i);
    if (info->uses_gmem) {
        if (info->cbuf_mask & (1u << GMEM_BUFFER_INDEX)) {
            free(args.buf);
            args = (Str){0};  // (was a use after free + double free of args.buf)
            fail(c, "cbuf %d clashes with gmem", GMEM_BUFFER_INDEX);
        }
        sp(&args, ", device uchar *gmem [[buffer(%d)]]", GMEM_BUFFER_INDEX);
    }
    if (c->uses_rscale && stage != STAGE_VERTEX) {
        sp(&args, ", constant float4 *rscale [[buffer(18)]]");
        info->uses_rscale = true;
    }
    // Runtime highlight (e.g. golden unchecked pots): fragment shaders writing a float color target 0 get a
    // per-draw tint, float4 [0] = colour.rgb + strength, [1] = added glow.rgb (strength 0 = untouched).
    bool tint = stage == STAGE_FRAGMENT && !dbg && (c->omap_target & 0x7) == 0x7 && (!key || key->rt_kind[0] == 0);
    if (tint) {
        sp(&args, ", constant float4 *ltint [[buffer(19)]]");
        info->uses_tint = true;
    }
    for (int i = 0; i < info->ntex; i++) {
        ShaderTexture *t = &info->tex[i];
        const char *tn = tex_type_name(t->type);
        if (t->shadow) sp(&args, ", depth%s<float> t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", tn, i, i, i, i);
        else sp(&args, ", texture%s<float> t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", tn, i, i, i, i);
    }
    if (stage == STAGE_VERTEX) {
        sp(&s, "vertex VOut main0(VIn in [[stage_in]], uint vid [[vertex_id]], uint iid [[instance_id]]%s%s) {\n",
           (maxwell_dbg_vs && blob == maxwell_dbg_vs) ? ", device float4 *dbgout [[buffer(29)]]" : "",
           args.buf ? args.buf : "");
        sp(&s, "  VOut out = {};\n  out.pos = float4(0, 0, 0, 1);\n");
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  out.v%d = float4(0, 0, 0, 1);\n", i);
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "fragment FOut main0(FIn in [[stage_in]], bool front_facing [[front_facing]]%s%s) {\n",
           c->uses_lane ? ", uint lane [[thread_index_in_simdgroup]]" : "", args.buf ? args.buf : "");
    } else {
        sp(&s, "kernel void main0(uint3 tid [[thread_position_in_threadgroup]], uint3 ctaid [[threadgroup_position_in_grid]]%s) {\n",
           args.buf ? args.buf : "");
    }
    free(args.buf);
    for (int i = 0; i < 256; i++)
        if (c->reg_used[i]) sp(&s, "  uint r%d = 0;\n", i);
    for (int i = 0; i < 7; i++)
        if (c->pred_used[i]) sp(&s, "  bool p%d = false;\n", i);
    if (c->uses_cc) sp(&s, "  uint cc = 0; bool ccz = false, ccs = false;\n");
    if (c->uses_local) sp(&s, "  uint lmem[%u] = {};\n", c->lmem_words);
    if (dbg) sp(&s, maxwell_dbg_pc == 0xffffffffu ? "  float dbgv = 1.0f;\n" : "  float dbgv = -1.0f;\n");
    if (any_branch) {
        sp(&s, "  uint pc = 8u; uint ssy[16]; uint ssy_n = 0; uint pbk[16]; uint pbk_n = 0; uint pcnt[16]; uint pcnt_n = 0;%s\n", c->uses_cal ? " uint cal[16]; uint cal_n = 0;" : "");
        sp(&s, "  bool exit_now = false;\n");
        sp(&s, "  for (uint guard = 0; guard < 100000u; guard++) {\n  switch (pc) {\n");
        sp(&s, "%s", c->body.buf ? c->body.buf : "");
        sp(&s, "    exit_now = true; break;\n  default: exit_now = true; break;\n  }\n  if (exit_now) break;\n  }\n");
    } else {
        sp(&s, "  do {\n%s  } while (false);\n", c->body.buf ? c->body.buf : "");
    }
    if (stage == STAGE_VERTEX) {
        if (key && key->flip_y) sp(&s, "  out.pos.y = -out.pos.y;\n");
        if (key && key->flip_x) sp(&s, "  out.pos.x = -out.pos.x;\n");
        if (key && key->depth_minus_one) sp(&s, "  out.pos.z = (out.pos.z + out.pos.w) * 0.5f;\n");
        if (maxwell_dbg_vs && blob == maxwell_dbg_vs) sp(&s, "  if (iid < 64u && vid < 8u) { dbgout[iid * 8u + vid] = out.pos; dbgout[512u + iid * 8u + vid] = %s; }\n", (c->out_attr_mask & 2u) ? "out.v1" : "float4(0)");
        sp(&s, "  return out;\n}\n");
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "  FOut o;\n");
        int r = 0;
        for (int rt = 0; rt < 8; rt++) {
            uint32_t m = (c->omap_target >> (rt * 4)) & 0xF;
            if (!m) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            for (int comp = 0; comp < 4; comp++) {
                if (!(m & (1u << comp))) continue;
                if (dbg) {
                    sp(&s, comp == 3 ? "  o.c%d[%d] = 1.0f;\n" : "  o.c%d[%d] = dbgv;\n", rt, comp);
                } else if (r < 256 && c->reg_used[r]) {
                    if (kind == 0) sp(&s, "  o.c%d[%d] = as_type<float>(r%d);\n", rt, comp, r);
                    else sp(&s, "  o.c%d[%d] = r%d;\n", rt, comp, r);
                } else {
                    sp(&s, "  o.c%d[%d] = 0;\n", rt, comp);
                }
                r++;
            }
        }
        if (tint)
            sp(&s, "  if (ltint[0].w > 0.0f) { float3 g = o.c0.rgb; float l = dot(g, float3(0.299f, 0.587f, 0.114f));\n"
                   "    o.c0.rgb = mix(g, ltint[0].rgb * pow(l, ltint[1].w) + ltint[1].rgb * l, ltint[0].w); }\n");
        if (c->omap_depth) {
            if (c->reg_used[r + 1]) sp(&s, "  o.depth = as_type<float>(r%d);\n", r + 1);
            else sp(&s, "  o.depth = in.pos.z;\n");
        }
        sp(&s, "  return o;\n}\n");
    } else {
        sp(&s, "  return;\n}\n");
    }
    info->msl = s.buf;
    info->attr_mask = c->in_attr_mask;
    info->out_mask = stage == STAGE_FRAGMENT ? c->omap_target : c->out_attr_mask;
    free(c->body.buf);
    free(c);
    return info;
}

static size_t input_size(const uint8_t *blob, size_t max_size, int stage, bool brx_ok, size_t *end_out) {
    const uint8_t *code = stage == STAGE_COMPUTE ? blob : blob + 0x80;
    size_t n = (max_size - (size_t)(code - blob)) / 8;
    if (n > 65536) n = 65536;
    size_t end = 0;
    for (size_t i = 0; i < n; i++) {  // (the same end as maxwell_translate's)
        uint64_t w = ((const uint64_t *)code)[i];
        if (i % 4 == 0) continue;
        if ((w & 0xfff0000000000000ull) == 0xe240000000000000ull && sbits(w, 20, 24) == -8 && end) break;
        if (w == 0 && i > 4) break;
        end = i + 1;
    }
    if (end_out) *end_out = end;
    for (size_t i = 0; i < end && !brx_ok; i++)  // BRX: its jump table sits in the constants after the code
        if (i % 4 && (((const uint64_t *)code)[i] & 0xfff0000000000000ull) == 0xe250000000000000ull) return 0;
    size_t words = (end + 3) & ~(size_t)3;  // (whole bundles: their scheduling words too)
    if (words > n) words = n;
    return (size_t)(code - blob) + words * 8;
}
size_t maxwell_input_size(const uint8_t *blob, size_t max_size, int stage) { return input_size(blob, max_size, stage, false, NULL); }

size_t maxwell_brx_input(const uint8_t *blob, size_t max_size, int stage, uint64_t *h) {
    size_t end = 0, n = input_size(blob, max_size, stage, true, &end);  // (end: as maxwell_translate finds it)
    if (!n) return 0;
    const uint8_t *code = stage == STAGE_COMPUTE ? blob : blob + 0x80;
    uint64_t x = 0xcbf29ce484222325ull ^ (uint64_t)max_size;  // (where the constants start: whether tables are read at all)
    x *= 0x100000001B3ull;
    for (size_t i = 0; i < end; i++) {
        if (i % 4 == 0 || (((const uint64_t *)code)[i] & 0xfff0000000000000ull) != 0xe250000000000000ull) continue;
        int64_t table = brx_table_offset(code, i, end, max_size, NULL, NULL);
        x = (x ^ (uint64_t)i ^ (uint64_t)(table + 1) << 32) * 0x100000001B3ull;
        if (table < 0) continue;
        const uint8_t *tab = blob + max_size + table;
        int64_t imm = sbits(((const uint64_t *)code)[i], 20, 24);
        int64_t limit = brx_table_limit(code, i, end, max_size, table);
        for (int k = 0; k < (limit - table) / 4 && k < 256; k++) {  // (the entries the translator reads, the one ending the table too)
            for (int b = 0; b < 4; b++) { x ^= tab[4 * k + b]; x *= 0x100000001B3ull; }
            if (brx_entry(tab, k, i, imm, end) < 0) break;
        }
    }
    *h = x;
    return n;
}

void maxwell_free(ShaderInfo *s) {
    if (!s) return;
    free(s->msl);
    free(s);
}

void maxwell_disassemble(const uint8_t *code, size_t max_size, int stage, void *file) {
    (void)code; (void)max_size; (void)stage; (void)file;
}
