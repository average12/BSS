#include "neural_denoiser.h"
#include "rnnoise.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace bss {

namespace {
constexpr float kToRnn = 32768.0f;
constexpr float kFromRnn = 1.0f / 32768.0f;

inline bool isFiniteFloatBits(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

inline float clampFinite(float v, float lo, float hi, float fallback) {
    if (!isFiniteFloatBits(v)) return fallback;
    return std::clamp(v, lo, hi);
}

using FnBssDfCreate = BssDfState* (*)(float atten_lim_db, float post_filter_beta);
using FnBssDfSetParams = void (*)(BssDfState* st, float atten_lim_db, float post_filter_beta);
using FnBssDfReset = void (*)(BssDfState* st);
using FnBssDfProcess = float (*)(BssDfState* st, const float* input, float* output);
using FnBssDfFree = void (*)(BssDfState* st);

struct DeepFilterApi {
    HMODULE mod = nullptr;
    FnBssDfCreate create = nullptr;
    FnBssDfSetParams setParams = nullptr;
    FnBssDfReset reset = nullptr;
    FnBssDfProcess process = nullptr;
    FnBssDfFree destroy = nullptr;
    bool loaded = false;
    bool attempted = false;
    std::mutex mtx;

    bool ensureLoaded() {
        std::lock_guard<std::mutex> lk(mtx);
        if (attempted) return loaded;
        attempted = true;

        // Resolve bss_deepfilter.dll right next to BssAudioEngine.dll first
        HMODULE selfMod = nullptr;
        wchar_t dirBuf[MAX_PATH]{};
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&DeepFilterApi::dummyAnchor),
                &selfMod) && selfMod) {
            DWORD len = GetModuleFileNameW(selfMod, dirBuf, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                std::wstring path(dirBuf, len);
                size_t slash = path.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    std::wstring dllPath = path.substr(0, slash + 1) + L"bss_deepfilter.dll";
                    mod = LoadLibraryW(dllPath.c_str());
                }
            }
        }
        if (!mod) {
            mod = LoadLibraryW(L"bss_deepfilter.dll");
        }
        if (!mod) return false;

        create = reinterpret_cast<FnBssDfCreate>(GetProcAddress(mod, "bss_df_create"));
        setParams = reinterpret_cast<FnBssDfSetParams>(GetProcAddress(mod, "bss_df_set_params"));
        reset = reinterpret_cast<FnBssDfReset>(GetProcAddress(mod, "bss_df_reset"));
        process = reinterpret_cast<FnBssDfProcess>(GetProcAddress(mod, "bss_df_process_frame"));
        destroy = reinterpret_cast<FnBssDfFree>(GetProcAddress(mod, "bss_df_free"));
        loaded = (create && setParams && process && destroy);
        return loaded;
    }

    static void dummyAnchor() {}
};

DeepFilterApi& dfApi() {
    static DeepFilterApi api;
    return api;
}

/// Maps UI Suppression Strength [0.0..1.0] to DeepFilterNet 3's native spectral parameters:
///  - `attenLimDb`: smooth musical curve (40% -> ~16 dB gentle, 50% Light -> ~24 dB, 85% Studio -> ~68 dB, >=92% -> 100 dB unlimited)
///  - `postFilterBeta`: kept off (0.0) up to 55% for maximum voice transparency, ramping smoothly to 0.020 @ 85% and 0.035 @ 100%
void mapStrengthToDfParams(float strength, float& outAttenLimDb, float& outPfBeta) {
    const float s = clampFinite(strength, 0.0f, 1.0f, 0.85f);
    if (s >= 0.92f) {
        outAttenLimDb = 100.0f; // Unlimited: zero noisy dry mixback
    } else {
        outAttenLimDb = 4.0f + 76.0f * std::pow(s / 0.92f, 2.2f);
    }

    if (s <= 0.55f) {
        outPfBeta = 0.0f;
    } else {
        // Official DF3 default beta=0.020 around Studio 85%, up to 0.035 at Max 100%
        outPfBeta = 0.035f * std::pow((s - 0.55f) / 0.45f, 1.25f);
    }
}
} // namespace

