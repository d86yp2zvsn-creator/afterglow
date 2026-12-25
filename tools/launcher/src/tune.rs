//! Tuning: the game compiled again with a profile of the player's own play (docs/OPTIONS.md, "Tuning the game for your
//! PC"). Record builds a game that counts what runs, Apply builds one from those counts, Reset goes back. Everything
//! stays in `<game>/pgo`; the builds are the converter's (`converter::PgoMode`) or build.py's (`AFTERGLOW_PGO_*`).
use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::sync::Mutex;

use serde_json::Value;

use crate::layout::Layout;
use crate::util::{is_file, show};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Action {
    Record,
    Apply,
    Reset,
}

impl Action {
    pub fn parse(flag: &str) -> Option<Action> {
        match flag {
            "--tune-record" => Some(Action::Record),
            "--tune-apply" => Some(Action::Apply),
            "--tune-reset" => Some(Action::Reset),
            _ => None,
        }
    }

    /// What to say once it is done.
    pub fn done(self) -> &'static str {
        match self {
            Action::Record => "Recording: play as usual for a while (it runs slower), then apply the profile.",
            Action::Apply => "The game is tuned with your profile.",
            Action::Reset => "The game is untuned again and the recorded profiles are removed.",
        }
    }
}

/// How the game in the folder was built.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Built {
    #[default]
    Untuned,
    Recording,
    Tuned,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Status {
    pub built: Built,
    /// Recorded .profraw files waiting for Apply.
    pub profiles: usize,
    /// Why this setup cannot record or apply a profile.
    pub blocked: Option<String>,
}

pub fn dir(game: &Path) -> PathBuf {
    game.join("pgo")
}

pub fn profile_path(game: &Path) -> PathBuf {
    dir(game).join("tuned.profdata")
}

/// What the recording build was made from: the converter's lift, or a copy of build.py's afterglow.build.json.
pub fn record_file(game: &Path) -> PathBuf {
    dir(game).join("record.json")
}

/// The recorded profiles; a run closed before its first write leaves an empty file, which does not count.
pub fn profiles(game: &Path) -> Vec<PathBuf> {
    let Ok(rd) = std::fs::read_dir(dir(game)) else { return Vec::new() };
    let mut v: Vec<PathBuf> = rd
        .flatten()
        .filter(|e| {
            let n = e.file_name().to_string_lossy().into_owned();
            n.starts_with("pgo-") && n.ends_with(".profraw") && e.metadata().is_ok_and(|m| m.len() > 0)
        })
        .map(|e| e.path())
        .collect();
    v.sort();
    v
}

fn json_file(p: &Path) -> Option<Value> {
    serde_json::from_str(&std::fs::read_to_string(p).ok()?).ok()
}

fn lift_in(v: &Value) -> Option<&Value> {
    v.get("lift").or_else(|| v.get("gen"))
}

/// The lift the recording build was made from.
pub fn recorded_on(game: &Path) -> Option<Value> {
    json_file(&record_file(game)).as_ref().and_then(lift_in).cloned()
}

/// A recording build is in place: profiles from another lift go, those from this one count on.
pub fn start_recording(game: &Path, from: &Value) -> Result<(), String> {
    let d = dir(game);
    if recorded_on(game).as_ref() != lift_in(from) {
        for p in profiles(game) {
            std::fs::remove_file(&p).map_err(|e| format!("cannot remove {}: {e}", show(&p)))?;
        }
    }
    let file = record_file(game);
    std::fs::create_dir_all(&d)
        .and_then(|_| std::fs::write(&file, from.to_string()))
        .map_err(|e| format!("cannot write {}: {e}", show(&file)))
}

/// Removes every recorded and merged profile.
pub fn forget(game: &Path) -> Result<(), String> {
    match std::fs::remove_dir_all(dir(game)) {
        Err(e) if e.kind() != std::io::ErrorKind::NotFound => Err(format!("cannot remove {}: {e}", show(&dir(game)))),
        _ => Ok(()),
    }
}

