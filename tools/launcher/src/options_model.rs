//! The F1 options model: the rows of the in-game Insert menu, the
//! `afterglow_options.ini` keys they own, and the bindings it preserves.
//!
//! This module is deliberately free of UI and host dependencies.  An
//! [`IniStore`] is the only thing a caller has to provide; [`VecIni`] is a
//! small ordered store used by the tests, and L7's `ini.rs` can implement the
//! same three methods around its file editor.

use std::collections::{BTreeMap, BTreeSet};
use std::fmt;

pub const OPTIONS_VERSION: u32 = 7;
pub static FPS_PRESETS: [i32; 8] = [0, 30, 60, 90, 120, 144, 165, 240];

pub fn clamp_fps_hz(v: i32) -> i32 {
    if v <= 0 { 0 } else { v.clamp(10, 500) }
}
/// `vk_menu.cpp` keeps a key in `char k[32]`, so 31 bytes plus NUL.
pub const INI_KEY_MAX: usize = 31;
pub const PAD_BUTTON_COUNT: usize = 16;
pub const PAD_INPUT_COUNT: usize = 17;
pub const KEY_BUTTON_COUNT: usize = 24;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Tab {
    Graphics,
    Gameplay,
    Controls,
}

impl Tab {
    pub fn label(self) -> &'static str {
        match self {
            Tab::Graphics => "Graphics",
            Tab::Gameplay => "Gameplay",
            Tab::Controls => "Controls",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RowKind {
    Enum,
    Bool,
    Int,
    Percent,
    /// A display mode string such as `1920x1080`.
    DisplayMode,
    /// The "Controls" row that opens the binding page rather than editing a key.
    PageLink,
}

#[derive(Clone, Copy, Debug)]
pub struct OptionRow {
    pub id: &'static str,
    pub tab: Tab,
    pub label: &'static str,
    pub ini_key: Option<&'static str>,
    pub kind: RowKind,
    pub default: i32,
    pub min: i32,
    pub max: i32,
    pub step: i32,
    /// Environment variable that makes a hidden row visible.  A hidden row
    /// that is already in the file is still preserved.
    pub knob: Option<&'static str>,
}

impl OptionRow {
    pub fn is_hidden(&self) -> bool {
        self.knob.is_some()
    }

    pub fn visible(&self, env: &dyn Fn(&str) -> bool) -> bool {
        if self.kind == RowKind::PageLink {
            return true;
        }
        self.knob.map_or(true, |k| env(k))
    }

    pub fn clamp(&self, value: i32) -> i32 {
        value.clamp(self.min, self.max)
    }
}

/// The 31 value rows plus the Controls page link, in menu order.
pub static MENU_ROWS: [OptionRow; 32] = [
    OptionRow { id: "quality_preset", tab: Tab::Graphics, label: "Quality preset", ini_key: Some("quality_preset"), kind: RowKind::Enum, default: 0, min: 0, max: 5, step: 1, knob: None },
    OptionRow { id: "window_mode", tab: Tab::Graphics, label: "Window mode", ini_key: Some("window_mode"), kind: RowKind::Enum, default: 0, min: 0, max: 2, step: 1, knob: None },
    OptionRow { id: "window_size", tab: Tab::Graphics, label: "Window size", ini_key: Some("window_size"), kind: RowKind::Enum, default: 0, min: 0, max: 3, step: 1, knob: None },
    OptionRow { id: "display_backend", tab: Tab::Graphics, label: "Display backend", ini_key: Some("display_backend"), kind: RowKind::Enum, default: 0, min: 0, max: 2, step: 1, knob: None },
    OptionRow { id: "gpu_device", tab: Tab::Graphics, label: "GPU device", ini_key: Some("gpu_device"), kind: RowKind::Int, default: 0, min: 0, max: 8, step: 1, knob: None },
    OptionRow { id: "frame_generation", tab: Tab::Graphics, label: "Frame generation", ini_key: Some("frame_generation"), kind: RowKind::Int, default: 0, min: 0, max: 8, step: 1, knob: None },
    OptionRow { id: "frame_pacing", tab: Tab::Graphics, label: "Frame pacing", ini_key: Some("frame_pacing"), kind: RowKind::Bool, default: 0, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "present_mode", tab: Tab::Graphics, label: "Present mode", ini_key: Some("present_mode"), kind: RowKind::Enum, default: 0, min: 0, max: 2, step: 1, knob: None },
    OptionRow { id: "fps_limit", tab: Tab::Graphics, label: "FPS limit", ini_key: Some("fps_limit"), kind: RowKind::Int, default: 60, min: 0, max: 500, step: 1, knob: Some("HOS_FPS_LIMIT_OPT") },
    OptionRow { id: "display_mode", tab: Tab::Graphics, label: "Resolution", ini_key: Some("display_mode"), kind: RowKind::DisplayMode, default: 0, min: 0, max: 0, step: 0, knob: Some("HOS_DISPLAY_MODES") },
    OptionRow { id: "reverb", tab: Tab::Graphics, label: "Reverb", ini_key: Some("reverb"), kind: RowKind::Bool, default: 1, min: 0, max: 1, step: 1, knob: Some("HOS_REVERB_OPT") },
    OptionRow { id: "render_pct", tab: Tab::Graphics, label: "Render scale", ini_key: Some("render_pct"), kind: RowKind::Percent, default: 100, min: 25, max: 100, step: 5, knob: None },
    OptionRow { id: "upscaling", tab: Tab::Graphics, label: "Upscaling", ini_key: Some("upscaling"), kind: RowKind::Enum, default: 0, min: 0, max: 2, step: 1, knob: None },
    OptionRow { id: "sharpness", tab: Tab::Graphics, label: "Sharpness", ini_key: Some("sharpness"), kind: RowKind::Percent, default: 0, min: 0, max: 100, step: 10, knob: None },
    OptionRow { id: "handheld_profile", tab: Tab::Graphics, label: "Handheld profile", ini_key: Some("handheld_profile"), kind: RowKind::Bool, default: 0, min: 0, max: 1, step: 1, knob: Some("HOS_HANDHELD_OPT") },
    OptionRow { id: "ultrawide", tab: Tab::Graphics, label: "Ultrawide", ini_key: Some("ultrawide"), kind: RowKind::Enum, default: -1, min: -1, max: 2, step: 1, knob: None },
    OptionRow { id: "robust_buffers", tab: Tab::Graphics, label: "Robust buffers", ini_key: Some("robust_buffers"), kind: RowKind::Enum, default: 0, min: 0, max: 2, step: 1, knob: None },
    OptionRow { id: "fx_vignette", tab: Tab::Graphics, label: "Vignette", ini_key: Some("fx_vignette"), kind: RowKind::Bool, default: 1, min: 0, max: 1, step: 1, knob: Some("HOS_GPARAM_FX") },
    OptionRow { id: "fx_ca", tab: Tab::Graphics, label: "Chromatic aberration", ini_key: Some("fx_ca"), kind: RowKind::Bool, default: 1, min: 0, max: 1, step: 1, knob: Some("HOS_GPARAM_FX") },
    OptionRow { id: "fx_dof", tab: Tab::Graphics, label: "Depth of field", ini_key: Some("fx_dof"), kind: RowKind::Bool, default: 1, min: 0, max: 1, step: 1, knob: Some("HOS_GPARAM_FX") },
    OptionRow { id: "fx_motion_blur", tab: Tab::Graphics, label: "Motion blur", ini_key: Some("fx_motion_blur"), kind: RowKind::Bool, default: 1, min: 0, max: 1, step: 1, knob: Some("HOS_GPARAM_FX") },
    OptionRow { id: "fps_counter", tab: Tab::Gameplay, label: "FPS counter", ini_key: Some("fps_counter"), kind: RowKind::Bool, default: 0, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "game_speed", tab: Tab::Gameplay, label: "Game speed", ini_key: Some("game_speed"), kind: RowKind::Enum, default: 1, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "controller_in_background", tab: Tab::Controls, label: "Controller in background", ini_key: Some("controller_in_background"), kind: RowKind::Bool, default: 0, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "mouse_camera", tab: Tab::Controls, label: "Mouse camera", ini_key: Some("mouse_camera"), kind: RowKind::Enum, default: 0, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "mouse_sensitivity", tab: Tab::Controls, label: "Mouse sensitivity", ini_key: Some("mouse_sensitivity"), kind: RowKind::Int, default: 100, min: 10, max: 500, step: 10, knob: None },
    OptionRow { id: "invert_mouse_vertical", tab: Tab::Controls, label: "Invert mouse vertical", ini_key: Some("invert_mouse_vertical"), kind: RowKind::Bool, default: 0, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "invert_camera_x", tab: Tab::Controls, label: "Invert camera X", ini_key: Some("invert_camera_x"), kind: RowKind::Bool, default: 0, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "invert_camera_y", tab: Tab::Controls, label: "Invert camera Y", ini_key: Some("invert_camera_y"), kind: RowKind::Bool, default: 0, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "menu_ab_swap", tab: Tab::Controls, label: "A/B swap in menus", ini_key: Some("menu_ab_swap"), kind: RowKind::Bool, default: 1, min: 0, max: 1, step: 1, knob: None },
    OptionRow { id: "controller_type", tab: Tab::Controls, label: "Controller type", ini_key: Some("controller_type"), kind: RowKind::Enum, default: 0, min: 0, max: 3, step: 1, knob: None },
    OptionRow { id: "controls_page", tab: Tab::Controls, label: "Controls", ini_key: None, kind: RowKind::PageLink, default: 0, min: 0, max: 0, step: 0, knob: None },
];

/// The 16 `pad_<button>` names and their HOS_PAD_* defaults.
pub static PAD_BUTTONS: [(&str, i32); PAD_BUTTON_COUNT] = [
    ("a", 1), ("b", 0), ("x", 3), ("y", 2), ("ls", 7), ("rs", 8), ("l", 9), ("r", 10),
    ("zl", 15), ("zr", 16), ("plus", 6), ("minus", 4), ("left", 13), ("up", 11),
    ("right", 14), ("down", 12),
];

/// The 24 `key_<button>` names and their Windows virtual-key defaults.
pub static KEY_BUTTONS: [(&str, [i32; 2]); KEY_BUTTON_COUNT] = [
    ("a", [69, 0]), ("b", [16, 0]), ("x", [32, 0]), ("y", [1, 0]),
    ("ls", [17, 0]), ("rs", [67, 0]), ("l", [81, 0]), ("r", [82, 0]),
    ("zl", [90, 2]), ("zr", [88, 70]), ("plus", [9, 13]), ("minus", [77, 0]),
    ("left", [49, 0]), ("up", [50, 0]), ("right", [51, 0]), ("down", [52, 0]),
    ("move_up", [87, 0]), ("move_down", [83, 0]), ("move_left", [65, 0]), ("move_right", [68, 0]),
    ("cam_up", [38, 73]), ("cam_down", [40, 75]), ("cam_left", [37, 74]), ("cam_right", [39, 76]),
];

/// `vk_menu.cpp:ini_key()`: an explicit key wins, otherwise the label is
/// lower-cased, spaces become underscores, and the result is cut to 31 bytes.
pub fn ini_key_for(label: &str) -> String {
    let mut key = String::with_capacity(label.len());
    for ch in label.chars() {
        if key.len() >= INI_KEY_MAX { break; }
        let c = if ch == ' ' { '_' } else { ch.to_ascii_lowercase() };
        let n = c.len_utf8();
        if key.len() + n > INI_KEY_MAX { break; }
        key.push(c);
    }
    key
}

pub fn row_by_id(id: &str) -> Option<&'static OptionRow> {
    MENU_ROWS.iter().find(|r| r.id == id)
}

#[derive(Clone, Debug, PartialEq)]
pub enum Value {
    Int(i32),
    Text(String),
}

impl Value {
    pub fn as_i32(&self) -> Option<i32> {
        match self { Value::Int(v) => Some(*v), Value::Text(_) => None }
    }
    pub fn as_str(&self) -> Option<&str> {
        match self { Value::Text(v) => Some(v), Value::Int(_) => None }
    }
}

impl fmt::Display for Value {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self { Value::Int(v) => write!(f, "{v}"), Value::Text(v) => f.write_str(v) }
    }
}

