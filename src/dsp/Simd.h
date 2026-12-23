// High-performance SIMD layer: AVX2+FMA preferred, SSE/NEON fallbacks.
// Provides F8 (8-wide) and F4 (4-wide) float vectors with fused multiply-add.
#pragma once

#include <cstdint>
#include <cstring>

// MSVC defines __AVX2__ with /arch:AVX2 but does not define __FMA__.
// FMA3 instructions are part of the AVX2 feature set on all Intel/AMD CPUs
// that implement AVX2, so treat AVX2 as implying FMA on MSVC.
#if defined(__AVX2__) && (defined(__FMA__) || defined(_MSC_VER))
 #include <immintrin.h>
 #define FMVST_SIMD_AVX2 1
#elif defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
 #include <emmintrin.h>
 #if defined(__SSE4_1__) || defined(_MSC_VER)
  #include <smmintrin.h>
 #endif
 #define FMVST_SIMD_SSE 1
#elif defined(__ARM_NEON) || defined(_M_ARM64)
 #include <arm_neon.h>
 #define FMVST_SIMD_NEON 1
#endif

namespace fmvst {

// ---------------------------------------------------------------------------
// 8-wide float vector (primary path on AVX2+FMA hosts)
// ---------------------------------------------------------------------------
#if defined(FMVST_SIMD_AVX2)

struct F8 {
    __m256 v;

    static F8 load(const float* p)  { return {_mm256_loadu_ps(p)}; }
    static F8 loadA(const float* p) { return {_mm256_load_ps(p)}; }   // 32-byte aligned
    static F8 set(float x)          { return {_mm256_set1_ps(x)}; }
    static F8 zero()                { return {_mm256_setzero_ps()}; }
    static F8 set8(float a, float b, float c, float d,
                   float e, float f, float g, float h) {
        return {_mm256_set_ps(h, g, f, e, d, c, b, a)};
    }
    // Masked AVX2 gather preserves the exact scalar lane values while
    // replacing an eight-element scalar staging array in the render loop.
    static F8 gather(const float* base, const int* indices) {
        const __m256i indexVector = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(indices));
        const __m256i validVector = _mm256_cmpgt_epi32(
            indexVector, _mm256_set1_epi32(-1));
        return {_mm256_mask_i32gather_ps(
            _mm256_setzero_ps(), base, indexVector,
            _mm256_castsi256_ps(validVector), 4)};
    }

    void store(float* p)  const { _mm256_storeu_ps(p, v); }
    void storeA(float* p) const { _mm256_store_ps(p, v); }

    friend F8 operator+(F8 a, F8 b) { return {_mm256_add_ps(a.v, b.v)}; }
    friend F8 operator-(F8 a, F8 b) { return {_mm256_sub_ps(a.v, b.v)}; }
    friend F8 operator*(F8 a, F8 b) { return {_mm256_mul_ps(a.v, b.v)}; }
    friend F8 operator/(F8 a, F8 b) { return {_mm256_div_ps(a.v, b.v)}; }

    // Fused multiply-add: a*b + c
    static F8 fma(F8 a, F8 b, F8 c) {
        return {_mm256_fmadd_ps(a.v, b.v, c.v)};
    }
    // a*b - c
    static F8 fms(F8 a, F8 b, F8 c) {
        return {_mm256_fmsub_ps(a.v, b.v, c.v)};
    }
    // -(a*b) + c  (fnmadd)
    static F8 fnma(F8 a, F8 b, F8 c) {
        return {_mm256_fnmadd_ps(a.v, b.v, c.v)};
    }

    // Horizontal sum of all 8 lanes
    float hadd() const {
        __m128 lo = _mm256_castps256_ps128(v);
        __m128 hi = _mm256_extractf128_ps(v, 1);
        __m128 s  = _mm_add_ps(lo, hi);
        s = _mm_add_ps(s, _mm_movehdup_ps(s));
        s = _mm_add_ss(s, _mm_movehl_ps(s, s));
        return _mm_cvtss_f32(s);
    }

    // Complex multiply for two-pole resonator:
    //   nx = x*c - y*s
    //   ny = x*s + y*c
    static void cplxMul(F8& x, F8& y, F8 c, F8 s) {
        const F8 nx = fms(x, c, y * s);          // x*c - y*s
        y = fma(x, s, y * c);                    // x*s + y*c
        x = nx;
    }
};

struct F4 {
    __m128 v;
    static F4 load(const float* p) { return {_mm_loadu_ps(p)}; }
    static F4 set(float x)         { return {_mm_set1_ps(x)}; }
    static F4 zero()               { return {_mm_setzero_ps()}; }
    void store(float* p) const     { _mm_storeu_ps(p, v); }
    friend F4 operator+(F4 a, F4 b) { return {_mm_add_ps(a.v, b.v)}; }
    friend F4 operator-(F4 a, F4 b) { return {_mm_sub_ps(a.v, b.v)}; }
    friend F4 operator*(F4 a, F4 b) { return {_mm_mul_ps(a.v, b.v)}; }
    static F4 fma(F4 a, F4 b, F4 c) {
        return {_mm_fmadd_ps(a.v, b.v, c.v)};
    }
    static F4 fms(F4 a, F4 b, F4 c) {
        return {_mm_fmsub_ps(a.v, b.v, c.v)};
    }
    float hadd() const {
        __m128 s = _mm_add_ps(v, _mm_movehdup_ps(v));
        s = _mm_add_ss(s, _mm_movehl_ps(s, s));
        return _mm_cvtss_f32(s);
    }
};