/// How build.py built the game in `work`, from its afterglow.build.json. A profile that is not this module's is a
/// developer's own (AFTERGLOW_PGO_USE), so it counts as untuned.
pub fn built_by_script(work: &Path) -> Built {
    let knobs = json_file(&work.join("afterglow.build.json"));
    let knobs = knobs.as_ref().and_then(|v| v.get("knobs")).and_then(Value::as_str).unwrap_or_default();
    if knobs.contains("PGO instrumented") {
        Built::Recording
    } else if knobs.contains(&format!("PGO profile {}", show(&profile_path(work)))) {
        Built::Tuned
    } else {
        Built::Untuned
    }
}

fn built_by_converter(game: &Path) -> Built {
    let st = crate::converter::load_state(game);
    match st.get("pgo").and_then(|p| p.get("mode")).and_then(Value::as_str) {
        Some("record") => Built::Recording,
        Some("use") => Built::Tuned,
        _ => Built::Untuned,
    }
}

/// The converter bundle that builds this game; None: build.py does.
fn bundle_dir(l: &Layout) -> Option<PathBuf> {
    if l.tool.as_os_str().is_empty() { None } else { crate::converter::resolve_bundle(&l.tool) }
}

pub fn built(l: &Layout) -> Built {
    if bundle_dir(l).is_some() { built_by_converter(&l.game) } else { built_by_script(&l.game) }
}

/// The lift `gen` recorded in `afterglow.build.json`, if present.
pub fn current_script_gen(work: &Path) -> Option<Value> {
    json_file(&work.join("afterglow.build.json")).as_ref().and_then(lift_in).cloned()
}

/// Sync `record.json` after any build.py build that produced a PGO-instrumented binary.
pub fn sync_recording_build(work: &Path) {
    if let Some(made) = json_file(&work.join("afterglow.build.json")) {
        let knobs = made.get("knobs").and_then(Value::as_str).unwrap_or_default();
        if knobs.contains("PGO instrumented") {
            let _ = start_recording(work, &made);
        }
    }
}

/// Whether recorded profiles belong to the current lift (so Apply will accept them).
fn profiles_match_lift(l: &Layout) -> bool {
    let Some(rec) = recorded_on(&l.game) else { return true };
    if let Some(d) = bundle_dir(l) {
        if let Ok(b) = crate::converter::Bundle::load(&d) {
            return rec == b.lift_sig();
        }
    } else if let Some(cur) = current_script_gen(&l.game) {
        return rec == cur;
    }
    true
}

pub fn status(l: &Layout) -> Status {
    let blocked = if l.use_game_lib() {
        Some("AG_GAME_LIB=1 starts the game library, which is not tuned".to_string())
    } else {
        bundle_dir(l).map(|d| match crate::converter::Bundle::load(&d) {
            Ok(b) => crate::converter::tuning_unavailable(&b).map(str::to_string),
            Err(e) => Some(e),
        }).unwrap_or_default()
    };
    let count = if profiles_match_lift(l) { profiles(&l.game).len() } else { 0 };
    Status { built: built(l), profiles: count, blocked }
}

/// The AFTERGLOW_PGO_* a build.py run gets: `want`, or what the game in `work` has, so a rebuild keeps its tuning.
/// Variables of the player's own win.
pub fn script_env(work: &Path, want: Option<Built>) -> Vec<(OsString, OsString)> {
    let own = |k: &str| std::env::var_os(k).is_some_and(|v| !v.is_empty());
    if own("AFTERGLOW_PGO_GEN") || own("AFTERGLOW_PGO_USE") {
        return Vec::new();
    }
    let profile = profile_path(work);
    match want.unwrap_or_else(|| built_by_script(work)) {
        Built::Recording => vec![("AFTERGLOW_PGO_GEN".into(), "1".into())],
        Built::Tuned if want.is_some() || is_file(&profile) => {
            let mut env = vec![("AFTERGLOW_PGO_USE".into(), profile.into_os_string())];
            if want.is_none() {   // (after another lift the profile still fits the functions that did not change)
                env.push(("AFTERGLOW_PGO_STALE_OK".into(), "1".into()));
            }
            env
        }
        _ => Vec::new(),
    }
}

