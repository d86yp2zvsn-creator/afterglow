//! (afterglow) `config/launcher_env.txt` reader/writer: manages allowlisted game and launcher settings
//! the online tools' settings, NAME=VALUE, that a start passes on. Only HOS_, EDEN_NX2_, AG_, DUSK_ and RX_VK_ names,
//! plus RX_DEFERRED_SKIP, and never the launcher's own test switch.
use crate::cli::say;
use crate::layout::Layout;
use crate::util::{env, read_text, trim, write_text};

/// A line of launcher_env.txt; ok: NAME=VALUE it may set.
#[derive(Clone, Default)]
pub struct EnvLine {
    pub text: String,
    pub name: String,
    pub value: String,
    pub ok: bool,
}

pub fn env_only(n: &str) -> bool {
    n == "AG_LAUNCHER_NO_CONSOLE"
}

/// What launcher_env.txt may set: the game's and the online tools' names, and
/// the renderer's own switches (RX_VK_ and RX_DEFERRED_SKIP: the Advanced tab writes those).
pub fn passed_name(n: &str) -> bool {
    n == "RX_DEFERRED_SKIP" || ["HOS_", "EDEN_NX2_", "AG_", "DUSK_", "RX_VK_"].iter().any(|p| n.starts_with(p))
}

fn read_env_text(l: &Layout) -> Option<String> {
    if let Some(t) = read_text(&l.env_file) {
        return Some(t);
    }
    let legacy = l.user.join("launcher_env.txt");
    if !l.user.as_os_str().is_empty() && legacy != l.env_file {
        return read_text(&legacy);
    }
    None
}

pub fn env_file_lines(l: &Layout) -> Vec<EnvLine> {
    let mut v = Vec::new();
    let Some(text) = read_env_text(l) else {
        return v;
    };
    for raw in text.split_terminator('\n') {
        let mut line = raw.to_string();
        while line.ends_with('\r') || line.ends_with(' ') {
            line.pop();
        }
        let mut e = EnvLine { text: line.clone(), ..Default::default() };
        line = line.trim_start_matches([' ', '\t']).to_string();
        if !line.is_empty() && !line.starts_with('#') {
            if let Some(rest) = line.strip_prefix("set ") {
                line = rest.to_string();
            }
            let eq = line.find('=');
            e.name = match eq {
                None => line.clone(),
                Some(i) => trim(&line[..i]),
            };
            e.ok = eq.is_some() && passed_name(&e.name) && !env_only(&e.name);
            if e.ok {
                e.value = line[eq.unwrap() + 1..].to_string();
            }
        }
        v.push(e);
    }
    v
}

pub fn apply_env_file(l: &Layout) {
    for e in env_file_lines(l) {
        if e.name.is_empty() {
            continue; // (empty lines and # comments)
        }
        if !e.ok {
            say(
                l,
                &format!(
                    "launcher_env.txt: '{}' left out ({})",
                    e.name,
                    if env_only(&e.name) {
                        "a test switch: only the launcher's own environment sets it"
                    } else {
                        "only NAME=VALUE with HOS_, EDEN_NX2_, AG_, DUSK_, RX_VK_ or RX_DEFERRED_SKIP names"
                    }
                ),
            );
            continue;
        }
        if e.value.is_empty() {
            std::env::remove_var(&e.name);
        } else {
            std::env::set_var(&e.name, &e.value);
        }
        // (names only: values may be passes)
        say(l, &format!("launcher_env.txt: {} {}", e.name, if e.value.is_empty() { "removed" } else { "set" }));
    }
}

/// A setting as a start will have it: launcher_env.txt's (the last line naming it), else the launcher's environment.
pub fn setting(l: &Layout, name: &str) -> String {
    let lines = env_file_lines(l);
    match lines.iter().rev().find(|e| e.ok && e.name == name) {
        Some(e) => e.value.clone(),
        None => env(name),
    }
}

/// launcher_env.txt without its lines naming NAME (no `NAME=` left behind: an empty value is not the same as absent).
pub fn forget(l: &Layout, name: &str) -> bool {
    let mut text = String::new();
    let mut dropped = false;
    for e in env_file_lines(l) {
        if e.name == name {
            dropped = true;
            continue;
        }
        text.push_str(&e.text);
        text.push_str("\r\n");
    }
    if !dropped {
        return true;
    }
    write_text(&l.env_file, &text)
}

