//! (afterglow) `--online-package`: launches online sessions using a tester package folder.
//!
//! The values the emulator package uses (`PLAY-BETA.cmd`, `beta_signin.ps1`, `Duskbloods.exe --start-game`) are read from
//! that folder at the start and go only into the environment of two processes: `ag_bridge` (the front door's TCP and the
//! relay's UDP from loopback ports) and the game. Nothing is written to a file, the logs name settings and sources, never
//! values. Servers off this PC need `--online-real` (owner gate G-real).
//!
//! `hmac`+`sha2` stand in for BCrypt's HMAC-SHA256, and the identity is the same three strings for the same pass: the game
//! stores nothing, the pass is the whole input.

use hmac::{Hmac, Mac};
use sha2::Sha256;

use std::path::{Path, PathBuf};

/// The environment names whose values must never appear in a log or a crash report (`HOS_CRASH_HIDE`, comma-separated).
pub const HIDDEN: &str = "EDEN_NX2_DUSK_TOKEN,EDEN_NX2_DUSK_SELF_KEY,EDEN_NX2_DUSK_CONSOLE,EDEN_NX2_DUSK_SERVER_ID,\
EDEN_NX2_DUSK_SHARE,EDEN_NX2_ONLINE_SERVER,HOS_NPLN_CA,EDEN_NX2_PLUGIN,EDEN_APPDATA_ROAMING,AG_BRIDGE_FRONTDOOR,\
AG_BRIDGE_RELAY,HOS_NPLN_CODE,HOS_NPLN_SECRET,HOS_NSA_ID,AG_PLUGIN_SWITCHES,EDEN_NX2_DUSK_PEER_RELAY";

/// What the launcher was asked for (`online::Options` there).
#[derive(Debug, Default, Clone)]
pub struct Options {
    /// The tester package folder (`PLAY-BETA.cmd`, `beta\`, `user\beta\`); empty = off.
    pub package: PathBuf,
    /// `dusk_plugin.dll` (the launcher's default: `<game>\online\dusk_plugin.dll`).
    pub plugin: PathBuf,
    /// `ag_bridge.exe` (the launcher's default: `<game>\online\ag_bridge.exe`).
    pub bridge: PathBuf,
    /// The launcher's user folder: the plugin's data.
    pub user: PathBuf,
    /// Where launcher_bridge_log.txt and launcher_signin.txt live (`<game>/logs`, else `user`).
    pub logs: Option<PathBuf>,
    /// `--online-real`: a front door / relay off this PC is allowed.
    pub real: bool,
    /// `--online-client v<n>`: one of the package's test clients; empty = the normal client.
    pub client: String,
    /// `--online-switches off`: no `nx2_switches.txt` for the game.
    pub switches: bool,
    /// (tests) instead of this user's roaming AppData folder.
    pub roaming: PathBuf,
}

impl Options {
    pub fn logs_dir(&self) -> &Path {
        self.logs.as_deref().unwrap_or(&self.user)
    }
}

/// Read from the package; values stay in memory (`online::Plan`).
#[derive(Debug, Default, Clone)]
pub struct Plan {
    pub on: bool,
    pub ca: PathBuf,
    pub plugin: PathBuf,
    pub bridge: PathBuf,
    pub appdata: PathBuf,
    pub bridge_log: PathBuf,
    /// `AG_PLUGIN_SWITCHES`: the client's `nx2_switches.txt` files, ';'-joined (empty = none).
    pub switches: String,
    pub fd_host: String,
    pub relay_host: String,
    pub room: String,
    pub pass: String,
    pub name: String,
    pub console: String,
    pub server_id: String,
    pub loopback: String,
    pub npln_code: String,
    pub npln_secret: String,
    pub nsa_id: String,
    pub fd_port: u16,
    pub relay_port: u16,
    pub noself: bool,
    /// Voice chat and ranked play, as the package's `beta\launch_env.txt` has them.
    pub features: Vec<(String, String)>,
    pub off_pc: bool,
    /// The lines to log (names and sources only, never a value).
    pub lines: Vec<String>,
    /// Why the package cannot be used; empty when it can.
    pub problem: String,
}

/// The three values this port signs in with, all derived from the pass.
#[derive(Debug, PartialEq, Eq, Clone)]
pub struct Identity {
    /// 12 digits (`HOS_NPLN_CODE`).
    pub code: String,
    /// 32 hex (`HOS_NPLN_SECRET`).
    pub secret: String,
    /// 16 hex, starting `01` (`HOS_NSA_ID`).
    pub nsa_id: String,
}

/// `identity`: a 12-digit friend code, a 32-hex secret and a 16-hex account id, each HMAC-SHA256(pass, label). Stable for
/// a pass, different between passes; nothing is stored.
pub fn identity(pass: &str) -> Option<Identity> {
    if pass.is_empty() {
        return None;
    }
    let a = hmac256(pass.as_bytes(), b"afterglow-npln-code-v1");
    let b = hmac256(pass.as_bytes(), b"afterglow-npln-secret-v1");
    let c = hmac256(pass.as_bytes(), b"afterglow-nsa-id-v1");
    let mut n: u64 = 0;
    for by in &a[..8] {
        n = n << 8 | *by as u64;
    }
    Some(Identity {
        code: format!("{:012}", 100_000_000_000u64 + n % 900_000_000_000),
        secret: hex::encode(&b[..16]),
        nsa_id: format!("01{}", hex::encode(&c[..7])),
    })
}

fn hmac256(key: &[u8], label: &[u8]) -> [u8; 32] {
    let mut mac = <Hmac<Sha256> as Mac>::new_from_slice(key).expect("HMAC takes any key length");
    mac.update(label);
    let out = mac.finalize().into_bytes();
    let mut r = [0u8; 32];
    r.copy_from_slice(&out);
    r
}

/// `words`: split on spaces and tabs only (a name may hold one).
pub fn words(s: &str) -> Vec<&str> {
    s.split([' ', '\t']).filter(|w| !w.is_empty()).collect()
}

/// `ipv4`: dotted, four parts, each <= 255.
pub fn ipv4(s: &str) -> bool {
    if s.is_empty() || !s.chars().all(|c| c.is_ascii_digit() || c == '.') {
        return false;
    }
    let parts: Vec<&str> = s.split('.').collect();
    parts.len() == 4 && parts.iter().all(|p| !p.is_empty() && p.len() <= 3 && p.parse::<u16>().map(|v| v < 256).unwrap_or(false))
}

/// `on_pc`: a 127.x address.
pub fn on_pc(s: &str) -> bool {
    ipv4(s) && s.starts_with("127.")
}

/// `port_num`: 1..=65535 from digits only.
pub fn port_num(s: &str) -> Option<u16> {
    if s.is_empty() || s.len() > 5 || !s.chars().all(|c| c.is_ascii_digit()) {
        return None;
    }
    match s.parse::<u32>() {
        Ok(p) if p > 0 && p < 65536 => Some(p as u16),
        _ => None,
    }
}

/// `plain`: printable ASCII, no quotes, no control characters, no spaces when `spaces` is false.
pub fn plain(s: &str, max: usize, spaces: bool) -> bool {
    if s.is_empty() || s.len() > max {
        return false;
    }
    s.bytes().all(|c| c >= 0x20 && c <= 0x7e && c != b'"' && (spaces || c != b' '))
}

