// The upscalers' vendor files (addons.h): the licence first, then the pinned files from the vendor's GitHub
// repository, each checked against its SHA-256; for DLSS, fe3h-dlss.dll is then built from runtime/dlss/ (shipped as
// dlss-src/) and NVIDIA's NGX library with the zig the game ships (zig/, as runtime/gamebuild.c uses it). Everything
// is downloaded into <data root>/cache/addon-<name>/ (deleted afterwards); only the finished files go next to the exe.
// Downloads: Windows' own curl.exe (runtime/updater.c updater_curl_start).
#include "addons.h"
#include "gamelib_target.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "paths.h"
#include "platform.h"
#include "rt.h"
#include "sha256.h"
#include "updater.h"

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

typedef struct {
    const char *path;  // in the vendor's repository at the pinned commit
    const char *sha256;
    long long size;
    const char *to;    // its name next to the exe, or NULL (only used to build fe3h-dlss.dll)
} AddonFile;

typedef struct {
    const char *name, *short_name, *raw, *page;  // raw: the files' base URL (the pinned commit)
    const AddonFile *files;                      // [0]: the licence
    int nfiles;
} Addon;

// AMD FidelityFX SDK v2.4.0 (as tools/fetch_ffx_sdk.sh)
#define FFX_RAW "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/7539ae8b6568ad29ed78a753404351daf3b5cca7/"
static const AddonFile k_ffx[] = {
    {"Kits/FidelityFX/docs/license.md", "32357259b965d6a8001e9e508ba60eda6034027c5923a7d226ffbaff813c2bfb", 65770,
     "amd_fidelityfx_license.md"},
    {"Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll",
     "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7", 36135696, "amd_fidelityfx_upscaler_vk.dll"},
};
// NVIDIA DLSS SDK v310.9.16 (as tools/fetch_dlss_sdk.sh): the NGX headers and library fe3h-dlss.dll is built from
#define NGX_RAW "https://raw.githubusercontent.com/NVIDIA/DLSS/9981c6350dc58c0ce21f024fd65e31e851c31689/"
static const AddonFile k_ngx[] = {
    {"LICENSE.txt", "d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0", 26620, "nvidia_dlss_license.txt"},
    {"include/nvsdk_ngx.h", "dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848", 40289, NULL},
    {"include/nvsdk_ngx_defs.h", "ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e", 44313, NULL},
    {"include/nvsdk_ngx_params.h", "943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc", 7744, NULL},
    {"include/nvsdk_ngx_vk.h", "2d364ce7132881eb669e9498fd570d74cba563b1fbebc82c235f8e1ad2dd8b6d", 38382, NULL},
    {"include/nvsdk_ngx_defs_vk.h", "0a24d0861ace7d6b9362a67b7f08bea1b33ea123c5ce730b19133de8a891d031", 3196, NULL},
    {"lib/Windows_x86_64/x64/nvsdk_ngx_d.lib", "bc43df9ec032004fde681d3e3afd01cde239e03a0125b822e88674c84287f99c", 4090658, NULL},
    {"lib/Windows_x86_64/rel/nvngx_dlss.dll", "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e", 58956912,
     "nvngx_dlss.dll"},
};
// Intel XeSS SDK v3.0.2 (as tools/fetch_xess_sdk.sh). Install notices before the runtime.
#define XESS_RAW "https://raw.githubusercontent.com/intel/xess/8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0/"
static const AddonFile k_xess[] = {
    {"LICENSE.txt", "784be42c39a4a4d03cf85d88e15e59d75828fca773ce45b8dbfffbd7eaf208df", 4194, "intel_xess_license.txt"},
    {"third-party-programs.txt", "e8d8899dbfc4de0e8ca25560be9358e03c1405d7c956d20a1838c3c709b9b51c", 35788,
     "intel_xess_third_party.txt"},
    {"bin/libxess.dll", "251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7", 77795704, "libxess.dll"},
};
static const Addon k_addons[ADDON_COUNT] = {
    {"AMD FidelityFX SDK", "fsr", FFX_RAW,
     "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/docs/license.md",
     k_ffx, 2},
    {"NVIDIA DLSS SDK", "dlss", NGX_RAW,
     "https://github.com/NVIDIA/DLSS/blob/9981c6350dc58c0ce21f024fd65e31e851c31689/LICENSE.txt", k_ngx, 8},
    {"Intel XeSS SDK", "xess", XESS_RAW,
     "https://github.com/intel/xess/blob/8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0/LICENSE.txt", k_xess, 3},
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AddonStatus g_st[ADDON_COUNT];
static char *g_license[ADDON_COUNT];
static _Atomic bool g_cancel[ADDON_COUNT];
static int g_done[ADDON_COUNT];       // set when its files went in (the next start, or right away: addons_ready)
static bool g_committed[ADDON_COUNT];  // the files are going in: too late to cancel (under g_lock)

static void set(AddonKind k, AddonState s, float progress, const char *step, const char *msg) {
    pthread_mutex_lock(&g_lock);
    g_st[k].state = s;
    g_st[k].progress = progress;
    if (step) snprintf(g_st[k].step, sizeof g_st[k].step, "%s", step);
    if (msg) snprintf(g_st[k].msg, sizeof g_st[k].msg, "%s", msg);
    pthread_mutex_unlock(&g_lock);
    if (msg && *msg) LOG("[addons] %s: %s\n", k_addons[k].short_name, msg);
    else if (step && *step) LOG("[addons] %s: %s\n", k_addons[k].short_name, step);
}

void addons_status(AddonKind k, AddonStatus *out) {
    pthread_mutex_lock(&g_lock);
    *out = g_st[k];
    pthread_mutex_unlock(&g_lock);
}

bool addons_busy(void) {
    bool b = false;
    pthread_mutex_lock(&g_lock);
    for (int k = 0; k < ADDON_COUNT; k++) b |= g_st[k].state == ADDON_GETTING_LICENSE || g_st[k].state == ADDON_WORKING;
    pthread_mutex_unlock(&g_lock);
    return b;
}

const char *addons_name(AddonKind k) { return k_addons[k].name; }
const char *addons_license_url(AddonKind k) { return k_addons[k].page; }

const char *addons_license(AddonKind k) {
    pthread_mutex_lock(&g_lock);
    const char *t = g_st[k].state == ADDON_LICENSE ? g_license[k] : NULL;
    pthread_mutex_unlock(&g_lock);
    return t ? t : "";
}

// ------------------------------------------------------------------ files
static bool exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}
static long long file_size(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 ? (long long)st.st_size : -1;
}
static const char *base_name(const char *p) {
    const char *b = strrchr(p, '/');
    return b ? b + 1 : p;
}
static void next_to_exe(char *out, size_t n, const char *name) { snprintf(out, n, "%s" SEP "%s", rt_exe_dir(), name); }
static void work_dir(AddonKind k, char *out, size_t n) { snprintf(out, n, "%s" SEP "cache" SEP "addon-%s", rt_data_root(), k_addons[k].short_name); }
static void work_file(AddonKind k, const AddonFile *f, char *out, size_t n) {
    char w[1100];
    work_dir(k, w, sizeof w);
    snprintf(out, n, "%s" SEP "%s", w, base_name(f->path));
}

