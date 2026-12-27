//! The launcher's UI view models.
//!
//! Nothing here is a gpui type: `window.rs`, `options_tab.rs` and `pads.rs`
//! render these values, and the build/play/log/controller backends (L7, L8, L9)
//! implement the traits at the bottom. The model records what the player did
//! and what a backend reported; it never runs a build, starts the game or
//! opens a controller itself.

use std::collections::{BTreeSet, VecDeque};
use std::fmt;
use std::path::PathBuf;
use std::time::Duration;

/// The message the stub backends return until L7/L8/L9 land.
pub const BACKEND_MISSING: &str = "not wired yet: the build/play/log backends land in L7-L9";

// ---------------------------------------------------------------------------
// The guided setup flow (the Play view's first row)

/// What the player has to do next, from `build.py --check`'s answer.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SetupStage {
    /// No unpacked game found: the player picks the folder that holds exefs and romfs.
    NeedDump,
    /// A dump is there, the game has not been lifted yet.
    Lift,
    /// Lifted, the renderer has not been built.
    BuildRenderer,
    /// Renderer built, the game itself has not been built.
    BuildGame,
    /// Everything is built but the source changed: a rebuild is needed.
    RebuildNeeded,
    /// Nothing to do: Play.
    ReadyToPlay,
}

impl SetupStage {
    pub const ALL: [SetupStage; 6] = [
        SetupStage::NeedDump,
        SetupStage::Lift,
        SetupStage::BuildRenderer,
        SetupStage::BuildGame,
        SetupStage::RebuildNeeded,
        SetupStage::ReadyToPlay,
    ];

    /// The line the stepper shows under its number.
    pub fn label(self) -> &'static str {
        match self {
            SetupStage::NeedDump => "Set up game and build folders",
            SetupStage::Lift => "Lift the game",
            SetupStage::BuildRenderer => "Build the renderer",
            SetupStage::BuildGame => "Build the game",
            SetupStage::RebuildNeeded => "Rebuild needed",
            SetupStage::ReadyToPlay => "Ready to play",
        }
    }

    /// Which of the five steps the player is on (1-based).
    pub fn step(self) -> u8 {
        match self {
            SetupStage::NeedDump => 1,
            SetupStage::Lift => 2,
            SetupStage::BuildRenderer => 3,
            SetupStage::BuildGame | SetupStage::RebuildNeeded => 4,
            SetupStage::ReadyToPlay => 5,
        }
    }

    /// The button that moves the flow on.
    pub fn action(self) -> PrimaryAction {
        match self {
            SetupStage::NeedDump => PrimaryAction::ChooseFolder,
            SetupStage::Lift => PrimaryAction::Lift,
            SetupStage::BuildRenderer => PrimaryAction::BuildRenderer,
            SetupStage::BuildGame => PrimaryAction::BuildGame,
            SetupStage::RebuildNeeded => PrimaryAction::Rebuild,
            SetupStage::ReadyToPlay => PrimaryAction::Play,
        }
    }

    pub fn is_ready(self) -> bool {
        self == SetupStage::ReadyToPlay
    }
}

/// The Play view's primary action button (plus
/// port's build steps).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum PrimaryAction {
    Play,
    ChooseFolder,
    ChooseWork,
    Lift,
    BuildRenderer,
    BuildGame,
    Rebuild,
    /// Run initial dump conversion.
    Convert,
    /// Retry conversion targeting older x86-64 v2 CPUs.
    ConvertOlder,
}

impl PrimaryAction {
    pub fn label(self) -> &'static str {
        match self {
            PrimaryAction::Play => "Play",
            PrimaryAction::ChooseFolder => "Choose my game folder...",
            PrimaryAction::ChooseWork => "Choose native game folder...",
            PrimaryAction::Lift => "Lift my game",
            PrimaryAction::BuildRenderer => "Build the renderer",
            PrimaryAction::BuildGame => "Build the game",
            PrimaryAction::Rebuild => "Rebuild",
            PrimaryAction::Convert => "Convert my game",
            PrimaryAction::ConvertOlder => "Convert for an older processor",
        }
    }
}

/// `build.py --check`'s verdict, as the badge beside the title.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum CheckBadge {
    Unknown,
    Checking,
    Ready,
    NeedsDump,
    NeedsLift,
    NeedsRenderer,
    NeedsGame,
    NeedsRebuild,
}

impl CheckBadge {
    pub fn text(self) -> &'static str {
        match self {
            CheckBadge::Unknown => "Not checked",
            CheckBadge::Checking => "Checking...",
            CheckBadge::Ready => "Ready to play",
            CheckBadge::NeedsDump => "Setup needed",
            CheckBadge::NeedsLift => "Lift needed",
            CheckBadge::NeedsRenderer => "Renderer missing",
            CheckBadge::NeedsGame => "Game not built",
            CheckBadge::NeedsRebuild => "Rebuild needed",
        }
    }

    pub fn stage(self) -> SetupStage {
        match self {
            CheckBadge::Ready | CheckBadge::Checking => SetupStage::ReadyToPlay,
            CheckBadge::NeedsDump => SetupStage::NeedDump,
            CheckBadge::NeedsLift => SetupStage::Lift,
            CheckBadge::NeedsRenderer => SetupStage::BuildRenderer,
            CheckBadge::NeedsGame => SetupStage::BuildGame,
            CheckBadge::NeedsRebuild => SetupStage::RebuildNeeded,
            CheckBadge::Unknown => SetupStage::NeedDump,
        }
    }

    /// True for the badges that want the player to do something.
    pub fn is_actionable(self) -> bool {
        !matches!(self, CheckBadge::Ready | CheckBadge::Checking | CheckBadge::Unknown)
    }
}

// ---------------------------------------------------------------------------
// Progress and ETA

/// The build step a progress line is about.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum BuildStep {
    Scan,
    Lift,
    Compile,
    Link,
    Shaders,
    Failed,
    Done,
}

impl BuildStep {
    pub fn label(self) -> &'static str {
        match self {
            BuildStep::Scan => "scan",
            BuildStep::Lift => "lift",
            BuildStep::Compile => "compile",
            BuildStep::Link => "link",
            BuildStep::Shaders => "shaders",
            BuildStep::Failed => "failed",
            BuildStep::Done => "done",
        }
    }
}

/// The Play view's progress bar, ETA and step label.
/// "0:42" or "1:02:03" for elapsed and ETA readouts.
pub fn format_duration(d: Duration) -> String {
    let s = d.as_secs();
    if s >= 3600 {
        format!("{}:{:02}:{:02}", s / 3600, (s % 3600) / 60, s % 60)
    } else {
        format!("{}:{:02}", s / 60, s % 60)
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Progress {
    pub step: BuildStep,
    pub done: u64,
    pub total: u64,
    pub weighted_percent: Option<u8>,
    pub weighted_eta: Option<Option<Duration>>,
    pub elapsed: Duration,
    pub detail: String,
}

impl Progress {
    pub fn new(total: u64) -> Self {
        Progress {
            step: BuildStep::Scan,
            done: 0,
            total,
            weighted_percent: None,
            weighted_eta: None,
            elapsed: Duration::ZERO,
            detail: String::new(),
        }
    }

    /// 0.0 to 1.0; prefers progress.py's byte-weighted percent when available.
    pub fn fraction(&self) -> f32 {
        if let Some(pct) = self.weighted_percent {
            return (pct.min(100) as f32) / 100.0;
        }
        if self.total == 0 {
            return 0.0;
        }
        (self.done.min(self.total) as f32) / (self.total as f32)
    }

    /// The percentage the bar's label shows (rounded, 0 to 100).
    pub fn percent(&self) -> u32 {
        if let Some(pct) = self.weighted_percent {
            return u32::from(pct.min(100));
        }
        (self.fraction() * 100.0).round() as u32
    }

    /// The time left; prefers progress.py's weighted rolling-rate ETA.
    pub fn eta(&self) -> Option<Duration> {
        if let Some(eta) = self.weighted_eta {
            return eta;
        }
        if self.done == 0 || self.total <= self.done {
            return None;
        }
        let per_item = self.elapsed.as_secs_f64() / (self.done as f64);
        let left = per_item * ((self.total - self.done) as f64);
        if !left.is_finite() || left < 0.0 {
            return None;
        }
        Some(Duration::from_secs(left.round() as u64))
    }

    /// "0:42", "1:02:03", or "--:--" while there is no estimate.
    pub fn format_eta(&self) -> String {
        self.eta().map(format_duration).unwrap_or_else(|| "--:--".to_string())
    }

    /// "compile 3/10 - 30% - ETA 0:42"; for the shaders the part they are at: "Translating shaders - 30% - ETA 0:42"
    pub fn line(&self) -> String {
        if self.step == BuildStep::Shaders && !self.detail.is_empty() {
            return format!("{} - {}% - ETA {}", self.detail, self.percent(), self.format_eta());
        }
        let mut s = format!("{} {}/{} - {}%", self.step.label(), self.done, self.total, self.percent());
        if self.step == BuildStep::Failed {
            return format!("{} {} {}/{}", self.step.label(), self.detail, self.done, self.total);
        }
        s.push_str(" - ETA ");
        s.push_str(&self.format_eta());
        s
    }
}

// ---------------------------------------------------------------------------
// The live log

/// The scrollable status/log lines under the action area.
#[derive(Clone, Debug)]
pub struct LogBuffer {
    lines: VecDeque<String>,
    cap: usize,
}

impl Default for LogBuffer {
    fn default() -> Self {
        LogBuffer { lines: VecDeque::new(), cap: 500 }
    }
}

impl LogBuffer {
    pub fn with_cap(cap: usize) -> Self {
        LogBuffer { lines: VecDeque::new(), cap: cap.max(1) }
    }

    pub fn push(&mut self, line: impl Into<String>) {
        let line = line.into();
        for part in line.split(['\n', '\r']) {
            let part = part.trim();
            if part.is_empty() {
                continue;
            }
            if self.lines.len() == self.cap {
                self.lines.pop_front();
            }
            self.lines.push_back(part.to_string());
        }
    }

    pub fn len(&self) -> usize {
        self.lines.len()
    }

    pub fn is_empty(&self) -> bool {
        self.lines.is_empty()
    }

    pub fn iter(&self) -> impl Iterator<Item = &String> {
        self.lines.iter()
    }

    pub fn joined(&self) -> String {
        self.lines.iter().cloned().collect::<Vec<_>>().join("\n")
    }
}

// ---------------------------------------------------------------------------
// Online connection mode

/// How the game reaches the online services.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Way {
    /// Nothing chosen: the launcher starts with whatever the environment says.
    None,
    /// Offline, with the local stub the automated Windows runs use.
    Standin,
    /// Signing in with the player's online package.
    Package,
}

impl Way {
    pub fn as_str(self) -> &'static str {
        match self {
            Way::None => "",
            Way::Standin => "standin",
            Way::Package => "package",
        }
    }

    pub fn from_str(s: &str) -> Way {
        match s {
            "standin" => Way::Standin,
            "package" => Way::Package,
            _ => Way::None,
        }
    }

}

/// The online package, as `find_ways()`/`show_ways()` report it.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct WayOption {
    /// The launcher found what this choice needs.
    pub available: bool,
    /// ... and it can be used (a tester package with a broken key cannot).
    pub usable: bool,
    /// The path (or the stand-in's folder), as the row shows it.
    pub note: String,
    /// One concise line under the row: what a start would do, or why it cannot.
    pub detail: String,
}

impl WayOption {
    pub fn shown(&self) -> bool {
        self.available
    }

    pub fn enabled(&self) -> bool {
        self.available && self.usable
    }
}

/// Settings, Advanced, Tuning: the status line and which of its buttons work.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct TuneRow {
    pub status: String,
    pub record: bool,
    pub apply: bool,
    pub reset: bool,
}

/// `ready`: the game is converted or built. `busy`: it runs, or a job does.
pub fn tune_row(s: &crate::tune::Status, ready: bool, busy: bool) -> TuneRow {
    use crate::tune::Built;
    let files = match s.profiles {
        1 => "1 profile file".to_string(),
        n => format!("{n} profile files"),
    };
    let mut status = match s.built {
        Built::Untuned => "Untuned".to_string(),
        Built::Recording => format!("Recording ({files})"),
        Built::Tuned => "PGO-tuned".to_string(),
    };
    let blocked = s.blocked.as_deref().or((!ready).then_some("there is no finished game yet"));
    if let Some(why) = blocked {
        status.push_str(&format!(". Not available: {why}."));
    } else if s.built == Built::Untuned && s.profiles > 0 {
        status.push_str(&format!(" ({files} recorded)"));
    }
    let free = !busy && ready;
    TuneRow {
        status,
        record: free && s.blocked.is_none(),
        apply: free && s.blocked.is_none() && s.profiles > 0,
        reset: free && (s.built != Built::Untuned || s.profiles > 0),
    }
}

// ---------------------------------------------------------------------------
// The launcher model

/// What a view asks the app to do when the player presses something.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ActionRequest {
    PickFolder,
    PickWork,
    Lift,
    Build { step: BuildStep, older_processor: bool },
    Cancel,
    StopGame,
    Play,
    /// Run the game's `--prepare-shaders` (a job of its own, with Cancel).
    PrepareShaders,
    /// Record, apply or reset the tuning (a build of its own, with Cancel).
    Tune(crate::tune::Action),
    CollectLogs,
    TestPads,
    OpenOptions,
    /// Ask the release feed about available updates (read-only, off the UI thread).
    CheckUpdate,
    /// Download, verify and install the available update.
    InstallUpdate,
    /// Respawn the installed AppImage and exit so the new build runs.
    RestartUpdate,
}

/// Tracks how the dump folder was selected.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FolderFrom {
    None,
    Found,
    Chosen,
}

/// Verdict of the dump / build location checker.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub enum FolderCheck {
    #[default]
    Unset,
    Good(String),
    Bad(String),
}

impl FolderCheck {
    pub fn is_good(&self) -> bool { matches!(self, FolderCheck::Good(_)) }
    pub fn is_bad(&self) -> bool { matches!(self, FolderCheck::Bad(_)) }
    pub fn reason(&self) -> Option<&str> {
        match self {
            FolderCheck::Bad(why) => Some(why.as_str()),
            _ => None,
        }
    }
}

/// What the update banner shows.
#[derive(Clone, Debug, PartialEq)]
pub enum UpdateUiState {
    /// Nothing checked yet (auto-check off and no manual check).
    Idle,
    Checking,
    UpToDate { version: String },
    Available(crate::updater::UpdatePlan),
    Unavailable(String),
    Failed(String),
    Installing(crate::updater::UpdatePlan),
    InstallFailed { plan: crate::updater::UpdatePlan, error: String },
    /// Installed in place (AppImage) or staged (Windows): a restart finishes it.
    RestartReady(crate::updater::UpdatePlan),
}

/// The Play & Setup view's state.
#[derive(Clone, Debug)]
pub struct LauncherModel {
    pub check: CheckBadge,
    pub stage: SetupStage,
    pub bot_match: bool,
    pub way: Way,
    pub standin: WayOption,
    pub package: WayOption,
    pub game_folder: Option<PathBuf>,
    pub folder_from: FolderFrom,
    pub dump_check: FolderCheck,
    pub work_check: FolderCheck,
    pub progress: Option<Progress>,
    pub log: LogBuffer,
    pub notice: String,
    pub notice_path: Option<PathBuf>,
    pub running: bool,
    pub game_running: bool,
    pub cancelling: bool,
    /// Conversion (Convert/ConvertOlder) is still offered via CLI or bundle fallback.
    pub convert_offered: bool,
    /// True when the dump is valid but the native build location is still unset.
    pub missing_work: bool,
    /// True when valid folders and built game binaries exist even if `--check` errored.
    pub can_play: bool,
    /// Whether the shaders are prepared for the next start (crate::prepare).
    pub preload: crate::prepare::Preload,
    /// The self-update status the banner shows.
    pub update: UpdateUiState,
    /// A failed staged Windows update (`_update/error.txt` without `applied`), shown as a warning.
    pub update_error: Option<String>,
}

impl Default for LauncherModel {
    fn default() -> Self {
        LauncherModel {
            check: CheckBadge::Unknown,
            stage: SetupStage::NeedDump,
            bot_match: false,
            way: Way::None,
            standin: WayOption::default(),
            package: WayOption::default(),
            game_folder: None,
            folder_from: FolderFrom::None,
            dump_check: FolderCheck::Unset,
            work_check: FolderCheck::Unset,
            progress: None,
            log: LogBuffer::default(),
            notice: String::new(),
            notice_path: None,
            running: false,
            game_running: false,
            cancelling: false,
            convert_offered: true,
            missing_work: false,
            can_play: false,
            preload: crate::prepare::Preload::NotPreloaded,
            update: UpdateUiState::Idle,
            update_error: None,
        }
    }
}

impl LauncherModel {
    pub fn new() -> Self {
        Self::default()
    }

    /// Start an update check; false when a check, install or pending restart owns the banner.
    pub fn begin_update_check(&mut self) -> bool {
        if matches!(
            self.update,
            UpdateUiState::Checking | UpdateUiState::Installing(_) | UpdateUiState::RestartReady(_)
        ) {
            return false;
        }
        self.update = UpdateUiState::Checking;
        true
    }

    /// Take a check answer and return the log line for it. A late answer cannot
    /// overwrite an install that already moved the banner on.
    pub fn apply_update_check(&mut self, res: Result<crate::updater::CheckOutcome, String>) -> Option<String> {
        use crate::updater::CheckOutcome;
        if matches!(self.update, UpdateUiState::Installing(_) | UpdateUiState::RestartReady(_)) {
            return None;
        }
        let (state, line) = match res {
            Ok(CheckOutcome::UpToDate { detail, .. }) => (
                UpdateUiState::UpToDate { version: crate::VERSION.to_string() },
                format!("update: {}", detail),
            ),
            Ok(CheckOutcome::Available(plan)) => {
                let line = format!(
                    "update: {} is available (asset {}, sha256 {})",
                    plan.version, plan.asset_name, plan.sha256
                );
                (UpdateUiState::Available(plan), line)
            }
            Ok(CheckOutcome::Unavailable { version, tag, reason }) => (
                UpdateUiState::Unavailable(format!("{}: {}", version, reason)),
                format!("update: {} (tag {}) is not installable: {}", version, tag, reason),
            ),
            Err(e) => (UpdateUiState::Failed(e.clone()), format!("update: check failed: {}", e)),
        };
        self.update = state;
        Some(line)
    }

