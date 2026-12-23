// (test, LARECOMP_SHADER_COVERAGE=1) Can every shader the game uses be found in the player's own game files?
//
// A list of shaders with the exact state each is used with could be prepared before play (the idea of HWDER's pipeline
// catalog, github.com/blocker-3/HWDER), but only for shaders whose code can be read from the files. This measures
// that and changes nothing: a thread reads the game's files once and keeps a hash of every shader found, the renderer
// reports each shader the game binds, and the log says which were found, where, and which weren't. Only hashes, sizes
// and counts are logged, never code.
//
// Where it looks: every file as it is; the packed entries of each DATA0.bin / DATA1.bin archive and packed files (.gz:
// Koei Tecmo's own format, a table of zlib pieces), unpacked; the program's modules in memory.
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <SDL3/SDL_timer.h>

#include "../../hle.h"
#include "../maxwell/shader.h"
#include "coverage.h"

#define CODE_MAX 0x10000  // (as play reads a shader when its control section gives no end)
#define CTRL 0x850        // (the control section before a graphics shader's code header; compute: 8 bytes less)
#define CTRL_CS 0x848

enum { IN_ROMFS = 1, IN_DLC = 2, IN_PACKED = 4, IN_PROGRAM = 8 };

// ---- hashes: found in the files (open addressing), used by the game (a list)
#define FOUND_CAP (1 << 17)
static struct { uint64_t h; uint8_t where; } *found;
static int nfound, found_full;
typedef struct { uint64_t h; uint32_t insts; int stage; double t; bool told; } Used;
#define USED_CAP 8192
static Used used[USED_CAP];
static int nused, used_full;
static pthread_mutex_t cov_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t cov_t0;

// The code's size in bytes from its start, as the translator finds its end (translate.c input_size, but jump tables
// don't matter here); 0: not code
static size_t code_size(const uint8_t *blob, size_t max, int stage) {
    size_t head = stage == STAGE_COMPUTE ? 0 : 0x80, end = 0;
    if (max < head + 8) return 0;
    size_t n = (max - head) / 8;
    for (size_t i = 0; i < n; i++) {
        uint64_t w;
        memcpy(&w, blob + head + i * 8, 8);
        if (i % 4 == 0) continue;
        if ((w & 0xfff0000000000000ull) == 0xe240000000000000ull && ((w >> 20) & 0xffffff) == 0xfffff8 && end) break;
        if (w == 0 && i > 4) break;
        end = i + 1;
    }
    size_t words = (end + 3) & ~(size_t)3;
    if (words > n) words = n;
    return end ? head + words * 8 : 0;
}

static uint64_t code_hash(const uint8_t *code, size_t n, int stage) {
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)stage;
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    return h ? h : 1;
}

