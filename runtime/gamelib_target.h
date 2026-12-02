// Game-library build and load settings. The shipped entry point uses only gamelib.h and its compile-time ID.
#pragma once

#include <stdbool.h>

#define GAMELIB_WORK ".gamebuild"

#ifdef _WIN32
#define GAMELIB_V2_NAME "fe3hgame-v2.dll"
#elif defined(GAMELIB_LINUX_X86_AUTO)
#define GAMELIB_V2_NAME "fe3hgame-v2.so"
#endif
#ifdef GAMELIB_V2_NAME
#define GAMELIB_V2_WORK ".gamebuild-v2"
#endif

typedef struct {
    const char *name, *id, *cflags, *work;
#ifdef _WIN32
    const char *zig_rt;
    bool software_fma;
#endif
} GameLibTarget;

const GameLibTarget *gamelib_target(void);
#ifdef GAMELIB_V2_NAME
void gamelib_select_v2(bool can_run_v3);  // once at startup, before any game code is built or loaded
#endif
