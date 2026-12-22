#include "audio_engine.h"

#include <windows.h>
#include <objbase.h>
#include <avrt.h>
#include <mmsystem.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <immintrin.h>
#include <xmmintrin.h>
#include <pmmintrin.h>

namespace bss {

namespace {

std::wstring toLowerW(const std::wstring& s) {
    std::wstring r = s;
    std::transform(r.begin(), r.end(), r.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return r;
}

std::wstring trimW(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && std::iswspace(s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::wstring> splitSemi(const std::wstring& s, bool lower) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start < s.size()) {
        size_t pos = s.find(L';', start);
        std::wstring item = trimW(pos == std::wstring::npos ? s.substr(start) : s.substr(start, pos - start));
        if (!item.empty()) {
            out.push_back(lower ? toLowerW(item) : item);
        }
        if (pos == std::wstring::npos) break;
        start = pos + 1;
    }
    return out;
}

void copyWStr(wchar_t* dst, size_t maxLen, const std::wstring& src) {
    if (!dst || maxLen == 0) return;
    size_t n = std::min(src.size(), maxLen - 1);
    if (n > 0 && n < src.size() && src[n - 1] >= 0xD800 && src[n - 1] <= 0xDBFF) {
        --n;
    }
    if (n > 0) std::memcpy(dst, src.c_str(), n * sizeof(wchar_t));
    dst[n] = L'\0';
}

// Perceptual volume taper: maps 0..1 slider (or >1 boost) smoothly to audio gain
inline float sliderToGain(float v) {
    if (v <= 0.0001f) return 0.0f;
    if (v <= 1.0f) {
        // Slight exponential curve (x^1.6) feels natural like Wave Link / DAW faders
        return std::pow(v, 1.6f);
    }
    // Boost above 100% up to 200% (+12 dB max)
    return std::min(v, 2.0f) * std::min(v, 2.0f);
}

// AVX2 SIMD stereo peak + RMS measurement (~4x faster than scalar)
inline void measureStereo(const float* buf, size_t frames, float& peakL, float& peakR, float& rms) {
    if (frames == 0) {
        peakL = peakR = rms = 0.0f;
        return;
    }
    const size_t total = frames * 2;
    const __m256 signMask = _mm256_set1_ps(-0.0f);
    __m256 vMax = _mm256_setzero_ps();
    __m256 vSumSq = _mm256_setzero_ps();

    size_t i = 0;
    for (; i + 8 <= total; i += 8) {
        __m256 v = _mm256_loadu_ps(buf + i);
        __m256 av = _mm256_andnot_ps(signMask, v);
        vMax = _mm256_max_ps(vMax, av);
        vSumSq = _mm256_fmadd_ps(v, v, vSumSq);
    }

    alignas(32) float maxArr[8];
    alignas(32) float sumArr[8];
    _mm256_store_ps(maxArr, vMax);
    _mm256_store_ps(sumArr, vSumSq);

    float pL = std::max(std::max(maxArr[0], maxArr[2]), std::max(maxArr[4], maxArr[6]));
    float pR = std::max(std::max(maxArr[1], maxArr[3]), std::max(maxArr[5], maxArr[7]));
    float sq = (sumArr[0] + sumArr[1]) + (sumArr[2] + sumArr[3]) + (sumArr[4] + sumArr[5]) + (sumArr[6] + sumArr[7]);

    for (; i + 1 < total; i += 2) {
        const float l = buf[i];
        const float r = buf[i + 1];
        pL = std::max(pL, std::fabs(l));
        pR = std::max(pR, std::fabs(r));
        sq += l * l + r * r;
    }

    peakL = std::min(pL, 1.5f);
    peakR = std::min(pR, 1.5f);
    rms = std::sqrt(sq / static_cast<float>(total));
}

// AVX2 SIMD scale in-place: dst[i] *= g
inline void avxScaleInPlace(float* dst, size_t count, float g) {
    const __m256 vg = _mm256_set1_ps(g);
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        _mm256_storeu_ps(dst + i, _mm256_mul_ps(_mm256_loadu_ps(dst + i), vg));
    }
    for (; i < count; ++i) dst[i] *= g;
}

// AVX2 SIMD accumulate: dst[i] += src[i]
inline void avxAddInPlace(float* dst, const float* src, size_t count) {
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        _mm256_storeu_ps(dst + i, _mm256_add_ps(_mm256_loadu_ps(dst + i), _mm256_loadu_ps(src + i)));
    }
    for (; i < count; ++i) dst[i] += src[i];
}

// AVX2 SIMD FMA accumulate: dst[i] += src[i] * g
inline void avxMixAddScaled(float* dst, const float* src, size_t count, float g) {
    const __m256 vg = _mm256_set1_ps(g);
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m256 vd = _mm256_loadu_ps(dst + i);
        __m256 vs = _mm256_loadu_ps(src + i);
        _mm256_storeu_ps(dst + i, _mm256_fmadd_ps(vs, vg, vd));
    }
    for (; i < count; ++i) dst[i] += src[i] * g;
}

// Smooth broadcast PPM ballistics (10ms block rate):
// Fast ~30ms attack eliminates single-sample spike flicker while staying snappy;
// Smooth ~28 dB/s release prevents jagged jittery jumping on speech and music.
inline void decayMeter(std::atomic<float>& atom, float instant, float attack = 0.45f, float decay = 0.968f) {
    const float prev = atom.load(std::memory_order_relaxed);
    const float next = (instant >= prev)
        ? (prev + (instant - prev) * attack)
        : (prev * decay);
    atom.store(next < 1e-4f ? 0.0f : next, std::memory_order_relaxed);
}

} // namespace

AudioEngine::AudioEngine() : usbMicServer_(sessionRouter_), soundboard_(48000) {
    usbMicServer_.setOnSinkStateChanged([this]() { wakeDiscovery(); });
    sessionRouter_.setWakeCallback([this]() { wakeDiscovery(); });
}

AudioEngine::~AudioEngine() {
    shutdown();
}

void AudioEngine::wakeDiscovery() {
    {
        std::lock_guard<std::mutex> lk(discoveryWakeMutex_);
        discoveryWakeFlag_ = true;
    }
    discoveryWakeCv_.notify_one();
}

bool AudioEngine::init(int32_t sampleRate, int32_t bufferFrames) {
    std::lock_guard<std::mutex> lifeLk(lifecycleMutex_);
    if (running_.load(std::memory_order_acquire) || mixerThread_.joinable() || discoveryThread_.joinable()) {
        return running_.load(std::memory_order_acquire);
    }

    sampleRate_ = (sampleRate == 44100 || sampleRate == 48000 || sampleRate == 96000) ? sampleRate : 48000;
    bufferFrames_ = std::clamp(bufferFrames, 128, 2048);
    soundboard_.setSampleRate(sampleRate_);

    timeBeginPeriod(1);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    policyConfigSupported_ = sessionRouter_.testPolicyConfigAvailable();
    mixerThread_ = std::thread(&AudioEngine::mixerThreadMain, this);
    discoveryThread_ = std::thread(&AudioEngine::discoveryThreadMain, this);
    return true;
}

void AudioEngine::shutdown() {
    std::lock_guard<std::mutex> lifeLk(lifecycleMutex_);
    if (!running_.load(std::memory_order_acquire) && !mixerThread_.joinable() && !discoveryThread_.joinable()) {
        return;
    }

    stopRequested_.store(true, std::memory_order_release);
    wakeDiscovery();
    if (discoveryThread_.joinable()) discoveryThread_.join();
    if (mixerThread_.joinable()) mixerThread_.join();

    // Before detaching BSS Virtual Audio USB devices:
    // 1. If Windows Default Playback is currently one of our BSS virtual channel sinks (e.g. "System (BSS Virtual Audio)"),
    //    hand Windows Default smoothly back to the user's real monitor headphones so Windows NEVER falls back to a silent
    //    dead virtual cable ("CABLE Input (Legacy)") when our USB sinks unplug!
    // 2. Restore persisted per-app routes first so running apps (Edge, Discord, games) follow cleanly to real headphones.
    {
        std::wstring monDev;
        std::vector<std::wstring> bssSinks;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            monDev = monitorDeviceId_;
            for (const auto& [chId, ch] : channels_) {
                if (ch && ch->usbSinkEnabled) {
                    std::wstring ep = usbMicServer_.getChannelSinkEndpointId(chId);
                    if (!ep.empty()) bssSinks.push_back(toLowerW(ep));
                }
            }
        }
        if (!monDev.empty()) {
            const std::wstring curDef = toLowerW(sessionRouter_.getDefaultRenderEndpointId());
            for (const auto& ep : bssSinks) {
                if (!curDef.empty() && curDef == ep) {
                    sessionRouter_.setDefaultRenderEndpoint(monDev);
                    break;
                }
            }
        }
    }
    sessionRouter_.restoreAllRoutedProcesses();

    usbMicServer_.stop();
    soundboard_.stopAll();

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        autoRoutedPidTargets_.clear();
        lastRerouteTickMs_.clear();
        usbSinkExcludedPids_.clear();
        for (auto& [_, rs] : renderStreams_) {
            if (rs) rs->stop();
        }
        renderStreams_.clear();
        deviceAccumBuffers_.clear();

        for (auto& [_, ch] : channels_) {
            if (!ch) continue;
            if (ch->deviceCapture) ch->deviceCapture->stop();
            for (auto& [_, pc] : ch->procCaptures) {
                if (pc) pc->stop();
            }
            ch->procCaptures.clear();
            for (auto& vst : ch->vstSlots) {
                if (vst) vst->unload();
            }
        }
        channels_.clear();
        mixes_.clear();
        matrix_.clear();
        rebuildCompiledPlanLocked();
    }

    running_.store(false, std::memory_order_release);
    timeEndPeriod(1);
}

bool AudioEngine::getTelemetry(BssEngineTelemetry& out) {
    out = {};
    out.sampleRate = sampleRate_;
    out.bufferFrames = bufferFrames_;
    out.audioLatencyMs = sampleRate_ > 0 ? (static_cast<float>(bufferFrames_) * 1000.0f / static_cast<float>(sampleRate_)) : 10.0f;
    out.cpuLoadPercent = cpuLoadPercent_.load(std::memory_order_relaxed);
    out.totalBlocks = totalBlocks_.load(std::memory_order_relaxed);
    out.isRunning = running_.load(std::memory_order_acquire) ? 1 : 0;
    out.activeSoundboardVoices = soundboard_.activeVoiceCount();

    std::lock_guard<std::mutex> lk(stateMutex_);
    int32_t capCount = 0;
    for (const auto& [_, ch] : channels_) {
        if (ch->deviceCapture && ch->deviceCapture->isRunning()) ++capCount;
        for (const auto& [_, pc] : ch->procCaptures) {
            if (pc && pc->isRunning()) ++capCount;
        }
    }
    int32_t renCount = 0;
    uint32_t xruns = 0;
    for (const auto& [_, rs] : renderStreams_) {
        if (rs && rs->isRunning()) ++renCount;
        if (rs) xruns += rs->xrunCount();
    }
    out.activeCaptureStreams = capCount;
    out.activeRenderStreams = renCount;
    out.xrunCount = xruns;
    return true;
}

