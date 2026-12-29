#include "ui/window_output.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <io.h>
#include <optional>
#include <string>

extern "C" {
#include "nvn/output_scale.h"
Settings g_settings;
static int test_frame_rate = 60;
int rt_fe3h_presented_frame_rate(void) { return test_frame_rate; }
bool ups_xess_input_size(uint32_t, uint32_t, int, uint32_t *, uint32_t *) { return false; }
}

struct SDL_Window {
    SDL_DisplayID display = 1;
    SDL_DisplayID restored_display = 0;
    OutputSize size{1280, 720}, restored{1280, 720};
    SDL_WindowFlags flags = 0;
    std::optional<SDL_DisplayMode> mode;
    float density = 1.0f;
    bool bounds_available = true, borders_available = true, density_available = true, fail_fullscreen = false;
    unsigned limit_resizes = 0;
    bool request_auto_during_resize = false;
};

static SDL_DisplayMode desktop1{1, SDL_PIXELFORMAT_XRGB8888, 2560, 1440, 1, 120, 120, 1, nullptr};
static SDL_DisplayMode desktop2{2, SDL_PIXELFORMAT_XRGB8888, 1920, 1080, 1, 60, 60, 1, nullptr};
static SDL_DisplayMode small{1, SDL_PIXELFORMAT_XRGB8888, 640, 480, 1, 60, 60, 1, nullptr};
static SDL_DisplayMode medium{1, SDL_PIXELFORMAT_XRGB8888, 1280, 720, 1, 60, 60, 1, nullptr};
static SDL_DisplayMode hd{1, SDL_PIXELFORMAT_XRGB8888, 1920, 1080, 1, 120, 120, 1, nullptr};
static SDL_DisplayMode wide60{1, SDL_PIXELFORMAT_XRGB8888, 3440, 1440, 1, 60, 60, 1, nullptr};
static SDL_DisplayMode wide120{1, SDL_PIXELFORMAT_XRGB8888, 3440, 1440, 1, 120, 120, 1, nullptr};
static bool wide_connected = true;
static SDL_Rect usable1{0, 0, 2560, 1400}, usable2{2560, 0, 1920, 1040};
static SDL_Window *active;
static OutputSize saved;
static bool saved_fullscreen;
static unsigned save_count, fullscreen_mode_changes, window_size_changes, fullscreen_changes;

