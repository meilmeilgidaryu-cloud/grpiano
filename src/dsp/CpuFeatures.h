// Runtime guard for code compiled with AVX2 and FMA3.
#pragma once

#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
    #include <intrin.h>
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
    #include <cpuid.h>
    #include <x86intrin.h>
#endif

namespace fmvst {

struct CpuRuntimeFeatures {
    bool avx = false;
    bool fma3 = false;
    bool osxsave = false;
    bool avxStateEnabled = false;
    bool avx2 = false;
    char brand[49] {};

    bool supportsAvx2Fma3() const noexcept {
        return avx && fma3 && osxsave && avxStateEnabled && avx2;
    }
};

inline CpuRuntimeFeatures detectCpuRuntimeFeatures() noexcept {
    CpuRuntimeFeatures result {};

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    int registers[4] {};
    __cpuid(registers, 0);
    const int maxBasicLeaf = registers[0];
    if (maxBasicLeaf >= 1) {
        __cpuid(registers, 1);
        const std::uint32_t ecx = static_cast<std::uint32_t>(registers[2]);
        result.fma3 = (ecx & (1u << 12)) != 0;
        result.osxsave = (ecx & (1u << 27)) != 0;
        result.avx = (ecx & (1u << 28)) != 0;

        // XGETBV is only legal after CPUID reports OSXSAVE and AVX.
        if (result.osxsave && result.avx) {
            const unsigned __int64 xcr0 = _xgetbv(0);
            result.avxStateEnabled = (xcr0 & 0x6u) == 0x6u;
        }
    }
    if (maxBasicLeaf >= 7) {
        __cpuidex(registers, 7, 0);
        result.avx2 = (static_cast<std::uint32_t>(registers[1]) & (1u << 5)) != 0;
    }

    __cpuid(registers, static_cast<int>(0x80000000u));
    const std::uint32_t maxExtendedLeaf =
        static_cast<std::uint32_t>(registers[0]);
    if (maxExtendedLeaf >= 0x80000004u) {
        for (int leaf = 0; leaf < 3; ++leaf) {
            __cpuid(registers, static_cast<int>(0x80000002u) + leaf);
            std::memcpy(result.brand + leaf * 16, registers, 16);
        }
        result.brand[48] = '\0';
    }

#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    const unsigned int maxBasicLeaf = __get_cpuid_max(0, nullptr);
    if (maxBasicLeaf >= 1 && __get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        result.fma3 = (ecx & (1u << 12)) != 0;
        result.osxsave = (ecx & (1u << 27)) != 0;
        result.avx = (ecx & (1u << 28)) != 0;
        if (result.osxsave && result.avx) {
            const unsigned long long xcr0 = _xgetbv(0);
            result.avxStateEnabled = (xcr0 & 0x6u) == 0x6u;
        }
    }
    if (maxBasicLeaf >= 7 && __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx))
        result.avx2 = (ebx & (1u << 5)) != 0;

    const unsigned int maxExtendedLeaf = __get_cpuid_max(0x80000000u, nullptr);
    if (maxExtendedLeaf >= 0x80000004u) {
        for (unsigned int leaf = 0; leaf < 3; ++leaf) {
            __get_cpuid(0x80000002u + leaf, &eax, &ebx, &ecx, &edx);
            const unsigned int words[4] = {eax, ebx, ecx, edx};
            std::memcpy(result.brand + leaf * 16, words, 16);
        }
        result.brand[48] = '\0';
    }
#endif
    return result;
}

} // namespace fmvst
