// (test, LARECOMP_SHADER_LIST) The shader list: what vertex / fragment programs and pipelines a session used, with each
// shader's place in the player's own files, so that a first start can build them before the game asks (after HWDER's
// pipeline catalog, github.com/blocker-3/HWDER: the idea, no code). The prewarm does the same for places already visited
// (cache/warm.bin), but its records are of cached translations: useless on a PC that never made them.
//
// shader-list.bin holds hashes, places, sizes and pipeline states. No code: the player's PC reads that from its own files.
//
// =record: every program and pipeline is noted when the game first uses it in the session, whether the prewarm built it or
// not, so it can stay on in normal play. The list is written every few seconds while it grows; an existing one is added to.
// The files are only searched (a minute or so, in the background) once a shader turns up whose place isn't known. =convert: the same from the prewarm's records of earlier sessions, without
// playing again: exec.c list_match works out which shaders they belong to. =1: exec.c list_start reads it at the first draw.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

#include "../../hle.h"
#include "shaderlist.h"

#define LIST_PATH "shader-list.bin"
#define LIST_MAGIC 0x4C534546u  // "FESL"
#define LIST_VERSION 1
#define MAX_SH 16384
#define MAX_PR 8192
#define MAX_PIPE 16384
typedef struct { uint32_t magic, version, key_size, vendor, flags, nsh, npr, npipe; } ListHead;

int vk_list_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("LARECOMP_SHADER_LIST");
        m = !e ? 0 : !strcmp(e, "record") ? 2 : !strcmp(e, "convert") ? 3 : atoi(e) != 0;
    }
    return m;
}

static bool read_all(ShaderList *l, uint32_t key_size, uint32_t vendor, uint32_t flags, const char **why) {
    memset(l, 0, sizeof *l);
    *why = "there is none";
    FILE *f = fopen(LIST_PATH, "rb");
    if (!f) return false;
    ListHead h;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == LIST_MAGIC;
    *why = "it is damaged";
    if (ok && (h.version != LIST_VERSION || h.key_size != key_size)) { ok = false; *why = "it is from another version"; }
    if (ok && (h.vendor != vendor || h.flags != flags)) { ok = false; *why = "it was made on another make of graphics card or mode"; }
    if (ok && (h.nsh > MAX_SH || h.npr > MAX_PR || h.npipe > MAX_PIPE)) ok = false;
    if (ok) {
        l->nsh = (int)h.nsh;
        l->npr = (int)h.npr;
        l->npipe = (int)h.npipe;
        l->sh = calloc(MAX_SH, sizeof *l->sh);
        l->pr = calloc(MAX_PR, sizeof *l->pr);
        l->pipe_prog = calloc(MAX_PIPE, sizeof *l->pipe_prog);
        l->pipe_key = calloc(MAX_PIPE, key_size);
        ok = l->sh && l->pr && l->pipe_prog && l->pipe_key && fread(l->sh, sizeof *l->sh, h.nsh, f) == h.nsh &&
             fread(l->pr, sizeof *l->pr, h.npr, f) == h.npr && fread(l->pipe_prog, 4, h.npipe, f) == h.npipe &&
             fread(l->pipe_key, key_size, h.npipe, f) == h.npipe;
        for (int i = 0; ok && i < l->nsh; i++) {
            l->sh[i].at.file[sizeof l->sh[i].at.file - 1] = 0;
            if (l->sh[i].max > 0x100000 || l->sh[i].n > 0x100000 || strstr(l->sh[i].at.file, "..") || strchr(l->sh[i].at.file, ':')) ok = false;
        }
        for (int i = 0; ok && i < l->npr; i++) ok = l->pr[i].vs < h.nsh && l->pr[i].fs < h.nsh;
        for (int i = 0; ok && i < l->npipe; i++) ok = l->pipe_prog[i] < h.npr;
    }
    fclose(f);
    if (!ok) {
        free(l->sh); free(l->pr); free(l->pipe_prog); free(l->pipe_key);
        memset(l, 0, sizeof *l);
    }
    return ok;
}

