// Mods (mods.h): the load order, the stack of folders the game's data image is laid out from, and the merged update
// indexes.
//
// Three Houses mods use the game's own update system. Each romfs/patchN/ of the game has an index, INFO0.bin: records
// of 0x120 bytes (an entry id, sizes, a flag, then a 0x100-byte "rom:/..." path), sorted by id; INFO2.bin holds their
// count. A mod ships a whole patchN/INFO0.bin: every record of the game's, some pointing at its own files instead, and
// new ones. Laid over each other, the last mod's index would hide every other mod's records, so when enabled mods
// ship an index, a merged one is written: the game's records, then each mod's differences from them in load order.
// It goes on top of the stack (<game files>/mods/.merged/romfs/patchN/), rebuilt at every start.
#include "mods.h"

#include "platform.h"  // (Windows: POSIX mkdir)

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG(...) fprintf(stderr, __VA_ARGS__)  // (as runtime/rt.h)

#define MAX_MODS 64
#define REC 0x120        // one INFO0.bin record
#define MAX_PATCH 9      // patch1 .. patch9
#define MAX_CONFLICT_LOG 20

typedef struct {
    char name[256];
    char romfs[1400];  // <game files>/mods/<name>/romfs
    int new_files, replaced_game, replaced_mod;
} Mod;

static char g_root[1024];       // the game files folder
static char g_base[1024];       // its romfs
static char g_merged[1200];     // <game files>/mods/.merged/romfs
static Mod g_mods[MAX_MODS];
static int g_nmods;
static bool g_has_merged;
static const char *g_stack[MAX_MODS + 2];
static int g_conflicts;         // conflicts logged (the rest only counted)

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void mkdirs(const char *path) {  // (each missing folder on the way)
    char p[1200];
    strlcpy(p, path, sizeof p);
    for (char *c = p + 1; *c; c++)
        if (*c == '/' || *c == '\\') {
            char k = *c;
            *c = 0;
            mkdir(p, 0755);
            *c = k;
        }
    mkdir(p, 0755);
}

// A whole file into memory (NULL: missing / unreadable). *size: its size.
static uint8_t *read_all(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n > 0 ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) free(b), b = NULL;
    fclose(f);
    *size = b ? (size_t)n : 0;
    return b;
}

static bool write_all(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

// ------------------------------------------------------------------ load order
static void load_order(void) {
    char path[1200], line[256];
    snprintf(path, sizeof path, "%s/mods/load_order.txt", g_root);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    bool first = true;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if (first && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) s += 3;  // (UTF-8 mark)
        first = false;
        while (*s == ' ' || *s == '\t') s++;
        size_t n = strlen(s);
        while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
        if (!n || s[0] == '#') continue;
        if (s[0] == '.' || strchr(s, '/') || strchr(s, '\\')) { LOG("[mods] \"%s\": not a mod folder name, skipped\n", s); continue; }
        bool dup = false;
        for (int i = 0; i < g_nmods; i++) dup |= !strcmp(g_mods[i].name, s);
        if (dup) continue;
        if (g_nmods == MAX_MODS) { LOG("[mods] more than %d mods listed: the rest are skipped\n", MAX_MODS); break; }
        Mod *m = &g_mods[g_nmods];
        memset(m, 0, sizeof *m);
        strlcpy(m->name, s, sizeof m->name);
        snprintf(m->romfs, sizeof m->romfs, "%s/mods/%s/romfs", g_root, s);
        if (!is_dir(m->romfs)) {
            LOG("[mods] %s: no romfs folder in mods/%s, skipped\n", s, s);
            continue;
        }
        char exefs[1400];
        snprintf(exefs, sizeof exefs, "%s/mods/%s/exefs", g_root, s);
        if (is_dir(exefs))
            LOG("[mods] %s: has an exefs folder (code changes): those can't apply to the recompiled game, only its data "
                "is used\n", s);
        g_nmods++;
    }
    fclose(f);
}

// ------------------------------------------------------------------ merged update indexes
typedef struct { uint64_t id; const uint8_t *rec, *base; int owner; } Entry;  // owner: -1 the game's, else a mod

static int by_id(const void *a, const void *b) {
    uint64_t x = ((const Entry *)a)->id, y = ((const Entry *)b)->id;
    return x < y ? -1 : x > y;
}

static uint64_t rec_id(const uint8_t *r) { uint64_t v; memcpy(&v, r, 8); return v; }

static void conflict(const char *fmt, ...) {
    if (g_conflicts++ < MAX_CONFLICT_LOG) {
        va_list ap;
        va_start(ap, fmt);
        fprintf(stderr, "[mods] conflict: ");
        vfprintf(stderr, fmt, ap);
        fprintf(stderr, "\n");
        va_end(ap);
    } else if (g_conflicts == MAX_CONFLICT_LOG + 1) {
        LOG("[mods] (more conflicts: counted, not listed)\n");
    }
}

