#include "fe3h_debug.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "hle.h"
#include "platform.h"
#include "../gamelib_target.h"
#include "../paths.h"
#include "../settings.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t request = PTHREAD_COND_INITIALIZER;
static atomic_uint current_epoch;
static atomic_int hotkey;
static atomic_bool gpu_enabled;
static atomic_int overlay_override = -1;
static unsigned epoch_number;
static _Atomic uint64_t phase_ns[DEBUG_PHASES], wait_ns[DEBUG_WAITS];
static atomic_uint wait_count[DEBUG_WAITS];
static DebugHistory history;
static DebugSettings recent_settings;
static unsigned auto_hitch_ms;
static uint64_t auto_ready_ns, marks_ignored;
static uint64_t tick_count, tick_stamp, tick_period;

static pthread_mutex_t timeline_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint timeline_epoch;
static _Atomic uint64_t timeline_missed;
static DebugEvent timeline[DEBUG_EVENTS];
static uint64_t timeline_count;

typedef enum { MARK_IDLE, MARK_COLLECTING, MARK_QUEUED, MARK_WRITING, MARK_WRITTEN, MARK_FAILED } MarkState;
static MarkState status;
static char report_status[1400];
static bool writer_started;
static DebugSnapshot snapshot;
static struct {
    unsigned epoch;
    uint64_t at, end, gap;
    DebugSettings settings;
} mark;

#ifndef FE3H_DEBUG_BUILD_ID
#define FE3H_DEBUG_BUILD_ID "unidentified"
#endif

static void snapshot_timeline(DebugSnapshot *out) {
    pthread_mutex_lock(&timeline_lock);
    const uint64_t oldest = timeline_count > DEBUG_EVENTS ? timeline_count - DEBUG_EVENTS : 0;
    out->events_overwritten = oldest;
    out->events_missed = atomic_load_explicit(&timeline_missed, memory_order_relaxed);
    out->event_count = 0;
    for (uint64_t i = oldest; i < timeline_count; ++i) {
        const DebugEvent *event = &timeline[i % DEBUG_EVENTS];
        if (event->epoch != out->epoch || event->begin_ns > out->end_ns ||
            (event->end_ns && event->end_ns < out->begin_ns)) continue;
        out->events[out->event_count++] = *event;
    }
    pthread_mutex_unlock(&timeline_lock);
}

static void seal_mark_locked(uint64_t end) {
    debug_snapshot(&history, mark.epoch, mark.at, end, &snapshot);
    snapshot.trigger_gap_ns = mark.gap;
    snapshot.marks_ignored = marks_ignored;
    status = MARK_QUEUED;
}

static void wait_for_mark_locked(void) {
    while (status != MARK_QUEUED) {
        if (status != MARK_COLLECTING) {
            pthread_cond_wait(&request, &lock);
            continue;
        }
        const uint64_t now = plat_now_ns();
        const uint64_t due = mark.end;
        if (now >= due) {
            seal_mark_locked(mark.end);
            return;
        }
        struct timespec deadline;
        timespec_get(&deadline, TIME_UTC);
        const uint64_t wait = due - now;
        deadline.tv_sec += (time_t)(wait / 1000000000);
        deadline.tv_nsec += (long)(wait % 1000000000);
        if (deadline.tv_nsec >= 1000000000) { ++deadline.tv_sec; deadline.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&request, &lock, &deadline);
    }
}

typedef bool (*ReportWriter)(FILE *, const DebugSnapshot *, const DebugSettings *,
                             const char *, const char *);

static bool write_report_file(const char *path, ReportWriter write, const DebugSettings *settings) {
    FILE *file = fopen(path, "wbx");
    if (!file) return SDL_SetError("%s", strerror(errno));
    const bool written = write(file, &snapshot, settings, FE3H_DEBUG_BUILD_ID, gamelib_target()->id);
    if (fclose(file) != 0) return SDL_SetError("%s", strerror(errno));
    return written || SDL_SetError("write failed");
}

