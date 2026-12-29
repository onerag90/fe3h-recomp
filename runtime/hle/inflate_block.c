// Whole zlib blocks only. Decline without changing guest memory so the
// original inflate call handles unsupported inputs and all errors.
#include "rt.h"

#include "../../third_party/libdeflate/libdeflate.h"
#include <stdlib.h>
#include <string.h>

static bool disabled;

static bool guest_range(uint64_t p, size_t n) {
    return p >= GUEST_LO && p < GUEST_HI && n <= GUEST_HI - p;
}

static bool overlaps(uint64_t p, size_t n, uint64_t q, size_t m) {
    return p < q + m && q < p + n;
}

static bool decode_block(const void *src, size_t size, void *dst, size_t capacity, size_t *written) {
    struct libdeflate_decompressor *decoder = libdeflate_alloc_decompressor();
    if (!decoder) return false;
    void *scratch = malloc(capacity);
    size_t consumed = 0, produced = 0;
    bool ok = scratch && libdeflate_zlib_decompress_ex(decoder, src, size, scratch, capacity,
                                                       &consumed, &produced) == LIBDEFLATE_SUCCESS &&
              consumed == size && produced > 0;
    if (ok) {
        memcpy(dst, scratch, produced);
        *written = produced;
    }
    free(scratch);
    libdeflate_free_decompressor(decoder);
    return ok;
}

// Called once at startup, before guest threads begin loading resources.
void inflate_block_init(const char *setting) {
    disabled = setting && !strcmp(setting, "0");
    if (disabled) LOG("[loader] LARECOMP_LIBDEFLATE=0: using the game's resource decoder\n");
}

int rt_inflate_block(uint64_t stream) {
    if (disabled) return 0;
    // Guest LP64 z_stream layout. This caller is done with the stream on
    // success except for reading total_out and freeing it via inflateEnd.
    enum { STREAM_SIZE = 112, MAX_BLOCK = 1024 * 1024 };
    if (!guest_range(stream, STREAM_SIZE) || !LD64(stream + 56) || LD64(stream + 16) || LD64(stream + 40))
        return 0;
    uint64_t src = LD64(stream), dst = LD64(stream + 24);
    size_t n = LD32(stream + 8), cap = LD32(stream + 32);
    if (!n || !cap || n > MAX_BLOCK || cap > MAX_BLOCK ||
        !guest_range(src, n) || !guest_range(dst, cap) || overlaps(src, n, dst, cap) ||
        overlaps(stream, STREAM_SIZE, src, n) || overlaps(stream, STREAM_SIZE, dst, cap))
        return 0;
    size_t written;
    if (!decode_block((const void *)src, n, (void *)dst, cap, &written)) return 0;
    ST64(stream + 40, written);
    return 1;
}
