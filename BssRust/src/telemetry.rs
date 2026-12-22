use crate::config::MixerConfig;
use crate::ffi::{
    bss_engine_drain_spikes, bss_engine_get_telemetry, bss_engine_poll_perf_window,
    bss_engine_set_perf_telemetry, bss_usb_ch_active_count, bss_usb_mic_active_count,
    BssAudioSpikeEvent, BssEngineTelemetry, BssPerfWindowSnapshot,
};
use serde_json::json;
use std::collections::HashMap;
use std::fs::{self, File, OpenOptions};
use std::io::{BufWriter, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};
use windows_sys::Win32::Foundation::{CloseHandle, FILETIME, INVALID_HANDLE_VALUE};
use windows_sys::Win32::System::Diagnostics::ToolHelp::{
    CreateToolhelp32Snapshot, Thread32First, Thread32Next, TH32CS_SNAPTHREAD, THREADENTRY32,
};
use windows_sys::Win32::System::ProcessStatus::{K32GetProcessMemoryInfo, PROCESS_MEMORY_COUNTERS_EX};
use windows_sys::Win32::System::Threading::{
    GetCurrentProcess, GetCurrentProcessId, GetProcessHandleCount, GetProcessTimes,
    GetThreadPriority, GetThreadTimes, OpenThread, SetThreadPriority, THREAD_PRIORITY_BELOW_NORMAL,
    THREAD_QUERY_LIMITED_INFORMATION,
};

const MAX_FILE_BYTES: u64 = 5 * 1024 * 1024; // 5 MB per segment
const MAX_ROTATED_FILES: usize = 4;          // flight.jsonl + flight.1..4.jsonl = 25 MB max disk
const SAMPLE_INTERVAL_SECS: u64 = 5;

fn app_data_root() -> PathBuf {
    let base = std::env::var("APPDATA").unwrap_or_else(|_| ".".to_string());
    PathBuf::from(base).join("BettterSoundSystem")
}

/// Telemetry is strictly machine-local opt-in: activates ONLY if
/// `%APPDATA%\BettterSoundSystem\telemetry.enabled` exists OR `BSS_TELEMETRY=1`.
/// On all other machines (friends / MSI installs), this stays 100% dormant (0 CPU, 0 disk).
pub fn is_machine_telemetry_enabled() -> bool {
    if let Ok(v) = std::env::var("BSS_TELEMETRY") {
        if v == "1" || v.eq_ignore_ascii_case("true") {
            return true;
        }
    }
    app_data_root().join("telemetry.enabled").exists()
}

fn unix_ms_now() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn filetime_to_100ns(ft: FILETIME) -> u64 {
    ((ft.dwHighDateTime as u64) << 32) | (ft.dwLowDateTime as u64)
}

struct ProcessSnapshot {
    cpu_100ns: u64,
    ws_mb: f64,
    private_mb: f64,
    handles: u32,
    threads: u32,
}

fn sample_process_fast() -> ProcessSnapshot {
    let proc = unsafe { GetCurrentProcess() };

    let mut creation = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
    let mut exit = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
    let mut kernel = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
    let mut user = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
    let cpu_100ns = unsafe {
        if GetProcessTimes(proc, &mut creation, &mut exit, &mut kernel, &mut user) != 0 {
            filetime_to_100ns(kernel) + filetime_to_100ns(user)
        } else {
            0
        }
    };

    let mut pmc: PROCESS_MEMORY_COUNTERS_EX = unsafe { std::mem::zeroed() };
    pmc.cb = std::mem::size_of::<PROCESS_MEMORY_COUNTERS_EX>() as u32;
    let (ws_mb, private_mb) = unsafe {
        if K32GetProcessMemoryInfo(
            proc,
            (&mut pmc as *mut PROCESS_MEMORY_COUNTERS_EX).cast(),
            pmc.cb,
        ) != 0
        {
            (
                pmc.WorkingSetSize as f64 / (1024.0 * 1024.0),
                pmc.PrivateUsage as f64 / (1024.0 * 1024.0),
            )
        } else {
            (0.0, 0.0)
        }
    };

    let mut handles: u32 = 0;
    unsafe {
        let _ = GetProcessHandleCount(proc, &mut handles);
    }

    ProcessSnapshot {
        cpu_100ns,
        ws_mb,
        private_mb,
        handles,
        threads: 0,
    }
}

