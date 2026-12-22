use crate::config::*;
use crate::ffi::{self, *};
use crate::win32::{self, HotkeySpec, InstalledApp};
use std::collections::{HashMap, HashSet};
use std::os::windows::process::CommandExt;
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::mpsc::{self, Receiver, TryRecvError};
use std::sync::Mutex;
use std::time::{Duration, Instant};

// Serializes all hardware sidetone COM calls across background threads and drops stale commands/replies
static SIDETONE_COM_LOCK: Mutex<()> = Mutex::new(());
static SIDETONE_LATEST_SEQ: AtomicU64 = AtomicU64::new(0);
// Bumped whenever the user renames/removes a channel or mix or imports a profile so delayed bss-rebrand aborts
static REBRAND_GEN: AtomicU64 = AtomicU64::new(0);

#[inline]
fn bump_rebrand_gen() {
    REBRAND_GEN.fetch_add(1, Ordering::AcqRel);
}

#[derive(Clone, Debug)]
pub struct VirtualMicPair {
    pub render_id: String,
    pub render_name: String,
    pub capture_id: String,
    pub capture_name: String,
    pub driver_tag: String,
}

#[derive(Clone, Debug)]
pub struct ScannedVst {
    pub name: String,
    pub vendor: String,
    pub path: String,
    pub cid: String,
}

#[derive(Clone, Debug)]
pub enum HotkeyAction {
    ChannelMute(i32),
    MixMute(i32),
    SoundPad(i32),
    StopAllSounds,
    CycleMonitorMix,
}

pub struct BgInitResult {
    pub devices: Vec<AudioDeviceInfo>,
    pub sessions: Vec<AudioSessionInfo>,
    pub policy_ok: bool,
    pub usb_driver_ok: bool,
    pub monitor_sidetone_state: i32,
}

pub struct AudioController {
    pub config: MixerConfig,
    pub devices: Vec<AudioDeviceInfo>,
    pub virtual_pairs: Vec<VirtualMicPair>,
    pub sessions: Vec<AudioSessionInfo>,
    pub installed_apps: Vec<InstalledApp>,
    pub channel_meters: HashMap<i32, BssChannelMeters>,
    pub mix_meters: HashMap<i32, BssMixMeters>,
    pub channel_smooth_levels: HashMap<i32, f32>,
    pub mix_smooth_levels: HashMap<i32, f32>,
    pub pad_states: HashMap<i32, BssSoundPadState>,
    pub telemetry: BssEngineTelemetry,
    pub policy_config_supported: bool,
    pub usb_mic_driver_available: bool,
    pub active_usb_mics: i32,
    pub active_usb_ch_sinks: i32,
    pub usb_mic_endpoints: HashMap<i32, String>,
    pub usb_ch_endpoints: HashMap<i32, String>,
    pub failed_hotkeys: Vec<String>,
    pub failed_hotkey_ids: Vec<i32>,
    pub sidebar_sync_needed: bool,
    pub process_memory_mb: f64,
    pub process_cpu_percent: f32,
    cpu_monitor: win32::ProcessCpuMonitor,
    pub engine_ready: bool,

    // FX Clipboard
    pub copied_dsp: Option<DspConfigModel>,
    pub copied_vst_slots: Option<Vec<VstSlotModel>>,

    // VST3 scan cache + async receiver
    pub scanned_vsts: Option<Vec<ScannedVst>>,
    vst_rx: Option<Receiver<Vec<ScannedVst>>>,

    // Hotkey map
    pub hotkey_actions: HashMap<i32, HotkeyAction>,
    pub hotkeys_dirty: bool,

    // Background init & app scanner receivers
    init_rx: Option<Receiver<BgInitResult>>,
    apps_rx: Option<Receiver<Vec<InstalledApp>>>,
    sessions_rx: Option<Receiver<Vec<AudioSessionInfo>>>,
    dev_refresh_rx: Option<Receiver<(Vec<AudioDeviceInfo>, Vec<AudioSessionInfo>)>>,
    pending_dev_refresh_at: Option<Instant>,
    driver_install_rx: Option<Receiver<bool>>,
    pub driver_installing: bool,
    pub driver_install_note: String,
    pub monitor_sidetone_state: i32, // -1 = none, 0 = live/unmuted, 1 = muted
    sidetone_seq: u64,
    sidetone_rx: Option<Receiver<(u64, i32)>>,

    last_device_seq: u64,
    last_session_poll: Instant,
    last_ram_poll: Instant,
    last_meter_tick: Instant,
    save_pending: bool,
    last_dirty_at: Instant,
    pending_ch_usb_renames: HashMap<i32, String>,
    last_ch_rename_at: Instant,
    pending_mix_renames: HashMap<i32, String>,
    last_mix_rename_at: Instant,
    pub any_meter_active: bool,
}

/// Starts the C++20 audio engine and pushes live monitor/channel/mix routing IMMEDIATELY
/// on a background thread BEFORE the OpenGL window is even created (eliminates audible startup delay!).
pub fn spawn_audio_bootstrap(initial_cfg: Option<MixerConfig>) -> (MixerConfig, Receiver<BgInitResult>) {
    let cfg = initial_cfg.unwrap_or_else(|| create_default_config(&[]));
    let sample_rate = cfg.settings.sample_rate;
    let buffer_frames = cfg.settings.buffer_frames;
    let cfg_clone = cfg.clone();

    let (init_tx, init_rx) = mpsc::channel();
    std::thread::Builder::new()
        .name("bss-bg-init".into())
        .spawn(move || {
            // PHASE 1: LIVE AUDIO FIRST (~5ms FFI calls -> sound starts pumping BEFORE UI appears!)
            unsafe { bss_engine_init(sample_rate, buffer_frames) };

            // Snapshot real physical devices BEFORE attaching USB virtual mics so fresh installs OR
            // stale/replugged monitor/mic endpoint GUIDs auto-heal to active physical devices immediately!
            let mut boot_cfg = cfg_clone;
            let pre_devs = ffi::enum_devices();
            let monitor_alive = !boot_cfg.monitor_device_id.is_empty()
                && pre_devs.iter().any(|d| !d.is_capture && d.id.eq_ignore_ascii_case(&boot_cfg.monitor_device_id));
            if !monitor_alive {
                if let Some(d) = pre_devs
                    .iter()
                    .find(|d| !d.is_capture && d.is_default && !d.is_virtual && !is_bss_virtual_device(d))
                    .or_else(|| pre_devs.iter().find(|d| !d.is_capture && !d.is_virtual && !is_bss_virtual_device(d)))
                {
                    let prev_mon = boot_cfg.monitor_device_id.clone();
                    boot_cfg.monitor_device_id = d.id.clone();
                    if let Some(pm) = boot_cfg.mixes.iter_mut().find(|m| m.id == boot_cfg.monitor_mix_id || m.id == 1) {
                        if pm.output_device_ids.is_empty()
                            || (pm.output_device_ids.len() == 1 && pm.output_device_ids[0].eq_ignore_ascii_case(&prev_mon))
                        {
                            pm.output_device_ids = vec![d.id.clone()];
                        }
                    }
                }
            }
            if boot_cfg.channels.iter().any(|c| c.source_type == 1 && c.device_id.is_empty()) {
                if let Some(mic) = pre_devs
                    .iter()
                    .find(|d| d.is_capture && d.is_default && !d.is_virtual && !is_bss_virtual_device(d))
                    .or_else(|| pre_devs.iter().find(|d| d.is_capture && !d.is_virtual && !is_bss_virtual_device(d)))
                {
                    for ch in &mut boot_cfg.channels {
                        if ch.source_type == 1 && ch.device_id.is_empty() {
                            ch.device_id = mic.id.clone();
                        }
                    }
                }
            }

            sync_audio_routing_fast(&boot_cfg);

            // PHASE 2: Secondary initialization (USB mics, VST3 plugins, soundboard decode, UI device lists)
            let usb_driver_ok = unsafe { bss_usb_mic_driver_available() != 0 };
            sync_secondary_assets(&boot_cfg, usb_driver_ok);

            let devices = ffi::enum_devices();
            let policy_ok = unsafe { bss_test_policy_config() != 0 };
            let sessions = ffi::enum_sessions();

            // Automatically mute USB microphone hardware sidetone when monitoring through a mic's 3.5mm jack
            if boot_cfg.settings.auto_mute_hardware_sidetone && !boot_cfg.monitor_device_id.is_empty() {
                ffi::set_device_sidetone_muted(&boot_cfg.monitor_device_id, true);
            }
            let monitor_sidetone_state = ffi::get_device_sidetone_state(&boot_cfg.monitor_device_id);

            // Self-heal Windows Startup Run + StartupApproved registry entry when enabled
            if boot_cfg.settings.launch_on_startup {
                win32::set_launch_on_startup(true, boot_cfg.settings.start_minimized);
            }

            let _ = init_tx.send(BgInitResult {
                devices,
                sessions,
                policy_ok,
                usb_driver_ok,
                monitor_sidetone_state,
            });
        })
        .ok();

    (cfg, init_rx)
}

