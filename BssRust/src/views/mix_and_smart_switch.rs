use crate::controller::AudioController;
use crate::ffi;
use crate::icons::{draw_icon, Icon};
use crate::theme::*;
use egui::{pos2, vec2, Align, Color32, CornerRadius, Layout, Rect, RichText, ScrollArea, Sense, Stroke, StrokeKind, Ui};

pub struct MixEditorState {
    pub mix_id: i32,
    pub recording_hotkey: bool,
    pub device_search: String,
    pub show_legacy_cables: bool,
}

impl MixEditorState {
    pub fn new(mix_id: i32) -> Self {
        Self {
            mix_id,
            recording_hotkey: false,
            device_search: String::new(),
            show_legacy_cables: false,
        }
    }
}

const MIX_ICONS: &[(&str, &str, Icon)] = &[
    ("Headphones", "Headphones", Icon::Headphones),
    ("Broadcast", "Broadcast", Icon::Broadcast),
    ("Stream", "Stream", Icon::Stream),
    ("Mic", "Mic", Icon::Mic),
    ("System", "System", Icon::System),
];

pub fn render_mix_editor_modal(
    ctx: &egui::Context,
    ctrl: &mut AudioController,
    state: &mut MixEditorState,
    open: &mut bool,
) {
    let mix_id = state.mix_id;
    let Some(idx) = ctrl.config.mixes.iter().position(|m| m.id == mix_id) else {
        *open = false;
        return;
    };

    let mut sync_mix = false;
    let mut delete_mix = false;
    let mut close_clicked = false;
    let can_delete = ctrl.config.mixes.len() > 1;
    let is_personal = mix_id == 1 || ctrl.config.mixes[idx].name.to_ascii_lowercase().contains("personal");
    let smooth_level = ctrl.mix_smooth_levels.get(&mix_id).copied().unwrap_or(0.0);
    let max_vol = if ctrl.config.settings.allow_volume_boost { 1.5 } else { 1.0 };

    // Live keyboard capture when recording mute hotkey
    if state.recording_hotkey {
        let mut captured: Option<String> = None;
        let mut cancelled = false;
        ctx.input(|i| {
            for ev in &i.events {
                if let egui::Event::Key { key, pressed: true, modifiers, .. } = ev {
                    if *key == egui::Key::Escape {
                        cancelled = true;
                        break;
                    }
                    let mut parts = Vec::new();
                    if modifiers.ctrl { parts.push("Ctrl".to_string()); }
                    if modifiers.alt { parts.push("Alt".to_string()); }
                    if modifiers.shift { parts.push("Shift".to_string()); }
                    parts.push(format!("{:?}", key));
                    captured = Some(parts.join("+"));
                }
            }
        });
        if cancelled {
            state.recording_hotkey = false;
        } else if let Some(combo) = captured {
            ctrl.config.mixes[idx].mute_hotkey = combo;
            state.recording_hotkey = false;
            ctrl.rebuild_hotkey_map();
            ctrl.mark_dirty();
        }
    }

    egui::Window::new("Configure Output Mix")
        .id(egui::Id::new("bss_mix_editor_modal"))
        .collapsible(false)
        .resizable(false)
        .fixed_size(vec2(660.0, 650.0))
        .anchor(egui::Align2::CENTER_CENTER, vec2(0.0, 0.0))
        .open(open)
        .show(ctx, |ui| {
            // === SECTION 1: Mix Identity & Visual Icon Picker ===
            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0, BORDER_SUBTLE))
                .corner_radius(CornerRadius::same(11))
                .inner_margin(14.0)
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        // Live Rounded Mix Icon Medallion
                        let cur_icon = Icon::from_kind(&ctrl.config.mixes[idx].icon_kind);
                        let is_muted = ctrl.config.mixes[idx].muted;
                        let is_usb = ctrl.config.mixes[idx].use_usb_virtual_mic;
                        let (med_rect, _) = ui.allocate_exact_size(vec2(62.0, 62.0), Sense::hover());
                        if ui.is_rect_visible(med_rect) {
                            let p = ui.painter();
                            let bg = if is_muted {
                                Color32::from_rgb(0x2E, 0x1A, 0x1D)
                            } else if is_usb {
                                Color32::from_rgb(0x16, 0x2C, 0x26)
                            } else {
                                Color32::from_rgb(0x20, 0x22, 0x28)
                            };
                            let brd = if is_muted {
                                ACCENT_RED.linear_multiply(0.7)
                            } else if smooth_level > 0.04 {
                                ACCENT_TEAL
                            } else if is_usb {
                                ACCENT_TEAL.linear_multiply(0.45)
                            } else {
                                BORDER_SUBTLE
                            };
                            p.rect_filled(med_rect, CornerRadius::same(14), bg);
                            p.rect_stroke(med_rect, CornerRadius::same(14), Stroke::new(1.5, brd), StrokeKind::Inside);
                            let tint = if is_muted { ACCENT_RED } else if is_usb { ACCENT_TEAL } else { TEXT_PRIMARY };
                            draw_icon(p, cur_icon, med_rect.center(), 30.0, tint);
                        }

                        ui.add_space(10.0);

                        ui.vertical(|ui| {
                            ui.horizontal(|ui| {
                                ui.label(RichText::new("MIX NAME").size(10.5).strong().color(TEXT_MUTED));
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    let is_mon = ctrl.config.monitor_mix_id == mix_id;
                                    let btn_bg = if is_mon { Color32::from_rgb(0x17, 0x33, 0x2C) } else { BG_ELEVATED };
                                    let btn_brd = if is_mon { ACCENT_TEAL } else { BORDER_SUBTLE };
                                    let btn_fg = if is_mon { ACCENT_TEAL } else { TEXT_SECONDARY };
                                    let lbl = if is_mon { "Listening Now" } else { "Listen to Mix" };
                                    if icon_pill_btn(ui, Icon::Headphones, lbl, btn_bg, btn_brd, btn_fg, 24.0).clicked() && !is_mon {
                                        ctrl.config.monitor_mix_id = mix_id;
                                        ctrl.sync_monitor_to_engine();
                                        ctrl.mark_dirty();
                                    }
                                });
                            });
                            ui.add_space(4.0);

                            let mut name = ctrl.config.mixes[idx].name.clone();
                            let name_resp = ui.add(
                                egui::TextEdit::singleline(&mut name)
                                    .font(egui::FontId::proportional(14.5))
                                    .desired_width(ui.available_width())
                                    .margin(vec2(10.0, 6.0)),
                            );
                            if name_resp.changed() {
                                ctrl.config.mixes[idx].name = if name.trim().is_empty() { "Mix".into() } else { name };
                                sync_mix = true;
                            }

                            ui.add_space(8.0);

                            // Crisp 5-Icon Visual Picker Strip
                            ui.horizontal(|ui| {
                                ui.label(RichText::new("Icon").size(11.5).color(TEXT_SECONDARY));
                                ui.add_space(4.0);
                                let cur_kind = ctrl.config.mixes[idx].icon_kind.clone();
                                for &(key, tooltip, ic) in MIX_ICONS {
                                    let selected = cur_kind.eq_ignore_ascii_case(key);
                                    let (ir, iresp) = ui.allocate_exact_size(vec2(34.0, 28.0), Sense::click());
                                    if ui.is_rect_visible(ir) {
                                        let bg = if selected {
                                            Color32::from_rgb(0x19, 0x36, 0x2E)
                                        } else if iresp.hovered() {
                                            BG_ELEVATED
                                        } else {
                                            Color32::from_rgb(0x18, 0x18, 0x1B)
                                        };
                                        let brd = if selected { ACCENT_TEAL } else { BORDER_SUBTLE };
                                        ui.painter().rect_filled(ir, CornerRadius::same(7), bg);
                                        ui.painter().rect_stroke(ir, CornerRadius::same(7), Stroke::new(1.0, brd), StrokeKind::Inside);
                                        draw_icon(ui.painter(), ic, ir.center(), 16.0, if selected { ACCENT_TEAL } else { TEXT_PRIMARY });
                                    }
                                    if iresp.on_hover_text(tooltip).clicked() {
                                        ctrl.config.mixes[idx].icon_kind = key.to_string();
                                        ctrl.mark_dirty();
                                    }
                                }
                            });
                        });
                    });

                    ui.add_space(10.0);

                    // Master Volume + Live Mix Meter Strip
                    egui::Frame::new()
                        .fill(Color32::from_rgb(0x16, 0x16, 0x19))
                        .stroke(Stroke::new(1.0, Color32::from_rgb(0x27, 0x27, 0x2C)))
                        .corner_radius(CornerRadius::same(8))
                        .inner_margin(vec2(10.0, 6.0))
                        .show(ui, |ui| {
                            ui.horizontal(|ui| {
                                let muted = ctrl.config.mixes[idx].muted;
                                let (mrect, mresp) = ui.allocate_exact_size(vec2(28.0, 26.0), Sense::click());
                                if ui.is_rect_visible(mrect) {
                                    let bg = if muted {
                                        Color32::from_rgb(0x3D, 0x1B, 0x1E)
                                    } else if mresp.hovered() {
                                        BG_ELEVATED
                                    } else {
                                        Color32::TRANSPARENT
                                    };
                                    ui.painter().rect_filled(mrect, CornerRadius::same(6), bg);
                                    if muted {
                                        ui.painter().rect_stroke(mrect, CornerRadius::same(6), Stroke::new(1.0, ACCENT_RED.linear_multiply(0.6)), StrokeKind::Inside);
                                    }
                                    draw_icon(
                                        ui.painter(),
                                        if muted { Icon::SpeakerMuted } else { Icon::SpeakerOn },
                                        mrect.center(),
                                        16.0,
                                        if muted { ACCENT_RED } else { TEXT_PRIMARY },
                                    );
                                }
                                if mresp.on_hover_text(if muted { "Unmute Mix" } else { "Mute Mix" }).clicked() {
                                    ctrl.config.mixes[idx].muted = !muted;
                                    sync_mix = true;
                                }

                                ui.label(RichText::new("Master Output").size(12.0).color(TEXT_SECONDARY));
                                ui.add_space(4.0);

                                let slider_w = (ui.available_width() - 50.0).max(160.0);
                                let mut vol = ctrl.config.mixes[idx].master_volume;
                                if meter_slider_sized(ui, &mut vol, max_vol, smooth_level, ctrl.config.mixes[idx].muted, slider_w, 9.0, 7.0) {
                                    ctrl.config.mixes[idx].master_volume = vol;
                                    sync_mix = true;
                                }
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    ui.label(
                                        RichText::new(format!("{:.0}%", ctrl.config.mixes[idx].master_volume * 100.0))
                                            .size(12.0)
                                            .strong()
                                            .color(if ctrl.config.mixes[idx].muted { ACCENT_RED } else { ACCENT_TEAL }),
                                    );
                                });
                            });
                        });
                });

            ui.add_space(10.0);

            // === SECTION 2: Hero Direct BSS Virtual USB Microphone Card ===
            let use_usb = ctrl.config.mixes[idx].use_usb_virtual_mic;
            let ep = if use_usb && ctrl.usb_mic_driver_available {
                ffi::usb_mic_get_endpoint(mix_id)
            } else {
                String::new()
            };
            let usb_active = use_usb && ctrl.usb_mic_driver_available && !ep.is_empty();

            egui::Frame::new()
                .fill(if use_usb { Color32::from_rgb(0x14, 0x24, 0x20) } else { BG_CARD })
                .stroke(Stroke::new(1.0, if use_usb { ACCENT_TEAL.linear_multiply(0.55) } else { BORDER_SUBTLE }))
                .corner_radius(CornerRadius::same(11))
                .inner_margin(12.0)
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        let (ir, _) = ui.allocate_exact_size(vec2(32.0, 32.0), Sense::hover());
                        if ui.is_rect_visible(ir) {
                            ui.painter().rect_filled(
                                ir,
                                CornerRadius::same(8),
                                if use_usb { Color32::from_rgb(0x19, 0x3A, 0x31) } else { Color32::from_rgb(0x22, 0x22, 0x26) },
                            );
                            draw_icon(ui.painter(), Icon::Mic, ir.center(), 17.0, if use_usb { ACCENT_TEAL } else { TEXT_SECONDARY });
                        }
                        ui.add_space(4.0);

                        ui.vertical(|ui| {
                            ui.horizontal(|ui| {
                                ui.label(
                                    RichText::new("Direct BSS Virtual Microphone")
                                        .size(13.5)
                                        .strong()
                                        .color(if use_usb { ACCENT_TEAL } else { TEXT_PRIMARY }),
                                );
                                let (badge_txt, badge_bg, badge_fg) = if !ctrl.usb_mic_driver_available {
                                    ("DRIVER MISSING", Color32::from_rgb(0x36, 0x27, 0x16), ACCENT_AMBER)
                                } else if usb_active {
                                    ("ACTIVE · 48 kHz STEREO", Color32::from_rgb(0x17, 0x3A, 0x2F), ACCENT_TEAL)
                                } else if use_usb {
                                    ("ATTACHING...", Color32::from_rgb(0x36, 0x2C, 0x16), ACCENT_AMBER)
                                } else {
                                    ("OFF", Color32::from_rgb(0x26, 0x26, 0x2B), TEXT_MUTED)
                                };
                                egui::Frame::new()
                                    .fill(badge_bg)
                                    .corner_radius(CornerRadius::same(8))
                                    .inner_margin(vec2(7.0, 1.5))
                                    .show(ui, |ui| {
                                        ui.label(RichText::new(badge_txt).size(9.5).strong().color(badge_fg));
                                    });
                            });
                            if !ctrl.usb_mic_driver_available {
                                ui.horizontal(|ui| {
                                    ui.label(RichText::new("Bundled WHQL Virtual Audio Driver is required for Discord / OBS virtual microphones.").size(11.0).color(ACCENT_AMBER));
                                });
                            } else if !use_usb {
                                ui.label(
                                    RichText::new(if is_personal {
                                        "Personal Mix normally routes directly to your physical headphones or speakers below."
                                    } else {
                                        "Expose this mix as a native Windows Virtual Microphone (scales cleanly to 16+ simultaneous mics)."
                                    })
                                    .size(11.5)
                                    .color(TEXT_MUTED),
                                );
                            }
                        });

                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if !ctrl.usb_mic_driver_available {
                                let lbl = if ctrl.driver_installing { "Installing..." } else { "Install Driver" };
                                if ui
                                    .add_enabled(
                                        !ctrl.driver_installing,
                                        egui::Button::new(RichText::new(lbl).size(11.5).strong().color(Color32::from_rgb(0x12, 0x12, 0x12)))
                                            .fill(ACCENT_AMBER)
                                            .corner_radius(CornerRadius::same(7)),
                                    )
                                    .clicked()
                                {
                                    ctrl.start_driver_install();
                                }
                            } else {
                                let mut val = ctrl.config.mixes[idx].use_usb_virtual_mic;
                                if toggle_switch(ui, &mut val).changed() {
                                    ctrl.config.mixes[idx].use_usb_virtual_mic = val;
                                    if val {
                                        let cable_ids: Vec<String> = ctrl.virtual_pairs.iter().map(|p| p.render_id.to_ascii_lowercase()).collect();
                                        let removed: Vec<String> = ctrl.config.mixes[idx]
                                            .output_device_ids
                                            .iter()
                                            .filter(|id| cable_ids.contains(&id.to_ascii_lowercase()))
                                            .cloned()
                                            .collect();
                                        ctrl.config.mixes[idx].output_device_ids.retain(|id| !cable_ids.contains(&id.to_ascii_lowercase()));
                                        for rid in removed {
                                            ctrl.unbrand_legacy_cable(&rid);
                                        }
                                    }
                                    sync_mix = true;
                                }
                            }
                        });
                    });

                    if use_usb && ctrl.usb_mic_driver_available {
                        ui.add_space(8.0);
                        let mix_name_now = ctrl.config.mixes[idx].name.clone();
                        egui::Frame::new()
                            .fill(Color32::from_rgb(0x10, 0x1A, 0x18))
                            .stroke(Stroke::new(1.0, ACCENT_TEAL.linear_multiply(0.28)))
                            .corner_radius(CornerRadius::same(7))
                            .inner_margin(vec2(10.0, 6.0))
                            .show(ui, |ui| {
                                ui.horizontal(|ui| {
                                    let (br, _) = ui.allocate_exact_size(vec2(16.0, 16.0), Sense::hover());
                                    draw_icon(ui.painter(), Icon::Broadcast, br.center(), 14.0, ACCENT_TEAL);
                                    ui.label(RichText::new("Discord / OBS Input (Mic):").size(11.5).color(TEXT_MUTED));
                                    ui.label(
                                        RichText::new(format!("{} (BSS Virtual Audio)", mix_name_now))
                                            .size(12.0)
                                            .strong()
                                            .color(TEXT_PRIMARY),
                                    );
                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                        ui.label(RichText::new("Capture-Only").size(10.5).color(ACCENT_TEAL));
                                    });
                                });
                                ui.add_space(3.0);
                                ui.label(
                                    RichText::new("Discord Output Device: Pick Discord (BSS Virtual Audio) — or leave on Headphones (both work!).")
                                        .size(11.0)
                                        .color(TEXT_MUTED),
                                );
                            });
                    }
                });

            ui.add_space(10.0);

            // === SECTION 3: Physical Speakers & Output Device Routing ===
            let renders: Vec<_> = ctrl
                .devices
                .iter()
                .filter(|d| !d.is_capture && !crate::controller::is_bss_virtual_device(d))
                .cloned()
                .collect();
            let mut outs = ctrl.config.mixes[idx].output_device_ids.clone();
            let selected_count = renders.iter().filter(|d| outs.iter().any(|id| id.eq_ignore_ascii_case(&d.id))).count();
            let legacy_count = renders.iter().filter(|d| d.is_virtual).count();

            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0, BORDER_SUBTLE))
                .corner_radius(CornerRadius::same(11))
                .inner_margin(12.0)
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        ui.label(RichText::new("PHYSICAL OUTPUT DEVICES").size(11.0).strong().color(TEXT_SECONDARY));
                        egui::Frame::new()
                            .fill(if selected_count > 0 { Color32::from_rgb(0x18, 0x2F, 0x28) } else { Color32::from_rgb(0x23, 0x23, 0x27) })
                            .corner_radius(CornerRadius::same(8))
                            .inner_margin(vec2(7.0, 1.5))
                            .show(ui, |ui| {
                                ui.label(
                                    RichText::new(if selected_count == 0 {
                                        "None".to_string()
                                    } else {
                                        format!("{} routed", selected_count)
                                    })
                                    .size(10.0)
                                    .strong()
                                    .color(if selected_count > 0 { ACCENT_TEAL } else { TEXT_MUTED }),
                                );
                            });

                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if legacy_count > 0 {
                                let chip_bg = if state.show_legacy_cables { Color32::from_rgb(0x1B, 0x2E, 0x29) } else { BG_ELEVATED };
                                let chip_fg = if state.show_legacy_cables { ACCENT_TEAL } else { TEXT_MUTED };
                                if ui
                                    .add(
                                        egui::Button::new(RichText::new(format!("Legacy Cables ({})", legacy_count)).size(10.5).color(chip_fg))
                                            .fill(chip_bg)
                                            .stroke(Stroke::new(1.0, if state.show_legacy_cables { ACCENT_TEAL.linear_multiply(0.5) } else { BORDER_SUBTLE }))
                                            .corner_radius(CornerRadius::same(6)),
                                    )
                                    .clicked()
                                {
                                    state.show_legacy_cables = !state.show_legacy_cables;
                                }
                            }
                            ui.add(
                                egui::TextEdit::singleline(&mut state.device_search)
                                    .desired_width(145.0)
                                    .hint_text("Filter outputs..."),
                            );
                        });
                    });

                    ui.add_space(8.0);

                    let q = state.device_search.trim().to_ascii_lowercase();
                    let mut visible_devices: Vec<_> = renders
                        .iter()
                        .filter(|d| {
                            let is_sel = outs.iter().any(|id| id.eq_ignore_ascii_case(&d.id));
                            let pass_virtual = !d.is_virtual || state.show_legacy_cables || is_sel;
                            let pass_search = q.is_empty() || d.name.to_ascii_lowercase().contains(&q);
                            pass_virtual && pass_search
                        })
                        .cloned()
                        .collect();
                    // Sort: Selected first, then Physical before Virtual, then Default, then Alphabetical
                    visible_devices.sort_by(|a, b| {
                        let sa = outs.iter().any(|id| id.eq_ignore_ascii_case(&a.id));
                        let sb = outs.iter().any(|id| id.eq_ignore_ascii_case(&b.id));
                        sb.cmp(&sa)
                            .then_with(|| a.is_virtual.cmp(&b.is_virtual))
                            .then_with(|| b.is_default.cmp(&a.is_default))
                            .then_with(|| a.name.to_ascii_lowercase().cmp(&b.name.to_ascii_lowercase()))
                    });

                    ScrollArea::vertical()
                        .id_salt("mix_editor_outputs_scroll")
                        .max_height(164.0)
                        .show(ui, |ui| {
                            if visible_devices.is_empty() {
                                ui.label(RichText::new("No matching output devices found.").size(12.0).color(TEXT_MUTED));
                            }
                            for d in &visible_devices {
                                let checked = outs.iter().any(|id| id.eq_ignore_ascii_case(&d.id));
                                let (row_rect, row_resp) = ui.allocate_exact_size(vec2(ui.available_width(), 36.0), Sense::click());
                                if ui.is_rect_visible(row_rect) {
                                    let p = ui.painter();
                                    let bg = if checked {
                                        Color32::from_rgb(0x17, 0x26, 0x22)
                                    } else if row_resp.hovered() {
                                        Color32::from_rgb(0x22, 0x22, 0x26)
                                    } else {
                                        Color32::from_rgb(0x18, 0x18, 0x1B)
                                    };
                                    let brd = if checked {
                                        ACCENT_TEAL.linear_multiply(0.55)
                                    } else if row_resp.hovered() {
                                        Color32::from_rgb(0x36, 0x36, 0x3D)
                                    } else {
                                        Color32::from_rgb(0x26, 0x26, 0x2B)
                                    };
                                    p.rect_filled(row_rect, CornerRadius::same(7), bg);
                                    p.rect_stroke(row_rect, CornerRadius::same(7), Stroke::new(1.0, brd), StrokeKind::Inside);

                                    // Left mint-teal indicator bar when routed
                                    if checked {
                                        p.rect_filled(
                                            Rect::from_min_size(pos2(row_rect.left() + 1.5, row_rect.top() + 7.0), vec2(3.0, row_rect.height() - 14.0)),
                                            CornerRadius::same(2),
                                            ACCENT_TEAL,
                                        );
                                    }

                                    // Custom circular toggle check indicator
                                    let chk_c = pos2(row_rect.left() + 20.0, row_rect.center().y);
                                    if checked {
                                        p.circle_filled(chk_c, 7.5, ACCENT_TEAL);
                                        // Crisp vector checkmark
                                        p.line_segment(
                                            [pos2(chk_c.x - 3.2, chk_c.y + 0.2), pos2(chk_c.x - 0.8, chk_c.y + 2.8)],
                                            Stroke::new(1.8, Color32::from_rgb(0x0D, 0x14, 0x12)),
                                        );
                                        p.line_segment(
                                            [pos2(chk_c.x - 0.8, chk_c.y + 2.8), pos2(chk_c.x + 3.6, chk_c.y - 2.6)],
                                            Stroke::new(1.8, Color32::from_rgb(0x0D, 0x14, 0x12)),
                                        );
                                    } else {
                                        p.circle_stroke(chk_c, 7.5, Stroke::new(1.3, Color32::from_rgb(0x52, 0x52, 0x5C)));
                                    }

                                    // Device icon
                                    let dev_icon = if d.is_virtual {
                                        Icon::Broadcast
                                    } else if d.name.to_ascii_lowercase().contains("headphone") || d.name.to_ascii_lowercase().contains("headset") {
                                        Icon::Headphones
                                    } else {
                                        Icon::SpeakerOn
                                    };
                                    draw_icon(
                                        p,
                                        dev_icon,
                                        pos2(row_rect.left() + 42.0, row_rect.center().y),
                                        15.0,
                                        if checked { ACCENT_TEAL } else { TEXT_SECONDARY },
                                    );

                                    // Right-aligned metadata pills
                                    let mut right_x = row_rect.right() - 10.0;
                                    if d.sample_rate > 0 {
                                        let fmt_txt = format!("{:.0} kHz · {}ch", d.sample_rate as f32 / 1000.0, d.channels.max(2));
                                        let gal = p.layout_no_wrap(fmt_txt, egui::FontId::proportional(10.0), TEXT_MUTED);
                                        let bw = gal.rect.width() + 12.0;
                                        let brect = Rect::from_min_size(pos2(right_x - bw, row_rect.center().y - 9.0), vec2(bw, 18.0));
                                        p.rect_filled(brect, CornerRadius::same(5), Color32::from_rgb(0x22, 0x22, 0x27));
                                        p.galley(pos2(brect.left() + 6.0, brect.center().y - gal.rect.height() * 0.5), gal, TEXT_MUTED);
                                        right_x -= bw + 6.0;
                                    }
                                    if d.is_virtual {
                                        let gal = p.layout_no_wrap("Legacy Cable".into(), egui::FontId::proportional(10.0), ACCENT_AMBER);
                                        let bw = gal.rect.width() + 12.0;
                                        let brect = Rect::from_min_size(pos2(right_x - bw, row_rect.center().y - 9.0), vec2(bw, 18.0));
                                        p.rect_filled(brect, CornerRadius::same(5), Color32::from_rgb(0x32, 0x26, 0x16));
                                        p.galley(pos2(brect.left() + 6.0, brect.center().y - gal.rect.height() * 0.5), gal, ACCENT_AMBER);
                                        right_x -= bw + 6.0;
                                    } else if d.is_default {
                                        let gal = p.layout_no_wrap("Default".into(), egui::FontId::proportional(10.0), ACCENT_TEAL);
                                        let bw = gal.rect.width() + 12.0;
                                        let brect = Rect::from_min_size(pos2(right_x - bw, row_rect.center().y - 9.0), vec2(bw, 18.0));
                                        p.rect_filled(brect, CornerRadius::same(5), Color32::from_rgb(0x16, 0x2E, 0x27));
                                        p.galley(pos2(brect.left() + 6.0, brect.center().y - gal.rect.height() * 0.5), gal, ACCENT_TEAL);
                                        right_x -= bw + 6.0;
                                    }

                                    // Device Name clipped cleanly to available width
                                    let name_left = row_rect.left() + 56.0;
                                    let max_name_w = (right_x - name_left - 8.0).max(40.0);
                                    let name_clip = Rect::from_min_max(pos2(name_left, row_rect.top()), pos2(name_left + max_name_w, row_rect.bottom()));
                                    let col = if checked { TEXT_PRIMARY } else { TEXT_SECONDARY };
                                    p.with_clip_rect(name_clip).text(
                                        pos2(name_left, row_rect.center().y),
                                        egui::Align2::LEFT_CENTER,
                                        &d.name,
                                        egui::FontId::proportional(12.5),
                                        col,
                                    );
                                }

                                if row_resp.clicked() {
                                    if checked {
                                        outs.retain(|id| !id.eq_ignore_ascii_case(&d.id));
                                    } else if !outs.iter().any(|id| id.eq_ignore_ascii_case(&d.id)) {
                                        outs.push(d.id.clone());
                                    }
                                    ctrl.config.mixes[idx].output_device_ids = outs.clone();
                                    sync_mix = true;
                                }
                                ui.add_space(4.0);
                            }
                        });
                });

            ui.add_space(10.0);

            // === SECTION 4: Global Mute Hotkey Recorder ===
            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0, if state.recording_hotkey { ACCENT_AMBER } else { BORDER_SUBTLE }))
                .corner_radius(CornerRadius::same(10))
                .inner_margin(vec2(12.0, 9.0))
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        let (kr, _) = ui.allocate_exact_size(vec2(18.0, 18.0), Sense::hover());
                        draw_icon(ui.painter(), Icon::Keyboard, kr.center(), 16.0, ACCENT_TEAL);
                        ui.label(RichText::new("Global Mute Hotkey").size(12.5).strong());

                        let hk = ctrl.config.mixes[idx].mute_hotkey.clone();
                        egui::Frame::new()
                            .fill(Color32::from_rgb(0x16, 0x16, 0x19))
                            .stroke(Stroke::new(1.0, BORDER_SUBTLE))
                            .corner_radius(CornerRadius::same(6))
                            .inner_margin(vec2(9.0, 3.0))
                            .show(ui, |ui| {
                                let txt = if state.recording_hotkey {
                                    "Press key combo (Esc to cancel)..."
                                } else if hk.is_empty() {
                                    "Not assigned"
                                } else {
                                    hk.as_str()
                                };
                                let col = if state.recording_hotkey {
                                    ACCENT_AMBER
                                } else if hk.is_empty() {
                                    TEXT_MUTED
                                } else {
                                    TEXT_PRIMARY
                                };
                                ui.label(RichText::new(txt).size(12.0).color(col));
                            });

                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if !hk.is_empty()
                                && ui
                                    .add(
                                        egui::Button::new(RichText::new("Clear").size(11.5).color(TEXT_SECONDARY))
                                            .corner_radius(CornerRadius::same(6)),
                                    )
                                    .clicked()
                            {
                                ctrl.config.mixes[idx].mute_hotkey.clear();
                                state.recording_hotkey = false;
                                ctrl.rebuild_hotkey_map();
                                ctrl.mark_dirty();
                            }

                            let rec_bg = if state.recording_hotkey { Color32::from_rgb(0x3D, 0x2E, 0x14) } else { BG_ELEVATED };
                            let rec_brd = if state.recording_hotkey { ACCENT_AMBER } else { BORDER_SUBTLE };
                            let rec_fg = if state.recording_hotkey { ACCENT_AMBER } else { TEXT_PRIMARY };
                            let rec_lbl = if state.recording_hotkey { "Listening..." } else { "Record Key" };
                            if icon_pill_btn(ui, Icon::Keyboard, rec_lbl, rec_bg, rec_brd, rec_fg, 26.0).clicked() {
                                state.recording_hotkey = !state.recording_hotkey;
                            }
                        });
                    });
                });

            ui.add_space(12.0);

            // === Footer Bar ===
            ui.horizontal(|ui| {
                if can_delete {
                    if icon_pill_btn(
                        ui,
                        Icon::Trash,
                        "Delete Mix",
                        Color32::from_rgb(0x2D, 0x1A, 0x1C),
                        Color32::from_rgb(0x55, 0x26, 0x2B),
                        ACCENT_RED,
                        32.0,
                    )
                    .clicked()
                    {
                        delete_mix = true;
                    }
                }
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if ui
                        .add(
                            egui::Button::new(RichText::new("Done").size(13.0).color(Color32::from_rgb(0x0D, 0x17, 0x15)).strong())
                                .fill(ACCENT_TEAL)
                                .corner_radius(CornerRadius::same(8))
                                .min_size(vec2(104.0, 32.0)),
                        )
                        .clicked()
                    {
                        close_clicked = true;
                    }
                });
            });
        });

    if delete_mix {
        ctrl.remove_mix(mix_id);
        *open = false;
    } else {
        if sync_mix {
            ctrl.sync_mix_to_engine(mix_id);
        }
        if close_clicked {
            *open = false;
        }
    }
}

