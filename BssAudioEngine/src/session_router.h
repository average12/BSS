#pragma once

#include "bss_engine_api.h"
#include <atomic>
#include <cstdint>
#include <functional>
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

    // Event-driven device & audio session change watcher (zero polling!)
    void setWakeCallback(std::function<void()> cb);
    void startDeviceWatcher();
    void stopDeviceWatcher();
    uint64_t deviceChangeSeq() const { return deviceChangeSeq_.load(std::memory_order_acquire); }

    // Enumerate all active Render and Capture audio devices
    std::vector<BssAudioDeviceInfo> enumerateDevices();

    // Enumerate all audio sessions across active Render endpoints using cached IAudioSessionManager2
    // (rebuilt only on device hot-plug + instant IAudioSessionNotification push wakeup!).
    std::vector<DiscoveredSession> enumerateSessions(const std::wstring& silentSinkId = L"", bool needUiMetadata = false);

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

    // Ensure a BSS Virtual Playback Sink endpoint is at 100% unmuted in Windows Sound Settings
    bool ensureEndpointUnmutedFullVolume(const std::wstring& deviceId);

    // Hardware USB microphone sidetone (monitoring) inspection & mute via IDeviceTopology
    // Returns: -1 = no hardware sidetone on endpoint, 0 = sidetone live/unmuted, 1 = sidetone muted
    int32_t getHardwareSidetoneState(const std::wstring& deviceId);
    bool setHardwareSidetoneMuted(const std::wstring& deviceId, bool muted);

    // Query or restore the Windows default physical capture/render devices (prevents PnP USB virtual device hijacking!)
    std::wstring getDefaultCaptureEndpointId();
    bool setDefaultCaptureEndpoint(const std::wstring& deviceId);
    std::wstring getDefaultRenderEndpointId();
    bool setDefaultRenderEndpoint(const std::wstring& deviceId);

private:
    struct VolCacheKey {
        uint32_t pid = 0;
        std::wstring endpointIdLower;
        bool operator==(const VolCacheKey& other) const {
            return pid == other.pid && endpointIdLower == other.endpointIdLower;
        }
    };

    struct VolCacheKeyHash {
        size_t operator()(const VolCacheKey& k) const noexcept {
            const size_t h1 = std::hash<uint32_t>{}(k.pid);
            const size_t h2 = std::hash<std::wstring>{}(k.endpointIdLower);
            return h1 ^ (h2 + static_cast<size_t>(0x9e3779b97f4a7c15ULL) + (h1 << 6) + (h1 >> 2));
        }
    };

    struct AppliedVol {
        float vol = -1.0f;
        bool muted = false;
    };

    struct CachedPidInfo {
        std::wstring rawName;
        std::wstring lowerName;
        std::wstring displayName;
        std::wstring exePath;
    };

    struct CachedSessionMgr {
        std::wstring endpointId;
        void* mgr = nullptr;      // IAudioSessionManager2*
        void* notifier = nullptr; // IAudioSessionNotification*
    };

    bool setPersistedEndpointInternal(uint32_t pid, const std::wstring& endpointId);
    void clearSessionManagerCacheLocked();
    void notifyWake();

    std::mutex routedMutex_;
    std::unordered_set<uint32_t> routedPids_;

    std::mutex volCacheMutex_;
    std::unordered_map<VolCacheKey, AppliedVol, VolCacheKeyHash> volCache_;
    uint64_t volCacheSeq_ = 0;

    std::mutex wakeCbMutex_;
    std::function<void()> wakeCallback_;

    std::mutex sessionCacheMutex_;
    uint64_t sessionCacheSeq_ = 0;
    std::wstring sessionCacheSilentSink_;
    std::vector<CachedSessionMgr> cachedSessionMgrs_;
    std::unordered_map<uint32_t, CachedPidInfo> pidInfoCache_;

    std::atomic<uint64_t> deviceChangeSeq_{1};
    void* watcherEnum_ = nullptr;   // IMMDeviceEnumerator*
    void* watcherClient_ = nullptr; // IMMNotificationClient*
    std::mutex watcherMutex_;
};

} // namespace bss
