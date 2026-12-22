#pragma once

#include <stdint.h>

#ifdef BSS_ENGINE_EXPORTS
#define BSS_API __declspec(dllexport)
#else
#define BSS_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Constants
#define BSS_MAX_CHANNELS 32
#define BSS_MAX_MIXES 16
#define BSS_MAX_MIX_OUTPUTS 8
#define BSS_MAX_EQ_BANDS 8
#define BSS_SPECTRUM_BINS 64
#define BSS_MAX_VST_SLOTS 4
#define BSS_MAX_STR 260
#define BSS_MAX_ID_STR 128

enum BssChannelSourceType : int32_t {
    BSS_SRC_APPS = 0,          // Specific process names (WASAPI Process Loopback / Session control)
    BSS_SRC_CAPTURE_DEVICE = 1,// Physical microphone / capture device
    BSS_SRC_RENDER_LOOPBACK = 2,// Virtual render endpoint loopback (e.g. VB-Cable / Virtual Audio Driver)
    BSS_SRC_SOUNDBOARD = 3,    // Internal built-in soundboard bus
    BSS_SRC_SYSTEM_OTHER = 4   // Catch-all unassigned apps
};

enum BssSoundPlayMode : int32_t {
    BSS_PLAY_OVERLAP = 0,
    BSS_PLAY_RESTART = 1,
    BSS_PLAY_TOGGLE = 2,
    BSS_PLAY_LOOP = 3
};

#pragma pack(push, 8)

struct BssAudioDeviceInfo {
    wchar_t id[BSS_MAX_ID_STR];
    wchar_t name[BSS_MAX_STR];
    wchar_t parentId[BSS_MAX_ID_STR]; // Hardware bus/parent ID for exact Render<->Capture virtual cable pairing
    int32_t isCapture;      // 0 = Render (Playback), 1 = Capture (Recording)
    int32_t isDefault;      // 1 if Windows default for this flow
    int32_t isVirtual;      // Heuristic: 1 if virtual audio device/cable
    int32_t sampleRate;
    int32_t channels;
};

struct BssAudioSessionInfo {
    uint32_t processId;
    wchar_t processName[BSS_MAX_STR];
    wchar_t displayName[BSS_MAX_STR];
    wchar_t exePath[BSS_MAX_STR];
    wchar_t endpointId[BSS_MAX_ID_STR];
    float peakLevel;
    float sessionVolume;
    int32_t isMuted;
    int32_t isActive;
};

struct BssEqBandParams {
    int32_t enabled;
    int32_t filterType; // 0=LowShelf, 1=Bell/Peak, 2=HighShelf, 3=HPF 12dB, 4=LPF 12dB, 5=HPF 24dB, 6=Notch
    float frequencyHz;
    float gainDb;
    float q;
};

struct BssDspParams {
    int32_t masterBypass;

    // Input Gain / Pan / Mono
    int32_t gainEnabled;
    float gainDb;         // -24 to +24
    float pan;            // -1.0 (L) to +1.0 (R)
    int32_t monoDownmix;  // 0 or 1

    // High-Pass Filter + Noise Suppression
    int32_t noiseSuppEnabled;
    float highPassHz;     // 20 to 300 Hz
    float noiseStrength;  // 0.0 to 1.0

    // Noise Gate
    int32_t gateEnabled;
    float gateThresholdDb;// -80 to 0 dB
    float gateAttackMs;   // 0.5 to 50 ms
    float gateHoldMs;     // 0 to 500 ms
    float gateReleaseMs;  // 10 to 1000 ms
    float gateRangeDb;    // -80 to 0 dB (floor attenuation)

    // Pro 8-Band 64-bit Parametric EQ
    int32_t eqEnabled;
    BssEqBandParams eqBands[BSS_MAX_EQ_BANDS];

    // Pro Broadcast Compressor (RMS+Peak Hybrid, SC HPF, Lookahead, Parallel Mix, Auto-Makeup)
    int32_t compEnabled;
    float compThresholdDb;// -60 to 0 dB
    float compRatio;      // 1.0 to 20.0
    float compAttackMs;   // 0.5 to 100 ms
    float compReleaseMs;  // 10 to 1000 ms
    float compMakeupDb;   // -6 to +24 dB
    float compKneeDb;     // 0 to 12 dB
    float compScHpfHz;    // 20 to 250 Hz (plosive-immune sidechain HPF)
    float compMix;        // 0.0 to 1.0 (parallel compression mix)
    int32_t compAutoMakeup;// 0 or 1
    float compLookaheadMs;// 0.0 to 5.0 ms

    // Pro Relative-Sibilance Split-Band De-Esser (Dynamic Biquad + Audition Listen)
    int32_t deEsserEnabled;
    float deEsserFreqHz;      // 3500 to 11000 Hz
    float deEsserThreshDb;    // -50 to 0 dB
    float deEsserAmount;      // 0.0 to 1.0 (legacy strength / sensitivity)
    float deEsserRangeDb;     // 0.0 to 20.0 dB (max attenuation depth)
    float deEsserBandwidthQ;  // 0.5 to 6.0 (dynamic bell Q)
    int32_t deEsserSplitBand; // 1 = split-band dynamic EQ (pro default), 0 = wideband
    int32_t deEsserListen;    // 1 = audition sibilance sidechain band only

