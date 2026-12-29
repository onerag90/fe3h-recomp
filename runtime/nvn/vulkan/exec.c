// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../../kernel.h"
#include "shaders.h"
#include "vk.h"
#include "coverage.h"
#include "shaderlist.h"
#include "../../debug/fe3h_debug.h"
#include "upscale.h"
#include "../output_scale.h"
#include "../renderer.h"
#include "../../settings.h"

// Why draws / dispatches are skipped (the stats line breaks stat_skipped down; the first few of each are logged).
enum { SK_CS_PROG, SK_CS_DEBUG, SK_NO_PROG, SK_PROG, SK_PROG_MIRROR, SK_FS_LIST, SK_POT, SK_TOPO, SK_PIPE, SK_CURSOR, SK_N };
static const char *const skip_names[SK_N] = {"compute shader", "LARECOMP_SKIP_CS", "no program", "program", "program (mirror)",
                                             "LARECOMP_SKIP_FSHASH", "pot glow", "topology", "pipeline", "item cursor"};
static uint64_t stat_skip_why[SK_N];
static uint64_t stat_skip_tot[SK_N];  // (never reset: the [shader] totals line)
static int skip_logged[SK_N];
#define SKIP(why, ...) do { stat_skipped++; stat_skip_why[why]++; stat_skip_tot[why]++; \
        if (skip_logged[why] < 5) { skip_logged[why]++; LOG("[skip] %s: ", skip_names[why]); LOG(__VA_ARGS__); } return; } while (0)
static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_upload_bytes;
static int gc_count;                        // (the guest heap in chunks, below gmem_info: chunks imported,
static uint64_t stat_gc_misses, stat_gc_new;  // ... misses and new imports this stats period)
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
uint64_t renderer_present_count(void);
uint64_t vk_debug_draw_count(void) { return cum_draws; }
static uint64_t debug_upload_accounted;
static uint32_t prof_end_line[16384];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
static _Atomic uint64_t xlat_hits, xlat_misses, xlat_ns;  // (translations: cache/xlat, below)

// First-use build timing: where the time of shader and pipeline builds goes, step by step - translation (xlat_*
// above), GLSL to SPIR-V (shaders.c, vk_spirv_stats), shader modules, the driver's pipeline builds - per stats period
// on the stats line, and as totals for the session in a [shader] totals line (renderer_stats, every 10 s while they
// change). Builds for the prewarm (warm_build, warm_cs_build set in_prewarm) are counted apart: they don't hold up
// draws. Times are summed over the worker threads, so they can add up to more than the time that passed.
static __thread bool in_prewarm;
static _Atomic uint64_t bt_mod_ns, bt_pipe_n, bt_pipe_ns, bt_pipe_slow, bt_pipe_slow_ns, bt_cs_n, bt_cs_ns, bt_warm_n, bt_warm_ns;
// (LARECOMP_VK_GPL, "pipeline libraries" below) libraries built, pipelines linked, full builds replacing linked ones
static _Atomic uint64_t bt_lib_n, bt_lib_ns, bt_link_n, bt_link_ns, bt_opt_n, bt_opt_ns;
static _Atomic uint64_t bt_lib_reused;  // (0092: a program's shader library found already built for another program)
static void bt_pipe(uint64_t ns, bool compute) {  // one pipeline built by the driver in ns
    if (in_prewarm) { atomic_fetch_add(&bt_warm_n, 1); atomic_fetch_add(&bt_warm_ns, ns); return; }
    if (compute) { atomic_fetch_add(&bt_cs_n, 1); atomic_fetch_add(&bt_cs_ns, ns); return; }
    atomic_fetch_add(&bt_pipe_n, 1);
    atomic_fetch_add(&bt_pipe_ns, ns);
    if (ns >= 10000000ull) { atomic_fetch_add(&bt_pipe_slow, 1); atomic_fetch_add(&bt_pipe_slow_ns, ns); }  // (not from the driver's cache)
}
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#define SUBS 8
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    bool cbt_batch;                     // active batch of disjoint copy_buffer_to_texture copies on main
    uint64_t cbt_bloom;                 // 64-bit bloom filter of subresources written in the current batch
    uint64_t seq;
    unsigned debug_gpu_epoch;
    VkDescriptorPool pools[16];
    int npools, cur_pool;
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last submitted
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;

// Per-NVN-queue tracking for upload-only command lists (primarily CMD_COPY_BUFFER_TO_TEXTURE).
// FE3H's streaming queue submits thousands of single-texture uploads followed immediately by nvnQueueFinish(); because
// copy_buffer_to_texture() already copies guest source bytes into the transient staging ring on the CPU, grouping
// those texture uploads into the next non-upload submit (or every 16 MB of staged data, fence wait, present, reset,
// or explicit flush such as CMD_COPY_BUFFER_TO_BUFFER) avoids per-texture vkQueueSubmit2 + GPU drain round-trips.
// CMD_COPY_BUFFER_TO_BUFFER still calls renderer_flush() before its CPU memmove, so it is not grouped; keeping it in
// op_is_upload_only() only avoids a redundant second drain if nvnQueueFinish() follows.
#define QUEUE_SYNC_MAX 16
#define UPLOAD_BATCH_BYTES (16ull << 20)
static struct { uint64_t queue; bool needs_sync; } q_sync_tab[QUEUE_SYNC_MAX];
static int q_sync_n;
static bool q_sync_overflow;
static uint64_t pending_upload_bytes;

static bool op_is_upload_only(uint8_t op) {
    return op == CMD_END || op == CMD_JUMP || op == CMD_CALL || op == CMD_SET_COPY_STRIDES ||
           op == CMD_BARRIER || op == CMD_COPY_BUFFER_TO_TEXTURE || op == CMD_COPY_BUFFER_TO_BUFFER;
}

static int q_sync_find(uint64_t queue) {
    for (int i = 0; i < q_sync_n; i++) if (q_sync_tab[i].queue == queue) return i;
    return -1;
}

static void q_sync_mark(uint64_t queue) {
    int i = q_sync_find(queue);
    if (i >= 0) { q_sync_tab[i].needs_sync = true; return; }
    if (q_sync_n < QUEUE_SYNC_MAX) {
        q_sync_tab[q_sync_n].queue = queue;
        q_sync_tab[q_sync_n].needs_sync = true;
        q_sync_n++;
    } else {
        q_sync_overflow = true;
    }
}

static void q_sync_reset(void) {
    q_sync_n = 0;
    q_sync_overflow = false;
    pending_upload_bytes = 0;
}

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    fe3h_debug_wait(why, ns);
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    stat_wait_ns += SDL_GetTicksNS() - t0;
    cum_wait += SDL_GetTicksNS() - t0;
    wait_account(SDL_GetTicksNS() - t0);
    if (r == VK_TIMEOUT) LOG("[vk] GPU did not finish submission %llu within 10 s (device lost?)\n", (unsigned long long)seq);
    else if (r == VK_SUCCESS) cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu, 3 legacy
static bool counter_env_override;
static NativeDrsCounterState drs_counter;
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        if (e && !strcmp(e, "cpu")) { counter_mode = 0; counter_env_override = true; }
        else if (e && !strcmp(e, "frozen")) { counter_mode = 1; counter_env_override = true; }
        else if (e && !strcmp(e, "legacy")) { counter_mode = 3; counter_env_override = true; }
        else if (e && !strcmp(e, "gpu")) { counter_mode = 2; counter_env_override = true; }
        else counter_mode = 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            q->out[k][1] = gpu;
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done
    pthread_mutex_lock(&cq_lock);
    for (int i = 0; i < SUBS; i++) if (cq[i].n && cq[i].seq <= done) cq_resolve(i);
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        vk_wait_seq(s->seq);
        cq_resolve_done(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            const bool valid = vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8,
                                                     VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0];
            const uint64_t duration = valid ? (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod) : 0;
            prof_gpu += duration;
            fe3h_debug_gpu_retire(s->debug_gpu_epoch, s->seq, duration, valid);
            s->ts = false;
        }
        for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
        s->cur_pool = 0;
        pthread_mutex_lock(&seq_lock);  // (renderer_fence_seq reads seq and the flags together)
        s->main_begun = s->upload_begun = false;
        s->cbt_batch = false;
        s->cbt_bloom = 0;
        s->seq = submit_seq + 1;
        pthread_mutex_unlock(&seq_lock);
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    pthread_mutex_lock(&seq_lock);
    *begun = true;
    pthread_mutex_unlock(&seq_lock);
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        const bool debug_timing = fe3h_debug_gpu_enabled();
        if (debug_timing && !prof_qp && g_vk.props.limits.timestampComputeAndGraphics) {
            static bool tried;
            if (!tried) {
                tried = true;
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                    .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
            }
        }
        if ((prof || debug_timing) && prof_qp) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
    }
    return s->main;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
    }
    return s->upload;
}

void vk_full_barrier(VkCommandBuffer cb) {
    if (cb == subs[cur_sub].main) {
        subs[cur_sub].cbt_batch = false;
        subs[cur_sub].cbt_bloom = 0;
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
#define GP_MAX 4096
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
static int gp_per_draw = -1;  // LARECOMP_GPUPROF_DRAWS=1: a mark before every draw, and the time per fragment shader
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= GP_MAX - 1) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    static uint64_t t[GP_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof(uint64_t) * (size_t)gp_n, t, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        // (per-draw mode: the draws' rows are summed per fragment shader below; each pass row then holds only what comes
        // before its first draw)
        static struct { uint64_t fs; double ms; int n; } agg[256];
        int nagg = 0;
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            unsigned long long fs;
            if (gp_per_draw > 0 && sscanf(gp_label[i], "draw fs %llx", &fs) == 1) {
                int k = 0;
                while (k < nagg && agg[k].fs != fs) k++;
                if (k == nagg && nagg < 256) { agg[nagg].fs = fs; agg[nagg].ms = 0; agg[nagg].n = 0; nagg++; }
                if (k < nagg) { agg[k].ms += ms; agg[k].n++; }
                continue;
            }
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
        for (int a = 0; a < nagg; a++)  // (largest first)
            for (int b = a + 1; b < nagg; b++)
                if (agg[b].ms > agg[a].ms) { __typeof__(agg[0]) x = agg[a]; agg[a] = agg[b]; agg[b] = x; }
        for (int a = 0; a < nagg && a < 20; a++)
            LOG("[gpuprof] fs %016llx: %6.3f ms %5.1f%% over %d draws\n", (unsigned long long)agg[a].fs, agg[a].ms,
                100 * agg[a].ms / (total > 0 ? total : 1), agg[a].n);
    }
    gp_n = 0;
}

static void pt_check_submit(uint64_t ns);  // (write tracking: off at run time when it slows submission, below)

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    VK_CHECK(vkEndCommandBuffer(s->main));
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    uint64_t submit_ns;
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
        const uint64_t bytes = stat_upload_bytes - debug_upload_accounted;
        debug_upload_accounted = stat_upload_bytes;
        const uint64_t event = fe3h_debug_event_begin(bytes ? DEBUG_EVENT_UPLOAD_SUBMIT : DEBUG_EVENT_QUEUE_SUBMIT, bytes);
        uint64_t t0 = SDL_GetTicksNS();
        VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, VK_NULL_HANDLE);
        submit_ns = SDL_GetTicksNS() - t0;
        fe3h_debug_event_end(event);
        if (sr == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
        VK_CHECK(sr);
        fe3h_debug_span(DEBUG_SUBMIT, submit_ns);
        s->debug_gpu_epoch = s->ts ? fe3h_debug_gpu_submit(s->seq, renderer_present_count() + 1) : 0;
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    cur_sub = (cur_sub + 1) % SUBS;  // (with submit_seq: renderer_fence_seq reads both)
    pthread_mutex_unlock(&seq_lock);
    pending_upload_bytes = 0;
    pt_check_submit(submit_ns);
    stat_flushes++;
    cum_submits++;
    ring_retire();
    vk_collect_dead();
}

// One guest thread at a time in the backend. Every NVN queue submits on the guest thread that owns it, and Three Houses
// uses more than one, but the backend keeps a single set of execution state (subs[] and their open command buffers,
// the bound state `st`, the render pass): two threads in it at once recorded into a command buffer the other had just
// ended (vkCmdCopyBufferToImage outside the recording state; vkEndCommandBuffer -13). Recursive: execution submits,
// presenting draws. Only GPU waits happen inside, never a wait on another guest thread.
static pthread_mutex_t backend_mu;
static pthread_once_t backend_mu_once = PTHREAD_ONCE_INIT;
static _Atomic bool backend_stopping;
static __thread int backend_lock_depth;
static void backend_mu_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&backend_mu, &a);
    pthread_mutexattr_destroy(&a);
}
void vk_backend_lock(void) {
    pthread_once(&backend_mu_once, backend_mu_init);
    if (backend_lock_depth == 0) {
        while (atomic_load_explicit(&backend_stopping, memory_order_acquire)) SDL_Delay(1);
    }
    pthread_mutex_lock(&backend_mu);
    backend_lock_depth++;
}
void vk_backend_unlock(void) {
    backend_lock_depth--;
    pthread_mutex_unlock(&backend_mu);
}
// Hold off new backend entries from other threads and wait up to timeout_ms for any in-flight backend call to finish.
// Leaves backend_mu locked on success so no further submissions or presents race vkDeviceWaitIdle during exit.
bool vk_backend_stop(uint64_t timeout_ms) {
    pthread_once(&backend_mu_once, backend_mu_init);
    atomic_store_explicit(&backend_stopping, true, memory_order_release);
    uint64_t deadline = SDL_GetTicksNS() + timeout_ms * 1000000ull;
    for (;;) {
        if (pthread_mutex_trylock(&backend_mu) == 0) {
            backend_lock_depth++;
            return true;
        }
        if (SDL_GetTicksNS() >= deadline) return false;
        SDL_Delay(1);
    }
}

void vk_sync_pending_for_present(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq == submit_seq + 1 && s->main_begun) vk_full_barrier(s->main);
}

void renderer_submit(void) {
    vk_backend_lock();
    vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vk_backend_unlock();
}

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    renderer_submit();
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
}

void renderer_queue_finish(uint64_t queue) {
    vk_backend_lock();
    int i = q_sync_find(queue);
    bool need = q_sync_overflow || (i >= 0 && q_sync_tab[i].needs_sync);
    if (i >= 0) q_sync_tab[i].needs_sync = false;
    vk_backend_unlock();
    if (!need) return;
    renderer_sync();
}

void renderer_queue_finalize(uint64_t queue) {
    vk_backend_lock();
    int i = q_sync_find(queue);
    if (i >= 0) {
        q_sync_tab[i] = q_sync_tab[--q_sync_n];
    }
    vk_backend_unlock();
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    Sub *s = &subs[cur_sub];
    // A reused slot still has its old begun flags until sub() prepares it. An empty queue fence must refer to the
    // last submission, not a future value that submit's empty-work fast path will never signal. (Upstream LAS
    // Recomp 37b7ff6, huangjianqin.)
    bool pending = s->seq == submit_seq + 1 && (s->main_begun || s->upload_begun);
    uint64_t q = submit_seq + (pending ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    if (seq > s) {
        vk_backend_lock();
        Sub *cur = &subs[cur_sub];
        if (cur->seq == submit_seq + 1 && (cur->main_begun || cur->upload_begun) && cur->seq <= seq)
            vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
        pthread_mutex_lock(&seq_lock);
        s = submit_seq;
        pthread_mutex_unlock(&seq_lock);
        vk_backend_unlock();
    }
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    Sub *s = sub();
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 16) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024}};
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = (uint32_t)(sizeof sizes / sizeof sizes[0]), .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) return set;
        s->cur_pool++;
    }
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed. Without resizable BAR the device-local host-visible memory is a
// small window (256 MB on a GTX 1060): once it's full, later chunks go to system memory (upstream LAS Recomp's issue
// #45: it stopped the game with "out of device memory"; ce34064 / 5024f72 / 519dfe1 / 7069cc5 there).
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    static bool sysmem;  // (the device-local window ran out: system memory from then on)
    // Without resizable BAR the device-local host-visible window is ~256 MB, shared with other programs and the driver:
    // two 64 MB chunks took 128 of its 132 MB in use while its budget fell to 81 MB (RTX 3080 Ti), and a GTX 1060 ran
    // out (issue #45). A chunk goes there only while the window's use stays under half its budget; past that, system
    // memory (~1 ms more GPU time a frame on a 3080 Ti at 1x). The first chunks, which most frames use, stay fast.
    // LARECOMP_VK_RING_BAR=1: no budget check.
    bool spill = false;
    if (!sysmem && !getenv("LARECOMP_VK_RING_BAR")) {
        uint32_t type;
        if (vmaFindMemoryTypeIndexForBufferInfo(g_vk.vma, &bi, &ai, &type) == VK_SUCCESS) {
            const VkPhysicalDeviceMemoryProperties *mp;
            vmaGetMemoryProperties(g_vk.vma, &mp);
            uint32_t heap = mp->memoryTypes[type].heapIndex;
            VmaBudget bud[VK_MAX_MEMORY_HEAPS];
            vmaGetHeapBudgets(g_vk.vma, bud);
            // (only a small window: with resizable BAR the heap is all of VRAM, where textures and other programs'
            // use would push the ring out for nothing - those GPUs keep the ring where it always was)
            spill = (mp->memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                    mp->memoryHeaps[heap].size < (2ull << 30) && bud[heap].usage + size > bud[heap].budget / 2;
            static bool logged;
            if (spill && !logged) {
                logged = true;
                LOG("[vk] transient ring: device-local window %llu of %llu MB budget in use: new chunks in system memory\n",
                    (unsigned long long)(bud[heap].usage >> 20), (unsigned long long)(bud[heap].budget >> 20));
            }
        }
    }
    if (sysmem || spill || getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VkResult r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    bool moved = false;
    // (a driver may report the full window as out of host memory too; if memory is really gone, the retry fails as well)
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) && ai.usage != VMA_MEMORY_USAGE_AUTO_PREFER_HOST) {
        LOG("[vk] transient ring: device-local memory full after %d chunks, system memory from now on\n", nchunks);
        vk_log_memory("ring chunk failed");
        sysmem = moved = true;
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    }
    if (r != VK_SUCCESS) {  // (system memory too: vk_transient waits for a chunk to come free instead - issue #45)
        LOG("[vk] transient ring: no memory for chunk %d (%llu MB, error %d)\n", nchunks, (unsigned long long)(size >> 20), r);
        vk_log_memory("ring chunk failed");
        return -1;
    }
    c->ptr = info.pMappedData;
    c->size = size;
    static bool spilled;  // (the first chunk in system memory: logged too)
    if (!nchunks || moved || (spill && !spilled)) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        if (spill) spilled = true;
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            pending_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    if (pick < 0) {  // no memory for another chunk (a GTX 1060 with 6 GB: issue #45): wait for the work already submitted,
        // which frees the chunks only it used, and take one of those (the recording in progress keeps its own)
        vk_wait_seq(submit_seq);
        done = vk_completed_seq();
        for (int i = 0; i < nchunks; i++)
            if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
        if (pick < 0) FATAL("the graphics card ran out of memory for uploads (%llu MB needed, %d chunks in use)\n",
                            (unsigned long long)(size >> 20), nchunks);
        static int nlog;
        if (nlog++ < 5) LOG("[vk] transient ring: reused chunk %d after waiting for the GPU\n", pick);
    }
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    pending_upload_bytes += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; } gcopy[GCOPY_TAB];
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; }
static VkSpan guest_copy(uint64_t addr, uint64_t size) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    if (gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size) return gcopy[slot].span;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s;
    return s;
}

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// LARECOMP_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static Job *ljobs_head, *ljobs_tail;  // low priority (prewarm, below): taken when nothing else is waiting
static _Atomic int jobs_queued, jobs_running, nworkers;  // (high-priority jobs; the stats line and wait_built)
static Job *heavy_head, *heavy_tail;  // builds of very large shaders: their own thread (heavy_worker), so a driver
static pthread_cond_t heavy_cond = PTHREAD_COND_INITIALIZER;  // compile taking minutes can't hold up the others
#define NHEAVY 3                      // (one driver compile that never ends doesn't hold up the other large ones)
static _Atomic uint64_t heavy_since[NHEAVY];  // when each heavy thread's current build started (0: idle)
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

// Builds finishing (a program's or pipeline's state leaving 0) wake the draws waiting for them (wait_built)
static pthread_mutex_t built_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t built_cond = PTHREAD_COND_INITIALIZER;
static void set_state(_Atomic int *state, int v) {
    pthread_mutex_lock(&built_lock);
    atomic_store(state, v);
    pthread_cond_broadcast(&built_cond);
    pthread_mutex_unlock(&built_lock);
}

static void *worker(void *a) {
    (void)a;
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head && !ljobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j;
        if (jobs_head) {
            j = jobs_head;
            jobs_head = j->next;
            if (!jobs_head) jobs_tail = NULL;
            atomic_fetch_sub(&jobs_queued, 1);
        } else {
            j = ljobs_head;
            ljobs_head = j->next;
            if (!ljobs_head) ljobs_tail = NULL;
        }
        pthread_mutex_unlock(&jobs_lock);
        atomic_fetch_add(&jobs_running, 1);
        j->fn(j->arg);
        atomic_fetch_sub(&jobs_running, 1);
        free(j);
    }
    return NULL;
}

static void *heavy_worker(void *a) {
    int slot = (int)(intptr_t)a;
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!heavy_head) pthread_cond_wait(&heavy_cond, &jobs_lock);
        Job *j = heavy_head;
        heavy_head = j->next;
        if (!heavy_head) heavy_tail = NULL;
        pthread_mutex_unlock(&jobs_lock);
        uint64_t t0 = SDL_GetTicksNS(), c0 = 0, c1 = 0, x;
        bool mem = plat_memory(&c0, &x, &x, &x);
        atomic_store(&heavy_since[slot], t0);
        j->fn(j->arg);
        atomic_store(&heavy_since[slot], 0);
        // (how long the driver took, and the commit size around it: other builds may overlap, so a guide only)
        if (mem && plat_memory(&c1, &x, &x, &x))
            LOG("[shader] large shader built in %.1f s, commit %llu -> %llu MB\n", (SDL_GetTicksNS() - t0) / 1e9,
                (unsigned long long)(c0 >> 20), (unsigned long long)(c1 >> 20));
        free(j);
    }
    return NULL;
}

static bool sync_shaders(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_SYNC_SHADERS") != NULL;
    return v;
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}
static bool sync_shaders(void);
static void run_translate(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) { started = true; pthread_t t; pthread_create(&t, NULL, translator, NULL); }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&tjobs_lock);
    if (tjobs_tail) tjobs_tail->next = j; else tjobs_head = j;
    tjobs_tail = j;
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

static void start_workers(void) {
    // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
    int n = SDL_GetNumLogicalCPUCores() - 4;
    if (n < 4) n = 4;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
    atomic_store(&nworkers, n);
    for (int i = 0; i < NHEAVY; i++) { pthread_t t; pthread_create(&t, NULL, heavy_worker, (void *)(intptr_t)i); }
}
static pthread_once_t workers_once = PTHREAD_ONCE_INIT;

static void run_job_at(void (*fn)(void *), void *arg, bool low) {
    if (sync_shaders()) { fn(arg); return; }
    pthread_once(&workers_once, start_workers);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    Job **head = low ? &ljobs_head : &jobs_head, **tail = low ? &ljobs_tail : &jobs_tail;
    if (*tail) (*tail)->next = j; else *head = j;
    *tail = j;
    if (!low) atomic_fetch_add(&jobs_queued, 1);
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}
static void run_job(void (*fn)(void *), void *arg) { run_job_at(fn, arg, false); }
// At the head of the normal queue: the second half of work already under way (a program's fragment library), so it
// doesn't wait behind every job queued since
static void run_job_front(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    pthread_once(&workers_once, start_workers);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg;
    pthread_mutex_lock(&jobs_lock);
    j->next = jobs_head;
    jobs_head = j;
    if (!jobs_tail) jobs_tail = j;
    atomic_fetch_add(&jobs_queued, 1);
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}
static void run_heavy_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    pthread_once(&workers_once, start_workers);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (heavy_tail) heavy_tail->next = j; else heavy_head = j;
    heavy_tail = j;
    pthread_cond_signal(&heavy_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// Builds slower than a quarter second are logged (what, how long, where the time went)
static void slow_build_log(const char *what, uint64_t code, uint32_t insts, uint64_t t0, uint64_t t_spirv) {
    uint64_t t1 = SDL_GetTicksNS();
    if (t1 - t0 < 250000000ull) return;
    static _Atomic int nlog;
    if (atomic_fetch_add(&nlog, 1) < 40)
        LOG("[shader] slow build: %s %llx (%u instructions) %.2f s (GLSL to SPIR-V %.2f s, driver %.2f s)\n", what,
            (unsigned long long)code, insts, (t1 - t0) / 1e9, (t_spirv - t0) / 1e9, (t1 - t_spirv) / 1e9);
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;           // what draws / dispatches use: stage_prog combined (bind_program)
    NvnProgram *stage_prog[6];     // bound per stage: vertex, fragment, geometry, tess control, tess eval, compute
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// ================================================================== waiting for shaders being built
// A draw (or dispatch) whose program or pipeline is still building used to be skipped: things popped in a frame or
// more later, every time something was first seen. With the translations, SPIR-V and pipelines kept on disk most
// builds take a millisecond or two, so the draw waits for them instead, up to a budget a frame (the menu's "Wait for
// shaders": Full 50 ms, Balanced 4 ms, Off none) - past it the frame goes on and the rest are skipped as before.
// A build still not done after a whole frame's budget of waiting is a long one (a driver compile never seen before):
// it isn't waited for again - its draws are skipped until it's ready, instead of each frame losing its budget to it.
static _Atomic uint64_t wait_budget_ns, stat_build_wait_ns;
static uint64_t wait_frame_ns;
static void wait_budget_reset(void) {
    static const uint64_t budget_ms[3] = {0, 4, 50};  // (Off, Balanced, Full)
    wait_frame_ns = budget_ms[g_settings.shader_wait % 3] * 1000000ull;
    atomic_store(&wait_budget_ns, wait_frame_ns);
}
// true when ready (state 1), after waiting for it to finish building within the frame's budget. waited_ns: the
// object's own total so far.
static bool wait_built(_Atomic int *state, uint64_t *waited_ns) {
    int s = atomic_load(state);
    if (s != 0) return s == 1;
    uint64_t left = atomic_load(&wait_budget_ns);
    if (!left || *waited_ns >= wait_frame_ns) return false;
    if (atomic_load(&jobs_queued) > atomic_load(&nworkers)) return false;  // (a backlog: it won't be done in time)
    if (left > wait_frame_ns - *waited_ns) left = wait_frame_ns - *waited_ns;
    const uint64_t event = fe3h_debug_event_begin(DEBUG_EVENT_SHADER_WAIT, 0);
    uint64_t t0 = SDL_GetTicksNS(), el = 0;
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    uint64_t end = (uint64_t)dl.tv_sec * 1000000000ull + (uint64_t)dl.tv_nsec + left;
    dl.tv_sec = (time_t)(end / 1000000000ull);
    dl.tv_nsec = (long)(end % 1000000000ull);
    pthread_mutex_lock(&built_lock);
    while ((s = atomic_load(state)) == 0)
        if (pthread_cond_timedwait(&built_cond, &built_lock, &dl)) { s = atomic_load(state); break; }
    pthread_mutex_unlock(&built_lock);
    fe3h_debug_event_end(event);
    el = SDL_GetTicksNS() - t0;
    *waited_ns += el;
    uint64_t all = atomic_load(&wait_budget_ns);
    atomic_store(&wait_budget_ns, el < all ? all - el : 0);
    atomic_fetch_add(&stat_build_wait_ns, el);
    return s == 1;
}

// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    wait_budget_reset();  // (each frame: its own budget for waiting on shaders)
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

const char *renderer_stats(void) {
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d, fbcopy %llu, upload %.1fMB",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0);
    {  // translations this period: from the disk cache / translated (and the translator's time)
        uint64_t hit = atomic_exchange(&xlat_hits, 0), miss = atomic_exchange(&xlat_misses, 0), ns = atomic_exchange(&xlat_ns, 0);
        if (hit || miss) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", xlat %llu cached / %llu new %.0fms", (unsigned long long)hit,
                     (unsigned long long)miss, ns / 1e6);
        }
        for (int i = 0; i < NHEAVY; i++) {
            uint64_t hs = atomic_load(&heavy_since[i]);
            static uint64_t hs_logged[NHEAVY];
            if (hs && hs != hs_logged[i] && SDL_GetTicksNS() - hs > 10000000000ull) {
                hs_logged[i] = hs;
                LOG("[shader] a large compute shader has been building for over 10 s\n");
            }
        }
        int q = atomic_load(&jobs_queued);
        if (q) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", %d builds queued", q);
        }
        uint64_t w = atomic_exchange(&stat_build_wait_ns, 0);
        if (w) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", waited %.0fms for shaders", w / 1e6);
        }
        // first-use build timing (above xlat_hits): this period's steps, then the session's totals
        uint64_t sh, sn, sns;
        vk_spirv_stats(&sh, &sn, &sns);
        uint64_t mns = atomic_exchange(&bt_mod_ns, 0), pn = atomic_exchange(&bt_pipe_n, 0), pns = atomic_exchange(&bt_pipe_ns, 0),
                 ps = atomic_exchange(&bt_pipe_slow, 0), psns = atomic_exchange(&bt_pipe_slow_ns, 0),
                 cn = atomic_exchange(&bt_cs_n, 0), cns = atomic_exchange(&bt_cs_ns, 0),
                 wn = atomic_exchange(&bt_warm_n, 0), wns = atomic_exchange(&bt_warm_ns, 0);
        if (sn || pn || cn) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,
                     ", spirv %llu new %.0fms, modules %.0fms, pipelines %llu %.0fms (%llu over 10ms), compute %llu %.0fms",
                     (unsigned long long)sn, sns / 1e6, mns / 1e6, (unsigned long long)pn, pns / 1e6, (unsigned long long)ps,
                     (unsigned long long)cn, cns / 1e6);
        }
        if (wn) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", prewarm pipelines %llu %.0fms", (unsigned long long)wn, wns / 1e6);
        }
        // (LARECOMP_VK_GPL) libraries built, pipelines linked on the drawing thread, full builds replacing linked ones
        uint64_t ln = atomic_exchange(&bt_lib_n, 0), lns = atomic_exchange(&bt_lib_ns, 0), kn = atomic_exchange(&bt_link_n, 0),
                 kns = atomic_exchange(&bt_link_ns, 0), on = atomic_exchange(&bt_opt_n, 0), ons = atomic_exchange(&bt_opt_ns, 0);
        if (ln || kn || on) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", gpl libraries %llu %.0fms, linked %llu %.1fms, full behind links %llu %.0fms",
                     (unsigned long long)ln, lns / 1e6, (unsigned long long)kn, kns / 1e6, (unsigned long long)on, ons / 1e6);
        }
        static struct { uint64_t xn, xns, xh, sn, sns, sh, mns, pn, pns, ps, psns, cn, cns, wn, wns, wait, ln, lns, kn, kns, on, ons; } T;
        T.xn += miss; T.xns += ns; T.xh += hit; T.sn += sn; T.sns += sns; T.sh += sh; T.mns += mns; T.pn += pn; T.pns += pns;
        T.ps += ps; T.psns += psns; T.cn += cn; T.cns += cns; T.wn += wn; T.wns += wns; T.wait += w;
        T.ln += ln; T.lns += lns; T.kn += kn; T.kns += kns; T.on += on; T.ons += ons;
        static uint64_t logged_sum;
        static double logged_t = -100;
        uint64_t sum = T.xn + T.sn + T.pn + T.cn + T.wn + T.wait + T.ln + T.kn + T.on + stat_skip_tot[SK_PROG] + stat_skip_tot[SK_PROG_MIRROR] +
                       stat_skip_tot[SK_PIPE] + stat_skip_tot[SK_CS_PROG];
        double now = SDL_GetTicks() / 1000.0;
        if (sum != logged_sum && now - logged_t >= 10.0) {
            logged_sum = sum;
            logged_t = now;
            LOG("[shader] totals t=%.0f: translated %llu %.1f s (%llu cached), SPIR-V %llu new %.1f s (%llu cached), modules "
                "%.1f s, pipelines %llu %.1f s (%llu over 10 ms, %.1f s of it), compute %llu %.1f s, prewarm pipelines %llu "
                "%.1f s; waited %.1f s; draws skipped: program %llu, pipeline %llu, compute %llu\n", now,
                (unsigned long long)T.xn, T.xns / 1e9, (unsigned long long)T.xh, (unsigned long long)T.sn, T.sns / 1e9,
                (unsigned long long)T.sh, T.mns / 1e9, (unsigned long long)T.pn, T.pns / 1e9, (unsigned long long)T.ps,
                T.psns / 1e9, (unsigned long long)T.cn, T.cns / 1e9, (unsigned long long)T.wn, T.wns / 1e9, T.wait / 1e9,
                (unsigned long long)(stat_skip_tot[SK_PROG] + stat_skip_tot[SK_PROG_MIRROR]),
                (unsigned long long)stat_skip_tot[SK_PIPE], (unsigned long long)stat_skip_tot[SK_CS_PROG]);
            if (g_vk.gpl)
                LOG("[shader] totals t=%.0f, pipeline libraries: %llu libraries %.1f s (%llu reused), %llu pipelines linked "
                    "%.2f s, %llu full builds behind links %.1f s\n", now, (unsigned long long)T.ln, T.lns / 1e9,
                    (unsigned long long)atomic_load(&bt_lib_reused), (unsigned long long)T.kn,
                    T.kns / 1e9, (unsigned long long)T.on, T.ons / 1e9);
        }
    }
    stat_feedback_copies = stat_upload_bytes = 0;
    debug_upload_accounted = 0;
    if (gc_count) {
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, ", heap chunks %d (%llu MB, %llu new), %llu misses", gc_count,
                 (unsigned long long)gc_count << (MAXWELL_GMEM_CHUNK_SHIFT - 20), (unsigned long long)stat_gc_new, (unsigned long long)stat_gc_misses);
        stat_gc_new = stat_gc_misses = 0;
    }
    if (stat_skipped) {
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | skipped:");
        for (int i = 0; i < SK_N; i++)
            if (stat_skip_why[i]) {
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, " %s %llu", skip_names[i], (unsigned long long)stat_skip_why[i]);
            }
    }
    memset(stat_skip_why, 0, sizeof stat_skip_why);
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < (int)(sizeof prof_end_line / sizeof *prof_end_line); l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu);
        stat_counters_gpu = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu", (unsigned long long)prof_tex_watch_skips);
            prof_tex_watch_skips = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

