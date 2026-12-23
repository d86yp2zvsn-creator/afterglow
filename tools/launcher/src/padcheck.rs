//! (afterglow) "Test my controller" backend built directly on host SDL and hid_map rules:
//! host/hid_map.h (the controls from afterglow_options.ini, XInput) and host/pad_sdl.c + host/hos_sdl.c (SDL, from the game
//! folder's SDL3.dll), built in with pad_shim.h + hid_ffi.c. What the check shows is what the game reads.
//!
//! The log gets "pad check: XInput 0 connected, SDL: 1 controller(s) (<name>)" and the first presses.
//! Test knobs (off by default): AG_PADTEST_XINPUT=off (XInput not read) or <buttons hex>[,lx,ly,rx,ry,lt,rt] (a scripted
//! pad 0 instead); AG_PADTEST_KEYS=<key>,... (held keys: a letter or digit, or a key code).
use crate::ini;
use std::collections::BTreeSet;
use std::ffi::{c_char, c_int, CStr, CString};
use std::path::Path;
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

pub const SW_N: usize = 16; // (HOS_SW_N: the Switch's buttons, 1 << HOS_SW_*)
pub const PAD_N: usize = 17; // (HOS_PAD_N: a controller's inputs by position)
pub const KEY_N: usize = 24; // (HOS_KEY_N: hid_map.h's hid_bind_names)
pub const XUSER_MAX_COUNT: usize = 4;
// (hid_bind_names: the keys' rows, hid_map.h)
pub const MOVE_UP: usize = 16;
pub const MOVE_DOWN: usize = 17;
pub const MOVE_LEFT: usize = 18;
pub const MOVE_RIGHT: usize = 19;
pub const CAM_UP: usize = 20;
pub const CAM_DOWN: usize = 21;
pub const CAM_LEFT: usize = 22;
pub const CAM_RIGHT: usize = 23;

pub const SW_NAME: [&str; SW_N] = [
    "A", "B", "X", "Y", "L-stick click", "R-stick click", "L", "R", "ZL", "ZR", "Plus", "Minus", "D-pad left",
    "D-pad up", "D-pad right", "D-pad down",
];
pub const PAD_NAME: [&str; PAD_N] = [
    "bottom button", "right button", "left button", "top button", "Back (View)", "Guide", "Start (Menu)",
    "left stick click", "right stick click", "left shoulder", "right shoulder", "d-pad up", "d-pad down", "d-pad left",
    "d-pad right", "left trigger", "right trigger",
];
pub const BIND_NAME: [&str; KEY_N] = [
    "a", "b", "x", "y", "ls", "rs", "l", "r", "zl", "zr", "plus", "minus", "left", "up", "right", "down", "move_up",
    "move_down", "move_left", "move_right", "cam_up", "cam_down", "cam_left", "cam_right",
];

