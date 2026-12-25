//! (afterglow) Workspace layout resolution, warnings, crash detection, and redaction roots:
//! bundle's folders, the game to start, the Bot Match switch and the mod, and what a start would complain about.
use std::path::{Path, PathBuf};

use crate::redact::Redact;
use crate::util::{full, is_dir, is_file, parent, read_text, trim, under};

/// The game's program name: the Windows build's .exe, else the port's own.
pub fn con_name() -> &'static str {
    if cfg!(windows) {
        "afterglow.exe"
    } else {
        "afterglow"
    }
}

/// The converted game's shared library in <game>/.
pub fn game_lib_name() -> &'static str {
    if cfg!(windows) {
        "afterglow_game.dll"
    } else if cfg!(target_os = "macos") {
        "afterglow_game.dylib"
    } else {
        "afterglow_game.so"
    }
}

/// The Vulkan renderer shared library's file name (scripts/build_vk.py).
pub fn vk_name() -> &'static str {
    if cfg!(windows) {
        "afterglow_vk.dll"
    } else if cfg!(target_os = "macos") {
        "afterglow_vk.dylib"
    } else {
        "afterglow_vk.so"
    }
}

pub fn plugin_name() -> &'static str {
    if cfg!(windows) {
        "dusk_plugin.dll"
    } else if cfg!(target_os = "macos") {
        "libdusk_plugin.dylib"
    } else {
        "libdusk_plugin.so"
    }
}

fn bridge_name() -> &'static str {
    if cfg!(windows) {
        "ag_bridge.exe"
    } else {
        "ag_bridge"
    }
}

/// `--online-package`: the tester package a start signs in with (Windows only).
#[derive(Default, Clone)]
pub struct Online {
    pub package: PathBuf,
    pub user: PathBuf,
    pub logs: Option<PathBuf>,
    pub real: bool,
    pub plugin: PathBuf,
    pub bridge: PathBuf,
    pub client: String,
    pub switches: bool,
}

#[derive(Default, Clone)]
pub struct Layout {
    pub root: PathBuf,
    pub game: PathBuf,
    pub exe: PathBuf,
    pub image: PathBuf,
    pub romfs: PathBuf,
    pub user: PathBuf,
    pub config_dir: PathBuf,
    pub logs_dir: PathBuf,
    pub mods: PathBuf,
    pub switch_file: PathBuf,
    /// Bot Match switches read when switch_file is missing; removed when it is set
    pub switch_old: Vec<PathBuf>,
    /// --standin: the stand-in's folder; empty = AG_STANDIN_DIR, else none
    pub standin: Option<PathBuf>,
    pub online: Option<Online>,
    /// empty: ready to start
    pub problem: String,
    /// paths the game cannot open (path_warning)
    pub warning: String,
    /// the last game's afterglow_crash.txt (HOS_CRASH_REPORT); None: none
    pub crash: Option<PathBuf>,
    /// the converter manifest.json
    pub tool: PathBuf,
    /// no converted game, and the converter is there: the window offers "Convert my game"
    pub convert: bool,
    /// <game>/config/launcher_env.txt: the settings a start passes on
    pub env_file: PathBuf,
    /// <game>/logs/launcher_log.txt: the launcher's own log (cli::say)
    pub log_file: PathBuf,
}

impl Layout {
    /// The converted game library (<game>/afterglow_game.*).
    pub fn game_lib(&self) -> PathBuf {
        self.game.join(game_lib_name())
    }

    /// Whether a converted game exists: its library or the old per-game executable.
    pub fn has_game(&self) -> bool {
        is_file(&self.game_lib()) || is_file(&self.exe)
    }

    /// AG_GAME_LIB=1 is the only switch that selects the game-library loader. A stale library
    /// beside a newer monolithic executable must never shadow it.
    pub fn use_game_lib(&self) -> bool {
        crate::envfile::setting(self, "AG_GAME_LIB").trim() == "1"
    }
}

/// The folder game.txt names: the NT folder, its base, or a romfs.
pub fn romfs_of(g: &Path) -> PathBuf {
    for c in [g.join("base").join("romfs"), g.join("romfs"), g.to_path_buf()] {
        if is_file(&c.join("regulation_nt.bin")) || is_dir(&c.join("msg")) {
            return full(&c);
        }
    }
    PathBuf::new()
}

