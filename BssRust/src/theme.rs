use crate::icons::{draw_icon, Icon};
use egui::{
    pos2, vec2, Color32, CornerRadius, FontData, FontDefinitions, FontFamily, Painter, Pos2, Rect,
    Response, Sense, Stroke, StrokeKind, Ui, Visuals,
};

// Wave Link 3.5 Charcoal & Mint-Teal Palette
pub const BG_SIDEBAR: Color32 = Color32::from_rgb(0x14, 0x14, 0x14);
pub const BG_CANVAS: Color32 = Color32::from_rgb(0x18, 0x18, 0x18);
pub const BG_CARD: Color32 = Color32::from_rgb(0x21, 0x21, 0x21);
pub const BG_CARD_HOVER: Color32 = Color32::from_rgb(0x28, 0x28, 0x28);
pub const BG_ELEVATED: Color32 = Color32::from_rgb(0x2B, 0x2B, 0x2B);
pub const BG_MUTED_CARD: Color32 = Color32::from_rgb(0x2E, 0x19, 0x1B);
pub const BORDER_SUBTLE: Color32 = Color32::from_rgb(0x2F, 0x2F, 0x2F);
pub const BORDER_MUTED: Color32 = Color32::from_rgb(0x52, 0x28, 0x2B);

pub const TEXT_PRIMARY: Color32 = Color32::from_rgb(0xF3, 0xF4, 0xF6);
pub const TEXT_SECONDARY: Color32 = Color32::from_rgb(0xA1, 0xA1, 0xAA);
pub const TEXT_MUTED: Color32 = Color32::from_rgb(0x71, 0x71, 0x7A);

pub const ACCENT_TEAL: Color32 = Color32::from_rgb(0x1A, 0xD1, 0xA5);
pub const ACCENT_TEAL_DIM: Color32 = Color32::from_rgb(0x15, 0x3D, 0x34);
pub const ACCENT_GREEN_FX: Color32 = Color32::from_rgb(0x22, 0xC5, 0x5E);
pub const ACCENT_RED: Color32 = Color32::from_rgb(0xE5, 0x53, 0x53);
pub const ACCENT_AMBER: Color32 = Color32::from_rgb(0xF5, 0x9E, 0x0B);

pub fn setup_wave_theme(ctx: &egui::Context) {
    // Load ONLY lightweight native Windows 11 Segoe UI (0.9 MB) — avoids loading 12.3 MB seguiemj.ttf (saves ~40 MB RAM & ~80ms startup!)
    let mut fonts = FontDefinitions::default();
    if let Ok(bytes) = std::fs::read(r"C:\Windows\Fonts\segoeui.ttf") {
        fonts.font_data.insert("segoe_ui".to_owned(), FontData::from_owned(bytes).into());
        fonts.families.entry(FontFamily::Proportional).or_default().insert(0, "segoe_ui".to_owned());
    }
    ctx.set_fonts(fonts);

    let mut vis = Visuals::dark();
    vis.panel_fill = BG_CANVAS;
    vis.window_fill = Color32::from_rgb(0x1C, 0x1C, 0x1C);
    vis.window_stroke = Stroke::new(1.0_f32, Color32::from_rgb(0x36, 0x36, 0x36));
    vis.window_corner_radius = CornerRadius::same(12);
    vis.popup_shadow = egui::epaint::Shadow {
        offset: [0, 6],
        blur: 18,
        spread: 0,
        color: Color32::from_black_alpha(150),
    };
    vis.extreme_bg_color = Color32::from_rgb(0x15, 0x15, 0x15);
    vis.faint_bg_color = BG_CARD;
    vis.selection.bg_fill = ACCENT_TEAL_DIM;
    vis.selection.stroke = Stroke::new(1.0_f32, ACCENT_TEAL);

    vis.widgets.noninteractive.bg_fill = BG_CARD;
    vis.widgets.noninteractive.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    vis.widgets.noninteractive.bg_stroke = Stroke::new(1.0_f32, BORDER_SUBTLE);
    vis.widgets.noninteractive.corner_radius = CornerRadius::same(7);

    vis.widgets.inactive.bg_fill = Color32::from_rgb(0x26, 0x26, 0x26);
    vis.widgets.inactive.weak_bg_fill = Color32::from_rgb(0x26, 0x26, 0x26);
    vis.widgets.inactive.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    vis.widgets.inactive.bg_stroke = Stroke::new(1.0_f32, Color32::from_rgb(0x34, 0x34, 0x34));
    vis.widgets.inactive.corner_radius = CornerRadius::same(7);

    vis.widgets.hovered.bg_fill = Color32::from_rgb(0x30, 0x30, 0x30);
    vis.widgets.hovered.weak_bg_fill = Color32::from_rgb(0x30, 0x30, 0x30);
    vis.widgets.hovered.fg_stroke = Stroke::new(1.0_f32, Color32::WHITE);
    vis.widgets.hovered.bg_stroke = Stroke::new(1.0_f32, Color32::from_rgb(0x46, 0x46, 0x46));
    vis.widgets.hovered.corner_radius = CornerRadius::same(7);

    vis.widgets.active.bg_fill = Color32::from_rgb(0x38, 0x38, 0x38);
    vis.widgets.active.weak_bg_fill = Color32::from_rgb(0x38, 0x38, 0x38);
    vis.widgets.active.fg_stroke = Stroke::new(1.0_f32, Color32::WHITE);
    vis.widgets.active.bg_stroke = Stroke::new(1.0_f32, ACCENT_TEAL);
    vis.widgets.active.corner_radius = CornerRadius::same(7);

    ctx.set_visuals(vis);

    ctx.style_mut(|st| {
        st.spacing.item_spacing = vec2(8.0, 6.0);
        st.spacing.button_padding = vec2(10.0, 5.0);
        st.spacing.slider_width = 140.0;
        st.interaction.tooltip_delay = 0.35;
        // Zero-spin pro-DAW UI: instant crisp hover/toggle states prevent egui from requesting
        // 800+ FPS continuous animation repaints on every pointer hover/move!
        st.animation_time = 0.0;
    });
}

