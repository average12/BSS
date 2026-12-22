#pragma once

#include "bss_engine_api.h"
#include "neural_denoiser.h"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace bss {

/// Mastering-grade 64-bit internal precision Transposed Direct Form II Biquad
/// Eliminates low-frequency quantization noise & limit cycles (-144 dB noise floor)
struct BiquadFilter {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1L = 0.0, z2L = 0.0;
    double z1R = 0.0, z2R = 0.0;

    void reset() {
        z1L = z2L = z1R = z2R = 0.0;
    }

    void setBypass() {
        b0 = 1.0; b1 = b2 = a1 = a2 = 0.0;
    }

    void setLowShelf(float sr, float freq, float gainDb, float q);
    void setHighShelf(float sr, float freq, float gainDb, float q);
    void setPeaking(float sr, float freq, float gainDb, float q);
    void setHighPass(float sr, float freq, float q = 0.70710678f);
    void setLowPass(float sr, float freq, float q = 0.70710678f);
    void setBandPass(float sr, float freq, float q);
    void setNotch(float sr, float freq, float q);

    inline void processMono(float& x) {
        const double xL = static_cast<double>(x);
        const double outL = b0 * xL + z1L;
        z1L = b1 * xL - a1 * outL + z2L;
        z2L = b2 * xL - a2 * outL;
        x = static_cast<float>(outL);
    }

    static inline bool isFiniteDoubleBits(double v) {
        uint64_t bits;
        std::memcpy(&bits, &v, sizeof(bits));
        return (bits & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
    }

    inline void sanitizeState() {
        if (!isFiniteDoubleBits(z1L) || !isFiniteDoubleBits(z2L)) { z1L = z2L = 0.0; }
        else {
            if (std::abs(z1L) < 1e-24) z1L = 0.0;
            if (std::abs(z2L) < 1e-24) z2L = 0.0;
        }
        if (!isFiniteDoubleBits(z1R) || !isFiniteDoubleBits(z2R)) { z1R = z2R = 0.0; }
        else {
            if (std::abs(z1R) < 1e-24) z1R = 0.0;
            if (std::abs(z2R) < 1e-24) z2R = 0.0;
        }
    }

    inline void syncRightFromLeft() {
        z1R = z1L;
        z2R = z2L;
    }

    inline void processStereo(float& l, float& r) {
        const double xL = static_cast<double>(l);
        const double outL = b0 * xL + z1L;
        z1L = b1 * xL - a1 * outL + z2L;
        z2L = b2 * xL - a2 * outL;
        l = static_cast<float>(outL);

        const double xR = static_cast<double>(r);
        const double outR = b0 * xR + z1R;
        z1R = b1 * xR - a1 * outR + z2R;
        z2R = b2 * xR - a2 * outR;
        r = static_cast<float>(outR);
    }
};

struct DspTelemetrySnapshot {
    float gateGainDb = 0.0f;
    float compGainRedDb = 0.0f;
    float compInputDb = -96.0f;
    float deEsserGainRedDb = 0.0f;
    float limiterGainRedDb = 0.0f;
    bool gateOpen = true;
    bool isClipping = false;
};

class ChannelDspChain {
public:
    ChannelDspChain();

    static BssDspParams makeDefaultParams();

    void prepare(float sampleRate);
    void setPreferMonoVoice(bool preferMono) {
        preferMonoVoice_.store(preferMono, std::memory_order_relaxed);
        neuralDenoiser_.setPreferMonoVoice(preferMono);
    }
    bool isRtaActive() const { return rtaActiveCountdown_.load(std::memory_order_relaxed) > 0; }
    bool isMasterBypassed() const { return active_.masterBypass != 0; }
    void setParams(const BssDspParams& params);
    BssDspParams getParams() const;

    // Process stereo interleaved buffer in-place (frames stereo samples)
    void process(float* interleavedStereo, size_t frames);

    DspTelemetrySnapshot getTelemetry() const;

    // Demand-driven 64-band log-spaced RTA spectrum (20 Hz..20 kHz, dBFS).
    // Automatically powers down FFT to 0% CPU when not polled by UI!
    int32_t copySpectrumDb(float* outBinsDb, int32_t binCount);

private:
    void recalcFiltersLocked();
    void updateRtaSpectrum();

    static constexpr int kMaxLookaheadSamples = 256; // > 5 ms @ 48 kHz
    static constexpr int kLimRingSize = 128;         // power-of-two ring (> 1.5 ms lookahead @ 48 kHz)
    static constexpr int kRtaFftSize = 1024;

    float sampleRate_ = 48000.0f;
    std::atomic<bool> preferMonoVoice_{false};
    mutable std::mutex paramsMutex_;
    BssDspParams params_;
    std::atomic<bool> dirty_{true};

    // Active audio-thread copy
    BssDspParams active_;

    // Precomputed block/filter constants (updated only when params change — zero pow/exp per block!)
    float inputGainLin_ = 1.0f;
    float panL_ = 1.0f;
    float panR_ = 1.0f;

    float gateThreshLin_ = 0.008f;
    float gateCloseThreshLin_ = 0.0056f;
    float gateFloorLin_ = 0.01f;
    float gateAtkCoeff_ = 0.99f;
    float gateRelCoeff_ = 0.999f;
    int gateHoldMax_ = 5760;
    float gateEnvCoeff_ = 0.995f;

