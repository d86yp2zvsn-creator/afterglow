//! (afterglow) The launcher's command-line interface, log relay orchestration, and launch preparation: what
//! --help lists, what a start does before it, the start itself and the game's end. The window (src/main.rs) is not in this
//! port; the options that need it say so and return 1.
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Condvar, Mutex};

use crate::envfile::{apply_env_file, passed_name};
use crate::gamelog::{self, Relay};
use crate::layout::{crash_notice, find_layout, redact_for, Layout, HIDDEN_LABELS};
use crate::util::{env, full, is_dir, read_text, show, trim, write_text};
use crate::ways::{pick_way, standin_dir, Way};

/// The game's display driver on Linux. X11 selects SDL's X11 driver;
/// under a Wayland desktop that driver runs through XWayland.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DisplayBackend {
    Auto,
    Wayland,
    X11,
}

impl DisplayBackend {
    pub fn parse(value: &str) -> Option<Self> {
        let value = value.trim();
        if value.eq_ignore_ascii_case("auto") { Some(Self::Auto) }
        else if value.eq_ignore_ascii_case("wayland") { Some(Self::Wayland) }
        else if value.eq_ignore_ascii_case("x11") { Some(Self::X11) }
        else { None }
    }

    pub fn from_code(value: i32) -> Self {
        match value {
            1 => Self::Wayland,
            n if n >= 2 => Self::X11,
            _ => Self::Auto,
        }
    }

    pub fn code(self) -> i32 {
        match self { Self::Auto => 0, Self::Wayland => 1, Self::X11 => 2 }
    }

    pub fn label(self) -> &'static str {
        match self { Self::Auto => "Auto", Self::Wayland => "Wayland", Self::X11 => "X11" }
    }

    fn sdl_driver(self) -> Option<&'static str> {
        match self {
            Self::Auto => None,
            Self::Wayland => Some("wayland"),
            Self::X11 => Some("x11"),
        }
    }
}

/// The online settings a log must not hold (`online::HIDDEN`).
pub use crate::online::HIDDEN;

#[derive(Clone, Default)]
pub struct Args {
    pub root: Option<String>,
    pub game: Option<String>,
    pub romfs: Option<String>,
    pub user: Option<String>,
    pub build_mod: Option<String>,
    pub botmatch: Option<String>,
    pub dump: Option<String>,
    pub converter: Option<String>,
    pub march: Option<String>,
    pub jobs: Option<String>,
    pub display_backend: Option<String>,
    pub game_lib: bool,
    pub check_only: bool,
    pub selftest: bool,
    pub play: bool,
    pub simulate: bool,
    pub console: bool,
    pub help: bool,
    pub convert: bool,
    pub test_click: bool,
    pub collect: bool,
    pub test_collect: bool,
    pub test_controller: bool,
    pub test_pads: bool,
    pub seconds: Option<String>,
    pub online_package: Option<String>,
    pub online_plugin: Option<String>,
    pub online_bridge: Option<String>,
    pub online_client: Option<String>,
    pub online_switches: Option<String>,
    pub standin: Option<String>,
    pub test_online: Option<String>,
    pub online_real: bool,
    pub sync_online: bool,
    pub check_update: bool,
    /// --tune-record, --tune-apply or --tune-reset.
    pub tune: Option<crate::tune::Action>,
    pub bad: String,
}

impl Args {
    /// --play starts the game, unless --simulate says nothing is started.
    pub fn starts_game(&self) -> bool {
        self.play && !self.simulate
    }
}

fn value(args: &[String], i: &mut usize, bad: &mut String, flag: &str) -> Option<String> {
    if *i + 1 < args.len() {
        *i += 1;
        Some(args[*i].clone())
    } else {
        *bad = format!("missing value after {}", flag);
        None
    }
}

/// Parses CLI options in any order; the first error goes into `bad`.
pub fn parse(args: &[String]) -> Args {
    let mut a = Args::default();
    let mut i = 0;
    while i < args.len() {
        let s = args[i].clone();
        match s.as_str() {
            "--play" => a.play = true,
            "--simulate" | "--dry-run" => a.simulate = true,
            "--console" => a.console = true,
            "--convert" => a.convert = true,
            "--test-click" => a.test_click = true,
            "--collect-logs" => a.collect = true,
            "--test-collect" => {
                a.test_click = true;
                a.test_collect = true;
            }
            "--test-controller" => a.test_controller = true,
            "--test-pads" => {
                a.test_click = true;
                a.test_pads = true;
            }
            "--seconds" => a.seconds = value(args, &mut i, &mut a.bad, &s),
            "--help" | "-h" | "/?" => a.help = true,
            "--root" => a.root = value(args, &mut i, &mut a.bad, &s),
            "--game" => a.game = value(args, &mut i, &mut a.bad, &s),
            "--romfs" => a.romfs = value(args, &mut i, &mut a.bad, &s),
            "--user" => a.user = value(args, &mut i, &mut a.bad, &s),
            "--build-mod" => a.build_mod = value(args, &mut i, &mut a.bad, &s),
            "--botmatch" => a.botmatch = value(args, &mut i, &mut a.bad, &s),
            "--dump" => a.dump = value(args, &mut i, &mut a.bad, &s),
            "--converter" => a.converter = value(args, &mut i, &mut a.bad, &s),
            "--march" => a.march = value(args, &mut i, &mut a.bad, &s),
            "--jobs" => a.jobs = value(args, &mut i, &mut a.bad, &s),
            "--display-backend" => a.display_backend = value(args, &mut i, &mut a.bad, &s),
            "--game-lib" => a.game_lib = true,
            "--check-only" => a.check_only = true,
            "--selftest" => a.selftest = true,
            "--online-package" => a.online_package = value(args, &mut i, &mut a.bad, &s),
            "--online-plugin" => a.online_plugin = value(args, &mut i, &mut a.bad, &s),
            "--online-bridge" => a.online_bridge = value(args, &mut i, &mut a.bad, &s),
            "--online-real" => a.online_real = true,
            "--sync-online" => a.sync_online = true,
            "--check-update" => a.check_update = true,
            "--tune-record" | "--tune-apply" | "--tune-reset" => {
                if a.tune.is_some() {
                    a.bad = "give one of --tune-record, --tune-apply and --tune-reset".to_string();
                }
                a.tune = crate::tune::Action::parse(&s);
            }
            "--online-client" => a.online_client = value(args, &mut i, &mut a.bad, &s),
            "--online-switches" => a.online_switches = value(args, &mut i, &mut a.bad, &s),
            "--standin" => a.standin = value(args, &mut i, &mut a.bad, &s),
            "--test-online" => {
                a.test_click = true;
                a.test_online = value(args, &mut i, &mut a.bad, &s);
            }
            _ => a.bad = format!("unknown option {}", s),
        }
        i += 1;
    }
    let given = |v: &Option<String>| v.as_deref().map(|s| !s.is_empty()).unwrap_or(false);
    if let Some(b) = a.botmatch.as_deref() {
        if !b.is_empty() && b != "on" && b != "off" {
            a.bad = "--botmatch takes on or off".to_string();
        }
    }
    if let Some(m) = a.march.as_deref() {
        if !m.is_empty() && m != "v2" && m != "v3" {
            a.bad = "--march takes v2 or v3".to_string();
        }
    }
    if let Some(j) = a.jobs.as_deref() {
        if j.trim().parse::<i64>().map(|v| v < 0).unwrap_or(true) {
            a.bad = "--jobs takes a number of jobs".to_string();
        }
    }
    if let Some(b) = a.display_backend.as_deref() {
        if DisplayBackend::parse(b).is_none() {
            a.bad = "--display-backend takes auto, wayland or x11".to_string();
        }
    }
    if let Some(s) = a.online_switches.as_deref() {
        if !s.is_empty() && s != "on" && s != "off" {
            a.bad = "--online-switches takes on or off".to_string();
        }
    }
    if a.tune.is_some() && a.game_lib {
        a.bad = "the tuning needs the normal game build, not --game-lib".to_string();
    }
    if a.tune.is_some() && a.play {
        a.bad = "start the game with --play after the tuning job, not with it".to_string();
    }
    if given(&a.seconds) {
        let n = a.seconds.as_deref().unwrap_or_default();
        if !n.trim_start().parse::<f64>().map(|v| v > 0.0).unwrap_or(false) {
            a.bad = "--seconds takes a number of seconds".to_string();
        }
    }
    if let Some(t) = a.test_online.as_deref() {
        if !t.is_empty() && t != "standin" && t != "package" {
            a.bad = "--test-online takes standin or package".to_string();
        }
    }
    a
}