impl AudioController {
    pub fn new(cfg: MixerConfig, init_rx: Receiver<BgInitResult>) -> Self {
        // Installed apps list is scanned lazily on first Channel Inspector open (zero startup CPU/RAM!)
        let now = Instant::now();
        let mut ctrl = Self {
            config: cfg,
            devices: Vec::new(),
            virtual_pairs: Vec::new(),
            sessions: Vec::new(),
            installed_apps: Vec::new(),
            channel_meters: HashMap::new(),
            mix_meters: HashMap::new(),
            channel_smooth_levels: HashMap::new(),
            mix_smooth_levels: HashMap::new(),
            pad_states: HashMap::new(),
            telemetry: BssEngineTelemetry::default(),
            policy_config_supported: false,
            usb_mic_driver_available: false,
            active_usb_mics: 0,
            active_usb_ch_sinks: 0,
            usb_mic_endpoints: HashMap::new(),
            usb_ch_endpoints: HashMap::new(),
            failed_hotkeys: Vec::new(),
            failed_hotkey_ids: Vec::new(),
            sidebar_sync_needed: false,
            process_memory_mb: win32::get_process_memory_mb(),
            process_cpu_percent: 0.0,
            cpu_monitor: win32::ProcessCpuMonitor::new(),
            engine_ready: false,
            copied_dsp: None,
            copied_vst_slots: None,
            scanned_vsts: None,
            vst_rx: None,
            hotkey_actions: HashMap::new(),
            hotkeys_dirty: true,
            init_rx: Some(init_rx),
            apps_rx: None,
            sessions_rx: None,
            dev_refresh_rx: None,
            pending_dev_refresh_at: None,
            driver_install_rx: None,
            driver_installing: false,
            driver_install_note: String::new(),
            monitor_sidetone_state: -1,
            sidetone_seq: 0,
            sidetone_rx: None,
            last_device_seq: 0,
            last_session_poll: now,
            last_ram_poll: now,
            last_meter_tick: now,
            save_pending: false,
            last_dirty_at: now,
            pending_ch_usb_renames: HashMap::new(),
            last_ch_rename_at: now,
            pending_mix_renames: HashMap::new(),
            last_mix_rename_at: now,
            any_meter_active: false,
        };
        ctrl.rebuild_hotkey_map();
        ctrl
    }

    pub fn refresh_usb_counts(&mut self) {
        self.active_usb_mics = unsafe { bss_usb_mic_active_count() };
        self.active_usb_ch_sinks = unsafe { bss_usb_ch_active_count() };
        self.usb_mic_endpoints.clear();
        for m in &self.config.mixes {
            if m.use_usb_virtual_mic {
                let ep = ffi::usb_mic_get_endpoint(m.id);
                if !ep.is_empty() {
                    self.usb_mic_endpoints.insert(m.id, ep);
                }
            }
        }
        self.usb_ch_endpoints.clear();
        for ch in &self.config.channels {
            if channel_uses_virtual_playback(ch.source_type) {
                let ep = ffi::usb_ch_get_endpoint(ch.id);
                if !ep.is_empty() {
                    self.usb_ch_endpoints.insert(ch.id, ep);
                }
            }
        }
    }

    pub fn cached_usb_mic_endpoint(&self, mix_id: i32) -> &str {
        self.usb_mic_endpoints.get(&mix_id).map(|s| s.as_str()).unwrap_or("")
    }

    pub fn cached_usb_ch_endpoint(&self, ch_id: i32) -> &str {
        self.usb_ch_endpoints.get(&ch_id).map(|s| s.as_str()).unwrap_or("")
    }