// (host/posix/xinput.h and Windows' XINPUT_GAMEPAD have this layout)
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Gamepad {
    pub buttons: u16,
    pub left_trigger: u8,
    pub right_trigger: u8,
    pub lx: i16,
    pub ly: i16,
    pub rx: i16,
    pub ry: i16,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XState {
    pub packet: u32,
    pub gamepad: Gamepad,
}

extern "C" {
    fn ag_hid_binds_default(pad: *mut i32, key: *mut [i32; 2]);
    fn ag_hid_binds_read(path: *const c_char, pad: *mut i32, key: *mut [i32; 2]) -> c_int;
    fn ag_hid_xinput_read(g: *const Gamepad, inv_x: c_int, inv_y: c_int, raw: *mut u64, v: *mut i32);
    fn ag_hid_pad_buttons(raw: u64, pad: *const i32) -> u64;
    fn ag_hid_key_at_position(vk: c_int) -> c_int;
    fn ag_hid_kmap_down(vk: c_int, down: extern "C" fn(c_int) -> c_int) -> c_int;
    #[cfg(test)]
    fn ag_hid_sw_n() -> c_int;
    #[cfg(test)]
    fn ag_hid_pad_n() -> c_int;
    #[cfg(test)]
    fn ag_hid_key_n() -> c_int;
    #[cfg(test)]
    fn ag_hid_bind_name(i: c_int) -> *const c_char;
    fn ag_pad_start_sdl(game_dir: *const c_char);
    fn hos_sdl_pads(buttons: *mut u64, stick: *mut i32) -> c_int; // (host/pad_sdl.c)
    fn hos_sdl_init(subsystems: u32) -> c_int; // (host/hos_sdl.c)
}

// SAFETY: C expects the caller's `KEY_N`-length arrays; all callers pass those exact arrays.
fn hid_binds_default(pad: &mut [i32; KEY_N], key: &mut [[i32; 2]; KEY_N]) {
    unsafe { ag_hid_binds_default(pad.as_mut_ptr(), key.as_mut_ptr()) };
}
// SAFETY: `path` is NUL-terminated and the arrays are `KEY_N` long.
fn hid_binds_read(path: &CStr, pad: &mut [i32; KEY_N], key: &mut [[i32; 2]; KEY_N]) -> c_int {
    unsafe { ag_hid_binds_read(path.as_ptr(), pad.as_mut_ptr(), key.as_mut_ptr()) }
}
// SAFETY: `g` is a Gamepad, `raw` and `v` point at one u64 and four i32s.
fn hid_xinput_read(g: &Gamepad, inv_x: c_int, inv_y: c_int, raw: &mut u64, v: &mut [i32; 4]) {
    unsafe { ag_hid_xinput_read(g, inv_x, inv_y, raw, v.as_mut_ptr()) };
}
// SAFETY: C reads `KEY_N` entries from `pad`.
fn hid_pad_buttons(raw: u64, pad: &[i32; KEY_N]) -> u64 {
    unsafe { ag_hid_pad_buttons(raw, pad.as_ptr()) }
}
// SAFETY: no pointers; the C helper only transforms the key code.
fn hid_key_at_position(vk: c_int) -> c_int {
    unsafe { ag_hid_key_at_position(vk) }
}
// SAFETY: `down` is an extern "C" callback with the exact signature C calls.
fn hid_kmap_down(vk: c_int, down: extern "C" fn(c_int) -> c_int) -> c_int {
    unsafe { ag_hid_kmap_down(vk, down) }
}
// SAFETY: the C count queries take no arguments.
#[cfg(test)]
fn hid_sw_n() -> c_int { unsafe { ag_hid_sw_n() } }
// SAFETY: the C count queries take no arguments.
#[cfg(test)]
fn hid_pad_n() -> c_int { unsafe { ag_hid_pad_n() } }
// SAFETY: the C count queries take no arguments.
#[cfg(test)]
fn hid_key_n() -> c_int { unsafe { ag_hid_key_n() } }
// SAFETY: valid indices name NUL-terminated static strings in hid_map.h.
#[cfg(test)]
fn hid_bind_name(i: usize) -> Option<&'static CStr> {
    if i >= KEY_N { return None; }
    let p = unsafe { ag_hid_bind_name(i as c_int) };
    if p.is_null() { None } else { unsafe { Some(CStr::from_ptr(p)) } }
}
// SAFETY: `game_dir` is a NUL-terminated path string for the duration of the call.
fn pad_start_sdl(game_dir: &CStr) { unsafe { ag_pad_start_sdl(game_dir.as_ptr()) }; }
// SAFETY: the C helper writes one u64 and four i32s to the two out pointers.
fn sdl_pads(buttons: &mut u64, stick: &mut [i32; 4]) -> c_int {
    unsafe { hos_sdl_pads(buttons, stick.as_mut_ptr()) }
}
// SAFETY: no pointers; the value is the SDL subsystem mask.
fn sdl_init(subsystems: u32) -> c_int { unsafe { hos_sdl_init(subsystems) } }

// ---- what host/pad_sdl.c and host/hos_sdl.c take from the game's host (pad_shim.h) ----
static LINES: Mutex<Vec<String>> = Mutex::new(Vec::new()); // (their log lines, from SDL's thread: the poll passes them on)
static SDL_NAMES: Mutex<Vec<String>> = Mutex::new(Vec::new()); // (the controllers SDL opened, from those lines)
static SDL_SAID: AtomicBool = AtomicBool::new(false); // (SDL started, or said why not)
static SDL_READY: AtomicBool = AtomicBool::new(false);
static INV_X: AtomicI32 = AtomicI32::new(0);
static INV_Y: AtomicI32 = AtomicI32::new(0);
static BACKGROUND: AtomicI32 = AtomicI32::new(0);
static SCRIPT_KEYS: Mutex<Option<BTreeSet<i32>>> = Mutex::new(None);
static KEYS_NOW: AtomicBool = AtomicBool::new(false); // (the check's window is in front: the keyboard counts, as in the game)

#[cfg(test)]
pub(crate) static PAD_ENV: Mutex<()> = Mutex::new(()); // (the tests set the process's environment: one at a time)

fn now_ns() -> i64 {
    static T0: OnceLock<Instant> = OnceLock::new();
    T0.get_or_init(Instant::now).elapsed().as_nanos() as i64
}

/// # Safety
/// `line` is null or a valid NUL-terminated string for the duration of the call.
#[no_mangle]
pub unsafe extern "C" fn ag_pad_log(line: *const c_char) {
    if line.is_null() {
        return;
    }
    // SAFETY: the C logger passes a valid NUL-terminated line for the call.
    let s = unsafe { CStr::from_ptr(line) }.to_string_lossy().into_owned();
    if let Ok(mut names) = SDL_NAMES.lock() {
        let quoted = s.find('"');
        let opened = s.rfind("\" connected (SDL)");
        let closed = s.rfind("\" disconnected (SDL)");
        if let Some(q) = quoted {
            if opened.is_some_and(|e| e > q) {
                names.push(s[q + 1..opened.unwrap()].to_string());
            } else if let Some(d) = closed {
                if d > q {
                    let name = &s[q + 1..d];
                    if let Some(i) = names.iter().position(|n| n == name) {
                        names.remove(i);
                    }
                }
            }
        }
    }
    if s.contains("controller support ready") {
        SDL_READY.store(true, Ordering::Relaxed);
    }
    if s.contains("controller support ready") || s.contains("could not start") || s.contains("no SDL") {
        SDL_SAID.store(true, Ordering::Relaxed);
    }
    if let Ok(mut lines) = LINES.lock() {
        lines.push(s);
    }
}