/// Help lines printed after the version banner.
pub const USAGE_LINES: &[&str] = &[
    "  (no option)            the window: Bot Match box and Play (\"Convert my game\" while there is no converted game)",
    crate::subcmd::USAGE,
    "  lift [args]            run <share>/scripts/lift.py through Python (WORK_DIR, GAME_DIR)",
    "  build [args]           run <share>/scripts/build.py and install afterglow_vk.so (WORK_DIR)",
    "  run [args]             run the built game via --play (WORK_DIR, GAME_DIR, plus extra args)",
    "  --play                 start at once, no window",
    "  --console              keep a console window for the launcher's own messages (Windows; the Advanced switch keeps it on)",
    "  --simulate             print what a start would do; nothing is written or started",
    "  --display-backend auto|wayland|x11   Linux: the game's display driver (auto follows the desktop; X11 runs through XWayland under Wayland)",
    "  --botmatch on|off      set the Bot Match switch and quit",
    "  --build-mod <folder>   write the Bot Match text into <folder> (a check)",
    "  --convert              convert your game without a window (exit code: the converter's); with --play then start it",
    "  --convert --simulate   check your game and print the conversion's steps (the converter's --dry-run); nothing is written",
    "  --dump <folder>        your unpacked game (exefs and romfs) for the conversion, instead of the one found",
    "  --march v2             convert for older processors",
    "  --jobs <n>             compile <n> files at a time (default: from free memory)",
    "  --game-lib             build game/afterglow_game.{dll,so,dylib} instead of the monolithic afterglow.exe",
    "  --check-only           check the game dump and write converter/game.txt, then stop",
    "  --converter <path>     the converter manifest.json, instead of converter/manifest.json",
    "  --tune-record          build a game that records a profile while you play (into <game>/pgo), without a window",
    "  --tune-apply           build the game again with the recorded profiles; --tune-reset goes back and removes them",
    "  --collect-logs         put the logs into \"afterglow-logs.zip\" in <game>/logs, this PC's details hidden in them;",
    "                         nothing is uploaded (the window's \"Collect my logs\")",
    "  --check-update         ask the release feed once and print whether a newer build exists; nothing is downloaded or",
    "                         changed (exit 0 up to date, 1 update available, 2 unavailable or failed). AG_UPDATE_CHANNEL",
    "                         picks stable or prerelease (unset: a pre-release build starts on prerelease, a stable or",
    "                         local build on stable); AG_UPDATE_URL overrides the feed; AG_AUTO_UPDATE=1",
    "                         checks at start (off by default); a Nix store build never checks (updates come from Nix,",
    "                         exit 2)",
    "  --test-click           (tests) the window is never shown: it presses its button once, logs what it says and closes;",
    "                         it never opens the folder picker",
    "  --test-collect         (tests) the same with the \"Collect my logs\" button",
    "  --test-controller      \"Test my controller\": the controllers and keys as the game reads them; the log gets what was",
    "                         found and the first presses (the window's own comes with the window)",
    "  --seconds <n>          with --test-controller: it ends by itself after n seconds",
    "  --test-pads            (tests) the window presses \"Test my controller\" once; with --test-click the check is never shown",
    "  --root <bundle>  --game <folder>  --romfs <folder>  --user <folder>   instead of the folders found",
    "  --online-package <tester package>   online with that package's sign-in (values are never shown or written)",
    "  --online-real          also when the package's servers are off this PC (owner gate G-real)",
    "  --online-plugin <dll>  --online-bridge <exe>   instead of <game>/online/libdusk_plugin.so and ag_bridge",
    "  --online-client v<n>   the package's test client v<n>: the game gets its nx2_switches.txt (default: the normal client)",
    "  --online-switches off  no nx2_switches.txt for the game (default on)",
    "  --sync-online          download or update the signed pc-online plugin files into <game>/online (reads",
    "                         AG_ONLINE_SYNC_SERVER, AG_ONLINE_SYNC_PASS, AG_ONLINE_SYNC_PUBKEY, and optional",
    "                         AG_ONLINE_SYNC_HOST, AG_ONLINE_SYNC_CHANNEL, AG_ONLINE_SYNC_CA)",
    "  The window's online package row keeps its choice as AG_ONLINE in config/launcher_env.txt (AG_ONLINE=off: none);",
    "  without one, --online-package decides",
    "  AG_LAUNCHER_NO_CONSOLE=1   (launcher environment, not launcher_env.txt) the sign-in and the game start",
    "                         without a console window; the sign-in's lines go to <game>/logs/launcher_signin.txt",
    "  AG_PYTHON=<python>     the Python that Lift and Build run (one with lz4, such as a venv's); default python3 on PATH",
    "  AG_LAUNCH_ARGS=<cmd>   wrapper/env/arguments applied to the game command (also in Settings -> Advanced -> Preferences)",
    "  The Bot Match switch is user/beta/botmatch.txt, the tester launcher's (the package's when this folder sits in one)",
];

pub fn usage() -> String {
    format!("Afterglow launcher {}\n{}", crate::version_string(), USAGE_LINES.join("\n"))
}

// ---- log and output ----
static NO_LOG: AtomicBool = AtomicBool::new(false); // (--simulate: the log file is left alone too)
static NO_CONSOLE: AtomicBool = AtomicBool::new(false); // (AG_LAUNCHER_NO_CONSOLE=1: sign-in and game)
static GAME_NO_CONSOLE: AtomicBool = AtomicBool::new(false); // (interactive GUI / direct-start: game only)
static DUMP: Mutex<Option<PathBuf>> = Mutex::new(None); // (--dump: a folder the log must not name)
static RELAY: Mutex<Option<Relay>> = Mutex::new(None); // (active game log relay waited on until exit)
static STANDIN: Mutex<Option<crate::standin::Plan>> = Mutex::new(None); // (--standin / AG_STANDIN_DIR: what prepare() read)
static ONLINE: Mutex<Option<crate::online::Plan>> = Mutex::new(None); // (--online-package: what prepare() read; start() uses it)

/// The game a start left running when no log relay owns it: wait_game waits on this instead of dropping the child.
enum GameProcess {
    Plain(std::process::Child),
    Online(crate::online::Started),
}
static GAME: Mutex<Option<GameProcess>> = Mutex::new(None);
/// The running game's pids, and whether Stop asked it to end (its exit code is then not a failure).
struct ActiveGame {
    pids: Vec<u32>,
    stop_requested: bool,
}
static ACTIVE_GAME: Mutex<ActiveGame> = Mutex::new(ActiveGame { pids: Vec::new(), stop_requested: false });
static ACTIVE_GAME_DONE: Condvar = Condvar::new();

fn set_active_game(pids: Vec<u32>) {
    if let Ok(mut g) = ACTIVE_GAME.lock() {
        g.pids = pids;
        g.stop_requested = false;
    }
}

struct ClearActiveGame;
impl Drop for ClearActiveGame {
    fn drop(&mut self) {
        if let Ok(mut g) = ACTIVE_GAME.lock() {
            g.pids.clear();
            ACTIVE_GAME_DONE.notify_all();
        }
    }
}

/// Reads `AG_LAUNCHER_NO_CONSOLE=1` from the launcher's own environment (before `launcher_env.txt`)
/// and removes it so child processes do not inherit it. When `hide_game_console` is true (interactive
/// GUI and direct-start launches), only the game starts without a console window while sign-in keeps
/// its console unless `AG_LAUNCHER_NO_CONSOLE=1` was explicitly set.
pub fn init_console_mode(hide_game_console: bool) {
    let quiet_all = env("AG_LAUNCHER_NO_CONSOLE") == "1";
    if quiet_all {
        NO_CONSOLE.store(true, Ordering::Relaxed);
    }
    if quiet_all || hide_game_console {
        GAME_NO_CONSOLE.store(true, Ordering::Relaxed);
    }
    std::env::remove_var("AG_LAUNCHER_NO_CONSOLE");
}

pub fn no_console() -> bool {
    NO_CONSOLE.load(Ordering::Relaxed)
}

pub fn game_no_console() -> bool {
    NO_CONSOLE.load(Ordering::Relaxed) || GAME_NO_CONSOLE.load(Ordering::Relaxed)
}

/// A start's local date/time stamp for log lines.
fn stamp() -> String {
    let out = std::process::Command::new("date").arg("+%Y-%m-%d %H:%M:%S").output();
    match out {
        Ok(o) if o.status.success() => String::from_utf8_lossy(&o.stdout).trim().to_string(),
        _ => String::new(),
    }
}

fn standin_of(l: &Layout) -> Option<PathBuf> {
    let mut by_env = false;
    let d = standin_dir(l, &mut by_env);
    if d.as_os_str().is_empty() {
        None
    } else {
        Some(d)
    }
}

/// A folder the log must not name (--dump, or the one the conversion found): set once, hidden in every line after.
pub fn set_dump(p: &Path) {
    if let Ok(mut g) = DUMP.lock() {
        *g = Some(p.to_path_buf());
    }
}

/// The redactor this launcher's log uses: this PC, its folders, the dump and the stand-in.
pub fn redactor(l: &Layout) -> crate::redact::Redact {
    let dump = DUMP.lock().ok().and_then(|g| g.clone());
    let standin = standin_of(l);
    redact_for(l, dump.as_deref(), standin.as_deref())
}

/// The environment as online/standin read it: absent names as None, empty values as Some("").
pub(crate) fn env_of(name: &str) -> Option<String> {
    if name == "AG_LAUNCHER_NO_CONSOLE" && no_console() {
        return Some("1".to_string());
    }
    std::env::var(name).ok()
}

/// The package's values a log must not hold: `online::Plan` secrets and stand-in addresses.
fn online_secrets() -> Vec<String> {
    let mut out: Vec<String> = Vec::new();
    if let Ok(g) = ONLINE.lock() {
        if let Some(p) = g.as_ref() {
            for v in [
                p.pass.clone(),
                p.name.clone(),
                p.room.clone(),
                p.console.clone(),
                p.server_id.clone(),
                p.npln_code.clone(),
                p.npln_secret.clone(),
                p.nsa_id.clone(),
                p.fd_host.clone(),
                p.relay_host.clone(),
            ] {
                out.push(v);
            }
            out.push(show(&p.ca));
            out.push(show(&p.plugin));
            out.push(show(&p.appdata));
        }
    }
    if let Ok(g) = STANDIN.lock() {
        if let Some(p) = g.as_ref() {
            out.extend(p.secrets.iter().cloned());
        }
    }
    out
}

/// The layout's online options as online::Options.
pub(crate) fn online_options(l: &Layout) -> crate::online::Options {
    match l.online.as_ref() {
        Some(o) => crate::online::Options {
            package: o.package.clone(),
            plugin: o.plugin.clone(),
            bridge: o.bridge.clone(),
            user: o.user.clone(),
            logs: o.logs.clone(),
            real: o.real,
            client: o.client.clone(),
            switches: o.switches,
            roaming: std::path::PathBuf::new(),
        },
        None => crate::online::Options::default(),
    }
}

