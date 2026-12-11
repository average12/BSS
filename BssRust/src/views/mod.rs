pub mod audio_flow;
pub mod channel_inspector;
pub mod fx_rack;
pub mod mix_and_smart_switch;
pub mod mixer;
pub mod settings;
pub mod soundboard;

use crate::win32;
use egui::{ColorImage, Context, TextureHandle, TextureOptions};
use std::collections::HashMap;

#[derive(Default)]
pub struct TextureCache {
    textures: HashMap<String, Option<TextureHandle>>,
}

impl TextureCache {
    pub fn get_image(&mut self, ctx: &Context, path: &str) -> Option<&TextureHandle> {
        if path.is_empty() {
            return None;
        }
        let key = format!("img:{}", path);
        if !self.textures.contains_key(&key) {
            let loaded = image::open(path).ok().map(|img| {
                let thumb = img.thumbnail(256, 256).to_rgba8();
                let size = [thumb.width() as usize, thumb.height() as usize];
                let ci = ColorImage::from_rgba_unmultiplied(size, thumb.as_raw());
                ctx.load_texture(key.clone(), ci, TextureOptions::LINEAR)
            });
            self.textures.insert(key.clone(), loaded);
        }
        self.textures.get(&key).and_then(|o| o.as_ref())
    }

    pub fn get_exe_icon(&mut self, ctx: &Context, exe_path: &str) -> Option<&TextureHandle> {
        if exe_path.is_empty() {
            return None;
        }
        let key = format!("exe:{}", exe_path.to_ascii_lowercase());
        if !self.textures.contains_key(&key) {
            let loaded = win32::extract_exe_icon_rgba(exe_path).map(|(w, h, rgba)| {
                let ci = ColorImage::from_rgba_unmultiplied([w, h], &rgba);
                ctx.load_texture(key.clone(), ci, TextureOptions::LINEAR)
            });
            self.textures.insert(key.clone(), loaded);
        }
        self.textures.get(&key).and_then(|o| o.as_ref())
    }
}
