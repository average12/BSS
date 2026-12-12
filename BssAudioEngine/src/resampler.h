#pragma once

#include <cstdint>
#include <vector>

namespace bss {

// Fast, continuous, click-free stereo cubic Hermite resampler for WASAPI capture/render rate adaptation.
class StereoResampler {
public:
    void reset(double srcRate, double dstRate);
    void setRates(double srcRate, double dstRate);

    // Resample interleaved stereo input frames to output vector (overwrites outStereo).
    // Returns number of output stereo frames written.
    size_t process(const float* inStereo, size_t inFrames, std::vector<float>& outStereo);

    bool isBypass() const { return bypass_; }

private:
    double srcRate_ = 48000.0;
    double dstRate_ = 48000.0;
    double ratio_ = 1.0; // src / dst
    double fracPos_ = 1.0;
    bool bypass_ = true;

    // 3-frame trailing stereo history for exact unclamped 4-point Hermite continuity across blocks
    float histL_[3] = {0, 0, 0};
    float histR_[3] = {0, 0, 0};
    bool hasHistory_ = false;
};

} // namespace bss
