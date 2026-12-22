use crate::config::{config_dir, export_profile, import_profile};
use crate::controller::{channel_uses_virtual_playback, AudioController};
use crate::icons::{draw_icon, Icon};
use crate::theme::*;
use crate::views::hotkey_recorder_row;
use crate::win32;
use egui::{pos2, vec2, Align, Color32, CornerRadius, Layout, Rect, RichText, ScrollArea, Sense, Stroke, StrokeKind, Ui};

#[derive(Clone, Copy, PartialEq, Eq, Default)]
pub enum SettingsTab {
    #[default]
    General,
    AudioEngine,
    VirtualAudio,
    ShortcutsVst,
    BackupInfo,
}

#[derive(Default)]
pub struct SettingsViewState {
    pub active_tab: SettingsTab,
    pub status_banner: String,
    pub status_is_error: bool,
    pub recording_stop_hotkey: bool,
    pub recording_cycle_hotkey: bool,
}

pub fn render_settings_view(
    ui: &mut Ui,
    ctrl: &mut AudioController,
    state: &mut SettingsViewState,
) {
    let avail_w = ui.available_width();
    let scale = (avail_w / 1380.0).clamp(1.0, 1.30);
    let content_w = avail_w.min(1140.0);

    // Cancel any active hotkey capture when switching away from Shortcuts tab
    if state.active_tab != SettingsTab::ShortcutsVst {
        state.recording_stop_hotkey = false;
        state.recording_cycle_hotkey = false;
    }

    // --- 1. Studio Header Row ---
    ui.allocate_ui(vec2(content_w, 0.0), |ui| {
        ui.horizontal(|ui| {
            ui.vertical(|ui| {
                ui.spacing_mut().item_spacing.y = 2.0;
                ui.label(
                    RichText::new("Settings")
                        .size((25.0 * scale).clamp(24.0, 30.0))
                        .strong()
                        .color(TEXT_PRIMARY),
                );
                ui.label(
                    RichText::new("Configure audio engine performance, virtual devices, global shortcuts, and profile backups")
                        .size(12.5)
                        .color(TEXT_MUTED),
                );
            });

            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                // Live Engine Health Pill (click to jump straight to Audio Engine tab!)
                let sr_khz = ctrl.config.settings.sample_rate as f32 / 1000.0;
                let lat_ms = if ctrl.telemetry.audio_latency_ms > 0.1 {
                    ctrl.telemetry.audio_latency_ms
                } else {
                    ctrl.config.settings.buffer_frames as f32 * 1000.0 / ctrl.config.settings.sample_rate.max(1) as f32
                };
                let xruns = ctrl.telemetry.xrun_count;
                let health_txt = format!("{:.1} kHz  •  {:.1} ms  •  {} XRuns", sr_khz, lat_ms, xruns);
                let dot_col = if !ctrl.engine_ready {
                    ACCENT_AMBER
                } else if xruns > 0 {
                    ACCENT_AMBER
                } else {
                    ACCENT_TEAL
                };
                let pill_resp = egui::Frame::new()
                    .fill(BG_CARD)
                    .stroke(Stroke::new(1.0_f32, if state.active_tab == SettingsTab::AudioEngine { ACCENT_TEAL.linear_multiply(0.6) } else { BORDER_SUBTLE }))
                    .corner_radius(CornerRadius::same(16))
                    .inner_margin(vec2(12.0, 6.0))
                    .show(ui, |ui| {
                        ui.with_layout(Layout::left_to_right(Align::Center), |ui| {
                            ui.spacing_mut().item_spacing.x = 7.0;
                            let (dr, _) = ui.allocate_exact_size(vec2(8.0, 8.0), Sense::hover());
                            ui.painter().circle_filled(dr.center(), 4.5, dot_col.linear_multiply(0.32));
                            ui.painter().circle_filled(dr.center(), 3.0, dot_col);
                            ui.label(RichText::new(health_txt).size(11.5).strong().color(TEXT_PRIMARY));
                        });
                    })
                    .response
                    .interact(Sense::click());
                if pill_resp.on_hover_text("Live C++20 AVX2 engine status — click to open Audio Engine settings").clicked() {
                    state.active_tab = SettingsTab::AudioEngine;
                }
            });
        });

        // --- Optional Dismissible Toast Banner ---
        if !state.status_banner.is_empty() {
            ui.add_space(10.0);
            let tint = if state.status_is_error { ACCENT_RED } else { ACCENT_TEAL };
            let bg = if state.status_is_error {
                Color32::from_rgb(0x2E, 0x1A, 0x1C)
            } else {
                Color32::from_rgb(0x13, 0x26, 0x21)
            };
            let mut dismiss = false;
            egui::Frame::new()
                .fill(bg)
                .stroke(Stroke::new(1.0_f32, tint.linear_multiply(0.55)))
                .corner_radius(CornerRadius::same(9))
                .inner_margin(vec2(12.0, 7.0))
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.horizontal(|ui| {
                        let (ir, _) = ui.allocate_exact_size(vec2(16.0, 16.0), Sense::hover());
                        draw_icon(
                            ui.painter(),
                            if state.status_is_error { Icon::Alert } else { Icon::Sparkles },
                            ir.center(),
                            14.5,
                            tint,
                        );
                        ui.label(RichText::new(&state.status_banner).size(12.5).color(TEXT_PRIMARY));
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if ui.small_button(RichText::new("Dismiss").size(11.0).color(TEXT_SECONDARY)).clicked() {
                                dismiss = true;
                            }
                        });
                    });
                });
            if dismiss {
                state.status_banner.clear();
                state.status_is_error = false;
            }
        }

        ui.add_space(14.0);

        // --- 2. Segmented Category Pill Navigation Bar ---
        let virt_count = ctrl.active_usb_mics + ctrl.active_usb_ch_sinks + ctrl.virtual_pairs.len() as i32;
        let has_hk_conflict = !ctrl.failed_hotkey_ids.is_empty();
        egui::Frame::new()
            .fill(Color32::from_rgb(0x14, 0x14, 0x16))
            .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
            .corner_radius(CornerRadius::same(11))
            .inner_margin(vec2(6.0, 5.0))
            .show(ui, |ui| {
                ui.set_width(ui.available_width());
                ui.horizontal_wrapped(|ui| {
                    ui.spacing_mut().item_spacing = vec2(6.0, 6.0);
                    let tabs = [
                        (SettingsTab::General, Icon::NavSettings, "General", None, false),
                        (SettingsTab::AudioEngine, Icon::FxWave, "Audio Engine", None, false),
                        (
                            SettingsTab::VirtualAudio,
                            Icon::Broadcast,
                            "Virtual Audio",
                            if virt_count > 0 { Some(virt_count.to_string()) } else { None },
                            ctrl.engine_ready && !ctrl.usb_mic_driver_available,
                        ),
                        (SettingsTab::ShortcutsVst, Icon::Keyboard, "Shortcuts & VST3", None, has_hk_conflict),
                        (SettingsTab::BackupInfo, Icon::FolderAudio, "Backup & Info", None, false),
                    ];
                    for (tab, icon, label, badge, warn_dot) in tabs {
                        let active = state.active_tab == tab;
                        if tab_pill_btn(ui, icon, label, badge.as_deref(), warn_dot, active).clicked() {
                            state.active_tab = tab;
                        }
                    }
                });
            });
    });

    ui.add_space(14.0);

    // --- 3. Active Category Content Pane ---
    ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
        ui.allocate_ui(vec2(content_w, 0.0), |ui| match state.active_tab {
            SettingsTab::General => render_general_tab(ui, ctrl),
            SettingsTab::AudioEngine => render_audio_engine_tab(ui, ctrl, state),
            SettingsTab::VirtualAudio => render_virtual_audio_tab(ui, ctrl, state),
            SettingsTab::ShortcutsVst => render_shortcuts_vst_tab(ui, ctrl, state),
            SettingsTab::BackupInfo => render_backup_info_tab(ui, ctrl, state),
        });
        ui.add_space(16.0);
    });
}

