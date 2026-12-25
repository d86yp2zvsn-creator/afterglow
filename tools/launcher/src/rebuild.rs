//! Build status and progress for the launcher, without a GUI toolkit.
//!
//! `build.py --check` is the authoritative "do I need to rebuild" question;
//! this module only parses its last stdout JSON line.  A real build is spawned
//! with `--progress-json`, the progress file is polled for the bar, and the
//! child's exit status alone decides success.

use std::fmt;
use std::ffi::OsString;
use std::io::{self, BufRead, BufReader, Read};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicI32, AtomicU8, Ordering};
use std::sync::{Arc, Mutex, Once};
use std::thread::{self, JoinHandle};
use std::collections::VecDeque;
use std::time::{Duration, Instant};

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BuildCheck {
    /// Number of translation units that would be compiled.
    pub compile: usize,
    /// The lifted gen tree changed, so build.py must regenerate/relink.
    pub gen_changed: bool,
    /// The exe is missing/stale, build.json is missing, or the gen/obj/knob
    /// stamp changed: build.py must relink even if compile is zero.
    pub relink: bool,
    /// The host has an HLE import the last lift did not hook: only a re-lift fixes it.
    pub needs_lift: bool,
}

impl BuildCheck {
    pub fn needs_build(&self) -> bool { self.compile > 0 || self.relink || self.gen_changed || self.needs_lift }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BuildStatus {
    pub needs_lift: bool,
    pub needs_vk: bool,
    pub needs_build: bool,
    pub ready: bool,
}

impl BuildStatus {
    pub fn ready() -> Self { Self { needs_lift: false, needs_vk: false, needs_build: false, ready: true } }
    pub fn blocked(needs_lift: bool, needs_vk: bool, needs_build: bool) -> Self {
        Self { needs_lift, needs_vk, needs_build, ready: !(needs_lift || needs_vk || needs_build) }
    }
    /// A status from the cheap filesystem facts plus the `--check` answer.
    pub fn combine(lift: bool, vk: bool, check: &BuildCheck) -> Self {
        Self::blocked(lift, vk, check.needs_build())
    }
}

#[derive(Clone, Debug)]
pub struct BuildPaths {
    /// Absolute WORK_DIR (build.py `--work`).
    pub work_dir: PathBuf,
    /// Absolute host tree (build.py `--host`).
    pub host_dir: PathBuf,
    /// scripts/build.py.
    pub build_script: PathBuf,
    /// scripts/lift.py.
    pub lift_script: PathBuf,
    /// scripts/build_vk.py.
    pub build_vk_script: PathBuf,
    /// GAME_DIR (its exefs/ is lifted); None for a work-only command.
    pub game_dir: Option<PathBuf>,
    /// The packaged `afterglow` entry point, when using `afterglow build`.
    pub afterglow: Option<PathBuf>,
    /// Shared object cache.  Passed as AFTERGLOW_OBJCACHE when set.
    pub objcache: Option<PathBuf>,
    /// Where build.py writes progress JSON.
    pub progress_file: PathBuf,
    /// The tuning to build for (crate::tune); None keeps the one the game has.
    pub tuning: Option<crate::tune::Built>,
}

impl BuildPaths {
    pub fn new(work_dir: impl Into<PathBuf>, host_dir: impl Into<PathBuf>) -> Self {
        let work_dir = work_dir.into();
        Self {
            build_script: PathBuf::from("scripts/build.py"),
            lift_script: PathBuf::from("scripts/lift.py"),
            build_vk_script: PathBuf::from("scripts/build_vk.py"),
            game_dir: None,
            afterglow: None,
            objcache: None,
            progress_file: work_dir.join("build-progress.json"),
            tuning: None,
            work_dir,
            host_dir: host_dir.into(),
        }
    }

    pub fn exe(&self) -> PathBuf { self.work_dir.join(crate::layout::con_name()) }
    pub fn game_lib(&self) -> PathBuf { self.work_dir.join(crate::layout::game_lib_name()) }
    pub fn vk_lib(&self) -> PathBuf { self.work_dir.join(crate::layout::vk_name()) }
    pub fn build_json(&self) -> PathBuf { self.work_dir.join("afterglow.build.json") }
    pub fn gen_dir(&self) -> PathBuf { self.work_dir.join("sa/gen") }
    pub fn image(&self) -> PathBuf { self.work_dir.join("sa/image/image.bin") }

    /// Build.py's arguments must be absolute; env.WORK_DIR and the default
    /// `--host` are relative in some launches and the packaged script may be
    /// run from another cwd.
    pub fn absolute(&self) -> io::Result<Self> {
        Ok(Self {
            work_dir: abspath(&self.work_dir)?,
            host_dir: abspath(&self.host_dir)?,
            build_script: abspath(&self.build_script)?,
            lift_script: abspath(&self.lift_script)?,
            build_vk_script: abspath(&self.build_vk_script)?,
            game_dir: self.game_dir.as_deref().map(abspath).transpose()?,
            afterglow: self.afterglow.as_deref().map(abspath).transpose()?,
            objcache: self.objcache.as_deref().map(abspath).transpose()?,
            progress_file: abspath(&self.progress_file)?,
            tuning: self.tuning,
        })
    }

    /// Cheap filesystem part of the status.  `needs_build` here means "there
    /// is no exe or no build.json"; call [`BuildPaths::check`] for the real
    /// source/knob answer.
    pub fn has_code_chunks(&self) -> bool {
        std::fs::read_dir(self.gen_dir()).map(|it| it.flatten().any(|e| {
            let n = e.file_name(); let n = n.to_string_lossy();
            n.starts_with("code_") && n.ends_with(".c")
        })).unwrap_or(false)
    }

    pub fn inspect(&self) -> BuildStatus {
        let needs_lift = !self.gen_dir().is_dir() || !self.has_code_chunks() || !self.image().is_file();
        let needs_vk = !self.vk_lib().is_file();
        let needs_build = (!self.exe().is_file() && !self.game_lib().is_file()) || !self.build_json().is_file();
        BuildStatus::blocked(needs_lift, needs_vk, needs_build)
    }

    /// Spawn `python3 build.py --check --work ... --host ...` and parse the
    /// last JSON line.  A non-zero exit from --check means "build needed", not
    /// an error (the patch uses 1 for that); a missing/invalid JSON line is an
    /// error.
    pub fn check(&self) -> io::Result<BuildCheck> {
        if !self.has_code_chunks() {
            return Err(io::Error::new(io::ErrorKind::InvalidInput,
                "WORK_DIR has no lifted sa/gen/code_*.c; run lift before build.py --check"));
        }
        let spec = self.check_command()?;
        let mut cmd = Command::new(&spec.program);
        cmd.args(&spec.args)
            .envs(spec.env.iter().map(|(k, v)| (k, v)))
            .stdin(if spec.watch_stdin { Stdio::piped() } else { Stdio::null() })
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        if spec.watch_stdin {
            cmd.env("AFTERGLOW_WATCH_STDIN", "1");
        }
        #[cfg(unix)]
        {
            use std::os::unix::process::CommandExt;
            cmd.process_group(0);
        }
        let mut child = cmd.spawn()?;
        let _active = ActivePidGuard::register(child.id());
        let _job = crate::convert::job_object_for(&child);
        // Keep stdin pipe open until wait_with_output finishes (wait_with_output itself drops child.stdin).
        let _stdin = child.stdin.take();
        let out = child.wait_with_output()?;
        if !out.status.success() && out.status.code() != Some(1) {
            return Err(io::Error::new(io::ErrorKind::Other, format!("build.py --check failed: {}", String::from_utf8_lossy(&out.stderr))));
        }
        parse_check_output(&String::from_utf8_lossy(&out.stdout))
    }

