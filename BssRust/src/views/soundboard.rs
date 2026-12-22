use crate::config::SoundPadModel;
use crate::controller::AudioController;
use crate::ffi::{
    bss_soundboard_get_waveform, bss_soundboard_stop_all, bss_soundboard_stop_pad,
    bss_soundboard_trigger, bss_soundboard_unload_pad,
};
use crate::icons::{draw_icon, Icon};
use crate::theme::*;
use crate::views::{hotkey_recorder_row, TextureCache};
use crate::win32;
use egui::{pos2, vec2, Align, Color32, CornerRadius, Layout, Rect, RichText, ScrollArea, Sense, Stroke, StrokeKind, Ui};

pub struct SoundboardViewState {
    pub active_category: String,
    pub new_category_buf: String,
    pub search_query: String,
    pub editing_pad_id: Option<i32>,
    pub cached_waveform_pad: i32,
    pub waveform_peaks: Vec<f32>,
    pub waveform_duration: f32,
    pub recording_hotkey: bool,
    pub confirm_delete: bool,
    pub pad_reload_pending: bool,
    pub pad_vol_reload_pending: bool,
    pub rng_seed: u64,
}

impl Default for SoundboardViewState {
    fn default() -> Self {
        Self {
            active_category: "All".into(),
            new_category_buf: String::new(),
            search_query: String::new(),
            editing_pad_id: None,
            cached_waveform_pad: -1,
            waveform_peaks: Vec::new(),
            waveform_duration: 0.0,
            recording_hotkey: false,
            confirm_delete: false,
            pad_reload_pending: false,
            pad_vol_reload_pending: false,
            rng_seed: 0x5DEECE66D,
        }
    }
}

const PAD_ICON_CHOICES: [(&str, Icon); 8] = [
    ("Music", Icon::Music),
    ("Bell", Icon::Bell),
    ("Bolt", Icon::Bolt),
    ("Sparkles", Icon::Sparkles),
    ("Soundboard", Icon::Soundboard),
    ("Speaker", Icon::SpeakerOn),
    ("Mic", Icon::Mic),
    ("Game", Icon::Game),
];

const PAD_SWATCHES: [&str; 8] = [
    "#1A7A68", "#2563EB", "#C2591A", "#86198F", "#B42341", "#4338CA", "#0E7490", "#4D7C0F",
];

fn icon_pill_btn(
    ui: &mut Ui,
    icon: Icon,
    label: &str,
    bg: Color32,
    border: Color32,
    fg: Color32,
    h: f32,
) -> egui::Response {
    let font = egui::FontId::proportional(13.0);
    let gal = ui.painter().layout_no_wrap(label.to_string(), font, fg);
    let w = (14.0 + 16.0 + 7.0 + gal.size().x + 14.0).max(88.0);
    let (rect, resp) = ui.allocate_exact_size(vec2(w, h), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let fill = if resp.hovered() { bg.linear_multiply(1.16) } else { bg };
        p.rect_filled(rect, CornerRadius::same(8), fill);
        p.rect_stroke(rect, CornerRadius::same(8), Stroke::new(1.0_f32, border), StrokeKind::Inside);
        let cy = rect.center().y;
        draw_icon(p, icon, pos2(rect.left() + 20.0, cy), 15.0, fg);
        p.galley(pos2(rect.left() + 34.0, cy - gal.size().y * 0.5), gal, fg);
    }
    resp
}

fn format_sec(s: f32) -> String {
    let clamped = s.max(0.0);
    let mins = (clamped / 60.0).floor() as i32;
    let rem = clamped - (mins as f32) * 60.0;
    if mins > 0 {
        format!("{}:{:04.1}", mins, rem)
    } else {
        format!("{:.2}s", rem)
    }
}