int32_t AudioEngine::enumDevices(BssAudioDeviceInfo* out, int32_t maxCount) {
    if (!out || maxCount <= 0) return 0;
    auto devs = sessionRouter_.enumerateDevices();
    const int32_t n = std::min<int32_t>(static_cast<int32_t>(devs.size()), maxCount);
    for (int32_t i = 0; i < n; ++i) out[i] = devs[i];
    return n;
}

int32_t AudioEngine::enumSessions(BssAudioSessionInfo* out, int32_t maxCount) {
    if (!out || maxCount <= 0) return 0;
    // Always return the snapshot populated by MTA discoveryThreadMain() — NEVER run live
    // COM IAudioSessionManager2 calls from the caller's STA UI thread (prevents STA/MTA deadlocks & UI freezes!).
    std::vector<DiscoveredSession> snapshot;
    {
        std::lock_guard<std::mutex> lk(sessionsCacheMutex_);
        snapshot = cachedSessions_;
    }
    const int32_t n = std::min<int32_t>(static_cast<int32_t>(snapshot.size()), maxCount);
    for (int32_t i = 0; i < n; ++i) {
        const auto& s = snapshot[i];
        BssAudioSessionInfo info{};
        info.processId = s.pid;
        copyWStr(info.processName, BSS_MAX_STR, s.processNameRaw);
        copyWStr(info.displayName, BSS_MAX_STR, s.displayName);
        copyWStr(info.exePath, BSS_MAX_STR, s.exePath);
        copyWStr(info.endpointId, BSS_MAX_ID_STR, s.endpointId);
        info.peakLevel = s.peakLevel;
        info.sessionVolume = s.volume;
        info.isMuted = s.muted ? 1 : 0;
        info.isActive = s.active ? 1 : 0;
        out[i] = info;
    }
    return n;
}

bool AudioEngine::setSilentSinkDevice(const std::wstring& deviceId) {
    bool shouldRestore = false;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        if (silentSinkDeviceId_ != deviceId) {
            shouldRestore = deviceId.empty();
            silentSinkDeviceId_ = deviceId;
        }
    }
    // Never hold stateMutex_ across synchronous WinRT COM RPCs (prevents audio dropouts!)
    if (shouldRestore) {
        sessionRouter_.restoreAllRoutedProcesses();
    }
    return true;
}

bool AudioEngine::routeAppToDevice(uint32_t pid, const std::wstring& deviceId) {
    return sessionRouter_.routeProcessToEndpoint(pid, deviceId);
}

void AudioEngine::restoreAllAppRoutes() {
    sessionRouter_.restoreAllRoutedProcesses();
}

bool AudioEngine::testPolicyConfig() {
    return sessionRouter_.testPolicyConfigAvailable();
}

bool AudioEngine::renameAudioEndpoint(const std::wstring& deviceId, const std::wstring& newDesc, const std::wstring& newInterfaceName) {
    return sessionRouter_.renameAudioEndpoint(deviceId, newDesc, newInterfaceName);
}

int32_t AudioEngine::getDeviceSidetoneState(const std::wstring& deviceId) {
    return sessionRouter_.getHardwareSidetoneState(deviceId);
}

bool AudioEngine::setDeviceSidetoneMuted(const std::wstring& deviceId, bool muted) {
    return sessionRouter_.setHardwareSidetoneMuted(deviceId, muted);
}

bool AudioEngine::enableUsbMicForMix(int32_t mixId, const std::wstring& mixName) {
    const bool ok = usbMicServer_.enableForMix(mixId, mixName);
    bool mixExists = false;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = mixes_.find(mixId);
        if (it != mixes_.end() && it->second) {
            it->second->usbMicEnabled = ok;
            mixExists = true;
        }
    }
    if (ok && !mixExists) {
        usbMicServer_.disableForMix(mixId);
        return false;
    }
    return ok;
}

bool AudioEngine::disableUsbMicForMix(int32_t mixId) {
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = mixes_.find(mixId);
        if (it != mixes_.end() && it->second) {
            it->second->usbMicEnabled = false;
        }
    }
    return usbMicServer_.disableForMix(mixId);
}

bool AudioEngine::renameUsbMicForMix(int32_t mixId, const std::wstring& mixName) {
    return usbMicServer_.renameForMix(mixId, mixName);
}

std::wstring AudioEngine::getUsbMicEndpointId(int32_t mixId) const {
    return usbMicServer_.getEndpointId(mixId);
}

int32_t AudioEngine::activeUsbMicCount() const {
    return usbMicServer_.activeCount();
}

bool AudioEngine::enableUsbChannelSink(int32_t channelId, const std::wstring& channelName) {
    const bool ok = usbMicServer_.enableChannelSink(channelId, channelName);
    bool chExists = false;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it != channels_.end() && it->second) {
            it->second->usbSinkEnabled = ok;
            chExists = true;
        }
    }
    if (ok && !chExists) {
        usbMicServer_.disableChannelSink(channelId);
        wakeDiscovery();
        return false;
    }
    wakeDiscovery();
    return ok;
}

bool AudioEngine::disableUsbChannelSink(int32_t channelId) {
    bool ok = usbMicServer_.disableChannelSink(channelId);
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it != channels_.end() && it->second) {
            it->second->usbSinkEnabled = false;
        }
    }
    wakeDiscovery();
    return ok;
}

bool AudioEngine::renameUsbChannelSink(int32_t channelId, const std::wstring& channelName) {
    return usbMicServer_.renameChannelSink(channelId, channelName);
}

std::wstring AudioEngine::getUsbChannelSinkEndpointId(int32_t channelId) const {
    return usbMicServer_.getChannelSinkEndpointId(channelId);
}

int32_t AudioEngine::activeUsbChannelSinkCount() const {
    return usbMicServer_.activeChannelSinkCount();
}

bool AudioEngine::upsertChannel(int32_t id, BssChannelSourceType srcType, const std::wstring& deviceId,
                                const std::wstring& procNamesSemi, float volume, bool muted) {
    std::vector<std::unique_ptr<WasapiCaptureStream>> staleCaps;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto& chPtr = channels_[id];
        const bool isNew = !chPtr;
        if (isNew) {
            chPtr = std::make_unique<ChannelNode>();
            chPtr->id = id;
            chPtr->dsp.prepare(static_cast<float>(sampleRate_));
            chPtr->audioBuf.assign(static_cast<size_t>(bufferFrames_) * 2, 0.0f);
            chPtr->usbSinkEnabled = usbMicServer_.hasChannelSink(id);
        }

        const bool sourceChanged = isNew || chPtr->sourceType != srcType || chPtr->deviceId != deviceId;
        chPtr->sourceType = srcType;
        chPtr->deviceId = deviceId;
        chPtr->dsp.setPreferMonoVoice(srcType == BSS_SRC_CAPTURE_DEVICE);
        chPtr->processNamesLower = splitSemi(procNamesSemi, true);
        auto clampFiniteVol = [](float v) -> float {
            uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            if ((bits & 0x7F800000u) == 0x7F800000u) return 1.0f;
            return std::clamp(v, 0.0f, 2.0f);
        };
        chPtr->targetVolume = clampFiniteVol(volume);
        chPtr->muted = muted;
        chPtr->targetGain = muted ? 0.0f : sliderToGain(chPtr->targetVolume);
        if (isNew) {
            chPtr->currentGain = chPtr->targetGain;
        }

        if (sourceChanged) {
            if (chPtr->deviceCapture) {
                staleCaps.push_back(std::move(chPtr->deviceCapture));
            }
            for (auto& [_, pc] : chPtr->procCaptures) {
                if (pc) staleCaps.push_back(std::move(pc));
            }
            chPtr->procCaptures.clear();
            chPtr->pidEndpoints.clear();
            chPtr->activeAppCount = 0;
            chPtr->sessionPeakFallback = 0.0f;
            for (auto& [key, cell] : matrix_) {
                if (static_cast<int32_t>(key >> 32) == id) {
                    cell.skipEcho = false;
                }
            }

            if (srcType == BSS_SRC_CAPTURE_DEVICE && !deviceId.empty()) {
                chPtr->deviceCapture = std::make_unique<WasapiCaptureStream>(
                    CaptureKind::PhysicalCapture, deviceId, 0, sampleRate_);
                chPtr->deviceCapture->start();
            } else if (srcType == BSS_SRC_RENDER_LOOPBACK && !deviceId.empty()) {
                chPtr->deviceCapture = std::make_unique<WasapiCaptureStream>(
                    CaptureKind::EndpointLoopback, deviceId, 0, sampleRate_);
                chPtr->deviceCapture->start();
            }
        }
        if (isNew) {
            rebuildCompiledPlanLocked();
        }
    }
    for (auto& c : staleCaps) {
        if (c) c->stop();
    }
    wakeDiscovery();
    return true;
}

bool AudioEngine::removeChannel(int32_t id) {
    usbMicServer_.disableChannelSink(id);
    std::unique_ptr<ChannelNode> removed;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(id);
        if (it == channels_.end()) return false;
        removed = std::move(it->second);
        channels_.erase(it);

        for (auto mit = matrix_.begin(); mit != matrix_.end();) {
            const int32_t chId = static_cast<int32_t>(mit->first >> 32);
            if (chId == id) mit = matrix_.erase(mit);
            else ++mit;
        }
        rebuildCompiledPlanLocked();
    }
    if (removed) {
        if (removed->deviceCapture) removed->deviceCapture->stop();
        for (auto& [_, pc] : removed->procCaptures) {
            if (pc) pc->stop();
        }
        for (auto& vst : removed->vstSlots) {
            if (vst) vst->unload();
        }
    }
    return true;
}

bool AudioEngine::setChannelVolume(int32_t id, float volume, bool muted) {
    bool needDiscovery = false;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(id);
        if (it == channels_.end() || !it->second) return false;
        const bool muteChanged = (it->second->muted != muted);
        uint32_t vBits = 0;
        std::memcpy(&vBits, &volume, sizeof(vBits));
        const float safeVol = ((vBits & 0x7F800000u) != 0x7F800000u) ? std::clamp(volume, 0.0f, 2.0f) : it->second->targetVolume;
        it->second->targetVolume = safeVol;
        it->second->muted = muted;
        it->second->targetGain = muted ? 0.0f : sliderToGain(it->second->targetVolume);
        // Only wake COM session discovery if this channel actually controls Direct-Mode Windows sessions
        // (channels routed via BSS Virtual Playback Sinks / Mics apply volume directly in C++ DSP!)
        needDiscovery = !it->second->pidEndpoints.empty() || muteChanged;
    }
    if (needDiscovery) wakeDiscovery();
    return true;
}

bool AudioEngine::setChannelDsp(int32_t id, const BssDspParams& params) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    auto it = channels_.find(id);
    if (it == channels_.end() || !it->second) return false;
    it->second->dsp.setParams(params);
    return true;
}