/// Resolves the stand-in plan into `STANDIN` and environment; false leaves why in `status`.
fn use_standin(l: &Layout, status: &mut String) -> bool {
    if let Ok(mut g) = STANDIN.lock() {
        *g = None;
    }
    let mut by_env = false;
    let dir = standin_dir(l, &mut by_env);
    if dir.as_os_str().is_empty() {
        return true;
    }
    say(l, &crate::ways::standin_label(&dir, by_env));
    match crate::standin::plan(&dir, &l.game, &env_of) {
        Ok(p) => {
            for s in &p.lines {
                say(l, s);
            }
            for (k, v) in &p.vars {
                if v.is_empty() {
                    std::env::remove_var(k);
                } else {
                    std::env::set_var(k, v);
                }
            }
            let hide = env("HOS_CRASH_HIDE");
            std::env::set_var(
                "HOS_CRASH_HIDE",
                format!(
                    "{}{}",
                    if hide.is_empty() { String::new() } else { format!("{},", hide) },
                    crate::online::HIDDEN
                ),
            );
            if let Ok(mut g) = STANDIN.lock() {
                *g = Some(p);
            }
            true
        }
        Err(problem) => {
            *status = problem;
            say(l, status);
            false
        }
    }
}

/// Writes one timestamped, redacted line to console and `<game>/logs/launcher_log.txt` (skipped when `--simulate`).
/// PC's details hidden (the console shows it as it is).
/// Append one timestamped, redacted line to `<user>/launcher_log.txt` without echoing to stdout.
pub fn write_log(l: &Layout, line: &str) {
    if l.log_file.as_os_str().is_empty() || NO_LOG.load(Ordering::Relaxed) {
        return;
    }
    let dir = crate::util::parent(&l.log_file);
    if !dir.as_os_str().is_empty() {
        crate::util::make_dirs(&dir);
    }
    let r = redactor(l);
    let text = format!("{} {}\r\n", stamp(), r.apply(line));
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(&l.log_file) {
        let _ = f.write_all(text.as_bytes());
    }
}

pub fn say(l: &Layout, line: &str) {
    println!("{}", line);
    write_log(l, line);
}

// ---- the switch, the settings, the start ----
/// (the tester launcher's rule: "off" turns it off, missing = on; the switch file, else an older one; from = the file read)
pub fn botmatch_on(l: &Layout, from: &mut Option<PathBuf>) -> bool {
    let mut files: Vec<PathBuf> = vec![l.switch_file.clone()];
    files.extend(l.switch_old.iter().cloned());
    for f in files {
        let Some(text) = read_text(&f) else { continue };
        *from = Some(f);
        return !trim(&text).to_lowercase().starts_with("off");
    }
    *from = None;
    true
}

/// (one file: the older ones go once it is written)
pub fn set_botmatch(l: &Layout, on: bool) -> bool {
    if !write_text(&l.switch_file, if on { "on\r\n" } else { "off\r\n" }) {
        return false;
    }
    for f in &l.switch_old {
        let _ = std::fs::remove_file(f);
    }
    true
}

/// --botmatch on|off: writes the switch file and says so; --simulate only says what it would write.
fn botmatch_arg(l: &Layout, simulate: bool, on: bool) -> bool {
    let b = if on { "on" } else { "off" };
    let ok = simulate || set_botmatch(l, on);
    say(
        l,
        &if simulate {
            format!("Bot Match {} (simulate: {} is not written)", b, show(&l.switch_file))
        } else if ok {
            format!("Bot Match {} ({})", b, show(&l.switch_file))
        } else {
            format!("could not write {}", show(&l.switch_file))
        },
    );
    ok
}

/// The requested --botmatch value under --simulate (a real run already wrote the switch file).
fn simulate_botmatch(a: &Args) -> Option<bool> {
    if !a.simulate {
        return None;
    }
    match a.botmatch.as_deref() {
        Some("on") => Some(true),
        Some("off") => Some(false),
        _ => None,
    }
}

/// The Bot Match state and its line: a requested value (--simulate) wins over the switch file.
fn botmatch_preview(l: &Layout, requested: Option<bool>) -> (bool, String) {
    let mut from = None;
    let on = match requested {
        Some(on) => on,
        None => botmatch_on(l, &mut from),
    };
    let note = if requested.is_some() { "--botmatch".to_string() } else { switch_note(l, from.as_deref()) };
    (on, format!("Bot Match: {} ({})", if on { "on" } else { "off" }, note))
}

/// (the file the log names)
pub fn switch_note(l: &Layout, from: Option<&Path>) -> String {
    match from {
        None => format!("{}, not there: on", show(&l.switch_file)),
        Some(f) if show(f) != show(&l.switch_file) => {
            format!("{}; the switch is now {}", show(f), show(&l.switch_file))
        }
        Some(f) => show(f),
    }
}

/// Resolved command invocation after applying optional wrapper/env tokens from `AG_LAUNCH_ARGS`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LaunchSpec {
    pub program: PathBuf,
    pub args: Vec<String>,
    pub envs: Vec<(String, String)>,
}

fn parse_env_assign(tok: &str) -> Option<(&str, &str)> {
    let eq = tok.find('=')?;
    let key = &tok[..eq];
    let mut chars = key.chars();
    let first = chars.next()?;
    if !(first.is_ascii_alphabetic() || first == '_') {
        return None;
    }
    if !chars.all(|c| c.is_ascii_alphanumeric() || c == '_') {
        return None;
    }
    Some((key, &tok[eq + 1..]))
}

/// Splits shell-like launch arguments supporting `'...'`, `"..."`, and Unix backslash escapes.
pub fn split_launch_args(raw: &str) -> Result<Vec<String>, String> {
    let mut out = Vec::new();
    let mut cur = String::new();
    let mut in_tok = false;
    let mut quote: Option<char> = None;
    let mut chars = raw.trim().chars().peekable();
    while let Some(c) = chars.next() {
        if let Some(q) = quote {
            if c == q {
                quote = None;
            } else if q == '"' && c == '\\' && matches!(chars.peek(), Some('"' | '\\')) {
                cur.push(chars.next().unwrap());
            } else {
                cur.push(c);
            }
            continue;
        }
        if c.is_whitespace() {
            if in_tok {
                out.push(std::mem::take(&mut cur));
                in_tok = false;
            }
        } else if c == '\'' || c == '"' {
            in_tok = true;
            quote = Some(c);
        } else {
            in_tok = true;
            #[cfg(unix)]
            if c == '\\' {
                if let Some(next) = chars.next() {
                    cur.push(next);
                }
                continue;
            }
            cur.push(c);
        }
    }
    if quote.is_some() {
        return Err("Launch arguments has an unclosed quote.".to_string());
    }
    if in_tok {
        out.push(cur);
    }
    Ok(out)
}

/// Builds the executable, args, and extra env vars (`wrapper`, `VAR=val`, optional `%command%` placeholder).
pub fn build_launch_spec(game: &Path, game_args: &[String], raw: &str) -> Result<LaunchSpec, String> {
    let tokens = split_launch_args(raw)?;
    let mut envs = Vec::new();
    let mut idx = 0;
    while idx < tokens.len() {
        if let Some((k, v)) = parse_env_assign(&tokens[idx]) {
            envs.push((k.to_string(), v.to_string()));
            idx += 1;
        } else {
            break;
        }
    }
    let rest = &tokens[idx..];
    let game_str = game.to_string_lossy().into_owned();
    let mut full = Vec::new();
    if let Some(pos) = rest.iter().position(|t| t == "%command%") {
        full.extend(rest[..pos].iter().cloned());
        full.push(game_str);
        full.extend(game_args.iter().cloned());
        full.extend(rest[pos + 1..].iter().cloned());
    } else {
        full.extend(rest.iter().cloned());
        full.push(game_str);
        full.extend(game_args.iter().cloned());
    }
    let program = PathBuf::from(full.remove(0));
    Ok(LaunchSpec { program, args: full, envs })
}

fn format_cmd_token(s: &str) -> String {
    if s.starts_with("--") && !s.chars().any(char::is_whitespace) && !s.contains('"') {
        s.to_string()
    } else {
        format!("\"{}\"", s.replace('"', "\\\""))
    }
}

/// The game's arguments: its image, the folders, and `--console` from the Advanced switch.
fn game_args(l: &Layout) -> Vec<String> {
    let mut args = vec![
        show(&l.image),
        "--romfs".to_string(),
        show(&l.romfs),
        "--user".to_string(),
        show(&l.user),
    ];
    if crate::console::game_console_on(l) {
        args.push("--console".to_string());
    }
    args
}

/// The program and arguments that start the game: the loader only when AG_GAME_LIB=1,
/// otherwise the monolithic executable (never chosen by which file happens to exist).
pub fn launch_target(l: &Layout) -> (PathBuf, Vec<String>) {
    let args = game_args(l);
    if l.use_game_lib() {
        let exe = std::env::current_exe().unwrap_or_else(|_| l.exe.clone());
        let mut with_play = vec!["--play".to_string()];
        with_play.extend(args);
        (exe, with_play)
    } else {
        (l.exe.clone(), args)
    }
}

/// The program and arguments that prepare the game's shaders (`--prepare-shaders`):
/// the same target as a start (the loader with AG_GAME_LIB=1), so the image still
/// comes first for the loader.
pub fn prepare_target(l: &Layout) -> (PathBuf, Vec<String>) {
    let (program, mut args) = launch_target(l);
    args.push("--prepare-shaders".to_string());
    (program, args)
}