// =========================================================================
// TAB 1: GENERAL (Startup, System Tray & Mixer Behavior)
// =========================================================================
fn render_general_tab(ui: &mut Ui, ctrl: &mut AudioController) {
    let mut startup_changed = false;

    section_card(
        ui,
        Icon::System,
        "Startup & System Tray",
        "Control how Bettter Sound System launches and runs in the background",
        None,
        |ui| {
            if toggle_setting_row(
                ui,
                "Launch on Windows startup",
                "Starts automatically at Windows logon with < 0.5s audio bootstrap.",
                &mut ctrl.config.settings.launch_on_startup,
            ) {
                startup_changed = true;
                ctrl.mark_dirty();
            }
            hairline(ui);
            if toggle_setting_row(
                ui,
                "Start minimized to System Tray",
                "Boots quietly in the notification area while keeping all mixes and hotkeys active.",
                &mut ctrl.config.settings.start_minimized,
            ) {
                startup_changed = true;
                ctrl.mark_dirty();
            }
            hairline(ui);
            if toggle_setting_row(
                ui,
                "Minimize to tray when closing window",
                "Clicking X hides the window instead of quitting, dropping UI & GPU usage to ~0%.",
                &mut ctrl.config.settings.minimize_to_tray_on_close,
            ) {
                ctrl.mark_dirty();
            }
        },
    );

    if startup_changed {
        win32::set_launch_on_startup(
            ctrl.config.settings.launch_on_startup,
            ctrl.config.settings.start_minimized,
        );
    }

    ui.add_space(12.0);

    section_card(
        ui,
        Icon::NavMixer,
        "Mixer & Audio Routing",
        "Fine-tune fader range, endpoint branding, and clean shutdown behavior",
        None,
        |ui| {
            if toggle_setting_row(
                ui,
                "Allow volume boost up to 150% (+6 dB)",
                "Extends Mixer channel and matrix sliders beyond 100% with a subtle unity tick mark.",
                &mut ctrl.config.settings.allow_volume_boost,
            ) {
                ctrl.mark_dirty();
            }
            hairline(ui);
            if toggle_setting_row(
                ui,
                "Restore app audio routing on exit",
                "Returns Windows per-app playback assignments back to your default output when quitting.",
                &mut ctrl.config.settings.restore_app_routing_on_exit,
            ) {
                ctrl.mark_dirty();
            }
            hairline(ui);
            if toggle_setting_row(
                ui,
                "Auto-rename virtual audio devices",
                "Automatically stamps 'BSS Virtual Audio' branding when you rename channels or mixes.",
                &mut ctrl.config.settings.auto_rename_virtual_mics,
            ) {
                ctrl.mark_dirty();
            }
        },
    );
}