pub fn render_soundboard_view(
    ui: &mut Ui,
    ctrl: &mut AudioController,
    state: &mut SoundboardViewState,
    tex_cache: &mut TextureCache,
) {
    let avail_w = ui.available_width();
    let scale = (avail_w / 1380.0).clamp(1.0, 1.32);
    let ctrl_h = (34.0 * scale).clamp(32.0, 38.0);
    let any_playing = ctrl.pad_states.values().any(|s| s.is_playing != 0);

    // --- 1. Header Bar ---
    ui.horizontal_wrapped(|ui| {
        ui.label(RichText::new("Soundboard").size((25.0 * scale).clamp(24.0, 30.0)).strong().color(TEXT_PRIMARY));

        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            ui.spacing_mut().item_spacing.x = 8.0;

            // + Add Sound Pad CTA
            if icon_pill_btn(
                ui,
                Icon::Plus,
                "Add Sound Pad",
                ACCENT_TEAL,
                ACCENT_TEAL,
                Color32::from_rgb(0x0C, 0x16, 0x14),
                ctrl_h,
            )
            .clicked()
            {
                let id = create_new_pad(ctrl, &state.active_category);
                state.editing_pad_id = Some(id);
            }

            // Stop All button (highlights crimson while playing!)
            let stop_bg = if any_playing { Color32::from_rgb(0x4A, 0x1E, 0x22) } else { BG_CARD };
            let stop_brd = if any_playing { ACCENT_RED } else { BORDER_SUBTLE };
            let stop_fg = if any_playing { ACCENT_RED } else { TEXT_SECONDARY };
            if icon_pill_btn(ui, Icon::Stop, "Stop All", stop_bg, stop_brd, stop_fg, ctrl_h)
                .on_hover_text("Stop all active soundboard pads immediately")
                .clicked()
            {
                unsafe { bss_soundboard_stop_all() };
            }

            // Shuffle Play button
            if icon_pill_btn(ui, Icon::Shuffle, "Shuffle", BG_CARD, BORDER_SUBTLE, TEXT_PRIMARY, ctrl_h)
                .on_hover_text("Trigger a random assigned sound in the active category")
                .clicked()
            {
                let playable: Vec<i32> = ctrl
                    .config
                    .sound_pads
                    .iter()
                    .filter(|p| {
                        !p.file_path.is_empty()
                            && (state.active_category == "All" || p.bank.eq_ignore_ascii_case(&state.active_category))
                    })
                    .map(|p| p.id)
                    .collect();
                if !playable.is_empty() {
                    state.rng_seed = state
                        .rng_seed
                        .wrapping_mul(6364136223846793005)
                        .wrapping_add(1442695040888963407);
                    let pick = playable[(state.rng_seed as usize) % playable.len()];
                    unsafe { bss_soundboard_trigger(pick) };
                }
            }

            // Search Filter Pill
            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                .corner_radius(CornerRadius::same(8))
                .inner_margin(vec2(10.0, 5.0))
                .show(ui, |ui| {
                    ui.set_height(ctrl_h - 10.0);
                    ui.horizontal(|ui| {
                        let (sr, _) = ui.allocate_exact_size(vec2(15.0, 15.0), Sense::hover());
                        draw_icon(ui.painter(), Icon::Search, sr.center(), 14.0, TEXT_MUTED);
                        ui.add(
                            egui::TextEdit::singleline(&mut state.search_query)
                                .hint_text("Filter pads...")
                                .frame(false)
                                .desired_width((150.0 * scale).clamp(130.0, 210.0)),
                        );
                    });
                });
        });
    });

    ui.add_space(12.0);

    // --- 2. Categories Pill Bar ---
    let mut cats: Vec<String> = vec!["All".into()];
    for c in &ctrl.config.settings.soundboard_categories {
        if !cats.iter().any(|x| x.eq_ignore_ascii_case(c)) {
            cats.push(c.clone());
        }
    }
    for p in &ctrl.config.sound_pads {
        if !p.bank.is_empty() && !cats.iter().any(|x| x.eq_ignore_ascii_case(&p.bank)) {
            cats.push(p.bank.clone());
        }
    }

    let mut delete_cat: Option<String> = None;
    ui.horizontal_wrapped(|ui| {
        ui.spacing_mut().item_spacing = vec2(8.0, 6.0);
        for c in &cats {
            let count = if c == "All" {
                ctrl.config.sound_pads.len()
            } else {
                ctrl.config.sound_pads.iter().filter(|p| p.bank.eq_ignore_ascii_case(c)).count()
            };
            let sel = state.active_category.eq_ignore_ascii_case(c);
            let txt = format!("{}  ({})", c, count);
            let resp = ui.add(
                egui::Button::new(
                    RichText::new(txt)
                        .size(12.5)
                        .strong()
                        .color(if sel { Color32::from_rgb(0x0D, 0x16, 0x14) } else { TEXT_SECONDARY }),
                )
                .fill(if sel { ACCENT_TEAL } else { BG_CARD })
                .stroke(Stroke::new(1.0_f32, if sel { ACCENT_TEAL } else { BORDER_SUBTLE }))
                .corner_radius(CornerRadius::same(16))
                .min_size(vec2(0.0, 28.0)),
            );
            if resp.clicked() {
                state.active_category = c.clone();
            }
            if c != "All" && c != "Main" {
                resp.context_menu(|ui| {
                    if ui.button(RichText::new(format!("Remove '{}' category", c)).color(ACCENT_RED)).clicked() {
                        delete_cat = Some(c.clone());
                        ui.close_menu();
                    }
                });
            }
        }

        // Inline "+ New Category" creator
        egui::Frame::new()
            .fill(Color32::from_rgb(0x1B, 0x1B, 0x1E))
            .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
            .corner_radius(CornerRadius::same(16))
            .inner_margin(vec2(10.0, 3.0))
            .show(ui, |ui| {
                ui.horizontal(|ui| {
                    let te = ui.add(
                        egui::TextEdit::singleline(&mut state.new_category_buf)
                            .hint_text("+ New category")
                            .frame(false)
                            .desired_width(105.0),
                    );
                    let enter = te.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter));
                    let (pr, presp) = ui.allocate_exact_size(vec2(20.0, 20.0), Sense::click());
                    draw_icon(ui.painter(), Icon::Plus, pr.center(), 13.0, if presp.hovered() { ACCENT_TEAL } else { TEXT_MUTED });
                    if enter || presp.clicked() {
                        let nc = state.new_category_buf.trim().to_string();
                        if !nc.is_empty()
                            && !nc.eq_ignore_ascii_case("All")
                            && !nc.eq_ignore_ascii_case("Main")
                            && !ctrl.config.settings.soundboard_categories.iter().any(|x| x.eq_ignore_ascii_case(&nc))
                        {
                            ctrl.config.settings.soundboard_categories.push(nc.clone());
                            state.active_category = nc;
                            state.new_category_buf.clear();
                            ctrl.mark_dirty();
                        }
                    }
                });
            });
    });

    if let Some(dc) = delete_cat {
        ctrl.config.settings.soundboard_categories.retain(|x| !x.eq_ignore_ascii_case(&dc));
        for p in &mut ctrl.config.sound_pads {
            if p.bank.eq_ignore_ascii_case(&dc) {
                p.bank = "Main".into();
            }
        }
        if state.active_category.eq_ignore_ascii_case(&dc) {
            state.active_category = "All".into();
        }
        ctrl.mark_dirty();
    }

    ui.add_space(14.0);

    // --- 3. Fluid Full-Screen Sound Pads Grid ---
    let q = state.search_query.trim().to_ascii_lowercase();
    let pads: Vec<SoundPadModel> = ctrl
        .config
        .sound_pads
        .iter()
        .filter(|p| {
            (state.active_category == "All" || p.bank.eq_ignore_ascii_case(&state.active_category))
                && (q.is_empty()
                    || p.name.to_ascii_lowercase().contains(&q)
                    || p.bank.to_ascii_lowercase().contains(&q)
                    || p.hotkey.to_ascii_lowercase().contains(&q))
        })
        .cloned()
        .collect();

    let footer_h = 66.0;
    let grid_h = (ui.available_height() - footer_h - 10.0).max(220.0);
    let mut pad_to_delete: Option<i32> = None;
    let mut pad_to_duplicate: Option<SoundPadModel> = None;

    ScrollArea::vertical().max_height(grid_h).auto_shrink([false, false]).show(ui, |ui| {
        let gap = (12.0 * scale).round();
        let gw = (ui.available_width() - 4.0).max(320.0);
        let min_card_w = (196.0 * scale).clamp(185.0, 236.0);
        let cols = ((gw + gap) / (min_card_w + gap)).floor().max(2.0) as usize;
        let card_w = ((gw - gap * (cols as f32 - 1.0)) / cols as f32).max(165.0);
        let card_h = (card_w * 0.74).clamp(146.0, 184.0);

        let total_tiles = pads.len() + 1; // +1 for ghost "+ Add Sound Pad" tile
        let rows = (total_tiles + cols - 1) / cols;

        for row in 0..rows {
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = gap;
                for col_i in 0..cols {
                    let idx = row * cols + col_i;
                    if idx < pads.len() {
                        let pad = &pads[idx];
                        let pstate = ctrl.pad_states.get(&pad.id).copied().unwrap_or_default();
                        let playing = pstate.is_playing != 0;

                        let (rect, resp) = ui.allocate_exact_size(vec2(card_w, card_h), Sense::click());
                        let edit_rect = Rect::from_min_size(pos2(rect.right() - 34.0, rect.top() + 8.0), vec2(26.0, 26.0));
                        let stop_rect = Rect::from_min_size(pos2(rect.right() - 64.0, rect.top() + 8.0), vec2(26.0, 26.0));

                        let ptr_pos = ui.input(|i| i.pointer.hover_pos());
                        let over_edit = ptr_pos.map(|p| edit_rect.contains(p)).unwrap_or(false);
                        let over_stop = playing && ptr_pos.map(|p| stop_rect.contains(p)).unwrap_or(false);
                        let card_hovered = resp.hovered() || over_edit || over_stop;

                        if ui.is_rect_visible(rect) {
                            draw_sound_pad_card(
                                ui.ctx(),
                                ui.painter(),
                                tex_cache,
                                rect,
                                pad,
                                playing,
                                pstate.progress,
                                card_hovered,
                                over_edit,
                                over_stop,
                                edit_rect,
                                stop_rect,
                            );
                        }

                        if resp.clicked() {
                            if over_edit {
                                state.editing_pad_id = Some(pad.id);
                            } else if over_stop {
                                unsafe { bss_soundboard_stop_pad(pad.id) };
                            } else if pad.file_path.is_empty() {
                                state.editing_pad_id = Some(pad.id);
                            } else if playing && pad.play_mode == 2 {
                                unsafe { bss_soundboard_stop_pad(pad.id) };
                            } else {
                                unsafe { bss_soundboard_trigger(pad.id) };
                            }
                        }

                        resp.context_menu(|ui| {
                            if ui.button("Edit Sound Pad & Waveform").clicked() {
                                state.editing_pad_id = Some(pad.id);
                                ui.close_menu();
                            }
                            if !pad.file_path.is_empty() {
                                if playing {
                                    if ui.button("Stop Playback").clicked() {
                                        unsafe { bss_soundboard_stop_pad(pad.id) };
                                        ui.close_menu();
                                    }
                                } else if ui.button("Play Sound").clicked() {
                                    unsafe { bss_soundboard_trigger(pad.id) };
                                    ui.close_menu();
                                }
                            }
                            if ui.button("Duplicate Pad").clicked() {
                                pad_to_duplicate = Some(pad.clone());
                                ui.close_menu();
                            }
                            ui.separator();
                            if ui.button(RichText::new("Delete Pad").color(ACCENT_RED)).clicked() {
                                pad_to_delete = Some(pad.id);
                                ui.close_menu();
                            }
                        });
                    } else if idx == pads.len() {
                        // Sleek "+ Add Sound Pad" tile at end of grid
                        let (rect, resp) = ui.allocate_exact_size(vec2(card_w, card_h), Sense::click());
                        if ui.is_rect_visible(rect) {
                            let p = ui.painter();
                            let bg = if resp.hovered() { Color32::from_rgb(0x21, 0x26, 0x25) } else { Color32::from_rgb(0x1B, 0x1B, 0x1D) };
                            let brd = if resp.hovered() { ACCENT_TEAL } else { Color32::from_rgb(0x30, 0x30, 0x35) };
                            p.rect_filled(rect, CornerRadius::same(12), bg);
                            p.rect_stroke(rect, CornerRadius::same(12), Stroke::new(1.2_f32, brd), StrokeKind::Inside);

                            let col = if resp.hovered() { ACCENT_TEAL } else { TEXT_MUTED };
                            let med_c = pos2(rect.center().x, rect.center().y - 12.0);
                            p.circle_filled(med_c, 22.0, Color32::from_rgba_unmultiplied(255, 255, 255, if resp.hovered() { 18 } else { 10 }));
                            draw_icon(p, Icon::Plus, med_c, 22.0, col);
                            p.text(
                                pos2(rect.center().x, rect.center().y + 24.0),
                                egui::Align2::CENTER_CENTER,
                                "Add Sound Pad",
                                egui::FontId::proportional(13.0),
                                if resp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY },
                            );
                        }
                        if resp.clicked() {
                            let id = create_new_pad(ctrl, &state.active_category);
                            state.editing_pad_id = Some(id);
                        }
                    }
                }
            });
            ui.add_space(gap);
        }
    });

    if let Some(del_id) = pad_to_delete {
        unsafe { bss_soundboard_unload_pad(del_id) };
        ctrl.config.sound_pads.retain(|x| x.id != del_id);
        if state.editing_pad_id == Some(del_id) {
            state.editing_pad_id = None;
        }
        if state.cached_waveform_pad == del_id {
            state.cached_waveform_pad = -1;
            state.waveform_peaks.clear();
            state.waveform_duration = 0.0;
            state.pad_reload_pending = false;
            state.pad_vol_reload_pending = false;
        }
        ctrl.rebuild_hotkey_map();
        ctrl.mark_dirty();
    }
    if let Some(mut dup) = pad_to_duplicate {
        let new_id = ctrl.config.alloc_pad_id();
        dup.id = new_id;
        dup.name = format!("{} (Copy)", dup.name);
        dup.hotkey.clear();
        ctrl.load_sound_pad_to_engine(&dup);
        ctrl.config.sound_pads.push(dup);
        ctrl.mark_dirty();
    }

    // --- 4. Soundboard Master Output Footer Bar ---
    ui.add_space(8.0);
    egui::Frame::new()
        .fill(BG_CARD)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .corner_radius(CornerRadius::same(11))
        .inner_margin(vec2(16.0, 10.0))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            if let Some(sb_ch) = ctrl.config.channels.iter().find(|c| c.source_type == 3).cloned() {
                let lvl = ctrl.smooth_channel_level(sb_ch.id);
                let routed_mixes = ctrl
                    .config
                    .cells
                    .iter()
                    .filter(|c| c.channel_id == sb_ch.id && c.routed && !c.muted)
                    .count();

                ui.horizontal(|ui| {
                    ui.spacing_mut().item_spacing.x = 12.0;

                    let (br, _) = ui.allocate_exact_size(vec2(34.0, 34.0), Sense::hover());
                    draw_badge(
                        ui.painter(),
                        br,
                        parse_hex_color(&sb_ch.accent_hex, Color32::from_rgb(0xC2, 0x61, 0x19)),
                        "Soundboard",
                        None,
                        8,
                    );

                    ui.vertical(|ui| {
                        ui.spacing_mut().item_spacing.y = 1.0;
                        ui.label(RichText::new("Soundboard Master Output").size(13.5).strong().color(TEXT_PRIMARY));
                        ui.label(
                            RichText::new(format!("Active on {} mix{}", routed_mixes, if routed_mixes == 1 { "" } else { "es" }))
                                .size(11.5)
                                .color(TEXT_MUTED),
                        );
                    });

                    ui.add_space(10.0);
                    if mute_button(ui, sb_ch.muted, 30.0).clicked() {
                        ctrl.update_channel_volume(sb_ch.id, sb_ch.master_volume, !sb_ch.muted);
                    }
                    let mut v = sb_ch.master_volume;
                    let max_v = if ctrl.config.settings.allow_volume_boost { 1.5 } else { 1.0 };
                    let sw = (ui.available_width() - 62.0).clamp(160.0, 420.0);
                    if meter_slider_full(ui, &mut v, max_v, 0.85, lvl, sb_ch.muted, sw, 9.5, 7.5) {
                        ctrl.update_channel_volume(sb_ch.id, v, sb_ch.muted);
                    }
                    ui.label(RichText::new(format!("{:.0}%", v * 100.0)).size(13.0).strong().color(ACCENT_TEAL));
                });
            }
        });

    // --- 5. Refined Child Modal: Edit Sound Pad & Waveform Studio ---
    if let Some(edit_id) = state.editing_pad_id {
        let backdrop_clicked = draw_modal_backdrop(ui.ctx());
        let esc_close = !state.recording_hotkey
            && !ui.ctx().wants_keyboard_input()
            && ui.ctx().input(|i| i.key_pressed(egui::Key::Escape));
        let mut open = true;
        if backdrop_clicked || esc_close {
            if state.recording_hotkey {
                state.recording_hotkey = false;
            } else {
                open = false;
            }
        }
        render_pad_editor_modal(ui.ctx(), ctrl, state, tex_cache, edit_id, &mut open);
        if !open {
            state.editing_pad_id = None;
            state.recording_hotkey = false;
            state.confirm_delete = false;
        }
    }
}