// Merges patchN/INFO0.bin of the game and the enabled mods that ship one. false: no mod ships one.
static bool merge_index(int pn) {
    char path[1600], merged0[1300], merged2[1300];
    snprintf(merged0, sizeof merged0, "%s/patch%d/INFO0.bin", g_merged, pn);
    snprintf(merged2, sizeof merged2, "%s/patch%d/INFO2.bin", g_merged, pn);
    uint8_t *mod_idx[MAX_MODS] = {0};
    size_t mod_size[MAX_MODS] = {0};
    int nidx = 0;
    for (int i = 0; i < g_nmods; i++) {
        snprintf(path, sizeof path, "%s/patch%d/INFO0.bin", g_mods[i].romfs, pn);
        if (!is_file(path)) continue;
        mod_idx[i] = read_all(path, &mod_size[i]);
        if (!mod_idx[i] || mod_size[i] % REC) {
            LOG("[mods] %s: patch%d/INFO0.bin isn't an index (%zu bytes), not merged\n", g_mods[i].name, pn, mod_size[i]);
            free(mod_idx[i]), mod_idx[i] = NULL;
            continue;
        }
        nidx++;
    }
    if (!nidx) {  // (a merged index from an earlier start, for mods no longer on: not in the stack, removed anyway)
        remove(merged0), remove(merged2);
        return false;
    }
    size_t bsize = 0;
    snprintf(path, sizeof path, "%s/patch%d/INFO0.bin", g_base, pn);
    uint8_t *base = read_all(path, &bsize);
    if (bsize % REC) bsize -= bsize % REC;
    size_t n = bsize / REC, cap = n + 64;
    Entry *e = malloc(sizeof *e * cap);
    for (size_t i = 0; i < n; i++) e[i] = (Entry){rec_id(base + i * REC), base + i * REC, base + i * REC, -1};
    qsort(e, n, sizeof *e, by_id);

    for (int m = 0; m < g_nmods; m++) {
        if (!mod_idx[m]) continue;
        int changed = 0, added = 0;
        size_t nb = n;  // (entries before this mod: looked up by id; this mod's own new ones come after)
        for (size_t r = 0; r < mod_size[m] / REC; r++) {
            const uint8_t *rec = mod_idx[m] + r * REC;
            Entry key = {rec_id(rec), NULL, NULL, 0};
            Entry *x = bsearch(&key, e, nb, sizeof *e, by_id);
            if (x) {
                if (x->base && !memcmp(rec, x->base, REC)) continue;  // the game's record: unchanged by this mod
                if (!memcmp(rec, x->rec, REC)) continue;
                if (x->owner >= 0)
                    conflict("patch%d index entry %llu: changed by %s and by %s (later in the load order: used)", pn,
                             (unsigned long long)key.id, g_mods[x->owner].name, g_mods[m].name);
                x->rec = rec, x->owner = m;
                changed++;
            } else {
                if (n == cap) e = realloc(e, sizeof *e * (cap *= 2));
                e[n++] = (Entry){key.id, rec, NULL, m};
                added++;
            }
        }
        qsort(e, n, sizeof *e, by_id);
        LOG("[mods] %s: patch%d index: %d entr%s changed, %d added\n", g_mods[m].name, pn, changed, changed == 1 ? "y" : "ies", added);
    }

    // A mod that points an entry at its own file hides another mod's replacement of the game's file for that entry.
    for (size_t i = 0; i < n; i++) {
        if (e[i].owner < 0 || !e[i].base || !memcmp(e[i].rec + 0x20, e[i].base + 0x20, 0x100)) continue;  // (same file)
        char rel[0x101];
        memcpy(rel, e[i].base + 0x20, 0x100);
        rel[0x100] = 0;
        if (strncmp(rel, "rom:/", 5)) continue;
        for (int m = 0; m < g_nmods; m++) {
            if (m == e[i].owner) continue;
            snprintf(path, sizeof path, "%s/%s", g_mods[m].romfs, rel + 5);
            if (is_file(path))
                conflict("%s: %s changes this entry of the update index, so %s's copy of the file isn't used",
                         rel + 5, g_mods[e[i].owner].name, g_mods[m].name);
        }
    }

    uint8_t *out = malloc(n * REC + 1);
    for (size_t i = 0; i < n; i++) memcpy(out + i * REC, e[i].rec, REC);
    uint8_t info2[16] = {0};
    size_t s2 = 0;
    snprintf(path, sizeof path, "%s/patch%d/INFO2.bin", g_base, pn);
    uint8_t *b2 = read_all(path, &s2);
    for (int m = g_nmods - 1; !b2 && m >= 0; m--) {  // (the game has none for this folder: the last mod's)
        snprintf(path, sizeof path, "%s/patch%d/INFO2.bin", g_mods[m].romfs, pn);
        b2 = read_all(path, &s2);
    }
    if (b2) memcpy(info2, b2, s2 < 16 ? s2 : 16);
    free(b2);
    uint64_t count = n;
    memcpy(info2, &count, 8);  // the entry count; the second value is kept as it is
    snprintf(path, sizeof path, "%s/patch%d", g_merged, pn);
    mkdirs(path);
    bool ok = write_all(merged0, out, n * REC) && write_all(merged2, info2, sizeof info2);
    if (ok) LOG("[mods] patch%d index merged: %zu entries (the game's: %zu)\n", pn, n, bsize / REC);
    else LOG("[mods] can't write the merged patch%d index in %s: mods' index changes may clash\n", pn, g_merged);
    free(out), free(e), free(base);
    for (int i = 0; i < g_nmods; i++) free(mod_idx[i]);
    return ok;
}

