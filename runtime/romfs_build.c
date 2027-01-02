// RomFS image layout (romfs_build.h). Layout as the game's own image: a 0x50-byte header, file data
// from 0x200 (each file 16-byte aligned), then the directory hash table, directory entries, file hash table and file
// entries. The image itself is never written: runtime/services/fs.c serves it from this layout and the files. Entries are found by hash (the game's RomFS code walks the tables itself), so the order inside them only
// has to be consistent: directories and files are sorted by name, children before siblings' children.
#include "romfs_build.h"

#include "platform.h"  // (Windows: POSIX mkdir)
#include "sha256.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif

#define EMPTY 0xFFFFFFFFu

typedef struct Dir Dir;
typedef struct {
    char *name, *path;
    uint64_t size, data_off;
    uint32_t off;  // entry offset in the file table
    Dir *parent;
    int layer;     // (romfs_layout_stack) the folder it comes from
} File;
struct Dir {
    char *name, *path;
    Dir *parent;
    Dir **dirs;
    File **files;
    int ndirs, nfiles;
    uint32_t off;  // entry offset in the directory table
};

static int by_name_dir(const void *a, const void *b) { return strcmp((*(Dir *const *)a)->name, (*(Dir *const *)b)->name); }
static int by_name_file(const void *a, const void *b) { return strcmp((*(File *const *)a)->name, (*(File *const *)b)->name); }

static Dir *scan(const char *path, const char *name, Dir *parent, int depth) {
    if (depth > 32) return NULL;
    DIR *d = opendir(path);
    if (!d) return NULL;
    Dir *dir = calloc(1, sizeof *dir);
    dir->name = strdup(name), dir->path = strdup(path), dir->parent = parent;
    int cd = 0, cf = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;  // (".", "..", and hidden files such as .DS_Store aren't the game's)
        size_t n = strlen(path) + strlen(e->d_name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", path, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) { free(p); continue; }
        if (S_ISDIR(st.st_mode)) {
            Dir *c = scan(p, e->d_name, dir, depth + 1);
            free(p);
            if (!c) continue;
            if (dir->ndirs == cd) dir->dirs = realloc(dir->dirs, sizeof *dir->dirs * (cd = cd ? cd * 2 : 8));
            dir->dirs[dir->ndirs++] = c;
        } else if (S_ISREG(st.st_mode)) {
            File *f = calloc(1, sizeof *f);
            f->name = strdup(e->d_name), f->path = p, f->size = (uint64_t)st.st_size, f->parent = dir;
            if (dir->nfiles == cf) dir->files = realloc(dir->files, sizeof *dir->files * (cf = cf ? cf * 2 : 16));
            dir->files[dir->nfiles++] = f;
        } else {
            free(p);
        }
    }
    closedir(d);
    if (dir->ndirs) qsort(dir->dirs, dir->ndirs, sizeof *dir->dirs, by_name_dir);
    if (dir->nfiles) qsort(dir->files, dir->nfiles, sizeof *dir->files, by_name_file);
    return dir;
}

static void free_tree(Dir *d) {
    if (!d) return;
    for (int i = 0; i < d->ndirs; i++) free_tree(d->dirs[i]);
    for (int i = 0; i < d->nfiles; i++) free(d->files[i]->name), free(d->files[i]->path), free(d->files[i]);
    free(d->dirs), free(d->files), free(d->name), free(d->path), free(d);
}

// A file split into parts: how homebrew dumpers (NXDumpTool and others) store a file over 4 GB on a FAT32 microSD
// card - a folder with the file's name, holding only the parts 00, 01, ... in order. Seen 2026-11 (#26):
// romfs/DATA1.bin (6.9 GB) dumped that way; the copy had one file too many and the game hung reading it.
static bool split_file(const Dir *d) {
    if (!d || d->ndirs || d->nfiles < 2 || !strchr(d->name, '.')) return false;  // (the game's folders have no dot)
    for (int i = 0; i < d->nfiles; i++) {  // (sorted by name)
        char want[8];
        snprintf(want, sizeof want, "%02d", i);
        if (strcmp(d->files[i]->name, want)) return false;
    }
    return true;
}