/// LLVM_PROFILE_FILE of a start. The game runs in its own folder, so a folder name the profile runtime would misread
/// (`%` is its pattern sign, and Windows gives it the ANSI name) is left out.
fn profile_file(game: &Path) -> String {
    let p = show(&dir(game));
    let name = "pgo-%p.profraw";
    if p.is_ascii() && !p.contains('%') {
        show(&dir(game).join(name))
    } else {
        format!("pgo/{name}")
    }
}

/// What this launcher set itself, so a start after Apply or Reset takes it back.
static SET: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());

/// The variables a start of this game needs: only a recording build has any.
fn play_env(l: &Layout) -> Vec<(&'static str, String)> {
    if built(l) != Built::Recording {
        return Vec::new();
    }
    vec![("LLVM_PROFILE_FILE", profile_file(&l.game)), ("HOS_PGO_WRITE", "30".to_string())]
}

/// Before a start: a recording build writes its profiles into `<game>/pgo`. Returns the line for the log.
pub fn apply(l: &Layout) -> Option<String> {
    let mut set = SET.lock().unwrap_or_else(|e| e.into_inner());
    for k in set.drain(..) {
        std::env::remove_var(k);
    }
    let vars = play_env(l);
    if vars.is_empty() {
        return None;
    }
    for (k, v) in vars {
        if std::env::var_os(k).is_none() {
            std::env::set_var(k, v);
            set.push(k);
        }
    }
    Some(format!(
        "Tuning: this game records a profile while you play, into {}",
        std::env::var("LLVM_PROFILE_FILE").unwrap_or_default()
    ))
}

/// A run that is no play (shader preparation, a server check) must not count as a recorded profile.
pub fn no_profile(l: &Layout, cmd: &mut std::process::Command) {
    if built(l) == Built::Recording {
        cmd.env("LLVM_PROFILE_FILE", if cfg!(windows) { "NUL" } else { "/dev/null" });
    }
}

