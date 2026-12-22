use crate::config::{ChannelModel, DspConfigModel, MixerConfig};
use crate::controller::{AudioController, BgInitResult};
use crate::ffi::bss_soundboard_stop_all;
use crate::icons::{draw_icon, Icon};
use crate::telemetry::FlightRecorder;
use crate::theme::*;
use crate::views::audio_flow::{render_audio_flow_view, AudioFlowState};
use crate::views::channel_inspector::{render_channel_inspector_modal, ChannelInspectorState, InspectorAction};
use crate::views::fx_rack::{render_fx_rack_modal, FxRackState};
use crate::views::mix_and_smart_switch::{render_mix_editor_modal, render_smart_switch_modal, MixEditorState};
use crate::views::mixer::{render_compact_window, render_mixer_view, MixerAction, MixerViewState};
use crate::views::settings::{render_settings_view, SettingsViewState};
use crate::views::soundboard::{render_soundboard_view, SoundboardViewState};
use crate::views::TextureCache;
use crate::win32::{self, HostEvent, SingleInstanceGuard, TrayAndHotkeyHost};
use egui::{pos2, vec2, Color32, CornerRadius, IconData, Rect, RichText, Sense, Stroke, ViewportBuilder, ViewportCommand, ViewportId};
use std::sync::{mpsc::Receiver, Arc};
use std::time::{Duration, Instant};

