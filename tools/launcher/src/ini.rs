//! afterglow_options.ini: read, edit and write it the way the game reads it (see ../ini_rules.md).
use std::{fs, io, io::Write, path::{Path, PathBuf}};

pub const FILE_NAME: &str = "afterglow_options.ini";

pub fn write_path(game: &Path) -> PathBuf {
    game.join("config").join(FILE_NAME)
}

pub fn read_path(game: &Path) -> PathBuf {
    let cfg = write_path(game);
    if cfg.is_file() {
        return cfg;
    }
    let legacy = game.join(FILE_NAME);
    if legacy.is_file() {
        return legacy;
    }
    cfg
}
pub const OPTIONS_VERSION: i32 = 6;

/// Numeric keys the launcher may set, with the range the game accepts (options_map.md).
pub const KEYS: &[(&str, i32, i32)] = &[
    ("quality_preset", 0, 5), ("window_mode", 0, 2), ("window_size", 0, 3), ("gpu_device", 0, 8),
    ("frame_generation", 0, 8), ("frame_pacing", 0, 1), ("present_mode", 0, 2), ("fps_limit", 0, 500),
    ("reverb", 0, 1), ("render_pct", 25, 100), ("upscaling", 0, 2), ("sharpness", 0, 100),
    ("handheld_profile", 0, 1), ("ultrawide", 0, 2), ("robust_buffers", 0, 2), ("fx_vignette", 0, 1),
    ("fx_ca", 0, 1), ("fx_dof", 0, 1), ("fx_motion_blur", 0, 1), ("fps_counter", 0, 1), ("game_speed", 0, 1),
    ("controller_in_background", 0, 1), ("mouse_camera", 0, 1), ("mouse_sensitivity", 10, 500),
    ("invert_mouse_vertical", 0, 1), ("invert_camera_x", 0, 1), ("invert_camera_y", 0, 1),
    ("layout_preset", 0, 3), ("controller_type", 0, 3), ("kbm_prompts", 0, 1), ("display_backend", 0, 2),
];

/// The lock the running game holds for its whole life (host/hos_main.c game_lock), beside the options ini.
pub const LOCK_NAME: &str = "afterglow.lock";

/// Rule 17: afterglow_options.ini is not written while a game runs in this game folder, i.e. holds its lock.
/// No lock file, or a free one: no game. The probe's own lock is dropped with the file at once.
pub fn game_running(game: &Path) -> bool {
    let Ok(f) = fs::File::open(write_path(game).with_file_name(LOCK_NAME)) else { return false };
    matches!(f.try_lock(), Err(fs::TryLockError::WouldBlock))
}

#[derive(Clone, Debug, PartialEq)]
enum Line {
    Kv(String, String),
    Raw(String),
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Ini {
    lines: Vec<Line>,
}

/// C atoi: leading blanks, optional sign, digits; anything else ends it.
pub fn atoi(s: &str) -> i32 {
    let s = s.trim_start();
    let (neg, rest) = match s.as_bytes().first() {
        Some(b'-') => (true, &s[1..]),
        Some(b'+') => (false, &s[1..]),
        _ => (false, s),
    };
    let mut v: i64 = 0;
    for b in rest.bytes().take_while(u8::is_ascii_digit) {
        v = (v * 10 + (b - b'0') as i64).min(i32::MAX as i64 + 1);
    }
    (if neg { -v } else { v }).clamp(i32::MIN as i64, i32::MAX as i64) as i32
}

impl Ini {
    pub fn parse(text: &str) -> Self {
        let lines = text
            .lines()
            .map(|l| match l.split_once('=') {
                Some((k, v)) => Line::Kv(k.to_string(), v.to_string()),
                None => Line::Raw(l.to_string()),
            })
            .collect();
        Ini { lines }
    }

    pub fn load(path: &Path) -> io::Result<Self> {
        match fs::read_to_string(path) {
            Ok(t) => Ok(Self::parse(&t)),
            Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(Self::default()),
            Err(e) => Err(e),
        }
    }

    /// The last occurrence wins, as in hos_ini_option and the menu.
    pub fn get(&self, key: &str) -> Option<&str> {
        self.lines.iter().rev().find_map(|l| match l {
            Line::Kv(k, v) if k == key => Some(v.as_str()),
            _ => None,
        })
    }

