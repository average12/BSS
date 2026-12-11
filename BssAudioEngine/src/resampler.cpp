#include "resampler.h"
#include <cmath>
#include <cstring>
#include <algorithm>

namespace bss {

namespace {
inline float hermite4(float y0, float y1, float y2, float y3, float t) {
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}
} // namespace

void StereoResampler::reset(double srcRate, double dstRate) {
    srcRate_ = srcRate > 100.0 ? srcRate : 48000.0;
    dstRate_ = dstRate > 100.0 ? dstRate : 48000.0;
    ratio_ = srcRate_ / dstRate_;
    bypass_ = std::fabs(srcRate_ - dstRate_) < 0.5;
    fracPos_ = 0.0;
    std::memset(histL_, 0, sizeof(histL_));
    std::memset(histR_, 0, sizeof(histR_));
    hasHistory_ = false;
}

void StereoResampler::setRates(double srcRate, double dstRate) {
    if (std::fabs(srcRate - srcRate_) > 0.5 || std::fabs(dstRate - dstRate_) > 0.5) {
        srcRate_ = srcRate > 100.0 ? srcRate : 48000.0;
        dstRate_ = dstRate > 100.0 ? dstRate : 48000.0;
        ratio_ = srcRate_ / dstRate_;
        bypass_ = std::fabs(srcRate_ - dstRate_) < 0.5;
    }
}

size_t StereoResampler::process(const float* inStereo, size_t inFrames, std::vector<float>& outStereo) {
    outStereo.clear();
    if (inFrames == 0) return 0;

    if (bypass_) {
        outStereo.assign(inStereo, inStereo + inFrames * 2);
        return inFrames;
    }

    if (!hasHistory_) {
        for (int i = 0; i < 4; ++i) {
            histL_[i] = inStereo[0];
            histR_[i] = inStereo[1];
        }
        hasHistory_ = true;
    }

    const size_t estOut = static_cast<size_t>(std::ceil(static_cast<double>(inFrames) / ratio_)) + 8;
    outStereo.reserve(estOut * 2);

    auto getSampleL = [&](int64_t idx) -> float {
        if (idx < 0) {
            int64_t hi = 4 + idx;
            hi = std::clamp<int64_t>(hi, 0, 3);
            return histL_[hi];
        }
        if (idx >= static_cast<int64_t>(inFrames)) {
            return inStereo[(inFrames - 1) * 2];
        }
        return inStereo[idx * 2];
    };

    auto getSampleR = [&](int64_t idx) -> float {
        if (idx < 0) {
            int64_t hi = 4 + idx;
            hi = std::clamp<int64_t>(hi, 0, 3);
            return histR_[hi];
        }
        if (idx >= static_cast<int64_t>(inFrames)) {
            return inStereo[(inFrames - 1) * 2 + 1];
        }
        return inStereo[idx * 2 + 1];
    };

    double pos = fracPos_;
    const double limit = static_cast<double>(inFrames);
    while (pos < limit) {
        const int64_t i1 = static_cast<int64_t>(std::floor(pos));
        const float t = static_cast<float>(pos - static_cast<double>(i1));
        const float outL = hermite4(getSampleL(i1 - 1), getSampleL(i1), getSampleL(i1 + 1), getSampleL(i1 + 2), t);
        const float outR = hermite4(getSampleR(i1 - 1), getSampleR(i1), getSampleR(i1 + 1), getSampleR(i1 + 2), t);
        outStereo.push_back(outL);
        outStereo.push_back(outR);
        pos += ratio_;
    }

    fracPos_ = pos - limit;

    // Save last 4 frames into history
    for (int i = 0; i < 4; ++i) {
        int64_t srcIdx = static_cast<int64_t>(inFrames) - 4 + i;
        histL_[i] = getSampleL(srcIdx);
        histR_[i] = getSampleR(srcIdx);
    }

    return outStereo.size() / 2;
}

} // namespace bss
