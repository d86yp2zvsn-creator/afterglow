//! The Duskbluds multiplayer (`<game>/online`): the online plugin from its own releases, the sign-in and check-in with our
//! server, and the relay choice. The port plays offline without any of it; nothing here runs before the player signs in.
//!
//! A release counts only with a list of files signed by the offline update key for exactly that version, as in the emulator's
//! launcher (dusk-plugin, `Releases.cs` and `Signin.cs`). Nothing under `user/` is ever replaced by an update.
use std::collections::BTreeSet;
use std::fs;
use std::io::Read as _;
use std::net::Ipv4Addr;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::time::Duration;

use crate::online::{ipv4, line_of, lines_in, on_pc, port_num, words};
use crate::online_sync::{self as sync, ChannelManifest, CheckinInfo, RelayEntry, SyncConfig, TempFile};
use crate::updater;

const FEED: &str = "https://git.duskbluds.com/api/v1/repos/Afterglow/dusk-plugin/releases";
/// Public half of the update key (dusk-plugin and dusk-server hold the same one).
const KEY: &str = "<RSAKeyValue><Modulus>1xAdND54+5h+BczEMrBXHtmR3LX1IFeGmhpqsiABFyVW7Kg7QP54jP3TTzp9v8dixR7eA81AJ0xbtFTTMEhp5llU73RK0Ii8dReokR00aV24+aOXWWwZBHrhLWZFtIlH+ABbQgSdszmeEl6aroQQEE0QlGy5TgRh4wVcAuxwq+gN+qozwbNRBL7vtzwNdoPlakTJrBvMU0FPAgLV5kyL0RIiYGsrR/uLo9a5bAeLwIHkB2O2y1/DHgyce++wGCYcOCaa2O5yC+zvtNXwJU0+7cIcDUG3uY+3MHK53hSSlGY3OEwvhGZfhYvldgFKfgKtK6ni7EL+8tqz+WzymdbDpQ==</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>";
const TAG: &str = "duskbloods-plugin-v";
/// The signed list, its signed name's ending, and the start of the download's name: one set per system.
const LIST: &str = if cfg!(windows) { "plugin-files.json" } else { "plugin-files-linux.json" };
const SUFFIX: &str = if cfg!(windows) { "" } else { "-linux" };
const ZIP: &str = if cfg!(windows) { "Duskbloods-plugin-" } else { "dusk-plugin-linux-" };
const MAX_DOWNLOAD: u64 = 128 << 20;
const DOOR_PORT: u16 = 18443;
/// Another relay than the server's first one must be this much faster.
const RELAY_GAIN_MS: u32 = 10;

/// Whether there is an online plugin for this system.
pub const SUPPORTED: bool = cfg!(all(any(windows, target_os = "linux"), target_arch = "x86_64"));

/// `<game>/online`: the one folder the multiplayer lives in.
pub fn folder(l: &crate::layout::Layout) -> PathBuf {
    l.game.join("online")
}

struct Source {
    feed: String,
    key: String,
}

impl Source {
    /// The release page; `AG_PLUGIN_FEED` with `AG_PLUGIN_FEED_KEY` (a key file) is for tests on this PC only.
    fn get() -> Source {
        let feed = std::env::var("AG_PLUGIN_FEED").unwrap_or_default();
        if feed.starts_with("http://127.0.0.1:") {
            let key = std::env::var("AG_PLUGIN_FEED_KEY").ok().and_then(|p| fs::read_to_string(p).ok());
            return Source { feed, key: key.unwrap_or_else(|| KEY.to_string()) };
        }
        Source { feed: FEED.to_string(), key: KEY.to_string() }
    }

    fn checked<'a>(&self, url: &'a str) -> Result<&'a str, String> {
        let local = self.feed.starts_with("http://127.0.0.1:") && url.starts_with("http://127.0.0.1:");
        if local || url.starts_with("https://") { Ok(url) } else { Err("its download address is not a secure one".to_string()) }
    }
}

struct Release {
    version: String,
    list: String,
    zip: String,
    size: u64,
}

fn parts(version: &str) -> Option<Vec<u32>> {
    let v: Vec<u32> = version.split('.').map(|p| p.parse().ok().filter(|_| p.len() <= 5)).collect::<Option<_>>()?;
    (2..=4).contains(&v.len()).then_some(v)
}

