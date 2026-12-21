use crate::controller::AudioController;
use crate::icons::{draw_icon, Icon};
use crate::theme::*;
use crate::views::TextureCache;
use egui::{pos2, vec2, Align, Color32, CornerRadius, Layout, Rect, RichText, ScrollArea, Sense, Stroke, StrokeKind, Ui};
use std::collections::HashMap;

#[derive(Default)]
pub struct MixerViewState {
    pub output_popover_open: bool,
    pub mix_popover_open: bool,
    pub show_hidden_devices_in_pop: bool,
    // Reused O(1) cell lookup cache across frames (zero per-frame HashMap heap allocs!)
    cell_cache: HashMap<(i32, i32), (bool, f32, bool)>,
}

pub enum MixerAction {
    OpenChannelInspector(i32),
    CreateChannel,
    OpenFxRack(i32),
    OpenMixEditor(i32),
    CreateMix,
    OpenSmartSwitch,
    ToggleCompactWindow,
}

fn toolbar_icon_button(ui: &mut Ui, icon: Icon, active: bool, w: f32, h: f32, tooltip: &str) -> egui::Response {
    let (rect, resp) = ui.allocate_exact_size(vec2(w, h), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let bg = if active {
            ACCENT_TEAL_DIM
        } else if resp.hovered() {
            BG_CARD_HOVER
        } else {
            BG_CARD
        };
        let border = if active {
            ACCENT_TEAL
        } else if resp.hovered() {
            Color32::from_rgb(0x46, 0x46, 0x4A)
        } else {
            BORDER_SUBTLE
        };
        p.rect_filled(rect, CornerRadius::same(8), bg);
        p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0_f32, border), StrokeKind::Inside);
        let col = if active { ACCENT_TEAL } else if resp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
        draw_icon(p, icon, rect.center(), (h * 0.54).clamp(16.0, 20.0), col);
    }
    resp.on_hover_text(tooltip)
}

fn pill_dropdown_button(ui: &mut Ui, prefix: &str, value: &str, open: bool, min_w: f32, h: f32, font_sz: f32) -> egui::Response {
    let font_p = egui::FontId::proportional(font_sz);
    let galley_p = ui.painter().layout_no_wrap(prefix.to_string(), font_p.clone(), TEXT_SECONDARY);
    let galley_v = ui.painter().layout_no_wrap(value.to_string(), font_p, TEXT_PRIMARY);
    let content_w = 14.0 + galley_p.size().x + 6.0 + galley_v.size().x + 28.0;
    let w = content_w.max(min_w);

    let (rect, resp) = ui.allocate_exact_size(vec2(w, h), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let bg = if open {
            BG_ELEVATED
        } else if resp.hovered() {
            BG_CARD_HOVER
        } else {
            BG_CARD
        };
        let border = if open {
            ACCENT_TEAL
        } else if resp.hovered() {
            Color32::from_rgb(0x46, 0x46, 0x4A)
        } else {
            BORDER_SUBTLE
        };
        p.rect_filled(rect, CornerRadius::same(8), bg);
        p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0_f32, border), StrokeKind::Inside);

        let cy = rect.center().y;
        let x0 = rect.left() + 12.0;
        p.galley(pos2(x0, cy - galley_p.size().y * 0.5), galley_p.clone(), TEXT_SECONDARY);
        p.galley(pos2(x0 + galley_p.size().x + 6.0, cy - galley_v.size().y * 0.5), galley_v, TEXT_PRIMARY);
        draw_icon(p, Icon::ChevronDown, pos2(rect.right() - 15.0, cy), 14.0, TEXT_SECONDARY);
    }
    resp
}

