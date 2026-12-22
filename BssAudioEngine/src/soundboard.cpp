#include "soundboard.h"
#include "resampler.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace bss {

namespace {
inline bool isFiniteFloatBits(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

inline float clampFinite(float v, float lo, float hi, float fallback) {
    if (!isFiniteFloatBits(v)) return fallback;
    return std::clamp(v, lo, hi);
}
} // namespace

SoundboardEngine::SoundboardEngine(int engineSampleRate) : engineSampleRate_(engineSampleRate) {
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        mfInitialized_ = true;
    }
}

SoundboardEngine::~SoundboardEngine() {
    stopAll();
    if (mfInitialized_) {
        MFShutdown();
    }
}

bool SoundboardEngine::decodeAudioFile(const std::wstring& path, std::vector<float>& outStereo, int targetSampleRate) {
    outStereo.clear();
    if (path.empty()) return false;

    // RAII COM guard declared FIRST so CoUninitialize() runs strictly AFTER all ComPtrs release!
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        return false;
    }

    // Request 32-bit IEEE float PCM decoded audio
    ComPtr<IMFMediaType> partialType;
    hr = MFCreateMediaType(&partialType);
    if (SUCCEEDED(hr)) {
        partialType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        partialType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partialType.Get());
    }
    if (FAILED(hr)) {
        // Fallback to 16-bit PCM
        partialType.Reset();
        if (SUCCEEDED(MFCreateMediaType(&partialType))) {
            partialType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            partialType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partialType.Get());
        }
    }

    ComPtr<IMFMediaType> actualType;
    if (SUCCEEDED(hr)) {
        hr = reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actualType);
    }
    if (FAILED(hr) || !actualType) {
        return false;
    }

    UINT32 channels = 2;
    UINT32 sampleRate = 48000;
    UINT32 bitsPerSample = 32;
    GUID subtype = MFAudioFormat_Float;
    actualType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    actualType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate);
    actualType->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bitsPerSample);
    actualType->GetGUID(MF_MT_SUBTYPE, &subtype);
    const bool isFloat = (subtype == MFAudioFormat_Float);

    if (sampleRate < 8000 || sampleRate > 384000 || channels == 0 || channels > 32) {
        return false;
    }

    // Limit max soundboard clip length to 5 minutes (~57MB RAM) to stay lightweight & safe
    const size_t maxSrcFrames = static_cast<size_t>(sampleRate) * 300;
    std::vector<float> srcStereo;
    srcStereo.reserve(std::min<size_t>(static_cast<size_t>(sampleRate) * 4, 2000000));

    while (srcStereo.size() / 2 < maxSrcFrames) {
        DWORD streamFlags = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
            0, nullptr, &streamFlags, nullptr, &sample);

        if (FAILED(hr) || (streamFlags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!sample) continue;

        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer) continue;

        BYTE* data = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(buffer->Lock(&data, nullptr, &len)) && data && len > 0) {
            const uint32_t bps = bitsPerSample / 8;
            const uint32_t frameBytes = bps * channels;
            const size_t frames = frameBytes > 0 ? (len / frameBytes) : 0;

            for (size_t f = 0; f < frames; ++f) {
                const BYTE* fp = data + f * frameBytes;
                float l = 0.0f, r = 0.0f;
                auto rd = [&](const BYTE* p) -> float {
                    if (isFloat && bitsPerSample == 32) {
                        float v = 0.0f;
                        std::memcpy(&v, p, sizeof(float));
                        return isFiniteFloatBits(v) ? v : 0.0f;
                    }
                    if (bitsPerSample == 16) {
                        int16_t v = 0;
                        std::memcpy(&v, p, sizeof(int16_t));
                        return static_cast<float>(v) / 32768.0f;
                    }
                    if (bitsPerSample == 24) {
                        int32_t v = (static_cast<int32_t>(p[0])) |
                                    (static_cast<int32_t>(p[1]) << 8) |
                                    (static_cast<int32_t>(static_cast<int8_t>(p[2])) << 16);
                        return static_cast<float>(v) / 8388608.0f;
                    }
                    if (bitsPerSample == 32) {
                        int32_t v = 0;
                        std::memcpy(&v, p, sizeof(int32_t));
                        return static_cast<float>(v) / 2147483648.0f;
                    }
                    return 0.0f;
                };
                if (channels == 1) {
                    l = r = rd(fp);
                } else if (channels == 2) {
                    l = rd(fp);
                    r = rd(fp + bps);
                } else if (channels == 4) {
                    // Quadraphonic (FL, FR, RL, RR) downmix
                    l = std::clamp((rd(fp) + rd(fp + 2 * bps) * 0.5f) * 0.7071f, -1.0f, 1.0f);
                    r = std::clamp((rd(fp + bps) + rd(fp + 3 * bps) * 0.5f) * 0.7071f, -1.0f, 1.0f);
                } else {
                    // Clean surround downmix (5.1/7.1) with headroom scaling
                    l = rd(fp);
                    r = rd(fp + bps);
                    if (channels >= 3) {
                        const float c = rd(fp + 2 * bps) * 0.7071f;
                        l += c;
                        r += c;
                    }
                    if (channels >= 6) {
                        l += rd(fp + 4 * bps) * 0.5f;
                        r += rd(fp + 5 * bps) * 0.5f;
                    }
                    if (channels >= 8) {
                        l += rd(fp + 6 * bps) * 0.5f;
                        r += rd(fp + 7 * bps) * 0.5f;
                    }
                    l = std::clamp(l * 0.7071f, -1.0f, 1.0f);
                    r = std::clamp(r * 0.7071f, -1.0f, 1.0f);
                }
                srcStereo.push_back(l);
                srcStereo.push_back(r);
            }
            buffer->Unlock();
        }
    }

    if (srcStereo.empty()) return false;

    if (static_cast<int>(sampleRate) == targetSampleRate) {
        outStereo = std::move(srcStereo);
    } else {
        StereoResampler rs;
        rs.reset(static_cast<double>(sampleRate), static_cast<double>(targetSampleRate));
        rs.process(srcStereo.data(), srcStereo.size() / 2, outStereo);
    }

    return !outStereo.empty();
}