bool addons_ready(AddonKind k) {
    if (__atomic_load_n(&g_done[k], __ATOMIC_ACQUIRE)) return true;
    char p[1200];
    if (k == ADDON_FSR) {
        next_to_exe(p, sizeof p, "amd_fidelityfx_upscaler_vk.dll");
        return exists(p);
    }
    if (k == ADDON_XESS) {
        next_to_exe(p, sizeof p, "libxess.dll");
        return exists(p);
    }
    next_to_exe(p, sizeof p, "fe3h-dlss.dll");
    if (!exists(p)) return false;
    next_to_exe(p, sizeof p, "nvngx_dlss.dll");
    return exists(p);
}

#ifdef _WIN32
// The shipped compiler and the bridge's sources (DLSS)
typedef struct { char zig[1100], rt[1100], src[1100]; } Tools;
static void dir_of(char *p) {
    char *s = strrchr(p, '/'), *b = strrchr(p, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
}
static bool find_tools(Tools *t) {
    if (!rt_resource("zig" SEP "zig" PLAT_EXE_SUFFIX, NULL, t->zig, sizeof t->zig)) return false;
    char rel[64];
    snprintf(rel, sizeof rel, "zig" SEP "%s" SEP "link.rsp", gamelib_target()->zig_rt);
    if (!rt_resource(rel, NULL, t->rt, sizeof t->rt)) return false;
    if (!rt_resource("dlss-src" SEP "fe3h_dlss.c", NULL, t->src, sizeof t->src)) return false;
    dir_of(t->rt);
    dir_of(t->src);
    return true;
}
#endif

bool addons_supported(AddonKind k) {
#ifdef _WIN32
    if (updater_no_check()) return false;  // (no curl.exe to download with: Wine / Proton)
    if (k != ADDON_DLSS) return true;
    static int have = -1;  // (asked by the menu every frame: looked up once)
    if (have < 0) { Tools t; have = find_tools(&t); }
    return have;
#else
    (void)k;
    return false;
#endif
}

const char *addons_unsupported_why(AddonKind k) {
#ifdef _WIN32
    if (updater_no_check())
        return plat_wine_version() ? "This download doesn't work under Wine or Proton. AMD FSR 1 needs no download."
                                   : "This download needs Windows' own curl.exe, which isn't on this PC. AMD FSR 1 needs no "
                                     "download.";
    if (k == ADDON_DLSS)
        return "This build has no compiler for setting up DLSS (release builds do). Building from source: "
               "tools/fetch_dlss_sdk.sh, then make (upscaling.md).";
    return "";
#else
    (void)k;
    return "Only on Windows.";
#endif
}

// One file from the vendor's repository into the work folder, checked. Progress: done / total bytes so far.
static bool fetch(AddonKind k, const AddonFile *f, long long done, long long total, char *err, size_t en) {
    char url[600], out[1200];
    snprintf(url, sizeof url, "%s%s", k_addons[k].raw, f->path);
    work_file(k, f, out, sizeof out);
    char have[65];  // (already there and right: a retry after a later step failed)
    if (file_size(out) == f->size && sha256_file_hex(out, have) && !strcmp(have, f->sha256)) return true;
    PlatProc p = updater_curl_start(url, out, 0);
    if (!p) { snprintf(err, en, "couldn't start the download (curl.exe)"); return false; }
    int r;
    while ((r = plat_proc_wait(p, false)) < 0) {
        if (g_cancel[k]) { plat_proc_kill(p); break; }  // (addons_cancel: within a tenth of a second)
        long long sz = file_size(out);
        if (total > 0 && sz > 0) {
            pthread_mutex_lock(&g_lock);
            g_st[k].progress = 0.85f * (float)(done + sz) / (float)total;
            pthread_mutex_unlock(&g_lock);
        }
        plat_sleep_until_ns(plat_now_ns() + 100000000ull);
    }
    if (g_cancel[k]) { snprintf(err, en, "cancelled"); return false; }
    if (r != 0 || !exists(out)) {
        snprintf(err, en, "the download from GitHub didn't finish (offline, or GitHub didn't answer)");
        return false;
    }
    char got[65] = "";
    if (file_size(out) != f->size || !sha256_file_hex(out, got) || strcmp(got, f->sha256)) {
        LOG("[addons] %s: %s is %lld bytes, sha256 %s (expected %lld, %s)\n", k_addons[k].short_name, f->path, file_size(out),
            got, f->size, f->sha256);
        remove(out);
        snprintf(err, en, "%s didn't match the expected file (it's checked before use)", base_name(f->path));
        return false;
    }
    return true;
}

static bool copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    bool ok = in && out;
    char buf[65536];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in && ferror(in)) ok = false;
    if (in) fclose(in);
    if (out && fclose(out) != 0) ok = false;
    if (!ok) remove(to);
    return ok;
}

