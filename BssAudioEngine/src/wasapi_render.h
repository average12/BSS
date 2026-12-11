#pragma once

#include "ring_buffer.h"
#include "resampler.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace bss {

class WasapiRenderStream {
public:
    WasapiRenderStream(const std::wstring& deviceId, int engineSampleRate);
    ~WasapiRenderStream();

    bool start();
    void stop();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }
    bool hasFailed() const { return failed_.load(std::memory_order_acquire); }
    const std::wstring& deviceId() const { return deviceId_; }
    uint32_t xrunCount() const { return xruns_.load(std::memory_order_relaxed); }

    // Producer (mixer thread) pushes stereo float32 frames at engineSampleRate
    void pushFrames(const float* stereoFrames, size_t frames);

private:
    void threadMain();
    void writeToDeviceFormat(const float* stereoIn, size_t frames, uint8_t* rawOut, uint16_t channels, uint16_t bitsPerSample, bool isFloat);

    std::wstring deviceId_;
    int engineSampleRate_ = 48000;

    StereoRingBuffer ring_{16384};
    StereoResampler resampler_;

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> failed_{false};
    std::atomic<uint32_t> xruns_{0};
    std::thread worker_;
};

} // namespace bss