    pub fn check_command(&self) -> io::Result<CommandSpec> {
        let abs = self.absolute()?;
        let mut spec = CommandSpec::new(python());
        spec.args.push(abs.build_script.into_os_string());
        spec.args.push("--check".into());
        spec.arg_path("--work", &abs.work_dir);
        spec.arg_path("--host", &abs.host_dir);
        spec.env.push(("WORK_DIR".into(), abs.work_dir.as_os_str().to_os_string()));
        if let Some(cache) = &abs.objcache { spec.env.push(("AFTERGLOW_OBJCACHE".into(), cache.as_os_str().to_os_string())); }
        spec.env.extend(crate::tune::script_env(&abs.work_dir, abs.tuning));
        spec.watch_stdin = true;
        Ok(spec)
    }

    /// `python3 pgo_merge.py ...`, beside build.py.
    pub fn merge_command(&self, args: impl IntoIterator<Item = OsString>) -> io::Result<CommandSpec> {
        let mut spec = CommandSpec::new(python());
        spec.args.push(self.absolute()?.build_script.with_file_name("pgo_merge.py").into_os_string());
        spec.args.extend(args);
        spec.env.push(("PYTHONUNBUFFERED".into(), "1".into()));
        Ok(spec)
    }

    pub fn spawn_merge(&self, args: impl IntoIterator<Item = OsString>) -> io::Result<BuildRun> {
        self.spawn(self.merge_command(args)?)
    }

    /// A fresh lift without the hand-written asm entries makes a game that stops at boot on a call into one of them.
    fn push_asm_entries_default(spec: &mut CommandSpec) {
        if std::env::var_os("AG_LIFT_ASM_ENTRIES").is_none() {
            spec.env.push(("AG_LIFT_ASM_ENTRIES".into(), "1".into()));
        }
    }

    fn push_memcap_default(spec: &mut CommandSpec) {
        // Default AFTERGLOW_JOBS_MEMCAP=1 so -j 12 does not swap a 16 GB machine.
        if std::env::var_os("AFTERGLOW_JOBS_MEMCAP").is_none() {
            spec.env.push(("AFTERGLOW_JOBS_MEMCAP".into(), "1".into()));
        }
    }

    /// `python3 build.py --progress-json ... --work ... --host ...`.
    pub fn build_command(&self) -> io::Result<CommandSpec> {
        let abs = self.absolute()?;
        let mut spec = CommandSpec::new(python());
        spec.args.push(abs.build_script.into_os_string());
        spec.arg_path("--progress-json", &abs.progress_file);
        spec.arg_path("--work", &abs.work_dir);
        spec.arg_path("--host", &abs.host_dir);
        spec.env.push(("WORK_DIR".into(), abs.work_dir.as_os_str().to_os_string()));
        if let Some(cache) = &abs.objcache { spec.env.push(("AFTERGLOW_OBJCACHE".into(), cache.as_os_str().to_os_string())); }
        Self::push_memcap_default(&mut spec);
        spec.env.extend(crate::tune::script_env(&abs.work_dir, abs.tuning));
        spec.watch_stdin = true;
        Ok(spec)
    }

    /// `python3 lift.py --progress-json ... --work ... --host ... --exefs ...`.
    pub fn lift_command(&self) -> io::Result<CommandSpec> {
        let abs = self.absolute()?;
        let mut spec = CommandSpec::new(python());
        spec.args.push(abs.lift_script.into_os_string());
        spec.arg_path("--progress-json", &abs.progress_file);
        spec.arg_path("--work", &abs.work_dir);
        spec.arg_path("--host", &abs.host_dir);
        spec.env.push(("WORK_DIR".into(), abs.work_dir.as_os_str().to_os_string()));
        if let Some(game) = &abs.game_dir {
            spec.arg_path("--exefs", &game.join("exefs"));
            spec.env.push(("GAME_DIR".into(), game.as_os_str().to_os_string()));
        }
        Self::push_asm_entries_default(&mut spec);
        spec.watch_stdin = true;
        Ok(spec)
    }

    /// `afterglow lift --progress-json ...` with WORK_DIR/GAME_DIR set.
    pub fn afterglow_lift_command(&self) -> io::Result<CommandSpec> {
        let abs = self.absolute()?;
        let Some(afterglow) = abs.afterglow.as_ref() else {
            return Err(io::Error::new(io::ErrorKind::NotFound, "no afterglow entry point configured"));
        };
        let mut spec = CommandSpec::new(afterglow.as_os_str().to_os_string());
        spec.args.push("lift".into());
        spec.arg_path("--progress-json", &abs.progress_file);
        spec.arg_path("--work", &abs.work_dir);
        spec.arg_path("--host", &abs.host_dir);
        spec.env.push(("WORK_DIR".into(), abs.work_dir.as_os_str().to_os_string()));
        if let Some(game) = &abs.game_dir {
            spec.arg_path("--exefs", &game.join("exefs"));
            spec.env.push(("GAME_DIR".into(), game.as_os_str().to_os_string()));
        }
        Self::push_asm_entries_default(&mut spec);
        spec.watch_stdin = true;
        Ok(spec)
    }

    /// `python3 build_vk.py --repo ... --work ... --progress-json ...`.
    pub fn build_vk_command(&self) -> io::Result<CommandSpec> {
        let abs = self.absolute()?;
        let repo = abs.host_dir.parent().unwrap_or(&abs.host_dir);
        let mut spec = CommandSpec::new(python());
        spec.args.push(abs.build_vk_script.into_os_string());
        spec.arg_path("--repo", repo);
        spec.arg_path("--work", &abs.work_dir);
        spec.arg_path("--progress-json", &abs.progress_file);
        spec.env.push(("WORK_DIR".into(), abs.work_dir.as_os_str().to_os_string()));
        if let Some(cache) = &abs.objcache { spec.env.push(("AFTERGLOW_OBJCACHE".into(), cache.as_os_str().to_os_string())); }
        Self::push_memcap_default(&mut spec);
        spec.watch_stdin = true;
        Ok(spec)
    }

    /// `afterglow build --progress-json ...` with WORK_DIR set.
    pub fn afterglow_command(&self) -> io::Result<CommandSpec> {
        let abs = self.absolute()?;
        let Some(afterglow) = abs.afterglow.as_ref() else {
            return Err(io::Error::new(io::ErrorKind::NotFound, "no afterglow entry point configured"));
        };
        let mut spec = CommandSpec::new(afterglow.as_os_str().to_os_string());
        spec.args.push("build".into());
        spec.arg_path("--progress-json", &abs.progress_file);
        spec.env.push(("WORK_DIR".into(), abs.work_dir.as_os_str().to_os_string()));
        if let Some(cache) = &abs.objcache { spec.env.push(("AFTERGLOW_OBJCACHE".into(), cache.as_os_str().to_os_string())); }
        Self::push_memcap_default(&mut spec);
        spec.env.extend(crate::tune::script_env(&abs.work_dir, abs.tuning));
        spec.watch_stdin = true;
        Ok(spec)
    }

