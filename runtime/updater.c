// Update check and one-click update (runtime/updater.h).
//
// Check: the newest release (Forgejo API, releases/latest: no drafts or pre-releases) against this version. Only
// when the player agreed (Settings: update_check), once per start of the start screen. Nothing is sent but the
// request itself (the user agent names the program and its version).
//
// Update (Windows, from a release folder): the release's zip and its .sha256 are downloaded with Windows' own
// curl.exe into <program folder>/.update/, the zip's hash is checked, then it is unpacked there with Windows' own
// tar.exe. The new files replace the program's own: every top-level entry the new or the old files.txt names
// (make dist writes it: the files of the package) is renamed to <name>.old - Windows allows that for the running
// .exe and its DLLs - and the new one moved in. Any failure puts the old ones back. The next start deletes the .old
// ones (listed in .update-old.txt) and .update/. Nothing else in the folder is touched: game files, mods, saves,
// shader caches, settings, cheats and logs are not in files.txt, and a package naming any of them is refused.
//
// LARECOMP_UPDATE_BASE=<url>/ (test): read latest.json, the zip and its .sha256 from there instead (file:/// works).
#include "updater.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <strings.h>
#endif

#include "paths.h"
#include "platform.h"
#include "sha256.h"

#define LOG(...) fprintf(stderr, __VA_ARGS__)  // (rt.h's, without the CPU headers)

#define REPO_URL "https://git.onerag90.de/recomps/fe3h-recomp"
#define API_LATEST "https://git.onerag90.de/api/v1/repos/recomps/fe3h-recomp/releases/latest"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static UpdStatus g_st;
static char g_current[32];
static long long g_zip_size = -1;  // (from the release's assets: the download's progress)
static char g_page[256];

static void set_state(UpdState s, const char *msg) {
    pthread_mutex_lock(&g_lock);
    g_st.state = s;
    if (msg) snprintf(g_st.msg, sizeof g_st.msg, "%s", msg);
    pthread_mutex_unlock(&g_lock);
    if (msg && *msg) LOG("[update] %s\n", msg);
}

void updater_status(UpdStatus *out) {
    pthread_mutex_lock(&g_lock);
    *out = g_st;
    pthread_mutex_unlock(&g_lock);
}

const char *updater_release_page(void) {  // (the UI thread's copy)
    static char page[256];
    pthread_mutex_lock(&g_lock);
    snprintf(page, sizeof page, "%s", g_page[0] ? g_page : REPO_URL "/releases");
    pthread_mutex_unlock(&g_lock);
    return page;
}

// ------------------------------------------------------------------ helpers
static void path_join(char *out, size_t n, const char *a, const char *b) {
    size_t l = strlen(a);
    snprintf(out, n, "%s%s%s", a, l && (a[l - 1] == '/' || a[l - 1] == '\\') ? "" : "/", b);
}

static bool exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static long long file_size(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 ? (long long)st.st_size : -1;
}

static bool remove_any(const char *p) {  // a file or a whole folder
    if (!exists(p)) return true;
    if (is_dir(p)) return plat_remove_tree(p);
    return remove(p) == 0;
}

static char *read_file(const char *p, size_t max, size_t *len) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    char *b = malloc(max + 1);
    size_t n = b ? fread(b, 1, max, f) : 0;
    fclose(f);
    if (!b) return NULL;
    b[n] = 0;
    if (len) *len = n;
    return b;
}

// "v1.2.3" / "1.2.3": a comparable number; -1 if not exactly that (a release tag goes into file names and URLs).
// This build's own version may carry a suffix ("0.2.1-test"): strict = false.
static long long version_rank_x(const char *v, bool strict) {
    int a, b, c, n = 0;
    if (*v == 'v') v++;
    for (const char *p = v; *p && (strict || (*p != '-' && *p != '+')); p++)
        if (!((*p >= '0' && *p <= '9') || *p == '.')) return -1;
    if (sscanf(v, "%4d.%4d.%4d%n", &a, &b, &c, &n) != 3 || a < 0 || b < 0 || c < 0 || b > 4095 || c > 4095) return -1;
    if (v[n] && (strict || (v[n] != '-' && v[n] != '+'))) return -1;
    return ((long long)a << 24) + ((long long)b << 12) + c;
}
static long long version_rank(const char *v) { return version_rank_x(v, true); }

