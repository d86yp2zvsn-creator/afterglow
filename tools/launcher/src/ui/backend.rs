//! The window's live backends: the folders L7 finds, the build jobs L8 runs and
//! the start L9 owns. The view never blocks on one of these: a job runs on its
//! own thread and reports `Event`s back to the GPUI thread.

use std::io::{BufRead, Read, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use crate::cli::{self, Args};
use crate::layout::{find_layout, Layout};
use crate::ops;
use crate::rebuild::{self, BuildPaths, BuildPoll, BuildRun};
use crate::tune::{self, Action, Built};
use crate::util::{env, is_dir, is_file};
use crate::ways;

use super::state::{adv_knob, BuildStep, CheckBadge, FolderCheck, LauncherChanges, PadSnapshot, PadsBackend};

/// One thing a live job reports to the view. Everything is owned so a worker
/// thread can send it without borrowing the view.
#[derive(Clone, Debug)]
pub enum Event {
    /// A startup or post-build check finished.
    Checked(CheckBadge, Vec<String>),
    Log(String),
    Progress { step: BuildStep, done: u64, total: u64, percent: Option<u8>, eta_seconds: Option<f64>, elapsed: Duration },
    /// Which part of `--prepare-shaders` its progress is about from here on.
    ShaderStage(String),
    Done { ok: bool, heading: String, detail: String },
    LogsCollected(PathBuf),
    Cancelled { what: String, badge: CheckBadge, lines: Vec<String> },
    Running(bool),
    GameLaunchedClose,
    Notice(String),
    /// The settings editor saved the launcher's own settings: the files the
    /// next start reads changed, so the view re-reads them.
    OptionsSaved,
    /// Open the controller check window from the Settings Controls tab.
    OpenPads,
    /// A tuning button of the Settings Advanced tab.
    Tune(crate::tune::Action),
    /// A release-feed check finished (off the UI thread).
    UpdateChecked(Result<crate::updater::CheckOutcome, String>),
    /// A verified download/install finished: AppImage replaced or Windows script staged and started.
    UpdateInstalled(Result<UpdateInstallResult, String>),
}

/// One update install's result: the plan, the target it went to, bytes downloaded and the
/// PowerShell script when a Windows bundle was staged.
#[derive(Clone, Debug)]
pub struct UpdateInstallResult {
    pub plan: crate::updater::UpdatePlan,
    pub kind: crate::updater::TargetKind,
    pub bytes: u64,
    pub script: Option<PathBuf>,
}

/// The live model behind the window: the layout the command line found and the
/// source tree its build scripts live in (None: no source tree was found).
#[derive(Clone, Default)]
pub struct LiveBackend {
    pub args: Args,
    pub layout: Layout,
    pub paths: Option<BuildPaths>,
    pub cancelled: Arc<AtomicBool>,
    pub active_stop: Arc<Mutex<Option<rebuild::BuildStopper>>>,
    /// The window has a job or the game running: the Settings window's tuning buttons read it.
    pub busy: Arc<AtomicBool>,
}

/// Drop any `render_height > 1080` from `afterglow_options.ini` when the player
/// turns off `HOS_RENDER_MAX_H`, because `host/hos_render_pct.c:hos_render_max_h()`
/// auto-enables 4K target allocation whenever `HOS_RENDER_MAX_H` is unset and
/// `render_height > 1080`.
fn clear_high_render_height(game: &Path) -> Result<(), String> {
    let read_path = crate::ini::read_path(game);
    let mut file = crate::ini::Ini::load(&read_path)
        .map_err(|e| format!("{} could not be read: {e}", read_path.display()))?;
    if !file.get_int("render_height").is_some_and(|h| h > 1080) {
        return Ok(());
    }
    file.remove("render_height");
    let write_path = crate::ini::write_path(game);
    file.save_guarded(&write_path, crate::ini::game_running(game))
        .map_err(|e| format!("{} could not be written: {e}", write_path.display()))
}

fn json_str(file: &Path, key: &str) -> Option<String> {
    let v: serde_json::Value = serde_json::from_str(&std::fs::read_to_string(file).ok()?).ok()?;
    let s = v.get(key)?.as_str()?;
    // (it names a folder to delete: one plain name)
    s.chars().all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '-').then(|| s.to_string())
}

/// The object folder's name in sa/build of the game build.py made.
fn objects_of(work: &Path) -> Option<String> {
    json_str(&work.join("afterglow.build.json"), "obj")
}

/// Run the game's `--check-online`, and end it when it takes longer than `limit`.
fn run_check(mut cmd: std::process::Command, limit: std::time::Duration) -> Result<String, String> {
    use std::io::Read as _;
    let mut child = cmd.spawn().map_err(|e| format!("The game could not be started for the check: {e}"))?;
    let mut pipe = child.stdout.take().expect("stdout is piped");
    let (tx, rx) = std::sync::mpsc::channel();
    thread::spawn(move || {
        let mut out = Vec::new();
        let _ = pipe.read_to_end(&mut out);
        let _ = tx.send(out);
    });
    let out = rx.recv_timeout(limit);
    if out.is_err() {
        let _ = child.kill();
    }
    let _ = child.wait();
    let out = out.map_err(|_| "The check took too long.".to_string())?;
    parse_check(&String::from_utf8_lossy(&out))
}

/// The `@@done` / `@@error` line among the game's log lines.
fn parse_check(out: &str) -> Result<String, String> {
    for line in out.lines() {
        if let Some(msg) = line.strip_prefix("@@done ") {
            return Ok(msg.trim().to_string());
        }
        if let Some(msg) = line.strip_prefix("@@error ") {
            return Err(msg.trim().to_string());
        }
    }
    Err("The game gave no answer: this build may be too old for the check. Build it again.".to_string())
}

/// One `@@` line the game's `--prepare-shaders` prints.
#[derive(Clone, Debug, PartialEq)]
pub enum PrepareLine {
    Stage { key: String, label: String },
    Progress(f64),
    Done,
    Error(String),
}

/// Estimate the remaining shader-preparation time from the recent progress
/// delta, not from zero: the game's ticks are sparse and start near 0.900.
fn shader_eta(base: &mut Option<(Duration, f64)>, elapsed: Duration, f: f64) -> Option<f64> {
    let Some((t0, f0)) = *base else {
        *base = Some((elapsed, f));
        return None;
    };
    if f < f0 {
        *base = Some((elapsed, f));
        return None;
    }
    let df = f - f0;
    let dt = elapsed.saturating_sub(t0).as_secs_f64();
    if f >= 1.0 || df < 0.005 || dt < 0.5 {
        return None;
    }
    let eta = (1.0 - f) * dt / df;
    (eta.is_finite() && eta >= 0.0).then_some(eta)
}

/// Parse a `--prepare-shaders` line: `@@stage <scan|translate|warm|predict|noted> <label>`, `@@progress <0..1>`,
/// `@@done shaders` or `@@error <why>`.
pub fn parse_prepare_line(line: &str) -> Option<PrepareLine> {
    let rest = line.trim_end().strip_prefix("@@")?;
    if let Some(msg) = rest.strip_prefix("error ") {
        return Some(PrepareLine::Error(msg.trim().to_string()));
    }
    if let Some(v) = rest.strip_prefix("progress ") {
        return v.trim().parse::<f64>().ok().filter(|v| v.is_finite()).map(PrepareLine::Progress);
    }
    if let Some(v) = rest.strip_prefix("stage ") {
        let v = v.trim();
        let (key, label) = v.split_once(' ').unwrap_or((v, ""));
        return Some(PrepareLine::Stage { key: key.to_string(), label: label.trim().to_string() });
    }
    if rest == "done shaders" {
        return Some(PrepareLine::Done);
    }
    None
}

impl LiveBackend {
    pub fn new(mut args: Args) -> Self {
        // Take WORK_DIR and GAME_DIR from --flags, env, user-saved launcher paths,
        // or the source tree's scripts/.env before layout discovery runs.
        let root = args.root.as_deref().map(Path::new).map(Path::to_path_buf);
        let repo = find_repo(root.as_deref());
        let load_saved = args.root.is_none() || !env("AFTERGLOW_CONFIG_DIR").trim().is_empty();
        let saved = if load_saved {
            paths_file().as_deref().map(load_saved_paths).unwrap_or_default()
        } else {
            SavedPaths::default()
        };
        seed_args_from(&mut args, repo.as_deref(), &saved, &env("WORK_DIR"), &env("GAME_DIR"));
        let mut backend = LiveBackend { args, ..Default::default() };
        backend.refresh();
        backend
    }

    /// Recompute the layout and the build paths (a folder was picked).
    pub fn refresh(&mut self) {
        self.layout = find_layout(&self.args);
        self.paths = build_paths(&self.layout, &self.args);
    }

    /// Set the unpacked Switch 2 dump folder (`GAME_DIR` / `romfs`).
    pub fn set_dump_folder(&mut self, folder: PathBuf) {
        self.args.dump = Some(folder.to_string_lossy().into_owned());
        let base_romfs = folder.join("base").join("romfs");
        let romfs = if is_dir(&base_romfs) { base_romfs } else { folder.join("romfs") };
        self.args.romfs = Some(romfs.to_string_lossy().into_owned());
        self.refresh();
    }

    /// Set the native build/install folder (`WORK_DIR`).
    pub fn set_work_folder(&mut self, folder: PathBuf) {
        self.args.game = Some(folder.to_string_lossy().into_owned());
        self.refresh();
    }

    /// Use a folder the `--test-click` stub picked, routing dumps vs work dirs.
    pub fn set_game_folder(&mut self, folder: PathBuf) {
        if is_dir(&folder.join("exefs")) && is_dir(&folder.join("romfs")) {
            if self.args.game.as_deref().map(|g| g.trim().is_empty()).unwrap_or(true) {
                let work = env("WORK_DIR");
                if !work.trim().is_empty() {
                    self.args.game = Some(work);
                }
            }
            self.set_dump_folder(folder);
        } else {
            self.set_work_folder(folder);
        }
    }

    /// Persist picked dump/work folders to the launcher's user config file.
    pub fn remember_paths(&self, dump: Option<&Path>, work: Option<&Path>) -> bool {
        let Some(file) = paths_file() else { return false };
        let mut saved = load_saved_paths(&file);
        if let Some(d) = dump {
            saved.dump = Some(d.to_path_buf());
        }
        if let Some(w) = work {
            saved.work = Some(w.to_path_buf());
        }
        save_saved_paths(&file, &saved)
    }

    /// The stage the files on disk say the player is on. This is cheap except
    /// for `build.py --check`, which runs only once the files look built.
    pub fn has_work_location(&self) -> bool {
        self.args.game.as_deref().is_some_and(|s| !s.trim().is_empty())
            || self.args.root.is_some()
            || self.layout.convert
            || self.layout.has_game()
            || is_file(&self.layout.image)
    }

    pub fn dump_path(&self) -> Option<PathBuf> {
        if let Some(d) = self.args.dump.as_deref().filter(|s| !s.trim().is_empty()) {
            return Some(PathBuf::from(d));
        }
        let paths = self.paths.as_ref()?;
        let g = paths.game_dir.as_deref()?;
        // A converted game without args.dump uses work/romfs once already lifted.
        if is_dir(&g.join("exefs")) || is_dir(&g.join("base").join("exefs")) || paths.inspect().needs_lift {
            return Some(g.to_path_buf());
        }
        None
    }

    pub fn dump_check(&self) -> FolderCheck {
        match self.dump_path() {
            Some(d) => check_dump_dir(&d),
            None if !self.layout.romfs.as_os_str().is_empty() && is_dir(&self.layout.romfs) => check_romfs_only(&self.layout.romfs),
            None => FolderCheck::Unset,
        }
    }

    pub fn work_check(&self) -> FolderCheck {
        if !self.has_work_location() {
            return FolderCheck::Unset;
        }
        let dump = self.dump_path();
        check_work_dir(&self.layout.game, dump.as_deref())
    }

    pub fn cancel_active(&self) {
        self.cancelled.store(true, Ordering::SeqCst);
        if let Ok(mut guard) = self.active_stop.lock() {
            if let Some(stopper) = guard.take() {
                stopper.stop();
            }
        }
    }

    pub fn is_cancelled(&self) -> bool {
        self.cancelled.load(Ordering::SeqCst)
    }

    fn reset_cancel(&self) {
        self.cancelled.store(false, Ordering::SeqCst);
    }

    fn has_converter(&self) -> bool {
        !self.layout.tool.as_os_str().is_empty() && is_file(&self.layout.tool)
    }

    fn converter_files_ready(&self) -> bool {
        let vk = self.layout.game.join(crate::layout::vk_name());
        self.layout.has_game() && is_file(&vk) && is_file(&self.layout.image)
    }

    fn converter_game_ready(&self) -> bool {
        let game = self.dump_path().unwrap_or_else(|| self.layout.romfs.clone());
        self.converter_files_ready() && crate::converter::game_current_at(&self.layout.tool, &game, &self.layout.game)
    }

    pub fn can_play_existing(&self) -> bool {
        if !self.dump_check().is_good() || !self.work_check().is_good() || !self.has_work_location() {
            return false;
        }
        if self.has_converter() {
            return self.converter_game_ready();
        }
        let st = self
            .paths
            .as_ref()
            .map(|p| p.inspect())
            .unwrap_or_else(|| BuildPaths::new(&self.layout.game, &self.layout.game).inspect());
        !st.needs_lift && !st.needs_vk && !st.needs_build
    }

    /// Immediate filesystem-only badge shown before async `build.py --check` returns.
    pub fn quick_badge(&self) -> CheckBadge {
        if !self.dump_check().is_good() || !self.work_check().is_good() || !self.has_work_location() {
            return CheckBadge::NeedsDump;
        }
        if self.has_converter() {
            return if self.converter_game_ready() { CheckBadge::Ready } else { CheckBadge::NeedsLift };
        }
        let st = self
            .paths
            .as_ref()
            .map(|p| p.inspect())
            .unwrap_or_else(|| BuildPaths::new(&self.layout.game, &self.layout.game).inspect());
        if st.needs_lift {
            CheckBadge::NeedsLift
        } else if st.needs_vk {
            CheckBadge::NeedsRenderer
        } else if st.needs_build {
            CheckBadge::NeedsGame
        } else if self.paths.is_some() {
            CheckBadge::Checking
        } else {
            CheckBadge::Ready
        }
    }

    pub fn has_dump_files(&self) -> bool {
        self.paths
            .as_ref()
            .map(|p| self.has_dump(p))
            .unwrap_or_else(|| self.dump_check().is_good())
    }

    pub fn check(&self) -> (CheckBadge, Vec<String>) {
        let mut lines = Vec::new();
        if let FolderCheck::Bad(why) = self.dump_check() {
            lines.push(format!("game dump check: bad ({why})"));
            return (CheckBadge::NeedsDump, lines);
        }
        if let FolderCheck::Bad(why) = self.work_check() {
            lines.push(format!("native game check: bad ({why})"));
            return (CheckBadge::NeedsDump, lines);
        }
        // Converter bundles produce game/afterglow(.exe) + afterglow_vk + image.bin without
        // build.py's afterglow.build.json, so check those outputs directly instead of build.py --check.
        if self.has_converter() {
            if !self.dump_check().is_good() {
                lines.push("no game folder yet: choose the folder that holds exefs and romfs".to_string());
                return (CheckBadge::NeedsDump, lines);
            }
            if self.converter_game_ready() {
                lines.push("converted game is ready".to_string());
                return (CheckBadge::Ready, lines);
            }
            if !self.has_work_location() {
                lines.push("no build location yet: choose the native game folder".to_string());
                return (CheckBadge::NeedsDump, lines);
            }
            lines.push(if self.converter_files_ready() {
                "the launcher was updated: convert the game again to get the fixes"
            } else {
                "the game has not been converted yet"
            }.to_string());
            return (CheckBadge::NeedsLift, lines);
        }
        if let Some(paths) = self.paths.as_ref() {
            if !self.has_dump(paths) {
                lines.push("no game folder yet: choose the folder that holds exefs and romfs".to_string());
                return (CheckBadge::NeedsDump, lines);
            }
            if !self.has_work_location() {
                lines.push("no build location yet: choose the native game folder".to_string());
                return (CheckBadge::NeedsDump, lines);
            }
            // The cheap filesystem facts come before layout.problem: a cold tree
            // has no converted game yet, which is exactly what lift fixes.
            if !self.active_stop.lock().map(|g| g.is_some()).unwrap_or(false) {
                rebuild::cleanup_progress_file(&paths.progress_file);
            }
            let state = paths.inspect();
            if state.needs_lift {
                lines.push("the lift has not run: sa/gen/code_*.c or sa/image/image.bin is missing".to_string());
                return (CheckBadge::NeedsLift, lines);
            }
            if state.needs_vk {
                lines.push("afterglow_vk is missing".to_string());
                return (CheckBadge::NeedsRenderer, lines);
            }
            if state.needs_build {
                lines.push("the game executable or its build.json is missing".to_string());
                return (CheckBadge::NeedsGame, lines);
            }
            return match paths.check() {
                Ok(c) => {
                    lines.push(format!(
                        "build.py --check: compile={} gen_changed={} relink={}",
                        c.compile, c.gen_changed, c.relink
                    ));
                    if c.needs_lift {
                        lines.push("the host has an import the last lift did not hook: lift again".to_string());
                        (CheckBadge::NeedsLift, lines)
                    } else if c.needs_build() {
                        (CheckBadge::NeedsRebuild, lines)
                    } else {
                        (CheckBadge::Ready, lines)
                    }
                }
                Err(e) => {
                    lines.push(format!("build.py --check failed: {e}"));
                    (CheckBadge::Unknown, lines)
                }
            };
        }
        if !self.layout.problem.is_empty() {
            lines.push(self.layout.problem.clone());
            return (CheckBadge::NeedsDump, lines);
        }
        if self.layout.game.as_os_str().is_empty() || !is_dir(&self.layout.game) {
            lines.push("no game folder yet: choose the folder that holds exefs and romfs".to_string());
            return (CheckBadge::NeedsDump, lines);
        }
        if self.dump_check().is_good() && self.work_check().is_good() {
            let st = BuildPaths::new(&self.layout.game, &self.layout.game).inspect();
            if !st.needs_lift && !st.needs_vk && !st.needs_build {
                lines.push("no source tree found for build scripts; game executable is ready".to_string());
                return (CheckBadge::Ready, lines);
            }
        }
        lines.push("no source tree found for the build scripts (set AFTERGLOW_REPO)".to_string());
        (CheckBadge::Unknown, lines)
    }

