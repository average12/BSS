#include "dsp_chain.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace bss {

namespace {
constexpr double kPiD = 3.1415926535897932384626433832795;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kMinLinear = 1e-6f; // -120 dB

inline float dbToLin(float db) {
    return std::pow(10.0f, db * 0.05f);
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
    const float sec = std::max(ms, 0.05f) * 0.001f;
    return std::exp(-1.0f / (sec * sr));
}

// C1-continuous soft-knee ceiling guard: 100% linear below 98.5% of ceiling, strictly <= ceiling above
inline float softCeilingGuard(float x, float ceiling) {
    const float ax = std::fabs(x);
    const float knee = ceiling * 0.985f;
    if (ax <= knee) return x;
    const float margin = std::max(ceiling - knee, 1e-6f);
    const float y = knee + margin * std::tanh((ax - knee) / margin);
    return (x >= 0.0f) ? y : -y;
}

// Lightweight iterative in-place Radix-2 Cooley-Tukey FFT for demand-driven 1024-pt RTA spectrum
void radix2Fft(float* re, float* im, int n) {
    // Bit-reversal permutation
    int j = 0;
    for (int i = 1; i < n; ++i) {
        int bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    // Butterfly stages
    for (int len = 2; len <= n; len <<= 1) {
        const float ang = -2.0f * kPi / static_cast<float>(len);
        const float wlenR = std::cos(ang);
        const float wlenI = std::sin(ang);
        const int half = len >> 1;
        for (int i = 0; i < n; i += len) {
            float wR = 1.0f, wI = 0.0f;
            for (int k = 0; k < half; ++k) {
                const int u = i + k;
                const int v = u + half;
                const float tR = re[v] * wR - im[v] * wI;
                const float tI = re[v] * wI + im[v] * wR;
                re[v] = re[u] - tR;
                im[v] = im[u] - tI;
                re[u] += tR;
                im[u] += tI;
                const float nwR = wR * wlenR - wI * wlenI;
                wI = wR * wlenI + wI * wlenR;
                wR = nwR;
            }
        }
    }
}
} // namespace

// === 64-Bit Precision Audio EQ Cookbook Biquad Design ===

void BiquadFilter::setLowShelf(float sr, float freq, float gainDb, float q) {
    const double s = static_cast<double>(sr);
    const double f = std::clamp<double>(freq, 18.0, s * 0.45);
    const double qd = std::clamp<double>(q, 0.2, 10.0);
    const double A = std::pow(10.0, static_cast<double>(gainDb) / 40.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);
    const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;

    const double a0 = (A + 1.0) + (A - 1.0) * cosw + twoSqrtAAlpha;
    b0 = (A * ((A + 1.0) - (A - 1.0) * cosw + twoSqrtAAlpha)) / a0;
    b1 = (2.0 * A * ((A - 1.0) - (A + 1.0) * cosw)) / a0;
    b2 = (A * ((A + 1.0) - (A - 1.0) * cosw - twoSqrtAAlpha)) / a0;
    a1 = (-2.0 * ((A - 1.0) + (A + 1.0) * cosw)) / a0;
    a2 = ((A + 1.0) + (A - 1.0) * cosw - twoSqrtAAlpha) / a0;
}

void BiquadFilter::setHighShelf(float sr, float freq, float gainDb, float q) {
    const double s = static_cast<double>(sr);
    const double f = std::clamp<double>(freq, 20.0, s * 0.45);
    const double qd = std::clamp<double>(q, 0.2, 10.0);
    const double A = std::pow(10.0, static_cast<double>(gainDb) / 40.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);
    const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;

    const double a0 = (A + 1.0) - (A - 1.0) * cosw + twoSqrtAAlpha;
    b0 = (A * ((A + 1.0) + (A - 1.0) * cosw + twoSqrtAAlpha)) / a0;
    b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * cosw)) / a0;
    b2 = (A * ((A + 1.0) + (A - 1.0) * cosw - twoSqrtAAlpha)) / a0;
    a1 = (2.0 * ((A - 1.0) - (A + 1.0) * cosw)) / a0;
    a2 = ((A + 1.0) - (A - 1.0) * cosw - twoSqrtAAlpha) / a0;
}