/// Whether a path lives inside a packaged install prefix: a Nix store path, the
/// AppImage mount (/tmp/.mount_*) or the given APPIMAGE/APPDIR values. Read-only
/// FHS installs (/usr, /opt) are left to the writability check in `packaged_dir`.
pub fn packaged_prefix(p: &Path, appdir: &str, appimage: &str) -> bool {
    const FIXED: [&str; 2] = ["/nix/store", "/run/current-system"];
    if FIXED.iter().any(|pre| p.starts_with(pre)) {
        return true;
    }
    // /tmp/.mount_<name> is one component, so a plain starts_with("/tmp/.mount_") misses it.
    let mut comps = p.components();
    if matches!(comps.next(), Some(std::path::Component::RootDir))
        && comps.next().and_then(|c| c.as_os_str().to_str()) == Some("tmp")
        && comps
            .next()
            .and_then(|c| c.as_os_str().to_str())
            .map_or(false, |s| s.starts_with(".mount_"))
    {
        return true;
    }
    for e in [appdir, appimage] {
        let e = e.trim();
        if !e.is_empty() && p.starts_with(Path::new(e)) {
            return true;
        }
    }
    false
}

/// Whether `here` is inside a packaged prefix (Nix store, AppImage mount or
/// $APPDIR/$APPIMAGE).
pub fn under_store(p: &Path) -> bool {
    packaged_prefix(p, &crate::util::env("APPDIR"), &crate::util::env("APPIMAGE"))
}

/// A folder the current user may write to. Non-Unix has no access(2); treat as writable.
#[cfg(unix)]
fn writable_dir(p: &Path) -> bool {
    use std::ffi::CString;
    use std::os::unix::ffi::OsStrExt;
    match CString::new(p.as_os_str().as_bytes()) {
        Ok(c) => crate::sys::writable(&c),
        Err(_) => false,
    }
}

#[cfg(not(unix))]
fn writable_dir(_p: &Path) -> bool {
    true
}

/// A packaged folder: a store/AppImage prefix, or an existing folder that is
/// read-only for this user (a system install, an extracted bundle on read-only media).
fn packaged_dir_where(p: &Path, exists: bool, writable: bool) -> bool {
    under_store(p) || (exists && !writable)
}

fn packaged_dir(p: &Path) -> bool {
    packaged_dir_where(p, is_dir(p), writable_dir(p))
}

/// The folder a standalone (packaged) launcher works in when nobody said where:
/// WORK_DIR, else the working directory, else $XDG_DATA_HOME/afterglow. None when
/// the executable is not packaged (a source build keeps its own folder).
pub fn standalone_root(here: &Path, cwd: Option<&Path>, work: Option<&Path>) -> Option<PathBuf> {
    if !packaged_dir(here) {
        return None;
    }
    if let Some(w) = work.filter(|w| !w.as_os_str().is_empty()) {
        return Some(full(w));
    }
    if let Some(c) = cwd.filter(|c| !packaged_dir(c)) {
        return Some(full(c));
    }
    let data = crate::util::env("XDG_DATA_HOME");
    let base = if !data.trim().is_empty() {
        PathBuf::from(data.trim())
    } else {
        let home = crate::util::env("HOME");
        if home.trim().is_empty() {
            return None;
        }
        PathBuf::from(home.trim()).join(".local").join("share")
    };
    Some(base.join("afterglow"))
}

/// WORK_DIR from the launcher's own environment ("" when unset).
pub fn work_dir() -> Option<PathBuf> {
    let w = crate::util::env("WORK_DIR");
    if w.trim().is_empty() {
        None
    } else {
        Some(PathBuf::from(w.trim()))
    }
}

fn is_bundle_game_dir(game: &Path) -> bool {
    if game.file_name().and_then(|s| s.to_str()) != Some("game") {
        return false;
    }
    let p = parent(game);
    is_dir(&p.join("converter"))
        || is_dir(&p.join("user"))
        || is_file(&p.join("afterglow-launcher.exe"))
        || is_file(&p.join(con_name()))
}

fn root_for_game(game: &Path) -> PathBuf {
    if is_bundle_game_dir(game) {
        parent(game)
    } else {
        game.to_path_buf()
    }
}