// from (in the work folder) to `name` next to the exe: a copy beside it, then renamed over it. A file in use (a DLL
// an earlier run loaded) is renamed out of the way first (.old, deleted the next time).
static bool place(const char *from, const char *name) {
    char to[1200], tmp[1300], old[1300];
    next_to_exe(to, sizeof to, name);
    snprintf(tmp, sizeof tmp, "%s.new", to);
    snprintf(old, sizeof old, "%s.old", to);
    remove(old);
    if (!copy_file(from, tmp)) return false;
    if (plat_replace_file(tmp, to)) return true;
    if (rename(to, old) == 0) {
        if (rename(tmp, to) == 0) return true;
        rename(old, to);  // (put back)
    }
    remove(tmp);
    return false;
}

// ------------------------------------------------------------------ building fe3h-dlss.dll
#ifdef _WIN32
static int run(AddonKind k, const char *const *argv, const char *log) {  // (Cancel ends it within a tenth of a second)
    PlatProc p = plat_spawn(argv, log, false);
    if (!p) return 255;
    int r;
    while ((r = plat_proc_wait(p, false)) < 0) {
        if (g_cancel[k]) { plat_proc_kill(p); return 254; }
        plat_sleep_until_ns(plat_now_ns() + 100000000ull);
    }
    return r;
}