extern "C" {
OutputSize settings_output_size() { return saved; }
void settings_set_output_size(OutputSize size) { saved = size; }
bool settings_fullscreen() { return saved_fullscreen; }
void settings_set_fullscreen(bool fs) { saved_fullscreen = fs; }
void settings_save() { ++save_count; }

SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *w) { active = w; return w->display; }
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *w) { return w->flags; }
SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID display, int *count) {
    SDL_DisplayMode *modes[] = {display == 1 ? &desktop1 : &desktop2, &small, &medium, &hd, &wide60, &wide120};
    *count = display == 1 ? (wide_connected ? 6 : 4) : 3;
    auto result = (SDL_DisplayMode **)malloc((*count + 1) * sizeof *modes);
    for (int i = 0; i < *count; ++i) result[i] = modes[i];
    result[*count] = nullptr;
    return result;
}
bool SDL_GetDisplayUsableBounds(SDL_DisplayID display, SDL_Rect *rect) {
    *rect = display == 1 ? usable1 : usable2;
    return active->bounds_available;
}
bool SDL_GetWindowBordersSize(SDL_Window *w, int *top, int *left, int *bottom, int *right) {
    *top = 31;
    *left = *right = *bottom = 8;
    assert(!(w->flags & SDL_WINDOW_FULLSCREEN));  // Fullscreen decorations cannot qualify windowed modes.
    return w->borders_available;
}
const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID display) {
    if (active->display == display && (active->flags & SDL_WINDOW_FULLSCREEN) && active->mode) return &*active->mode;
    return display == 1 ? &desktop1 : &desktop2;
}
void SDL_free(void *address) { free(address); }
const char *SDL_GetError() { return "test window operation failed"; }
const SDL_DisplayMode *SDL_GetWindowFullscreenMode(SDL_Window *w) { return w->mode ? &*w->mode : nullptr; }
bool SDL_SetWindowFullscreenMode(SDL_Window *w, const SDL_DisplayMode *mode) {
    ++fullscreen_mode_changes;
    assert(!mode);
    w->mode.reset();
    return true;
}
bool SDL_SetWindowFullscreen(SDL_Window *w, bool fullscreen) {
    ++fullscreen_changes;
    if (w->fail_fullscreen) { w->fail_fullscreen = false; return false; }
    if (fullscreen && !(w->flags & SDL_WINDOW_FULLSCREEN)) w->restored = w->size;
    if (!fullscreen && (w->flags & SDL_WINDOW_FULLSCREEN)) {
        w->size = w->restored;
        if (w->restored_display) w->display = w->restored_display;
    }
    if (fullscreen) w->flags |= SDL_WINDOW_FULLSCREEN;
    else w->flags &= ~SDL_WINDOW_FULLSCREEN;
    return true;
}
bool SDL_GetWindowSize(SDL_Window *w, int *width, int *height) {
    *width = w->size.width; *height = w->size.height;
    return true;
}
bool SDL_GetWindowSizeInPixels(SDL_Window *w, int *width, int *height) {
    *width = (int)std::lround(w->size.width * w->density);
    *height = (int)std::lround(w->size.height * w->density);
    return true;
}
float SDL_GetWindowPixelDensity(SDL_Window *w) { return w->density_available ? w->density : 0; }
bool SDL_SetWindowSize(SDL_Window *w, int width, int height) {
    ++window_size_changes;
    if (w->request_auto_during_resize) {
        w->request_auto_during_resize = false;
        auto during = window_output_snapshot();
        assert(during.applying && during.applying->width == width && !during.selected.width);
        window_output_request_size({});
    }
    w->size = {w->limit_resizes ? width - 32 : width, height};
    if (w->limit_resizes) --w->limit_resizes;
    return true;
}
bool SDL_RestoreWindow(SDL_Window *w) { w->flags &= ~SDL_WINDOW_MAXIMIZED; return true; }
bool SDL_MaximizeWindow(SDL_Window *w) { w->flags |= SDL_WINDOW_MAXIMIZED; return true; }
bool SDL_SyncWindow(SDL_Window *w) {
    if (w->flags & SDL_WINDOW_FULLSCREEN) {
        const auto *mode = SDL_GetCurrentDisplayMode(w->display);
        w->size = {mode->w, mode->h};
    }
    return true;
}
}

