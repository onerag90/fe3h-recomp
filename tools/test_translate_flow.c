// Control-flow regression test for the Maxwell shader translator (runtime/nvn/maxwell/translate.c).
//
// Each case is a small fragment shader whose result depends on a branch. It is translated in one mode (MSL, GLSL with
// the pc state machine, or GLSL structured: scf.h), the body of its main function is written into a C++ file with
// stand-ins for the few built-ins it uses, compiled and run on the CPU with several constant buffer values, and R0
// (colour target 0's red) is compared with what the shader should give. tools/test_translate_flow.sh drives it, once
// per mode (the translator reads its switches once per process).
//
// "branch-phi" is the test shader from circerio/XC2-Recomp-Contributions (translator/branch-phi, MIT): a predicated SYNC
// that skips an assignment inside an SSY region. Re-encoded from the instruction list in their make_repro.py by
// upstream LAS Recomp (a290d8e, MIT); it contains no game data. The BRX cases are ours: a jump table in the program's
// constants (cb1) read by an LDC shortly before the BRX, far before it (more than 32 instructions), and two tables back
// to back - the shapes brx_table_offset / brx_table_limit read. Besides R0, they check how many case labels the state
// machine got: the table's targets only, not one per instruction.
//
// Mode "brx" is "structured" with LARECOMP_SCF_BRX (scf_brx): the BRX cases must come out structured, not as the state
// machine.
//
// Mode "dup" is "brx" with LARECOMP_SCF_DUP (scf_dup): code reached with different flow stacks is copied, so the
// subroutine called from two places must come out structured too.
//
// usage: test_translate_flow msl|glsl|structured|brx|dup <out.cpp>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/maxwell/scf.h"
#include "../runtime/nvn/maxwell/shader.h"

extern bool maxwell_scf;

#define ONE 0x3f800000u
#define NOP 0x50b0000000070f00ull
#define RZ 255
#define PT 7

static uint64_t mov32i_p(int rd, uint32_t v, int pred, bool neg) {
    return 0x010ull << 52 | (uint64_t)v << 20 | (neg ? 1ull << 19 : 0) | (uint64_t)pred << 16 | 0xfull << 12 | (uint64_t)rd;
}
static uint64_t mov32i(int rd, uint32_t v) { return mov32i_p(rd, v, PT, false); }
// FSETP.LE.AND Pd, PT, Ra, c[slot][word], PT
static uint64_t fsetp_le_c(int pd, int ra, int slot, int word) {
    return 0x4bbull << 52 | 3ull << 48 | 7ull << 39 | (uint64_t)slot << 34 | (uint64_t)word << 20 | 7ull << 16 | (uint64_t)ra << 8 |
           (uint64_t)pd << 3 | 7;
}
static uint64_t ssy(uint32_t at, uint32_t target) { return 0xe29ull << 52 | (uint64_t)((target - at - 8) & 0xffffff) << 20 | 7ull << 16; }
static uint64_t sync_(int pred, bool neg) { return 0x1e1full << 51 | (neg ? 1ull << 19 : 0) | (uint64_t)pred << 16 | 0xf; }
static uint64_t bra(uint32_t at, uint32_t target, int pred, bool neg) {
    return 0xe24ull << 52 | (uint64_t)((target - at - 8) & 0xffffff) << 20 | (neg ? 1ull << 19 : 0) | (uint64_t)pred << 16 | 0xf;
}
static uint64_t exit_(void) { return 0xe30ull << 52 | 7ull << 16 | 0xf; }
static uint64_t cal(uint32_t at, uint32_t target) { return 0xe26ull << 52 | (uint64_t)((target - at - 8) & 0xffffff) << 20 | 7ull << 16 | 0xf; }
static uint64_t ret_(void) { return 0xe32ull << 52 | 7ull << 16 | 0xf; }
// LDC.32 Rd, c[0x1][Ra + off]
static uint64_t ldc1(int rd, int ra, uint32_t off) {
    return 0xef90ull << 48 | 4ull << 48 | 1ull << 36 | 7ull << 16 | (uint64_t)(off & 0xffff) << 20 | (uint64_t)ra << 8 | (uint64_t)rd;
}
// BAR.SYNC 0 (unpredicated: PT; pred 0..6 for @Pn)
static uint64_t bar_(int pred) { return 0xf0a81b8000000000ull | (uint64_t)pred << 16; }
// BRX Ra, imm (relative: pc + 8 + Ra + imm)
static uint64_t brx(int ra, int32_t imm) { return 0xe25ull << 52 | (uint64_t)(imm & 0xffffff) << 20 | (uint64_t)ra << 8 | 7ull << 16 | 0xf; }