/// Only invoked on spikes or 60s baseline ticks (CreateToolhelp32Snapshot walks all OS threads).
fn sample_top_threads(thread_cpu_map: &mut HashMap<u32, (u64, i32)>) -> (u32, Vec<(u32, i32, f64)>) {
    let pid = unsafe { GetCurrentProcessId() };
    let mut live_tids: HashMap<u32, (u64, i32)> = HashMap::with_capacity(48);
    let mut deltas: Vec<(u32, i32, f64)> = Vec::new();
    let mut thread_count: u32 = 0;

    unsafe {
        let snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if snap != INVALID_HANDLE_VALUE && !snap.is_null() {
            let mut te: THREADENTRY32 = std::mem::zeroed();
            te.dwSize = std::mem::size_of::<THREADENTRY32>() as u32;
            if Thread32First(snap, &mut te) != 0 {
                loop {
                    if te.th32OwnerProcessID == pid {
                        thread_count += 1;
                        let h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, 0, te.th32ThreadID);
                        if !h.is_null() {
                            let mut tc = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
                            let mut tx = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
                            let mut tk = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
                            let mut tu = FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
                            if GetThreadTimes(h, &mut tc, &mut tx, &mut tk, &mut tu) != 0 {
                                let tot = filetime_to_100ns(tk) + filetime_to_100ns(tu);
                                let prio = GetThreadPriority(h);
                                live_tids.insert(te.th32ThreadID, (tot, prio));
                                if let Some(&(prev_tot, _)) = thread_cpu_map.get(&te.th32ThreadID) {
                                    if tot > prev_tot {
                                        let delta_ms = (tot - prev_tot) as f64 / 10_000.0;
                                        deltas.push((te.th32ThreadID, prio, delta_ms));
                                    }
                                }
                            }
                            CloseHandle(h);
                        }
                    }
                    if Thread32Next(snap, &mut te) == 0 {
                        break;
                    }
                }
            }
            CloseHandle(snap);
        }
    }
    *thread_cpu_map = live_tids;
    deltas.sort_by(|a, b| b.2.partial_cmp(&a.2).unwrap_or(std::cmp::Ordering::Equal));
    deltas.truncate(4);
    (thread_count, deltas)
}

fn decode_reason_mask(mask: u32) -> Vec<&'static str> {
    let mut out = Vec::new();
    if mask & (1 << 0) != 0 { out.push("audio_overrun"); }
    if mask & (1 << 1) != 0 { out.push("lock_wait"); }
    if mask & (1 << 2) != 0 { out.push("timer_jitter"); }
    if mask & (1 << 3) != 0 { out.push("xrun"); }
    if mask & (1 << 4) != 0 { out.push("dsp_hot"); }
    if mask & (1 << 5) != 0 { out.push("vst_hot"); }
    out
}

struct RotatingJsonlWriter {
    dir: PathBuf,
    current_path: PathBuf,
    writer: Option<BufWriter<File>>,
    bytes_written: u64,
    next_rotate_at: u64,
}

impl RotatingJsonlWriter {
    fn new(dir: PathBuf) -> Self {
        let _ = fs::create_dir_all(&dir);
        let current_path = dir.join("flight.jsonl");
        let existing_len = fs::metadata(&current_path).map(|m| m.len()).unwrap_or(0);
        let writer = OpenOptions::new()
            .create(true)
            .append(true)
            .open(&current_path)
            .ok()
            .map(BufWriter::new);
        Self {
            dir,
            current_path,
            writer,
            bytes_written: existing_len,
            next_rotate_at: MAX_FILE_BYTES,
        }
    }