/// Whether `AG_START_DIRECT` is on in launcher_env.txt (or the environment).
pub fn direct_start_enabled(l: &Layout) -> bool {
    crate::ui::state::adv_knob("AG_START_DIRECT")
        .is_some_and(|k| k.is_active(&crate::envfile::setting(l, k.key)))
}

/// A double-click needs the window when the game is not ready or an update is available.
/// `None` means no update check ran (Nix-managed launcher).
pub fn direct_pending(
    badge: crate::ui::state::CheckBadge,
    update: Option<&Result<crate::updater::CheckOutcome, String>>,
) -> bool {
    badge != crate::ui::state::CheckBadge::Ready
        || matches!(update, Some(Ok(crate::updater::CheckOutcome::Available(_))))
}

/// The game's command line: the wrapper (if any), the exe, the image, then the folders quoted.
pub fn command_line(l: &Layout) -> String {
    command_line_with(l, None)
}

/// Like [`command_line`], with an optional command-line display backend overriding the saved ini value.
pub fn command_line_with(l: &Layout, display_backend: Option<DisplayBackend>) -> String {
    let launch_raw = crate::envfile::setting(l, "AG_LAUNCH_ARGS");
    let (target, args) = launch_target(l);
    let spec = match build_launch_spec(&target, &args, &launch_raw) {
        Ok(s) => s,
        Err(_) => LaunchSpec { program: target, args, envs: Vec::new() },
    };
    let mut envs = spec.envs;
    add_display_env(&mut envs, display_backend_for(l, display_backend));
    let mut parts: Vec<String> = envs.iter().map(|(k, v)| format!("{k}={}", format_cmd_token(v))).collect();
    parts.push(format_cmd_token(&show(&spec.program)));
    parts.extend(spec.args.iter().map(|a| format_cmd_token(a)));
    parts.join(" ")
}

/// The display backend a start uses: the command line wins, then the saved ini value.
pub fn display_backend_for(l: &Layout, display_backend: Option<DisplayBackend>) -> DisplayBackend {
    display_backend.unwrap_or_else(|| saved_display_backend(l))
}

fn saved_display_backend(l: &Layout) -> DisplayBackend {
    if l.game.as_os_str().is_empty() {
        return DisplayBackend::Auto;
    }
    let path = crate::ini::read_path(&l.game);
    let Ok(file) = crate::ini::Ini::load(&path) else { return DisplayBackend::Auto };
    let mut options = crate::options_model::Options::new();
    options.load(&file);
    DisplayBackend::from_code(options.get_i32("display_backend").unwrap_or(0))
}

/// The exact SDL environment for a backend. Auto leaves the environment alone,
/// so SDL keeps its own Wayland-then-X11 order.
fn display_envs(display_backend: DisplayBackend) -> Vec<(String, String)> {
    if !cfg!(target_os = "linux") {
        return Vec::new();
    }
    let Some(driver) = display_backend.sdl_driver() else { return Vec::new() };
    vec![
        ("SDL_VIDEODRIVER".to_string(), driver.to_string()),
        ("SDL_VIDEO_DRIVER".to_string(), driver.to_string()),
    ]
}

fn add_display_env(envs: &mut Vec<(String, String)>, display_backend: DisplayBackend) {
    for (name, value) in display_envs(display_backend) {
        envs.retain(|(existing, _)| !existing.eq_ignore_ascii_case(&name));
        envs.push((name, value));
    }
}

pub fn display_backend_arg(a: &Args) -> Option<DisplayBackend> {
    a.display_backend.as_deref().and_then(DisplayBackend::parse)
}

fn display_backend_note(display_backend: DisplayBackend) -> String {
    if !cfg!(target_os = "linux") {
        return if display_backend == DisplayBackend::Auto {
            "display backend: Auto".to_string()
        } else {
            "display backend: ignored on this platform (Linux only)".to_string()
        };
    }
    let env = display_envs(display_backend);
    if env.is_empty() {
        "display backend: Auto (SDL chooses Wayland or X11)".to_string()
    } else {
        let vars: Vec<String> = env.iter().map(|(k, v)| format!("{k}={v}")).collect();
        format!("display backend: {} ({})", display_backend.label(), vars.join(" "))
    }
}

/// Everything before the start; simulate = write nothing (the text mod and the switch stay as they are).
pub fn prepare(l: &Layout, simulate: bool, status: &mut String) -> bool {
    prepare_with_way(l, simulate, status, None)
}

/// Like `prepare`, with the window's online selection overriding saved `AG_ONLINE`:
/// the choice wins over AG_ONLINE, which wins over the two flags.
pub fn prepare_with_way(l: &Layout, simulate: bool, status: &mut String, window_choice: Option<&str>) -> bool {
    prepare_with_display(l, simulate, status, window_choice, None, None)
}

/// A game holds this folder's lock: no start, so its log, Bot Match text and bridge stay as they are.
fn refuse_busy_folder(l: &Layout, status: &mut String) -> bool {
    if !crate::ini::game_running(&l.game) {
        return false;
    }
    *status = "Afterglow is already running from this game folder".to_string();
    say(l, status);
    true
}

/// Like `prepare_with_way`, with a display backend and a requested botmatch (Some wins over the switch file).
pub fn prepare_with_display(
    l: &Layout,
    simulate: bool,
    status: &mut String,
    window_choice: Option<&str>,
    display_backend: Option<DisplayBackend>,
    botmatch: Option<bool>,
) -> bool {
    say(
        l,
        &format!(
            "Afterglow launcher {}{}",
            crate::VERSION,
            if simulate { " (simulate: nothing is written or started)" } else { "" }
        ),
    );
    if refuse_busy_folder(l, status) {
        return false;
    }
    if no_console() {
        say(l, "AG_LAUNCHER_NO_CONSOLE=1: the sign-in and the game start without a console window");
    } else if game_no_console() {
        say(l, "the game starts without a console window");
    }
    if !l.problem.is_empty() {
        *status = l.problem.clone();
        say(l, status);
        return false;
    }
    if !l.warning.is_empty() {
        say(l, &format!("warning: {}", l.warning)); // (the game starts: most of its files may still open)
    }
    if l.crash.is_some() {
        say(l, &crash_notice(l));
    }
    let fast = crate::fast::apply(l);
    if fast > 0 {
        say(l, &format!("Fast mode is on: {fast} speed settings"));
    }
    apply_env_file(l);
    if let Some(line) = crate::tune::apply(l) {
        say(l, &line);
    }
    say(l, &display_backend_note(display_backend_for(l, display_backend)));
    if let Err(problem) = split_launch_args(&crate::envfile::setting(l, "AG_LAUNCH_ARGS")) {
        *status = problem;
        say(l, status);
        return false;
    }
    if env("HOS_CRASH_REPORT").is_empty() {
        std::env::set_var("HOS_CRASH_REPORT", "1"); // (afterglow_crash.txt on a crash)
    }
    say(l, &format!("HOS_CRASH_REPORT={}", env("HOS_CRASH_REPORT")));
    let mut way_note = String::new();
    let way = pick_way(l, window_choice, &mut way_note, status);
    if !way_note.is_empty() {
        say(l, &way_note);
    }
    if way == Way::None && !status.is_empty() {
        say(l, status);
        return false;
    }
    let package = way == Way::Package;
    if package && standin_of(l).is_some() {
        say(l, "online: the stand-in is left out (the start signs in with --online-package)");
    }
    if way == Way::Standin && l.online.is_some() {
        say(l, "online package: left out (the start goes to the stand-in on this PC)");
    }
    if let Ok(mut g) = STANDIN.lock() {
        *g = None;
    }
    if way == Way::Standin && !use_standin(l, status) {
        return false;
    }
    let (mut on, botmatch_line) = botmatch_preview(l, botmatch);
    say(l, &botmatch_line);
    if on && simulate {
        say(l, &format!("would write the Bot Match text into {}", show(&l.mods)));
    } else if on {
        let (ok, msg) = crate::botmatch::install(&l.romfs, &l.mods);
        if ok {
            say(l, &msg);
        } else {
            // (as the tester launcher: a problem never blocks a start, the game is started as it is)
            on = false;
            say(l, &format!("Bot Match could not be added this time ({}): the game starts without it", msg));
            let (ok, why) = crate::botmatch::remove(&l.mods);
            if !ok {
                say(l, &why);
            }
        }
    } else if simulate {
        if is_dir(&l.mods) {
            say(l, &format!("would remove {}", show(&l.mods)));
        } else {
            say(l, "no Bot Match text to remove");
        }
    } else {
        let (ok, why) = crate::botmatch::remove(&l.mods);
        if !ok {
            say(l, &why);
        }
    }
    let mode = env("HOS_DUSK_FULLMAP");
    if on && mode != "1" && mode != "2" {
        std::env::set_var("HOS_DUSK_FULLMAP", "2");
    }
    if !on {
        std::env::remove_var("HOS_DUSK_FULLMAP");
    }
    say(
        l,
        &format!(
            "HOS_DUSK_FULLMAP={}",
            if on { env("HOS_DUSK_FULLMAP") } else { "(unset)".to_string() }
        ),
    );
    let online = env("HOS_FORCE_ONLINE");
    if package {
        say(l, "HOS_FORCE_ONLINE=1 (with the online package's settings at the start)");
    } else {
        say(
            l,
            &format!("HOS_FORCE_ONLINE={}", if online.is_empty() { "(unset)".to_string() } else { online.clone() }),
        );
    }
    if online != "1" && !package {
        say(
            l,
            &format!(
                "note: the game signs in before the hub{}: start with --online-package <tester package>",
                if on { ", and Bot Match comes with the regulation it reads online" } else { "" }
            ),
        );
    }
    {   // (names of what the game gets from the launcher's environment; values are not shown)
        let mut names = String::new();
        for (name, _) in std::env::vars() {
            if passed_name(&name) {
                if !names.is_empty() {
                    names.push(' ');
                }
                names.push_str(&name);
            }
        }
        say(l, &format!("game settings passed on: {}", if names.is_empty() { "(none)".to_string() } else { names }));
    }
    if let Ok(mut g) = ONLINE.lock() {
        *g = None;
    }
    if package {
        let opts = online_options(l);
        let mut lines: Vec<String> = Vec::new();
        let mut why: Option<String> = None;
        if simulate {
            say(
                l,
                &format!(
                    "online package: would run its sign-in first (beta\\beta_signin.ps1 {})",
                    if no_console() {
                        "without a window, its lines into launcher_signin.txt)"
                    } else {
                        "in a window of its own)"
                    }
                ),
            );
        } else {
            let (got, problem) = crate::online::checkin(&opts, &env_of);
            lines.extend(got);
            why = problem;
        }
        if let Some(w) = why {
            for s in &lines {
                say(l, s);
            }
            *status = w;
            say(l, status);
            return false;
        }
        let p = crate::online::plan(&opts, &env_of);
        lines.extend(p.lines.iter().cloned());
        for s in &lines {
            say(l, s);
        }
        if !p.on || !p.problem.is_empty() {
            *status = if p.problem.is_empty() {
                "Online: the package could not be read.".to_string()
            } else {
                p.problem.clone()
            };
            say(l, status);
            return false;
        }
        if let Ok(mut g) = ONLINE.lock() {
            *g = Some(p);
        }
    }
    say(l, &format!("start: {} (in {})", command_line_with(l, display_backend), show(&l.game)));
    *status = if on {
        "Bot Match on: Battle Remembrance > Tutorials lists Bot Match (Solo) and (Duo).".to_string()
    } else {
        "Bot Match off.".to_string()
    };
    true
}