// =========================================================================
// TAB 2: AUDIO ENGINE (Live KPIs + Segmented Sample Rate & Buffer Controls)
// =========================================================================
fn render_audio_engine_tab(ui: &mut Ui, ctrl: &mut AudioController, state: &mut SettingsViewState) {
    let cur_sr = ctrl.config.settings.sample_rate;
    let cur_bf = ctrl.config.settings.buffer_frames;
    let block_ms = cur_bf as f32 * 1000.0 / cur_sr.max(1) as f32;
    let live_lat = if ctrl.telemetry.audio_latency_ms > 0.1 {
        ctrl.telemetry.audio_latency_ms
    } else {
        block_ms
    };

    // 4-Column Live Telemetry KPI Strip
    let wide = ui.available_width() >= 700.0;
    let kpis = [
        (
            "PROCESS CPU",
            format!("{:.2}%", ctrl.process_cpu_percent),
            "Matches Task Manager total".to_string(),
            if ctrl.process_cpu_percent > 8.0 { ACCENT_AMBER } else { ACCENT_TEAL },
        ),
        (
            "DSP BUDGET",
            format!("{:.1}%", ctrl.telemetry.cpu_load_percent),
            format!("of {:.1} ms audio block", block_ms),
            if ctrl.telemetry.cpu_load_percent > 60.0 { ACCENT_AMBER } else { ACCENT_TEAL },
        ),
        (
            "APP MEMORY",
            format!("{:.0} MB", ctrl.process_memory_mb),
            "Working set footprint".to_string(),
            Color32::from_rgb(0x38, 0xBD, 0xF8),
        ),
        (
            "LATENCY & XRUNS",
            format!("{:.1} ms", live_lat),
            format!(
                "{} dropouts  •  {}",
                ctrl.telemetry.xrun_count,
                if ctrl.policy_config_supported { "Win11 Policy" } else { "Fallback" }
            ),
            if ctrl.telemetry.xrun_count > 0 { ACCENT_AMBER } else { ACCENT_GREEN_FX },
        ),
    ];

    if wide {
        ui.columns(4, |cols| {
            for (i, (title, val, sub, accent)) in kpis.iter().enumerate() {
                kpi_tile(&mut cols[i], title, val, sub, *accent);
            }
        });
    } else {
        ui.columns(2, |cols| {
            kpi_tile(&mut cols[0], kpis[0].0, &kpis[0].1, &kpis[0].2, kpis[0].3);
            kpi_tile(&mut cols[1], kpis[1].0, &kpis[1].1, &kpis[1].2, kpis[1].3);
        });
        ui.add_space(8.0);
        ui.columns(2, |cols| {
            kpi_tile(&mut cols[0], kpis[2].0, &kpis[2].1, &kpis[2].2, kpis[2].3);
            kpi_tile(&mut cols[1], kpis[3].0, &kpis[3].1, &kpis[3].2, kpis[3].3);
        });
    }

    ui.add_space(12.0);

    // Core Engine Format & Buffer Configuration Card
    let mut engine_dirty = false;
    section_card(
        ui,
        Icon::FxWave,
        "Native C++20 AVX2 Audio Engine",
        "64-bit parametric EQ, lookahead dynamics, DeepFilterNet 3 AI denoiser, and ASRC drift tracking",
        Some("MMCSS PRO AUDIO"),
        |ui| {
            // Sample Rate Segmented Selector
            ui.label(RichText::new("SAMPLE RATE").size(10.5).strong().color(TEXT_MUTED));
            ui.add_space(6.0);
            ui.horizontal_wrapped(|ui| {
                ui.spacing_mut().item_spacing = vec2(8.0, 6.0);
                for (sr, title, sub) in [
                    (44100, "44.1 kHz", "CD Standard"),
                    (48000, "48 kHz", "Studio & Broadcast"),
                    (96000, "96 kHz", "Hi-Res Mastering"),
                ] {
                    if option_tile_btn(ui, title, sub, cur_sr == sr, 152.0).clicked() && cur_sr != sr {
                        ctrl.config.settings.sample_rate = sr;
                        engine_dirty = true;
                    }
                }
            });

            ui.add_space(14.0);
            hairline(ui);
            ui.add_space(10.0);

            // Buffer Size Segmented Selector
            ui.label(RichText::new("MIXER BLOCK BUFFER").size(10.5).strong().color(TEXT_MUTED));
            ui.add_space(6.0);
            ui.horizontal_wrapped(|ui| {
                ui.spacing_mut().item_spacing = vec2(8.0, 6.0);
                for (bf, tag) in [
                    (256, "Ultra-Low"),
                    (480, "Balanced · Recommended"),
                    (512, "Standard"),
                    (960, "Safe · High Load"),
                ] {
                    let ms = bf as f32 * 1000.0 / cur_sr.max(1) as f32;
                    let title = format!("{} frames ({:.1} ms)", bf, ms);
                    if option_tile_btn(ui, &title, tag, cur_bf == bf, 168.0).clicked() && cur_bf != bf {
                        ctrl.config.settings.buffer_frames = bf;
                        engine_dirty = true;
                    }
                }
            });

            ui.add_space(14.0);
            hairline(ui);
            ui.add_space(6.0);

            let mut auto_sidetone = ctrl.config.settings.auto_mute_hardware_sidetone;
            let sidetone_desc = match ctrl.monitor_sidetone_state {
                1 => "Automatically mutes built-in USB mic headphone sidetone to prevent room feedback (Current device: Muted)",
                0 => "Automatically mutes built-in USB mic headphone sidetone to prevent room feedback (Current device: Live)",
                _ => "Automatically mutes built-in headphone mic monitoring when listening through a USB microphone's 3.5mm jack",
            };
            if toggle_setting_row(ui, "Auto-Mute USB Mic Hardware Sidetone", sidetone_desc, &mut auto_sidetone) {
                ctrl.config.settings.auto_mute_hardware_sidetone = auto_sidetone;
                ctrl.mark_dirty();
                if auto_sidetone {
                    ctrl.refresh_monitor_sidetone_async(true);
                }
            }

            ui.add_space(8.0);
            hairline(ui);
            ui.add_space(10.0);

            ui.horizontal_wrapped(|ui| {
                ui.label(
                    RichText::new("Changing sample rate or buffer size cleanly re-syncs all active WASAPI streams and DSP filters.")
                        .size(11.5)
                        .color(TEXT_MUTED),
                );
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if action_pill_btn(ui, Icon::Bolt, "Restart Engine", BG_ELEVATED, BORDER_SUBTLE, TEXT_PRIMARY, 30.0).clicked() {
                        engine_dirty = true;
                    }
                });
            });
        },
    );

    if engine_dirty {
        ctrl.reload_engine_settings();
        state.status_banner = format!(
            "Audio engine restarted at {} Hz / {} frames.",
            ctrl.config.settings.sample_rate, ctrl.config.settings.buffer_frames
        );
        state.status_is_error = false;
    }
}

