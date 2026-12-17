//! (afterglow) The Duskbloods PC launcher: the game's folders, launcher_env.txt, the way online, the Bot Match text mod,
//! the game's log with this PC's details hidden, the start, and the jobs the window asks for (logs, convert, stand-in,
//! online package). The window lives in `main.rs` and the CLI entrypoint in `bin/cli.rs`.
pub mod botmatch;
pub mod cli;
pub mod collect;
pub mod convert;
pub mod envfile;
pub mod gamelog;
pub mod ini;
pub mod layout;
pub mod online;
pub mod ops;
pub mod options_model;
pub mod padcheck;
pub mod rebuild;
pub mod redact;
pub mod standin;
pub mod ui;
pub mod util;
pub mod ways;

/// Product name prefix used in user-facing log and archive names.
pub const LAUNCHER_NAME: &str = "Duskbloods PC";

/// Launcher semantic version from `Cargo.toml`.
pub const VERSION: &str = env!("CARGO_PKG_VERSION");
