// make test-inflate-block supplies a zlib stream made independently with Python.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"

// Give the range checks a small, contiguous synthetic guest address space.
static unsigned char arena[200000];
#undef GUEST_LO
#undef GUEST_HI
#define GUEST_LO ((uintptr_t)arena)
#define GUEST_HI (GUEST_LO + sizeof arena)
#include "hle/inflate_block.c"

int main(int argc, char **argv) {
    uint64_t z = GUEST_LO, src = z + 128, dst = z + 100000;
    static unsigned char raw[65536], before[sizeof arena];
    for (size_t i = 0; i < sizeof raw; ++i) raw[i] = i % 113;
    assert(argc == 2);
    FILE *in = fopen(argv[1], "rb");
    assert(in);
    size_t n = fread((void *)src, 1, dst - src, in);
    assert(n > 1 && feof(in) && !ferror(in));
    fclose(in);
    ST64(z, src);
    ST32(z + 8, n);
    ST64(z + 24, dst);
    ST32(z + 32, sizeof raw);
    ST64(z + 56, 1);
    inflate_block_init("0");
    memcpy(before, arena, sizeof arena);
    assert(!rt_inflate_block(z) && !memcmp(before, arena, sizeof arena));
    inflate_block_init("1");
    assert(rt_inflate_block(z) == 1);
    ST64(z + 40, 0);
    inflate_block_init(NULL);
    assert(rt_inflate_block(z) == 1);
    assert(LD64(z + 40) == sizeof raw && !memcmp((void *)dst, raw, sizeof raw));
    ST64(z + 40, 0);
    memset((void *)dst, 0x55, sizeof raw);

#define DECLINE(change) do {                                   \
        unsigned char saved[112];                              \
        memcpy(saved, arena, sizeof saved);                    \
        change;                                                \
        memcpy(before, arena, sizeof arena);                    \
        assert(!rt_inflate_block(z));                          \
        assert(!memcmp(before, arena, sizeof arena));           \
        memcpy(arena, saved, sizeof saved);                    \
    } while (0)
    DECLINE(ST32(z + 8, 0));
    DECLINE(ST32(z + 8, n - 1));
    DECLINE(ST32(z + 8, n + 1));
    DECLINE(ST32(z + 32, sizeof raw - 1));
    DECLINE(ST32(z + 32, 0));
    DECLINE(ST32(z + 32, 1024 * 1024 + 1));
    DECLINE(ST64(z + 24, src));
    DECLINE(ST64(z + 24, z));
    DECLINE(ST64(z, GUEST_HI - 1));
    DECLINE(ST64(z + 16, 1));
    DECLINE(ST64(z + 40, 1));
    DECLINE(ST64(z + 56, 0));
    DECLINE(((unsigned char *)src)[n - 1] ^= 1);
    assert(!rt_inflate_block(GUEST_HI - 1));
    puts("inflate block and fallback checks passed");
}