// flat lists, in table order
typedef struct { Dir **dirs; File **files; int nd, nf, cd, cf; } Lists;
static void flatten(Dir *d, Lists *l) {
    for (int i = 0; i < d->nfiles; i++) {
        if (l->nf == l->cf) l->files = realloc(l->files, sizeof *l->files * (l->cf = l->cf ? l->cf * 2 : 256));
        l->files[l->nf++] = d->files[i];
    }
    for (int i = 0; i < d->ndirs; i++) {
        if (l->nd == l->cd) l->dirs = realloc(l->dirs, sizeof *l->dirs * (l->cd = l->cd ? l->cd * 2 : 64));
        l->dirs[l->nd++] = d->dirs[i];
    }
    for (int i = 0; i < d->ndirs; i++) flatten(d->dirs[i], l);
}

// the RomFS name hash and bucket count (as the game's RomFS code computes them)
static uint32_t name_hash(uint32_t parent, const char *name) {
    uint32_t h = parent ^ 123456789u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) h = ((h >> 5) | (h << 27)) ^ *p;
    return h;
}
static uint32_t bucket_count(uint32_t n) {
    if (n < 3) return 3;
    if (n < 19) return n | 1;
    uint32_t c = n;
    while (c % 2 == 0 || c % 3 == 0 || c % 5 == 0 || c % 7 == 0 || c % 11 == 0 || c % 13 == 0 || c % 17 == 0) c++;
    return c;
}

static uint32_t align4(uint32_t x) { return (x + 3) & ~3u; }
static uint64_t align16(uint64_t x) { return (x + 15) & ~15ull; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

bool romfs_dlc_archive(const char *dir, char *name, size_t cap) {
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *dot = strrchr(e->d_name, '.');
        if (dot && (!strcasecmp(dot, ".nsp") || !strcasecmp(dot, ".nca") || !strcasecmp(dot, ".xci") ||
                    !strcasecmp(dot, ".nsz"))) {
            if (name && cap) snprintf(name, cap, "%s", e->d_name);
            closedir(d);
            return true;
        }
    }
    closedir(d);
    return false;
}

// Check the old writer's header and the end of the file table before offering an image
// as a fallback. A directory, placeholder or truncated copy isn't a usable backup.
bool romfs_dlc_image(const char *path) {
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size <= ROMFS_DATA_START) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint64_t h[10];
    bool ok = fread(h, sizeof h, 1, f) == 1 && h[0] == sizeof h && h[9] == ROMFS_DATA_START &&
              h[7] >= h[9] && h[7] < (uint64_t)st.st_size && h[8] && h[8] <= (uint64_t)st.st_size - h[7];
    fclose(f);
    return ok;
}

bool romfs_dlc_replacement(const char *dir, uint64_t id) {
    if (romfs_dlc_archive(dir, NULL, 0)) return false;
    for (int i = 0; i < 2; i++) {
        char path[1200];
        struct stat st;
        int n = snprintf(path, sizeof path, "%s/DATA%d.bin", dir, i);
        if (n < 0 || (size_t)n >= sizeof path || stat(path, &st) || !S_ISREG(st.st_mode)) return false;
        FILE *f = fopen(path, "rb");
        if (!f) return false;
        // Pack 005 ships an empty DATA1.bin. A zero-length index is never usable.
        bool readable = (i == 1 && id == 0x010055D009F79005ull && !st.st_size) || fgetc(f) != EOF;
        fclose(f);
        if (!readable) return false;
    }
    return true;
}