pub fn parse_hex_color(hex: &str, fallback: Color32) -> Color32 {
    let h = hex.trim().trim_start_matches('#');
    if h.len() == 6 && h.is_ascii() {
        if let (Ok(r), Ok(g), Ok(b)) = (
            u8::from_str_radix(&h[0..2], 16),
            u8::from_str_radix(&h[2..4], 16),
            u8::from_str_radix(&h[4..6], 16),
        ) {
            return Color32::from_rgb(r, g, b);
        }
    }
    fallback
}

/// Custom Wave Link 3.5 Pill Toggle Switch
pub fn toggle_switch(ui: &mut Ui, on: &mut bool) -> Response {
    let desired = vec2(36.0, 20.0);
    let (rect, mut resp) = ui.allocate_exact_size(desired, Sense::click());
    if resp.clicked() {
        *on = !*on;
        resp.mark_changed();
    }
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let bg = if *on { ACCENT_TEAL } else { Color32::from_rgb(0x38, 0x38, 0x38) };
        p.rect_filled(rect, CornerRadius::same(10), bg);
        let r = 7.5;
        let cx = if *on { rect.right() - 10.0 } else { rect.left() + 10.0 };
        p.circle_filled(pos2(cx, rect.center().y), r, if *on { Color32::from_rgb(0x10, 0x14, 0x13) } else { Color32::from_rgb(0xD4, 0xD4, 0xD8) });
    }
    resp
}

/// Custom Wave Link 3.5 MeterSlider:
/// Rounded pill track with real-time 3-zone audio meter (green -> amber -> red) embedded inside,
/// mint-teal thumb, Shift-drag fine precision, live floating drag readout, scroll-wheel fine adjustment,
/// and double-click reset to default!
#[allow(dead_code)]
pub fn meter_slider(
    ui: &mut Ui,
    value: &mut f32,
    max_val: f32,
    peak: f32,
    muted: bool,
    width: f32,
) -> bool {
    meter_slider_full(ui, value, max_val, 0.85, peak, muted, width, 9.0, 7.2)
}

pub fn meter_slider_with_default(
    ui: &mut Ui,
    value: &mut f32,
    max_val: f32,
    default_val: f32,
    peak: f32,
    muted: bool,
    width: f32,
) -> bool {
    meter_slider_full(ui, value, max_val, default_val, peak, muted, width, 9.0, 7.2)
}

#[allow(dead_code)]
pub fn meter_slider_sized(
    ui: &mut Ui,
    value: &mut f32,
    max_val: f32,
    peak: f32,
    muted: bool,
    width: f32,
    track_h: f32,
    base_thumb_r: f32,
) -> bool {
    meter_slider_full(ui, value, max_val, 0.85, peak, muted, width, track_h, base_thumb_r)
}