    /// Start a build and return a handle that can be polled without blocking.
    pub fn spawn_build(&self) -> io::Result<BuildRun> {
        self.spawn(self.build_command()?)
    }

    pub fn spawn_afterglow_build(&self) -> io::Result<BuildRun> {
        self.spawn(self.afterglow_command()?)
    }

    pub fn spawn_lift(&self) -> io::Result<BuildRun> {
        self.spawn(self.lift_command()?)
    }

    pub fn spawn_afterglow_lift(&self) -> io::Result<BuildRun> {
        self.spawn(self.afterglow_lift_command()?)
    }

    pub fn spawn_vk(&self) -> io::Result<BuildRun> {
        self.spawn(self.build_vk_command()?)
    }

    fn spawn(&self, spec: CommandSpec) -> io::Result<BuildRun> {
        BuildRun::spawn_spec(spec, self.progress_file.clone())
    }
}

#[derive(Clone, Debug)]
pub struct CommandSpec {
    pub program: OsString,
    pub args: Vec<OsString>,
    pub env: Vec<(OsString, OsString)>,
    pub watch_stdin: bool,
}

impl CommandSpec {
    pub fn new(program: impl Into<OsString>) -> Self { Self { program: program.into(), args: Vec::new(), env: Vec::new(), watch_stdin: false } }
    pub fn arg_path(&mut self, flag: &str, path: &Path) {
        self.args.push(flag.into());
        self.args.push(path.as_os_str().to_os_string());
    }
}

/// The Python the scripts run under: AG_PYTHON (one with lz4, such as a venv's), else python3 on PATH.
fn python() -> OsString {
    std::env::var_os("AG_PYTHON").filter(|p| !p.is_empty()).unwrap_or_else(|| "python3".into())
}

fn abspath(p: &Path) -> io::Result<PathBuf> {
    if p.is_absolute() { Ok(p.to_path_buf()) }
    else { Ok(std::env::current_dir()?.join(p)) }
}

/// One progress state from scripts/progress.py.  Old build.py versions have
/// no `failed`/`exit_code`; both default to absent/false.
#[derive(Clone, Debug, PartialEq)]
pub struct Progress {
    pub step: BuildStep,
    pub done: u64,
    pub total: u64,
    pub percent: u8,
    pub eta_seconds: Option<f64>,
    pub elapsed: f64,
    pub failed: bool,
    pub exit_code: Option<i32>,
    pub finished: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum BuildStep {
    Scan,
    Lift,
    Compile,
    Link,
    Finished,
    Failed,
    Unknown(String),
}

impl BuildStep {
    pub fn as_str(&self) -> &str {
        match self {
            BuildStep::Scan => "scan", BuildStep::Lift => "lift",
            BuildStep::Compile => "compile", BuildStep::Link => "link",
            BuildStep::Finished => "finished", BuildStep::Failed => "failed", BuildStep::Unknown(s) => s,
        }
    }
}

impl Progress {
    pub fn is_finished(&self) -> bool { self.finished || self.step == BuildStep::Finished }
}

impl fmt::Display for Progress {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} {}/{} {}%", self.step.as_str(), self.done, self.total, self.percent)
    }
}

/// Parse one progress JSON object.  Throws on malformed JSON, but accepts
/// missing optional fields (older build.py).
pub fn parse_progress(text: &str) -> Result<Progress, String> {
    let obj = Json::parse(text)?;
    let step = match obj.string("step").unwrap_or("") {
        "scan" => BuildStep::Scan,
        "lift" => BuildStep::Lift,
        "compile" => BuildStep::Compile,
        "link" => BuildStep::Link,
        "finished" => BuildStep::Finished,
        "failed" => BuildStep::Failed,
        other => BuildStep::Unknown(other.to_string()),
    };
    Ok(Progress {
        step,
        done: obj.number("done").unwrap_or(0.0).max(0.0) as u64,
        total: obj.number("total").unwrap_or(0.0).max(0.0) as u64,
        percent: obj.number("percent").unwrap_or(0.0).clamp(0.0, 100.0) as u8,
        eta_seconds: obj.number_opt("eta_seconds"),
        elapsed: obj.number("elapsed").unwrap_or(0.0),
        failed: obj.bool("failed").unwrap_or(false),
        exit_code: obj.number_opt("exit_code").map(|v| v as i32),
        finished: obj.bool("finished").unwrap_or(false),
    })
}

/// Parse the last JSON line of `build.py --check`'s stdout.  Scan/progress
/// messages may precede it; any non-JSON line is skipped.  The last object
/// with both `compile` and `relink` wins.
pub fn parse_check_output(stdout: &str) -> io::Result<BuildCheck> {
    for line in stdout.lines().rev() {
        let Some(obj) = Json::parse(line.trim()).ok() else { continue; };
        let Some(compile) = obj.number("compile") else { continue; };
        let Some(relink) = obj.bool("relink") else { continue; };
        return Ok(BuildCheck { compile: compile.max(0.0) as usize, relink, gen_changed: obj.bool("gen_changed").unwrap_or(false),
                               needs_lift: obj.bool("needs_lift").unwrap_or(false) });
    }
    Err(io::Error::new(io::ErrorKind::InvalidData, "build.py --check printed no JSON object with compile and relink"))
}

const MAX_ACTIVE_PIDS: usize = 16;
const PROG_CAP: usize = 512;
static ACTIVE_STATE: [AtomicU8; MAX_ACTIVE_PIDS] = [const { AtomicU8::new(0) }; MAX_ACTIVE_PIDS];
static ACTIVE_PIDS: [AtomicI32; MAX_ACTIVE_PIDS] = [const { AtomicI32::new(0) }; MAX_ACTIVE_PIDS];
static ACTIVE_PROG: [[AtomicU8; PROG_CAP]; MAX_ACTIVE_PIDS] = [const { [const { AtomicU8::new(0) }; PROG_CAP] }; MAX_ACTIVE_PIDS];

fn clear_prog(i: usize) {
    for b in &ACTIVE_PROG[i] {
        b.store(0, Ordering::Relaxed);
    }
}

pub(crate) struct ActivePidGuard {
    slot: Option<usize>,
}

impl ActivePidGuard {
    pub(crate) fn register(pid: u32) -> Self {
        Self::register_with_progress(pid, None)
    }

    pub(crate) fn register_with_progress(pid: u32, progress_file: Option<&Path>) -> Self {
        let p = pid as i32;
        if p <= 0 {
            return Self { slot: None };
        }
        for i in 0..MAX_ACTIVE_PIDS {
            if ACTIVE_STATE[i].compare_exchange(0, 1, Ordering::AcqRel, Ordering::Acquire).is_ok() {
                ACTIVE_PIDS[i].store(p, Ordering::Release);
                clear_prog(i);
                if let Some(pf) = progress_file {
                    #[cfg(unix)]
                    {
                        use std::os::unix::ffi::OsStrExt;
                        let bytes = pf.as_os_str().as_bytes();
                        if !bytes.is_empty() && bytes.len() < PROG_CAP && !bytes.contains(&0) {
                            for (j, &b) in bytes.iter().enumerate() {
                                ACTIVE_PROG[i][j].store(b, Ordering::Relaxed);
                            }
                            ACTIVE_PROG[i][bytes.len()].store(0, Ordering::Relaxed);
                        }
                    }
                    #[cfg(not(unix))]
                    let _ = pf;
                }
                ACTIVE_STATE[i].store(2, Ordering::Release);
                return Self { slot: Some(i) };
            }
        }
        Self { slot: None }
    }