/// The three operations the model needs from a file editor.  Implementations
/// must leave keys the model does not touch alone.
pub trait IniStore {
    fn get(&self, key: &str) -> Option<String>;
    fn set(&mut self, key: &str, value: &str);
    fn remove(&mut self, key: &str);
}

/// An ordered, lossless-enough store: known keys are edited in place, raw
/// lines (comments, blanks, malformed lines) survive a round trip.
#[derive(Clone, Debug, Default)]
pub struct VecIni {
    lines: Vec<IniLine>,
}

#[derive(Clone, Debug)]
enum IniLine {
    Raw(String),
    Key(String, String),
}

impl VecIni {
    pub fn new() -> Self { Self::default() }

    pub fn parse(text: &str) -> Self {
        let mut out = VecIni::new();
        for raw in text.lines() {
            let line = raw.strip_suffix('\r').unwrap_or(raw);
            match line.split_once('=') {
                Some((k, v)) if !k.is_empty() => out.lines.push(IniLine::Key(k.to_string(), v.to_string())),
                _ => out.lines.push(IniLine::Raw(line.to_string())),
            }
        }
        out
    }

    pub fn to_ini(&self) -> String {
        let mut out = String::new();
        for line in &self.lines {
            match line {
                IniLine::Raw(s) => out.push_str(s),
                IniLine::Key(k, v) => { out.push_str(k); out.push('='); out.push_str(v); }
            }
            out.push('\n');
        }
        out
    }
}