// The string value of "key" in a JSON text, from `from` on (just enough for the API's flat answers)
static bool json_str(const char *body, const char *key, char *out, size_t n, const char **after) {
    char k[64];
    snprintf(k, sizeof k, "\"%s\"", key);
    const char *p = strstr(body, k);
    if (!p) return false;
    p += strlen(k);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p++ != ':') return false;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p++ != '"') return false;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < n) out[i++] = *p++;
    out[i] = 0;
    if (after) *after = p;
    return *p == '"';
}

static const char *curl_path(void) {
#ifdef _WIN32
    static char p[300];
    const char *sr = getenv("SystemRoot");
    snprintf(p, sizeof p, "%s\\System32\\curl.exe", sr ? sr : "C:\\Windows");
    return p;
#else
    return "/usr/bin/curl";
#endif
}

// Wine / Proton has no curl.exe: every check ended as "offline, or the server didn't answer" there. Looked up once.
const char *updater_no_check(void) {
    static int have = -1;
    static char msg[300];
    if (have < 0) {
        if (plat_wine_version())
            snprintf(msg, sizeof msg, "Checking for updates doesn't work under Wine or Proton. New versions are in "
                                      "RecompLauncher and on the release page.");
        else snprintf(msg, sizeof msg, "Checking for updates needs curl, which isn't on this PC (%s). New versions are on "
                                       "the release page.", curl_path());
        have = exists(curl_path());
    }
    return have ? NULL : msg;
}

// curl <url> -o <out>: true on success. The download's errors go to <out>.log. max_s 0: a download, which may take as
// long as it needs while it moves (stalled under 1 KB/s for a minute: given up), retried twice
static PlatProc curl_start(const char *url, const char *out, int max_s) {
    char ua[64], tmo[16], log[1100];
    snprintf(ua, sizeof ua, "FE3H-Recomp/%s", g_current);
    snprintf(tmo, sizeof tmo, "%d", max_s);
    snprintf(log, sizeof log, "%s.log", out);
    remove(out);
    const char *quick[] = {curl_path(), "-fsSL", "--max-time", tmo, "-A", ua, "-o", out, url, NULL};
    const char *slow[] = {curl_path(), "-fsSL", "--retry", "2", "--speed-limit", "1024", "--speed-time", "60", "-A", ua,
                          "-o", out, url, NULL};
    return plat_spawn(max_s ? quick : slow, log, false);
}

intptr_t updater_curl_start(const char *url, const char *out, int max_s) { return curl_start(url, out, max_s); }

static bool curl_get(const char *url, const char *out, int max_s) {
    PlatProc p = curl_start(url, out, max_s);
    return p && plat_proc_wait(p, true) == 0 && exists(out);
}

static const char *base_url(void) {  // (test) LARECOMP_UPDATE_BASE, ending in /: file:/// or https:// only
    const char *b = getenv("LARECOMP_UPDATE_BASE");
    return b && (!strncmp(b, "file:///", 8) || !strncmp(b, "https://", 8)) ? b : NULL;
}