    #[cfg(all(test, unix))]
    fn stop_slot(&self) {
        if let Some(i) = self.slot {
            if ACTIVE_STATE[i].compare_exchange(2, 1, Ordering::AcqRel, Ordering::Acquire).is_ok() {
                let pid = ACTIVE_PIDS[i].swap(0, Ordering::AcqRel);
                if pid > 0 {
                    terminate_group(pid as u32);
                }
                clear_prog(i);
                ACTIVE_STATE[i].store(0, Ordering::Release);
            }
        }
    }
}

impl Drop for ActivePidGuard {
    fn drop(&mut self) {
        if let Some(i) = self.slot.take() {
            ACTIVE_PIDS[i].store(0, Ordering::Release);
            clear_prog(i);
            ACTIVE_STATE[i].store(0, Ordering::Release);
        }
    }
}

pub(crate) fn register_active_pid(pid: u32) -> ActivePidGuard {
    ActivePidGuard::register(pid)
}

/// Remove transient progress JSON and its `.tmp*` staging files (never touches objects or gen outputs).
pub fn cleanup_progress_file(path: &Path) {
    if path.as_os_str().is_empty() {
        return;
    }
    let _ = std::fs::remove_file(path);
    let Some(dir) = path.parent().filter(|d| !d.as_os_str().is_empty()) else { return };
    let Some(base) = path.file_name().and_then(|s| s.to_str()) else { return };
    let prefix = format!("{base}.tmp");
    if let Ok(rd) = std::fs::read_dir(dir) {
        for e in rd.flatten() {
            if e.file_name().to_str().is_some_and(|n| n.starts_with(&prefix)) {
                let _ = std::fs::remove_file(e.path());
            }
        }
    }
}

/// Terminate any active child groups registered across the process (used on quit, panic, or crash).
pub fn stop_all_active() {
    for i in 0..MAX_ACTIVE_PIDS {
        if ACTIVE_STATE[i].compare_exchange(2, 1, Ordering::AcqRel, Ordering::Acquire).is_ok() {
            let pid = ACTIVE_PIDS[i].swap(0, Ordering::AcqRel);
            if pid > 0 {
                terminate_group(pid as u32);
            }
            #[cfg(unix)]
            if ACTIVE_PROG[i][0].load(Ordering::Relaxed) != 0 {
                use std::os::unix::ffi::OsStrExt;
                let bytes: Vec<u8> = ACTIVE_PROG[i]
                    .iter()
                    .map(|b| b.load(Ordering::Relaxed))
                    .take_while(|&b| b != 0)
                    .collect();
                cleanup_progress_file(Path::new(std::ffi::OsStr::from_bytes(&bytes)));
                clear_prog(i);
            }
            ACTIVE_STATE[i].store(0, Ordering::Release);
        }
    }
}

#[cfg(unix)]
#[no_mangle]
pub extern "C" fn ag_stop_active_groups() {
    for i in 0..MAX_ACTIVE_PIDS {
        if ACTIVE_STATE[i].load(Ordering::Acquire) == 2 {
            let pid = ACTIVE_PIDS[i].swap(0, Ordering::AcqRel);
            if pid > 0 {
                crate::sys::send_signal(-pid, 9);
            }
            if ACTIVE_PROG[i][0].load(Ordering::Relaxed) != 0 {
                let mut buf = [0u8; PROG_CAP + 24];
                let mut n = 0;
                while n < PROG_CAP && ACTIVE_PROG[i][n].load(Ordering::Relaxed) != 0 {
                    buf[n] = ACTIVE_PROG[i][n].load(Ordering::Relaxed);
                    n += 1;
                }
                if let Ok(c) = std::ffi::CStr::from_bytes_with_nul(&buf[..n + 1]) {
                    crate::sys::unlink(c);
                }
                if pid > 0 {
                    for &b in b".tmp" { buf[n] = b; n += 1; }
                    let mut rev = [0u8; 16];
                    let mut r = 0;
                    let mut v = pid as u32;
                    while v > 0 || r == 0 {
                        rev[r] = b'0' + (v % 10) as u8;
                        v /= 10;
                        r += 1;
                    }
                    while r > 0 { r -= 1; buf[n] = rev[r]; n += 1; }
                    buf[n] = 0;
                    if let Ok(c) = std::ffi::CStr::from_bytes_with_nul(&buf[..n + 1]) {
                        crate::sys::unlink(c);
                    }
                }
            }
        }
    }
}

/// Install panic and fatal-signal hooks so active build/lift/convert process groups never survive a GUI crash.
pub fn install_crash_guards() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        let prev_panic = std::panic::take_hook();
        std::panic::set_hook(Box::new(move |info| {
            stop_all_active();
            prev_panic(info);
        }));
        #[cfg(unix)]
        {
            extern "C" { fn ag_install_sig_guards(stop_fn: extern "C" fn()); }
            // SAFETY: ag_stop_active_groups is a plain extern "C" fn the host only calls from its signal hook.
            unsafe { ag_install_sig_guards(ag_stop_active_groups); }
        }
    });
}

/// Handle for cancelling an active build tree from another thread.
#[derive(Clone)]
pub struct BuildStopper {
    pid: u32,
    stdin: Arc<Mutex<Option<std::process::ChildStdin>>>,
    #[cfg(windows)]
    job: Arc<Mutex<Option<crate::convert::JobGuard>>>,
}

impl BuildStopper {
    pub(crate) fn for_child(
        pid: u32,
        stdin: Option<std::process::ChildStdin>,
        #[cfg(windows)] job: Option<crate::convert::JobGuard>,
        #[cfg(not(windows))] _job: Option<()>,
    ) -> Self {
        Self {
            pid,
            stdin: Arc::new(Mutex::new(stdin)),
            #[cfg(windows)]
            job: Arc::new(Mutex::new(job)),
        }
    }

    pub fn stop(&self) {
        if let Ok(mut g) = self.stdin.lock() {
            drop(g.take());
        }
        #[cfg(unix)]
        terminate_group(self.pid);
        #[cfg(windows)]
        {
            // Dropping the sole JobGuard triggers KILL_ON_JOB_CLOSE across children.
            let had_job = self.job.lock().ok().and_then(|mut g| g.take()).is_some();
            if !had_job {
                terminate_process(self.pid);
            }
        }
    }
}

pub struct BuildRun {
    child: Child,
    reaped: bool,
    stdin: Arc<Mutex<Option<std::process::ChildStdin>>>,
    #[cfg(windows)]
    job: Arc<Mutex<Option<crate::convert::JobGuard>>>,
    #[cfg(not(windows))]
    _job: Option<()>,
    _active: ActivePidGuard,
    progress_file: PathBuf,
    last: Option<Progress>,
    started: Instant,
    readers: Vec<JoinHandle<()>>,
    stdout: Arc<Mutex<VecDeque<String>>>,
    stderr: Arc<Mutex<VecDeque<String>>>,
}

const MAX_OUTPUT_LINES: usize = 400;

fn drain_pipe<R: Read + Send + 'static>(pipe: R, sink: Arc<Mutex<VecDeque<String>>>) -> JoinHandle<()> {
    thread::spawn(move || {
        for line in BufReader::new(pipe).lines().map_while(Result::ok) {
            let mut q = sink.lock().unwrap();
            if q.len() >= MAX_OUTPUT_LINES { q.pop_front(); }
            q.push_back(line);
        }
    })
}

