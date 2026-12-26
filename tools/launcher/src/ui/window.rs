//! The main Afterglow Play & Setup window on GPUI.
//!
//! The view draws `LauncherModel` and asks the app to act: a button turns into
//! an `ActionRequest`. Nothing here knows how a build or a start works; L7, L8
//! and L9 answer the requests, and until they do the window says so instead of
//! pretending the work happened.

use std::path::{Path, PathBuf};
use std::rc::Rc;
use std::sync::mpsc::{Receiver, Sender};
use std::time::Duration;

use gpui::prelude::*;
use gpui::*;
use gpui_component::{
    ActiveTheme as _, Disableable as _, Icon, Sizable as _,
    button::{Button, ButtonVariants as _},
    progress::Progress,
    scroll::ScrollableElement as _,
    stepper::{Stepper, StepperItem},
    tag::Tag,
    v_flex,
};

use super::backend::{channel, seed_model, Event, LiveBackend, LivePads};
use super::options_tab::OptionsView;
use super::pads::PadsView;
use super::state::*;
use super::theme;

/// What the window asks the app to do. L7/L8/L9 install their backends here.
pub type RequestHandler = Rc<dyn Fn(ActionRequest)>;

/// The window's width, and the two heights its log drawer asks for: the closed
/// window holds the cards, the header and the footer; opening the log adds the
/// log's own box. `main.rs` opens at the closed size.
pub const WINDOW_W: f32 = 840.;
pub const COLLAPSED_H: f32 = 479.;

/// The Play & Setup window's state and rendering.
pub struct LauncherView {
    pub model: LauncherModel,
    /// The command line's folders and the source tree the build scripts live in.
    pub backend: LiveBackend,
    /// Where a self-update could install for this build, probed once at start.
    update_target: crate::updater::TargetKind,
    /// Nix owns updates for this build (the executable lives in /nix/store), probed once at start.
    nix_managed: bool,
    /// A folder the picker returns without opening a dialog: `--test-*` and
    /// headless runs set it, so no window system is needed to finish a flow.
    pub stub_folder: Option<PathBuf>,
    /// The app's answer to a button, kept as an escape hatch for embedders.
    pub on_request: Option<RequestHandler>,
    /// The `--test-*` hook to run once the window is up.
    pub test_mode: Option<UiTestMode>,
    events_tx: Sender<Event>,
    events_rx: Receiver<Event>,
    log_scroll: ScrollHandle,
    focus: FocusHandle,
    seen_log_lines: usize,
    /// The log drawer: closed at a start, opened by the player or by a failure.
    pub log_panel: LogPanel,
}

impl Focusable for LauncherView {
    fn focus_handle(&self, _: &App) -> FocusHandle {
        self.focus.clone()
    }
}

impl LauncherView {
    /// The old constructor: no command line and no folder. Tests use this; the
    /// real window uses `with_args`.
    pub fn new(window: &mut Window, cx: &mut Context<Self>) -> Self {
        Self::with_args(window, cx, crate::cli::Args::default(), None)
    }

    /// The window with the command line's layout and an optional picker stub.
    pub fn with_args(
        window: &mut Window,
        cx: &mut Context<Self>,
        args: crate::cli::Args,
        stub_folder: Option<PathBuf>,
    ) -> Self {
        Self::with_args_and_update(window, cx, args, stub_folder, None)
    }

    /// Like `with_args`, with an update check already answered by the direct-start gate.
    pub fn with_args_and_update(
        window: &mut Window,
        cx: &mut Context<Self>,
        args: crate::cli::Args,
        stub_folder: Option<PathBuf>,
        prechecked_update: Option<Result<crate::updater::CheckOutcome, String>>,
    ) -> Self {
        let backend = LiveBackend::new(args);
        let (events_tx, events_rx) = channel();
        let mut model = LauncherModel::new();
        let start_badge = backend.quick_badge();
        seed_model(&mut model, &backend, start_badge);
        model.missing_work = backend.has_dump_files() && !backend.work_check().is_good();
        let focus = cx.focus_handle();
        focus.focus(window, cx);
        let update_target = backend.update_target();
        let nix_managed = crate::updater::nix_managed_now();
        let mut view = LauncherView {
            model,
            backend,
            update_target,
            nix_managed,
            stub_folder,
            on_request: None,
            test_mode: None,
            events_tx: events_tx.clone(),
            events_rx,
            log_scroll: ScrollHandle::default(),
            focus,
            seen_log_lines: 0,
            log_panel: LogPanel::new(),
        };
        let had_update = prechecked_update.is_some();
        if let Some(res) = prechecked_update {
            if let Some(line) = view.model.apply_update_check(res) {
                view.model.log.push(line.clone());
                view.model.notice = line;
            }
        }
        view.start_check();
        view.backend.update_multiplayer(&events_tx);
        if std::env::var_os("AFTERGLOW_TEST_SETTINGS").is_some() {
            view.open_options(cx);
        }
        if !had_update && crate::updater::auto_check_enabled(&view.backend.layout) {
            view.start_update_check();
        }
        // A plain GUI start skips cli::run_args, so clean up after an applied update here.
        crate::updater::startup_cleanup();
        if let Some(err) = crate::updater::startup_update_error() {
            view.model.log.push(err.clone());
            view.model.update_error = Some(err);
        }
        cx.spawn_in(window, async move |this, cx| {
            loop {
                cx.background_executor().timer(Duration::from_millis(80)).await;
                if this.update_in(cx, |view, window, cx| {
                    view.poll_events(window, cx);
                }).is_err() {
                    return;
                }
            }
        })
        .detach();
        view
    }

