//! (afterglow) `--standin`: manages `scripts/online_standin.py` local test servers for offline/online dev runs.
//!
//! Reads `standin.json` (the front door's port, the CA, the front door's pid, whether the relay runs) and, when the stand-in
//! wrote one after it started, `game_env.cmd` (the settings the stand-in's own first pass used). Every value comes from the
//! launcher's own folder: a line that would send a setting off this PC is refused (the stand-in is for this PC only, owner
//! gate G-real covers servers elsewhere).
//!
//! Platform split: on Windows the front door is checked the way the C++ does it, against the TCP table
//! (`GetExtendedTcpTable`, never dialling it) and `OpenProcess`. On Unix there is no portable process table without `/proc`,
//! so the check is a TCP connect to 127.0.0.1:<port> (which is a dial: a listener is what it proves) and the pid is not
//! checked at all — `alive` returns None, meaning "not knowable here" rather than "dead".

#[cfg(unix)]
use std::net::{Ipv4Addr, SocketAddrV4, TcpStream};
use std::path::{Path, PathBuf};
#[cfg(unix)]
use std::time::Duration;
use std::time::SystemTime;

/// The settings the stand-in's `game_env.cmd` may name (`settings_name` there).
pub const SETTINGS_PREFIXES: [&str; 4] = ["HOS_", "EDEN_", "AG_", "DUSK_"];
/// The names whose values must never be written to a log or a report (`p.secrets` there).
pub const SECRET_NAMES: [&str; 5] = [
    "EDEN_NX2_DUSK_TOKEN",
    "EDEN_NX2_DUSK_SELF_KEY",
    "EDEN_NX2_DUSK_CONSOLE",
    "HOS_NPLN_SECRET",
    "HOS_NPLN_CODE",
];

/// What the launcher does with the game: the settings it gets, and what may be logged about them.
#[derive(Debug, Default, Clone)]
pub struct Plan {
    pub port: u32,
    pub ca: PathBuf,
    pub relay: bool,
    /// The `NAME=VALUE` pairs for the game's environment, in the stand-in's order.
    pub vars: Vec<(String, String)>,
    /// The values a log must never show.
    pub secrets: Vec<String>,
    /// The lines to log (names and sources only, never a value).
    pub lines: Vec<String>,
}

/// The members of `standin.json` the launcher reads (`[port, ca, pids.frontdoor, relay]`).
#[derive(Debug, Default, Clone)]
pub struct StandinJson {
    pub port: u32,
    pub ca: String,
    pub frontdoor_pid: u32,
    pub relay: bool,
}

/// Reads the top level of `standin.json` (Python's `json.dump` of a dict): enough JSON to read its members, and only the
/// ones the launcher uses. None: not an object, or no `port` / `ca`.
pub fn parse_standin_json(text: &str) -> Option<StandinJson> {
    let v: serde_json::Value = serde_json::from_str(text).ok()?;
    let obj = v.as_object()?;
    let mut j = StandinJson { relay: obj.contains_key("relay"), ..Default::default() };
    j.port = obj.get("port").and_then(as_uint).unwrap_or(0);
    j.ca = obj.get("ca").and_then(|v| v.as_str()).unwrap_or_default().to_string();
    j.frontdoor_pid = obj
        .get("pids")
        .and_then(|p| p.as_object())
        .and_then(|p| p.get("frontdoor"))
        .and_then(as_uint)
        .unwrap_or(0);
    Some(j)
}

/// A JSON number as the C++'s `as_uint` reads it: digits only, no sign, no fraction, <= 0xffffffff; 0 otherwise.
fn as_uint(v: &serde_json::Value) -> Option<u32> {
    let n = v.as_u64()?;
    if n > u32::MAX as u64 {
        return None;
    }
    Some(n as u32)
}

/// `localhost` or `127.*`: on this PC.
pub fn loopback_ip(host: &str) -> bool {
    host == "localhost" || host.starts_with("127.")
}

/// An address off this PC in a value: any IPv4 literal outside 127.x, or the host of the two server settings.
pub fn off_pc(name: &str, v: &str) -> bool {
    let b = v.as_bytes();
    let mut i = 0usize;
    while i < b.len() {
        if !b[i].is_ascii_digit() || (i > 0 && (b[i - 1].is_ascii_digit() || b[i - 1] == b'.')) {
            i += 1;
            continue;
        }
        let mut j = i;
        let mut dots = 0;
        while j < b.len() && (b[j].is_ascii_digit() || (b[j] == b'.' && dots < 3)) {
            if b[j] == b'.' {
                dots += 1;
            }
            j += 1;
        }
        if dots == 3 && &v[i..j.min(v.len())] != "127." && !v[i..].starts_with("127.") {
            return true;
        }
        i = j.max(i + 1);
    }
    let host = if name == "EDEN_NX2_ONLINE_SERVER" {
        match v.rfind(':') {
            Some(at) => &v[..at],
            None => v,
        }
    } else if name == "EDEN_NX2_DUSK_SHARE" && v.starts_with("net://") {
        let rest = &v[6..];
        match rest.find([':', '/']) {
            Some(at) => &rest[..at],
            None => rest,
        }
    } else {
        return false;
    };
    !loopback_ip(host)
}

