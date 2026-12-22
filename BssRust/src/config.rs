use crate::ffi::{AudioDeviceInfo, BssDspParams, BssEqBandParams};
use serde::{Deserialize, Serialize};
use std::path::{Path, PathBuf};

fn default_true() -> bool { true }
fn default_1() -> i32 { 1 }
fn default_10() -> i32 { 10 }
fn default_48000() -> i32 { 48000 }
fn default_480() -> i32 { 480 }
fn default_f1() -> f32 { 1.0 }
fn default_085() -> f32 { 0.85 }
fn default_080() -> f32 { 0.80 }
fn default_hpf() -> f32 { 80.0 }
fn default_ns() -> f32 { 0.5 }
fn default_gate_th() -> f32 { -42.0 }
fn default_gate_atk() -> f32 { 4.0 }
fn default_gate_hold() -> f32 { 120.0 }
fn default_gate_rel() -> f32 { 180.0 }
fn default_gate_rng() -> f32 { -40.0 }
fn default_comp_th() -> f32 { -18.0 }
fn default_comp_ratio() -> f32 { 3.0 }
fn default_comp_atk() -> f32 { 8.0 }
fn default_comp_rel() -> f32 { 120.0 }
fn default_comp_mk() -> f32 { 2.0 }
fn default_comp_kn() -> f32 { 4.0 }
fn default_comp_sc_hpf() -> f32 { 90.0 }
fn default_comp_lookahead() -> f32 { 2.0 }
fn default_de_freq() -> f32 { 6500.0 }
fn default_de_th() -> f32 { -24.0 }
fn default_de_amt() -> f32 { 0.60 }
fn default_de_range() -> f32 { 12.0 }
fn default_de_q() -> f32 { 2.0 }
fn default_lim_ceil() -> f32 { -0.5 }
fn default_lim_rel() -> f32 { 60.0 }
fn default_neg1_f64() -> f64 { -1.0 }

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct EqBandModel {
    #[serde(default = "default_true")]
    pub enabled: bool,
    #[serde(default = "default_1")]
    pub filter_type: i32, // 0=LowShelf, 1=Peak, 2=HighShelf, 3=HighPass, 4=LowPass
    #[serde(default = "default_1000")]
    pub frequency_hz: f32,
    #[serde(default)]
    pub gain_db: f32,
    #[serde(default = "default_f1")]
    pub q: f32,
}

fn default_1000() -> f32 { 1000.0 }

impl Default for EqBandModel {
    fn default() -> Self {
        Self { enabled: true, filter_type: 1, frequency_hz: 1000.0, gain_db: 0.0, q: 1.0 }
    }
}

pub fn default_eq_bands() -> Vec<EqBandModel> {
    vec![
        EqBandModel { enabled: false, filter_type: 5, frequency_hz: 75.0, gain_db: 0.0, q: 0.71 },    // 1: Low Cut 24dB/oct
        EqBandModel { enabled: true,  filter_type: 0, frequency_hz: 110.0, gain_db: 0.0, q: 0.71 },   // 2: Low Shelf
        EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 280.0, gain_db: 0.0, q: 1.4 },    // 3: Low-Mid (Mud)
        EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 750.0, gain_db: 0.0, q: 1.2 },    // 4: Mid (Body)
        EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 1800.0, gain_db: 0.0, q: 1.1 },   // 5: Upper-Mid
        EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 4000.0, gain_db: 0.0, q: 1.2 },   // 6: Presence
        EqBandModel { enabled: true,  filter_type: 2, frequency_hz: 10000.0, gain_db: 0.0, q: 0.71 }, // 7: High Shelf (Air)
        EqBandModel { enabled: false, filter_type: 4, frequency_hz: 18000.0, gain_db: 0.0, q: 0.71 }, // 8: High Cut 12dB/oct
    ]
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct DspConfigModel {
    #[serde(default)] pub master_bypass: bool,
    #[serde(default)] pub gain_enabled: bool,
    #[serde(default)] pub gain_db: f32,
    #[serde(default)] pub pan: f32,
    #[serde(default)] pub mono_downmix: bool,

    #[serde(default)] pub noise_supp_enabled: bool,
    #[serde(default = "default_hpf")] pub high_pass_hz: f32,
    #[serde(default = "default_ns")] pub noise_strength: f32,

    #[serde(default)] pub gate_enabled: bool,
    #[serde(default = "default_gate_th")] pub gate_threshold_db: f32,
    #[serde(default = "default_gate_atk")] pub gate_attack_ms: f32,
    #[serde(default = "default_gate_hold")] pub gate_hold_ms: f32,
    #[serde(default = "default_gate_rel")] pub gate_release_ms: f32,
    #[serde(default = "default_gate_rng")] pub gate_range_db: f32,

    #[serde(default)] pub eq_enabled: bool,
    #[serde(default = "default_eq_bands")] pub eq_bands: Vec<EqBandModel>,

    #[serde(default)] pub comp_enabled: bool,
    #[serde(default = "default_comp_th")] pub comp_threshold_db: f32,
    #[serde(default = "default_comp_ratio")] pub comp_ratio: f32,
    #[serde(default = "default_comp_atk")] pub comp_attack_ms: f32,
    #[serde(default = "default_comp_rel")] pub comp_release_ms: f32,
    #[serde(default = "default_comp_mk")] pub comp_makeup_db: f32,
    #[serde(default = "default_comp_kn")] pub comp_knee_db: f32,
    #[serde(default = "default_comp_sc_hpf")] pub comp_sc_hpf_hz: f32,
    #[serde(default = "default_f1")] pub comp_mix: f32,
    #[serde(default)] pub comp_auto_makeup: bool,
    #[serde(default = "default_comp_lookahead")] pub comp_lookahead_ms: f32,

    #[serde(default)] pub de_esser_enabled: bool,
    #[serde(default = "default_de_freq")] pub de_esser_freq_hz: f32,
    #[serde(default = "default_de_th")] pub de_esser_thresh_db: f32,
    #[serde(default = "default_de_amt")] pub de_esser_amount: f32,
    #[serde(default = "default_de_range")] pub de_esser_range_db: f32,
    #[serde(default = "default_de_q")] pub de_esser_bandwidth_q: f32,
    #[serde(default = "default_true")] pub de_esser_split_band: bool,
    #[serde(default)] pub de_esser_listen: bool,

    #[serde(default)] pub limiter_enabled: bool,
    #[serde(default = "default_lim_ceil")] pub limiter_ceiling_db: f32,
    #[serde(default = "default_lim_rel")] pub limiter_release_ms: f32,
}

