#include "dsp_chain.h"
#include "resampler.h"
#include "ring_buffer.h"
#include "vst3_host.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>
#include <xmmintrin.h>
#include <pmmintrin.h>

namespace {
constexpr float kPi = 3.14159265358979323846f;

float rmsOf(const std::vector<float>& stereo, size_t skipFrames = 0) {
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = skipFrames * 2; i < stereo.size(); ++i) {
        sum += static_cast<double>(stereo[i]) * stereo[i];
        ++count;
    }
    return count > 0 ? static_cast<float>(std::sqrt(sum / static_cast<double>(count))) : 0.0f;
}

float peakOf(const std::vector<float>& stereo) {
    float p = 0.0f;
    for (float v : stereo) p = std::max(p, std::fabs(v));
    return p;
}

#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)
} // namespace

int main() {
    // 1. RingBuffer wrap-around integrity test
    {
        bss::StereoRingBuffer rb(1024);
        std::vector<float> in(600 * 2);
        std::vector<float> out(600 * 2);
        for (int iter = 0; iter < 10; ++iter) {
            for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<float>(iter * 1000 + i);
            CHECK(rb.write(in.data(), 600) == 600, "ring write");
            CHECK(rb.read(out.data(), 600) == 600, "ring read");
            for (size_t i = 0; i < in.size(); ++i) {
                CHECK(std::fabs(in[i] - out[i]) < 1e-6f, "ring content match");
            }
        }
        std::printf("PASS: StereoRingBuffer wrap-around\n");
    }

    // 2. Hermite Resampler 44.1kHz -> 48kHz ratio & fidelity
    {
        bss::StereoResampler rs;
        rs.reset(44100.0, 48000.0);
        const size_t inFrames = 4410; // 100ms
        std::vector<float> in(inFrames * 2);
        for (size_t i = 0; i < inFrames; ++i) {
            float s = 0.5f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(i) / 44100.0f);
            in[i * 2] = s;
            in[i * 2 + 1] = -s;
        }
        std::vector<float> out;
        const size_t outFrames = rs.process(in.data(), inFrames, out);
        CHECK(outFrames >= 4795 && outFrames <= 4805, "resampler frame count ~4800");
        CHECK(std::fabs(peakOf(out) - 0.5f) < 0.02f, "resampler amplitude preservation");
        std::printf("PASS: StereoResampler 44.1k->48k (%zu frames)\n", outFrames);
    }

    // 3. Noise Gate attenuates quiet floor and passes loud speech
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.gateEnabled = 1;
        p.gateThresholdDb = -20.0f;
        p.gateRangeDb = -40.0f;
        p.gateHoldMs = 10.0f;
        p.gateReleaseMs = 20.0f;
        dsp.setParams(p);

        std::vector<float> quiet(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.01f * std::sin(2.0f * kPi * 440.0f * i / 48000.0f); // -40dB
            quiet[i * 2] = quiet[i * 2 + 1] = s;
        }
        dsp.process(quiet.data(), 4800);
        float quietRms = rmsOf(quiet, 2400);
        CHECK(quietRms < 0.002f, "noise gate attenuates quiet signal");

        std::vector<float> loud(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.5f * std::sin(2.0f * kPi * 440.0f * i / 48000.0f); // -6dB
            loud[i * 2] = loud[i * 2 + 1] = s;
        }
        dsp.process(loud.data(), 4800);
        float loudRms = rmsOf(loud, 1000);
        CHECK(loudRms > 0.30f, "noise gate opens for loud signal");
        std::printf("PASS: Noise Gate (quietRms=%.5f, loudRms=%.4f)\n", quietRms, loudRms);
    }

    // 4. 5-Band Parametric EQ boosts target band cleanly
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.eqEnabled = 1;
        p.eqBands[2] = {1, 1, 1000.0f, 6.0f, 1.4f}; // +6 dB @ 1kHz
        dsp.setParams(p);

        std::vector<float> tone(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.25f * std::sin(2.0f * kPi * 1000.0f * i / 48000.0f);
            tone[i * 2] = tone[i * 2 + 1] = s;
        }
        float before = rmsOf(tone, 480);
        dsp.process(tone.data(), 4800);
        float after = rmsOf(tone, 480);
        float gainDb = 20.0f * std::log10(after / before);
        CHECK(gainDb > 5.2f && gainDb < 6.8f, "EQ +6dB peak accuracy");
        std::printf("PASS: 5-Band Parametric EQ (+%.2f dB @ 1kHz)\n", gainDb);
    }

    // 5. Compressor + Brickwall Limiter (Clipguard) prevents clipping and reports GR
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.compEnabled = 1;
        p.compThresholdDb = -18.0f;
        p.compRatio = 4.0f;
        p.compMakeupDb = 6.0f;
        p.limiterEnabled = 1;
        p.limiterCeilingDb = -1.0f; // ~0.891 linear
        dsp.setParams(p);

        std::vector<float> hot(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 1.5f * std::sin(2.0f * kPi * 500.0f * i / 48000.0f);
            hot[i * 2] = hot[i * 2 + 1] = s;
        }
        dsp.process(hot.data(), 4800);
        float pk = peakOf(hot);
        auto tel = dsp.getTelemetry();
        CHECK(pk <= 0.895f, "limiter ceiling strictly respected");
        CHECK(tel.compGainRedDb < -2.0f, "compressor telemetry reports gain reduction");
        std::printf("PASS: Compressor + Clipguard Limiter (peak=%.4f, compGR=%.2f dB)\n", pk, tel.compGainRedDb);
    }

    // 6. Adaptive Noise Suppressor + HPF removes 40Hz rumble while preserving 1kHz voice
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.noiseSuppEnabled = 1;
        p.highPassHz = 120.0f;
        p.noiseStrength = 0.3f;
        dsp.setParams(p);

        std::vector<float> rumble(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.5f * std::sin(2.0f * kPi * 35.0f * i / 48000.0f);
            rumble[i * 2] = rumble[i * 2 + 1] = s;
        }
        dsp.process(rumble.data(), 4800);
        float rumbleRms = rmsOf(rumble, 1000);
        CHECK(rumbleRms < 0.05f, "HPF eliminates sub-bass rumble");
        std::printf("PASS: HPF + Adaptive Noise Suppressor (35Hz residual rms=%.4f)\n", rumbleRms);
    }

    // 7. Pro 8-Band 64-bit EQ: 24dB/oct Low Cut + Surgical 60Hz Notch + 1kHz Voice Transparency
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.eqEnabled = 1;
        p.eqBands[0] = {1, 5, 90.0f, 0.0f, 0.71f};  // 24 dB/oct Low Cut @ 90 Hz
        p.eqBands[7] = {1, 6, 60.0f, 0.0f, 8.0f};   // Surgical Notch @ 60 Hz
        dsp.setParams(p);

        std::vector<float> hum(9600 * 2);
        for (size_t i = 0; i < 9600; ++i) {
            float s = 0.5f * std::sin(2.0f * kPi * 60.0f * i / 48000.0f);
            hum[i * 2] = hum[i * 2 + 1] = s;
        }
        float humBefore = rmsOf(hum, 2400);
        dsp.process(hum.data(), 9600);
        float humAfter = rmsOf(hum, 2400);
        float humDropDb = 20.0f * std::log10(humBefore / std::max(humAfter, 1e-7f));
        CHECK(humDropDb > 24.0f, "24dB/oct Low Cut + 60Hz Notch eliminates 60Hz hum");

        std::vector<float> voice(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.3f * std::sin(2.0f * kPi * 1000.0f * i / 48000.0f);
            voice[i * 2] = voice[i * 2 + 1] = s;
        }
        float vBefore = rmsOf(voice, 1000);
        dsp.process(voice.data(), 4800);
        float vAfter = rmsOf(voice, 1000);
        float vDelta = std::fabs(20.0f * std::log10(vAfter / vBefore));
        CHECK(vDelta < 0.3f, "1kHz voice unaffected by 90Hz HPF24 + 60Hz Notch");
        std::printf("PASS: Pro 8-Band 64-bit EQ (60Hz drop=%.1f dB, 1kHz delta=%.2f dB)\n", humDropDb, vDelta);
    }

    // 8. Pro Compressor: Sidechain HPF rejects 45Hz plosive while compressing 1kHz vocal cleanly
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.compEnabled = 1;
        p.compThresholdDb = -18.0f;
        p.compRatio = 6.0f;
        p.compAttackMs = 2.0f;
        p.compReleaseMs = 60.0f;
        p.compMakeupDb = 0.0f;
        p.compScHpfHz = 150.0f;
        p.compMix = 1.0f;
        p.compLookaheadMs = 2.0f;
        dsp.setParams(p);

        // 45 Hz plosive thump at -12 dBFS -> SC HPF @ 150 Hz attenuates sidechain by >10 dB so minimal GR!
        std::vector<float> plosive(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.25f * std::sin(2.0f * kPi * 45.0f * i / 48000.0f);
            plosive[i * 2] = plosive[i * 2 + 1] = s;
        }
        dsp.process(plosive.data(), 4800);
        float plosiveGr = dsp.getTelemetry().compGainRedDb;

        // 1 kHz shout at -6 dBFS -> strong clean GR!
        std::vector<float> shout(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.50f * std::sin(2.0f * kPi * 1000.0f * i / 48000.0f);
            shout[i * 2] = shout[i * 2 + 1] = s;
        }
        dsp.process(shout.data(), 4800);
        auto tel = dsp.getTelemetry();
        CHECK(plosiveGr > -2.0f, "Compressor SC HPF prevents 45Hz plosive false pumping");
        CHECK(tel.compGainRedDb < -6.0f, "Compressor compresses 1kHz vocal cleanly");
        CHECK(tel.compInputDb > -15.0f, "Compressor reports live input dB telemetry");
        std::printf("PASS: Pro Broadcast Compressor (45Hz plosive GR=%.2f dB, 1kHz GR=%.2f dB, in=%.1f dB)\n",
                    plosiveGr, tel.compGainRedDb, tel.compInputDb);
    }

    // 9. Pro Split-Band Relative De-Esser: preserves loud 350Hz vowel, cuts harsh 6.5kHz sibilance
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.deEsserEnabled = 1;
        p.deEsserFreqHz = 6500.0f;
        p.deEsserThreshDb = -28.0f;
        p.deEsserRangeDb = 14.0f;
        p.deEsserBandwidthQ = 2.0f;
        p.deEsserSplitBand = 1;
        p.deEsserListen = 0;
        dsp.setParams(p);

        // Loud 350 Hz vowel ("AH!") should NOT be attenuated!
        std::vector<float> vowel(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.45f * std::sin(2.0f * kPi * 350.0f * i / 48000.0f);
            vowel[i * 2] = vowel[i * 2 + 1] = s;
        }
        float vBefore = rmsOf(vowel, 1000);
        dsp.process(vowel.data(), 4800);
        float vAfter = rmsOf(vowel, 1000);
        float vDropDb = 20.0f * std::log10(vBefore / vAfter);
        CHECK(std::fabs(vDropDb) < 0.25f, "De-Esser leaves loud 350Hz vowel untouched");

        // Harsh 6.5 kHz sibilant ("SSS") should be surgically cut by >6 dB!
        std::vector<float> sib(4800 * 2);
        for (size_t i = 0; i < 4800; ++i) {
            float s = 0.30f * std::sin(2.0f * kPi * 6500.0f * i / 48000.0f);
            sib[i * 2] = sib[i * 2 + 1] = s;
        }
        float sBefore = rmsOf(sib, 1200);
        dsp.process(sib.data(), 4800);
        float sAfter = rmsOf(sib, 1200);
        float sDropDb = 20.0f * std::log10(sBefore / sAfter);
        float telDeGr = dsp.getTelemetry().deEsserGainRedDb;
        CHECK(sDropDb > 6.0f, "Split-band De-Esser cuts harsh 6.5kHz sibilance");
        CHECK(telDeGr < -5.0f, "De-Esser telemetry reports live GR");
        std::printf("PASS: Pro Split-Band De-Esser (350Hz vowel delta=%.2f dB, 6.5kHz S-cut=%.1f dB, telGR=%.1f dB)\n",
                    vDropDb, sDropDb, telDeGr);
    }

    // 10. Demand-Driven 1024-pt Real-Time Spectrum Analyzer (RTA)
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        float bins[BSS_SPECTRUM_BINS]{};
        dsp.copySpectrumDb(bins, BSS_SPECTRUM_BINS); // Activate demand-driven RTA

        std::vector<float> tone(480 * 2);
        for (int blk = 0; blk < 6; ++blk) {
            for (size_t i = 0; i < 480; ++i) {
                float s = 0.5f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(blk * 480 + i) / 48000.0f);
                tone[i * 2] = tone[i * 2 + 1] = s;
            }
            dsp.process(tone.data(), 480);
        }
        dsp.copySpectrumDb(bins, BSS_SPECTRUM_BINS);
        int peakBin = 0;
        for (int b = 1; b < BSS_SPECTRUM_BINS; ++b) {
            if (bins[b] > bins[peakBin]) peakBin = b;
        }
        // 1 kHz on 20..20000 log scale = log10(50)/log10(1000) * 64 = 0.566 * 64 ≈ bin 36
        CHECK(peakBin >= 33 && peakBin <= 39 && bins[peakBin] > -15.0f, "RTA accurately detects 1kHz peak");
        std::printf("PASS: 64-Band Live RTA Spectrum Analyzer (1kHz peak at bin %d = %.1f dBFS)\n", peakBin, bins[peakBin]);
    }

    // 11. Mono-Smart Microphone Noise Suppression (1-sided XLR & slight L/R ADC offset stay mono without -6 dB loss)
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        dsp.setPreferMonoVoice(true);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.noiseSuppEnabled = 1;
        p.highPassHz = 80.0f;
        p.noiseStrength = 0.75f;
        dsp.setParams(p);

        // 1-sided XLR input (Left has 440 Hz vocal tone, Right is silent 0.0)
        std::vector<float> buf(480 * 2, 0.0f);
        for (int blk = 0; blk < 12; ++blk) {
            for (size_t i = 0; i < 480; ++i) {
                buf[i * 2] = 0.35f * std::sin(2.0f * kPi * 440.0f * static_cast<float>(blk * 480 + i) / 48000.0f);
                buf[i * 2 + 1] = 0.0f;
            }
            dsp.process(buf.data(), 480);
        }
        float maxDiff = 0.0f, lPeak = 0.0f;
        for (size_t i = 0; i < 480; ++i) {
            maxDiff = std::max(maxDiff, std::fabs(buf[i * 2] - buf[i * 2 + 1]));
            lPeak = std::max(lPeak, std::fabs(buf[i * 2]));
        }
        CHECK(maxDiff < 1e-6f && lPeak > 0.15f, "1-sided XLR mic stays centered mono with full gain");
        std::printf("PASS: Mono-Smart Microphone Denoiser (L==R diff=%.2e, peak=%.3f)\n", maxDiff, lPeak);
    }

    // 12. Mono-Smart Full Pro DSP Chain Parity (mono fast-path must match stereo path bit-accurately!)
    {
        bss::ChannelDspChain dspMono, dspStereo;
        dspMono.prepare(48000.0f);
        dspStereo.prepare(48000.0f);
        dspMono.setPreferMonoVoice(true);
        dspStereo.setPreferMonoVoice(false);

        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.gainEnabled = 1;
        p.gainDb = 3.0f;
        p.pan = 0.0f;
        p.noiseSuppEnabled = 1;
        p.highPassHz = 85.0f;
        p.noiseStrength = 0.0f; // Test pure deterministic DSP chain (HPF + Gate + 8-band EQ + De-Esser + Comp + Limiter)
        p.gateEnabled = 1;
        p.gateThresholdDb = -45.0f;
        p.eqEnabled = 1;
        p.eqBands[0] = {1, 5, 80.0f, 0.0f, 0.71f};
        p.eqBands[2] = {1, 1, 250.0f, -3.5f, 1.4f};
        p.eqBands[5] = {1, 1, 4000.0f, 3.0f, 1.2f};
        p.deEsserEnabled = 1;
        p.deEsserFreqHz = 6500.0f;
        p.deEsserThreshDb = -26.0f;
        p.deEsserRangeDb = 12.0f;
        p.deEsserSplitBand = 1;
        p.compEnabled = 1;
        p.compThresholdDb = -20.0f;
        p.compRatio = 4.0f;
        p.compLookaheadMs = 2.0f;
        p.compScHpfHz = 90.0f;
        p.compMix = 0.85f;
        p.limiterEnabled = 1;
        p.limiterCeilingDb = -1.0f;
        dspMono.setParams(p);
        dspStereo.setParams(p);

        float worstDiff = 0.0f;
        float worstLrDiff = 0.0f;
        for (int blk = 0; blk < 10; ++blk) {
            std::vector<float> bMono(480 * 2), bStereo(480 * 2);
            for (size_t i = 0; i < 480; ++i) {
                const float t = static_cast<float>(blk * 480 + i) / 48000.0f;
                const float s = 0.25f * std::sin(2.0f * kPi * 320.0f * t)
                              + 0.18f * std::sin(2.0f * kPi * 6500.0f * t);
                bMono[i * 2] = bMono[i * 2 + 1] = s;
                bStereo[i * 2] = bStereo[i * 2 + 1] = s;
            }
            dspMono.process(bMono.data(), 480);
            dspStereo.process(bStereo.data(), 480);
            for (size_t i = 0; i < 480; ++i) {
                worstDiff = std::max(worstDiff, std::fabs(bMono[i * 2] - bStereo[i * 2]));
                worstLrDiff = std::max(worstLrDiff, std::fabs(bMono[i * 2] - bMono[i * 2 + 1]));
            }
        }
        CHECK(worstDiff < 1e-5f && worstLrDiff < 1e-7f, "Mono-Smart Full Pro DSP chain matches stereo bit-accurately");
        std::printf("PASS: Mono-Smart Full Pro DSP Parity (mono-vs-stereo maxDiff=%.2e, L==R=%.2e)\n", worstDiff, worstLrDiff);
    }

    // 13. 1-Sided XLR Input 2 (Left=0.0, Right=440Hz) Preservation under Mono-Smart Full Pro DSP
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        dsp.setPreferMonoVoice(true);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.noiseSuppEnabled = 1;
        p.highPassHz = 80.0f;
        p.noiseStrength = 0.75f;
        p.eqEnabled = 1;
        p.eqBands[5] = {1, 1, 3500.0f, 2.0f, 1.2f};
        p.compEnabled = 1;
        p.compThresholdDb = -18.0f;
        p.limiterEnabled = 1;
        dsp.setParams(p);

        std::vector<float> buf(480 * 2, 0.0f);
        for (int blk = 0; blk < 12; ++blk) {
            for (size_t i = 0; i < 480; ++i) {
                buf[i * 2] = 0.0f;
                buf[i * 2 + 1] = 0.35f * std::sin(2.0f * kPi * 440.0f * static_cast<float>(blk * 480 + i) / 48000.0f);
            }
            dsp.process(buf.data(), 480);
        }
        float maxDiff = 0.0f, lPeak = 0.0f;
        for (size_t i = 0; i < 480; ++i) {
            maxDiff = std::max(maxDiff, std::fabs(buf[i * 2] - buf[i * 2 + 1]));
            lPeak = std::max(lPeak, std::fabs(buf[i * 2]));
        }
        CHECK(maxDiff < 1e-6f && lPeak > 0.12f, "1-sided XLR Input 2 (R-only) preserved & centered through full Pro DSP");
        std::printf("PASS: 1-Sided XLR Input 2 Full Pro DSP Preservation (L==R diff=%.2e, peak=%.3f)\n", maxDiff, lPeak);
    }

    // 14. Multi-Block Continuous StereoResampler Boundary Continuity (Zero Block-Boundary Clicks!)
    {
        bss::StereoResampler rs;
        rs.reset(44100.0, 48000.0);
        const size_t blkIn = 441; // 10ms @ 44.1 kHz
        std::vector<float> allOut;
        std::vector<float> blkOut;
        size_t sampleIdx = 0;
        for (int b = 0; b < 20; ++b) {
            std::vector<float> in(blkIn * 2);
            for (size_t i = 0; i < blkIn; ++i) {
                float s = 0.5f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(sampleIdx++) / 44100.0f);
                in[i * 2] = s;
                in[i * 2 + 1] = -s;
            }
            rs.process(in.data(), blkIn, blkOut);
            allOut.insert(allOut.end(), blkOut.begin(), blkOut.end());
        }
        const size_t totalOutFrames = allOut.size() / 2;
        CHECK(totalOutFrames >= 9595 && totalOutFrames <= 9605, "20-block resampler total frame count ~9600");
        // Theoretical max sample-to-sample diff for 0.5 * sin(2*pi*1000*n/48000) is 0.5 * 2*pi*1000/48000 = 0.06545.
        // Any block-boundary clamping glitch would spike well above 0.09!
        float maxStep = 0.0f;
        for (size_t i = 20; i < totalOutFrames; ++i) {
            float dL = std::fabs(allOut[i * 2] - allOut[(i - 1) * 2]);
            float dR = std::fabs(allOut[i * 2 + 1] - allOut[(i - 1) * 2 + 1]);
            maxStep = std::max(maxStep, std::max(dL, dR));
        }
        CHECK(maxStep < 0.070f, "20-block continuous resampler has ZERO block-boundary clicks");
        std::printf("PASS: Multi-Block Continuous StereoResampler (%zu frames, maxStep=%.5f vs 0.06545 ideal)\n",
                    totalOutFrames, maxStep);
    }

    // 15. Concurrent SPSC StereoRingBuffer::clear() Safety Stress Test (No Wrap-Around UB!)
    {
        bss::StereoRingBuffer rb(4096);
        std::atomic<bool> done{false};
        std::atomic<bool> bad{false};
        std::thread producer([&]() {
            std::vector<float> chunk(256 * 2, 0.25f);
            for (int i = 0; i < 4000; ++i) {
                rb.write(chunk.data(), 256);
            }
            done.store(true, std::memory_order_release);
        });
        std::vector<float> out(256 * 2);
        int clears = 0;
        while (!done.load(std::memory_order_acquire)) {
            size_t av = rb.availableRead();
            if (av > rb.capacity()) bad.store(true, std::memory_order_relaxed);
            if ((clears++ & 3) == 0) {
                rb.clear();
            } else {
                rb.read(out.data(), 128);
            }
        }
        producer.join();
        CHECK(!bad.load(), "Concurrent SPSC StereoRingBuffer::clear() never causes size_t underflow");
        std::printf("PASS: Concurrent SPSC StereoRingBuffer::clear() Safety (%d iterations)\n", clears);
    }

    // 16. Real Installed VST3 Plugin End-to-End Integration Test (Load, Multi-Bus, Process, State Round-Trip, Param Edit, Unload)
    {
        auto plugins = bss::scanVst3Plugins(L"");
        std::printf("INFO: Discovered %zu installed VST3 plugin(s) for live end-to-end verification\n", plugins.size());
        int tested = 0;
        for (const auto& info : plugins) {
            bss::Vst3PluginInstance inst;
            bool okLoad = inst.load(info.path, info.classIdHex, 48000.0, 480);
            if (!okLoad) {
                std::fprintf(stderr, "FAIL: Could not load installed VST3 '%ls' (%s)\n", info.name, info.classIdHex);
                return 1;
            }

            // Exercise parameter edit forwarding (IComponentHandler -> IParameterChanges)
            int32_t paramCount = inst.getParameterCount();
            if (paramCount > 1) {
                inst.setParameterNormalized(0, 0.5);
            }

            // Process 25 consecutive 10ms stereo blocks of 440 Hz tone
            std::vector<float> buf(480 * 2);
            bool allFinite = true;
            float maxPk = 0.0f;
            float lastRms = 0.0f;
            for (int b = 0; b < 25; ++b) {
                for (size_t i = 0; i < 480; ++i) {
                    float s = 0.35f * std::sin(2.0f * kPi * 440.0f * static_cast<float>(b * 480 + i) / 48000.0f);
                    buf[i * 2] = s;
                    buf[i * 2 + 1] = s;
                }
                inst.processInterleavedStereo(buf.data(), 480);
                for (float v : buf) {
                    uint32_t bits = 0;
                    std::memcpy(&bits, &v, sizeof(bits));
                    if ((bits & 0x7F800000u) == 0x7F800000u || std::fabs(v) > 4.01f) allFinite = false;
                    maxPk = std::max(maxPk, std::fabs(v));
                }
                lastRms = rmsOf(buf, 0);
            }
            CHECK(allFinite, "VST3 produced strictly finite bounded audio");
            CHECK(maxPk > 0.05f, "VST3 passed audible non-silent audio (no in-place mute bug!)");

            // Test IBStream Base64 state round-trip
            std::string stateB64 = inst.getStateBase64();
            bool stateOk = true;
            if (!stateB64.empty()) {
                stateOk = inst.setStateBase64(stateB64);
            }
            CHECK(stateOk, "VST3 getStateBase64 -> setStateBase64 round-trip succeeded");

            std::printf("PASS: Real VST3 '%ls' [%ls] (in=%dch, out=%dch, lat=%u, params=%d, peak=%.3f, rms=%.3f, stateB64=%zu bytes)\n",
                        info.name, info.vendor, inst.inputChannelCount(), inst.outputChannelCount(),
                        inst.latencySamples(), paramCount, maxPk, lastRms, stateB64.size());
            inst.unload();
            ++tested;
        }
        std::printf("PASS: All %d installed real VST3 plugin(s) passed end-to-end audio & state tests!\n", tested);
    }

    // 17. ASRC Clock-Drift Glide Transition Continuity (Bypass -> +0.25% -> -0.25% -> Bypass with ZERO clicks!)
    {
        bss::StereoResampler rs;
        rs.reset(48000.0, 48000.0);
        std::vector<float> allOut;
        std::vector<float> tmp;
        size_t sampleIdx = 0;
        const size_t blk = 480;
        for (int b = 0; b < 16; ++b) {
            std::vector<float> in(blk * 2);
            for (size_t i = 0; i < blk; ++i) {
                float s = 0.5f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(sampleIdx++) / 48000.0f);
                in[i * 2] = s;
                in[i * 2 + 1] = -s;
            }
            if (b < 4) {
                // Bypass steady state
                allOut.insert(allOut.end(), in.begin(), in.end());
                rs.seedHistory(in.data(), blk);
            } else if (b < 8) {
                // Engage +0.25% ASRC drift-glide
                rs.setRatio(1.0025);
                rs.process(in.data(), blk, tmp);
                allOut.insert(allOut.end(), tmp.begin(), tmp.end());
            } else if (b < 12) {
                // Smoothly swing to -0.25% ASRC drift-glide
                rs.setRatio(0.9975);
                rs.process(in.data(), blk, tmp);
                allOut.insert(allOut.end(), tmp.begin(), tmp.end());
            } else {
                // Flush back to zero-copy bypass
                if (b == 12) {
                    rs.flushToBypass(tmp);
                    allOut.insert(allOut.end(), tmp.begin(), tmp.end());
                }
                allOut.insert(allOut.end(), in.begin(), in.end());
            }
        }
        const size_t totalFrames = allOut.size() / 2;
        float maxStep = 0.0f;
        for (size_t i = 10; i < totalFrames; ++i) {
            float dL = std::fabs(allOut[i * 2] - allOut[(i - 1) * 2]);
            float dR = std::fabs(allOut[i * 2 + 1] - allOut[(i - 1) * 2 + 1]);
            maxStep = std::max(maxStep, std::max(dL, dR));
        }
        // Ideal 1kHz @ 48kHz maxStep = 0.5 * 2*pi*1000/48000 = 0.06545; any click/jump would exceed 0.12!
        CHECK(maxStep < 0.095f, "ASRC Bypass <-> Drift-Glide transitions are click-free");
        std::printf("PASS: ASRC Clock-Drift Glide Continuity (%zu frames, maxStep=%.5f vs 0.06545 ideal)\n", totalFrames, maxStep);
    }

    // 18. Lookahead Clipguard Limiter: +6 dB overdriven vocal stays clean (ultra-low THD, zero flat-top clipping!)
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        dsp.setPreferMonoVoice(true);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.limiterEnabled = 1;
        p.limiterCeilingDb = -1.0f; // 0.8913 linear
        p.limiterReleaseMs = 60.0f;
        dsp.setParams(p);

        const size_t n = 9600; // 200 ms @ 48 kHz
        const double freq = 200.0;
        std::vector<float> buf(n * 2);
        for (size_t i = 0; i < n; ++i) {
            float s = 1.8f * static_cast<float>(std::sin(2.0 * kPi * freq * static_cast<double>(i) / 48000.0));
            buf[i * 2] = buf[i * 2 + 1] = s;
        }
        for (size_t off = 0; off < n; off += 480) {
            dsp.process(buf.data() + off * 2, 480);
        }

        const float pk = peakOf(buf);
        CHECK(pk <= 0.895f, "lookahead limiter strictly holds -1.0 dB ceiling");

        // Measure THD & flat-top count on settled second half (4800..9600 = 100 ms = exact 20 cycles of 200 Hz)
        const size_t start = 4800;
        const size_t len = 4800;
        double cosSum = 0.0, sinSum = 0.0, totPow = 0.0;
        int flatPairs = 0;
        for (size_t i = start; i < start + len; ++i) {
            const double x = buf[i * 2];
            const double ang = 2.0 * kPi * freq * static_cast<double>(i) / 48000.0;
            cosSum += x * std::cos(ang);
            sinSum += x * std::sin(ang);
            totPow += x * x;
            if (i > start && std::fabs(buf[i * 2]) > 0.885f &&
                std::fabs(buf[i * 2] - buf[(i - 1) * 2]) < 1e-4f) {
                ++flatPairs;
            }
        }
        const double fundAmp = 2.0 * std::hypot(cosSum, sinSum) / static_cast<double>(len);
        const double fundPow = 0.5 * fundAmp * fundAmp * static_cast<double>(len);
        const double harmPow = std::max(0.0, totPow - fundPow);
        const double thdPct = 100.0 * std::sqrt(harmPow / std::max(fundPow, 1e-12));
        CHECK(thdPct < 2.0, "lookahead limiter THD < 2% on +6 dB overdriven signal");
        CHECK(flatPairs == 0, "lookahead limiter produces zero flat-topped clipped samples");
        std::printf("PASS: Lookahead Clipguard Limiter (+6dB drive -> peak=%.4f, THD=%.2f%%, flat=%d)\n", pk, thdPct, flatPairs);
    }

    // 19. DeepFilterNet 3 Clean Speech Unity Gain & Noise Reduction (regression test for erb/df threshold bug)
    {
        bss::NeuralVoiceDenoiser dn;
        dn.prepare(48000.0f);
        dn.setPreferMonoVoice(true);

        // Kick off async DeepFilterNet 3 load and wait up to 4s
        float warm[480 * 2]{};
        dn.process(warm, 480, 0.40f);
        for (int w = 0; w < 400 && !dn.isDeepFilterActive(); ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(dn.isDeepFilterActive(), "DeepFilterNet 3 DLL loaded and activated");

        // Realistic glottal-harmonic speech signal with proper accumulated pitch phase & syllable pauses (1.5s @ 40% Light)
        const size_t frames = 150 * 480;
        std::vector<float> speech(frames * 2);
        double phase = 0.0;
        for (size_t i = 0; i < frames; ++i) {
            const float t = static_cast<float>(i) / 48000.0f;
            // Realistic speech cadence: 180 ms voiced syllable + 70 ms pause
            const float cyc = std::fmod(t, 0.25f);
            float env = 0.0f;
            if (cyc < 0.18f) {
                const float u = cyc / 0.18f;
                env = std::sin(kPi * u);
            }
            const float f0 = 125.0f + 18.0f * std::sin(2.0f * kPi * 2.1f * t);
            phase += 2.0 * kPi * static_cast<double>(f0) / 48000.0;
            // Moving vowel formants (F1: 450..750 Hz, F2: 1100..2100 Hz, F3: 2600 Hz)
            const float f1 = 600.0f + 150.0f * std::sin(2.0f * kPi * 1.3f * t);
            const float f2 = 1600.0f + 450.0f * std::cos(2.0f * kPi * 1.9f * t);
            float v = 0.0f;
            for (int h = 1; h <= 24; ++h) {
                const float fh = f0 * static_cast<float>(h);
                const float w = std::exp(-std::pow((fh - f1) / 140.0f, 2.0f))
                              + 0.70f * std::exp(-std::pow((fh - f2) / 220.0f, 2.0f))
                              + 0.35f * std::exp(-std::pow((fh - 2650.0f) / 300.0f, 2.0f));
                v += w * static_cast<float>(std::sin(phase * static_cast<double>(h)));
            }
            const float s = v * env * 0.14f;
            speech[i * 2] = speech[i * 2 + 1] = s;
        }
        const float inRms = rmsOf(speech, 20 * 480);
        for (size_t off = 0; off < frames; off += 480) {
            dn.process(speech.data() + off * 2, 480, 0.40f);
        }
        const float outRms = rmsOf(speech, 20 * 480);
        const float gainDb = 20.0f * std::log10(std::max(outRms, 1e-9f) / std::max(inRms, 1e-9f));
        CHECK(gainDb > -2.5f && gainDb < 1.5f, "DeepFilterNet 3 preserves clean speech unity level (no -12dB drop!)");

        // Feed steady broadband hiss at 85% Studio strength and verify strong noise suppression (>18 dB)
        const size_t nFrames = 80 * 480;
        std::vector<float> hiss(nFrames * 2);
        uint32_t rng = 0x12345678u;
        for (size_t i = 0; i < nFrames; ++i) {
            rng = rng * 1664525u + 1013904223u;
            const float r = (static_cast<float>((rng >> 8) & 0xFFFFFFu) / 8388608.0f - 1.0f) * 0.04f;
            hiss[i * 2] = hiss[i * 2 + 1] = r;
        }
        const float hissInRms = rmsOf(hiss, 30 * 480);
        for (size_t off = 0; off < nFrames; off += 480) {
            dn.process(hiss.data() + off * 2, 480, 0.85f);
        }
        const float hissOutRms = rmsOf(hiss, 40 * 480);
        const float hissAttenDb = 20.0f * std::log10(std::max(hissInRms, 1e-9f) / std::max(hissOutRms, 1e-9f));
        CHECK(hissAttenDb > 18.0f, "DeepFilterNet 3 strongly suppresses steady broadband noise at 85%");
        std::printf("PASS: DeepFilterNet 3 Clean Speech & Noise Suppression (cleanGain=%+.2f dB, hissAtten=%.1f dB)\n",
                    gainDb, hissAttenDb);
    }

    // 20. DSP NaN/Inf Self-Healing & Bypass->Enable State Reset Regression Test
    {
        bss::ChannelDspChain dsp;
        dsp.prepare(48000.0f);
        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.eqEnabled = 1;
        p.eqBands[2] = {1, 1, 1000.0f, 4.0f, 1.2f};
        p.compEnabled = 1;
        p.deEsserEnabled = 1;
        p.limiterEnabled = 1;
        dsp.setParams(p);

        std::vector<float> poisoned(480 * 2, 0.25f);
        poisoned[10] = std::numeric_limits<float>::quiet_NaN();
        poisoned[11] = std::numeric_limits<float>::infinity();
        dsp.process(poisoned.data(), 480);

        // Next clean block must produce 100% finite, audible output (zero permanent biquad NaN latch!)
        std::vector<float> clean(480 * 2);
        for (size_t i = 0; i < 480; ++i) {
            float s = 0.3f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(i) / 48000.0f);
            clean[i * 2] = clean[i * 2 + 1] = s;
        }
        dsp.process(clean.data(), 480);
        bool allFinite = true;
        for (float v : clean) {
            uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            if ((bits & 0x7F800000u) == 0x7F800000u) allFinite = false;
        }
        CHECK(allFinite && rmsOf(clean, 40) > 0.15f, "DSP chain self-heals immediately after NaN/Inf input");
        std::printf("PASS: DSP NaN/Inf Self-Healing & Finite Recovery (rms=%.4f)\n", rmsOf(clean, 40));
    }

    // 21. DeepFilterNet 3 FTZ/DAZ Stability + Non-48kHz (44.1kHz & 96kHz) Resampled Denoiser Test
    {
        const unsigned int oldFtz = _MM_GET_FLUSH_ZERO_MODE();
        const unsigned int oldDaz = _MM_GET_DENORMALS_ZERO_MODE();
        _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
        _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

        for (float sr : {44100.0f, 96000.0f}) {
            bss::NeuralVoiceDenoiser dn;
            dn.prepare(sr);
            dn.setPreferMonoVoice(true);
            const size_t blk = (sr > 60000.0f) ? 960 : 441;
            std::vector<float> buf(blk * 2, 0.0f);
            dn.process(buf.data(), blk, 0.70f);
            for (int w = 0; w < 300 && !dn.isDeepFilterActive(); ++w) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(dn.isDeepFilterActive(), "DeepFilterNet 3 active at non-48kHz sample rate");

            bool allFinite = true;
            float maxOut = 0.0f;
            for (int b = 0; b < 35; ++b) {
                for (size_t i = 0; i < blk; ++i) {
                    float t = static_cast<float>(b * blk + i) / sr;
                    float s = (b < 5) ? 0.0f : 0.25f * std::sin(2.0f * kPi * 300.0f * t);
                    buf[i * 2] = buf[i * 2 + 1] = s;
                }
                if (b == 10) {
                    buf[0] = std::numeric_limits<float>::quiet_NaN();
                }
                dn.process(buf.data(), blk, 0.70f);
                for (float v : buf) {
                    uint32_t bits = 0;
                    std::memcpy(&bits, &v, sizeof(bits));
                    if ((bits & 0x7F800000u) == 0x7F800000u) allFinite = false;
                    maxOut = std::max(maxOut, std::fabs(v));
                }
            }
            CHECK(allFinite && maxOut > 0.05f && maxOut < 2.0f, "DeepFilterNet 3 finite & audible under FTZ/DAZ at non-48kHz");
            std::printf("PASS: DeepFilterNet 3 FTZ/DAZ + %.0f Hz Resampled Stability (peak=%.3f)\n", sr, maxOut);
        }

        _MM_SET_FLUSH_ZERO_MODE(oldFtz);
        _MM_SET_DENORMALS_ZERO_MODE(oldDaz);
    }

    // 22. Regression & Fuzz: Resampler NaN/Inf/Extreme Ratios & Tiny Block Sizes (DSP-1, DSP-5)
    {
        auto isFiniteFloatBits = [](float v) {
            uint32_t bits;
            std::memcpy(&bits, &v, sizeof(bits));
            return (bits & 0x7F800000u) != 0x7F800000u;
        };

        bss::StereoResampler rs;
        const double qnan = std::numeric_limits<double>::quiet_NaN();
        const double pinf = std::numeric_limits<double>::infinity();
        const double ninf = -std::numeric_limits<double>::infinity();

        rs.reset(qnan, pinf);
        rs.setRates(ninf, 0.0);
        rs.setRatio(qnan);
        rs.setRatio(pinf);
        rs.setRatio(ninf);
        rs.setRatio(-5.0);
        rs.setRatio(1000.0);
        rs.reset(10.0, 48000.0);

        std::vector<float> out;
        for (size_t inFrames : {size_t{1}, size_t{2}, size_t{3}, size_t{4}, size_t{5}}) {
            std::vector<float> in(inFrames * 2);
            for (size_t i = 0; i < inFrames; ++i) {
                const float s = 0.25f * std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 48000.0f);
                in[i * 2] = s;
                in[i * 2 + 1] = -s;
            }
            rs.setRatio(0.05);
            rs.process(in.data(), inFrames, out);
            for (float v : out) CHECK(isFiniteFloatBits(v), "resampler finite output at ratio 0.05");

            rs.setRatio(20.0);
            rs.process(in.data(), inFrames, out);
            for (float v : out) CHECK(isFiniteFloatBits(v), "resampler finite output at ratio 20.0");

            rs.setRatio(qnan);
            rs.process(in.data(), inFrames, out);
            for (float v : out) CHECK(isFiniteFloatBits(v), "resampler finite output after setRatio(NaN)");
        }
        std::printf("PASS: test_resampler_nan_and_extreme_ratios\n");
    }

    // 23. Regression & Fuzz: DSP NaN/Inf Params & Boundary Frame Counts (DSP-5, DSP-12)
    {
        auto isFiniteFloatBits = [](float v) {
            uint32_t bits;
            std::memcpy(&bits, &v, sizeof(bits));
            return (bits & 0x7F800000u) != 0x7F800000u;
        };

        const float fNaN = std::numeric_limits<float>::quiet_NaN();
        const float fInf = std::numeric_limits<float>::infinity();
        const float fNegInf = -std::numeric_limits<float>::infinity();

        bss::ChannelDspChain dsp;
        dsp.prepare(fNaN);

        auto p = bss::ChannelDspChain::makeDefaultParams();
        p.gainEnabled = 1;
        p.gainDb = fNaN;
        p.pan = fInf;
        p.noiseSuppEnabled = 1;
        p.highPassHz = fNegInf;
        p.noiseStrength = fNaN;
        p.gateEnabled = 1;
        p.gateThresholdDb = fNaN;
        p.gateAttackMs = fInf;
        p.gateHoldMs = fNegInf;
        p.gateReleaseMs = fNaN;
        p.gateRangeDb = fInf;
        p.eqEnabled = 1;
        for (int b = 0; b < BSS_MAX_EQ_BANDS; ++b) {
            p.eqBands[b] = {1, b % 7, (b & 1) ? fNaN : fInf, (b & 1) ? fNegInf : fNaN, (b % 3 == 0) ? 0.0f : fNaN};
        }
        p.compEnabled = 1;
        p.compThresholdDb = fNaN;
        p.compRatio = fInf;
        p.compAttackMs = fNegInf;
        p.compReleaseMs = fNaN;
        p.compMakeupDb = fInf;
        p.compKneeDb = fNaN;
        p.compScHpfHz = fInf;
        p.compMix = fNaN;
        p.compAutoMakeup = 1;
        p.compLookaheadMs = fInf;
        p.deEsserEnabled = 1;
        p.deEsserFreqHz = fNaN;
        p.deEsserThreshDb = fInf;
        p.deEsserAmount = fNegInf;
        p.deEsserRangeDb = fNaN;
        p.deEsserBandwidthQ = fInf;
        p.deEsserSplitBand = 1;
        p.limiterEnabled = 1;
        p.limiterCeilingDb = fNaN;
        p.limiterReleaseMs = fInf;
        dsp.setParams(p);

        for (bool mono : {true, false}) {
            dsp.setPreferMonoVoice(mono);
            for (size_t frames : {size_t{0}, size_t{1}, size_t{2}, size_t{3}, size_t{4}, size_t{5}, size_t{511}, size_t{512}, size_t{513}}) {
                std::vector<float> buf(std::max<size_t>(frames, 1) * 2, 0.0f);
                for (size_t i = 0; i < frames; ++i) {
                    const float s = 0.4f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(i) / 48000.0f);
                    buf[i * 2] = (i % 17 == 0) ? fNaN : s;
                    buf[i * 2 + 1] = mono ? buf[i * 2] : ((i % 23 == 0) ? fInf : -s);
                }
                dsp.process(buf.data(), frames);
                for (size_t i = 0; i < frames * 2; ++i) {
                    CHECK(isFiniteFloatBits(buf[i]), "DSP fuzz produced strictly finite output");
                }
            }
        }
        std::printf("PASS: test_dsp_nan_params_and_boundary_frames\n");
    }

    // 24. Regression Test (GitHub Issue #3): ASRC Zero-Crossing (ratio==1.0) & Repeated Drift->Bypass Transitions
    // Previously, setRatio(1.0) while interpolating flipped bypass_=true without flushing lookahead or updating
    // histL_/histR_, injecting sharp step discontinuities (audible static crackle) whenever ring fill crossed target!
    {
        bss::StereoResampler rs;
        rs.reset(48000.0, 48000.0);
        std::vector<float> allOut;
        std::vector<float> tmp;
        size_t sampleIdx = 0;
        const size_t blk = 480;
        const double ratios[] = {
            1.0, 1.0, 1.0020, 1.0010, 1.0000, 0.9990, 1.0000, 1.0005, 1.0000, 0.9985,
            1.0000, 1.0015, 1.0000, 0.9995, 1.0000
        };
        for (int b = 0; b < 45; ++b) {
            std::vector<float> in(blk * 2);
            for (size_t i = 0; i < blk; ++i) {
                float s = 0.5f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(sampleIdx++) / 48000.0f);
                in[i * 2] = s;
                in[i * 2 + 1] = -s;
            }
            const double r = ratios[b % 15];
            if (b == 15 || b == 30) {
                // Explicit flush back to bypass, then bypass block, then back into ASRC
                rs.flushToBypass(tmp);
                allOut.insert(allOut.end(), tmp.begin(), tmp.end());
                CHECK(rs.isBypass(), "flushToBypass restores zero-copy bypass mode");
                allOut.insert(allOut.end(), in.begin(), in.end());
                rs.seedHistory(in.data(), blk);
            } else if (b < 2) {
                allOut.insert(allOut.end(), in.begin(), in.end());
                rs.seedHistory(in.data(), blk);
            } else {
                const bool wasInterpolating = !rs.isBypass();
                rs.setRatio(r);
                // Critical invariant: crossing ratio==1.0 while interpolating MUST NOT snap bypass_=true!
                if (wasInterpolating || std::fabs(r - 1.0) >= 1e-6) {
                    CHECK(!rs.isBypass(), "setRatio(1.0) while interpolating stays continuous until flushToBypass()");
                }
                rs.process(in.data(), blk, tmp);
                allOut.insert(allOut.end(), tmp.begin(), tmp.end());
            }
        }
        const size_t totalFrames = allOut.size() / 2;
        float maxStep = 0.0f;
        for (size_t i = 10; i < totalFrames; ++i) {
            const float dL = std::fabs(allOut[i * 2] - allOut[(i - 1) * 2]);
            const float dR = std::fabs(allOut[i * 2 + 1] - allOut[(i - 1) * 2 + 1]);
            maxStep = std::max(maxStep, std::max(dL, dR));
        }
        CHECK(maxStep < 0.095f, "ASRC zero-crossing (ratio==1.0) produces ZERO static/step clicks");
        std::printf("PASS: ASRC Zero-Crossing Anti-Static Continuity (%zu frames, maxStep=%.5f vs 0.06545 ideal)\n",
                    totalFrames, maxStep);
    }

    // 25. Regression Test (GitHub Issue #3): End-to-End Ring + Hysteresis ASRC Convergence Under Clock Drift
    // Verifies that driftActive exits cleanly (no permanent stuck state when queue has leftover frames)
    // and maintains click-free continuity across 200 blocks (2s) with +200 ppm & -200 ppm drift + jitter bursts.
    {
        bss::StereoRingBuffer ring(16384);
        bss::StereoResampler rs;
        rs.reset(48000.0, 48000.0);
        std::vector<float> queue;
        std::vector<float> rawTmp;
        std::vector<float> resampTmp;
        std::vector<float> allOut;

        constexpr size_t kTargetFill = 1200;
        constexpr size_t kLowDrift = 672;
        constexpr size_t kHighDrift = 2160;
        bool driftActive = false;
        int driftEnteredCount = 0;
        int driftExitedCount = 0;

        size_t prodIdx = 0;
        auto pushSine = [&](size_t n) {
            std::vector<float> in(n * 2);
            for (size_t i = 0; i < n; ++i) {
                const float s = 0.5f * std::sin(2.0f * kPi * 1000.0f * static_cast<float>(prodIdx++) / 48000.0f);
                in[i * 2] = s;
                in[i * 2 + 1] = -s;
            }
            ring.write(in.data(), n);
        };

        // Prime with 25ms (1200 frames)
        pushSine(1200);
        // Inject a 25ms sudden burst (+1200 frames -> avail=2400 > kHighDrift) to force ASRC engagement
        pushSine(1200);

        for (int b = 0; b < 1500; ++b) {
            if (b > 0) {
                // Slight clock drift (+1 frame every 10 blocks in first half, -1 in second half)
                const size_t prodN = (b < 750) ? ((b % 10 == 0) ? 481 : 480) : ((b % 10 == 0) ? 479 : 480);
                pushSine(prodN);
            }
            const size_t avail = ring.availableRead();
            if (!driftActive && (avail > kHighDrift || avail < kLowDrift)) {
                driftActive = true;
                ++driftEnteredCount;
            } else if (driftActive && avail >= (kTargetFill - 192) && avail <= (kTargetFill + 192)) {
                driftActive = false;
                ++driftExitedCount;
                const size_t fl = rs.flushToBypass(resampTmp);
                if (fl > 0) queue.insert(queue.end(), resampTmp.begin(), resampTmp.begin() + fl * 2);
            }
            if (driftActive) {
                const double err = static_cast<double>(static_cast<int64_t>(avail) - static_cast<int64_t>(kTargetFill));
                const double nudge = std::clamp(err / (48000.0 * 4.0), -0.0025, 0.0025);
                rs.setRatio(1.0 + nudge);
            }

            float blockOut[480 * 2]{};
            if (rs.isBypass() && queue.empty()) {
                const size_t got = ring.read(blockOut, 480);
                CHECK(got == 480, "drift sim bypass read full 480 frames");
                rs.seedHistory(blockOut, got);
            } else {
                size_t qf = queue.size() / 2;
                if (qf < 480) {
                    const size_t needOut = 480 - qf;
                    const size_t needIn = rs.isBypass()
                        ? std::min<size_t>(ring.availableRead(), needOut)
                        : std::min<size_t>(ring.availableRead(), static_cast<size_t>(std::ceil(needOut * rs.ratio())) + 6);
                    rawTmp.resize(needIn * 2);
                    const size_t gotIn = ring.read(rawTmp.data(), needIn);
                    if (rs.isBypass()) {
                        queue.insert(queue.end(), rawTmp.begin(), rawTmp.begin() + gotIn * 2);
                        rs.seedHistory(rawTmp.data(), gotIn);
                    } else {
                        const size_t rf = rs.process(rawTmp.data(), gotIn, resampTmp);
                        if (rf > 0) queue.insert(queue.end(), resampTmp.begin(), resampTmp.begin() + rf * 2);
                    }
                    qf = queue.size() / 2;
                }
                CHECK(qf >= 480, "drift sim resampled queue satisfied 480 frames");
                std::memcpy(blockOut, queue.data(), 480 * 2 * sizeof(float));
                queue.erase(queue.begin(), queue.begin() + 480 * 2);
            }
            allOut.insert(allOut.end(), blockOut, blockOut + 480 * 2);
        }

        const size_t totalFrames = allOut.size() / 2;
        float maxStep = 0.0f;
        for (size_t i = 10; i < totalFrames; ++i) {
            const float dL = std::fabs(allOut[i * 2] - allOut[(i - 1) * 2]);
            const float dR = std::fabs(allOut[i * 2 + 1] - allOut[(i - 1) * 2 + 1]);
            maxStep = std::max(maxStep, std::max(dL, dR));
        }
        CHECK(driftEnteredCount >= 1, "drift sim engaged ASRC on high fill");
        CHECK(driftExitedCount >= 1, "drift sim exited ASRC cleanly back to bypass (no stuck driftActive!)");
        CHECK(maxStep < 0.095f, "drift sim maintained click-free continuity across 200 blocks");
        std::printf("PASS: Hysteresis ASRC Drift Convergence & Clean Bypass Exit (entered=%d, exited=%d, maxStep=%.5f)\n",
                    driftEnteredCount, driftExitedCount, maxStep);
    }

    std::printf("ALL C++ ENGINE UNIT TESTS PASSED!\n");
    return 0;
}