impl BuildRun {
    /// Spawn a child with both pipes drained by reader threads.  Public so a
    /// test can exercise the drain path without a real build tree.
    pub fn spawn_spec(spec: CommandSpec, progress_file: PathBuf) -> io::Result<Self> {
        cleanup_progress_file(&progress_file);
        let mut cmd = Command::new(&spec.program);
        cmd.args(&spec.args)
            .envs(spec.env.iter().map(|(k, v)| (k, v)))
            .stdin(if spec.watch_stdin { Stdio::piped() } else { Stdio::null() })
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        if spec.watch_stdin {
            cmd.env("AFTERGLOW_WATCH_STDIN", "1");
        }
        #[cfg(unix)]
        {
            use std::os::unix::process::CommandExt;
            cmd.process_group(0);
        }
        let mut child = cmd.spawn()?;
        let active = ActivePidGuard::register_with_progress(child.id(), Some(&progress_file));
        let stdin = Arc::new(Mutex::new(child.stdin.take()));
        let raw_job = crate::convert::job_object_for(&child);
        #[cfg(windows)]
        let job = Arc::new(Mutex::new(raw_job));
        #[cfg(not(windows))]
        let _job = raw_job;
        let stdout = Arc::new(Mutex::new(VecDeque::new()));
        let stderr = Arc::new(Mutex::new(VecDeque::new()));
        let mut readers = Vec::new();
        if let Some(pipe) = child.stdout.take() { readers.push(drain_pipe(pipe, stdout.clone())); }
        if let Some(pipe) = child.stderr.take() { readers.push(drain_pipe(pipe, stderr.clone())); }
        #[cfg(windows)]
        return Ok(Self { child, reaped: false, stdin, job, _active: active, progress_file, last: None, started: Instant::now(), readers, stdout, stderr });
        #[cfg(not(windows))]
        Ok(Self { child, reaped: false, stdin, _job, _active: active, progress_file, last: None, started: Instant::now(), readers, stdout, stderr })
    }

    /// Non-blocking poll: read the latest progress file and check the child.
    pub fn poll(&mut self) -> io::Result<BuildPoll> {
        if let Ok(text) = std::fs::read_to_string(&self.progress_file) {
            if let Ok(p) = parse_progress(&text) { self.last = Some(p); }
        }
        if let Some(status) = self.child.try_wait()? {
            self.reaped = true;
            for t in self.readers.drain(..) { let _ = t.join(); }
            cleanup_progress_file(&self.progress_file);
            return Ok(BuildPoll { progress: self.last.clone(), finished: true, success: Some(status.success()), exit_code: status.code(), elapsed: self.started.elapsed() });
        }
        Ok(BuildPoll { progress: self.last.clone(), finished: false, success: None, exit_code: None, elapsed: self.started.elapsed() })
    }

    /// Wait for the child.  Success is the exit code, never `finished` in the
    /// JSON (a failed link leaves finished:false, and a stale file can say
    /// true).  Reader threads are joined so no pipe is left open.
    pub fn wait(mut self) -> io::Result<BuildOutcome> {
        let status = self.child.wait()?;
        self.reaped = true;
        for t in self.readers.drain(..) { let _ = t.join(); }
        let last = std::fs::read_to_string(&self.progress_file)
            .ok()
            .and_then(|t| parse_progress(&t).ok())
            .or_else(|| self.last.take());
        cleanup_progress_file(&self.progress_file);
        Ok(BuildOutcome { success: status.success(), exit_code: status.code(), progress: last })
    }

    pub fn stopper(&self) -> BuildStopper {
        BuildStopper {
            pid: self.child.id(),
            stdin: Arc::clone(&self.stdin),
            #[cfg(windows)]
            job: Arc::clone(&self.job),
        }
    }

    pub fn kill(&mut self) -> io::Result<()> {
        if !self.reaped {
            self.stopper().stop();
        }
        let _ = self.child.kill();
        Ok(())
    }
}

impl Drop for BuildRun {
    fn drop(&mut self) {
        if !self.reaped && self.child.try_wait().ok().flatten().is_none() {
            let _ = self.kill();
            let _ = self.child.wait();
        }
        cleanup_progress_file(&self.progress_file);
    }
}

#[cfg(windows)]
pub(crate) fn terminate_process(pid: u32) {
    if pid == 0 { return; }
    crate::sys::terminate_process(pid);
}

#[cfg(unix)]
pub(crate) fn signal_group(pid: u32, sig: i32) {
    if pid == 0 { return; }
    crate::sys::send_signal(-(pid as i32), sig);
}

/// Terminate a child build and any spawned compilers in its process group.
pub fn terminate_group(pid: u32) {
    if pid == 0 { return; }
    #[cfg(unix)]
    {
        signal_group(pid, 15);
        signal_group(pid, 9);
    }
    #[cfg(windows)]
    terminate_process(pid);
}

impl BuildRun {
    pub fn progress(&self) -> Option<&Progress> { self.last.as_ref() }
    pub fn id(&self) -> u32 { self.child.id() }
    pub fn stdout_lines(&self) -> Vec<String> { self.stdout.lock().unwrap().iter().cloned().collect() }
    pub fn stderr_lines(&self) -> Vec<String> { self.stderr.lock().unwrap().iter().cloned().collect() }

    /// Take every line received since the last drain. Unlike `stdout_lines`,
    /// this cannot miss lines once the capped deque starts dropping old ones.
    pub fn drain_stdout(&mut self) -> Vec<String> {
        match self.stdout.lock() {
            Ok(mut q) => q.drain(..).collect(),
            Err(_) => Vec::new(),
        }
    }

    pub fn drain_stderr(&mut self) -> Vec<String> {
        match self.stderr.lock() {
            Ok(mut q) => q.drain(..).collect(),
            Err(_) => Vec::new(),
        }
    }
}
#[derive(Clone, Debug, PartialEq)]
pub struct BuildPoll {
    pub progress: Option<Progress>,
    pub finished: bool,
    pub success: Option<bool>,
    pub exit_code: Option<i32>,
    pub elapsed: Duration,
}

#[derive(Clone, Debug, PartialEq)]
pub struct BuildOutcome {
    pub success: bool,
    pub exit_code: Option<i32>,
    pub progress: Option<Progress>,
}

impl BuildOutcome {
    /// The rule used by the UI: a finished:true JSON cannot override a
    /// non-zero child status.
    pub fn verdict(&self) -> bool { self.success && self.exit_code == Some(0) }
}

// ---- Tiny JSON reader (flat objects only; no dependencies) ----------------

#[derive(Clone, Debug)]
enum JVal { Null, Bool(bool), Num(f64), Str(String) }

#[derive(Clone, Debug)]
struct Json(std::collections::BTreeMap<String, JVal>);

impl Json {
    fn parse(text: &str) -> Result<Self, String> {
        let mut p = Parser { b: text.as_bytes(), i: 0 };
        p.ws();
        let map = p.object()?;
        p.ws();
        if p.i != p.b.len() { return Err("trailing JSON".into()); }
        Ok(Json(map))
    }
    fn string(&self, k: &str) -> Option<&str> { match self.0.get(k) { Some(JVal::Str(s)) => Some(s), _ => None } }
    fn number(&self, k: &str) -> Option<f64> { match self.0.get(k) { Some(JVal::Num(n)) => Some(*n), _ => None } }
    fn number_opt(&self, k: &str) -> Option<f64> { self.number(k) }
    fn bool(&self, k: &str) -> Option<bool> { match self.0.get(k) { Some(JVal::Bool(b)) => Some(*b), _ => None } }
}

