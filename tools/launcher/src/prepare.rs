//! Whether the game's shaders are prepared: what its last `--prepare-shaders` left beside it (afterglow_prepared.txt, written by
//! gpu/vk/vk_draw.cpp `prepared_mark`) against the game folder's shader archives, the renderer and the settings now.
use crate::layout::Layout;
use std::collections::BTreeMap;
use std::path::Path;
use std::time::UNIX_EPOCH;

/// The Advanced switch that leaves the GPU driver's part out (read by `warm_run`).
pub const SKIP_WARM_KEY: &str = "RX_VK_NO_WARM_LIBRARIES";
/// gpu/vk/shader_archive.cpp `kVersion`.
const READER_VERSION: u32 = 1;
/// What a stopped run leaves half written.
const LEFTOVERS: [&str; 3] = ["afterglow_prepared.bin.warming", "afterglow_stages.bin.part", "afterglow_shaders.bin.part"];

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Preload {
    #[default]
    NotPreloaded,
    Ready,
    NeedsUpdate,
}

impl Preload {
    pub fn label(self) -> &'static str {
        match self {
            Preload::NotPreloaded => "Not preloaded",
            Preload::Ready => "Ready",
            Preload::NeedsUpdate => "Needs update",
        }
    }
}

fn seconds(m: &std::fs::Metadata) -> i64 {
    m.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map_or(0, |d| d.as_secs() as i64)
}

/// gpu/vk/shader_archive.cpp `stamp_of`: FNV-1a over the reader's version, then each archive's name, size and time.
pub fn archives_stamp(romfs: &Path) -> u64 {
    let mut list: Vec<(String, u64, i64)> = std::fs::read_dir(romfs.join("shader"))
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|e| {
            let name = e.file_name().into_string().ok()?;
            let low = name.to_ascii_lowercase();
            let meta = std::fs::metadata(e.path()).ok().filter(|m| m.is_file())?;
            (low.ends_with(".shaderbnd.dcx") || low.ends_with(".shaderbdlebnd.dcx")).then(|| (name, meta.len(), seconds(&meta)))
        })
        .collect();
    if list.is_empty() {
        return 0;
    }
    list.sort();
    let mut h: u64 = 0xcbf29ce484222325;
    let mut add = |bytes: &[u8]| bytes.iter().for_each(|b| h = (h ^ u64::from(*b)).wrapping_mul(0x100000001b3));
    add(&READER_VERSION.to_le_bytes());
    for (name, size, time) in &list {
        add(name.as_bytes());
        add(&[0]);
        add(&size.to_le_bytes());
        add(&time.to_le_bytes());
    }
    h.max(1)
}

/// afterglow_env.txt as the game reads it at its start (host/hos_main.c `load_afterglow_env`), over all the rest.
fn apply_game_env(l: &Layout, env: &mut BTreeMap<String, String>) {
    let text = match env.get("HOS_ENV_FILE").filter(|p| !p.is_empty()) {
        Some(p) => crate::util::read_text(&l.game.join(p)),
        None => ["config/afterglow_env.txt", "afterglow_env.txt"].iter().map(|n| l.game.join(n)).find(|p| p.exists()).and_then(|p| crate::util::read_text(&p)),
    };
    for line in text.unwrap_or_default().lines().map(|x| x.trim_start_matches('\u{feff}').trim_matches([' ', '\t', '\r'])).filter(|x| !x.starts_with('#')) {
        let Some((name, value)) = line.split_once('=').filter(|(n, _)| !n.is_empty()) else { continue };
        if value.is_empty() && cfg!(windows) {
            env.remove(name);   // (what _putenv does with it; setenv keeps it, empty)
        } else {
            env.insert(name.to_string(), value.to_string());
        }
    }
}

/// The environment a start will have: this process's, Fast mode's, launcher_env.txt's, then afterglow_env.txt's.
fn start_env(l: &Layout) -> BTreeMap<String, String> {
    let mut env: BTreeMap<String, String> =
        std::env::vars_os().filter_map(|(k, v)| Some((k.into_string().ok()?, v.into_string().ok()?))).collect();
    for (k, v) in crate::fast::settings(l) {
        env.entry(k.to_string()).or_insert_with(|| v.to_string());
    }
    for e in crate::envfile::env_file_lines(l).into_iter().filter(|e| e.ok && !e.name.is_empty()) {
        if e.value.is_empty() {
            env.remove(&e.name);
        } else {
            env.insert(e.name, e.value);
        }
    }
    apply_game_env(l, &mut env);
    env
}

