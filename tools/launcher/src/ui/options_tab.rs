//! The options editor: the game's Insert/F1 menu (gpu/vk/vk_menu.cpp) over the
//! plain-Rust `OptionsModel`.
//!
//! The rows are the menu's own, in the menu's order; the values are only kept
//! here. Saving a row turns into the `IniChange`s the ini writer (L8/L9) writes;
//! nothing in this file touches afterglow_options.ini.

use std::path::PathBuf;
use std::sync::mpsc::Sender;

use gpui::prelude::*;
use gpui::*;
use gpui_component::{
    ActiveTheme as _, Disableable as _, Icon, IndexPath, Sizable as _,
    button::{Button, ButtonVariants as _},
    input::{Input, InputEvent, InputState},
    menu::{DropdownMenu as _, PopupMenuItem},
    scroll::ScrollableElement as _,
    searchable_list::SearchableVec,
    select::{Select, SelectEvent, SelectItem, SelectState},
    separator::Separator,
    slider::{Slider, SliderEvent, SliderState, SliderValue},
    switch::Switch,
    tab::{Tab, TabBar},
    tag::Tag,
    v_flex,
};

use super::backend::{Event, LiveBackend};
use super::state::*;
use super::theme;

use crate::options_model::{FPS_PRESETS, clamp_fps_hz};

const CHEVRON_DOWN_SVG: &[u8] = br#"<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m6 9 6 6 6-6"/></svg>"#;
const CHECK_SVG: &[u8] = br#"<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M20 6 9 17l-5-5"/></svg>"#;

/// One entry of a dropdown: the value its row takes, and what the player reads.
#[derive(Clone)]
pub struct ChoiceItem {
    pub value: i32,
    pub label: SharedString,
}

impl ChoiceItem {
    pub fn new(value: i32, label: impl Into<SharedString>) -> Self {
        ChoiceItem { value, label: label.into() }
    }
}

impl SelectItem for ChoiceItem {
    type Value = i32;

    fn title(&self) -> SharedString {
        self.label.clone()
    }

    fn value(&self) -> &i32 {
        &self.value
    }
}

/// The release-channel choice: Stable or Pre-release; the values are the saved AG_UPDATE_CHANNEL spellings.
pub fn update_channel_items() -> Vec<ChoiceItem> {
    vec![ChoiceItem::new(0, "Stable"), ChoiceItem::new(1, "Pre-release")]
}

pub fn update_channel_index(channel: crate::updater::Channel) -> usize {
    match channel {
        crate::updater::Channel::Stable => 0,
        crate::updater::Channel::Prerelease => 1,
    }
}

/// The dropdown's entries for a row: the menu's own steps, without its empty ones.
pub fn gpu_items(names: Option<&[String]>) -> Vec<ChoiceItem> {
    let mut items = vec![ChoiceItem::new(0, "Auto")];
    match names {
        Some(list) => {
            for (i, name) in list.iter().enumerate() {
                items.push(ChoiceItem::new((i + 1) as i32, format!("{i}: {name}")));
            }
        }
        None => {
            for i in 0..8 {
                items.push(ChoiceItem::new(i + 1, format!("{i}: Device {i}")));
            }
        }
    }
    items
}

pub fn pad_choice_items() -> Vec<ChoiceItem> {
    PAD_INPUTS.iter().filter(|&&(v, _)| !(0..=3).contains(&v)).map(|&(v, label)| ChoiceItem::new(v, label)).collect()
}

pub fn key_choice_items(current_vk: i32) -> Vec<ChoiceItem> {
    let mut items: Vec<ChoiceItem> = BINDABLE_KEYS
        .iter()
        .map(|&vk| ChoiceItem::new(vk, vk_key_name(vk)))
        .collect();
    if current_vk > 0 && !BINDABLE_KEYS.contains(&current_vk) {
        items.push(ChoiceItem::new(current_vk, vk_key_name(current_vk)));
    }
    items
}

pub fn binding_pos(items: &[ChoiceItem], value: i32) -> Option<usize> {
    items.iter().position(|item| item.value == value)
}

pub fn row_items(row: &OptionsRow, model: &OptionsModel) -> Vec<ChoiceItem> {
    if row.kind == RowKind::Gpu {
        gpu_items(model.gpu_names())
    } else {
        dropdown_items(row)
    }
}

pub fn dropdown_items(row: &OptionsRow) -> Vec<ChoiceItem> {
    match row.kind {
        RowKind::Fps => fps_items(&[]),
        RowKind::Display => vec![ChoiceItem::new(0, "Default")],
        RowKind::Gpu => gpu_items(None),
        RowKind::Choice(names) => (0..=(row.hi - row.lo))
            .filter_map(|n| {
                names
                    .get(n as usize)
                    .filter(|label| !label.is_empty())
                    .map(|label| ChoiceItem::new(row.lo + n, *label))
            })
            .collect(),
        RowKind::Percent | RowKind::Scale | RowKind::Page => Vec::new(),
    }
}

pub fn fps_label(hz: i32) -> String {
    if hz <= 0 { "Off".to_string() } else { hz.to_string() }
}

/// Sorted preset + custom rates (`0` = Off first, custom `10..=500` merged).
pub fn fps_items(customs: &[i32]) -> Vec<ChoiceItem> {
    let mut rates: std::collections::BTreeSet<i32> = FPS_PRESETS.iter().copied().collect();
    for &hz in customs {
        rates.insert(clamp_fps_hz(hz));
    }
    rates.into_iter().map(|hz| ChoiceItem::new(hz, fps_label(hz))).collect()
}

/// Minimum width so neither the dropdown trigger nor its popup cuts any option.
pub fn dropdown_width(items: &[ChoiceItem]) -> Pixels {
    let chars = items.iter().map(|i| i.label.chars().count()).max().unwrap_or(8);
    px((chars as f32 * 8.5 + 64.0).max(116.0))
}

/// What the editable FPS dropdown's text means right now.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FpsTyped {
    /// `0` or `"off"`: uncapped.
    Off,
    /// Any rate inside `10..=500`.
    Hz(i32),
    /// A number outside `10..=500`: wait until Enter or blur before clamping.
    OutOfRange(i32),
    /// Empty or non-numeric: ignore while typing, revert on Enter or blur.
    Invalid,
}

/// No clamping on the way in: `7` may be the first digit of `75`.
pub fn parse_fps(text: &str) -> FpsTyped {
    let text = text.trim();
    if text.eq_ignore_ascii_case("off") {
        return FpsTyped::Off;
    }
    let Ok(n) = text.parse::<i32>() else {
        return FpsTyped::Invalid;
    };
    match n {
        ..=0 => FpsTyped::Off,
        10..=500 => FpsTyped::Hz(n),
        _ => FpsTyped::OutOfRange(n),
    }
}

fn launch_args_examples(os: &str) -> (&'static str, &'static str) {
    match os {
        "windows" => (
            "e.g. ENV=1 wrapper.exe or %command% --arg",
            r#"Added before the game command (for example: wrapper.exe, "C:\Tools\wrapper.exe" %command%, or ENV=1 %command% --arg). Saved as AG_LAUNCH_ARGS in config/launcher_env.txt."#,
        ),
        "macos" => (
            "e.g. arch -arm64 or MTL_HUD_ENABLED=1 %command%",
            "Added before the game command (for example: arch -arm64, caffeinate -i, or MTL_HUD_ENABLED=1 %command%). Saved as AG_LAUNCH_ARGS in config/launcher_env.txt.",
        ),
        _ => (
            "e.g. gamemoderun or mangohud %command%",
            "Added before the game command (for example: gamemoderun, mangohud, or MANGOHUD=1 gamemoderun %command%). Saved as AG_LAUNCH_ARGS in config/launcher_env.txt.",
        ),
    }
}

