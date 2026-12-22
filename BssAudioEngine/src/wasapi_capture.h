#pragma once

#include "ring_buffer.h"
#include "resampler.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace bss {

enum class CaptureKind {
    PhysicalCapture,   // WASAPI Capture endpoint (microphone / line-in)
    EndpointLoopback,  // WASAPI Render endpoint in loopback mode (virtual audio device)
    ProcessLoopback    // Windows 10/11 WASAPI Process Loopback (specific target PID tree)
};

class WasapiCaptureStream {
public:
    WasapiCaptureStream(CaptureKind kind, const std::wstring& deviceId, uint32_t targetPid, int engineSampleRate);
    ~WasapiCaptureStream();

    bool start();
    void stop();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }
    bool hasFailed() const { return failed_.load(std::memory_order_acquire); }
    uint32_t targetPid() const { return targetPid_; }
    const std::wstring& deviceId() const { return deviceId_; }
    CaptureKind kind() const { return kind_; }

    // Consumer (mixer thread) reads stereo float32 frames at engineSampleRate
    size_t readFrames(float* outStereo, size_t frames);

private:
    void threadMain();
    void convertToStereoFloat(const uint8_t* raw, uint32_t frames, uint16_t channels, uint16_t bitsPerSample, bool isFloat, std::vector<float>& out);

    CaptureKind kind_;
    std::wstring deviceId_;
    uint32_t targetPid_ = 0;
    int engineSampleRate_ = 48000;

    StereoRingBuffer ring_{16384};
    StereoResampler resampler_;

    // Consumer-side (mixer thread) anti-static jitter cushion, ASRC drift tracking & crossfade state
    bool primed_ = false;
    bool needsFadeIn_ = true;
    bool driftActive_ = false;
    StereoResampler driftResampler_;
    std::vector<float> driftQueue_;
    std::vector<float> driftRawTmp_;
    std::vector<float> driftOutTmp_;

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> failed_{false};
    std::thread worker_;
};

} // namespace bss