bool vk_list_load(ShaderList *l, uint32_t key_size, uint32_t vendor, uint32_t flags) {
    const char *why;
    if (read_all(l, key_size, vendor, flags, &why)) return true;
    LOG("[list] shader-list.bin not used: %s\n", why);
    return false;
}

// ---- recording
static ShaderList rec;
static uint32_t rec_key, rec_vendor, rec_flags;
static bool rec_on, rec_dirty, rec_full;
static pthread_mutex_t rec_lock = PTHREAD_MUTEX_INITIALIZER;

#define PLACES (1 << 17)  // every shader found in the files, by hash (open addressing)
static struct { uint64_t h; uint32_t n, max; int stage; ShaderPlace at; uint8_t *code; } *places;  // (code: only to convert)
static int nplaces;
static uint32_t place_slot(uint64_t h) {
    uint32_t i = (uint32_t)(h ^ (h >> 31)) & (PLACES - 1);
    while (places[i].h && places[i].h != h) i = (i + 1) & (PLACES - 1);
    return i;
}
static void place_add(uint64_t h, int stage, size_t n, size_t max, const ShaderPlace *at) {
    if (stage != STAGE_VERTEX && stage != STAGE_FRAGMENT) return;
    uint32_t i = place_slot(h);
    if (!places[i].h) {
        if (nplaces >= PLACES / 4 * 3) return;
        nplaces++;
        places[i].h = h;
    } else if (places[i].at.kind <= at->kind) return;  // (the quicker one to read: program, file, packed)
    places[i].at = *at;
    places[i].n = (uint32_t)n;
    places[i].max = (uint32_t)max;
    places[i].stage = stage;
}

static int rec_shader(uint64_t h, int stage, uint32_t n, uint32_t max) {
    for (int i = 0; i < rec.nsh; i++) if (rec.sh[i].h == h && rec.sh[i].stage == (uint32_t)stage && rec.sh[i].max == max) return i;
    if (rec.nsh == MAX_SH) { rec_full = true; return -1; }
    rec.sh[rec.nsh] = (ListShader){.h = h, .stage = (uint32_t)stage, .n = n, .max = max};
    return rec.nsh++;
}

int vk_list_note_prog(const uint64_t h[2], const uint32_t n[2], const uint32_t max[2], const ShaderKey *vkey, const ShaderKey *fkey) {
    if (!rec_on || !h[0] || !h[1]) return -1;
    int at = -1;
    pthread_mutex_lock(&rec_lock);
    ListProg p;
    memset(&p, 0, sizeof p);
    int v = rec_shader(h[0], STAGE_VERTEX, n[0], max[0]), f = rec_shader(h[1], STAGE_FRAGMENT, n[1], max[1]);
    if (v >= 0 && f >= 0) {
        p.vs = (uint32_t)v;
        p.fs = (uint32_t)f;
        memcpy(&p.vkey, vkey, sizeof p.vkey);
        memcpy(&p.fkey, fkey, sizeof p.fkey);
        for (int i = 0; i < rec.npr && at < 0; i++) if (!memcmp(&rec.pr[i], &p, sizeof p)) at = i;
        if (at < 0 && rec.npr < MAX_PR) { memcpy(&rec.pr[rec.npr], &p, sizeof p); at = rec.npr++; rec_dirty = true; }
        else if (at < 0) rec_full = true;
    }
    pthread_mutex_unlock(&rec_lock);
    return at;
}

void vk_list_note_pipe(int prog, const void *key) {
    if (!rec_on || prog < 0) return;
    pthread_mutex_lock(&rec_lock);
    bool have = false;
    for (int i = 0; i < rec.npipe && !have; i++)
        have = rec.pipe_prog[i] == (uint32_t)prog && !memcmp(rec.pipe_key + (size_t)i * rec_key, key, rec_key);
    if (!have && rec.npipe < MAX_PIPE) {
        rec.pipe_prog[rec.npipe] = (uint32_t)prog;
        memcpy(rec.pipe_key + (size_t)rec.npipe * rec_key, key, rec_key);
        rec.npipe++;
        rec_dirty = true;
    } else if (!have) rec_full = true;
    pthread_mutex_unlock(&rec_lock);
}

static bool rec_searched;  // (the files, in this session)

