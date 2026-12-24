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
//
// That finds shaders by the headers around them. The ones it misses are then searched for by their own code, wherever
// it sits (the second half of this file): the log says where, to learn a layout the first search doesn't know.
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
typedef struct { uint64_t h; uint32_t insts; int stage; double t; bool told, searched;
                 uint8_t *code; uint32_t n, coff; } Used;  // (code: a copy, in memory only)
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

// (shaderlist.c) with a sink set, on its thread, what the scan finds goes there with its place instead
static __thread void (*sink)(uint64_t h, int stage, const ShaderPlace *at);
static __thread ShaderPlace src;  // (what is being scanned; off: where the buffer starts in it)
static void emit(uint64_t h, int stage, size_t pos, int where) {
    if (!sink) { found_add(h, where); return; }
    ShaderPlace at = src;
    at.off += pos;
    sink(h, stage, &at);
}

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
        if (n) emit(code_hash(q, n, stage), stage, p, where);
    }
    for (size_t p = start; p < lim && p + CTRL + 8 <= have; p++) {  // compute: its control section only
        const uint8_t *q = memchr(b + p, 0x34, lim - p);
        if (!q) break;
        p = (size_t)(q - b);
        if (p + CTRL + 8 > have || !ctrl_ok(q) || rd32(q + CTRL) == 0x12345678u) continue;
        size_t max = rd32(q + 0x700) ? rd32(q + 0x700) : CODE_MAX;
        if (max > have - p - CTRL_CS) max = have - p - CTRL_CS;
        size_t n = code_size(q + CTRL_CS, max, STAGE_COMPUTE);
        if (n) emit(code_hash(q + CTRL_CS, n, STAGE_COMPUTE), STAGE_COMPUTE, p + CTRL_CS, where);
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
// got: the size isn't known, want is the room; set to what was unpacked, also when it fails partway
static bool zlib_unpack(const uint8_t *in, size_t n, uint8_t *out, size_t want, size_t *got) {
    size_t none, o = 0;
    size_t *g = got ? got : &none;
    *g = 0;
    static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    if (n < 6 || (in[0] & 15) != 8 || (in[0] * 256 + in[1]) % 31 || (in[1] & 32)) return false;
    Bits b = {.p = in + 2, .e = in + n};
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
            *g = o;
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
            if (s < 256) { if (o >= want) return false; out[o++] = (uint8_t)s; *g = o; continue; }
            if (s == 256) break;
            if ((s -= 257) >= 29) return false;
            size_t l = lbase[s] + take(&b, lext[s]);
            int d = huff_get(&b, &dist);
            if (d < 0 || d >= 30) return false;
            size_t back = dbase[d] + take(&b, dext[d]);
            if (back > o || o + l > want) return false;
            for (size_t k = 0; k < l; k++, o++) out[o] = out[o - back];
            *g = o;
        }
    }
    return got || o == want;
}

// ---- Koei Tecmo's packed format: u32 piece size, piece count, unpacked size, then each piece's packed size; the pieces
// start at the next multiple of 0x80, each its zlib size and data (one that didn't shrink is stored as it is)
static uint8_t *kt_unpack(const uint8_t *in, size_t n, size_t *out_n, size_t *used_n) {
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
            if (z >= 6 && z <= n - p - 4 && zlib_unpack(in + p + 4, z, out + o, want, NULL)) { ok = true; if (p + 4 + z > end) end = p + 4 + z; }
        }
        if (!ok && p < n && zlib_unpack(in + p, c < n - p ? c : n - p, out + o, want, NULL)) ok = true;
        if (!ok && p < n && c == want && c <= n - p) { memcpy(out + o, in + p, want); ok = true; }
        if (!ok) { free(out); return NULL; }
        o += want;
        p = (end + 0x7F) & ~(size_t)0x7F;
    }
    *out_n = total;
    if (used_n) *used_n = p < n ? p : n;
    return out;
}

// ---- the files
static char root[1024];  // (the folder holding romfs/ and dlc/, with its slash)
static int nfiles, npacked, nunpacked, nfailed;
static uint64_t bytes_read, bytes_unpacked;

static void scan_packed(const uint8_t *b, size_t n, int where) {
    size_t un;
    npacked++;
    uint8_t *u = kt_unpack(b, n, &un, NULL);
    if (!u) { nfailed++; return; }
    nunpacked++;
    bytes_unpacked += un;
    src.off = 0;
    scan(u, 0, un, un, where | IN_PACKED);
    free(u);
}