    /// Why an install must be refused right now, if it must: the game, a build,
    /// a lift, a conversion or a log collection is running.
    pub fn install_blocked_reason(&self, game: &std::path::Path) -> Option<&'static str> {
        self.install_blocked_for(crate::ini::game_running(game))
    }

    /// Same, with the game-lock probe passed in so callers and tests do not probe the lock again.
    pub fn install_blocked_for(&self, external_running: bool) -> Option<&'static str> {
        if self.running || self.game_running || external_running {
            Some("cannot install while the game or a build/lift/convert job is running")
        } else {
            None
        }
    }

    /// Stage an install: Installing, with the plan kept for a retry message.
    pub fn begin_update_install(&mut self, plan: crate::updater::UpdatePlan) {
        self.update = UpdateUiState::Installing(plan);
    }

    /// An install finished: RestartReady, with the log line for it.
    pub fn apply_update_install_ok(&mut self, plan: crate::updater::UpdatePlan, bytes: u64) -> String {
        let line = format!("update: {} installed ({} bytes); restart the launcher to use it", plan.version, bytes);
        self.update = UpdateUiState::RestartReady(plan);
        line
    }

    /// An install failed: keep the plan so the banner can offer a retry.
    pub fn apply_update_install_err(&mut self, error: String) -> String {
        let plan = match &self.update {
            UpdateUiState::Installing(plan) => Some(plan.clone()),
            _ => None,
        };
        self.update = match plan {
            Some(plan) => UpdateUiState::InstallFailed { plan, error: error.clone() },
            None => UpdateUiState::Failed(error.clone()),
        };
        format!("update: install failed: {}", error)
    }

    /// A `build.py --check` answer arrived.
    pub fn apply_check(&mut self, badge: CheckBadge) {
        self.check = badge;
        self.stage = if badge == CheckBadge::Unknown && self.can_play {
            SetupStage::ReadyToPlay
        } else {
            badge.stage()
        };
    }

    /// The folder the player picked (or the launcher found).
    pub fn set_game_folder(&mut self, path: impl Into<PathBuf>, from: FolderFrom) {
        self.game_folder = Some(path.into());
        self.folder_from = from;
        if self.stage == SetupStage::NeedDump {
            self.stage = SetupStage::Lift;
            self.check = CheckBadge::NeedsLift;
        }
    }

    pub fn primary_action(&self) -> PrimaryAction {
        if self.stage == SetupStage::NeedDump && self.missing_work {
            return PrimaryAction::ChooseWork;
        }
        if self.convert_offered
            && matches!(self.stage, SetupStage::Lift | SetupStage::BuildRenderer | SetupStage::BuildGame)
            && (self.game_folder.is_some() || self.work_check.is_good())
        {
            // Pending conversion wins over dev build steps when a converter bundle
            // is present and the game is not converted yet (including after a partial run).
            return PrimaryAction::Convert;
        }
        self.stage.action()
    }

    pub fn primary_label(&self) -> &'static str {
        if self.check == CheckBadge::Checking {
            return "Checking...";
        }
        self.primary_action().label()
    }

    /// Pressing a disabled action button is a no-op.
    pub fn primary_enabled(&self) -> bool {
        if self.running || self.check == CheckBadge::Checking {
            return false;
        }
        match &self.progress {
            // A failed run keeps its bar on screen; the button works again.
            Some(p) => p.step == BuildStep::Failed,
            None => true,
        }
    }

    /// The player pressed the big button.
    pub fn on_primary(&mut self) -> Option<ActionRequest> {
        if !self.primary_enabled() {
            self.log.push("window button: disabled, nothing to press");
            return None;
        }
        let req = match self.primary_action() {
            PrimaryAction::Play => ActionRequest::Play,
            PrimaryAction::ChooseFolder => ActionRequest::PickFolder,
            PrimaryAction::ChooseWork => ActionRequest::PickWork,
            PrimaryAction::Lift => ActionRequest::Lift,
            PrimaryAction::BuildRenderer => ActionRequest::Build { step: BuildStep::Scan, older_processor: false },
            PrimaryAction::BuildGame => ActionRequest::Build { step: BuildStep::Scan, older_processor: false },
            PrimaryAction::Rebuild => ActionRequest::Build { step: BuildStep::Scan, older_processor: false },
            PrimaryAction::Convert => ActionRequest::Build { step: BuildStep::Scan, older_processor: false },
            PrimaryAction::ConvertOlder => ActionRequest::Build { step: BuildStep::Scan, older_processor: true },
        };
        self.log.push(format!("window button: {}", self.primary_label()));
        Some(req)
    }

    /// Updates the staged online mode (`AG_ONLINE`).
    pub fn choose_way(&mut self, way: Way) -> bool {
        let ok = match way {
            Way::None => true,
            Way::Standin => self.standin.enabled(),
            Way::Package => self.package.enabled(),
        };
        if !ok {
            self.log.push(format!("window online: {} cannot be chosen", way.as_str()));
            return false;
        }
        self.way = way;
        self.log.push(format!("online way chosen: {}", way.as_str()));
        true
    }

    /// Updates the Bot Match switch (`user/beta/botmatch.txt`).
    pub fn set_bot_match(&mut self, on: bool) -> bool {
        self.bot_match = on;
        self.log.push(format!("Bot Match switched {}", if on { "on" } else { "off" }));
        true
    }

    pub fn start_progress(&mut self, total: u64) {
        self.progress = Some(Progress::new(total));
        self.running = true;
        self.game_running = false;
        self.cancelling = false;
        self.notice.clear();
        self.notice_path = None;
        self.log.push(format!("starting: {} files to build", total));
    }

    /// Prepare shaders is offered only once the game is built and nothing is running.
    pub fn can_prepare_shaders(&self) -> bool {
        self.check == CheckBadge::Ready && self.can_play && !self.running && !self.game_running
    }

    /// A tuning job ended: what it did, or why not, stays under the button.
    pub fn finish_tuning(&mut self, ok: bool, detail: &str) {
        self.running = false;
        self.game_running = false;
        self.cancelling = false;
        self.notice_path = None;
        if ok {
            self.progress = None;
        } else if let Some(p) = self.progress.as_mut() {
            p.step = BuildStep::Failed;
            p.detail = detail.to_string();
        }
        self.notice = format!("Tuning: {detail}");
        self.log.push(self.notice.clone());
    }

    /// The preparation is worth pointing at: possible, and not done for this game, renderer and settings.
    pub fn preload_offered(&self) -> bool {
        self.can_prepare_shaders() && self.preload != crate::prepare::Preload::Ready
    }

    /// The words after a conversion: the game can start, and the shaders can be prepared before it does.
    pub fn conversion_notice(&self) -> &'static str {
        if self.preload == crate::prepare::Preload::Ready {
            "Conversion complete"
        } else {
            "Conversion complete. Prepare shaders now for play without stutter (it takes a while, once), or press Play to skip it."
        }
    }

    /// `--prepare-shaders` went on to its next part.
    pub fn shader_stage(&mut self, label: String) {
        if let Some(p) = self.progress.as_mut().filter(|p| p.step == BuildStep::Shaders) {
            *p = Progress { step: BuildStep::Shaders, detail: label, elapsed: p.elapsed, weighted_eta: Some(None), ..Progress::new(1000) };
        }
    }

    pub fn start_shaders(&mut self) {
        self.progress = Some(Progress { step: BuildStep::Shaders, ..Progress::new(1000) });
        self.running = true;
        self.game_running = false;
        self.cancelling = false;
        self.notice.clear();
        self.notice_path = None;
        self.log.push("window: Prepare shaders".to_string());
    }

    /// A `--prepare-shaders` run ended: clear the bar on success, keep the error on failure.
    pub fn finish_shaders(&mut self, ok: bool, detail: &str) {
        self.running = false;
        self.game_running = false;
        self.cancelling = false;
        self.notice_path = None;
        if ok {
            self.progress = None;
            self.notice = "Shaders prepared".to_string();
        } else {
            if let Some(p) = self.progress.as_mut() {
                p.step = BuildStep::Failed;
                p.detail = detail.to_string();
            }
            self.notice = if detail.is_empty() {
                "Prepare shaders failed".to_string()
            } else {
                format!("Prepare shaders: {detail}")
            };
        }
        self.log.push(self.notice.clone());
    }

    pub fn can_cancel(&self) -> bool {
        self.running && self.progress.is_some()
    }

    pub fn cancel_label(&self) -> &'static str {
        if self.cancelling { "Cancelling..." } else { "Cancel" }
    }

    pub fn can_stop_game(&self) -> bool {
        self.running && self.game_running
    }

    pub fn stop_label(&self) -> &'static str {
        if self.cancelling { "Stopping..." } else { "Stop" }
    }

    /// Danger button alongside the disabled primary CTA while a build or game runs.
    pub fn secondary_stop(&self) -> Option<(&'static str, &'static str, ActionRequest)> {
        if self.can_cancel() {
            Some(("cancel-job", self.cancel_label(), ActionRequest::Cancel))
        } else if self.can_stop_game() {
            Some(("stop-game", self.stop_label(), ActionRequest::StopGame))
        } else {
            None
        }
    }

    pub fn begin_cancel(&mut self) -> bool {
        if !self.can_cancel() || self.cancelling {
            return false;
        }
        self.cancelling = true;
        self.log.push("window: cancelling active job");
        true
    }

    pub fn begin_stop_game(&mut self) -> bool {
        if !self.can_stop_game() || self.cancelling {
            return false;
        }
        self.cancelling = true;
        self.log.push("window: stopping running game");
        true
    }

    pub fn cancel_finished(&mut self, heading: &str) {
        self.running = false;
        self.game_running = false;
        self.cancelling = false;
        self.progress = None;
        let msg = format!("{heading} cancelled.");
        self.log.push(&msg);
        self.notice = msg;
        self.notice_path = None;
    }

    /// A backend progress report: only log when step/done/total changes, not every elapsed tick.
    pub fn report_with(
        &mut self,
        step: BuildStep,
        done: u64,
        total: u64,
        percent: Option<u8>,
        eta_seconds: Option<f64>,
        elapsed: Duration,
    ) {
        let changed = self
            .progress
            .as_ref()
            .is_none_or(|p| (p.step, p.done, p.total) != (step, done, total));
        let p = self.progress.get_or_insert_with(|| Progress::new(total));
        p.step = step;
        p.done = done;
        p.total = total;
        p.weighted_percent = percent;
        p.weighted_eta = percent.map(|_| {
            eta_seconds
                .filter(|s| s.is_finite() && *s >= 0.0)
                .map(|s| Duration::from_secs(s.round() as u64))
        });
        p.elapsed = elapsed;
        if changed {
            let line = p.line();
            self.log.push(line);
        }
    }

    /// Compatibility helper used by tests: unweighted progress math.
    pub fn report(&mut self, step: BuildStep, done: u64, total: u64, elapsed: Duration) {
        self.report_with(step, done, total, None, None, elapsed);
    }

    /// The build ended: the flow moves on, or the failure stays on screen.
    pub fn finish(&mut self, ok: bool, heading: &str, detail: &str) {
        self.running = false;
        self.game_running = false;
        self.cancelling = false;
        if let Some(p) = self.progress.as_mut() {
            p.step = if ok { BuildStep::Done } else { BuildStep::Failed };
            p.detail = detail.to_string();
        }
        self.log.push(format!("{}{}", heading, if detail.is_empty() { String::new() } else { format!(": {detail}") }));
        self.notice = format!("{heading}{}", if detail.is_empty() { String::new() } else { format!("\n\n{detail}") });
        self.notice_path = None;
        if ok {
            self.progress = None;
            self.stage = match self.stage {
                SetupStage::Lift => SetupStage::BuildRenderer,
                SetupStage::BuildRenderer => SetupStage::BuildGame,
                SetupStage::BuildGame | SetupStage::RebuildNeeded => SetupStage::ReadyToPlay,
                other => other,
            };
            self.check = match self.stage {
                SetupStage::BuildRenderer => CheckBadge::NeedsRenderer,
                SetupStage::BuildGame => CheckBadge::NeedsGame,
                SetupStage::ReadyToPlay => CheckBadge::Ready,
                SetupStage::Lift => CheckBadge::NeedsLift,
                SetupStage::NeedDump => CheckBadge::NeedsDump,
                SetupStage::RebuildNeeded => CheckBadge::NeedsRebuild,
            };
        } else {
            self.check = CheckBadge::Unknown;
        }
    }

    pub fn set_running(&mut self, running: bool) {
        self.running = running;
        self.game_running = running;
        if running {
            self.notice.clear();
            self.notice_path = None;
        }
        self.cancelling = false;
        self.log.push(format!("game: {}", if running { "running" } else { "ended" }));
    }

    /// Formats the status summary for the active online mode.
    pub fn online_line(&self) -> String {
        match self.way {
            Way::Standin => "Online: offline, with the local stub this PC runs.".to_string(),
            Way::Package => "Online: signing in with your online package.".to_string(),
            Way::None => {
                if !self.standin.available && !self.package.available && self.standin.note.is_empty() {
                    "Online: no package selected (optional). The game signs in before the hub; choose an online \
                     package to sign in with one."
                        .to_string()
                } else {
                    String::new()
                }
            }
        }
    }

    /// The status box's lines, top to bottom.
    pub fn status_lines(&self) -> Vec<String> {
        let mut out = Vec::new();
        if let Some(p) = &self.progress {
            out.push(p.line());
        }
        out.push(format!("{} - {}", self.check.text(), self.stage.label()));
        match (&self.game_folder, self.folder_from) {
            (Some(p), FolderFrom::Chosen) => out.push(format!("Game: {} (chosen)", p.display())),
            (Some(p), _) => out.push(format!("Game: {}", p.display())),
            (None, _) => out.push("Game: not found yet".to_string()),
        }
        let online = self.online_line();
        if !online.is_empty() {
            out.push(online);
        }
        if !self.standin.note.is_empty() {
            out.push(self.standin.note.clone());
        }
        if self.package.available && !self.package.note.is_empty() {
            out.push(format!("Online package: {}", self.package.note));
        }
        if !self.notice.is_empty() {
            out.push(self.notice.clone());
        }
        out
    }
}

// ---------------------------------------------------------------------------
// Controller check

/// What the controller check shows right now: the game's own reading.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct PadSnapshot {
    /// The XInput slots that answered, in order.
    pub xinput: Vec<u8>,
    /// The controllers SDL opened, by name.
    pub sdl_pads: Vec<String>,
    /// SDL's own line ("SDL: 1 controller(s) (DualSense)", "SDL: not started").
    pub sdl: String,
    /// The controls held down now, by name.
    pub buttons: Vec<String>,
    /// Left stick x, y in -1.0..1.0.
    pub left: (f32, f32),
    /// Camera stick x, y in -1.0..1.0.
    pub right: (f32, f32),
}

impl PadSnapshot {
    /// Formats normalized stick axes as `"+0.42"`.
    pub fn axis(v: f32) -> String {
        format!("{v:+.2}")
    }

    pub fn sticks(&self) -> String {
        format!(
            "Left stick: {} {}     Camera stick: {} {}",
            PadSnapshot::axis(self.left.0),
            PadSnapshot::axis(self.left.1),
            PadSnapshot::axis(self.right.0),
            PadSnapshot::axis(self.right.1)
        )
    }

    pub fn buttons_line(&self) -> String {
        if self.buttons.is_empty() {
            "Pressed now: (nothing)".to_string()
        } else {
            format!("Pressed now: {}", self.buttons.join(", "))
        }
    }

    /// "XInput 0" for each slot, then SDL's controllers by name.
    pub fn pad_names(&self) -> Vec<String> {
        let mut out: Vec<String> = self.xinput.iter().map(|n| format!("XInput {n}")).collect();
        out.extend(self.sdl_pads.iter().cloned());
        out
    }

    pub fn found(&self) -> bool {
        !self.xinput.is_empty() || !self.sdl_pads.is_empty()
    }

    pub fn summary(&self) -> String {
        let xi = if self.xinput.is_empty() {
            "XInput: none".to_string()
        } else {
            format!(
                "XInput {} connected",
                self.xinput.iter().map(|n| n.to_string()).collect::<Vec<_>>().join(", ")
            )
        };
        if self.found() {
            format!("{xi}, {}", self.sdl)
        } else {
            format!("No controller found ({xi}, {}).", self.sdl)
        }
    }
}

/// The controller-check window's state (its live text, the last presses, the log lines).
#[derive(Clone, Debug)]
pub struct PadCheckModel {
    pub started: bool,
    pub snapshot: PadSnapshot,
    presses: VecDeque<String>,
    press_count: u64,
    moved: BTreeSet<String>,
    logged: u64,
}

impl Default for PadCheckModel {
    fn default() -> Self {
        PadCheckModel {
            started: false,
            snapshot: PadSnapshot::default(),
            presses: VecDeque::new(),
            press_count: 0,
            moved: BTreeSet::new(),
            logged: 0,
        }
    }
}

impl PadCheckModel {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn start(&mut self) {
        self.started = true;
    }

    /// The newest three presses, newest first.
    pub fn last_presses(&self) -> impl Iterator<Item = &String> {
        self.presses.iter()
    }

    pub fn press_count(&self) -> u64 {
        self.press_count
    }

    /// A poll: the new reading, and the log lines the change produced.
    pub fn tick(&mut self, snap: PadSnapshot) -> Vec<String> {
        let mut lines = Vec::new();
        if !self.started {
            return lines;
        }
        let before = self.snapshot.pad_names();
        let after = snap.pad_names();
        for p in &after {
            if !before.contains(p) {
                lines.push(format!("pad check: {p} connected"));
            }
        }
        for p in &before {
            if !after.contains(p) {
                lines.push(format!("pad check: {p} disconnected"));
            }
        }
        let fresh: Vec<String> = snap
            .buttons
            .iter()
            .filter(|b| !self.snapshot.buttons.contains(b))
            .cloned()
            .collect();
        for b in fresh {
            self.note_press(&b, &mut lines);
        }
        for (name, was, now) in [
            ("left stick", self.snapshot.left, snap.left),
            ("camera stick", self.snapshot.right, snap.right),
        ] {
            let moved_before = was.0.abs() + was.1.abs() > 0.02;
            let moves_now = now.0.abs() + now.1.abs() > 0.02;
            if moves_now && !moved_before && self.moved.insert(name.to_string()) {
                lines.push(format!("pad check: {name} moved"));
            }
        }
        self.snapshot = snap;
        lines
    }

    fn note_press(&mut self, what: &str, lines: &mut Vec<String>) {
        self.press_count += 1;
        self.presses.push_front(what.to_string());
        while self.presses.len() > 3 {
            self.presses.pop_back();
        }
        if self.logged < 40 {
            lines.push(format!("pad check: press {what}"));
        } else if self.logged == 40 {
            lines.push("pad check: (more presses not logged)".to_string());
        }
        self.logged += 1;
    }

    /// The top text: what the game reads, right now.
    pub fn live_text(&self) -> String {
        let mut s = if self.started { self.snapshot.summary() } else { "Looking for controllers...".to_string() };
        s.push_str(
            "\nPress buttons and move the sticks: below is what the game would read. A controller plugged in or switched on \
             now shows within a second or two.",
        );
        s.push_str("\n\n");
        s.push_str(&self.snapshot.buttons_line());
        s.push('\n');
        s.push_str(&self.snapshot.sticks());
        s.push_str("\nLast presses:");
        if self.presses.is_empty() {
            s.push_str(" (none yet)");
        } else {
            s.push(' ');
            s.push_str(&self.presses.iter().cloned().collect::<Vec<_>>().join(";  "));
        }
        s
    }

    /// The second text: where the binds come from.
    pub fn head_text(&self, from_file: bool) -> String {
        format!(
            "The controls (keys | controller), {}. The keys count while this window is in front, as they do while the game's is.",
            if from_file { "yours from afterglow_options.ini" } else { "the defaults" }
        )
    }

    /// The footer: movement and camera keys.
    pub fn foot_text(&self) -> String {
        "Move: the arrow keys.  Camera: the camera keys.  Mouse buttons count in the game after a click in its window. The \
         game's Insert menu (Controls page) changes all of these."
            .to_string()
    }
}

// ---------------------------------------------------------------------------
// The options editor (the game's Insert/F1 menu, gpu/vk/vk_menu.cpp)

/// The log drawer under the Play & Setup cards: closed at a start, opened by the
/// player's toggle or by a run that failed. A failure opens it once, so a player
/// who closes it again keeps it closed.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct LogPanel {
    /// The log's box is on screen.
    pub expanded: bool,
    /// This run's failure was already shown.
    failure_shown: bool,
}

impl LogPanel {
    pub fn new() -> Self {
        Self::default()
    }

    /// The player pressed the toggle: the drawer follows, and keeps it.
    pub fn toggle(&mut self) -> bool {
        self.expanded = !self.expanded;
        self.expanded
    }

    /// A run started: its failure, if it has one, is a new one.
    pub fn run_started(&mut self) {
        self.failure_shown = false;
    }

    /// A failure arrived. True when the drawer should be opened for it.
    pub fn failed(&mut self) -> bool {
        if self.failure_shown {
            return false;
        }
        self.failure_shown = true;
        self.expanded = true;
        true
    }
}

/// The menu's tabs (`MenuTab` in vk_menu.cpp), then the launcher's own two.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum OptionsTab {
    Graphics,
    Gameplay,
    Controls,
    /// The Duskbluds multiplayer, Bot Match, and the other ways online.
    Online,
    /// The start's environment switches (`launcher_env.txt`).
    Advanced,
}

impl OptionsTab {
    pub const ALL: [OptionsTab; 5] = [
        OptionsTab::Graphics,
        OptionsTab::Gameplay,
        OptionsTab::Controls,
        OptionsTab::Online,
        OptionsTab::Advanced,
    ];

    pub fn title(self) -> &'static str {
        match self {
            OptionsTab::Graphics => "Graphics",
            OptionsTab::Gameplay => "Gameplay",
            OptionsTab::Controls => "Controls",
            OptionsTab::Online => "Online",
            OptionsTab::Advanced => "Advanced",
        }
    }

    pub fn index(self) -> usize {
        match self {
            OptionsTab::Graphics => 0,
            OptionsTab::Gameplay => 1,
            OptionsTab::Controls => 2,
            OptionsTab::Online => 3,
            OptionsTab::Advanced => 4,
        }
    }
}

/// How a row's value is shown and edited.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RowKind {
    /// A list of names, indexed by `value - lo`.
    Choice(&'static [&'static str]),
    /// "50%".
    Percent,
    /// The mouse's sensitivity as the game shows it: "1.00".
    Scale,
    /// FPS limit in Hz: 0 = Off, else 10..=500 (presets + custom typing).
    Fps,
    /// "Auto" or "1: Device 0" (the GPU list is the card's own).
    Gpu,
    /// The display's own modes ("Default" until the backend lists them).
    Display,
    /// The row that opens the Controls page (vk_menu.cpp's `Controls` row).
    Page,
}

