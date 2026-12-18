use crate::config::{export_profile, import_profile};
use crate::controller::AudioController;
use crate::icons::{draw_icon, Icon};
use crate::theme::*;
use crate::views::hotkey_recorder_row;
use crate::win32;
use egui::{vec2, Align, CornerRadius, Layout, RichText, ScrollArea, Stroke, Ui};

#[derive(Default)]
pub struct SettingsViewState {
    pub status_banner: String,
    pub recording_stop_hotkey: bool,
    pub recording_cycle_hotkey: bool,
}

pub fn render_settings_view(
    ui: &mut Ui,
    ctrl: &mut AudioController,
    state: &mut SettingsViewState,
) {
    ui.horizontal(|ui| {
        ui.label(RichText::new("Settings").size(24.0).strong().color(TEXT_PRIMARY));
        if !state.status_banner.is_empty() {
            ui.add_space(14.0);
            ui.label(RichText::new(&state.status_banner).size(12.5).color(ACCENT_TEAL));
        }
    });
    ui.add_space(10.0);

    ScrollArea::vertical().show(ui, |ui| {
        // --- 1. Unlimited Virtual Outputs Manager ---
        settings_card(ui, "Virtual Audio Devices (Outputs & Microphones)", |ui| {
            let usb_ok = ctrl.usb_mic_driver_available;
            let active_mics = ctrl.active_usb_mics;
            let active_ch_sinks = ctrl.active_usb_ch_sinks;
            let total_virt = ctrl.virtual_pairs.len() as i32 + active_mics + active_ch_sinks;

            ui.horizontal_wrapped(|ui| {
                if !usb_ok {
                    let (ir, _) = ui.allocate_exact_size(vec2(16.0, 16.0), egui::Sense::hover());
                    draw_icon(ui.painter(), Icon::Alert, ir.center(), 15.0, ACCENT_AMBER);
                }
                ui.label(
                    RichText::new(if usb_ok {
                        format!(
                            "BSS Virtual Audio Engine READY (WHQL USB/IP UDE + usbaudio.sys) — {} virtual mics + {} channel outputs active ({} total)",
                            active_mics, active_ch_sinks, total_virt
                        )
                    } else {
                        "USB/IP UDE driver not detected — click Install Driver below for native BSS Virtual Audio devices.".to_string()
                    })
                    .size(12.5)
                    .color(if usb_ok { ACCENT_TEAL } else { ACCENT_AMBER }),
                );
            });

            ui.add_space(6.0);
            ui.horizontal_wrapped(|ui| {
                let mut auto_ren = ctrl.config.settings.auto_rename_virtual_mics;
                if toggle_switch(ui, &mut auto_ren).changed() {
                    ctrl.config.settings.auto_rename_virtual_mics = auto_ren;
                    ctrl.mark_dirty();
                }
                ui.label(RichText::new("Auto-rename & brand Virtual Audio devices as 'BSS Virtual Audio' when channels or mixes are renamed").size(12.5));
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if ui.button("Re-brand All Now").clicked() {
                        ctrl.rebrand_all_virtual_cables();
                        ctrl.refresh_devices_now();
                        state.status_banner = "Re-branded all BSS Virtual Audio devices.".into();
                    }
                });
            });

            ui.add_space(6.0);
            for ch in &ctrl.config.channels {
                if usb_ok && crate::controller::channel_uses_virtual_playback(ch.source_type) {
                    let ep = ctrl.cached_usb_ch_endpoint(ch.id);
                    ui.label(
                        RichText::new(format!(
                            "  • {} (BSS Virtual Audio)  ->  Channel Output Device (48 kHz Stereo, {})",
                            ch.name,
                            if ep.is_empty() { "Attaching..." } else { "Online" }
                        ))
                        .size(12.0)
                        .color(TEXT_PRIMARY),
                    );
                }
            }
            for m in &ctrl.config.mixes {
                if m.use_usb_virtual_mic {
                    let ep = ctrl.cached_usb_mic_endpoint(m.id);
                    ui.label(
                        RichText::new(format!(
                            "  • {} (BSS Virtual Audio)  ->  Virtual Microphone (48 kHz Stereo, {})",
                            m.name,
                            if ep.is_empty() { "Attaching..." } else { "Online" }
                        ))
                        .size(12.0)
                        .color(ACCENT_TEAL),
                    );
                }
            }
            for vp in &ctrl.virtual_pairs {
                ui.label(
                    RichText::new(format!("  • {}  <->  {} ({})", vp.capture_name, vp.render_name, vp.driver_tag))
                        .size(12.0)
                        .color(TEXT_SECONDARY),
                );
            }
        });

        ui.add_space(10.0);

        // --- 2. Audio Engine & Performance ---
        settings_card(ui, "Native C++20 AVX2 Audio Engine", |ui| {
            let mut engine_dirty = false;
            ui.horizontal_wrapped(|ui| {
                ui.label("Sample Rate:");
                let cur_sr = ctrl.config.settings.sample_rate;
                egui::ComboBox::from_id_salt("set_sr_combo").selected_text(format!("{} Hz", cur_sr)).width(120.0).show_ui(ui, |ui| {
                    for sr in [44100, 48000, 96000] {
                        if ui.selectable_label(cur_sr == sr, format!("{} Hz", sr)).clicked() {
                            ctrl.config.settings.sample_rate = sr;
                            engine_dirty = true;
                        }
                    }
                });

                ui.add_space(12.0);
                ui.label("Buffer Size:");
                let cur_bf = ctrl.config.settings.buffer_frames;
                let lat_ms = cur_bf as f32 * 1000.0 / cur_sr.max(1) as f32;
                egui::ComboBox::from_id_salt("set_bf_combo").selected_text(format!("{} frames ({:.1} ms)", cur_bf, lat_ms)).width(165.0).show_ui(ui, |ui| {
                    for bf in [256, 480, 512, 960] {
                        let ms = bf as f32 * 1000.0 / cur_sr.max(1) as f32;
                        if ui.selectable_label(cur_bf == bf, format!("{} frames ({:.1} ms)", bf, ms)).clicked() {
                            ctrl.config.settings.buffer_frames = bf;
                            engine_dirty = true;
                        }
                    }
                });

                if ui.button("Apply & Restart Engine").clicked() {
                    engine_dirty = true;
                }
            });

            if engine_dirty {
                ctrl.reload_engine_settings();
                state.status_banner = "Audio engine restarted with updated parameters.".into();
            }

            ui.add_space(6.0);
            ui.label(
                RichText::new(format!(
                    "Process CPU: {:.2}%  |  DSP Load: {:.1}%  |  App RAM: {:.1} MB  |  Latency: {:.1} ms  |  XRuns: {}  |  PolicyConfig: {}",
                    ctrl.process_cpu_percent,
                    ctrl.telemetry.cpu_load_percent,
                    ctrl.process_memory_mb,
                    ctrl.telemetry.audio_latency_ms,
                    ctrl.telemetry.xrun_count,
                    if ctrl.policy_config_supported { "Win11 Supported" } else { "Fallback" }
                ))
                .size(12.0)
                .color(TEXT_MUTED),
            );
            ui.add_space(8.0);
            ui.horizontal_wrapped(|ui| {
                let drv_ok = ctrl.usb_mic_driver_available;
                ui.label(RichText::new("Virtual Audio Driver:").size(12.5).strong());
                ui.label(
                    RichText::new(if drv_ok {
                        "Active (WHQL Virtual USB Mics Ready)"
                    } else {
                        "Not Installed (Required for Discord / OBS Virtual Outputs)"
                    })
                    .size(12.0)
                    .color(if drv_ok { ACCENT_TEAL } else { ACCENT_AMBER }),
                );
                let btn_lbl = if ctrl.driver_installing {
                    "Installing..."
                } else if drv_ok {
                    "Repair Driver"
                } else {
                    "Install Driver (Admin)"
                };
                if ui.add_enabled(!ctrl.driver_installing, egui::Button::new(btn_lbl)).clicked() {
                    ctrl.start_driver_install();
                }
            });
            if !ctrl.driver_install_note.is_empty() {
                ui.label(RichText::new(&ctrl.driver_install_note).size(11.5).color(ACCENT_TEAL));
            }
        });

        ui.add_space(10.0);

        // --- 3. Startup, System Tray & Behavior ---
        settings_card(ui, "Startup, Tray & Behavior", |ui| {
            let mut startup_changed = false;
            ui.horizontal(|ui| {
                if toggle_switch(ui, &mut ctrl.config.settings.launch_on_startup).changed() {
                    startup_changed = true;
                    ctrl.mark_dirty();
                }
                ui.label("Launch automatically on Windows startup (cold start < 0.5s)");
            });
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                if toggle_switch(ui, &mut ctrl.config.settings.start_minimized).changed() {
                    startup_changed = true;
                    ctrl.mark_dirty();
                }
                ui.label("Start minimized to System Tray");
            });
            if startup_changed {
                win32::set_launch_on_startup(ctrl.config.settings.launch_on_startup, ctrl.config.settings.start_minimized);
            }
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                if toggle_switch(ui, &mut ctrl.config.settings.minimize_to_tray_on_close).changed() {
                    ctrl.mark_dirty();
                }
                ui.label("Minimize to System Tray when closing window (keeps audio running at ~0% UI CPU)");
            });
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                if toggle_switch(ui, &mut ctrl.config.settings.allow_volume_boost).changed() {
                    ctrl.mark_dirty();
                }
                ui.label("Allow Volume Boost up to 150% (+6 dB) on Mixer sliders");
            });
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                if toggle_switch(ui, &mut ctrl.config.settings.restore_app_routing_on_exit).changed() {
                    ctrl.mark_dirty();
                }
                ui.label("Restore routed app playback endpoints to Windows Default on exit");
            });
        });

        ui.add_space(10.0);

        // --- 4. Global Hotkeys & VST3 Folders ---
        settings_card(ui, "Global Hotkeys & VST3 Plugin Paths", |ui| {
            let failed = ctrl.failed_hotkeys.clone();
            ui.horizontal_wrapped(|ui| {
                ui.label("Stop All Soundboard Pads:");
                let mut stop_hk = ctrl.config.settings.stop_all_sounds_hotkey.clone();
                if hotkey_recorder_row(ui, &mut stop_hk, &mut state.recording_stop_hotkey, &failed) {
                    state.recording_cycle_hotkey = false;
                    ctrl.config.settings.stop_all_sounds_hotkey = stop_hk;
                    ctrl.rebuild_hotkey_map();
                    ctrl.mark_dirty();
                }
                if state.recording_stop_hotkey {
                    state.recording_cycle_hotkey = false;
                }
            });
            ui.add_space(4.0);
            ui.horizontal_wrapped(|ui| {
                ui.label("Cycle Monitored Mix:");
                let mut cyc_hk = ctrl.config.settings.toggle_monitor_mix_hotkey.clone();
                if hotkey_recorder_row(ui, &mut cyc_hk, &mut state.recording_cycle_hotkey, &failed) {
                    state.recording_stop_hotkey = false;
                    ctrl.config.settings.toggle_monitor_mix_hotkey = cyc_hk;
                    ctrl.rebuild_hotkey_map();
                    ctrl.mark_dirty();
                }
                if state.recording_cycle_hotkey {
                    state.recording_stop_hotkey = false;
                }
            });
            ui.add_space(6.0);
            ui.horizontal_wrapped(|ui| {
                ui.label("Extra VST3 Directories (; separated):");
                if ui.add(egui::TextEdit::singleline(&mut ctrl.config.settings.extra_vst3_dirs).desired_width(340.0).hint_text(r"D:\Audio\VST3")).changed() {
                    ctrl.mark_dirty();
                }
            });
        });

        ui.add_space(10.0);

        // --- 5. Profiles Export / Import ---
        settings_card(ui, "Profiles & Backup", |ui| {
            ui.horizontal_wrapped(|ui| {
                if ui.button("Export Profile (.json)...").clicked() {
                    ctrl.snapshot_vst3_states();
                    if let Some(p) = win32::save_file_dialog("Export Mixer Profile", "JSON Profile (*.json)", "*.json", "bss-profile.json") {
                        match export_profile(&ctrl.config, &p) {
                            Ok(()) => state.status_banner = format!("Exported profile to {}", p.display()),
                            Err(e) => state.status_banner = format!("Export failed: {}", e),
                        }
                    }
                }
                if ui.button("Import Profile (.json)...").clicked() {
                    if let Some(p) = win32::open_file_dialog("Import Mixer Profile", "JSON Profile (*.json)", "*.json") {
                        match import_profile(&p) {
                            Ok(new_cfg) => {
                                ctrl.import_profile_config(new_cfg);
                                ctrl.save_now();
                                state.status_banner = format!("Imported profile from {}", p.display());
                            }
                            Err(e) => state.status_banner = format!("Import failed: {}", e),
                        }
                    }
                }
            });
        });
    });
}

fn settings_card(ui: &mut Ui, title: &str, body: impl FnOnce(&mut Ui)) {
    egui::Frame::new()
        .fill(BG_CARD)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .corner_radius(CornerRadius::same(9))
        .inner_margin(14.0)
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.label(RichText::new(title).size(14.0).strong().color(TEXT_PRIMARY));
            ui.add_space(8.0);
            body(ui);
        });
}
