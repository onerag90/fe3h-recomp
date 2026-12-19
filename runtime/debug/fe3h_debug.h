#pragma once

#include "debug_history.h"

#ifdef __cplusplus
extern "C" {
#endif

unsigned fe3h_debug_epoch(void);
bool fe3h_debug_gpu_enabled(void);
void fe3h_debug_configure(void);
bool fe3h_debug_overlay_visible(void);
void fe3h_debug_reset_overlay_override(void);
bool fe3h_debug_toggle_overlay_hotkey(void);
void fe3h_debug_game_tick(void);
void fe3h_debug_present(unsigned epoch, DebugFrame frame, const DebugSettings *settings);
void fe3h_debug_span(DebugPhase phase, uint64_t duration);
void fe3h_debug_wait(const char *name, uint64_t duration);
uint64_t fe3h_debug_event_begin(DebugEventKind kind, uint64_t detail);
void fe3h_debug_event_end(uint64_t token);
unsigned fe3h_debug_gpu_submit(uint64_t sequence, uint64_t offer);
void fe3h_debug_gpu_retire(unsigned epoch, uint64_t sequence, uint64_t duration, bool valid);
void fe3h_debug_mark(void);
bool fe3h_debug_hotkey(int scancode);
const char *fe3h_debug_mark_status(void);
void fe3h_debug_summary(DebugSummary *summary);
#ifdef __cplusplus
}
#endif
