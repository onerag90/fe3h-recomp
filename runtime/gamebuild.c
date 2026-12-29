// Builds the game code library on the player's machine (runtime/gamebuild.h).
#include "gamebuild.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "gamelib.h"
#include "gamelib_target.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"

// From the Makefile: the flags the game code is linked with (as `make` builds it in a source checkout)
#ifndef GAMELIB_SHARED
#define GAMELIB_SHARED "-shared"
#endif

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

// ------------------------------------------------------------------ child processes
// Every one running, so that quitting mid-build ends them too (atexit) instead of leaving compilers behind.
#define MAX_PROCS 80
static pthread_mutex_t g_plock = PTHREAD_MUTEX_INITIALIZER;
static PlatProc g_procs[MAX_PROCS];
static int g_nprocs;
static bool g_quitting;

static void end_all(void) {
    pthread_mutex_lock(&g_plock);
    g_quitting = true;
    for (int i = 0; i < g_nprocs; i++) plat_proc_kill(g_procs[i]);
    g_nprocs = 0;
    pthread_mutex_unlock(&g_plock);
}

// generator: on Windows started with Control Flow Guard and shadow stacks off, even when Exploit protection forces them on
// for every program (unicorn's longjmp fails CFG's jump-buffer check: 0xC0000409 at ~10% of the setup; upstream
// 2aae01f #337; with a shadow stack it can't unwind: b8d35b2 #779)
static PlatProc spawn_proc(char **argv, const char *log, bool generator) {
    pthread_mutex_lock(&g_plock);
    PlatProc p = 0;
    if (!g_quitting) {
#ifdef _WIN32
        if (generator) {
            unsigned long error = 0, ss_error = 0;
            p = plat_spawn_no_cfg((const char *const *)argv, log, false, &error, &ss_error);
            static bool told;
            if (p && !told) {
                told = true;
                if (!error && !ss_error) LOG("[gamebuild] generator started with Control Flow Guard and shadow stacks off\n");
                else if (!error) LOG("[gamebuild] generator started with Control Flow Guard off: shadow stacks could not be "
                                     "turned off for it (error %lu)\n", ss_error);
                else LOG("[gamebuild] generator started normally: Control Flow Guard could not be turned off for it "
                         "(error %lu)\n", error);
            }
        } else
#endif
        p = plat_spawn((const char *const *)argv, log, false);
    }
    (void)generator;
    if (p && g_nprocs < MAX_PROCS) g_procs[g_nprocs++] = p;
    pthread_mutex_unlock(&g_plock);
    return p;
}
static PlatProc spawn(char **argv, const char *log) { return spawn_proc(argv, log, false); }

static bool g_cfg_stopped;  // (the last run: Windows security settings stopped the generator)
bool gamebuild_cfg_stopped(void) { return g_cfg_stopped; }

static GameBuildFailKind g_fail_kind;  // (the last run's compiler / linker error, sorted)
GameBuildFailKind gamebuild_fail_kind(void) { return g_fail_kind; }

static bool has(const char *s, const char *what) { return strstr(s, what) != NULL; }

// Sorts a compiler / linker error line (the first one that says something specific wins).
static void note_failure(const char *last) {
    if (g_fail_kind != GAMEBUILD_FAIL_OTHER) return;
    if (has(last, "NoSpaceLeft") || has(last, "No space left") || has(last, "ENOSPC") || has(last, "DiskQuota") ||
        has(last, "not enough space") || has(last, "disk is full"))
        g_fail_kind = GAMEBUILD_FAIL_DISK_FULL;
    else if (has(last, "checking cache failed") || has(last, "global cache directory") ||
             has(last, "manifest_create") || has(last, "cache directory"))
        g_fail_kind = GAMEBUILD_FAIL_COMPILER_CACHE;
}

// plat_proc_wait without blocking, then forgotten once it has ended
static int finished(PlatProc p) {
    pthread_mutex_lock(&g_plock);
    int r = plat_proc_wait(p, false);
    if (r >= 0)
        for (int i = 0; i < g_nprocs; i++)
            if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; break; }
    pthread_mutex_unlock(&g_plock);
    return r;
}