    /// Is there a dump or romfs the lift can read? A dump has both folders; a
    /// converted game only needs its romfs.
    fn has_dump(&self, paths: &BuildPaths) -> bool {
        if let Some(d) = self.dump_path() {
            return check_dump_dir(&d).is_good();
        }
        !paths.inspect().needs_lift && !self.layout.romfs.as_os_str().is_empty() && check_romfs_only(&self.layout.romfs).is_good()
    }

    /// The build job's steps, in order: lift, renderer, game. A ready tree with
    /// a stale source or knob gets one `build.py` run, as the launcher's Rebuild.
    pub fn start_build(&self, tx: Sender<Event>) {
        self.reset_cancel();
        let backend = self.clone();
        thread::spawn(move || backend.run_build(tx));
    }

    pub fn start_lift(&self, tx: Sender<Event>) {
        self.reset_cancel();
        let backend = self.clone();
        thread::spawn(move || backend.run_lift(tx));
    }

    /// Whether there is a finished game here that a tuning job can build again.
    pub fn tune_ready(&self) -> bool {
        if self.has_converter() {
            return self.converter_files_ready() && self.dump_check().is_good();
        }
        self.paths.as_ref().is_some_and(|p| p.inspect().ready)
    }

    /// Record, apply or reset the tuning: the converter's or build.py's build in that mode.
    pub fn start_tune(&self, tx: Sender<Event>, action: Action) {
        let mut backend = self.clone();
        backend.args.tune = Some(action);
        if backend.has_converter() {
            backend.start_convert(tx);
        } else {
            backend.reset_cancel();
            thread::spawn(move || backend.run_tune(tx, action));
        }
    }

    /// The build.py side of [`Self::start_tune`].
    pub fn run_tune(&self, tx: Sender<Event>, action: Action) {
        let res = self.tune_steps(&tx, action);
        if self.is_cancelled() {
            self.send_cancelled(&tx, "Tuning");
            return;
        }
        let (badge, lines) = self.check();
        let (ok, detail) = match res {
            Ok(()) => (true, action.done().to_string()),
            Err(why) => (false, why),
        };
        self.send_result(&tx, ok, "Tuning", detail, badge, lines);
    }

    fn tune_steps(&self, tx: &Sender<Event>, action: Action) -> Result<(), String> {
        let mut paths = self.paths.clone().ok_or("no source tree found for scripts/build.py")?;
        if !paths.inspect().ready {
            return Err("the game is not built yet: build it first".to_string());
        }
        if self.layout.use_game_lib() && action != Action::Reset {
            return Err("AG_GAME_LIB=1 starts the game library, which is not tuned".to_string());
        }
        let work = paths.work_dir.clone();
        let step = |run: std::io::Result<BuildRun>, what: &str, failed: &str| -> Result<(), String> {
            let run = run.map_err(|e| format!("{what}: {e}"))?;
            if self.drive(run, tx, what) { Ok(()) } else { Err(failed.to_string()) }
        };
        let build_failed = "the build failed; see the log";
        let was = objects_of(&work);
        match action {
            Action::Record => {
                step(paths.spawn_merge(["--check-tools".into()]), "profile tools",
                     "this PC's clang cannot record a profile; see the log")?;
                paths.tuning = Some(Built::Recording);
                step(paths.spawn_build(), "build.py", build_failed)?;
                let made = std::fs::read_to_string(paths.build_json()).map_err(|e| e.to_string())?;
                let made = serde_json::from_str(&made).map_err(|e| format!("afterglow.build.json: {e}"))?;
                tune::start_recording(&work, &made)?;
            }
            Action::Apply => {
                if tune::profiles(&work).is_empty() {
                    return Err("no recorded profile yet: record one, then play for a while".to_string());
                }
                if let (Some(rec), Some(cur)) = (tune::recorded_on(&work), tune::current_script_gen(&work)) {
                    if rec != cur {
                        return Err("the recorded profile is from another version of the game's code: record a new one".to_string());
                    }
                }
                let args = [tune::profile_path(&work).into_os_string(), tune::dir(&work).into_os_string(),
                            "--build-json".into(), tune::record_file(&work).into_os_string()];
                step(paths.spawn_merge(args), "merge", "the recorded profiles could not be merged; see the log")?;
                paths.tuning = Some(Built::Tuned);
                step(paths.spawn_build(), "build.py", build_failed)?;
            }
            Action::Reset => {
                paths.tuning = Some(Built::Untuned);
                step(paths.spawn_build(), "build.py", build_failed)?;
                let recorded = json_str(&tune::record_file(&work), "obj");
                for name in was.iter().chain(recorded.iter()).filter(|n| n.contains("_pgo")) {
                    let _ = std::fs::remove_dir_all(work.join("sa").join("build").join(name));
                }
                tune::forget(&work)?;
            }
        }
        if action == Action::Apply {   // (the recording objects and any earlier profile's objects)
            let keep = objects_of(&work);
            let recorded = json_str(&tune::record_file(&work), "obj");
            for name in was.iter().chain(recorded.iter()).filter(|n| n.contains("_pgo") && Some(*n) != keep.as_ref()) {
                let _ = std::fs::remove_dir_all(work.join("sa").join("build").join(name));
            }
        }
        Ok(())
    }

    pub fn start_convert(&self, tx: Sender<Event>) {
        self.reset_cancel();
        let backend = self.clone();
        let (what, done) = match self.args.tune {
            Some(action) => ("Tuning", action.done()),
            None => ("Conversion", ""),
        };
        thread::spawn(move || {
            let started = std::time::Instant::now();
            let progress_file = backend.layout.game.join("converter_progress.json");
            rebuild::cleanup_progress_file(&progress_file);
            let (stop_tx, stop_rx) = mpsc::channel::<()>();
            let poller_tx = tx.clone();
            let poller_file = progress_file.clone();
            let poller = thread::spawn(move || {
                loop {
                    let elapsed = started.elapsed();
                    if let Some(p) = std::fs::read_to_string(&poller_file)
                        .ok()
                        .and_then(|s| rebuild::parse_progress(&s).ok())
                    {
                        let _ = poller_tx.send(Event::Progress {
                            step: ui_step(&p.step),
                            done: p.done,
                            total: p.total,
                            percent: Some(p.percent),
                            eta_seconds: p.eta_seconds,
                            elapsed,
                        });
                    } else {
                        let _ = poller_tx.send(Event::Progress {
                            step: BuildStep::Lift,
                            done: 0,
                            total: 0,
                            percent: None,
                            eta_seconds: None,
                            elapsed,
                        });
                    }
                    match stop_rx.recv_timeout(Duration::from_secs(1)) {
                        Ok(()) | Err(mpsc::RecvTimeoutError::Disconnected) => break,
                        Err(mpsc::RecvTimeoutError::Timeout) => {}
                    }
                }
            });
            let (code, outcome) = ops::convert_with_events_outcome(
                &backend.layout,
                &backend.args,
                Some(Arc::clone(&backend.cancelled)),
                |ev| match ev {
                    crate::convert::Event::Log(s) => {
                        let _ = tx.send(Event::Log(s.clone()));
                    }
                    crate::convert::Event::Progress(s) => {
                        if !s.starts_with("Step 2 of 3: compiling, ") {
                            let _ = tx.send(Event::Log(s.clone()));
                        }
                    }
                },
            );
            drop(stop_tx);
            let _ = poller.join();
            rebuild::cleanup_progress_file(&progress_file);
            if backend.is_cancelled() && code != 0 {
                backend.send_cancelled(&tx, what);
                return;
            }
            let ok = code == 0;
            let detail = if ok {
                done.to_string()
            } else if !outcome.heading.is_empty() {
                if outcome.detail.is_empty() {
                    outcome.heading
                } else {
                    format!("{} {}", outcome.heading, outcome.detail)
                }
            } else {
                format!("the converter exited with code {code}")
            };
            backend.send_done(&tx, ok, what, detail);
        });
    }

    pub fn start_logs(&self, tx: Sender<Event>) {
        let mut backend = self.clone();
        thread::spawn(move || {
            backend.refresh();
            let code = ops::collect_logs(&backend.layout);
            if code == 0 {
                let zip = ops::logs_zip_path(&backend.layout);
                let _ = tx.send(Event::LogsCollected(zip));
            } else {
                backend.send_done(&tx, false, "Collect my logs", format!("collecting the logs failed (code {code})"));
            }
        });
    }

    /// Where a self-update could install for this process: AppImage, Windows bundle or read-only.
    pub fn update_target(&self) -> crate::updater::TargetKind {
        let here = std::env::current_exe()
            .ok()
            .and_then(|p| p.parent().map(Path::to_path_buf))
            .unwrap_or_default();
        crate::updater::detect_target(&here)
    }

    /// Ask the release feed about the configured channel, off the UI thread.
    pub fn start_update_check(&self, tx: Sender<Event>) {
        let cfg = crate::updater::config(&self.layout);
        thread::spawn(move || {
            let res = crate::updater::check(&cfg.feed, cfg.channel);
            let _ = tx.send(Event::UpdateChecked(res));
        });
    }

    /// Download, verify and install `plan` for `target`, off the UI thread.
    pub fn start_update_install(
        &self,
        plan: crate::updater::UpdatePlan,
        target: crate::updater::TargetKind,
        parent_pid: u32,
        tx: Sender<Event>,
    ) {
        thread::spawn(move || {
            let res = install_update(&plan, &target, parent_pid, &tx);
            let _ = tx.send(Event::UpdateInstalled(res));
        });
    }

    /// Prepare, start and wait for the game. The wait keeps this worker alive,
    /// so the view's button stays disabled for exactly as long as the game runs.
    /// `way` is the window's selected online mode.
    pub fn close_on_play(&self) -> bool {
        adv_knob("AG_CLOSE_ON_PLAY")
            .is_some_and(|k| k.is_active(&crate::envfile::setting(&self.layout, k.key)))
    }

    pub fn stop_game(&self) -> bool {
        cli::stop_game(&self.layout)
    }

    pub fn start_play(&self, tx: Sender<Event>, way: Option<&str>) {
        let mut backend = self.clone();
        let way = way.map(str::to_string);
        thread::spawn(move || {
            backend.refresh();
            let close_after = backend.close_on_play();
            let display_backend = cli::display_backend_arg(&backend.args);
            let mut status = String::new();
            let prepared = cli::prepare_with_display(&backend.layout, false, &mut status, way.as_deref(), display_backend, None);
            if !status.is_empty() {
                let _ = tx.send(Event::Log(status.clone()));
            }
            if !prepared {
                // (every failing arm leaves its one problem in status; the first line keeps the window's text short)
                let why = status.lines().next().map(str::trim).filter(|w| !w.is_empty()).unwrap_or("prepare failed; see the log");
                backend.send_done(&tx, false, "The game was not started", why.to_string());
                return;
            }
            let mut why = String::new();
            if !cli::start_for_play_with(&backend.layout, &mut why, close_after, display_backend) {
                backend.send_done(&tx, false, "The game was not started", why);
                return;
            }
            if close_after {
                let _ = tx.send(Event::GameLaunchedClose);
                return;
            }
            let _ = tx.send(Event::Running(true));
            let code = cli::wait_game(&backend.layout);
            let _ = tx.send(Event::Running(false));
            if let Some(c) = code.filter(|&c| c != 0) {
                backend.send_done(&tx, false, "The game stopped", format!("exit code {c} (0x{c:08x}). See the log."));
            }
        });
    }

    /// Run the game's `--prepare-shaders` and report its stage, progress and result.
    pub fn start_prepare_shaders(&self, tx: Sender<Event>) {
        self.reset_cancel();
        let mut backend = self.clone();
        thread::spawn(move || {
            backend.refresh();
            backend.run_prepare_shaders(tx);
        });
    }