/// The highest finished release that has this system's files.
fn newest(feed: &str) -> Option<Release> {
    let all: serde_json::Value = serde_json::from_str(feed).ok()?;
    let mut best: Option<Release> = None;
    for r in all.as_array()? {
        if r["draft"].as_bool() == Some(true) || r["prerelease"].as_bool() == Some(true) {
            continue;
        }
        let Some(version) = r["tag_name"].as_str().and_then(|t| t.strip_prefix(TAG)) else { continue };
        let Some(number) = parts(version) else { continue };
        if best.as_ref().and_then(|b| parts(&b.version)).is_some_and(|b| b >= number) {
            continue;
        }
        let asset = |want: &dyn Fn(&str) -> bool| {
            r["assets"].as_array()?.iter().find(|a| a["name"].as_str().is_some_and(want)).cloned()
        };
        let list = asset(&|n| n == LIST);
        let zip = asset(&|n| n.starts_with(ZIP) && n.ends_with(".zip"));
        if let (Some(list), Some(zip)) = (list, zip) {
            let url = |a: &serde_json::Value| a["browser_download_url"].as_str().unwrap_or("").to_string();
            best = Some(Release {
                version: version.to_string(),
                list: url(&list),
                zip: url(&zip),
                size: zip["size"].as_u64().unwrap_or(0),
            });
        }
    }
    best
}

/// A signed list for `version`, or why it is not one.
fn signed_list(text: &str, version: &str, key: &str) -> Result<ChannelManifest, String> {
    let m = sync::parse_manifest_json(text.trim_start_matches('\u{feff}'))?;
    sync::verify_manifest_signature(&sync::parse_rsa_public_key_der(key)?, &format!("plugin-{version}{SUFFIX}"), &m)
        .map_err(|_| "it is not signed correctly".to_string())?;
    Ok(m)
}

/// The list the installed files came with (`<online>/plugin-files.json`), checked again.
fn kept_list(online: &Path, key: &str) -> Option<(String, ChannelManifest)> {
    let text = fs::read_to_string(online.join("plugin-files.json")).ok()?;
    let v: serde_json::Value = serde_json::from_str(text.trim_start_matches('\u{feff}')).ok()?;
    let version = v["version"].as_str()?.to_string();
    parts(&version)?;
    let m = signed_list(&text, &version, key).ok()?;
    Some((version, m))
}

/// The files of a release the port uses: the libraries and `beta/`. The emulator's own launcher and notes stay out.
fn ours(rel: &str) -> bool {
    let library = if cfg!(windows) { ".dll" } else { ".so" };
    rel.starts_with("beta/") || (!rel.contains('/') && rel.ends_with(library))
}

fn is_same(online: &Path, m: &ChannelManifest, rel: &str) -> bool {
    m.files.get(rel).is_some_and(|e| sync::file_matches(&online.join(rel), e.size, &e.sha256))
}

/// The installed version, when the plugin is the one of a signed release.
pub fn installed(online: &Path) -> Option<String> {
    let (version, m) = kept_list(online, &Source::get().key)?;
    is_same(online, &m, crate::layout::plugin_name()).then_some(version)
}

/// What `/checkin` hears: "pc-port <multiplayer version>" and the plugin's SHA-256.
fn identity(online: &Path) -> (String, String) {
    use sha2::Digest as _;
    let sha = fs::read(online.join(crate::layout::plugin_name())).map(|b| hex::encode(sha2::Sha256::digest(b))).unwrap_or_default();
    (format!("pc-port {}", installed(online).unwrap_or_default()).trim_end().to_string(), sha)
}

/// Bring the plugin and its files to the newest release, repairing what differs. Ok: the version there now, and whether
/// anything was written. Err: nothing was changed.
pub fn update(online: &Path) -> Result<(String, bool), String> {
    static ONE_AT_A_TIME: Mutex<()> = Mutex::new(());
    let _one = ONE_AT_A_TIME.lock().unwrap_or_else(|e| e.into_inner());
    if !SUPPORTED {
        return Err("The multiplayer is not available for this system.".to_string());
    }
    if online.parent().is_some_and(crate::ini::game_running) {
        return Err("The multiplayer was not updated: the game is running from this folder; it updates at the next start.".into());
    }
    update_from(online, &Source::get()).map_err(|e| format!("The multiplayer was not updated: {e}."))
}