NeuralVoiceDenoiser::NeuralVoiceDenoiser() {
    inFifoL_.reserve(2048);
    inFifoR_.reserve(2048);
    outFifoL_.reserve(2048);
    outFifoR_.reserve(2048);
}

NeuralVoiceDenoiser::~NeuralVoiceDenoiser() {
    destroying_.store(true, std::memory_order_release);
    if (initThreadL_.joinable()) initThreadL_.join();
    if (initThreadR_.joinable()) initThreadR_.join();

    if (auto* p = dfL_.exchange(nullptr, std::memory_order_acq_rel)) {
        if (dfApi().destroy) dfApi().destroy(p);
    }
    if (auto* p = dfR_.exchange(nullptr, std::memory_order_acq_rel)) {
        if (dfApi().destroy) dfApi().destroy(p);
    }
    if (stL_) { rnnoise_destroy(stL_); stL_ = nullptr; }
    if (stR_) { rnnoise_destroy(stR_); stR_ = nullptr; }
}

void NeuralVoiceDenoiser::prepare(float sampleRate) {
    sampleRate_ = (isFiniteFloatBits(sampleRate) && sampleRate > 8000.0f) ? sampleRate : 48000.0f;
    inResampler_.reset(static_cast<double>(sampleRate_), 48000.0);
    outResampler_.reset(48000.0, static_cast<double>(sampleRate_));
    reset();
}

void NeuralVoiceDenoiser::reset() {
    std::memset(dryDelayL_, 0, sizeof(dryDelayL_));
    std::memset(dryDelayR_, 0, sizeof(dryDelayR_));
    drySlot_ = 0;
    inFifoL_.clear();
    inFifoR_.clear();
    outFifoL_.clear();
    outFifoR_.clear();
    outFifoPrimed_ = false;
    stereoLatched_ = false;
    smoothWL_ = 0.5f;
    smoothWR_ = 0.5f;
    lastSnrDb_ = 0.0f;
    vadHoldFrames_ = 18.0f;
    vadHushGain_ = 1.0f;
    inResampler_.reset(static_cast<double>(sampleRate_), 48000.0);
    outResampler_.reset(48000.0, static_cast<double>(sampleRate_));
    if (dfApi().reset) {
        if (auto* p = dfL_.load(std::memory_order_acquire)) dfApi().reset(p);
        if (auto* p = dfR_.load(std::memory_order_acquire)) dfApi().reset(p);
    }
    if (stL_) { rnnoise_init(stL_, nullptr); }
    if (stR_) { rnnoise_init(stR_, nullptr); }
}

void NeuralVoiceDenoiser::requestDfInit(bool needRight, float strength) {
    if (destroying_.load(std::memory_order_acquire)) return;

    if (!dfInitStartedL_.exchange(true, std::memory_order_acq_rel)) {
        float atten = 100.0f, pf = 0.03f;
        mapStrengthToDfParams(strength, atten, pf);
        initThreadL_ = std::thread([this, atten, pf]() {
            if (!dfApi().ensureLoaded()) return;
            BssDfState* st = dfApi().create(atten, pf);
            if (!st) return;
            // Warm up 2 silent frames off the audio thread so first live frame has zero allocation jitter
            float zeros[kFrame]{};
            float dummy[kFrame]{};
            dfApi().process(st, zeros, dummy);
            dfApi().process(st, zeros, dummy);
            if (destroying_.load(std::memory_order_acquire)) {
                dfApi().destroy(st);
            } else {
                dfL_.store(st, std::memory_order_release);
            }
        });
    }

    if (needRight && !dfInitStartedR_.exchange(true, std::memory_order_acq_rel)) {
        float atten = 100.0f, pf = 0.03f;
        mapStrengthToDfParams(strength, atten, pf);
        initThreadR_ = std::thread([this, atten, pf]() {
            if (!dfApi().ensureLoaded()) return;
            BssDfState* st = dfApi().create(atten, pf);
            if (!st) return;
            float zeros[kFrame]{};
            float dummy[kFrame]{};
            dfApi().process(st, zeros, dummy);
            dfApi().process(st, zeros, dummy);
            if (destroying_.load(std::memory_order_acquire)) {
                dfApi().destroy(st);
            } else {
                dfR_.store(st, std::memory_order_release);
            }
        });
    }
}