    pub fn tick(&mut self, ui_visible: bool, need_sessions: bool, fx_rack_open: bool, poll_meters: bool) {
        // 1. Check background engine init completion
        if let Some(rx) = &self.init_rx {
            match rx.try_recv() {
            Ok(res) => {
                self.devices = res.devices;
                self.virtual_pairs = detect_virtual_mic_pairs(&self.devices);
                self.sessions = res.sessions;
                self.policy_config_supported = res.policy_ok;
                self.usb_mic_driver_available = res.usb_driver_ok;
                self.monitor_sidetone_state = res.monitor_sidetone_state;
                self.last_device_seq = unsafe { bss_get_device_change_seq() };
                self.engine_ready = true;
                self.init_rx = None;

                // Ensure monitor device, Personal Mix output, & default mic are valid on fresh PCs
                // AND auto-heal if a saved monitor device was unplugged or changed USB ports!
                let mut populated_fresh = false;
                let mon_is_live = !self.config.monitor_device_id.is_empty()
                    && self
                        .devices
                        .iter()
                        .any(|d| !d.is_capture && d.id.eq_ignore_ascii_case(&self.config.monitor_device_id));
                if !mon_is_live {
                    if let Some(def_out_id) = self
                        .devices
                        .iter()
                        .find(|d| !d.is_capture && d.is_default && !d.is_virtual && !is_bss_virtual_device(d))
                        .or_else(|| self.devices.iter().find(|d| !d.is_capture && !d.is_virtual && !is_bss_virtual_device(d)))
                        .map(|d| d.id.clone())
                    {
                        self.select_monitor_device(def_out_id);
                        populated_fresh = true;
                    }
                }
                if let Some(def_mic) = self
                    .devices
                    .iter()
                    .find(|d| d.is_capture && d.is_default && !d.is_virtual && !is_bss_virtual_device(d))
                    .or_else(|| self.devices.iter().find(|d| d.is_capture && !d.is_virtual && !is_bss_virtual_device(d)))
                    .map(|d| d.id.clone())
                {
                    let mut mic_ids_to_sync = Vec::new();
                    for ch in &mut self.config.channels {
                        if ch.source_type == 1 {
                            let bound_to_bss_virt = !ch.device_id.is_empty()
                                && self.devices.iter().any(|d| d.id.eq_ignore_ascii_case(&ch.device_id) && is_bss_virtual_device(d));
                            if ch.device_id.is_empty() || bound_to_bss_virt {
                                ch.device_id = def_mic.clone();
                                mic_ids_to_sync.push(ch.id);
                            }
                        }
                    }
                    for cid in mic_ids_to_sync {
                        self.sync_channel_to_engine(cid);
                        populated_fresh = true;
                    }
                }
                if populated_fresh {
                    self.mark_dirty();
                }

                self.migrate_legacy_cables_to_usb_mics();
                self.apply_smart_switch_if_needed();
                self.refresh_usb_counts();
                // Run virtual cable/endpoint branding on a background thread so UI never blocks!
                if self.config.settings.auto_rename_virtual_mics {
                    let usb_ok = self.usb_mic_driver_available;
                    let mixes: Vec<(i32, String, bool, Vec<String>)> = self.config.mixes.iter()
                        .map(|m| (m.id, m.name.clone(), m.use_usb_virtual_mic, m.output_device_ids.clone()))
                        .collect();
                    let chs: Vec<(i32, String, i32)> = self.config.channels.iter()
                        .map(|c| (c.id, c.name.clone(), c.source_type))
                        .collect();
                    let vpairs = self.virtual_pairs.clone();
                    let rebrand_gen = REBRAND_GEN.load(Ordering::Acquire);
                    std::thread::Builder::new()
                        .name("bss-rebrand".into())
                        .spawn(move || {
                            std::thread::sleep(Duration::from_millis(1200));
                            if REBRAND_GEN.load(Ordering::Acquire) != rebrand_gen {
                                return;
                            }
                            for (mid, mname, use_usb, outs) in &mixes {
                                if REBRAND_GEN.load(Ordering::Acquire) != rebrand_gen {
                                    return;
                                }
                                if *use_usb {
                                    let wn = to_wide_null(mname);
                                    unsafe { bss_usb_mic_rename_for_mix(*mid, wn.as_ptr()) };
                                }
                                for out_id in outs {
                                    if let Some(pair) = vpairs.iter().find(|p| p.render_id.eq_ignore_ascii_case(out_id)) {
                                        let rdesc = format!("{} Cable Sink", mname);
                                        ffi::rename_audio_endpoint(&pair.capture_id, mname, "BSS Virtual Audio");
                                        ffi::rename_audio_endpoint(&pair.render_id, &rdesc, "BSS Legacy Cable");
                                    }
                                }
                            }
                            if usb_ok {
                                for (cid, cname, stype) in &chs {
                                    if REBRAND_GEN.load(Ordering::Acquire) != rebrand_gen {
                                        return;
                                    }
                                    if channel_uses_virtual_playback(*stype) {
                                        let wn = to_wide_null(cname);
                                        unsafe { bss_usb_ch_rename(*cid, wn.as_ptr()) };
                                    }
                                }
                            }
                        })
                        .ok();
                }
            }
            Err(TryRecvError::Disconnected) => {
                self.init_rx = None;
                self.engine_ready = true;
            }
            Err(TryRecvError::Empty) => {}
            }
        }

        // 1b. Check async elevated Virtual Audio Driver install completion
        if let Some(rx) = &self.driver_install_rx {
            match rx.try_recv() {
            Ok(installed) => {
                self.driver_install_rx = None;
                self.driver_installing = false;
                self.usb_mic_driver_available = installed;
                if installed {
                    self.driver_install_note = "Virtual Audio Driver installed! Attaching BSS virtual microphones & channel outputs...".into();
                    self.refresh_devices_now();
                    self.migrate_legacy_cables_to_usb_mics();
                    let usb_mix_ids: Vec<i32> = self
                        .config
                        .mixes
                        .iter()
                        .filter(|m| m.use_usb_virtual_mic)
                        .map(|m| m.id)
                        .collect();
                    for mid in usb_mix_ids {
                        self.sync_mix_to_engine(mid);
                    }
                    let sink_ch_ids: Vec<i32> = self
                        .config
                        .channels
                        .iter()
                        .filter(|c| channel_uses_virtual_playback(c.source_type))
                        .map(|c| c.id)
                        .collect();
                    for cid in sink_ch_ids {
                        self.sync_channel_to_engine(cid);
                    }
                    self.refresh_usb_counts();
                } else {
                    self.driver_install_note = "Driver install was cancelled or failed. Click Install Driver again and accept the UAC prompt.".into();
                }
            }
            Err(TryRecvError::Disconnected) => {
                self.driver_install_rx = None;
                self.driver_installing = false;
                self.driver_install_note = "Driver install exited unexpectedly. Please try again.".into();
            }
            Err(TryRecvError::Empty) => {}
            }
        }

        // 2. Check background installed apps scan
        if let Some(rx) = &self.apps_rx {
            match rx.try_recv() {
                Ok(apps) => {
                    self.installed_apps = apps;
                    self.apps_rx = None;
                }
                Err(TryRecvError::Disconnected) => {
                    self.apps_rx = None;
                }
                Err(TryRecvError::Empty) => {}
            }
        }

        // 3. Check async VST3 scan & hardware sidetone probe completion
        if let Some(rx) = &self.vst_rx {
            match rx.try_recv() {
                Ok(vsts) => {
                    self.scanned_vsts = Some(vsts);
                    self.vst_rx = None;
                }
                Err(TryRecvError::Disconnected) => {
                    self.vst_rx = None;
                }
                Err(TryRecvError::Empty) => {}
            }
        }
        if let Some(rx) = &self.sidetone_rx {
            match rx.try_recv() {
                Ok((seq, st)) => {
                    if seq == self.sidetone_seq {
                        self.monitor_sidetone_state = st;
                        self.sidetone_rx = None;
                    }
                }
                Err(TryRecvError::Disconnected) => {
                    self.sidetone_rx = None;
                }
                Err(TryRecvError::Empty) => {}
            }
        }

        if !self.engine_ready {
            return;
        }

        // 4. Event-driven device hot-plug check (debounced 350ms + async background COM scan -> ZERO UI freeze during USB PnP!)
        let now = Instant::now();
        let seq = unsafe { bss_get_device_change_seq() };
        if seq != self.last_device_seq {
            self.last_device_seq = seq;
            self.pending_dev_refresh_at = Some(now);
            self.refresh_usb_counts();
        }
        if let Some(t) = self.pending_dev_refresh_at {
            if self.dev_refresh_rx.is_none() && now.duration_since(t) >= Duration::from_millis(350) {
                self.pending_dev_refresh_at = None;
                self.start_async_device_refresh();
            }
        }
        if let Some(rx) = &self.dev_refresh_rx {
            match rx.try_recv() {
                Ok((devs, sessions)) => {
                    self.dev_refresh_rx = None;
                    self.devices = devs;
                    self.virtual_pairs = detect_virtual_mic_pairs(&self.devices);
                    self.sessions = sessions;
                    self.apply_smart_switch_if_needed();
                    self.refresh_usb_counts();
                    let auto_mute = self.config.settings.auto_mute_hardware_sidetone;
                    self.refresh_monitor_sidetone_async(auto_mute);
                }
                Err(TryRecvError::Disconnected) => {
                    self.dev_refresh_rx = None;
                }
                Err(TryRecvError::Empty) => {}
            }
        }

        // 5. Async session polling & lightweight telemetry (zero synchronous COM stutters on UI thread!)
        if let Some(rx) = &self.sessions_rx {
            match rx.try_recv() {
                Ok(sessions) => {
                    self.sessions = sessions;
                    self.sessions_rx = None;
                }
                Err(TryRecvError::Disconnected) => {
                    self.sessions_rx = None;
                }
                Err(TryRecvError::Empty) => {}
            }
        }
        let session_interval = if need_sessions {
            Duration::from_millis(1800)
        } else {
            Duration::from_secs(6)
        };
        if ui_visible && now.duration_since(self.last_session_poll) >= session_interval {
            self.last_session_poll = now;
            if need_sessions && self.sessions_rx.is_none() {
                let (tx, rx) = mpsc::channel();
                self.sessions_rx = Some(rx);
                std::thread::Builder::new()
                    .name("bss-sess-poll".into())
                    .spawn(move || {
                        let _ = tx.send(ffi::enum_sessions());
                    })
                    .ok();
            }
            let mut tel = BssEngineTelemetry::default();
            if unsafe { bss_engine_get_telemetry(&mut tel) != 0 } {
                self.telemetry = tel;
            }
        }
        if ui_visible && now.duration_since(self.last_ram_poll) >= Duration::from_secs(2) {
            self.last_ram_poll = now;
            self.process_memory_mb = win32::get_process_memory_mb();
            self.process_cpu_percent = self.cpu_monitor.sample();
            self.refresh_usb_counts();
            let mut tel = BssEngineTelemetry::default();
            if unsafe { bss_engine_get_telemetry(&mut tel) != 0 } {
                self.telemetry = tel;
            }
        }

        // 6. Real-time meters with silky frame-rate-independent perceptual dB ballistics!
        if ui_visible && poll_meters {
            let dt = now.duration_since(self.last_meter_tick).as_secs_f32().clamp(0.001, 0.10);
            self.last_meter_tick = now;
            // Smooth 28ms rise / 170ms butter-smooth fall in perceptual dB space (0.0..=1.0)
            let rise_alpha = 1.0 - (-dt / 0.028).exp();
            let fall_alpha = 1.0 - (-dt / 0.170).exp();
            let lin_to_norm = |lin: f32| -> f32 {
                if lin <= 0.0018 {
                    0.0
                } else {
                    ((20.0 * lin.min(1.2).log10() + 54.0) / 54.0).clamp(0.0, 1.0)
                }
            };

            let mut ch_buf = [BssChannelMeters::default(); 32];
            let cn = (unsafe { bss_get_channel_meters(ch_buf.as_mut_ptr(), 32) }.max(0) as usize).min(ch_buf.len());
            let mut active = false;
            self.channel_meters.clear();
            for m in &ch_buf[..cn] {
                let raw_peak = m.post_peak_l.max(m.post_peak_r);
                // Blend peak + RMS for rich, steady pro-mixer response without spiky flicker
                let blended = (raw_peak * 0.68 + m.rms * 0.55).min(1.2);
                let target = lin_to_norm(blended);
                let prev = *self.channel_smooth_levels.get(&m.channel_id).unwrap_or(&0.0);
                let next = if target > prev {
                    prev + (target - prev) * rise_alpha
                } else {
                    prev + (target - prev) * fall_alpha
                };
                let final_lvl = if next < 0.004 && target == 0.0 { 0.0 } else { next };
                self.channel_smooth_levels.insert(m.channel_id, final_lvl);
                // Only keep UI redrawing for pre-fader mic floor when FX Studio is actually open!
                // On the main Mixer, only rendered post-fader bars should drive repaint rate.
                if final_lvl > 0.004 || raw_peak > 0.007 || (fx_rack_open && m.pre_peak_l > 0.007) {
                    active = true;
                }
                self.channel_meters.insert(m.channel_id, *m);
            }

            let mut mx_buf = [BssMixMeters::default(); 16];
            let mn = (unsafe { bss_get_mix_meters(mx_buf.as_mut_ptr(), 16) }.max(0) as usize).min(mx_buf.len());
            self.mix_meters.clear();
            for m in &mx_buf[..mn] {
                let raw_peak = m.peak_l.max(m.peak_r);
                let blended = (raw_peak * 0.68 + m.rms * 0.55).min(1.2);
                let target = lin_to_norm(blended);
                let prev = *self.mix_smooth_levels.get(&m.mix_id).unwrap_or(&0.0);
                let next = if target > prev {
                    prev + (target - prev) * rise_alpha
                } else {
                    prev + (target - prev) * fall_alpha
                };
                let final_lvl = if next < 0.004 && target == 0.0 { 0.0 } else { next };
                self.mix_smooth_levels.insert(m.mix_id, final_lvl);
                if final_lvl > 0.004 || raw_peak > 0.007 {
                    active = true;
                }
                self.mix_meters.insert(m.mix_id, *m);
            }

            let mut pad_buf = [BssSoundPadState::default(); 64];
            let pn = (unsafe { bss_soundboard_get_states(pad_buf.as_mut_ptr(), 64) }.max(0) as usize).min(pad_buf.len());
            self.pad_states.clear();
            for p in &pad_buf[..pn] {
                if p.is_playing != 0 {
                    active = true;
                }
                self.pad_states.insert(p.pad_id, *p);
            }
            self.any_meter_active = active;
        } else {
            self.any_meter_active = false;
        }

        // 7. Debounced channel & mix USB endpoint renames (400ms after last keystroke -> zero COM stutter while typing!)
        if !self.pending_ch_usb_renames.is_empty() && now.duration_since(self.last_ch_rename_at) >= Duration::from_millis(400) {
            let pending: Vec<(i32, String)> = self.pending_ch_usb_renames.drain().collect();
            for (cid, name) in pending {
                if self.usb_mic_driver_available
                    && self
                        .config
                        .channels
                        .iter()
                        .any(|c| c.id == cid && channel_uses_virtual_playback(c.source_type))
                {
                    let wn = to_wide_null(&name);
                    unsafe { bss_usb_ch_rename(cid, wn.as_ptr()) };
                }
            }
        }
        if !self.pending_mix_renames.is_empty() && now.duration_since(self.last_mix_rename_at) >= Duration::from_millis(400) {
            let pending: Vec<(i32, String)> = self.pending_mix_renames.drain().collect();
            for (mid, _name) in pending {
                if self.config.mixes.iter().any(|m| m.id == mid) {
                    self.sync_mix_to_engine(mid);
                }
            }
        }

        // 8. Debounced auto-save (600ms after last edit; also captures any live VST3 state tweaks!)
        if self.save_pending && now.duration_since(self.last_dirty_at) >= Duration::from_millis(600) {
            self.save_pending = false;
            if self.engine_ready && self.config.channels.iter().any(|c| !c.vst_slots.is_empty()) {
                self.snapshot_vst3_states();
            }
            save_config(&self.config);
        }
    }