/// One row of the Insert menu.
#[derive(Clone, Copy, Debug)]
pub struct OptionsRow {
    pub tab: OptionsTab,
    pub name: &'static str,
    /// The ini key (vk_menu.h's field names).
    pub key: &'static str,
    pub kind: RowKind,
    pub lo: i32,
    pub hi: i32,
    pub step: i32,
    pub help: &'static str,
    /// The row it cannot act without: 0 draws it dimmed (`row_off`).
    pub needs: Option<&'static str>,
    pub default: i32,
}

const ONOFF: &[&str] = &["Off", "On"];
const SPEED: &[&str] = &["Per frame", "Real time"];
const PRESET: &[&str] = &["Custom", "Minimum (4GB)", "Low (6GB)", "Balanced (8GB)", "High (12GB)", "Ultra (16GB+)"];
const WINDOW_MODE: &[&str] = &["Windowed", "Borderless fullscreen", "Exclusive fullscreen"];
const WINDOW_SIZE: &[&str] = &["1280x720 default", "1920x1080", "2560x1440", "3840x2160"];
const DISPLAY_BACKEND: &[&str] = &["Auto", "Wayland", "X11"];
const FRAMEGEN: &[&str] = &["Off", "", "2x", "3x", "4x", "5x", "6x", "7x", "8x"];
const PRESENT_MODE: &[&str] = &["Auto (mailbox)", "VSync (FIFO)", "Uncapped (immediate)"];
const UPSCALE: &[&str] = &["Off", "Catmull-Rom", "Lanczos"];
const HANDHELD: &[&str] = &["Off (restart)", "On (restart)"];
const ULTRAWIDE: &[&str] = &["Auto", "Off (16:9, restart)", "Wide UI (restart)", "16:9 UI (restart)"];
const ROBUST: &[&str] = &["Auto", "Off", "On"];
const MOUSECAM: &[&str] = &["As the stick", "Native"];
const PAD_TYPE: &[&str] = &["Auto", "Xbox / PC", "PlayStation", "Switch"];

/// Whether a row is shown on this platform: the display backend selector is Linux-only.
pub fn row_available(row: &OptionsRow) -> bool {
    row.key != "display_backend" || cfg!(target_os = "linux")
}

/// The rows the editor draws as an Off/On switch: the menu's own booleans (only `ONOFF`).
pub fn is_switch(row: &OptionsRow) -> bool {
    matches!(row.kind, RowKind::Choice(names) if names.len() == 2 && names[0] == "Off" && names[1] == "On")
}

/// The rows the editor draws as a dropdown: every list, the GPU list and the display list.
pub fn is_dropdown(row: &OptionsRow) -> bool {
    !is_switch(row) && !matches!(row.kind, RowKind::Page | RowKind::Percent | RowKind::Scale)
}

/// Every row of the Insert menu, in the menu's own order (vk_menu.cpp's `rows[]`).
pub const OPTIONS_ROWS: [OptionsRow; 32] = [
    // Graphics
    OptionsRow { tab: OptionsTab::Graphics, name: "Quality preset", key: "quality_preset", kind: RowKind::Choice(PRESET), lo: 0, hi: 5, step: 1, help: "Sets upscaling, sharpness, frame generation, frame pacing, game speed and the VRAM budget, for your GPU tier.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Window mode", key: "window_mode", kind: RowKind::Choice(WINDOW_MODE), lo: 0, hi: 2, step: 1, help: "Windowed runs in a movable window. Borderless fills the monitor without borders. Exclusive allows mode changes.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Window size", key: "window_size", kind: RowKind::Choice(WINDOW_SIZE), lo: 0, hi: 3, step: 1, help: "The size of the game's window in windowed mode. Applies after a restart.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Display backend", key: "display_backend", kind: RowKind::Choice(DISPLAY_BACKEND), lo: 0, hi: 2, step: 1, help: "Which display system the game uses on Linux. Auto follows the desktop; Wayland forces Wayland; X11 forces X11 (runs through XWayland under Wayland). Applies after a restart.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "GPU device", key: "gpu_device", kind: RowKind::Gpu, lo: 0, hi: 8, step: 1, help: "Selects which graphics card Vulkan uses. Auto picks the best dedicated GPU. Applies after restart.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Frame generation", key: "frame_generation", kind: RowKind::Choice(FRAMEGEN), lo: 0, hi: 8, step: 1, help: "Makes extra frames between the game's own (2x up to 8x), for smoother motion. Adds a little input delay, and fast motion or camera cuts can show artifacts.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Frame pacing", key: "frame_pacing", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "Shows each frame at an even interval instead of as soon as it is ready. Less stutter, at up to one frame of delay.", needs: Some("Frame generation"), default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Present mode", key: "present_mode", kind: RowKind::Choice(PRESENT_MODE), lo: 0, hi: 2, step: 1, help: "Auto picks mailbox when available. VSync waits for the display. Uncapped presents frames immediately.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "FPS limit", key: "fps_limit", kind: RowKind::Fps, lo: 0, hi: 500, step: 1, help: "The frame rate the game is paced at. Off leaves it uncapped; pick a preset or type any rate.", needs: None, default: 60 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Resolution", key: "display_mode", kind: RowKind::Display, lo: 0, hi: 63, step: 1, help: "The display mode the game runs in, from the display's own list. Applies after a restart.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Reverb", key: "reverb", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "The audio's reverb. Off leaves the dry signal only, for headphones or a quiet room. Applies at once.", needs: None, default: 1 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Render scale", key: "render_pct", kind: RowKind::Percent, lo: 25, hi: 100, step: 5, help: "The internal resolution the game renders at, as a percentage of the game's own size. Applies at once.", needs: None, default: 100 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Upscaling", key: "upscaling", kind: RowKind::Choice(UPSCALE), lo: 0, hi: 2, step: 1, help: "The filter that scales the picture to your window. Off is the plain copy. Catmull-Rom is sharper, Lanczos sharper still.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Sharpness", key: "sharpness", kind: RowKind::Percent, lo: 0, hi: 100, step: 10, help: "Sharpens the picture as it goes to the window, with or without an upscaling filter. Too much shows halos around edges.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Handheld profile", key: "handheld_profile", kind: RowKind::Choice(HANDHELD), lo: 0, hi: 1, step: 1, help: "Runs the game as if the console were undocked: lower resolutions, lighter on the GPU. Applies after a restart.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Ultrawide", key: "ultrawide", kind: RowKind::Choice(ULTRAWIDE), lo: -1, hi: 2, step: 1, help: "Widens the camera to fill a screen wider than 16:9. Wide UI runs the in-game HUD on the wide canvas; 16:9 UI keeps the HUD and menus in a centred 16:9 band. Auto follows the monitor. Applies after a restart.", needs: None, default: -1 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Robust buffers", key: "robust_buffers", kind: RowKind::Choice(ROBUST), lo: 0, hi: 2, step: 1, help: "Bounds-checked buffer reads: a read past a buffer's end is dropped instead of stopping the GPU. Auto is on, on every card; Off can be faster on some NVIDIA cards. Applies after restart.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Vignette", key: "fx_vignette", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "The darkened corners of the picture. Off removes them. Applies after a restart.", needs: None, default: 1 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Chromatic aberration", key: "fx_ca", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "The colour fringing along the edges of the picture. Off removes it. Applies after a restart.", needs: None, default: 1 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Depth of field", key: "fx_dof", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "The blur of what is far from where the camera looks. Off keeps the whole picture sharp. Applies after a restart.", needs: None, default: 1 },
    OptionsRow { tab: OptionsTab::Graphics, name: "Motion blur", key: "fx_motion_blur", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "The blur that trails fast motion, as in a pan. Off keeps fast motion sharp. Applies after a restart.", needs: None, default: 1 },
    // Gameplay
    OptionsRow { tab: OptionsTab::Gameplay, name: "FPS counter", key: "fps_counter", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "Shows frames per second in the top right corner. With frame generation on, it also shows the game's own rate.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Gameplay, name: "Game speed", key: "game_speed", kind: RowKind::Choice(SPEED), lo: 0, hi: 1, step: 1, help: "Per frame: the game slows down whenever it runs below 60 fps. Real time: it keeps normal speed down to 15 fps by taking longer steps.", needs: None, default: 1 },
    // Controls
    OptionsRow { tab: OptionsTab::Controls, name: "Controller in background", key: "controller_in_background", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "On: the controller keeps playing the game while another window has the focus, for streaming or playing beside other apps. The keyboard and mouse still need the game's window.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Controls, name: "Mouse camera", key: "mouse_camera", kind: RowKind::Choice(MOUSECAM), lo: 0, hi: 1, step: 1, help: "Native: the captured mouse turns the camera itself, one to one, as in a PC game. As the stick: the mouse stands in for the right stick, with its curve and top speed.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Controls, name: "Mouse sensitivity", key: "mouse_sensitivity", kind: RowKind::Scale, lo: 10, hi: 500, step: 10, help: "How far the camera turns for a given mouse movement, for either Mouse camera. At 1.00 native look turns a tenth of a degree a count. The - and = keys change it in the game too.", needs: None, default: 100 },
    OptionsRow { tab: OptionsTab::Controls, name: "Invert mouse vertical", key: "invert_mouse_vertical", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "Swaps up and down for the mouse: moving it forward tilts the camera down.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Controls, name: "Invert camera X", key: "invert_camera_x", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "Inverts horizontal look (left/right) on the right analog stick.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Controls, name: "Invert camera Y", key: "invert_camera_y", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "Inverts vertical look (up/down) on the right analog stick.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Controls, name: "A/B swap in menus", key: "menu_ab_swap", kind: RowKind::Choice(ONOFF), lo: 0, hi: 1, step: 1, help: "Swaps Confirm (A) and Cancel (B) in menus only. X, Y, and all gameplay buttons stay in Switch positions, and button prompts switch to Xbox style (with Switch selected, -/+ stay Switch). Off uses Nintendo positions everywhere. Use the game's own settings to remap buttons. Applies after a restart.", needs: None, default: 1 },
    OptionsRow { tab: OptionsTab::Controls, name: "Controller type", key: "controller_type", kind: RowKind::Choice(PAD_TYPE), lo: 0, hi: 3, step: 1, help: "Which pad the button hints are drawn for. Auto follows the controller: an Xbox pad's letters, a PlayStation's shapes, a Switch's letters where that pad puts them. Pick a family by hand to see another pad's marks.", needs: None, default: 0 },
    OptionsRow { tab: OptionsTab::Controls, name: "Controls", key: "", kind: RowKind::Page, lo: 0, hi: 0, step: 1, help: "Opens the Controls page.", needs: None, default: 0 },
];

/// One switch of the Options editor's Advanced tab: an environment variable a
/// start passes on through `launcher_env.txt`.
#[derive(Clone, Copy, Debug)]
pub struct AdvKnob {
    /// `launcher_env.txt`'s name.
    pub key: &'static str,
    /// What the row reads.
    pub name: &'static str,
    /// The value that turns it on; leaving the line out turns it off (or on
    /// when `default_on` is set).
    pub on_value: &'static str,
    pub help: &'static str,
    /// Drawn under the Experimental heading, with the note that says what that means.
    pub experimental: bool,
    /// On unless `launcher_env.txt` sets `KEY=0`; the other switches need
    /// their `on_value` line to turn on.
    pub default_on: bool,
}

/// The Advanced tab's switches: the optional preferences first, then the ones
/// that change how the game runs under the hood. Off by default unless
/// `default_on` says otherwise.
impl AdvKnob {
    /// Whether a saved `launcher_env.txt` value activates this switch.
    pub fn is_active(&self, raw: &str) -> bool {
        let v = raw.trim();
        if self.default_on && v.is_empty() {
            return true;
        }
        match self.key {
            "RX_VK_MIRROR" => v == "2",
            "HOS_FIX_A62" => v == "5",
            "HOS_PHASE_LOD" => v == "86",
            "HOS_PHASE_SOUND" => matches!(v, "82" | "89"),
            "HOS_GX_WORKERS" | "HOS_HAVOK_WORKERS" => matches!(v.parse::<i32>(), Ok(6..=8)),
            "HOS_RENDER_MAX_H" => v.parse::<i32>().is_ok_and(|n| n > 1080 && n <= 2160),
            "RX_VK_PARALLEL_BUFFERS" => matches!(v.parse::<i32>(), Ok(2..=8)),
            "HOS_FAST_MEMOPS" | "HOS_FAST_TOWLOWER" => v == "1",
            "RX_VK_TEX_WARM" | "RX_VK_TEX_PREDECODE" => v.parse::<i32>().is_ok_and(|n| n > 0),
            _ => !v.is_empty() && v != "0",
        }
    }

    /// Whether a saved `launcher_env.txt` value (or `afterglow_options.ini`'s
    /// `render_height` when `HOS_RENDER_MAX_H` is unset, matching
    /// `host/hos_render_pct.c:hos_render_max_h()`) activates this switch.
    pub fn is_active_with_ini(&self, raw: &str, ini_render_height: Option<i32>) -> bool {
        if self.key == "HOS_RENDER_MAX_H" && raw.trim().is_empty() {
            return self.default_on || ini_render_height.is_some_and(|h| h > 1080 && h <= 2160);
        }
        self.is_active(raw)
    }

    /// Whether the Advanced tab shows this switch here (the console pair is Windows only).
    pub fn visible(&self) -> bool {
        cfg!(windows) || !matches!(self.key, "AG_LAUNCHER_CONSOLE" | "AG_GAME_CONSOLE")
    }
}

pub static ADV_KNOBS: [AdvKnob; 69] = [
    AdvKnob { key: crate::fast::KEY, name: "Fast mode", on_value: "1", experimental: false, default_on: true, help: "Turns on the speed settings that were tested together, for a higher frame rate (on by default in this GitHub preview release; off writes AG_FAST=0). A setting you change yourself keeps your value. Made for processors with 12 or more threads. Applies at the next start." },
    AdvKnob { key: "HOS_RENDER_MAX_H", name: "Live 1080p / 1440p / 4K resolution", on_value: "2160", experimental: false, default_on: true, help: "Enables live in-game switching between 1080p, 1440p, and 4K in the Graphics menu without restarting (on by default in this GitHub preview release; off writes HOS_RENDER_MAX_H=0; allocates up to 4K targets at boot with +2 GB demand-committed GPU arena)." },
    AdvKnob { key: "RX_VK_PRECOMPILE", name: "Precompile shaders", on_value: "1", experimental: false, default_on: false, help: "Builds the noted shader programs and pipelines before the game starts, trading roughly a second at boot to avoid first-run stalls." },
    AdvKnob { key: crate::prepare::SKIP_WARM_KEY, name: "Prepare shaders without the GPU driver", on_value: "1", experimental: false, default_on: false, help: "Prepare shaders stops after the translation, which takes a minute instead of several. The GPU driver then compiles each shader when it is first drawn, which can stutter. Turn it on if the driver crashes during the preparation." },
    AdvKnob { key: "AG_CLOSE_ON_PLAY", name: "Close launcher after game launch", on_value: "1", experimental: false, default_on: false, help: "Closes this window once Play starts the game." },
    AdvKnob { key: "AG_LAUNCHER_CONSOLE", name: "Show launcher console", on_value: "1", experimental: false, default_on: false, help: "Opens a console window with the launcher's own messages at start (Windows only)." },
    AdvKnob { key: "AG_GAME_CONSOLE", name: "Show game console", on_value: "1", experimental: false, default_on: false, help: "Passes --console to the game so its log window opens (Windows only)." },
    AdvKnob { key: "AG_START_DIRECT", name: "Start the game directly", on_value: "1", experimental: false, default_on: false, help: "Double-clicking Afterglow starts the game without opening this window when no update or conversion is pending." },
    AdvKnob { key: "RX_VK_ASYNC", name: "Async replay thread", on_value: "1", experimental: true, default_on: false, help: "Runs Vulkan command replay on a background thread; required by async queue and no-catchup knobs. May flash rare double-buffer frames." },
    AdvKnob { key: "RX_VK_UNITS", name: "Pre-translate command units", on_value: "1", experimental: true, default_on: false, help: "Translates NVN command buffers at EndRecording on game threads instead of serially at submit replay." },
    AdvKnob { key: "RX_VK_UNITS_SPANS", name: "Unit mapped memory span cache", on_value: "1", experimental: true, default_on: false, help: "Caches contiguous guest-to-host memory spans per translated unit (with RX_VK_UNITS=1)." },
    AdvKnob { key: "RX_VK_UNIT_SPAN_MRU", name: "Unit span MRU cache", on_value: "1", experimental: true, default_on: false, help: "Keeps a 4-slot MRU cache ahead of the unit span table (requires RX_VK_UNITS=1 and RX_VK_UNITS_SPANS=1)." },
    AdvKnob { key: "RX_VK_UNITS_FLAT", name: "Unit in-place descriptor fills", on_value: "1", experimental: true, default_on: false, help: "Builds unit descriptor writes directly in place without an intermediate copy (with RX_VK_UNITS=1)." },
    AdvKnob { key: "RX_VK_UNITS_LEAN", name: "Unit lean state tracking", on_value: "1", experimental: true, default_on: false, help: "Tracks only the state fields each unit operation actually reads (with RX_VK_UNITS=1)." },
    AdvKnob { key: "RX_VK_UNITS_LOCKS", name: "Unit lock-free slot versions", on_value: "1", experimental: true, default_on: false, help: "Checks texture and sampler slot versions atomically during unit translation (with RX_VK_UNITS=1)." },
    AdvKnob { key: "RX_VK_UNITS_VIEWS", name: "Unit view lookup cache", on_value: "1", experimental: true, default_on: false, help: "Caches resolved slot and image-view lookups per translated unit (with RX_VK_UNITS=1)." },
    AdvKnob { key: "RX_VK_UNITS_REJOIN", name: "Unit replay rejoin window", on_value: "1", experimental: true, default_on: false, help: "Pauses lagging async replay briefly between command buffers so waiting unit translations finish (with RX_VK_UNITS=1 and RX_VK_ASYNC=1)." },
    AdvKnob { key: "RX_VK_UNITS_HAND_LATER", name: "Defer unit wait until replay", on_value: "1", experimental: true, default_on: false, help: "Skips waiting on in-flight unit translations at submit and waits on the replay thread instead (with RX_VK_UNITS=1 and RX_VK_ASYNC=1)." },
    AdvKnob { key: "RX_VK_COLLECT_LOCK", name: "Lock capture vs replay sweeps", on_value: "1", experimental: true, default_on: false, help: "Serializes capture range scans with async replay write-mark sweeps (with RX_VK_ASYNC=1) to prevent one-frame glitches." },
    AdvKnob { key: "RX_VK_PARALLEL_BUFFERS", name: "Parallel command buffer recording", on_value: "4", experimental: true, default_on: false, help: "Records whole command buffers across 4 worker threads (accepts 2-8; 0 or 1 leaves it off)." },
    AdvKnob { key: "HOS_DRAW_THREAD", name: "Draw thread overlap", on_value: "1", experimental: true, default_on: false, help: "Runs timeline draw tasks (SfxUpdate and draw queues) on a separate thread for frame overlap. May trigger frame-order bugs." },
    AdvKnob { key: "RX_VK_MIRROR_TABLE", name: "Page-table VRAM mirror redirection", on_value: "1", experimental: true, default_on: true, help: "Points the shader page table directly at mirrored VRAM pools instead of guest RAM." },
    AdvKnob { key: "RX_VK_MIRROR", name: "Read-only draw-input mirrors", on_value: "2", experimental: true, default_on: false, help: "Mirrors only read-only draw inputs (vertex, index, uniform, indirect) instead of full buffer pools (=2)." },
    AdvKnob { key: "RX_DEFERRED_SKIP", name: "Skip empty deferred-bind walks", on_value: "1", experimental: true, default_on: true, help: "Skips deferred handle resolution at submit for command buffers that bound no deferred array." },
    AdvKnob { key: "RX_VK_DESC_MEMO_REUSE", name: "Reuse identical descriptor writes", on_value: "1", experimental: true, default_on: false, help: "Reuses built descriptor writes when a recording repeats the same signature." },
    AdvKnob { key: "RX_VK_DESC_MEMO_SPLIT", name: "Split descriptor reuse across UBOs", on_value: "1", experimental: true, default_on: false, help: "Keys descriptor reuse without uniform buffer ranges so draws hit across buffer offsets (implies descriptor memo)." },
    AdvKnob { key: "RX_VK_VIEW_FLAT", name: "Flat image-view lookup cache", on_value: "1", experimental: true, default_on: true, help: "Uses a 4096-slot thread-local table for fast Vulkan image-view hits." },
    AdvKnob { key: "RX_VK_BARRIER_FASTPATH", name: "Fast barrier call-site cache", on_value: "1", experimental: true, default_on: true, help: "Caches recently resolved image barrier sites per thread to skip hash lookups." },
    AdvKnob { key: "RX_VK_XFER_BARRIER_GATE", name: "Gated transfer barriers", on_value: "1", experimental: true, default_on: false, help: "Defers transfer-write image barriers until a draw or read touches the image." },
    AdvKnob { key: "RX_VK_VW_FAST", name: "Lock-free GPU-written range check", on_value: "1", experimental: true, default_on: true, help: "Fast-paths texture_gpu_written_in without locking when tracked ranges are unchanged." },
    AdvKnob { key: "RX_VK_SUBMITTED_PAGE_CACHE", name: "Submitted guest-page cache", on_value: "2", experimental: true, default_on: true, help: "Caches guest memory pages per thread during replay to cut pool locks and 4 KiB copies." },
    AdvKnob { key: "RX_VK_UB_NO_UPDATES_FAST", name: "Fast uniform buffer gap check", on_value: "1", experimental: true, default_on: true, help: "Skips uniform overlay gap scans when no uniform updates precede the draw." },
    AdvKnob { key: "RX_VK_EVENT_ORDER_AT_WAIT", name: "Defer event barriers to wait", on_value: "1", experimental: true, default_on: false, help: "Records GPU barriers on event waits rather than on CPU-written event signals." },
    AdvKnob { key: "RX_VK_INLINE_LATER", name: "Background descriptor inlining", on_value: "1", experimental: true, default_on: false, help: "Re-compiles shaders on a background worker with constant descriptor values inlined." },
    AdvKnob { key: "RX_VK_READ_TEXELS_NO_CATCHUP", name: "No-catchup small texel reads", on_value: "1", experimental: true, default_on: false, help: "Reads small async ring/RAM textures directly without forcing async replay catch-up (with RX_VK_ASYNC=1)." },
    AdvKnob { key: "RX_VK_INVALIDATE_NO_CATCHUP", name: "No-catchup range invalidation", on_value: "1", experimental: true, default_on: false, help: "Skips waiting for async replay catch-up before invalidating small texel ranges (with RX_VK_ASYNC=1)." },
    AdvKnob { key: "RX_VK_WRITE_TEXELS_FLUSH", name: "Flush GPU texels before CPU writes", on_value: "1", experimental: true, default_on: false, help: "Flushes GPU-written texels to guest memory before a CPU WriteTexels so old cleared glyphs do not reappear." },
    AdvKnob { key: "RX_VK_WRITE_TEXELS_QUEUE", name: "Async small WriteTexels queue", on_value: "1", experimental: true, default_on: false, help: "Queues small (<= 512 B) WriteTexels writes onto the async replay thread without blocking (with RX_VK_ASYNC=1)." },
    AdvKnob { key: "RX_VK_RECLEAR_TAKE", name: "Keep CPU writes after texture reclear", on_value: "1", experimental: true, default_on: false, help: "Treats a whole-texture clear of a drawn image as cleared so subsequent CPU writes upload cleanly over the clear." },
    AdvKnob { key: "RX_VK_TEX_WARM", name: "Warm evicted textures", on_value: "1", experimental: true, default_on: false, help: "Pre-creates previously evicted Vulkan images at frame start instead of waiting for the first draw that hits them." },
    AdvKnob { key: "RX_VK_TEX_WARM_FREE", name: "Reclaim warmed texture cache", on_value: "1", experimental: true, default_on: false, help: "Evicts the oldest warmed texture entry when warming reaches its memory budget (with RX_VK_TEX_WARM=1)." },
    AdvKnob { key: "RX_VK_TEX_PREDECODE", name: "Background texture predecode", on_value: "1", experimental: true, default_on: false, help: "Un-swizzles dirty block-linear textures (1 MiB or larger) on a background worker ahead of the frame that copies them." },
    AdvKnob { key: "RX_VK_TEX_POOL", name: "Threaded texture upload pool", on_value: "1", experimental: true, default_on: true, help: "Spreads CPU block-linear texture un-swizzling across up to 8 worker threads." },
    AdvKnob { key: "RX_VK_INVARIANT", name: "Invariant gl_Position on NVIDIA", on_value: "1", experimental: true, default_on: false, help: "Decorates gl_Position Invariant on NVIDIA cards too, working around hatched or flat dark walls on depth-equal passes." },
    AdvKnob { key: "RX_VK_GLOBAL_GROUP", name: "Group shader global lookups", on_value: "1", experimental: true, default_on: true, help: "Groups adjacent global-memory page-table lookups in translated shaders (updates shader program cache)." },
    AdvKnob { key: "RX_VK_GLOBAL_INLINE", name: "Inline shader global helpers", on_value: "1", experimental: true, default_on: false, help: "Inlines global-memory lookup helpers up to the inline limit (updates shader program cache)." },
    AdvKnob { key: "RX_VK_DEPTH_LESS", name: "Shader DepthLess early-Z hint", on_value: "1", experimental: true, default_on: true, help: "Emits SPIR-V DepthLess when fragment depth only decreases so GPUs can keep early-Z (updates shader program cache)." },
    AdvKnob { key: "RX_VK_DIRECT_BIND", name: "Direct-bind shader buffer lookup", on_value: "1", experimental: true, default_on: false, help: "Searches bound storage buffers before the global page table in shaders instead of page-first lookup dedup (updates shader program cache)." },
    AdvKnob { key: "HOS_GX_WORKERS", name: "Expand GX worker threads", on_value: "8", experimental: true, default_on: false, help: "Raises GX worker threads from 5 to 8 (accepts 6-8; clamped to platform core mask)." },
    AdvKnob { key: "HOS_HAVOK_WORKERS", name: "Expand Havok worker threads", on_value: "8", experimental: true, default_on: false, help: "Raises Havok worker threads from 5 to 8 (accepts 6-8)." },
    AdvKnob { key: "HOS_AI_PATH_SHARED", name: "Shared AI path queries", on_value: "1", experimental: true, default_on: false, help: "Lets read-only AI direct-path queries run concurrently across character jobs (refused when HOS_VCORES=1)." },
    AdvKnob { key: "HOS_IK_ONE_BATCH", name: "Merge phase-34 IK batch", on_value: "1", experimental: true, default_on: false, help: "Combines foot IK, hand IK, and character pose Lua into one worker dispatch and wait." },
    AdvKnob { key: "HOS_RAGDOLL_HELPERS", name: "Parallel ragdoll physics updates", on_value: "3", experimental: true, default_on: false, help: "Runs phase 50 ragdoll updates across 3 helper threads (accepts 1-3; refused when HOS_VCORES=1)." },
    AdvKnob { key: "HOS_SOUND_TAIL", name: "Overlap phase-78 SoundStep", on_value: "1", experimental: true, default_on: false, help: "Lets SoundStep run asynchronously across phases 78-94 instead of blocking at phase 78 (refused when HOS_VCORES=1)." },
    AdvKnob { key: "HOS_LUAGC_HELPERS", name: "Parallel BehaviorLuaGC", on_value: "1", experimental: true, default_on: false, help: "Splits phase 78 per-character Lua GC steps across helper threads (refused when HOS_VCORES=1)." },
    AdvKnob { key: "HOS_PHASE_SOUND", name: "Extend SoundStep phase slot", on_value: "82", experimental: true, default_on: false, help: "Extends SoundStep in the phase table through phase 82 (accepts 82 or 89; 82 avoids phase 83 join/leave overlap)." },
    AdvKnob { key: "HOS_PHASE_LOD", name: "Early LodUpdate phase slot", on_value: "86", experimental: true, default_on: false, help: "Starts phase-87 LodUpdate one step earlier at phase 86 (only 86 is accepted)." },
    AdvKnob { key: "HOS_PHASE_CAM", name: "Extend ChrCam phase slot", on_value: "1", experimental: true, default_on: false, help: "Extends phase-70 ChrCam across phase 71 before readers in phase 76." },
    AdvKnob { key: "HOS_PHASE_GRASS", name: "Early Grass_BatchUpdate slot", on_value: "1", experimental: true, default_on: false, help: "Starts phase-24 Grass_BatchUpdate earlier at phase 22." },
    AdvKnob { key: "HOS_READ_AHEAD_CHARS", name: "Prefetch character structs", on_value: "1", experimental: true, default_on: false, help: "Prefetches character data into CPU cache at the start of MainThread's six per-character jobs." },
    AdvKnob { key: "HOS_GX_NO_WAIT_SUBMIT", name: "Skip DrawBegin render-thread wait", on_value: "1", experimental: true, default_on: false, help: "Clears WaitRenderThreadBeforeDraw and Enable WaitForSubmit so DrawBegin does not wait on the prior frame." },
    AdvKnob { key: "HOS_GX_P53_INLINE", name: "Run phase-53 GX batch inline", on_value: "1", experimental: true, default_on: false, help: "Runs phase 53 serially on the calling thread instead of waking and waiting on every GX worker." },
    AdvKnob { key: "HOS_KEYS_ONCE", name: "Frame-cache host key polls", on_value: "1", experimental: true, default_on: false, help: "Polls GetAsyncKeyState at most once per frame per virtual key." },
    AdvKnob { key: "HOS_TICK_TSC", name: "CPU TSC timer (Windows)", on_value: "1", experimental: true, default_on: false, help: "Reads the guest counter from the CPU timestamp counter instead of Windows QPC to cut timer overhead. Ignored on Linux." },
    AdvKnob { key: "HOS_FAST_MEMOPS", name: "Fast host memcpy / memset", on_value: "1", experimental: true, default_on: true, help: "Runs guest memcpy and memset natively on the host instead of lifting them instruction by instruction (uses speed lift hooks)." },
    AdvKnob { key: "HOS_FAST_TOWLOWER", name: "Fast ASCII towlower", on_value: "1", experimental: true, default_on: true, help: "Answers guest towlower with a host ASCII fast path for sound/name lookups, skipping full locale case-folding rules." },
    AdvKnob { key: "HOS_FIX_A62", name: "Chapel cutscene NULL-deref guard", on_value: "5", experimental: true, default_on: false, help: "Takes the empty-device and skip paths on the two NULL dereferences behind the chapel cutscene crash." },
    AdvKnob { key: "HOS_FIX_C1", name: "Refcounted wrapper NULL guard", on_value: "1", experimental: true, default_on: false, help: "Returns empty-payload defaults (0 or 1) when slots 8-10 of a refcounted wrapper read a NULL payload." },
    AdvKnob { key: "HOS_FIX_C8", name: "Worker NULL-child guard", on_value: "1", experimental: true, default_on: false, help: "Skips calls on two worker paths (f_840f37bc and f_84164300) when their child pointer is NULL. Auto-enabled when Live 1080p / 1440p / 4K resolution is active (unchecking writes HOS_FIX_C8=0)." },
];

/// The Advanced tab's switch for an environment name.
pub fn adv_knob(key: &str) -> Option<&'static AdvKnob> {
    ADV_KNOBS.iter().find(|k| k.key == key)
}

/// One key a save would write (or remove) in afterglow_options.ini.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct IniChange {
    pub key: &'static str,
    pub value: i32,
    /// The key is removed rather than written: Ultrawide's Auto is an absent key.
    pub remove: bool,
}

/// Why a save did not happen.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SaveError {
    /// Settings editing is disabled while the game is running.
    GameRunning,
    NothingChanged,
}