/// `name_ok`: a player name, any UTF-8 text without control characters or quotes.
pub fn name_ok(s: &str) -> bool {
    if s.is_empty() || s.len() > 128 {
        return false;
    }
    s.bytes().all(|c| c >= 0x20 && c != b'"' && c != 0x7f)
}

/// `hex32`: exactly 32 lowercase hex digits.
pub fn hex32(s: &str) -> bool {
    s.len() == 32 && s.bytes().all(|c| c.is_ascii_digit() || (b'a'..=b'f').contains(&c))
}

/// `room_ok`: 1..=32 of `[A-Za-z0-9_.-]`.
pub fn room_ok(s: &str) -> bool {
    !s.is_empty()
        && s.len() <= 32
        && s.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_' || c == b'.' || c == b'-')
}

/// `client_name`: `v<digits>` (`PLAY-BETA.cmd :addclient`'s `findstr /r /i /x "v[0-9][0-9]*"`).
pub fn client_name(s: &str) -> bool {
    s.len() >= 2 && s.len() <= 16 && (s.starts_with('v') || s.starts_with('V')) && s[1..].bytes().all(|c| c.is_ascii_digit())
}

/// `line_of`: the first line of a small text file, BOM dropped, CR dropped, trimmed of blanks.
pub fn line_of(p: &Path) -> Option<String> {
    let data = std::fs::read(p).ok()?;
    let data = data.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(&data);
    let end = data.iter().position(|&b| b == b'\n').unwrap_or(data.len());
    let mut s = String::from_utf8_lossy(&data[..end]).into_owned();
    if s.ends_with('\r') {
        s.pop();
    }
    Some(s.trim_matches([' ', '\t', '\r']).to_string())
}

/// `lines_in`: every line of a small text file (UTF-8 with or without BOM), without its line end.
pub fn lines_in(p: &Path) -> Vec<String> {
    let data = match std::fs::read(p) {
        Ok(d) => d,
        Err(_) => return Vec::new(),
    };
    let data = data.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(&data);
    let text = String::from_utf8_lossy(data);
    let mut out: Vec<String> = text.split('\n').map(|l| l.strip_suffix('\r').unwrap_or(l).to_string()).collect();
    if out.last().map(|l| l.is_empty()).unwrap_or(false) && text.ends_with('\n') {
        out.pop();
    }
    out
}

/// `offered_clients`: the test clients `PLAY-BETA.cmd` offers, in `user\beta\channels.txt`'s order: a line's first word, a
/// name `v<digits>`, not offered before, at most 8, and `<package>\<name>\eglantine-netpatch.exe` there.
pub fn offered_clients(package: &Path) -> Vec<String> {
    let mut got: Vec<String> = Vec::new();
    for l in lines_in(&package.join("user").join("beta").join("channels.txt")) {
        let w = words(&l);
        if w.is_empty() || w[0].starts_with(';') || !client_name(w[0]) {
            continue; // (for /f skips ';' lines)
        }
        if got.iter().any(|g| g.eq_ignore_ascii_case(w[0])) || got.len() >= 8 {
            continue;
        }
        if package.join(w[0]).join("eglantine-netpatch.exe").is_file() {
            got.push(w[0].to_string());
        }
    }
    got
}

/// `channel_owns`: a file the channel brings itself is listed in `<client>\channel_files.txt` (trimmed, '\' = '/', any case).
pub fn channel_owns(dir: &Path, name: &str) -> bool {
    for l in lines_in(&dir.join("channel_files.txt")) {
        let l = l.trim_matches([' ', '\t', '\u{b}', '\u{c}']).replace('\\', "/");
        if !l.is_empty() && l.eq_ignore_ascii_case(name) {
            return true;
        }
    }
    false
}

/// The `nx2_switches.txt` files the client's emulator reads at its start (a later file wins). Logs names and sources,
/// never a value or a path.
fn switches(o: &Options, p: &mut Plan, lines: &mut Vec<String>, env: &dyn Fn(&str) -> Option<String>) -> Result<(), String> {
    let mut client = String::new();
    if !o.client.is_empty() {
        let want = &o.client;
        for c in offered_clients(&o.package) {
            if c.eq_ignore_ascii_case(want) {
                client = c;
            }
        }
        if client.is_empty() {
            return Err(format!(
                "test client {} is not one this package offers: PLAY-BETA.cmd offers the names in user\\beta\\channels.txt \
                 whose folder holds eglantine-netpatch.exe (start PLAY-BETA.cmd once: its sign-in writes the list, its update \
                 brings the folder).",
                if client_name(want) { want.clone() } else { "(not a v<number> name)".to_string() }
            ));
        }
        lines.push(format!("online package: client {client} (a test client of the package: user\\beta\\channels.txt)"));
    } else {
        lines.push("online package: the normal client".to_string());
    }
    if env("AG_PLUGIN_SWITCHES").map(|v| !v.is_empty()).unwrap_or(false) {
        lines.push("online package: switches: AG_PLUGIN_SWITCHES from the launcher's settings (kept: they win)".to_string());
        return Ok(());
    }
    if !o.switches {
        lines.push("online package: switches: none (--online-switches off)".to_string());
        return Ok(());
    }
    let mut files: Vec<(PathBuf, String)> = Vec::new();
    let root = o.package.join("nx2_switches.txt");
    if client.is_empty() {
        if root.is_file() {
            files.push((root, "nx2_switches.txt (the package's)".to_string()));
        }
    } else {
        let dir = o.package.join(&client);
        let own = dir.join("nx2_switches.txt");
        let owns = channel_owns(&dir, "nx2_switches.txt");
        if owns || !root.is_file() {
            if own.is_file() {
                files.push((
                    own,
                    format!(
                        "{client}\\nx2_switches.txt ({})",
                        if owns { "the channel's own" } else { "the package has none" }
                    ),
                ));
            }
        } else {
            files.push((
                root,
                format!("nx2_switches.txt (the package's: client_prepare.ps1 links it into {client})"),
            ));
        }
    }
    if !o.roaming.is_empty() {
        let roam = o.roaming.join("lichii").join("nx2_switches.txt");
        if roam.is_file() {
            files.push((roam, "%APPDATA%\\lichii\\nx2_switches.txt (this user's, read after it)".to_string()));
        }
    }
    let mut names: Vec<String> = Vec::new();
    for (path, logged) in files {
        let s = path.display().to_string();
        if s.contains(';') || s.len() >= 1024 {
            lines.push(format!(
                "online package: switches: {logged} left out (its path holds a ';' or is too long)"
            ));
            continue;
        }
        if !p.switches.is_empty() {
            p.switches.push(';');
        }
        p.switches.push_str(&s);
        names.push(logged);
    }
    lines.push(format!(
        "online package: switches (AG_PLUGIN_SWITCHES: the game applies their EDEN_NX2_* lines before the plugin loads; the \
         launcher's own settings win; the game logs names, never values): {}",
        if names.is_empty() {
            "none (no nx2_switches.txt)".to_string()
        } else {
            names.join(", then ")
        }
    ));
    if !p.switches.is_empty() {
        lines.push(
            if env("EDEN_NX2_DUSK_VOICE").map(|v| v.is_empty()).unwrap_or(true) {
                "online package: EDEN_NX2_DUSK_VOICE=0 for the game, whatever the files say (the port's voice is untested: no \
                 microphone; launcher_env.txt EDEN_NX2_DUSK_VOICE=1 turns it on)"
                    .to_string()
            } else {
                "online package: EDEN_NX2_DUSK_VOICE from the launcher's settings (kept)".to_string()
            },
        );
    }
    Ok(())
}