constexpr int kSimdWidth = 8;

#elif defined(FMVST_SIMD_SSE)

struct F4 {
    __m128 v;
    static F4 load(const float* p) { return {_mm_loadu_ps(p)}; }
    static F4 set(float x)         { return {_mm_set1_ps(x)}; }
    static F4 zero()               { return {_mm_setzero_ps()}; }
    void store(float* p) const     { _mm_storeu_ps(p, v); }
    friend F4 operator+(F4 a, F4 b) { return {_mm_add_ps(a.v, b.v)}; }
    friend F4 operator-(F4 a, F4 b) { return {_mm_sub_ps(a.v, b.v)}; }
    friend F4 operator*(F4 a, F4 b) { return {_mm_mul_ps(a.v, b.v)}; }
    static F4 fma(F4 a, F4 b, F4 c) { return { _mm_add_ps(_mm_mul_ps(a.v, b.v), c.v) }; }
    static F4 fms(F4 a, F4 b, F4 c) { return { _mm_sub_ps(_mm_mul_ps(a.v, b.v), c.v) }; }
    float hadd() const {
        __m128 s = _mm_add_ps(v, _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 3, 0, 1)));
        s = _mm_add_ss(s, _mm_movehl_ps(s, s));
        return _mm_cvtss_f32(s);
    }
};

// Emulate F8 as two F4 on SSE hosts
struct F8 {
    F4 lo, hi;
    static F8 load(const float* p) {
        return {F4::load(p), F4::load(p + 4)};
    }
    static F8 set(float x) { return {F4::set(x), F4::set(x)}; }
    static F8 zero()       { return {F4::zero(), F4::zero()}; }
    static F8 gather(const float* base, const int* indices) {
        float values[8];
        for (int lane = 0; lane < 8; ++lane)
            values[lane] = indices[lane] >= 0 ? base[indices[lane]] : 0.f;
        return load(values);
    }
    void store(float* p) const { lo.store(p); hi.store(p + 4); }
    friend F8 operator+(F8 a, F8 b) { return {a.lo + b.lo, a.hi + b.hi}; }
    friend F8 operator-(F8 a, F8 b) { return {a.lo - b.lo, a.hi - b.hi}; }
    friend F8 operator*(F8 a, F8 b) { return {a.lo * b.lo, a.hi * b.hi}; }
    static F8 fma(F8 a, F8 b, F8 c) {
        return {F4::fma(a.lo, b.lo, c.lo), F4::fma(a.hi, b.hi, c.hi)};
    }
    static F8 fms(F8 a, F8 b, F8 c) {
        return {F4::fms(a.lo, b.lo, c.lo), F4::fms(a.hi, b.hi, c.hi)};
    }
    float hadd() const { return lo.hadd() + hi.hadd(); }
    static void cplxMul(F8& x, F8& y, F8 c, F8 s) {
        const F8 nx = fms(x, c, y * s);
        y = fma(x, s, y * c);
        x = nx;
    }
};

constexpr int kSimdWidth = 4; // effective primary width still 4 on SSE

#elif defined(FMVST_SIMD_NEON)

struct F4 {
    float32x4_t v;
    static F4 load(const float* p) { return {vld1q_f32(p)}; }
    static F4 set(float x)         { return {vdupq_n_f32(x)}; }
    static F4 zero()               { return {vdupq_n_f32(0.f)}; }
    void store(float* p) const     { vst1q_f32(p, v); }
    friend F4 operator+(F4 a, F4 b) { return {vaddq_f32(a.v, b.v)}; }
    friend F4 operator-(F4 a, F4 b) { return {vsubq_f32(a.v, b.v)}; }
    friend F4 operator*(F4 a, F4 b) { return {vmulq_f32(a.v, b.v)}; }
    static F4 fma(F4 a, F4 b, F4 c) {
#if defined(__ARM_FEATURE_FMA)
        return {vfmaq_f32(c.v, a.v, b.v)};
#else
        return {vmlaq_f32(c.v, a.v, b.v)};
#endif
    }
    static F4 fms(F4 a, F4 b, F4 c) {
        return {vsubq_f32(vmulq_f32(a.v, b.v), c.v)};
    }
    float hadd() const {
        float32x2_t s = vadd_f32(vget_low_f32(v), vget_high_f32(v));
        s = vpadd_f32(s, s);
        return vget_lane_f32(s, 0);
    }
};