pub fn render_mixer_view(
    ui: &mut Ui,
    ctrl: &mut AudioController,
    state: &mut MixerViewState,
    tex_cache: &mut TextureCache,
    compact_window_open: bool,
) -> Option<MixerAction> {
    let mut action: Option<MixerAction> = None;

    let avail_w = ui.available_width();
    let scale = (avail_w / 1380.0).clamp(1.0, 1.38);
    let ctrl_h = (34.0 * scale).clamp(32.0, 40.0);
    let ctrl_font = (13.0 * scale).clamp(12.5, 14.5);

    // 1. Header Bar ("Mixer" | Listening to [Mix] | on [Device] | Pop-Out | Shrink)
    ui.horizontal(|ui| {
        ui.label(RichText::new("Mixer").size((25.0 * scale).clamp(24.0, 30.0)).strong().color(TEXT_PRIMARY));

        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            ui.spacing_mut().item_spacing.x = 8.0;

            // Shrink / Expand Mixes View icon button (matches Wave Link 3.5)
            let shrunk = ctrl.config.settings.shrink_mixes_view;
            let shrink_icon = if shrunk { Icon::Expand } else { Icon::Shrink };
            let shrink_tip = if shrunk {
                "Expand mixes view to fill screen"
            } else {
                "Shrink mixes view (compact columns)"
            };
            if toolbar_icon_button(ui, shrink_icon, shrunk, ctrl_h + 4.0, ctrl_h, shrink_tip).clicked() {
                ctrl.config.settings.shrink_mixes_view = !shrunk;
                ctrl.mark_dirty();
            }

            // Pop-Out Compact Mode icon button
            let pop_tip = if compact_window_open {
                "Close Compact Mini window"
            } else {
                "Pop-out Compact Mode window (Horizontal / Vertical)"
            };
            if toolbar_icon_button(ui, Icon::PopOut, compact_window_open, ctrl_h + 4.0, ctrl_h, pop_tip).clicked() {
                action = Some(MixerAction::ToggleCompactWindow);
            }

            // Output Device Popover Trigger ("on  Headphones (WH-1000XM6)  v")
            let mon_dev_name = ctrl.get_device_name(&ctrl.config.monitor_device_id);
            let max_chars = if avail_w >= 1600.0 { 32 } else { 24 };
            let short_dev = if mon_dev_name.chars().count() > max_chars {
                format!("{}…", mon_dev_name.chars().take(max_chars - 1).collect::<String>())
            } else {
                mon_dev_name.clone()
            };
            let out_btn = pill_dropdown_button(ui, "on", &short_dev, state.output_popover_open, 175.0, ctrl_h, ctrl_font);
            if out_btn.clicked() {
                state.output_popover_open = !state.output_popover_open;
                if state.output_popover_open {
                    state.mix_popover_open = false;
                }
            }

            // Render Output Popover anchored directly below out_btn
            if state.output_popover_open {
                let pop_w = 320.0;
                let pop_pos = pos2((out_btn.rect.right() - pop_w).max(16.0), out_btn.rect.bottom() + 6.0);
                let area_resp = egui::Area::new(egui::Id::new("bss_output_popover"))
                    .fixed_pos(pop_pos)
                    .order(egui::Order::Foreground)
                    .show(ui.ctx(), |ui| {
                        egui::Frame::popup(ui.style())
                            .fill(Color32::from_rgb(0x1E, 0x1E, 0x20))
                            .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x38, 0x38, 0x3C)))
                            .corner_radius(CornerRadius::same(11))
                            .inner_margin(14.0)
                            .show(ui, |ui| {
                                ui.set_width(pop_w - 28.0);
                                ui.label(RichText::new("Volume").size(12.5).strong().color(TEXT_PRIMARY));
                                ui.add_space(6.0);
                                ui.horizontal(|ui| {
                                    if mute_button(ui, ctrl.config.monitor_muted, 28.0).clicked() {
                                        ctrl.config.monitor_muted = !ctrl.config.monitor_muted;
                                        ctrl.sync_monitor_to_engine();
                                    }
                                    let mut mv = ctrl.config.monitor_volume;
                                    let mlvl = ctrl.smooth_mix_level(ctrl.config.monitor_mix_id);
                                    if meter_slider_with_default(ui, &mut mv, 1.0, 1.0, mlvl, ctrl.config.monitor_muted, pop_w - 72.0) {
                                        ctrl.config.monitor_volume = mv;
                                        ctrl.sync_monitor_to_engine();
                                    }
                                });

                                ui.add_space(8.0);
                                ui.separator();
                                ui.add_space(6.0);

                                // Smart Switch Row (Wave Link 3.5)
                                ui.horizontal(|ui| {
                                    let mut ss = ctrl.config.settings.smart_switch_enabled;
                                    if toggle_switch(ui, &mut ss).changed() {
                                        ctrl.config.settings.smart_switch_enabled = ss;
                                        ctrl.mark_dirty();
                                        if ss {
                                            ctrl.apply_smart_switch_if_needed();
                                        }
                                    }
                                    ui.label(RichText::new("Smart Switch").size(13.0).strong())
                                        .on_hover_text("Automatically switches main output to the first connected device in your priority list");
                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                        if toolbar_icon_button(ui, Icon::NavSettings, false, 28.0, 28.0, "Configure Smart Switch priority order").clicked() {
                                            state.output_popover_open = false;
                                            action = Some(MixerAction::OpenSmartSwitch);
                                        }
                                    });
                                });

                                // Hardware USB Mic Sidetone Control (shown automatically when listening via a USB mic's 3.5mm jack!)
                                if ctrl.monitor_sidetone_state >= 0 {
                                    ui.add_space(6.0);
                                    ui.horizontal(|ui| {
                                        let mut sidetone_live = ctrl.monitor_sidetone_state == 0;
                                        if toggle_switch(ui, &mut sidetone_live).changed() {
                                            ctrl.set_monitor_sidetone_muted(!sidetone_live);
                                        }
                                        ui.label(RichText::new("Hardware Mic Sidetone").size(12.5).strong())
                                            .on_hover_text("Controls built-in zero-latency mic monitoring on this USB microphone's headphone jack. Keep OFF to prevent room feedback.");
                                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                            let (lbl, col) = if sidetone_live {
                                                ("Live", ACCENT_AMBER)
                                            } else {
                                                ("Muted", ACCENT_TEAL)
                                            };
                                            ui.label(RichText::new(lbl).size(11.0).strong().color(col));
                                        });
                                    });
                                }

                                ui.add_space(8.0);
                                ui.separator();
                                ui.add_space(6.0);

                                // Output device list (hide virtual loopback cables by default so only real headphones/speakers appear!)
                                let hidden = ctrl.config.settings.hidden_output_device_ids.clone();
                                let mut renders: Vec<_> = ctrl
                                    .devices
                                    .iter()
                                    .filter(|d| !d.is_capture && !crate::controller::is_bss_virtual_device(d))
                                    .filter(|d| {
                                        let is_cur = d.id.eq_ignore_ascii_case(&ctrl.config.monitor_device_id);
                                        if state.show_hidden_devices_in_pop || is_cur {
                                            true
                                        } else {
                                            !d.is_virtual && !hidden.iter().any(|h| h.eq_ignore_ascii_case(&d.id))
                                        }
                                    })
                                    .cloned()
                                    .collect();
                                renders.sort_by(|a, b| a.is_virtual.cmp(&b.is_virtual).then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase())));

                                ScrollArea::vertical().max_height(260.0).show(ui, |ui| {
                                    for d in renders {
                                        let active = d.id.eq_ignore_ascii_case(&ctrl.config.monitor_device_id);
                                        let (rect, resp) = ui.allocate_exact_size(vec2(ui.available_width(), 30.0), Sense::click());
                                        if ui.is_rect_visible(rect) {
                                            let p = ui.painter();
                                            if active {
                                                p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x2A, 0x2A, 0x2E));
                                                p.rect_filled(
                                                    Rect::from_min_size(pos2(rect.left() + 3.0, rect.top() + 6.0), vec2(3.0, 18.0)),
                                                    CornerRadius::same(2),
                                                    ACCENT_TEAL,
                                                );
                                            } else if resp.hovered() {
                                                p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x25, 0x25, 0x28));
                                            }
                                            let clip = Rect::from_min_max(pos2(rect.left() + 12.0, rect.top()), pos2(rect.right() - 8.0, rect.bottom()));
                                            p.with_clip_rect(clip).text(
                                                pos2(rect.left() + 13.0, rect.center().y),
                                                egui::Align2::LEFT_CENTER,
                                                &d.name,
                                                egui::FontId::proportional(12.5),
                                                if active { TEXT_PRIMARY } else { TEXT_SECONDARY },
                                            );
                                        }
                                        if resp.clicked() {
                                            ctrl.select_monitor_device(d.id.clone());
                                            state.output_popover_open = false;
                                        }
                                    }
                                });

                                ui.add_space(6.0);
                                ui.checkbox(&mut state.show_hidden_devices_in_pop, RichText::new("Show hidden & virtual devices").size(12.0).color(TEXT_MUTED));
                            });
                    });

                // Close popover when clicking outside
                if ui.input(|i| i.pointer.any_click()) {
                    if let Some(pos) = ui.input(|i| i.pointer.interact_pos()) {
                        if !area_resp.response.rect.contains(pos) && !out_btn.rect.contains(pos) {
                            state.output_popover_open = false;
                        }
                    }
                }
            }

            // "Listening to  [Mix]" custom pill selector
            let cur_mix_name = ctrl
                .config
                .mixes
                .iter()
                .find(|m| m.id == ctrl.config.monitor_mix_id)
                .map(|m| m.name.clone())
                .unwrap_or_else(|| "Personal Mix".to_string());
            let mix_btn = pill_dropdown_button(ui, "Listening to", &cur_mix_name, state.mix_popover_open, 170.0, ctrl_h, ctrl_font);
            if mix_btn.clicked() {
                state.mix_popover_open = !state.mix_popover_open;
                if state.mix_popover_open {
                    state.output_popover_open = false;
                }
            }

            // Output Device Offline / Disconnected Guard: 1-click switch to active Windows Default speakers/headphones
            let mon_dev_alive = !ctrl.config.monitor_device_id.is_empty()
                && ctrl
                    .devices
                    .iter()
                    .any(|d| !d.is_capture && d.id.eq_ignore_ascii_case(&ctrl.config.monitor_device_id));
            if ctrl.engine_ready && (!mon_dev_alive || (ctrl.telemetry.is_running != 0 && ctrl.telemetry.active_render_streams == 0)) {
                let warn_lbl = if !mon_dev_alive { "Output Disconnected" } else { "Output Stream Offline" };
                let font = egui::FontId::proportional((ctrl_font - 1.0).max(11.5));
                let gal = ui.painter().layout_no_wrap(warn_lbl.to_string(), font, ACCENT_RED);
                let pw = 10.0 + 14.0 + 6.0 + gal.size().x + 12.0;
                let (wrect, wresp) = ui.allocate_exact_size(vec2(pw, ctrl_h), Sense::click());
                if ui.is_rect_visible(wrect) {
                    let p = ui.painter();
                    let bg = if wresp.hovered() {
                        Color32::from_rgb(0x4A, 0x1E, 0x22)
                    } else {
                        Color32::from_rgb(0x36, 0x17, 0x1A)
                    };
                    p.rect_filled(wrect, CornerRadius::same(8), bg);
                    p.rect_stroke(wrect, CornerRadius::same(8), Stroke::new(1.0_f32, ACCENT_RED.linear_multiply(0.75)), StrokeKind::Inside);
                    draw_icon(p, Icon::Alert, pos2(wrect.left() + 17.0, wrect.center().y), 13.5, ACCENT_RED);
                    p.galley(pos2(wrect.left() + 30.0, wrect.center().y - gal.size().y * 0.5), gal, ACCENT_RED);
                }
                if wresp
                    .on_hover_text("Selected monitor output is offline — click to auto-switch to your active Windows Default playback device")
                    .clicked()
                {
                    if let Some(def_id) = ctrl
                        .devices
                        .iter()
                        .find(|d| !d.is_capture && d.is_default && !d.is_virtual && !crate::controller::is_bss_virtual_device(d))
                        .or_else(|| ctrl.devices.iter().find(|d| !d.is_capture && !d.is_virtual && !crate::controller::is_bss_virtual_device(d)))
                        .map(|d| d.id.clone())
                    {
                        ctrl.select_monitor_device(def_id);
                    }
                }
            }

            // Live Mic Monitoring Guard: alert with 1-click mute if an active mic is routed unmuted into the monitored mix
            let mon_mid = ctrl.config.monitor_mix_id;
            let live_mon_mics: Vec<(i32, f32)> = ctrl
                .config
                .channels
                .iter()
                .filter(|c| c.source_type == 1 && !c.muted)
                .filter_map(|c| {
                    ctrl.config
                        .find_cell(c.id, mon_mid)
                        .filter(|cell| cell.routed && !cell.muted && cell.volume > 0.001)
                        .map(|cell| (c.id, cell.volume))
                })
                .collect();
            if !live_mon_mics.is_empty() {
                let is_personal = ctrl
                    .config
                    .mixes
                    .iter()
                    .find(|m| m.id == mon_mid)
                    .map(|m| m.id == 1 || m.name.to_ascii_lowercase().contains("personal"))
                    .unwrap_or(true);
                let pill_lbl = if is_personal { "Mic Monitoring On" } else { "Mic Live in Monitor" };
                let pill_tip = if is_personal {
                    "Your microphone is unmuted in Personal Mix — click to mute mic monitoring"
                } else {
                    "You are listening to a mix with your microphone unmuted — click to switch back to Personal Mix"
                };
                let font = egui::FontId::proportional((ctrl_font - 1.0).max(11.5));
                let gal = ui.painter().layout_no_wrap(pill_lbl.to_string(), font, ACCENT_AMBER);
                let pw = 10.0 + 14.0 + 6.0 + gal.size().x + 12.0;
                let (prect, presp) = ui.allocate_exact_size(vec2(pw, ctrl_h), Sense::click());
                if ui.is_rect_visible(prect) {
                    let p = ui.painter();
                    let bg = if presp.hovered() {
                        Color32::from_rgb(0x40, 0x2F, 0x16)
                    } else {
                        Color32::from_rgb(0x31, 0x24, 0x12)
                    };
                    p.rect_filled(prect, CornerRadius::same(8), bg);
                    p.rect_stroke(prect, CornerRadius::same(8), Stroke::new(1.0_f32, ACCENT_AMBER.linear_multiply(0.7)), StrokeKind::Inside);
                    draw_icon(p, Icon::Mic, pos2(prect.left() + 17.0, prect.center().y), 13.5, ACCENT_AMBER);
                    p.galley(pos2(prect.left() + 30.0, prect.center().y - gal.size().y * 0.5), gal, ACCENT_AMBER);
                }
                if presp.on_hover_text(pill_tip).clicked() {
                    if is_personal {
                        for (cid, vol) in live_mon_mics {
                            ctrl.set_matrix_cell(cid, mon_mid, true, vol, true);
                        }
                    } else if let Some(pm_id) = ctrl
                        .config
                        .mixes
                        .iter()
                        .find(|m| m.id == 1 || m.name.to_ascii_lowercase().contains("personal"))
                        .map(|m| m.id)
                    {
                        ctrl.config.monitor_mix_id = pm_id;
                        ctrl.sync_monitor_to_engine();
                    }
                }
            }

            if state.mix_popover_open {
                let pop_w = mix_btn.rect.width().max(210.0);
                let pop_pos = pos2(mix_btn.rect.left(), mix_btn.rect.bottom() + 6.0);
                let area_resp = egui::Area::new(egui::Id::new("bss_listen_mix_popover"))
                    .fixed_pos(pop_pos)
                    .order(egui::Order::Foreground)
                    .show(ui.ctx(), |ui| {
                        egui::Frame::popup(ui.style())
                            .fill(Color32::from_rgb(0x1E, 0x1E, 0x20))
                            .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x38, 0x38, 0x3C)))
                            .corner_radius(CornerRadius::same(10))
                            .inner_margin(8.0)
                            .show(ui, |ui| {
                                ui.set_width(pop_w - 16.0);
                                let mixes: Vec<(i32, String, String)> = ctrl
                                    .config
                                    .mixes
                                    .iter()
                                    .map(|m| (m.id, m.name.clone(), m.icon_kind.clone()))
                                    .collect();
                                for (mid, mname, micon) in mixes {
                                    let active = ctrl.config.monitor_mix_id == mid;
                                    let (rect, resp) = ui.allocate_exact_size(vec2(ui.available_width(), 32.0), Sense::click());
                                    if ui.is_rect_visible(rect) {
                                        let p = ui.painter();
                                        if active {
                                            p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x2A, 0x2A, 0x2E));
                                            p.rect_filled(
                                                Rect::from_min_size(pos2(rect.left() + 3.0, rect.top() + 6.0), vec2(3.0, 20.0)),
                                                CornerRadius::same(2),
                                                ACCENT_TEAL,
                                            );
                                        } else if resp.hovered() {
                                            p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x25, 0x25, 0x28));
                                        }
                                        draw_category_icon(p, &micon, pos2(rect.left() + 20.0, rect.center().y), 16.0, if active { ACCENT_TEAL } else { TEXT_SECONDARY });
                                        let clip = Rect::from_min_max(pos2(rect.left() + 34.0, rect.top()), pos2(rect.right() - 8.0, rect.bottom()));
                                        p.with_clip_rect(clip).text(
                                            pos2(rect.left() + 36.0, rect.center().y),
                                            egui::Align2::LEFT_CENTER,
                                            &mname,
                                            egui::FontId::proportional(13.0),
                                            if active { TEXT_PRIMARY } else { TEXT_SECONDARY },
                                        );
                                    }
                                    if resp.clicked() {
                                        ctrl.config.monitor_mix_id = mid;
                                        ctrl.sync_monitor_to_engine();
                                        state.mix_popover_open = false;
                                    }
                                }
                            });
                    });

                if ui.input(|i| i.pointer.any_click()) {
                    if let Some(pos) = ui.input(|i| i.pointer.interact_pos()) {
                        if !area_resp.response.rect.contains(pos) && !mix_btn.rect.contains(pos) {
                            state.mix_popover_open = false;
                        }
                    }
                }
            }
        });
    });

    ui.add_space((14.0 * scale).clamp(12.0, 20.0));

    // Actionable 1-click banner if the WHQL Virtual Audio Driver isn't installed yet (e.g. fresh PC or portable copy)
    if ctrl.engine_ready && !ctrl.usb_mic_driver_available {
        egui::Frame::new()
            .fill(Color32::from_rgb(0x2B, 0x20, 0x13))
            .stroke(Stroke::new(1.0_f32, ACCENT_AMBER.linear_multiply(0.65)))
            .corner_radius(CornerRadius::same(9))
            .inner_margin(vec2(14.0, 9.0))
            .show(ui, |ui| {
                ui.horizontal_wrapped(|ui| {
                    ui.label(
                        RichText::new("Virtual Audio Driver not installed — Discord / OBS virtual outputs require the bundled WHQL driver.")
                            .size(12.5)
                            .color(TEXT_PRIMARY),
                    );
                    let lbl = if ctrl.driver_installing { "Installing..." } else { "Install Driver (Admin)" };
                    if ui
                        .add_enabled(
                            !ctrl.driver_installing,
                            egui::Button::new(RichText::new(lbl).size(12.0).strong().color(Color32::from_rgb(0x12, 0x12, 0x12)))
                                .fill(ACCENT_AMBER)
                                .corner_radius(CornerRadius::same(7))
                                .min_size(vec2(150.0, 28.0)),
                        )
                        .clicked()
                    {
                        ctrl.start_driver_install();
                    }
                });
                if !ctrl.driver_install_note.is_empty() {
                    ui.add_space(3.0);
                    ui.label(RichText::new(&ctrl.driver_install_note).size(11.5).color(ACCENT_AMBER));
                }
            });
        ui.add_space(10.0);
    }

    // 2. Fluid Full-Screen Matrix Grid (Channels x Mixes) — ZERO per-frame deep clones, O(1) cell index!
    let shrunk = ctrl.config.settings.shrink_mixes_view;
    let max_vol = if ctrl.config.settings.allow_volume_boost { 1.5 } else { 1.0 };
    let mix_count = ctrl.config.mixes.len().max(1);
    let ch_count = ctrl.config.channels.len().max(1);

    // Populate reused O(1) matrix cell cache (zero heap allocations after first frame!)
    state.cell_cache.clear();
    for cell in &ctrl.config.cells {
        state.cell_cache.insert((cell.channel_id, cell.mix_id), (cell.routed, cell.volume, cell.muted));
    }

    enum GridMutation {
        ToggleMixMute(i32),
        ListenToMix(i32),
        UpdateChannelVol(i32, f32, bool),
        SetMatrixCell(i32, i32, bool, f32, bool),
    }
    let mut deferred_mut: Option<GridMutation> = None;

    let avail_w = ui.available_width();
    let avail_h = ui.available_height();

    let gap = if shrunk { 7.0 } else { (9.0 * scale).round() };
    let add_col_w = if shrunk { 44.0 } else { (52.0 * scale).round().clamp(48.0, 68.0) };
    let ch_col_w = if shrunk {
        (avail_w * 0.19).clamp(256.0, 340.0)
    } else {
        (avail_w * 0.245).clamp(300.0, 480.0)
    };

    // Mix columns expand fluidly to fill 100% of available viewport width up to the "+" button!
    let ideal_mix_w = (avail_w - ch_col_w - add_col_w - gap * (mix_count as f32 + 1.0) - 2.0) / mix_count as f32;
    let mix_col_w = if shrunk {
        ideal_mix_w.clamp(142.0, 220.0)
    } else {
        ideal_mix_w.clamp(172.0, 640.0)
    };

    // Vertical row sizing fills large screens cleanly without wasting vertical space
    let header_h = if shrunk { 54.0 } else { (66.0 * scale).round().clamp(64.0, 86.0) };
    let create_btn_h = if shrunk { 44.0 } else { (50.0 * scale).round().clamp(46.0, 64.0) };
    let ideal_row_h = (avail_h - header_h - create_btn_h - gap * (ch_count as f32 + 2.0) - 8.0) / ch_count as f32;
    let row_h = if shrunk {
        ideal_row_h.clamp(50.0, 66.0)
    } else {
        ideal_row_h.clamp(62.0, 96.0)
    };

    // Proportional inner element sizes
    let card_radius = if shrunk { 9 } else { 11 };
    let btn_sz = (row_h * 0.42).clamp(27.0, 36.0);
    let badge_sz = (row_h * 0.56).clamp(30.0, 46.0);
    let mix_badge_sz = (header_h * 0.54).clamp(30.0, 44.0);
    let title_font = if shrunk { 12.5 } else { (13.5 * scale).clamp(13.5, 16.0) };
    let sub_font = if shrunk { 11.0 } else { (11.5 * scale).clamp(11.5, 13.0) };
    let track_h = if shrunk { 8.0 } else { (9.0 * scale).clamp(8.5, 11.5) };
    let thumb_r = if shrunk { 6.5 } else { (7.2 * scale).clamp(7.0, 8.8) };

    let monitor_mix_id = ctrl.config.monitor_mix_id;
    let cell_cache = &state.cell_cache;

    ScrollArea::both().auto_shrink([false, false]).show(ui, |ui| {
        // --- Mix Headers Row ---
        ui.horizontal(|ui| {
            ui.spacing_mut().item_spacing.x = gap;
            // Empty top-left corner spacer above Channel column
            ui.allocate_space(vec2(ch_col_w, header_h));

            for mix in &ctrl.config.mixes {
                let mix_lvl = ctrl.smooth_mix_level(mix.id);
                let is_mon = monitor_mix_id == mix.id;
                let (rect, resp) = ui.allocate_exact_size(vec2(mix_col_w, header_h), Sense::click());
                let mute_sz = if shrunk { 22.0 } else { 26.0 };
                let mute_rect = Rect::from_min_size(
                    pos2(rect.right() - mute_sz - 8.0, rect.center().y - mute_sz * 0.5),
                    vec2(mute_sz, mute_sz),
                );
                let ptr_over_mute = ui.input(|i| i.pointer.hover_pos()).map(|p| mute_rect.contains(p)).unwrap_or(false);

                if ui.is_rect_visible(rect) {
                    let p = ui.painter();
                    let bg = if mix.muted {
                        BG_MUTED_CARD
                    } else if resp.hovered() && !ptr_over_mute {
                        BG_CARD_HOVER
                    } else {
                        BG_CARD
                    };
                    let border = if is_mon {
                        ACCENT_TEAL.linear_multiply(0.8)
                    } else if mix.muted {
                        BORDER_MUTED
                    } else {
                        BORDER_SUBTLE
                    };
                    p.rect_filled(rect, CornerRadius::same(card_radius), bg);
                    p.rect_stroke(rect, CornerRadius::same(card_radius), Stroke::new(1.1_f32, border), StrokeKind::Inside);

                    // Mix icon badge
                    let pad_l = if shrunk { 8.0 } else { 12.0 };
                    let brect = Rect::from_min_size(pos2(rect.left() + pad_l, rect.center().y - mix_badge_sz * 0.5), vec2(mix_badge_sz, mix_badge_sz));
                    p.rect_filled(brect, CornerRadius::same(8), Color32::from_rgb(0x2D, 0x2D, 0x32));
                    draw_category_icon(p, &mix.icon_kind, brect.center(), mix_badge_sz * 0.58, if is_mon { ACCENT_TEAL } else { TEXT_PRIMARY });

                    // Mix Name & Subtitle (cleanly clipped so long names never overflow right edge!)
                    let tx = brect.right() + (8.0 * scale).clamp(7.0, 12.0);
                    let dy = if shrunk { 7.0 } else { (9.0 * scale).clamp(8.5, 11.5) };
                    let text_clip = Rect::from_min_max(pos2(tx, rect.top() + 2.0), pos2((mute_rect.left() - 6.0).max(tx + 20.0), rect.bottom() - 5.0));
                    let cp = p.with_clip_rect(text_clip);
                    cp.text(
                        pos2(tx, rect.center().y - dy),
                        egui::Align2::LEFT_CENTER,
                        &mix.name,
                        egui::FontId::proportional(title_font),
                        TEXT_PRIMARY,
                    );
                    let sub_cow: std::borrow::Cow<'_, str> = if mix.use_usb_virtual_mic {
                        std::borrow::Cow::Borrowed("BSS Virtual Mic")
                    } else if !mix.output_device_ids.is_empty() {
                        let first = &mix.output_device_ids[0];
                        if ctrl.virtual_pairs.iter().any(|vp| vp.render_id.eq_ignore_ascii_case(first)) {
                            std::borrow::Cow::Borrowed("BSS Virtual Mic")
                        } else if mix.output_device_ids.len() == 1 {
                            std::borrow::Cow::Borrowed("1 output")
                        } else {
                            std::borrow::Cow::Owned(format!("{} outputs", mix.output_device_ids.len()))
                        }
                    } else {
                        std::borrow::Cow::Borrowed("No output")
                    };
                    let sub_col = if mix.use_usb_virtual_mic { ACCENT_TEAL } else { TEXT_MUTED };
                    cp.text(
                        pos2(tx, rect.center().y + dy),
                        egui::Align2::LEFT_CENTER,
                        sub_cow.as_ref(),
                        egui::FontId::proportional(sub_font),
                        sub_col,
                    );

                    // Quick-mute speaker button inside mix header
                    if mix.muted {
                        p.rect_filled(mute_rect, CornerRadius::same(6), Color32::from_rgb(0x47, 0x21, 0x24));
                        p.rect_stroke(mute_rect, CornerRadius::same(6), Stroke::new(1.0_f32, Color32::from_rgb(0x9E, 0x3B, 0x41)), StrokeKind::Inside);
                    } else if ptr_over_mute {
                        p.rect_filled(mute_rect, CornerRadius::same(6), Color32::from_rgb(0x30, 0x30, 0x34));
                    }
                    let mcol = if mix.muted { ACCENT_RED } else if ptr_over_mute { TEXT_PRIMARY } else { TEXT_MUTED };
                    draw_speaker_icon(p, mute_rect.center(), mute_sz * 0.58, mcol, mix.muted);

                    // Bottom horizontal live level bar on mix header (silky smoothed!)
                    if mix_lvl > 0.004 && !mix.muted {
                        let bar_w = (rect.width() - 20.0) * mix_lvl.clamp(0.0, 1.0);
                        let lrect = Rect::from_min_size(pos2(rect.left() + 10.0, rect.bottom() - 4.5), vec2(bar_w, 3.0));
                        p.rect_filled(lrect, CornerRadius::same(2), ACCENT_TEAL);
                    }
                }
                if resp.clicked() {
                    if ptr_over_mute {
                        deferred_mut = Some(GridMutation::ToggleMixMute(mix.id));
                    } else {
                        action = Some(MixerAction::OpenMixEditor(mix.id));
                    }
                }
                resp.context_menu(|ui| {
                    if !is_mon && ui.button("Listen to Mix").clicked() {
                        deferred_mut = Some(GridMutation::ListenToMix(mix.id));
                        ui.close_menu();
                    }
                    if ui.button(if mix.muted { "Unmute Mix" } else { "Mute Mix" }).clicked() {
                        deferred_mut = Some(GridMutation::ToggleMixMute(mix.id));
                        ui.close_menu();
                    }
                    ui.separator();
                    if ui.button("Configure Mix...").clicked() {
                        action = Some(MixerAction::OpenMixEditor(mix.id));
                        ui.close_menu();
                    }
                });
                resp.on_hover_ui(|ui| {
                    if ptr_over_mute {
                        if mix.mute_hotkey.is_empty() {
                            ui.label(if mix.muted { format!("Unmute '{}'", mix.name) } else { format!("Mute '{}'", mix.name) });
                        } else {
                            ui.label(format!("{} '{}' ({})", if mix.muted { "Unmute" } else { "Mute" }, mix.name, mix.mute_hotkey));
                        }
                    } else {
                        ui.label(format!("Click to configure '{}' outputs & virtual mic (Right-click for quick actions)", mix.name));
                    }
                });
            }

            // "+" Create Output Mix button (supports unlimited mixes via Direct BSS Virtual USB Mics!)
            let (add_rect, add_resp) = ui.allocate_exact_size(vec2(add_col_w, header_h), Sense::click());
            if ui.is_rect_visible(add_rect) {
                let p = ui.painter();
                let bg = if add_resp.hovered() { BG_CARD_HOVER } else { BG_CARD };
                let brd = if add_resp.hovered() { ACCENT_TEAL.linear_multiply(0.7) } else { BORDER_SUBTLE };
                p.rect_filled(add_rect, CornerRadius::same(card_radius), bg);
                p.rect_stroke(add_rect, CornerRadius::same(card_radius), Stroke::new(1.0_f32, brd), StrokeKind::Inside);
                let col = if add_resp.hovered() { ACCENT_TEAL } else { TEXT_SECONDARY };
                draw_icon(p, Icon::Plus, add_rect.center(), (20.0 * scale).clamp(18.0, 24.0), col);
            }
            if add_resp
                .on_hover_text("Create new Output Mix (auto-provisions a BSS Virtual Mic — unlimited!)")
                .clicked()
            {
                action = Some(MixerAction::CreateMix);
            }
        });

        ui.add_space(gap);

        // --- Channel Rows ---
        for ch in &ctrl.config.channels {
            let ch_lvl = ctrl.smooth_channel_level(ch.id);

            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = gap;

                // Channel Card (Column 0)
                let (card_rect, _) = ui.allocate_exact_size(vec2(ch_col_w, row_h), Sense::hover());
                let bg = if ch.muted { BG_MUTED_CARD } else { BG_CARD };
                let brd = if ch.muted { BORDER_MUTED } else { BORDER_SUBTLE };
                ui.painter().rect_filled(card_rect, CornerRadius::same(card_radius), bg);
                ui.painter().rect_stroke(card_rect, CornerRadius::same(card_radius), Stroke::new(1.0_f32, brd), StrokeKind::Inside);

                // Inner layout of Channel Card
                let pad_x = if shrunk { 9.0 } else { (12.0 * scale).clamp(10.0, 16.0) };
                let inner = card_rect.shrink2(vec2(pad_x, 6.0));
                let mut child_ui = ui.new_child(egui::UiBuilder::new().max_rect(inner).layout(Layout::left_to_right(Align::Center)));
                let item_sp = if shrunk { 6.0 } else { (8.0 * scale).clamp(7.0, 11.0) };
                child_ui.spacing_mut().item_spacing.x = item_sp;

                // Badge + Name clickable hit area -> opens 2-Column Channel Inspector
                let name_w = if shrunk {
                    (ch_col_w * 0.27).clamp(70.0, 96.0)
                } else {
                    (ch_col_w * 0.28).clamp(84.0, 134.0)
                };
                let id_w = badge_sz + 10.0 + name_w;
                let (id_rect, id_resp) = child_ui.allocate_exact_size(vec2(id_w, row_h - 12.0), Sense::click());
                if child_ui.is_rect_visible(id_rect) {
                    let brect = Rect::from_min_size(pos2(id_rect.left(), id_rect.center().y - badge_sz * 0.5), vec2(badge_sz, badge_sz));
                    let tex = tex_cache.get_image(child_ui.ctx(), &ch.custom_image_path);
                    let col = parse_hex_color(&ch.accent_hex, Color32::from_rgb(0x2B, 0x5B, 0x84));
                    draw_badge(child_ui.painter(), brect, col, &ch.icon_kind, tex, if shrunk { 7 } else { 9 });

                    let name_col = if id_resp.hovered() { Color32::WHITE } else { TEXT_PRIMARY };
                    let max_ch_chars = ((name_w / (title_font * 0.56)) as usize).max(8);
                    let short_name: std::borrow::Cow<'_, str> = if ch.name.chars().count() > max_ch_chars {
                        std::borrow::Cow::Owned(format!("{}…", ch.name.chars().take(max_ch_chars - 1).collect::<String>()))
                    } else {
                        std::borrow::Cow::Borrowed(&ch.name)
                    };
                    child_ui.painter().text(
                        pos2(brect.right() + 10.0, id_rect.center().y),
                        egui::Align2::LEFT_CENTER,
                        short_name.as_ref(),
                        egui::FontId::proportional(title_font),
                        name_col,
                    );
                }
                if id_resp.clicked() {
                    action = Some(MixerAction::OpenChannelInspector(ch.id));
                }
                id_resp.on_hover_ui(|ui| {
                    ui.label(format!("Click to inspect '{}' apps & source", ch.name));
                });

                // Channel Mute Button (lazy hover tooltip — zero per-frame String allocs!)
                let m_resp = mute_button(&mut child_ui, ch.muted, btn_sz).on_hover_ui(|ui| {
                    if ch.mute_hotkey.is_empty() {
                        ui.label(if ch.muted { format!("Unmute {}", ch.name) } else { format!("Mute {}", ch.name) });
                    } else {
                        ui.label(format!("{} {} ({})", if ch.muted { "Unmute" } else { "Mute" }, ch.name, ch.mute_hotkey));
                    }
                });
                if m_resp.clicked() {
                    deferred_mut = Some(GridMutation::UpdateChannelVol(ch.id, ch.master_volume, !ch.muted));
                }

                // Channel Master Volume MeterSlider (default 85% on double-click!)
                let is_clip = ctrl.channel_meters.get(&ch.id).map(|m| m.is_clipping != 0).unwrap_or(false);
                let clip_reserve = if is_clip { 12.0 } else { 0.0 };
                let mut vol = ch.master_volume;
                let slider_w = (inner.width() - id_w - btn_sz * 2.0 - item_sp * 3.0 - clip_reserve).max(54.0);
                if meter_slider_full(&mut child_ui, &mut vol, max_vol, 0.85, ch_lvl, ch.muted, slider_w, track_h, thumb_r) {
                    deferred_mut = Some(GridMutation::UpdateChannelVol(ch.id, vol, ch.muted));
                }
                if is_clip {
                    draw_clip_led(&mut child_ui, true);
                }

                // Green FX Waveform Button -> opens Pro Audio Effects Studio!
                let fx_btn = fx_waveform_button(&mut child_ui, ch.has_any_fx(), btn_sz)
                    .on_hover_text("Pro Audio Effects Studio (8-Band EQ, Live RTA, Dynamics, DF3 AI & VST3)");
                if fx_btn.clicked() {
                    action = Some(MixerAction::OpenFxRack(ch.id));
                }

                // Matrix Cells for each Mix — O(1) lookup via reused cell_cache!
                for mix in &ctrl.config.mixes {
                    let (routed, c_vol, c_muted) = cell_cache
                        .get(&(ch.id, mix.id))
                        .copied()
                        .unwrap_or((false, 0.80, false));

                    let (cell_rect, cell_resp) = ui.allocate_exact_size(vec2(mix_col_w, row_h), Sense::click());
                    if !routed {
                        let bg = if cell_resp.hovered() { Color32::from_rgb(0x22, 0x26, 0x25) } else { Color32::from_rgb(0x1B, 0x1B, 0x1C) };
                        let brd = if cell_resp.hovered() { ACCENT_TEAL.linear_multiply(0.55) } else { Color32::from_rgb(0x26, 0x26, 0x28) };
                        ui.painter().rect_filled(cell_rect, CornerRadius::same(card_radius), bg);
                        ui.painter().rect_stroke(cell_rect, CornerRadius::same(card_radius), Stroke::new(1.0_f32, brd), StrokeKind::Inside);
                        if cell_resp.hovered() {
                            ui.painter().text(
                                cell_rect.center(),
                                egui::Align2::CENTER_CENTER,
                                "+ Route here",
                                egui::FontId::proportional(sub_font + 0.5),
                                ACCENT_TEAL,
                            );
                        }
                        if cell_resp.clicked() {
                            deferred_mut = Some(GridMutation::SetMatrixCell(ch.id, mix.id, true, c_vol, false));
                        }
                    } else {
                        let eff_muted = c_muted || ch.muted || mix.muted;
                        let bg = if c_muted { BG_MUTED_CARD } else { BG_CARD };
                        let brd = if c_muted { BORDER_MUTED } else { BORDER_SUBTLE };
                        ui.painter().rect_filled(cell_rect, CornerRadius::same(card_radius), bg);
                        ui.painter().rect_stroke(cell_rect, CornerRadius::same(card_radius), Stroke::new(1.0_f32, brd), StrokeKind::Inside);

                        let cell_pad = if shrunk { 10.0 } else { (14.0 * scale).clamp(12.0, 20.0) };
                        let ci = cell_rect.shrink2(vec2(cell_pad, 6.0));
                        let mut cui = ui.new_child(egui::UiBuilder::new().max_rect(ci).layout(Layout::left_to_right(Align::Center)));
                        let cell_sp = if shrunk { 8.0 } else { (10.0 * scale).clamp(8.0, 14.0) };
                        cui.spacing_mut().item_spacing.x = cell_sp;

                        if mute_button(&mut cui, c_muted, btn_sz).clicked() {
                            deferred_mut = Some(GridMutation::SetMatrixCell(ch.id, mix.id, true, c_vol, !c_muted));
                        }
                        let mut nv = c_vol;
                        let sw = (ci.width() - btn_sz - cell_sp).max(54.0);
                        let cell_lvl = if eff_muted { 0.0 } else { (ch_lvl * c_vol.clamp(0.0, 1.0)).clamp(0.0, 1.0) };
                        if meter_slider_full(&mut cui, &mut nv, max_vol, 0.80, cell_lvl, eff_muted, sw, track_h, thumb_r) {
                            deferred_mut = Some(GridMutation::SetMatrixCell(ch.id, mix.id, true, nv, c_muted));
                        }

                        // Right-click on routed cell to unroute cleanly
                        cell_resp.context_menu(|ui| {
                            if ui.button(if c_muted { "Unmute Cell" } else { "Mute Cell" }).clicked() {
                                deferred_mut = Some(GridMutation::SetMatrixCell(ch.id, mix.id, true, c_vol, !c_muted));
                                ui.close_menu();
                            }
                            if ui.button("Reset Volume (80%)").clicked() {
                                deferred_mut = Some(GridMutation::SetMatrixCell(ch.id, mix.id, true, 0.80, c_muted));
                                ui.close_menu();
                            }
                            ui.separator();
                            if ui.button(RichText::new("Unroute from Mix").color(ACCENT_RED)).clicked() {
                                deferred_mut = Some(GridMutation::SetMatrixCell(ch.id, mix.id, false, c_vol, c_muted));
                                ui.close_menu();
                            }
                        });
                    }
                }
            });
            ui.add_space(gap);
        }

        // "+ Create channel" button below channel column
        let (cr_rect, cr_resp) = ui.allocate_exact_size(vec2(ch_col_w, create_btn_h), Sense::click());
        if ui.is_rect_visible(cr_rect) {
            let p = ui.painter();
            let bg = if cr_resp.hovered() { BG_CARD_HOVER } else { BG_CARD };
            let brd = if cr_resp.hovered() { ACCENT_TEAL.linear_multiply(0.65) } else { BORDER_SUBTLE };
            p.rect_filled(cr_rect, CornerRadius::same(card_radius), bg);
            p.rect_stroke(cr_rect, CornerRadius::same(card_radius), Stroke::new(1.0_f32, brd), StrokeKind::Inside);

            let col = if cr_resp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
            let gal = p.layout_no_wrap("Create channel".into(), egui::FontId::proportional(title_font), col);
            let icon_sz = 16.0;
            let total_w = icon_sz + 8.0 + gal.size().x;
            let start_x = cr_rect.center().x - total_w * 0.5;
            draw_icon(p, Icon::Plus, pos2(start_x + icon_sz * 0.5, cr_rect.center().y), icon_sz, col);
            p.galley(pos2(start_x + icon_sz + 8.0, cr_rect.center().y - gal.size().y * 0.5), gal, col);
        }
        if cr_resp.clicked() {
            action = Some(MixerAction::CreateChannel);
        }
    });

    if let Some(m) = deferred_mut {
        match m {
            GridMutation::ToggleMixMute(mid) => {
                if let Some(mix) = ctrl.config.mixes.iter_mut().find(|m| m.id == mid) {
                    mix.muted = !mix.muted;
                }
                ctrl.sync_mix_to_engine(mid);
            }
            GridMutation::ListenToMix(mid) => {
                ctrl.config.monitor_mix_id = mid;
                ctrl.sync_monitor_to_engine();
            }
            GridMutation::UpdateChannelVol(cid, vol, muted) => {
                ctrl.update_channel_volume(cid, vol, muted);
            }
            GridMutation::SetMatrixCell(cid, mid, routed, vol, muted) => {
                ctrl.set_matrix_cell(cid, mid, routed, vol, muted);
            }
        }
    }

    action
}