/// `plan`: reads the package and checks it. `on` says whether it can be used; `lines` is what to log (names and sources
/// only), `problem` why it cannot be used. `env` is the launcher's own environment.
pub fn plan(o: &Options, env: &dyn Fn(&str) -> Option<String>) -> Plan {
    let beta = o.package.join("beta");
    let ub = o.package.join("user").join("beta");
    let mut lines: Vec<String> = Vec::new();
    lines.push(format!(
        "online package: {} (values are read at the start and never shown)",
        o.package.display()
    ));
    let mut p = Plan { lines: Vec::new(), ..Default::default() };
    // `fail` (there): the reason in `problem`, the lines so far kept, and no secret kept in the plan - the package's pass,
    // the console ticket and this port's identity are dropped; the rest (off_pc, the addresses, the ports) stays, as there.
    macro_rules! fail {
        ($why:expr) => {{
            p.pass.clear();
            p.console.clear();
            p.npln_secret.clear();
            p.lines = lines;
            p.problem = format!("Online: {}", $why);
            p.on = false;
            return p;
        }};
    }
    if !ub.is_dir() {
        fail!(format!(
            "{} is missing: start PLAY-BETA.cmd in that package once (it signs in there).",
            ub.display()
        ));
    }
    p.ca = beta.join("ca.der");
    match std::fs::read(&p.ca) {
        Ok(t) if t.len() >= 100 && t.len() < 65536 && t[0] == 0x30 => {}
        _ => fail!("the package's beta\\ca.der is missing or not a certificate.".to_string()),
    }
    p.pass = match line_of(&ub.join("pass.txt")) {
        Some(s) if plain(&s, 256, false) => s,
        _ => fail!("no pass in the package's user\\beta\\pass.txt: start PLAY-BETA.cmd once (it signs in).".to_string()),
    };
    p.name = match line_of(&ub.join("name.txt")) {
        Some(s) if name_ok(&s) => s,
        _ => fail!("no player name in the package's user\\beta\\name.txt: start PLAY-BETA.cmd once (it signs in).".to_string()),
    };
    // the front door: the address the last good sign-in reached (frontdoor.txt), else this copy's own server.txt
    let mut fd_src = "frontdoor.txt";
    let mut w: Vec<String> = line_of(&ub.join("frontdoor.txt"))
        .map(|t| words(&t).iter().map(|s| s.to_string()).collect())
        .unwrap_or_default();
    if w.is_empty() || !ipv4(&w[0]) {
        fd_src = "server.txt";
        w = line_of(&ub.join("server.txt"))
            .map(|t| words(&t).iter().map(|s| s.to_string()).collect())
            .unwrap_or_default();
    }
    if w.is_empty() || !ipv4(&w[0]) {
        fail!("no front door address in the package's user\\beta\\frontdoor.txt: start PLAY-BETA.cmd once (a good sign-in writes it).".to_string());
    }
    p.fd_host = w[0].clone();
    p.fd_port = w.get(1).and_then(|s| port_num(s)).unwrap_or(18443);
    // the Host channel: beta\host_share.txt "<port> <room>" (PLAY-BETA.cmd's defaults), the relay picked at sign-in
    p.relay_host = p.fd_host.clone();
    p.relay_port = 27030;
    p.room = "lab".to_string();
    let mut room_src = "PLAY-BETA.cmd's default";
    let mut relay_src = "the front door's address";
    let mut id_src = "none";
    if let Some(t) = line_of(&beta.join("host_share.txt")) {
        let ws = words(&t);
        if let Some(port) = ws.first().and_then(|s| port_num(s)) {
            p.relay_port = port;
            room_src = "beta\\host_share.txt";
            if let Some(room) = ws.get(1) {
                p.room = room.to_string();
            }
        }
    }
    if !room_ok(&p.room) {
        fail!("the package's beta\\host_share.txt names no usable room.".to_string());
    }
    if let Some(t) = line_of(&beta.join("server_id.txt")) {
        if !t.is_empty() {
            if plain(&t, 128, false) {
                p.server_id = t;
                id_src = "beta\\server_id.txt";
            } else {
                lines.push("online package: beta\\server_id.txt is not a server id: left out".to_string());
            }
        }
    }
    if let Some(t) = line_of(&ub.join("relay.txt")) {
        let ws = words(&t);
        if ws.len() >= 2 && ipv4(ws[0]) && port_num(ws[1]).is_some() {
            p.relay_host = ws[0].to_string();
            p.relay_port = port_num(ws[1]).unwrap();
            relay_src = "user\\beta\\relay.txt";
            if ws.len() > 2 && plain(ws[2], 128, false) {
                p.server_id = ws[2].to_string();
                id_src = "user\\beta\\relay.txt";
            }
        }
    }
    if let Some(t) = line_of(&ub.join("console.txt")) {
        if !t.is_empty() {
            if hex32(&t) {
                p.console = t;
            } else {
                lines.push("online package: user\\beta\\console.txt is not a console ticket: left out".to_string());
            }
        }
    }
    p.features = lines_in(&beta.join("launch_env.txt"))
        .iter()
        .filter_map(|l| l.trim().split_once('='))
        .filter(|(k, v)| FEATURES.contains(k) && matches!(*v, "0" | "1"))
        .map(|(k, v)| (k.to_string(), v.to_string()))
        .collect();
    p.noself = line_of(&beta.join("peer_noself.txt")).map(|t| t == "1").unwrap_or(false);
    // this port's NPLN identity: from the pass, unless the launcher's settings name one (HOS_NPLN_CODE: a test)
    let mut ident_src = "from the launcher's settings (HOS_NPLN_CODE)";
    if env("HOS_NPLN_CODE").map(|v| v.is_empty()).unwrap_or(true) {
        match identity(&p.pass) {
            None => fail!("this PC could not make the port's sign-in id.".to_string()),
            Some(id) => {
                p.npln_code = id.code;
                p.npln_secret = id.secret;
                p.nsa_id = id.nsa_id;
            }
        }
        if env("HOS_NPLN_SECRET").map(|v| !v.is_empty()).unwrap_or(false) {
            p.npln_secret.clear(); // (a set name stays as the settings have it)
        }
        if env("HOS_NSA_ID").map(|v| !v.is_empty()).unwrap_or(false) {
            p.nsa_id.clear();
        }
        ident_src = "this port's own (from the pass)";
    }
    // the game's loopback address: HOS_LOOPBACK_IP (a second game on this PC), else 127.0.0.1
    p.loopback = "127.0.0.1".to_string();
    if let Some(lb) = env("HOS_LOOPBACK_IP") {
        if on_pc(&lb) && lb != "127.0.0.0" && lb != "127.255.255.255" {
            p.loopback = lb;
        }
    }
    p.plugin = o.plugin.clone();
    p.bridge = o.bridge.clone();
    if !p.plugin.is_file() {
        fail!(format!("no dusk_plugin.dll at {} (--online-plugin).", o.plugin.display()));
    }
    if !p.bridge.is_file() {
        fail!(format!("no ag_bridge.exe at {} (--online-bridge).", o.bridge.display()));
    }
    p.appdata = o.user.join("online_plugin");
    p.bridge_log = o.logs_dir().join("launcher_bridge_log.txt");
    p.off_pc = !on_pc(&p.fd_host) || !on_pc(&p.relay_host);
    lines.push(format!(
        "online package: front door from user\\beta\\{}, relay from {}, room from {}, server id from {}, console ticket {}, CA beta\\ca.der, NPLN identity: {}",
        fd_src,
        relay_src,
        room_src,
        id_src,
        if p.console.is_empty() { "none".to_string() } else { "from user\\beta\\console.txt".to_string() },
        ident_src
    ));
    lines.push(format!(
        "online package: servers {}",
        if p.off_pc {
            format!("off this PC{}", if o.real { " (--online-real)" } else { "" })
        } else {
            "on this PC (127.x: a test)".to_string()
        }
    ));
    if p.off_pc && !o.real {
        fail!("the package's servers are not on this PC. Playing the PC port against servers that are not on this PC is not open yet (owner gate G-real); --online-real allows it.".to_string());
    }
    if let Err(why) = switches(o, &mut p, &mut lines, env) {
        fail!(why);
    }
    let names = game_var_names(&p).join(" ");
    lines.push(format!(
        "online: ag_bridge carries the front door (TCP) and the relay (UDP) from loopback ports; the game stays on {}{} and gets {} at the start (values not shown)",
        p.loopback,
        if p.loopback != "127.0.0.1" { " (AG_PLUGIN_NET=1)" } else { "" },
        names
    ));
    p.on = true;
    p.lines = lines;
    p
}