    fn run_prepare_shaders(&self, tx: Sender<Event>) {
        let l = &self.layout;
        if !l.has_game() {
            self.send_done(&tx, false, "Prepare shaders", "the game is not built yet".to_string());
            return;
        }
        if self.is_cancelled() {
            self.send_cancelled(&tx, "Prepare shaders");
            return;
        }
        // The game itself, never an AG_LAUNCH_ARGS wrapper: gamescope or mangohud would
        // open a window or mix its own output into the @@ lines.
        let (program, args) = crate::cli::prepare_target(l);
        let mut cmd = std::process::Command::new(&program);
        cmd.args(&args)
            .current_dir(&l.game)
            .stdin(std::process::Stdio::null())
            .stdout(std::process::Stdio::piped())
            .stderr(std::process::Stdio::piped());
        // Apply/clear Fast mode knobs in this process before the env-file loop wins on top,
        // so turning Fast off after an earlier Play does not leave stale knobs in the child.
        crate::fast::apply(l);
        for e in crate::envfile::env_file_lines(l) {
            if e.name.is_empty() || !e.ok {
                continue;
            }
            if e.value.is_empty() {
                cmd.env_remove(&e.name);
            } else {
                cmd.env(&e.name, &e.value);
            }
        }
        // No window handle for a headless prepare: the game must not try to open one.
        cmd.env("HOS_HEADLESS", "1");
        tune::no_profile(l, &mut cmd);
        #[cfg(unix)]
        {
            use std::os::unix::process::CommandExt;
            cmd.process_group(0);
        }
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            cmd.creation_flags(crate::online::CREATE_NO_WINDOW);
        }
        if self.is_cancelled() {
            self.send_cancelled(&tx, "Prepare shaders");
            return;
        }
        let mut child = match cmd.spawn() {
            Ok(c) => c,
            Err(e) => {
                self.send_done(&tx, false, "Prepare shaders", format!("could not be started: {e}"));
                return;
            }
        };
        let _active = crate::rebuild::ActivePidGuard::register(child.id());
        let stopper = crate::rebuild::BuildStopper::for_child(child.id(), None, crate::convert::job_object_for(&child));
        if let Ok(mut g) = self.active_stop.lock() {
            *g = Some(stopper);
        }
        // cancel_active may have run between the check above and the store: stop it now
        // and let the wait below report the cancellation.
        if self.is_cancelled() {
            if let Ok(mut g) = self.active_stop.lock() {
                if let Some(stopper) = g.take() {
                    stopper.stop();
                }
            }
        }
        let started = std::time::Instant::now();
        let (line_tx, line_rx) = mpsc::channel::<(bool, String)>();
        let mut readers = Vec::new();
        if let Some(pipe) = child.stdout.take() {
            let t = line_tx.clone();
            readers.push(thread::spawn(move || {
                for line in std::io::BufReader::new(pipe).lines().map_while(Result::ok) {
                    if t.send((false, line)).is_err() {
                        break;
                    }
                }
            }));
        }
        if let Some(pipe) = child.stderr.take() {
            let t = line_tx.clone();
            readers.push(thread::spawn(move || {
                for line in std::io::BufReader::new(pipe).lines().map_while(Result::ok) {
                    if t.send((true, line)).is_err() {
                        break;
                    }
                }
            }));
        }
        drop(line_tx);
        let mut error: Option<String> = None;
        let mut saw_done = false;
        let mut eta_base: Option<(Duration, f64)> = None;
        for (from_err, line) in line_rx {
            if line.trim().is_empty() {
                continue;
            }
            match (!from_err).then(|| parse_prepare_line(&line)).flatten() {
                Some(PrepareLine::Stage { key, label }) => {
                    let label = if label.is_empty() { key } else { label };
                    eta_base = None;
                    self.emit_log(&tx, format!("shaders: {label}"));
                    let _ = tx.send(Event::ShaderStage(label));
                }
                Some(PrepareLine::Progress(f)) => {
                    let f = f.clamp(0.0, 1.0);
                    let elapsed = started.elapsed();
                    let eta_seconds = shader_eta(&mut eta_base, elapsed, f);
                    let _ = tx.send(Event::Progress {
                        step: BuildStep::Shaders,
                        done: (f * 1000.0).round() as u64,
                        total: 1000,
                        percent: Some((f * 100.0).round() as u8),
                        eta_seconds,
                        elapsed,
                    });
                }
                Some(PrepareLine::Done) => saw_done = true,
                Some(PrepareLine::Error(msg)) => {
                    error = Some(msg);
                }
                None => self.emit_log(&tx, line),
            }
        }
        for t in readers {
            let _ = t.join();
        }
        let status = child.wait();
        if let Ok(mut g) = self.active_stop.lock() {
            g.take();
        }
        if self.is_cancelled() {
            crate::prepare::clean_after_cancel(&self.layout);
            self.send_cancelled(&tx, "Prepare shaders");
            return;
        }
        let exited_ok = status.as_ref().map(|s| s.success()).unwrap_or(false);
        let ok = exited_ok && saw_done && error.is_none();
        let detail = if let Some(msg) = error {
            msg
        } else if ok {
            String::new()
        } else if exited_ok {
            // A silent early exit 0 is not a finished preparation.
            "the game exited without completing shader preparation".to_string()
        } else if let Ok(s) = &status {
            s.code().map(|c| format!("the game exited with code {c}")).unwrap_or_else(|| "the game did not finish".to_string())
        } else {
            "the game did not finish".to_string()
        };
        self.send_done(&tx, ok, "Prepare shaders", detail);
    }


    /// The bot-match switch file, as the checkbox says. False: the file could
    /// not be written and the checkbox is put back by the view.
    pub fn set_bot_match(&self, on: bool) -> bool {
        cli::set_botmatch(&self.layout, on)
    }

    /// The online package the player picked: user/launcher_env.txt keeps it as
    /// AG_ONLINE_PACKAGE, with AG_ONLINE=package so the next start signs in with
    /// it. False: the file could not be written.
    pub fn set_online_package(&mut self, package: &std::path::Path) -> bool {
        if !crate::envfile::remember(&self.layout, "AG_ONLINE_PACKAGE", &package.to_string_lossy()) {
            return false;
        }
        self.args.online_package = Some(package.to_string_lossy().into_owned());
        let ok = crate::envfile::remember(&self.layout, "AG_ONLINE", "package");
        self.refresh();
        ok
    }

    /// A player who plays online gets the newest multiplayer when the launcher opens (and again before every start).
    pub fn update_multiplayer(&self, tx: &Sender<Event>) {
        let dir = crate::duskbluds::folder(&self.layout);
        let plays = self.layout.online.as_ref().is_some_and(|o| o.package == dir)
            && crate::envfile::setting(&self.layout, "AG_ONLINE") == "package"
            && dir.join("user").join("beta").join("pass.txt").is_file();
        if !plays {
            return;
        }
        let (this, tx) = (self.clone(), tx.clone());
        std::thread::spawn(move || match crate::duskbluds::update(&dir) {
            Ok((version, true)) => this.emit_log(&tx, format!("Duskbluds multiplayer: version {version} installed.")),
            Ok(_) => {}
            Err(e) => this.emit_log(&tx, e),
        });
    }

    /// Forget the picked package (both settings): the next start is offline.
    pub fn clear_online_package(&mut self) -> bool {
        let a = crate::envfile::forget(&self.layout, "AG_ONLINE_PACKAGE");
        let b = crate::envfile::forget(&self.layout, "AG_ONLINE");
        if a {
            std::env::remove_var("AG_ONLINE_PACKAGE");
        }
        if b {
            std::env::remove_var("AG_ONLINE");
        }
        self.args.online_package = None;
        self.refresh();
        a && b
    }

    /// Use the picked package (AG_ONLINE=package), or leave it alone for the next
    /// starts (AG_ONLINE=off). False: the file could not be written.
    pub fn set_online_use(&mut self, on: bool) -> bool {
        let ok = crate::envfile::remember(&self.layout, "AG_ONLINE", if on { "package" } else { "off" });
        self.refresh();
        ok
    }

    /// One Advanced tab switch, written to user/launcher_env.txt: `KEY=0`
    /// when an off-by-default switch is forced off (Fast mode or the C8 guard
    /// would otherwise turn it on) or a default-on switch is turned off; the
    /// switch's `on_value` when an off-by-default switch is turned on; and its
    /// override line removed otherwise. False: the file could not be written.
    pub fn set_knob(&self, key: &str, on: bool) -> bool {
        self.set_knob_with_pending(key, on, None)
    }

    fn set_knob_with_pending(&self, key: &str, on: bool, pending_render_max_h: Option<bool>) -> bool {
        match adv_knob(key) {
            Some(knob) if on => {
                if knob.default_on {
                    // Back to the game's default ON: drop a KEY=0 override.
                    let ok = crate::envfile::forget(&self.layout, knob.key);
                    if ok {
                        std::env::remove_var(knob.key);
                    }
                    ok
                } else {
                    crate::envfile::remember(&self.layout, knob.key, knob.on_value)
                }
            }
            Some(knob) => {
                let auto_c8 = knob.key == "HOS_FIX_C8" && match pending_render_max_h {
                    Some(active) => active,
                    None => {
                        let raw = crate::envfile::setting(&self.layout, "HOS_RENDER_MAX_H");
                        let ini_h = crate::ini::Ini::load(&crate::ini::read_path(&self.layout.game))
                            .ok()
                            .and_then(|file| file.get_int("render_height"));
                        adv_knob("HOS_RENDER_MAX_H").is_some_and(|k| k.is_active_with_ini(&raw, ini_h))
                    }
                };
                if knob.default_on
                    || (crate::fast::active(&self.layout) && crate::fast::includes(knob.key))
                    || auto_c8
                {
                    let ok = crate::envfile::remember(&self.layout, knob.key, "0");
                    if ok {
                        std::env::set_var(knob.key, "0");
                    }
                    ok
                } else {
                    let ok = crate::envfile::forget(&self.layout, knob.key);
                    if ok {
                        std::env::remove_var(knob.key);
                    }
                    ok
                }
            }
            None => false,
        }
    }

    /// Ask the game whether the server of these settings answers and takes them. Blocks: not for the window's thread.
    pub fn check_server(&self, texts: &[String; 4]) -> Result<String, String> {
        let l = &self.layout;
        if !l.has_game() {
            return Err("The game is not built yet, and it does the check.".to_string());
        }
        let (program, prefix): (PathBuf, Vec<String>) = if l.use_game_lib() {
            let exe = std::env::current_exe().unwrap_or_else(|_| l.exe.clone());
            (exe, vec!["--play".to_string()])
        } else {
            (l.exe.clone(), Vec::new())
        };
        let mut cmd = std::process::Command::new(&program);
        cmd.args(&prefix)
            .arg("--check-online")
            .args(texts)
            .current_dir(&l.game)
            .stdin(std::process::Stdio::null())
            .stdout(std::process::Stdio::piped())
            .stderr(std::process::Stdio::null());
        // A start's own NAME=value arguments can change what the game accepts.
        if let Ok(spec) = crate::cli::build_launch_spec(&program, &[], &crate::envfile::setting(l, "AG_LAUNCH_ARGS")) {
            cmd.envs(spec.envs);
        }
        tune::no_profile(l, &mut cmd);
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            cmd.creation_flags(crate::online::CREATE_NO_WINDOW);
        }
        run_check(cmd, std::time::Duration::from_secs(60))
    }

    /// A save's launcher half: Bot Match's switch file, the online package and
    /// its use, and the Advanced switches. The first file that cannot be
    /// written names itself in the error; the rest are left as they were.
    pub fn save_launcher(&mut self, changes: &LauncherChanges) -> Result<(), String> {
        if let Some(on) = changes.bot_match {
            if !self.set_bot_match(on) {
                return Err("Bot Match's switch file could not be written.".to_string());
            }
        }
        if let Some((package, use_it)) = &changes.online {
            let ok = match package {
                Some(path) if self.args.online_package.as_deref() != Some(path.to_string_lossy().as_ref()) => {
                    self.set_online_package(path)
                }
                Some(_) => true,
                None => self.clear_online_package(),
            };
            if !ok {
                return Err("the online package could not be written to config/launcher_env.txt.".to_string());
            }
            if !self.set_online_use(*use_it) {
                return Err("AG_ONLINE could not be written to config/launcher_env.txt.".to_string());
            }
        }
        if let Some(on) = changes.local_server {
            let ok = if on {
                let rm = crate::envfile::forget(&self.layout, "HOS_LOCAL_SERVER");
                if rm {
                    std::env::remove_var("HOS_LOCAL_SERVER");
                }
                rm
            } else {
                crate::envfile::remember(&self.layout, "HOS_LOCAL_SERVER", "0")
            };
            if !ok {
                return Err("HOS_LOCAL_SERVER could not be written to config/launcher_env.txt.".to_string());
            }
        }
        if let Some(args) = &changes.launch_args {
            let clean = args.replace(['\r', '\n'], " ");
            let clean = clean.trim();
            let ok = if clean.is_empty() {
                let rm = crate::envfile::forget(&self.layout, "AG_LAUNCH_ARGS");
                if rm {
                    std::env::remove_var("AG_LAUNCH_ARGS");
                }
                rm
            } else {
                crate::envfile::remember(&self.layout, "AG_LAUNCH_ARGS", clean)
            };
            if !ok {
                return Err("AG_LAUNCH_ARGS could not be written to config/launcher_env.txt.".to_string());
            }
        }
        if let Some(on) = changes.auto_update {
            let ok = if on {
                crate::envfile::remember(&self.layout, "AG_AUTO_UPDATE", "1")
            } else {
                let rm = crate::envfile::forget(&self.layout, "AG_AUTO_UPDATE");
                if rm {
                    std::env::remove_var("AG_AUTO_UPDATE");
                }
                rm
            };
            if !ok {
                return Err("AG_AUTO_UPDATE could not be written to config/launcher_env.txt.".to_string());
            }
        }
        if let Some(channel) = changes.update_channel {
            if !crate::envfile::remember(&self.layout, "AG_UPDATE_CHANNEL", channel.as_str()) {
                return Err("AG_UPDATE_CHANNEL could not be written to config/launcher_env.txt.".to_string());
            }
        }
        let pending_max_h = changes.knobs.iter().rev().find(|(k, _)| *k == "HOS_RENDER_MAX_H").map(|(_, on)| *on);
        for (key, on) in &changes.knobs {
            if *key == "HOS_RENDER_MAX_H" && !*on {
                clear_high_render_height(&self.layout.game)?;
            }
            if !self.set_knob_with_pending(key, *on, pending_max_h) {
                return Err(format!("{key} could not be written to config/launcher_env.txt."));
            }
        }
        self.refresh();
        Ok(())
    }

    /// Remember the player's online choice in config/launcher_env.txt.
    pub fn remember_way(&self, way: super::state::Way) -> bool {
        let value = match way {
            super::state::Way::Standin => "standin",
            super::state::Way::Package => "package",
            super::state::Way::None => return true,
        };
        crate::envfile::remember(&self.layout, "AG_ONLINE", value)
    }

    fn emit_log(&self, tx: &Sender<Event>, line: impl Into<String>) {
        let line = line.into();
        cli::write_log(&self.layout, &line);
        let _ = tx.send(Event::Log(line));
    }

    fn send_done(&self, tx: &Sender<Event>, ok: bool, heading: impl Into<String>, detail: impl Into<String>) {
        let heading = heading.into();
        let detail = detail.into();
        cli::write_log(
            &self.layout,
            &if detail.is_empty() { heading.clone() } else { format!("{heading}: {detail}") },
        );
        let _ = tx.send(Event::Done { ok, heading, detail });
    }

    /// A run's end: Done first, then the fresh badge. `LauncherModel::finish`
    /// clears the badge on failure, so a `Checked` sent before it would be wiped
    /// and the window would show "Not checked" for a tree that needs work.
    fn send_result(&self, tx: &Sender<Event>, ok: bool, heading: &str, detail: String, badge: CheckBadge, lines: Vec<String>) {
        self.send_done(tx, ok, heading, detail);
        for line in lines {
            self.emit_log(tx, line);
        }
        let _ = tx.send(Event::Checked(badge, Vec::new()));
    }

    fn send_cancelled(&self, tx: &Sender<Event>, what: &str) {
        cli::write_log(&self.layout, &format!("{what} cancelled."));
        let (badge, lines) = self.check();
        for line in &lines {
            cli::write_log(&self.layout, line);
        }
        let _ = tx.send(Event::Cancelled { what: what.to_string(), badge, lines });
    }

    fn run_lift(&self, tx: Sender<Event>) {
        let Some(paths) = self.paths.as_ref() else {
            self.send_done(&tx, false, "Lift", "no source tree found for scripts/lift.py".to_string());
            return;
        };
        if self.is_cancelled() {
            self.send_cancelled(&tx, "Lift");
            return;
        }
        match paths.spawn_lift() {
            Ok(run) => {
                let ok = self.drive(run, &tx, "lift");
                if self.is_cancelled() {
                    self.send_cancelled(&tx, "Lift");
                    return;
                }
                let (badge, lines) = self.check();
                self.send_result(&tx, ok, "Lift", if ok { String::new() } else { "lift.py failed; see the log".to_string() }, badge, lines);
            }
            Err(e) => self.send_done(&tx, false, "Lift", e.to_string()),
        }
    }

    fn run_build(&self, tx: Sender<Event>) {
        let Some(paths) = self.paths.as_ref() else {
            self.send_done(&tx, false, "Build", "no source tree found for scripts/build.py".to_string());
            return;
        };
        for _ in 0..4 {
            if self.is_cancelled() {
                self.send_cancelled(&tx, "Build");
                return;
            }
            let state = paths.inspect();
            let (kind, run) = if state.needs_lift {
                ("lift", paths.spawn_lift())
            } else if state.needs_vk && install_packaged_vk(paths, &tx) {
                continue;
            } else if state.needs_vk {
                ("renderer", paths.spawn_vk())
            } else if state.needs_build {
                ("game", paths.spawn_build())
            } else {
                break;
            };
            let run = match run {
                Ok(r) => r,
                Err(e) => {
                    self.send_done(&tx, false, "Build", format!("{kind}: {e}"));
                    return;
                }
            };
            if !self.drive(run, &tx, kind) {
                if self.is_cancelled() {
                    self.send_cancelled(&tx, "Build");
                } else {
                    self.send_done(&tx, false, "Build", format!("{kind} failed; see the log"));
                }
                return;
            }
            if kind == "game" {
                tune::sync_recording_build(&paths.work_dir);
            }
        }
        if self.is_cancelled() {
            self.send_cancelled(&tx, "Build");
            return;
        }
        // A tree that looked built can still need a rebuild (a changed source or knob).
        if let Ok(check) = paths.check() {
            if !self.is_cancelled() && check.needs_build() {
                // (an unwired HLE import: the lift hooks it, then the build)
                let steps: &[&str] = if check.needs_lift { &["lift", "build.py"] } else { &["build.py"] };
                for &kind in steps {
                    match if kind == "lift" { paths.spawn_lift() } else { paths.spawn_build() } {
                        Ok(run) => {
                            if !self.drive(run, &tx, kind) {
                                if self.is_cancelled() {
                                    self.send_cancelled(&tx, "Build");
                                } else {
                                    self.send_done(&tx, false, "Build", format!("{kind} failed; see the log"));
                                }
                                return;
                            }
                            if kind == "build.py" {
                                tune::sync_recording_build(&paths.work_dir);
                            }
                        }
                        Err(e) => {
                            self.send_done(&tx, false, "Build", e.to_string());
                            return;
                        }
                    }
                }
            }
        }
        if self.is_cancelled() {
            self.send_cancelled(&tx, "Build");
            return;
        }
        // One check: Done first, then Checked, because finish(..) clears the badge.
        let (badge, lines) = self.check();
        let ok = badge == CheckBadge::Ready;
        self.send_result(&tx, ok, "Build", if ok { String::new() } else { "the build finished but the tree is not ready; see the check".to_string() }, badge, lines);
    }

    /// Poll one child without blocking the view; mirror its lines and progress,
    /// and return whether its exit code was zero.
    fn drive(&self, mut run: BuildRun, tx: &Sender<Event>, what: &str) -> bool {
        let pid = run.id();
        if let Ok(mut guard) = self.active_stop.lock() {
            *guard = Some(run.stopper());
        }
        if self.is_cancelled() {
            self.cancel_active();
            self.emit_log(tx, format!("{what}: cancelled before start"));
            return false;
        }
        self.emit_log(tx, format!("{what}: started (pid {pid})"));
        let mut last_progress: Option<rebuild::Progress> = None;
        let mut last_elapsed_sec: Option<u64> = None;
        let ok = loop {
            let poll: BuildPoll = match run.poll() {
                Ok(p) => p,
                Err(e) => {
                    let _ = tx.send(Event::Log(format!("{what}: poll failed: {e}")));
                    break false;
                }
            };
            let sec = poll.elapsed.as_secs();
            if let Some(p) = poll.progress.clone() {
                let elapsed = poll.elapsed.max(Duration::from_secs_f64(p.elapsed.max(0.0)));
                let sec = elapsed.as_secs();
                if last_progress.as_ref() != Some(&p) || last_elapsed_sec != Some(sec) {
                    last_progress = Some(p.clone());
                    last_elapsed_sec = Some(sec);
                    let _ = tx.send(Event::Progress {
                        step: ui_step(&p.step),
                        done: p.done,
                        total: p.total,
                        percent: Some(p.percent),
                        eta_seconds: p.eta_seconds,
                        elapsed,
                    });
                }
            } else if last_elapsed_sec != Some(sec) {
                last_elapsed_sec = Some(sec);
                let _ = tx.send(Event::Progress {
                    step: BuildStep::Scan,
                    done: 0,
                    total: 0,
                    percent: Some(0),
                    eta_seconds: None,
                    elapsed: poll.elapsed,
                });
            }
            for line in run.drain_stdout() {
                self.emit_log(tx, format!("{what}: {line}"));
            }
            for line in run.drain_stderr() {
                self.emit_log(tx, format!("{what}: {line}"));
            }
            if poll.finished {
                let ok = poll.success == Some(true);
                self.emit_log(tx, format!(
                    "{what}: finished with exit code {}",
                    poll.exit_code.map(|c| c.to_string()).unwrap_or_else(|| "?".to_string())
                ));
                break ok;
            }
            thread::sleep(Duration::from_millis(120));
        };
        if let Ok(mut guard) = self.active_stop.lock() {
            *guard = None;
        }
        ok
    }
}

/// Download to a `.part`, verify sha256, then swap: AppImage rename, or Windows payload
/// extraction + `apply.ps1` start. Runs on the install worker thread.
fn install_update(
    plan: &crate::updater::UpdatePlan,
    target: &crate::updater::TargetKind,
    parent_pid: u32,
    tx: &Sender<Event>,
) -> Result<UpdateInstallResult, String> {
    use crate::updater::TargetKind;
    match target {
        TargetKind::AppImage { path } => {
            let _ = tx.send(Event::Log(format!("update: downloading {} ...", plan.asset_name)));
            let bytes = crate::updater::install_appimage(&plan.asset_url, &plan.sha256, path)?;
            Ok(UpdateInstallResult { plan: plan.clone(), kind: target.clone(), bytes, script: None })
        }
        TargetKind::WindowsBundle { dir } => {
            let ver = crate::updater::script_version(&plan.version)?;
            let zip = dir.join("_update").join(&ver).join("update.zip");
            let _ = tx.send(Event::Log(format!("update: downloading {} ...", plan.asset_name)));
            let bytes = crate::updater::download_verified(&plan.asset_url, &plan.sha256, &zip)?;
            let script = match crate::updater::stage_windows_update(dir, &ver, &zip, parent_pid) {
                Ok(s) => s,
                Err(e) => {
                    let _ = std::fs::remove_file(&zip);
                    return Err(e);
                }
            };
            let _ = std::fs::remove_file(&zip);
            crate::updater::spawn_apply_script(&script)?;
            Ok(UpdateInstallResult { plan: plan.clone(), kind: target.clone(), bytes, script: Some(script) })
        }
        TargetKind::ReadOnly { reason } => {
            Err(format!("this build cannot install an update in place: {}", reason))
        }
    }
}

fn ui_step(step: &rebuild::BuildStep) -> BuildStep {
    match step {
        rebuild::BuildStep::Scan => BuildStep::Scan,
        rebuild::BuildStep::Lift => BuildStep::Lift,
        rebuild::BuildStep::Compile => BuildStep::Compile,
        rebuild::BuildStep::Link => BuildStep::Link,
        rebuild::BuildStep::Finished => BuildStep::Done,
        rebuild::BuildStep::Failed => BuildStep::Failed,
        rebuild::BuildStep::Unknown(_) => BuildStep::Scan,
    }
}

/// Resolve `<dir>/base` when present.
fn dump_base(dir: &Path) -> PathBuf {
    let base = dir.join("base");
    if is_dir(&base.join("exefs")) || is_dir(&base.join("romfs")) {
        base
    } else {
        dir.to_path_buf()
    }
}

fn check_romfs_dir(romfs: &Path) -> FolderCheck {
    if !is_dir(romfs) {
        return FolderCheck::Bad("missing romfs".to_string());
    }
    let Ok(mut rd) = std::fs::read_dir(romfs) else {
        return FolderCheck::Bad("unreadable romfs".to_string());
    };
    if rd.next().is_none() {
        return FolderCheck::Bad("empty romfs".to_string());
    }
    if !is_file(&romfs.join("regulation_nt.bin")) && !is_dir(&romfs.join("msg")) {
        return FolderCheck::Bad("not Duskbloods romfs".to_string());
    }
    FolderCheck::Good("Valid".to_string())
}

fn check_romfs_only(romfs: &Path) -> FolderCheck {
    let found = crate::layout::romfs_of(romfs);
    if found.as_os_str().is_empty() {
        check_romfs_dir(romfs)
    } else {
        check_romfs_dir(&found)
    }
}

