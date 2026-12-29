// Frame pacing: the game's speed doesn't depend on the frame rate.
// The game advances its world each frame by its frame period (16.67 ms) times the swap interval its frame timer
// (f_700000c910) reads from the system object - normally 1. When a frame takes longer than a vsync (GPU-bound at
// 32:9, a hitch), the next frame starts a vsync later but still advanced only 16.67 ms: slow motion (30 fps = half
// speed). tools/patches.py FRAME_STEPS_SITE routes that read here: we return how many vsyncs really passed since
// the last frame, so the world advances by the time that passed. The game's own waiting is unaffected (it reads
// the interval nowhere else). Shared by the macOS and Windows builds.
// FINDING (2026-10-09): forcing 2 steps did NOT change Link's walking speed - gameplay is a true fixed step per
// frame; this timer feeds something else. Kept for research, off by default.
//   LARECOMP_FRAMEPACE=1     hand the timer the vsyncs elapsed (default: the game's own value)
//   LARECOMP_FRAME_STEPS_MAX maximum steps per frame (default 4: after a long stall the game doesn't jump ahead)
//   LARECOMP_FORCE_STEPS=<n> (test) always n
#include <math.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"

extern volatile uint64_t g_vsync_count;  // runtime/hle/vi.c
uint64_t g_frame_steps_late;             // (stats) frames that advanced more than one step

uint32_t rt_frame_steps(uint32_t interval) {
    static int on = -1, max_steps, forced;
    if (on < 0) {
        const char *e = ENV("LARECOMP_FRAMEPACE");
        on = e ? atoi(e) != 0 : 0;  // off by default: the world (Link's movement) doesn't use this step (tested)
        e = ENV("LARECOMP_FRAME_STEPS_MAX");
        max_steps = e ? atoi(e) : 4;
        if (max_steps < 1) max_steps = 1;
        e = ENV("LARECOMP_FORCE_STEPS");
        forced = e ? atoi(e) : 0;
    }
    static int ncall;
    if (ENV("LARECOMP_LOG_FRAMEPACE") && ncall++ % 120 == 0) LOG("[framepace] call %d interval %u vsync %llu\n", ncall, interval, (unsigned long long)g_vsync_count);
    if (forced > 0) return (uint32_t)forced;
    static uint64_t last;
    uint64_t now = __atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED);
    uint64_t steps = last ? now - last : 1;
    last = now;
    if (!on) return interval;
    if (steps < interval) steps = interval;  // (the game's own 30 fps mode: it waits that many vsyncs anyway)
    if (steps < 1) steps = 1;
    if (steps > (uint64_t)max_steps) steps = (uint64_t)max_steps;
    if (steps > 1) g_frame_steps_late++;
    return (uint32_t)steps;
}

// ---- the game's frame limiter: sleep instead of spinning
// The main loop's limiter (f_70005be430) waits for its frame time by calling nn::os::YieldThread and re-reading
// GetSystemTick until (now - last) * 10^7 / freq reaches its target (x23, in 100 ns units: 166666 for 60 fps).
// Here a yield is a sched_yield syscall: the game thread spun millions of times a second, a core always at 100%,
// and the pacer (vulkan/exec.c vk_pace_frame) counted the spin as busy time. From that one call site, the yield
// sleeps until just before the deadline instead (counted as blocked); the loop's own last checks stay as they were.
// Every other YieldThread caller gets the guest's own. LARECOMP_LIMITER_SPIN=1: the game's spin, as before.
#include "../platform.h"

#define LIMITER_YIELD_LR 0x70005be4c4ull  // return address of the limiter loop's YieldThread call
#define SDK_YIELD_THREAD 0x700431bb30ull  // the guest's nn::os::YieldThread
#define LIMITER_MARGIN_NS 250000ull       // wake this early, then the game's own yields (sleep wake-up latency)
extern __thread uint64_t g_blocked_ns;    // kernel.c
uint64_t g_limiter_sleep_ns;              // (stats) time the limiter slept

static bool guest_ptr_ok(uint64_t p) { return p >= 0x7000000000ull && p < 0x7800000000ull && !(p & 7); }

HLE_FUNC("_ZN2nn2os11YieldThreadEv", os_yield_thread) {
    static int spin = -1;
    if (spin < 0) spin = ENV("LARECOMP_LIMITER_SPIN") && atoi(ENV("LARECOMP_LIMITER_SPIN"));
    if (c->x[30] == LIMITER_YIELD_LR && !spin && guest_ptr_ok(c->x[19]) && guest_ptr_ok(c->x[22])) {
        uint64_t last = *(volatile uint64_t *)(uintptr_t)c->x[19], freq = *(volatile uint64_t *)(uintptr_t)c->x[22];
        uint64_t target = c->x[23];  // 100 ns units
        if (freq && target && target < 10000000ull) {  // (under a second: a sane frame time)
            uint64_t deadline = last + (uint64_t)(((unsigned __int128)target * freq + 9999999u) / 10000000u);
            uint64_t now = rt_ticks();
            if (deadline > now) {
                uint64_t wait_ns = (uint64_t)((unsigned __int128)(deadline - now) * 1000000000u / freq);
                if (wait_ns > LIMITER_MARGIN_NS) {
                    uint64_t t0 = plat_now_ns();
                    plat_sleep_until_ns(t0 + wait_ns - LIMITER_MARGIN_NS);
                    uint64_t slept = plat_now_ns() - t0;
                    g_blocked_ns += slept;
                    g_limiter_sleep_ns += slept;
                    return;
                }
            }
        }
    }
    c->pc = SDK_YIELD_THREAD;
    rt_dispatch(c);
}

// FE3H 1.2.0 high-rate clock. The default and native modes keep the guest's period and deltas.
#define FE3H_STOCK_PERIOD_100NS 166833ull
#define FE3H_STOCK_PERIOD_NS (100 * FE3H_STOCK_PERIOD_100NS)
#define FE3H_LOADING_SCREEN_VTABLE 0x7001a35720ull

enum { SCREEN_UNVERIFIED, SCREEN_OPENING, SCREEN_GAMEPLAY };
static _Atomic unsigned screen_phase;
static _Atomic bool loading_draw_recorded, loading_visible;
static _Thread_local int limiter_rate = 60, step_rate = 60;
static _Atomic int active_high_rate = -1;
static _Thread_local uint64_t last_step_ns, field_tick_remainder_ns;
static _Thread_local uint64_t field_authored_tick;
static _Thread_local bool field_tick_due;
static _Thread_local float step_scale = 1.0f;
// The step is sampled as the update begins, because the battle manager moves actors before the field update runs.
// The field update then commits that same sample, with its authored tick.
static _Thread_local uint64_t step_sample_ns;
static _Thread_local bool field_updated;
static _Thread_local float field_step_scale = 1.0f;
// Stick-driven cameras and cursors also run where no field update does, so their step spans whole game updates.
static _Thread_local struct {
    uint64_t begin_ns;
    double remainder;
    float scale;
    uint32_t ticks;
    int rate;
} control_clock = {.scale = 1.0f, .ticks = 1, .rate = -1};

static _Thread_local struct {
    double remainder;
    uint64_t authored_tick;
    uint32_t ticks, layout_step, pad_ticks;
    int rate;
    bool updating;
} ui_clock = {.ticks = 1, .layout_step = 0x3f800000u, .pad_ticks = 1, .rate = -1};

static bool high_rate(int rate) { return rate > 60; }

static bool fe3h_in_native_screen(void) {
    return atomic_load_explicit(&screen_phase, memory_order_relaxed) == SCREEN_OPENING ||
           atomic_load_explicit(&loading_visible, memory_order_relaxed);
}

bool rt_fe3h_uses_native_screen_rate(void) {
    return high_rate(settings_game_frame_rate()) && fe3h_in_native_screen();
}

static int fe3h_clock_rate(void) {
    const int selected_rate = settings_game_frame_rate();
    return high_rate(selected_rate) && fe3h_in_native_screen() ? 30 : selected_rate;
}

void rt_fe3h_loading_draw(void) {
    atomic_store_explicit(&loading_draw_recorded, true, memory_order_relaxed);
}

void rt_fe3h_present_screen(void) {
    // The loader object survives the transition. Count the original overlay draw
    // for each window submission so completed loads release the presentation cap.
    const bool visible = atomic_exchange_explicit(&loading_draw_recorded, false, memory_order_relaxed);
    if (visible != atomic_load_explicit(&loading_visible, memory_order_relaxed))
        atomic_store_explicit(&loading_visible, visible, memory_order_relaxed);
}

RT_ON_RESET(fe3h_screen_rate_reset) {
    atomic_store_explicit(&screen_phase, SCREEN_UNVERIFIED, memory_order_relaxed);
    atomic_store_explicit(&loading_draw_recorded, false, memory_order_relaxed);
    atomic_store_explicit(&loading_visible, false, memory_order_relaxed);
    atomic_store_explicit(&active_high_rate, -1, memory_order_relaxed);
}