static void stop(PlatProc p) {  // ends one that is still running, then forgotten
    pthread_mutex_lock(&g_plock);
    bool ours = false;
    for (int i = 0; i < g_nprocs; i++)
        if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; ours = true; break; }
    pthread_mutex_unlock(&g_plock);
    if (ours) plat_proc_kill(p);
}

static void sleep_ms(int ms) { plat_sleep_until_ns(plat_now_ns() + (uint64_t)ms * 1000000ull); }

static int wait_for(PlatProc p) {
    int r;
    while ((r = finished(p)) < 0) sleep_ms(20);
    return r;
}

// ------------------------------------------------------------------ argument lists
typedef struct { char **v; int n, cap; } Args;
static void add(Args *a, const char *s) {
    if (a->n + 2 > a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->v = (char **)realloc(a->v, sizeof *a->v * a->cap);
    }
    a->v[a->n++] = strdup(s);
    a->v[a->n] = NULL;
}
static void add_split(Args *a, const char *flags) {  // (space-separated, no quoting)
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", flags);
    for (char *t = strtok(buf, " "); t; t = strtok(NULL, " ")) add(a, t);
}
static void args_free(Args *a) {
    for (int i = 0; i < a->n; i++) free(a->v[i]);
    free(a->v);
    memset(a, 0, sizeof *a);
}

// ------------------------------------------------------------------ the tools
typedef struct {
    const GameLibTarget *target;
    char gen[1100], gen_script[1100];  // generator: lasgen, or (source checkout) the venv's python + tools/gen.py
    char cc[1100];                     // compiler: zig (as `zig cc`), or LARECOMP_CC / clang
    bool zig;
    char inc[1100], entry[1100], hle[1100];  // headers the game code includes, tools/gamelib_entry.c, HLE names
#ifdef _WIN32
    char fma[1100];
    char implib[1100];  // the .exe's import library (the runtime functions the game code calls)
    char zig_rt[1100];  // the release's zig: its runtime built ahead of time (zig/rt, tools/zig_slim.sh), "" = none
    bool zig_direct;    // invoke `zig clang` directly instead of `zig cc` (avoids Zig's manifest cache on Wine/Proton)
    char zig_inc[1100];   // zig/lib/include
    char zig_libc[1100];  // zig/lib/libc/include/any-windows-any
#endif
} Tools;

#ifdef _WIN32
// Wine / Proton rejects Zig's cache-manifest NtLockFile call (WineHQ 59935), so `zig cc` fails on the first file (#50).
// When the slim Zig package's prebuilt runtime and C headers are present, invoke Zig's embedded Clang driver (`zig clang`)
// directly: it skips Zig's manifest cache entirely while `zig lld-link` already handles linking.
static bool running_under_wine(void) {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != NULL;
}

static bool want_zig_direct_clang(bool under_wine, const char *env_override) {
    if (env_override && *env_override) return atoi(env_override) != 0;
    return under_wine;
}
#endif

