use crate::config::{default_eq_bands, DspConfigModel, EqBandModel, VstSlotModel};
use crate::controller::AudioController;
use crate::ffi::{
    self, bss_channel_get_spectrum, bss_vst3_open_editor, bss_vst3_remove_from_channel, bss_vst3_set_bypass,
    to_wide_null, BSS_SPECTRUM_BINS,
};
use crate::theme::*;
use egui::{pos2, vec2, Align, Color32, CornerRadius, Layout, Pos2, Rect, RichText, ScrollArea, Sense, Stroke, StrokeKind, Ui};
use std::f32::consts::PI;

const BAND_COLORS: [Color32; 8] = [
    Color32::from_rgb(0xEF, 0x44, 0x44), // 1: Low Cut (Coral Red)
    Color32::from_rgb(0xF5, 0x9E, 0x0B), // 2: Low Shelf (Amber)
    Color32::from_rgb(0xEA, 0xB3, 0x08), // 3: Low-Mid (Gold)
    Color32::from_rgb(0x22, 0xC5, 0x5E), // 4: Mid (Emerald)
    Color32::from_rgb(0x1A, 0xD1, 0xA5), // 5: Upper-Mid (Mint Teal)
    Color32::from_rgb(0x38, 0xBD, 0xF8), // 6: Presence (Sky)
    Color32::from_rgb(0x81, 0x8C, 0xF8), // 7: High Shelf (Indigo)
    Color32::from_rgb(0xC0, 0x84, 0xFC), // 8: High Cut (Violet)
];

const FILTER_TYPE_NAMES: &[(&str, i32)] = &[
    ("Low Shelf", 0),
    ("Bell / Peak", 1),
    ("High Shelf", 2),
    ("Low Cut 12 dB", 3),
    ("High Cut 12 dB", 4),
    ("Low Cut 24 dB", 5),
    ("Notch", 6),
];

pub struct FxRackState {
    pub channel_id: i32,
    pub selected_vst_idx: usize,
    pub selected_band: usize,
    pub dragging_band: Option<usize>,
    pub status_msg: String,
    pub spectrum_bins: [f32; BSS_SPECTRUM_BINS],
}

impl FxRackState {
    pub fn new(channel_id: i32) -> Self {
        Self {
            channel_id,
            selected_vst_idx: 0,
            selected_band: 2,
            dragging_band: None,
            status_msg: String::new(),
            spectrum_bins: [-90.0; BSS_SPECTRUM_BINS],
        }
    }
}

