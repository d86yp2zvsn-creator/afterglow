//! (afterglow) Launcher maintenance jobs: "Collect my logs" and "Convert my game".
use std::path::{Path, PathBuf};

use crate::cli::{say, Args};
use crate::collect::{self, CollectResult, Entry};
use crate::convert::{self, Event, Next, Outcome, Watch};
use crate::layout::{find_layout, Layout, HIDDEN_LABELS};
use crate::online;
use crate::util::{env, full, is_dir, is_file, parent, show};

pub fn logs_zip_path(l: &Layout) -> PathBuf {
    let dir = if l.logs_dir.as_os_str().is_empty() { &l.root } else { &l.logs_dir };
    dir.join(collect::ZIP_NAME)
}

/// --collect-logs (the window's "Collect my logs"): the logs into `<game>/logs/Duskbloods PC logs.zip`.
pub fn collect_logs(l: &Layout) -> i32 {
    let logs_dir = if l.logs_dir.as_os_str().is_empty() { &l.root } else { &l.logs_dir };
    let _ = std::fs::create_dir_all(logs_dir);
    let zip = logs_zip_path(l);
    let mut r = crate::cli::redactor(l);
    let pkg = package_of(l);
    if !pkg.as_os_str().is_empty() {
        r.path(&show(&pkg), "<tester package>");
        for v in online::secrets(&pkg) {
            r.value(&v, "<hidden>");
        }
    }
    let mut files: Vec<Entry> = Vec::new();
    let seen = |files: &[Entry], name: &str| files.iter().any(|e| e.name.eq_ignore_ascii_case(name));
    if !l.logs_dir.as_os_str().is_empty() {
        add_logs(&mut files, &l.logs_dir, "afterglow_log", ".txt", "logs/");
        add_logs(&mut files, &l.logs_dir, "afterglow_crash", ".txt", "logs/");
    }
    add_logs(&mut files, &l.game, "afterglow_log", ".txt", "game/");
    add_logs(&mut files, &l.game, "afterglow_crash", ".txt", "game/");
    for n in ["converter_log.txt", "converter_state.json", "converter_link.log"] {
        let p = l.game.join(n);
        if is_file(&p) {
            files.push(Entry::file(format!("game/{}", n), p));
        }
    }
    say(l, &format!("collecting the logs into {}", show(&zip))); // (before launcher_log.txt is read: this line goes with it)
    for n in ["launcher_log.txt", "launcher_bridge_log.txt", "launcher_signin.txt"] {
        if !l.logs_dir.as_os_str().is_empty() {
            let p = l.logs_dir.join(n);
            if is_file(&p) {
                files.push(Entry::file(format!("logs/{}", n), p));
            }
        }
        let legacy = l.user.join(n);
        if is_file(&legacy) && !seen(&files, &format!("logs/{}", n)) {
            files.push(Entry::file(format!("user/{}", n), legacy));
        }
    }
    let mut about = format!(
        "Logs of Duskbloods PC, collected by its launcher {}. Nothing was uploaded: whoever has this zip got it from you.\r\n\
         In every file this PC's details are replaced: {}, <tester package> (its folder). No file made from the game is in it.\r\n\r\n\
         Files (their size on this PC):\r\n",
        crate::VERSION,
        HIDDEN_LABELS
    );
    for e in &files {
        let size = e.file.as_ref().and_then(|p| std::fs::metadata(p).ok()).map(|m| m.len()).unwrap_or(0);
        about.push_str(&format!("  {}  {} bytes\r\n", e.name, size));
    }
    let mut all = vec![Entry::text("about these logs.txt", about)];
    all.extend(files);
    let max_mb = env("AG_COLLECT_FILE_MB")
        .trim()
        .parse::<i64>()
        .ok()
        .filter(|v| *v > 0)
        .map(|v| v as u64)
        .unwrap_or(collect::DEFAULT_MAX_FILE_MB);
    let mut res = CollectResult::default();
    if !collect::write_zip(&zip, &all, &|line| r.apply(line), max_mb << 20, &mut res) {
        say(l, &format!("Your logs could not be collected: {}.", res.problem));
        return 1;
    }
    let mut names = String::new();
    for k in 1..res.put.len() {
        if k > 1 {
            names.push_str(", ");
        }
        names.push_str(&res.put[k]);
    }
    say(
        l,
        &format!("logs collected: {}", if names.is_empty() { "none found".to_string() } else { names }),
    );
    say(
        l,
        &format!(
            "Your logs are in {} ({} files). Nothing was uploaded: send this file to the person who gave you this tool. This \
             PC's folders, names, addresses and passes are hidden in it.{}",
            show(&zip),
            res.put.len().saturating_sub(1),
            if res.problem.is_empty() { String::new() } else { format!(" Note: {}.", res.problem) }
        ),
    );
    0
}