    /// Returns the silky smoothed perceptual meter level (0.0..=1.0) for a channel.
    pub fn smooth_channel_level(&self, ch_id: i32) -> f32 {
        *self.channel_smooth_levels.get(&ch_id).unwrap_or(&0.0)
    }

    /// Returns the silky smoothed perceptual meter level (0.0..=1.0) for a mix.
    pub fn smooth_mix_level(&self, mix_id: i32) -> f32 {
        *self.mix_smooth_levels.get(&mix_id).unwrap_or(&0.0)
    }

    pub fn mark_dirty(&mut self) {
        self.save_pending = true;
        self.last_dirty_at = Instant::now();
    }

    pub fn snapshot_vst3_states(&mut self) {
        if !self.engine_ready {
            return;
        }
        for ch in &mut self.config.channels {
            for vst in &mut ch.vst_slots {
                let s = ffi::vst3_get_state(ch.id, vst.slot_index);
                if !s.is_empty() {
                    vst.state_b64 = s;
                }
            }
        }
    }

    pub fn save_now(&mut self) {
        self.save_pending = false;
        self.snapshot_vst3_states();
        save_config(&self.config);
    }

    pub fn ensure_installed_apps_scanned(&mut self) {
        if !self.installed_apps.is_empty() || self.apps_rx.is_some() {
            return;
        }
        let (apps_tx, apps_rx) = mpsc::channel();
        self.apps_rx = Some(apps_rx);
        std::thread::Builder::new()
            .name("bss-apps-scan".into())
            .spawn(move || {
                let apps = win32::scan_installed_apps();
                let _ = apps_tx.send(apps);
            })
            .ok();
    }

    pub fn start_async_device_refresh(&mut self) {
        if self.dev_refresh_rx.is_some() {
            return;
        }
        let (tx, rx) = mpsc::channel();
        self.dev_refresh_rx = Some(rx);
        std::thread::Builder::new()
            .name("bss-dev-refresh".into())
            .spawn(move || {
                let devs = ffi::enum_devices();
                let sessions = ffi::enum_sessions();
                let _ = tx.send((devs, sessions));
            })
            .ok();
    }

    pub fn refresh_devices_now(&mut self) {
        self.start_async_device_refresh();
    }

    pub fn start_driver_install(&mut self) {
        if self.driver_installing || self.driver_install_rx.is_some() {
            return;
        }
        self.driver_installing = true;
        self.driver_install_note = "Waiting for Administrator approval to install Virtual Audio Driver...".into();
        let (tx, rx) = mpsc::channel();
        self.driver_install_rx = Some(rx);
        std::thread::Builder::new()
            .name("bss-drv-install".into())
            .spawn(move || {
                let _ = win32::install_usb_mic_driver_elevated();
                std::thread::sleep(Duration::from_millis(600));
                let ok = unsafe { bss_usb_mic_driver_available() != 0 };
                let _ = tx.send(ok);
            })
            .ok();
    }

    /// Restores legacy virtual cable endpoint names back to clean neutral names so freed VB-Cables
    /// no longer clutter Discord's Output Device picker as "Discord Mix Input (BSS Virtual Audio)".
    pub fn unbrand_legacy_cable(&self, render_id: &str) {
        if let Some(pair) = self.virtual_pairs.iter().find(|p| p.render_id.eq_ignore_ascii_case(render_id)) {
            let tag = if pair.driver_tag.is_empty() || pair.driver_tag.eq_ignore_ascii_case("BSS Virtual Audio") {
                "Virtual Audio Cable"
            } else {
                &pair.driver_tag
            };
            ffi::rename_audio_endpoint(&pair.render_id, "CABLE Input (Legacy)", tag);
            ffi::rename_audio_endpoint(&pair.capture_id, "CABLE Output (Legacy)", tag);
        }
    }

    /// Automatically upgrades non-Personal mixes from legacy 2-way VB-Cables to Capture-Only
    /// Direct BSS Virtual USB Mics whenever the WHQL USB driver is ready.
    /// Eliminates bogus "Discord Mix Input" devices appearing in Discord's Output Device dropdown!
    pub fn migrate_legacy_cables_to_usb_mics(&mut self) {
        if !self.usb_mic_driver_available {
            return;
        }
        let mut to_sync = Vec::new();
        let mut freed_cables = Vec::new();
        for mix in &mut self.config.mixes {
            let is_personal = mix.id == 1 || mix.name.to_ascii_lowercase().contains("personal");
            if is_personal || mix.use_usb_virtual_mic {
                continue;
            }
            let only_legacy_cables = !mix.output_device_ids.is_empty()
                && mix
                    .output_device_ids
                    .iter()
                    .all(|oid| self.virtual_pairs.iter().any(|vp| vp.render_id.eq_ignore_ascii_case(oid)));
            if only_legacy_cables || mix.output_device_ids.is_empty() {
                freed_cables.extend(mix.output_device_ids.drain(..));
                mix.use_usb_virtual_mic = true;
                to_sync.push(mix.id);
            }
        }
        for rid in freed_cables {
            self.unbrand_legacy_cable(&rid);
        }
        for mid in to_sync {
            self.sync_mix_to_engine(mid);
        }
    }