static bool file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static bool find_tools(Tools *t) {
    memset(t, 0, sizeof *t);
    t->target = gamelib_target();
    const char *e = getenv("LARECOMP_GEN");
    if (e && *e) snprintf(t->gen, sizeof t->gen, "%s", e);
    else if (!rt_resource("lasgen" SEP "lasgen" PLAT_EXE_SUFFIX, NULL, t->gen, sizeof t->gen) &&
             !(rt_resource(NULL, "tools/" PLAT_VENV_PYTHON, t->gen, sizeof t->gen) &&
               rt_resource(NULL, "tools/gen.py", t->gen_script, sizeof t->gen_script)))
        return false;
    e = getenv("LARECOMP_CC");
    if (e && *e) snprintf(t->cc, sizeof t->cc, "%s", e);
    else if (rt_resource("zig" SEP "zig" PLAT_EXE_SUFFIX, NULL, t->cc, sizeof t->cc)) t->zig = true;
#ifndef _WIN32
    else if (rt_dev_mode() && file_exists("/usr/bin/clang")) snprintf(t->cc, sizeof t->cc, "/usr/bin/clang");
#endif
    else return false;
    if (!rt_resource("gamelib-src" SEP "cpu.h", "runtime/cpu.h", t->inc, sizeof t->inc) ||
        !rt_resource("gamelib-src" SEP "gamelib_entry.c", "tools/gamelib_entry.c", t->entry, sizeof t->entry) ||
        !rt_resource("gamelib-src" SEP "hle_symbols.txt", "runtime/hle/hle_symbols.txt", t->hle, sizeof t->hle))
        return false;
#ifdef _WIN32
    if (t->target->software_fma &&
        !rt_resource("gamelib-src" SEP "gamelib_fma.c", "tools/gamelib_fma.c", t->fma, sizeof t->fma))
        return false;
#endif
    char *s = strrchr(t->inc, '/'), *b = strrchr(t->inc, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
#ifdef _WIN32
    if (!rt_resource("fe3hrecomp.dll.a", "build/fe3hrecomp.dll.a", t->implib, sizeof t->implib)) return false;
    if (t->zig) {
        char rel[64];
        snprintf(rel, sizeof rel, "zig" SEP "%s" SEP "link.rsp", t->target->zig_rt);
        if (rt_resource(rel, NULL, t->zig_rt, sizeof t->zig_rt)) {
            t->zig_rt[strlen(t->zig_rt) - strlen(SEP "link.rsp")] = 0;
        } else if (rt_resource("zig" SEP "rt" SEP "link.rsp", NULL, t->zig_rt, sizeof t->zig_rt) ||
                   rt_resource("zig" SEP "rt-v2" SEP "link.rsp", NULL, t->zig_rt, sizeof t->zig_rt)) {
            return false;  // a slim installation needs the selected runtime, never the other target's
        }
        if (t->zig_rt[0] && want_zig_direct_clang(running_under_wine(), getenv("LARECOMP_ZIG_DIRECT"))) {
            char inc_hdr[1100], libc_hdr[1100];
            if (rt_resource("zig" SEP "lib" SEP "include" SEP "stdint.h", NULL, inc_hdr, sizeof inc_hdr) &&
                rt_resource("zig" SEP "lib" SEP "libc" SEP "include" SEP "any-windows-any" SEP "corecrt.h", NULL,
                            libc_hdr, sizeof libc_hdr)) {
                inc_hdr[strlen(inc_hdr) - strlen(SEP "stdint.h")] = 0;
                libc_hdr[strlen(libc_hdr) - strlen(SEP "corecrt.h")] = 0;
                snprintf(t->zig_inc, sizeof t->zig_inc, "%s", inc_hdr);
                snprintf(t->zig_libc, sizeof t->zig_libc, "%s", libc_hdr);
                t->zig_direct = true;
            }
        }
    }
#endif
    return true;
}

bool gamebuild_available(void) {  // (asked by the menus every frame: looked up once)
    static int have = -1;
    if (have < 0) {
        Tools t;
        have = find_tools(&t);
    }
    return have;
}

bool gamebuild_missing(char *what, size_t what_size, bool *flattened) {
    static const char *const need[] = {"lasgen" SEP "lasgen" PLAT_EXE_SUFFIX, "zig" SEP "zig" PLAT_EXE_SUFFIX,
                                       "gamelib-src" SEP "cpu.h", "gamelib-src" SEP "gamelib_entry.c",
                                       "gamelib-src" SEP "hle_symbols.txt",
#ifdef _WIN32
                                       "fe3hrecomp.dll.a",
#endif
    };
    char p[1100];
    *flattened = rt_resource("lasgen" PLAT_EXE_SUFFIX, NULL, p, sizeof p) ||
                 rt_resource("zig" PLAT_EXE_SUFFIX, NULL, p, sizeof p);
    what[0] = 0;
    for (size_t i = 0; i < sizeof need / sizeof *need; i++)
        if (!rt_resource(need[i], NULL, p, sizeof p)) {
            snprintf(what, what_size, "%s", need[i]);
            break;
        }
    return what[0] || *flattened;
}

// zig cc on Linux: an explicit target, so it uses its own glibc headers and stubs instead of looking for the system's
// (SteamOS and other systems without development packages have none: "failed to find libc installation"; upstream
// LAS Recomp 7d6c9d6, their #181). Windows / macOS unchanged.
#if defined(__linux__) && defined(__x86_64__)
#define ZIG_TARGET "x86_64-linux-gnu"
#elif defined(__linux__) && defined(__aarch64__)
#define ZIG_TARGET "aarch64-linux-gnu"
#else
#define ZIG_TARGET ""
#endif

static void compiler(Args *a, const Tools *t) {
    add(a, t->cc);
#ifdef _WIN32
    if (t->zig_direct) {
        add(a, "clang");
        add(a, "--target=x86_64-unknown-windows-gnu");
        add(a, "-nostdinc");
        add(a, "-D__MSVCRT_VERSION__=0xE00");
        add(a, "-D_WIN32_WINNT=0x0a00");
        add(a, "-D__CRT__NO_INLINE");
        add(a, "-DNDEBUG");
        add(a, "-fno-omit-frame-pointer");
        add(a, "-mno-omit-leaf-frame-pointer");
        add(a, "-isystem");
        add(a, t->zig_inc);
        add(a, "-isystem");
        add(a, t->zig_libc);
        return;
    }
#endif
    if (t->zig) add(a, "cc");
    if (t->zig && ZIG_TARGET[0]) add(a, "-target"), add(a, ZIG_TARGET);
}

// ------------------------------------------------------------------ generator progress (its log)
typedef struct {
    const char *name;
    char log[1100], out[1100];
    PlatProc p;
    int exit;                // -1 while running
    int files;               // chunk files written so far (complete)
    unsigned long long ci, n;  // functions written / all
} Gen;

static void read_gen_log(Gen *g) {
    FILE *f = fopen(g->log, "rb");
    if (!f) return;
    static char buf[1 << 16];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long from = size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0;
    fseek(f, from, SEEK_SET);
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *last = NULL;
    for (const char *p = strstr(buf, ": progress "); p; p = strstr(p + 1, ": progress ")) last = p;
    unsigned long long ci, all;
    int files;
    if (last && sscanf(last, ": progress %llu/%llu files %d", &ci, &all, &files) == 3) {
        g->ci = ci, g->n = all;
        if (files > g->files) g->files = files;
    }
}

static void log_tail(const char *path, char *out, size_t n) {  // the last line of a log (an error message)
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[4096];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
    size_t k = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[k] = 0;
    while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
    char *nl = strrchr(buf, '\n');
    snprintf(out, n, "%s", nl ? nl + 1 : buf);
}

// The first line of a log that contains "error:" (what the compiler or linker says went wrong; their last line is often
// only "1 error generated." or the ">>> referenced by" line under the error), else its last line.
static void log_first_error(const char *path, char *out, size_t n) {
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        char line[1024];
        bool cont = false;  // (the rest of a line longer than the buffer: never a line of its own)
        while (fgets(line, sizeof line, f)) {
            size_t k = strlen(line);
            bool was_cont = cont;
            cont = k && line[k - 1] != '\n';
            if (was_cont || !strstr(line, "error:")) continue;
            while (k && (line[k - 1] == '\n' || line[k - 1] == '\r')) line[--k] = 0;
            snprintf(out, n, "%s", line);
            break;
        }
        fclose(f);
    }
    if (!out[0]) log_tail(path, out, n);
}