    // Pro Compressor constants & state
    float compThresh_ = -18.0f;
    float compSlope_ = 0.667f;
    float compKnee_ = 4.0f;
    float compHalfKnee_ = 2.0f;
    float compAtkCoeff_ = 0.997f;
    float compRelCoeff_ = 0.9998f;
    float compFastRelCoeff_ = 0.9990f;
    float compRmsCoeff_ = 0.996f;
    float compMakeupLin_ = 1.259f;
    float compMix_ = 1.0f;
    int compLookaheadSamples_ = 96;
    bool compUseScHpf_ = true;
    BiquadFilter compScHpf_;
    float compRmsSq_ = 0.0f;
    float compEnvDb_ = -96.0f;
    float compGrSmoothDb_ = 0.0f;
    float compDelayL_[kMaxLookaheadSamples]{};
    float compDelayR_[kMaxLookaheadSamples]{};
    int compDelayWriteIdx_ = 0;
    bool wasCompActive_ = false;

    // Pro Relative-Sibilance Split-Band De-Esser constants & state
    float deEssThreshLin_ = 0.063f;
    float deEssMaxRangeDb_ = 12.0f;
    float deEssFreqHz_ = 6500.0f;
    float deEssBandwidthQ_ = 2.0f;
    double deEssCosW_ = 0.66;
    double deEssAlphaBase_ = 0.18;
    float deEssAtk_ = 0.96f;
    float deEssRel_ = 0.9992f;
    float deEssBodyCoeff_ = 0.996f;
    bool deEssSplitBand_ = true;
    bool deEssListen_ = false;
    BiquadFilter deEssSib1_;
    BiquadFilter deEssSib2_;
    BiquadFilter deEssBodyLP_;
    BiquadFilter deEssDynFilter_;
    float deEssSibEnv_ = 0.0f;
    float deEssBodyEnv_ = 0.0f;
    float deEssGrDb_ = 0.0f;
    float deEssLastFilterDb_ = 0.0f;
    int deEssUpdateCounter_ = 0;
    bool wasDeEssActive_ = false;

    // True Transparent Lookahead Brickwall Limiter (Clipguard — 1.5 ms lookahead + O(1) peak deque)
    float limCeiling_ = 0.944f;
    float limAtkCoeff_ = 0.937f;
    float limRelCoeff_ = 0.9996f;
    int limLookaheadSamples_ = 72;
    float limiterGain_ = 1.0f;
    bool wasLimiterActive_ = false;
    float limDelayL_[kLimRingSize]{};
    float limDelayR_[kLimRingSize]{};
    int limWriteIdx_ = 0;
    uint64_t limSampleSeq_ = 0;
    uint64_t limDeqSeq_[kLimRingSize]{};
    float limDeqVal_[kLimRingSize]{};
    int limDeqHead_ = 0;
    int limDeqTail_ = 0;

    void resetLimiterState();
    inline float updateLimiterWindowPeak(float inPeak);

    float nsStrength_ = 0.85f;
    bool eqBandActive_[BSS_MAX_EQ_BANDS]{};
    bool eqBandDualStage_[BSS_MAX_EQ_BANDS]{};

    // Input HPF (2-stage 24dB/oct Butterworth for rumble removal)
    BiquadFilter hpf1_;
    BiquadFilter hpf2_;

    // AVX2+FMA DeepFilterNet 3 Neural Voice Denoiser (with instant RNNoise fallback)
    NeuralVoiceDenoiser neuralDenoiser_;
    bool wasNsActive_ = false;

    // Noise Gate state
    float gateEnv_ = 0.0f;
    float gateGain_ = 1.0f;
    int gateHoldSamples_ = 0;

    // Pro 8-Band 64-bit Parametric EQ (with dual-stage 24 dB/oct Low Cut support)
    BiquadFilter eqFilters_[BSS_MAX_EQ_BANDS];
    BiquadFilter eqFiltersStage2_[BSS_MAX_EQ_BANDS];

    // Demand-driven 1024-pt Real-Time Spectrum Analyzer (RTA) with precomputed bit-rev, twiddles & log-bin LUTs
    float rtaRing_[kRtaFftSize]{};
    float rtaWindow_[kRtaFftSize]{};
    uint16_t rtaBitRev_[kRtaFftSize]{};
    float rtaTwiddleR_[kRtaFftSize / 2]{};
    float rtaTwiddleI_[kRtaFftSize / 2]{};
    uint16_t rtaBinK0_[BSS_SPECTRUM_BINS]{};
    uint16_t rtaBinK1_[BSS_SPECTRUM_BINS]{};
    int rtaWriteIdx_ = 0;
    int rtaBlockDecim_ = 0;
    std::atomic<int> rtaActiveCountdown_{0};
    std::atomic<float> rtaBinsDb_[BSS_SPECTRUM_BINS];

    // Lock-free atomic telemetry read by UI
    std::atomic<float> telGateGainDb_{0.0f};
    std::atomic<float> telCompGrDb_{0.0f};
    std::atomic<float> telCompInputDb_{-96.0f};
    std::atomic<float> telDeEssGrDb_{0.0f};
    std::atomic<float> telLimiterGrDb_{0.0f};
    std::atomic<bool> telGateOpen_{true};
    std::atomic<bool> telClipping_{false};
};

} // namespace bss