bool SoundboardEngine::loadPad(int32_t padId, const std::wstring& filePath, float volume, int32_t playMode,
                               float trimStartSec, float trimEndSec, float fadeInSec, float fadeOutSec) {
    const float safeVol = clampFinite(volume, 0.0f, 2.0f, 1.0f);
    const float safeTrimStart = clampFinite(trimStartSec, 0.0f, 3600.0f, 0.0f);
    const float safeTrimEnd = clampFinite(trimEndSec, 0.0f, 3600.0f, 0.0f);
    const float safeFadeIn = clampFinite(fadeInSec, 0.0f, 300.0f, 0.0f);
    const float safeFadeOut = clampFinite(fadeOutSec, 0.0f, 300.0f, 0.0f);

    auto applyTrimAndFade = [&](DecodedSoundPad& p) {
        p.volume = safeVol;
        p.playMode = playMode;
        const size_t sr = static_cast<size_t>(std::max(engineSampleRate_, 8000));
        size_t sFrame = safeTrimStart > 0.0f ? static_cast<size_t>(safeTrimStart * sr) : 0;
        size_t eFrame = safeTrimEnd > 0.0f ? static_cast<size_t>(safeTrimEnd * sr) : p.totalFrames;
        if (sFrame >= p.totalFrames) sFrame = 0;
        if (eFrame <= sFrame || eFrame > p.totalFrames) eFrame = p.totalFrames;
        p.trimStartFrame = sFrame;
        p.trimEndFrame = eFrame;
        const size_t len = eFrame > sFrame ? (eFrame - sFrame) : 1;
        p.fadeInFrames = std::min(len / 2, safeFadeIn > 0.0f ? static_cast<size_t>(safeFadeIn * sr) : 0);
        p.fadeOutFrames = std::min(len / 2, safeFadeOut > 0.0f ? static_cast<size_t>(safeFadeOut * sr) : 0);
    };

    // If pad already loaded with exact same file path, just update trim/fade/volume/mode without re-decoding
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = pads_.find(padId);
        if (it != pads_.end() && it->second->filePath == filePath) {
            applyTrimAndFade(*it->second);
            for (auto& v : voices_) {
                if (v.padId == padId) {
                    v.volume = it->second->volume;
                    v.loop = (playMode == BSS_PLAY_LOOP);
                }
            }
            return true;
        }
    }

    std::vector<float> pcm;
    if (!decodeAudioFile(filePath, pcm, engineSampleRate_)) {
        return false;
    }

    auto pad = std::make_shared<DecodedSoundPad>();
    pad->padId = padId;
    pad->filePath = filePath;
    pad->totalFrames = pcm.size() / 2;
    pad->stereoPcm = std::move(pcm);
    applyTrimAndFade(*pad);

    std::lock_guard<std::mutex> lk(mutex_);
    pads_[padId] = std::move(pad);
    return true;
}

