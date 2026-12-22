#include "bss_engine_api.h"
#include "audio_engine.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>

namespace {
std::mutex g_lifecycleMutex;
std::mutex g_engineMutex;
std::shared_ptr<bss::AudioEngine> g_engine;

std::shared_ptr<bss::AudioEngine> getEngine() {
    std::lock_guard<std::mutex> lk(g_engineMutex);
    return g_engine;
}

std::wstring safeWStr(const wchar_t* s) {
    return s ? std::wstring(s) : std::wstring();
}

std::string safeCStr(const char* s) {
    return s ? std::string(s) : std::string();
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
} // namespace

extern "C" {

BSS_API int32_t bss_engine_init(int32_t sampleRate, int32_t bufferFrames) {
    std::lock_guard<std::mutex> lifeLk(g_lifecycleMutex);
    std::shared_ptr<bss::AudioEngine> eng;
    {
        std::lock_guard<std::mutex> lk(g_engineMutex);
        if (!g_engine) {
            g_engine = std::make_shared<bss::AudioEngine>();
        }
        eng = g_engine;
    }
    return eng->init(sampleRate, bufferFrames) ? 1 : 0;
}

BSS_API void bss_engine_shutdown() {
    std::lock_guard<std::mutex> lifeLk(g_lifecycleMutex);
    std::shared_ptr<bss::AudioEngine> old;
    {
        std::lock_guard<std::mutex> lk(g_engineMutex);
        old = std::move(g_engine);
    }
    if (old) {
        old->shutdown();
    }
}

BSS_API int32_t bss_engine_get_telemetry(BssEngineTelemetry* outTelemetry) {
    if (!outTelemetry) return 0;
    auto eng = getEngine();
    return eng && eng->getTelemetry(*outTelemetry) ? 1 : 0;
}

BSS_API void bss_engine_set_perf_telemetry(int32_t enabled) {
    auto eng = getEngine();
    if (eng) eng->setPerfTelemetryEnabled(enabled != 0);
}

BSS_API int32_t bss_engine_poll_perf_window(BssPerfWindowSnapshot* outWindow) {
    if (!outWindow) return 0;
    auto eng = getEngine();
    return eng && eng->pollPerfWindow(*outWindow) ? 1 : 0;
}

BSS_API int32_t bss_engine_drain_spikes(BssAudioSpikeEvent* outEvents, int32_t maxCount) {
    if (!outEvents || maxCount <= 0) return 0;
    auto eng = getEngine();
    return eng ? eng->drainAudioSpikes(outEvents, maxCount) : 0;
}

BSS_API int32_t bss_enum_devices(BssAudioDeviceInfo* outDevices, int32_t maxDevices) {
    if (!outDevices || maxDevices <= 0) return 0;
    auto eng = getEngine();
    if (!eng) {
        bss::SessionRouter sr;
        auto devs = sr.enumerateDevices();
        int32_t n = static_cast<int32_t>(devs.size());
        if (n > maxDevices) n = maxDevices;
        for (int32_t i = 0; i < n; ++i) outDevices[i] = devs[i];
        return n;
    }
    return eng->enumDevices(outDevices, maxDevices);
}

BSS_API int32_t bss_enum_sessions(BssAudioSessionInfo* outSessions, int32_t maxSessions) {
    auto eng = getEngine();
    return eng ? eng->enumSessions(outSessions, maxSessions) : 0;
}

BSS_API int32_t bss_set_silent_sink_device(const wchar_t* deviceId) {
    auto eng = getEngine();
    return eng && eng->setSilentSinkDevice(safeWStr(deviceId)) ? 1 : 0;
}

BSS_API int32_t bss_route_app_to_device(uint32_t processId, const wchar_t* deviceId) {
    auto eng = getEngine();
    return eng && eng->routeAppToDevice(processId, safeWStr(deviceId)) ? 1 : 0;
}

BSS_API int32_t bss_restore_all_app_routes() {
    auto eng = getEngine();
    if (!eng) return 0;
    eng->restoreAllAppRoutes();
    return 1;
}

BSS_API int32_t bss_test_policy_config() {
    auto eng = getEngine();
    if (eng) return eng->testPolicyConfig() ? 1 : 0;
    bss::SessionRouter sr;
    return sr.testPolicyConfigAvailable() ? 1 : 0;
}

BSS_API int32_t bss_rename_audio_endpoint(const wchar_t* deviceId, const wchar_t* newDeviceDesc, const wchar_t* newInterfaceName) {
    auto eng = getEngine();
    if (eng) return eng->renameAudioEndpoint(safeWStr(deviceId), safeWStr(newDeviceDesc), safeWStr(newInterfaceName)) ? 1 : 0;
    bss::SessionRouter sr;
    return sr.renameAudioEndpoint(safeWStr(deviceId), safeWStr(newDeviceDesc), safeWStr(newInterfaceName)) ? 1 : 0;
}

BSS_API int32_t bss_get_device_sidetone_state(const wchar_t* deviceId) {
    auto eng = getEngine();
    if (eng) return eng->getDeviceSidetoneState(safeWStr(deviceId));
    bss::SessionRouter sr;
    return sr.getHardwareSidetoneState(safeWStr(deviceId));
}

BSS_API int32_t bss_set_device_sidetone_muted(const wchar_t* deviceId, int32_t muted) {
    auto eng = getEngine();
    if (eng) return eng->setDeviceSidetoneMuted(safeWStr(deviceId), muted != 0) ? 1 : 0;
    bss::SessionRouter sr;
    return sr.setHardwareSidetoneMuted(safeWStr(deviceId), muted != 0) ? 1 : 0;
}

BSS_API uint64_t bss_get_device_change_seq() {
    auto eng = getEngine();
    return eng ? eng->deviceChangeSeq() : 0;
}

BSS_API int32_t bss_usb_mic_driver_available() {
    return bss::UsbMicServer::isDriverInstalled() ? 1 : 0;
}

BSS_API int32_t bss_usb_mic_enable_for_mix(int32_t mixId, const wchar_t* mixName) {
    auto eng = getEngine();
    return eng && eng->enableUsbMicForMix(mixId, safeWStr(mixName)) ? 1 : 0;
}

BSS_API int32_t bss_usb_mic_disable_for_mix(int32_t mixId) {
    auto eng = getEngine();
    return eng && eng->disableUsbMicForMix(mixId) ? 1 : 0;
}

BSS_API int32_t bss_usb_mic_rename_for_mix(int32_t mixId, const wchar_t* mixName) {
    auto eng = getEngine();
    return eng && eng->renameUsbMicForMix(mixId, safeWStr(mixName)) ? 1 : 0;
}

BSS_API int32_t bss_usb_mic_get_endpoint_id(int32_t mixId, wchar_t* outId, int32_t maxLen) {
    auto eng = getEngine();
    if (!eng || !outId || maxLen <= 0) return 0;
    std::wstring ep = eng->getUsbMicEndpointId(mixId);
    if (ep.empty()) {
        outId[0] = L'\0';
        return 0;
    }
    copyWStr(outId, static_cast<size_t>(maxLen), ep);
    return 1;
}

BSS_API int32_t bss_usb_mic_active_count() {
    auto eng = getEngine();
    return eng ? eng->activeUsbMicCount() : 0;
}

BSS_API int32_t bss_usb_ch_enable(int32_t channelId, const wchar_t* channelName) {
    auto eng = getEngine();
    return eng && eng->enableUsbChannelSink(channelId, safeWStr(channelName)) ? 1 : 0;
}

BSS_API int32_t bss_usb_ch_disable(int32_t channelId) {
    auto eng = getEngine();
    return eng && eng->disableUsbChannelSink(channelId) ? 1 : 0;
}

BSS_API int32_t bss_usb_ch_rename(int32_t channelId, const wchar_t* channelName) {
    auto eng = getEngine();
    return eng && eng->renameUsbChannelSink(channelId, safeWStr(channelName)) ? 1 : 0;
}

BSS_API int32_t bss_usb_ch_get_endpoint_id(int32_t channelId, wchar_t* outId, int32_t maxLen) {
    auto eng = getEngine();
    if (!eng || !outId || maxLen <= 0) return 0;
    std::wstring ep = eng->getUsbChannelSinkEndpointId(channelId);
    if (ep.empty()) {
        outId[0] = L'\0';
        return 0;
    }
    copyWStr(outId, static_cast<size_t>(maxLen), ep);
    return 1;
}

BSS_API int32_t bss_usb_ch_active_count() {
    auto eng = getEngine();
    return eng ? eng->activeUsbChannelSinkCount() : 0;
}

BSS_API int32_t bss_channel_upsert(
    int32_t channelId,
    int32_t sourceType,
    const wchar_t* deviceId,
    const wchar_t* processNamesSemicolonSep,
    float masterVolume,
    int32_t muted) {
    auto eng = getEngine();
    return eng && eng->upsertChannel(
        channelId,
        static_cast<BssChannelSourceType>(sourceType),
        safeWStr(deviceId),
        safeWStr(processNamesSemicolonSep),
        masterVolume,
        muted != 0) ? 1 : 0;
}

BSS_API int32_t bss_channel_remove(int32_t channelId) {
    auto eng = getEngine();
    return eng && eng->removeChannel(channelId) ? 1 : 0;
}

BSS_API int32_t bss_channel_set_volume(int32_t channelId, float volume, int32_t muted) {
    auto eng = getEngine();
    return eng && eng->setChannelVolume(channelId, volume, muted != 0) ? 1 : 0;
}

BSS_API int32_t bss_channel_set_dsp(int32_t channelId, const BssDspParams* params) {
    auto eng = getEngine();
    if (!eng || !params) return 0;
    return eng->setChannelDsp(channelId, *params) ? 1 : 0;
}

BSS_API int32_t bss_mix_upsert(
    int32_t mixId,
    float masterVolume,
    int32_t muted,
    const wchar_t* outputDeviceIdsSemicolonSep) {
    auto eng = getEngine();
    return eng && eng->upsertMix(mixId, masterVolume, muted != 0, safeWStr(outputDeviceIdsSemicolonSep)) ? 1 : 0;
}

BSS_API int32_t bss_mix_remove(int32_t mixId) {
    auto eng = getEngine();
    return eng && eng->removeMix(mixId) ? 1 : 0;
}

BSS_API int32_t bss_set_monitor_routing(int32_t monitorMixId, const wchar_t* monitorDeviceId, float monitorVolume, int32_t monitorMuted) {
    auto eng = getEngine();
    return eng && eng->setMonitorRouting(monitorMixId, safeWStr(monitorDeviceId), monitorVolume, monitorMuted != 0) ? 1 : 0;
}

BSS_API int32_t bss_matrix_set_cell(int32_t channelId, int32_t mixId, int32_t routed, float volume, int32_t muted) {
    auto eng = getEngine();
    return eng && eng->setMatrixCell(channelId, mixId, routed != 0, volume, muted != 0) ? 1 : 0;
}

BSS_API int32_t bss_get_channel_meters(BssChannelMeters* outMeters, int32_t maxCount) {
    auto eng = getEngine();
    return eng ? eng->getChannelMeters(outMeters, maxCount) : 0;
}

BSS_API int32_t bss_get_mix_meters(BssMixMeters* outMeters, int32_t maxCount) {
    auto eng = getEngine();
    return eng ? eng->getMixMeters(outMeters, maxCount) : 0;
}

BSS_API int32_t bss_channel_get_spectrum(int32_t channelId, float* outBinsDb, int32_t binCount) {
    auto eng = getEngine();
    return eng ? eng->getChannelSpectrum(channelId, outBinsDb, binCount) : 0;
}

BSS_API int32_t bss_soundboard_load_pad(int32_t padId, const wchar_t* filePath, float volume, int32_t playMode) {
    auto eng = getEngine();
    return eng && eng->loadSoundPad(padId, safeWStr(filePath), volume, playMode) ? 1 : 0;
}

BSS_API int32_t bss_soundboard_load_pad_ex(
    int32_t padId, const wchar_t* filePath, float volume, int32_t playMode,
    float trimStartSec, float trimEndSec, float fadeInSec, float fadeOutSec) {
    auto eng = getEngine();
    return eng && eng->loadSoundPad(padId, safeWStr(filePath), volume, playMode, trimStartSec, trimEndSec, fadeInSec, fadeOutSec) ? 1 : 0;
}

BSS_API int32_t bss_soundboard_get_waveform(int32_t padId, float* outPeaks, int32_t peakCount, float* outDurationSec) {
    auto eng = getEngine();
    return eng ? eng->getSoundPadWaveform(padId, outPeaks, peakCount, outDurationSec) : 0;
}

BSS_API int32_t bss_soundboard_unload_pad(int32_t padId) {
    auto eng = getEngine();
    if (!eng) return 0;
    eng->unloadSoundPad(padId);
    return 1;
}

BSS_API int32_t bss_soundboard_trigger(int32_t padId) {
    auto eng = getEngine();
    return eng && eng->triggerSoundPad(padId) ? 1 : 0;
}

BSS_API int32_t bss_soundboard_stop_pad(int32_t padId) {
    auto eng = getEngine();
    if (!eng) return 0;
    eng->stopSoundPad(padId);
    return 1;
}

BSS_API void bss_soundboard_stop_all() {
    auto eng = getEngine();
    if (eng) eng->stopAllSoundPads();
}

BSS_API int32_t bss_soundboard_get_states(BssSoundPadState* outStates, int32_t maxCount) {
    auto eng = getEngine();
    return eng ? eng->getSoundPadStates(outStates, maxCount) : 0;
}

BSS_API int32_t bss_vst3_scan(const wchar_t* extraDirsSemicolonSep, BssVstPluginInfo* outPlugins, int32_t maxPlugins) {
    if (!outPlugins || maxPlugins <= 0) return 0;
    auto list = bss::scanVst3Plugins(safeWStr(extraDirsSemicolonSep));
    int32_t n = static_cast<int32_t>(list.size());
    if (n > maxPlugins) n = maxPlugins;
    for (int32_t i = 0; i < n; ++i) outPlugins[i] = list[i];
    return n;
}

BSS_API int32_t bss_vst3_add_to_channel(int32_t channelId, int32_t slotIndex, const wchar_t* pluginPath, const char* classIdHex) {
    auto eng = getEngine();
    return eng && eng->addVst3ToChannel(channelId, slotIndex, safeWStr(pluginPath), safeCStr(classIdHex)) ? 1 : 0;
}

BSS_API int32_t bss_vst3_remove_from_channel(int32_t channelId, int32_t slotIndex) {
    auto eng = getEngine();
    return eng && eng->removeVst3FromChannel(channelId, slotIndex) ? 1 : 0;
}

BSS_API int32_t bss_vst3_set_bypass(int32_t channelId, int32_t slotIndex, int32_t bypassed) {
    auto eng = getEngine();
    return eng && eng->setVst3Bypass(channelId, slotIndex, bypassed != 0) ? 1 : 0;
}

BSS_API int32_t bss_vst3_open_editor(int32_t channelId, int32_t slotIndex, const wchar_t* windowTitle) {
    auto eng = getEngine();
    return eng && eng->openVst3Editor(channelId, slotIndex, safeWStr(windowTitle)) ? 1 : 0;
}

BSS_API int32_t bss_vst3_close_editor(int32_t channelId, int32_t slotIndex) {
    auto eng = getEngine();
    return eng && eng->closeVst3Editor(channelId, slotIndex) ? 1 : 0;
}

BSS_API int32_t bss_vst3_get_state(int32_t channelId, int32_t slotIndex, char* outBase64, int32_t maxLen) {
    auto eng = getEngine();
    if (!eng || !outBase64 || maxLen <= 0) return 0;
    std::string b64 = eng->getVst3StateBase64(channelId, slotIndex);
    if (b64.empty()) {
        outBase64[0] = '\0';
        return 0;
    }
    const size_t n = std::min(b64.size(), static_cast<size_t>(maxLen - 1));
    if (n > 0) std::memcpy(outBase64, b64.data(), n);
    outBase64[n] = '\0';
    return static_cast<int32_t>(n);
}

BSS_API int32_t bss_vst3_set_state(int32_t channelId, int32_t slotIndex, const char* stateBase64) {
    auto eng = getEngine();
    return eng && eng->setVst3StateBase64(channelId, slotIndex, safeCStr(stateBase64)) ? 1 : 0;
}

} // extern "C"
