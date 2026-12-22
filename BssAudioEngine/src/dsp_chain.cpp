#include "dsp_chain.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <immintrin.h>

namespace bss {

namespace {
constexpr double kPiD = 3.1415926535897932384626433832795;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kMinLinear = 1e-6f; // -120 dB

inline bool isFiniteFloatBits(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

inline float clampFinite(float v, float lo, float hi, float fallback) {
    if (!isFiniteFloatBits(v)) return fallback;
    return std::clamp(v, lo, hi);
}

inline double clampFiniteD(double v, double lo, double hi, double fallback) {
    if (!BiquadFilter::isFiniteDoubleBits(v)) return fallback;
    return std::clamp(v, lo, hi);
}

inline float dbToLin(float db) {
    return std::pow(10.0f, clampFinite(db, -120.0f, 60.0f, 0.0f) * 0.05f);
}

inline float linToDb(float lin) {
    return 20.0f * std::log10(std::max(lin, kMinLinear));
}

// Fast IEEE-754 log2/exp2 for real-time per-sample dynamics (~0.015 dB accuracy, 8-10x faster than std::log10/pow)
inline float fastLog2(float x) {
    uint32_t bits;
    std::memcpy(&bits, &x, sizeof(bits));
    const float expPart = static_cast<float>(static_cast<int32_t>(bits >> 23) - 127);
    bits = (bits & 0x007FFFFFu) | 0x3F800000u;
    float m;
    std::memcpy(&m, &bits, sizeof(bits));
    return expPart + (((0.16404256f * m - 1.09886529f) * m + 3.14829793f) * m - 2.21347520f);
}

inline float fastExp2(float x) {
    x = std::clamp(x, -126.0f, 126.0f);
    const float xf = std::floor(x);
    const int32_t xi = static_cast<int32_t>(xf);
    const float f = x - xf;
    const float p = ((0.05550411f * f + 0.24022651f) * f + 0.69314718f) * f + 1.0f;
    const uint32_t bits = static_cast<uint32_t>(xi + 127) << 23;
    float scale;
    std::memcpy(&scale, &bits, sizeof(scale));
    return scale * p;
}

inline float fastLinToDb(float lin) {
    return 6.02059991f * fastLog2(std::max(lin, kMinLinear));
}

inline float fastDbToLin(float db) {
    return fastExp2(db * 0.166096405f);
}

inline float coeffFromMs(float ms, float sr) {
    const float safeMs = clampFinite(ms, 0.05f, 10000.0f, 10.0f);
    const float safeSr = clampFinite(sr, 8000.0f, 384000.0f, 48000.0f);
    const float sec = safeMs * 0.001f;
    return std::exp(-1.0f / (sec * safeSr));
}

// C1-continuous soft-knee ceiling guard: 100% linear below 98.5% of ceiling, strictly <= ceiling above
inline float softCeilingGuard(float x, float ceiling) {
    if (!isFiniteFloatBits(x)) return 0.0f;
    const float safeCeil = clampFinite(ceiling, 1e-6f, 4.0f, 0.944f);
    const float ax = std::fabs(x);
    const float knee = safeCeil * 0.985f;
    if (ax <= knee) return x;
    const float margin = std::max(safeCeil - knee, 1e-6f);
    const float y = knee + margin * std::tanh((ax - knee) / margin);
    return (x >= 0.0f) ? y : -y;
}

// Precomputed-twiddle iterative Radix-2 Cooley-Tukey FFT (zero cos/sin per update!)
void radix2FftPrecomputed(float* re, float* im, int n, const uint16_t* bitRev, const float* twR, const float* twI) {
    for (int i = 0; i < n; ++i) {
        const int j = bitRev[i];
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        const int half = len >> 1;
        const int twStep = n / len;
        for (int i = 0; i < n; i += len) {
            for (int k = 0; k < half; ++k) {
                const int twIdx = k * twStep;
                const float wR = twR[twIdx];
                const float wI = twI[twIdx];
                const int u = i + k;
                const int v = u + half;
                const float tR = re[v] * wR - im[v] * wI;
                const float tI = re[v] * wI + im[v] * wR;
                re[v] = re[u] - tR;
                im[v] = im[u] - tI;
                re[u] += tR;
                im[u] += tI;
            }
        }
    }
}

// Fast 8-wide AVX2 bit-level IEEE-754 NaN/Inf sanitizer (100% immune to /fp:fast!)
inline void sanitizeBlockAvx2(float* buf, size_t count) {
    const __m256i expMask = _mm256_set1_epi32(0x7F800000);
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m256i vi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(buf + i));
        __m256i isNonFinite = _mm256_cmpeq_epi32(_mm256_and_si256(vi, expMask), expMask);
        __m256i clean = _mm256_andnot_si256(isNonFinite, vi);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(buf + i), clean);
    }
    for (; i < count; ++i) {
        uint32_t bits;
        std::memcpy(&bits, &buf[i], sizeof(bits));
        if ((bits & 0x7F800000u) == 0x7F800000u) buf[i] = 0.0f;
    }
}

// Gigathink Invention #1: 4-Wide AVX2 Time-Skewed Diagonal-Wavefront 64-Bit Biquad Cascade (Mono)
// Runs 4 serial biquads F0 -> F1 -> F2 -> F3 simultaneously in ONE __m256d register using 4 FMA instructions/sample!
inline void processBiquadWavefront4Mono(BiquadFilter* f0, BiquadFilter* f1, BiquadFilter* f2, BiquadFilter* f3, float* buf, size_t frames) {
    if (frames < 4) {
        for (size_t i = 0; i < frames; ++i) {
            float x = buf[i];
            f0->processMono(x); f1->processMono(x); f2->processMono(x); f3->processMono(x);
            buf[i] = x;
        }
        f0->sanitizeState(); f1->sanitizeState(); f2->sanitizeState(); f3->sanitizeState();
        return;
    }

    // Prologue: skew pipeline by 3 samples so all 4 stages are filled with valid data
    double p0 = static_cast<double>(buf[0]);
    double y0_0 = f0->b0 * p0 + f0->z1L; f0->z1L = f0->b1 * p0 - f0->a1 * y0_0 + f0->z2L; f0->z2L = f0->b2 * p0 - f0->a2 * y0_0;
    double y1_0 = f1->b0 * y0_0 + f1->z1L; f1->z1L = f1->b1 * y0_0 - f1->a1 * y1_0 + f1->z2L; f1->z2L = f1->b2 * y0_0 - f1->a2 * y1_0;
    double y2_0 = f2->b0 * y1_0 + f2->z1L; f2->z1L = f2->b1 * y1_0 - f2->a1 * y2_0 + f2->z2L; f2->z2L = f2->b2 * y1_0 - f2->a2 * y2_0;

    double p1 = static_cast<double>(buf[1]);
    double y0_1 = f0->b0 * p1 + f0->z1L; f0->z1L = f0->b1 * p1 - f0->a1 * y0_1 + f0->z2L; f0->z2L = f0->b2 * p1 - f0->a2 * y0_1;
    double y1_1 = f1->b0 * y0_1 + f1->z1L; f1->z1L = f1->b1 * y0_1 - f1->a1 * y1_1 + f1->z2L; f1->z2L = f1->b2 * y0_1 - f1->a2 * y1_1;

    double p2 = static_cast<double>(buf[2]);
    double y0_2 = f0->b0 * p2 + f0->z1L; f0->z1L = f0->b1 * p2 - f0->a1 * y0_2 + f0->z2L; f0->z2L = f0->b2 * p2 - f0->a2 * y0_2;

    // Lanes: [0]=F0, [1]=F1, [2]=F2, [3]=F3
    const __m256d vb0 = _mm256_set_pd(f3->b0, f2->b0, f1->b0, f0->b0);
    const __m256d vb1 = _mm256_set_pd(f3->b1, f2->b1, f1->b1, f0->b1);
    const __m256d vb2 = _mm256_set_pd(f3->b2, f2->b2, f1->b2, f0->b2);
    const __m256d va1 = _mm256_set_pd(f3->a1, f2->a1, f1->a1, f0->a1);
    const __m256d va2 = _mm256_set_pd(f3->a2, f2->a2, f1->a2, f0->a2);
    __m256d vz1 = _mm256_set_pd(f3->z1L, f2->z1L, f1->z1L, f0->z1L);
    __m256d vz2 = _mm256_set_pd(f3->z2L, f2->z2L, f1->z2L, f0->z2L);

    // Pipe vector holds [unused, y0_2, y1_1, y2_0] shifted into lanes [1,2,3]
    __m256d vPipe = _mm256_set_pd(y2_0, y1_1, y0_2, 0.0);

    for (size_t i = 3; i < frames; ++i) {
        const __m256d vIn = _mm256_set1_pd(static_cast<double>(buf[i]));
        // x = [buf[i], y0[i-1], y1[i-2], y2[i-3]]
        const __m256d vx = _mm256_blend_pd(vPipe, vIn, 0x1);
        const __m256d vOut = _mm256_fmadd_pd(vb0, vx, vz1);
        vz1 = _mm256_fmadd_pd(vb1, vx, _mm256_fnmadd_pd(va1, vOut, vz2));
        vz2 = _mm256_fnmadd_pd(va2, vOut, _mm256_mul_pd(vb2, vx));

        // Extract lane 3 (y3[i-3]) without memory round-trip
        const __m128d hi = _mm256_extractf128_pd(vOut, 1);
        buf[i - 3] = static_cast<float>(_mm_cvtsd_f64(_mm_unpackhi_pd(hi, hi)));
        // Shift lanes left: [y0, y1, y2, y3] -> [y3, y0, y1, y2] so lanes 1,2,3 become next x[1,2,3]!
        vPipe = _mm256_permute4x64_pd(vOut, 0x93);
    }

    alignas(32) double z1Arr[4], z2Arr[4], pipeArr[4];
    _mm256_store_pd(z1Arr, vz1);
    _mm256_store_pd(z2Arr, vz2);
    _mm256_store_pd(pipeArr, vPipe);
    f0->z1L = z1Arr[0]; f0->z2L = z2Arr[0];
    f1->z1L = z1Arr[1]; f1->z2L = z2Arr[1];
    f2->z1L = z1Arr[2]; f2->z2L = z2Arr[2];
    f3->z1L = z1Arr[3]; f3->z2L = z2Arr[3];

    // Epilogue: drain the 3 remaining skewed samples (pipeArr[1]=y0[N-1], pipeArr[2]=y1[N-2], pipeArr[3]=y2[N-3])
    double d2 = pipeArr[3];
    double o3 = f3->b0 * d2 + f3->z1L; f3->z1L = f3->b1 * d2 - f3->a1 * o3 + f3->z2L; f3->z2L = f3->b2 * d2 - f3->a2 * o3;
    buf[frames - 3] = static_cast<float>(o3);

    double d1 = pipeArr[2];
    double o2 = f2->b0 * d1 + f2->z1L; f2->z1L = f2->b1 * d1 - f2->a1 * o2 + f2->z2L; f2->z2L = f2->b2 * d1 - f2->a2 * o2;
    o3 = f3->b0 * o2 + f3->z1L; f3->z1L = f3->b1 * o2 - f3->a1 * o3 + f3->z2L; f3->z2L = f3->b2 * o2 - f3->a2 * o3;
    buf[frames - 2] = static_cast<float>(o3);

    double d0 = pipeArr[1];
    double o1 = f1->b0 * d0 + f1->z1L; f1->z1L = f1->b1 * d0 - f1->a1 * o1 + f1->z2L; f1->z2L = f1->b2 * d0 - f1->a2 * o1;
    o2 = f2->b0 * o1 + f2->z1L; f2->z1L = f2->b1 * o1 - f2->a1 * o2 + f2->z2L; f2->z2L = f2->b2 * o1 - f2->a2 * o2;
    o3 = f3->b0 * o2 + f3->z1L; f3->z1L = f3->b1 * o2 - f3->a1 * o3 + f3->z2L; f3->z2L = f3->b2 * o2 - f3->a2 * o3;
    buf[frames - 1] = static_cast<float>(o3);

    f0->sanitizeState(); f1->sanitizeState(); f2->sanitizeState(); f3->sanitizeState();
}