int32_t SoundboardEngine::getWaveform(int32_t padId, float* outPeaks, int32_t peakCount, float* outDurationSec) {
    if (!outPeaks || peakCount <= 0) return 0;
    std::shared_ptr<const DecodedSoundPad> padPtr;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = pads_.find(padId);
        if (it != pads_.end()) padPtr = it->second;
    }
    if (!padPtr || padPtr->totalFrames == 0) {
        if (outDurationSec) *outDurationSec = 0.0f;
        return 0;
    }

    // Lock-free waveform peak scan so real-time renderAdd() never drops a soundboard block!
    const auto& pad = *padPtr;
    if (outDurationSec) {
        *outDurationSec = engineSampleRate_ > 0
            ? static_cast<float>(pad.totalFrames) / static_cast<float>(engineSampleRate_)
            : 0.0f;
    }

    const size_t total = pad.totalFrames;
    const float* pcm = pad.stereoPcm.data();
    for (int32_t b = 0; b < peakCount; ++b) {
        const size_t start = (static_cast<size_t>(b) * total) / static_cast<size_t>(peakCount);
        const size_t end = std::max(start + 1, (static_cast<size_t>(b + 1) * total) / static_cast<size_t>(peakCount));
        const size_t clampedEnd = std::min(end, total);
        const size_t step = std::max<size_t>(1, (clampedEnd - start) / 64);
        float pk = 0.0f;
        for (size_t f = start; f < clampedEnd; f += step) {
            const float a = std::max(std::fabs(pcm[f * 2]), std::fabs(pcm[f * 2 + 1]));
            if (a > pk) pk = a;
        }
        outPeaks[b] = std::min(pk, 1.0f);
    }
    return peakCount;
}

void SoundboardEngine::unloadPad(int32_t padId) {
    std::lock_guard<std::mutex> lk(mutex_);
    voices_.erase(
        std::remove_if(voices_.begin(), voices_.end(), [&](const ActiveVoice& v) { return v.padId == padId; }),
        voices_.end());
    activeVoiceCount_.store(static_cast<int32_t>(voices_.size()), std::memory_order_release);
    pads_.erase(padId);
}

bool SoundboardEngine::triggerPad(int32_t padId) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = pads_.find(padId);
    if (it == pads_.end() || !it->second || it->second->totalFrames == 0) return false;

    const auto& pad = it->second;
    const size_t stopFadeFrames = static_cast<size_t>(std::max(engineSampleRate_, 8000) * 6 / 1000); // 6ms click-free fade

    if (pad->playMode == BSS_PLAY_TOGGLE) {
        bool wasPlaying = false;
        for (auto& v : voices_) {
            if (v.padId == padId && !v.stopping) {
                v.stopping = true;
                v.stopFadeRemaining = stopFadeFrames;
                v.stopFadeTotal = stopFadeFrames;
                wasPlaying = true;
            }
        }
        if (wasPlaying) return true;
    } else if (pad->playMode == BSS_PLAY_RESTART || pad->playMode == BSS_PLAY_LOOP) {
        for (auto& v : voices_) {
            if (v.padId == padId && !v.stopping) {
                v.stopping = true;
                v.stopFadeRemaining = stopFadeFrames;
                v.stopFadeTotal = stopFadeFrames;
            }
        }
    }

    // Cap polyphony at 16 simultaneous voices
    if (voices_.size() >= 16) {
        voices_.erase(voices_.begin());
    }

    ActiveVoice v;
    v.padId = padId;
    v.pad = pad;
    v.cursorFrame = pad->trimStartFrame;
    v.volume = pad->volume;
    v.loop = (pad->playMode == BSS_PLAY_LOOP);
    voices_.push_back(std::move(v));
    activeVoiceCount_.store(static_cast<int32_t>(voices_.size()), std::memory_order_release);
    return true;
}

void SoundboardEngine::stopPad(int32_t padId) {
    std::lock_guard<std::mutex> lk(mutex_);
    const size_t stopFadeFrames = static_cast<size_t>(std::max(engineSampleRate_, 8000) * 6 / 1000);
    for (auto& v : voices_) {
        if (v.padId == padId && !v.stopping) {
            v.stopping = true;
            v.stopFadeRemaining = stopFadeFrames;
            v.stopFadeTotal = stopFadeFrames;
        }
    }
}

void SoundboardEngine::stopAll() {
    std::lock_guard<std::mutex> lk(mutex_);
    const size_t stopFadeFrames = static_cast<size_t>(std::max(engineSampleRate_, 8000) * 6 / 1000);
    for (auto& v : voices_) {
        if (!v.stopping) {
            v.stopping = true;
            v.stopFadeRemaining = stopFadeFrames;
            v.stopFadeTotal = stopFadeFrames;
        }
    }
}