    // Brickwall Limiter (Clipguard)
    int32_t limiterEnabled;
    float limiterCeilingDb;// -12.0 to -0.1 dB
    float limiterReleaseMs;// 10 to 500 ms
};

struct BssChannelMeters {
    int32_t channelId;
    float prePeakL;
    float prePeakR;
    float postPeakL;
    float postPeakR;
    float rms;
    float gateGainDb;      // 0 when open, negative when attenuating
    float compGainRedDb;   // negative dB of gain reduction
    float compInputDb;     // live pre-compressor detector dB (drives transfer curve dot)
    float deEsserGainRedDb;// negative dB of sibilance attenuation
    float limiterGainRedDb;// negative dB
    int32_t gateOpen;
    int32_t isClipping;
    int32_t activeAppCount;
};

struct BssMixMeters {
    int32_t mixId;
    float peakL;
    float peakR;
    float rms;
};

struct BssMatrixCellMeters {
    int32_t channelId;
    int32_t mixId;
    float peak;
};

struct BssEngineTelemetry {
    float cpuLoadPercent;
    float audioLatencyMs;
    int32_t sampleRate;
    int32_t bufferFrames;
    uint64_t totalBlocks;
    uint32_t xrunCount;
    int32_t activeCaptureStreams;
    int32_t activeRenderStreams;
    int32_t activeSoundboardVoices;
    int32_t isRunning;
};

struct BssVstPluginInfo {
    wchar_t path[BSS_MAX_STR];
    wchar_t name[BSS_MAX_STR];
    wchar_t vendor[BSS_MAX_STR];
    char classIdHex[36];
};

struct BssSoundPadState {
    int32_t padId;
    int32_t isPlaying;
    float progress; // 0.0 to 1.0
    float durationSec;
};

enum BssSpikeReasonMask : uint32_t {
    BSS_SPIKE_AUDIO_OVERRUN = 1u << 0,
    BSS_SPIKE_LOCK_WAIT     = 1u << 1,
    BSS_SPIKE_TIMER_JITTER  = 1u << 2,
    BSS_SPIKE_XRUN          = 1u << 3,
    BSS_SPIKE_DSP_HOT       = 1u << 4,
    BSS_SPIKE_VST_HOT       = 1u << 5
};

struct BssAudioSpikeEvent {
    uint64_t timestampMs;
    uint64_t blockIndex;
    float totalUs;
    float lockWaitUs;
    float captureUs;
    float dspUs;
    float vstUs;
    float mixUs;
    float renderUs;
    float jitterUs;
    uint32_t xrunDelta;
    int32_t slowestChannelId;
    float slowestChannelUs;
    uint32_t reasonMask;
};

struct BssPerfWindowSnapshot {
    uint32_t blocksInWindow;
    uint32_t spikesInWindow;
    uint32_t xrunsInWindow;
    int32_t slowestChannelId;
    float totalP50Us;
    float totalP95Us;
    float totalP99Us;
    float totalMaxUs;
    float lockWaitMaxUs;
    float captureMaxUs;
    float dspMaxUs;
    float vstMaxUs;
    float mixMaxUs;
    float renderMaxUs;
    float jitterMaxUs;
    float slowestChannelMaxUs;
};

#pragma pack(pop)

// Lifecycle
BSS_API int32_t bss_engine_init(int32_t sampleRate, int32_t bufferFrames);
BSS_API void bss_engine_shutdown();
BSS_API int32_t bss_engine_get_telemetry(BssEngineTelemetry* outTelemetry);
BSS_API void bss_engine_set_perf_telemetry(int32_t enabled);
BSS_API int32_t bss_engine_poll_perf_window(BssPerfWindowSnapshot* outWindow);
BSS_API int32_t bss_engine_drain_spikes(BssAudioSpikeEvent* outEvents, int32_t maxCount);

// Device & Session Enumeration
BSS_API int32_t bss_enum_devices(BssAudioDeviceInfo* outDevices, int32_t maxDevices);
BSS_API int32_t bss_enum_sessions(BssAudioSessionInfo* outSessions, int32_t maxSessions);
BSS_API int32_t bss_set_silent_sink_device(const wchar_t* deviceId);
BSS_API int32_t bss_route_app_to_device(uint32_t processId, const wchar_t* deviceId);
BSS_API int32_t bss_restore_all_app_routes();
BSS_API int32_t bss_test_policy_config();
BSS_API int32_t bss_rename_audio_endpoint(const wchar_t* deviceId, const wchar_t* newDeviceDesc, const wchar_t* newInterfaceName);
BSS_API int32_t bss_get_device_sidetone_state(const wchar_t* deviceId);
BSS_API int32_t bss_set_device_sidetone_muted(const wchar_t* deviceId, int32_t muted);
BSS_API uint64_t bss_get_device_change_seq();