/// Starts the game with its output captured through `gamelog::Relay`; false leaves why in `status`.
pub fn start(l: &Layout, status: &mut String) -> bool {
    start_for_play(l, status, false)
}

/// Like [`start`], but when `detach_log` is true writes game output straight to the rotated log file so quitting the launcher cannot break a pipe.
pub fn start_for_play(l: &Layout, status: &mut String, detach_log: bool) -> bool {
    start_for_play_with(l, status, detach_log, None)
}

/// Like [`start_for_play`], with a command-line display backend overriding the saved one.
pub fn start_for_play_with(
    l: &Layout,
    status: &mut String,
    detach_log: bool,
    display_backend: Option<DisplayBackend>,
) -> bool {
    if refuse_busy_folder(l, status) {
        return false;
    }
    let mut relay: Option<Relay> = None;
    let mut detached_log: Option<(PathBuf, std::fs::File)> = None;
    if gamelog::enabled() {
        let header = format!(
            "afterglow game log through Afterglow launcher {}. Hidden: {}.",
            crate::VERSION,
            HIDDEN_LABELS
        );
        let log_dir = if l.logs_dir.as_os_str().is_empty() { &l.game } else { &l.logs_dir };
        if detach_log {
            match gamelog::open_detached(log_dir, &header) {
                Ok(x) => detached_log = Some(x),
                Err(problem) => say(l, &problem),
            }
        } else {
            let mut r = redactor(l);
            for v in online_secrets() {
                r.value(&v, "<hidden>");
            }
            match Relay::open(log_dir, r, &header) {
                Ok(x) => relay = Some(x),
                Err(problem) => say(l, &problem),
            }
        }
    }
    let (target, args) = launch_target(l);
    let launch_raw = crate::envfile::setting(l, "AG_LAUNCH_ARGS");
    let mut spec = match build_launch_spec(&target, &args, &launch_raw) {
        Ok(s) => s,
        Err(problem) => {
            if let Some(mut r) = relay.take() {
                r.abandon();
            }
            *status = problem;
            say(l, status);
            return false;
        }
    };
    add_display_env(&mut spec.envs, display_backend_for(l, display_backend));
    let plan = ONLINE.lock().ok().and_then(|g| g.clone()).filter(|p| p.on);
    if let Some(p) = plan {
        let stdio = if detach_log {
            detached_log.as_ref().and_then(|(_, out)| {
                let null = if cfg!(windows) { "NUL" } else { "/dev/null" };
                let null = std::fs::OpenOptions::new().read(true).write(true).open(null).ok()?;
                Some((null, out.try_clone().ok()?))
            })
        } else {
            relay.as_ref().and_then(|r| r.child_files())
        };
        let play_env = |k: &str| {
            if k == "AG_LAUNCH_ARGS" {
                (!launch_raw.is_empty()).then(|| launch_raw.clone())
            } else {
                env_of(k)
            }
        };
        let res = crate::online::start_game(
            &p,
            &target,
            &args,
            &l.game,
            &play_env,
            stdio.as_ref().map(|(i, o)| (i, o)),
            game_no_console(),
        );
        drop(stdio);
        return match res {
            Ok(mut st) => {
                for s in &st.lines {
                    say(l, s);
                }
                say(l, &format!("started, process {}", st.game_pid));
                if detach_log {
                    if let Some((path, _)) = detached_log.take() {
                        say(l, &format!("the game's log: {}", show(&path)));
                    }
                    return true;
                }
                let mut pids = vec![st.game_pid];
                if st.bridge_pid > 0 {
                    pids.push(st.bridge_pid);
                }
                if let Some(mut r) = relay.take() {
                    let path = r.path().to_path_buf();
                    if let Some(b) = st.bridge.take() {
                        r.keep(b);
                    }
                    r.started(st.game);
                    set_active_game(r.pids());
                    say(
                        l,
                        &format!(
                            "the game's log: {}{}",
                            show(&path),
                            if game_no_console() { "" } else { " (and its window)" }
                        ),
                    );
                    if let Ok(mut g) = RELAY.lock() {
                        *g = Some(r);
                    }
                } else {
                    set_active_game(pids);
                    if let Ok(mut g) = GAME.lock() {
                        *g = Some(GameProcess::Online(st));
                    }
                }
                true
            }
            Err(problem) => {
                if let Some(mut r) = relay.take() {
                    r.abandon();
                }
                *status = problem;
                say(l, status);
                false
            }
        };
    }
    let mut cmd = std::process::Command::new(&spec.program);
    cmd.args(&spec.args)
        .envs(spec.envs)
        .current_dir(&l.game);
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        cmd.process_group(0);
    }
    #[cfg(windows)]
    if game_no_console() {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(crate::online::CREATE_NO_WINDOW);
    }
    let spawned = if detach_log {
        if let Some((_, ref f)) = detached_log {
            match (f.try_clone(), f.try_clone()) {
                (Ok(out), Ok(err)) => {
                    cmd.stdin(std::process::Stdio::null())
                        .stdout(std::process::Stdio::from(out))
                        .stderr(std::process::Stdio::from(err));
                }
                _ => {
                    cmd.stdin(std::process::Stdio::null());
                }
            }
        } else {
            cmd.stdin(std::process::Stdio::null());
        }
        cmd.spawn()
    } else {
        match relay.as_ref() {
            Some(r) => r.spawn(&mut cmd),
            None => cmd.spawn(),
        }
    };
    match spawned {
        Ok(child) => {
            say(l, &format!("started, process {}", child.id()));
            if detach_log {
                if let Some((path, _)) = detached_log.take() {
                    say(l, &format!("the game's log: {}", show(&path)));
                }
                return true;
            }
            set_active_game(vec![child.id()]);
            if let Some(mut r) = relay.take() {
                let path = r.path().to_path_buf();
                r.started(child);
                say(
                    l,
                    &format!(
                        "the game's log: {}{}",
                        show(&path),
                        if game_no_console() { "" } else { " (and its window)" }
                    ),
                );
                if let Ok(mut g) = RELAY.lock() {
                    *g = Some(r);
                }
            } else if let Ok(mut g) = GAME.lock() {
                *g = Some(GameProcess::Plain(child));
            }
            true
        }
        Err(e) => {
            if let Some(mut r) = relay.take() {
                r.abandon();
            }
            *status = match e.raw_os_error() {
                Some(n) => format!("The game could not be started (error {}: {}).", n, e),
                None => format!("The game could not be started ({}).", e),
            };
            say(l, status);
            false
        }
    }
}

/// The launcher stays while the game runs (its lines go to the file through the launcher); the end in the launcher's log.
/// The exit code, or None when no game ran or Stop ended it.
pub fn wait_game(l: &Layout) -> Option<u32> {
    let _clear_game = ClearActiveGame;
    let code = if let Some(mut r) = RELAY.lock().ok().and_then(|mut g| g.take()) {
        r.finish()
    } else {
        let mut game = GAME.lock().ok().and_then(|mut g| g.take())?;
        match &mut game {
            GameProcess::Plain(child) => child.wait().map(|s| s.code().unwrap_or(1) as u32).unwrap_or(1),
            GameProcess::Online(started) => started.wait().map(|s| s.code().unwrap_or(1) as u32).unwrap_or(1),
        }
    };
    say(l, &format!("the game ended, exit code 0x{:08x}", code));
    let log_dir = if l.logs_dir.as_os_str().is_empty() { &l.game } else { &l.logs_dir };
    if let Ok(text) = std::fs::read_to_string(log_dir.join("afterglow_log.txt")) {
        let launch_args = crate::envfile::setting(l, "AG_LAUNCH_ARGS");
        if let Some(note) = gamelog::empty_wrapped_log_note(&text, &launch_args) {
            say(l, &note);
        }
    }
    let stopped = ACTIVE_GAME.lock().map(|g| g.stop_requested).unwrap_or(false);
    (!stopped).then_some(code)
}