void SoundboardEngine::renderAdd(float* outInterleavedStereo, size_t frames) {
    std::unique_lock<std::mutex> lk(mutex_, std::try_to_lock);
    if (!lk.owns_lock() || voices_.empty()) return;

    for (auto it = voices_.begin(); it != voices_.end();) {
        auto& v = *it;
        if (!v.pad || v.pad->totalFrames == 0) {
            it = voices_.erase(it);
            continue;
        }

        const float* src = v.pad->stereoPcm.data();
        const size_t startF = v.pad->trimStartFrame;
        const size_t endF = v.pad->trimEndFrame > startF ? v.pad->trimEndFrame : v.pad->totalFrames;
        const size_t fadeIn = v.pad->fadeInFrames;
        const size_t fadeOut = v.pad->fadeOutFrames;
        const float vol = v.volume;

        if (v.cursorFrame < startF) v.cursorFrame = startF;

        size_t written = 0;
        bool finished = false;
        while (written < frames) {
            if (v.stopping && v.stopFadeRemaining == 0) {
                finished = true;
                break;
            }
            if (v.cursorFrame >= endF) {
                if (v.loop && !v.stopping) {
                    v.cursorFrame = startF;
                } else {
                    finished = true;
                    break;
                }
            }
            size_t chunk = std::min(frames - written, endF - v.cursorFrame);
            if (v.stopping) {
                chunk = std::min(chunk, v.stopFadeRemaining);
            }
            for (size_t i = 0; i < chunk; ++i) {
                const size_t framePos = v.cursorFrame + i;
                float env = 1.0f;
                if (fadeIn > 0 && framePos < startF + fadeIn) {
                    env *= static_cast<float>(framePos - startF) / static_cast<float>(fadeIn);
                }
                if (fadeOut > 0 && framePos + fadeOut > endF) {
                    env *= static_cast<float>(endF - framePos) / static_cast<float>(fadeOut);
                }
                if (v.stopping && v.stopFadeTotal > 0) {
                    const size_t rem = v.stopFadeRemaining > i ? (v.stopFadeRemaining - i) : 0;
                    env *= static_cast<float>(rem) / static_cast<float>(v.stopFadeTotal);
                }
                const float g = vol * std::clamp(env, 0.0f, 1.0f);
                const size_t dstIdx = (written + i) * 2;
                const size_t srcIdx = framePos * 2;
                outInterleavedStereo[dstIdx] += src[srcIdx] * g;
                outInterleavedStereo[dstIdx + 1] += src[srcIdx + 1] * g;
            }
            v.cursorFrame += chunk;
            written += chunk;
            if (v.stopping) {
                v.stopFadeRemaining = (v.stopFadeRemaining > chunk) ? (v.stopFadeRemaining - chunk) : 0;
                if (v.stopFadeRemaining == 0) {
                    finished = true;
                    break;
                }
            }
        }

        if (finished) {
            it = voices_.erase(it);
        } else {
            ++it;
        }
    }
    activeVoiceCount_.store(static_cast<int32_t>(voices_.size()), std::memory_order_release);
}

int32_t SoundboardEngine::getStates(BssSoundPadState* outStates, int32_t maxCount) {
    if (!outStates || maxCount <= 0) return 0;
    std::lock_guard<std::mutex> lk(mutex_);
    int32_t n = 0;
    for (const auto& [padId, pad] : pads_) {
        if (n >= maxCount) break;
        BssSoundPadState st{};
        st.padId = padId;
        st.durationSec = engineSampleRate_ > 0 ? static_cast<float>(pad->totalFrames) / static_cast<float>(engineSampleRate_) : 0.0f;
        st.isPlaying = 0;
        st.progress = 0.0f;

        const size_t startF = pad->trimStartFrame;
        const size_t endF = pad->trimEndFrame > startF ? pad->trimEndFrame : pad->totalFrames;
        const size_t activeLen = endF > startF ? (endF - startF) : 1;

        for (const auto& v : voices_) {
            if (v.padId == padId && !v.stopping) {
                st.isPlaying = 1;
                if (v.cursorFrame >= startF) {
                    st.progress = std::clamp(static_cast<float>(v.cursorFrame - startF) / static_cast<float>(activeLen), 0.0f, 1.0f);
                }
                break;
            }
        }
        outStates[n++] = st;
    }
    return n;
}

} // namespace bss