// The linker's own messages into the log, at most `max` lines: its "error:" / "warning:" lines and the ">>>" lines
// under them (which object file and function use a missing symbol). They name symbols and files only, never code.
static void log_link_messages(const char *path, int max) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char line[512];
    bool cont = false;
    int shown = 0, more = 0;
    while (fgets(line, sizeof line, f)) {
        size_t k = strlen(line);
        bool was_cont = cont;
        cont = k && line[k - 1] != '\n';
        while (k && (line[k - 1] == '\n' || line[k - 1] == '\r')) line[--k] = 0;
        if (was_cont || !(strstr(line, "error:") || strstr(line, "warning:") || strncmp(line, ">>>", 3) == 0)) continue;
        if (shown < max) {
            LOG("[gamebuild] linker: %s%s\n", line, cont ? "..." : "");
            shown++;
        } else {
            more++;
        }
    }
    fclose(f);
    if (more) LOG("[gamebuild] linker: (%d more lines)\n", more);
}

// ------------------------------------------------------------------ compiling
typedef enum { UNIT_PERSISTENT, UNIT_GENERATED } UnitSource;

typedef struct {
    char src[1100], obj[1100], log[1100];
    unsigned long long bytes;
    UnitSource source;
} Unit;

typedef struct {
    Unit *u;
    int n, cap;
} Units;