#[no_mangle]
pub extern "C" fn ag_pad_now_ns() -> i64 {
    now_ns()
}

#[no_mangle]
pub extern "C" fn ag_pad_option(id: c_int, otherwise: c_int) -> c_int {
    match id {
        16 => INV_X.load(Ordering::Relaxed),  // (Invert camera X)
        17 => INV_Y.load(Ordering::Relaxed),  // (Invert camera Y)
        4 => BACKGROUND.load(Ordering::Relaxed), // (Controller in background)
        _ => otherwise,
    }
}

#[no_mangle]
pub extern "C" fn ag_pad_key_down(vk: c_int) -> c_int {
    let vk = hid_key_at_position(vk);
    if let Ok(keys) = SCRIPT_KEYS.lock() {
        if let Some(set) = keys.as_ref() {
            return set.contains(&vk) as c_int;
        }
    }
    real_key_down(vk)
}

#[cfg(windows)]
fn real_key_down(vk: i32) -> c_int {
    if !KEYS_NOW.load(Ordering::Relaxed) {
        return 0;
    }
    extern "system" {
        fn GetAsyncKeyState(vk: c_int) -> i16;
    }
    // SAFETY: GetAsyncKeyState reads the current thread's keyboard state.
    ((unsafe { GetAsyncKeyState(vk) } as u16) & 0x8000 != 0) as c_int
}

// (linux: the keyboard is SDL's, and the check has no window of its own to take it from yet)
#[cfg(not(windows))]
fn real_key_down(_vk: i32) -> c_int {
    0
}

fn is_mouse(vk: i32) -> bool {
    matches!(vk, 0x01 | 0x02 | 0x04 | 0x05 | 0x06)
}

/// Human-readable key name for controller diagnostics logs.
pub fn key_name(vk: i32) -> String {
    if (b'A' as i32..=b'Z' as i32).contains(&vk) || (b'0' as i32..=b'9' as i32).contains(&vk) {
        return (vk as u8 as char).to_string();
    }
    let s = match vk {
        0x01 => "left mouse button",
        0x02 => "right mouse button",
        0x04 => "middle mouse button",
        0x05 => "mouse button 4",
        0x06 => "mouse button 5",
        0x10 => "Shift",
        0x11 => "Ctrl",
        0x12 => "Alt",
        0x20 => "Space",
        0x09 => "Tab",
        0x0D => "Enter",
        0x1B => "Esc",
        0x08 => "Backspace",
        0x26 => "Up arrow",
        0x28 => "Down arrow",
        0x25 => "Left arrow",
        0x27 => "Right arrow",
        _ => {
            if (0x70..=0x87).contains(&vk) {
                return format!("F{}", vk - 0x70 + 1);
            }
            return format!("key 0x{:02X}", vk);
        }
    };
    s.to_string()
}

#[derive(Clone, Copy, PartialEq, Eq, Default)]
pub enum Sdl {
    #[default]
    Off, // (-1: HOS_NO_SDL)
    Missing, // (0: not found, or it did not start)
    Running, // (1)
}

#[derive(Clone, Default)]
pub struct Reading {
    pub connected: u32, // (XInput pads, 1 << n)
    pub pad_sw: [u64; XUSER_MAX_COUNT],
    pub sdl_sw: u64,
    pub key_sw: u64,
    pub all_sw: u64, // (1 << HOS_SW_*)
    pub pad_st: [[i32; 4]; XUSER_MAX_COUNT],
    pub sdl_st: [i32; 4],
    pub key_st: [i32; 4],
    pub all_st: [i32; 4],
    pub sdl_n: i32,
    pub key_vk: [i32; KEY_N], // (the key that holds each control down)
}

impl Reading {
    fn stick_max(&mut self, v: &[i32; 4]) {
        for i in 0..4 {
            if v[i].abs() > self.all_st[i].abs() {
                self.all_st[i] = v[i];
            }
        }
    }
}

enum Xinput {
    Off, // (AG_PADTEST_XINPUT=off)
    Script(Gamepad), // (AG_PADTEST_XINPUT=<buttons hex>,...: a scripted pad 0)
    Loaded { f: XInputGetState, _lib: crate::sys::LoadedLib }, // (xinput1_4.dll, else xinput9_1_0.dll)
}

#[cfg(windows)]
type XInputGetState = unsafe extern "system" fn(u32, *mut XState) -> u32;
#[cfg(not(windows))]
type XInputGetState = unsafe extern "system" fn(u32, *mut XState) -> u32; // (never made: no XInput on linux)

fn env_text(name: &str) -> String {
    std::env::var(name).unwrap_or_default()
}

#[cfg(windows)]
fn load_xinput() -> Option<(crate::sys::LoadedLib, XInputGetState)> {
    for name in [c"xinput1_4.dll", c"xinput9_1_0.dll"] {
        let Some(lib) = crate::sys::LoadedLib::open(name) else {
            continue;
        };
        let p = lib.sym(c"XInputGetState");
        if !p.is_null() {
            // SAFETY: XInputGetState has this exact C signature and `lib` keeps it loaded.
            let f: XInputGetState = unsafe { std::mem::transmute(p) };
            return Some((lib, f));
        }
    }
    None
}