// =========================================================================
// TAB 3: VIRTUAL AUDIO (Driver Hero + Channel Sinks + Virtual Mics)
// =========================================================================
fn render_virtual_audio_tab(ui: &mut Ui, ctrl: &mut AudioController, state: &mut SettingsViewState) {
    let usb_ok = ctrl.usb_mic_driver_available;
    let active_mics = ctrl.active_usb_mics;
    let active_ch_sinks = ctrl.active_usb_ch_sinks;
    let total_virt = active_mics + active_ch_sinks + ctrl.virtual_pairs.len() as i32;

    // Hero Driver Status Banner Card
    let hero_bg = if usb_ok { Color32::from_rgb(0x13, 0x24, 0x20) } else { Color32::from_rgb(0x2B, 0x20, 0x13) };
    let hero_brd = if usb_ok { ACCENT_TEAL.linear_multiply(0.50) } else { ACCENT_AMBER.linear_multiply(0.65) };
    let hero_accent = if usb_ok { ACCENT_TEAL } else { ACCENT_AMBER };

    egui::Frame::new()
        .fill(hero_bg)
        .stroke(Stroke::new(1.0_f32, hero_brd))
        .corner_radius(CornerRadius::same(11))
        .inner_margin(14.0)
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.horizontal_wrapped(|ui| {
                // Medallion icon
                let (mr, _) = ui.allocate_exact_size(vec2(40.0, 40.0), Sense::hover());
                if ui.is_rect_visible(mr) {
                    ui.painter().rect_filled(mr, CornerRadius::same(10), hero_accent.linear_multiply(0.18));
                    ui.painter().rect_stroke(mr, CornerRadius::same(10), Stroke::new(1.0_f32, hero_accent.linear_multiply(0.45)), StrokeKind::Inside);
                    draw_icon(ui.painter(), if usb_ok { Icon::Broadcast } else { Icon::Alert }, mr.center(), 20.0, hero_accent);
                }
                ui.add_space(4.0);

                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 2.0;
                    ui.horizontal(|ui| {
                        ui.label(
                            RichText::new(if usb_ok {
                                "BSS Virtual Audio Driver Ready"
                            } else {
                                "Virtual Audio Driver Required"
                            })
                            .size(14.5)
                            .strong()
                            .color(TEXT_PRIMARY),
                        );
                        badge_pill(
                            ui,
                            if usb_ok { "WHQL USB/IP UDE" } else { "NOT INSTALLED" },
                            hero_accent.linear_multiply(0.20),
                            hero_accent,
                        );
                    });
                    ui.label(
                        RichText::new(if usb_ok {
                            format!(
                                "{} channel outputs  •  {} virtual microphones  •  {} total virtual endpoints (48 kHz Stereo)",
                                active_ch_sinks, active_mics, total_virt
                            )
                        } else {
                            "Install the bundled WHQL virtual USB driver to expose unlimited BSS Virtual Audio outputs and microphones.".into()
                        })
                        .size(12.0)
                        .color(if usb_ok { TEXT_SECONDARY } else { ACCENT_AMBER }),
                    );
                });

                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    let drv_lbl = if ctrl.driver_installing {
                        "Installing..."
                    } else if usb_ok {
                        "Repair Driver"
                    } else {
                        "Install Driver (Admin)"
                    };
                    let (btn_bg, btn_brd, btn_fg) = if usb_ok {
                        (BG_ELEVATED, BORDER_SUBTLE, TEXT_PRIMARY)
                    } else {
                        (ACCENT_AMBER, ACCENT_AMBER, Color32::from_rgb(0x12, 0x12, 0x12))
                    };
                    ui.add_enabled_ui(!ctrl.driver_installing, |ui| {
                        if action_pill_btn(ui, Icon::Bolt, drv_lbl, btn_bg, btn_brd, btn_fg, 30.0).clicked() {
                            ctrl.start_driver_install();
                        }
                    });
                    if usb_ok {
                        if action_pill_btn(ui, Icon::Sparkles, "Re-brand All", BG_CARD, BORDER_SUBTLE, TEXT_PRIMARY, 30.0)
                            .on_hover_text("Re-apply 'BSS Virtual Audio' friendly names to all virtual devices")
                            .clicked()
                        {
                            ctrl.rebrand_all_virtual_cables();
                            ctrl.refresh_devices_now();
                            state.status_banner = "Re-branded all BSS Virtual Audio devices.".into();
                            state.status_is_error = false;
                        }
                    }
                });
            });

            if !ctrl.driver_install_note.is_empty() {
                ui.add_space(6.0);
                ui.label(RichText::new(&ctrl.driver_install_note).size(11.5).color(hero_accent));
            }
        });

    ui.add_space(12.0);

    // Collect live endpoint inventories
    let ch_sinks: Vec<(String, String, String, bool)> = ctrl
        .config
        .channels
        .iter()
        .filter(|ch| usb_ok && channel_uses_virtual_playback(ch.source_type))
        .map(|ch| {
            let online = !ctrl.cached_usb_ch_endpoint(ch.id).is_empty();
            (ch.name.clone(), ch.icon_kind.clone(), ch.accent_hex.clone(), online)
        })
        .collect();

    let usb_mics: Vec<(String, String, bool)> = ctrl
        .config
        .mixes
        .iter()
        .filter(|m| m.use_usb_virtual_mic)
        .map(|m| {
            let online = !ctrl.cached_usb_mic_endpoint(m.id).is_empty();
            (m.name.clone(), m.icon_kind.clone(), online)
        })
        .collect();

    let render_sinks_card = |ui: &mut Ui| {
        let badge = format!("{} ACTIVE", ch_sinks.len());
        section_card(
            ui,
            Icon::SpeakerOn,
            "Channel Output Devices",
            "Playback endpoints shown in Windows, Discord & Games",
            Some(&badge),
            |ui| {
                if ch_sinks.is_empty() {
                    ui.label(RichText::new("No virtual channel outputs active yet.").size(12.0).color(TEXT_MUTED));
                } else {
                    for (name, icon_kind, accent_hex, online) in &ch_sinks {
                        let col = parse_hex_color(accent_hex, ACCENT_TEAL);
                        endpoint_row_card(
                            ui,
                            Icon::from_kind(icon_kind),
                            col,
                            &format!("{} (BSS Virtual Audio)", name),
                            "48 kHz Stereo  •  Playback Sink",
                            *online,
                        );
                        ui.add_space(5.0);
                    }
                }
            },
        );
    };

    let render_mics_card = |ui: &mut Ui| {
        let badge = format!("{} ACTIVE", usb_mics.len());
        section_card(
            ui,
            Icon::Mic,
            "Virtual Microphones",
            "Capture-only mix feeds for Discord, OBS & Voice Chat",
            Some(&badge),
            |ui| {
                if usb_mics.is_empty() {
                    ui.label(
                        RichText::new("No virtual microphones enabled. Open any Output Mix header to enable one.")
                            .size(12.0)
                            .color(TEXT_MUTED),
                    );
                } else {
                    for (name, icon_kind, online) in &usb_mics {
                        endpoint_row_card(
                            ui,
                            Icon::from_kind(icon_kind),
                            ACCENT_TEAL,
                            &format!("{} (BSS Virtual Audio)", name),
                            "48 kHz Stereo  •  Capture-Only Mic",
                            *online,
                        );
                        ui.add_space(5.0);
                    }
                }
            },
        );
    };

    if ui.available_width() >= 760.0 {
        ui.columns(2, |cols| {
            render_sinks_card(&mut cols[0]);
            render_mics_card(&mut cols[1]);
        });
    } else {
        render_sinks_card(ui);
        ui.add_space(10.0);
        render_mics_card(ui);
    }

    if !ctrl.virtual_pairs.is_empty() {
        ui.add_space(12.0);
        let lp_badge = format!("{} DETECTED", ctrl.virtual_pairs.len());
        section_card(
            ui,
            Icon::NavFlow,
            "Legacy Virtual Cables",
            "Third-party virtual cables detected on your system (optional fallback)",
            Some(&lp_badge),
            |ui| {
                for vp in &ctrl.virtual_pairs {
                    egui::Frame::new()
                        .fill(Color32::from_rgb(0x18, 0x18, 0x1B))
                        .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x27, 0x27, 0x2C)))
                        .corner_radius(CornerRadius::same(7))
                        .inner_margin(vec2(10.0, 6.0))
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            ui.horizontal_wrapped(|ui| {
                                ui.label(RichText::new(&vp.capture_name).size(12.0).color(TEXT_PRIMARY));
                                ui.label(RichText::new("↔").size(12.0).color(TEXT_MUTED));
                                ui.label(RichText::new(&vp.render_name).size(12.0).color(TEXT_SECONDARY));
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    badge_pill(ui, &vp.driver_tag, Color32::from_rgb(0x24, 0x24, 0x2A), TEXT_MUTED);
                                });
                            });
                        });
                    ui.add_space(4.0);
                }
            },
        );
    }
}