/// Stops the running game started from this launcher process; false when none is active.
pub fn stop_game(l: &Layout) -> bool {
    let pids = match ACTIVE_GAME.lock() {
        Ok(mut g) if !g.pids.is_empty() => {
            g.stop_requested = true;
            g.pids.clone()
        }
        _ => return false,
    };
    say(l, "stopping the running game");
    #[cfg(unix)]
    {
        for &pid in &pids {
            crate::rebuild::signal_group(pid, 15);
        }
        if let Ok(mut guard) = ACTIVE_GAME.lock() {
            let deadline = std::time::Instant::now() + std::time::Duration::from_millis(300);
            while !guard.pids.is_empty() {
                let rem = deadline.saturating_duration_since(std::time::Instant::now());
                if rem.is_zero() {
                    break;
                }
                let res = ACTIVE_GAME_DONE.wait_timeout(guard, rem);
                guard = match res {
                    Ok((g, _)) => g,
                    Err(_) => return true,
                };
            }
            for &pid in guard.pids.iter() {
                crate::rebuild::signal_group(pid, 9);
            }
        }
    }
    #[cfg(windows)]
    for &pid in &pids {
        crate::rebuild::terminate_process(pid);
    }
    true
}

/// Whether the arguments are a console job: `run_args` answers them and returns
/// without opening the window. The window (src/main.rs) asks this before it starts
/// gpui, so every branch of `run_args` that returns before `ops::window` must be
/// named here (the test `console_job_covers_every_windowless_flag` holds the list).
/// `--test-click` and its aliases keep the window for every flag, as automated tests.
pub fn console_job(a: &Args) -> bool {
    let given = |v: &Option<String>| v.as_deref().map(|s| !s.is_empty()).unwrap_or(false);
    !a.bad.is_empty()
        || a.help
        || a.check_update
        || a.sync_online
        || a.test_controller
        || (a.collect && !a.test_click)
        || (given(&a.botmatch) && !a.test_click)
        || (given(&a.build_mod) && !a.test_click)
        || (a.selftest && !a.test_click)
        || (a.convert && !a.test_click)
        || (a.tune.is_some() && !a.test_click)
        || ((a.play || a.simulate) && !a.test_click)
}

/// Entry point for standalone CLI invocations; opens the GUI window if no batch subcommand ran.
pub fn run() -> i32 {
    run_args(std::env::args().skip(1).collect())
}

pub fn run_args(args: Vec<String>) -> i32 {
    init_console_mode(false); // (before launcher_env.txt)
    let a = parse(&args);
    if a.check_update && a.bad.is_empty() && !a.help {
        // Read-only: asks the feed once and prints the verdict; nothing is downloaded or changed.
        return crate::updater::cli_check();
    }
    if a.sync_online && a.bad.is_empty() && !a.help {
        let l = find_layout(&a);
        return match run_sync_online(&l) {
            Ok(msg) => {
                println!("{msg}");
                0
            }
            Err(why) => {
                eprintln!("online sync failed: {why}");
                1
            }
        };
    }
    crate::updater::startup_cleanup();
    NO_LOG.store(a.simulate && !a.test_click, Ordering::Relaxed); // (--test-click: the log is the test's answer)
    let l = find_layout(&a);
    // A Windows update script writes _update/error.txt when it could not swap; say so once.
    if let Some(err) = crate::updater::startup_update_error() {
        say(&l, &err);
    }
    if let Some(d) = a.dump.as_deref() {
        if let Ok(mut g) = DUMP.lock() {
            *g = Some(full(d));
        }
    }
    if !a.bad.is_empty() || a.help {
        say(
            &Layout::default(),
            &if a.bad.is_empty() { usage() } else { format!("{}\n{}", a.bad, usage()) },
        );
        return if a.bad.is_empty() { 0 } else { 2 };
    }
    if a.test_controller {
        say(&l, &format!("Afterglow launcher {} (controller check)", crate::VERSION));
        // (the window's "Test my controller" without the window: the reading and the first presses go to the log)
        let lay = l.clone();
        let mut check = crate::padcheck::Check::new(&l.game, Box::new(move |s: &str| say(&lay, s)));
        let seconds = a.seconds.as_deref().and_then(|s| s.trim().parse::<f64>().ok()).unwrap_or(0.0);
        check.run_hidden(seconds);
        return 0;
    }
    if a.collect && !a.test_click {
        return crate::ops::collect_logs(&l);
    }
    if let Some(b) = a.botmatch.as_deref().filter(|b| !b.is_empty()) {
        if !a.test_click {
            let ok = botmatch_arg(&l, a.simulate, b == "on");
            if !ok || !(a.play || a.simulate || a.convert) {
                return if ok { 0 } else { 1 };
            }
        }
    }
    if let Some(dir) = a.build_mod.as_deref().filter(|d| !d.is_empty()) {
        if !a.test_click {
            if l.romfs.as_os_str().is_empty() {
                say(&l, "the game's romfs was not found: give --romfs");
                return 1;
            }
            let (ok, message) = crate::botmatch::install(&l.romfs, &full(dir));
            say(&l, &format!("{}{}", if ok { "" } else { "failed: " }, message));
            return if ok { 0 } else { 1 };
        }
    }
    if a.selftest && !a.test_click {
        return crate::ops::selftest(&l, &a);
    }
    if let Some(action) = a.tune.filter(|_| !a.test_click) {
        return crate::tune::run(&l, &a, action);
    }
    if a.convert && !a.test_click {
        return crate::ops::convert(&l, &a);
    }
    if (a.play || a.simulate) && !a.test_click {
        let mut status = String::new();
        let display_backend = display_backend_arg(&a);
        let mut ok = prepare_with_display(&l, a.simulate, &mut status, None, display_backend, simulate_botmatch(&a));
        if ok && a.starts_game() {
            ok = start_for_play_with(&l, &mut status, false, display_backend);
        }
        if ok {
            say(&l, &status); // (a problem was said where it was found)
        }
        wait_game(&l);
        return if ok { 0 } else { 1 };
    }
    // (a console job that fell through every branch above would open a window and never
    // return on a headless runner: fail here instead of hanging the job that runs it)
    assert!(!console_job(&a), "console job {:?} reached the window", args);
    crate::ops::window(&l)
}

/// AG_ONLINE_SYNC_PUBKEY: the key itself (XML or PEM), or else the path of a file holding it.
fn sync_pubkey(raw: &str) -> Result<String, String> {
    let text = raw.trim().trim_start_matches('\u{feff}');
    if text.is_empty() || text.starts_with('<') || text.starts_with("-----BEGIN") {
        return Ok(text.to_string());
    }
    std::fs::read_to_string(text).map_err(|e| match e.kind() {
        std::io::ErrorKind::NotFound => format!("AG_ONLINE_SYNC_PUBKEY: file not found: {}", text),
        _ => format!("AG_ONLINE_SYNC_PUBKEY: could not read {}: {}", text, e),
    })
}

