// Uncompressed SPIR-V blobs are embedded directly; miniz decompression is unused.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef unsigned char mz_uint8;
typedef unsigned long mz_ulong;
#define MZ_OK 0

static inline int mz_uncompress(unsigned char *dst, mz_ulong *dst_len, const unsigned char *src, mz_ulong src_len) {
    (void)dst;
    (void)dst_len;
    (void)src;
    (void)src_len;
    return -1;
}
