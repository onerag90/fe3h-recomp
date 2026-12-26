#include "window_output.h"

#ifdef _WIN32
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>

static bool same_size(OutputSize a, OutputSize b) {
    return a.width == b.width && a.height == b.height;
}

static OutputSize pixel_size(const SDL_DisplayMode &mode) {
    double density = mode.pixel_density > 0 ? mode.pixel_density : 1;
    double width = mode.w * density, height = mode.h * density;
    if (!(width >= 1 && height >= 1 && width <= OUTPUT_MAX_DIMENSION && height <= OUTPUT_MAX_DIMENSION)) return {};
    return {(int)lround(width), (int)lround(height)};
}

static std::vector<OutputSize> display_sizes(SDL_DisplayID display) {
    std::vector<OutputSize> result;
    if (!display) return result;
    int count = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(display, &count);
    if (!modes) return result;
    for (int i = 0; i < count; ++i) {
        auto size = pixel_size(*modes[i]);
        if (size.width) result.push_back(size);
    }
    SDL_free(modes);
    return result;
}

static bool has_size(const std::vector<OutputSize> &sizes, OutputSize size) {
    return std::any_of(sizes.begin(), sizes.end(), [&](OutputSize candidate) { return same_size(candidate, size); });
}

struct Requests {
    std::optional<OutputSize> size;
    std::optional<bool> fullscreen;
};

static std::mutex selection_mutex;
static Requests requests;
static WindowOutput snapshot;
static bool refresh_choices = true;  // main thread only

WindowOutput window_output_snapshot() {
    std::lock_guard lock(selection_mutex);
    return snapshot;
}

OutputSize window_output_fullscreen_size(void) {
    std::lock_guard lock(selection_mutex);
    return snapshot.fullscreen ? snapshot.selected : OutputSize{};
}

void window_output_request_size(OutputSize size) {
    std::lock_guard lock(selection_mutex);
    requests.size = size;
    snapshot.applying = size;
}

void window_output_request_fullscreen(bool fullscreen) {
    std::lock_guard lock(selection_mutex);
    requests.fullscreen = fullscreen;
}

void window_output_display_changed() { refresh_choices = true; }

static bool is_fullscreen(SDL_Window *window) {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
}

static OutputSize window_size(SDL_Window *window) {
    OutputSize size{};
    SDL_GetWindowSize(window, &size.width, &size.height);
    return size;
}

static OutputSize logical_size(OutputSize pixels, float density) {
    if (!(density > 0)) return {};
    double w = pixels.width / (double)density, h = pixels.height / (double)density;
    if (!(w >= 0.5 && h >= 0.5 && w <= INT_MAX && h <= INT_MAX)) return {};
    return {(int)lround(w), (int)lround(h)};
}

struct WindowFit {
    float density;
    std::optional<OutputSize> client_limit;

    bool allows(OutputSize pixels) const {
        if (!client_limit) return true;
        auto size = logical_size(pixels, density);
        return size.width && size.width <= client_limit->width && size.height <= client_limit->height;
    }

    OutputSize constrain(OutputSize size) const {
        if (!client_limit) return size;
        if (!client_limit->width || !client_limit->height) return {};
        return {std::min(size.width, client_limit->width), std::min(size.height, client_limit->height)};
    }
};

// Usable bounds and decorations are in SDL screen coordinates. Convert the physical client size
// just as SDL_SetWindowSize expects it. Missing geometry leaves the choice to SDL and the apply check.
static WindowFit window_fit(SDL_Window *window, SDL_DisplayID display) {
    WindowFit fit{SDL_GetWindowPixelDensity(window), {}};
    SDL_Rect bounds;
    int top, left, bottom, right;
    if (fit.density > 0 && std::isfinite(fit.density) && display &&
        SDL_GetDisplayUsableBounds(display, &bounds) && bounds.w > 0 && bounds.h > 0 &&
        SDL_GetWindowBordersSize(window, &top, &left, &bottom, &right) &&
        top >= 0 && left >= 0 && bottom >= 0 && right >= 0)
        fit.client_limit = OutputSize{(int)std::max<int64_t>(0, (int64_t)bounds.w - left - right),
                                      (int)std::max<int64_t>(0, (int64_t)bounds.h - top - bottom)};
    return fit;
}

