#![cfg_attr(windows, windows_subsystem = "windows")]
//! The Afterglow launcher: the Play & Setup window on gpui (L10).
//!
//! Command-line runs (help, the controller check, logs, the Bot Match mod, convert,
//! --play/--simulate) go to the console launcher first; everything else opens the
//! window. `--test-click`, `--test-collect`, `--test-pads` and `--test-online=...`
//! also open the window and run its own hook once, print what it says and quit, as
//! automated tests. `AFTERGLOW_TEST_FOLDER` makes the folder picker return
//! that path instead of opening the platform's dialog (headless runs and tests).

use gpui::*;
use gpui_component::Root;
use afterglow_launcher::ui::state::UiTestMode;
use afterglow_launcher::ui::window::{LauncherView, COLLAPSED_H, WINDOW_W};

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if let Some(code) = afterglow_launcher::online::bridge_dispatch(&args) {
        std::process::exit(code);
    }
    if let Some(code) = afterglow_launcher::plugin_menu::dispatch(&args) {
        std::process::exit(code);
    }
    if let Some(code) = afterglow_launcher::subcmd::dispatch(&args) {
        std::process::exit(code);
    }
    if afterglow_launcher::loader::is_play_loader(&args) {
        let program = std::env::current_exe().unwrap_or_default();
        std::process::exit(afterglow_launcher::loader::run_loader(&program, &args[1..]));
    }
    afterglow_launcher::rebuild::install_crash_guards();
    let a = afterglow_launcher::cli::parse(&args);
    afterglow_launcher::console::setup(&a);
    // Console mode: the errors/help, the controller check, the self test, the jobs with
    // no window of their own and the headless start (cli::console_job says which; a job
    // that reaches the window instead never returns on a headless runner).
    if afterglow_launcher::cli::console_job(&a) {
        std::process::exit(afterglow_launcher::cli::run_args(args));
    }
    // `--test-online package` reaches the window's mode through cli::parse; the
    // `--test-online=package` spelling is the mode's own.
    let test_mode = match a.test_online.as_deref() {
        Some("standin") => Some(UiTestMode::OnlineStandin),
        Some("package") => Some(UiTestMode::OnlinePackage),
        _ => args.iter().find_map(|arg| UiTestMode::parse(arg)),
    };
    afterglow_launcher::cli::init_console_mode(test_mode.is_none());
    let mut direct_update: Option<Result<afterglow_launcher::updater::CheckOutcome, String>> = None;
    if args.is_empty() {
        let l = afterglow_launcher::layout::find_layout(&a);
        if afterglow_launcher::cli::direct_start_enabled(&l) {
            let backend = afterglow_launcher::ui::backend::LiveBackend::new(a.clone());
            afterglow_launcher::updater::startup_cleanup();
            let (badge, _) = backend.check();
            // A Nix store launcher never asks the feed; only a not-ready badge keeps the window.
            let upd = if afterglow_launcher::updater::nix_managed_now() {
                None
            } else {
                let cfg = afterglow_launcher::updater::config(&backend.layout);
                Some(afterglow_launcher::updater::check(&cfg.feed, cfg.channel))
            };
            if !afterglow_launcher::cli::direct_pending(badge, upd.as_ref()) {
                std::process::exit(afterglow_launcher::cli::run_args(vec!["--play".to_string()]));
            }
            direct_update = upd;
        }
    }
    let stub_folder = std::env::var_os("AFTERGLOW_TEST_FOLDER").map(std::path::PathBuf::from);
    let window_args = a.clone();
    gpui::Application::with_platform(gpui_platform::current_platform(false)).run(move |cx: &mut App| {
        gpui_component::init(cx);
        afterglow_launcher::ui::theme::apply(cx);
        let options = afterglow_launcher::ui::theme::window_options(
            "Afterglow",
            size(px(WINDOW_W), px(COLLAPSED_H)),
            // Test mode runs offscreen without displaying the window.
            test_mode.is_none(),
            cx,
        );
        let task = cx.open_window(options, move |window, cx| {
            let view = cx.new(|cx| {
                let mut view = LauncherView::with_args_and_update(
                    window,
                    cx,
                    window_args.clone(),
                    stub_folder.clone(),
                    direct_update.take(),
                );
                view.test_mode = test_mode;
                view
            });
            let cancel_on_close = view.read(cx).backend.clone();
            let cancel_on_quit = cancel_on_close.clone();
            let main_id = window.window_handle().window_id();
            cx.on_window_closed(move |cx, id| {
                if id == main_id {
                    cancel_on_close.cancel_active();
                    afterglow_launcher::rebuild::stop_all_active();
                    cx.quit();
                }
            })
            .detach();
            cx.on_app_quit(move |_| {
                cancel_on_quit.cancel_active();
                afterglow_launcher::rebuild::stop_all_active();
                std::future::ready(())
            })
            .detach();
            view.update(cx, |view, cx| view.schedule_test_hook(window, cx));
            cx.new(|cx| Root::new(view, window, cx))
        });
        task.detach_and_log_err(cx);
        cx.activate(true);
    });
}
