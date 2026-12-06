// Branch graph of a Maxwell program for structured control flow (scf.h, step 1).
//
// The translator's switch loop runs the flow instructions with small per-invocation stacks: SSY / PBK / PCNT push a
// target, SYNC and BRK pop one and jump there, CONT jumps to the top PCNT entry without popping, CAL pushes its return
// point and jumps, PRET pushes, RET pops and jumps (exits when empty). For a structured program every such jump needs
// a fixed target, so the stacks are followed statically through the program: each instruction gets the stack contents
// it is reached with, and a program reaching some instruction with two different contents isn't handled (the caller
// keeps the switch loop) - unless scf_dup: then the graph's nodes are (instruction, contents) pairs and such code is
// copied, once per contents (a subroutine: once per caller). The pushes then translate to nothing and SYNC / BRK /
// CONT / RET become plain jumps. Jumps past the program's end end the shader (they used to be taken as instructions
// past the end of the per-instruction arrays).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "scf.h"

#define STK 16  // the switch loop's stack size (deeper isn't handled)

bool scf_bar;
bool scf_brx;
bool scf_dup;
uint64_t scf_brx_only[16];
int scf_brx_nonly;

typedef enum {
    OP_PLAIN,  // not a flow instruction (or one that never runs)
    OP_BRA, OP_SSY, OP_PBK, OP_PCNT, OP_PRET, OP_CAL, OP_SYNC, OP_BRK, OP_CONT, OP_RET, OP_EXIT,
    OP_BRX,    // (scf_brx) an indirect jump whose targets the translator read from its jump table
    OP_BAR,    // (scf_bar) a barrier, translated as an instruction where every lane gets to it together
    OP_UNSUPPORTED,
} Op;

typedef struct { uint8_t n[4]; uint32_t v[4][STK]; } Stacks;  // [0] ssy, [1] pbk, [2] pcnt, [3] cal

static int64_t sbits(uint64_t w, int lo, int n) {
    uint64_t v = (w >> lo) & ((1ull << n) - 1);
    return (int64_t)(v << (64 - n)) >> (64 - n);
}

static uint32_t norm(int64_t t) {  // (as translate.c norm_target: a target on a scheduling word means the next one)
    if (t >= 0 && ((t / 8) % 4) == 0) t += 8;
    return (uint32_t)t;
}

static Op decode(uint64_t w, uint32_t pc, uint32_t *target, int *pred, bool *neg) {
    uint64_t t12 = w & 0xfff0000000000000ull;
    bool cc = w & 0x20;  // (the condition-code forms aren't flow the translator knows)
    *pred = (int)((w >> 16) & 7);
    *neg = (w >> 19) & 1;
    *target = norm((int64_t)pc + 8 + sbits(w, 20, 24));
    if (t12 == 0xe290000000000000ull || t12 == 0xe2a0000000000000ull || t12 == 0xe2b0000000000000ull ||
        t12 == 0xe270000000000000ull) {  // SSY / PBK / PCNT / PRET take no predicate
        *pred = 7;
        *neg = false;
    }
    if (*pred == 7 && *neg) return OP_PLAIN;  // @!PT: never runs
    if (t12 == 0xe240000000000000ull) return cc ? OP_UNSUPPORTED : OP_BRA;
    if (t12 == 0xe290000000000000ull) return cc ? OP_UNSUPPORTED : OP_SSY;
    if (t12 == 0xe2a0000000000000ull) return cc ? OP_UNSUPPORTED : OP_PBK;
    if (t12 == 0xe2b0000000000000ull) return cc ? OP_UNSUPPORTED : OP_PCNT;
    if (t12 == 0xe270000000000000ull) return cc ? OP_UNSUPPORTED : OP_PRET;
    if (t12 == 0xe260000000000000ull) return cc ? OP_UNSUPPORTED : OP_CAL;
    if ((w & 0xfff8000000000000ull) == 0xf0f8000000000000ull) return OP_SYNC;
    if (t12 == 0xe340000000000000ull) return OP_BRK;
    if (t12 == 0xe350000000000000ull) return OP_CONT;
    if (t12 == 0xe320000000000000ull) return OP_RET;
    if (t12 == 0xe300000000000000ull) return OP_EXIT;
    // BRX / JMX / JMP and the rest of the e2xx..e3xx flow group, BAR (compute: the switch loop splits at barriers)
    if (t12 >= 0xe200000000000000ull && t12 <= 0xe350000000000000ull && t12 != 0xe330000000000000ull) return OP_UNSUPPORTED;
    if ((w & 0xfff8000000000000ull) == 0xf0a8000000000000ull) return scf_bar ? OP_BAR : OP_UNSUPPORTED;
    return OP_PLAIN;
}

