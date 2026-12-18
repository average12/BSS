use crate::controller::AudioController;
use crate::theme::*;
use egui::{pos2, vec2, Color32, CornerRadius, Pos2, Rect, RichText, ScrollArea, Sense, Stroke, StrokeKind, Ui};

#[derive(Clone, PartialEq, Eq)]
pub enum FlowNodeSelection {
    None,
    Channel(i32),
    Mix(i32),
    Output(String),
}

pub struct AudioFlowState {
    pub selected: FlowNodeSelection,
}

impl Default for AudioFlowState {
    fn default() -> Self {
        Self { selected: FlowNodeSelection::None }
    }
}

pub fn render_audio_flow_view(ui: &mut Ui, ctrl: &AudioController, state: &mut AudioFlowState) {
    ui.horizontal(|ui| {
        ui.label(RichText::new("Audio Flow").size(24.0).strong().color(TEXT_PRIMARY));
        ui.add_space(14.0);
        ui.label(RichText::new("Click any node to trace upstream & downstream signal routing").size(12.5).color(TEXT_MUTED));
        if state.selected != FlowNodeSelection::None && ui.button("Clear Trace").clicked() {
            state.selected = FlowNodeSelection::None;
        }
    });
    ui.add_space(8.0);

    // Legend bar
    ui.horizontal(|ui| {
        legend_dot(ui, ACCENT_TEAL, "Active / Traced Path");
        ui.add_space(12.0);
        legend_dot(ui, Color32::from_rgb(0x3B, 0x82, 0xF6), "Direct BSS Virtual USB Mic");
        ui.add_space(12.0);
        legend_dot(ui, Color32::from_rgb(0x52, 0x52, 0x5B), "Idle Routed Path");
        ui.add_space(12.0);
        legend_dot(ui, ACCENT_RED, "Muted Path");
    });
    ui.add_space(10.0);

    // Collect output destinations first so canvas height scales dynamically for large setups
    struct OutNode {
        key: String,
        title: String,
        subtitle: String,
        is_usb: bool,
    }
    let mut outputs: Vec<OutNode> = Vec::new();
    let mut add_out = |key: String, title: String, subtitle: String, is_usb: bool| {
        if !outputs.iter().any(|o| o.key == key) {
            outputs.push(OutNode { key, title, subtitle, is_usb });
        }
    };
    for m in &ctrl.config.mixes {
        if m.use_usb_virtual_mic {
            add_out(format!("usb:{}", m.id), format!("{} (Virtual Mic)", m.name), "BSS Virtual Audio (USB)".into(), true);
        }
        for dev_id in &m.output_device_ids {
            let name = ctrl.get_device_name(dev_id);
            let is_virt = ctrl.virtual_pairs.iter().any(|vp| vp.render_id.eq_ignore_ascii_case(dev_id));
            add_out(dev_id.clone(), name, if is_virt { "BSS Virtual Mic".into() } else { "Physical Output".into() }, false);
        }
    }
    if !ctrl.config.monitor_device_id.is_empty() {
        let name = ctrl.get_device_name(&ctrl.config.monitor_device_id);
        add_out(ctrl.config.monitor_device_id.clone(), name, "Monitor Output".into(), false);
    }

    let max_nodes = ctrl.config.channels.len().max(ctrl.config.mixes.len()).max(outputs.len()).max(1);
    let min_needed_h = (max_nodes as f32 * 64.0 + 72.0).max(420.0);
    let avail = ui.available_size();

    ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
        let canvas_w = (avail.x - 10.0).max(600.0);
        let canvas_h = avail.y.max(min_needed_h);
        let (rect, canvas_resp) = ui.allocate_exact_size(vec2(canvas_w, canvas_h), Sense::click());
        if canvas_resp.clicked() {
            state.selected = FlowNodeSelection::None;
        }

        let p = ui.painter_at(rect);
        p.rect_filled(rect, CornerRadius::same(10), Color32::from_rgb(0x14, 0x14, 0x16));
        p.rect_stroke(rect, CornerRadius::same(10), Stroke::new(1.0_f32, BORDER_SUBTLE), StrokeKind::Inside);

        // Subtle dot grid
        let step = 28.0;
        let mut gx = rect.left() + 20.0;
        while gx < rect.right() - 10.0 {
            let mut gy = rect.top() + 20.0;
            while gy < rect.bottom() - 10.0 {
                p.circle_filled(pos2(gx, gy), 1.0, Color32::from_rgb(0x24, 0x24, 0x28));
                gy += step;
            }
            gx += step;
        }

        // Column geometry
        let col_w = 195.0;
        let x_ch = rect.left() + 28.0;
        let x_mix = rect.center().x - col_w * 0.5;
        let x_out = rect.right() - col_w - 28.0;

        p.text(pos2(x_ch, rect.top() + 18.0), egui::Align2::LEFT_CENTER, "INPUT CHANNELS", egui::FontId::proportional(11.0), TEXT_MUTED);
        p.text(pos2(x_mix, rect.top() + 18.0), egui::Align2::LEFT_CENTER, "OUTPUT MIXES", egui::FontId::proportional(11.0), TEXT_MUTED);
        p.text(pos2(x_out, rect.top() + 18.0), egui::Align2::LEFT_CENTER, "VIRTUAL MICS & SPEAKERS", egui::FontId::proportional(11.0), TEXT_MUTED);

        let top_y = rect.top() + 38.0;
        let usable_h = (rect.height() - 56.0).max(200.0);

        let layout_y = |i: usize, n: usize, h: f32| -> f32 {
            if n <= 1 { return top_y + (usable_h - h) * 0.5; }
            let sp = ((usable_h - h * n as f32) / (n - 1) as f32).clamp(8.0, 26.0);
            let tot = h * n as f32 + sp * (n - 1) as f32;
            let start = top_y + ((usable_h - tot) * 0.5).max(0.0);
            start + i as f32 * (h + sp)
        };

        let ch_h = 46.0;
        let mix_h = 54.0;
        let out_h = 48.0;

        let mut ch_rects: Vec<(i32, Rect)> = Vec::new();
        for (i, ch) in ctrl.config.channels.iter().enumerate() {
            let y = layout_y(i, ctrl.config.channels.len(), ch_h);
            ch_rects.push((ch.id, Rect::from_min_size(pos2(x_ch, y), vec2(col_w, ch_h))));
        }
        let mut mix_rects: Vec<(i32, Rect)> = Vec::new();
        for (i, m) in ctrl.config.mixes.iter().enumerate() {
            let y = layout_y(i, ctrl.config.mixes.len(), mix_h);
            mix_rects.push((m.id, Rect::from_min_size(pos2(x_mix, y), vec2(col_w, mix_h))));
        }
        let mut out_rects: Vec<(String, Rect)> = Vec::new();
        for (i, o) in outputs.iter().enumerate() {
            let y = layout_y(i, outputs.len(), out_h);
            out_rects.push((o.key.clone(), Rect::from_min_size(pos2(x_out, y), vec2(col_w, out_h))));
        }

        // Helper: is an edge highlighted under current trace selection?
        let trace_ch_mix = |ch_id: i32, mix_id: i32| -> bool {
            match &state.selected {
                FlowNodeSelection::None => true,
                FlowNodeSelection::Channel(c) => *c == ch_id,
                FlowNodeSelection::Mix(m) => *m == mix_id,
                FlowNodeSelection::Output(ok) => {
                    ctrl.config.mixes.iter().find(|m| m.id == mix_id).map(|m| {
                        (m.use_usb_virtual_mic && ok == &format!("usb:{}", m.id))
                            || m.output_device_ids.iter().any(|d| d == ok)
                            || (m.id == ctrl.config.monitor_mix_id && ok == &ctrl.config.monitor_device_id)
                    }).unwrap_or(false)
                }
            }
        };
        let trace_mix_out = |mix_id: i32, out_key: &str| -> bool {
            match &state.selected {
                FlowNodeSelection::None => true,
                FlowNodeSelection::Mix(m) => *m == mix_id,
                FlowNodeSelection::Output(ok) => ok == out_key,
                FlowNodeSelection::Channel(c) => ctrl.config.find_cell(*c, mix_id).map(|cell| cell.routed).unwrap_or(false),
            }
        };

        // Draw Channel -> Mix Bezier cables (using smoothed meters for flicker-free glow!)
        for cell in &ctrl.config.cells {
            if !cell.routed { continue; }
            let Some((_, r_ch)) = ch_rects.iter().find(|(id, _)| *id == cell.channel_id) else { continue; };
            let Some((_, r_mix)) = mix_rects.iter().find(|(id, _)| *id == cell.mix_id) else { continue; };
            let ch = ctrl.config.channels.iter().find(|c| c.id == cell.channel_id);
            let ch_muted = ch.map(|c| c.muted).unwrap_or(false);
            let smooth = ctrl.smooth_channel_level(cell.channel_id);

            let traced = trace_ch_mix(cell.channel_id, cell.mix_id);
            let muted = cell.muted || ch_muted;
            let (col, width) = if !traced {
                (Color32::from_rgba_unmultiplied(80, 80, 90, 35), 1.0)
            } else if muted {
                (ACCENT_RED.linear_multiply(0.55), 1.4)
            } else if smooth > 0.015 || state.selected != FlowNodeSelection::None {
                (ACCENT_TEAL, 2.2)
            } else {
                (Color32::from_rgb(0x46, 0x46, 0x4E), 1.4_f32)
            };
            draw_bezier(&p, pos2(r_ch.right(), r_ch.center().y), pos2(r_mix.left(), r_mix.center().y), Stroke::new(width, col));
        }

        // Draw Mix -> Output Bezier cables
        for m in &ctrl.config.mixes {
            let Some((_, r_mix)) = mix_rects.iter().find(|(id, _)| *id == m.id) else { continue; };
            let smooth = ctrl.smooth_mix_level(m.id);

            let mut targets: Vec<(String, bool)> = Vec::new();
            if m.use_usb_virtual_mic {
                targets.push((format!("usb:{}", m.id), true));
            }
            for d in &m.output_device_ids {
                targets.push((d.clone(), false));
            }
            if m.id == ctrl.config.monitor_mix_id && !ctrl.config.monitor_device_id.is_empty() && !targets.iter().any(|(k, _)| k == &ctrl.config.monitor_device_id) {
                targets.push((ctrl.config.monitor_device_id.clone(), false));
            }

            for (tkey, is_usb) in targets {
                let Some((_, r_out)) = out_rects.iter().find(|(k, _)| k == &tkey) else { continue; };
                let traced = trace_mix_out(m.id, &tkey);
                let (col, width) = if !traced {
                    (Color32::from_rgba_unmultiplied(80, 80, 90, 35), 1.0)
                } else if m.muted {
                    (ACCENT_RED.linear_multiply(0.55), 1.5)
                } else if is_usb {
                    (Color32::from_rgb(0x3B, 0x82, 0xF6), 2.3)
                } else if smooth > 0.015 || state.selected != FlowNodeSelection::None {
                    (ACCENT_TEAL, 2.2)
                } else {
                    (Color32::from_rgb(0x4E, 0x4E, 0x56), 1.5_f32)
                };
                draw_bezier(&p, pos2(r_mix.right(), r_mix.center().y), pos2(r_out.left(), r_out.center().y), Stroke::new(width, col));
            }
        }

        // Render clickable Channel Nodes (safe lookups, zero panics!)
        for (id, r) in &ch_rects {
            let Some(ch) = ctrl.config.channels.iter().find(|c| c.id == *id) else { continue; };
            let selected = state.selected == FlowNodeSelection::Channel(*id);
            let resp = ui.interact(*r, egui::Id::new(("flow_ch", *id)), Sense::click());
            if resp.clicked() {
                state.selected = if selected { FlowNodeSelection::None } else { FlowNodeSelection::Channel(*id) };
            }
            let accent = parse_hex_color(&ch.accent_hex, ACCENT_TEAL);
            draw_flow_card(&p, *r, &ch.name, if ch.has_any_fx() { "FX Active" } else { "Input Channel" }, accent, selected || resp.hovered());
        }

        // Render clickable Mix Nodes
        for (id, r) in &mix_rects {
            let Some(m) = ctrl.config.mixes.iter().find(|x| x.id == *id) else { continue; };
            let selected = state.selected == FlowNodeSelection::Mix(*id);
            let resp = ui.interact(*r, egui::Id::new(("flow_mix", *id)), Sense::click());
            if resp.clicked() {
                state.selected = if selected { FlowNodeSelection::None } else { FlowNodeSelection::Mix(*id) };
            }
            let sub = if m.id == ctrl.config.monitor_mix_id { "Listening Mix" } else if m.use_usb_virtual_mic { "Direct USB Mic" } else { "Output Mix" };
            draw_flow_card(&p, *r, &m.name, sub, ACCENT_TEAL, selected || resp.hovered());
        }

        // Render clickable Output Nodes
        for (k, r) in &out_rects {
            let Some(o) = outputs.iter().find(|x| &x.key == k) else { continue; };
            let selected = state.selected == FlowNodeSelection::Output(k.clone());
            let resp = ui.interact(*r, egui::Id::new(("flow_out", k)), Sense::click());
            if resp.clicked() {
                state.selected = if selected { FlowNodeSelection::None } else { FlowNodeSelection::Output(k.clone()) };
            }
            let col = if o.is_usb { Color32::from_rgb(0x3B, 0x82, 0xF6) } else { Color32::from_rgb(0x8B, 0x5C, 0xF6) };
            draw_flow_card(&p, *r, &o.title, &o.subtitle, col, selected || resp.hovered());
        }
    });
}