pub fn render_fx_rack_modal(
    ctx: &egui::Context,
    ctrl: &mut AudioController,
    state: &mut FxRackState,
    open: &mut bool,
) {
    ctrl.start_vst3_scan(false);

    let ch_id = state.channel_id;
    let Some(ch_idx) = ctrl.config.channels.iter().position(|c| c.id == ch_id) else {
        *open = false;
        return;
    };

    // Ensure saved 5-band configs seamlessly upgrade to 8 Pro EQ bands
    ctrl.config.channels[ch_idx].dsp.ensure_eight_bands();

    // Poll live 64-band RTA spectrum (demand-driven: engine powers down FFT when closed!)
    unsafe {
        bss_channel_get_spectrum(ch_id, state.spectrum_bins.as_mut_ptr(), BSS_SPECTRUM_BINS as i32);
    }

    let ch_name = ctrl.config.channels[ch_idx].name.clone();
    let meters = ctrl.channel_meters.get(&ch_id).copied().unwrap_or_default();
    let sample_rate = (ctrl.config.settings.sample_rate as f32).clamp(44100.0, 192000.0);
    let modal_sz = clamp_modal_size(ctx, vec2(960.0, 740.0));

    let mut close_clicked = false;
    let mut dsp_changed = false;

    egui::Window::new(format!("{} — Pro Audio Effects Studio", ch_name))
        .id(egui::Id::new("bss_fx_rack_modal"))
        .collapsible(false)
        .resizable(true)
        .default_size(modal_sz)
        .max_size(ctx.screen_rect().size() - vec2(24.0, 24.0))
        .anchor(egui::Align2::CENTER_CENTER, vec2(0.0, 0.0))
        .open(open)
        .show(ctx, |ui| {
            // --- Header Bar ---
            ui.horizontal(|ui| {
                ui.vertical(|ui| {
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(format!("{} — Audio Effects", ch_name)).size(18.0).strong());
                        draw_clip_led(ui, meters.is_clipping != 0);
                    });
                    let gate_txt = if !ctrl.config.channels[ch_idx].dsp.gate_enabled {
                        "Off"
                    } else if meters.gate_open != 0 {
                        "Open"
                    } else {
                        "Closed"
                    };
                    egui::Frame::new()
                        .fill(Color32::from_rgb(0x16, 0x26, 0x22))
                        .stroke(Stroke::new(1.0_f32, ACCENT_TEAL.linear_multiply(0.3)))
                        .corner_radius(CornerRadius::same(10))
                        .inner_margin(vec2(10.0, 3.0))
                        .show(ui, |ui| {
                            ui.label(
                                RichText::new(format!(
                                    "Gate: {}  |  De-Ess: {:.1} dB  |  Comp GR: {:.1} dB  |  Lim GR: {:.1} dB",
                                    gate_txt, meters.de_esser_gain_red_db, meters.comp_gain_red_db, meters.limiter_gain_red_db
                                ))
                                .size(11.5)
                                .color(ACCENT_TEAL),
                            );
                        });
                });

                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    ui.label(RichText::new("Bypass All").size(12.0).color(TEXT_SECONDARY));
                    if toggle_switch(ui, &mut ctrl.config.channels[ch_idx].dsp.master_bypass).changed() {
                        dsp_changed = true;
                    }
                    ui.add_space(6.0);

                    egui::ComboBox::from_id_salt("fx_quick_presets")
                        .selected_text("Apply Studio Chain...")
                        .width(165.0)
                        .show_ui(ui, |ui| {
                            if ui.selectable_label(false, "Broadcast Voice Pro").clicked() {
                                apply_preset(&mut ctrl.config.channels[ch_idx].dsp, 1);
                                dsp_changed = true;
                            }
                            if ui.selectable_label(false, "Clean Mic (DF3 + De-Ess)").clicked() {
                                apply_preset(&mut ctrl.config.channels[ch_idx].dsp, 2);
                                dsp_changed = true;
                            }
                            if ui.selectable_label(false, "Warm Podcast Studio").clicked() {
                                apply_preset(&mut ctrl.config.channels[ch_idx].dsp, 3);
                                dsp_changed = true;
                            }
                            if ui.selectable_label(false, "Music Bass & Sparkle").clicked() {
                                apply_preset(&mut ctrl.config.channels[ch_idx].dsp, 4);
                                dsp_changed = true;
                            }
                            ui.separator();
                            if ui.selectable_label(false, "Reset All Flat").clicked() {
                                ctrl.config.channels[ch_idx].dsp = DspConfigModel::default();
                                dsp_changed = true;
                            }
                        });

                    let can_paste = ctrl.copied_dsp.is_some();
                    if ui.add_enabled(can_paste, egui::Button::new("Paste")).clicked() {
                        ctrl.paste_fx_to(ch_id);
                    }
                    if ui.button("Copy").clicked() {
                        ctrl.copy_fx_from(ch_id);
                    }
                });
            });

            ui.add_space(10.0);

            let scroll_h = (modal_sz.y - 125.0).max(200.0);
            ScrollArea::vertical().max_height(scroll_h).show(ui, |ui| {
                // =========================================================================
                // 1. THIRD-PARTY VST3 PLUGIN RACK (TOP OF PANEL — 4 slots)
                // =========================================================================
                let vst_count = ctrl.config.channels[ch_idx].vst_slots.len();
                egui::Frame::new()
                    .fill(BG_CARD)
                    .stroke(Stroke::new(1.0_f32, if vst_count > 0 { ACCENT_TEAL.linear_multiply(0.42) } else { BORDER_SUBTLE }))
                    .corner_radius(CornerRadius::same(10))
                    .inner_margin(12.0)
                    .show(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new("VST3 Plugins").size(14.5).strong());
                            pill_badge(
                                ui,
                                &format!("{}/4 slots", vst_count),
                                if vst_count > 0 { Color32::from_rgb(0x18, 0x2D, 0x27) } else { Color32::from_rgb(0x22, 0x22, 0x26) },
                                if vst_count > 0 { ACCENT_TEAL } else { TEXT_MUTED },
                            );
                            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                let scanned_list = ctrl.scanned_vsts.clone();
                                if ui
                                    .add(
                                        egui::Button::new(RichText::new("+ Add").color(Color32::from_rgb(0x0F, 0x17, 0x15)).strong())
                                            .fill(ACCENT_TEAL)
                                            .corner_radius(CornerRadius::same(6)),
                                    )
                                    .clicked()
                                {
                                    if let Some(ref list) = scanned_list {
                                        if !list.is_empty() {
                                            let safe_idx = state.selected_vst_idx.min(list.len() - 1);
                                            state.selected_vst_idx = safe_idx;
                                            let v = &list[safe_idx];
                                            let free_slot = (0..4).find(|&s| !ctrl.config.channels[ch_idx].vst_slots.iter().any(|x| x.slot_index == s));
                                            if let Some(fs) = free_slot {
                                                if ffi::vst3_add(ch_id, fs, &v.path, &v.cid) {
                                                    let init_state = ffi::vst3_get_state(ch_id, fs);
                                                    ctrl.config.channels[ch_idx].vst_slots.push(VstSlotModel {
                                                        slot_index: fs,
                                                        name: v.name.clone(),
                                                        vendor: v.vendor.clone(),
                                                        path: v.path.clone(),
                                                        class_id_hex: v.cid.clone(),
                                                        bypassed: false,
                                                        state_b64: init_state,
                                                    });
                                                    ctrl.mark_dirty();
                                                    state.status_msg = format!("Loaded '{}'", v.name);
                                                } else {
                                                    state.status_msg = format!("Could not initialize '{}'", v.name);
                                                }
                                            } else {
                                                state.status_msg = "Maximum 4 VST3 plugin slots per channel.".into();
                                            }
                                        }
                                    }
                                }

                                if ui.add(egui::Button::new(RichText::new("Scan VST3").size(12.0)).corner_radius(CornerRadius::same(6))).clicked() {
                                    ctrl.start_vst3_scan(true);
                                }

                                let cur_label = match &scanned_list {
                                    None => "Scanning VST3 plugins...".to_string(),
                                    Some(l) if l.is_empty() => "No VST3 plugins found".to_string(),
                                    Some(l) => {
                                        let i = state.selected_vst_idx.min(l.len() - 1);
                                        format!("{} ({})", l[i].name, l[i].vendor)
                                    }
                                };
                                egui::ComboBox::from_id_salt("vst3_picker_combo")
                                    .selected_text(cur_label)
                                    .width(250.0)
                                    .show_ui(ui, |ui| {
                                        if let Some(ref list) = scanned_list {
                                            for (idx, v) in list.iter().enumerate() {
                                                if ui.selectable_label(state.selected_vst_idx == idx, format!("{} ({})", v.name, v.vendor)).clicked() {
                                                    state.selected_vst_idx = idx;
                                                }
                                            }
                                        }
                                    });
                            });
                        });

                        if !state.status_msg.is_empty() {
                            ui.add_space(4.0);
                            ui.label(RichText::new(&state.status_msg).size(11.5).color(ACCENT_TEAL));
                        }
                        ui.add_space(8.0);

                        let mut slots = ctrl.config.channels[ch_idx].vst_slots.clone();
                        slots.sort_by_key(|s| s.slot_index);
                        if slots.is_empty() {
                            egui::Frame::new()
                                .fill(Color32::from_rgb(0x18, 0x18, 0x1B))
                                .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x28, 0x28, 0x2E)))
                                .corner_radius(CornerRadius::same(7))
                                .inner_margin(vec2(12.0, 8.0))
                                .show(ui, |ui| {
                                    ui.label(
                                        RichText::new("No VST3 plugins loaded. Pick a scanned plugin above and click + Add, or use the Pro built-in suite below.")
                                            .size(12.0)
                                            .color(TEXT_MUTED),
                                    );
                                });
                        } else {
                            let mut swap_pair: Option<(usize, usize)> = None;
                            let mut remove_slot: Option<i32> = None;
                            for (idx, slot) in slots.iter().enumerate() {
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
                                            ui.add_space(4.0);
                                            ui.vertical(|ui| {
                                                ui.label(RichText::new(&slot.name).size(12.5).strong().color(if !slot.bypassed { TEXT_PRIMARY } else { TEXT_MUTED }));
                                                ui.label(RichText::new(&slot.vendor).size(10.5).color(TEXT_MUTED));
                                            });
                                            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                                if ui
                                                    .add(
                                                        egui::Button::new(RichText::new("Remove").size(11.5).color(ACCENT_RED))
                                                            .fill(Color32::from_rgb(0x2B, 0x19, 0x1C))
                                                            .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x52, 0x26, 0x2A)))
                                                            .corner_radius(CornerRadius::same(5)),
                                                    )
                                                    .clicked()
                                                {
                                                    remove_slot = Some(slot.slot_index);
                                                }
                                                if ui.add(egui::Button::new(RichText::new("Open UI").size(11.5)).corner_radius(CornerRadius::same(5))).clicked() {
                                                    let title = to_wide_null(&format!("{} — {}", ch_name, slot.name));
                                                    unsafe { bss_vst3_open_editor(ch_id, slot.slot_index, title.as_ptr()) };
                                                    ctrl.mark_dirty();
                                                }
                                                if ui.add_enabled(idx + 1 < slots.len(), egui::Button::new(RichText::new("Down").size(11.0)).corner_radius(CornerRadius::same(5))).clicked() {
                                                    swap_pair = Some((idx, idx + 1));
                                                }
                                                if ui.add_enabled(idx > 0, egui::Button::new(RichText::new("Up").size(11.0)).corner_radius(CornerRadius::same(5))).clicked() {
                                                    swap_pair = Some((idx - 1, idx));
                                                }
                                            });
                                        });
                                    });
                                ui.add_space(4.0);
                            }

                            if let Some(si) = remove_slot {
                                unsafe { bss_vst3_remove_from_channel(ch_id, si) };
                                ctrl.config.channels[ch_idx].vst_slots.retain(|x| x.slot_index != si);
                                ctrl.mark_dirty();
                            } else if let Some((a, b)) = swap_pair {
                                let mut sa = slots[a].clone();
                                let mut sb = slots[b].clone();
                                // Preserve live VST3 knob/preset state across slot reorder!
                                let live_a = ffi::vst3_get_state(ch_id, sa.slot_index);
                                if !live_a.is_empty() { sa.state_b64 = live_a; }
                                let live_b = ffi::vst3_get_state(ch_id, sb.slot_index);
                                if !live_b.is_empty() { sb.state_b64 = live_b; }
                                unsafe {
                                    bss_vst3_remove_from_channel(ch_id, sa.slot_index);
                                    bss_vst3_remove_from_channel(ch_id, sb.slot_index);
                                }
                                let a_ok = ffi::vst3_add(ch_id, sb.slot_index, &sa.path, &sa.class_id_hex);
                                if a_ok {
                                    if !sa.state_b64.is_empty() { ffi::vst3_set_state(ch_id, sb.slot_index, &sa.state_b64); }
                                    unsafe { bss_vst3_set_bypass(ch_id, sb.slot_index, sa.bypassed as i32) };
                                }
                                let b_ok = ffi::vst3_add(ch_id, sa.slot_index, &sb.path, &sb.class_id_hex);
                                if b_ok {
                                    if !sb.state_b64.is_empty() { ffi::vst3_set_state(ch_id, sa.slot_index, &sb.state_b64); }
                                    unsafe { bss_vst3_set_bypass(ch_id, sa.slot_index, sb.bypassed as i32) };
                                }
                                // Reconcile config strictly with slots that successfully re-initialized
                                let old_a_slot = sa.slot_index;
                                let old_b_slot = sb.slot_index;
                                ctrl.config.channels[ch_idx].vst_slots.retain(|x| {
                                    if x.slot_index == old_a_slot {
                                        a_ok
                                    } else if x.slot_index == old_b_slot {
                                        b_ok
                                    } else {
                                        true
                                    }
                                });
                                for x in &mut ctrl.config.channels[ch_idx].vst_slots {
                                    if x.slot_index == old_a_slot && a_ok {
                                        x.slot_index = old_b_slot;
                                        x.state_b64 = sa.state_b64.clone();
                                    } else if x.slot_index == old_b_slot && b_ok {
                                        x.slot_index = old_a_slot;
                                        x.state_b64 = sb.state_b64.clone();
                                    }
                                }
                                if !a_ok || !b_ok {
                                    state.status_msg = "A VST3 plugin failed to reload during reorder and was unloaded.".into();
                                }
                                ctrl.mark_dirty();
                            }
                        }
                    });

                ui.add_space(10.0);

                // =========================================================================
                // 2. PRO 8-BAND 64-BIT PARAMETRIC EQ + LIVE 64-BAND RTA SPECTRUM
                // =========================================================================
                let eq_on = ctrl.config.channels[ch_idx].dsp.eq_enabled;
                egui::Frame::new()
                    .fill(BG_CARD)
                    .stroke(Stroke::new(1.0_f32, if eq_on { ACCENT_TEAL.linear_multiply(0.45) } else { BORDER_SUBTLE }))
                    .corner_radius(CornerRadius::same(10))
                    .inner_margin(12.0)
                    .show(ui, |ui| {
                        let d = &mut ctrl.config.channels[ch_idx].dsp;
                        ui.horizontal(|ui| {
                            if toggle_switch(ui, &mut d.eq_enabled).changed() {
                                dsp_changed = true;
                            }
                            ui.label(RichText::new("Pro 8-Band Parametric EQ").size(14.0).strong());
                            pill_badge(ui, "64-BIT · LIVE RTA", Color32::from_rgb(0x16, 0x2B, 0x25), ACCENT_TEAL);

                            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                if chip_btn(ui, "Flat", false).clicked() {
                                    d.eq_bands = default_eq_bands();
                                    dsp_changed = true;
                                }
                                if chip_btn(ui, "De-Mud", false).clicked() {
                                    apply_eq_preset(&mut d.eq_bands, 3);
                                    d.eq_enabled = true;
                                    dsp_changed = true;
                                }
                                if chip_btn(ui, "Radio Warmth", false).clicked() {
                                    apply_eq_preset(&mut d.eq_bands, 2);
                                    d.eq_enabled = true;
                                    dsp_changed = true;
                                }
                                if chip_btn(ui, "Broadcast Clarity", false).clicked() {
                                    apply_eq_preset(&mut d.eq_bands, 1);
                                    d.eq_enabled = true;
                                    dsp_changed = true;
                                }
                            });
                        });
                        ui.add_space(8.0);

                        let active = d.eq_enabled && !d.master_bypass;
                        if draw_pro_eq_curve(
                            ui,
                            &mut d.eq_bands,
                            &state.spectrum_bins,
                            sample_rate,
                            active,
                            &mut state.selected_band,
                            &mut state.dragging_band,
                        ) {
                            if !d.eq_enabled {
                                d.eq_enabled = true;
                            }
                            dsp_changed = true;
                        }

                        ui.add_space(8.0);

                        // Selected Band Precision Inspector Strip
                        let sel = state.selected_band.min(d.eq_bands.len().saturating_sub(1));
                        state.selected_band = sel;
                        let band_col = BAND_COLORS[sel % BAND_COLORS.len()];
                        egui::Frame::new()
                            .fill(Color32::from_rgb(0x16, 0x16, 0x19))
                            .stroke(Stroke::new(1.0_f32, band_col.linear_multiply(0.45)))
                            .corner_radius(CornerRadius::same(8))
                            .inner_margin(vec2(10.0, 7.0))
                            .show(ui, |ui| {
                                // Band selector pills 1..8 (wraps cleanly on narrow windows)
                                ui.horizontal_wrapped(|ui| {
                                    for i in 0..d.eq_bands.len() {
                                        let bc = BAND_COLORS[i % BAND_COLORS.len()];
                                        let is_sel = i == sel;
                                        let b_on = d.eq_bands[i].enabled;
                                        let fill = if is_sel {
                                            bc.linear_multiply(0.28)
                                        } else if b_on {
                                            Color32::from_rgb(0x21, 0x21, 0x26)
                                        } else {
                                            Color32::from_rgb(0x1A, 0x1A, 0x1D)
                                        };
                                        let fg = if is_sel { Color32::WHITE } else if b_on { bc } else { TEXT_MUTED };
                                        let brd = if is_sel { bc } else { BORDER_SUBTLE };
                                        if ui
                                            .add(
                                                egui::Button::new(RichText::new(format!("{}", i + 1)).size(11.0).strong().color(fg))
                                                    .fill(fill)
                                                    .stroke(Stroke::new(1.0_f32, brd))
                                                    .corner_radius(CornerRadius::same(5))
                                                    .min_size(vec2(24.0, 22.0)),
                                            )
                                            .clicked()
                                        {
                                            state.selected_band = i;
                                        }
                                    }

                                    ui.add_space(8.0);
                                    let b = &mut d.eq_bands[sel];
                                    if toggle_switch(ui, &mut b.enabled).changed() {
                                        dsp_changed = true;
                                    }

                                    let cur_type_lbl = FILTER_TYPE_NAMES
                                        .iter()
                                        .find(|&&(_, ft)| ft == b.filter_type)
                                        .map(|&(n, _)| n)
                                        .unwrap_or("Bell / Peak");
                                    egui::ComboBox::from_id_salt("eq_band_type_combo")
                                        .selected_text(cur_type_lbl)
                                        .width(118.0)
                                        .show_ui(ui, |ui| {
                                            for &(lbl, ft) in FILTER_TYPE_NAMES {
                                                if ui.selectable_label(b.filter_type == ft, lbl).clicked() {
                                                    b.filter_type = ft;
                                                    b.enabled = true;
                                                    dsp_changed = true;
                                                }
                                            }
                                        });

                                    ui.add_space(6.0);
                                    ui.label(RichText::new("Freq").size(11.0).color(TEXT_MUTED));
                                    let freq_spd = (b.frequency_hz * 0.015).max(1.0);
                                    if ui
                                        .add(
                                            egui::DragValue::new(&mut b.frequency_hz)
                                                .range(20.0..=20000.0)
                                                .speed(freq_spd)
                                                .suffix(" Hz")
                                                .max_decimals(0),
                                        )
                                        .changed()
                                    {
                                        b.enabled = true;
                                        dsp_changed = true;
                                    }

                                    let has_gain = b.filter_type <= 2;
                                    ui.add_enabled_ui(has_gain, |ui| {
                                        ui.label(RichText::new("Gain").size(11.0).color(TEXT_MUTED));
                                        if ui
                                            .add(
                                                egui::DragValue::new(&mut b.gain_db)
                                                    .range(-15.0..=15.0)
                                                    .speed(0.1)
                                                    .suffix(" dB")
                                                    .max_decimals(1),
                                            )
                                            .changed()
                                        {
                                            b.enabled = true;
                                            dsp_changed = true;
                                        }
                                    });

                                    let has_q = b.filter_type != 5;
                                    ui.add_enabled_ui(has_q, |ui| {
                                        ui.label(RichText::new("Q").size(11.0).color(TEXT_MUTED));
                                        if ui
                                            .add(
                                                egui::DragValue::new(&mut b.q)
                                                    .range(0.3..=16.0)
                                                    .speed(0.05)
                                                    .max_decimals(2),
                                            )
                                            .changed()
                                        {
                                            dsp_changed = true;
                                        }
                                    });

                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                        if ui.small_button("Reset").clicked() {
                                            b.gain_db = 0.0;
                                            b.q = if b.filter_type == 1 { 1.2 } else { 0.71 };
                                            dsp_changed = true;
                                        }
                                    });
                                });
                            });
                    });

                ui.add_space(10.0);

                // =========================================================================
                // 3. PRO BROADCAST COMPRESSOR & PRO SPLIT-BAND DE-ESSER (2-COLUMN STUDIO ROW)
                // =========================================================================
                ui.columns(2, |cols| {
                    // --- Left: Pro Broadcast Compressor ---
                    let comp_on = ctrl.config.channels[ch_idx].dsp.comp_enabled;
                    egui::Frame::new()
                        .fill(BG_CARD)
                        .stroke(Stroke::new(1.0_f32, if comp_on { ACCENT_TEAL.linear_multiply(0.45) } else { BORDER_SUBTLE }))
                        .corner_radius(CornerRadius::same(10))
                        .inner_margin(12.0)
                        .show(&mut cols[0], |ui| {
                            let d = &mut ctrl.config.channels[ch_idx].dsp;
                            ui.horizontal(|ui| {
                                if toggle_switch(ui, &mut d.comp_enabled).changed() { dsp_changed = true; }
                                ui.label(RichText::new("Pro Compressor").size(13.5).strong());
                                pill_badge(ui, "RMS · SC HPF", Color32::from_rgb(0x16, 0x2B, 0x25), ACCENT_TEAL);
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    if chip_btn(ui, "Parallel", false).clicked() {
                                        d.comp_enabled = true;
                                        d.comp_threshold_db = -26.0; d.comp_ratio = 6.0; d.comp_attack_ms = 4.0;
                                        d.comp_release_ms = 90.0; d.comp_knee_db = 4.0; d.comp_sc_hpf_hz = 100.0;
                                        d.comp_lookahead_ms = 2.0; d.comp_mix = 0.55; d.comp_auto_makeup = true; d.comp_makeup_db = 0.0;
                                        dsp_changed = true;
                                    }
                                    if chip_btn(ui, "Broadcast", false).clicked() {
                                        d.comp_enabled = true;
                                        d.comp_threshold_db = -20.0; d.comp_ratio = 3.5; d.comp_attack_ms = 6.0;
                                        d.comp_release_ms = 110.0; d.comp_knee_db = 6.0; d.comp_sc_hpf_hz = 95.0;
                                        d.comp_lookahead_ms = 2.5; d.comp_mix = 1.0; d.comp_auto_makeup = true; d.comp_makeup_db = 0.0;
                                        dsp_changed = true;
                                    }
                                    if chip_btn(ui, "Smooth", false).clicked() {
                                        d.comp_enabled = true;
                                        d.comp_threshold_db = -18.0; d.comp_ratio = 2.5; d.comp_attack_ms = 12.0;
                                        d.comp_release_ms = 150.0; d.comp_knee_db = 8.0; d.comp_sc_hpf_hz = 85.0;
                                        d.comp_lookahead_ms = 2.0; d.comp_mix = 1.0; d.comp_auto_makeup = false; d.comp_makeup_db = 2.0;
                                        dsp_changed = true;
                                    }
                                });
                            });
                            ui.add_space(8.0);

                            // Live Transfer Curve + Vertical Gain Reduction Bar
                            draw_compressor_visual(
                                ui,
                                d.comp_threshold_db,
                                d.comp_ratio,
                                d.comp_knee_db,
                                meters.comp_input_db,
                                meters.comp_gain_red_db,
                                d.comp_enabled && !d.master_bypass,
                            );
                            ui.add_space(8.0);

                            // Compact 2-column Pro Compressor Parameters
                            ui.columns(2, |c2| {
                                if labeled_slider(&mut c2[0], "Threshold", &mut d.comp_threshold_db, -48.0..=0.0, |v| format!("{:.1} dB", v)) { dsp_changed = true; }
                                if labeled_slider(&mut c2[0], "Ratio", &mut d.comp_ratio, 1.0..=20.0, |v| format!("{:.1}:1", v)) { dsp_changed = true; }
                                if labeled_slider(&mut c2[0], "Knee", &mut d.comp_knee_db, 0.0..=12.0, |v| format!("{:.1} dB", v)) { dsp_changed = true; }
                                if labeled_slider(&mut c2[0], "Attack", &mut d.comp_attack_ms, 0.5..=80.0, |v| format!("{:.1} ms", v)) { dsp_changed = true; }
                                if labeled_slider(&mut c2[0], "Release", &mut d.comp_release_ms, 15.0..=600.0, |v| format!("{:.0} ms", v)) { dsp_changed = true; }

                                if labeled_slider(&mut c2[1], "Makeup", &mut d.comp_makeup_db, -6.0..=20.0, |v| if v >= 0.0 { format!("+{:.1} dB", v) } else { format!("{:.1} dB", v) }) { dsp_changed = true; }
                                if labeled_slider(&mut c2[1], "Sidechain HPF", &mut d.comp_sc_hpf_hz, 20.0..=250.0, |v| if v <= 20.5 { "Off".into() } else { format!("{:.0} Hz", v) }) { dsp_changed = true; }
                                if labeled_slider(&mut c2[1], "Lookahead", &mut d.comp_lookahead_ms, 0.0..=5.0, |v| format!("{:.1} ms", v)) { dsp_changed = true; }
                                if labeled_slider(&mut c2[1], "Parallel Mix", &mut d.comp_mix, 0.0..=1.0, |v| format!("{:.0}%", v * 100.0)) { dsp_changed = true; }
                                c2[1].add_space(2.0);
                                c2[1].horizontal(|ui| {
                                    if toggle_switch(ui, &mut d.comp_auto_makeup).changed() { dsp_changed = true; }
                                    ui.label(RichText::new("Auto-Makeup").size(12.0).color(TEXT_SECONDARY));
                                });
                            });
                        });

                    // --- Right: Pro Split-Band Relative De-Esser ---
                    let de_on = ctrl.config.channels[ch_idx].dsp.de_esser_enabled;
                    egui::Frame::new()
                        .fill(BG_CARD)
                        .stroke(Stroke::new(1.0_f32, if de_on { ACCENT_TEAL.linear_multiply(0.45) } else { BORDER_SUBTLE }))
                        .corner_radius(CornerRadius::same(10))
                        .inner_margin(12.0)
                        .show(&mut cols[1], |ui| {
                            let d = &mut ctrl.config.channels[ch_idx].dsp;
                            ui.horizontal(|ui| {
                                if toggle_switch(ui, &mut d.de_esser_enabled).changed() { dsp_changed = true; }
                                ui.label(RichText::new("Pro De-Esser").size(13.5).strong());
                                pill_badge(
                                    ui,
                                    if d.de_esser_split_band { "SPLIT-BAND" } else { "WIDEBAND" },
                                    Color32::from_rgb(0x16, 0x2B, 0x25),
                                    ACCENT_TEAL,
                                );
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    if chip_btn(ui, "Harsh 5.2k", false).clicked() {
                                        d.de_esser_enabled = true;
                                        d.de_esser_freq_hz = 5200.0; d.de_esser_thresh_db = -26.0;
                                        d.de_esser_range_db = 14.0; d.de_esser_bandwidth_q = 1.8; d.de_esser_split_band = true;
                                        dsp_changed = true;
                                    }
                                    if chip_btn(ui, "Bright 7.2k", false).clicked() {
                                        d.de_esser_enabled = true;
                                        d.de_esser_freq_hz = 7200.0; d.de_esser_thresh_db = -24.0;
                                        d.de_esser_range_db = 11.0; d.de_esser_bandwidth_q = 2.2; d.de_esser_split_band = true;
                                        dsp_changed = true;
                                    }
                                    if chip_btn(ui, "Male 6.0k", false).clicked() {
                                        d.de_esser_enabled = true;
                                        d.de_esser_freq_hz = 6000.0; d.de_esser_thresh_db = -24.0;
                                        d.de_esser_range_db = 12.0; d.de_esser_bandwidth_q = 2.0; d.de_esser_split_band = true;
                                        dsp_changed = true;
                                    }
                                });
                            });
                            ui.add_space(8.0);

                            // Live Sibilance Band Visualizer + Live De-Esser GR Bar
                            draw_deesser_visual(
                                ui,
                                d.de_esser_freq_hz,
                                d.de_esser_bandwidth_q,
                                d.de_esser_range_db,
                                meters.de_esser_gain_red_db,
                                sample_rate,
                                d.de_esser_enabled && !d.master_bypass,
                                d.de_esser_listen,
                            );
                            ui.add_space(8.0);

                            // Mode & Sibilance Audition Strip
                            ui.horizontal(|ui| {
                                if chip_btn(ui, "Split-Band", d.de_esser_split_band).clicked() {
                                    d.de_esser_split_band = true;
                                    dsp_changed = true;
                                }
                                if chip_btn(ui, "Wideband", !d.de_esser_split_band).clicked() {
                                    d.de_esser_split_band = false;
                                    dsp_changed = true;
                                }
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    let listen_fill = if d.de_esser_listen { Color32::from_rgb(0x3D, 0x2B, 0x12) } else { BG_ELEVATED };
                                    let listen_brd = if d.de_esser_listen { ACCENT_AMBER } else { BORDER_SUBTLE };
                                    let listen_fg = if d.de_esser_listen { ACCENT_AMBER } else { TEXT_SECONDARY };
                                    if ui
                                        .add(
                                            egui::Button::new(RichText::new(if d.de_esser_listen { "Listening (S-Band)" } else { "Listen Sibilance" }).size(11.0).color(listen_fg))
                                                .fill(listen_fill)
                                                .stroke(Stroke::new(1.0_f32, listen_brd))
                                                .corner_radius(CornerRadius::same(6)),
                                        )
                                        .on_hover_text("Audition ONLY the detected sibilance band while sweeping Center Frequency")
                                        .clicked()
                                    {
                                        d.de_esser_listen = !d.de_esser_listen;
                                        if d.de_esser_listen { d.de_esser_enabled = true; }
                                        dsp_changed = true;
                                    }
                                });
                            });
                            ui.add_space(8.0);

                            if labeled_slider(ui, "Center Frequency", &mut d.de_esser_freq_hz, 3500.0..=10500.0, |v| format!("{:.1} kHz", v / 1000.0)) { dsp_changed = true; }
                            if labeled_slider(ui, "Threshold", &mut d.de_esser_thresh_db, -45.0..=-5.0, |v| format!("{:.1} dB", v)) { dsp_changed = true; }
                            if labeled_slider(ui, "Max Attenuation Range", &mut d.de_esser_range_db, 2.0..=20.0, |v| format!("-{:.1} dB", v)) { dsp_changed = true; }
                            if labeled_slider(ui, "Bandwidth (Q)", &mut d.de_esser_bandwidth_q, 0.7..=5.0, |v| format!("{:.2}", v)) { dsp_changed = true; }
                        });
                });

                ui.add_space(10.0);

                // =========================================================================
                // 4. NEURAL VOICE DENOISER (DEEPFILTERNET 3) & GATE / CLIPGUARD / TRIM
                // =========================================================================
                ui.columns(2, |cols| {
                    // Left: DeepFilterNet 3 Neural Voice Denoiser
                    let ns_on = ctrl.config.channels[ch_idx].dsp.noise_supp_enabled;
                    egui::Frame::new()
                        .fill(BG_CARD)
                        .stroke(Stroke::new(1.0_f32, if ns_on { ACCENT_TEAL.linear_multiply(0.45) } else { BORDER_SUBTLE }))
                        .corner_radius(CornerRadius::same(10))
                        .inner_margin(12.0)
                        .show(&mut cols[0], |ui| {
                            let d = &mut ctrl.config.channels[ch_idx].dsp;
                            ui.horizontal(|ui| {
                                if toggle_switch(ui, &mut d.noise_supp_enabled).changed() { dsp_changed = true; }
                                ui.label(RichText::new("Neural Voice Denoiser").size(13.5).strong());
                                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                    pill_badge(ui, "DeepFilterNet 3", Color32::from_rgb(0x16, 0x2B, 0x25), ACCENT_TEAL);
                                });
                            });
                            ui.label(
                                RichText::new("48 kHz complex Deep Filtering + post-filter: strips background noise while you talk (~0.2% CPU).")
                                    .size(11.0)
                                    .color(TEXT_MUTED),
                            );
                            ui.add_space(6.0);
                            if labeled_slider(ui, "Neural Suppression Strength", &mut d.noise_strength, 0.0..=1.0, |v| format!("{:.0}%", v * 100.0)) {
                                dsp_changed = true;
                            }
                            ui.horizontal(|ui| {
                                ui.label(RichText::new("Quick Presets:").size(11.0).color(TEXT_MUTED));
                                for (lbl, val) in [("Light 50%", 0.50f32), ("Studio 85%", 0.85f32), ("Max 100%", 1.00f32)] {
                                    let active = (d.noise_strength - val).abs() < 0.03;
                                    if chip_btn(ui, lbl, active).clicked() {
                                        d.noise_strength = val;
                                        d.noise_supp_enabled = true;
                                        dsp_changed = true;
                                    }
                                }
                            });
                            ui.add_space(6.0);
                            if labeled_slider(ui, "High-Pass Rumble Filter", &mut d.high_pass_hz, 20.0..=250.0, |v| format!("{:.0} Hz", v)) {
                                dsp_changed = true;
                            }
                        });

                    // Right: Noise Gate + Clipguard Limiter + Input Trim
                    egui::Frame::new()
                        .fill(BG_CARD)
                        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                        .corner_radius(CornerRadius::same(10))
                        .inner_margin(12.0)
                        .show(&mut cols[1], |ui| {
                            let d = &mut ctrl.config.channels[ch_idx].dsp;
                            ui.horizontal(|ui| {
                                if toggle_switch(ui, &mut d.gate_enabled).changed() { dsp_changed = true; }
                                ui.label(RichText::new("Noise Gate").size(13.0).strong());
                                ui.add_space(12.0);
                                if toggle_switch(ui, &mut d.limiter_enabled).changed() { dsp_changed = true; }
                                ui.label(RichText::new("Clipguard").size(13.0).strong());
                            });
                            ui.add_space(4.0);
                            ui.columns(2, |c2| {
                                if labeled_slider(&mut c2[0], "Gate Threshold", &mut d.gate_threshold_db, -75.0..=-5.0, |v| format!("{:.0} dB", v)) { dsp_changed = true; }
                                if labeled_slider(&mut c2[0], "Gate Release", &mut d.gate_release_ms, 20.0..=600.0, |v| format!("{:.0} ms", v)) { dsp_changed = true; }
                                if labeled_slider(&mut c2[0], "Gate Floor", &mut d.gate_range_db, -80.0..=0.0, |v| format!("{:.0} dB", v)) { dsp_changed = true; }

                                if labeled_slider(&mut c2[1], "Limiter Ceiling", &mut d.limiter_ceiling_db, -12.0..=-0.1, |v| format!("{:.1} dB", v)) { dsp_changed = true; }
                                c2[1].horizontal(|ui| {
                                    if toggle_switch(ui, &mut d.gain_enabled).changed() { dsp_changed = true; }
                                    ui.label(RichText::new("Trim").size(12.0).strong());
                                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                                        if ui.checkbox(&mut d.mono_downmix, "Mono").changed() { dsp_changed = true; }
                                    });
                                });
                                if labeled_slider(&mut c2[1], "Pre-Gain", &mut d.gain_db, -18.0..=18.0, |v| if v >= 0.0 { format!("+{:.1} dB", v) } else { format!("{:.1} dB", v) }) { dsp_changed = true; }
                            });
                        });
                });
            });

            ui.add_space(8.0);
            ui.horizontal(|ui| {
                ui.label(RichText::new("Pro 64-bit EQ + Lookahead Compressor + Split-Band De-Esser + DeepFilterNet 3 run natively in C++20 AVX2.").size(11.5).color(TEXT_MUTED));
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if ui
                        .add(
                            egui::Button::new(RichText::new("Done").color(Color32::from_rgb(0x0F, 0x17, 0x15)).strong())
                                .fill(ACCENT_TEAL)
                                .corner_radius(CornerRadius::same(7))
                                .min_size(vec2(92.0, 30.0)),
                        )
                        .clicked()
                    {
                        close_clicked = true;
                    }
                });
            });
        });

    if dsp_changed {
        ctrl.sync_channel_dsp(ch_id);
    }
    // Always run close cleanup whether closed via Done button, titlebar X, or Esc key!
    if close_clicked || !*open {
        if ctrl.config.channels[ch_idx].dsp.de_esser_listen {
            ctrl.config.channels[ch_idx].dsp.de_esser_listen = false;
            ctrl.sync_channel_dsp(ch_id);
        }
        if !ctrl.config.channels[ch_idx].vst_slots.is_empty() {
            ctrl.mark_dirty();
        }
        *open = false;
    }
}