    fn rotate_if_needed(&mut self) {
        if self.bytes_written < self.next_rotate_at {
            return;
        }
        if let Some(mut w) = self.writer.take() {
            let _ = w.flush();
        }
        // Shift flight.3.jsonl -> flight.4.jsonl, ..., flight.jsonl -> flight.1.jsonl
        let mut rotated_current = true;
        for i in (1..=MAX_ROTATED_FILES).rev() {
            let dst = self.dir.join(format!("flight.{}.jsonl", i));
            if i == MAX_ROTATED_FILES {
                let _ = fs::remove_file(&dst);
            }
            let src = if i == 1 {
                self.current_path.clone()
            } else {
                self.dir.join(format!("flight.{}.jsonl", i - 1))
            };
            if src.exists() {
                if fs::rename(&src, &dst).is_err() && i == 1 {
                    rotated_current = false;
                }
            }
        }
        if rotated_current {
            self.writer = OpenOptions::new()
                .create(true)
                .truncate(true)
                .write(true)
                .open(&self.current_path)
                .ok()
                .map(BufWriter::new);
            self.bytes_written = 0;
            self.next_rotate_at = MAX_FILE_BYTES;
        } else {
            // Rename failed (e.g. locked by AV/viewer) — reopen in append mode so logs are NEVER wiped!
            let existing_len = fs::metadata(&self.current_path).map(|m| m.len()).unwrap_or(self.bytes_written);
            self.writer = OpenOptions::new()
                .create(true)
                .append(true)
                .open(&self.current_path)
                .ok()
                .map(BufWriter::new);
            self.bytes_written = existing_len;
            self.next_rotate_at = existing_len.saturating_add(64 * 1024);
        }
    }

    fn write_json(&mut self, val: &serde_json::Value) {
        self.rotate_if_needed();
        if let Some(w) = self.writer.as_mut() {
            if let Ok(line) = serde_json::to_string(val) {
                let bytes = line.as_bytes();
                if w.write_all(bytes).is_ok() && w.write_all(b"\n").is_ok() {
                    self.bytes_written += bytes.len() as u64 + 1;
                }
            }
        }
    }

    fn flush(&mut self) {
        if let Some(w) = self.writer.as_mut() {
            let _ = w.flush();
        }
    }
}

struct SharedUiStats {
    visible: AtomicBool,
    frames: AtomicU32,
    max_frame_us: AtomicU32,
    total_frame_us: AtomicU64,
    channel_names: Mutex<HashMap<i32, String>>,
}

pub struct FlightRecorder {
    enabled: bool,
    stop: Arc<AtomicBool>,
    ui: Arc<SharedUiStats>,
    worker: Option<JoinHandle<()>>,
}