// nvnCommandBufferBindProgram(cmd, program, stages) binds a program to the given stages only (NVNshaderStageBits:
// vertex 1, fragment 2, geometry 4, tess control 8, tess eval 16, compute 32 - the stages[] index order). Link's
// Awakening binds one program for everything; Three Houses binds vertex and fragment programs separately, so the last
// one bound (a fragment-only program) was used for every stage and its draws were skipped. When the bound stages come
// from more than one program, draws use a combined program, made once per set of shader code addresses.
#define MERGED_TAB 4096
static struct { uint64_t code[6]; NvnProgram *prog; } merged_tab[MERGED_TAB];
static NvnProgram *combined_program(void) {
    NvnProgram *one = NULL;
    bool same = true;
    for (int i = 0; i < 6; i++) {
        NvnProgram *p = st.stage_prog[i];
        if (!p) continue;
        if (!one) one = p;
        else if (p != one) same = false;
    }
    if (same) return one;  // (the usual case: the program as bound, its backend caches intact)
    uint64_t code[6], h = 1469598103934665603ull;
    for (int i = 0; i < 6; i++) {
        code[i] = st.stage_prog[i] ? st.stage_prog[i]->stages[i].code_addr : 0;
        h = (h ^ code[i]) * 1099511628211ull;
    }
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (MERGED_TAB - 1);
    for (int n = 0; n < MERGED_TAB; n++, slot = (slot + 1) & (MERGED_TAB - 1)) {
        if (merged_tab[slot].prog && !memcmp(merged_tab[slot].code, code, sizeof code)) return merged_tab[slot].prog;
        if (!merged_tab[slot].prog) {
            NvnProgram *m = calloc(1, sizeof *m);
            if (!m) return one;
            for (int i = 0; i < 6; i++) {
                if (!st.stage_prog[i]) continue;
                m->stages[i] = st.stage_prog[i]->stages[i];
                m->stages[i].backend = NULL;
                m->stage_mask |= 1u << i;
            }
            memcpy(merged_tab[slot].code, code, sizeof code);
            merged_tab[slot].prog = m;
            return m;
        }
    }
    static bool warned;
    if (!warned) { warned = true; LOG("[vk] combined program table full\n"); }
    return one;
}
static void bind_program(NvnProgram *p, uint32_t stages) {
    if (!stages) stages = p ? p->stage_mask : 0;  // (no stage bits given: the program's own stages)
    for (int i = 0; i < 6; i++)
        if (stages & (1u << i)) st.stage_prog[i] = p && (p->stage_mask & (1u << i)) ? p : NULL;
    st.program = combined_program();
}

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

void vk_exec_init(void) {
    prof = getenv("LARECOMP_VK_PROF") != NULL;
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
    maxwell_gmem_lazy = g_vk.gmem_lazy;
    maxwell_discard_terminate = !(getenv("LARECOMP_KIL_DEMOTE") && atoi(getenv("LARECOMP_KIL_DEMOTE")));
    maxwell_tex_lod0 = getenv("LARECOMP_TEX_LOD0") && atoi(getenv("LARECOMP_TEX_LOD0"));
    if (getenv("LARECOMP_FP16_SNAP")) maxwell_fp16_snap = atoi(getenv("LARECOMP_FP16_SNAP"));
    maxwell_vs_raw_attribs = getenv("LARECOMP_VK_RAW_ATTRIBS") && atoi(getenv("LARECOMP_VK_RAW_ATTRIBS"));
    if (maxwell_vs_raw_attribs)
        LOG("[shader] raw vertex inputs (LARECOMP_VK_RAW_ATTRIBS=1): formats decoded in the vertex shaders, per draw\n");
    LOG("[shader] fragment positions into half math: %s\n", maxwell_fp16_snap == 0 ? "as is (LARECOMP_FP16_SNAP=0)" :
        maxwell_fp16_snap == 1 ? "snapped where only half math uses them (LARECOMP_FP16_SNAP=1)" : "snapped wherever half math uses them");
    if (maxwell_tex_lod0) LOG("[shader] LARECOMP_TEX_LOD0: fragment shaders read textures at full detail, no derivatives\n");
    if (g_vk.gmem_lazy) LOG("[vk] guest heap for shaders: chunks imported as the game uses them%s\n",
                            getenv("LARECOMP_VK_GMEM_LAZY") ? " (LARECOMP_VK_GMEM_LAZY)" : "");
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static uint32_t tex_wh[2][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static int debug_pass_no;

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[4];  // db: slope, constant, clamp, 24-bit-as-float
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
// (debug frames) the attachments of the pass in progress: st.rt already holds the next pass's when this one ends
static NvnTexture *dbg_color[8], *dbg_depth;
static int dbg_ncolor;

// Upscalers: the debug-frame dump of a pass uses the attachments begin_pass() saved (dbg_*), not st.rt: the
// upscaler's cut ends a pass from inside draw_(), when st.rt already holds the next draw's targets.
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line >= 0 && line < (int)(sizeof prof_end_line / sizeof *prof_end_line)) prof_end_line[line]++;
    vkCmdEndRendering(vk_cmd());
    in_pass = false;
    struct { int ncolor; NvnTexture *color[8], *depth; } rt = {dbg_ncolor, {0}, dbg_depth};
    memcpy(rt.color, dbg_color, sizeof rt.color);
    if (g_debug_frame && rt.ncolor && rt.color[0] && rt.color[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        renderer_save_texture_tex(rt.color[0]->backend, path);
        path[strlen(path) - 4] = 0;
        for (int i = 1; i < rt.ncolor && i < 8; i++) {  // the other color targets: build/pass_NNN_c<i>.png
            if (!rt.color[i] || !rt.color[i]->backend) continue;
            char p2[280];
            snprintf(p2, sizeof p2, "%s_c%d.png", path, i);
            renderer_save_texture_tex(rt.color[i]->backend, p2);
        }
        if (rt.depth && rt.depth->backend) {  // its depth / stencil too: build/pass_NNN_d.png, _s.png
            void renderer_save_depth_tex(TexBackend *b, const char *prefix);
            renderer_save_depth_tex(rt.depth->backend, path);
        }
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

static bool ui_plain_view(NvnTexture *t, const NvnTextureView *v, bool has) {
    if (!t || !has) return true;
    // Attachment views select one level/layer in vk_view, regardless of the requested range count.
    // The promoted allocation itself is checked to have exactly one level/layer.
    if (((v->setmask & 1) && v->base_level) || ((v->setmask & 2) && v->min_layer)) return false;
    TexBackend *b = t->backend;
    if (!(v->setmask & 4) || !b || (b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) ||
        vk_format(t->format) != b->format) return true;  // vk_view ignores format overrides on these images
    VkFormat f = vk_format(v->format), base = b->format;
    return f == base ||
           ((f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB) &&
            (base == VK_FORMAT_R8G8B8A8_UNORM || base == VK_FORMAT_R8G8B8A8_SRGB)) ||
           ((f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB) &&
            (base == VK_FORMAT_B8G8R8A8_UNORM || base == VK_FORMAT_B8G8R8A8_SRGB));
}

static void ui_prepare(bool draw) {
    if (!ups_ui_requested()) {
        if (draw) ups_ui_touch();
        return;
    }
    NvnTexture *c = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (ups_ui_active())
        for (int i = 1; i < st.rt.ncolor; i++) ups_ui_access(st.rt.color[i], "promoted target in MRT");
    bool plain = ui_plain_view(c, &st.rt.cview[0], st.rt.has_cview[0]) &&
                 ui_plain_view(st.rt.depth, &st.rt.dview, st.rt.has_dview);
    ups_ui_prepare(c, st.rt.ncolor, st.rt.depth, plain, draw);
}

static TexBackend *ui_attachment(NvnTexture *t) {
    return ups_ui_attachment(t, st.rt.ncolor ? st.rt.color[0] : NULL, st.rt.ncolor);
}

// Upscalers: also saves this pass's attachments (dbg_*) for the debug-frame dump made when the pass ends.
static void begin_pass(void) {
    ui_prepare(false);
    if (in_pass && !st.rt_dirty) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
    st.rt_dirty = false;
    dbg_ncolor = st.rt.ncolor < 8 ? st.rt.ncolor : 8;
    for (int i = 0; i < 8; i++) dbg_color[i] = i < dbg_ncolor ? st.rt.color[i] : NULL;
    dbg_depth = st.rt.depth;
    if (g_debug_frame) LOG("[pass] %03d begins\n", debug_pass_no);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);  // passes, copies and dispatches see each other's results
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        VkImageView v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        TexBackend *ui_b = ui_attachment(t);
        if (ui_b) {
            b = ui_b;
            static const VkComponentMapping id = {0};
            VkFormat fmt = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                         ? vk_format(st.rt.cview[i].format) : b->format;
            v = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, 0, 1, 0, 1, id, b->aspect);
        }
        if (!v) continue;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) {
            renderer_texture_scale(t, &pass_sx, &pass_sy);
            if (ui_b) { pass_sx = (float)b->width / t->width; pass_sy = (float)b->height / t->height; }
            w = ew;
        }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        TexBackend *ui_b = ui_attachment(st.rt.depth);
        if (ui_b) {
            b = ui_b;
            static const VkComponentMapping id = {0};
            v = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, b->aspect);
        }
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) { pass_sx = pass_sy = 1; minw = minh = 16; }
    pass_w = minw; pass_h = minh;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    vkCmdBeginRendering(cb, &ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    vkCmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static float ups_jx, ups_jy;  // this draw's jitter (temporal upscalers, upscale.h): render pixels, +y down
// Upscalers: draw_ turns the temporal jitter (ups_jx, ups_jy) into a clip-space offset that every translated vertex
// shader adds last (translate.c UJit): it moves the rasterised result whatever matrices the shader uses, which
// patching the camera matrix did not. (LARECOMP_JITTER_VIEWPORT=1: added to the viewport's x and y here, as before.)
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    vkCmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) vkCmdClearAttachments(cb, n, a, 1, &cr);
        if (index >= 0 && rect.offset.x == 0 && rect.offset.y == 0) {
            NvnTexture *t = st.rt.color[index];
            TexBackend *b = t ? t->backend : NULL;
            if (b && rect.extent.width == b->width && rect.extent.height == b->height &&
                !ui_attachment(t) && ui_plain_view(t, &st.rt.cview[index], st.rt.has_cview[index]))
                ups_ui_color_replaced(b->image);
        }
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
typedef struct {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    bool vs_uses_vid;
    uint64_t xh[2];     // the translations' cache hashes (cache/xlat): the program by content, 0 when not cached
    bool base_recorded; // already noted for the next session
    bool warm;          // prebuilt at launch (prewarm below)
    uint64_t list_h[2];  // (LARECOMP_SHADER_LIST=record) the shaders' code by hash, its size, where its constants start,
    uint32_t list_n[2], list_max[2];  // ... and the keys (kept apart: a prebuilt program has none of its own)
    ShaderKey list_vk, list_fk;
    bool list_based;     // (noted as a base program)
    uint64_t waited_ns; // draws' time waiting for it to build (wait_built)
    // (LARECOMP_VK_GPL) the shaders as pipeline libraries, built with the program (gpl_shader_lib): the vertex
    // shader's pre-rasterization library (filled polygons) and the fragment shader's; NULL: full builds only.
    // Shared between programs with the same shader (gpl_key: its SPIR-V); half: the per-stage layouts they are
    // built with; gpl_pending: the program's two library builds still running (the last one makes it ready).
    VkPipeline lib_vs, lib_fs;
    VkPipelineLayout half[2];
    uint64_t gpl_key[2][2];
    _Atomic int gpl_pending;
    uint64_t gpl_t[2];  // (compile_program's start and SPIR-V times, for the finishing job's slow-build log)
    _Atomic int state;  // 0 building, 1 ready, 2 failed
} Prog;

// Graphics layouts' push constants (vertex): the jitter (16 bytes), and with raw vertex inputs a format byte per input
static uint32_t jit_size(void) { return maxwell_vs_raw_attribs ? 48 : 16; }

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    // graphics: the vertex shaders' clip-space jitter (translate.c UJit, pushed by draw_); the same range in every
    // graphics layout, so a pushed value stays valid across pipeline changes
    const VkPushConstantRange jit = {VK_SHADER_STAGE_VERTEX_BIT, 0, jit_size()};
    bool gfx = (s0 & VK_SHADER_STAGE_VERTEX_BIT) != 0;
    // (LARECOMP_VK_GPL: independent sets, so per-shader libraries built with per-stage layouts link into it)
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .flags = gfx && g_vk.gpl ? VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT : 0,
                                     .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout, .pushConstantRangeCount = gfx ? 1u : 0u,
                                     .pPushConstantRanges = gfx ? &jit : NULL};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

// ================================================================== translations kept on disk
// A program's translation (ShaderInfo and its GLSL) depends only on the bytes the translator reads and the key, so it
// is kept in cache/xlat/<hash>.bin and reused by later sessions: the shaders met before skip the translator (one
// thread, its queue the main cause of the draws skipped on entering an area) and are ready a frame or two after first
// use instead of many. The SPIR-V (cache/spirv) and the driver's pipelines (cache/vk_pipelines.bin) were already
// kept. TRANSLATOR_ID (Makefile: a hash of translate.c and shader.h) keys a new translator to new entries.
// LARECOMP_VK_NO_XLAT_CACHE=1 turns it off.
#ifndef TRANSLATOR_ID
#define TRANSLATOR_ID "dev"
#endif
#define XLAT_MAGIC 0x54414C58u  // "XLAT"

static __thread bool xlat_old_brx;  // (list_match: keyed as before SCF_BAR / SCF_BRX were on by default)
static uint64_t xlat_hash(const uint8_t *blob, size_t n, int stage, const ShaderKey *key) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *p = TRANSLATOR_ID; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    // (and the translator's settings: denormals, the guest heap's place)
    uint64_t scf = maxwell_scf ? 1 : 0;  // (structured control flow: on, and which shaders)
    for (int i = 0; i < maxwell_scf_nonly; i++) scf = (scf ^ maxwell_scf_only[i]) * 0x100000001B3ull;
    if (maxwell_nan_scrub) scf = (scf ^ (maxwell_nan_find ? 0x46494E44ull : 0x4E414Eull)) * 0x100000001B3ull;  // (LARECOMP_NAN_SCRUB: and which shaders)
    for (int i = 0; i < maxwell_nan_nonly; i++) scf = (scf ^ maxwell_nan_only[i]) * 0x100000001B3ull;
    if (maxwell_ydir_fix) scf = (scf ^ 0x59444952ull) * 0x100000001B3ull;  // (LARECOMP_YDIR=0: not mixed in)
    if (maxwell_vs_raw_attribs) scf = (scf ^ 0x52415741ull) * 0x100000001B3ull;  // (LARECOMP_VK_RAW_ATTRIBS)
    if (maxwell_gmem_lazy) scf = (scf ^ 0x47434855ull) * 0x100000001B3ull;  // (the heap in chunks: the GLSL differs)
    if (!maxwell_discard_terminate) scf = (scf ^ 0x4B494C4Cull) * 0x100000001B3ull;  // (LARECOMP_KIL_DEMOTE)
    if (maxwell_tex_lod0) scf = (scf ^ 0x4C4F4430ull) * 0x100000001B3ull;  // (LARECOMP_TEX_LOD0)
    if (maxwell_fp16_snap != 2) scf = (scf ^ (0x46503136ull + (uint64_t)maxwell_fp16_snap)) * 0x100000001B3ull;  // (LARECOMP_FP16_SNAP)
    {   // (LARECOMP_CS_LMEM=0: compute local memory at 1 KB - a compute shader without a BRX is keyed on its code alone)
        static int cs_lmem = -1;
        if (cs_lmem < 0) cs_lmem = !getenv("LARECOMP_CS_LMEM") || atoi(getenv("LARECOMP_CS_LMEM")) != 0;
        if (!cs_lmem) scf = (scf ^ 0x43534c4dull) * 0x100000001B3ull;
    }
    {   // (LARECOMP_SCF_BAR=1: structured compute shaders with barriers; LARECOMP_SCF_BRX=1: with jump tables)
        // (only mixed in for a shader that has one: the others come out the same either way, and must keep their key. With
        // both on by default, every translation and prewarm record of earlier versions would have been lost otherwise)
        bool bar = false, brx = false;
        for (size_t i = 0; i < n / 8; i++) {
            uint64_t w;
            memcpy(&w, blob + i * 8, 8);
            if (i % 4 == 0) continue;  // (scheduling)
            bar |= (w & 0xfff8000000000000ull) == 0xf0a8000000000000ull;
            brx |= (w & 0xfff0000000000000ull) == 0xe250000000000000ull;
        }
        extern bool scf_bar;
        if (scf_bar && bar && !xlat_old_brx) scf = (scf ^ 0x53424152ull) * 0x100000001B3ull;
        extern bool scf_brx;  // (LARECOMP_SCF_BRX=1)
        if (scf_brx && brx && !xlat_old_brx) scf = (scf ^ 0x53425258ull) * 0x100000001B3ull;
        extern uint64_t scf_brx_only[16];
        extern int scf_brx_nonly;
        for (int i = 0; brx && i < scf_brx_nonly; i++) scf = (scf ^ scf_brx_only[i]) * 0x100000001B3ull;
        extern bool scf_dup;  // (LARECOMP_SCF_DUP=1)
        if (scf_dup) scf = (scf ^ 0x53445550ull) * 0x100000001B3ull;
    }
    uint64_t stats = maxwell_stats_all ? 1 : 0;  // (LARECOMP_SHADER_STATS: all, and which shaders)
    for (int i = 0; i < maxwell_stats_nonly; i++) stats = (stats ^ maxwell_stats_only[i]) * 0x100000001B3ull;
    uint64_t g[6] = {(uint64_t)stage | (uint64_t)maxwell_glsl_warp64 << 8 | (uint64_t)(maxwell_glsl_hw_h2f & 3) << 9,
                     maxwell_glsl_denorm_preserve, maxwell_gmem_base,
                     maxwell_gmem_size, scf, stats};
    for (size_t i = 0; i < sizeof g; i++) { h ^= ((const uint8_t *)g)[i]; h *= 0x100000001B3ull; }
    for (size_t i = 0; i < sizeof *key; i++) { h ^= ((const uint8_t *)key)[i]; h *= 0x100000001B3ull; }
    for (size_t i = 0; i < n; i++) { h ^= blob[i]; h *= 0x100000001B3ull; }
    return h;
}

// A program's cache key: xlat_hash of the bytes the translator reads. A program with a BRX also reads its jump table
// from the constants: keyed on those entries too (maxwell_brx_input), so it is cached and prewarmed like the others
// (it used to be translated again in every session, on the drawing thread: 40-70 ms in a battle on an RX 9070).
// 0: not cached.
static uint64_t xlat_key(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key) {
    size_t n = maxwell_input_size(blob, max_size, stage);
    if (n) return xlat_hash(blob, n, stage, key);
    static int all = -1;  // (LARECOMP_BRX_ALL_LABELS, debugging: the tables aren't read, so not cached this way)
    if (all < 0) all = getenv("LARECOMP_BRX_ALL_LABELS") && atoi(getenv("LARECOMP_BRX_ALL_LABELS"));
    if (all) return 0;
    uint64_t bh = 0;
    n = maxwell_brx_input(blob, max_size, stage, &bh);
    if (!n) return 0;
    uint64_t h = xlat_hash(blob, n, stage, key) ^ 0x42525854424c4521ull;  // ("BRXTBLE!": apart from the same code without)
    for (int i = 0; i < 8; i++) { h ^= (bh >> (8 * i)) & 0xff; h *= 0x100000001B3ull; }
    return h;
}

// The translations and the prewarm's records belong to one translator (TRANSLATOR_ID): another can't use them. They used
// to stay for good, and the prewarm went on building the pipelines of every earlier version at each launch (0187: about
// four in five of the translations on the RX 9070 PC). cache/translator.txt names the version the cache is of. At
// another version's first use it is set aside in cache/previous, and taken back if that version runs again (an older
// release, another branch); what was in there before is deleted. SPIR-V and pipeline caches go by content: they stay.
// A cache from before there was a translator.txt is taken as this version's: which it is can't be told.
#define CACHE_ID "cache/translator.txt"
static const char *const CACHE_SET[] = {"xlat", "warm.bin", "warm-raw.bin", "warm-base.bin", "warm-base-raw.bin", "warm_cs.bin"};
static bool cache_id_read(const char *path, char id[64]) {
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(id, 1, 63, f) : 0;
    if (f) fclose(f);
    id[n] = 0;
    id[strcspn(id, "\r\n")] = 0;
    return id[0] != 0;
}
static bool cache_id_write(const char *path, const char *id) {
    FILE *f = fopen(path, "wb");
    bool ok = f && fprintf(f, "%s\n", id) > 0;
    if (f && fclose(f)) ok = false;
    return ok;
}
static bool cache_move(const char *from, const char *to) {  // (false: something is still there)
    bool ok = true;
    for (size_t i = 0; ok && i < sizeof CACHE_SET / sizeof *CACHE_SET; i++) {
        char a[96], b[96];
        struct stat sb;
        snprintf(a, sizeof a, "%s/%s", from, CACHE_SET[i]);
        snprintf(b, sizeof b, "%s/%s", to, CACHE_SET[i]);
        if (!stat(a, &sb)) ok = !rename(a, b);
    }
    return ok;
}
static void cache_empty(const char *dir) {  // (a folder of plain files)
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        char p[400];
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && snprintf(p, sizeof p, "%s/%s", dir, e->d_name) < (int)sizeof p) remove(p);
    }
    closedir(d);
    rmdir(dir);
}
static void *cache_discard(void *arg) {  // (thousands of files: not on the drawing thread)
    (void)arg;
    cache_empty("cache/discard/xlat");
    cache_empty("cache/discard");
    remove("cache/discard");  // (if it's a file)
    return NULL;
}
static void cache_version_check(void) {
    char id[64], prev[64];
    struct stat sb;
    mkdir("cache", 0755);
    if (!cache_id_read(CACHE_ID, id)) { cache_id_write(CACHE_ID, TRANSLATOR_ID); return; }
    if (strcmp(id, TRANSLATOR_ID)) {
        if (!stat("cache/discard", &sb)) cache_discard(NULL);  // (left by a session that ended meanwhile)
        bool back = cache_id_read("cache/previous/translator.txt", prev) && !strcmp(prev, TRANSLATOR_ID);
        bool ok = stat("cache/previous", &sb) || !rename("cache/previous", "cache/discard");
        if (ok) {
            mkdir("cache/previous", 0755);
            ok = cache_move("cache", "cache/previous") && cache_id_write("cache/previous/translator.txt", id);
        }
        if (ok && back) ok = cache_move("cache/discard", "cache");
        if (ok) ok = cache_id_write(CACHE_ID, TRANSLATOR_ID);
        LOG("[shader] cache: made by shader translator %s, this is %s: %s\n", id, TRANSLATOR_ID,
            !ok ? "couldn't set it aside, tried again at the next launch"
            : back ? "set aside in cache/previous; the one from last time is back in use"
                   : "set aside in cache/previous, a new one started");
    }
    if (!stat("cache/discard", &sb)) {
        pthread_t th;
        if (!pthread_create(&th, NULL, cache_discard, NULL)) pthread_detach(th);
    }
}
static pthread_once_t cache_once = PTHREAD_ONCE_INIT;  // (before anything reads or writes the files above)

static ShaderInfo *xlat_load(uint64_t h) {
    pthread_once(&cache_once, cache_version_check);
    char path[64];
    snprintf(path, sizeof path, "cache/xlat/%016llx.bin", (unsigned long long)h);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint32_t magic = 0, len = 0, size = 0;
    ShaderInfo *si = calloc(1, sizeof *si);
    bool ok = fread(&magic, 4, 1, f) == 1 && magic == XLAT_MAGIC && fread(&size, 4, 1, f) == 1 && size == sizeof *si &&
              fread(si, sizeof *si, 1, f) == 1 && fread(&len, 4, 1, f) == 1 && len < (16u << 20);
    if (ok) {
        si->msl = malloc(len + 1);
        ok = fread(si->msl, 1, len, f) == len;
        if (ok) si->msl[len] = 0;
    } else si->msl = NULL;
    fclose(f);
    if (!ok) { free(si->msl); free(si); return NULL; }
    return si;
}

static void xlat_store(uint64_t h, const ShaderInfo *si) {
    if (!si->msl) return;  // (failures aren't kept: a fixed translator retries them)
    pthread_once(&cache_once, cache_version_check);
    static bool made;
    if (!made) { made = true; mkdir("cache", 0755); mkdir("cache/xlat", 0755); }
    char path[64], tmp[72];
    snprintf(path, sizeof path, "cache/xlat/%016llx.bin", (unsigned long long)h);
    snprintf(tmp, sizeof tmp, "%s.%llx", path, (unsigned long long)(uintptr_t)si);  // (two threads, one entry)
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    ShaderInfo copy = *si;
    copy.msl = NULL;
    uint32_t magic = XLAT_MAGIC, size = sizeof copy, len = (uint32_t)strlen(si->msl);
    bool ok = fwrite(&magic, 4, 1, f) == 1 && fwrite(&size, 4, 1, f) == 1 && fwrite(&copy, sizeof copy, 1, f) == 1 &&
              fwrite(&len, 4, 1, f) == 1 && fwrite(si->msl, 1, len, f) == len;
    if (fclose(f) || !ok) { remove(tmp); return; }
    remove(path);
    if (rename(tmp, path)) remove(tmp);
}

// maxwell_translate through the disk cache (translate_lock taken here, around the translation only)
static ShaderInfo *translate_cached(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key, uint64_t *hash) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_XLAT_CACHE") != NULL;
    uint64_t h = off || maxwell_dbg_code ? 0 : xlat_key(blob, max_size, stage, key);  // (debugging: not cached)
    if (hash) *hash = h;
    ShaderInfo *si = h ? xlat_load(h) : NULL;
    if (si) { atomic_fetch_add(&xlat_hits, 1); return si; }
    uint64_t t0 = SDL_GetTicksNS();
    pthread_mutex_lock(&translate_lock);
    si = maxwell_translate(blob, max_size, stage, key);
    pthread_mutex_unlock(&translate_lock);
    if (si->scf_note[0])
        LOG("[scf] %s %016llx: %s\n", stage == STAGE_COMPUTE ? "cs" : stage == STAGE_VERTEX ? "vs" : "fs",
            (unsigned long long)si->scf_hash, si->scf_note);
    if (si->stats[0])
        LOG("[stats] %s %016llx: %s\n", stage == STAGE_COMPUTE ? "cs" : stage == STAGE_VERTEX ? "vs" : "fs",
            (unsigned long long)si->scf_hash, si->stats);
    atomic_fetch_add(&xlat_ns, SDL_GetTicksNS() - t0);
    atomic_fetch_add(&xlat_misses, 1);
    if (h) xlat_store(h, si);
    // (test, LARECOMP_LOG_KEYS=1) each new translation's key where it differs from the default --prepare-shaders uses:
    // a shader in both logs under the same hash with different keys is a variant the precompile missed
    static int log_keys = -1;
    if (log_keys < 0) log_keys = getenv("LARECOMP_LOG_KEYS") && atoi(getenv("LARECOMP_LOG_KEYS"));
    if (log_keys && si->msl && stage != STAGE_COMPUTE) {
        char b[512];
        int bn = 0;
        if (stage == STAGE_VERTEX) {
            int unread = 0;
            for (int i = 0; i < 32; i++) {
                if (!key->attr_kind[i]) continue;
                if (si->attr_mask & (1u << i))
                    bn += snprintf(b + bn, sizeof b - bn, " a%d %s", i, key->attr_kind[i] == 1 ? "sint" : "uint");
                else unread++;
            }
            if (unread) bn += snprintf(b + bn, sizeof b - bn, " (+%d unread integer inputs)", unread);
            LOG("[key] vs %016llx: integer inputs%s%s%s\n", (unsigned long long)si->scf_hash, bn ? ":" : ": none",
                b, key->depth_minus_one && !key->flip_y && !key->flip_x ? "" : " (depth / flip differ)");
        } else {
            for (int i = 0; i < 8; i++)
                if (key->rt_kind[i]) bn += snprintf(b + bn, sizeof b - bn, " rt%d %s", i, key->rt_kind[i] == 1 ? "sint" : "uint");
            LOG("[key] fs %016llx: vs outputs %08x, integer targets%s%s, buffer textures %08x%s\n",
                (unsigned long long)si->scf_hash, key->vs_out_mask, bn ? ":" : ": none", b, key_buf_mask(key),
                key->flip_y || key->flip_x ? " (flip differs)" : "");
        }
    }
    return si;
}

// (test) LARECOMP_GLSL_OVERRIDE=<file>: a fragment shader whose translation declares exactly the same bindings as <file>
// (its "layout(" lines) is built from <file> instead: for timing parts of one shader with edited copies of its saved
// GLSL (LARECOMP_SAVE_MSL; keep such files under build/, which git ignores).
static char *layout_lines(const char *src) {
    size_t n = 0, cap = strlen(src) + 1;
    char *o = malloc(cap);
    if (!o) return NULL;
    for (const char *l = src; l && *l;) {
        const char *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l) + 1 : strlen(l);
        if (!strncmp(l, "layout(", 7)) { memcpy(o + n, l, len); n += len; }
        l = e ? e + 1 : NULL;
    }
    o[n] = 0;
    return o;
}

static const char *glsl_override(const char *src) {
    static char *ov, *ov_layout;
    static int state = -1;
    if (state < 0) {
        state = 0;
        const char *path = getenv("LARECOMP_GLSL_OVERRIDE");
        FILE *f = path ? fopen(path, "rb") : NULL;
        if (path && !f) LOG("[override] %s: can't open\n", path);
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            ov = malloc((size_t)n + 1);
            if (ov && fread(ov, 1, (size_t)n, f) == (size_t)n) {
                ov[n] = 0;
                ov_layout = layout_lines(ov);
                state = ov_layout ? 1 : 0;
                LOG("[override] %s loaded (%ld bytes)\n", path, n);
            }
            fclose(f);
        }
    }
    if (state != 1) return src;
    char *l = layout_lines(src);
    bool same = l && !strcmp(l, ov_layout);
    free(l);
    if (!same) return src;
    static atomic_int nlog;
    if (atomic_fetch_add(&nlog, 1) < 4) LOG("[override] a fragment shader built from the override file\n");
    return ov;
}

// ================================================================== pipeline libraries (LARECOMP_VK_GPL, a test)
// The first-run stutter is mostly the driver building whole pipelines, one per program and render state (0089: 353
// pipelines, 34.9 s on a cold RX 9070). With VK_EXT_graphics_pipeline_library each shader is compiled once, as a
// library built with its program (gpl_shader_lib, shared by programs with the same shader); a pipeline is then a fast link of four libraries: those two, the
// vertex input and the colour output (small ones, per state: gpl_small_lib). The link happens on the drawing thread at
// the first draw that needs it (gpl_link), so no draw waits for the driver; with LARECOMP_VK_GPL=1 a full build then
// replaces the linked pipeline in the background (gpl_optimize: a linked pipeline can run slower). Not linked, built
// in full as before: line-mode draws, fragment shaders with per-sample inputs, any library or link that fails.
// Approach after TOTK PC Recomp's (runtime/vk_pipeline.c, MIT): per-stage layouts with independent sets, so a
// shader's library serves every program that uses the shader (gpl_shader_lib).
static VkPipelineDynamicStateCreateInfo gpl_dyn(void) {
    return (VkPipelineDynamicStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                              .dynamicStateCount = NDYN, .pDynamicStates = DYN};
}

// One library (flags: its part) from a create info that holds that part's state; NULL on failure
static VkPipeline gpl_create(VkGraphicsPipelineCreateInfo *pi, VkGraphicsPipelineLibraryFlagsEXT part, bool count) {
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                 .pNext = pi->pNext, .flags = part};
    pi->pNext = &gl;
    pi->flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    VkPipelineDynamicStateCreateInfo dy = gpl_dyn();
    pi->pDynamicState = &dy;
    VkPipeline l = VK_NULL_HANDLE;
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, pi, NULL, &l);
    if (count) { atomic_fetch_add(&bt_lib_n, 1); atomic_fetch_add(&bt_lib_ns, SDL_GetTicksNS() - t0); }
    if (r != VK_SUCCESS) {
        static _Atomic int nlog;
        if (atomic_fetch_add(&nlog, 1) < 8) LOG("[gpl] library (part %#x) not built: %d\n", (unsigned)part, r);
        return VK_NULL_HANDLE;
    }
    return l;
}

// ---- per-shader libraries (0092): a library depends on its shader alone, so programs sharing a shader share it.
// Each is built with a per-stage layout (the program's set for that stage, the other NULL, independent sets, the same
// push-constant range as make_layout) and keyed by its SPIR-V: the same SPIR-V reflects the same bindings, so the set
// layouts are identically defined. Built once by the first program that needs it; others wait for that build.
static VkPipelineLayout gpl_half_layout(Prog *p, int frag) {
    VkDescriptorSetLayout sets[2] = {frag ? VK_NULL_HANDLE : p->set_layout[0], frag ? p->set_layout[1] : VK_NULL_HANDLE};
    const VkPushConstantRange jit = {VK_SHADER_STAGE_VERTEX_BIT, 0, jit_size()};  // (as make_layout)
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT, .setLayoutCount = 2,
                                     .pSetLayouts = sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &jit};
    VkPipelineLayout l = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l) != VK_SUCCESS) l = VK_NULL_HANDLE;
    return l;
}

static void gpl_spirv_key(const uint32_t *spv, size_t nwords, int stage, uint64_t key[2]) {
    uint64_t a = 0xcbf29ce484222325ull ^ (uint64_t)stage, b = 0x84222325cbf29ce4ull + (uint64_t)stage;
    for (size_t i = 0; i < nwords; i++) {
        a = (a ^ spv[i]) * 0x100000001B3ull;
        b = (b ^ spv[i]) * 0x9E3779B97F4A7C15ull;
        b ^= b >> 29;
    }
    key[0] = a ? a : 1;
    key[1] = b ^ (uint64_t)nwords;
}

// One shader's library, built with the program's per-stage layout
static bool depth_clamp_on(void);  // (LARECOMP_DEPTH_CLAMP: below, with pipe_state)
static VkPipeline gpl_build_lib(Prog *p, int frag) {
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};  // (view mask 0)
    VkPipelineShaderStageCreateInfo stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pName = "main"};
    if (!frag) {
        stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
        stage.module = p->vs;
        VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .depthClampEnable = depth_clamp_on(),
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};  // (as pipe_state)
        // (VUID ...-pRasterizationState-09039 can be read as asking for the multisample state here: single-sampled, so
        // gpl_link links only single-sampled pipelines)
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkGraphicsPipelineCreateInfo pv = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 1,
                                           .pStages = &stage, .pViewportState = &vp, .pRasterizationState = &rs,
                                           .pMultisampleState = &ms, .layout = p->half[0]};
        return gpl_create(&pv, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, !in_prewarm);
    }
    stage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stage.module = p->fs;
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};  // (as pipe_state: all dynamic)
    VkGraphicsPipelineCreateInfo pf = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 1,
                                       .pStages = &stage, .pDepthStencilState = &ds, .layout = p->half[1]};
    return gpl_create(&pf, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, !in_prewarm);
}