fn legend_dot(ui: &mut Ui, col: Color32, text: &str) {
    let (r, _) = ui.allocate_exact_size(vec2(10.0, 10.0), Sense::hover());
    ui.painter().circle_filled(r.center(), 4.5, col);
    ui.label(RichText::new(text).size(11.5).color(TEXT_SECONDARY));
}

fn draw_flow_card(p: &egui::Painter, r: Rect, title: &str, subtitle: &str, accent: Color32, hi: bool) {
    p.rect_filled(r, CornerRadius::same(8), if hi { BG_ELEVATED } else { BG_CARD });
    p.rect_stroke(r, CornerRadius::same(8), Stroke::new(if hi { 1.6 } else { 1.0_f32 }, if hi { accent } else { BORDER_SUBTLE }), StrokeKind::Inside);
    p.rect_filled(Rect::from_min_size(pos2(r.left() + 2.0, r.top() + 8.0), vec2(3.5, r.height() - 16.0)), CornerRadius::same(2), accent);

    let short_t = if title.chars().count() > 22 { format!("{}…", title.chars().take(20).collect::<String>()) } else { title.to_string() };
    p.text(pos2(r.left() + 14.0, r.center().y - 7.0), egui::Align2::LEFT_CENTER, short_t, egui::FontId::proportional(12.5), TEXT_PRIMARY);
    p.text(pos2(r.left() + 14.0, r.center().y + 9.0), egui::Align2::LEFT_CENTER, subtitle, egui::FontId::proportional(10.5), TEXT_MUTED);
}

fn draw_bezier(p: &egui::Painter, a: Pos2, b: Pos2, stroke: Stroke) {
    let dx = (b.x - a.x) * 0.48;
    let c1 = pos2(a.x + dx, a.y);
    let c2 = pos2(b.x - dx, b.y);
    let mut prev = a;
    for step in 1..=24 {
        let t = step as f32 / 24.0;
        let u = 1.0 - t;
        let pt = pos2(
            u * u * u * a.x + 3.0 * u * u * t * c1.x + 3.0 * u * t * t * c2.x + t * t * t * b.x,
            u * u * u * a.y + 3.0 * u * u * t * c1.y + 3.0 * u * t * t * c2.y + t * t * t * b.y,
        );
        p.line_segment([prev, pt], stroke);
        prev = pt;
    }
}
