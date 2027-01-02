// Unit tests for runtime/gamebuild.c's direct `zig clang` mode (#50) and object cache on Windows.
#undef NDEBUG
#include <assert.h>
#include <direct.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gamelib.h"
#include "gamelib_target.h"
#include "paths.h"
#include "platform.h"

// ---- minimal stubs for runtime/gamebuild.c ----
static const GameLibTarget g_test_v3 = {
    .name = "fe3hgame.dll",
    .id = "b924bf7d63669c84",
    .cflags = "-O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden -D_FILE_OFFSET_BITS=64 -march=x86-64-v3",
    .work = ".gamebuild",
    .zig_rt = "rt",
    .software_fma = false,
};
static const GameLibTarget g_test_v2 = {
    .name = "fe3hgame-v2.dll",
    .id = "a885e29cfbb38b6d",
    .cflags = "-O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden -D_FILE_OFFSET_BITS=64 -march=x86-64-v2",
    .work = ".gamebuild-v2",
    .zig_rt = "rt-v2",
    .software_fma = true,
};
static const GameLibTarget *g_active_target = &g_test_v3;
static bool g_fake_have_headers = true;
static bool g_fake_have_zig_rt = true;

const GameLibTarget *gamelib_target(void) { return g_active_target; }
const GameLibTables *gamelib_tables(void) { return NULL; }
const char *rt_data_root(void) { return "C:\\test-data"; }
bool rt_dev_mode(void) { return false; }
bool rt_remove_game_file(const char *game_dir, const char *name) { (void)game_dir; (void)name; return true; }

bool rt_resource(const char *name, const char *dev_rel, char *out, size_t n) {
    (void)dev_rel;
    if (!name) return false;
    if (!g_fake_have_zig_rt && strstr(name, "link.rsp")) return false;
    if (!g_fake_have_headers && (strstr(name, "stdint.h") || strstr(name, "corecrt.h"))) return false;
    return (size_t)snprintf(out, n, "C:\\pkg\\%s", name) < n;
}

uint64_t plat_now_ns(void) { return 0; }
void plat_sleep_until_ns(uint64_t ns) { (void)ns; }
PlatProc plat_spawn(const char *const *argv, const char *log, bool detach) { (void)argv; (void)log; (void)detach; return 0; }
PlatProc plat_spawn_no_cfg(const char *const *argv, const char *log, bool detach, unsigned long *e1, unsigned long *e2) {
    (void)argv; (void)log; (void)detach;
    if (e1) *e1 = 0;
    if (e2) *e2 = 0;
    return 0;
}
int plat_proc_wait(PlatProc p, bool block) { (void)p; (void)block; return 0; }
void plat_proc_kill(PlatProc p) { (void)p; }
uint64_t plat_proc_peak_memory(PlatProc p) { (void)p; return 0; }
bool plat_ram(uint64_t *total, uint64_t *avail) { (void)total; (void)avail; return false; }
bool plat_memory(uint64_t *commit, uint64_t *peak, uint64_t *sys_commit, uint64_t *sys_limit) {
    (void)commit; (void)peak; (void)sys_commit; (void)sys_limit;
    return false;
}

#include "../runtime/gamebuild.c"

static bool args_has(const Args *a, const char *tok) {
    for (int i = 0; i < a->n; i++)
        if (!strcmp(a->v[i], tok)) return true;
    return false;
}

static bool args_has_pair(const Args *a, const char *k, const char *v) {
    for (int i = 0; i + 1 < a->n; i++)
        if (!strcmp(a->v[i], k) && !strcmp(a->v[i + 1], v)) return true;
    return false;
}

static void check_policy(void) {
    assert(!want_zig_direct_clang(false, NULL));
    assert(!want_zig_direct_clang(false, ""));
    assert(want_zig_direct_clang(true, NULL));
    assert(want_zig_direct_clang(true, ""));
    assert(want_zig_direct_clang(false, "1"));
    assert(!want_zig_direct_clang(true, "0"));
}

