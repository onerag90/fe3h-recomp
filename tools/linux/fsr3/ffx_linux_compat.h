// Minimal POSIX / Clang compatibility layer for compiling AMD FidelityFX SDK v2.4.0
// MIT-licensed Vulkan FSR 3.1.6 sources unmodified on Linux.
#pragma once

#include <alloca.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <locale>
#include <math.h>

#ifndef __declspec
#define __declspec(x)
#endif

#ifndef FFX_UNUSED
#define FFX_UNUSED(x) ((void)(x))
#endif

#ifndef UNREFERENCED_PARAMETER
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#endif

#ifndef _countof
#define _countof(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

#ifndef _TRUNCATE
#define _TRUNCATE ((size_t)-1)
#endif

#ifndef swprintf_s
#define swprintf_s swprintf
#endif

static inline int strcpy_s(char *dst, size_t dstsz, const char *src) {
    if (!dst || !dstsz) return 22;
    if (!src) { dst[0] = '\0'; return 0; }
    size_t i = 0;
    for (; i + 1 < dstsz && src[i]; ++i) dst[i] = src[i];
    dst[i] = '\0';
    return 0;
}

template <size_t N>
static inline int strcpy_s(char (&dst)[N], const char *src) {
    return strcpy_s(dst, N, src);
}

static inline int strncpy_s(char *dst, size_t dstsz, const char *src, size_t count) {
    if (!dst || !dstsz) return 22;
    if (!src) { dst[0] = '\0'; return 0; }
    size_t maxc = (count == _TRUNCATE || count >= dstsz) ? (dstsz - 1) : count;
    size_t i = 0;
    for (; i < maxc && src[i]; ++i) dst[i] = src[i];
    dst[i] = '\0';
    return 0;
}

template <size_t N>
static inline int wcscpy_s(wchar_t (&dst)[N], const wchar_t *src) {
    if (!src) { dst[0] = L'\0'; return 0; }
    size_t i = 0;
    for (; i + 1 < N && src[i]; ++i) dst[i] = src[i];
    dst[i] = L'\0';
    return 0;
}

static inline int wcscpy_s(wchar_t *dst, size_t dstsz, const wchar_t *src) {
    if (!dst || !dstsz) return 22;
    if (!src) { dst[0] = L'\0'; return 0; }
    size_t i = 0;
    for (; i + 1 < dstsz && src[i]; ++i) dst[i] = src[i];
    dst[i] = L'\0';
    return 0;
}

template <size_t N>
static inline int wcsncpy_s(wchar_t (&dst)[N], const wchar_t *src, size_t count) {
    if (!src) { dst[0] = L'\0'; return 0; }
    size_t maxc = (count == _TRUNCATE || count >= N) ? (N - 1) : count;
    size_t i = 0;
    for (; i < maxc && src[i]; ++i) dst[i] = src[i];
    dst[i] = L'\0';
    return 0;
}