struct F8 {
    F4 lo, hi;
    static F8 load(const float* p) {
        return {F4::load(p), F4::load(p + 4)};
    }
    static F8 set(float x) { return {F4::set(x), F4::set(x)}; }
    static F8 zero()       { return {F4::zero(), F4::zero()}; }
    static F8 gather(const float* base, const int* indices) {
        float values[8];
        for (int lane = 0; lane < 8; ++lane)
            values[lane] = indices[lane] >= 0 ? base[indices[lane]] : 0.f;
        return load(values);
    }
    void store(float* p) const { lo.store(p); hi.store(p + 4); }
    friend F8 operator+(F8 a, F8 b) { return {a.lo + b.lo, a.hi + b.hi}; }
    friend F8 operator-(F8 a, F8 b) { return {a.lo - b.lo, a.hi - b.hi}; }
    friend F8 operator*(F8 a, F8 b) { return {a.lo * b.lo, a.hi * b.hi}; }
    static F8 fma(F8 a, F8 b, F8 c) {
        return {F4::fma(a.lo, b.lo, c.lo), F4::fma(a.hi, b.hi, c.hi)};
    }
    static F8 fms(F8 a, F8 b, F8 c) {
        return {F4::fms(a.lo, b.lo, c.lo), F4::fms(a.hi, b.hi, c.hi)};
    }
    float hadd() const { return lo.hadd() + hi.hadd(); }
    static void cplxMul(F8& x, F8& y, F8 c, F8 s) {
        const F8 nx = fms(x, c, y * s);
        y = fma(x, s, y * c);
        x = nx;
    }
};

constexpr int kSimdWidth = 4;

#else
// Scalar fallback
struct F4 {
    float v[4];
    static F4 load(const float* p) { return {{p[0], p[1], p[2], p[3]}}; }
    static F4 set(float x)         { return {{x, x, x, x}}; }
    static F4 zero()               { return {{0, 0, 0, 0}}; }
    void store(float* p) const     { for (int i = 0; i < 4; ++i) p[i] = v[i]; }
    friend F4 operator+(F4 a, F4 b) {
        for (int i = 0; i < 4; ++i) a.v[i] += b.v[i]; return a;
    }
    friend F4 operator-(F4 a, F4 b) {
        for (int i = 0; i < 4; ++i) a.v[i] -= b.v[i]; return a;
    }
    friend F4 operator*(F4 a, F4 b) {
        for (int i = 0; i < 4; ++i) a.v[i] *= b.v[i]; return a;
    }
    static F4 fma(F4 a, F4 b, F4 c) {
        for (int i = 0; i < 4; ++i) a.v[i] = a.v[i] * b.v[i] + c.v[i]; return a;
    }
    static F4 fms(F4 a, F4 b, F4 c) {
        for (int i = 0; i < 4; ++i) a.v[i] = a.v[i] * b.v[i] - c.v[i]; return a;
    }
    float hadd() const { return v[0] + v[1] + v[2] + v[3]; }
};

struct F8 {
    float v[8];
    static F8 load(const float* p) {
        F8 r; for (int i = 0; i < 8; ++i) r.v[i] = p[i]; return r;
    }
    static F8 set(float x) {
        F8 r; for (int i = 0; i < 8; ++i) r.v[i] = x; return r;
    }
    static F8 zero() { return set(0.f); }
    static F8 gather(const float* base, const int* indices) {
        F8 result;
        for (int lane = 0; lane < 8; ++lane)
            result.v[lane] = indices[lane] >= 0 ? base[indices[lane]] : 0.f;
        return result;
    }
    void store(float* p) const { for (int i = 0; i < 8; ++i) p[i] = v[i]; }
    friend F8 operator+(F8 a, F8 b) {
        for (int i = 0; i < 8; ++i) a.v[i] += b.v[i]; return a;
    }
    friend F8 operator-(F8 a, F8 b) {
        for (int i = 0; i < 8; ++i) a.v[i] -= b.v[i]; return a;
    }
    friend F8 operator*(F8 a, F8 b) {
        for (int i = 0; i < 8; ++i) a.v[i] *= b.v[i]; return a;
    }
    static F8 fma(F8 a, F8 b, F8 c) {
        for (int i = 0; i < 8; ++i) a.v[i] = a.v[i] * b.v[i] + c.v[i]; return a;
    }
    static F8 fms(F8 a, F8 b, F8 c) {
        for (int i = 0; i < 8; ++i) a.v[i] = a.v[i] * b.v[i] - c.v[i]; return a;
    }
    float hadd() const {
        return v[0]+v[1]+v[2]+v[3]+v[4]+v[5]+v[6]+v[7];
    }
    static void cplxMul(F8& x, F8& y, F8 c, F8 s) {
        const F8 nx = fms(x, c, y * s);
        y = fma(x, s, y * c);
        x = nx;
    }
};

constexpr int kSimdWidth = 1;
#endif

// Process block size used by all engines (must stay a multiple of kSimdWidth).
constexpr int kChunk = 32;

// Helper: round count up to next multiple of 8 for oscillator padding.
inline int align8(int n) { return (n + 7) & ~7; }

} // namespace fmvst