int rt_fe3h_active_high_rate(void) {
    int rate = atomic_load_explicit(&active_high_rate, memory_order_relaxed);
    return rate == fe3h_clock_rate() ? rate : -1;
}

// The frame rate presented on the current screen, for dynamic resolution's frame-time targets (nvn/output_scale.c):
// 30 or 60 as selected. With 90 / 120 selected: that rate while its timing is active, 30 on the title and loading
// screens (presented at the native interval), otherwise 60 (the game's normal speed).
int rt_fe3h_presented_frame_rate(void) {
    const int selected = settings_frame_rate();
    if (!high_rate(selected)) return selected == 30 ? 30 : 60;
    if (rt_fe3h_uses_native_screen_rate()) return 30;
    const int active = rt_fe3h_active_high_rate();
    return active > 0 ? active : 60;
}

static bool fe3h_field_clock_active(void) {
    const int rate = rt_fe3h_active_high_rate();
    return rate >= 0 && rate == step_rate && last_step_ns != 0;
}

typedef struct {
    uint64_t owner;
    uint64_t deadline;
    int rate;
} Fe3hNativeClock;

static bool fe3h_step_due(Fe3hNativeClock *clock, uint64_t owner, uint64_t margin) {
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0) {
        clock->deadline = 0;
        return true;
    }

    const uint64_t now = plat_now_ns();
    if (!clock->deadline || clock->owner != owner || clock->rate != rate ||
        (now > clock->deadline && now - clock->deadline > FE3H_STOCK_PERIOD_NS * 4)) {
        clock->owner = owner;
        clock->rate = rate;
        clock->deadline = now;
    }
    if (now + margin < clock->deadline) return false;
    clock->deadline += FE3H_STOCK_PERIOD_NS;
    return true;
}

static bool fe3h_native_step_due(Fe3hNativeClock *clock, uint64_t owner) {
    return fe3h_step_due(clock, owner, 0);
}

typedef struct {
    Fe3hNativeClock clock;
    uint32_t value;
} Fe3hNativeCounter;

static uint32_t fe3h_counter_tick(Fe3hNativeCounter *counter, uint64_t owner, uint32_t value) {
    if (counter->value != value) counter->clock.deadline = 0;
    counter->value = value + fe3h_native_step_due(&counter->clock, owner);
    return counter->value;
}

#define FE3H_FINISH_CONFIRM_VTABLE 0x7001a42ec8ull
#define FE3H_FIELD_EXIT_VTABLE 0x70019fc7b0ull
#define FE3H_CALENDAR_TRANSITION_VTABLE 0x70019fd888ull
#define FE3H_CALENDAR_DATE_PANEL_VTABLE 0x7001a03780ull

static _Thread_local struct {
    Fe3hNativeClock close, fade, field;
    uint64_t panel, last_poll, previous_buttons_poll, buttons_due;
    uint32_t state, pending_buttons;
} finish_exploring;
static _Thread_local Fe3hNativeClock calendar_entry, calendar_day, calendar_panel;
static _Thread_local bool calendar_day_ready;
static _Thread_local struct {
    uint64_t pane, clip, last_tick;
} calendar_date_pane;
static _Thread_local Fe3hNativeClock title_entry_clock, overlay_clock;
static _Thread_local bool overlay_closes_field;

void rt_fe3h_finish_exploring_poll(const Cpu *c) {
    if (c->x[30] != 0x70001f6ed0ull) return;
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0) {
        finish_exploring.last_poll = 0;
        return;
    }
    const uint64_t panel = c->x[9] + 0xe00;
    const uint64_t now = plat_now_ns();
    if (finish_exploring.panel != panel || finish_exploring.close.rate != rate ||
        now - finish_exploring.last_poll > 4 * FE3H_STOCK_PERIOD_NS) {
        memset(&finish_exploring, 0, sizeof finish_exploring);
        finish_exploring.panel = panel;
        finish_exploring.close.rate = rate;
        finish_exploring.state = UINT32_MAX;
    }
    finish_exploring.last_poll = now;
    const uint32_t state = LD32(panel + 0x38);
    if (state == 5 && finish_exploring.state == 4 && LD64(panel) == FE3H_FINISH_CONFIRM_VTABLE &&
        LD8(panel + 0xb08)) {
        // The prompt reports Yes on its next poll. The field controller runs on the update after that poll.
        const uint64_t next = finish_exploring.close.deadline;
        const uint64_t report = finish_exploring.close.rate == rate && next > now &&
                                next - now <= FE3H_STOCK_PERIOD_NS ? next : now;
        finish_exploring.field = (Fe3hNativeClock){0, report + FE3H_STOCK_PERIOD_NS, rate};
    }
    finish_exploring.state = state;
}

uint32_t rt_fe3h_finish_exploring_buttons(const Cpu *c) {
    const uint32_t buttons = c->x[23];
    const uint64_t panel = c->x[19];
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0 || panel != finish_exploring.panel || LD64(panel) != FE3H_FINISH_CONFIRM_VTABLE ||
        LD32(panel + 0x38) != 2) return buttons;
    const uint64_t now = plat_now_ns();
    if (now - finish_exploring.last_poll > 2 * FE3H_STOCK_PERIOD_NS) return buttons;
    const uint32_t mask = (uint32_t)c->x[9] | LD32(c->x[8] + 0x1ac);
    const uint64_t previous = finish_exploring.previous_buttons_poll;
    finish_exploring.previous_buttons_poll = now;
    // The dialog reads the previous pad snapshot. Preserve that tick and latch short edges.
    if ((buttons & mask) && !finish_exploring.pending_buttons) {
        finish_exploring.pending_buttons = buttons & mask;
        finish_exploring.buttons_due = previous ? previous + FE3H_STOCK_PERIOD_NS : now;
    }
    if (!finish_exploring.pending_buttons || now < finish_exploring.buttons_due) return buttons & ~mask;
    const uint32_t accepted = finish_exploring.pending_buttons;
    finish_exploring.pending_buttons = 0;
    finish_exploring.close = (Fe3hNativeClock){panel, now + FE3H_STOCK_PERIOD_NS, rate};
    return (buttons & ~mask) | accepted;
}

bool rt_fe3h_finish_exploring_close_due(uint64_t panel) {
    if (panel != finish_exploring.panel || LD64(panel) != FE3H_FINISH_CONFIRM_VTABLE ||
        plat_now_ns() - finish_exploring.last_poll > 2 * FE3H_STOCK_PERIOD_NS) return true;
    const uint32_t state = LD32(panel + 0x38);
    if (state != 3 && state != 4) {
        finish_exploring.fade = (Fe3hNativeClock){0};
        return true;
    }
    const bool due = fe3h_native_step_due(&finish_exploring.close, panel);
    if (due && state == 3 && finish_exploring.close.deadline) {
        // The close dispatch arms the inner animation. Its first increment belongs to the following update.
        finish_exploring.fade = (Fe3hNativeClock){panel + 0xb10, finish_exploring.close.deadline,
                                                finish_exploring.close.rate};
    }
    return due;
}

bool rt_fe3h_finish_exploring_field_due(uint64_t owner) {
    Fe3hNativeClock *field = &finish_exploring.field;
    if (!field->deadline || LD64(owner) != FE3H_FIELD_EXIT_VTABLE ||
        (field->owner && field->owner != owner)) return true;
    const uint32_t state = LD32(owner + 8);
    if (state > 3 || (!field->owner &&
        (state > 1 || plat_now_ns() - finish_exploring.last_poll > 6 * FE3H_STOCK_PERIOD_NS))) {
        *field = (Fe3hNativeClock){0};
        return true;
    }
    field->owner = owner;
    if (!fe3h_native_step_due(field, owner)) return false;
    if (state == 3) {
        // The original dispatch starts the Calendar on the same sequence of native ticks.
        calendar_entry = (Fe3hNativeClock){0, field->deadline, field->rate};
        calendar_day = (Fe3hNativeClock){0};
        calendar_panel = (Fe3hNativeClock){0};
        calendar_day_ready = false;
        calendar_date_pane.pane = 0;
        *field = (Fe3hNativeClock){0};
    }
    return true;
}

static bool is_calendar_transition(uint64_t owner) {
    return LD64(owner) == FE3H_CALENDAR_TRANSITION_VTABLE && LD32(owner + 0x0c) == 8;
}