fn package_of(l: &Layout) -> PathBuf {
    if let Some(o) = l.online.as_ref() {
        if !o.package.as_os_str().is_empty() {
            return o.package.clone();
        }
    }
    let p = parent(&l.root);
    if is_dir(&p.join("user").join("beta")) {
        p
    } else {
        PathBuf::new()
    }
}

/// `<dir>/<prefix>*<suffix>`: the runs before, the current one first (shorter name first, then case-insensitive).
fn add_logs(out: &mut Vec<Entry>, dir: &Path, prefix: &str, suffix: &str, as_: &str) {
    let Ok(rd) = std::fs::read_dir(dir) else { return };
    let pre = prefix.to_ascii_lowercase();
    let suf = suffix.to_ascii_lowercase();
    let mut names: Vec<String> = Vec::new();
    for e in rd.flatten() {
        let ft = match e.file_type() {
            Ok(t) => t,
            Err(_) => continue,
        };
        if ft.is_dir() {
            continue;
        }
        let n = e.file_name().to_string_lossy().into_owned();
        if n.len() < prefix.len() + suffix.len() {
            continue;
        }
        let low = n.to_ascii_lowercase();
        if low.starts_with(&pre) && low.ends_with(&suf) {
            names.push(n);
        }
    }
    names.sort_by(|a, b| {
        if a.len() != b.len() {
            a.len().cmp(&b.len())
        } else {
            a.to_ascii_lowercase().cmp(&b.to_ascii_lowercase())
        }
    });
    for n in names {
        out.push(Entry::file(format!("{}{}", as_, n), dir.join(&n)));
    }
}

/// --convert: the converter's exit code is the launcher's (0 done, 2 the dump refused, 3 disk, 4 check, 5 processor, 64 a
/// wrong command line, 1 else); with --play, then prepare/start/wait as the launcher does.
pub fn convert(l: &Layout, a: &Args) -> i32 {
    convert_with_stop(l, a, None)
}

pub(crate) fn convert_with_stop(
    l: &Layout,
    a: &Args,
    stop: Option<&std::sync::Arc<std::sync::Mutex<Option<crate::rebuild::BuildStopper>>>>,
) -> i32 {
    say(
        l,
        &format!(
            "Duskbloods PC launcher {} (convert{})",
            crate::VERSION,
            if a.simulate { "; simulate: the converter's --dry-run, nothing is written or converted" } else { "" }
        ),
    );
    let mut from = "--dump";
    let dump = match a.dump.as_deref().filter(|d| !d.is_empty()) {
        Some(d) => full(d),
        None => match convert::find_dump(&l.root) {
            Some((d, f)) => {
                from = f;
                d
            }
            None => PathBuf::new(),
        },
    };
    if dump.as_os_str().is_empty() {
        say(
            l,
            "convert: your game was not found: give --dump <your unpacked game: the folder that holds exefs and romfs>",
        );
        return 1;
    }
    crate::cli::set_dump(&dump); // (hidden in the log file)
    say(l, &format!("convert: your game: {} ({})", show(&dump), from));
    let (ok, r) = convert_run(l, &dump, a.march.as_deref() == Some("v2"), a.simulate, stop);
    print_only(&r.heading);
    if !r.detail.is_empty() {
        print_only(&r.detail);
    }
    if !ok {
        return if r.code > 0 && r.code < 256 { r.code } else { 1 };
    }
    if !a.play || a.simulate {
        return 0;
    }
    let l = find_layout(a);
    let mut status = String::new();
    let started = crate::cli::prepare(&l, false, &mut status) && crate::cli::start(&l, &mut status);
    if started {
        say(&l, &status);
    }
    crate::cli::wait_game(&l);
    if started {
        0
    } else {
        1
    }
}