// ------------------------------------------------------------------ the stack
int mods_romfs_stack(const char *romfs_dir, const char *const **dirs) {
    g_nmods = 0, g_has_merged = false, g_conflicts = 0;
    strlcpy(g_base, romfs_dir, sizeof g_base);
    strlcpy(g_root, romfs_dir, sizeof g_root);
    size_t cut = strlen(g_root);
    while (cut && g_root[cut - 1] != '/' && g_root[cut - 1] != '\\') cut--;  // (drop the last component, "romfs")
    g_root[cut ? cut - 1 : 0] = 0;
    if (!g_root[0]) strlcpy(g_root, ".", sizeof g_root);
    snprintf(g_merged, sizeof g_merged, "%s/mods/.merged/romfs", g_root);

    int n = 0;
    g_stack[n++] = g_base;
    load_order();
    if (g_nmods) {
        char list[2048] = "";
        for (int i = 0; i < g_nmods; i++) {
            if (i) strlcat(list, ", ", sizeof list);
            strlcat(list, g_mods[i].name, sizeof list);
        }
        LOG("[mods] load order (later wins): %s\n", list);
        for (int i = 0; i < g_nmods; i++) g_stack[n++] = g_mods[i].romfs;
        for (int pn = 1; pn <= MAX_PATCH; pn++) g_has_merged |= merge_index(pn);
        if (g_has_merged) g_stack[n++] = g_merged;
    }
    *dirs = g_stack;
    return n;
}

int mods_dlc_stack(const char *dlc_romfs, uint64_t id, const char *const **dirs) {
    static char base[1200], mod[MAX_MODS][1400];
    static const char *stack[MAX_MODS + 1];
    strlcpy(base, dlc_romfs, sizeof base);
    int n = 0;
    stack[n++] = base;
    for (int i = 0; i < g_nmods; i++) {
        snprintf(mod[i], sizeof mod[i], "%s/mods/%.255s/dlc/%016llX/romfs", g_root, g_mods[i].name, (unsigned long long)id);
        if (!is_dir(mod[i]))  // (the folder name in lower case: case matters outside Windows)
            snprintf(mod[i], sizeof mod[i], "%s/mods/%.255s/dlc/%016llx/romfs", g_root, g_mods[i].name, (unsigned long long)id);
        if (!is_dir(mod[i])) continue;
        LOG("[mods] %s: DLC %016llX's data from mods/%s/dlc/%016llX\n", g_mods[i].name, (unsigned long long)id,
            g_mods[i].name, (unsigned long long)id);
        stack[n++] = mod[i];
    }
    *dirs = stack;
    return n;
}

void mods_note_file(void *ctx, int dir, const char *rel, int replaced) {
    (void)ctx;
    if (dir < 1 || dir > g_nmods) return;  // (the merged indexes)
    Mod *m = &g_mods[dir - 1];
    if (replaced < 0) m->new_files++;
    else if (replaced == 0) m->replaced_game++;
    else {
        m->replaced_mod++;
        const char *slash = strrchr(rel, '/');
        bool index = slash && (!strcmp(slash, "/INFO0.bin") || !strcmp(slash, "/INFO2.bin"));
        if (!(index && g_has_merged))  // (the indexes are merged instead)
            conflict("%s: in %s and in %s (later in the load order: used)", rel, g_mods[replaced - 1].name, m->name);
    }
}

void mods_report(void) {
    for (int i = 0; i < g_nmods; i++) {
        Mod *m = &g_mods[i];
        LOG("[mods] %s: %d new file%s, %d replacing the game's", m->name, m->new_files, m->new_files == 1 ? "" : "s", m->replaced_game);
        if (m->replaced_mod) LOG(", %d replacing earlier mods'", m->replaced_mod);
        LOG("\n");
    }
    if (g_conflicts) LOG("[mods] %d conflict%s between enabled mods (see above)\n", g_conflicts, g_conflicts == 1 ? "" : "s");
}
