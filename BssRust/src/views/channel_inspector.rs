use crate::controller::AudioController;
use crate::ffi::{bss_vst3_open_editor, bss_vst3_set_bypass, to_wide_null};
use crate::icons::{draw_icon, Icon};
use crate::theme::*;
use crate::views::{hotkey_recorder_row, TextureCache};
use crate::win32;
use egui::{pos2, vec2, Align, Color32, CornerRadius, Layout, Rect, RichText, ScrollArea, Sense, Stroke, Ui};
use std::collections::HashSet;

const SUGGESTED_APPS: &[(&str, &str)] = &[
    ("Discord", "Discord.exe"),
    ("Google Chrome", "chrome.exe"),
    ("Microsoft Edge", "msedge.exe"),
    ("Mozilla Firefox", "firefox.exe"),
    ("Brave", "brave.exe"),
    ("Vivaldi", "vivaldi.exe"),
    ("Zen Browser", "zen.exe"),
    ("Spotify", "Spotify.exe"),
    ("VLC Media Player", "vlc.exe"),
    ("OBS Studio", "obs64.exe"),
    ("Steam", "steam.exe"),
];

pub struct ChannelInspectorState {
    pub channel_id: i32,
    pub tab_effects: bool,
    pub app_picker_open: bool,
    pub app_search: String,
    pub editing_hotkey: bool,
    pub recording_hotkey: bool,
    pub confirm_delete: bool,
}

impl ChannelInspectorState {
    pub fn new(channel_id: i32) -> Self {
        Self {
            channel_id,
            tab_effects: false,
            app_picker_open: false,
            app_search: String::new(),
            editing_hotkey: false,
            recording_hotkey: false,
            confirm_delete: false,
        }
    }
}

pub enum InspectorAction {
    OpenFullFxRack(i32),
}