static void log_tail(const char *path) {  // the build's error lines, into fe3hrecomp.log
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[2048];
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, n > (long)sizeof buf - 1 ? n - (long)sizeof buf + 1 : 0, SEEK_SET);
    size_t r = fread(buf, 1, sizeof buf - 1, f);
    buf[r] = 0;
    fclose(f);
    LOG("[addons] %s:\n%s\n", path, buf);
}

// fe3h-dlss.dll in the work folder: fe3h_dlss.c and msvc_shim.c compiled with the shipped zig, linked with NVIDIA's
// nvsdk_ngx_d.lib the way the game code is linked (zig/rt/link.rsp: the runtime built ahead of time). NVIDIA's MSVC
// library names Microsoft's runtime libraries as defaults; msvc_shim.c stands in for what it uses from them.
static bool build_bridge(AddonKind k, char *err, size_t en) {
    Tools t;
    if (!find_tools(&t)) { snprintf(err, en, "the compiler shipped with the game is missing (zig/ or dlss-src/)"); return false; }
    char w[1100], zc[1200];
    work_dir(k, w, sizeof w);
    snprintf(zc, sizeof zc, "%s" SEP "zig-cache", w);  // (its caches in the work folder too: deleted afterwards)
    _putenv_s("ZIG_GLOBAL_CACHE_DIR", zc);
    _putenv_s("ZIG_LOCAL_CACHE_DIR", zc);
    static const char *const units[] = {"fe3h_dlss", "msvc_shim"};
    char obj[2][1200];
    for (int i = 0; i < 2; i++) {
        char src[1200], log[1200], inc1[1200], inc2[1200];
        snprintf(src, sizeof src, "%s" SEP "%s.c", t.src, units[i]);
        snprintf(obj[i], sizeof obj[i], "%s" SEP "%s.o", w, units[i]);
        snprintf(log, sizeof log, "%s" SEP "%s.log", w, units[i]);
        snprintf(inc1, sizeof inc1, "-I%s", t.src);
        snprintf(inc2, sizeof inc2, "-I%s", w);
        const char *argv[] = {t.zig, "cc", "-O2", "-fno-sanitize=undefined", inc1, inc2, "-c", src, "-o", obj[i], NULL};
        set(k, ADDON_WORKING, 0.87f + 0.04f * (float)i, "Building the DLSS bridge (fe3h-dlss.dll)...", NULL);
        if (run(k, argv, log) != 0) {
            if (g_cancel[k]) { snprintf(err, en, "cancelled"); return false; }
            log_tail(log);
            snprintf(err, en, "building fe3h-dlss.dll failed (%s.c; details in fe3hrecomp.log)", units[i]);
            return false;
        }
    }
    char out[1200], lib[1200], rsp[1200], libpath[1200], log[1200];
    snprintf(out, sizeof out, "-OUT:%s" SEP "fe3h-dlss.dll", w);
    work_file(k, &k_ngx[6], lib, sizeof lib);
    snprintf(rsp, sizeof rsp, "@%s" SEP "link.rsp", t.rt);
    snprintf(libpath, sizeof libpath, "-LIBPATH:%s", t.rt);
    snprintf(log, sizeof log, "%s" SEP "link.log", w);
    // (the objects and NVIDIA's library before the runtime: MSVC's inline __local_stdio_printf_options in NVIDIA's
    // library is then used, instead of clashing with MinGW's)
    const char *argv[] = {t.zig, "lld-link", out, obj[0], obj[1], lib, rsp, libpath, "-NODEFAULTLIB:MSVCRT",
                          "-NODEFAULTLIB:OLDNAMES", "-NODEFAULTLIB:msvcprt", "-NODEFAULTLIB:uuid.lib", NULL};
    set(k, ADDON_WORKING, 0.95f, "Linking the DLSS bridge (fe3h-dlss.dll)...", NULL);
    if (run(k, argv, log) != 0) {
        if (g_cancel[k]) { snprintf(err, en, "cancelled"); return false; }
        log_tail(log);
        snprintf(err, en, "linking fe3h-dlss.dll failed (details in fe3hrecomp.log)");
        return false;
    }
    // (not loaded here: NVIDIA's start-up code then runs in the game's process outside the crash guard. The next
    // start loads it under the guard, and checks its interface version.)
    char dll[1200];
    snprintf(dll, sizeof dll, "%s" SEP "fe3h-dlss.dll", w);
    if (file_size(dll) <= 0) { snprintf(err, en, "the build made no fe3h-dlss.dll (details in fe3hrecomp.log)"); return false; }
    return true;
}
#endif