void NeuralVoiceDenoiser::applyDfParams(BssDfState* st, float strength) {
    float atten = 100.0f, pf = 0.03f;
    mapStrengthToDfParams(strength, atten, pf);
    dfApi().setParams(st, atten, pf);
}

void NeuralVoiceDenoiser::ensureRnnLeft() {
    if (!stL_) {
        stL_ = rnnoise_create(nullptr);
    }
}

void NeuralVoiceDenoiser::ensureRnnRight() {
    if (!stR_) {
        stR_ = rnnoise_create(nullptr);
    }
}

void NeuralVoiceDenoiser::process480RnnMono(float* mono, float strength) {
    ensureRnnLeft();
    if (!stL_) return;

    const float s = clampFinite(strength, 0.0f, 1.0f, 0.85f);
    for (size_t i = 0; i < kFrame; ++i) {
        const float v = isFiniteFloatBits(mono[i]) ? mono[i] : 0.0f;
        tmpInL_[i] = v * kToRnn;
    }
    const float vad = rnnoise_process_frame(stL_, tmpOutL_, tmpInL_);

    if (vad >= 0.20f) vadHoldFrames_ = 18.0f;
    else if (vadHoldFrames_ > 0.0f) vadHoldFrames_ -= 1.0f;
    const float extraAmt = std::clamp((s - 0.70f) / 0.30f, 0.0f, 1.0f);
    const float targetHush = (vadHoldFrames_ > 0.0f || vad >= 0.12f) ? 1.0f : (1.0f - 0.78f * extraAmt);

    const float dry = (s >= 0.99f) ? 0.0f : std::pow(1.0f - s, 2.5f);
    const float wet = 1.0f - dry;

    const float hushStep = (targetHush - vadHushGain_) / static_cast<float>(kFrame);
    float hg = vadHushGain_;
    float* delaySlot = dryDelayL_[drySlot_];
    for (size_t i = 0; i < kFrame; ++i) {
        hg += hushStep;
        const float w = tmpOutL_[i] * kFromRnn * hg;
        const float d = delaySlot[i];
        delaySlot[i] = mono[i];
        mono[i] = w * wet + d * dry;
    }
    drySlot_ = (drySlot_ + 1) % kLatencyFrames;
    vadHushGain_ = targetHush;
}

void NeuralVoiceDenoiser::process480RnnStereo(float* left, float* right, float strength) {
    ensureRnnLeft();
    ensureRnnRight();
    if (!stL_ || !stR_) return;

    const float s = clampFinite(strength, 0.0f, 1.0f, 0.85f);
    for (size_t i = 0; i < kFrame; ++i) {
        const float lv = isFiniteFloatBits(left[i]) ? left[i] : 0.0f;
        const float rv = isFiniteFloatBits(right[i]) ? right[i] : 0.0f;
        tmpInL_[i] = lv * kToRnn;
        tmpInR_[i] = rv * kToRnn;
    }
    const float vad = std::max(
        rnnoise_process_frame(stL_, tmpOutL_, tmpInL_),
        rnnoise_process_frame(stR_, tmpOutR_, tmpInR_));

    if (vad >= 0.20f) vadHoldFrames_ = 18.0f;
    else if (vadHoldFrames_ > 0.0f) vadHoldFrames_ -= 1.0f;
    const float extraAmt = std::clamp((s - 0.70f) / 0.30f, 0.0f, 1.0f);
    const float targetHush = (vadHoldFrames_ > 0.0f || vad >= 0.12f) ? 1.0f : (1.0f - 0.78f * extraAmt);

    const float dry = (s >= 0.99f) ? 0.0f : std::pow(1.0f - s, 2.5f);
    const float wet = 1.0f - dry;

    const float hushStep = (targetHush - vadHushGain_) / static_cast<float>(kFrame);
    float hg = vadHushGain_;
    float* delaySlotL = dryDelayL_[drySlot_];
    float* delaySlotR = dryDelayR_[drySlot_];
    for (size_t i = 0; i < kFrame; ++i) {
        hg += hushStep;
        const float wL = tmpOutL_[i] * kFromRnn * hg;
        const float wR = tmpOutR_[i] * kFromRnn * hg;
        const float dL = delaySlotL[i];
        const float dR = delaySlotR[i];
        delaySlotL[i] = left[i];
        delaySlotR[i] = right[i];
        left[i] = wL * wet + dL * dry;
        right[i] = wR * wet + dR * dry;
    }
    drySlot_ = (drySlot_ + 1) % kLatencyFrames;
    vadHushGain_ = targetHush;
}