/// The mark's text against what a start finds now.
fn judge(mark: &str, archives: u64, renderer: &str, env: &BTreeMap<String, String>) -> Preload {
    let field = |name: &str| mark.lines().filter_map(|x| x.split_once('=')).filter(|(k, _)| *k == name).map(|(_, v)| v.trim()).last();
    let Some(have) = field("archives").and_then(|v| u64::from_str_radix(v, 16).ok()) else {
        return Preload::NotPreloaded;
    };
    let mut then: Vec<String> = mark.lines().filter_map(|x| x.strip_prefix("knob=")).map(str::to_string).collect();
    // (a name ending in "=" is one whole name, the others are how names begin)
    let knobs: Vec<&str> = mark.lines().find_map(|x| x.strip_prefix("knobs=")).unwrap_or("").split(',').filter(|k| !k.is_empty()).collect();
    let mut now: Vec<String> =
        env.iter().map(|(k, v)| format!("{k}={v}")).filter(|e| knobs.iter().any(|k| e.starts_with(k))).collect();
    then.sort();
    now.sort();
    // (-1: the driver's part was switched off, and is wanted now)
    let skipped = field("libraries") == Some("-1");
    let skip = env.get(SKIP_WARM_KEY).is_some_and(|v| !matches!(v.trim(), "" | "0"));
    let same = (archives == 0 || have == archives) && field("renderer").is_none_or(|r| r == renderer) && then == now && (!skipped || skip);
    // (stale: what the last start that looked found, 0: it fits again; partial: a run that did not get to its end)
    if same && matches!(field("stale"), None | Some("0")) && field("partial") != Some("1") {
        Preload::Ready
    } else {
        Preload::NeedsUpdate
    }
}

/// Whether the shaders of this game are prepared for its next start.
pub fn status(l: &Layout) -> Preload {
    let Ok(mark) = std::fs::read_to_string(l.game.join("afterglow_prepared.txt")) else {
        return Preload::NotPreloaded;
    };
    let renderer = std::fs::metadata(l.game.join(crate::layout::vk_name()))
        .map(|m| format!("{}:{}", m.len(), seconds(&m)))
        .unwrap_or_else(|_| "-".to_string());
    judge(&mark, archives_stamp(&l.romfs), &renderer, &start_env(l))
}