#define WORDS 8448  // (up to 0x10800 bytes of code: the program over 64 KB)
typedef struct {
    const char *name;
    uint64_t code[WORDS];  // from code address 0; scheduling words (0x00, 0x20, ...) are 0, gaps NOP
    bool used[WORDS];
    uint32_t cb1[16];      // the program's constants (cb1), right after the code
    int ncb1;
    int max_labels;        // the state machine's case labels may not be more (0: not checked)
    bool dup;              // structured only with scf_dup (mode "dup")
} Case;

static void put(Case *c, uint32_t at, uint64_t w) { c->code[at / 8] = w, c->used[at / 8] = true; }
// the next instruction slot at or after `at` (skipping scheduling words)
static uint32_t slot(uint32_t at) { return (at / 8) % 4 == 0 ? at + 8 : at; }
static uint32_t next(uint32_t at) { return slot(at + 8); }

// R0..R3 = 0, 0, 0, 1; P0 = 0 <= c[3][0]; then the case's branch; R0 should end as c[3][0] >= 0 ? 1.0 : 0.0
static void prologue(Case *c) {
    put(c, 0x08, mov32i(0, 0));
    put(c, 0x10, mov32i(1, 0));
    put(c, 0x18, mov32i(2, 0));
    put(c, 0x28, mov32i(3, ONE));
    put(c, 0x30, fsetp_le_c(0, RZ, 3, 0));
}

// A switch on P0 through a jump table: R5 = P0 ? 0 : 4; LDC R4, c[1][R5 + table]; (filler); BRX R4; the entries lead
// to R0 = 1.0 and R0 = 0. `filler` instructions between the LDC and the BRX (more than 32: the table is "far").
static uint32_t brx_switch(Case *c, uint32_t at, uint32_t table, int filler, uint32_t *brx_at, uint32_t *t_one, uint32_t *t_zero,
                           uint32_t end) {
    put(c, at = slot(at), mov32i_p(5, 0, 0, false));
    put(c, at = next(at), mov32i_p(5, 4, 0, true));
    put(c, at = next(at), ldc1(4, 5, table));
    for (int k = 0; k < filler; k++) put(c, at = next(at), mov32i(6, (uint32_t)k));
    put(c, at = next(at), brx(4, 0));
    *brx_at = at;
    put(c, at = next(at), mov32i(0, ONE));
    *t_one = at;
    at = next(at);
    put(c, at, bra(at, end, PT, false));
    put(c, at = next(at), mov32i(0, 0));
    *t_zero = at;
    at = next(at);
    put(c, at, bra(at, end, PT, false));
    return next(at);
}

