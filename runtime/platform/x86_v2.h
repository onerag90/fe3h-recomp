#ifndef RT_X86_V2_H
#define RT_X86_V2_H

#include <cpuid.h>
#include <stdbool.h>

// The OS already provides the baseline x86-64 features. Check the additions at level v2.
static bool x86_v2_supported(void) {
    unsigned eax, ebx, ecx, edx;
    const unsigned v2 = bit_SSE3 | bit_SSSE3 | bit_CMPXCHG16B | bit_SSE41 | bit_SSE42 | bit_POPCNT;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || (ecx & v2) != v2) return false;
    return __get_cpuid(0x80000001, &eax, &ebx, &ecx, &edx) && (ecx & bit_LAHF_LM);
}

#ifdef _WIN32
// Requires the v2 floor and OS support for saving XMM and YMM state.
static bool x86_v3_supported(void) {
    unsigned eax, ebx, ecx, edx;
    const unsigned v3_1 = bit_AVX | bit_F16C | bit_FMA | bit_MOVBE | bit_XSAVE | bit_OSXSAVE;
    const unsigned v3_7 = bit_AVX2 | bit_BMI | bit_BMI2;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || (ecx & v3_1) != v3_1 ||
        !__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) || (ebx & v3_7) != v3_7 ||
        !__get_cpuid(0x80000001, &eax, &ebx, &ecx, &edx) || !(ecx & bit_LZCNT))
        return false;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));  // legal only after checking OSXSAVE
    return (eax & 6u) == 6u;
}
#endif

#endif
