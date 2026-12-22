#pragma once

#include "bss_engine_api.h"
#include "dsp_chain.h"
#include "session_router.h"
#include "soundboard.h"
#include "usb_mic_server.h"
#include "vst3_host.h"
#include "wasapi_capture.h"
#include "wasapi_render.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bss {

struct MatrixCellState {
    bool routed = false;
    float targetVolume = 1.0f;
    float targetGain = 1.0f; // precomputed sliderToGain (zero pow in audio thread!)
    bool muted = false;
    bool skipEcho = false;   // precomputed in discovery thread (zero unordered_set allocs in audio thread!)
    float currentGain = 1.0f; // smoothed in audio thread
};

struct ChannelNode {
    int32_t id = 0;
    BssChannelSourceType sourceType = BSS_SRC_APPS;
    std::wstring deviceId;
    std::vector<std::wstring> processNamesLower;

    float targetVolume = 1.0f;
    float targetGain = 1.0f;
    bool muted = false;
    float currentGain = 1.0f;
    bool hasSignal = false;
    bool hasUsbSinkSignal = false;
    bool usbSinkEnabled = false;
    bool usbSinkWasStreaming = false;

    // Audio sources
    std::unique_ptr<WasapiCaptureStream> deviceCapture; // for CaptureDevice or RenderLoopback
    std::unordered_map<uint32_t, std::unique_ptr<WasapiCaptureStream>> procCaptures; // PID -> process loopback

    // Direct-mode session tracking (apps playing directly on physical endpoints)
    std::vector<uint32_t> directPids;
    std::unordered_map<uint32_t, std::wstring> pidEndpoints;
    float sessionPeakFallback = 0.0f;
    int32_t activeAppCount = 0;

    // DSP & VST3
    ChannelDspChain dsp;
    std::shared_ptr<Vst3PluginInstance> vstSlots[BSS_MAX_VST_SLOTS];
    int32_t tailBlocksRemaining = 0;

    // Working audio buffer (interleaved stereo float32)
    std::vector<float> audioBuf;

    // Lock-free meters
    std::atomic<float> prePeakL{0.0f};
    std::atomic<float> prePeakR{0.0f};
    std::atomic<float> postPeakL{0.0f};
    std::atomic<float> postPeakR{0.0f};
    std::atomic<float> rms{0.0f};
};

struct MixNode {
    int32_t id = 0;
    float targetVolume = 1.0f;
    float targetGain = 1.0f;
    bool muted = false;
    bool usbMicEnabled = false;
    bool lastHadAudio = false;
    float currentGain = 1.0f;

    std::vector<std::wstring> outputDeviceIds;
    std::vector<float> mixBuf; // interleaved stereo float32

    std::atomic<float> peakL{0.0f};
    std::atomic<float> peakR{0.0f};
    std::atomic<float> rms{0.0f};
};