    pub fn get_int(&self, key: &str) -> Option<i32> {
        self.get(key).map(atoi)
    }

    /// Replaces the last occurrence in place and drops earlier ones; appends when absent.
    pub fn set(&mut self, key: &str, value: &str) {
        let mut last = None;
        for (i, l) in self.lines.iter().enumerate() {
            if matches!(l, Line::Kv(k, _) if k == key) {
                last = Some(i);
            }
        }
        match last {
            Some(idx) => {
                let mut i = 0;
                self.lines.retain_mut(|l| {
                    let keep = match l {
                        Line::Kv(k, v) if k == key => {
                            if i == idx {
                                *v = value.to_string();
                                true
                            } else {
                                false
                            }
                        }
                        _ => true,
                    };
                    i += 1;
                    keep
                });
            }
            None => self.lines.push(Line::Kv(key.to_string(), value.to_string())),
        }
    }

    /// A known key is checked against its range; frame_generation 1 is refused (the game reads it as 2).
    pub fn set_int(&mut self, key: &str, v: i32) -> Result<(), String> {
        if let Some(&(_, lo, hi)) = KEYS.iter().find(|(k, ..)| *k == key) {
            if v < lo || v > hi || (key == "frame_generation" && v == 1) {
                return Err(format!("{key}={v} is outside {lo}..={hi}"));
            }
        }
        self.set(key, &v.to_string());
        Ok(())
    }

    pub fn remove(&mut self, key: &str) {
        self.lines.retain(|l| !matches!(l, Line::Kv(k, _) if k == key));
    }

    /// None is Auto, which the game stores as no key at all.
    pub fn set_ultrawide(&mut self, mode: Option<i32>) -> Result<(), String> {
        match mode {
            None => Ok(self.remove("ultrawide")),
            Some(v) => self.set_int("ultrawide", v),
        }
    }

    /// The file's text: options_version=6 always, every other line as it was.
    pub fn render(&mut self) -> String {
        self.set("options_version", &OPTIONS_VERSION.to_string());
        let mut out = String::new();
        for l in &self.lines {
            match l {
                Line::Kv(k, v) => out.push_str(&format!("{k}={v}\n")),
                Line::Raw(r) => {
                    out.push_str(r);
                    out.push('\n');
                }
            }
        }
        out
    }