// ------------------------------------------------------------------ check
static void *check_thread(void *arg) {
    (void)arg;
    char dir[1100], out[1200];
    path_join(dir, sizeof dir, rt_data_root(), "cache");
    mkdir(dir, 0755);
    path_join(out, sizeof out, dir, "update-check.json");
    char url[600];
    if (base_url()) snprintf(url, sizeof url, "%slatest.json", base_url());
    else snprintf(url, sizeof url, "%s", API_LATEST);
    bool ok = curl_get(url, out, 15);
    char *body = ok ? read_file(out, 1 << 20, NULL) : NULL;
    remove(out);
    char log[1300];
    snprintf(log, sizeof log, "%s.log", out);
    remove(log);
    char tag[32] = "";
    if (!body || !json_str(body, "tag_name", tag, sizeof tag, NULL) || version_rank(tag) < 0) {
        free(body);
        set_state(UPD_CHECK_FAILED, "Couldn't check for updates (offline, or the server didn't answer).");
        return NULL;
    }
    // the Windows package's size, from the release's assets (for the download's progress)
    char zip[96];
    snprintf(zip, sizeof zip, "FE3H-Recomp-%s-windows.zip", tag + (tag[0] == 'v'));
    char key[128];
    snprintf(key, sizeof key, "\"name\":\"%s\"", zip);
    long long size = -1;
    const char *a = strstr(body, key), *sz = a ? strstr(a, "\"size\":") : NULL;
    if (sz) size = atoll(sz + 7);
    free(body);
    pthread_mutex_lock(&g_lock);
    snprintf(g_page, sizeof g_page, REPO_URL "/releases/tag/%s", tag);
    snprintf(g_st.tag, sizeof g_st.tag, "%s", tag);
    snprintf(g_st.version, sizeof g_st.version, "%s", tag + (tag[0] == 'v'));
    g_zip_size = size;
    pthread_mutex_unlock(&g_lock);
    if (version_rank(tag) > version_rank_x(g_current, false)) {
        char m[160];
        snprintf(m, sizeof m, "Version %s is available (this is %s).", tag + (tag[0] == 'v'), g_current);
        set_state(UPD_AVAILABLE, m);
    } else {
        set_state(UPD_LATEST, "");
        LOG("[update] %s is the newest release\n", g_current);
    }
    return NULL;
}

void updater_check(const char *current) {
    snprintf(g_current, sizeof g_current, "%s", current);
    pthread_mutex_lock(&g_lock);
    UpdState s = g_st.state;
    pthread_mutex_unlock(&g_lock);
    if (s == UPD_CHECKING || (s >= UPD_DOWNLOADING && s != UPD_FAILED)) return;  // (busy, or an update under way / done)
    const char *no = updater_no_check();
    if (no) { set_state(UPD_CHECK_FAILED, no); return; }
    set_state(UPD_CHECKING, "");
    LOG("[update] checking %s (this is %s)\n", base_url() ? base_url() : "git.onerag90.de", g_current);
    pthread_t t;
    if (pthread_create(&t, NULL, check_thread, NULL) == 0) pthread_detach(t);
    else set_state(UPD_CHECK_FAILED, "Couldn't check for updates.");
}

// ------------------------------------------------------------------ install
static bool g_blocked;  // (the start screen is setting the game files up / building the game code: it uses the helpers)
void updater_set_blocked(bool b) { g_blocked = b; }
bool updater_blocked(void) { return g_blocked; }

bool updater_can_install(void) {
#ifdef _WIN32
    // (files.txt alone marks a release folder: rt_dev_mode() is also true there, when it's started from its own
    // folder - the extracted/ next to it is in the working directory - so it can't be used to tell them apart)
    static int logged;
    const char *why = NULL;
    const char *d = rt_exe_dir();
    char p[1100];
    if (!d || !*d) why = "the program's folder is unknown";
    else {
        path_join(p, sizeof p, d, "files.txt");
        if (!exists(p)) why = "no files.txt next to the program (not a release folder)";
        else if (!plat_exe_path(p, sizeof p)) why = "the program's path is unknown";
        else {
            const char *base = strrchr(p, '\\');
            if (strrchr(p, '/') > base) base = strrchr(p, '/');
            if (strcasecmp(base ? base + 1 : p, "fe3hrecomp.exe")) why = "the program was renamed (not fe3hrecomp.exe)";
        }
    }
    if (why && !logged++) LOG("[update] this copy can't update itself: %s\n", why);
    return !why;
#else
    return false;
#endif
}