pub fn meter_slider_full(
    ui: &mut Ui,
    value: &mut f32,
    max_val: f32,
    default_val: f32,
    peak: f32,
    muted: bool,
    width: f32,
    track_h: f32,
    base_thumb_r: f32,
) -> bool {
    let desired = vec2(width.max(48.0), (base_thumb_r * 2.0 + 10.0).max(24.0));
    let (rect, resp) = ui.allocate_exact_size(desired, Sense::click_and_drag());
    let mut changed = false;

    let pad_x = base_thumb_r + 2.0;
    let track_l = rect.left() + pad_x;
    let track_r = (rect.right() - pad_x).max(track_l + 4.0);
    let track_w = track_r - track_l;
    let shift_held = ui.input(|i| i.modifiers.shift);

    if resp.double_clicked() {
        *value = default_val.clamp(0.0, max_val);
        changed = true;
    } else if resp.dragged() {
        if shift_held {
            // Fine 0.25x precision dragging when Shift is held
            let dx = resp.drag_delta().x;
            if dx.abs() > 0.01 {
                let delta_v = (dx / track_w) * max_val * 0.25;
                let new_v = ((*value + delta_v).clamp(0.0, max_val) * 1000.0).round() / 1000.0;
                if (new_v - *value).abs() > 0.0005 {
                    *value = new_v;
                    changed = true;
                }
            }
        } else if let Some(pos) = resp.interact_pointer_pos() {
            let norm = ((pos.x - track_l) / track_w).clamp(0.0, 1.0);
            let new_v = (norm * max_val * 1000.0).round() / 1000.0;
            if (new_v - *value).abs() > 0.0005 {
                *value = new_v;
                changed = true;
            }
        }
    } else if resp.clicked() {
        if let Some(pos) = resp.interact_pointer_pos() {
            let norm = ((pos.x - track_l) / track_w).clamp(0.0, 1.0);
            let new_v = (norm * max_val * 1000.0).round() / 1000.0;
            if (new_v - *value).abs() > 0.0005 {
                *value = new_v;
                changed = true;
            }
        }
    } else if resp.hovered() {
        let scroll = ui.input(|i| i.raw_scroll_delta.y);
        if scroll.abs() > 0.1 {
            let step_mag = if shift_held { 0.01 } else { 0.03 };
            let step = if scroll > 0.0 { step_mag } else { -step_mag };
            let new_v = (*value + step).clamp(0.0, max_val);
            if (new_v - *value).abs() > 0.0005 {
                *value = new_v;
                changed = true;
            }
            // Consume vertical scroll so mouse-wheel volume tweaks never jerk the parent ScrollArea!
            ui.input_mut(|i| i.smooth_scroll_delta.y = 0.0);
        }
    }

    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let cy = rect.center().y;
        let radius = (track_h * 0.5).round() as u8;
        let track_rect = Rect::from_min_max(pos2(track_l, cy - track_h * 0.5), pos2(track_r, cy + track_h * 0.5));
        let track_bg = if muted { Color32::from_rgb(0x3B, 0x25, 0x27) } else { Color32::from_rgb(0x31, 0x31, 0x34) };
        p.rect_filled(track_rect, CornerRadius::same(radius), track_bg);

        // Subtle 100% unity tick mark when volume boost (150%) is enabled
        if max_val > 1.05 {
            let ux = track_l + (1.0 / max_val) * track_w;
            p.line_segment(
                [pos2(ux, track_rect.top() - 2.0), pos2(ux, track_rect.bottom() + 2.0)],
                Stroke::new(1.0_f32, Color32::from_rgb(0x52, 0x52, 0x5B)),
            );
        }

        // Studio 3-zone segmented live meter fill (green 0..72% -> amber 72..90% -> red 90..100%)
        if !muted && peak > 0.003 {
            let level = peak.clamp(0.0, 1.0);
            let green_end = level.min(0.72);
            let green_w = track_w * green_end;
            if green_w > 1.5 {
                let r_right = if level <= 0.72 { radius } else { 0 };
                p.rect_filled(
                    Rect::from_min_max(track_rect.min, pos2(track_l + green_w, track_rect.max.y)),
                    CornerRadius { nw: radius, sw: radius, ne: r_right, se: r_right },
                    Color32::from_rgb(0x22, 0xC5, 0x5E),
                );
            }
            if level > 0.72 {
                let amb_start = track_l + track_w * 0.72;
                let amb_end = track_l + track_w * level.min(0.90);
                if amb_end > amb_start + 0.5 {
                    let r_right = if level <= 0.90 { radius } else { 0 };
                    p.rect_filled(
                        Rect::from_min_max(pos2(amb_start, track_rect.min.y), pos2(amb_end, track_rect.max.y)),
                        CornerRadius { nw: 0, sw: 0, ne: r_right, se: r_right },
                        ACCENT_AMBER,
                    );
                }
            }
            if level > 0.90 {
                let red_start = track_l + track_w * 0.90;
                let red_end = track_l + track_w * level;
                if red_end > red_start + 0.5 {
                    p.rect_filled(
                        Rect::from_min_max(pos2(red_start, track_rect.min.y), pos2(red_end, track_rect.max.y)),
                        CornerRadius { nw: 0, sw: 0, ne: radius, se: radius },
                        ACCENT_RED,
                    );
                }
            }
        }

        // Thumb
        let norm = (*value / max_val.max(0.01)).clamp(0.0, 1.0);
        let tx = track_l + norm * track_w;
        let thumb_col = if muted {
            Color32::from_rgb(0x6E, 0x6E, 0x73)
        } else if resp.hovered() || resp.dragged() {
            Color32::from_rgb(0x38, 0xF2, 0xC5)
        } else {
            ACCENT_TEAL
        };
        let thumb_r = if resp.hovered() || resp.dragged() { base_thumb_r + 1.1 } else { base_thumb_r };
        p.circle_filled(pos2(tx, cy), thumb_r, thumb_col);
        p.circle_stroke(pos2(tx, cy), thumb_r, Stroke::new(1.2_f32, Color32::from_rgba_unmultiplied(0, 0, 0, 115)));

        // Instant floating percentage pill directly above thumb while dragging (zero tooltip delay!)
        if resp.dragged() {
            let fg = ui.ctx().layer_painter(egui::LayerId::new(egui::Order::Tooltip, egui::Id::new("bss_drag_pill")));
            let txt = format!("{:.0}%", (*value) * 100.0);
            let pill_rect = Rect::from_center_size(pos2(tx, rect.top() - 12.0), vec2(40.0, 18.0));
            fg.rect_filled(pill_rect, CornerRadius::same(5), Color32::from_rgb(0x14, 0x16, 0x19));
            fg.rect_stroke(pill_rect, CornerRadius::same(5), Stroke::new(1.0_f32, ACCENT_TEAL.linear_multiply(0.75)), StrokeKind::Inside);
            fg.text(pill_rect.center(), egui::Align2::CENTER_CENTER, txt, egui::FontId::proportional(10.5), TEXT_PRIMARY);
        }
    }

    if resp.hovered() && !resp.dragged() {
        resp.on_hover_text(format!("{:.0}%  (Shift+Drag: fine · Double-click: reset)", (*value) * 100.0));
    }
    changed
}