bool romfs_check_clean(const char *dir, char *why, size_t why_size) {
    // Sizes, and for the small files read at start their SHA-256 (2.5 MB in all: well under a second). A copy with
    // the right files and sizes can still be wrong inside: a player's Yuzu-extracted 1.2.0 (2026-11) passed the old
    // size check, then the game waited forever after Play. DATA1.bin (6.9 GB) by size only.
    static const struct { const char *rel; uint64_t size; const char *sha256; } known[] = {
        {"DATA0.bin", 997120ull, "f5f857a33e27c4bb04edb9bb68d2f877359bfd3d192d4af032dfaa18a3db3862"},
        {"DATA1.bin", 6936719456ull, NULL},
        {"patch4/INFO0.bin", 348480ull, "ba4990d33b446bce03450a324345cf0c35fb987efc8ed2a31a2aa14764c2ed31"},
        {"patch4/INFO1.bin", 1137360ull, "c72fc9e8e0211aaf38c96bb48b1b94048cf5bf7551b7b5eee22fe8cf19c22aba"},
        {"patch4/INFO2.bin", 16ull, "cd51c5b482395f8277d8c2c19e0203284bd9fcc44baab1ecd4b19f3eca544fc2"},
    };
    if (why_size) why[0] = 0;
    Dir *t = scan(dir, "", NULL, 0);
    if (!t) { snprintf(why, why_size, "can't read the game data"); return false; }
    Lists l = {0};
    flatten(t, &l);
    bool clean = true;
    size_t dl = strlen(dir);
    for (int i = 0; clean && i < l.nd; i++)
        if (split_file(l.dirs[i])) {
            snprintf(why, why_size, "romfs/%s is split into parts (a dump to a FAT32 microSD card): set up the game "
                     "files again", strlen(l.dirs[i]->path) > dl ? l.dirs[i]->path + dl + 1 : l.dirs[i]->name);
            clean = false;
        }
    if (clean) {
        char bad_file[128] = {0};
        for (size_t k = 0; !bad_file[0] && k < sizeof known / sizeof *known; k++) {
            const File *f = NULL;
            for (int i = 0; i < l.nf && !f; i++)
                if (strlen(l.files[i]->path) > dl && !strcmp(l.files[i]->path + dl + 1, known[k].rel)) f = l.files[i];
            char hex[65];
            if (!f || f->size != known[k].size ||
                (known[k].sha256 && (!sha256_file_hex(f->path, hex) || strcmp(hex, known[k].sha256)))) {
                snprintf(bad_file, sizeof bad_file, "romfs/%s %s", known[k].rel,
                         f ? "differs from a clean 1.2.0 copy" : "is missing");
            }
        }
        if (bad_file[0] && l.nf != ROMFS_CLEAN_FILES) {
            snprintf(why, why_size, "%s; %d files in romfs, a clean 1.2.0 copy has %d", bad_file, l.nf,
                     ROMFS_CLEAN_FILES);
            clean = false;
        } else if (bad_file[0]) {
            snprintf(why, why_size, "%s", bad_file);
            clean = false;
        } else if (l.nf != ROMFS_CLEAN_FILES) {
            snprintf(why, why_size, "%d files in romfs, a clean 1.2.0 copy has %d", l.nf, ROMFS_CLEAN_FILES);
            clean = false;
        }
    }
    free(l.dirs), free(l.files);
    free_tree(t);
    return clean;
}

uint64_t romfs_dir_bytes(const char *dir) {
    Dir *t = scan(dir, "", NULL, 0);
    if (!t) return 0;
    Lists l = {0};
    flatten(t, &l);
    uint64_t n = 0;
    for (int i = 0; i < l.nf; i++) n += l.files[i]->size;
    free(l.dirs), free(l.files);
    free_tree(t);
    return n;
}

// ---- stacking (mods): the tree of a later folder merged into the tree so far
typedef struct { int layer; RomfsStackNote note; void *ctx; } Stack;

static void set_layer(Dir *d, int layer) {
    for (int i = 0; i < d->nfiles; i++) d->files[i]->layer = layer;
    for (int i = 0; i < d->ndirs; i++) set_layer(d->dirs[i], layer);
}

static void note_new(Dir *d, const char *rel, const Stack *s) {  // (a whole folder new to the image)
    char p[1024];
    for (int i = 0; i < d->nfiles; i++) {
        snprintf(p, sizeof p, "%s%s%s", rel, rel[0] ? "/" : "", d->files[i]->name);
        s->note(s->ctx, s->layer, p, -1);
    }
    for (int i = 0; i < d->ndirs; i++) {
        snprintf(p, sizeof p, "%s%s%s", rel, rel[0] ? "/" : "", d->dirs[i]->name);
        note_new(d->dirs[i], p, s);
    }
}