bool AudioEngine::upsertMix(int32_t id, float volume, bool muted, const std::wstring& outputDeviceIdsSemi) {
    std::vector<std::unique_ptr<WasapiRenderStream>> staleRenders;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto& mixPtr = mixes_[id];
        const bool isNew = !mixPtr;
        if (isNew) {
            mixPtr = std::make_unique<MixNode>();
            mixPtr->id = id;
            mixPtr->mixBuf.assign(static_cast<size_t>(bufferFrames_) * 2, 0.0f);
            mixPtr->usbMicEnabled = usbMicServer_.hasSlotForMix(id);
        }
        uint32_t vBits = 0;
        std::memcpy(&vBits, &volume, sizeof(vBits));
        mixPtr->targetVolume = ((vBits & 0x7F800000u) != 0x7F800000u) ? std::clamp(volume, 0.0f, 2.0f) : mixPtr->targetVolume;
        mixPtr->muted = muted;
        mixPtr->targetGain = muted ? 0.0f : sliderToGain(mixPtr->targetVolume);
        if (isNew) {
            mixPtr->currentGain = mixPtr->targetGain;
        }
        std::vector<std::wstring> rawOutputs = splitSemi(outputDeviceIdsSemi, false);
        std::vector<std::wstring> dedupOutputs;
        std::unordered_set<std::wstring> seenOutputs;
        dedupOutputs.reserve(rawOutputs.size());
        for (auto& devId : rawOutputs) {
            if (devId.empty()) continue;
            if (seenOutputs.insert(toLowerW(devId)).second) {
                dedupOutputs.push_back(std::move(devId));
            }
        }
        mixPtr->outputDeviceIds = std::move(dedupOutputs);
        syncRenderStreamsLocked(staleRenders);
    }
    for (auto& rs : staleRenders) {
        if (rs) rs->stop();
    }
    wakeDiscovery();
    return true;
}

bool AudioEngine::removeMix(int32_t id) {
    usbMicServer_.disableForMix(id);
    std::vector<std::unique_ptr<WasapiRenderStream>> staleRenders;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = mixes_.find(id);
        if (it == mixes_.end()) return false;
        mixes_.erase(it);
        if (monitorMixId_ == id) monitorMixId_ = -1;

        for (auto mit = matrix_.begin(); mit != matrix_.end();) {
            const int32_t mId = static_cast<int32_t>(mit->first & 0xFFFFFFFFu);
            if (mId == id) mit = matrix_.erase(mit);
            else ++mit;
        }
        syncRenderStreamsLocked(staleRenders);
    }
    for (auto& rs : staleRenders) {
        if (rs) rs->stop();
    }
    wakeDiscovery();
    return true;
}

bool AudioEngine::setMonitorRouting(int32_t monitorMixId, const std::wstring& monitorDeviceId, float volume, bool muted) {
    std::vector<std::unique_ptr<WasapiRenderStream>> staleRenders;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        monitorMixId_ = monitorMixId;
        monitorDeviceId_ = monitorDeviceId;
        uint32_t vBits = 0;
        std::memcpy(&vBits, &volume, sizeof(vBits));
        monitorTargetVol_ = ((vBits & 0x7F800000u) != 0x7F800000u) ? std::clamp(volume, 0.0f, 2.0f) : monitorTargetVol_;
        monitorMuted_ = muted;
        monitorTargetGain_ = muted ? 0.0f : sliderToGain(monitorTargetVol_);
        syncRenderStreamsLocked(staleRenders);
    }
    for (auto& rs : staleRenders) {
        if (rs) rs->stop();
    }
    wakeDiscovery();
    return true;
}

bool AudioEngine::setMatrixCell(int32_t channelId, int32_t mixId, bool routed, float volume, bool muted) {
    bool needDiscovery = false;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        const uint64_t key = cellKey(channelId, mixId);
        const bool isNewCell = (matrix_.find(key) == matrix_.end());
        auto& cell = matrix_[key];
        const bool wasRouted = cell.routed;
        const bool wasMuted = cell.muted;
        cell.routed = routed;
        uint32_t vBits = 0;
        std::memcpy(&vBits, &volume, sizeof(vBits));
        cell.targetVolume = ((vBits & 0x7F800000u) != 0x7F800000u) ? std::clamp(volume, 0.0f, 2.0f) : cell.targetVolume;
        cell.muted = muted;
        cell.targetGain = (routed && !muted) ? sliderToGain(cell.targetVolume) : 0.0f;
        if (!wasRouted && routed) {
            // Start newly routed cell at 0.0 so processAudioBlock smoothly ramps up (~2.5ms, zero click!)
            cell.currentGain = 0.0f;
        }
        if (isNewCell) {
            rebuildCompiledPlanLocked();
        }
        auto chIt = channels_.find(channelId);
        const bool hasDirect = (chIt != channels_.end() && chIt->second && !chIt->second->pidEndpoints.empty());
        needDiscovery = hasDirect || (wasRouted != routed) || (wasMuted != muted);
    }
    if (needDiscovery) wakeDiscovery();
    return true;
}

void AudioEngine::syncRenderStreamsLocked(std::vector<std::unique_ptr<WasapiRenderStream>>& outStale) {
    // Collect all unique output device IDs needed by mixes + monitor bus (case-insensitive canonical key)
    std::unordered_map<std::wstring, std::wstring> needed; // lowerKey -> original deviceId
    for (const auto& [_, mix] : mixes_) {
        if (!mix) continue;
        for (const auto& devId : mix->outputDeviceIds) {
            if (!devId.empty()) needed.emplace(toLowerW(devId), devId);
        }
    }
    if (monitorMixId_ >= 0 && !monitorDeviceId_.empty()) {
        needed.emplace(toLowerW(monitorDeviceId_), monitorDeviceId_);
    }

    // Defer stopping unneeded render streams until AFTER stateMutex_ unlocks (never block audio/UI threads!)
    for (auto it = renderStreams_.begin(); it != renderStreams_.end();) {
        if (needed.find(it->first) == needed.end() || (it->second && it->second->hasFailed())) {
            if (it->second) outStale.push_back(std::move(it->second));
            deviceAccumBuffers_.erase(it->first);
            it = renderStreams_.erase(it);
        } else {
            ++it;
        }
    }

    // Start new render streams
    for (const auto& [key, devId] : needed) {
        if (renderStreams_.find(key) == renderStreams_.end()) {
            auto rs = std::make_unique<WasapiRenderStream>(devId, sampleRate_);
            rs->start();
            renderStreams_[key] = std::move(rs);
            deviceAccumBuffers_[key].assign(static_cast<size_t>(bufferFrames_) * 2, 0.0f);
        }
    }
    rebuildCompiledPlanLocked();
}

void AudioEngine::rebuildCompiledPlanLocked() {
    CompiledPlan plan;
    plan.channels.reserve(channels_.size());
    for (auto& [_, ch] : channels_) {
        if (ch) plan.channels.push_back(ch.get());
    }

    plan.allAccumBufs.reserve(deviceAccumBuffers_.size());
    for (auto& [_, vec] : deviceAccumBuffers_) {
        plan.allAccumBufs.push_back(&vec);
    }

    const std::wstring monLow = toLowerW(monitorDeviceId_);
    plan.mixes.reserve(mixes_.size());
    for (auto& [mixId, mix] : mixes_) {
        if (!mix) continue;
        CompiledMixPlan mp;
        mp.mix = mix.get();
        mp.cells.reserve(channels_.size());
        for (auto& [chId, ch] : channels_) {
            if (!ch) continue;
            auto cit = matrix_.find(cellKey(chId, mixId));
            if (cit != matrix_.end()) {
                mp.cells.push_back({ch.get(), &cit->second});
            }
        }
        std::unordered_set<std::wstring> addedKeys;
        for (const auto& devId : mix->outputDeviceIds) {
            if (devId.empty()) continue;
            const std::wstring devLow = toLowerW(devId);
            if (mixId == monitorMixId_ && !monLow.empty() && devLow == monLow) {
                continue;
            }
            if (!addedKeys.insert(devLow).second) {
                continue;
            }
            auto it = deviceAccumBuffers_.find(devLow);
            if (it != deviceAccumBuffers_.end()) {
                mp.outputAccumBufs.push_back(&it->second);
            }
        }
        plan.mixes.push_back(std::move(mp));
    }

    if (monitorMixId_ >= 0 && !monLow.empty()) {
        auto mit = mixes_.find(monitorMixId_);
        auto ait = deviceAccumBuffers_.find(monLow);
        if (mit != mixes_.end() && mit->second && ait != deviceAccumBuffers_.end()) {
            plan.monitorMix = mit->second.get();
            plan.monitorAccumBuf = &ait->second;
        }
    }

    plan.renders.reserve(renderStreams_.size());
    for (auto& [devKey, rs] : renderStreams_) {
        if (!rs) continue;
        auto ait = deviceAccumBuffers_.find(devKey);
        if (ait != deviceAccumBuffers_.end()) {
            plan.renders.push_back({rs.get(), &ait->second});
        }
    }

    compiledPlan_ = std::move(plan);
}