// Gigathink Invention #1b: 4-Wide AVX2 Time-Skewed 2-Stage Stereo 64-Bit Biquad Cascade
// Packs [F0_L, F0_R, F1_L, F1_R] in ONE __m256d -> 2 full stereo biquads (4 channels) in 4 AVX2 FMAs/sample!
inline void processBiquadWavefront2Stereo(BiquadFilter* f0, BiquadFilter* f1, float* bufL, float* bufR, size_t frames) {
    if (frames < 2) {
        for (size_t i = 0; i < frames; ++i) {
            f0->processStereo(bufL[i], bufR[i]);
            f1->processStereo(bufL[i], bufR[i]);
        }
        f0->sanitizeState(); f1->sanitizeState();
        return;
    }

    // Prologue: 1-sample skew through F0
    const double x0L = static_cast<double>(bufL[0]);
    const double x0R = static_cast<double>(bufR[0]);
    double y0L = f0->b0 * x0L + f0->z1L; f0->z1L = f0->b1 * x0L - f0->a1 * y0L + f0->z2L; f0->z2L = f0->b2 * x0L - f0->a2 * y0L;
    double y0R = f0->b0 * x0R + f0->z1R; f0->z1R = f0->b1 * x0R - f0->a1 * y0R + f0->z2R; f0->z2R = f0->b2 * x0R - f0->a2 * y0R;

    const __m256d vb0 = _mm256_set_pd(f1->b0, f1->b0, f0->b0, f0->b0);
    const __m256d vb1 = _mm256_set_pd(f1->b1, f1->b1, f0->b1, f0->b1);
    const __m256d vb2 = _mm256_set_pd(f1->b2, f1->b2, f0->b2, f0->b2);
    const __m256d va1 = _mm256_set_pd(f1->a1, f1->a1, f0->a1, f0->a1);
    const __m256d va2 = _mm256_set_pd(f1->a2, f1->a2, f0->a2, f0->a2);
    __m256d vz1 = _mm256_set_pd(f1->z1R, f1->z1L, f0->z1R, f0->z1L);
    __m256d vz2 = _mm256_set_pd(f1->z2R, f1->z2L, f0->z2R, f0->z2L);

    __m128d prevF0 = _mm_set_pd(y0R, y0L);

    for (size_t i = 1; i < frames; ++i) {
        const __m128d curIn = _mm_set_pd(static_cast<double>(bufR[i]), static_cast<double>(bufL[i]));
        const __m256d vx = _mm256_insertf128_pd(_mm256_castpd128_pd256(curIn), prevF0, 1);
        const __m256d vOut = _mm256_fmadd_pd(vb0, vx, vz1);
        vz1 = _mm256_fmadd_pd(vb1, vx, _mm256_fnmadd_pd(va1, vOut, vz2));
        vz2 = _mm256_fnmadd_pd(va2, vOut, _mm256_mul_pd(vb2, vx));

        prevF0 = _mm256_castpd256_pd128(vOut);
        const __m128d y1 = _mm256_extractf128_pd(vOut, 1);
        const __m128 y1f = _mm_cvtpd_ps(y1);
        bufL[i - 1] = _mm_cvtss_f32(y1f);
        bufR[i - 1] = _mm_cvtss_f32(_mm_shuffle_ps(y1f, y1f, 1));
    }

    alignas(32) double z1Arr[4], z2Arr[4], pArr[2];
    _mm256_store_pd(z1Arr, vz1);
    _mm256_store_pd(z2Arr, vz2);
    _mm_store_pd(pArr, prevF0);
    f0->z1L = z1Arr[0]; f0->z1R = z1Arr[1]; f1->z1L = z1Arr[2]; f1->z1R = z1Arr[3];
    f0->z2L = z2Arr[0]; f0->z2R = z2Arr[1]; f1->z2L = z2Arr[2]; f1->z2R = z2Arr[3];

    // Epilogue: drain final sample through F1
    const double dL = pArr[0], dR = pArr[1];
    double oL = f1->b0 * dL + f1->z1L; f1->z1L = f1->b1 * dL - f1->a1 * oL + f1->z2L; f1->z2L = f1->b2 * dL - f1->a2 * oL;
    double oR = f1->b0 * dR + f1->z1R; f1->z1R = f1->b1 * dR - f1->a1 * oR + f1->z2R; f1->z2R = f1->b2 * dR - f1->a2 * oR;
    bufL[frames - 1] = static_cast<float>(oL);
    bufR[frames - 1] = static_cast<float>(oR);

    f0->sanitizeState(); f1->sanitizeState();
}

// Single stereo biquad using 128-bit SSE2 double (L & R in parallel in one __m128d!)
inline void processBiquad1Stereo(BiquadFilter* f, float* bufL, float* bufR, size_t frames) {
    const __m128d vb0 = _mm_set1_pd(f->b0);
    const __m128d vb1 = _mm_set1_pd(f->b1);
    const __m128d vb2 = _mm_set1_pd(f->b2);
    const __m128d va1 = _mm_set1_pd(f->a1);
    const __m128d va2 = _mm_set1_pd(f->a2);
    __m128d vz1 = _mm_set_pd(f->z1R, f->z1L);
    __m128d vz2 = _mm_set_pd(f->z2R, f->z2L);

    for (size_t i = 0; i < frames; ++i) {
        const __m128d vx = _mm_set_pd(static_cast<double>(bufR[i]), static_cast<double>(bufL[i]));
        const __m128d vOut = _mm_fmadd_pd(vb0, vx, vz1);
        vz1 = _mm_fmadd_pd(vb1, vx, _mm_fnmadd_pd(va1, vOut, vz2));
        vz2 = _mm_fnmadd_pd(va2, vOut, _mm_mul_pd(vb2, vx));
        const __m128 yf = _mm_cvtpd_ps(vOut);
        bufL[i] = _mm_cvtss_f32(yf);
        bufR[i] = _mm_cvtss_f32(_mm_shuffle_ps(yf, yf, 1));
    }

    alignas(16) double z1Arr[2], z2Arr[2];
    _mm_store_pd(z1Arr, vz1);
    _mm_store_pd(z2Arr, vz2);
    f->z1L = z1Arr[0]; f->z1R = z1Arr[1];
    f->z2L = z2Arr[0]; f->z2R = z2Arr[1];
    f->sanitizeState();
}

inline void setPeakingFastCached(BiquadFilter& f, double cosw, double alphaBase, float gainDb) {
    // 10^(gainDb/40) = 2^(gainDb * log2(10)/40) -> zero std::pow/cos/sin in hot sibilance loop!
    const double A = static_cast<double>(fastExp2(gainDb * 0.0830482024f));
    const double invA = 1.0 / std::max(A, 1e-6);
    const double a0 = 1.0 + alphaBase * invA;
    const double invA0 = 1.0 / a0;
    f.b0 = (1.0 + alphaBase * A) * invA0;
    f.b1 = (-2.0 * cosw) * invA0;
    f.b2 = (1.0 - alphaBase * A) * invA0;
    f.a1 = f.b1;
    f.a2 = (1.0 - alphaBase * invA) * invA0;
}
} // namespace

// === 64-Bit Precision Audio EQ Cookbook Biquad Design ===

void BiquadFilter::setLowShelf(float sr, float freq, float gainDb, float q) {
    const double s = clampFiniteD(static_cast<double>(sr), 8000.0, 384000.0, 48000.0);
    const double f = clampFiniteD(static_cast<double>(freq), 18.0, s * 0.45, 110.0);
    const double g = clampFiniteD(static_cast<double>(gainDb), -36.0, 36.0, 0.0);
    const double qd = clampFiniteD(static_cast<double>(q), 0.2, 10.0, 0.70710678);
    const double A = std::pow(10.0, g / 40.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);
    const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;

    const double a0 = (A + 1.0) + (A - 1.0) * cosw + twoSqrtAAlpha;
    if (!isFiniteDoubleBits(a0) || std::abs(a0) < 1e-12) { setBypass(); return; }
    b0 = (A * ((A + 1.0) - (A - 1.0) * cosw + twoSqrtAAlpha)) / a0;
    b1 = (2.0 * A * ((A - 1.0) - (A + 1.0) * cosw)) / a0;
    b2 = (A * ((A + 1.0) - (A - 1.0) * cosw - twoSqrtAAlpha)) / a0;
    a1 = (-2.0 * ((A - 1.0) + (A + 1.0) * cosw)) / a0;
    a2 = ((A + 1.0) + (A - 1.0) * cosw - twoSqrtAAlpha) / a0;
}

void BiquadFilter::setHighShelf(float sr, float freq, float gainDb, float q) {
    const double s = clampFiniteD(static_cast<double>(sr), 8000.0, 384000.0, 48000.0);
    const double f = clampFiniteD(static_cast<double>(freq), 20.0, s * 0.45, 10000.0);
    const double g = clampFiniteD(static_cast<double>(gainDb), -36.0, 36.0, 0.0);
    const double qd = clampFiniteD(static_cast<double>(q), 0.2, 10.0, 0.70710678);
    const double A = std::pow(10.0, g / 40.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);
    const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;

    const double a0 = (A + 1.0) - (A - 1.0) * cosw + twoSqrtAAlpha;
    if (!isFiniteDoubleBits(a0) || std::abs(a0) < 1e-12) { setBypass(); return; }
    b0 = (A * ((A + 1.0) + (A - 1.0) * cosw + twoSqrtAAlpha)) / a0;
    b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * cosw)) / a0;
    b2 = (A * ((A + 1.0) + (A - 1.0) * cosw - twoSqrtAAlpha)) / a0;
    a1 = (2.0 * ((A - 1.0) - (A + 1.0) * cosw)) / a0;
    a2 = ((A + 1.0) - (A - 1.0) * cosw - twoSqrtAAlpha) / a0;
}