fn pill_badge(ui: &mut Ui, text: &str, bg: Color32, fg: Color32) {
    egui::Frame::new()
        .fill(bg)
        .corner_radius(CornerRadius::same(8))
        .inner_margin(vec2(6.5, 1.5))
        .show(ui, |ui| {
            ui.label(RichText::new(text).size(9.5).strong().color(fg));
        });
}

fn chip_btn(ui: &mut Ui, label: &str, active: bool) -> egui::Response {
    ui.add(
        egui::Button::new(
            RichText::new(label)
                .size(10.5)
                .color(if active { ACCENT_TEAL } else { TEXT_SECONDARY }),
        )
        .fill(if active { Color32::from_rgb(0x17, 0x32, 0x2B) } else { BG_ELEVATED })
        .stroke(Stroke::new(1.0_f32, if active { ACCENT_TEAL.linear_multiply(0.6) } else { BORDER_SUBTLE }))
        .corner_radius(CornerRadius::same(5)),
    )
}

fn labeled_slider(ui: &mut Ui, label: &str, val: &mut f32, range: std::ops::RangeInclusive<f32>, fmt_fn: impl Fn(f32) -> String) -> bool {
    let readout = fmt_fn(*val);
    ui.horizontal(|ui| {
        ui.label(RichText::new(label).size(11.5).color(TEXT_SECONDARY));
        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            ui.label(RichText::new(readout).size(11.5).color(ACCENT_TEAL));
        });
    });
    let prev_w = ui.spacing().slider_width;
    ui.spacing_mut().slider_width = (ui.available_width() - 6.0).max(80.0);
    let r = ui.add(egui::Slider::new(val, range).show_value(false));
    ui.spacing_mut().slider_width = prev_w;
    ui.add_space(3.0);
    r.changed()
}

