#![windows_subsystem = "windows"]

mod app;
mod config;
mod controller;
mod ffi;
mod icons;
mod telemetry;
mod theme;
mod views;
mod win32;

use app::BssDesktopApp;
use egui::{IconData, ViewportBuilder};
use std::sync::{Arc, Mutex};
use win32::SingleInstanceGuard;

const APP_ICO_BYTES: &[u8] = include_bytes!("../../assets/app.ico");

pub fn load_embedded_icon() -> Option<Arc<IconData>> {
    let img = image::load_from_memory(APP_ICO_BYTES).ok()?.to_rgba8();
    Some(Arc::new(IconData {
        rgba: img.to_vec(),
        width: img.width(),
        height: img.height(),
    }))
}

fn main() {
    // 0. Ensure working directory matches executable folder (critical when launched by Windows Run at boot!)
    win32::set_current_dir_to_exe();

    // 1. Single-instance guard (< 0.1ms): if already running in tray, wake it immediately and exit!
    let Some(guard) = SingleInstanceGuard::try_acquire() else {
        return;
    };

    let args: Vec<String> = std::env::args().collect();
    let start_min_arg = args.iter().any(|a| a.eq_ignore_ascii_case("--minimized"));
    let force_show_arg = args.iter().any(|a| a.eq_ignore_ascii_case("--show"));
    let open_mini_arg = args.iter().any(|a| a.eq_ignore_ascii_case("--mini"));

    // 2. Fast synchronous JSON config read (< 1ms)
    let initial_cfg = config::load_config_fast();
    let start_hidden = !force_show_arg
        && (start_min_arg || initial_cfg.as_ref().map(|c| c.settings.start_minimized).unwrap_or(false));

    // 3. IMMEDIATELY start C++20 audio engine + monitor/mix/channel routing BEFORE OpenGL window creation!
    //    Audio starts pumping in ~60ms — live BEFORE the UI even finishes appearing (zero audible startup delay!)
    let (cfg_resolved, bg_rx) = controller::spawn_audio_bootstrap(initial_cfg);

    let shared_boot = Arc::new(Mutex::new(Some((guard, cfg_resolved, bg_rx))));
    let icon = load_embedded_icon();

    // 4. Boot-resilient GUI startup: retries briefly if DWM/OpenGL is still initializing during Windows logon!
    for attempt in 0..4u32 {
        let mut vp = ViewportBuilder::default()
            .with_title("Bettter Sound System")
            .with_inner_size([1340.0, 780.0])
            .with_min_inner_size([960.0, 580.0])
            .with_visible(!start_hidden);

        if let Some(ic) = &icon {
            vp = vp.with_icon(ic.clone());
        }

        let hw = if attempt < 3 {
            eframe::HardwareAcceleration::Preferred
        } else {
            eframe::HardwareAcceleration::Off
        };

        let options = eframe::NativeOptions {
            viewport: vp,
            vsync: false, // Prevents NVIDIA OpenGL driver busy-wait CPU spin; we pace repaints cleanly!
            hardware_acceleration: hw,
            ..Default::default()
        };

        let boot_slot = shared_boot.clone();
        let app_icon = icon.clone();
        let res = eframe::run_native(
            "Bettter Sound System",
            options,
            Box::new(move |cc| {
                let (guard, cfg, bg_rx) = boot_slot
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .take()
                    .expect("boot state already consumed");
                Ok(Box::new(BssDesktopApp::new(cc, guard, cfg, bg_rx, !start_hidden, open_mini_arg, app_icon)))
            }),
        );

        match res {
            Ok(()) => break,
            Err(e) => {
                win32::log_startup_note(&format!("eframe attempt {} failed: {}", attempt + 1, e));
                // If closure wasn't consumed (OpenGL/WGL init failed before app creator ran), retry cleanly!
                if shared_boot.lock().unwrap_or_else(|e| e.into_inner()).is_some() && attempt < 3 {
                    std::thread::sleep(std::time::Duration::from_millis(800));
                    continue;
                }
                break;
            }
        }
    }
}
