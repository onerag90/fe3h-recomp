// System data archives the game mounts by id (fsp-srv OpenDataStorageByDataId, services/fs.c), other than DLC.
//
// A Switch keeps these on the console, not in the game, and the SDK aborts when one it asks for can't be opened.
// #90: the profanity filter (nn::ngc) mounts its word lists (0100000000000823) when it starts, which the game does
// every so often while walking around the monastery (seen on 2026-12-30 in Part II); "not available" ended the game
// with svcBreak in nn::fs::QueryMountSystemDataCacheSize. So the archives below get a stand-in: a RomFS image made in
// memory (romfs_layout_zeros) whose files hold zeros. Nothing of the console's is shipped or needed. With it, the filter
// starts, reads version.dat and asks for nothing more; it then finds no words to filter.
//
// A folder <game files>/sysdata/<16-digit id>/ takes the place of an archive (for testing: its files are served as a
// DLC's are). LARECOMP_SYSDATA=0: none of this (every system data archive "not available", as before 0.3.2).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#undef IN   // (windows.h's empty parameter markers; ipc.h defines its own)
#undef OUT
#endif

#include <pthread.h>

#include "../hle.h"
#include "../ipc.h"
#include "../romfs_build.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

// The archives given a stand-in, and its files (sorted by name; all zeros).
typedef struct {
    uint64_t id;
    const char *what;
    const char *const *names;
    const uint64_t *sizes;
    int n;
} Known;
static const char *const ngword2_names[] = {"version.dat"};
static const uint64_t ngword2_sizes[] = {4};
static const Known known[] = {
    {0x0100000000000823ull, "the profanity filter's word lists", ngword2_names, ngword2_sizes, 1},
};

#define MAX_SYSDATA 8
typedef struct {
    uint64_t id;
    bool open, zeros;  // zeros: the stand-in (nothing to read from disk)
    RomfsLayout lay;
    char *seen;  // per file: its first read logged
    int mounts;
} SysData;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static SysData arcs[MAX_SYSDATA];
static int narcs;

// <game files>/sysdata: g_romfs_dir is <game files>/romfs.
static void sysdata_root(char *out, size_t n) {
    const char *r = g_romfs_dir ? g_romfs_dir : "extracted/romfs";
    size_t l = strlen(r);
    while (l && (r[l - 1] == '/' || r[l - 1] == '\\')) l--;
    size_t cut = l;
    while (cut && r[cut - 1] != '/' && r[cut - 1] != '\\') cut--;  // (drop the last component, "romfs")
    snprintf(out, n, "%.*ssysdata", (int)cut, r);
}

static const Known *find_known(uint64_t id) {
    for (size_t i = 0; i < sizeof known / sizeof *known; i++)
        if (known[i].id == id) return &known[i];
    return NULL;
}

// The archive's image: a folder for it, else the stand-in. NULL: neither (not available).
static SysData *find_or_open(uint64_t id) {
    for (int i = 0; i < narcs; i++)
        if (arcs[i].id == id) return arcs[i].open ? &arcs[i] : NULL;
    if (narcs == MAX_SYSDATA) return NULL;
    SysData *x = &arcs[narcs++];  // (kept when not available too: asked and logged once)
    memset(x, 0, sizeof *x);
    x->id = id;
    char root[1024], dir[1100], why[256] = "";
    sysdata_root(root, sizeof root);
    snprintf(dir, sizeof dir, "%s/%016llX", root, (unsigned long long)id);
    struct stat sb;
    const Known *k = find_known(id);
    if (stat(dir, &sb) == 0) {
        if (!romfs_layout(dir, &x->lay, why, sizeof why)) {
            LOG("[sysdata] %016llx: %s\n", (unsigned long long)id, why);
            return NULL;
        }
        LOG("[sysdata] %016llx: %d file(s) from %s\n", (unsigned long long)id, x->lay.nfiles, dir);
    } else if (k) {
        if (!romfs_layout_zeros(k->names, k->sizes, k->n, &x->lay, why, sizeof why)) {
            LOG("[sysdata] %016llx: %s\n", (unsigned long long)id, why);
            return NULL;
        }
        x->zeros = true;
        LOG("[sysdata] %016llx (%s): a stand-in, %d empty file(s)\n", (unsigned long long)id, k->what, x->lay.nfiles);
    } else {
        LOG("[sysdata] %016llx: not available (no stand-in for it)\n", (unsigned long long)id);
        return NULL;
    }
    x->seen = calloc((size_t)x->lay.nfiles + 1, 1);
    x->open = true;
    return x;
}