fn apply_eq_preset(bands: &mut Vec<EqBandModel>, kind: i32) {
    *bands = default_eq_bands();
    match kind {
        1 => { // Broadcast Clarity
            bands[0] = EqBandModel { enabled: true,  filter_type: 5, frequency_hz: 80.0,   gain_db: 0.0,  q: 0.71 };
            bands[1] = EqBandModel { enabled: true,  filter_type: 0, frequency_hz: 115.0,  gain_db: 2.5,  q: 0.75 };
            bands[2] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 300.0,  gain_db: -3.2, q: 1.5 };
            bands[3] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 800.0,  gain_db: -1.0, q: 1.2 };
            bands[4] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 2200.0, gain_db: 1.5,  q: 1.2 };
            bands[5] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 4200.0, gain_db: 3.0,  q: 1.3 };
            bands[6] = EqBandModel { enabled: true,  filter_type: 2, frequency_hz: 10500.0, gain_db: 2.2, q: 0.71 };
            bands[7] = EqBandModel { enabled: false, filter_type: 4, frequency_hz: 18000.0, gain_db: 0.0, q: 0.71 };
        }
        2 => { // Radio Warmth
            bands[0] = EqBandModel { enabled: true,  filter_type: 5, frequency_hz: 65.0,   gain_db: 0.0,  q: 0.71 };
            bands[1] = EqBandModel { enabled: true,  filter_type: 0, frequency_hz: 125.0,  gain_db: 4.0,  q: 0.71 };
            bands[2] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 420.0,  gain_db: -2.2, q: 1.3 };
            bands[5] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 3600.0, gain_db: 2.0,  q: 1.1 };
            bands[6] = EqBandModel { enabled: true,  filter_type: 2, frequency_hz: 9500.0, gain_db: -0.8, q: 0.71 };
        }
        3 => { // De-Mud Studio
            bands[0] = EqBandModel { enabled: true,  filter_type: 5, frequency_hz: 95.0,   gain_db: 0.0,  q: 0.71 };
            bands[2] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 260.0,  gain_db: -4.5, q: 1.6 };
            bands[3] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 520.0,  gain_db: -2.0, q: 1.5 };
            bands[5] = EqBandModel { enabled: true,  filter_type: 1, frequency_hz: 3800.0, gain_db: 2.4,  q: 1.2 };
        }
        _ => {}
    }
}