pub fn render_channel_inspector_modal(
    ctx: &egui::Context,
    ctrl: &mut AudioController,
    state: &mut ChannelInspectorState,
    tex_cache: &mut TextureCache,
    open: &mut bool,
) -> Option<InspectorAction> {
    let ch_id = state.channel_id;
    let Some(ch_idx) = ctrl.config.channels.iter().position(|c| c.id == ch_id) else {
        *open = false;
        return None;
    };

    let mut action: Option<InspectorAction> = None;
    let mut should_close = false;
    let mut should_remove = false;
    let mut sync_ch = false;
    let mut sync_dsp = false;

    let meters = ctrl.channel_meters.get(&ch_id).copied().unwrap_or_default();

    let modal_sz = clamp_modal_size(ctx, vec2(690.0, 535.0));

    egui::Window::new("Channel Inspector")
        .id(egui::Id::new("bss_channel_inspector_modal"))
        .title_bar(false)
        .collapsible(false)
        .resizable(false)
        .fixed_size(modal_sz)
        .anchor(egui::Align2::CENTER_CENTER, vec2(0.0, 0.0))
        .show(ctx, |ui| {
            // Top bar: Editable Name + Close X
            ui.horizontal(|ui| {
                let mut name = ctrl.config.channels[ch_idx].name.clone();
                let resp = ui.add(
                    egui::TextEdit::singleline(&mut name)
                        .desired_width(250.0)
                        .font(egui::FontId::proportional(15.0)),
                );
                if resp.changed() {
                    ctrl.rename_channel(ch_id, name);
                }
                if resp.lost_focus() && ctrl.config.channels[ch_idx].name.trim().is_empty() {
                    ctrl.rename_channel(ch_id, "Channel".to_string());
                }

                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    let (xrect, xresp) = ui.allocate_exact_size(vec2(26.0, 26.0), Sense::click());
                    if ui.is_rect_visible(xrect) {
                        if xresp.hovered() {
                            ui.painter().rect_filled(xrect, CornerRadius::same(6), BG_ELEVATED);
                        }
                        let c = xrect.center();
                        let col = if xresp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
                        ui.painter().line_segment([pos2(c.x - 5.0, c.y - 5.0), pos2(c.x + 5.0, c.y + 5.0)], Stroke::new(1.6_f32, col));
                        ui.painter().line_segment([pos2(c.x + 5.0, c.y - 5.0), pos2(c.x - 5.0, c.y + 5.0)], Stroke::new(1.6_f32, col));
                    }
                    if xresp.on_hover_text("Close (Esc)").clicked() {
                        should_close = true;
                    }
                });
            });

            ui.add_space(10.0);

            // 2-Column Wave Link 3.5 Layout
            ui.horizontal_top(|ui| {
                // LEFT COLUMN: Big Badge + Customization "..." menu + Stereo Meter + Remove
                ui.vertical(|ui| {
                    ui.set_width(280.0);

                    // "..." customization menu
                    ui.horizontal(|ui| {
                        let st_summary = match ctrl.config.channels[ch_idx].source_type {
                            0 => format!("Apps • {} assigned", ctrl.config.channels[ch_idx].process_names.len()),
                            1 => format!("Mic • {}", ctrl.get_device_name(&ctrl.config.channels[ch_idx].device_id)),
                            2 => format!("Loopback • {}", ctrl.get_device_name(&ctrl.config.channels[ch_idx].device_id)),
                            3 => "Soundboard Bus".to_string(),
                            4 => "System Catch-All".to_string(),
                            _ => "Channel".to_string(),
                        };
                        ui.add(egui::Label::new(RichText::new(st_summary).size(11.5).color(TEXT_MUTED)).truncate());
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            ui.menu_button("•••", |ui| {
                                ui.menu_button("Audio Source Type", |ui| {
                                    let types = [
                                        (0, "Windows Applications (Per-App)"),
                                        (1, "Hardware Microphone / Line-In"),
                                        (2, "Virtual / Playback Loopback"),
                                        (3, "Built-in Soundboard Bus"),
                                        (4, "System Catch-All"),
                                    ];
                                    for (t, lbl) in types {
                                        let sel = ctrl.config.channels[ch_idx].source_type == t;
                                        if ui.selectable_label(sel, lbl).clicked() {
                                            if ctrl.config.channels[ch_idx].source_type != t {
                                                ctrl.config.channels[ch_idx].source_type = t;
                                                if t == 1 || t == 2 {
                                                    let want_cap = t == 1;
                                                    let cur_ok = ctrl.devices.iter().any(|d| {
                                                        d.is_capture == want_cap
                                                            && !crate::controller::is_bss_virtual_device(d)
                                                            && d.id.eq_ignore_ascii_case(&ctrl.config.channels[ch_idx].device_id)
                                                    });
                                                    if !cur_ok {
                                                        ctrl.config.channels[ch_idx].device_id.clear();
                                                    }
                                                }
                                                if t == 1 {
                                                    // Prevent instant mic feedback when switching a channel to Capture Device
                                                    let mon_mid = ctrl.config.monitor_mix_id;
                                                    if let Some(cell) = ctrl.config.find_cell(ch_id, mon_mid).cloned() {
                                                        if cell.routed && !cell.muted {
                                                            ctrl.set_matrix_cell(ch_id, mon_mid, true, cell.volume, true);
                                                        }
                                                    }
                                                }
                                                sync_ch = true;
                                            }
                                            ui.close_menu();
                                        }
                                    }
                                });
                                ui.menu_button("Icon Style", |ui| {
                                    for ic in ["System", "Game", "Browser", "Discord", "Music", "Soundboard", "Mic"] {
                                        if ui.button(ic).clicked() {
                                            ctrl.config.channels[ch_idx].icon_kind = ic.to_string();
                                            ctrl.config.channels[ch_idx].custom_image_path.clear();
                                            ctrl.mark_dirty();
                                            ui.close_menu();
                                        }
                                    }
                                });
                                ui.menu_button("Badge Color", |ui| {
                                    let cols = [
                                        ("Slate Blue", "#295C78"), ("Crimson", "#6E3538"), ("Deep Purple", "#5A3F7A"),
                                        ("Blurple", "#5865F2"), ("Ruby", "#9F2D3B"), ("Burnt Orange", "#C26119"),
                                        ("Cobalt", "#3B67D6"), ("Emerald Teal", "#1A7A68"),
                                    ];
                                    for (n, h) in cols {
                                        if ui.button(n).clicked() {
                                            ctrl.config.channels[ch_idx].accent_hex = h.to_string();
                                            ctrl.config.channels[ch_idx].custom_image_path.clear();
                                            ctrl.mark_dirty();
                                            ui.close_menu();
                                        }
                                    }
                                });
                                if ui.button("Upload Custom Image...").clicked() {
                                    if let Some(p) = win32::open_file_dialog("Choose Channel Image", "Images (*.png;*.jpg;*.webp;*.bmp)", "*.png;*.jpg;*.jpeg;*.webp;*.bmp") {
                                        ctrl.config.channels[ch_idx].custom_image_path = p.to_string_lossy().to_string();
                                        ctrl.mark_dirty();
                                    }
                                    ui.close_menu();
                                }
                                if !ctrl.config.channels[ch_idx].custom_image_path.is_empty() && ui.button("Clear Custom Image").clicked() {
                                    ctrl.config.channels[ch_idx].custom_image_path.clear();
                                    ctrl.mark_dirty();
                                    ui.close_menu();
                                }
                                ui.separator();
                                if ui.button("Set Mute Hotkey...").clicked() {
                                    state.editing_hotkey = true;
                                    state.recording_hotkey = true;
                                    ui.close_menu();
                                }
                            });
                        });
                    });

                    ui.add_space(16.0);

                    // Giant centered badge (200x200 rounded square like Wave Link 3.5!)
                    ui.horizontal(|ui| {
                        ui.add_space(36.0);
                        let (brect, _) = ui.allocate_exact_size(vec2(204.0, 204.0), Sense::hover());
                        let ch_ref = &ctrl.config.channels[ch_idx];
                        let tex = tex_cache.get_image(ui.ctx(), &ch_ref.custom_image_path);
                        let col = parse_hex_color(&ch_ref.accent_hex, Color32::from_rgb(0x5A, 0x3F, 0x7A));
                        draw_badge(ui.painter(), brect, col, &ch_ref.icon_kind, tex, 24);
                    });

                    ui.add_space(22.0);

                    // Live Stereo Meter Bars (L & R) + Clip LED
                    let draw_bar = |ui: &mut Ui, peak: f32| {
                        let (r, _) = ui.allocate_exact_size(vec2(236.0, 5.0), Sense::hover());
                        let p = ui.painter();
                        p.rect_filled(r, CornerRadius::same(3), Color32::from_rgb(0x2B, 0x2B, 0x2E));
                        if peak > 0.002 {
                            let l = ((20.0 * peak.min(1.2).log10() + 54.0) / 54.0).clamp(0.0, 1.0);
                            let col = if l > 0.88 { ACCENT_RED } else if l > 0.72 { ACCENT_AMBER } else { ACCENT_TEAL };
                            p.rect_filled(Rect::from_min_size(r.min, vec2(r.width() * l, r.height())), CornerRadius::same(3), col);
                        }
                    };
                    ui.horizontal(|ui| {
                        ui.add_space(14.0);
                        draw_bar(ui, meters.post_peak_l);
                        draw_clip_led(ui, meters.is_clipping != 0);
                    });
                    ui.add_space(4.0);
                    ui.horizontal(|ui| { ui.add_space(14.0); draw_bar(ui, meters.post_peak_r); });

                    if state.editing_hotkey || !ctrl.config.channels[ch_idx].mute_hotkey.is_empty() {
                        ui.add_space(10.0);
                        ui.label(RichText::new("MUTE HOTKEY").size(10.0).strong().color(TEXT_MUTED));
                        let mut combo = ctrl.config.channels[ch_idx].mute_hotkey.clone();
                        let failed = ctrl.failed_hotkeys.clone();
                        if hotkey_recorder_row(ui, &mut combo, &mut state.recording_hotkey, &failed) {
                            ctrl.config.channels[ch_idx].mute_hotkey = combo;
                            ctrl.rebuild_hotkey_map();
                            ctrl.mark_dirty();
                        }
                    }
                });

                ui.add_space(12.0);

                // RIGHT COLUMN: Tabs ("Apps"/"Source" | "Audio effects")
                ui.vertical(|ui| {
                    ui.set_width(374.0);

                    ui.horizontal(|ui| {
                        let tab1_lbl = if ctrl.config.channels[ch_idx].source_type == 0 { "Apps" } else { "Source" };
                        if ui.selectable_label(!state.tab_effects, RichText::new(tab1_lbl).size(13.5).strong()).clicked() {
                            state.tab_effects = false;
                        }
                        if ui.selectable_label(state.tab_effects, RichText::new("Audio effects").size(13.5).strong()).clicked() {
                            state.tab_effects = true;
                        }
                    });
                    ui.separator();

                    egui::Frame::new()
                        .fill(BG_CARD)
                        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                        .corner_radius(CornerRadius::same(9))
                        .inner_margin(10.0)
                        .show(ui, |ui| {
                            ui.set_min_height(345.0);
                            if !state.tab_effects {
                                let src_type = ctrl.config.channels[ch_idx].source_type;
                                let ch_name_now = ctrl.config.channels[ch_idx].name.clone();
                                if crate::controller::channel_uses_virtual_playback(src_type) && ctrl.usb_mic_driver_available {
                                    let ep_ready = ctrl.usb_ch_endpoints.get(&ch_id).map(|s| !s.is_empty()).unwrap_or(false);
                                    egui::Frame::new()
                                        .fill(Color32::from_rgb(0x10, 0x1A, 0x18))
                                        .stroke(Stroke::new(1.0_f32, ACCENT_TEAL.linear_multiply(0.28)))
                                        .corner_radius(CornerRadius::same(7))
                                        .inner_margin(vec2(9.0, 6.0))
                                        .show(ui, |ui| {
                                            ui.horizontal(|ui| {
                                                let (ir, _) = ui.allocate_exact_size(vec2(14.0, 14.0), Sense::hover());
                                                draw_icon(ui.painter(), Icon::SpeakerOn, ir.center(), 13.0, ACCENT_TEAL);
                                                ui.label(RichText::new("Output Device:").size(11.0).color(TEXT_MUTED));
                                                ui.add(
                                                    egui::Label::new(
                                                        RichText::new(format!("{} (BSS Virtual Audio)", ch_name_now))
                                                            .size(11.5)
                                                            .strong()
                                                            .color(TEXT_PRIMARY),
                                                    )
                                                    .truncate(),
                                                );
                                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                                    ui.label(
                                                        RichText::new(if ep_ready { "Ready" } else { "Attaching..." })
                                                            .size(10.0)
                                                            .color(if ep_ready { ACCENT_TEAL } else { ACCENT_AMBER }),
                                                    );
                                                });
                                            });
                                        });
                                    ui.add_space(7.0);
                                }
                                if src_type == 0 {
                                    // Per-App Channel List + Searchable "+ Add app" Picker
                                    let running: HashSet<String> = ctrl.sessions.iter().map(|s| s.process_name.to_ascii_lowercase()).collect();
                                    let assigned = ctrl.config.channels[ch_idx].process_names.clone();
                                    let mut to_remove_proc: Option<String> = None;

                                    ScrollArea::vertical().max_height(242.0).show(ui, |ui| {
                                        if assigned.is_empty() {
                                            ui.label(
                                                RichText::new("No apps assigned yet. Click + Add app below to pick from running or installed apps.")
                                                    .size(12.0)
                                                    .color(TEXT_MUTED),
                                            );
                                        } else {
                                            for proc in &assigned {
                                                let active = running.contains(&proc.to_ascii_lowercase());
                                                let exe_path = ctrl.find_exe_path_for_process(proc);
                                                let disp = ctrl
                                                    .installed_apps
                                                    .iter()
                                                    .find(|a| a.process_name.eq_ignore_ascii_case(proc))
                                                    .map(|a| a.display_name.clone())
                                                    .unwrap_or_else(|| proc.trim_end_matches(".exe").to_string());

                                                ui.horizontal(|ui| {
                                                    let (irect, _) = ui.allocate_exact_size(vec2(20.0, 20.0), Sense::hover());
                                                    if let Some(ref ep) = exe_path {
                                                        if let Some(tex) = tex_cache.get_exe_icon(ui.ctx(), ep) {
                                                            ui.painter().image(tex.id(), irect, Rect::from_min_max(pos2(0.0, 0.0), pos2(1.0, 1.0)), Color32::WHITE);
                                                        } else {
                                                            draw_letter_icon(ui.painter(), irect, &disp);
                                                        }
                                                    } else {
                                                        draw_letter_icon(ui.painter(), irect, &disp);
                                                    }
                                                    ui.label(RichText::new(&disp).size(13.0).color(if active { TEXT_PRIMARY } else { TEXT_SECONDARY }));
                                                    if !active {
                                                        ui.label(RichText::new("(Unavailable)").size(11.5).color(TEXT_MUTED));
                                                    }
                                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                                        let (trect, tresp) = ui.allocate_exact_size(vec2(22.0, 22.0), Sense::click());
                                                        if ui.is_rect_visible(trect) {
                                                            if tresp.hovered() {
                                                                ui.painter().rect_filled(trect, CornerRadius::same(5), Color32::from_rgb(0x3B, 0x1D, 0x20));
                                                            }
                                                            draw_icon(ui.painter(), Icon::Trash, trect.center(), 13.5, if tresp.hovered() { ACCENT_RED } else { TEXT_MUTED });
                                                        }
                                                        if tresp.on_hover_text("Unassign app").clicked() {
                                                            to_remove_proc = Some(proc.clone());
                                                        }
                                                    });
                                                });
                                                ui.add_space(3.0);
                                            }
                                        }
                                    });

                                    if let Some(rp) = to_remove_proc {
                                        ctrl.config.channels[ch_idx].process_names.retain(|p| !p.eq_ignore_ascii_case(&rp));
                                        sync_ch = true;
                                    }

                                    ui.add_space(8.0);
                                    let add_btn = ui.add(
                                        egui::Button::new("+  Add app")
                                            .fill(BG_ELEVATED)
                                            .min_size(vec2(ui.available_width(), 32.0)),
                                    );
                                    if add_btn.clicked() {
                                        state.app_picker_open = !state.app_picker_open;
                                        state.app_search.clear();
                                    }

                                    if state.app_picker_open {
                                        let pop_pos = pos2(add_btn.rect.left(), (add_btn.rect.top() - 295.0).max(20.0));
                                        let area_resp = egui::Area::new(egui::Id::new("bss_add_app_picker"))
                                            .fixed_pos(pop_pos)
                                            .order(egui::Order::Foreground)
                                            .show(ui.ctx(), |ui| {
                                                egui::Frame::popup(ui.style())
                                                    .fill(Color32::from_rgb(0x1C, 0x1C, 0x1F))
                                                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x3B, 0x3B, 0x40)))
                                                    .corner_radius(CornerRadius::same(9))
                                                    .inner_margin(10.0)
                                                    .show(ui, |ui| {
                                                        ui.set_width(330.0);
                                                        ui.horizontal(|ui| {
                                                            ui.add(egui::TextEdit::singleline(&mut state.app_search).hint_text("Search active or installed apps...").desired_width(290.0));
                                                            let (xr, xre) = ui.allocate_exact_size(vec2(22.0, 22.0), Sense::click());
                                                            if ui.is_rect_visible(xr) {
                                                                if xre.hovered() {
                                                                    ui.painter().rect_filled(xr, CornerRadius::same(4), BG_ELEVATED);
                                                                }
                                                                let c = xr.center();
                                                                let col = if xre.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
                                                                ui.painter().line_segment([pos2(c.x - 4.0, c.y - 4.0), pos2(c.x + 4.0, c.y + 4.0)], Stroke::new(1.5_f32, col));
                                                                ui.painter().line_segment([pos2(c.x + 4.0, c.y - 4.0), pos2(c.x - 4.0, c.y + 4.0)], Stroke::new(1.5_f32, col));
                                                            }
                                                            if xre.clicked() { state.app_picker_open = false; }
                                                        });
                                                        ui.add_space(6.0);

                                                        let filter = state.app_search.trim().to_ascii_lowercase();
                                                        let assigned_set: HashSet<String> = ctrl.config.channels[ch_idx].process_names.iter().map(|p| p.to_ascii_lowercase()).collect();
                                                        let mut shown: HashSet<String> = HashSet::new();
                                                        let mut pick_proc: Option<String> = None;

                                                        ScrollArea::vertical().max_height(225.0).show(ui, |ui| {
                                                            // 1. Active audio apps
                                                            let active_list: Vec<_> = ctrl.sessions.iter()
                                                                .filter(|s| !s.process_name.is_empty() && !assigned_set.contains(&s.process_name.to_ascii_lowercase()))
                                                                .filter(|s| filter.is_empty() || s.display_name.to_ascii_lowercase().contains(&filter) || s.process_name.to_ascii_lowercase().contains(&filter))
                                                                .cloned()
                                                                .collect();
                                                            if !active_list.is_empty() {
                                                                ui.label(RichText::new("Active apps").size(11.0).strong().color(TEXT_MUTED));
                                                                for s in active_list {
                                                                    if !shown.insert(s.process_name.to_ascii_lowercase()) { continue; }
                                                                    let lbl = if s.display_name.is_empty() { s.process_name.clone() } else { s.display_name.clone() };
                                                                    if app_picker_row(ui, &lbl, Some(&s.exe_path), tex_cache) {
                                                                        pick_proc = Some(s.process_name.clone());
                                                                    }
                                                                }
                                                            }

                                                            // 2. Suggested apps
                                                            let sugg: Vec<_> = SUGGESTED_APPS.iter()
                                                                .filter(|&&(_n, e)| !assigned_set.contains(&e.to_ascii_lowercase()) && !shown.contains(&e.to_ascii_lowercase()))
                                                                .filter(|&&(n, e)| filter.is_empty() || n.to_ascii_lowercase().contains(&filter) || e.to_ascii_lowercase().contains(&filter))
                                                                .take(6)
                                                                .collect();
                                                            if !sugg.is_empty() {
                                                                ui.add_space(4.0);
                                                                ui.label(RichText::new("Suggested apps").size(11.0).strong().color(TEXT_MUTED));
                                                                for &(n, e) in sugg {
                                                                    shown.insert(e.to_ascii_lowercase());
                                                                    let ep = ctrl.find_exe_path_for_process(e);
                                                                    if app_picker_row(ui, n, ep.as_deref(), tex_cache) {
                                                                        pick_proc = Some(e.to_string());
                                                                    }
                                                                }
                                                            }

                                                            // 3. Installed apps
                                                            let inst: Vec<_> = ctrl.installed_apps.iter()
                                                                .filter(|a| !assigned_set.contains(&a.process_name.to_ascii_lowercase()) && !shown.contains(&a.process_name.to_ascii_lowercase()))
                                                                .filter(|a| filter.is_empty() || a.display_name.to_ascii_lowercase().contains(&filter) || a.process_name.to_ascii_lowercase().contains(&filter))
                                                                .take(40)
                                                                .cloned()
                                                                .collect();
                                                            if !inst.is_empty() {
                                                                ui.add_space(4.0);
                                                                ui.label(RichText::new("Installed apps").size(11.0).strong().color(TEXT_MUTED));
                                                                for a in inst {
                                                                    if app_picker_row(ui, &a.display_name, Some(&a.exe_path), tex_cache) {
                                                                        pick_proc = Some(a.process_name.clone());
                                                                    }
                                                                }
                                                            }
                                                        });

                                                        if !filter.is_empty() {
                                                            let exe = if filter.ends_with(".exe") { state.app_search.trim().to_string() } else { format!("{}.exe", state.app_search.trim()) };
                                                            if ui.button(format!("+ Add custom executable \"{}\"", exe)).clicked() {
                                                                pick_proc = Some(exe);
                                                            }
                                                        }

                                                        if let Some(p) = pick_proc {
                                                            ctrl.assign_process_to_channel(&p, ch_id);
                                                            state.app_picker_open = false;
                                                        }
                                                    });
                                            });
                                        if !add_btn.clicked() && ui.ctx().input(|i| i.pointer.any_pressed()) {
                                            if let Some(pos) = ui.ctx().input(|i| i.pointer.interact_pos()) {
                                                if !area_resp.response.rect.contains(pos) && !add_btn.rect.contains(pos) {
                                                    state.app_picker_open = false;
                                                }
                                            }
                                        }
                                    }
                                } else if src_type == 1 || src_type == 2 {
                                    // Hardware Mic or Virtual Render Loopback Picker
                                    let want_cap = src_type == 1;
                                    ui.label(RichText::new(if want_cap { "Hardware Microphone / Capture Device" } else { "Virtual / Playback Endpoint to Loopback" }).size(13.0).strong());
                                    ui.add_space(8.0);
                                    let list: Vec<_> = ctrl
                                        .devices
                                        .iter()
                                        .filter(|d| d.is_capture == want_cap && !crate::controller::is_bss_virtual_device(d))
                                        .cloned()
                                        .collect();
                                    let cur_name = if ctrl.config.channels[ch_idx].device_id.is_empty() {
                                        "Select a device...".to_string()
                                    } else {
                                        ctrl.get_device_name(&ctrl.config.channels[ch_idx].device_id)
                                    };
                                    egui::ComboBox::from_id_salt("ch_dev_source_combo")
                                        .selected_text(cur_name)
                                        .width(340.0)
                                        .show_ui(ui, |ui| {
                                            for d in list {
                                                let sel = d.id.eq_ignore_ascii_case(&ctrl.config.channels[ch_idx].device_id);
                                                if ui.selectable_label(sel, &d.name).clicked() {
                                                    ctrl.config.channels[ch_idx].device_id = d.id.clone();
                                                    sync_ch = true;
                                                }
                                            }
                                        });
                                    ui.add_space(10.0);
                                    ui.label(
                                        RichText::new(if want_cap {
                                            "Audio is captured directly in low-latency WASAPI mode with full real-time C++20 AVX2 DSP & VST3 effects."
                                        } else {
                                            "Audio played to this endpoint is captured via WASAPI Loopback into this channel."
                                        })
                                        .size(12.0)
                                        .color(TEXT_MUTED),
                                    );
                                } else if src_type == 3 {
                                    ui.label(RichText::new("Built-in Soundboard Bus").size(13.5).strong());
                                    ui.add_space(6.0);
                                    ui.label(
                                        RichText::new("All pads triggered in the Soundboard tab route directly into this channel.")
                                            .size(12.0)
                                            .color(TEXT_MUTED),
                                    );
                                } else {
                                    ui.label(RichText::new("System Catch-All Bus").size(13.5).strong());
                                    ui.add_space(4.0);
                                    ui.label(
                                        RichText::new("Captures Windows system audio and any app not assigned to another channel.")
                                            .size(11.5)
                                            .color(TEXT_MUTED),
                                    );
                                    ui.add_space(8.0);
                                    let sys_ep = ctrl.usb_ch_endpoints.get(&ch_id).cloned().unwrap_or_default();
                                    let claimed: HashSet<String> = ctrl.config.channels.iter()
                                        .filter(|c| c.source_type == 0)
                                        .flat_map(|c| c.process_names.iter().map(|p| p.to_ascii_lowercase()))
                                        .collect();
                                    let mut sys_apps: Vec<(String, String, String, bool)> = Vec::new();
                                    let mut seen_sys = HashSet::new();
                                    for s in &ctrl.sessions {
                                        if s.process_name.is_empty() { continue; }
                                        let key = s.process_name.to_ascii_lowercase();
                                        let on_sys_sink = !sys_ep.is_empty() && s.endpoint_id.eq_ignore_ascii_case(&sys_ep) && s.is_active;
                                        let unclaimed = !claimed.contains(&key);
                                        if (on_sys_sink || unclaimed) && seen_sys.insert(key) {
                                            let disp = if s.display_name.is_empty() {
                                                s.process_name.trim_end_matches(".exe").to_string()
                                            } else {
                                                s.display_name.clone()
                                            };
                                            sys_apps.push((s.process_name.clone(), disp, s.exe_path.clone(), s.is_active));
                                        }
                                    }
                                    let app_channels: Vec<(i32, String)> = ctrl.config.channels.iter()
                                        .filter(|c| c.source_type == 0)
                                        .map(|c| (c.id, c.name.clone()))
                                        .collect();
                                    let mut move_req: Option<(String, i32)> = None;

                                    ScrollArea::vertical().max_height(215.0).show(ui, |ui| {
                                        if sys_apps.is_empty() {
                                            ui.label(RichText::new("No unassigned apps currently playing on System.").size(11.5).color(TEXT_MUTED));
                                        } else {
                                            for (proc_name, disp, exe_path, is_act) in &sys_apps {
                                                ui.horizontal(|ui| {
                                                    let (irect, _) = ui.allocate_exact_size(vec2(20.0, 20.0), Sense::hover());
                                                    if !exe_path.is_empty() {
                                                        if let Some(tex) = tex_cache.get_exe_icon(ui.ctx(), exe_path) {
                                                            ui.painter().image(tex.id(), irect, Rect::from_min_max(pos2(0.0, 0.0), pos2(1.0, 1.0)), Color32::WHITE);
                                                        } else {
                                                            draw_letter_icon(ui.painter(), irect, disp);
                                                        }
                                                    } else {
                                                        draw_letter_icon(ui.painter(), irect, disp);
                                                    }
                                                    ui.label(RichText::new(disp).size(12.5).color(if *is_act { TEXT_PRIMARY } else { TEXT_SECONDARY }));
                                                    if *is_act {
                                                        ui.label(RichText::new("• Playing").size(10.5).color(ACCENT_TEAL));
                                                    }
                                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                                        ui.menu_button("Move ▾", |ui| {
                                                            for (tid, tname) in &app_channels {
                                                                if ui.button(tname).clicked() {
                                                                    move_req = Some((proc_name.clone(), *tid));
                                                                    ui.close_menu();
                                                                }
                                                            }
                                                        });
                                                    });
                                                });
                                                ui.add_space(3.0);
                                            }
                                        }
                                    });
                                    if let Some((pname, tid)) = move_req {
                                        ctrl.assign_process_to_channel(&pname, tid);
                                    }
                                }
                            } else {
                                // Quick Audio Effects Tab (VST3 Plugins FIRST at top, followed by built-in AVX2 DSP)
                                ScrollArea::vertical().max_height(285.0).show(ui, |ui| {
                                    // 1. VST3 Plugins at the top!
                                    ui.horizontal(|ui| {
                                        ui.label(RichText::new("VST3 PLUGINS").size(10.5).strong().color(ACCENT_TEAL));
                                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                            if ui.small_button("+ Manage VST3").clicked() {
                                                action = Some(InspectorAction::OpenFullFxRack(ch_id));
                                                should_close = true;
                                            }
                                        });
                                    });
                                    ui.add_space(4.0);
                                    if ctrl.config.channels[ch_idx].vst_slots.is_empty() {
                                        egui::Frame::new()
                                            .fill(Color32::from_rgb(0x18, 0x18, 0x1B))
                                            .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                                            .corner_radius(CornerRadius::same(7))
                                            .inner_margin(vec2(10.0, 7.0))
                                            .show(ui, |ui| {
                                                ui.label(
                                                    RichText::new("No VST3 plugins loaded — click + Manage VST3 above.")
                                                        .size(11.5)
                                                        .color(TEXT_MUTED),
                                                );
                                            });
                                    } else {
                                        let ch_name_for_vst = ctrl.config.channels[ch_idx].name.clone();
                                        let mut vst_slots = ctrl.config.channels[ch_idx].vst_slots.clone();
                                        vst_slots.sort_by_key(|s| s.slot_index);
                                        for slot in &vst_slots {
                                            egui::Frame::new()
                                                .fill(Color32::from_rgb(0x1B, 0x1B, 0x1E))
                                                .stroke(Stroke::new(1.0_f32, if !slot.bypassed { ACCENT_TEAL.linear_multiply(0.35) } else { BORDER_SUBTLE }))
                                                .corner_radius(CornerRadius::same(7))
                                                .inner_margin(vec2(10.0, 6.0))
                                                .show(ui, |ui| {
                                                    ui.horizontal(|ui| {
                                                        let mut active = !slot.bypassed;
                                                        if toggle_switch(ui, &mut active).changed() {
                                                            if let Some(s) = ctrl.config.channels[ch_idx].vst_slots.iter_mut().find(|x| x.slot_index == slot.slot_index) {
                                                                s.bypassed = !active;
                                                            }
                                                            unsafe { bss_vst3_set_bypass(ch_id, slot.slot_index, (!active) as i32) };
                                                            ctrl.mark_dirty();
                                                        }
                                                        ui.vertical(|ui| {
                                                            ui.label(RichText::new(&slot.name).size(12.5).strong());
                                                            ui.label(RichText::new(&slot.vendor).size(10.5).color(TEXT_MUTED));
                                                        });
                                                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                                            if ui.small_button("UI").clicked() {
                                                                let title = to_wide_null(&format!("{} — {}", ch_name_for_vst, slot.name));
                                                                unsafe { bss_vst3_open_editor(ch_id, slot.slot_index, title.as_ptr()) };
                                                            }
                                                        });
                                                    });
                                                });
                                            ui.add_space(4.0);
                                        }
                                    }

                                    ui.add_space(8.0);
                                    ui.label(RichText::new("BUILT-IN AVX2 DSP").size(10.5).strong().color(TEXT_MUTED));
                                    ui.add_space(4.0);

                                    let d = &mut ctrl.config.channels[ch_idx].dsp;
                                    if quick_fx_row(ui, "Neural Voice Denoiser (DF3 AI)", &format!("{:.0}% DeepFilterNet 3 • {:.0} Hz HPF", d.noise_strength * 100.0, d.high_pass_hz), &mut d.noise_supp_enabled) { sync_dsp = true; }
                                    if quick_fx_row(ui, "Pro 8-Band Parametric EQ", "64-bit biquad + live RTA", &mut d.eq_enabled) { sync_dsp = true; }
                                    if quick_fx_row(ui, "Pro Broadcast Compressor", &format!("{:.0} dB • {:.1}:1 • SC {:.0} Hz", d.comp_threshold_db, d.comp_ratio, d.comp_sc_hpf_hz), &mut d.comp_enabled) { sync_dsp = true; }
                                    if quick_fx_row(ui, "Pro Split-Band De-Esser", &format!("{:.1} kHz • -{:.0} dB range", d.de_esser_freq_hz / 1000.0, d.de_esser_range_db), &mut d.de_esser_enabled) { sync_dsp = true; }
                                    if quick_fx_row(ui, "Noise Gate", &format!("{:.0} dB • {:.0} ms", d.gate_threshold_db, d.gate_release_ms), &mut d.gate_enabled) { sync_dsp = true; }
                                    if quick_fx_row(ui, "Clipguard Limiter", &format!("Ceiling {:.1} dB", d.limiter_ceiling_db), &mut d.limiter_enabled) { sync_dsp = true; }
                                });

                                ui.add_space(8.0);
                                ui.horizontal(|ui| {
                                    if ui.button("Copy FX").clicked() { ctrl.copy_fx_from(ch_id); }
                                    if ui.add_enabled(ctrl.copied_dsp.is_some(), egui::Button::new("Paste FX")).clicked() {
                                        ctrl.paste_fx_to(ch_id);
                                    }
                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                        if ui
                                            .add(egui::Button::new(RichText::new("Open Full FX Rack").color(Color32::from_rgb(0x0F, 0x17, 0x15)).strong()).fill(ACCENT_TEAL))
                                            .clicked()
                                        {
                                            action = Some(InspectorAction::OpenFullFxRack(ch_id));
                                            should_close = true;
                                        }
                                    });
                                });
                            }
                        });
                });
            });

            ui.add_space(12.0);
            // Bottom Footer: Remove Channel (two-step confirmation) | Close window
            ui.horizontal(|ui| {
                if state.confirm_delete {
                    if ui
                        .add(
                            egui::Button::new(RichText::new("Confirm Delete").color(Color32::WHITE).strong())
                                .fill(ACCENT_RED)
                                .corner_radius(CornerRadius::same(7)),
                        )
                        .clicked()
                    {
                        should_remove = true;
                    }
                    if ui.button("Cancel").clicked() {
                        state.confirm_delete = false;
                    }
                } else if ui
                    .add(
                        egui::Button::new(RichText::new("Remove channel").color(ACCENT_RED))
                            .fill(Color32::from_rgb(0x2D, 0x1B, 0x1D))
                            .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x5A, 0x28, 0x2E)))
                            .corner_radius(CornerRadius::same(7)),
                    )
                    .clicked()
                {
                    state.confirm_delete = true;
                }
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if ui
                        .add(
                            egui::Button::new(RichText::new("Close window").color(Color32::from_rgb(0x0F, 0x17, 0x15)).strong())
                                .fill(ACCENT_TEAL)
                                .min_size(vec2(106.0, 32.0)),
                        )
                        .clicked()
                    {
                        should_close = true;
                    }
                });
            });
        });

    if should_remove {
        ctrl.remove_channel(ch_id);
        *open = false;
    } else {
        if sync_ch { ctrl.sync_channel_to_engine(ch_id); }
        if sync_dsp { ctrl.sync_channel_dsp(ch_id); }
        if should_close { *open = false; }
    }
    action
}

