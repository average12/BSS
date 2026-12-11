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

    // Real-time audio thread: stereo interleaved float32 in-place (SEH crash-guarded)
    void processInterleavedStereo(float* interleavedStereo, int32_t frames);

    bool openEditor(const std::wstring& title);
    void closeEditor();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> loaded_{false};
    std::atomic<bool> bypassed_{false};
    std::mutex audioMutex_;
};

// Scan standard Windows VST3 directories (+ optional extra dirs)
std::vector<BssVstPluginInfo> scanVst3Plugins(const std::wstring& extraDirsSemicolonSep);

} // namespace bss