#define GPL_SH_TAB 16384
typedef struct { uint64_t key[2]; VkPipeline lib; _Atomic int state; int tries; } GplShLib;  // state: 0 building, 1 done (lib NULL: failed)
static GplShLib *gpl_sh_tab[GPL_SH_TAB];
static pthread_mutex_t gpl_sh_lock = PTHREAD_MUTEX_INITIALIZER;

// The library of the program's vertex (frag 0) or fragment shader: from the table, or built here
static VkPipeline gpl_shader_lib(Prog *p, int frag) {
    const uint64_t *key = p->gpl_key[frag];
    uint32_t s = (uint32_t)(key[0] ^ (key[0] >> 31)) & (GPL_SH_TAB - 1);
    GplShLib *e = NULL;
    bool mine = false;
    pthread_mutex_lock(&gpl_sh_lock);
    for (int probes = 0; gpl_sh_tab[s]; s = (s + 1) & (GPL_SH_TAB - 1)) {
        if (gpl_sh_tab[s]->key[0] == key[0] && gpl_sh_tab[s]->key[1] == key[1]) { e = gpl_sh_tab[s]; break; }
        if (++probes > 64) break;  // (crowded: built for this program alone)
    }
    if (e && atomic_load(&e->state) && !e->lib && e->tries < 2) {  // (failed once: this program tries again)
        atomic_store(&e->state, 0);
        mine = true;
    }
    if (!e && !gpl_sh_tab[s] && (e = calloc(1, sizeof *e))) {
        e->key[0] = key[0];
        e->key[1] = key[1];
        gpl_sh_tab[s] = e;
        mine = true;
    }
    if (mine) e->tries++;
    pthread_mutex_unlock(&gpl_sh_lock);
    if (!e) return gpl_build_lib(p, frag);
    if (mine) {
        e->lib = gpl_build_lib(p, frag);
        set_state(&e->state, 1);  // (wakes programs waiting for it)
        return e->lib;
    }
    // another program's job builds it: wait for that (never for a queued job: a builder builds at once and never waits,
    // so this can't deadlock; a very slow shared shader holds its waiters' workers meanwhile)
    pthread_mutex_lock(&built_lock);
    while (!atomic_load(&e->state)) pthread_cond_wait(&built_cond, &built_lock);
    pthread_mutex_unlock(&built_lock);
    atomic_fetch_add(&bt_lib_reused, 1);
    return e->lib;
}

// Whether the program gets libraries, and its keys and per-stage layouts if so (sv / sf: its SPIR-V)
static bool gpl_prepare(Prog *p, const uint32_t *sv, size_t nv, const uint32_t *sf, size_t nf) {
    if (!g_vk.gpl || !p->vs || !p->fs || !p->layout) return false;
    // per-sample fragment inputs need the multisample state in the fragment library (and then the same in the output
    // library): such programs keep full builds
    if (p->fi && p->fi->msl && strstr(glsl_override(p->fi->msl), "gl_Sample")) return false;  // (the source compiled)
    gpl_spirv_key(sv, nv, STAGE_VERTEX, p->gpl_key[0]);
    gpl_spirv_key(sf, nf, STAGE_FRAGMENT, p->gpl_key[1]);
    p->half[0] = gpl_half_layout(p, 0);
    p->half[1] = gpl_half_layout(p, 1);
    return p->half[0] && p->half[1];
}

static void program_done(Prog *p, uint64_t t0, uint64_t t_spirv) {
    slow_build_log("program vs/fs", p->code[1] ? p->code[1] : p->xh[1], p->fi->num_insts, t0, t_spirv);
    atomic_fetch_add(&stat_compiles, 1);
    set_state(&p->state, p->vs && p->fs ? 1 : 2);
}

// The fragment library on its own worker, beside compile_program's vertex library; the last of the two finishes the
// program (with compile_program's times, gpl_t)
static void gpl_lib_fs_job(void *arg) {
    Prog *p = arg;
    p->lib_fs = gpl_shader_lib(p, 1);
    if (atomic_fetch_sub(&p->gpl_pending, 1) == 1) program_done(p, p->gpl_t[0], p->gpl_t[1]);
}

static void compile_program(void *arg) {
    Prog *p = arg;
    size_t nv = 0, nf = 0;
    uint64_t t0 = SDL_GetTicksNS();
    uint32_t *sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
    uint32_t *sf = sv ? vk_glsl_to_spirv(glsl_override(p->fi->msl), STAGE_FRAGMENT, "fs", &nf) : NULL;
    uint64_t t_spirv = SDL_GetTicksNS();
    if (!sv || !sf) { free(sv); free(sf); set_state(&p->state, 2); return; }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    bool gpl = gpl_prepare(p, sv, nv, sf, nf);  // (LARECOMP_VK_GPL: the shaders as pipeline libraries; timed apart)
    free(sv);
    free(sf);
    if (!in_prewarm) atomic_fetch_add(&bt_mod_ns, SDL_GetTicksNS() - t_spirv);
    if (gpl && !in_prewarm && !sync_shaders()) {
        // the two libraries in parallel: the fragment one on another worker; the last to finish makes the program ready
        p->gpl_t[0] = t0;
        p->gpl_t[1] = t_spirv;
        atomic_store(&p->gpl_pending, 2);
        run_job_front(gpl_lib_fs_job, p);
        p->lib_vs = gpl_shader_lib(p, 0);
        if (atomic_fetch_sub(&p->gpl_pending, 1) == 1) program_done(p, t0, t_spirv);
        return;
    }
    if (gpl) {  // (the prewarm builds the program's pipelines right after this returns: both libraries here first)
        p->lib_vs = gpl_shader_lib(p, 0);
        p->lib_fs = gpl_shader_lib(p, 1);
    }
    program_done(p, t0, t_spirv);
}

static void translate_program(void *arg) {
    Prog *p = arg;
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    p->vi = translate_cached((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX, &p->vkey, &p->xh[0]);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = translate_cached((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT, &p->fkey, &p->xh[1]);
    }
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        set_state(&p->state, 2);
        return;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        set_state(&p->state, 2);
        return;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    if (p->fi->scf_hash) {  // (named by the hash the logs show; each translation variant of it - its key - kept apart)
        char sfx[32];
        snprintf(sfx, sizeof sfx, "fs_hash_v%04llx", (unsigned long long)(p->xh[1] & 0xFFFF));
        save_glsl(p->fi->msl, p->fi->scf_hash, sfx);
    }
    run_job(compile_program, p);
}

#define PROG_TAB 4096
static struct { uint64_t key; Prog *prog; } prog_tab[PROG_TAB];

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_);
// Texture slots 0-31 of a stage's shader that are 1D in the shader and bound to buffer textures (NVN target 10).
static uint32_t buffer_texture_mask(int stage, const ShaderInfo *si) {
    uint32_t m = 0;
    for (int i = 0; i < si->ntex && i < 32; i++) {
        if (si->tex[i].type != TEXTYPE_1D || si->tex[i].is_image) continue;
        NvnTexture *t = shader_texture_object(stage, (ShaderTexture *)&si->tex[i]);
        if (t && t->target == 10) m |= 1u << i;
    }
    return m;
}

static Prog *warm_find(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey);
static void warm_start(void);
static _Atomic int list_ready;
static void list_apply(void);

// (LARECOMP_SHADER_LIST=record; all on the drawing thread) What the list needs of a program, at its first use in the
// session: the prewarm's programs are known by their translations only, so this can't wait until later
static void list_prog_seen(Prog *p, const NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey) {
    if (vk_list_mode() != 2 || p->list_h[0]) return;
    for (int i = 0; i < 2; i++) {
        const uint8_t *c = (const uint8_t *)(uintptr_t)np->stages[i].code_addr;
        p->list_max[i] = np->stages[i].const_offset ? (uint32_t)np->stages[i].const_offset : 0x10000;
        size_t n = vk_shader_code_size(c, p->list_max[i], i);
        if (n) { p->list_n[i] = (uint32_t)n; p->list_h[i] = vk_shader_code_hash(c, n, i); }
    }
    p->list_vk = *vkey;
    p->list_fk = *fkey;
    p->list_fk.vs_out_mask = 0;  // (from the vertex shader's translation, worked out again when used)
}
static int list_note(const Prog *p) {
    if (vk_list_mode() != 2 || !p || !p->list_h[0] || !p->list_h[1]) return -1;
    return vk_list_note_prog(p->list_h, p->list_n, p->list_max, &p->list_vk, &p->list_fk);
}
static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    warm_start();
    if (atomic_load_explicit(&list_ready, memory_order_acquire) == 1) list_apply();
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    const uint8_t *vb = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= vb[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    if (key_buf_mask(fkey)) {  // (buffer textures: only keys that have them hash differently)
        uint32_t m = key_buf_mask(fkey);
        for (int i = 0; i < 4; i++) { h ^= (m >> (i * 8)) & 0xFF; h *= 0x100000001B3ull; }
    }
    if (!h) h = 1;
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1);
    while (prog_tab[slot].key && prog_tab[slot].key != h) slot = (slot + 1) & (PROG_TAB - 1);
    if (prog_tab[slot].key) {
        Prog *q = prog_tab[slot].prog;
        if (!q->warm || atomic_load(&q->state) != 2) return q;
        // (a prebuilt one that failed - its cached translation gone: the game's own build instead)
    }
    for (int i = 0; i < 2; i++) vk_coverage_shader(np->stages[i].code_addr, np->stages[i].const_offset, i);  // (test: off)
    Prog *w = prog_tab[slot].key ? NULL : warm_find(np, vkey, fkey);  // (built at launch from an earlier session's)
    if (w && atomic_load(&w->state) == 2) w = NULL;
    if (w) {
        prog_tab[slot].key = h;
        prog_tab[slot].prog = w;
        list_prog_seen(w, np, vkey, fkey);
        return w;
    }
    Prog *p = calloc(1, sizeof *p);
    prog_tab[slot].key = h;
    prog_tab[slot].prog = p;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    list_prog_seen(p, np, vkey, fkey);
    run_translate(translate_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 0x51: return VK_FORMAT_R8_UINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

// (LARECOMP_VK_RAW_ATTRIBS) the format a vertex input is fetched with: unsigned integers of the same component size
// (packed formats: one 32-bit word), and *code how translate.c vattr turns them into what the guest shader reads (bits
// 0-3 the kind: 0 32-bit float, 1 unsigned, 2 / 3 / 4 signed 8 / 16 / 32-bit, 5 / 6 unorm 8 / 16, 7 / 8 snorm 8 / 16,
// 9 half, 10 / 11 10:10:10:2 unorm / snorm, 12 11:11:10 float, 13 9:9:9:5 shared exponent; bits 4-5 components - 1)
static VkFormat raw_vertex_format(VkFormat f, uint32_t *code) {
    static const VkFormat u8[4] = {VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT};
    static const VkFormat u16[4] = {VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT};
    static const VkFormat u32[4] = {VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT};
    int n, kind;
    const VkFormat *t;
    switch (f) {
    case VK_FORMAT_R8_UNORM: n = 1; kind = 5; t = u8; break;
    case VK_FORMAT_R8_SNORM: n = 1; kind = 7; t = u8; break;
    case VK_FORMAT_R8_UINT: n = 1; kind = 1; t = u8; break;
    case VK_FORMAT_R8_SINT: n = 1; kind = 2; t = u8; break;
    case VK_FORMAT_R8G8_UNORM: n = 2; kind = 5; t = u8; break;
    case VK_FORMAT_R8G8_SNORM: n = 2; kind = 7; t = u8; break;
    case VK_FORMAT_R8G8_UINT: n = 2; kind = 1; t = u8; break;
    case VK_FORMAT_R8G8_SINT: n = 2; kind = 2; t = u8; break;
    case VK_FORMAT_R8G8B8_UNORM: n = 3; kind = 5; t = u8; break;
    case VK_FORMAT_R8G8B8_SNORM: n = 3; kind = 7; t = u8; break;
    case VK_FORMAT_R8G8B8_UINT: n = 3; kind = 1; t = u8; break;
    case VK_FORMAT_R8G8B8_SINT: n = 3; kind = 2; t = u8; break;
    case VK_FORMAT_R8G8B8A8_UNORM: n = 4; kind = 5; t = u8; break;
    case VK_FORMAT_R8G8B8A8_SNORM: n = 4; kind = 7; t = u8; break;
    case VK_FORMAT_R8G8B8A8_UINT: n = 4; kind = 1; t = u8; break;
    case VK_FORMAT_R8G8B8A8_SINT: n = 4; kind = 2; t = u8; break;
    case VK_FORMAT_R16_SFLOAT: n = 1; kind = 9; t = u16; break;
    case VK_FORMAT_R16_UNORM: n = 1; kind = 6; t = u16; break;
    case VK_FORMAT_R16_SNORM: n = 1; kind = 8; t = u16; break;
    case VK_FORMAT_R16_UINT: n = 1; kind = 1; t = u16; break;
    case VK_FORMAT_R16_SINT: n = 1; kind = 3; t = u16; break;
    case VK_FORMAT_R16G16_SFLOAT: n = 2; kind = 9; t = u16; break;
    case VK_FORMAT_R16G16_UNORM: n = 2; kind = 6; t = u16; break;
    case VK_FORMAT_R16G16_SNORM: n = 2; kind = 8; t = u16; break;
    case VK_FORMAT_R16G16_UINT: n = 2; kind = 1; t = u16; break;
    case VK_FORMAT_R16G16_SINT: n = 2; kind = 3; t = u16; break;
    case VK_FORMAT_R16G16B16_SFLOAT: n = 3; kind = 9; t = u16; break;
    case VK_FORMAT_R16G16B16_UNORM: n = 3; kind = 6; t = u16; break;
    case VK_FORMAT_R16G16B16_SNORM: n = 3; kind = 8; t = u16; break;
    case VK_FORMAT_R16G16B16_UINT: n = 3; kind = 1; t = u16; break;
    case VK_FORMAT_R16G16B16_SINT: n = 3; kind = 3; t = u16; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: n = 4; kind = 9; t = u16; break;
    case VK_FORMAT_R16G16B16A16_UNORM: n = 4; kind = 6; t = u16; break;
    case VK_FORMAT_R16G16B16A16_SNORM: n = 4; kind = 8; t = u16; break;
    case VK_FORMAT_R16G16B16A16_UINT: n = 4; kind = 1; t = u16; break;
    case VK_FORMAT_R16G16B16A16_SINT: n = 4; kind = 3; t = u16; break;
    case VK_FORMAT_R32_SFLOAT: n = 1; kind = 0; t = u32; break;
    case VK_FORMAT_R32_UINT: n = 1; kind = 1; t = u32; break;
    case VK_FORMAT_R32_SINT: n = 1; kind = 4; t = u32; break;
    case VK_FORMAT_R32G32_SFLOAT: n = 2; kind = 0; t = u32; break;
    case VK_FORMAT_R32G32_UINT: n = 2; kind = 1; t = u32; break;
    case VK_FORMAT_R32G32_SINT: n = 2; kind = 4; t = u32; break;
    case VK_FORMAT_R32G32B32_SFLOAT: n = 3; kind = 0; t = u32; break;
    case VK_FORMAT_R32G32B32_UINT: n = 3; kind = 1; t = u32; break;
    case VK_FORMAT_R32G32B32_SINT: n = 3; kind = 4; t = u32; break;
    case VK_FORMAT_R32G32B32A32_UINT: n = 4; kind = 1; t = u32; break;
    case VK_FORMAT_R32G32B32A32_SINT: n = 4; kind = 4; t = u32; break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: *code = 10 | 3 << 4; return VK_FORMAT_R32_UINT;
    case VK_FORMAT_A2B10G10R10_SNORM_PACK32: *code = 11 | 3 << 4; return VK_FORMAT_R32_UINT;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: *code = 12 | 3 << 4; return VK_FORMAT_R32_UINT;
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: *code = 13 | 3 << 4; return VK_FORMAT_R32_UINT;
    default: n = 4; kind = 0; t = u32; break;  // (R32G32B32A32_SFLOAT, vertex_format's default)
    }
    *code = (uint32_t)kind | (uint32_t)(n - 1) << 4;
    return t[n - 1];
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    // (raw vertex inputs: unsigned fetch formats, read by uvec4 inputs - never a float format)
    case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT: return VK_FORMAT_R32G32B32A32_UINT;
    default: return maxwell_vs_raw_attribs ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill;
    uint32_t write_mask[8];
} PipeKey;

typedef struct { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; uint64_t waited_ns;
                 _Atomic(VkPipeline) opt; bool listed, noted; _Atomic int claimed; } Pipe;  // state: 0 building, 1 ready, 2 failed
// (listed: from the shader list, built by whoever claims it first, the list's job or a draw that needs it)
// The handle to bind: the full build that replaced a linked pipeline (opt, LARECOMP_VK_GPL=1), else pipe. A linked
// pipeline stays alive after it is replaced (command buffers in flight may use it), as every pipeline does.
static inline VkPipeline pipe_vk(Pipe *pp) {
    VkPipeline o = atomic_load_explicit(&pp->opt, memory_order_acquire);
    return o ? o : pp->pipe;
}
#define PIPE_TAB 32768
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

static void warm_record(const Pipe *pp);
// A pipeline's fixed state for key k, as the create infos take it (the pointers point into s: fill it where it stays).
// Shared by the full build and the vertex-input / colour-output libraries, so a linked pipeline has the same state.
typedef struct {
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi;
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vs;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba[8];
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineRenderingCreateInfo ri;
} PipeState;
// LARECOMP_DEPTH_CLAMP=1 (test): the game's pipelines with depth clamping on. FE3H calls nvnCommandBufferSetDepthClamp
// with 1 and leaves it there (a monastery + battle log shows no change: cmdbuf.c); without clamping, geometry past the
// near / far planes is cut instead of drawn at the plane - in a shadow map, casters behind the light's near plane cast
// no shadow (upstream LAS Recomp a69fc39: a tower's shadow). Everywhere while on: the game never turns it off.
static bool depth_clamp_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_DEPTH_CLAMP");
        on = e && atoi(e) && g_vk.depth_clamp;
        if (e && atoi(e)) LOG("[vk] depth clamp: %s (LARECOMP_DEPTH_CLAMP)\n", on ? "on" : "not offered by this GPU");
    }
    return on;
}

static void pipe_state(const PipeKey *k, PipeState *s) {
    memset(s, 0, sizeof *s);
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) s->va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t b = 0; b < 17; b++) {
        if (!(k->used_streams & (1u << b))) continue;
        bool inst = k->divisor[b] != 0;
        s->vb[nb++] = (VkVertexInputBindingDescription){b, k->stride[b], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[b] > 1 && g_vk.divisor) s->vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){b, k->divisor[b]};
    }
    s->dvi = (VkPipelineVertexInputDivisorStateCreateInfoEXT){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                              .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = s->vd};
    s->vi = (VkPipelineVertexInputStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &s->dvi : NULL,
                                                   .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = s->vb,
                                                   .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = s->va};
    s->ia = (VkPipelineInputAssemblyStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = topo_class_base(k->topo_class)};
    s->vs = (VkPipelineViewportStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    s->rs = (VkPipelineRasterizationStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .depthClampEnable = depth_clamp_on(),
                                                     .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    s->ms = (VkPipelineMultisampleStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    s->ds = (VkPipelineDepthStencilStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        s->cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            s->cba[i].blendEnable = VK_TRUE;
            s->cba[i].srcColorBlendFactor = blend_factor(b[1]);
            s->cba[i].dstColorBlendFactor = blend_factor(b[2]);
            s->cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            s->cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            s->cba[i].colorBlendOp = blend_op(b[5]);
            s->cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    s->cb = (VkPipelineColorBlendStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = k->ncolor, .pAttachments = s->cba};
    s->ri = (VkPipelineRenderingCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                            .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                            .stencilAttachmentFormat = k->stencil};
}

// A full (monolithic) pipeline for k into *out: the driver's whole compile (build_pipeline, and with pipeline libraries
// the background build that replaces a linked pipeline, gpl_optimize)
static VkResult pipe_create(const PipeKey *k, VkPipeline *out) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->prog->fs, .pName = "main"}};
    PipeState s;
    pipe_state(k, &s);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &s.ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &s.vi, .pInputAssemblyState = &s.ia, .pViewportState = &s.vs,
                                       .pRasterizationState = &s.rs, .pMultisampleState = &s.ms, .pDepthStencilState = &s.ds,
                                       .pColorBlendState = &s.cb, .pDynamicState = &dy, .layout = k->prog->layout};
    if (g_vk_shader_stats) {  // (LARECOMP_VK_SHADER_STATS: the driver's figures, so no pipeline cache)
        pi.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
        VkResult r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, out);
        char label[96];
        snprintf(label, sizeof label, "vs %llx fs %llx", (unsigned long long)k->prog->code[0],
                 (unsigned long long)k->prog->code[1]);
        if (r == VK_SUCCESS) vk_pipeline_stats(*out, label);
        return r;
    }
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out);
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    uint64_t t0 = SDL_GetTicksNS();
    const uint64_t event = fe3h_debug_event_begin(DEBUG_EVENT_GRAPHICS_PIPELINE, 0);
    VkResult r = pipe_create(k, &pp->pipe);
    fe3h_debug_event_end(event);
    bt_pipe(SDL_GetTicksNS() - t0, false);
    slow_build_log("pipeline of vs/fs", k->prog->code[1] ? k->prog->code[1] : k->prog->xh[1], k->prog->fi ? k->prog->fi->num_insts : 0, t0, t0);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    if (r == VK_SUCCESS) warm_record(pp);
    atomic_fetch_add(&stat_compiles, 1);
    set_state(&pp->state, r == VK_SUCCESS ? 1 : 2);
}

// ---- pipeline libraries, continued (see gpl_shader_lib): the vertex-input and colour-output libraries, the link
// The small libraries are keyed by their part of the PipeKey (zeroed padding: compared whole) and kept for the
// process. Drawing thread only (gpl_link, from get_pipe), so the tables need no lock.
typedef struct {
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32], attr_mask, stride[17], divisor[17], used_streams;
    uint8_t topo_class, pad[3];
} GplViKey;
typedef struct {
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples, write_mask[8];
    uint8_t blend[8][8], blend_on, a2c, pad[2];
} GplFoKey;
#define GPL_TAB 8192
typedef struct { uint64_t h; void *key; VkPipeline lib; } GplEnt;
static GplEnt gpl_vi_tab[GPL_TAB], gpl_fo_tab[GPL_TAB];

static VkPipeline gpl_make_vi(const PipeKey *k) {
    PipeState s;
    pipe_state(k, &s);
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pVertexInputState = &s.vi,
                                       .pInputAssemblyState = &s.ia};
    return gpl_create(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, true);
}
static VkPipeline gpl_make_fo(const PipeKey *k) {
    PipeState s;
    pipe_state(k, &s);
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &s.ri,
                                       .pMultisampleState = &s.ms, .pColorBlendState = &s.cb};
    return gpl_create(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, true);
}

// The library for key (n bytes) in table t, built by make the first time; NULL when it failed or the table is full
static VkPipeline gpl_small_lib(GplEnt *t, const void *key, size_t n, VkPipeline (*make)(const PipeKey *), const PipeKey *k) {
    uint64_t h = hash_words(0xcbf29ce484222325ull, key, n);
    if (!h) h = 1;
    uint32_t s = (uint32_t)(h ^ (h >> 29)) & (GPL_TAB - 1);
    for (int probes = 0; t[s].h; s = (s + 1) & (GPL_TAB - 1)) {
        if (t[s].h == h && !memcmp(t[s].key, key, n)) return t[s].lib;  // (a failed one stays NULL: not retried)
        if (++probes > 64) return VK_NULL_HANDLE;  // (crowded: full builds for such keys)
    }
    void *copy = malloc(n);
    if (!copy) return VK_NULL_HANDLE;
    memcpy(copy, key, n);
    t[s].key = copy;
    t[s].lib = make(k);
    t[s].h = h;
    return t[s].lib;
}

// A linked pipeline recorded for the prewarm (which builds it in full next time): a worker, as build_pipeline records
// (warm_record writes to cache/warm.bin: not on the drawing thread)
static void gpl_record(void *arg) { warm_record(arg); }

// The full build that replaces a linked pipeline (LARECOMP_VK_GPL=1): a worker, low priority
static void gpl_optimize(void *arg) {
    Pipe *pp = arg;
    VkPipeline full = VK_NULL_HANDLE;
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = pipe_create(&pp->k, &full);
    atomic_fetch_add(&bt_opt_n, 1);
    atomic_fetch_add(&bt_opt_ns, SDL_GetTicksNS() - t0);
    if (r != VK_SUCCESS) return;  // (not recorded: the prewarm would build it in full, fail and leave its draws skipped)
    warm_record(pp);
    atomic_store_explicit(&pp->opt, full, memory_order_release);  // (the linked one stays in use where bound)
}

// A new pipeline linked from libraries on the drawing thread (true: pp ready), or false: build it in full as before
static bool gpl_link(Pipe *pp) {
    const PipeKey *k = &pp->k;
    Prog *pr = k->prog;
    // (line mode or multisampled targets: the vertex library is for single-sampled fills)
    if (!g_vk.gpl || !pr || atomic_load(&pr->state) != 1) return false;  // (lib_vs / lib_fs published with state 1)
    if (!pr->lib_vs || !pr->lib_fs || !k->poly_fill || k->samples != 1) return false;
    uint64_t t0 = SDL_GetTicksNS();
    GplViKey vk;
    memset(&vk, 0, sizeof vk);
    memcpy(vk.attr_fmt, k->attr_fmt, sizeof vk.attr_fmt);
    memcpy(vk.attr_off, k->attr_off, sizeof vk.attr_off);
    memcpy(vk.attr_bind, k->attr_bind, sizeof vk.attr_bind);
    vk.attr_mask = k->attr_mask;
    memcpy(vk.stride, k->stride, sizeof vk.stride);
    memcpy(vk.divisor, k->divisor, sizeof vk.divisor);
    vk.used_streams = k->used_streams;
    vk.topo_class = k->topo_class;
    GplFoKey fk;
    memset(&fk, 0, sizeof fk);
    memcpy(fk.color, k->color, sizeof fk.color);
    fk.depth = k->depth;
    fk.stencil = k->stencil;
    fk.ncolor = k->ncolor;
    fk.samples = k->samples;
    memcpy(fk.write_mask, k->write_mask, sizeof fk.write_mask);
    memcpy(fk.blend, k->blend, sizeof fk.blend);
    fk.blend_on = k->blend_on;
    fk.a2c = k->a2c;
    VkPipeline libs[4] = {gpl_small_lib(gpl_vi_tab, &vk, sizeof vk, gpl_make_vi, k), pr->lib_vs, pr->lib_fs,
                          gpl_small_lib(gpl_fo_tab, &fk, sizeof fk, gpl_make_fo, k)};
    if (!libs[0] || !libs[3]) return false;
    uint64_t t1 = SDL_GetTicksNS();  // (the link alone: small libraries built for it count as libraries)
    VkPipelineLibraryCreateInfoKHR li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4,
                                         .pLibraries = libs};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li, .layout = pr->layout};
    VkPipeline linked = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &linked);
    uint64_t now = SDL_GetTicksNS(), el = now - t0;
    if (r != VK_SUCCESS) {
        static int nlog;
        if (nlog++ < 8) LOG("[gpl] link failed (%d): built in full instead\n", r);
        return false;
    }
    atomic_fetch_add(&bt_link_n, 1);
    atomic_fetch_add(&bt_link_ns, now - t1);
    static int nslow;
    if (el > 5000000ull && nslow++ < 16)
        LOG("[gpl] a pipeline on the drawing thread took %.1f ms (link %.1f ms)\n", el / 1e6, (now - t1) / 1e6);
    pp->pipe = linked;
    set_state(&pp->state, 1);
    run_job_at(g_vk.gpl == 1 ? gpl_optimize : gpl_record, pp, true);
    return true;
}

// ================================================================== prewarm: last sessions' pipelines, built at launch
// Every pipeline built is recorded (cache/warm.bin) by content: its two translations' cache hashes (cache/xlat) and
// its PipeKey. At the first draw of a session (the game's first loading), each recorded program and its pipelines
// are built again on the workers, at low priority, from the caches on disk. A program the game then binds is
// recognised by its translations' hashes (worked out on the spot: no translation) and the prebuilt one is used, with
// its pipelines: an area entered before draws everything at once, with no pop-in and no wait. New ones are recorded
// as they come. LARECOMP_VK_NO_PREWARM=1 turns it off (LARECOMP_VK_NO_XLAT_CACHE=1 too).
#define WARM_MAGIC 0x4D524157u  // "WARM"
#define WARM_VERSION 1
#define WARM_PROGS 8192         // (table sizes; at most half of each used)
#define WARM_PIPES 16384
typedef struct { uint64_t xh[2]; uint32_t vs_out_mask, pad; PipeKey k; } WarmRec;  // (k.prog NULL on disk)
typedef struct { uint64_t vxh, fxh; Prog *p; uint32_t vs_out_mask; Pipe **pipes; int npipes, cap; _Atomic int taken;
                 bool listed; } WarmProg;  // (listed: from the shader list, not counted in the prewarm)
static WarmProg warm_progs[WARM_PROGS];
static int nwarm_progs;
static Pipe **warm_pipes;   // every prebuilt pipeline (put back in pipe_tab after a reset)
static int nwarm_pipes;
static uint64_t warm_seen[WARM_PIPES * 2];  // records written or loaded, by hash (no duplicates in the file)
static int nwarm_seen;
static pthread_mutex_t warm_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *warm_file;
static _Atomic int warm_left;
static uint64_t warm_t0;

static bool warm_off(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_PREWARM") || getenv("LARECOMP_VK_NO_XLAT_CACHE") || sync_shaders();
    return off;
}

static uint64_t pair_hash(uint64_t a, uint64_t b) { uint64_t h = a * 0x9E3779B97F4A7C15ull ^ b; return h ^ (h >> 31); }

static WarmProg *warm_prog_slot(uint64_t vxh, uint64_t fxh, bool add) {
    uint32_t i = (uint32_t)pair_hash(vxh, fxh) & (WARM_PROGS - 1);
    while (warm_progs[i].vxh && (warm_progs[i].vxh != vxh || warm_progs[i].fxh != fxh)) i = (i + 1) & (WARM_PROGS - 1);
    if (warm_progs[i].vxh) return &warm_progs[i];
    if (!add || nwarm_progs >= WARM_PROGS / 2) return NULL;
    nwarm_progs++;
    warm_progs[i].vxh = vxh;
    warm_progs[i].fxh = fxh;
    return &warm_progs[i];
}

// a vertex shader's output mask (the fragment shader's key depends on it), from the recorded programs that use it
static bool warm_vs_mask(uint64_t vxh, uint32_t *mask) {
    for (int i = 0; i < WARM_PROGS; i++)  // (only while the game meets a program for the first time this session)
        if (warm_progs[i].vxh == vxh) { *mask = warm_progs[i].vs_out_mask; return true; }
    return false;
}

static bool warm_seen_add(uint64_t h) {  // (warm_lock held) false: already there
    if (!h) h = 1;
    uint32_t i = (uint32_t)(h ^ (h >> 29)) & (WARM_PIPES * 2 - 1);
    while (warm_seen[i] && warm_seen[i] != h) i = (i + 1) & (WARM_PIPES * 2 - 1);
    if (warm_seen[i] || nwarm_seen >= WARM_PIPES) return false;
    warm_seen[i] = h;
    nwarm_seen++;
    return true;
}

// The prewarm's records, one file per vertex-input mode (LARECOMP_VK_RAW_ATTRIBS): a record's translations belong to
// one mode, and the other mode's layouts don't fit them
static const char *warm_path(bool tmp) {
    if (maxwell_vs_raw_attribs) return tmp ? "cache/warm-raw.bin.tmp" : "cache/warm-raw.bin";
    return tmp ? "cache/warm.bin.tmp" : "cache/warm.bin";
}

static void warm_record(const Pipe *pp) {
    const Prog *pr = pp->k.prog;
    if (warm_off() || !pr || !pr->xh[0] || !pr->xh[1] || !pr->vi) return;
    WarmRec r;
    memset(&r, 0, sizeof r);
    r.xh[0] = pr->xh[0];
    r.xh[1] = pr->xh[1];
    r.vs_out_mask = pr->vi->out_mask;
    r.k = pp->k;
    r.k.prog = NULL;
    uint64_t h = hash_words(0xcbf29ce484222325ull, &r, sizeof r);
    pthread_mutex_lock(&warm_lock);
    if (warm_seen_add(h)) {
        if (!warm_file) {
            mkdir("cache", 0755);
            warm_file = fopen(warm_path(false), "ab");
            if (warm_file && (fseek(warm_file, 0, SEEK_END), ftell(warm_file)) == 0) {
                uint32_t hdr[4] = {WARM_MAGIC, WARM_VERSION, (uint32_t)sizeof r, 0};
                fwrite(hdr, sizeof hdr, 1, warm_file);
            }
        }
        if (warm_file) { fwrite(&r, sizeof r, 1, warm_file); fflush(warm_file); }
    }
    pthread_mutex_unlock(&warm_lock);
}

static void warm_insert(Pipe *pp) {  // into pipe_tab, as get_pipeline would
    uint64_t ph = hash_words(0xcbf29ce484222325ull, &pp->k, sizeof pp->k);
    if (!ph) ph = 1;
    uint32_t s = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
    while (pipe_tab[s].key && pipe_tab[s].key != ph) s = (s + 1) & (PIPE_TAB - 1);
    if (pipe_tab[s].key) return;
    pipe_tab[s].key = ph;
    pipe_tab[s].pipe = pp;
}

static void warm_done(int n) {
    if (atomic_fetch_sub(&warm_left, n) == n)
        LOG("[shader] prewarm done: %d programs, %d pipelines in %.1f s\n", nwarm_progs, nwarm_pipes,
            (SDL_GetTicksNS() - warm_t0) / 1e9);
}

// True while startup prewarm or multiple background shader builds are active (so dynamic resolution does not mistake
// CPU compilation contention for GPU overload). Excludes single-thread low-priority compute prebuild and heavy_worker.
bool vk_shaders_busy(void) {
    return atomic_load(&warm_left) > 0 || atomic_load(&jobs_queued) > 1 || atomic_load(&jobs_running) > 1;
}

static void warm_build(void *arg) {  // one recorded program and its pipelines (a worker, low priority)
    WarmProg *w = arg;
    if (atomic_exchange(&w->taken, 1)) return;  // (already built: the game needed it first, warm_find)
    in_prewarm = true;  // (build timing: counted apart)
    Prog *p = w->p;
    p->vi = xlat_load(w->vxh);
    p->fi = p->vi ? xlat_load(w->fxh) : NULL;
    if (p->vi && p->fi && p->vi->msl && p->fi->msl) {
        p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
        compile_program(p);
    } else {
        if (!p->vi) p->vi = calloc(1, sizeof *p->vi);  // (gone from cache/xlat: never ready, the game's own builds instead)
        if (!p->fi) p->fi = calloc(1, sizeof *p->fi);
        set_state(&p->state, 2);
    }
    for (int i = 0; i < w->npipes; i++) {
        if (atomic_load(&p->state) == 1) build_pipeline(w->pipes[i]);
        else set_state(&w->pipes[i]->state, 2);
    }
    in_prewarm = false;
    if (!w->listed) warm_done(1);
}