fn update_from(online: &Path, src: &Source) -> Result<(String, bool), String> {
    let agent = updater::http_agent(Some(Duration::from_secs(20)));
    let feed = updater::http_get_text(&agent, &format!("{}?limit=50", src.feed)).map_err(|_| "its download site could not be reached")?;
    let new = newest(&feed).ok_or("there is no release for this system yet")?;
    let kept = kept_list(online, &src.key);
    let (list, text) = match &kept {
        // (never back to an older version)
        Some((v, m)) if parts(v) >= parts(&new.version) => {
            if v != &new.version {
                return Ok((v.clone(), false));
            }
            (m.clone(), None)
        }
        _ => {
            let text = updater::http_get_text(&agent, src.checked(&new.list)?).map_err(|_| "its download site could not be reached")?;
            (signed_list(&text, &new.version, &src.key)?, Some(text))
        }
    };
    if !list.files.contains_key(crate::layout::plugin_name()) {
        return Err("the new release does not have the plugin in it".to_string());
    }
    let mut todo = Vec::new();
    for rel in list.files.keys().filter(|r| ours(r)) {
        // (an address list the player or the server changed stays)
        let changed = rel == "beta/relays.txt"
            && online.join(rel).is_file()
            && !kept.as_ref().is_some_and(|(_, m)| is_same(online, m, rel));
        if !changed && !is_same(online, &list, rel) {
            todo.push(rel.clone());
        }
    }
    if todo.is_empty() && text.is_none() {
        return Ok((new.version, false));
    }
    let temp = online.join("update-temp");
    let _ = fs::remove_dir_all(&temp);
    let done = (|| {
        let mut staged = Vec::new();
        if !todo.is_empty() {
            updater::extract_zip_bytes(&download(&new, src)?, &temp)?;
        }
        for rel in &todo {
            let from = temp.join(sync::safe_rel_path(rel)?);
            let want = &list.files[rel];
            if !sync::file_matches(&from, want.size, &want.sha256) {
                return Err("the download does not match its signed list".to_string());
            }
            staged.push((TempFile(from), online.join(rel)));
        }
        if let Some(text) = &text {
            // (last: a broken-off update is done again)
            let from = temp.join("signed-list");
            fs::create_dir_all(&temp).and_then(|_| fs::write(&from, text)).map_err(|e| format!("the files could not be written ({e})"))?;
            staged.push((TempFile(from), online.join("plugin-files.json")));
        }
        if online.parent().is_some_and(crate::ini::game_running) {
            return Err("the game is running from this folder; it updates at the next start".into());
        }
        for (_, to) in &staged {
            if let Some(dir) = to.parent() {
                fs::create_dir_all(dir).map_err(|e| format!("the files could not be written ({e})"))?;
            }
        }
        let gone: Vec<PathBuf> = list
            .removed
            .iter()
            .filter(|r| ours(r))
            .map(|r| online.join(r))
            .filter(|p| p.is_file())
            .collect();
        sync::apply_changes(&staged, &gone)
    })();
    let _ = fs::remove_dir_all(&temp);
    done.map(|_| (new.version, true))
}

fn download(r: &Release, src: &Source) -> Result<Vec<u8>, String> {
    if r.size == 0 || r.size > MAX_DOWNLOAD {
        return Err("the download has an impossible size".to_string());
    }
    let agent = updater::http_agent(Some(Duration::from_secs(600)));
    let mut data = Vec::new();
    agent
        .get(src.checked(&r.zip)?)
        .call()
        .map_err(|_| "its download site could not be reached".to_string())?
        .body_mut()
        .as_reader()
        .take(r.size + 1)
        .read_to_end(&mut data)
        .map_err(|_| "the download broke off".to_string())?;
    if data.len() as u64 != r.size { Err("the download broke off".to_string()) } else { Ok(data) }
}

// ---------------------------------------------------------------- the server ------------------------------------------------

/// The front doors in order: this copy's own `user/beta/server.txt`, `beta/relays.txt`, then where the last sign-in went.
fn front_doors(online: &Path) -> Vec<(String, u16)> {
    let ub = online.join("user").join("beta");
    let mut lines: Vec<String> = line_of(&ub.join("server.txt")).into_iter().collect();
    lines.extend(lines_in(&online.join("beta").join("relays.txt")));
    lines.extend(line_of(&ub.join("frontdoor.txt")));
    let mut out = Vec::new();
    for l in &lines {
        let w = words(l);
        let Some(host) = w.first().filter(|h| ipv4(h)) else { continue };
        let port = match w.get(1) {
            Some(p) => match port_num(p) {
                Some(p) => p,
                None => continue,
            },
            None => DOOR_PORT,
        };
        if !out.contains(&(host.to_string(), port)) {
            out.push((host.to_string(), port));
        }
    }
    out
}