int main() {
    FILE *capture = tmpfile();
    assert(capture && _dup2(_fileno(capture), _fileno(stderr)) == 0);
    long offset = 0;
    auto logs = [&] {
        fflush(stderr);
        assert(fseek(capture, 0, SEEK_END) == 0);
        long end = ftell(capture);
        assert(end >= offset && fseek(capture, offset, SEEK_SET) == 0);
        std::string value(end - offset, '\0');
        assert(fread(value.data(), 1, value.size(), capture) == value.size());
        offset = end;
        return value;
    };
    auto logged = [&](const char *expected) { assert(logs() == expected); };
    auto has_size = [](int w, int h) {
        for (auto size : window_output_snapshot().sizes)
            if (size.width == w && size.height == h) return true;
        return false;
    };
    auto refresh = [](SDL_Window *w) {
        window_output_display_changed();
        window_output_apply(w);
    };
    SDL_Window window;
    auto size = [&](int w, int h) { assert(window.size.width == w && window.size.height == h); };
    auto choose = [&](int w, int h) {
        window_output_request_size({w, h});
        window_output_apply(&window);
    };
    auto fullscreen = [&](bool fs) {
        window_output_request_fullscreen(fs);
        window_output_apply(&window);
    };

    window_output_apply(&window);
    size(1280, 720);
    assert(window_output_snapshot().sizes.size() == 3 && has_size(640, 480));
    assert(!has_size(2560, 1440) && !has_size(3440, 1440));
    logged("");
    choose(1920, 1080);
    size(1920, 1080);
    assert(saved.width == 1920 && fullscreen_mode_changes == 0);
    logged("[display] Output applied (request): windowed 1920x1080 px\n");
    choose(2560, 1440);
    assert(saved.width == 1920 && window_output_snapshot().status == OutputStatus::Unavailable);
    size(1920, 1080);
    assert(!window_output_snapshot().applying);
    assert(window_size_changes == 1);
    logged("");

    window.limit_resizes = 1;
    choose(1280, 720);
    assert(saved.width == 1920 && save_count == 1 && window_output_snapshot().status == OutputStatus::Rejected);
    size(1920, 1080);
    assert(!window_output_snapshot().applying && window_output_snapshot().selected.width == 1920);
    logged("[display] Couldn't apply output resolution (request): test window operation failed\n"
           "[display] Output rolled back (request): windowed 1920x1080 px\n");

    window.display = 2;
    window_output_apply(&window);
    assert(window_output_snapshot().sizes.size() == 2 && !window_output_snapshot().selected.width);
    assert(saved.width == 1920 && window_output_snapshot().status == OutputStatus::Unavailable);
    size(1280, 720);
    logged("[display] Output applied (display change, automatic fallback): windowed 1280x720 px\n");
    window.display = 1;
    window_output_apply(&window);
    assert(window_output_snapshot().selected.width == 1920);
    size(1920, 1080);
    logged("[display] Output applied (display change): windowed 1920x1080 px\n");
    const unsigned before_refresh = window_size_changes;
    refresh(&window);
    assert(window_size_changes == before_refresh);
    logged("");

    choose(0, 0);
    assert(!saved.width);
    size(1280, 720);
    logged("[display] Output applied (request): windowed 1280x720 px\n");
    fullscreen(true);
    assert(window_output_snapshot().fullscreen && saved_fullscreen && !window.mode);
    assert(!window_output_fullscreen_size().width);
    size(2560, 1440);
    assert(window_output_snapshot().sizes.size() == 5 && has_size(2560, 1440) && has_size(3440, 1440));
    logged("[display] Output applied (request): borderless 2560x1440 px\n");
    const auto before_fixed = fullscreen_changes;
    choose(3440, 1440);
    assert(!window.mode && window_output_fullscreen_size().width == 3440);
    assert(fullscreen_changes == before_fixed && fullscreen_mode_changes == 0);
    size(2560, 1440);
    logged("[display] Output applied (request): borderless 2560x1440 px\n");
    window.fail_fullscreen = true;
    fullscreen(false);
    assert(!window.mode && saved_fullscreen && saved.width == 3440 && window_output_fullscreen_size().width == 3440);
    assert(window_output_snapshot().status == OutputStatus::Rejected);
    size(2560, 1440);
    logged("[display] Couldn't apply output resolution (request): test window operation failed\n"
           "[display] Output rolled back (request): borderless 2560x1440 px\n");

    wide_connected = false;
    refresh(&window);
    assert(window_output_snapshot().fullscreen && !window.mode && saved.width == 3440 && !window_output_fullscreen_size().width);
    size(2560, 1440);
    logged("[display] Output applied (recovery, automatic fallback): borderless 2560x1440 px\n");
    wide_connected = true;
    refresh(&window);
    assert(!window.mode && window_output_fullscreen_size().width == 3440);
    logged("[display] Output applied (recovery): borderless 2560x1440 px\n");
    fullscreen(false);
    assert(!window.mode && !saved_fullscreen && !window_output_snapshot().fullscreen);
    assert(saved.width == 3440 && !window_output_snapshot().selected.width);
    assert(!has_size(3440, 1440));
    size(1280, 720);
    logged("[display] Output applied (request, automatic fallback): windowed 1280x720 px\n");
    fullscreen(true);
    assert(!window.mode && saved_fullscreen && saved.width == 3440);
    logged("[display] Output applied (request): borderless 2560x1440 px\n");
    choose(1920, 1080);
    assert(window_output_fullscreen_size().width == 1920 && window_output_fullscreen_size().height == 1080);
    logged("[display] Output applied (request): borderless 2560x1440 px\n");
    fullscreen(false);
    size(1920, 1080);
    assert(!saved_fullscreen && saved.width == 1920 && window_output_snapshot().selected.width == 1920);
    assert(!window_output_fullscreen_size().width);
    logged("[display] Output applied (request): windowed 1920x1080 px\n");
    fullscreen(true);
    logged("[display] Output applied (request): borderless 2560x1440 px\n");
    window.restored_display = 2;
    fullscreen(false);
    assert(window.display == 2 && !saved_fullscreen && saved.width == 1920 && !has_size(1920, 1080));
    size(1280, 720);
    logged("[display] Output applied (request, automatic fallback): windowed 1280x720 px\n");
    refresh(&window);
    logged("");

    SDL_Window startup;
    saved_fullscreen = true;
    window_output_apply(&startup);
    assert(startup.size.width == 2560 && window_output_fullscreen_size().width == 1920);
    logged("[display] Output applied (startup): borderless 2560x1440 px\n");
    window_output_request_size({});
    window_output_apply(&startup);
    assert(!saved.width && !window_output_fullscreen_size().width && startup.size.width == 2560);
    logged("[display] Output applied (request): borderless 2560x1440 px\n");
    saved_fullscreen = false;

    SDL_Window dense;
    dense.density = 2.0f;
    usable1 = {100, 200, 1296, 759};
    saved = {2560, 1440};
    window_output_apply(&dense);
    assert(has_size(2560, 1440) && !has_size(3440, 1440));
    assert(dense.size.width == 1280 && dense.size.height == 720 && window_output_snapshot().selected.width == 2560);
    logged("[display] Output applied (startup): windowed 2560x1440 px\n");
    --usable1.w;
    refresh(&dense);
    assert(dense.size.width == 1279 && !has_size(2560, 1440) && saved.width == 2560);
    logged("[display] Output applied (recovery, automatic fallback): windowed 2558x1440 px\n");
    dense.borders_available = false;
    refresh(&dense);
    assert(has_size(2560, 1440) && has_size(3440, 1440));
    assert(dense.size.width == 1280);
    logged("[display] Output applied (recovery): windowed 2560x1440 px\n");
    dense.bounds_available = false;
    dense.borders_available = true;
    refresh(&dense);
    assert(has_size(3440, 1440));
    logged("");
    dense.density_available = false;
    refresh(&dense);
    assert(has_size(3440, 1440));
    logged("");

    SDL_Window fallback;
    usable1 = {0, 0, 2560, 1400};
    saved = {1920, 1080};
    window_output_apply(&fallback);
    logged("[display] Output applied (startup): windowed 1920x1080 px\n");
    fallback.limit_resizes = 2;
    window_output_request_size({640, 480});
    window_output_apply(&fallback);
    assert(fallback.size.width == 1280 && saved.width == 1920 && !window_output_snapshot().selected.width);
    assert(window_output_snapshot().status == OutputStatus::Rejected);
    logged("[display] Couldn't apply output resolution (request): test window operation failed\n"
           "[display] Output applied (request, automatic fallback): windowed 1280x720 px\n");

    SDL_Window hidden;
    hidden.flags = SDL_WINDOW_HIDDEN;
    window_output_apply(&hidden);
    assert(hidden.size.width == 1280);
    logged("");
    // Queue Automatic while SDL is still applying the fixed size.
    hidden.request_auto_during_resize = true;
    window_output_request_size({1920, 1080});
    auto queued = window_output_snapshot();
    assert(queued.applying && queued.applying->width == 1920 && !queued.selected.width);
    window_output_apply(&hidden);
    assert(hidden.size.width == 1920 && hidden.flags == SDL_WINDOW_HIDDEN);
    logged("[display] Output applied (request): windowed 1920x1080 px\n");
    auto next = window_output_snapshot();
    assert(next.applying && !next.applying->width && next.selected.width == 1920);
    window_output_apply(&hidden);
    assert(!window_output_snapshot().applying && !window_output_snapshot().selected.width);
    logged("[display] Output applied (request): windowed 1280x720 px\n");
    unsigned before_failed_fullscreen = fullscreen_changes;
    window_output_request_fullscreen(true);
    window_output_apply(&hidden);
    assert(hidden.flags == SDL_WINDOW_HIDDEN && !saved_fullscreen);
    assert(fullscreen_changes == before_failed_fullscreen);
    logged("");
    // The physical drawable may have a different size or aspect from the game canvas.
    double x = 440, y = 0, w = 2560, h = 1440;
    assert(!output_fit_canvas(1720, 900, 3440, 1440, &x, &y, &w, &h));
    assert(x == 220 && y == 90 && w == 1280 && h == 720);
    assert(output_fit_canvas(1720, 900, 1720, 900, &x, &y, &w, &h));
    assert(x == 220 && y == 90 && w == 1280 && h == 720);
    x = 320; y = 120; w = 640; h = 480;
    assert(output_fit_canvas(2560, 1440, 1280, 720, &x, &y, &w, &h));
    assert(x == 640 && y == 240 && w == 1280 && h == 960);
    x = 0; y = 0; w = 1920; h = 1080;
    assert(!output_fit_canvas(3440, 1440, 1920, 1080, &x, &y, &w, &h));
    assert(x == 440 && y == 0 && w == 2560 && h == 1440);
    x = 0; y = 0; w = 1280; h = 720;
    assert(!output_fit_canvas(2561, 1440, 1280, 720, &x, &y, &w, &h));
    assert(x == 0.5 && y == 0 && w == 2560 && h == 1440);

    // Dynamic resolution pauses during background shader builds without starving or stalling indefinitely.
    g_settings.res_mode = RES_DYNAMIC;
    g_settings.upscaler = UPSCALE_BILINEAR;
    OutScale os{};
    double now = 1.0;
    // 1. Slow frames while paused (under the 120 s cap) do not lower dynamic resolution.
    output_scale_set_dynamic_paused(true);
    for (int i = 0; i < 90; i++, now += 0.025) output_scale(3840, 2160, false, now, -1, &os);
    assert(fabs(output_scale_dynamic_factor() - 1.0) < 1e-9);
    // 2. Unpausing into steady 60 fps holds 1.00.
    output_scale_set_dynamic_paused(false);
    for (int i = 0; i < 30; i++, now += 1.0 / 60.0) output_scale(3840, 2160, false, now, -1, &os);
    assert(fabs(output_scale_dynamic_factor() - 1.0) < 1e-9);
    // 3. Repeated short pauses during sustained slow frames do not starve step-down.
    for (int r = 0; r < 4; r++) {
        output_scale_set_dynamic_paused(false);
        for (int i = 0; i < 10; i++, now += 0.025) output_scale(3840, 2160, false, now, -1, &os);
        output_scale_set_dynamic_paused(true);
        for (int i = 0; i < 3; i++, now += 0.025) output_scale(3840, 2160, false, now, -1, &os);
    }
    output_scale_set_dynamic_paused(false);
    assert(output_scale_dynamic_factor() < 0.95);
    // 4. A continuous pause past the 120 s cap resumes normal sampling and steps down if still slow.
    double before_cap = output_scale_dynamic_factor();
    output_scale_set_dynamic_paused(true);
    for (int i = 0; i < 4860; i++, now += 0.025) output_scale(3840, 2160, false, now, -1, &os);
    assert(output_scale_dynamic_factor() < before_cap - 0.04);
    output_scale_set_dynamic_paused(false);

    // Back to 1.00 (GPU headroom) before the next checks.
    output_scale_set_dynamic_paused(false);
    for (int i = 0; i < 4000 && output_scale_dynamic_factor() < 1.0; i++, now += 1.0 / 60.0)
        output_scale(3840, 2160, false, now, 5.0, &os);
    assert(fabs(output_scale_dynamic_factor() - 1.0) < 1e-9);
    now += 5.0;
    output_scale(3840, 2160, false, now, 5.0, &os);  // (the gap is ignored: the next frame starts a new window)
    logs();

    // Dynamic resolution scales its frame-time and GPU-time thresholds to the 30 fps cap.
    g_settings.res_mode = RES_DYNAMIC;
    g_settings.upscaler = UPSCALE_FSR1;
    test_frame_rate = 30;
    auto step_dyn = [&](int frames, double dt_ms, double gpu_ms) {
        for (int i = 0; i < frames; ++i) {
            now += dt_ms / 1000.0;
            output_scale(1280, 720, false, now, gpu_ms, &os);
        }
    };
    step_dyn(60, 33.3, -1.0);  // steady 30 fps holds 1.00
    assert(std::fabs(output_scale_dynamic_factor() - 1.0) < 1e-6);
    step_dyn(30, 33.3, 20.0);  // steady 30 fps with 20 ms GPU holds 1.00 (< 29 ms)
    assert(std::fabs(output_scale_dynamic_factor() - 1.0) < 1e-6);
    logged("");
    step_dyn(15, 38.0, -1.0);  // > 34.8 ms drops 0.05
    assert(std::fabs(output_scale_dynamic_factor() - 0.95) < 1e-6);
    now += 2.0;  // past 1.5 s cooldown
    step_dyn(1, 33.3, -1.0);  // > 250 ms gap ignored; primes g_last_t
    step_dyn(15, 46.0, -1.0);  // > 44.0 ms drops 0.10
    assert(std::fabs(output_scale_dynamic_factor() - 0.85) < 1e-6);
    now += 2.0;
    step_dyn(1, 33.3, 18.0);
    step_dyn(60, 33.3, 18.0);  // 4 windows with gpu < 21.0 ms raises 0.05
    assert(std::fabs(output_scale_dynamic_factor() - 0.90) < 1e-6);

    // Switching to 60 fps resets the accumulator and keeps the original 60 fps thresholds.
    test_frame_rate = 60;
    now += 2.0;
    step_dyn(1, 16.7, -1.0);
    step_dyn(30, 16.7, -1.0);
    assert(std::fabs(output_scale_dynamic_factor() - 0.90) < 1e-6);
    step_dyn(30, 18.0, -1.0);  // > 17.4 ms drops 0.05
    assert(std::fabs(output_scale_dynamic_factor() - 0.85) < 1e-6);
    now += 2.0;
    step_dyn(1, 16.7, -1.0);
    step_dyn(30, 24.0, -1.0);  // > 22.0 ms drops 0.10
    assert(std::fabs(output_scale_dynamic_factor() - 0.75) < 1e-6);

    // Higher targets (e.g. 120 fps) scale proportionally (8.7 ms / 11.0 ms, 60-frame window).
    test_frame_rate = 120;
    now += 2.0;
    step_dyn(1, 8.33, -1.0);
    step_dyn(60, 8.33, -1.0);  // steady 120 fps holds 0.75
    assert(std::fabs(output_scale_dynamic_factor() - 0.75) < 1e-6);
    step_dyn(60, 9.0, -1.0);   // > 8.7 ms drops 0.05
    assert(std::fabs(output_scale_dynamic_factor() - 0.70) < 1e-6);
    now += 2.0;
    step_dyn(1, 8.33, 5.0);
    step_dyn(240, 8.33, 5.0);  // 4 windows with gpu < 5.25 ms raises 0.05
    assert(std::fabs(output_scale_dynamic_factor() - 0.75) < 1e-6);
    puts("test_window_output: passed");
}