fn quick_fx_row(ui: &mut Ui, title: &str, desc: &str, on: &mut bool) -> bool {
    let mut changed = false;
    egui::Frame::new()
        .fill(Color32::from_rgb(0x1B, 0x1B, 0x1D))
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .corner_radius(CornerRadius::same(7))
        .inner_margin(vec2(10.0, 6.0))
        .show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.vertical(|ui| {
                    ui.label(RichText::new(title).size(12.5).strong());
                    ui.label(RichText::new(desc).size(11.0).color(TEXT_MUTED));
                });
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if toggle_switch(ui, on).changed() {
                        changed = true;
                    }
                });
            });
        });
    ui.add_space(4.0);
    changed
}

fn draw_letter_icon(p: &egui::Painter, r: Rect, name: &str) {
    p.rect_filled(r, CornerRadius::same(4), Color32::from_rgb(0x33, 0x33, 0x38));
    let ch = name.chars().next().unwrap_or('?').to_ascii_uppercase().to_string();
    p.text(r.center(), egui::Align2::CENTER_CENTER, ch, egui::FontId::proportional(10.0), TEXT_PRIMARY);
}

fn app_picker_row(ui: &mut Ui, name: &str, exe_path: Option<&str>, tex_cache: &mut TextureCache) -> bool {
    let (rect, resp) = ui.allocate_exact_size(vec2(ui.available_width(), 26.0), Sense::click());
    if ui.is_rect_visible(rect) {
        if resp.hovered() {
            ui.painter().rect_filled(rect, CornerRadius::same(5), BG_ELEVATED);
        }
        let irect = Rect::from_min_size(pos2(rect.left() + 6.0, rect.center().y - 9.0), vec2(18.0, 18.0));
        if let Some(ep) = exe_path {
            if let Some(tex) = tex_cache.get_exe_icon(ui.ctx(), ep) {
                ui.painter().image(tex.id(), irect, Rect::from_min_max(pos2(0.0, 0.0), pos2(1.0, 1.0)), Color32::WHITE);
            } else {
                draw_letter_icon(ui.painter(), irect, name);
            }
        } else {
            draw_letter_icon(ui.painter(), irect, name);
        }
        ui.painter().text(pos2(irect.right() + 8.0, rect.center().y), egui::Align2::LEFT_CENTER, name, egui::FontId::proportional(12.5), TEXT_PRIMARY);
    }
    resp.clicked()
}