/// After a run this launcher stopped: its lock and its half-written files, so the next one does not take it for a crash.
pub fn clean_after_cancel(l: &Layout) {
    for name in LEFTOVERS {
        let _ = std::fs::remove_file(l.game.join(name));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mark(extra: &str) -> String {
        format!("archives=00000000000000aa\ntranslator=1\ndriver=1:2:3\nrenderer=5:6\nlibraries=9\nknobs=RX_VK_GP,EDEN_X=\n{extra}")
    }

    fn env(of: &[(&str, &str)]) -> BTreeMap<String, String> {
        of.iter().map(|(k, v)| (k.to_string(), v.to_string())).collect()
    }

    #[test]
    fn ready_only_for_the_same_archives_renderer_and_settings() {
        let none = env(&[("PATH", "x"), ("EDEN_XY", "1")]);
        assert_eq!(judge(&mark(""), 0xaa, "5:6", &none), Preload::Ready);
        assert_eq!(judge(&mark(""), 0xab, "5:6", &none), Preload::NeedsUpdate, "another game version");
        assert_eq!(judge(&mark(""), 0xaa, "5:7", &none), Preload::NeedsUpdate, "another renderer");
        assert_eq!(judge(&mark("stale=1\n"), 0xaa, "5:6", &none), Preload::NeedsUpdate, "a start found another driver");
        assert_eq!(judge(&mark("stale=2\n"), 0xaa, "5:6", &none), Preload::NeedsUpdate, "the driver does not take the libraries");
        assert_eq!(judge(&mark("stale=1\nstale=0\n"), 0xaa, "5:6", &none), Preload::Ready, "and a later one the same again");
        assert_eq!(judge(&mark("partial=1\n"), 0xaa, "5:6", &none), Preload::NeedsUpdate, "stopped before its end");
        assert_eq!(judge("", 0xaa, "5:6", &none), Preload::NotPreloaded);
        let on = env(&[("RX_VK_GP_SPLIT", "1")]);
        assert_eq!(judge(&mark(""), 0xaa, "5:6", &on), Preload::NeedsUpdate, "a setting that changes the translation");
        assert_eq!(judge(&mark("knob=RX_VK_GP_SPLIT=1\n"), 0xaa, "5:6", &on), Preload::Ready);
        assert_eq!(judge(&mark("knob=RX_VK_GP_SPLIT=1\n"), 0xaa, "5:6", &none), Preload::NeedsUpdate);
    }

    #[test]
    fn a_skipped_driver_part_is_ready_only_while_it_is_skipped() {
        let off = mark("").replace("libraries=9", "libraries=-1");
        assert_eq!(judge(&off, 0xaa, "5:6", &env(&[(SKIP_WARM_KEY, "1")])), Preload::Ready);
        assert_eq!(judge(&off, 0xaa, "5:6", &env(&[])), Preload::NeedsUpdate);
        let unsupported = mark("").replace("libraries=9", "libraries=0");
        assert_eq!(judge(&unsupported, 0xaa, "5:6", &env(&[])), Preload::Ready);
    }

    #[test]
    fn the_games_own_env_file_counts_and_a_setting_put_back_is_ready_again() {
        let dir = crate::util::TestDir::new("prepare_env");
        let mut l = Layout { game: dir.path().to_path_buf(), romfs: dir.path().join("romfs"), ..Layout::default() };
        l.env_file = dir.path().join("launcher_env.txt");
        std::fs::create_dir_all(dir.path().join("config")).unwrap();
        let mark = |knob: &str| std::fs::write(dir.path().join("afterglow_prepared.txt"), format!("archives=1\nrenderer=-\nlibraries=2\nknobs=RX_VK_TESTED\n{knob}")).unwrap();
        let beside = dir.path().join("afterglow_env.txt");
        mark("knob=RX_VK_TESTED=2\n");
        assert_eq!(status(&l), Preload::NeedsUpdate);
        std::fs::write(&l.env_file, "RX_VK_TESTED=1\n").unwrap();
        std::fs::write(&beside, "\u{feff}RX_VK_TESTED=2 \r\n# notes\r\nnothing\r\n").unwrap();
        assert_eq!(status(&l), Preload::Ready, "BOM on non-comment first line is stripped");
        std::fs::write(&beside, "\u{feff}# notes\r\n  RX_VK_TESTED=2 \r\nnothing\r\n").unwrap();
        assert_eq!(status(&l), Preload::Ready, "it is read last");
        std::fs::write(dir.path().join("config/afterglow_env.txt"), "RX_VK_TESTED=3\n").unwrap();
        assert_eq!(status(&l), Preload::NeedsUpdate, "the one in config is the one read");
        std::fs::remove_file(dir.path().join("config/afterglow_env.txt")).unwrap();
        assert_eq!(status(&l), Preload::Ready, "put back");
        std::fs::write(dir.path().join("other.txt"), "RX_VK_TESTED=4\n").unwrap();
        std::fs::write(&l.env_file, "HOS_ENV_FILE=other.txt\n").unwrap();
        assert_eq!(status(&l), Preload::NeedsUpdate, "HOS_ENV_FILE instead of either");
    }

    #[test]
    fn the_status_follows_the_files_and_a_cancel_leaves_no_lock() {
        let dir = crate::util::TestDir::new("prepare_status");
        let mut l = Layout { game: dir.path().to_path_buf(), romfs: dir.path().join("romfs"), ..Layout::default() };
        l.env_file = dir.path().join("launcher_env.txt");
        std::fs::create_dir_all(l.romfs.join("shader")).unwrap();
        assert_eq!(archives_stamp(&l.romfs), 0);
        std::fs::write(l.romfs.join("shader/one.shaderbnd.dcx"), b"1").unwrap();
        std::fs::write(l.romfs.join("shader/notes.txt"), b"1").unwrap();
        let stamp = archives_stamp(&l.romfs);
        assert_ne!(stamp, 0);
        assert_eq!(status(&l), Preload::NotPreloaded);
        std::fs::write(dir.path().join("afterglow_prepared.txt"), format!("archives={stamp:016x}\nrenderer=-\nlibraries=2\nknobs=\n")).unwrap();
        assert_eq!(status(&l), Preload::Ready);
        std::fs::write(l.romfs.join("shader/two.ShaderBdleBnd.dcx"), b"22").unwrap();
        assert_ne!(archives_stamp(&l.romfs), stamp);
        assert_eq!(status(&l), Preload::NeedsUpdate);
        for name in LEFTOVERS {
            std::fs::write(dir.path().join(name), b"x").unwrap();
        }
        clean_after_cancel(&l);
        assert!(LEFTOVERS.iter().all(|n| !dir.path().join(n).exists()));
        assert!(dir.path().join("afterglow_prepared.txt").exists());
    }
}