    /// Ask the live backend for the check, off the UI thread.
    fn start_check(&self) {
        let backend = self.backend.clone();
        let tx = self.events_tx.clone();
        std::thread::spawn(move || {
            let (badge, lines) = backend.check();
            // `Checked` carries the lines: sending Log first would repeat them.
            let _ = tx.send(Event::Checked(badge, lines));
        });
    }

    /// Ask the release feed once, off the UI thread. Auto at start only when AG_AUTO_UPDATE says so;
    /// a Nix store launcher never checks, since its updates come from Nix.
    fn start_update_check(&mut self) {
        if self.nix_managed {
            self.model.log.push("update: managed by Nix".to_string());
            return;
        }
        if matches!(self.model.update, UpdateUiState::RestartReady(_)) {
            self.model.log.push("update: already installed, restart to use it".to_string());
            return;
        }
        if !self.model.begin_update_check() {
            self.model.log.push("update: a check or install is already running".to_string());
            return;
        }
        self.model.log.push("window: Check for updates".to_string());
        self.backend.start_update_check(self.events_tx.clone());
    }

    fn poll_events(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let mut changed = false;
        while let Ok(event) = self.events_rx.try_recv() {
            self.apply_event(event, window, cx);
            changed = true;
        }
        if changed {
            cx.notify();
        }
    }

    fn apply_event(&mut self, event: Event, window: &mut Window, cx: &mut Context<Self>) {
        match event {
            Event::Checked(badge, lines) => {
                self.backend.refresh();
                for line in lines {
                    self.model.log.push(line);
                }
                self.model.apply_check(badge);
                self.sync_setup_flags();
            }
            Event::Log(line) => self.model.log.push(line),
            Event::Progress { step, done, total, percent, eta_seconds, elapsed } => {
                // A failed step is the log's cue; any other step starts the next run.
                if step == BuildStep::Failed {
                    self.note_failure();
                } else {
                    self.log_panel.run_started();
                }
                self.model.report_with(step, done, total, percent, eta_seconds, elapsed)
            }
            // The options editor saved the launcher's own settings: its files are
            // what a start reads, so take them back from there.
            Event::OptionsSaved => {
                self.backend.refresh();
                self.refresh_online();
                let mut from = None;
                self.model.bot_match = crate::cli::botmatch_on(&self.backend.layout, &mut from);
                let _ = from;
            }
            Event::ShaderStage(label) => self.model.shader_stage(label),
            Event::OpenPads => self.handle(ActionRequest::TestPads, window, cx),
            Event::Tune(action) => self.handle(ActionRequest::Tune(action), window, cx),
            Event::Done { ok, heading, detail } => {
                if !ok {
                    self.note_failure();
                }
                self.backend.refresh();
                if heading == "Build" || heading == "Lift" {
                    self.model.finish(ok, &heading, &detail);
                } else if heading == "Prepare shaders" {
                    self.model.finish_shaders(ok, &detail);
                } else if heading == "Tuning" {
                    self.model.finish_tuning(ok, &detail);
                    self.start_check();
                } else if heading == "Conversion" {
                    self.model.running = false;
                    self.model.game_running = false;
                    self.model.cancelling = false;
                    self.model.notice_path = None;
                    if ok {
                        self.model.progress = None;
                        self.model.preload = crate::prepare::status(&self.backend.layout);
                        self.model.notice = self.model.conversion_notice().to_string();
                        self.model.log.push(self.model.notice.clone());
                        self.start_check();
                    } else {
                        if let Some(p) = self.model.progress.as_mut() {
                            p.step = BuildStep::Failed;
                            p.detail = detail.clone();
                        }
                        self.model.notice = if detail.is_empty() { heading.clone() } else { format!("{heading}: {detail}") };
                        self.model.log.push(self.model.notice.clone());
                    }
                } else {
                    self.model.running = false;
                    self.model.game_running = false;
                    self.model.cancelling = false;
                    self.model.notice_path = None;
                    self.model.notice = if detail.is_empty() { heading.clone() } else { format!("{heading}: {detail}") };
                    self.model.log.push(self.model.notice.clone());
                }
                self.sync_setup_flags();
            }
            Event::LogsCollected(path) => {
                self.model.running = false;
                self.model.cancelling = false;
                let line = format!("Logs extract under: {}", path.display());
                self.model.log.push(line.clone());
                self.model.notice = line;
                self.model.notice_path = Some(path);
            }
            Event::Cancelled { what, badge, lines } => {
                self.backend.refresh();
                self.model.cancel_finished(&what);
                for line in lines {
                    self.model.log.push(line);
                }
                self.model.apply_check(badge);
                self.sync_setup_flags();
            }
            Event::Running(running) => {
                self.model.set_running(running);
                if !running {
                    self.backend.refresh();
                    self.sync_setup_flags();
                }
            }
            Event::GameLaunchedClose => {
                self.model.running = false;
                self.model.game_running = false;
                self.model.log.push("window: closing after game launch");
                cx.quit();
            }
            Event::Notice(notice) => {
                self.model.log.push(notice.clone());
                self.model.notice = notice;
                self.model.notice_path = None;
            }
            Event::UpdateChecked(res) => {
                if let Some(line) = self.model.apply_update_check(res) {
                    self.model.log.push(line.clone());
                    self.model.notice = line;
                }
            }
            Event::UpdateInstalled(res) => {
                let (line, windows) = match res {
                    Ok(done) => {
                        let windows = matches!(done.kind, crate::updater::TargetKind::WindowsBundle { .. });
                        (self.model.apply_update_install_ok(done.plan, done.bytes), windows)
                    }
                    Err(e) => (self.model.apply_update_install_err(e), false),
                };
                self.model.log.push(line.clone());
                self.model.notice = line;
                if windows {
                    // apply.ps1 waits for this process to exit, swaps the bundle and relaunches the game.
                    self.model.log.push("window: closing so the Windows update script can swap files".to_string());
                    cx.quit();
                }
            }
        }
        self.sync_busy();
        let _ = cx;
    }