#[cfg(not(windows))]
fn load_xinput() -> Option<(crate::sys::LoadedLib, XInputGetState)> {
    None
}

fn script_pad(s: &str) -> Gamepad {
    let mut g = Gamepad::default();
    let mut it = s.split(',');
    if let Some(b) = it.next() {
        g.buttons = u16::from_str_radix(b.trim().trim_start_matches("0x"), 16).unwrap_or(0);
    }
    let mut v = [0i32; 6];
    for (i, t) in it.take(6).enumerate() {
        v[i] = t.trim().parse().unwrap_or(0);
    }
    g.lx = v[0] as i16;
    g.ly = v[1] as i16;
    g.rx = v[2] as i16;
    g.ry = v[3] as i16;
    g.left_trigger = v[4] as u8;
    g.right_trigger = v[5] as u8;
    g
}

fn start_keys() -> Option<BTreeSet<i32>> {
    let s = env_text("AG_PADTEST_KEYS");
    if s.is_empty() {
        return None;
    }
    let mut held = BTreeSet::new();
    for t in s.split(',') {
        let t = t.trim();
        if t.len() == 1 && t.as_bytes()[0].is_ascii_alphanumeric() {
            held.insert(t.to_ascii_uppercase().as_bytes()[0] as i32);
        } else if !t.is_empty() {
            let v = if let Some(h) = t.strip_prefix("0x").or_else(|| t.strip_prefix("0X")) {
                i32::from_str_radix(h, 16).unwrap_or(0)
            } else {
                t.parse().unwrap_or(0)
            };
            held.insert(v);
        }
    }
    Some(held)
}

/// Loads `hid_map.h` default bindings overlaid with `afterglow_options.ini`.
pub struct Options {
    pub pad: [i32; KEY_N],
    pub key: [[i32; 2]; KEY_N],
    pub from_file: i32, // (the controls the file set)
}

fn read_options(game: &Path) -> Options {
    let mut o = Options { pad: [0; KEY_N], key: [[0; 2]; KEY_N], from_file: 0 };
    hid_binds_default(&mut o.pad, &mut o.key);
    let path = ini::read_path(game);
    if let Ok(c) = CString::new(path.to_string_lossy().as_bytes()) {
        o.from_file = hid_binds_read(&c, &mut o.pad, &mut o.key);
    }
    if let Ok(f) = ini::Ini::load(&path) {
        // (the menu's rows the reading uses: gpu/vk/vk_menu.cpp ini_key)
        INV_X.store(f.get_int("invert_camera_x").unwrap_or(0), Ordering::Relaxed);
        INV_Y.store(f.get_int("invert_camera_y").unwrap_or(0), Ordering::Relaxed);
        BACKGROUND.store(f.get_int("controller_in_background").unwrap_or(0), Ordering::Relaxed);
    }
    o
}

/// "Test my controller": the controllers and keys as the game reads them, polled without a window.
pub struct Check {
    pub game: std::path::PathBuf,
    pub opts: Options,
    xinput: Xinput,
    retry: [i64; XUSER_MAX_COUNT],
    pub sdl: Sdl,
    pub sdl_why: String,
    pub prev: Reading,
    pub last: Vec<String>, // (the newest presses, newest first)
    pub moved: BTreeSet<String>,
    pub presses: usize,
    logged: usize,
    say: Box<dyn Fn(&str)>,
}

impl Check {
    /// The reading, from the game's folder (its afterglow_options.ini and SDL). `say` is the launcher's log.
    pub fn new(game: &Path, say: Box<dyn Fn(&str)>) -> Check {
        let opts = read_options(game);
        let xin = env_text("AG_PADTEST_XINPUT");
        let xinput = if xin == "off" {
            Xinput::Off
        } else if !xin.is_empty() {
            Xinput::Script(script_pad(&xin))
        } else {
            match load_xinput() {
                Some((lib, f)) => Xinput::Loaded { f, _lib: lib },
                None => Xinput::Off,
            }
        };
        let held = start_keys(); // (None: the real keyboard, so a second check does not keep the first one's script)
        if let Ok(mut k) = SCRIPT_KEYS.lock() {
            *k = held;
        }
        let (sdl, sdl_why) = start_sdl(game);
        let c = Check {
            game: game.to_path_buf(),
            opts,
            xinput,
            retry: [0; XUSER_MAX_COUNT],
            sdl,
            sdl_why,
            prev: Reading::default(),
            last: Vec::new(),
            moved: BTreeSet::new(),
            presses: 0,
            logged: 0,
            say,
        };
        let mut line = format!(
            "pad check: controls {}",
            if c.opts.from_file > 0 { "from afterglow_options.ini" } else { "the defaults" }
        );
        if SCRIPT_KEYS.lock().map(|k| k.is_some()).unwrap_or(false) {
            line += "; keys scripted (AG_PADTEST_KEYS)";
        }
        line += match c.xinput {
            Xinput::Off if xin == "off" => "; XInput not read (AG_PADTEST_XINPUT=off)",
            Xinput::Script(_) => "; XInput pad 0 scripted (AG_PADTEST_XINPUT)",
            _ => "",
        };
        (c.say)(&line);
        c
    }

    fn say(&self, s: &str) {
        (self.say)(s);
    }