void BiquadFilter::setPeaking(float sr, float freq, float gainDb, float q) {
    const double s = static_cast<double>(sr);
    const double f = std::clamp<double>(freq, 20.0, s * 0.45);
    const double qd = std::clamp<double>(q, 0.2, 16.0);
    const double A = std::pow(10.0, static_cast<double>(gainDb) / 40.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha / A;
    b0 = (1.0 + alpha * A) / a0;
    b1 = (-2.0 * cosw) / a0;
    b2 = (1.0 - alpha * A) / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha / A) / a0;
}

void BiquadFilter::setHighPass(float sr, float freq, float q) {
    const double s = static_cast<double>(sr);
    const double f = std::clamp<double>(freq, 15.0, s * 0.45);
    const double qd = std::clamp<double>(q, 0.2, 10.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
    b0 = ((1.0 + cosw) * 0.5) / a0;
    b1 = (-(1.0 + cosw)) / a0;
    b2 = ((1.0 + cosw) * 0.5) / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha) / a0;
}

void BiquadFilter::setLowPass(float sr, float freq, float q) {
    const double s = static_cast<double>(sr);
    const double f = std::clamp<double>(freq, 20.0, s * 0.45);
    const double qd = std::clamp<double>(q, 0.2, 10.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
    b0 = ((1.0 - cosw) * 0.5) / a0;
    b1 = (1.0 - cosw) / a0;
    b2 = ((1.0 - cosw) * 0.5) / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha) / a0;
}

void BiquadFilter::setBandPass(float sr, float freq, float q) {
    const double s = static_cast<double>(sr);
    const double f = std::clamp<double>(freq, 40.0, s * 0.45);
    const double qd = std::clamp<double>(q, 0.3, 12.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
    b0 = alpha / a0;
    b1 = 0.0;
    b2 = -alpha / a0;
    a1 = (-2.0 * cosw) / a0;
    a2 = (1.0 - alpha) / a0;
}

void BiquadFilter::setNotch(float sr, float freq, float q) {
    const double s = static_cast<double>(sr);
    const double f = std::clamp<double>(freq, 20.0, s * 0.45);
    const double qd = std::clamp<double>(q, 0.5, 24.0);
    const double w0 = 2.0 * kPiD * f / s;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * qd);

    const double a0 = 1.0 + alpha;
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
    for (int i = 0; i < BSS_SPECTRUM_BINS; ++i) {
        rtaBinsDb_[i].store(-96.0f, std::memory_order_relaxed);
    }
    params_ = makeDefaultParams();
    active_ = params_;
    prepare(48000.0f);
}