// =========================================================================
// TAB 4: SHORTCUTS & VST3 PLUGINS
// =========================================================================
fn render_shortcuts_vst_tab(ui: &mut Ui, ctrl: &mut AudioController, state: &mut SettingsViewState) {
    let stop_failed = ctrl.is_stop_all_hotkey_failed();
    let cyc_failed = ctrl.is_cycle_mix_hotkey_failed();
    let any_failed = !ctrl.failed_hotkey_ids.is_empty();

    section_card(
        ui,
        Icon::Keyboard,
        "Global Hotkeys",
        "System-wide keyboard shortcuts that work even while playing full-screen games or minimized to tray",
        if any_failed { Some("CONFLICT DETECTED") } else { None },
        |ui| {
            // Row 1: Stop All Soundboard Pads
            ui.horizontal_wrapped(|ui| {
                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 1.0;
                    ui.label(RichText::new("Stop All Soundboard Pads").size(13.0).strong().color(TEXT_PRIMARY));
                    ui.label(RichText::new("Immediately silences every playing soundboard pad.").size(11.5).color(TEXT_MUTED));
                });
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    let mut stop_hk = ctrl.config.settings.stop_all_sounds_hotkey.clone();
                    let stop_failed_vec = if stop_failed && !stop_hk.is_empty() {
                        vec![stop_hk.clone()]
                    } else {
                        Vec::new()
                    };
                    if hotkey_recorder_row(ui, &mut stop_hk, &mut state.recording_stop_hotkey, &stop_failed_vec) {
                        state.recording_cycle_hotkey = false;
                        ctrl.config.settings.stop_all_sounds_hotkey = stop_hk;
                        ctrl.rebuild_hotkey_map();
                        ctrl.mark_dirty();
                    }
                    if state.recording_stop_hotkey {
                        state.recording_cycle_hotkey = false;
                    }
                });
            });

            ui.add_space(6.0);
            hairline(ui);
            ui.add_space(6.0);

            // Row 2: Cycle Monitored Mix
            ui.horizontal_wrapped(|ui| {
                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 1.0;
                    ui.label(RichText::new("Cycle Monitored Mix").size(13.0).strong().color(TEXT_PRIMARY));
                    ui.label(RichText::new("Switches your headphones to the next Output Mix in sequence.").size(11.5).color(TEXT_MUTED));
                });
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    let mut cyc_hk = ctrl.config.settings.toggle_monitor_mix_hotkey.clone();
                    let cyc_failed_vec = if cyc_failed && !cyc_hk.is_empty() {
                        vec![cyc_hk.clone()]
                    } else {
                        Vec::new()
                    };
                    if hotkey_recorder_row(ui, &mut cyc_hk, &mut state.recording_cycle_hotkey, &cyc_failed_vec) {
                        state.recording_stop_hotkey = false;
                        ctrl.config.settings.toggle_monitor_mix_hotkey = cyc_hk;
                        ctrl.rebuild_hotkey_map();
                        ctrl.mark_dirty();
                    }
                    if state.recording_cycle_hotkey {
                        state.recording_stop_hotkey = false;
                    }
                });
            });

            // Summary of all bound Channel / Mix / Sound Pad hotkeys (matched by hotkey ID so duplicates flag ONLY the failed binding!)
            let mut other_bindings: Vec<(String, String, bool)> = Vec::new();
            for ch in &ctrl.config.channels {
                if !ch.mute_hotkey.trim().is_empty() {
                    let conflict = ctrl.is_channel_hotkey_failed(ch.id);
                    other_bindings.push((format!("Mute {}", ch.name), ch.mute_hotkey.clone(), conflict));
                }
            }
            for m in &ctrl.config.mixes {
                if !m.mute_hotkey.trim().is_empty() {
                    let conflict = ctrl.is_mix_hotkey_failed(m.id);
                    other_bindings.push((format!("Mute {}", m.name), m.mute_hotkey.clone(), conflict));
                }
            }
            for p in &ctrl.config.sound_pads {
                if !p.hotkey.trim().is_empty() {
                    let conflict = ctrl.is_pad_hotkey_failed(p.id);
                    other_bindings.push((format!("Pad: {}", p.name), p.hotkey.clone(), conflict));
                }
            }

            if !other_bindings.is_empty() {
                ui.add_space(10.0);
                hairline(ui);
                ui.add_space(8.0);
                ui.label(RichText::new("ACTIVE CHANNEL, MIX & PAD SHORTCUTS").size(10.5).strong().color(TEXT_MUTED));
                ui.add_space(6.0);
                ui.horizontal_wrapped(|ui| {
                    ui.spacing_mut().item_spacing = vec2(8.0, 6.0);
                    for (lbl, key, conflict) in &other_bindings {
                        let brd = if *conflict { ACCENT_AMBER } else { BORDER_SUBTLE };
                        egui::Frame::new()
                            .fill(Color32::from_rgb(0x18, 0x18, 0x1B))
                            .stroke(Stroke::new(1.0_f32, brd))
                            .corner_radius(CornerRadius::same(7))
                            .inner_margin(vec2(9.0, 4.5))
                            .show(ui, |ui| {
                                ui.horizontal(|ui| {
                                    ui.label(RichText::new(lbl).size(11.5).color(TEXT_SECONDARY));
                                    badge_pill(
                                        ui,
                                        key,
                                        if *conflict { Color32::from_rgb(0x3B, 0x2B, 0x14) } else { ACCENT_TEAL_DIM },
                                        if *conflict { ACCENT_AMBER } else { ACCENT_TEAL },
                                    );
                                });
                            });
                    }
                });
            }
        },
    );

    ui.add_space(12.0);

    // VST3 Plugin Scanner Card
    let vst_badge = match &ctrl.scanned_vsts {
        Some(list) => format!("{} PLUGINS FOUND", list.len()),
        None => "READY TO SCAN".to_string(),
    };
    section_card(
        ui,
        Icon::Sparkles,
        "VST3 Plugin Paths",
        "Standard C:\\Program Files\\Common Files\\VST3 is always scanned automatically",
        Some(&vst_badge),
        |ui| {
            ui.label(RichText::new("EXTRA VST3 DIRECTORIES (SEMICOLON-SEPARATED)").size(10.5).strong().color(TEXT_MUTED));
            ui.add_space(6.0);
            ui.horizontal_wrapped(|ui| {
                let edit_w = (ui.available_width() - 150.0).clamp(240.0, 640.0);
                if ui
                    .add(
                        egui::TextEdit::singleline(&mut ctrl.config.settings.extra_vst3_dirs)
                            .desired_width(edit_w)
                            .margin(vec2(10.0, 6.0))
                            .hint_text(r"D:\Audio\VST3; C:\Plugins\VST3"),
                    )
                    .changed()
                {
                    ctrl.mark_dirty();
                }

                if action_pill_btn(ui, Icon::Search, "Rescan VST3", BG_ELEVATED, ACCENT_TEAL.linear_multiply(0.55), ACCENT_TEAL, 30.0)
                    .on_hover_text("Scan standard and custom directories for VST3 plugins")
                    .clicked()
                {
                    ctrl.start_vst3_scan(true);
                    state.status_banner = "Scanning VST3 plugin directories...".into();
                    state.status_is_error = false;
                }
            });
        },
    );
}