static bool window_pixels_are(SDL_Window *window, OutputSize expected) {
    OutputSize size{};
    return SDL_GetWindowSizeInPixels(window, &size.width, &size.height) && same_size(size, expected);
}

static bool enter_windowed(SDL_Window *window, bool &applied) {
    if (is_fullscreen(window)) {
        if (!SDL_SetWindowFullscreen(window, false) || !SDL_SyncWindow(window) || is_fullscreen(window)) return false;
        applied = true;
    }
    if (SDL_GetWindowFullscreenMode(window)) {
        if (!SDL_SetWindowFullscreenMode(window, nullptr)) return false;
        applied = true;
    }
    return true;
}

// Fullscreen always uses the desktop. A fixed pixel size sets the client size in windowed mode.
// `automatic_size` is in logical units and is used when returning to the last ordinary window size.
static bool apply_output(SDL_Window *window, bool fullscreen, OutputSize pixels, OutputSize automatic_size,
                         bool &applied) {
    if (fullscreen) {
        const bool had_mode = SDL_GetWindowFullscreenMode(window) != nullptr;
        if (had_mode && !SDL_SetWindowFullscreenMode(window, nullptr)) return false;
        if (!had_mode && is_fullscreen(window)) return true;
        if ((!is_fullscreen(window) && !SDL_SetWindowFullscreen(window, true)) ||
            !SDL_SyncWindow(window) || !is_fullscreen(window) || SDL_GetWindowFullscreenMode(window)) return false;
        applied = true;
        return true;
    }
    if (!enter_windowed(window, applied)) return false;
    if (!pixels.width && !automatic_size.width) return true;
    if ((SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) &&
        (!SDL_RestoreWindow(window) || !SDL_SyncWindow(window))) return false;
    OutputSize size = pixels.width ? logical_size(pixels, SDL_GetWindowPixelDensity(window)) : automatic_size;
    if (size.width < 1 || size.height < 1 || !SDL_SetWindowSize(window, size.width, size.height) || !SDL_SyncWindow(window))
        return false;
    applied = true;
    return pixels.width ? window_pixels_are(window, pixels) : same_size(window_size(window), size);
}

static void log_output(SDL_Window *window, const char *outcome, const char *reason, bool automatic_fallback = false) {
    const bool fullscreen = is_fullscreen(window);
    const char *kind = !fullscreen ? "windowed" : SDL_GetWindowFullscreenMode(window) ? "exclusive" : "borderless";
    OutputSize pixels{};
    if (SDL_GetWindowSizeInPixels(window, &pixels.width, &pixels.height))
        fprintf(stderr, "[display] Output %s (%s%s): %s %dx%d px\n", outcome, reason,
                automatic_fallback ? ", automatic fallback" : "", kind, pixels.width, pixels.height);
    else
        fprintf(stderr, "[display] Output %s (%s%s): %s\n", outcome, reason,
                automatic_fallback ? ", automatic fallback" : "", kind);
}