    /// `--test-*`: the hook runs once the window has drawn, then the app quits
    /// for automated `--test-*` hooks.
    pub fn schedule_test_hook(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.test_mode.is_none() {
            return;
        }
        cx.spawn_in(window, async move |this, cx| {
            cx.background_executor().timer(Duration::from_millis(250)).await;
            let _ = this.update_in(cx, |view, window, cx| view.run_test_hook(window, cx));
        })
        .detach();
    }

    fn run_test_hook(&mut self, _window: &mut Window, cx: &mut Context<Self>) {
        let Some(mode) = self.test_mode else { return };
        if mode != UiTestMode::Click && !self.backend.has_work_location() {
            if let Some(folder) = self.stub_folder.clone() {
                self.backend.set_game_folder(folder);
                self.sync_setup_flags();
            }
        }
        for line in self.model.run_test(mode) {
            println!("{line}");
        }
        // The online modes are the window's own choice, then the big button.
        match mode {
            UiTestMode::OnlineStandin => {
                self.model.choose_way(Way::Standin);
                self.remember_way(Way::Standin);
            }
            UiTestMode::OnlinePackage => {
                self.model.choose_way(Way::Package);
                self.remember_way(Way::Package);
            }
            _ => {}
        }
        if mode == UiTestMode::Pads {
            // Keep the window up long enough for the 100 ms poll to reach the
            // first reading; the controller check closes itself after one second.
            self.open_pads(cx, Some(1));
            self.schedule_quit(cx, Duration::from_millis(1_300));
            return;
        }
        match mode {
            UiTestMode::Collect => {
                self.model.running = true;
                self.model.log.push("window: --test-collect pressed Collect my logs".to_string());
                self.backend.start_logs(self.events_tx.clone());
            }
            _ => {
                self.press_primary(_window, cx);
            }
        }
        self.schedule_quit(cx, Duration::from_millis(2_500));
    }

    fn schedule_quit(&self, cx: &mut Context<Self>, after: Duration) {
        cx.spawn(async move |_this, cx| {
            cx.background_executor().timer(after).await;
            cx.update(|cx| cx.quit());
        })
        .detach();
    }

    fn remember_way(&mut self, way: Way) {
        if !self.backend.remember_way(way) {
            self.model.log.push("online way: launcher_env.txt could not be written".to_string());
        }
    }