    /// Forwards SDL log lines into diagnostics output.
    fn pass_lines(&self) {
        let lines = LINES.lock().map(|mut l| std::mem::take(&mut *l)).unwrap_or_default();
        for s in lines {
            self.say(&format!("pad check: {}", s));
        }
    }

    fn note_press(&mut self, what: String) {
        self.presses += 1;
        self.last.insert(0, what.clone());
        if self.last.len() > 3 {
            self.last.pop();
        }
        if self.logged < 40 {
            self.say(&format!("pad check: press {}", what));
        } else if self.logged == 40 {
            self.say("pad check: (more presses not logged)");
        }
        self.logged += 1;
    }

    fn note_moves(&mut self, source: &str, st: &[i32; 4]) {
        for s in 0..2 {
            if (st[2 * s] != 0 || st[2 * s + 1] != 0) && self.moved.insert(format!("{}{}", source, if s == 1 { " camera" } else { " left" })) {
                self.say(&format!(
                    "pad check: {} moved ({})",
                    if s == 1 { "camera stick" } else { "left stick" },
                    source
                ));
            }
        }
    }

    /// Captures a complete pad/keyboard snapshot as the game sees it.
    pub fn read_all(&mut self) -> Reading {
        let mut r = Reading::default();
        let mut raw_all = 0u64;
        let now = now_ns();
        for p in 0..XUSER_MAX_COUNT {
            let mut gp = Gamepad::default();
            let ok = match &self.xinput {
                Xinput::Script(g) => {
                    gp = *g;
                    p == 0
                }
                Xinput::Off => false,
                Xinput::Loaded { f, .. } => {
                    if now < self.retry[p] {
                        false
                    } else {
                        let mut xs = XState::default();
                        // SAFETY: `f` is XInputGetState from the loaded DLL and `xs` is XState.
                        let ok = unsafe { f(p as u32, &mut xs) } == 0; // (ERROR_SUCCESS)
                        if !ok {
                            self.retry[p] = now + 1_000_000_000; // (an empty slot once a second, as the game)
                        }
                        gp = xs.gamepad;
                        ok
                    }
                }
            };
            if !ok {
                continue;
            }
            r.connected |= 1 << p;
            let mut raw = 0u64;
            let mut st = [0i32; 4];
            hid_xinput_read(
                &gp,
                INV_X.load(Ordering::Relaxed),
                INV_Y.load(Ordering::Relaxed),
                &mut raw,
                &mut st,
            );
            r.pad_st[p] = st;
            r.pad_sw[p] = hid_pad_buttons(raw, &self.opts.pad);
            raw_all |= raw;
            r.stick_max(&st);
        }
        if self.sdl == Sdl::Running {
            let mut raw = 0u64;
            let mut st = [0i32; 4];
            r.sdl_n = sdl_pads(&mut raw, &mut st);
            if INV_X.load(Ordering::Relaxed) != 0 {
                st[2] = -st[2]; // (host pad_sdl reads rx_option from the renderer: apply the check's options here)
            }
            if INV_Y.load(Ordering::Relaxed) != 0 {
                st[3] = -st[3];
            }
            r.sdl_sw = hid_pad_buttons(raw, &self.opts.pad);
            r.sdl_st = st;
            raw_all |= raw;
            r.stick_max(&st);
        }
        r.all_sw = hid_pad_buttons(raw_all, &self.opts.pad);
        for i in 0..KEY_N {
            // (host/nn_hid.c bound_down without the mouse: a key, not Enter with Alt)
            for k in 0..2 {
                if r.key_vk[i] != 0 {
                    break;
                }
                let vk = self.opts.key[i][k];
                if vk > 0 && !is_mouse(vk) && hid_kmap_down(vk, ag_pad_key_down) != 0 {
                    r.key_vk[i] = vk;
                }
            }
        }
        for i in 0..SW_N {
            if r.key_vk[i] != 0 {
                r.key_sw |= 1u64 << i;
            }
        }
        let on = |i: usize| if r.key_vk[i] != 0 { 1 } else { 0 };
        r.key_st = [
            (on(MOVE_RIGHT) - on(MOVE_LEFT)) * 32767,
            (on(MOVE_UP) - on(MOVE_DOWN)) * 32767,
            (on(CAM_RIGHT) - on(CAM_LEFT)) * 32767,
            (on(CAM_UP) - on(CAM_DOWN)) * 32767,
        ];
        r.all_sw |= r.key_sw;
        let st = r.key_st;
        r.stick_max(&st);
        r
    }

    /// Formats the connected controller summary for logs.
    pub fn summary(&self, r: &Reading, log_form: bool) -> String {
        let mut x = String::new();
        for p in 0..XUSER_MAX_COUNT {
            if r.connected >> p & 1 != 0 {
                if !x.is_empty() {
                    x += ", ";
                }
                x += &p.to_string();
            }
        }
        let sdl = self.sdl_summary(r);
        let xi = if x.is_empty() { "XInput: none".to_string() } else { format!("XInput {} connected", x) };
        if r.connected != 0 || r.sdl_n != 0 {
            return format!("{}, {}", xi, sdl);
        }
        if log_form {
            format!("no controller found ({}, {})", xi, sdl)
        } else {
            format!("No controller found ({}, {}).", xi, sdl)
        }
    }