// Moves src's contents into dst (src is left empty, to be freed).
static void merge_tree(Dir *dst, Dir *src, const char *rel, const Stack *s) {
    char p[1024];
    for (int i = 0; i < src->nfiles; i++) {
        File *f = src->files[i];
        snprintf(p, sizeof p, "%s%s%s", rel, rel[0] ? "/" : "", f->name);
        File *old = NULL;
        for (int k = 0; k < dst->nfiles && !old; k++)
            if (!strcmp(dst->files[k]->name, f->name)) old = dst->files[k];
        if (s->note) s->note(s->ctx, s->layer, p, old ? old->layer : -1);
        if (old) {  // replaced: the entry keeps its place, its data comes from the later folder
            free(old->path);
            old->path = f->path, old->size = f->size, old->layer = f->layer;
            free(f->name), free(f);
        } else {
            f->parent = dst;
            dst->files = realloc(dst->files, sizeof *dst->files * (dst->nfiles + 1));
            dst->files[dst->nfiles++] = f;
        }
    }
    src->nfiles = 0;
    for (int i = 0; i < src->ndirs; i++) {
        Dir *d = src->dirs[i];
        snprintf(p, sizeof p, "%s%s%s", rel, rel[0] ? "/" : "", d->name);
        Dir *old = NULL;
        for (int k = 0; k < dst->ndirs && !old; k++)
            if (!strcmp(dst->dirs[k]->name, d->name)) old = dst->dirs[k];
        if (old) {
            merge_tree(old, d, p, s);
            free_tree(d);
        } else {
            if (s->note) note_new(d, p, s);
            d->parent = dst;
            dst->dirs = realloc(dst->dirs, sizeof *dst->dirs * (dst->ndirs + 1));
            dst->dirs[dst->ndirs++] = d;
        }
    }
    src->ndirs = 0;
    if (dst->ndirs) qsort(dst->dirs, dst->ndirs, sizeof *dst->dirs, by_name_dir);
    if (dst->nfiles) qsort(dst->files, dst->nfiles, sizeof *dst->files, by_name_file);
}

bool romfs_layout(const char *dir, RomfsLayout *out, char *why, size_t why_size) {
    return romfs_layout_stack(&dir, 1, out, NULL, NULL, why, why_size);
}

