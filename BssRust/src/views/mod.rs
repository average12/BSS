pub mod audio_flow;
pub mod channel_inspector;
pub mod fx_rack;
pub mod mix_and_smart_switch;
pub mod mixer;
pub mod settings;
pub mod soundboard;

use crate::theme::{ACCENT_AMBER, ACCENT_TEAL, TEXT_MUTED, TEXT_PRIMARY};
use crate::win32;
use egui::{ColorImage, Context, Key, RichText, TextureHandle, TextureOptions, Ui};
use std::collections::HashMap;
use std::time::SystemTime;

#[derive(Default)]
pub struct TextureCache {
    textures: HashMap<String, (Option<SystemTime>, Option<TextureHandle>)>,
}

impl TextureCache {
    pub fn get_image(&mut self, ctx: &Context, path: &str) -> Option<&TextureHandle> {
        if path.is_empty() {
            return None;
        }
        let mtime = std::fs::metadata(path).ok().and_then(|m| m.modified().ok());
        let key = format!("img:{}", path);
        let needs_load = match self.textures.get(&key) {
            Some((cached_mt, _)) => *cached_mt != mtime,
            None => true,
        };
        if needs_load {
            if self.textures.len() > 256 {
                self.textures.clear();
            }
            let loaded = image::open(path).ok().map(|img| {
                let thumb = img.thumbnail(256, 256).to_rgba8();
                let size = [thumb.width() as usize, thumb.height() as usize];
                let ci = ColorImage::from_rgba_unmultiplied(size, thumb.as_raw());
                ctx.load_texture(key.clone(), ci, TextureOptions::LINEAR)
            });
            self.textures.insert(key.clone(), (mtime, loaded));
        }
        self.textures.get(&key).and_then(|(_, o)| o.as_ref())
    }

    pub fn get_exe_icon(&mut self, ctx: &Context, exe_path: &str) -> Option<&TextureHandle> {
        if exe_path.is_empty() {
            return None;
        }
        let key = format!("exe:{}", exe_path.to_ascii_lowercase());
        if !self.textures.contains_key(&key) {
            if self.textures.len() > 256 {
                self.textures.clear();
            }
            let loaded = win32::extract_exe_icon_rgba(exe_path).map(|(w, h, rgba)| {
                let ci = ColorImage::from_rgba_unmultiplied([w, h], &rgba);
                ctx.load_texture(key.clone(), ci, TextureOptions::LINEAR)
            });
            self.textures.insert(key.clone(), (None, loaded));
        }
        self.textures.get(&key).and_then(|(_, o)| o.as_ref())
    }
}

/// Converts an egui `Key` into a clean, canonical hotkey name matching `win32::parse_hotkey`.
pub fn format_egui_key_for_hotkey(key: Key) -> Option<String> {
    let s = match key {
        Key::Num0 => "0".to_string(),
        Key::Num1 => "1".to_string(),
        Key::Num2 => "2".to_string(),
        Key::Num3 => "3".to_string(),
        Key::Num4 => "4".to_string(),
        Key::Num5 => "5".to_string(),
        Key::Num6 => "6".to_string(),
        Key::Num7 => "7".to_string(),
        Key::Num8 => "8".to_string(),
        Key::Num9 => "9".to_string(),
        Key::ArrowUp => "Up".to_string(),
        Key::ArrowDown => "Down".to_string(),
        Key::ArrowLeft => "Left".to_string(),
        Key::ArrowRight => "Right".to_string(),
        Key::Minus => "Minus".to_string(),
        Key::Plus | Key::Equals => "Plus".to_string(),
        Key::Comma => "Comma".to_string(),
        Key::Period => "Period".to_string(),
        Key::Slash => "Slash".to_string(),
        Key::Backslash => "Backslash".to_string(),
        Key::Semicolon => "Semicolon".to_string(),
        Key::Quote => "Quote".to_string(),
        Key::OpenBracket => "OpenBracket".to_string(),
        Key::CloseBracket => "CloseBracket".to_string(),
        Key::Backtick => "Backtick".to_string(),
        Key::PageUp => "PageUp".to_string(),
        Key::PageDown => "PageDown".to_string(),
        Key::Space | Key::Enter | Key::Tab | Key::Backspace | Key::Delete | Key::Insert | Key::Home | Key::End => {
            format!("{:?}", key)
        }
        k => {
            let raw = format!("{:?}", k);
            // Allow A-Z and F1-F24 cleanly
            if (raw.len() == 1 && raw.as_bytes()[0].is_ascii_alphabetic())
                || (raw.starts_with('F') && raw.len() <= 3 && raw[1..].parse::<u32>().is_ok())
            {
                raw
            } else {
                return None;
            }
        }
    };
    Some(s)
}

/// Captures a global hotkey combo while `*recording` is true (Esc cancels without binding!).
/// Returns `true` if `combo` changed.
pub fn poll_hotkey_capture(ctx: &Context, combo: &mut String, recording: &mut bool) -> bool {
    if !*recording {
        return false;
    }
    let mut captured: Option<String> = None;
    let mut cancelled = false;
    ctx.input(|i| {
        for ev in &i.events {
            if let egui::Event::Key { key, pressed: true, modifiers, .. } = ev {
                if *key == Key::Escape {
                    cancelled = true;
                    break;
                }
                if let Some(kname) = format_egui_key_for_hotkey(*key) {
                    let mut parts = Vec::new();
                    if modifiers.ctrl { parts.push("Ctrl".to_string()); }
                    if modifiers.alt { parts.push("Alt".to_string()); }
                    if modifiers.shift { parts.push("Shift".to_string()); }
                    parts.push(kname);
                    captured = Some(parts.join("+"));
                    break;
                }
            }
        }
    });
    if cancelled {
        *recording = false;
        return false;
    }
    if let Some(c) = captured {
        *combo = c;
        *recording = false;
        return true;
    }
    false
}

/// Unified crisp Hotkey Recorder widget used across Settings, Channel Inspector, Mix Editor & Soundboard.
/// Returns `true` when `combo` was updated or cleared.
pub fn hotkey_recorder_row(
    ui: &mut Ui,
    combo: &mut String,
    recording: &mut bool,
    failed_combos: &[String],
) -> bool {
    let captured_this_frame = poll_hotkey_capture(ui.ctx(), combo, recording);
    let mut changed = captured_this_frame;
    ui.horizontal(|ui| {
        let lbl = if *recording {
            "Press key combo... (Esc cancels)".to_string()
        } else if combo.trim().is_empty() {
            "Not assigned".to_string()
        } else {
            combo.clone()
        };
        let btn_col = if *recording { ACCENT_TEAL } else if combo.is_empty() { TEXT_MUTED } else { TEXT_PRIMARY };
        if ui
            .add(egui::Button::new(RichText::new(lbl).size(12.0).color(btn_col)).min_size(egui::vec2(165.0, 26.0)))
            .on_hover_text("Click and press a global key combination (e.g. Ctrl+Alt+M)")
            .clicked()
            && !captured_this_frame
        {
            *recording = !*recording;
        }
        if !combo.is_empty() && ui.small_button("Clear").clicked() {
            combo.clear();
            *recording = false;
            changed = true;
        }
        if !combo.is_empty() && failed_combos.iter().any(|f| f.eq_ignore_ascii_case(combo)) {
            ui.label(RichText::new("Conflict").size(11.0).color(ACCENT_AMBER))
                .on_hover_text("Windows could not register this global hotkey (likely already used by another app). Try another key combo.");
        }
    });
    changed
}