    /// SDL's part of the summary ("SDL: 1 controller(s) (DualSense)", "SDL: off (HOS_NO_SDL)").
    pub fn sdl_summary(&self, r: &Reading) -> String {
        if self.sdl != Sdl::Running {
            return format!("SDL: {}", self.sdl_why);
        }
        let mut s = format!("SDL: {} controller(s)", r.sdl_n);
        let n = sdl_names().join("; ");
        if !n.is_empty() {
            s += &format!(" ({})", n);
        }
        s
    }

    /// Logs newly pressed/released inputs since the previous poll.
    pub fn log_changes(&mut self, r: &Reading) {
        for p in 0..XUSER_MAX_COUNT {
            if (r.connected >> p & 1) != (self.prev.connected >> p & 1) {
                self.say(&format!(
                    "pad check: XInput {}{}",
                    p,
                    if r.connected >> p & 1 != 0 { " connected" } else { " disconnected" }
                ));
            }
            let down = r.pad_sw[p] & !self.prev.pad_sw[p];
            for i in 0..SW_N {
                if down >> i & 1 != 0 {
                    let pad = self.opts.pad[i];
                    let pad = if (0..PAD_N as i32).contains(&pad) { PAD_NAME[pad as usize] } else { "(none)" };
                    self.note_press(format!("{} (XInput {}: {})", SW_NAME[i], p, pad));
                }
            }
            let st = r.pad_st[p];
            self.note_moves(&format!("XInput {}", p), &st);
        }
        let sdl_down = r.sdl_sw & !self.prev.sdl_sw;
        for i in 0..SW_N {
            if sdl_down >> i & 1 != 0 {
                let pad = self.opts.pad[i];
                let pad = if (0..PAD_N as i32).contains(&pad) { PAD_NAME[pad as usize] } else { "(none)" };
                self.note_press(format!("{} (SDL controller: {})", SW_NAME[i], pad));
            }
        }
        let sdl_st = r.sdl_st;
        self.note_moves("SDL controller", &sdl_st);
        let key_down_now = r.key_sw & !self.prev.key_sw;
        for i in 0..SW_N {
            if key_down_now >> i & 1 != 0 {
                self.note_press(format!("{} (key {})", SW_NAME[i], key_name(r.key_vk[i])));
            }
        }
        let key_st = r.key_st;
        self.note_moves("keys", &key_st);
        self.prev = r.clone();
    }

    /// Executes one headless poll cycle without a GUI window.
    pub fn poll(&mut self) -> Reading {
        let r = self.read_all();
        self.pass_lines();
        self.log_changes(&r);
        r
    }

    /// Formats the live controller summary section.
    pub fn live_text(&self, r: &Reading, started: bool) -> String {
        let mut s = if started { self.summary(r, false) } else { "Looking for controllers...".to_string() };
        s += "\nPress buttons and move the sticks: below is what the game would read. A controller plugged in or switched on \
              now shows within a second or two.";
        s += &format!("\n\nPressed now: {}", sw_list(r.all_sw));
        s += &format!(
            "\nLeft stick: {} {}     Camera stick: {} {}",
            axis(r.all_st[0]),
            axis(r.all_st[1]),
            axis(r.all_st[2]),
            axis(r.all_st[3])
        );
        s += "\nLast presses:";
        if self.last.is_empty() {
            s += " (none yet)";
        }
        for (i, p) in self.last.iter().enumerate() {
            s += if i == 0 { " " } else { ";  " };
            s += p;
        }
        s
    }

    /// Formats the controller check heading.
    pub fn header_text(&self) -> String {
        let keys = if KEYS_NOW.load(Ordering::Relaxed) || SCRIPT_KEYS.lock().map(|k| k.is_some()).unwrap_or(false) {
            "The keys count while this window is in front, as they do while the game's is."
        } else {
            "Click this window to try the keys: the game reads them while its window is in front."
        };
        format!(
            "The controls (keys | controller), {}. {}",
            if self.opts.from_file > 0 { "yours from afterglow_options.ini" } else { "the defaults" },
            keys
        )
    }

    /// Formats left and right control status columns.
    pub fn column_text(&self, left: bool) -> String {
        let mut s = String::new();
        for i in if left { 0 } else { 8 }..if left { 8 } else { 16 } {
            s += if s.is_empty() { "" } else { "\n" };
            let pad = self.opts.pad[i];
            let pad = if (0..PAD_N as i32).contains(&pad) { PAD_NAME[pad as usize] } else { "(none)" };
            s += &format!("{}:  {}   |   {}", SW_NAME[i], self.keys_of(i), pad);
        }
        s
    }

    /// Formats the controller check footer.
    pub fn footer_text(&self) -> String {
        let mut s = format!(
            "Move: {} {} {} {}.  Camera: {}, {}, {}, {}.  Mouse buttons count in the game after a click in its window. The \
             game's Insert menu (Controls page) changes all of these.",
            self.keys_of(MOVE_UP),
            self.keys_of(MOVE_LEFT),
            self.keys_of(MOVE_DOWN),
            self.keys_of(MOVE_RIGHT),
            self.keys_of(CAM_UP),
            self.keys_of(CAM_LEFT),
            self.keys_of(CAM_DOWN),
            self.keys_of(CAM_RIGHT)
        );
        if BACKGROUND.load(Ordering::Relaxed) == 0 {
            s += " In the game a controller counts while the game's window is in front (Insert menu: Controller in background).";
        }
        s
    }