/// The connection to the first front door that answers (the first one when none does: its error is the one shown).
fn connect(online: &Path, real: bool) -> Result<SyncConfig, String> {
    let doors = front_doors(online);
    if doors.is_empty() {
        return Err("This copy names no server (beta/relays.txt is missing).".to_string());
    }
    if !real && doors.iter().any(|(h, _)| !on_pc(h)) {
        return Err("The multiplayer's server is not on this PC: sign in on the Online tab (or --online-real).".to_string());
    }
    let beta = online.join("beta");
    let (launcher, plugin) = identity(online);
    let base = SyncConfig {
        pass: line_of(&online.join("user").join("beta").join("pass.txt")).unwrap_or_default(),
        ca_cert: [beta.join("ca.der"), beta.join("beta_ca.pem")].into_iter().find(|p| p.is_file()),
        dest_dir: online.to_path_buf(),
        launcher,
        plugin,
        ..Default::default()
    };
    let at = |(h, p): &(String, u16), timeout| SyncConfig { server: format!("{h}:{p}"), timeout, ..base.clone() };
    let found = match doors.len() {
        1 => None,
        _ => doors.iter().find(|d| sync::answers(&at(d, Duration::from_secs(8)))),
    };
    Ok(at(found.unwrap_or(&doors[0]), Duration::from_secs(30)))
}

/// Sign in with an invite code, or as a guest, or with the pass that is there. Installs the plugin first.
pub fn sign_in(online: &Path, code: &str, user: &str, log: &mut Vec<String>) -> Result<CheckinInfo, String> {
    let (version, changed) = update(online)?;
    if changed {
        log.push(format!("multiplayer: version {version} installed"));
    }
    let cfg = connect(online, true)?;
    if !code.trim().is_empty() || cfg.pass.is_empty() {
        let r = if code.trim().is_empty() { sync::guest_signin(&cfg, user)? } else { sync::redeem_invite(&cfg, code, user)? };
        if r.need_name {
            return Err(r.error);
        }
        sync::write_pass(online, &r.pass)?;
    }
    check_in(online, true, log)
}

/// The check-in before every start: opens the server for this PC, updates when the server asks for it, picks the relay.
pub fn check_in(online: &Path, real: bool, log: &mut Vec<String>) -> Result<CheckinInfo, String> {
    let mut cfg = connect(online, real)?;
    let mut ci = sync::checkin_and_save(&cfg, "").map_err(plain_error)?;
    if !ci.update_required.is_empty() {
        let (version, _) = update(online)?;
        log.push(format!("multiplayer: the server asked for an update; version {version} is installed"));
        (cfg.launcher, cfg.plugin) = identity(online);
        ci = sync::checkin_and_save(&cfg, "").map_err(plain_error)?;
        if !ci.update_required.is_empty() {
            return Err(format!(
                "The server wants a newer version of the multiplayer ({}). This PC has {version}, the newest there is for it. Try again later.",
                ci.update_required
            ));
        }
    }
    pick_relay(online, &cfg, &ci.relays, log);
    Ok(ci)
}

/// A server's refusal is shown as it says it; no answer at all in plain words.
fn plain_error(e: String) -> String {
    match e.strip_prefix("POST /checkin: ") {
        Some(_) => "The server did not answer. Check your internet connection and try again.".to_string(),
        None => e,
    }
}

// ---------------------------------------------------------------- the relay -------------------------------------------------

fn is_public(host: &str) -> bool {
    let Ok(ip) = host.parse::<Ipv4Addr>() else { return false };
    let [a, b, ..] = ip.octets();
    !(ip.is_loopback() || ip.is_private() || ip.is_link_local() || ip.is_documentation())
        && a != 0
        && a < 224
        && !(a == 100 && (64..128).contains(&b))
        && !(a == 198 && (b == 18 || b == 19))
}

/// The relays this copy may ping: those its own files or the front door name (a loopback one: a test on this PC).
fn usable_relays(online: &Path, door: &str, relays: &[RelayEntry]) -> Vec<RelayEntry> {
    let mut known: BTreeSet<String> = front_doors(online).into_iter().map(|(h, _)| h).collect();
    known.insert(door.to_string());
    for l in lines_in(&online.join("beta").join("approved_relays.txt")) {
        known.extend(words(&l).first().filter(|w| !w.starts_with('#')).map(|w| w.to_string()));
    }
    let id_ok = |s: &str| {
        s.strip_prefix("str:")
            .is_some_and(|r| (1..=64).contains(&r.len()) && r.bytes().all(|c| c.is_ascii_alphanumeric() || b"_.-".contains(&c)))
    };
    relays
        .iter()
        .filter(|r| known.contains(&r.address) && id_ok(&r.server_id) && (is_public(&r.address) || (on_pc(&r.address) && on_pc(door))))
        .take(16)
        .cloned()
        .collect()
}