/// L7's `ini.rs` is the one editor of afterglow_options.ini; the model reads
/// and writes it through this seam (the last occurrence wins, and a write
/// collapses earlier duplicates).
impl IniStore for crate::ini::Ini {
    fn get(&self, key: &str) -> Option<String> {
        crate::ini::Ini::get(self, key).map(str::to_string)
    }

    fn set(&mut self, key: &str, value: &str) {
        crate::ini::Ini::set(self, key, value)
    }

    fn remove(&mut self, key: &str) {
        crate::ini::Ini::remove(self, key)
    }
}

impl IniStore for VecIni {
    fn get(&self, key: &str) -> Option<String> {
        // menu_init and hos_ini_option take the last occurrence.
        self.lines.iter().rev().find_map(|l| match l {
            IniLine::Key(k, v) if k == key => Some(v.clone()),
            _ => None,
        })
    }

    fn set(&mut self, key: &str, value: &str) {
        for line in self.lines.iter_mut().rev() {
            if let IniLine::Key(k, _) = line {
                if k == key {
                    *line = IniLine::Key(key.to_string(), value.to_string());
                    return;
                }
            }
        }
        self.lines.push(IniLine::Key(key.to_string(), value.to_string()));
    }

    fn remove(&mut self, key: &str) {
        self.lines.retain(|l| !matches!(l, IniLine::Key(k, _) if k == key));
    }
}

/// The preset cascade from `vk_menu.cpp:194` (`apply_preset`).  It changes
/// upscaling, sharpness, frame generation, frame pacing and game speed.  It
/// deliberately does not touch `quality_preset`; the caller sets that row.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PresetValues {
    pub upscaling: i32,
    pub sharpness: i32,
    pub frame_generation: i32,
    pub frame_pacing: i32,
    pub game_speed: i32,
}