struct Parser<'a> { b: &'a [u8], i: usize }

impl<'a> Parser<'a> {
    fn ws(&mut self) { while self.i < self.b.len() && self.b[self.i].is_ascii_whitespace() { self.i += 1; } }
    fn object(&mut self) -> Result<std::collections::BTreeMap<String, JVal>, String> {
        let mut out = std::collections::BTreeMap::new();
        if self.b.get(self.i) != Some(&b'{') { return Err("expected {".into()); }
        self.i += 1;
        self.ws();
        if self.b.get(self.i) == Some(&b'}') { self.i += 1; return Ok(out); }
        loop {
            self.ws();
            let key = self.string()?;
            self.ws();
            if self.b.get(self.i) != Some(&b':') { return Err("expected :".into()); }
            self.i += 1;
            self.ws();
            let v = self.value()?;
            out.insert(key, v);
            self.ws();
            match self.b.get(self.i) {
                Some(b',') => { self.i += 1; }
                Some(b'}') => { self.i += 1; break; }
                _ => return Err("expected , or }".into()),
            }
        }
        Ok(out)
    }
    fn string(&mut self) -> Result<String, String> {
        if self.b.get(self.i) != Some(&b'"') { return Err("expected string".into()); }
        self.i += 1;
        let mut s = String::new();
        while let Some(&c) = self.b.get(self.i) {
            self.i += 1;
            match c {
                b'"' => return Ok(s),
                b'\\' => {
                    let e = *self.b.get(self.i).ok_or("eof escape")?; self.i += 1;
                    match e {
                        b'"' => s.push('"'), b'\\' => s.push('\\'), b'/' => s.push('/'),
                        b'b' => s.push('\u{8}'), b'f' => s.push('\u{c}'), b'n' => s.push('\n'),
                        b'r' => s.push('\r'), b't' => s.push('\t'),
                        b'u' => {
                            let hex = std::str::from_utf8(self.b.get(self.i..self.i + 4).ok_or("bad unicode")?).map_err(|_| "bad utf8")?;
                            self.i += 4;
                            let n = u32::from_str_radix(hex, 16).map_err(|_| "bad unicode")?;
                            s.push(char::from_u32(n).unwrap_or('\u{fffd}'));
                        }
                        _ => return Err("bad escape".into()),
                    }
                }
                _ => {
                    let start = self.i - 1;
                    let end = self.b[start..].iter().position(|&x| x == b'"' || x == b'\\').map(|n| start + n).unwrap_or(self.b.len());
                    // ASCII-only fast path; for UTF-8 copy the bytes from start..end.
                    let chunk = std::str::from_utf8(&self.b[start..end]).map_err(|_| "bad utf8")?;
                    s.push_str(chunk);
                    self.i = end;
                }
            }
        }
        Err("unterminated string".into())
    }
    fn value(&mut self) -> Result<JVal, String> {
        match self.b.get(self.i) {
            Some(b'"') => Ok(JVal::Str(self.string()?)),
            Some(b't') => { self.lit("true")?; Ok(JVal::Bool(true)) }
            Some(b'f') => { self.lit("false")?; Ok(JVal::Bool(false)) }
            Some(b'n') => { self.lit("null")?; Ok(JVal::Null) }
            Some(b'-') | Some(b'0'..=b'9') => {
                let start = self.i;
                if self.b.get(self.i) == Some(&b'-') { self.i += 1; }
                while matches!(self.b.get(self.i), Some(b'0'..=b'9') | Some(b'.') | Some(b'e') | Some(b'E') | Some(b'+') | Some(b'-')) { self.i += 1; }
                let s = std::str::from_utf8(&self.b[start..self.i]).map_err(|_| "bad number")?;
                s.parse::<f64>().map(JVal::Num).map_err(|_| "bad number".into())
            }
            _ => Err("bad value".into()),
        }
    }
    fn lit(&mut self, lit: &str) -> Result<(), String> {
        if self.b.get(self.i..self.i + lit.len()) == Some(lit.as_bytes()) { self.i += lit.len(); Ok(()) }
        else { Err("bad literal".into()) }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn check_scan_lines_are_skipped() {
        let out = "scanning sources\n[scan] 1/2\n{\"compile\": 3, \"relink\": true}\n";
        assert_eq!(parse_check_output(out).unwrap(), BuildCheck { compile: 3, relink: true, gen_changed: false, needs_lift: false });
        let out = "{\"compile\":0,\"relink\":false}\nSuccessfully linked x\n";
        assert_eq!(parse_check_output(out).unwrap(), BuildCheck { compile: 0, relink: false, gen_changed: false, needs_lift: false });
    }

    #[test]
    fn check_parses_gen_changed_and_defaults_false() {
        let changed = parse_check_output("{\"compile\":0,\"relink\":false,\"gen_changed\":true}").unwrap();
        assert!(changed.gen_changed);
        assert!(changed.needs_build());
        let absent = parse_check_output("{\"compile\":0,\"relink\":false}").unwrap();
        assert!(!absent.gen_changed);
        assert!(!absent.needs_build());
    }

    #[test]
    fn check_parses_needs_lift_as_a_build_need() {
        let c = parse_check_output("Overload check: ...\n{\"compile\": 0, \"relink\": true, \"gen_changed\": false, \"needs_lift\": true}").unwrap();
        assert!(c.needs_lift && c.needs_build());
        assert!(!parse_check_output("{\"compile\":0,\"relink\":false}").unwrap().needs_lift);
    }

    #[test]
    fn check_requires_last_json_fields() {
        assert!(parse_check_output("no json\n{\"gen_changed\":true}").is_err());
        assert!(parse_check_output("").is_err());
    }

    #[test]
    fn progress_states_parse() {
        let scan = parse_progress(r#"{"step":"scan","done":0,"total":0,"percent":0,"eta_seconds":null,"elapsed":0.5,"seeded":0,"jobs":12,"target":"x","finished":false}"#).unwrap();
        assert_eq!(scan.step, BuildStep::Scan);
        assert_eq!(scan.eta_seconds, None);
        assert_eq!(scan.percent, 0);
        let compile = parse_progress(r#"{"step":"compile","done":12,"total":100,"percent":42,"eta_seconds":33.5,"elapsed":4.25,"finished":false}"#).unwrap();
        assert_eq!(compile.step, BuildStep::Compile);
        assert_eq!((compile.done, compile.total, compile.percent), (12, 100, 42));
        assert_eq!(compile.eta_seconds, Some(33.5));
        let link = parse_progress(r#"{"step":"link","done":100,"total":100,"percent":100,"eta_seconds":null,"elapsed":60,"finished":false}"#).unwrap();
        assert_eq!(link.step, BuildStep::Link);
        assert!(!link.is_finished());
        let finished = parse_progress(r#"{"step":"link","done":100,"total":100,"percent":100,"finished":true,"failed":false}"#).unwrap();
        assert!(finished.is_finished());
        assert!(!finished.failed);
        assert!(finished.finished);
        let failed = parse_progress(r#"{"step":"failed","percent":42,"failed":true,"exit_code":1,"finished":false}"#).unwrap();
        assert_eq!(failed.step, BuildStep::Failed);
        assert!(failed.failed);
        assert_eq!(failed.exit_code, Some(1));
    }

    #[test]
    fn progress_missing_old_fields() {
        let p = parse_progress(r#"{"step":"compile","done":1,"total":2,"percent":50}"#).unwrap();
        assert_eq!(p.elapsed, 0.0);
        assert_eq!(p.failed, false);
        assert_eq!(p.exit_code, None);
        assert!(parse_progress("not json").is_err());
    }

    #[test]
    fn commands_use_absolute_paths_and_cache() {
        let mut p = BuildPaths::new("rel/work", "rel/host");
        p.build_script = PathBuf::from("scripts/build.py");
        p.objcache = Some(PathBuf::from("cache/obj"));
        p.afterglow = Some(PathBuf::from("bin/afterglow"));
        let c = p.check_command().unwrap();
        assert!(c.args.iter().any(|a| a == "--check"));
        assert!(c.args.windows(2).any(|w| w[0] == "--work" && Path::new(&w[1]).is_absolute()));
        assert!(c.args.windows(2).any(|w| w[0] == "--host" && Path::new(&w[1]).is_absolute()));
        assert!(c.env.iter().any(|(k, v)| k == "AFTERGLOW_OBJCACHE" && Path::new(v).is_absolute()));
        let b = p.build_command().unwrap();
        assert!(b.args.windows(2).any(|w| w[0] == "--progress-json" && Path::new(&w[1]).is_absolute()));
        let a = p.afterglow_command().unwrap();
        assert_eq!(a.args[0], "build");
        assert!(a.env.iter().any(|(k, v)| k == "WORK_DIR" && Path::new(v).is_absolute()));
        // the tuning reaches the check, the build and the wrapper alike, or the check would ask for a rebuild
        let tuned = |s: &CommandSpec| s.env.iter().any(|(k, v)| k == "AFTERGLOW_PGO_GEN" && v == "1");
        assert!(!tuned(&c) && !tuned(&b) && !tuned(&a));
        p.tuning = Some(crate::tune::Built::Recording);
        assert!([p.check_command(), p.build_command(), p.afterglow_command()].iter().all(|s| tuned(s.as_ref().unwrap())));
        let m = p.merge_command(["x".into()]).unwrap();
        assert!(Path::new(&m.args[0]).ends_with("pgo_merge.py") && m.args[1] == "x");
    }

    #[test]
    fn check_refuses_unlifted_work_dir() {
        let w = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target").join(format!("afterglow-unlifted-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&w);
        std::fs::create_dir_all(w.join("sa/gen")).unwrap();
        let p = BuildPaths::new(&w, &w);
        let e = p.check().unwrap_err();
        assert_eq!(e.kind(), std::io::ErrorKind::InvalidInput);
        assert!(!p.has_code_chunks());
        let _ = std::fs::remove_dir_all(&w);
    }

    #[test]
    fn status_combines_lift_vk_and_check() {
        assert!(BuildStatus::ready().ready);
        assert_eq!(BuildStatus::combine(true, false, &BuildCheck { compile: 0, relink: false, gen_changed: false, needs_lift: false }), BuildStatus { needs_lift: true, needs_vk: false, needs_build: false, ready: false });
        assert_eq!(BuildStatus::combine(false, true, &BuildCheck { compile: 2, relink: false, gen_changed: false, needs_lift: false }), BuildStatus { needs_lift: false, needs_vk: true, needs_build: true, ready: false });
    }

    #[test]
    fn success_is_exit_code_not_json() {
        let finished = parse_progress(r#"{"step":"link","percent":100,"finished":true}"#).unwrap();
        let out = BuildOutcome { success: false, exit_code: Some(1), progress: Some(finished) };
        assert!(!out.verdict());
        let ok = BuildOutcome { success: true, exit_code: Some(0), progress: None };
        assert!(ok.verdict());
    }

    #[test]
    fn json_unescapes_strings() {
        let p = parse_progress(r#"{"step":"compile","target":"C:\\x\\y","done":0,"total":1,"percent":0}"#).unwrap();
        assert_eq!(p.step, BuildStep::Compile);
        let p = parse_progress("{\"step\":\"comp\\u0069le\"}").unwrap();
        assert_eq!(p.step, BuildStep::Compile);
    }
    #[cfg(unix)]
    #[test]
    fn large_output_is_drained_without_deadlock() {
        use std::sync::mpsc;
        use std::time::Duration;
        let mut spec = CommandSpec::new("sh");
        spec.args.push("-c".into());
        spec.args.push("yes abcdefghijklmnopqrstuvwxyz | head -c 300000; yes abcdefghijklmnopqrstuvwxyz | head -c 300000 >&2".into());
        let run = BuildRun::spawn_spec(spec, PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target").join("afterglow-no-progress.json")).unwrap();
        let (tx, rx) = mpsc::channel();
        std::thread::spawn(move || { let _ = tx.send(run.wait()); });
        let out = rx.recv_timeout(Duration::from_secs(15)).expect("child deadlocked on a full pipe");
        assert!(out.unwrap().success);
    }

    #[test]
    fn lift_and_vk_commands_use_absolute_paths() {
        let mut p = BuildPaths::new("rel/work", "rel/host");
        p.build_script = PathBuf::from("scripts/build.py");
        p.lift_script = PathBuf::from("scripts/lift.py");
        p.build_vk_script = PathBuf::from("scripts/build_vk.py");
        p.game_dir = Some(PathBuf::from("rel/game"));
        p.afterglow = Some(PathBuf::from("bin/afterglow"));
        let lift = p.lift_command().unwrap();
        assert!(lift.args.windows(2).any(|w| w[0] == "--progress-json" && Path::new(&w[1]).is_absolute()));
        assert!(lift.args.windows(2).any(|w| w[0] == "--work" && Path::new(&w[1]).is_absolute()));
        assert!(lift.args.windows(2).any(|w| w[0] == "--host" && Path::new(&w[1]).is_absolute()));
        assert!(lift.args.windows(2).any(|w| w[0] == "--exefs" && Path::new(&w[1]).is_absolute()));
        assert!(lift.env.iter().any(|(k, v)| k == "GAME_DIR" && Path::new(v).is_absolute()));
        let al = p.afterglow_lift_command().unwrap();
        assert_eq!(al.args[0], "lift");
        assert!(al.args.windows(2).any(|w| w[0] == "--progress-json" && Path::new(&w[1]).is_absolute()));
        assert!(al.env.iter().any(|(k, v)| k == "WORK_DIR" && Path::new(v).is_absolute()));
        assert!(al.env.iter().any(|(k, v)| k == "GAME_DIR" && Path::new(v).is_absolute()));
        let vk = p.build_vk_command().unwrap();
        assert!(vk.args.windows(2).any(|w| w[0] == "--repo" && Path::new(&w[1]).is_absolute()));
        assert!(vk.args.windows(2).any(|w| w[0] == "--work" && Path::new(&w[1]).is_absolute()));
        assert!(vk.args.windows(2).any(|w| w[0] == "--progress-json" && Path::new(&w[1]).is_absolute()));
        assert_eq!(parse_progress(r#"{"step":"lift","done":10,"total":100,"percent":10}"#).unwrap().step, BuildStep::Lift);
        if std::env::var_os("AFTERGLOW_JOBS_MEMCAP").is_none() {
            let bc = p.build_command().unwrap();
            assert!(bc.env.iter().any(|(k, v)| k == "AFTERGLOW_JOBS_MEMCAP" && v == "1"));
        }
        if std::env::var_os("AG_LIFT_ASM_ENTRIES").is_none() {
            assert!(lift.env.iter().any(|(k, v)| k == "AG_LIFT_ASM_ENTRIES" && v == "1"));
            assert!(al.env.iter().any(|(k, v)| k == "AG_LIFT_ASM_ENTRIES" && v == "1"));
        }
        if std::env::var_os("AG_PYTHON").is_none() {
            assert_eq!(lift.program, "python3");
        }
    }

    #[test]
    fn status_walks_lift_vk_build_ready() {
        let w = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target").join(format!("afterglow-status-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&w);
        std::fs::create_dir_all(w.join("sa/gen")).unwrap();
        std::fs::create_dir_all(w.join("sa/image")).unwrap();
        let p = BuildPaths::new(&w, &w);
        let s = p.inspect();
        assert!(s.needs_lift && s.needs_vk && s.needs_build && !s.ready);
        std::fs::write(w.join("sa/gen/code_x.c"), "void f_0(void) {}\n").unwrap();
        std::fs::write(w.join("sa/image/image.bin"), "x").unwrap();
        let s = p.inspect();
        assert!(!s.needs_lift && s.needs_vk && s.needs_build && !s.ready);
        std::fs::write(w.join(crate::layout::vk_name()), "x").unwrap();
        let s = p.inspect();
        assert!(!s.needs_lift && !s.needs_vk && s.needs_build && !s.ready);
        std::fs::write(w.join(crate::layout::con_name()), "x").unwrap();
        std::fs::write(w.join("afterglow.build.json"), "{}").unwrap();
        assert!(p.inspect().ready);
        let _ = std::fs::remove_dir_all(&w);
    }

    #[cfg(unix)]
    #[cfg(unix)]
    #[test]
    fn stopper_terminates_running_process_group() {
        let dir = std::env::temp_dir().join(format!("afterglow-stop-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let mut spec = CommandSpec::new("sh");
        spec.args.push("-c".into());
        spec.args.push("sleep 30".into());
        let run = BuildRun::spawn_spec(spec, dir.join("prog.json")).unwrap();
        let stopper = run.stopper();
        stopper.stop();
        let out = run.wait().unwrap();
        assert!(!out.success);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn drain_returns_lines_past_the_cap() {
        let target = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target");
        let _ = std::fs::create_dir_all(&target);
        let flag = target.join(format!("afterglow-drain-{}.flag", std::process::id()));
        let progress = target.join(format!("afterglow-drain-{}.json", std::process::id()));
        let _ = std::fs::remove_file(&flag);
        let mut spec = CommandSpec::new("sh");
        spec.args.push("-c".into());
        spec.args.push(
            "i=0; while [ $i -lt 400 ]; do echo line$i; i=$((i+1)); done;              while [ ! -f \"$DRAIN_FLAG\" ]; do sleep 0.01; done;              while [ $i -lt 450 ]; do echo line$i; i=$((i+1)); done"
                .into(),
        );
        spec.env.push(("DRAIN_FLAG".into(), flag.as_os_str().to_os_string()));
        let mut run = BuildRun::spawn_spec(spec, progress).unwrap();
        let mut got = Vec::new();
        loop {
            got.extend(run.drain_stdout());
            if got.len() >= MAX_OUTPUT_LINES && !flag.exists() {
                std::fs::write(&flag, b"go").unwrap();
            }
            let poll = run.poll().unwrap();
            if poll.finished {
                got.extend(run.drain_stdout());
                assert_eq!(poll.success, Some(true));
                break;
            }
            std::thread::sleep(Duration::from_millis(5));
        }
        let _ = std::fs::remove_file(&flag);
        assert_eq!(got.len(), 450, "the cap dropped lines before drive() drained them");
        assert_eq!(got.first().map(String::as_str), Some("line0"));
        assert_eq!(got.last().map(String::as_str), Some("line449"));
    }

    #[cfg(unix)]
    #[test]
    fn dropping_build_run_kills_its_process_group() {
        let target = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target");
        let _ = std::fs::create_dir_all(&target);
        let pid_file = target.join(format!("afterglow-pgid-{}.pid", std::process::id()));
        let _ = std::fs::remove_file(&pid_file);
        let mut spec = CommandSpec::new("sh");
        spec.args.push("-c".into());
        spec.args.push(format!("sleep 30 & echo $! > {}; wait", pid_file.display()).into());
        let run = BuildRun::spawn_spec(spec, target.join(format!("afterglow-pgid-{}.json", std::process::id()))).unwrap();
        for _ in 0..50 {
            if pid_file.is_file() && !std::fs::read_to_string(&pid_file).unwrap_or_default().trim().is_empty() {
                break;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        let child_pid: i32 = std::fs::read_to_string(&pid_file).unwrap().trim().parse().unwrap();
        let _ = std::fs::remove_file(&pid_file);
        drop(run);
        std::thread::sleep(Duration::from_millis(60));
        let proc_dir = PathBuf::from(format!("/proc/{child_pid}"));
        let alive = proc_dir.exists() && std::fs::read_to_string(proc_dir.join("stat"))
            .is_ok_and(|s| !s.contains(") Z "));
        assert!(!alive, "subchild {child_pid} survived BuildRun::drop");
    }

    #[cfg(unix)]
    #[test]
    fn cleanup_removes_transient_progress_keeps_objects_and_stop_all_kills_group() {
        let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target").join(format!("afterglow-cleanup-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let prog = dir.join("build-progress.json");
        let prog_tmp = dir.join("build-progress.json.tmp123");
        let keep_obj = dir.join("code_000.o");
        std::fs::write(&prog, b"{}").unwrap();
        std::fs::write(&prog_tmp, b"{}").unwrap();
        std::fs::write(&keep_obj, b"obj").unwrap();

        let pid_file = dir.join("child.pid");
        let mut spec = CommandSpec::new("sh");
        spec.watch_stdin = true;
        spec.args.push("-c".into());
        spec.args.push(format!("sleep 30 & echo $! > {}; wait", pid_file.display()).into());
        let _run = BuildRun::spawn_spec(spec, prog.clone()).unwrap();
        assert!(!prog.exists(), "spawn_spec cleans old progress file");
        std::fs::write(&prog, b"{}").unwrap();
        std::fs::write(&prog_tmp, b"{}").unwrap();

        for _ in 0..50 {
            if pid_file.is_file() && !std::fs::read_to_string(&pid_file).unwrap_or_default().trim().is_empty() {
                break;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        let child_pid: i32 = std::fs::read_to_string(&pid_file).unwrap().trim().parse().unwrap();

        _run._active.stop_slot();
        drop(_run);
        std::thread::sleep(Duration::from_millis(60));

        assert!(!prog.exists(), "progress json removed on drop");
        assert!(!prog_tmp.exists(), "progress tmp removed on drop");
        assert!(keep_obj.is_file(), "resumable object file must remain in place");
        let proc_dir = PathBuf::from(format!("/proc/{child_pid}"));
        let alive = proc_dir.exists() && std::fs::read_to_string(proc_dir.join("stat"))
            .is_ok_and(|s| !s.contains(") Z "));
        assert!(!alive, "child {child_pid} survived stop_all_active");
        let _ = std::fs::remove_dir_all(&dir);
    }
}
