#pragma once

#include <cstdint>
#include <vector>

namespace bss {

// Fast, continuous, click-free stereo cubic Hermite resampler for WASAPI capture/render & ASRC drift tracking.
class StereoResampler {
public:
    void reset(double srcRate, double dstRate);
    void setRates(double srcRate, double dstRate);

    // Fine-tune resampling ratio (src / dst) dynamically without resetting filter history
    // (enables pitch-invisible +-0.25% adaptive clock drift tracking with zero clicks!).
    void setRatio(double ratio);
    double ratio() const { return ratio_; }

    // Seed trailing 3-frame history from a bypass block for seamless bypass -> active transitions.
    void seedHistory(const float* stereoFrames, size_t frames);

    // Flush remaining 1-2 lookahead frames cleanly when returning from ASRC drift-tracking -> bypass.
    size_t flushToBypass(std::vector<float>& outStereo);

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
