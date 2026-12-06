// Branch graph of a Maxwell program for structured control flow (scf.h, step 1).
//
// The translator's switch loop runs the flow instructions with small per-invocation stacks: SSY / PBK / PCNT push a
// target, SYNC and BRK pop one and jump there, CONT jumps to the top PCNT entry without popping, CAL pushes its return
// point and jumps, PRET pushes, RET pops and jumps (exits when empty). For a structured program every such jump needs
// a fixed target, so the stacks are followed statically through the program: each instruction gets the stack contents
// it is reached with, and a program reaching some instruction with two different contents isn't handled (the caller
// keeps the switch loop). The pushes then translate to nothing and SYNC / BRK / CONT / RET become plain jumps.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "scf.h"

#define STK 16  // the switch loop's stack size (deeper isn't handled)

bool scf_bar;
bool scf_brx;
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

typedef struct {
    const uint64_t *code;
    size_t end;
    Op *op;
    uint32_t *tgt;
    int *pr;
    bool *ng;
    Stacks *st;      // per instruction: the stacks it is reached with
    bool *seen;
    bool *leader;
    int *taken;      // per instruction: the instruction its jump goes to (-1: exit), for jumps
    const ScfBrx **bx;  // per instruction: its BRX's targets (scf_build_cfg_brx), else NULL
    size_t *work;
    size_t nwork;
    int nbar, nbar_loop, nbar_sub;  // (note) BARs taken as instructions: all, with a PBK / PCNT pending, with a CAL
    char *why;
    size_t whylen;
} B;

static bool fail(B *b, const char *fmt, unsigned a) {
    snprintf(b->why, b->whylen, fmt, a);
    return false;
}

// Reach instruction i (or the exit, i >= end) with stacks s.
static bool reach(B *b, size_t i, const Stacks *s) {
    if (i >= b->end) return true;  // (falling off the end, or a jump past it: the shader ends)
    if (i % 4 == 0) return fail(b, "jump to a scheduling word at %x", (unsigned)(i * 8));
    if (b->seen[i]) {
        if (memcmp(&b->st[i], s, sizeof *s)) return fail(b, "flow stacks differ at %x", (unsigned)(i * 8));
        return true;
    }
    b->seen[i] = true;
    b->st[i] = *s;
    b->work[b->nwork++] = i;
    return true;
}

static bool push(B *b, Stacks *s, int k, uint32_t v, size_t i) {
    if (s->n[k] >= STK) return fail(b, "flow stack overflow at %x", (unsigned)(i * 8));
    s->v[k][s->n[k]++] = v;
    return true;
}