// The program the game binds, if it was prebuilt: its translations' hashes as translate_program would compute them
static Prog *warm_find(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey) {
    if (!nwarm_progs || maxwell_dbg_code) return NULL;
    maxwell_gmem_base = HEAP_BASE;  // (as translate_program: part of the hash)
    maxwell_gmem_size = HEAP_MAX;
    const uint8_t *vc = (const uint8_t *)(uintptr_t)np->stages[0].code_addr, *fc = (const uint8_t *)(uintptr_t)np->stages[1].code_addr;
    size_t vmax = np->stages[0].const_offset ? np->stages[0].const_offset : 0x10000;
    size_t fmax = np->stages[1].const_offset ? np->stages[1].const_offset : 0x10000;
    uint64_t vxh = xlat_key(vc, vmax, STAGE_VERTEX, vkey);
    if (!vxh) return NULL;
    ShaderKey fk = *fkey;
    if (!warm_vs_mask(vxh, &fk.vs_out_mask)) return NULL;
    uint64_t fxh = xlat_key(fc, fmax, STAGE_FRAGMENT, &fk);
    if (!fxh) return NULL;
    WarmProg *w = warm_prog_slot(vxh, fxh, false);
    if (!w) return NULL;
    if (!atomic_load(&w->taken)) run_job(warm_build, w);  // (needed now: ahead of the rest of the prewarm)
    return w->p;
}

static void warm_program(WarmProg *w, uint32_t mask) {
    if (w->p) return;
    w->p = calloc(1, sizeof *w->p);
    w->p->warm = true;
    w->p->xh[0] = w->vxh;
    w->p->xh[1] = w->fxh;
    w->vs_out_mask = mask;
}

// A draw needs the base program to find its buffer textures, but only the resulting variant
// gets a pipeline in warm.bin. Remember the base translations too, without inventing a pipeline.
typedef struct { uint64_t vs, fs; } WarmBase;
static WarmBase bases[WARM_PROGS / 2];
static size_t nbases;
static bool bases_dirty;

static const char *base_path(void) {
    return maxwell_vs_raw_attribs ? "cache/warm-base-raw.bin" : "cache/warm-base.bin";
}

static void warm_note_base(Prog *p) {
    if (vk_list_mode() == 2 && !p->list_based) { p->list_based = true; list_note(p); }
    if (p->warm || p->base_recorded || warm_off() || !p->xh[0] || !p->xh[1]) return;
    p->base_recorded = true;
    for (size_t i = 0; i < nbases; i++)
        if (bases[i].vs == p->xh[0] && bases[i].fs == p->xh[1]) return;
    if (nbases < WARM_PROGS / 2) {
        bases[nbases++] = (WarmBase){p->xh[0], p->xh[1]};
        bases_dirty = true;
    }
}

// Load last so real pipelines take priority. The variant shares the vertex shader and its
// output mask. Drop stale pairs and bases that now have a pipeline of their own.
static void warm_load_bases(void) {
    FILE *f = fopen(base_path(), "rb");
    if (!f) return;
    WarmBase b;
    for (int i = 0; i < WARM_PROGS / 2 && fread(&b, sizeof b, 1, f) == 1; i++) {
        uint32_t mask;
        char path[64];
        struct stat sb;
        snprintf(path, sizeof path, "cache/xlat/%016llx.bin", (unsigned long long)b.fs);
        if (!b.vs || !b.fs || !warm_vs_mask(b.vs, &mask) || stat(path, &sb) || warm_prog_slot(b.vs, b.fs, false)) {
            bases_dirty = true;
            continue;
        }
        bases[nbases++] = b;
        WarmProg *w = warm_prog_slot(b.vs, b.fs, true);
        if (w) warm_program(w, mask);
    }
    fclose(f);
}

// Called with the backend stopped. The draw path only updates the in-memory list.
void vk_save_warm_bases(void) {
    if (!bases_dirty) return;
    FILE *f = fopen(base_path(), "wb");
    if (!f) return;
    fwrite(bases, sizeof *bases, nbases, f);
    fclose(f);
}

// At the first draw: the recorded programs and pipelines, queued to be built
static void warm_cs_start(void);
static void warm_cs_program(void);
static void warm_start_files(void);
static void list_start(void);
static void warm_start(void) {
    static bool started;
    if (started) return;
    started = true;
    if (!warm_off()) warm_start_files();
    list_start();
}
static void warm_start_files(void) {
    pthread_once(&cache_once, cache_version_check);
    warm_cs_start();
    warm_cs_program();
    FILE *f = fopen(warm_path(false), "rb");
    if (!f) return;
    uint32_t hdr[4] = {0};
    if (fread(hdr, sizeof hdr, 1, f) != 1 || hdr[0] != WARM_MAGIC || hdr[1] != WARM_VERSION || hdr[2] != sizeof(WarmRec)) {
        fclose(f);
        LOG("[shader] cache/warm.bin is from another version: starting a new one\n");
        remove(warm_path(false));
        return;
    }
    warm_t0 = SDL_GetTicksNS();
    WarmRec r;
    warm_pipes = calloc(WARM_PIPES, sizeof *warm_pipes);
    WarmRec *live = malloc(WARM_PIPES * sizeof *live);  // (records whose translations are still cached)
    int nlive = 0, ndead = 0, nstale = 0;
    pthread_mutex_lock(&warm_lock);
    while (fread(&r, sizeof r, 1, f) == 1 && nwarm_pipes < WARM_PIPES) {
        // (records from before 0.2.1 can carry an earlier pass's color formats past ncolor: cleared, the copies
        // of one pipeline become one record and the file is rewritten without them)
        for (uint32_t i = r.k.ncolor; i < 8; i++)
            if (r.k.color[i]) { r.k.color[i] = VK_FORMAT_UNDEFINED; nstale++; }
        // (a translator update retires every cached translation: their records go too, rewritten below)
        bool have = warm_prog_slot(r.xh[0], r.xh[1], false) != NULL;
        if (!have) {
            char p0[64], p1[64];
            struct stat sb;
            snprintf(p0, sizeof p0, "cache/xlat/%016llx.bin", (unsigned long long)r.xh[0]);
            snprintf(p1, sizeof p1, "cache/xlat/%016llx.bin", (unsigned long long)r.xh[1]);
            if (stat(p0, &sb) || stat(p1, &sb)) { ndead++; continue; }
        }
        if (!warm_seen_add(hash_words(0xcbf29ce484222325ull, &r, sizeof r))) continue;
        WarmProg *w = warm_prog_slot(r.xh[0], r.xh[1], true);
        if (!w) continue;
        live[nlive++] = r;
        warm_program(w, r.vs_out_mask);
        Pipe *pp = calloc(1, sizeof *pp);
        pp->k = r.k;
        pp->k.prog = w->p;
        if (w->npipes == w->cap) { w->cap = w->cap ? w->cap * 2 : 4; w->pipes = realloc(w->pipes, w->cap * sizeof *w->pipes); }
        w->pipes[w->npipes++] = pp;
        warm_pipes[nwarm_pipes++] = pp;
        warm_insert(pp);
    }
    fclose(f);
    bool capped = nwarm_pipes >= WARM_PIPES;  // (records past the cap weren't read: a rewrite would lose them)
    if ((ndead || nstale) && !capped) {  // (the file without them)
        FILE *o = fopen(warm_path(true), "wb");
        bool ok = o && fwrite(hdr, sizeof hdr, 1, o) == 1 && (int)fwrite(live, sizeof *live, nlive, o) == nlive;
        if (o && fclose(o)) ok = false;
        if (ok) { remove(warm_path(false)); ok = !rename(warm_path(true), warm_path(false)); }
        if (!ok) remove(warm_path(true));
        if (ndead) LOG("[shader] prewarm: %d records dropped (their translations are from an older translator)\n", ndead);
        if (nstale) LOG("[shader] prewarm: %d stale color formats cleared from older records\n", nstale);
    }
    pthread_mutex_unlock(&warm_lock);
    free(live);
    warm_load_bases();
    if (!nwarm_progs) return;
    LOG("[shader] prewarm: building %d programs, %d pipelines from earlier sessions\n", nwarm_progs, nwarm_pipes);
    atomic_store(&warm_left, nwarm_progs);
    for (int i = 0; i < WARM_PROGS; i++)
        if (warm_progs[i].p) run_job_at(warm_build, &warm_progs[i], true);
}

// ================================================================== the shader list (shaderlist.c, test)
// LARECOMP_SHADER_LIST=1: the programs and pipelines of shader-list.bin, built in the background on a PC that never used
// them. A worker reads the shaders from the player's files and translates them (list_prepare); the drawing thread then
// enters them in the prewarm's tables (list_apply: those tables are its own), where the game finds them; one worker
// builds them in the order the recorded session first used them, so what comes first is ready first. A draw that needs one
// not built yet has it built at once, ahead of the rest.
typedef struct { uint64_t xh[2]; uint32_t mask; bool ok; } ListXlat;
typedef struct { WarmProg *w; Prog *p; Pipe **pipes; int npipes; } ListJob;
static ShaderList list;
static ListXlat *list_x;
static uint8_t **list_code;
static ListJob *list_jobs;
static int nlist_jobs, list_next;
static uint64_t list_t0;
static int list_missing;

static uint32_t list_flags(void) { return maxwell_vs_raw_attribs ? 1 : 0; }

static int list_place_cmp(const void *a, const void *b) {
    const ShaderPlace *x = &list.sh[*(const int *)a].at, *y = &list.sh[*(const int *)b].at;
    if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
    int c = strcmp(x->file, y->file);
    if (c) return c;
    if (x->entry != y->entry) return x->entry < y->entry ? -1 : 1;
    return x->off < y->off ? -1 : x->off > y->off;
}

static bool list_read(int i) {  // a shader's code and constants, checked against its hash
    ListShader *s = &list.sh[i];
    size_t got = 0, want = (size_t)s->max + 0x2000;  // (jump tables are in the constants)
    if (!s->max || s->n > s->max) return false;
    uint8_t *c = vk_read_place(&s->at, want, &got);
    if (c && got >= s->n && vk_shader_code_hash(c, s->n, (int)s->stage) == s->h) { list_code[i] = c; return true; }
    free(c);
    return false;
}

static ShaderInfo *list_translate(const uint8_t *code, size_t max, int stage, const ShaderKey *k, uint64_t *xh) {
    *xh = xlat_key(code, max, stage, k);
    if (!*xh) return NULL;
    ShaderInfo *si = xlat_load(*xh);
    if (si) return si;
    pthread_mutex_lock(&translate_lock);
    si = maxwell_translate(code, max, stage, k);
    pthread_mutex_unlock(&translate_lock);
    if (si->msl) { xlat_store(*xh, si); return si; }
    maxwell_free(si);
    return NULL;
}

static void list_prepare(void *arg) {
    (void)arg;
    int *order = malloc((size_t)(list.nsh + 1) * sizeof *order), n = 0;
    for (int i = 0; i < list.nsh; i++) if (list.sh[i].at.kind > PLACE_PROGRAM) order[n++] = i;
    qsort(order, (size_t)n, sizeof *order, list_place_cmp);
    for (int i = 0; i < n; i++) list_read(order[i]);
    vk_read_place(NULL, 0, NULL);
    free(order);
    maxwell_gmem_base = HEAP_BASE;  // (as translate_program: part of the hash)
    maxwell_gmem_size = HEAP_MAX;
    int nok = 0;
    for (int i = 0; i < list.npr; i++) {
        const ListProg *p = &list.pr[i];
        ListXlat *x = &list_x[i];
        if (!list_code[p->vs] || !list_code[p->fs]) continue;
        ShaderInfo *v = list_translate(list_code[p->vs], list.sh[p->vs].max, STAGE_VERTEX, &p->vkey, &x->xh[0]);
        if (!v) continue;
        x->mask = v->out_mask;
        maxwell_free(v);
        ShaderKey fk = p->fkey;
        fk.vs_out_mask = x->mask;
        ShaderInfo *f = list_translate(list_code[p->fs], list.sh[p->fs].max, STAGE_FRAGMENT, &fk, &x->xh[1]);
        if (!f) continue;
        maxwell_free(f);
        x->ok = true;
        nok++;
    }
    for (int i = 0; i < list.nsh; i++) { if (!list_code[i]) list_missing++; free(list_code[i]); }
    free(list_code);
    LOG("[list] %d of %d programs read and translated in %.1f s (%d of %d shaders not found in the files)\n", nok, list.npr,
        (SDL_GetTicksNS() - list_t0) / 1e9, list_missing, list.nsh);
    atomic_store_explicit(&list_ready, 1, memory_order_release);
}

static void list_build(void *arg) {  // the next program and its pipelines
    ListJob *j = &list_jobs[list_next++];  // (one job at a time)
    if (j->w) warm_build(j->w);
    for (int i = 0; i < 2500 && !atomic_load(&j->p->state); i++) SDL_Delay(2);  // (another worker has it)
    in_prewarm = true;
    for (int i = 0; i < j->npipes; i++) {
        if (atomic_load(&j->p->state) == 0) break;  // (still not: a draw that needs one builds it)
        if (atomic_exchange(&j->pipes[i]->claimed, 1)) continue;
        if (atomic_load(&j->p->state) == 1) build_pipeline(j->pipes[i]);
        else set_state(&j->pipes[i]->state, 2);
    }
    in_prewarm = false;
    if (list_next < nlist_jobs) run_job_at(list_build, arg, true);
    else LOG("[list] all built, %.1f s after the start\n", (SDL_GetTicksNS() - list_t0) / 1e9);
}

static void list_apply(void) {  // (the drawing thread, once)
    atomic_store(&list_ready, 2);
    int *pfirst = calloc((size_t)list.npr + 1, sizeof *pfirst), *at = calloc((size_t)list.npr + 1, sizeof *at);
    int *byprog = calloc((size_t)list.npipe + 1, sizeof *byprog);
    for (int i = 0; i < list.npipe; i++) pfirst[list.pipe_prog[i] + 1]++;
    for (int i = 0; i < list.npr; i++) pfirst[i + 1] += pfirst[i];
    for (int i = 0; i < list.npipe; i++) byprog[pfirst[list.pipe_prog[i]] + at[list.pipe_prog[i]]++] = i;
    list_jobs = calloc((size_t)list.npr + 1, sizeof *list_jobs);
    if (!warm_pipes) warm_pipes = calloc(WARM_PIPES, sizeof *warm_pipes);
    int nnew = 0, npipes = 0, nhave = 0;
    for (int i = 0; i < list.npr; i++) {
        const ListXlat *x = &list_x[i];
        if (!x->ok) continue;
        ListJob j = {0};
        // the game's own, made in this session before the list was ready, or an earlier session's: only its missing pipelines
        for (int s = 0; s < PROG_TAB && !j.p; s++) {
            Prog *q = prog_tab[s].key ? prog_tab[s].prog : NULL;
            if (q && q->xh[0] == x->xh[0] && q->xh[1] == x->xh[1] && atomic_load(&q->state) != 2) j.p = q;
        }
        WarmProg *w = warm_prog_slot(x->xh[0], x->xh[1], false);
        if (!j.p && w) { j.p = w->p; j.w = w; }
        if (!j.p) {
            w = warm_prog_slot(x->xh[0], x->xh[1], true);
            if (!w) continue;
            warm_program(w, x->mask);
            w->listed = true;
            j.p = w->p;
            j.w = w;
            nnew++;
        }
        int n = pfirst[i + 1] - pfirst[i];
        j.pipes = calloc((size_t)n + 1, sizeof *j.pipes);
        for (int k = 0; k < n; k++) {
            PipeKey key;
            memcpy(&key, list.pipe_key + (size_t)byprog[pfirst[i] + k] * sizeof key, sizeof key);
            key.prog = j.p;
            uint64_t ph = hash_words(0xcbf29ce484222325ull, &key, sizeof key);
            if (!ph) ph = 1;
            uint32_t s = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
            while (pipe_tab[s].key && pipe_tab[s].key != ph) s = (s + 1) & (PIPE_TAB - 1);
            if (pipe_tab[s].key) { nhave++; continue; }
            Pipe *pp = calloc(1, sizeof *pp);
            pp->k = key;
            pp->listed = true;
            pipe_tab[s].key = ph;
            pipe_tab[s].pipe = pp;
            if (j.p->warm && nwarm_pipes < WARM_PIPES) warm_pipes[nwarm_pipes++] = pp;  // (put back after a reset)
            j.pipes[j.npipes++] = pp;
            npipes++;
        }
        if (j.w || j.npipes) list_jobs[nlist_jobs++] = j;
        else free(j.pipes);
    }
    free(pfirst);
    free(at);
    free(byprog);
    LOG("[list] %d new programs and %d pipelines to build in the background (%d pipelines there already)\n", nnew, npipes, nhave);
    if (nlist_jobs) run_job_at(list_build, NULL, true);
}

// ---- =convert: which shaders and keys the records of cache/warm.bin belong to. A record has everything but that: its
// translations' cache hashes (of the code and the key), and the pipeline's state, which holds most of the key: the vertex
// inputs' and color outputs' kinds. So every shader of the game is hashed with every key the records call for, and what
// comes out is looked up. Not in the state, so tried: integer vertex inputs the shader doesn't use (they are in the key
// all the same), and the fragment shader's 1D slots bound to buffer textures.
static uint8_t vk_kind(VkFormat f) {  // 0 float, 1 signed, 2 unsigned (as attr_kind / rt_kind)
    static const uint8_t u[] = {13, 20, 27, 34, 41, 48, 55, 62, 68, 74, 81, 88, 95, 98, 101, 104, 107};  // (each _UINT; _SINT after it)
    for (size_t i = 0; i < sizeof u; i++) if ((int)f == u[i] || (int)f == u[i] + 1) return (int)f == u[i] ? 2 : 1;
    return 0;
}

typedef struct { uint64_t xh; int sh; ShaderKey key; } ListHit;  // (a wanted translation; sh -1: not found yet)
static ListHit *hit_tab;
static uint32_t hit_cap;
static ListHit *hit_slot(uint64_t xh) {
    uint32_t i = (uint32_t)(xh ^ (xh >> 29)) & (hit_cap - 1);
    while (hit_tab[i].xh && hit_tab[i].xh != xh) i = (i + 1) & (hit_cap - 1);
    return &hit_tab[i];
}
static int hit_try(const FoundShader *f, int i, const ShaderKey *k, bool old) {
    int n = 0;
    for (int o = 0; o <= (int)old; o++) {
        xlat_old_brx = o;
        uint64_t xh = xlat_key(f[i].code, f[i].s.max, (int)f[i].s.stage, k);
        ListHit *h = xh ? hit_slot(xh) : NULL;
        if (h && h->xh && h->sh < 0) { h->sh = i; h->key = *k; n++; }
    }
    xlat_old_brx = false;
    return n;
}
static int key_add(ShaderKey *keys, int n, int cap, const ShaderKey *k) {
    for (int i = 0; i < n; i++) if (!memcmp(&keys[i], k, sizeof *k)) return n;
    if (n < cap) keys[n++] = *k;
    return n;
}

static void list_match(const FoundShader *f, int nf) {  // (its own thread; the game goes on)
    enum { KEYS = 8192, PAIRS = 8 };
    uint64_t t0 = SDL_GetTicksNS();
    FILE *file = fopen(warm_path(false), "rb");
    uint32_t hdr[4] = {0};
    if (!file || fread(hdr, sizeof hdr, 1, file) != 1 || hdr[0] != WARM_MAGIC || hdr[1] != WARM_VERSION || hdr[2] != sizeof(WarmRec)) {
        LOG("[list] convert: no usable %s\n", warm_path(false));
        if (file) fclose(file);
        return;
    }
    WarmRec *r = malloc(WARM_PIPES * sizeof *r);
    int nr = r ? (int)fread(r, sizeof *r, WARM_PIPES, file) : 0;
    fclose(file);
    hit_cap = 1 << 16;
    hit_tab = calloc(hit_cap, sizeof *hit_tab);
    ShaderKey *vk = calloc(KEYS, sizeof *vk), *fk = calloc(KEYS, sizeof *fk);
    if (!nr || !hit_tab || !vk || !fk) { LOG("[list] convert: nothing to convert\n"); free(r); free(hit_tab); free(vk); free(fk); return; }
    maxwell_gmem_base = HEAP_BASE;  // (as translate_program: part of the hash)
    maxwell_gmem_size = HEAP_MAX;
    int nvk = 0, nfk = 0, npair = 0;
    struct { uint8_t slot, kind; } pair[PAIRS];
    for (int i = 0; i < nr; i++) {
        for (int s = 0; s < 2; s++) {
            ListHit *h = hit_slot(r[i].xh[s]);
            if (r[i].xh[s] && !h->xh) { h->xh = r[i].xh[s]; h->sh = -1; }
        }
        ShaderKey v, c;
        memset(&v, 0, sizeof v);
        memset(&c, 0, sizeof c);
        v.glsl = c.glsl = 1;
        v.flip_y = c.flip_y = nvn_window_origin() == 0;
        v.depth_minus_one = nvn_depth_mode() == 0;
        for (int a = 0; a < 32 && !maxwell_vs_raw_attribs; a++) {
            if (!(r[i].k.attr_mask >> a & 1) || !(v.attr_kind[a] = vk_kind((VkFormat)r[i].k.attr_fmt[a]))) continue;
            bool have = false;
            for (int p = 0; p < npair; p++) have |= pair[p].slot == a && pair[p].kind == v.attr_kind[a];
            if (!have && npair < PAIRS) { pair[npair].slot = (uint8_t)a; pair[npair++].kind = v.attr_kind[a]; }
        }
        for (uint32_t a = 0; a < r[i].k.ncolor && a < 8; a++) c.rt_kind[a] = vk_kind(r[i].k.color[a]);
        c.vs_out_mask = r[i].vs_out_mask;
        nvk = key_add(vk, nvk, KEYS, &v);
        nfk = key_add(fk, nfk, KEYS, &c);
    }
    int nv = 0, ns[2] = {0}, hits[2][2] = {{0}}, want[2] = {0};
    for (int i = 0; i < nf; i++) ns[f[i].s.stage == STAGE_FRAGMENT]++;
    for (int i = 0; i < nf; i++) {  // the keys as the states say
        bool frag = f[i].s.stage == STAGE_FRAGMENT;
        const ShaderKey *k = frag ? fk : vk;
        bool jump = !maxwell_input_size(f[i].code, f[i].s.max, (int)f[i].s.stage);  // (a jump table: also its key before 0185)
        for (int j = 0; j < (frag ? nfk : nvk); j++) hits[frag][0] += hit_try(f, i, &k[j], jump);
    }
    int left[2] = {0};  // (each second try only if something is still missing)
    for (int i = 0; i < nr; i++) for (int s = 0; s < 2; s++) left[s] += hit_slot(r[i].xh[s])->sh < 0;
    int nbase = nvk;  // vertex shaders again, with integer inputs they don't use added
    for (int j = 0; j < nbase && left[0]; j++)
        for (uint32_t m = 1; m < 1u << npair; m++) {
            ShaderKey k = vk[j];
            bool ok = true;
            for (int p = 0; p < npair; p++)
                if (m >> p & 1) { if (k.attr_kind[pair[p].slot]) ok = false; else k.attr_kind[pair[p].slot] = pair[p].kind; }
            if (ok) nvk = key_add(vk, nvk, KEYS, &k);
        }
    for (int i = 0; i < nf; i++) {
        if (f[i].s.stage != STAGE_VERTEX || !maxwell_input_size(f[i].code, f[i].s.max, STAGE_VERTEX)) continue;
        for (int j = nbase; j < nvk; j++) hits[0][1] += hit_try(f, i, &vk[j], false);
    }
    for (int i = 0; i < nf; i++) {  // fragment shaders again, with buffer textures in their 1D slots
        if (f[i].s.stage != STAGE_FRAGMENT || !left[1]) continue;
        ShaderKey k = fk[0];
        k.vs_out_mask = ~0u;
        pthread_mutex_lock(&translate_lock);
        ShaderInfo *si = maxwell_translate(f[i].code, f[i].s.max, STAGE_FRAGMENT, &k);
        pthread_mutex_unlock(&translate_lock);
        uint32_t m = 0;
        for (int t = 0; si->msl && t < si->ntex && t < 32; t++)
            if (si->tex[t].type == TEXTYPE_1D && !si->tex[t].is_image) m |= 1u << t;
        maxwell_free(si);
        if (!m) continue;
        nv++;
        bool few = __builtin_popcount(m) <= 4;
        for (uint32_t s = m; s; s = few ? (s - 1) & m : 0)  // (all of them bound, then each part of them)
            for (int j = 0; j < nfk; j++) { k = fk[j]; key_set_buf_mask(&k, s); hits[1][1] += hit_try(f, i, &k, false); }
    }
    int nmiss[3] = {0}, npipe = 0;
    for (int i = 0; i < nr; i++) {
        const ListHit *v = hit_slot(r[i].xh[0]), *g = hit_slot(r[i].xh[1]);
        if (v->sh < 0 || g->sh < 0) { nmiss[v->sh >= 0 ? 1 : g->sh >= 0 ? 0 : 2]++; continue; }
        const ListShader *a = &f[v->sh].s, *b = &f[g->sh].s;
        const uint64_t h[2] = {a->h, b->h};
        const uint32_t n[2] = {a->n, b->n}, max[2] = {a->max, b->max};
        ShaderKey k = g->key;
        k.vs_out_mask = 0;  // (as recorded: worked out again when used)
        if (key_buf_mask(&k)) {  // (the draw asks for the program without buffer textures first)
            ShaderKey base = k;
            key_set_buf_mask(&base, 0);
            vk_list_note_prog(h, n, max, &v->key, &base);
        }
        PipeKey pk = r[i].k;
        pk.prog = NULL;
        for (uint32_t c = pk.ncolor; c < 8; c++) pk.color[c] = VK_FORMAT_UNDEFINED;  // (as warm_start cleans old records)
        vk_list_note_pipe(vk_list_note_prog(h, n, max, &v->key, &k), &pk);
        npipe++;
    }
    for (uint32_t i = 0; i < hit_cap; i++) want[0] += hit_tab[i].xh != 0;
    LOG("[list] convert: %d pipelines in %s, %d different translations; %d vertex and %d fragment shaders in the game, tried with %d "
        "and %d keys\n", nr, warm_path(false), want[0], ns[0], ns[1], nvk, nfk);
    LOG("[list] convert: found %d vertex (%d with unused integer inputs) and %d fragment translations (%d with buffer textures; %d "
        "shaders can have them)\n", hits[0][0] + hits[0][1], hits[0][1], hits[1][0] + hits[1][1], hits[1][1], nv);
    LOG("[list] convert: %d of %d pipelines converted; without a shader: %d vertex, %d fragment, %d both; %.1f s\n", npipe, nr,
        nmiss[0], nmiss[1], nmiss[2], (SDL_GetTicksNS() - t0) / 1e9);
    free(r);
    free(hit_tab);
    free(vk);
    free(fk);
}

static void list_start(void) {  // (the drawing thread, at the first draw)
    if (!vk_list_mode()) return;
    if (vk_list_mode() == 2) { vk_list_record_start(sizeof(PipeKey), g_vk.props.vendorID, list_flags()); return; }
    if (vk_list_mode() == 3) { vk_list_convert_start(sizeof(PipeKey), g_vk.props.vendorID, list_flags(), list_match); return; }
    if (warm_off() || maxwell_dbg_code) { LOG("[list] not used: the prewarm is off\n"); return; }
    list_t0 = SDL_GetTicksNS();
    if (!vk_list_load(&list, sizeof(PipeKey), g_vk.props.vendorID, list_flags())) return;
    list_x = calloc((size_t)list.npr + 1, sizeof *list_x);
    list_code = calloc((size_t)list.nsh + 1, sizeof *list_code);
    for (int i = 0; i < list.nsh; i++) if (list.sh[i].at.kind == PLACE_PROGRAM) list_read(i);  // (here: a reboot wipes the program)
    LOG("[list] LARECOMP_SHADER_LIST=1: shader-list.bin has %d programs, %d pipelines, %d shaders\n", list.npr, list.npipe, list.nsh);
    run_job_at(list_prepare, NULL, true);
}

// ================================================================== shader preparation (--prepare-shaders, 0093, test)
// Builds the game's shaders before play, from the player's own game files: each one's translation (cache/xlat), SPIR-V
// (cache/spirv) and pipeline library (LARECOMP_VK_GPL; the pipeline cache and the driver's own), so the game's first
// use of a shader finds them all built. Shaders are found by the marker the game's own shaders carry (objects.c
// set_shaders: the NVN code header, then the shader program header's type and stage). A fragment shader's
// translation depends on the vertex shader it runs with (its outputs), so each fragment shader is prepared with the
// vertex shaders just before it in the file: the run of vertex shaders since the previous fragment shaders.
// Keys as the game sets them: float vertex inputs and colour outputs, no buffer textures, FE3H's window origin
// (mode 1, upper left) and depth mode (never set: 0, [-1,1]). A key the game uses that differs from these is a
// shader still built in play; the cold run's "translated N (M cached)" shows how many.
// Not covered: compute shaders (no header marker; the large ones stay skipped as in play) and compressed files.
#define PREP_MAX 0x10000  // (code read per shader: play's own limit when the control section gives none)
#define PREP_VRUN 4       // (vertex shaders a fragment shader is paired with, at most)
typedef struct { uint8_t *code; size_t max; uint64_t h; } PrepShader;
static PrepShader *prep_sh;
static int prep_nsh, prep_capsh;
static uint64_t *prep_seen;  // (open addressing: shader and pair hashes already taken)
static size_t prep_seen_cap = 1 << 18, prep_seen_n;
static int prep_full;  // (pairs left out: the table three-quarters full)
static int prep_nfiles, prep_nvs, prep_nfs, prep_nother, prep_ndup, prep_npairs, prep_lone;
static _Atomic int prep_left, prep_ok, prep_fail, prep_buf;
static _Atomic int prep_cs_ok, prep_cs_big, prep_cs_fail;  // (compute shaders, beside build_compute)
static int prep_ncs;
static _Atomic uint64_t prep_job_ns;
static _Atomic bool prep_cancel;  // (the start screen's Cancel: reading stops, queued jobs return at once)
static _Atomic int prep_files_total, prep_files_read;  // (counted before reading, and read: for the progress shown)
static _Atomic int prep_queued;  // (jobs queued in all: for the progress shown)
static _Atomic int prep_skipped;  // (jobs that returned unbuilt on a cancel)
typedef struct { Prog *p; } PrepJob;
void vk_pipeline_cache_save(void);  // (device.c)

static bool prep_seen_add(uint64_t h) {  // false: already there
    if (!h) h = 1;
    if (prep_seen_n >= prep_seen_cap / 4 * 3) { prep_full++; return false; }  // (never full: the probe always ends)
    size_t m = prep_seen_cap - 1, i = (size_t)(h ^ (h >> 29)) & m;
    for (; prep_seen[i]; i = (i + 1) & m)
        if (prep_seen[i] == h) return false;
    prep_seen[i] = h;
    prep_seen_n++;
    return true;
}

// A shader's control section (objects.c set_shaders reads it): u32 0x98761234 first, the constant offset and size
// at 0x700 / 0x6FC, the compute workgroup size at 0x748; in the game's files a graphics shader's code header follows it
#define PREP_CTRL 0x850
#define PREP_CTRL_CS 0x848  // (compute: no code header, the code 8 bytes earlier; seen for shaders found from play, 0103)
static bool prep_ctrl_ok(const uint8_t *ctrl) {
    if (*(const uint32_t *)ctrl != 0x98761234u) return false;
    uint32_t size = *(const uint32_t *)(ctrl + 0x6FC), off = *(const uint32_t *)(ctrl + 0x700);
    return off % 4 == 0 && off <= PREP_MAX && size < (1u << 20);
}
static void prep_cs(const uint8_t *code, size_t max, const uint32_t local[3]);  // (compute: below, beside build_compute)

// cmax: the control section's constant offset (the code's end as play reads it, objects.c set_shaders), 0 if none
static int prep_shader(const uint8_t *code, size_t avail, size_t cmax) {  // index into prep_sh (de-duplicated), -1: not a shader
    size_t max = cmax ? cmax : PREP_MAX;
    if (max > avail) max = avail;
    // (bytes kept: at least 0x230, the translator's hash of a graphics shader reads 0x200 from 0x30 whatever max is)
    size_t copy = max < 0x230 ? 0x230 : max;
    uint32_t sph0 = *(const uint32_t *)(code + 0x30);
    int stage = ((sph0 >> 10) & 0xF) == 1 ? STAGE_VERTEX : ((sph0 >> 10) & 0xF) == 5 ? STAGE_FRAGMENT : -1;
    size_t n = stage < 0 || max < 0x88 || copy > avail ? 0 : maxwell_input_size(code, max, stage);
    if (!n) { prep_nother++; return -1; }
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)stage;
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    for (int i = prep_nsh - 1; i >= 0 && i >= prep_nsh - 64; i--)  // (the same shader again nearby: one entry)
        if (prep_sh[i].h == h) { prep_ndup++; return i; }
    if (!prep_seen_add(h)) {  // (met before elsewhere: find it)
        for (int i = 0; i < prep_nsh; i++) if (prep_sh[i].h == h) { prep_ndup++; return i; }
    }
    if (prep_nsh == prep_capsh) {
        prep_capsh = prep_capsh ? prep_capsh * 2 : 1024;
        prep_sh = realloc(prep_sh, prep_capsh * sizeof *prep_sh);
    }
    PrepShader *s = &prep_sh[prep_nsh];
    s->code = malloc(copy);
    memcpy(s->code, code, copy);
    s->max = max;
    s->h = h;
    if (stage == STAGE_VERTEX) prep_nvs++; else prep_nfs++;
    return prep_nsh++;
}