static bool save_reports(const DebugSettings *settings, char *message, size_t size) {
    char folder[1152], path[1280], summary[1280];
    const int length = snprintf(folder, sizeof folder, "%s/debug-reports", rt_data_root());
    if (length < 0 || (size_t)length >= sizeof folder) {
        snprintf(message, size, "The user-data path is too long for a hitch report.");
        return false;
    }
    if (!SDL_CreateDirectory(folder)) {
        snprintf(message, size, "Could not create %s. %s", folder, SDL_GetError());
        return false;
    }
    snprintf(path, sizeof path, "%s/debug-hitch-%" PRIu64 ".json", folder, snapshot.requested_ns);
    snprintf(summary, sizeof summary, "%s/debug-hitch-%" PRIu64 ".txt", folder, snapshot.requested_ns);
    if (!write_report_file(path, debug_write_json, settings)) {
        snprintf(message, size, "Could not write %s. %s", path, SDL_GetError());
        return false;
    }
    if (!write_report_file(summary, debug_write_summary, settings)) {
        snprintf(message, size, "Could not write %s. %s", summary, SDL_GetError());
        return false;
    }
    snprintf(message, size, "Hitch report saved to %s", path);
    return true;
}

static void *write_reports(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&lock);
        wait_for_mark_locked();
        status = MARK_WRITING;
        const DebugSettings settings = mark.settings;
        pthread_mutex_unlock(&lock);

        debug_summarize_snapshot(&snapshot);
        snapshot_timeline(&snapshot);
        char message[sizeof report_status];
        const bool ok = save_reports(&settings, message, sizeof message);
        LOG("[debug] mark=%" PRIu64 " rows=%u saved=%d | %s\n",
            snapshot.requested_ns, snapshot.count, ok, message);

        pthread_mutex_lock(&lock);
        snprintf(report_status, sizeof report_status, "%s", message);
        status = ok ? MARK_WRITTEN : MARK_FAILED;
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

unsigned fe3h_debug_epoch(void) {
    return atomic_load_explicit(&current_epoch, memory_order_relaxed);
}

bool fe3h_debug_gpu_enabled(void) {
    return atomic_load_explicit(&gpu_enabled, memory_order_relaxed);
}

static void clear_history_locked(void) {
    if (status == MARK_COLLECTING) {
        const uint64_t now = plat_now_ns();
        seal_mark_locked(now < mark.end ? now : mark.end);
        pthread_cond_signal(&request);
    }
    memset(&history, 0, sizeof history);
    auto_ready_ns = 0;
    tick_count = tick_stamp = tick_period = 0;
    for (unsigned p = 0; p < DEBUG_PHASES; ++p) atomic_store(&phase_ns[p], 0);
    for (unsigned w = 0; w < DEBUG_WAITS; ++w) {
        atomic_store(&wait_ns[w], 0);
        atomic_store(&wait_count[w], 0);
    }
}

bool fe3h_debug_overlay_visible(void) {
    const int override = atomic_load_explicit(&overlay_override, memory_order_relaxed);
    return override < 0 ? g_debug_fresh_overlay : override != 0;
}

void fe3h_debug_reset_overlay_override(void) {
    atomic_store_explicit(&overlay_override, -1, memory_order_relaxed);
}

bool fe3h_debug_toggle_overlay_hotkey(void) {
    if (!fe3h_debug_epoch()) return false;
    atomic_store_explicit(&overlay_override, !fe3h_debug_overlay_visible(), memory_order_relaxed);
    fe3h_debug_configure();
    return true;
}

void fe3h_debug_configure(void) {
    const bool enabled = g_debug_enabled || g_debug_fresh_overlay ||
                         atomic_load_explicit(&overlay_override, memory_order_relaxed) >= 0;
    const int function_key = g_debug_hitch_key;
    int scancode = SDL_SCANCODE_F8;
    switch (function_key) {
    case 6: scancode = SDL_SCANCODE_F6; break;
    case 7: scancode = SDL_SCANCODE_F7; break;
    case 10: scancode = SDL_SCANCODE_F10; break;
    case 12: scancode = SDL_SCANCODE_F12; break;
    default: break;
    }
    atomic_store_explicit(&hotkey, scancode, memory_order_relaxed);
    pthread_mutex_lock(&lock);
    if (enabled != !!fe3h_debug_epoch()) {
        atomic_store(&current_epoch, 0);
        clear_history_locked();
        if (enabled) {
            if (!writer_started) {
                pthread_t writer;
                writer_started = !pthread_create(&writer, NULL, write_reports, NULL);
                if (writer_started) pthread_detach(writer);
            }
            atomic_store(&current_epoch, ++epoch_number);
        }
        LOG("[debug] collection=%d epoch=%u writer=%d mark_key=F%d\n", enabled, fe3h_debug_epoch(),
            writer_started, function_key);
    }
    const unsigned threshold = g_debug_auto_hitch ? (unsigned)g_debug_hitch_threshold : 0;
    auto_hitch_ms = threshold;
    atomic_store(&gpu_enabled, enabled && (g_debug_overlay_detailed || g_debug_event_timeline || threshold));
    atomic_store(&timeline_epoch, enabled && (g_debug_event_timeline || auto_hitch_ms) ? fe3h_debug_epoch() : 0);
    pthread_mutex_unlock(&lock);
}