impl fmt::Display for SaveError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            SaveError::GameRunning => write!(f, "the game is running: close it to change the settings"),
            SaveError::NothingChanged => write!(f, "nothing changed"),
        }
    }
}

/// What a save writes outside afterglow_options.ini: the launcher's own files,
/// which are what the next start reads.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct LauncherChanges {
    /// Bot Match's new state, when the box moved.
    pub bot_match: Option<bool>,
    /// The online package and whether a start signs in with it, when either moved.
    pub online: Option<(Option<PathBuf>, bool)>,
    /// Built-in offline local server (`HOS_LOCAL_SERVER`, default on), when changed.
    pub local_server: Option<bool>,
    /// Custom launch arguments (`AG_LAUNCH_ARGS`), when changed.
    pub launch_args: Option<String>,
    /// Startup update check (`AG_AUTO_UPDATE`, default off), when changed.
    pub auto_update: Option<bool>,
    /// Release channel (`AG_UPDATE_CHANNEL`, the build's channel when unset), when changed.
    pub update_channel: Option<crate::updater::Channel>,
    /// The Advanced switches that moved, with their new state.
    pub knobs: Vec<(&'static str, bool)>,
}

impl LauncherChanges {
    pub fn is_empty(&self) -> bool {
        self.bot_match.is_none()
            && self.online.is_none()
            && self.local_server.is_none()
            && self.launch_args.is_none()
            && self.auto_update.is_none()
            && self.update_channel.is_none()
            && self.knobs.is_empty()
    }
}

/// One binding row of the Controls page (gpu/vk/vk_menu.cpp: controls[]).
#[derive(Clone, Copy, Debug)]
pub struct ControlRow {
    pub name: &'static str,
    pub key: &'static str,
    pub pad_key: Option<&'static str>,
    pub key_key: &'static str,
    pub default_pad: Option<i32>,
    pub default_keys: [i32; 2],
}

/// All 24 controls in the game's Controls page order (16 pad + key, 8 key-only).
pub static CONTROL_ROWS: [ControlRow; 24] = [
    ControlRow { name: "A", key: "a", pad_key: None, key_key: "key_a", default_pad: None, default_keys: [69, 0] },
    ControlRow { name: "B", key: "b", pad_key: None, key_key: "key_b", default_pad: None, default_keys: [16, 0] },
    ControlRow { name: "X", key: "x", pad_key: None, key_key: "key_x", default_pad: None, default_keys: [32, 0] },
    ControlRow { name: "Y", key: "y", pad_key: None, key_key: "key_y", default_pad: None, default_keys: [1, 0] },
    ControlRow { name: "L", key: "l", pad_key: Some("pad_l"), key_key: "key_l", default_pad: Some(9), default_keys: [81, 0] },
    ControlRow { name: "R", key: "r", pad_key: Some("pad_r"), key_key: "key_r", default_pad: Some(10), default_keys: [82, 0] },
    ControlRow { name: "ZL", key: "zl", pad_key: Some("pad_zl"), key_key: "key_zl", default_pad: Some(15), default_keys: [90, 2] },
    ControlRow { name: "ZR", key: "zr", pad_key: Some("pad_zr"), key_key: "key_zr", default_pad: Some(16), default_keys: [88, 70] },
    ControlRow { name: "Plus", key: "plus", pad_key: Some("pad_plus"), key_key: "key_plus", default_pad: Some(6), default_keys: [9, 13] },
    ControlRow { name: "Minus", key: "minus", pad_key: Some("pad_minus"), key_key: "key_minus", default_pad: Some(4), default_keys: [77, 0] },
    ControlRow { name: "Left stick press", key: "ls", pad_key: Some("pad_ls"), key_key: "key_ls", default_pad: Some(7), default_keys: [17, 0] },
    ControlRow { name: "Right stick press", key: "rs", pad_key: Some("pad_rs"), key_key: "key_rs", default_pad: Some(8), default_keys: [67, 0] },
    ControlRow { name: "D-pad up", key: "up", pad_key: Some("pad_up"), key_key: "key_up", default_pad: Some(11), default_keys: [50, 0] },
    ControlRow { name: "D-pad down", key: "down", pad_key: Some("pad_down"), key_key: "key_down", default_pad: Some(12), default_keys: [52, 0] },
    ControlRow { name: "D-pad left", key: "left", pad_key: Some("pad_left"), key_key: "key_left", default_pad: Some(13), default_keys: [49, 0] },
    ControlRow { name: "D-pad right", key: "right", pad_key: Some("pad_right"), key_key: "key_right", default_pad: Some(14), default_keys: [51, 0] },
    ControlRow { name: "Move forward", key: "move_up", pad_key: None, key_key: "key_move_up", default_pad: None, default_keys: [87, 0] },
    ControlRow { name: "Move back", key: "move_down", pad_key: None, key_key: "key_move_down", default_pad: None, default_keys: [83, 0] },
    ControlRow { name: "Move left", key: "move_left", pad_key: None, key_key: "key_move_left", default_pad: None, default_keys: [65, 0] },
    ControlRow { name: "Move right", key: "move_right", pad_key: None, key_key: "key_move_right", default_pad: None, default_keys: [68, 0] },
    ControlRow { name: "Camera up", key: "cam_up", pad_key: None, key_key: "key_cam_up", default_pad: None, default_keys: [38, 73] },
    ControlRow { name: "Camera down", key: "cam_down", pad_key: None, key_key: "key_cam_down", default_pad: None, default_keys: [40, 75] },
    ControlRow { name: "Camera left", key: "cam_left", pad_key: None, key_key: "key_cam_left", default_pad: None, default_keys: [37, 74] },
    ControlRow { name: "Camera right", key: "cam_right", pad_key: None, key_key: "key_cam_right", default_pad: None, default_keys: [39, 76] },
];

/// Gamepad inputs for `pad_*` bindings (vk_menu.cpp: pad_name).
pub const PAD_INPUTS: [(i32, &str); 18] = [
    (-1, "None"), (0, "Bottom button"), (1, "Right button"), (2, "Left button"), (3, "Top button"),
    (4, "Select / Back"), (5, "Home"), (6, "Start"), (7, "Left stick press"), (8, "Right stick press"),
    (9, "L1 / LB"), (10, "R1 / RB"), (11, "D-pad up"), (12, "D-pad down"), (13, "D-pad left"),
    (14, "D-pad right"), (15, "L2 / LT"), (16, "R2 / RT"),
];

/// Bindable Windows virtual key codes for `key_*` (vk_menu.cpp: bindable_keys).
pub const BINDABLE_KEYS: &[i32] = &[
    0,
    65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90,
    48, 49, 50, 51, 52, 53, 54, 55, 56, 57,
    0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x7B,
    0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x20, 0x10, 0x11, 0x12, 0x09, 0x0D, 0x08, 0x14,
    0x26, 0x28, 0x25, 0x27, 0x24, 0x23, 0x21, 0x22,
    0x6B, 0x6D, 0x6A, 0x6F, 0x6E,
    0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC0, 0xDB, 0xDC, 0xDD, 0xDE,
    0x01, 0x02, 0x04, 0x05, 0x06,
];

/// Windows virtual-key label matching `vk_menu.cpp:key_name`.
pub fn vk_key_name(vk: i32) -> String {
    if vk <= 0 { return "None".to_string(); }
    if (b'A' as i32..=b'Z' as i32).contains(&vk) || (b'0' as i32..=b'9' as i32).contains(&vk) {
        return (vk as u8 as char).to_string();
    }
    if (0x70..=0x7B).contains(&vk) { return format!("F{}", vk - 0x70 + 1); }
    if (0x60..=0x69).contains(&vk) { return format!("Num {}", vk - 0x60); }
    let s = match vk {
        0x20 => "Space", 0x10 => "Shift", 0x11 => "Ctrl", 0x12 => "Alt", 0x09 => "Tab",
        0x0D => "Enter", 0x08 => "Backspace", 0x14 => "Caps Lock", 0x26 => "Up", 0x28 => "Down",
        0x25 => "Left", 0x27 => "Right", 0x24 => "Home", 0x23 => "End", 0x21 => "Page Up", 0x22 => "Page Down",
        0x6B => "Num +", 0x6D => "Num -", 0x6A => "Num *", 0x6F => "Num /", 0x6E => "Num .",
        0xBA => ";", 0xBB => "=", 0xBC => ",", 0xBD => "-", 0xBE => ".", 0xBF => "/",
        0xC0 => "`", 0xDB => "[", 0xDC => "\\", 0xDD => "]", 0xDE => "'",
        0x01 => "Left click", 0x02 => "Right click", 0x04 => "Middle click", 0x05 => "Mouse 4", 0x06 => "Mouse 5",
        _ => return format!("Key {vk}"),
    };
    s.to_string()
}

fn default_pad_bindings() -> [i32; 16] {
    let mut out = [-1; 16];
    for (i, r) in CONTROL_ROWS.iter().take(16).enumerate() {
        out[i] = r.default_pad.unwrap_or(-1);
    }
    out
}

fn default_key_bindings() -> [[i32; 2]; 24] {
    let mut out = [[0; 2]; 24];
    for (i, r) in CONTROL_ROWS.iter().enumerate() {
        out[i] = r.default_keys;
    }
    out
}

/// Direct online's texts: ini key, row name, help. The order is also `--check-online`'s.
pub const DIRECT_ROWS: [(&str, &str, &str); 4] = [
    ("online_frontdoor", "Server", "The server's address and port, like 127.0.0.1:18443. Empty: this PC."),
    ("online_ca", "Server CA", "The server's certificate file, ca.der."),
    ("online_console", "Ticket file", "The file with your console ticket, if the server wants one."),
    ("online_pass", "Pass file", "The file with your pass, which makes your player identity."),
];

/// The game's own connection to a server (host/nn_online.h), kept in afterglow_options.ini.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DirectOnline {
    pub on: bool,
    /// In `DIRECT_ROWS` order; empty is not set.
    pub texts: [String; 4],
}

