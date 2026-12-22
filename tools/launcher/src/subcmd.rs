//! The packaged CLI subcommands (`afterglow lift|build|run`) that replace scripts/afterglow.sh.
//!
//! The share tree is found from `AFTERGLOW_PACKAGED_REPO` / `AFTERGLOW_REPO` or beside the binary:
//! `<prefix>/share/afterglow` (Nix store, FHS /usr, AppImage $APPDIR/usr) or a checkout root.
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use crate::util::{executable_file, full, is_file, resolve_python, show};

/// The command summary (kept verbatim from scripts/afterglow.sh).
pub const USAGE: &str =
    "usage: afterglow lift|build|run [args]  (set WORK_DIR; GAME_DIR with exefs/ and romfs/ for lift|run)";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Subcommand {
    Lift,
    Build,
    Run,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Parsed {
    /// `--play`, `--help` and the launcher's own options still go to the launcher.
    Launcher,
    Subcommand { command: Subcommand, args: Vec<String> },
    /// A bare token that is none of lift|build|run (the old script exited 2 with usage).
    Unknown,
}

pub fn parse_args(args: &[String]) -> Parsed {
    let Some(first) = args.first().map(String::as_str) else { return Parsed::Launcher };
    let command = match first {
        "lift" => Subcommand::Lift,
        "build" => Subcommand::Build,
        "run" => Subcommand::Run,
        _ if first == "-h" || first == "--help" || first == "/?" || first.starts_with('-') => {
            return Parsed::Launcher;
        }
        _ => return Parsed::Unknown,
    };
    Parsed::Subcommand { command, args: args[1..].to_vec() }
}

/// Where `run` starts the game: the monolithic exe unless AG_GAME_LIB=1 selects the loader.
#[derive(Debug, PartialEq, Eq)]
pub enum RunTarget {
    Exe { program: PathBuf, args: Vec<String> },
    Loader { argv: Vec<String> },
}

pub fn run_spec(work_dir: &Path, game_dir: &Path, extra: &[String], game_lib: bool) -> RunTarget {
    let mut args = vec![
        show(&work_dir.join("sa").join("image").join("image.bin")),
        "--romfs".to_string(),
        show(&game_dir.join("romfs")),
        "--user".to_string(),
        show(&work_dir.join("user")),
    ];
    args.extend(extra.iter().cloned());
    if game_lib {
        let mut argv = vec!["--play".to_string()];
        argv.extend(args);
        RunTarget::Loader { argv }
    } else {
        RunTarget::Exe { program: work_dir.join(crate::layout::con_name()), args }
    }
}

fn game_lib_requested() -> bool {
    std::env::var("AG_GAME_LIB").map(|v| v.trim() == "1").unwrap_or(false)
}

fn usage_error() -> i32 {
    eprintln!("{}", USAGE);
    2
}

fn required_env(name: &str) -> Option<PathBuf> {
    std::env::var_os(name).filter(|v| !v.is_empty()).map(PathBuf::from)
}

fn is_share(dir: &Path) -> bool {
    is_file(&dir.join("scripts").join("lift.py")) && is_file(&dir.join("scripts").join("build.py"))
}

fn share_at(p: &Path) -> Option<PathBuf> {
    let p = full(p);
    if is_share(&p) { Some(p) } else { None }
}

fn find_in_ancestors(start: &Path) -> Option<PathBuf> {
    let mut here = Some(start);
    while let Some(dir) = here {
        if let Some(s) = share_at(dir) { return Some(s); }
        if let Some(s) = share_at(&dir.join("share").join("afterglow")) { return Some(s); }
        here = dir.parent();
    }
    None
}

/// Find the share tree: `AFTERGLOW_PACKAGED_REPO`/`AFTERGLOW_REPO`, an installed
/// `<prefix>/share/afterglow` (or checkout root) around the executable, then around the cwd.
pub fn find_share() -> Option<PathBuf> {
    for name in ["AFTERGLOW_PACKAGED_REPO", "AFTERGLOW_REPO"] {
        let v = std::env::var(name).unwrap_or_default();
        if !v.trim().is_empty() {
            if let Some(s) = share_at(Path::new(v.trim())) { return Some(s); }
        }
    }
    let exe = std::env::current_exe().ok();
    if let Some(s) = exe.as_deref().and_then(Path::parent).and_then(find_in_ancestors) { return Some(s); }
    let cwd = std::env::current_dir().ok();
    cwd.as_deref().and_then(find_in_ancestors)
}

fn exit_code(status: std::process::ExitStatus) -> i32 {
    status.code().unwrap_or(1)
}

fn python_script(share: &Path, script: &str, args: &[String], extra_env: &[(&str, &str)]) -> i32 {
    let python = match resolve_python(share, "afterglow:") {
        Ok(p) => p,
        Err(e) => { eprintln!("{}", e); return 1; }
    };
    let path = share.join("scripts").join(script);
    let mut cmd = Command::new(python);
    cmd.arg(&path).args(args);
    for (k, v) in extra_env {
        cmd.env(k, v);
    }
    match cmd.status() {
        Ok(status) => exit_code(status),
        Err(e) => {
            eprintln!("afterglow: cannot run {}: {e}", show(&path));
            1
        }
    }
}

fn find_packaged_vk(share: &Path) -> Option<PathBuf> {
    let name = crate::layout::vk_name();
    let env = std::env::var("AFTERGLOW_PACKAGED_VK").unwrap_or_default();
    if !env.trim().is_empty() {
        let p = PathBuf::from(env.trim());
        if is_file(&p) { return Some(full(&p)); }
    }
    let mut candidates = Vec::new();
    // <prefix>/share/afterglow -> <prefix>/lib/afterglow (and lib64 for FHS).
    if let Some(prefix) = share.parent().filter(|p| p.file_name().is_some_and(|n| n == "share")).and_then(Path::parent) {
        candidates.push(prefix.join("lib").join("afterglow").join(name));
        candidates.push(prefix.join("lib64").join("afterglow").join(name));
    }
    // A source checkout's build output (useful for development runs).
    candidates.push(share.join("work").join(name));
    candidates.into_iter().find(|p| is_file(p)).map(|p| full(&p))
}

fn install_vk(share: &Path, work_dir: &Path) -> Result<(), String> {
    let src = find_packaged_vk(share).ok_or_else(|| {
        format!(
            "afterglow: {} was not found (expected <prefix>/lib/afterglow/{} or AFTERGLOW_PACKAGED_VK)",
            crate::layout::vk_name(),
            crate::layout::vk_name()
        )
    })?;
    let dst = work_dir.join(crate::layout::vk_name());
    if let Some(parent) = dst.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("afterglow: cannot create {}: {e}", show(parent)))?;
    }
    fs::copy(&src, &dst).map_err(|e| format!("afterglow: cannot install {}: {e}", show(&dst)))?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(&dst, fs::Permissions::from_mode(0o755))
            .map_err(|e| format!("afterglow: cannot chmod {}: {e}", show(&dst)))?;
    }
    Ok(())
}