void BiquadFilter::setPeaking(float sr, float freq, float gainDb, float q) {
    const double s = clampFiniteD(static_cast<double>(sr), 8000.0, 384000.0, 48000.0);
    const double f = clampFiniteD(static_cast<double>(freq), 20.0, s * 0.45, 1000.0);
    const double g = clampFiniteD(static_cast<double>(gainDb), -36.0, 36.0, 0.0);
    const double qd = clampFiniteD(static_cast<double>(q), 0.2, 16.0, 1.0);
    const double A = std::pow(10.0, g / 40.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha / A;
    if (!isFiniteDoubleBits(a0) || std::abs(a0) < 1e-12) { setBypass(); return; }
    b0 = (1.0 + alpha * A) / a0;
    b1 = (-2.0 * cosw) / a0;
    b2 = (1.0 - alpha * A) / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha / A) / a0;
}

void BiquadFilter::setHighPass(float sr, float freq, float q) {
    const double s = clampFiniteD(static_cast<double>(sr), 8000.0, 384000.0, 48000.0);
    const double f = clampFiniteD(static_cast<double>(freq), 15.0, s * 0.45, 80.0);
    const double qd = clampFiniteD(static_cast<double>(q), 0.2, 10.0, 0.70710678);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
    if (!isFiniteDoubleBits(a0) || std::abs(a0) < 1e-12) { setBypass(); return; }
    b0 = ((1.0 + cosw) * 0.5) / a0;
    b1 = (-(1.0 + cosw)) / a0;
    b2 = ((1.0 + cosw) * 0.5) / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha) / a0;
}

void BiquadFilter::setLowPass(float sr, float freq, float q) {
    const double s = clampFiniteD(static_cast<double>(sr), 8000.0, 384000.0, 48000.0);
    const double f = clampFiniteD(static_cast<double>(freq), 20.0, s * 0.45, 18000.0);
    const double qd = clampFiniteD(static_cast<double>(q), 0.2, 10.0, 0.70710678);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
    if (!isFiniteDoubleBits(a0) || std::abs(a0) < 1e-12) { setBypass(); return; }
    b0 = ((1.0 - cosw) * 0.5) / a0;
    b1 = (1.0 - cosw) / a0;
    b2 = ((1.0 - cosw) * 0.5) / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha) / a0;
}

void BiquadFilter::setBandPass(float sr, float freq, float q) {
    const double s = clampFiniteD(static_cast<double>(sr), 8000.0, 384000.0, 48000.0);
    const double f = clampFiniteD(static_cast<double>(freq), 40.0, s * 0.45, 6500.0);
    const double qd = clampFiniteD(static_cast<double>(q), 0.3, 12.0, 2.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
    if (!isFiniteDoubleBits(a0) || std::abs(a0) < 1e-12) { setBypass(); return; }
    b0 = alpha / a0;
    b1 = 0.0;
    b2 = -alpha / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha) / a0;
}

void BiquadFilter::setNotch(float sr, float freq, float q) {
    const double s = clampFiniteD(static_cast<double>(sr), 8000.0, 384000.0, 48000.0);
    const double f = clampFiniteD(static_cast<double>(freq), 20.0, s * 0.45, 60.0);
    const double qd = clampFiniteD(static_cast<double>(q), 0.5, 24.0, 8.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
    if (!isFiniteDoubleBits(a0) || std::abs(a0) < 1e-12) { setBypass(); return; }
    b0 = 1.0 / a0;
    b1 = (-2.0 * cosw) / a0;
    b2 = 1.0 / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha) / a0;
}

BssDspParams ChannelDspChain::makeDefaultParams() {
    BssDspParams p{};
    p.masterBypass = 0;

    p.gainEnabled = 0;
    p.gainDb = 0.0f;
    p.pan = 0.0f;
    p.monoDownmix = 0;

    p.noiseSuppEnabled = 0;
    p.highPassHz = 80.0f;
    p.noiseStrength = 0.85f;

    p.gateEnabled = 0;
    p.gateThresholdDb = -42.0f;
    p.gateAttackMs = 4.0f;
    p.gateHoldMs = 120.0f;
    p.gateReleaseMs = 180.0f;
    p.gateRangeDb = -40.0f;

    p.eqEnabled = 0;
    p.eqBands[0] = {0, 5, 75.0f, 0.0f, 0.71f};    // Low Cut 24dB/oct
    p.eqBands[1] = {1, 0, 110.0f, 0.0f, 0.71f};   // Low Shelf
    p.eqBands[2] = {1, 1, 280.0f, 0.0f, 1.4f};    // Low-Mid
    p.eqBands[3] = {1, 1, 750.0f, 0.0f, 1.2f};    // Mid
    p.eqBands[4] = {1, 1, 1800.0f, 0.0f, 1.1f};   // Upper-Mid
    p.eqBands[5] = {1, 1, 4000.0f, 0.0f, 1.2f};   // Presence
    p.eqBands[6] = {1, 2, 10000.0f, 0.0f, 0.71f}; // High Shelf
    p.eqBands[7] = {0, 4, 18000.0f, 0.0f, 0.71f}; // High Cut 12dB/oct

    p.compEnabled = 0;
    p.compThresholdDb = -18.0f;
    p.compRatio = 3.0f;
    p.compAttackMs = 8.0f;
    p.compReleaseMs = 120.0f;
    p.compMakeupDb = 2.0f;
    p.compKneeDb = 4.0f;
    p.compScHpfHz = 90.0f;
    p.compMix = 1.0f;
    p.compAutoMakeup = 0;
    p.compLookaheadMs = 2.0f;

    p.deEsserEnabled = 0;
    p.deEsserFreqHz = 6500.0f;
    p.deEsserThreshDb = -24.0f;
    p.deEsserAmount = 0.60f;
    p.deEsserRangeDb = 12.0f;
    p.deEsserBandwidthQ = 2.0f;
    p.deEsserSplitBand = 1;
    p.deEsserListen = 0;

    p.limiterEnabled = 0;
    p.limiterCeilingDb = -0.5f;
    p.limiterReleaseMs = 60.0f;

    return p;
}

ChannelDspChain::ChannelDspChain() {
    for (int i = 0; i < kRtaFftSize; ++i) {
        rtaWindow_[i] = 0.5f * (1.0f - std::cos(2.0f * kPi * static_cast<float>(i) / static_cast<float>(kRtaFftSize - 1)));
    }
    // Precompute bit-reversal & twiddle LUTs ONCE (zero sin/cos inside FFT!)
    int j = 0;
    rtaBitRev_[0] = 0;
    for (int i = 1; i < kRtaFftSize; ++i) {
        int bit = kRtaFftSize >> 1;
        while (j & bit) { j ^= bit; bit >>= 1; }
        j ^= bit;
        rtaBitRev_[i] = static_cast<uint16_t>(j);
    }
    for (int k = 0; k < kRtaFftSize / 2; ++k) {
        const double ang = -2.0 * kPiD * static_cast<double>(k) / static_cast<double>(kRtaFftSize);
        rtaTwiddleR_[k] = static_cast<float>(std::cos(ang));
        rtaTwiddleI_[k] = static_cast<float>(std::sin(ang));
    }
    for (int i = 0; i < BSS_SPECTRUM_BINS; ++i) {
        rtaBinsDb_[i].store(-96.0f, std::memory_order_relaxed);
    }
    params_ = makeDefaultParams();
    active_ = params_;
    prepare(48000.0f);
}

void ChannelDspChain::prepare(float sampleRate) {
    sampleRate_ = (isFiniteFloatBits(sampleRate) && sampleRate > 8000.0f) ? std::min(sampleRate, 384000.0f) : 48000.0f;
    // Precompute 64 log-spaced RTA bin boundaries ONCE per sampleRate (eliminates 128 std::pow/FFT!)
    const float binHz = sampleRate_ / static_cast<float>(kRtaFftSize);
    const float minLog = std::log10(20.0f);
    const float maxLog = std::log10(20000.0f);
    for (int b = 0; b < BSS_SPECTRUM_BINS; ++b) {
        const float t0 = static_cast<float>(b) / static_cast<float>(BSS_SPECTRUM_BINS);
        const float t1 = static_cast<float>(b + 1) / static_cast<float>(BSS_SPECTRUM_BINS);
        const float f0 = std::pow(10.0f, minLog + t0 * (maxLog - minLog));
        const float f1 = std::pow(10.0f, minLog + t1 * (maxLog - minLog));
        const int k0 = std::clamp(static_cast<int>(std::floor(f0 / binHz)), 1, (kRtaFftSize / 2) - 1);
        const int k1 = std::clamp(static_cast<int>(std::ceil(f1 / binHz)), k0, (kRtaFftSize / 2) - 1);
        rtaBinK0_[b] = static_cast<uint16_t>(k0);
        rtaBinK1_[b] = static_cast<uint16_t>(k1);
    }
    hpf1_.reset();
    hpf2_.reset();
    neuralDenoiser_.prepare(sampleRate_);
    wasNsActive_ = false;
    for (auto& eq : eqFilters_) eq.reset();
    for (auto& eq2 : eqFiltersStage2_) eq2.reset();

    compScHpf_.reset();
    compRmsSq_ = 0.0f;
    compEnvDb_ = -96.0f;
    compGrSmoothDb_ = 0.0f;
    std::memset(compDelayL_, 0, sizeof(compDelayL_));
    std::memset(compDelayR_, 0, sizeof(compDelayR_));
    compDelayWriteIdx_ = 0;
    wasCompActive_ = false;

    deEssSib1_.reset();
    deEssSib2_.reset();
    deEssBodyLP_.reset();
    deEssDynFilter_.reset();
    deEssDynFilter_.setBypass();
    deEssSibEnv_ = 0.0f;
    deEssBodyEnv_ = 0.0f;
    deEssGrDb_ = 0.0f;
    deEssLastFilterDb_ = 0.0f;
    deEssUpdateCounter_ = 0;
    wasDeEssActive_ = false;

    gateEnv_ = 0.0f;
    gateGain_ = 1.0f;
    gateHoldSamples_ = 0;
    limLookaheadSamples_ = std::clamp(static_cast<int>(std::round(0.0015f * sampleRate_)), 16, kLimRingSize - 2);
    limAtkCoeff_ = coeffFromMs(0.32f, sampleRate_);
    wasLimiterActive_ = false;
    resetLimiterState();

    std::memset(rtaRing_, 0, sizeof(rtaRing_));
    rtaWriteIdx_ = 0;
    rtaBlockDecim_ = 0;
    for (int i = 0; i < BSS_SPECTRUM_BINS; ++i) {
        rtaBinsDb_[i].store(-96.0f, std::memory_order_relaxed);
    }

    std::lock_guard<std::mutex> lk(paramsMutex_);
    active_ = params_;
    recalcFiltersLocked();
    dirty_.store(false, std::memory_order_release);
}