    pub fn rebrand_all_virtual_cables(&self) {
        if !self.config.settings.auto_rename_virtual_mics {
            return;
        }
        // Keep USB mics, USB channel playback sinks, and any manually-bound legacy cable pairs named cleanly
        for mix in &self.config.mixes {
            if mix.use_usb_virtual_mic {
                let wn = to_wide_null(&mix.name);
                unsafe { bss_usb_mic_rename_for_mix(mix.id, wn.as_ptr()) };
            }
            for out_id in &mix.output_device_ids {
                if let Some(pair) = self.virtual_pairs.iter().find(|p| p.render_id.eq_ignore_ascii_case(out_id)) {
                    let render_desc = format!("{} Cable Sink", mix.name);
                    ffi::rename_audio_endpoint(&pair.capture_id, &mix.name, "BSS Virtual Audio");
                    ffi::rename_audio_endpoint(&pair.render_id, &render_desc, "BSS Legacy Cable");
                }
            }
        }
        if self.usb_mic_driver_available {
            for ch in &self.config.channels {
                if channel_uses_virtual_playback(ch.source_type) {
                    let wn = to_wide_null(&ch.name);
                    unsafe { bss_usb_ch_rename(ch.id, wn.as_ptr()) };
                }
            }
        }
    }

    pub fn get_device_name(&self, id: &str) -> String {
        if id.is_empty() {
            return "None".to_string();
        }
        self.devices
            .iter()
            .find(|d| d.id.eq_ignore_ascii_case(id))
            .map(|d| d.name.clone())
            .unwrap_or_else(|| "Disconnected Device".to_string())
    }

    pub fn find_exe_path_for_process(&self, proc_name: &str) -> Option<String> {
        if let Some(s) = self.sessions.iter().find(|s| s.process_name.eq_ignore_ascii_case(proc_name) && !s.exe_path.is_empty()) {
            return Some(s.exe_path.clone());
        }
        self.installed_apps
            .iter()
            .find(|a| a.process_name.eq_ignore_ascii_case(proc_name) && !a.exe_path.is_empty())
            .map(|a| a.exe_path.clone())
    }

    pub fn sync_channel_to_engine(&mut self, ch_id: i32) {
        if let Some(ch) = self.config.channels.iter().find(|c| c.id == ch_id).cloned() {
            let dev = to_wide_null(&ch.device_id);
            let procs = to_wide_null(&ch.process_names.join(";"));
            unsafe {
                bss_channel_upsert(ch.id, ch.source_type, dev.as_ptr(), procs.as_ptr(), ch.master_volume, ch.muted as i32);
                let dsp = ch.dsp.to_native();
                bss_channel_set_dsp(ch.id, &dsp);
                if self.usb_mic_driver_available && channel_uses_virtual_playback(ch.source_type) {
                    let wn = to_wide_null(&ch.name);
                    bss_usb_ch_enable(ch.id, wn.as_ptr());
                } else {
                    bss_usb_ch_disable(ch.id);
                }
            }
        }
        self.mark_dirty();
    }

    pub fn rename_channel(&mut self, ch_id: i32, new_name: String) {
        bump_rebrand_gen();
        let mut should_rename_usb = false;
        let usb_label = if new_name.trim().is_empty() { "Channel".to_string() } else { new_name.clone() };
        if let Some(ch) = self.config.channels.iter_mut().find(|c| c.id == ch_id) {
            ch.name = new_name;
            should_rename_usb = self.usb_mic_driver_available && channel_uses_virtual_playback(ch.source_type);
        }
        if should_rename_usb {
            self.pending_ch_usb_renames.insert(ch_id, usb_label);
            self.last_ch_rename_at = Instant::now();
        } else {
            self.pending_ch_usb_renames.remove(&ch_id);
        }
        self.mark_dirty();
    }

    pub fn rename_mix(&mut self, mix_id: i32, new_name: String) {
        bump_rebrand_gen();
        let usb_label = if new_name.trim().is_empty() { "Mix".to_string() } else { new_name.clone() };
        if let Some(m) = self.config.mixes.iter_mut().find(|m| m.id == mix_id) {
            m.name = new_name;
        }
        self.pending_mix_renames.insert(mix_id, usb_label);
        self.last_mix_rename_at = Instant::now();
        self.mark_dirty();
    }

    pub fn update_channel_volume(&mut self, ch_id: i32, vol: f32, muted: bool) {
        if let Some(ch) = self.config.channels.iter_mut().find(|c| c.id == ch_id) {
            ch.master_volume = vol;
            ch.muted = muted;
            unsafe { bss_channel_set_volume(ch_id, vol, muted as i32) };
            self.mark_dirty();
        }
    }

    pub fn sync_channel_dsp(&mut self, ch_id: i32) {
        if let Some(ch) = self.config.channels.iter().find(|c| c.id == ch_id) {
            let dsp = ch.dsp.to_native();
            unsafe { bss_channel_set_dsp(ch.id, &dsp) };
        }
        self.mark_dirty();
    }

    pub fn add_channel(&mut self, mut ch: ChannelModel) -> i32 {
        let id = self.config.alloc_channel_id();
        ch.id = id;
        let is_capture_mic = ch.source_type == 1;
        self.config.channels.push(ch);

        // Route into BOTH Personal Mix and active monitor mix so newly created channels (e.g. "Discord Call")
        // are immediately audible in Personal Mix even if another mix was temporarily monitored.
        // Capture devices (microphones) start muted in Personal/Monitor mix to prevent mic feedback!
        let default_mid = if self.config.mixes.iter().any(|m| m.id == self.config.monitor_mix_id) {
            self.config.monitor_mix_id
        } else {
            self.config.mixes.first().map(|m| m.id).unwrap_or(1)
        };
        let personal_mid = self
            .config
            .mixes
            .iter()
            .find(|m| m.id == 1 || m.name.to_ascii_lowercase().contains("personal"))
            .map(|m| m.id);
        let mix_ids: Vec<i32> = self.config.mixes.iter().map(|m| m.id).collect();
        for mid in mix_ids {
            let routed = mid == default_mid || personal_mid == Some(mid);
            let cell_muted = is_capture_mic && routed;
            self.config.cells.push(MatrixCellModel {
                channel_id: id,
                mix_id: mid,
                routed,
                volume: 0.80,
                muted: cell_muted,
            });
            unsafe { bss_matrix_set_cell(id, mid, routed as i32, 0.80, cell_muted as i32) };
        }
        self.sync_channel_to_engine(id);
        self.rebuild_hotkey_map();
        id
    }

    pub fn remove_channel(&mut self, ch_id: i32) {
        bump_rebrand_gen();
        self.pending_ch_usb_renames.remove(&ch_id);
        self.config.channels.retain(|c| c.id != ch_id);
        self.config.cells.retain(|c| c.channel_id != ch_id);
        unsafe { bss_channel_remove(ch_id) };
        self.refresh_usb_counts();
        self.rebuild_hotkey_map();
        self.mark_dirty();
    }

    pub fn assign_process_to_channel(&mut self, proc_name: &str, ch_id: i32) {
        let mut affected: Vec<i32> = Vec::new();
        for ch in &mut self.config.channels {
            let before = ch.process_names.len();
            ch.process_names.retain(|p| !p.eq_ignore_ascii_case(proc_name));
            if ch.process_names.len() != before {
                affected.push(ch.id);
            }
        }
        if let Some(ch) = self.config.channels.iter_mut().find(|c| c.id == ch_id) {
            ch.process_names.push(proc_name.to_string());
            if !affected.contains(&ch.id) {
                affected.push(ch.id);
            }
        }
        for id in affected {
            self.sync_channel_to_engine(id);
        }
    }