impl FlightRecorder {
    pub fn start_if_enabled(cfg: &MixerConfig) -> Self {
        let stop = Arc::new(AtomicBool::new(false));
        let mut ch_map = HashMap::new();
        for c in &cfg.channels {
            ch_map.insert(c.id, c.name.clone());
        }
        let ui = Arc::new(SharedUiStats {
            visible: AtomicBool::new(true),
            frames: AtomicU32::new(0),
            max_frame_us: AtomicU32::new(0),
            total_frame_us: AtomicU64::new(0),
            channel_names: Mutex::new(ch_map),
        });

        if !is_machine_telemetry_enabled() {
            return Self {
                enabled: false,
                stop,
                ui,
                worker: None,
            };
        }

        let stop_bg = stop.clone();
        let ui_bg = ui.clone();
        let sr = cfg.settings.sample_rate;
        let bf = cfg.settings.buffer_frames;
        let worker = std::thread::Builder::new()
            .name("bss-telemetry".into())
            .spawn(move || {
                // Keep telemetry strictly below-normal priority so it can NEVER compete with audio/UI
                unsafe {
                    let cur = windows_sys::Win32::System::Threading::GetCurrentThread();
                    SetThreadPriority(cur, THREAD_PRIORITY_BELOW_NORMAL);
                }
                let dir = app_data_root().join("telemetry");
                let mut writer = RotatingJsonlWriter::new(dir);
                let start_instant = Instant::now();
                let pid = unsafe { GetCurrentProcessId() };
                let logical_cores = std::thread::available_parallelism()
                    .map(|n| n.get() as u32)
                    .unwrap_or(1)
                    .max(1);
                let host = std::env::var("COMPUTERNAME").unwrap_or_else(|_| "unknown".into());

                // Enable C++ zero-overhead stage profiling once engine is initialized
                unsafe { bss_engine_set_perf_telemetry(1) };

                let ch_snapshot: HashMap<String, String> = ui_bg
                    .channel_names
                    .lock()
                    .map(|m| m.iter().map(|(k, v)| (k.to_string(), v.clone())).collect())
                    .unwrap_or_default();

                writer.write_json(&json!({
                    "type": "session_start",
                    "ts_ms": unix_ms_now(),
                    "version": "2.0.26",
                    "pid": pid,
                    "host": host,
                    "logical_cores": logical_cores,
                    "sample_rate": sr,
                    "buffer_frames": bf,
                    "channels": ch_snapshot,
                }));
                writer.flush();

                let mut thread_cpu_map: HashMap<u32, (u64, i32)> = HashMap::new();
                let mut prev_proc = sample_process_fast();
                let (mut last_thread_count, _) = sample_top_threads(&mut thread_cpu_map);
                prev_proc.threads = last_thread_count;
                let mut prev_wall = Instant::now();
                let mut spike_buf = vec![BssAudioSpikeEvent::default(); 64];

                // Wake every 250ms to check stop flag quickly; emit sample every SAMPLE_INTERVAL_SECS
                let mut ticks_250ms = 0u32;
                let mut sample_idx = 0u32;
                let ticks_per_sample = (SAMPLE_INTERVAL_SECS * 4) as u32;

                while !stop_bg.load(Ordering::Acquire) {
                    std::thread::sleep(Duration::from_millis(250));
                    if stop_bg.load(Ordering::Acquire) {
                        break;
                    }
                    ticks_250ms += 1;
                    if ticks_250ms < ticks_per_sample {
                        continue;
                    }
                    ticks_250ms = 0;
                    sample_idx = sample_idx.wrapping_add(1);

                    // Re-assert flag in case engine finished async bootstrap after thread started
                    unsafe { bss_engine_set_perf_telemetry(1) };

                    let now_wall = Instant::now();
                    let dt_s = now_wall.duration_since(prev_wall).as_secs_f64().max(0.1);
                    prev_wall = now_wall;

                    let mut cur_proc = sample_process_fast();
                    let d_cpu_s = cur_proc.cpu_100ns.saturating_sub(prev_proc.cpu_100ns) as f64 / 1e7;
                    let cpu_1core_pct = (d_cpu_s / dt_s) * 100.0;
                    let cpu_total_pct = cpu_1core_pct / (logical_cores as f64);

                    let ws_delta_mb = cur_proc.ws_mb - prev_proc.ws_mb;
                    let priv_delta_mb = cur_proc.private_mb - prev_proc.private_mb;
                    let handle_delta = cur_proc.handles as i64 - prev_proc.handles as i64;

                    let ui_vis = ui_bg.visible.load(Ordering::Relaxed);
                    let ui_frames = ui_bg.frames.swap(0, Ordering::Relaxed);
                    let ui_max_us = ui_bg.max_frame_us.swap(0, Ordering::Relaxed);
                    let ui_tot_us = ui_bg.total_frame_us.swap(0, Ordering::Relaxed);
                    let ui_avg_ms = if ui_frames > 0 {
                        (ui_tot_us as f64 / ui_frames as f64) / 1000.0
                    } else {
                        0.0
                    };
                    let ui_max_ms = ui_max_us as f64 / 1000.0;

                    let mut os_reasons: Vec<&'static str> = Vec::new();
                    if cpu_1core_pct > 10.0 { os_reasons.push("cpu_spike"); }
                    if ws_delta_mb > 15.0 || priv_delta_mb > 15.0 { os_reasons.push("ram_jump"); }
                    if handle_delta > 40 { os_reasons.push("handle_jump"); }
                    if ui_max_ms > 40.0 { os_reasons.push("ui_hitch"); }

                    // Only walk OS thread list on anomaly spikes or every 60s baseline (eliminates 95% of telemetry kernel CPU!)
                    let top_threads = if !os_reasons.is_empty() || (sample_idx % 12 == 0) {
                        let (tc, td) = sample_top_threads(&mut thread_cpu_map);
                        last_thread_count = tc;
                        td
                    } else {
                        Vec::new()
                    };
                    cur_proc.threads = last_thread_count;
                    prev_proc = cur_proc;

                    let mut eng_tel = BssEngineTelemetry::default();
                    let mut perf_win = BssPerfWindowSnapshot::default();
                    let (usb_mics, usb_sinks, n_spikes) = unsafe {
                        bss_engine_get_telemetry(&mut eng_tel);
                        bss_engine_poll_perf_window(&mut perf_win);
                        let n = bss_engine_drain_spikes(spike_buf.as_mut_ptr(), spike_buf.len() as i32);
                        (
                            bss_usb_mic_active_count(),
                            bss_usb_ch_active_count(),
                            (n.max(0) as usize).min(spike_buf.len()),
                        )
                    };

                    let ch_names = ui_bg.channel_names.lock().ok();
                    let resolve_ch = |id: i32| -> String {
                        if id < 0 {
                            return String::new();
                        }
                        ch_names
                            .as_ref()
                            .and_then(|m| m.get(&id).cloned())
                            .unwrap_or_else(|| format!("ch#{}", id))
                    };

                    let now_ms = unix_ms_now();
                    let uptime_s = start_instant.elapsed().as_secs();

                    // 1. Emit every C++ audio spike event with exact stage & channel breakdown
                    for ev in &spike_buf[..n_spikes] {
                        let reasons = decode_reason_mask(ev.reason_mask);
                        writer.write_json(&json!({
                            "type": "spike",
                            "kind": "audio",
                            "ts_ms": ev.timestamp_ms,
                            "uptime_s": uptime_s,
                            "block": ev.block_index,
                            "reasons": reasons,
                            "total_us": (ev.total_us * 10.0).round() / 10.0,
                            "lock_wait_us": (ev.lock_wait_us * 10.0).round() / 10.0,
                            "capture_us": (ev.capture_us * 10.0).round() / 10.0,
                            "dsp_us": (ev.dsp_us * 10.0).round() / 10.0,
                            "vst_us": (ev.vst_us * 10.0).round() / 10.0,
                            "mix_us": (ev.mix_us * 10.0).round() / 10.0,
                            "render_us": (ev.render_us * 10.0).round() / 10.0,
                            "jitter_us": (ev.jitter_us * 10.0).round() / 10.0,
                            "xrun_delta": ev.xrun_delta,
                            "slowest_ch_id": ev.slowest_channel_id,
                            "slowest_ch": resolve_ch(ev.slowest_channel_id),
                            "slowest_ch_us": (ev.slowest_channel_us * 10.0).round() / 10.0,
                        }));
                    }

                    // 2. Emit OS / CPU / RAM / UI anomaly spike with top hottest OS threads!
                    if !os_reasons.is_empty() {
                        let threads_json: Vec<_> = top_threads
                            .iter()
                            .map(|(tid, prio, ms)| json!({"tid": tid, "prio": prio, "cpu_ms": (ms * 10.0).round() / 10.0}))
                            .collect();
                        writer.write_json(&json!({
                            "type": "spike",
                            "kind": "process",
                            "ts_ms": now_ms,
                            "uptime_s": uptime_s,
                            "reasons": os_reasons,
                            "cpu_1core_pct": (cpu_1core_pct * 100.0).round() / 100.0,
                            "cpu_total_pct": (cpu_total_pct * 1000.0).round() / 1000.0,
                            "ws_mb": (prev_proc.ws_mb * 100.0).round() / 100.0,
                            "ws_delta_mb": (ws_delta_mb * 100.0).round() / 100.0,
                            "private_mb": (prev_proc.private_mb * 100.0).round() / 100.0,
                            "priv_delta_mb": (priv_delta_mb * 100.0).round() / 100.0,
                            "handles": prev_proc.handles,
                            "handle_delta": handle_delta,
                            "ui_max_ms": (ui_max_ms * 10.0).round() / 10.0,
                            "ui_visible": ui_vis,
                            "top_threads": threads_json,
                        }));
                    }

                    // 3. Emit compact 5-second heartbeat sample
                    writer.write_json(&json!({
                        "type": "sample",
                        "ts_ms": now_ms,
                        "uptime_s": uptime_s,
                        "cpu_total_pct": (cpu_total_pct * 1000.0).round() / 1000.0,
                        "cpu_1core_pct": (cpu_1core_pct * 100.0).round() / 100.0,
                        "ws_mb": (prev_proc.ws_mb * 100.0).round() / 100.0,
                        "private_mb": (prev_proc.private_mb * 100.0).round() / 100.0,
                        "threads": prev_proc.threads,
                        "handles": prev_proc.handles,
                        "ui_vis": ui_vis,
                        "ui_frames": ui_frames,
                        "ui_avg_ms": (ui_avg_ms * 100.0).round() / 100.0,
                        "ui_max_ms": (ui_max_ms * 100.0).round() / 100.0,
                        "aud_blocks": perf_win.blocks_in_window,
                        "aud_p50_us": (perf_win.total_p50_us * 10.0).round() / 10.0,
                        "aud_p95_us": (perf_win.total_p95_us * 10.0).round() / 10.0,
                        "aud_p99_us": (perf_win.total_p99_us * 10.0).round() / 10.0,
                        "aud_max_us": (perf_win.total_max_us * 10.0).round() / 10.0,
                        "lock_max_us": (perf_win.lock_wait_max_us * 10.0).round() / 10.0,
                        "cap_max_us": (perf_win.capture_max_us * 10.0).round() / 10.0,
                        "dsp_max_us": (perf_win.dsp_max_us * 10.0).round() / 10.0,
                        "vst_max_us": (perf_win.vst_max_us * 10.0).round() / 10.0,
                        "mix_max_us": (perf_win.mix_max_us * 10.0).round() / 10.0,
                        "ren_max_us": (perf_win.render_max_us * 10.0).round() / 10.0,
                        "jit_max_us": (perf_win.jitter_max_us * 10.0).round() / 10.0,
                        "slow_ch": resolve_ch(perf_win.slowest_channel_id),
                        "slow_ch_us": (perf_win.slowest_channel_max_us * 10.0).round() / 10.0,
                        "xruns_win": perf_win.xruns_in_window,
                        "xruns_tot": eng_tel.xrun_count,
                        "caps": eng_tel.active_capture_streams,
                        "rens": eng_tel.active_render_streams,
                        "usb_mics": usb_mics,
                        "usb_sinks": usb_sinks,
                    }));
                    writer.flush();
                }

                writer.write_json(&json!({
                    "type": "session_end",
                    "ts_ms": unix_ms_now(),
                    "uptime_s": start_instant.elapsed().as_secs(),
                }));
                writer.flush();
                unsafe { bss_engine_set_perf_telemetry(0) };
            })
            .ok();

        Self {
            enabled: true,
            stop,
            ui,
            worker,
        }
    }