void window_output_apply(SDL_Window *window) {
    static SDL_Window *previous_window = nullptr;
    static SDL_DisplayID previous_display = 0;
    static OutputSize selected{}, ordinary_window_size{};
    static OutputStatus status = OutputStatus::Ready;
    static bool overridden_at_boot, saved_size_available;
    const bool first = previous_window != window;
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    const bool moved = display != previous_display;
    Requests request;
    {
        std::lock_guard lock(selection_mutex);
        request = requests;
        requests = {};
    }
    if (!first && !moved && !refresh_choices && !request.size && !request.fullscreen) return;
    refresh_choices = false;
    previous_window = window;
    previous_display = display;

    const bool was_fullscreen = is_fullscreen(window);
    const auto old_size = window_size(window);
    const bool was_maximized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
    const bool hidden = (SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) != 0;
    if (first || (!selected.width && !was_fullscreen && !was_maximized)) ordinary_window_size = old_size;
    if (first) {
        selected = {};
        status = OutputStatus::Ready;
        overridden_at_boot = hidden || getenv("LARECOMP_WINDOW");
        saved_size_available = false;
    }

    auto sizes = display_sizes(display);
    const bool want_fullscreen = request.fullscreen.value_or(first || moved ? settings_fullscreen() : was_fullscreen);
    auto fit = !was_fullscreen && !want_fullscreen ? window_fit(window, display) : WindowFit{};
    const auto available = [&](OutputSize size) { return fit.allows(size) && has_size(sizes, size); };
    const OutputSize saved = settings_output_size();
    const bool bad_request = request.size && request.size->width && !available(*request.size);
    if (bad_request) request.size.reset();
    const bool requested = request.size.has_value() || request.fullscreen.has_value();
    if (requested) overridden_at_boot = false;
    const OutputSize preferred = request.size.value_or(saved);
    bool fixed = available(preferred);
    const bool allowed = !hidden || !want_fullscreen;
    const bool needs_recovery = moved || (preferred.width && (fixed != saved_size_available));
    if (!overridden_at_boot && (first || requested || needs_recovery)) {
        const char *reason = requested ? "request" : first ? "startup" : moved ? "display change" : "recovery";
        if (!allowed) {
            status = OutputStatus::Rejected;
        } else {
            bool applied = false, ready = true;
            if (!want_fullscreen && was_fullscreen) {
                ready = enter_windowed(window, applied);
                if (ready) {
                    const SDL_DisplayID restored_display = SDL_GetDisplayForWindow(window);
                    fit = window_fit(window, restored_display);
                    if (restored_display != display) sizes = display_sizes(restored_display);
                    fixed = available(preferred);
                }
            }
            const bool missing = preferred.width && !fixed;
            OutputSize restore_size{};
            if (ready && !fixed && !want_fullscreen &&
                (selected.width || was_fullscreen) && !(SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED)) {
                restore_size = fit.constrain(ordinary_window_size);
                if (same_size(window_size(window), restore_size)) restore_size = {};
            }
            if (ready && apply_output(window, want_fullscreen, fixed ? preferred : OutputSize{}, restore_size, applied)) {
                bool changed = !same_size(selected, fixed ? preferred : OutputSize{});
                selected = fixed ? preferred : OutputSize{};
                status = missing ? OutputStatus::Unavailable : OutputStatus::Ready;
                if (request.size && !missing) settings_set_output_size(preferred);
                if (request.fullscreen) settings_set_fullscreen(want_fullscreen);
                if ((request.size && !missing) || request.fullscreen) settings_save();
                if (applied || changed || missing) log_output(window, applied || changed ? "applied" : "kept", reason, missing);
            } else {
                fprintf(stderr, "[display] Couldn't apply output resolution (%s): %s\n", reason, SDL_GetError());
                bool recovered = false;
                bool restored = apply_output(window, was_fullscreen, {},
                                             was_fullscreen ? OutputSize{} : old_size, recovered);
                if (restored && was_maximized && !was_fullscreen)
                    restored = SDL_MaximizeWindow(window) && SDL_SyncWindow(window) &&
                               (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED);
                if (restored) log_output(window, "rolled back", reason);
                else if (enter_windowed(window, recovered) &&
                         apply_output(window, false, {},
                                      window_fit(window, SDL_GetDisplayForWindow(window)).constrain(ordinary_window_size), recovered))
                    log_output(window, "applied", reason, true);
                else
                    fprintf(stderr, "[display] Couldn't restore Automatic (%s): %s\n", reason, SDL_GetError());
                if (!restored || moved) selected = {};
                status = OutputStatus::Rejected;
            }
        }
    }
    if (bad_request && status != OutputStatus::Rejected) status = OutputStatus::Unavailable;

    WindowOutput next;
    next.fullscreen = is_fullscreen(window);
    const SDL_DisplayID actual_display = SDL_GetDisplayForWindow(window);
    if (actual_display != display) previous_display = actual_display;
    if (actual_display != display || (was_fullscreen && !next.fullscreen)) sizes = display_sizes(actual_display);
    const auto current_fit = next.fullscreen ? WindowFit{} : window_fit(window, actual_display);
    for (const auto &size : sizes) {
        if (current_fit.allows(size)) next.sizes.push_back(size);
    }
    const OutputSize preference = settings_output_size();
    saved_size_available = has_size(next.sizes, preference);
    std::sort(next.sizes.begin(), next.sizes.end(), [](OutputSize a, OutputSize b) {
        return a.width != b.width ? a.width < b.width : a.height < b.height;
    });
    next.sizes.erase(std::unique(next.sizes.begin(), next.sizes.end(), same_size), next.sizes.end());
    next.selected = selected;
    next.status = status;
    std::lock_guard lock(selection_mutex);
    next.applying = requests.size;  // A newer request may have arrived during the SDL calls.
    snapshot = std::move(next);
}
#endif