/// The name of every setting the game gets (`game_vars` there), in its order, without a value.
pub fn game_var_names(p: &Plan) -> Vec<&'static str> {
    let mut v = vec![
        "HOS_FORCE_ONLINE",
        "HOS_NPLN_CA",
        "HOS_FRONTDOOR_PORT",
        "EDEN_NX2_ONLINE_SERVER",
        "EDEN_NX2_PLUGIN",
        "EDEN_NX2_DUSK_SHARE",
        "EDEN_NX2_DUSK_TOKEN",
        "EDEN_NX2_DUSK_SELF_KEY",
    ];
    if !p.server_id.is_empty() {
        v.push("EDEN_NX2_DUSK_SERVER_ID");
    }
    if !p.console.is_empty() {
        v.push("EDEN_NX2_DUSK_CONSOLE");
    }
    v.push("EDEN_NX2_DUSK_PEER_RELAY");
    if p.noself {
        v.push("EDEN_NX2_DUSK_PEER_NOSELF");
    }
    if !p.npln_code.is_empty() {
        v.push("HOS_NPLN_CODE");
    }
    if !p.npln_secret.is_empty() {
        v.push("HOS_NPLN_SECRET");
    }
    if !p.nsa_id.is_empty() {
        v.push("HOS_NSA_ID");
    }
    v.push("EDEN_NX2_BIND_IP");
    if p.loopback != "127.0.0.1" {
        v.push("AG_PLUGIN_NET");
    }
    v.push("EDEN_APPDATA_ROAMING");
    if !p.switches.is_empty() {
        v.push("AG_PLUGIN_SWITCHES");
        v.push("EDEN_NX2_DUSK_VOICE");
    }
    v.push("HOS_CRASH_HIDE");
    v
}

/// `secrets`: what a tester package holds that a log must not show: the words of its pass, name, console ticket, front
/// door, server, relay, server id and room files (not the ports), and this port's NPLN identity.
pub fn secrets(package: &Path) -> Vec<String> {
    let beta = package.join("beta");
    let ub = package.join("user").join("beta");
    let mut v: Vec<String> = Vec::new();
    let mut add = |file: PathBuf| {
        // (a port is no secret: hiding "27030" would hide it in any number)
        if let Some(t) = line_of(&file) {
            for w in words(&t) {
                if !(w.len() <= 5 && w.bytes().all(|c| c.is_ascii_digit())) {
                    v.push(w.to_string());
                }
            }
        }
    };
    for f in ["pass.txt", "name.txt", "console.txt", "frontdoor.txt", "server.txt", "relay.txt"] {
        add(ub.join(f));
    }
    for f in ["server_id.txt", "host_share.txt"] {
        add(beta.join(f));
    }
    if let Some(pass) = line_of(&ub.join("pass.txt")) {
        if !pass.is_empty() {
            if let Some(id) = identity(&pass) {
                v.push(id.code);
                v.push(id.secret);
                v.push(id.nsa_id);
            }
        }
    }
    v
}

// ---------------------------------------------------------------- the sign-in and the start ---------------------------------

/// `console_flags()`: `AG_LAUNCHER_NO_CONSOLE=1` starts sign-in and game processes without a console window;
/// the sign-in's lines then go to `<user>\launcher_signin.txt`.
pub const CREATE_NEW_CONSOLE: u32 = 0x0000_0010;
pub const CREATE_NO_WINDOW: u32 = 0x0800_0000;

/// `console_flags()`: `(the creation flags, whether sign-in runs without a console window)`.
pub fn console_flags(env: &dyn Fn(&str) -> Option<String>) -> (u32, bool) {
    let quiet = env("AG_LAUNCHER_NO_CONSOLE").map(|v| v == "1").unwrap_or(false);
    (if quiet { CREATE_NO_WINDOW } else { CREATE_NEW_CONSOLE }, quiet)
}

/// `game_console_flags()`: creation flags for the game process. Uses `CREATE_NO_WINDOW` when
/// `hide_console` is true (interactive GUI / direct-start launches) or `AG_LAUNCHER_NO_CONSOLE=1` is set.
pub fn game_console_flags(env: &dyn Fn(&str) -> Option<String>, hide_console: bool) -> (u32, bool) {
    let quiet = hide_console || env("AG_LAUNCHER_NO_CONSOLE").map(|v| v == "1").unwrap_or(false);
    (if quiet { CREATE_NO_WINDOW } else { CREATE_NEW_CONSOLE }, quiet)
}

/// `GetSystemDirectoryW() + "\\WindowsPowerShell\\v1.0\\powershell.exe"`: the Windows PowerShell the sign-in runs with. On
/// Windows it comes from `%SystemRoot%`; elsewhere the customary path, so the sign-in's command line can be built and
/// checked where the process cannot run (`checkin` there is an unsupported-error stub).
pub fn powershell() -> PathBuf {
    let sys = system_dir();
    sys.join("WindowsPowerShell").join("v1.0").join("powershell.exe")
}

#[cfg(windows)]
fn system_dir() -> PathBuf {
    crate::sys::windows_system_dir()
}

#[cfg(not(windows))]
fn system_dir() -> PathBuf {
    // the Windows test path is built off a host without Win32: `%SystemRoot%/System32`, else the customary place
    std::env::var_os("SystemRoot")
        .map(PathBuf::from)
        .map(|p| p.join("System32"))
        .unwrap_or_else(|| PathBuf::from("C:\\Windows\\System32"))
}

/// What the package's sign-in would be run as (`checkin` there): the program, its arguments, its working folder, the
/// creation flags and - in the launcher's no-console mode - the file its lines go to.
#[derive(Debug, Default, Clone)]
pub struct Signin {
    /// No `beta\beta_signin.ps1` in the package: nothing to run.
    pub skip: bool,
    /// The lines to log (names and sources only).
    pub lines: Vec<String>,
    pub program: PathBuf,
    pub args: Vec<String>,
    /// The working folder (`CreateProcessW`'s `lpCurrentDirectory`): the package.
    pub package: PathBuf,
    pub quiet: bool,
    pub flags: u32,
    /// `<user>\launcher_signin.txt`: where the no-console sign-in's lines go.
    pub out_file: PathBuf,
}