fn create_new_pad(ctrl: &mut AudioController, active_cat: &str) -> i32 {
    let id = ctrl.config.alloc_pad_id();
    let bank = if active_cat == "All" { "Main".to_string() } else { active_cat.to_string() };
    let swatch = PAD_SWATCHES[(id as usize) % PAD_SWATCHES.len()].to_string();
    ctrl.config.sound_pads.push(SoundPadModel {
        id,
        bank,
        name: format!("Sound Pad {}", id),
        emoji: "Music".into(),
        color_hex: swatch,
        image_path: String::new(),
        file_path: String::new(),
        volume: 0.90,
        play_mode: 1,
        trim_start_sec: 0.0,
        trim_end_sec: 0.0,
        fade_in_sec: 0.0,
        fade_out_sec: 0.0,
        hotkey: String::new(),
    });
    ctrl.mark_dirty();
    id
}

#[allow(clippy::too_many_arguments)]
fn draw_sound_pad_card(
    ctx: &egui::Context,
    p: &egui::Painter,
    tex_cache: &mut TextureCache,
    rect: Rect,
    pad: &SoundPadModel,
    playing: bool,
    progress: f32,
    hovered: bool,
    over_edit: bool,
    over_stop: bool,
    edit_rect: Rect,
    stop_rect: Rect,
) {
    let accent = parse_hex_color(&pad.color_hex, Color32::from_rgb(0x1A, 0x7A, 0x68));
    let radius = CornerRadius::same(12);

    if let Some(tex) = tex_cache.get_image(ctx, &pad.image_path) {
        p.image(tex.id(), rect, Rect::from_min_max(pos2(0.0, 0.0), pos2(1.0, 1.0)), Color32::from_rgb(215, 215, 215));
        p.rect_filled(rect, radius, Color32::from_black_alpha(if hovered { 95 } else { 120 }));
    } else {
        // Sleek dark-glass pad card with tinted color wash (cohesive with Wave Link charcoal UI!)
        let dark_base = Color32::from_rgb(
            ((BG_CARD.r() as u16 * 65 + accent.r() as u16 * 35) / 100) as u8,
            ((BG_CARD.g() as u16 * 65 + accent.g() as u16 * 35) / 100) as u8,
            ((BG_CARD.b() as u16 * 65 + accent.b() as u16 * 35) / 100) as u8,
        );
        let fill = if hovered { dark_base.linear_multiply(1.16) } else { dark_base };
        p.rect_filled(rect, radius, fill);
        // Subtle crisp color accent strip at top
        let top_bar = Rect::from_min_size(pos2(rect.left() + 14.0, rect.top() + 1.0), vec2(rect.width() - 28.0, 3.0));
        p.rect_filled(top_bar, CornerRadius::same(2), accent.linear_multiply(1.2));
    }

    let brd = if playing {
        Stroke::new(2.0_f32, ACCENT_TEAL)
    } else if hovered {
        Stroke::new(1.2_f32, accent.linear_multiply(1.35))
    } else {
        Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 22))
    };
    p.rect_stroke(rect, radius, brd, StrokeKind::Inside);

    // Top-left hotkey / mode pill (never overlaps top-right Stop/Edit buttons!)
    let right_limit = if playing {
        stop_rect.left() - 6.0
    } else if hovered {
        edit_rect.left() - 6.0
    } else {
        rect.right() - 10.0
    };
    let mut badge_x = rect.left() + 10.0;
    if !pad.hotkey.is_empty() && badge_x + 28.0 < right_limit {
        let g = p.layout_no_wrap(pad.hotkey.clone(), egui::FontId::proportional(10.5), TEXT_PRIMARY);
        let max_bw = (right_limit - badge_x).max(24.0).min(rect.width() * 0.52);
        let bw = (g.size().x + 12.0).min(max_bw);
        let hk_r = Rect::from_min_size(pos2(badge_x, rect.top() + 10.0), vec2(bw, 20.0));
        p.rect_filled(hk_r, CornerRadius::same(6), Color32::from_black_alpha(135));
        p.rect_stroke(hk_r, CornerRadius::same(6), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 24)), StrokeKind::Inside);
        p.with_clip_rect(hk_r.shrink2(vec2(3.0, 0.0))).text(hk_r.center(), egui::Align2::CENTER_CENTER, &pad.hotkey, egui::FontId::proportional(10.5), TEXT_PRIMARY);
        badge_x = hk_r.right() + 5.0;
    }
    if pad.play_mode == 2 || pad.play_mode == 3 {
        let mtxt = if pad.play_mode == 3 { "LOOP" } else { "TOGGLE" };
        let mw = if pad.play_mode == 3 { 38.0 } else { 48.0 };
        if badge_x + mw <= right_limit {
            let mr = Rect::from_min_size(pos2(badge_x, rect.top() + 10.0), vec2(mw, 20.0));
            p.rect_filled(mr, CornerRadius::same(6), Color32::from_black_alpha(115));
            p.text(mr.center(), egui::Align2::CENTER_CENTER, mtxt, egui::FontId::proportional(9.5), ACCENT_TEAL);
        }
    }

    // Floating quick-action buttons (Edit pencil on hover, Stop square while playing)
    if hovered || playing {
        let ebg = if over_edit { ACCENT_TEAL } else { Color32::from_black_alpha(145) };
        let efg = if over_edit { Color32::from_rgb(0x0D, 0x16, 0x14) } else { TEXT_PRIMARY };
        p.rect_filled(edit_rect, CornerRadius::same(6), ebg);
        draw_icon(p, Icon::Edit, edit_rect.center(), 14.0, efg);

        if playing {
            let sbg = if over_stop { ACCENT_RED } else { Color32::from_black_alpha(145) };
            let sfg = if over_stop { Color32::WHITE } else { ACCENT_RED };
            p.rect_filled(stop_rect, CornerRadius::same(6), sbg);
            draw_icon(p, Icon::Stop, stop_rect.center(), 13.0, sfg);
        }
    }

    // Center crisp icon medallion
    let med_c = pos2(rect.center().x, rect.center().y - 12.0);
    let med_r = (rect.height() * 0.165).clamp(22.0, 27.0);
    let med_bg = if playing {
        ACCENT_TEAL.linear_multiply(0.28)
    } else {
        Color32::from_rgba_unmultiplied(accent.r(), accent.g(), accent.b(), 90)
    };
    p.circle_filled(med_c, med_r, med_bg);
    p.circle_stroke(
        med_c,
        med_r,
        Stroke::new(1.0_f32, if playing { ACCENT_TEAL } else { Color32::from_rgba_unmultiplied(255, 255, 255, 34) }),
    );
    let icon = if playing { Icon::BrandWave } else { Icon::from_pad_tag(&pad.emoji) };
    draw_icon(p, icon, med_c, med_r * 1.12, if playing { ACCENT_TEAL } else { Color32::WHITE });

    // Pad title + clean subtitle
    let max_title = ((rect.width() - 24.0) / 8.0) as usize;
    let short_title = if pad.name.chars().count() > max_title.max(10) {
        format!("{}…", pad.name.chars().take(max_title.max(10) - 1).collect::<String>())
    } else {
        pad.name.clone()
    };
    p.text(
        pos2(rect.center().x, rect.bottom() - 34.0),
        egui::Align2::CENTER_CENTER,
        short_title,
        egui::FontId::proportional(14.0),
        Color32::WHITE,
    );

    let sub = if pad.file_path.is_empty() {
        "Click to assign audio".to_string()
    } else if playing {
        format!("Playing  {:.0}%", progress.clamp(0.0, 1.0) * 100.0)
    } else {
        std::path::Path::new(&pad.file_path)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_string()
    };
    let max_sub = ((rect.width() - 24.0) / 6.4) as usize;
    let short_sub = if sub.chars().count() > max_sub.max(14) {
        format!("{}…", sub.chars().take(max_sub.max(14) - 1).collect::<String>())
    } else {
        sub
    };
    p.text(
        pos2(rect.center().x, rect.bottom() - 16.0),
        egui::Align2::CENTER_CENTER,
        short_sub,
        egui::FontId::proportional(11.0),
        if playing { ACCENT_TEAL } else { Color32::from_rgba_unmultiplied(235, 235, 240, 170) },
    );

    // Sleek glowing bottom progress bar when playing
    if playing && progress > 0.005 {
        let bar_w = (rect.width() - 20.0) * progress.clamp(0.0, 1.0);
        let prog_r = Rect::from_min_size(pos2(rect.left() + 10.0, rect.bottom() - 5.0), vec2(bar_w, 3.5));
        p.rect_filled(prog_r, CornerRadius::same(2), ACCENT_TEAL);
    }
}

