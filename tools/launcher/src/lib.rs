//! (afterglow) The Afterglow launcher: the game's folders, launcher_env.txt, the way online, the Bot Match text mod,
//! the game's log with this PC's details hidden, the start, and the jobs the window asks for (logs, convert, stand-in,
//! online package). The window lives in `main.rs` and the CLI entrypoint in `bin/cli.rs`.
use libz_sys as _;

pub mod botmatch;
pub mod cli;
pub mod collect;
pub mod console;
pub mod convert;
pub mod converter;
pub mod duskbluds;
pub mod envfile;
pub mod fast;
pub mod gamelog;
pub mod ini;
pub mod layout;
pub mod loader;
pub mod online;
pub mod online_sync;
pub mod ops;
pub mod options_model;
pub mod padcheck;
pub mod plugin_menu;
pub mod prepare;
pub mod rebuild;
pub mod redact;
pub mod standin;
pub mod subcmd;
pub mod sys;
pub mod tune;
pub mod ui;
pub mod update_sig;
pub mod updater;
pub mod util;
pub mod ways;

/// Product name prefix used in user-facing log and archive names.
pub const LAUNCHER_NAME: &str = "Afterglow";

/// Launcher semantic version from `Cargo.toml`.
pub const VERSION: &str = env!("CARGO_PKG_VERSION");

/// Git commit the launcher was built from: `build.rs` reads AFTERGLOW_GIT_COMMIT or `git rev-parse HEAD`.
pub const GIT_SHA: &str = match option_env!("AG_GIT_SHA") {
    Some(s) => s,
    None => "unknown",
};

/// Unix time of the release commit: `build.rs` reads AFTERGLOW_GIT_COMMIT_TIME or `git log -1 --format=%ct`; None when
/// unknown (no git checkout, no value), which a release check must treat as "cannot compare", never as "older".
pub const GIT_COMMIT_TIME: Option<u64> = match option_env!("AG_GIT_COMMIT_TIME") {
    Some(s) => parse_unix_seconds(s),
    None => None,
};

/// Decimal seconds for a build-script value; anything else is unknown.
const fn parse_unix_seconds(s: &str) -> Option<u64> {
    let b = s.as_bytes();
    if b.is_empty() {
        return None;
    }
    let mut n: u64 = 0;
    let mut i = 0;
    while i < b.len() {
        let d = b[i];
        if !d.is_ascii_digit() {
            return None;
        }
        n = match n.checked_mul(10) {
            Some(v) => match v.checked_add((d - b'0') as u64) {
                Some(v) => v,
                None => return None,
            },
            None => return None,
        };
        i += 1;
    }
    Some(n)
}

/// Version shown to people: `0.3.6 (a1b2c3d)` from a git build, `0.3.6` when the commit is unknown.
pub fn version_string() -> String {
    let (sha, dirty) = match GIT_SHA.strip_suffix("-dirty") {
        Some(s) => (s, true),
        None => (GIT_SHA, false),
    };
    if sha.is_empty() || sha == "unknown" {
        return VERSION.to_string();
    }
    let short: String = sha.chars().take(7).collect();
    format!("{} ({}{})", VERSION, short, if dirty { "-dirty" } else { "" })
}

#[cfg(test)]
mod version_tests {
    use super::*;

    #[test]
    fn version_string_is_semver_with_optional_sha() {
        let v = version_string();
        assert!(v.starts_with(VERSION), "{}", v);
        assert!(v == VERSION || (v.starts_with(&format!("{} (", VERSION)) && v.ends_with(')')));
        // GIT_SHA is "unknown" only outside a git checkout (Nix); a repo build has a hex commit.
        if GIT_SHA != "unknown" {
            assert!(!GIT_SHA.is_empty());
            assert!(GIT_SHA.chars().next().is_some_and(|c| c.is_ascii_hexdigit()), "{}", GIT_SHA);
        }
    }

    #[test]
    fn unix_seconds_parse() {
        assert_eq!(parse_unix_seconds("1767225600"), Some(1_767_225_600));
        assert_eq!(parse_unix_seconds(""), None);
        assert_eq!(parse_unix_seconds("12x"), None);
        assert_eq!(parse_unix_seconds("-1"), None);
        assert_eq!(parse_unix_seconds("99999999999999999999999"), None);
        // a repo build has a commit time; 2020-01-01 is the sanity floor
        if let Some(t) = GIT_COMMIT_TIME {
            assert!(t > 1_577_836_800, "{}", t);
        }
    }
}