fn apply_preset(d: &mut DspConfigModel, idx: i32) {
    d.master_bypass = false;
    match idx {
        1 => { // Broadcast Voice Pro
            d.noise_supp_enabled = true; d.high_pass_hz = 80.0; d.noise_strength = 0.85;
            d.gate_enabled = true; d.gate_threshold_db = -46.0; d.gate_range_db = -36.0;
            d.eq_enabled = true;
            apply_eq_preset(&mut d.eq_bands, 1);
            d.comp_enabled = true; d.comp_threshold_db = -20.0; d.comp_ratio = 3.5; d.comp_attack_ms = 6.0;
            d.comp_release_ms = 110.0; d.comp_knee_db = 6.0; d.comp_sc_hpf_hz = 95.0; d.comp_lookahead_ms = 2.5;
            d.comp_mix = 1.0; d.comp_auto_makeup = true; d.comp_makeup_db = 0.0;
            d.de_esser_enabled = true; d.de_esser_freq_hz = 6200.0; d.de_esser_thresh_db = -24.0;
            d.de_esser_range_db = 12.0; d.de_esser_bandwidth_q = 2.0; d.de_esser_split_band = true; d.de_esser_listen = false;
            d.limiter_enabled = true; d.limiter_ceiling_db = -0.8;
        }
        2 => { // Clean Mic (DF3 + De-Ess)
            d.noise_supp_enabled = true; d.high_pass_hz = 90.0; d.noise_strength = 0.92;
            d.gate_enabled = false;
            d.eq_enabled = true;
            apply_eq_preset(&mut d.eq_bands, 3);
            d.comp_enabled = true; d.comp_threshold_db = -18.0; d.comp_ratio = 2.8; d.comp_attack_ms = 8.0;
            d.comp_release_ms = 120.0; d.comp_knee_db = 6.0; d.comp_sc_hpf_hz = 90.0; d.comp_lookahead_ms = 2.0;
            d.comp_mix = 1.0; d.comp_auto_makeup = true; d.comp_makeup_db = 0.0;
            d.de_esser_enabled = true; d.de_esser_freq_hz = 6500.0; d.de_esser_thresh_db = -25.0;
            d.de_esser_range_db = 12.0; d.de_esser_bandwidth_q = 2.0; d.de_esser_split_band = true; d.de_esser_listen = false;
            d.limiter_enabled = true; d.limiter_ceiling_db = -1.0;
        }
        3 => { // Warm Podcast Studio
            d.noise_supp_enabled = true; d.high_pass_hz = 70.0; d.noise_strength = 0.80;
            d.gate_enabled = true; d.gate_threshold_db = -48.0; d.gate_range_db = -30.0;
            d.eq_enabled = true;
            apply_eq_preset(&mut d.eq_bands, 2);
            d.comp_enabled = true; d.comp_threshold_db = -22.0; d.comp_ratio = 4.0; d.comp_attack_ms = 5.0;
            d.comp_release_ms = 120.0; d.comp_knee_db = 6.0; d.comp_sc_hpf_hz = 95.0; d.comp_lookahead_ms = 2.5;
            d.comp_mix = 0.80; d.comp_auto_makeup = true; d.comp_makeup_db = 0.5;
            d.de_esser_enabled = true; d.de_esser_freq_hz = 6000.0; d.de_esser_thresh_db = -24.0;
            d.de_esser_range_db = 11.0; d.de_esser_bandwidth_q = 2.0; d.de_esser_split_band = true; d.de_esser_listen = false;
            d.limiter_enabled = true; d.limiter_ceiling_db = -1.0;
        }
        4 => { // Music Bass & Sparkle
            d.noise_supp_enabled = false; d.gate_enabled = false; d.de_esser_enabled = false; d.comp_enabled = false;
            d.eq_enabled = true;
            d.eq_bands = default_eq_bands();
            d.eq_bands[1] = EqBandModel { enabled: true, filter_type: 0, frequency_hz: 85.0, gain_db: 4.5, q: 0.75 };
            d.eq_bands[2] = EqBandModel { enabled: true, filter_type: 1, frequency_hz: 280.0, gain_db: -1.5, q: 1.2 };
            d.eq_bands[5] = EqBandModel { enabled: true, filter_type: 1, frequency_hz: 4000.0, gain_db: 1.5, q: 1.1 };
            d.eq_bands[6] = EqBandModel { enabled: true, filter_type: 2, frequency_hz: 11000.0, gain_db: 3.5, q: 0.71 };
            d.limiter_enabled = true; d.limiter_ceiling_db = -0.3;
        }
        _ => {}
    }
}