// A top-level name a package may use: letters, digits and . _ + - only; no leading dot, none at the end (Windows
// drops trailing dots and spaces: "save." would be "save"), no 8.3 short names (they have a ~), no device names.
static bool safe_top(const char *t) {
    size_t l = strlen(t);
    if (!l || l >= 128 || t[0] == '.' || t[l - 1] == '.') return false;
    for (const char *c = t; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '_' ||
              *c == '+' || *c == '-'))
            return false;
    static const char *const dev[] = {"con", "prn", "aux", "nul", NULL};
    size_t stem = strcspn(t, ".");
    for (int i = 0; dev[i]; i++)
        if (stem == 3 && !strncasecmp(t, dev[i], 3)) return false;
    if (stem == 4 && (!strncasecmp(t, "com", 3) || !strncasecmp(t, "lpt", 3)) && t[3] >= '0' && t[3] <= '9') return false;
    return true;
}

// A deeper path component: no . / .., no characters Windows forbids, nothing it would drop at the end
static bool safe_part(const char *c, size_t l) {
    if (!l || (l == 1 && c[0] == '.') || (l == 2 && c[0] == '.' && c[1] == '.') || c[l - 1] == '.' || c[l - 1] == ' ') return false;
    for (size_t i = 0; i < l; i++)
        if ((unsigned char)c[i] < 32 || strchr("<>:\"|?*\\", c[i])) return false;
    return true;
}

// What a package may never bring (the player's own files next to the program): first path component, any case
static bool protected_name(const char *top) {
    static const char *const names[] = {"extracted", "mods", "save", "cache", "rando", "fonts", "fe3hrecomp.ini",
                                        "larecomp.ini", "cheats.txt", ".update", ".update-old.txt", NULL};
    for (int i = 0; names[i]; i++)
        if (!strcasecmp(top, names[i])) return true;
    size_t l = strlen(top);
    if (l >= 4 && !strcasecmp(top + l - 4, ".log")) return true;  // (fe3hrecomp.log, its backups)
    if (l >= 4 && !strcasecmp(top + l - 4, ".old")) return true;
    return false;
}

// The top-level names of a files.txt (one relative path per line, '/' separated): false if one is unsafe
#define MAX_TOPS 256
static bool read_tops(const char *list, char tops[][128], int *n, bool *has_exe) {
    *n = 0;
    if (has_exe) *has_exe = false;
    size_t len;
    char *b = read_file(list, 8 << 20, &len);
    if (!b) return false;
    bool ok = true;
    for (char *line = strtok(b, "\r\n"); line && ok; line = strtok(NULL, "\r\n")) {
        if (!*line) continue;
        char top[128];
        size_t k = strcspn(line, "/");
        if (k == 0 || k >= sizeof top) { ok = false; break; }
        memcpy(top, line, k);
        top[k] = 0;
        if (!safe_top(top) || protected_name(top)) { LOG("[update] refused name in the file list: %s\n", line); ok = false; break; }
        for (const char *c = line + k; *c == '/' && ok;) {  // (the rest of the path, part by part)
            c++;
            size_t pl = strcspn(c, "/");
            if (!safe_part(c, pl)) { LOG("[update] refused path in the file list: %s\n", line); ok = false; }
            c += pl;
        }
        if (!ok) break;
        if (has_exe && !strcasecmp(line, "fe3hrecomp.exe")) *has_exe = true;
        bool seen = false;
        for (int i = 0; i < *n && !seen; i++) seen = !strcasecmp(tops[i], top);
        if (!seen) {
            if (*n >= MAX_TOPS) { ok = false; break; }
            snprintf(tops[(*n)++], 128, "%s", top);
        }
    }
    free(b);
    return ok;
}

static bool all_listed_exist(const char *root, const char *list) {
    char *b = read_file(list, 8 << 20, NULL);
    if (!b) return false;
    bool ok = true;
    for (char *line = strtok(b, "\r\n"); line && ok; line = strtok(NULL, "\r\n")) {
        if (!*line) continue;
        char p[1400];
        path_join(p, sizeof p, root, line);
        if (!exists(p)) { LOG("[update] the package lacks %s\n", line); ok = false; }
    }
    free(b);
    return ok;
}