/// The first relay (the match server itself) unless another is clearly faster; None when none answers.
fn best_relay(times: &[Option<u32>]) -> Option<usize> {
    let ms = |i: usize| times[i].unwrap_or(9999);
    let mut best = 0;
    for i in 1..times.len() {
        if ms(i) + RELAY_GAIN_MS < ms(best) {
            best = i;
        }
    }
    times.get(best).copied().flatten().map(|_| best)
}

fn pick_relay(online: &Path, cfg: &SyncConfig, relays: &[RelayEntry], log: &mut Vec<String>) {
    let file = online.join("user").join("beta").join("relay.txt");
    let _ = fs::remove_file(&file); // (none: the front door's own address carries the match)
    let door = cfg.server.split(':').next().unwrap_or("");
    let list = usable_relays(online, door, relays);
    if list.is_empty() {
        return;
    }
    let asked: Vec<_> = list
        .iter()
        .map(|r| {
            let host = r.address.clone();
            std::thread::spawn(move || ping(&host))
        })
        .collect();
    let times: Vec<Option<u32>> = asked.into_iter().map(|t| t.join().ok().flatten()).collect();
    let best = best_relay(&times);
    let pings: serde_json::Map<String, serde_json::Value> =
        list.iter().zip(&times).map(|(r, t)| (r.name.clone(), t.unwrap_or(9999).into())).collect();
    let _ = sync::report_relay(cfg, pings.into(), best.map(|b| list[b].name.as_str()));
    if let Some(b) = best {
        let r = &list[b];
        if fs::write(&file, format!("{} {} {}\n", r.address, r.port, r.server_id)).is_ok() {
            log.push(format!("multiplayer: relay {} ({} ms)", r.name, times[b].unwrap_or(0)));
        }
    }
}

/// The median of five pings by the system's own `ping`, in ms.
fn ping(host: &str) -> Option<u32> {
    #[cfg(windows)]
    let mut c = std::process::Command::new(crate::sys::windows_system_dir().join("ping.exe"));
    #[cfg(windows)]
    std::os::windows::process::CommandExt::creation_flags(&mut c, crate::online::CREATE_NO_WINDOW).args(["-n", "5", "-w", "1000"]);
    #[cfg(not(windows))]
    let mut c = std::process::Command::new("ping");
    #[cfg(not(windows))]
    c.args(["-n", "-c", "5", "-i", "0.3", "-W", "1"]);
    let out = c.arg(host).stdin(std::process::Stdio::null()).output().ok()?;
    let mut t = ping_times(&String::from_utf8_lossy(&out.stdout));
    t.sort_unstable();
    t.get(t.len().checked_sub(1)? / 2).copied()
}