/// The console only, not the launcher's log (`print_only` there).
fn print_only(line: &str) {
    println!("{}", line);
}

fn flat(d: &str) -> String {
    if d.is_empty() {
        String::new()
    } else {
        format!(" {}", d.replace("\r\n", " "))
    }
}

fn feed(evs: Vec<Event>, l: &Layout, last: &mut String) {
    for ev in evs {
        match ev {
            Event::Log(s) => say(l, &s),
            Event::Progress(p) => {
                if p != *last {
                    print_only(&p);
                    *last = p;
                }
            }
        }
    }
}

fn feed_line(w: &mut Watch, line: &str, l: &Layout, last: &mut String) {
    let evs = w.line(line);
    feed(evs, l, last);
}

/// Runs dump validation followed by lift/compile/link and formats the outcome for `convert_cli`.
fn convert_run(l: &Layout, dump: &Path, older: bool, simulate: bool, stop: Option<&std::sync::Arc<std::sync::Mutex<Option<crate::rebuild::BuildStopper>>>>) -> (bool, Outcome) {
    let mut r = Outcome { code: 0, heading: String::new(), detail: String::new(), next: Next::None };
    if !is_file(&l.tool) {
        r.heading = "The converter is missing.".to_string();
        r.detail = format!("{} was not found: unpack the whole zip again.", show(&l.tool));
        say(l, &format!("{} {}", r.heading, r.detail));
        return (false, r);
    }
    if dump.as_os_str().is_empty() {
        r.heading = "Your game was not found.".to_string();
        r.detail = "Choose the folder that holds your unpacked game (exefs and romfs).".to_string();
        r.next = Next::Pick;
        say(l, &r.heading);
        return (false, r);
    }
    let out = l.game.clone();
    let user = l.user.clone();
    let game_txt = l.root.join("converter").join("game.txt");
    let march_disp = if older { " --march v2" } else { "" };
    let march_args: Vec<String> = if older { vec!["--march".to_string(), "v2".to_string()] } else { Vec::new() };
    let mut last = String::new();

    let progress = |text: &str, last: &mut String| {
        if text != last {
            print_only(text);
            *last = text.to_string();
        }
    };
    progress(&format!("Checking your game ({})...", show(dump)), &mut last);

    if simulate {
        // (one --dry-run: the dump and processor checks, then the steps; the converter writes nothing)
        let mut args: Vec<String> = vec![
            "--game".into(),
            show(dump),
            "--dry-run".into(),
            "--out".into(),
            show(&out),
            "--user".into(),
            show(&user),
            "--play-cmd".into(),
        ];
        args.extend(march_args.iter().cloned());
        say(
            l,
            &format!(
                "convert: {} --game {} --dry-run --out {} --user {} --play-cmd{}",
                show(&l.tool),
                convert::quote(&show(dump)),
                convert::quote(&show(&out)),
                convert::quote(&show(&user)),
                march_disp
            ),
        );
        let mut wd = Watch::dry();
        let rd = convert::run_tool_stopping(&l.tool, &args, stop, |line| feed_line(&mut wd, line, l, &mut last));
        if rd.error != 0 {
            r.heading = format!("The converter could not be started (Windows error {}).", rd.error);
            r.detail = show(&l.tool);
            say(l, &r.heading);
            return (false, r);
        }
        let mut r2 = convert::explain(rd.code, &wd, &out);
        r2.code = rd.code;
        if rd.code == 0 {
            r2.heading = "Your game passes the check (simulate: nothing was converted or written).".to_string();
        }
        say(l, &format!("convert: {}{}", r2.heading, flat(&r2.detail)));
        return (rd.code == 0, r2);
    }

    // 1. the dump check: writes the dump's romfs folder into game.txt when it passes
    say(
        l,
        &format!(
            "convert: {} --game {} --check-only{} --out {} --game-txt {} --log",
            show(&l.tool),
            convert::quote(&show(dump)),
            march_disp,
            convert::quote(&show(&out)),
            convert::quote(&show(&game_txt))
        ),
    );
    let mut args: Vec<String> = vec![
        "--game".into(),
        show(dump),
        "--check-only".into(),
    ];
    args.extend(march_args.iter().cloned());
    args.extend([
        "--out".into(),
        show(&out),
        "--game-txt".into(),
        show(&game_txt),
        "--log".into(),
    ]);
    let mut w1 = Watch::new();
    let r1 = convert::run_tool_stopping(&l.tool, &args, stop, |line| feed_line(&mut w1, line, l, &mut last));
    if r1.error != 0 {
        r.heading = format!("The converter could not be started (Windows error {}).", r1.error);
        r.detail = show(&l.tool);
        say(l, &r.heading);
        return (false, r);
    }
    if r1.code != 0 {
        let mut r1o = convert::explain(r1.code, &w1, &out);
        r1o.code = r1.code;
        say(l, &format!("convert: {}{}", r1o.heading, flat(&r1o.detail)));
        return (false, r1o);
    }
    let game = convert::first_line(&game_txt).filter(|s| !s.is_empty()).unwrap_or_else(|| show(dump));
    // 2. lift, compile, link, the play .cmd (Convert.cmd's line); a stop carries on at the next run
    say(
        l,
        &format!(
            "convert: {} --game {} --out {} --user {} --play-cmd --play-log --log{}",
            show(&l.tool),
            convert::quote(&game),
            convert::quote(&show(&out)),
            convert::quote(&show(&user)),
            march_disp
        ),
    );
    progress("Your game passed the check. Converting...", &mut last);
    let mut args2: Vec<String> = vec![
        "--game".into(),
        game,
        "--out".into(),
        show(&out),
        "--user".into(),
        show(&user),
        "--play-cmd".into(),
        "--play-log".into(),
        "--log".into(),
    ];
    args2.extend(march_args.iter().cloned());
    let mut w2 = Watch::new();
    let r2 = convert::run_tool_stopping(&l.tool, &args2, stop, |line| feed_line(&mut w2, line, l, &mut last));
    if r2.error != 0 {
        r.heading = format!("The converter could not be started (Windows error {}).", r2.error);
        say(l, &r.heading);
        return (false, r);
    }
    let mut r2o = convert::explain(r2.code, &w2, &out);
    r2o.code = r2.code;
    say(l, &format!("convert: {}{}", r2o.heading, flat(&r2o.detail)));
    (r2.code == 0, r2o)
}