// Is <name> (a ".old" entry) one a finished update left (.update-old.txt)? Only those may be deleted.
static bool listed_old(const char *dir, const char *name) {
    char list[1200];
    path_join(list, sizeof list, dir, ".update-old.txt");
    char *b = read_file(list, 1 << 16, NULL);
    bool found = false;
    for (char *line = b ? strtok(b, "\r\n") : NULL; line && !found; line = strtok(NULL, "\r\n")) found = !strcasecmp(line, name);
    free(b);
    return found;
}

static bool in_list(char t[][128], int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (!strcasecmp(t[i], name)) return true;
    return false;
}

// The swap: tops of the old and new lists to <name>.old, the new ones in. 1: done; 0: failed, everything put back;
// -1: failed and not everything could be put back (err says what).
static int swap_in(const char *dir, const char *src, char nt[][128], int nn, char ot[][128], int on, char *err, size_t en) {
    static char moved_old[2 * MAX_TOPS][128];  // renamed to .old (to put back)
    static char moved_new[MAX_TOPS][128];      // moved in (to take out again)
    static bool moved_own[2 * MAX_TOPS];       // (moved_old: to .backup, not .old)
    int nmo = 0, nmn = 0, backup_n = 0;
    (void)backup_n;
    bool ok = true;
    char a[1400], b[1400];
    for (int pass = 0; pass < 2 && ok; pass++) {
        int cnt = pass ? on : nn;
        for (int i = 0; i < cnt && ok; i++) {
            const char *t = pass ? ot[i] : nt[i];
            path_join(a, sizeof a, dir, t);
            if (!exists(a)) continue;
            bool done = false;
            for (int j = 0; j < nmo && !done; j++) done = !strcasecmp(moved_old[j], t);
            if (done) continue;
            // a top the old package didn't have but the folder does (the player's own file): kept, as <name>.backup
            bool own = !pass && !in_list(ot, on, t);
            snprintf(b, sizeof b, own ? "%s.backup" : "%s.old", a);
            if (exists(b)) {
                char nm[140];
                snprintf(nm, sizeof nm, "%s.old", t);
                if (own || !listed_old(dir, nm) || !remove_any(b) || exists(b)) {  // (only a leftover of an update goes)
                    snprintf(err, en, "%s is in the way", b);
                    ok = false;
                    break;
                }
            }
            if (rename(a, b) != 0) { snprintf(err, en, "couldn't move %s aside (%s)", t, strerror(errno)); ok = false; break; }
            if (own) LOG("[update] %s isn't one of the program's files: kept as %s.backup\n", t, t), backup_n++;
            snprintf(moved_old[nmo], 128, "%s", t);
            moved_own[nmo++] = own;
        }
    }
    for (int i = 0; i < nn && ok; i++) {
        path_join(a, sizeof a, src, nt[i]);
        path_join(b, sizeof b, dir, nt[i]);
        if (rename(a, b) != 0) { snprintf(err, en, "couldn't move in %s (%s)", nt[i], strerror(errno)); ok = false; break; }
        snprintf(moved_new[nmn++], 128, "%s", nt[i]);
    }
    char list[1200];
    path_join(list, sizeof list, dir, ".update-old.txt");
    if (ok) {  // (what the next start deletes)
        FILE *f = fopen(list, "wb");
        for (int i = 0; f && i < nmo; i++)
            if (!moved_own[i]) fprintf(f, "%s.old\n", moved_old[i]);
        if (f) fclose(f);
        return 1;
    }
    bool restored = true;
    for (int i = nmn - 1; i >= 0; i--) {  // put everything back as it was
        path_join(a, sizeof a, dir, moved_new[i]);
        path_join(b, sizeof b, src, moved_new[i]);
        if (rename(a, b) != 0) LOG("[update] rollback: couldn't move %s out again\n", moved_new[i]), restored = false;
    }
    for (int i = nmo - 1; i >= 0; i--) {
        path_join(a, sizeof a, dir, moved_old[i]);
        snprintf(b, sizeof b, moved_own[i] ? "%s.backup" : "%s.old", a);
        if (rename(b, a) != 0) LOG("[update] rollback: couldn't put %s back\n", moved_old[i]), restored = false;
    }
    return restored ? 0 : -1;
}