void ChannelDspChain::setParams(const BssDspParams& params) {
    std::lock_guard<std::mutex> lk(paramsMutex_);
    params_ = params;
    dirty_.store(true, std::memory_order_release);
}

BssDspParams ChannelDspChain::getParams() const {
    std::lock_guard<std::mutex> lk(paramsMutex_);
    return params_;
}

void ChannelDspChain::recalcFiltersLocked() {
    const float hpfHz = clampFinite(active_.highPassHz, 15.0f, sampleRate_ * 0.45f, 80.0f);
    active_.highPassHz = hpfHz;
    hpf1_.setHighPass(sampleRate_, hpfHz, 0.54119610f);
    hpf2_.setHighPass(sampleRate_, hpfHz, 1.30656296f);

    // Pro 8-Band 64-bit EQ setup
    for (int i = 0; i < BSS_MAX_EQ_BANDS; ++i) {
        const auto& b = active_.eqBands[i];
        const float freq = clampFinite(b.frequencyHz, 18.0f, sampleRate_ * 0.45f, 1000.0f);
        const float gainDb = clampFinite(b.gainDb, -36.0f, 36.0f, 0.0f);
        const float q = clampFinite(b.q, 0.2f, 24.0f, 0.70710678f);
        eqBandDualStage_[i] = false;
        const bool isCutoffOrNotch = (b.filterType >= 3);
        eqBandActive_[i] = (b.enabled != 0) && (isCutoffOrNotch || std::fabs(gainDb) > 0.04f);
        switch (b.filterType) {
            case 0: eqFilters_[i].setLowShelf(sampleRate_, freq, gainDb, q); break;
            case 1: eqFilters_[i].setPeaking(sampleRate_, freq, gainDb, q); break;
            case 2: eqFilters_[i].setHighShelf(sampleRate_, freq, gainDb, q); break;
            case 3: eqFilters_[i].setHighPass(sampleRate_, freq, q); break;
            case 4: eqFilters_[i].setLowPass(sampleRate_, freq, q); break;
            case 5: // 4th-order 24 dB/oct Butterworth High-Pass
                eqFilters_[i].setHighPass(sampleRate_, freq, 0.54119610f);
                eqFiltersStage2_[i].setHighPass(sampleRate_, freq, 1.30656296f);
                eqBandDualStage_[i] = true;
                break;
            case 6: eqFilters_[i].setNotch(sampleRate_, freq, q); break;
            default: eqFilters_[i].setPeaking(sampleRate_, freq, gainDb, q); break;
        }
    }

    // Input Gain / Pan
    inputGainLin_ = dbToLin(clampFinite(active_.gainDb, -24.0f, 24.0f, 0.0f));
    const float safePan = clampFinite(active_.pan, -1.0f, 1.0f, 0.0f);
    active_.pan = safePan;
    const float panAngle = (safePan + 1.0f) * 0.25f * kPi;
    panL_ = std::cos(panAngle) * 1.41421356f;
    panR_ = std::sin(panAngle) * 1.41421356f;

    // Noise Gate
    gateThreshLin_ = dbToLin(clampFinite(active_.gateThresholdDb, -96.0f, 0.0f, -42.0f));
    gateCloseThreshLin_ = gateThreshLin_ * 0.7079f;
    gateFloorLin_ = dbToLin(clampFinite(active_.gateRangeDb, -80.0f, 0.0f, -40.0f));
    gateAtkCoeff_ = coeffFromMs(clampFinite(active_.gateAttackMs, 0.05f, 500.0f, 4.0f), sampleRate_);
    gateRelCoeff_ = coeffFromMs(clampFinite(active_.gateReleaseMs, 1.0f, 5000.0f, 180.0f), sampleRate_);
    gateHoldMax_ = static_cast<int>(clampFinite(active_.gateHoldMs, 0.0f, 5000.0f, 120.0f) * 0.001f * sampleRate_);
    gateEnvCoeff_ = coeffFromMs(5.0f, sampleRate_);

    // Pro Broadcast Compressor
    compThresh_ = clampFinite(active_.compThresholdDb, -60.0f, 0.0f, -18.0f);
    const float compRatio = clampFinite(active_.compRatio, 1.0f, 20.0f, 3.0f);
    compSlope_ = 1.0f - (1.0f / compRatio);
    compKnee_ = clampFinite(active_.compKneeDb, 0.0f, 12.0f, 4.0f);
    compHalfKnee_ = compKnee_ * 0.5f;
    const float compAtkMs = clampFinite(active_.compAttackMs, 0.5f, 100.0f, 8.0f);
    const float compRelMs = clampFinite(active_.compReleaseMs, 10.0f, 1000.0f, 120.0f);
    compAtkCoeff_ = coeffFromMs(compAtkMs, sampleRate_);
    compRelCoeff_ = coeffFromMs(compRelMs, sampleRate_);
    compFastRelCoeff_ = coeffFromMs(std::clamp(compRelMs * 0.35f, 8.0f, 80.0f), sampleRate_);
    compRmsCoeff_ = coeffFromMs(6.0f, sampleRate_);

    float totalMakeupDb = clampFinite(active_.compMakeupDb, -12.0f, 24.0f, 0.0f);
    if (active_.compAutoMakeup != 0) {
        totalMakeupDb += std::clamp(-0.42f * compThresh_ * compSlope_, 0.0f, 18.0f);
    }
    compMakeupLin_ = dbToLin(std::clamp(totalMakeupDb, -12.0f, 30.0f));
    compMix_ = clampFinite(active_.compMix, 0.0f, 1.0f, 1.0f);
    const float scHz = clampFinite(active_.compScHpfHz, 0.0f, 300.0f, 90.0f);
    compUseScHpf_ = (scHz > 20.5f);
    if (compUseScHpf_) {
        compScHpf_.setHighPass(sampleRate_, scHz, 0.70710678f);
    }
    const float laMs = clampFinite(active_.compLookaheadMs, 0.0f, 5.0f, 2.0f);
    compLookaheadSamples_ = std::clamp(static_cast<int>(std::round(laMs * 0.001f * sampleRate_)), 0, kMaxLookaheadSamples - 1);

    // Pro Relative-Sibilance Split-Band De-Esser
    const float rawDeFreq = isFiniteFloatBits(active_.deEsserFreqHz) ? active_.deEsserFreqHz : 6500.0f;
    deEssFreqHz_ = std::clamp(rawDeFreq > 1000.0f ? rawDeFreq : 6500.0f, 3200.0f, 11500.0f);
    const float rawDeQ = isFiniteFloatBits(active_.deEsserBandwidthQ) ? active_.deEsserBandwidthQ : 2.0f;
    deEssBandwidthQ_ = std::clamp(rawDeQ > 0.2f ? rawDeQ : 2.0f, 0.5f, 6.0f);
    deEssThreshLin_ = dbToLin(clampFinite(active_.deEsserThreshDb, -55.0f, 0.0f, -24.0f));
    const float rawDeRange = isFiniteFloatBits(active_.deEsserRangeDb) ? active_.deEsserRangeDb : 0.0f;
    const float safeDeAmt = clampFinite(active_.deEsserAmount, 0.0f, 1.0f, 0.60f);
    const float rangeDb = (rawDeRange > 0.1f)
        ? std::clamp(rawDeRange, 1.0f, 20.0f)
        : std::clamp(safeDeAmt * 16.0f, 1.0f, 16.0f);
    deEssMaxRangeDb_ = rangeDb;
    deEssSplitBand_ = (active_.deEsserSplitBand != 0) || (rawDeRange <= 0.01f);
    deEssListen_ = (active_.deEsserListen != 0);
    // 4th-order sharp cascaded bandpass for surgical sibilant band isolation
    deEssSib1_.setBandPass(sampleRate_, deEssFreqHz_, deEssBandwidthQ_);
    deEssSib2_.setBandPass(sampleRate_, deEssFreqHz_, deEssBandwidthQ_);
    deEssBodyLP_.setLowPass(sampleRate_, std::min(3200.0f, deEssFreqHz_ * 0.55f), 0.70710678f);
    {
        const double s = static_cast<double>(sampleRate_);
        const double f = clampFiniteD(static_cast<double>(deEssFreqHz_), 20.0, s * 0.45, 6500.0);
        const double qd = clampFiniteD(static_cast<double>(deEssBandwidthQ_), 0.2, 16.0, 2.0);
        const double w0 = 2.0 * kPiD * f / s;
        deEssCosW_ = std::cos(w0);
        deEssAlphaBase_ = std::sin(w0) / (2.0 * qd);
    }
    deEssAtk_ = coeffFromMs(0.7f, sampleRate_);
    deEssRel_ = coeffFromMs(32.0f, sampleRate_);
    deEssBodyCoeff_ = coeffFromMs(8.0f, sampleRate_);

    // Lookahead Brickwall Limiter (Clipguard)
    limCeiling_ = dbToLin(clampFinite(active_.limiterCeilingDb, -12.0f, -0.05f, -0.5f));
    limAtkCoeff_ = coeffFromMs(0.32f, sampleRate_);
    limRelCoeff_ = coeffFromMs(clampFinite(active_.limiterReleaseMs, 15.0f, 500.0f, 60.0f), sampleRate_);

    // DeepFilterNet 3 strength
    nsStrength_ = clampFinite(active_.noiseStrength, 0.0f, 1.0f, 0.85f);
}

void ChannelDspChain::resetLimiterState() {
    limiterGain_ = 1.0f;
    std::memset(limDelayL_, 0, sizeof(limDelayL_));
    std::memset(limDelayR_, 0, sizeof(limDelayR_));
    limWriteIdx_ = 0;
    limSampleSeq_ = 0;
    limDeqHead_ = 0;
    limDeqTail_ = 0;
}

inline float ChannelDspChain::updateLimiterWindowPeak(float inPeak) {
    if (!isFiniteFloatBits(inPeak) || inPeak < 0.0f) inPeak = 0.0f;
    const uint64_t seq = limSampleSeq_++;
    const uint64_t win = static_cast<uint64_t>(limLookaheadSamples_);
    while (limDeqHead_ != limDeqTail_ && limDeqSeq_[limDeqHead_] + win < seq) {
        limDeqHead_ = (limDeqHead_ + 1) & (kLimRingSize - 1);
    }
    while (limDeqHead_ != limDeqTail_) {
        const int backIdx = (limDeqTail_ - 1) & (kLimRingSize - 1);
        if (limDeqVal_[backIdx] <= inPeak) {
            limDeqTail_ = backIdx;
        } else {
            break;
        }
    }
    limDeqSeq_[limDeqTail_] = seq;
    limDeqVal_[limDeqTail_] = inPeak;
    limDeqTail_ = (limDeqTail_ + 1) & (kLimRingSize - 1);
    return limDeqVal_[limDeqHead_];
}