/// `settings_name`: only HOS_/EDEN_/AG_/DUSK_ settings are the launcher's.
pub fn settings_name(n: &str) -> bool {
    SETTINGS_PREFIXES.iter().any(|p| n.starts_with(p))
}

/// `game_env.cmd`'s usable lines: `set NAME=VALUE` and `set "NAME=VALUE"`, HOS_/EDEN_/AG_/DUSK_ names only.
/// Returns the pairs, or the refusal when a line sends a setting off this PC.
pub fn game_env(text: &str) -> Result<Vec<(String, String)>, String> {
    let mut out = Vec::new();
    for raw in text.split('\n') {
        let line = raw.trim();
        if line.len() < 4 || !line[..4].eq_ignore_ascii_case("set ") {
            continue; // (@rem, rem, :: and anything else)
        }
        let mut line = line[4..].trim().to_string();
        if line.starts_with('"') {
            let end = line.rfind('"').unwrap_or(0);
            line = line[1..end.max(1)].to_string();
        }
        let (name, value) = match line.find('=') {
            None => (line.trim().to_string(), String::new()),
            Some(eq) => (line[..eq].trim().to_string(), line[eq + 1..].to_string()),
        };
        if name.is_empty() || !settings_name(&name) {
            continue;
        }
        if name.starts_with("AG_BRIDGE_") || off_pc(&name, &value) {
            return Err(format!(
                "The stand-in's game_env.cmd sends {name} off this PC; the stand-in is for this PC only (servers off this PC: \
                 --online-package with --online-real, owner gate G-real)."
            ));
        }
        out.push((name, value));
    }
    Ok(out)
}

/// Writes `standin.json`'s age: a `game_env.cmd` written before it is from an older start and is not used.
fn written(p: &Path) -> Option<SystemTime> {
    std::fs::metadata(p).ok().and_then(|m| m.modified().ok())
}

fn read_file(p: &Path) -> Option<String> {
    let data = std::fs::read(p).ok()?;
    let data = data.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(&data);
    Some(String::from_utf8_lossy(data).into_owned())
}

fn is_file(p: &Path) -> bool {
    std::fs::metadata(p).map(|m| m.is_file()).unwrap_or(false)
}

/// Is `pid` still running? Windows: `OpenProcess(SYNCHRONIZE)` + a zero wait, as the C++. Unix: not knowable without
/// `/proc`, so None (the listener probe below is the check that still holds).
pub fn alive(pid: u32) -> Option<bool> {
    if pid == 0 {
        return Some(false);
    }
    #[cfg(windows)]
    {
        alive_windows(pid)
    }
    #[cfg(not(windows))]
    {
        None
    }
}

#[cfg(windows)]
fn alive_windows(pid: u32) -> Option<bool> {
    use std::ffi::c_void;
    #[link(name = "kernel32")]
    extern "system" {
        fn OpenProcess(access: u32, inherit: i32, pid: u32) -> *mut c_void;
        fn WaitForSingleObject(h: *mut c_void, ms: u32) -> u32;
        fn CloseHandle(h: *mut c_void) -> i32;
    }
    const SYNCHRONIZE: u32 = 0x0010_0000;
    const WAIT_TIMEOUT: u32 = 0x0000_0102;
    let h = unsafe { OpenProcess(SYNCHRONIZE, 0, pid) };
    if h.is_null() {
        return Some(false);
    }
    let on = unsafe { WaitForSingleObject(h, 0) } == WAIT_TIMEOUT;
    unsafe { CloseHandle(h) };
    Some(on)
}

/// Is something listening on 127.0.0.1:`port`? Windows: the TCP table, never dialled. Unix: a connect (a listener answers).
pub fn listening(port: u32) -> bool {
    if port == 0 || port > 65535 {
        return false;
    }
    #[cfg(windows)]
    {
        listening_windows(port as u16)
    }
    #[cfg(not(windows))]
    {
        let addr = SocketAddrV4::new(Ipv4Addr::new(127, 0, 0, 1), port as u16);
        TcpStream::connect_timeout(&addr.into(), Duration::from_millis(250)).is_ok()
    }
}