static void fail(const char *what) {
    char m[300];
    snprintf(m, sizeof m, "The update didn't install: %s. Nothing was changed.", what);
    set_state(UPD_FAILED, m);
}

static void fail_broken(void) {  // (a failed swap that couldn't be fully undone)
    set_state(UPD_BROKEN, "The update failed and some program files couldn't be put back. Download the new version from "
                          "the release page and unzip it over this folder (your game files, mods and saves stay).");
}

static void *install_thread(void *arg) {
    (void)arg;
    char tag[32], ver[32];
    long long zip_size;
    pthread_mutex_lock(&g_lock);
    snprintf(tag, sizeof tag, "%s", g_st.tag);
    snprintf(ver, sizeof ver, "%s", g_st.version);
    zip_size = g_zip_size;
    g_st.progress = -1;
    pthread_mutex_unlock(&g_lock);
    const char *dir = rt_exe_dir();
    char work[1100], zip[1200], sum[1200], unpack[1200], name[96], url[700];
    path_join(work, sizeof work, dir, ".update");
    if (!remove_any(work) || exists(work)) { fail("an earlier update's .update folder couldn't be removed"); return NULL; }
    if (mkdir(work, 0755) != 0) { fail("its folder can't be written to"); return NULL; }
    snprintf(name, sizeof name, "FE3H-Recomp-%s-windows.zip", ver);
    path_join(zip, sizeof zip, work, name);
    snprintf(sum, sizeof sum, "%s.sha256", zip);
    path_join(unpack, sizeof unpack, work, "new");
    // the checksum first (small), then the package, with its progress
    if (base_url()) snprintf(url, sizeof url, "%s%s.sha256", base_url(), name);
    else snprintf(url, sizeof url, REPO_URL "/releases/download/%s/%s.sha256", tag, name);
    set_state(UPD_DOWNLOADING, "Downloading the update...");
    if (!curl_get(url, sum, 0)) { fail("its checksum file couldn't be downloaded"); return NULL; }
    char want[65] = "";
    {
        char *b = read_file(sum, 4096, NULL);
        int i = 0;
        for (const char *p = b; p && *p && i < 64; p++) {
            char ch = *p >= 'A' && *p <= 'F' ? (char)(*p - 'A' + 'a') : *p;
            if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')) want[i++] = ch;
            else break;
        }
        want[i] = 0;
        free(b);
    }
    if (strlen(want) != 64) { fail("its checksum file isn't valid"); return NULL; }
    if (base_url()) snprintf(url, sizeof url, "%s%s", base_url(), name);
    else snprintf(url, sizeof url, REPO_URL "/releases/download/%s/%s", tag, name);
    PlatProc p = curl_start(url, zip, 0);
    if (!p) { fail("the download couldn't start (curl.exe missing?)"); return NULL; }
    int rc;
    while ((rc = plat_proc_wait(p, false)) == -1) {
        long long got = file_size(zip);
        pthread_mutex_lock(&g_lock);
        g_st.progress = zip_size > 0 && got >= 0 ? (float)((double)got / (double)zip_size) : -1;
        if (g_st.progress > 1) g_st.progress = 1;
        pthread_mutex_unlock(&g_lock);
        plat_sleep_until_ns(plat_now_ns() + 200000000ull);
    }
    if (rc != 0 || !exists(zip)) { fail("the download failed (check the connection)"); return NULL; }
    set_state(UPD_VERIFYING, "Checking the download...");
    char got[65] = "";
    if (!sha256_file_hex(zip, got) || strcmp(got, want) != 0) {
        LOG("[update] checksum: want %s, got %s\n", want, got);
        fail("the download is damaged (its checksum doesn't match)");
        return NULL;
    }
    set_state(UPD_INSTALLING, "Installing the update...");
    mkdir(unpack, 0755);
#ifdef _WIN32
    char tar[300];
    const char *sr = getenv("SystemRoot");
    snprintf(tar, sizeof tar, "%s\\System32\\tar.exe", sr ? sr : "C:\\Windows");
    char tlog[1300];
    snprintf(tlog, sizeof tlog, "%s.tar.log", zip);
    const char *av[] = {tar, "-xf", zip, "-C", unpack, NULL};
    PlatProc tp = plat_spawn(av, tlog, false);
    if (!tp || plat_proc_wait(tp, true) != 0) { fail("the package couldn't be unpacked"); return NULL; }
#endif
    char root[1300], nlist[1400], olist[1200];
    path_join(root, sizeof root, unpack, RT_APP_NAME);  // (the zip holds one folder: "FE3H Recomp")
    path_join(nlist, sizeof nlist, root, "files.txt");
    path_join(olist, sizeof olist, dir, "files.txt");
    static char nt[MAX_TOPS][128], ot[MAX_TOPS][128];
    int nn = 0, on = 0;
    bool has_exe = false;
    if (!read_tops(nlist, nt, &nn, &has_exe) || !has_exe || !all_listed_exist(root, nlist)) {
        fail("the package isn't a complete " RT_APP_NAME " release");
        return NULL;
    }
    if (!read_tops(olist, ot, &on, NULL)) on = 0;  // (an unreadable old list: only what the new one names is replaced)
    char err[300] = "";
    int sw = swap_in(dir, root, nt, nn, ot, on, err, sizeof err);
    if (sw <= 0) {
        LOG("[update] %s\n", err);
        if (sw < 0) fail_broken();
        else fail("a program file couldn't be replaced (is another copy running, or an antivirus scanning it?)");
        return NULL;
    }
    char m[160];
    snprintf(m, sizeof m, "Version %s is installed. Restarting...", ver);
    set_state(UPD_READY, m);
    return NULL;
}