static void found_add(uint64_t h, int where) {
    uint32_t i = (uint32_t)(h ^ (h >> 31)) & (FOUND_CAP - 1);
    while (found[i].h && found[i].h != h) i = (i + 1) & (FOUND_CAP - 1);
    if (!found[i].h) {
        if (nfound >= FOUND_CAP / 4 * 3) { found_full++; return; }
        found[i].h = h;
        nfound++;
    }
    found[i].where |= (uint8_t)where;
}
static int found_where(uint64_t h) {
    uint32_t i = (uint32_t)(h ^ (h >> 31)) & (FOUND_CAP - 1);
    while (found[i].h && found[i].h != h) i = (i + 1) & (FOUND_CAP - 1);
    return found[i].h ? found[i].where : 0;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

// ---- shaders in a buffer: those whose marker starts in [start, lim), read up to have
static bool ctrl_ok(const uint8_t *c) {
    return rd32(c) == 0x98761234u && rd32(c + 0x700) % 4 == 0 && rd32(c + 0x700) <= CODE_MAX && rd32(c + 0x6FC) < (1u << 20);
}
static void scan(const uint8_t *b, size_t start, size_t lim, size_t have, int where) {
    for (size_t p = start; p < lim && p + 0x34 <= have; p++) {  // graphics: the NVN code header, then the program header
        const uint8_t *q = memchr(b + p, 0x78, lim - p);
        if (!q) break;
        p = (size_t)(q - b);
        if (p + 0x34 > have || rd32(q) != 0x12345678u) continue;
        uint32_t sph = rd32(q + 0x30), type = (sph >> 10) & 0xF;
        if (((sph & 0x1F) != 1 && (sph & 0x1F) != 2) || ((sph >> 5) & 0x1F) != 3 || (type != 1 && type != 5)) continue;
        size_t max = p >= CTRL && ctrl_ok(q - CTRL) && rd32(q - CTRL + 0x700) ? rd32(q - CTRL + 0x700) : CODE_MAX;
        if (max > have - p) max = have - p;
        int stage = type == 1 ? STAGE_VERTEX : STAGE_FRAGMENT;
        size_t n = code_size(q, max, stage);
        if (n) found_add(code_hash(q, n, stage), where);
    }
    for (size_t p = start; p < lim && p + CTRL + 8 <= have; p++) {  // compute: its control section only
        const uint8_t *q = memchr(b + p, 0x34, lim - p);
        if (!q) break;
        p = (size_t)(q - b);
        if (p + CTRL + 8 > have || !ctrl_ok(q) || rd32(q + CTRL) == 0x12345678u) continue;
        size_t max = rd32(q + 0x700) ? rd32(q + 0x700) : CODE_MAX;
        if (max > have - p - CTRL_CS) max = have - p - CTRL_CS;
        size_t n = code_size(q + CTRL_CS, max, STAGE_COMPUTE);
        if (n) found_add(code_hash(q + CTRL_CS, n, STAGE_COMPUTE), where);
    }
}

// ---- zlib (RFC 1950 / 1951), only what's needed here: false on anything unexpected
typedef struct { uint16_t fast[512], count[16], sym[288]; } Huff;  // (fast: symbol << 4 | length, 0: longer than 9 bits)
typedef struct { const uint8_t *p, *e; uint64_t bits; int n; } Bits;
static bool huff_build(Huff *h, const uint8_t *len, int n) {
    uint16_t offs[16], next[16];
    memset(h, 0, sizeof *h);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    int left = 1;
    for (int i = 1; i < 16; i++) { left = left * 2 - h->count[i]; if (left < 0) return false; }
    offs[1] = 0;
    uint32_t code = 0;
    for (int i = 1; i < 16; i++) {
        if (i > 1) offs[i] = offs[i - 1] + h->count[i - 1];
        code = (code + h->count[i - 1]) << 1;
        next[i] = (uint16_t)code;
    }
    for (int i = 0; i < n; i++) {
        int l = len[i];
        if (!l) continue;
        h->sym[offs[l]++] = (uint16_t)i;
        uint32_t c = next[l]++, r = 0;
        if (l > 9) continue;
        for (int k = 0; k < l; k++) r |= ((c >> k) & 1) << (l - 1 - k);  // (codes come first bit first)
        for (; r < 512; r += 1u << l) h->fast[r] = (uint16_t)(i << 4 | l);
    }
    return true;
}
static void refill(Bits *b) {
    for (; b->n <= 56; b->n += 8)  // (past the end: zero bits; a damaged piece then fails on its size or a bad code)
        if (b->p < b->e) b->bits |= (uint64_t)*b->p++ << b->n;
}
static uint32_t take(Bits *b, int n) {
    if (b->n < n) refill(b);
    uint32_t v = (uint32_t)(b->bits & ((1ull << n) - 1));
    b->bits >>= n;
    b->n -= n;
    return v;
}
static int huff_get(Bits *b, const Huff *h) {
    if (b->n < 16) refill(b);
    uint16_t f = h->fast[b->bits & 511];
    if (f) { b->bits >>= f & 15; b->n -= f & 15; return f >> 4; }
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
        code |= (int)take(b, 1);
        int c = h->count[l];
        if (code - c < first) return h->sym[index + (code - first)];
        index += c;
        first = (first + c) << 1;
        code <<= 1;
    }
    return -1;
}
static bool zlib_unpack(const uint8_t *in, size_t n, uint8_t *out, size_t want) {
    static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    if (n < 6 || (in[0] & 15) != 8 || (in[0] * 256 + in[1]) % 31 || (in[1] & 32)) return false;
    Bits b = {.p = in + 2, .e = in + n};
    size_t o = 0;
    Huff lit, dist;
    for (bool last = false; !last;) {
        last = take(&b, 1);
        uint32_t type = take(&b, 2);
        if (type == 0) {
            take(&b, b.n & 7);
            uint32_t len = take(&b, 16), inv = take(&b, 16);
            if ((len ^ inv) != 0xFFFF || o + len > want) return false;
            for (; len && b.n >= 8; len--, b.n -= 8, b.bits >>= 8) out[o++] = (uint8_t)b.bits;
            if ((size_t)(b.e - b.p) < len) return false;
            memcpy(out + o, b.p, len);
            b.p += len;
            o += len;
            continue;
        }
        if (type == 3) return false;
        uint8_t len[320] = {0};
        if (type == 1) {
            for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            if (!huff_build(&lit, len, 288)) return false;
            memset(len, 5, 30);
            if (!huff_build(&dist, len, 30)) return false;
        } else {
            static const uint8_t ord[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            int nl = (int)take(&b, 5) + 257, nd = (int)take(&b, 5) + 1, nc = (int)take(&b, 4) + 4;
            if (nl > 286 || nd > 30) return false;
            for (int i = 0; i < nc; i++) len[ord[i]] = (uint8_t)take(&b, 3);
            if (!huff_build(&lit, len, 19)) return false;
            memset(len, 0, sizeof len);
            for (int i = 0; i < nl + nd;) {
                int s = huff_get(&b, &lit), rep, v = 0;
                if (s < 0 || s > 18) return false;
                if (s < 16) { len[i++] = (uint8_t)s; continue; }
                if (s == 16) { if (!i) return false; v = len[i - 1]; rep = 3 + (int)take(&b, 2); }
                else if (s == 17) rep = 3 + (int)take(&b, 3);
                else rep = 11 + (int)take(&b, 7);
                if (i + rep > nl + nd) return false;
                while (rep--) len[i++] = (uint8_t)v;
            }
            if (!huff_build(&lit, len, nl) || !huff_build(&dist, len + nl, nd)) return false;
        }
        for (;;) {
            int s = huff_get(&b, &lit);
            if (s < 0) return false;
            if (s < 256) { if (o >= want) return false; out[o++] = (uint8_t)s; continue; }
            if (s == 256) break;
            if ((s -= 257) >= 29) return false;
            size_t l = lbase[s] + take(&b, lext[s]);
            int d = huff_get(&b, &dist);
            if (d < 0 || d >= 30) return false;
            size_t back = dbase[d] + take(&b, dext[d]);
            if (back > o || o + l > want) return false;
            for (size_t k = 0; k < l; k++, o++) out[o] = out[o - back];
        }
    }
    return o == want;
}

// ---- Koei Tecmo's packed format: u32 piece size, piece count, unpacked size, then each piece's packed size; the pieces
// start at the next multiple of 0x80, each its zlib size and data (one that didn't shrink is stored as it is)
static uint8_t *kt_unpack(const uint8_t *in, size_t n, size_t *out_n) {
    if (n < 16) return NULL;
    size_t piece = rd32(in), cnt = rd32(in + 4), total = rd32(in + 8);
    if (piece < 0x1000 || piece > (1u << 24) || !cnt || !total || total > (512u << 20) || cnt != (total + piece - 1) / piece ||
        12 + cnt * 4 > n)
        return NULL;
    uint8_t *out = malloc(total);
    if (!out) return NULL;
    size_t p = (12 + cnt * 4 + 0x7F) & ~(size_t)0x7F, o = 0;
    for (size_t i = 0; i < cnt; i++) {
        size_t c = rd32(in + 12 + i * 4), want = total - o < piece ? total - o : piece, end = p + c;
        bool ok = false;
        if (p + 4 <= n) {
            size_t z = rd32(in + p);
            if (z >= 6 && z <= n - p - 4 && zlib_unpack(in + p + 4, z, out + o, want)) { ok = true; if (p + 4 + z > end) end = p + 4 + z; }
        }
        if (!ok && p < n && zlib_unpack(in + p, c < n - p ? c : n - p, out + o, want)) ok = true;
        if (!ok && p < n && c == want && c <= n - p) { memcpy(out + o, in + p, want); ok = true; }
        if (!ok) { free(out); return NULL; }
        o += want;
        p = (end + 0x7F) & ~(size_t)0x7F;
    }
    *out_n = total;
    return out;
}

// ---- the files
static int nfiles, npacked, nunpacked, nfailed;
static uint64_t bytes_read, bytes_unpacked;

static void scan_packed(const uint8_t *b, size_t n, int where) {
    size_t un;
    npacked++;
    uint8_t *u = kt_unpack(b, n, &un);
    if (!u) { nfailed++; return; }
    nunpacked++;
    bytes_unpacked += un;
    scan(u, 0, un, un, where | IN_PACKED);
    free(u);
}

static void scan_file(const char *path, uint64_t size, int where) {
    enum { CHUNK = 32 << 20, KEEP = CODE_MAX + CTRL + 0x40 };  // (a marker near a piece's end: read on with the next)
    FILE *f = fopen(path, "rb");
    if (!f) return;
    nfiles++;
    size_t n = strlen(path);
    if (n > 3 && !strcmp(path + n - 3, ".gz") && size >= 16 && size <= (256u << 20)) {
        uint8_t *b = malloc(size);
        if (b && fread(b, 1, size, f) == size) scan_packed(b, size, where);
        free(b);
        rewind(f);
    }
    uint8_t *b = malloc(CHUNK + KEEP);
    size_t have = 0, start = 0;
    for (bool eof = !b; !eof;) {
        size_t got = fread(b + have, 1, CHUNK + KEEP - have, f);
        eof = got < CHUNK + KEEP - have;
        have += got;
        bytes_read += got;
        size_t lim = eof ? have : have - KEEP;
        scan(b, start, lim, have, where);
        if (!eof) { memmove(b, b + lim - CTRL, have - lim + CTRL); have -= lim - CTRL; start = CTRL; }
    }
    free(b);
    fclose(f);
}

// An archive: DATA0.bin lists DATA1.bin's entries (offset, unpacked size, packed size, packed or not: 8 bytes each)
static void scan_archive(const char *dir, int where) {
    char p0[1200], p1[1200];
    snprintf(p0, sizeof p0, "%s/DATA0.bin", dir);
    snprintf(p1, sizeof p1, "%s/DATA1.bin", dir);
    FILE *i = fopen(p0, "rb"), *d = fopen(p1, "rb");
    uint8_t e[32];
    while (i && d && fread(e, sizeof e, 1, i) == 1) {
        uint64_t off = rd64(e), packed = rd64(e + 16);
        if (!rd64(e + 24) || packed < 16 || packed > (256u << 20)) continue;
        uint8_t *b = malloc(packed);
        if (b && !fseeko(d, (off_t)off, SEEK_SET) && fread(b, 1, packed, d) == packed) scan_packed(b, packed, where);
        else { npacked++; nfailed++; }
        free(b);
    }
    if (i) fclose(i);
    if (d) fclose(d);
}

static void walk(const char *dir, int depth, int where) {
    DIR *d = opendir(dir);
    if (!d) return;
    scan_archive(dir, where);
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (e->d_name[0] == '.' || (n > 11 && !strcmp(e->d_name + n - 11, ".ktsl2stbin")) ||
            (n > 5 && !strcmp(e->d_name + n - 5, ".webm")))  // (sound banks, movies)
            continue;
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat sb;
        if (stat(path, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { if (depth < 12) walk(path, depth + 1, where); }
        else scan_file(path, (uint64_t)sb.st_size, where);
    }
    closedir(d);
}

// ---- the report
static void report(void) {
    static const char *const name[3] = {"vertex", "fragment", "compute"};
    static int last;
    pthread_mutex_lock(&cov_lock);
    int n = nused;
    pthread_mutex_unlock(&cov_lock);  // (entries below n don't change any more, but for told: this thread's)
    if (n == last) return;
    int all[3] = {0}, hit[3] = {0}, plain = 0, packed = 0, prog = 0, dlc = 0;
    for (int i = 0; i < n; i++) {
        int s = used[i].stage == STAGE_COMPUTE ? 2 : used[i].stage, w = found_where(used[i].h);
        all[s]++;
        if (w) {
            hit[s]++;
            if (w & IN_PROGRAM) prog++;
            else if (w & IN_PACKED) packed++;
            else plain++;
            if ((w & (IN_DLC | IN_ROMFS)) == IN_DLC) dlc++;
        } else if (!used[i].told) {
            used[i].told = true;
            LOG("[coverage] not found in the files: %s %016llx, %u instructions, first used at t=%.0f\n", name[s],
                (unsigned long long)used[i].h, used[i].insts, used[i].t);
        }
    }
    last = n;
    int h = hit[0] + hit[1] + hit[2];
    LOG("[coverage] %d of %d shaders used so far were found in the files (%d%%): vertex %d / %d, fragment %d / %d, compute %d / %d; "
        "%d in plain files, %d only in packed ones, %d in the program (%d only in DLC)%s\n", h, n, n ? h * 100 / n : 0,
        hit[0], all[0], hit[1], all[1], hit[2], all[2], plain, packed, prog, dlc, used_full ? " (list full)" : "");
}

static char root[1024];
static void *cov_main(void *arg) {
    (void)arg;
    char dir[1100];
    snprintf(dir, sizeof dir, "%sromfs", root);
    walk(dir, 0, IN_ROMFS);
    snprintf(dir, sizeof dir, "%sdlc", root);
    walk(dir, 0, IN_DLC);
    LOG("[coverage] files read in %.0f s: %d files, %.0f MB; %d packed parts, %d unpacked (%.0f MB), %d not; %d different "
        "shaders found%s\n", (SDL_GetTicksNS() - cov_t0) / 1e9, nfiles, bytes_read / 1048576.0, npacked, nunpacked,
        bytes_unpacked / 1048576.0, nfailed, nfound, found_full ? " (table full)" : "");
    for (;;) {
        report();
        SDL_Delay(5000);
    }
    return NULL;
}

// ---- called by the renderer's thread (exec.c), at a shader's first use
void vk_coverage_shader(uint64_t code, uint64_t const_offset, int stage) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SHADER_COVERAGE");
        on = e && atoi(e) && (found = calloc(FOUND_CAP, sizeof *found));
        if (on) {
            cov_t0 = SDL_GetTicksNS();
            const char *r = g_romfs_dir ? g_romfs_dir : "extracted/romfs";
            size_t l = strlen(r);
            while (l && (r[l - 1] == '/' || r[l - 1] == '\\')) l--;
            while (l && r[l - 1] != '/' && r[l - 1] != '\\') l--;  // (the folder holding romfs/ and dlc/)
            snprintf(root, sizeof root, "%.*s", (int)l, r);
            for (int i = 0; i < g_nmodules; i++) {  // (here, not on the thread: a reboot wipes them)
                const Module *m = &g_modules[i];
                const uint8_t *b = (const uint8_t *)(uintptr_t)m->base;
                scan(b + m->text_off, 0, m->text_size, m->text_size, IN_PROGRAM);
                scan(b + m->ro_off, 0, m->ro_size, m->ro_size, IN_PROGRAM);
                scan(b + m->data_off, 0, m->data_size, m->data_size, IN_PROGRAM);
            }
            LOG("[coverage] LARECOMP_SHADER_COVERAGE=1: %d shaders in the program (%.2f s); reading %sromfs and %sdlc\n",
                nfound, (SDL_GetTicksNS() - cov_t0) / 1e9, root, root);
            pthread_t th;
            if (pthread_create(&th, NULL, cov_main, NULL)) { LOG("[coverage] couldn't start its thread\n"); on = 0; }
            else pthread_detach(th);
        }
    }
    if (!on || !code) return;
    const uint8_t *c = (const uint8_t *)(uintptr_t)code;
    size_t n = code_size(c, const_offset ? const_offset : CODE_MAX, stage);
    if (!n) return;
    uint64_t h = code_hash(c, n, stage);
    pthread_mutex_lock(&cov_lock);
    int i = 0;
    while (i < nused && used[i].h != h) i++;
    if (i == nused) {
        if (nused == USED_CAP) used_full = 1;
        else {
            size_t w = (n - (stage == STAGE_COMPUTE ? 0 : 0x80)) / 8;
            used[nused] = (Used){.h = h, .insts = (uint32_t)(w / 4 * 3), .stage = stage,
                                 .t = (SDL_GetTicksNS() - cov_t0) / 1e9};
            nused++;
        }
    }
    pthread_mutex_unlock(&cov_lock);
}