    /// A button's request: the window's own dialogs, or a live job.
    fn handle(&mut self, request: ActionRequest, window: &mut Window, cx: &mut Context<Self>) {
        match request {
            ActionRequest::PickFolder => {
                self.pick_dir("Choose your game dump (exefs and romfs)", Self::pick_dump_path, true, window, cx)
            }
            ActionRequest::PickWork => {
                self.pick_dir("Choose where the native game is built and stored", Self::pick_work_path, false, window, cx)
            }
            ActionRequest::TestPads => self.open_pads(cx, None),
            ActionRequest::OpenOptions => self.open_options(cx),
            ActionRequest::Lift => {
                self.model.start_progress(1);
                self.backend.start_lift(self.events_tx.clone());
            }
            ActionRequest::Build { older_processor, .. } => {
                if matches!(self.model.primary_action(), PrimaryAction::Convert | PrimaryAction::ConvertOlder) {
                    let mut args = self.backend.args.clone();
                    args.march = if older_processor { Some("v2".to_string()) } else { args.march };
                    args.convert = true;
                    self.backend.args = args;
                    self.model.start_progress(1);
                    self.backend.start_convert(self.events_tx.clone());
                } else {
                    self.model.start_progress(1);
                    self.backend.start_build(self.events_tx.clone());
                }
            }
            ActionRequest::Cancel => {
                if self.model.begin_cancel() {
                    self.backend.cancel_active();
                }
            }
            ActionRequest::StopGame => {
                if self.model.begin_stop_game() {
                    let backend = self.backend.clone();
                    std::thread::spawn(move || {
                        backend.stop_game();
                    });
                }
            }
            ActionRequest::PrepareShaders => {
                if !self.model.can_prepare_shaders() {
                    self.model.log.push("window button: Prepare shaders is not available".to_string());
                } else {
                    self.model.start_shaders();
                    self.backend.start_prepare_shaders(self.events_tx.clone());
                }
            }
            ActionRequest::Tune(action) => {
                if self.model.running || self.model.game_running || crate::ini::game_running(&self.backend.layout.game) {
                    self.model.notice = "Tuning: close the game and wait for the running job first.".to_string();
                    self.model.log.push(self.model.notice.clone());
                } else {
                    self.model.start_progress(1);
                    self.backend.start_tune(self.events_tx.clone(), action);
                }
            }
            ActionRequest::Play => {
                self.model.running = true;
                self.model.log.push("window: Play".to_string());
                let way = match self.model.way {
                    Way::None => None,
                    w => Some(w.as_str()),
                };
                self.backend.start_play(self.events_tx.clone(), way);
            }
            ActionRequest::CollectLogs => {
                self.model.running = true;
                self.model.log.push("window: Collect my logs".to_string());
                self.backend.start_logs(self.events_tx.clone());
            }
            ActionRequest::CheckUpdate => self.start_update_check(),
            ActionRequest::InstallUpdate => {
                let plan = match &self.model.update {
                    UpdateUiState::Available(plan) => Some(plan.clone()),
                    UpdateUiState::InstallFailed { plan, .. } => Some(plan.clone()),
                    _ => None,
                };
                let Some(plan) = plan else {
                    self.model.log.push("update: nothing to install".to_string());
                    cx.notify();
                    return;
                };
                if let Some(reason) = self.model.install_blocked_reason(&self.backend.layout.game) {
                    let line = format!("update: {}", reason);
                    self.model.log.push(line);
                    self.model.notice =
                        "Close the game and wait for the running job before installing the update.".to_string();
                    cx.notify();
                    return;
                }
                let target = self.update_target.clone();
                if !target.can_install() {
                    let line = format!("update: cannot install in place: {}", target.label());
                    self.model.log.push(line.clone());
                    self.model.notice = line;
                    cx.notify();
                    return;
                }
                self.model.begin_update_install(plan.clone());
                self.model.log.push(format!("window: Install update {}", plan.version));
                self.backend.start_update_install(plan, target, std::process::id(), self.events_tx.clone());
            }
            ActionRequest::RestartUpdate => {
                if matches!(self.model.update, UpdateUiState::RestartReady(_)) {
                    let appimage = std::env::var("APPIMAGE").unwrap_or_default();
                    let appimage = appimage.trim().to_string();
                    if !appimage.is_empty() {
                        self.model.log.push(format!("window: restarting {}", appimage));
                        match std::process::Command::new(&appimage).spawn() {
                            Ok(_) => cx.quit(),
                            Err(e) => {
                                let line = format!("update: could not restart {}: {}", appimage, e);
                                self.model.log.push(line.clone());
                                self.model.notice = line;
                            }
                        }
                    } else {
                        // Windows: apply.ps1 was started at install time; exit so it can swap.
                        cx.quit();
                    }
                }
            }
        }
        self.sync_busy();
        cx.notify();
    }

    fn sync_busy(&self) {
        let busy = self.model.running || self.model.game_running;
        self.backend.busy.store(busy, std::sync::atomic::Ordering::Relaxed);
    }

    fn sync_setup_flags(&mut self) {
        self.model.convert_offered = self.backend.layout.convert;
        self.model.dump_check = self.backend.dump_check();
        self.model.work_check = self.backend.work_check();
        if self.model.game_folder.is_none()
            && self.backend.has_work_location()
            && self.model.work_check.is_good()
        {
            self.model.game_folder = Some(self.backend.layout.game.clone());
            self.model.folder_from = FolderFrom::Found;
        }
        self.model.missing_work = self.model.dump_check.is_good() && !self.model.work_check.is_good();
        self.model.can_play = self.backend.can_play_existing();
        self.model.preload = crate::prepare::status(&self.backend.layout);
    }

    fn log_folder_verdict(&mut self, kind: &str, check: &FolderCheck) {
        match check {
            FolderCheck::Good(_) => self.model.log.push(format!("{kind} files check: good")),
            FolderCheck::Bad(why) => self.model.log.push(format!("{kind} files check: bad ({why})")),
            FolderCheck::Unset => {}
        }
    }

    fn pick_dump_path(&mut self, path: PathBuf) {
        let use_as_work = self.test_mode.is_some()
            && !path.join("exefs").exists()
            && !path.join("base").join("exefs").exists()
            && !path.join("romfs").exists()
            && (path.join("sa").is_dir() || path.join("afterglow").is_file());
        if use_as_work {
            self.backend.set_game_folder(path.clone());
        } else {
            self.backend.set_dump_folder(path.clone());
            if self.test_mode.is_none() {
                self.backend.remember_paths(Some(&path), None);
            }
        }
        self.sync_setup_flags();
        self.model.apply_check(self.backend.quick_badge());
        self.model.log.push(format!("game dump: {}", path.display()));
        let chk = self.model.dump_check.clone();
        self.log_folder_verdict("game dump", &chk);
        self.start_check();
    }

    fn pick_work_path(&mut self, path: PathBuf) {
        self.backend.set_work_folder(path.clone());
        if self.test_mode.is_none() {
            self.backend.remember_paths(None, Some(&path));
        }
        self.model.game_folder = Some(path.clone());
        self.model.folder_from = FolderFrom::Chosen;
        self.sync_setup_flags();
        self.refresh_online();
        let mut from = None;
        self.model.bot_match = crate::cli::botmatch_on(&self.backend.layout, &mut from);
        let _ = from;
        self.model.apply_check(self.backend.quick_badge());
        self.model.log.push(format!("native game folder: {}", path.display()));
        let chk = self.model.work_check.clone();
        self.log_folder_verdict("native game", &chk);
        self.start_check();
    }

    fn press_primary(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(request) = self.model.on_primary() {
            self.handle(request, window, cx);
        }
        cx.notify();
    }