void updater_install(void) {
    pthread_mutex_lock(&g_lock);
    UpdState s = g_st.state;
    bool have = g_st.tag[0] != 0;
    pthread_mutex_unlock(&g_lock);
    if ((s != UPD_AVAILABLE && s != UPD_FAILED) || !have || g_blocked || !updater_can_install()) return;
    set_state(UPD_DOWNLOADING, "");
    pthread_t t;
    if (pthread_create(&t, NULL, install_thread, NULL) == 0) pthread_detach(t);
    else fail("it couldn't start");
}

// ------------------------------------------------------------------ after an update
void updater_startup(void) {
    const char *dir = rt_exe_dir();
    if (!dir || !*dir) return;
    char list[1200], p[1400];
    path_join(list, sizeof list, dir, ".update-old.txt");
    char *b = read_file(list, 1 << 16, NULL);
    if (b) {
        bool all = true;
        uint64_t until = plat_now_ns() + 3000000000ull;  // (the previous process may still be exiting: up to 3 s in all)
        for (char *line = strtok(b, "\r\n"); line; line = strtok(NULL, "\r\n")) {
            size_t l = strlen(line);
            char top[128];
            if (l < 5 || l - 4 >= sizeof top || strcasecmp(line + l - 4, ".old")) continue;
            memcpy(top, line, l - 4);
            top[l - 4] = 0;
            if (!safe_top(top) || protected_name(top)) continue;
            path_join(p, sizeof p, dir, line);
            while (exists(p) && !remove_any(p) && plat_now_ns() < until) plat_sleep_until_ns(plat_now_ns() + 300000000ull);
            if (exists(p)) all = false;  // (tried again at the next start)
        }
        free(b);
        if (all) remove(list);
        LOG("[update] old program files %s\n", all ? "removed" : "not all removed yet (next start)");
    }
    path_join(p, sizeof p, dir, ".update");
    if (is_dir(p)) remove_any(p);
}

void updater_restart(void) {
#ifdef _WIN32
    _putenv("LASRECOMP_LOG_APPEND=");  // (the new version starts its own log)
#else
    unsetenv("LASRECOMP_LOG_APPEND");
#endif
    plat_exec(NULL);
    pthread_mutex_lock(&g_lock);  // (still here: the new version is installed, it just didn't start)
    snprintf(g_st.msg, sizeof g_st.msg, "The update is installed, but " RT_APP_NAME " couldn't restart: please start it again.");
    pthread_mutex_unlock(&g_lock);
}