bool scf_build_cfg(const uint64_t *code, size_t end, ScfCfg *g, char *why, size_t whylen) {
    return scf_build_cfg_brx(code, end, NULL, 0, g, why, whylen);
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
    b.st = calloc(end, sizeof *b.st);
    b.seen = calloc(end, 1);
    b.leader = calloc(end + 1, 1);
    b.taken = calloc(end, sizeof *b.taken);
    b.work = calloc(end, sizeof *b.work);
    b.bx = calloc(end, sizeof *b.bx);
    int *blk = calloc(end, sizeof *blk);
    bool ok = b.op && b.tgt && b.pr && b.ng && b.st && b.seen && b.leader && b.taken && b.work && b.bx && blk;
    if (!ok) snprintf(why, whylen, "out of memory");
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
    if (ok) ok = reach(&b, 1, &s0);
    while (ok && b.nwork) {
        size_t i = b.work[--b.nwork];
        Stacks s = b.st[i];
        bool guarded = !(b.pr[i] == 7 && !b.ng[i]);
        size_t fall = next_insn(i);
        int64_t to = -2;  // the jump's destination: an instruction, -1 exit, -2 no jump
        switch (b.op[i]) {
        case OP_PLAIN: break;
        case OP_BRX: {  // every target of its table, and the next instruction when it's predicated
            const ScfBrx *x = b.bx[i];
            b.taken[i] = -1;
            for (int k = 0; ok && k < x->n; k++) ok = reach(&b, x->targets[k] / 8, &s);
            if (ok && guarded) ok = reach(&b, fall, &s);
            if (!ok) break;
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
        case OP_CAL: case OP_SYNC: case OP_BRK: case OP_CONT: case OP_RET: {
            Stacks t = s;  // (the taken path's stacks; the untaken path keeps s)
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
            if (ok) b.taken[i] = (int)to;
            if (ok && to >= 0) ok = reach(&b, (size_t)to, &t);
            if (ok && guarded) ok = reach(&b, fall, &s);
            continue;
        }
        default: ok = false; break;
        }
        if (!ok) break;
        if (to == -2) { ok = reach(&b, fall, &s); continue; }
        b.taken[i] = (int)to;
        if (to >= 0) ok = reach(&b, (size_t)to, &s);
        if (ok && guarded) ok = reach(&b, fall, &s);
    }
    // blocks: start at the first instruction, at jump destinations and after jumps
    bool any = false;
    for (size_t i = 1; ok && i < end; i = next_insn(i)) {
        if (!b.seen[i]) continue;
        bool jump = b.op[i] == OP_BRA || b.op[i] == OP_EXIT || b.op[i] == OP_CAL || b.op[i] == OP_SYNC ||
                    b.op[i] == OP_BRK || b.op[i] == OP_CONT || b.op[i] == OP_RET;
        if (!any) { b.leader[i] = true; any = true; }
        if (b.op[i] == OP_BRX) {
            for (int k = 0; k < b.bx[i]->n; k++) b.leader[b.bx[i]->targets[k] / 8] = true;
            jump = true;
        } else if (jump) {
            if (b.taken[i] >= 0) b.leader[b.taken[i]] = true;
        }
        if (jump) {
            size_t f = next_insn(i);
            if (f < end) b.leader[f] = true;
        }
    }
    // an unreached instruction ends the block before it (whatever reaches past it reaches a leader)
    for (size_t i = 1; ok && i < end; i = next_insn(i))
        if (!b.seen[i]) { b.leader[i] = false; size_t f = next_insn(i); if (f < end && b.seen[f]) b.leader[f] = true; }
    int n = 0;
    for (size_t i = 1; ok && i < end; i = next_insn(i)) blk[i] = b.seen[i] && b.leader[i] ? n++ : -1;
    int m = 0;  // (the BRX tests, after the program's own blocks)
    for (size_t i = 1; ok && i < end; i = next_insn(i))
        if (b.seen[i] && b.op[i] == OP_BRX) m += b.bx[i]->n + !(b.pr[i] == 7 && !b.ng[i]);
    if (ok) {
        g->b = calloc((size_t)(n + m), sizeof *g->b);
        if (!g->b) ok = fail(&b, "out of memory", 0);
    }
    if (ok) {
        g->n = n + m;
        int cur = -1, nd = n;
        for (size_t i = 1; i < end; i = next_insn(i)) {
            if (!b.seen[i]) continue;
            if (blk[i] >= 0) { cur = blk[i]; g->b[cur].first = (uint32_t)i; }
            ScfBlock *k = &g->b[cur];
            k->last = (uint32_t)i;
            size_t f = next_insn(i);
            bool ends = f >= end || !b.seen[f] || blk[f] >= 0;
            bool jump = b.op[i] == OP_BRA || b.op[i] == OP_EXIT || b.op[i] == OP_CAL || b.op[i] == OP_SYNC ||
                        b.op[i] == OP_BRK || b.op[i] == OP_CONT || b.op[i] == OP_RET || b.op[i] == OP_BRX;
            if (!jump && !ends) continue;
            int fs = f < end && b.seen[f] ? blk[f] : SCF_EXIT;
            if (b.op[i] == OP_BRX) {  // a GOTO to its tests: target 0? target 1? ... (fall-through pc?) else exit
                const ScfBrx *x = b.bx[i];
                bool guarded = !(b.pr[i] == 7 && !b.ng[i]);
                int nt = x->n + guarded;
                k->term = SCF_GOTO;
                k->succ[0] = nd;
                for (int t = 0; t < nt; t++, nd++) {
                    ScfBlock *d = &g->b[nd];
                    d->first = 1, d->last = 0;  // (no instructions)
                    d->term = SCF_COND;
                    d->brx_pc = t < x->n ? x->targets[t] : (uint32_t)(f * 8);
                    d->succ[0] = t < x->n ? blk[x->targets[t] / 8] : fs;
                    d->succ[1] = t + 1 < nt ? nd + 1 : SCF_EXIT;
                }
                continue;
            }
            if (!jump) { k->term = SCF_GOTO; k->succ[0] = fs; continue; }
            int ts = b.taken[i] >= 0 ? blk[b.taken[i]] : SCF_EXIT;
            bool guarded = !(b.pr[i] == 7 && !b.ng[i]);
            if (!guarded) { k->term = SCF_GOTO; k->succ[0] = ts; continue; }
            k->term = SCF_COND;
            k->succ[0] = ts;
            k->succ[1] = fs;
            k->pred = b.pr[i];
            k->pred_neg = b.ng[i];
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
            if (b.op[i] != OP_BRX || b.st[i].n[0]) continue;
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
    free(b.op); free(b.tgt); free(b.pr); free(b.ng); free(b.st); free(b.seen); free(b.leader); free(b.taken);
    free(b.work); free(b.bx); free(blk);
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