// Unlimited Virtual USB Microphones (Capture-Only for Mixes -> Discord/OBS Input Devices)
BSS_API int32_t bss_usb_mic_driver_available();
BSS_API int32_t bss_usb_mic_enable_for_mix(int32_t mixId, const wchar_t* mixName);
BSS_API int32_t bss_usb_mic_disable_for_mix(int32_t mixId);
BSS_API int32_t bss_usb_mic_rename_for_mix(int32_t mixId, const wchar_t* mixName);
BSS_API int32_t bss_usb_mic_get_endpoint_id(int32_t mixId, wchar_t* outId, int32_t maxLen);
BSS_API int32_t bss_usb_mic_active_count();

// Unlimited Virtual USB Playback Channels (Playback-Only for Input Channels -> Windows/Discord Output Devices)
BSS_API int32_t bss_usb_ch_enable(int32_t channelId, const wchar_t* channelName);
BSS_API int32_t bss_usb_ch_disable(int32_t channelId);
BSS_API int32_t bss_usb_ch_rename(int32_t channelId, const wchar_t* channelName);
BSS_API int32_t bss_usb_ch_get_endpoint_id(int32_t channelId, wchar_t* outId, int32_t maxLen);
BSS_API int32_t bss_usb_ch_active_count();

// Channel Management
BSS_API int32_t bss_channel_upsert(
    int32_t channelId,
    int32_t sourceType,
    const wchar_t* deviceId,
    const wchar_t* processNamesSemicolonSep,
    float masterVolume,
    int32_t muted);
BSS_API int32_t bss_channel_remove(int32_t channelId);
BSS_API int32_t bss_channel_set_volume(int32_t channelId, float volume, int32_t muted);
BSS_API int32_t bss_channel_set_dsp(int32_t channelId, const BssDspParams* params);

// Mix Management
BSS_API int32_t bss_mix_upsert(
    int32_t mixId,
    float masterVolume,
    int32_t muted,
    const wchar_t* outputDeviceIdsSemicolonSep);
BSS_API int32_t bss_mix_remove(int32_t mixId);
BSS_API int32_t bss_set_monitor_routing(int32_t monitorMixId, const wchar_t* monitorDeviceId, float monitorVolume, int32_t monitorMuted);

// Matrix Cell Routing (Channel -> Mix)
BSS_API int32_t bss_matrix_set_cell(int32_t channelId, int32_t mixId, int32_t routed, float volume, int32_t muted);

// Real-Time Metering (lock-free atomic snapshots)
BSS_API int32_t bss_get_channel_meters(BssChannelMeters* outMeters, int32_t maxCount);
BSS_API int32_t bss_get_mix_meters(BssMixMeters* outMeters, int32_t maxCount);
BSS_API int32_t bss_channel_get_spectrum(int32_t channelId, float* outBinsDb, int32_t binCount);

// Soundboard
BSS_API int32_t bss_soundboard_load_pad(int32_t padId, const wchar_t* filePath, float volume, int32_t playMode);
BSS_API int32_t bss_soundboard_load_pad_ex(
    int32_t padId, const wchar_t* filePath, float volume, int32_t playMode,
    float trimStartSec, float trimEndSec, float fadeInSec, float fadeOutSec);
BSS_API int32_t bss_soundboard_get_waveform(int32_t padId, float* outPeaks, int32_t peakCount, float* outDurationSec);
BSS_API int32_t bss_soundboard_unload_pad(int32_t padId);
BSS_API int32_t bss_soundboard_trigger(int32_t padId);
BSS_API int32_t bss_soundboard_stop_pad(int32_t padId);
BSS_API void bss_soundboard_stop_all();
BSS_API int32_t bss_soundboard_get_states(BssSoundPadState* outStates, int32_t maxCount);

// VST3 Plugin Hosting
BSS_API int32_t bss_vst3_scan(const wchar_t* extraDirsSemicolonSep, BssVstPluginInfo* outPlugins, int32_t maxPlugins);
BSS_API int32_t bss_vst3_add_to_channel(int32_t channelId, int32_t slotIndex, const wchar_t* pluginPath, const char* classIdHex);
BSS_API int32_t bss_vst3_remove_from_channel(int32_t channelId, int32_t slotIndex);
BSS_API int32_t bss_vst3_set_bypass(int32_t channelId, int32_t slotIndex, int32_t bypassed);
BSS_API int32_t bss_vst3_open_editor(int32_t channelId, int32_t slotIndex, const wchar_t* windowTitle);
BSS_API int32_t bss_vst3_close_editor(int32_t channelId, int32_t slotIndex);
BSS_API int32_t bss_vst3_get_state(int32_t channelId, int32_t slotIndex, char* outBase64, int32_t maxLen);
BSS_API int32_t bss_vst3_set_state(int32_t channelId, int32_t slotIndex, const char* stateBase64);

#ifdef __cplusplus
}
#endif
