#include "debug_history.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

const char *const debug_wait_names[DEBUG_WAITS] = {
    "SyncWait", "Fence not yet submitted", "Submission ring slot", "Swapchain slot",
    "QueueFinish", "Flush", "Readback / copy", "Other timeline waits"
};
static const char *const kind_names[DEBUG_KINDS] = {
    "fresh", "repeat", "unjoined", "failed", "output_cap_skip", "no_present"
};
static const char *const phase_names[DEBUG_PHASES] = {
    "command_replay_wall", "queue_submit_api", "swapchain_acquire_path", "present_api", "output_cap_check"
};
static const char *const event_names[DEBUG_EVENT_KINDS] = {
    "gpu_wait", "shader_build", "graphics_pipeline", "compute_pipeline", "shader_wait",
    "upload_submit", "queue_submit", "swapchain_acquire", "present_api", "command_replay", "frame_pacer"
};

static bool known_present(DebugKind kind) {
    return kind == DEBUG_FRESH || kind == DEBUG_REPEAT || kind == DEBUG_UNJOINED;
}

uint64_t debug_history_add(DebugHistory *h, DebugFrame frame) {
    const bool first = !h->samples;
    const bool discontinuity = first || frame.offer <= h->last_offer || frame.stamp_ns <= h->last_stamp ||
                               frame.tick < h->last_tick || frame.swapchain != h->last_swapchain;
    if (discontinuity || !(frame.flags & DEBUG_GUEST) || (frame.flags & DEBUG_PAUSED)) {
        h->anchor_ns = h->fresh_anchor_ns = 0;
        frame.flags |= DEBUG_BOUNDARY;
    }
    if (!first && frame.tick >= h->last_tick) h->updates += frame.tick - h->last_tick;

    if (!(frame.flags & DEBUG_CALLED)) {
        frame.kind = frame.flags & DEBUG_LIMITED ? DEBUG_CAPPED : DEBUG_NO_PRESENT;
    } else if (!(frame.flags & DEBUG_SUCCESS)) {
        frame.kind = DEBUG_FAILED;
    } else if (!(frame.flags & DEBUG_GUEST)) {
        frame.kind = h->started ? DEBUG_REPEAT : DEBUG_UNJOINED;
    } else if (frame.flags & DEBUG_SURFACE_WRITE) {
        frame.kind = DEBUG_FRESH;
        h->started = true;
    } else if (frame.flags & DEBUG_REUSED_SURFACE) {
        frame.kind = DEBUG_REPEAT;
    } else if (!frame.consumed || frame.consumed > frame.tick || !frame.consume_ns ||
               frame.consume_ns > frame.stamp_ns || frame.consumed < h->last_consumed) {
        frame.kind = DEBUG_UNJOINED;
    } else if (frame.consumed == h->last_consumed) {
        frame.kind = DEBUG_REPEAT;
    } else if (!first && frame.draws > h->last_draws) {
        frame.kind = DEBUG_FRESH;
        h->last_consumed = frame.consumed;
        h->started = true;
    } else {
        frame.kind = DEBUG_UNJOINED;
    }

    if (h->started && (frame.flags & DEBUG_GUEST) && !(frame.flags & DEBUG_PAUSED) && known_present(frame.kind)) {
        if (h->anchor_ns) {
            frame.interval_ns = frame.stamp_ns - h->anchor_ns;
            h->graph[h->graph_count++ % DEBUG_GRAPH] = frame.interval_ns;
        }
        h->anchor_ns = frame.stamp_ns;
    }
    if (frame.kind == DEBUG_FRESH && (frame.flags & DEBUG_GUEST) && !(frame.flags & DEBUG_PAUSED)) {
        if (h->fresh_anchor_ns) {
            frame.fresh_interval_ns = frame.stamp_ns - h->fresh_anchor_ns;
            h->fresh_graph[h->fresh_count++ % DEBUG_GRAPH] = frame.fresh_interval_ns;
        }
        h->fresh_anchor_ns = frame.stamp_ns;
    }
    h->last_offer = frame.offer;
    h->last_tick = frame.tick;
    h->last_draws = frame.draws;
    h->last_stamp = frame.stamp_ns;
    h->last_swapchain = frame.swapchain;
    h->counts[frame.kind]++;
    h->frames[h->samples++ % DEBUG_HISTORY] = frame;
    return frame.fresh_interval_ns;
}