/// Interactive Pro 8-Band Parametric EQ Curve + Live 64-Band Log RTA Spectrum (FabFilter Pro-Q style)
fn draw_pro_eq_curve(
    ui: &mut Ui,
    bands: &mut [EqBandModel],
    rta_bins_db: &[f32; BSS_SPECTRUM_BINS],
    sample_rate: f32,
    active: bool,
    selected_band: &mut usize,
    dragging: &mut Option<usize>,
) -> bool {
    let desired = vec2(ui.available_width(), 200.0);
    let (rect, resp) = ui.allocate_exact_size(desired, Sense::click_and_drag());
    let mut changed = false;

    let plot = rect.shrink2(vec2(34.0, 16.0));
    let min_log = 20.0f32.log10();
    let max_log = 20000.0f32.log10();
    let freq_to_x = |f: f32| -> f32 {
        let t = ((f.clamp(20.0, 20000.0).log10() - min_log) / (max_log - min_log)).clamp(0.0, 1.0);
        plot.left() + t * plot.width()
    };
    let x_to_freq = |x: f32| -> f32 {
        let t = ((x - plot.left()) / plot.width().max(1.0)).clamp(0.0, 1.0);
        10.0f32.powf(min_log + t * (max_log - min_log))
    };
    let db_to_y = |db: f32| -> f32 {
        let t = (15.0 - db.clamp(-15.0, 15.0)) / 30.0;
        plot.top() + t * plot.height()
    };
    let y_to_db = |y: f32| -> f32 {
        let t = ((y - plot.top()) / plot.height().max(1.0)).clamp(0.0, 1.0);
        15.0 - t * 30.0
    };

    // Hit-test, select, drag & scroll-Q
    if let Some(pos) = resp.interact_pointer_pos() {
        let find_hit = || -> Option<usize> {
            bands
                .iter()
                .enumerate()
                .filter_map(|(i, b)| {
                    let ny = if b.filter_type <= 2 { db_to_y(b.gain_db) } else { db_to_y(0.0) };
                    let c = pos2(freq_to_x(b.frequency_hz), ny);
                    let dist = c.distance(pos);
                    if dist <= 16.0 { Some((i, dist)) } else { None }
                })
                .min_by(|a, b| a.1.total_cmp(&b.1))
                .map(|(i, _)| i)
        };

        if resp.double_clicked() {
            if let Some(i) = find_hit() {
                *selected_band = i;
                if bands[i].filter_type <= 2 {
                    bands[i].gain_db = 0.0;
                    bands[i].q = if bands[i].filter_type == 1 { 1.2 } else { 0.71 };
                } else {
                    bands[i].enabled = !bands[i].enabled;
                }
                changed = true;
            }
        } else if resp.drag_started() {
            if let Some(i) = find_hit() {
                *selected_band = i;
                *dragging = Some(i);
            }
        } else if resp.clicked() {
            if let Some(i) = find_hit() {
                *selected_band = i;
            }
        }

        if let Some(idx) = *dragging {
            if resp.dragged() && idx < bands.len() {
                bands[idx].frequency_hz = x_to_freq(pos.x).clamp(20.0, 20000.0);
                if bands[idx].filter_type <= 2 {
                    bands[idx].gain_db = (y_to_db(pos.y) * 10.0).round() / 10.0;
                }
                bands[idx].enabled = true;
                changed = true;
            }
        }
    }
    if resp.drag_stopped() {
        *dragging = None;
    }
    if resp.hovered() {
        let scroll = ui.input(|i| i.raw_scroll_delta.y);
        if scroll.abs() > 0.1 {
            if let Some(pos) = ui.input(|i| i.pointer.hover_pos()) {
                let target = bands
                    .iter()
                    .enumerate()
                    .find(|(_, b)| {
                        let ny = if b.filter_type <= 2 { db_to_y(b.gain_db) } else { db_to_y(0.0) };
                        pos2(freq_to_x(b.frequency_hz), ny).distance(pos) <= 22.0
                    })
                    .map(|(i, _)| i)
                    .unwrap_or((*selected_band).min(bands.len().saturating_sub(1)));
                if target < bands.len() && bands[target].filter_type != 5 {
                    *selected_band = target;
                    let factor = if scroll > 0.0 { 1.12 } else { 1.0 / 1.12 };
                    bands[target].q = (bands[target].q * factor).clamp(0.3, 16.0);
                    changed = true;
                }
            }
        }
    }

    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect_filled(rect, CornerRadius::same(9), Color32::from_rgb(0x11, 0x12, 0x15));
        p.rect_stroke(rect, CornerRadius::same(9), Stroke::new(1.0_f32, Color32::from_rgb(0x28, 0x29, 0x30)), StrokeKind::Inside);

        // Horizontal dB grid
        for &(db, lbl) in &[(12.0, "+12"), (6.0, "+6"), (0.0, "0"), (-6.0, "-6"), (-12.0, "-12")] {
            let y = db_to_y(db);
            let col = if db == 0.0 { Color32::from_rgb(0x3B, 0x3D, 0x46) } else { Color32::from_rgb(0x1E, 0x1F, 0x24) };
            p.line_segment([pos2(plot.left(), y), pos2(plot.right(), y)], Stroke::new(1.0_f32, col));
            p.text(pos2(rect.left() + 6.0, y), egui::Align2::LEFT_CENTER, lbl, egui::FontId::proportional(9.5), TEXT_MUTED);
        }

        // Vertical log-freq grid
        for &(f, lbl) in &[(50.0, "50"), (100.0, "100"), (250.0, "250"), (500.0, "500"), (1000.0, "1k"), (2500.0, "2.5k"), (5000.0, "5k"), (10000.0, "10k"), (16000.0, "16k")] {
            let x = freq_to_x(f);
            p.line_segment([pos2(x, plot.top()), pos2(x, plot.bottom())], Stroke::new(1.0_f32, Color32::from_rgb(0x1E, 0x1F, 0x24)));
            p.text(pos2(x, rect.bottom() - 8.0), egui::Align2::CENTER_CENTER, lbl, egui::FontId::proportional(9.5), TEXT_MUTED);
        }

        // 1. Live 64-Band RTA Spectrum Analyzer mountain behind curve
        let mut rta_pts: Vec<Pos2> = Vec::with_capacity(BSS_SPECTRUM_BINS);
        for (i, &db) in rta_bins_db.iter().enumerate() {
            let t = (i as f32 + 0.5) / BSS_SPECTRUM_BINS as f32;
            let norm = ((db + 84.0) / 84.0).clamp(0.0, 1.0);
            let x = plot.left() + t * plot.width();
            let y = plot.bottom() - norm * plot.height();
            rta_pts.push(pos2(x, y));
        }
        let rta_fill = Color32::from_rgba_unmultiplied(0x38, 0xBD, 0xF8, 28);
        let rta_line = Color32::from_rgba_unmultiplied(0x38, 0xBD, 0xF8, 95);
        for w in rta_pts.windows(2) {
            let quad = vec![pos2(w[0].x, plot.bottom()), w[0], w[1], pos2(w[1].x, plot.bottom())];
            p.add(egui::Shape::convex_polygon(quad, rta_fill, Stroke::NONE));
            p.line_segment([w[0], w[1]], Stroke::new(1.1_f32, rta_line));
        }

        // 2. Selected band individual translucent response preview
        let n_pts = 144;
        let y0 = db_to_y(0.0);
        let sel_idx = (*selected_band).min(bands.len().saturating_sub(1));
        if sel_idx < bands.len() && bands[sel_idx].enabled {
            let sel_col = BAND_COLORS[sel_idx % BAND_COLORS.len()];
            let sel_fill = Color32::from_rgba_unmultiplied(sel_col.r(), sel_col.g(), sel_col.b(), 32);
            let mut spts: Vec<Pos2> = Vec::with_capacity(n_pts);
            for i in 0..n_pts {
                let t = i as f32 / (n_pts - 1) as f32;
                let f = 10.0f32.powf(min_log + t * (max_log - min_log));
                let db_b = eval_biquad_db(&bands[sel_idx], f, sample_rate);
                spts.push(pos2(plot.left() + t * plot.width(), db_to_y(db_b)));
            }
            for w in spts.windows(2) {
                let quad = vec![pos2(w[0].x, y0), w[0], w[1], pos2(w[1].x, y0)];
                p.add(egui::Shape::convex_polygon(quad, sel_fill, Stroke::NONE));
            }
        }

        // 3. Combined 8-Band 64-bit Magnitude Curve
        let mut pts: Vec<Pos2> = Vec::with_capacity(n_pts);
        for i in 0..n_pts {
            let t = i as f32 / (n_pts - 1) as f32;
            let f = 10.0f32.powf(min_log + t * (max_log - min_log));
            let mut db_tot = 0.0f32;
            for b in bands.iter() {
                if b.enabled {
                    db_tot += eval_biquad_db(b, f, sample_rate);
                }
            }
            pts.push(pos2(plot.left() + t * plot.width(), db_to_y(db_tot)));
        }

        let curve_col = if active { ACCENT_TEAL } else { Color32::from_rgb(0x6B, 0x72, 0x80) };
        let fill_col = if active { Color32::from_rgba_unmultiplied(0x1A, 0xD1, 0xA5, 36) } else { Color32::from_rgba_unmultiplied(0x6B, 0x72, 0x80, 16) };
        for w in pts.windows(2) {
            let quad = vec![pos2(w[0].x, y0), w[0], w[1], pos2(w[1].x, y0)];
            p.add(egui::Shape::convex_polygon(quad, fill_col, Stroke::NONE));
            p.line_segment([w[0], w[1]], Stroke::new(2.2_f32, curve_col));
        }

        // 4. Color-coded 8 Band Nodes
        for (i, b) in bands.iter().enumerate() {
            let ny = if b.filter_type <= 2 { db_to_y(b.gain_db) } else { db_to_y(0.0) };
            let c = pos2(freq_to_x(b.frequency_hz), ny);
            let is_sel = i == sel_idx;
            let is_drag = *dragging == Some(i);
            let bc = BAND_COLORS[i % BAND_COLORS.len()];
            let r = if is_drag { 10.5 } else if is_sel { 9.5 } else { 8.0 };

            if is_sel {
                p.circle_stroke(c, r + 3.0, Stroke::new(1.5_f32, bc.linear_multiply(0.7)));
            }
            let node_fill = if !b.enabled {
                Color32::from_rgb(0x2F, 0x30, 0x36)
            } else if active {
                bc
            } else {
                Color32::from_rgb(0x52, 0x52, 0x5B)
            };
            p.circle_filled(c, r, node_fill);
            p.circle_stroke(c, r, Stroke::new(1.4_f32, Color32::from_rgb(0x10, 0x11, 0x14)));
            p.text(
                c,
                egui::Align2::CENTER_CENTER,
                format!("{}", i + 1),
                egui::FontId::proportional(9.5),
                if b.enabled && active { Color32::from_rgb(0x0B, 0x0E, 0x0E) } else { TEXT_MUTED },
            );
        }
    }

    changed
}