void ChannelDspChain::prepare(float sampleRate) {
    sampleRate_ = sampleRate > 8000.0f ? sampleRate : 48000.0f;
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
    hpf1_.setHighPass(sampleRate_, active_.highPassHz, 0.54119610f);
    hpf2_.setHighPass(sampleRate_, active_.highPassHz, 1.30656296f);

    // Pro 8-Band 64-bit EQ setup
    for (int i = 0; i < BSS_MAX_EQ_BANDS; ++i) {
        const auto& b = active_.eqBands[i];
        eqBandDualStage_[i] = false;
        const bool isCutoffOrNotch = (b.filterType >= 3);
        eqBandActive_[i] = (b.enabled != 0) && (isCutoffOrNotch || std::fabs(b.gainDb) > 0.04f);
        switch (b.filterType) {
            case 0: eqFilters_[i].setLowShelf(sampleRate_, b.frequencyHz, b.gainDb, b.q); break;
            case 1: eqFilters_[i].setPeaking(sampleRate_, b.frequencyHz, b.gainDb, b.q); break;
            case 2: eqFilters_[i].setHighShelf(sampleRate_, b.frequencyHz, b.gainDb, b.q); break;
            case 3: eqFilters_[i].setHighPass(sampleRate_, b.frequencyHz, b.q); break;
            case 4: eqFilters_[i].setLowPass(sampleRate_, b.frequencyHz, b.q); break;
            case 5: // 4th-order 24 dB/oct Butterworth High-Pass
                eqFilters_[i].setHighPass(sampleRate_, b.frequencyHz, 0.54119610f);
                eqFiltersStage2_[i].setHighPass(sampleRate_, b.frequencyHz, 1.30656296f);
                eqBandDualStage_[i] = true;
                break;
            case 6: eqFilters_[i].setNotch(sampleRate_, b.frequencyHz, b.q); break;
            default: eqFilters_[i].setPeaking(sampleRate_, b.frequencyHz, b.gainDb, b.q); break;
        }
    }

    // Input Gain / Pan
    inputGainLin_ = dbToLin(std::clamp(active_.gainDb, -24.0f, 24.0f));
    const float panAngle = (std::clamp(active_.pan, -1.0f, 1.0f) + 1.0f) * 0.25f * kPi;
    panL_ = std::cos(panAngle) * 1.41421356f;
    panR_ = std::sin(panAngle) * 1.41421356f;

    // Noise Gate
    gateThreshLin_ = dbToLin(active_.gateThresholdDb);
    gateCloseThreshLin_ = gateThreshLin_ * 0.7079f;
    gateFloorLin_ = dbToLin(std::clamp(active_.gateRangeDb, -80.0f, 0.0f));
    gateAtkCoeff_ = coeffFromMs(active_.gateAttackMs, sampleRate_);
    gateRelCoeff_ = coeffFromMs(active_.gateReleaseMs, sampleRate_);
    gateHoldMax_ = static_cast<int>(std::max(0.0f, active_.gateHoldMs) * 0.001f * sampleRate_);
    gateEnvCoeff_ = coeffFromMs(5.0f, sampleRate_);

    // Pro Broadcast Compressor
    compThresh_ = std::clamp(active_.compThresholdDb, -60.0f, 0.0f);
    const float compRatio = std::clamp(active_.compRatio, 1.0f, 20.0f);
    compSlope_ = 1.0f - (1.0f / compRatio);
    compKnee_ = std::clamp(active_.compKneeDb, 0.0f, 12.0f);
    compHalfKnee_ = compKnee_ * 0.5f;
    compAtkCoeff_ = coeffFromMs(std::clamp(active_.compAttackMs, 0.5f, 100.0f), sampleRate_);
    compRelCoeff_ = coeffFromMs(std::clamp(active_.compReleaseMs, 10.0f, 1000.0f), sampleRate_);
    compFastRelCoeff_ = coeffFromMs(std::clamp(active_.compReleaseMs * 0.35f, 8.0f, 80.0f), sampleRate_);
    compRmsCoeff_ = coeffFromMs(6.0f, sampleRate_);

    float totalMakeupDb = std::clamp(active_.compMakeupDb, -12.0f, 24.0f);
    if (active_.compAutoMakeup != 0) {
        totalMakeupDb += std::clamp(-0.42f * compThresh_ * compSlope_, 0.0f, 18.0f);
    }
    compMakeupLin_ = dbToLin(std::clamp(totalMakeupDb, -12.0f, 30.0f));
    compMix_ = std::clamp(active_.compMix, 0.0f, 1.0f);
    const float scHz = std::clamp(active_.compScHpfHz, 0.0f, 300.0f);
    compUseScHpf_ = (scHz > 20.5f);
    if (compUseScHpf_) {
        compScHpf_.setHighPass(sampleRate_, scHz, 0.70710678f);
    }
    const float laMs = std::clamp(active_.compLookaheadMs, 0.0f, 5.0f);
    compLookaheadSamples_ = std::clamp(static_cast<int>(std::round(laMs * 0.001f * sampleRate_)), 0, kMaxLookaheadSamples - 1);

    // Pro Relative-Sibilance Split-Band De-Esser
    deEssFreqHz_ = std::clamp(active_.deEsserFreqHz > 1000.0f ? active_.deEsserFreqHz : 6500.0f, 3200.0f, 11500.0f);
    deEssBandwidthQ_ = std::clamp(active_.deEsserBandwidthQ > 0.2f ? active_.deEsserBandwidthQ : 2.0f, 0.5f, 6.0f);
    deEssThreshLin_ = dbToLin(std::clamp(active_.deEsserThreshDb, -55.0f, 0.0f));
    const float rangeDb = (active_.deEsserRangeDb > 0.1f)
        ? std::clamp(active_.deEsserRangeDb, 1.0f, 20.0f)
        : std::clamp(active_.deEsserAmount * 16.0f, 1.0f, 16.0f);
    deEssMaxRangeDb_ = rangeDb;
    deEssSplitBand_ = (active_.deEsserSplitBand != 0) || (active_.deEsserRangeDb <= 0.01f);
    deEssListen_ = (active_.deEsserListen != 0);
    // 4th-order sharp cascaded bandpass for surgical sibilant band isolation
    deEssSib1_.setBandPass(sampleRate_, deEssFreqHz_, deEssBandwidthQ_);
    deEssSib2_.setBandPass(sampleRate_, deEssFreqHz_, deEssBandwidthQ_);
    deEssBodyLP_.setLowPass(sampleRate_, std::min(3200.0f, deEssFreqHz_ * 0.55f), 0.70710678f);
    deEssAtk_ = coeffFromMs(0.7f, sampleRate_);
    deEssRel_ = coeffFromMs(32.0f, sampleRate_);
    deEssBodyCoeff_ = coeffFromMs(8.0f, sampleRate_);

    // Lookahead Brickwall Limiter (Clipguard)
    limCeiling_ = dbToLin(std::clamp(active_.limiterCeilingDb, -12.0f, -0.05f));
    limAtkCoeff_ = coeffFromMs(0.32f, sampleRate_);
    limRelCoeff_ = coeffFromMs(std::clamp(active_.limiterReleaseMs, 15.0f, 500.0f), sampleRate_);

    // DeepFilterNet 3 strength
    nsStrength_ = std::clamp(active_.noiseStrength, 0.0f, 1.0f);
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
    float re[kRtaFftSize];
    float im[kRtaFftSize]{};
    const int start = rtaWriteIdx_;
    for (int i = 0; i < kRtaFftSize; ++i) {
        re[i] = rtaRing_[(start + i) & (kRtaFftSize - 1)] * rtaWindow_[i];
    }
    radix2Fft(re, im, kRtaFftSize);

    const float binHz = sampleRate_ / static_cast<float>(kRtaFftSize);
    // True Hann-window coherent gain calibration (0 dBFS sine -> 0 dBFS peak bin)
    const float norm = 4.0f / static_cast<float>(kRtaFftSize);
    const float minLog = std::log10(20.0f);
    const float maxLog = std::log10(20000.0f);

    for (int b = 0; b < BSS_SPECTRUM_BINS; ++b) {
        const float t0 = static_cast<float>(b) / static_cast<float>(BSS_SPECTRUM_BINS);
        const float t1 = static_cast<float>(b + 1) / static_cast<float>(BSS_SPECTRUM_BINS);
        const float f0 = std::pow(10.0f, minLog + t0 * (maxLog - minLog));
        const float f1 = std::pow(10.0f, minLog + t1 * (maxLog - minLog));

        int k0 = std::clamp(static_cast<int>(std::floor(f0 / binHz)), 1, (kRtaFftSize / 2) - 1);
        int k1 = std::clamp(static_cast<int>(std::ceil(f1 / binHz)), k0, (kRtaFftSize / 2) - 1);
        float maxMag2 = 0.0f;
        for (int k = k0; k <= k1; ++k) {
            const float m2 = (re[k] * re[k] + im[k] * im[k]) * (norm * norm);
            if (m2 > maxMag2) maxMag2 = m2;
        }
        const float db = std::clamp(10.0f * std::log10(std::max(maxMag2, 1e-10f)), -90.0f, 0.0f);
        const float prev = rtaBinsDb_[b].load(std::memory_order_relaxed);
        // Snappy studio RTA attack, smooth broadcast decay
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

    // Hoist active EQ bands once per 10ms block (eliminates 8x per-sample branch checks)
    int activeEqIdx[BSS_MAX_EQ_BANDS];
    bool activeEqDual[BSS_MAX_EQ_BANDS];
    int activeEqCount = 0;
    if (doEq) {
        for (int b = 0; b < BSS_MAX_EQ_BANDS; ++b) {
            if (eqBandActive_[b]) {
                activeEqIdx[activeEqCount] = b;
                activeEqDual[activeEqCount] = eqBandDualStage_[b];
                ++activeEqCount;
            }
        }
    }

    // Mono-Smart Pro DSP fast path: when L == R (USB mics, centered XLR after denoiser, mono downmix),
    // run Gate + 8-Band 64-bit EQ + Split-Band De-Esser + Broadcast Compressor + Limiter ONCE per sample!
    bool mainMono = preferMono && (!doGain || std::fabs(active_.pan) < 0.001f);
    if (mainMono) {
        for (size_t i = 0; i < frames; ++i) {
            if (buf[i * 2] != buf[i * 2 + 1]) {
                mainMono = false;
                break;
            }
        }
    }

    if (mainMono) {
        for (size_t i = 0; i < frames; ++i) {
            float m = buf[i * 2];

            // 3. Noise Gate (with hysteresis + hold)
            if (doGate) {
                const float peak = std::fabs(m);
                gateEnv_ = gateEnvCoeff * gateEnv_ + (1.0f - gateEnvCoeff) * peak;

                bool open = (gateHoldSamples_ > 0);
                if (gateEnv_ >= gateThreshLin) {
                    open = true;
                    gateHoldSamples_ = gateHoldMax;
                } else if (gateEnv_ >= gateCloseThreshLin && gateHoldSamples_ > 0) {
                    gateHoldSamples_ = gateHoldMax;
                } else if (gateHoldSamples_ > 0) {
                    --gateHoldSamples_;
                }

                const float target = open ? 1.0f : gateFloorLin;
                const float c = (target > gateGain_) ? gateAtkCoeff : gateRelCoeff;
                gateGain_ = c * gateGain_ + (1.0f - c) * target;

                m *= gateGain_;
            } else {
                gateGain_ = 1.0f;
            }

            // 4. Pro 8-Band 64-bit Parametric EQ (hoisted active bands, mono)
            for (int k = 0; k < activeEqCount; ++k) {
                const int b = activeEqIdx[k];
                eqFilters_[b].processMono(m);
                if (activeEqDual[k]) {
                    eqFiltersStage2_[b].processMono(m);
                }
            }

            // Feed demand-driven RTA spectrum post-EQ (zero cost when FX Rack closed!)
            if (doRta) {
                rtaRing_[rtaWriteIdx_] = m;
                rtaWriteIdx_ = (rtaWriteIdx_ + 1) & (kRtaFftSize - 1);
            }

            // 5. Pro Relative-Sibilance Split-Band De-Esser (mono)
            if (doDeEss) {
                float sib = m;
                deEssSib1_.processMono(sib);
                deEssSib2_.processMono(sib);
                const float sibPeak = std::fabs(sib);

                float body = m;
                deEssBodyLP_.processMono(body);
                const float bodyPeak = std::fabs(body);

                const float scC = (sibPeak > deEssSibEnv_) ? deEssAtk : deEssRel;
                deEssSibEnv_ = scC * deEssSibEnv_ + (1.0f - scC) * sibPeak;
                deEssBodyEnv_ = deEssBodyCoeff * deEssBodyEnv_ + (1.0f - deEssBodyCoeff) * bodyPeak;

                if (deEssListen) {
                    m = sib * 1.4f;
                } else {
                    const float effThresh = std::max(deEssThreshLin, deEssBodyEnv_ * 0.22f);
                    float targetGrDb = 0.0f;
                    if (deEssSibEnv_ > effThresh) {
                        const float overDb = fastLinToDb(deEssSibEnv_ / std::max(effThresh, kMinLinear));
                        targetGrDb = -std::min(overDb * 0.78f, deEssMaxRangeDb);
                    }

                    const float grC = (targetGrDb < deEssGrDb_) ? deEssAtk : deEssRel;
                    deEssGrDb_ = grC * deEssGrDb_ + (1.0f - grC) * targetGrDb;
                    if (deEssGrDb_ < worstDeEssGr) worstDeEssGr = deEssGrDb_;

                    if (deEssSplitBand) {
                        if ((++deEssUpdateCounter_ & 15) == 0) {
                            if (std::fabs(deEssGrDb_ - deEssLastFilterDb_) > 0.08f) {
                                if (deEssGrDb_ > -0.05f) {
                                    deEssDynFilter_.setBypass();
                                    deEssLastFilterDb_ = 0.0f;
                                } else {
                                    deEssDynFilter_.setPeaking(sampleRate_, deEssFreqHz_, deEssGrDb_, deEssBandwidthQ_);
                                    deEssLastFilterDb_ = deEssGrDb_;
                                }
                            }
                        }
                        if (deEssLastFilterDb_ < -0.05f) {
                            deEssDynFilter_.processMono(m);
                        }
                    } else if (deEssGrDb_ < -0.05f) {
                        m *= fastDbToLin(deEssGrDb_);
                    }
                }
            } else {
                deEssGrDb_ = 0.0f;
            }

            // 6. Pro Broadcast Compressor (mono)
            if (doComp) {
                float sc = m;
                if (compUseScHpf) {
                    compScHpf_.processMono(sc);
                }
                const float scPeak = std::fabs(sc);
                const float scEnergy = sc * sc;
                compRmsSq_ = compRmsCoeff * compRmsSq_ + (1.0f - compRmsCoeff) * scEnergy;
                const float detLin = 0.70f * std::sqrt(std::max(compRmsSq_, 1e-12f)) + 0.30f * scPeak;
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

                const float relCoeff = (compGrSmoothDb_ < -6.0f && desiredGrDb > compGrSmoothDb_ + 3.0f)
                    ? compFastRelCoeff
                    : compRelCoeff;
                const float c = (desiredGrDb < compGrSmoothDb_) ? compAtkCoeff : relCoeff;
                compGrSmoothDb_ = c * compGrSmoothDb_ + (1.0f - c) * desiredGrDb;
                if (compGrSmoothDb_ < worstCompGr) worstCompGr = compGrSmoothDb_;

                float dryM = m;
                if (compLa > 0) {
                    compDelayL_[compDelayWriteIdx_] = m;
                    compDelayR_[compDelayWriteIdx_] = m;
                    const int readIdx = (compDelayWriteIdx_ + kMaxLookaheadSamples - compLa) & (kMaxLookaheadSamples - 1);
                    dryM = compDelayL_[readIdx];
                    compDelayWriteIdx_ = (compDelayWriteIdx_ + 1) & (kMaxLookaheadSamples - 1);
                }

                const float g = (compGrSmoothDb_ < -0.001f ? fastDbToLin(compGrSmoothDb_) : 1.0f) * compMakeupLin;
                m = dryM * ((1.0f - compMix) + g * compMix);
            } else {
                compGrSmoothDb_ = 0.0f;
            }

            // 7. True 1.5 ms Lookahead Brickwall Limiter (Clipguard — smooth gain anticipation, zero flat-top clipping!)
            if (doLimiter) {
                limDelayL_[limWriteIdx_] = m;
                limDelayR_[limWriteIdx_] = m;
                const int readIdx = (limWriteIdx_ + kLimRingSize - limLa) & (kLimRingSize - 1);
                const float dM = limDelayL_[readIdx];
                limWriteIdx_ = (limWriteIdx_ + 1) & (kLimRingSize - 1);

                const float windowPeak = updateLimiterWindowPeak(std::fabs(m));
                const float desiredGain = (windowPeak > limCeiling) ? (limCeiling / windowPeak) : 1.0f;
                const float lc = (desiredGain < limiterGain_) ? limAtkCoeff : limRelCoeff;
                limiterGain_ = lc * limiterGain_ + (1.0f - lc) * desiredGain;

                m = softCeilingGuard(dM * limiterGain_, limCeiling);

                if (limiterGain_ < 0.999f) {
                    const float lgr = fastLinToDb(limiterGain_);
                    if (lgr < worstLimGr) worstLimGr = lgr;
                }
            } else {
                limiterGain_ = 1.0f;
            }

            if (std::fabs(m) >= 0.995f) clipped = true;
            buf[i * 2] = m;
            buf[i * 2 + 1] = m;
        }

        // Keep Right biquad states synced so any future stereo transition (e.g. panning) is click-free
        for (int k = 0; k < activeEqCount; ++k) {
            const int b = activeEqIdx[k];
            eqFilters_[b].syncRightFromLeft();
            if (activeEqDual[k]) eqFiltersStage2_[b].syncRightFromLeft();
        }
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
    for (size_t i = 0; i < frames; ++i) {
        float l = buf[i * 2];
        float r = buf[i * 2 + 1];

        // 3. Noise Gate (with hysteresis + hold)
        if (doGate) {
            const float peak = std::max(std::fabs(l), std::fabs(r));
            gateEnv_ = gateEnvCoeff * gateEnv_ + (1.0f - gateEnvCoeff) * peak;

            bool open = (gateHoldSamples_ > 0);
            if (gateEnv_ >= gateThreshLin) {
                open = true;
                gateHoldSamples_ = gateHoldMax;
            } else if (gateEnv_ >= gateCloseThreshLin && gateHoldSamples_ > 0) {
                gateHoldSamples_ = gateHoldMax;
            } else if (gateHoldSamples_ > 0) {
                --gateHoldSamples_;
            }

            const float target = open ? 1.0f : gateFloorLin;
            const float c = (target > gateGain_) ? gateAtkCoeff : gateRelCoeff;
            gateGain_ = c * gateGain_ + (1.0f - c) * target;

            l *= gateGain_;
            r *= gateGain_;
        } else {
            gateGain_ = 1.0f;
        }

        // 4. Pro 8-Band 64-bit Parametric EQ (hoisted active bands)
        for (int k = 0; k < activeEqCount; ++k) {
            const int b = activeEqIdx[k];
            eqFilters_[b].processStereo(l, r);
            if (activeEqDual[k]) {
                eqFiltersStage2_[b].processStereo(l, r);
            }
        }

        // Feed demand-driven RTA spectrum post-EQ (zero cost when FX Rack closed!)
        if (doRta) {
            rtaRing_[rtaWriteIdx_] = 0.5f * (l + r);
            rtaWriteIdx_ = (rtaWriteIdx_ + 1) & (kRtaFftSize - 1);
        }

        // 5. Pro Relative-Sibilance Split-Band De-Esser (before Compressor so comp doesn't amplify harsh "S"!)
        if (doDeEss) {
            float sibL = l, sibR = r;
            deEssSib1_.processStereo(sibL, sibR);
            deEssSib2_.processStereo(sibL, sibR);
            const float sibPeak = std::max(std::fabs(sibL), std::fabs(sibR));

            float bodyL = l, bodyR = r;
            deEssBodyLP_.processStereo(bodyL, bodyR);
            const float bodyPeak = std::max(std::fabs(bodyL), std::fabs(bodyR));

            const float scC = (sibPeak > deEssSibEnv_) ? deEssAtk : deEssRel;
            deEssSibEnv_ = scC * deEssSibEnv_ + (1.0f - scC) * sibPeak;
            deEssBodyEnv_ = deEssBodyCoeff * deEssBodyEnv_ + (1.0f - deEssBodyCoeff) * bodyPeak;

            if (deEssListen) {
                // Audition mode: listen strictly to detected sibilance band while sweeping Freq/Q!
                l = sibL * 1.4f;
                r = sibR * 1.4f;
            } else {
                // True relative sibilance detector:
                // Only triggers when sibilant energy exceeds BOTH absolute threshold AND vocal body ratio
                const float effThresh = std::max(deEssThreshLin, deEssBodyEnv_ * 0.22f);
                float targetGrDb = 0.0f;
                if (deEssSibEnv_ > effThresh) {
                    const float overDb = fastLinToDb(deEssSibEnv_ / std::max(effThresh, kMinLinear));
                    // Smooth 3.5:1 knee curve capped at deEssMaxRangeDb
                    targetGrDb = -std::min(overDb * 0.78f, deEssMaxRangeDb);
                }

                const float grC = (targetGrDb < deEssGrDb_) ? deEssAtk : deEssRel;
                deEssGrDb_ = grC * deEssGrDb_ + (1.0f - grC) * targetGrDb;

                if (deEssGrDb_ < worstDeEssGr) worstDeEssGr = deEssGrDb_;

                if (deEssSplitBand) {
                    // Zero-phase-artifact Dynamic Peaking Biquad cut (updated every 16 samples = 0.33 ms)
                    if ((++deEssUpdateCounter_ & 15) == 0) {
                        if (std::fabs(deEssGrDb_ - deEssLastFilterDb_) > 0.08f) {
                            if (deEssGrDb_ > -0.05f) {
                                deEssDynFilter_.setBypass();
                                deEssLastFilterDb_ = 0.0f;
                            } else {
                                deEssDynFilter_.setPeaking(sampleRate_, deEssFreqHz_, deEssGrDb_, deEssBandwidthQ_);
                                deEssLastFilterDb_ = deEssGrDb_;
                            }
                        }
                    }
                    if (deEssLastFilterDb_ < -0.05f) {
                        deEssDynFilter_.processStereo(l, r);
                    }
                } else if (deEssGrDb_ < -0.05f) {
                    // Wideband smooth de-essing mode
                    const float g = fastDbToLin(deEssGrDb_);
                    l *= g;
                    r *= g;
                }
            }
        } else {
            deEssGrDb_ = 0.0f;
        }

        // 6. Pro Broadcast Compressor (SC HPF + RMS/Peak Hybrid + Program Release + Lookahead + Parallel Mix)
        if (doComp) {
            // Sidechain path (HPF protects against plosives triggering vocal pumping)
            float scL = l, scR = r;
            if (compUseScHpf) {
                compScHpf_.processStereo(scL, scR);
            }
            const float scPeak = std::max(std::fabs(scL), std::fabs(scR));
            const float scEnergy = 0.5f * (scL * scL + scR * scR);
            compRmsSq_ = compRmsCoeff * compRmsSq_ + (1.0f - compRmsCoeff) * scEnergy;
            // Hybrid RMS (70%) + Peak (30%) for warm broadcast body + crisp shout control
            const float detLin = 0.70f * std::sqrt(std::max(compRmsSq_, 1e-12f)) + 0.30f * scPeak;
            const float inDb = fastLinToDb(detLin);
            if (inDb > peakCompInDb) peakCompInDb = inDb;

            // Compute desired static transfer-curve GR (soft knee)
            float desiredGrDb = 0.0f;
            const float over = inDb - compThresh;
            if (compKnee > 0.01f && over > -compHalfKnee && over < compHalfKnee) {
                const float x = over + compHalfKnee;
                desiredGrDb = -compSlope * (x * x) * compInvTwoKnee;
            } else if (over >= compHalfKnee) {
                desiredGrDb = -compSlope * over;
            }

            // Program-dependent release (faster recovery on sudden transient spikes, musical base release on sustain)
            const float relCoeff = (compGrSmoothDb_ < -6.0f && desiredGrDb > compGrSmoothDb_ + 3.0f)
                ? compFastRelCoeff
                : compRelCoeff;
            const float c = (desiredGrDb < compGrSmoothDb_) ? compAtkCoeff : relCoeff;
            compGrSmoothDb_ = c * compGrSmoothDb_ + (1.0f - c) * desiredGrDb;
            if (compGrSmoothDb_ < worstCompGr) worstCompGr = compGrSmoothDb_;

            // Phase-aligned lookahead delay line
            float dryL = l, dryR = r;
            if (compLa > 0) {
                compDelayL_[compDelayWriteIdx_] = l;
                compDelayR_[compDelayWriteIdx_] = r;
                const int readIdx = (compDelayWriteIdx_ + kMaxLookaheadSamples - compLa) & (kMaxLookaheadSamples - 1);
                dryL = compDelayL_[readIdx];
                dryR = compDelayR_[readIdx];
                compDelayWriteIdx_ = (compDelayWriteIdx_ + 1) & (kMaxLookaheadSamples - 1);
            }

            const float g = (compGrSmoothDb_ < -0.001f ? fastDbToLin(compGrSmoothDb_) : 1.0f) * compMakeupLin;
            const float wetL = dryL * g;
            const float wetR = dryR * g;
            // Phase-aligned parallel compression mix
            l = dryL * (1.0f - compMix) + wetL * compMix;
            r = dryR * (1.0f - compMix) + wetR * compMix;
        } else {
            compGrSmoothDb_ = 0.0f;
        }

        // 7. True 1.5 ms Lookahead Brickwall Limiter (Clipguard — smooth gain anticipation, zero flat-top clipping!)
        if (doLimiter) {
            limDelayL_[limWriteIdx_] = l;
            limDelayR_[limWriteIdx_] = r;
            const int readIdx = (limWriteIdx_ + kLimRingSize - limLa) & (kLimRingSize - 1);
            const float dL = limDelayL_[readIdx];
            const float dR = limDelayR_[readIdx];
            limWriteIdx_ = (limWriteIdx_ + 1) & (kLimRingSize - 1);

            const float windowPeak = updateLimiterWindowPeak(std::max(std::fabs(l), std::fabs(r)));
            const float desiredGain = (windowPeak > limCeiling) ? (limCeiling / windowPeak) : 1.0f;
            const float lc = (desiredGain < limiterGain_) ? limAtkCoeff : limRelCoeff;
            limiterGain_ = lc * limiterGain_ + (1.0f - lc) * desiredGain;

            l = softCeilingGuard(dL * limiterGain_, limCeiling);
            r = softCeilingGuard(dR * limiterGain_, limCeiling);

            if (limiterGain_ < 0.999f) {
                const float lgr = fastLinToDb(limiterGain_);
                if (lgr < worstLimGr) worstLimGr = lgr;
            }
        } else {
            limiterGain_ = 1.0f;
        }

        if (std::fabs(l) >= 0.995f || std::fabs(r) >= 0.995f) clipped = true;

        buf[i * 2] = l;
        buf[i * 2 + 1] = r;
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