DspTelemetrySnapshot ChannelDspChain::getTelemetry() const {
    DspTelemetrySnapshot s;
    s.gateGainDb = telGateGainDb_.load(std::memory_order_relaxed);
    s.compGainRedDb = telCompGrDb_.load(std::memory_order_relaxed);
    s.compInputDb = telCompInputDb_.load(std::memory_order_relaxed);
    s.deEsserGainRedDb = telDeEssGrDb_.load(std::memory_order_relaxed);
    s.limiterGainRedDb = telLimiterGrDb_.load(std::memory_order_relaxed);
    s.gateOpen = telGateOpen_.load(std::memory_order_relaxed);
    s.isClipping = telClipping_.load(std::memory_order_relaxed);
    return s;
}

int32_t ChannelDspChain::copySpectrumDb(float* outBinsDb, int32_t binCount) {
    if (!outBinsDb || binCount <= 0) return 0;
    // Keep RTA alive for ~60 audio blocks (600 ms) while FX Rack is open
    rtaActiveCountdown_.store(60, std::memory_order_relaxed);
    const int32_t n = std::min<int32_t>(binCount, BSS_SPECTRUM_BINS);
    for (int32_t i = 0; i < n; ++i) {
        outBinsDb[i] = rtaBinsDb_[i].load(std::memory_order_relaxed);
    }
    return n;
}

void ChannelDspChain::updateRtaSpectrum() {
    alignas(32) float re[kRtaFftSize];
    alignas(32) float im[kRtaFftSize]{};
    const int start = rtaWriteIdx_;
    // Split ring copy into 2 contiguous AVX2-vectorizable segments (zero bitmask per sample!)
    const int first = kRtaFftSize - start;
    for (int i = 0; i < first; ++i) {
        re[i] = rtaRing_[start + i] * rtaWindow_[i];
    }
    for (int i = 0; i < start; ++i) {
        re[first + i] = rtaRing_[i] * rtaWindow_[first + i];
    }
    radix2FftPrecomputed(re, im, kRtaFftSize, rtaBitRev_, rtaTwiddleR_, rtaTwiddleI_);

    // True Hann-window coherent gain calibration (0 dBFS sine -> 0 dBFS peak bin)
    constexpr float norm = 4.0f / static_cast<float>(kRtaFftSize);
    constexpr float norm2 = norm * norm;

    for (int b = 0; b < BSS_SPECTRUM_BINS; ++b) {
        const int k0 = rtaBinK0_[b];
        const int k1 = rtaBinK1_[b];
        float maxMag2 = 0.0f;
        for (int k = k0; k <= k1; ++k) {
            const float m2 = (re[k] * re[k] + im[k] * im[k]) * norm2;
            if (m2 > maxMag2) maxMag2 = m2;
        }
        const float db = std::clamp(3.01029996f * fastLog2(std::max(maxMag2, 1e-10f)), -90.0f, 0.0f);
        const float prev = rtaBinsDb_[b].load(std::memory_order_relaxed);
        const float smoothed = (db > prev) ? (0.18f * prev + 0.82f * db) : (0.78f * prev + 0.22f * db);
        rtaBinsDb_[b].store(smoothed, std::memory_order_relaxed);
    }
}