pub fn find_layout(a: &crate::cli::Args) -> Layout {
    let mut l = Layout::default();
    let here = std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(Path::to_path_buf))
        .unwrap_or_default();
    if let Some(g) = a.game.as_deref() {
        l.game = full(g);
        l.root = a.root.as_deref().map(full).unwrap_or_else(|| root_for_game(&l.game));
    } else if let Some(r) = a.root.as_deref() {
        l.root = full(r);
        l.game = l.root.join("game");
    } else if let Some(root) = standalone_root(&here, std::env::current_dir().ok().as_deref(), work_dir().as_deref()) {
        // A packaged launcher sits in a read-only store path: work somewhere the
        // player can write, never /nix/store/.../bin/game.
        l.root = root;
        l.game = l.root.join("game");
    } else {
        l.root = here.clone();
        l.game = here.join("game");
    }
    l.exe = l.game.join(con_name());
    l.image = l.game.join("sa").join("image").join("image.bin");
    l.user = a.user.as_deref().map(full).unwrap_or_else(|| l.root.join("user"));
    l.mods = l.game.join("mods").join("Bot Match");
    let package_beta = parent(&l.root).join("user").join("beta"); // (inside a tester package: its Bot Match box)
    let own = l.user.join("beta").join("botmatch.txt");
    let older = l.user.join("botmatch.txt");
    l.switch_file = if is_dir(&package_beta) { package_beta.join("botmatch.txt") } else { own.clone() };
    if l.switch_file != own {
        l.switch_old.push(own);
    }
    l.switch_old.push(older);
    if let Some(s) = a.standin.as_deref() {
        l.standin = Some(full(s));
    }
    l.config_dir = l.game.join("config");
    l.logs_dir = l.game.join("logs");
    l.env_file = l.config_dir.join("launcher_env.txt");
    l.log_file = l.logs_dir.join("launcher_log.txt");
    // --online-package, else the package the window remembered (AG_ONLINE_PACKAGE).
    let remembered = if a.online_package.is_none() {
        let e = crate::envfile::setting(&l, "AG_ONLINE_PACKAGE");
        if e.trim().is_empty() { None } else { Some(e) }
    } else {
        None
    };
    if let Some(p) = a.online_package.as_deref().or(remembered.as_deref()) {
        l.online = Some(Online {
            package: full(p),
            user: l.user.clone(),
            logs: Some(l.logs_dir.clone()),
            real: a.online_real || crate::envfile::setting(&l, "AG_ONLINE_REAL").trim() == "1",
            plugin: a.online_plugin.as_deref().map(full).unwrap_or_else(|| l.game.join("online").join(plugin_name())),
            bridge: a.online_bridge.as_deref().map(full).unwrap_or_else(|| {
                let own = l.game.join("online").join(bridge_name());
                if own.is_file() { own } else { std::env::current_exe().unwrap_or(own) }
            }),
            client: a.online_client.clone().unwrap_or_default(),
            switches: a.online_switches.as_deref() != Some("off"),
        });
    }
    if let Some(r) = a.romfs.as_deref() {
        l.romfs = full(r);
    }
    for txt in [l.root.join("converter").join("game.txt"), package_beta.join("game.txt")] {
        if l.romfs.as_os_str().is_empty() {
            if let Some(text) = read_text(&txt) {
                let line = text.split(['\r', '\n']).next().unwrap_or_default();
                let line = trim(line);
                if !line.is_empty() {
                    l.romfs = romfs_of(Path::new(&line));
                }
            }
        }
    }
    l.tool = a
        .converter
        .as_deref()
        .map(full)
        .unwrap_or_else(|| l.root.join("converter").join("manifest.json"));
    let can_convert = crate::converter::bundle_available(&l.tool);
    if !l.has_game() {
        l.problem = if can_convert {
            "Your game is not converted yet.".to_string()
        } else {
            format!(
                "No converted game in {}: press \"Convert my game\" first.",
                crate::util::show(&l.game)
            )
        };
    } else if !is_file(&l.image) {
        l.problem = format!(
            "The converted game is incomplete ({} is missing): run the converter again.",
            crate::util::show(&l.image)
        );
    } else if l.romfs.as_os_str().is_empty() {
        l.problem = "Your game folder was not found (converter/game.txt): run the converter again.".to_string();
    } else {
        l.warning = path_warning(&l);
    }
    // (an unfinished conversion carries on; a stale one converts again)
    l.convert = can_convert
        && (!l.has_game() || !is_file(&l.image) || !crate::converter::game_current_at(&l.tool, &l.romfs, &l.game));
    let crash_new = l.logs_dir.join("afterglow_crash.txt");
    let crash_old = l.game.join("afterglow_crash.txt");
    l.crash = if is_file(&crash_new) {
        Some(crash_new)
    } else if is_file(&crash_old) {
        Some(crash_old)
    } else {
        None
    };
    l
}