// One program: translate, compile (both libraries), then free all but the libraries. Returns the fragment shader's
// 1D texture slots (buffer texture candidates, below); -1 when the program didn't build.
static int64_t prep_build(Prog *p) {
    maxwell_gmem_base = HEAP_BASE;  // (as translate_program: part of the translation's hash)
    maxwell_gmem_size = HEAP_MAX;
    p->vi = translate_cached((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX, &p->vkey, &p->xh[0]);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = translate_cached((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT, &p->fkey, &p->xh[1]);
    }
    if (p->vi->msl && p->fi->msl) {
        p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
        compile_program(p);
    }
    int64_t m = -1;
    if (atomic_load(&p->state) == 1) {
        m = 0;
        for (int i = 0; i < p->fi->ntex && i < 32; i++)
            if (p->fi->tex[i].type == TEXTYPE_1D && !p->fi->tex[i].is_image) m |= 1u << i;
    }
    // (only the libraries are kept, in gpl_sh_tab; the layouts too, being small)
    if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
    if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
    maxwell_free(p->vi);
    maxwell_free(p->fi);
    return m;
}

static void prep_job(void *arg) {
    PrepJob *j = arg;
    Prog *p = j->p;
    if (atomic_load(&prep_cancel)) { free(p); free(j); atomic_fetch_add(&prep_skipped, 1); atomic_fetch_sub(&prep_left, 1); return; }
    uint64_t t0 = SDL_GetTicksNS();
    in_prewarm = true;  // (libraries built here, one after the other; timing counted apart from play's)
    Prog keep = *p;     // (the inputs, for a second variant)
    int64_t m = prep_build(p);
    atomic_fetch_add(m >= 0 ? &prep_ok : &prep_fail, 1);
    // A fragment shader's 1D textures may be bound to buffer textures (data tables), which play translates with
    // those slots in the key (buffer_texture_mask): also the variant with every 1D slot a buffer texture
    if (m > 0) {
        Prog *q = calloc(1, sizeof *q);
        memcpy(q->code, keep.code, sizeof q->code);
        memcpy(q->cmax, keep.cmax, sizeof q->cmax);
        q->vkey = keep.vkey;
        q->fkey = keep.fkey;
        key_set_buf_mask(&q->fkey, (uint32_t)m);
        atomic_fetch_add(prep_build(q) >= 0 ? &prep_buf : &prep_fail, 1);
        free(q);
    }
    in_prewarm = false;
    free(p);
    atomic_fetch_add(&prep_job_ns, SDL_GetTicksNS() - t0);
    atomic_fetch_sub(&prep_left, 1);
    free(j);
}

static void prep_pair(int vs, int fs) {
    uint64_t h = (prep_sh[vs].h * 0x9E3779B97F4A7C15ull) ^ prep_sh[fs].h;
    if (!prep_seen_add(h)) return;
    Prog *p = calloc(1, sizeof *p);
    p->code[0] = (uint64_t)(uintptr_t)prep_sh[vs].code;
    p->code[1] = (uint64_t)(uintptr_t)prep_sh[fs].code;
    p->cmax[0] = prep_sh[vs].max;
    p->cmax[1] = prep_sh[fs].max;
    p->vkey.glsl = p->fkey.glsl = 1;
    p->vkey.flip_y = p->fkey.flip_y = false;  // (window origin mode 1)
    p->vkey.depth_minus_one = true;           // (depth mode 0)
    PrepJob *j = malloc(sizeof *j);
    j->p = p;
    prep_npairs++;
    atomic_fetch_add(&prep_queued, 1);
    atomic_fetch_add(&prep_left, 1);
    run_job_at(prep_job, j, true);
}

static void prep_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    prep_nfiles++;
    atomic_fetch_add(&prep_files_read, 1);
    enum { CHUNK = 64 << 20, KEEP = PREP_MAX + PREP_CTRL + 0x40 };  // (a marker near a chunk's end: read on with the next)
    uint8_t *buf = malloc(CHUNK + KEEP);
    size_t have = 0;
    int vrun[PREP_VRUN], nv = 0;
    bool frun = false;
    size_t start = 0;  // (after the first chunk: PREP_CTRL bytes kept before it, a control section right before a code header)
    for (bool eof = false; !eof && !atomic_load(&prep_cancel);) {
        size_t got = fread(buf + have, 1, CHUNK + KEEP - have, f);
        eof = got < CHUNK + KEEP - have;
        have += got;
        size_t lim = eof ? have : have - KEEP;  // (markers starting before lim are looked at now)
        for (size_t p = start; p + 0x34 <= have && p < lim; p++) {
            const uint8_t *q = memchr(buf + p, 0x78, lim - p);  // (u32 0x12345678, little-endian)
            if (!q) break;
            p = (size_t)(q - buf);
            if (p + 0x34 > have || *(const uint32_t *)q != 0x12345678u) continue;
            uint32_t sph0 = *(const uint32_t *)(q + 0x30);
            if (!((sph0 & 0x1F) == 1 || (sph0 & 0x1F) == 2) || ((sph0 >> 5) & 0x1F) != 3) continue;
            // (the control section right before the code, as the game's files keep them: play's exact code length)
            size_t cmax = 0;
            if (p >= PREP_CTRL && prep_ctrl_ok(q - PREP_CTRL)) cmax = *(const uint32_t *)(q - PREP_CTRL + 0x700);
            int i = prep_shader(q, have - p, cmax);
            if (i < 0) continue;
            if (((sph0 >> 10) & 0xF) == 1) {  // vertex: starts a new run after fragment shaders
                if (frun) { nv = 0; frun = false; }
                bool in = false;
                for (int k = 0; k < nv; k++) in |= vrun[k] == i;
                if (in) continue;
                if (nv == PREP_VRUN) { memmove(vrun, vrun + 1, sizeof vrun[0] * (PREP_VRUN - 1)); nv--; }
                vrun[nv++] = i;
            } else {
                frun = true;
                if (!nv) prep_lone++;
                for (int k = 0; k < nv; k++) prep_pair(vrun[k], i);
            }
            p += 0x33;  // (past this header)
        }
        // compute shaders: no code header, found by their control section (the code 0x848 bytes on)
        for (size_t p = start; p + PREP_CTRL + 8 <= have && p < lim; p++) {
            const uint8_t *q = memchr(buf + p, 0x34, lim - p);  // (u32 0x98761234, little-endian)
            if (!q) break;
            p = (size_t)(q - buf);
            if (p + PREP_CTRL + 8 > have || !prep_ctrl_ok(q)) continue;
            if (*(const uint32_t *)(q + PREP_CTRL) == 0x12345678u) continue;  // (graphics: above)
            const uint8_t *code = q + PREP_CTRL_CS;
            uint32_t cmax = *(const uint32_t *)(q + 0x700), local[3];
            for (int k = 0; k < 3; k++) { local[k] = *(const uint32_t *)(q + 0x748 + 4 * k); if (!local[k]) local[k] = 1; }
            size_t avail = have - p - PREP_CTRL_CS, max = cmax ? cmax : PREP_MAX;
            if (max > avail) max = avail;
            prep_cs(code, max, local);
            p += PREP_CTRL - 1;
        }
        if (!eof) { memmove(buf, buf + lim - PREP_CTRL, have - lim + PREP_CTRL); have -= lim - PREP_CTRL; start = PREP_CTRL; }
    }
    free(buf);
    fclose(f);
}

static void prep_walk(const char *dir, int depth, bool count) {  // count: only count the files (progress)
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && !atomic_load(&prep_cancel)) {
        if (e->d_name[0] == '.') continue;
        size_t n = strlen(e->d_name);
        if (n > 11 && !strcmp(e->d_name + n - 11, ".ktsl2stbin")) continue;  // (sound banks)
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat sb;
        if (stat(path, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { if (depth < 12) prep_walk(path, depth + 1, count); }
        else if (count) atomic_fetch_add(&prep_files_total, 1);
        else prep_file(path);
    }
    closedir(d);
}

// Preparing runs on a thread of its own: --prepare-shaders (main.c) waits for it; the start screen's Prepare Shaders
// (ui/launcher.mm) shows its progress and can cancel it. Phase: 0 idle, 1 reading the files, 2 building, 3 done,
// 4 cancelled (all of its jobs returned).
static _Atomic int prep_phase;
static pthread_t prep_thread;
static char prep_root[1024];

static void prep_free(void) {  // (the shaders read: once every job has returned)
    for (int i = 0; i < prep_nsh; i++) free(prep_sh[i].code);
    free(prep_sh);
    prep_sh = NULL;
    prep_nsh = prep_capsh = 0;
    free(prep_seen);
    prep_seen = NULL;
    prep_seen_n = 0;
}
static void prep_reset(void) {  // (between runs: nothing of the last one queued any more)
    prep_free();
    prep_full = prep_nfiles = prep_nvs = prep_nfs = prep_nother = prep_ndup = prep_npairs = prep_lone = prep_ncs = 0;
    atomic_store(&prep_ok, 0); atomic_store(&prep_fail, 0); atomic_store(&prep_buf, 0);
    atomic_store(&prep_cs_ok, 0); atomic_store(&prep_cs_big, 0); atomic_store(&prep_cs_fail, 0);
    atomic_store(&prep_job_ns, 0);
    atomic_store(&prep_files_total, 0);
    atomic_store(&prep_files_read, 0);
    atomic_store(&prep_queued, 0);
    atomic_store(&prep_skipped, 0);
}

// The marker of a finished run (cache/prepared): which translator and settings it was for, so the start screen can
// say whether the shaders are prepared
static void prep_marker_id(char *b, size_t n) {
    snprintf(b, n, "%s raw %d", TRANSLATOR_ID, maxwell_vs_raw_attribs ? 1 : 0);
}

static void *prep_main(void *arg) {
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();
    prep_seen = calloc(prep_seen_cap, sizeof *prep_seen);
    const char *sub[2] = {"romfs", "dlc"};
    char dir[1024 + 8];
    for (int pass = 0; pass < 2; pass++)  // (pass 0: count the files, for the progress; pass 1: read them)
        for (int i = 0; i < 2; i++) {
            snprintf(dir, sizeof dir, "%s/%s", prep_root, sub[i]);
            prep_walk(dir, 0, pass == 0);
        }
    uint64_t t_scan = SDL_GetTicksNS();
    LOG("[prepare] %d files read in %.1f s: %d vertex and %d fragment shaders (%d repeats, %d other stages or not "
        "translatable), %d fragment shaders with no vertex shader before them; %d programs and %d compute shaders to build%s\n",
        prep_nfiles, (t_scan - t0) / 1e9, prep_nvs, prep_nfs, prep_ndup, prep_nother, prep_lone, prep_npairs, prep_ncs,
        prep_full ? " (some left out: too many)" : "");
    bool cut = atomic_load(&prep_cancel);  // (cancelled while reading: some files not read)
    atomic_store(&prep_phase, 2);
    uint64_t next = t_scan + 5000000000ull;
    while (atomic_load(&prep_left) > 0) {
        SDL_Delay(50);
        if (SDL_GetTicksNS() >= next) {
            next += 5000000000ull;
            LOG("[prepare] %d of %d built (%.0f s)\n", prep_npairs + prep_ncs - atomic_load(&prep_left), prep_npairs + prep_ncs,
                (SDL_GetTicksNS() - t_scan) / 1e9);
        }
    }
    if (cut || atomic_load(&prep_skipped)) {  // (a Cancel after the last job: the run finished anyway)
        LOG("[prepare] cancelled after %.1f s\n", (SDL_GetTicksNS() - t0) / 1e9);
        vk_pipeline_cache_save();  // (what was built so far is kept)
        prep_free();
        atomic_store(&prep_phase, 4);  // (the counts stay as they were until the next run resets them)
        return NULL;
    }
    int libs = 0;
    for (int i = 0; i < GPL_SH_TAB; i++)
        if (gpl_sh_tab[i] && gpl_sh_tab[i]->lib) libs++;
    LOG("[prepare] done in %.1f s (%.1f s building, %.1f s of worker time): %d programs built (and %d buffer-texture "
        "variants), %d failed; translations "
        "%llu new, %llu cached; %d shader libraries (%llu programs shared one)\n",
        (SDL_GetTicksNS() - t0) / 1e9, (SDL_GetTicksNS() - t_scan) / 1e9, atomic_load(&prep_job_ns) / 1e9,
        atomic_load(&prep_ok), atomic_load(&prep_buf), atomic_load(&prep_fail), (unsigned long long)atomic_load(&xlat_misses),
        (unsigned long long)atomic_load(&xlat_hits), libs, (unsigned long long)atomic_load(&bt_lib_reused));
    LOG("[prepare] compute shaders: %d built (with their buffer-texture variants), %d very large ones skipped as in play, "
        "%d not translated or not built\n", atomic_load(&prep_cs_ok), atomic_load(&prep_cs_big), atomic_load(&prep_cs_fail));
    vk_pipeline_cache_save();
    {
        char id[128];
        prep_marker_id(id, sizeof id);
        mkdir("cache", 0755);
        if (!prep_full) {  // (not when some were left out: the table full)
            FILE *f = fopen("cache/prepared", "w");
            if (f) { fprintf(f, "%s\n", id); fclose(f); }
        }
    }
    prep_free();
    atomic_store(&prep_phase, 3);  // (the counts stay as they were until the next run resets them)
    return NULL;
}

// Whether preparing can run here: pipeline libraries on (LARECOMP_VK_GPL=1 on a GPU that has them)
bool vk_prepare_available(void) { return g_vk.gpl; }

// Start preparing (no-op while a run is going); false: not available
bool vk_prepare_start(const char *root) {
    if (!g_vk.gpl) return false;
    int ph = atomic_load(&prep_phase);
    if (ph == 1 || ph == 2) return true;
    prep_reset();  // (the last run's thread has finished: phase 0, 3 or 4)
    snprintf(prep_root, sizeof prep_root, "%s", root);
    atomic_store(&prep_cancel, false);
    atomic_store(&prep_phase, 1);
    LOG("[prepare] started\n");
    if (pthread_create(&prep_thread, NULL, prep_main, NULL)) {
        LOG("[prepare] couldn't start a thread: nothing prepared\n");
        atomic_store(&prep_phase, 0);
        return false;
    }
    pthread_detach(prep_thread);  // (nobody joins it: its end is the phase)
    return true;
}

void vk_prepare_cancel(void) {
    int ph = atomic_load(&prep_phase);
    if (ph == 1 || ph == 2) atomic_store(&prep_cancel, true);
}

// Phase as above; *frac the progress (0..1); *done / *total what's built (while building)
int vk_prepare_status(float *frac, int *done, int *total) {
    int ph = atomic_load(&prep_phase);
    int tf = atomic_load(&prep_files_total), all = atomic_load(&prep_queued), left = atomic_load(&prep_left);
    // Shaders are built while the files are still being read: the progress is both together - reading 30%, building
    // 70% - and, while reading, the jobs still to come are estimated from the share of files read so far
    float f = 0;
    if (ph == 1 || ph == 2) {
        float rd = ph == 2 ? 1 : tf ? (float)atomic_load(&prep_files_read) / (float)tf : 0;
        float est = all;
        if (ph == 1 && rd > 0.05f && all / rd > est) est = all / rd;
        f = 0.3f * rd + 0.7f * (est > 0 ? (float)(all - left) / est : 0);
    } else if (ph == 3) f = 1;
    if (f > 1) f = 1;
    {   // (never backwards: the estimate moves)
        static float last;
        static int last_ph;
        if (ph != last_ph && (ph == 1 || ph == 0)) last = 0;
        last_ph = ph;
        if (f < last && (ph == 1 || ph == 2)) f = last;
        last = f;
    }
    if (frac) *frac = f;
    if (done) *done = all - left;
    if (total) *total = all;
    return ph;
}

// A finished run for the translator and settings in use now (cache/prepared)
bool vk_prepare_was_done(void) {
    char id[128], line[160] = {0};
    prep_marker_id(id, sizeof id);
    FILE *f = fopen("cache/prepared", "r");
    if (!f) return false;
    bool ok = fgets(line, sizeof line, f) && !strncmp(line, id, strlen(id)) && (line[strlen(id)] == '\n' || !line[strlen(id)]);
    fclose(f);
    return ok;
}

// (main.c, --prepare-shaders: the window is up, hidden; returns when every shader is built)
void vk_prepare_shaders(const char *root) {
    if (!g_vk.gpl) {
        LOG("[prepare] needs pipeline libraries (LARECOMP_VK_GPL=1 on a GPU that has them): nothing prepared\n");
        return;
    }
    if (!vk_prepare_start(root)) return;
    while (atomic_load(&prep_phase) < 3) { SDL_PumpEvents(); SDL_Delay(50); }
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static float feedback_scale[4][2];  // the snapshot's actual allocation, including output-resolution UI promotion at the cut
static int nfeedback;
static uint64_t g_cur_fs_hash;

typedef struct {
    uintptr_t key;  // allocation lookup only, never dereferenced
    TexBackend copy;
    VkImage source_image;
    uint64_t source_generation;
    uint64_t used;
} Snap;
static Snap snaps[16];
static uint64_t snap_clock;

// Only the last copy for a texture can supply retained contents, even when older allocations are cached.
static Snap *snap_latest[8];
static bool snap_ok[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static unsigned snap_next_latest;

static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++)
        if (snap_ok[i] && (!t || snap_latest[i]->key == (uintptr_t)t)) { snap_ok[i] = false; snap_why[i] = snap_reason; }
}

static void snapshot_disown(Snap *s) {
    for (int i = 0; i < 8; i++)
        if (snap_latest[i] == s) { snap_latest[i] = NULL; snap_ok[i] = false; }
    s->key = 0;
    s->source_image = VK_NULL_HANDLE;
    s->source_generation = 0;
}

static void snapshot_release_image(TexBackend *b) {
    if (!b->image) return;
    vk_views_forget(b);
    vk_defer_image(b->image, b->mem);
    *b = (TexBackend){0};
}

static void snapshots_reset(void) {
    for (int i = 0; i < 16; i++)
        if (snaps[i].key) {
            snapshot_disown(&snaps[i]);
            snapshot_release_image(&snaps[i].copy);
        }
    nfeedback = 0;
    snap_clock = 0;
    snap_next_latest = 0;
}

static bool snapshot_shape_matches(const TexBackend *copy, const TexBackend *src) {
    return copy->image && copy->width == src->width && copy->height == src->height && copy->format == src->format &&
           copy->samples == src->samples && copy->aspect == src->aspect;
}

static Snap *snapshot_find(NvnTexture *t, const TexBackend *src) {
    for (int i = 0; i < 16; i++)
        if (snaps[i].key == (uintptr_t)t && snapshot_shape_matches(&snaps[i].copy, src)) return &snaps[i];
    return NULL;
}

static int snapshot_latest_slot(NvnTexture *t) {
    for (int i = 0; i < 8; i++)
        if (snap_latest[i] && snap_latest[i]->key == (uintptr_t)t) return i;
    return -1;
}

static bool snapshot_reusable(Snap *s, int slot, const TexBackend *src, bool retain_depth) {
    return s && slot >= 0 && snap_latest[slot] == s && s->source_image == src->image &&
           s->source_generation == src->image_generation && (snap_ok[slot] || retain_depth);
}

static void snapshot_copied(Snap *s, int slot, const TexBackend *src) {
    s->source_image = src->image;
    s->source_generation = src->image_generation;
    if (slot < 0) slot = snap_next_latest++ & 7;
    snap_latest[slot] = s;
    snap_ok[slot] = true;
}

void vk_texture_bindings_forget(NvnTexture *t) {
    bool bound = st.rt.depth == t;
    if (bound) st.rt.depth = NULL;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] == t) { st.rt.color[i] = NULL; bound = true; }
    if (bound) {
        vk_end_pass();
        st.rt_dirty = true;
    }
    if (dbg_depth == t) dbg_depth = NULL;
    for (int i = 0; i < dbg_ncolor; i++) if (dbg_color[i] == t) dbg_color[i] = NULL;
    for (int i = 0; i < nfeedback; i++) if (feedback_tex[i] == t) { nfeedback = 0; break; }
    for (int i = 0; i < 16; i++)
        if (snaps[i].key == (uintptr_t)t) {
            snapshot_disown(&snaps[i]);
            snapshot_release_image(&snaps[i].copy);
        }
}

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

static Snap *snapshot_image(NvnTexture *t, const TexBackend *src, Snap *s) {
    if (!s) {
        // Sharp Menus alternates the base and promoted sizes. A third shape for
        // this texture replaces its older one even if the global cache has room.
        Snap *oldest = NULL, *free_slot = NULL;
        int count = 0;
        s = &snaps[0];
        for (int i = 0; i < 16; i++) {
            Snap *entry = &snaps[i];
            if (entry->key == (uintptr_t)t) {
                count++;
                if (!oldest || entry->used < oldest->used) oldest = entry;
            }
            if (!entry->key && !free_slot) free_slot = entry;
            if (entry->used < s->used) s = entry;
        }
        if (count >= 2) s = oldest;
        else if (free_slot) s = free_slot;
        // Drop retained contents before recycling a slot; pending GPU users keep their views until retirement.
        snapshot_disown(s);
        if (!snapshot_shape_matches(&s->copy, src)) snapshot_release_image(&s->copy);
        s->key = (uintptr_t)t;
    }
    s->used = ++snap_clock;
    TexBackend *d = &s->copy;
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return s;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    // The destination now holds the alias contents even though its backing and extent did not change.
    // A self-writing depth draw must snapshot the materialized contents.
    d->image_generation = 0;
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        s->image_generation = 0;
        d->image_generation = 0;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!is_attachment(t)) continue;
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = snapshot_latest_slot(t);
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            TexBackend *ui_src = ups_ui_sample(t);
            if (ui_src) src = ui_src;
            // Texture addresses and Vulkan handles can both be recycled. Give each
            // feedback source a fresh identity on first use after allocation or reseed.
            static uint64_t next_generation;
            if (!src->image_generation) src->image_generation = ++next_generation;
            Snap *existing = snapshot_find(t, src);
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && snapshot_reusable(existing, si, src, !ui_src && self_write)) {
                existing->used = ++snap_clock;
                feedback_tex[nfeedback] = t;
                feedback_scale[nfeedback][0] = (float)src->width / t->width;
                feedback_scale[nfeedback][1] = (float)src->height / t->height;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            Snap *snapshot = snapshot_image(t, src, existing);
            TexBackend *dst = &snapshot->copy;
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, 0, 1}, .dstSubresource = {src->aspect, 0, 0, 1},
                              .extent = {src->width, src->height, 1}};
            vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_scale[nfeedback][0] = (float)src->width / t->width;
            feedback_scale[nfeedback][1] = (float)src->height / t->height;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            snapshot_copied(snapshot, si, src);
            st.rt_dirty = true;
        }
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        uint32_t drv[0x800 / 4] = {0};
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[stage][i].addr;
                e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                e[2] = (uint32_t)st.sbuf[stage][i].size;
            }
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    static int full = -1;  // (test) LARECOMP_CBUF_FULL=1: dynamically indexed cbufs bound as a full 64 KB of guest memory
    if (full < 0) full = getenv("LARECOMP_CBUF_FULL") != NULL;
    if (full && (si->cbuf_dynamic & (1u << k))) size = 0x10000;
    else if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    return ubo_span(guest_copy(r.addr, size), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;

static bool gmem_import(uint64_t size) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)HEAP_BASE};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_wait_seq(submit_seq);
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    LOG("[vk] guest heap imported for shader global memory: %llu MB\n", (unsigned long long)(size >> 20));
    return true;
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

// ---- the guest heap in chunks, each imported when the game first uses it (g_vk.gmem_lazy: device.c)
// One import of the whole heap is a userptr buffer on Linux's amdgpu, and the kernel driver checks every page of it again
// at each submission that uses it: ~22 ms a submission for FE3H's 3.2 GB heap on a Steam Deck (under Proton too),
// ~10 fps even on the title screen. So there the heap is imported in 16 MB chunks, each the first time a draw or
// dispatch binds a range in it (vertex / index data, storage buffers, buffer textures, copies), and the chunks the game
// uses are all a submission carries. Shaders reach the chunks through a table of device addresses (binding
// GMEM_BUFFER_INDEX: translate.c, the lazy GLSL form); an access to a chunk not imported reads 0 (a store goes to a
// sink) and sets the chunk's miss flag, read once a frame (vk_gc_frame): the chunk is imported for the next frame.
// Imports stay until a reboot. LARECOMP_VK_GMEM_LAZY=1 / =0 forces chunks on / off (device.c).
#define GC_SHIFT MAXWELL_GMEM_CHUNK_SHIFT
#define GC_SIZE (1ull << GC_SHIFT)
#define GC_N ((int)(HEAP_MAX >> GC_SHIFT))
static struct { VkBuffer buf; VkDeviceMemory mem; uint64_t size; bool failed; } gc[GC_N];  // (size: the last can be short)
static VkBuffer gc_tab_buf, gc_sink_buf;
static VmaAllocation gc_tab_mem, gc_sink_mem;
static volatile uint32_t *gc_tab;  // uvec4 chunk[GC_N + 1] (x, y: device address, z: words, 0 = none; [GC_N]: the sink), uint miss[GC_N]
#define GC_TAB_BYTES ((uint64_t)(GC_N + 1) * 16 + (uint64_t)GC_N * 4)

static uint64_t gc_address(VkBuffer b) {
    VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b};
    return vkGetBufferDeviceAddress(g_vk.dev, &ai);
}

// The table and the sink, once.
static bool gc_ready(void) {
    if (gc_tab) return true;
    static bool failed;
    if (failed) return false;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GC_TAB_BYTES,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    VkBufferCreateInfo si = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GC_SIZE,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    VmaAllocationCreateInfo sai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &gc_tab_buf, &gc_tab_mem, &info) != VK_SUCCESS ||
        vmaCreateBuffer(g_vk.vma, &si, &sai, &gc_sink_buf, &gc_sink_mem, NULL) != VK_SUCCESS) {
        LOG("[vk] guest heap chunks: no table / sink buffer: shader global memory reads return zero\n");
        failed = true;
        return false;
    }
    gc_tab = info.pMappedData;
    memset((void *)gc_tab, 0, GC_TAB_BYTES);
    uint64_t a = gc_address(gc_sink_buf);
    gc_tab[GC_N * 4 + 0] = (uint32_t)a, gc_tab[GC_N * 4 + 1] = (uint32_t)(a >> 32), gc_tab[GC_N * 4 + 2] = (uint32_t)(GC_SIZE / 4);
    vmaFlushAllocation(g_vk.vma, gc_tab_mem, 0, VK_WHOLE_SIZE);
    return true;
}

// Chunk i imported (now, if it wasn't). Within the game's heap (gmem_size) only.
static bool gc_import(int i) {
    if (i < 0 || i >= GC_N) return false;
    if (gc[i].buf) return true;
    if ((uint64_t)i << GC_SHIFT >= gmem_size) {  // (the heap may have grown since)
        uint64_t w = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
        gmem_size = w > HEAP_MAX ? HEAP_MAX : w;
    }
    if (gc[i].failed || (uint64_t)i << GC_SHIFT >= gmem_size || !gc_ready()) return false;
    static PFN_vkGetMemoryHostPointerPropertiesEXT props;
    if (!props) props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    void *host = (void *)(uintptr_t)(HEAP_BASE + ((uint64_t)i << GC_SHIFT));
    // (no further than the heap: past it the guest window is only reserved - Windows commits the heap alone)
    uint64_t size = gmem_size - ((uint64_t)i << GC_SHIFT);
    if (size > GC_SIZE) size = GC_SIZE;
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult r = props ? props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &mp) : VK_ERROR_FEATURE_NOT_PRESENT;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    if (r == VK_SUCCESS && mp.memoryTypeBits) {
        VkMemoryAllocateFlagsInfo fl = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .pNext = &fl,
                                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                                   .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
        r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    } else if (r == VK_SUCCESS) {
        r = VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    if (r == VK_SUCCESS) {
        VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                               .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
        r = vkCreateBuffer(g_vk.dev, &bi, NULL, &buf);
        if (r == VK_SUCCESS) r = vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    }
    if (r != VK_SUCCESS) {
        if (buf) vkDestroyBuffer(g_vk.dev, buf, NULL);
        if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
        gc[i].failed = true;
        LOG("[vk] guest heap chunk %d (%llx) import failed (%d): its shader reads return zero\n", i,
            (unsigned long long)(uintptr_t)host, (int)r);
        return false;
    }
    gc[i].buf = buf;
    gc[i].mem = mem;
    gc[i].size = size;
    uint64_t a = gc_address(buf);
    // the entry in one aligned 16-byte store: work already submitted may read it now, and must see all of it or none
    typedef uint32_t U4 __attribute__((vector_size(16), aligned(16)));
    *(volatile U4 *)(gc_tab + i * 4) = (U4){(uint32_t)a, (uint32_t)(a >> 32), (uint32_t)(size / 4), 0};
    vmaFlushAllocation(g_vk.vma, gc_tab_mem, (VkDeviceSize)i * 16, 16);
    if (!gc_count++) LOG("[vk] guest heap: imported in %llu MB chunks as the game uses them\n", (unsigned long long)(GC_SIZE >> 20));
    stat_gc_new++;
    return true;
}

// The chunks under heap range [addr, addr + size) imported.
static void gc_touch(uint64_t addr, uint64_t size) {
    if (!g_vk.gmem_lazy || !size || addr < HEAP_BASE || addr - HEAP_BASE >= HEAP_MAX) return;
    uint64_t lo = addr - HEAP_BASE, hi = lo + size;
    if (hi > HEAP_MAX) hi = HEAP_MAX;
    for (int i = (int)(lo >> GC_SHIFT); i <= (int)((hi - 1) >> GC_SHIFT); i++) gc_import(i);
}

// Once a frame (vk_frame_end, after the present): the chunks shaders found missing, imported for the next frame.
void vk_gc_frame(void) {
    if (!gc_tab) return;
    vmaInvalidateAllocation(g_vk.vma, gc_tab_mem, 0, VK_WHOLE_SIZE);
    volatile uint32_t *miss = gc_tab + (GC_N + 1) * 4;
    bool any = false;
    for (int i = 0; i < GC_N; i++) {
        if (!miss[i]) continue;
        miss[i] = 0;
        any = true;
        stat_gc_misses++;
        gc_import(i);  // (past the heap: refused now, asked again if the heap grows)
    }
    if (any) vmaFlushAllocation(g_vk.vma, gc_tab_mem, (VkDeviceSize)(GC_N + 1) * 16, (VkDeviceSize)GC_N * 4);
}

// Copies between the heap and another buffer (cp[k]: the heap offset is srcOffset, or dstOffset with to_heap): one
// copy from the whole-heap import, or one per chunk piece.
// False if some piece had no chunk (not copied).
static bool heap_copy(VkCommandBuffer cb, VkBuffer other, const VkBufferCopy *cp, int n, bool to_heap) {
    if (!g_vk.gmem_lazy) {
        if (to_heap) vkCmdCopyBuffer(cb, other, gmem_buf, (uint32_t)n, cp);
        else vkCmdCopyBuffer(cb, gmem_buf, other, (uint32_t)n, cp);
        return true;
    }
    bool all = true;
    for (int k = 0; k < n; k++) {
        uint64_t h = to_heap ? cp[k].dstOffset : cp[k].srcOffset, o = to_heap ? cp[k].srcOffset : cp[k].dstOffset, len = cp[k].size;
        while (len) {
            int c = (int)(h >> GC_SHIFT);
            uint64_t in = h & (GC_SIZE - 1), piece = GC_SIZE - in < len ? GC_SIZE - in : len;
            if (gc_import(c) && in < gc[c].size) {
                uint64_t p = piece < gc[c].size - in ? piece : gc[c].size - in;
                VkBufferCopy one = {to_heap ? o : in, to_heap ? in : o, p};
                if (to_heap) vkCmdCopyBuffer(cb, other, gc[c].buf, 1, &one);
                else vkCmdCopyBuffer(cb, gc[c].buf, other, 1, &one);
                all &= p == piece;
            } else {
                all = false;
            }
            h += piece, o += piece, len -= piece;
        }
    }
    return all;
}

// Is the heap reachable by the GPU (one import, or chunks)?
static bool heap_on(void) { return gmem_buf || (g_vk.gmem_lazy && gc_tab); }

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import;
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (!off && g_vk.gmem_lazy) {  // (chunks: the table; the chunks themselves as they are used)
        gmem_size = want;
        if (gc_ready()) return (VkDescriptorBufferInfo){gc_tab_buf, 0, GC_TAB_BYTES};
        off = 1;
    }
    if (!off && want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    static uint32_t zero[GC_TAB_BYTES / 4 > 1024 ? (GC_TAB_BYTES + 255) / 256 * 64 : 1024];  // (as large as the chunk table)
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;

static VkDescriptorBufferInfo gfast_info(void) {
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || !heap_on()) return;
    struct { uint64_t lo, hi; } r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers, 256-aligned
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    static uint64_t log_gfast = ~0ull;
    if (log_gfast == ~0ull) { const char *e = getenv("LARECOMP_LOG_GFAST"); log_gfast = e ? strtoull(e, NULL, 16) : 0; }
    if (log_gfast) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == log_gfast && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    if (!heap_copy(cb, gfast_buf, cp, m, false)) return;  // (a range with no chunk: the heap as before, empty table)
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
    if (!gfast_n) return;
    VkBufferCopy back[GMAP_MAX];
    for (int i = 0; i < gfast_n; i++) back[i] = (VkBufferCopy){gfast_cp[i].dstOffset, gfast_cp[i].srcOffset, gfast_cp[i].size};
    vk_full_barrier(cb);
    heap_copy(cb, gfast_buf, back, gfast_n, true);
    vk_full_barrier(cb);
    gfast_n = 0;
}

// ---- LARECOMP_NAN_SCRUB=find: which fragment shaders wrote NaN / infinity (translate.c: each writes its hash into its
// slot of this host-visible table); vk_nan_report, every stats interval, logs the hashes not logged before and clears it.
static VkBuffer nan_buf;
static VmaAllocation nan_mem;
static volatile uint32_t *nan_ptr;
VkDescriptorBufferInfo vk_nan_info(void) {
    uint64_t size = (2 + 2 * NANREP_SLOTS) * 4;
    if (!nan_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                      .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &nan_buf, &nan_mem, &info));
        nan_ptr = info.pMappedData;
        memset((void *)nan_ptr, 0, size);
    }
    return (VkDescriptorBufferInfo){nan_buf, 0, size};
}
void vk_nan_report(void) {
    if (!nan_ptr) return;
    static uint64_t seen[256];
    static int nseen;
    for (int i = 0; i < NANREP_SLOTS; i++) {
        uint64_t h = nan_ptr[2 + 2 * i] | (uint64_t)nan_ptr[3 + 2 * i] << 32;
        if (!h) continue;
        nan_ptr[2 + 2 * i] = nan_ptr[3 + 2 * i] = 0;
        bool old = false;
        for (int k = 0; k < nseen; k++) old |= seen[k] == h;
        if (old) continue;
        if (nseen < 256) seen[nseen++] = h;
        LOG("[nan] fs %016llx wrote NaN / infinity (scrubbed)\n", (unsigned long long)h);
    }
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    const char *note = plat_write_tracking_note();
    if (note) LOG("[vk] page write tracking: %s\n", note);
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 1);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