/// Validate an unpacked Switch 2 dump (NSO modules + Duskbloods romfs).
pub fn check_dump_dir(dir: &Path) -> FolderCheck {
    if dir.as_os_str().is_empty() {
        return FolderCheck::Unset;
    }
    if is_file(dir) {
        let ext = dir.extension().and_then(|e| e.to_str()).unwrap_or("").to_ascii_lowercase();
        return if matches!(ext.as_str(), "nsp" | "xci" | "nup" | "nca") {
            FolderCheck::Bad("packed file (unpack first)".to_string())
        } else {
            FolderCheck::Bad("not a folder".to_string())
        };
    }
    if !is_dir(dir) {
        return FolderCheck::Bad("folder not found".to_string());
    }
    if std::fs::read_dir(dir).is_err() {
        return FolderCheck::Bad("not readable".to_string());
    }
    let base = dump_base(dir);
    let exefs = base.join("exefs");
    if !is_dir(&exefs) {
        return FolderCheck::Bad("missing exefs".to_string());
    }
    for m in ["main", "subsdk0", "sdk"] {
        let p = exefs.join(m);
        if !is_file(&p) {
            return FolderCheck::Bad(format!("missing exefs/{m}"));
        }
        let mut magic = [0u8; 4];
        let ok = std::fs::File::open(&p).and_then(|mut f| f.read_exact(&mut magic)).is_ok();
        if !ok || &magic != b"NSO0" {
            return FolderCheck::Bad(format!("bad exefs/{m} (not NSO)"));
        }
    }
    check_romfs_dir(&base.join("romfs"))
}

fn norm_path(p: &Path) -> PathBuf {
    std::fs::canonicalize(p).unwrap_or_else(|_| crate::util::full(p))
}

fn probe_read_write(dir: &Path) -> Result<(), &'static str> {
    static NEXT_PROBE: AtomicU64 = AtomicU64::new(0);
    let readable_dir = std::fs::read_dir(dir).is_ok();
    let seq = NEXT_PROBE.fetch_add(1, Ordering::Relaxed);
    let probe = dir.join(format!(".ag-rw-check-{}-{seq}", std::process::id()));
    let mut wrote = false;
    let mut read_back = false;
    if let Ok(mut f) = std::fs::OpenOptions::new().write(true).read(true).create_new(true).open(&probe) {
        let ok = f.write_all(b"ok").and_then(|_| f.flush()).is_ok();
        // Close before removing, or Windows keeps the probe delete-pending.
        drop(f);
        if ok {
            wrote = true;
            let mut buf = Vec::new();
            if std::fs::File::open(&probe).and_then(|mut rf| rf.read_to_end(&mut buf)).is_ok() && buf == b"ok" {
                read_back = true;
            }
        }
        let _ = std::fs::remove_file(&probe);
    }
    match (readable_dir && (!wrote || read_back), wrote) {
        (true, true) => Ok(()),
        (false, false) => Err("not readable/writable"),
        (false, true) => Err("not readable"),
        (true, false) => Err("not writable"),
    }
}

/// Validate the native build/game directory for user read and write access.
pub fn check_work_dir(dir: &Path, dump: Option<&Path>) -> FolderCheck {
    if dir.as_os_str().is_empty() {
        return FolderCheck::Unset;
    }
    if crate::layout::under_store(dir) {
        return FolderCheck::Bad("read-only packaged path".to_string());
    }
    if is_file(dir) {
        return FolderCheck::Bad("not a folder".to_string());
    }
    if let Some(d) = dump.filter(|d| !d.as_os_str().is_empty()) {
        let w = norm_path(dir);
        let b = norm_path(&dump_base(d));
        let dn = norm_path(d);
        if w == dn || w == b || w.starts_with(b.join("exefs")) || w.starts_with(b.join("romfs")) {
            return FolderCheck::Bad("same as dump".to_string());
        }
    }
    if is_dir(dir) {
        if let Err(why) = probe_read_write(dir) {
            return FolderCheck::Bad(why.to_string());
        }
        let user_dir = dir.join("user");
        if is_dir(&user_dir) {
            if let Err(why) = probe_read_write(&user_dir) {
                return FolderCheck::Bad(why.to_string());
            }
        }
    } else if let Some(parent) = dir.parent().filter(|p| is_dir(p)) {
        if let Err(why) = probe_read_write(parent) {
            return FolderCheck::Bad(why.to_string());
        }
    } else {
        return FolderCheck::Bad("folder not found".to_string());
    }
    FolderCheck::Good("Valid".to_string())
}

/// The packaged afterglow_vk.so: AFTERGLOW_PACKAGED_VK, else <prefix>/lib/afterglow/
/// beside the executable (Nix store, FHS /usr, AppImage $APPDIR/usr), else the
/// same prefix reached from the share tree (<prefix>/share/afterglow).
fn packaged_vk_from(exe: Option<&Path>, repo: &Path, vk_env: &str) -> Option<PathBuf> {
    let mut candidates: Vec<PathBuf> = Vec::new();
    if !vk_env.trim().is_empty() {
        candidates.push(PathBuf::from(vk_env.trim()));
    }
    if let Some(prefix) = exe.and_then(Path::parent).and_then(Path::parent) {
        candidates.push(prefix.join("lib").join("afterglow").join("afterglow_vk.so"));
    }
    candidates.push(repo.join("..").join("..").join("lib").join("afterglow").join("afterglow_vk.so"));
    candidates.into_iter().find(|c| is_file(c)).map(crate::util::full)
}

/// Copy the packaged afterglow_vk.so when the share tree has headers only.
fn install_packaged_vk(paths: &BuildPaths, tx: &Sender<Event>) -> bool {
    let repo = paths.host_dir.parent().unwrap_or(&paths.host_dir);
    if is_file(&repo.join("gpu").join("vk").join("vk_main.cpp")) {
        return false;
    }
    let exe = std::env::current_exe().ok();
    let Some(src) = packaged_vk_from(exe.as_deref(), repo, &env("AFTERGLOW_PACKAGED_VK")) else {
        return false;
    };
    let src = src.as_path();
    let dst = paths.vk_lib();
    if let Some(parent) = dst.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    if std::fs::copy(src, &dst).is_err() {
        return false;
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(&dst, std::fs::Permissions::from_mode(0o755));
    }
    let _ = tx.send(Event::Log(format!("renderer: installed {}", dst.display())));
    true
}

/// The launcher's source tree: AFTERGLOW_REPO, bundle, exe/cwd ancestors, or packaged share.
pub fn find_repo_with(
    root: Option<&Path>,
    repo_env: &str,
    packaged_env: &str,
    exe: Option<&Path>,
    cwd: Option<&Path>,
) -> Option<PathBuf> {
    let mut candidates: Vec<PathBuf> = Vec::new();
    if !repo_env.trim().is_empty() {
        candidates.push(PathBuf::from(repo_env.trim()));
    }
    if let Some(root) = root.filter(|r| !r.as_os_str().is_empty()) {
        candidates.push(root.join("converter").join("src"));
        candidates.push(root.to_path_buf());
    }
    let exe_dir = exe.and_then(Path::parent);
    let prefix = exe_dir.and_then(Path::parent);
    // A packaged launcher (<prefix>/bin/...) must not walk out of its prefix into a checkout above it.
    let installed = prefix.filter(|p| crate::layout::under_store(p) || is_dir(&p.join("share").join("afterglow")));
    for start in [exe_dir.map(Path::to_path_buf), cwd.map(Path::to_path_buf)].into_iter().flatten() {
        let mut p: Option<&Path> = Some(&start);
        while let Some(dir) = p {
            candidates.push(dir.to_path_buf());
            if Some(dir) == installed {
                break;
            }
            p = dir.parent();
        }
    }
    // An installed launcher (<prefix>/bin/afterglow-launcher: Nix store, FHS /usr,
    // AppImage $APPDIR/usr) falls back to its own share tree, after any checkout cwd names.
    if let Some(prefix) = prefix {
        candidates.push(prefix.join("share").join("afterglow"));
    }
    if !packaged_env.trim().is_empty() {
        candidates.push(PathBuf::from(packaged_env.trim()));
    }
    candidates.into_iter().find(|c| is_file(&c.join("scripts").join("build.py")) && is_dir(&c.join("host")))
}

pub fn find_repo(root: Option<&Path>) -> Option<PathBuf> {
    find_repo_with(
        root,
        &env("AFTERGLOW_REPO"),
        &env("AFTERGLOW_PACKAGED_REPO"),
        std::env::current_exe().ok().as_deref(),
        std::env::current_dir().ok().as_deref(),
    )
}

/// The launcher's source tree for a layout already found.
pub fn resolve_repo(layout: &Layout) -> Option<PathBuf> {
    let root = if layout.root.as_os_str().is_empty() { None } else { Some(layout.root.as_path()) };
    find_repo(root)
}

/// scripts/.env as scripts/env.py reads it: NAME=VALUE lines, `~` expanded, the
/// environment winning over the file.
pub fn dot_env(repo: &Path) -> Vec<(String, String)> {
    let mut out = Vec::new();
    let Ok(text) = std::fs::read_to_string(repo.join("scripts").join(".env")) else {
        return out;
    };
    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let Some((name, value)) = line.split_once('=') else {
            continue;
        };
        let name = name.trim();
        if name.is_empty() {
            continue;
        }
        let value = value.trim().trim_matches('"').trim_matches('\'');
        out.push((name.to_string(), expand_home(value)));
    }
    out
}

/// The home `~` expands to: USERPROFILE (then HOME) on Windows, HOME elsewhere.
fn home_dir() -> String {
    if cfg!(windows) {
        let profile = env("USERPROFILE");
        if !profile.trim().is_empty() {
            return profile;
        }
    }
    env("HOME")
}

/// `~/x` as the absolute path scripts/env.py's expanduser gives it.
pub fn expand_home(value: &str) -> String {
    let value = value.trim();
    let rest = if cfg!(windows) {
        value.strip_prefix("~/").or_else(|| value.strip_prefix("~\\"))
    } else {
        value.strip_prefix("~/")
    };
    if let Some(rest) = rest {
        let home = home_dir();
        if !home.trim().is_empty() {
            if cfg!(windows) {
                return Path::new(home.trim()).join(rest).to_string_lossy().into_owned();
            }
            return format!("{}/{}", home.trim_end_matches('/'), rest);
        }
    }
    value.to_string()
}

/// One setting for the launcher's own start: the environment first (as
/// scripts/env.py's setdefault), then the last line of scripts/.env naming it.
/// `current` is the environment's value, "" when it is unset.
pub fn env_setting(dot: &[(String, String)], name: &str, current: &str) -> Option<String> {
    if !current.trim().is_empty() {
        return Some(expand_home(current));
    }
    dot.iter().rev().find(|(k, _)| k == name).map(|(_, v)| v.clone()).filter(|v| !v.trim().is_empty())
}

/// User-picked paths remembered across launcher starts.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct SavedPaths {
    pub dump: Option<PathBuf>,
    pub work: Option<PathBuf>,
}

/// Config file storing picked `dump=` / `work=` folders across launches.
pub fn paths_file() -> Option<PathBuf> {
    let override_dir = env("AFTERGLOW_CONFIG_DIR");
    if !override_dir.trim().is_empty() {
        return Some(PathBuf::from(override_dir.trim()).join("launcher_paths.ini"));
    }
    if cfg!(windows) {
        for var in ["APPDATA", "LOCALAPPDATA"] {
            let v = env(var);
            if !v.trim().is_empty() {
                return Some(PathBuf::from(v.trim()).join("Afterglow").join("launcher_paths.ini"));
            }
        }
        let home = env("USERPROFILE");
        return (!home.trim().is_empty())
            .then(|| PathBuf::from(home.trim()).join(".config").join("afterglow").join("launcher_paths.ini"));
    }
    if cfg!(target_os = "macos") {
        let home = env("HOME");
        return (!home.trim().is_empty()).then(|| {
            PathBuf::from(home.trim())
                .join("Library")
                .join("Application Support")
                .join("afterglow")
                .join("launcher_paths.ini")
        });
    }
    let xdg = env("XDG_CONFIG_HOME");
    let base = if !xdg.trim().is_empty() {
        PathBuf::from(xdg.trim())
    } else {
        let home = env("HOME");
        if home.trim().is_empty() {
            return None;
        }
        PathBuf::from(home.trim()).join(".config")
    };
    Some(base.join("afterglow").join("launcher_paths.ini"))
}

pub fn load_saved_paths(file: &Path) -> SavedPaths {
    let mut out = SavedPaths::default();
    let Ok(text) = std::fs::read_to_string(file) else {
        return out;
    };
    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let Some((k, v)) = line.split_once('=') else { continue };
        let val = v.trim();
        if val.is_empty() {
            continue;
        }
        match k.trim() {
            "dump" => out.dump = Some(PathBuf::from(val)),
            "work" => out.work = Some(PathBuf::from(val)),
            _ => {}
        }
    }
    out
}

