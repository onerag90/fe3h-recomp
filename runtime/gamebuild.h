// Builds the game code library (runtime/gamelib.h) on the player's machine, from their own game files: the generator
// (tools/gen.py; shipped frozen as lasgen/) turns exefs/main and exefs/sdk into C, the bundled compiler (zig/) builds
// that into <game_dir>/fe3hgame.* (fe3hgame-v2.dll for x86-64-v2 on Windows, fe3hgame.dll for v3).
// The C and the objects are deleted afterwards.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // now and then, from the calling thread: how far the whole build is (0..1) and what it's doing
    void (*progress)(double fraction, const char *step);
    int jobs;  // compiler processes at once (>= 1)
} GameBuildOpts;

// Builds it (a few minutes). false: why says what went wrong (details in the log).
bool gamebuild_run(const char *game_dir, const GameBuildOpts *opts, char *why, size_t why_size);
// After a failed gamebuild_run: Windows security settings (Control Flow Guard) stopped the generator.
bool gamebuild_cfg_stopped(void);
// After a failed gamebuild_run: what the compiler's or linker's error looked like (its last line, in the log).
typedef enum {
    GAMEBUILD_FAIL_OTHER,           // anything else (the log has the compiler's message)
    GAMEBUILD_FAIL_DISK_FULL,       // no space left
    GAMEBUILD_FAIL_COMPILER_CACHE,  // zig couldn't use its cache folder (seen under Wine / Proton, #50)
} GameBuildFailKind;
GameBuildFailKind gamebuild_fail_kind(void);
// The generator and the compiler are there (shipped builds; a source checkout with tools/venv and clang).
bool gamebuild_available(void);
// When it isn't (a release copy): the first of its files not found, relative to the program's folder ("" if none),
// and whether the zip was extracted without its folders (lasgen / zig next to the program). false: nothing to report.
bool gamebuild_missing(char *what, size_t what_size, bool *flattened);

#ifdef __cplusplus
}
#endif
