/* Bounded, engine-independent frame accounting used by the F1 view and hitch writer. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { DEBUG_GRAPH = 300, DEBUG_HISTORY = 768, DEBUG_GPU = 1536, DEBUG_EVENTS = 32768 };
#define DEBUG_REPORT_NS UINT64_C(4000000000)
#define DEBUG_REPORT_POST_NS UINT64_C(1000000000)
#define DEBUG_HITCH_DEFAULT_MS 35
#define DEBUG_HITCH_MIN_MS 10
#define DEBUG_HITCH_MAX_MS 500

typedef enum {
    DEBUG_REPLAY, DEBUG_SUBMIT, DEBUG_ACQUIRE, DEBUG_PRESENT, DEBUG_CAP_CHECK, DEBUG_PHASES
} DebugPhase;
typedef enum {
    DEBUG_WAIT_SYNC, DEBUG_WAIT_FENCE_EARLY, DEBUG_WAIT_SUBMIT_SLOT, DEBUG_WAIT_IMAGE_SLOT,
    DEBUG_WAIT_FINISH, DEBUG_WAIT_FLUSH, DEBUG_WAIT_READBACK, DEBUG_WAIT_OTHER, DEBUG_WAITS
} DebugWait;

enum {
    DEBUG_CALLED = 1u, DEBUG_SUCCESS = 2u, DEBUG_GUEST = 4u, DEBUG_PAUSED = 8u,
    DEBUG_LIMITED = 16u, DEBUG_BOUNDARY = 32u,
    DEBUG_SURFACE_WRITE = 64u, DEBUG_REUSED_SURFACE = 128u,
};
typedef enum {
    DEBUG_FRESH, DEBUG_REPEAT, DEBUG_UNJOINED, DEBUG_FAILED, DEBUG_CAPPED, DEBUG_NO_PRESENT,
    DEBUG_KINDS
} DebugKind;
typedef enum { DEBUG_GPU_PENDING = 1, DEBUG_GPU_RESOLVED, DEBUG_GPU_MISSING } DebugGpuState;

typedef struct {
    uint64_t offer, stamp_ns, present_begin_ns, tick, consumed, consume_ns, draws, swapchain;
    uint64_t span[DEBUG_PHASES], wait[DEBUG_WAITS], producer_wall_ns, renderer_wall_ns;
    uint32_t wait_count[DEBUG_WAITS];
    int result;
    unsigned flags;
    DebugKind kind;
    uint64_t interval_ns, fresh_interval_ns;
} DebugFrame;

typedef enum {
    DEBUG_EVENT_GPU_WAIT, DEBUG_EVENT_SHADER_BUILD, DEBUG_EVENT_GRAPHICS_PIPELINE,
    DEBUG_EVENT_COMPUTE_PIPELINE, DEBUG_EVENT_SHADER_WAIT, DEBUG_EVENT_UPLOAD_SUBMIT,
    DEBUG_EVENT_QUEUE_SUBMIT, DEBUG_EVENT_ACQUIRE, DEBUG_EVENT_PRESENT, DEBUG_EVENT_REPLAY,
    DEBUG_EVENT_FRAME_PACER, DEBUG_EVENT_KINDS
} DebugEventKind;

typedef struct {
    uint64_t sequence, begin_ns, end_ns, thread, detail;
    unsigned epoch;
    DebugEventKind kind;
} DebugEvent;

typedef struct {
    uint64_t sequence, offer, duration_ns;
    DebugGpuState state;
} DebugGpu;

typedef struct {
    uint64_t counts[DEBUG_KINDS], updates;
    uint64_t samples, last_offer, last_tick, last_consumed, last_draws, last_stamp, last_swapchain;
    uint64_t anchor_ns, graph_count, gpu_overwritten, gpu_unmatched;
    bool started;
    uint64_t fresh_anchor_ns, fresh_count, fresh_graph[DEBUG_GRAPH];
    uint64_t graph[DEBUG_GRAPH];
    DebugFrame frames[DEBUG_HISTORY];
    DebugGpu gpu[DEBUG_GPU];
} DebugHistory;

typedef struct {
    float ms[DEBUG_GRAPH], fresh_ms[DEBUG_GRAPH];
    unsigned intervals;
    double mean, p99, worst;
    unsigned fresh_intervals;
    double fresh_mean, fresh_one_percent_low, fresh_worst;
    uint64_t counts[DEBUG_KINDS], updates;
    double update_hz, fresh_hz, present_hz;
    uint64_t latest_spans[DEBUG_PHASES], latest_waits[DEBUG_WAITS];
    uint32_t latest_wait_counts[DEBUG_WAITS];
    uint64_t latest_gpu_ns, latest_producer_ns, latest_renderer_ns;
    int gpu_state;
} DebugSummary;

typedef struct {
    unsigned epoch, count, gpu_count;
    uint64_t requested_ns, begin_ns, end_ns, trigger_gap_ns;
    uint64_t overwritten, gpu_overwritten, gpu_unmatched, marks_ignored;
    bool truncated;
    DebugSummary summary;
    DebugFrame frames[DEBUG_HISTORY];
    DebugGpu gpu[DEBUG_GPU];
    DebugEvent events[DEBUG_EVENTS];
    unsigned event_count;
    uint64_t events_overwritten, events_missed;
} DebugSnapshot;

typedef struct {
    unsigned frame_rate, output_cap;
    int internal_resolution, upscaler, upscaler_quality, present_mode, anti_aliasing, output_width, output_height;
    bool keep_npcs, keep_vegetation, descriptor_arena;
    bool auto_hitch, event_timeline;
    int hitch_threshold_ms;
    char scene[48];
} DebugSettings;

extern const char *const debug_wait_names[DEBUG_WAITS];
uint64_t debug_history_add(DebugHistory *history, DebugFrame frame);
void debug_gpu_add(DebugHistory *history, uint64_t sequence, uint64_t offer);
void debug_gpu_finish(DebugHistory *history, uint64_t sequence, uint64_t duration, bool valid);
void debug_summarize(const DebugHistory *history, DebugSummary *summary);
void debug_snapshot(const DebugHistory *history, unsigned epoch, uint64_t at, uint64_t end, DebugSnapshot *out);
void debug_summarize_snapshot(DebugSnapshot *snapshot);
bool debug_write_json(FILE *file, const DebugSnapshot *snapshot, const DebugSettings *settings,
                      const char *host_id, const char *game_id);
bool debug_write_summary(FILE *file, const DebugSnapshot *snapshot, const DebugSettings *settings,
                         const char *host_id, const char *game_id);

#ifdef __cplusplus
}
#endif