impl Default for DspConfigModel {
    fn default() -> Self {
        Self {
            master_bypass: false,
            gain_enabled: false, gain_db: 0.0, pan: 0.0, mono_downmix: false,
            noise_supp_enabled: false, high_pass_hz: 80.0, noise_strength: 0.85,
            gate_enabled: false, gate_threshold_db: -42.0, gate_attack_ms: 4.0,
            gate_hold_ms: 120.0, gate_release_ms: 180.0, gate_range_db: -40.0,
            eq_enabled: false, eq_bands: default_eq_bands(),
            comp_enabled: false, comp_threshold_db: -18.0, comp_ratio: 3.0,
            comp_attack_ms: 8.0, comp_release_ms: 120.0, comp_makeup_db: 2.0, comp_knee_db: 4.0,
            comp_sc_hpf_hz: 90.0, comp_mix: 1.0, comp_auto_makeup: false, comp_lookahead_ms: 2.0,
            de_esser_enabled: false, de_esser_freq_hz: 6500.0, de_esser_thresh_db: -24.0, de_esser_amount: 0.60,
            de_esser_range_db: 12.0, de_esser_bandwidth_q: 2.0, de_esser_split_band: true, de_esser_listen: false,
            limiter_enabled: false, limiter_ceiling_db: -0.5, limiter_release_ms: 60.0,
        }
    }
}

impl DspConfigModel {
    /// Pads legacy 5-band configs to 8 pro EQ bands without altering any existing saved bands.
    pub fn ensure_eight_bands(&mut self) {
        if self.eq_bands.len() >= crate::ffi::BSS_MAX_EQ_BANDS {
            self.eq_bands.truncate(crate::ffi::BSS_MAX_EQ_BANDS);
            return;
        }
        let extra_defaults = [
            EqBandModel { enabled: false, filter_type: 5, frequency_hz: 75.0, gain_db: 0.0, q: 0.71 },
            EqBandModel { enabled: false, filter_type: 1, frequency_hz: 650.0, gain_db: 0.0, q: 1.2 },
            EqBandModel { enabled: false, filter_type: 4, frequency_hz: 18000.0, gain_db: 0.0, q: 0.71 },
            EqBandModel { enabled: false, filter_type: 1, frequency_hz: 2400.0, gain_db: 0.0, q: 1.2 },
            EqBandModel { enabled: false, filter_type: 1, frequency_hz: 5500.0, gain_db: 0.0, q: 1.4 },
            EqBandModel { enabled: false, filter_type: 0, frequency_hz: 110.0, gain_db: 0.0, q: 0.71 },
            EqBandModel { enabled: false, filter_type: 2, frequency_hz: 10000.0, gain_db: 0.0, q: 0.71 },
            EqBandModel { enabled: false, filter_type: 6, frequency_hz: 60.0, gain_db: 0.0, q: 8.0 },
        ];
        let mut ei = 0;
        while self.eq_bands.len() < crate::ffi::BSS_MAX_EQ_BANDS {
            self.eq_bands.push(extra_defaults[ei % extra_defaults.len()].clone());
            ei += 1;
        }
    }

    pub fn has_any_active_fx(&self) -> bool {
        !self.master_bypass
            && (self.gain_enabled
                || self.noise_supp_enabled
                || self.gate_enabled
                || self.eq_enabled
                || self.comp_enabled
                || self.de_esser_enabled
                || self.limiter_enabled)
    }

