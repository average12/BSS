#pragma once

#include "bss_engine_api.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bss {

class Vst3PluginInstance {
public:
    Vst3PluginInstance();
    ~Vst3PluginInstance();

    bool load(const std::wstring& path, const std::string& classIdHex, double sampleRate, int32_t maxBlockSize);
    void unload();

    void setBypass(bool b) { bypassed_.store(b, std::memory_order_release); }
    bool isBypassed() const { return bypassed_.load(std::memory_order_acquire); }
    bool isLoaded() const { return loaded_.load(std::memory_order_acquire); }
    bool isEditorOpen() const;

    // Real-time audio thread: stereo interleaved float32 in-place (SEH crash-guarded)
    void processInterleavedStereo(float* interleavedStereo, int32_t frames);

    // State persistence (Base64-encoded processor + controller IBStream chunk)
    std::string getStateBase64();
    bool setStateBase64(const std::string& b64);

    // Parameter automation / testing helper (forwards via IParameterChanges into process())
    int32_t getParameterCount() const;
    bool setParameterNormalized(uint32_t paramId, double valueNormalized);

    // Query negotiated bus configuration & latency/tail info
    int32_t inputChannelCount() const;
    int32_t outputChannelCount() const;
    uint32_t latencySamples() const;

    bool openEditor(const std::wstring& title);
    void closeEditor();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> loaded_{false};
    std::atomic<bool> bypassed_{false};
    mutable std::mutex audioMutex_;
};

// Scan standard Windows VST3 directories (+ %LOCALAPPDATA%\Programs\Common\VST3 + optional extra dirs)
std::vector<BssVstPluginInfo> scanVst3Plugins(const std::wstring& extraDirsSemicolonSep);

} // namespace bss