pub fn preset_values(preset: i32) -> Option<PresetValues> {
    let (upscaling, sharpness, frame_generation) = match preset {
        1 => (2, 50, 2),
        2 => (2, 35, 2),
        3 => (1, 25, 2),
        4 => (2, 30, 2),
        5 => (2, 40, 3),
        _ => return None,
    };
    Some(PresetValues { upscaling, sharpness, frame_generation, frame_pacing: 1, game_speed: 1 })
}

#[derive(Clone, Debug)]
pub struct Options {
    values: BTreeMap<&'static str, Value>,
    present: BTreeSet<&'static str>,
    pad: BTreeMap<String, i32>,
    key: BTreeMap<String, [i32; 2]>,
    pad_present: BTreeSet<String>,
    key_present: BTreeSet<String>,
}

impl Default for Options {
    fn default() -> Self {
        let mut values = BTreeMap::new();
        for row in &MENU_ROWS {
            if row.kind != RowKind::PageLink {
                values.insert(row.id, Value::Int(row.default));
            }
        }
        let pad = PAD_BUTTONS.iter().map(|(n, v)| ((*n).to_string(), *v)).collect();
        let key = KEY_BUTTONS.iter().map(|(n, v)| ((*n).to_string(), *v)).collect();
        Options { values, present: BTreeSet::new(), pad, key, pad_present: BTreeSet::new(), key_present: BTreeSet::new() }
    }
}

impl Options {
    pub fn new() -> Self { Self::default() }

    pub fn get(&self, id: &str) -> Option<&Value> { self.values.get(id) }
    pub fn get_i32(&self, id: &str) -> Option<i32> { self.values.get(id)?.as_i32() }
    pub fn get_str(&self, id: &str) -> Option<&str> { self.values.get(id)?.as_str() }
    pub fn pad(&self, button: &str) -> Option<i32> { self.pad.get(button).copied() }
    pub fn key(&self, button: &str) -> Option<[i32; 2]> { self.key.get(button).copied() }

    /// True when the key existed in the loaded file.  A hidden row that was
    /// present is written back even when its knob is off.
    pub fn was_present(&self, key: &str) -> bool {
        self.present.contains(key) || self.pad_present.contains(key) || self.key_present.contains(key)
    }

    pub fn pad_was_present(&self, button: &str) -> bool {
        self.pad_present.contains(button)
    }

    /// Set a numeric row, clamping to its bounds and applying the two special
    /// cases the game has: frame generation never stores 1, and Ultrawide's
    /// Auto is -1 (the writer omits the key).
    pub fn set_i32(&mut self, id: &str, value: i32) -> bool {
        let Some(row) = row_by_id(id) else { return false; };
        if row.kind == RowKind::PageLink || row.kind == RowKind::DisplayMode { return false; }
        let mut v = if id == "fps_limit" { clamp_fps_hz(value) } else { row.clamp(value) };
        if id == "frame_generation" && v == 1 { v = 2; }
        self.values.insert(row.id, Value::Int(v));
        true
    }

    pub fn set_text(&mut self, id: &str, value: impl Into<String>) -> bool {
        let Some(row) = row_by_id(id) else { return false; };
        if row.kind != RowKind::DisplayMode { return false; }
        let text = value.into();
        if parse_display_mode(&text).is_none() { return false; }
        self.values.insert(row.id, Value::Text(text));
        self.present.insert(row.id);
        true
    }

    pub fn set_pad(&mut self, button: &str, value: i32) -> bool {
        if !PAD_BUTTONS.iter().any(|(n, _)| *n == button) { return false; }
        let v = if value < 0 { -1 } else { value.min((PAD_INPUT_COUNT - 1) as i32) };
        self.pad.insert(button.to_string(), v);
        self.pad_present.insert(button.to_string());
        true
    }

    pub fn set_key(&mut self, button: &str, first: i32, second: i32) -> bool {
        if !KEY_BUTTONS.iter().any(|(n, _)| *n == button) { return false; }
        let f = if (1..=255).contains(&first) { first } else { 0 };
        let s = if (1..=255).contains(&second) { second } else { 0 };
        self.key.insert(button.to_string(), [f, s]);
        self.key_present.insert(button.to_string());
        true
    }

    /// Set the Quality preset row and run the cascade.  A preset of 0 leaves
    /// the other rows alone, exactly like `apply_preset`'s default arm.
    pub fn set_quality_preset(&mut self, preset: i32) -> bool {
        let p = preset.clamp(0, 5);
        self.set_i32("quality_preset", p);
        if let Some(v) = preset_values(p) {
            self.set_i32("upscaling", v.upscaling);
            self.set_i32("sharpness", v.sharpness);
            self.set_i32("frame_generation", v.frame_generation);
            self.set_i32("frame_pacing", v.frame_pacing);
            self.set_i32("game_speed", v.game_speed);
        }
        true
    }

    /// Any manual change to another Graphics row marks the preset Custom.
    pub fn note_manual_change(&mut self, id: &str) {
        if let Some(row) = row_by_id(id) {
            if row.tab == Tab::Graphics && row.kind != RowKind::PageLink && id != "quality_preset" {
                self.set_i32("quality_preset", 0);
            }
        }
    }