void AudioEngine::discoveryThreadMain() {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(hrCom);

    // Wait briefly on fresh startup until channels/mixes are registered so the
    // very first session scan maps live apps immediately instead of wasting a pass on an empty graph!
    {
        bool empty = false;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            empty = channels_.empty() && mixes_.empty();
        }
        if (empty && !stopRequested_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> wlk(discoveryWakeMutex_);
            discoveryWakeCv_.wait_for(wlk, std::chrono::milliseconds(60), [&]() {
                return discoveryWakeFlag_ || stopRequested_.load(std::memory_order_acquire);
            });
            discoveryWakeFlag_ = false;
        }
    }

    // Own COM device watcher strictly inside MTA discoveryThreadMain (same apartment for init & teardown!)
    sessionRouter_.startDeviceWatcher();
    uint64_t lastDevSeq = sessionRouter_.deviceChangeSeq();
    std::unordered_map<int32_t, std::pair<uint64_t, uint64_t>> capRetryBackoff; // chId -> (nextMs, delayMs)
    std::unordered_map<uint32_t, std::wstring> lastAttemptedRouteTargets; // pid -> last attempted lowercased targetEp
    uint64_t renderRetryNextMs = 0;
    uint64_t renderRetryDelayMs = 1000;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        const uint64_t curDevSeq = sessionRouter_.deviceChangeSeq();
        if (curDevSeq != lastDevSeq) {
            lastDevSeq = curDevSeq;
            capRetryBackoff.clear();
            renderRetryNextMs = 0;
            renderRetryDelayMs = 1000;
            usbMicServer_.refreshUnresolvedEndpoints();
        }
        const uint64_t loopNowMs = GetTickCount64();
        std::wstring silentSinkCopy;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            silentSinkCopy = silentSinkDeviceId_;
        }
        auto sessions = sessionRouter_.enumerateSessions(silentSinkCopy);

        {
            std::lock_guard<std::mutex> lk(sessionsCacheMutex_);
            cachedSessions_ = sessions;
        }

        // Map sessions to channels & manage Process Loopback / Direct Session Volume
        struct DirectVolCmd {
            uint32_t pid;
            std::wstring endpointId;
            float volume;
            bool muted;
        };
        struct RouteCmd {
            uint32_t pid;
            std::wstring targetEp;
            bool trackAutoRoute;
        };
        std::vector<DirectVolCmd> volCmds;
        std::vector<RouteCmd> routeCmds;
        std::vector<std::unique_ptr<WasapiCaptureStream>> staleCaps;
        std::vector<std::unique_ptr<WasapiRenderStream>> staleRenders;

        {
            std::lock_guard<std::mutex> lk(stateMutex_);

            // Collect all active BSS Virtual Channel Playback Sink endpoint IDs (lowercased!) so any app
            // outputting to "<Channel> (BSS Virtual Audio)" bypasses duplicate Windows Process Loopback!
            // Windows Process Loopback (INCLUDE_TARGET_PROCESS_TREE) captures ALL render streams of a PID
            // across EVERY endpoint in Windows — including our USB sink — so if a PID or process is
            // streaming to any BSS Virtual Channel Sink, we MUST exclude that PID & process tree from
            // Process Loopback across ALL channels to guarantee zero double-audio / echo!
            std::unordered_map<std::wstring, int32_t> usbSinkEpToCh;
            std::unordered_map<int32_t, std::wstring> chToUsbSinkEp;
            for (const auto& [chId, ch] : channels_) {
                if (ch && ch->usbSinkEnabled) {
                    std::wstring ep = usbMicServer_.getChannelSinkEndpointId(chId);
                    if (!ep.empty()) {
                        usbSinkEpToCh[toLowerW(ep)] = chId;
                        chToUsbSinkEp[chId] = ep;
                    }
                }
            }

            // Collect all process names explicitly claimed by BSS_SRC_APPS channels + map proc -> target USB sink.
            // Auto-routing each assigned app's Windows Per-App Default Endpoint (eConsole/eMultimedia) directly
            // into its channel's "<Channel> (BSS Virtual Audio)" sink (just like Elgato Wave Link!):
            //   1. Ensures Discord APPLICATION audio (videos, chimes, pings, streams) flows cleanly into its
            //      assigned channel while Discord CALL/VOICE audio independently follows Discord's Voice & Video
            //      Output Device — allowing BOTH to be heard cleanly (together OR on separate channels!) with ZERO echo!
            //   2. Eliminates Process Loopback & 1-second idle-resume lag on assigned apps (Browser, Music, Game, Discord).
            std::unordered_set<std::wstring> claimedProcs;
            std::unordered_map<std::wstring, std::wstring> procToTargetSinkEp;
            for (const auto& [chId, ch] : channels_) {
                if (ch && ch->sourceType == BSS_SRC_APPS) {
                    auto epIt = chToUsbSinkEp.find(chId);
                    const std::wstring targetEp = (epIt != chToUsbSinkEp.end()) ? epIt->second : L"";
                    for (const auto& pn : ch->processNamesLower) {
                        claimedProcs.insert(pn);
                        if (!targetEp.empty()) {
                            procToTargetSinkEp[pn] = targetEp;
                        }
                    }
                }
            }

            if (policyConfigSupported_) {
                const uint64_t nowMs = GetTickCount64();
                std::unordered_set<uint32_t> desiredRoutedPids;
                for (const auto& s : sessions) {
                    if (s.pid == 0 || s.processName.empty()) continue;
                    auto pit = procToTargetSinkEp.find(s.processName);
                    if (pit == procToTargetSinkEp.end()) continue;
                    desiredRoutedPids.insert(s.pid);
                    const std::wstring& targetEp = pit->second;
                    const std::wstring targetEpLow = toLowerW(targetEp);
                    // Respect explicit in-app output selection (e.g. Discord Voice & Video -> "Discord (BSS Virtual Audio)"
                    // when separating Discord app audio and call audio across two channels!): never yank a PID
                    // away from another BSS Virtual Channel Playback Sink!
                    const bool onAnotherBssSink =
                        !s.endpointId.empty() && usbSinkEpToCh.count(toLowerW(s.endpointId)) > 0;
                    auto rtIt = autoRoutedPidTargets_.find(s.pid);
                    const bool targetChanged = (rtIt == autoRoutedPidTargets_.end() || toLowerW(rtIt->second) != targetEpLow);
                    // Also self-heal if the app is actively playing on a DIFFERENT non-BSS endpoint (e.g. user just
                    // switched Windows Default Output to "System (BSS Virtual Audio)" while Edge/Discord was open!)
                    const bool playingOnWrongEndpoint =
                        s.active && !s.endpointId.empty() && !onAnotherBssSink && toLowerW(s.endpointId) != targetEpLow;
                    if ((targetChanged && !onAnotherBssSink) || playingOnWrongEndpoint) {
                        const auto prevTickIt = lastRerouteTickMs_.find(s.pid);
                        const auto prevAttemptIt = lastAttemptedRouteTargets.find(s.pid);
                        const bool attemptTargetChanged =
                            (prevAttemptIt == lastAttemptedRouteTargets.end() || prevAttemptIt->second != targetEpLow);
                        if (attemptTargetChanged || prevTickIt == lastRerouteTickMs_.end() || (nowMs - prevTickIt->second) >= 1800) {
                            routeCmds.push_back({s.pid, targetEp, true});
                            lastRerouteTickMs_[s.pid] = nowMs;
                            lastAttemptedRouteTargets[s.pid] = targetEpLow;
                        }
                    }
                }
                // If an app was unassigned from all BSS_SRC_APPS channels while still running, restore to Windows Default;
                // only erase from autoRoutedPidTargets_ after routeProcessToEndpoint(pid, L"") succeeds!
                // Prune exited PIDs immediately so Windows PID reuse never confuses routing state.
                for (auto it = autoRoutedPidTargets_.begin(); it != autoRoutedPidTargets_.end();) {
                    const uint32_t pid = it->first;
                    bool stillInSessions = false;
                    for (const auto& s : sessions) {
                        if (s.pid == pid) { stillInSessions = true; break; }
                    }
                    if (!stillInSessions) {
                        lastRerouteTickMs_.erase(pid);
                        lastAttemptedRouteTargets.erase(pid);
                        it = autoRoutedPidTargets_.erase(it);
                    } else if (desiredRoutedPids.count(pid) == 0) {
                        const auto prevTickIt = lastRerouteTickMs_.find(pid);
                        const auto prevAttemptIt = lastAttemptedRouteTargets.find(pid);
                        const bool attemptTargetChanged =
                            (prevAttemptIt == lastAttemptedRouteTargets.end() || !prevAttemptIt->second.empty());
                        if (attemptTargetChanged || prevTickIt == lastRerouteTickMs_.end() || (nowMs - prevTickIt->second) >= 1800) {
                            routeCmds.push_back({pid, L"", true});
                            lastRerouteTickMs_[pid] = nowMs;
                            lastAttemptedRouteTargets[pid] = L"";
                        }
                        ++it;
                    } else {
                        ++it;
                    }
                }
            }

            std::unordered_set<uint32_t> usbSinkRoutedPids;
            std::unordered_map<int32_t, int32_t> usbSinkAppCounts;
            for (const auto& s : sessions) {
                if (s.endpointId.empty()) continue;
                const auto sit = usbSinkEpToCh.find(toLowerW(s.endpointId));
                if (sit == usbSinkEpToCh.end()) continue;
                const int32_t ownerChId = sit->second;
                // Only count an inactive (state=0) session if its channel explicitly owns that process
                // (prevents stale state=0 Edge sessions on "System (BSS Virtual Audio)" from suppressing routing!)
                auto ownerIt = channels_.find(ownerChId);
                const bool ownerClaimsProc = (ownerIt != channels_.end() && ownerIt->second &&
                    ownerIt->second->sourceType == BSS_SRC_APPS &&
                    std::find(ownerIt->second->processNamesLower.begin(),
                              ownerIt->second->processNamesLower.end(),
                              s.processName) != ownerIt->second->processNamesLower.end());
                const bool sinkLive = s.active || (ownerClaimsProc && usbMicServer_.isChannelSinkStreaming(ownerChId, 5000));
                if (sinkLive) {
                    ++usbSinkAppCounts[ownerChId];
                    // Track exact PID (NOT blanket process name!) so multi-process apps like Discord
                    // can cleanly separate Call Audio (Voice PID -> "Discord (BSS Virtual Audio)")
                    // from Application Audio (Renderer PID -> another channel) without suppressing either!
                    if (s.pid != 0) usbSinkRoutedPids.insert(s.pid);
                    // Ensure Windows Volume Mixer never leaves an app muted/attenuated on a BSS Virtual Sink
                    // (BSS's own channel fader & mute button control the level!).
                    if (s.active) {
                        volCmds.push_back({s.pid, s.endpointId, 1.0f, false});
                    }
                }
            }
            usbSinkExcludedPids_ = usbSinkRoutedPids;

            // Determine the primary monitored output device ID (for Direct Mode zero-echo volume control)
            std::wstring primaryMonDev = monitorDeviceId_;
            int32_t primaryMixId = monitorMixId_;
            if (primaryMixId < 0 && !mixes_.empty()) {
                primaryMixId = mixes_.begin()->first;
            }

            for (auto& [chId, ch] : channels_) {
                if (!ch) continue;

                // Restart failed hardware/loopback capture streams with exponential backoff (1s->5s, reset on hot-plug)
                // so an unplugged mic never causes a thread-spawn storm while dragging sliders!
                if ((ch->sourceType == BSS_SRC_CAPTURE_DEVICE || ch->sourceType == BSS_SRC_RENDER_LOOPBACK) &&
                    !ch->deviceId.empty()) {
                    if (!ch->deviceCapture || ch->deviceCapture->hasFailed()) {
                        auto& bo = capRetryBackoff[chId];
                        if (loopNowMs >= bo.first) {
                            if (ch->deviceCapture) staleCaps.push_back(std::move(ch->deviceCapture));
                            ch->deviceCapture = std::make_unique<WasapiCaptureStream>(
                                ch->sourceType == BSS_SRC_CAPTURE_DEVICE ? CaptureKind::PhysicalCapture : CaptureKind::EndpointLoopback,
                                ch->deviceId, 0, sampleRate_);
                            ch->deviceCapture->start();
                            uint64_t nextDelay = bo.second == 0 ? 1000 : std::min<uint64_t>(bo.second * 2, 5000);
                            bo = { loopNowMs + nextDelay, nextDelay };
                        }
                    } else {
                        capRetryBackoff.erase(chId);
                    }
                }

                if (ch->sourceType != BSS_SRC_APPS && ch->sourceType != BSS_SRC_SYSTEM_OTHER) {
                    continue;
                }

                // Find matching active sessions for this channel
                std::unordered_set<uint32_t> matchedPids;
                std::unordered_set<uint32_t> activePids;
                std::unordered_map<uint32_t, std::wstring> pidEp;
                float bestPeak = 0.0f;
                int32_t matchedCount = 0;

                for (const auto& s : sessions) {
                    // Any app outputting to ANY BSS Virtual Channel Playback Sink ("Discord (BSS Virtual Audio)",
                    // "Game (BSS Virtual Audio)", etc.) is ingested natively via UsbMicServer ISO OUT ->
                    // skip Process Loopback & Direct Mode session volume hijack strictly per-endpoint and per-PID
                    // so a second app assigned to the same BSS_SRC_APPS channel that hasn't routed to the USB sink
                    // yet is still tracked and captured cleanly without double-audio!
                    if (!s.endpointId.empty() && usbSinkEpToCh.count(toLowerW(s.endpointId)) > 0) {
                        continue;
                    }
                    if (s.pid != 0 && usbSinkRoutedPids.count(s.pid) > 0) {
                        continue;
                    }
                    bool match = false;
                    if (ch->sourceType == BSS_SRC_APPS) {
                        for (const auto& targetName : ch->processNamesLower) {
                            if (s.processName == targetName) {
                                match = true;
                                break;
                            }
                        }
                    } else if (ch->sourceType == BSS_SRC_SYSTEM_OTHER) {
                        if (claimedProcs.find(s.processName) == claimedProcs.end()) {
                            match = true;
                        }
                    }

                    if (!match) continue;
                    ++matchedCount;
                    bestPeak = std::max(bestPeak, s.peakLevel);
                    if (s.pid != 0) {
                        matchedPids.insert(s.pid);
                        if (s.active) activePids.insert(s.pid);
                        pidEp[s.pid] = s.endpointId;
                    }
                }

                const auto scIt = usbSinkAppCounts.find(chId);
                ch->activeAppCount = matchedCount + (scIt != usbSinkAppCounts.end() ? scIt->second : 0);
                ch->sessionPeakFallback = bestPeak;
                ch->pidEndpoints = pidEp;

                // If a Silent Virtual Sink is configured, route matched app PIDs to the Silent Sink
                const std::wstring silentSinkLower = toLowerW(silentSinkDeviceId_);
                const std::wstring monitorDevLower = toLowerW(monitorDeviceId_);
                const std::wstring primaryMonLower = toLowerW(primaryMonDev);
                if (!silentSinkDeviceId_.empty()) {
                    for (const auto& [pid, ep] : pidEp) {
                        if (toLowerW(ep) != silentSinkLower) {
                            routeCmds.push_back({pid, silentSinkDeviceId_, false});
                        }
                    }
                }

                // Determine if we need Process Loopback for this channel:
                // Needed whenever:
                //   (a) Silent Virtual Sink is active (full isolated DSP + independent mixes), OR
                //   (b) Channel is routed to at least one mix whose output device differs from the app's current endpoint!
                auto needsLoopbackForPid = [&](uint32_t pid) -> bool {
                    if (!silentSinkDeviceId_.empty()) return true;
                    const auto epIt = pidEp.find(pid);
                    const std::wstring appEpLower = (epIt != pidEp.end()) ? toLowerW(epIt->second) : L"";
                    for (const auto& [mixId, mix] : mixes_) {
                        auto cit = matrix_.find(cellKey(chId, mixId));
                        if (cit == matrix_.end() || !cit->second.routed) continue;
                        for (const auto& outDev : mix->outputDeviceIds) {
                            if (!outDev.empty() && toLowerW(outDev) != appEpLower) return true;
                        }
                        if (mixId == monitorMixId_ && !monitorDevLower.empty() && monitorDevLower != appEpLower) {
                            return true;
                        }
                    }
                    return false;
                };

                // Direct Mode session volume control: if app is rendering directly to a physical device
                // that is ALSO the primary mix's output (no silent sink), drive ISimpleAudioVolume so
                // the user gets instant zero-echo per-app volume & mute control!
                if (silentSinkDeviceId_.empty() && primaryMixId >= 0) {
                    auto cit = matrix_.find(cellKey(chId, primaryMixId));
                    float effVol = ch->targetVolume;
                    bool effMute = ch->muted;
                    if (cit != matrix_.end() && cit->second.routed) {
                        effVol = std::clamp(ch->targetVolume * cit->second.targetVolume, 0.0f, 1.0f);
                        effMute = effMute || cit->second.muted;
                    } else if (cit != matrix_.end() && !cit->second.routed) {
                        // If explicitly unrouted from Personal Mix, mute in Direct Mode
                        effMute = true;
                    }
                    if (monitorMuted_ && primaryMixId == monitorMixId_) {
                        effMute = true;
                    }

                    for (const auto& [pid, ep] : pidEp) {
                        if (!primaryMonLower.empty() && toLowerW(ep) == primaryMonLower) {
                            volCmds.push_back({pid, ep, effVol, effMute});
                        }
                    }
                }

                // Keep Process Loopback streams WARM for any matched PID whose WASAPI session still exists
                // (not only while actively playing!) — idle event-driven capture streams use ~0.00% CPU
                // and eliminate the 1-second lag when an idle channel starts playing again!
                for (auto pit = ch->procCaptures.begin(); pit != ch->procCaptures.end();) {
                    const uint32_t pid = pit->first;
                    const bool keep = matchedPids.count(pid) > 0 && needsLoopbackForPid(pid) &&
                                      pit->second && !pit->second->hasFailed();
                    if (!keep) {
                        if (pit->second) staleCaps.push_back(std::move(pit->second));
                        pit = ch->procCaptures.erase(pit);
                    } else {
                        ++pit;
                    }
                }

                // Spawn Process Loopback streams for matched PIDs that need it (prefer active first, cap 6/channel)
                for (uint32_t pid : activePids) {
                    if (ch->procCaptures.size() >= 6) break;
                    if (ch->procCaptures.find(pid) == ch->procCaptures.end() && needsLoopbackForPid(pid)) {
                        auto cap = std::make_unique<WasapiCaptureStream>(
                            CaptureKind::ProcessLoopback, L"", pid, sampleRate_);
                        cap->start();
                        ch->procCaptures[pid] = std::move(cap);
                    }
                }
                for (uint32_t pid : matchedPids) {
                    if (ch->procCaptures.size() >= 6) break;
                    if (ch->procCaptures.find(pid) == ch->procCaptures.end() && needsLoopbackForPid(pid)) {
                        auto cap = std::make_unique<WasapiCaptureStream>(
                            CaptureKind::ProcessLoopback, L"", pid, sampleRate_);
                        cap->start();
                        ch->procCaptures[pid] = std::move(cap);
                    }
                }
            }

            // Precompute Direct Mode skipEcho flags for every matrix cell right here (eliminates 400/s heap allocations in audio thread!)
            const bool isolatedSink = !silentSinkDeviceId_.empty();
            for (const auto& [mixId, mix] : mixes_) {
                if (!mix) continue;
                std::unordered_set<std::wstring> mixOutEps;
                mixOutEps.reserve(mix->outputDeviceIds.size() + 1);
                for (const auto& outDev : mix->outputDeviceIds) {
                    if (!outDev.empty()) mixOutEps.insert(toLowerW(outDev));
                }
                if (mixId == monitorMixId_ && !monitorDeviceId_.empty()) {
                    mixOutEps.insert(toLowerW(monitorDeviceId_));
                }
                for (const auto& [chId, ch] : channels_) {
                    if (!ch) continue;
                    auto cit = matrix_.find(cellKey(chId, mixId));
                    if (cit == matrix_.end()) continue;
                    bool skip = false;
                    if (!isolatedSink && (ch->sourceType == BSS_SRC_APPS || ch->sourceType == BSS_SRC_SYSTEM_OTHER)) {
                        for (const auto& [pid, ep] : ch->pidEndpoints) {
                            if (!ep.empty() && mixOutEps.count(toLowerW(ep)) > 0) { skip = true; break; }
                        }
                    }
                    cit->second.skipEcho = skip;
                }
            }

            // Re-check any failed render streams with exponential backoff (reset immediately on hot-plug!)
            bool anyRenderFailed = false;
            for (const auto& [_, rs] : renderStreams_) {
                if (rs && rs->hasFailed()) { anyRenderFailed = true; break; }
            }
            if (anyRenderFailed) {
                if (loopNowMs >= renderRetryNextMs) {
                    syncRenderStreamsLocked(staleRenders);
                    renderRetryNextMs = loopNowMs + renderRetryDelayMs;
                    renderRetryDelayMs = std::min<uint64_t>(renderRetryDelayMs * 2, 5000);
                }
            } else {
                renderRetryNextMs = 0;
                renderRetryDelayMs = 1000;
            }
        }

        // Stop stale capture/render streams strictly OUTSIDE stateMutex_ so mixerThreadMain()
        // and UI meter reads NEVER stall during WASAPI/USB PnP transitions!
        for (auto& c : staleCaps) {
            if (c) c->stop();
        }
        for (auto& r : staleRenders) {
            if (r) r->stop();
        }

        // Execute COM session volume & routing commands outside stateMutex_
        std::vector<RouteCmd> succeededAutoRoutes;
        for (const auto& r : routeCmds) {
            const bool ok = sessionRouter_.routeProcessToEndpoint(r.pid, r.targetEp);
            if (ok && r.trackAutoRoute) {
                succeededAutoRoutes.push_back(r);
            }
        }
        if (!succeededAutoRoutes.empty()) {
            std::lock_guard<std::mutex> lk(stateMutex_);
            for (const auto& r : succeededAutoRoutes) {
                if (r.targetEp.empty()) {
                    autoRoutedPidTargets_.erase(r.pid);
                    lastRerouteTickMs_.erase(r.pid);
                    lastAttemptedRouteTargets.erase(r.pid);
                } else {
                    autoRoutedPidTargets_[r.pid] = r.targetEp;
                }
            }
        }
        for (const auto& cmd : volCmds) {
            sessionRouter_.applySessionVolume(cmd.pid, cmd.endpointId, cmd.volume, cmd.muted);
        }

        // Event-driven discovery: coalesce rapid UI slider drags (min 150ms pacing) so COM session
        // enumeration never runs at 60 Hz during active fader interaction; background fallback every 2000ms.
        {
            const uint64_t elapsedMs = GetTickCount64() - loopNowMs;
            if (elapsedMs < 150 && !stopRequested_.load(std::memory_order_acquire)) {
                std::unique_lock<std::mutex> wlk(discoveryWakeMutex_);
                discoveryWakeCv_.wait_for(wlk, std::chrono::milliseconds(150 - elapsedMs), [&]() {
                    return stopRequested_.load(std::memory_order_acquire);
                });
            }
            std::unique_lock<std::mutex> wlk(discoveryWakeMutex_);
            discoveryWakeCv_.wait_for(wlk, std::chrono::milliseconds(2000), [&]() {
                return discoveryWakeFlag_ || stopRequested_.load(std::memory_order_acquire);
            });
            discoveryWakeFlag_ = false;
        }
    }

    sessionRouter_.stopDeviceWatcher();
    if (comInit) CoUninitialize();
}