static int cases(Case *cs) {
    int n = 0;
    {   // SSY L; @!P0 SYNC; MOV32I R0, 1.0; SYNC; L: EXIT
        Case *c = &cs[n++];
        *c = (Case){.name = "branch-phi (XC2 repro): @!P0 SYNC skips R0 = 1.0"};
        prologue(c);
        put(c, 0x38, ssy(0x38, 0x68));
        put(c, 0x48, sync_(0, true));
        put(c, 0x50, mov32i(0, ONE));
        put(c, 0x58, sync_(7, false));
        put(c, 0x68, exit_());
        put(c, 0x70, bra(0x70, 0x70, 7, false));
    }
    {   // the same with plain branches: @!P0 BRA L; MOV32I R0, 1.0; BRA L; L: EXIT
        Case *c = &cs[n++];
        *c = (Case){.name = "@!P0 BRA skips R0 = 1.0, then BRA to the same target"};
        prologue(c);
        put(c, 0x38, bra(0x38, 0x68, 0, true));
        put(c, 0x48, mov32i(0, ONE));
        put(c, 0x50, bra(0x50, 0x68, 7, false));
        put(c, 0x68, exit_());
        put(c, 0x70, bra(0x70, 0x70, 7, false));
    }
    // BRX cases: the program ends at END (EXIT, then a branch to itself); entry e of the table is t - (BRX pc + 8)
    for (int far = 0; far < 2; far++) {
        Case *c = &cs[n++];
        *c = (Case){.name = far ? "BRX, table loaded 40 instructions before" : "BRX, table loaded just before"};
        prologue(c);
        const uint32_t END = 0x3c8;
        uint32_t b, one, zero;
        brx_switch(c, 0x38, 0, far ? 40 : 0, &b, &one, &zero, END);
        put(c, END, exit_());
        put(c, next(END), bra(next(END), next(END), PT, false));  // (the program's end: a branch to itself)
        c->cb1[0] = one - (b + 8), c->cb1[1] = zero - (b + 8), c->ncb1 = 2;
        c->max_labels = 4;  // (8, the two targets, END and the default)
    }
    {   // a program over 64 KB of code (FE3H's large battle-effect compute shaders): its constants start past 0x10000
        Case *c = &cs[n++];
        *c = (Case){.name = "BRX in a program over 64 KB"};
        prologue(c);
        const uint32_t END = 0x10408;
        uint32_t b, one, zero;
        brx_switch(c, 0x38, 0, 0, &b, &one, &zero, END);
        put(c, END, exit_());
        put(c, next(END), bra(next(END), next(END), PT, false));
        c->cb1[0] = one - (b + 8), c->cb1[1] = zero - (b + 8), c->ncb1 = 2;
        c->max_labels = 4;
    }
    {   // two switches with their tables back to back: the first table ends where the second starts
        Case *c = &cs[n++];
        *c = (Case){.name = "two BRX, tables back to back"};
        prologue(c);
        const uint32_t END = 0x3c8;
        uint32_t b1, one1, zero1, b2, one2, zero2;
        uint32_t at = brx_switch(c, 0x38, 0, 0, &b1, &one1, &zero1, 0x208);
        (void)at;
        brx_switch(c, 0x208, 8, 0, &b2, &one2, &zero2, END);
        put(c, END, exit_());
        put(c, next(END), bra(next(END), next(END), PT, false));
        c->cb1[0] = one1 - (b1 + 8), c->cb1[1] = zero1 - (b1 + 8);
        c->cb1[2] = one2 - (b2 + 8), c->cb1[3] = zero2 - (b2 + 8), c->ncb1 = 4;
        c->max_labels = 7;
    }
    {   // a subroutine called from two places (its RET goes back to each): BRA M; S: @P0 MOV32I R0, 1.0; RET;
        // M: CAL S; @P0 BRA L; MOV32I R0, 0; L: CAL S; EXIT. Structured only with scf_dup (each call gets its copy)
        Case *c = &cs[n++];
        *c = (Case){.name = "a subroutine called from two places"};
        prologue(c);
        const uint32_t S = 0x48, M = 0x68, L = 0x88;
        put(c, 0x38, bra(0x38, M, 7, false));
        put(c, S, mov32i_p(0, ONE, 0, false));
        put(c, 0x50, ret_());
        put(c, M, cal(M, S));
        put(c, 0x70, bra(0x70, L, 0, false));
        put(c, 0x78, mov32i(0, 0));
        put(c, L, cal(L, S));
        put(c, 0x90, exit_());
        put(c, 0x98, bra(0x98, 0x98, 7, false));
        c->dup = true;
    }
    {   // a predicated BRX: @P0 BRX R4 (its table: R0 = 1.0), else it falls through to R0 = 0
        Case *c = &cs[n++];
        *c = (Case){.name = "@P0 BRX, else the next instruction"};
        prologue(c);
        const uint32_t END = 0x3c8;
        uint32_t at = 0x38;
        put(c, at, mov32i(5, 0));
        put(c, at = next(at), ldc1(4, 5, 0));
        uint32_t b = at = next(at);
        put(c, b, brx(4, 0) & ~(7ull << 16));  // (@P0)
        put(c, at = next(at), mov32i(0, 0));
        at = next(at);
        put(c, at, bra(at, END, PT, false));
        uint32_t one = at = next(at);
        put(c, one, mov32i(0, ONE));
        at = next(at);
        put(c, at, bra(at, END, PT, false));
        put(c, END, exit_());
        put(c, next(END), bra(next(END), next(END), PT, false));
        c->cb1[0] = one - (b + 8), c->ncb1 = 1;
        c->max_labels = 5;  // (8, the target, the fall-through, END and the default)
    }
    return n;
}