impl DirectOnline {
    pub fn from_ini(file: &crate::ini::Ini) -> Self {
        let text = |key: &str| file.get(key).unwrap_or("").trim().to_string();
        DirectOnline { on: text("online") == "real", texts: DIRECT_ROWS.map(|(key, ..)| text(key)) }
    }
}

/// One save's whole result: the ini keys, binding lines, and launcher settings.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct SaveOutcome {
    pub ini: Vec<IniChange>,
    pub bindings: Vec<(&'static str, String)>,
    /// Direct online's changed ini keys; None removes the key.
    pub direct: Vec<(&'static str, Option<String>)>,
    pub launcher: LauncherChanges,
}

/// The options editor's state: the values, the tab shown, and whether they are saved.
#[derive(Clone, Debug)]
pub struct OptionsModel {
    values: Vec<i32>,
    saved: Vec<i32>,
    /// Bot Match, staged like the rows: the switch file is written on Save.
    bot_match: bool,
    saved_bot_match: bool,
    /// The online package a start signs in with (`AG_ONLINE_PACKAGE`), staged.
    online_package: Option<PathBuf>,
    saved_online_package: Option<PathBuf>,
    /// Whether a start signs in with it (`AG_ONLINE=package`), staged.
    online_use: bool,
    saved_online_use: bool,
    /// The game's own connection to a server, staged.
    direct: DirectOnline,
    saved_direct: DirectOnline,
    /// Whether offline starts run the built-in loopback responder (`HOS_LOCAL_SERVER`, default on).
    local_server: bool,
    saved_local_server: bool,
    /// Wrapper/flags applied to the game command (`AG_LAUNCH_ARGS`), staged.
    launch_args: String,
    saved_launch_args: String,
    /// Startup update check (`AG_AUTO_UPDATE`, default off), staged.
    auto_update: bool,
    saved_auto_update: bool,
    /// Release channel (`AG_UPDATE_CHANNEL`, the build's channel when unset), staged.
    update_channel: crate::updater::Channel,
    saved_update_channel: crate::updater::Channel,
    /// Nix owns updates for this build: the update rows are hidden and Reset leaves them alone.
    nix_managed: bool,
    /// The Advanced tab's switches, by `ADV_KNOBS` index.
    knobs: Vec<bool>,
    saved_knobs: Vec<bool>,
    /// Control bindings (`CONTROL_ROWS` order: `pad[0..16]`, `keys[0..24]`).
    pad: [i32; 16],
    saved_pad: [i32; 16],
    keys: [[i32; 2]; 24],
    saved_keys: [[i32; 2]; 24],
    /// Enumerated Vulkan 1.3 GPU names, when available (index matches `gpu_device - 1`).
    gpu_names: Option<Vec<String>>,
    pub tab: OptionsTab,
    pub running: bool,
    cascade: bool,
}

impl Default for OptionsModel {
    fn default() -> Self {
        let values: Vec<i32> = OPTIONS_ROWS.iter().map(|r| r.default).collect();
        let pad = default_pad_bindings();
        let keys = default_key_bindings();
        let knobs: Vec<bool> = ADV_KNOBS.iter().map(|k| k.default_on).collect();
        OptionsModel {
            values: values.clone(),
            saved: values,
            bot_match: false,
            saved_bot_match: false,
            online_package: None,
            saved_online_package: None,
            online_use: false,
            saved_online_use: false,
            direct: DirectOnline::default(),
            saved_direct: DirectOnline::default(),
            local_server: true,
            saved_local_server: true,
            launch_args: String::new(),
            saved_launch_args: String::new(),
            auto_update: false,
            saved_auto_update: false,
            update_channel: crate::updater::default_channel(),
            saved_update_channel: crate::updater::default_channel(),
            nix_managed: false,
            knobs: knobs.clone(),
            saved_knobs: knobs,
            pad,
            saved_pad: pad,
            keys,
            saved_keys: keys,
            gpu_names: None,
            tab: OptionsTab::Graphics,
            running: false,
            cascade: false,
        }
    }
}

impl OptionsModel {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn rows() -> &'static [OptionsRow] {
        &OPTIONS_ROWS
    }

    pub fn rows_for(tab: OptionsTab) -> impl Iterator<Item = &'static OptionsRow> {
        OPTIONS_ROWS.iter().filter(move |r| r.tab == tab)
    }

    pub fn index_of(name: &str) -> Option<usize> {
        OPTIONS_ROWS.iter().position(|r| r.name == name)
    }

    pub fn value(&self, name: &str) -> Option<i32> {
        Self::index_of(name).map(|i| self.values[i])
    }

    pub fn value_at(&self, index: usize) -> i32 {
        self.values[index]
    }

    /// Clamps into the row's range, then snaps onto its steps.
    pub fn set(&mut self, name: &str, v: i32) -> bool {
        let Some(i) = Self::index_of(name) else { return false };
        let row = &OPTIONS_ROWS[i];
        if row.kind == RowKind::Page || row.kind == RowKind::Display {
            return false;
        }
        let hi = if row.kind == RowKind::Gpu {
            self.gpu_names.as_ref().map(|g| g.len() as i32).unwrap_or(row.hi)
        } else {
            row.hi
        };
        let mut v = if row.kind == RowKind::Fps {
            crate::options_model::clamp_fps_hz(v)
        } else {
            v.clamp(row.lo, hi)
        };
        if row.step > 1 {
            v = row.lo + ((v - row.lo) / row.step) * row.step;
        }
        if row.key == "frame_generation" && v == 1 {
            v = 2;
        }
        if self.values[i] == v {
            return false;
        }
        self.values[i] = v;
        if row.key == "quality_preset" {
            self.apply_preset(v);
        } else if !self.cascade && row.tab == OptionsTab::Graphics {
            self.values[0] = 0; // a manual Graphics change is Custom
        }
        true
    }

    /// A step button: one step up (+1) or down (-1), stopping at the ends.
    pub fn bump(&mut self, name: &str, dir: i32) -> bool {
        let Some(i) = Self::index_of(name) else { return false };
        let row = &OPTIONS_ROWS[i];
        if row.step <= 0 {
            return false;
        }
        let next = self.values[i] + dir.signum() * row.step;
        self.set(name, next)
    }

    /// The value as the menu shows it.
    pub fn text(&self, row: &OptionsRow) -> String {
        let v = match Self::index_of(row.name) {
            Some(i) => self.values[i],
            None => row.default,
        };
        match row.kind {
            RowKind::Choice(names) => {
                let idx = (v - row.lo).max(0) as usize;
                names.get(idx).copied().unwrap_or("").to_string()
            }
            RowKind::Percent => format!("{v}%"),
            RowKind::Scale => format!("{:.2}", v as f32 / 100.0),
            RowKind::Fps => if v <= 0 { "Off".to_string() } else { v.to_string() },
            RowKind::Gpu => {
                if v <= 0 {
                    "Auto".to_string()
                } else if let Some(name) = self.gpu_names.as_ref().and_then(|g| g.get((v - 1) as usize)) {
                    format!("{}: {name}", v - 1)
                } else {
                    format!("{}: Device {}", v - 1, v - 1)
                }
            }
            RowKind::Display => "Default".to_string(),
            RowKind::Page => String::new(),
        }
    }

    /// `row_off`: a row whose need is 0 draws dimmed and its keys do nothing.
    pub fn enabled(&self, row: &OptionsRow) -> bool {
        if row.kind == RowKind::Display {
            // The mode list is the display's own; until a backend supplies it,
            // the row shows Default and writes no `display_mode`.
            return false;
        }
        match row.needs {
            None => true,
            Some(need) => self.value(need).map(|v| v != 0).unwrap_or(true),
        }
    }

    /// Bot Match, as the box shows it.
    pub fn bot_match(&self) -> bool {
        self.bot_match
    }

    /// Stage Bot Match; false when the box already said so.
    pub fn set_bot_match(&mut self, on: bool) -> bool {
        if self.bot_match == on {
            return false;
        }
        self.bot_match = on;
        true
    }

    /// The online package the start would sign in with.
    pub fn online_package(&self) -> Option<&PathBuf> {
        self.online_package.as_ref()
    }

    /// Stage the online package; false when it did not change.
    pub fn set_online_package(&mut self, package: Option<PathBuf>) -> bool {
        if self.online_package == package {
            return false;
        }
        self.online_package = package;
        true
    }

    /// Whether a start signs in with the package (`AG_ONLINE=package`).
    pub fn online_use(&self) -> bool {
        self.online_use
    }

    /// Stage whether a start signs in with the package.
    pub fn set_online_use(&mut self, on: bool) -> bool {
        if self.online_use == on {
            return false;
        }
        self.online_use = on;
        true
    }

    pub fn direct(&self) -> &DirectOnline {
        &self.direct
    }

    pub fn set_direct_on(&mut self, on: bool) {
        self.direct.on = on;
    }

    /// Stage one of `DIRECT_ROWS`; Err when the game could not read it back from the ini.
    pub fn set_direct_text(&mut self, i: usize, text: &str) -> Result<(), String> {
        let text = text.trim();
        if text.len() >= 512 || text.contains(['\r', '\n']) {
            return Err(format!("{}: the game cannot read a text this long or with line breaks.", DIRECT_ROWS[i].1));
        }
        self.direct.texts[i] = text.to_string();
        Ok(())
    }

    pub fn adopt_direct(&mut self, direct: DirectOnline) {
        self.direct = direct.clone();
        self.saved_direct = direct;
    }

    pub fn local_server(&self) -> bool {
        self.local_server
    }

    pub fn set_local_server(&mut self, on: bool) -> bool {
        if self.local_server == on {
            return false;
        }
        self.local_server = on;
        true
    }

    pub fn adopt_local_server(&mut self, on: bool) {
        self.local_server = on;
        self.saved_local_server = on;
    }

    pub fn launch_args(&self) -> &str {
        &self.launch_args
    }

    pub fn set_launch_args(&mut self, args: String) -> bool {
        if self.launch_args == args {
            return false;
        }
        self.launch_args = args;
        true
    }

    pub fn adopt_launch_args(&mut self, args: String) {
        self.launch_args = args.clone();
        self.saved_launch_args = args;
    }

    /// Whether a start checks the release feed (`AG_AUTO_UPDATE`).
    pub fn auto_update(&self) -> bool {
        self.auto_update
    }

    /// Stage the startup update check; false when it did not change.
    pub fn set_auto_update(&mut self, on: bool) -> bool {
        if self.auto_update == on {
            return false;
        }
        self.auto_update = on;
        true
    }

    pub fn adopt_auto_update(&mut self, on: bool) {
        self.auto_update = on;
        self.saved_auto_update = on;
    }

    /// The release channel a check follows (`AG_UPDATE_CHANNEL`).
    pub fn update_channel(&self) -> crate::updater::Channel {
        self.update_channel
    }

    /// Stage the release channel; false when it did not change.
    pub fn set_update_channel(&mut self, channel: crate::updater::Channel) -> bool {
        if self.update_channel == channel {
            return false;
        }
        self.update_channel = channel;
        true
    }

    pub fn adopt_update_channel(&mut self, channel: crate::updater::Channel) {
        self.update_channel = channel;
        self.saved_update_channel = channel;
    }

    /// Whether Nix owns updates for this build (`AG_AUTO_UPDATE` / `AG_UPDATE_CHANNEL` are hidden).
    pub fn nix_managed(&self) -> bool {
        self.nix_managed
    }

    pub fn adopt_nix_managed(&mut self, on: bool) {
        self.nix_managed = on;
    }

    /// An Advanced tab switch, as its row shows it.
    pub fn knob(&self, key: &str) -> bool {
        ADV_KNOBS
            .iter()
            .position(|k| k.key == key)
            .map(|i| self.knobs[i])
            .unwrap_or(false)
    }

    /// Stage an Advanced tab switch; false when it did not change.
    pub fn set_knob(&mut self, key: &str, on: bool) -> bool {
        let Some(i) = ADV_KNOBS.iter().position(|k| k.key == key) else { return false };
        if self.knobs[i] == on {
            return false;
        }
        self.knobs[i] = on;
        true
    }

    /// The Advanced switches a save would write: the ones that moved.
    pub fn knob_changes(&self) -> Vec<(&'static str, bool)> {
        ADV_KNOBS
            .iter()
            .enumerate()
            .filter(|(i, _)| self.knobs[*i] != self.saved_knobs[*i])
            .map(|(i, k)| (k.key, self.knobs[i]))
            .collect()
    }

    /// The launcher's own settings a save would write.
    pub fn launcher_changes(&self) -> LauncherChanges {
        let online = (self.online_package != self.saved_online_package || self.online_use != self.saved_online_use)
            .then(|| (self.online_package.clone(), self.online_use));
        LauncherChanges {
            bot_match: (self.bot_match != self.saved_bot_match).then_some(self.bot_match),
            online,
            local_server: (self.local_server != self.saved_local_server).then_some(self.local_server),
            launch_args: (self.launch_args != self.saved_launch_args).then(|| self.launch_args.clone()),
            auto_update: (self.auto_update != self.saved_auto_update).then_some(self.auto_update),
            update_channel: (self.update_channel != self.saved_update_channel).then_some(self.update_channel),
            knobs: self.knob_changes(),
        }
    }

    /// Take the launcher's own settings from the files a start reads, without
    /// marking them unsaved.
    pub fn adopt_launcher(&mut self, bot_match: bool, package: Option<PathBuf>, online_use: bool) {
        self.bot_match = bot_match;
        self.saved_bot_match = bot_match;
        self.online_package = package.clone();
        self.saved_online_package = package;
        self.online_use = online_use;
        self.saved_online_use = online_use;
    }

    /// The package and its use were written at once (the Online tab): they are not unsaved.
    pub fn adopt_online(&mut self, package: Option<PathBuf>, online_use: bool) {
        self.online_package = package.clone();
        self.saved_online_package = package;
        self.online_use = online_use;
        self.saved_online_use = online_use;
    }

    /// Record the Vulkan 1.3 GPU names (`None` keeps the `Device 0..7` fallback).
    /// Clamps an out-of-range saved index to Auto (`0`) matching `vk_menu.cpp`.
    pub fn set_gpu_names(&mut self, names: Option<Vec<String>>) {
        if let Some(ref list) = names {
            if let Some(i) = OPTIONS_ROWS.iter().position(|r| r.kind == RowKind::Gpu) {
                let max = list.len() as i32;
                if self.values[i] > max {
                    self.values[i] = 0;
                    self.saved[i] = 0;
                }
            }
        }
        self.gpu_names = names;
    }

    pub fn gpu_names(&self) -> Option<&[String]> {
        self.gpu_names.as_deref()
    }

    /// Adopt loaded control bindings without marking them unsaved.
    pub fn adopt_controls(&mut self, options: &crate::options_model::Options) {
        let mut reset = [false; 16];
        for (i, row) in CONTROL_ROWS.iter().enumerate() {
            if i < 16 {
                if i >= 4 && options.pad_was_present(row.key) {
                    self.pad[i] = options.pad(row.key).unwrap_or(-1).clamp(-1, 16);
                    if (0..=3).contains(&self.pad[i]) {
                        self.pad[i] = -1;
                        reset[i] = true;
                    }
                } else {
                    self.pad[i] = row.default_pad.unwrap_or(-1);
                }
            }
            self.keys[i] = options.key(row.key).unwrap_or(row.default_keys);
        }
        for i in 4..16 {
            if !reset[i] { continue; }
            let Some(def) = CONTROL_ROWS[i].default_pad else { continue; };
            if !(0..16).any(|j| j != i && self.pad[j] == def) {
                self.pad[i] = def;
            }
        }
        self.saved_pad = self.pad;
        self.saved_keys = self.keys;
    }

    pub fn pad_binding(&self, index: usize) -> Option<i32> {
        (4..16).contains(&index).then(|| self.pad[index])   // (A, B, X and Y have no gamepad column any more)
    }

    pub fn key_binding(&self, index: usize) -> [i32; 2] {
        self.keys.get(index).copied().unwrap_or([0, 0])
    }

    pub fn set_pad_binding(&mut self, index: usize, value: i32) -> bool {
        if !(4..16).contains(&index) || (0..=3).contains(&value) { return false; }   // (A, B, X and Y are A/B swap in menus' own)
        let v = if value < 0 { -1 } else { value.min(16) };
        if self.pad[index] == v { return false; }
        self.pad[index] = v;
        true
    }

    pub fn set_key_binding(&mut self, index: usize, slot: usize, vk: i32) -> bool {
        if index >= CONTROL_ROWS.len() || slot >= 2 { return false; }
        let v = if (1..=255).contains(&vk) { vk } else { 0 };
        if self.keys[index][slot] == v { return false; }
        self.keys[index][slot] = v;
        true
    }

    pub fn reset_controls(&mut self) -> bool {
        let def_pad = default_pad_bindings();
        let def_keys = default_key_bindings();
        let changed = self.pad != def_pad || self.keys != def_keys;
        self.pad = def_pad;
        self.keys = def_keys;
        changed
    }

    /// A loaded Advanced switch: adopt it without marking it unsaved.
    pub fn adopt_knob(&mut self, key: &str, on: bool) {
        if let Some(i) = ADV_KNOBS.iter().position(|k| k.key == key) {
            self.knobs[i] = on;
            self.saved_knobs[i] = on;
        }
    }

    pub fn is_dirty(&self) -> bool {
        self.values != self.saved
            || self.pad != self.saved_pad
            || self.keys != self.saved_keys
            || self.direct != self.saved_direct
            || !self.launcher_changes().is_empty()
    }

    pub fn dirty_rows(&self) -> Vec<&'static str> {
        let mut out: Vec<&'static str> = OPTIONS_ROWS
            .iter()
            .enumerate()
            .filter(|(i, _)| self.values[*i] != self.saved[*i])
            .map(|(_, r)| r.name)
            .collect();
        if self.bot_match != self.saved_bot_match {
            out.push("Bot Match");
        }
        if self.online_package != self.saved_online_package {
            out.push("Online package");
        }
        if self.online_use != self.saved_online_use {
            out.push("Sign in with the package");
        }
        if self.direct.on != self.saved_direct.on {
            out.push("Direct online");
        }
        for (i, (_, name, _)) in DIRECT_ROWS.iter().enumerate() {
            if self.direct.texts[i] != self.saved_direct.texts[i] {
                out.push(name);
            }
        }
        if self.local_server != self.saved_local_server {
            out.push("Built-in offline server");
        }
        if self.launch_args != self.saved_launch_args {
            out.push("Launch arguments");
        }
        if self.auto_update != self.saved_auto_update {
            out.push("Check for updates on launch");
        }
        if self.update_channel != self.saved_update_channel {
            out.push("Update channel");
        }
        for (i, row) in CONTROL_ROWS.iter().enumerate() {
            if (i < 16 && self.pad[i] != self.saved_pad[i]) || self.keys[i] != self.saved_keys[i] {
                out.push(row.name);
            }
        }
        for (i, knob) in ADV_KNOBS.iter().enumerate() {
            if self.knobs[i] != self.saved_knobs[i] {
                out.push(knob.name);
            }
        }
        out
    }

    /// Save writes the changed keys; the game keeps them in afterglow_options.ini,
    /// and the launcher's own settings go to its own files. Nothing is written
    /// before this call.
    pub fn save(&mut self) -> Result<SaveOutcome, SaveError> {
        if self.running {
            return Err(SaveError::GameRunning);
        }
        if !self.is_dirty() {
            return Err(SaveError::NothingChanged);
        }
        let mut ini = Vec::new();
        for (i, row) in OPTIONS_ROWS.iter().enumerate() {
            if self.values[i] == self.saved[i] || row.kind == RowKind::Page {
                continue;
            }
            // Ultrawide's Auto is an absent key (vk_menu.cpp's save()).
            let remove = row.key == "ultrawide" && self.values[i] < 0;
            ini.push(IniChange { key: row.key, value: self.values[i], remove });
        }
        let mut bindings = Vec::new();
        for (i, row) in CONTROL_ROWS.iter().enumerate() {
            if i < 16 && self.pad[i] != self.saved_pad[i] {
                if let Some(k) = row.pad_key {
                    bindings.push((k, self.pad[i].to_string()));
                }
            }
            if self.keys[i] != self.saved_keys[i] {
                bindings.push((row.key_key, format!("{},{}", self.keys[i][0], self.keys[i][1])));
            }
        }
        let mut direct = Vec::new();
        if self.direct.on != self.saved_direct.on {
            direct.push(("online", self.direct.on.then(|| "real".to_string())));
        }
        for (i, (key, ..)) in DIRECT_ROWS.iter().enumerate() {
            let text = &self.direct.texts[i];
            if *text != self.saved_direct.texts[i] {
                direct.push((*key, (!text.is_empty()).then(|| text.clone())));
            }
        }
        let launcher = self.launcher_changes();
        self.saved_direct = self.direct.clone();
        self.saved = self.values.clone();
        self.saved_pad = self.pad;
        self.saved_keys = self.keys;
        self.saved_bot_match = self.bot_match;
        self.saved_online_package = self.online_package.clone();
        self.saved_online_use = self.online_use;
        self.saved_local_server = self.local_server;
        self.saved_launch_args = self.launch_args.clone();
        self.saved_auto_update = self.auto_update;
        self.saved_update_channel = self.update_channel;
        self.saved_knobs = self.knobs.clone();
        Ok(SaveOutcome { ini, bindings, direct, launcher })
    }

    /// Reset: every row back to the value the game starts with, and the
    /// launcher's own settings back to no Bot Match, no package, and each
    /// Advanced knob at its default (on for `default_on` knobs, else off).
    pub fn reset(&mut self) {
        for (i, row) in OPTIONS_ROWS.iter().enumerate() {
            self.values[i] = row.default;
        }
        self.bot_match = false;
        self.online_package = None;
        self.online_use = false;
        self.direct = DirectOnline::default();
        self.local_server = true;
        self.launch_args.clear();
        // Hidden under Nix: resetting them would dirty a row the user cannot see.
        if !self.nix_managed {
            self.auto_update = false;
            self.update_channel = crate::updater::default_channel();
        }
        self.reset_controls();
        for (i, knob) in ADV_KNOBS.iter().enumerate() {
            self.knobs[i] = knob.default_on;
        }
    }

    /// Load values from afterglow_options.ini without marking them unsaved.
    pub fn adopt(&mut self, values: &[(usize, i32)]) {
        for (i, v) in values {
            if let Some(row) = OPTIONS_ROWS.get(*i) {
                let mut v = if row.kind == RowKind::Fps {
                    crate::options_model::clamp_fps_hz(*v)
                } else {
                    (*v).clamp(row.lo, row.hi)
                };
                if row.key == "frame_generation" && v == 1 { v = 2; }
                self.values[*i] = v;
            }
        }
        self.saved = self.values.clone();
    }

    /// The Insert menu's preset applies a group of rows at once (`apply_preset`).
    pub fn apply_preset(&mut self, preset: i32) {
        let rows: &[(&str, i32)] = match preset {
            1 => &[("Upscaling", 2), ("Sharpness", 50), ("Frame generation", 2), ("Frame pacing", 1), ("Game speed", 1)],
            2 => &[("Upscaling", 2), ("Sharpness", 35), ("Frame generation", 2), ("Frame pacing", 1), ("Game speed", 1)],
            3 => &[("Upscaling", 1), ("Sharpness", 25), ("Frame generation", 2), ("Frame pacing", 1), ("Game speed", 1)],
            4 => &[("Upscaling", 2), ("Sharpness", 30), ("Frame generation", 2), ("Frame pacing", 1), ("Game speed", 1)],
            5 => &[("Upscaling", 2), ("Sharpness", 40), ("Frame generation", 3), ("Frame pacing", 1), ("Game speed", 1)],
            _ => &[],
        };
        self.cascade = true;
        for (name, v) in rows {
            self.set(name, *v);
        }
        self.cascade = false;
        self.values[0] = preset;
    }

}