    pub fn to_native(&self) -> BssDspParams {
        let mut bands = [BssEqBandParams::default(); crate::ffi::BSS_MAX_EQ_BANDS];
        for i in 0..crate::ffi::BSS_MAX_EQ_BANDS {
            if let Some(b) = self.eq_bands.get(i) {
                bands[i] = BssEqBandParams {
                    enabled: if b.enabled { 1 } else { 0 },
                    filter_type: b.filter_type,
                    frequency_hz: b.frequency_hz,
                    gain_db: b.gain_db,
                    q: b.q,
                };
            } else {
                bands[i] = BssEqBandParams {
                    enabled: 0,
                    filter_type: 1,
                    frequency_hz: 1000.0,
                    gain_db: 0.0,
                    q: 1.0,
                };
            }
        }
        BssDspParams {
            master_bypass: self.master_bypass as i32,
            gain_enabled: self.gain_enabled as i32,
            gain_db: self.gain_db,
            pan: self.pan,
            mono_downmix: self.mono_downmix as i32,
            noise_supp_enabled: self.noise_supp_enabled as i32,
            high_pass_hz: self.high_pass_hz,
            noise_strength: self.noise_strength,
            gate_enabled: self.gate_enabled as i32,
            gate_threshold_db: self.gate_threshold_db,
            gate_attack_ms: self.gate_attack_ms,
            gate_hold_ms: self.gate_hold_ms,
            gate_release_ms: self.gate_release_ms,
            gate_range_db: self.gate_range_db,
            eq_enabled: self.eq_enabled as i32,
            eq_bands: bands,
            comp_enabled: self.comp_enabled as i32,
            comp_threshold_db: self.comp_threshold_db,
            comp_ratio: self.comp_ratio,
            comp_attack_ms: self.comp_attack_ms,
            comp_release_ms: self.comp_release_ms,
            comp_makeup_db: self.comp_makeup_db,
            comp_knee_db: self.comp_knee_db,
            comp_sc_hpf_hz: self.comp_sc_hpf_hz,
            comp_mix: self.comp_mix,
            comp_auto_makeup: self.comp_auto_makeup as i32,
            comp_lookahead_ms: self.comp_lookahead_ms,
            de_esser_enabled: self.de_esser_enabled as i32,
            de_esser_freq_hz: self.de_esser_freq_hz,
            de_esser_thresh_db: self.de_esser_thresh_db,
            de_esser_amount: self.de_esser_amount,
            de_esser_range_db: self.de_esser_range_db,
            de_esser_bandwidth_q: self.de_esser_bandwidth_q,
            de_esser_split_band: self.de_esser_split_band as i32,
            de_esser_listen: self.de_esser_listen as i32,
            limiter_enabled: self.limiter_enabled as i32,
            limiter_ceiling_db: self.limiter_ceiling_db,
            limiter_release_ms: self.limiter_release_ms,
        }
    }
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct VstSlotModel {
    #[serde(default)] pub slot_index: i32,
    #[serde(default)] pub name: String,
    #[serde(default)] pub vendor: String,
    #[serde(default)] pub path: String,
    #[serde(default)] pub class_id_hex: String,
    #[serde(default)] pub bypassed: bool,
    #[serde(default)] pub state_b64: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct ChannelModel {
    #[serde(default)] pub id: i32,
    #[serde(default)] pub name: String,
    #[serde(default)] pub icon_kind: String,
    #[serde(default)] pub accent_hex: String,
    #[serde(default)] pub custom_image_path: String,
    #[serde(default)] pub source_type: i32, // 0=Apps, 1=CaptureDevice, 2=RenderLoopback, 3=Soundboard, 4=SystemOther
    #[serde(default)] pub device_id: String,
    #[serde(default)] pub process_names: Vec<String>,
    #[serde(default = "default_085")] pub master_volume: f32,
    #[serde(default)] pub muted: bool,
    #[serde(default)] pub mute_hotkey: String,
    #[serde(default)] pub dsp: DspConfigModel,
    #[serde(default)] pub vst_slots: Vec<VstSlotModel>,
}

impl ChannelModel {
    pub fn has_any_fx(&self) -> bool {
        self.dsp.has_any_active_fx() || self.vst_slots.iter().any(|v| !v.bypassed)
    }
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct MixModel {
    #[serde(default)] pub id: i32,
    #[serde(default)] pub name: String,
    #[serde(default)] pub icon_kind: String,
    #[serde(default = "default_f1")] pub master_volume: f32,
    #[serde(default)] pub muted: bool,
    #[serde(default)] pub output_device_ids: Vec<String>,
    #[serde(default)] pub mute_hotkey: String,
    /// When true, BssAudioEngine exposes a dedicated, zero-hop 48kHz Stereo Virtual USB Microphone
    /// for this mix via WHQL-signed usbip-win2 + native Windows usbaudio.sys (scales to 16+ mixes!).
    #[serde(default)] pub use_usb_virtual_mic: bool,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct MatrixCellModel {
    #[serde(default)] pub channel_id: i32,
    #[serde(default)] pub mix_id: i32,
    #[serde(default = "default_true")] pub routed: bool,
    #[serde(default = "default_080")] pub volume: f32,
    #[serde(default)] pub muted: bool,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct SoundPadModel {
    #[serde(default)] pub id: i32,
    #[serde(default)] pub bank: String,
    #[serde(default)] pub name: String,
    #[serde(default)] pub emoji: String,
    #[serde(default)] pub color_hex: String,
    #[serde(default)] pub image_path: String,
    #[serde(default)] pub file_path: String,
    #[serde(default = "default_080")] pub volume: f32,
    #[serde(default)] pub play_mode: i32, // 0=Overlap, 1=Restart, 2=Toggle, 3=Loop
    #[serde(default)] pub trim_start_sec: f32,
    #[serde(default)] pub trim_end_sec: f32,
    #[serde(default)] pub fade_in_sec: f32,
    #[serde(default)] pub fade_out_sec: f32,
    #[serde(default)] pub hotkey: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct AppSettingsModel {
    #[serde(default = "default_48000")] pub sample_rate: i32,
    #[serde(default = "default_480")] pub buffer_frames: i32,
    #[serde(default)] pub silent_sink_device_id: String,
    #[serde(default = "default_true")] pub restore_app_routing_on_exit: bool,
    #[serde(default = "default_true")] pub minimize_to_tray_on_close: bool,
    #[serde(default)] pub start_minimized: bool,
    #[serde(default)] pub launch_on_startup: bool,
    #[serde(default)] pub compact_mode: bool,
    #[serde(default)] pub sidebar_collapsed: bool,
    #[serde(default)] pub shrink_mixes_view: bool,
    #[serde(default)] pub vertical_layout: bool,
    #[serde(default)] pub allow_volume_boost: bool,
    #[serde(default = "default_true")] pub auto_rename_virtual_mics: bool,
    #[serde(default = "default_true")] pub auto_mute_hardware_sidetone: bool,
    #[serde(default)] pub smart_switch_enabled: bool,
    #[serde(default)] pub smart_switch_priority_ids: Vec<String>,
    #[serde(default)] pub hidden_output_device_ids: Vec<String>,
    #[serde(default = "default_true")] pub compact_window_horizontal: bool,
    #[serde(default = "default_neg1_f64")] pub compact_window_left: f64,
    #[serde(default = "default_neg1_f64")] pub compact_window_top: f64,
    #[serde(default)] pub soundboard_categories: Vec<String>,
    #[serde(default)] pub extra_vst3_dirs: String,
    #[serde(default)] pub stop_all_sounds_hotkey: String,
    #[serde(default)] pub toggle_monitor_mix_hotkey: String,
}

impl Default for AppSettingsModel {
    fn default() -> Self {
        Self {
            sample_rate: 48000, buffer_frames: 480, silent_sink_device_id: String::new(),
            restore_app_routing_on_exit: true, minimize_to_tray_on_close: true,
            start_minimized: false, launch_on_startup: false, compact_mode: false,
            sidebar_collapsed: false, shrink_mixes_view: false, vertical_layout: false, allow_volume_boost: false,
            auto_rename_virtual_mics: true, auto_mute_hardware_sidetone: true, smart_switch_enabled: false,
            smart_switch_priority_ids: Vec::new(), hidden_output_device_ids: Vec::new(),
            compact_window_horizontal: true, compact_window_left: -1.0, compact_window_top: -1.0,
            soundboard_categories: Vec::new(), extra_vst3_dirs: String::new(),
            stop_all_sounds_hotkey: String::new(), toggle_monitor_mix_hotkey: String::new(),
        }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "PascalCase")]
pub struct MixerConfig {
    #[serde(default = "default_1")] pub version: i32,
    #[serde(default)] pub active_profile_name: String,
    #[serde(default = "default_1")] pub monitor_mix_id: i32,
    #[serde(default)] pub monitor_device_id: String,
    #[serde(default = "default_f1")] pub monitor_volume: f32,
    #[serde(default)] pub monitor_muted: bool,
    #[serde(default = "default_10")] pub next_channel_id: i32,
    #[serde(default = "default_10")] pub next_mix_id: i32,
    #[serde(default = "default_10")] pub next_pad_id: i32,
    #[serde(default)] pub channels: Vec<ChannelModel>,
    #[serde(default)] pub mixes: Vec<MixModel>,
    #[serde(default)] pub cells: Vec<MatrixCellModel>,
    #[serde(default)] pub sound_pads: Vec<SoundPadModel>,
    #[serde(default)] pub settings: AppSettingsModel,
}

pub const COMPACT_POS_UNSET: f64 = -1.0e9;

pub fn is_compact_pos_set(left: f64, top: f64) -> bool {
    left.is_finite()
        && top.is_finite()
        && left > -100_000.0
        && top > -100_000.0
        && !(left == -1.0 && top == -1.0)
}

pub fn alloc_next_id(next_id: &mut i32, used: impl Iterator<Item = i32>) -> i32 {
    let used_set: std::collections::HashSet<i32> = used.collect();
    let mut candidate = (*next_id).max(1);
    if !used_set.contains(&candidate) {
        *next_id = candidate.saturating_add(1);
        return candidate;
    }
    while used_set.contains(&candidate) {
        if candidate == i32::MAX {
            candidate = 1;
            break;
        }
        candidate += 1;
    }
    while used_set.contains(&candidate) && candidate < i32::MAX {
        candidate += 1;
    }
    *next_id = candidate.saturating_add(1);
    candidate
}

fn dedup_keep_last<T, K: Eq + std::hash::Hash>(items: &mut Vec<T>, key_fn: impl Fn(&T) -> K) {
    let mut seen = std::collections::HashSet::with_capacity(items.len());
    let mut kept = Vec::with_capacity(items.len());
    for item in items.drain(..).rev() {
        if seen.insert(key_fn(&item)) {
            kept.push(item);
        }
    }
    kept.reverse();
    *items = kept;
}

impl MixerConfig {
    pub fn alloc_channel_id(&mut self) -> i32 {
        let used: Vec<i32> = self.channels.iter().map(|c| c.id).collect();
        alloc_next_id(&mut self.next_channel_id, used.into_iter())
    }