void NeuralVoiceDenoiser::process480Mono(float* mono, float strength) {
    requestDfInit(false, strength);

    BssDfState* df = dfL_.load(std::memory_order_acquire);
    if (!df) {
        process480RnnMono(mono, strength);
        std::memcpy(crossfadePrevL_, mono, kFrame * sizeof(float));
        return;
    }

    if (std::fabs(strength - lastAppliedStrengthL_) > 0.003f) {
        applyDfParams(df, strength);
        lastAppliedStrengthL_ = strength;
    }

    lastSnrDb_ = dfApi().process(df, mono, tmpOutL_);

    if (!dfSwappedL_) {
        // One-time seamless 10ms crossfade from RNNoise warmup -> DeepFilterNet 3
        dfSwappedL_ = true;
        for (size_t i = 0; i < kFrame; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kFrame);
            mono[i] = crossfadePrevL_[i] * (1.0f - t) + tmpOutL_[i] * t;
        }
    } else {
        std::memcpy(mono, tmpOutL_, kFrame * sizeof(float));
    }
}

void NeuralVoiceDenoiser::process480Stereo(float* left, float* right, float strength) {
    requestDfInit(true, strength);

    BssDfState* dfL = dfL_.load(std::memory_order_acquire);
    BssDfState* dfR = dfR_.load(std::memory_order_acquire);
    if (!dfL || !dfR) {
        process480RnnStereo(left, right, strength);
        std::memcpy(crossfadePrevL_, left, kFrame * sizeof(float));
        std::memcpy(crossfadePrevR_, right, kFrame * sizeof(float));
        return;
    }

    if (std::fabs(strength - lastAppliedStrengthL_) > 0.003f) {
        applyDfParams(dfL, strength);
        lastAppliedStrengthL_ = strength;
    }
    if (std::fabs(strength - lastAppliedStrengthR_) > 0.003f) {
        applyDfParams(dfR, strength);
        lastAppliedStrengthR_ = strength;
    }

    const float snrL = dfApi().process(dfL, left, tmpOutL_);
    const float snrR = dfApi().process(dfR, right, tmpOutR_);
    lastSnrDb_ = std::max(snrL, snrR);

    if (!dfSwappedR_) {
        dfSwappedR_ = true;
        for (size_t i = 0; i < kFrame; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kFrame);
            left[i] = crossfadePrevL_[i] * (1.0f - t) + tmpOutL_[i] * t;
            right[i] = crossfadePrevR_[i] * (1.0f - t) + tmpOutR_[i] * t;
        }
    } else {
        std::memcpy(left, tmpOutL_, kFrame * sizeof(float));
        std::memcpy(right, tmpOutR_, kFrame * sizeof(float));
    }
}