void AudioEngine::mixerThreadMain() {
    // Enable hardware FTZ/DAZ on the real-time audio thread (eliminates denormal float stalls!)
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(hrCom);

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    // High-resolution waitable timer (Windows 10 1803+ / Windows 11)
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) {
        timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    const double blockDurationUs = (static_cast<double>(bufferFrames_) * 1e6) / static_cast<double>(sampleRate_);
    const int64_t period100ns = static_cast<int64_t>(std::llround(blockDurationUs * 10.0));

    LARGE_INTEGER nextDue{};
    QueryPerformanceCounter(&nextDue);
    LARGE_INTEGER qpf{};
    QueryPerformanceFrequency(&qpf);
    const double ticksPerSec = static_cast<double>(qpf.QuadPart);
    const int64_t blockTicks = static_cast<int64_t>(std::llround((static_cast<double>(bufferFrames_) / static_cast<double>(sampleRate_)) * ticksPerSec));

    float smoothedCpu = 0.0f;
    bool hasPrevStart = false;
    int64_t prevStartTick = 0;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        LARGE_INTEGER tStart{};
        QueryPerformanceCounter(&tStart);

        const bool trackPerf = perfTelemetryEnabled_.load(std::memory_order_relaxed);
        BlockTiming bt{};
        processAudioBlock(static_cast<size_t>(bufferFrames_), trackPerf ? &bt : nullptr);
        const uint64_t blockIdx = totalBlocks_.fetch_add(1, std::memory_order_relaxed) + 1;

        LARGE_INTEGER tEnd{};
        QueryPerformanceCounter(&tEnd);
        const double procUs = (static_cast<double>(tEnd.QuadPart - tStart.QuadPart) * 1e6) / ticksPerSec;
        const float instCpu = static_cast<float>((procUs / std::max(blockDurationUs, 100.0)) * 100.0);
        smoothedCpu = smoothedCpu * 0.90f + instCpu * 0.10f;
        cpuLoadPercent_.store(std::clamp(smoothedCpu, 0.0f, 100.0f), std::memory_order_relaxed);

        if (trackPerf) {
            float jitterUs = 0.0f;
            if (hasPrevStart) {
                const double actualPeriodUs = (static_cast<double>(tStart.QuadPart - prevStartTick) * 1e6) / ticksPerSec;
                jitterUs = static_cast<float>(std::fabs(actualPeriodUs - blockDurationUs));
            }
            recordPerfBlock(blockIdx, static_cast<float>(procUs), jitterUs, bt);
        }
        prevStartTick = tStart.QuadPart;
        hasPrevStart = true;

        nextDue.QuadPart += blockTicks;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        int64_t waitTicks = nextDue.QuadPart - now.QuadPart;
        if (waitTicks < -blockTicks * 2) {
            // Resync clock if thread was stalled (e.g., game shader hitch or PC wake) so we don't burst empty blocks!
            nextDue.QuadPart = now.QuadPart;
            waitTicks = 0;
        }
        if (waitTicks > 0 && timer) {
            const int64_t wait100ns = static_cast<int64_t>((static_cast<double>(waitTicks) / ticksPerSec) * 1e7);
            if (wait100ns > 1000) {
                LARGE_INTEGER relDue{};
                relDue.QuadPart = -std::min(wait100ns, period100ns * 2);
                const DWORD waitTimeoutMs = static_cast<DWORD>(std::ceil(blockDurationUs / 1000.0) * 2.0) + 15;
                SetWaitableTimer(timer, &relDue, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, waitTimeoutMs);
            }
        }
    }

    if (timer) CloseHandle(timer);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (comInit) CoUninitialize();
}