// The shader blob: the 0x30-byte prefix our translator expects, the 0x50-byte program header (fragment, colour target 0
// written from R0..R3), the code, then the program's constants (cb1). Returns the constants' offset (max_size).
static size_t blob(const Case *c, uint8_t *out, size_t cap) {
    memset(out, 0, cap);
    uint32_t h[20] = {0};
    h[0] = 2 | 3 << 5 | 5 << 10 | 3 << 17;
    h[18] = 0xf;
    memcpy(out + 0x30, h, sizeof h);
    int last = 0;
    for (int i = 0; i < WORDS; i++) if (c->used[i]) last = i;
    int words = (last + 4) & ~3;
    for (int i = 0; i < words; i++) {
        uint64_t w = c->used[i] ? c->code[i] : i % 4 == 0 ? 0 : NOP;
        memcpy(out + 0x80 + i * 8, &w, 8);
    }
    size_t cst = 0x80 + (size_t)words * 8;
    memcpy(out + cst, c->cb1, sizeof c->cb1);
    return cst;
}

static const char prelude[] =
    "#include <cstdint>\n#include <cstdio>\n#include <cstring>\n"
    "typedef uint32_t uint;\n"
    "template <class T, class U> static T as_type(U u) { static_assert(sizeof(T) == sizeof(U), \"size\"); T t; memcpy(&t, &u, sizeof t); return t; }\n"
    "static float as_f(uint u) { return as_type<float>(u); }\n"
    "static float uintBitsToFloat(uint u) { return as_type<float>(u); }\n"
    "static uint floatBitsToUint(float f) { return as_type<uint>(f); }\n"
    "struct u4 { uint v[4]; uint operator[](int i) const { return v[i]; } };\n"
    "static u4 cb3[1];\n"
    "static uint cbr(const uint *b, uint off) { return b[(off >> 2) & 15u]; }  // (cb1: the program's constants)\n"
    "static int fails;\n"
    "static void check(const char *name, float c, uint got, uint want) {\n"
    "    if (got != want) { printf(\"FAIL %s, c[3][0] = %g: R0 = 0x%08x, want 0x%08x\\n\", name, c, got, want); fails++; }\n"
    "}\n";