/// The options editor's view.
pub struct OptionsView {
    pub model: OptionsModel,
    /// The launcher's own files, written on Save: the switch file, and
    /// user/launcher_env.txt's online and Advanced settings.
    pub(super) backend: LiveBackend,
    /// The window's event line: a save sends `OptionsSaved` down it.
    pub(super) tx: Sender<Event>,
    game: PathBuf,
    /// user/launcher_env.txt: where launcher-side settings (`AG_ONLINE_PACKAGE`,
    /// the Advanced switches) live.
    env_file: PathBuf,
    /// The Percent/Scale rows' sliders, by row name.
    sliders: Vec<(&'static str, Entity<SliderState>)>,
    /// Every fixed-list dropdown row's state, by row name.
    selects: Vec<(&'static str, Entity<SelectState<SearchableVec<ChoiceItem>>>, Pixels)>,
    /// FPS limit's single editable dropdown text state and added custom rates.
    fps_input: Entity<InputState>,
    fps_customs: Vec<i32>,
    launch_args_input: Entity<InputState>,
    /// Direct online's server address, and the last check of its settings.
    door_input: Entity<InputState>,
    check: Option<Result<String, String>>,
    /// The check that runs; dropping it drops its answer.
    check_task: Option<Task<()>>,
    /// The Online tab's multiplayer part.
    pub(super) home: super::online_tab::Home,
    /// The Advanced tab's release channel dropdown (`AG_UPDATE_CHANNEL`).
    channel_select: Entity<SelectState<SearchableVec<ChoiceItem>>>,
    /// The Advanced tab's tuning row, read from the game folder once a second while the tab is open.
    tune: TuneRow,
    controls_page: bool,
    rows_scroll: ScrollHandle,
    control_selects: Vec<(
        Option<Entity<SelectState<SearchableVec<ChoiceItem>>>>,
        [Entity<SelectState<SearchableVec<ChoiceItem>>>; 2],
    )>,
    _subscriptions: Vec<Subscription>,
    /// The line under the buttons: what the last save or reset did.
    pub notice: String,
}

impl OptionsView {
    /// Open the editor on <game>/afterglow_options.ini. An absent file is the
    /// game's defaults; a present one is loaded through the options model.
    /// <user> is the folder whose launcher_env.txt holds a custom FPS rate.
    pub fn new(
        window: &mut Window,
        cx: &mut Context<Self>,
        backend: LiveBackend,
        tx: Sender<Event>,
    ) -> Self {
        let game = backend.layout.game.clone();
        let env_file = backend.layout.env_file.clone();
        let mut model = OptionsModel::new();
        let mut values = Vec::new();
        let path = crate::ini::read_path(&game);
        let mut loaded_options = None;
        let mut loaded_render_height = None;
        if let Ok(file) = crate::ini::Ini::load(&path) {
            loaded_render_height = file.get_int("render_height");
            let mut options = crate::options_model::Options::new();
            options.load(&file);
            for (i, row) in OPTIONS_ROWS.iter().enumerate() {
                if row.kind == RowKind::Page {
                    continue;
                }
                if let Some(v) = options.get_i32(row.key) {
                    values.push((i, v));
                }
            }
            loaded_options = Some(options);
            model.adopt_direct(DirectOnline::from_ini(&file));
        }
        model.adopt(&values);
        if let Some(ref opts) = loaded_options {
            model.adopt_controls(opts);
        }
        model.set_gpu_names(super::gpus::enumerate_vulkan_1_3());
        let mut fps_customs = Vec::new();
        if let Some(hz) = model.value("FPS limit") {
            if hz > 0 && !FPS_PRESETS.contains(&hz) {
                fps_customs.push(hz);
            }
        }
        model.running = crate::ini::game_running(&game);
        // The launcher's own settings, as the files a start reads have them.
        let setting = |name: &str| crate::envfile::setting(&backend.layout, name);
        let package = {
            let value = setting("AG_ONLINE_PACKAGE");
            let value = value.trim();
            (!value.is_empty()).then(|| PathBuf::from(value))
        };
        let online_use = setting("AG_ONLINE").trim().eq_ignore_ascii_case("package");
        let mut switch_from = None;
        let bot_match = crate::cli::botmatch_on(&backend.layout, &mut switch_from);
        model.adopt_launcher(bot_match, package, online_use);
        model.adopt_local_server(setting("HOS_LOCAL_SERVER").trim() != "0");
        let launch_args = setting("AG_LAUNCH_ARGS").replace(['\r', '\n'], " ").trim().to_string();
        model.adopt_launch_args(launch_args.clone());
        let auto_update = {
            let v = setting("AG_AUTO_UPDATE");
            let v = v.trim();
            v == "1" || v.eq_ignore_ascii_case("true")
        };
        model.adopt_auto_update(auto_update);
        let update_channel = crate::updater::channel(&backend.layout);
        model.adopt_update_channel(update_channel);
        model.adopt_nix_managed(crate::updater::nix_managed_now());
        let fast = crate::fast::settings(&backend.layout);
        for knob in ADV_KNOBS.iter() {
            let raw = setting(knob.key);
            let on = match fast.iter().find(|(k, _)| *k == knob.key) {
                Some((_, v)) => knob.is_active(v),
                None if knob.key == "HOS_FIX_C8" && raw.trim().is_empty() => model.knob("HOS_RENDER_MAX_H"),
                None => knob.is_active_with_ini(&raw, loaded_render_height),
            };
            model.adopt_knob(knob.key, on);
        }

        let mut sliders: Vec<(&'static str, Entity<SliderState>)> = Vec::new();
        let mut selects: Vec<(&'static str, Entity<SelectState<SearchableVec<ChoiceItem>>>, Pixels)> = Vec::new();
        let mut subscriptions = Vec::new();
        for row in OPTIONS_ROWS.iter().filter(|r| row_available(r)) {
            let name = row.name;
            if matches!(row.kind, RowKind::Percent | RowKind::Scale) {
                let state = cx.new(|_| {
                    SliderState::new()
                        .min(row.lo as f32)
                        .max(row.hi as f32)
                        .step(row.step as f32)
                        .default_value(SliderValue::Single(model.value(row.name).unwrap_or(row.default) as f32))
                });
                let sub = cx.subscribe_in(
                    &state,
                    window,
                    move |this: &mut Self, _state: &Entity<SliderState>, event: &SliderEvent, window: &mut Window, cx: &mut Context<Self>| {
                        if let SliderEvent::Change(SliderValue::Single(v)) = event {
                            if this.model.set(name, v.round() as i32) {
                                this.sync_controls(window, cx, true);
                            }
                        }
                    },
                );
                sliders.push((name, state));
                subscriptions.push(sub);
            } else if is_dropdown(row) && row.kind != RowKind::Fps {
                let items = row_items(row, &model);
                let width = dropdown_width(&items);
                let selected = select_position(row, &model, &items);
                let state = cx.new(|cx| {
                    SelectState::new(SearchableVec::new(items), selected.map(IndexPath::new), window, cx)
                });
                let sub = cx.subscribe_in(
                    &state,
                    window,
                    move |this: &mut Self, _state: &Entity<SelectState<SearchableVec<ChoiceItem>>>, event: &SelectEvent<SearchableVec<ChoiceItem>>, window: &mut Window, cx: &mut Context<Self>| {
                        let SelectEvent::Confirm(Some(value)) = event else { return };
                        this.chose(name, *value, window, cx);
                    },
                );
                selects.push((name, state, width));
                subscriptions.push(sub);
            }
        }
        let channel_select = cx.new(|cx| {
            SelectState::new(
                SearchableVec::new(update_channel_items()),
                Some(IndexPath::new(update_channel_index(update_channel))),
                window,
                cx,
            )
        });
        subscriptions.push(cx.subscribe_in(
            &channel_select,
            window,
            move |this: &mut Self, _state, event: &SelectEvent<SearchableVec<ChoiceItem>>, window, cx| {
                let SelectEvent::Confirm(Some(value)) = event else { return };
                let channel = if *value == 1 {
                    crate::updater::Channel::Prerelease
                } else {
                    crate::updater::Channel::Stable
                };
                if this.model.set_update_channel(channel) {
                    this.sync_controls(window, cx, true);
                }
                cx.notify();
            },
        ));
        let input_text = fps_text(&model);
        let fps_input = cx.new(|cx| {
            InputState::new(window, cx)
                .placeholder("Hz")
                .default_value(input_text)
        });
        subscriptions.push(cx.subscribe_in(
            &fps_input,
            window,
            |this: &mut Self, _input: &Entity<InputState>, event: &InputEvent, window: &mut Window, cx: &mut Context<Self>| {
                this.fps_typed(event, window, cx);
            },
        ));
        let launch_args_input = cx.new(|cx| {
            InputState::new(window, cx)
                .placeholder(launch_args_examples(std::env::consts::OS).0)
                .default_value(launch_args)
        });
        subscriptions.push(cx.subscribe_in(
            &launch_args_input,
            window,
            |this: &mut Self, _input: &Entity<InputState>, event: &InputEvent, window: &mut Window, cx: &mut Context<Self>| {
                this.launch_args_typed(event, window, cx);
            },
        ));
        let door = model.direct().texts[0].clone();
        let door_input = cx.new(|cx| InputState::new(window, cx).placeholder("127.0.0.1:18443").default_value(door));
        subscriptions.push(cx.subscribe_in(
            &door_input,
            window,
            |this: &mut Self, input: &Entity<InputState>, event: &InputEvent, _window: &mut Window, cx: &mut Context<Self>| {
                if matches!(event, InputEvent::Change) {
                    let text = input.read(cx).value().to_string();
                    this.set_direct_text(0, &text, cx);
                }
            },
        ));
        let home = super::online_tab::Home::new(&backend.layout, window, cx);
        let tune = Self::read_tune(&backend);
        cx.spawn_in(window, async move |this, cx| {
            loop {
                cx.background_executor().timer(std::time::Duration::from_secs(1)).await;
                let alive = this.update_in(cx, |view, _window, cx| {
                    if view.model.tab != OptionsTab::Advanced {
                        return;
                    }
                    let now = Self::read_tune(&view.backend);
                    if now != view.tune {
                        view.tune = now;
                        cx.notify();
                    }
                });
                if alive.is_err() {
                    return;
                }
            }
        })
        .detach();
        let mut view = OptionsView {
            model,
            backend,
            tx,
            game,
            env_file,
            sliders,
            selects,
            fps_input,
            fps_customs,
            launch_args_input,
            door_input,
            check: None,
            check_task: None,
            home,
            channel_select,
            tune,
            controls_page: false,
            rows_scroll: ScrollHandle::default(),
            control_selects: Vec::new(),
            _subscriptions: subscriptions,
            notice: String::new(),
        };
        view.sync_controls(window, cx, true);
        view.load_page(0, None, window, cx);
        view
    }

    fn remember_custom_fps(&mut self, hz: i32) {
        if hz > 0 && !FPS_PRESETS.contains(&hz) && !self.fps_customs.contains(&hz) {
            self.fps_customs.push(hz);
            self.fps_customs.sort_unstable();
        }
    }

    fn commit_fps_text(&mut self, text: &str, finalize: bool) {
        let hz = match parse_fps(text) {
            FpsTyped::Off => 0,
            FpsTyped::Hz(n) => n,
            FpsTyped::OutOfRange(n) if finalize => clamp_fps_hz(n),
            _ => return,
        };
        self.model.set("FPS limit", hz);
        if finalize {
            self.remember_custom_fps(hz);
        }
    }

    /// A dropdown was confirmed.
    fn chose(&mut self, name: &'static str, value: i32, window: &mut Window, cx: &mut Context<Self>) {
        if !self.model.set(name, value) {
            return;
        }
        self.sync_controls(window, cx, true);
        cx.notify();
    }

    fn pick_fps(&mut self, hz: i32, window: &mut Window, cx: &mut Context<Self>) {
        let hz = clamp_fps_hz(hz);
        self.model.set("FPS limit", hz);
        self.remember_custom_fps(hz);
        self.sync_controls(window, cx, true);
        cx.notify();
    }

    /// Editable FPS box: valid rates apply live; Enter or blur tidies text and adds custom values.
    fn fps_typed(&mut self, event: &InputEvent, window: &mut Window, cx: &mut Context<Self>) {
        let done = matches!(event, InputEvent::PressEnter { .. } | InputEvent::Blur);
        if !done && !matches!(event, InputEvent::Change) {
            return;
        }
        let text = self.fps_input.read(cx).value().to_string();
        self.commit_fps_text(&text, done);
        self.sync_controls(window, cx, done);
        cx.notify();
    }

    fn sync_launch_args_input(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let want = self.model.launch_args().to_string();
        if self.launch_args_input.read(cx).value() != want.as_str() {
            self.launch_args_input.update(cx, |state, cx| state.set_value(want, window, cx));
        }
    }

    fn sync_door_input(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let want = self.model.direct().texts[0].clone();
        if self.door_input.read(cx).value() != want.as_str() {
            self.door_input.update(cx, |state, cx| state.set_value(want, window, cx));
        }
    }

    /// Stage one of direct online's texts; a check's answer was for the old ones.
    fn set_direct_text(&mut self, i: usize, text: &str, cx: &mut Context<Self>) {
        if text.trim() == self.model.direct().texts[i] {
            return;
        }
        match self.model.set_direct_text(i, text) {
            Ok(()) => self.forget_check(),
            Err(e) => self.notice = e,
        }
        cx.notify();
    }

    fn forget_check(&mut self) {
        self.check = None;
        self.check_task = None;
    }

    /// Check the staged settings, saved or not.
    fn check_server(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.check = None;
        let (backend, texts) = (self.backend.clone(), self.model.direct().texts.clone());
        let answer = cx.background_executor().spawn(async move { backend.check_server(&texts) });
        self.check_task = Some(cx.spawn_in(window, async move |this, cx| {
            let answer = answer.await;
            let _ = this.update_in(cx, |view, _window, cx| {
                view.check = Some(answer);
                view.check_task = None;
                cx.notify();
            });
        }));
        cx.notify();
    }

    fn launch_args_typed(&mut self, event: &InputEvent, window: &mut Window, cx: &mut Context<Self>) {
        let done = matches!(event, InputEvent::PressEnter { .. } | InputEvent::Blur);
        if !done && !matches!(event, InputEvent::Change) {
            return;
        }
        let clean = self.launch_args_input.read(cx).value().replace(['\r', '\n'], " ");
        let next = if done { clean.trim().to_string() } else { clean };
        self.model.set_launch_args(next.clone());
        if done {
            match crate::cli::split_launch_args(&next) {
                Ok(_) if self.notice.starts_with("Launch arguments") => self.notice.clear(),
                Ok(_) => {}
                Err(e) => self.notice = e,
            }
            self.sync_launch_args_input(window, cx);
        }
        cx.notify();
    }

    /// Push the model's values into every control: a preset cascades into the
    /// rows it sets, and a manual Graphics change makes the preset Custom again.
    pub(super) fn sync_controls(&mut self, window: &mut Window, cx: &mut Context<Self>, rewrite_fps_text: bool) {
        for (name, state, _) in &self.selects {
            let want = OPTIONS_ROWS
                .iter()
                .find(|r| r.name == *name)
                .and_then(|row| {
                    let items = row_items(row, &self.model);
                    select_position(row, &self.model, &items)
                });
            if state.read(cx).selected_index(cx).map(|ix| ix.row) != want {
                state.update(cx, |state, cx| state.set_selected_index(want.map(IndexPath::new), window, cx));
            }
        }
        for (name, state) in &self.sliders {
            if let Some(v) = self.model.value(name) {
                state.update(cx, |state, cx| state.set_value(SliderValue::Single(v as f32), window, cx));
            }
        }
        if !self.control_selects.is_empty() {
            let pad_items = pad_choice_items();
            for (i, (pad_sel, key_sels)) in self.control_selects.iter().enumerate() {
                if let Some(state) = pad_sel {
                    let want = self.model.pad_binding(i).and_then(|v| binding_pos(&pad_items, v));
                    if state.read(cx).selected_index(cx).map(|ix| ix.row) != want {
                        state.update(cx, |state, cx| state.set_selected_index(want.map(IndexPath::new), window, cx));
                    }
                }
                let keys = self.model.key_binding(i);
                for slot in 0..2 {
                    let kitems = key_choice_items(keys[slot]);
                    let want = binding_pos(&kitems, keys[slot]);
                    if key_sels[slot].read(cx).selected_index(cx).map(|ix| ix.row) != want {
                        key_sels[slot].update(cx, |state, cx| state.set_selected_index(want.map(IndexPath::new), window, cx));
                    }
                }
            }
        }
        let want_channel = update_channel_index(self.model.update_channel());
        if self.channel_select.read(cx).selected_index(cx).map(|ix| ix.row) != Some(want_channel) {
            self.channel_select.update(cx, |state, cx| {
                state.set_selected_index(Some(IndexPath::new(want_channel)), window, cx);
            });
        }
        if rewrite_fps_text {
            let want = fps_text(&self.model);
            if self.fps_input.read(cx).value() != want.as_str() {
                self.fps_input.update(cx, |state, cx| state.set_value(want, window, cx));
            }
        }
    }

    fn ensure_control_selects(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if !self.control_selects.is_empty() {
            return;
        }
        let pad_items = pad_choice_items();
        for i in 0..CONTROL_ROWS.len() {
            let pad_sel = if (4..16).contains(&i) {
                let items = pad_items.clone();
                let selected = self.model.pad_binding(i).and_then(|v| binding_pos(&items, v));
                let state = cx.new(|cx| SelectState::new(SearchableVec::new(items), selected.map(IndexPath::new), window, cx));
                let sub = cx.subscribe_in(
                    &state,
                    window,
                    move |this: &mut Self, _state, event: &SelectEvent<SearchableVec<ChoiceItem>>, window, cx| {
                        let SelectEvent::Confirm(Some(value)) = event else { return };
                        if this.model.set_pad_binding(i, *value) {
                            this.sync_controls(window, cx, true);
                        }
                        cx.notify();
                    },
                );
                self._subscriptions.push(sub);
                Some(state)
            } else {
                None
            };
            let keys = self.model.key_binding(i);
            let mut make_key = |slot: usize, this_subs: &mut Vec<Subscription>| {
                let items = key_choice_items(keys[slot]);
                let selected = binding_pos(&items, keys[slot]);
                let state = cx.new(|cx| SelectState::new(SearchableVec::new(items), selected.map(IndexPath::new), window, cx));
                let sub = cx.subscribe_in(
                    &state,
                    window,
                    move |this: &mut Self, _state, event: &SelectEvent<SearchableVec<ChoiceItem>>, window, cx| {
                        let SelectEvent::Confirm(Some(value)) = event else { return };
                        if this.model.set_key_binding(i, slot, *value) {
                            this.sync_controls(window, cx, true);
                        }
                        cx.notify();
                    },
                );
                this_subs.push(sub);
                state
            };
            let k0 = make_key(0, &mut self._subscriptions);
            let k1 = make_key(1, &mut self._subscriptions);
            self.control_selects.push((pad_sel, [k0, k1]));
        }
    }

    fn open_controls_page(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.ensure_control_selects(window, cx);
        self.controls_page = true;
        self.rows_scroll.set_offset(point(px(0.), px(0.)));
        self.sync_controls(window, cx, true);
        cx.notify();
    }

    /// Write the save: afterglow_options.ini's keys, then the launcher's own
    /// files (Bot Match's switch, the online package, the Advanced switches).
    /// A file that cannot be written names itself and the staged state is kept.
    fn save(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let typed_fps = self.fps_input.read(cx).value().to_string();
        self.commit_fps_text(&typed_fps, true);
        let typed_launch = self.launch_args_input.read(cx).value().replace(['\r', '\n'], " ").trim().to_string();
        if let Err(e) = crate::cli::split_launch_args(&typed_launch) {
            self.notice = e;
            cx.notify();
            return;
        }
        self.model.set_launch_args(typed_launch);
        let mut model = self.model.clone();
        let outcome = match model.save() {
            Ok(outcome) => outcome,
            Err(e) => {
                self.notice = e.to_string();
                self.sync_controls(window, cx, true);
                cx.notify();
                return;
            }
        };
        let read_path = crate::ini::read_path(&self.game);
        let write_path = crate::ini::write_path(&self.game);
        if !outcome.ini.is_empty() || !outcome.bindings.is_empty() || !outcome.direct.is_empty() {
            let mut file = match crate::ini::Ini::load(&read_path) {
                Ok(f) => f,
                Err(e) => {
                    self.notice = format!("{} could not be read: {e}", read_path.display());
                    cx.notify();
                    return;
                }
            };
            for c in &outcome.ini {
                if c.remove {
                    file.remove(c.key);
                } else {
                    file.set(c.key, &c.value.to_string());
                }
            }
            for (k, v) in &outcome.bindings {
                file.set(k, v);
            }
            // Legacy face-button pad remapping and layout preset are gone: drop stale lines.
            for k in ["pad_a", "pad_b", "pad_x", "pad_y", "layout_preset"] {
                file.remove(k);
            }
            for (k, v) in &outcome.direct {
                match v {
                    Some(v) => file.set(k, v),
                    None => file.remove(k),
                }
            }
            if let Err(e) = file.save_guarded(&write_path, crate::ini::game_running(&self.game)) {
                self.notice = format!("the settings were not written: {e}");
                cx.notify();
                return;
            }
        }
        // Drop any leftover HOS_VSYNC_HZ once fps_limit is written to afterglow_options.ini.
        if outcome.ini.iter().any(|c| c.key == "fps_limit") {
            let _ = crate::envfile::forget(&self.backend.layout, "HOS_VSYNC_HZ");
            std::env::remove_var("HOS_VSYNC_HZ");
        }
        // A stale HOS_PAD_SPLIT would override menu_ab_swap: drop it once menu_ab_swap is saved.
        if outcome.ini.iter().any(|c| c.key == "menu_ab_swap") {
            let _ = crate::envfile::forget(&self.backend.layout, "HOS_PAD_SPLIT");
            std::env::remove_var("HOS_PAD_SPLIT");
        }
        // The launcher's own files: Bot Match, the online package, the switches.
        let launcher = &outcome.launcher;
        let launcher_count = usize::from(launcher.bot_match.is_some())
            + usize::from(launcher.online.is_some())
            + usize::from(launcher.local_server.is_some())
            + usize::from(launcher.launch_args.is_some())
            + launcher.knobs.len();
        if let Err(e) = self.backend.save_launcher(launcher) {
            self.notice = format!("the settings were not saved: {e}");
            cx.notify();
            return;
        }
        let mut written: Vec<String> = outcome
            .ini
            .iter()
            .map(|c| if c.remove { format!("{} removed", c.key) } else { format!("{} = {}", c.key, c.value) })
            .collect();
        for (k, v) in &outcome.bindings {
            written.push(format!("{k} = {v}"));
        }
        for (k, v) in &outcome.direct {
            written.push(format!("{k} {}", if v.is_some() { "set" } else { "removed" }));
        }
        let also = match launcher_count {
            0 => String::new(),
            n => format!(", and {n} launcher setting(s)"),
        };
        self.model = model;
        self.notice = if written.is_empty() {
            format!("Saved: {}{}", write_path.display(), also)
        } else {
            format!("Saved {} key(s) to {}: {}{}", written.len(), write_path.display(), written.join(", "), also)
        };
        // What a start reads changed: the window re-reads its own copy.
        if launcher_count > 0 {
            let _ = self.tx.send(Event::OptionsSaved);
        }
        self.sync_controls(window, cx, true);
        self.sync_launch_args_input(window, cx);
        self.sync_door_input(window, cx);
        cx.notify();
    }

    fn reset(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.model.running {
            self.notice = SaveError::GameRunning.to_string();
            cx.notify();
            return;
        }
        self.model.reset();
        self.sync_controls(window, cx, true);
        self.sync_launch_args_input(window, cx);
        self.sync_door_input(window, cx);
        self.forget_check();
        self.notice = "Reset to the values the game starts with.".to_string();
        cx.notify();
    }

    fn header(&self, cx: &Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let mut right = gpui_component::h_flex().gap_2().items_center();
        if self.model.running {
            right = right.child(
                Tag::warning().child("the game is running: close it to change the settings"),
            );
        }
        if self.model.is_dirty() {
            right = right.child(Tag::info().child(format!("{} unsaved", self.model.dirty_rows().len())));
        }
        theme::header_band()
            .child(
                gpui_component::h_flex()
                    .justify_between()
                    .items_center()
                    .child(
                        gpui_component::h_flex()
                            .gap_2()
                            .items_center()
                            .child(theme::sigil(px(28.)))
                            .child(
                                v_flex()
                                    .gap_1()
                                    .child(theme::title("Settings"))
                                    .child(
                                        div()
                                            .text_xs()
                                            .text_color(muted)
                                            .child("The game's Insert / F1 menu. Saving writes config/afterglow_options.ini."),
                                    ),
                            ),
                    )
                    .child(right),
            )
            .into_any_element()
    }

    fn row_control(&self, row: &'static OptionsRow, cx: &mut Context<Self>) -> AnyElement {
        let value = self.model.value(row.name).unwrap_or(row.default);
        let enabled = self.model.enabled(row) && !self.model.running;
        let key = if row.key.is_empty() { row.name } else { row.key };
        let id = |suffix: &str| ElementId::Name(format!("{suffix}-{key}").into());
        match row.kind {
            RowKind::Page => Button::new(id("page"))
                .label("Open the Controls page")
                .small()
                .disabled(self.model.running)
                .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                    this.open_controls_page(window, cx);
                }))
                .into_any_element(),
            RowKind::Percent | RowKind::Scale => {
                let text = self.model.text(row);
                // Keep 10px side padding inside the fixed width so the 100% thumb never touches the card border.
                let mut el = v_flex()
                    .w(px(200.))
                    .px(px(10.))
                    .gap_1()
                    .child(div().w_full().text_xs().text_right().child(text));
                if let Some((_, state)) = self.sliders.iter().find(|(name, _)| *name == row.name) {
                    el = el.child(Slider::new(state).disabled(!enabled));
                }
                el.into_any_element()
            }
            // Off/On rows are the menu's booleans: a switch, as the row draws.
            _ if is_switch(row) => Switch::new(id("switch"))
                .checked(value != 0)
                .disabled(!enabled)
                .on_change(cx.listener(move |this, checked: &bool, window, cx| {
                    if this.model.set(row.name, i32::from(*checked)) {
                        this.sync_controls(window, cx, true);
                    }
                    cx.notify();
                }))
                .into_any_element(),
            RowKind::Fps => {
                let view = cx.entity().downgrade();
                let chevron = Button::new("fps-presets")
                    .ghost()
                    .xsmall()
                    .icon(Icon::default().data(CHEVRON_DOWN_SVG))
                    .disabled(!enabled);
                let suffix = if enabled {
                    chevron
                        .dropdown_menu_with_anchor(Anchor::TopRight, move |mut menu, _window, cx| {
                            let Some(entity) = view.upgrade() else {
                                return menu;
                            };
                            let text = entity.read(cx).fps_input.read(cx).value().to_string();
                            let (cur, items) = {
                                let this = entity.read(cx);
                                let cur = match parse_fps(&text) {
                                    FpsTyped::Off => 0,
                                    FpsTyped::Hz(n) => n,
                                    FpsTyped::OutOfRange(n) => clamp_fps_hz(n),
                                    FpsTyped::Invalid => this.model.value("FPS limit").unwrap_or(60),
                                };
                                let mut extra = this.fps_customs.clone();
                                if cur > 0 && !extra.contains(&cur) {
                                    extra.push(cur);
                                }
                                (cur, fps_items(&extra))
                            };
                            menu = menu.min_w(px(128.)).max_h(px(220.)).scrollable(true);
                            for item in items {
                                let target = view.clone();
                                let hz = item.value;
                                let mut entry = PopupMenuItem::new(item.label).checked(hz == cur);
                                if hz == cur {
                                    entry = entry.icon(Icon::default().data(CHECK_SVG));
                                }
                                menu = menu.item(
                                    entry.on_click(move |_ev, window, cx| {
                                            if let Some(entity) = target.upgrade() {
                                                entity.update(cx, |this, cx| {
                                                    this.pick_fps(hz, window, cx);
                                                });
                                            }
                                        }),
                                );
                            }
                            menu
                        })
                        .into_any_element()
                } else {
                    chevron.into_any_element()
                };
                Input::new(&self.fps_input)
                    .small()
                    .w(px(128.))
                    .disabled(!enabled)
                    .suffix(suffix)
                    .into_any_element()
            }
            // Every other list row is a dropdown: the value by name, not a step.
            _ => {
                let mut el = gpui_component::h_flex().gap_2().items_center();
                if let Some((_, state, width)) = self.selects.iter().find(|(name, _, _)| *name == row.name) {
                    el = el.child(Select::new(state).small().w((*width).min(px(280.))).menu_width((*width).min(px(440.))).disabled(!enabled));
                }
                el.into_any_element()
            }
        }
    }

    fn rows(&mut self, cx: &mut Context<Self>) -> AnyElement {
        match self.model.tab {
            OptionsTab::Online => return self.online_rows(cx),
            OptionsTab::Advanced => return self.advanced_rows(cx),
            OptionsTab::Controls if self.controls_page => return self.controls_rows(cx),
            _ => {}
        }
        let mut rows: Vec<AnyElement> = Vec::new();
        if self.model.tab == OptionsTab::Controls {
            rows.push(self.setting_row(
                cx,
                "test-controller",
                "Test controller",
                "Opens a live window showing connected controllers, stick axes, and key bindings.",
                1.0,
                Button::new("test-controller")
                    .label("Test my controller")
                    .small()
                    .on_click(cx.listener(|this, _: &ClickEvent, _window, _cx| {
                        let _ = this.tx.send(Event::OpenPads);
                    }))
                    .into_any_element(),
            ));
            rows.push(Separator::horizontal().into_any_element());
        }
        for (index, row) in OPTIONS_ROWS.iter().enumerate() {
            if row.tab != self.model.tab || !row_available(row) {
                continue;
            }
            let dim = if self.model.enabled(row) { 1.0 } else { 0.45 };
            let control = self.row_control(row, cx);
            rows.push(self.setting_row(cx, &index.to_string(), row.name, row.help, dim, control));
            rows.push(Separator::horizontal().into_any_element());
        }
        v_flex().w_full().min_w(px(0.)).children(rows).into_any_element()
    }

    /// One settings row: its name and help on the left, its control on the right.
    /// `dim` greys a row whose control cannot be used yet.
    pub(super) fn setting_row(
        &self,
        cx: &Context<Self>,
        id: &str,
        name: impl Into<SharedString>,
        help: impl Into<SharedString>,
        dim: f32,
        control: AnyElement,
    ) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        gpui_component::h_flex()
            .id(ElementId::Name(format!("row-{id}").into()))
            .w_full()
            .min_w(px(0.))
            .gap_3()
            .items_center()
            .py_2()
            .opacity(dim)
            .child(
                v_flex()
                    .flex_1()
                    .min_w(px(0.))
                    .gap_1()
                    .child(div().text_sm().font_weight(FontWeight::MEDIUM).child(name.into()))
                    .child(div().text_xs().text_color(muted).child(help.into())),
            )
            .child(div().flex_shrink_0().child(control))
            .into_any_element()
    }