// ---------------------------------------------------------------------------
// Automated `--test-*` UI harness parity

/// The `--test-*` hook a build can drive without a player.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UiTestMode {
    Click,
    Collect,
    Pads,
    OnlineStandin,
    OnlinePackage,
}

impl UiTestMode {
    /// `--test-click`, `--test-collect`, `--test-pads`, `--test-online=standin|package`.
    pub fn parse(arg: &str) -> Option<UiTestMode> {
        match arg {
            "--test-click" => Some(UiTestMode::Click),
            "--test-collect" => Some(UiTestMode::Collect),
            "--test-pads" => Some(UiTestMode::Pads),
            "--test-online=standin" => Some(UiTestMode::OnlineStandin),
            "--test-online=package" => Some(UiTestMode::OnlinePackage),
            _ => None,
        }
    }

    pub fn as_flag(self) -> &'static str {
        match self {
            UiTestMode::Click => "--test-click",
            UiTestMode::Collect => "--test-collect",
            UiTestMode::Pads => "--test-pads",
            UiTestMode::OnlineStandin => "--test-online=standin",
            UiTestMode::OnlinePackage => "--test-online=package",
        }
    }
}

impl LauncherModel {
    /// Executes the automated `--test-*` sequence: online choice first,
    /// then the controller check, then the logs, then the big button.
    pub fn run_test(&mut self, mode: UiTestMode) -> Vec<String> {
        let mut out = Vec::new();
        let way = match mode {
            UiTestMode::OnlineStandin => Some(Way::Standin),
            UiTestMode::OnlinePackage => Some(Way::Package),
            _ => None,
        };
        if let Some(w) = way {
            let ok = self.choose_way(w);
            out.push(format!(
                "window online: {}{}",
                w.as_str(),
                if ok { " (chosen)" } else { " cannot be chosen" }
            ));
        }
        match mode {
            UiTestMode::Pads => out.push("window button: Test my controller".to_string()),
            UiTestMode::Collect => out.push("window button: Collect my logs".to_string()),
            UiTestMode::Click | UiTestMode::OnlineStandin | UiTestMode::OnlinePackage => {
                match self.on_primary() {
                    Some(req) => out.push(format!("window button: {} ({:?})", self.primary_label(), req)),
                    None => out.push("window button: disabled, the test ends".to_string()),
                }
            }
        }
        out
    }
}

// ---------------------------------------------------------------------------
// The backends L7/L8/L9 implement

/// Where a build's lines and progress go.
pub trait ProgressSink {
    fn log(&mut self, line: &str);
    fn progress(&mut self, step: BuildStep, done: u64, total: u64, elapsed: Duration);
}

/// `build.py --check` and the build steps.
pub trait BuildBackend {
    fn check(&mut self) -> CheckBadge;
    fn build(&mut self, request: &ActionRequest, sink: &mut dyn ProgressSink) -> Result<(), String>;
}

/// Headless prepare/start launcher operations.
pub trait PlayBackend {
    fn prepare(&mut self) -> Result<(), String>;
    fn start(&mut self) -> Result<(), String>;
}

/// Log bundle collection operation.
pub trait LogsBackend {
    fn collect(&mut self) -> Result<String, String>;
}

/// The folder picker (gpui's prompt_for_paths in the view; a stub in tests).
pub trait FolderPicker {
    fn pick(&mut self) -> Option<PathBuf>;
}

/// Live controller readings snapshot.
pub trait PadsBackend {
    fn snapshot(&mut self) -> PadSnapshot;
    /// Log lines emitted since the previous poll.
    fn take_lines(&mut self) -> Vec<String> {
        Vec::new()
    }
    /// One line for the launcher's own log (the window closing the check).
    fn log_line(&mut self, _line: &str) {}
    /// The controls come from afterglow_options.ini (the keys card says which).
    fn from_file(&self) -> bool {
        false
    }
    /// The backend writes its own lines to the launcher's log: the window does not repeat them.
    fn owns_log(&self) -> bool {
        false
    }
}

/// The launcher until L7/L8/L9 land: every action says what is missing.
#[derive(Clone, Copy, Debug, Default)]
pub struct NullBackends;

impl BuildBackend for NullBackends {
    fn check(&mut self) -> CheckBadge {
        CheckBadge::Unknown
    }
    fn build(&mut self, _request: &ActionRequest, sink: &mut dyn ProgressSink) -> Result<(), String> {
        sink.log(BACKEND_MISSING);
        Err(BACKEND_MISSING.to_string())
    }
}

impl PlayBackend for NullBackends {
    fn prepare(&mut self) -> Result<(), String> {
        Err(BACKEND_MISSING.to_string())
    }
    fn start(&mut self) -> Result<(), String> {
        Err(BACKEND_MISSING.to_string())
    }
}

impl LogsBackend for NullBackends {
    fn collect(&mut self) -> Result<String, String> {
        Err(BACKEND_MISSING.to_string())
    }
}

impl PadsBackend for NullBackends {
    fn snapshot(&mut self) -> PadSnapshot {
        PadSnapshot { sdl: "SDL: not started".to_string(), ..PadSnapshot::default() }
    }
}

impl FolderPicker for NullBackends {
    fn pick(&mut self) -> Option<PathBuf> {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn row(name: &str) -> &'static OptionsRow {
        let i = OptionsModel::index_of(name).unwrap_or_else(|| panic!("no row {name}"));
        &OPTIONS_ROWS[i]
    }

    /// The other release channel: the opposite of `default`.
    fn other_channel(default: crate::updater::Channel) -> crate::updater::Channel {
        if default == crate::updater::Channel::Stable {
            crate::updater::Channel::Prerelease
        } else {
            crate::updater::Channel::Stable
        }
    }

    #[test]
    fn setup_stages_walk_from_the_dump_to_play() {
        assert_eq!(SetupStage::ALL.len(), 6);
        let steps: Vec<u8> = SetupStage::ALL.iter().map(|s| s.step()).collect();
        assert_eq!(steps, vec![1, 2, 3, 4, 4, 5]);
        assert_eq!(SetupStage::NeedDump.action(), PrimaryAction::ChooseFolder);
        assert_eq!(SetupStage::Lift.action(), PrimaryAction::Lift);
        assert_eq!(SetupStage::BuildRenderer.action(), PrimaryAction::BuildRenderer);
        assert_eq!(SetupStage::BuildGame.action(), PrimaryAction::BuildGame);
        assert_eq!(SetupStage::RebuildNeeded.action(), PrimaryAction::Rebuild);
        assert_eq!(SetupStage::ReadyToPlay.action(), PrimaryAction::Play);
        assert!(SetupStage::ReadyToPlay.is_ready());
        assert!(!SetupStage::RebuildNeeded.is_ready());
        for s in SetupStage::ALL {
            assert!(!s.label().is_empty());
            assert!(!s.action().label().is_empty());
        }
    }

    #[test]
    fn every_check_badge_names_its_stage() {
        for b in [
            CheckBadge::Unknown,
            CheckBadge::Checking,
            CheckBadge::Ready,
            CheckBadge::NeedsDump,
            CheckBadge::NeedsLift,
            CheckBadge::NeedsRenderer,
            CheckBadge::NeedsGame,
            CheckBadge::NeedsRebuild,
        ] {
            assert!(!b.text().is_empty());
            assert_eq!(b.stage().action(), b.stage().action());
        }
        assert_eq!(CheckBadge::Ready.stage(), SetupStage::ReadyToPlay);
        assert_eq!(CheckBadge::NeedsRebuild.stage(), SetupStage::RebuildNeeded);
        assert!(!CheckBadge::Ready.is_actionable());
        assert!(CheckBadge::NeedsDump.is_actionable());
    }

    #[test]
    fn the_big_button_follows_the_stage() {
        let mut m = LauncherModel::new();
        assert_eq!(m.primary_label(), "Choose my game folder...");
        assert!(m.primary_enabled());
        assert_eq!(m.on_primary(), Some(ActionRequest::PickFolder));
        m.missing_work = true;
        assert_eq!(m.primary_label(), "Choose native game folder...");
        assert_eq!(m.on_primary(), Some(ActionRequest::PickWork));
        m.missing_work = false;

        m.set_game_folder("/games/dusk", FolderFrom::Chosen);
        assert_eq!(m.folder_from, FolderFrom::Chosen);
        assert_eq!(m.stage, SetupStage::Lift);
        // Conversion takes priority once a valid unconverted dump is selected.
        assert_eq!(m.primary_label(), "Convert my game");
        assert_eq!(m.on_primary(), Some(ActionRequest::Build { step: BuildStep::Scan, older_processor: false }));

        m.convert_offered = false;
        assert_eq!(m.primary_label(), "Lift my game");
        // Resuming an interrupted conversion in a converter bundle stays on Convert my game.
        m.convert_offered = true;
        for stage in [SetupStage::BuildRenderer, SetupStage::BuildGame] {
            m.stage = stage;
            assert_eq!(m.primary_label(), "Convert my game");
        }
        // A fresh release bundle whose game/ dir has not been created yet still offers Convert.
        let mut fresh = LauncherModel::new();
        fresh.convert_offered = true;
        fresh.work_check = FolderCheck::Good("Valid".to_string());
        fresh.apply_check(CheckBadge::NeedsLift);
        assert_eq!(fresh.game_folder, None);
        assert_eq!(fresh.primary_action(), PrimaryAction::Convert);
        assert_eq!(fresh.primary_label(), "Convert my game");
        m.convert_offered = false;
        m.stage = SetupStage::Lift;
        m.finish(true, "Lifted", "");
        assert_eq!(m.stage, SetupStage::BuildRenderer);
        assert_eq!(m.primary_label(), "Build the renderer");
        m.finish(true, "Renderer built", "");
        assert_eq!(m.stage, SetupStage::BuildGame);
        m.finish(true, "Game built", "");
        assert_eq!(m.stage, SetupStage::ReadyToPlay);
        assert_eq!(m.check, CheckBadge::Ready);
        assert_eq!(m.primary_label(), "Play");
        assert_eq!(m.on_primary(), Some(ActionRequest::Play));
    }

    #[test]
    fn a_running_build_disables_the_button() {
        let mut m = LauncherModel::new();
        m.start_progress(10);
        assert!(m.running);
        assert!(!m.primary_enabled());
        assert_eq!(m.on_primary(), None);
        assert!(m.log.joined().contains("disabled"));
        assert!(m.can_cancel());
        assert_eq!(m.cancel_label(), "Cancel");
        assert!(m.begin_cancel());
        assert_eq!(m.cancel_label(), "Cancelling...");
        assert!(!m.begin_cancel());
        m.cancel_finished("Build");
        assert!(!m.running);
        assert!(!m.cancelling);
        assert!(!m.can_cancel());
        assert!(m.progress.is_none());
        assert_eq!(m.notice, "Build cancelled.");

        m.start_progress(10);
        m.finish(false, "Build stopped", "two files failed");
        assert!(!m.running);
        assert!(m.primary_enabled());
        assert_eq!(m.check, CheckBadge::Unknown);
        assert!(m.notice.contains("two files failed"));
    }

    #[test]
    fn progress_shows_percent_eta_and_step() {
        let mut p = Progress::new(10);
        assert_eq!(p.fraction(), 0.0);
        assert_eq!(p.percent(), 0);
        assert_eq!(p.format_eta(), "--:--");
        p.step = BuildStep::Compile;
        p.done = 3;
        p.elapsed = Duration::from_secs(30);
        assert_eq!(p.percent(), 30);
        assert_eq!(p.eta(), Some(Duration::from_secs(70)));
        assert_eq!(p.format_eta(), "1:10");
        assert_eq!(p.line(), "compile 3/10 - 30% - ETA 1:10");

        p.done = 10;
        assert_eq!(p.percent(), 100);
        assert_eq!(p.eta(), None);
        assert_eq!(p.format_eta(), "--:--");

        p.step = BuildStep::Failed;
        p.done = 7;
        p.detail = "compile failed".to_string();
        assert_eq!(p.line(), "failed compile failed 7/10");

        let mut q = Progress::new(0);
        q.done = 0;
        assert_eq!(q.fraction(), 0.0);
        assert_eq!(q.format_eta(), "--:--");
        assert_eq!(BuildStep::Scan.label(), "scan");
        assert_eq!(BuildStep::Link.label(), "link");
        assert_eq!(BuildStep::Done.label(), "done");
    }

    #[test]
    fn an_hour_long_eta_keeps_the_hours() {
        let mut p = Progress::new(100);
        p.done = 1;
        p.elapsed = Duration::from_secs(60);
        assert_eq!(p.format_eta(), "1:39:00");
    }

    #[test]
    fn the_log_keeps_the_last_lines() {
        let mut log = LogBuffer::with_cap(3);
        log.push("one");
        log.push("two\nthree\r\nfour");
        assert_eq!(log.len(), 3);
        assert_eq!(log.joined(), "two\nthree\nfour");
        log.push("  ");
        assert_eq!(log.len(), 3);
        assert_eq!(log.iter().last().unwrap(), "four");
    }

    #[test]
    fn the_status_box_composes_the_launchers_lines() {
        let mut m = LauncherModel::new();
        m.apply_check(CheckBadge::NeedsDump);
        let lines = m.status_lines();
        assert_eq!(lines[0], "Setup needed - Set up game and build folders");
        assert_eq!(lines[1], "Game: not found yet");
        assert!(lines[2].starts_with("Online: no package selected (optional)"));

        m.standin = WayOption { available: true, usable: true, note: String::new(), detail: String::new() };
        assert!(m.choose_way(Way::Standin));
        assert_eq!(m.way, Way::Standin);
        assert_eq!(m.online_line(), "Online: offline, with the local stub this PC runs.");
        m.package = WayOption {
            available: true,
            usable: false,
            note: "key missing".to_string(),
            detail: "Online: no pass in the package".to_string(),
        };
        assert!(!m.choose_way(Way::Package));
        assert!(m.log.joined().contains("cannot be chosen"));
        assert_eq!(m.way, Way::Standin);
        assert_eq!(Way::from_str("package"), Way::Package);
        assert_eq!(Way::from_str("nonsense"), Way::None);
    }

    #[test]
    fn bot_match_and_running_are_recorded() {
        let mut m = LauncherModel::new();
        assert!(m.set_bot_match(true));
        assert!(m.bot_match);
        assert!(m.log.joined().contains("Bot Match switched on"));
        m.set_running(true);
        assert!(m.log.joined().contains("game: running"));
    }

    #[test]
    fn stop_button_tracks_running_game_and_close_on_play_defaults_off() {
        let mut m = LauncherModel::new();
        assert!(m.secondary_stop().is_none());
        m.set_running(true);
        assert_eq!(m.secondary_stop(), Some(("stop-game", "Stop", ActionRequest::StopGame)));
        assert!(!m.primary_enabled());
        assert!(m.begin_stop_game());
        assert_eq!(m.secondary_stop(), Some(("stop-game", "Stopping...", ActionRequest::StopGame)));
        assert!(!m.begin_stop_game());
        m.set_running(false);
        assert!(m.secondary_stop().is_none());

        let mut o = OptionsModel::new();
        assert!(!o.knob("AG_CLOSE_ON_PLAY"));
        assert!(o.set_knob("AG_CLOSE_ON_PLAY", true));
        let out = o.save().unwrap();
        assert_eq!(out.launcher.knobs, vec![("AG_CLOSE_ON_PLAY", true)]);
    }