    fn keys_of(&self, i: usize) -> String {
        let mut s = String::new();
        for k in 0..2 {
            let vk = self.opts.key[i][k];
            if vk > 0 {
                s += if s.is_empty() { "" } else { " or " };
                s += &key_name(vk);
            }
        }
        if s.is_empty() {
            "(none)".to_string()
        } else {
            s
        }
    }

    /// The hidden check (--test-controller, --test-click, --test-pads): polls until `seconds` have gone by (0 = once).
    /// Returns the presses seen.
    pub fn run_hidden(&mut self, seconds: f64) -> usize {
        let t0 = Instant::now();
        let r = self.read_all();
        self.pass_lines();
        self.say(&format!("pad check: {}", self.summary(&r, true)));
        self.prev.connected = r.connected; // (the pads found now are in the summary; their presses still count)
        self.log_changes(&r);
        if seconds <= 0.0 {
            return self.presses;
        }
        while t0.elapsed() < Duration::from_secs_f64(seconds) {
            std::thread::sleep(Duration::from_millis(30));
            self.poll();
        }
        self.pass_lines();
        self.say(&format!("pad check: closed; {} press(es) seen", self.presses));
        self.presses
    }
}

/// The controllers SDL opened in this process, by name (the window lists them as SDL's).
pub fn sdl_names() -> Vec<String> {
    SDL_NAMES.lock().map(|n| n.clone()).unwrap_or_default()
}

/// SDL from the game's folder (the game loads it from beside itself, else from the system: hos_sdl.c load_one).
fn start_sdl(game: &Path) -> (Sdl, String) {
    if !env_text("HOS_NO_SDL").is_empty() {
        return (Sdl::Off, "off (HOS_NO_SDL)".to_string());
    }
    let already_said = SDL_SAID.load(Ordering::Relaxed); // (a second open in this process: SDL says it once)
    if let Ok(dir) = CString::new(game.to_string_lossy().as_bytes()) {
        pad_start_sdl(&dir);
    }
    let mut b = 0u64;
    let mut st = [0i32; 4];
    sdl_pads(&mut b, &mut st); // (starts SDL's thread; its first scan opens the controllers there are)
    let ready = sdl_init(0x2000) != 0; // (HOS_SDL_GAMEPAD)
    if ready && !already_said {
        std::thread::sleep(Duration::from_millis(150)); // (the first scan and poll)
    }
    if ready {
        (Sdl::Running, String::new())
    } else {
        (Sdl::Missing, "not available (no SDL3.dll or SDL2.dll found, or it did not start)".to_string())
    }
}

pub fn sw_list(sw: u64) -> String {
    let mut s = String::new();
    for i in 0..SW_N {
        if sw >> i & 1 != 0 {
            s += if s.is_empty() { "" } else { ", " };
            s += SW_NAME[i];
        }
    }
    if s.is_empty() {
        "(nothing)".to_string()
    } else {
        s
    }
}