void AudioEngine::recordPerfBlock(uint64_t blockIdx, float totalUs, float jitterUs, const BlockTiming& bt) {
    const uint32_t xrunDelta = (bt.totalXrunsNow >= lastObservedXruns_) ? (bt.totalXrunsNow - lastObservedXruns_) : 0u;
    lastObservedXruns_ = bt.totalXrunsNow;

    uint32_t reasonMask = 0;
    if (totalUs > 2500.0f) reasonMask |= BSS_SPIKE_AUDIO_OVERRUN;
    if (bt.lockWaitUs > 500.0f) reasonMask |= BSS_SPIKE_LOCK_WAIT;
    if (jitterUs > 3000.0f) reasonMask |= BSS_SPIKE_TIMER_JITTER;
    if (xrunDelta > 0) reasonMask |= BSS_SPIKE_XRUN;
    if (bt.dspUs > 1500.0f) reasonMask |= BSS_SPIKE_DSP_HOT;
    if (bt.vstUs > 1500.0f) reasonMask |= BSS_SPIKE_VST_HOT;

    if (reasonMask != 0) {
        const uint32_t w = spikeWriteIdx_.load(std::memory_order_relaxed);
        const uint32_t r = spikeReadIdx_.load(std::memory_order_acquire);
        if ((w - r) < kSpikeRingCap) {
            FILETIME ft{};
            GetSystemTimeAsFileTime(&ft);
            const uint64_t ticks100ns = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            const uint64_t unixMs = (ticks100ns >= 116444736000000000ULL)
                ? ((ticks100ns - 116444736000000000ULL) / 10000ULL)
                : 0ULL;
            BssAudioSpikeEvent& ev = spikeRing_[w & (kSpikeRingCap - 1)];
            ev.timestampMs = unixMs;
            ev.blockIndex = blockIdx;
            ev.totalUs = totalUs;
            ev.lockWaitUs = bt.lockWaitUs;
            ev.captureUs = bt.captureUs;
            ev.dspUs = bt.dspUs;
            ev.vstUs = bt.vstUs;
            ev.mixUs = bt.mixUs;
            ev.renderUs = bt.renderUs;
            ev.jitterUs = jitterUs;
            ev.xrunDelta = xrunDelta;
            ev.slowestChannelId = bt.slowestChannelId;
            ev.slowestChannelUs = bt.slowestChannelUs;
            ev.reasonMask = reasonMask;
            spikeWriteIdx_.store(w + 1, std::memory_order_release);
        }
    }

    // Non-blocking try_lock: NEVER stall the real-time audio thread even for 1 microsecond!
    std::unique_lock<std::mutex> lk(perfWindowMutex_, std::try_to_lock);
    if (!lk.owns_lock()) return;

    ++perfWindow_.blocks;
    if (reasonMask != 0) ++perfWindow_.spikes;
    perfWindow_.xruns += xrunDelta;
    if (perfWindow_.sampleCount < PerfWindowAccum::kMaxSamples) {
        perfWindow_.totalUs[perfWindow_.sampleCount++] = totalUs;
    }
    if (totalUs > perfWindow_.totalMaxUs) perfWindow_.totalMaxUs = totalUs;
    if (bt.lockWaitUs > perfWindow_.lockWaitMaxUs) perfWindow_.lockWaitMaxUs = bt.lockWaitUs;
    if (bt.captureUs > perfWindow_.captureMaxUs) perfWindow_.captureMaxUs = bt.captureUs;
    if (bt.dspUs > perfWindow_.dspMaxUs) perfWindow_.dspMaxUs = bt.dspUs;
    if (bt.vstUs > perfWindow_.vstMaxUs) perfWindow_.vstMaxUs = bt.vstUs;
    if (bt.mixUs > perfWindow_.mixMaxUs) perfWindow_.mixMaxUs = bt.mixUs;
    if (bt.renderUs > perfWindow_.renderMaxUs) perfWindow_.renderMaxUs = bt.renderUs;
    if (jitterUs > perfWindow_.jitterMaxUs) perfWindow_.jitterMaxUs = jitterUs;
    if (bt.slowestChannelUs > perfWindow_.slowestChannelMaxUs) {
        perfWindow_.slowestChannelMaxUs = bt.slowestChannelUs;
        perfWindow_.slowestChannelId = bt.slowestChannelId;
    }
}

bool AudioEngine::pollPerfWindow(BssPerfWindowSnapshot& out) {
    out = {};
    PerfWindowAccum snap{};
    {
        std::lock_guard<std::mutex> lk(perfWindowMutex_);
        snap = perfWindow_;
        perfWindow_.reset();
    }
    out.blocksInWindow = snap.blocks;
    out.spikesInWindow = snap.spikes;
    out.xrunsInWindow = snap.xruns;
    out.slowestChannelId = snap.slowestChannelId;
    out.totalMaxUs = snap.totalMaxUs;
    out.lockWaitMaxUs = snap.lockWaitMaxUs;
    out.captureMaxUs = snap.captureMaxUs;
    out.dspMaxUs = snap.dspMaxUs;
    out.vstMaxUs = snap.vstMaxUs;
    out.mixMaxUs = snap.mixMaxUs;
    out.renderMaxUs = snap.renderMaxUs;
    out.jitterMaxUs = snap.jitterMaxUs;
    out.slowestChannelMaxUs = snap.slowestChannelMaxUs;
    if (snap.sampleCount > 0) {
        std::sort(snap.totalUs, snap.totalUs + snap.sampleCount);
        const uint32_t n = snap.sampleCount;
        out.totalP50Us = snap.totalUs[n / 2];
        out.totalP95Us = snap.totalUs[std::min(n - 1, (n * 95) / 100)];
        out.totalP99Us = snap.totalUs[std::min(n - 1, (n * 99) / 100)];
    }
    return true;
}

int32_t AudioEngine::drainAudioSpikes(BssAudioSpikeEvent* out, int32_t maxCount) {
    if (!out || maxCount <= 0) return 0;
    const uint32_t w = spikeWriteIdx_.load(std::memory_order_acquire);
    uint32_t r = spikeReadIdx_.load(std::memory_order_relaxed);
    int32_t count = 0;
    while (r != w && count < maxCount) {
        out[count++] = spikeRing_[r & (kSpikeRingCap - 1)];
        ++r;
    }
    if (count > 0) {
        spikeReadIdx_.store(r, std::memory_order_release);
    }
    return count;
}