fn run_exec(program: PathBuf, args: Vec<String>) -> i32 {
    if !executable_file(&program) {
        eprintln!(
            "afterglow: {} not found (run 'afterglow lift' then 'afterglow build' first)",
            show(&program)
        );
        return 1;
    }
    let mut cmd = Command::new(&program);
    cmd.args(&args);
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        let err = cmd.exec();
        eprintln!("afterglow: cannot run {}: {err}", show(&program));
        1
    }
    #[cfg(not(unix))]
    {
        match cmd.status() {
            Ok(status) => exit_code(status),
            Err(e) => {
                eprintln!("afterglow: cannot run {}: {e}", show(&program));
                1
            }
        }
    }
}

fn execute(command: Subcommand, args: &[String]) -> i32 {
    let work_dir = match required_env("WORK_DIR") {
        Some(p) => p,
        None => return usage_error(),
    };
    let game_dir = if command != Subcommand::Build {
        match required_env("GAME_DIR") {
            Some(p) => Some(p),
            None => return usage_error(),
        }
    } else {
        None
    };
    if command != Subcommand::Run {
        if let Err(e) = fs::create_dir_all(&work_dir) {
            eprintln!("afterglow: cannot create {}: {e}", show(&work_dir));
            return 1;
        }
    }
    match command {
        Subcommand::Lift => {
            let Some(share) = find_share() else {
                eprintln!("afterglow: cannot find the share tree (set AFTERGLOW_PACKAGED_REPO or AFTERGLOW_REPO)");
                return 1;
            };
            python_script(&share, "lift.py", args, &[])
        }
        Subcommand::Build => {
            let Some(share) = find_share() else {
                eprintln!("afterglow: cannot find the share tree (set AFTERGLOW_PACKAGED_REPO or AFTERGLOW_REPO)");
                return 1;
            };
            // Match rebuild.rs's push_memcap_default so `afterglow build` does not OOM a 16 GB machine.
            let memcap: &[(&str, &str)] = if std::env::var_os("AFTERGLOW_JOBS_MEMCAP").is_none() {
                &[("AFTERGLOW_JOBS_MEMCAP", "1")]
            } else {
                &[]
            };
            let code = python_script(&share, "build.py", args, memcap);
            if code != 0 { return code; }
            if let Err(e) = install_vk(&share, &work_dir) {
                eprintln!("{}", e);
                return 1;
            }
            0
        }
        Subcommand::Run => {
            let game_dir = game_dir.unwrap();
            match run_spec(&work_dir, &game_dir, args, game_lib_requested()) {
                RunTarget::Loader { argv } => {
                    let program = std::env::current_exe().unwrap_or_default();
                    crate::loader::run_loader(&program, &argv[1..])
                }
                RunTarget::Exe { program, args } => run_exec(program, args),
            }
        }
    }
}

