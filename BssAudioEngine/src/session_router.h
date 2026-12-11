#pragma once

#include "bss_engine_api.h"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bss {

struct DiscoveredSession {
    uint32_t pid = 0;
    std::wstring processName;     // lowercase exe filename, e.g. "discord.exe"
    std::wstring processNameRaw;  // original case, e.g. "Discord.exe"
    std::wstring displayName;
    std::wstring exePath;
    std::wstring endpointId;
    float peakLevel = 0.0f;
    float volume = 1.0f;
    bool muted = false;
    bool active = false;
};

class SessionRouter {
public:
    SessionRouter();
    ~SessionRouter();

    // Event-driven device change watcher (zero polling!)
    void startDeviceWatcher();
    void stopDeviceWatcher();
    uint64_t deviceChangeSeq() const { return deviceChangeSeq_.load(std::memory_order_acquire); }

    // Enumerate all active Render and Capture audio devices
    std::vector<BssAudioDeviceInfo> enumerateDevices();

    // Enumerate all audio sessions across active Render endpoints (skipping virtual output sinks if requested)
    std::vector<DiscoveredSession> enumerateSessions(const std::wstring& silentSinkId = L"");

    // Set volume/mute for all sessions matching pid on a specific render endpoint (Direct Mode, cached to avoid redundant COM!)
    void applySessionVolume(uint32_t pid, const std::wstring& endpointId, float volume, bool muted);
    void clearVolumeCache();

    // Programmatically route a process's playback endpoint via Windows IAudioPolicyConfigFactory
    bool routeProcessToEndpoint(uint32_t pid, const std::wstring& endpointId);

    // Reset all apps routed by this session back to Windows Default playback device
    void restoreAllRoutedProcesses();

    // Read-only probe to verify IAudioPolicyConfigFactory works on this OS build
    bool testPolicyConfigAvailable();

    // Rename a Windows audio endpoint description and/or interface brand (e.g. "BSS Virtual Audio")
    bool renameAudioEndpoint(const std::wstring& deviceId, const std::wstring& newDesc, const std::wstring& newInterfaceName);

    // Query or restore the Windows default physical capture/render devices (prevents PnP USB virtual device hijacking!)
    std::wstring getDefaultCaptureEndpointId();
    bool setDefaultCaptureEndpoint(const std::wstring& deviceId);
    std::wstring getDefaultRenderEndpointId();
    bool setDefaultRenderEndpoint(const std::wstring& deviceId);

private:
    struct AppliedVol {
        float vol = -1.0f;
        bool muted = false;
    };

    bool setPersistedEndpointInternal(uint32_t pid, const std::wstring& endpointId);

    std::mutex routedMutex_;
    std::unordered_set<uint32_t> routedPids_;

    std::mutex volCacheMutex_;
    std::unordered_map<uint64_t, AppliedVol> volCache_;

    std::atomic<uint64_t> deviceChangeSeq_{1};
    void* watcherEnum_ = nullptr;   // IMMDeviceEnumerator*
    void* watcherClient_ = nullptr; // IMMNotificationClient*
    std::mutex watcherMutex_;
};

} // namespace bss