bool romfs_layout_stack(const char *const *dirs, int ndirs, RomfsLayout *out, RomfsStackNote note, void *ctx,
                        char *why, size_t why_size) {
    #define FAIL(...) do { if (why) snprintf(why, why_size, __VA_ARGS__); goto fail; } while (0)
    bool ok = false;
    uint8_t *dtab = NULL, *ftab = NULL;
    uint32_t *dbuckets = NULL, *fbuckets = NULL;
    Lists l = {0};
    memset(out, 0, sizeof *out);
    const char *dir = dirs[0];
    Dir *root = scan(dir, "", NULL, 0);
    if (!root) FAIL("can't read %s", dir);
    for (int k = 1; k < ndirs; k++) {
        Dir *top = scan(dirs[k], "", NULL, 0);
        if (!top) FAIL("can't read %s", dirs[k]);
        set_layer(top, k);
        Stack s = {k, note, ctx};
        merge_tree(root, top, "", &s);
        free_tree(top);
    }
    // table order: root, then each directory's subdirectories as flatten() lists them; files likewise
    if (l.nd == l.cd) l.dirs = realloc(l.dirs, sizeof *l.dirs * (l.cd = 64));
    l.dirs[l.nd++] = root;
    flatten(root, &l);
    if (!l.nf) FAIL("no files in %s", dir);

    // entry offsets
    uint32_t dsize = 0, fsize = 0;
    for (int i = 0; i < l.nd; i++) l.dirs[i]->off = dsize, dsize += 0x18 + align4((uint32_t)strlen(l.dirs[i]->name));
    for (int i = 0; i < l.nf; i++) l.files[i]->off = fsize, fsize += 0x20 + align4((uint32_t)strlen(l.files[i]->name));
    // file data offsets (relative to the data start), each 16-byte aligned
    uint64_t data = 0;
    for (int i = 0; i < l.nf; i++) {
        data = align16(data);
        l.files[i]->data_off = data;
        data += l.files[i]->size;
    }

    uint32_t nbd = bucket_count((uint32_t)l.nd), nbf = bucket_count((uint32_t)l.nf);
    dbuckets = malloc(4 * nbd), fbuckets = malloc(4 * nbf);
    for (uint32_t i = 0; i < nbd; i++) dbuckets[i] = EMPTY;
    for (uint32_t i = 0; i < nbf; i++) fbuckets[i] = EMPTY;
    dtab = calloc(1, dsize), ftab = calloc(1, fsize);
    for (int i = 0; i < l.nd; i++) {
        Dir *d = l.dirs[i];
        uint8_t *e = dtab + d->off;
        uint32_t parent = d->parent ? d->parent->off : 0, nl = (uint32_t)strlen(d->name);
        uint32_t sib = EMPTY;
        if (d->parent)
            for (int k = 0; k + 1 < d->parent->ndirs; k++)
                if (d->parent->dirs[k] == d) sib = d->parent->dirs[k + 1]->off;
        uint32_t h = name_hash(parent, d->name) % nbd;
        put32(e, parent);
        put32(e + 4, sib);
        put32(e + 8, d->ndirs ? d->dirs[0]->off : EMPTY);
        put32(e + 12, d->nfiles ? d->files[0]->off : EMPTY);
        put32(e + 16, dbuckets[h]);
        put32(e + 20, nl);
        memcpy(e + 0x18, d->name, nl);
        dbuckets[h] = d->off;
    }
    for (int i = 0; i < l.nf; i++) {
        File *f = l.files[i];
        uint8_t *e = ftab + f->off;
        uint32_t nl = (uint32_t)strlen(f->name), sib = EMPTY;
        for (int k = 0; k + 1 < f->parent->nfiles; k++)
            if (f->parent->files[k] == f) sib = f->parent->files[k + 1]->off;
        uint32_t h = name_hash(f->parent->off, f->name) % nbf;
        put32(e, f->parent->off);
        put32(e + 4, sib);
        put64(e + 8, f->data_off);
        put64(e + 16, f->size);
        put32(e + 24, fbuckets[h]);
        put32(e + 28, nl);
        memcpy(e + 0x20, f->name, nl);
        fbuckets[h] = f->off;
    }

    // header: tables after the file data (4-byte aligned)
    uint64_t dhash_off = (ROMFS_DATA_START + data + 3) & ~3ull;
    uint64_t dmeta_off = dhash_off + 4ull * nbd, fhash_off = dmeta_off + dsize, fmeta_off = fhash_off + 4ull * nbf;
    uint64_t hv[10] = {0x50, dhash_off, 4ull * nbd, dmeta_off, dsize, fhash_off, 4ull * nbf, fmeta_off, fsize, ROMFS_DATA_START};
    memcpy(out->header, hv, sizeof hv);
    // the tables, one blob from dhash_off: dir hash, dir entries, file hash, file entries
    out->tables_off = dhash_off;
    out->tables_size = fmeta_off + fsize - dhash_off;
    out->tables = malloc(out->tables_size);
    memcpy(out->tables, dbuckets, 4ull * nbd);
    memcpy(out->tables + (dmeta_off - dhash_off), dtab, dsize);
    memcpy(out->tables + (fhash_off - dhash_off), fbuckets, 4ull * nbf);
    memcpy(out->tables + (fmeta_off - dhash_off), ftab, fsize);
    out->size = fmeta_off + fsize;
    out->files = malloc(sizeof *out->files * l.nf);
    out->nfiles = l.nf;
    for (int i = 0; i < l.nf; i++)  // (in data order: sorted by start)
        out->files[i] = (RomfsLayoutFile){ROMFS_DATA_START + l.files[i]->data_off, l.files[i]->size, strdup(l.files[i]->path)};
    ok = true;
fail:
    free(dtab), free(ftab), free(dbuckets), free(fbuckets), free(l.dirs), free(l.files);
    free_tree(root);
    return ok;
    #undef FAIL
}

