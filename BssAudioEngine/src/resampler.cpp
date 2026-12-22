#include "resampler.h"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <immintrin.h>

namespace bss {

namespace {
inline bool isFiniteDoubleBits(double v) {
    uint64_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
}

inline double clampFiniteDouble(double v, double lo, double hi, double fallback) {
    if (!isFiniteDoubleBits(v)) return fallback;
    return std::clamp(v, lo, hi);
}

inline float hermite4(float y0, float y1, float y2, float y3, float t) {
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}
} // namespace

void StereoResampler::reset(double srcRate, double dstRate) {
    srcRate_ = (isFiniteDoubleBits(srcRate) && srcRate > 100.0) ? srcRate : 48000.0;
    dstRate_ = (isFiniteDoubleBits(dstRate) && dstRate > 100.0) ? dstRate : 48000.0;
    ratio_ = clampFiniteDouble(srcRate_ / dstRate_, 0.05, 20.0, 1.0);
    bypass_ = std::fabs(ratio_ - 1.0) < 1e-6;
    fracPos_ = 1.0;
    std::memset(histL_, 0, sizeof(histL_));
    std::memset(histR_, 0, sizeof(histR_));
    hasHistory_ = false;
}

void StereoResampler::setRates(double srcRate, double dstRate) {
    const double safeSrc = (isFiniteDoubleBits(srcRate) && srcRate > 100.0) ? srcRate : 48000.0;
    const double safeDst = (isFiniteDoubleBits(dstRate) && dstRate > 100.0) ? dstRate : 48000.0;
    if (std::fabs(safeSrc - srcRate_) > 0.5 || std::fabs(safeDst - dstRate_) > 0.5) {
        srcRate_ = safeSrc;
        dstRate_ = safeDst;
        ratio_ = clampFiniteDouble(srcRate_ / dstRate_, 0.05, 20.0, 1.0);
        // Never silently snap to bypass while actively interpolating lookahead history;
        // callers transition cleanly back to zero-copy bypass via flushToBypass().
        if (!hasHistory_) {
            bypass_ = std::fabs(ratio_ - 1.0) < 1e-6;
        } else if (std::fabs(ratio_ - 1.0) >= 1e-6) {
            bypass_ = false;
        }
    }
}

void StereoResampler::setRatio(double ratio) {
    ratio_ = clampFiniteDouble(ratio, 0.05, 20.0, 1.0);
    // Critical anti-static invariant: once Hermite interpolation is active (hasHistory_ == true),
    // crossing ratio == 1.0 (e.g. ASRC err == 0) MUST stay in continuous Hermite mode rather than
    // silently flipping bypass_=true (which would drop buffered lookahead frames and leave stale hist_!).
    // Callers exit back to zero-copy bypass explicitly via flushToBypass().
    if (!hasHistory_) {
        bypass_ = std::fabs(ratio_ - 1.0) < 1e-6;
    } else if (std::fabs(ratio_ - 1.0) >= 1e-6) {
        bypass_ = false;
    }
}

void StereoResampler::seedHistory(const float* stereoFrames, size_t frames) {
    if (!stereoFrames || frames == 0) return;
    for (int i = 0; i < 3; ++i) {
        int64_t idx = static_cast<int64_t>(frames) - 3 + i;
        if (idx < 0) idx = 0;
        histL_[i] = stereoFrames[idx * 2];
        histR_[i] = stereoFrames[idx * 2 + 1];
    }
    hasHistory_ = true;
    fracPos_ = 3.0; // Start at in[0] immediately following hist_[2] == prev[N-1]
}

size_t StereoResampler::flushToBypass(std::vector<float>& outStereo) {
    outStereo.clear();
    if (!hasHistory_) {
        ratio_ = 1.0;
        bypass_ = true;
        return 0;
    }
    // Emit remaining 1-2 buffered lookahead samples up to hist_[2] so next bypass sample in[0] is continuous
    double pos = fracPos_;
    while (pos < 2.95) {
        const int64_t i1 = std::clamp<int64_t>(static_cast<int64_t>(std::floor(pos)), 0, 2);
        const int64_t i2 = std::min<int64_t>(i1 + 1, 2);
        const float t = static_cast<float>(pos - static_cast<double>(i1));
        outStereo.push_back(histL_[i1] + (histL_[i2] - histL_[i1]) * t);
        outStereo.push_back(histR_[i1] + (histR_[i2] - histR_[i1]) * t);
        pos += 1.0;
    }
    ratio_ = 1.0;
    bypass_ = true;
    hasHistory_ = false;
    fracPos_ = 1.0;
    return outStereo.size() / 2;
}

size_t StereoResampler::process(const float* inStereo, size_t inFrames, std::vector<float>& outStereo) {
    outStereo.clear();
    if (!inStereo || inFrames == 0) return 0;

    if (bypass_) {
        outStereo.assign(inStereo, inStereo + inFrames * 2);
        seedHistory(inStereo, inFrames);
        return inFrames;
    }

    // Virtual contiguous stream S[0 .. M-1] where:
    //   S[0..2] = hist_[0..2] (last 3 frames of previous block)
    //   S[3..3+inFrames-1] = inStereo[0..inFrames-1]
    // Interpolating pos in [1.0, M - 2.0) guarantees i1-1, i1, i1+1, i1+2 are ALL real
    // continuous samples with ZERO block-boundary clamping glitches!
    if (!hasHistory_) {
        for (int i = 0; i < 3; ++i) {
            histL_[i] = inStereo[0];
            histR_[i] = inStereo[1];
        }
        fracPos_ = 1.0;
        hasHistory_ = true;
    }

    const int64_t totalLen = 3 + static_cast<int64_t>(inFrames);
    const size_t estOut = static_cast<size_t>(std::ceil(static_cast<double>(inFrames) / ratio_)) + 16;
    outStereo.resize(estOut * 2);
    float* dst = outStereo.data();
    size_t outCount = 0;

    auto getL = [&](int64_t idx) -> float {
        if (idx < 3) return histL_[std::clamp<int64_t>(idx, 0, 2)];
        const int64_t k = std::min<int64_t>(idx - 3, static_cast<int64_t>(inFrames) - 1);
        return inStereo[k * 2];
    };
    auto getR = [&](int64_t idx) -> float {
        if (idx < 3) return histR_[std::clamp<int64_t>(idx, 0, 2)];
        const int64_t k = std::min<int64_t>(idx - 3, static_cast<int64_t>(inFrames) - 1);
        return inStereo[k * 2 + 1];
    };

    double pos = fracPos_;
    const double limit = static_cast<double>(totalLen - 2);
    const double fastStart = 4.0; // i1 >= 4 => i1-1 >= 3 (entire 4-tap stencil resides in contiguous inStereo!)

    // 1. Boundary prefix (at most 3-4 samples spanning hist_[0..2] -> inStereo[0..2])
    const double prefixLimit = std::min(limit, fastStart);
    while (pos < prefixLimit) {
        const int64_t i1 = static_cast<int64_t>(pos);
        const float t = static_cast<float>(pos - static_cast<double>(i1));
        dst[outCount * 2]     = hermite4(getL(i1 - 1), getL(i1), getL(i1 + 1), getL(i1 + 2), t);
        dst[outCount * 2 + 1] = hermite4(getR(i1 - 1), getR(i1), getR(i1 + 1), getR(i1 + 2), t);
        ++outCount;
        pos += ratio_;
    }

    // 2. Branchless SIMD-paired stereo interior loop (zero if-branches, zero clamp, zero push_back, FMA L+R!)
    const __m128 kHalf = _mm_set1_ps(0.5f);
    const __m128 k1_5  = _mm_set1_ps(1.5f);
    const __m128 k2_0  = _mm_set1_ps(2.0f);
    const __m128 k2_5  = _mm_set1_ps(2.5f);
    while (pos < limit) {
        const int64_t i1 = static_cast<int64_t>(pos);
        const float t = static_cast<float>(pos - static_cast<double>(i1));
        const float* p = inStereo + (i1 - 4) * 2;
        // Load [y0L, y0R, y1L, y1R] and [y2L, y2R, y3L, y3R] in 2 unaligned 128-bit loads!
        const __m128 v01 = _mm_loadu_ps(p);
        const __m128 v23 = _mm_loadu_ps(p + 4);
        const __m128 y0 = v01;                                 // lanes 0,1 = [y0L, y0R]
        const __m128 y1 = _mm_movehl_ps(v01, v01);             // lanes 0,1 = [y1L, y1R]
        const __m128 y2 = v23;                                 // lanes 0,1 = [y2L, y2R]
        const __m128 y3 = _mm_movehl_ps(v23, v23);             // lanes 0,1 = [y3L, y3R]

        const __m128 vt = _mm_set1_ps(t);
        const __m128 c1 = _mm_mul_ps(kHalf, _mm_sub_ps(y2, y0));
        const __m128 c2 = _mm_fnmadd_ps(kHalf, y3, _mm_fmadd_ps(k2_0, y2, _mm_fnmadd_ps(k2_5, y1, y0)));
        const __m128 c3 = _mm_fmadd_ps(k1_5, _mm_sub_ps(y1, y2), _mm_mul_ps(kHalf, _mm_sub_ps(y3, y0)));
        const __m128 out = _mm_fmadd_ps(_mm_fmadd_ps(_mm_fmadd_ps(c3, vt, c2), vt, c1), vt, y1);
        _mm_storel_pi(reinterpret_cast<__m64*>(dst + outCount * 2), out);
        ++outCount;
        pos += ratio_;
    }

    outStereo.resize(outCount * 2);

    // Advance virtual window by inFrames (so next block's S[0..2] == current S[totalLen-3..totalLen-1])
    fracPos_ = pos - static_cast<double>(inFrames);
    if (fracPos_ < 1.0) fracPos_ = 1.0;

    float newHistL[3];
    float newHistR[3];
    for (int i = 0; i < 3; ++i) {
        const int64_t srcIdx = totalLen - 3 + i;
        newHistL[i] = getL(srcIdx);
        newHistR[i] = getR(srcIdx);
    }
    std::memcpy(histL_, newHistL, sizeof(histL_));
    std::memcpy(histR_, newHistR, sizeof(histR_));

    return outCount;
}

} // namespace bss
