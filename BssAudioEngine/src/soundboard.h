#pragma once

#include "bss_engine_api.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bss {

struct DecodedSoundPad {
    int32_t padId = 0;
    std::wstring filePath;
    std::vector<float> stereoPcm; // Interleaved stereo float32 at engine sample rate
    size_t totalFrames = 0;
    size_t trimStartFrame = 0;
    size_t trimEndFrame = 0;
    size_t fadeInFrames = 0;
    size_t fadeOutFrames = 0;
    float volume = 1.0f;
    int32_t playMode = BSS_PLAY_OVERLAP;
};

struct ActiveVoice {
    int32_t padId = 0;
    std::shared_ptr<const DecodedSoundPad> pad;
    size_t cursorFrame = 0;
    float volume = 1.0f;
    bool loop = false;
    bool stopping = false;
    size_t stopFadeRemaining = 0;
    size_t stopFadeTotal = 0;
};

class SoundboardEngine {
public:
    explicit SoundboardEngine(int engineSampleRate = 48000);
    ~SoundboardEngine();

    void setSampleRate(int sampleRate) { engineSampleRate_ = sampleRate; }

    bool loadPad(int32_t padId, const std::wstring& filePath, float volume, int32_t playMode,
                 float trimStartSec = 0.0f, float trimEndSec = 0.0f, float fadeInSec = 0.0f, float fadeOutSec = 0.0f);
    int32_t getWaveform(int32_t padId, float* outPeaks, int32_t peakCount, float* outDurationSec);
    void unloadPad(int32_t padId);
    bool triggerPad(int32_t padId);
    void stopPad(int32_t padId);
    void stopAll();

    // Called from real-time audio mixer thread: mixes active voices additively into stereo buffer
    void renderAdd(float* outInterleavedStereo, size_t frames);

    int32_t getStates(BssSoundPadState* outStates, int32_t maxCount);
    // Lock-free atomic read safe on the real-time audio mixer thread!
    int32_t activeVoiceCount() const { return activeVoiceCount_.load(std::memory_order_acquire); }

private:
    bool decodeAudioFile(const std::wstring& path, std::vector<float>& outStereo, int targetSampleRate);

    int engineSampleRate_ = 48000;
    bool mfInitialized_ = false;

    mutable std::mutex mutex_;
    std::unordered_map<int32_t, std::shared_ptr<DecodedSoundPad>> pads_;
    std::vector<ActiveVoice> voices_;
    std::atomic<int32_t> activeVoiceCount_{0};
};

} // namespace bss
