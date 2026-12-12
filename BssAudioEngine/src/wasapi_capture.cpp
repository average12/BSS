#include "wasapi_capture.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <ksmedia.h>
#include <objidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace bss {

namespace {

// Minimal COM completion handler implementing IActivateAudioInterfaceCompletionHandler + IAgileObject
class ProcessLoopbackActivationHandler final
    : public IActivateAudioInterfaceCompletionHandler
    , public IAgileObject {
public:
    ProcessLoopbackActivationHandler() {
        doneEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~ProcessLoopbackActivationHandler() {
        if (doneEvent_) CloseHandle(doneEvent_);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        HRESULT hrActivate = E_FAIL;
        ComPtr<IUnknown> unk;
        if (op && SUCCEEDED(op->GetActivateResult(&hrActivate, &unk)) && SUCCEEDED(hrActivate) && unk) {
            hrResult_ = unk.As(&audioClient_);
        } else {
            hrResult_ = FAILED(hrActivate) ? hrActivate : E_FAIL;
        }
        if (doneEvent_) SetEvent(doneEvent_);
        return S_OK;
    }

    bool wait(DWORD timeoutMs, const std::atomic<bool>& stopFlag) {
        if (!doneEvent_) return false;
        DWORD elapsed = 0;
        while (elapsed < timeoutMs) {
            if (stopFlag.load(std::memory_order_acquire)) return false;
            const DWORD slice = std::min<DWORD>(25, timeoutMs - elapsed);
            if (WaitForSingleObject(doneEvent_, slice) == WAIT_OBJECT_0) return true;
            elapsed += slice;
        }
        return false;
    }

    HRESULT resultHr() const { return hrResult_; }
    ComPtr<IAudioClient> client() const { return audioClient_; }

private:
    std::atomic<long> refCount_{1};
    HANDLE doneEvent_ = nullptr;
    HRESULT hrResult_ = E_FAIL;
    ComPtr<IAudioClient> audioClient_;
};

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

WasapiCaptureStream::WasapiCaptureStream(CaptureKind kind, const std::wstring& deviceId, uint32_t targetPid, int engineSampleRate)
    : kind_(kind), deviceId_(deviceId), targetPid_(targetPid), engineSampleRate_(engineSampleRate) {}

WasapiCaptureStream::~WasapiCaptureStream() {
    stop();
}

bool WasapiCaptureStream::start() {
    if (worker_.joinable()) return true;
    stopRequested_.store(false, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    ring_.clear();
    worker_ = std::thread(&WasapiCaptureStream::threadMain, this);
    return true;
}

void WasapiCaptureStream::stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false, std::memory_order_release);
}

size_t WasapiCaptureStream::readFrames(float* outStereo, size_t frames) {
    const size_t avail = ring_.availableRead();
    // Guard against latency drift: keep at most ~45ms buffered in capture queue
    const size_t maxKeep = static_cast<size_t>(engineSampleRate_ * 45 / 1000);
    if (avail > maxKeep + frames) {
        ring_.discard(avail - maxKeep);
    }
    const size_t got = ring_.read(outStereo, frames);
    if (got < frames) {
        std::memset(outStereo + got * 2, 0, (frames - got) * 2 * sizeof(float));
    }
    return got;
}

void WasapiCaptureStream::convertToStereoFloat(
    const uint8_t* raw, uint32_t frames, uint16_t channels, uint16_t bitsPerSample, bool isFloat, std::vector<float>& out) {
    out.resize(static_cast<size_t>(frames) * 2);
    if (frames == 0 || channels == 0) return;

    const uint32_t bytesPerSample = bitsPerSample / 8;
    const uint32_t frameStride = bytesPerSample * channels;

    auto readSample = [&](const uint8_t* ptr) -> float {
        if (isFloat && bitsPerSample == 32) {
            float v = 0.0f;
            std::memcpy(&v, ptr, sizeof(float));
            return std::isfinite(v) ? v : 0.0f;
        }
        if (bitsPerSample == 16) {
            int16_t v = 0;
            std::memcpy(&v, ptr, sizeof(int16_t));
            return static_cast<float>(v) / 32768.0f;
        }
        if (bitsPerSample == 24) {
            int32_t v = (static_cast<int32_t>(ptr[0])) |
                        (static_cast<int32_t>(ptr[1]) << 8) |
                        (static_cast<int32_t>(static_cast<int8_t>(ptr[2])) << 16);
            return static_cast<float>(v) / 8388608.0f;
        }
        if (bitsPerSample == 32) {
            int32_t v = 0;
            std::memcpy(&v, ptr, sizeof(int32_t));
            return static_cast<float>(v) / 2147483648.0f;
        }
        return 0.0f;
    };

    for (uint32_t f = 0; f < frames; ++f) {
        const uint8_t* fp = raw + f * frameStride;
        if (channels == 1) {
            const float s = readSample(fp);
            out[f * 2] = s;
            out[f * 2 + 1] = s;
        } else if (channels == 2) {
            out[f * 2] = readSample(fp);
            out[f * 2 + 1] = readSample(fp + bytesPerSample);
        } else {
            // Downmix surround (5.1/7.1) cleanly to stereo (L + 0.707*C + 0.5*SL/RL, R + 0.707*C + 0.5*SR/RR)
            float l = readSample(fp);
            float r = readSample(fp + bytesPerSample);
            if (channels >= 3) {
                const float c = readSample(fp + 2 * bytesPerSample) * 0.7071f;
                l += c;
                r += c;
            }
            if (channels >= 6) {
                l += readSample(fp + 4 * bytesPerSample) * 0.5f;
                r += readSample(fp + 5 * bytesPerSample) * 0.5f;
            }
            if (channels >= 8) {
                l += readSample(fp + 6 * bytesPerSample) * 0.5f;
                r += readSample(fp + 7 * bytesPerSample) * 0.5f;
            }
            out[f * 2] = std::clamp(l * 0.7071f, -1.0f, 1.0f);
            out[f * 2 + 1] = std::clamp(r * 0.7071f, -1.0f, 1.0f);
        }
    }
}

void WasapiCaptureStream::threadMain() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(hrCom);

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    ComPtr<IAudioClient> audioClient;
    WAVEFORMATEX* mixFmt = nullptr;
    WAVEFORMATEX customFmt{};
    bool freeMixFmt = false;
    DWORD streamFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;