// Barriers in the branch graph (scf_bar, LARECOMP_SCF_BAR=1): a BAR where the lanes are together is an instruction and
// the program is structured; one under a pending SSY or with a predicate isn't (the switch loop stays). These programs
// aren't run - fragment shaders have no barrier.
static int bar_cfg_tests(void) {
    int bad = 0;
    for (int t = 0; t < 4; t++) {
        static uint64_t w[16];
        memset(w, 0, sizeof w);
        // 0x08 FSETP P0; 0x10 SSY 0x48 (t 1) / NOP; 0x18 @P0 BRA 0x28; 0x28 MOV R0; 0x30 (or after SYNC) BAR; ...
        w[1] = fsetp_le_c(0, RZ, 3, 0);
        w[2] = t == 1 ? ssy(0x10, 0x48) : NOP;
        w[3] = bra(0x18, 0x30, 0, false);
        w[5] = mov32i(0, ONE);
        w[6] = t == 1 ? bar_(PT) : t == 2 ? bar_(0) : bar_(PT);  // t 1: under the SSY; t 2: @P0 BAR
        w[7] = t == 1 ? sync_(PT, false) : NOP;
        w[9] = exit_();
        if (t == 3) w[6] = NOP, w[9] = bar_(PT), w[10] = exit_();  // after everything joined, just before EXIT
        static const char *const name[4] = {"BAR after a join", "BAR under an SSY", "predicated BAR", "BAR before EXIT"};
        static const bool want[4] = {true, false, false, true};
        for (int on = 0; on < 2; on++) {
            scf_bar = on;
            ScfCfg g;
            char why[96];
            bool ok = scf_build_cfg(w, 11, &g, why, sizeof why);
            if (ok) free(g.b);
            bool expect = on && want[t];
            if (ok != expect) {
                printf("FAIL %s, scf_bar %d: %s, %s expected (%s)\n", name[t], on, ok ? "structured" : "not structured",
                       expect ? "structured" : "not", ok ? "" : why);
                bad++;
            } else {
                printf("ok   %s, scf_bar %d: %s%s%s\n", name[t], on, ok ? "structured" : "not structured (", ok ? "" : why, ok ? "" : ")");
            }
        }
    }
    scf_bar = false;
    return bad;
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s msl|glsl|structured|brx|dup <out.cpp>\n", argv[0]); return 2; }
    const char *mode = argv[1];
    bool glsl = strcmp(mode, "msl") != 0;
    bool structured = !strcmp(mode, "structured") || !strcmp(mode, "brx") || !strcmp(mode, "dup");
    maxwell_scf = structured;
    scf_brx = !strcmp(mode, "brx") || !strcmp(mode, "dup");
    scf_dup = !strcmp(mode, "dup");
    FILE *o = fopen(argv[2], "w");
    if (!o) { perror(argv[2]); return 2; }
    fputs(prelude, o);
    static Case cs[8];
    int n = cases(cs), bad = structured && !scf_brx ? bar_cfg_tests() : 0;
    for (int i = 0; i < n; i++) {
        static uint8_t b[0x80 + WORDS * 8 + 0x1000];  // (constants: a table is read up to 1 KB)
        size_t cst = blob(&cs[i], b, sizeof b);
        ShaderKey key = {0};
        key.glsl = glsl;
        ShaderInfo *s = maxwell_translate(b, cst, STAGE_FRAGMENT, &key);
        const char *start = !s->msl ? NULL : glsl ? strstr(s->msl, "void main() {\n") : strstr(s->msl, " main0(");
        start = start ? strstr(start, "{\n") : NULL;
        const char *end = start ? strstr(start, glsl ? "  c0[0] =" : "  FOut o;") : NULL;
        if (!end) {
            printf("FAIL %s (%s): translation: %s\n", cs[i].name, mode, s->msl ? "unexpected layout" : s->error);
            if (s->msl && getenv("FLOW_DUMP")) fputs(s->msl, stdout);
            bad++;
            maxwell_free(s);
            continue;
        }
        if (getenv("FLOW_DUMP")) printf("==== %s (%s)\n%.*s\n", cs[i].name, mode, (int)(end - start), start);
        if (getenv("FLOW_DUMP")) printf("     note: %s\n", s->scf_note);
        if (glsl && cs[i].max_labels) {  // (the state machine: one case per label)
            int labels = 0;
            for (const char *p = start; (p = strstr(p, "case ")) && p < end; p++) labels++;
            bool sm = strstr(start, "switch (pc)") != NULL;
            if (sm && (scf_brx && (cs[i].max_labels || scf_dup))) {
                printf("FAIL %s (%s): state machine, structured expected (%s)\n", cs[i].name, mode, s->scf_note);
                bad++;
            } else if (sm && labels > cs[i].max_labels) {
                printf("FAIL %s (%s): %d case labels, at most %d expected (the table wasn't read)\n", cs[i].name, mode, labels,
                       cs[i].max_labels);
                bad++;
            } else {
                printf("ok   %s (%s): %s, %d case labels\n", cs[i].name, mode, sm ? "state machine" : "structured", labels);
            }
        }
        fprintf(o, "static const uint cbd%d[16] = {", i);
        for (int k = 0; k < 16; k++) fprintf(o, "%s0x%xu", k ? ", " : "", cs[i].cb1[k]);
        fprintf(o, "};\nstatic uint case%d(float c) {\n  const uint *cb1 = cbd%d; (void)cb1;\n  %.*s  return r0;\n}\n}\n", i, i,
                (int)(end - start), start);
        maxwell_free(s);
    }
    fprintf(o, "int main() {\n    static const float cs[] = {1.0f, 0.0f, -0.5f, -8.0f};\n    for (float c : cs) {\n"
               "        cb3[0].v[0] = as_type<uint>(c);\n        uint want = c >= 0.0f ? 0x3f800000u : 0u;\n");
    for (int i = 0; i < n; i++) fprintf(o, "        check(\"%s (%s)\", c, case%d(c), want);\n", cs[i].name, mode, i);
    fprintf(o, "    }\n    printf(\"%s: %d cases x 4 values, %%d failures\\n\", fails);\n    return fails != 0;\n}\n", mode, n);
    fclose(o);
    if (!strcmp(mode, "glsl")) {
        static uint8_t b[0x80 + WORDS * 8 + 0x1000];
        size_t cst = blob(&cs[0], b, sizeof b);
        int saved = maxwell_glsl_hw_h2f;
        ShaderKey k = {.glsl = 1};
        static const struct { int mode, stage; bool want_hw; const char *label; } h2f_cases[] = {
            {MAXWELL_H2F_SOFT, STAGE_VERTEX, false, "soft/vs"},
            {MAXWELL_H2F_SOFT, STAGE_FRAGMENT, false, "soft/fs"},
            {MAXWELL_H2F_SOFT, STAGE_COMPUTE, false, "soft/cs"},
            {MAXWELL_H2F_FSCS, STAGE_VERTEX, false, "fscs/vs"},
            {MAXWELL_H2F_FSCS, STAGE_FRAGMENT, true, "fscs/fs"},
            {MAXWELL_H2F_FSCS, STAGE_COMPUTE, true, "fscs/cs"},
            {MAXWELL_H2F_HW, STAGE_VERTEX, true, "hw/vs"},
            {MAXWELL_H2F_HW, STAGE_FRAGMENT, true, "hw/fs"},
            {MAXWELL_H2F_HW, STAGE_COMPUTE, true, "hw/cs"},
        };
        int h2f_bad = 0;
        for (size_t i = 0; i < sizeof h2f_cases / sizeof h2f_cases[0]; i++) {
            maxwell_glsl_hw_h2f = h2f_cases[i].mode;
            const uint8_t *src = h2f_cases[i].stage == STAGE_COMPUTE ? b + 0x80 : b;
            size_t sz = h2f_cases[i].stage == STAGE_COMPUTE ? cst - 0x80 : cst;
            ShaderInfo *si = maxwell_translate(src, sz, h2f_cases[i].stage, &k);
            bool ok;
            if (h2f_cases[i].want_hw) {
                ok = si->msl && strstr(si->msl, "float h2f(uint h) { return unpackHalf2x16(h).x; }") &&
                     strstr(si->msl, "vec2 unpack_h2(uint v) { return unpackHalf2x16(v); }") &&
                     !strstr(si->msl, "0x38000000u");
            } else {
                ok = si->msl && strstr(si->msl, "float h2f(uint h) { uint m =") &&
                     strstr(si->msl, "vec2 unpack_h2(uint v) { return vec2(h2f(") &&
                     !strstr(si->msl, "unpackHalf2x16");
            }
            if (!ok) {
                printf("FAIL h2f (glsl %s): GLSL mismatch (%s)\n", h2f_cases[i].label, si->msl ? "prelude" : si->error);
                h2f_bad++;
                bad++;
            }
            maxwell_free(si);
        }
        if (!h2f_bad) printf("ok   h2f (glsl): soft, fscs, and hw modes verified across vs/fs/cs\n");
        maxwell_glsl_hw_h2f = saved;
    }
    return bad != 0;
}