bool rt_fe3h_calendar_dispatch_due(uint64_t owner) {
    if (!is_calendar_transition(owner)) return true;
    const uint32_t state = LD32(owner + 8);
    if (calendar_entry.deadline && (!calendar_entry.owner || calendar_entry.owner == owner)) {
        if (state == 27 || state == 28 || state == 17) {
            calendar_entry.owner = owner;
            return fe3h_native_step_due(&calendar_entry, owner);
        }
        calendar_entry = (Fe3hNativeClock){0};
    }
    if (state == 18 && calendar_panel.owner && calendar_panel.deadline &&
        calendar_panel.rate == rt_fe3h_active_high_rate()) {
        const uint64_t calendar = LD64(LD64(0x7001aa9570ull));
        const uint64_t date = calendar + (LD8(owner + 0x30) ? 0x76ac8ull : 0x73698ull);
        if (calendar_panel.owner == date && !calendar_day_ready) return false;
    }
    if (calendar_day.owner != owner || !calendar_day.deadline) return true;
    // State 7 publishes the notice request. Initialize it on the next native Calendar update.
    if (state == 12 && !fe3h_native_step_due(&calendar_day, owner)) return false;
    // Leave the remaining modal and widget readiness polls on their original paths.
    if (state >= 18 || state == 12) {
        calendar_day = (Fe3hNativeClock){0};
        return true;
    }
    return fe3h_native_step_due(&calendar_day, owner);
}

void rt_fe3h_calendar_day_begin(uint64_t owner) {
    const int rate = rt_fe3h_active_high_rate();
    if (rate >= 0 && is_calendar_transition(owner))
        calendar_day = (Fe3hNativeClock){owner, plat_now_ns() + FE3H_STOCK_PERIOD_NS, rate};
}

void rt_fe3h_calendar_panel_begin(const Cpu *c) {
    if (c->x[30] != 0x700025a90cull) return;
    calendar_day_ready = false;
    if (c->x[0] != calendar_panel.owner) {
        calendar_panel = (Fe3hNativeClock){.owner = c->x[0]};
        calendar_date_pane.pane = 0;
    }
}

bool rt_fe3h_calendar_panel_due(uint64_t panel) {
    if (panel != calendar_panel.owner) {
        if (!calendar_entry.owner || !calendar_entry.deadline ||
            plat_now_ns() > calendar_entry.deadline + 4 * FE3H_STOCK_PERIOD_NS ||
            LD64(panel) != FE3H_CALENDAR_DATE_PANEL_VTABLE) return true;
        calendar_panel = (Fe3hNativeClock){panel, calendar_entry.deadline - FE3H_STOCK_PERIOD_NS,
                                          calendar_entry.rate};
    }
    const bool due = fe3h_native_step_due(&calendar_panel, panel);
    const uint32_t state = LD32(panel + 0x31d0);
    // The day dispatcher reads the previous native panel update. Keep both
    // readiness conditions on that snapshot even if a high-rate poll happens
    // on either side of the date callback.
    if (due)
        calendar_day_ready = state == 5 && LD32(panel + 0x31e0) >= 121;
    if (!calendar_panel.deadline || state > 1) {
        calendar_date_pane.pane = 0;
        return due;
    }
    const uint64_t child = LD64(panel + 0x3268);
    const uint64_t pane = child && !LD8(child + 0x208)
        ? LD64(child + 0xc0 + (LD8(panel + 0x3270) ? 0 : 8)) : 0;
    if (pane != calendar_date_pane.pane) {
        // The pane may already be advancing when the original panel enters its readiness check.
        calendar_date_pane.pane = pane;
        calendar_date_pane.clip = 0;
        calendar_date_pane.last_tick = calendar_panel.deadline;
    }
    return due;
}

void rt_fe3h_calendar_pane_track(const Cpu *c) {
    const uint64_t clip = c->x[9];
    if (!calendar_date_pane.pane || c->x[20] != calendar_date_pane.pane || !clip) return;
    const uint64_t vtable = LD64(clip);
    if (guest_ptr_ok(vtable) && LD64(vtable + 0x18) == 0x70007e6b40ull)
        calendar_date_pane.clip = clip;
}

void rt_fe3h_title_enter(void) {
    atomic_store_explicit(&screen_phase, SCREEN_OPENING, memory_order_relaxed);
}

void rt_fe3h_title_begin_entry(uint64_t owner) {
    rt_fe3h_title_enter();
    const int rate = rt_fe3h_active_high_rate();
    title_entry_clock = (Fe3hNativeClock){.owner = owner, .rate = rate};
    if (rate >= 0) title_entry_clock.deadline = plat_now_ns() + FE3H_STOCK_PERIOD_NS;
}

bool rt_fe3h_title_entry_due(uint64_t owner) {
    return fe3h_step_due(&title_entry_clock, owner, LIMITER_MARGIN_NS);
}

void rt_fe3h_overlay_begin(const Cpu *c) {
    const uint64_t fade = c->x[0], caller = c->x[30];
    const bool half_second = (uint32_t)c->v[0] == 0x3f000000u;
    const bool closes_field = half_second && caller == 0x70001d7380ull &&
                              LD64(c->x[29] + 8) == 0x7000217e68ull;
    const bool opens_calendar = half_second && caller == 0x700025b34cull;
    if (caller != 0x70005243f8ull && !closes_field && !opens_calendar) {
        if (overlay_clock.owner == fade) overlay_clock = (Fe3hNativeClock){0};
        return;
    }
    const int rate = rt_fe3h_active_high_rate();
    const Fe3hNativeClock *field = &finish_exploring.field;
    overlay_closes_field = closes_field && rate >= 0 && field->rate == rate && field->owner && field->deadline;
    // The overlay takes its first step on the update that arms it.
    const uint64_t first_tick = overlay_closes_field ? field->deadline - FE3H_STOCK_PERIOD_NS : plat_now_ns();
    overlay_clock = (Fe3hNativeClock){fade, first_tick, rate};
}

uint32_t rt_fe3h_overlay_tick(uint64_t fade, uint32_t remaining, uint32_t original) {
    if (overlay_clock.owner != fade || !remaining) return original;
    uint32_t step = original;
    if (original == 1 && overlay_clock.rate == rt_fe3h_active_high_rate() && overlay_clock.rate >= 0)
        step = fe3h_step_due(&overlay_clock, fade, LIMITER_MARGIN_NS);
    if (step >= remaining) {
        Fe3hNativeClock *field = &finish_exploring.field;
        if (overlay_closes_field && field->owner && field->rate == overlay_clock.rate)
            field->deadline = overlay_clock.deadline;
        overlay_clock = (Fe3hNativeClock){0};
        overlay_closes_field = false;
    }
    return step;
}

uint32_t rt_fe3h_title_idle_tick(uint64_t owner, uint32_t value) {
    static _Thread_local Fe3hNativeCounter counter;
    return fe3h_counter_tick(&counter, owner, value);
}

static _Thread_local Fe3hNativeClock title_entry_after_confirm, notice_open, notice_fade;
static _Thread_local Fe3hNativeClock battle_portrait_fade;
#define FE3H_BATTLE_MANAGER 0x7001abf0c0ull
#define FE3H_BATTLE_PHASE (FE3H_BATTLE_MANAGER + 0x3cc0)
#define FE3H_BATTLE_CAMERA (FE3H_BATTLE_MANAGER + 0x630)

typedef struct {
    uint64_t state;
    uint64_t camera_tick;
    uint64_t cleanup_tick;
    uint64_t phase_handler;
    uint64_t phase_tick;
} Fe3hBattleReturn;

static _Thread_local Fe3hBattleReturn battle_return;
static _Thread_local struct {
    Fe3hNativeClock clock;
    uint64_t previous_poll;
    uint32_t pending;
} title_buttons;

uint32_t rt_fe3h_title_confirm_buttons(uint64_t title, uint32_t buttons) {
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0 || LD8(title + 0x148)) {
        title_buttons.previous_poll = 0;
        title_buttons.pending = 0;
        return buttons;
    }

    const uint64_t now = plat_now_ns();
    if (title_buttons.clock.owner != title || title_buttons.clock.rate != rate ||
        now - title_buttons.previous_poll > 2 * FE3H_STOCK_PERIOD_NS) {
        title_buttons.clock = (Fe3hNativeClock){.owner = title, .rate = rate};
        title_buttons.previous_poll = 0;
        title_buttons.pending = 0;
    }
    // The title sees the pad snapshot taken in the previous update. Preserve
    // its accepted edge while waiting for the next native update.
    if (buttons && !title_buttons.pending) {
        title_buttons.pending = buttons;
        title_buttons.clock.deadline = title_buttons.previous_poll + FE3H_STOCK_PERIOD_NS;
    }
    title_buttons.previous_poll = now;
    if (now < title_buttons.clock.deadline) return 0;
    const uint32_t accepted = title_buttons.pending;
    title_buttons.pending = 0;
    return accepted;
}

void rt_fe3h_title_confirm(uint64_t title) {
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0) {
        title_entry_after_confirm.deadline = 0;
        return;
    }
    const uint64_t accepted = plat_now_ns();
    // The title's input update prepares the menu. The notice is polled on
    // the following native update.
    title_entry_after_confirm = (Fe3hNativeClock){title, accepted + FE3H_STOCK_PERIOD_NS, rate};
}