pub fn save_saved_paths(file: &Path, saved: &SavedPaths) -> bool {
    let mut text = String::new();
    if let Some(d) = &saved.dump {
        text.push_str(&format!("dump={}
", d.display()));
    }
    if let Some(w) = &saved.work {
        text.push_str(&format!("work={}
", w.display()));
    }
    crate::util::write_text(file, &text)
}

/// Fill unset args by priority: flags > env > saved UI picks > scripts/.env.
pub fn seed_args_from(args: &mut Args, repo: Option<&Path>, saved: &SavedPaths, work_env: &str, game_env: &str) {
    let dot = repo.map(dot_env).unwrap_or_default();
    let unset = |v: &Option<String>| v.as_deref().map(str::trim).unwrap_or("").is_empty();
    if unset(&args.game) {
        let work = if !work_env.trim().is_empty() {
            Some(expand_home(work_env))
        } else {
            saved
                .work
                .as_ref()
                .map(|p| p.to_string_lossy().into_owned())
                .or_else(|| env_setting(&dot, "WORK_DIR", ""))
        };
        if let Some(w) = work {
            args.game = Some(w);
        }
    }
    let dump = if !game_env.trim().is_empty() {
        Some(expand_home(game_env))
    } else {
        saved
            .dump
            .as_ref()
            .map(|p| p.to_string_lossy().into_owned())
            .or_else(|| env_setting(&dot, "GAME_DIR", ""))
    };
    if unset(&args.dump) {
        args.dump = dump.clone();
    }
    if unset(&args.romfs) {
        if let Some(d) = dump {
            let dp = Path::new(&d);
            let base = dp.join("base").join("romfs");
            let romfs = if is_dir(&base) { base } else { dp.join("romfs") };
            args.romfs = Some(romfs.to_string_lossy().into_owned());
        }
    }
}

pub fn seed_args_with(args: &mut Args, repo: Option<&Path>, work_env: &str, game_env: &str) {
    seed_args_from(args, repo, &SavedPaths::default(), work_env, game_env);
}

/// `seed_args_with` from the launcher's own environment.
pub fn seed_args(args: &mut Args, repo: Option<&Path>) {
    seed_args_with(args, repo, &env("WORK_DIR"), &env("GAME_DIR"));
}

/// The lift's GAME_DIR: the unpacked dump (or the converted game), never WORK_DIR.
fn game_dir(layout: &Layout, args: &Args) -> Option<PathBuf> {
    args.dump
        .as_deref()
        .filter(|d| !d.trim().is_empty())
        .map(PathBuf::from)
        .or_else(|| {
            if layout.romfs.as_os_str().is_empty() {
                None
            } else {
                layout.romfs.parent().map(Path::to_path_buf)
            }
        })
        .or_else(|| {
            let game = env("GAME_DIR");
            if game.trim().is_empty() { None } else { Some(PathBuf::from(game)) }
        })
}

/// BuildPaths for a layout: the game is WORK_DIR, the source tree supplies the scripts and host/.
pub fn build_paths(layout: &Layout, args: &Args) -> Option<BuildPaths> {
    let repo = resolve_repo(layout)?;
    let mut p = BuildPaths::new(layout.game.clone(), repo.join("host"));
    p.build_script = repo.join("scripts").join("build.py");
    p.lift_script = repo.join("scripts").join("lift.py");
    p.build_vk_script = repo.join("scripts").join("build_vk.py");
    p.game_dir = game_dir(layout, args);
    let afterglow = repo.join("scripts").join("afterglow.sh");
    p.afterglow = if is_file(&afterglow) { Some(afterglow) } else { None };
    let cache = env("AFTERGLOW_OBJCACHE");
    if !cache.trim().is_empty() {
        p.objcache = Some(PathBuf::from(cache));
    }
    Some(p)
}

/// A channel and the receiver for one live job.
pub fn channel() -> (Sender<Event>, Receiver<Event>) {
    mpsc::channel()
}

/// The initial model values (folder, ways, bot-match) from the layout.
pub fn seed_model(model: &mut super::state::LauncherModel, backend: &LiveBackend, start: CheckBadge) {
    let l = &backend.layout;
    if is_dir(&l.game) || (backend.has_work_location() && backend.work_check().is_good()) {
        model.set_game_folder(l.game.clone(), super::state::FolderFrom::Found);
    }
    let mut by_env = false;
    let standin = ways::standin_dir(l, &mut by_env);
    if !standin.as_os_str().is_empty() {
        // The window offers the online package only; the stand-in still resolves
        // behind AG_ONLINE=standin, and no line here names it.
        model.standin.available = true;
        model.standin.usable = true;
    }
    if let Some(o) = l.online.as_ref() {
        model.package.available = true;
        let (usable, detail) = package_readiness(l);
        model.package.usable = usable;
        model.package.detail = detail;
        if !o.package.as_os_str().is_empty() {
            model.package.note = crate::util::show(&o.package);
        }
    }
    let mut note = String::new();
    let way = ways::pick_way(l, None, &mut note, &mut String::new());
    model.way = match way {
        ways::Way::Standin => super::state::Way::Standin,
        ways::Way::Package => super::state::Way::Package,
        ways::Way::None => super::state::Way::None,
    };
    if !note.is_empty() {
        model.log.push(note);
    }
    let mut from = None;
    model.bot_match = cli::botmatch_on(l, &mut from);
    model.convert_offered = l.convert;
    model.dump_check = backend.dump_check();
    model.work_check = backend.work_check();
    model.can_play = backend.can_play_existing();
    // Initial badge before the asynchronous check returns.
    model.check = start;
    model.stage = start.stage();
}

/// What a start with the picked package would do, as `online::plan` reads it: the
/// folder's files, the key, and the G-real gate. Values never enter the line.
pub fn package_readiness(l: &Layout) -> (bool, String) {
    if l.online.is_none() {
        return (false, String::new());
    }
    let plan = crate::online::plan(&crate::cli::online_options(l), &crate::cli::env_of);
    if !plan.on || !plan.problem.is_empty() {
        let why = if plan.problem.is_empty() {
            "Online: the package could not be read.".to_string()
        } else {
            plan.problem.clone()
        };
        return (false, why);
    }
    let detail = if plan.off_pc {
        "Ready: its sign-in runs here first, with its servers off this PC (--online-real).".to_string()
    } else {
        "Ready: the next start signs in with it.".to_string()
    };
    (true, detail)
}

/// The controller check's live backend: `padcheck::Check`'s reading mapped to
/// the window's own snapshot.
pub struct LivePads {
    check: crate::padcheck::Check,
    lines: std::sync::Arc<std::sync::Mutex<Vec<String>>>,
    layout: Layout,
}

impl LivePads {
    pub fn new(layout: &Layout) -> Self {
        let lines = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let sink = lines.clone();
        let logged = layout.clone();
        let check = crate::padcheck::Check::new(&layout.game, Box::new(move |s| {
            // The check's own lines go to the launcher's log (and its console), as
            // controller check already writes its own lines; `say` prints them once.
            crate::cli::say(&logged, s);
            if let Ok(mut l) = sink.lock() {
                if l.len() >= 200 { l.remove(0); }
                l.push(s.to_string());
            }
        }));
        LivePads { check, lines, layout: layout.clone() }
    }

    pub fn take_lines(&self) -> Vec<String> {
        self.lines.lock().map(|mut l| std::mem::take(&mut *l)).unwrap_or_default()
    }
}

impl PadsBackend for LivePads {
    fn from_file(&self) -> bool {
        self.check.opts.from_file > 0
    }

    fn owns_log(&self) -> bool {
        true // (the check's `say` already writes the launcher's log)
    }

    fn take_lines(&mut self) -> Vec<String> {
        LivePads::take_lines(self)
    }

    fn log_line(&mut self, line: &str) {
        crate::cli::say(&self.layout, line);
    }

    fn snapshot(&mut self) -> PadSnapshot {
        let r = self.check.poll();
        let mut xinput = Vec::new();
        for p in 0..4 {
            if r.connected & (1 << p) != 0 { xinput.push(p as u8); }
        }
        let raw_names = if r.sdl_n > 0 { crate::padcheck::sdl_names() } else { Vec::new() };
        let sdl_pads = if r.sdl_n > 0 {
            let n = r.sdl_n as usize;
            let mut names = raw_names.clone();
            if names.len() < n {
                names.extend((names.len()..n).map(|i| format!("SDL pad {i}")));
            }
            names.truncate(n);
            names
        } else {
            Vec::new()
        };
        PadSnapshot {
            xinput,
            sdl_pads,
            sdl: self.check.sdl_summary_with(&r, &raw_names),
            buttons: if r.all_sw == 0 {
                Vec::new()
            } else {
                crate::padcheck::sw_list(r.all_sw)
                    .split(", ")
                    .filter(|s| !s.is_empty())
                    .map(str::to_string)
                    .collect()
            },
            left: (r.all_st[0] as f32 / 32767.0, r.all_st[1] as f32 / 32767.0),
            right: (r.all_st[2] as f32 / 32767.0, r.all_st[3] as f32 / 32767.0),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[cfg(unix)]
    #[test]
    fn the_server_check_reads_the_games_answer() {
        let run = |script: &str, ms| {
            let mut cmd = std::process::Command::new("sh");
            cmd.args(["-c", script]).stdout(std::process::Stdio::piped());
            run_check(cmd, std::time::Duration::from_millis(ms))
        };
        assert_eq!(run("echo a log line; echo '@@done Connected: fine.'", 20_000), Ok("Connected: fine.".to_string()));
        assert_eq!(run("echo '@@error Refused.'; exit 3", 20_000), Err("Refused.".to_string()));
        assert!(run("echo usage", 20_000).unwrap_err().contains("too old"));
        assert!(run("exec sleep 30", 200).unwrap_err().contains("too long"));
    }

    fn temp_dir(name: &str) -> PathBuf {
        let p = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("target")
            .join(format!("afterglow-backend-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&p);
        std::fs::create_dir_all(&p).unwrap();
        p
    }

    #[test]
    fn shader_eta_uses_the_recent_progress_delta() {
        let mut base = None;
        assert_eq!(shader_eta(&mut base, Duration::ZERO, 0.900), None);
        assert_eq!(shader_eta(&mut base, Duration::from_millis(100), 0.910), None);
        let eta = shader_eta(&mut base, Duration::from_secs(1), 0.920).unwrap();
        assert!((eta - 4.0).abs() < 1e-9, "{eta} is not ~4 s (linear from zero gives 0.087)");
        assert_eq!(shader_eta(&mut base, Duration::from_secs(2), 1.0), None);
        assert_eq!(shader_eta(&mut base, Duration::from_secs(3), 0.5), None);
        assert_eq!(base, Some((Duration::from_secs(3), 0.5)));
        assert_eq!(shader_eta(&mut base, Duration::from_secs(4), 0.75), Some(1.0));
    }

    #[test]
    fn prepare_lines_parse_stage_progress_done_and_error() {
        assert_eq!(
            parse_prepare_line("@@stage shaders Preparing shaders"),
            Some(PrepareLine::Stage { key: "shaders".into(), label: "Preparing shaders".into() })
        );
        assert_eq!(parse_prepare_line("@@stage shaders"), Some(PrepareLine::Stage { key: "shaders".into(), label: String::new() }));
        assert_eq!(parse_prepare_line("@@progress 0.250"), Some(PrepareLine::Progress(0.25)));
        assert_eq!(parse_prepare_line("@@progress 1.000"), Some(PrepareLine::Progress(1.0)));
        assert_eq!(parse_prepare_line("@@done shaders"), Some(PrepareLine::Done));
        assert_eq!(
            parse_prepare_line("@@error no usable Vulkan here: the game prepares its shaders at its first start"),
            Some(PrepareLine::Error("no usable Vulkan here: the game prepares its shaders at its first start".into()))
        );
        assert_eq!(
            parse_prepare_line("@@error Afterglow is already running from this game folder"),
            Some(PrepareLine::Error("Afterglow is already running from this game folder".into()))
        );
        assert_eq!(parse_prepare_line("@@progress nope"), None);
        assert_eq!(parse_prepare_line("@@done something-else"), None);
        assert_eq!(parse_prepare_line("vk: prepared 3 programs"), None);
    }

    #[cfg(unix)]
    fn prepare_backend(name: &str, script: &str) -> (LiveBackend, PathBuf) {
        use std::os::unix::fs::PermissionsExt;
        let dir = temp_dir(name);
        let l = Layout {
            root: dir.clone(),
            game: dir.clone(),
            exe: dir.join("afterglow"),
            image: dir.join("sa/image/image.bin"),
            romfs: dir.join("romfs"),
            user: dir.join("user"),
            env_file: dir.join("config/launcher_env.txt"),
            log_file: dir.join("logs/launcher_log.txt"),
            logs_dir: dir.join("logs"),
            config_dir: dir.join("config"),
            ..Layout::default()
        };
        std::fs::create_dir_all(&l.logs_dir).unwrap();
        std::fs::create_dir_all(&l.config_dir).unwrap();
        std::fs::write(&l.env_file, b"AG_GAME_LIB=0\r\n").unwrap();
        std::fs::write(&l.exe, script).unwrap();
        std::fs::set_permissions(&l.exe, std::fs::Permissions::from_mode(0o755)).unwrap();
        let args = crate::cli::Args { game: Some(dir.to_string_lossy().into_owned()), ..Default::default() };
        (LiveBackend { args, layout: l, ..Default::default() }, dir)
    }

    // A parallel test's fork can still hold a just-written fake game open for write (ETXTBSY).
    #[cfg(unix)]
    fn spawn_busy(e: &Event) -> bool {
        matches!(e, Event::Done { ok: false, detail, .. } if detail.contains("os error 26"))
    }

    #[cfg(unix)]
    fn prepare_events(b: &LiveBackend) -> Vec<Event> {
        for _ in 0..50 {
            let (tx, rx) = mpsc::channel();
            b.run_prepare_shaders(tx);
            let evs: Vec<Event> = rx.try_iter().collect();
            if !evs.iter().any(spawn_busy) {
                return evs;
            }
            thread::sleep(Duration::from_millis(10));
        }
        panic!("the fake game stayed busy (ETXTBSY)");
    }

    #[cfg(unix)]
    #[test]
    fn prepare_shaders_reports_stage_progress_and_done() {
        let (backend, dir) = prepare_backend(
            "backend-prepare-ok",
            "#!/bin/sh\nprintf '@@stage scan Scanning game shaders\\n@@progress 1.000\\n@@stage translate Translating shaders\\n'\nprintf '@@progress 0.500\\n@@stage warm Warming GPU pipelines\\n'\nprintf '@@done shaders\\n'\nexit 0\n",
        );
        let evs = prepare_events(&backend);
        assert!(
            evs.iter().any(|e| matches!(e, Event::Progress { step: BuildStep::Shaders, done: 500, total: 1000, percent: Some(50), .. })),
            "{evs:?}"
        );
        let stages: Vec<_> = evs.iter().filter_map(|e| if let Event::ShaderStage(s) = e { Some(s.as_str()) } else { None }).collect();
        assert_eq!(stages, ["Scanning game shaders", "Translating shaders", "Warming GPU pipelines"]);
        assert!(evs.iter().any(|e| matches!(e, Event::Log(s) if s == "shaders: Translating shaders")), "{evs:?}");
        assert!(evs.iter().any(|e| matches!(e, Event::Done { ok: true, heading, .. } if heading == "Prepare shaders")), "{evs:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn prepare_shaders_reports_the_error_line_and_exit_code() {
        let (backend, dir) = prepare_backend(
            "backend-prepare-error",
            "#!/bin/sh\nprintf '@@error no usable Vulkan here\\n'\nexit 3\n",
        );
        let evs = prepare_events(&backend);
        assert!(
            evs.iter().any(|e| matches!(e, Event::Done { ok: false, heading, detail } if heading == "Prepare shaders" && detail == "no usable Vulkan here")),
            "{evs:?}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn prepare_shaders_can_be_cancelled() {
        let (backend, dir) = prepare_backend(
            "backend-prepare-cancel",
            "#!/bin/sh\nprintf '@@stage shaders Preparing shaders\\n'\nexec sleep 30\n",
        );
        let lock = dir.join("afterglow_prepared.bin.warming");
        std::fs::write(&lock, b"held").unwrap();
        let mut tries = 0;
        let rx = loop {
            let (tx, rx) = mpsc::channel();
            backend.start_prepare_shaders(tx);
            let mut waited = 0;
            let mut evs = Vec::new();
            while backend.active_stop.lock().map(|g| g.is_none()).unwrap_or(true) && waited < 200 {
                thread::sleep(Duration::from_millis(10));
                waited += 1;
                evs.extend(rx.try_iter());
                if evs.iter().any(spawn_busy) {
                    break;
                }
            }
            let busy = evs.iter().any(spawn_busy);
            if waited < 200 && !busy {
                break rx;
            }
            tries += 1;
            assert!(tries < 50 && (busy || rx.try_iter().any(|e| spawn_busy(&e))), "the child was never registered");
        };
        backend.cancel_active();
        assert!(backend.is_cancelled());
        let mut cancelled = false;
        while let Ok(ev) = rx.recv_timeout(Duration::from_secs(5)) {
            if matches!(ev, Event::Cancelled { ref what, .. } if what == "Prepare shaders") {
                cancelled = true;
                break;
            }
        }
        assert!(cancelled, "no Cancelled event");
        assert!(!lock.exists(), "a stopped run left its lock: the next one would take it for a driver crash");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn prepare_shaders_forwards_launcher_env_and_runs_headless() {
        let (backend, dir) = prepare_backend(
            "backend-prepare-env",
            "#!/bin/sh\nprintf 'probe AG_SH2_PROBE=%s HOS_SH2_EMPTY=%s HOS_HEADLESS=%s\\n' \"${AG_SH2_PROBE-unset}\" \"${HOS_SH2_EMPTY-unset}\" \"${HOS_HEADLESS-unset}\"\nprintf '@@done shaders\\n'\nexit 0\n",
        );
        std::fs::write(&backend.layout.env_file, b"AG_GAME_LIB=0\nAG_SH2_PROBE=hello\nHOS_SH2_EMPTY=\n").unwrap();
        std::env::set_var("HOS_SH2_EMPTY", "present");
        let evs = prepare_events(&backend);
        std::env::remove_var("HOS_SH2_EMPTY");
        assert!(
            evs.iter().any(|e| matches!(e, Event::Log(s) if s == "probe AG_SH2_PROBE=hello HOS_SH2_EMPTY=unset HOS_HEADLESS=1")),
            "{evs:?}"
        );
        assert!(evs.iter().any(|e| matches!(e, Event::Done { ok: true, heading, .. } if heading == "Prepare shaders")), "{evs:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn prepare_shaders_ignores_the_launch_wrapper() {
        use std::os::unix::fs::PermissionsExt;
        let (backend, dir) = prepare_backend("backend-prepare-wrapper", "#!/bin/sh\nprintf '@@done shaders\\n'\nexit 0\n");
        let sentinel = dir.join("wrapper-ran");
        let wrapper = dir.join("wrapper.sh");
        std::fs::write(&wrapper, format!("#!/bin/sh\ntouch '{}'\nexit 0\n", sentinel.display())).unwrap();
        std::fs::set_permissions(&wrapper, std::fs::Permissions::from_mode(0o755)).unwrap();
        std::fs::write(
            &backend.layout.env_file,
            format!("AG_GAME_LIB=0\nAG_LAUNCH_ARGS={} --anything\n", wrapper.display()),
        )
        .unwrap();
        let evs = prepare_events(&backend);
        assert!(!sentinel.exists(), "the AG_LAUNCH_ARGS wrapper was run");
        assert!(evs.iter().any(|e| matches!(e, Event::Done { ok: true, heading, .. } if heading == "Prepare shaders")), "{evs:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn prepare_shaders_cancelled_before_start_spawns_nothing() {
        let sentinel = std::env::temp_dir().join(format!("afterglow-prepare-never-{}", std::process::id()));
        let _ = std::fs::remove_file(&sentinel);
        let (backend, dir) = prepare_backend(
            "backend-prepare-precancel",
            &format!("#!/bin/sh\ntouch '{}'\nprintf '@@done shaders\\n'\nexit 0\n", sentinel.display()),
        );
        backend.cancel_active();
        assert!(backend.is_cancelled());
        let evs = prepare_events(&backend);
        assert!(!sentinel.exists(), "the child was spawned after cancellation");
        assert!(evs.iter().any(|e| matches!(e, Event::Cancelled { what, .. } if what == "Prepare shaders")), "{evs:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn prepare_shaders_without_done_marker_is_a_failure() {
        let (backend, dir) = prepare_backend("backend-prepare-nodone", "#!/bin/sh\nexit 0\n");
        let evs = prepare_events(&backend);
        assert!(
            evs.iter().any(|e| matches!(e, Event::Done { ok: false, heading, detail } if heading == "Prepare shaders" && detail == "the game exited without completing shader preparation")),
            "{evs:?}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_dump_folder_is_not_the_work_dir() {
        let dump = temp_dir("dump");
        std::fs::create_dir_all(dump.join("exefs")).unwrap();
        std::fs::create_dir_all(dump.join("romfs")).unwrap();
        let mut backend = LiveBackend::default();
        backend.args.game = Some("/work/game".into());
        backend.set_game_folder(dump.clone());
        assert_eq!(backend.args.dump.as_deref(), Some(dump.to_str().unwrap()));
        assert_eq!(
            backend.args.romfs.as_deref(),
            Some(dump.join("romfs").to_str().unwrap())
        );
        assert_eq!(backend.args.game.as_deref(), Some("/work/game"));
        let _ = std::fs::remove_dir_all(&dump);
    }

    #[test]
    fn build_paths_prefer_the_dump_then_the_romfs_parent() {
        let mut layout = Layout::default();
        layout.game = PathBuf::from("/work/game");
        layout.romfs = PathBuf::from("/converted/romfs");
        let mut args = Args::default();
        args.dump = Some("/unpacked".into());
        assert_eq!(game_dir(&layout, &args), Some(PathBuf::from("/unpacked")));
        args.dump = None;
        assert_eq!(game_dir(&layout, &args), Some(PathBuf::from("/converted")));
    }

    #[test]
    fn a_lift_is_offered_before_the_no_game_problem() {
        let dump = temp_dir("cold");
        std::fs::create_dir_all(dump.join("exefs")).unwrap();
        for m in ["main", "subsdk0", "sdk"] {
            std::fs::write(dump.join("exefs").join(m), b"NSO0").unwrap();
        }
        std::fs::create_dir_all(dump.join("romfs").join("msg")).unwrap();
        let work = temp_dir("cold-work");
        let mut layout = Layout::default();
        layout.game = work.clone();
        layout.romfs = dump.join("romfs");
        layout.problem = "Your game is not converted yet.".into();
        let mut paths = BuildPaths::new(&work, &work);
        paths.game_dir = Some(dump.clone());
        let mut args = Args::default();
        args.game = Some(work.to_string_lossy().into_owned());
        let mut backend = LiveBackend { args, layout, paths: Some(paths), ..Default::default() };
        assert_eq!(backend.check().0, CheckBadge::NeedsLift);
        let saved_game = backend.args.game.take();
        assert_eq!(backend.check().0, CheckBadge::NeedsDump);
        backend.args.game = saved_game;
        backend.layout.romfs = PathBuf::new();
        backend.paths.as_mut().unwrap().game_dir = None;
        assert_eq!(backend.check().0, CheckBadge::NeedsDump);
        let _ = std::fs::remove_dir_all(&dump);
        let _ = std::fs::remove_dir_all(&work);
    }
    #[test]
    fn scripts_dot_env_seeds_the_work_and_dump_folders() {
        let repo = temp_dir("dotenv");
        std::fs::create_dir_all(repo.join("scripts")).unwrap();
        std::fs::create_dir_all(repo.join("host")).unwrap();
        std::fs::write(repo.join("scripts").join("build.py"), "").unwrap();
        std::fs::write(
            repo.join("scripts").join(".env"),
            "# local paths\nWORK_DIR=~/afterglow-work\nGAME_DIR=\"/dumps/my game\"\n",
        )
        .unwrap();
        let home = home_dir();
        assert!(!home.trim().is_empty());
        let mut args = Args::default();
        seed_args_with(&mut args, Some(&repo), "", "");
        let expected_work = if cfg!(windows) {
            Path::new(home.trim()).join("afterglow-work")
        } else {
            PathBuf::from(format!("{}/afterglow-work", home.trim_end_matches('/')))
        };
        assert_eq!(args.game.as_deref(), expected_work.to_str());
        assert_eq!(args.dump.as_deref(), Some("/dumps/my game"));
        let romfs = Path::new("/dumps/my game").join("romfs");
        assert_eq!(args.romfs.as_deref(), romfs.to_str());

        // --game/--dump/--romfs win over everything.
        let mut flags = Args {
            game: Some("/flag/work".into()),
            dump: Some("/flag/dump".into()),
            romfs: Some("/flag/romfs".into()),
            ..Args::default()
        };
        seed_args_with(&mut flags, Some(&repo), "/env/work", "/env/dump");
        assert_eq!(flags.game.as_deref(), Some("/flag/work"));
        assert_eq!(flags.dump.as_deref(), Some("/flag/dump"));
        assert_eq!(flags.romfs.as_deref(), Some("/flag/romfs"));

        // The environment wins over scripts/.env, as scripts/env.py's setdefault.
        let mut from_env = Args::default();
        seed_args_with(&mut from_env, Some(&repo), "/env/work", "/env/dump");
        assert_eq!(from_env.game.as_deref(), Some("/env/work"));
        assert_eq!(from_env.dump.as_deref(), Some("/env/dump"));
        let romfs = Path::new("/env/dump").join("romfs");
        assert_eq!(from_env.romfs.as_deref(), romfs.to_str());
        let _ = std::fs::remove_dir_all(&repo);
    }

    #[test]
    fn expand_home_expands_only_a_tilde_home_prefix() {
        let home = home_dir();
        assert!(!home.trim().is_empty());
        let expected = if cfg!(windows) {
            Path::new(home.trim()).join("x")
        } else {
            PathBuf::from(format!("{}/x", home.trim_end_matches('/')))
        };
        assert_eq!(expand_home("~/x"), expected.to_str().unwrap());
        assert_eq!(expand_home("/abs"), "/abs");
        assert_eq!(expand_home("x~"), "x~");
        if cfg!(windows) {
            assert_eq!(expand_home("~\\x"), expected.to_str().unwrap());
        }
    }

    #[test]
    fn dot_env_keeps_the_last_line_and_drops_the_quotes() {
        let repo = temp_dir("dotenv-parse");
        std::fs::create_dir_all(repo.join("scripts")).unwrap();
        std::fs::write(repo.join("scripts").join(".env"), "WORK_DIR=/one\n# stop\nWORK_DIR = /two \nGAME_DIR=''/games/my dump'\nnot a line\n").unwrap();
        let dot = dot_env(&repo);
        assert_eq!(dot, vec![
            ("WORK_DIR".to_string(), "/one".to_string()),
            ("WORK_DIR".to_string(), "/two".to_string()),
            ("GAME_DIR".to_string(), "/games/my dump".to_string()),
        ]);
        assert_eq!(env_setting(&dot, "WORK_DIR", ""), Some("/two".to_string()));
        assert_eq!(env_setting(&dot, "WORK_DIR", "/from/env"), Some("/from/env".to_string()));
        assert_eq!(env_setting(&dot, "NONE", ""), None);
        let _ = std::fs::remove_dir_all(&repo);
    }

    #[test]
    fn the_badge_lands_after_the_failed_run() {
        let backend = LiveBackend::default();
        let (tx, rx) = mpsc::channel();
        backend.send_result(&tx, false, "Lift", "lift.py failed; see the log".to_string(), CheckBadge::NeedsLift, Vec::new());
        drop(backend);
        let events: Vec<Event> = rx.try_iter().collect();
        assert_eq!(events.len(), 2);
        assert!(matches!(events[0], Event::Done { ok: false, .. }));
        assert!(matches!(events[1], Event::Checked(CheckBadge::NeedsLift, _)));

        // In this order the model keeps the fresh badge, not "Not checked".
        let mut model = super::super::state::LauncherModel::new();
        for e in events {
            match e {
                Event::Done { ok, heading, detail } => model.finish(ok, &heading, &detail),
                Event::Checked(badge, _) => model.apply_check(badge),
                _ => {}
            }
        }
        assert_eq!(model.check, CheckBadge::NeedsLift);
        assert_eq!(model.stage, super::super::state::SetupStage::Lift);

        // The old order is the bug: finish(false, ..) clears the badge.
        let mut wiped = super::super::state::LauncherModel::new();
        wiped.apply_check(CheckBadge::NeedsLift);
        wiped.finish(false, "Lift", "lift.py failed");
        assert_eq!(wiped.check, CheckBadge::Unknown);
    }

    #[test]
    fn a_package_that_cannot_be_read_is_not_usable() {
        let dir = temp_dir("online-bad");
        let pkg = dir.join("package");
        std::fs::create_dir_all(&pkg).unwrap();
        let mut layout = Layout::default();
        layout.online = Some(crate::layout::Online { package: pkg.clone(), ..Default::default() });
        let (usable, detail) = package_readiness(&layout);
        assert!(!usable);
        assert!(detail.contains("user") && detail.contains("beta"), "{}", detail);
        // No package at all: nothing to say.
        let (usable, detail) = package_readiness(&Layout::default());
        assert!(!usable && detail.is_empty());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn the_online_settings_keep_the_argument_in_step() {
        let dir = temp_dir("online-args");
        let user = dir.join("user");
        std::fs::create_dir_all(&user).unwrap();
        std::fs::write(user.join("launcher_env.txt"), "").unwrap();
        let pkg = dir.join("package");
        std::fs::create_dir_all(&pkg).unwrap();
        let mut args = Args::default();
        args.game = Some(dir.to_string_lossy().into_owned());
        args.user = Some(user.to_string_lossy().into_owned());
        let mut backend = LiveBackend { args, ..Default::default() };
        backend.refresh();
        assert!(backend.set_online_package(&pkg));
        assert_eq!(backend.args.online_package.as_deref(), Some(pkg.to_str().unwrap()));
        assert_eq!(backend.layout.online.as_ref().map(|o| o.package.clone()), Some(pkg.clone()));
        assert!(backend.set_online_use(false));
        assert_eq!(crate::envfile::setting(&backend.layout, "AG_ONLINE"), "off");
        // The row's own off: no way at all, and no line about it, though the package stays.
        let (mut n, mut p) = (String::new(), String::new());
        assert_eq!(crate::ways::pick_way(&backend.layout, None, &mut n, &mut p), crate::ways::Way::None);
        assert!(n.is_empty() && p.is_empty());
        assert!(backend.clear_online_package());
        assert_eq!(backend.args.online_package, None);
        assert!(backend.layout.online.is_none());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn live_pads_show_sdl_own_the_log_and_read_the_ini() {
        let _k = crate::padcheck::PAD_ENV.lock().unwrap_or_else(|e| e.into_inner());
        std::env::set_var("AG_PADTEST_XINPUT", "off");
        std::env::set_var("HOS_NO_SDL", "1");
        let dir = crate::util::TestDir::new("backend-live-pads");
        crate::util::write_text(&dir.join(crate::ini::FILE_NAME), "options_version=5\npad_l=-1\n");
        let mut layout = Layout::default();
        layout.game = dir.to_path_buf();
        let mut pads = LivePads::new(&layout);
        let snap = pads.snapshot();
        assert!(pads.owns_log(), "LivePads writes the check's lines itself");
        assert!(pads.from_file(), "afterglow_options.ini sets pad_l=");
        assert_eq!(snap.sdl, "SDL: off (HOS_NO_SDL)");
        assert!(!snap.summary().contains(", )."), "{}", snap.summary());
        assert_eq!(snap.pad_names(), Vec::<String>::new());
        let mut plain = LivePads::new(&Layout::default());
        assert!(!plain.from_file(), "no afterglow_options.ini: the defaults");
        assert_eq!(plain.snapshot().sdl, "SDL: off (HOS_NO_SDL)");
        std::env::remove_var("AG_PADTEST_XINPUT");
        std::env::remove_var("HOS_NO_SDL");
    }

    #[test]
    fn turning_off_a_knob_clears_a_started_env_var() {
        let dir = temp_dir("knob-clear-env");
        let user = dir.join("user");
        std::fs::create_dir_all(&user).unwrap();
        std::fs::write(user.join("launcher_env.txt"), "AG_FAST=0\n").unwrap();
        let mut args = Args::default();
        args.game = Some(dir.to_string_lossy().into_owned());
        args.user = Some(user.to_string_lossy().into_owned());
        let mut backend = LiveBackend { args, ..Default::default() };
        backend.refresh();
        assert!(backend.set_knob("RX_VK_RECLEAR_TAKE", true));
        // Simulate prepare_with_way applying launcher_env.txt to the process env.
        crate::envfile::apply_env_file(&backend.layout);
        assert_eq!(crate::envfile::setting(&backend.layout, "RX_VK_RECLEAR_TAKE"), "1");
        assert!(backend.set_knob("RX_VK_RECLEAR_TAKE", false));
        assert_eq!(crate::envfile::setting(&backend.layout, "RX_VK_RECLEAR_TAKE"), "");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn saved_paths_round_trip_and_seed_priority() {
        let dir = temp_dir("saved-paths");
        let file = dir.join("launcher_paths.ini");
        save_saved_paths(&file, &SavedPaths { dump: Some(PathBuf::from("/saved/dump")), work: None });
        let loaded = load_saved_paths(&file);
        assert_eq!(loaded.dump, Some(PathBuf::from("/saved/dump")));
        assert_eq!(loaded.work, None);
        // Saved UI picks override scripts/.env, while env vars and flags win.
        let repo = dir.join("repo");
        std::fs::create_dir_all(repo.join("scripts")).unwrap();
        std::fs::write(repo.join("scripts").join(".env"), "WORK_DIR=/repo/work
GAME_DIR=/repo/dump
").unwrap();
        let saved = SavedPaths { dump: Some(PathBuf::from("/saved/dump")), work: Some(PathBuf::from("/saved/work")) };
        let mut args = Args::default();
        seed_args_from(&mut args, Some(&repo), &saved, "", "");
        assert_eq!(args.dump.as_deref(), Some("/saved/dump"));
        assert_eq!(args.game.as_deref(), Some("/saved/work"));
        let romfs = Path::new("/saved/dump").join("romfs");
        assert_eq!(args.romfs.as_deref(), romfs.to_str());
        let mut from_env = Args::default();
        seed_args_from(&mut from_env, Some(&repo), &saved, "/env/work", "/env/dump");
        assert_eq!(from_env.dump.as_deref(), Some("/env/dump"));
        assert_eq!(from_env.game.as_deref(), Some("/env/work"));
        // Separate setters leave the other folder intact.
        let mut backend = LiveBackend::default();
        backend.set_dump_folder(PathBuf::from("/a/dump"));
        backend.set_work_folder(PathBuf::from("/b/work"));
        assert_eq!(backend.args.dump.as_deref(), Some("/a/dump"));
        assert_eq!(backend.args.game.as_deref(), Some("/b/work"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn game_and_work_folder_checker_marks_good_and_bad() {
        let dir = temp_dir("folder-check");
        let empty = dir.join("empty");
        std::fs::create_dir_all(&empty).unwrap();
        assert!(matches!(check_dump_dir(&empty), FolderCheck::Bad(ref s) if s == "missing exefs"));
        let nsp = dir.join("game.nsp");
        std::fs::write(&nsp, b"x").unwrap();
        assert!(check_dump_dir(&nsp).is_bad());

        let missing_sdk = dir.join("missing-sdk");
        std::fs::create_dir_all(missing_sdk.join("exefs")).unwrap();
        std::fs::write(missing_sdk.join("exefs/main"), b"NSO0").unwrap();
        std::fs::write(missing_sdk.join("exefs/subsdk0"), b"NSO0").unwrap();
        assert!(matches!(check_dump_dir(&missing_sdk), FolderCheck::Bad(ref s) if s == "missing exefs/sdk"));

        let bad_magic = dir.join("bad-magic");
        std::fs::create_dir_all(bad_magic.join("exefs")).unwrap();
        std::fs::write(bad_magic.join("exefs/main"), b"XXXX").unwrap();
        std::fs::write(bad_magic.join("exefs/subsdk0"), b"NSO0").unwrap();
        std::fs::write(bad_magic.join("exefs/sdk"), b"NSO0").unwrap();
        assert!(matches!(check_dump_dir(&bad_magic), FolderCheck::Bad(ref s) if s.contains("not NSO")));

        let good = dir.join("good-dump");
        std::fs::create_dir_all(good.join("base/exefs")).unwrap();
        for m in ["main", "subsdk0", "sdk"] {
            std::fs::write(good.join("base/exefs").join(m), b"NSO0").unwrap();
        }
        let romfs = good.join("base/romfs");
        std::fs::create_dir_all(&romfs).unwrap();
        assert!(matches!(check_dump_dir(&good), FolderCheck::Bad(ref s) if s == "empty romfs"));
        std::fs::write(romfs.join("other.bin"), b"x").unwrap();
        assert!(matches!(check_dump_dir(&good), FolderCheck::Bad(ref s) if s == "not Duskbloods romfs"));
        std::fs::create_dir_all(romfs.join("msg")).unwrap();
        assert!(check_dump_dir(&good).is_good());

        assert!(matches!(check_work_dir(Path::new("/nix/store/x"), Some(&good)), FolderCheck::Bad(_)));
        assert!(matches!(check_work_dir(&good.join("base"), Some(&good)), FolderCheck::Bad(ref s) if s == "same as dump"));
        let work = dir.join("work");
        std::fs::create_dir_all(&work).unwrap();
        assert!(check_work_dir(&work, Some(&good)).is_good());

        let mut backend = LiveBackend::default();
        backend.set_dump_folder(missing_sdk.clone());
        backend.set_work_folder(work.clone());
        assert_eq!(backend.check().0, CheckBadge::NeedsDump);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn drive_forwards_weighted_percent_eta_and_elapsed_ticks() {
        let dir = temp_dir("drive-progress");
        let pjson = dir.join("prog.json");
        let mut spec = rebuild::CommandSpec::new("sh");
        spec.args.push("-c".into());
        spec.args.push(
            format!(
                "printf '%s' '{{\"step\":\"compile\",\"done\":0,\"total\":10,\"percent\":0,\"eta_seconds\":null,\"elapsed\":0.0,\"finished\":false,\"failed\":false}}' > {p}; sleep 1.15; \
                 printf '%s' '{{\"step\":\"compile\",\"done\":2,\"total\":10,\"percent\":45,\"eta_seconds\":65.0,\"elapsed\":1.2,\"finished\":false,\"failed\":false}}' > {p}; sleep 0.2",
                p = pjson.display()
            )
            .into(),
        );
        let run = BuildRun::spawn_spec(spec, pjson.clone()).unwrap();
        let (tx, rx) = mpsc::channel();
        let backend = LiveBackend::default();
        assert!(backend.drive(run, &tx, "test"));
        let progresses: Vec<_> = rx
            .try_iter()
            .filter_map(|e| match e {
                Event::Progress { step, done, total, percent, eta_seconds, elapsed } => Some((step, done, total, percent, eta_seconds, elapsed)),
                _ => None,
            })
            .collect();
        assert!(progresses.iter().any(|p| p.1 == 0 && p.5.as_secs() >= 1), "expected 1s elapsed tick: {progresses:?}");
        assert!(progresses.iter().any(|p| p.1 == 2 && p.3 == Some(45) && p.4 == Some(65.0)), "expected weighted % and eta: {progresses:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn work_dir_check_enforces_user_read_and_write_permissions() {
        use std::os::unix::fs::PermissionsExt;
        if crate::sys::is_root() { return; }
        let dir = temp_dir("work-perms");
        let target = dir.join("work");
        std::fs::create_dir_all(&target).unwrap();
        assert!(check_work_dir(&target, None).is_good());

        std::fs::set_permissions(&target, std::fs::Permissions::from_mode(0o500)).unwrap();
        assert!(matches!(check_work_dir(&target, None), FolderCheck::Bad(ref s) if s == "not writable"));

        std::fs::set_permissions(&target, std::fs::Permissions::from_mode(0o300)).unwrap();
        assert!(matches!(check_work_dir(&target, None), FolderCheck::Bad(ref s) if s == "not readable"));

        std::fs::set_permissions(&target, std::fs::Permissions::from_mode(0o000)).unwrap();
        assert!(matches!(check_work_dir(&target, None), FolderCheck::Bad(ref s) if s == "not readable/writable"));

        std::fs::set_permissions(&target, std::fs::Permissions::from_mode(0o755)).unwrap();
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn work_dir_check_handles_concurrent_and_repeated_probes() {
        let dir = temp_dir("work-concurrent-probes");
        let target = dir.join("work");
        std::fs::create_dir_all(&target).unwrap();
        let handles: Vec<_> = (0..8)
            .map(|_| {
                let p = target.clone();
                thread::spawn(move || {
                    for _ in 0..25 {
                        assert!(check_work_dir(&p, None).is_good());
                    }
                })
            })
            .collect();
        for h in handles {
            h.join().unwrap();
        }
        let leftovers: Vec<_> = std::fs::read_dir(&target)
            .unwrap()
            .filter_map(|e| e.ok())
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .collect();
        assert!(leftovers.is_empty(), "leftover probe files: {leftovers:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn play_on_a_busy_folder_shows_the_refusal() {
        let dir = temp_dir("play_busy_folder");
        let work = dir.join("work");
        let romfs = dir.join("dump").join("romfs");
        std::fs::create_dir_all(work.join("sa").join("image")).unwrap();
        std::fs::create_dir_all(work.join("config")).unwrap();
        std::fs::create_dir_all(romfs.join("msg")).unwrap();
        std::fs::write(work.join("sa").join("image").join("image.bin"), b"img").unwrap();
        std::fs::write(work.join(crate::layout::con_name()), b"exe").unwrap();
        let lock = work.join("config").join(crate::ini::LOCK_NAME);
        let held = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(false).open(&lock).unwrap();
        held.try_lock().unwrap(); // (a second handle, as the running game holds it)
        let backend = LiveBackend::new(Args {
            game: Some(work.to_string_lossy().into_owned()),
            romfs: Some(romfs.to_string_lossy().into_owned()),
            ..Default::default()
        });
        let (tx, rx) = mpsc::channel();
        backend.start_play(tx, None);
        let done = rx.iter().find(|e| matches!(e, Event::Done { .. }));
        assert!(
            matches!(&done, Some(Event::Done { ok: false, detail, .. }) if detail == "Afterglow is already running from this game folder"),
            "{done:?}"
        );
        drop(held);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn refresh_clears_missing_exe_problem_after_build() {
        let dir = temp_dir("refresh_after_build");
        let work = dir.join("work");
        let romfs = dir.join("dump").join("romfs");
        std::fs::create_dir_all(work.join("sa").join("image")).unwrap();
        std::fs::create_dir_all(romfs.join("msg")).unwrap();
        std::fs::write(work.join("sa").join("image").join("image.bin"), b"img").unwrap();
        let mut backend = LiveBackend::new(Args {
            game: Some(work.to_string_lossy().into_owned()),
            romfs: Some(romfs.to_string_lossy().into_owned()),
            ..Default::default()
        });
        assert!(!backend.layout.problem.is_empty());

        std::fs::write(work.join(crate::layout::con_name()), b"exe").unwrap();
        backend.refresh();
        assert!(backend.layout.problem.is_empty(), "problem remained: {}", backend.layout.problem);

        let mut status = String::new();
        assert!(cli::prepare_with_way(&backend.layout, true, &mut status, None), "status: {status}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn emit_log_persists_build_output_to_launcher_log_file() {
        let dir = temp_dir("log-persist");
        let mut backend = LiveBackend::default();
        backend.layout.user = dir.join("user");
        backend.layout.log_file = backend.layout.user.join("launcher_log.txt");
        let (tx, rx) = mpsc::channel();
        backend.emit_log(&tx, "build.py: ld.lld: error: undefined symbol");
        let evs: Vec<_> = rx.try_iter().collect();
        assert_eq!(evs.len(), 1);
        let written = std::fs::read_to_string(&backend.layout.log_file).unwrap();
        assert!(written.contains("build.py: ld.lld: error: undefined symbol"), "{written}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn cancel_active_stops_driven_child_and_marks_cancelled() {
        let dir = temp_dir("backend-cancel");
        let pjson = dir.join("prog.json");
        let mut spec = rebuild::CommandSpec::new("sh");
        spec.args.push("-c".into());
        spec.args.push("sleep 30".into());
        let run = BuildRun::spawn_spec(spec, pjson).unwrap();
        let (tx, _rx) = mpsc::channel();
        let backend = LiveBackend::default();
        let stopper = backend.clone();
        let jh = thread::spawn(move || {
            thread::sleep(Duration::from_millis(120));
            stopper.cancel_active();
        });
        assert!(!backend.drive(run, &tx, "sleep"));
        assert!(backend.is_cancelled());
        let _ = jh.join();
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn find_repo_prefers_cwd_checkout_over_prefix_share() {
        // Outside the repo tree: an ancestor walk from target/ would reach the real checkout.
        let d = std::env::temp_dir().join(format!("afterglow-repo-cwd-share-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&d).unwrap();
        let prefix = d.join("prefix");
        let pkg = prefix.join("share").join("afterglow");
        let dev = d.join("dev");
        for r in [pkg.as_path(), dev.as_path()] {
            std::fs::create_dir_all(r.join("scripts")).unwrap();
            std::fs::create_dir_all(r.join("host")).unwrap();
            std::fs::write(r.join("scripts").join("build.py"), "").unwrap();
        }
        let exe = prefix.join("bin").join("afterglow-launcher");
        std::fs::create_dir_all(exe.parent().unwrap()).unwrap();
        std::fs::write(&exe, b"").unwrap();
        assert_eq!(find_repo_with(None, "", "", Some(&exe), Some(&dev)), Some(dev.clone()));
        let elsewhere = d.join("elsewhere");
        std::fs::create_dir_all(&elsewhere).unwrap();
        assert_eq!(find_repo_with(None, "", "", Some(&exe), Some(&elsewhere)), Some(pkg.clone()));
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn packaged_prefixes_and_vk_fallback_work_without_env_overrides() {
        use crate::util::TestDir;
        for p in ["/usr/bin", "/opt/afterglow/bin", "/tmp/.mount_Afterg123/usr/bin", "/lib/x86_64-linux-gnu"] {
            assert!(matches!(check_work_dir(Path::new(p), None), FolderCheck::Bad(_)), "{p}");
        }
        assert!(matches!(
            check_work_dir(Path::new("/tmp/.mount_Afterg123/usr/bin"), None),
            FolderCheck::Bad(ref s) if s == "read-only packaged path"
        ));
        let d = TestDir::new("backend_packaged_vk");
        let prefix = d.join("usr");
        let repo = prefix.join("share").join("afterglow");
        std::fs::create_dir_all(prefix.join("bin")).unwrap();
        std::fs::create_dir_all(prefix.join("lib").join("afterglow")).unwrap();
        std::fs::create_dir_all(repo.join("scripts")).unwrap();
        std::fs::create_dir_all(repo.join("host")).unwrap();
        std::fs::write(repo.join("scripts").join("build.py"), "").unwrap();
        let exe = prefix.join("bin").join("afterglow-launcher");
        std::fs::write(&exe, b"").unwrap();
        let vk = prefix.join("lib").join("afterglow").join("afterglow_vk.so");
        std::fs::write(&vk, b"vk").unwrap();

        // The launcher under <prefix>/bin finds <prefix>/share/afterglow.
        assert_eq!(find_repo_with(None, "", "", Some(&exe), None), Some(repo.clone()));
        // The packaged renderer sits beside the executable's prefix or the share tree's prefix.
        assert_eq!(packaged_vk_from(Some(&exe), &repo, ""), Some(vk.clone()));
        assert_eq!(packaged_vk_from(None, &repo, ""), Some(vk.clone()));
        // AFTERGLOW_PACKAGED_VK still wins when set.
        let alt = d.join("alt.so");
        std::fs::write(&alt, b"alt").unwrap();
        assert_eq!(packaged_vk_from(Some(&exe), &repo, alt.to_str().unwrap()), Some(alt));
        // Nothing when neither exists.
        std::fs::remove_file(&vk).unwrap();
        assert_eq!(packaged_vk_from(Some(&exe), &repo, ""), None);
    }

    #[test]
    fn find_repo_prefers_cwd_checkout_over_packaged_fallback_and_quick_badge_skips_setup() {
        let dir = std::env::temp_dir().join(format!("afterglow-repo-order-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let dev = dir.join("dev");
        let pkg = dir.join("pkg/share/afterglow");
        for d in [&dev, &pkg] {
            std::fs::create_dir_all(d.join("scripts")).unwrap();
            std::fs::create_dir_all(d.join("host")).unwrap();
            std::fs::write(d.join("scripts/build.py"), "").unwrap();
        }
        assert_eq!(find_repo_with(None, "", pkg.to_str().unwrap(), None, Some(&dir)), Some(pkg.clone()));
        assert_eq!(find_repo_with(None, "", pkg.to_str().unwrap(), None, Some(&dev)), Some(dev.clone()));

        let dump = dir.join("dump");
        std::fs::create_dir_all(dump.join("exefs")).unwrap();
        for m in ["main", "subsdk0", "sdk"] {
            std::fs::write(dump.join("exefs").join(m), b"NSO0").unwrap();
        }
        std::fs::create_dir_all(dump.join("romfs/msg")).unwrap();
        let work = dir.join("work");
        std::fs::create_dir_all(work.join("sa/gen")).unwrap();
        std::fs::create_dir_all(work.join("sa/image")).unwrap();
        std::fs::write(work.join("sa/gen/code_000.c"), "void f(void){}\n").unwrap();
        std::fs::write(work.join("sa/image/image.bin"), b"x").unwrap();
        std::fs::write(work.join(crate::layout::vk_name()), b"x").unwrap();
        std::fs::write(work.join(crate::layout::con_name()), b"x").unwrap();
        std::fs::write(work.join("afterglow.build.json"), "{}").unwrap();

        let mut backend = LiveBackend::default();
        backend.set_dump_folder(dump);
        backend.set_work_folder(work.clone());
        backend.paths = Some(BuildPaths::new(&work, &dev.join("host")));
        assert_eq!(backend.quick_badge(), CheckBadge::Checking);
        backend.paths = None;
        assert_eq!(backend.quick_badge(), CheckBadge::Ready);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn standalone_work_folder_puts_user_config_logs_inside_chosen_folder() {
        let dir = temp_dir("backend-standalone-layout");
        let native = dir.join("my_native_game");
        std::fs::create_dir_all(&native).unwrap();
        let mut backend = LiveBackend::default();
        backend.set_work_folder(native.clone());
        assert_eq!(backend.layout.root, native);
        assert_eq!(backend.layout.game, native);
        assert_eq!(backend.layout.user, native.join("user"));
        assert_eq!(backend.layout.config_dir, native.join("config"));
        assert_eq!(backend.layout.logs_dir, native.join("logs"));
        assert_eq!(ops::logs_zip_path(&backend.layout), native.join("logs").join(crate::collect::ZIP_NAME));

        let bundle = dir.join("bundle");
        let bgame = bundle.join("game");
        std::fs::create_dir_all(&bgame).unwrap();
        std::fs::create_dir_all(bundle.join("converter")).unwrap();
        backend.set_work_folder(bgame.clone());
        assert_eq!(backend.layout.root, bundle);
        assert_eq!(backend.layout.game, bgame);
        assert_eq!(backend.layout.user, bundle.join("user"));
        assert_eq!(backend.layout.config_dir, bgame.join("config"));
        assert_eq!(backend.layout.logs_dir, bgame.join("logs"));
        assert_eq!(ops::logs_zip_path(&backend.layout), bgame.join("logs").join(crate::collect::ZIP_NAME));
        let _ = std::fs::remove_dir_all(&dir);
    }

    // (play tests share cli's GAME and ACTIVE_GAME statics: one at a time)
    #[cfg(unix)]
    static PLAY_TEST: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[cfg(unix)]
    #[test]
    fn start_play_notices_a_non_zero_exit_but_not_zero_or_stop() {
        use std::os::unix::fs::PermissionsExt;
        let _one = PLAY_TEST.lock().unwrap_or_else(|e| e.into_inner());
        let dir = temp_dir("backend-play-exit-notice");
        let work = dir.join("work");
        let romfs = dir.join("romfs");
        let user = work.join("user");
        for d in [work.join("sa/image"), romfs.clone(), work.join("config"), work.join("logs"), user.clone()] {
            std::fs::create_dir_all(&d).unwrap();
        }
        std::fs::write(work.join("sa/image/image.bin"), b"img").unwrap();
        std::fs::write(romfs.join("regulation_nt.bin"), b"reg").unwrap();
        let mock_exe = work.join("afterglow");
        let mut backend = LiveBackend::default();
        backend.args.game = Some(work.to_string_lossy().into_owned());
        backend.args.romfs = Some(romfs.to_string_lossy().into_owned());
        backend.args.user = Some(user.to_string_lossy().into_owned());
        // (body, stop it once running) -> the Done failure detail, if any
        let mut play = |body: &str, stop: bool| -> Option<String> {
            std::fs::write(&mock_exe, format!("#!/bin/sh\n{body}\n")).unwrap();
            std::fs::set_permissions(&mock_exe, std::fs::Permissions::from_mode(0o755)).unwrap();
            backend.refresh();
            for _ in 0..50 {
                let (tx, rx) = mpsc::channel();
                backend.start_play(tx, None);
                let (mut ended, mut busy) = (false, false);
                while let Ok(ev) = rx.recv_timeout(Duration::from_secs(10)) {
                    match ev {
                        Event::Running(true) if stop => assert!(backend.stop_game()),
                        Event::Running(false) => {
                            ended = true;
                            break;
                        }
                        ref e if spawn_busy(e) => {
                            busy = true;
                            break;
                        }
                        _ => {}
                    }
                }
                if busy {
                    thread::sleep(Duration::from_millis(10));
                    continue;
                }
                assert!(ended);
                return match rx.recv_timeout(Duration::from_secs(1)) {
                    Ok(Event::Done { ok: false, heading, detail }) => {
                        assert_eq!(heading, "The game stopped");
                        Some(detail)
                    }
                    _ => None,
                };
            }
            panic!("the fake game stayed busy (ETXTBSY)");
        };
        let failed = play("exit 3", false);
        assert_eq!(failed.as_deref(), Some("exit code 3 (0x00000003). See the log."));
        assert_eq!(play("exit 0", false), None);
        assert_eq!(play("trap 'exit 143' TERM\nwhile :; do sleep 1; done", true), None);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn start_play_supports_stop_and_close_on_play() {
        use std::os::unix::fs::PermissionsExt;
        let _one = PLAY_TEST.lock().unwrap_or_else(|e| e.into_inner());
        let dir = temp_dir("backend-play-stop-close");
        let work = dir.join("work");
        let romfs = dir.join("romfs");
        let image = work.join("sa/image/image.bin");
        let config_dir = work.join("config");
        let logs_dir = work.join("logs");
        let user = work.join("user");
        for d in [work.join("sa/image"), romfs.clone(), config_dir.clone(), logs_dir.clone(), user.clone()] {
            std::fs::create_dir_all(&d).unwrap();
        }
        std::fs::write(&image, b"img").unwrap();
        let pid_file = dir.join("child.pid");
        let mock_exe = work.join("afterglow");
        std::fs::write(
            &mock_exe,
            format!("#!/bin/sh\necho $$ > {}\necho game_boot_line\ntrap 'exit 0' TERM\nwhile :; do sleep 1; done\n", pid_file.display()),
        )
        .unwrap();
        std::fs::set_permissions(&mock_exe, std::fs::Permissions::from_mode(0o755)).unwrap();

        std::fs::write(romfs.join("regulation_nt.bin"), b"reg").unwrap();
        let mut backend = LiveBackend::default();
        backend.args.game = Some(work.to_string_lossy().into_owned());
        backend.args.romfs = Some(romfs.to_string_lossy().into_owned());
        backend.args.user = Some(user.to_string_lossy().into_owned());
        backend.refresh();

        assert!(!backend.close_on_play());
        let (tx, rx) = mpsc::channel();
        let mut got_run = false;
        let mut evs = Vec::new();
        for _ in 0..50 {
            backend.start_play(tx.clone(), None);
            let mut busy = false;
            while let Ok(ev) = rx.recv_timeout(Duration::from_secs(5)) {
                got_run = matches!(ev, Event::Running(true));
                busy = spawn_busy(&ev);
                evs.push(ev);
                if got_run || busy {
                    break;
                }
            }
            if !busy {
                break;
            }
            thread::sleep(Duration::from_millis(10));
        }
        assert!(got_run, "{evs:?}");
        // (Running comes at spawn: stopping before the script's echo loses the boot line)
        let log_path = logs_dir.join("afterglow_log.txt");
        let mut booted = false;
        for _ in 0..40 {
            if pid_file.is_file() && std::fs::read_to_string(&log_path).unwrap_or_default().contains("game_boot_line") {
                booted = true;
                break;
            }
            thread::sleep(Duration::from_millis(50));
        }
        assert!(booted, "no game_boot_line in {}", log_path.display());
        assert!(backend.stop_game());
        let mut saw_end = false;
        while let Ok(ev) = rx.recv_timeout(Duration::from_secs(5)) {
            if matches!(ev, Event::Running(false)) {
                saw_end = true;
                break;
            }
        }
        assert!(saw_end);
        let gl = std::fs::read_to_string(logs_dir.join("afterglow_log.txt")).unwrap();
        assert!(gl.contains("game_boot_line"), "{gl}");

        let _ = std::fs::remove_file(&pid_file);
        std::fs::write(&backend.layout.env_file, "AG_CLOSE_ON_PLAY=1\n").unwrap();
        assert!(backend.close_on_play());
        let (tx2, rx2) = mpsc::channel();
        backend.start_play(tx2, None);
        let mut saw_close = false;
        while let Ok(ev) = rx2.recv_timeout(Duration::from_secs(5)) {
            if matches!(ev, Event::GameLaunchedClose) {
                saw_close = true;
                break;
            }
        }
        assert!(saw_close);
        for _ in 0..40 {
            let pid_ok = std::fs::read_to_string(&pid_file).ok().and_then(|s| s.trim().parse::<i32>().ok()).is_some();
            let log_ok = std::fs::read_to_string(logs_dir.join("afterglow_log.txt")).unwrap_or_default().contains("game_boot_line");
            if pid_ok && log_ok {
                break;
            }
            thread::sleep(Duration::from_millis(50));
        }
        let pid: i32 = std::fs::read_to_string(&pid_file).unwrap().trim().parse().unwrap();
        assert_eq!(crate::sys::send_signal(pid, 0), 0, "detached child should stay alive after launcher closes");
        crate::sys::send_signal(-pid, 9);
        crate::sys::send_signal(pid, 9);
        let gl2 = std::fs::read_to_string(logs_dir.join("afterglow_log.txt")).unwrap();
        assert!(gl2.contains("game_boot_line"), "{gl2}");

        // AG_LAUNCH_ARGS wraps the game executable before Play executes it.
        let wrapper = dir.join("wrapper.sh");
        let trace = dir.join("wrapped.txt");
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let wbody = format!(
                "#!/bin/sh\nprintf '%s|%s\n' \"$WRAP_MARK\" \"$*\" > \"{}\"\nexec \"$@\"\n",
                trace.display()
            );
            std::fs::write(&wrapper, wbody).unwrap();
            let mut perms = std::fs::metadata(&wrapper).unwrap().permissions();
            perms.set_mode(0o755);
            std::fs::set_permissions(&wrapper, perms).unwrap();
            let off_local = LauncherChanges {
                local_server: Some(false),
                ..Default::default()
            };
            backend.save_launcher(&off_local).unwrap();
            assert_eq!(crate::envfile::setting(&backend.layout, "HOS_LOCAL_SERVER"), "0");
            let on_local = LauncherChanges {
                local_server: Some(true),
                ..Default::default()
            };
            backend.save_launcher(&on_local).unwrap();
            assert_eq!(crate::envfile::setting(&backend.layout, "HOS_LOCAL_SERVER"), "");

            let changes = LauncherChanges {
                launch_args: Some(format!("WRAP_MARK=ok \"{}\"", wrapper.display())),
                ..Default::default()
            };
            backend.save_launcher(&changes).unwrap();
            assert!(!crate::envfile::setting(&backend.layout, "AG_LAUNCH_ARGS").is_empty());

            let _ = std::fs::remove_file(&pid_file);
            struct KillPidOnDrop(PathBuf);
            impl Drop for KillPidOnDrop {
                fn drop(&mut self) {
                    if let Ok(p) = std::fs::read_to_string(&self.0).unwrap_or_default().trim().parse::<i32>() {
                        crate::sys::send_signal(-p, 9);
                        crate::sys::send_signal(p, 9);
                    }
                }
            }
            let _guard = KillPidOnDrop(pid_file.clone());
            let (tx3, rx3) = mpsc::channel();
            backend.start_play(tx3, None);
            while let Ok(ev) = rx3.recv_timeout(Duration::from_secs(5)) {
                if matches!(ev, Event::GameLaunchedClose) {
                    break;
                }
            }
            for _ in 0..40 {
                let trace_ok = std::fs::metadata(&trace).map(|m| m.len() > 0).unwrap_or(false);
                let pid_ok = std::fs::read_to_string(&pid_file).ok().and_then(|s| s.trim().parse::<i32>().ok()).is_some();
                if trace_ok && pid_ok {
                    break;
                }
                thread::sleep(Duration::from_millis(25));
            }
            let got = std::fs::read_to_string(&trace).unwrap();
            assert!(got.starts_with("ok|"), "{got}");
            assert!(got.contains("afterglow"), "{got}");
        }
        let _ = std::fs::remove_dir_all(&dir);
    }


    #[test]
    fn save_launcher_writes_auto_update_and_channel() {
        let dir = temp_dir("upd-settings");
        let user = dir.join("user");
        std::fs::create_dir_all(&user).unwrap();
        std::fs::write(user.join("launcher_env.txt"), "").unwrap();
        std::env::remove_var("AG_AUTO_UPDATE");
        std::env::remove_var("AG_UPDATE_CHANNEL");
        let mut args = Args::default();
        args.game = Some(dir.to_string_lossy().into_owned());
        args.user = Some(user.to_string_lossy().into_owned());
        let mut backend = LiveBackend { args, ..Default::default() };
        backend.refresh();
        assert_eq!(crate::envfile::setting(&backend.layout, "AG_AUTO_UPDATE"), "");
        assert_eq!(crate::envfile::setting(&backend.layout, "AG_UPDATE_CHANNEL"), "");
        assert!(!crate::updater::auto_check_enabled(&backend.layout));
        assert_eq!(crate::updater::config(&backend.layout).channel, crate::updater::default_channel());

        backend
            .save_launcher(&LauncherChanges {
                auto_update: Some(true),
                update_channel: Some(crate::updater::Channel::Prerelease),
                ..Default::default()
            })
            .unwrap();
        assert_eq!(crate::envfile::setting(&backend.layout, "AG_AUTO_UPDATE"), "1");
        assert_eq!(crate::envfile::setting(&backend.layout, "AG_UPDATE_CHANNEL"), "prerelease");
        assert!(crate::updater::auto_check_enabled(&backend.layout));
        assert_eq!(crate::updater::config(&backend.layout).channel, crate::updater::Channel::Prerelease);

        // Turning it off forgets the line; stable is written back explicitly.
        backend
            .save_launcher(&LauncherChanges {
                auto_update: Some(false),
                update_channel: Some(crate::updater::Channel::Stable),
                ..Default::default()
            })
            .unwrap();
        assert_eq!(crate::envfile::setting(&backend.layout, "AG_AUTO_UPDATE"), "");
        assert!(!crate::updater::auto_check_enabled(&backend.layout));
        assert_eq!(crate::envfile::setting(&backend.layout, "AG_UPDATE_CHANNEL"), "stable");
        let text = std::fs::read_to_string(&backend.layout.env_file).unwrap();
        assert!(!text.contains("AG_AUTO_UPDATE"), "{}", text);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn install_update_appimage_loopback() {
        use sha2::{Digest, Sha256};
        use std::net::TcpListener;
        let payload = b"ELF fake appimage update payload".repeat(128);
        let sha = format!("{:x}", Sha256::digest(&payload));
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let body = payload.clone();
        let server = thread::spawn(move || {
            for _ in 0..1 {
                let Ok((mut sock, _)) = listener.accept() else { break };
                let mut buf = [0u8; 4096];
                let n = sock.read(&mut buf).unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]);
                assert!(req.contains("/afterglow-9.9.9.AppImage"), "{}", req);
                let head = format!("HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", body.len());
                let _ = sock.write_all(head.as_bytes());
                let _ = sock.write_all(&body);
            }
        });
        let dir = temp_dir("upd-install");
        let target_path = dir.join("afterglow.AppImage");
        std::fs::write(&target_path, b"old").unwrap();
        let plan = crate::updater::UpdatePlan {
            channel: crate::updater::Channel::Stable,
            version: "9.9.9".to_string(),
            tag: "v9.9.9".to_string(),
            commit: "0123456789abcdef0123456789abcdef01234567".to_string(),
            published_at: "2026-12-17T12:00:00Z".to_string(),
            asset_name: "afterglow-9.9.9.AppImage".to_string(),
            asset_url: format!("http://127.0.0.1:{}/afterglow-9.9.9.AppImage", port),
            sha256: sha,
            notes: String::new(),
        };
        let target = crate::updater::TargetKind::AppImage { path: target_path.clone() };
        let (tx, rx) = mpsc::channel();
        let done = install_update(&plan, &target, 0, &tx).unwrap();
        server.join().unwrap();
        assert_eq!(done.bytes as usize, payload.len());
        assert!(done.script.is_none());
        assert_eq!(std::fs::read(&target_path).unwrap(), payload);
        // The worker reports progress lines while it downloads.
        assert!(rx.try_iter().any(|e| matches!(e, Event::Log(l) if l.contains("downloading"))));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn converter_bundle_check_is_ready_without_build_json_and_needs_lift_until_converted() {
        let dir = temp_dir("conv-check");
        let dump = dir.join("dump");
        std::fs::create_dir_all(dump.join("exefs")).unwrap();
        std::fs::create_dir_all(dump.join("romfs")).unwrap();
        let mut head = [0u8; 0x100];
        head[..4].copy_from_slice(b"NSO0");
        head[0x40..0x48].copy_from_slice(&hex::decode(crate::converter::GAME_BUILD).unwrap());
        for m in ["main", "subsdk0", "sdk"] {
            std::fs::write(dump.join("exefs").join(m), head).unwrap();
        }
        std::fs::write(dump.join("romfs/regulation_nt.bin"), b"reg").unwrap();
        let bundle = dir.join("bundle");
        let game = bundle.join("game");
        let conv = bundle.join("converter");
        std::fs::create_dir_all(&game).unwrap();
        std::fs::create_dir_all(&conv).unwrap();
        std::fs::write(conv.join("manifest.json"), b"{}").unwrap();

        let mut args = Args::default();
        args.root = Some(bundle.to_string_lossy().into_owned());
        args.game = Some(game.to_string_lossy().into_owned());
        // Fresh bundle with no dump chosen yet must ask for the dump, not offer Convert.
        let mut backend = LiveBackend::new(args.clone());
        backend.args.dump = None;
        backend.args.romfs = None;
        backend.layout.romfs = PathBuf::new();
        backend.paths = Some(BuildPaths::new(&conv, &game));
        assert_eq!(backend.check().0, CheckBadge::NeedsDump);
        assert_eq!(backend.quick_badge(), CheckBadge::NeedsDump);
        assert!(!backend.can_play_existing());

        args.dump = Some(dump.to_string_lossy().into_owned());
        let mut backend = LiveBackend::new(args);
        // Even if paths is Some (because converter/src looks like a repo), converter bundles
        // must not require build.py's afterglow.build.json.
        backend.paths = Some(BuildPaths::new(&conv, &game));
        assert_eq!(backend.check().0, CheckBadge::NeedsLift);
        assert_eq!(backend.quick_badge(), CheckBadge::NeedsLift);

        // Partial conversion (lifted + vk copied, but game exe not linked yet) stays on NeedsLift.
        std::fs::create_dir_all(game.join("sa/gen")).unwrap();
        std::fs::create_dir_all(game.join("sa/image")).unwrap();
        std::fs::write(game.join("sa/gen/code_000.c"), b"").unwrap();
        std::fs::write(game.join("sa/image/image.bin"), b"img").unwrap();
        std::fs::write(game.join(crate::layout::vk_name()), b"vk").unwrap();
        backend.refresh();
        backend.paths = Some(BuildPaths::new(&conv, &game));
        assert_eq!(backend.check().0, CheckBadge::NeedsLift);
        assert_eq!(backend.quick_badge(), CheckBadge::NeedsLift);

        // The executable alone is not enough: the state must name this bundle's lift and host objects.
        std::fs::write(game.join(crate::layout::con_name()), b"exe").unwrap();
        backend.refresh();
        backend.paths = Some(BuildPaths::new(&conv, &game));
        let (badge, lines) = backend.check();
        assert_eq!(badge, CheckBadge::NeedsLift);
        assert!(lines.iter().any(|l| l == "the launcher was updated: convert the game again to get the fixes"));
        assert!(!backend.can_play_existing());

        // Once the state matches the bundle (with no afterglow.build.json), check() is Ready.
        std::fs::write(conv.join("manifest.json"), br#"{"lift_sig":"L","host_sig":"H"}"#).unwrap();
        let state = format!(r#"{{"lift":{{"lift":"L","main":"{0}"}},"done":{{"main":"{0}","host_sig":"H"}}}}"#,
                            crate::converter::GAME_BUILD);
        std::fs::write(game.join("converter_state.json"), state).unwrap();
        assert_eq!(backend.check().0, CheckBadge::Ready);
        assert_eq!(backend.quick_badge(), CheckBadge::Ready);
        assert!(backend.can_play_existing());

        // A bundle with new host objects sends the player back to Convert.
        std::fs::write(conv.join("manifest.json"), br#"{"lift_sig":"L","host_sig":"H2"}"#).unwrap();
        assert_eq!(backend.check().0, CheckBadge::NeedsLift);
        assert_eq!(backend.quick_badge(), CheckBadge::NeedsLift);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn fresh_converter_bundle_without_game_dir_offers_convert_not_lift() {
        // Release zips strip the empty game/ folder before zipping (#90): first-time setup
        // must still offer "Convert my game", never source-tree "Lift my game".
        let dir = std::env::temp_dir().join(format!("ag-fresh-bundle-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let dump = dir.join("dump");
        std::fs::create_dir_all(dump.join("exefs")).unwrap();
        std::fs::create_dir_all(dump.join("romfs")).unwrap();
        let mut head = [0u8; 0x100];
        head[..4].copy_from_slice(b"NSO0");
        head[0x40..0x48].copy_from_slice(&hex::decode(crate::converter::GAME_BUILD).unwrap());
        for m in ["main", "subsdk0", "sdk"] {
            std::fs::write(dump.join("exefs").join(m), head).unwrap();
        }
        std::fs::write(dump.join("romfs/regulation_nt.bin"), b"reg").unwrap();
        let bundle = dir.join("bundle");
        let game = bundle.join("game");
        let conv = bundle.join("converter");
        std::fs::create_dir_all(&conv).unwrap();
        std::fs::write(conv.join("manifest.json"), b"{}").unwrap();
        assert!(!game.exists());

        let mut args = Args::default();
        args.root = Some(bundle.to_string_lossy().into_owned());
        args.game = Some(game.to_string_lossy().into_owned());
        let mut backend = LiveBackend::new(args);
        backend.args.dump = None;
        backend.refresh();
        let mut model = super::super::state::LauncherModel::new();
        let start = backend.quick_badge();
        seed_model(&mut model, &backend, start);
        assert_eq!(model.game_folder, Some(backend.layout.game.clone()));
        assert!(!backend.layout.game.exists());
        assert!(model.work_check.is_good());
        assert!(model.convert_offered);

        backend.set_dump_folder(dump);
        model.convert_offered = backend.layout.convert;
        model.dump_check = backend.dump_check();
        model.work_check = backend.work_check();
        let (badge, lines) = backend.check();
        assert_eq!(badge, CheckBadge::NeedsLift);
        assert!(lines.iter().any(|l| l == "the game has not been converted yet"));
        model.apply_check(badge);
        assert_eq!(model.primary_action(), super::super::state::PrimaryAction::Convert);
        assert_eq!(model.primary_label(), "Convert my game");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn set_knob_off_under_fast_mode_writes_zero() {
        let dir = std::env::temp_dir().join(format!("ag-fast-knob-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("user")).unwrap();
        let mut args = Args::default();
        args.root = Some(dir.to_string_lossy().into_owned());
        let backend = LiveBackend::new(args);
        assert!(backend.set_knob(crate::fast::KEY, true));
        assert!(crate::fast::active(&backend.layout));
        assert!(backend.set_knob("RX_VK_PRECOMPILE", false));
        assert_eq!(crate::envfile::setting(&backend.layout, "RX_VK_PRECOMPILE"), "0");
        assert!(backend.set_knob(crate::fast::KEY, false));
        std::env::remove_var("RX_VK_PRECOMPILE");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn default_on_knobs_toggle_off_with_zero_and_back_on() {
        let dir = temp_dir("default-on-knobs");
        let mut args = Args::default();
        args.root = Some(dir.to_string_lossy().into_owned());
        args.game = Some(dir.join("game").to_string_lossy().into_owned());
        let backend = LiveBackend::new(args);
        for knob in crate::ui::state::ADV_KNOBS.iter().filter(|k| k.default_on) {
            std::env::remove_var(knob.key);
            crate::envfile::forget(&backend.layout, knob.key);
            // Absent reads as ON.
            assert_eq!(crate::envfile::setting(&backend.layout, knob.key), "", "{}", knob.key);
            assert!(knob.is_active(&crate::envfile::setting(&backend.layout, knob.key)), "{}", knob.key);
            // Turning it off writes KEY=0 and reads as OFF.
            assert!(backend.set_knob(knob.key, false), "{}", knob.key);
            assert_eq!(crate::envfile::setting(&backend.layout, knob.key), "0", "{}", knob.key);
            assert!(!knob.is_active(&crate::envfile::setting(&backend.layout, knob.key)), "{}", knob.key);
            // Turning it back on removes the override and reads as ON again.
            assert!(backend.set_knob(knob.key, true), "{}", knob.key);
            assert_eq!(crate::envfile::setting(&backend.layout, knob.key), "", "{}", knob.key);
            assert!(knob.is_active(&crate::envfile::setting(&backend.layout, knob.key)), "{}", knob.key);
            std::env::remove_var(knob.key);
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn off_by_default_knob_still_removes_its_line_when_off() {
        let dir = temp_dir("off-by-default-knob");
        let mut args = Args::default();
        args.root = Some(dir.to_string_lossy().into_owned());
        args.game = Some(dir.join("game").to_string_lossy().into_owned());
        let backend = LiveBackend::new(args);
        let knob = crate::ui::state::adv_knob("AG_CLOSE_ON_PLAY").unwrap();
        assert!(!knob.default_on);
        std::env::remove_var(knob.key);
        crate::envfile::forget(&backend.layout, knob.key);
        assert!(!knob.is_active(&crate::envfile::setting(&backend.layout, knob.key)));
        assert!(backend.set_knob(knob.key, true));
        assert_eq!(crate::envfile::setting(&backend.layout, knob.key), knob.on_value);
        assert!(knob.is_active(&crate::envfile::setting(&backend.layout, knob.key)));
        assert!(backend.set_knob(knob.key, false));
        assert_eq!(crate::envfile::setting(&backend.layout, knob.key), "");
        assert!(!knob.is_active(&crate::envfile::setting(&backend.layout, knob.key)));
        std::env::remove_var(knob.key);
        let _ = std::fs::remove_dir_all(&dir);
    }

    static RENDER_MAX_H_ENV_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn save_launcher_turning_off_render_max_h_clears_high_ini_render_height() {
        let _guard = RENDER_MAX_H_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        std::env::remove_var("HOS_RENDER_MAX_H");
        let dir = temp_dir("render-max-h");
        let game = dir.join("game");
        std::fs::create_dir_all(game.join("config")).unwrap();
        let ini_path = crate::ini::write_path(&game);
        std::fs::write(&ini_path, "options_version=6\nwindow_mode=1\nrender_height=2160\n").unwrap();
        let mut args = Args::default();
        args.root = Some(dir.to_string_lossy().into_owned());
        args.game = Some(game.to_string_lossy().into_owned());
        let mut backend = LiveBackend { args, ..Default::default() };
        backend.refresh();
        assert!(backend.set_knob("HOS_RENDER_MAX_H", true));

        let off = LauncherChanges {
            knobs: vec![("HOS_RENDER_MAX_H", false)],
            ..Default::default()
        };
        backend.save_launcher(&off).unwrap();
        assert_eq!(crate::envfile::setting(&backend.layout, "HOS_RENDER_MAX_H"), "0");
        let ini = crate::ini::Ini::load(&ini_path).unwrap();
        assert_eq!(ini.get("render_height"), None);
        assert_eq!(ini.get("window_mode"), Some("1"));

        // A 1080p render_height is kept intact when turning the switch off.
        std::fs::write(&ini_path, "options_version=6\nwindow_mode=1\nrender_height=1080\n").unwrap();
        backend.save_launcher(&off).unwrap();
        let ini = crate::ini::Ini::load(&ini_path).unwrap();
        assert_eq!(ini.get("render_height"), Some("1080"));

        // Turning off when no afterglow_options.ini exists does not create one.
        std::fs::remove_file(&ini_path).unwrap();
        backend.save_launcher(&off).unwrap();
        assert!(!ini_path.exists());
        std::env::remove_var("HOS_RENDER_MAX_H");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn set_knob_off_c8_under_render_max_h_writes_zero() {
        let _guard = RENDER_MAX_H_ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        std::env::remove_var("HOS_RENDER_MAX_H");
        std::env::remove_var("HOS_FIX_C8");
        let dir = temp_dir("c8-under-render-max-h");
        let game = dir.join("game");
        std::fs::create_dir_all(game.join("config")).unwrap();
        let mut args = Args::default();
        args.root = Some(dir.to_string_lossy().into_owned());
        args.game = Some(game.to_string_lossy().into_owned());
        let mut backend = LiveBackend { args, ..Default::default() };
        backend.refresh();
        assert!(backend.set_knob("HOS_RENDER_MAX_H", true));
        assert!(backend.set_knob("HOS_FIX_C8", false));
        assert_eq!(crate::envfile::setting(&backend.layout, "HOS_FIX_C8"), "0");
        assert!(backend.set_knob("HOS_RENDER_MAX_H", false));
        assert!(backend.set_knob("HOS_FIX_C8", false));
        assert_eq!(crate::envfile::setting(&backend.layout, "HOS_FIX_C8"), "");
        // Order independence in save_launcher: HOS_FIX_C8 before HOS_RENDER_MAX_H still writes 0.
        let both = crate::ui::state::LauncherChanges {
            knobs: vec![("HOS_FIX_C8", false), ("HOS_RENDER_MAX_H", true)],
            ..Default::default()
        };
        backend.save_launcher(&both).unwrap();
        assert_eq!(crate::envfile::setting(&backend.layout, "HOS_RENDER_MAX_H"), "");
        assert_eq!(crate::envfile::setting(&backend.layout, "HOS_FIX_C8"), "0");
        std::env::remove_var("HOS_RENDER_MAX_H");
        std::env::remove_var("HOS_FIX_C8");
        let _ = std::fs::remove_dir_all(&dir);
    }
}
