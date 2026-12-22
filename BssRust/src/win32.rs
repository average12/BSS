use crate::ffi::{from_wide_buf, to_wide_null};
use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex, OnceLock};
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::Graphics::Dwm::{DwmSetWindowAttribute, DWMWA_USE_IMMERSIVE_DARK_MODE};
use windows_sys::Win32::Graphics::Gdi::*;
use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
use windows_sys::Win32::System::ProcessStatus::{K32GetProcessMemoryInfo, PROCESS_MEMORY_COUNTERS};
use windows_sys::Win32::System::Registry::*;
use windows_sys::Win32::System::Threading::{
    CreateEventW, CreateMutexW, GetCurrentProcess, GetCurrentProcessId, GetProcessTimes,
    OpenEventW, SetEvent, SetProcessWorkingSetSize, WaitForSingleObject,
};
use windows_sys::Win32::UI::Controls::Dialogs::{
    GetOpenFileNameW, GetSaveFileNameW, OFN_EXPLORER, OFN_FILEMUSTEXIST, OFN_NOCHANGEDIR,
    OFN_OVERWRITEPROMPT, OFN_PATHMUSTEXIST, OPENFILENAMEW,
};
use windows_sys::Win32::UI::Input::KeyboardAndMouse::{
    RegisterHotKey, UnregisterHotKey, MOD_ALT, MOD_CONTROL, MOD_NOREPEAT, MOD_SHIFT, MOD_WIN,
};
use windows_sys::Win32::UI::Shell::{
    ExtractIconExW, ShellExecuteExW, Shell_NotifyIconW, NIF_ICON, NIF_MESSAGE, NIF_TIP, NIM_ADD,
    NIM_DELETE, NOTIFYICONDATAW, SEE_MASK_NOCLOSEPROCESS, SHELLEXECUTEINFOW,
};
use windows_sys::Win32::UI::WindowsAndMessaging::*;

const WM_TRAY_ICON: u32 = WM_USER + 101;
const WM_REBUILD_HOTKEYS: u32 = WM_USER + 102;
const WM_SHUTDOWN_HOST: u32 = WM_USER + 103;
const TIMER_TRAY_RETRY: usize = 9001;

const ID_TRAY_OPEN: usize = 1001;
const ID_TRAY_MUTE_MIC: usize = 1002;
const ID_TRAY_STOP_SOUNDS: usize = 1003;
const ID_TRAY_EXIT: usize = 1004;

#[derive(Clone, Debug)]
pub enum HostEvent {
    ShowWindow,
    ToggleMicMute,
    #[allow(dead_code)]
    StopAllSounds,
    ExitApp,
    HotkeyPressed(i32),
}

#[derive(Clone, Debug)]
pub struct HotkeySpec {
    pub id: i32,
    pub combo: String,
}

const SYNCHRONIZE_ACCESS: u32 = 0x0010_0000;
const SHUTTING_DOWN_EVENT_NAME: &str = "BettterSoundSystem_ShuttingDown_Event";

fn signal_shutting_down_event() {
    let ev_name = to_wide_null(SHUTTING_DOWN_EVENT_NAME);
    unsafe {
        let h = CreateEventW(std::ptr::null(), 1, 1, ev_name.as_ptr());
        if !h.is_null() {
            let _ = SetEvent(h);
            // Keep handle alive until process exits so a quickly re-launched instance sees it!
            let _ = Box::leak(Box::new(h as usize));
        }
    }
}

pub struct SingleInstanceGuard {
    handle: HANDLE,
}

impl SingleInstanceGuard {
    pub fn try_acquire() -> Option<Self> {
        let name = to_wide_null("BettterSoundSystem_SingleInstance_Mutex");
        let h = unsafe { CreateMutexW(std::ptr::null(), 1, name.as_ptr()) };
        if h.is_null() {
            return None;
        }
        let err = unsafe { GetLastError() };
        if err == ERROR_ALREADY_EXISTS {
            // If the user exited and immediately reopened the app while the previous instance is still
            // detaching virtual USB ports (~1-2s), wait cleanly for the previous instance to finish!
            let ev_name = to_wide_null(SHUTTING_DOWN_EVENT_NAME);
            let h_ev = unsafe { OpenEventW(SYNCHRONIZE_ACCESS, 0, ev_name.as_ptr()) };
            if !h_ev.is_null() {
                unsafe { CloseHandle(h_ev) };
                let wait = unsafe { WaitForSingleObject(h, 8_000) };
                if wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED {
                    return Some(Self { handle: h });
                }
            }

            let msg_name = to_wide_null("BettterSoundSystem_ShowExistingWindow");
            let msg = unsafe { RegisterWindowMessageW(msg_name.as_ptr()) };
            if msg != 0 {
                unsafe {
                    PostMessageW(HWND_BROADCAST, msg, 0, 0);
                }
            }
            unsafe { CloseHandle(h) };
            return None;
        }
        Some(Self { handle: h })
    }
}

impl Drop for SingleInstanceGuard {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            unsafe { CloseHandle(self.handle) };
        }
    }
}