    /// A heading inside a tab, with the line under it that says what the group is.
    pub(super) fn heading(&self, cx: &Context<Self>, title: &str, note: String) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        v_flex()
            .w_full()
            .min_w(px(0.))
            .gap_1()
            .pt_2()
            .pb_1()
            .child(div().text_sm().font_weight(FontWeight::SEMIBOLD).child(title.to_string()))
            .child(div().text_xs().text_color(muted).child(note))
            .into_any_element()
    }

    fn controls_header(&self, cx: &mut Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let disabled = self.model.running;
        v_flex()
            .w_full()
            .px_2()
            .child(
                gpui_component::h_flex()
                    .w_full()
                    .gap_3()
                    .items_center()
                    .py_2()
                    .child(
                        Button::new("controls-back")
                            .label("Back")
                            .small()
                            .on_click(cx.listener(|this, _: &ClickEvent, _window, cx| {
                                this.controls_page = false;
                                this.rows_scroll.set_offset(point(px(0.), px(0.)));
                                cx.notify();
                            })),
                    )
                    .child(
                        v_flex()
                            .flex_1()
                            .min_w(px(0.))
                            .gap_1()
                            .child(div().text_sm().font_weight(FontWeight::SEMIBOLD).child("Controls"))
                            .child(
                                div()
                                    .text_xs()
                                    .text_color(muted)
                                    .child("What each Switch control reads: a controller input and up to two keys or mouse buttons."),
                            ),
                    )
                    .child(
                        Button::new("controls-reset")
                            .label("Reset to defaults")
                            .small()
                            .disabled(disabled)
                            .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                                if this.model.reset_controls() {
                                    this.sync_controls(window, cx, true);
                                    this.notice = "Controls reset to defaults (not saved yet).".to_string();
                                }
                                cx.notify();
                            })),
                    ),
            )
            .child(
                gpui_component::h_flex()
                    .w_full()
                    .gap_2()
                    .py_1()
                    .text_xs()
                    .text_color(muted)
                    .child(div().flex_1().min_w(px(0.)).child("Control"))
                    .child(div().w(px(150.)).flex_shrink_0().child("Controller"))
                    .child(div().w(px(120.)).flex_shrink_0().child("Primary key"))
                    .child(div().w(px(120.)).flex_shrink_0().child("Secondary key")),
            )
            .child(Separator::horizontal())
            .into_any_element()
    }

    fn controls_rows(&self, cx: &mut Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let disabled = self.model.running;
        let mut rows: Vec<AnyElement> = Vec::new();
        let dim = if disabled { 0.45 } else { 1.0 };
        for (i, row) in CONTROL_ROWS.iter().enumerate() {
            let Some((pad_sel, key_sels)) = self.control_selects.get(i) else { continue };
            let pad_cell: AnyElement = match pad_sel {
                Some(state) => Select::new(state)
                    .small()
                    .w_full()
                    .menu_width(px(190.))
                    .disabled(disabled)
                    .into_any_element(),
                None => div().w_full().px_2().text_xs().text_color(muted).child("-").into_any_element(),
            };
            // Select's root sets size_full(); fixed-width flex_shrink_0 wrappers keep columns aligned.
            rows.push(
                gpui_component::h_flex()
                    .id(ElementId::Name(format!("ctrl-row-{i}").into()))
                    .w_full()
                    .gap_2()
                    .items_center()
                    .py_1()
                    .opacity(dim)
                    .child(div().flex_1().min_w(px(0.)).text_sm().child(row.name))
                    .child(div().w(px(150.)).flex_shrink_0().child(pad_cell))
                    .child(
                        div()
                            .w(px(120.))
                            .flex_shrink_0()
                            .child(Select::new(&key_sels[0]).small().w_full().menu_width(px(150.)).disabled(disabled)),
                    )
                    .child(
                        div()
                            .w(px(120.))
                            .flex_shrink_0()
                            .child(Select::new(&key_sels[1]).small().w_full().menu_width(px(150.)).disabled(disabled)),
                    )
                    .into_any_element(),
            );
            rows.push(Separator::horizontal().into_any_element());
        }
        v_flex().w_full().min_w(px(0.)).children(rows).into_any_element()
    }

    /// The Online tab: Bot Match's switch, the package the game signs in with,
    /// and whether a start uses it. Saved with the rest: on Save, not at once.
    fn online_rows(&mut self, cx: &mut Context<Self>) -> AnyElement {
        let running = self.model.running;
        let mut rows: Vec<AnyElement> = Vec::new();
        self.home_rows(&mut rows, cx);
        if self.home.on_a_page() {
            return v_flex().w_full().min_w(px(0.)).children(rows).into_any_element();
        }

        let bot_match = Switch::new(ElementId::Name("switch-bot-match".into()))
            .checked(self.model.bot_match())
            .disabled(running)
            .on_change(cx.listener(|this, checked: &bool, window, cx| {
                if this.model.set_bot_match(*checked) {
                    this.sync_controls(window, cx, true);
                }
                cx.notify();
            }));
        rows.push(self.setting_row(
            cx,
            "bot-match",
            "Bot Match",
            "Asks the game to match you with bots. Off: the game looks for a human match instead.",
            1.0,
            bot_match.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());
        self.other_ways_row(&mut rows, cx);
        if self.home.other_ways {
            self.other_ways_rows(&mut rows, cx);
        }
        v_flex().w_full().min_w(px(0.)).children(rows).into_any_element()
    }

    /// The ways online besides our multiplayer: a tester package, the server built in, and a server of one's own.
    fn other_ways_rows(&mut self, rows: &mut Vec<AnyElement>, cx: &mut Context<Self>) {
        let muted = cx.theme().muted_foreground;
        let running = self.model.running;
        let package = self.model.online_package().cloned();
        let mut picker = gpui_component::h_flex().gap_2().items_center();
        picker = picker.child(div().text_xs().text_color(muted).child(match &package {
            Some(path) => path.display().to_string(),
            None => "No package picked.".to_string(),
        }));
        if package.as_ref().is_some_and(|path| !path.is_dir()) {
            picker = picker.child(Tag::warning().child("that folder is not there"));
        }
        picker = picker.child(
            Button::new("pick-online-package")
                .label(if package.is_some() { "Change" } else { "Choose" })
                .small()
                .disabled(running)
                .on_click(cx.listener(|this, _: &ClickEvent, window, cx| this.pick_package(window, cx))),
        );
        if package.is_some() {
            picker = picker.child(
                Button::new("clear-online-package")
                    .label("Clear")
                    .ghost()
                    .small()
                    .disabled(running)
                    .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                        this.model.set_online_package(None);
                        this.model.set_online_use(false);
                        this.sync_controls(window, cx, true);
                        cx.notify();
                    })),
            );
        }
        rows.push(self.setting_row(
            cx,
            "online-package",
            "Online package",
            format!("The folder whose online tool a start signs in with (AG_ONLINE_PACKAGE, kept in {}).", self.env_file.display()),
            1.0,
            picker.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());

        let use_it = Switch::new(ElementId::Name("switch-online-use".into()))
            .checked(self.model.online_use())
            .disabled(running || package.is_none())
            .on_change(cx.listener(|this, checked: &bool, window, cx| {
                if this.model.set_online_use(*checked) {
                    this.sync_controls(window, cx, true);
                }
                cx.notify();
            }));
        rows.push(self.setting_row(
            cx,
            "online-use",
            "Sign in with the package",
            "AG_ONLINE=package: the next start signs in with the picked package. Off: it starts offline.",
            if package.is_none() { 0.45 } else { 1.0 },
            use_it.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());

        let local_srv = Switch::new(ElementId::Name("switch-local-server".into()))
            .checked(self.model.local_server())
            .disabled(running)
            .on_change(cx.listener(|this, checked: &bool, window, cx| {
                if this.model.set_local_server(*checked) {
                    this.sync_controls(window, cx, true);
                }
                cx.notify();
            }));
        rows.push(self.setting_row(
            cx,
            "local-server",
            "Built-in offline server",
            "Starts a loopback responder on 127.0.0.1 for offline title-screen checks (ignored when an online package or external server is active). Off writes HOS_LOCAL_SERVER=0 to config/launcher_env.txt.",
            1.0,
            local_srv.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());
        self.direct_rows(cx, rows);
    }

    /// Direct online: the server the game signs in to by itself, its files, and the check of them.
    fn direct_rows(&mut self, cx: &mut Context<Self>, rows: &mut Vec<AnyElement>) {
        let muted = cx.theme().muted_foreground;
        let running = self.model.running;
        let direct = self.model.direct().clone();
        let on = Switch::new(ElementId::Name("switch-direct-online".into()))
            .checked(direct.on)
            .disabled(running)
            .on_change(cx.listener(|this, checked: &bool, _window, cx| {
                this.model.set_direct_on(*checked);
                cx.notify();
            }));
        rows.push(self.setting_row(
            cx,
            "direct-online",
            "Direct online",
            "On: the next start signs in to the server below, without an online package. Ignored while \"Sign in with the package\" is on.",
            1.0,
            on.into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());
        for (i, (key, name, help)) in DIRECT_ROWS.into_iter().enumerate() {
            let control = if i == 0 {
                Input::new(&self.door_input).small().w(px(260.)).disabled(running).into_any_element()
            } else {
                let path = std::path::Path::new(&direct.texts[i]);
                let set = !direct.texts[i].is_empty();
                let mut picker = gpui_component::h_flex().gap_2().items_center().child(
                    div().max_w(px(220.)).truncate().text_xs().text_color(muted).child(if set {
                        path.file_name().unwrap_or(path.as_os_str()).to_string_lossy().into_owned()
                    } else {
                        "Not set".to_string()
                    }),
                );
                // (the game runs in its own folder: a relative path starts there)
                if set && !self.game.join(path).is_file() {
                    picker = picker.child(Tag::warning().child("that file is not there"));
                }
                picker = picker.child(
                    Button::new(ElementId::Name(format!("pick-{key}").into()))
                        .label(if set { "Change" } else { "Choose" })
                        .small()
                        .disabled(running)
                        .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| this.pick_direct_file(i, window, cx))),
                );
                if set {
                    picker = picker.child(
                        Button::new(ElementId::Name(format!("clear-{key}").into()))
                            .label("Clear")
                            .ghost()
                            .small()
                            .disabled(running)
                            .on_click(cx.listener(move |this, _: &ClickEvent, _window, cx| this.set_direct_text(i, "", cx))),
                    );
                }
                picker.into_any_element()
            };
            rows.push(self.setting_row(cx, key, name, help, 1.0, control));
            rows.push(Separator::horizontal().into_any_element());
        }
        let busy = self.check_task.is_some();
        let (tag, text) = match &self.check {
            _ if busy => (Some(Tag::info().child("Checking...")), "Connecting to the server.".to_string()),
            Some(Ok(msg)) => (Some(Tag::success().child("Connected")), msg.clone()),
            Some(Err(msg)) => (Some(Tag::danger().child("Failed")), msg.clone()),
            None => (None, "Connects once with the settings above, saved or not, and says whether a server for this game answers and takes them.".to_string()),
        };
        let check = gpui_component::h_flex().gap_2().items_center().children(tag).child(
            Button::new("check-server")
                .label("Check")
                .small()
                .disabled(running || busy)
                .on_click(cx.listener(|this, _: &ClickEvent, window, cx| this.check_server(window, cx))),
        );
        rows.push(self.setting_row(cx, "check-server", "Check server", text, 1.0, check.into_any_element()));
    }

    fn read_tune(backend: &LiveBackend) -> TuneRow {
        let busy = backend.busy.load(std::sync::atomic::Ordering::Relaxed)
            || crate::ini::game_running(&backend.layout.game);
        tune_row(&crate::tune::status(&backend.layout), backend.tune_ready(), busy)
    }

    /// The tuning's status line and its three buttons; the main window runs the job.
    fn tune_rows(&self, cx: &mut Context<Self>) -> Vec<AnyElement> {
        use crate::tune::Action;
        let button = |id: &'static str, label: &'static str, on: bool, action: Action, cx: &mut Context<Self>| {
            Button::new(id).label(label).small().disabled(!on).on_click(cx.listener(
                move |this, _: &ClickEvent, _window, cx| {
                    // (no second press before the window has taken this one)
                    (this.tune.record, this.tune.apply, this.tune.reset) = (false, false, false);
                    this.notice = "The build runs in the main window: its progress is there.".to_string();
                    let _ = this.tx.send(Event::Tune(action));
                    cx.notify();
                },
            ))
        };
        let buttons = gpui_component::h_flex()
            .gap_2()
            .child(button("tune-record", "Record profile", self.tune.record, Action::Record, cx))
            .child(button("tune-apply", "Apply profile", self.tune.apply, Action::Apply, cx))
            .child(button("tune-reset", "Reset tuning", self.tune.reset, Action::Reset, cx));
        vec![
            self.heading(
                cx,
                "Tuning",
                "Builds the game again around what your own play uses most. Record profile makes a slower game that \
                 takes notes in <game>/pgo; play it for a while, close it, then Apply profile. The profile stays on this PC."
                    .to_string(),
            ),
            self.setting_row(cx, "tuning", "Status", self.tune.status.clone(), 1.0, buttons.into_any_element()),
            Separator::horizontal().into_any_element(),
        ]
    }

    /// The Advanced tab: the optional preferences, then the switches that
    /// change how the emulator runs under the game (all off by default).
    fn advanced_rows(&mut self, cx: &mut Context<Self>) -> AnyElement {
        let mut rows: Vec<AnyElement> = Vec::new();
        rows.push(self.heading(
            cx,
            "Preferences",
            format!(
                "Optional settings of the start itself. Saved into {} when set.",
                self.env_file.display()
            ),
        ));
        for knob in ADV_KNOBS.iter().filter(|k| !k.experimental && k.visible()) {
            rows.push(self.knob_row(cx, knob));
            rows.push(Separator::horizontal().into_any_element());
        }
        // A Nix store launcher cannot self-update: no update rows to show.
        if !self.model.nix_managed() {
            let auto_switch = Switch::new(ElementId::Name("switch-AG_AUTO_UPDATE".into()))
                .checked(self.model.auto_update())
                .disabled(self.model.running)
                .on_change(cx.listener(|this, checked: &bool, window, cx| {
                    if this.model.set_auto_update(*checked) {
                        this.sync_controls(window, cx, true);
                    }
                    cx.notify();
                }));
            rows.push(self.setting_row(
                cx,
                "AG_AUTO_UPDATE",
                "Check for updates on launch",
                "Off by default: when on, a start asks the release feed once. On writes AG_AUTO_UPDATE=1 to config/launcher_env.txt.",
                1.0,
                auto_switch.into_any_element(),
            ));
            rows.push(Separator::horizontal().into_any_element());
            rows.push(self.setting_row(
                cx,
                "AG_UPDATE_CHANNEL",
                "Update channel",
                "Stable takes released versions; Pre-release follows the newest pre-release build (vX.Y.Z-<sha>). A pre-release download starts on Pre-release. Saved as AG_UPDATE_CHANNEL in config/launcher_env.txt.",
                1.0,
                Select::new(&self.channel_select)
                    .small()
                    .w(px(130.))
                    .disabled(self.model.running)
                    .into_any_element(),
            ));
            rows.push(Separator::horizontal().into_any_element());
        }
        rows.push(self.setting_row(
            cx,
            "AG_LAUNCH_ARGS",
            "Launch arguments",
            launch_args_examples(std::env::consts::OS).1,
            1.0,
            Input::new(&self.launch_args_input)
                .small()
                .w(px(260.))
                .disabled(self.model.running)
                .into_any_element(),
        ));
        rows.push(Separator::horizontal().into_any_element());
        rows.extend(self.tune_rows(cx));
        rows.push(self.heading(
            cx,
            "Experimental",
            "Off by default and not finished: each one changes how the emulator runs, and some can break a run. Try one at a time; the launcher's log shows what a start read.".to_string(),
        ));
        for knob in ADV_KNOBS.iter().filter(|k| k.experimental && k.visible()) {
            rows.push(self.knob_row(cx, knob));
            rows.push(Separator::horizontal().into_any_element());
        }
        v_flex().w_full().min_w(px(0.)).children(rows).into_any_element()
    }

    /// One Advanced switch, with the line it writes under its help.
    fn knob_row(&mut self, cx: &mut Context<Self>, knob: &'static AdvKnob) -> AnyElement {
        let switch = Switch::new(ElementId::Name(format!("switch-{}", knob.key).into()))
            .checked(self.model.knob(knob.key))
            .disabled(self.model.running)
            .on_change(cx.listener(move |this, checked: &bool, window, cx| {
                if this.model.set_knob(knob.key, *checked) {
                    if knob.key == "HOS_RENDER_MAX_H"
                        && crate::envfile::setting(&this.backend.layout, "HOS_FIX_C8").trim().is_empty()
                        && !this.model.knob_changes().iter().any(|(k, _)| *k == "HOS_FIX_C8")
                    {
                        this.model.adopt_knob("HOS_FIX_C8", *checked);
                    }
                    this.sync_controls(window, cx, true);
                }
                cx.notify();
            }));
        let help = if knob.default_on {
            format!("{} On by default; off writes {}=0 to config/launcher_env.txt.", knob.help, knob.key)
        } else {
            format!("{} On writes {}={} to config/launcher_env.txt.", knob.help, knob.key, knob.on_value)
        };
        self.setting_row(cx, knob.key, knob.name, help, 1.0, switch.into_any_element())
    }

    /// The package picker: the folder is staged here and written on Save.
    fn pick_package(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let rx = cx.prompt_for_paths(PathPromptOptions {
            files: false,
            directories: true,
            multiple: false,
            prompt: Some("Choose the folder of your online package".into()),
        });
        cx.spawn_in(window, async move |this, cx| {
            if let Ok(Ok(Some(paths))) = rx.await {
                if let Some(path) = paths.into_iter().next() {
                    let _ = this.update_in(cx, |view, window, cx| {
                        if view.model.set_online_package(Some(path)) {
                            view.model.set_online_use(true);
                            view.sync_controls(window, cx, true);
                        }
                        cx.notify();
                    });
                }
            }
        })
        .detach();
    }

    /// A file picker for one of `DIRECT_ROWS`.
    fn pick_direct_file(&mut self, i: usize, window: &mut Window, cx: &mut Context<Self>) {
        let rx = cx.prompt_for_paths(PathPromptOptions {
            files: true,
            directories: false,
            multiple: false,
            prompt: Some(format!("Choose the {}", DIRECT_ROWS[i].1).into()),
        });
        cx.spawn_in(window, async move |this, cx| {
            if let Ok(Ok(Some(paths))) = rx.await {
                if let Some(path) = paths.into_iter().next() {
                    let _ = this.update_in(cx, |view, _window, cx| match path.to_str() {
                        Some(text) => view.set_direct_text(i, text, cx),
                        None => {
                            view.notice = "The game cannot read that file's name.".to_string();
                            cx.notify();
                        }
                    });
                }
            }
        })
        .detach();
    }

    fn footer(&self, cx: &mut Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        gpui_component::h_flex()
            .gap_2()
            .items_center()
            .child(
                Button::new("save")
                    .label("Save")
                    .primary()
                    .disabled(self.model.running || !self.model.is_dirty())
                    .on_click(cx.listener(|this, _: &ClickEvent, window, cx| this.save(window, cx))),
            )
            .child(
                Button::new("reset")
                    .label("Reset")
                    .disabled(self.model.running)
                    .on_click(cx.listener(|this, _: &ClickEvent, window, cx| this.reset(window, cx))),
            )
            .child(div().flex_1().text_xs().text_color(muted).child(self.notice.clone()))
            .child(
                Button::new("close")
                    .label("Close")
                    .ghost()
                    .on_click(cx.listener(|_this, _: &ClickEvent, window, _cx| window.remove_window())),
            )
            .into_any_element()
    }
}