    HRESULT hr = E_FAIL;

    ComPtr<IMMDevice> device;
    if (kind_ == CaptureKind::ProcessLoopback) {
        AUDIOCLIENT_ACTIVATION_PARAMS actParams{};
        actParams.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        actParams.ProcessLoopbackParams.TargetProcessId = targetPid_;
        actParams.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT pv{};
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(actParams);
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&actParams);

        ComPtr<ProcessLoopbackActivationHandler> handler;
        handler.Attach(new ProcessLoopbackActivationHandler());

        ComPtr<IActivateAudioInterfaceAsyncOperation> asyncOp;
        hr = ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient),
            &pv,
            handler.Get(),
            &asyncOp);

        if (SUCCEEDED(hr) && handler->wait(3000, stopRequested_) && SUCCEEDED(handler->resultHr())) {
            audioClient = handler->client();
            customFmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            customFmt.nChannels = 2;
            customFmt.nSamplesPerSec = static_cast<DWORD>(engineSampleRate_);
            customFmt.wBitsPerSample = 32;
            customFmt.nBlockAlign = customFmt.nChannels * (customFmt.wBitsPerSample / 8);
            customFmt.nAvgBytesPerSec = customFmt.nSamplesPerSec * customFmt.nBlockAlign;
            customFmt.cbSize = 0;
            mixFmt = &customFmt;
            streamFlags = AUDCLNT_STREAMFLAGS_LOOPBACK
                        | AUDCLNT_STREAMFLAGS_EVENTCALLBACK
                        | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                        | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            hr = S_OK;
        } else {
            hr = FAILED(hr) ? hr : handler->resultHr();
        }
    } else {
        ComPtr<IMMDeviceEnumerator> enumerator;
        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (SUCCEEDED(hr)) {
            if (!deviceId_.empty()) {
                hr = enumerator->GetDevice(deviceId_.c_str(), &device);
            } else {
                hr = enumerator->GetDefaultAudioEndpoint(
                    kind_ == CaptureKind::PhysicalCapture ? eCapture : eRender,
                    eConsole,
                    &device);
            }
        }
        if (SUCCEEDED(hr) && device) {
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()));
        }
        if (SUCCEEDED(hr) && audioClient) {
            hr = audioClient->GetMixFormat(&mixFmt);
            if (SUCCEEDED(hr)) freeMixFmt = true;
            if (kind_ == CaptureKind::EndpointLoopback) {
                streamFlags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
            }
        }
    }

    HANDLE sampleEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ComPtr<IAudioCaptureClient> captureClient;

    if (SUCCEEDED(hr) && audioClient && mixFmt && sampleEvent) {
        // Respect device's native default period (critical for 44.1kHz / USB headset / Bluetooth HFP mics!)
        REFERENCE_TIME defPeriod = 0, minPeriod = 0;
        REFERENCE_TIME bufDur = 200000; // 20ms default
        if (kind_ != CaptureKind::ProcessLoopback && SUCCEEDED(audioClient->GetDevicePeriod(&defPeriod, &minPeriod)) && defPeriod > 0) {
            bufDur = std::max<REFERENCE_TIME>(200000, defPeriod * 2);
        }

        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, bufDur, 0, mixFmt, nullptr);

        // Fallback 1: Re-activate a clean IAudioClient without EVENTCALLBACK (some USB/Realtek mic drivers reject shared event capture!)
        if (FAILED(hr) && kind_ != CaptureKind::ProcessLoopback && device) {
            audioClient.Reset();
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()))) && audioClient) {
                streamFlags &= ~AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
                hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, 0, 0, mixFmt, nullptr);
            }
        }

        // Fallback 2: Let Windows WASAPI auto-convert exotic formats (e.g. 24-bit packed / 16kHz Bluetooth / multi-ch arrays) to 48kHz stereo float!
        if (FAILED(hr) && kind_ != CaptureKind::ProcessLoopback && device) {
            audioClient.Reset();
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()))) && audioClient) {
                if (freeMixFmt && mixFmt) { CoTaskMemFree(mixFmt); mixFmt = nullptr; freeMixFmt = false; }
                customFmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
                customFmt.nChannels = 2;
                customFmt.nSamplesPerSec = static_cast<DWORD>(engineSampleRate_);
                customFmt.wBitsPerSample = 32;
                customFmt.nBlockAlign = 8;
                customFmt.nAvgBytesPerSec = customFmt.nSamplesPerSec * 8;
                customFmt.cbSize = 0;
                mixFmt = &customFmt;
                streamFlags = (kind_ == CaptureKind::EndpointLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0)
                            | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                            | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
                hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, 0, 0, mixFmt, nullptr);
            }
        }

        if (SUCCEEDED(hr) && (streamFlags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK)) {
            hr = audioClient->SetEventHandle(sampleEvent);
        }
        if (SUCCEEDED(hr)) {
            hr = audioClient->GetService(IID_PPV_ARGS(&captureClient));
        }
    }

    if (FAILED(hr) || !captureClient) {
        failed_.store(true, std::memory_order_release);
        if (freeMixFmt && mixFmt) CoTaskMemFree(mixFmt);
        if (sampleEvent) CloseHandle(sampleEvent);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (comInit) CoUninitialize();
        return;
    }

    const uint32_t srcRate = mixFmt->nSamplesPerSec;
    const uint16_t srcCh = mixFmt->nChannels;
    const uint16_t srcBits = mixFmt->wBitsPerSample;
    const bool srcFloat = isWaveFormatFloat(mixFmt);
    resampler_.reset(static_cast<double>(srcRate), static_cast<double>(engineSampleRate_));

    hr = audioClient->Start();
    if (FAILED(hr)) {
        failed_.store(true, std::memory_order_release);
        if (freeMixFmt && mixFmt) CoTaskMemFree(mixFmt);
        if (sampleEvent) CloseHandle(sampleEvent);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (comInit) CoUninitialize();
        return;
    }

    running_.store(true, std::memory_order_release);
    std::vector<float> stereoTmp;
    std::vector<float> resampledTmp;
    const bool useEvent = (streamFlags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (useEvent) {
            WaitForSingleObject(sampleEvent, 20);
        } else {
            Sleep(5);
        }
        if (stopRequested_.load(std::memory_order_acquire)) break;

        UINT32 packetLength = 0;
        hr = captureClient->GetNextPacketSize(&packetLength);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            failed_.store(true, std::memory_order_release);
            break;
        }
        while (SUCCEEDED(hr) && packetLength > 0) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            hr = captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;

            if (numFrames > 0) {
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || data == nullptr) {
                    stereoTmp.assign(static_cast<size_t>(numFrames) * 2, 0.0f);
                } else {
                    convertToStereoFloat(data, numFrames, srcCh, srcBits, srcFloat, stereoTmp);
                }

                if (resampler_.isBypass()) {
                    ring_.write(stereoTmp.data(), numFrames);
                } else {
                    const size_t outFrames = resampler_.process(stereoTmp.data(), numFrames, resampledTmp);
                    if (outFrames > 0) {
                        ring_.write(resampledTmp.data(), outFrames);
                    }
                }
            }

            captureClient->ReleaseBuffer(numFrames);
            hr = captureClient->GetNextPacketSize(&packetLength);
        }
    }

    audioClient->Stop();
    running_.store(false, std::memory_order_release);

    if (freeMixFmt && mixFmt) CoTaskMemFree(mixFmt);
    if (sampleEvent) CloseHandle(sampleEvent);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (comInit) CoUninitialize();
}

} // namespace bss