void NeuralVoiceDenoiser::process(float* buf, size_t frames, float strength) {
    strength = clampFinite(strength, 0.0f, 1.0f, 0.0f);
    if (!buf || frames == 0 || strength <= 0.01f) return;

    // Measure L/R and Mid/Side energy once so:
    //  1) All physical microphones (`preferMonoVoice_ == true`) ALWAYS run a SINGLE DeepFilterNet 3 model
    //     (halves CPU & RAM, and handles both dual-mono USB mics AND single-input 1-sided XLR interfaces without -6 dB loss!)
    //  2) Non-mic stereo channels with correlated L/R (sideRms < 15% of midRms or tiny noise) also avoid wasteful 2x inference!
    double sumL2 = 0.0, sumR2 = 0.0, sumMid2 = 0.0, sumSide2 = 0.0;
    for (size_t i = 0; i < frames; i += 2) {
        const float l = buf[i * 2];
        const float r = buf[i * 2 + 1];
        const float m = 0.5f * (l + r);
        const float s = 0.5f * (l - r);
        sumL2 += static_cast<double>(l * l);
        sumR2 += static_cast<double>(r * r);
        sumMid2 += static_cast<double>(m * m);
        sumSide2 += static_cast<double>(s * s);
    }
    const double invN = 2.0 / static_cast<double>(std::max<size_t>(frames, 1));
    const float lRms = static_cast<float>(std::sqrt(sumL2 * invN));
    const float rRms = static_cast<float>(std::sqrt(sumR2 * invN));
    const float midRms = static_cast<float>(std::sqrt(sumMid2 * invN));
    const float sideRms = static_cast<float>(std::sqrt(sumSide2 * invN));

    const bool preferMono = preferMonoVoice_.load(std::memory_order_relaxed);
    // Latch stereo cleanly once true stereo content is detected on non-mic channels to prevent rapid mono/stereo flapping
    if (!preferMono && sideRms >= 0.008f && sideRms >= 0.18f * midRms) {
        stereoLatched_ = true;
    }
    const bool isMono = preferMono || !stereoLatched_;

    // Choose target mono downmix weights (avoids -6 dB drop on 1-sided XLR interfaces where only L or R is wired)
    float tgtWL = 0.5f, tgtWR = 0.5f;
    if (isMono) {
        if (lRms > 1e-5f && rRms < 0.05f * lRms) {
            tgtWL = 1.0f; tgtWR = 0.0f;
        } else if (rRms > 1e-5f && lRms < 0.05f * rRms) {
            tgtWL = 0.0f; tgtWR = 1.0f;
        }
    }

    // Zero-overhead direct fast path for exact 48 kHz + 480-frame (10ms) blocks (our engine's native rate/block!)
    const bool is48k = std::fabs(sampleRate_ - 48000.0f) < 1.0f;
    if (is48k && frames == kFrame && inFifoL_.empty() && outFifoL_.empty()) {
        if (isMono) {
            float mono[kFrame];
            const float stepL = (tgtWL - smoothWL_) / static_cast<float>(kFrame);
            const float stepR = (tgtWR - smoothWR_) / static_cast<float>(kFrame);
            for (size_t i = 0; i < kFrame; ++i) {
                smoothWL_ += stepL;
                smoothWR_ += stepR;
                mono[i] = smoothWL_ * buf[i * 2] + smoothWR_ * buf[i * 2 + 1];
            }
            smoothWL_ = tgtWL;
            smoothWR_ = tgtWR;
            process480Mono(mono, strength);
            for (size_t i = 0; i < kFrame; ++i) {
                buf[i * 2] = mono[i];
                buf[i * 2 + 1] = mono[i];
            }
        } else {
            float lBuf[kFrame], rBuf[kFrame];
            for (size_t i = 0; i < kFrame; ++i) {
                lBuf[i] = buf[i * 2];
                rBuf[i] = buf[i * 2 + 1];
            }
            process480Stereo(lBuf, rBuf, strength);
            for (size_t i = 0; i < kFrame; ++i) {
                buf[i * 2] = lBuf[i];
                buf[i * 2 + 1] = rBuf[i];
            }
        }
        return;
    }

    // General path for arbitrary buffer sizes (128, 256, 512, 960) and non-48 kHz engine sample rates (44.1 / 96 kHz)
    const float* srcPtr = buf;
    size_t srcFrames = frames;
    if (!is48k) {
        srcFrames = inResampler_.process(buf, frames, rsInBuf_);
        srcPtr = rsInBuf_.data();
    }

    const size_t oldSz = inFifoL_.size();
    inFifoL_.resize(oldSz + srcFrames);
    inFifoR_.resize(oldSz + srcFrames);
    for (size_t i = 0; i < srcFrames; ++i) {
        inFifoL_[oldSz + i] = srcPtr[i * 2];
        inFifoR_[oldSz + i] = srcPtr[i * 2 + 1];
    }

    // Pre-prime output FIFO by 1 hop on first non-480 block so smaller block sizes (128/256) never hit a 1-block dropout!
    if (!outFifoPrimed_) {
        outFifoPrimed_ = true;
        if (frames != kFrame || !is48k) {
            outFifoL_.assign(kFrame, 0.0f);
            outFifoR_.assign(kFrame, 0.0f);
        }
    }

    while (inFifoL_.size() >= kFrame) {
        float lBuf[kFrame], rBuf[kFrame];
        std::memcpy(lBuf, inFifoL_.data(), kFrame * sizeof(float));
        std::memcpy(rBuf, inFifoR_.data(), kFrame * sizeof(float));
        inFifoL_.erase(inFifoL_.begin(), inFifoL_.begin() + kFrame);
        inFifoR_.erase(inFifoR_.begin(), inFifoR_.begin() + kFrame);

        if (isMono) {
            const float stepL = (tgtWL - smoothWL_) / static_cast<float>(kFrame);
            const float stepR = (tgtWR - smoothWR_) / static_cast<float>(kFrame);
            for (size_t i = 0; i < kFrame; ++i) {
                smoothWL_ += stepL;
                smoothWR_ += stepR;
                lBuf[i] = smoothWL_ * lBuf[i] + smoothWR_ * rBuf[i];
            }
            smoothWL_ = tgtWL;
            smoothWR_ = tgtWR;
            process480Mono(lBuf, strength);
            std::memcpy(rBuf, lBuf, kFrame * sizeof(float));
        } else {
            process480Stereo(lBuf, rBuf, strength);
        }

        if (is48k) {
            const size_t outOld = outFifoL_.size();
            outFifoL_.resize(outOld + kFrame);
            outFifoR_.resize(outOld + kFrame);
            std::memcpy(outFifoL_.data() + outOld, lBuf, kFrame * sizeof(float));
            std::memcpy(outFifoR_.data() + outOld, rBuf, kFrame * sizeof(float));
        } else {
            float interleaved48[kFrame * 2];
            for (size_t i = 0; i < kFrame; ++i) {
                interleaved48[i * 2] = lBuf[i];
                interleaved48[i * 2 + 1] = rBuf[i];
            }
            const size_t outRsFrames = outResampler_.process(interleaved48, kFrame, rsOutBuf_);
            const size_t outOld = outFifoL_.size();
            outFifoL_.resize(outOld + outRsFrames);
            outFifoR_.resize(outOld + outRsFrames);
            for (size_t i = 0; i < outRsFrames; ++i) {
                outFifoL_[outOld + i] = rsOutBuf_[i * 2];
                outFifoR_[outOld + i] = rsOutBuf_[i * 2 + 1];
            }
        }
    }

    if (outFifoL_.size() >= frames) {
        for (size_t i = 0; i < frames; ++i) {
            buf[i * 2] = outFifoL_[i];
            buf[i * 2 + 1] = outFifoR_[i];
        }
        outFifoL_.erase(outFifoL_.begin(), outFifoL_.begin() + frames);
        outFifoR_.erase(outFifoR_.begin(), outFifoR_.begin() + frames);
    } else {
        std::memset(buf, 0, frames * 2 * sizeof(float));
    }
}

} // namespace bss