bool romfs_layout_zeros(const char *const *names, const uint64_t *sizes, int n, RomfsLayout *out, char *why,
                        size_t why_size) {
    #define FAILZ(...) do { if (why) snprintf(why, why_size, __VA_ARGS__); return false; } while (0)
    memset(out, 0, sizeof *out);
    if (n < 1) FAILZ("no files");
    for (int i = 0; i < n; i++) {
        if (!names[i][0] || strchr(names[i], '/')) FAILZ("%s: not a plain file name", names[i]);
        if (i && strcmp(names[i - 1], names[i]) >= 0) FAILZ("%s: names not sorted", names[i]);  // (romfs_layout's order)
    }
    // the root directory (no name) holding the n files, laid out as romfs_layout lays out a folder of them
    uint32_t dsize = 0x18, fsize = 0, *foff = malloc(sizeof *foff * n);
    uint64_t *data_off = malloc(sizeof *data_off * n), data = 0;
    for (int i = 0; i < n; i++) foff[i] = fsize, fsize += 0x20 + align4((uint32_t)strlen(names[i]));
    for (int i = 0; i < n; i++) data = align16(data), data_off[i] = data, data += sizes[i];
    uint32_t nbd = bucket_count(1), nbf = bucket_count((uint32_t)n);
    uint64_t dhash_off = (ROMFS_DATA_START + data + 3) & ~3ull;
    uint64_t dmeta_off = dhash_off + 4ull * nbd, fhash_off = dmeta_off + dsize, fmeta_off = fhash_off + 4ull * nbf;
    out->tables_off = dhash_off;
    out->tables_size = fmeta_off + fsize - dhash_off;
    out->tables = malloc(out->tables_size);
    uint8_t *dbk = out->tables, *dtab = out->tables + (dmeta_off - dhash_off);
    uint8_t *fbk = out->tables + (fhash_off - dhash_off), *ftab = out->tables + (fmeta_off - dhash_off);
    memset(ftab, 0, fsize);
    for (uint32_t i = 0; i < nbd; i++) put32(dbk + 4 * i, EMPTY);
    for (uint32_t i = 0; i < nbf; i++) put32(fbk + 4 * i, EMPTY);
    uint32_t h = name_hash(0, "") % nbd;  // root
    put32(dtab, 0), put32(dtab + 4, EMPTY), put32(dtab + 8, EMPTY), put32(dtab + 12, 0), put32(dtab + 16, EMPTY);
    put32(dtab + 20, 0);
    put32(dbk + 4 * h, 0);
    for (int i = 0; i < n; i++) {
        uint8_t *e = ftab + foff[i];
        uint32_t nl = (uint32_t)strlen(names[i]), hf = name_hash(0, names[i]) % nbf, prev;
        memcpy(&prev, fbk + 4 * hf, 4);
        put32(e, 0);
        put32(e + 4, i + 1 < n ? foff[i + 1] : EMPTY);
        put64(e + 8, data_off[i]);
        put64(e + 16, sizes[i]);
        put32(e + 24, prev);
        put32(e + 28, nl);
        memcpy(e + 0x20, names[i], nl);
        put32(fbk + 4 * hf, foff[i]);
    }
    uint64_t hv[10] = {0x50, dhash_off, 4ull * nbd, dmeta_off, dsize, fhash_off, 4ull * nbf, fmeta_off, fsize, ROMFS_DATA_START};
    memcpy(out->header, hv, sizeof hv);
    out->size = fmeta_off + fsize;
    out->files = malloc(sizeof *out->files * n);
    out->nfiles = n;
    for (int i = 0; i < n; i++) out->files[i] = (RomfsLayoutFile){ROMFS_DATA_START + data_off[i], sizes[i], strdup(names[i])};
    free(foff), free(data_off);
    return true;
    #undef FAILZ
}

void romfs_layout_free(RomfsLayout *l) {
    for (int i = 0; i < l->nfiles; i++) free(l->files[i].path);
    free(l->files), free(l->tables);
    memset(l, 0, sizeof *l);
}