// Write tracking can make submission itself slow: under Wine each query write-protects the pages again, and on Linux
// that invalidates the GPU's import of the guest heap (gmem_import, a ~3 GB userptr buffer), which the kernel driver
// re-validates at the next vkQueueSubmit2. A Steam Deck spent ~28 ms in each submission (~85% of its frame time) while
// the startup measurement (platform/windows.c) found the page cost fine; another Deck ran faster with tracking. So
// submission time is watched instead: averaged over 120 submissions, above 4 ms (Windows: well under 0.1 ms) tracking
// stops for the rest of the run - no more queries; the vertex cache empties (draws read the heap in place) and texture
// checks answer "unknown" (as without tracking). LARECOMP_WRITE_WATCH=1 keeps it.
static bool pt_stopped;
static void pt_check_submit(uint64_t ns) {
    static uint64_t sum;
    static int n, keep = -1;
    if (pt_state != 1 || pt_stopped) return;
    sum += ns;
    if (++n < 120) return;
    uint64_t avg = sum / (uint64_t)n;
    sum = 0, n = 0;
    if (avg <= 4000000ull) return;
    if (keep < 0) keep = getenv("LARECOMP_WRITE_WATCH") != NULL;
    if (keep) return;
    pt_stopped = true;
    vc_on = 0;
    vk_wait_seq(submit_seq);  // (one stall: nothing in flight reads the cache copies freed here)
    vc_free_dead(true);
    for (int i = 0; i < VC_TAB; i++)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_bytes = 0, vc_npend = 0;
    LOG("[vk] page write tracking off: submissions took %.1f ms on average with it (LARECOMP_WRITE_WATCH=1 keeps it)\n",
        avg / 1e6);
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init() || pt_stopped) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++) vc_page_gpu[p] = 1;
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || !heap_on() || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (hi > gmem_size) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc) {
            heap_copy(cb, e->buf, cp, nc, false);
            for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; LARECOMP_VK_COPY_VERTICES=1
// forces copies.
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
    if (copy || addr < HEAP_BASE) return false;
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (g_vk.gmem_lazy) {  // (chunks: a range inside one, from it; one crossing chunks is copied, as outside the heap)
        if (!size || addr + size > HEAP_BASE + gmem_size) return false;
        int c = (int)((addr - HEAP_BASE) >> GC_SHIFT);
        if (c != (int)((addr + size - 1 - HEAP_BASE) >> GC_SHIFT) || !gc_import(c) ||
            addr + size - HEAP_BASE - ((uint64_t)c << GC_SHIFT) > gc[c].size) return false;
        if (vcache_lookup(addr, size, buf, off)) return true;
        *buf = gc[c].buf;
        *off = addr - HEAP_BASE - ((uint64_t)c << GC_SHIFT);
        return true;
    }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (vcache_lookup(addr, size, buf, off)) return true;
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    return true;
}

static int g_cs_n;  // (compute program table below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
void vk_exec_reset(void) {
    snapshots_reset();
    memset(prog_tab, 0, sizeof prog_tab);
    memset(pipe_tab, 0, sizeof pipe_tab);
    for (int i = 0; i < nwarm_pipes; i++) warm_insert(warm_pipes[i]);  // (by content: still valid)
    g_cs_n = 0;
    gcopy_gen++;
    if (gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    gmem_size = gmem_tried = 0;
    for (int i = 0; i < GC_N; i++) {  // (chunks: imports of the old pages)
        if (gc[i].buf) vkDestroyBuffer(g_vk.dev, gc[i].buf, NULL);
        if (gc[i].mem) vkFreeMemory(g_vk.dev, gc[i].mem, NULL);
    }
    memset(gc, 0, sizeof gc);
    gc_count = 0;
    if (gc_tab) {
        memset((void *)gc_tab, 0, (size_t)GC_N * 16);
        memset((void *)(gc_tab + (GC_N + 1) * 4), 0, (size_t)GC_N * 4);
        vmaFlushAllocation(g_vk.vma, gc_tab_mem, 0, VK_WHOLE_SIZE);
    }
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    dbg_depth = NULL;
    dbg_ncolor = 0;
    for (int i = 0; i < SUBS; i++) { subs[i].cbt_batch = false; subs[i].cbt_bloom = 0; }
    q_sync_reset();
    st_defaults();
}

// Images (SUST in compute shaders): their 64-bit handles follow the 32 textures' in the bound handles (0x120 on),
// each the index of a texture pool entry registered as an image (nvnTexturePoolRegisterImage).
static NvnTexEntry *image_entry(int stage, const ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x120) / 8;
    uint64_t h = (slot >= 0 && slot < 8) ? st.img[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
    return e->tex ? e : NULL;
}

// A storage view of the image (one level), or VK_NULL_HANDLE when it can't be stored to: its writes are kept as the
// GPU's (never re-uploaded from guest memory over them).
static VkImageView image_view(int stage, const ShaderTexture *st_) {
    NvnTexEntry *e = image_entry(stage, st_);
    NvnTexture *tex = e ? e->tex : NULL;  // (once: another guest thread may empty the slot meanwhile, objects.c)
    if (!tex) return VK_NULL_HANDLE;
    vk_tex(tex, false);  // (its data uploaded first if the CPU wrote it)
    vk_tex_unscale(tex);  // (stores land at the game's texel coordinates)
    TexBackend *b = vk_tex(tex, false);
    if (!b->storage_fmt || rt_kind(tex->format)) {  // (integer formats: the translator stores floats)
        static int nlog;
        if (nlog++ < 10) LOG("[vk] image %p (nvn fmt %#x flags %#x) isn't a storage image: compute store skipped\n", (void *)tex,
                             tex->format, tex->flags);
        return VK_NULL_HANDLE;
    }
    b->gpu_owned = true;
    uint32_t lv = e->has_view && (e->view.setmask & 1) ? e->view.base_level : 0;
    if (lv >= b->levels) lv = 0;
    VkImageViewType vt = st_->type == TEXTYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : st_->type == TEXTYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                       : st_->type == TEXTYPE_2D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    bool want3d = vt == VK_IMAGE_VIEW_TYPE_3D, have3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;
    if (want3d != have3d) return VK_NULL_HANDLE;
    static const VkComponentMapping id = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                          VK_COMPONENT_SWIZZLE_IDENTITY};
    uint32_t nly = vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? b->layers : 1;
    return vk_image_view(b, vt, b->storage_fmt, lv, 1, 0, have3d ? 1 : nly, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

static uint8_t tex_rep[2][64];  // per stage (vertex, fragment), texture slot: its sampler repeats and filters (ecl)
static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2], float mip_bias) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    bool mipmapped_tex = false;
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
        NvnTexture *tex = e->tex;  // (once: another guest thread may empty the slot meanwhile, objects.c)
        if (tex) {
            mipmapped_tex = tex->levels > 1;
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo[1024];
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0, frame = vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)tex >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && memo[ms].tex == tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
            } else {
                view = vk_view(naliases ? alias_read(tex) : tex, &e->view, e->has_view, false, st_->type);
                memo[ms].tex = tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(ups_ui_active() && naliases ? alias_read(tex) : tex, &sc[0], &sc[1]);
            wh[0] = tex->width; wh[1] = tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = feedback_view[k];
                    if (ups_ui_active()) { sc[0] = feedback_scale[k][0]; sc[1] = feedback_scale[k][1]; }
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                }
        } else if (e->dead_format) {
            nvn_dead_slot_sampled(e, tic);
        }
    }
    bool rep = false;  // (a repeating, linearly filtered sampler: the edge clamp, binding 18 .w)
    if (h && st.spool && tsc < (uint32_t)st.spool->count) {
        NvnSamplerDesc *d = &((NvnSamplerDesc *)st.spool->entries)[tsc];
        smp = vk_sampler_for(d, mipmapped_tex ? mip_bias : 0.0f, mipmapped_tex && stage == 1);
        for (int k = 0; k < 2; k++) rep |= d->wrap[k] == 1 || d->wrap[k] == 6 || d->wrap[k] > 7;  // (the repeat modes)
        rep = rep && d->mag_filter == 1;
    }
    if (i < 64) tex_rep[stage == 1][i] = rep;
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii) {
    VkDescriptorSet ds = vk_alloc_set(layout);
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh, 0.0f);
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
            w[n].pImageInfo = &ii[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            VkImageView v = ti < si->ntex ? image_view(stage, &si->tex[ti]) : VK_NULL_HANDLE;  // (checked before: images_ready)
            ii[n] = (VkDescriptorImageInfo){VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
            w[n].pImageInfo = &ii[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding < 17) {
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            extern VkDescriptorBufferInfo vk_nan_info(void);
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : b->binding == NANREP_BUFFER_INDEX ? vk_nan_info() : gmem_info();
            if (b->binding == GMEM_BUFFER_INDEX && g_vk.gmem_lazy && stage >= 0 && stage < 6)  // (chunks: the stage's storage buffers)
                for (int k = 0; k < 16; k++) gc_touch(st.sbuf[stage][k].addr, st.sbuf[stage][k].size);
            w[n].pBufferInfo = &bi[n];
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        n++;
    }
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX)) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            float rs[66][4] = {{1, 1, 0, 0}};  // ([65]: mirror mode, renderer.m)
            if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
            rs[65][0] = g_mirror_w;
            for (int t = 0; t < si->ntex && t < 64; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
            // .z = 1: a scaled texture with the render target's guest size and scale. Its texel fetches follow the
            // fragment inside the scaled block (translate.c rscf), so full-screen passes keep the internal resolution.
            // LARECOMP_RSCF=0 off; (debug) LARECOMP_RSCF_MASK=<hex>: only those texture slots. By ImJacksLackOfBeetus.
            static int rscf_on = -1;
            static uint64_t rscf_mask = ~0ull;
            if (rscf_on < 0) {
                rscf_on = !getenv("LARECOMP_RSCF") || atoi(getenv("LARECOMP_RSCF")) != 0;
                if (getenv("LARECOMP_RSCF_MASK")) rscf_mask = strtoull(getenv("LARECOMP_RSCF_MASK"), NULL, 16);
                LOG("[vk] full-screen passes read the texel under each pixel: %s\n", rscf_on ? "on" : "off (LARECOMP_RSCF=0)");
            }
            if (stage == 1 && rscale_row0 && rscf_on) {
                const NvnTexture *rt0 = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0] : st.rt.depth;
                for (int t = 0; rt0 && t < si->ntex && t < 64; t++)
                    if ((tex_sc[sg][t][0] != 1 || tex_sc[sg][t][1] != 1) && tex_wh[sg][t][0] == rt0->width &&
                        tex_wh[sg][t][1] == rt0->height && fabsf(tex_sc[sg][t][0] - rs[0][0]) < 1e-4f &&
                        fabsf(tex_sc[sg][t][1] - rs[0][1]) < 1e-4f && ((rscf_mask >> t) & 1))
                        rs[1 + t][2] = 1;
            }
            // .w = 1: the edge clamp (translate.c ecl) for 2D textures with a repeating, filtered sampler while the
            // target renders above 1x: UI art mapped 1:1 sampled its far edge into a one-pixel line (dialogue boxes at
            // 2x). LARECOMP_EDGE_CLAMP=0 off. By ImJacksLackOfBeetus.
            static int eclamp = -1;
            if (eclamp < 0) {
                eclamp = !getenv("LARECOMP_EDGE_CLAMP") || atoi(getenv("LARECOMP_EDGE_CLAMP")) != 0;
                LOG("[vk] UI texture edges above 1x: %s\n", eclamp ? "clamped" : "as the game samples them (LARECOMP_EDGE_CLAMP=0)");
            }
            if (stage == 1 && rscale_row0 && eclamp && (rs[0][0] != 1 || rs[0][1] != 1))
                for (int t = 0; t < si->ntex && t < 64; t++)
                    if (tex_rep[1][t] && (si->tex[t].type == TEXTYPE_2D || si->tex[t].type == TEXTYPE_2D_ARRAY)) rs[1 + t][3] = 1;
            for (int t = 0; t < si->ntex && t < 32; t++) {  // buffer textures (bfetch): heap byte offset, count | format << 24
                if (si->tex[t].type != TEXTYPE_1D) continue;
                NvnTexture *bt = shader_texture_object(stage, &si->tex[t]);
                if (!bt || bt->target != 10) continue;
                const FormatInfo *fi = nvn_format_info(bt->format);
                uint64_t bytes = (uint64_t)bt->width * (fi && fi->bpb ? fi->bpb : 4);
                uint32_t off = 0xFFFFFFFFu, cnt = (bt->width < 0xFFFFFFu ? bt->width : 0xFFFFFFu) | (bt->format & 0xFFu) << 24;
                gmem_info();  // (imports the heap on first use)
                if (bt->addr >= HEAP_BASE && bt->addr + bytes <= HEAP_BASE + gmem_size && heap_on()) {
                    off = (uint32_t)(bt->addr - HEAP_BASE);
                    gc_touch(bt->addr, bytes);
                }
                {   // LARECOMP_WATCH_BUFTEX=1 (debug): watch the first compute-bound buffer texture's page - who touches it
                    static bool armed;
                    static int watch_env = -1;
                    static const char *watch_addr;
                    if (watch_env < 0) {
                        watch_addr = getenv("LARECOMP_WATCH_ADDR");
                        watch_env = (getenv("LARECOMP_WATCH_BUFTEX") || watch_addr) ? 1 : 0;
                    }
                    // LARECOMP_WATCH_ADDR=<hex addr>,<hex size> instead: that range (armed at the same moment)
                    if (!armed && stage == 5 && watch_env &&
                        renderer_present_count() >= 60) {
                        extern uint64_t g_watch_lo, g_watch_hi;
                        extern void watch_arm(void);
                        armed = true;
                        g_watch_lo = bt->addr;
                        g_watch_hi = bt->addr + bytes;
                        if (watch_addr) {
                            char *e;
                            g_watch_lo = strtoull(watch_addr, &e, 16);
                            g_watch_hi = g_watch_lo + (*e == ',' ? strtoull(e + 1, NULL, 16) : 0x10);
                        }
                        LOG("[buftex] watching %llx..%llx\n", (unsigned long long)g_watch_lo, (unsigned long long)g_watch_hi);
                        watch_arm();
                    }
                }
                static int log_buftex = -1;
                if (log_buftex < 0) log_buftex = getenv("LARECOMP_LOG_BUFTEX") != NULL;
                if (log_buftex) {  // (debug) each buffer texture when bound, and 3 frames later
                    static struct { uint64_t addr, bytes, frame; int stage, slot; bool rescanned; } bl[64];
                    static int nbl;
                    uint64_t now = renderer_present_count();
                    for (int k = 0; k < nbl; k++) {
                        if (bl[k].rescanned || now < bl[k].frame + 3) continue;
                        bl[k].rescanned = true;
                        const uint32_t *wd = (const uint32_t *)(uintptr_t)bl[k].addr;
                        uint64_t nw = bl[k].bytes / 4, nz = 0, first = ~0ull;
                        for (uint64_t q = 0; q < nw; q++) if (wd[q]) { nz++; if (first == ~0ull) first = q; }
                        LOG("[buftex] f%llu: f%llu's stage %d slot %d buffer %llx now %llu of %llu words non-zero",
                            (unsigned long long)now, (unsigned long long)bl[k].frame, bl[k].stage, bl[k].slot,
                            (unsigned long long)bl[k].addr, (unsigned long long)nz, (unsigned long long)nw);
                        if (first != ~0ull) {
                            LOG(", from word %llu:", (unsigned long long)first);
                            for (uint64_t q = first; q < first + 8 && q < nw; q++) LOG(" %08x", wd[q]);
                        }
                        LOG("\n");
                    }
                    static uint64_t dbg_frame = ~0ull;  // (F9: this frame's bindings; else the first after frame 60)
                    if (g_debug_frame && dbg_frame != now) dbg_frame = now, nbl = 0;
                    if (nbl < 64 && (g_debug_frame || (dbg_frame == ~0ull && now >= 60))) {
                        const uint32_t *wd = (const uint32_t *)(uintptr_t)bt->addr;
                        uint64_t nw = bytes / 4, nz = 0;
                        for (uint64_t q = 0; q < nw; q++) if (wd[q]) nz++;
                        LOG("[buftex] f%llu stage %d slot %d buffer %llx %u texels fmt %#x off %#x: %llu of %llu words non-zero when bound\n",
                            (unsigned long long)now, stage, t, (unsigned long long)bt->addr, bt->width, bt->format, off,
                            (unsigned long long)nz, (unsigned long long)nw);
                        bl[nbl].addr = bt->addr; bl[nbl].bytes = bytes; bl[nbl].frame = now;
                        bl[nbl].stage = stage; bl[nbl].slot = t; bl[nbl].rescanned = false;
                        nbl++;
                    }
                }
                memcpy(&rs[1 + t][2], &off, 4);
                memcpy(&rs[1 + t][3], &cnt, 4);
            }
            bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
        } else {
            float zero[8] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32);
        }
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    return ds;
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; } CsProg;

static void warm_cs_record(const CsProg *cp);
static void build_compute(void *arg) {
    CsProg *cp = arg;
    size_t n = 0;
    uint64_t t0 = SDL_GetTicksNS();
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    uint64_t t_spirv = SDL_GetTicksNS();
    if (!spv) { set_state(&cp->p.state, 2); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sg32 = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = 32};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .pNext = g_vk.cs_subgroup32 ? &sg32 : NULL,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    if (g_vk_shader_stats) ci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;  // (LARECOMP_VK_SHADER_STATS)
    const uint64_t event = fe3h_debug_event_begin(DEBUG_EVENT_COMPUTE_PIPELINE, 0);
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk_shader_stats ? VK_NULL_HANDLE : g_vk.pcache, 1, &ci, NULL, &cp->pipe);
    fe3h_debug_event_end(event);
    if (r == VK_SUCCESS && g_vk_shader_stats) {
        char label[64];
        snprintf(label, sizeof label, "cs %llx (%d instructions)", (unsigned long long)cp->p.code[0], cp->si->num_insts);
        vk_pipeline_stats(cp->pipe, label);
    }
    bt_pipe(SDL_GetTicksNS() - t_spirv, true);  // (with its module and layout)
    slow_build_log("compute shader", cp->p.code[0], cp->si->num_insts, t0, t_spirv);
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS) warm_cs_record(cp);
    set_state(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    if (r != VK_SUCCESS) LOG("[compute] pipeline failed: %d\n", r);
}

// Compute shaders in the prewarm too (cache/warm_cs.bin): each one built is recorded by its translation's hash and
// workgroup size, and built again at launch like the graphics pipelines above. Without it a battle effect's compute
// shaders (1-3 s each in AMD's driver the first time) were built only when the effect first played, and it was drawn
// without them that once (a combat art cut-in as outlines). Large ones on the large-shader threads, as in play.
#define WARM_CS_MAGIC 0x43524157u  // "WARC"
#define WARM_CS_VERSION 1
#define WARM_CS 2048               // (table size; at most half used)
typedef struct { uint64_t xh; uint32_t local[3], ninsts; } WarmCsRec;
// (saved: in the file; early: found in the game's program, warm_cs_program, 2 once the game used it)
typedef struct { WarmCsRec r; CsProg *cp; _Atomic int taken; bool saved; uint8_t early; } WarmCs;
static WarmCs warm_cs[WARM_CS];
static int nwarm_cs;
static FILE *warm_cs_file;

static WarmCs *warm_cs_slot(uint64_t xh, const uint32_t local[3], bool add) {
    uint32_t i = (uint32_t)pair_hash(xh, local[0] | (uint64_t)local[1] << 16 | (uint64_t)local[2] << 32) & (WARM_CS - 1);
    while (warm_cs[i].r.xh && (warm_cs[i].r.xh != xh || memcmp(warm_cs[i].r.local, local, 12)))
        i = (i + 1) & (WARM_CS - 1);
    if (warm_cs[i].r.xh) return &warm_cs[i];
    if (!add || nwarm_cs >= WARM_CS / 2) return NULL;
    nwarm_cs++;
    warm_cs[i].r.xh = xh;
    memcpy(warm_cs[i].r.local, local, 12);
    return &warm_cs[i];
}

static void warm_cs_record(const CsProg *cp) {
    if (warm_off() || !cp->p.xh[0]) return;
    pthread_mutex_lock(&warm_lock);
    WarmCs *w = warm_cs_slot(cp->p.xh[0], cp->local, false);
    if (!w) w = warm_cs_slot(cp->p.xh[0], cp->local, true);
    if (w && !w->saved) {  // (new: not in the file yet)
        w->saved = true;
        w->r.ninsts = cp->si->num_insts;
        if (!warm_cs_file) {
            mkdir("cache", 0755);
            warm_cs_file = fopen("cache/warm_cs.bin", "ab");
            if (warm_cs_file && (fseek(warm_cs_file, 0, SEEK_END), ftell(warm_cs_file)) == 0) {
                uint32_t hdr[4] = {WARM_CS_MAGIC, WARM_CS_VERSION, (uint32_t)sizeof(WarmCsRec), 0};
                fwrite(hdr, sizeof hdr, 1, warm_cs_file);
            }
        }
        if (warm_cs_file) { fwrite(&w->r, sizeof w->r, 1, warm_cs_file); fflush(warm_cs_file); }
    }
    pthread_mutex_unlock(&warm_lock);
}

static _Atomic int cs_early_left = 1;  // (builds left, and one while the list is still being read)
static uint64_t cs_early_t0;
static void cs_early_done(const WarmCs *w) {
    if ((!w || w->early) && atomic_fetch_sub(&cs_early_left, 1) == 1)
        LOG("[compute] the program's compute shaders: all built, %.1f s after the start\n", (SDL_GetTicksNS() - cs_early_t0) / 1e9);
}

static void warm_cs_build(void *arg) {
    WarmCs *w = arg;
    if (atomic_exchange(&w->taken, 1)) return;  // (already built: the game needed it first, warm_cs_find)
    CsProg *cp = w->cp;
    cp->si = xlat_load(w->r.xh);
    if (!cp->si || !cp->si->msl) {
        if (!cp->si) cp->si = calloc(1, sizeof *cp->si);
        set_state(&cp->p.state, 2);
        cs_early_done(w);
        return;
    }
    cp->p.vi = cp->si;
    in_prewarm = true;  // (build timing: counted apart)
    build_compute(cp);
    in_prewarm = false;
    cs_early_done(w);
}

static void warm_cs_queue(WarmCs *w, bool low) {
    if (w->r.ninsts > 2000) run_heavy_job(warm_cs_build, w);
    else run_job_at(warm_cs_build, w, low);
}

// Whether very large compute shaders (over 4000 instructions) are built: LARECOMP_VK_BIG_CS (compute_program says why
// not by default)
static bool big_cs_on(void) {
    static int big = -1;
    if (big < 0) {
        const char *e = getenv("LARECOMP_VK_BIG_CS");
        big = e && *e ? atoi(e) != 0 : 0;
        if (!big) LOG("[compute] very large compute shaders (over 4000 instructions) are skipped%s\n",
                      e && *e ? " (LARECOMP_VK_BIG_CS=0)" : " (LARECOMP_VK_BIG_CS=1 builds them)");
    }
    return big;
}

static bool cs_prebuild_on(void);
static void warm_cs_start(void) {
    FILE *f = fopen("cache/warm_cs.bin", "rb");
    if (!f) return;
    uint32_t hdr[4] = {0};
    if (fread(hdr, sizeof hdr, 1, f) != 1 || hdr[0] != WARM_CS_MAGIC || hdr[1] != WARM_CS_VERSION || hdr[2] != sizeof(WarmCsRec)) {
        fclose(f);
        remove("cache/warm_cs.bin");
        return;
    }
    WarmCsRec r;
    int ndead = 0, nslow = 0;
    pthread_mutex_lock(&warm_lock);
    while (fread(&r, sizeof r, 1, f) == 1) {
        char path[64];
        struct stat sb;
        snprintf(path, sizeof path, "cache/xlat/%016llx.bin", (unsigned long long)r.xh);
        if (stat(path, &sb)) { ndead++; continue; }  // (an older translator's: built again when met)
        if (warm_cs_slot(r.xh, r.local, false)) continue;
        WarmCs *w = warm_cs_slot(r.xh, r.local, true);
        if (!w) break;
        w->r = r;
        w->saved = true;
        if (r.ninsts > 2000 && r.ninsts <= 4000 && cs_prebuild_on()) {
            // A large one that stayed a switch loop (60-100 s in AMD's driver): recorded before those were structured by
            // default, and not used since, or built by the game when it uses it, as warm_cs_program leaves them out
            ShaderInfo *si = xlat_load(r.xh);
            bool slow = si && strstr(si->scf_note, "switch loop");
            if (si) maxwell_free(si);
            if (slow) { nslow++; continue; }  // (no program in the slot: warm_cs_find passes it over)
        }
        w->cp = calloc(1, sizeof *w->cp);
        w->cp->p.warm = true;
        w->cp->p.xh[0] = r.xh;
        w->cp->p.code[0] = r.xh;  // (for the slow build log)
        memcpy(w->cp->local, r.local, 12);
    }
    fclose(f);
    if (ndead) {  // (the file without them: the live table, rewritten)
        FILE *o = fopen("cache/warm_cs.bin.tmp", "wb");
        bool ok = o && fwrite(hdr, sizeof hdr, 1, o) == 1;
        for (int i = 0; ok && i < WARM_CS; i++)
            if (warm_cs[i].cp) ok = fwrite(&warm_cs[i].r, sizeof warm_cs[i].r, 1, o) == 1;
        if (o && fclose(o)) ok = false;
        if (ok) { remove("cache/warm_cs.bin"); ok = !rename("cache/warm_cs.bin.tmp", "cache/warm_cs.bin"); }
        if (!ok) remove("cache/warm_cs.bin.tmp");
    }
    pthread_mutex_unlock(&warm_lock);
    if (!nwarm_cs) return;
    // Very large ones only with LARECOMP_VK_BIG_CS=1: a session that had it on records them, and they used to be built
    // and used in every later session too, the switch off or not (warm_cs_find hands them out before compute_program's
    // check). They stay in the file for a later session with it on.
    int nbig = 0;
    for (int i = 0; i < WARM_CS; i++) nbig += warm_cs[i].cp && warm_cs[i].r.ninsts > 4000;
    bool big = nbig && big_cs_on();
    LOG("[shader] prewarm: building %d compute shaders from earlier sessions%s\n", nwarm_cs - nslow - (big ? 0 : nbig),
        nbig && !big ? " (very large ones skipped)" : "");
    for (int i = 0; i < WARM_CS; i++)
        if (warm_cs[i].cp && (big || warm_cs[i].r.ninsts <= 4000)) warm_cs_queue(&warm_cs[i], true);
}

// LARECOMP_CS_PREBUILD=1 / 0 (on by default on the drivers it's tested on, g_vk.cs_tested: RX 9070 and RTX 3050 Ti
// laptop, Windows): the compute shaders in the game's own program, built in the background from the first
// draw on, so that a first battle doesn't wait for them. The battle's effects are all there, not in the data files
// (found by coverage.c, 0181): in the read-only data, each control section followed by its code 0x850 bytes on (8 more
// than in the data files). A compute pipeline needs no other state than its shader and workgroup size, so nothing is
// guessed. Each goes into the prewarm's table under its translation's hash, as if an earlier session had recorded it: the
// game finds it there, built or not, and one it needs early goes ahead. One is built at a time, those over 2,000
// instructions on a large-shader thread beside them, one at a time too (the largest took over a minute and 1 GB in AMD's
// driver); over 4,000 only with LARECOMP_VK_BIG_CS=1, as elsewhere. Large ones that didn't become structured code are left
// out: 60-100 s each in AMD's driver, and in the way of the others (0183 run: two the battle never used held up two it did).
// If the game uses one, it is built then, as without this switch.
#define CS_EARLY_CODE 0x850
#define CS_EARLY_MAX 0x40000  // (code bytes; the largest seen: 0x1e200 and the 17,905-instruction one, about 0x2ea00)
typedef struct { uint8_t *code; size_t max, n; uint32_t local[3]; uint64_t h; } CsEarly;
static CsEarly *cs_early;
static int ncs_early;
static WarmCs *cs_early_big[WARM_CS], *cs_early_small[WARM_CS];
static int ncs_early_big, ncs_early_small;
static _Atomic int cs_early_next, cs_early_snext;

static bool cs_prebuild_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_CS_PREBUILD"); on = (e && *e ? atoi(e) != 0 : g_vk.cs_tested) && !maxwell_dbg_code; }
    return on;
}

static void cs_early_big_job(void *arg) {
    int i = atomic_fetch_add(&cs_early_next, 1);
    if (i >= ncs_early_big) return;
    warm_cs_build(cs_early_big[i]);
    if (i + 1 < ncs_early_big) run_heavy_job(cs_early_big_job, arg);
}
// (one at a time too: queued together they took every worker for the first 20 s, and the start screen's own shaders waited;
// 0182 run, RX 9070)
static void cs_early_small_job(void *arg) {
    int i = atomic_fetch_add(&cs_early_snext, 1);
    if (i >= ncs_early_small) return;
    warm_cs_build(cs_early_small[i]);
    if (i + 1 < ncs_early_small) run_job_at(cs_early_small_job, arg, true);
}

// One variant: translated (or loaded, if cached) and entered in the table. Returns its 1D texture slots (the ones that may
// be bound to buffer textures, a variant of its own), -1 if it isn't translated or is too large, -2 if left out
static int64_t cs_early_add(const CsEarly *e, uint32_t bufmask, WarmCs **out) {
    *out = NULL;
    maxwell_gmem_base = HEAP_BASE;  // (as compute_program: part of the hash)
    maxwell_gmem_size = HEAP_MAX;
    ShaderKey k = {0};
    k.glsl = 1;
    key_set_buf_mask(&k, bufmask);
    uint64_t xh = getenv("LARECOMP_VK_NO_XLAT_CACHE") ? 0 : xlat_key(e->code, e->max, STAGE_COMPUTE, &k);
    if (!xh) return -1;
    ShaderInfo *si = xlat_load(xh);
    if (!si) {
        pthread_mutex_lock(&translate_lock);
        si = maxwell_translate(e->code, e->max, STAGE_COMPUTE, &k);
        pthread_mutex_unlock(&translate_lock);
        if (si->num_insts > 2000 && si->scf_note[0])
            LOG("[scf] cs %016llx (%u instructions, prebuilt as %016llx): %s\n", (unsigned long long)si->scf_hash, si->num_insts,
                (unsigned long long)xh, si->scf_note);
        if (si->msl) xlat_store(xh, si);
        else LOG("[compute] the program's compute shaders: one not translated: %s\n", si->error);
    }
    int64_t m = -1;
    if (si->msl && si->num_insts > 2000 && strstr(si->scf_note, "switch loop")) m = -2;  // (left to the game, see above)
    else if (si->msl && (si->num_insts <= 4000 || big_cs_on())) {
        m = 0;
        for (int i = 0; i < si->ntex && i < 32; i++)
            if (si->tex[i].type == TEXTYPE_1D && !si->tex[i].is_image) m |= 1u << i;
        pthread_mutex_lock(&warm_lock);
        if (!warm_cs_slot(xh, e->local, false)) {  // (else: recorded by an earlier session, or built by the game already)
            WarmCs *w = warm_cs_slot(xh, e->local, true);
            if (w) {
                w->r.ninsts = si->num_insts;
                w->early = 1;
                CsProg *cp = calloc(1, sizeof *cp);
                cp->p.warm = true;
                cp->p.xh[0] = xh;
                cp->p.code[0] = xh;  // (for the slow build log)
                memcpy(cp->local, e->local, 12);
                w->cp = cp;
                atomic_fetch_add(&cs_early_left, 1);
                *out = w;
            }
        }
        pthread_mutex_unlock(&warm_lock);
    }
    maxwell_free(si);
    return m;
}

static int cs_early_cmp(const void *a, const void *b) {
    size_t x = ((const CsEarly *)a)->n, y = ((const CsEarly *)b)->n;
    return x < y ? -1 : x > y;
}

static void cs_early_job(void *arg) {  // (a worker, low priority: after what earlier sessions recorded)
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();
    qsort(cs_early, (size_t)ncs_early, sizeof *cs_early, cs_early_cmp);  // (small ones first)
    WarmCs **add = calloc((size_t)ncs_early * 2 + 1, sizeof *add);
    int n = 0, nbad = 0, nbuf = 0, nleft = 0;
    for (int i = 0; i < ncs_early; i++) {
        WarmCs *w;
        int64_t m = cs_early_add(&cs_early[i], 0, &w);
        if (m == -2) nleft++;
        else if (m < 0) nbad++;
        if (w) add[n++] = w;
        if (m > 0) {
            cs_early_add(&cs_early[i], (uint32_t)m, &w);
            if (w) { add[n++] = w; nbuf++; }
        }
        free(cs_early[i].code);
    }
    for (int i = 0; i < n; i++) {
        if (add[i]->r.ninsts > 2000) cs_early_big[ncs_early_big++] = add[i];
        else cs_early_small[ncs_early_small++] = add[i];
    }
    LOG("[compute] the program's compute shaders: %d to build (%d of them buffer-texture variants, %d over 2,000 "
        "instructions); %d large ones left out (not structured), %d not translated or too large; read in %.1f s\n", n, nbuf, ncs_early_big, nleft, nbad, (SDL_GetTicksNS() - t0) / 1e9);
    if (ncs_early_small) run_job_at(cs_early_small_job, NULL, true);
    if (ncs_early_big) run_heavy_job(cs_early_big_job, NULL);
    cs_early_done(NULL);
    free(add);
    free(cs_early);
    cs_early = NULL;
}

static void warm_cs_program(void) {
    if (!cs_prebuild_on()) return;
    cs_early_t0 = SDL_GetTicksNS();
    int cap = 0, nbig = 0;
    for (int i = 0; i < g_nmodules; i++) {  // (copied here, not on the worker: a reboot wipes the modules)
        const uint8_t *b = (const uint8_t *)(uintptr_t)(g_modules[i].base + g_modules[i].ro_off);
        size_t have = g_modules[i].ro_size;
        for (size_t p = 0; p + CS_EARLY_CODE + 0x40 <= have; p++) {
            const uint8_t *q = memchr(b + p, 0x34, have - CS_EARLY_CODE - 0x40 - p + 1);  // (u32 0x98761234, little-endian)
            if (!q) break;
            p = (size_t)(q - b);
            uint32_t v[2], magic, first;
            memcpy(&magic, q, 4);
            if (magic != 0x98761234u) continue;
            memcpy(v, q + 0x6FC, 8);  // (the constants' size, and where they start after the code)
            memcpy(&first, q + CS_EARLY_CODE, 4);
            if (first == 0x12345678u || !v[1] || v[1] % 4 || v[1] > CS_EARLY_MAX || v[0] >= (1u << 20)) continue;  // (graphics: has a header)
            size_t avail = have - p - CS_EARLY_CODE, all = (size_t)v[1] + v[0] + 0x400;  // (jump tables are in the constants)
            if (v[1] > avail) continue;
            CsEarly e = {.max = v[1]};
            e.code = calloc(1, all);
            memcpy(e.code, q + CS_EARLY_CODE, all < avail ? all : avail);
            uint64_t bh = 0;
            e.n = maxwell_input_size(e.code, e.max, STAGE_COMPUTE);
            if (!e.n) e.n = maxwell_brx_input(e.code, e.max, STAGE_COMPUTE, &bh);
            for (int k = 0; k < 3; k++) { memcpy(&e.local[k], q + 0x748 + 4 * k, 4); if (!e.local[k]) e.local[k] = 1; }
            bool big = e.n / 8 * 3 / 4 > 4000;
            if (big) nbig++;
            if (!e.n || (big && !big_cs_on()) || e.local[0] > 4096 || e.local[1] > 4096 || e.local[2] > 4096) { free(e.code); continue; }
            e.h = 0xcbf29ce484222325ull ^ e.max ^ ((uint64_t)e.local[0] << 8 | (uint64_t)e.local[1] << 24 | (uint64_t)e.local[2] << 40);
            for (size_t k = 0; k < all; k++) { e.h ^= e.code[k]; e.h *= 0x100000001B3ull; }
            bool dup = false;
            for (int k = 0; k < ncs_early && !dup; k++) dup = cs_early[k].h == e.h;
            if (dup) { free(e.code); continue; }
            if (ncs_early == cap) cs_early = realloc(cs_early, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *cs_early);
            cs_early[ncs_early++] = e;
            p += CS_EARLY_CODE - 1;
        }
    }
    LOG("[compute] prebuild (LARECOMP_CS_PREBUILD=0: off): %d compute shaders in the program (%d very large ones%s; %.0f ms)\n", ncs_early, nbig,
        nbig && !big_cs_on() ? " more, skipped" : "", (SDL_GetTicksNS() - cs_early_t0) / 1e6);
    if (ncs_early) run_job_at(cs_early_job, NULL, true);
}