// =========================================================================
// TAB 5: BACKUP & ABOUT
// =========================================================================
fn render_backup_info_tab(ui: &mut Ui, ctrl: &mut AudioController, state: &mut SettingsViewState) {
    let export_card = |ui: &mut Ui, ctrl: &mut AudioController, state: &mut SettingsViewState| {
        section_card(
            ui,
            Icon::FolderAudio,
            "Export Profile Backup",
            "Save all channels, mixes, 8-band EQ, DF3 settings, VST3 states, and soundboard pads to a portable JSON file.",
            None,
            |ui| {
                ui.add_space(4.0);
                if action_pill_btn(
                    ui,
                    Icon::FolderAudio,
                    "Export Profile (.json)...",
                    ACCENT_TEAL,
                    ACCENT_TEAL,
                    Color32::from_rgb(0x0D, 0x16, 0x14),
                    34.0,
                )
                .clicked()
                {
                    ctrl.snapshot_vst3_states();
                    if let Some(p) = win32::save_file_dialog(
                        "Export Mixer Profile",
                        "JSON Profile (*.json)",
                        "*.json",
                        "bss-profile.json",
                    ) {
                        match export_profile(&ctrl.config, &p) {
                            Ok(()) => {
                                state.status_banner = format!("Exported profile to {}", p.display());
                                state.status_is_error = false;
                            }
                            Err(e) => {
                                state.status_banner = format!("Export failed: {}", e);
                                state.status_is_error = true;
                            }
                        }
                    }
                }
            },
        );
    };

    let import_card = |ui: &mut Ui, ctrl: &mut AudioController, state: &mut SettingsViewState| {
        section_card(
            ui,
            Icon::PopOut,
            "Import Profile Backup",
            "Restore a previously exported .json profile and re-sync the live audio engine, hotkeys, and virtual devices.",
            None,
            |ui| {
                ui.add_space(4.0);
                if action_pill_btn(
                    ui,
                    Icon::FolderAudio,
                    "Import Profile (.json)...",
                    BG_ELEVATED,
                    BORDER_SUBTLE,
                    TEXT_PRIMARY,
                    34.0,
                )
                .clicked()
                {
                    if let Some(p) = win32::open_file_dialog("Import Mixer Profile", "JSON Profile (*.json)", "*.json") {
                        match import_profile(&p) {
                            Ok(new_cfg) => {
                                ctrl.import_profile_config(new_cfg);
                                ctrl.save_now();
                                state.status_banner = format!("Imported profile from {}", p.display());
                                state.status_is_error = false;
                            }
                            Err(e) => {
                                state.status_banner = format!("Import failed: {}", e);
                                state.status_is_error = true;
                            }
                        }
                    }
                }
            },
        );
    };

    if ui.available_width() >= 720.0 {
        ui.columns(2, |cols| {
            export_card(&mut cols[0], ctrl, state);
            import_card(&mut cols[1], ctrl, state);
        });
    } else {
        export_card(ui, ctrl, state);
        ui.add_space(10.0);
        import_card(ui, ctrl, state);
    }

    ui.add_space(12.0);

    // About & Diagnostics Card
    egui::Frame::new()
        .fill(BG_CARD)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .corner_radius(CornerRadius::same(11))
        .inner_margin(16.0)
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.horizontal_wrapped(|ui| {
                let (br, _) = ui.allocate_exact_size(vec2(44.0, 44.0), Sense::hover());
                if ui.is_rect_visible(br) {
                    ui.painter().rect_filled(br, CornerRadius::same(11), ACCENT_TEAL_DIM);
                    ui.painter().rect_stroke(br, CornerRadius::same(11), Stroke::new(1.0_f32, ACCENT_TEAL.linear_multiply(0.5)), StrokeKind::Inside);
                    draw_icon(ui.painter(), Icon::BrandWave, br.center(), 24.0, ACCENT_TEAL);
                }
                ui.add_space(6.0);

                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 2.0;
                    ui.horizontal(|ui| {
                        ui.label(RichText::new("Bettter Sound System").size(15.0).strong().color(TEXT_PRIMARY));
                        badge_pill(ui, "v2.0.24", ACCENT_TEAL_DIM, ACCENT_TEAL);
                    });
                    ui.label(
                        RichText::new("Native Rust + C++20 AVX2 Audio Mixer  •  DeepFilterNet 3 AI  •  WHQL Virtual USB Audio")
                            .size(12.0)
                            .color(TEXT_MUTED),
                    );
                });

                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if action_pill_btn(ui, Icon::FolderAudio, "Open Config Folder", BG_ELEVATED, BORDER_SUBTLE, TEXT_PRIMARY, 30.0)
                        .on_hover_text("Open %APPDATA%\\BettterSoundSystem in File Explorer")
                        .clicked()
                    {
                        let dir = config_dir();
                        let _ = std::process::Command::new("explorer.exe").arg(dir).spawn();
                    }
                });
            });
        });
}