    #[test]
    fn the_advanced_tab_switches_cover_preferences_and_experimental() {
        assert_eq!(ADV_KNOBS.len(), 69);
        let prefs: Vec<_> = ADV_KNOBS.iter().filter(|k| !k.experimental).collect();
        let experimental: Vec<_> = ADV_KNOBS.iter().filter(|k| k.experimental).collect();
        assert_eq!(
            prefs.iter().map(|k| k.key).collect::<Vec<_>>(),
            vec!["AG_FAST", "HOS_RENDER_MAX_H", "RX_VK_PRECOMPILE", "RX_VK_NO_WARM_LIBRARIES", "AG_CLOSE_ON_PLAY", "AG_LAUNCHER_CONSOLE", "AG_GAME_CONSOLE", "AG_START_DIRECT"]
        );
        assert_eq!(experimental.len(), 61);
        if cfg!(windows) {
            assert!(adv_knob("AG_LAUNCHER_CONSOLE").unwrap().visible());
            assert!(adv_knob("AG_GAME_CONSOLE").unwrap().visible());
        } else {
            assert!(!adv_knob("AG_LAUNCHER_CONSOLE").unwrap().visible());
            assert!(!adv_knob("AG_GAME_CONSOLE").unwrap().visible());
            assert!(adv_knob("AG_CLOSE_ON_PLAY").unwrap().visible());
        }
        let keys: std::collections::HashSet<_> = ADV_KNOBS.iter().map(|k| k.key).collect();
        assert_eq!(keys.len(), ADV_KNOBS.len());
        // The ultrawide pair and lift-only knobs must stay absent from Advanced runtime switches.
        assert!(adv_knob("RX_VK_MOVIE_BOX").is_none());
        assert!(adv_knob("RX_VK_UI_EDGE_FILL").is_none());
        assert!(adv_knob("AFTERGLOW_TBI").is_none());
        for knob in ADV_KNOBS.iter() {
            assert!(adv_knob(knob.key).is_some(), "{}", knob.key);
            assert!(!knob.name.is_empty() && !knob.help.is_empty(), "{}", knob.key);
            assert!(!knob.on_value.is_empty(), "{}", knob.key);
            assert!(
                knob.key.starts_with("HOS_") || knob.key.starts_with("RX_VK_") || knob.key.starts_with("RX_DEFERRED_") || knob.key.starts_with("AG_"),
                "{}",
                knob.key
            );
            assert!(knob.is_active(knob.on_value), "{}", knob.key);
            assert_eq!(knob.is_active(""), knob.default_on, "{}", knob.key);
            assert!(!knob.is_active("0"), "{}", knob.key);
        }
        assert_eq!(
            ADV_KNOBS.iter().filter(|k| k.default_on).map(|k| k.key).collect::<Vec<_>>(),
            vec![
                "AG_FAST",
                "HOS_RENDER_MAX_H",
                "RX_VK_MIRROR_TABLE",
                "RX_DEFERRED_SKIP",
                "RX_VK_VIEW_FLAT",
                "RX_VK_BARRIER_FASTPATH",
                "RX_VK_VW_FAST",
                "RX_VK_SUBMITTED_PAGE_CACHE",
                "RX_VK_UB_NO_UPDATES_FAST",
                "RX_VK_TEX_POOL",
                "RX_VK_GLOBAL_GROUP",
                "RX_VK_DEPTH_LESS",
                "HOS_FAST_MEMOPS",
                "HOS_FAST_TOWLOWER",
            ]
        );
        assert_eq!(adv_knob("HOS_FIX_A62").map(|k| k.on_value), Some("5"));
        assert_eq!(adv_knob("RX_VK_SUBMITTED_PAGE_CACHE").map(|k| k.on_value), Some("2"));
        assert!(adv_knob("RX_VK_SUBMITTED_PAGE_CACHE").unwrap().is_active("1"));
        assert!(adv_knob("RX_VK_SUBMITTED_PAGE_CACHE").unwrap().is_active("2"));
        assert!(!adv_knob("RX_VK_MIRROR").unwrap().is_active("1"));
        assert!(adv_knob("RX_VK_MIRROR").unwrap().is_active("2"));
        assert!(!adv_knob("RX_VK_PARALLEL_BUFFERS").unwrap().is_active("1"));
        assert!(adv_knob("RX_VK_PARALLEL_BUFFERS").unwrap().is_active("4"));
        assert!(!adv_knob("HOS_GX_WORKERS").unwrap().is_active("5"));
        assert!(adv_knob("HOS_GX_WORKERS").unwrap().is_active("8"));
        assert!(adv_knob("HOS_PHASE_SOUND").unwrap().is_active("89"));
        let max_h = adv_knob("HOS_RENDER_MAX_H").unwrap();
        assert!(max_h.is_active_with_ini("", None));
        assert!(max_h.is_active_with_ini("", Some(1080)));
        assert!(max_h.is_active_with_ini("", Some(1440)));
        assert!(max_h.is_active_with_ini("", Some(2160)));
        assert!(max_h.is_active_with_ini("", Some(4320)));
        assert!(!max_h.is_active_with_ini("0", Some(2160)));
        assert!(max_h.is_active_with_ini("2160", None));
        // A fresh model shows each switch at its default (on for default_on knobs).
        let o = OptionsModel::new();
        for knob in ADV_KNOBS.iter() {
            assert_eq!(o.knob(knob.key), knob.default_on, "{}", knob.key);
        }
    }

    #[test]
    fn default_on_switches_read_absent_as_on_and_reset_to_on() {
        let mut o = OptionsModel::new();
        for knob in ADV_KNOBS.iter().filter(|k| k.default_on) {
            assert!(o.knob(knob.key), "{}", knob.key);
            assert!(o.set_knob(knob.key, false), "{}", knob.key);
            assert!(!o.knob(knob.key), "{}", knob.key);
            assert!(o.set_knob(knob.key, true), "{}", knob.key);
            assert!(o.knob(knob.key), "{}", knob.key);
        }
        assert!(o.set_knob("RX_VK_MIRROR_TABLE", false));
        assert!(o.is_dirty());
        o.reset();
        assert!(o.knob("RX_VK_MIRROR_TABLE"));
        let off = o.launcher_changes();
        assert!(off.is_empty(), "{off:?}");
    }

    #[test]
    fn the_launcher_settings_are_staged_until_they_are_saved() {
        let mut o = OptionsModel::new();
        assert!(!o.is_dirty());
        assert!(!o.set_bot_match(false)); // (already off)
        assert!(o.set_bot_match(true));
        assert!(o.set_online_package(Some(PathBuf::from("/pkg"))));
        assert!(o.set_online_use(true));
        assert!(o.set_knob("RX_VK_PRECOMPILE", true));
        assert!(o.is_dirty());
        assert_eq!(
            o.dirty_rows(),
            vec!["Bot Match", "Online package", "Sign in with the package", "Precompile shaders"]
        );
        let saved = o.save().unwrap();
        assert!(saved.ini.is_empty());
        assert_eq!(
            saved.launcher,
            LauncherChanges {
                bot_match: Some(true),
                online: Some((Some(PathBuf::from("/pkg")), true)),
                local_server: None,
                launch_args: None,
                auto_update: None,
                update_channel: None,
                knobs: vec![("RX_VK_PRECOMPILE", true)],
            }
        );
        assert!(!o.is_dirty());
        // Saving again writes nothing: the model now holds what the files do.
        assert_eq!(o.save(), Err(SaveError::NothingChanged));

        // The files a start reads come back through adopt_launcher/adopt_knob.
        let mut o = OptionsModel::new();
        o.adopt_launcher(true, Some(PathBuf::from("/pkg")), false);
        o.adopt_local_server(false);
        o.adopt_launch_args("gamemoderun".to_string());
        o.adopt_knob("RX_VK_MIRROR", true);
        assert!(!o.is_dirty());
        assert!(o.bot_match());
        assert_eq!(o.online_package(), Some(&PathBuf::from("/pkg")));
        assert!(!o.online_use());
        assert!(!o.local_server());
        assert_eq!(o.launch_args(), "gamemoderun");
        assert!(o.knob("RX_VK_MIRROR"));

        // Reset restores defaults (local_server back on).
        o.reset();
        assert!(o.is_dirty());
        assert_eq!(
            o.launcher_changes(),
            LauncherChanges {
                bot_match: Some(false),
                online: Some((None, false)),
                local_server: Some(true),
                launch_args: Some(String::new()),
                auto_update: None,
                update_channel: None,
                knobs: vec![("RX_VK_MIRROR", false)],
            }
        );
        // ... and a save while the game runs is still refused.
        o.running = true;
        assert_eq!(o.save(), Err(SaveError::GameRunning));
    }

    #[test]
    fn direct_online_is_staged_and_saves_only_what_changed() {
        let mut file = crate::ini::Ini::parse("online=real\nonline_frontdoor=127.0.0.1:18443 \nonline_ca=/a/ca.der\n");
        let mut o = OptionsModel::new();
        o.adopt_direct(DirectOnline::from_ini(&file));
        assert!(!o.is_dirty());
        assert!(o.direct().on);
        assert_eq!(o.direct().texts, ["127.0.0.1:18443", "/a/ca.der", "", ""]);

        o.set_direct_on(false);
        o.set_direct_text(1, "").unwrap();
        o.set_direct_text(2, " /a/ticket.txt ").unwrap();
        assert!(o.set_direct_text(3, "/a\n/b").is_err());
        assert!(o.set_direct_text(3, &"x".repeat(512)).is_err());
        assert_eq!(o.dirty_rows(), vec!["Direct online", "Server CA", "Ticket file"]);
        let saved = o.save().unwrap();
        assert_eq!(
            saved.direct,
            vec![("online", None), ("online_ca", None), ("online_console", Some("/a/ticket.txt".to_string()))]
        );
        assert!(saved.ini.is_empty() && saved.launcher.is_empty());
        assert!(!o.is_dirty());

        // Any value but real is off, as the game reads it.
        file.set("online", "yes");
        assert!(!DirectOnline::from_ini(&file).on);
        o.reset();
        assert_eq!(*o.direct(), DirectOnline::default());
        assert!(o.is_dirty());
    }

    #[test]
    fn the_log_drawer_opens_for_a_failure_once_per_run() {
        let mut panel = LogPanel::new();
        assert!(!panel.expanded);
        assert!(panel.toggle());
        assert!(!panel.toggle());
        // A failure opens the drawer, and says so once.
        assert!(panel.failed());
        assert!(panel.expanded);
        assert!(!panel.failed()); // (same run: the player's close is kept)
        panel.toggle();
        assert!(!panel.expanded);
        assert!(!panel.failed());
        assert!(!panel.expanded);
        // The next run's failure is a new one, and opens the drawer again.
        panel.run_started();
        assert!(panel.failed());
        assert!(panel.expanded);
    }

    #[test]
    fn the_options_table_covers_the_insert_menu() {
        assert_eq!(OPTIONS_ROWS.len(), 32);
        let count = |tab: OptionsTab| OPTIONS_ROWS.iter().filter(|r| r.tab == tab).count();
        assert_eq!(count(OptionsTab::Graphics), 21);
        assert_eq!(count(OptionsTab::Gameplay), 2);
        assert_eq!(count(OptionsTab::Controls), 9);
        assert_eq!(OptionsTab::ALL.len(), 5);
        for (i, t) in OptionsTab::ALL.iter().enumerate() {
            assert_eq!(t.index(), i);
            assert!(!t.title().is_empty());
        }

        let mut names = std::collections::BTreeSet::new();
        let mut keys = std::collections::BTreeSet::new();
        for r in OPTIONS_ROWS.iter() {
            assert!(names.insert(r.name), "duplicate row {}", r.name);
            assert!(r.lo <= r.hi, "{}: lo {} > hi {}", r.name, r.lo, r.hi);
            assert!(r.step > 0, "{}: step 0", r.name);
            assert!(!r.help.is_empty(), "{}: no help line", r.name);
            if r.kind == RowKind::Page {
                assert!(r.key.is_empty());
            } else {
                assert!(keys.insert(r.key), "duplicate key {}", r.key);
                assert!(!r.key.is_empty(), "{}: no ini key", r.name);
                assert!((r.default - r.lo) % r.step == 0, "{}: default off its steps", r.name);
            }
            if let RowKind::Choice(list) = r.kind {
                let n = (r.hi - r.lo + 1) as usize;
                assert_eq!(list.len(), n, "{}: {} names for {} values", r.name, list.len(), n);
            }
            if let Some(need) = r.needs {
                assert!(OptionsModel::index_of(need).is_some(), "{}: unknown need {need}", r.name);
            }
        }
        assert_eq!(OptionsModel::rows().len(), OPTIONS_ROWS.len());

        // The rows the launcher's brief names, with the game's own ranges.
        for (name, lo, hi, step) in [
            ("Quality preset", 0, 5, 1),
            ("Frame generation", 0, 8, 1),
            ("FPS limit", 0, 500, 1),
            ("Render scale", 25, 100, 5),
            ("Sharpness", 0, 100, 10),
            ("Ultrawide", -1, 2, 1),
            ("Mouse sensitivity", 10, 500, 10),
            ("A/B swap in menus", 0, 1, 1),
            ("Controller type", 0, 3, 1),
        ] {
            let r = row(name);
            assert_eq!((r.lo, r.hi, r.step), (lo, hi, step), "{name}");
        }
        assert_eq!(row("Frame pacing").needs, Some("Frame generation"));
    }

    #[test]
    fn the_options_editor_clamps_steps_and_names() {
        let mut o = OptionsModel::new();
        assert_eq!(o.value("FPS limit"), Some(60));
        assert_eq!(o.text(row("FPS limit")), "60");
        assert!(o.set("FPS limit", 999));
        assert_eq!(o.value("FPS limit"), Some(500));
        assert_eq!(o.text(row("FPS limit")), "500");
        assert!(!o.set("FPS limit", 500));
        assert!(o.set("FPS limit", 0));
        assert_eq!(o.text(row("FPS limit")), "Off");
        assert!(o.set("FPS limit", 75));
        assert_eq!(o.text(row("FPS limit")), "75");

        // Render scale moves in fives from 25: 27 is not a step.
        assert!(o.set("Render scale", 27));
        assert_eq!(o.value("Render scale"), Some(25));
        assert_eq!(o.text(row("Render scale")), "25%");
        assert!(o.bump("Render scale", 1));
        assert_eq!(o.value("Render scale"), Some(30));

        // Ultrawide starts at Auto (-1) and names its four values.
        assert_eq!(o.text(row("Ultrawide")), "Auto");
        assert!(o.bump("Ultrawide", 1));
        assert_eq!(o.text(row("Ultrawide")), "Off (16:9, restart)");

        // Frame generation never stores 1 (the game jumps from Off to 2x).
        assert!(o.set("Frame generation", 1));
        assert_eq!(o.value("Frame generation"), Some(2));
        assert_eq!(o.text(row("Frame generation")), "2x");

        assert_eq!(o.text(row("Mouse sensitivity")), "1.00");
        assert!(o.bump("Mouse sensitivity", 1));
        assert_eq!(o.text(row("Mouse sensitivity")), "1.10");
        assert_eq!(o.text(row("GPU device")), "Auto");
        assert!(o.set("GPU device", 2));
        assert_eq!(o.text(row("GPU device")), "1: Device 1");
        o.set_gpu_names(Some(vec!["RX 6900 XT".to_string()]));
        assert_eq!(o.value("GPU device"), Some(0));
        assert_eq!(o.text(row("GPU device")), "Auto");
        assert!(o.set("GPU device", 5));
        assert_eq!(o.value("GPU device"), Some(1));
        assert_eq!(o.text(row("GPU device")), "0: RX 6900 XT");
        assert_eq!(o.text(row("Display backend")), "Auto");
        assert!(o.set("Display backend", 9));
        assert_eq!(o.value("Display backend"), Some(2));
        assert_eq!(o.text(row("Display backend")), "X11");
        assert_eq!(row_available(row("Display backend")), cfg!(target_os = "linux"));
        assert!(row_available(row("Resolution")));
        assert_eq!(o.text(row("Resolution")), "Default");
        assert!(!o.set("Controls", 1), "the page row holds no value");
        assert!(!o.bump("Controls", 1));
        assert_eq!(o.text(row("Controls")), "");
    }

    #[test]
    fn the_editor_draws_twelve_switches_and_sixteen_dropdowns() {
        let switches: Vec<&str> = OPTIONS_ROWS.iter().filter(|r| is_switch(r)).map(|r| r.name).collect();
        let dropdowns = OPTIONS_ROWS.iter().filter(|r| is_dropdown(r)).count();
        let sliders = OPTIONS_ROWS.iter().filter(|r| matches!(r.kind, RowKind::Percent | RowKind::Scale)).count();
        let pages = OPTIONS_ROWS.iter().filter(|r| r.kind == RowKind::Page).count();
        assert_eq!(switches.len(), 12, "{switches:?}");
        assert_eq!(dropdowns, 16);
        assert!(switches.contains(&"A/B swap in menus"));
        assert_eq!(sliders, 3);
        assert_eq!(pages, 1);
        assert_eq!(switches.len() + dropdowns + sliders + pages, OPTIONS_ROWS.len());
        // the named two-choice rows show their own labels, so they are dropdowns
        for name in ["Handheld profile", "Game speed", "Mouse camera"] {
            assert!(is_dropdown(row(name)), "{name}");
        }
        assert!(!is_dropdown(row("Frame pacing")) && is_switch(row("Frame pacing")));
        assert!(!is_dropdown(row("Render scale")));
    }

    #[test]
    fn a_row_whose_need_is_off_is_dimmed() {
        let mut o = OptionsModel::new();
        assert_eq!(o.value("Frame generation"), Some(0));
        assert!(!o.enabled(row("Frame pacing")));
        o.set("Frame generation", 2);
        assert!(o.enabled(row("Frame pacing")));
        o.set("Frame generation", 0);
        assert!(!o.enabled(row("Frame pacing")));
        assert!(o.enabled(row("FPS limit")));
    }

    #[test]
    fn saving_reports_the_changed_keys_and_refuses_while_running() {
        let mut o = OptionsModel::new();
        assert!(!o.is_dirty());
        assert_eq!(o.save(), Err(SaveError::NothingChanged));
        o.set("FPS limit", 75);
        o.set("Reverb", 0);
        assert!(o.is_dirty());
        assert_eq!(o.dirty_rows(), vec!["FPS limit", "Reverb"]);
        o.running = true;
        assert_eq!(o.save(), Err(SaveError::GameRunning));
        o.running = false;
        let saved = o.save().unwrap();
        assert_eq!(
            saved.ini,
            vec![
                IniChange { key: "fps_limit", value: 75, remove: false },
                IniChange { key: "reverb", value: 0, remove: false },
            ]
        );
        assert!(saved.launcher.is_empty());
        assert!(!o.is_dirty());
        assert!(o.save().is_err());

        // reset() puts the values back to their defaults but leaves `saved` at
        // what was last written, so the model is dirty until it is saved again.
        o.reset();
        assert_eq!(o.value("FPS limit"), Some(60));
        assert!(o.is_dirty());
        assert_eq!(
            o.save().unwrap().ini,
            vec![
                IniChange { key: "fps_limit", value: 60, remove: false },
                IniChange { key: "reverb", value: 1, remove: false },
            ]
        );
        assert!(!o.is_dirty());

        // The keys are the labels', lowercased (vk_menu.cpp's ini_key), and
        // Ultrawide at Auto is written by removing the key.
        o.set("Present mode", 2);
        o.set("Ultrawide", -1);
        let changed = o.save().unwrap().ini;
        assert_eq!(changed, vec![IniChange { key: "present_mode", value: 2, remove: false }]);
        // Auto is the default, so first write a real value, then go back to Auto.
        o.set("Ultrawide", 0);
        assert_eq!(o.save().unwrap().ini, vec![IniChange { key: "ultrawide", value: 0, remove: false }]);
        o.set("Ultrawide", -1);
        assert_eq!(o.save().unwrap().ini, vec![IniChange { key: "ultrawide", value: -1, remove: true }]);
    }

    #[test]
    fn a_preset_sets_the_rows_the_game_sets() {
        let mut o = OptionsModel::new();
        o.apply_preset(1);
        assert_eq!(o.value("Upscaling"), Some(2));
        assert_eq!(o.value("Sharpness"), Some(50));
        assert_eq!(o.value("Frame generation"), Some(2));
        assert_eq!(o.value("Frame pacing"), Some(1));
        assert_eq!(o.value("Game speed"), Some(1));
        assert!(o.enabled(row("Frame pacing")));
        o.apply_preset(5);
        assert_eq!(o.value("Sharpness"), Some(40));
        assert_eq!(o.value("Frame generation"), Some(3));
        o.apply_preset(0);
        assert_eq!(o.value("Frame generation"), Some(3), "Custom leaves the rows alone");
    }

    #[test]
    fn the_controller_check_keeps_the_last_three_presses() {
        let mut m = PadCheckModel::new();
        assert_eq!(m.live_text(), "Looking for controllers...\nPress buttons and move the sticks: below is what the game would read. A controller plugged in or switched on now shows within a second or two.\n\nPressed now: (nothing)\nLeft stick: +0.00 +0.00     Camera stick: +0.00 +0.00\nLast presses: (none yet)");
        assert!(m.tick(PadSnapshot::default()).is_empty(), "nothing is logged before the check starts");
        m.start();
        let mut snap = PadSnapshot { xinput: vec![0], sdl: "SDL: not started".to_string(), ..PadSnapshot::default() };
        let lines = m.tick(snap.clone());
        assert_eq!(lines, vec!["pad check: XInput 0 connected"]);
        assert!(m.live_text().contains("XInput 0 connected"));

        for b in ["A", "B", "X", "Y"] {
            snap.buttons = vec![b.to_string()];
            m.tick(snap.clone());
        }
        assert_eq!(m.press_count(), 4);
        let last: Vec<&String> = m.last_presses().collect();
        assert_eq!(last, vec!["Y", "X", "B"]);
        assert!(m.live_text().contains("Last presses: Y;  X;  B"));

        snap.left = (0.5, 0.0);
        let lines = m.tick(snap.clone());
        assert!(lines.contains(&"pad check: left stick moved".to_string()));
        snap.left = (0.0, 0.0);
        m.tick(snap.clone());
        snap.left = (0.2, 0.0);
        let lines = m.tick(snap.clone());
        assert!(lines.is_empty(), "the stick only logs its first move");

        let quiet = PadSnapshot { xinput: vec![], sdl: "SDL: not started".to_string(), ..PadSnapshot::default() };
        let lines = m.tick(quiet);
        assert_eq!(lines, vec!["pad check: XInput 0 disconnected"]);
        assert!(m.head_text(false).contains("the defaults"));
        assert!(m.head_text(true).contains("afterglow_options.ini"));
        assert!(m.foot_text().contains("Insert menu"));
    }

    #[test]
    fn the_controller_check_stops_logging_presses_after_forty() {
        let mut m = PadCheckModel::new();
        m.start();
        let mut snap = PadSnapshot::default();
        let mut lines = Vec::new();
        for i in 0..45 {
            snap.buttons = vec![format!("B{i}")];
            lines.extend(m.tick(snap.clone()));
        }
        assert!(lines.contains(&"pad check: (more presses not logged)".to_string()));
        assert_eq!(lines.iter().filter(|l| l.starts_with("pad check: press")).count(), 40);
    }