/// The dropdown position of a row's current value.
pub fn select_position(row: &OptionsRow, model: &OptionsModel, items: &[ChoiceItem]) -> Option<usize> {
    let value = if row.kind == RowKind::Display {
        0
    } else {
        model.value(row.name).unwrap_or(row.default)
    };
    items.iter().position(|i| i.value == value).or(Some(0))
}

/// The editable FPS dropdown's text for the model.
pub fn fps_text(model: &OptionsModel) -> String {
    fps_label(model.value("FPS limit").unwrap_or(60))
}

impl Render for OptionsView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let border = cx.theme().border;
        theme::page()
            .p_5()
            .gap_3()
            .text_sm()
            .child(self.header(cx))
            .child(
                v_flex()
                    .flex_1()
                    .min_h(px(80.))
                    .overflow_hidden()
                    .border_1()
                    .border_color(border)
                    .rounded(cx.theme().radius)
                    .bg(rgba(theme::SURFACE))
                    .child(
                        TabBar::new("options-tabs")
                            .w_full()
                            .selected_index(self.model.tab.index())
                            .children(OptionsTab::ALL.iter().map(|t| Tab::new().label(t.title())))
                            .on_click(cx.listener(|this, index: &usize, _window, cx| {
                                this.controls_page = false;
                                this.rows_scroll.set_offset(point(px(0.), px(0.)));
                                this.model.tab = OptionsTab::ALL[(*index).min(OptionsTab::ALL.len() - 1)];
                                cx.notify();
                            })),
                    )
                    .when(self.model.tab == OptionsTab::Controls && self.controls_page, |panel| {
                        panel.child(self.controls_header(cx))
                    })
                    .child(
                        div()
                            .flex_1()
                            .min_h(px(0.))
                            .overflow_hidden()
                            .child(
                                v_flex()
                                    .id("options-rows")
                                    .size_full()
                                    .overflow_y_scroll()
                                    .track_scroll(&self.rows_scroll)
                                    .vertical_scrollbar(&self.rows_scroll)
                                    .p_2()
                                    .child(self.rows(cx)),
                            ),
                    ),
            )
            .child(self.footer(cx))
    }
}