// ------------------------------------------------------------------ the jobs
typedef struct { AddonKind k; bool install; } Job;

static void *job_thread(void *arg) {
    Job j = *(Job *)arg;
    free(arg);
    AddonKind k = j.k;
    const Addon *a = &k_addons[k];
    char w[1100], err[300] = "";
    work_dir(k, w, sizeof w);
    char cache[1100];
    snprintf(cache, sizeof cache, "%s" SEP "cache", rt_data_root());
    mkdir(cache, 0755);
    mkdir(w, 0755);
    if (!j.install) {  // the licence, to show
        char p[1200];
        work_file(k, &a->files[0], p, sizeof p);
        if (!fetch(k, &a->files[0], 0, 0, err, sizeof err)) {
            if (g_cancel[k]) { set(k, ADDON_IDLE, 0, "", ""); return NULL; }
            char m[300];
            snprintf(m, sizeof m, "Couldn't get %s's licence: %s.", a->name, err);
            set(k, ADDON_FAILED, 0, "", m);
            return NULL;
        }
        FILE *f = fopen(p, "rb");
        char *t = f ? calloc(1, (size_t)a->files[0].size + 1) : NULL;
        if (t) fread(t, 1, (size_t)a->files[0].size, f);
        if (f) fclose(f);
        if (!t) { set(k, ADDON_FAILED, 0, "", "Couldn't read the licence."); return NULL; }
        pthread_mutex_lock(&g_lock);
        free(g_license[k]);
        g_license[k] = t;
        pthread_mutex_unlock(&g_lock);
        set(k, g_cancel[k] ? ADDON_IDLE : ADDON_LICENSE, 0, "", "");
        return NULL;
    }
    LOG("[addons] %s: %s's licence accepted; fetching from %s\n", a->short_name, a->name, a->raw);
    long long total = 0, done = 0;
    for (int i = 1; i < a->nfiles; i++) total += a->files[i].size;
    bool ok = true;
    for (int i = 1; i < a->nfiles && ok; i++) {
        char step[96];
        snprintf(step, sizeof step, "Downloading %s from GitHub...", base_name(a->files[i].path));
        set(k, ADDON_WORKING, 0.85f * (float)done / (float)total, step, NULL);
        ok = fetch(k, &a->files[i], done, total, err, sizeof err);
        done += a->files[i].size;
    }
#ifdef _WIN32
    if (ok && k == ADDON_DLSS) ok = build_bridge(k, err, sizeof err);
#endif
    pthread_mutex_lock(&g_lock);  // (past this, Cancel is too late: the files go in)
    if (ok && g_cancel[k]) { ok = false; snprintf(err, sizeof err, "cancelled"); }
    g_committed[k] = ok;
    pthread_mutex_unlock(&g_lock);
    if (ok) {  // into place: the licence, NVIDIA's DLL, and last what the game looks for first (AMD's DLL, the bridge),
               // so a failure part-way leaves nothing the game would take as set up
        set(k, ADDON_WORKING, 0.98f, "Putting the files next to fe3hrecomp.exe...", NULL);
        char p[1200];
        for (int i = 0; i < a->nfiles && ok; i++) {
            if (!a->files[i].to) continue;
            work_file(k, &a->files[i], p, sizeof p);
            ok = place(p, a->files[i].to);
        }
#ifdef _WIN32
        if (ok && k == ADDON_DLSS) {
            snprintf(p, sizeof p, "%s" SEP "fe3h-dlss.dll", w);
            ok = place(p, "fe3h-dlss.dll");
        }
        if (ok && k == ADDON_DLSS) {  // (a new bridge gets a new try, even if DLSS was blocked after a crash)
            char g[1200];
            snprintf(g, sizeof g, "%s" SEP "cache" SEP "dlss_guard.txt", rt_data_root());
            remove(g);
        }
#endif
        if (!ok) snprintf(err, sizeof err, "couldn't write next to fe3hrecomp.exe (is the game folder read-only?)");
    }
    pthread_mutex_lock(&g_lock);
    g_committed[k] = false;
    pthread_mutex_unlock(&g_lock);
    if (ok) plat_remove_tree(w);  // (on a failure the downloads stay: a retry doesn't fetch them again)
    if (!ok && g_cancel[k]) { set(k, ADDON_IDLE, 0, "", "cancelled"); return NULL; }
    if (!ok) {
        char m[300];
        const char *name = k == ADDON_FSR ? "AMD FSR" : k == ADDON_XESS ? "Intel XeSS" : "NVIDIA DLSS";
        snprintf(m, sizeof m, "Couldn't set up %s: %s.", name, err);
        set(k, ADDON_FAILED, 0, "", m);
        return NULL;
    }
    __atomic_store_n(&g_done[k], 1, __ATOMIC_RELEASE);
    set(k, ADDON_DONE, 1, "", k == ADDON_FSR ? "AMD FSR 3 / 4 are set up."
                             : k == ADDON_XESS ? "Intel XeSS is set up. Restart the game to use it."
                                               : "NVIDIA DLSS is set up: restart the game to use it.");
    return NULL;
}