impl Signin {
    /// The command line as one string, as `checkin` builds it: the program, the script and the two values quoted, the
    /// switches bare (`"<program>" -NoProfile -ExecutionPolicy Bypass -File "<script>" -Server "<server>" -Folder ...`).
    pub fn cmdline(&self) -> String {
        const BARE: [&str; 6] = ["-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "-Server", "-Folder"];
        let mut s = crate::convert::quote(&self.program.display().to_string());
        for a in &self.args {
            s.push(' ');
            if BARE.contains(&a.as_str()) {
                s.push_str(a);
            } else {
                s.push_str(&crate::convert::quote(a));
            }
        }
        s
    }

    /// The line logged when the sign-in runs without a window: where its lines go.
    pub fn quiet_line(&self) -> String {
        format!(
            "online package: the sign-in has no window (AG_LAUNCHER_NO_CONSOLE): its lines go to {}",
            self.out_file.display()
        )
    }
}

/// The first `set "SERVER=<address>"` in `PLAY-BETA.cmd[-.new]`: the value, or empty. Bytes, as the C++ reads it.
fn play_beta_server(text: &[u8]) -> String {
    for ln in text.split(|&b| b == b'\n') {
        let mut i = 0;
        while i < ln.len() && (ln[i] == b' ' || ln[i] == b'\t') {
            i += 1;
        }
        let ln = &ln[i..];
        if ln.len() < 12 {
            continue;
        }
        if !ln[..12].eq_ignore_ascii_case(b"set \"server=") {
            continue;
        }
        if let Some(q) = ln[12..].iter().position(|&b| b == b'"') {
            return String::from_utf8_lossy(&ln[12..12 + q]).into_owned();
        }
    }
    String::new()
}

/// `checkin`'s reading of the package, its G-real checks and the command line it would run (the portable half; the
/// process is `spawn_signin`). `Ok` with `skip` = no `beta\beta_signin.ps1`; `Err` = the problem line, nothing run.
pub fn signin_plan(o: &Options, env: &dyn Fn(&str) -> Option<String>) -> Result<Signin, String> {
    let mut s = Signin {
        program: powershell(),
        package: o.package.clone(),
        out_file: o.logs_dir().join("launcher_signin.txt"),
        ..Default::default()
    };
    let script = o.package.join("beta").join("beta_signin.ps1");
    if !script.is_file() {
        s.skip = true;
        s.lines.push("online package: no beta\\beta_signin.ps1 in it: the files of its last sign-in are used".to_string());
        return Ok(s);
    }
    // the server: user\beta\server.txt first, else PLAY-BETA.cmd.new's own `set "SERVER=..."` (an update waiting to be
    // swapped in), then PLAY-BETA.cmd's (this launcher only reads them: a moved server is followed as PLAY-BETA would)
    let mut server = line_of(&o.package.join("user").join("beta").join("server.txt")).unwrap_or_default();
    let mut src = "user\\beta\\server.txt";
    if server.is_empty() {
        for name in ["PLAY-BETA.cmd.new", "PLAY-BETA.cmd"] {
            let p = o.package.join(name);
            let Ok(t) = std::fs::read(&p) else { continue };
            server = play_beta_server(&t);
            src = name;
            if !server.is_empty() {
                break;
            }
        }
    }
    if server.is_empty() || server == "__SERVER__" || !plain(&server, 255, false) {
        return Err("Online: the package names no server (user\\beta\\server.txt, PLAY-BETA.cmd).".to_string());
    }
    if !on_pc(&server) && !o.real {
        return Err("Online: the package's servers are not on this PC. Playing the PC port against servers that are not \
                    on this PC is not open yet (owner gate G-real); --online-real allows it."
            .to_string());
    }
    // beta\relays.txt: front doors the sign-in tries before -Server. One off this PC (or a line that is no 127.x address)
    // would be dialled, so it needs o.real too ('#' = a comment)
    if let Ok(t) = std::fs::read(o.package.join("beta").join("relays.txt")) {
        let mut off = false;
        for ln in String::from_utf8_lossy(&t).replace('\r', " ").split('\n') {
            let w = words(ln);
            if !w.is_empty() && !w[0].starts_with('#') && !on_pc(w[0]) {
                off = true;
            }
        }
        if off && !o.real {
            return Err("Online: the package's sign-in would try front doors that are not on this PC (beta\\relays.txt). \
                        Playing the PC port against servers that are not on this PC is not open yet (owner gate G-real); --online-real allows \
                        it."
                .to_string());
        }
    }
    let (flags, quiet) = console_flags(env);
    s.flags = flags;
    s.quiet = quiet;
    s.lines.push(format!(
        "online package: its sign-in first (beta\\beta_signin.ps1, as PLAY-BETA.cmd runs it; server from {src})"
    ));
    s.args = vec![
        "-NoProfile".to_string(),
        "-ExecutionPolicy".to_string(),
        "Bypass".to_string(),
        "-File".to_string(),
        script.display().to_string(),
        "-Server".to_string(),
        server,
        "-Folder".to_string(),
        format!("{}\\.", o.package.display()),
    ];
    Ok(s)
}

/// `checkin`: the package's own sign-in, as `PLAY-BETA.cmd` runs it before every start, waited for; then `plan` must be
/// called again (it rewrites `user\beta\{frontdoor,console,relay}.txt`). Without `beta\beta_signin.ps1` (the port's own
/// `<game>/online`) the launcher does it itself (duskbluds.rs). `Ok(lines)`, or the lines so far and the problem.
pub fn checkin(o: &Options, env: &dyn Fn(&str) -> Option<String>) -> (Vec<String>, Option<String>) {
    let s = match signin_plan(o, env) {
        Ok(s) => s,
        Err(p) => return (Vec::new(), Some(p)),
    };
    if s.skip {
        let signed_in = line_of(&o.package.join("user").join("beta").join("pass.txt")).is_some_and(|p| !p.is_empty());
        let own = o.plugin.parent() == Some(o.package.as_path());
        if own && !signed_in {
            return (s.lines, Some("Online: sign in first (Settings, Online), or turn Play online off there.".to_string()));
        }
        if !signed_in || !own {
            return (s.lines, None);
        }
        let mut lines = Vec::new();
        // (our own folder is kept at the newest release; when that fails, the server says whether what is here may play)
        if own {
            match crate::duskbluds::update(&o.package) {
                Ok((version, changed)) => {
                    lines.push(format!("multiplayer: version {version}{}", if changed { " installed" } else { ", the newest" }))
                }
                Err(e) => lines.push(e),
            }
        }
        return match crate::duskbluds::check_in(&o.package, o.real, &mut lines) {
            Ok(ci) => {
                lines.push(format!("online: signed in as {} ({}h)", ci.name, ci.hours));
                (lines, None)
            }
            Err(e) => (lines, Some(format!("Online: {e}"))),
        };
    }
    spawn_signin(&s)
}

/// The unsupported arm: Windows PowerShell and `CreateProcessW` are what the sign-in needs.
#[cfg(unix)]
fn spawn_signin(s: &Signin) -> (Vec<String>, Option<String>) {
    let mut lines = s.lines.clone();
    if s.quiet {
        lines.push(s.quiet_line());
    }
    (lines, Some("Online: the package's sign-in runs on Windows only (Windows PowerShell).".to_string()))
}

/// `CreateProcessW`: `CREATE_NEW_CONSOLE`, so the tester answers its questions in a window of its own; with
/// `AG_LAUNCHER_NO_CONSOLE`: `CREATE_NO_WINDOW`, its lines into `<user>\launcher_signin.txt` and nothing else inherited
/// but NUL (`STARTF_USESTDHANDLES` + a handle list; `Command` with both stdio set builds the same list).
#[cfg(windows)]
fn spawn_signin(s: &Signin) -> (Vec<String>, Option<String>) {
    use std::os::windows::process::CommandExt;
    use std::process::Stdio;
    let mut c = std::process::Command::new(&s.program);
    c.args(&s.args).current_dir(&s.package).creation_flags(s.flags);
    let mut lines = s.lines.clone();
    if s.quiet {
        if let Some(dir) = s.out_file.parent() {
            let _ = std::fs::create_dir_all(dir);
        }
        let out = match std::fs::File::create(&s.out_file) {
            Ok(f) => f,
            Err(e) => {
                return (
                    lines,
                    Some(format!(
                        "Online: no file for the sign-in's lines ({}, Windows error {}).",
                        s.out_file.display(),
                        e.raw_os_error().unwrap_or(0)
                    )),
                )
            }
        };
        let err = out.try_clone();
        c.stdin(Stdio::null()).stdout(Stdio::from(out));
        match err {
            Ok(f) => c.stderr(Stdio::from(f)),
            Err(_) => c.stderr(Stdio::null()),
        };
        lines.push(s.quiet_line());
    }
    let mut child = match c.spawn() {
        Ok(c) => c,
        Err(e) => {
            return (
                lines,
                Some(format!(
                    "Online: the package's sign-in could not be started (Windows error {}).",
                    e.raw_os_error().unwrap_or(0)
                )),
            )
        }
    };
    let code = child.wait().ok().and_then(|st| st.code()).unwrap_or(1);
    if code != 0 {
        return (
            lines,
            Some(format!(
                "Online: the package's sign-in did not go through (exit {code}{}). Nothing was started.",
                if s.quiet { "; launcher_signin.txt says why" } else { "; its window said why" }
            )),
        );
    }
    lines.push("online package: signed in".to_string());
    (lines, None)
}

/// The launcher's own program is the bridge when `<game>/online` has none.
pub const BRIDGE_FLAG: &str = "--ag-bridge";

/// `ag_bridge`'s command line: its own loopback ports, its output on stdout, the addresses hidden, its own log.
pub fn bridge_args(log: &Path) -> Vec<String> {
    vec![
        "--listen".to_string(),
        "127.0.0.1:0".to_string(),
        "--relay-listen".to_string(),
        "127.0.0.1:0".to_string(),
        "--stdio".to_string(),
        "--hide-address".to_string(),
        "--log".to_string(),
        log.display().to_string(),
    ]
}

/// The bridge's command line as one string (`"<bridge>" --listen 127.0.0.1:0 ... --log "<log>"`), as the C++ builds it.
pub fn bridge_cmdline(bridge: &Path, log: &Path) -> String {
    format!(
        "{} --listen 127.0.0.1:0 --relay-listen 127.0.0.1:0 --stdio --hide-address --log {}",
        crate::convert::quote(&bridge.display().to_string()),
        crate::convert::quote(&log.display().to_string())
    )
}

/// The bridge's own environment: where to dial, and nothing of the game's secrets (`BRIDGE_DROP` from the launcher's).
pub fn bridge_vars(p: &Plan) -> Vec<(String, String)> {
    vec![
        ("AG_BRIDGE_FRONTDOOR".to_string(), format!("{}:{}", p.fd_host, p.fd_port)),
        ("AG_BRIDGE_RELAY".to_string(), format!("{}:{}", p.relay_host, p.relay_port)),
    ]
}

/// What the bridge must not inherit (its own environment has the two addresses instead).
pub const BRIDGE_DROP: [&str; 4] =
    ["EDEN_NX2_DUSK_TOKEN", "EDEN_NX2_DUSK_CONSOLE", "HOS_NPLN_SECRET", "AG_LAUNCHER_NO_CONSOLE"];

/// The settings of a package's `launch_env.txt` the port takes over; the rest is for the emulator's own logs.
const FEATURES: [&str; 2] = ["EDEN_NX2_DUSK_VOICE", "EDEN_NX2_DUSK_RANKED"];

/// What the game must not inherit (`GAME_DROP` there): the bridge's addresses and this launcher's own switches.
pub const GAME_DROP: [&str; 8] = [
    "AG_BRIDGE_FRONTDOOR",
    "AG_BRIDGE_RELAY",
    "AG_PLUGIN_REAL_NET",
    "AG_PLUGIN_NET",
    "EDEN_NX2_DUSK_SERVER_ID",
    "EDEN_NX2_DUSK_CONSOLE",
    "EDEN_NX2_DUSK_PEER_NOSELF",
    "AG_LAUNCHER_NO_CONSOLE",
];

/// `game_vars`: every setting the game gets, in its order (values; only the game sees them). `tcp`/`udp` are the bridge's
/// ports: the game's 443 is forced onto `tcp`, and its share is `udp`.
pub fn game_env(p: &Plan, tcp: u16, udp: u16, env: &dyn Fn(&str) -> Option<String>) -> Vec<(String, String)> {
    let tcpw = tcp.to_string();
    let udpw = udp.to_string();
    let mut v: Vec<(String, String)> = vec![
        ("HOS_FORCE_ONLINE".to_string(), "1".to_string()),
        ("HOS_NPLN_CA".to_string(), p.ca.display().to_string()),
        ("HOS_FRONTDOOR_PORT".to_string(), tcpw.clone()),
        ("EDEN_NX2_ONLINE_SERVER".to_string(), format!("127.0.0.1:{tcpw}")),
        ("EDEN_NX2_PLUGIN".to_string(), p.plugin.display().to_string()),
        ("EDEN_NX2_DUSK_SHARE".to_string(), format!("net://127.0.0.1:{udpw}/{}", p.room)),
        ("EDEN_NX2_DUSK_TOKEN".to_string(), p.pass.clone()),
        ("EDEN_NX2_DUSK_SELF_KEY".to_string(), p.name.clone()),
    ];
    if !p.server_id.is_empty() {
        v.push(("EDEN_NX2_DUSK_SERVER_ID".to_string(), p.server_id.clone()));
    }
    if !p.console.is_empty() {
        v.push(("EDEN_NX2_DUSK_CONSOLE".to_string(), p.console.clone()));
    }
    v.push(("EDEN_NX2_DUSK_PEER_RELAY".to_string(), "1".to_string()));
    if p.noself {
        v.push(("EDEN_NX2_DUSK_PEER_NOSELF".to_string(), "1".to_string()));
    }
    if !p.npln_code.is_empty() {
        v.push(("HOS_NPLN_CODE".to_string(), p.npln_code.clone()));
    }
    if !p.npln_secret.is_empty() {
        v.push(("HOS_NPLN_SECRET".to_string(), p.npln_secret.clone()));
    }
    if !p.nsa_id.is_empty() {
        v.push(("HOS_NSA_ID".to_string(), p.nsa_id.clone()));
    }
    v.push(("EDEN_NX2_BIND_IP".to_string(), p.loopback.clone()));
    if p.loopback != "127.0.0.1" {
        v.push(("AG_PLUGIN_NET".to_string(), "1".to_string()));
    }
    v.push(("EDEN_APPDATA_ROAMING".to_string(), p.appdata.display().to_string()));
    let unset = |k: &str| env(k).map(|v| v.is_empty()).unwrap_or(true);
    v.extend(p.features.iter().filter(|(k, _)| unset(k)).cloned());
    if !p.switches.is_empty() {
        v.push(("AG_PLUGIN_SWITCHES".to_string(), p.switches.clone()));
        // a channel's own VOICE=1 does not open the microphone: only the package's list or the launcher's settings do
        // (the variable wins over the file in hos_plugin.c)
        if unset("EDEN_NX2_DUSK_VOICE") && !p.features.iter().any(|(k, _)| k == "EDEN_NX2_DUSK_VOICE") {
            v.push(("EDEN_NX2_DUSK_VOICE".to_string(), "0".to_string()));
        }
    }
    if env("HOS_SEMA_TIMED").map(|v| v.is_empty()).unwrap_or(true) {
        v.push(("HOS_SEMA_TIMED".to_string(), "1".to_string()));
    }
    // a new player's first round builds its pipelines one at a time: over 10 s without an answer, and the others drop them
    if unset("RX_VK_LOOKAHEAD") {
        v.push(("RX_VK_LOOKAHEAD".to_string(), "1".to_string()));
    }
    // every value the launcher set is hidden from a crash report, after whatever was there already
    let before = env("HOS_CRASH_HIDE").unwrap_or_default();
    v.push((
        "HOS_CRASH_HIDE".to_string(),
        format!("{}{}", if before.is_empty() { String::new() } else { format!("{before},") }, HIDDEN),
    ));
    v
}

/// `env_block`'s entries: the process's own environment (`parent`) with the names in `set` and `drop` removed (case-
/// insensitive, as Windows names are), `set` appended and the result sorted by name. Names cannot then appear twice
/// (Windows reads such a block from the last entry).
pub fn merged_env(set: &[(String, String)], drop: &[&str], parent: &[(String, String)]) -> Vec<(String, String)> {
    let up = |s: &str| s.to_ascii_uppercase();
    let mut gone: Vec<String> = set.iter().map(|(k, _)| up(k)).collect();
    gone.extend(drop.iter().map(|n| up(n)));
    let mut v: Vec<(String, String)> = parent
        .iter()
        .filter(|(k, _)| !gone.contains(&up(k)))
        .cloned()
        .collect();
    v.extend(set.iter().cloned());
    v.sort_by(|a, b| up(&a.0).cmp(&up(&b.0)));
    v
}

/// `env_block`: `merged_env` encoded as a `CREATE_UNICODE_ENVIRONMENT` block: each entry `NAME=VALUE` and a UTF-16 NUL,
/// ended by two NULs (an empty block is two NULs).
pub fn env_block(set: &[(String, String)], drop: &[&str], parent: &[(String, String)]) -> Vec<u16> {
    let mut block: Vec<u16> = Vec::new();
    for (k, v) in merged_env(set, drop, parent) {
        block.extend(format!("{k}={v}").encode_utf16());
        block.push(0);
    }
    block.push(0);
    if block.len() == 1 {
        block.push(0);
    }
    block
}

/// `sscanf("ag_bridge ready tcp=%u udp=%u", ...)==2` and both ports usable: what the bridge's ready line must say.
/// `%u` skips blanks, takes an optional sign and digits; a literal space in the format matches any (or no) blanks.
pub fn parse_ready(got: &str) -> Option<(u16, u16)> {
    fn uint(s: &str) -> (Option<u32>, usize) {
        let b = s.as_bytes();
        let mut i = 0;
        while i < b.len() && b[i].is_ascii_whitespace() {
            i += 1;
        }
        let mut neg = false;
        if i < b.len() && (b[i] == b'+' || b[i] == b'-') {
            neg = b[i] == b'-';
            i += 1;
        }
        let d0 = i;
        let mut n: u64 = 0;
        while i < b.len() && b[i].is_ascii_digit() {
            n = n.saturating_mul(10).saturating_add((b[i] - b'0') as u64);
            i += 1;
        }
        if i == d0 {
            return (None, 0);
        }
        let v = if neg { (n as u32).wrapping_neg() } else { n.min(u32::MAX as u64) as u32 };
        (Some(v), i)
    }
    let rest = got.strip_prefix("ag_bridge ready tcp=")?;
    let (tcp, n1) = uint(rest);
    let tcp = tcp?;
    let rest = &rest[n1..];
    let mut i = 0;
    while i < rest.len() && rest.as_bytes()[i].is_ascii_whitespace() {
        i += 1;
    }
    let rest = rest[i..].strip_prefix("udp=")?;
    let (udp, _) = uint(rest);
    let (tcp, udp) = (tcp, udp?);
    if tcp == 0 || udp == 0 || tcp > 65535 || udp > 65535 {
        return None;
    }
    Some((tcp as u16, udp as u16))
}

/// The line the game's process id is handed to the bridge with (`"pid %lu\n"`): the bridge stops when its stdin closes
/// with no id, and with one it stops with the game.
pub fn game_pid_line(pid: u32) -> String {
    format!("pid {pid}\n")
}

/// What a started session is: the two processes themselves (the launcher waits on the game and ends both when the start
/// must not go on), their ids and the lines to log. `bridge` is kept although the C++ closes its handles after the pid
/// handoff: dropping a `Child` does not stop it, and the handle lets the launcher end it explicitly.
#[derive(Debug)]
pub struct Started {
    /// `ag_bridge`: it stops with the game once the pid has been handed over.
    pub bridge: Option<std::process::Child>,
    /// The game: the process whose exit code the launcher waits for.
    pub game: std::process::Child,
    pub bridge_pid: u32,
    pub game_pid: u32,
    /// The lines to log, in their order (the bridge's readiness, then the game's process id).
    pub lines: Vec<String>,
}

impl Started {
    /// Waits for the game and returns its exit status (the bridge stops with it).
    pub fn wait(&mut self) -> std::io::Result<std::process::ExitStatus> {
        self.game.wait()
    }

