#include "debug_history.h"
#include <assert.h>
#include <math.h>

static DebugHistory h;
static DebugSummary s;
static DebugSnapshot snapshot;
static void add(uint64_t i, uint64_t dt_ms, uint64_t consumed, unsigned flags) {
    debug_history_add(&h, (DebugFrame){.offer = i, .stamp_ns = dt_ms * 1000000,
        .tick = (i + 1) / 2, .consumed = consumed, .consume_ns = dt_ms * 1000000 - 1,
        .draws = (i + 1) / 2, .swapchain = 1, .flags = flags, .producer_wall_ns = 4000000,
        .renderer_wall_ns = 6000000});
}
int main(void) {
    const unsigned live = DEBUG_GUEST | DEBUG_CALLED | DEBUG_SUCCESS;
    for (uint64_t i = 1; i <= 220; ++i)
        add(i, i * 10, (i + 1) / 2, live);
    debug_summarize(&h, &s);
    assert(s.fresh_intervals == 108);
    assert(fabs(s.fresh_hz - 50) <= 0.51);
    assert(s.fresh_mean == 20 && s.fresh_worst == 20 && s.fresh_one_percent_low == 50);
    assert(s.latest_producer_ns == 4000000 && s.latest_renderer_ns == 6000000);
    add(221, 2210, 111, live | DEBUG_PAUSED);
    add(222, 4020, 111, live);
    add(223, 4030, 112, live);
    add(224, 4040, 112, live);
    add(225, 4058, 113, live);
    debug_summarize(&h, &s);
    assert(s.fresh_intervals == 109 && s.fresh_worst == 28);
    assert(fabs(s.fresh_one_percent_low - (2000.0 / 48.0)) < 0.01);

    debug_snapshot(&h, 1, 4020000000, 4040000000, &snapshot);
    debug_summarize_snapshot(&snapshot);
    uint64_t saved = 0;
    for (unsigned i = 0; i < DEBUG_KINDS; ++i) saved += snapshot.summary.counts[i];
    assert(saved == snapshot.count && snapshot.count == 223);
    assert(snapshot.frames[snapshot.count - 1].offer == 224 && snapshot.summary.updates == 111);
    assert(snapshot.summary.worst == 10);
}