static void rec_save(void) {
    int nowhere[2] = {0};
    pthread_mutex_lock(&rec_lock);
    for (int i = 0; i < rec.nsh; i++) {
        uint32_t s = place_slot(rec.sh[i].h);
        if (places[s].h) { rec.sh[i].at = places[s].at; rec.sh[i].searched = 0; }
        else if (rec.sh[i].at.kind == PLACE_NONE) {
            nowhere[rec.sh[i].stage == STAGE_FRAGMENT]++;
            if (rec_searched) rec.sh[i].searched = 1;
        }
    }
    ListHead h = {LIST_MAGIC, LIST_VERSION, rec_key, rec_vendor, rec_flags, (uint32_t)rec.nsh, (uint32_t)rec.npr, (uint32_t)rec.npipe};
    // (copied, and written without the lock: the drawing thread takes it to note things)
    const struct { const void *p; size_t n; } part[] = {{&h, sizeof h}, {rec.sh, h.nsh * sizeof *rec.sh}, {rec.pr, h.npr * sizeof *rec.pr},
                                                        {rec.pipe_prog, h.npipe * (size_t)4}, {rec.pipe_key, h.npipe * (size_t)rec_key}};
    size_t total = 0, at = 0;
    for (int i = 0; i < 5; i++) total += part[i].n;
    uint8_t *buf = malloc(total);
    for (int i = 0; buf && i < 5; i++) { memcpy(buf + at, part[i].p, part[i].n); at += part[i].n; }
    if (buf) rec_dirty = false;
    pthread_mutex_unlock(&rec_lock);
    FILE *f = buf ? fopen(LIST_PATH ".tmp", "wb") : NULL;
    bool ok = f && fwrite(buf, 1, total, f) == total;
    if (f && fclose(f)) ok = false;
    free(buf);
    if (ok) { remove(LIST_PATH); ok = !rename(LIST_PATH ".tmp", LIST_PATH); }
    LOG("[list] %s: %u programs, %u pipelines, %u shaders (%d vertex, %d fragment %s)%s\n",
        ok ? "saved" : "couldn't save shader-list.bin", h.npr, h.npipe, h.nsh, nowhere[0], nowhere[1],
        rec_searched ? "not in the files" : "with no place yet", rec_full ? "; full" : "");
}

static bool rec_unplaced(void) {  // a shader the files haven't been searched for
    bool any = false;
    pthread_mutex_lock(&rec_lock);
    for (int i = 0; i < rec.nsh && !any; i++)
        any = rec.sh[i].at.kind == PLACE_NONE && !rec.sh[i].searched && !places[place_slot(rec.sh[i].h)].h;
    pthread_mutex_unlock(&rec_lock);
    return any;
}

static void *rec_main(void *arg) {
    (void)arg;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    for (;;) {
        SDL_Delay(5000);
        if (rec_dirty) rec_save();  // (before the search: a session may end during it)
        if (rec_searched || !rec_unplaced()) continue;
        uint64_t t0 = SDL_GetTicksNS();
        LOG("[list] new shaders: searching the game files for their places\n");
        vk_find_shaders_files(place_add);
        rec_searched = true;
        LOG("[list] files searched in %.0f s: %d different shaders\n", (SDL_GetTicksNS() - t0) / 1e9, nplaces);
        rec_save();
    }
    return NULL;
}

static bool rec_begin(uint32_t key_size, uint32_t vendor, uint32_t flags, bool *more) {
    const char *why;
    rec_key = key_size;
    rec_vendor = vendor;
    rec_flags = flags;
    *more = read_all(&rec, key_size, vendor, flags, &why);
    if (!*more) {
        FILE *f = fopen(LIST_PATH, "rb");
        if (f) {  // (another graphics card's or version's: not written over)
            fclose(f);
            remove(LIST_PATH ".old");
            LOG("[list] shader-list.bin can't be added to (%s): %s\n", why,
                rename(LIST_PATH, LIST_PATH ".old") ? "couldn't rename it" : "kept as shader-list.bin.old");
        }
        rec.sh = calloc(MAX_SH, sizeof *rec.sh);
        rec.pr = calloc(MAX_PR, sizeof *rec.pr);
        rec.pipe_prog = calloc(MAX_PIPE, sizeof *rec.pipe_prog);
        rec.pipe_key = calloc(MAX_PIPE, key_size);
    }
    places = calloc(PLACES, sizeof *places);
    if (!places || !rec.sh || !rec.pr || !rec.pipe_prog || !rec.pipe_key) { LOG("[list] out of memory\n"); return false; }
    vk_find_shaders_program(place_add);
    return rec_on = true;
}