// =========================================================================
// REUSABLE STUDIO SETTINGS PRIMITIVES
// =========================================================================
fn section_card(
    ui: &mut Ui,
    icon: Icon,
    title: &str,
    subtitle: &str,
    badge: Option<&str>,
    body: impl FnOnce(&mut Ui),
) {
    egui::Frame::new()
        .fill(BG_CARD)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .corner_radius(CornerRadius::same(11))
        .inner_margin(16.0)
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.horizontal(|ui| {
                let (ir, _) = ui.allocate_exact_size(vec2(30.0, 30.0), Sense::hover());
                if ui.is_rect_visible(ir) {
                    ui.painter().rect_filled(ir, CornerRadius::same(8), Color32::from_rgb(0x28, 0x28, 0x2D));
                    draw_icon(ui.painter(), icon, ir.center(), 16.0, ACCENT_TEAL);
                }
                ui.add_space(4.0);
                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 1.0;
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(title).size(14.5).strong().color(TEXT_PRIMARY));
                        if let Some(b) = badge {
                            let is_warn = b.contains("CONFLICT");
                            badge_pill(
                                ui,
                                b,
                                if is_warn { Color32::from_rgb(0x3B, 0x2B, 0x14) } else { ACCENT_TEAL_DIM },
                                if is_warn { ACCENT_AMBER } else { ACCENT_TEAL },
                            );
                        }
                    });
                    ui.label(RichText::new(subtitle).size(11.5).color(TEXT_MUTED));
                });
            });

            ui.add_space(8.0);
            hairline(ui);
            ui.add_space(4.0);
            body(ui);
        });
}

fn toggle_setting_row(ui: &mut Ui, title: &str, desc: &str, val: &mut bool) -> bool {
    let mut changed = false;
    let avail_w = ui.available_width();
    let row_h = 40.0;
    let (row_rect, _) = ui.allocate_exact_size(vec2(avail_w, row_h), Sense::hover());
    let text_rect = Rect::from_min_max(row_rect.min, pos2((row_rect.right() - 52.0).max(row_rect.left() + 80.0), row_rect.max.y));
    let mut tui = ui.new_child(egui::UiBuilder::new().max_rect(text_rect).layout(Layout::top_down(Align::LEFT)));
    tui.spacing_mut().item_spacing.y = 2.0;
    tui.add_space(3.0);
    tui.add(egui::Label::new(RichText::new(title).size(13.0).strong().color(TEXT_PRIMARY)).truncate());
    tui.add(egui::Label::new(RichText::new(desc).size(11.5).color(TEXT_MUTED)).truncate());

    let sw_rect = Rect::from_min_max(pos2(row_rect.right() - 40.0, row_rect.top()), row_rect.max);
    let mut sui = ui.new_child(egui::UiBuilder::new().max_rect(sw_rect).layout(Layout::right_to_left(Align::Center)));
    if toggle_switch(&mut sui, val).changed() {
        changed = true;
    }
    ui.add_space(4.0);
    changed
}

fn hairline(ui: &mut Ui) {
    let (r, _) = ui.allocate_exact_size(vec2(ui.available_width(), 1.0), Sense::hover());
    if ui.is_rect_visible(r) {
        ui.painter().line_segment(
            [pos2(r.left(), r.center().y), pos2(r.right(), r.center().y)],
            Stroke::new(1.0_f32, Color32::from_rgb(0x2B, 0x2B, 0x30)),
        );
    }
    ui.add_space(6.0);
}

fn badge_pill(ui: &mut Ui, text: &str, bg: Color32, fg: Color32) {
    egui::Frame::new()
        .fill(bg)
        .corner_radius(CornerRadius::same(8))
        .inner_margin(vec2(7.0, 1.5))
        .show(ui, |ui| {
            ui.label(RichText::new(text).size(9.5).strong().color(fg));
        });
}