    pub fn sync_mix_to_engine(&mut self, mix_id: i32) {
        if let Some(mix) = self.config.mixes.iter().find(|m| m.id == mix_id).cloned() {
            let outs = to_wide_null(&mix.output_device_ids.join(";"));
            unsafe {
                bss_mix_upsert(mix.id, mix.master_volume, mix.muted as i32, outs.as_ptr());
                if mix.use_usb_virtual_mic && self.usb_mic_driver_available {
                    let wn = to_wide_null(&mix.name);
                    bss_usb_mic_enable_for_mix(mix.id, wn.as_ptr());
                } else {
                    bss_usb_mic_disable_for_mix(mix.id);
                }
            }
            if self.config.settings.auto_rename_virtual_mics {
                for out_id in &mix.output_device_ids {
                    if let Some(pair) = self.virtual_pairs.iter().find(|p| p.render_id.eq_ignore_ascii_case(out_id)) {
                        let rdesc = format!("{} Cable Sink", mix.name);
                        ffi::rename_audio_endpoint(&pair.capture_id, &mix.name, "BSS Virtual Audio");
                        ffi::rename_audio_endpoint(&pair.render_id, &rdesc, "BSS Legacy Cable");
                    }
                }
            }
        }
        self.refresh_usb_counts();
        self.mark_dirty();
    }

    /// Creates a new Output Mix. Automatically provisions a dedicated Virtual Output:
    /// - Reuses an unused legacy kernel virtual cable if one is available, OR
    /// - Automatically creates a brand-new Direct BSS Virtual USB Microphone (scales past 3 to 16+ outputs!).
    pub fn add_mix(&mut self, name: String, icon_kind: String) -> i32 {
        let id = self.config.alloc_mix_id();

        let used_renders: HashSet<String> = self
            .config
            .mixes
            .iter()
            .flat_map(|m| m.output_device_ids.iter().map(|s| s.to_ascii_lowercase()))
            .collect();

        let free_cable = self
            .virtual_pairs
            .iter()
            .find(|p| !used_renders.contains(&p.render_id.to_ascii_lowercase()))
            .map(|p| p.render_id.clone());

        // Always prefer Capture-Only Direct BSS Virtual USB Mics first (zero bogus playback endpoint
        // in Discord's Output Device dropdown!). Fall back to a free legacy cable only if driver is missing.
        let (output_device_ids, use_usb_virtual_mic) = if self.usb_mic_driver_available {
            (vec![], true)
        } else if let Some(rid) = free_cable {
            (vec![rid], false)
        } else {
            (vec![], true)
        };

        self.config.mixes.push(MixModel {
            id,
            name,
            icon_kind,
            master_volume: 1.0,
            muted: false,
            output_device_ids,
            mute_hotkey: String::new(),
            use_usb_virtual_mic,
        });

        let ch_ids: Vec<i32> = self.config.channels.iter().map(|c| c.id).collect();
        for cid in ch_ids {
            self.config.cells.push(MatrixCellModel {
                channel_id: cid,
                mix_id: id,
                routed: false,
                volume: 0.80,
                muted: false,
            });
            unsafe { bss_matrix_set_cell(cid, id, 0, 0.80, 0) };
        }
        self.sync_mix_to_engine(id);
        self.rebuild_hotkey_map();
        id
    }

    pub fn remove_mix(&mut self, mix_id: i32) {
        if self.config.mixes.len() <= 1 {
            return;
        }
        bump_rebrand_gen();
        self.pending_mix_renames.remove(&mix_id);
        self.config.mixes.retain(|m| m.id != mix_id);
        self.config.cells.retain(|c| c.mix_id != mix_id);
        unsafe { bss_mix_remove(mix_id) };
        self.refresh_usb_counts();
        if self.config.monitor_mix_id == mix_id {
            self.config.monitor_mix_id = self.config.mixes.first().map(|m| m.id).unwrap_or(1);
            self.sync_monitor_to_engine();
        }
        self.rebuild_hotkey_map();
        self.mark_dirty();
    }

    pub fn set_matrix_cell(&mut self, ch_id: i32, mix_id: i32, routed: bool, vol: f32, muted: bool) {
        let cell = self.config.get_or_create_cell_mut(ch_id, mix_id, routed);
        cell.routed = routed;
        cell.volume = vol;
        cell.muted = muted;
        unsafe { bss_matrix_set_cell(ch_id, mix_id, routed as i32, vol, muted as i32) };
        self.mark_dirty();
    }

    pub fn sync_monitor_to_engine(&mut self) {
        let dev = to_wide_null(&self.config.monitor_device_id);
        unsafe {
            bss_set_monitor_routing(
                self.config.monitor_mix_id,
                dev.as_ptr(),
                self.config.monitor_volume,
                self.config.monitor_muted as i32,
            );
        }
        self.mark_dirty();
    }

    pub fn select_monitor_device(&mut self, dev_id: String) {
        let prev = self.config.monitor_device_id.clone();
        self.config.monitor_device_id = dev_id.clone();
        if let Some(personal) = self.config.mixes.iter_mut().find(|m| m.id == 1 || m.name.to_ascii_lowercase().contains("personal")) {
            if personal.output_device_ids.len() <= 1
                && (personal.output_device_ids.is_empty() || personal.output_device_ids[0].eq_ignore_ascii_case(&prev))
            {
                let pid = personal.id;
                personal.output_device_ids = vec![dev_id];
                self.sync_mix_to_engine(pid);
            }
        }
        self.sync_monitor_to_engine();
        let auto_mute = self.config.settings.auto_mute_hardware_sidetone;
        self.refresh_monitor_sidetone_async(auto_mute);
    }

    pub fn refresh_monitor_sidetone_async(&mut self, auto_mute: bool) {
        let dev_id = self.config.monitor_device_id.clone();
        if dev_id.is_empty() {
            self.monitor_sidetone_state = -1;
            return;
        }
        let seq = SIDETONE_LATEST_SEQ.fetch_add(1, Ordering::AcqRel) + 1;
        self.sidetone_seq = seq;
        let (tx, rx) = mpsc::channel();
        self.sidetone_rx = Some(rx);
        std::thread::Builder::new()
            .name("bss-sidetone".into())
            .spawn(move || {
                let _guard = SIDETONE_COM_LOCK.lock().unwrap_or_else(|e| e.into_inner());
                if auto_mute && SIDETONE_LATEST_SEQ.load(Ordering::Acquire) == seq {
                    ffi::set_device_sidetone_muted(&dev_id, true);
                }
                let st = ffi::get_device_sidetone_state(&dev_id);
                let _ = tx.send((seq, st));
            })
            .ok();
    }

    pub fn set_monitor_sidetone_muted(&mut self, muted: bool) {
        let dev_id = self.config.monitor_device_id.clone();
        if dev_id.is_empty() {
            return;
        }
        // Optimistic update for crisp UI feedback, confirmed asynchronously via serialized COM lock
        if self.monitor_sidetone_state >= 0 {
            self.monitor_sidetone_state = if muted { 1 } else { 0 };
        }
        let seq = SIDETONE_LATEST_SEQ.fetch_add(1, Ordering::AcqRel) + 1;
        self.sidetone_seq = seq;
        let (tx, rx) = mpsc::channel();
        self.sidetone_rx = Some(rx);
        std::thread::Builder::new()
            .name("bss-sidetone-set".into())
            .spawn(move || {
                let _guard = SIDETONE_COM_LOCK.lock().unwrap_or_else(|e| e.into_inner());
                ffi::set_device_sidetone_muted(&dev_id, muted);
                let st = ffi::get_device_sidetone_state(&dev_id);
                let _ = tx.send((seq, st));
            })
            .ok();
    }

    pub fn apply_smart_switch_if_needed(&mut self) {
        if !self.config.settings.smart_switch_enabled || self.config.settings.smart_switch_priority_ids.is_empty() {
            return;
        }
        for pref_id in self.config.settings.smart_switch_priority_ids.clone() {
            if self.devices.iter().any(|d| !d.is_capture && d.id.eq_ignore_ascii_case(&pref_id)) {
                if !self.config.monitor_device_id.eq_ignore_ascii_case(&pref_id) {
                    self.select_monitor_device(pref_id);
                }
                break;
            }
        }
    }

    pub fn toggle_mic_mute(&mut self) {
        if let Some(mic) = self.config.channels.iter().find(|c| c.source_type == 1) {
            let id = mic.id;
            let vol = mic.master_volume;
            let muted = !mic.muted;
            self.update_channel_volume(id, vol, muted);
        }
    }