class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();

    bool init(int32_t sampleRate, int32_t bufferFrames);
    void shutdown();

    bool getTelemetry(BssEngineTelemetry& out);
    void setPerfTelemetryEnabled(bool enabled) { perfTelemetryEnabled_.store(enabled, std::memory_order_release); }
    bool pollPerfWindow(BssPerfWindowSnapshot& out);
    int32_t drainAudioSpikes(BssAudioSpikeEvent* out, int32_t maxCount);

    // Devices & sessions
    int32_t enumDevices(BssAudioDeviceInfo* out, int32_t maxCount);
    int32_t enumSessions(BssAudioSessionInfo* out, int32_t maxCount);
    bool setSilentSinkDevice(const std::wstring& deviceId);
    bool routeAppToDevice(uint32_t pid, const std::wstring& deviceId);
    void restoreAllAppRoutes();
    bool testPolicyConfig();
    bool renameAudioEndpoint(const std::wstring& deviceId, const std::wstring& newDesc, const std::wstring& newInterfaceName);
    int32_t getDeviceSidetoneState(const std::wstring& deviceId);
    bool setDeviceSidetoneMuted(const std::wstring& deviceId, bool muted);
    uint64_t deviceChangeSeq() const { return sessionRouter_.deviceChangeSeq(); }

    // Unlimited Virtual USB Microphones (for Output Mixes)
    bool enableUsbMicForMix(int32_t mixId, const std::wstring& mixName);
    bool disableUsbMicForMix(int32_t mixId);
    bool renameUsbMicForMix(int32_t mixId, const std::wstring& mixName);
    std::wstring getUsbMicEndpointId(int32_t mixId) const;
    int32_t activeUsbMicCount() const;

    // Unlimited Virtual USB Playback Channels (for Input Channels -> Windows/Discord Output Devices)
    bool enableUsbChannelSink(int32_t channelId, const std::wstring& channelName);
    bool disableUsbChannelSink(int32_t channelId);
    bool renameUsbChannelSink(int32_t channelId, const std::wstring& channelName);
    std::wstring getUsbChannelSinkEndpointId(int32_t channelId) const;
    int32_t activeUsbChannelSinkCount() const;

    // Channels
    bool upsertChannel(int32_t id, BssChannelSourceType srcType, const std::wstring& deviceId,
                       const std::wstring& procNamesSemi, float volume, bool muted);
    bool removeChannel(int32_t id);
    bool setChannelVolume(int32_t id, float volume, bool muted);
    bool setChannelDsp(int32_t id, const BssDspParams& params);

    // Mixes & Monitor
    bool upsertMix(int32_t id, float volume, bool muted, const std::wstring& outputDeviceIdsSemi);
    bool removeMix(int32_t id);
    bool setMonitorRouting(int32_t monitorMixId, const std::wstring& monitorDeviceId, float volume, bool muted);

    // Matrix routing
    bool setMatrixCell(int32_t channelId, int32_t mixId, bool routed, float volume, bool muted);

    // Metering & Live RTA Spectrum
    int32_t getChannelMeters(BssChannelMeters* out, int32_t maxCount);
    int32_t getMixMeters(BssMixMeters* out, int32_t maxCount);
    int32_t getChannelSpectrum(int32_t channelId, float* outBinsDb, int32_t binCount);

    // Soundboard
    bool loadSoundPad(int32_t padId, const std::wstring& path, float volume, int32_t playMode,
                      float trimStartSec = 0.0f, float trimEndSec = 0.0f, float fadeInSec = 0.0f, float fadeOutSec = 0.0f);
    int32_t getSoundPadWaveform(int32_t padId, float* outPeaks, int32_t peakCount, float* outDurationSec);
    void unloadSoundPad(int32_t padId);
    bool triggerSoundPad(int32_t padId);
    void stopSoundPad(int32_t padId);
    void stopAllSoundPads();
    int32_t getSoundPadStates(BssSoundPadState* out, int32_t maxCount);

    // VST3
    int32_t scanVst3(const std::wstring& extraDirs, BssVstPluginInfo* out, int32_t maxPlugins);
    bool addVst3ToChannel(int32_t channelId, int32_t slotIndex, const std::wstring& pluginPath, const std::string& classIdHex);
    bool removeVst3FromChannel(int32_t channelId, int32_t slotIndex);
    bool setVst3Bypass(int32_t channelId, int32_t slotIndex, bool bypassed);
    bool openVst3Editor(int32_t channelId, int32_t slotIndex, const std::wstring& title);
    bool closeVst3Editor(int32_t channelId, int32_t slotIndex);
    std::string getVst3StateBase64(int32_t channelId, int32_t slotIndex);
    bool setVst3StateBase64(int32_t channelId, int32_t slotIndex, const std::string& b64);