    /// Writes <path>.tmp, syncs it, then renames it over path (replaces on Windows too). Rule 17: running (the
    /// caller's game_running for the game folder) refuses and writes nothing.
    pub fn save_guarded(&mut self, path: &Path, running: bool) -> io::Result<()> {
        if running {
            return Err(io::Error::new(
                io::ErrorKind::Other,
                "the game is running: afterglow_options.ini is not written while it runs",
            ));
        }
        if let Some(dir) = path.parent().filter(|d| !d.as_os_str().is_empty()) {
            fs::create_dir_all(dir)?;
        }
        let mut tmp = path.as_os_str().to_owned();
        tmp.push(".tmp");
        let tmp = Path::new(&tmp);
        let text = self.render();
        let res = (|| {
            let mut f = fs::File::create(tmp)?;
            f.write_all(text.as_bytes())?;
            f.sync_all()
        })();
        if let Err(e) = res.and_then(|_| fs::rename(tmp, path)) {
            let _ = fs::remove_file(tmp);
            return Err(e);
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const GAME: &str = "quality_preset=0\nwindow_mode=0\nultrawide=1\noptions_version=6\nkbm_prompts=1\nsome_future_key=abc\npad_a=1\nkey_a=13,0\n";

    #[test]
    fn round_trip_keeps_kbm_prompts_and_unknown_keys() {
        let mut ini = Ini::parse(GAME);
        assert_eq!(ini.render(), GAME);
        assert_eq!(ini.get_int("kbm_prompts"), Some(1));
        assert_eq!(ini.get("some_future_key"), Some("abc"));
    }

    #[test]
    fn set_dedupes_in_place() {
        let mut ini = Ini::parse("a=1\nwindow_mode=0\nb=2\nwindow_mode=1\n");
        assert_eq!(ini.get_int("window_mode"), Some(1)); // last wins
        ini.set_int("window_mode", 2).unwrap();
        assert_eq!(ini.render(), "a=1\nb=2\nwindow_mode=2\noptions_version=6\n");
    }

    #[test]
    fn auto_removes_ultrawide() {
        let mut ini = Ini::parse(GAME);
        ini.set_ultrawide(None).unwrap();
        assert_eq!(ini.get("ultrawide"), None);
        assert!(!ini.render().contains("ultrawide"));
        ini.set_ultrawide(Some(2)).unwrap();
        assert_eq!(ini.get_int("ultrawide"), Some(2));
    }

    #[test]
    fn version_always_6_and_ranges_checked() {
        let mut ini = Ini::parse("options_version=3\n");
        assert!(ini.set_int("frame_generation", 1).is_err());
        assert!(ini.set_int("fps_limit", 501).is_err());
        assert!(ini.set_int("render_pct", 20).is_err());
        assert!(ini.set_int("display_backend", 3).is_err());
        ini.set_int("display_backend", 2).unwrap();
        assert_eq!(ini.get("display_backend"), Some("2"));
        ini.remove("display_backend");
        ini.set_int("fps_limit", 75).unwrap();
        assert_eq!(ini.render(), "options_version=6\nfps_limit=75\n");
    }

    #[test]
    fn atoi_matches_c() {
        assert_eq!(atoi("13,0"), 13);
        assert_eq!(atoi(" -1x"), -1);
        assert_eq!(atoi("abc"), 0);
        assert_eq!(atoi("99999999999"), i32::MAX);
    }

    #[test]
    fn save_is_atomic_and_round_trips() {
        let dir = &Path::new(env!("CARGO_MANIFEST_DIR")).join("target");
        fs::create_dir_all(dir).unwrap();
        let path = dir.join(FILE_NAME);
        let mut ini = Ini::parse(GAME);
        ini.set_int("sharpness", 30).unwrap();
        ini.save_guarded(&path, false).unwrap();
        assert!(!dir.join("afterglow_options.ini.tmp").exists());
        let back = Ini::load(&path).unwrap();
        assert_eq!(back.get_int("sharpness"), Some(30));
        assert_eq!(back.get_int("kbm_prompts"), Some(1));
        fs::remove_file(&path).unwrap();
    }

    #[test]
    fn refuses_to_save_while_the_game_runs() {
        let dir = &Path::new(env!("CARGO_MANIFEST_DIR")).join("target");
        fs::create_dir_all(dir).unwrap();
        let path = dir.join("afterglow_options_guard.ini");
        let _ = fs::remove_file(&path);
        let mut ini = Ini::parse(GAME);
        ini.set_int("sharpness", 30).unwrap();
        assert!(ini.save_guarded(&path, true).is_err());
        assert!(!path.exists());
        ini.save_guarded(&path, false).unwrap();
        assert!(path.is_file());
        fs::remove_file(&path).unwrap();
    }

    #[test]
    fn a_held_lock_is_a_running_game() {
        let keep = crate::util::TestDir::new("game_lock"); // (under the target dir, not /tmp)
        let game = keep.path().to_path_buf();
        assert!(!game_running(&game)); // (no lock file: a launcher alone, or no game yet)
        let lock = write_path(&game).with_file_name(LOCK_NAME);
        fs::create_dir_all(lock.parent().unwrap()).unwrap();
        let held = fs::OpenOptions::new().read(true).write(true).create(true).truncate(false).open(&lock).unwrap();
        assert!(!game_running(&game)); // (the file a finished game left: free)
        held.lock().unwrap(); // (a second handle, as the game holds it)
        assert!(game_running(&game));
        assert!(game_running(&game)); // (the probe released its own try)
        assert!(!game_running(&game.join("elsewhere"))); // (per folder)
        held.unlock().unwrap();
        assert!(!game_running(&game));
        held.lock().unwrap();
        drop(held); // (exit or crash: the OS drops it)
        // (a parallel test's fork holds a copy of the fd, and the lock, until it execs)
        assert!((0..100).any(|_| !game_running(&game) || { std::thread::sleep(std::time::Duration::from_millis(10)); false }));
        assert!(lock.is_file()); // (never unlinked)
    }
}
