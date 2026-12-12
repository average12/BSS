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
        size_t i = 0;
        for (; i + 8 <= totalFloats; i += 8) {
            __m256 v = _mm256_loadu_ps(stereoIn + i);
            __m256 validMask = _mm256_cmp_ps(v, v, _CMP_ORD_Q);
            v = _mm256_and_ps(v, validMask);
            v = _mm256_max_ps(vMin, _mm256_min_ps(vMax, v));
            _mm256_storeu_ps(dst + i, v);
        }
        for (; i < totalFloats; ++i) {
            float s = stereoIn[i];
            dst[i] = std::isfinite(s) ? std::clamp(s, -1.0f, 1.0f) : 0.0f;
        }
        return;
    }

    const uint32_t bps = bitsPerSample / 8;
    const uint32_t stride = bps * channels;
    std::memset(rawOut, 0, frames * stride);

    auto writeSample = [&](uint8_t* ptr, float s) {
        s = std::clamp(std::isfinite(s) ? s : 0.0f, -1.0f, 1.0f);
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
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(hrCom);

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
    if (SUCCEEDED(hr) && audioClient && mixFmt && readyEvent) {
        const REFERENCE_TIME bufDur = 200000; // 20ms shared buffer
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, bufDur, 0, mixFmt, nullptr);
        if (FAILED(hr)) {
            useEvent = false;
            hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufDur, 0, mixFmt, nullptr);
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
    }

    if (FAILED(hr) || !renderClient || bufferFrameCount == 0) {
        failed_.store(true, std::memory_order_release);
        if (mixFmt) CoTaskMemFree(mixFmt);
        if (readyEvent) CloseHandle(readyEvent);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (comInit) CoUninitialize();
        return;
    }

    const uint32_t dstRate = mixFmt->nSamplesPerSec;
    const uint16_t dstCh = mixFmt->nChannels;
    const uint16_t dstBits = mixFmt->wBitsPerSample;
    const bool dstFloat = isWaveFormatFloat(mixFmt);
    resampler_.reset(static_cast<double>(engineSampleRate_), static_cast<double>(dstRate));

    // Pre-fill initial buffer with silence
    BYTE* initBuf = nullptr;
    if (SUCCEEDED(renderClient->GetBuffer(bufferFrameCount, &initBuf))) {
        renderClient->ReleaseBuffer(bufferFrameCount, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    hr = audioClient->Start();
    if (FAILED(hr)) {
        failed_.store(true, std::memory_order_release);
        if (mixFmt) CoTaskMemFree(mixFmt);
        if (readyEvent) CloseHandle(readyEvent);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (comInit) CoUninitialize();
        return;
    }

    running_.store(true, std::memory_order_release);
    std::vector<float> engineTmp;
    std::vector<float> resampledQueue;
    resampledQueue.reserve(bufferFrameCount * 4);
    std::vector<float> resampledChunk;
    std::vector<float> outBlock;

    const size_t maxDriftKeep = static_cast<size_t>(engineSampleRate_ * 45 / 1000);
    bool wasSilent = true;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (useEvent) {
            WaitForSingleObject(readyEvent, 25);
        } else {
            Sleep(5);
        }
        if (stopRequested_.load(std::memory_order_acquire)) break;

        UINT32 padding = 0;
        hr = audioClient->GetCurrentPadding(&padding);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            failed_.store(true, std::memory_order_release);
            break;
        }
        if (FAILED(hr)) continue;

        const UINT32 availFrames = bufferFrameCount - padding;
        if (availFrames == 0) continue;

        // Trim clock drift if ring grows too large
        const size_t ringAvail = ring_.availableRead();
        if (ringAvail > maxDriftKeep + static_cast<size_t>(engineSampleRate_ / 50)) {
            ring_.discard(ringAvail - maxDriftKeep);
        }

        // Zero-copy fast-path when engine sample rate matches device rate (48kHz -> 48kHz)!
        if (resampler_.isBypass()) {
            const size_t availRing = ring_.availableRead();
            BYTE* dstBuf = nullptr;
            hr = renderClient->GetBuffer(availFrames, &dstBuf);
            if (FAILED(hr)) continue;

            if (availRing == 0) {
                if (!wasSilent) {
                    xruns_.fetch_add(1, std::memory_order_relaxed);
                    wasSilent = true;
                }
                renderClient->ReleaseBuffer(availFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                continue;
            }

            outBlock.resize(static_cast<size_t>(availFrames) * 2);
            const size_t copyFrames = ring_.read(outBlock.data(), availFrames);
            if (copyFrames < availFrames) {
                std::memset(outBlock.data() + copyFrames * 2, 0, (availFrames - copyFrames) * 2 * sizeof(float));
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
            if (copyFrames < availFrames && copyFrames > 0) {
                const size_t fade = std::min<size_t>(copyFrames, 48);
                for (size_t i = 0; i < fade; ++i) {
                    const size_t idx = copyFrames - fade + i;
                    const float g = 1.0f - static_cast<float>(i) / static_cast<float>(fade);
                    outBlock[idx * 2] *= g;
                    outBlock[idx * 2 + 1] *= g;
                }
                xruns_.fetch_add(1, std::memory_order_relaxed);
                wasSilent = true;
            }
            writeToDeviceFormat(outBlock.data(), availFrames, dstBuf, dstCh, dstBits, dstFloat);
            renderClient->ReleaseBuffer(availFrames, 0);
            continue;
        }

        // Pull enough engine frames to satisfy availFrames at dstRate (resampling path)
        const size_t needEngine =
            static_cast<size_t>(std::ceil(static_cast<double>(availFrames) * static_cast<double>(engineSampleRate_) / static_cast<double>(dstRate))) + 4;

        size_t queuedFrames = resampledQueue.size() / 2;
        if (queuedFrames < availFrames) {
            const size_t pull = std::min(ring_.availableRead(), std::max(needEngine, static_cast<size_t>(256)));
            if (pull > 0) {
                engineTmp.resize(pull * 2);
                const size_t got = ring_.read(engineTmp.data(), pull);
                if (resampler_.isBypass()) {
                    resampledQueue.insert(resampledQueue.end(), engineTmp.begin(), engineTmp.begin() + got * 2);
                } else {
                    const size_t rf = resampler_.process(engineTmp.data(), got, resampledChunk);
                    if (rf > 0) {
                        resampledQueue.insert(resampledQueue.end(), resampledChunk.begin(), resampledChunk.begin() + rf * 2);
                    }
                }
                queuedFrames = resampledQueue.size() / 2;
            }
        }

        BYTE* dstBuf = nullptr;
        hr = renderClient->GetBuffer(availFrames, &dstBuf);
        if (FAILED(hr)) continue;

        if (queuedFrames == 0) {
            if (!wasSilent) {
                xruns_.fetch_add(1, std::memory_order_relaxed);
                wasSilent = true;
            }
            renderClient->ReleaseBuffer(availFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            continue;
        }

        outBlock.assign(static_cast<size_t>(availFrames) * 2, 0.0f);
        const size_t copyFrames = std::min<size_t>(availFrames, queuedFrames);
        std::memcpy(outBlock.data(), resampledQueue.data(), copyFrames * 2 * sizeof(float));
        resampledQueue.erase(resampledQueue.begin(), resampledQueue.begin() + copyFrames * 2);

        if (wasSilent) {
            // Smooth 1ms fade-in to avoid click when audio starts
            const size_t fade = std::min<size_t>(copyFrames, 48);
            for (size_t i = 0; i < fade; ++i) {
                const float g = static_cast<float>(i) / static_cast<float>(fade);
                outBlock[i * 2] *= g;
                outBlock[i * 2 + 1] *= g;
            }
            wasSilent = false;
        }
        if (copyFrames < availFrames) {
            // Smooth fade-out at tail on partial underrun
            const size_t fade = std::min<size_t>(copyFrames, 48);
            for (size_t i = 0; i < fade; ++i) {
                const size_t idx = copyFrames - fade + i;
                const float g = 1.0f - static_cast<float>(i) / static_cast<float>(fade);
                outBlock[idx * 2] *= g;
                outBlock[idx * 2 + 1] *= g;
            }
            xruns_.fetch_add(1, std::memory_order_relaxed);
            wasSilent = true;
        }

        writeToDeviceFormat(outBlock.data(), availFrames, dstBuf, dstCh, dstBits, dstFloat);
        renderClient->ReleaseBuffer(availFrames, 0);
    }

    audioClient->Stop();
    running_.store(false, std::memory_order_release);

    if (mixFmt) CoTaskMemFree(mixFmt);
    if (readyEvent) CloseHandle(readyEvent);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (comInit) CoUninitialize();
}

} // namespace bss