    #[inline]
    pub fn record_ui_frame(&self, frame_us: u32, visible: bool) {
        if !self.enabled {
            return;
        }
        self.ui.visible.store(visible, Ordering::Relaxed);
        self.ui.frames.fetch_add(1, Ordering::Relaxed);
        self.ui.total_frame_us.fetch_add(frame_us as u64, Ordering::Relaxed);
        let mut cur = self.ui.max_frame_us.load(Ordering::Relaxed);
        while frame_us > cur {
            match self.ui.max_frame_us.compare_exchange_weak(
                cur,
                frame_us,
                Ordering::Relaxed,
                Ordering::Relaxed,
            ) {
                Ok(_) => break,
                Err(v) => cur = v,
            }
        }
    }

    pub fn sync_channel_names(&self, cfg: &MixerConfig) {
        if !self.enabled {
            return;
        }
        if let Ok(mut map) = self.ui.channel_names.try_lock() {
            if map.len() == cfg.channels.len()
                && cfg.channels.iter().all(|c| map.get(&c.id).map(|s| s == &c.name).unwrap_or(false))
            {
                return;
            }
            map.clear();
            for c in &cfg.channels {
                map.insert(c.id, c.name.clone());
            }
        }
    }

    pub fn stop(&mut self) {
        self.stop.store(true, Ordering::Release);
        if let Some(h) = self.worker.take() {
            let _ = h.join();
        }
    }
}