/// Live Pro Compressor Transfer Curve (Input dB -> Output dB) + Live Bouncing Operating Dot + Vertical GR Meter
fn draw_compressor_visual(
    ui: &mut Ui,
    thresh_db: f32,
    ratio: f32,
    knee_db: f32,
    live_in_db: f32,
    live_gr_db: f32,
    active: bool,
) {
    let desired = vec2(ui.available_width(), 116.0);
    let (rect, _) = ui.allocate_exact_size(desired, Sense::hover());
    if !ui.is_rect_visible(rect) {
        return;
    }
    let p = ui.painter();
    p.rect_filled(rect, CornerRadius::same(8), Color32::from_rgb(0x11, 0x12, 0x15));
    p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0_f32, Color32::from_rgb(0x28, 0x29, 0x30)), StrokeKind::Inside);

    // Split rect: Transfer Curve on left, Vertical GR Meter bar on right
    let gr_panel_w = 56.0;
    let curve_rect = Rect::from_min_max(pos2(rect.left() + 10.0, rect.top() + 8.0), pos2(rect.right() - gr_panel_w - 8.0, rect.bottom() - 8.0));

    let min_db = -60.0f32;
    let max_db = 0.0f32;
    let db_to_x = |db: f32| curve_rect.left() + ((db.clamp(min_db, max_db) - min_db) / (max_db - min_db)) * curve_rect.width();
    let db_to_y = |db: f32| curve_rect.bottom() - ((db.clamp(min_db, max_db) - min_db) / (max_db - min_db)) * curve_rect.height();

    // Subtle dB grid (-48, -36, -24, -12)
    for db in [-48.0, -36.0, -24.0, -12.0] {
        let gx = db_to_x(db);
        let gy = db_to_y(db);
        p.line_segment([pos2(gx, curve_rect.top()), pos2(gx, curve_rect.bottom())], Stroke::new(1.0_f32, Color32::from_rgb(0x1E, 0x1F, 0x24)));
        p.line_segment([pos2(curve_rect.left(), gy), pos2(curve_rect.right(), gy)], Stroke::new(1.0_f32, Color32::from_rgb(0x1E, 0x1F, 0x24)));
    }

    // 1:1 unity diagonal reference
    p.line_segment(
        [pos2(curve_rect.left(), curve_rect.bottom()), pos2(curve_rect.right(), curve_rect.top())],
        Stroke::new(1.0_f32, Color32::from_rgb(0x36, 0x38, 0x42)),
    );

    // Threshold dashed guide
    let tx = db_to_x(thresh_db);
    p.line_segment([pos2(tx, curve_rect.top()), pos2(tx, curve_rect.bottom())], Stroke::new(1.0_f32, ACCENT_TEAL.linear_multiply(0.35)));

    let slope = 1.0 - (1.0 / ratio.max(1.0));
    let half_k = knee_db * 0.5;
    let eval_out = |in_db: f32| -> f32 {
        let over = in_db - thresh_db;
        let gr = if knee_db > 0.01 && over > -half_k && over < half_k {
            let x = over + half_k;
            -slope * (x * x) / (2.0 * knee_db)
        } else if over >= half_k {
            -slope * over
        } else {
            0.0
        };
        in_db + gr
    };

    let n = 64;
    let mut pts = Vec::with_capacity(n);
    for i in 0..n {
        let in_db = min_db + (i as f32 / (n - 1) as f32) * (max_db - min_db);
        pts.push(pos2(db_to_x(in_db), db_to_y(eval_out(in_db))));
    }
    let col = if active { ACCENT_TEAL } else { Color32::from_rgb(0x6B, 0x72, 0x80) };
    for w in pts.windows(2) {
        p.line_segment([w[0], w[1]], Stroke::new(2.0_f32, col));
    }

    // Live operating dot on curve!
    if active && live_in_db > -59.0 {
        let lx = db_to_x(live_in_db);
        let ly = db_to_y(eval_out(live_in_db));
        p.circle_filled(pos2(lx, ly), 6.5, Color32::from_rgba_unmultiplied(0x1A, 0xD1, 0xA5, 65));
        p.circle_filled(pos2(lx, ly), 3.8, ACCENT_TEAL);
    }

    // Right: Vertical Gain Reduction Meter (0 dB top -> -24 dB bottom)
    let gr_x = rect.right() - gr_panel_w;
    p.line_segment([pos2(gr_x, rect.top() + 8.0), pos2(gr_x, rect.bottom() - 8.0)], Stroke::new(1.0_f32, Color32::from_rgb(0x28, 0x29, 0x30)));

    let bar_rect = Rect::from_min_max(pos2(gr_x + 14.0, rect.top() + 20.0), pos2(gr_x + 28.0, rect.bottom() - 22.0));
    p.rect_filled(bar_rect, CornerRadius::same(4), Color32::from_rgb(0x1E, 0x1F, 0x25));
    let gr_norm = (-live_gr_db / 24.0).clamp(0.0, 1.0);
    if active && gr_norm > 0.005 {
        let fill_h = bar_rect.height() * gr_norm;
        let fill_rect = Rect::from_min_size(bar_rect.min, vec2(bar_rect.width(), fill_h));
        let bar_col = if gr_norm > 0.55 { ACCENT_RED } else { ACCENT_AMBER };
        p.rect_filled(fill_rect, CornerRadius::same(4), bar_col);
    }
    p.text(pos2(gr_x + 28.0, rect.top() + 10.0), egui::Align2::CENTER_CENTER, "GR", egui::FontId::proportional(9.5), TEXT_MUTED);
    p.text(
        pos2(gr_x + 28.0, rect.bottom() - 11.0),
        egui::Align2::CENTER_CENTER,
        format!("{:.1}", live_gr_db),
        egui::FontId::proportional(10.0),
        if live_gr_db < -0.5 { ACCENT_AMBER } else { TEXT_MUTED },
    );
}

