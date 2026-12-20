<img src="assets/icon.svg" width="64" height="64" alt="Bettter Sound System">

# Bettter Sound System (BSS)

A lightweight, low-latency, native Windows audio channel mixer, virtual audio router, and studio DSP rack inspired by the clean matrix workflow of Elgato Wave Link — without ~480 MB Electron/WebView overhead or vendor hardware lock-in.

- **~0.28% CPU** steady-state (and **~0% UI/GPU** in System Tray) · **~120 MB RAM** · **< 0.5 s cold start**
- **Standalone Windows Installer (~16.6 MB)**: Download the latest `.msi` from [Releases](https://github.com/average12/BSS/releases/latest) — bundles the app-local MSVC runtime, DeepFilterNet 3 AVX2+FMA neural denoiser, and WHQL-signed virtual USB audio driver with zero extra prerequisites.

## Highlights

- **Elgato-Style Named Virtual Outputs & Unlimited Virtual Microphones (`BssUsbMicServer`)**
  - Built-in USB/IP v1.1.1 + UAC1 virtual audio server powered by WHQL-signed `usbip-win2` and Windows' native `usbaudio.sys`.
  - **Virtual Channel Output Devices (Playback Sinks)**: Every channel (`System`, `Game`, `Browser`, `Discord`, `Music`, `Soundboard`, plus any custom channel) appears natively in Windows, Discord, and games as `<Channel Name> (BSS Virtual Audio)` (48 kHz Stereo).
  - **Unlimited Capture-Only Virtual Microphones**: Every mix (`Discord Mix`, `Stream Mix`, `Stream Mic`, and unlimited custom mixes) is automatically provisioned as an isolated capture-only `<Mix Name> (BSS Virtual Audio)` mic — scaling cleanly past legacy 3-cable limits with zero bogus playback endpoints cluttering Discord's Output dropdown.
  - Automatic endpoint branding, protection against Windows PnP default-device hijacking, and self-healing `100%` mixer session volume.

- **Anti-Static Real-Time C++20 AVX2 Audio Engine (`BssAudioEngine`)**
  - Runs at **10 ms latency** (configurable **44.1 / 48 / 96 kHz** and **256–960 frame** buffers) on `Pro Audio` MMCSS threads with hardware FTZ/DAZ, AVX2 SIMD mixing/metering, zero real-time heap allocations, lock-free SPSC ring buffers, and event-driven `IMMNotificationClient` hot-plug detection.
  - **Hysteresis ASRC Clock-Drift Tracking**: Click-free ±0.25% 4-point Hermite drift-glide keeps USB & WASAPI buffers locked without dropped samples or mid-game crackling, dropping to 0.00% CPU zero-copy bypass at nominal fill.
  - **WASAPI Capture, Endpoint Loopback, & Windows 11 Native Process Loopback** for per-app routing, physical microphones, virtual endpoints, and the built-in Soundboard bus, with smooth click-free gain ramps when routing or bypassing.

- **Pro Studio FX Rack per Channel**
  - **DeepFilterNet 3 Neural Voice Isolation (`BssDeepFilter`)**: Full-band 48 kHz AVX2+FMA two-stage neural denoiser (32-band ERB mask + 5-tap Complex Deep Filtering + spectral post-filter) with clean-voice unity transparency, >67 dB steady-noise suppression, FTZ/DAZ NaN immunity, automatic resampling for 44.1 / 96 kHz rates, instant-init RNNoise 0.2 warmup bridge, and mono-smart microphone processing.
  - **Pro 8-Band 64-bit Parametric EQ**: Transposed Direct Form II double-precision biquads (24 dB/oct Low Cut, shelves, peaking, surgical notch, High Cut) with interactive node dragging, scroll-wheel Q control, and a demand-driven **64-band Live RTA** spectrum overlay.
  - **Pro Broadcast Compressor**: Sidechain HPF, hybrid RMS + Peak detector, soft knee, phase-aligned lookahead, program-dependent release, parallel wet/dry mix, auto-makeup, and live transfer-curve + GR meter.
  - **Pro Relative-Sibilance Split-Band De-Esser**: Dynamic peaking biquad with vocal-body ratio tracking, sibilance audition mode (auto-disabled on close), and live S-cut visualizer.
  - **1.5 ms Lookahead Clipguard Limiter** (`~0.11% THD`, zero flat-top clipping), **C1-continuous mix soft-clipper**, **Hysteresis Noise Gate**, Input Trim/Pan/Mono Downmix, and **NaN/Inf self-healing DSP**.
  - **Crash-Isolated VST3 Plugin Hosting**: Out-of-process `BssVstScanner.exe`, up to 4 slots per channel with native plugin editor windows, multi-bus support, parameter forwarding, and Base64 `IBStream` preset persistence across restarts and slot reorders.

- **Native Rust GPU-Accelerated Desktop UI (`BssRust` → `BettterSoundSystem.exe`)**
  - **Matrix Mixer**: Wave Link-inspired dark charcoal & mint-teal interface, 3-zone segmented VU `MeterSlider`s (with +6 dB boost unity ticks, `Shift`-drag/scroll precision, floating drag readouts, and double-click reset), live clip LEDs, Mix header quick-mute & context menus, and Shrink/Expand view toggle.
  - **2-Column Channel Inspector**: Live stereo meters, searchable active/installed app picker, custom icons/colors/artwork, and quick FX/VST3 toggles.
  - **Interactive Audio Flow**: Scrollable 3-column signal graph (`Input Channels → Output Mixes → Virtual Mics & Speakers`) with click-to-trace highlighting and smoothed live cable meters.
  - **Polyphonic Soundboard**: Interactive waveform trim & fade-in/out editor, live playhead, categories, shuffle play, playback modes (`Overlap`, `Restart`, `Toggle`, `Loop`), custom cover art, and global hotkeys.
  - **Pop-Out Mini Mixer & Smart Switch**: Always-on-top horizontal or vertical Mini Mixer with saved screen position and Monitor Master control, plus automatic priority-based output failover.
  - **5-Tab Studio Settings**: Organized into `General`, `Audio Engine` (4 live telemetry KPI tiles + segmented sample rate & buffer selectors), `Virtual Audio` (WHQL driver status + live Channel Outputs & Virtual Microphones inventory), `Shortcuts & VST3` (unified global hotkey recorder with conflict detection + active shortcut overview), and `Backup & Info` (portable JSON profile export/import).

## Building from Source

Requires Windows 10/11 x64, Visual Studio 2022/2026 (Desktop C++ + Windows 11 SDK + CMake), and [Rustup](https://rustup.rs/) (`stable-x86_64-pc-windows-msvc`).

```powershell
# Build DeepFilterNet 3 DLL + C++20 Engine + Rust UI (and run all 21 C++ unit tests)
.\build.ps1 -Configuration Release -RunTests

# Run
.\BssRust\target\release\BettterSoundSystem.exe --show
```

To package the standalone `.msi` installer (requires [WiX Toolset v5](https://wixtoolset.org/)):

```powershell
.\installer\build_msi.ps1
```

## Third-Party Components

- **DeepFilterNet 3 / libDF** (MIT / Apache-2.0, Hendrik Schröter) — 48 kHz real-time neural voice isolation.
- **Xiph.Org RNNoise 0.2** (BSD-3-Clause) — instant-init fallback during background model warmup.
- **usbip-win2** (GPL-2.0, Vadym Hrynchyshyn) — WHQL-signed Virtual USB Host Controller driver powering isolated virtual outputs and microphones.