/// Renders the Pop-Out Compact Mode secondary OS window (clean Wave Link 3.5 Mini Console!)
pub fn render_compact_window(
    ui: &mut Ui,
    ctrl: &mut AudioController,
    tex_cache: &mut TextureCache,
    close_requested: &mut bool,
) {
    let horiz = ctrl.config.settings.compact_window_horizontal;
    let max_vol = if ctrl.config.settings.allow_volume_boost { 1.5 } else { 1.0 };

    // Sleek Header Bar (brand + active monitor mix + Horizontal/Vertical toggle + Close)
    let hdr_h = 34.0;
    let (hdr_rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), hdr_h), Sense::hover());
    let mut hui = ui.new_child(egui::UiBuilder::new().max_rect(hdr_rect).layout(Layout::left_to_right(Align::Center)));
    hui.spacing_mut().item_spacing.x = 8.0;

    let (logo_r, _) = hui.allocate_exact_size(vec2(18.0, 18.0), Sense::hover());
    draw_icon(hui.painter(), Icon::BrandWave, logo_r.center(), 17.0, ACCENT_TEAL);
    hui.label(RichText::new("Mini Mixer").size(13.5).strong().color(TEXT_PRIMARY));

    // Active monitor mix pill (click to cycle mixes quickly!)
    let mon_name = ctrl
        .config
        .mixes
        .iter()
        .find(|m| m.id == ctrl.config.monitor_mix_id)
        .map(|m| m.name.clone())
        .unwrap_or_else(|| "Personal Mix".into());
    if hui
        .add(
            egui::Button::new(RichText::new(mon_name).size(11.5).color(ACCENT_TEAL))
                .fill(ACCENT_TEAL_DIM)
                .stroke(Stroke::new(1.0_f32, ACCENT_TEAL.linear_multiply(0.5)))
                .corner_radius(CornerRadius::same(6))
                .min_size(vec2(0.0, 24.0)),
        )
        .on_hover_text("Click to cycle monitored mix")
        .clicked()
    {
        ctrl.cycle_monitor_mix();
    }

    // Compact Monitor Master Mute + Volume inside Horizontal Mini Mixer header
    if horiz && hdr_rect.width() >= 620.0 {
        hui.add_space(4.0);
        if mute_button(&mut hui, ctrl.config.monitor_muted, 24.0)
            .on_hover_text(if ctrl.config.monitor_muted { "Unmute Monitor" } else { "Mute Monitor" })
            .clicked()
        {
            ctrl.config.monitor_muted = !ctrl.config.monitor_muted;
            ctrl.sync_monitor_to_engine();
        }
        let mut mv = ctrl.config.monitor_volume;
        let mlvl = ctrl.smooth_mix_level(ctrl.config.monitor_mix_id);
        if meter_slider_full(&mut hui, &mut mv, 1.0, 1.0, mlvl, ctrl.config.monitor_muted, 96.0, 7.5, 6.0) {
            ctrl.config.monitor_volume = mv;
            ctrl.sync_monitor_to_engine();
        }
    }

    hui.with_layout(Layout::right_to_left(Align::Center), |ui| {
        ui.spacing_mut().item_spacing.x = 6.0;
        if ui
            .add(
                egui::Button::new(RichText::new("Close").size(11.5).color(TEXT_SECONDARY))
                    .fill(BG_CARD)
                    .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                    .corner_radius(CornerRadius::same(6))
                    .min_size(vec2(52.0, 24.0)),
            )
            .clicked()
        {
            *close_requested = true;
        }
        if ui
            .add(
                egui::Button::new(RichText::new(if horiz { "Vertical" } else { "Horizontal" }).size(11.5).color(TEXT_PRIMARY))
                    .fill(BG_CARD)
                    .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                    .corner_radius(CornerRadius::same(6))
                    .min_size(vec2(72.0, 24.0)),
            )
            .on_hover_text("Switch between Horizontal bar & Vertical sidebar layout")
            .clicked()
        {
            ctrl.config.settings.compact_window_horizontal = !horiz;
            ctrl.mark_dirty();
        }
    });

    ui.add_space(4.0);
    let sep_y = ui.cursor().top();
    ui.painter().line_segment(
        [pos2(hdr_rect.left(), sep_y), pos2(hdr_rect.right(), sep_y)],
        Stroke::new(1.0_f32, BORDER_SUBTLE),
    );
    ui.add_space(8.0);

    let n_ch = ctrl.config.channels.len().max(1);
    let mut compact_vol_update: Option<(i32, f32, bool)> = None;

    if horiz {
        // Perfectly aligned equal-height, equal-width channel tiles (zero vertical stagger!)
        let gap = 8.0;
        let avail_w = ui.available_width();
        let avail_h = ui.available_height();
        let card_w = ((avail_w - gap * (n_ch as f32 - 1.0) - 2.0) / n_ch as f32).clamp(124.0, 190.0);
        let card_h = (avail_h - 6.0).clamp(80.0, 102.0);

        ScrollArea::horizontal().auto_shrink([false, false]).show(ui, |ui| {
            ui.with_layout(Layout::left_to_right(Align::Min), |ui| {
                ui.spacing_mut().item_spacing.x = gap;
                for ch in &ctrl.config.channels {
                    let lvl = ctrl.smooth_channel_level(ch.id);
                    let (card_rect, _) = ui.allocate_exact_size(vec2(card_w, card_h), Sense::hover());
                    let bg = if ch.muted { BG_MUTED_CARD } else { BG_CARD };
                    let brd = if ch.muted { BORDER_MUTED } else { BORDER_SUBTLE };
                    ui.painter().rect_filled(card_rect, CornerRadius::same(10), bg);
                    ui.painter().rect_stroke(card_rect, CornerRadius::same(10), Stroke::new(1.0_f32, brd), StrokeKind::Inside);

                    // Top row inside card: Icon badge + Name + subtle FX dot
                    let pad = 9.0;
                    let badge_sz = 26.0;
                    let top_y = card_rect.top() + pad + badge_sz * 0.5;
                    let brect = Rect::from_min_size(pos2(card_rect.left() + pad, card_rect.top() + pad), vec2(badge_sz, badge_sz));
                    let tex = tex_cache.get_image(ui.ctx(), &ch.custom_image_path);
                    draw_badge(ui.painter(), brect, parse_hex_color(&ch.accent_hex, ACCENT_TEAL), &ch.icon_kind, tex, 7);

                    let name_avail = card_w - pad * 2.0 - badge_sz - 8.0 - if ch.has_any_fx() { 10.0 } else { 0.0 };
                    let max_chars = ((name_avail / 7.2) as usize).max(5);
                    let short_name: std::borrow::Cow<'_, str> = if ch.name.chars().count() > max_chars {
                        std::borrow::Cow::Owned(format!("{}…", ch.name.chars().take(max_chars - 1).collect::<String>()))
                    } else {
                        std::borrow::Cow::Borrowed(&ch.name)
                    };
                    ui.painter().text(
                        pos2(brect.right() + 7.0, top_y),
                        egui::Align2::LEFT_CENTER,
                        short_name.as_ref(),
                        egui::FontId::proportional(12.5),
                        TEXT_PRIMARY,
                    );
                    if ch.has_any_fx() {
                        ui.painter().circle_filled(pos2(card_rect.right() - pad - 3.0, top_y), 3.5, ACCENT_GREEN_FX);
                    }

                    // Bottom row inside card: Mute button + smooth MeterSlider
                    let bot_rect = Rect::from_min_max(
                        pos2(card_rect.left() + pad - 1.0, card_rect.bottom() - pad - 28.0),
                        pos2(card_rect.right() - pad + 1.0, card_rect.bottom() - pad),
                    );
                    let mut bui = ui.new_child(egui::UiBuilder::new().max_rect(bot_rect).layout(Layout::left_to_right(Align::Center)));
                    bui.spacing_mut().item_spacing.x = 6.0;
                    if mute_button(&mut bui, ch.muted, 26.0).clicked() {
                        compact_vol_update = Some((ch.id, ch.master_volume, !ch.muted));
                    }
                    let mut v = ch.master_volume;
                    let sw = (bot_rect.width() - 32.0).max(52.0);
                    if meter_slider_full(&mut bui, &mut v, max_vol, 0.85, lvl, ch.muted, sw, 8.0, 6.4) {
                        compact_vol_update = Some((ch.id, v, ch.muted));
                    }
                }
            });
        });
    } else {
        // Sleek floating vertical sidebar strip — full-width uniform cards
        let gap = 6.0;
        let row_h = 52.0;
        ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
            let row_w = (ui.available_width() - 2.0).max(220.0);
            for ch in &ctrl.config.channels {
                let lvl = ctrl.smooth_channel_level(ch.id);
                let (card_rect, _) = ui.allocate_exact_size(vec2(row_w, row_h), Sense::hover());
                let bg = if ch.muted { BG_MUTED_CARD } else { BG_CARD };
                let brd = if ch.muted { BORDER_MUTED } else { BORDER_SUBTLE };
                ui.painter().rect_filled(card_rect, CornerRadius::same(9), bg);
                ui.painter().rect_stroke(card_rect, CornerRadius::same(9), Stroke::new(1.0_f32, brd), StrokeKind::Inside);

                let inner = card_rect.shrink2(vec2(10.0, 6.0));
                let mut rui = ui.new_child(egui::UiBuilder::new().max_rect(inner).layout(Layout::left_to_right(Align::Center)));
                rui.spacing_mut().item_spacing.x = 8.0;

                let badge_sz = 30.0;
                let (brect, _) = rui.allocate_exact_size(vec2(badge_sz, badge_sz), Sense::hover());
                let tex = tex_cache.get_image(rui.ctx(), &ch.custom_image_path);
                draw_badge(rui.painter(), brect, parse_hex_color(&ch.accent_hex, ACCENT_TEAL), &ch.icon_kind, tex, 7);

                let name_w = (row_w * 0.28).clamp(72.0, 108.0);
                let (nrect, _) = rui.allocate_exact_size(vec2(name_w, 24.0), Sense::hover());
                let max_chars = ((name_w / 7.4) as usize).max(6);
                let short_name: std::borrow::Cow<'_, str> = if ch.name.chars().count() > max_chars {
                    std::borrow::Cow::Owned(format!("{}…", ch.name.chars().take(max_chars - 1).collect::<String>()))
                } else {
                    std::borrow::Cow::Borrowed(&ch.name)
                };
                rui.painter().text(
                    pos2(nrect.left(), nrect.center().y),
                    egui::Align2::LEFT_CENTER,
                    short_name.as_ref(),
                    egui::FontId::proportional(13.0),
                    TEXT_PRIMARY,
                );
                if ch.has_any_fx() {
                    rui.painter().circle_filled(pos2(nrect.right() - 4.0, nrect.center().y), 3.0, ACCENT_GREEN_FX);
                }

                if mute_button(&mut rui, ch.muted, 28.0).clicked() {
                    compact_vol_update = Some((ch.id, ch.master_volume, !ch.muted));
                }
                let mut v = ch.master_volume;
                let sw = (inner.width() - badge_sz - name_w - 28.0 - 24.0).max(64.0);
                if meter_slider_full(&mut rui, &mut v, max_vol, 0.85, lvl, ch.muted, sw, 8.5, 6.8) {
                    compact_vol_update = Some((ch.id, v, ch.muted));
                }

                ui.add_space(gap);
            }
        });
    }
    if let Some((cid, vol, muted)) = compact_vol_update {
        ctrl.update_channel_volume(cid, vol, muted);
    }
}