    pub fn load<S: IniStore>(&mut self, store: &S) {
        *self = Options::default();
        let version = store.get("options_version").and_then(|s| atoi_prefix(&s));
        let had_keys = KEY_BUTTONS.iter().any(|(n, _)| store.get(&format!("key_{n}")).is_some());

        for row in &MENU_ROWS {
            let Some(key) = row.ini_key else { continue; };
            match row.kind {
                RowKind::PageLink => {}
                RowKind::DisplayMode => {
                    if let Some(raw) = store.get(key) {
                        self.present.insert(row.id);
                        if parse_display_mode(&raw).is_some() {
                            self.values.insert(row.id, Value::Text(raw));
                        }
                    }
                }
                _ => {
                    if let Some(raw) = store.get(key) {
                        self.present.insert(row.id);
                        let mut v = row.clamp(atoi_prefix(&raw).unwrap_or(row.default));
                        if row.id == "frame_generation" && v == 1 { v = 2; }
                        self.values.insert(row.id, Value::Int(v));
                    } else if row.id == "render_pct" {
                        // Legacy render_scale: 0/absent = 100, 1 = 80, 2 = 65.
                        if let Some(scale) = store.get("render_scale") {
                            let pct = match atoi_prefix(&scale).unwrap_or(0) { 1 => 80, 2 => 65, _ => 100 };
                            self.values.insert(row.id, Value::Int(pct));
                            self.present.insert(row.id);
                        }
                    }
                }
            }
        }

        for (name, _) in PAD_BUTTONS {
            if let Some(raw) = store.get(&format!("pad_{name}")) {
                self.pad_present.insert(name.to_string());
                let v = atoi_prefix(&raw).unwrap_or(-1);
                self.pad.insert(name.to_string(), if (0..PAD_INPUT_COUNT as i32).contains(&v) { v } else { -1 });
            }
        }
        for (name, _) in KEY_BUTTONS {
            if let Some(raw) = store.get(&format!("key_{name}")) {
                self.key_present.insert(name.to_string());
                let (a, b) = raw.split_once(',').map(|(x, y)| (atoi_prefix(x).unwrap_or(0), atoi_prefix(y).unwrap_or(0))).unwrap_or((atoi_prefix(&raw).unwrap_or(0), 0));
                self.key.insert(name.to_string(), [if (1..=255).contains(&a) { a } else { 0 }, if (1..=255).contains(&b) { b } else { 0 }]);
            }
        }

        // options_version migrations from uw_defaults.c, hid_map.h, and vk_menu.cpp.
        if version.unwrap_or(0) < 6 && self.present.contains("fps_limit") {
            let raw_fps = self.get_i32("fps_limit").unwrap_or(2);
            let hz = if (0..=7).contains(&raw_fps) { FPS_PRESETS[raw_fps as usize] } else { clamp_fps_hz(raw_fps) };
            self.values.insert("fps_limit", Value::Int(hz));
        } else if let Some(hz) = self.get_i32("fps_limit") {
            self.values.insert("fps_limit", Value::Int(clamp_fps_hz(hz)));
        }
        if let Some(v) = version {
            if v < 4 && self.get_i32("ultrawide") == Some(1) { self.set_i32("ultrawide", 2); }
            if v < 5 && self.get_i32("ultrawide") == Some(0) { self.set_i32("ultrawide", -1); }
            if v < 3 && had_keys {
                for (button, mouse) in [("y", 1), ("zl", 2)] {
                    let used = self.key.values().any(|k| k[0] == mouse || k[1] == mouse);
                    if !used {
                        if let Some(k) = self.key.get_mut(button) { if k[1] == 0 { k[1] = mouse; } }
                    }
                }
            }
        } else {
            self.set_i32("game_speed", 1);
        }
    }

    /// Write the rows this model owns.  Keys the model does not own are left
    /// untouched by the store; hidden rows that were already present are
    /// written back unchanged, hidden rows that were absent stay absent.
    pub fn save<S: IniStore>(&self, store: &mut S) {
        for row in &MENU_ROWS {
            let Some(key) = row.ini_key else { continue; };
            if row.kind == RowKind::PageLink { continue; }
            match row.kind {
                RowKind::DisplayMode => {
                    if self.present.contains(row.id) {
                        if let Some(Value::Text(t)) = self.values.get(row.id) { store.set(key, t); }
                    }
                }
                _ => {
                    let visible = row.knob.is_none();
                    if !visible && !self.present.contains(row.id) { continue; }
                    let value = self.get_i32(row.id).unwrap_or(row.default);
                    if row.id == "ultrawide" && value == -1 { store.remove(key); }
                    else { store.set(key, &value.to_string()); }
                }
            }
        }
        store.set("options_version", &OPTIONS_VERSION.to_string());
        store.remove("layout_preset");   // (the row is gone: A/B swap in menus replaced it)
        for (name, _) in PAD_BUTTONS {
            if matches!(name, "a" | "b" | "x" | "y") {
                store.remove(&format!("pad_{name}"));   // (A/B swap in menus owns the face buttons)
                continue;
            }
            store.set(&format!("pad_{name}"), &self.pad.get(name).copied().unwrap_or(-1).to_string());
        }
        for (name, _) in KEY_BUTTONS {
            let k = self.key.get(name).copied().unwrap_or([0, 0]);
            store.set(&format!("key_{name}"), &format!("{},{}", k[0], k[1]));
        }
    }
}