// ------------------------------------------------------------------ copying the player's folder
// A new file to write, never an existing one (NULL, errno EEXIST). The files set up here can be hard links to the
// player's own game files, and fopen(dst, "wb") on a name whose remove() failed (Windows: held open by another
// program) would truncate the player's file through the link. Upstream LAS Recomp ffabf28.
static FILE *create_new(const char *path) {
#ifdef O_BINARY
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_BINARY, 0644);
#else
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
#endif
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (fd >= 0 && !f) close(fd);
    return f;
}

static bool copy_file(const char *src, const char *dst, uint64_t size, uint64_t *done, uint64_t total,
                      void (*progress)(uint64_t, uint64_t)) {
    remove(dst);
#ifdef __APPLE__
    if (clonefile(src, dst, 0) == 0) goto linked;  // (APFS: a copy-on-write clone, instant)
#endif
#ifdef _WIN32
    if (CreateHardLinkA(dst, src, NULL)) goto linked;  // (same NTFS volume: a hard link)
#else
    if (link(src, dst) == 0) goto linked;  // (same volume: a hard link)
#endif
    {
        // (dst is gone - removed above - unless that failed: then it may still be a link to the player's file, and
        // this fails rather than write into it)
        FILE *in = fopen(src, "rb"), *out = in ? create_new(dst) : NULL;
        bool ok = in && out;
        static uint8_t buf[1 << 20];
        while (ok) {
            size_t n = fread(buf, 1, sizeof buf, in);
            if (!n) break;
            if (fwrite(buf, 1, n, out) != n) ok = false;
            *done += n;
            if (progress) progress(*done, total);
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0) ok = false;
        return ok;
    }
linked:
    *done += size;
    if (progress) progress(*done, total);
    return true;
}

// A split file (split_file) written out as the one file it was: its parts one after another
static bool join_parts(const Dir *d, const char *dst, uint64_t *done, uint64_t total,
                       void (*progress)(uint64_t, uint64_t)) {
    remove(dst);
    FILE *out = create_new(dst);  // (likewise: never into a name that's still there)
    bool ok = out != NULL;
    uint64_t want = 0, wrote = 0;
    static uint8_t buf[1 << 20];
    for (int i = 0; ok && i < d->nfiles; i++) {
        FILE *in = fopen(d->files[i]->path, "rb");
        if (!in) { ok = false; break; }
        want += d->files[i]->size;
        size_t n;
        while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) {
            if (fwrite(buf, 1, n, out) != n) ok = false;
            wrote += n;
            *done += n;
            if (progress) progress(*done, total);
        }
        fclose(in);
    }
    if (out && fclose(out) != 0) ok = false;
    if (wrote != want) ok = false;
    fprintf(stderr, "[romfs] %s a split file: %s (%d parts, %llu bytes)\n", ok ? "joined" : "couldn't join", dst,
            d->nfiles, (unsigned long long)wrote);
    if (!ok) remove(dst);
    return ok;
}

static bool copy_dir(Dir *d, const char *dst, uint64_t *done, uint64_t total, void (*progress)(uint64_t, uint64_t)) {
    mkdir(dst, 0755);
    for (int i = 0; i < d->nfiles; i++) {
        size_t n = strlen(dst) + strlen(d->files[i]->name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", dst, d->files[i]->name);
        bool ok = copy_file(d->files[i]->path, p, d->files[i]->size, done, total, progress);
        free(p);
        if (!ok) return false;
    }
    for (int i = 0; i < d->ndirs; i++) {
        size_t n = strlen(dst) + strlen(d->dirs[i]->name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", dst, d->dirs[i]->name);
        bool ok = split_file(d->dirs[i]) ? join_parts(d->dirs[i], p, done, total, progress)
                                         : copy_dir(d->dirs[i], p, done, total, progress);
        free(p);
        if (!ok) return false;
    }
    return true;
}

bool romfs_copy_tree(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t)) {
    Dir *t = scan(src, "", NULL, 0);
    if (!t) return false;
    Lists l = {0};
    flatten(t, &l);
    uint64_t total = 0, done = 0;
    for (int i = 0; i < l.nf; i++) total += l.files[i]->size;
    bool ok = copy_dir(t, dst, &done, total, progress);
    free(l.dirs), free(l.files);
    free_tree(t);
    return ok;
}