static void check_find_tools_and_argv(void) {
    Tools t;
    Args a = {0};

    // 1. Native default (LARECOMP_ZIG_DIRECT=0): zig cc + -mcpu=x86_64_v3
    g_active_target = &g_test_v3;
    g_fake_have_headers = true;
    g_fake_have_zig_rt = true;
    _putenv_s("LARECOMP_CC", "");
    _putenv_s("LARECOMP_GEN", "");
    _putenv_s("LARECOMP_ZIG_DIRECT", "0");
    assert(find_tools(&t));
    assert(t.zig && !t.zig_direct);
    compiler(&a, &t);
    add_cflags(&a, &t, false);
    assert(a.n >= 2 && !strcmp(a.v[1], "cc"));
    assert(args_has(&a, "-mcpu=x86_64_v3"));
    assert(args_has(&a, "-O1"));
    assert(!args_has(&a, "-march=x86-64-v3"));
    assert(!args_has(&a, "-nostdinc"));
    args_free(&a);

    // 2. Direct mode forced (v3): zig clang + -march=x86-64-v3 + both -isystem dirs
    _putenv_s("LARECOMP_ZIG_DIRECT", "1");
    assert(find_tools(&t));
    assert(t.zig && t.zig_direct);
    assert(!strcmp(t.zig_inc, "C:\\pkg\\zig\\lib\\include"));
    assert(!strcmp(t.zig_libc, "C:\\pkg\\zig\\lib\\libc\\include\\any-windows-any"));
    compiler(&a, &t);
    add_cflags(&a, &t, false);
    assert(a.n >= 2 && !strcmp(a.v[1], "clang"));
    assert(args_has(&a, "--target=x86_64-unknown-windows-gnu"));
    assert(args_has(&a, "-nostdinc"));
    assert(args_has(&a, "-D__MSVCRT_VERSION__=0xE00"));
    assert(args_has(&a, "-D_WIN32_WINNT=0x0a00"));
    assert(args_has(&a, "-D__CRT__NO_INLINE"));
    assert(args_has(&a, "-DNDEBUG"));
    assert(args_has(&a, "-fno-omit-frame-pointer"));
    assert(args_has(&a, "-mno-omit-leaf-frame-pointer"));
    assert(args_has_pair(&a, "-isystem", "C:\\pkg\\zig\\lib\\include"));
    assert(args_has_pair(&a, "-isystem", "C:\\pkg\\zig\\lib\\libc\\include\\any-windows-any"));
    assert(args_has(&a, "-march=x86-64-v3"));
    assert(args_has(&a, "-O2"));
    assert(!args_has(&a, "-O1"));
    assert(!args_has(&a, "-mcpu=x86_64_v3"));
    args_free(&a);

    // 3. Direct mode forced (v2): zig clang + -march=x86-64-v2 + software_fma resolved
    g_active_target = &g_test_v2;
    assert(find_tools(&t));
    assert(t.zig && t.zig_direct);
    assert(!strcmp(t.zig_rt, "C:\\pkg\\zig\\rt-v2"));
    assert(t.fma[0] != 0);
    compiler(&a, &t);
    add_cflags(&a, &t, false);
    assert(a.n >= 2 && !strcmp(a.v[1], "clang"));
    assert(args_has(&a, "-march=x86-64-v2"));
    assert(args_has(&a, "-O2"));
    assert(!args_has(&a, "-mcpu=x86_64_v2"));
    args_free(&a);

    // 4. Missing packaged headers: gracefully falls back to `zig cc`
    g_active_target = &g_test_v3;
    g_fake_have_headers = false;
    assert(find_tools(&t));
    assert(t.zig && !t.zig_direct);
    g_fake_have_headers = true;

    // 5. Missing prebuilt zig_rt: never enables direct mode without lld-link runtime
    g_fake_have_zig_rt = false;
    assert(find_tools(&t));
    assert(t.zig && !t.zig_direct);
    g_fake_have_zig_rt = true;

    // 6. Failure classification check
    g_fail_kind = GAMEBUILD_FAIL_OTHER;
    note_failure("gamelib_entry.c:1:1: error: checking cache failed: manifest_create Unexpected");
    assert(g_fail_kind == GAMEBUILD_FAIL_COMPILER_CACHE);
    g_fail_kind = GAMEBUILD_FAIL_OTHER;
    note_failure("error: NoSpaceLeft");
    assert(g_fail_kind == GAMEBUILD_FAIL_DISK_FULL);
}