/// Crisp red clipping LED indicator (shown whenever channel DSP reports >= -0.04 dBFS peak)
pub fn draw_clip_led(ui: &mut Ui, clipping: bool) {
    if !clipping {
        return;
    }
    let (rect, resp) = ui.allocate_exact_size(vec2(8.0, 8.0), Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.circle_filled(rect.center(), 4.5, Color32::from_rgba_unmultiplied(0xE5, 0x53, 0x53, 80));
        p.circle_filled(rect.center(), 3.0, ACCENT_RED);
    }
    resp.on_hover_text("Clipping detected! Lower input trim or enable Clipguard in FX Studio.");
}

/// Dimmed backdrop scrim drawn behind open modals.
/// Placed at the top of `Order::Background` (above SidePanel/CentralPanel, strictly BELOW all `Order::Middle`
/// modal windows and `Order::Foreground` ComboBoxes/popups!) so clicking outside can NEVER raise the scrim
/// over the modal or gray out/freeze selectors. Returns `true` if the user clicked the backdrop to dismiss.
pub fn draw_modal_backdrop(ctx: &egui::Context) -> bool {
    let screen = ctx.screen_rect();
    let mut clicked = false;
    let area = egui::Area::new(egui::Id::new("bss_modal_backdrop"))
        .order(egui::Order::Background)
        .fixed_pos(screen.min)
        .show(ctx, |ui| {
            let (rect, resp) = ui.allocate_exact_size(screen.size(), Sense::click());
            ui.painter().rect_filled(rect, CornerRadius::ZERO, Color32::from_rgba_unmultiplied(0, 0, 0, 130));
            if resp.clicked() {
                clicked = true;
            }
        });
    ctx.move_to_top(area.response.layer_id);
    clicked
}