#[cfg(windows)]
fn listening_windows(port: u16) -> bool {
    use std::ffi::c_void;
    #[link(name = "iphlpapi")]
    extern "system" {
        fn GetExtendedTcpTable(
            table: *mut c_void,
            size: *mut u32,
            order: i32,
            af: u32,
            class: u32,
            reserved: u32,
        ) -> u32;
    }
    const AF_INET: u32 = 2;
    const TCP_TABLE_OWNER_PID_LISTENER: u32 = 3;
    let mut size: u32 = 0;
    unsafe {
        GetExtendedTcpTable(std::ptr::null_mut(), &mut size, 0, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    }
    let mut buf = vec![0u8; size as usize + 16384];
    let mut size = buf.len() as u32;
    let rc = unsafe {
        GetExtendedTcpTable(buf.as_mut_ptr() as *mut c_void, &mut size, 0, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0)
    };
    if rc != 0 {
        return false;
    }
    // MIB_TCPTABLE_OWNER_PID: DWORD dwNumEntries, then rows of 6 DWORDs (state, local addr, local port, remote addr,
    // remote port, pid) — 24 bytes each.
    let n = u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]) as usize;
    for i in 0..n {
        let at = 4 + i * 24;
        if at + 24 > buf.len() {
            break;
        }
        let row = &buf[at..at + 24];
        let addr = u32::from_le_bytes([row[4], row[5], row[6], row[7]]);
        let port16 = u16::from_be_bytes([row[8], row[9]]);
        let is_loop = (addr & 0xff) == 127 || addr == 0;
        if port16 == port && is_loop {
            return true;
        }
    }
    false
}

/// `plan`: reads the stand-in's folder and checks it; Err = the problem line, and the lines to log are in the Plan.
/// `env` reads the launcher's own environment (EDEN_NX2_PLUGIN decides whether the plugin path is added).
pub fn plan(dir: &Path, game: &Path, env: &dyn Fn(&str) -> Option<String>) -> Result<Plan, String> {
    let json = dir.join("standin.json");
    let envf = dir.join("game_env.cmd");
    let mut p = Plan::default();
    let text = read_file(&json).ok_or_else(|| {
        format!(
            "The stand-in servers in {} are not running (no standin.json there): start them first (python \
             scripts\\online_standin.py start --dir <that folder>).",
            dir.display()
        )
    })?;
    let j = parse_standin_json(&text).ok_or_else(|| {
        format!(
            "The stand-in's standin.json in {} names no front door port or CA.",
            dir.display()
        )
    })?;
    p.port = j.port;
    p.ca = PathBuf::from(&j.ca);
    if p.port == 0 || p.port > 65535 || j.ca.is_empty() {
        return Err(format!(
            "The stand-in's standin.json in {} names no front door port or CA.",
            dir.display()
        ));
    }
    if !is_file(&p.ca) {
        return Err(format!(
            "The stand-in's CA is missing ({}): start the stand-in again.",
            j.ca
        ));
    }
    let dead = alive(j.frontdoor_pid) == Some(false);
    if dead || !listening(p.port) {
        let why = if dead {
            "its front door has ended".to_string()
        } else {
            format!("nothing listens on 127.0.0.1:{}", p.port)
        };
        return Err(format!(
            "The stand-in servers in {} are not running ({}): start them again.",
            dir.display(),
            why
        ));
    }
    let newest = written(&json);
    let fresh_env = written(&envf).map(|t| newest.map(|n| t >= n).unwrap_or(false)).unwrap_or(false);
    if j.relay && is_file(&envf) && fresh_env {
        let e = read_file(&envf).ok_or_else(|| "The stand-in's game_env.cmd could not be read.".to_string())?;
        let vars = game_env(&e)?;
        p.vars = vars;
        p.relay = true;
        let mut plugin = env("EDEN_NX2_PLUGIN").map(|v| !v.is_empty()).unwrap_or(false);
        plugin = plugin || p.vars.iter().any(|(k, _)| k == "EDEN_NX2_PLUGIN");
        let dll = game.join("online").join("dusk_plugin.dll");
        if !plugin && is_file(&dll) {
            p.vars.push(("EDEN_NX2_PLUGIN".to_string(), dll.display().to_string()));
        } else if !plugin {
            p.lines.push(
                "stand-in: no online\\dusk_plugin.dll beside the game: it starts without the plugin (a match needs it; the \
                 sign-in and Bot Match do not)"
                    .to_string(),
            );
        }
        p.lines.push(format!(
            "stand-in: front door on 127.0.0.1:{} with the relay; the settings of game_env.cmd (its first test pass)",
            p.port
        ));
    } else {
        p.vars = vec![
            ("HOS_FORCE_ONLINE".to_string(), "1".to_string()),
            ("HOS_NPLN_CA".to_string(), j.ca.clone()),
            ("HOS_FRONTDOOR_PORT".to_string(), p.port.to_string()),
        ];
        if j.relay {
            p.lines.push(
                "stand-in: its relay runs, but game_env.cmd is missing or older than this start: sign-in only".to_string(),
            );
        }
        p.lines.push(format!(
            "stand-in: front door on 127.0.0.1:{}, sign-in only (no relay)",
            p.port
        ));
    }
    for (name, value) in &p.vars {
        if SECRET_NAMES.contains(&name.as_str()) && !value.is_empty() {
            p.secrets.push(value.clone());
        }
    }
    let names: Vec<&str> = p.vars.iter().map(|(k, _)| k.as_str()).collect();
    p.lines
        .push(format!("stand-in: the game gets {} (values not shown)", names.join(" ")));
    Ok(p)
}