/// Compensates for egui 0.31's `delay.saturating_sub(predicted_dt)` (~16.67 ms) so
/// `request_repaint_after` never collapses to `Duration::ZERO` (which caused an unlimited-FPS
/// `ControlFlow::Poll` CPU/GPU spin loop with `vsync: false`).
fn schedule_paced_repaint(ctx: &egui::Context, target_ms: f32) {
    let pred_ms = ctx.input(|i| i.predicted_dt).clamp(0.0, 0.05) * 1000.0;
    ctx.request_repaint_after(Duration::from_secs_f32((target_ms + pred_ms) * 0.001));
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum NavPage {
    Mixer,
    AudioFlow,
    Soundboard,
    Settings,
}

pub struct BssDesktopApp {
    _single_instance: SingleInstanceGuard,
    tray_host: TrayAndHotkeyHost,
    flight_recorder: FlightRecorder,
    ctrl: AudioController,
    tex_cache: TextureCache,
    app_icon: Option<Arc<IconData>>,

    page: NavPage,
    sidebar_collapsed: bool,
    window_visible: bool,
    dark_titlebar_frames: u8,
    really_closing: bool,
    shutdown_done: bool,
    compact_window_open: bool,
    compact_dark_frames: u8,
    last_compact_horiz: bool,
    last_frame_end: Instant,
    last_pointer_activity: Instant,

    mixer_state: MixerViewState,
    flow_state: AudioFlowState,
    sb_state: SoundboardViewState,
    settings_state: SettingsViewState,

    inspector_state: Option<ChannelInspectorState>,
    fx_rack_state: Option<FxRackState>,
    mix_editor_state: Option<MixEditorState>,
    smart_switch_open: bool,
}

impl BssDesktopApp {
    pub fn new(
        cc: &eframe::CreationContext<'_>,
        single_instance: SingleInstanceGuard,
        cfg: MixerConfig,
        bg_rx: Receiver<BgInitResult>,
        start_visible: bool,
        open_mini: bool,
        app_icon: Option<Arc<IconData>>,
    ) -> Self {
        setup_wave_theme(&cc.egui_ctx);

        let tray_host = TrayAndHotkeyHost::start();
        tray_host.set_egui_ctx(cc.egui_ctx.clone());

        let flight_recorder = FlightRecorder::start_if_enabled(&cfg);
        let mut ctrl = AudioController::new(cfg, bg_rx);
        win32::set_restore_routes_on_exit(ctrl.config.settings.restore_app_routing_on_exit);
        let init_horiz = ctrl.config.settings.compact_window_horizontal;
        let init_collapsed = ctrl.config.settings.sidebar_collapsed;
        // Register global hotkeys immediately (so they work at boot even while hidden in tray!)
        tray_host.update_hotkeys(ctrl.collect_hotkey_specs());
        ctrl.failed_hotkeys = tray_host.failed_hotkey_combos();
        ctrl.failed_hotkey_ids = tray_host.failed_hotkey_ids();
        ctrl.hotkeys_dirty = false;

        let mut init_page = NavPage::Mixer;
        let mut init_sb = SoundboardViewState::default();
        let mut init_fx: Option<FxRackState> = None;
        let mut init_mix_ed: Option<MixEditorState> = None;
        for a in std::env::args() {
            if a.eq_ignore_ascii_case("--soundboard") {
                init_page = NavPage::Soundboard;
            } else if a.eq_ignore_ascii_case("--settings") {
                init_page = NavPage::Settings;
            } else if a.eq_ignore_ascii_case("--edit-first-pad") {
                init_page = NavPage::Soundboard;
                init_sb.editing_pad_id = ctrl.config.sound_pads.first().map(|p| p.id);
            } else if a.eq_ignore_ascii_case("--open-fx") {
                let target_ch = ctrl.config.channels.iter().find(|c| c.source_type == 1).or_else(|| ctrl.config.channels.first());
                init_fx = target_ch.map(|c| FxRackState::new(c.id));
            } else if a.eq_ignore_ascii_case("--edit-mix") {
                let target_mix = ctrl.config.mixes.get(1).or_else(|| ctrl.config.mixes.first());
                init_mix_ed = target_mix.map(|m| MixEditorState::new(m.id));
            }
        }

        Self {
            _single_instance: single_instance,
            tray_host,
            flight_recorder,
            ctrl,
            tex_cache: TextureCache::default(),
            app_icon,
            page: init_page,
            sidebar_collapsed: init_collapsed,
            window_visible: start_visible,
            dark_titlebar_frames: 2,
            really_closing: false,
            shutdown_done: false,
            compact_window_open: open_mini,
            compact_dark_frames: 2,
            last_compact_horiz: init_horiz,
            last_frame_end: Instant::now() - Duration::from_secs(1),
            last_pointer_activity: Instant::now() - Duration::from_secs(1),
            mixer_state: MixerViewState::default(),
            flow_state: AudioFlowState::default(),
            sb_state: init_sb,
            settings_state: SettingsViewState::default(),
            inspector_state: None,
            fx_rack_state: init_fx,
            mix_editor_state: init_mix_ed,
            smart_switch_open: false,
        }
    }

    fn close_all_modals(&mut self) {
        self.inspector_state = None;
        self.fx_rack_state = None;
        self.mix_editor_state = None;
        self.smart_switch_open = false;
        self.mixer_state.output_popover_open = false;
        self.mixer_state.mix_popover_open = false;
    }

    fn show_main_window(&mut self, ctx: &egui::Context) {
        self.window_visible = true;
        self.dark_titlebar_frames = 2;
        ctx.send_viewport_cmd(ViewportCommand::Visible(true));
        ctx.send_viewport_cmd(ViewportCommand::Minimized(false));
        ctx.send_viewport_cmd(ViewportCommand::Focus);
        win32::bring_app_windows_to_front();
        ctx.request_repaint();
    }

    fn hide_to_tray(&mut self, ctx: &egui::Context) {
        self.ctrl.save_now();
        self.window_visible = false;
        ctx.send_viewport_cmd(ViewportCommand::Visible(false));
        win32::trim_working_set();
    }

    fn perform_clean_shutdown(&mut self) {
        if self.shutdown_done || !win32::claim_shutdown() {
            self.shutdown_done = true;
            return;
        }
        self.shutdown_done = true;
        self.flight_recorder.stop();
        self.tray_host.shutdown();
        self.ctrl.shutdown();
        win32::mark_shutdown_complete();
    }
}

impl eframe::App for BssDesktopApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        // Gigathink Adaptive Frame-Rate Governor:
        // With vsync:false (preventing NVIDIA driver kernel busy-wait), 1000 Hz gaming mice and egui
        // internal request_repaint() calls can otherwise drive 800-1000 FPS SwapBuffers storms (~130% of 1 core!).
        // Sleeping the remaining frame interval BEFORE painting lets Windows coalesce all queued WM_MOUSEMOVE
        // events into ONE smooth 60 FPS paint while keeping clicks/key presses at 0ms latency!
        let (discrete_input, pointer_moving, focused_now, minimized_now) = ctx.input(|i| {
            let click_or_key = i.pointer.any_pressed()
                || i.pointer.any_released()
                || i.raw_scroll_delta.length_sq() > 0.01
                || i.events.iter().any(|e| matches!(e, egui::Event::Key { .. } | egui::Event::Text(_)));
            let moving = i.pointer.any_down() || i.pointer.delta().length_sq() > 0.01;
            let foc = i.viewport().focused.unwrap_or(true);
            let min = i.viewport().minimized.unwrap_or(false);
            (click_or_key, moving, foc, min)
        });
        let now_pre = Instant::now();
        if discrete_input || pointer_moving {
            self.last_pointer_activity = now_pre;
        }
        if !discrete_input && !self.really_closing && !win32::is_exit_requested() {
            let recently_active = now_pre.duration_since(self.last_pointer_activity) < Duration::from_millis(300);
            let target_interval = if !self.window_visible || minimized_now {
                if self.compact_window_open {
                    if recently_active {
                        Duration::from_millis(16) // 60 FPS active mini drag
                    } else if self.ctrl.any_meter_active {
                        Duration::from_millis(40) // 25 FPS mini meters
                    } else {
                        Duration::from_millis(250)
                    }
                } else {
                    Duration::from_millis(250)
                }
            } else if recently_active {
                Duration::from_millis(16) // Smooth 60 FPS during active mouse motion / slider dragging
            } else if self.ctrl.any_meter_active || self.fx_rack_state.is_some() {
                if focused_now {
                    Duration::from_millis(40) // Crisp 25 FPS meters / live RTA when focused
                } else {
                    Duration::from_millis(83) // Light 12 FPS when open on 2nd monitor
                }
            } else {
                Duration::from_millis(200) // Quiet 5 FPS when completely idle
            };
            let since_last = now_pre.duration_since(self.last_frame_end);
            if since_last < target_interval {
                let mut remaining = target_interval - since_last;
                while !remaining.is_zero() {
                    if win32::is_exit_requested() || self.really_closing {
                        break;
                    }
                    let slice = remaining.min(Duration::from_millis(15));
                    std::thread::sleep(slice);
                    remaining = remaining.saturating_sub(slice);
                }
            }
        }

        let frame_t0 = Instant::now();
        // Apply native Windows 11 dark titlebar once visible (run on first 2 frames to catch newly shown HWNDs)
        if self.window_visible && self.dark_titlebar_frames > 0 {
            win32::apply_dark_titlebars_for_pid();
            self.dark_titlebar_frames = self.dark_titlebar_frames.saturating_sub(1);
        }

        // Keep tray-exit restore flag in sync with settings
        win32::set_restore_routes_on_exit(self.ctrl.config.settings.restore_app_routing_on_exit);

        // Handle System Tray, Single-Instance Wakeup & Global Hotkey events
        for ev in self.tray_host.poll_events() {
            match ev {
                HostEvent::ShowWindow => self.show_main_window(ctx),
                HostEvent::ToggleMicMute => self.ctrl.toggle_mic_mute(),
                HostEvent::StopAllSounds => unsafe { bss_soundboard_stop_all() },
                HostEvent::ExitApp => {
                    self.really_closing = true;
                }
                HostEvent::HotkeyPressed(id) => self.ctrl.execute_hotkey(id),
            }
        }

        // Reliable Exit from System Tray (works even when hidden SW_HIDE or minimized to tray!)
        if self.really_closing || win32::is_exit_requested() {
            self.really_closing = true;
            self.compact_window_open = false;
            self.perform_clean_shutdown();
            ctx.send_viewport_cmd(ViewportCommand::Close);
            return;
        }

        // Sync hotkeys if changed
        if self.ctrl.hotkeys_dirty {
            self.ctrl.hotkeys_dirty = false;
            let specs = self.ctrl.collect_hotkey_specs();
            self.tray_host.update_hotkeys(specs);
        }
        // Keep failed hotkey conflict feedback in sync with tray thread
        let latest_failed = self.tray_host.failed_hotkey_combos();
        if latest_failed != self.ctrl.failed_hotkeys {
            self.ctrl.failed_hotkeys = latest_failed;
        }
        let latest_failed_ids = self.tray_host.failed_hotkey_ids();
        if latest_failed_ids != self.ctrl.failed_hotkey_ids {
            self.ctrl.failed_hotkey_ids = latest_failed_ids;
        }

        // Intercept Window Close -> Minimize to Tray if configured
        if ctx.input(|i| i.viewport().close_requested()) {
            if !self.really_closing && !win32::is_exit_requested() && self.ctrl.config.settings.minimize_to_tray_on_close {
                ctx.send_viewport_cmd(ViewportCommand::CancelClose);
                self.hide_to_tray(ctx);
            }
        }

        // Tick audio controller (event-driven device watcher + meters ONLY when actually visible on screen!)
        let minimized = ctx.input(|i| i.viewport().minimized.unwrap_or(false));
        let focused = ctx.input(|i| i.viewport().focused).unwrap_or(true);
        let main_visible = self.window_visible && !minimized;
        let any_ui_visible = main_visible || self.compact_window_open;
        let need_sessions = main_visible && (self.inspector_state.is_some() || self.page == NavPage::AudioFlow);
        let fx_open = self.fx_rack_state.is_some();
        let poll_meters = self.compact_window_open
            || (main_visible
                && (self.page == NavPage::Mixer
                    || self.page == NavPage::AudioFlow
                    || self.page == NavPage::Soundboard
                    || fx_open));
        self.ctrl.tick(any_ui_visible, need_sessions, fx_open, poll_meters);

        // If hidden to tray or minimized to taskbar (and Compact Mode closed), skip ALL UI painting -> ~0% CPU & GPU!
        if !main_visible {
            if self.compact_window_open {
                self.render_compact_viewport(ctx);
                schedule_paced_repaint(ctx, if self.ctrl.any_meter_active { 45.0 } else { 250.0 });
            } else {
                schedule_paced_repaint(ctx, 1000.0);
            }
            self.last_frame_end = Instant::now();
            self.flight_recorder.record_ui_frame(frame_t0.elapsed().as_micros().min(u32::MAX as u128) as u32, any_ui_visible);
            return;
        }

        // --- Left Wave Link 3.5 Navigation Sidebar (scales cleanly on 1080p/1440p/4K) ---
        let win_w = ctx.screen_rect().width();
        let wide = win_w >= 1680.0;
        let side_w = if self.sidebar_collapsed {
            if wide { 64.0 } else { 58.0 }
        } else if wide {
            234.0
        } else {
            212.0
        };
        egui::SidePanel::left("bss_sidebar")
            .exact_width(side_w)
            .resizable(false)
            .frame(egui::Frame::new().fill(BG_SIDEBAR).inner_margin(vec2(12.0, 16.0)))
            .show(ctx, |ui| {
                // Brand Header + Collapse toggle
                ui.horizontal(|ui| {
                    ui.spacing_mut().item_spacing.x = 8.0;
                    let (mrect, mresp) = ui.allocate_exact_size(vec2(30.0, 30.0), Sense::click());
                    if ui.is_rect_visible(mrect) {
                        if mresp.hovered() {
                            ui.painter().rect_filled(mrect, CornerRadius::same(7), BG_CARD);
                        }
                        let mcol = if mresp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
                        draw_icon(ui.painter(), Icon::Menu, mrect.center(), 18.0, mcol);
                    }
                    if mresp.on_hover_text("Toggle Sidebar").clicked() {
                        self.sidebar_collapsed = !self.sidebar_collapsed;
                        self.ctrl.config.settings.sidebar_collapsed = self.sidebar_collapsed;
                        self.ctrl.mark_dirty();
                    }
                    if !self.sidebar_collapsed {
                        let (ir, _) = ui.allocate_exact_size(vec2(22.0, 22.0), Sense::hover());
                        draw_icon(ui.painter(), Icon::BrandWave, ir.center(), 20.0, ACCENT_TEAL);
                        ui.label(RichText::new("Bettter Sound").size(if wide { 15.5 } else { 14.5 }).strong().color(TEXT_PRIMARY));
                    }
                });

                ui.add_space(18.0);
                if !self.sidebar_collapsed {
                    ui.label(RichText::new("TOOLS").size(10.5).strong().color(TEXT_MUTED));
                    ui.add_space(6.0);
                }

                let nav_items = [
                    (NavPage::Mixer, "NavMixer", "Mixer"),
                    (NavPage::AudioFlow, "NavFlow", "Audio Flow"),
                    (NavPage::Soundboard, "NavSoundboard", "Soundboard"),
                    (NavPage::Settings, "NavSettings", "Settings"),
                ];

                let nav_h = if wide { 42.0 } else { 38.0 };
                let nav_icon_sz = if wide { 19.0 } else { 17.0 };
                let nav_font_sz = if wide { 14.5 } else { 13.5 };
                for (p, icon_kind, label) in nav_items {
                    let active = self.page == p;
                    let (rect, resp) = ui.allocate_exact_size(vec2(ui.available_width(), nav_h), Sense::click());
                    if ui.is_rect_visible(rect) {
                        let pt = ui.painter();
                        if active {
                            pt.rect_filled(rect, CornerRadius::same(8), BG_CARD);
                            pt.rect_filled(
                                Rect::from_min_size(pos2(rect.left() + 2.0, rect.top() + 8.0), vec2(3.5, rect.height() - 16.0)),
                                CornerRadius::same(2),
                                ACCENT_TEAL,
                            );
                        } else if resp.hovered() {
                            pt.rect_filled(rect, CornerRadius::same(8), Color32::from_rgb(0x1D, 0x1D, 0x20));
                        }
                        let col = if active { ACCENT_TEAL } else if resp.hovered() { TEXT_PRIMARY } else { TEXT_SECONDARY };
                        let icon_center = if self.sidebar_collapsed {
                            rect.center()
                        } else {
                            pos2(rect.left() + 23.0, rect.center().y)
                        };
                        draw_category_icon(pt, icon_kind, icon_center, nav_icon_sz, col);
                        if !self.sidebar_collapsed {
                            pt.text(
                                pos2(rect.left() + 44.0, rect.center().y),
                                egui::Align2::LEFT_CENTER,
                                label,
                                egui::FontId::proportional(nav_font_sz),
                                if active { TEXT_PRIMARY } else { TEXT_SECONDARY },
                            );
                        }
                    }
                    let resp = if self.sidebar_collapsed {
                        resp.on_hover_text(label)
                    } else {
                        resp
                    };
                    if resp.clicked() {
                        self.page = p;
                    }
                    ui.add_space(4.0);
                }

                // Bottom live footprint card pinned tightly to bottom
                if !self.sidebar_collapsed {
                    let rem = (ui.available_height() - 82.0).max(8.0);
                    ui.add_space(rem);
                    let card_resp = egui::Frame::new()
                        .fill(Color32::from_rgb(0x1B, 0x1B, 0x1E))
                        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                        .corner_radius(CornerRadius::same(9))
                        .inner_margin(11.0)
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            let bound_cables = self.ctrl.config.mixes.iter()
                                .flat_map(|m| m.output_device_ids.iter())
                                .filter(|oid| self.ctrl.virtual_pairs.iter().any(|vp| vp.render_id.eq_ignore_ascii_case(oid)))
                                .count() as i32;
                            let active_mics = bound_cables + self.ctrl.active_usb_mics;
                            let active_ch_outs = self.ctrl.active_usb_ch_sinks;
                            let active_virt = active_mics + active_ch_outs;
                            ui.label(RichText::new("NATIVE RUST + C++20 AVX2").size(9.5).strong().color(ACCENT_TEAL));
                            ui.add_space(3.0);
                            ui.horizontal(|ui| {
                                ui.label(RichText::new(format!("{:.2}% CPU", self.ctrl.process_cpu_percent)).size(12.0).color(TEXT_PRIMARY));
                                ui.label(RichText::new("•").color(TEXT_MUTED));
                                ui.label(RichText::new(format!("{:.0} MB", self.ctrl.process_memory_mb)).size(12.0).color(TEXT_PRIMARY));
                            });
                            if self.ctrl.engine_ready && !self.ctrl.usb_mic_driver_available && active_virt == 0 {
                                ui.label(RichText::new("Virtual Driver Needed").size(11.5).color(ACCENT_AMBER));
                            } else if active_ch_outs > 0 {
                                ui.label(RichText::new(format!("{} Outputs • {} Mics", active_ch_outs, active_mics)).size(11.5).color(TEXT_MUTED));
                            } else {
                                ui.label(RichText::new(format!("{} Virtual Outputs Ready", active_virt)).size(11.5).color(TEXT_MUTED));
                            }
                        });
                    card_resp.response.on_hover_text(format!(
                        "Total Process CPU: {:.2}% (matches Task Manager)\nAudio DSP Budget: {:.1}% of 10ms block\nWorking Set RAM: {:.1} MB\nVirtual Channel Outputs: {}  |  Virtual Mics: {}",
                        self.ctrl.process_cpu_percent,
                        self.ctrl.telemetry.cpu_load_percent,
                        self.ctrl.process_memory_mb,
                        self.ctrl.active_usb_ch_sinks,
                        self.ctrl.active_usb_mics,
                    ));
                }
            });

        // --- Main Content Canvas ---
        let canvas_margin = if wide { vec2(28.0, 22.0) } else { vec2(20.0, 16.0) };
        egui::CentralPanel::default()
            .frame(egui::Frame::new().fill(BG_CANVAS).inner_margin(canvas_margin))
            .show(ctx, |ui| match self.page {
                NavPage::Mixer => {
                    if let Some(act) = render_mixer_view(
                        ui,
                        &mut self.ctrl,
                        &mut self.mixer_state,
                        &mut self.tex_cache,
                        self.compact_window_open,
                    ) {
                        match act {
                            MixerAction::OpenChannelInspector(id) => {
                                self.close_all_modals();
                                self.ctrl.ensure_installed_apps_scanned();
                                self.inspector_state = Some(ChannelInspectorState::new(id));
                            }
                            MixerAction::CreateChannel => {
                                self.close_all_modals();
                                self.ctrl.ensure_installed_apps_scanned();
                                let id = self.ctrl.add_channel(ChannelModel {
                                    id: 0,
                                    name: "New Channel".into(),
                                    icon_kind: "Game".into(),
                                    accent_hex: "#1A7A68".into(),
                                    custom_image_path: String::new(),
                                    source_type: 0,
                                    device_id: String::new(),
                                    process_names: vec![],
                                    master_volume: 0.85,
                                    muted: false,
                                    mute_hotkey: String::new(),
                                    dsp: DspConfigModel::default(),
                                    vst_slots: vec![],
                                });
                                self.inspector_state = Some(ChannelInspectorState::new(id));
                            }
                            MixerAction::OpenFxRack(id) => {
                                self.close_all_modals();
                                self.fx_rack_state = Some(FxRackState::new(id));
                            }
                            MixerAction::OpenMixEditor(id) => {
                                self.close_all_modals();
                                self.mix_editor_state = Some(MixEditorState::new(id));
                            }
                            MixerAction::CreateMix => {
                                self.close_all_modals();
                                let n = self.ctrl.config.mixes.len() + 1;
                                let id = self.ctrl.add_mix(format!("Custom Mix {}", n), "Broadcast".into());
                                self.mix_editor_state = Some(MixEditorState::new(id));
                            }
                            MixerAction::OpenSmartSwitch => {
                                self.close_all_modals();
                                self.smart_switch_open = true;
                            }
                            MixerAction::ToggleCompactWindow => {
                                self.compact_window_open = !self.compact_window_open;
                                self.compact_dark_frames = 2;
                                self.last_compact_horiz = self.ctrl.config.settings.compact_window_horizontal;
                            }
                        }
                    }
                }
                NavPage::AudioFlow => render_audio_flow_view(ui, &self.ctrl, &mut self.flow_state),
                NavPage::Soundboard => render_soundboard_view(ui, &mut self.ctrl, &mut self.sb_state, &mut self.tex_cache),
                NavPage::Settings => {
                    render_settings_view(ui, &mut self.ctrl, &mut self.settings_state);
                    if self.ctrl.sidebar_sync_needed {
                        self.ctrl.sidebar_sync_needed = false;
                        self.sidebar_collapsed = self.ctrl.config.settings.sidebar_collapsed;
                    }
                }
            });

        // --- Modal Windows (with dimmed backdrop scrim + click-outside / Esc dismissal when not recording a hotkey) ---
        let any_modal = self.inspector_state.is_some()
            || self.fx_rack_state.is_some()
            || self.mix_editor_state.is_some()
            || self.smart_switch_open;
        let esc_pressed = any_modal
            && !ctx.wants_keyboard_input()
            && ctx.input(|i| i.key_pressed(egui::Key::Escape));

        let backdrop_clicked = if any_modal {
            draw_modal_backdrop(ctx)
        } else {
            false
        };
        let dismiss_req = esc_pressed || backdrop_clicked;

        if let Some(mut st) = self.inspector_state.take() {
            let mut open = true;
            if dismiss_req {
                if st.recording_hotkey {
                    st.recording_hotkey = false;
                } else if st.app_picker_open {
                    st.app_picker_open = false;
                } else {
                    open = false;
                }
            }
            if open {
                if let Some(InspectorAction::OpenFullFxRack(ch_id)) =
                    render_channel_inspector_modal(ctx, &mut self.ctrl, &mut st, &mut self.tex_cache, &mut open)
                {
                    self.fx_rack_state = Some(FxRackState::new(ch_id));
                }
            }
            if open {
                self.inspector_state = Some(st);
            }
        }

        if let Some(mut st) = self.fx_rack_state.take() {
            let mut open = !dismiss_req;
            render_fx_rack_modal(ctx, &mut self.ctrl, &mut st, &mut open);
            if open {
                self.fx_rack_state = Some(st);
            }
        }

        if let Some(mut st) = self.mix_editor_state.take() {
            let mut open = true;
            if dismiss_req {
                if st.recording_hotkey {
                    st.recording_hotkey = false;
                } else {
                    open = false;
                }
            }
            if open {
                render_mix_editor_modal(ctx, &mut self.ctrl, &mut st, &mut open);
            }
            if open {
                self.mix_editor_state = Some(st);
            }
        }

        if self.smart_switch_open {
            let mut open = !dismiss_req;
            if open {
                render_smart_switch_modal(ctx, &mut self.ctrl, &mut open);
            }
            self.smart_switch_open = open;
        }

        // --- Secondary Pop-Out Compact Mode Viewport ---
        if self.compact_window_open {
            self.render_compact_viewport(ctx);
        }

        // --- Adaptive Reactive Repaint Scheduling (smooth active meters, instant pointer input, <0.2% active CPU!) ---
        if !self.ctrl.engine_ready || (self.fx_rack_state.is_some() && (self.ctrl.any_meter_active || focused)) {
            schedule_paced_repaint(ctx, 40.0);
        } else if self.ctrl.any_meter_active {
            // Focused window: 25 FPS silky meters. Unfocused (2nd monitor while gaming): 12 FPS!
            schedule_paced_repaint(ctx, if focused { 40.0 } else { 83.0 });
        } else if self.fx_rack_state.is_some() {
            schedule_paced_repaint(ctx, 160.0);
        } else {
            schedule_paced_repaint(ctx, 250.0);
        }
        self.last_frame_end = Instant::now();
        self.flight_recorder.sync_channel_names(&self.ctrl.config);
        self.flight_recorder.record_ui_frame(frame_t0.elapsed().as_micros().min(u32::MAX as u128) as u32, any_ui_visible);
    }

    fn on_exit(&mut self, _gl: Option<&eframe::glow::Context>) {
        self.perform_clean_shutdown();
    }
}

