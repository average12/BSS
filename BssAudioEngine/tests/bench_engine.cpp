#include "dsp_chain.h"
#include "resampler.h"
#include "ring_buffer.h"

#include <windows.h>
#include <psapi.h>
#include <xmmintrin.h>
#include <pmmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

namespace {

constexpr float kPi = 3.14159265358979323846f;

double qpcFreqHz() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return static_cast<double>(f.QuadPart);
}

inline int64_t qpcNow() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

struct BenchStats {
    double p50_us = 0.0;
    double p95_us = 0.0;
    double p99_us = 0.0;
    double min_us = 0.0;
    double mean_us = 0.0;
    double cv_pct = 0.0;
    double checksum = 0.0;
};

template <typename Fn>
BenchStats runBench(int warmupIters, int measureIters, Fn&& fn) {
    double sink = 0.0;
    for (int i = 0; i < warmupIters; ++i) {
        sink += fn();
    }

    const double invFreqUs = 1e6 / qpcFreqHz();
    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(measureIters));
    for (int i = 0; i < measureIters; ++i) {
        const int64_t t0 = qpcNow();
        sink += fn();
        const int64_t t1 = qpcNow();
        samples.push_back(static_cast<double>(t1 - t0) * invFreqUs);
    }

    std::sort(samples.begin(), samples.end());
    BenchStats st{};
    const size_t n = samples.size();
    st.min_us = samples.front();
    st.p50_us = samples[n / 2];
    st.p95_us = samples[std::min(n - 1, (n * 95) / 100)];
    st.p99_us = samples[std::min(n - 1, (n * 99) / 100)];
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    st.mean_us = sum / static_cast<double>(n);
    double var = 0.0;
    for (double v : samples) {
        const double d = v - st.mean_us;
        var += d * d;
    }
    const double sd = std::sqrt(var / static_cast<double>(n));
    st.cv_pct = st.mean_us > 1e-9 ? (sd / st.mean_us) * 100.0 : 0.0;
    st.checksum = sink;
    return st;
}

void printStats(const char* name, const BenchStats& st, double audioBudgetUs = 0.0) {
    if (audioBudgetUs > 0.0) {
        const double cpuPct = (st.p50_us / audioBudgetUs) * 100.0;
        std::printf("%-44s | p50=%8.2f us | p95=%8.2f us | p99=%8.2f us | min=%8.2f us | CV=%4.1f%% | RT=%.3f%% | chk=%.4f\n",
            name, st.p50_us, st.p95_us, st.p99_us, st.min_us, st.cv_pct, cpuPct, std::fmod(std::fabs(st.checksum), 1000.0));
    } else {
        std::printf("%-44s | p50=%8.2f us | p95=%8.2f us | p99=%8.2f us | min=%8.2f us | CV=%4.1f%% | chk=%.4f\n",
            name, st.p50_us, st.p95_us, st.p99_us, st.min_us, st.cv_pct, std::fmod(std::fabs(st.checksum), 1000.0));
    }
}

BssDspParams makeFullStudioParams() {
    auto p = bss::ChannelDspChain::makeDefaultParams();
    p.gainEnabled = 1;
    p.gainDb = 1.5f;
    p.gateEnabled = 1;
    p.gateThresholdDb = -46.0f;
    p.eqEnabled = 1;
    p.eqBands[0] = {1, 5, 80.0f, 0.0f, 0.71f};    // 24dB/oct HPF (2 stages)
    p.eqBands[1] = {1, 0, 110.0f, 2.5f, 0.71f};   // Low Shelf
    p.eqBands[2] = {1, 1, 280.0f, -2.0f, 1.4f};   // Mud cut
    p.eqBands[3] = {1, 1, 750.0f, 1.0f, 1.2f};    // Mid
    p.eqBands[4] = {1, 1, 1800.0f, 1.5f, 1.1f};   // Upper-mid
    p.eqBands[5] = {1, 1, 4000.0f, 2.5f, 1.2f};   // Presence
    p.eqBands[6] = {1, 2, 10000.0f, 2.0f, 0.71f}; // Air
    p.eqBands[7] = {1, 4, 18000.0f, 0.0f, 0.71f}; // LPF
    p.deEsserEnabled = 1;
    p.deEsserFreqHz = 6500.0f;
    p.deEsserThreshDb = -24.0f;
    p.deEsserRangeDb = 12.0f;
    p.deEsserSplitBand = 1;
    p.compEnabled = 1;
    p.compThresholdDb = -18.0f;
    p.compRatio = 4.0f;
    p.compMakeupDb = 3.0f;
    p.compLookaheadMs = 2.0f;
    p.compMix = 0.85f;
    p.limiterEnabled = 1;
    p.limiterCeilingDb = -1.0f;
    return p;
}