RT_ON_RESET(fe3h_debug_reset) {
    if (!fe3h_debug_epoch()) return;
    pthread_mutex_lock(&lock);
    atomic_store(&current_epoch, 0);
    const bool events_active = atomic_exchange(&timeline_epoch, 0) != 0;
    clear_history_locked();
    atomic_store(&current_epoch, ++epoch_number);
    if (events_active) atomic_store(&timeline_epoch, epoch_number);
    pthread_mutex_unlock(&lock);
}

static uint64_t record_event(DebugEventKind kind, uint64_t begin, uint64_t end, uint64_t detail, unsigned epoch) {
    if (pthread_mutex_trylock(&timeline_lock)) {
        atomic_fetch_add_explicit(&timeline_missed, 1, memory_order_relaxed);
        return 0;
    }
    uint64_t token = 0;
    if (epoch == atomic_load_explicit(&timeline_epoch, memory_order_relaxed)) {
        static _Thread_local uint64_t thread;
        if (!thread) thread = SDL_GetCurrentThreadID();
        token = ++timeline_count;
        timeline[(token - 1) % DEBUG_EVENTS] = (DebugEvent){.sequence = token, .begin_ns = begin, .end_ns = end,
                                          .thread = thread, .detail = detail, .epoch = epoch, .kind = kind};
    }
    pthread_mutex_unlock(&timeline_lock);
    return token;
}

uint64_t fe3h_debug_event_begin(DebugEventKind kind, uint64_t detail) {
    const unsigned epoch = atomic_load_explicit(&timeline_epoch, memory_order_relaxed);
    return epoch ? record_event(kind, plat_now_ns(), 0, detail, epoch) : 0;
}

void fe3h_debug_event_end(uint64_t token) {
    if (!token) return;
    const uint64_t now = plat_now_ns();
    if (pthread_mutex_trylock(&timeline_lock)) {
        atomic_fetch_add_explicit(&timeline_missed, 1, memory_order_relaxed);
        return;
    }
    DebugEvent *event = &timeline[(token - 1) % DEBUG_EVENTS];
    if (event->sequence == token) event->end_ns = now;
    else atomic_fetch_add_explicit(&timeline_missed, 1, memory_order_relaxed);
    pthread_mutex_unlock(&timeline_lock);
}

void fe3h_debug_span(DebugPhase phase, uint64_t duration) {
    if (fe3h_debug_epoch()) atomic_fetch_add_explicit(&phase_ns[phase], duration, memory_order_relaxed);
}

void fe3h_debug_wait(const char *name, uint64_t duration) {
    if (!fe3h_debug_epoch()) return;
    DebugWait reason = DEBUG_WAIT_OTHER;
    if (!strcmp(name, "SyncWait")) reason = DEBUG_WAIT_SYNC;
    else if (!strcmp(name, "SyncWait (fence not submitted yet)")) reason = DEBUG_WAIT_FENCE_EARLY;
    else if (!strcmp(name, "ring slot")) reason = DEBUG_WAIT_SUBMIT_SLOT;
    else if (!strcmp(name, "swapchain slot")) reason = DEBUG_WAIT_IMAGE_SLOT;
    else if (!strcmp(name, "QueueFinish / sync all")) reason = DEBUG_WAIT_FINISH;
    else if (!strcmp(name, "flush")) reason = DEBUG_WAIT_FLUSH;
    else if (strstr(name, "copy") || strstr(name, "readback") || strstr(name, "capture")) reason = DEBUG_WAIT_READBACK;
    atomic_fetch_add_explicit(&wait_ns[reason], duration, memory_order_relaxed);
    atomic_fetch_add_explicit(&wait_count[reason], 1, memory_order_relaxed);
    const unsigned epoch = atomic_load_explicit(&timeline_epoch, memory_order_relaxed);
    if (epoch) {
        const uint64_t end = plat_now_ns();
        record_event(DEBUG_EVENT_GPU_WAIT, duration < end ? end - duration : 0, end, reason, epoch);
    }
}

unsigned fe3h_debug_gpu_submit(uint64_t sequence, uint64_t offer) {
    unsigned epoch = fe3h_debug_epoch();
    if (epoch) {
        pthread_mutex_lock(&lock);
        if (epoch == fe3h_debug_epoch()) debug_gpu_add(&history, sequence, offer);
        pthread_mutex_unlock(&lock);
    }
    return epoch;
}