    pub fn cycle_monitor_mix(&mut self) {
        if self.config.mixes.is_empty() { return; }
        let idx = self.config.mixes.iter().position(|m| m.id == self.config.monitor_mix_id).unwrap_or(0);
        let next = (idx + 1) % self.config.mixes.len();
        self.config.monitor_mix_id = self.config.mixes[next].id;
        self.sync_monitor_to_engine();
    }

    pub fn copy_fx_from(&mut self, ch_id: i32) {
        if let Some(ch) = self.config.channels.iter_mut().find(|c| c.id == ch_id) {
            if self.engine_ready {
                for vst in &mut ch.vst_slots {
                    let s = ffi::vst3_get_state(ch.id, vst.slot_index);
                    if !s.is_empty() {
                        vst.state_b64 = s;
                    }
                }
            }
            self.copied_dsp = Some(ch.dsp.clone());
            self.copied_vst_slots = Some(ch.vst_slots.clone());
        }
    }

    pub fn paste_fx_to(&mut self, ch_id: i32) -> bool {
        let Some(dsp) = self.copied_dsp.clone() else { return false; };
        let vsts = self.copied_vst_slots.clone().unwrap_or_default();
        if let Some(ch) = self.config.channels.iter_mut().find(|c| c.id == ch_id) {
            ch.dsp = dsp;
            for s in 0..4 {
                unsafe { bss_vst3_remove_from_channel(ch_id, s) };
            }
            ch.vst_slots.clear();
            for slot in vsts {
                if ffi::vst3_add(ch_id, slot.slot_index, &slot.path, &slot.class_id_hex) {
                    if !slot.state_b64.is_empty() {
                        ffi::vst3_set_state(ch_id, slot.slot_index, &slot.state_b64);
                    }
                    unsafe { bss_vst3_set_bypass(ch_id, slot.slot_index, slot.bypassed as i32) };
                    ch.vst_slots.push(slot);
                }
            }
        }
        self.sync_channel_dsp(ch_id);
        true
    }

    pub fn start_vst3_scan(&mut self, force: bool) {
        if !force && self.scanned_vsts.is_some() {
            return;
        }
        if self.vst_rx.is_some() {
            return;
        }
        let extra = self.config.settings.extra_vst3_dirs.clone();
        let (tx, rx) = mpsc::channel();
        self.vst_rx = Some(rx);
        std::thread::Builder::new()
            .name("bss-vst-scan".into())
            .spawn(move || {
                let mut found = Vec::new();
                if let Ok(exe) = std::env::current_exe() {
                    if let Some(parent) = exe.parent() {
                    let scanner = parent.join("BssVstScanner.exe");
                    if scanner.exists() {
                        let mut cmd = Command::new(&scanner);
                        if !extra.trim().is_empty() {
                            cmd.arg(&extra);
                        }
                        cmd.creation_flags(0x08000000); // CREATE_NO_WINDOW
                        if let Ok(out) = cmd.output() {
                            let s = String::from_utf8_lossy(&out.stdout);
                            for line in s.lines() {
                                let cols: Vec<&str> = line.split('\t').collect();
                                if cols.len() >= 4 && !cols[0].trim().is_empty() {
                                    found.push(ScannedVst {
                                        name: cols[0].to_string(),
                                        vendor: cols[1].to_string(),
                                        path: cols[2].to_string(),
                                        cid: cols[3].to_string(),
                                    });
                                }
                            }
                        }
                    }
                    }
                }
                let _ = tx.send(found);
            })
            .ok();
    }

    pub fn load_sound_pad_to_engine(&self, pad: &SoundPadModel) {
        if pad.file_path.is_empty() {
            unsafe { bss_soundboard_unload_pad(pad.id) };
            return;
        }
        let wp = to_wide_null(&pad.file_path);
        unsafe {
            bss_soundboard_load_pad_ex(
                pad.id,
                wp.as_ptr(),
                pad.volume,
                pad.play_mode,
                pad.trim_start_sec,
                pad.trim_end_sec,
                pad.fade_in_sec,
                pad.fade_out_sec,
            );
        }
    }

    pub fn reload_engine_settings(&mut self) {
        self.snapshot_vst3_states();
        let sr = self.config.settings.sample_rate;
        let bf = self.config.settings.buffer_frames;
        unsafe {
            bss_engine_shutdown();
            bss_engine_init(sr, bf);
        }
        sync_config_to_engine(&self.config, &self.devices, self.usb_mic_driver_available);
        self.refresh_usb_counts();
        self.mark_dirty();
    }

    /// Cleanly replaces the active profile: tears down stale engine channels/mixes/VSTs/pads,
    /// reinitializes the audio engine with the imported sample rate & buffer size, and syncs hotkeys!
    pub fn import_profile_config(&mut self, mut new_cfg: MixerConfig) {
        bump_rebrand_gen();
        new_cfg.sanitize();
        self.pending_ch_usb_renames.clear();
        self.pending_mix_renames.clear();
        self.channel_meters.clear();
        self.mix_meters.clear();
        self.channel_smooth_levels.clear();
        self.mix_smooth_levels.clear();
        self.pad_states.clear();
        self.config = new_cfg;
        self.sidebar_sync_needed = true;
        let sr = self.config.settings.sample_rate;
        let bf = self.config.settings.buffer_frames;
        unsafe {
            bss_engine_shutdown();
            bss_engine_init(sr, bf);
        }
        sync_config_to_engine(&self.config, &self.devices, self.usb_mic_driver_available);
        self.refresh_usb_counts();
        self.rebuild_hotkey_map();
        self.mark_dirty();
    }

    pub fn is_hotkey_action_failed(&self, match_fn: impl Fn(&HotkeyAction) -> bool) -> bool {
        self.hotkey_actions
            .iter()
            .any(|(id, act)| match_fn(act) && self.failed_hotkey_ids.contains(id))
    }

    pub fn is_channel_hotkey_failed(&self, ch_id: i32) -> bool {
        self.is_hotkey_action_failed(|a| matches!(a, HotkeyAction::ChannelMute(id) if *id == ch_id))
    }

    pub fn is_mix_hotkey_failed(&self, mix_id: i32) -> bool {
        self.is_hotkey_action_failed(|a| matches!(a, HotkeyAction::MixMute(id) if *id == mix_id))
    }

    pub fn is_pad_hotkey_failed(&self, pad_id: i32) -> bool {
        self.is_hotkey_action_failed(|a| matches!(a, HotkeyAction::SoundPad(id) if *id == pad_id))
    }

    pub fn is_stop_all_hotkey_failed(&self) -> bool {
        self.is_hotkey_action_failed(|a| matches!(a, HotkeyAction::StopAllSounds))
    }

    pub fn is_cycle_mix_hotkey_failed(&self) -> bool {
        self.is_hotkey_action_failed(|a| matches!(a, HotkeyAction::CycleMonitorMix))
    }

    pub fn rebuild_hotkey_map(&mut self) {
        self.hotkey_actions.clear();
        let mut id = 1i32;
        for ch in &self.config.channels {
            if !ch.mute_hotkey.trim().is_empty() {
                self.hotkey_actions.insert(id, HotkeyAction::ChannelMute(ch.id));
                id += 1;
            }
        }
        for m in &self.config.mixes {
            if !m.mute_hotkey.trim().is_empty() {
                self.hotkey_actions.insert(id, HotkeyAction::MixMute(m.id));
                id += 1;
            }
        }
        for p in &self.config.sound_pads {
            if !p.hotkey.trim().is_empty() {
                self.hotkey_actions.insert(id, HotkeyAction::SoundPad(p.id));
                id += 1;
            }
        }
        if !self.config.settings.stop_all_sounds_hotkey.trim().is_empty() {
            self.hotkey_actions.insert(id, HotkeyAction::StopAllSounds);
            id += 1;
        }
        if !self.config.settings.toggle_monitor_mix_hotkey.trim().is_empty() {
            self.hotkey_actions.insert(id, HotkeyAction::CycleMonitorMix);
        }
        self.hotkeys_dirty = true;
    }

    pub fn collect_hotkey_specs(&self) -> Vec<HotkeySpec> {
        let mut specs = Vec::new();
        for (&id, act) in &self.hotkey_actions {
            let combo = match act {
                HotkeyAction::ChannelMute(cid) => self.config.channels.iter().find(|c| c.id == *cid).map(|c| c.mute_hotkey.clone()).unwrap_or_default(),
                HotkeyAction::MixMute(mid) => self.config.mixes.iter().find(|m| m.id == *mid).map(|m| m.mute_hotkey.clone()).unwrap_or_default(),
                HotkeyAction::SoundPad(pid) => self.config.sound_pads.iter().find(|p| p.id == *pid).map(|p| p.hotkey.clone()).unwrap_or_default(),
                HotkeyAction::StopAllSounds => self.config.settings.stop_all_sounds_hotkey.clone(),
                HotkeyAction::CycleMonitorMix => self.config.settings.toggle_monitor_mix_hotkey.clone(),
            };
            if !combo.trim().is_empty() {
                specs.push(HotkeySpec { id, combo });
            }
        }
        specs
    }

