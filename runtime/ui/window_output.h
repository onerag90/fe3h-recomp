#pragma once

#ifdef _WIN32
#include <SDL3/SDL_video.h>

#ifdef __cplusplus
extern "C" {
#endif
#include "../settings.h"

// Fixed game output while borderless. Zero follows the drawable size.
OutputSize window_output_fullscreen_size(void);
#ifdef __cplusplus
}

#include <optional>
#include <vector>

enum class OutputStatus { Ready, Unavailable, Rejected };

struct WindowOutput {
    std::vector<OutputSize> sizes;
    OutputSize selected{};
    std::optional<OutputSize> applying;  // Menu preview only. {0, 0} requests Automatic.
    OutputStatus status = OutputStatus::Ready;
    bool fullscreen = false;
};

// The main thread owns display enumeration and all SDL window calls.
void window_output_apply(SDL_Window *window);
void window_output_display_changed();

// The overlay uses a snapshot and queues requests without calling SDL video APIs.
WindowOutput window_output_snapshot();
void window_output_request_size(OutputSize size);
void window_output_request_fullscreen(bool fullscreen);
#endif
#endif