static size_t next_insn(size_t i) { i++; if (i % 4 == 0) i++; return i; }

// An unsupported flow instruction's kind, for the "switch loop kept" note: 0 BRX, 1 BAR, 2 JMP / JMX, 3 a .CC form,
// 4 other
static int unsupported_kind(uint64_t w) {
    uint64_t t12 = w & 0xfff0000000000000ull;
    if ((w & 0xfff8000000000000ull) == 0xf0a8000000000000ull) return 1;
    if (t12 == 0xe250000000000000ull) return 0;
    if (t12 == 0xe200000000000000ull || t12 == 0xe210000000000000ull) return 2;
    if ((w & 0x20) && t12 >= 0xe240000000000000ull && t12 <= 0xe2b0000000000000ull) return 3;
    return 4;
}

// A node: an instruction reached with some stack contents. Without scf_dup there's one per instruction (reaching
// one with other contents fails); with it, one per instruction and contents (code reached with different contents,
// such as a subroutine called from two places, is copied).
typedef struct {
    uint32_t i;      // the instruction
    int taken;       // its jump's node, -1 exit, -2 none (BRX: its targets are looked up)
    int fall;        // the next instruction's node when it runs on, -1 the shader ends, -2 it doesn't
    Stacks st;
} Node;

typedef struct {
    const uint64_t *code;
    size_t end;
    Op *op;
    uint32_t *tgt;
    int *pr;
    bool *ng;
    const ScfBrx **bx;  // per instruction: its BRX's targets (scf_build_cfg_brx), else NULL
    int *first;         // per instruction: its first node, -1 unreached
    Node *nd;
    int nnd, cap, max;  // nodes, allocated, at most
    int *ht;            // (node lookup by instruction and contents: open addressing, -1 empty)
    uint32_t htmask;
    int *work;
    int nwork, capwork;
    int nbar, nbar_loop, nbar_sub;  // (note) BARs taken as instructions: all, with a PBK / PCNT pending, with a CAL
    char *why;
    size_t whylen;
} B;

static bool fail(B *b, const char *fmt, unsigned a) {
    snprintf(b->why, b->whylen, fmt, a);
    return false;
}

static uint32_t node_hash(uint32_t i, const Stacks *s) {
    uint64_t h = 0xcbf29ce484222325ull ^ i;
    const uint8_t *p = (const uint8_t *)s;
    for (size_t k = 0; k < sizeof *s; k++) { h ^= p[k]; h *= 0x100000001B3ull; }
    return (uint32_t)(h ^ (h >> 32));
}

// Reach instruction i (or the exit, i >= end) with stacks s: the node, -1 the exit, -3 failed (why set).
static int reach(B *b, size_t i, const Stacks *s) {
    if (i >= b->end) return -1;  // (falling off the end, or a jump past it: the shader ends)
    if (i % 4 == 0) { fail(b, "jump to a scheduling word at %x", (unsigned)(i * 8)); return -3; }
    uint32_t h = node_hash((uint32_t)i, s) & b->htmask;
    for (int k; (k = b->ht[h]) >= 0; h = (h + 1) & b->htmask)
        if (b->nd[k].i == i && !memcmp(&b->nd[k].st, s, sizeof *s)) return k;
    if (b->first[i] >= 0 && !scf_dup) {
        const Stacks *o = &b->nd[b->first[i]].st;
        static const char *const name[4] = {"SSY", "PBK", "PCNT", "CAL"};
        int k = 0;
        while (k < 3 && o->n[k] == s->n[k] && !memcmp(o->v[k], s->v[k], sizeof o->v[k])) k++;
        char f[64];
        snprintf(f, sizeof f, "flow stacks differ at %%x (%s)", name[k]);
        fail(b, f, (unsigned)(i * 8));
        return -3;
    }
    if (b->nnd >= b->max) { fail(b, "more than %u copies of instructions", (unsigned)b->max); return -3; }
    if (b->nnd >= b->cap) {
        int c = b->cap * 2;
        Node *n = realloc(b->nd, sizeof *n * (size_t)c);
        int *w = realloc(b->work, sizeof *w * (size_t)c);
        if (n) b->nd = n;
        if (w) b->work = w;
        if (!n || !w) { fail(b, "out of memory", 0); return -3; }
        b->cap = c;
    }
    int k = b->nnd++;
    b->nd[k] = (Node){.i = (uint32_t)i, .taken = -2, .fall = -2, .st = *s};
    b->ht[h] = k;
    if (b->first[i] < 0) b->first[i] = k;
    b->work[b->nwork++] = k;
    return k;
}