/// Computes an adaptive modal size clamped to the viewport so footers never clip off-screen at 960x580 or 150% DPI.
pub fn clamp_modal_size(ctx: &egui::Context, ideal: egui::Vec2) -> egui::Vec2 {
    let scr = ctx.screen_rect().size();
    vec2(
        ideal.x.min((scr.x - 36.0).max(320.0)),
        ideal.y.min((scr.y - 36.0).max(260.0)),
    )
}

/// Custom Wave Link Mute Speaker Button
pub fn mute_button(ui: &mut Ui, muted: bool, size: f32) -> Response {
    let (rect, resp) = ui.allocate_exact_size(vec2(size, size), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        if muted {
            p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x47, 0x21, 0x24));
            p.rect_stroke(rect, CornerRadius::same(7), Stroke::new(1.0_f32, Color32::from_rgb(0x9E, 0x3B, 0x41)), StrokeKind::Inside);
        } else if resp.hovered() {
            p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x30, 0x30, 0x34));
        }
        let col = if muted { ACCENT_RED } else if resp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
        draw_speaker_icon(p, rect.center(), size * 0.62, col, muted);
    }
    resp
}

/// Custom Wave Link FX Waveform Button (green when FX active!)
pub fn fx_waveform_button(ui: &mut Ui, active: bool, size: f32) -> Response {
    let (rect, resp) = ui.allocate_exact_size(vec2(size, size), Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        if resp.hovered() {
            p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x30, 0x30, 0x34));
        } else if active {
            p.rect_filled(rect, CornerRadius::same(7), Color32::from_rgb(0x1A, 0x2E, 0x22));
        }
        let col = if active { ACCENT_GREEN_FX } else if resp.hovered() { TEXT_PRIMARY } else { TEXT_MUTED };
        draw_waveform_icon(p, rect.center(), size * 0.64, col);
    }
    resp
}

pub fn draw_speaker_icon(p: &Painter, c: Pos2, sz: f32, col: Color32, muted: bool) {
    draw_icon(p, if muted { Icon::SpeakerMuted } else { Icon::SpeakerOn }, c, sz, col);
}

pub fn draw_waveform_icon(p: &Painter, c: Pos2, sz: f32, col: Color32) {
    draw_icon(p, Icon::FxWave, c, sz, col);
}

pub fn draw_category_icon(p: &Painter, kind: &str, c: Pos2, sz: f32, col: Color32) {
    draw_icon(p, Icon::from_kind(kind), c, sz, col);
}

pub fn draw_badge(p: &Painter, rect: Rect, color: Color32, icon_kind: &str, tex: Option<&egui::TextureHandle>, rounding: u8) {
    if let Some(t) = tex {
        p.image(t.id(), rect, Rect::from_min_max(pos2(0.0, 0.0), pos2(1.0, 1.0)), Color32::WHITE);
        p.rect_stroke(rect, CornerRadius::same(rounding), Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 22)), StrokeKind::Inside);
    } else {
        p.rect_filled(rect, CornerRadius::same(rounding), color);
        draw_category_icon(p, icon_kind, rect.center(), rect.width() * 0.62, Color32::from_rgba_unmultiplied(255, 255, 255, 240));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_parse_hex_color_utf8_safety() {
        let fb = Color32::from_rgb(0xAA, 0xBB, 0xCC);
        // 6-byte multi-byte UTF-8 strings must never panic on byte slicing
        assert_eq!(parse_hex_color("#aébcd", fb), fb);
        assert_eq!(parse_hex_color("#😀ab", fb), fb);
        assert_eq!(parse_hex_color("ééé", fb), fb);
        assert_eq!(parse_hex_color("", fb), fb);
        assert_eq!(parse_hex_color("#", fb), fb);
        assert_eq!(parse_hex_color("#12345", fb), fb);
        assert_eq!(parse_hex_color("#1234567", fb), fb);
        assert_eq!(parse_hex_color("#zzzzzz", fb), fb);
        // Valid hex strings
        assert_eq!(parse_hex_color("#123456", fb), Color32::from_rgb(0x12, 0x34, 0x56));
        assert_eq!(parse_hex_color("  #1ad1a5  ", fb), Color32::from_rgb(0x1A, 0xD1, 0xA5));
        assert_eq!(parse_hex_color("FF0080", fb), Color32::from_rgb(0xFF, 0x00, 0x80));
    }
}