/// UTF-8 bytes of the longest file path under dir (the game opens its files through MAX_PATH buffers).
pub fn longest_path(dir: &Path, depth: usize) -> usize {
    let mut m = 0;
    if let Ok(rd) = std::fs::read_dir(dir) {
        for e in rd.flatten() {
            let p = e.path();
            let n = match e.file_type() {
                Ok(t) if t.is_dir() => {
                    if depth < 32 {
                        longest_path(&p, depth + 1)
                    } else {
                        0
                    }
                }
                _ => crate::util::show(&p).len(),
            };
            if n > m {
                m = n;
            }
        }
    }
    m
}

pub fn path_warning(l: &Layout) -> String {
    const LIMIT: usize = 259; // (MAX_PATH - 1)
    let game = longest_path(&l.romfs, 0);
    let mods = longest_path(&l.game.join("mods"), 0);
    let saves = crate::util::show(&l.user).len() + 80; // (<user>/save/<32 hex digits>/<name>, as host/hos_main.c counts)
    if game > LIMIT {
        format!(
            "Some of your game's file paths are too long for the game (the longest counts {}, it opens up to {}; letters beyond \
             A-Z count 2 or 3): move your game folder to a shorter path ({}).",
            game,
            LIMIT,
            crate::util::show(&l.romfs)
        )
    } else if mods > LIMIT {
        format!(
            "Some file paths in {}/mods are too long for the game (the longest counts {}, it opens up to {}; letters beyond A-Z \
             count 2 or 3): move the Afterglow folder to a shorter path.",
            crate::util::show(&l.game),
            mods,
            LIMIT
        )
    } else if saves > LIMIT {
        format!(
            "The save folder's path ({}) leaves no room for the save files (the game opens paths up to {}; letters beyond A-Z \
             count 2 or 3): move the Afterglow folder to a shorter path.",
            crate::util::show(&l.user),
            LIMIT
        )
    } else {
        String::new()
    }
}

/// (the game moves the report to afterglow_crash.1.txt at its next start: one still there is the last run's)
pub fn crash_notice(l: &Layout) -> String {
    format!(
        "The last game crashed; the report is at {}. \"Collect my logs\" puts it and the logs into one zip to send in.",
        l.crash.as_deref().map(crate::util::show).unwrap_or_default()
    )
}

/// Log redactor covering local folders, usernames, hostnames, and non-loopback IP addresses.
pub fn redact_for(l: &Layout, dump: Option<&Path>, standin: Option<&Path>) -> Redact {
    let mut r = Redact::new();
    r.this_pc(crate::cli::HIDDEN);
    r.path(&crate::util::show(&l.root), "<Afterglow>");
    if !under(&l.game, &l.root) {
        r.path(&crate::util::show(&l.game), "<game folder>");
    }
    if !under(&l.user, &l.root) {
        r.path(&crate::util::show(&l.user), "<user folder>");
    }
    if !l.romfs.as_os_str().is_empty() {
        r.path(&crate::util::show(&dump_of(&l.romfs)), "<your game>");
    }
    if let Some(d) = dump {
        r.path(&crate::util::show(d), "<your game>");
    }
    if let Some(p) = l.online.as_ref() {
        r.path(&crate::util::show(&p.package), "<tester package>");
    }
    if let Some(s) = standin {
        r.path(&crate::util::show(s), "<stand-in>");
    }
    r
}

/// The player's game: the folder that holds exefs and romfs.
pub fn dump_of(romfs: &Path) -> PathBuf {
    let s = crate::util::show(romfs);
    // Windows paths use '\': strip those tails too (the slash spellings stay for Unix and forward-slash paths).
    for tail in ["/base/romfs", "/romfs", "\\base\\romfs", "\\romfs"] {
        if s.len() > tail.len() && s.ends_with(tail) {
            return PathBuf::from(&s[..s.len() - tail.len()]);
        }
    }
    romfs.to_path_buf()
}