/// launcher_env.txt with NAME=value instead of its lines naming NAME (the window's remembered choice).
pub fn remember(l: &Layout, name: &str, value: &str) -> bool {
    let mut text = String::new();
    for e in env_file_lines(l) {
        if e.name != name {
            text.push_str(&e.text);
            text.push_str("\r\n");
        }
    }
    write_text(&l.env_file, &format!("{}{}={}\r\n", text, name, value))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    fn bundle(tag: &str, text: &str) -> Layout {
        let keep = crate::util::TestDir::new(&format!("envfile_{}", tag)); // (under the target dir, not /tmp)
        let dir = keep.path().to_path_buf();
        std::mem::forget(keep); // (the test's layout points into it: it goes with the test's own remove_dir_all)
        std::fs::create_dir_all(dir.join("user")).unwrap();
        std::fs::write(dir.join("user").join("launcher_env.txt"), text).unwrap();
        let mut l = Layout::default();
        l.root = dir.clone();
        l.user = dir.join("user");
        l.env_file = l.user.join("launcher_env.txt");
        l
    }

    #[test]
    fn sdl_display_names_are_never_passed_through() {
        assert!(!passed_name("SDL_VIDEODRIVER"));
        assert!(!passed_name("SDL_VIDEO_DRIVER"));
        let l = bundle("sdl", "SDL_VIDEODRIVER=wayland\nSDL_VIDEO_DRIVER=x11\n");
        let lines = env_file_lines(&l);
        assert_eq!(lines.len(), 2);
        assert!(!lines[0].ok && !lines[1].ok);
    }

    #[test]
    fn what_may_be_set() {
        let l = bundle("a", "# a comment\nHOS_CRASH_REPORT=0\nset AG_GAME_LOG=0\nAG_LAUNCHER_NO_CONSOLE=1\nOTHER=1\nnoequals\n  DUSK_X = 2 \nRX_VK_PRECOMPILE=1\n");
        let lines = env_file_lines(&l);
        assert_eq!(lines.len(), 8);
        assert_eq!(lines[1].name, "HOS_CRASH_REPORT");
        assert!(lines[1].ok);
        assert_eq!(lines[1].value, "0");
        assert_eq!(lines[2].name, "AG_GAME_LOG"); // ("set " dropped)
        assert!(lines[2].ok);
        assert_eq!(lines[3].name, "AG_LAUNCHER_NO_CONSOLE");
        assert!(!lines[3].ok); // (the launcher's own test switch)
        assert!(!lines[4].ok); // (not a name the game reads)
        assert_eq!(lines[5].name, "noequals");
        assert!(!lines[5].ok); // (no '=')
        assert_eq!(lines[6].name, "DUSK_X"); // (spaces around the name)
        assert_eq!(lines[6].value, " 2"); // (the value as written after '=')
        assert_eq!(lines[7].name, "RX_VK_PRECOMPILE");
        assert!(lines[7].ok); // (the renderer's own switch: the Advanced tab writes it)
        assert_eq!(lines[0].text, "# a comment");
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn rx_deferred_skip_is_passed_but_other_rx_names_are_not() {
        assert!(passed_name("RX_DEFERRED_SKIP"));
        assert!(!passed_name("RX_DEFERRED_SKIP_EXTRA"));
        assert!(!passed_name("RX_OTHER"));
        let l = bundle("rx_deferred", "RX_DEFERRED_SKIP=0\nRX_DEFERRED_SKIP=1\nRX_UNKNOWN=1\n");
        let lines = env_file_lines(&l);
        assert_eq!(lines.len(), 3);
        assert!(lines[0].ok);
        assert_eq!(lines[0].value, "0");
        assert!(lines[1].ok);
        assert_eq!(lines[1].value, "1");
        assert!(!lines[2].ok); // (unknown RX_* names stay rejected)
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn the_last_line_naming_it_wins() {
        let l = bundle("b", "HOS_X=1\nHOS_X=2\n");
        assert_eq!(setting(&l, "HOS_X"), "2");
        assert_eq!(setting(&l, "HOS_NONE"), "");
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn remember_rewrites_the_lines_naming_it() {
        let l = bundle("c", "HOS_X=1\n# keep\nAG_ONLINE=standin\n");
        assert!(remember(&l, "AG_ONLINE", "package"));
        let text = std::fs::read_to_string(&l.env_file).unwrap();
        assert_eq!(text, "HOS_X=1\r\n# keep\r\nAG_ONLINE=package\r\n");
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn forget_removes_the_lines_and_leaves_no_empty_value() {
        let l = bundle("f", "HOS_X=1\r\nHOS_VSYNC_HZ=75\r\n# keep\r\nHOS_VSYNC_HZ=90\r\n");
        assert!(forget(&l, "HOS_VSYNC_HZ"));
        let text = std::fs::read_to_string(&l.env_file).unwrap();
        assert_eq!(text, "HOS_X=1\r\n# keep\r\n");
        assert!(!text.contains("HOS_VSYNC_HZ"), "{text}");
        assert!(forget(&l, "HOS_VSYNC_HZ")); // (nothing left: still fine)
        assert_eq!(std::fs::read_to_string(&l.env_file).unwrap(), text);
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn utf16_and_a_byte_order_mark() {
        let l = bundle("d", "\u{feff}HOS_A=1\n");
        assert_eq!(env_file_lines(&l)[0].name, "HOS_A");
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn reads_legacy_user_env_file_when_config_is_absent() {
        let mut l = bundle("legacy", "HOS_Z=old\n");
        l.env_file = l.root.join("config").join("launcher_env.txt");
        assert_eq!(setting(&l, "HOS_Z"), "old");
        assert!(remember(&l, "AG_ONLINE", "package"));
        assert!(l.env_file.is_file());
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn a_path_that_is_not_there() {
        let mut l = Layout::default();
        l.env_file = PathBuf::from("/nonexistent/launcher_env.txt");
        assert!(env_file_lines(&l).is_empty());
        assert_eq!(setting(&l, "HOS_X"), env("HOS_X"));
    }
}