fn run_sync_online(l: &Layout) -> Result<String, String> {
    let dest_dir = if !l.game.as_os_str().is_empty() {
        l.game.join("online")
    } else if !l.root.as_os_str().is_empty() {
        l.root.join("online")
    } else {
        PathBuf::from("online")
    };
    if let Some(g) = dest_dir.parent().filter(|g| crate::ini::game_running(g)) {
        let shown = if g.as_os_str().is_empty() { Path::new(".") } else { g };
        return Err(format!("the game is running from {}", shown.display()));
    }
    let pubkey = sync_pubkey(&env("AG_ONLINE_SYNC_PUBKEY"))?;
    let ca_raw = env("AG_ONLINE_SYNC_CA");
    let cfg = crate::online_sync::SyncConfig {
        server: env("AG_ONLINE_SYNC_SERVER"),
        host_header: {
            let h = env("AG_ONLINE_SYNC_HOST");
            if h.is_empty() {
                crate::online_sync::DEFAULT_HOST_HEADER.to_string()
            } else {
                h
            }
        },
        pass: env("AG_ONLINE_SYNC_PASS"),
        channel: {
            let c = env("AG_ONLINE_SYNC_CHANNEL");
            if c.is_empty() {
                crate::online_sync::DEFAULT_CHANNEL.to_string()
            } else {
                c
            }
        },
        ca_cert: (!ca_raw.is_empty()).then(|| PathBuf::from(ca_raw)),
        pubkey,
        dest_dir,
        ..Default::default()
    };
    let rep = crate::online_sync::sync_channel(&cfg)?;
    Ok(format!(
        "online sync: channel {} v{} ok (downloaded {}, up-to-date {}, removed {})",
        rep.channel,
        rep.version,
        rep.downloaded.len(),
        rep.skipped.len(),
        rep.removed.len()
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn args(v: &[&str]) -> Vec<String> {
        v.iter().map(|s| s.to_string()).collect()
    }

    #[test]
    fn parse_reads_the_options() {
        let a = parse(&args(&["--play", "--simulate", "--botmatch", "on", "--root", "/b", "--seconds", "2.5"]));
        assert!(a.play && a.simulate && a.bad.is_empty());
        assert!(!a.starts_game() && parse(&args(&["--play"])).starts_game());
        assert_eq!(a.botmatch.as_deref(), Some("on"));
        assert_eq!(a.root.as_deref(), Some("/b"));
        assert_eq!(a.seconds.as_deref(), Some("2.5"));
        assert_eq!(parse(&args(&["--test-pads"])).test_click, true);
        assert_eq!(parse(&args(&["-h"])).help, true);
        assert_eq!(parse(&args(&["/?"])).help, true);
        assert_eq!(parse(&args(&["--online-real"])).online_real, true);
        assert_eq!(parse(&args(&["--console"])).console, true);
        assert!(!parse(&args(&[])).console);
        assert_eq!(parse(&args(&["--sync-online"])).sync_online, true);
        assert_eq!(parse(&args(&["--display-backend", "x11"])).display_backend.as_deref(), Some("x11"));
        assert_eq!(DisplayBackend::parse("X11"), Some(DisplayBackend::X11));
        assert_eq!(DisplayBackend::parse("xwayland"), None);
    }

    #[test]
    fn parse_takes_one_tuning_job() {
        use crate::tune::Action;
        for (flag, want) in [("--tune-record", Action::Record), ("--tune-apply", Action::Apply), ("--tune-reset", Action::Reset)] {
            let a = parse(&args(&[flag]));
            assert_eq!((a.tune, a.bad.as_str()), (Some(want), ""));
        }
        assert_eq!(parse(&args(&["--convert"])).tune, None);
        assert!(!parse(&args(&["--tune-record", "--tune-apply"])).bad.is_empty());
        assert!(!parse(&args(&["--tune-record", "--game-lib"])).bad.is_empty());
        assert!(!parse(&args(&["--play", "--tune-record"])).bad.is_empty());
    }

    #[test]
    fn simulate_leaves_the_bot_match_switch_unwritten() {
        let l = layout("botmatch_simulate");
        assert!(botmatch_arg(&l, true, true));
        assert!(!l.switch_file.exists());
        assert!(botmatch_arg(&l, false, true));
        assert_eq!(std::fs::read_to_string(&l.switch_file).unwrap(), "on\r\n");
        let _ = std::fs::remove_dir_all(&l.root);
    }

    #[test]
    fn simulate_botmatch_off_previews_off() {
        let l = layout("botmatch_sim_off");
        let a = parse(&args(&["--botmatch", "off", "--play", "--simulate"]));
        let (on, line) = botmatch_preview(&l, simulate_botmatch(&a));
        assert!(!on);
        assert_eq!(line, "Bot Match: off (--botmatch)");
        assert!(!l.switch_file.exists());
        let _ = std::fs::remove_dir_all(&l.root);
    }

    #[test]
    fn parse_checks_the_values() {
        assert_eq!(parse(&args(&["--botmatch", "yes"])).bad, "--botmatch takes on or off");
        assert_eq!(parse(&args(&["--march", "v1"])).bad, "--march takes v2 or v3");
        assert_eq!(parse(&args(&["--online-switches", "no"])).bad, "--online-switches takes on or off");
        assert_eq!(parse(&args(&["--seconds", "0"])).bad, "--seconds takes a number of seconds");
        assert_eq!(parse(&args(&["--seconds", "x"])).bad, "--seconds takes a number of seconds");
        assert_eq!(parse(&args(&["--test-online", "both"])).bad, "--test-online takes standin or package");
        assert_eq!(parse(&args(&["--display-backend", "xwayland"])).bad, "--display-backend takes auto, wayland or x11");
        assert_eq!(parse(&args(&["--display-backend", "glx"])).bad, "--display-backend takes auto, wayland or x11");
        assert_eq!(parse(&args(&["--nope"])).bad, "unknown option --nope");
        assert_eq!(parse(&args(&["--root"])).bad, "missing value after --root");
    }

    /// Every branch of `run_args` that returns before `ops::window` (the flags the
    /// launcher answers on the console), and the ones that must still open it.
    #[test]
    fn console_job_covers_every_windowless_flag() {
        // Each of these is answered by run_args and returns there: main.rs must not start
        // gpui for it, or the job hangs on a machine with no one to close the window.
        for v in [
            &["--selftest"][..],
            &["--help"],
            &["-h"],
            &["--nope"], // a.bad: the usage and exit 2
            &["--check-update"],
            &["--sync-online"],
            &["--test-controller"],
            &["--collect-logs"],
            &["--botmatch", "on"],
            &["--botmatch", "off"],
            &["--build-mod", "/b"],
            &["--convert"],
            &["--convert", "--simulate"],
            &["--tune-record"],
            &["--tune-apply", "--simulate"],
            &["--tune-reset"],
            &["--play"],
            &["--simulate"],
            &["--dry-run"],
            &["--botmatch", "on", "--play"], // (the switch, then the start)
        ] {
            assert!(console_job(&parse(&args(v))), "{:?} must be a console job", v);
        }
        // The window, and the window's own test modes: these must not be taken for a job.
        for v in [
            &[][..],
            &["--test-click"],
            &["--test-collect"],
            &["--test-pads"],
            &["--test-online", "standin"],
            &["--test-online", "package"],
            &["--collect-logs", "--test-click"], // (the window's button, not the job)
            &["--convert", "--test-click"],
            &["--tune-record", "--test-click"],
            &["--selftest", "--test-click"],
        ] {
            assert!(!console_job(&parse(&args(v))), "{:?} must open the window", v);
        }
    }

    #[test]
    fn sync_pubkey_takes_a_key_or_a_file() {
        for key in ["", "<RSAKeyValue/>", "-----BEGIN PUBLIC KEY-----\nAA"] {
            assert_eq!(sync_pubkey(key).as_deref(), Ok(key));
        }
        let dir = crate::util::TestDir::new("cli_sync_pubkey");
        let file = dir.path().join("key.xml");
        let name = file.to_str().unwrap();
        assert!(sync_pubkey(name).unwrap_err().contains("file not found"));
        std::fs::write(&file, "<RSAKeyValue/>").unwrap();
        assert_eq!(sync_pubkey(name).as_deref(), Ok("<RSAKeyValue/>"));
    }

    #[test]
    fn usage_names_every_option() {
        let u = usage();
        let head = format!("Afterglow launcher {}\n  (no option)", crate::version_string());
        assert!(u.starts_with(&head), "{:?}", &u[..head.len().min(60)]);
        for line in [
            "  --play                 start at once, no window",
            "  --simulate             print what a start would do; nothing is written or started",
            "  --display-backend auto|wayland|x11   Linux: the game's display driver (auto follows the desktop; X11 runs through XWayland under Wayland)",
            "  --botmatch on|off      set the Bot Match switch and quit",
            "  --build-mod <folder>   write the Bot Match text into <folder> (a check)",
            "  --root <bundle>  --game <folder>  --romfs <folder>  --user <folder>   instead of the folders found",
            "  --tune-record          build a game that records a profile while you play (into <game>/pgo), without a window",
            "  --tune-apply           build the game again with the recorded profiles; --tune-reset goes back and removes them",
            "  --online-switches off  no nx2_switches.txt for the game (default on)",
        ] {
            assert!(u.contains(line), "{:?}", line);
        }
        assert!(u.ends_with(
            "  The Bot Match switch is user/beta/botmatch.txt, the tester launcher's (the package's when this folder sits in one)"
        ));
    }

    #[test]
    fn command_line_quotes_the_folders() {
        let mut l = Layout::default();
        l.exe = PathBuf::from("/b/game/afterglow");
        l.image = PathBuf::from("/b/game/sa/image/image.bin");
        l.romfs = PathBuf::from("/b/romfs");
        l.user = PathBuf::from("/b/user");
        assert_eq!(
            command_line(&l),
            "\"/b/game/afterglow\" \"/b/game/sa/image/image.bin\" --romfs \"/b/romfs\" --user \"/b/user\""
        );
    }

    #[test]
    fn the_game_console_switch_adds_the_flag() {
        let l = layout("game_console");
        std::fs::create_dir_all(&l.config_dir).unwrap();
        assert!(!command_line(&l).contains("--console"));
        std::fs::write(&l.env_file, "AG_GAME_CONSOLE=1\n").unwrap();
        assert!(command_line(&l).ends_with("--console"), "{}", command_line(&l));
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    fn layout(tag: &str) -> Layout {
        let keep = crate::util::TestDir::new(&format!("cli_{}", tag)); // (under the target dir, not /tmp)
        let dir = keep.path().to_path_buf();
        std::mem::forget(keep); // (the test's layout points into it: it goes with the test's own remove_dir_all)
        std::fs::create_dir_all(dir.join("user")).unwrap();
        let mut l = Layout::default();
        l.root = dir.clone();
        l.game = dir.join("game");
        l.user = dir.join("user");
        l.config_dir = l.game.join("config");
        l.logs_dir = l.game.join("logs");
        l.env_file = l.config_dir.join("launcher_env.txt");
        l.log_file = l.logs_dir.join("launcher_log.txt");
        l.switch_file = l.user.join("beta").join("botmatch.txt");
        l.switch_old = vec![l.user.join("botmatch.txt")];
        l
    }

    #[test]
    fn a_second_start_on_a_busy_folder_refuses() {
        let l = layout("second_copy");
        let lock = crate::ini::write_path(&l.game).with_file_name(crate::ini::LOCK_NAME);
        std::fs::create_dir_all(&l.logs_dir).unwrap();
        std::fs::create_dir_all(&l.config_dir).unwrap();
        std::fs::write(l.logs_dir.join("afterglow_log.txt"), "the running game's log").unwrap();
        let held = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(false).open(&lock).unwrap();
        held.try_lock().unwrap(); // (a second handle, as the running game holds it)
        let mut status = String::new();
        assert!(!prepare_with_display(&l, false, &mut status, None, None, None));
        assert_eq!(status, "Afterglow is already running from this game folder");
        status.clear();
        assert!(!start_for_play_with(&l, &mut status, false, None));
        assert_eq!(status, "Afterglow is already running from this game folder");
        assert_eq!(std::fs::read_to_string(l.logs_dir.join("afterglow_log.txt")).unwrap(), "the running game's log");
        assert!(!l.logs_dir.join("afterglow_log.1.txt").exists()); // (not rotated)
        assert!(std::fs::read_to_string(&l.log_file).unwrap().contains("already running from this game folder"));
        drop(held);
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn run_sync_online_refuses_when_game_running() {
        let l = layout("sync_online_busy");
        let lock = crate::ini::write_path(&l.game).with_file_name(crate::ini::LOCK_NAME);
        std::fs::create_dir_all(lock.parent().unwrap()).unwrap();
        let held = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(false).open(&lock).unwrap();
        held.try_lock().unwrap(); // (a second handle, as the running game holds it)
        let e = run_sync_online(&l).unwrap_err();
        assert!(e.contains("the game is running"), "{e}");
        assert!(!l.game.join("online").exists());
        drop(held);
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn the_switch_is_on_unless_off() {
        let l = layout("switch");
        let mut from = None;
        assert!(botmatch_on(&l, &mut from)); // (not there: on)
        assert!(from.is_none());
        assert_eq!(switch_note(&l, None), format!("{}, not there: on", show(&l.switch_file)));
        assert!(set_botmatch(&l, false));
        let mut from = None;
        assert!(!botmatch_on(&l, &mut from));
        assert_eq!(from.as_deref(), Some(l.switch_file.as_path()));
        assert_eq!(switch_note(&l, from.as_deref()), show(&l.switch_file));
        assert!(set_botmatch(&l, true));
        std::fs::remove_file(&l.switch_file).unwrap();
        std::fs::write(l.user.join("botmatch.txt"), "off\r\n").unwrap();
        let mut from = None;
        assert!(!botmatch_on(&l, &mut from)); // (the older switch)
        assert_eq!(
            switch_note(&l, from.as_deref()),
            format!("{}; the switch is now {}", show(&l.user.join("botmatch.txt")), show(&l.switch_file))
        );
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn say_writes_the_date_and_hides_the_folder() {
        let l = layout("say");
        say(&l, &format!("open {}", show(&l.root)));
        let text = std::fs::read_to_string(&l.log_file).unwrap();
        assert!(text.ends_with("open <Afterglow>\r\n"), "{:?}", text);
        assert!(text.len() > 20 && text.as_bytes()[4] == b'-', "{:?}", text); // (2026-...)
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn launch_target_uses_the_loader_only_when_ag_game_lib_is_one() {
        let mut l = layout("loader_target");
        l.image = l.game.join("sa").join("image").join("image.bin");
        std::fs::create_dir_all(&l.game).unwrap();
        std::fs::create_dir_all(&l.config_dir).unwrap();
        std::fs::write(&l.env_file, b"AG_GAME_LIB=1\r\n").unwrap();
        // With the knob on, the loader is chosen even when the library is missing.
        let (program, args) = launch_target(&l);
        assert_eq!(program, std::env::current_exe().unwrap());
        assert_eq!(args[0], "--play");
        assert_eq!(args[1], show(&l.image));
        assert!(command_line(&l).contains(" --play "));
        std::fs::write(l.game.join(crate::layout::game_lib_name()), b"lib").unwrap();
        // With the knob off, a (possibly stale) library must not shadow the monolithic exe.
        std::fs::write(&l.env_file, b"AG_GAME_LIB=0\r\n").unwrap();
        let (program, args) = launch_target(&l);
        assert_eq!(program, l.exe.clone());
        assert_eq!(args[0], show(&l.image));
        assert!(!command_line(&l).contains(" --play "));
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn prepare_target_appends_the_flag_to_both_launch_forms() {
        let mut l = layout("prepare_target");
        l.image = l.game.join("sa").join("image").join("image.bin");
        std::fs::create_dir_all(&l.game).unwrap();
        std::fs::create_dir_all(&l.config_dir).unwrap();
        std::fs::write(&l.env_file, b"AG_GAME_LIB=1\r\n").unwrap();
        let (program, args) = prepare_target(&l);
        assert_eq!(program, std::env::current_exe().unwrap());
        assert_eq!(args[0], "--play");
        assert_eq!(args[1], show(&l.image));
        assert_eq!(args.last().map(String::as_str), Some("--prepare-shaders"));
        assert!(crate::loader::is_play_loader(&args));
        std::fs::write(l.game.join(crate::layout::game_lib_name()), b"lib").unwrap();
        assert!(crate::loader::resolve_game_lib(&program, &l.game, &args[1..]).is_some());
        std::fs::write(l.env_file.clone(), b"AG_GAME_LIB=0\r\n").unwrap();
        let (program, args) = prepare_target(&l);
        assert_eq!(program, l.exe.clone());
        assert_eq!(args[0], show(&l.image));
        assert_eq!(args.last().map(String::as_str), Some("--prepare-shaders"));
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn direct_start_setting_and_pending_gate() {
        let l = layout("start_direct");
        std::fs::create_dir_all(&l.config_dir).unwrap();
        assert!(!direct_start_enabled(&l));
        std::fs::write(&l.env_file, "AG_START_DIRECT=1\n").unwrap();
        assert!(direct_start_enabled(&l));
        let up_to_date = Ok(crate::updater::CheckOutcome::UpToDate { current: "0".into(), detail: "ok".into() });
        assert!(!direct_pending(crate::ui::state::CheckBadge::Ready, Some(&up_to_date)));
        assert!(direct_pending(crate::ui::state::CheckBadge::NeedsGame, Some(&up_to_date)));
        assert!(!direct_pending(crate::ui::state::CheckBadge::Ready, Some(&Err("offline".into()))));
        assert!(!direct_pending(crate::ui::state::CheckBadge::Ready, None));
        assert!(direct_pending(crate::ui::state::CheckBadge::NeedsGame, None));
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn display_backend_reads_the_saved_value_and_cli_wins() {
        let l = layout("display_backend");
        std::fs::create_dir_all(&l.config_dir).unwrap();
        let ini = l.config_dir.join("afterglow_options.ini");
        std::fs::write(&ini, "display_backend=2\n").unwrap();
        assert_eq!(display_backend_for(&l, None), DisplayBackend::X11);
        assert_eq!(display_backend_for(&l, Some(DisplayBackend::Wayland)), DisplayBackend::Wayland);
        std::fs::write(&ini, "display_backend=9\n").unwrap();
        assert_eq!(display_backend_for(&l, None), DisplayBackend::X11);
        std::fs::write(&ini, "display_backend=0\n").unwrap();
        assert_eq!(display_backend_for(&l, None), DisplayBackend::Auto);
        #[cfg(target_os = "linux")]
        {
            assert_eq!(
                display_envs(DisplayBackend::Wayland),
                vec![("SDL_VIDEODRIVER".to_string(), "wayland".to_string()), ("SDL_VIDEO_DRIVER".to_string(), "wayland".to_string())]
            );
            let x11 = vec![("SDL_VIDEODRIVER".to_string(), "x11".to_string()), ("SDL_VIDEO_DRIVER".to_string(), "x11".to_string())];
            assert_eq!(display_envs(DisplayBackend::X11), x11);
            assert!(display_envs(DisplayBackend::Auto).is_empty());
            std::fs::write(&l.env_file, "AG_LAUNCH_ARGS=SDL_VIDEODRIVER=wayland SDL_VIDEO_DRIVER=wayland gamemoderun\n").unwrap();
            let line = command_line_with(&l, Some(DisplayBackend::X11));
            assert_eq!(line.matches("SDL_VIDEODRIVER=").count(), 1, "{line}");
            assert!(line.contains("SDL_VIDEODRIVER=\"x11\""), "{line}");
            assert!(line.contains("SDL_VIDEO_DRIVER=\"x11\""), "{line}");
            let line = command_line_with(&l, Some(DisplayBackend::Auto));
            assert_eq!(line.matches("SDL_VIDEODRIVER=").count(), 1, "{line}");
            assert!(line.contains("SDL_VIDEODRIVER=\"wayland\""), "{line}");
        }
        std::fs::remove_dir_all(&l.root).unwrap();
    }

    #[test]
    fn launch_args_parse_wrap_env_and_placeholder() {
        let exe = Path::new("/b/afterglow");
        let base = vec!["img.bin".to_string(), "--romfs".to_string(), "r".to_string()];

        let s1 = build_launch_spec(exe, &base, "gamemoderun").unwrap();
        assert_eq!(s1.program, PathBuf::from("gamemoderun"));
        assert_eq!(s1.args, vec!["/b/afterglow", "img.bin", "--romfs", "r"]);
        assert!(s1.envs.is_empty());

        let s2 = build_launch_spec(exe, &base, r#"DXVK_HUD=fps MANGOHUD_CONFIG="a b" gamemoderun %command% --windowed"#).unwrap();
        assert_eq!(s2.envs, vec![("DXVK_HUD".into(), "fps".into()), ("MANGOHUD_CONFIG".into(), "a b".into())]);
        assert_eq!(s2.program, PathBuf::from("gamemoderun"));
        assert_eq!(s2.args, vec!["/b/afterglow", "img.bin", "--romfs", "r", "--windowed"]);

        let s3 = build_launch_spec(exe, &base, "FOO=1").unwrap();
        assert_eq!(s3.program, exe);
        assert_eq!(s3.args, base);
        assert_eq!(s3.envs, vec![("FOO".into(), "1".into())]);

        assert!(split_launch_args("wrapper \"unclosed").is_err());

        let mut l = layout("launch_args");
        l.exe = exe.to_path_buf();
        l.image = PathBuf::from("/b/img.bin");
        l.romfs = PathBuf::from("/b/romfs");
        std::fs::create_dir_all(&l.config_dir).unwrap();
        std::fs::write(&l.env_file, "AG_LAUNCH_ARGS=wrapper --wait\n").unwrap();
        assert_eq!(
            command_line(&l),
            "\"wrapper\" --wait \"/b/afterglow\" \"/b/img.bin\" --romfs \"/b/romfs\" --user \""
                .to_string() + &show(&l.user) + "\""
        );
        std::fs::remove_dir_all(&l.root).unwrap();
    }
}