fn render_pad_editor_modal(
    ctx: &egui::Context,
    ctrl: &mut AudioController,
    state: &mut SoundboardViewState,
    tex_cache: &mut TextureCache,
    pad_id: i32,
    open: &mut bool,
) {
    let Some(idx) = ctrl.config.sound_pads.iter().position(|p| p.id == pad_id) else {
        *open = false;
        return;
    };

    if state.cached_waveform_pad != pad_id {
        state.cached_waveform_pad = pad_id;
        state.confirm_delete = false;
        state.pad_reload_pending = false;
        state.pad_vol_reload_pending = false;
        refresh_waveform(state, pad_id);
    }

    let pstate = ctrl.pad_states.get(&pad_id).copied().unwrap_or_default();
    let playing = pstate.is_playing != 0;

    let mut reload_pad = false;
    let mut close_clicked = false;
    let mut delete_clicked = false;
    let modal_sz = clamp_modal_size(ctx, vec2(680.0, 625.0));

    egui::Window::new("Edit Sound Pad")
        .id(egui::Id::new("bss_pad_editor_modal"))
        .collapsible(false)
        .resizable(false)
        .fixed_size(modal_sz)
        .anchor(egui::Align2::CENTER_CENTER, vec2(0.0, 0.0))
        .frame(
            egui::Frame::window(&ctx.style())
                .fill(Color32::from_rgb(0x1A, 0x1A, 0x1D))
                .stroke(Stroke::new(1.0_f32, Color32::from_rgb(0x34, 0x34, 0x39)))
                .corner_radius(CornerRadius::same(14))
                .inner_margin(18.0),
        )
        .open(open)
        .show(ctx, |ui| {
            ScrollArea::vertical().max_height((modal_sz.y - 102.0).max(200.0)).show(ui, |ui| {
            // === SECTION 1: Live Preview Card + Appearance Controls ===
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = 16.0;

                // Live 132x122 Pad Preview Tile
                let preview_pad = ctrl.config.sound_pads[idx].clone();
                let (prect, presp) = ui.allocate_exact_size(vec2(138.0, 126.0), Sense::click());
                if ui.is_rect_visible(prect) {
                    let dummy = Rect::NOTHING;
                    draw_sound_pad_card(
                        ctx,
                        ui.painter(),
                        tex_cache,
                        prect,
                        &preview_pad,
                        playing,
                        pstate.progress,
                        presp.hovered(),
                        false,
                        false,
                        dummy,
                        dummy,
                    );
                }
                if presp.on_hover_text("Click to preview pad").clicked() && !preview_pad.file_path.is_empty() {
                    if playing {
                        unsafe { bss_soundboard_stop_pad(pad_id) };
                    } else {
                        unsafe { bss_soundboard_trigger(pad_id) };
                    }
                }

                // Right Column: Name, Category, Icon Strip, Color Swatches, Cover Art
                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 8.0;

                    ui.horizontal(|ui| {
                        ui.label(RichText::new("Name").size(12.0).color(TEXT_SECONDARY));
                        if ui
                            .add(egui::TextEdit::singleline(&mut ctrl.config.sound_pads[idx].name).desired_width(210.0))
                            .changed()
                        {
                            ctrl.mark_dirty();
                        }
                        ui.add_space(6.0);
                        ui.label(RichText::new("Category").size(12.0).color(TEXT_SECONDARY));
                        let mut known_cats = ctrl.config.settings.soundboard_categories.clone();
                        if !known_cats.iter().any(|c| c.eq_ignore_ascii_case("Main")) {
                            known_cats.insert(0, "Main".into());
                        }
                        let cur_bank = ctrl.config.sound_pads[idx].bank.clone();
                        egui::ComboBox::from_id_salt("pad_category_combo")
                            .selected_text(if cur_bank.is_empty() { "Main" } else { cur_bank.as_str() })
                            .width(120.0)
                            .show_ui(ui, |ui| {
                                for c in &known_cats {
                                    let sel = cur_bank.eq_ignore_ascii_case(c);
                                    if ui.selectable_label(sel, c).clicked() {
                                        ctrl.config.sound_pads[idx].bank = c.clone();
                                        ctrl.mark_dirty();
                                    }
                                }
                            });
                    });

                    // Crisp Icon Picker Strip
                    ui.horizontal(|ui| {
                        ui.label(RichText::new("Icon").size(12.0).color(TEXT_SECONDARY));
                        ui.add_space(4.0);
                        let cur_icon = Icon::from_pad_tag(&ctrl.config.sound_pads[idx].emoji);
                        for (tag, ic) in PAD_ICON_CHOICES {
                            let active = cur_icon == ic;
                            let (ir, iresp) = ui.allocate_exact_size(vec2(30.0, 30.0), Sense::click());
                            if ui.is_rect_visible(ir) {
                                let bg = if active {
                                    ACCENT_TEAL_DIM
                                } else if iresp.hovered() {
                                    BG_CARD_HOVER
                                } else {
                                    BG_CARD
                                };
                                let brd = if active { ACCENT_TEAL } else { BORDER_SUBTLE };
                                ui.painter().rect_filled(ir, CornerRadius::same(7), bg);
                                ui.painter().rect_stroke(ir, CornerRadius::same(7), Stroke::new(1.0_f32, brd), StrokeKind::Inside);
                                draw_icon(ui.painter(), ic, ir.center(), 16.0, if active { ACCENT_TEAL } else { TEXT_PRIMARY });
                            }
                            if iresp.on_hover_text(tag).clicked() {
                                ctrl.config.sound_pads[idx].emoji = tag.to_string();
                                ctrl.mark_dirty();
                            }
                        }
                    });

                    // Color Swatches + Cover Image Picker
                    ui.horizontal(|ui| {
                        ui.label(RichText::new("Accent").size(12.0).color(TEXT_SECONDARY));
                        let cur_hex = ctrl.config.sound_pads[idx].color_hex.clone();
                        for hex in PAD_SWATCHES {
                            let c = parse_hex_color(hex, ACCENT_TEAL);
                            let selected = cur_hex.eq_ignore_ascii_case(hex);
                            let (r, resp) = ui.allocate_exact_size(vec2(22.0, 22.0), Sense::click());
                            ui.painter().rect_filled(r, CornerRadius::same(6), c);
                            if selected {
                                ui.painter().rect_stroke(r, CornerRadius::same(6), Stroke::new(2.0_f32, Color32::WHITE), StrokeKind::Inside);
                            }
                            if resp.clicked() {
                                ctrl.config.sound_pads[idx].color_hex = hex.to_string();
                                ctrl.mark_dirty();
                            }
                        }

                        ui.add_space(6.0);
                        let has_img = !ctrl.config.sound_pads[idx].image_path.is_empty();
                        if icon_pill_btn(ui, Icon::Image, "Cover Art", BG_CARD, BORDER_SUBTLE, TEXT_PRIMARY, 26.0).clicked() {
                            if let Some(p) = win32::open_file_dialog(
                                "Choose Pad Cover Image",
                                "Images (*.png;*.jpg;*.webp)",
                                "*.png;*.jpg;*.jpeg;*.webp",
                            ) {
                                ctrl.config.sound_pads[idx].image_path = p.to_string_lossy().to_string();
                                ctrl.mark_dirty();
                            }
                        }
                        if has_img && ui.small_button("Clear").clicked() {
                            ctrl.config.sound_pads[idx].image_path.clear();
                            ctrl.mark_dirty();
                        }
                    });
                });
            });

            ui.add_space(14.0);

            // === SECTION 2: Audio Source & Interactive Waveform Trim / Fade Studio ===
            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                .corner_radius(CornerRadius::same(11))
                .inner_margin(12.0)
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        let (fr, _) = ui.allocate_exact_size(vec2(18.0, 18.0), Sense::hover());
                        draw_icon(ui.painter(), Icon::FolderAudio, fr.center(), 16.0, ACCENT_TEAL);

                        let fp = ctrl.config.sound_pads[idx].file_path.clone();
                        let fname = if fp.is_empty() {
                            "No audio file selected — click Browse Audio".to_string()
                        } else {
                            let name = std::path::Path::new(&fp)
                                .file_name()
                                .and_then(|s| s.to_str())
                                .unwrap_or(&fp);
                            if state.waveform_duration > 0.01 {
                                format!("{}   ({})", name, format_sec(state.waveform_duration))
                            } else {
                                name.to_string()
                            }
                        };
                        ui.add(
                            egui::Label::new(
                                RichText::new(fname)
                                    .size(12.5)
                                    .color(if fp.is_empty() { TEXT_MUTED } else { TEXT_PRIMARY }),
                            )
                            .truncate(),
                        );

                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if icon_pill_btn(ui, Icon::FolderAudio, "Browse Audio", BG_ELEVATED, BORDER_SUBTLE, TEXT_PRIMARY, 28.0).clicked() {
                                if let Some(p) = win32::open_file_dialog(
                                    "Choose Sound File",
                                    "Audio (*.wav;*.mp3;*.flac;*.ogg;*.m4a)",
                                    "*.wav;*.mp3;*.flac;*.ogg;*.m4a",
                                ) {
                                    ctrl.config.sound_pads[idx].file_path = p.to_string_lossy().to_string();
                                    ctrl.config.sound_pads[idx].trim_start_sec = 0.0;
                                    ctrl.config.sound_pads[idx].trim_end_sec = 0.0;
                                    reload_pad = true;
                                }
                            }
                        });
                    });

                    ui.add_space(10.0);

                    // Interactive Waveform Canvas with Trim Handles, Fade Envelopes & Live Playhead
                    let has_audio = state.waveform_duration > 0.01;
                    let dur = state.waveform_duration.max(0.1);
                    let pad_mut = &mut ctrl.config.sound_pads[idx];
                    let (wf_changed, wf_committed) = draw_waveform_canvas(ui, &state.waveform_peaks, dur, pad_mut, playing, pstate.progress);
                    if wf_changed {
                        state.pad_reload_pending = true;
                        ctrl.mark_dirty();
                    }
                    if wf_committed {
                        reload_pad = true;
                    }

                    ui.add_space(8.0);

                    // 2x2 Precision Trim & Fade Sliders (re-decode ONLY on drag release / focus loss!)
                    if has_audio && ctrl.config.sound_pads[idx].trim_end_sec <= 0.0 {
                        ctrl.config.sound_pads[idx].trim_end_sec = state.waveform_duration;
                        ctrl.mark_dirty();
                    }
                    ui.add_enabled_ui(has_audio, |ui| {
                        ui.columns(2, |cols| {
                            cols[0].horizontal(|ui| {
                                ui.add_sized(vec2(72.0, 20.0), egui::Label::new(RichText::new("Trim Start").size(12.0).color(TEXT_SECONDARY)));
                                let max_start = (ctrl.config.sound_pads[idx].trim_end_sec - 0.05).max(0.0).min(dur);
                                let r = ui.add(egui::Slider::new(&mut ctrl.config.sound_pads[idx].trim_start_sec, 0.0..=max_start).fixed_decimals(2).suffix("s"));
                                if r.changed() {
                                    state.pad_reload_pending = true;
                                    ctrl.mark_dirty();
                                }
                                if (r.drag_stopped() || r.lost_focus()) && state.pad_reload_pending {
                                    reload_pad = true;
                                }
                            });
                            cols[1].horizontal(|ui| {
                                ui.add_sized(vec2(72.0, 20.0), egui::Label::new(RichText::new("Trim End").size(12.0).color(TEXT_SECONDARY)));
                                let min_end = (ctrl.config.sound_pads[idx].trim_start_sec + 0.05).min(dur);
                                let r = ui.add(egui::Slider::new(&mut ctrl.config.sound_pads[idx].trim_end_sec, min_end..=dur).fixed_decimals(2).suffix("s"));
                                if r.changed() {
                                    state.pad_reload_pending = true;
                                    ctrl.mark_dirty();
                                }
                                if (r.drag_stopped() || r.lost_focus()) && state.pad_reload_pending {
                                    reload_pad = true;
                                }
                            });
                        });
                        ui.add_space(4.0);
                        ui.columns(2, |cols| {
                            cols[0].horizontal(|ui| {
                                ui.add_sized(vec2(72.0, 20.0), egui::Label::new(RichText::new("Fade In").size(12.0).color(TEXT_SECONDARY)));
                                let r = ui.add(egui::Slider::new(&mut ctrl.config.sound_pads[idx].fade_in_sec, 0.0..=(dur * 0.5).min(5.0)).fixed_decimals(2).suffix("s"));
                                if r.changed() {
                                    state.pad_reload_pending = true;
                                    ctrl.mark_dirty();
                                }
                                if (r.drag_stopped() || r.lost_focus()) && state.pad_reload_pending {
                                    reload_pad = true;
                                }
                            });
                            cols[1].horizontal(|ui| {
                                ui.add_sized(vec2(72.0, 20.0), egui::Label::new(RichText::new("Fade Out").size(12.0).color(TEXT_SECONDARY)));
                                let r = ui.add(egui::Slider::new(&mut ctrl.config.sound_pads[idx].fade_out_sec, 0.0..=(dur * 0.5).min(5.0)).fixed_decimals(2).suffix("s"));
                                if r.changed() {
                                    state.pad_reload_pending = true;
                                    ctrl.mark_dirty();
                                }
                                if (r.drag_stopped() || r.lost_focus()) && state.pad_reload_pending {
                                    reload_pad = true;
                                }
                            });
                        });
                    });
                });

            ui.add_space(12.0);

            // === SECTION 3: Playback Mode, Volume & Global Hotkey Recorder ===
            egui::Frame::new()
                .fill(BG_CARD)
                .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                .corner_radius(CornerRadius::same(11))
                .inner_margin(12.0)
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    // Playback Mode Segmented Pill Control
                    ui.horizontal(|ui| {
                        ui.add_sized(vec2(92.0, 24.0), egui::Label::new(RichText::new("Play Mode").size(12.5).color(TEXT_SECONDARY)));
                        let modes = [(0, "Overlap"), (1, "Restart"), (2, "Toggle"), (3, "Loop")];
                        for (m, lbl) in modes {
                            let sel = ctrl.config.sound_pads[idx].play_mode == m;
                            if ui
                                .add(
                                    egui::Button::new(
                                        RichText::new(lbl)
                                            .size(12.0)
                                            .strong()
                                            .color(if sel { Color32::from_rgb(0x0D, 0x16, 0x14) } else { TEXT_SECONDARY }),
                                    )
                                    .fill(if sel { ACCENT_TEAL } else { Color32::from_rgb(0x28, 0x28, 0x2C) })
                                    .stroke(Stroke::new(1.0_f32, if sel { ACCENT_TEAL } else { BORDER_SUBTLE }))
                                    .corner_radius(CornerRadius::same(7))
                                    .min_size(vec2(78.0, 26.0)),
                                )
                                .clicked()
                            {
                                ctrl.config.sound_pads[idx].play_mode = m;
                                reload_pad = true;
                            }
                        }
                    });

                    ui.add_space(8.0);

                    // Pad Volume (deferred engine sync on release or click!)
                    ui.horizontal(|ui| {
                        ui.add_sized(vec2(92.0, 24.0), egui::Label::new(RichText::new("Pad Volume").size(12.5).color(TEXT_SECONDARY)));
                        let mut pv = ctrl.config.sound_pads[idx].volume;
                        if meter_slider_full(ui, &mut pv, 1.5, 0.90, 0.0, false, 290.0, 8.5, 7.0) {
                            ctrl.config.sound_pads[idx].volume = pv;
                            state.pad_vol_reload_pending = true;
                            ctrl.mark_dirty();
                        }
                        if state.pad_vol_reload_pending && !ui.ctx().input(|i| i.pointer.primary_down()) {
                            reload_pad = true;
                        }
                        ui.label(RichText::new(format!("{:.0}%", pv * 100.0)).size(12.5).strong().color(ACCENT_TEAL));
                        if ui.small_button("Reset").clicked() {
                            ctrl.config.sound_pads[idx].volume = 0.90;
                            reload_pad = true;
                        }
                    });

                    ui.add_space(8.0);

                    // Unified Global Hotkey Recorder (Esc cancels, shows Conflict badge!)
                    ui.horizontal(|ui| {
                        ui.add_sized(vec2(92.0, 24.0), egui::Label::new(RichText::new("Global Hotkey").size(12.5).color(TEXT_SECONDARY)));
                        let mut hk = ctrl.config.sound_pads[idx].hotkey.clone();
                        let failed = ctrl.failed_hotkeys.clone();
                        if hotkey_recorder_row(ui, &mut hk, &mut state.recording_hotkey, &failed) {
                            ctrl.config.sound_pads[idx].hotkey = hk;
                            ctrl.rebuild_hotkey_map();
                            ctrl.mark_dirty();
                        }
                    });

                    let hk_cur = &ctrl.config.sound_pads[idx].hotkey;
                    if !hk_cur.is_empty() && !hk_cur.contains('+') {
                        ui.add_space(4.0);
                        ui.horizontal(|ui| {
                            let (ar, _) = ui.allocate_exact_size(vec2(15.0, 15.0), Sense::hover());
                            draw_icon(ui.painter(), Icon::Alert, ar.center(), 14.0, ACCENT_AMBER);
                            ui.label(
                                RichText::new("Single bare key without Ctrl/Alt/Shift may interfere with typing in games or apps.")
                                    .size(11.5)
                                    .color(ACCENT_AMBER),
                            );
                        });
                    }
                });
            });

            ui.add_space(12.0);

            // === Footer Action Row ===
            ui.horizontal(|ui| {
                if state.confirm_delete {
                    if ui
                        .add(
                            egui::Button::new(RichText::new("Confirm Delete").size(12.5).color(Color32::WHITE).strong())
                                .fill(ACCENT_RED)
                                .corner_radius(CornerRadius::same(7))
                                .min_size(vec2(115.0, 32.0)),
                        )
                        .clicked()
                    {
                        delete_clicked = true;
                    }
                    if ui.button("Cancel").clicked() {
                        state.confirm_delete = false;
                    }
                } else if icon_pill_btn(
                    ui,
                    Icon::Trash,
                    "Delete Pad",
                    Color32::from_rgb(0x2E, 0x1A, 0x1C),
                    BORDER_MUTED,
                    ACCENT_RED,
                    32.0,
                )
                .clicked()
                {
                    state.confirm_delete = true;
                }

                ui.add_space(8.0);
                if playing {
                    if icon_pill_btn(ui, Icon::Stop, "Stop Preview", Color32::from_rgb(0x42, 0x1E, 0x22), ACCENT_RED, ACCENT_RED, 32.0).clicked() {
                        unsafe { bss_soundboard_stop_pad(pad_id) };
                    }
                } else if icon_pill_btn(ui, Icon::Play, "Preview Sound", BG_CARD, BORDER_SUBTLE, TEXT_PRIMARY, 32.0).clicked() {
                    unsafe { bss_soundboard_trigger(pad_id) };
                }

                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if ui
                        .add(
                            egui::Button::new(RichText::new("Done").size(13.0).color(Color32::from_rgb(0x0C, 0x16, 0x14)).strong())
                                .fill(ACCENT_TEAL)
                                .corner_radius(CornerRadius::same(8))
                                .min_size(vec2(96.0, 32.0)),
                        )
                        .clicked()
                    {
                        close_clicked = true;
                    }
                });
            });
        });

    if delete_clicked {
        unsafe { bss_soundboard_unload_pad(pad_id) };
        ctrl.config.sound_pads.retain(|x| x.id != pad_id);
        state.cached_waveform_pad = -1;
        state.waveform_peaks.clear();
        state.waveform_duration = 0.0;
        state.pad_reload_pending = false;
        state.pad_vol_reload_pending = false;
        ctrl.rebuild_hotkey_map();
        ctrl.mark_dirty();
        *open = false;
        return;
    }

    if reload_pad || ((close_clicked || !*open) && (state.pad_reload_pending || state.pad_vol_reload_pending)) {
        state.pad_reload_pending = false;
        state.pad_vol_reload_pending = false;
        let pad_copy = ctrl.config.sound_pads[idx].clone();
        ctrl.load_sound_pad_to_engine(&pad_copy);
        refresh_waveform(state, pad_id);
        ctrl.mark_dirty();
    }
    if close_clicked {
        *open = false;
    }
}