void AudioEngine::processAudioBlock(size_t frames, BlockTiming* timingOut) {
    auto qpcNowFn = []() -> int64_t {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    };
    static const double kInvQpcUs = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? (1e6 / static_cast<double>(f.QuadPart)) : 0.1;
    }();

    const int64_t tPreLock = timingOut ? qpcNowFn() : 0;
    std::lock_guard<std::mutex> lk(stateMutex_);
    const int64_t tPostLock = timingOut ? qpcNowFn() : 0;
    if (timingOut) {
        timingOut->lockWaitUs = static_cast<float>((tPostLock - tPreLock) * kInvQpcUs);
    }

    constexpr float kSmoothCoeff = 0.008f; // smooth ~2.5ms parameter ramp (zero zipper noise)
    const size_t totalFloats = frames * 2;
    if (tmpCapBuf_.size() < totalFloats) tmpCapBuf_.assign(totalFloats, 0.0f);

    // 1. Capture + Process each Input Channel (Compiled flat pointer plan — ZERO tree/hash walks, ZERO allocs!)
    for (ChannelNode* ch : compiledPlan_.channels) {
        const int64_t tChStart = timingOut ? qpcNowFn() : 0;
        const int32_t chId = ch->id;
        if (ch->audioBuf.size() != totalFloats) ch->audioBuf.assign(totalFloats, 0.0f);
        else std::memset(ch->audioBuf.data(), 0, totalFloats * sizeof(float));

        bool hasPcmSource = false;
        bool hasUsbSink = false;

        if (ch->sourceType == BSS_SRC_SOUNDBOARD) {
            if (soundboard_.activeVoiceCount() > 0) {
                soundboard_.renderAdd(ch->audioBuf.data(), frames);
                hasPcmSource = true;
            }
            if (ch->usbSinkEnabled && usbMicServer_.pullChannelSinkAudio(chId, tmpCapBuf_.data(), frames, sampleRate_)) {
                avxAddInPlace(ch->audioBuf.data(), tmpCapBuf_.data(), totalFloats);
                hasPcmSource = true;
                hasUsbSink = true;
            }
        } else if (ch->sourceType == BSS_SRC_CAPTURE_DEVICE || ch->sourceType == BSS_SRC_RENDER_LOOPBACK) {
            if (ch->deviceCapture && ch->deviceCapture->isRunning()) {
                if (ch->deviceCapture->readFrames(ch->audioBuf.data(), frames) > 0) {
                    hasPcmSource = true;
                }
            }
        } else if (ch->sourceType == BSS_SRC_APPS || ch->sourceType == BSS_SRC_SYSTEM_OTHER) {
            ch->usbSinkWasStreaming = ch->usbSinkEnabled &&
                usbMicServer_.isChannelSinkStreaming(chId, 4000, ch->usbSinkWasStreaming);
            if (ch->usbSinkEnabled && usbMicServer_.pullChannelSinkAudio(chId, tmpCapBuf_.data(), frames, sampleRate_)) {
                avxAddInPlace(ch->audioBuf.data(), tmpCapBuf_.data(), totalFloats);
                hasPcmSource = true;
                hasUsbSink = true;
            }
            for (auto& [pid, pc] : ch->procCaptures) {
                if (pc && pc->isRunning()) {
                    const size_t got = pc->readFrames(tmpCapBuf_.data(), frames);
                    if (got == 0) continue;
                    // 0ms real-time echo guard: suppress ProcessLoopback strictly for PIDs routed to any
                    // BSS USB playback sink so a second un-routed app on a multi-app channel is never silenced!
                    const bool suppressPc = (usbSinkExcludedPids_.count(pid) > 0);
                    if (!suppressPc) {
                        avxAddInPlace(ch->audioBuf.data(), tmpCapBuf_.data(), totalFloats);
                        hasPcmSource = true;
                    }
                }
            }
        }
        ch->hasUsbSinkSignal = hasUsbSink;
        const int64_t tAfterCap = timingOut ? qpcNowFn() : 0;
        if (timingOut) timingOut->captureUs += static_cast<float>((tAfterCap - tChStart) * kInvQpcUs);

        // Pre-fader metering
        float preL = 0.0f, preR = 0.0f, preRms = 0.0f;
        if (hasPcmSource) {
            measureStereo(ch->audioBuf.data(), frames, preL, preR, preRms);
        }
        if (!hasPcmSource && ch->sessionPeakFallback > 0.0f) {
            preL = preR = ch->sessionPeakFallback;
        }
        decayMeter(ch->prePeakL, preL);
        decayMeter(ch->prePeakR, preR);

        // Run Built-in Real-Time DSP Chain + VST3 Plugin Slots
        // Also let reverb/delay VST3 tails & compressor/gate meters decay smoothly after audio stops!
        bool hasActiveVst = false;
        for (const auto& vst : ch->vstSlots) {
            if (vst && vst->isLoaded() && !vst->isBypassed()) {
                hasActiveVst = true;
                break;
            }
        }
        if (hasPcmSource) {
            ch->tailBlocksRemaining = hasActiveVst ? 150 : 30;
        }
        const bool fullyMutedSettled =
            ch->muted && ch->targetGain == 0.0f && ch->currentGain < 1e-5f && !ch->dsp.isRtaActive();
        const bool shouldRunFx = (hasPcmSource || ch->tailBlocksRemaining > 0) && !fullyMutedSettled;
        if (shouldRunFx) {
            const bool isTailBlock = !hasPcmSource;
            const int64_t tDsp0 = timingOut ? qpcNowFn() : 0;
            ch->dsp.process(ch->audioBuf.data(), frames);
            const int64_t tDsp1 = timingOut ? qpcNowFn() : 0;
            if (timingOut) timingOut->dspUs += static_cast<float>((tDsp1 - tDsp0) * kInvQpcUs);

            if (!ch->dsp.isMasterBypassed() && hasActiveVst) {
                const int64_t tVst0 = timingOut ? qpcNowFn() : 0;
                for (auto& vst : ch->vstSlots) {
                    if (vst && vst->isLoaded() && !vst->isBypassed()) {
                        vst->processInterleavedStereo(ch->audioBuf.data(), static_cast<int32_t>(frames));
                    }
                }
                const int64_t tVst1 = timingOut ? qpcNowFn() : 0;
                if (timingOut) timingOut->vstUs += static_cast<float>((tVst1 - tVst0) * kInvQpcUs);
            }
            if (isTailBlock) {
                float tL = 0.0f, tR = 0.0f, tRms = 0.0f;
                measureStereo(ch->audioBuf.data(), frames, tL, tR, tRms);
                if (tL > 1e-5f || tR > 1e-5f) {
                    hasPcmSource = true;
                    --ch->tailBlocksRemaining;
                } else {
                    ch->tailBlocksRemaining = 0;
                }
            }
        } else if (!hasPcmSource) {
            ch->tailBlocksRemaining = 0;
        }
        if (timingOut) {
            const float chUs = static_cast<float>((qpcNowFn() - tChStart) * kInvQpcUs);
            if (chUs > timingOut->slowestChannelUs) {
                timingOut->slowestChannelUs = chUs;
                timingOut->slowestChannelId = chId;
            }
        }

        // Apply Channel Master Volume & Mute smoothly (fast AVX2 path when slider is steady!)
        const float tgtGain = ch->targetGain;
        float g = ch->currentGain;
        if (hasPcmSource) {
            if (std::fabs(tgtGain - g) < 1e-5f) {
                g = tgtGain;
                if (g == 0.0f) {
                    std::memset(ch->audioBuf.data(), 0, totalFloats * sizeof(float));
                    hasPcmSource = false;
                } else if (std::fabs(g - 1.0f) > 1e-5f) {
                    avxScaleInPlace(ch->audioBuf.data(), totalFloats, g);
                }
            } else {
                float* ab = ch->audioBuf.data();
                for (size_t i = 0; i < frames; ++i) {
                    g += (tgtGain - g) * kSmoothCoeff;
                    ab[i * 2] *= g;
                    ab[i * 2 + 1] *= g;
                }
            }
        } else {
            g = tgtGain;
        }
        ch->currentGain = g;
        ch->hasSignal = hasPcmSource;

        // Post-fader metering
        float postL = 0.0f, postR = 0.0f, postRms = 0.0f;
        if (hasPcmSource) {
            measureStereo(ch->audioBuf.data(), frames, postL, postR, postRms);
            if (postL < 1e-7f && postR < 1e-7f) ch->hasSignal = false;
        } else if (ch->sessionPeakFallback > 0.0f) {
            postL = postR = ch->sessionPeakFallback * (ch->muted ? 0.0f : std::min(ch->targetVolume, 1.0f));
            postRms = postL * 0.707f;
        }
        decayMeter(ch->postPeakL, postL);
        decayMeter(ch->postPeakR, postR);
        decayMeter(ch->rms, postRms);
    }

    // 2. Zero Mix & Device accumulation buffers (flat pointer sweep — zero map traversal!)
    const int64_t tMix0 = timingOut ? qpcNowFn() : 0;
    for (auto& mp : compiledPlan_.mixes) {
        MixNode* mix = mp.mix;
        if (mix->mixBuf.size() != totalFloats) mix->mixBuf.assign(totalFloats, 0.0f);
        else std::memset(mix->mixBuf.data(), 0, totalFloats * sizeof(float));
    }
    for (std::vector<float>* acc : compiledPlan_.allAccumBufs) {
        if (acc->size() != totalFloats) acc->assign(totalFloats, 0.0f);
        else std::memset(acc->data(), 0, totalFloats * sizeof(float));
    }

    // 3. Matrix Mixing (Channels -> Mixes) — Compiled Flat Plan: ZERO map/hash lookups, ZERO wstring allocs, AVX2 FMA!
    for (auto& mp : compiledPlan_.mixes) {
        MixNode* mix = mp.mix;
        const int32_t mixId = mix->id;
        bool mixHasAudio = false;

        for (const auto& cr : mp.cells) {
            ChannelNode* ch = cr.ch;
            MatrixCellState& cell = *cr.cell;
            const float tgtCellGain = cell.routed ? cell.targetGain : 0.0f;
            float cg = cell.currentGain;
            if (!cell.routed && cg < 1e-5f) {
                cell.currentGain = 0.0f;
                continue;
            }

            // Direct-mode skipEcho ONLY prevents physical-speaker double-play of Process Loopback audio —
            // NEVER block audio arriving via a BSS Virtual Playback Sink (e.g. "Discord (BSS Virtual Audio)")!
            if ((cell.skipEcho && !ch->hasUsbSinkSignal) || !ch->hasSignal) {
                cell.currentGain = tgtCellGain;
                continue;
            }

            if (std::fabs(tgtCellGain - cg) < 1e-5f) {
                cg = tgtCellGain;
                if (cg > 1e-5f) {
                    if (std::fabs(cg - 1.0f) < 1e-5f) {
                        avxAddInPlace(mix->mixBuf.data(), ch->audioBuf.data(), totalFloats);
                    } else {
                        avxMixAddScaled(mix->mixBuf.data(), ch->audioBuf.data(), totalFloats, cg);
                    }
                    mixHasAudio = true;
                }
            } else {
                float* mb = mix->mixBuf.data();
                const float* cb = ch->audioBuf.data();
                for (size_t i = 0; i < frames; ++i) {
                    cg += (tgtCellGain - cg) * kSmoothCoeff;
                    mb[i * 2] += cb[i * 2] * cg;
                    mb[i * 2 + 1] += cb[i * 2 + 1] * cg;
                }
                mixHasAudio = true;
            }
            cell.currentGain = cg;
        }

        // Apply Mix Master Volume & Soft Safety Clipping (only if non-silent!)
        const float tgtMixGain = mix->targetGain;
        float mg = mix->currentGain;
        float mPeakL = 0.0f, mPeakR = 0.0f, mRms = 0.0f;

        if (mixHasAudio) {
            if (std::fabs(tgtMixGain - mg) < 1e-5f) {
                mg = tgtMixGain;
                if (mg == 0.0f) {
                    std::memset(mix->mixBuf.data(), 0, totalFloats * sizeof(float));
                    mixHasAudio = false;
                } else if (std::fabs(mg - 1.0f) > 1e-5f) {
                    avxScaleInPlace(mix->mixBuf.data(), totalFloats, mg);
                }
            } else {
                float* mb = mix->mixBuf.data();
                for (size_t i = 0; i < frames; ++i) {
                    mg += (tgtMixGain - mg) * kSmoothCoeff;
                    mb[i * 2] *= mg;
                    mb[i * 2 + 1] *= mg;
                }
            }
            if (mixHasAudio) {
                measureStereo(mix->mixBuf.data(), frames, mPeakL, mPeakR, mRms);
                // C1-continuous soft-knee safety clipper above 0.98 (zero cliff discontinuity!)
                if (mPeakL > 0.98f || mPeakR > 0.98f) {
                    float* mb = mix->mixBuf.data();
                    for (size_t i = 0; i < totalFloats; ++i) {
                        const float x = mb[i];
                        const float ax = std::fabs(x);
                        if (ax > 0.98f) {
                            const float y = 0.98f + 0.02f * std::tanh((ax - 0.98f) / 0.02f);
                            mb[i] = (x >= 0.0f) ? y : -y;
                        }
                    }
                    mPeakL = std::min(mPeakL, 1.0f);
                    mPeakR = std::min(mPeakR, 1.0f);
                }
            }
        } else {
            mg = tgtMixGain;
        }
        mix->currentGain = mg;

        decayMeter(mix->peakL, mPeakL);
        decayMeter(mix->peakR, mPeakR);
        decayMeter(mix->rms, mRms);

        // Direct Zero-Hop PCM Feed to Virtual USB Microphone (skip sustained silent blocks!)
        if (mix->usbMicEnabled && (mixHasAudio || mix->lastHadAudio)) {
            usbMicServer_.pushMixAudio(mixId, mix->mixBuf.data(), frames, sampleRate_);
        }
        mix->lastHadAudio = mixHasAudio;

        // Accumulate into every pre-resolved output endpoint bound to this mix (ZERO toLowerW allocs!)
        if (mixHasAudio) {
            for (std::vector<float>* acc : mp.outputAccumBufs) {
                avxAddInPlace(acc->data(), mix->mixBuf.data(), totalFloats);
            }
        }
    }

    // 4. Route the Monitored Mix ("Listening to [Mix] on [Device]") — pre-resolved pointers!
    if (compiledPlan_.monitorMix && compiledPlan_.monitorAccumBuf) {
        const float tgtMonGain = monitorTargetGain_;
        float mg = monitorCurrentGain_;
        if (!compiledPlan_.monitorMix->lastHadAudio) {
            monitorCurrentGain_ = tgtMonGain;
        } else {
            const float* src = compiledPlan_.monitorMix->mixBuf.data();
            float* dst = compiledPlan_.monitorAccumBuf->data();
            if (std::fabs(tgtMonGain - mg) < 1e-5f) {
                mg = tgtMonGain;
                if (mg > 1e-5f) {
                    if (std::fabs(mg - 1.0f) < 1e-5f) avxAddInPlace(dst, src, totalFloats);
                    else avxMixAddScaled(dst, src, totalFloats, mg);
                }
            } else {
                for (size_t i = 0; i < frames; ++i) {
                    mg += (tgtMonGain - mg) * kSmoothCoeff;
                    dst[i * 2] += src[i * 2] * mg;
                    dst[i * 2 + 1] += src[i * 2 + 1] * mg;
                }
            }
            monitorCurrentGain_ = mg;
        }
    }

    // 5. Push accumulated audio to each active WASAPI Render Stream (pre-resolved pointers!)
    const int64_t tRen0 = timingOut ? qpcNowFn() : 0;
    if (timingOut) timingOut->mixUs = static_cast<float>((tRen0 - tMix0) * kInvQpcUs);
    uint32_t totalXruns = 0;
    for (const auto& rp : compiledPlan_.renders) {
        if (rp.stream->isRunning()) {
            rp.stream->pushFrames(rp.accumBuf->data(), frames);
        }
        if (timingOut) totalXruns += rp.stream->xrunCount();
    }
    if (timingOut) {
        timingOut->renderUs = static_cast<float>((qpcNowFn() - tRen0) * kInvQpcUs);
        timingOut->totalXrunsNow = totalXruns;
    }
}

