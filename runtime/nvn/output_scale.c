// Output resolution, shared by the Metal and Vulkan backends (each calls output_scale() once per presented frame).
// Render targets the game sizes for the Switch's 1920x1080 screen are allocated at (sx, sy) times their size; the
// image is then drawn into (vx, vy, vw, vh) of the window. Video tab "Internal resolution" (g_settings.res_mode):
//   Match display  render at the window's own pixel size (default)
//   1x .. 4x       N times the Switch's docked image: 1080 lines x N (wide windows keep their shape: 32:9 at 2x =
//                  7680 x 2160); capped to the GPU's 16384-pixel texture limit
//   .75x / .50x / .25x  of Match display (scaled up to the window - with MetalFX on macOS when chosen)
//   150% / 200%    of Match display: supersampling, shrunk to the window (exec.c post_process: area filter, then
//                  sharpening) - smooth edges at any display size, where Match display has only SMAA
//   Dynamic        Match display, lowered in steps while the GPU can't hold the target frame rate and raised again
//                  when it can (each change reallocates the render targets: a short hitch, so it changes rarely, with
//                  hysteresis)
// Test overrides: LARECOMP_SCALE=<f> (render height = 1080 x f), LARECOMP_WIDE_TEST=<f> (forced shape).
#include <math.h>
#include <stdlib.h>

#include "../hle.h"
#include "../settings.h"
#include "output_scale.h"
#if defined(_WIN32) || (defined(__linux__) && defined(FSR3_NATIVE_LINUX))
#include "vulkan/upscale.h"
#endif

#define MAX_TEX 16384.0

// Dynamic resolution: a factor on the Match display scale, 0.5 .. 1 in 0.05 steps.
static double g_dyn = 1.0;
static double g_dyn_gpu_sum, g_dyn_dt_sum, g_last_t;
static int g_dyn_n, g_dyn_gpu_n, g_dyn_good;
#define DYN_PAUSE_MAX_S 120.0

static double g_dyn_cool_until, g_dyn_probe_wait = 5.0, g_dyn_probe_at;
static double g_dyn_last_raise = -100;
static int g_dyn_fps = 60;
static bool g_dyn_paused;
static double g_dyn_pause_since = -1.0;

void output_scale_set_dynamic_paused(bool paused) {
    g_dyn_paused = paused;
    if (!paused) g_dyn_pause_since = -1.0;
}

static void dyn_update(double now, double gpu_ms) {
    if (g_dyn_paused) {
        if (g_dyn_pause_since < 0) g_dyn_pause_since = now;
        if (now - g_dyn_pause_since < DYN_PAUSE_MAX_S) {
            g_last_t = now;
            return;
        }
    }
    int fps = rt_fe3h_presented_frame_rate();  // (30 on the title and loading screens with 90 / 120)
    if (fps != g_dyn_fps) {
        g_dyn_fps = fps;
        g_dyn_dt_sum = g_dyn_gpu_sum = 0;
        g_dyn_n = g_dyn_gpu_n = g_dyn_good = 0;
    }
    double mult = 60.0 / fps;
    int window = fps / 2;
    if (window < 1) window = 1;
    double dt = g_last_t > 0 ? (now - g_last_t) * 1000.0 : 16.7 * mult;
    g_last_t = now;
    if (dt > 250) return;  // (loading, menus, a stall: not the GPU's steady state)
    g_dyn_dt_sum += dt;
    g_dyn_n++;
    if (gpu_ms >= 0) { g_dyn_gpu_sum += gpu_ms; g_dyn_gpu_n++; }
    if (g_dyn_n < window) return;  // decide every ~half second
    double avg_dt = g_dyn_dt_sum / g_dyn_n, avg_gpu = g_dyn_gpu_n ? g_dyn_gpu_sum / g_dyn_gpu_n : -1;
    g_dyn_dt_sum = g_dyn_gpu_sum = 0;
    g_dyn_n = g_dyn_gpu_n = 0;
    if (now < g_dyn_cool_until) return;
    double prev = g_dyn;
    bool slow = avg_dt > 17.4 * mult || (avg_gpu >= 0 && avg_gpu > 14.5 * mult);
    if (slow) {
        g_dyn = fmax(0.5, g_dyn - (avg_dt > 22.0 * mult ? 0.1 : 0.05));
        g_dyn_good = 0;
        if (now - g_dyn_last_raise < 3.0) g_dyn_probe_wait = fmin(g_dyn_probe_wait * 2, 60.0);  // raised too eagerly
    } else if (g_dyn < 1.0) {
        g_dyn_good++;
        // with GPU timing: raise when there is clear headroom; without (Vulkan): probe upwards now and then
        bool room = avg_gpu >= 0 ? avg_gpu < 10.5 * mult && g_dyn_good >= 4 : now >= g_dyn_probe_at && g_dyn_good >= 2 * (int)g_dyn_probe_wait;
        if (room) { g_dyn = fmin(1.0, g_dyn + 0.05); g_dyn_good = 0; g_dyn_last_raise = now; g_dyn_probe_at = now + g_dyn_probe_wait; }
    }
    g_dyn = round(g_dyn * 20) / 20;
    if (g_dyn != prev) {
        g_dyn_cool_until = now + 1.5;
        LOG("[dynres] %.2f -> %.2f (frame %.1f ms, gpu %.1f ms)\n", prev, g_dyn, avg_dt, avg_gpu);
    }
}

double output_scale_dynamic_factor(void) { return g_dyn; }

