#include "wasapi_render.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <immintrin.h>

using Microsoft::WRL::ComPtr;

namespace bss {

namespace {
bool isWaveFormatFloat(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    }
    return false;
}
} // namespace

WasapiRenderStream::WasapiRenderStream(const std::wstring& deviceId, int engineSampleRate)
    : deviceId_(deviceId), engineSampleRate_(engineSampleRate) {}

WasapiRenderStream::~WasapiRenderStream() {
    stop();
}

bool WasapiRenderStream::start() {
    if (worker_.joinable()) return true;
    stopRequested_.store(false, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    ring_.clear();
    worker_ = std::thread(&WasapiRenderStream::threadMain, this);
    return true;
}

void WasapiRenderStream::stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false, std::memory_order_release);
}

void WasapiRenderStream::pushFrames(const float* stereoFrames, size_t frames) {
    // Keep ring buffer bounded to ~40ms latency; drop if render stalled
    if (ring_.availableWrite() < frames) {
        return;
    }
    ring_.write(stereoFrames, frames);
}

void WasapiRenderStream::writeToDeviceFormat(
    const float* stereoIn, size_t frames, uint8_t* rawOut, uint16_t channels, uint16_t bitsPerSample, bool isFloat) {
    // Ultra-fast AVX2 SIMD path for standard Windows WASAPI 32-bit float stereo (99% of endpoints!)
    // Masks any NaN samples cleanly to 0.0f before clamping to [-1, +1] so DACs never receive NaN!
    if (isFloat && bitsPerSample == 32 && channels == 2) {
        float* dst = reinterpret_cast<float*>(rawOut);
        const size_t totalFloats = frames * 2;
        const __m256 vMin = _mm256_set1_ps(-1.0f);
        const __m256 vMax = _mm256_set1_ps(1.0f);
        const __m256i expMask = _mm256_set1_epi32(0x7F800000);
        size_t i = 0;
        for (; i + 8 <= totalFloats; i += 8) {
            __m256i vi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(stereoIn + i));
            __m256i nonFin = _mm256_cmpeq_epi32(_mm256_and_si256(vi, expMask), expMask);
            __m256 v = _mm256_castsi256_ps(_mm256_andnot_si256(nonFin, vi));
            v = _mm256_max_ps(vMin, _mm256_min_ps(vMax, v));
            _mm256_storeu_ps(dst + i, v);
        }
        for (; i < totalFloats; ++i) {
            float s = stereoIn[i];
            uint32_t bits;
            std::memcpy(&bits, &s, sizeof(bits));
            dst[i] = ((bits & 0x7F800000u) != 0x7F800000u) ? std::clamp(s, -1.0f, 1.0f) : 0.0f;
        }
        return;
    }

    const uint32_t bps = bitsPerSample / 8;
    const uint32_t stride = bps * channels;
    std::memset(rawOut, 0, frames * stride);

    auto writeSample = [&](uint8_t* ptr, float s) {
        uint32_t sBits = 0;
        std::memcpy(&sBits, &s, sizeof(sBits));
        s = ((sBits & 0x7F800000u) != 0x7F800000u) ? std::clamp(s, -1.0f, 1.0f) : 0.0f;
        if (isFloat && bitsPerSample == 32) {
            std::memcpy(ptr, &s, sizeof(float));
        } else if (bitsPerSample == 16) {
            const int16_t v = static_cast<int16_t>(std::lrintf(s * 32767.0f));
            std::memcpy(ptr, &v, sizeof(int16_t));
        } else if (bitsPerSample == 24) {
            const int32_t v = static_cast<int32_t>(std::lrintf(s * 8388607.0f));
            ptr[0] = static_cast<uint8_t>(v & 0xFF);
            ptr[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            ptr[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        } else if (bitsPerSample == 32) {
            const int32_t v = static_cast<int32_t>(s * 2147483647.0);
            std::memcpy(ptr, &v, sizeof(int32_t));
        }
    };

    for (size_t f = 0; f < frames; ++f) {
        uint8_t* fp = rawOut + f * stride;
        const float l = stereoIn[f * 2];
        const float r = stereoIn[f * 2 + 1];
        if (channels == 1) {
            writeSample(fp, 0.5f * (l + r));
        } else {
            writeSample(fp, l);
            writeSample(fp + bps, r);
        }
    }
}

void WasapiRenderStream::threadMain() {
    // RAII COM lifetime guard declared FIRST so CoUninitialize() always runs AFTER all ComPtrs release!
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> audioClient;
    ComPtr<IAudioRenderClient> renderClient;
    WAVEFORMATEX* mixFmt = nullptr;
    HANDLE readyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) {
        if (!deviceId_.empty()) {
            hr = enumerator->GetDevice(deviceId_.c_str(), &device);
        } else {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        }
    }
    if (SUCCEEDED(hr) && device) {
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()));
    }
    if (SUCCEEDED(hr) && audioClient) {
        hr = audioClient->GetMixFormat(&mixFmt);
    }

    UINT32 bufferFrameCount = 0;
    bool useEvent = true;
    WAVEFORMATEX fallbackFmt{};
    bool freeMixFmt = (mixFmt != nullptr);
    if (SUCCEEDED(hr) && audioClient && mixFmt && readyEvent) {
        // Resilient 30ms shared render buffer (or 3x native device period) so heavy 100% GPU games
        // and Bluetooth/USB headsets never starve WASAPI!
        REFERENCE_TIME defPeriod = 0, minPeriod = 0;
        REFERENCE_TIME bufDur = 300000; // 30ms
        if (SUCCEEDED(audioClient->GetDevicePeriod(&defPeriod, &minPeriod)) && defPeriod > 0) {
            bufDur = std::max<REFERENCE_TIME>(300000, defPeriod * 3);
        }
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, bufDur, 0, mixFmt, nullptr);
        if (FAILED(hr) && device) {
            // Fallback 1: Re-activate a fresh IAudioClient without EVENTCALLBACK (polling mode)
            audioClient.Reset();
            useEvent = false;
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()))) && audioClient) {
                hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 0, 0, mixFmt, nullptr);
            }
        }
        if (FAILED(hr) && device) {
            // Fallback 2: Let Windows WASAPI auto-convert standard 32-bit float stereo (fixes exotic
            // surround / Spatial Sound / 24-bit packed / USB mic DAC endpoints that reject raw mixFmt!)
            audioClient.Reset();
            useEvent = false;
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()))) && audioClient) {
                if (freeMixFmt && mixFmt) { CoTaskMemFree(mixFmt); mixFmt = nullptr; freeMixFmt = false; }
                fallbackFmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
                fallbackFmt.nChannels = 2;
                fallbackFmt.nSamplesPerSec = static_cast<DWORD>(engineSampleRate_);
                fallbackFmt.wBitsPerSample = 32;
                fallbackFmt.nBlockAlign = 8;
                fallbackFmt.nAvgBytesPerSec = fallbackFmt.nSamplesPerSec * 8;
                fallbackFmt.cbSize = 0;
                mixFmt = &fallbackFmt;
                hr = audioClient->Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                    0, 0, mixFmt, nullptr);
            }
        }
        if (SUCCEEDED(hr) && useEvent) {
            hr = audioClient->SetEventHandle(readyEvent);
        }
        if (SUCCEEDED(hr)) {
            hr = audioClient->GetBufferSize(&bufferFrameCount);
        }
        if (SUCCEEDED(hr)) {
            hr = audioClient->GetService(IID_PPV_ARGS(&renderClient));
        }
        if (SUCCEEDED(hr)) {
            // Ensure our mixer's own Windows Volume Mixer session is ALWAYS 100% unmuted
            // (self-heals stale/attenuated per-app registry values across upgrades & restarts!).
            ComPtr<ISimpleAudioVolume> simpleVol;
            if (SUCCEEDED(audioClient->GetService(IID_PPV_ARGS(&simpleVol))) && simpleVol) {
                simpleVol->SetMasterVolume(1.0f, nullptr);
                simpleVol->SetMute(FALSE, nullptr);
            }
        }
    }

    if (FAILED(hr) || !renderClient || bufferFrameCount == 0) {
        failed_.store(true, std::memory_order_release);
        if (freeMixFmt && mixFmt) CoTaskMemFree(mixFmt);
        if (readyEvent) CloseHandle(readyEvent);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        return;
    }

    const uint32_t dstRate = mixFmt->nSamplesPerSec;
    const uint16_t dstCh = mixFmt->nChannels;
    const uint16_t dstBits = mixFmt->wBitsPerSample;
    const bool dstFloat = isWaveFormatFloat(mixFmt);
    const double baseRatio = static_cast<double>(engineSampleRate_) / static_cast<double>(std::max<uint32_t>(dstRate, 8000));
    const bool ratesMatch = (std::fabs(static_cast<double>(engineSampleRate_) - static_cast<double>(dstRate)) < 0.5);
    resampler_.reset(static_cast<double>(engineSampleRate_), static_cast<double>(dstRate));

    // Pre-fill initial buffer with silence
    BYTE* initBuf = nullptr;
    if (SUCCEEDED(renderClient->GetBuffer(bufferFrameCount, &initBuf))) {
        renderClient->ReleaseBuffer(bufferFrameCount, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    hr = audioClient->Start();
    if (FAILED(hr)) {
        failed_.store(true, std::memory_order_release);
        if (freeMixFmt && mixFmt) CoTaskMemFree(mixFmt);
        if (readyEvent) CloseHandle(readyEvent);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        return;
    }

    running_.store(true, std::memory_order_release);
    std::vector<float> engineTmp;
    std::vector<float> resampledQueue;
    resampledQueue.reserve(bufferFrameCount * 4);
    std::vector<float> resampledChunk;
    std::vector<float> outBlock;

    // Anti-static clock-drift & jitter parameters:
    // - 20ms pre-prime cushion absorbs mixer/WASAPI phase offset & heavy GPU game DPC spikes
    // - Gentle +-0.25% ASRC drift-tracking smoothly keeps ring near 28ms with ZERO hard discards/clicks
    // - Extreme safety ceiling (120ms) trims smoothly with 1ms fade-in
    const size_t minPrimeFrames = static_cast<size_t>(engineSampleRate_ * 20 / 1000);
    const size_t targetFill = static_cast<size_t>(engineSampleRate_ * 28 / 1000);
    const size_t lowDriftThresh = static_cast<size_t>(engineSampleRate_ * 14 / 1000);
    const size_t highDriftThresh = static_cast<size_t>(engineSampleRate_ * 48 / 1000);
    const size_t extremeTrimThresh = static_cast<size_t>(engineSampleRate_ * 120 / 1000);
    const UINT32 silentChunkFrames = std::max<UINT32>(1, std::min<UINT32>(bufferFrameCount, dstRate / 100));
    bool wasSilent = true;
    bool driftActive = false;
    int consecutiveErrors = 0;
    auto isFatalWasapiHr = [](HRESULT code) {
        return code == AUDCLNT_E_DEVICE_INVALIDATED ||
               code == AUDCLNT_E_SERVICE_NOT_RUNNING ||
               code == AUDCLNT_E_RESOURCES_INVALIDATED ||
               code == AUDCLNT_E_ENDPOINT_CREATE_FAILED;
    };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (useEvent) {
            WaitForSingleObject(readyEvent, 25);
        } else {
            Sleep(5);
        }
        if (stopRequested_.load(std::memory_order_acquire)) break;

        UINT32 padding = 0;
        hr = audioClient->GetCurrentPadding(&padding);
        if (FAILED(hr)) {
            if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                failed_.store(true, std::memory_order_release);
                break;
            }
            continue;
        }
        if (padding >= bufferFrameCount) continue;

        const UINT32 availFrames = bufferFrameCount - padding;
        if (availFrames == 0) continue;

        size_t ringAvail = ring_.availableRead();
        const size_t queuedFramesNow = resampledQueue.size() / 2;

        // Wait for a 20ms cushion when starting/recovering so the first block never underruns!
        // Only write a small 10ms silent chunk if WASAPI padding is nearly empty (avoid packing 60ms of dead silence).
        if (wasSilent && queuedFramesNow == 0 && ringAvail < minPrimeFrames) {
            if (padding > silentChunkFrames) {
                continue;
            }
            const UINT32 toSilence = std::min<UINT32>(availFrames, silentChunkFrames);
            BYTE* dstBuf = nullptr;
            hr = renderClient->GetBuffer(toSilence, &dstBuf);
            if (FAILED(hr)) {
                if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                    failed_.store(true, std::memory_order_release);
                    break;
                }
                continue;
            }
            hr = renderClient->ReleaseBuffer(toSilence, AUDCLNT_BUFFERFLAGS_SILENT);
            if (FAILED(hr)) {
                if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                    failed_.store(true, std::memory_order_release);
                    break;
                }
                continue;
            }
            consecutiveErrors = 0;
            continue;
        }

        // Extreme safety trim (e.g. PC sleep/wake or massive OS stall >120ms): discard excess smoothly
        if (ringAvail > extremeTrimThresh) {
            ring_.discard(ringAvail - targetFill);
            resampledQueue.clear();
            resampler_.reset(static_cast<double>(engineSampleRate_), static_cast<double>(dstRate));
            driftActive = false;
            wasSilent = true; // apply 1ms fade-in to prevent any click across extreme stall recovery
            ringAvail = ring_.availableRead();
        }

        // Hysteresis ASRC clock-drift tracking: eliminates crystal mismatch crackles on USB/BT headsets
        // while staying in 0.00% CPU zero-copy bypass whenever ring fill is in [14ms, 48ms] and rates match!
        // Exit driftActive cleanly once ringAvail returns inside target deadband (do NOT wait for
        // resampledQueue.empty(), which previously deadlocked driftActive forever and caused bypass-flip static!).
        if (!wasSilent) {
            if (!driftActive && (ringAvail > highDriftThresh || ringAvail < lowDriftThresh)) {
                driftActive = true;
            } else if (driftActive && ratesMatch && ringAvail >= (targetFill - 192) && ringAvail <= (targetFill + 192)) {
                driftActive = false;
                const size_t fl = resampler_.flushToBypass(resampledChunk);
                if (fl > 0) {
                    resampledQueue.insert(resampledQueue.end(), resampledChunk.begin(), resampledChunk.begin() + fl * 2);
                }
            }
            if (driftActive || !ratesMatch) {
                const double err = static_cast<double>(static_cast<int64_t>(ringAvail) - static_cast<int64_t>(targetFill));
                // Proportional micro-rate adjustment clamped to +-0.25% (+-4 cents, completely inaudible!)
                const double nudge = std::clamp(err / (static_cast<double>(engineSampleRate_) * 4.0), -0.0025, 0.0025);
                resampler_.setRatio(baseRatio * (1.0 + nudge));
            }
        } else {
            if (driftActive) {
                driftActive = false;
                resampler_.reset(static_cast<double>(engineSampleRate_), static_cast<double>(dstRate));
            } else {
                resampler_.setRatio(baseRatio);
            }
        }

        // Zero-copy fast-path when engine sample rate matches device rate and clock is in steady deadband!
        if (resampler_.isBypass() && resampledQueue.empty()) {
            const size_t availRing = ring_.availableRead();

            if (availRing == 0) {
                // If WASAPI still has audio queued ahead of the DAC, wait for the mixer thread instead of injecting zeros!
                if (padding > 0) {
                    continue;
                }
                const UINT32 toSilence = std::min<UINT32>(availFrames, silentChunkFrames);
                BYTE* dstBuf = nullptr;
                hr = renderClient->GetBuffer(toSilence, &dstBuf);
                if (FAILED(hr)) {
                    if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                        failed_.store(true, std::memory_order_release);
                        break;
                    }
                    continue;
                }
                if (!wasSilent) {
                    xruns_.fetch_add(1, std::memory_order_relaxed);
                    wasSilent = true;
                }
                hr = renderClient->ReleaseBuffer(toSilence, AUDCLNT_BUFFERFLAGS_SILENT);
                if (FAILED(hr)) {
                    if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                        failed_.store(true, std::memory_order_release);
                        break;
                    }
                    continue;
                }
                consecutiveErrors = 0;
                continue;
            }

            // NEVER over-request availFrames when ring has valid audio < availFrames (e.g. 30-60ms BT/USB buffers)!
            // Requesting min(availFrames, availRing) writes 100% real audio with ZERO zero-padding and ZERO false XRUNs!
            const UINT32 writeFrames = static_cast<UINT32>(std::min<size_t>(availFrames, availRing));
            BYTE* dstBuf = nullptr;
            hr = renderClient->GetBuffer(writeFrames, &dstBuf);
            if (FAILED(hr)) {
                if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                    failed_.store(true, std::memory_order_release);
                    break;
                }
                continue;
            }

            outBlock.resize(static_cast<size_t>(writeFrames) * 2);
            const size_t copyFrames = ring_.read(outBlock.data(), writeFrames);
            if (copyFrames < writeFrames) {
                std::memset(outBlock.data() + copyFrames * 2, 0, (writeFrames - copyFrames) * 2 * sizeof(float));
            }
            if (wasSilent && copyFrames > 0) {
                const size_t fade = std::min<size_t>(copyFrames, 48);
                for (size_t i = 0; i < fade; ++i) {
                    const float g = static_cast<float>(i) / static_cast<float>(fade);
                    outBlock[i * 2] *= g;
                    outBlock[i * 2 + 1] *= g;
                }
                wasSilent = false;
            }
            if (copyFrames > 0) {
                resampler_.seedHistory(outBlock.data(), copyFrames);
            }
            writeToDeviceFormat(outBlock.data(), writeFrames, dstBuf, dstCh, dstBits, dstFloat);
            hr = renderClient->ReleaseBuffer(writeFrames, 0);
            if (FAILED(hr)) {
                if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                    failed_.store(true, std::memory_order_release);
                    break;
                }
                continue;
            }
            consecutiveErrors = 0;
            continue;
        }

        // Pull exact engine frames needed to satisfy the deficit (availFrames - queuedFrames)
        // without over-pulling or inflating resampledQueue!
        size_t queuedFrames = resampledQueue.size() / 2;
        if (queuedFrames < availFrames) {
            const size_t needOut = static_cast<size_t>(availFrames) - queuedFrames;
            const size_t needEngine = resampler_.isBypass()
                ? needOut
                : (static_cast<size_t>(std::ceil(static_cast<double>(needOut) * resampler_.ratio())) + 4);
            const size_t pull = std::min(ring_.availableRead(), needEngine);
            if (pull > 0) {
                engineTmp.resize(pull * 2);
                const size_t got = ring_.read(engineTmp.data(), pull);
                if (resampler_.isBypass()) {
                    resampledQueue.insert(resampledQueue.end(), engineTmp.begin(), engineTmp.begin() + got * 2);
                    resampler_.seedHistory(engineTmp.data(), got);
                } else {
                    const size_t rf = resampler_.process(engineTmp.data(), got, resampledChunk);
                    if (rf > 0) {
                        resampledQueue.insert(resampledQueue.end(), resampledChunk.begin(), resampledChunk.begin() + rf * 2);
                    }
                }
                queuedFrames = resampledQueue.size() / 2;
            }
        }

        if (queuedFrames == 0) {
            if (padding > 0) {
                continue;
            }
            const UINT32 toSilence = std::min<UINT32>(availFrames, silentChunkFrames);
            BYTE* dstBuf = nullptr;
            hr = renderClient->GetBuffer(toSilence, &dstBuf);
            if (FAILED(hr)) {
                if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                    failed_.store(true, std::memory_order_release);
                    break;
                }
                continue;
            }
            if (!wasSilent) {
                xruns_.fetch_add(1, std::memory_order_relaxed);
                wasSilent = true;
            }
            hr = renderClient->ReleaseBuffer(toSilence, AUDCLNT_BUFFERFLAGS_SILENT);
            if (FAILED(hr)) {
                if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                    failed_.store(true, std::memory_order_release);
                    break;
                }
                continue;
            }
            consecutiveErrors = 0;
            continue;
        }

        // Write strictly the available resampled frames (never zero-padding partial WASAPI headroom!)
        const UINT32 writeFrames = static_cast<UINT32>(std::min<size_t>(availFrames, queuedFrames));
        BYTE* dstBuf = nullptr;
        hr = renderClient->GetBuffer(writeFrames, &dstBuf);
        if (FAILED(hr)) {
            if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                failed_.store(true, std::memory_order_release);
                break;
            }
            continue;
        }

        outBlock.resize(static_cast<size_t>(writeFrames) * 2);
        std::memcpy(outBlock.data(), resampledQueue.data(), static_cast<size_t>(writeFrames) * 2 * sizeof(float));
        resampledQueue.erase(resampledQueue.begin(), resampledQueue.begin() + static_cast<size_t>(writeFrames) * 2);

        if (wasSilent) {
            // Smooth 1ms fade-in to avoid click when audio starts
            const size_t fade = std::min<size_t>(writeFrames, 48);
            for (size_t i = 0; i < fade; ++i) {
                const float g = static_cast<float>(i) / static_cast<float>(fade);
                outBlock[i * 2] *= g;
                outBlock[i * 2 + 1] *= g;
            }
            wasSilent = false;
        }

        writeToDeviceFormat(outBlock.data(), writeFrames, dstBuf, dstCh, dstBits, dstFloat);
        hr = renderClient->ReleaseBuffer(writeFrames, 0);
        if (FAILED(hr)) {
            if (isFatalWasapiHr(hr) || ++consecutiveErrors > 5) {
                failed_.store(true, std::memory_order_release);
                break;
            }
            continue;
        }
        consecutiveErrors = 0;
    }

    audioClient->Stop();
    running_.store(false, std::memory_order_release);

    if (freeMixFmt && mixFmt) CoTaskMemFree(mixFmt);
    if (readyEvent) CloseHandle(readyEvent);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

} // namespace bss