    #[test]
    fn a_pad_summary_matches_the_windows_wording() {
        let none = PadSnapshot { sdl: "SDL: 1 controller(s) (DualSense)".to_string(), ..PadSnapshot::default() };
        assert_eq!(
            none.summary(),
            "No controller found (XInput: none, SDL: 1 controller(s) (DualSense))."
        );
        let one = PadSnapshot {
            xinput: vec![0],
            sdl_pads: vec!["DualSense".to_string()],
            sdl: "SDL: 1 controller(s) (DualSense)".to_string(),
            ..PadSnapshot::default()
        };
        assert_eq!(one.summary(), "XInput 0 connected, SDL: 1 controller(s) (DualSense)");
        assert_eq!(one.pad_names(), vec!["XInput 0".to_string(), "DualSense".to_string()]);
        assert!(one.found());
        assert_eq!(PadSnapshot::axis(-0.5), "-0.50");
    }

    #[test]
    fn the_test_hooks_parse_and_drive_the_button() {
        assert_eq!(UiTestMode::parse("--test-click"), Some(UiTestMode::Click));
        assert_eq!(UiTestMode::parse("--test-collect"), Some(UiTestMode::Collect));
        assert_eq!(UiTestMode::parse("--test-pads"), Some(UiTestMode::Pads));
        assert_eq!(UiTestMode::parse("--test-online=standin"), Some(UiTestMode::OnlineStandin));
        assert_eq!(UiTestMode::parse("--test-online=package"), Some(UiTestMode::OnlinePackage));
        assert_eq!(UiTestMode::parse("--play"), None);
        for m in [
            UiTestMode::Click,
            UiTestMode::Collect,
            UiTestMode::Pads,
            UiTestMode::OnlineStandin,
            UiTestMode::OnlinePackage,
        ] {
            assert_eq!(UiTestMode::parse(m.as_flag()), Some(m));
        }

        let mut l = LauncherModel::new();
        let out = l.run_test(UiTestMode::Click);
        assert_eq!(out, vec!["window button: Choose my game folder... (PickFolder)"]);

        let mut l = LauncherModel::new();
        l.standin = WayOption { available: true, usable: true, note: String::new(), detail: String::new() };
        let out = l.run_test(UiTestMode::OnlineStandin);
        assert_eq!(out[0], "window online: standin (chosen)");
        assert_eq!(l.way, Way::Standin);

        let mut l = LauncherModel::new();
        let out = l.run_test(UiTestMode::OnlinePackage);
        assert_eq!(out[0], "window online: package cannot be chosen");

        let mut l = LauncherModel::new();
        assert_eq!(l.run_test(UiTestMode::Collect), vec!["window button: Collect my logs"]);
        assert_eq!(l.run_test(UiTestMode::Pads), vec!["window button: Test my controller"]);

        let mut l = LauncherModel::new();
        l.start_progress(4);
        let out = l.run_test(UiTestMode::Click);
        assert_eq!(out, vec!["window button: disabled, the test ends"]);
    }

    #[test]
    fn the_null_backends_say_what_is_missing() {
        let mut null = NullBackends;
        assert_eq!(null.check(), CheckBadge::Unknown);
        assert_eq!(null.prepare(), Err(BACKEND_MISSING.to_string()));
        assert_eq!(null.start(), Err(BACKEND_MISSING.to_string()));
        assert_eq!(null.collect(), Err(BACKEND_MISSING.to_string()));
        assert!(null.pick().is_none());
        assert!(!null.snapshot().found());
        let mut sink = Vec::new();
        let mut s = TestSink(&mut sink);
        assert!(null.build(&ActionRequest::Play, &mut s).is_err());
        assert_eq!(sink, vec![BACKEND_MISSING.to_string()]);
    }

    struct TestSink<'a>(&'a mut Vec<String>);
    impl ProgressSink for TestSink<'_> {
        fn log(&mut self, line: &str) {
            self.0.push(line.to_string());
        }
        fn progress(&mut self, step: BuildStep, done: u64, total: u64, _elapsed: Duration) {
            self.0.push(format!("{} {done}/{total}", step.label()));
        }
    }

    #[test]
    fn progress_reports_reach_the_model() {
        let mut m = LauncherModel::new();
        m.start_progress(8);
        m.report(BuildStep::Compile, 2, 8, Duration::from_secs(10));
        let p = m.progress.clone().unwrap();
        assert_eq!(p.percent(), 25);
        assert_eq!(p.format_eta(), "0:30");
        assert_eq!(m.status_lines()[0], "compile 2/8 - 25% - ETA 0:30");
        // finish() only advances from a build stage, so enter one first.
        m.stage = SetupStage::Lift;
        m.finish(true, "Built", "8 files");
        assert!(m.progress.is_none());
        assert_eq!(m.stage, SetupStage::BuildRenderer);
        assert_eq!(m.check, CheckBadge::NeedsRenderer);
    }

    #[test]
    fn weighted_progress_overrides_math_and_elapsed_ticks_do_not_spam_log() {
        let mut m = LauncherModel::new();
        m.start_progress(55);
        let n0 = m.log.len();
        m.report_with(BuildStep::Compile, 2, 55, Some(28), Some(90.0), Duration::from_secs(12));
        let n1 = m.log.len();
        assert_eq!(n1, n0 + 1);
        let p = m.progress.clone().unwrap();
        assert_eq!(p.percent(), 28);
        assert_eq!(p.format_eta(), "1:30");
        assert_eq!(p.line(), "compile 2/55 - 28% - ETA 1:30");
        // Elapsed-only tick with identical (step, done, total) must not append duplicate log lines.
        m.report_with(BuildStep::Compile, 2, 55, Some(28), Some(90.0), Duration::from_secs(13));
        assert_eq!(m.log.len(), n1);
        assert_eq!(m.progress.as_ref().unwrap().elapsed, Duration::from_secs(13));
    }

    #[test]
    fn control_rows_match_options_model_and_save_binding_changes() {
        assert_eq!(CONTROL_ROWS.len(), crate::options_model::KEY_BUTTON_COUNT);
        for (i, row) in CONTROL_ROWS.iter().enumerate() {
            if i < 4 {
                assert!(row.default_pad.is_none() && row.pad_key.is_none(), "{}", row.name);
            } else if i < 16 {
                let (_, def_pad) = crate::options_model::PAD_BUTTONS.iter().find(|(k, _)| *k == row.key).expect("pad");
                assert_eq!(row.default_pad, Some(*def_pad));
                assert_eq!(row.pad_key.unwrap(), format!("pad_{}", row.key));
            } else {
                assert!(row.default_pad.is_none() && row.pad_key.is_none());
            }
            let (_, def_key) = crate::options_model::KEY_BUTTONS.iter().find(|(k, _)| *k == row.key).expect("key");
            assert_eq!(row.default_keys, *def_key);
            assert_eq!(row.key_key, format!("key_{}", row.key));
        }

        let mut o = OptionsModel::new();
        assert_eq!(o.value("A/B swap in menus"), Some(1)); // On by default
        assert!(is_switch(&OPTIONS_ROWS[OptionsModel::index_of("A/B swap in menus").unwrap()]));
        assert!(o.set("A/B swap in menus", 0));
        assert!(o.is_dirty());
        let saved = o.save().unwrap();
        assert_eq!(saved.ini, vec![IniChange { key: "menu_ab_swap", value: 0, remove: false }]);
        assert!(!o.is_dirty());

        // The face buttons' gamepad column is gone; their keys (E, Shift, Space, LMB) stay editable.
        assert!(!o.set_pad_binding(0, 16));
        for v in 0..=3 { assert!(!o.set_pad_binding(4, v), "{v}"); }
        assert_eq!(o.pad_binding(0), None);
        assert!(o.set_key_binding(0, 1, 0x26));
        assert!(o.set_key_binding(16, 1, 0x26)); // Move forward secondary = Up
        assert!(o.set_pad_binding(4, 12)); // L still binds a gamepad input
        let saved = o.save().unwrap();
        assert_eq!(
            saved.bindings,
            vec![("key_a", "69,38".to_string()), ("pad_l", "12".to_string()), ("key_move_up", "87,38".to_string())]
        );
        for k in ["pad_a", "pad_b", "pad_x", "pad_y"] {
            assert!(!saved.bindings.iter().any(|(key, _)| *key == k), "{k}");
        }

        // Reset to defaults clears the face pad inputs and restores the keys.
        assert!(o.set("A/B swap in menus", 1));
        assert!(o.reset_controls());
        assert_eq!(o.pad_binding(0), None);
        assert_eq!(o.pad_binding(4), Some(9));
        assert_eq!(o.key_binding(0), [69, 0]);
        assert_eq!(o.key_binding(16), [87, 0]);
        assert!(o.is_dirty());
    }

    fn update_plan() -> crate::updater::UpdatePlan {
        crate::updater::UpdatePlan {
            channel: crate::updater::Channel::Stable,
            version: "9.9.9".to_string(),
            tag: "v9.9.9".to_string(),
            commit: "0123456789abcdef0123456789abcdef01234567".to_string(),
            published_at: "2026-12-17T12:00:00Z".to_string(),
            asset_name: "afterglow-9.9.9-linux-x86_64.AppImage".to_string(),
            asset_url: "http://127.0.0.1:1/app.AppImage".to_string(),
            sha256: "0".repeat(64),
            notes: "notes".to_string(),
        }
    }

    #[test]
    fn options_model_stages_update_settings_until_saved() {
        let default = crate::updater::default_channel();
        let other = other_channel(default);
        let mut o = OptionsModel::new();
        assert!(!o.auto_update(), "AG_AUTO_UPDATE defaults off");
        assert_eq!(o.update_channel(), default);
        assert!(!o.is_dirty(), "a fresh model has nothing to save: {:?}", o.dirty_rows());
        assert!(!o.set_auto_update(false));
        assert!(!o.set_update_channel(default));
        assert!(o.set_auto_update(true));
        assert!(o.set_update_channel(other));
        assert!(o.is_dirty());
        assert_eq!(o.dirty_rows(), vec!["Check for updates on launch", "Update channel"]);
        assert_eq!(
            o.launcher_changes(),
            LauncherChanges {
                auto_update: Some(true),
                update_channel: Some(other),
                ..Default::default()
            }
        );
        // A running game refuses the save, keeping the staging.
        o.running = true;
        assert_eq!(o.save(), Err(SaveError::GameRunning));
        o.running = false;
        let saved = o.save().unwrap();
        assert_eq!(saved.launcher.auto_update, Some(true));
        assert_eq!(saved.launcher.update_channel, Some(other));
        assert!(!o.is_dirty());
        assert_eq!(o.save(), Err(SaveError::NothingChanged));

        // Adopt reads the values back from the env file without dirtying.
        let mut o = OptionsModel::new();
        o.adopt_auto_update(true);
        o.adopt_update_channel(other);
        assert!(!o.is_dirty());
        assert!(o.auto_update());
        assert_eq!(o.update_channel(), other);
        o.reset();
        assert!(!o.auto_update());
        assert_eq!(o.update_channel(), default);
    }

    #[test]
    fn nix_managed_reset_keeps_hidden_update_settings() {
        let other = other_channel(crate::updater::default_channel());
        let mut o = OptionsModel::new();
        o.adopt_nix_managed(true);
        o.adopt_auto_update(true);
        o.adopt_update_channel(other);
        o.reset();
        assert!(o.auto_update(), "Reset must not touch the hidden auto-update switch");
        assert_eq!(o.update_channel(), other);
        assert!(o.dirty_rows().is_empty(), "{:?}", o.dirty_rows());
    }

    #[test]
    fn launcher_model_update_transitions_and_install_guard() {
        let plan = update_plan();
        let mut m = LauncherModel::new();
        assert!(matches!(m.update, UpdateUiState::Idle));
        // The probe is passed in, so the assertions stay deterministic while other
        // tests spawn dummy game processes concurrently.
        assert!(m.install_blocked_for(false).is_none());
        assert!(m.install_blocked_for(true).is_some());

        assert!(m.begin_update_check());
        assert!(matches!(m.update, UpdateUiState::Checking));
        assert!(!m.begin_update_check(), "one check at a time");
        let line = m.apply_update_check(Ok(crate::updater::CheckOutcome::Available(plan.clone()))).unwrap();
        assert!(line.contains("9.9.9") && line.contains("available"), "{}", line);
        assert!(matches!(&m.update, UpdateUiState::Available(p) if *p == plan));

        // A failed check says so.
        let line = m.apply_update_check(Err("offline".to_string())).unwrap();
        assert!(line.contains("offline"), "{}", line);
        assert!(matches!(&m.update, UpdateUiState::Failed(e) if e == "offline"));

        // Unavailable carries the reason.
        let line = m
            .apply_update_check(Ok(crate::updater::CheckOutcome::Unavailable {
                version: "0.3.6-ccfe35d".to_string(),
                tag: "v0.3.6-ccfe35d".to_string(),
                reason: "no asset".to_string(),
            }))
            .unwrap();
        assert!(line.contains("no asset"), "{}", line);
        assert!(matches!(&m.update, UpdateUiState::Unavailable(s) if s.contains("no asset")));

        // Install is refused while the game or a job is running.
        m.running = true;
        assert!(m.install_blocked_reason(std::path::Path::new("no-game-here")).is_some());
        m.running = false;
        m.game_running = true;
        assert!(m.install_blocked_reason(std::path::Path::new("no-game-here")).is_some());
        m.game_running = false;
        assert!(m.install_blocked_for(false).is_none());

        m.begin_update_install(plan.clone());
        assert!(matches!(&m.update, UpdateUiState::Installing(p) if *p == plan));
        let line = m.apply_update_install_err("disk full".to_string());
        assert!(line.contains("disk full"), "{}", line);
        assert!(matches!(&m.update, UpdateUiState::InstallFailed { plan: p, error } if *p == plan && error == "disk full"));

        m.begin_update_install(plan.clone());
        let line = m.apply_update_install_ok(plan.clone(), 4096);
        assert!(line.contains("4096") && line.contains("restart"), "{}", line);
        assert!(matches!(&m.update, UpdateUiState::RestartReady(p) if *p == plan));
        // A late check answer does not overwrite the installed banner.
        assert!(m.apply_update_check(Err("late".to_string())).is_none());
        assert!(matches!(&m.update, UpdateUiState::RestartReady(_)));
        assert!(!m.begin_update_check(), "no check after the install");
    }

    #[test]
    fn prepare_shaders_is_disabled_until_ready_and_idle() {
        let mut m = LauncherModel::new();
        assert!(!m.can_prepare_shaders());
        m.check = CheckBadge::Ready;
        m.can_play = true;
        assert!(m.can_prepare_shaders());
        m.running = true;
        assert!(!m.can_prepare_shaders());
        m.running = false;
        m.game_running = true;
        assert!(!m.can_prepare_shaders());
        m.game_running = false;
        m.check = CheckBadge::NeedsRebuild;
        assert!(!m.can_prepare_shaders());
        m.check = CheckBadge::Checking;
        assert!(!m.can_prepare_shaders());
    }

    #[test]
    fn tune_row_says_the_state_and_offers_what_works() {
        use crate::tune::{Built, Status};
        let row = |built, profiles, blocked: Option<&str>, ready, busy| {
            let r = tune_row(&Status { built, profiles, blocked: blocked.map(str::to_string) }, ready, busy);
            (r.status, r.record, r.apply, r.reset)
        };
        assert_eq!(row(Built::Untuned, 0, None, true, false), ("Untuned".into(), true, false, false));
        assert_eq!(row(Built::Recording, 0, None, true, false), ("Recording (0 profile files)".into(), true, false, true));
        assert_eq!(row(Built::Recording, 1, None, true, false), ("Recording (1 profile file)".into(), true, true, true));
        assert_eq!(row(Built::Tuned, 2, None, true, false), ("PGO-tuned".into(), true, true, true));
        // nothing while the game or a job runs, or before the first conversion
        assert_eq!(row(Built::Recording, 2, None, true, true), ("Recording (2 profile files)".into(), false, false, false));
        let (status, record, apply, reset) = row(Built::Untuned, 0, None, false, false);
        assert!(status.contains("no finished game yet") && !record && !apply && !reset);
        // a setup without the tools can still go back
        let (status, record, apply, reset) = row(Built::Tuned, 1, Some("no tools"), true, false);
        assert_eq!((status.as_str(), record, apply, reset), ("PGO-tuned. Not available: no tools.", false, false, true));
    }

    #[test]
    fn finish_tuning_keeps_the_answer_on_screen() {
        let mut m = LauncherModel::new();
        m.start_progress(1);
        m.finish_tuning(true, "done");
        assert!(!m.running && m.progress.is_none());
        assert_eq!(m.notice, "Tuning: done");
        m.start_progress(1);
        m.finish_tuning(false, "no tools");
        assert!(!m.running);
        assert_eq!(m.progress.as_ref().unwrap().step, BuildStep::Failed);
        assert_eq!(m.notice, "Tuning: no tools");
    }

    #[test]
    fn start_shaders_shows_the_shaders_step_and_can_cancel() {
        let mut m = LauncherModel::new();
        m.check = CheckBadge::Ready;
        m.can_play = true;
        m.start_shaders();
        assert!(m.running && !m.game_running);
        assert_eq!(m.progress.as_ref().unwrap().step, BuildStep::Shaders);
        assert_eq!(m.progress.as_ref().unwrap().line(), "shaders 0/1000 - 0% - ETA --:--");
        assert!(m.can_cancel());
        assert_eq!(m.secondary_stop(), Some(("cancel-job", "Cancel", ActionRequest::Cancel)));
        assert!(!m.primary_enabled());
        assert!(m.begin_cancel());
        assert_eq!(m.cancel_label(), "Cancelling...");
        m.cancel_finished("Prepare shaders");
        assert!(!m.running && m.progress.is_none());
        assert!(m.can_prepare_shaders());
    }

    #[test]
    fn the_shader_stages_name_the_bar_and_start_it_again() {
        let mut m = LauncherModel::new();
        m.check = CheckBadge::Ready;
        m.can_play = true;
        assert!(m.preload_offered());
        assert!(m.conversion_notice().contains("Prepare shaders") && m.conversion_notice().contains("Play"));
        m.start_shaders();
        assert!(!m.preload_offered());
        m.shader_stage("Translating shaders".to_string());
        assert_eq!(m.progress.as_ref().unwrap().line(), "Translating shaders - 0% - ETA --:--");
        m.report_with(BuildStep::Shaders, 300, 1000, Some(30), Some(42.0), Duration::from_secs(9));
        assert_eq!(m.progress.as_ref().unwrap().line(), "Translating shaders - 30% - ETA 0:42");
        m.shader_stage("Warming GPU pipelines".to_string());
        assert_eq!(m.progress.as_ref().unwrap().line(), "Warming GPU pipelines - 0% - ETA --:--");
        m.finish_shaders(true, "");
        m.preload = crate::prepare::Preload::Ready;
        assert!(m.can_prepare_shaders() && !m.preload_offered());
        assert_eq!(m.conversion_notice(), "Conversion complete");
    }

    #[test]
    fn finish_shaders_clears_on_success_and_keeps_the_error_on_failure() {
        let mut m = LauncherModel::new();
        m.check = CheckBadge::Ready;
        m.can_play = true;
        m.start_shaders();
        m.report_with(BuildStep::Shaders, 500, 1000, Some(50), None, Duration::from_secs(1));
        m.finish_shaders(true, "");
        assert!(!m.running && m.progress.is_none());
        assert_eq!(m.notice, "Shaders prepared");
        m.start_shaders();
        m.finish_shaders(false, "no usable Vulkan here");
        let p = m.progress.as_ref().unwrap();
        assert_eq!(p.step, BuildStep::Failed);
        assert_eq!(p.detail, "no usable Vulkan here");
        assert!(m.notice.contains("no usable Vulkan here"));
        // A failed run keeps its bar on screen and lets the button work again.
        assert!(m.primary_enabled());
        assert!(m.can_prepare_shaders());
    }

    #[test]
    fn adopt_controls_mirrors_the_face_position_reset() {
        let adopt = |text: &str| {
            let mut opts = crate::options_model::Options::new();
            opts.load(&crate::options_model::VecIni::parse(text));
            let mut m = OptionsModel::new();
            m.adopt_controls(&opts);
            m
        };
        assert_eq!(adopt("options_version=7\npad_l=1\n").pad_binding(4), Some(9));
        let m = adopt("options_version=7\npad_l=1\npad_r=9\n");
        assert_eq!((m.pad_binding(4), m.pad_binding(5)), (Some(-1), Some(9)));
        assert_eq!(adopt("options_version=7\npad_l=-1\n").pad_binding(4), Some(-1));
    }
}