fn tab_pill_btn(
    ui: &mut Ui,
    icon: Icon,
    label: &str,
    count_badge: Option<&str>,
    warn_dot: bool,
    active: bool,
) -> egui::Response {
    let font = egui::FontId::proportional(13.0);
    let gal = ui.painter().layout_no_wrap(label.to_string(), font, Color32::PLACEHOLDER);
    let badge_w = count_badge.map(|b| b.len() as f32 * 6.5 + 14.0).unwrap_or(0.0);
    let warn_w = if warn_dot { 12.0 } else { 0.0 };
    let w = 12.0 + 16.0 + 7.0 + gal.size().x + badge_w + warn_w + 12.0;

    let (rect, resp) = ui.allocate_exact_size(vec2(w, 34.0), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let bg = if active {
            Color32::from_rgb(0x19, 0x30, 0x2A)
        } else if resp.hovered() {
            BG_CARD
        } else {
            Color32::TRANSPARENT
        };
        let brd = if active {
            ACCENT_TEAL.linear_multiply(0.65)
        } else {
            Color32::TRANSPARENT
        };
        p.rect_filled(rect, CornerRadius::same(8), bg);
        if active {
            p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0_f32, brd), StrokeKind::Inside);
        }

        let cy = rect.center().y;
        let icon_col = if active { ACCENT_TEAL } else if resp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
        let text_col = if active { Color32::WHITE } else if resp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
        draw_icon(p, icon, pos2(rect.left() + 19.0, cy), 15.5, icon_col);
        p.galley(pos2(rect.left() + 34.0, cy - gal.size().y * 0.5), gal.clone(), text_col);

        let mut rx = rect.left() + 34.0 + gal.size().x + 6.0;
        if let Some(b) = count_badge {
            let bgal = p.layout_no_wrap(b.to_string(), egui::FontId::proportional(10.0), if active { ACCENT_TEAL } else { TEXT_MUTED });
            let bw = bgal.size().x + 10.0;
            let brect = Rect::from_min_size(pos2(rx, cy - 8.5), vec2(bw, 17.0));
            p.rect_filled(brect, CornerRadius::same(8), if active { ACCENT_TEAL.linear_multiply(0.22) } else { BG_ELEVATED });
            p.galley(pos2(brect.left() + 5.0, cy - bgal.size().y * 0.5), bgal, if active { ACCENT_TEAL } else { TEXT_MUTED });
            rx += bw + 5.0;
        }
        if warn_dot {
            p.circle_filled(pos2(rx + 4.0, cy), 3.5, ACCENT_AMBER);
        }
    }
    resp
}

fn kpi_tile(ui: &mut Ui, label: &str, value: &str, sub: &str, accent: Color32) {
    egui::Frame::new()
        .fill(BG_CARD)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .corner_radius(CornerRadius::same(10))
        .inner_margin(vec2(14.0, 12.0))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.horizontal(|ui| {
                let (dr, _) = ui.allocate_exact_size(vec2(7.0, 7.0), Sense::hover());
                ui.painter().circle_filled(dr.center(), 3.2, accent);
                ui.label(RichText::new(label).size(10.0).strong().color(TEXT_MUTED));
            });
            ui.add_space(4.0);
            ui.label(RichText::new(value).size(22.0).strong().color(TEXT_PRIMARY));
            ui.add_space(2.0);
            ui.add(egui::Label::new(RichText::new(sub).size(11.0).color(TEXT_MUTED)).truncate());
        });
}

fn option_tile_btn(ui: &mut Ui, title: &str, sub: &str, selected: bool, min_w: f32) -> egui::Response {
    let font_t = egui::FontId::proportional(13.0);
    let font_s = egui::FontId::proportional(10.5);
    let gt = ui.painter().layout_no_wrap(title.to_string(), font_t, Color32::PLACEHOLDER);
    let gs = ui.painter().layout_no_wrap(sub.to_string(), font_s, Color32::PLACEHOLDER);
    let w = gt.size().x.max(gs.size().x).max(min_w - 24.0) + 26.0;

    let (rect, resp) = ui.allocate_exact_size(vec2(w, 50.0), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let bg = if selected {
            Color32::from_rgb(0x16, 0x2C, 0x26)
        } else if resp.hovered() {
            BG_CARD_HOVER
        } else {
            Color32::from_rgb(0x18, 0x18, 0x1B)
        };
        let brd = if selected {
            ACCENT_TEAL
        } else if resp.hovered() {
            Color32::from_rgb(0x42, 0x42, 0x4A)
        } else {
            BORDER_SUBTLE
        };
        p.rect_filled(rect, CornerRadius::same(8), bg);
        p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(if selected { 1.3_f32 } else { 1.0_f32 }, brd), StrokeKind::Inside);

        let x = rect.left() + 13.0;
        p.galley(pos2(x, rect.center().y - 13.0), gt, if selected { ACCENT_TEAL } else { TEXT_PRIMARY });
        p.galley(pos2(x, rect.center().y + 3.0), gs, if selected { TEXT_SECONDARY } else { TEXT_MUTED });
    }
    resp
}

fn endpoint_row_card(ui: &mut Ui, icon: Icon, tint: Color32, name: &str, subtitle: &str, online: bool) {
    egui::Frame::new()
        .fill(Color32::from_rgb(0x18, 0x18, 0x1B))
        .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x27, 0x27, 0x2D)))
        .corner_radius(CornerRadius::same(8))
        .inner_margin(vec2(10.0, 7.0))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.horizontal(|ui| {
                let (ir, _) = ui.allocate_exact_size(vec2(28.0, 28.0), Sense::hover());
                if ui.is_rect_visible(ir) {
                    ui.painter().rect_filled(ir, CornerRadius::same(7), tint.linear_multiply(0.24));
                    draw_icon(ui.painter(), icon, ir.center(), 15.0, tint);
                }
                ui.add_space(4.0);
                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 1.0;
                    ui.add(egui::Label::new(RichText::new(name).size(12.5).strong().color(TEXT_PRIMARY)).truncate());
                    ui.label(RichText::new(subtitle).size(10.5).color(TEXT_MUTED));
                });
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    let (lbl, bg, fg) = if online {
                        ("Online", Color32::from_rgb(0x16, 0x2F, 0x27), ACCENT_TEAL)
                    } else {
                        ("Attaching...", Color32::from_rgb(0x36, 0x29, 0x16), ACCENT_AMBER)
                    };
                    badge_pill(ui, lbl, bg, fg);
                });
            });
        });
}

fn action_pill_btn(
    ui: &mut Ui,
    icon: Icon,
    label: &str,
    bg: Color32,
    border: Color32,
    fg: Color32,
    height: f32,
) -> egui::Response {
    let font = egui::FontId::proportional(12.5);
    let gal = ui.painter().layout_no_wrap(label.to_string(), font, fg);
    let w = (12.0 + 15.0 + 7.0 + gal.size().x + 13.0).max(92.0);
    let (rect, resp) = ui.allocate_exact_size(vec2(w, height), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let fill = if resp.hovered() { bg.gamma_multiply(1.15) } else { bg };
        p.rect_filled(rect, CornerRadius::same(8), fill);
        p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0_f32, border), StrokeKind::Inside);
        draw_icon(p, icon, pos2(rect.left() + 19.0, rect.center().y), 14.5, fg);
        p.galley(pos2(rect.left() + 33.0, rect.center().y - gal.size().y * 0.5), gal, fg);
    }
    resp
}