static void scan_file(const char *path, uint64_t size, int where) {
    enum { CHUNK = 32 << 20, KEEP = CODE_MAX + CTRL + 0x40 };  // (a marker near a piece's end: read on with the next)
    FILE *f = fopen(path, "rb");
    if (!f) return;
    nfiles++;
    size_t n = strlen(path), rn = strlen(root);
    snprintf(src.file, sizeof src.file, "%s", !strncmp(path, root, rn) ? path + rn : path);
    src.entry = 0;
    src.kind = PLACE_PACKED_FILE;
    if (n > 3 && !strcmp(path + n - 3, ".gz") && size >= 16 && size <= (256u << 20)) {
        uint8_t *b = malloc(size);
        if (b && fread(b, 1, size, f) == size) scan_packed(b, size, where);
        free(b);
        rewind(f);
    }
    uint8_t *b = malloc(CHUNK + KEEP);
    size_t have = 0, start = 0;
    src.kind = PLACE_FILE;
    src.off = 0;
    for (bool eof = !b; !eof;) {
        size_t got = fread(b + have, 1, CHUNK + KEEP - have, f);
        eof = got < CHUNK + KEEP - have;
        have += got;
        bytes_read += got;
        size_t lim = eof ? have : have - KEEP;
        scan(b, start, lim, have, where);
        if (!eof) { memmove(b, b + lim - CTRL, have - lim + CTRL); have -= lim - CTRL; src.off += lim - CTRL; start = CTRL; }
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
    size_t rn = strlen(root);
    for (uint32_t k = 0; i && d && fread(e, sizeof e, 1, i) == 1; k++) {
        snprintf(src.file, sizeof src.file, "%s", !strncmp(dir, root, rn) ? dir + rn : dir);
        src.kind = PLACE_ARCHIVE;
        src.entry = k;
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

static uint8_t *mod_copy[4][3];  // (the program's sections, copied at the start: a reboot wipes them)
static size_t mod_size[4][3];

// ---- the search by code: a few 16-byte probes from each shader, looked for at every byte of the files, of what's packed
// in them and of the program; where one hits, the whole code is compared there
#define NPROBE 5
#define MAXSEARCH 200
#define REACH 0x4000  // (how far around the code a control section is looked for)
typedef struct {
    Used *u;
    bool control;                       // (one the first search found: shows that this one works)
    uint32_t probe[NPROBE];             // (offsets in the code)
    int np, whole, best;                // (places with the whole code; best: per thousand of the code that matched)
    char at[400];                       // (the first whole one's place, or the best one's)
} Want;
static Want want[MAXSEARCH];
static int nwant;
typedef struct { uint32_t key; uint16_t w, k; } Probe;
static Probe probes[MAXSEARCH * NPROBE];  // (by key)
static int nprobes;
static uint8_t probe_bits[8192];
static char srch_name[1300];
static uint64_t srch_bytes, srch_nested;
static uint8_t *nest_buf[3];
#define NEST_CAP (48u << 20)

static uint32_t probe_hash(uint32_t v) { return (v * 0x9E3779B1u) >> 16; }
static int probe_cmp(const void *a, const void *b) {
    uint32_t x = ((const Probe *)a)->key, y = ((const Probe *)b)->key;
    return x < y ? -1 : x > y;
}

// A place in the shader's code worth looking for, at or after off: 16 bytes that aren't padding or all alike
static bool probe_ok(const uint8_t *c) {
    uint64_t a = rd64(c), b = rd64(c + 8);
    return a && b && a != b && (a >> 48) != 0x50b0 && (b >> 48) != 0x50b0 && (uint32_t)a && (uint32_t)a != 0xFFFFFFFFu;
}

static void want_add(Used *u, bool control) {
    if (nwant == MAXSEARCH || !u->code) return;
    Want *w = &want[nwant];
    memset(w, 0, sizeof *w);
    w->u = u;
    w->control = control;
    uint32_t head = u->stage == STAGE_COMPUTE ? 0 : 0x80;
    for (int k = 0; k < NPROBE; k++) {
        uint32_t o = head + (u->n - head) / NPROBE * (uint32_t)k / 8 * 8;
        while (o + 16 <= u->n && !probe_ok(u->code + o)) o += 8;
        if (o + 16 > u->n || (w->np && o <= w->probe[w->np - 1])) continue;
        w->probe[w->np] = o;
        uint32_t key = rd32(u->code + o), h = probe_hash(key);
        probe_bits[h >> 3] |= (uint8_t)(1u << (h & 7));
        probes[nprobes++] = (Probe){key, (uint16_t)nwant, (uint16_t)w->np};
        w->np++;
    }
    nwant++;
}

static void hit(Want *w, uint32_t po, const uint8_t *b, size_t n, size_t p, const char *how) {
    const Used *u = w->u;
    if (w->whole > 2 || p < po) return;
    size_t start = p - po, same = 0, words = u->n / 8;
    for (size_t i = 0; i < words && start + i * 8 + 8 <= n; i++) same += rd64(b + start + i * 8) == rd64(u->code + i * 8);
    int part = words ? (int)(same * 1000 / words) : 0;
    bool whole = same == words;
    if (whole && po != w->probe[0]) return;  // (counted at its first probe)
    if (whole) w->whole++;
    if (whole ? w->whole > 1 : part <= w->best) return;
    w->best = part;
    char before[80] = "none before it", after[60] = "none after it";
    for (size_t d = 4; d <= REACH && d <= start; d++)
        if (rd32(b + start - d) == 0x98761234u) {
            const uint8_t *c = b + start - d;
            snprintf(before, sizeof before, "0x%zx before it (0x6fc: %x, 0x700: %x)", d, d >= 0x704 ? rd32(c + 0x6FC) : 0, d >= 0x704 ? rd32(c + 0x700) : 0);
            break;
        }
    for (size_t d = u->n; d <= u->n + (size_t)REACH && start + d + 4 <= n; d += 4)
        if (rd32(b + start + d) == 0x98761234u) { snprintf(after, sizeof after, "0x%zx after its start", d); break; }
    snprintf(w->at, sizeof w->at, "%.150s%s at 0x%zx of 0x%zx; control section %s, %s; 0x12345678 at its start: %s", srch_name, how,
             start, n, before, after, rd32(b + start) == 0x12345678u ? "yes" : "no");
}

// b: a file's (part's) bytes, or what was unpacked from them (depth > 0)
static void search(const uint8_t *b, size_t n, const char *how, int depth) {
    srch_bytes += n;
    for (size_t p = 0; p + 16 <= n; p++) {
        uint32_t v = rd32(b + p), h = probe_hash(v);
        if (!(probe_bits[h >> 3] >> (h & 7) & 1)) continue;
        int lo = 0, hi = nprobes;
        while (lo < hi) { int m = (lo + hi) / 2; if (probes[m].key < v) lo = m + 1; else hi = m; }
        for (; lo < nprobes && probes[lo].key == v; lo++) {
            Want *w = &want[probes[lo].w];
            uint32_t po = w->probe[probes[lo].k];
            if (!memcmp(b + p, w->u->code + po, 16)) hit(w, po, b, n, p, how);
        }
    }
    if (depth == 3) return;
    static const char *const names[3][2] = {{", packed", ", zlib"}, {", packed twice", ", zlib in packed"},
                                            {", packed 3 times", ", zlib in packed twice"}};
    // (packed parts anywhere inside: this format's header, or a bare zlib stream)
    size_t kt_end = 0;
    for (size_t p = 0; p + 16 <= n; p += 4) {
        uint32_t piece = rd32(b + p);
        if (piece < 0x1000 || piece > 0x100000 || (piece & (piece - 1))) continue;
        uint64_t cnt = rd32(b + p + 4), total = rd32(b + p + 8);
        if (!cnt || total < 64 || cnt != (total + piece - 1) / piece || !rd32(b + p + 12) || rd32(b + p + 12) > piece + 0x1000) continue;
        size_t un, len;
        uint8_t *u = kt_unpack(b + p, n - p, &un, &len);
        if (!u) continue;
        srch_nested++;
        search(u, un, names[depth][0], depth + 1);
        free(u);
        if (!p) kt_end = len;
        p = (p + len) & ~(size_t)3;
        if (p >= 4) p -= 4;
    }
    if (!nest_buf[depth] && !(nest_buf[depth] = malloc(NEST_CAP))) return;
    for (size_t p = kt_end; p + 16 <= n; p++) {  // (kt_end: past a file that is one packed part)
        const uint8_t *q = memchr(b + p, 0x78, n - 16 - p + 1);
        if (!q) break;
        p = (size_t)(q - b);
        if (q[1] != 0x01 && q[1] != 0x5E && q[1] != 0x9C && q[1] != 0xDA) continue;
        size_t got;
        bool ok = zlib_unpack(q, n - p, nest_buf[depth], NEST_CAP, &got);
        if (got < (ok ? 64 : 2048)) continue;
        srch_nested++;
        search(nest_buf[depth], got, names[depth][1], depth + 1);
    }
}

static void search_file(const char *dir, const char *name) {
    enum { CHUNK = 128 << 20, KEEP = 1 << 20 };
    char path[1300];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t *b = malloc(CHUNK);
    size_t have = 0;
    uint64_t base = 0;
    for (bool eof = !b; !eof;) {
        size_t got = fread(b + have, 1, CHUNK - have, f);
        eof = got < CHUNK - have;
        have += got;
        snprintf(srch_name, sizeof srch_name, base ? "%.120s (from 0x%llx)" : "%.120s", path, (unsigned long long)base);
        search(b, have, "", 0);
        if (!eof) { memmove(b, b + have - KEEP, KEEP); base += have - KEEP; have = KEEP; }
    }
    free(b);
    fclose(f);
}

static void search_walk(const char *dir, int depth) {
    char p0[1200], p1[1200];
    snprintf(p0, sizeof p0, "%s/DATA0.bin", dir);
    snprintf(p1, sizeof p1, "%s/DATA1.bin", dir);
    FILE *i = fopen(p0, "rb"), *d = fopen(p1, "rb");
    bool archive = i && d;
    uint8_t e[32];
    for (int k = 0; archive && fread(e, sizeof e, 1, i) == 1; k++) {
        uint64_t off = rd64(e), size = rd64(e + 24) ? rd64(e + 16) : rd64(e + 8);
        if (size < 16 || size > (1024u << 20)) continue;
        uint8_t *b = malloc(size);
        if (b && !fseeko(d, (off_t)off, SEEK_SET) && fread(b, 1, size, d) == size) {
            snprintf(srch_name, sizeof srch_name, "%.120s entry %d", p1, k);
            search(b, size, "", 0);
        }
        free(b);
    }
    if (i) fclose(i);
    if (d) fclose(d);
    DIR *dd = opendir(dir);
    if (!dd) return;
    struct dirent *de;
    while ((de = readdir(dd))) {
        size_t n = strlen(de->d_name);
        if (de->d_name[0] == '.' || (n > 11 && !strcmp(de->d_name + n - 11, ".ktsl2stbin")) ||
            (n > 5 && !strcmp(de->d_name + n - 5, ".webm")) || (archive && !strcmp(de->d_name, "DATA1.bin")))
            continue;
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        struct stat sb;
        if (stat(path, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { if (depth < 12) search_walk(path, depth + 1); }
        else search_file(dir, de->d_name);
    }
    closedir(dd);
}

// Every shader reported as missing and not searched for yet, once no new one came for 15 s
static void search_missing(void) {
    pthread_mutex_lock(&cov_lock);
    int n = nused, miss = 0, ctl = 0;
    pthread_mutex_unlock(&cov_lock);
    double newest = 0;
    for (int i = 0; i < n; i++)
        if (used[i].told && !used[i].searched) { miss++; if (used[i].t > newest) newest = used[i].t; }
    double now = (SDL_GetTicksNS() - cov_t0) / 1e9;
    if (!miss || now - newest < 15) return;
    nwant = nprobes = 0;
    memset(probe_bits, 0, sizeof probe_bits);
    for (int i = 0; i < n; i++)
        if (used[i].told && !used[i].searched) { used[i].searched = true; want_add(&used[i], false); }
    for (int i = 0; i < n && ctl < 6; i++)
        if (!used[i].told && used[i].stage == STAGE_COMPUTE && found_where(used[i].h)) { want_add(&used[i], true); ctl++; }
    qsort(probes, (size_t)nprobes, sizeof *probes, probe_cmp);
    LOG("[coverage] search: looking for the code of %d shaders that weren't found (and %d that were, as a check)\n", miss, ctl);
    srch_bytes = srch_nested = 0;
    static const char *const sec[3] = {"code", "read-only data", "data"};
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 3; k++)
            if (mod_copy[i][k]) {
                snprintf(srch_name, sizeof srch_name, "the program (module %d, %s)", i, sec[k]);
                search(mod_copy[i][k], mod_size[i][k], "", 0);
            }
    char dir[1100];
    snprintf(dir, sizeof dir, "%sromfs", root);
    search_walk(dir, 0);
    snprintf(dir, sizeof dir, "%sdlc", root);
    search_walk(dir, 0);
    int whole = 0;
    for (int i = 0; i < nwant; i++) {
        const Want *w = &want[i];
        if (w->whole && !w->control) whole++;
        const char *st = w->u->stage == STAGE_COMPUTE ? "compute" : w->u->stage == STAGE_VERTEX ? "vertex" : "fragment";
        LOG("[coverage] search: %s%s %016llx (%u instructions, 0x%x bytes, constants at 0x%x): ", w->control ? "(check) " : "", st,
            (unsigned long long)w->u->h, w->u->insts, w->u->n, w->u->coff);
        if (w->whole) LOG("whole code in %d%s place(s), first: %s\n", w->whole, w->whole > 2 ? "+" : "", w->at);
        else if (w->best) LOG("only parts, best %d.%d%%: %s\n", w->best / 10, w->best % 10, w->at);
        else LOG("nowhere%s\n", w->np ? "" : " (too short to look for)");
    }
    LOG("[coverage] search done in %.0f s: %d of %d found by their code; %.0f MB looked through, %llu packed parts inside\n",
        (SDL_GetTicksNS() - cov_t0) / 1e9 - now, whole, miss, srch_bytes / 1048576.0, (unsigned long long)srch_nested);
}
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
        search_missing();
        SDL_Delay(5000);
    }
    return NULL;
}

static void find_root(void) {
    const char *r = g_romfs_dir ? g_romfs_dir : "extracted/romfs";
    size_t l = strlen(r);
    while (l && (r[l - 1] == '/' || r[l - 1] == '\\')) l--;
    while (l && r[l - 1] != '/' && r[l - 1] != '\\') l--;
    snprintf(root, sizeof root, "%.*s", (int)l, r);
}

// ---- for shaderlist.c
size_t vk_shader_code_size(const uint8_t *code, size_t max, int stage) { return code_size(code, max, stage); }
uint64_t vk_shader_code_hash(const uint8_t *code, size_t n, int stage) { return code_hash(code, n, stage); }

// The program's shaders with their places (the renderer's thread, at the start)
void vk_find_shaders_program(void (*fn)(uint64_t, int, const ShaderPlace *)) {
    sink = fn;
    for (int i = 0; i < g_nmodules; i++) {
        const Module *m = &g_modules[i];
        const uint64_t sec[3][2] = {{m->text_off, m->text_size}, {m->ro_off, m->ro_size}, {m->data_off, m->data_size}};
        for (int k = 0; k < 3; k++) {
            src = (ShaderPlace){.kind = PLACE_PROGRAM, .entry = (uint32_t)i, .off = sec[k][0]};
            scan((const uint8_t *)(uintptr_t)m->base + sec[k][0], 0, sec[k][1], sec[k][1], IN_PROGRAM);
        }
    }
    sink = NULL;
}
// All the files' (a thread: a minute or more)
void vk_find_shaders_files(void (*fn)(uint64_t, int, const ShaderPlace *)) {
    find_root();
    sink = fn;
    char dir[1100];
    snprintf(dir, sizeof dir, "%sromfs", root);
    walk(dir, 0, IN_ROMFS);
    snprintf(dir, sizeof dir, "%sdlc", root);
    walk(dir, 0, IN_DLC);
    sink = NULL;
}

// The bytes at a place, up to want (less at the end of what it's in), NULL if they can't be read. What was unpacked last
// is kept: ask in the order of places. at NULL: free it. One thread.
uint8_t *vk_read_place(const ShaderPlace *at, size_t want, size_t *got) {
    static uint8_t *u;
    static size_t un;
    static ShaderPlace last;
    if (!at) { free(u); u = NULL; return NULL; }
    uint8_t *out = calloc(1, want);
    *got = 0;
    if (!out) return NULL;
    if (at->kind == PLACE_PROGRAM) {
        if (at->entry < (uint32_t)g_nmodules && at->off < g_modules[at->entry].size) {
            const Module *m = &g_modules[at->entry];  // (within its section: between them nothing may be mapped)
            const uint64_t sec[3][2] = {{m->text_off, m->text_size}, {m->ro_off, m->ro_size}, {m->data_off, m->data_size}};
            for (int k = 0; k < 3; k++)
                if (at->off >= sec[k][0] && at->off < sec[k][0] + sec[k][1]) {
                    uint64_t have = sec[k][0] + sec[k][1] - at->off;
                    *got = have < want ? (size_t)have : want;
                    memcpy(out, (const uint8_t *)(uintptr_t)m->base + at->off, *got);
                }
        }
    } else {
        find_root();
        char path[1300];
        if (at->kind == PLACE_FILE) {
            snprintf(path, sizeof path, "%s%s", root, at->file);
            FILE *f = fopen(path, "rb");
            if (f && !fseeko(f, (off_t)at->off, SEEK_SET)) *got = fread(out, 1, want, f);
            if (f) fclose(f);
        } else {
            if (!u || last.kind != at->kind || last.entry != at->entry || strcmp(last.file, at->file)) {
                free(u);
                u = NULL;
                last = *at;
                uint64_t off = 0, size = 0;
                uint8_t e[32];
                bool ok = true;
                if (at->kind == PLACE_ARCHIVE) {
                    snprintf(path, sizeof path, "%s%s/DATA0.bin", root, at->file);
                    FILE *i = fopen(path, "rb");
                    ok = i && !fseeko(i, (off_t)at->entry * 32, SEEK_SET) && fread(e, sizeof e, 1, i) == 1;
                    if (i) fclose(i);
                    if (ok) { off = rd64(e); size = rd64(e + 16); }
                    snprintf(path, sizeof path, "%s%s/DATA1.bin", root, at->file);
                } else {
                    snprintf(path, sizeof path, "%s%s", root, at->file);
                    struct stat sb;
                    ok = !stat(path, &sb);
                    size = ok ? (uint64_t)sb.st_size : 0;
                }
                FILE *f = ok && size >= 16 && size <= (256u << 20) ? fopen(path, "rb") : NULL;
                uint8_t *b = f ? malloc(size) : NULL;
                if (b && !fseeko(f, (off_t)off, SEEK_SET) && fread(b, 1, size, f) == size) u = kt_unpack(b, size, &un, NULL);
                free(b);
                if (f) fclose(f);
            }
            if (u && at->off < un) {
                *got = un - at->off < want ? un - (size_t)at->off : want;
                memcpy(out, u + at->off, *got);
            }
        }
    }
    if (!*got) { free(out); return NULL; }
    return out;
}

// ---- called by the renderer's thread (exec.c), at a shader's first use
void vk_coverage_shader(uint64_t code, uint64_t const_offset, int stage) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SHADER_COVERAGE");
        on = e && atoi(e) && (found = calloc(FOUND_CAP, sizeof *found));
        if (on) {
            cov_t0 = SDL_GetTicksNS();
            find_root();
            for (int i = 0; i < g_nmodules; i++) {  // (here, not on the thread: a reboot wipes them)
                const Module *m = &g_modules[i];
                const uint8_t *b = (const uint8_t *)(uintptr_t)m->base;
                const uint64_t sec[3][2] = {{m->text_off, m->text_size}, {m->ro_off, m->ro_size}, {m->data_off, m->data_size}};
                for (int k = 0; k < 3; k++) {
                    scan(b + sec[k][0], 0, sec[k][1], sec[k][1], IN_PROGRAM);
                    if (sec[k][1] && (mod_copy[i][k] = malloc(sec[k][1]))) memcpy(mod_copy[i][k], b + sec[k][0], mod_size[i][k] = sec[k][1]);
                }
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
                                 .t = (SDL_GetTicksNS() - cov_t0) / 1e9, .code = malloc(n), .n = (uint32_t)n,
                                 .coff = (uint32_t)const_offset};
            if (used[nused].code) memcpy(used[nused].code, c, n);
            nused++;
        }
    }
    pthread_mutex_unlock(&cov_lock);
}
