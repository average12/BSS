# Changelog

## 4.0.5

- **Guaranteed Windows 11 Visible System Tray Icon (`pkg/bridge/native/giga_win.c`, `INSTALL-DESKTOP.ps1`, `patch.ps1`):**
  - Added built-in `promote_tray_icon_win11()` right inside `Giga.exe` (runs on initial `NIM_ADD` + a single 800 ms one-shot timer, keeping `0` steady-state wakeups) so Windows 11 automatically pins the dripping-blood Gigachad icon directly onto the visible taskbar tray (`IsPromoted = 1`) instead of burying it inside the hidden `^` overflow chevron.
  - Added `ChangeWindowMessageFilterEx(..., MSGFLT_ALLOW)` for `TaskbarCreated` and `WM_GIGA_TRAY` so Explorer restarts and tray clicks always work even if `Giga.exe` was launched from an elevated prompt.
  - Updated `INSTALL-DESKTOP.ps1` and `patch.ps1` to launch `Giga.exe --minimized` onto the interactive user desktop cleanly (limited token) and immediately promote its tray icon.

## 4.0.4

- **Manual Game & App Category Assignment (`apps/gigaui`, `pkg/bridge`):**
  - Upgraded the Channel Inspector drawer across every application category (`Game`, `Browser`, `Discord`, `Music`, and custom channels) with a native `ui.TextField` manual input box (supports typing any game/app name, full path, or comma/semicolon-separated list + Enter/`+ Add`), native Windows `Browse .exe...` file picker (`giga_win_pick_exe_file`), `Scan Running` 1-click active Windows audio session quick-add chips, and a scrollable `ROUTED APPS (N / 120)` list with per-app `x` removal.
  - Every add/remove immediately saves `config.json` and hot-reloads the live audio daemon.
  - Added headless unit test covering normalization, deduplication, 120 cap, session quick-add, removal, and inspector rendering (`53/53` tests passing).
- **True Catch-All System Audio (`pkg/bridge/native/giga_os_wasapi.c`):**
  - Automatically ensures `System (Blood-Output)` is set as Windows Default Playback (`eConsole`/`eMultimedia`/`eCommunications`) whenever a physical monitor/render output is active (recovering automatically if Bluetooth/USB reconnects hijack default playback).
  - Actively enumerates live Windows audio sessions and routes every uncategorized app (already-running apps, stale Windows per-app overrides, or apps removed from explicit categories) straight into `System (Blood-Output)` once per PID (zero Wwise/FMOD invalidation spam, zero feedback on `Giga.exe`).
  - Cleanly restores the user's real physical default playback device on exit.
- **Full `Blood-Output` / `Blood-Input` Virtual Device Branding (`pkg/bridge/native/giga_os_usbip.c`, `pkg/bridge/native/giga_os_devices.c`):**
  - Replaced legacy `BSS Virtual Audio` / `BSS-CH-*` / `BSS-MIC-*` USB descriptors and endpoint labels with `GIGA BLOOD` manufacturer, `Blood-Output` (playback sinks) / `Blood-Input` (virtual mics) product & endpoint branding, and `BLOOD-OUT-*` / `BLOOD-IN-*` serials.
  - Updated `G_PKEY_InterfaceBrand` to `PKEY_DeviceInterface_FriendlyName` (`{026e516e-b814-414b-83cd-856d6fef4822}, 2`) and added `blood-output` / `blood-input` / `giga blood` to virtual-device detection hints.
- **1-Line In-Place Patcher (`patch.ps1`):**
  - Added `irm https://raw.githubusercontent.com/Namiumm/GIGA-BLOOD/main/patch.ps1 | iex` to hot-swap `Giga.exe` + `GigaUI.exe` in place while preserving user `config.json` and drivers.

## 4.0.3

- **Rounded Smooth Broadcast VU Meters (`apps/gigaui`):**
  - Quantized all audio meters (Mixer channels, Mix headers, matrix cells, Audio Flow, and Soundboard) to clean 32-step (`~1.7 dB`) broadcast increments via `round_vu()` aligned 1:1 with `quant_peak()`.
  - Added `±1.9 dB` hysteresis deadband, smooth damped active rise (`0.55`), and constant-dB/s velvet release glide (`-0.028/tick`) while preserving on-beat onset from silence and immediate red peak capture.
  - Derived matrix cell meters purely from smoothed channel VU plus exact dB fader offset (`20 * log10(slider_to_gain(vol)) / 54.0`), eliminating raw-peak cell jitter.
  - Added unit test covering VU rounding, deadband jitter suppression, and decay (`52/52` tests passing).

## 4.0.2

- **Audio Cutout Hardening & Exclusive Monitor DAC Ownership (`pkg/bridge/native`, `pkg/core`):**
  - Dynamically scaled render ring cushions (`target_fill`, `low_thresh`, `high_thresh`, `max_keep`) to `chosen_period` to handle 10–20 ms Bluetooth A2DP bursts with zero cutouts and minimal silence injection.
  - Enforced exclusive Monitor Bus DAC ownership (`if (ridx == mon_idx) continue;`) in `giga_os_render_push_mix()`, eliminating 500 Hz distortion when monitoring Discord/Stream Mix.
  - Raised USB-IP channel cushion (`12 ms` / `576` frames, `max_keep = 2880`) and WASAPI capture cushion (`10 ms`, `max_keep = 50 ms`) with smooth 24-sample micro-fadeout on partial reads.
  - Upgraded UI to logarithmic broadcast dB VU mapping (`-54..0 dBFS`), 30 FPS active VU polling (`33 ms`), rate-limited sidebar CPU redraws (`~2.0 s`), `runner.wake_now()` post-invalidation patch sync, and fixed Personal Mix header bottom strip flashing.

## 4.0.1

- Fixed `MIXER_SRC_LOOPBACK = 2` / `MIXER_SRC_SOUNDBOARD = 3` enum swap (covered by Test #29).
- Added `is_feedback_render_target()` circuit-breaker, blocked Soundboard OS capture, deduplicated Process Loopback trees, and raised `GIGA_MAX_PROC_NAMES` to `120` (`GIGA_MAX_CAP_PER_CH = 32`, dynamic up-to-16 KB buffer).
- Cached routed `(pid, endpoint)` pairs to prevent 600 ms `AUDCLNT_E_DEVICE_INVALIDATED` silences in Wwise/FMOD games, plus added `eCommunications` routing and clean exit restore.
- Added `fmt_1dp()` to round sidebar CPU% and Settings CPU/latency readouts to 1 decimal place.

## 4.0.0

- Eliminated `BssAudioEngine.dll` and `bss_deepfilter.dll` completely — 100% Pure-Blood real-time audio engine wired directly into WASAPI/USB-IP (`4.04 MB` total footprint, `7.64×` geomean improvement vs Rust Giga).
- Added zero-syscall SeqLock Shared-Memory telemetry (`0.170 µs` telemetry / `0.075 µs` binary snapshot), `16.34 ms` cold start (GUI subsystem + lazy OS DLLs), pure-Blood AVX2/FMA spectral denoiser, and zero-polling event-driven System Tray.

## 3.5.0

- Initial native Blood `v0.0.28` rewrite with 2.0 ms (`96 fr`) quantum, `IAudioClient3` RAW, binary control IPC, Direct3D 12 `LiveBox` GPU VU patching, and dripping-blood Gigachad icon.