/// Live Pro De-Esser Sibilance Band Visualizer (2 kHz..16 kHz dynamic cut bell) + Live GR Meter
fn draw_deesser_visual(
    ui: &mut Ui,
    freq_hz: f32,
    q: f32,
    range_db: f32,
    live_gr_db: f32,
    sample_rate: f32,
    active: bool,
    listen: bool,
) {
    let desired = vec2(ui.available_width(), 116.0);
    let (rect, _) = ui.allocate_exact_size(desired, Sense::hover());
    if !ui.is_rect_visible(rect) {
        return;
    }
    let p = ui.painter();
    p.rect_filled(rect, CornerRadius::same(8), Color32::from_rgb(0x11, 0x12, 0x15));
    p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0_f32, if listen { ACCENT_AMBER } else { Color32::from_rgb(0x28, 0x29, 0x30) }), StrokeKind::Inside);

    let gr_panel_w = 56.0;
    let plot = Rect::from_min_max(pos2(rect.left() + 10.0, rect.top() + 10.0), pos2(rect.right() - gr_panel_w - 8.0, rect.bottom() - 16.0));
    let min_log = 2000.0f32.log10();
    let max_log = 16000.0f32.log10();
    let freq_to_x = |f: f32| plot.left() + (((f.clamp(2000.0, 16000.0).log10() - min_log) / (max_log - min_log)).clamp(0.0, 1.0)) * plot.width();
    let db_to_y = |db: f32| plot.top() + ((-db.clamp(-20.0, 0.0)) / 20.0) * plot.height();

    for &(f, lbl) in &[(3000.0, "3k"), (5000.0, "5k"), (7000.0, "7k"), (10000.0, "10k"), (14000.0, "14k")] {
        let x = freq_to_x(f);
        p.line_segment([pos2(x, plot.top()), pos2(x, plot.bottom())], Stroke::new(1.0_f32, Color32::from_rgb(0x1E, 0x1F, 0x24)));
        p.text(pos2(x, rect.bottom() - 7.0), egui::Align2::CENTER_CENTER, lbl, egui::FontId::proportional(9.0), TEXT_MUTED);
    }
    p.line_segment([pos2(plot.left(), plot.top()), pos2(plot.right(), plot.top())], Stroke::new(1.0_f32, Color32::from_rgb(0x36, 0x38, 0x42)));

    // Max range guide bell (ghost outline showing where sibilance will dip)
    let ghost_band = EqBandModel { enabled: true, filter_type: 1, frequency_hz: freq_hz, gain_db: -range_db, q };
    let live_band = EqBandModel { enabled: true, filter_type: 1, frequency_hz: freq_hz, gain_db: live_gr_db.min(0.0), q };
    let n = 72;
    let mut ghost_pts = Vec::with_capacity(n);
    let mut live_pts = Vec::with_capacity(n);
    for i in 0..n {
        let t = i as f32 / (n - 1) as f32;
        let f = 10.0f32.powf(min_log + t * (max_log - min_log));
        let x = plot.left() + t * plot.width();
        ghost_pts.push(pos2(x, db_to_y(eval_biquad_db(&ghost_band, f, sample_rate))));
        live_pts.push(pos2(x, db_to_y(eval_biquad_db(&live_band, f, sample_rate))));
    }

    for w in ghost_pts.windows(2) {
        p.line_segment([w[0], w[1]], Stroke::new(1.2_f32, Color32::from_rgba_unmultiplied(0xF5, 0x9E, 0x0B, 85)));
    }
    let live_col = if listen { ACCENT_AMBER } else if active { ACCENT_TEAL } else { Color32::from_rgb(0x6B, 0x72, 0x80) };
    let live_fill = if listen {
        Color32::from_rgba_unmultiplied(0xF5, 0x9E, 0x0B, 55)
    } else {
        Color32::from_rgba_unmultiplied(0x1A, 0xD1, 0xA5, 45)
    };
    for w in live_pts.windows(2) {
        let quad = vec![pos2(w[0].x, plot.top()), w[0], w[1], pos2(w[1].x, plot.top())];
        p.add(egui::Shape::convex_polygon(quad, live_fill, Stroke::NONE));
        p.line_segment([w[0], w[1]], Stroke::new(2.0_f32, live_col));
    }

    // Center freq hairline
    let fx = freq_to_x(freq_hz);
    p.line_segment([pos2(fx, plot.top()), pos2(fx, plot.bottom())], Stroke::new(1.0_f32, live_col.linear_multiply(0.5)));

    // Right: Vertical Sibilance Attenuation Meter (0 -> -20 dB)
    let gr_x = rect.right() - gr_panel_w;
    p.line_segment([pos2(gr_x, rect.top() + 8.0), pos2(gr_x, rect.bottom() - 8.0)], Stroke::new(1.0_f32, Color32::from_rgb(0x28, 0x29, 0x30)));

    let bar_rect = Rect::from_min_max(pos2(gr_x + 14.0, rect.top() + 20.0), pos2(gr_x + 28.0, rect.bottom() - 22.0));
    p.rect_filled(bar_rect, CornerRadius::same(4), Color32::from_rgb(0x1E, 0x1F, 0x25));
    let gr_norm = (-live_gr_db / 20.0).clamp(0.0, 1.0);
    if active && gr_norm > 0.005 {
        let fill_h = bar_rect.height() * gr_norm;
        p.rect_filled(Rect::from_min_size(bar_rect.min, vec2(bar_rect.width(), fill_h)), CornerRadius::same(4), ACCENT_AMBER);
    }
    p.text(pos2(gr_x + 28.0, rect.top() + 10.0), egui::Align2::CENTER_CENTER, "S-CUT", egui::FontId::proportional(9.0), TEXT_MUTED);
    p.text(
        pos2(gr_x + 28.0, rect.bottom() - 11.0),
        egui::Align2::CENTER_CENTER,
        format!("{:.1}", live_gr_db),
        egui::FontId::proportional(10.0),
        if live_gr_db < -0.5 { ACCENT_AMBER } else { TEXT_MUTED },
    );
}

fn eval_single_biquad_db(b0: f32, b1: f32, b2: f32, a0: f32, a1: f32, a2: f32, freq: f32, sr: f32) -> f32 {
    let b0 = b0 / a0; let b1 = b1 / a0; let b2 = b2 / a0;
    let a1 = a1 / a0; let a2 = a2 / a0;
    let w = 2.0 * PI * freq / sr;
    let c1 = w.cos();
    let s1 = w.sin();
    let c2 = (2.0 * w).cos();
    let s2 = (2.0 * w).sin();
    let nr = b0 + b1 * c1 + b2 * c2;
    let ni = -b1 * s1 - b2 * s2;
    let dr = 1.0 + a1 * c1 + a2 * c2;
    let di = -a1 * s1 - a2 * s2;
    let mag2 = (nr * nr + ni * ni) / (dr * dr + di * di).max(1e-12);
    10.0 * mag2.max(1e-6).log10()
}

fn eval_biquad_db(b: &EqBandModel, freq: f32, sr: f32) -> f32 {
    if b.filter_type <= 2 && b.gain_db.abs() < 0.02 {
        return 0.0;
    }
    let f0 = b.frequency_hz.clamp(20.0, sr * 0.45);
    let q = b.q.clamp(0.2, 24.0);
    let w0 = 2.0 * PI * f0 / sr;
    let cw = w0.cos();
    let sw = w0.sin();
    let alpha = sw / (2.0 * q);
    let a = 10.0f32.powf(b.gain_db / 40.0);

    match b.filter_type {
        0 => { // LowShelf
            let t = 2.0 * a.sqrt() * alpha;
            eval_single_biquad_db(
                a * ((a + 1.0) - (a - 1.0) * cw + t), 2.0 * a * ((a - 1.0) - (a + 1.0) * cw), a * ((a + 1.0) - (a - 1.0) * cw - t),
                (a + 1.0) + (a - 1.0) * cw + t, -2.0 * ((a - 1.0) + (a + 1.0) * cw), (a + 1.0) + (a - 1.0) * cw - t,
                freq, sr,
            )
        }
        2 => { // HighShelf
            let t = 2.0 * a.sqrt() * alpha;
            eval_single_biquad_db(
                a * ((a + 1.0) + (a - 1.0) * cw + t), -2.0 * a * ((a - 1.0) + (a + 1.0) * cw), a * ((a + 1.0) + (a - 1.0) * cw - t),
                (a + 1.0) - (a - 1.0) * cw + t, 2.0 * ((a - 1.0) - (a + 1.0) * cw), (a + 1.0) - (a - 1.0) * cw - t,
                freq, sr,
            )
        }
        3 => { // HPF 12 dB/oct
            eval_single_biquad_db((1.0 + cw) * 0.5, -(1.0 + cw), (1.0 + cw) * 0.5, 1.0 + alpha, -2.0 * cw, 1.0 - alpha, freq, sr)
        }
        4 => { // LPF 12 dB/oct
            eval_single_biquad_db((1.0 - cw) * 0.5, 1.0 - cw, (1.0 - cw) * 0.5, 1.0 + alpha, -2.0 * cw, 1.0 - alpha, freq, sr)
        }
        5 => { // HPF 24 dB/oct (4th-order Butterworth cascade)
            let a1 = sw / (2.0 * 0.5411961);
            let a2 = sw / (2.0 * 1.3065630);
            eval_single_biquad_db((1.0 + cw) * 0.5, -(1.0 + cw), (1.0 + cw) * 0.5, 1.0 + a1, -2.0 * cw, 1.0 - a1, freq, sr)
                + eval_single_biquad_db((1.0 + cw) * 0.5, -(1.0 + cw), (1.0 + cw) * 0.5, 1.0 + a2, -2.0 * cw, 1.0 - a2, freq, sr)
        }
        6 => { // Surgical Notch
            eval_single_biquad_db(1.0, -2.0 * cw, 1.0, 1.0 + alpha, -2.0 * cw, 1.0 - alpha, freq, sr)
        }
        _ => { // Bell / Peaking
            eval_single_biquad_db(1.0 + alpha * a, -2.0 * cw, 1.0 - alpha * a, 1.0 + alpha / a, -2.0 * cw, 1.0 - alpha / a, freq, sr)
        }
    }
}