    /// Directory picker shared between the Dump and Native game folder buttons.
    fn pick_dir(
        &mut self,
        prompt: &'static str,
        on_pick: fn(&mut Self, PathBuf),
        use_stub: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if use_stub {
            if let Some(path) = self.stub_folder.clone() {
                on_pick(self, path);
                return;
            }
        }
        let rx = cx.prompt_for_paths(PathPromptOptions {
            files: false,
            directories: true,
            multiple: false,
            prompt: Some(prompt.into()),
        });
        cx.spawn_in(window, async move |this, cx| {
            if let Ok(Ok(Some(paths))) = rx.await {
                if let Some(path) = paths.into_iter().next() {
                    let _ = this.update_in(cx, |view, _window, cx| {
                        on_pick(view, path);
                        cx.notify();
                    });
                }
            }
        })
        .detach();
    }

    /// The options editor, in a window of its own (the game's Insert menu).
    pub fn open_options(&mut self, cx: &mut Context<Self>) {
        let options = theme::window_options("Settings", size(px(780.), px(660.)), true, cx);
        let task = cx.open_window(
            options,
            {
                let backend = self.backend.clone();
                let tx = self.events_tx.clone();
                move |window, cx| {
                    let view = cx.new(|cx| OptionsView::new(window, cx, backend.clone(), tx.clone()));
                    if let Ok(what) = std::env::var("AFTERGLOW_TEST_SETTINGS") {
                        view.update(cx, |view, cx| view.test_open(&what, window, cx));
                    }
                    cx.new(|cx| gpui_component::Root::new(view, window, cx))
                }
            },
        );
        task.detach_and_log_err(cx);
        self.model.log.push("window: the settings editor opened");
    }

    /// Opens the standalone Controller Check window.
    pub fn open_pads(&mut self, cx: &mut Context<Self>, seconds: Option<u64>) {
        let options = theme::window_options("Test my controller", size(px(720.), px(620.)), true, cx);
        let task = cx.open_window(
            options,
            {
                let layout = self.backend.layout.clone();
                move |window, cx| {
                    let view = cx.new(|cx| PadsView::new(window, cx, Box::new(LivePads::new(&layout)), seconds));
                    cx.new(|cx| gpui_component::Root::new(view, window, cx))
                }
            },
        );
        task.detach_and_log_err(cx);
        crate::cli::say(
            &self.backend.layout,
            &format!("controller check started, process {}", std::process::id()),
        );
        self.model.log.push("window: the controller check opened");
    }

    fn check_tag(&self, _cx: &Context<Self>) -> AnyElement {
        let tag = match self.model.check {
            CheckBadge::Ready => Tag::success(),
            CheckBadge::Checking | CheckBadge::Unknown => Tag::secondary(),
            _ => Tag::warning(),
        };
        tag.child(self.model.check.text()).into_any_element()
    }