pub fn render_smart_switch_modal(
    ctx: &egui::Context,
    ctrl: &mut AudioController,
    open: &mut bool,
) {
    // Seed priority list with connected physical render devices if empty
    if ctrl.config.settings.smart_switch_priority_ids.is_empty() {
        for d in &ctrl.devices {
            if !d.is_capture && !d.is_virtual && !crate::controller::is_bss_virtual_device(d) {
                ctrl.config.settings.smart_switch_priority_ids.push(d.id.clone());
            }
        }
    }

    let mut close_clicked = false;

    egui::Window::new("Smart Switch & Output Visibility")
        .id(egui::Id::new("bss_smart_switch_modal"))
        .collapsible(false)
        .resizable(false)
        .fixed_size(vec2(560.0, 540.0))
        .anchor(egui::Align2::CENTER_CENTER, vec2(0.0, 0.0))
        .open(open)
        .show(ctx, |ui| {
            // Hero Smart Switch Toggle Card
            let ss_on = ctrl.config.settings.smart_switch_enabled;
            egui::Frame::new()
                .fill(if ss_on { Color32::from_rgb(0x14, 0x24, 0x20) } else { BG_CARD })
                .stroke(Stroke::new(1.0, if ss_on { ACCENT_TEAL.linear_multiply(0.55) } else { BORDER_SUBTLE }))
                .corner_radius(CornerRadius::same(10))
                .inner_margin(12.0)
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        let (ir, _) = ui.allocate_exact_size(vec2(30.0, 30.0), Sense::hover());
                        if ui.is_rect_visible(ir) {
                            ui.painter().rect_filled(ir, CornerRadius::same(8), if ss_on { Color32::from_rgb(0x19, 0x3A, 0x31) } else { BG_ELEVATED });
                            draw_icon(ui.painter(), Icon::Headphones, ir.center(), 16.0, if ss_on { ACCENT_TEAL } else { TEXT_SECONDARY });
                        }
                        ui.vertical(|ui| {
                            ui.label(RichText::new("Smart Switch Auto-Fallback").size(13.5).strong());
                            ui.label(
                                RichText::new("Automatically routes your Personal Mix to the highest-priority connected device below.")
                                    .size(11.5)
                                    .color(TEXT_MUTED),
                            );
                        });
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            let mut en = ctrl.config.settings.smart_switch_enabled;
                            if toggle_switch(ui, &mut en).changed() {
                                ctrl.config.settings.smart_switch_enabled = en;
                                ctrl.mark_dirty();
                                if en { ctrl.apply_smart_switch_if_needed(); }
                            }
                        });
                    });
                });

            ui.add_space(12.0);

            // Priority Order Card
            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0, BORDER_SUBTLE))
                .corner_radius(CornerRadius::same(10))
                .inner_margin(12.0)
                .show(ui, |ui| {
                    ui.label(RichText::new("OUTPUT PRIORITY ORDER (TOP = MOST PREFERRED)").size(10.5).strong().color(TEXT_SECONDARY));
                    ui.add_space(6.0);
                    let mut prio = ctrl.config.settings.smart_switch_priority_ids.clone();
                    let mut changed = false;

                    ScrollArea::vertical().id_salt("ss_prio_scroll").max_height(165.0).show(ui, |ui| {
                        for i in 0..prio.len() {
                            let id = prio[i].clone();
                            let connected = ctrl.devices.iter().any(|d| !d.is_capture && d.id.eq_ignore_ascii_case(&id));
                            let name = ctrl.get_device_name(&id);
                            egui::Frame::new()
                                .fill(Color32::from_rgb(0x18, 0x18, 0x1B))
                                .stroke(Stroke::new(1.0, if i == 0 && connected && ss_on { ACCENT_TEAL.linear_multiply(0.45) } else { BORDER_SUBTLE }))
                                .corner_radius(CornerRadius::same(7))
                                .inner_margin(vec2(10.0, 6.0))
                                .show(ui, |ui| {
                                    ui.horizontal(|ui| {
                                        egui::Frame::new()
                                            .fill(if i == 0 { Color32::from_rgb(0x17, 0x33, 0x2C) } else { Color32::from_rgb(0x24, 0x24, 0x28) })
                                            .corner_radius(CornerRadius::same(5))
                                            .inner_margin(vec2(6.0, 2.0))
                                            .show(ui, |ui| {
                                                ui.label(RichText::new(format!("#{}", i + 1)).size(11.0).strong().color(if i == 0 { ACCENT_TEAL } else { TEXT_SECONDARY }));
                                            });
                                        let (dr, _) = ui.allocate_exact_size(vec2(8.0, 8.0), Sense::hover());
                                        ui.painter().circle_filled(dr.center(), 3.5, if connected { ACCENT_TEAL } else { Color32::from_rgb(0x5A, 0x5A, 0x62) });
                                        ui.add(
                                            egui::Label::new(RichText::new(&name).size(12.5).color(if connected { TEXT_PRIMARY } else { TEXT_MUTED }))
                                                .truncate(),
                                        );
                                        if !connected {
                                            ui.label(RichText::new("Offline").size(10.5).color(TEXT_MUTED));
                                        }
                                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                            if ui
                                                .add_enabled(
                                                    i + 1 < prio.len(),
                                                    egui::Button::new(RichText::new("Down").size(10.5)).corner_radius(CornerRadius::same(5)),
                                                )
                                                .clicked()
                                            {
                                                prio.swap(i, i + 1);
                                                changed = true;
                                            }
                                            if ui
                                                .add_enabled(
                                                    i > 0,
                                                    egui::Button::new(RichText::new("Up").size(10.5)).corner_radius(CornerRadius::same(5)),
                                                )
                                                .clicked()
                                            {
                                                prio.swap(i - 1, i);
                                                changed = true;
                                            }
                                        });
                                    });
                                });
                            ui.add_space(4.0);
                        }
                    });
                    if changed {
                        ctrl.config.settings.smart_switch_priority_ids = prio;
                        ctrl.mark_dirty();
                        ctrl.apply_smart_switch_if_needed();
                    }
                });

            ui.add_space(10.0);

            // Output Visibility Card
            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0, BORDER_SUBTLE))
                .corner_radius(CornerRadius::same(10))
                .inner_margin(12.0)
                .show(ui, |ui| {
                    ui.label(RichText::new("MIXER OUTPUT POPOVER VISIBILITY").size(10.5).strong().color(TEXT_SECONDARY));
                    ui.add_space(6.0);
                    let renders: Vec<_> = ctrl
                        .devices
                        .iter()
                        .filter(|d| !d.is_capture && !crate::controller::is_bss_virtual_device(d))
                        .cloned()
                        .collect();
                    let mut hidden = ctrl.config.settings.hidden_output_device_ids.clone();
                    let mut hid_changed = false;

                    ScrollArea::vertical().id_salt("ss_hide_scroll").max_height(145.0).show(ui, |ui| {
                        for d in &renders {
                            let is_hidden = hidden.iter().any(|h| h.eq_ignore_ascii_case(&d.id));
                            let mut visible = !is_hidden;
                            egui::Frame::new()
                                .fill(Color32::from_rgb(0x18, 0x18, 0x1B))
                                .stroke(Stroke::new(1.0, Color32::from_rgb(0x25, 0x25, 0x2A)))
                                .corner_radius(CornerRadius::same(6))
                                .inner_margin(vec2(10.0, 5.0))
                                .show(ui, |ui| {
                                    ui.horizontal(|ui| {
                                        if toggle_switch(ui, &mut visible).changed() {
                                            if visible {
                                                hidden.retain(|h| !h.eq_ignore_ascii_case(&d.id));
                                            } else {
                                                hidden.push(d.id.clone());
                                            }
                                            hid_changed = true;
                                        }
                                        ui.label(RichText::new(&d.name).size(12.0).color(if visible { TEXT_PRIMARY } else { TEXT_MUTED }));
                                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                            ui.label(
                                                RichText::new(if visible { "Shown" } else { "Hidden" })
                                                    .size(10.5)
                                                    .color(if visible { ACCENT_TEAL } else { TEXT_MUTED }),
                                            );
                                        });
                                    });
                                });
                            ui.add_space(3.0);
                        }
                    });
                    if hid_changed {
                        ctrl.config.settings.hidden_output_device_ids = hidden;
                        ctrl.mark_dirty();
                    }
                });

            ui.add_space(12.0);
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                if ui
                    .add(
                        egui::Button::new(RichText::new("Done").size(13.0).color(Color32::from_rgb(0x0D, 0x17, 0x15)).strong())
                            .fill(ACCENT_TEAL)
                            .corner_radius(CornerRadius::same(8))
                            .min_size(vec2(100.0, 32.0)),
                    )
                    .clicked()
                {
                    close_clicked = true;
                }
            });
        });

    if close_clicked {
        *open = false;
    }
}

fn icon_pill_btn(
    ui: &mut Ui,
    icon: Icon,
    label: &str,
    bg: Color32,
    border: Color32,
    fg: Color32,
    height: f32,
) -> egui::Response {
    let font = egui::FontId::proportional(12.0);
    let galley = ui.painter().layout_no_wrap(label.to_string(), font, fg);
    let w = 10.0 + 15.0 + 6.0 + galley.rect.width() + 11.0;
    let (rect, resp) = ui.allocate_exact_size(vec2(w, height), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let fill = if resp.hovered() { bg.gamma_multiply(1.18) } else { bg };
        p.rect_filled(rect, CornerRadius::same(7), fill);
        p.rect_stroke(rect, CornerRadius::same(7), Stroke::new(1.0, border), StrokeKind::Inside);
        draw_icon(p, icon, pos2(rect.left() + 16.5, rect.center().y), 14.0, fg);
        p.galley(pos2(rect.left() + 29.0, rect.center().y - galley.rect.height() * 0.5), galley, fg);
    }
    resp
}