bool rt_fe3h_title_menu_due(uint64_t title) {
    if (title != title_entry_after_confirm.owner || !title_entry_after_confirm.deadline) return true;
    const int rate = rt_fe3h_active_high_rate();
    if (rate >= 0 && rate == title_entry_after_confirm.rate &&
        plat_now_ns() < title_entry_after_confirm.deadline) return false;
    title_entry_after_confirm.deadline = 0;
    return true;
}

void rt_fe3h_title_notice_start(const Cpu *c) {
    notice_open = (Fe3hNativeClock){0};
    notice_fade = (Fe3hNativeClock){0};
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0 || LD64(c->sp + 0x38) != 0x70005ea770ull) return;
    // The title and the Calendar birthday notice use the same opening states and inner fade.
    const bool calendar_birthday = LD64(c->sp + 0x68) == 0x7000259784ull;
    if (!calendar_birthday && LD64(c->sp + 0x88) != 0x7000522108ull) return;

    const uint64_t opened = plat_now_ns();
    const uint64_t notice = c->x[8] + 0x120;
    // The owner initializes the fade on one update. The child first advances it
    // on the following update, before the owner can observe its completion.
    notice_open = (Fe3hNativeClock){notice, opened, rate};
    notice_fade = (Fe3hNativeClock){notice + 0x558, opened + FE3H_STOCK_PERIOD_NS, rate};
}

bool rt_fe3h_title_notice_due(uint64_t owner) {
    if (owner != notice_open.owner || LD64(owner) != 0x7001a42b98ull ||
        LD32(owner + 0x38) > 1)
        return true;
    return fe3h_native_step_due(&notice_open, owner);
}

static bool fe3h_battle_dialogue_portrait(uint64_t owner) {
    const uint32_t director = LD32(FE3H_BATTLE_MANAGER + 0xfcc);
    if (LD32(FE3H_BATTLE_PHASE) != 9 || (director != 5 && director != 9)) return false;

    const uint64_t dialogue = LD64(LD64(0x7001ab0250ull)) + 0x1a28;
    if (owner != dialogue + 0x710 || !LD8(dialogue + 0x21)) return false;
    const uint64_t vtable = LD64(dialogue);
    return guest_ptr_ok(vtable) && LD64(vtable + 0x40) == 0x700049eb50ull;
}

void rt_fe3h_battle_portrait_fade_begin(uint64_t owner) {
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0 || !fe3h_battle_dialogue_portrait(owner)) return;

    // The original dialogue arms the opening or closing fade at age zero.
    // Its child gets the first advance on the following native update.
    battle_portrait_fade = (Fe3hNativeClock){owner, plat_now_ns() + FE3H_STOCK_PERIOD_NS, rate};
}

uint32_t rt_fe3h_ui_elapsed_ticks(void);

uint32_t rt_fe3h_title_fade_step(uint64_t owner, uint32_t original) {
    if (original != 1) return original;

    // Finish Exploring uses the same fade primitive inside its own confirmation panel.
    const uint64_t panel = finish_exploring.panel;
    if (finish_exploring.fade.deadline && owner == finish_exploring.fade.owner &&
        LD32(panel + 0x38) == 4 && plat_now_ns() - finish_exploring.last_poll <= 2 * FE3H_STOCK_PERIOD_NS)
        return fe3h_native_step_due(&finish_exploring.fade, owner);

    if (LD64(owner) != 0x7001a3a358ull || LD32(owner + 0x60) > 1) return original;
    if (owner == notice_fade.owner && LD32(owner + 0x64) < LD32(owner + 0x68))
        return fe3h_native_step_due(&notice_fade, owner);

    // Defeat and level-up dialogue share this portrait's original hold and fade.
    if (rt_fe3h_active_high_rate() >= 0 && fe3h_battle_dialogue_portrait(owner) &&
        (LD32(owner + 0x64) < LD32(owner + 0x68) || LD32(owner + 0x7c) < LD32(owner + 0x80)))
        return fe3h_native_step_due(&battle_portrait_fade, owner);

    if (battle_portrait_fade.owner == owner) battle_portrait_fade.deadline = 0;
    return rt_fe3h_ui_elapsed_ticks();
}

static _Thread_local struct {
    Fe3hNativeClock clock;
    uint64_t owner;
    uint32_t step;
    uint64_t release_owner, release_boundary;
    uint32_t release_value;
    int release_rate;
    bool uses_battle_clock, uses_ui_clock, release_on_ui_tick;
} dialogue_clock;

typedef struct {
    uint64_t owner, timer_tick, release_tick;
    uint32_t release_value;
    int rate;
} Fe3hBattleDialogueClock;

static _Thread_local Fe3hBattleDialogueClock battle_dialogue_clock;

// The dialogue timer ages the line and its auto-advance counter on the same tick.
uint32_t rt_fe3h_dialogue_timer_begin(uint64_t owner, uint32_t original) {
    dialogue_clock.owner = owner;
    dialogue_clock.step = original;
    const int rate = rt_fe3h_active_high_rate();
    dialogue_clock.uses_battle_clock = original == 1 && rate >= 0 &&
        ui_clock.rate == rate && ui_clock.authored_tick && fe3h_battle_dialogue_portrait(owner + 0x710);
    dialogue_clock.uses_ui_clock = original == 1 && rate >= 0 && ui_clock.updating && ui_clock.rate == rate;
    if (dialogue_clock.uses_battle_clock) {
        dialogue_clock.clock.deadline = 0;
        if (battle_dialogue_clock.owner != owner || battle_dialogue_clock.rate != rate)
            battle_dialogue_clock = (Fe3hBattleDialogueClock){.owner = owner, .rate = rate};

        // The timer runs before the UI scheduler publishes the next authored tick.
        if (battle_dialogue_clock.timer_tick == ui_clock.authored_tick)
            return dialogue_clock.step = 0;
        battle_dialogue_clock.timer_tick = ui_clock.authored_tick;
        return dialogue_clock.step;
    }

    if (battle_dialogue_clock.owner == owner) battle_dialogue_clock.owner = 0;
    if (dialogue_clock.uses_ui_clock) {
        dialogue_clock.clock.deadline = 0;
        dialogue_clock.step = ui_clock.ticks;
    } else if (original == 1) {
        dialogue_clock.step = fe3h_native_step_due(&dialogue_clock.clock, owner);
    } else {
        dialogue_clock.clock.deadline = 0;
    }
    return dialogue_clock.step;
}

uint32_t rt_fe3h_dialogue_timer_step(uint64_t owner, uint32_t original) {
    const int rate = rt_fe3h_active_high_rate();
    if (owner != dialogue_clock.owner || original != 1 || rate < 0)
        return original;
    if (dialogue_clock.step) {
        const uint32_t value = LD32(owner + 0x2c0);
        if (dialogue_clock.uses_battle_clock) {
            battle_dialogue_clock.release_tick = battle_dialogue_clock.timer_tick;
            battle_dialogue_clock.release_value = value;
        } else {
            dialogue_clock.release_owner = owner;
            dialogue_clock.release_value = value;
            dialogue_clock.release_rate = rate;
            dialogue_clock.release_on_ui_tick = dialogue_clock.uses_ui_clock;
            dialogue_clock.release_boundary = dialogue_clock.uses_ui_clock ?
                ui_clock.authored_tick : dialogue_clock.clock.deadline;
        }
    }
    return dialogue_clock.step;
}

static bool fe3h_dialogue_boundary_pending(uint64_t boundary, bool on_ui_tick, int rate) {
    if (on_ui_tick) return ui_clock.rate == rate && boundary == ui_clock.authored_tick;
    return plat_now_ns() < boundary;
}

// The automatic scene poll observes the completed release tick on the next update.
uint32_t rt_fe3h_dialogue_release_read(uint64_t owner, uint32_t original) {
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0) return original;
    if (owner == battle_dialogue_clock.owner && battle_dialogue_clock.rate == rate &&
        ui_clock.rate == rate && fe3h_battle_dialogue_portrait(owner + 0x710)) {
        const bool pending = battle_dialogue_clock.release_tick &&
            battle_dialogue_clock.release_tick == ui_clock.authored_tick &&
            original - battle_dialogue_clock.release_value == 1;
        return pending ? battle_dialogue_clock.release_value : original;
    }
    if (owner != dialogue_clock.release_owner || original - dialogue_clock.release_value != 1 ||
        dialogue_clock.release_rate != rate)
        return original;

    // The original scene poll runs before the timer in the next UI update.
    return fe3h_dialogue_boundary_pending(dialogue_clock.release_boundary, dialogue_clock.release_on_ui_tick, rate) ?
        dialogue_clock.release_value : original;
}

typedef struct {
    uint64_t owner, boundary;
    int rate;
    bool on_ui_tick;
} Fe3hDialogueVoiceRequest;