pub fn axis(v: i32) -> String {
    format!("{:+.2}", v as f64 / 32767.0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::MutexGuard;

    // (these tests set the process's environment: one at a time)
    fn one() -> MutexGuard<'static, ()> {
        PAD_ENV.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn quiet() -> Box<dyn Fn(&str)> {
        Box::new(|_: &str| {})
    }

    #[test]
    fn the_names_and_counts_are_hid_map_s() {
        assert_eq!(hid_sw_n() as usize, SW_N);
        assert_eq!(hid_pad_n() as usize, PAD_N);
        assert_eq!(hid_key_n() as usize, KEY_N);
        for (i, name) in BIND_NAME.iter().enumerate() {
            let c = hid_bind_name(i).unwrap();
            assert_eq!(c.to_str().unwrap(), *name, "hid_bind_names[{}]", i);
        }
    }

    #[test]
    fn a_scripted_pad_reads_as_the_game_reads_it() {
        let _k = one();
        std::env::set_var("AG_PADTEST_XINPUT", "0x1000"); // (XINPUT_GAMEPAD_A: the bottom button)
        std::env::set_var("HOS_NO_SDL", "1");
        let dir = crate::util::TestDir::new("padcheck_pad");
        let mut c = Check::new(dir.path(), quiet());
        let r = c.read_all();
        assert_eq!(r.connected, 1);
        // (the defaults: B, "b", is the bottom button; A, "a", is the right one)
        assert_eq!(r.pad_sw[0], 1 << 1, "pressed: {}", sw_list(r.pad_sw[0]));
        assert_eq!(r.all_sw, 1 << 1);
        assert_eq!(c.summary(&r, true), "XInput 0 connected, SDL: off (HOS_NO_SDL)");
        std::env::remove_var("AG_PADTEST_XINPUT");
        std::env::remove_var("HOS_NO_SDL");
    }

    #[test]
    fn a_press_and_a_stick_move_are_logged_once() {
        let _k = one();
        std::env::set_var("AG_PADTEST_XINPUT", "0x1000,0,30000,0,0,0,0"); // (bottom button, left stick up)
        std::env::set_var("HOS_NO_SDL", "1");
        let said = std::sync::Arc::new(Mutex::new(Vec::<String>::new()));
        let log = said.clone();
        let dir = crate::util::TestDir::new("padcheck_press");
        let mut c = Check::new(dir.path(), Box::new(move |s: &str| log.lock().unwrap().push(s.to_string())));
        c.run_hidden(0.0);
        for _ in 0..3 {
            c.poll();
        }
        let lines = said.lock().unwrap().clone();
        let presses = lines.iter().filter(|l| l.contains("press B (XInput 0: bottom button)")).count();
        let moves = lines.iter().filter(|l| l.contains("left stick moved (XInput 0)")).count();
        assert_eq!(presses, 1, "{:#?}", lines);
        assert_eq!(moves, 1, "{:#?}", lines);
        assert_eq!(c.presses, 1);
        std::env::remove_var("AG_PADTEST_XINPUT");
        std::env::remove_var("HOS_NO_SDL");
    }

    #[test]
    fn scripted_keys_hold_the_controls_the_ini_binds_them_to() {
        let _k = one();
        std::env::set_var("AG_PADTEST_XINPUT", "off");
        std::env::set_var("AG_PADTEST_KEYS", "E"); // (the default key of A)
        std::env::set_var("HOS_NO_SDL", "1");
        let dir = crate::util::TestDir::new("padcheck_keys");
        let mut c = Check::new(dir.path(), quiet());
        let r = c.read_all();
        assert_eq!(r.key_vk[0], 'E' as i32);
        assert_eq!(r.key_sw, 1, "pressed: {}", sw_list(r.key_sw));
        assert_eq!(r.all_sw, 1);
        assert_eq!(c.summary(&r, true), "no controller found (XInput: none, SDL: off (HOS_NO_SDL))");
        std::env::remove_var("AG_PADTEST_XINPUT");
        std::env::remove_var("AG_PADTEST_KEYS");
        std::env::remove_var("HOS_NO_SDL");
    }

    #[test]
    fn the_ini_sets_the_controls_and_the_camera_inversion() {
        let _k = one();
        std::env::set_var("AG_PADTEST_XINPUT", "0x1000");
        std::env::set_var("HOS_NO_SDL", "1");
        let dir = crate::util::TestDir::new("padcheck_ini");
        crate::util::write_text(&dir.join(ini::FILE_NAME), "options_version=5\npad_b=-1\ninvert_camera_y=1\n");
        let mut c = Check::new(dir.path(), quiet());
        assert_eq!(c.opts.from_file, 1); // (only pad_b= is a control line)
        assert_eq!(c.opts.pad[1], -1);
        assert_eq!(ag_pad_option(17, 0), 1);
        let r = c.read_all();
        assert_eq!(r.pad_sw[0], 0, "the bottom button is unbound: {}", sw_list(r.pad_sw[0]));
        std::env::remove_var("AG_PADTEST_XINPUT");
        std::env::remove_var("HOS_NO_SDL");
    }

    #[test]
    fn the_live_text_says_what_was_found() {
        let _k = one();
        std::env::set_var("AG_PADTEST_XINPUT", "0x1000");
        std::env::set_var("HOS_NO_SDL", "1");
        let dir = crate::util::TestDir::new("padcheck_text");
        let mut c = Check::new(dir.path(), quiet());
        let r = c.read_all();
        let t = c.live_text(&r, true);
        assert!(t.starts_with("XInput 0 connected, SDL: off (HOS_NO_SDL)"), "{}", t);
        assert!(t.contains("Pressed now: B"), "{}", t);
        assert!(t.contains("Left stick: +0.00 +0.00"), "{}", t);
        assert!(c.live_text(&r, false).starts_with("Looking for controllers..."));
        std::env::remove_var("AG_PADTEST_XINPUT");
        std::env::remove_var("HOS_NO_SDL");
    }

    #[test]
    fn the_sdl_summary_names_the_controllers_sdl_opened() {
        let _k = one();
        std::env::set_var("AG_PADTEST_XINPUT", "off");
        std::env::set_var("HOS_NO_SDL", "1");
        let dir = crate::util::TestDir::new("padcheck_sdl_summary");
        let mut c = Check::new(dir.path(), quiet());
        let mut r = Reading::default();
        assert_eq!(c.sdl_summary(&r), "SDL: off (HOS_NO_SDL)");
        assert!(c.summary(&r, false).ends_with("SDL: off (HOS_NO_SDL))."), "{}", c.summary(&r, false));
        let saved = sdl_names();
        if let Ok(mut n) = SDL_NAMES.lock() {
            *n = vec!["DualSense".to_string(), "Xbox One Wireless".to_string()];
        }
        assert_eq!(sdl_names(), vec!["DualSense".to_string(), "Xbox One Wireless".to_string()]);
        c.sdl = Sdl::Running;
        c.sdl_why = String::new();
        r.sdl_n = 2;
        assert_eq!(c.sdl_summary(&r), "SDL: 2 controller(s) (DualSense; Xbox One Wireless)");
        if let Ok(mut n) = SDL_NAMES.lock() {
            *n = saved.clone();
        }
        assert_eq!(sdl_names(), saved);
        std::env::remove_var("AG_PADTEST_XINPUT");
        std::env::remove_var("HOS_NO_SDL");
    }
}