    /// Ends the game and then the bridge: the launcher's cleanup when the start must not go on.
    pub fn kill(&mut self) {
        let _ = self.game.kill();
        let _ = self.game.wait();
        if let Some(mut b) = self.bridge.take() {
            let _ = b.kill();
            let _ = b.wait();
        }
    }
}

/// `start_game`: `ag_bridge` first (its own environment: the two server addresses; its ready line read from its stdout with
/// a 10 s limit), then the game with `game_env`, then the game's process id written to the bridge's stdin. On a failure
/// nothing is left running. `stdio` is the launcher's game log (`std_in`, `std_out`): when given, the game inherits
/// those handles only, its stderr going with its stdout; when `None`, none.
pub fn start_game(
    p: &Plan,
    game: &Path,
    args: &[String],
    cwd: &Path,
    env: &dyn Fn(&str) -> Option<String>,
    stdio: Option<(&std::fs::File, &std::fs::File)>,
    hide_console: bool,
) -> Result<Started, String> {
    use std::io::{Read, Write};
    #[cfg(unix)]
    use std::os::unix::process::CommandExt;
    #[cfg(windows)]
    use std::os::windows::process::CommandExt;
    use std::process::{Command, Stdio};
    use std::time::{Duration, Instant};
    if !p.on {
        return Err("Online: no package was read.".to_string());
    }
    if let Some(dir) = p.bridge_log.parent() {
        let _ = std::fs::create_dir_all(dir);
    }
    let _ = std::fs::create_dir_all(&p.appdata);
    let parent: Vec<(String, String)> = std::env::vars_os()
        .map(|(k, v)| (k.to_string_lossy().into_owned(), v.to_string_lossy().into_owned()))
        .collect();
    let mut b = Command::new(&p.bridge);
    if p.bridge.file_stem() != Some("ag_bridge".as_ref()) {
        b.arg(BRIDGE_FLAG);
    }
    b.args(bridge_args(&p.bridge_log))
        .current_dir(p.bridge.parent().unwrap_or(Path::new(".")))
        .env_clear()
        .envs(bridge_env(p, &parent))
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::null());
    #[cfg(windows)]
    b.creation_flags(CREATE_NO_WINDOW);
    #[cfg(unix)]
    b.process_group(0);
    let mut bridge = match b.spawn() {
        Ok(c) => c,
        Err(e) => {
            return Err(format!("Online: ag_bridge could not be started ({}).", os_error(&e)))
        }
    };
    let bridge_pid = bridge.id();
    let mut bridge_in = bridge.stdin.take();
    let out = bridge.stdout.take();
    let (tx, rx) = std::sync::mpsc::channel::<Vec<u8>>();
    if let Some(mut r) = out {
        std::thread::spawn(move || {
            let mut buf = [0u8; 200];
            loop {
                match r.read(&mut buf) {
                    Ok(0) | Err(_) => break,
                    Ok(n) => {
                        if tx.send(buf[..n].to_vec()).is_err() {
                            break;
                        }
                    }
                }
            }
        });
    }
    let stop_bridge = |bridge: &mut std::process::Child, bridge_in: Option<std::process::ChildStdin>| {
        drop(bridge_in); // (stdin closed without a pid: the bridge stops by itself; else it is ended)
        for _ in 0..60 {
            if let Ok(Some(_)) = bridge.try_wait() {
                return;
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        let _ = bridge.kill();
        let _ = bridge.wait();
    };
    let deadline = Instant::now() + Duration::from_secs(10);
    let mut got: Vec<u8> = Vec::new();
    loop {
        if got.contains(&b'\n') || got.len() >= 200 {
            break;
        }
        let rem = deadline.saturating_duration_since(Instant::now());
        if rem.is_zero() {
            break;
        }
        match rx.recv_timeout(rem) {
            Ok(chunk) => got.extend_from_slice(&chunk),
            Err(_) => break, // (timed out, or the bridge's stdout closed: it has ended)
        }
    }
    let parsed = parse_ready(&String::from_utf8_lossy(&got));
    let Some((tcp, udp)) = parsed else {
        let code = bridge.try_wait().ok().flatten().and_then(|s| s.code());
        let why = match code {
            Some(c) => format!("exit code {c}"),
            None => "no answer in 10 s".to_string(),
        };
        stop_bridge(&mut bridge, bridge_in.take());
        return Err(format!(
            "Online: ag_bridge did not get ready ({why}; its log: {}).",
            p.bridge_log.display()
        ));
    };
    let mut lines = vec![format!(
        "online: ag_bridge ready (process {bridge_pid}): front door on 127.0.0.1:{tcp}, relay on 127.0.0.1:{udp} (its log: {}, no addresses)",
        p.bridge_log.display()
    )];
    let launch_raw = env("AG_LAUNCH_ARGS").unwrap_or_default();
    let spec = crate::cli::build_launch_spec(game, args, &launch_raw)?;
    let gset = game_env(p, tcp, udp, env);
    let mut g = Command::new(&spec.program);
    g.args(&spec.args)
        .current_dir(cwd)
        .env_clear()
        .envs(merged_env(&gset, &GAME_DROP, &parent))
        .envs(spec.envs);
    #[cfg(windows)]
    g.creation_flags(game_console_flags(env, hide_console).0);
    #[cfg(unix)]
    {
        let _ = hide_console;
        g.process_group(0);
    }
    if let Some((std_in, std_out)) = stdio {
        let files = (|| -> std::io::Result<(std::fs::File, std::fs::File, std::fs::File)> {
            Ok((std_in.try_clone()?, std_out.try_clone()?, std_out.try_clone()?))
        })();
        match files {
            Ok((fi, fo, fe)) => {
                g.stdin(Stdio::from(fi)).stdout(Stdio::from(fo)).stderr(Stdio::from(fe));
            }
            Err(e) => {
                stop_bridge(&mut bridge, bridge_in.take());
                return Err(format!("The game could not be started ({}).", os_error(&e)));
            }
        }
    }
    let child = match g.spawn() {
        Ok(c) => c,
        Err(e) => {
            stop_bridge(&mut bridge, bridge_in.take());
            return Err(format!("The game could not be started ({}).", os_error(&e)));
        }
    };
    drop(rx);
    let game_pid = child.id();
    let line = game_pid_line(game_pid);
    let handed = match bridge_in.as_mut() {
        Some(w) => w.write_all(line.as_bytes()).and_then(|_| w.flush()).is_ok(),
        None => false,
    };
    drop(bridge_in.take());
    lines.push(if handed {
        format!("online: game process {game_pid} handed to ag_bridge (it stops with the game)")
    } else {
        "online: the game's process id did not reach ag_bridge: it stops now, the game stays offline".to_string()
    });
    Ok(Started { bridge: Some(bridge), game: child, bridge_pid, game_pid, lines })
}

fn os_error(e: &std::io::Error) -> String {
    format!("{} {}", if cfg!(windows) { "Windows error" } else { "error" }, e.raw_os_error().unwrap_or(0))
}

/// `--ag-bridge <args>`: this program as ag_bridge (tools/bridge/ag_bridge.c). Some(exit code) when argv asks for it.
pub fn bridge_dispatch(args: &[String]) -> Option<i32> {
    extern "C" {
        fn ag_bridge_main(argc: std::ffi::c_int, argv: *mut *mut std::ffi::c_char) -> std::ffi::c_int;
    }
    if args.first().map(String::as_str) != Some(BRIDGE_FLAG) {
        return None;
    }
    let text = |s: &str| std::ffi::CString::new(s).unwrap_or_default().into_raw();
    let mut argv = vec![text("ag_bridge")];
    argv.extend(args[1..].iter().map(|a| text(a)));
    let argc = argv.len() as std::ffi::c_int;
    argv.push(std::ptr::null_mut());
    // SAFETY: argv holds argc NUL-terminated strings and a null; they live until the process ends.
    Some(unsafe { ag_bridge_main(argc, argv.as_mut_ptr()) })
}

/// The bridge's environment as `env_block` needs it: the launcher's own (`parent`), minus `BRIDGE_DROP`, plus
/// `bridge_vars`. Also drops `AG_LAUNCHER_NO_CONSOLE` so child processes never inherit it.
fn bridge_env(p: &Plan, parent: &[(String, String)]) -> Vec<(String, String)> {
    merged_env(&bridge_vars(p), &BRIDGE_DROP, parent)
}