static _Thread_local Fe3hDialogueVoiceRequest dialogue_voice_dispatch;

static bool fe3h_dialogue_voice_waiting(int rate) {
    return dialogue_voice_dispatch.rate == rate &&
        fe3h_dialogue_boundary_pending(dialogue_voice_dispatch.boundary, dialogue_voice_dispatch.on_ui_tick, rate);
}

void rt_fe3h_dialogue_voice_pending(uint64_t controller, uint32_t accepted) {
    if (!(accepted & 0xffu)) return;
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0) {
        dialogue_voice_dispatch = (Fe3hDialogueVoiceRequest){0};
        return;
    }
    const uint64_t owner = controller + 0x62d0;
    if (dialogue_voice_dispatch.owner == owner && fe3h_dialogue_voice_waiting(rate)) return;
    // The scene resumes the script after its voice consumer has already run.
    // A request from that script is dispatched on the next native scene update.
    const bool on_ui_tick = ui_clock.updating && ui_clock.rate == rate;
    dialogue_voice_dispatch = (Fe3hDialogueVoiceRequest){
        .owner = owner,
        .boundary = on_ui_tick ? ui_clock.authored_tick : plat_now_ns() + FE3H_STOCK_PERIOD_NS,
        .rate = rate,
        .on_ui_tick = on_ui_tick,
    };
}

bool rt_fe3h_dialogue_voice_due(uint64_t owner) {
    if (owner != dialogue_voice_dispatch.owner) return true;
    if (!fe3h_dialogue_voice_waiting(rt_fe3h_active_high_rate())) {
        dialogue_voice_dispatch = (Fe3hDialogueVoiceRequest){0};
        return true;
    }
    // The original routine handles an empty queue and an inhibited request.
    return !LD8(owner + 6) || LD8(owner + 7);
}

uint32_t rt_fe3h_playtime_tick(uint64_t owner, uint32_t age) {
    static _Thread_local Fe3hNativeClock clock;
    // Preserve the original rollover and save serialization. Count native ticks in the live accumulator.
    return age + fe3h_native_step_due(&clock, owner);
}

uint32_t rt_fe3h_dialogue_text_step(const Cpu *c) {
    // The dialogue reveal adds an authored step to its fractional accumulator.
    if (ui_clock.updating) return ui_clock.ticks ? (uint32_t)c->v[0] : 0;
    static _Thread_local Fe3hNativeClock clock;
    return fe3h_native_step_due(&clock, c->x[0]) ? (uint32_t)c->v[0] : 0;
}

typedef struct {
    uint64_t owner;
    uint64_t last_ns;
    int rate;
} Fe3hElapsedClock;

bool rt_fe3h_forecast_notify_due(uint64_t panel, uint32_t idle) {
    // The forecast's original UI pass runs battle -> parent -> child. The
    // child reports completion on the shared UI tick, after the parent's
    // read. The following UI tick can publish that result to the battle.
    if (rt_fe3h_ui_elapsed_ticks() || idle != 6 ||
        LD64(panel) != 0x70019f14c8ull || LD32(panel + 0x98) != 4)
        return true;
    const uint32_t clip = LD32(panel + 0xa0);
    return (clip != 4 && clip != 5) || LD64(panel + 0xa8) != panel ||
           LD64(panel + 0xb0) != 0x7000142450ull || LD64(panel + 0xb8);
}

static _Thread_local struct {
    uint64_t tick;
    uint32_t phase;
    bool pending;
} battle_move_return;

static _Thread_local uint64_t battle_route_arrival_tick;

void rt_fe3h_battle_route_arrived(uint64_t move, uint64_t count) {
    if (move != FE3H_BATTLE_MANAGER + 0x5d0 || count != FE3H_BATTLE_MANAGER + 0x5bc ||
        !fe3h_field_clock_active() || (int32_t)LD32(move) < (int32_t)LD32(count))
        return;
    // The pose may reach the endpoint between authored ticks. Assign that
    // arrival to the next whole tick before the original completion check.
    battle_route_arrival_tick = field_authored_tick + !field_tick_due;
}

bool rt_fe3h_battle_route_finish_due(uint64_t move, uint64_t path) {
    if (move != FE3H_BATTLE_MANAGER + 0x5d0 || path != FE3H_BATTLE_MANAGER + 0x514) return true;
    if (!fe3h_field_clock_active() || (int32_t)LD32(move) < (int32_t)LD32(path + 0xa8)) {
        battle_route_arrival_tick = 0;
        return true;
    }
    // Let the original solver see completion on the update after arrival.
    return field_tick_due && field_authored_tick > battle_route_arrival_tick;
}

void rt_fe3h_battle_move_return(uint64_t manager) {
    if (manager != FE3H_BATTLE_MANAGER || !fe3h_field_clock_active()) return;
    battle_move_return.tick = field_authored_tick;
    battle_move_return.phase = LD32(FE3H_BATTLE_PHASE);
    battle_move_return.pending = true;
}

// The manager consumes these handoffs on the update after their owners publish them.
bool rt_fe3h_battle_admission_due(uint64_t manager) {
    if (manager != FE3H_BATTLE_MANAGER) return true;
    if (!fe3h_field_clock_active()) {
        battle_move_return.pending = false;
        return true;
    }
    const uint32_t phase = LD32(FE3H_BATTLE_PHASE), pending = LD32(manager + 0x3cc4);
    if (battle_move_return.pending) {
        if (phase == battle_move_return.phase && pending == 2 &&
            (!field_tick_due || battle_move_return.tick == field_authored_tick))
            return false;
        battle_move_return.pending = false;
    }
    if (phase == 10 && pending == 14 && battle_return.state && LD32(battle_return.state) == 26)
        return field_tick_due && battle_return.cleanup_tick != field_authored_tick;
    if (phase == 14 && pending == 0 && LD32(manager + 0x3cc8) == 10)
        return field_tick_due && (battle_return.phase_handler != LD64(manager + 0x3c18) ||
                                  battle_return.phase_tick != field_authored_tick);
    return true;
}

static bool fe3h_battle_action_active(void) {
    return fe3h_field_clock_active() && LD32(FE3H_BATTLE_PHASE) == 9;
}

static bool fe3h_consume_field_tick(uint64_t *last_tick) {
    if (!field_tick_due || *last_tick == field_authored_tick) return false;
    *last_tick = field_authored_tick;
    return true;
}

typedef struct {
    uint64_t owner;
    uint64_t tick;
} Fe3hBattleHandoff;

static _Thread_local uint64_t battle_action_tick;
static _Thread_local Fe3hBattleHandoff battle_defeat_dialogue;
#define FE3H_VOICE_BANK_CALLBACK 0x700069c2b0ull

static bool fe3h_withdrawal_camera_followup_active(void) {
    return LD32(FE3H_BATTLE_MANAGER + 0xfcc) == 5 &&
           LD32(FE3H_BATTLE_CAMERA + 0x490) == 9 &&
           LD8(FE3H_BATTLE_CAMERA + 0x9d);
}

bool rt_fe3h_battle_action_due(uint64_t owner) {
    if (owner != FE3H_BATTLE_MANAGER + 0xcd0 || !fe3h_battle_action_active()) return true;

    // The ordinary director's integer counters advance once per authored field tick.
    return fe3h_consume_field_tick(&battle_action_tick);
}

void rt_fe3h_battle_defeat_request(uint64_t owner, uint64_t actor) {
    battle_defeat_dialogue = (Fe3hBattleHandoff){0};
    if (!fe3h_battle_action_active() || battle_action_tick != field_authored_tick ||
        owner != LD64(LD64(0x7001ab0250ull)) + 0x7988 || LD64(owner) != 0x7001a3ae18ull)
        return;

    // The first consumer check belongs to the field tick after the publication.
    battle_defeat_dialogue = (Fe3hBattleHandoff){actor, field_authored_tick};
}

bool rt_fe3h_battle_defeat_request_due(uint64_t owner) {
    if (!battle_defeat_dialogue.owner || !fe3h_battle_action_active() ||
        LD32(FE3H_BATTLE_MANAGER + 0xfcc) != 5 ||
        owner != LD64(LD64(0x7001ab0250ull)) + 0x7988 || LD64(owner) != 0x7001a3ae18ull ||
        LD64(owner + 0x40) != battle_defeat_dialogue.owner || LD32(owner + 0x48))
        return true;
    return fe3h_consume_field_tick(&battle_defeat_dialogue.tick);
}

bool rt_fe3h_battle_voice_bank_due(uint64_t entry) {
    // The original bank pump checks readiness and selects the slot to start.
    // Admit its battle voice transitions on the original field updates.
    return !fe3h_battle_action_active() || field_tick_due ||
           LD64(entry + 0x10) != FE3H_VOICE_BANK_CALLBACK;
}