private:
    static uint64_t cellKey(int32_t chId, int32_t mixId) {
        return (static_cast<uint64_t>(static_cast<uint32_t>(chId)) << 32) | static_cast<uint32_t>(mixId);
    }

    struct CompiledCellRef {
        ChannelNode* ch = nullptr;
        MatrixCellState* cell = nullptr;
    };
    struct CompiledMixPlan {
        MixNode* mix = nullptr;
        std::vector<CompiledCellRef> cells;
        std::vector<std::vector<float>*> outputAccumBufs;
    };
    struct CompiledRenderPlan {
        WasapiRenderStream* stream = nullptr;
        std::vector<float>* accumBuf = nullptr;
    };
    struct CompiledPlan {
        std::vector<ChannelNode*> channels;
        std::vector<CompiledMixPlan> mixes;
        std::vector<std::vector<float>*> allAccumBufs;
        MixNode* monitorMix = nullptr;
        std::vector<float>* monitorAccumBuf = nullptr;
        std::vector<CompiledRenderPlan> renders;
    };

    struct BlockTiming {
        float lockWaitUs = 0.0f;
        float captureUs = 0.0f;
        float dspUs = 0.0f;
        float vstUs = 0.0f;
        float mixUs = 0.0f;
        float renderUs = 0.0f;
        int32_t slowestChannelId = -1;
        float slowestChannelUs = 0.0f;
        uint32_t totalXrunsNow = 0;
    };

    void mixerThreadMain();
    void discoveryThreadMain();
    void syncRenderStreamsLocked(std::vector<std::unique_ptr<WasapiRenderStream>>& outStale);
    void rebuildCompiledPlanLocked();
    void processAudioBlock(size_t frames, BlockTiming* timingOut = nullptr);

    int32_t sampleRate_ = 48000;
    int32_t bufferFrames_ = 480;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};

    mutable std::mutex lifecycleMutex_;
    mutable std::mutex stateMutex_;
    std::map<int32_t, std::unique_ptr<ChannelNode>> channels_;
    std::map<int32_t, std::unique_ptr<MixNode>> mixes_;
    std::unordered_map<uint64_t, MatrixCellState> matrix_;

    // Monitor bus ("Listening to [mix] on [device]")
    int32_t monitorMixId_ = -1;
    std::wstring monitorDeviceId_;
    float monitorTargetVol_ = 1.0f;
    float monitorTargetGain_ = 1.0f;
    bool monitorMuted_ = false;
    float monitorCurrentGain_ = 1.0f;

    // Optional Silent Virtual Sink device ID for full isolated App-Channel DSP & independent per-mix mute
    std::wstring silentSinkDeviceId_;

    // PIDs currently streaming directly into a BSS Virtual Channel Playback Sink ("Discord (BSS Virtual Audio)", etc.)
    // Excluded from Windows Process Loopback across ALL channels so audio can never be captured twice!
    std::unordered_set<uint32_t> usbSinkExcludedPids_;
    // Tracks per-app Windows Default Endpoint routes applied automatically for BSS_SRC_APPS channels -> USB channel sinks
    bool policyConfigSupported_ = false;
    std::unordered_map<uint32_t, std::wstring> autoRoutedPidTargets_;
    std::unordered_map<uint32_t, uint64_t> lastRerouteTickMs_;

    // Shared render streams keyed by canonical lowercase Windows endpoint device ID
    std::unordered_map<std::wstring, std::unique_ptr<WasapiRenderStream>> renderStreams_;
    std::unordered_map<std::wstring, std::vector<float>> deviceAccumBuffers_;
    CompiledPlan compiledPlan_;
    std::vector<float> tmpCapBuf_;

    // Cached session snapshot for fast UI polling
    mutable std::mutex sessionsCacheMutex_;
    std::vector<DiscoveredSession> cachedSessions_;

    // Instant wakeup for discovery thread when volume/topology changes
    std::mutex discoveryWakeMutex_;
    std::condition_variable discoveryWakeCv_;
    bool discoveryWakeFlag_ = false;
    void wakeDiscovery();

    SessionRouter sessionRouter_;
    UsbMicServer usbMicServer_;
    SoundboardEngine soundboard_;

    std::thread mixerThread_;
    std::thread discoveryThread_;

    // Telemetry
    std::atomic<float> cpuLoadPercent_{0.0f};
    std::atomic<uint64_t> totalBlocks_{0};

    // Machine-local Lock-Free Performance Flight Recorder (zero overhead when disabled!)
    std::atomic<bool> perfTelemetryEnabled_{false};
    struct PerfWindowAccum {
        static constexpr size_t kMaxSamples = 1024;
        float totalUs[kMaxSamples]{};
        uint32_t sampleCount = 0;
        uint32_t blocks = 0;
        uint32_t spikes = 0;
        uint32_t xruns = 0;
        int32_t slowestChannelId = -1;
        float totalMaxUs = 0.0f;
        float lockWaitMaxUs = 0.0f;
        float captureMaxUs = 0.0f;
        float dspMaxUs = 0.0f;
        float vstMaxUs = 0.0f;
        float mixMaxUs = 0.0f;
        float renderMaxUs = 0.0f;
        float jitterMaxUs = 0.0f;
        float slowestChannelMaxUs = 0.0f;
        void reset() {
            sampleCount = blocks = spikes = xruns = 0;
            slowestChannelId = -1;
            totalMaxUs = lockWaitMaxUs = captureMaxUs = dspMaxUs = vstMaxUs = 0.0f;
            mixMaxUs = renderMaxUs = jitterMaxUs = slowestChannelMaxUs = 0.0f;
        }
    };
    std::mutex perfWindowMutex_;
    PerfWindowAccum perfWindow_;

    static constexpr size_t kSpikeRingCap = 256; // power of two
    BssAudioSpikeEvent spikeRing_[kSpikeRingCap]{};
    alignas(64) std::atomic<uint32_t> spikeWriteIdx_{0};
    alignas(64) std::atomic<uint32_t> spikeReadIdx_{0};
    uint32_t lastObservedXruns_ = 0;
    void recordPerfBlock(uint64_t blockIdx, float totalUs, float jitterUs, const BlockTiming& bt);
};

} // namespace bss
