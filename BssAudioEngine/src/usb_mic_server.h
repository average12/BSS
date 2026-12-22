#pragma once

#include "ring_buffer.h"
#include "session_router.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <thread>

namespace bss {

class UsbMicServer {
public:
    explicit UsbMicServer(SessionRouter& router);
    ~UsbMicServer();

    static bool isDriverInstalled();

    bool start();
    void stop();

    // Enable or update a Capture-Only 48kHz Stereo Virtual USB Microphone for a mix (appears under Input Devices).
    // Attachment & Windows branding happen asynchronously so UI/engine never block.
    bool enableForMix(int32_t mixId, const std::wstring& mixName);
    bool disableForMix(int32_t mixId);
    bool renameForMix(int32_t mixId, const std::wstring& newName);

    // Enable or update a Playback-Only 48kHz Stereo Virtual USB Output for an input channel
    // (appears under Output Devices in Windows/Discord/Games as "<Channel Name> (BSS Virtual Audio)"!).
    bool enableChannelSink(int32_t channelId, const std::wstring& channelName);
    bool disableChannelSink(int32_t channelId);
    bool renameChannelSink(int32_t channelId, const std::wstring& newName);

    // Real-time lock-free audio feed called directly from AudioEngine::processAudioBlock().
    void pushMixAudio(int32_t mixId, const float* interleavedStereo, size_t frames, int32_t engineSampleRate);
    // Real-time lock-free pull of audio played by Windows/Discord into a channel's Virtual USB Playback Sink.
    // Returns true if audio was active and written to dstInterleavedStereo.
    bool pullChannelSinkAudio(int32_t channelId, float* dstInterleavedStereo, size_t frames, int32_t engineSampleRate);
    // Returns true if Windows/Discord is actively streaming to this channel's Virtual USB Playback Sink
    // (or received ISO OUT audio within holdMs). Lock-free try-lock safe for the real-time audio thread.
    bool isChannelSinkStreaming(int32_t channelId, uint64_t holdMs = 3000, bool fallbackIfContended = false) const;
    // Optional callback invoked when a playback sink transitions to active streaming (wakes session discovery).
    void setOnSinkStateChanged(std::function<void()> cb);

    // Query resolved Windows WASAPI endpoint IDs (empty while still enumerating).
    std::wstring getEndpointId(int32_t mixId) const;
    std::wstring getChannelSinkEndpointId(int32_t channelId) const;
    void refreshUnresolvedEndpoints();
    bool hasSlotForMix(int32_t mixId) const;
    bool hasChannelSink(int32_t channelId) const;
    int32_t activeCount() const;
    int32_t activeChannelSinkCount() const;

private:
    struct MicSlot;
    struct PacerState;

    static std::wstring findUsbipExe();
    static std::string runHiddenProcess(const std::wstring& cmdLine, uint32_t timeoutMs = 4000, uint32_t* outExitCode = nullptr);
    static void detachStaleBssPorts(const std::wstring& usbipExe);
    static int findAttachedPortForBusId(const std::wstring& usbipExe, const std::string& busId);

    void acceptThreadMain();
    void sharedPacerThreadMain();
    void handleClientSocket(uintptr_t sockVal);
    void attachWorker(std::shared_ptr<MicSlot> slot);
    void resolveAndBrandEndpoint(std::shared_ptr<MicSlot> slot);
    void notifySinkStateChanged();
    void spawnTrackedWorker(std::function<void()> fn);
    void reapCompletedThreadsLocked(std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>>& list);

    SessionRouter& router_;
    std::wstring usbipExe_;
    uint16_t port_ = 32450;

    mutable std::mutex cbMutex_;
    std::function<void()> onSinkStateChanged_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<uintptr_t> listenSock_{~uintptr_t(0)};
    std::thread acceptThread_;
    std::unique_ptr<PacerState> pacer_;
    std::thread sharedPacerThread_;

    mutable std::mutex slotsMutex_;
    std::unordered_map<int32_t, std::shared_ptr<MicSlot>> slotsByMix_;
    std::unordered_map<int32_t, std::shared_ptr<MicSlot>> slotsByChannel_;
    std::unordered_map<std::string, std::shared_ptr<MicSlot>> slotsByBusId_;

    std::mutex attachMutex_;
    std::wstring savedPhysicalDefaultMic_;
    std::wstring savedPhysicalDefaultRender_;

    std::mutex activeSocketsMutex_;
    std::unordered_set<uintptr_t> activeClientSockets_;
    std::mutex clientThreadsMutex_;
    std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> clientThreads_;
    std::mutex workerThreadsMutex_;
    std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> workerThreads_;
};

} // namespace bss
