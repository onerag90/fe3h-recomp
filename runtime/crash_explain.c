// A fatal error, explained to the player: the crash dialog (plat_fatal_notice) says what went wrong in plain words
// and what to do about it; the technical lines (FATAL / exception, backtrace, registers) stay in the log for bug
// reports. Known causes are recognised from what the runtime knows when it stops: the fatal line and where the crash
// was (the game code, FE3H Recomp itself, the graphics driver), plus whether romfs_check_clean() flagged the game
// files at startup. (Upstream LAS Recomp 1061c62, without its font check: FE3H ships no font of its own to import.)
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "paths.h"
#include "platform.h"
#include "rt.h"

static char g_line[512];        // the first fatal line (FATAL message / "access violation accessing 0x10")
static uint64_t g_pc;           // a crash's host pc (0: a FATAL)
static char g_dirty_romfs[200]; // non-empty when romfs_check_clean flagged the game files on this run

void rt_crash_note_dirty_romfs(const char *why) {
    snprintf(g_dirty_romfs, sizeof g_dirty_romfs, "%s", why ? why : "");
}

void rt_fatal_msg(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fprintf(stderr, "FATAL: %s", b);
    if (!g_line[0]) snprintf(g_line, sizeof g_line, "%s", b);
}

void rt_crash_fault(const char *what, uint64_t fa, uint64_t pc) {
    if (!g_line[0]) snprintf(g_line, sizeof g_line, "%s accessing %#llx", what, (unsigned long long)fa);
    if (!g_pc) g_pc = pc;
}

static bool has(const char *s) { return strstr(g_line, s) != NULL; }

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c: inside the game code?

static bool contains_nocase(const char *hay, const char *needle) {  // (no strcasestr on Windows)
    for (; *hay; hay++) {
        size_t i = 0;
        while (needle[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (!needle[i]) return true;
    }
    return false;
}

// The graphics driver's own code (the crash was inside it, not in FE3H Recomp): Vulkan drivers on Windows / Linux
static bool in_gpu_driver(uint64_t pc) {
    char m[512];
    if (!pc || !plat_module_name(pc, m, sizeof m)) return false;
    const char *base = m;  // the file name only: a folder name like C:\Users\Sigdel\ mustn't match "igd"
    for (const char *p = m; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    static const char *const drivers[] = {"nvoglv", "nvgpucomp", "nvwgf", "libnvidia", "amdvlk", "amdxc", "atiumd",
                                          "atig6", "igvk", "igc64", "igd", "libvulkan_radeon", "libvulkan_intel",
                                          "libvulkan_nouveau", "libvulkan_lvp", "libvulkan_virtio", "libLLVM",
                                          "radeonsi"};
    for (size_t i = 0; i < sizeof drivers / sizeof *drivers; i++)
        if (contains_nocase(base, drivers[i])) return true;
    return false;
}

static void explain_game_crash(char *what, size_t n, const char *report) {
    if (g_dirty_romfs[0])
        snprintf(what, n,
                 "Your game files aren't a clean 1.2.0 copy (%s), which can cause crashes. "
                 "Set up a clean 1.2.0 copy again (put mods in extracted/mods, not extracted/romfs; back up "
                 "extracted/dlc first if you placed DLC there manually). If it still crashes on a clean copy, "
                 "please report it on the project's issue page and attach the log file below. "
                 "Your progress up to your last save or autosave is safe.", g_dirty_romfs);
    else
        snprintf(what, n, "This is a bug in " RT_APP_NAME ", not a problem with your game files or PC. %s", report);
}

void rt_crash_explain(char *out, size_t n, const char *log_path) {
    static const char *const report = "Please report it on the project's issue page and attach the log file below. "
                                      "Your progress up to your last save or autosave is safe.";
    char head[160], what[768];
    if (has("built for another version")) {
        snprintf(head, sizeof head, "The game code is from another version of " RT_APP_NAME);
        snprintf(what, sizeof what, "Start " RT_APP_NAME " again: the start screen rebuilds the game code for this "
                 "version by itself.");
    } else if (has("get_terminate")) {  // (an uncaught C++ exception in the game: recompiled code can't unwind)
        snprintf(head, sizeof head, "The game ran into an error it couldn't recover from");
        explain_game_crash(what, sizeof what, report);
    } else if (in_gpu_driver(g_pc)) {
        snprintf(head, sizeof head, "Your graphics driver crashed");
        snprintf(what, sizeof what, "Update your graphics driver (NVIDIA, AMD or Intel) and try again. If it keeps "
                 "happening, please report it with the log file below.");
    } else if (has("VK_") || has("Vulkan") || has("vkCreate")) {
        snprintf(head, sizeof head, "Graphics driver error");
        snprintf(what, sizeof what, RT_APP_NAME " needs a graphics driver with Vulkan 1.3: install the latest driver "
                 "for your GPU (NVIDIA, AMD or Intel). If it keeps happening, please report it with the log file "
                 "below.");
    } else if (has("out of memory") || has("cannot allocate") || has("alloc failed") || has("out of handles")) {
        snprintf(head, sizeof head, "Out of memory");
        snprintf(what, sizeof what, "Close other programs and try again.");
    } else if (g_pc && rt_host_fn_name(g_pc, NULL)) {
        snprintf(head, sizeof head, "The game crashed");
        explain_game_crash(what, sizeof what, report);
    } else {
        snprintf(head, sizeof head, RT_APP_NAME " stopped because of an error");
        snprintf(what, sizeof what, "%s", report);
    }
    fprintf(stderr, "[crash] %s\n", head);
    if (log_path && *log_path) snprintf(out, n, "%s\n\n%s\n\nLog file:\n%s", head, what, log_path);
    else snprintf(out, n, "%s\n\n%s", head, what);
}