/// no option, --test-click: the window (the gpui one is src/main.rs; the CLI binary has none).
pub fn window(l: &Layout) -> i32 {
    let _ = l;
    unavailable("the window (no option, --test-click)")
}

fn unavailable(what: &str) -> i32 {
    println!("{}: not available in this port", what);
    1
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn collect_logs_writes_under_logs_dir_with_legacy_fallback() {
        let d = crate::util::TestDir::new("ops_collect");
        let game = d.join("native");
        let logs = game.join("logs");
        let user = game.join("user");
        std::fs::create_dir_all(&logs).unwrap();
        std::fs::create_dir_all(&user).unwrap();
        std::fs::write(logs.join("afterglow_log.txt"), "run
").unwrap();
        std::fs::write(logs.join("afterglow_crash.txt"), "crash
").unwrap();
        std::fs::write(user.join("launcher_bridge_log.txt"), "bridge
").unwrap();
        let mut l = Layout::default();
        l.root = game.clone();
        l.game = game.clone();
        l.user = user;
        l.config_dir = game.join("config");
        l.logs_dir = logs.clone();
        l.env_file = l.config_dir.join("launcher_env.txt");
        l.log_file = logs.join("launcher_log.txt");
        assert_eq!(collect_logs(&l), 0);
        assert!(logs.join(collect::ZIP_NAME).is_file());
    }
}