/// The "23 ms" of every answer line, in any language: the lines with a TTL.
fn ping_times(text: &str) -> Vec<u32> {
    text.lines()
        .filter(|l| l.to_ascii_lowercase().contains("ttl="))
        .filter_map(|l| {
            let before = &l[..l.to_ascii_lowercase().rfind("ms")?];
            let digits = before.trim_end();
            let start = digits.rfind(|c: char| !c.is_ascii_digit() && c != '.').map_or(0, |i| i + digits[i..].chars().next().map_or(1, char::len_utf8));
            digits[start..].parse::<f64>().ok().map(|f| f.round() as u32)
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_newest_finished_release_with_our_files_is_taken() {
        let r = |tag: &str, extra: &str, list: &str| {
            format!(
                r#"{{"tag_name":"{tag}"{extra},"assets":[{{"name":"{list}","browser_download_url":"https://x/l"}},{{"name":"{ZIP}1.zip","size":5,"browser_download_url":"https://x/z"}}]}}"#
            )
        };
        let feed = format!(
            "[{},{},{},{},{}]",
            r("duskbloods-plugin-v0.5.9", "", LIST),
            r("duskbloods-plugin-v0.5.10", "", LIST),
            r("duskbloods-plugin-v0.6.0", r#","draft":true"#, LIST),
            r("duskbloods-plugin-v0.7.0", "", "other.json"),
            r("duskbloods-plugin-v9", "", LIST)
        );
        let n = newest(&feed).unwrap();
        assert_eq!((n.version.as_str(), n.size, n.zip.as_str()), ("0.5.10", 5, "https://x/z"));
        assert!(newest("[]").is_none());
    }

    #[test]
    fn an_unsigned_list_is_refused_and_only_our_files_are_taken() {
        let text = r#"{"version":"1.0","files":{},"signature":"AAAA"}"#;
        assert!(signed_list(text, "1.0", KEY).is_err());
        assert!(ours("beta/relays.txt") && !ours("user/beta/pass.txt") && !ours("Duskbloods.exe") && !ours("x/y.dll"));
        assert!(ours(crate::layout::plugin_name()));
        let s = Source { feed: FEED.to_string(), key: KEY.to_string() };
        assert!(s.checked("http://127.0.0.1:1/a").is_err() && s.checked("https://x/a").is_ok());
    }

    #[cfg(all(any(windows, target_os = "linux"), target_arch = "x86_64"))]
    #[test]
    fn a_running_game_stops_the_update() {
        let d = crate::util::TestDir::new("duskbluds_running");
        let game = d.path().to_path_buf();
        let lock = crate::ini::write_path(&game).with_file_name(crate::ini::LOCK_NAME);
        fs::create_dir_all(lock.parent().unwrap()).unwrap();
        let held = fs::OpenOptions::new().read(true).write(true).create(true).truncate(false).open(&lock).unwrap();
        held.lock().unwrap(); // (a second handle, as the game holds it)
        let online = game.join("online");
        let e = update(&online).unwrap_err();
        assert!(e.contains("the game is running"), "{e}");
        assert!(!online.exists());
        held.unlock().unwrap();
    }

    #[test]
    fn front_doors_keep_their_order_once_each() {
        let d = crate::util::TestDir::new("duskbluds_doors");
        for sub in ["beta", "user/beta"] {
            fs::create_dir_all(d.join(sub)).unwrap();
        }
        fs::write(d.join("beta/relays.txt"), "# note\r\n127.0.0.2 1000\r\n127.0.0.3\r\nname 5\r\n127.0.0.4 x\r\n").unwrap();
        fs::write(d.join("user/beta/server.txt"), "127.0.0.1\n").unwrap();
        fs::write(d.join("user/beta/frontdoor.txt"), "127.0.0.2 1000\n").unwrap();
        let want: Vec<(String, u16)> =
            [("127.0.0.1", 18443), ("127.0.0.2", 1000), ("127.0.0.3", 18443)].map(|(h, p)| (h.to_string(), p)).to_vec();
        assert_eq!(front_doors(&d), want);
        fs::write(d.join("beta/relays.txt"), "203.0.113.9\n").unwrap();
        assert!(connect(&d, false).unwrap_err().contains("Online tab"));
    }

    #[test]
    fn a_relay_must_be_known_and_clearly_faster() {
        assert_eq!(best_relay(&[Some(50), Some(41), Some(45)]), Some(0));
        assert_eq!(best_relay(&[Some(50), Some(39)]), Some(1));
        assert_eq!(best_relay(&[None, Some(80)]), Some(1));
        assert_eq!(best_relay(&[None, None]), None);
        assert_eq!(best_relay(&[]), None);
        let d = crate::util::TestDir::new("duskbluds_relays");
        let r = |address: &str, id: &str| RelayEntry { name: "n".into(), address: address.into(), port: 1, server_id: id.into() };
        let list = [r("8.8.8.8", "str:a"), r("9.9.9.9", "str:a"), r("8.8.8.8", "bad"), r("127.0.0.1", "str:a")];
        assert_eq!(usable_relays(&d, "8.8.8.8", &list), vec![r("8.8.8.8", "str:a")]);
        assert_eq!(usable_relays(&d, "127.0.0.1", &list), vec![r("127.0.0.1", "str:a")]);
    }

    #[test]
    fn ping_answers_are_read_in_any_language() {
        let text = "Reply from 1.2.3.4: bytes=32 time=23ms TTL=52\nAntwort von 1.2.3.4: Bytes=32 Zeit<1ms TTL=52\n\
                    R\u{e9}ponse de 1.2.3.4 : octets=32 temps=12 ms TTL=52\n64 bytes from 1.2.3.4: icmp_seq=1 ttl=52 time=9.61 ms\n\
                    Request timed out.\nMinimum = 1ms, Maximum = 2ms\n";
        assert_eq!(ping_times(text), vec![23, 1, 12, 10]);
    }
}