static _Thread_local Fe3hBattleHandoff battle_actor_marker[2];
static _Thread_local unsigned battle_actor_marker_next;

void rt_fe3h_battle_actor_mark(uint64_t actor) {
    if (!fe3h_battle_action_active() || LD8(actor + 0x76)) return;
    battle_actor_marker[battle_actor_marker_next] = (Fe3hBattleHandoff){actor, field_authored_tick};
    battle_actor_marker_next ^= 1;
}

uint32_t rt_fe3h_battle_actor_ready(uint64_t actor, uint64_t caller, uint32_t original) {
    if (!original || (caller != 0x70000e5840ull && caller != 0x70000e5858ull &&
                      caller != 0x70000e5880ull) || !fe3h_battle_action_active())
        return original;

    // The original director observes a published marker on the following field tick.
    for (unsigned i = 0; i < 2; ++i) {
        const Fe3hBattleHandoff marker = battle_actor_marker[i];
        if (marker.owner == actor && marker.tick == field_authored_tick) return 0;
    }
    return original;
}

static bool fe3h_battle_motion_span(float age, float step, unsigned *previous, unsigned *current) {
    if (!(step > 0 && step <= 1 && age >= step && age < 65536.0f))
        return false;
    // Use the same comparison tolerance as the original authored motion events.
    const float epsilon = 1.1920929e-5f;
    *previous = (unsigned)(age - step + epsilon);
    *current = (unsigned)(age + epsilon);
    return true;
}

static uint64_t fe3h_battle_phase_motion(uint64_t owner) {
    if (rt_fe3h_active_high_rate() < 0 || LD32(FE3H_BATTLE_PHASE) != 9) return 0;
    const uint64_t motion = LD64(owner + 8);
    if (!motion) return 0;
    const uint64_t actor = LD64(motion + 0x20);
    return actor && LD8(actor + 0x74) && LD32(actor + 0x6c) <= 3 ? motion : 0;
}

static bool fe3h_battle_motion_crosses_tick(uint64_t owner, uint64_t motion) {
    const uint32_t bits[] = {LD32(motion + 0x14), LD32(owner + 0x434)};
    float motion_time[2];
    memcpy(motion_time, bits, sizeof motion_time);
    unsigned previous, current;
    return !fe3h_battle_motion_span(motion_time[0], motion_time[1], &previous, &current) ||
           current != previous;
}

bool rt_fe3h_battle_motion_followup_due(uint64_t owner) {
    const uint64_t motion = fe3h_battle_phase_motion(owner);
    return !motion || fe3h_battle_motion_crosses_tick(owner, motion);
}

bool rt_fe3h_battle_clip_commit_due(const Cpu *c) {
    const uint64_t owner = c->x[20];
    const uint64_t motion = fe3h_battle_phase_motion(owner);
    if (!motion || LD64(c->sp + 0xa8) != 0x700004f664ull ||
        LD32(LD64(motion + 0x20) + 0x6c) != 0) return true;
    const uint64_t event = c->x[24];
    if (!event || LD16(event + 0x14) != 0 || LD16(event + 0x16) != 9999 ||
        LD32(event + 0x18) != 0) return true;
    // Command 44 in this path is a single-choice transition with no authored
    // time range. Keep the original selection order, then publish the choice
    // on the source clip's whole motion update.
    if (LD16(event + 0x30) != 44 || LD8(event + 0x25) ||
        LD16(event + 0x26) || LD16(event + 0x28)) return true;
    return fe3h_battle_motion_crosses_tick(owner, motion);
}

void rt_fe3h_battle_phase_span(Cpu *c, uint64_t owner) {
    const uint64_t motion = fe3h_battle_phase_motion(owner);
    if (!motion) return;
    float age, step;
    memcpy(&age, &c->v[0], sizeof age);
    memcpy(&step, &c->v[1], sizeof step);
    unsigned previous, current;
    if (!fe3h_battle_motion_span(age, step, &previous, &current)) return;
    // The original clip update snapshots its prior step at +0x434 before
    // calculating the next step. Its discrete tests use that saved interval.
    age = (float)current;
    step = (float)(current - previous);
    memcpy(&c->v[0], &age, sizeof age);
    memcpy(&c->v[1], &step, sizeof step);
}

void rt_fe3h_battle_motion_lookahead(Cpu *c) {
    if (rt_fe3h_active_high_rate() < 0 || LD32(FE3H_BATTLE_PHASE) != 9) return;
    float age, step;
    memcpy(&age, &c->v[9], sizeof age);
    memcpy(&step, &c->v[8], sizeof step);
    unsigned previous, current;
    if (step != field_step_scale || !fe3h_battle_motion_span(age, step, &previous, &current)) return;
    age = (float)current;
    step = 1.0f;
    memcpy(&c->v[9], &age, sizeof age);
    memcpy(&c->v[8], &step, sizeof step);
}

void rt_fe3h_layout_clock_begin(const Cpu *c) {
    ui_clock.updating = true;
    ui_clock.ticks = 1;
    ui_clock.layout_step = 0x3f800000u;
    const int rate = rt_fe3h_active_high_rate();
    if (rate != ui_clock.rate) {
        ui_clock.rate = rate;
        ui_clock.remainder = 0.0;
    }
    if (rate < 0) return;

    // The guest measures this update before flooring its frame multiplier to
    // one. Share that interval across original UI state and timer consumers.
    const uint32_t elapsed_bits = (uint32_t)c->v[0], native_bits = (uint32_t)c->v[1];
    float elapsed, native;
    memcpy(&elapsed, &elapsed_bits, sizeof elapsed);
    memcpy(&native, &native_bits, sizeof native);
    const double step = native > 0.0f ? (double)elapsed / native : -1.0;
    if (!(step >= 0.0 && step < UINT32_MAX - 1.0)) {
        ui_clock.remainder = 0.0;
        ++ui_clock.authored_tick;
        return;
    }

    // Layout and authored UI counters advance on the actual guest update.
    // After a late callback the original update performs one step.
    const double update_step = step < 1.0 ? step : 1.0;
    const double accumulated = update_step + ui_clock.remainder;
    ui_clock.ticks = (uint32_t)accumulated;
    ui_clock.authored_tick += ui_clock.ticks;
    ui_clock.remainder = accumulated - ui_clock.ticks;
    const float layout_step = (float)update_step;
    memcpy(&ui_clock.layout_step, &layout_step, sizeof layout_step);
}

void rt_fe3h_layout_clock_end(void) {
    ui_clock.updating = false;
    ui_clock.pad_ticks = ui_clock.ticks;
    ui_clock.ticks = 1;
    ui_clock.layout_step = 0x3f800000u;
}

uint32_t rt_fe3h_ui_elapsed_ticks(void) {
    return ui_clock.ticks;
}

static _Thread_local bool pad_uses_ui_clock;

void rt_fe3h_pad_update_begin(uint64_t caller) {
    // This pad poll follows the UI scope in the original scheduler.
    pad_uses_ui_clock = caller == 0x700050ea00ull && ui_clock.rate >= 0 &&
                        ui_clock.rate == rt_fe3h_active_high_rate();
}

uint32_t rt_fe3h_pad_repeat_step(uint32_t original) {
    pad_uses_ui_clock = pad_uses_ui_clock && original == 1;
    return pad_uses_ui_clock ? ui_clock.pad_ticks : original;
}

bool rt_fe3h_pad_repeat_due(uint32_t step) {
    return step || !pad_uses_ui_clock;
}

static _Thread_local bool pad_reader_uses_ui_clock;

uint32_t rt_fe3h_pad_reader_begin(uint64_t pad, uint32_t port) {
    // The configurable repeat reader reconstructs pulses from the stored pad ages.
    // Use the same step as their writer and take the initial edge from the snapshot.
    pad_reader_uses_ui_clock = pad_uses_ui_clock && port <= 1 &&
                               pad == LD64(0x70021c99e0ull) + 0x188ull * port;
    return pad_reader_uses_ui_clock ? LD32(pad + 4) & 0x03ffffffu : 0;
}

uint32_t rt_fe3h_pad_reader_step(uint32_t original) {
    return pad_reader_uses_ui_clock ? ui_clock.pad_ticks : original;
}

uint32_t rt_fe3h_pad_reader_initial(uint32_t button) {
    return pad_reader_uses_ui_clock ? 0 : button;
}

uint32_t rt_fe3h_cursor_hold(uint64_t pad, uint32_t pulses) {
    // The cursor speeds up while the 30-tick repeat of "left stick, any direction" fires. That repeat pulses on native
    // input ticks, so read the hold age behind it on the updates in between.
    const uint32_t stick = 1u << 24;
    return pad_reader_uses_ui_clock && (LD32(pad) & stick) && LD32(pad + 0x74) >= 30 ? pulses | stick : pulses;
}