static void add_unit(Units *us, const char *src, const char *work, const char *stem, UnitSource source) {
    if (us->n == us->cap) {
        us->cap = us->cap ? us->cap * 2 : 64;
        us->u = (Unit *)realloc(us->u, sizeof *us->u * us->cap);
    }
    Unit *u = &us->u[us->n++];
    snprintf(u->src, sizeof u->src, "%s", src);
    snprintf(u->obj, sizeof u->obj, "%s" SEP "%s.o", work, stem);
    snprintf(u->log, sizeof u->log, "%s" SEP "%s.log", work, stem);
    u->source = source;
    struct stat st;
    u->bytes = stat(src, &st) == 0 ? (unsigned long long)st.st_size : 0;
}

// The flags the game code was built with (GAMELIB_CFLAGS, part of its id). zig cc reads -march=<cpu> with its own CPU
// names (x86_64_v3) and takes "-<feature>" off the end, so x86-64-v3 would be CPU "x86": the same CPU as -mcpu there.
static void add_cflags(Args *a, const Tools *t, bool cpu_only) {
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", t->target->cflags);
    bool zig_cc = t->zig;
#ifdef _WIN32
    if (t->zig_direct) zig_cc = false;  // direct `zig clang` takes Clang's -march=, not zig cc's -mcpu=
#endif
    for (char *f = strtok(buf, " "); f; f = strtok(NULL, " ")) {
        bool march = !strncmp(f, "-march=", 7);
        if (zig_cc && march) {
            char cpu[128];
            snprintf(cpu, sizeof cpu, "-mcpu=%s", f + 7);
            for (char *c = cpu + 6; *c; c++) if (*c == '-') *c = '_';
            add(a, cpu);
        }
#ifdef _WIN32
        else if (t->zig_direct && !cpu_only && !strcmp(f, "-O1")) {
            add(a, "-O2");  // Match zig cc for the shipped gamebuild optimization flag.
        }
#endif
        else if (march || !cpu_only) {
            add(a, f);
        }
    }
}

static PlatProc start_compile(const Tools *t, const Unit *u) {
    Args a = {0};
    compiler(&a, t);
    add_cflags(&a, t, false);
    char inc[1200], id[64];
    snprintf(inc, sizeof inc, "-I%s", t->inc);
    add(&a, inc);
    snprintf(id, sizeof id, "-DGAMELIB_ID=\"%s\"", t->target->id);
    add(&a, id);
    add(&a, "-c");
    add(&a, u->src);
    add(&a, "-o");
    add(&a, u->obj);
    PlatProc p = spawn(a.v, u->log);
    args_free(&a);
    return p;
}