int32_t AudioEngine::getChannelMeters(BssChannelMeters* out, int32_t maxCount) {
    if (!out || maxCount <= 0) return 0;
    std::lock_guard<std::mutex> lk(stateMutex_);
    int32_t n = 0;
    for (const auto& [chId, ch] : channels_) {
        if (n >= maxCount) break;
        if (!ch) continue;
        BssChannelMeters m{};
        m.channelId = chId;
        m.prePeakL = ch->prePeakL.load(std::memory_order_relaxed);
        m.prePeakR = ch->prePeakR.load(std::memory_order_relaxed);
        m.postPeakL = ch->postPeakL.load(std::memory_order_relaxed);
        m.postPeakR = ch->postPeakR.load(std::memory_order_relaxed);
        m.rms = ch->rms.load(std::memory_order_relaxed);
        const auto dt = ch->dsp.getTelemetry();
        m.gateGainDb = dt.gateGainDb;
        m.compGainRedDb = dt.compGainRedDb;
        m.compInputDb = dt.compInputDb;
        m.deEsserGainRedDb = dt.deEsserGainRedDb;
        m.limiterGainRedDb = dt.limiterGainRedDb;
        m.gateOpen = dt.gateOpen ? 1 : 0;
        m.isClipping = dt.isClipping ? 1 : 0;
        m.activeAppCount = ch->activeAppCount;
        out[n++] = m;
    }
    return n;
}

int32_t AudioEngine::getChannelSpectrum(int32_t channelId, float* outBinsDb, int32_t binCount) {
    if (!outBinsDb || binCount <= 0) return 0;
    std::lock_guard<std::mutex> lk(stateMutex_);
    auto it = channels_.find(channelId);
    if (it == channels_.end() || !it->second) return 0;
    return it->second->dsp.copySpectrumDb(outBinsDb, binCount);
}

int32_t AudioEngine::getMixMeters(BssMixMeters* out, int32_t maxCount) {
    if (!out || maxCount <= 0) return 0;
    std::lock_guard<std::mutex> lk(stateMutex_);
    int32_t n = 0;
    for (const auto& [mixId, mix] : mixes_) {
        if (n >= maxCount) break;
        if (!mix) continue;
        BssMixMeters m{};
        m.mixId = mixId;
        m.peakL = mix->peakL.load(std::memory_order_relaxed);
        m.peakR = mix->peakR.load(std::memory_order_relaxed);
        m.rms = mix->rms.load(std::memory_order_relaxed);
        out[n++] = m;
    }
    return n;
}

bool AudioEngine::loadSoundPad(int32_t padId, const std::wstring& path, float volume, int32_t playMode,
                               float trimStartSec, float trimEndSec, float fadeInSec, float fadeOutSec) {
    return soundboard_.loadPad(padId, path, volume, playMode, trimStartSec, trimEndSec, fadeInSec, fadeOutSec);
}

int32_t AudioEngine::getSoundPadWaveform(int32_t padId, float* outPeaks, int32_t peakCount, float* outDurationSec) {
    return soundboard_.getWaveform(padId, outPeaks, peakCount, outDurationSec);
}

void AudioEngine::unloadSoundPad(int32_t padId) {
    soundboard_.unloadPad(padId);
}

bool AudioEngine::triggerSoundPad(int32_t padId) {
    return soundboard_.triggerPad(padId);
}

void AudioEngine::stopSoundPad(int32_t padId) {
    soundboard_.stopPad(padId);
}

void AudioEngine::stopAllSoundPads() {
    soundboard_.stopAll();
}

int32_t AudioEngine::getSoundPadStates(BssSoundPadState* out, int32_t maxCount) {
    return soundboard_.getStates(out, maxCount);
}

int32_t AudioEngine::scanVst3(const std::wstring& extraDirs, BssVstPluginInfo* out, int32_t maxPlugins) {
    if (!out || maxPlugins <= 0) return 0;
    auto list = scanVst3Plugins(extraDirs);
    const int32_t n = std::min<int32_t>(static_cast<int32_t>(list.size()), maxPlugins);
    for (int32_t i = 0; i < n; ++i) out[i] = list[i];
    return n;
}

bool AudioEngine::addVst3ToChannel(int32_t channelId, int32_t slotIndex, const std::wstring& pluginPath, const std::string& classIdHex) {
    if (slotIndex < 0 || slotIndex >= BSS_MAX_VST_SLOTS) return false;
    auto inst = std::make_shared<Vst3PluginInstance>();
    if (!inst->load(pluginPath, classIdHex, static_cast<double>(sampleRate_), bufferFrames_)) {
        return false;
    }
    std::shared_ptr<Vst3PluginInstance> old;
    bool inserted = false;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it != channels_.end() && it->second) {
            old = std::move(it->second->vstSlots[slotIndex]);
            it->second->vstSlots[slotIndex] = inst;
            inserted = true;
        }
    }
    // Never unload/join VST3 editor threads while holding stateMutex_!
    if (old) old->unload();
    if (!inserted && inst) inst->unload();
    return inserted;
}

bool AudioEngine::removeVst3FromChannel(int32_t channelId, int32_t slotIndex) {
    if (slotIndex < 0 || slotIndex >= BSS_MAX_VST_SLOTS) return false;
    std::shared_ptr<Vst3PluginInstance> old;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it == channels_.end() || !it->second) return false;
        old = std::move(it->second->vstSlots[slotIndex]);
    }
    if (old) old->unload();
    return true;
}

bool AudioEngine::setVst3Bypass(int32_t channelId, int32_t slotIndex, bool bypassed) {
    if (slotIndex < 0 || slotIndex >= BSS_MAX_VST_SLOTS) return false;
    std::shared_ptr<Vst3PluginInstance> slot;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it == channels_.end() || !it->second || !it->second->vstSlots[slotIndex]) return false;
        slot = it->second->vstSlots[slotIndex];
    }
    slot->setBypass(bypassed);
    return true;
}

bool AudioEngine::openVst3Editor(int32_t channelId, int32_t slotIndex, const std::wstring& title) {
    if (slotIndex < 0 || slotIndex >= BSS_MAX_VST_SLOTS) return false;
    std::shared_ptr<Vst3PluginInstance> slot;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it == channels_.end() || !it->second || !it->second->vstSlots[slotIndex]) return false;
        slot = it->second->vstSlots[slotIndex];
    }
    return slot->openEditor(title);
}

bool AudioEngine::closeVst3Editor(int32_t channelId, int32_t slotIndex) {
    if (slotIndex < 0 || slotIndex >= BSS_MAX_VST_SLOTS) return false;
    std::shared_ptr<Vst3PluginInstance> slot;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it == channels_.end() || !it->second || !it->second->vstSlots[slotIndex]) return false;
        slot = it->second->vstSlots[slotIndex];
    }
    slot->closeEditor();
    return true;
}

std::string AudioEngine::getVst3StateBase64(int32_t channelId, int32_t slotIndex) {
    if (slotIndex < 0 || slotIndex >= BSS_MAX_VST_SLOTS) return {};
    std::shared_ptr<Vst3PluginInstance> slot;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it == channels_.end() || !it->second || !it->second->vstSlots[slotIndex]) return {};
        slot = it->second->vstSlots[slotIndex];
    }
    return slot->getStateBase64();
}

bool AudioEngine::setVst3StateBase64(int32_t channelId, int32_t slotIndex, const std::string& b64) {
    if (slotIndex < 0 || slotIndex >= BSS_MAX_VST_SLOTS || b64.empty()) return false;
    std::shared_ptr<Vst3PluginInstance> slot;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        auto it = channels_.find(channelId);
        if (it == channels_.end() || !it->second || !it->second->vstSlots[slotIndex]) return false;
        slot = it->second->vstSlots[slotIndex];
    }
    return slot->setStateBase64(b64);
}

} // namespace bss
