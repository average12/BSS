use egui::{Color32, ColorImage, Context, Painter, Pos2, Rect, TextureHandle, TextureOptions, pos2, vec2};
use std::cell::RefCell;
use std::collections::HashMap;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Icon {
    System,
    Game,
    Browser,
    Discord,
    Music,
    Soundboard,
    Mic,
    Headphones,
    Broadcast,
    Stream,
    SpeakerOn,
    SpeakerMuted,
    FxWave,
    NavMixer,
    NavFlow,
    NavSoundboard,
    NavSettings,
    Menu,
    PopOut,
    Shrink,
    Expand,
    ChevronDown,
    Plus,
    BrandWave,
    Play,
    Stop,
    Shuffle,
    Edit,
    Trash,
    FolderAudio,
    Keyboard,
    Alert,
    Bolt,
    Bell,
    Sparkles,
    Image,
    Search,
}

impl Icon {
    pub fn from_kind(kind: &str) -> Self {
        match kind {
            "System" => Self::System,
            "Game" => Self::Game,
            "Browser" => Self::Browser,
            "Discord" => Self::Discord,
            "Music" => Self::Music,
            "Soundboard" => Self::Soundboard,
            "Mic" => Self::Mic,
            "Headphones" => Self::Headphones,
            "Broadcast" => Self::Broadcast,
            "Stream" => Self::Stream,
            "NavMixer" => Self::NavMixer,
            "NavFlow" => Self::NavFlow,
            "NavSoundboard" => Self::NavSoundboard,
            "NavSettings" => Self::NavSettings,
            "Bolt" => Self::Bolt,
            "Bell" => Self::Bell,
            "Sparkles" => Self::Sparkles,
            "Speaker" | "SpeakerOn" => Self::SpeakerOn,
            _ => Self::FxWave,
        }
    }

    /// Maps either a named sound pad icon ("Music", "Bolt", "Bell", ...) or legacy emoji ("🎵", "📢", "⚡", "🔊")
    /// to a crisp SVG-rasterized icon so zero monochrome emoji boxes ever appear!
    pub fn from_pad_tag(tag: &str) -> Self {
        match tag.trim() {
            "Music" | "🎵" | "🎶" => Self::Music,
            "Bell" | "📢" | "📣" | "🔔" => Self::Bell,
            "Bolt" | "⚡" | "🔥" => Self::Bolt,
            "Sparkles" | "✨" | "⭐" | "🎉" => Self::Sparkles,
            "Speaker" | "🔊" | "🔉" => Self::SpeakerOn,
            "Mic" | "🎙" | "🎤" => Self::Mic,
            "Game" | "🎮" => Self::Game,
            "Soundboard" | "Wave" => Self::Soundboard,
            _ => Self::Soundboard,
        }
    }

    fn png_bytes(self) -> &'static [u8] {
        match self {
            Self::System => include_bytes!("../assets/icons/system.png"),
            Self::Game => include_bytes!("../assets/icons/game.png"),
            Self::Browser => include_bytes!("../assets/icons/browser.png"),
            Self::Discord => include_bytes!("../assets/icons/discord.png"),
            Self::Music => include_bytes!("../assets/icons/music.png"),
            Self::Soundboard => include_bytes!("../assets/icons/soundboard.png"),
            Self::Mic => include_bytes!("../assets/icons/mic.png"),
            Self::Headphones => include_bytes!("../assets/icons/headphones.png"),
            Self::Broadcast => include_bytes!("../assets/icons/broadcast.png"),
            Self::Stream => include_bytes!("../assets/icons/stream.png"),
            Self::SpeakerOn => include_bytes!("../assets/icons/speaker_on.png"),
            Self::SpeakerMuted => include_bytes!("../assets/icons/speaker_muted.png"),
            Self::FxWave => include_bytes!("../assets/icons/fx_wave.png"),
            Self::NavMixer => include_bytes!("../assets/icons/nav_mixer.png"),
            Self::NavFlow => include_bytes!("../assets/icons/nav_flow.png"),
            Self::NavSoundboard => include_bytes!("../assets/icons/nav_soundboard.png"),
            Self::NavSettings => include_bytes!("../assets/icons/nav_settings.png"),
            Self::Menu => include_bytes!("../assets/icons/menu.png"),
            Self::PopOut => include_bytes!("../assets/icons/popout.png"),
            Self::Shrink => include_bytes!("../assets/icons/shrink.png"),
            Self::Expand => include_bytes!("../assets/icons/expand.png"),
            Self::ChevronDown => include_bytes!("../assets/icons/chevron_down.png"),
            Self::Plus => include_bytes!("../assets/icons/plus.png"),
            Self::BrandWave => include_bytes!("../assets/icons/brand_wave.png"),
            Self::Play => include_bytes!("../assets/icons/play.png"),
            Self::Stop => include_bytes!("../assets/icons/stop.png"),
            Self::Shuffle => include_bytes!("../assets/icons/shuffle.png"),
            Self::Edit => include_bytes!("../assets/icons/edit.png"),
            Self::Trash => include_bytes!("../assets/icons/trash.png"),
            Self::FolderAudio => include_bytes!("../assets/icons/folder_audio.png"),
            Self::Keyboard => include_bytes!("../assets/icons/keyboard.png"),
            Self::Alert => include_bytes!("../assets/icons/alert.png"),
            Self::Bolt => include_bytes!("../assets/icons/bolt.png"),
            Self::Bell => include_bytes!("../assets/icons/bell.png"),
            Self::Sparkles => include_bytes!("../assets/icons/sparkles.png"),
            Self::Image => include_bytes!("../assets/icons/image.png"),
            Self::Search => include_bytes!("../assets/icons/search.png"),
        }
    }
}

thread_local! {
    static ICON_CACHE: RefCell<HashMap<Icon, TextureHandle>> = RefCell::new(HashMap::new());
}

fn get_or_load_icon(ctx: &Context, icon: Icon) -> TextureHandle {
    ICON_CACHE.with(|cell| {
        let mut map = cell.borrow_mut();
        if let Some(tex) = map.get(&icon) {
            return tex.clone();
        }
        let img = image::load_from_memory(icon.png_bytes())
            .expect("embedded icon png")
            .to_rgba8();
        let size = [img.width() as usize, img.height() as usize];
        let ci = ColorImage::from_rgba_unmultiplied(size, img.as_raw());
        let handle = ctx.load_texture(format!("bss_icon_{:?}", icon), ci, TextureOptions::LINEAR);
        map.insert(icon, handle.clone());
        handle
    })
}

/// Draw a crisp anti-aliased SVG-rasterized icon centered at `center` with square edge `size` and dynamic `tint`.
pub fn draw_icon(p: &Painter, icon: Icon, center: Pos2, size: f32, tint: Color32) {
    let tex = get_or_load_icon(p.ctx(), icon);
    let rect = Rect::from_center_size(center, vec2(size, size));
    p.image(tex.id(), rect, Rect::from_min_max(pos2(0.0, 0.0), pos2(1.0, 1.0)), tint);
}