impl BssDesktopApp {
    fn render_compact_viewport(&mut self, ctx: &egui::Context) {
        let horiz = self.ctrl.config.settings.compact_window_horizontal;
        let sz = if horiz { vec2(960.0, 152.0) } else { vec2(340.0, 492.0) };
        let min_sz = if horiz { vec2(440.0, 146.0) } else { vec2(280.0, 260.0) };
        let vid = ViewportId::from_hash_of("bss_compact_mini_viewport");
        let mut close_req = false;
        let orientation_changed = horiz != self.last_compact_horiz;
        if orientation_changed {
            self.last_compact_horiz = horiz;
        }

        let mut vb = ViewportBuilder::default()
            .with_title("Bettter Sound System — Mini")
            .with_inner_size(sz)
            .with_min_inner_size(min_sz)
            .with_always_on_top()
            .with_resizable(true);
        if crate::config::is_compact_pos_set(
            self.ctrl.config.settings.compact_window_left,
            self.ctrl.config.settings.compact_window_top,
        ) {
            vb = vb.with_position(pos2(
                self.ctrl.config.settings.compact_window_left as f32,
                self.ctrl.config.settings.compact_window_top as f32,
            ));
        }
        if let Some(ic) = &self.app_icon {
            vb = vb.with_icon(ic.clone());
        }

        let mut compact_active_input = false;
        ctx.show_viewport_immediate(
            vid,
            vb,
            |ctx, _class| {
                let (c_disc, c_move) = ctx.input(|i| {
                    let click_or_key = i.pointer.any_pressed()
                        || i.pointer.any_released()
                        || i.raw_scroll_delta.length_sq() > 0.01
                        || i.events.iter().any(|e| matches!(e, egui::Event::Key { .. } | egui::Event::Text(_)));
                    let moving = i.pointer.any_down() || i.pointer.delta().length_sq() > 0.01;
                    (click_or_key, moving)
                });
                if c_disc || c_move {
                    compact_active_input = true;
                }
                if self.compact_dark_frames > 0 {
                    win32::apply_dark_titlebars_for_pid();
                    self.compact_dark_frames = self.compact_dark_frames.saturating_sub(1);
                }
                if orientation_changed {
                    ctx.send_viewport_cmd(ViewportCommand::InnerSize(sz));
                    ctx.send_viewport_cmd(ViewportCommand::MinInnerSize(min_sz));
                }
                if let Some(outer) = ctx.input(|i| i.viewport().outer_rect) {
                    let nx = outer.min.x as f64;
                    let ny = outer.min.y as f64;
                    if nx.is_finite() && ny.is_finite() && nx > -100_000.0 && ny > -100_000.0
                        && ((nx - self.ctrl.config.settings.compact_window_left).abs() > 4.0
                            || (ny - self.ctrl.config.settings.compact_window_top).abs() > 4.0)
                    {
                        self.ctrl.config.settings.compact_window_left = nx;
                        self.ctrl.config.settings.compact_window_top = ny;
                        self.ctrl.mark_dirty();
                    }
                }
                if ctx.input(|i| i.viewport().close_requested()) {
                    close_req = true;
                }
                egui::CentralPanel::default()
                    .frame(egui::Frame::new().fill(BG_CANVAS).inner_margin(vec2(12.0, 8.0)))
                    .show(ctx, |ui| {
                        render_compact_window(ui, &mut self.ctrl, &mut self.tex_cache, &mut close_req);
                    });
            },
        );
        if compact_active_input {
            self.last_pointer_activity = Instant::now();
        }
        if close_req {
            self.compact_window_open = false;
        }
    }
}