    /// The Settings button: the header's own mark, beside the check badge.
    fn options_button(&self, cx: &mut Context<Self>) -> AnyElement {
        Button::new("settings")
            .ghost()
            .compact()
            .icon(Icon::default().data(theme::GEAR_SVG))
            .tooltip("Settings")
            .accessibility_label("Settings")
            .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                this.handle(ActionRequest::OpenOptions, window, cx);
            }))
            .into_any_element()
    }

    fn header(&self, cx: &mut Context<Self>) -> AnyElement {
        theme::header_band()
            .child(
                gpui_component::h_flex()
                    .justify_between()
                    .items_center()
                    .child(
                        gpui_component::h_flex()
                            .gap_2()
                            .items_center()
                            .child(theme::sigil(px(32.)))
                            .child(theme::title("Afterglow")),
                    )
                    .child(
                        gpui_component::h_flex()
                            .gap_2()
                            .items_center()
                            .child(self.check_tag(cx))
                            .child(self.options_button(cx)),
                    ),
            )
            .into_any_element()
    }

    fn steps(&self, _cx: &Context<Self>) -> AnyElement {
        let current = (self.model.stage.step() as usize).saturating_sub(1);
        div()
            .id("steps-scroll")
            .w_full()
            .overflow_x_scrollbar()
            .child(
                Stepper::new("setup-steps")
                    .selected_index(current)
                    .items([
                        StepperItem::new().child("Setup"),
                        StepperItem::new().child("Lift the game"),
                        StepperItem::new().child("Build the renderer"),
                        StepperItem::new().child("Build the game"),
                        StepperItem::new().child("Ready to play"),
                    ]),
            )
            .into_any_element()
    }

    fn path_row(
        &self,
        label: &'static str,
        path: String,
        status: &FolderCheck,
        btn_id: &'static str,
        action: ActionRequest,
        cx: &mut Context<Self>,
    ) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let running = self.model.running;
        let mut row = gpui_component::h_flex()
            .gap_2()
            .items_center()
            .child(div().w(px(92.)).flex_shrink_0().text_sm().font_weight(FontWeight::MEDIUM).child(label))
            .child(
                div()
                    .flex_1()
                    .min_w(px(0.))
                    .overflow_hidden()
                    .whitespace_nowrap()
                    .text_ellipsis_start()
                    .text_sm()
                    .text_color(muted)
                    .child(path),
            );
        match status {
            FolderCheck::Good(msg) => row = row.child(div().flex_shrink_0().child(Tag::success().small().child(msg.clone()))),
            FolderCheck::Bad(why) => row = row.child(div().flex_shrink_0().child(Tag::danger().small().child(why.clone()))),
            FolderCheck::Unset => {}
        }
        row.child(
            div().flex_shrink_0().child(
                Button::new(btn_id)
                    .label("Choose...")
                    .small()
                    .disabled(running)
                    .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| {
                        this.handle(action.clone(), window, cx);
                    })),
            ),
        )
        .into_any_element()
    }

    fn folder_row(&self, cx: &mut Context<Self>) -> AnyElement {
        let dump = self.backend.dump_path();
        let dump_text = dump.as_ref().map(|d| d.display().to_string()).unwrap_or_else(|| "not chosen yet".to_string());
        let work_text = if self.backend.has_work_location() {
            self.backend.layout.game.display().to_string()
        } else {
            "not chosen yet".to_string()
        };
        v_flex()
            .gap_2()
            .child(self.path_row("Game dump", dump_text, &self.model.dump_check, "choose-folder", ActionRequest::PickFolder, cx))
            .child(self.path_row("Native game", work_text, &self.model.work_check, "choose-work", ActionRequest::PickWork, cx))
            .into_any_element()
    }

    fn progress_row(&self, cx: &Context<Self>) -> AnyElement {
        let Some(p) = self.model.progress.clone() else {
            return div().into_any_element();
        };
        let muted = cx.theme().muted_foreground;
        let danger = cx.theme().danger;
        let failed = p.step == BuildStep::Failed;
        let active = self.model.running && !failed;
        let reduce_motion = cx.reduce_motion();
        let line_color = if failed { danger } else { muted };
        let step = p.step.label();
        let indeterminate = active && (p.total == 0 || p.step == BuildStep::Link);
        let bar = Progress::new("build-progress")
            .value(p.percent() as f32)
            .loading(indeterminate)
            .color(if failed { danger } else { rgba(theme::EMBER).into() });
        let track = if active {
            let outer = div()
                .relative()
                .w_full()
                .overflow_hidden()
                .rounded(px(4.))
                .bg(rgba(0x050409ff))
                .border_1()
                .p(px(1.))
                .child(bar);
            if reduce_motion {
                outer.border_color(Hsla::from(rgb(0xe25c3e)).alpha(0.5)).into_any_element()
            } else {
                outer
                    .with_animation(
                        "build-progress-eclipse",
                        Animation::new(Duration::from_millis(3_200)).repeat(),
                        move |el, delta| {
                            // Matches website globals.css .intro-disc (#050409, crimson rim & breathe).
                            let breathe = (1.0 - (delta * std::f32::consts::TAU).cos()) * 0.5;
                            let sweep = delta * 1.64 - 0.32;
                            el.border_color(Hsla::from(rgb(0xe25c3e)).alpha(0.32 + 0.38 * breathe))
                                .shadow(vec![
                                    BoxShadow {
                                        color: Hsla::from(rgb(0xb03424)).alpha(0.20 + 0.24 * breathe),
                                        offset: point(px(0.), px(0.)),
                                        blur_radius: px(10.0 + 8.0 * breathe),
                                        spread_radius: px(1.0 + 1.5 * breathe),
                                        inset: false,
                                    },
                                    BoxShadow {
                                        color: Hsla::from(rgb(0x78181c)).alpha(0.20 + 0.16 * breathe),
                                        offset: point(px(0.), px(0.)),
                                        blur_radius: px(8.),
                                        spread_radius: px(1.),
                                        inset: true,
                                    },
                                ])
                                .child(
                                    gpui_component::h_flex()
                                        .absolute()
                                        .top_0()
                                        .bottom_0()
                                        .w(relative(0.32))
                                        .left(relative(sweep))
                                        .child(div().flex_1().h_full().bg(linear_gradient(
                                            90.,
                                            linear_color_stop(rgba(0xe25c3e00), 0.),
                                            linear_color_stop(rgba(0xf3d9b842), 1.),
                                        )))
                                        .child(div().flex_1().h_full().bg(linear_gradient(
                                            90.,
                                            linear_color_stop(rgba(0xf3d9b842), 0.),
                                            linear_color_stop(rgba(0xe25c3e00), 1.),
                                        ))),
                                )
                        },
                    )
                    .into_any_element()
            }
        } else {
            div()
                .relative()
                .w_full()
                .overflow_hidden()
                .rounded(px(4.))
                .border_1()
                .border_color(if failed { danger } else { rgba(theme::HAIRLINE).into() })
                .p(px(1.))
                .child(bar)
                .into_any_element()
        };
        let step_text = if failed {
            format!("step: {step}")
        } else {
            format!("step: {step} · {}", format_duration(p.elapsed))
        };
        v_flex()
            .gap_1()
            .child(
                gpui_component::h_flex()
                    .justify_between()
                    .items_center()
                    .child(div().text_sm().child(p.line()))
                    .child(div().text_xs().text_color(line_color).child(step_text)),
            )
            .child(track)
            .into_any_element()
    }

    /// The online choice after the env file changed: the package row and the way
    /// the next start takes, re-read from the layout.
    fn refresh_online(&mut self) {
        let l = &self.backend.layout;
        match l.online.as_ref() {
            Some(o) if !o.package.as_os_str().is_empty() => {
                let (usable, detail) = super::backend::package_readiness(l);
                self.model.package.available = true;
                self.model.package.usable = usable;
                self.model.package.detail = detail;
                self.model.package.note = crate::util::show(&o.package);
            }
            _ => {
                self.model.package.available = false;
                self.model.package.usable = false;
                self.model.package.note.clear();
                self.model.package.detail.clear();
            }
        }
        self.model.standin.available = false;
        self.model.standin.usable = false;
        self.model.standin.note.clear();
        let (mut note, mut problem) = (String::new(), String::new());
        self.model.way = match crate::ways::pick_way(l, None, &mut note, &mut problem) {
            crate::ways::Way::Standin => Way::Standin,
            crate::ways::Way::Package => Way::Package,
            crate::ways::Way::None => Way::None,
        };
        if !note.is_empty() {
            self.model.log.push(note);
        }
        if !problem.is_empty() {
            self.model.notice = problem;
            self.model.notice_path = None;
            self.model.log.push(self.model.notice.clone());
        }
    }

    fn primary_row(&self, cx: &mut Context<Self>) -> AnyElement {
        let notice = &self.model.notice;
        let secondary = self.model.secondary_stop();
        let primary = Button::new("primary")
            .label(self.model.primary_label())
            .primary()
            .large()
            .h(px(44.))
            .text_base()
            .font_weight(FontWeight::SEMIBOLD)
            .disabled(!self.model.primary_enabled())
            .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                this.press_primary(window, cx);
            }));
        let action_bar = if let Some((id, label, req)) = secondary {
            gpui_component::h_flex()
                .gap_2()
                .w_full()
                .child(div().flex_1().child(primary.w_full()))
                .child(
                    Button::new(id)
                        .label(label)
                        .danger()
                        .large()
                        .w(px(140.))
                        .h(px(44.))
                        .text_base()
                        .font_weight(FontWeight::SEMIBOLD)
                        .disabled(self.model.cancelling)
                        .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| {
                            this.handle(req, window, cx);
                        })),
                )
                .into_any_element()
        } else {
            primary.w_full().into_any_element()
        };
        let prepare_ready = self.model.can_prepare_shaders();
        let offered = self.model.preload_offered();
        let preload = format!("Shaders: {}", self.model.preload.label());
        v_flex()
            .gap_1()
            .child(action_bar)
            .child(
                gpui_component::h_flex()
                    .gap_2()
                    .items_center()
                    .child(
                        Button::new("prepare-shaders")
                            .label("Prepare shaders")
                            .small()
                            .map(|b| if offered { b.outline() } else { b.ghost() })
                            .disabled(!prepare_ready)
                            .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                                this.handle(ActionRequest::PrepareShaders, window, cx);
                            })),
                    )
                    .child(div().text_xs().text_color(cx.theme().muted_foreground).child(preload)),
            )
            .when(!notice.is_empty(), |this| {
                if let Some(path) = self.model.notice_path.clone() {
                    let label = path.display().to_string();
                    this.child(
                        gpui_component::h_flex()
                            .flex_wrap()
                            .items_center()
                            .gap_1()
                            .child(div().text_xs().text_color(cx.theme().muted_foreground).child("Logs extract under:"))
                            .child(
                                Button::new("open-logs-path")
                                    .label(label)
                                    .link()
                                    .xsmall()
                                    .on_click(cx.listener(move |_this, _: &ClickEvent, _window, _cx| {
                                        open_file_location(&path);
                                    })),
                            ),
                    )
                } else {
                    this.child(div().text_xs().text_color(cx.theme().muted_foreground).child(notice.clone()))
                }
            })
            .into_any_element()
    }

    /// The update status banner: manual Check for updates, Install update and Restart controls.
    fn update_banner(&self, cx: &mut Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        if self.nix_managed {
            return theme::card()
                .child(
                    gpui_component::h_flex().gap_2().items_center().child(
                        div().flex_1().min_w(px(0.)).text_xs().text_color(muted).child(NIX_UPDATES_NOTE),
                    ),
                )
                .into_any_element();
        }
        let danger = cx.theme().danger;
        let fg = cx.theme().foreground;
        let target = &self.update_target;
        let (status, tone) = match &self.model.update {
            UpdateUiState::Idle => ("Updates: not checked.".to_string(), muted),
            UpdateUiState::Checking => ("Checking for updates...".to_string(), muted),
            UpdateUiState::UpToDate { version } => (format!("Up to date ({}).", version), muted),
            UpdateUiState::Available(plan) => {
                if target.can_install() {
                    (format!("Update {} is available ({}).", plan.version, plan.channel.as_str()), fg)
                } else {
                    (format!("Update {} is available, but {}.", plan.version, target.label()), muted)
                }
            }
            UpdateUiState::Unavailable(reason) => (format!("No installable update: {}", reason), muted),
            UpdateUiState::Failed(e) => (format!("Update check failed: {}", e), danger),
            UpdateUiState::Installing(plan) => (format!("Installing update {}...", plan.version), muted),
            UpdateUiState::InstallFailed { plan, error } => {
                (format!("Update {} did not install: {}", plan.version, error), danger)
            }
            UpdateUiState::RestartReady(plan) => {
                (format!("Update {} installed: restart the launcher to use it.", plan.version), fg)
            }
        };
        let checking = matches!(self.model.update, UpdateUiState::Checking | UpdateUiState::Installing(_));
        let mut row = gpui_component::h_flex().gap_2().items_center().child(
            div().flex_1().min_w(px(0.)).text_xs().text_color(tone).child(status),
        );
        let installable = matches!(
            self.model.update,
            UpdateUiState::Available(_) | UpdateUiState::InstallFailed { .. }
        ) && target.can_install();
        if installable {
            // Kept clickable while a job runs: the handler logs and shows the refusal.
            row = row.child(
                Button::new("install-update")
                    .label("Install update")
                    .small()
                    .primary()
                    .disabled(checking)
                    .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                        this.handle(ActionRequest::InstallUpdate, window, cx);
                    })),
            );
        }
        if matches!(self.model.update, UpdateUiState::RestartReady(_)) {
            row = row.child(
                Button::new("restart-update")
                    .label("Restart")
                    .small()
                    .primary()
                    .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                        this.handle(ActionRequest::RestartUpdate, window, cx);
                    })),
            );
        } else {
            row = row.child(
                Button::new("check-update")
                    .label(if checking { "Checking..." } else { "Check for updates" })
                    .small()
                    .ghost()
                    .disabled(checking)
                    .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                        this.handle(ActionRequest::CheckUpdate, window, cx);
                    })),
            );
        }
        let mut col = v_flex().gap_1().child(row);
        if let Some(err) = &self.model.update_error {
            col = col.child(div().text_xs().text_color(danger).child(err.clone()));
        }
        theme::card().child(col).into_any_element()
    }

    /// The logs toggle bar, with Collect my logs on the right when expanded.
    fn log_row(&self, cx: &mut Context<Self>) -> AnyElement {
        let lines = self.model.log.len();
        let label = if self.log_panel.expanded {
            format!("Hide logs ({lines})")
        } else {
            format!("Show logs ({lines})")
        };
        gpui_component::h_flex()
            .gap_2()
            .items_center()
            .justify_between()
            .child(
                Button::new("toggle-log")
                    .label(label)
                    .ghost()
                    .compact()
                    .on_click(cx.listener(|this, _: &ClickEvent, _window, cx| {
                        let open = !this.log_panel.expanded;
                        this.set_log_expanded(open, cx);
                    })),
            )
            .when(self.log_panel.expanded, |this| {
                this.child(
                    Button::new("collect-logs")
                        .label("Collect my logs")
                        .small()
                        .disabled(self.model.running)
                        .on_click(cx.listener(|this, _: &ClickEvent, window, cx| {
                            this.handle(ActionRequest::CollectLogs, window, cx);
                        })),
                )
            })
            .into_any_element()
    }

    /// Open or close the log drawer without altering the user's window size.
    fn set_log_expanded(&mut self, expanded: bool, cx: &mut Context<Self>) {
        self.log_panel.expanded = expanded;
        if expanded {
            self.log_scroll.scroll_to_bottom();
        }
        cx.notify();
    }

    /// A run failed: open the log drawer once, leaving window bounds untouched.
    fn note_failure(&mut self) {
        if !self.log_panel.failed() {
            return;
        }
        self.log_scroll.scroll_to_bottom();
    }

    fn log_box(&self, cx: &Context<Self>) -> AnyElement {
        let muted = cx.theme().muted_foreground;
        let fg = cx.theme().foreground;
        let mut lines: Vec<AnyElement> = Vec::new();
        if self.model.log.is_empty() {
            lines.push(div().text_color(muted).child("No log lines yet.").into_any_element());
        } else {
            for line in self.model.log.iter() {
                lines.push(div().child(line.clone()).into_any_element());
            }
        }
        theme::log_box("status-log", &self.log_scroll, px(160.), px(220.), fg, lines, cx)
    }

}

