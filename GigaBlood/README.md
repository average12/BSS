# GIGA-BLOOD v4.0.5 — 100% Pure-Blood Windows Audio Mixer & Real-Time DSP Engine

Ultra-lightweight, zero-GC, **zero-engine-DLL** Windows audio mixer, real-time AVX2/FMA DSP rack, 16-voice soundboard, and Direct3D 12 GPU mixer UI written in **Blood (`v0.0.28`, `x86-64-v3`)**.

No `BssAudioEngine.dll`, no `bss_deepfilter.dll`, no C++/Rust runtime dependencies — just two standalone executables (`Giga.exe` + `GigaUI.exe`, **`4.04 MB`** total footprint) with 100% drop-in compatibility for `%APPDATA%\BettterSoundSystem\config.json`, `\\.\pipe\GigaAudioIPC_v1`, Virtual USB Audio channels/mics, and **GigaDeck** Stream Deck Plus.

## 1-Click Install / Update (Windows 10 / 11 x64 — Zero Prerequisites)

### Option A: One-Line PowerShell Install (Fresh PC — No ZIP Needed)
```powershell
irm https://raw.githubusercontent.com/Namiumm/GIGA-BLOOD/main/install.ps1 | iex
```

### Option B: One-Line Patch for Existing Installs (Preserves `config.json`)
```powershell
irm https://raw.githubusercontent.com/Namiumm/GIGA-BLOOD/main/patch.ps1 | iex
```

### Option C: Download ZIP
1. Download **`GIGA-BLOOD-v4.0.5-WIN64.zip`** from [Releases](https://github.com/Namiumm/GIGA-BLOOD/releases/latest).
2. Right-click the zip → **Extract All...**, then double-click **`Install-GigaBlood.cmd`** (accept the UAC prompt). *(Even if you double-click `Install-GigaBlood.cmd` directly inside the zip preview, it will auto-locate and extract the zip from Downloads for you!)*
3. The installer automatically:
   - Installs `Giga.exe` + `GigaUI.exe` + app-local `vcruntime140.dll` into `C:\Program Files\Giga`
   - Installs the WHQL-signed Virtual USB Audio driver (`usbip2_ude` + `usbip2_filter`) for Virtual USB Channels & Virtual USB Mics
   - Creates Start Menu & Desktop shortcuts, registers System Tray startup, adds an **Add/Remove Programs** uninstaller, and launches GIGA-BLOOD immediately.

To uninstall anytime, use **Windows Settings → Installed Apps → GIGA-BLOOD** (or run `Uninstall-GigaBlood.cmd`).

## Workspace Layout

| Package | Path | Purpose |
|---|---|---|
| `giga_core` | `pkg/core/` | Zero-alloc (`@budget(max_heap_allocs: 0)`), trap-free (`@overflow(wrap)`) AVX2/FMA DSP engine: `MixerGraph`, 32-wide fused Mix+Meter+Clip, Hermite ASRC, Biquad EQ, Gate/Comp/De-Esser/Limiter, pure-Blood spectral voice denoiser, 16-voice soundboard, and 29 engine tests |
| `giga_model` | `pkg/model/` | PascalCase `@derive(std.Json)` `MixerConfig` schema (default `48 kHz / 96 frames = 2.0 ms`), sanitizer, Smart Switch failover resolver, global hotkey registry, and modern + legacy `GigaDeck` IPC types |
| `giga_bridge` | `pkg/bridge/` | Minimal C11 Win32/WASAPI/USB-IP/SHM hardware bridge (`native/`) + typed Blood `extern service NativeWin` wrapper (direct `IAudioClient3` RAW render/capture, A2DP variable-period cushion, exclusive Monitor DAC ownership, per-PID routing cache, SeqLock Shared-Memory telemetry, coalesced Named Pipe IPC, zero-polling event-driven System Tray) |
| `giga` | `apps/giga/` | `Giga.exe` GUI-subsystem `HIGH_PRIORITY_CLASS` audio daemon (`16.3 ms` cold start, `~19 MB` RAM, `0.0%` idle CPU, `0` steady-state tray timers) + CLI (`status`, `devices`, `sessions`, `channels`, `mixes`, `mute`, `vol`, `sound`, `reload`, `stop`, `ui`, `bench`) |
| `gigaui` | `apps/gigaui/` | `GigaUI.exe` native Direct3D 12 + DirectWrite GPU mixer with direct GPU `View.live_box` / `FrameBuffers` VU patching (`<1 µs`, zero layout rebuilds), rounded 32-step broadcast dB VU ballistics (`-54..0 dBFS`) with `±1.9 dB` hysteresis deadband, 30 FPS active VU polling, and zero-syscall SeqLock SHM telemetry reads |

## Verified Performance (`x86-64-v3` AVX2/FMA + LTO Full)

| Metric | GIGA-BLOOD v4.0.5 | Notes |
|---|---|---|
| Total Binary Footprint | **`4.04 MB`** | `0` external engine DLLs (`Giga.exe` + `GigaUI.exe`) |
| Cold Start (`Giga.exe`) | **`16.34 ms`** | GUI subsystem + lazy OS DLL loading (zero `conhost.exe`) |
| Engine Audio Quantum (`48 kHz`) | **`2.00 ms`** (`96 fr`) | Direct WASAPI `IAudioClient3` RAW + A2DP/USB jitter cushion |
| SeqLock SHM Telemetry Read | **`0.170 µs`** (`0.075 µs` binary) | Zero-syscall shared-memory telemetry with Named Pipe fallback |
| Full Pro DSP Chain (`96 fr`) | **`6.98 µs`** | Zero heap allocations (`@budget(max_heap_allocs: 0)`) |
| 7ch × 4mix Full Mixer Graph | **`7.65 µs`** | `0.136 µs` fused mix + `22.56 µs/10ms` pure-Blood denoiser |
| GPU VU Meter Quad Patch (`LiveBox`) | **`<1.2 µs`** | 32-step rounded broadcast dB meters, zero layout rebuilds |
| Test Suite & Linter | **`53/53` passed · `0` lint findings** | 100% Blood unit, DSP, mixer, bridge & headless UI tests |

## Build From Source

Requires the [Blood toolchain](https://github.com/anomalyco/blood) (`v0.0.28+`) and LLVM (`clang` / `lld-link`):

```powershell
# Check, lint, run all 53 Blood tests, and build Release binaries into .\dist\
.\BUILD-FROM-SOURCE.ps1

# Install into C:\Program Files\Giga and launch
.\Install-GigaBlood.cmd
```