// ------------------------------------------------------------------ the build
bool gamebuild_run(const char *game_dir, const GameBuildOpts *o, char *why, size_t why_size) {
    uint64_t t0 = plat_now_ns();
    g_cfg_stopped = false;
    g_fail_kind = GAMEBUILD_FAIL_OTHER;
    static bool registered;
    if (!registered) registered = true, atexit(end_all);
    Tools t;
    if (!find_tools(&t)) {
        snprintf(why, why_size, "the game code builder is missing from this copy of " RT_APP_NAME);
        return false;
    }
    char work[1100], lib[1100], tmp[1100], id_name[64];
    snprintf(work, sizeof work, "%s" SEP "%s", game_dir, t.target->work);
    snprintf(lib, sizeof lib, "%s" SEP "%s", game_dir, t.target->name);
    snprintf(tmp, sizeof tmp, "%s" SEP "%s.tmp", work, t.target->name);
    snprintf(id_name, sizeof id_name, "%s.id", t.target->name);
    rt_remove_game_file(game_dir, t.target->work);
    if (gamelib_tables()) {  // (this process runs the current one: Windows can't delete it, but can rename it - gone
        char old[1200];      // at the next start, gamelib.c; the new one is used from the next start)
        snprintf(old, sizeof old, "%s.old", lib);
        remove(old);
        rename(lib, old);
    }
    rt_remove_game_file(game_dir, t.target->name);
    rt_remove_game_file(game_dir, id_name);
    mkdir(work, 0755);
    bool use_zig_cache = t.zig;
#ifdef _WIN32
    if (t.zig_direct) use_zig_cache = false;
#endif
    if (use_zig_cache) {  // its caches in the work folder too (deleted below), not ~/.cache: hundreds of MB, used once
        char zc[1200];
        snprintf(zc, sizeof zc, "%s" SEP "zig-cache", work);
#ifdef _WIN32
        _putenv_s("ZIG_GLOBAL_CACHE_DIR", zc);
        _putenv_s("ZIG_LOCAL_CACHE_DIR", zc);
#else
        setenv("ZIG_GLOBAL_CACHE_DIR", zc, 1);
        setenv("ZIG_LOCAL_CACHE_DIR", zc, 1);
#endif
    }
    LOG("[gamebuild] generator %s%s%s, compiler %s%s, %d jobs\n", t.gen, t.gen_script[0] ? " " : "", t.gen_script,
        t.cc,
#ifdef _WIN32
        t.zig_direct ? " clang (direct)" :
#endif
        t.zig ? " cc" : "", o->jobs);

    // 1. the generator, both modules at once; their finished files are compiled while it goes on
    // (FE3H: subsdk0 too - glslc, runtime/gamelib.h)
    enum { NGEN = 3 };
    Gen gens[NGEN] = {{.name = "main"}, {.name = "sdk"}, {.name = "subsdk0"}};
    static const char *const base[NGEN] = {"0x7000000000", "0x7004000000", "0x7005000000"};
    bool ok = true;
    {   // the cheats' code patches are compiled in (tools/cheats.py): the player's cheats.txt in the data folder
        char cheats[1100];
        snprintf(cheats, sizeof cheats, "%s" SEP "cheats.txt", rt_data_root());
#ifdef _WIN32
        _putenv_s("LARECOMP_CHEATS", cheats);
#else
        setenv("LARECOMP_CHEATS", cheats, 1);
#endif
    }
    for (int i = 0; i < NGEN && ok; i++) {
        Gen *g = &gens[i];
        g->exit = -1;
        snprintf(g->log, sizeof g->log, "%s" SEP "gen_%s.log", work, g->name);
        snprintf(g->out, sizeof g->out, "%s" SEP "%s", work, g->name);
        char nso[1100];
        snprintf(nso, sizeof nso, "%s" SEP "exefs" SEP "%s", game_dir, g->name);
        Args a = {0};
        add(&a, t.gen);
        if (t.gen_script[0]) add(&a, t.gen_script);
        add(&a, g->name);
        add(&a, nso);
        add(&a, base[i]);
        add(&a, g->out);
        if (i == 1) { add(&a, "--hle"); add(&a, t.hle); }
        g->p = spawn_proc(a.v, g->log, true);
        args_free(&a);
        if (!g->p) { snprintf(why, why_size, "the game code builder didn't start"); ok = false; }
    }

    Units units = {0};
    int queued[NGEN] = {0};  // chunk files of each module put in units so far
    bool tables[NGEN] = {false};
    int next = 0, jobs = o->jobs < 1 ? 1 : o->jobs > 64 ? 64 : o->jobs;
    struct { PlatProc p; int unit; unsigned long long t0; } run[64];
    int nrun = 0;
    unsigned long long done_bytes = 0;
    double shown = 0;
    {
        add_unit(&units, t.entry, work, "gamelib_entry", UNIT_PERSISTENT);
#ifdef _WIN32
        if (t.target->software_fma) add_unit(&units, t.fma, work, "gamelib_fma", UNIT_PERSISTENT);
#endif
    }
    while (ok) {
        // generator progress, newly finished files
        bool gens_done = true;
        double gen_frac = 0;
        unsigned long long written = 0;
        for (int i = 0; i < NGEN; i++) {
            Gen *g = &gens[i];
            if (g->exit < 0) {
                read_gen_log(g);
                int r = finished(g->p);
                if (r >= 0) {
                    g->exit = r;
                    read_gen_log(g);
                    if (r != 0) {
                        char last[300];
                        log_tail(g->log, last, sizeof last);
                        LOG("[gamebuild] generator (%s) failed: %s%s\n", g->name, last,
                            r == PLAT_PROC_FAST_FAIL ? " (exit status 0xC0000409: a security check stopped it)" : "");
                        if (r == PLAT_PROC_FAST_FAIL) g_cfg_stopped = true;
                        snprintf(why, why_size, "the game code couldn't be prepared");
                        ok = false;
                    }
                }
            }
            if (g->exit != 0) gens_done = false;
            for (; queued[i] < g->files; queued[i]++) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_%03d", g->name, queued[i]);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem, UNIT_GENERATED);
            }
            if (g->exit == 0 && !tables[i]) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_table", g->name);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem, UNIT_GENERATED);
                tables[i] = true;
            }
            gen_frac += (g->exit == 0 ? 1.0 : g->n ? (double)g->ci / (double)g->n : 0) / NGEN;
        }
        if (!ok) break;
        for (int k = 0; k < units.n; k++) written += units.u[k].bytes;

        // compiles
        while (nrun < jobs && next < units.n) {
            PlatProc p = start_compile(&t, &units.u[next]);
            if (!p) { snprintf(why, why_size, "the compiler didn't start"); ok = false; break; }
            run[nrun].p = p, run[nrun].unit = next++, run[nrun].t0 = plat_now_ns();
            nrun++;
        }
        for (int k = 0; k < nrun; k++) {
            int r = finished(run[k].p);
            if (r < 0) continue;
            Unit *u = &units.u[run[k].unit];
            if (r != 0) {
                char first[300], last[300];
                log_first_error(u->log, first, sizeof first);
                log_tail(u->log, last, sizeof last);
                LOG("[gamebuild] compiling %s failed: %s\n", u->src, first);
                note_failure(first);
                note_failure(last);
                snprintf(why, why_size, "the game code didn't compile");
                ok = false;
            }
            done_bytes += u->bytes;
            double took = (double)(plat_now_ns() - run[k].t0) / 1e9;
            if (took > 60) LOG("[gamebuild] %s: %.0f s (%llu KB of C)\n", u->src, took, u->bytes / 1024);
            if (u->source == UNIT_GENERATED) remove(u->src);  // the compiler no longer needs the generated C
            run[k--] = run[--nrun];
        }
        if (!ok) break;
        if (gens_done && next == units.n && nrun == 0) break;

        // progress: the generator's share (its functions written), the compiler's (bytes of C compiled, of an
        // estimate of all of it while the generator still writes)
        double est_total = gens_done ? (double)written : gen_frac > 0.02 ? (double)written / gen_frac : 0;
        double comp_frac = est_total > 0 ? (double)done_bytes / est_total : 0;
        if (comp_frac > 1) comp_frac = 1;
        double f = 0.2 * gen_frac + 0.75 * comp_frac;
        double secs = (double)(plat_now_ns() - t0) / 1e9;
        if (gen_frac == 0) f = 0.05 * (secs / (secs + 20));  // (the generator's first pass: no count yet)
        if (f > shown) shown = f;
        if (o->progress) o->progress(shown, gen_frac < 1 && !gens_done ? "Reading the game code..." : "Recompiling...");
        sleep_ms(50);
    }
    for (int k = 0; k < nrun; k++) stop(run[k].p);  // (a failure: the rest is of no use - the failure shows at once)
    for (int i = 0; i < NGEN; i++)
        if (gens[i].p && gens[i].exit < 0) stop(gens[i].p);

    // 2. link
    if (ok) {
        LOG("[gamebuild] compiled in %.0f s\n", (double)(plat_now_ns() - t0) / 1e9);
        if (o->progress) o->progress(shown > 0.95 ? shown : 0.95, "Finishing...");
        char rsp[1100], log[1100];
        snprintf(rsp, sizeof rsp, "%s" SEP "link.rsp", work);
        snprintf(log, sizeof log, "%s" SEP "link.log", work);
        FILE *f = fopen(rsp, "wb");
        if (f) {
            for (int k = 0; k < units.n; k++) {  // (forward slashes: the response file's backslashes are escapes)
                fputc('"', f);
                for (const char *c = units.u[k].obj; *c; c++) fputc(*c == '\\' ? '/' : *c, f);
                fputs("\"\n", f);
            }
            fclose(f);
        }
        Args a = {0};
        char at[1200];
        snprintf(at, sizeof at, "@%s", rsp);
#ifdef _WIN32
        if (t.zig_rt[0]) {  // the linker itself, with the runtime built ahead of time (its flags and libraries: link.rsp)
            char opt[1200];
            add(&a, t.cc);
            add(&a, "lld-link");
            snprintf(opt, sizeof opt, "@%s" SEP "link.rsp", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-LIBPATH:%s", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-OUT:%s", tmp);
            add(&a, opt);
            add(&a, at);
            add(&a, t.implib);
        } else
#endif
        {
            compiler(&a, &t);
#if defined(_WIN32) || defined(GAMELIB_LINUX_X86_AUTO)
            add_cflags(&a, &t, true);  // pin the runtime used by a full Zig link, too
#endif
            add_split(&a, GAMELIB_SHARED);
            add(&a, "-o");
            add(&a, tmp);
            add(&a, at);
#ifdef _WIN32
            add(&a, t.implib);
#endif
        }
        PlatProc p = f ? spawn(a.v, log) : 0;
        args_free(&a);
        int r = p ? wait_for(p) : 255;
        if (r != 0) {
            char first[300], last[300];
            log_first_error(log, first, sizeof first);
            log_tail(log, last, sizeof last);
            LOG("[gamebuild] linking failed: %s\n", first);
            log_link_messages(log, 12);
            note_failure(first);
            note_failure(last);
            snprintf(why, why_size, "the game code didn't link");
            ok = false;
        }
    }
    if (ok) {
        remove(lib);
        char idp[1100];
        snprintf(idp, sizeof idp, "%s.id", lib);
        FILE *f = NULL;
        if (rename(tmp, lib) != 0 || !(f = fopen(idp, "wb")) || fprintf(f, "%s\n", t.target->id) < 0) {
            snprintf(why, why_size, "the game code couldn't be saved");
            ok = false;
        }
        if (f) fclose(f);
        // the cheat patches compiled in (the generator's list) next to it, for the cheat engine (runtime/hle/cheatvm.c)
        char from[1200], to[1200];
        snprintf(from, sizeof from, "%s" SEP "main" SEP "cheat_variants.txt", work);
        snprintf(to, sizeof to, "%s.cheats", lib);
        remove(to);
        FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
        if (in && out) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    free(units.u);
    rt_remove_game_file(game_dir, t.target->work);  // the C, the objects, the logs
    LOG("[gamebuild] %s in %.0fs\n", ok ? "done" : "failed", (double)(plat_now_ns() - t0) / 1e9);
    if (ok && o->progress) o->progress(1, "Finishing...");
    return ok;
}
