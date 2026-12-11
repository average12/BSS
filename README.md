<img src="assets/icon.svg" width="64" height="64" alt="">

# Bettter Sound System (BSS)

A lightweight, low-latency, native Windows audio channel mixer & studio DSP router inspired by the clean matrix workflow of Elgato Wave Link — without ~480 MB Electron/WebView overhead or vendor hardware lock-in.

- **~0.45% CPU** (maximized) / **~0.24% CPU** (minimized) · **~125 MB RAM** · **< 0.5 s cold start**
- **Standalone Windows Installer**: Grab the latest `.msi` from [Releases](https://github.com/average12/BSS/releases) (includes app-local MSVC runtime and WHQL-signed virtual USB mic driver).

## Architecture

- **Native C++20 AVX2 Real-Time Audio & DSP Engine (`BssAudioEngine`)**
  - Runs at **10 ms latency** (48 kHz, 32-bit float) on `Pro Audio` MMCSS threads with hardware FTZ/DAZ, AVX2 SIMD mixing/metering, zero real-time heap allocations, lock-free SPSC ring buffers, and event-driven `IMMNotificationClient` device watching.
  - **Unlimited Direct Virtual USB Microphones (`BssUsbMicServer`)**: Built-in USB/IP v1.1.1 + UAC1 Capture-Only Virtual Microphone server powered by WHQL-signed `usbip-win2` and Windows's native `usbaudio.sys` — scales beyond 3 virtual cables to **16+ simultaneous, zero-crosstalk `BSS Virtual Audio` microphones** auto-provisioned when creating mixes.
  - **WASAPI Capture, Endpoint Loopback, & Windows 11 Native Process Loopback** for per-app audio capture (`Discord.exe`, browsers, games, music players), physical microphones, virtual endpoints, and a built-in Soundboard bus.
  - **Studio FX Rack per Channel**:
    - **DeepFilterNet 3 Neural Voice Isolation (`BssDeepFilter`)**: Full-band 48 kHz AVX2+FMA two-stage neural denoiser (32-band ERB mask + 5-tap Complex Deep Filtering + spectral post-filter) with instant-init Xiph RNNoise 0.2 warmup bridge and mono-smart microphone processing.
    - **Pro 8-Band 64-bit Parametric EQ** (Transposed Direct Form II double-precision biquads, 24 dB/oct Low Cut, shelves, peaking, notch, High Cut) with demand-driven **64-band Live RTA** spectrum overlay.
    - **Pro Broadcast Compressor**: Sidechain HPF, hybrid RMS + Peak detector, soft knee, phase-aligned lookahead, program-dependent release, parallel wet/dry mix, auto-makeup, and live transfer-curve visualizer.
    - **Pro Relative-Sibilance Split-Band De-Esser**: Dynamic peaking biquad with vocal-body ratio tracking, audition listen mode, and live S-cut visualizer.
    - **Hysteresis Noise Gate**, **Brickwall Clipguard Limiter**, Input Gain/Pan/Mono Downmix, and **Crash-Isolated VST3 Plugin Hosting** (out-of-process `BssVstScanner.exe` + up to 4 slots per channel with native plugin UI windows).
  - **Polyphonic Soundboard** with interactive Waveform Trim, Fade-In/Out, Categories, Shuffle, global hotkeys, and Windows Media Foundation decoding.
- **Native Rust GPU-Accelerated Desktop UI (`BssRust` → `BettterSoundSystem.exe`)**
  - Sub-second cold boot, Wave Link-inspired dark charcoal & mint-teal interface, embedded real-time VU `MeterSlider`s, Audio Flow 4-column signal graph, 2-Column Channel Inspector, Pop-Out Horizontal/Vertical Compact Mode, Smart Switch priority output failover, Global Hotkeys, and native Win32 System Tray integration.

## Building from Source

Requires Windows 10/11 x64, Visual Studio 2022/2026 (Desktop C++ + Windows 11 SDK + CMake), and [Rustup](https://rustup.rs/) (`stable-x86_64-pc-windows-msvc`).

```powershell
# Build DeepFilterNet 3 DLL + C++20 Engine + Rust UI (and run all 11 C++ unit tests)
.\build.ps1 -Configuration Release -RunTests

# Run
.\BssRust\target\release\BettterSoundSystem.exe --show
```

To package the standalone `.msi` installer (requires [WiX Toolset v5](https://wixtoolset.org/)):

```powershell
.\installer\build_msi.ps1
```

## Third-Party Components

- **DeepFilterNet 3 / libDF** (MIT / Apache-2.0, Hendrik Schröter) — 48 kHz real-time voice enhancement.
- **Xiph.Org RNNoise 0.2** (BSD-3-Clause) — instant-init fallback during background model warmup.
- **usbip-win2** (GPL-2.0, Vadym Hrynchyshyn) — WHQL-signed Virtual USB Host Controller driver for isolated virtual microphones.