static bool push(B *b, Stacks *s, int k, uint32_t v, size_t i) {
    if (s->n[k] >= STK) return fail(b, "flow stack overflow at %x", (unsigned)(i * 8));
    s->v[k][s->n[k]++] = v;
    return true;
}

bool scf_build_cfg(const uint64_t *code, size_t end, ScfCfg *g, char *why, size_t whylen) {
    return scf_build_cfg_brx(code, end, NULL, 0, g, why, whylen);
}

static bool is_jump(Op o) {
    return o == OP_BRA || o == OP_EXIT || o == OP_CAL || o == OP_SYNC || o == OP_BRK || o == OP_CONT || o == OP_RET ||
           o == OP_BRX;
}

typedef struct { uint32_t i; int u; } Lead;  // (leader order: by instruction, then node; no globals: any thread)
static int by_insn(const void *x, const void *y) {
    const Lead *a = x, *c = y;
    return a->i != c->i ? (a->i < c->i ? -1 : 1) : (a->u < c->u ? -1 : a->u > c->u);
}

bool scf_build_cfg_brx(const uint64_t *code, size_t end, const ScfBrx *brx, int nbrx, ScfCfg *g, char *why, size_t whylen) {
    memset(g, 0, sizeof *g);
    if (whylen) why[0] = 0;
    if (end < 2) { snprintf(why, whylen, "empty"); return false; }
    B b = {.code = code, .end = end, .why = why, .whylen = whylen};
    b.op = calloc(end, sizeof *b.op);
    b.tgt = calloc(end, sizeof *b.tgt);
    b.pr = calloc(end, sizeof *b.pr);
    b.ng = calloc(end, sizeof *b.ng);
    b.bx = calloc(end, sizeof *b.bx);
    b.first = malloc(sizeof *b.first * end);
    b.max = scf_dup ? (int)(end * 4 + 1024) : (int)end;  // (copies: at most 4 per instruction)
    b.cap = (int)end + 16;
    b.nd = malloc(sizeof *b.nd * (size_t)b.cap);
    b.work = malloc(sizeof *b.work * (size_t)b.cap);
    uint32_t hs = 64;
    while (hs < (uint32_t)b.max * 2) hs *= 2;
    b.htmask = hs - 1;
    b.ht = malloc(sizeof *b.ht * hs);
    bool ok = b.op && b.tgt && b.pr && b.ng && b.bx && b.first && b.nd && b.work && b.ht;
    if (!ok) snprintf(why, whylen, "out of memory");
    if (ok) {
        memset(b.first, 0xff, sizeof *b.first * end);
        memset(b.ht, 0xff, sizeof *b.ht * hs);
    }
    for (int k = 0; ok && k < nbrx; k++)
        if (brx[k].at < end && brx[k].at % 4 && brx[k].n > 0) b.bx[brx[k].at] = &brx[k];
    {   // every unsupported flow instruction, counted by kind, in the note (what structuring this program would need)
        static const char *const kind[5] = {"BRX", "BAR", "JMP/JMX", ".CC branch", "other"};
        int count[5] = {0};
        size_t first = 0;
        for (size_t i = 0; ok && i < end; i++) {
            if (i % 4 == 0) continue;
            b.op[i] = decode(code[i], (uint32_t)(i * 8), &b.tgt[i], &b.pr[i], &b.ng[i]);
            if (b.op[i] == OP_UNSUPPORTED && b.bx[i] && unsupported_kind(code[i]) == 0 && !(code[i] & 0x20)) b.op[i] = OP_BRX;
            if (b.op[i] != OP_UNSUPPORTED) continue;
            if (!first) first = i;
            count[unsupported_kind(code[i])]++;
        }
        if (ok && first) {
            char list[96] = "";
            for (int k = 0; k < 5; k++)
                if (count[k]) snprintf(list + strlen(list), sizeof list - strlen(list), "%s%d %s", *list ? ", " : "", count[k], kind[k]);
            snprintf(b.why, b.whylen, "flow instruction at %x (%s)", (unsigned)(first * 8), list);
            ok = false;
        }
    }
    // follow the stacks from the first instruction
    Stacks s0 = {0};
    int entry = ok ? reach(&b, 1, &s0) : -3;
    if (entry < 0) ok = false;
    while (ok && b.nwork) {
        int u = b.work[--b.nwork];
        size_t i = b.nd[u].i;
        Stacks s = b.nd[u].st;
        bool guarded = !(b.pr[i] == 7 && !b.ng[i]);
        size_t fall = next_insn(i);
        int64_t to = -2;  // the jump's destination: an instruction, -1 exit, -2 no jump
        Stacks t = s;     // (the taken path's stacks; the untaken path keeps s)
        switch (b.op[i]) {
        case OP_PLAIN: break;
        case OP_BRX: {  // every target of its table, and the next instruction when it's predicated
            const ScfBrx *x = b.bx[i];
            for (int k = 0; ok && k < x->n; k++) ok = reach(&b, x->targets[k] / 8, &s) != -3;
            if (ok && guarded) {
                int f = reach(&b, fall, &s);
                ok = f != -3;
                b.nd[u].fall = f;
            }
            continue;
        }
        case OP_BAR:
            // barrier() only where the lanes are together: not predicated, and no SSY pending (a branch that may
            // split the lanes and hasn't joined yet). PBK / PCNT loops are allowed: their trip count is the program's
            // (with the switch loop, the barrier waits for every lane at the loop's top instead).
            if (guarded) ok = fail(&b, "predicated barrier at %x", (unsigned)(i * 8));
            else if (s.n[0]) ok = fail(&b, "barrier inside a branch at %x", (unsigned)(i * 8));
            else b.nbar++, b.nbar_loop += s.n[1] || s.n[2], b.nbar_sub += s.n[3] > 0;
            break;
        case OP_SSY: ok = push(&b, &s, 0, b.tgt[i], i); break;
        case OP_PBK: ok = push(&b, &s, 1, b.tgt[i], i); break;
        case OP_PCNT: ok = push(&b, &s, 2, b.tgt[i], i); break;
        case OP_PRET: ok = push(&b, &s, 3, b.tgt[i], i); break;
        case OP_BRA: to = b.tgt[i] / 8; break;
        case OP_EXIT: to = -1; break;
        case OP_CAL: case OP_SYNC: case OP_BRK: case OP_CONT: case OP_RET:
            if (b.op[i] == OP_CAL) {
                ok = push(&b, &t, 3, (uint32_t)(fall * 8), i);
                to = b.tgt[i] / 8;
            } else {
                int k = b.op[i] == OP_SYNC ? 0 : b.op[i] == OP_BRK ? 1 : b.op[i] == OP_CONT ? 2 : 3;
                if (!t.n[k]) {
                    if (k == 3) to = -1;  // RET with nothing pushed: the shader ends
                    else ok = fail(&b, "pop from an empty flow stack at %x", (unsigned)(i * 8));
                } else {
                    to = t.v[k][t.n[k] - 1] / 8;
                    if (k != 2) t.n[k]--;  // (CONT leaves its entry)
                    t.v[k][t.n[k]] = k != 2 ? 0 : t.v[k][t.n[k]];  // (popped slots compare equal)
                }
            }
            break;
        default: ok = false; break;
        }
        if (!ok) break;
        if (to == -2) {  // runs on (the pushes: with the pushed stacks)
            int f = reach(&b, fall, &s);
            ok = f != -3;
            b.nd[u].fall = f;
            continue;
        }
        int tk = to >= 0 ? reach(&b, (size_t)to, &t) : -1;
        if (tk == -3) { ok = false; break; }
        b.nd[u].taken = tk;
        if (guarded) {
            int f = reach(&b, fall, &s);
            ok = f != -3;
            b.nd[u].fall = f;
        }
    }
    // blocks: start at the first node, at jump destinations and after jumps; numbered by instruction (one node per
    // instruction: as before copies were possible)
    int nn = ok ? b.nnd : 0;
    bool *leader = ok ? calloc((size_t)nn + 1, 1) : NULL;
    int *blk = ok ? malloc(sizeof *blk * ((size_t)nn + 1)) : NULL;
    int *order = ok ? malloc(sizeof *order * ((size_t)nn + 1)) : NULL;
    int *last = ok ? malloc(sizeof *last * ((size_t)nn + 1)) : NULL;  // (per block: its last node)
    if (ok && (!leader || !blk || !order || !last)) ok = fail(&b, "out of memory", 0);
    if (ok) {
        leader[entry] = true;
        for (int u = 0; u < nn; u++) {
            uint32_t i = b.nd[u].i;
            if (b.op[i] == OP_BRX) {
                Stacks su = b.nd[u].st;  // (a copy: reach may move the nodes - here it only finds them)
                for (int k = 0; k < b.bx[i]->n; k++) {
                    int v = reach(&b, b.bx[i]->targets[k] / 8, &su);  // (found: already made)
                    if (v >= 0) leader[v] = true;
                }
            } else if (is_jump(b.op[i]) && b.nd[u].taken >= 0) leader[b.nd[u].taken] = true;
            if (is_jump(b.op[i]) && b.nd[u].fall >= 0) leader[b.nd[u].fall] = true;
        }
    }
    int n = 0;
    if (ok) {
        Lead *ld = malloc(sizeof *ld * ((size_t)nn + 1));
        if (!ld) ok = fail(&b, "out of memory", 0);
        for (int u = 0; ld && u < nn; u++) if (leader[u]) ld[n++] = (Lead){b.nd[u].i, u};
        if (ld) qsort(ld, (size_t)n, sizeof *ld, by_insn);
        for (int k = 0; ld && k < n; k++) order[k] = ld[k].u;
        free(ld);
    }
    if (ok) {
        for (int u = 0; u < nn; u++) blk[u] = -1;
        for (int k = 0; k < n; k++) blk[order[k]] = k;
    }
    int m = 0;  // (the BRX tests, after the program's own blocks)
    for (int u = 0; ok && u < nn; u++) {
        uint32_t i = b.nd[u].i;
        if (b.op[i] == OP_BRX) m += b.bx[i]->n + !(b.pr[i] == 7 && !b.ng[i]);
    }
    if (ok) {
        g->b = calloc((size_t)(n + m), sizeof *g->b);
        if (!g->b) ok = fail(&b, "out of memory", 0);
    }
    if (ok) {
        g->n = n + m;
        int nd = n;
        for (int k = 0; k < n; k++) {
            int u = order[k];
            ScfBlock *bk = &g->b[k];
            bk->first = b.nd[u].i;
            for (;;) {  // the block runs on through instructions that aren't jumps, up to the next leader
                uint32_t i = b.nd[u].i;
                if (is_jump(b.op[i])) break;
                int f = b.nd[u].fall;
                if (f < 0 || leader[f]) break;
                u = f;
            }
            uint32_t i = b.nd[u].i;
            bk->last = i;
            last[k] = u;
            int fs = b.nd[u].fall >= 0 ? blk[b.nd[u].fall] : SCF_EXIT;
            bool guarded = !(b.pr[i] == 7 && !b.ng[i]);
            if (b.op[i] == OP_BRX) {  // a GOTO to its tests: target 0? target 1? ... (fall-through pc?) else exit
                const ScfBrx *x = b.bx[i];
                Stacks su = b.nd[u].st;
                int nt = x->n + guarded;
                bk->term = SCF_GOTO;
                bk->succ[0] = nd;
                for (int t = 0; t < nt; t++, nd++) {
                    ScfBlock *d = &g->b[nd];
                    d->first = 1, d->last = 0;  // (no instructions)
                    d->term = SCF_COND;
                    d->brx_pc = t < x->n ? x->targets[t] : (uint32_t)(next_insn(i) * 8);
                    int v = t < x->n ? reach(&b, x->targets[t] / 8, &su) : -1;  // (-1: past the end, the exit)
                    d->succ[0] = t < x->n ? (v >= 0 ? blk[v] : SCF_EXIT) : fs;
                    d->succ[1] = t + 1 < nt ? nd + 1 : SCF_EXIT;
                }
                continue;
            }
            if (!is_jump(b.op[i])) { bk->term = SCF_GOTO; bk->succ[0] = fs; continue; }
            int ts = b.nd[u].taken >= 0 ? blk[b.nd[u].taken] : SCF_EXIT;
            if (!guarded) { bk->term = SCF_GOTO; bk->succ[0] = ts; continue; }
            bk->term = SCF_COND;
            bk->succ[0] = ts;
            bk->succ[1] = fs;
            bk->pred = b.pr[i];
            bk->pred_neg = b.ng[i];
        }
    }
    // (note, changes nothing) a BAR that a BRX taken with no SSY pending can lead to: the lanes may have gone
    // different ways there and nothing joins them again, so some may reach the barrier and some not (undefined in
    // Vulkan). Reported in why on success.
    if (ok && n > 0) {
        bool *vis = calloc((size_t)g->n, 1);
        int *q = malloc(sizeof(int) * (size_t)g->n);
        uint32_t brx_at = 0, bar_at = 0;
        for (int k = 0; vis && q && k < n && !bar_at; k++) {
            uint32_t i = g->b[k].last;
            if (b.op[i] != OP_BRX || b.nd[last[k]].st.n[0]) continue;
            memset(vis, 0, (size_t)g->n);
            int qn = 0;
            q[qn++] = g->b[k].succ[0], vis[g->b[k].succ[0]] = true;
            while (qn && !bar_at) {
                int v = q[--qn];
                if (v < n)
                    for (size_t j = g->b[v].first; j <= g->b[v].last; j = next_insn(j))
                        if (b.op[j] == OP_BAR) { bar_at = (uint32_t)(j * 8), brx_at = i * 8; break; }
                int ns = g->b[v].term == SCF_COND ? 2 : 1;
                for (int s = 0; s < ns; s++) {
                    int w = g->b[v].succ[s];
                    if (w >= 0 && !vis[w]) vis[w] = true, q[qn++] = w;
                }
            }
        }
        if (bar_at) snprintf(why, whylen, "BAR at %x after a BRX at %x with no SSY", (unsigned)bar_at, (unsigned)brx_at);
        free(vis);
        free(q);
    }
    // (note) where its barriers are: one inside a loop that some lanes may leave earlier than others, or in a
    // subroutine, is the next suspect for wrong results
    if (ok && b.nbar) {
        size_t l = strlen(why);
        snprintf(why + l, whylen - l, "%s%d BAR: %d in a loop, %d in a subroutine", l ? "; " : "", b.nbar, b.nbar_loop,
                 b.nbar_sub);
    }
    if (ok) {  // (note) copies made (scf_dup)
        int ni = 0;
        for (size_t i = 0; i < end; i++) ni += b.first[i] >= 0;
        if (b.nnd > ni) {
            size_t l = strlen(why);
            snprintf(why + l, whylen - l, "%s%d instructions copied", l ? "; " : "", b.nnd - ni);
        }
    }
    free(b.op); free(b.tgt); free(b.pr); free(b.ng); free(b.bx); free(b.first); free(b.nd); free(b.work); free(b.ht);
    free(leader); free(blk); free(order); free(last);
    if (!ok) { free(g->b); memset(g, 0, sizeof *g); }
    return ok;
}

// Whether instruction i of a block is its terminating jump (translated by the structure, not as an instruction):
// the last instruction of a block whose term came from a flow instruction. Pushes (SSY / PBK / PCNT / PRET) also
// translate to nothing.
bool scf_insn_is_flow(uint64_t w) {
    uint32_t t; int p; bool ng;
    Op o = decode(w, 0, &t, &p, &ng);
    return o != OP_PLAIN && o != OP_BAR;
}