// Each compute shader when the game first uses it: prebuilt or not, and ready or not. All of them with the switch set to
// 1, else only those the game had to wait for
static void cs_early_used(WarmCs *w, uint64_t xh, uint32_t ninsts) {
    if (!cs_prebuild_on() || (w && w->early == 2)) return;
    static int all = -1;
    if (all < 0) { const char *e = getenv("LARECOMP_CS_PREBUILD"); all = e && atoi(e); }
    if (!all && w && atomic_load(&w->cp->p.state) == 1) return;
    double t = (SDL_GetTicksNS() - cs_early_t0) / 1e9;
    if (!w) LOG("[compute] first use at %.0f s: %016llx, %u instructions, not prebuilt%s\n", t, (unsigned long long)xh, ninsts,
                ninsts > 4000 ? " (very large)" : "");
    else {
        LOG("[compute] first use at %.0f s: %016llx, %u instructions, prebuilt%s, %s\n", t, (unsigned long long)xh, ninsts,
            w->early ? "" : " (recorded by an earlier session)",
            atomic_load(&w->cp->p.state) == 1 ? "ready" : atomic_load(&w->taken) ? "still building" : "still waiting");
        if (w->early) w->early = 2;
    }
}

// The compute program the game binds, if it was prebuilt (by its translation's hash and workgroup size)
static CsProg *warm_cs_find(uint64_t xh, const uint32_t local[3]) {
    if (!nwarm_cs || !xh) return NULL;
    pthread_mutex_lock(&warm_lock);
    WarmCs *w = warm_cs_slot(xh, local, false);
    pthread_mutex_unlock(&warm_lock);
    if (!w || !w->cp) return NULL;
    if (w->r.ninsts > 4000 && !big_cs_on()) return NULL;  // (compute_program skips it)
    cs_early_used(w, xh, w->r.ninsts);
    if (!atomic_load(&w->taken)) warm_cs_queue(w, false);  // (needed now: ahead of the rest of the prewarm)
    return w->cp;
}

static struct CsEnt { uint64_t addr; uint32_t bufmask; CsProg *cp; } g_cs_tab[256];  // compute programs by code address

// bufmask: texture slots bound to buffer textures (a variant reading them from the heap, see buffer_texture_mask)
static CsProg *compute_program(NvnProgram *np, uint32_t bufmask) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    struct CsEnt *tab = g_cs_tab;
    int n = g_cs_n;
    for (int i = 0; i < n; i++) if (tab[i].addr == ss->code_addr && tab[i].bufmask == bufmask) return tab[i].cp;
    vk_coverage_shader(ss->code_addr, ss->const_offset, STAGE_COMPUTE);  // (test: off)
    CsProg *cp = calloc(1, sizeof *cp);
    if (n < 256) { tab[n].addr = ss->code_addr; tab[n].bufmask = bufmask; tab[n].cp = cp; g_cs_n = n + 1; }
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    if (!big_cs_on()) {
        // A very large one is skipped below anyway: don't translate it first (130-160 ms on this thread for the battle's, a
        // hitch at a battle's start; RTX 3050 Ti laptop). Well over the limit only: this counts padding and unreached code
        const uint8_t *code = (const uint8_t *)(uintptr_t)ss->code_addr;
        size_t max = ss->const_offset ? ss->const_offset : 0x10000, sz = maxwell_input_size(code, max, STAGE_COMPUTE);
        uint64_t bh = 0;
        if (!sz) sz = maxwell_brx_input(code, max, STAGE_COMPUTE, &bh);
        size_t about = sz / 8 * 3 / 4;
        if (about > 5000) {
            static int nlog;
            if (nlog++ < 20) LOG("[compute] %llx: about %zu instructions, too large to build: skipped\n",
                                 (unsigned long long)ss->code_addr, about);
            cp->si = calloc(1, sizeof *cp->si);
            cp->p.vi = cp->si;
            cp->p.code[0] = ss->code_addr;
            set_state(&cp->p.state, 2);
            return cp;
        }
    }
    ShaderKey k = {0};
    k.glsl = 1;
    key_set_buf_mask(&k, bufmask);
    cp->si = translate_cached((const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000,
                              STAGE_COMPUTE, &k, &cp->p.xh[0]);
    cp->p.vi = cp->si;
    cp->p.code[0] = ss->code_addr;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        set_state(&cp->p.state, 2);
        return cp;
    }
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    CsProg *w = warm_cs_find(cp->p.xh[0], cp->local);
    if (w) {  // (prebuilt at launch, or building)
        if (n < 256) tab[n].cp = w;
        free(cp->si->msl);
        free(cp->si);
        free(cp);
        return w;
    }
    cs_early_used(NULL, cp->p.xh[0], cp->si->num_insts);
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    // Very large ones (battle shaders of ~9,000 instructions with subroutine calls, as a branch state machine): the
    // driver's compile of them never finished, and held every other build behind it - no new shader was ready for
    // the rest of the session (the combat art cut-ins among them). That was their jump-table form: as structured code
    // (0.1.5) the largest seen, 17,905 instructions, built in under a quarter second on an RX 9070, so they're built
    // now (some battle effects had been missing a layer). LARECOMP_VK_BIG_CS=0 skips them again. Large ones on their
    // own thread, the rest on the workers. Not on Mesa's AMD driver (RADV: Steam Deck, also under Proton) by default:
    // there a 3,971-instruction one took 15.8 s in the driver, and both of a Deck's sessions ended without a word while
    // it was building 9,000 - 18,000-instruction ones. Nor on NVIDIA: on an RTX 3060 laptop (16 GB) the builds ran
    // past 10 s and the game grew to ~8 GB over 20 minutes, until Windows paged and froze on Alt+Tab; skipped, the
    // same 2.5-hour session stayed under 1 GB. AMD's own driver (Windows) too, since 0.2.2: in a battle on an RX 9070
    // and an RX 9060 XT (driver 26.8.1) three of them were still building after 280 s and commit grew 7 -> 21 GB
    // (37 GB on the 9060 XT's 16 GB PC); skipped, the same battle stayed at 7.4 GB. (Prewarm builds at startup took
    // under 0.5 s: probably the driver's cache. Not checked.) So skipped on every GPU by default.
    // LARECOMP_VK_BIG_CS=1 / =0 builds / skips them.
    bool big = big_cs_on();
    if (cp->si->num_insts > 4000 && !big) {
        static int nlog;
        if (nlog++ < 20) LOG("[compute] %llx: %u instructions, too large to build: skipped\n", (unsigned long long)ss->code_addr,
                             cp->si->num_insts);
        set_state(&cp->p.state, 2);
        return cp;
    }
    if (cp->si->num_insts > 2000) {
        LOG("[compute] %llx: %u instructions, building on a thread for large shaders\n", (unsigned long long)ss->code_addr,
            cp->si->num_insts);
        run_heavy_job(build_compute, cp);
    }
    else run_job(build_compute, cp);
    return cp;
}

// (--prepare-shaders) a compute shader found in the game files: translated as compute_program does (default key, and
// the variant with its 1D texture slots as buffer textures) and built as build_compute does, which records it for the
// prewarm too. The very large ones stay skipped, as in play.
typedef struct { uint8_t *code; size_t max; uint32_t local[3]; } PrepCs;

static int64_t prep_cs_build(PrepCs *j, uint32_t bufmask) {  // the 1D texture slots, -1 not built
    maxwell_gmem_base = HEAP_BASE;  // (as compute_program: part of the hash)
    maxwell_gmem_size = HEAP_MAX;
    ShaderKey k = {0};
    k.glsl = 1;
    key_set_buf_mask(&k, bufmask);
    CsProg *cp = calloc(1, sizeof *cp);
    cp->si = translate_cached(j->code, j->max, STAGE_COMPUTE, &k, &cp->p.xh[0]);
    cp->p.vi = cp->si;
    cp->p.code[0] = (uint64_t)(uintptr_t)j->code;
    memcpy(cp->local, j->local, sizeof cp->local);
    int64_t m = -1;
    static _Atomic int nlog;
    if (!cp->si->msl) {
        atomic_fetch_add(&prep_cs_fail, 1);
        if (atomic_fetch_add(&nlog, 1) < 10) LOG("[prepare] compute shader not translated: %s\n", cp->si->error);
    }
    else if (cp->si->num_insts > 4000) atomic_fetch_add(&prep_cs_big, 1);
    else {
        build_compute(cp);
        if (atomic_load(&cp->p.state) == 1) {
            atomic_fetch_add(&prep_cs_ok, 1);
            m = 0;
            for (int i = 0; i < cp->si->ntex && i < 32; i++)
                if (cp->si->tex[i].type == TEXTYPE_1D && !cp->si->tex[i].is_image) m |= 1u << i;
            vkDestroyPipeline(g_vk.dev, cp->pipe, NULL);  // (kept in the pipeline cache and the driver's)
            vkDestroyPipelineLayout(g_vk.dev, cp->p.layout, NULL);
        } else {
            atomic_fetch_add(&prep_cs_fail, 1);
            if (atomic_fetch_add(&nlog, 1) < 10) LOG("[prepare] compute shader translated (%u instructions) but not built\n",
                                                     cp->si->num_insts);
        }
    }
    maxwell_free(cp->si);
    free(cp);
    return m;
}

static void prep_cs_job(void *arg) {
    PrepCs *j = arg;
    if (atomic_load(&prep_cancel)) { free(j->code); free(j); atomic_fetch_add(&prep_skipped, 1); atomic_fetch_sub(&prep_left, 1); return; }
    uint64_t t0 = SDL_GetTicksNS();
    in_prewarm = true;
    int64_t m = prep_cs_build(j, 0);
    if (m > 0) prep_cs_build(j, (uint32_t)m);
    in_prewarm = false;
    free(j->code);
    free(j);
    atomic_fetch_add(&prep_job_ns, SDL_GetTicksNS() - t0);
    atomic_fetch_sub(&prep_left, 1);
}

static void prep_cs(const uint8_t *code, size_t max, const uint32_t local[3]) {
    size_t n = max >= 8 ? maxwell_input_size(code, max, STAGE_COMPUTE) : 0;
    if (!n) return;
    if (n / 8 * 3 / 4 > 4000) { atomic_fetch_add(&prep_cs_big, 1); return; }  // (skipped in play too: not translated)
    uint64_t h = 0xcbf29ce484222325ull ^ STAGE_COMPUTE ^ ((uint64_t)local[0] << 8 | (uint64_t)local[1] << 24 | (uint64_t)local[2] << 40);
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    if (!prep_seen_add(h)) return;
    PrepCs *j = malloc(sizeof *j);
    j->code = malloc(max);
    memcpy(j->code, code, max);
    j->max = max;
    memcpy(j->local, local, sizeof j->local);
    prep_ncs++;
    atomic_fetch_add(&prep_queued, 1);
    atomic_fetch_add(&prep_left, 1);
    run_job_at(prep_cs_job, j, true);
}

// Built, waiting a little for it as for other programs - except a large one (on the thread for large shaders, 10+ s
// on AMD's driver): waiting for it only cost the frame ~50 ms (0105 run, RX 9070) before skipping anyway
static bool cs_ready(CsProg *cp) {
    if (cp->si && cp->si->num_insts > 2000) return atomic_load(&cp->p.state) == 1;
    return wait_built(&cp->p.state, &cp->p.waited_ns);
}

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    ups_ui_access(NULL, "compute dispatch after output UI");
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    // (the compute program as bound: not a combination with whatever graphics programs are bound, which would build
    // the same compute shader again for every graphics combination)
    NvnProgram *csp = st.stage_prog[5] ? st.stage_prog[5] : st.program;
    CsProg *cp = compute_program(csp, 0);
    if (!cp || !cs_ready(cp))
        SKIP(SK_CS_PROG, "compute code %llx state %d\n", (unsigned long long)st.program->stages[5].code_addr, cp ? atomic_load(&cp->p.state) : -1);
    {
        uint32_t m = buffer_texture_mask(5, cp->si);
        if (m) {
            cp = compute_program(csp, m);
            if (!cp || !cs_ready(cp)) SKIP(SK_CS_PROG, "buffer-texture compute variant building\n");
        }
    }
    {   // LARECOMP_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("LARECOMP_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) SKIP(SK_CS_DEBUG, "%llx\n", (unsigned long long)skip);
    }
    static int log_cs_sbuf = -1;
    if (log_cs_sbuf < 0) log_cs_sbuf = getenv("LARECOMP_LOG_CS_SBUF") != NULL;
    if (cp->si->uses_gmem && log_cs_sbuf) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    bool images = false;  // (SUST) every image the shader stores to: storable, else the dispatch is skipped
    for (int i = 0; i < cp->si->ntex; i++)
        if (cp->si->tex[i].is_image) {
            images = true;
            if (!image_view(5, &cp->si->tex[i])) SKIP(SK_CS_PROG, "image %d not storable\n", i);
        }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, gx, gy, gz);
    if (images) vk_full_barrier(cb);  // (its image stores, before they're sampled)
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) gfast_finish(cb);
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5);
    stat_dispatches++;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

static void draw_(CmdRec *r, bool indexed);
static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    draw_(r, indexed);
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;
static Pipe *get_pipe(const PipeKey *k) {  // the pipeline for a key (built on a job thread the first time)
    uint64_t ph = hash_words(0xcbf29ce484222325ull, k, sizeof *k);
    if (!ph) ph = 1;
    uint32_t pslot = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
    while (pipe_tab[pslot].key && pipe_tab[pslot].key != ph) pslot = (pslot + 1) & (PIPE_TAB - 1);
    Pipe *pp = pipe_tab[pslot].pipe;
    if (!pp) {
        pp = calloc(1, sizeof *pp);
        pp->k = *k;
        pipe_tab[pslot].key = ph;
        pipe_tab[pslot].pipe = pp;
        if (!gpl_link(pp)) run_job(build_pipeline, pp);  // (LARECOMP_VK_GPL: linked here, ready at once)
    } else if (pp->listed && !atomic_load(&pp->claimed) && !atomic_exchange(&pp->claimed, 1)) {
        run_job(build_pipeline, pp);  // (from the shader list, not built yet: now, ahead of the rest)
    }
    if (!pp->noted) {  // (its first use in the session, prebuilt or not)
        pp->noted = true;
        if (vk_list_mode() == 2) {
            PipeKey lk = *k;
            lk.prog = NULL;
            vk_list_note_pipe(list_note(k->prog), &lk);
        }
    }
    return pp;
}

// Upscalers: before begin_pass() every draw is reported to ups_draw() (upscale.c): it finds the camera, says whether the
// draw is jittered (ups_jx / ups_jy, applied in clip space below) and triggers the scene / UI cut.
static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) SKIP(SK_NO_PROG, "draw mode %llu with no program bound\n", (unsigned long long)r->x[0]);
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    if (!maxwell_vs_raw_attribs)  // (raw vertex inputs: the translation doesn't depend on them; formats pushed per draw)
        for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
    Prog *pr = get_program(st.program, &vkey, &fkey);
    if (!pr || !wait_built(&pr->state, &pr->waited_ns))
        SKIP(SK_PROG, "vs %llx fs %llx state %d\n", (unsigned long long)st.program->stages[0].code_addr,
             (unsigned long long)st.program->stages[1].code_addr, pr ? atomic_load(&pr->state) : -1);
    // LARECOMP_BUFTEX_LOG=1 (test): log (first 20) buffer textures (NVN target 10) a draw's shaders read some other way
    // than bfetch: a vertex shader (no heap reads there: translate.c buf_tex), or a 2D / image slot. Those read the
    // stand-in image, clamped to the GPU's 1D limit (textures.c), or a black dummy view.
    static int buftex_log = -1;
    if (buftex_log < 0) {
        buftex_log = getenv("LARECOMP_BUFTEX_LOG") && atoi(getenv("LARECOMP_BUFTEX_LOG"));
        if (buftex_log) LOG("[buftex] logging buffer textures read without heap reads (LARECOMP_BUFTEX_LOG)\n");
    }
    if (buftex_log) {
        static int nlog;
        static uint64_t seen[20];
        for (int stg = 0; stg < 2 && nlog < 20; stg++) {
            const ShaderInfo *si = stg ? pr->fi : pr->vi;
            if (!si) continue;
            for (int i = 0; i < si->ntex && i < 32 && nlog < 20; i++) {
                if (stg == 1 && si->tex[i].type == TEXTYPE_1D && !si->tex[i].is_image) continue;  // (bfetch)
                NvnTexture *bt = shader_texture_object(stg, (ShaderTexture *)&si->tex[i]);
                if (!bt || bt->target != 10) continue;
                uint64_t code = st.program->stages[stg].code_addr, id = code ^ (uint64_t)i << 56 ^ (uint64_t)stg << 63;
                bool dup = false;
                for (int k = 0; k < nlog; k++) dup |= seen[k] == id;
                if (dup) continue;
                seen[nlog++] = id;
                LOG("[buftex] %s %llx slot %d (%s%s) reads a buffer texture (%u texels, fmt %#x) without heap reads\n",
                    stg ? "fs" : "vs", (unsigned long long)code, i, si->tex[i].is_image ? "image " : "",
                    si->tex[i].type == TEXTYPE_1D ? "1D" : si->tex[i].type == TEXTYPE_2D ? "2D" : "other", bt->width, bt->format);
            }
        }
    }
    {   // buffer textures bound to the fragment shader's 1D slots: the variant that reads them from the guest heap
        uint32_t m = buffer_texture_mask(1, pr->fi);
        if (m) {
            warm_note_base(pr);
            key_set_buf_mask(&fkey, m);
            pr = get_program(st.program, &vkey, &fkey);
            if (!pr || !wait_built(&pr->state, &pr->waited_ns)) SKIP(SK_PROG, "buffer-texture variant building\n");
        }
    }
    g_mirror_w = 0;
    {   // mirror mode (runtime/hle/mirror.c; as renderer.m): the scene's composite into the window image is mirrored
        extern bool mirror_draw(bool composite);
        bool composite = false;
        if (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && !(st.color_state[0] & 1) &&
            r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height && pr->fi->ntex) {
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            composite = t0 && t0->width == st.rt.color[0]->width && t0->height == st.rt.color[0]->height;
        }
        if (mirror_draw(composite)) {
            vkey.flip_x = fkey.flip_x = true;
            pr = get_program(st.program, &vkey, &fkey);
            if (!pr || !wait_built(&pr->state, &pr->waited_ns)) SKIP(SK_PROG_MIRROR, "\n");
            g_mirror_w = (float)st.rt.color[0]->width;
        }
    }
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
        }
        static uint64_t skip[16];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 16;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) SKIP(SK_FS_LIST, "%016llx\n", (unsigned long long)last_hash);
        extern bool pot_level_active(void);
        if (last_hash == 0xa2177dbb72197bd9ull && pot_level_active()) SKIP(SK_POT, "\n");
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) widescreen_scene_ubo((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size);
    }
    if (g_debug_frame) debug_draw(pr, r, indexed);
    if (ct_on()) ct_draw(pr, "draw");
    bool ui_enabled_before_cut = ups_ui_enabled();
    if (ui_enabled_before_cut)
        for (int i = 0; i < pr->nbinds; i++)
            if (pr->binds[i].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) { ups_ui_reject("graphics storage image"); break; }
    ui_prepare(false);  // resynchronize an already promoted depth before feedback snapshots
    alias_draw_check();
    resolve_feedback(pr);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    bool ups_jit = false;
    ups_jx = ups_jy = 0;
    if (ups_tracks_draws()) {  // (camera, scene / UI cut, and temporal jitter; upscale.h)
        UpsUbo u[18];
        for (int i = 0; i < 18; i++)
            u[i] = (pr->vi->cbuf_mask & (1u << (i + 3))) && st.ubuf[0][i].addr
                       ? (UpsUbo){(const float *)(uintptr_t)st.ubuf[0][i].addr, st.ubuf[0][i].size} : (UpsUbo){NULL, 0};
        UpsDrawState state = {
            .depth_test = st.ds[0] != 0,
            .stencil_test = st.ds[3] != 0,
            .stencil_compare = st.stencil_vmask[0] & 0xFF,
        };
        if (ups_draw(st.rt.ncolor ? st.rt.color[0] : NULL, st.rt.ncolor, st.rt.depth, u, 18, state)) {
            ups_jit = true;
            ups_jitter_px(&ups_jx, &ups_jy);
        }
    }
    // The boundary draw can enable output UI for the first time in gameplay.
    if (!ui_enabled_before_cut && ups_ui_enabled())
        for (int i = 0; i < pr->nbinds; i++)
            if (pr->binds[i].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) { ups_ui_reject("graphics storage image"); break; }
    ui_prepare(true);
    begin_pass();
    VkCommandBuffer cb = vk_cmd();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) SKIP(SK_TOPO, "draw mode %u\n", mode);

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.prog = pr;
    k.ncolor = pass_ncolor;
    // (only the pass's own slots: begin_pass leaves the ones past them as an earlier pass with more targets set them,
    // so a depth-only pass's pipelines were keyed with that pass's color formats - built again under each)
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++) k.color[i] = pass_color[i];
    k.depth = pass_depth;
    k.stencil = pass_stencil;
    k.samples = pass_samples;
    uint32_t vfmt[8] = {0};  // (raw vertex inputs) a format byte per input, pushed beside the jitter (translate.c vattr)
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        k.attr_mask |= 1u << i;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            k.attr_fmt[i] = maxwell_vs_raw_attribs ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT;
            vfmt[i >> 2] |= 0x30u << ((i & 3) * 8);  // (raw: 32-bit floats' bits, 4 components)
            k.attr_bind[i] = ZERO_BINDING;
            k.used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        if (maxwell_vs_raw_attribs) {
            uint32_t code;
            k.attr_fmt[i] = vertex_format_supported(raw_vertex_format(vertex_format(fmt), &code));
            vfmt[i >> 2] |= code << ((i & 3) * 8);
        } else k.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        k.attr_off[i] = off;
        k.attr_bind[i] = stream;
        k.used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
        k.divisor[s] = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
        if (k.divisor[s] > 1 && !g_vk.divisor) k.divisor[s] = 1;
    }
    for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
        if (!st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
        k.write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
        if (((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format)) {
            k.blend_on |= (uint8_t)(1u << i);
            memcpy(k.blend[i], st.blend[i], 8);
        }
    }
    k.a2c = st.ms[0xC] != 0;
    if (k.a2c) {  // (diagnostic) alpha to coverage: NVIDIA dithers it on single-sample targets, AMD thresholds it
        static int off = -1, nlog;
        if (off < 0) off = getenv("LARECOMP_NO_A2C") && atoi(getenv("LARECOMP_NO_A2C"));
        if (nlog < 8) { nlog++; LOG("[a2c] alpha to coverage on a %u-sample pass%s\n", pass_samples, off ? ": off (LARECOMP_NO_A2C)" : ""); }
        if (off) k.a2c = 0;
    }
    k.topo_class = cls;
    k.poly_fill = st.poly[2] != 1;
    // Unit portraits on the battle map (Video > Smooth portrait edges, off by default): a mask draw (fs
    // 4eab2bcec7cea8c4, alpha channel only) stamps the diamond into depth wherever its small, scaled-up texture's alpha
    // is above zero - a staircase of whole texels - and writes that alpha, smooth, to the target's alpha. The portrait
    // (fs 1c397eacd818a09a, LEQUAL, no depth write, src-alpha blend) only uses the depth stamp. With the setting on, the
    // portrait is drawn twice so the smooth alpha decides the edge: pass 1 writes dst.a = src.a * dst.a (alpha only),
    // pass 2 blends rgb by dst.a. Depth still clips outside the diamond. (ImJacksLackOfBeetus)
    static bool mask_armed;
    bool soft = false;
    {
        bool is_mask = g_cur_fs_hash == 0x4eab2bcec7cea8c4ull && (st.channel_mask & 0xF) == 0x8;
        if (g_settings.smooth_portraits && mask_armed && g_cur_fs_hash == 0x1c397eacd818a09aull && k.ncolor == 1 &&
            (k.blend_on & 1) && k.write_mask[0] == 0xF && st.ds[0] && !st.ds[1] && st.ds[2] == 4 && pass_depth &&
            k.blend[0][1] == 5 && k.blend[0][2] == 6 && k.blend[0][5] == 1 && k.blend[0][6] == 1)
            soft = true;  // (stays armed: the next portrait's own mask comes first anyway)
        else {
            static int nmiss;  // (the portrait right after its mask, but not as expected: what differs, a few times)
            if (g_settings.smooth_portraits && mask_armed && g_cur_fs_hash == 0x1c397eacd818a09aull && nmiss < 4) {
                nmiss++;
                LOG("[portrait] after the mask, not smoothed: ncolor %u blend_on %x wmask %x depth test %u write %u func %u "
                    "pass depth %d blend %u/%u op %u/%u\n", k.ncolor, k.blend_on, k.write_mask[0], st.ds[0], st.ds[1], st.ds[2],
                    pass_depth ? 1 : 0, k.blend[0][1], k.blend[0][2], k.blend[0][5], k.blend[0][6]);
            }
            mask_armed = is_mask;
        }
        static int nsoft;
        if (soft && nsoft++ == 0) LOG("[portrait] smooth edges: the first portrait drawn with its soft mask\n");
    }
    Pipe *pp, *pp2 = NULL;
    if (soft) {
        PipeKey k2 = k;
        k.write_mask[0] = 0x8;  // pass 1: dst.a = src.a * dst.a (alpha: DST_ALPHA, ZERO, ADD)
        k.blend[0][3] = 7; k.blend[0][4] = 1; k.blend[0][6] = 1;
        k2.write_mask[0] = 0x7;  // pass 2: rgb = src.rgb * dst.a + dst.rgb * (1 - dst.a)
        k2.blend[0][1] = 7; k2.blend[0][2] = 8; k2.blend[0][5] = 1;
        pp = get_pipe(&k);
        pp2 = get_pipe(&k2);
        if (!wait_built(&pp2->state, &pp2->waited_ns)) SKIP(SK_PIPE, "state %d\n", atomic_load(&pp2->state));
    } else {
        pp = get_pipe(&k);
    }
    if (!wait_built(&pp->state, &pp->waited_ns)) SKIP(SK_PIPE, "state %d\n", atomic_load(&pp->state));
    ss_enabled();
    VkPipeline pipe_h = pipe_vk(pp);  // (a linked pipeline's full build, once it is done)
    if (ss_need(SS_PIPE, ss.pipe == pipe_h)) { ss.pipe = pipe_h; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_h); }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
    // (test) LARECOMP_NO_DEPTH_TEST_FS=<fragment shader hash>[,...]: those draws only, without depth test: their whole
    // shape on top of everything (is stray geometry misplaced, or just not hidden?)
    static uint64_t nodt_fs[8];
    static int nnodt_fs = -1;
    if (nnodt_fs < 0) {
        nnodt_fs = 0;
        for (const char *p = getenv("LARECOMP_NO_DEPTH_TEST_FS"); p && *p && nnodt_fs < 8;) {
            nodt_fs[nnodt_fs++] = strtoull(p, (char **)&p, 16);
            while (*p == ',') p++;
        }
    }
    bool nodt_here = false;
    for (int i = 0; i < nnodt_fs; i++) nodt_here |= g_cur_fs_hash == nodt_fs[i];
    bool dt = st.ds[0] && !nodt && !nodt_here && pass_depth;
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; vkCmdSetDepthTestEnable(cb, dt); }
    VkBool32 dw = dt && st.ds[1];
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; vkCmdSetDepthWriteEnable(cb, dw); }
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. Only AMD's native Windows driver defaults to unpackHalf2x16. On NVIDIA, half math
    // after unpackHalf2x16 ran in fp16 differently per shader (black slashes in foliage), so keep integer h2f there.
    // LARECOMP_VK_EQUAL_TOL=1 brings back the old workaround:
    // LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the plants stuck flat
    // on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("LARECOMP_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; vkCmdSetDepthCompareOp(cb, dop); }
    bool sten = st.ds[3] && pass_stencil;
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; vkCmdSetStencilTestEnable(cb, sten); }
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            vkCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            vkCmdSetStencilCompareMask(cb, face, v[4]);
            vkCmdSetStencilWriteMask(cb, face, v[5]);
            vkCmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); vkCmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    if (vkey.flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; vkCmdSetCullMode(cb, cm); }
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey.flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; vkCmdSetFrontFace(cb, ff); }
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; vkCmdSetPrimitiveTopology(cb, tp); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; vkCmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; vkCmdSetDepthBiasEnable(cb, on); }
        // a DEPTH24 target standing in as float depth (0x33 always, 0x35 where the GPU has no D24S8): the bias's units are
        // 2^-24 steps as on the Switch, not the float format's own (device.c: VK_EXT_depth_bias_control)
        bool d24_as_float = st.rt.depth && (st.rt.depth->format == 0x33 ||
                            (st.rt.depth->format == 0x35 && pass_depth == VK_FORMAT_D32_SFLOAT_S8_UINT));
        float key[4] = {f[0], f[1], f[2], d24_as_float ? 1.0f : 0.0f};
        if (ss_need(SS_DB, !memcmp(ss.db, key, sizeof key))) {
            memcpy(ss.db, key, sizeof key);
            if (d24_as_float && g_vk.bias_unorm) {
                VkDepthBiasRepresentationInfoEXT rep = {.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT,
                    .depthBiasRepresentation = VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT,
                    .depthBiasExact = g_vk.bias_exact};
                VkDepthBiasInfoEXT bi = {.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, .pNext = &rep, .depthBiasConstantFactor = f[1],
                                         .depthBiasClamp = f[2], .depthBiasSlopeFactor = f[0]};
                g_vk.set_bias2(cb, &bi);
            } else {
                vkCmdSetDepthBias(cb, f[1], f[2], f[0]);
            }
        }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    {   // the Items page's cursor brackets while the cursor is on the companion card (runtime/hle/pets.c)
        extern bool pets_hide_item_cursor(void);
        extern bool texpatch_is_item_cursor(int id);
        if (pets_hide_item_cursor())
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && texpatch_is_item_cursor(b->tp - 1)) SKIP(SK_CURSOR, "\n");
            }
    }
    float tint[8] = {0};
    if (pr->fi->uses_tint) {
        extern bool pot_tint(const float *m, float tint[8], uint64_t mesh);
        extern bool pot_glow_active(void);
        if (st.ubuf[0][2].addr && st.ubuf[0][2].size >= 48 && pot_glow_active())
            pot_tint((const float *)(uintptr_t)st.ubuf[0][2].addr, tint, st.vbuf[0].addr);
        // the gold Escape Bottle (runtime/hle/escape.c): draws sampling the bottle's item icon / model map
        // and the HUD hearts (heart colour, Cosmetics tab)
        extern int texpatch_bottle_kind(int id);
        extern int texpatch_heart_kind(int id);
        extern void texpatch_heart_tint(int kind, float tint[8]);
        int bottle = 0, heart = 0;
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0 && !bottle) bottle = texpatch_bottle_kind(b->tp - 1);
            if (b && b->tp > 0 && !heart) heart = texpatch_heart_kind(b->tp - 1);
        }
        if (heart) texpatch_heart_tint(heart, tint);
        if (bottle) {
            extern void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]);
            int u = bottle == 3 ? 3 : 0;  // (the fairy model: its bone matrices, for where it stands - souls.c)
            escape_bottle_tint(bottle, (const float *)(uintptr_t)st.ubuf[0][u].addr, (uint32_t)st.ubuf[0][u].size, tint);
        }
    }
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL);
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    float mip_bias = ups_jit ? ups_mip_lod_bias(pass_w, pass_h) : 0.0f;
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh, mip_bias);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
    }
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        // a temporal upscaler's jitter: added to the vertex shaders' clip-space position (translate.c UJit), the same
        // window-space shift as offsetting the viewport, but the clip edges stay at the image's edges (a moved viewport
        // left the last row / column empty: a flickering edge line). LARECOMP_JITTER_VIEWPORT=1: the viewport, as before.
        static int jit_vp = -1;
        if (jit_vp < 0) {
            jit_vp = getenv("LARECOMP_JITTER_VIEWPORT") && atoi(getenv("LARECOMP_JITTER_VIEWPORT")) != 0;
            if (jit_vp) LOG("[upscale] jitter by moving the viewport (LARECOMP_JITTER_VIEWPORT=1)\n");
        }
        float vh = vp[3] * vp_sy;
        float pj[4] = {0};
        if (!jit_vp) {  // (set_viewport's guards; its viewport is {x, y + h, w, -h}: +y down is -y in clip space)
            pj[0] = 2.0f * ups_jx / (vw <= 0 ? 1 : vw);
            pj[1] = -2.0f * ups_jy / (vh == 0 ? 1 : vh);
        }
        vkCmdPushConstants(cb, pr->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pj, pj);
        if (maxwell_vs_raw_attribs) vkCmdPushConstants(cb, pr->layout, VK_SHADER_STAGE_VERTEX_BIT, 16, sizeof vfmt, vfmt);
        set_viewport(vx + (jit_vp ? ups_jx : 0), vp[1] * vp_sy + vp_oy + (jit_vp ? ups_jy : 0), vw, vh, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f | jitter %.3f %.3f px\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy, ups_jx, ups_jy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii);
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, 0, NULL);  // (always new sets)
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        vkCmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    for (int s = 0; s < 17; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = k.stride[s], need;
            if (!stride) need = 256;
            else if (k.divisor[s]) need = ((uint64_t)base_inst + inst + k.divisor[s] - 1) / k.divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else sp = guest_copy(v.addr, need ? need : 16);
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    // model matrix in vertex storage buffer 0, indexed by instance id): drawn as runs of instances, gold runs tinted
    // (as renderer.m; gl_InstanceIndex includes the base instance, so a run [b + k, b + k + n) draws exactly those).
    enum { MAX_RUNS = 64 };
    uint32_t run_at[MAX_RUNS], run_n[MAX_RUNS];
    bool run_gold[MAX_RUNS];
    int nruns = 0;
    if (pr->fi->uses_tint && inst > 1 && st.sbuf[0][0].addr) {
        extern bool pot_glow_active(void);
        extern bool pot_instance_gold(const float *m);
        uint64_t recs = st.sbuf[0][0].size / 64;
        if (pot_glow_active() && (uint64_t)base_inst + inst <= recs) {
            const float *m = (const float *)(uintptr_t)st.sbuf[0][0].addr;
            for (uint32_t i = 0; i < inst; i++) {
                bool g = pot_instance_gold(m + (size_t)(base_inst + i) * 16);
                if (nruns && run_gold[nruns - 1] == g) { run_n[nruns - 1]++; continue; }
                if (nruns == MAX_RUNS) { nruns = 0; break; }  // (too fragmented: draw as is)
                run_at[nruns] = i; run_n[nruns] = 1; run_gold[nruns] = g; nruns++;
            }
            if (nruns == 1 && !run_gold[0]) nruns = 0;
        }
    }
    if (!nruns) { run_at[0] = 0; run_n[0] = inst; nruns = 1; run_gold[0] = false; }
    for (int ri = 0; ri < nruns; ri++) {
        if (nruns > 1 || run_gold[0]) {  // this run's tint: a fragment set of its own
            float rtint[8] = {0};
            extern void pot_gold_tint(float tint[8]);
            if (run_gold[ri]) pot_gold_tint(rtint);
            VkDescriptorSet rset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, rtint, 0, 0, 0, fii);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &rset, 0, NULL);
        }
        if (gp_per_draw < 0) gp_per_draw = getenv("LARECOMP_GPUPROF_DRAWS") ? 1 : 0;
        if (gp_per_draw > 0 && g_gpuprof_frame) gp_mark(cb, "draw fs %016llx", (unsigned long long)g_cur_fs_hash);
        if (!use_index) vkCmdDraw(cb, count, run_n[ri], first, base_inst + run_at[ri]);
        else vkCmdDrawIndexed(cb, icount, run_n[ri], 0, base_vertex, base_inst + run_at[ri]);
        if (pp2) {  // (the unit portrait's soft edge, second pass: see the pipeline key above)
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_vk(pp2));
            if (!use_index) vkCmdDraw(cb, count, run_n[ri], first, base_inst + run_at[ri]);
            else vkCmdDrawIndexed(cb, icount, run_n[ri], 0, base_vertex, base_inst + run_at[ri]);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_h);  // (back to the first pass's)
        }
    }
    stat_draws++;
    cum_draws++;
    if (g_gpuprof_frame && gp_n && gp_per_draw <= 0) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
    }
}

