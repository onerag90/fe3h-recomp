// Loads the recompiled game code library (runtime/gamelib.h).
#include "gamelib.h"
#include "gamelib_target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "paths.h"
#include "rt.h"

#ifndef GAMELIB_CFLAGS
#define GAMELIB_CFLAGS "-O1 -fno-strict-aliasing -fvisibility=hidden"
#endif

static const GameLibTarget default_target = {
    .name = GAMELIB_NAME, .id = GAMELIB_ID, .cflags = GAMELIB_CFLAGS, .work = GAMELIB_WORK,
#ifdef _WIN32
    .zig_rt = "rt",
#endif
};
static const GameLibTarget *target = &default_target;

const GameLibTarget *gamelib_target(void) { return target; }

#ifdef GAMELIB_V2_NAME
static bool v3_usable = true;

void gamelib_select_v2(bool can_run_v3) {
    static const GameLibTarget v2 = {
        .name = GAMELIB_V2_NAME, .id = GAMELIB_V2_ID, .cflags = GAMELIB_V2_CFLAGS, .work = GAMELIB_V2_WORK,
#ifdef _WIN32
        .zig_rt = "rt-v2", .software_fma = true,
#endif
    };
    target = &v2;
    v3_usable = can_run_v3;
}
#endif

static const GameLibTables *g_tables;
static char g_error[256];

// The library's id file (<library>.id, written next to it by the build): its GAMELIB_ID, read without loading it.
static bool id_matches(const char *lib, const char *expected) {
    char path[1100], id[128] = {0};
    snprintf(path, sizeof path, "%s.id", lib);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(id, 1, sizeof id - 1, f);
    fclose(f);
    while (n && (id[n - 1] == '\n' || id[n - 1] == '\r')) id[--n] = 0;
    return !strcmp(id, expected);
}

static bool exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

// The places to look, in order (gamelib.h). Returns how many were filled.
static int candidates(const char *game_dir, char out[3][1100]) {
    int n = 0;
    const char *env = getenv("LARECOMP_GAME_LIB");
    if (env && *env) snprintf(out[n++], 1100, "%s", env);
    char exe_side[1024];
    if (rt_resource(target->name, NULL, exe_side, sizeof exe_side) && exists(exe_side))
        snprintf(out[n++], 1100, "%s", exe_side);
    if (game_dir) snprintf(out[n++], 1100, "%s/%s", game_dir, target->name);
    return n;
}

bool gamelib_present(const char *game_dir) {
    if (g_tables) return true;
    char c[3][1100];
    int n = candidates(game_dir, c);
    for (int i = 0; i < n; i++)
        if (exists(c[i]) && id_matches(c[i], target->id)) return true;
    return false;
}

static const GameLibTables *open_lib(const char *path) {
#ifdef _WIN32
    HMODULE h = LoadLibraryA(path);
    if (!h) { snprintf(g_error, sizeof g_error, "can't load %s (error %lu)", path, GetLastError()); return NULL; }
    GameLibEntry entry = (GameLibEntry)(void *)GetProcAddress(h, GAMELIB_ENTRY);
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { snprintf(g_error, sizeof g_error, "%s", dlerror()); return NULL; }
    GameLibEntry entry = (GameLibEntry)dlsym(h, GAMELIB_ENTRY);
#endif
    if (!entry) { snprintf(g_error, sizeof g_error, "%s: not game code", path); return NULL; }
    const GameLibTables *t = entry();
    if (!t || t->abi != GAMELIB_ABI || !t->id || strcmp(t->id, target->id)) {
        snprintf(g_error, sizeof g_error, "%s was built for another version", path);
        return NULL;  // (left loaded: nothing of it runs)
    }
    return t;
}

static char g_path[1100];
const char *gamelib_path(void) { return g_tables ? g_path : NULL; }

bool gamelib_load(const char *game_dir, char *why, size_t why_size) {
    static bool tried;
    if (!tried) {
        tried = true;
        if (game_dir) {  // (a rebuild while the game ran renamed the one in use: runtime/gamebuild.c)
            char old[1200];
            snprintf(old, sizeof old, "%s/%s.old", game_dir, target->name);
            remove(old);
        }
        snprintf(g_error, sizeof g_error, "the game code hasn't been built: set up the game files on the start screen");
        char c[3][1100];
        int n = candidates(game_dir, c);
        const char *env = getenv("LARECOMP_GAME_LIB");
        for (int i = 0; i < n && !g_tables; i++) {
            if (!exists(c[i])) continue;
            bool given = i == 0 && env && *env;  // LARECOMP_GAME_LIB: the library's own ID normally decides
#ifdef _WIN32
            // A trusted override may have no sidecar. Skip it if the sidecar identifies an incompatible v3 DLL.
            if (given && !v3_usable && id_matches(c[i], default_target.id)) {
                snprintf(g_error, sizeof g_error, "%s requires x86-64-v3", c[i]);
                continue;
            }
#elif defined(GAMELIB_LINUX_X86_AUTO)
            // dlopen can run initialization code. On a v2-only CPU verify the target even for an override.
            if (!v3_usable) given = false;
#endif
            if (!given && !id_matches(c[i], target->id)) {
                snprintf(g_error, sizeof g_error, "%s has no matching game code ID (%s)", c[i], target->id);
                continue;
            }
            g_tables = open_lib(c[i]);
            if (g_tables) snprintf(g_path, sizeof g_path, "%s", c[i]);
            if (g_tables) LOG("[gamelib] %s (%llu + %llu functions)\n", c[i], (unsigned long long)*g_tables->main_count,
                              (unsigned long long)*g_tables->sdk_count);
        }
    }
    if (!g_tables && why) snprintf(why, why_size, "%s", g_error);
    return g_tables != NULL;
}

const GameLibTables *gamelib_tables(void) { return g_tables; }