impl Drop for LauncherView {
    fn drop(&mut self) {
        self.backend.cancel_active();
    }
}

/// The banner line a Nix store launcher shows instead of update controls.
const NIX_UPDATES_NOTE: &str =
    "Updates are managed by Nix (e.g. nix flake update or nix profile upgrade afterglow).";

impl Render for LauncherView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        if self.seen_log_lines != self.model.log.len() {
            self.seen_log_lines = self.model.log.len();
            self.log_scroll.scroll_to_bottom();
        }
        let mut content = v_flex()
            .size_full()
            .id("launcher-scroll")
            .overflow_y_scrollbar()
            .p_5()
            .gap_3()
            .text_sm()
            .child(self.header(cx))
            .child(self.update_banner(cx))
            .child(theme::card().child(self.steps(cx)))
            .child(theme::card().child(self.folder_row(cx)).child(self.progress_row(cx)))
            .child(self.primary_row(cx))
            .child(self.log_row(cx));
        if self.log_panel.expanded {
            content = content.child(self.log_box(cx));
        }
        theme::page()
            .id("launcher")
            .overflow_hidden()
            .track_focus(&self.focus)
            .child(content)
    }
}

fn open_file_location(path: &Path) {
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        let mut cmd = std::process::Command::new("explorer.exe");
        if path.exists() {
            cmd.raw_arg(format!("/select,\"{}\"", path.display()));
        } else if let Some(dir) = path.parent() {
            cmd.arg(dir);
        }
        let _ = cmd.spawn();
    }
    #[cfg(target_os = "macos")]
    {
        let mut cmd = std::process::Command::new("open");
        if path.exists() {
            cmd.arg("-R").arg(path);
        } else if let Some(dir) = path.parent() {
            cmd.arg(dir);
        }
        let _ = cmd.spawn();
    }
    #[cfg(all(unix, not(target_os = "macos")))]
    {
        let dir = path.parent().filter(|p| !p.as_os_str().is_empty()).unwrap_or(path);
        let _ = std::process::Command::new("xdg-open").arg(dir).spawn();
    }
}