    pub fn alloc_mix_id(&mut self) -> i32 {
        let used: Vec<i32> = self.mixes.iter().map(|m| m.id).collect();
        alloc_next_id(&mut self.next_mix_id, used.into_iter())
    }

    pub fn alloc_pad_id(&mut self) -> i32 {
        let used: Vec<i32> = self.sound_pads.iter().map(|p| p.id).collect();
        alloc_next_id(&mut self.next_pad_id, used.into_iter())
    }

    pub fn find_cell(&self, ch_id: i32, mix_id: i32) -> Option<&MatrixCellModel> {
        self.cells.iter().find(|c| c.channel_id == ch_id && c.mix_id == mix_id)
    }

    pub fn get_or_create_cell_mut(&mut self, ch_id: i32, mix_id: i32, default_routed: bool) -> &mut MatrixCellModel {
        if let Some(pos) = self.cells.iter().position(|c| c.channel_id == ch_id && c.mix_id == mix_id) {
            return &mut self.cells[pos];
        }
        self.cells.push(MatrixCellModel {
            channel_id: ch_id,
            mix_id,
            routed: default_routed,
            volume: 0.80,
            muted: false,
        });
        self.cells.last_mut().unwrap()
    }
    pub fn sanitize(&mut self) {
        let safe_f = |v: f32, def: f32, lo: f32, hi: f32| -> f32 {
            if v.is_finite() { v.clamp(lo, hi) } else { def }
        };

        // Sample rate & buffer frames
        if !matches!(self.settings.sample_rate, 44100 | 48000 | 96000) {
            self.settings.sample_rate = 48000;
        }
        self.settings.buffer_frames = self.settings.buffer_frames.clamp(128, 2048);

        // Sanitize compact window coordinates (preserve valid negative multi-monitor coords!)
        if !self.settings.compact_window_left.is_finite() || self.settings.compact_window_left <= -100_000.0 {
            self.settings.compact_window_left = COMPACT_POS_UNSET;
        }
        if !self.settings.compact_window_top.is_finite() || self.settings.compact_window_top <= -100_000.0 {
            self.settings.compact_window_top = COMPACT_POS_UNSET;
        }

        self.monitor_volume = safe_f(self.monitor_volume, 1.0, 0.0, 1.5);

        // Deduplicate mixes, channels, sound_pads, and cells (keeping the LAST entry)
        dedup_keep_last(&mut self.mixes, |m| m.id);
        dedup_keep_last(&mut self.channels, |c| c.id);
        dedup_keep_last(&mut self.sound_pads, |p| p.id);
        dedup_keep_last(&mut self.cells, |c| (c.channel_id, c.mix_id));

        // Ensure mixes is non-empty and monitor_mix_id points to a valid mix
        if self.mixes.is_empty() {
            self.mixes.push(MixModel {
                id: 1,
                name: "Personal Mix".into(),
                icon_kind: "Headphones".into(),
                master_volume: 1.0,
                muted: false,
                output_device_ids: if self.monitor_device_id.is_empty() { vec![] } else { vec![self.monitor_device_id.clone()] },
                mute_hotkey: String::new(),
                use_usb_virtual_mic: false,
            });
        }
        for m in &mut self.mixes {
            if m.name.trim().is_empty() { m.name = "Mix".into(); }
            m.master_volume = safe_f(m.master_volume, 1.0, 0.0, 1.5);
        }
        if !self.mixes.iter().any(|m| m.id == self.monitor_mix_id) {
            self.monitor_mix_id = self.mixes[0].id;
        }

        // Sanitize channels & DSP parameters (prevents NaN/Inf from breaking biquads/egui painter!)
        for ch in &mut self.channels {
            if ch.name.trim().is_empty() { ch.name = "Channel".into(); }
            ch.source_type = ch.source_type.clamp(0, 4);
            ch.master_volume = safe_f(ch.master_volume, 0.85, 0.0, 1.5);
            ch.dsp.ensure_eight_bands();
            ch.dsp.gain_db = safe_f(ch.dsp.gain_db, 0.0, -24.0, 24.0);
            ch.dsp.pan = safe_f(ch.dsp.pan, 0.0, -1.0, 1.0);
            ch.dsp.high_pass_hz = safe_f(ch.dsp.high_pass_hz, 80.0, 20.0, 250.0);
            ch.dsp.noise_strength = safe_f(ch.dsp.noise_strength, 0.85, 0.0, 1.0);
            ch.dsp.gate_threshold_db = safe_f(ch.dsp.gate_threshold_db, -42.0, -80.0, 0.0);
            ch.dsp.gate_attack_ms = safe_f(ch.dsp.gate_attack_ms, 4.0, 0.5, 100.0);
            ch.dsp.gate_hold_ms = safe_f(ch.dsp.gate_hold_ms, 120.0, 0.0, 1000.0);
            ch.dsp.gate_release_ms = safe_f(ch.dsp.gate_release_ms, 180.0, 10.0, 1000.0);
            ch.dsp.gate_range_db = safe_f(ch.dsp.gate_range_db, -40.0, -80.0, 0.0);
            for b in &mut ch.dsp.eq_bands {
                b.filter_type = b.filter_type.clamp(0, 6);
                b.frequency_hz = safe_f(b.frequency_hz, 1000.0, 20.0, 20000.0);
                b.gain_db = safe_f(b.gain_db, 0.0, -15.0, 15.0);
                b.q = safe_f(b.q, 1.0, 0.2, 24.0);
            }
            ch.dsp.comp_threshold_db = safe_f(ch.dsp.comp_threshold_db, -18.0, -60.0, 0.0);
            ch.dsp.comp_ratio = safe_f(ch.dsp.comp_ratio, 3.0, 1.0, 20.0);
            ch.dsp.comp_attack_ms = safe_f(ch.dsp.comp_attack_ms, 8.0, 0.5, 100.0);
            ch.dsp.comp_release_ms = safe_f(ch.dsp.comp_release_ms, 120.0, 10.0, 1000.0);
            ch.dsp.comp_makeup_db = safe_f(ch.dsp.comp_makeup_db, 0.0, -12.0, 24.0);
            ch.dsp.comp_knee_db = safe_f(ch.dsp.comp_knee_db, 4.0, 0.0, 12.0);
            ch.dsp.comp_sc_hpf_hz = safe_f(ch.dsp.comp_sc_hpf_hz, 90.0, 0.0, 300.0);
            ch.dsp.comp_mix = safe_f(ch.dsp.comp_mix, 1.0, 0.0, 1.0);
            ch.dsp.comp_lookahead_ms = safe_f(ch.dsp.comp_lookahead_ms, 2.0, 0.0, 5.0);
            ch.dsp.de_esser_freq_hz = safe_f(ch.dsp.de_esser_freq_hz, 6500.0, 3200.0, 11500.0);
            ch.dsp.de_esser_thresh_db = safe_f(ch.dsp.de_esser_thresh_db, -24.0, -55.0, 0.0);
            ch.dsp.de_esser_amount = safe_f(ch.dsp.de_esser_amount, 0.60, 0.0, 1.0);
            ch.dsp.de_esser_range_db = safe_f(ch.dsp.de_esser_range_db, 12.0, 1.0, 20.0);
            ch.dsp.de_esser_bandwidth_q = safe_f(ch.dsp.de_esser_bandwidth_q, 2.0, 0.5, 6.0);
            ch.dsp.limiter_ceiling_db = safe_f(ch.dsp.limiter_ceiling_db, -0.5, -12.0, -0.05);
            ch.dsp.limiter_release_ms = safe_f(ch.dsp.limiter_release_ms, 60.0, 15.0, 500.0);

            // Deduplicate vst_slots by slot_index in 0..4 (keep last occurrence)
            let mut valid_slots: Vec<VstSlotModel> = ch
                .vst_slots
                .drain(..)
                .filter(|s| (0..4).contains(&s.slot_index))
                .collect();
            dedup_keep_last(&mut valid_slots, |s| s.slot_index);
            valid_slots.sort_by_key(|s| s.slot_index);
            ch.vst_slots = valid_slots;
        }

        // Prune orphaned cells whose channel_id or mix_id no longer exists
        let valid_ch_ids: std::collections::HashSet<i32> = self.channels.iter().map(|c| c.id).collect();
        let valid_mx_ids: std::collections::HashSet<i32> = self.mixes.iter().map(|m| m.id).collect();
        self.cells.retain(|c| valid_ch_ids.contains(&c.channel_id) && valid_mx_ids.contains(&c.mix_id));

        for cell in &mut self.cells {
            cell.volume = safe_f(cell.volume, 0.80, 0.0, 1.5);
        }

        for pad in &mut self.sound_pads {
            pad.play_mode = pad.play_mode.clamp(0, 3);
            pad.volume = safe_f(pad.volume, 0.90, 0.0, 2.0);
            pad.trim_start_sec = safe_f(pad.trim_start_sec, 0.0, 0.0, 3600.0);
            pad.trim_end_sec = safe_f(pad.trim_end_sec, 0.0, 0.0, 3600.0);
            if pad.trim_end_sec > 0.0 && pad.trim_start_sec > pad.trim_end_sec {
                pad.trim_start_sec = (pad.trim_end_sec - 0.05).max(0.0);
            }
            pad.fade_in_sec = safe_f(pad.fade_in_sec, 0.0, 0.0, 30.0);
            pad.fade_out_sec = safe_f(pad.fade_out_sec, 0.0, 0.0, 30.0);
        }

        // Reconcile next_*_id strictly above existing max IDs without wrapping (prevents overflow & collisions!)
        let max_ch = self.channels.iter().map(|c| c.id).max().unwrap_or(0);
        let max_mx = self.mixes.iter().map(|m| m.id).max().unwrap_or(0);
        let max_pd = self.sound_pads.iter().map(|p| p.id).max().unwrap_or(0);
        self.next_channel_id = self.next_channel_id.max(max_ch.saturating_add(1)).max(1);
        self.next_mix_id = self.next_mix_id.max(max_mx.saturating_add(1)).max(1);
        self.next_pad_id = self.next_pad_id.max(max_pd.saturating_add(1)).max(1);
    }
}

pub fn config_dir() -> PathBuf {
    let appdata = std::env::var("APPDATA").unwrap_or_else(|_| ".".to_string());
    let dir = PathBuf::from(appdata).join("BettterSoundSystem");
    let _ = std::fs::create_dir_all(&dir);
    dir
}

pub fn config_path() -> PathBuf {
    config_dir().join("config.json")
}

pub fn load_config_fast() -> Option<MixerConfig> {
    let path = config_path();
    let txt = std::fs::read_to_string(&path).ok()?;
    match serde_json::from_str::<MixerConfig>(&txt) {
        Ok(mut cfg) => {
            cfg.sanitize();
            Some(cfg)
        }
        Err(_) => {
            let ts = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_secs())
                .unwrap_or(0);
            let backup = path.with_file_name(format!("config.json.corrupt.{}", ts));
            let _ = std::fs::copy(&path, &backup);
            None
        }
    }
}

pub fn create_default_config(devices: &[AudioDeviceInfo]) -> MixerConfig {
    let default_render = devices
        .iter()
        .find(|d| !d.is_capture && d.is_default)
        .or_else(|| devices.iter().find(|d| !d.is_capture && !d.is_virtual))
        .map(|d| d.id.clone())
        .unwrap_or_default();
    let default_mic = devices
        .iter()
        .find(|d| d.is_capture && d.is_default && !d.is_virtual)
        .or_else(|| devices.iter().find(|d| d.is_capture && !d.is_virtual))
        .map(|d| d.id.clone())
        .unwrap_or_default();

    // Start Microphone with clean passthrough + gentle Clipguard Limiter so quieter mics
    // are never accidentally gated out on first launch (Noise Gate & NS can be enabled in FX Rack!)
    let mut mic_dsp = DspConfigModel::default();
    mic_dsp.high_pass_hz = 80.0;
    mic_dsp.noise_strength = 0.35;
    mic_dsp.gate_threshold_db = -50.0;
    mic_dsp.limiter_enabled = true;
    mic_dsp.limiter_ceiling_db = -1.0;

    let channels = vec![
        ChannelModel { id: 1, name: "System".into(), icon_kind: "System".into(), accent_hex: "#295C78".into(), custom_image_path: String::new(), source_type: 4, device_id: String::new(), process_names: vec![], master_volume: 0.85, muted: false, mute_hotkey: String::new(), dsp: DspConfigModel::default(), vst_slots: vec![] },
        ChannelModel { id: 2, name: "Game".into(), icon_kind: "Game".into(), accent_hex: "#6E3538".into(), custom_image_path: String::new(), source_type: 0, device_id: String::new(), process_names: vec!["VALORANT-Win64-Shipping.exe".into(), "cs2.exe".into(), "Minecraft.exe".into()], master_volume: 0.85, muted: false, mute_hotkey: String::new(), dsp: DspConfigModel::default(), vst_slots: vec![] },
        ChannelModel { id: 3, name: "Browser".into(), icon_kind: "Browser".into(), accent_hex: "#5A3F7A".into(), custom_image_path: String::new(), source_type: 0, device_id: String::new(), process_names: vec!["chrome.exe".into(), "msedge.exe".into(), "firefox.exe".into(), "brave.exe".into()], master_volume: 0.85, muted: false, mute_hotkey: String::new(), dsp: DspConfigModel::default(), vst_slots: vec![] },
        ChannelModel { id: 4, name: "Discord".into(), icon_kind: "Discord".into(), accent_hex: "#5865F2".into(), custom_image_path: String::new(), source_type: 0, device_id: String::new(), process_names: vec!["Discord.exe".into(), "DiscordPTB.exe".into()], master_volume: 0.85, muted: false, mute_hotkey: String::new(), dsp: DspConfigModel::default(), vst_slots: vec![] },
        ChannelModel { id: 5, name: "Music".into(), icon_kind: "Music".into(), accent_hex: "#9F2D3B".into(), custom_image_path: String::new(), source_type: 0, device_id: String::new(), process_names: vec!["Spotify.exe".into(), "vlc.exe".into()], master_volume: 0.80, muted: false, mute_hotkey: String::new(), dsp: DspConfigModel::default(), vst_slots: vec![] },
        ChannelModel { id: 6, name: "Soundboard".into(), icon_kind: "Soundboard".into(), accent_hex: "#C26119".into(), custom_image_path: String::new(), source_type: 3, device_id: String::new(), process_names: vec![], master_volume: 0.85, muted: false, mute_hotkey: String::new(), dsp: DspConfigModel::default(), vst_slots: vec![] },
        ChannelModel { id: 7, name: "Microphone".into(), icon_kind: "Mic".into(), accent_hex: "#3B67D6".into(), custom_image_path: String::new(), source_type: 1, device_id: default_mic, process_names: vec![], master_volume: 0.90, muted: false, mute_hotkey: String::new(), dsp: mic_dsp, vst_slots: vec![] },
    ];

    let mixes = vec![
        MixModel { id: 1, name: "Personal Mix".into(), icon_kind: "Headphones".into(), master_volume: 1.0, muted: false, output_device_ids: if default_render.is_empty() { vec![] } else { vec![default_render.clone()] }, mute_hotkey: String::new(), use_usb_virtual_mic: false },
        MixModel { id: 2, name: "Discord Mix".into(), icon_kind: "Broadcast".into(), master_volume: 1.0, muted: false, output_device_ids: vec![], mute_hotkey: String::new(), use_usb_virtual_mic: true },
        MixModel { id: 3, name: "Stream Mix".into(), icon_kind: "Stream".into(), master_volume: 1.0, muted: false, output_device_ids: vec![], mute_hotkey: String::new(), use_usb_virtual_mic: true },
        MixModel { id: 4, name: "Stream Mic".into(), icon_kind: "Mic".into(), master_volume: 1.0, muted: false, output_device_ids: vec![], mute_hotkey: String::new(), use_usb_virtual_mic: true },
    ];

    let mut cells = Vec::new();
    for ch in &channels {
        for m in &mixes {
            let routed = m.id == 1 || (m.id == 2 && (ch.id == 6 || ch.id == 7)) || (m.id == 3 && ch.id != 4) || (m.id == 4 && ch.id == 7);
            let muted = m.id == 1 && ch.id == 7;
            cells.push(MatrixCellModel { channel_id: ch.id, mix_id: m.id, routed, volume: 0.80, muted });
        }
    }

    MixerConfig {
        version: 1,
        active_profile_name: "Default".into(),
        monitor_mix_id: 1,
        monitor_device_id: default_render,
        monitor_volume: 1.0,
        monitor_muted: false,
        next_channel_id: 10,
        next_mix_id: 10,
        next_pad_id: 10,
        channels,
        mixes,
        cells,
        sound_pads: vec![
            SoundPadModel { id: 1, bank: "Main".into(), name: "Drop Audio Here".into(), emoji: "🎵".into(), color_hex: "#1E6B5C".into(), image_path: String::new(), file_path: String::new(), volume: 0.9, play_mode: 1, trim_start_sec: 0.0, trim_end_sec: 0.0, fade_in_sec: 0.0, fade_out_sec: 0.0, hotkey: String::new() },
            SoundPadModel { id: 2, bank: "Main".into(), name: "Airhorn / Alert".into(), emoji: "📢".into(), color_hex: "#9A3412".into(), image_path: String::new(), file_path: String::new(), volume: 0.9, play_mode: 1, trim_start_sec: 0.0, trim_end_sec: 0.0, fade_in_sec: 0.0, fade_out_sec: 0.0, hotkey: String::new() },
        ],
        settings: AppSettingsModel::default(),
    }
}

fn atomic_write_file(path: &Path, data: &[u8]) -> Result<(), String> {
    use std::io::Write;
    let file_name = path
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("file");
    let tmp = path.with_file_name(format!("{}.tmp.{}", file_name, std::process::id()));
    {
        let mut f = std::fs::OpenOptions::new()
            .create(true)
            .truncate(true)
            .write(true)
            .open(&tmp)
            .map_err(|e| e.to_string())?;
        f.write_all(data).map_err(|e| e.to_string())?;
        f.sync_all().map_err(|e| e.to_string())?;
    }
    let mut last_err = None;
    for attempt in 0..4 {
        match std::fs::rename(&tmp, path) {
            Ok(()) => return Ok(()),
            Err(e) => {
                let is_sharing = matches!(e.raw_os_error(), Some(5) | Some(32))
                    || e.kind() == std::io::ErrorKind::PermissionDenied;
                last_err = Some(e);
                if is_sharing && attempt < 3 {
                    std::thread::sleep(std::time::Duration::from_millis(15 * (1 << attempt)));
                    continue;
                }
                break;
            }
        }
    }
    let _ = std::fs::remove_file(&tmp);
    Err(last_err.map(|e| e.to_string()).unwrap_or_else(|| "atomic rename failed".into()))
}

pub fn save_config(cfg: &MixerConfig) {
    let path = config_path();
    if let Ok(json) = serde_json::to_string_pretty(cfg) {
        let _ = atomic_write_file(&path, json.as_bytes());
    }
}

pub fn export_profile(cfg: &MixerConfig, path: &Path) -> Result<(), String> {
    let json = serde_json::to_string_pretty(cfg).map_err(|e| e.to_string())?;
    atomic_write_file(path, json.as_bytes())
}

pub fn import_profile(path: &Path) -> Result<MixerConfig, String> {
    let txt = std::fs::read_to_string(path).map_err(|e| e.to_string())?;
    let mut cfg: MixerConfig = serde_json::from_str(&txt).map_err(|e| e.to_string())?;
    cfg.sanitize();
    Ok(cfg)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_sanitize_adversarial_fuzz() {
        let mut cfg = create_default_config(&[]);
        // 1. i32::MAX IDs must never wrap/overflow or collide
        cfg.channels[0].id = i32::MAX;
        cfg.mixes[0].id = i32::MAX;
        cfg.sound_pads[0].id = i32::MAX;
        cfg.next_channel_id = i32::MAX;
        cfg.next_mix_id = i32::MAX;
        cfg.next_pad_id = i32::MAX;

        // 2. Non-finite DSP and compact window coords
        cfg.channels[0].dsp.de_esser_amount = f32::NAN;
        cfg.channels[0].dsp.gain_db = f32::INFINITY;
        cfg.channels[0].dsp.eq_bands[0].filter_type = 99;
        cfg.channels[0].dsp.eq_bands[1].filter_type = -5;
        cfg.channels[0].source_type = 42;
        cfg.settings.compact_window_left = f64::INFINITY;
        cfg.settings.compact_window_top = f64::NAN;
        cfg.sound_pads[0].play_mode = -9;
        cfg.sound_pads[1].play_mode = 77;

        // 3. Duplicate channels, mixes, pads, vst_slots (keeping LAST) + out-of-range vst slot
        let mut ch_dup = cfg.channels[0].clone();
        ch_dup.name = "WinnerChannel".into();
        cfg.channels.push(ch_dup);

        let mut mx_dup = cfg.mixes[0].clone();
        mx_dup.name = "WinnerMix".into();
        cfg.mixes.push(mx_dup);

        let mut pad_dup = cfg.sound_pads[0].clone();
        pad_dup.name = "WinnerPad".into();
        cfg.sound_pads.push(pad_dup);

        cfg.channels.last_mut().unwrap().vst_slots = vec![
            VstSlotModel { slot_index: -1, name: "BadNeg".into(), ..Default::default() },
            VstSlotModel { slot_index: 4, name: "BadHigh".into(), ..Default::default() },
            VstSlotModel { slot_index: 2, name: "FirstSlot2".into(), ..Default::default() },
            VstSlotModel { slot_index: 2, name: "WinnerSlot2".into(), ..Default::default() },
        ];

        // 4. Duplicate cells (keeping LAST) + orphaned cells
        cfg.cells = vec![
            MatrixCellModel { channel_id: 2, mix_id: 2, routed: false, volume: 0.1, muted: true },
            MatrixCellModel { channel_id: 2, mix_id: 2, routed: true, volume: 0.9, muted: false },
            MatrixCellModel { channel_id: 9999, mix_id: 2, routed: true, volume: 0.5, muted: false },
            MatrixCellModel { channel_id: 2, mix_id: 8888, routed: true, volume: 0.5, muted: false },
        ];

        cfg.sanitize();

        assert_eq!(cfg.next_channel_id, i32::MAX);
        assert_eq!(cfg.next_mix_id, i32::MAX);
        assert_eq!(cfg.next_pad_id, i32::MAX);

        // Allocation wraps search cleanly to a free positive ID without colliding
        let new_ch_id = cfg.alloc_channel_id();
        assert!(new_ch_id >= 1 && new_ch_id != i32::MAX);
        assert!(cfg.channels.iter().all(|c| c.id != new_ch_id));

        // Dedup kept last entry
        let ch_max = cfg.channels.iter().find(|c| c.id == i32::MAX).unwrap();
        assert_eq!(ch_max.name, "WinnerChannel");
        assert_eq!(ch_max.source_type, 4);
        assert!((ch_max.dsp.de_esser_amount - 0.60).abs() < 1e-6);
        assert!((ch_max.dsp.gain_db - 0.0).abs() < 1e-6);
        assert_eq!(ch_max.dsp.eq_bands[0].filter_type, 6);
        assert_eq!(ch_max.dsp.eq_bands[1].filter_type, 0);
        assert_eq!(ch_max.vst_slots.len(), 1);
        assert_eq!(ch_max.vst_slots[0].name, "WinnerSlot2");

        assert_eq!(cfg.mixes.iter().find(|m| m.id == i32::MAX).unwrap().name, "WinnerMix");
        assert_eq!(cfg.sound_pads.iter().find(|p| p.id == i32::MAX).unwrap().name, "WinnerPad");
        assert_eq!(cfg.sound_pads.iter().find(|p| p.id == i32::MAX).unwrap().play_mode, 0);
        assert_eq!(cfg.sound_pads.iter().find(|p| p.id == 2).unwrap().play_mode, 3);

        // Orphaned cells pruned, duplicate cell kept last
        assert_eq!(cfg.cells.len(), 1);
        assert!(cfg.cells[0].routed);
        assert!((cfg.cells[0].volume - 0.9).abs() < 1e-6);

        // Compact coords sanitized, negative multi-monitor coords preserved
        assert!(!is_compact_pos_set(cfg.settings.compact_window_left, cfg.settings.compact_window_top));
        assert!(!is_compact_pos_set(-1.0, -1.0));
        assert!(is_compact_pos_set(-1920.0, 120.0));
        cfg.settings.compact_window_left = -1920.0;
        cfg.settings.compact_window_top = -100.0;
        cfg.sanitize();
        assert_eq!(cfg.settings.compact_window_left, -1920.0);
        assert_eq!(cfg.settings.compact_window_top, -100.0);
        assert!(is_compact_pos_set(cfg.settings.compact_window_left, cfg.settings.compact_window_top));
    }
}