pub fn apply_dark_titlebars_for_pid() {
    unsafe extern "system" fn enum_cb(hwnd: HWND, lparam: LPARAM) -> BOOL {
        let target_pid = lparam as u32;
        let mut pid = 0u32;
        GetWindowThreadProcessId(hwnd, &mut pid);
        if pid == target_pid {
            let mut title = [0u16; 128];
            let len = GetWindowTextW(hwnd, title.as_mut_ptr(), title.len() as i32);
            let is_bss_win = len > 0 && String::from_utf16_lossy(&title[..len as usize]).contains("Bettter Sound System");
            if IsWindowVisible(hwnd) != 0 || is_bss_win {
                let dark: BOOL = 1;
                let _ = DwmSetWindowAttribute(
                    hwnd,
                    DWMWA_USE_IMMERSIVE_DARK_MODE as u32,
                    &dark as *const _ as *const _,
                    std::mem::size_of::<BOOL>() as u32,
                );
            }
        }
        1
    }
    let pid = unsafe { GetCurrentProcessId() };
    unsafe { EnumWindows(Some(enum_cb), pid as LPARAM) };
}

pub fn bring_app_windows_to_front() {
    unsafe extern "system" fn enum_cb(hwnd: HWND, lparam: LPARAM) -> BOOL {
        let target_pid = lparam as u32;
        let mut pid = 0u32;
        GetWindowThreadProcessId(hwnd, &mut pid);
        if pid == target_pid {
            let mut title = [0u16; 128];
            let len = GetWindowTextW(hwnd, title.as_mut_ptr(), title.len() as i32);
            if len > 0 {
                let s = String::from_utf16_lossy(&title[..len as usize]);
                // Only bring the main window to front — never accidentally resurrect a hidden Mini Mixer!
                if s.contains("Bettter Sound System") && !s.contains("Mini") {
                    ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
            }
        }
        1
    }
    let pid = unsafe { GetCurrentProcessId() };
    unsafe { EnumWindows(Some(enum_cb), pid as LPARAM) };
}

static EXIT_REQUESTED: AtomicBool = AtomicBool::new(false);
static SHUTDOWN_CLAIMED: AtomicBool = AtomicBool::new(false);
static SHUTDOWN_COMPLETE: AtomicBool = AtomicBool::new(false);
static RESTORE_ROUTES_ON_EXIT: AtomicBool = AtomicBool::new(true);

pub fn is_exit_requested() -> bool {
    EXIT_REQUESTED.load(Ordering::Acquire)
}

pub fn set_restore_routes_on_exit(val: bool) {
    RESTORE_ROUTES_ON_EXIT.store(val, Ordering::Release);
}

/// Returns true to the first caller (either main UI thread or hidden-tray exit thread) so clean
/// shutdown executes exactly once without racing.
pub fn claim_shutdown() -> bool {
    let won = !SHUTDOWN_CLAIMED.swap(true, Ordering::AcqRel);
    if won {
        signal_shutting_down_event();
    }
    won
}

pub fn mark_shutdown_complete() {
    SHUTDOWN_COMPLETE.store(true, Ordering::Release);
}

/// Triggers full, clean exit from the tray thread — works identically whether the window is
/// visible, minimized, or hidden (`SW_HIDE`, where Windows suppresses `WM_PAINT` so winit's
/// `App::update()` cannot wake up).
fn trigger_tray_exit(hwnd: HWND) {
    EXIT_REQUESTED.store(true, Ordering::Release);
    signal_shutting_down_event();
    unsafe {
        // Remove tray icon and unregister hotkeys immediately for instant visual feedback
        unregister_all_hotkeys(hwnd);
        let mut nid: NOTIFYICONDATAW = std::mem::zeroed();
        nid.cbSize = std::mem::size_of::<NOTIFYICONDATAW>() as u32;
        nid.hWnd = hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
    emit_event(HostEvent::ExitApp);
    post_close_to_app_windows();

    std::thread::Builder::new()
        .name("bss-tray-exit".into())
        .spawn(|| {
            // Give visible UI thread up to 500ms to claim & run perform_clean_shutdown() (which also flushes config & VST3 states)
            for _ in 0..25 {
                if SHUTDOWN_CLAIMED.load(Ordering::Acquire) {
                    break;
                }
                std::thread::sleep(std::time::Duration::from_millis(20));
            }
            if claim_shutdown() {
                // Window was hidden (SW_HIDE) so Windows suppressed WM_PAINT / App::update() —
                // run full C++ engine & USB virtual device teardown cleanly right here!
                unsafe {
                    if RESTORE_ROUTES_ON_EXIT.load(Ordering::Acquire) {
                        crate::ffi::bss_restore_all_app_routes();
                    }
                    crate::ffi::bss_engine_shutdown();
                }
                mark_shutdown_complete();
                std::process::exit(0);
            } else {
                // Main UI thread claimed shutdown — wait for it to finish cleanly, then ensure process exits
                for _ in 0..80 {
                    if SHUTDOWN_COMPLETE.load(Ordering::Acquire) {
                        break;
                    }
                    std::thread::sleep(std::time::Duration::from_millis(100));
                }
                std::thread::sleep(std::time::Duration::from_millis(250));
                std::process::exit(0);
            }
        })
        .ok();
}

/// Posts WM_CLOSE directly to all top-level Bettter Sound System windows (even when SW_HIDE in tray!),
/// waking the winit event loop immediately so Exit from system tray always works reliably.
pub fn post_close_to_app_windows() {
    unsafe extern "system" fn enum_cb(hwnd: HWND, lparam: LPARAM) -> BOOL {
        let target_pid = lparam as u32;
        let mut pid = 0u32;
        GetWindowThreadProcessId(hwnd, &mut pid);
        if pid == target_pid {
            let mut title = [0u16; 128];
            let len = GetWindowTextW(hwnd, title.as_mut_ptr(), title.len() as i32);
            if len > 0 {
                let s = String::from_utf16_lossy(&title[..len as usize]);
                if s.contains("Bettter Sound System") {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
        }
        1
    }
    let pid = unsafe { GetCurrentProcessId() };
    unsafe { EnumWindows(Some(enum_cb), pid as LPARAM) };
}

pub fn trim_working_set() {
    unsafe {
        let proc = GetCurrentProcess();
        let _ = SetProcessWorkingSetSize(proc, usize::MAX, usize::MAX);
    }
}

pub fn get_process_memory_mb() -> f64 {
    unsafe {
        let mut pmc: PROCESS_MEMORY_COUNTERS = std::mem::zeroed();
        pmc.cb = std::mem::size_of::<PROCESS_MEMORY_COUNTERS>() as u32;
        if K32GetProcessMemoryInfo(GetCurrentProcess(), &mut pmc, pmc.cb) != 0 {
            return pmc.WorkingSetSize as f64 / (1024.0 * 1024.0);
        }
    }
    0.0
}

fn filetime_to_u64(ft: FILETIME) -> u64 {
    ((ft.dwHighDateTime as u64) << 32) | (ft.dwLowDateTime as u64)
}

fn current_process_cpu_100ns() -> u64 {
    unsafe {
        let mut creation: FILETIME = std::mem::zeroed();
        let mut exit: FILETIME = std::mem::zeroed();
        let mut kernel: FILETIME = std::mem::zeroed();
        let mut user: FILETIME = std::mem::zeroed();
        if GetProcessTimes(GetCurrentProcess(), &mut creation, &mut exit, &mut kernel, &mut user) != 0 {
            return filetime_to_u64(kernel) + filetime_to_u64(user);
        }
    }
    0
}

/// Measures true Windows Process CPU% across all threads (matches Windows Task Manager exactly).
pub struct ProcessCpuMonitor {
    last_wall: std::time::Instant,
    last_cpu_100ns: u64,
    num_cpus: f64,
    last_pct: f32,
}

impl ProcessCpuMonitor {
    pub fn new() -> Self {
        let num_cpus = std::thread::available_parallelism()
            .map(|n| n.get() as f64)
            .unwrap_or(1.0)
            .max(1.0);
        Self {
            last_wall: std::time::Instant::now(),
            last_cpu_100ns: current_process_cpu_100ns(),
            num_cpus,
            last_pct: 0.0,
        }
    }

    pub fn sample(&mut self) -> f32 {
        let now = std::time::Instant::now();
        let wall_sec = now.duration_since(self.last_wall).as_secs_f64();
        if wall_sec < 0.25 {
            return self.last_pct;
        }
        let cur = current_process_cpu_100ns();
        let delta_sec = cur.saturating_sub(self.last_cpu_100ns) as f64 * 1e-7;
        self.last_wall = now;
        self.last_cpu_100ns = cur;
        let inst = ((delta_sec / (wall_sec * self.num_cpus)) * 100.0).clamp(0.0, 100.0) as f32;
        self.last_pct = if self.last_pct <= 0.001 {
            inst
        } else {
            self.last_pct * 0.4 + inst * 0.6
        };
        self.last_pct
    }
}

pub fn set_current_dir_to_exe() {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(parent) = exe.parent() {
            let _ = std::env::set_current_dir(parent);
        }
    }
}

/// Runs the bundled WHQL Virtual USB Audio driver installer elevated via UAC and waits for completion.
pub fn install_usb_mic_driver_elevated() -> bool {
    let exe_dir = match std::env::current_exe().ok().and_then(|p| p.parent().map(|d| d.to_path_buf())) {
        Some(d) => d,
        None => return false,
    };

    let candidates = [
        exe_dir.join("driver").join("install_usb_mic_driver.cmd"),
        exe_dir.join("install_usb_mic_driver.cmd"),
        exe_dir.join("..").join("..").join("..").join("installer").join("stage").join("driver").join("install_usb_mic_driver.cmd"),
    ];
    let Some(script_path) = candidates.into_iter().find(|p| p.exists()) else {
        return false;
    };

    let verb = to_wide_null("runas");
    let file = to_wide_null("cmd.exe");
    let params = to_wide_null(&format!("/d /c call \"{}\"", script_path.display()));
    let work_dir = script_path
        .parent()
        .map(|d| to_wide_null(&d.to_string_lossy()))
        .unwrap_or_else(|| to_wide_null("."));

    unsafe {
        let mut sei: SHELLEXECUTEINFOW = std::mem::zeroed();
        sei.cbSize = std::mem::size_of::<SHELLEXECUTEINFOW>() as u32;
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = verb.as_ptr();
        sei.lpFile = file.as_ptr();
        sei.lpParameters = params.as_ptr();
        sei.lpDirectory = work_dir.as_ptr();
        sei.nShow = SW_HIDE;

        if ShellExecuteExW(&mut sei) == 0 {
            return false;
        }
        if !sei.hProcess.is_null() {
            let _ = WaitForSingleObject(sei.hProcess, 35_000);
            let _ = CloseHandle(sei.hProcess);
        }
        true
    }
}

pub fn log_startup_note(msg: &str) {
    let appdata = std::env::var("APPDATA").unwrap_or_else(|_| ".".to_string());
    let dir = PathBuf::from(appdata).join("BettterSoundSystem");
    let _ = std::fs::create_dir_all(&dir);
    let path = dir.join("startup.log");
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
        use std::io::Write;
        let _ = writeln!(f, "{}", msg);
    }
}

pub fn set_launch_on_startup(enable: bool, start_minimized: bool) {
    let run_subkey = to_wide_null(r"Software\Microsoft\Windows\CurrentVersion\Run");
    let approved_subkey = to_wide_null(r"Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run");
    let val_name = to_wide_null("BettterSoundSystem");
    unsafe {
        // 1. Write or remove HKCU\...\Run\BettterSoundSystem
        let mut hkey: HKEY = std::ptr::null_mut();
        if RegCreateKeyExW(
            HKEY_CURRENT_USER,
            run_subkey.as_ptr(),
            0,
            std::ptr::null(),
            0,
            KEY_SET_VALUE,
            std::ptr::null(),
            &mut hkey,
            std::ptr::null_mut(),
        ) == 0
        {
            if enable {
                if let Ok(exe) = std::env::current_exe() {
                    let cmd = if start_minimized {
                        format!("\"{}\" --minimized", exe.display())
                    } else {
                        format!("\"{}\"", exe.display())
                    };
                    let wide = to_wide_null(&cmd);
                    let _ = RegSetValueExW(
                        hkey,
                        val_name.as_ptr(),
                        0,
                        REG_SZ,
                        wide.as_ptr() as *const u8,
                        (wide.len() * 2) as u32,
                    );
                }
            } else {
                let _ = RegDeleteValueW(hkey, val_name.as_ptr());
            }
            let _ = RegCloseKey(hkey);
        }

        // 2. Explicitly mark Enabled in Windows 10/11 StartupApproved\Run so Task Manager Startup never skips it!
        let mut akey: HKEY = std::ptr::null_mut();
        if RegCreateKeyExW(
            HKEY_CURRENT_USER,
            approved_subkey.as_ptr(),
            0,
            std::ptr::null(),
            0,
            KEY_SET_VALUE,
            std::ptr::null(),
            &mut akey,
            std::ptr::null_mut(),
        ) == 0
        {
            if enable {
                // Standard Windows 10/11 StartupApproved "Enabled" 12-byte structure (02 00 00 00 ...)
                let enabled_bytes: [u8; 12] = [0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
                let _ = RegSetValueExW(
                    akey,
                    val_name.as_ptr(),
                    0,
                    REG_BINARY,
                    enabled_bytes.as_ptr(),
                    enabled_bytes.len() as u32,
                );
            } else {
                let _ = RegDeleteValueW(akey, val_name.as_ptr());
            }
            let _ = RegCloseKey(akey);
        }
    }
}

pub fn open_file_dialog(title: &str, filter_label: &str, filter_exts: &str) -> Option<PathBuf> {
    let mut file_buf = vec![0u16; 4096];
    let mut filter: Vec<u16> = Vec::new();
    filter.extend(filter_label.encode_utf16());
    filter.push(0);
    filter.extend(filter_exts.encode_utf16());
    filter.push(0);
    filter.extend("All Files (*.*)".encode_utf16());
    filter.push(0);
    filter.extend("*.*".encode_utf16());
    filter.push(0);
    filter.push(0);
    let title_w = to_wide_null(title);

    unsafe {
        let mut ofn: OPENFILENAMEW = std::mem::zeroed();
        ofn.lStructSize = std::mem::size_of::<OPENFILENAMEW>() as u32;
        ofn.lpstrFilter = filter.as_ptr();
        ofn.lpstrFile = file_buf.as_mut_ptr();
        ofn.nMaxFile = file_buf.len() as u32;
        ofn.lpstrTitle = title_w.as_ptr();
        ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if GetOpenFileNameW(&mut ofn) != 0 {
            let s = from_wide_buf(&file_buf);
            if !s.is_empty() {
                return Some(PathBuf::from(s));
            }
        }
    }
    None
}

pub fn save_file_dialog(title: &str, filter_label: &str, filter_exts: &str, default_name: &str) -> Option<PathBuf> {
    let mut file_buf = vec![0u16; 4096];
    let def_w: Vec<u16> = default_name.encode_utf16().collect();
    let n = def_w.len().min(file_buf.len() - 1);
    file_buf[..n].copy_from_slice(&def_w[..n]);

    let mut filter: Vec<u16> = Vec::new();
    filter.extend(filter_label.encode_utf16());
    filter.push(0);
    filter.extend(filter_exts.encode_utf16());
    filter.push(0);
    filter.push(0);
    let title_w = to_wide_null(title);

    unsafe {
        let mut ofn: OPENFILENAMEW = std::mem::zeroed();
        ofn.lStructSize = std::mem::size_of::<OPENFILENAMEW>() as u32;
        ofn.lpstrFilter = filter.as_ptr();
        ofn.lpstrFile = file_buf.as_mut_ptr();
        ofn.nMaxFile = file_buf.len() as u32;
        ofn.lpstrTitle = title_w.as_ptr();
        ofn.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
        if GetSaveFileNameW(&mut ofn) != 0 {
            let s = from_wide_buf(&file_buf);
            if !s.is_empty() {
                return Some(PathBuf::from(s));
            }
        }
    }
    None
}

pub fn extract_exe_icon_rgba(exe_path: &str) -> Option<(usize, usize, Vec<u8>)> {
    if exe_path.is_empty() {
        return None;
    }
    let wide = to_wide_null(exe_path);
    unsafe {
        let mut large: HICON = std::ptr::null_mut();
        let mut small: HICON = std::ptr::null_mut();
        let count = ExtractIconExW(wide.as_ptr(), 0, &mut large, &mut small, 1);
        let hicon = if !large.is_null() { large } else { small };
        if count == 0 || hicon.is_null() {
            return None;
        }

        let size: i32 = 32;
        let hdc_screen = GetDC(std::ptr::null_mut());
        let hdc_mem = CreateCompatibleDC(hdc_screen);

        let mut bi: BITMAPINFO = std::mem::zeroed();
        bi.bmiHeader.biSize = std::mem::size_of::<BITMAPINFOHEADER>() as u32;
        bi.bmiHeader.biWidth = size;
        bi.bmiHeader.biHeight = -size; // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB as u32;

        let mut bits_ptr: *mut std::ffi::c_void = std::ptr::null_mut();
        let hbmp = CreateDIBSection(hdc_mem, &bi, DIB_RGB_COLORS, &mut bits_ptr, std::ptr::null_mut(), 0);
        let mut rgba = None;
        if !hbmp.is_null() && !bits_ptr.is_null() {
            let old = SelectObject(hdc_mem, hbmp as HGDIOBJ);
            let byte_len = (size * size * 4) as usize;
            std::ptr::write_bytes(bits_ptr as *mut u8, 0, byte_len);
            DrawIconEx(hdc_mem, 0, 0, hicon, size, size, 0, std::ptr::null_mut(), DI_NORMAL);
            let slice = std::slice::from_raw_parts(bits_ptr as *const u8, byte_len);
            let mut out = vec![0u8; byte_len];
            for i in (0..byte_len).step_by(4) {
                out[i] = slice[i + 2];     // R
                out[i + 1] = slice[i + 1]; // G
                out[i + 2] = slice[i];     // B
                out[i + 3] = slice[i + 3]; // A
            }
            // If all alpha == 0 (legacy non-alpha icon), make non-black pixels opaque
            if out.iter().skip(3).step_by(4).all(|&a| a == 0) {
                for i in (0..byte_len).step_by(4) {
                    if out[i] != 0 || out[i + 1] != 0 || out[i + 2] != 0 {
                        out[i + 3] = 255;
                    }
                }
            }
            SelectObject(hdc_mem, old);
            DeleteObject(hbmp as HGDIOBJ);
            rgba = Some((size as usize, size as usize, out));
        }

        DeleteDC(hdc_mem);
        ReleaseDC(std::ptr::null_mut(), hdc_screen);
        if !large.is_null() { DestroyIcon(large); }
        if !small.is_null() { DestroyIcon(small); }
        rgba
    }
}

#[derive(Clone, Debug)]
pub struct InstalledApp {
    pub display_name: String,
    pub process_name: String,
    pub exe_path: String,
}

pub fn scan_installed_apps() -> Vec<InstalledApp> {
    let mut map: HashMap<String, InstalledApp> = HashMap::new();
    let roots = [
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall"),
        (HKEY_CURRENT_USER, r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall"),
    ];

    unsafe {
        for (root, path) in roots {
            let wpath = to_wide_null(path);
            let mut hkey: HKEY = std::ptr::null_mut();
            if RegOpenKeyExW(root, wpath.as_ptr(), 0, KEY_READ, &mut hkey) != 0 {
                continue;
            }
            let mut idx = 0u32;
            let mut name_buf = [0u16; 256];
            loop {
                let mut name_len = name_buf.len() as u32;
                let res = RegEnumKeyExW(
                    hkey, idx, name_buf.as_mut_ptr(), &mut name_len,
                    std::ptr::null_mut(), std::ptr::null_mut(), std::ptr::null_mut(), std::ptr::null_mut(),
                );
                if res != 0 { break; }
                idx += 1;

                let mut sub: HKEY = std::ptr::null_mut();
                if RegOpenKeyExW(hkey, name_buf.as_ptr(), 0, KEY_READ, &mut sub) != 0 {
                    continue;
                }
                let disp = read_reg_str(sub, "DisplayName");
                let icon = read_reg_str(sub, "DisplayIcon");
                let _ = RegCloseKey(sub);

                if let (Some(d), Some(ic)) = (disp, icon) {
                    let clean = ic.split(',').next().unwrap_or("").trim().trim_matches('"');
                    if clean.to_ascii_lowercase().ends_with(".exe") && !clean.to_ascii_lowercase().contains("unins") {
                        if let Some(fname) = std::path::Path::new(clean).file_name().and_then(|s| s.to_str()) {
                            let key = fname.to_ascii_lowercase();
                            map.entry(key).or_insert_with(|| InstalledApp {
                                display_name: d,
                                process_name: fname.to_string(),
                                exe_path: clean.to_string(),
                            });
                        }
                    }
                }
            }
            let _ = RegCloseKey(hkey);
        }
    }

    let mut list: Vec<InstalledApp> = map.into_values().collect();
    list.sort_by(|a, b| a.display_name.to_ascii_lowercase().cmp(&b.display_name.to_ascii_lowercase()));
    list
}

unsafe fn read_reg_str(hkey: HKEY, name: &str) -> Option<String> {
    let wname = to_wide_null(name);
    let mut typ = 0u32;
    let mut buf = [0u16; 512];
    let mut cb = (buf.len() * 2) as u32;
    if RegQueryValueExW(hkey, wname.as_ptr(), std::ptr::null_mut(), &mut typ, buf.as_mut_ptr() as *mut u8, &mut cb) == 0 {
        if typ == REG_SZ || typ == REG_EXPAND_SZ {
            let s = from_wide_buf(&buf[..(cb as usize / 2).min(buf.len())]);
            if !s.is_empty() { return Some(s); }
        }
    }
    None
}

// =========================================================================
// System Tray + Global Hotkeys + Single-Instance Wakeup Host Thread
// =========================================================================
struct HostSharedState {
    tx: Sender<HostEvent>,
    egui_ctx: Mutex<Option<egui::Context>>,
    hotkeys: Mutex<Vec<HotkeySpec>>,
    registered_ids: Mutex<Vec<i32>>,
    failed_combos: Mutex<Vec<String>>,
    failed_ids: Mutex<Vec<i32>>,
    wm_show_existing: u32,
    wm_taskbar_created: u32,
}

static HOST_STATE: OnceLock<Arc<HostSharedState>> = OnceLock::new();

unsafe fn try_add_tray_icon(hwnd: HWND) -> bool {
    let hinst = GetModuleHandleW(std::ptr::null());
    let hicon = LoadIconW(hinst, 1usize as *const u16);
    let hicon = if hicon.is_null() {
        LoadIconW(std::ptr::null_mut(), IDI_APPLICATION)
    } else {
        hicon
    };

    let mut nid: NOTIFYICONDATAW = std::mem::zeroed();
    nid.cbSize = std::mem::size_of::<NOTIFYICONDATAW>() as u32;
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY_ICON;
    nid.hIcon = hicon;
    let tip: Vec<u16> = "Bettter Sound System — Native Audio Mixer".encode_utf16().collect();
    let n = tip.len().min(nid.szTip.len() - 1);
    nid.szTip[..n].copy_from_slice(&tip[..n]);
    Shell_NotifyIconW(NIM_ADD, &nid) != 0
}

struct ExitFlagGuard(Arc<AtomicBool>);
impl Drop for ExitFlagGuard {
    fn drop(&mut self) {
        self.0.store(true, Ordering::Release);
    }
}

pub struct TrayAndHotkeyHost {
    hwnd: Arc<Mutex<usize>>,
    exited: Arc<AtomicBool>,
    thread: Mutex<Option<std::thread::JoinHandle<()>>>,
    rx: Receiver<HostEvent>,
}

impl TrayAndHotkeyHost {
    pub fn start() -> Self {
        let (tx, rx) = mpsc::channel();
        let msg_name = to_wide_null("BettterSoundSystem_ShowExistingWindow");
        let wm_show = unsafe { RegisterWindowMessageW(msg_name.as_ptr()) };
        let tb_name = to_wide_null("TaskbarCreated");
        let wm_taskbar = unsafe { RegisterWindowMessageW(tb_name.as_ptr()) };

        let shared = Arc::new(HostSharedState {
            tx,
            egui_ctx: Mutex::new(None),
            hotkeys: Mutex::new(Vec::new()),
            registered_ids: Mutex::new(Vec::new()),
            failed_combos: Mutex::new(Vec::new()),
            failed_ids: Mutex::new(Vec::new()),
            wm_show_existing: wm_show,
            wm_taskbar_created: wm_taskbar,
        });
        let _ = HOST_STATE.set(shared);

        let hwnd_arc = Arc::new(Mutex::new(0usize));
        let hwnd_clone = hwnd_arc.clone();
        let exited = Arc::new(AtomicBool::new(false));
        let exited_clone = exited.clone();

        let jh = std::thread::Builder::new()
            .name("bss-tray-hotkeys".into())
            .spawn(move || unsafe {
                let _exit_guard = ExitFlagGuard(exited_clone);
                let hinst = GetModuleHandleW(std::ptr::null());
                let cls_name = to_wide_null("BssRustTrayHostClass");
                let wc = WNDCLASSW {
                    lpfnWndProc: Some(host_wnd_proc),
                    hInstance: hinst,
                    lpszClassName: cls_name.as_ptr(),
                    ..std::mem::zeroed()
                };
                RegisterClassW(&wc);

                let hwnd = CreateWindowExW(
                    0, cls_name.as_ptr(), cls_name.as_ptr(),
                    WS_OVERLAPPED, 0, 0, 0, 0,
                    std::ptr::null_mut(), std::ptr::null_mut(), hinst, std::ptr::null(),
                );
                if hwnd.is_null() {
                    return;
                }
                *hwnd_clone.lock().unwrap_or_else(|e| e.into_inner()) = hwnd as usize;

                // At Windows boot, explorer.exe's tray may not exist yet — retry every 1s until NIM_ADD succeeds!
                if !try_add_tray_icon(hwnd) {
                    SetTimer(hwnd, TIMER_TRAY_RETRY, 1000, None);
                }

                // Register any hotkeys already queued before window creation
                PostMessageW(hwnd, WM_REBUILD_HOTKEYS, 0, 0);

                let mut msg: MSG = std::mem::zeroed();
                while GetMessageW(&mut msg, std::ptr::null_mut(), 0, 0) > 0 {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }

                KillTimer(hwnd, TIMER_TRAY_RETRY);
                unregister_all_hotkeys(hwnd);
                let mut nid: NOTIFYICONDATAW = std::mem::zeroed();
                nid.cbSize = std::mem::size_of::<NOTIFYICONDATAW>() as u32;
                nid.hWnd = hwnd;
                nid.uID = 1;
                Shell_NotifyIconW(NIM_DELETE, &nid);
                DestroyWindow(hwnd);
            })
            .ok();

        Self {
            hwnd: hwnd_arc,
            exited,
            thread: Mutex::new(jh),
            rx,
        }
    }

    pub fn set_egui_ctx(&self, ctx: egui::Context) {
        if let Some(st) = HOST_STATE.get() {
            *st.egui_ctx.lock().unwrap_or_else(|e| e.into_inner()) = Some(ctx);
        }
    }

    pub fn update_hotkeys(&self, specs: Vec<HotkeySpec>) {
        if let Some(st) = HOST_STATE.get() {
            *st.hotkeys.lock().unwrap_or_else(|e| e.into_inner()) = specs;
        }
        let h = *self.hwnd.lock().unwrap_or_else(|e| e.into_inner());
        if h != 0 {
            unsafe { PostMessageW(h as HWND, WM_REBUILD_HOTKEYS, 0, 0) };
        }
    }

    pub fn failed_hotkey_combos(&self) -> Vec<String> {
        if let Some(st) = HOST_STATE.get() {
            st.failed_combos.lock().unwrap_or_else(|e| e.into_inner()).clone()
        } else {
            Vec::new()
        }
    }

    pub fn failed_hotkey_ids(&self) -> Vec<i32> {
        if let Some(st) = HOST_STATE.get() {
            st.failed_ids.lock().unwrap_or_else(|e| e.into_inner()).clone()
        } else {
            Vec::new()
        }
    }

    pub fn poll_events(&self) -> Vec<HostEvent> {
        let mut out = Vec::new();
        while let Ok(ev) = self.rx.try_recv() {
            out.push(ev);
        }
        out
    }

    pub fn shutdown(&self) {
        let h = *self.hwnd.lock().unwrap_or_else(|e| e.into_inner());
        if h != 0 {
            unsafe { PostMessageW(h as HWND, WM_SHUTDOWN_HOST, 0, 0) };
            // Wait up to 400ms so Shell_NotifyIconW(NIM_DELETE) completes before process exit (no ghost tray icon!)
            let deadline = std::time::Instant::now() + std::time::Duration::from_millis(400);
            while !self.exited.load(Ordering::Acquire) && std::time::Instant::now() < deadline {
                std::thread::sleep(std::time::Duration::from_millis(10));
            }
        }
        if self.exited.load(Ordering::Acquire) {
            if let Some(jh) = self.thread.lock().unwrap_or_else(|e| e.into_inner()).take() {
                let _ = jh.join();
            }
        }
    }
}

fn emit_event(ev: HostEvent) {
    if let Some(st) = HOST_STATE.get() {
        let _ = st.tx.send(ev);
        if let Some(ctx) = st.egui_ctx.lock().unwrap_or_else(|e| e.into_inner()).as_ref() {
            ctx.request_repaint();
        }
    }
}

unsafe fn unregister_all_hotkeys(hwnd: HWND) {
    if let Some(st) = HOST_STATE.get() {
        let mut ids = st.registered_ids.lock().unwrap_or_else(|e| e.into_inner());
        for id in ids.drain(..) {
            let _ = UnregisterHotKey(hwnd, id);
        }
    }
}

pub fn parse_hotkey(combo: &str) -> Option<(u32, u32)> {
    let mut mods = MOD_NOREPEAT;
    let mut vk: Option<u32> = None;
    for raw in combo.split('+') {
        let part = raw.trim().to_ascii_uppercase();
        if part.is_empty() { continue; }
        match part.as_str() {
            "CTRL" | "CONTROL" => mods |= MOD_CONTROL,
            "ALT" => mods |= MOD_ALT,
            "SHIFT" => mods |= MOD_SHIFT,
            "WIN" | "SUPER" => mods |= MOD_WIN,
            "SPACE" => vk = Some(0x20),
            "ENTER" | "RETURN" => vk = Some(0x0D),
            "TAB" => vk = Some(0x09),
            "ESC" | "ESCAPE" => vk = Some(0x1B),
            "BACKSPACE" => vk = Some(0x08),
            "DELETE" | "DEL" => vk = Some(0x2E),
            "INSERT" | "INS" => vk = Some(0x2D),
            "HOME" => vk = Some(0x24),
            "END" => vk = Some(0x23),
            "PGUP" | "PAGEUP" => vk = Some(0x21),
            "PGDN" | "PAGEDOWN" => vk = Some(0x22),
            "UP" | "ARROWUP" => vk = Some(0x26),
            "DOWN" | "ARROWDOWN" => vk = Some(0x28),
            "LEFT" | "ARROWLEFT" => vk = Some(0x25),
            "RIGHT" | "ARROWRIGHT" => vk = Some(0x27),
            "MINUS" | "-" => vk = Some(0xBD),       // VK_OEM_MINUS
            "PLUS" | "EQUALS" | "=" => vk = Some(0xBB), // VK_OEM_PLUS
            "COMMA" | "," => vk = Some(0xBC),       // VK_OEM_COMMA
            "PERIOD" | "." => vk = Some(0xBE),      // VK_OEM_PERIOD
            "SLASH" | "/" => vk = Some(0xBF),       // VK_OEM_2
            "BACKSLASH" | "\\" => vk = Some(0xDC),  // VK_OEM_5
            "SEMICOLON" | ";" => vk = Some(0xBA),   // VK_OEM_1
            "QUOTE" | "'" => vk = Some(0xDE),       // VK_OEM_7
            "OPENBRACKET" | "[" => vk = Some(0xDB), // VK_OEM_4
            "CLOSEBRACKET" | "]" => vk = Some(0xDD),// VK_OEM_6
            "BACKTICK" | "`" => vk = Some(0xC0),    // VK_OEM_3
            s if s.starts_with('F') && s.len() <= 3 => {
                if let Ok(n) = s[1..].parse::<u32>() {
                    if (1..=24).contains(&n) { vk = Some(0x6F + n); }
                }
            }
            s if s.starts_with("NUMPAD") => {
                let d = s.trim_start_matches("NUMPAD");
                if let Ok(n) = d.parse::<u32>() {
                    if n <= 9 { vk = Some(0x60 + n); }
                }
            }
            // egui Key::Num0..Num9 formats as "Num0".."Num9" — map to top-row digits 0x30..0x39!
            s if s.starts_with("NUM") => {
                let d = s.trim_start_matches("NUM");
                if let Ok(n) = d.parse::<u32>() {
                    if n <= 9 { vk = Some(0x30 + n); }
                }
            }
            s if s.len() == 1 => {
                let b = s.as_bytes()[0];
                if b.is_ascii_alphanumeric() {
                    vk = Some(b as u32);
                }
            }
            _ => {}
        }
    }
    vk.map(|k| (mods, k))
}

unsafe extern "system" fn host_wnd_proc(hwnd: HWND, msg: u32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    if let Some(st) = HOST_STATE.get() {
        if st.wm_show_existing != 0 && msg == st.wm_show_existing {
            emit_event(HostEvent::ShowWindow);
            bring_app_windows_to_front();
            return 0;
        }
        if st.wm_taskbar_created != 0 && msg == st.wm_taskbar_created {
            // Explorer finished booting or restarted — re-register tray icon automatically!
            if !try_add_tray_icon(hwnd) {
                SetTimer(hwnd, TIMER_TRAY_RETRY, 1000, None);
            }
            return 0;
        }
    }

    match msg {
        WM_TIMER if wparam == TIMER_TRAY_RETRY => {
            if try_add_tray_icon(hwnd) {
                KillTimer(hwnd, TIMER_TRAY_RETRY);
            }
            0
        }
        WM_REBUILD_HOTKEYS => {
            unregister_all_hotkeys(hwnd);
            if let Some(st) = HOST_STATE.get() {
                let specs = st.hotkeys.lock().unwrap_or_else(|e| e.into_inner()).clone();
                let mut reg = st.registered_ids.lock().unwrap_or_else(|e| e.into_inner());
                let mut failed = st.failed_combos.lock().unwrap_or_else(|e| e.into_inner());
                let mut failed_ids = st.failed_ids.lock().unwrap_or_else(|e| e.into_inner());
                failed.clear();
                failed_ids.clear();
                for s in specs {
                    if let Some((mods, vk)) = parse_hotkey(&s.combo) {
                        if RegisterHotKey(hwnd, s.id, mods, vk) != 0 {
                            reg.push(s.id);
                        } else {
                            failed_ids.push(s.id);
                            failed.push(s.combo);
                        }
                    } else {
                        failed_ids.push(s.id);
                        failed.push(s.combo);
                    }
                }
            }
            0
        }
        WM_HOTKEY => {
            emit_event(HostEvent::HotkeyPressed(wparam as i32));
            0
        }
        WM_TRAY_ICON => {
            let ev = (lparam & 0xFFFF) as u32;
            if ev == WM_LBUTTONDBLCLK || ev == WM_LBUTTONUP {
                emit_event(HostEvent::ShowWindow);
                bring_app_windows_to_front();
            } else if ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU {
                let hmenu = CreatePopupMenu();
                if !hmenu.is_null() {
                    let s_open = to_wide_null("Open Bettter Sound System");
                    let s_mic = to_wide_null("Toggle Mic Mute");
                    let s_stop = to_wide_null("Stop All Sounds");
                    let s_exit = to_wide_null("Exit");
                    AppendMenuW(hmenu, MF_STRING, ID_TRAY_OPEN, s_open.as_ptr());
                    AppendMenuW(hmenu, MF_SEPARATOR, 0, std::ptr::null());
                    AppendMenuW(hmenu, MF_STRING, ID_TRAY_MUTE_MIC, s_mic.as_ptr());
                    AppendMenuW(hmenu, MF_STRING, ID_TRAY_STOP_SOUNDS, s_stop.as_ptr());
                    AppendMenuW(hmenu, MF_SEPARATOR, 0, std::ptr::null());
                    AppendMenuW(hmenu, MF_STRING, ID_TRAY_EXIT, s_exit.as_ptr());

                    let mut pt = POINT { x: 0, y: 0 };
                    GetCursorPos(&mut pt);
                    SetForegroundWindow(hwnd);
                    let cmd = TrackPopupMenu(hmenu, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, std::ptr::null());
                    PostMessageW(hwnd, WM_NULL, 0, 0);
                    DestroyMenu(hmenu);
                    match cmd as usize {
                        ID_TRAY_OPEN => {
                            emit_event(HostEvent::ShowWindow);
                            bring_app_windows_to_front();
                        }
                        ID_TRAY_MUTE_MIC => emit_event(HostEvent::ToggleMicMute),
                        ID_TRAY_STOP_SOUNDS => {
                            // Execute directly so it works instantaneously even when hidden (SW_HIDE) in tray!
                            crate::ffi::bss_soundboard_stop_all();
                        }
                        ID_TRAY_EXIT => {
                            trigger_tray_exit(hwnd);
                        }
                        _ => {}
                    }
                }
            }
            0
        }
        WM_COMMAND if (wparam & 0xFFFF) == ID_TRAY_EXIT => {
            trigger_tray_exit(hwnd);
            0
        }
        WM_SHUTDOWN_HOST => {
            PostQuitMessage(0);
            0
        }
        _ => DefWindowProcW(hwnd, msg, wparam, lparam),
    }
}