    pub fn execute_hotkey(&mut self, id: i32) {
        let Some(act) = self.hotkey_actions.get(&id).cloned() else { return; };
        match act {
            HotkeyAction::ChannelMute(cid) => {
                if let Some(ch) = self.config.channels.iter().find(|c| c.id == cid) {
                    self.update_channel_volume(cid, ch.master_volume, !ch.muted);
                }
            }
            HotkeyAction::MixMute(mid) => {
                if let Some(m) = self.config.mixes.iter_mut().find(|m| m.id == mid) {
                    m.muted = !m.muted;
                }
                self.sync_mix_to_engine(mid);
            }
            HotkeyAction::SoundPad(pid) => unsafe {
                bss_soundboard_trigger(pid);
            },
            HotkeyAction::StopAllSounds => unsafe {
                bss_soundboard_stop_all();
            },
            HotkeyAction::CycleMonitorMix => self.cycle_monitor_mix(),
        }
    }

    pub fn shutdown(&mut self) {
        self.save_now();
        unsafe {
            if self.config.settings.restore_app_routing_on_exit {
                bss_restore_all_app_routes();
            }
            bss_engine_shutdown();
        }
    }
}

/// Phase 1 (Ultra-fast, <5ms): Opens monitor headphones, channels, mixes, DSP, and matrix cells FIRST
/// so live sound begins immediately without waiting for COM device scans, VSTs, or audio file decoding.
pub fn sync_audio_routing_fast(cfg: &MixerConfig) {
    let sink = to_wide_null(&cfg.settings.silent_sink_device_id);
    unsafe { bss_set_silent_sink_device(sink.as_ptr()) };

    // 1. Open user's monitor headphones FIRST for lowest possible time-to-first-audio!
    let mon = to_wide_null(&cfg.monitor_device_id);
    unsafe {
        bss_set_monitor_routing(cfg.monitor_mix_id, mon.as_ptr(), cfg.monitor_volume, cfg.monitor_muted as i32);
    }

    // 2. Register mixes & render outputs
    for mix in &cfg.mixes {
        let outs = to_wide_null(&mix.output_device_ids.join(";"));
        unsafe {
            bss_mix_upsert(mix.id, mix.master_volume, mix.muted as i32, outs.as_ptr());
        }
    }

    // 3. Register channels + built-in DSP
    for ch in &cfg.channels {
        let dev = to_wide_null(&ch.device_id);
        let procs = to_wide_null(&ch.process_names.join(";"));
        unsafe {
            bss_channel_upsert(ch.id, ch.source_type, dev.as_ptr(), procs.as_ptr(), ch.master_volume, ch.muted as i32);
            let dsp = ch.dsp.to_native();
            bss_channel_set_dsp(ch.id, &dsp);
        }
    }

    // 4. Register full routing matrix
    for cell in &cfg.cells {
        unsafe {
            bss_matrix_set_cell(cell.channel_id, cell.mix_id, cell.routed as i32, cell.volume, cell.muted as i32);
        }
    }
}

/// Phase 2: Enables Direct USB Mics, loads VST3 plugins, and decodes soundboard files
/// after primary audio routing is already running!
pub fn sync_secondary_assets(cfg: &MixerConfig, usb_ok: bool) {
    if usb_ok {
        for mix in &cfg.mixes {
            if mix.use_usb_virtual_mic {
                let wn = to_wide_null(&mix.name);
                unsafe { bss_usb_mic_enable_for_mix(mix.id, wn.as_ptr()) };
            }
        }
        for ch in &cfg.channels {
            if channel_uses_virtual_playback(ch.source_type) {
                let wn = to_wide_null(&ch.name);
                unsafe { bss_usb_ch_enable(ch.id, wn.as_ptr()) };
            }
        }
    }

    for ch in &cfg.channels {
        for vst in &ch.vst_slots {
            if ffi::vst3_add(ch.id, vst.slot_index, &vst.path, &vst.class_id_hex) {
                if !vst.state_b64.is_empty() {
                    ffi::vst3_set_state(ch.id, vst.slot_index, &vst.state_b64);
                }
                unsafe { bss_vst3_set_bypass(ch.id, vst.slot_index, vst.bypassed as i32) };
            }
        }
    }

    for pad in &cfg.sound_pads {
        if !pad.file_path.is_empty() {
            let wp = to_wide_null(&pad.file_path);
            unsafe {
                bss_soundboard_load_pad_ex(
                    pad.id, wp.as_ptr(), pad.volume, pad.play_mode,
                    pad.trim_start_sec, pad.trim_end_sec, pad.fade_in_sec, pad.fade_out_sec,
                );
            }
        }
    }
}

pub fn sync_config_to_engine(cfg: &MixerConfig, _devices: &[AudioDeviceInfo], usb_ok: bool) {
    sync_audio_routing_fast(cfg);
    sync_secondary_assets(cfg, usb_ok);
}

/// Channels with source_type Apps (0), Soundboard (3), or System Catch-All (4)
/// each get a native Playback-Only USB Output Device named "<ChannelName> (BSS Virtual Audio)"
/// so Discord, games, and Windows Sound Settings show every channel just like Elgato Wave Link.
pub fn channel_uses_virtual_playback(source_type: i32) -> bool {
    matches!(source_type, 0 | 3 | 4)
}

pub fn is_bss_virtual_device(d: &AudioDeviceInfo) -> bool {
    let pid = d.parent_id.to_ascii_uppercase();
    pid.contains("VID_1209&PID_B5")
        || pid.contains("VID_1209&PID_B6")
        || d.name.to_ascii_lowercase().contains("bss virtual")
}

pub fn detect_virtual_mic_pairs(devices: &[AudioDeviceInfo]) -> Vec<VirtualMicPair> {
    let mut pairs = Vec::new();
    let renders: Vec<&AudioDeviceInfo> = devices
        .iter()
        .filter(|d| !d.is_capture && d.is_virtual && !is_bss_virtual_device(d))
        .collect();
    let captures: Vec<&AudioDeviceInfo> = devices
        .iter()
        .filter(|d| d.is_capture && d.is_virtual && !is_bss_virtual_device(d))
        .collect();
    let mut used = HashSet::new();

    let is_16ch = |name: &str| {
        let l = name.to_ascii_lowercase();
        l.contains("16ch") || l.contains("16 ch")
    };
    let extract_tag = |name: &str| -> String {
        if let (Some(o), Some(c)) = (name.rfind('('), name.rfind(')')) {
            if c > o { return name[o + 1..c].trim().to_string(); }
        }
        String::new()
    };

    for cap in captures {
        let tag = extract_tag(&cap.name);
        let tag_l = tag.to_ascii_lowercase();
        if tag_l.contains("elgato") || tag_l.contains("sonic studio") {
            continue;
        }
        // Skip direct USB Virtual Mics (they don't need a render cable pair!)
        if cap.parent_id.to_ascii_uppercase().contains("VID_1209&PID_B5") {
            continue;
        }

        let mut matched: Option<&AudioDeviceInfo> = None;
        if !cap.parent_id.is_empty() {
            matched = renders.iter().copied().find(|r| {
                !used.contains(&r.id)
                    && !is_16ch(&r.name)
                    && r.parent_id.eq_ignore_ascii_case(&cap.parent_id)
            });
        }
        if matched.is_none() && !tag.is_empty() {
            matched = renders.iter().copied().find(|r| {
                !used.contains(&r.id)
                    && !is_16ch(&r.name)
                    && extract_tag(&r.name).eq_ignore_ascii_case(&tag)
            });
        }
        if let Some(r) = matched {
            used.insert(r.id.clone());
            pairs.push(VirtualMicPair {
                render_id: r.id.clone(),
                render_name: r.name.clone(),
                capture_id: cap.id.clone(),
                capture_name: cap.name.clone(),
                driver_tag: if tag.is_empty() { "Virtual Audio".into() } else { tag },
            });
        }
    }
    pairs
}