void ChannelDspChain::process(float* buf, size_t frames) {
    if (dirty_.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(paramsMutex_, std::try_to_lock);
        if (lk.owns_lock()) {
            active_ = params_;
            recalcFiltersLocked();
            dirty_.store(false, std::memory_order_release);
        }
    }

    const bool doRta = (rtaActiveCountdown_.load(std::memory_order_relaxed) > 0);
    if (doRta) {
        rtaActiveCountdown_.fetch_sub(1, std::memory_order_relaxed);
    }

    if (active_.masterBypass) {
        wasNsActive_ = false;
        wasCompActive_ = false;
        wasDeEssActive_ = false;
        if (wasLimiterActive_) {
            resetLimiterState();
            wasLimiterActive_ = false;
        }
        telGateGainDb_.store(0.0f, std::memory_order_relaxed);
        telCompGrDb_.store(0.0f, std::memory_order_relaxed);
        telCompInputDb_.store(-96.0f, std::memory_order_relaxed);
        telDeEssGrDb_.store(0.0f, std::memory_order_relaxed);
        telLimiterGrDb_.store(0.0f, std::memory_order_relaxed);
        telGateOpen_.store(true, std::memory_order_relaxed);
        telClipping_.store(false, std::memory_order_relaxed);
        if (doRta) {
            for (size_t i = 0; i < frames; ++i) {
                rtaRing_[rtaWriteIdx_] = 0.5f * (buf[i * 2] + buf[i * 2 + 1]);
                rtaWriteIdx_ = (rtaWriteIdx_ + 1) & (kRtaFftSize - 1);
            }
            if (++rtaBlockDecim_ >= 3) {
                rtaBlockDecim_ = 0;
                updateRtaSpectrum();
            }
        }
        return;
    }

    const bool doGain = active_.gainEnabled != 0;
    const bool doNS = active_.noiseSuppEnabled != 0;
    const bool doGate = active_.gateEnabled != 0;
    const bool doEq = active_.eqEnabled != 0;
    const bool doComp = active_.compEnabled != 0;
    const bool doDeEss = active_.deEsserEnabled != 0;
    const bool doLimiter = active_.limiterEnabled != 0;

    if (!doGain && !doNS && !doGate && !doEq && !doComp && !doDeEss && !doLimiter) {
        wasNsActive_ = false;
        wasCompActive_ = false;
        wasDeEssActive_ = false;
        if (wasLimiterActive_) {
            resetLimiterState();
            wasLimiterActive_ = false;
        }
        telGateGainDb_.store(0.0f, std::memory_order_relaxed);
        telCompGrDb_.store(0.0f, std::memory_order_relaxed);
        telCompInputDb_.store(-96.0f, std::memory_order_relaxed);
        telDeEssGrDb_.store(0.0f, std::memory_order_relaxed);
        telLimiterGrDb_.store(0.0f, std::memory_order_relaxed);
        telGateOpen_.store(true, std::memory_order_relaxed);
        telClipping_.store(false, std::memory_order_relaxed);
        if (doRta) {
            for (size_t i = 0; i < frames; ++i) {
                rtaRing_[rtaWriteIdx_] = 0.5f * (buf[i * 2] + buf[i * 2 + 1]);
                rtaWriteIdx_ = (rtaWriteIdx_ + 1) & (kRtaFftSize - 1);
            }
            if (++rtaBlockDecim_ >= 3) {
                rtaBlockDecim_ = 0;
                updateRtaSpectrum();
            }
        }
        return;
    }

    // Sanitize upstream NaN/Inf ONCE per block with 8-wide AVX2 (eliminates 96+ branches/sample!)
    sanitizeBlockAvx2(buf, frames * 2);

    // Load precomputed block constants
    const float gainMulL = doGain ? (inputGainLin_ * panL_) : 1.0f;
    const float gainMulR = doGain ? (inputGainLin_ * panR_) : 1.0f;
    const float gateThreshLin = gateThreshLin_;
    const float gateCloseThreshLin = gateCloseThreshLin_;
    const float gateFloorLin = gateFloorLin_;
    const float gateAtkCoeff = gateAtkCoeff_;
    const float gateRelCoeff = gateRelCoeff_;
    const int gateHoldMax = gateHoldMax_;
    const float gateEnvCoeff = gateEnvCoeff_;

    const float compThresh = compThresh_;
    const float compSlope = compSlope_;
    const float compKnee = compKnee_;
    const float compHalfKnee = compHalfKnee_;
    const float compInvTwoKnee = (compKnee > 0.01f) ? (1.0f / (2.0f * compKnee)) : 0.0f;
    const float compAtkCoeff = compAtkCoeff_;
    const float compRelCoeff = compRelCoeff_;
    const float compFastRelCoeff = compFastRelCoeff_;
    const float compRmsCoeff = compRmsCoeff_;
    const float compMakeupLin = compMakeupLin_;
    const float compMix = compMix_;
    const int compLa = compLookaheadSamples_;
    const bool compUseScHpf = compUseScHpf_;

    const float deEssThreshLin = deEssThreshLin_;
    const float deEssMaxRangeDb = deEssMaxRangeDb_;
    const float deEssAtk = deEssAtk_;
    const float deEssRel = deEssRel_;
    const float deEssBodyCoeff = deEssBodyCoeff_;
    const bool deEssSplitBand = deEssSplitBand_;
    const bool deEssListen = deEssListen_;

    const float limCeiling = limCeiling_;
    const float limAtkCoeff = limAtkCoeff_;
    const float limRelCoeff = limRelCoeff_;
    const int limLa = limLookaheadSamples_;
    const float nsStrength = nsStrength_;

    if (doComp && !wasCompActive_) {
        std::memset(compDelayL_, 0, sizeof(compDelayL_));
        std::memset(compDelayR_, 0, sizeof(compDelayR_));
        compDelayWriteIdx_ = 0;
        compRmsSq_ = 0.0f;
        compGrSmoothDb_ = 0.0f;
        compScHpf_.reset();
        wasCompActive_ = true;
    } else if (!doComp && wasCompActive_) {
        compGrSmoothDb_ = 0.0f;
        wasCompActive_ = false;
    }
    if (doDeEss && !wasDeEssActive_) {
        deEssSib1_.reset();
        deEssSib2_.reset();
        deEssBodyLP_.reset();
        deEssDynFilter_.reset();
        deEssDynFilter_.setBypass();
        deEssSibEnv_ = 0.0f;
        deEssBodyEnv_ = 0.0f;
        deEssGrDb_ = 0.0f;
        deEssLastFilterDb_ = 0.0f;
        deEssUpdateCounter_ = 0;
        wasDeEssActive_ = true;
    } else if (!doDeEss && wasDeEssActive_) {
        deEssGrDb_ = 0.0f;
        deEssLastFilterDb_ = 0.0f;
        deEssDynFilter_.setBypass();
        deEssDynFilter_.reset();
        wasDeEssActive_ = false;
    }
    if (doLimiter && !wasLimiterActive_) {
        resetLimiterState();
        wasLimiterActive_ = true;
    } else if (!doLimiter && wasLimiterActive_) {
        resetLimiterState();
        wasLimiterActive_ = false;
    }

    float worstCompGr = 0.0f;
    float peakCompInDb = -96.0f;
    float worstDeEssGr = 0.0f;
    float worstLimGr = 0.0f;
    bool clipped = false;

    const bool preferMono = preferMonoVoice_.load(std::memory_order_relaxed);

    // Pre-pass: 1. Input Gain / Mono / Pan  +  2a. 4th-order Rumble HPF  +  2b. DeepFilterNet 3 Neural Voice Denoiser
    if (doGain || doNS) {
        const bool doHpf = doNS && (active_.highPassHz > 20.5f);
        if (doGain || doHpf) {
            bool preMono = preferMono && (!doGain || std::fabs(active_.pan) < 0.001f);
            if (preMono && !(doGain && active_.monoDownmix)) {
                for (size_t i = 0; i < frames; ++i) {
                    if (buf[i * 2] != buf[i * 2 + 1]) {
                        preMono = false;
                        break;
                    }
                }
            }
            if (preMono) {
                for (size_t i = 0; i < frames; ++i) {
                    float m = (doGain && active_.monoDownmix)
                        ? 0.5f * (buf[i * 2] + buf[i * 2 + 1])
                        : buf[i * 2];
                    if (doGain) m *= gainMulL;
                    if (doHpf) {
                        hpf1_.processMono(m);
                        hpf2_.processMono(m);
                    }
                    buf[i * 2] = m;
                    buf[i * 2 + 1] = m;
                }
                if (doHpf) {
                    hpf1_.syncRightFromLeft();
                    hpf2_.syncRightFromLeft();
                }
            } else {
                for (size_t i = 0; i < frames; ++i) {
                    float l = buf[i * 2];
                    float r = buf[i * 2 + 1];
                    if (doGain) {
                        if (active_.monoDownmix) {
                            const float m = 0.5f * (l + r);
                            l = m;
                            r = m;
                        }
                        l *= gainMulL;
                        r *= gainMulR;
                    }
                    if (doHpf) {
                        hpf1_.processStereo(l, r);
                        hpf2_.processStereo(l, r);
                    }
                    buf[i * 2] = l;
                    buf[i * 2 + 1] = r;
                }
            }
        }
        if (doNS && nsStrength > 0.01f) {
            if (!wasNsActive_) {
                neuralDenoiser_.reset();
                wasNsActive_ = true;
            }
            neuralDenoiser_.process(buf, frames, nsStrength);
        } else {
            wasNsActive_ = false;
        }
    } else {
        wasNsActive_ = false;
    }

    // Fast exit if only Input Gain and/or Neural Denoiser are active
    if (!doGate && !doEq && !doComp && !doDeEss && !doLimiter) {
        for (size_t i = 0; i < frames; ++i) {
            const float l = buf[i * 2];
            const float r = buf[i * 2 + 1];
            if (std::fabs(l) >= 0.995f || std::fabs(r) >= 0.995f) clipped = true;
            if (doRta) {
                rtaRing_[rtaWriteIdx_] = 0.5f * (l + r);
                rtaWriteIdx_ = (rtaWriteIdx_ + 1) & (kRtaFftSize - 1);
            }
        }
        if (doRta && ++rtaBlockDecim_ >= 3) {
            rtaBlockDecim_ = 0;
            updateRtaSpectrum();
        }
        telGateGainDb_.store(0.0f, std::memory_order_relaxed);
        telGateOpen_.store(true, std::memory_order_relaxed);
        telCompGrDb_.store(0.0f, std::memory_order_relaxed);
        telCompInputDb_.store(-96.0f, std::memory_order_relaxed);
        telDeEssGrDb_.store(0.0f, std::memory_order_relaxed);
        telLimiterGrDb_.store(0.0f, std::memory_order_relaxed);
        telClipping_.store(clipped, std::memory_order_relaxed);
        return;
    }

    // Flatten active EQ stages (including 24dB/oct dual stages) into a contiguous pointer array
    BiquadFilter* eqStages[BSS_MAX_EQ_BANDS * 2];
    int eqStageCount = 0;
    if (doEq) {
        for (int b = 0; b < BSS_MAX_EQ_BANDS; ++b) {
            if (eqBandActive_[b]) {
                eqStages[eqStageCount++] = &eqFilters_[b];
                if (eqBandDualStage_[b]) {
                    eqStages[eqStageCount++] = &eqFiltersStage2_[b];
                }
            }
        }
    }

    // Mono-Smart Pro DSP fast path: when L == R (USB mics, centered XLR after denoiser, mono downmix),
    // run Gate + 4-Wide AVX2 64-bit EQ + Split-Band De-Esser + Broadcast Compressor + Limiter ONCE per sample!
    bool mainMono = preferMono && (!doGain || std::fabs(active_.pan) < 0.001f);
    if (mainMono) {
        for (size_t i = 0; i < frames; ++i) {
            if (buf[i * 2] != buf[i * 2 + 1]) {
                mainMono = false;
                break;
            }
        }
    }

    // Gigathink Invention #2: L1-Resident Tiled SoA Stage-Decoupled DSP Micro-Pipeline (zero heap allocs!)
    constexpr size_t kTile = 512;
    alignas(32) float tileL[kTile];
    alignas(32) float tileR[kTile];
    alignas(32) float auxL1[kTile];
    alignas(32) float auxR1[kTile];
    alignas(32) float auxL2[kTile];
    alignas(32) float auxR2[kTile];

    if (mainMono) {
        for (size_t base = 0; base < frames; base += kTile) {
            const size_t n = std::min(kTile, frames - base);
            float* io = buf + base * 2;
            for (size_t i = 0; i < n; ++i) {
                tileL[i] = io[i * 2];
            }

            // Stage 3: Noise Gate (tight branch-free per-stage loop)
            if (doGate) {
                float env = gateEnv_;
                float gain = gateGain_;
                int hold = gateHoldSamples_;
                const float oneMinusEnv = 1.0f - gateEnvCoeff;
                for (size_t i = 0; i < n; ++i) {
                    const float peak = std::fabs(tileL[i]);
                    env = gateEnvCoeff * env + oneMinusEnv * peak;
                    bool open = (hold > 0);
                    if (env >= gateThreshLin) {
                        open = true;
                        hold = gateHoldMax;
                    } else if (env >= gateCloseThreshLin && hold > 0) {
                        hold = gateHoldMax;
                    } else if (hold > 0) {
                        --hold;
                    }
                    const float target = open ? 1.0f : gateFloorLin;
                    const float c = (target > gain) ? gateAtkCoeff : gateRelCoeff;
                    gain = c * gain + (1.0f - c) * target;
                    tileL[i] *= gain;
                }
                gateEnv_ = env;
                gateGain_ = gain;
                gateHoldSamples_ = hold;
            } else {
                gateGain_ = 1.0f;
            }

            // Stage 4: Pro 8-Band 64-bit Parametric EQ (4-Wide AVX2 Diagonal-Wavefront Cascade!)
            int s = 0;
            for (; s + 4 <= eqStageCount; s += 4) {
                processBiquadWavefront4Mono(eqStages[s], eqStages[s + 1], eqStages[s + 2], eqStages[s + 3], tileL, n);
            }
            for (; s < eqStageCount; ++s) {
                BiquadFilter* f = eqStages[s];
                double z1 = f->z1L, z2 = f->z2L;
                const double b0 = f->b0, b1 = f->b1, b2 = f->b2, a1 = f->a1, a2 = f->a2;
                for (size_t i = 0; i < n; ++i) {
                    const double x = static_cast<double>(tileL[i]);
                    const double y = b0 * x + z1;
                    z1 = b1 * x - a1 * y + z2;
                    z2 = b2 * x - a2 * y;
                    tileL[i] = static_cast<float>(y);
                }
                f->z1L = z1; f->z2L = z2;
                f->sanitizeState();
            }

            // Demand-driven RTA spectrum feed (post-EQ)
            if (doRta) {
                int w = rtaWriteIdx_;
                for (size_t i = 0; i < n; ++i) {
                    rtaRing_[w] = tileL[i];
                    w = (w + 1) & (kRtaFftSize - 1);
                }
                rtaWriteIdx_ = w;
            }

            // Stage 5: Pro Relative-Sibilance Split-Band De-Esser (3-Way Parallel AVX2 Sidechain + Zero-Transcendental Dynamic EQ!)
            if (doDeEss) {
                // Parallel 3-biquad sidechain in ONE __m256d: [0]=Sib1(x[i]), [1]=Sib2(ySib1[i-1]), [2]=BodyLP(x[i]), [3]=0
                if (n >= 2) {
                    const double x0 = static_cast<double>(tileL[0]);
                    double ySib1_0 = deEssSib1_.b0 * x0 + deEssSib1_.z1L;
                    deEssSib1_.z1L = deEssSib1_.b1 * x0 - deEssSib1_.a1 * ySib1_0 + deEssSib1_.z2L;
                    deEssSib1_.z2L = deEssSib1_.b2 * x0 - deEssSib1_.a2 * ySib1_0;

                    double yBody_0 = deEssBodyLP_.b0 * x0 + deEssBodyLP_.z1L;
                    deEssBodyLP_.z1L = deEssBodyLP_.b1 * x0 - deEssBodyLP_.a1 * yBody_0 + deEssBodyLP_.z2L;
                    deEssBodyLP_.z2L = deEssBodyLP_.b2 * x0 - deEssBodyLP_.a2 * yBody_0;
                    auxL2[0] = static_cast<float>(yBody_0);

                    const __m256d vb0 = _mm256_set_pd(0.0, deEssBodyLP_.b0, deEssSib2_.b0, deEssSib1_.b0);
                    const __m256d vb1 = _mm256_set_pd(0.0, deEssBodyLP_.b1, deEssSib2_.b1, deEssSib1_.b1);
                    const __m256d vb2 = _mm256_set_pd(0.0, deEssBodyLP_.b2, deEssSib2_.b2, deEssSib1_.b2);
                    const __m256d va1 = _mm256_set_pd(0.0, deEssBodyLP_.a1, deEssSib2_.a1, deEssSib1_.a1);
                    const __m256d va2 = _mm256_set_pd(0.0, deEssBodyLP_.a2, deEssSib2_.a2, deEssSib1_.a2);
                    __m256d vz1 = _mm256_set_pd(0.0, deEssBodyLP_.z1L, deEssSib2_.z1L, deEssSib1_.z1L);
                    __m256d vz2 = _mm256_set_pd(0.0, deEssBodyLP_.z2L, deEssSib2_.z2L, deEssSib1_.z2L);
                    double prevSib1 = ySib1_0;

                    for (size_t i = 1; i < n; ++i) {
                        const double xi = static_cast<double>(tileL[i]);
                        const __m256d vx = _mm256_set_pd(0.0, xi, prevSib1, xi);
                        const __m256d vOut = _mm256_fmadd_pd(vb0, vx, vz1);
                        vz1 = _mm256_fmadd_pd(vb1, vx, _mm256_fnmadd_pd(va1, vOut, vz2));
                        vz2 = _mm256_fnmadd_pd(va2, vOut, _mm256_mul_pd(vb2, vx));
                        const __m128d lo = _mm256_castpd256_pd128(vOut);
                        const __m128d hi = _mm256_extractf128_pd(vOut, 1);
                        prevSib1 = _mm_cvtsd_f64(lo);
                        auxL1[i - 1] = static_cast<float>(_mm_cvtsd_f64(_mm_unpackhi_pd(lo, lo)));
                        auxL2[i] = static_cast<float>(_mm_cvtsd_f64(hi));
                    }
                    alignas(32) double z1A[4], z2A[4];
                    _mm256_store_pd(z1A, vz1);
                    _mm256_store_pd(z2A, vz2);
                    deEssSib1_.z1L = z1A[0]; deEssSib1_.z2L = z2A[0];
                    deEssSib2_.z1L = z1A[1]; deEssSib2_.z2L = z2A[1];
                    deEssBodyLP_.z1L = z1A[2]; deEssBodyLP_.z2L = z2A[2];

                    double ySib2Last = deEssSib2_.b0 * prevSib1 + deEssSib2_.z1L;
                    deEssSib2_.z1L = deEssSib2_.b1 * prevSib1 - deEssSib2_.a1 * ySib2Last + deEssSib2_.z2L;
                    deEssSib2_.z2L = deEssSib2_.b2 * prevSib1 - deEssSib2_.a2 * ySib2Last;
                    auxL1[n - 1] = static_cast<float>(ySib2Last);
                } else {
                    for (size_t i = 0; i < n; ++i) {
                        float sb = tileL[i]; deEssSib1_.processMono(sb); deEssSib2_.processMono(sb); auxL1[i] = sb;
                        float bd = tileL[i]; deEssBodyLP_.processMono(bd); auxL2[i] = bd;
                    }
                }
                deEssSib1_.sanitizeState(); deEssSib2_.sanitizeState(); deEssBodyLP_.sanitizeState();

                if (deEssListen) {
                    for (size_t i = 0; i < n; ++i) tileL[i] = auxL1[i] * 1.4f;
                } else {
                    float sibEnv = deEssSibEnv_;
                    float bodyEnv = deEssBodyEnv_;
                    float grDb = deEssGrDb_;
                    float lastFiltDb = deEssLastFilterDb_;
                    int updCnt = deEssUpdateCounter_;
                    const float oneMinusBody = 1.0f - deEssBodyCoeff;
                    for (size_t i = 0; i < n; ++i) {
                        const float sibPeak = std::fabs(auxL1[i]);
                        const float bodyPeak = std::fabs(auxL2[i]);
                        const float scC = (sibPeak > sibEnv) ? deEssAtk : deEssRel;
                        sibEnv = scC * sibEnv + (1.0f - scC) * sibPeak;
                        bodyEnv = deEssBodyCoeff * bodyEnv + oneMinusBody * bodyPeak;

                        const float effThresh = std::max(deEssThreshLin, bodyEnv * 0.22f);
                        float targetGrDb = 0.0f;
                        if (sibEnv > effThresh) {
                            const float overDb = fastLinToDb(sibEnv / std::max(effThresh, kMinLinear));
                            targetGrDb = -std::min(overDb * 0.78f, deEssMaxRangeDb);
                        }
                        const float grC = (targetGrDb < grDb) ? deEssAtk : deEssRel;
                        grDb = grC * grDb + (1.0f - grC) * targetGrDb;
                        if (grDb < worstDeEssGr) worstDeEssGr = grDb;

                        if (deEssSplitBand) {
                            if ((++updCnt & 15) == 0) {
                                if (std::fabs(grDb - lastFiltDb) > 0.08f) {
                                    if (grDb > -0.05f) {
                                        deEssDynFilter_.setBypass();
                                        deEssDynFilter_.reset();
                                        lastFiltDb = 0.0f;
                                    } else {
                                        setPeakingFastCached(deEssDynFilter_, deEssCosW_, deEssAlphaBase_, grDb);
                                        lastFiltDb = grDb;
                                    }
                                }
                            }
                            if (lastFiltDb < -0.05f) {
                                deEssDynFilter_.processMono(tileL[i]);
                            }
                        } else if (grDb < -0.05f) {
                            tileL[i] *= fastDbToLin(grDb);
                        }
                    }
                    deEssSibEnv_ = sibEnv;
                    deEssBodyEnv_ = bodyEnv;
                    deEssGrDb_ = grDb;
                    deEssLastFilterDb_ = lastFiltDb;
                    deEssUpdateCounter_ = updCnt;
                    deEssDynFilter_.sanitizeState();
                }
            } else {
                deEssGrDb_ = 0.0f;
            }

            // Stage 6: Pro Broadcast Compressor (tight decoupled SC HPF + envelope + lookahead!)
            if (doComp) {
                const float* scSrc = tileL;
                if (compUseScHpf) {
                    double z1 = compScHpf_.z1L, z2 = compScHpf_.z2L;
                    const double b0 = compScHpf_.b0, b1 = compScHpf_.b1, b2 = compScHpf_.b2, a1 = compScHpf_.a1, a2 = compScHpf_.a2;
                    for (size_t i = 0; i < n; ++i) {
                        const double x = static_cast<double>(tileL[i]);
                        const double y = b0 * x + z1;
                        z1 = b1 * x - a1 * y + z2;
                        z2 = b2 * x - a2 * y;
                        auxL1[i] = static_cast<float>(y);
                    }
                    compScHpf_.z1L = z1; compScHpf_.z2L = z2;
                    compScHpf_.sanitizeState();
                    scSrc = auxL1;
                }

                float rmsSq = compRmsSq_;
                float grSmooth = compGrSmoothDb_;
                int wIdx = compDelayWriteIdx_;
                const float oneMinusRms = 1.0f - compRmsCoeff;
                const float dryWeight = 1.0f - compMix;
                for (size_t i = 0; i < n; ++i) {
                    const float sc = scSrc[i];
                    const float scPeak = std::fabs(sc);
                    rmsSq = compRmsCoeff * rmsSq + oneMinusRms * (sc * sc);
                    const float detLin = 0.70f * std::sqrt(std::max(rmsSq, 1e-12f)) + 0.30f * scPeak;
                    const float inDb = fastLinToDb(detLin);
                    if (inDb > peakCompInDb) peakCompInDb = inDb;

                    float desiredGrDb = 0.0f;
                    const float over = inDb - compThresh;
                    if (compKnee > 0.01f && over > -compHalfKnee && over < compHalfKnee) {
                        const float x = over + compHalfKnee;
                        desiredGrDb = -compSlope * (x * x) * compInvTwoKnee;
                    } else if (over >= compHalfKnee) {
                        desiredGrDb = -compSlope * over;
                    }

                    const float relCoeff = (grSmooth < -6.0f && desiredGrDb > grSmooth + 3.0f) ? compFastRelCoeff : compRelCoeff;
                    const float c = (desiredGrDb < grSmooth) ? compAtkCoeff : relCoeff;
                    grSmooth = c * grSmooth + (1.0f - c) * desiredGrDb;
                    if (grSmooth < worstCompGr) worstCompGr = grSmooth;

                    float dryM = tileL[i];
                    if (compLa > 0) {
                        compDelayL_[wIdx] = dryM;
                        compDelayR_[wIdx] = dryM;
                        const int rIdx = (wIdx + kMaxLookaheadSamples - compLa) & (kMaxLookaheadSamples - 1);
                        dryM = compDelayL_[rIdx];
                        wIdx = (wIdx + 1) & (kMaxLookaheadSamples - 1);
                    }
                    const float g = (grSmooth < -0.001f ? fastDbToLin(grSmooth) : 1.0f) * compMakeupLin;
                    tileL[i] = dryM * (dryWeight + g * compMix);
                }
                compRmsSq_ = rmsSq;
                compGrSmoothDb_ = grSmooth;
                compDelayWriteIdx_ = wIdx;
            } else {
                compGrSmoothDb_ = 0.0f;
            }

            // Stage 7: True 1.5 ms Lookahead Brickwall Limiter (Clipguard)
            if (doLimiter) {
                float lg = limiterGain_;
                int wIdx = limWriteIdx_;
                for (size_t i = 0; i < n; ++i) {
                    const float m = tileL[i];
                    limDelayL_[wIdx] = m;
                    limDelayR_[wIdx] = m;
                    const int rIdx = (wIdx + kLimRingSize - limLa) & (kLimRingSize - 1);
                    const float dM = limDelayL_[rIdx];
                    wIdx = (wIdx + 1) & (kLimRingSize - 1);

                    const float windowPeak = updateLimiterWindowPeak(std::fabs(m));
                    const float desiredGain = (windowPeak > limCeiling) ? (limCeiling / windowPeak) : 1.0f;
                    const float lc = (desiredGain < lg) ? limAtkCoeff : limRelCoeff;
                    lg = lc * lg + (1.0f - lc) * desiredGain;

                    tileL[i] = softCeilingGuard(dM * lg, limCeiling);
                    if (lg < 0.999f) {
                        const float lgr = fastLinToDb(lg);
                        if (lgr < worstLimGr) worstLimGr = lgr;
                    }
                }
                limiterGain_ = lg;
                limWriteIdx_ = wIdx;
            } else {
                limiterGain_ = 1.0f;
            }

            // Re-interleave L -> [L, L] + clip check
            for (size_t i = 0; i < n; ++i) {
                const float m = tileL[i];
                if (std::fabs(m) >= 0.995f) clipped = true;
                io[i * 2] = m;
                io[i * 2 + 1] = m;
            }
        }

        // Keep Right biquad states synced so any future stereo transition (e.g. panning) is click-free
        for (int s = 0; s < eqStageCount; ++s) eqStages[s]->syncRightFromLeft();
        if (doDeEss) {
            deEssSib1_.syncRightFromLeft();
            deEssSib2_.syncRightFromLeft();
            deEssBodyLP_.syncRightFromLeft();
            deEssDynFilter_.syncRightFromLeft();
        }
        if (doComp && compUseScHpf) {
            compScHpf_.syncRightFromLeft();
        }
    } else {
        for (size_t base = 0; base < frames; base += kTile) {
            const size_t n = std::min(kTile, frames - base);
            float* io = buf + base * 2;
            for (size_t i = 0; i < n; ++i) {
                tileL[i] = io[i * 2];
                tileR[i] = io[i * 2 + 1];
            }

            // Stage 3: Noise Gate (Stereo)
            if (doGate) {
                float env = gateEnv_;
                float gain = gateGain_;
                int hold = gateHoldSamples_;
                const float oneMinusEnv = 1.0f - gateEnvCoeff;
                for (size_t i = 0; i < n; ++i) {
                    const float peak = std::max(std::fabs(tileL[i]), std::fabs(tileR[i]));
                    env = gateEnvCoeff * env + oneMinusEnv * peak;
                    bool open = (hold > 0);
                    if (env >= gateThreshLin) {
                        open = true;
                        hold = gateHoldMax;
                    } else if (env >= gateCloseThreshLin && hold > 0) {
                        hold = gateHoldMax;
                    } else if (hold > 0) {
                        --hold;
                    }
                    const float target = open ? 1.0f : gateFloorLin;
                    const float c = (target > gain) ? gateAtkCoeff : gateRelCoeff;
                    gain = c * gain + (1.0f - c) * target;
                    tileL[i] *= gain;
                    tileR[i] *= gain;
                }
                gateEnv_ = env;
                gateGain_ = gain;
                gateHoldSamples_ = hold;
            } else {
                gateGain_ = 1.0f;
            }

            // Stage 4: Pro 8-Band 64-bit Parametric EQ (4-Wide AVX2 2-Stage Stereo Wavefront Cascade!)
            int s = 0;
            for (; s + 2 <= eqStageCount; s += 2) {
                processBiquadWavefront2Stereo(eqStages[s], eqStages[s + 1], tileL, tileR, n);
            }
            if (s < eqStageCount) {
                processBiquad1Stereo(eqStages[s], tileL, tileR, n);
            }

            // Demand-driven RTA spectrum feed (post-EQ)
            if (doRta) {
                int w = rtaWriteIdx_;
                for (size_t i = 0; i < n; ++i) {
                    rtaRing_[w] = 0.5f * (tileL[i] + tileR[i]);
                    w = (w + 1) & (kRtaFftSize - 1);
                }
                rtaWriteIdx_ = w;
            }

            // Stage 5: Pro Relative-Sibilance Split-Band De-Esser (AVX2 2-Stage Wavefront Sib + SSE2 Body + Zero-Transcendental EQ!)
            if (doDeEss) {
                std::memcpy(auxL1, tileL, n * sizeof(float));
                std::memcpy(auxR1, tileR, n * sizeof(float));
                processBiquadWavefront2Stereo(&deEssSib1_, &deEssSib2_, auxL1, auxR1, n);

                if (deEssListen) {
                    for (size_t i = 0; i < n; ++i) {
                        tileL[i] = auxL1[i] * 1.4f;
                        tileR[i] = auxR1[i] * 1.4f;
                    }
                } else {
                    std::memcpy(auxL2, tileL, n * sizeof(float));
                    std::memcpy(auxR2, tileR, n * sizeof(float));
                    processBiquad1Stereo(&deEssBodyLP_, auxL2, auxR2, n);

                    float sibEnv = deEssSibEnv_;
                    float bodyEnv = deEssBodyEnv_;
                    float grDb = deEssGrDb_;
                    float lastFiltDb = deEssLastFilterDb_;
                    int updCnt = deEssUpdateCounter_;
                    const float oneMinusBody = 1.0f - deEssBodyCoeff;
                    for (size_t i = 0; i < n; ++i) {
                        const float sibPeak = std::max(std::fabs(auxL1[i]), std::fabs(auxR1[i]));
                        const float bodyPeak = std::max(std::fabs(auxL2[i]), std::fabs(auxR2[i]));
                        const float scC = (sibPeak > sibEnv) ? deEssAtk : deEssRel;
                        sibEnv = scC * sibEnv + (1.0f - scC) * sibPeak;
                        bodyEnv = deEssBodyCoeff * bodyEnv + oneMinusBody * bodyPeak;

                        const float effThresh = std::max(deEssThreshLin, bodyEnv * 0.22f);
                        float targetGrDb = 0.0f;
                        if (sibEnv > effThresh) {
                            const float overDb = fastLinToDb(sibEnv / std::max(effThresh, kMinLinear));
                            targetGrDb = -std::min(overDb * 0.78f, deEssMaxRangeDb);
                        }
                        const float grC = (targetGrDb < grDb) ? deEssAtk : deEssRel;
                        grDb = grC * grDb + (1.0f - grC) * targetGrDb;
                        if (grDb < worstDeEssGr) worstDeEssGr = grDb;

                        if (deEssSplitBand) {
                            if ((++updCnt & 15) == 0) {
                                if (std::fabs(grDb - lastFiltDb) > 0.08f) {
                                    if (grDb > -0.05f) {
                                        deEssDynFilter_.setBypass();
                                        deEssDynFilter_.reset();
                                        lastFiltDb = 0.0f;
                                    } else {
                                        setPeakingFastCached(deEssDynFilter_, deEssCosW_, deEssAlphaBase_, grDb);
                                        lastFiltDb = grDb;
                                    }
                                }
                            }
                            if (lastFiltDb < -0.05f) {
                                deEssDynFilter_.processStereo(tileL[i], tileR[i]);
                            }
                        } else if (grDb < -0.05f) {
                            const float g = fastDbToLin(grDb);
                            tileL[i] *= g;
                            tileR[i] *= g;
                        }
                    }
                    deEssSibEnv_ = sibEnv;
                    deEssBodyEnv_ = bodyEnv;
                    deEssGrDb_ = grDb;
                    deEssLastFilterDb_ = lastFiltDb;
                    deEssUpdateCounter_ = updCnt;
                    deEssDynFilter_.sanitizeState();
                }
            } else {
                deEssGrDb_ = 0.0f;
            }

            // Stage 6: Pro Broadcast Compressor (Stereo)
            if (doComp) {
                const float* scSrcL = tileL;
                const float* scSrcR = tileR;
                if (compUseScHpf) {
                    std::memcpy(auxL1, tileL, n * sizeof(float));
                    std::memcpy(auxR1, tileR, n * sizeof(float));
                    processBiquad1Stereo(&compScHpf_, auxL1, auxR1, n);
                    scSrcL = auxL1;
                    scSrcR = auxR1;
                }

                float rmsSq = compRmsSq_;
                float grSmooth = compGrSmoothDb_;
                int wIdx = compDelayWriteIdx_;
                const float oneMinusRms = 1.0f - compRmsCoeff;
                const float dryWeight = 1.0f - compMix;
                for (size_t i = 0; i < n; ++i) {
                    const float scL = scSrcL[i], scR = scSrcR[i];
                    const float scPeak = std::max(std::fabs(scL), std::fabs(scR));
                    const float scEnergy = 0.5f * (scL * scL + scR * scR);
                    rmsSq = compRmsCoeff * rmsSq + oneMinusRms * scEnergy;
                    const float detLin = 0.70f * std::sqrt(std::max(rmsSq, 1e-12f)) + 0.30f * scPeak;
                    const float inDb = fastLinToDb(detLin);
                    if (inDb > peakCompInDb) peakCompInDb = inDb;

                    float desiredGrDb = 0.0f;
                    const float over = inDb - compThresh;
                    if (compKnee > 0.01f && over > -compHalfKnee && over < compHalfKnee) {
                        const float x = over + compHalfKnee;
                        desiredGrDb = -compSlope * (x * x) * compInvTwoKnee;
                    } else if (over >= compHalfKnee) {
                        desiredGrDb = -compSlope * over;
                    }

                    const float relCoeff = (grSmooth < -6.0f && desiredGrDb > grSmooth + 3.0f) ? compFastRelCoeff : compRelCoeff;
                    const float c = (desiredGrDb < grSmooth) ? compAtkCoeff : relCoeff;
                    grSmooth = c * grSmooth + (1.0f - c) * desiredGrDb;
                    if (grSmooth < worstCompGr) worstCompGr = grSmooth;

                    float dryL = tileL[i], dryR = tileR[i];
                    if (compLa > 0) {
                        compDelayL_[wIdx] = dryL;
                        compDelayR_[wIdx] = dryR;
                        const int rIdx = (wIdx + kMaxLookaheadSamples - compLa) & (kMaxLookaheadSamples - 1);
                        dryL = compDelayL_[rIdx];
                        dryR = compDelayR_[rIdx];
                        wIdx = (wIdx + 1) & (kMaxLookaheadSamples - 1);
                    }
                    const float g = (grSmooth < -0.001f ? fastDbToLin(grSmooth) : 1.0f) * compMakeupLin;
                    const float eff = dryWeight + g * compMix;
                    tileL[i] = dryL * eff;
                    tileR[i] = dryR * eff;
                }
                compRmsSq_ = rmsSq;
                compGrSmoothDb_ = grSmooth;
                compDelayWriteIdx_ = wIdx;
            } else {
                compGrSmoothDb_ = 0.0f;
            }

            // Stage 7: True 1.5 ms Lookahead Brickwall Limiter (Clipguard)
            if (doLimiter) {
                float lg = limiterGain_;
                int wIdx = limWriteIdx_;
                for (size_t i = 0; i < n; ++i) {
                    const float l = tileL[i], r = tileR[i];
                    limDelayL_[wIdx] = l;
                    limDelayR_[wIdx] = r;
                    const int rIdx = (wIdx + kLimRingSize - limLa) & (kLimRingSize - 1);
                    const float dL = limDelayL_[rIdx];
                    const float dR = limDelayR_[rIdx];
                    wIdx = (wIdx + 1) & (kLimRingSize - 1);

                    const float windowPeak = updateLimiterWindowPeak(std::max(std::fabs(l), std::fabs(r)));
                    const float desiredGain = (windowPeak > limCeiling) ? (limCeiling / windowPeak) : 1.0f;
                    const float lc = (desiredGain < lg) ? limAtkCoeff : limRelCoeff;
                    lg = lc * lg + (1.0f - lc) * desiredGain;

                    tileL[i] = softCeilingGuard(dL * lg, limCeiling);
                    tileR[i] = softCeilingGuard(dR * lg, limCeiling);
                    if (lg < 0.999f) {
                        const float lgr = fastLinToDb(lg);
                        if (lgr < worstLimGr) worstLimGr = lgr;
                    }
                }
                limiterGain_ = lg;
                limWriteIdx_ = wIdx;
            } else {
                limiterGain_ = 1.0f;
            }

            // Re-interleave + clip check
            for (size_t i = 0; i < n; ++i) {
                const float l = tileL[i], r = tileR[i];
                if (std::fabs(l) >= 0.995f || std::fabs(r) >= 0.995f) clipped = true;
                io[i * 2] = l;
                io[i * 2 + 1] = r;
            }
        }
    }

    if (doRta && ++rtaBlockDecim_ >= 3) {
        rtaBlockDecim_ = 0;
        updateRtaSpectrum();
    }

    telGateGainDb_.store(doGate ? linToDb(gateGain_) : 0.0f, std::memory_order_relaxed);
    telGateOpen_.store(!doGate || gateGain_ > 0.5f, std::memory_order_relaxed);
    telCompGrDb_.store(worstCompGr, std::memory_order_relaxed);
    telCompInputDb_.store(peakCompInDb, std::memory_order_relaxed);
    telDeEssGrDb_.store(worstDeEssGr, std::memory_order_relaxed);
    telLimiterGrDb_.store(worstLimGr, std::memory_order_relaxed);
    telClipping_.store(clipped, std::memory_order_relaxed);
}

} // namespace bss