void fe3h_debug_gpu_retire(unsigned epoch, uint64_t sequence, uint64_t duration, bool valid) {
    if (!epoch || epoch != fe3h_debug_epoch()) return;
    pthread_mutex_lock(&lock);
    if (epoch == fe3h_debug_epoch()) debug_gpu_finish(&history, sequence, duration, valid);
    pthread_mutex_unlock(&lock);
}

static void queue_mark_locked(unsigned epoch, uint64_t at, uint64_t gap) {
    if (status == MARK_COLLECTING || status == MARK_QUEUED || status == MARK_WRITING) {
        marks_ignored++;
        return;
    }
    mark.epoch = epoch;
    mark.at = at;
    mark.end = at + DEBUG_REPORT_POST_NS;
    mark.gap = gap;
    mark.settings = recent_settings;
    status = MARK_COLLECTING;
    pthread_cond_signal(&request);
}

void fe3h_debug_game_tick(void) {
    const unsigned epoch = fe3h_debug_epoch();
    if (!epoch) return;
    const uint64_t now = plat_now_ns();
    pthread_mutex_lock(&lock);
    if (epoch == fe3h_debug_epoch()) {
        if (tick_stamp && now > tick_stamp) tick_period = now - tick_stamp;
        tick_stamp = now;
        ++tick_count;
    }
    pthread_mutex_unlock(&lock);
}

void fe3h_debug_present(unsigned epoch, DebugFrame frame, const DebugSettings *settings) {
    if (!epoch || epoch != fe3h_debug_epoch()) return;
    pthread_mutex_lock(&lock);
    if (epoch == fe3h_debug_epoch()) {
        recent_settings = *settings;
        frame.tick = tick_count;
        if (tick_stamp && frame.stamp_ns >= tick_stamp && frame.stamp_ns - tick_stamp < UINT64_C(500000000))
            frame.producer_wall_ns = tick_period;
        for (unsigned p = 0; p < DEBUG_PHASES; ++p) frame.span[p] = atomic_exchange(&phase_ns[p], 0);
        for (unsigned w = 0; w < DEBUG_WAITS; ++w) {
            frame.wait[w] = atomic_exchange(&wait_ns[w], 0);
            frame.wait_count[w] = atomic_exchange(&wait_count[w], 0);
        }
        const uint64_t gap = debug_history_add(&history, frame);
        if (writer_started && auto_hitch_ms && gap >= (uint64_t)auto_hitch_ms * 1000000 && frame.stamp_ns >= auto_ready_ns) {
            auto_ready_ns = frame.stamp_ns + DEBUG_REPORT_NS + DEBUG_REPORT_POST_NS;
            queue_mark_locked(epoch, frame.stamp_ns, gap);
        }
    }
    pthread_mutex_unlock(&lock);
}

void fe3h_debug_mark(void) {
    if (!fe3h_debug_epoch()) return;
    pthread_mutex_lock(&lock);
    const unsigned epoch = fe3h_debug_epoch();
    if (writer_started && epoch && history.samples) queue_mark_locked(epoch, plat_now_ns(), 0);
    pthread_mutex_unlock(&lock);
}

bool fe3h_debug_hotkey(int scancode) {
    if (!fe3h_debug_epoch() || scancode != atomic_load(&hotkey)) return false;
    fe3h_debug_mark();
    return true;
}

const char *fe3h_debug_mark_status(void) {
    static _Thread_local char message[sizeof report_status];
    pthread_mutex_lock(&lock);
    const MarkState state = status;
    const bool writer = writer_started;
    if (state == MARK_WRITTEN || state == MARK_FAILED)
        snprintf(message, sizeof message, "%s", report_status);
    pthread_mutex_unlock(&lock);
    if (state == MARK_WRITTEN || state == MARK_FAILED) return message;
    if (!fe3h_debug_epoch()) return "Collection off";
    if (!writer) return "Writer unavailable";
    switch (state) {
    case MARK_COLLECTING: return "Collecting post-hitch events";
    case MARK_QUEUED: return "Hitch mark queued";
    case MARK_WRITING: return "Writing hitch report";
    default: return "Ready to mark";
    }
}

void fe3h_debug_summary(DebugSummary *summary) {
    pthread_mutex_lock(&lock);
    debug_summarize(&history, summary);
    pthread_mutex_unlock(&lock);
}