/// C `atoi`: optional whitespace/sign followed by decimal digits, trailing
/// junk ignored.
pub fn atoi_prefix(s: &str) -> Option<i32> {
    let s = s.trim_start();
    let mut chars = s.char_indices();
    let mut sign = 1i64;
    let mut start = 0;
    if let Some((_, c)) = chars.next() {
        if c == '-' { sign = -1; start = 1; }
        else if c == '+' { start = 1; }
    }
    let mut value = 0i64;
    let mut any = false;
    for (i, c) in s.char_indices().skip(if start == 1 { 1 } else { 0 }) {
        if let Some(d) = c.to_digit(10) {
            any = true;
            value = value.saturating_mul(10).saturating_add(d as i64);
            if i > 32 { break; }
        } else { break; }
    }
    if any { Some((sign * value).clamp(i32::MIN as i64, i32::MAX as i64) as i32) } else { None }
}

pub fn parse_display_mode(s: &str) -> Option<(u32, u32)> {
    let (w, h) = s.split_once('x')?;
    let w = w.trim().parse::<u32>().ok()?;
    let h = h.trim().parse::<u32>().ok()?;
    if w == 0 || h == 0 { None } else { Some((w, h)) }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn env_off(_: &str) -> bool { false }
    fn env_on(_: &str) -> bool { true }

    #[test]
    fn row_count_is_32_plus_two_bind_families() {
        assert_eq!(MENU_ROWS.len(), 32);
        assert_eq!(MENU_ROWS.iter().filter(|r| r.kind != RowKind::PageLink).count(), 31);
        assert_eq!(PAD_BUTTONS.len(), 16);
        assert_eq!(KEY_BUTTONS.len(), 24);
        assert_eq!(16 + 24 + 32, 72); // 32 UI rows, 72 owned keys including bindings
    }

    #[test]
    fn labels_and_keys_match_the_menu() {
        let expected = [
            ("quality_preset", "Quality preset"), ("window_mode", "Window mode"),
            ("window_size", "Window size"), ("display_backend", "Display backend"), ("gpu_device", "GPU device"),
            ("frame_generation", "Frame generation"), ("frame_pacing", "Frame pacing"),
            ("present_mode", "Present mode"), ("fps_limit", "FPS limit"),
            ("display_mode", "Resolution"), ("reverb", "Reverb"),
            ("render_pct", "Render scale"), ("upscaling", "Upscaling"),
            ("sharpness", "Sharpness"), ("handheld_profile", "Handheld profile"),
            ("ultrawide", "Ultrawide"), ("robust_buffers", "Robust buffers"),
            ("fx_vignette", "Vignette"), ("fx_ca", "Chromatic aberration"),
            ("fx_dof", "Depth of field"), ("fx_motion_blur", "Motion blur"),
            ("fps_counter", "FPS counter"), ("game_speed", "Game speed"),
            ("controller_in_background", "Controller in background"),
            ("mouse_camera", "Mouse camera"), ("mouse_sensitivity", "Mouse sensitivity"),
            ("invert_mouse_vertical", "Invert mouse vertical"), ("invert_camera_x", "Invert camera X"),
            ("invert_camera_y", "Invert camera Y"), ("menu_ab_swap", "A/B swap in menus"),
            ("controller_type", "Controller type"),
        ];
        for (key, label) in expected {
            let row = row_by_id(key).unwrap_or_else(|| panic!("missing {key}"));
            assert_eq!(row.label, label);
            assert_eq!(row.ini_key, Some(key));
        }
        assert_eq!(MENU_ROWS[31].id, "controls_page");
        assert_eq!(MENU_ROWS[31].ini_key, None);
    }

    #[test]
    fn key_rule_lowercases_underscores_and_caps_at_31() {
        assert_eq!(ini_key_for("Quality preset"), "quality_preset");
        assert_eq!(ini_key_for("Frame generation"), "frame_generation");
        assert_eq!(ini_key_for("A very long label with many words"), "a_very_long_label_with_many_wor");
        assert_eq!(ini_key_for("A very long label with many words").len(), 31);
    }

    #[test]
    fn display_backend_is_clamped_and_saved() {
        let mut ini = VecIni::parse("display_backend=9\n");
        let mut o = Options::new();
        o.load(&ini);
        assert_eq!(o.get_i32("display_backend"), Some(2));
        assert!(o.set_i32("display_backend", 1));
        o.save(&mut ini);
        assert!(ini.to_ini().contains("display_backend=1\n"), "{}", ini.to_ini());
        let mut out = VecIni::new();
        Options::new().save(&mut out);
        assert!(out.to_ini().contains("display_backend=0\n"), "{}", out.to_ini());
    }

    #[test]
    fn defaults_match_the_game() {
        let o = Options::new();
        assert_eq!(o.get_i32("quality_preset"), Some(0));
        assert_eq!(o.get_i32("frame_generation"), Some(0));
assert_eq!(o.get_i32("fps_limit"), Some(60));
        assert_eq!(o.get_i32("ultrawide"), Some(-1));
        assert_eq!(o.get_i32("render_pct"), Some(100));
        assert_eq!(o.get_i32("game_speed"), Some(1));
        assert_eq!(o.get_i32("display_backend"), Some(0));
        assert_eq!(o.pad("a"), Some(1));
        assert_eq!(o.key("a"), Some([69, 0]));
        assert_eq!(o.key("zr"), Some([88, 70]));
    }

    #[test]
    fn preset_cascade_matches_vk_menu() {
        let cases = [
            (1, 2, 50, 2, 1, 1), (2, 2, 35, 2, 1, 1), (3, 1, 25, 2, 1, 1),
            (4, 2, 30, 2, 1, 1), (5, 2, 40, 3, 1, 1),
        ];
        for (p, up, sharp, fg, pace, speed) in cases {
            let mut o = Options::new();
            assert!(o.set_quality_preset(p));
            assert_eq!(o.get_i32("quality_preset"), Some(p));
            assert_eq!(o.get_i32("upscaling"), Some(up));
            assert_eq!(o.get_i32("sharpness"), Some(sharp));
            assert_eq!(o.get_i32("frame_generation"), Some(fg));
            assert_eq!(o.get_i32("frame_pacing"), Some(pace));
            assert_eq!(o.get_i32("game_speed"), Some(speed));
        }
        let mut o = Options::new();
        o.set_quality_preset(1);
        o.set_quality_preset(0);
        assert_eq!(o.get_i32("quality_preset"), Some(0));
        assert_eq!(o.get_i32("upscaling"), Some(2)); // default arm changes nothing
    }

    #[test]
    fn frame_generation_never_stores_one() {
        let mut o = Options::new();
        assert!(o.set_i32("frame_generation", 1));
        assert_eq!(o.get_i32("frame_generation"), Some(2));
        assert!(o.set_i32("frame_generation", 9));
        assert_eq!(o.get_i32("frame_generation"), Some(8));
    }

    #[test]
    fn hidden_rows_are_visible_only_with_their_knob() {
        let hidden = ["fps_limit", "display_mode", "reverb", "handheld_profile", "fx_vignette", "fx_ca", "fx_dof", "fx_motion_blur"];
        for id in hidden {
            let row = row_by_id(id).unwrap();
            assert!(!row.visible(&env_off), "{id}");
            assert!(row.visible(&env_on), "{id}");
        }
        assert!(row_by_id("render_pct").unwrap().visible(&env_off));
    }

    #[test]
    fn load_reads_values_and_clamps() {
        let ini = VecIni::parse("options_version=6\nrender_pct=37\nframe_generation=1\nfps_limit=999\nultrawide=1\nquality_preset=4\nunknown_thing=keep\n");
        let mut o = Options::new();
        o.load(&ini);
        assert_eq!(o.get_i32("render_pct"), Some(37));
        assert_eq!(o.get_i32("frame_generation"), Some(2));
        assert_eq!(o.get_i32("fps_limit"), Some(500));
        assert_eq!(o.get_i32("ultrawide"), Some(1));
        assert_eq!(o.get_i32("quality_preset"), Some(4));

        // Legacy index under options_version <= 5 migrates cleanly to Hz.
        let legacy = VecIni::parse("options_version=5\nfps_limit=5\n");
        let mut o2 = Options::new();
        o2.load(&legacy);
        assert_eq!(o2.get_i32("fps_limit"), Some(144));
    }

    #[test]
    fn save_preserves_unknown_and_hidden_keys() {
        let text = "options_version=5\nunknown_thing=keep\nkbm_prompts=1\nfps_limit=5\nreverb=0\ndisplay_mode=1920x1080\n# a comment\n";
        let mut ini = VecIni::parse(text);
        let mut o = Options::new();
        o.load(&ini);
        o.set_i32("render_pct", 80);
        o.save(&mut ini);
        let out = ini.to_ini();
        assert!(out.contains("unknown_thing=keep"));
        assert!(out.contains("kbm_prompts=1"));
        assert!(out.contains("fps_limit=144"), "{out}");
        assert!(out.contains("reverb=0"));
        assert!(out.contains("display_mode=1920x1080"));
        assert!(out.contains("# a comment"));
        assert!(out.contains("render_pct=80"));
        assert!(out.contains("options_version=7"));
    }

    #[test]
    fn hidden_absent_is_not_added_but_visible_is() {
        let mut ini = VecIni::parse("options_version=5\n");
        let mut o = Options::new();
        o.load(&ini);
        o.save(&mut ini);
        let out = ini.to_ini();
        assert!(!out.contains("fps_limit"));
        assert!(!out.contains("display_mode"));
        assert!(out.contains("render_pct=100"));
    }

    #[test]
    fn ultrawide_auto_omits_the_key() {
        let mut ini = VecIni::parse("options_version=5\nultrawide=2\n");
        let mut o = Options::new();
        o.load(&ini);
        o.set_i32("ultrawide", -1);
        o.save(&mut ini);
        assert!(!ini.to_ini().contains("ultrawide="));
        assert!(ini.to_ini().contains("options_version=7"));
    }

    #[test]
    fn render_scale_migration() {
        for (scale, pct) in [("0", 100), ("1", 80), ("2", 65)] {
            let ini = VecIni::parse(&format!("options_version=5\nrender_scale={scale}\n"));
            let mut o = Options::new();
            o.load(&ini);
            assert_eq!(o.get_i32("render_pct"), Some(pct));
        }
        let mut ini = VecIni::parse("options_version=5\nrender_scale=1\n");
        let mut o = Options::new();
        o.load(&ini);
        o.save(&mut ini);
        assert!(ini.to_ini().contains("render_pct=80"));
    }

    #[test]
    fn ultrawide_version_migrations() {
        for (ver, stored, want) in [("3", "1", 2), ("4", "0", -1), ("5", "0", 0)] {
            let ini = VecIni::parse(&format!("options_version={ver}\nultrawide={stored}\n"));
            let mut o = Options::new();
            o.load(&ini);
            assert_eq!(o.get_i32("ultrawide"), Some(want), "version {ver}");
        }
    }

    #[test]
    fn bindings_round_trip_and_defaults_survive() {
        let mut ini = VecIni::parse("options_version=5\npad_a=-1\nkey_a=65,66\npad_zzz=3\nkey_zzz=1,2\n");
        let mut o = Options::new();
        o.load(&ini);
        assert_eq!(o.pad("a"), Some(-1));
        assert_eq!(o.key("a"), Some([65, 66]));
        assert_eq!(o.pad("zr"), Some(16));
        o.set_pad("b", 12);
        o.set_pad("zr", 16);
        o.set_key("b", 300, 4);
        o.save(&mut ini);
        let out = ini.to_ini();
        assert!(!out.contains("pad_a="), "{out}"); // the face buttons' pad_a..pad_y lines are dropped
        assert!(!out.contains("pad_b="), "{out}");
        assert!(out.contains("pad_zr=16"), "{out}");
        assert!(out.contains("key_b=0,4"), "{out}");
        assert!(out.contains("pad_zzz=3"), "{out}"); // unknown binding-like key preserved
        assert!(out.contains("key_zzz=1,2"), "{out}");
        assert!(out.contains("key_a=65,66"), "{out}");
    }

    #[test]
    fn menu_ab_swap_defaults_on_and_saves_plainly() {
        let mut ini = VecIni::parse("options_version=6\nlayout_preset=1\n");
        let mut o = Options::new();
        o.load(&ini);
        assert_eq!(o.get_i32("menu_ab_swap"), Some(1));
        o.save(&mut ini);
        assert!(ini.to_ini().contains("menu_ab_swap=1\n"), "{}", ini.to_ini());
        assert!(ini.to_ini().contains("options_version=7\n"), "{}", ini.to_ini());
        assert!(!ini.to_ini().contains("layout_preset="), "{}", ini.to_ini());
        assert!(o.set_i32("menu_ab_swap", 0));
        o.save(&mut ini);
        assert!(ini.to_ini().contains("menu_ab_swap=0\n"), "{}", ini.to_ini());
    }

    #[test]
    fn display_mode_only_written_when_known() {
        let mut ini = VecIni::parse("options_version=5\ndisplay_mode=banana\n");
        let mut o = Options::new();
        o.load(&ini);
        o.save(&mut ini);
        assert!(ini.to_ini().contains("display_mode=banana"));
        assert!(o.set_text("display_mode", "2560x1440"));
        o.save(&mut ini);
        assert!(ini.to_ini().contains("display_mode=2560x1440"));
        assert!(!o.set_text("display_mode", "nope"));
    }

    #[test]
    fn manual_graphics_change_resets_preset() {
        let mut o = Options::new();
        o.set_quality_preset(4);
        o.note_manual_change("sharpness");
        assert_eq!(o.get_i32("quality_preset"), Some(0));
        o.set_quality_preset(3);
        o.note_manual_change("fps_counter");
        assert_eq!(o.get_i32("quality_preset"), Some(3));
    }

    #[test]
    fn atoi_matches_c_prefix_parse() {
        assert_eq!(atoi_prefix("  -12abc"), Some(-12));
        assert_eq!(atoi_prefix("+7"), Some(7));
        assert_eq!(atoi_prefix("abc"), None);
        assert_eq!(atoi_prefix(""), None);
        assert_eq!(parse_display_mode("1920x1080"), Some((1920, 1080)));
        assert_eq!(parse_display_mode("1920x"), None);
        assert_eq!(parse_display_mode("0x10"), None);
    }

    #[test]
    fn l7_ini_implements_the_store_seam() {
        let mut ini = crate::ini::Ini::parse("options_version=5\nwindow_mode=0\nb=2\nwindow_mode=1\n");
        let mut o = Options::new();
        o.load(&ini);
        assert_eq!(o.get_i32("window_mode"), Some(1));
        o.set_i32("window_mode", 2);
        o.save(&mut ini);
        let mut text = ini.render();
        assert!(text.contains("window_mode=2"), "{text}");
        assert!(!text.contains("window_mode=0"), "{text}");
        assert!(text.contains("b=2"));
        assert!(text.contains("options_version=7"));
        // A duplicate written earlier is collapsed by the shared Ini::set.
        ini.set("window_mode", "0");
        ini.set("window_mode", "2");
        text = ini.render();
        assert_eq!(text.matches("window_mode=").count(), 1, "{text}");
        assert!(text.contains("window_mode=2"), "{text}");
    }
}