BssDspParams makeEqOnlyParams() {
    auto p = bss::ChannelDspChain::makeDefaultParams();
    p.eqEnabled = 1;
    p.eqBands[0] = {1, 5, 80.0f, 0.0f, 0.71f};
    p.eqBands[1] = {1, 0, 110.0f, 2.5f, 0.71f};
    p.eqBands[2] = {1, 1, 280.0f, -2.0f, 1.4f};
    p.eqBands[3] = {1, 1, 750.0f, 1.0f, 1.2f};
    p.eqBands[4] = {1, 1, 1800.0f, 1.5f, 1.1f};
    p.eqBands[5] = {1, 1, 4000.0f, 2.5f, 1.2f};
    p.eqBands[6] = {1, 2, 10000.0f, 2.0f, 0.71f};
    p.eqBands[7] = {1, 4, 18000.0f, 0.0f, 0.71f};
    return p;
}

double hashBuffer(const std::vector<float>& buf) {
    double acc = 0.0;
    for (size_t i = 0; i < buf.size(); i += 7) {
        acc += static_cast<double>(buf[i]) * static_cast<double>(buf[i]);
    }
    return std::sqrt(acc / std::max<size_t>(1, buf.size() / 7));
}

double processWorkingSetMb() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
}

} // namespace

int main() {
    // Match real-time audio thread FTZ/DAZ environment
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    std::printf("================ BSS GIGABOOST BENCHMARK SUITE ================\n");

    // Pre-generate deterministic speech-like test signal (fundamentals + sibilance + noise)
    auto makeSignal = [](size_t frames, bool stereoDiff) {
        std::vector<float> buf(frames * 2);
        uint32_t rng = 0x12345678u;
        for (size_t i = 0; i < frames; ++i) {
            rng = rng * 1664525u + 1013904223u;
            const float n = (static_cast<float>(rng >> 8) / 8388608.0f - 1.0f) * 0.02f;
            const float t = static_cast<float>(i) / 48000.0f;
            const float vL = 0.28f * std::sin(2.0f * kPi * 220.0f * t)
                           + 0.14f * std::sin(2.0f * kPi * 660.0f * t)
                           + 0.10f * std::sin(2.0f * kPi * 6500.0f * t) + n;
            const float vR = stereoDiff
                           ? (0.25f * std::sin(2.0f * kPi * 240.0f * t + 0.7f)
                              + 0.13f * std::sin(2.0f * kPi * 720.0f * t)
                              + 0.09f * std::sin(2.0f * kPi * 6800.0f * t) - n)
                           : vL;
            buf[i * 2] = vL;
            buf[i * 2 + 1] = vR;
        }
        return buf;
    };

    const auto sig1xMono = makeSignal(480, false);
    const auto sig10xMono = makeSignal(4800, false);
    const auto sig1xStereo = makeSignal(480, true);
    const auto sig10xStereo = makeSignal(4800, true);
    const auto sig100xStereo = makeSignal(48000, true);

    // 1. Pro 8-Band 64-bit EQ Only (Mono & Stereo)
    {
        bss::ChannelDspChain dspM, dspS;
        dspM.prepare(48000.0f); dspM.setPreferMonoVoice(true); dspM.setParams(makeEqOnlyParams());
        dspS.prepare(48000.0f); dspS.setPreferMonoVoice(false); dspS.setParams(makeEqOnlyParams());
        std::vector<float> work;

        auto st1m = runBench(50, 400, [&]() { work = sig1xMono; dspM.process(work.data(), 480); return hashBuffer(work); });
        auto st1s = runBench(50, 400, [&]() { work = sig1xStereo; dspS.process(work.data(), 480); return hashBuffer(work); });
        auto st10s = runBench(15, 100, [&]() { work = sig10xStereo; dspS.process(work.data(), 4800); return hashBuffer(work); });
        auto st100s = runBench(3, 25, [&]() { work = sig100xStereo; dspS.process(work.data(), 48000); return hashBuffer(work); });
        printStats("EQ-8Band Mono   [1x: 480f = 10ms]", st1m, 10000.0);
        printStats("EQ-8Band Stereo [1x: 480f = 10ms]", st1s, 10000.0);
        printStats("EQ-8Band Stereo [10x: 4800f = 100ms]", st10s, 100000.0);
        printStats("EQ-8Band Stereo [100x: 48000f = 1s]", st100s, 1000000.0);
    }

    // 2. Full Pro Studio DSP Chain (Gate + 8-Band EQ + De-Esser + Comp + Lookahead Limiter)
    {
        bss::ChannelDspChain dspM, dspS;
        dspM.prepare(48000.0f); dspM.setPreferMonoVoice(true); dspM.setParams(makeFullStudioParams());
        dspS.prepare(48000.0f); dspS.setPreferMonoVoice(false); dspS.setParams(makeFullStudioParams());
        std::vector<float> work;

        auto st1m = runBench(50, 400, [&]() { work = sig1xMono; dspM.process(work.data(), 480); return hashBuffer(work); });
        auto st10m = runBench(15, 100, [&]() { work = sig10xMono; dspM.process(work.data(), 4800); return hashBuffer(work); });
        auto st1s = runBench(50, 400, [&]() { work = sig1xStereo; dspS.process(work.data(), 480); return hashBuffer(work); });
        auto st10s = runBench(15, 100, [&]() { work = sig10xStereo; dspS.process(work.data(), 4800); return hashBuffer(work); });
        auto st100s = runBench(3, 25, [&]() { work = sig100xStereo; dspS.process(work.data(), 48000); return hashBuffer(work); });
        printStats("FullDSP Mono   [1x: 480f = 10ms]", st1m, 10000.0);
        printStats("FullDSP Mono   [10x: 4800f = 100ms]", st10m, 100000.0);
        printStats("FullDSP Stereo [1x: 480f = 10ms]", st1s, 10000.0);
        printStats("FullDSP Stereo [10x: 4800f = 100ms]", st10s, 100000.0);
        printStats("FullDSP Stereo [100x: 48000f = 1s]", st100s, 1000000.0);
    }

    // 3. 64-Band Live RTA 1024-pt FFT Spectrum (every 3 blocks while FX Rack open)
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        dsp.setParams(p);
        float bins[BSS_SPECTRUM_BINS]{};
        std::vector<float> work;
        auto stRta = runBench(30, 300, [&]() {
            dsp.copySpectrumDb(bins, BSS_SPECTRUM_BINS);
            work = sig1xStereo;
            dsp.process(work.data(), 480);
            dsp.process(work.data(), 480);
            dsp.process(work.data(), 480);
            dsp.copySpectrumDb(bins, BSS_SPECTRUM_BINS);
            double s = 0.0; for (float b : bins) s += b;
            return s;
        });
        printStats("RTA 1024-FFT (3x480f + 1 FFT update)", stRta, 30000.0);
    }

    // 4. StereoResampler (44.1k->48k & ASRC +0.2% drift)
    {
        bss::StereoResampler rs44, rsAsrc;
        rs44.reset(44100.0, 48000.0);
        rsAsrc.reset(48000.0, 48000.0);
        rsAsrc.setRatio(1.002);
        std::vector<float> out;
        auto st44 = runBench(50, 400, [&]() { rs44.process(sig1xStereo.data(), 480, out); return hashBuffer(out); });
        auto st44_100 = runBench(5, 30, [&]() { rs44.process(sig100xStereo.data(), 48000, out); return hashBuffer(out); });
        auto stAsrc = runBench(50, 400, [&]() { rsAsrc.process(sig1xStereo.data(), 480, out); return hashBuffer(out); });
        printStats("Resampler 44.1k->48k [1x: 480f]", st44, 10000.0);
        printStats("Resampler 44.1k->48k [100x: 48000f]", st44_100, 1000000.0);
        printStats("Resampler ASRC +0.2% [1x: 480f]", stAsrc, 10000.0);
    }

    // 5. DeepFilterNet 3 (bss_deepfilter.dll): Cold Init + Speech Frame + Quiet Room Hiss Frame
    {
        const double wsBefore = processWorkingSetMb();
        HMODULE mod = LoadLibraryW(L"bss_deepfilter.dll");
        if (!mod) mod = LoadLibraryW(L"..\\..\\..\\BssRust\\target\\release\\bss_deepfilter.dll");
        if (mod) {
            using FnCreate = void* (*)(float, float);
            using FnProc = float (*)(void*, const float*, float*);
            using FnFree = void (*)(void*);
            auto fnCreate = reinterpret_cast<FnCreate>(GetProcAddress(mod, "bss_df_create"));
            auto fnProc = reinterpret_cast<FnProc>(GetProcAddress(mod, "bss_df_process_frame"));
            auto fnFree = reinterpret_cast<FnFree>(GetProcAddress(mod, "bss_df_free"));
            if (fnCreate && fnProc && fnFree) {
                const int64_t t0 = qpcNow();
                void* st = fnCreate(68.0f, 0.02f);
                const int64_t t1 = qpcNow();
                const double initMs = static_cast<double>(t1 - t0) * 1e3 / qpcFreqHz();
                const double wsAfter = processWorkingSetMb();
                std::printf("DeepFilterNet3 Cold Init                     | time=%8.2f ms | WS delta=%+.2f MB (now %.2f MB)\n",
                    initMs, wsAfter - wsBefore, wsAfter);

                std::vector<float> speechFrame(480), hissFrame(480), outFrame(480);
                uint32_t rng = 0xCAFEBABEu;
                for (size_t i = 0; i < 480; ++i) {
                    rng = rng * 1664525u + 1013904223u;
                    const float hiss = (static_cast<float>(rng >> 8) / 8388608.0f - 1.0f) * 0.004f; // -52 dBFS room hiss
                    const float t = static_cast<float>(i) / 48000.0f;
                    speechFrame[i] = 0.25f * std::sin(2.0f * kPi * 300.0f * t) + 0.12f * std::sin(2.0f * kPi * 1200.0f * t) + hiss;
                    hissFrame[i] = hiss;
                }

                auto stDfSpeech1 = runBench(20, 200, [&]() {
                    fnProc(st, speechFrame.data(), outFrame.data());
                    return hashBuffer(outFrame);
                });
                auto stDfHiss1 = runBench(20, 200, [&]() {
                    fnProc(st, hissFrame.data(), outFrame.data());
                    return hashBuffer(outFrame);
                });
                auto stDfSpeech100 = runBench(2, 10, [&]() {
                    double acc = 0.0;
                    for (int k = 0; k < 100; ++k) {
                        fnProc(st, speechFrame.data(), outFrame.data());
                        acc += outFrame[k % 480];
                    }
                    return acc;
                });
                printStats("DF3 Speech+Noise [1x: 480f = 10ms]", stDfSpeech1, 10000.0);
                printStats("DF3 Quiet Room Hiss [1x: 480f = 10ms]", stDfHiss1, 10000.0);
                printStats("DF3 Speech+Noise [100x: 1s audio]", stDfSpeech100, 1000000.0);
                fnFree(st);
            }
            FreeLibrary(mod);
        } else {
            std::printf("INFO: bss_deepfilter.dll not found next to benchmark executable.\n");
        }
    }

    std::printf("===============================================================\n");
    return 0;
}