bool output_fit_canvas(double dw, double dh, double ow, double oh, double *vx, double *vy, double *vw, double *vh) {
    if (dw == ow && dh == oh) return true;
    double scale = fmin(dw / ow, dh / oh);
    *vx = (dw - ow * scale) / 2 + *vx * scale;
    *vy = (dh - oh * scale) / 2 + *vy * scale;
    *vw *= scale;
    *vh *= scale;
    return scale == floor(scale) && *vx == floor(*vx) && *vy == floor(*vy);
}

bool output_integer_viewport(unsigned rw, unsigned rh, float crop[4], double *vx, double *vy, double *vw, double *vh) {
    if (g_settings.upscaler != UPSCALE_INTEGER || g_settings.res_mode == RES_DYNAMIC) return false;
    // Select texels whose centers lie inside the intended crop, then align the UVs to their edges.
    int x0 = (int)ceil((double)crop[0] * rw - 0.5);
    int y0 = (int)ceil((double)crop[1] * rh - 0.5);
    int cw = (int)ceil(((double)crop[0] + crop[2]) * rw - 0.5) - x0;
    int ch = (int)ceil(((double)crop[1] + crop[3]) * rh - 0.5) - y0;
    if (cw <= 0 || ch <= 0) return false;
    // Round the viewport edges to device pixels before distributing the unused space.
    int left = (int)lround(*vx), top = (int)lround(*vy);
    int width = (int)lround(*vx + *vw) - left, height = (int)lround(*vy + *vh) - top;
    int kx = width / cw, ky = height / ch;
    int k = kx < ky ? kx : ky;
    if (k < 1) return false;
    *vx = left + (width - cw * k) / 2;
    *vy = top + (height - ch * k) / 2;
    *vw = cw * k;
    *vh = ch * k;
    crop[0] = (float)x0 / rw;
    crop[1] = (float)y0 / rh;
    crop[2] = (float)cw / rw;
    crop[3] = (float)ch / rh;
    return true;
}

// Temporal upscalers set the render size from Upscaler quality instead of Internal resolution.
void output_scale(double dw, double dh, bool reshape_allowed, double now, double gpu_ms, OutScale *o) {
    double fit = fmin(dw / 1920.0, dh / 1080.0);
    static double forced = -1, wide_test = -1;
    if (forced < 0) forced = getenv("LARECOMP_SCALE") ? atof(getenv("LARECOMP_SCALE")) : 0;
    if (wide_test < 0) wide_test = getenv("LARECOMP_WIDE_TEST") ? atof(getenv("LARECOMP_WIDE_TEST")) : 0;
    double shape = wide_test > 0 ? wide_test : (dw / dh) / (16.0 / 9.0);
    bool reshape = reshape_allowed && fabs(shape - 1.0) > 0.005;
    if (!reshape) shape = 1.0;
    int u = g_settings.upscaler;
    int quality = u == UPSCALE_XESS ? g_settings.xess_quality : g_settings.ups_quality;
    // render height in units of the Switch's 1080 lines
    double h;
    int mode = g_settings.res_mode;
#if defined(__linux__) && defined(FSR3_NATIVE_LINUX)
    bool use_temporal_scale = UPSCALE_TEMPORAL(u) && (u != UPSCALE_FSR3 || ups_native_fsr3_supported());
#else
    bool use_temporal_scale = UPSCALE_TEMPORAL(u);
#endif
    if (forced > 0) h = forced;
    else if (use_temporal_scale)
        h = (reshape ? dh / 1080.0 : fit) * ups_quality_scale_for(u, quality);
    else if (mode >= 1 && mode <= 8) h = mode;
    else {
        h = reshape ? dh / 1080.0 : fit;  // Match display
        if (mode == RES_DYNAMIC) { dyn_update(now, gpu_ms); h *= g_dyn; }
        else if (mode == RES_Q75) h *= 0.75;
        else if (mode == RES_Q25) h *= 0.25;
        else if (mode == RES_Q50) h *= 0.5;
        else if (mode == RES_S150) h *= 1.5;
        else if (mode == RES_S200) h *= 2.0;
    }
    h = fmax(h, 0.1);  // (.25x of a small window)
    double sx = h * shape, sy = h;
    double cap = fmin(MAX_TEX / (1920.0 * sx), MAX_TEX / (1080.0 * sy));
    if (cap < 1.0) { sx *= cap; sy *= cap; }
    o->sx = sx; o->sy = sy; o->shape = shape;
    // where the image goes in the window: fills it when reshaped, else a fitted 16:9 box
    if (reshape) { o->vw = dw; o->vh = dh; }
    else { o->vw = 1920.0 * fit; o->vh = 1080.0 * fit; }
    if (wide_test > 0) {
        double f2 = fmin(dw / (1920.0 * wide_test), dh / 1080.0);
        o->vw = 1920.0 * wide_test * f2; o->vh = 1080.0 * f2;
    }
#ifdef _WIN32
    if (u == UPSCALE_XESS && forced <= 0 && wide_test <= 0 && o->vw >= 1 && o->vh >= 1) {
        // Match post_process's rounding and output cap. The SDK can round each input dimension separately.
        uint32_t ow = (uint32_t)lround(fmin(o->vw, MAX_TEX));
        uint32_t oh = (uint32_t)lround(fmin(o->vh, MAX_TEX));
        uint32_t iw = 0, ih = 0;
        if (ups_xess_input_size(ow, oh, quality, &iw, &ih) && iw && ih && iw <= ow && ih <= oh) {
            o->sx = iw / 1920.0;
            o->sy = ih / 1080.0;
        }
    }
#endif
    o->vx = (dw - o->vw) / 2; o->vy = (dh - o->vh) / 2;
}