/// Run a subcommand when argv starts with lift|build|run (or is an unknown bare word).
/// Returns None for the launcher's own modes (no args, --play, --help, launcher flags).
pub fn dispatch(args: &[String]) -> Option<i32> {
    match parse_args(args) {
        Parsed::Launcher => None,
        Parsed::Unknown => { crate::console::setup(&Default::default()); Some(usage_error()) }
        Parsed::Subcommand { command, args } => {
            crate::console::setup(&Default::default());
            Some(execute(command, &args))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn v(s: &[&str]) -> Vec<String> { s.iter().map(|x| x.to_string()).collect() }

    #[test]
    fn subcommand_argv_mapping() {
        assert_eq!(parse_args(&[]), Parsed::Launcher);
        assert_eq!(parse_args(&v(&["--play", "img"])), Parsed::Launcher);
        assert_eq!(parse_args(&v(&["--help"])), Parsed::Launcher);
        assert_eq!(parse_args(&v(&["nope"])), Parsed::Unknown);
        assert_eq!(
            parse_args(&v(&["lift", "--work", "w"])),
            Parsed::Subcommand { command: Subcommand::Lift, args: v(&["--work", "w"]) }
        );
        assert_eq!(
            parse_args(&v(&["build", "-j", "4"])),
            Parsed::Subcommand { command: Subcommand::Build, args: v(&["-j", "4"]) }
        );
        assert_eq!(
            parse_args(&v(&["run", "--console", "extra"])),
            Parsed::Subcommand { command: Subcommand::Run, args: v(&["--console", "extra"]) }
        );
        let work = Path::new("/w");
        let game = Path::new("/g");
        let args = vec![
            show(&work.join("sa").join("image").join("image.bin")),
            "--romfs".to_string(),
            show(&game.join("romfs")),
            "--user".to_string(),
            show(&work.join("user")),
            "--console".to_string(),
            "x".to_string(),
        ];
        assert_eq!(
            run_spec(work, game, &v(&["--console", "x"]), false),
            RunTarget::Exe { program: work.join(crate::layout::con_name()), args: args.clone() }
        );
        let mut loader = vec!["--play".to_string()];
        loader.extend(args);
        assert_eq!(
            run_spec(work, game, &v(&["--console", "x"]), true),
            RunTarget::Loader { argv: loader }
        );
    }
}