uint32_t rt_fe3h_interface_tick(uint64_t owner, uint32_t original) {
    if (owner != LD64(0x70021d9ad8ull)) return original;
    const uint32_t age = LD32(owner + 0x32c);
    return original - age == 1 ? age + rt_fe3h_ui_elapsed_ticks() : original;
}

uint32_t rt_fe3h_layout_delta(uint64_t clip, uint32_t original) {
    if (original != 0x3f800000u) return original;
    if (calendar_date_pane.pane && clip && clip == calendar_date_pane.clip &&
        calendar_panel.rate == rt_fe3h_active_high_rate() &&
        plat_now_ns() < calendar_panel.deadline + FE3H_STOCK_PERIOD_NS) {
        // The date widget tests exact alpha before the layout applies the next authored frame.
        // Keep its pane on the same steps as that test.
        if (calendar_date_pane.last_tick == calendar_panel.deadline) return 0;
        calendar_date_pane.last_tick = calendar_panel.deadline;
        return original;
    }
    return ui_clock.layout_step;
}

static float fe3h_step_scale(uint64_t elapsed) {
    const uint64_t step = elapsed < FE3H_STOCK_PERIOD_NS ? elapsed : FE3H_STOCK_PERIOD_NS;
    return (float)((double)step / FE3H_STOCK_PERIOD_NS);
}

static void fe3h_control_begin(void) {
    const int rate = rt_fe3h_active_high_rate();
    const uint64_t now = rate < 0 ? 0 : plat_now_ns();
    const bool continued = rate >= 0 && rate == control_clock.rate && now >= control_clock.begin_ns;
    control_clock.scale = continued ? fe3h_step_scale(now - control_clock.begin_ns) : 1.0f;
    const double total = control_clock.scale + (continued ? control_clock.remainder : 0.0);
    control_clock.ticks = (uint32_t)total;
    control_clock.remainder = total - control_clock.ticks;
    control_clock.begin_ns = now;
    control_clock.rate = rate;
}

static float control_scale(void) {
    return control_clock.rate >= 0 && control_clock.rate == rt_fe3h_active_high_rate() ? control_clock.scale : 1.0f;
}