fn refresh_waveform(state: &mut SoundboardViewState, pad_id: i32) {
    let mut peaks = vec![0.0f32; 180];
    let mut dur = 0.0f32;
    let n = unsafe { bss_soundboard_get_waveform(pad_id, peaks.as_mut_ptr(), peaks.len() as i32, &mut dur) };
    if n > 0 {
        peaks.truncate(n as usize);
        state.waveform_peaks = peaks;
        state.waveform_duration = dur;
    } else {
        state.waveform_peaks.clear();
        state.waveform_duration = 0.0;
    }
}

fn draw_waveform_canvas(
    ui: &mut Ui,
    peaks: &[f32],
    dur: f32,
    pad: &mut SoundPadModel,
    playing: bool,
    progress: f32,
) -> (bool, bool) {
    let (rect, resp) = ui.allocate_exact_size(vec2(ui.available_width(), 116.0), Sense::click_and_drag());
    let mut changed = false;
    let committed = resp.drag_stopped();

    let trim_end = if pad.trim_end_sec > 0.01 { pad.trim_end_sec.min(dur) } else { dur };
    let x_start = rect.left() + (pad.trim_start_sec / dur).clamp(0.0, 1.0) * rect.width();
    let x_end = rect.left() + (trim_end / dur).clamp(0.0, 1.0) * rect.width();

    if !peaks.is_empty() && resp.dragged() {
        if let Some(pos) = resp.interact_pointer_pos() {
            let t = ((pos.x - rect.left()) / rect.width().max(1.0)).clamp(0.0, 1.0) * dur;
            if (pos.x - x_start).abs() < (pos.x - x_end).abs() {
                pad.trim_start_sec = t.min((trim_end - 0.05).max(0.0));
            } else {
                pad.trim_end_sec = t.max((pad.trim_start_sec + 0.05).min(dur));
            }
            changed = true;
        }
    }

    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect_filled(rect, CornerRadius::same(9), Color32::from_rgb(0x13, 0x13, 0x16));
        p.rect_stroke(rect, CornerRadius::same(9), Stroke::new(1.0_f32, BORDER_SUBTLE), StrokeKind::Inside);

        // Waveform bars (only draw center hairline when waveform is loaded!)
        let cy = rect.center().y;
        if !peaks.is_empty() {
            p.line_segment(
                [pos2(rect.left() + 2.0, cy), pos2(rect.right() - 2.0, cy)],
                Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 16)),
            );
            let bw = rect.width() / peaks.len() as f32;
            let half = rect.height() * 0.43;
            for (i, &pk) in peaks.iter().enumerate() {
                let x = rect.left() + i as f32 * bw + bw * 0.5;
                let h = (pk.clamp(0.0, 1.0) * half).max(1.8);
                let inside = x >= x_start && x <= x_end;
                let col = if inside { ACCENT_TEAL } else { Color32::from_rgb(0x38, 0x38, 0x42) };
                p.line_segment([pos2(x, cy - h), pos2(x, cy + h)], Stroke::new((bw * 0.72).max(1.5), col));
            }
        } else {
            p.text(
                rect.center(),
                egui::Align2::CENTER_CENTER,
                "Browse an audio file to inspect & trim its waveform",
                egui::FontId::proportional(12.0),
                TEXT_MUTED,
            );
        }

        // Trimmed-out dim masks
        if x_start > rect.left() + 1.0 {
            p.rect_filled(Rect::from_min_max(rect.min, pos2(x_start, rect.max.y)), CornerRadius::ZERO, Color32::from_black_alpha(130));
        }
        if x_end < rect.right() - 1.0 {
            p.rect_filled(Rect::from_min_max(pos2(x_end, rect.min.y), rect.max), CornerRadius::ZERO, Color32::from_black_alpha(130));
        }

        // Fade-In / Fade-Out visual envelope curves
        if pad.fade_in_sec > 0.01 {
            let fx = (x_start + (pad.fade_in_sec / dur) * rect.width()).min(x_end);
            p.line_segment([pos2(x_start, rect.bottom() - 4.0), pos2(fx, rect.top() + 6.0)], Stroke::new(1.8_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 210)));
        }
        if pad.fade_out_sec > 0.01 {
            let fx = (x_end - (pad.fade_out_sec / dur) * rect.width()).max(x_start);
            p.line_segment([pos2(fx, rect.top() + 6.0), pos2(x_end, rect.bottom() - 4.0)], Stroke::new(1.8_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 210)));
        }

        // Draggable Amber Trim Handles with top grip pills
        for (hx, is_start) in [(x_start, true), (x_end, false)] {
            p.line_segment([pos2(hx, rect.top()), pos2(hx, rect.bottom())], Stroke::new(2.0_f32, ACCENT_AMBER));
            let grip = Rect::from_center_size(pos2(hx, rect.top() + 8.0), vec2(10.0, 14.0));
            p.rect_filled(grip, CornerRadius::same(3), ACCENT_AMBER);
            if !peaks.is_empty() {
                let ts = if is_start { format_sec(pad.trim_start_sec) } else { format_sec(trim_end) };
                let align = if is_start { egui::Align2::LEFT_BOTTOM } else { egui::Align2::RIGHT_BOTTOM };
                let lx = if is_start { (hx + 5.0).min(rect.right() - 46.0) } else { (hx - 5.0).max(rect.left() + 46.0) };
                p.text(pos2(lx, rect.bottom() - 4.0), align, ts, egui::FontId::proportional(10.0), ACCENT_AMBER);
            }
        }

        // Live moving playhead line during preview!
        if playing && progress > 0.0 {
            let px = x_start + (x_end - x_start) * progress.clamp(0.0, 1.0);
            p.line_segment([pos2(px, rect.top()), pos2(px, rect.bottom())], Stroke::new(2.0_f32, Color32::WHITE));
        }
    }
    (changed, committed)
}
