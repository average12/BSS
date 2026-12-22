#![allow(dead_code, non_camel_case_types)]

use std::ffi::CString;

pub const BSS_MAX_EQ_BANDS: usize = 8;
pub const BSS_SPECTRUM_BINS: usize = 64;
pub const BSS_MAX_STR: usize = 260;
pub const BSS_MAX_ID_STR: usize = 128;

pub fn to_wide_null(s: &str) -> Vec<u16> {
    let mut v: Vec<u16> = s.encode_utf16().collect();
    v.push(0);
    v
}

pub fn from_wide_buf(buf: &[u16]) -> String {
    let len = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
    String::from_utf16_lossy(&buf[..len])
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct BssAudioDeviceInfoRaw {
    pub id: [u16; BSS_MAX_ID_STR],
    pub name: [u16; BSS_MAX_STR],
    pub parent_id: [u16; BSS_MAX_ID_STR],
    pub is_capture: i32,
    pub is_default: i32,
    pub is_virtual: i32,
    pub sample_rate: i32,
    pub channels: i32,
}

impl Default for BssAudioDeviceInfoRaw {
    fn default() -> Self {
        unsafe { std::mem::zeroed() }
    }
}

#[derive(Clone, Debug)]
pub struct AudioDeviceInfo {
    pub id: String,
    pub name: String,
    pub parent_id: String,
    pub is_capture: bool,
    pub is_default: bool,
    pub is_virtual: bool,
    pub sample_rate: i32,
    pub channels: i32,
}

impl From<&BssAudioDeviceInfoRaw> for AudioDeviceInfo {
    fn from(r: &BssAudioDeviceInfoRaw) -> Self {
        Self {
            id: from_wide_buf(&r.id),
            name: from_wide_buf(&r.name),
            parent_id: from_wide_buf(&r.parent_id),
            is_capture: r.is_capture != 0,
            is_default: r.is_default != 0,
            is_virtual: r.is_virtual != 0,
            sample_rate: r.sample_rate,
            channels: r.channels,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct BssAudioSessionInfoRaw {
    pub process_id: u32,
    pub process_name: [u16; BSS_MAX_STR],
    pub display_name: [u16; BSS_MAX_STR],
    pub exe_path: [u16; BSS_MAX_STR],
    pub endpoint_id: [u16; BSS_MAX_ID_STR],
    pub peak_level: f32,
    pub session_volume: f32,
    pub is_muted: i32,
    pub is_active: i32,
}

impl Default for BssAudioSessionInfoRaw {
    fn default() -> Self {
        unsafe { std::mem::zeroed() }
    }
}

#[derive(Clone, Debug)]
pub struct AudioSessionInfo {
    pub process_id: u32,
    pub process_name: String,
    pub display_name: String,
    pub exe_path: String,
    pub endpoint_id: String,
    pub peak_level: f32,
    pub session_volume: f32,
    pub is_muted: bool,
    pub is_active: bool,
}

impl From<&BssAudioSessionInfoRaw> for AudioSessionInfo {
    fn from(r: &BssAudioSessionInfoRaw) -> Self {
        Self {
            process_id: r.process_id,
            process_name: from_wide_buf(&r.process_name),
            display_name: from_wide_buf(&r.display_name),
            exe_path: from_wide_buf(&r.exe_path),
            endpoint_id: from_wide_buf(&r.endpoint_id),
            peak_level: r.peak_level,
            session_volume: r.session_volume,
            is_muted: r.is_muted != 0,
            is_active: r.is_active != 0,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct BssEqBandParams {
    pub enabled: i32,
    pub filter_type: i32,
    pub frequency_hz: f32,
    pub gain_db: f32,
    pub q: f32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct BssDspParams {
    pub master_bypass: i32,
    pub gain_enabled: i32,
    pub gain_db: f32,
    pub pan: f32,
    pub mono_downmix: i32,
    pub noise_supp_enabled: i32,
    pub high_pass_hz: f32,
    pub noise_strength: f32,
    pub gate_enabled: i32,
    pub gate_threshold_db: f32,
    pub gate_attack_ms: f32,
    pub gate_hold_ms: f32,
    pub gate_release_ms: f32,
    pub gate_range_db: f32,
    pub eq_enabled: i32,
    pub eq_bands: [BssEqBandParams; BSS_MAX_EQ_BANDS],
    pub comp_enabled: i32,
    pub comp_threshold_db: f32,
    pub comp_ratio: f32,
    pub comp_attack_ms: f32,
    pub comp_release_ms: f32,
    pub comp_makeup_db: f32,
    pub comp_knee_db: f32,
    pub comp_sc_hpf_hz: f32,
    pub comp_mix: f32,
    pub comp_auto_makeup: i32,
    pub comp_lookahead_ms: f32,
    pub de_esser_enabled: i32,
    pub de_esser_freq_hz: f32,
    pub de_esser_thresh_db: f32,
    pub de_esser_amount: f32,
    pub de_esser_range_db: f32,
    pub de_esser_bandwidth_q: f32,
    pub de_esser_split_band: i32,
    pub de_esser_listen: i32,
    pub limiter_enabled: i32,
    pub limiter_ceiling_db: f32,
    pub limiter_release_ms: f32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct BssChannelMeters {
    pub channel_id: i32,
    pub pre_peak_l: f32,
    pub pre_peak_r: f32,
    pub post_peak_l: f32,
    pub post_peak_r: f32,
    pub rms: f32,
    pub gate_gain_db: f32,
    pub comp_gain_red_db: f32,
    pub comp_input_db: f32,
    pub de_esser_gain_red_db: f32,
    pub limiter_gain_red_db: f32,
    pub gate_open: i32,
    pub is_clipping: i32,
    pub active_app_count: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct BssMixMeters {
    pub mix_id: i32,
    pub peak_l: f32,
    pub peak_r: f32,
    pub rms: f32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct BssEngineTelemetry {
    pub cpu_load_percent: f32,
    pub audio_latency_ms: f32,
    pub sample_rate: i32,
    pub buffer_frames: i32,
    pub total_blocks: u64,
    pub xrun_count: u32,
    pub active_capture_streams: i32,
    pub active_render_streams: i32,
    pub active_soundboard_voices: i32,
    pub is_running: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct BssSoundPadState {
    pub pad_id: i32,
    pub is_playing: i32,
    pub progress: f32,
    pub duration_sec: f32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct BssAudioSpikeEvent {
    pub timestamp_ms: u64,
    pub block_index: u64,
    pub total_us: f32,
    pub lock_wait_us: f32,
    pub capture_us: f32,
    pub dsp_us: f32,
    pub vst_us: f32,
    pub mix_us: f32,
    pub render_us: f32,
    pub jitter_us: f32,
    pub xrun_delta: u32,
    pub slowest_channel_id: i32,
    pub slowest_channel_us: f32,
    pub reason_mask: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct BssPerfWindowSnapshot {
    pub blocks_in_window: u32,
    pub spikes_in_window: u32,
    pub xruns_in_window: u32,
    pub slowest_channel_id: i32,
    pub total_p50_us: f32,
    pub total_p95_us: f32,
    pub total_p99_us: f32,
    pub total_max_us: f32,
    pub lock_wait_max_us: f32,
    pub capture_max_us: f32,
    pub dsp_max_us: f32,
    pub vst_max_us: f32,
    pub mix_max_us: f32,
    pub render_max_us: f32,
    pub jitter_max_us: f32,
    pub slowest_channel_max_us: f32,
}

#[link(name = "BssAudioEngine")]
extern "C" {
    pub fn bss_engine_init(sample_rate: i32, buffer_frames: i32) -> i32;
    pub fn bss_engine_shutdown();
    pub fn bss_engine_get_telemetry(out_telemetry: *mut BssEngineTelemetry) -> i32;
    pub fn bss_engine_set_perf_telemetry(enabled: i32);
    pub fn bss_engine_poll_perf_window(out_window: *mut BssPerfWindowSnapshot) -> i32;
    pub fn bss_engine_drain_spikes(out_events: *mut BssAudioSpikeEvent, max_count: i32) -> i32;

    pub fn bss_enum_devices(out_devices: *mut BssAudioDeviceInfoRaw, max_devices: i32) -> i32;
    pub fn bss_enum_sessions(out_sessions: *mut BssAudioSessionInfoRaw, max_sessions: i32) -> i32;
    pub fn bss_set_silent_sink_device(device_id: *const u16) -> i32;
    pub fn bss_route_app_to_device(process_id: u32, device_id: *const u16) -> i32;
    pub fn bss_restore_all_app_routes() -> i32;
    pub fn bss_test_policy_config() -> i32;
    pub fn bss_rename_audio_endpoint(
        device_id: *const u16,
        new_device_desc: *const u16,
        new_interface_name: *const u16,
    ) -> i32;
    pub fn bss_get_device_sidetone_state(device_id: *const u16) -> i32;
    pub fn bss_set_device_sidetone_muted(device_id: *const u16, muted: i32) -> i32;
    pub fn bss_get_device_change_seq() -> u64;

    // Unlimited Virtual USB Microphones (Capture-Only for Mixes -> Discord/OBS Input Devices)
    pub fn bss_usb_mic_driver_available() -> i32;
    pub fn bss_usb_mic_enable_for_mix(mix_id: i32, mix_name: *const u16) -> i32;
    pub fn bss_usb_mic_disable_for_mix(mix_id: i32) -> i32;
    pub fn bss_usb_mic_rename_for_mix(mix_id: i32, mix_name: *const u16) -> i32;
    pub fn bss_usb_mic_get_endpoint_id(mix_id: i32, out_id: *mut u16, max_len: i32) -> i32;
    pub fn bss_usb_mic_active_count() -> i32;

    // Unlimited Virtual USB Playback Sinks (Playback-Only for Input Channels -> Windows/Discord Output Devices)
    pub fn bss_usb_ch_enable(channel_id: i32, channel_name: *const u16) -> i32;
    pub fn bss_usb_ch_disable(channel_id: i32) -> i32;
    pub fn bss_usb_ch_rename(channel_id: i32, channel_name: *const u16) -> i32;
    pub fn bss_usb_ch_get_endpoint_id(channel_id: i32, out_id: *mut u16, max_len: i32) -> i32;
    pub fn bss_usb_ch_active_count() -> i32;

    pub fn bss_channel_upsert(
        channel_id: i32,
        source_type: i32,
        device_id: *const u16,
        process_names_semi: *const u16,
        master_volume: f32,
        muted: i32,
    ) -> i32;
    pub fn bss_channel_remove(channel_id: i32) -> i32;
    pub fn bss_channel_set_volume(channel_id: i32, volume: f32, muted: i32) -> i32;
    pub fn bss_channel_set_dsp(channel_id: i32, params: *const BssDspParams) -> i32;

    pub fn bss_mix_upsert(
        mix_id: i32,
        master_volume: f32,
        muted: i32,
        output_device_ids_semi: *const u16,
    ) -> i32;
    pub fn bss_mix_remove(mix_id: i32) -> i32;
    pub fn bss_set_monitor_routing(
        monitor_mix_id: i32,
        monitor_device_id: *const u16,
        monitor_volume: f32,
        monitor_muted: i32,
    ) -> i32;

    pub fn bss_matrix_set_cell(
        channel_id: i32,
        mix_id: i32,
        routed: i32,
        volume: f32,
        muted: i32,
    ) -> i32;

    pub fn bss_get_channel_meters(out_meters: *mut BssChannelMeters, max_count: i32) -> i32;
    pub fn bss_get_mix_meters(out_meters: *mut BssMixMeters, max_count: i32) -> i32;
    pub fn bss_channel_get_spectrum(channel_id: i32, out_bins_db: *mut f32, bin_count: i32) -> i32;

    pub fn bss_soundboard_load_pad_ex(
        pad_id: i32,
        file_path: *const u16,
        volume: f32,
        play_mode: i32,
        trim_start_sec: f32,
        trim_end_sec: f32,
        fade_in_sec: f32,
        fade_out_sec: f32,
    ) -> i32;
    pub fn bss_soundboard_get_waveform(
        pad_id: i32,
        out_peaks: *mut f32,
        peak_count: i32,
        out_duration_sec: *mut f32,
    ) -> i32;
    pub fn bss_soundboard_unload_pad(pad_id: i32) -> i32;
    pub fn bss_soundboard_trigger(pad_id: i32) -> i32;
    pub fn bss_soundboard_stop_pad(pad_id: i32) -> i32;
    pub fn bss_soundboard_stop_all();
    pub fn bss_soundboard_get_states(out_states: *mut BssSoundPadState, max_count: i32) -> i32;

    pub fn bss_vst3_add_to_channel(
        channel_id: i32,
        slot_index: i32,
        plugin_path: *const u16,
        class_id_hex: *const i8,
    ) -> i32;
    pub fn bss_vst3_remove_from_channel(channel_id: i32, slot_index: i32) -> i32;
    pub fn bss_vst3_set_bypass(channel_id: i32, slot_index: i32, bypassed: i32) -> i32;
    pub fn bss_vst3_open_editor(
        channel_id: i32,
        slot_index: i32,
        window_title: *const u16,
    ) -> i32;
    pub fn bss_vst3_close_editor(channel_id: i32, slot_index: i32) -> i32;
    pub fn bss_vst3_get_state(channel_id: i32, slot_index: i32, out_base64: *mut u8, max_len: i32) -> i32;
    pub fn bss_vst3_set_state(channel_id: i32, slot_index: i32, state_base64: *const i8) -> i32;
}

pub fn enum_devices() -> Vec<AudioDeviceInfo> {
    let mut raw = vec![BssAudioDeviceInfoRaw::default(); 64];
    let n = (unsafe { bss_enum_devices(raw.as_mut_ptr(), raw.len() as i32) }.max(0) as usize).min(raw.len());
    (0..n).map(|i| AudioDeviceInfo::from(&raw[i])).collect()
}

pub fn enum_sessions() -> Vec<AudioSessionInfo> {
    let mut raw = vec![BssAudioSessionInfoRaw::default(); 128];
    let n = (unsafe { bss_enum_sessions(raw.as_mut_ptr(), raw.len() as i32) }.max(0) as usize).min(raw.len());
    (0..n).map(|i| AudioSessionInfo::from(&raw[i])).collect()
}

pub fn rename_audio_endpoint(dev_id: &str, desc: &str, iface_brand: &str) -> bool {
    let id = to_wide_null(dev_id);
    let d = to_wide_null(desc);
    let b = to_wide_null(iface_brand);
    unsafe { bss_rename_audio_endpoint(id.as_ptr(), d.as_ptr(), b.as_ptr()) != 0 }
}

/// Returns: -1 = no hardware sidetone on endpoint, 0 = active/unmuted, 1 = muted
pub fn get_device_sidetone_state(dev_id: &str) -> i32 {
    if dev_id.is_empty() {
        return -1;
    }
    let id = to_wide_null(dev_id);
    unsafe { bss_get_device_sidetone_state(id.as_ptr()) }
}

pub fn set_device_sidetone_muted(dev_id: &str, muted: bool) -> bool {
    if dev_id.is_empty() {
        return false;
    }
    let id = to_wide_null(dev_id);
    unsafe { bss_set_device_sidetone_muted(id.as_ptr(), muted as i32) != 0 }
}

pub fn usb_mic_get_endpoint(mix_id: i32) -> String {
    let mut buf = [0u16; BSS_MAX_ID_STR];
    let ok = unsafe { bss_usb_mic_get_endpoint_id(mix_id, buf.as_mut_ptr(), buf.len() as i32) };
    if ok != 0 {
        from_wide_buf(&buf)
    } else {
        String::new()
    }
}

pub fn usb_ch_get_endpoint(ch_id: i32) -> String {
    let mut buf = [0u16; BSS_MAX_ID_STR];
    let ok = unsafe { bss_usb_ch_get_endpoint_id(ch_id, buf.as_mut_ptr(), buf.len() as i32) };
    if ok != 0 {
        from_wide_buf(&buf)
    } else {
        String::new()
    }
}

pub fn vst3_add(ch_id: i32, slot: i32, path: &str, cid: &str) -> bool {
    let wp = to_wide_null(path);
    let cs = CString::new(cid).unwrap_or_default();
    unsafe { bss_vst3_add_to_channel(ch_id, slot, wp.as_ptr(), cs.as_ptr()) != 0 }
}

pub fn vst3_get_state(ch_id: i32, slot: i32) -> String {
    let mut buf = vec![0u8; 512 * 1024];
    let n = (unsafe { bss_vst3_get_state(ch_id, slot, buf.as_mut_ptr(), buf.len() as i32) }.max(0) as usize).min(buf.len());
    if n > 0 {
        buf.truncate(n);
        if let Some(nul) = buf.iter().position(|&b| b == 0) {
            buf.truncate(nul);
        }
        String::from_utf8(buf).unwrap_or_default()
    } else {
        String::new()
    }
}

pub fn vst3_set_state(ch_id: i32, slot: i32, state_b64: &str) -> bool {
    if state_b64.is_empty() {
        return false;
    }
    let Ok(cs) = CString::new(state_b64) else { return false; };
    unsafe { bss_vst3_set_state(ch_id, slot, cs.as_ptr()) != 0 }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::mem::{align_of, offset_of, size_of};

    #[test]
    fn test_ffi_abi_struct_contracts() {
        assert_eq!(size_of::<BssAudioDeviceInfoRaw>(), 1052);
        assert_eq!(align_of::<BssAudioDeviceInfoRaw>(), 4);
        assert_eq!(offset_of!(BssAudioDeviceInfoRaw, id), 0);
        assert_eq!(offset_of!(BssAudioDeviceInfoRaw, name), 256);
        assert_eq!(offset_of!(BssAudioDeviceInfoRaw, parent_id), 776);
        assert_eq!(offset_of!(BssAudioDeviceInfoRaw, is_capture), 1032);
        assert_eq!(offset_of!(BssAudioDeviceInfoRaw, channels), 1048);

        assert_eq!(size_of::<BssAudioSessionInfoRaw>(), 1836);
        assert_eq!(align_of::<BssAudioSessionInfoRaw>(), 4);
        assert_eq!(offset_of!(BssAudioSessionInfoRaw, process_id), 0);
        assert_eq!(offset_of!(BssAudioSessionInfoRaw, process_name), 4);
        assert_eq!(offset_of!(BssAudioSessionInfoRaw, endpoint_id), 1564);
        assert_eq!(offset_of!(BssAudioSessionInfoRaw, peak_level), 1820);
        assert_eq!(offset_of!(BssAudioSessionInfoRaw, is_active), 1832);

        assert_eq!(size_of::<BssEqBandParams>(), 20);
        assert_eq!(align_of::<BssEqBandParams>(), 4);
        assert_eq!(offset_of!(BssEqBandParams, q), 16);

        assert_eq!(size_of::<BssDspParams>(), 308);
        assert_eq!(align_of::<BssDspParams>(), 4);
        assert_eq!(offset_of!(BssDspParams, eq_bands), 60);
        assert_eq!(offset_of!(BssDspParams, comp_enabled), 220);
        assert_eq!(offset_of!(BssDspParams, de_esser_enabled), 264);
        assert_eq!(offset_of!(BssDspParams, limiter_enabled), 296);
        assert_eq!(offset_of!(BssDspParams, limiter_release_ms), 304);

        assert_eq!(size_of::<BssChannelMeters>(), 56);
        assert_eq!(align_of::<BssChannelMeters>(), 4);
        assert_eq!(offset_of!(BssChannelMeters, active_app_count), 52);

        assert_eq!(size_of::<BssMixMeters>(), 16);
        assert_eq!(align_of::<BssMixMeters>(), 4);
        assert_eq!(offset_of!(BssMixMeters, rms), 12);

        assert_eq!(size_of::<BssEngineTelemetry>(), 48);
        assert_eq!(align_of::<BssEngineTelemetry>(), 8);
        assert_eq!(offset_of!(BssEngineTelemetry, total_blocks), 16);
        assert_eq!(offset_of!(BssEngineTelemetry, xrun_count), 24);
        assert_eq!(offset_of!(BssEngineTelemetry, is_running), 40);

        assert_eq!(size_of::<BssSoundPadState>(), 16);
        assert_eq!(align_of::<BssSoundPadState>(), 4);
        assert_eq!(offset_of!(BssSoundPadState, duration_sec), 12);

        assert_eq!(size_of::<BssAudioSpikeEvent>(), 64);
        assert_eq!(align_of::<BssAudioSpikeEvent>(), 8);
        assert_eq!(offset_of!(BssAudioSpikeEvent, block_index), 8);
        assert_eq!(offset_of!(BssAudioSpikeEvent, total_us), 16);
        assert_eq!(offset_of!(BssAudioSpikeEvent, xrun_delta), 48);
        assert_eq!(offset_of!(BssAudioSpikeEvent, reason_mask), 60);

        assert_eq!(size_of::<BssPerfWindowSnapshot>(), 64);
        assert_eq!(align_of::<BssPerfWindowSnapshot>(), 4);
        assert_eq!(offset_of!(BssPerfWindowSnapshot, total_p50_us), 16);
        assert_eq!(offset_of!(BssPerfWindowSnapshot, slowest_channel_max_us), 60);
    }
}