// n bytes of the archive's image at off (gaps and past the end: zeros). false: a file couldn't be read.
static bool sysdata_read(SysData *x, uint8_t *dst, uint64_t n, uint64_t off) {
    memset(dst, 0, n);
    const RomfsLayout *l = &x->lay;
    uint64_t end = off + n;
    if (off < ROMFS_DATA_START) memcpy(dst, l->header + off, (end < ROMFS_DATA_START ? end : ROMFS_DATA_START) - off);
    uint64_t ta = l->tables_off, tb = ta + l->tables_size;
    if (off < tb && end > ta) {
        uint64_t a = off > ta ? off : ta, b = end < tb ? end : tb;
        memcpy(dst + (a - off), l->tables + (a - ta), b - a);
    }
    bool ok = true;
    for (int i = 0; i < l->nfiles; i++) {
        const RomfsLayoutFile *f = &l->files[i];
        uint64_t a = off > f->start ? off : f->start, b = end < f->start + f->size ? end : f->start + f->size;
        if (a >= b) continue;
        if (!x->seen[i]) {
            x->seen[i] = 1;
            LOG("[sysdata] %016llx: the game reads %s\n", (unsigned long long)x->id, f->path);
        }
        if (x->zeros) continue;  // (already zeros)
        int fd = open(f->path, O_RDONLY | O_BINARY);
        if (fd < 0 || pread(fd, dst + (a - off), b - a, (off_t)(a - f->start)) != (ssize_t)(b - a)) {
            LOG("[sysdata] can't read %s\n", f->path);
            ok = false;
        }
        if (fd >= 0) close(fd);
    }
    return ok;
}

static void sysdata_storage(Service *s, IpcReq *req, IpcResp *resp) {
    SysData *x = s->state;
    switch (req->cmd) {
    case 0: {  // Read(offset, size) -> B buffer
        uint64_t off = IN(uint64_t, 0), size = IN(uint64_t, 8);
        IpcBuf *b = out_buf(req, 0);
        if (!b) { resp->result = MAKE_RESULT(2, 6001); break; }
        if (size > b->size) size = b->size;
        pthread_mutex_lock(&lock);
        if (!sysdata_read(x, (uint8_t *)(uintptr_t)b->addr, size, off))
            LOG("[sysdata] read %016llx at %llx failed\n", (unsigned long long)x->id, (unsigned long long)off);
        pthread_mutex_unlock(&lock);
        break;
    }
    case 4: OUT(uint64_t, 0) = x->lay.size; resp_size(resp, 8); break;  // GetSize
    default: LOG("[sysdata] IStorage cmd %u (ok)\n", req->cmd);
    }
}

// fsp-srv OpenDataStorageByDataId (services/fs.c): a system data archive (or its stand-in), or NULL (not available).
Service *sysdata_open_storage(uint64_t id) {
    const char *e = getenv("LARECOMP_SYSDATA");
    if (e && *e == '0') return NULL;
    pthread_mutex_lock(&lock);
    SysData *x = find_or_open(id);
    bool first = x && x->mounts++ == 0;
    pthread_mutex_unlock(&lock);
    if (!x) return NULL;
    if (first) LOG("[sysdata] mounted %016llx (%llu bytes; later mounts not logged)\n", (unsigned long long)id,
                   (unsigned long long)x->lay.size);
    return service_new("IStorage(sysdata)", sysdata_storage, x);
}