/// --tune-record, --tune-apply, --tune-reset without a window.
pub fn run(l: &Layout, a: &crate::cli::Args, action: Action) -> i32 {
    use crate::cli::say;
    use crate::ui::backend::{channel, Event, LiveBackend};
    if crate::ini::game_running(&l.game) {
        say(l, "Tuning: the game is running: close it first.");
        return 1;
    }
    if l.use_game_lib() && action != Action::Reset {
        say(l, "Tuning: AG_GAME_LIB=1 starts the game library, which is not tuned.");
        return 1;
    }
    if bundle_dir(l).is_some() {
        return crate::ops::convert(l, a);
    }
    let backend = LiveBackend::new(a.clone());
    if a.simulate {
        say(l, &format!("Tuning: would build into {} (simulate: nothing is built)", show(&l.game)));
        return 0;
    }
    let (tx, rx) = channel();
    let worker = std::thread::spawn(move || backend.run_tune(tx, action));
    let mut code = 1;
    for ev in rx {
        match ev {
            Event::Log(line) => println!("{line}"),
            Event::Done { ok, heading, detail } => {
                println!("{heading}{}", if detail.is_empty() { String::new() } else { format!(": {detail}") });
                code = if ok { 0 } else { 1 };
            }
            _ => {}
        }
    }
    let _ = worker.join();
    code
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn layout(tag: &str) -> (crate::util::TestDir, Layout) {
        let d = crate::util::TestDir::new(&format!("tune_{tag}"));
        let mut l = Layout::default();
        l.game = d.path().to_path_buf();
        l.env_file = d.path().join("launcher_env.txt");
        (d, l)
    }

    fn put(p: PathBuf, text: &str) {
        std::fs::create_dir_all(p.parent().unwrap()).unwrap();
        std::fs::write(p, text).unwrap();
    }

    #[test]
    fn only_finished_recordings_count() {
        let (_d, l) = layout("count");
        assert!(profiles(&l.game).is_empty());
        for (n, t) in [("pgo-1.profraw", "x"), ("pgo-2.profraw", ""), ("tuned.profdata", "x"), ("pgo-3.profraw", "y")] {
            put(dir(&l.game).join(n), t);
        }
        assert_eq!(profiles(&l.game).len(), 2);
        assert_eq!(status(&l), Status { built: Built::Untuned, profiles: 2, blocked: None });
    }

    #[test]
    fn a_recording_of_another_lift_starts_over() {
        let (_d, l) = layout("lift");
        start_recording(&l.game, &json!({"lift": "A"})).unwrap();
        put(dir(&l.game).join("pgo-1.profraw"), "x");
        start_recording(&l.game, &json!({"lift": "A"})).unwrap();
        assert_eq!((profiles(&l.game).len(), recorded_on(&l.game)), (1, Some(json!("A"))));
        start_recording(&l.game, &json!({"gen": "B", "knobs": "PGO instrumented"})).unwrap();
        assert_eq!((profiles(&l.game).len(), recorded_on(&l.game)), (0, Some(json!("B"))));
        forget(&l.game).unwrap();
        forget(&l.game).unwrap();
        assert!(!dir(&l.game).exists());
    }

    #[test]
    fn build_json_names_the_mode_and_a_rebuild_keeps_it() {
        let (_d, l) = layout("script");
        let work = l.game.clone();
        let knobs = |k: &str| put(work.join("afterglow.build.json"), &json!({"gen": "g", "knobs": k}).to_string());
        assert_eq!(built(&l), Built::Untuned);
        assert!(script_env(&work, None).is_empty());
        knobs("helpers -O2 -mfma, PGO instrumented, function sections");
        assert_eq!(built(&l), Built::Recording);
        assert_eq!(script_env(&work, None), [("AFTERGLOW_PGO_GEN".into(), "1".into())]);
        assert!(script_env(&work, Some(Built::Untuned)).is_empty());
        let profile = profile_path(&work);
        knobs(&format!("helpers -O2 -mfma, PGO profile {}, function sections", show(&profile)));
        assert_eq!(built(&l), Built::Tuned);
        assert!(script_env(&work, None).is_empty(), "the profile is gone: built without it");
        put(profile.clone(), "x");
        let used: (OsString, OsString) = ("AFTERGLOW_PGO_USE".into(), profile.into_os_string());
        assert_eq!(script_env(&work, None), [used.clone(), ("AFTERGLOW_PGO_STALE_OK".into(), "1".into())]);
        assert_eq!(script_env(&work, Some(Built::Tuned)), [used]);
        knobs("PGO profile /a/developers/own.profdata");
        assert_eq!(built(&l), Built::Untuned);
    }

    #[test]
    fn the_profile_lands_in_the_game_folder_whatever_its_name() {
        assert!(profile_file(Path::new("/g")).ends_with("pgo-%p.profraw"));
        assert_ne!(profile_file(Path::new("/g")), "pgo/pgo-%p.profraw");
        for odd in ["/sp\u{e9}cial", "/100%p"] {
            assert_eq!(profile_file(Path::new(odd)), "pgo/pgo-%p.profraw");
        }
    }

    #[test]
    fn a_start_sets_the_profile_only_for_a_recording_build() {
        let (_d, l) = layout("start");
        let seen = |c: &std::process::Command| c.get_envs().any(|(k, _)| k == "LLVM_PROFILE_FILE");
        let mut cmd = std::process::Command::new("x");
        no_profile(&l, &mut cmd);
        assert!(!seen(&cmd));
        put(l.game.join("afterglow.build.json"), r#"{"knobs": "PGO instrumented"}"#);
        no_profile(&l, &mut cmd);
        assert!(seen(&cmd));
        let env = play_env(&l);
        assert_eq!(env[0], ("LLVM_PROFILE_FILE", profile_file(&l.game)));
        assert_eq!(env[1], ("HOS_PGO_WRITE", "30".to_string()));
        put(l.game.join("afterglow.build.json"), r#"{"knobs": ""}"#);
        assert!(play_env(&l).is_empty());
    }
}