static void start(AddonKind k, bool install) {
    Job *j = malloc(sizeof *j);
    if (!j) return;
    j->k = k;
    j->install = install;
    g_cancel[k] = 0;
    set(k, install ? ADDON_WORKING : ADDON_GETTING_LICENSE, 0, install ? "Starting..." : "Getting the licence...", "");
    pthread_t t;
    if (pthread_create(&t, NULL, job_thread, j) == 0) pthread_detach(t);
    else { free(j); set(k, ADDON_FAILED, 0, "", "Couldn't start."); }
}

void addons_get_license(AddonKind k) {
    if (!addons_supported(k) || addons_busy()) return;
    start(k, false);
}

void addons_accept(AddonKind k) {
    AddonStatus s;
    addons_status(k, &s);
    if (s.state != ADDON_LICENSE || !addons_supported(k) || addons_busy()) return;
    start(k, true);
}

void addons_cancel(AddonKind k) {
    pthread_mutex_lock(&g_lock);
    if (!g_committed[k]) g_cancel[k] = 1;
    if (g_st[k].state == ADDON_LICENSE || g_st[k].state == ADDON_FAILED || g_st[k].state == ADDON_DONE) g_st[k].state = ADDON_IDLE;
    pthread_mutex_unlock(&g_lock);
}

int addons_generation(AddonKind k) { return __atomic_load_n(&g_done[k], __ATOMIC_ACQUIRE); }