impl Drop for FlightRecorder {
    fn drop(&mut self) {
        self.stop();
    }
}

#[allow(dead_code)]
pub fn telemetry_dir() -> PathBuf {
    app_data_root().join("telemetry")
}

#[allow(dead_code)]
pub fn marker_path() -> PathBuf {
    app_data_root().join("telemetry.enabled")
}

#[allow(dead_code)]
pub fn telemetry_file_path() -> PathBuf {
    Path::new(&telemetry_dir()).join("flight.jsonl")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_rotation_preserves_file_on_lock() {
        use std::os::windows::fs::OpenOptionsExt;

        let dir = std::env::temp_dir().join(format!(
            "bss_tel_rot_test_{}_{}",
            std::process::id(),
            unix_ms_now()
        ));
        let _ = fs::remove_dir_all(&dir);
        let _ = fs::create_dir_all(&dir);

        let cur = dir.join("flight.jsonl");
        let seed_line = "{\"seed\":true}\n";
        fs::write(&cur, seed_line).unwrap();

        // Hold an open handle WITHOUT FILE_SHARE_DELETE on flight.jsonl (exact Windows AV/log-viewer lock!)
        // so renaming flight.jsonl -> flight.1.jsonl fails with sharing violation while append writes still work!
        let _lock_handle = OpenOptions::new()
            .read(true)
            .share_mode(0x0000_0001 | 0x0000_0002) // FILE_SHARE_READ | FILE_SHARE_WRITE (no DELETE)
            .open(&cur)
            .unwrap();

        let mut writer = RotatingJsonlWriter::new(dir.clone());
        // Force rotation trigger on next write
        writer.bytes_written = MAX_FILE_BYTES + 1;
        writer.next_rotate_at = MAX_FILE_BYTES;
        writer.write_json(&json!({"event": "after_failed_rotate"}));
        writer.flush();

        let content = fs::read_to_string(&cur).unwrap();
        assert!(content.contains("\"seed\":true"), "existing log data must NOT be wiped when rename fails");
        assert!(content.contains("after_failed_rotate"), "new log entry must be appended safely");
        assert!(writer.bytes_written >= content.len() as u64);
        assert!(writer.next_rotate_at > writer.bytes_written);

        drop(writer);
        drop(_lock_handle);
        let _ = fs::remove_dir_all(&dir);
    }
}