#[cfg(test)]
mod tests {
    use super::{binding_pos, dropdown_items, dropdown_width, fps_items, fps_label, fps_text, gpu_items, key_choice_items, launch_args_examples, pad_choice_items, parse_fps, update_channel_index, update_channel_items, ChoiceItem, FpsTyped};
    use super::super::state::{OptionsModel, OptionsRow, RowKind, OPTIONS_ROWS};

    fn row(name: &str) -> &'static OptionsRow {
        OPTIONS_ROWS.iter().find(|r| r.name == name).expect("row")
    }

    fn values(items: &[ChoiceItem]) -> Vec<i32> {
        items.iter().map(|i| i.value).collect()
    }

    #[test]
    fn update_channel_labels_are_stable_and_prerelease_and_round_trip_by_value() {
        use crate::updater::Channel;
        let items = update_channel_items();
        assert_eq!(values(&items), vec![0, 1]);
        assert_eq!(items[0].label.as_ref(), "Stable");
        assert_eq!(items[1].label.as_ref(), "Pre-release");
        // the select's value (not its label) maps to the Channel, and the saved spelling stays stable/prerelease
        for (i, ch) in [Channel::Stable, Channel::Prerelease].into_iter().enumerate() {
            assert_eq!(update_channel_index(ch), i);
            assert_eq!(items[update_channel_index(ch)].value, i as i32);
            assert_eq!(Channel::parse(ch.as_str()), ch);
            assert_eq!((items[i].value == 1).then_some(Channel::Prerelease).unwrap_or(Channel::Stable), ch);
        }
        assert_eq!(Channel::Stable.as_str(), "stable");
        assert_eq!(Channel::Prerelease.as_str(), "prerelease");
    }

    #[test]
    fn the_frame_generation_dropdown_skips_the_empty_one_x_step() {
        let items = dropdown_items(row("Frame generation"));
        assert_eq!(values(&items), vec![0, 2, 3, 4, 5, 6, 7, 8]);
        assert_eq!(items[0].label.as_ref(), "Off");
        assert_eq!(items[1].label.as_ref(), "2x");
        assert!(!values(&items).contains(&1));
    }

    #[test]
    fn the_ultrawide_dropdown_has_all_four_of_its_steps() {
        let items = dropdown_items(row("Ultrawide"));
        assert_eq!(values(&items), vec![-1, 0, 1, 2]);
        assert_eq!(items[0].label.as_ref(), "Auto");
        assert_eq!(items[1].label.as_ref(), "Off (16:9, restart)");
        assert_eq!(items[3].label.as_ref(), "16:9 UI (restart)");
    }

    #[test]
    fn the_gpu_dropdown_is_auto_then_the_devices() {
        let items = dropdown_items(row("GPU device"));
        assert_eq!(values(&items), (0..=8).collect::<Vec<i32>>());
        assert_eq!(items[0].label.as_ref(), "Auto");
        assert_eq!(items[1].label.as_ref(), "0: Device 0");
        assert_eq!(items[8].label.as_ref(), "7: Device 7");
        let live = gpu_items(Some(&["AMD Radeon RX 6900 XT".to_string()]));
        assert_eq!(values(&live), vec![0, 1]);
        assert_eq!(live[1].label.as_ref(), "0: AMD Radeon RX 6900 XT");
        let empty = gpu_items(Some(&[]));
        assert_eq!(values(&empty), vec![0]);
    }

    #[test]
    fn the_rows_that_are_not_dropdowns_have_no_entries() {
        let percent = OPTIONS_ROWS.iter().find(|r| matches!(r.kind, RowKind::Percent)).expect("a Percent row");
        let scale = OPTIONS_ROWS.iter().find(|r| matches!(r.kind, RowKind::Scale)).expect("a Scale row");
        let page = OPTIONS_ROWS.iter().find(|r| matches!(r.kind, RowKind::Page)).expect("the Page row");
        assert!(dropdown_items(percent).is_empty());
        assert!(dropdown_items(scale).is_empty());
        assert!(dropdown_items(page).is_empty());
        let display = OPTIONS_ROWS.iter().find(|r| matches!(r.kind, RowKind::Display)).expect("a Display row");
        assert_eq!(values(&dropdown_items(display)), vec![0]);
    }

    #[test]
    fn the_fps_dropdown_lists_presets_and_sorted_custom_rates() {
        let base = fps_items(&[]);
        assert_eq!(values(&base), vec![0, 30, 60, 90, 120, 144, 165, 240]);
        assert_eq!(base[0].label.as_ref(), "Off");
        assert_eq!(base[2].label.as_ref(), "60");
        assert_eq!(base[7].label.as_ref(), "240");

        let custom = fps_items(&[110, 75, 60]);
        assert_eq!(values(&custom), vec![0, 30, 60, 75, 90, 110, 120, 144, 165, 240]);
        assert_eq!(fps_label(0), "Off");
        assert_eq!(fps_label(75), "75");

        let mut model = OptionsModel::new();
        assert_eq!(fps_text(&model), "60");
        model.set("FPS limit", 75);
        assert_eq!(fps_text(&model), "75");
        model.set("FPS limit", 0);
        assert_eq!(fps_text(&model), "Off");
    }

    #[test]
    fn a_typed_rate_is_not_clamped_while_it_is_typed() {
        // `7` may still become `75`: wait until commit before clamping.
        assert_eq!(parse_fps("7"), FpsTyped::OutOfRange(7));
        assert_eq!(parse_fps("75"), FpsTyped::Hz(75));
        assert_eq!(parse_fps("500"), FpsTyped::Hz(500));
        assert_eq!(parse_fps("501"), FpsTyped::OutOfRange(501));
        assert_eq!(parse_fps("abc"), FpsTyped::Invalid);
        assert_eq!(parse_fps(""), FpsTyped::Invalid);
        assert_eq!(parse_fps("0"), FpsTyped::Off);
        assert_eq!(parse_fps(" off "), FpsTyped::Off);
        assert_eq!(parse_fps(" 120 "), FpsTyped::Hz(120));
        assert_eq!(parse_fps("60"), FpsTyped::Hz(60));
    }

    #[test]
    fn the_dropdown_width_scales_with_the_longest_entry() {
        let preset = dropdown_width(&dropdown_items(row("Quality preset")));
        let mode = dropdown_width(&dropdown_items(row("Window mode")));
        let fps = dropdown_width(&fps_items(&[]));
        assert!(preset >= gpui::px(180.0), "{preset:?}");
        assert!(mode > preset && mode >= gpui::px(240.0), "{mode:?}");
        assert!(fps >= gpui::px(116.0) && fps < preset, "{fps:?}");
    }

    #[test]
    fn controls_dropdown_items_cover_pad_inputs_and_custom_vk() {
        let pads = pad_choice_items();
        assert_eq!(pads.len(), 14);
        assert_eq!(pads[0].value, -1);
        assert_eq!(pads[0].label.as_ref(), "None");
        assert_eq!(pads[1].value, 4);
        assert_eq!(pads[13].value, 16);
        assert_eq!(pads[13].label.as_ref(), "R2 / RT");

        let standard = key_choice_items(69);
        assert_eq!(standard[0].value, 0);
        assert!(binding_pos(&standard, 69).is_some());

        // A custom VK not in bindable_keys() (e.g. Esc=27) stays selectable.
        let custom = key_choice_items(27);
        assert_eq!(binding_pos(&custom, 27), Some(custom.len() - 1));
    }

    #[test]
    fn launch_args_examples_differ_per_os() {
        let linux = launch_args_examples("linux");
        let macos = launch_args_examples("macos");
        let win = launch_args_examples("windows");
        assert_ne!(linux, macos);
        assert_ne!(linux, win);
        assert_ne!(macos, win);
        assert!(linux.1.contains("gamemoderun") && macos.1.contains("MTL_HUD_ENABLED=1") && win.1.contains("wrapper.exe"));
        for (_, help) in [linux, macos, win] {
            assert!(help.contains("AG_LAUNCH_ARGS"));
        }
    }
}