/// The labels a log header names.
pub const HIDDEN_LABELS: &str = "<Afterglow> (its folder), <your game> (your game's folder), %USERPROFILE%, <user>, <pc>, <ip> (addresses but 127.x), <hidden> (passes and online settings)";

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_game_folder_given_beside_the_romfs() {
        let d = crate::util::TestDir::new("layout_romfs"); // (under the target dir, not /tmp)
        let romfs = d.join("base").join("romfs");
        std::fs::create_dir_all(romfs.join("msg")).unwrap();
        assert_eq!(romfs_of(&d), crate::util::full(&romfs));
    }

    #[test]
    fn a_romfs_is_its_own_dump() {
        assert_eq!(dump_of(Path::new("/games/Afterglow/base/romfs")), PathBuf::from("/games/Afterglow"));
        assert_eq!(dump_of(Path::new("/games/Afterglow/romfs")), PathBuf::from("/games/Afterglow"));
        assert_eq!(dump_of(Path::new("/games/romfs2")), PathBuf::from("/games/romfs2"));
    }

    #[test]
    fn a_windows_romfs_is_its_own_dump() {
        assert_eq!(
            dump_of(Path::new(r"C:\games\Afterglow\base\romfs")),
            PathBuf::from(r"C:\games\Afterglow")
        );
        assert_eq!(dump_of(Path::new(r"C:\games\Afterglow\romfs")), PathBuf::from(r"C:\games\Afterglow"));
        assert_eq!(dump_of(Path::new(r"C:\games\romfs2")), PathBuf::from(r"C:\games\romfs2"));
    }

    #[test]
    fn a_long_path_is_a_warning() {
        let mut l = Layout::default();
        l.romfs = PathBuf::from("/x");
        l.user = PathBuf::from("/y");
        assert_eq!(path_warning(&l), "");
        l.user = PathBuf::from(format!("/{}", "u".repeat(200)));
        assert!(path_warning(&l).starts_with("The save folder's path"));
    }
    #[test]
    fn a_store_binary_never_takes_the_store_for_its_root() {
        let here = Path::new("/nix/store/abc-afterglow-0/bin");
        // Expected roots in the host's own shape: full() adds the drive on Windows, where "/" paths are root-relative.
        let proj = crate::util::full(Path::new("/home/me/proj"));
        let work = crate::util::full(Path::new("/work"));
        assert!(under_store(here));
        assert_eq!(standalone_root(here, Some(&proj), None), Some(proj.clone()));
        assert_eq!(standalone_root(here, Some(&proj), Some(&work)), Some(work.clone()));
        // The working directory is no better when it is a store path too: the data folder is the only writable place left.
        let data = crate::util::TestDir::new("layout_store_data");
        let old = std::env::var("XDG_DATA_HOME").ok();
        std::env::set_var("XDG_DATA_HOME", data.path());
        let from_data = standalone_root(here, Some(Path::new("/nix/store/x/bin")), None);
        match old {
            Some(v) => std::env::set_var("XDG_DATA_HOME", v),
            None => std::env::remove_var("XDG_DATA_HOME"),
        }
        assert_eq!(from_data, Some(data.path().join("afterglow")));
        assert!(!under_store(&from_data.unwrap()));
        // A source build keeps its own folder.
        assert_eq!(standalone_root(Path::new("/home/me/build/bin"), Some(&proj), None), None);
    }

    #[test]
    fn packaged_prefix_covers_store_and_appimage() {
        for p in [
            "/nix/store/abc-afterglow-0/bin",
            "/run/current-system/sw/bin",
            "/tmp/.mount_AftergAbC/usr/bin",
        ] {
            assert!(packaged_prefix(Path::new(p), "", ""), "{p}");
        }
        // FHS paths are judged by writability, not by name; a folder merely starting with "/usr" is not /usr.
        assert!(!packaged_prefix(Path::new("/usr/bin/afterglow-launcher"), "", ""));
        assert!(!packaged_prefix(Path::new("/opt/afterglow/bin"), "", ""));
        assert!(!packaged_prefix(Path::new("/usr-local/bin"), "", ""));
        assert!(!packaged_prefix(Path::new("/home/me/build/bin"), "", ""));
        assert!(packaged_prefix(Path::new("/home/me/build/bin"), "/home/me/build", ""));
        assert!(packaged_prefix(Path::new("/tmp/app/AppDir/usr/bin"), "/tmp/app/AppDir", "/tmp/app/Afterglow.AppImage"));
        assert!(packaged_prefix(Path::new("/tmp/app/Afterglow.AppImage"), "", "/tmp/app/Afterglow.AppImage"));
    }

    #[test]
    fn writable_fhs_install_is_not_packaged() {
        for p in ["/opt/afterglow/bin", "/usr/local/bin/afterglow-launcher", "/usr/bin/afterglow-launcher", "/usr/share/afterglow", "/lib/x86_64-linux-gnu"] {
            assert!(!packaged_prefix(Path::new(p), "", ""), "{p}");
            // A writable folder there is a source build; a read-only one is still an install.
            assert!(!packaged_dir_where(Path::new(p), true, true), "{p}");
            assert!(packaged_dir_where(Path::new(p), true, false), "{p}");
        }
        // Store paths stay packaged even if the writability check says otherwise.
        assert!(packaged_dir_where(Path::new("/nix/store/abc/bin"), true, true));
    }

    #[test]
    fn writable_source_and_bundle_dirs_keep_their_own_root() {
        let d = crate::util::TestDir::new("layout_source");
        let bin = d.join("bin");
        std::fs::create_dir_all(&bin).unwrap();
        assert!(!under_store(&bin));
        assert_eq!(standalone_root(&bin, Some(Path::new("/home/me/proj")), None), None);
    }

    #[test]
    fn appimage_appdir_is_packaged_and_never_the_work_folder() {
        let d = crate::util::TestDir::new("layout_appimage");
        let appdir = d.join("AppDir");
        let bin = appdir.join("usr").join("bin");
        std::fs::create_dir_all(&bin).unwrap();
        let proj = d.join("proj");
        std::fs::create_dir_all(&proj).unwrap();
        assert_eq!(standalone_root(&bin, Some(&proj), None), None);
        let old = std::env::var("APPDIR").ok();
        std::env::set_var("APPDIR", &appdir);
        assert!(under_store(&bin));
        assert_eq!(standalone_root(&bin, Some(&proj), None), Some(crate::util::full(&proj)));
        // The working directory is no better when it is inside $APPDIR too.
        if let Some(root) = standalone_root(&bin, Some(&bin), None) {
            assert!(!root.starts_with(&appdir), "{}", root.display());
        }
        match old {
            Some(v) => std::env::set_var("APPDIR", v),
            None => std::env::remove_var("APPDIR"),
        }
    }

    #[cfg(unix)]
    #[test]
    fn read_only_existing_folder_counts_as_packaged() {
        use std::os::unix::fs::PermissionsExt;
        if crate::sys::is_root() {
            return;
        }
        let d = crate::util::TestDir::new("layout_readonly");
        let ro = d.join("bundle");
        std::fs::create_dir_all(&ro).unwrap();
        let proj = d.join("proj");
        std::fs::create_dir_all(&proj).unwrap();
        std::fs::set_permissions(&ro, std::fs::Permissions::from_mode(0o555)).unwrap();
        assert_eq!(standalone_root(&ro, Some(&proj), None), Some(crate::util::full(&proj)));
        std::fs::set_permissions(&ro, std::fs::Permissions::from_mode(0o755)).unwrap();
    }

    #[test]
    fn standalone_game_dir_puts_config_logs_user_under_game() {
        let d = crate::util::TestDir::new("layout_standalone");
        std::fs::create_dir_all(d.join("logs")).unwrap();
        std::fs::write(d.join("logs").join("afterglow_crash.txt"), "boom
").unwrap();
        let mut a = crate::cli::Args::default();
        a.game = Some(d.path().to_string_lossy().into_owned());
        let l = find_layout(&a);
        assert_eq!(l.root, l.game);
        assert_eq!(l.user, l.game.join("user"));
        assert_eq!(l.config_dir, l.game.join("config"));
        assert_eq!(l.logs_dir, l.game.join("logs"));
        assert_eq!(l.env_file, l.game.join("config").join("launcher_env.txt"));
        assert_eq!(l.log_file, l.game.join("logs").join("launcher_log.txt"));
        assert_eq!(l.crash.as_deref(), Some(l.logs_dir.join("afterglow_crash.txt").as_path()));
        assert_eq!(l.switch_file, l.user.join("beta").join("botmatch.txt"));
    }

    #[test]
    fn bundle_game_dir_uses_parent_root_and_game_subfolders() {
        let d = crate::util::TestDir::new("layout_bundle");
        let game = d.join("game");
        std::fs::create_dir_all(&game).unwrap();
        std::fs::create_dir_all(d.join("converter")).unwrap();
        std::fs::write(game.join("afterglow_crash.txt"), "old boom
").unwrap();
        let mut a = crate::cli::Args::default();
        a.game = Some(game.to_string_lossy().into_owned());
        let l = find_layout(&a);
        assert_eq!(l.root, crate::util::full(d.path()));
        assert_eq!(l.game, crate::util::full(&game));
        assert_eq!(l.user, l.root.join("user"));
        assert_eq!(l.env_file, l.game.join("config").join("launcher_env.txt"));
        assert_eq!(l.log_file, l.game.join("logs").join("launcher_log.txt"));
        assert_eq!(l.crash.as_deref(), Some(l.game.join("afterglow_crash.txt").as_path()));
    }
}