void vk_list_record_start(uint32_t key_size, uint32_t vendor, uint32_t flags) {
    bool more;
    if (!rec_begin(key_size, vendor, flags, &more)) return;
    LOG("[list] LARECOMP_SHADER_LIST=record: %s (%d programs, %d pipelines so far)\n",
        more ? "adding to shader-list.bin" : "a new shader-list.bin", rec.npr, rec.npipe);
    pthread_t th;
    if (pthread_create(&th, NULL, rec_main, NULL)) { LOG("[list] couldn't start its thread\n"); rec_on = false; }
    else pthread_detach(th);
}

// ---- converting
static void (*conv_match)(const FoundShader *f, int n);
#define CONST_ROOM 0x2000  // (read past the code: jump tables are in the constants)

static uint8_t *place_read(int i) {
    size_t got = 0;
    uint8_t *c = vk_read_place(&places[i].at, (size_t)places[i].max + CONST_ROOM, &got);
    if (c && got >= places[i].n && vk_shader_code_hash(c, places[i].n, places[i].stage) == places[i].h) return c;
    free(c);
    return NULL;
}

static int place_cmp(const void *a, const void *b) {
    const ShaderPlace *x = &places[*(const int *)a].at, *y = &places[*(const int *)b].at;
    if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
    int c = strcmp(x->file, y->file);
    if (c) return c;
    if (x->entry != y->entry) return x->entry < y->entry ? -1 : 1;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void *conv_main(void *arg) {
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();
    vk_find_shaders_files(place_add);
    int *order = malloc(((size_t)nplaces + 1) * sizeof *order), n = 0, nf = 0;
    FoundShader *f = calloc((size_t)nplaces + 1, sizeof *f);
    if (!order || !f) { LOG("[list] convert: out of memory\n"); return NULL; }
    for (int i = 0; i < PLACES; i++) if (places[i].h) order[n++] = i;
    qsort(order, (size_t)n, sizeof *order, place_cmp);
    for (int k = 0; k < n; k++) {
        int i = order[k];
        uint8_t *c = places[i].code ? places[i].code : place_read(i);
        if (!c) continue;
        f[nf++] = (FoundShader){{.h = places[i].h, .stage = (uint32_t)places[i].stage, .n = places[i].n, .max = places[i].max,
                                 .at = places[i].at}, c};
    }
    vk_read_place(NULL, 0, NULL);
    LOG("[list] convert: files searched in %.0f s: %d different shaders, %d read\n", (SDL_GetTicksNS() - t0) / 1e9, n, nf);
    rec_searched = true;
    conv_match(f, nf);
    rec_save();
    LOG("[list] convert: done, %.0f s in all\n", (SDL_GetTicksNS() - t0) / 1e9);
    for (int i = 0; i < nf; i++) free(f[i].code);
    free(f);
    free(order);
    return NULL;
}

void vk_list_convert_start(uint32_t key_size, uint32_t vendor, uint32_t flags, void (*match)(const FoundShader *f, int n)) {
    bool more;
    if (!rec_begin(key_size, vendor, flags, &more)) return;
    for (int i = 0; i < PLACES; i++)  // (here: a reboot wipes the program)
        if (places[i].h && places[i].at.kind == PLACE_PROGRAM) places[i].code = place_read(i);
    conv_match = match;
    LOG("[list] LARECOMP_SHADER_LIST=convert: %s; searching the game files first\n",
        more ? "adding to shader-list.bin" : "a new shader-list.bin");
    pthread_t th;
    if (pthread_create(&th, NULL, conv_main, NULL)) LOG("[list] couldn't start its thread\n");
    else pthread_detach(th);
}