static float bits_float(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

// An amount the guest adds once per update.
uint32_t rt_fe3h_control_step(uint32_t original) {
    const float scale = control_scale();
    return scale == 1.0f ? original : float_bits(bits_float(original) * scale);
}

// A factor the guest multiplies by once per update.
uint32_t rt_fe3h_control_decay(uint32_t original) {
    const float scale = control_scale();
    return scale == 1.0f ? original : float_bits(powf(bits_float(original), scale));
}

// A counter the guest advances by one per update.
uint32_t rt_fe3h_control_ticks(uint32_t original) {
    return original == 1 && control_scale() != 1.0f ? control_clock.ticks : original;
}

uint32_t rt_fe3h_camera_glide(uint32_t speed, uint32_t axis) {
    const float scale = control_scale();
    if (scale == 1.0f) return speed;
    // Past the guest's own threshold the stick sets the speed. Below it the speed has just decayed by 0.8^scale, and
    // this weight covers the distance the native updates would: 4 is 0.8 / (1 - 0.8).
    const int tilt = (int)axis - 0x7f;
    const bool held = (tilt < 0 ? -tilt : tilt) >= 0x41;
    const float weight = held ? scale : 4.0f * (powf(0.8f, -scale) - 1.0f);
    return float_bits(bits_float(speed) * weight);
}

uint32_t rt_fe3h_camera_return(uint32_t speed) {
    const float scale = control_scale();
    if (scale == 1.0f) return speed;
    // The return starts at its full speed and falls by 0.9 per native update to a constant 0.003.
    const float value = bits_float(speed);
    return float_bits(value * (value <= 0.003f ? scale : 10.0f * (1.0f - powf(0.9f, scale))));
}

float rt_fe3h_mouse_step(void) {
    // Mouse motion becomes a stick tilt, which is a speed. Return the share of a native update this motion covers,
    // or 0 outside the high-rate modes. The floor bounds the tilt when two polls fall close together.
    static _Thread_local uint64_t last_ns;
    static _Thread_local int last_rate = -1;
    const int rate = rt_fe3h_active_high_rate();
    const uint64_t now = rate < 0 ? 0 : plat_now_ns();
    const float scale = rate >= 0 && rate == last_rate && now >= last_ns ? fe3h_step_scale(now - last_ns) : 1.0f;
    last_ns = now;
    last_rate = rate;
    return rate < 0 ? 0.0f : scale > 0.1f ? scale : 0.1f;
}

static void fe3h_step_begin(void) {
    const bool follows_field_update = field_updated;
    field_updated = false;
    step_sample_ns = 0;
    // Only continue a running field clock. A first update, a rate change or a pause keeps the field update's own rules.
    if (!follows_field_update || !fe3h_field_clock_active() || limiter_rate != step_rate || fe3h_clock_rate() != step_rate)
        return;
    const uint64_t now = plat_now_ns();
    if (now < last_step_ns) return;
    step_sample_ns = now;
    step_scale = fe3h_step_scale(now - last_step_ns);
}

void rt_fe3h_render_packet_begin(const Cpu *c) {
    static _Thread_local Fe3hElapsedClock packet_clock;
    fe3h_control_begin();
    fe3h_step_begin();
    const int rate = rt_fe3h_active_high_rate();
    if (rate < 0) {
        packet_clock.last_ns = 0;
        return;
    }

    const uint64_t owner = c->x[0];
    if (!guest_ptr_ok(owner)) return;
    const uint64_t packet = LD64(owner + 0x2390);
    if (!guest_ptr_ok(packet)) return;
    const uint64_t age = packet + 0xbb80;
    const uint32_t original = LD32(age);
    const uint32_t frequency = LD32(0x7001a38f08ull);
    const uint64_t now = plat_now_ns();
    const bool continuous = packet_clock.owner == owner && packet_clock.last_ns &&
                            packet_clock.rate == rate && now > packet_clock.last_ns;
    const uint64_t elapsed = now - packet_clock.last_ns;
    packet_clock = (Fe3hElapsedClock){owner, now, rate};

    // The guest seeds each render packet with ticks / its nominal frequency,
    // multiplied by the authored animation speed. Replace the nominal fraction
    // at creation, so merging packets retains the sum of actual intervals.
    float authored, hz;
    memcpy(&authored, &original, sizeof authored);
    memcpy(&hz, &frequency, sizeof hz);
    if (!continuous || !(authored > 0.0f && authored <= 1.0f) ||
        !(hz >= 20.0f && hz <= 240.0f)) return;

    const float scale = (float)((double)elapsed * 1.0e-9 * hz);
    if (scale < 1.0f) {
        const float seconds = authored * scale;
        uint32_t corrected;
        memcpy(&corrected, &seconds, sizeof corrected);
        ST32(age, corrected);
    }
}

// Update the visible progress counter at its native cadence. The loader runs separately.
bool rt_fe3h_loading_screen_due(uint64_t owner) {
    static _Thread_local Fe3hNativeClock clock;
    if (!owner || LD64(owner) != FE3H_LOADING_SCREEN_VTABLE) {
        clock.deadline = 0;
        return true;
    }
    return fe3h_native_step_due(&clock, owner);
}

uint64_t rt_fe3h_frame_period(const Cpu *c) {
    const uint64_t original = c->x[23];
    const bool verified = c->x[19] == 0x70021c99f8ull && c->x[22] == 0x70021c99e8ull &&
                          LD64(c->x[22]) == 19200000u;
    if (verified && atomic_load_explicit(&screen_phase, memory_order_relaxed) == SCREEN_UNVERIFIED)
        atomic_store_explicit(&screen_phase, SCREEN_OPENING, memory_order_relaxed);
    const int rate = fe3h_clock_rate();
    limiter_rate = 60;
    if (!high_rate(rate) || original != FE3H_STOCK_PERIOD_100NS || !verified) {
        if (atomic_load_explicit(&active_high_rate, memory_order_relaxed) != -1)
            atomic_store_explicit(&active_high_rate, -1, memory_order_relaxed);
        return original;
    }
    limiter_rate = rate;
    if (atomic_load_explicit(&active_high_rate, memory_order_relaxed) != rate) {
        atomic_store_explicit(&active_high_rate, rate, memory_order_relaxed);
        LOG("[frame-rate] verified timing active at %d FPS\n", rate);
    }
    return (10000000u + (unsigned)rate / 2) / (unsigned)rate;
}

uint32_t rt_fe3h_frame_delta(uint32_t original) {
    if (step_scale == 1.0f || step_rate != limiter_rate || step_rate != fe3h_clock_rate())
        return original;
    float value;
    memcpy(&value, &original, sizeof value);
    value *= step_scale;
    memcpy(&original, &value, sizeof original);
    return original;
}

static _Thread_local uint64_t withdrawal_camera_clear_tick;
static _Thread_local uint64_t withdrawal_camera_observed_pair;

void rt_fe3h_withdrawal_camera_observed(uint64_t camera, uint32_t duration) {
    if (camera != FE3H_BATTLE_CAMERA || rt_fe3h_active_high_rate() < 0 ||
        LD32(FE3H_BATTLE_PHASE) != 9 || !fe3h_withdrawal_camera_followup_active())
        return;
    // This is the director's original duration read while its dialogue waits.
    if (duration && duration < 0x7f800000u && LD32(camera + 0x90) == duration)
        withdrawal_camera_observed_pair = (uint64_t)duration << 32 | duration;
}

void rt_fe3h_withdrawal_camera_finished(uint64_t camera) {
    if (camera != FE3H_BATTLE_CAMERA) return;
    withdrawal_camera_observed_pair = 0;
    if (!fe3h_field_clock_active() || LD32(FE3H_BATTLE_PHASE) != 9 ||
        LD32(FE3H_BATTLE_MANAGER + 0xfcc) != 5 || LD32(camera + 0x490) != 0x35)
        return;

    // The prior track has cleared. Its follow-up belongs to the next field tick.
    withdrawal_camera_clear_tick = field_authored_tick;
}

bool rt_fe3h_withdrawal_camera_followup_due(uint64_t camera) {
    if (camera != FE3H_BATTLE_CAMERA) return true;
    if (withdrawal_camera_clear_tick && fe3h_field_clock_active() && LD32(FE3H_BATTLE_PHASE) == 9 &&
        LD32(FE3H_BATTLE_MANAGER + 0xfcc) == 5 && LD32(camera + 0x490) == 0x35 &&
        (!field_tick_due || withdrawal_camera_clear_tick == field_authored_tick))
        return false;
    withdrawal_camera_clear_tick = 0;
    withdrawal_camera_observed_pair = 0;
    return true;
}

bool rt_fe3h_withdrawal_camera_retirement_due(uint64_t camera, uint32_t skip) {
    if (camera != FE3H_BATTLE_CAMERA || skip || rt_fe3h_active_high_rate() < 0 ||
        LD32(FE3H_BATTLE_PHASE) != 9 || !fe3h_withdrawal_camera_followup_active())
        return true;

    // Let the original clear run once its consumer has seen the completed
    // track, or if the original dialogue request is no longer pending.
    if (withdrawal_camera_observed_pair && withdrawal_camera_observed_pair == LD64(camera + 0x90))
        return true;
    const uint64_t dialogue_slot = LD64(0x7001ab0250ull);
    if (!guest_ptr_ok(dialogue_slot)) return true;
    const uint64_t dialogue = LD64(dialogue_slot);
    return !guest_ptr_ok(dialogue) || !LD8(dialogue + 0x79d5);
}

uint32_t rt_fe3h_battle_camera_step(uint64_t camera, uint32_t original) {
    if (camera != FE3H_BATTLE_CAMERA) return original;
    const uint32_t phase = LD32(FE3H_BATTLE_PHASE);
    const bool withdrawal = phase == 9 && LD32(FE3H_BATTLE_MANAGER + 0xfcc) == 5;
    const bool tactical_return = phase == 0 && LD32(FE3H_BATTLE_MANAGER + 0x3cc8) == 14 &&
                                 LD32(camera) == 0;
    // Both tracks keep their original duration and use the elapsed game step.
    return withdrawal || tactical_return ? rt_fe3h_frame_delta(original) : original;
}

uint32_t rt_fe3h_battle_camera_clip_step(uint64_t camera, uint32_t original) {
    // Cut-in camera sampling and the battle director both read this clip age.
    return camera == FE3H_BATTLE_CAMERA ? rt_fe3h_frame_delta(original) : original;
}

bool rt_fe3h_field_update_due(void) {
    // Discrete callbacks share the original field update and its bounded step.
    return !fe3h_field_clock_active() || field_tick_due;
}

uint32_t rt_fe3h_field_countdown_step(uint32_t original) {
    // A one-tick countdown advances with its field controller.
    return original == 1 ? (uint32_t)rt_fe3h_field_update_due() : original;
}

uint32_t rt_fe3h_frame_age(const Cpu *c, uint32_t original) {
    if (c->x[30] != 0x7000515bc4ull || c->x[11] != 0x70019e498cull || c->x[9] != 0x70019e4988ull)
        return original;
    // This caller is the original field update. The title and opening movie
    // retain their native presentation until the game hands off to the field.
    if (atomic_load_explicit(&screen_phase, memory_order_relaxed) == SCREEN_OPENING)
        atomic_store_explicit(&screen_phase, SCREEN_GAMEPLAY, memory_order_relaxed);
    const int rate = fe3h_clock_rate();
    const uint64_t now = !high_rate(rate) || limiter_rate != rate ? 0 : step_sample_ns ? step_sample_ns : plat_now_ns();
    step_sample_ns = 0;
    field_updated = true;
    const bool continued = now && last_step_ns && step_rate == rate && now >= last_step_ns;
    const uint64_t elapsed = continued ? now - last_step_ns : FE3H_STOCK_PERIOD_NS;

    // A late field update performs one original step. Share that same step
    // with discrete field consumers so recovery cannot repay lost time.
    const uint64_t step = elapsed < FE3H_STOCK_PERIOD_NS ? elapsed : FE3H_STOCK_PERIOD_NS;
    const uint64_t total = step + (continued ? field_tick_remainder_ns : 0);
    field_tick_due = total >= FE3H_STOCK_PERIOD_NS;
    field_tick_remainder_ns = total - (field_tick_due ? FE3H_STOCK_PERIOD_NS : 0);
    field_authored_tick += field_tick_due;
    step_scale = field_step_scale = fe3h_step_scale(elapsed);
    last_step_ns = now;
    step_rate = rate;
    return rt_fe3h_frame_delta(original);
}

void rt_fe3h_battle_return_begin(uint64_t state) {
    // The original camera script first polls on the following field tick.
    battle_return = (Fe3hBattleReturn){.state = state, .camera_tick = field_authored_tick};
}

bool rt_fe3h_battle_return_due(uint64_t state) {
    if (battle_return.state != state || !fe3h_field_clock_active()) return true;
    if (!field_tick_due || battle_return.camera_tick == field_authored_tick) return false;
    battle_return.camera_tick = field_authored_tick;
    return true;
}

bool rt_fe3h_battle_cleanup_due(uint64_t state) {
    if (!state || battle_return.state != state || !fe3h_field_clock_active() ||
        LD32(FE3H_BATTLE_PHASE) != 10 || LD32(state) != 25)
        return true;
    // The actor removal and the script poll can both run on one field update.
    if (field_tick_due) battle_return.cleanup_tick = field_authored_tick;
    return field_tick_due;
}

uint32_t rt_fe3h_battle_actor_cleanup_ready(uint64_t actor, uint32_t original) {
    // The guest model owns readiness. Only defer an acknowledgement it actually made.
    if (original != 1 || !(LD8(actor + 0x2f7) & 4)) return original;
    return rt_fe3h_battle_cleanup_due(battle_return.state);
}

uint32_t rt_fe3h_battle_model_removal_step(uint64_t model, uint32_t original) {
    if (LD32(FE3H_BATTLE_PHASE) != 10 || !LD8(model + 0x4b2)) return original;
    // The model's original 30-step fade owns the wait. Preserve its normalized
    // opacity and readiness checks by advancing the timer in elapsed steps.
    return rt_fe3h_frame_delta(original);
}

bool rt_fe3h_battle_return_phase_due(uint64_t owner) {
    if (!fe3h_field_clock_active() || LD32(FE3H_BATTLE_PHASE) != 14 ||
        LD32(FE3H_BATTLE_MANAGER + 0x3cc8) != 10 || LD64(FE3H_BATTLE_MANAGER + 0x3c18) != owner)
        return true;
    if (!field_tick_due) return false;

    // Once the guest has queued phase 0, retain the tick that ran its producer.
    if (LD32(FE3H_BATTLE_MANAGER + 0x3cc4) == 0) return true;
    if (battle_return.phase_handler == owner && battle_return.phase_tick == field_authored_tick)
        return false;
    battle_return.phase_handler = owner;
    battle_return.phase_tick = field_authored_tick;
    return true;
}

bool rt_fe3h_battle_level_due(uint64_t owner) {
    // The original widget observes child completion and advances the reveal on
    // the same authored UI update.
    return LD32(FE3H_BATTLE_PHASE) != 9 || LD64(owner) != 0x7001a3d7b8ull ||
           rt_fe3h_ui_elapsed_ticks() != 0;
}

bool rt_fe3h_results_due(const Cpu *c) {
    if (rt_fe3h_field_update_due()) return true;

    // Keep the original initialization and callback order within each field step.
    const uint64_t owner = c->x[0];
    return !owner || LD32(owner + 0x4c) > 10 || !LD64(owner + 0x40);
}