void debug_gpu_add(DebugHistory *h, uint64_t sequence, uint64_t offer) {
    if (!sequence || !offer) return;
    DebugGpu *gpu = &h->gpu[sequence % DEBUG_GPU];
    if (gpu->sequence) h->gpu_overwritten++;
    *gpu = (DebugGpu){.sequence = sequence, .offer = offer, .state = DEBUG_GPU_PENDING};
}

void debug_gpu_finish(DebugHistory *h, uint64_t sequence, uint64_t duration, bool valid) {
    DebugGpu *gpu = &h->gpu[sequence % DEBUG_GPU];
    if (!sequence || gpu->sequence != sequence || gpu->state != DEBUG_GPU_PENDING) {
        h->gpu_unmatched++;
        return;
    }
    gpu->state = valid ? DEBUG_GPU_RESOLVED : DEBUG_GPU_MISSING;
    gpu->duration_ns = valid ? duration : 0;
}

static int compare_u64(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static unsigned retained(uint64_t count, unsigned capacity) {
    return count < capacity ? (unsigned)count : capacity;
}

void debug_summarize(const DebugHistory *h, DebugSummary *s) {
    memset(s, 0, sizeof *s);
    memcpy(s->counts, h->counts, sizeof s->counts);
    s->updates = h->updates;
    s->intervals = retained(h->graph_count, DEBUG_GRAPH);
    uint64_t sorted[DEBUG_GRAPH];
    double sum = 0;
    for (unsigned i = 0; i < s->intervals; ++i) {
        const uint64_t ns = h->graph[(h->graph_count - s->intervals + i) % DEBUG_GRAPH];
        sorted[i] = ns;
        s->ms[i] = (float)(ns / 1e6);
        sum += (double)ns;
    }
    if (s->intervals) {
        qsort(sorted, s->intervals, sizeof *sorted, compare_u64);
        s->mean = sum / s->intervals / 1e6;
        s->p99 = sorted[(s->intervals * 99 + 99) / 100 - 1] / 1e6;
        s->worst = sorted[s->intervals - 1] / 1e6;
    }
    s->fresh_intervals = retained(h->fresh_count, DEBUG_GRAPH);
    sum = 0;
    for (unsigned i = 0; i < s->fresh_intervals; ++i) {
        const uint64_t ns = h->fresh_graph[(h->fresh_count - s->fresh_intervals + i) % DEBUG_GRAPH];
        sorted[i] = ns;
        s->fresh_ms[i] = (float)(ns / 1e6);
        sum += (double)ns;
    }
    if (s->fresh_intervals) {
        qsort(sorted, s->fresh_intervals, sizeof *sorted, compare_u64);
        s->fresh_mean = sum / s->fresh_intervals / 1e6;
        s->fresh_worst = sorted[s->fresh_intervals - 1] / 1e6;
        if (s->fresh_intervals >= 100) {
            const unsigned slow = (s->fresh_intervals + 99) / 100;
            double slow_sum = 0;
            for (unsigned i = s->fresh_intervals - slow; i < s->fresh_intervals; ++i)
                slow_sum += (double)sorted[i];
            if (slow_sum) s->fresh_one_percent_low = 1e9 * slow / slow_sum;
        }
    }
    if (!h->samples) return;
    const unsigned available = retained(h->samples, DEBUG_HISTORY);
    unsigned latest = 0;
    const DebugFrame *last = NULL;
    for (; latest < available; ++latest) {
        const DebugFrame *frame = &h->frames[(h->samples - 1 - latest) % DEBUG_HISTORY];
        if ((frame->flags & DEBUG_GUEST) && !(frame->flags & DEBUG_PAUSED)) {
            last = frame;
            break;
        }
    }
    if (!last) return;
    const DebugFrame *first = last;
    unsigned fresh = 0, presents = 0;
    bool have_rates = false;
    const uint64_t floor = last->stamp_ns > UINT64_C(1000000000) ? last->stamp_ns - UINT64_C(1000000000) : 0;
    for (unsigned i = latest; i < available; ++i) {
        const DebugFrame *frame = &h->frames[(h->samples - 1 - i) % DEBUG_HISTORY];
        if (frame->stamp_ns < floor || !(frame->flags & DEBUG_GUEST) || (frame->flags & DEBUG_PAUSED)) break;
        // Count rows strictly after the earliest anchor, matching the interval denominator.
        if (frame != last) {
            fresh += first->kind == DEBUG_FRESH;
            presents += known_present(first->kind);
            have_rates = true;
        }
        first = frame;
        if (frame->flags & DEBUG_BOUNDARY) break;
    }
    if (have_rates && first->stamp_ns < last->stamp_ns && first->tick <= last->tick) {
        const double seconds = (last->stamp_ns - first->stamp_ns) / 1e9;
        s->update_hz = (last->tick - first->tick) / seconds;
        s->present_hz = presents / seconds;
        s->fresh_hz = fresh / seconds;
    }
    s->latest_producer_ns = last->producer_wall_ns;
    s->latest_renderer_ns = last->renderer_wall_ns;
    memcpy(s->latest_spans, last->span, sizeof s->latest_spans);
    memcpy(s->latest_waits, last->wait, sizeof s->latest_waits);
    memcpy(s->latest_wait_counts, last->wait_count, sizeof s->latest_wait_counts);

    const DebugGpu *latest_gpu = NULL, *last_resolved_gpu = NULL;
    for (unsigned i = 0; i < DEBUG_GPU; ++i) {
        const DebugGpu *gpu = &h->gpu[i];
        if (!gpu->sequence || gpu->offer > last->offer || last->offer - gpu->offer > DEBUG_GRAPH) continue;
        if (!latest_gpu || gpu->sequence > latest_gpu->sequence) latest_gpu = gpu;
        if (gpu->state == DEBUG_GPU_RESOLVED && (!last_resolved_gpu || gpu->sequence > last_resolved_gpu->sequence))
            last_resolved_gpu = gpu;
    }
    if (last_resolved_gpu) latest_gpu = last_resolved_gpu;
    if (latest_gpu) {
        s->latest_gpu_ns = latest_gpu->duration_ns;
        s->gpu_state = latest_gpu->state;
    }
}

void debug_snapshot(const DebugHistory *h, unsigned epoch, uint64_t at, uint64_t end, DebugSnapshot *out) {
    out->epoch = epoch;
    out->requested_ns = at;
    out->begin_ns = at > DEBUG_REPORT_NS ? at - DEBUG_REPORT_NS : 0;
    out->end_ns = end;
    out->count = out->gpu_count = 0;
    out->gpu_overwritten = h->gpu_overwritten;
    out->gpu_unmatched = h->gpu_unmatched;
    const unsigned saved = retained(h->samples, DEBUG_HISTORY);
    out->overwritten = h->samples - saved;
    out->truncated = out->overwritten && h->frames[(h->samples - saved) % DEBUG_HISTORY].stamp_ns > out->begin_ns;
    for (unsigned i = 0; i < saved; ++i) {
        const DebugFrame *frame = &h->frames[(h->samples - saved + i) % DEBUG_HISTORY];
        if (frame->stamp_ns >= out->begin_ns && frame->stamp_ns <= end) out->frames[out->count++] = *frame;
    }
    if (!out->count) return;
    const uint64_t first = out->frames[0].offer, last = out->frames[out->count - 1].offer;
    for (unsigned i = 0; i < DEBUG_GPU; ++i) {
        const DebugGpu *entry = &h->gpu[i];
        if (entry->offer >= first && entry->offer <= last) out->gpu[out->gpu_count++] = *entry;
    }
}

void debug_summarize_snapshot(DebugSnapshot *snapshot) {
    DebugSummary *summary = &snapshot->summary;
    memset(summary, 0, sizeof *summary);
    if (!snapshot->count) return;
    const uint64_t first_tick = snapshot->frames[0].tick;
    const uint64_t last_tick = snapshot->frames[snapshot->count - 1].tick;
    if (last_tick >= first_tick) summary->updates = last_tick - first_tick;
    uint64_t intervals[DEBUG_HISTORY];
    double sum = 0;
    for (unsigned i = 0; i < snapshot->count; ++i) {
        const DebugFrame *frame = &snapshot->frames[i];
        ++summary->counts[frame->kind];
        if (!frame->interval_ns || frame->interval_ns > frame->stamp_ns - snapshot->begin_ns) continue;
        intervals[summary->intervals++] = frame->interval_ns;
        sum += (double)frame->interval_ns;
    }
    if (summary->intervals) {
        qsort(intervals, summary->intervals, sizeof *intervals, compare_u64);
        summary->mean = sum / summary->intervals / 1e6;
        summary->p99 = intervals[(summary->intervals * 99 + 99) / 100 - 1] / 1e6;
        summary->worst = intervals[summary->intervals - 1] / 1e6;
    }
}

static void json_label(FILE *file, const char *label) {
    fputc('"', file);
    for (const unsigned char *c = (const unsigned char *)label; *c; ++c) {
        if (*c == '"' || *c == '\\') fputc('\\', file);
        if (*c >= 32 && *c <= 126) fputc(*c, file);
    }
    fputc('"', file);
}

bool debug_write_json(FILE *file, const DebugSnapshot *s, const DebugSettings *settings,
                      const char *host_id, const char *game_id) {
    fprintf(file, "{\n\"schema\":3,\"host_build\":"); json_label(file, host_id);
    fputs(",\"game_lib\":", file); json_label(file, game_id);
    fputs(",\"scene\":", file);
    if (settings->scene[0]) json_label(file, settings->scene); else fputs("null", file);
    fprintf(file, ",\n\"clock\":\"monotonic nanoseconds (QPC-derived on Windows)\",\"game_update_source\":\"FE3H 1.2.0 primary-pad poll in the game loop\",\"marked_ns\":%" PRIu64
                  ",\"trigger\":\"%s\",\"trigger_fresh_gap_ns\":%" PRIu64
                  ",\"window_begin_ns\":%" PRIu64 ",\"window_end_ns\":%" PRIu64 ",\"marks_ignored\":%" PRIu64
                  ",\"epoch\":%u,\"capacity\":%u,\"window_ns\":%" PRIu64 ",\"overwritten_frames\":%" PRIu64
                  ",\"truncated_pre_trigger\":%s,\"gpu_slots_overwritten\":%" PRIu64 ",\"gpu_unmatched\":%" PRIu64
                  ",\n\"settings\":{\"frame_rate_setting\":%u,\"output_cap\":%u,\"internal_resolution\":%d,\"upscaler\":%d,\"upscaler_quality\":%d,"
                  "\"present_mode\":%d,\"anti_aliasing\":%d,\"output_width\":%d,\"output_height\":%d,"
                  "\"auto_hitch\":%s,\"hitch_threshold_ms\":%d,\"event_timeline\":%s,"
                  "\"keep_npcs\":%s,\"keep_vegetation\":%s,\"descriptor_arena\":%s},\n"
                  "\"cpu_running_time\":null,\"guest_limiter_wait\":null,\"totals\":{\"guest_updates\":%" PRIu64,
            s->requested_ns, s->trigger_gap_ns ? "automatic" : "manual", s->trigger_gap_ns,
            s->begin_ns, s->end_ns, s->marks_ignored,
            s->epoch, DEBUG_HISTORY, DEBUG_REPORT_NS, s->overwritten, s->truncated ? "true" : "false",
            s->gpu_overwritten, s->gpu_unmatched, settings->frame_rate, settings->output_cap, settings->internal_resolution, settings->upscaler,
            settings->upscaler_quality, settings->present_mode, settings->anti_aliasing, settings->output_width, settings->output_height,
            settings->auto_hitch ? "true" : "false", settings->hitch_threshold_ms, settings->event_timeline ? "true" : "false",
            settings->keep_npcs ? "true" : "false",
            settings->keep_vegetation ? "true" : "false", settings->descriptor_arena ? "true" : "false", s->summary.updates);
    for (unsigned k = 0; k < DEBUG_KINDS; ++k) fprintf(file, ",\"%s\":%" PRIu64, kind_names[k], s->summary.counts[k]);
    fprintf(file, "},\"cadence\":{\"intervals\":%u,\"mean_ms\":%.6f,\"p99_ms\":%.6f,\"worst_ms\":%.6f},\n\"frames\":[",
            s->summary.intervals, s->summary.mean, s->summary.p99, s->summary.worst);
    for (unsigned i = 0; i < s->count; ++i) {
        const DebugFrame *f = &s->frames[i];
        fprintf(file, "%s\n{\"offer\":%" PRIu64 ",\"stamp_ns\":%" PRIu64 ",\"guest_update\":%" PRIu64
                      ",\"consumed_update\":%" PRIu64 ",\"consume_ns\":%" PRIu64 ",\"draw_counter\":%" PRIu64
                      ",\"interval_ns\":%" PRIu64 ",\"fresh_interval_ns\":%" PRIu64 ",\"swapchain_generation\":%" PRIu64
                      ",\"flags\":%u,\"present_call_begin_ns\":",
                i ? "," : "", f->offer, f->stamp_ns, f->tick, f->consumed, f->consume_ns, f->draws, f->interval_ns,
                f->fresh_interval_ns, f->swapchain, f->flags);
        if (f->present_begin_ns) fprintf(file, "%" PRIu64, f->present_begin_ns); else fputs("null", file);
        fputs(",\"present_result\":", file);
        if (f->flags & DEBUG_CALLED) fprintf(file, "%d", f->result); else fputs("null", file);
        fprintf(file, ",\"game_timer_period_ns\":%" PRIu64 ",\"presenter_wall_ns\":%" PRIu64,
                f->producer_wall_ns, f->renderer_wall_ns);
        fprintf(file, ",\"kind\":\"%s\",\"spans_ns\":{", kind_names[f->kind]);
        for (unsigned p = 0; p < DEBUG_PHASES; ++p)
            fprintf(file, "%s\"%s\":%" PRIu64, p ? "," : "", phase_names[p], f->span[p]);
        fputs("},\"waits\":{", file);
        for (unsigned w = 0; w < DEBUG_WAITS; ++w)
            fprintf(file, "%s\"%s\":{\"ns\":%" PRIu64 ",\"calls\":%u}", w ? "," : "", debug_wait_names[w],
                    f->wait[w], f->wait_count[w]);
        fputs("}}", file);
    }
    fprintf(file, "\n],\"gpu_status\":\"%s\",\"gpu_submissions\":[", s->gpu_count ? "sampled" : "unavailable");
    for (unsigned i = 0; i < s->gpu_count; ++i) {
        const DebugGpu *g = &s->gpu[i];
        const char *state = g->state == DEBUG_GPU_PENDING ? "pending" : g->state == DEBUG_GPU_RESOLVED ? "resolved" : "missing";
        fprintf(file, "%s{\"sequence\":%" PRIu64 ",\"offer\":%" PRIu64 ",\"state\":\"%s\",\"duration_ns\":",
                i ? "," : "", g->sequence, g->offer, state);
        if (g->state == DEBUG_GPU_RESOLVED) fprintf(file, "%" PRIu64, g->duration_ns); else fputs("null", file);
        fputc('}', file);
    }
    fputc(']', file);
    fprintf(file, ",\n\"timeline\":{\"overwritten_events\":%" PRIu64 ",\"missed_event_operations\":%" PRIu64 ",\"events\":[",
            s->events_overwritten, s->events_missed);
    for (unsigned i = 0; i < s->event_count; ++i) {
        const DebugEvent *event = &s->events[i];
        fprintf(file, "%s\n{\"kind\":\"%s\",\"begin_ns\":%" PRIu64 ",\"end_ns\":", i ? "," : "",
                event_names[event->kind], event->begin_ns);
        if (event->end_ns) fprintf(file, "%" PRIu64, event->end_ns); else fputs("null", file);
        fprintf(file, ",\"thread\":%" PRIu64, event->thread);
        if (event->kind == DEBUG_EVENT_GPU_WAIT) {
            fputs(",\"wait\":", file);
            json_label(file, debug_wait_names[event->detail]);
        } else if (event->kind == DEBUG_EVENT_UPLOAD_SUBMIT) {
            fprintf(file, ",\"bytes\":%" PRIu64, event->detail);
        }
        fputc('}', file);
    }
    fputs("]}", file);
    fputs("\n}\n", file);
    return !ferror(file);
}

bool debug_write_summary(FILE *file, const DebugSnapshot *s, const DebugSettings *settings,
                         const char *host_id, const char *game_id) {
    fprintf(file, "FE3H hitch report\nHost %s | GameLib %s\n%s mark at %" PRIu64 " ns\n",
            host_id, game_id, s->trigger_gap_ns ? "Automatic" : "Manual", s->requested_ns);
    fprintf(file, "Window %.2f s before and %.2f s after the mark | %u offers | %u timeline events\n",
            (s->requested_ns - s->begin_ns) / 1e9, (s->end_ns - s->requested_ns) / 1e9, s->count, s->event_count);
    fprintf(file, "Output %dx%d | Frame-rate setting %u | Upscaler %d / quality %d | AA %d | Present setting %d\n",
            settings->output_width, settings->output_height, settings->frame_rate, settings->upscaler,
            settings->upscaler_quality, settings->anti_aliasing, settings->present_mode);
    if (s->trigger_gap_ns) fprintf(file, "Trigger fresh-frame gap %.2f ms | Threshold %d ms\n",
                                   s->trigger_gap_ns / 1e6, settings->hitch_threshold_ms);
    const DebugFrame *worst = NULL;
    for (unsigned i = 0; i < s->count; ++i) {
        const DebugFrame *frame = &s->frames[i];
        if (frame->fresh_interval_ns && (!worst || frame->fresh_interval_ns > worst->fresh_interval_ns)) worst = frame;
    }
    if (worst) {
        const uint64_t start = worst->stamp_ns - worst->fresh_interval_ns;
        fprintf(file, "Largest fresh-frame gap %.2f ms ending at offer %" PRIu64 "\n", worst->fresh_interval_ns / 1e6, worst->offer);
        unsigned counts[DEBUG_EVENT_KINDS] = {0}, open = 0;
        for (unsigned i = 0; i < s->event_count; ++i) {
            const DebugEvent *event = &s->events[i];
            if (event->begin_ns > worst->stamp_ns || (event->end_ns && event->end_ns < start)) continue;
            counts[event->kind]++;
            open += !event->end_ns;
        }
        fputs("Event intervals intersecting that gap, including overlaps\n", file);
        for (unsigned i = 0; i < DEBUG_EVENT_KINDS; ++i)
            if (counts[i]) fprintf(file, "  %s %u\n", event_names[i], counts[i]);
        if (open) fprintf(file, "  %u events with unknown end time\n", open);
    }
    fprintf(file, "Dropped-data counters (collection session totals) | Event overwrites %" PRIu64
                  " | Missed event operations %" PRIu64
                  " | GPU overwrites %" PRIu64 " | Unmatched GPU results %" PRIu64 " | Marks ignored %" PRIu64 "\n",
            s->events_overwritten, s->events_missed, s->gpu_overwritten, s->gpu_unmatched, s->marks_ignored);
    if (s->truncated) fputs("Frame ring wrapped inside the pre-trigger window.\n", file);
    return !ferror(file);
}