static void check_locked_cache(void) {
    char dir[64], man[128], obj[128];
    snprintf(dir, sizeof dir, "build\\test-gamebuild-%lu", GetCurrentProcessId());
    assert(_mkdir(dir) == 0);
    snprintf(man, sizeof man, "%s\\.gamebuild-cache\\manifest.txt", dir);
    snprintf(obj, sizeof obj, "%s\\.gamebuild-cache\\unit.o", dir);
    _putenv_s("LARECOMP_GAMEBUILD_CACHE", "");
    Tools t;
    assert(find_tools(&t));
    Cache c;
    cache_open(&c, dir, &t, false);
    Unit u = {.source = UNIT_GENERATED, .stem = "unit"};
    snprintf(u.src, sizeof u.src, "%s\\unit.c", dir);
    snprintf(u.obj, sizeof u.obj, "%s\\unit.o", dir);
    Units us = {.u = &u, .n = 1};
    FILE *f = fopen(u.src, "wb");
    assert(f && fputc('1', f) != EOF && fclose(f) == 0);
    assert(!cache_lookup(&c, &u) && u.hashed);
    Hash2 first = u.h;
    f = fopen(u.obj, "wb");
    assert(f && fputc('A', f) != EOF && fclose(f) == 0);
    cache_commit(&c, &us);

    // A reader prevents deletion on Windows. B must not replace A under A's manifest.
    FILE *lock = fopen(man, "rb");
    assert(lock);
    f = fopen(u.obj, "wb");
    assert(f && fputc('B', f) != EOF && fclose(f) == 0);
    f = fopen(u.src, "wb");
    assert(f && fputc('2', f) != EOF && fclose(f) == 0);
    assert(!cache_lookup(&c, &u) && u.h.a != first.a);
    cache_commit(&c, &us);
    f = fopen(obj, "rb");
    assert(f && fgetc(f) == 'A' && fclose(f) == 0);
    cache_open(&c, dir, &t, false);
    assert(c.n == 1 && c.e[0].h.a == first.a);
    free(c.e);

    // Retry must ignore the readable manifest and still allow a successful build to refresh it.
    cache_open(&c, dir, &t, true);
    assert(c.on && !c.n);
    fclose(lock);
    cache_commit(&c, &us);
    cache_open(&c, dir, &t, false);
    assert(c.n == 1 && c.e[0].h.a == u.h.a);
    f = fopen(obj, "rb");
    assert(f && fgetc(f) == 'B' && fclose(f) == 0);

    // A same-length replacement must miss even when the source is unchanged.
    Unit hit = u;
    hit.obj_h = (Hash2){0};
    assert(cache_lookup(&c, &hit));
    cache_commit(&c, &(Units){.u = &hit, .n = 1});
    free(c.e);
    cache_open(&c, dir, &t, false);
    hit = u;
    assert(cache_lookup(&c, &hit));
    f = fopen(obj, "wb");
    assert(f && fputc('A', f) != EOF && fclose(f) == 0);
    assert(!cache_lookup(&c, &u) && !u.reused);
    free(c.e);
    assert(remove(u.src) == 0);
    assert(remove(obj) == 0 && remove(man) == 0 && _rmdir(c.dir) == 0 && _rmdir(dir) == 0);
}

int main(void) {
    check_policy();
    check_find_tools_and_argv();
    check_locked_cache();
    printf("test_gamebuild_zig: ALL PASSED\n");
    return 0;
}
