#pragma once

#include <cstdint>
#include <vector>

namespace bss {

// Fast, artifact-free stereo linear/Hermite resampler for WASAPI capture/render rate adaptation.
class StereoResampler {
public:
    void reset(double srcRate, double dstRate);
    void setRates(double srcRate, double dstRate);

    // Resample interleaved stereo input frames to output vector (appends or overwrites).
    // Returns number of output stereo frames written.
    size_t process(const float* inStereo, size_t inFrames, std::vector<float>& outStereo);

    bool isBypass() const { return bypass_; }

private:
    double srcRate_ = 48000.0;
    double dstRate_ = 48000.0;
    double ratio_ = 1.0; // src / dst
    double fracPos_ = 0.0;
    bool bypass_ = true;

    // 4-frame stereo history for cubic Hermite interpolation
    float histL_[4] = {0, 0, 0, 0};
    float histR_[4] = {0, 0, 0, 0};
    bool hasHistory_ = false;
};

} // namespace bss