// (frame capture) LARECOMP_DUMP_FS=<fragment shader hash>[,...]: the data of those draws into build/dump/: the vertex
// streams, index buffer, vertex-stage uniform buffers and compiler constants as raw files, and what they are in
// d<NNN>_info.txt - to run a translated shader on the CPU with the game's own inputs.
static void dump_file(const char *path, uint64_t addr, uint64_t size) {
    if (!addr || !size) return;
    if (size > (64ull << 20)) size = 64ull << 20;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite((const void *)(uintptr_t)addr, 1, size, f);
    fclose(f);
}
static void dump_draw(Prog *pr, CmdRec *r, bool indexed) {
    static uint64_t want[16];
    static int nwant = -1, ndump;
    if (nwant < 0) {
        nwant = 0;
        for (const char *p = getenv("LARECOMP_DUMP_FS"); p && *p && nwant < 16;) {
            want[nwant++] = strtoull(p, (char **)&p, 16);
            while (*p == ',') p++;
        }
    }
    bool hit = false;
    for (int i = 0; i < nwant; i++) hit |= want[i] == g_cur_fs_hash;
    if (!hit) return;
    mkdir("build/dump", 0755);
    int n = ndump++;
    char path[256];
    snprintf(path, sizeof path, "build/dump/d%03d_info.txt", n);
    FILE *f = fopen(path, "w");
    if (!f) return;
    NvnShaderStage *vs = &st.program->stages[0];
    fprintf(f, "fs_hash %016llx\nvs %llx\nfs %llx\nindexed %d\nmode %llu\ncount %llu\n", (unsigned long long)g_cur_fs_hash,
            (unsigned long long)vs->code_addr, (unsigned long long)st.program->stages[1].code_addr, indexed,
            (unsigned long long)r->x[0], (unsigned long long)r->x[2]);
    if (indexed) {
        uint32_t itype = (uint32_t)r->x[1], isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
        fprintf(f, "index_type %u\nbase_vertex %d\n", itype, (int32_t)r->x[4]);
        snprintf(path, sizeof path, "build/dump/d%03d_index.bin", n);
        dump_file(path, r->x[3], (uint64_t)r->x[2] * isz);
    } else {
        fprintf(f, "first %llu\n", (unsigned long long)r->x[1]);
    }
    uint32_t streams = 0;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
        fprintf(f, "attr %d fmt 0x%x stream %u offset %u\n", i, a & 0xFF, (a >> 8) & 0x1F, a >> 13);
        if ((a & 0xFF) && ((a >> 8) & 0x1F) < 16) streams |= 1u << ((a >> 8) & 0x1F);
    }
    for (int s = 0; s < 16; s++) {
        if (!(streams & (1u << s))) continue;
        fprintf(f, "stream %d stride %u divisor %u size %llu\n", s, s < st.nstream ? st.stream[s][0] : 0, s < st.nstream ? st.stream[s][1] : 0,
                (unsigned long long)st.vbuf[s].size);
        snprintf(path, sizeof path, "build/dump/d%03d_stream%d.bin", n, s);
        dump_file(path, st.vbuf[s].addr, st.vbuf[s].size);
    }
    for (int i = 0; i < 18; i++) {
        if (!st.ubuf[0][i].addr) continue;
        fprintf(f, "cbuf %d size %llu\n", i + 3, (unsigned long long)st.ubuf[0][i].size);
        snprintf(path, sizeof path, "build/dump/d%03d_cb%d.bin", n, i + 3);
        dump_file(path, st.ubuf[0][i].addr, st.ubuf[0][i].size);
    }
    fprintf(f, "cb1 size %u\n", vs->const_size);
    snprintf(path, sizeof path, "build/dump/d%03d_cb1.bin", n);
    dump_file(path, vs->code_addr + vs->const_offset, vs->const_size);
    fclose(f);
    LOG("[dump] d%03d: fs %016llx vs %llx\n", n, (unsigned long long)g_cur_fs_hash, (unsigned long long)vs->code_addr);
}

// Upscalers: also logs each draw's blend factors (blend0) and, with LARECOMP_DUMP_VSUBO, its vertex uniform buffers
// (where the camera matrix is found).
static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    dump_draw(pr, r, indexed);
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" %ux%u/f%#x", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    LOG("[draw]   blend0 %02x %02x %02x %02x %02x %02x %02x %02x\n", st.blend[0][0], st.blend[0][1], st.blend[0][2], st.blend[0][3],
        st.blend[0][4], st.blend[0][5], st.blend[0][6], st.blend[0][7]);
    if (st.poly[3] & 4)
        LOG("[draw]   depth bias: slope %g units %g clamp %g\n", st.poly_offset[0], st.poly_offset[1], st.poly_offset[2]);
    static int dump_vs = -1;  // LARECOMP_DUMP_VSUBO: the vertex stage's uniform buffers (first 64 floats) of debug-frame draws
    if (dump_vs < 0) dump_vs = getenv("LARECOMP_DUMP_VSUBO") != NULL;
    if (dump_vs)
        for (int i = 0; i < 18; i++) {
            if (!(pr->vi->cbuf_mask & (1u << (i + 3))) || !st.ubuf[0][i].addr) continue;  // (slot i = cbuf i + 3)
            const float *u = (const float *)(uintptr_t)st.ubuf[0][i].addr;
            uint64_t n = st.ubuf[0][i].size / 4 < 64 ? st.ubuf[0][i].size / 4 : 64;
            LOG("[vsubo] slot %d addr %llx size %llu:", i, (unsigned long long)st.ubuf[0][i].addr, (unsigned long long)st.ubuf[0][i].size);
            for (uint64_t k = 0; k < n; k++) LOG(" %g", u[k]);
            LOG("\n");
        }
    LOG("[draw]   ds %02x %02x %02x %02x %02x %02x %02x %02x | stencil ref %u/%u mask %#x/%#x vmask %#x/%#x | depth range %g %g\n",
        st.ds[0], st.ds[1], st.ds[2], st.ds[3], st.ds[4], st.ds[5], st.ds[6], st.ds[7], st.stencil_ref[0], st.stencil_ref[1],
        st.stencil_mask[0], st.stencil_mask[1], st.stencil_vmask[0], st.stencil_vmask[1], st.depth_range[0][0], st.depth_range[0][1]);
    for (int sg = 0; sg < 2; sg++) {  // the bound uniform buffers (cbuf index - 3) and their sizes
        LOG("[draw]   %s ubufs:", sg ? "fs" : "vs");
        for (int i = 0; i < 18; i++)
            if (st.ubuf[sg][i].addr) LOG(" c%d=%llx+%#llx", i + 3, (unsigned long long)st.ubuf[sg][i].addr, (unsigned long long)st.ubuf[sg][i].size);
        LOG(" | dynamic %#x\n", sg ? pr->fi->cbuf_dynamic : pr->vi->cbuf_dynamic);
    }
    if (pr->vi->attr_mask) {  // the vertex inputs: NVN format, stream, offset; the streams' strides
        LOG("[draw]   attribs:");
        for (int i = 0; i < 32; i++) {
            if (!(pr->vi->attr_mask & (1u << i))) continue;
            uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
            LOG(" a%d=f%#x/s%u+%u", i, a & 0xFF, (a >> 8) & 0x1F, a >> 13);
        }
        LOG(" | strides:");
        for (int s = 0; s < st.nstream && s < 16; s++) if (st.stream[s][0]) LOG(" s%d=%u", s, st.stream[s][0]);
        LOG("\n");
    }
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1) || !st.ubuf[1][c].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[1][c].addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)st.ubuf[1][c].addr, (unsigned)st.ubuf[1][c].size);
            for (int k = 0; k < 96 && k * 4 < (int)st.ubuf[1][c].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s\n", i, (void *)t, t->width, t->height, t->format,
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "");
    }
    // LARECOMP_DUMP_TEX=<fs hash>[,...] and/or min:<n> (any fragment shader sampling at least n textures): with F9, save
    // the textures the draw samples as build/tex_<hash>_<i>.png (depth as _d / _s; level 0, first layer, clamped to 0..1)
    const char *dt = getenv("LARECOMP_DUMP_TEX");
    if (dt && *dt) {
        bool want = false;
        for (const char *p = dt; *p;) {
            if (!strncmp(p, "min:", 4)) {
                if (pr->fi->ntex >= atoi(p + 4)) want = true;
            } else if (strtoull(p, NULL, 16) == g_cur_fs_hash) {
                want = true;
            }
            while (*p && *p != ',') p++;
            while (*p == ',') p++;
        }
        static uint64_t done[32];
        static int ndone;
        static uint64_t done_frame = ~0ull;
        if (done_frame != renderer_present_count()) done_frame = renderer_present_count(), ndone = 0;
        for (int k = 0; k < ndone; k++) if (done[k] == g_cur_fs_hash) want = false;
        if (want && ndone < 32) {
            extern uint32_t g_save_layer;
            done[ndone++] = g_cur_fs_hash;
            void renderer_save_depth_tex(TexBackend *b, const char *prefix);
            for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                TexBackend *b = t ? (TexBackend *)t->backend : NULL;
                if (!b || !b->image || b->width > 8192 || b->height > 8192 || b->height < 2) continue;  // (not texel buffers)
                char path[96];
                snprintf(path, sizeof path, "build/tex_%016llx_%d", (unsigned long long)g_cur_fs_hash, i);
                if (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) {
                    renderer_save_depth_tex(b, path);
                } else if (b->layers > 1 && b->depth == 1) {  // every layer (up to 64): _L<k>.png
                    for (uint32_t ly = 0; ly < b->layers && ly < 64; ly++) {
                        char p2[128];
                        snprintf(p2, sizeof p2, "%s_L%u.png", path, ly);
                        g_save_layer = ly;
                        renderer_save_texture_tex(b, p2);
                    }
                    g_save_layer = 0;
                } else {
                    strcat(path, ".png");
                    renderer_save_texture_tex(b, path);
                }
                LOG("[dumptex] %s: %ux%u f%#x layers %u depth %u target %u\n", path, t->width, t->height, t->format, b->layers,
                    b->depth, t->target);
            }
        }
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

// Track whole-subresource copy_buffer_to_texture() writes before any initial CPU upload_texture().
// Returns true if CPU upload can stay deferred (setting *completed=true once every subresource is covered);
// returns false if the caller must flush uncovered CPU subresources first.
static bool cbt_try_defer(bool uploaded, uint32_t levels, uint32_t eff_layers, int level, uint32_t base_ly,
                          uint32_t ly_cnt, bool whole, bool *deferred, uint64_t *written_mask, bool *completed) {
    *completed = false;
    uint64_t nsub = (uint64_t)levels * eff_layers;
    if (uploaded || !whole || !levels || !eff_layers || nsub > 64 || level < 0 || (uint32_t)level >= levels ||
        base_ly > eff_layers || ly_cnt == 0 || ly_cnt > eff_layers - base_ly)
        return false;
    for (uint32_t ly = base_ly; ly < base_ly + ly_cnt; ly++)
        *written_mask |= 1ull << (ly * levels + (uint32_t)level);
    uint64_t all_mask = nsub == 64 ? ~0ull : ((1ull << nsub) - 1ull);
    if (*written_mask == all_mask) {
        *deferred = false;
        *written_mask = 0;
        *completed = true;
    } else {
        *deferred = true;
    }
    return true;
}

// Track disjoint copy_buffer_to_texture() subresources in the current main command buffer with a 2-bit-per-layer
// bloom filter. Returns true when a full barrier must be emitted before recording the copy (first copy in a batch,
// >32 layers, or any potential repeat write to a previously touched (image, level, layer)).
static bool cbt_bloom_needs_barrier(bool *batch, uint64_t *bloom, uint64_t image_id, uint32_t level, uint32_t base_ly,
                                    uint32_t ly_cnt) {
    if (!ly_cnt || ly_cnt > 32) {
        *batch = false;
        *bloom = 0;
        return true;
    }
    uint64_t all_sig = 0;
    bool clash = !*batch;
    for (uint32_t ly = base_ly; ly < base_ly + ly_cnt; ly++) {
        uint64_t bh = (image_id * 0x9E3779B97F4A7C15ull) ^ (((uint64_t)level << 16 | ly) * 0xC2B2AE3D27D4EB4Full);
        uint64_t sig = (1ull << (bh & 63)) | (1ull << ((bh >> 32) & 63));
        if ((*bloom & sig) == sig) clash = true;
        all_sig |= sig;
    }
    if (clash) {
        *batch = true;
        *bloom = all_sig;
    } else {
        *bloom |= all_sig;
    }
    return clash;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    ups_ui_access(t, "buffer upload to promoted attachment");
    if (t->target == 10) {
        // A buffer texture is its memory: shaders read it from the heap (bfetch), not from an image. FE3H uploads its
        // per-frame light tables this way.
        const FormatInfo *bf = nvn_format_info(t->format);
        uint32_t bpb = bf && bf->bpb ? bf->bpb : 4;
        uint64_t x = dst->region[0] > 0 ? (uint64_t)dst->region[0] : 0;
        uint64_t w = dst->region[3] > 0 ? (uint64_t)dst->region[3] : t->width;
        if (x + w > t->width) w = x < t->width ? t->width - x : 0;
        static int nlog;
        if (nlog++ < 8)
            LOG("[vk] buffer -> buffer texture %llx (%u texels fmt %#x): texels %llu+%llu from %llx\n", (unsigned long long)t->addr,
                t->width, t->format, (unsigned long long)x, (unsigned long long)w, (unsigned long long)src);
        if (t->addr && w) memmove((void *)(uintptr_t)(t->addr + x * bpb), (const void *)(uintptr_t)src, w * bpb);
        return;
    }
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex_prepare(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        renderer_mark_gpu_owned(t);
        return;
    }
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        vk_tex_flush_deferred(t, b);
        renderer_mark_gpu_owned(t);
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    uint32_t base_ly = array ? (uint32_t)rg[2] : 0;
    uint32_t ly_cnt = array ? nz : 1;
    // Skip redundant initial CPU upload_texture() when copy_buffer_to_texture() overwrites whole subresources;
    // if the texture is sampled or partially updated before every subresource is covered, only missing subresources
    // are uploaded from CPU memory (vk_tex_flush_deferred).
    if (!b->gpu_owned) {
        uint32_t lw = level_extent(b->width, (uint32_t)level);
        bool is_1d = b->base_type == VK_IMAGE_VIEW_TYPE_1D || b->base_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        uint32_t lh = is_1d ? 1 : level_extent(b->height, (uint32_t)level);
        uint32_t ld = b->depth > 1 ? level_extent(b->depth, (uint32_t)level) : 1;
        uint32_t eff_layers = array ? b->layers : 1;
        bool whole = rg[0] == 0 && rg[1] == 0 && rg[3] > 0 && rg[4] > 0 && rg[5] > 0 &&
                     (uint32_t)rg[3] >= lw && (uint32_t)rg[4] >= lh &&
                     (array ? (rg[2] >= 0 && base_ly <= eff_layers && ly_cnt <= eff_layers - base_ly)
                            : (rg[2] == 0 && nz >= ld));
        bool completed = false;
        if (cbt_try_defer(b->uploaded, b->levels, eff_layers, level, base_ly, ly_cnt, whole,
                          &b->cbt_deferred, &b->cbt_written_mask, &completed)) {
            if (completed) renderer_mark_gpu_owned(t);
        } else {
            vk_tex_flush_deferred(t, b);
            renderer_mark_gpu_owned(t);
        }
    }
    VkCommandBuffer cb = vk_cmd();
    // Coalesce back-to-back barriers for disjoint copy_buffer_to_texture subresources in the same main command buffer.
    {
        Sub *s_cur = &subs[cur_sub];
        bool prev_batch = s_cur->cbt_batch;
        uint64_t prev_bloom = s_cur->cbt_bloom;
        if (cbt_bloom_needs_barrier(&prev_batch, &prev_bloom, (uint64_t)(uintptr_t)b->image, (uint32_t)level,
                                    base_ly, ly_cnt)) {
            vk_full_barrier(cb);
        }
        s_cur->cbt_batch = prev_batch;
        s_cur->cbt_bloom = prev_bloom;
    }
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    if (out_bpb == fi->bpb && row == out_row && (nz == 1 || img == out_row * hb)) {
        memcpy(s.ptr, (const void *)(uintptr_t)src, out_row * hb * nz);
    } else {
        for (uint32_t z = 0; z < nz; z++)
            for (uint32_t y = 0; y < hb; y++) {
                const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
                uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
                if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
                else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
            }
    }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, base_ly, ly_cnt},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (b->aspect == VK_IMAGE_ASPECT_COLOR_BIT && level == 0 && c.imageSubresource.baseArrayLayer == 0 &&
        rg[0] == 0 && rg[1] == 0 && rg[2] == 0 && c.imageExtent.width == b->width && c.imageExtent.height == b->height)
        ups_ui_color_replaced(b->image);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst || dst < HEAP_BASE) return;
    ups_ui_access(t, "promoted attachment readback");
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    memcpy((void *)(uintptr_t)dst, out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    if (flags & 8) {  // (NVN's vertical mirror: not applied yet. Link's Awakening uses it for its blurred backdrops,
        static int seen;  // upstream LAS Recomp 008bab8: logged first, to see whether this game does)
        if (seen < 5) seen++, LOG("[ct] copy with the mirror flag (8): %ux%u -> %ux%u (not mirrored)\n", st_->width, st_->height,
                                  dt->width, dt->height);
    }
    ups_ui_access(st_, "copy from promoted attachment");
    ups_ui_access(dt, "copy to promoted attachment");
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    bool replace_color = d->aspect == VK_IMAGE_ASPECT_COLOR_BIT && dx0 == 0 && dy0 == 0 &&
                         dw == (int)d->width && dh == (int)d->height && dlv == 0 && dly == 0;
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (replace_color && st_ != dt) ups_ui_color_replaced(d->image);
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    replace_color = replace_color && s->image != d->image;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        if (replace_color) ups_ui_color_replaced(d->image);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        if (replace_color) ups_ui_color_replaced(d->image);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    if (replace_color) ups_ui_color_replaced(d->image);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

static VkPipeline present_pipeline(VkFormat fmt) {
    static struct { VkFormat f; VkPipeline p; } cache[4];
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].f == fmt) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader("present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkFormat raw_color_format(VkFormat format) {
    return format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
         : format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : format;
}

VkImageView vk_raw_color_view(TexBackend *b) {
    VkFormat f = raw_color_format(b->format);
    static const VkComponentMapping id = {0};
    extern uint32_t g_save_layer;
    uint32_t ly = g_save_layer < b->layers ? g_save_layer : 0;
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, ly, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}
uint32_t g_save_layer;  // (frame capture) the array layer renderer_save_texture_tex saves

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs, VkFormat fmt) {
    static struct { const char *fs; VkFormat format; VkPipeline pipeline; } cache[16];
    const unsigned count = sizeof cache / sizeof *cache;
    for (unsigned i = 0; i < count; i++)
        if (cache[i].pipeline && cache[i].format == fmt && !strcmp(cache[i].fs, fs)) return cache[i].pipeline;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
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
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (unsigned i = 0; i < count; i++)
        if (!cache[i].pipeline) {
            cache[i].fs = fs;
            cache[i].format = fmt;
            cache[i].pipeline = p;
            return p;
        }
    static bool overflow_logged;
    if (!overflow_logged) {
        LOG("[post] pipeline cache full: %s (VkFormat %d) will run uncached\n", fs, fmt);
        overflow_logged = true;
    }
    vk_defer_pipeline(p);
    return p;
}

// Post image `i` at w x h (RGBA8, kept until the size changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU (or the shrink) / RCAS.
static TexBackend *post_image(int i, uint32_t w, uint32_t h) {
    static TexBackend img[5];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = VK_FORMAT_R8G8B8A8_UNORM; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear, bool linear) {
    VkPipeline pipe = post_pipeline(fs, raw_color_format(dst->format));  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = vk_raw_color_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(linear), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

static float post_sharpness(void) {
    static const float stops[] = {-1.0f, 1.0f, 0.2f, 0.0f};  // Off, Low, Default, High
    return g_settings.sharpness >= 0 && g_settings.sharpness <= 3 ? stops[g_settings.sharpness] : 0.2f;
}

static void post_rcas(VkCommandBuffer cb, VkImageView source, TexBackend *dst, float stops) {
    float pr[8] = {exp2f(-stops), 0, 0, 0, (float)dst->width, (float)dst->height};
    VkImageView in[] = {source};
    post_pass(cb, "rcas.frag", in, 1, dst, pr, false, true);
}

static bool temporal_sharpens(TexBackend *b, uint32_t ow, uint32_t oh, float stops) {
    bool native = b->width + 1 >= ow && b->height + 1 >= oh;
    return stops >= 0 && (!native || g_settings.sharpness != SHARP_DEFAULT);
}

// Runs outside the guest or swapchain pass, both at the scene cut and at the ordinary present.
static TexBackend *post_spatial(VkCommandBuffer cb, TexBackend *b, uint32_t ow, uint32_t oh,
                               bool smaa, bool fsr, bool down, bool sharpen, float st) {
    VkImageView v = vk_raw_color_view(b);
    TexBackend *result = b;
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false, true);
        result = out;
        v = post_view(out);
    }
    uint32_t sw = b->width, sh = b->height;  // (the size the sharpening works at)
    float iw = (float)b->width, ih = (float)b->height;
    if (fsr || down) {
        TexBackend *e = post_image(3, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, fsr ? "easu.frag" : "downscale.frag", ei, 1, e, pe, false, true);
        result = e;
        v = post_view(e);
        sw = ow; sh = oh;
    }
    if (sharpen) {
        TexBackend *r = post_image(4, sw, sh);
        post_rcas(cb, v, r, st);
        result = r;
    }
    vk_full_barrier(cb);
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1, pds = -1;
        static float pst = -2;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs || down != pds ||
            (sharpen ? st : -1) != pst)
            LOG("[post] %ux%u%s%s%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : "", down ? " shrink" : "",
                sharpen ? (st == 0 ? " sharpen-high" : st < 0.5f ? " sharpen" : " sharpen-low") : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr; pds = down; pst = sharpen ? st : -1;
    }
    return result;
}

// Seed from the same encoded color view and filters as ordinary scanout. Depth and stencil use the
// same full-image extent. The final crop is applied once when presenting the composed attachment.
void vk_seed_gameplay_ui(VkCommandBuffer cb, TexBackend *b, TexBackend *dst, TexBackend *reconstructed,
                         uint32_t ow, uint32_t oh, bool nearest, int spatial_mode) {
    float st = post_sharpness();
    if (reconstructed && temporal_sharpens(b, ow, oh, st)) {
        post_rcas(cb, post_view(reconstructed), dst, st);
    } else {
        TexBackend *seed = reconstructed;
        if (!seed) {
            bool up = ow > b->width + 1 || oh > b->height + 1;
            bool fsr = up && spatial_mode == UPSCALE_FSR1;
            bool sharpen = st >= 0 && (fsr || (!up && g_settings.sharpness != SHARP_DEFAULT));
            bool smaa = g_settings.antialias == AA_SMAA;
            seed = smaa || fsr || sharpen
                ? post_spatial(cb, b, dst->width, dst->height, smaa, fsr, false, sharpen, st) : b;
        }
        VkImageView in[] = {vk_raw_color_view(seed)};
        float pr[8] = {0, 0, 0, 0, (float)dst->width, (float)dst->height};
        post_pass(cb, "ui_scene_seed.frag", in, 1, dst, pr, false, !nearest);
    }
    vk_full_barrier(cb);
}

// ow x oh is the window size of the whole image, before any crop.
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, uint32_t ow, uint32_t oh,
                                uint32_t ui_ow, uint32_t ui_oh, bool ui_nearest, bool up, bool down) {
    VkImageView v = vk_raw_color_view(b);
    bool smaa = g_settings.antialias == AA_SMAA;
    float st = post_sharpness();
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    if (ups_tracks_draws() || ups_ui_pending()) {
        bool skip_post = false;
        vk_frame_suspend();
        VkImageView t = ups_present(cb, b, ow, oh, ui_ow, ui_oh, ui_nearest, &skip_post);
        // Promoted UI already contains the filtered scene. Ordinary temporal scanout sharpens here.
        if (t && !skip_post && temporal_sharpens(b, ow, oh, st)) {
            TexBackend *r = post_image(4, ow, oh);
            post_rcas(cb, t, r, st);
            t = post_view(r);
            vk_full_barrier(cb);
        }
        vk_frame_resume();
        if (t || skip_post) return t ? t : v;  // a rejected composed frame was synchronized to b
    } else {
        ups_scene_boundary_reset();
        if (ups_ui_requested()) ups_ui_unavailable();
    }

    bool fsr = up && ups_effective_upscaler() == UPSCALE_FSR1;
    static bool fb_logged;
    if (fsr && g_settings.upscaler != UPSCALE_FSR1 && !fb_logged) {
        fb_logged = true;
        LOG("[upscale] fallback: AMD FSR 1 (%d chosen, not available: see ups_status)\n", g_settings.upscaler);
    }
    bool sharpen = st >= 0 && (fsr || down || (!up && g_settings.sharpness != SHARP_DEFAULT));
    if (!smaa && !fsr && !down && !sharpen) return v;
    vk_frame_suspend();
    TexBackend *result = post_spatial(cb, b, ow, oh, smaa, fsr, down, sharpen, st);
    vk_frame_resume();
    return post_view(result);
}

// Post-process at the selected game output size, then fit that canvas into the swapchain.
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh,
                     VkExtent2D output, float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    uint32_t ow = (uint32_t)lround(pv[6] > 0 ? vw / pv[6] : vw);
    uint32_t oh = (uint32_t)lround(pv[7] > 0 ? vh / pv[7] : vh);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    bool up = ow > b->width + 1 || oh > b->height + 1;
    bool down = !up && (ow + 1 < b->width || oh + 1 < b->height);
    // Fit the original game image, then use that same crop for the output UI and final draw.
    double x = vx, y = vy, w_fit = vw, h_fit = vh;
    bool nearest = !down && output_integer_viewport(b->width, b->height, pv + 4, &x, &y, &w_fit, &h_fit);
    uint32_t ui_ow = nearest && pv[6] > 0 ? (uint32_t)lround(w_fit / pv[6]) : ow;
    uint32_t ui_oh = nearest && pv[7] > 0 ? (uint32_t)lround(h_fit / pv[7]) : oh;
    VkImageView src = post_process(cb, b, ow, oh, ui_ow, ui_oh, nearest, up, down);
    bool pixel_aligned = output_fit_canvas(g_vk.sc_extent.width, g_vk.sc_extent.height, output.width, output.height,
                                           &x, &y, &w_fit, &h_fit);
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(!(nearest && pixel_aligned)), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {x, y, w_fit, h_fit, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// (frame capture) A depth / stencil target as two PNGs: <prefix>_d.png, the depth stretched over the range it holds
// (white = largest), and <prefix>_s.png, each stencil value its own grey (value * 37 mod 256; 0 black).
void renderer_save_depth_tex(TexBackend *b, const char *prefix) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    uint32_t w = b->width, h = b->height;
    bool f32 = b->format == VK_FORMAT_D32_SFLOAT || b->format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    bool d16 = b->format == VK_FORMAT_D16_UNORM;
    bool has_s = (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t dbytes = (uint64_t)w * h * (d16 ? 2 : 4);
    // (one readback buffer: depth at 0, stencil after it)
    VkSpan dout = vk_readback(dbytes + (has_s ? (uint64_t)w * h : 0)), sout = dout;
    sout.off = dout.off + dbytes;
    sout.ptr = (uint8_t *)dout.ptr + dbytes;
    VkBufferImageCopy c = {.bufferOffset = dout.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, dout.buf, 1, &c);
    if (has_s) {
        VkBufferImageCopy cs = {.bufferOffset = sout.off, .imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, sout.buf, 1, &cs);
    }
    renderer_flush();
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return;
    double lo = 1e30, hi = -1e30;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        double v = f32 ? ((const float *)dout.ptr)[i] : d16 ? ((const uint16_t *)dout.ptr)[i] / 65535.0
                                                            : (((const uint32_t *)dout.ptr)[i] & 0xFFFFFF) / 16777215.0;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        double v = f32 ? ((const float *)dout.ptr)[i] : d16 ? ((const uint16_t *)dout.ptr)[i] / 65535.0
                                                            : (((const uint32_t *)dout.ptr)[i] & 0xFFFFFF) / 16777215.0;
        uint8_t g = hi > lo ? (uint8_t)((v - lo) / (hi - lo) * 255.0 + 0.5) : 0;
        px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = g;
        px[i * 4 + 3] = 255;
    }
    char path[300];
    snprintf(path, sizeof path, "%s_d.png", prefix);
    vk_save_png(path, px, w, h);
    LOG("[capture] %s: depth %.9g .. %.9g\n", path, lo, hi);
    if (has_s) {
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
            uint8_t g = (uint8_t)(((const uint8_t *)sout.ptr)[i] * 37u);
            px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = g;
        }
        snprintf(path, sizeof path, "%s_s.png", prefix);
        vk_save_png(path, px, w, h);
    }
    free(px);
}

void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), vk_raw_color_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
static void exec_list(uint64_t handle, int depth, bool *upload_only) {
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if (*upload_only && !op_is_upload_only(r->op)) *upload_only = false;
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1, upload_only);
            break;
        }
        case CMD_BIND_PROGRAM: bind_program((NvnProgram *)(uintptr_t)r->x[0], (uint32_t)r->x[1]); break;
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB:
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            break;
        case CMD_BIND_VERTEX_STREAM:
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) st.rt_dirty = true;
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            ups_ui_touch();
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            static int log_clears = -1;
            if (log_clears < 0) log_clears = getenv("LARECOMP_LOG_CLEARS") != NULL;
            if (log_clears && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            ups_ui_touch();
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            ups_ui_touch();
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
            break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame): the host clock now, replaced by the GPU's time at
            // this point once the submission is done (cq_resolve). When Native dynamic resolution is off (or forced off
            // by a temporal upscaler) and no LARECOMP_VK_COUNTER override is
            // active, report a small synthetic 1 ms step per counter and skip GPU timestamp queries.
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            if (!out) break;
            extern uint64_t vk_frame_counter(void);
            uint64_t frame = vk_frame_counter();
            uint64_t now_ticks = ns_to_gpu_ticks(plat_now_ns());
            bool use_synthetic = type == 0 && !counter_env_override &&
                                 !settings_native_dynamic_res_active(ups_effective_upscaler());
            uint64_t syn_ts = 0;
            if (type == 0 && settings_native_drs_counter_tick(&drs_counter, frame, now_ticks, use_synthetic, &syn_ts)) {
                out[0] = 0;
                out[1] = syn_ts;
                break;
            }
            static uint64_t frame_seen = ~0ull, frame_ts;
            if (mode == 1 && frame != frame_seen) { frame_seen = frame; frame_ts = now_ticks; }
            out[0] = 0;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : now_ticks;  // (3 legacy: ns, the old bug)
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && frame != delayed_frame) {
                    delayed_frame = frame;
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_CLEAR_BUFFER: {  // (buffer address, size, 32-bit value): as the copies, on the CPU once the GPU is idle
            static int nlog;
            if (nlog++ < 8) LOG("[nvn] ClearBuffer %llx size %llu value %#x\n", (unsigned long long)r->x[0], (unsigned long long)r->x[1], (uint32_t)r->x[2]);
            if (!r->x[0] || r->x[1] > (256ull << 20)) break;
            wait_why = "clear buffer";
            renderer_flush();
            uint32_t *d = (uint32_t *)(uintptr_t)r->x[0], v = (uint32_t)r->x[2];
            for (uint64_t i = 0; i < r->x[1] / 4; i++) d[i] = v;
            break;
        }
        case CMD_COPY_BUFFER_TO_BUFFER:
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            break;
        default: break;
        }
        p += r->size;
    }
}

void backend_execute_queue(uint64_t queue, uint64_t handle) {
    vk_backend_lock();
    bool upload_only = true;
    const unsigned debug_epoch = fe3h_debug_epoch();
    const uint64_t replay_begin = debug_epoch ? SDL_GetTicksNS() : 0;
    const uint64_t event = debug_epoch ? fe3h_debug_event_begin(DEBUG_EVENT_REPLAY, 0) : 0;
    PROF_T0();
    nvn_texture_pool_begin();
    exec_list(handle, 0, &upload_only);
    nvn_texture_pool_end();
    if (debug_epoch) {
        fe3h_debug_event_end(event);
        fe3h_debug_span(DEBUG_REPLAY, SDL_GetTicksNS() - replay_begin);
    }
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    if (!upload_only) q_sync_mark(queue);
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else if (!upload_only || pending_upload_bytes >= UPLOAD_BATCH_BYTES) renderer_submit();
    vk_backend_unlock();
}

void backend_execute(uint64_t handle) { backend_execute_queue(0, handle); }
