"""Local stand-in servers for an online run: our NPLN stub + front door, on 127.0.0.1 only, with a CA made here.

    python scripts/online_standin.py start  [--src DIR] [--dir DIR] [--port 18443] [--solo | --two]
    python scripts/online_standin.py run    [same options]   (foreground; ends on Ctrl+C, <dir>/STOP or its own end)
    python scripts/online_standin.py stop   [--dir DIR]
    python scripts/online_standin.py status [--dir DIR]
    python scripts/online_standin.py check  [--dir DIR] [--signin] [--match]  (TLS probes through the front door, no
                                            game; --signin also replays the game's requests after the NPLN sign-in,
                                            --match lets two test consoles search and checks whom each is given)
    python scripts/online_standin.py search [--dir DIR] [--from 127.0.0.2] [--wait 30]  (one test console searches
                                            until matched: the port's partner in a local match)
    python scripts/online_standin.py notice [--dir DIR] --text T [--minutes 30] | --clear | --report
    python scripts/online_standin.py maintenance [--dir DIR] --state on|off | --report
                                            (on the running stand-in: the game's own in-game notice / the front
                                            door's maintenance answer, through the source's server_notice.py, as the
                                            live admin tool sets them; --report = check lines from frontdoor.log)

--src is a folder holding npln_server/ (npln_stub.py, make_pki.py) and dusk_server/ (frontdoor.py, frontend_api.py),
e.g. the one-PC launcher's tools/ folder; default AG_STANDIN_SRC (scripts/.env). It is copied once into <dir>/src.
--extra adds front door modules --src lacks; --env NAME=VALUE sets a front door setting (inherited DUSK_* are dropped).
--dir defaults to <WORK_DIR>/standin. The throw-away CA (<dir>/pki, made once by make_pki.py) signs the stub's and the
front door's certificates; the game trusts it with HOS_NPLN_CA=<dir>/pki/ca.der. Nothing listens beyond 127.0.0.1:
the front door on --port (TCP), the stub's gRPC + web ports (TCP, free ports) and its UDP helpers (NAT check
10025 / 10125 / 33334, monitoring 34343, STUN / TURN 3478 / 3479). Processes start with no window (CREATE_NO_WINDOW).
Logs: <dir>/runs/<time>/ frontdoor.log (one JSON line per connection / request), server.log (the stub), *_console.log.

--relay <dusk-relay.exe> (or AG_STANDIN_RELAY; later starts reuse <dir>/relay) adds our relay: a copy in <dir>/relay,
UDP 127.0.0.1:27030 (first free), room `standin`, peer datagrams on with a secret made here (the front door gets the
same file: DUSK_PEER_SECRET_FILE, so p2p_host_info names the relay's virtual addresses), test passes standin1..N in
<dir>/relay/passes.json. The stub then moves to 127.0.0.9: 127.0.0.1:3478 / 3479 belong to dusk_plugin's STUN
answerer, as on a tester's PC. <dir>/game_env.cmd holds the port's settings for it (first test pass).

--beside: a second stand-in next to the game's (python tests only, e.g. plugin_probe while a game run holds 18443):
front door 28443, stub 127.0.0.10, relay from UDP 27040 (each still settable). game_env.cmd sets HOS_FRONTDOOR_PORT
to the front door port (the port's 443 rewrite follows it; builds without it send 443 to 18443); plugin_probe sets
the same for its forcing console.

--two (with the relay): two port instances on this PC in one match (tools/bridge/two_port.py). Matchmaking pairs
exactly 2 (DUSK_MATCH_MIN = MAX = 2), and each game gets its own test identity:
<dir>/game_env_A.cmd = pass standin1 on 127.0.0.1 (the default forcing; NPLN code 100000000001);
<dir>/game_env_B.cmd = pass standin2 on 127.0.0.2: HOS_LOOPBACK_IP + EDEN_NX2_BIND_IP = 127.0.0.2, AG_PLUGIN_NET=1
(dusk_plugin's proxies and STUN answerer sit on 127.0.0.2; the forcing would send them to 127.0.0.1), NPLN code
100000000002, HOS_NSA_ID 0x0100000000000002, its own console ticket and plugin appdata. The NPLN secrets and tickets
are test values made once in <dir>/relay. The front door tells the two apart by their source address (127.0.0.1 /
127.0.0.2), the stub by their code, the relay by pass + bind=. game_env.cmd stays the one-game form.

--host RULES (with the relay; off unless given): the relay's Host module answers the port's join and match setup.
This is the live chain's hand-over, here on loopback:
- The front door writes each formed match as <run>/host_matches/m<time>-<id>.match: players=, passes= (sha256 of
  each member's pass), room=, match=, made=. Its env: DUSK_HOST_MATCHES_DIR, DUSK_HOST_MATCH_ROOM = --room.
- The front door knows a console's pass from its DUSKC1 console preface. For that it runs with DUSK_CONSOLE_IDENT=1,
  and the stand-in writes state/beta/testers.json and consoles.json:
  - testers.json: the test passes;
  - consoles.json: console_ticket.txt -> standin1 on 127.0.0.1, console_ticket_B.txt -> standin2 on 127.0.0.2.
- The relay gets --host-rules RULES, --host-matches <that folder> and --host-log-dir <run>/host (per-match Host logs
  + status.txt), plus DUSK_NETCLOCK_START=2000 (the live relay host's setting since 2026-12-05).
- The relay also gets --peer-ident-pass, the partner of DUSK_CONSOLE_IDENT=1 (as live): a console with a ticket gets
  its virtual address from its pass, and p2p_host_info names that address.
- And live's host flags (--host-plain-relay leaves them out): --host-join-timeout-ms 60000 (a match fewer consoles
  joined than its players= goes on with those that joined, 60 s after the first join), --host-kick
  <run>/state/session_kick.jsonl (a console silent 5 s after its match result 0xbd, or a playing console that left
  for a lost link / a silent game, is taken out of its NPLN game session by the stub) and --host-stub-left
  <run>/state/session_left.jsonl with the stub's DUSK_SESSION_LEFT=1 (a member the stub removed itself - its
  KeepUserSession closed, its join deadline - leaves the Host match at once; the stub's kick results are logged).
  --host-stub-left only with a relay build that has the stubend fix (dusk-relay 582fec2): in an older build a stub
  report that removes a match's last console uses the ended match and its host thread spins (live, 2026-12-04).
- The relay copy must be built with the host module (DUSK_RELAY_HOST): the stand-in looks for the module's code in
  the exe first (every build lists --host-rules in its --help).
- RULES and the game tables it names (game_catalogue/...) stay where they are: nothing is copied, nothing enters git.
`check --host-match` then lets test consoles with those tickets search: their match file must list their passes.
--host without a file: the local copy of the live Host rules (live's lab-8p.txt rebuilt from the install bundles on
this PC, its game-table lines pointed at this PC's game_catalogue; outside every repo): $AG_STANDIN_RULES, else the
path written in <WORK_DIR>/standin_rules.txt. The start line names the rules file and its sha256.

--finish-exit [S] (with --host; stand-in only, TEMPORARY STAND-IN): the relay reads <run>/host_rules_finish.rules =
the rules + `virtue finish exit S` (default 12), a line only the H3 relay-pair build knows (tools/bridge/relaypair):
a console handed a DECIDED phase result in phases I-III gets the tally's match result 0xbd S s later, as the final's
decided result gets its 0xbd 12 s after the 0x50. The other way out of the same wait; never with --solo-no-finish.

--solo-no-finish (with --solo --host; TEMPORARY, test only, not retail): the relay reads <run>/host_rules_solo.rules,
the rules without their `virtue cull` lines (kept as comments). With them the tally's finish pass (TR 1.6: at most
one unflagged player = the match is decided, every entry in state 4) decides a one-player match at phase I, and the
console then waits on PHASE END I for a match result 0xbd that the Host sends only to a culled console or after the
final. Without them the finish pass is only logged, nobody is culled (nobody would be, alone) and the final decides.
"""
import argparse
import datetime
import hashlib
import hmac
import ipaddress
import json
import os
import re
import secrets
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import env  # noqa: E402

WIN = os.name == "nt"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
GROUP = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
SRC_DIRS = ("npln_server", "dusk_server")
PROBE_FS = "cnt-nt.fromsoftware-game.net"      # front door's own HTTPS (FromSoftware frontend)
PROBE_NPLN = "api.lp1.t.npln.srv.nintendo.net"  # proxied to the stub (gRPC, ALPN h2)
PREFACE = b"DUSKC1 "                            # dusk_plugin's console preface before TLS (frontdoor.py read_preface)


def log(msg):
    print("standin: " + msg, flush=True)


def port_busy(port, host="127.0.0.1"):
    with socket.socket() as s:
        s.settimeout(0.3)
        return s.connect_ex((host, port)) == 0


def udp_taken(port, host="127.0.0.1"):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.bind((host, port))
            return False
        except OSError:
            return True


def free_udp_port(start):
    for port in range(start, start + 200):
        if not udp_taken(port):
            return port
    raise SystemExit("standin: no free UDP port from %d" % start)


def free_port(start):
    for port in range(start, start + 200):
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue
    raise SystemExit("standin: no free TCP port from %d" % start)


def copy_src(src, dst, refresh, extra=None):
    if os.path.isdir(dst) and not refresh:
        return
    if not src or not os.path.isdir(src):
        raise SystemExit("standin: %s is missing: give --src (or AG_STANDIN_SRC) = the folder with npln_server/ and "
                         "dusk_server/" % dst)
    for sub in SRC_DIRS:
        os.makedirs(os.path.join(dst, sub), exist_ok=True)
        for name in os.listdir(os.path.join(src, sub)):  # the modules, not the *.before-* backups
            if name.endswith((".py", ".json")) and "before" not in name:
                shutil.copy2(os.path.join(src, sub, name), os.path.join(dst, sub, name))
    for name in os.listdir(extra) if extra else ():  # modules the front door imports that --src lacks
        if name.endswith(".py") and "before" not in name and not name.startswith("test_") and                 not os.path.exists(os.path.join(dst, "dusk_server", name)):
            shutil.copy2(os.path.join(extra, name), os.path.join(dst, "dusk_server", name))
    log("copied the stub sources from %s to %s" % (src, dst))


def ensure_pki(d):
    pki = os.path.join(d, "pki")
    if not os.path.exists(os.path.join(pki, "ca.der")):
        r = subprocess.run([sys.executable, "-B", os.path.join(d, "src", "npln_server", "make_pki.py"), "--out", pki,
                            "--name", "Afterglow stand-in"], capture_output=True, text=True, creationflags=NO_WINDOW)
        if r.returncode != 0 or not os.path.exists(os.path.join(pki, "ca.der")):
            raise SystemExit("standin: make_pki.py failed:\n" + r.stdout + r.stderr)
        log("made a throw-away CA in " + pki)
    return pki


# ---- processes: alive / image name / stop, without psutil ----

if WIN:
    import ctypes
    import ctypes.wintypes as wt
    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _k32.OpenProcess.restype = wt.HANDLE
    _k32.OpenProcess.argtypes = (wt.DWORD, wt.BOOL, wt.DWORD)
    _k32.CloseHandle.argtypes = (wt.HANDLE,)
    _k32.GetExitCodeProcess.argtypes = (wt.HANDLE, ctypes.POINTER(wt.DWORD))
    _k32.QueryFullProcessImageNameW.argtypes = (wt.HANDLE, wt.DWORD, wt.LPWSTR, ctypes.POINTER(wt.DWORD))


def proc_image(pid):
    """the image path of a running process, '' when it is gone"""
    if WIN:
        h = _k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return ""
        try:
            code = wt.DWORD()
            if not _k32.GetExitCodeProcess(h, ctypes.byref(code)) or code.value != 259:  # STILL_ACTIVE
                return ""
            buf = ctypes.create_unicode_buffer(1024)
            n = wt.DWORD(1024)
            return buf.value if _k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(n)) else "?"
        finally:
            _k32.CloseHandle(h)
    try:
        os.kill(pid, 0)
    except OSError:
        return ""
    try:
        return os.readlink("/proc/%d/exe" % pid)
    except OSError:
        return "?"


def ours(pid, state, name=None):
    img = proc_image(pid)
    want = state.get("images", {}).get(name)
    if want:
        return img == want
    return bool(img) and os.path.basename(img).lower().startswith("python") and img == state.get("python", img)


def kill(pid):
    if WIN:
        subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], capture_output=True, creationflags=NO_WINDOW)
    else:
        import signal
        try:
            os.killpg(pid, signal.SIGTERM)
        except OSError:
            pass


class KillJob:
    """Windows: a job object that ends the servers when this process ends (run mode)"""

    def __init__(self):
        self.h = None
        if not WIN:
            return

        class Basic(ctypes.Structure):
            _fields_ = [("a", ctypes.c_int64), ("b", ctypes.c_int64), ("LimitFlags", wt.DWORD),
                        ("c", ctypes.c_size_t), ("d", ctypes.c_size_t), ("e", wt.DWORD), ("f", ctypes.c_size_t),
                        ("g", wt.DWORD), ("h", wt.DWORD)]

        class Ext(ctypes.Structure):
            _fields_ = [("Basic", Basic), ("io", ctypes.c_uint64 * 6), ("m", ctypes.c_size_t * 4)]

        _k32.CreateJobObjectW.restype = wt.HANDLE
        h = _k32.CreateJobObjectW(None, None)
        info = Ext()
        info.Basic.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if h and _k32.SetInformationJobObject(wt.HANDLE(h), 9, ctypes.byref(info), ctypes.sizeof(info)):
            self.h = h

    def add(self, proc):
        if self.h and not _k32.AssignProcessToJobObject(wt.HANDLE(self.h), wt.HANDLE(int(proc._handle))):
            log("could not put pid %d in the kill-on-close job (error %d); 'stop' still ends it"
                % (proc.pid, ctypes.get_last_error()))


# ---- commands ----

def state_path(d):
    return os.path.join(d, "standin.json")


def read_state(d):
    try:
        with open(state_path(d)) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def spawn(cmd, cwd, environ, out, job=None):
    kw = {"creationflags": NO_WINDOW | GROUP} if WIN else {"start_new_session": True}
    p = subprocess.Popen(cmd, cwd=cwd, env=environ, stdin=subprocess.DEVNULL, stdout=open(out, "w"),
                         stderr=subprocess.STDOUT, **kw)
    if job:
        job.add(p)
    return p


def ensure_relay(d, exe, refresh, passes):
    """<dir>/relay: a copy of dusk-relay.exe, a peer secret and test passes (name -> token), made once, local only"""
    rd = os.path.join(d, "relay")
    os.makedirs(rd, exist_ok=True)
    mine = os.path.join(rd, "dusk-relay.exe")
    if exe and (refresh or not os.path.exists(mine)):
        if not os.path.isfile(exe):
            raise SystemExit("standin: --relay %s does not exist" % exe)
        shutil.copy2(exe, mine)
    if not os.path.exists(mine):
        raise SystemExit("standin: no relay copy in %s: give --relay <dusk-relay.exe>" % rd)
    secret = os.path.join(rd, "peer_secret.txt")
    if not os.path.exists(secret):
        with open(secret, "w") as f:
            f.write(secrets.token_hex(32) + "\n")
    pfile = os.path.join(rd, "passes.json")
    try:
        with open(pfile) as f:
            known = json.load(f)
    except (OSError, ValueError):
        known = {}
    for i in range(1, passes + 1):
        known.setdefault("standin%d" % i, secrets.token_hex(16))
    with open(pfile, "w") as f:
        json.dump(known, f, indent=1)
    with open(os.path.join(rd, "tokens.txt"), "w") as f:
        f.write("# test passes of this stand-in (passes.json); never a real pass\n" + "\n".join(known.values()) + "\n")
    return mine, secret, pfile


# two games on one PC (--two): tag, loopback address, NPLN code (12 digits), network service account id (None: default)
INSTANCES = (("A", "127.0.0.1", "100000000001", None),
             ("B", "127.0.0.2", "100000000002", "0100000000000002"))


def test_value(d, name):
    """a random test value made once in <dir>/relay/<name> (a console ticket, an NPLN secret): never a real one"""
    path = os.path.join(d, "relay", name)
    if not os.path.exists(path):
        with open(path, "w") as f:
            f.write(secrets.token_hex(16) + "\n")
    with open(path) as f:
        return f.read().strip()


def console_ticket(d, i):
    """test pass i + 1's console ticket (instance A / B): game_env*.cmd gives it to the port as EDEN_NX2_DUSK_CONSOLE,
    and the plugin sends it in its DUSKC1 preface"""
    return test_value(d, "console_ticket.txt" if i == 0 else "console_ticket_%s.txt" % INSTANCES[i][0])


HOST_MARK = b"no match of the front door lists this pass"   # a log text of the relay's host module (host_module.cpp)
HOST_CONSOLE_DAYS = 30


def relay_has_host(exe):
    """was this dusk-relay.exe built with the host module? (--help names --host-rules in every build; a build
    without the module refuses --host-rules at start)"""
    with open(exe, "rb") as f:
        return HOST_MARK in f.read()


STUBEND_MARK = b" - the match ended with it"   # log text of the relay's stubend fix (dusk-relay 582fec2)


def relay_has_stubend(exe):
    """does this dusk-relay.exe carry the stubend fix (582fec2, live since 2026-12-04)? Before it a stub report that
    removed a match's LAST console used the ended match: the host thread spun at 100 % CPU (live, 2026-12-04). With
    --host-stub-left that is every solo match whose game closes before the relay drops its link."""
    with open(exe, "rb") as f:
        return STUBEND_MARK in f.read()


def relay_log_lines(run):
    """<run>/relay.log as lines ([] before it exists)"""
    try:
        with open(os.path.join(run, "relay.log"), encoding="utf-8", errors="replace") as f:
            return [ln.rstrip("\n") for ln in f]
    except OSError:
        return []


def write_host_beta(beta_dir, d, pfile):
    """--host: the front door's pass files in beta_access.py's formats. testers.json: name -> {token}. consoles.json:
    ticket -> {name, ip, until} for the test consoles of INSTANCES (pass 1 on 127.0.0.1, pass 2 on 127.0.0.2).
    Test values only, written under the run. Returns {pass name: loopback address} of the tickets written."""
    with open(pfile) as f:
        passes = list(json.load(f).items())
    now = time.time()
    testers = {name: {"token": token, "created": now} for name, token in passes}
    consoles, named = {}, {}
    for i, (name, _token) in enumerate(passes[:len(INSTANCES)]):
        consoles[console_ticket(d, i)] = {"name": name, "ip": INSTANCES[i][1], "until": now + HOST_CONSOLE_DAYS * 86400}
        named[name] = INSTANCES[i][1]
    for fname, data in (("testers.json", testers), ("consoles.json", consoles)):
        with open(os.path.join(beta_dir, fname), "w", encoding="utf-8") as f:
            json.dump(data, f, indent=1, sort_keys=True)
    return named


def game_env_lines(d, state, i=0, two=False):
    """the port's settings for test pass i + 1 (the values stay in the file); two: instance A (i 0) or B (i 1)"""
    with open(state["relay"]["passes"]) as f:
        passes = list(json.load(f).items())
    name, token = passes[i]
    tag, ip, code, nsa = INSTANCES[i]
    ticket = console_ticket(d, i)  # arms the preface
    appdata = os.path.join(d, "plugin_appdata" if i == 0 else "plugin_appdata_" + tag)
    os.makedirs(appdata, exist_ok=True)
    head = "@rem the port's settings for the stand-in in this folder (test pass %s%s); call it before the game" % (
        name, ", game %s on %s" % (tag, ip) if two else "")
    lines = [head, "@rem plus the plugin itself: H8's loader setting naming the dusk_plugin DLL",
             "set HOS_FORCE_ONLINE=1", "set HOS_NPLN_CA=" + state["ca"],
             "set EDEN_NX2_DUSK_SHARE=net://127.0.0.1:%d/%s" % (state["relay"]["port"], state["relay"]["room"]),
             "set EDEN_NX2_DUSK_TOKEN=" + token, "set EDEN_NX2_DUSK_SELF_KEY=" + name,
             "set EDEN_NX2_DUSK_PEER_RELAY=1", "set EDEN_NX2_DUSK_CONSOLE=" + ticket,
             "set EDEN_NX2_ONLINE_SERVER=127.0.0.1:%d" % state["port"],
             "set HOS_FRONTDOOR_PORT=%d" % state["port"],  # the port's 443 -> this front door (H8, nn_socket.c)
             "set EDEN_APPDATA_ROAMING=" + appdata,
             'set "EDEN_NX2_DUSK_SERVER_ID="',
             "set EDEN_NX2_BIND_IP=" + ip]  # the plugin's wildcard binds, proxies, STUN answerer (lead's rule: loopback)
    if i == 0:
        lines.append('set "AG_PLUGIN_NET="')
    else:  # (clamp: 127.x destinations kept, so the game reaches the plugin's 127.0.0.2 proxies and STUN answerer)
        lines.append("set AG_PLUGIN_NET=1")
    if two:
        lines += ["set HOS_NPLN_CODE=" + code, "set HOS_NPLN_SECRET=" + test_value(d, "npln_secret_%s.txt" % tag)]
        lines += ["set HOS_LOOPBACK_IP=" + ip, "set HOS_NSA_ID=" + nsa] if nsa else \
            ['set "HOS_LOOPBACK_IP="', 'set "HOS_NSA_ID="']
    if state["port"] != 18443:  # a port build without HOS_FRONTDOOR_PORT still sends 443 to 18443
        lines.insert(2, "@rem front door on %d, not 18443: the port needs a build that reads HOS_FRONTDOOR_PORT "
                        "(older builds send 443 to 18443)" % state["port"])
    if two:
        lines.insert(2, "@rem needs a port build with HOS_LOOPBACK_IP / rule K / HOS_NSA_ID (dusk-win-bridge d0bcd88)")
    return lines


def write_game_env(d, state):
    """<dir>/game_env.cmd (first test pass); with --two also game_env_A.cmd and game_env_B.cmd. Returns the paths."""
    out = []
    for fname, i, two in [("game_env.cmd", 0, False)] + (
            [("game_env_A.cmd", 0, True), ("game_env_B.cmd", 1, True)] if state.get("two") else []):
        path = os.path.join(d, fname)
        with open(path, "w", newline="\r\n") as f:
            f.write("\n".join(game_env_lines(d, state, i, two)) + "\n")
        out.append(path)
    return ", ".join(out)


LIVE_JOIN_TIMEOUT_MS = 60000   # the live relay host's --host-join-timeout-ms (its start lines, 2026-11-24)
LIVE_RULES_POINTER = "standin_rules.txt"   # in WORK_DIR: one line, the path of the local copy of the live rules


def resolve_rules(value):
    """--host RULES: that file. --host alone ("live"): the local copy of the live Host rules - $AG_STANDIN_RULES, else
    the path in <WORK_DIR>/standin_rules.txt. The copy is made outside every repo (its game-table lines name this
    PC's game_catalogue); nothing is copied from the server."""
    if value != "live":
        return os.path.abspath(value)
    path = os.environ.get("AG_STANDIN_RULES")
    pointer = os.path.join(env.WORK_DIR, LIVE_RULES_POINTER)
    if not path and os.path.isfile(pointer):
        with open(pointer, encoding="utf-8") as f:
            path = f.read().strip()
    if not path:
        raise SystemExit("standin: --host without a file needs the local live rules: set AG_STANDIN_RULES or write "
                         "their path into %s" % pointer)
    return os.path.abspath(path)


def file_sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


SOLO_CULL = re.compile(r"^\s*virtue\s+cull\b")


FINISH_MARK = b"virtue finish exit"   # the H3 relay-pair build's rules line (its start log names it)


def finish_rules(src, dst, secs):
    """--finish-exit (stand-in only, TEMPORARY STAND-IN, not retail timing): dst = src + `virtue finish exit <s>`. With
    it the H3 relay-pair build (dusk-relay 582fec2 + core b4cc7a1 + patch_finish_exit.py) hands a console whose phase
    result in phases I-III was DECIDED (the finish pass: every entry in state 4) its match result 0xbd <s> s later, so
    the game does not wait on PHASE END for good. Returns the line."""
    line = "virtue finish exit %g" % secs
    with open(src, encoding="utf-8", errors="replace") as f:
        text = f.read()
    with open(dst, "w", encoding="utf-8", newline="\n") as f:
        f.write(text.rstrip("\n") + "\n\n# online_standin.py --finish-exit (stand-in only, TEMPORARY STAND-IN: the 0xbd "
                "after a decided phase I-III result; not on the live server)\n" + line + "\n")
    return line


def solo_rules(src, dst):
    """--solo-no-finish (TEMPORARY, test only, not retail): dst = src without its `virtue cull` lines (each kept as a
    comment). With them the Host's tally runs the authority's finish pass (TR 1.6): at most one unflagged player left
    = the match is decided, every entry state 4 - in a one-player match already at phase I. A console with such a result
    waits for its match result 0xbd, and the Host hands one only to a culled console (cull exit) or after the final:
    the game stays on PHASE END I (H1's run 20261205_172313Z). Without the lines the finish pass is only logged ("NOT
    applied"), nobody is culled (no one is in a one-player match anyway) and the final decides the match. Returns the
    number of lines left out."""
    with open(src, encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    out, n = ["# online_standin.py --solo-no-finish (TEMPORARY, test only): the rules of %s without their"
              % os.path.basename(src), "# `virtue cull` lines, so a one-player match is not decided at phase I (no "
              "finish pass before the final).", ""], 0
    for ln in lines:
        if SOLO_CULL.match(ln):
            out.append("# solo-no-finish: " + ln)
            n += 1
        else:
            out.append(ln)
    with open(dst, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(out) + "\n")
    return n


def start(a, job=None):
    d = os.path.abspath(a.dir)
    old = read_state(d)
    if old and any(ours(pid, old, name) for name, pid in old["pids"].items()):
        raise SystemExit("standin: already running (%s); 'stop' first" % state_path(d))
    if port_busy(a.port):
        raise SystemExit("standin: 127.0.0.1:%d is in use by another program" % a.port)
    os.makedirs(d, exist_ok=True)
    copy_src(a.src, os.path.join(d, "src"), a.refresh, a.extra)
    pki = ensure_pki(d)
    run = os.path.join(d, "runs", datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d_%H%M%S"))
    os.makedirs(os.path.join(run, "server_data"))
    relay_exe = a.relay or os.environ.get("AG_STANDIN_RELAY")
    use_relay = bool(relay_exe) or os.path.exists(os.path.join(d, "relay", "dusk-relay.exe"))
    if a.two and not use_relay:
        raise SystemExit("standin: --two needs the relay (--relay <dusk-relay.exe>)")
    host_rules = host_source = resolve_rules(a.host) if a.host else None
    stubend = False   # (the relay build to run has the stubend fix: --host-stub-left is safe)
    if a.solo_no_finish and not (a.solo and host_rules):
        raise SystemExit("standin: --solo-no-finish is for a solo match with the Host module (--solo --host)")
    if a.finish_exit is not None and (not host_rules or a.solo_no_finish or not 0 <= a.finish_exit <= 120):
        raise SystemExit("standin: --finish-exit [S] needs --host, S in 0..120, and not --solo-no-finish (the two are "
                         "alternatives)")
    if host_rules:   # (checked before anything starts)
        if not use_relay:
            raise SystemExit("standin: --host needs the relay (--relay <dusk-relay.exe>)")
        if not os.path.isfile(host_rules):
            raise SystemExit("standin: --host %s: no such rules file" % host_rules)
        mine = os.path.join(d, "relay", "dusk-relay.exe")
        run_exe = relay_exe if relay_exe and (a.refresh or not os.path.exists(mine)) else mine
        if os.path.isfile(run_exe) and not relay_has_host(run_exe):
            raise SystemExit("standin: --host: %s was built without the host module (DUSK_RELAY_HOST); give --relay "
                             "a build with it and --refresh" % run_exe)
        stubend = os.path.isfile(run_exe) and relay_has_stubend(run_exe)
        if a.finish_exit is not None:
            with open(run_exe, "rb") as f:
                if FINISH_MARK not in f.read():
                    raise SystemExit("standin: --finish-exit: %s does not know `virtue finish exit` (give --relay the H3 "
                                     "relay-pair build and --refresh)" % run_exe)
    # with the relay, the stub's gRPC and UDP helpers leave 127.0.0.1: its 3478 / 3479 belong to the plugin's STUN
    # answerer there, and nothing on a tester's PC answers the NAT check / monitoring ports either
    stub_host = a.stub_host or ("127.0.0.9" if use_relay else "127.0.0.1")
    upstream, web = free_port(a.port + 1), free_port(a.port + 1000)
    # no inherited DUSK_* settings; every state path the servers know goes under this run (their defaults are /var/lib)
    environ = {k: v for k, v in os.environ.items() if not k.startswith("DUSK_")}
    state_dir = os.path.join(run, "state")
    environ.update(PYTHONUNBUFFERED="1", PYTHONDONTWRITEBYTECODE="1", DUSK_STATE_DIR=state_dir,
                   DUSK_BETA_DIR=os.path.join(state_dir, "beta"), DUSK_UPDATE_DIR=os.path.join(state_dir, "updates"),
                   DUSK_CHAT_DIR=os.path.join(state_dir, "chat"), DUSK_STARTER_DIR=os.path.join(state_dir, "starter"),
                   DUSK_SESSION_KICK_FILE=os.path.join(state_dir, "session_kick.jsonl"),
                   DUSK_SESSION_LEFT_FILE=os.path.join(state_dir, "session_left.jsonl"),
                   DUSK_NPLN_SESSIONS_FILE=os.path.join(state_dir, "npln_sessions.txt"),
                   DUSK_NPLN_USERS=os.path.join(run, "npln_users.txt"), DUSK_MATCHES=os.path.join(run, "matches.txt"))
    live_relay = bool(host_rules) and not a.host_plain_relay
    stub_left = live_relay and stubend   # (an older relay build: see relay_has_stubend)
    if stub_left:   # the stub writes session_left.jsonl, the relay's --host-stub-left reads it (as live)
        environ["DUSK_SESSION_LEFT"] = "1"
    for sub in ("beta", "updates", "chat", "starter"):
        os.makedirs(os.path.join(state_dir, sub), exist_ok=True)
    srv = os.path.join(d, "src", "npln_server")
    procs = {}
    procs["npln_stub"] = spawn([sys.executable, "-B", "-u", os.path.join(srv, "npln_stub.py"), "--port", str(upstream),
                                "--host", stub_host, "--web-port", str(web), "--data", os.path.join(run, "server_data"),
                                "--pki", pki, "--log", os.path.join(run, "server.log")], srv, environ,
                               os.path.join(run, "server_console.log"), job)
    fenv = dict(environ, DUSK_FRONTEND="1", DUSK_REDIRECT_VALUE="nochange", DUSK_MATCH_WAIT="0",
                DUSK_P2P_FORMAT="peer", DUSK_MATCH_MIN="1" if a.solo else "2")
    if a.solo:
        fenv["DUSK_MATCH_MAX"] = "1"
    if a.two:   # (two games on this PC: exactly one pair)
        fenv["DUSK_MATCH_MAX"] = "2"
    relay = host = None
    if use_relay:
        exe, secret, pfile = ensure_relay(d, relay_exe, a.refresh, a.passes)
        relay = {"port": free_udp_port(a.relay_port), "room": a.room, "passes": pfile, "secret": secret}
        fenv["DUSK_PEER_SECRET_FILE"] = secret  # p2p_host_info names the peer's virtual address (vps front door)
        fenv["DUSK_ONLINE"] = "1"               # per-console player ids + the matchmaking that hands those out
        os.makedirs(os.path.join(run, "relay_control"))
        args = [exe, "--bind", "127.0.0.1", "--port", str(relay["port"]), "--tokens", os.path.join(d, "relay", "tokens.txt"),
                "--peer-secret", secret, "--log", os.path.join(run, "relay.log"), "--control-dir",
                os.path.join(run, "relay_control"), "--stats-s", "10"]
        renv = environ
        if host_rules:   # the live chain: front door match file -> the relay's Host module (see --host above)
            host = {"rules": host_rules, "source": host_source, "sha256": file_sha256(host_source),
                    "matches": os.path.join(run, "host_matches"), "log": os.path.join(run, "host")}
            if a.solo_no_finish:   # (TEMPORARY, test only: see solo_rules)
                host_rules = host["rules"] = os.path.join(run, "host_rules_solo.rules")
                host["solo_no_finish"] = solo_rules(host_source, host_rules)
            if a.finish_exit is not None:   # (stand-in only: see finish_rules)
                host_rules = host["rules"] = os.path.join(run, "host_rules_finish.rules")
                host["finish_exit"] = finish_rules(host_source, host_rules, a.finish_exit)
            os.makedirs(host["matches"])
            os.makedirs(host["log"])
            host["consoles"] = write_host_beta(os.path.join(state_dir, "beta"), d, pfile)
            # --peer-ident-pass: an ident=pass client (the plugin with a console ticket) gets its virtual address from its
            # pass, the one the front door now names in p2p_host_info (frontend_api.peer_vaddr with a console)
            args += ["--host-rules", host_rules, "--host-matches", host["matches"], "--host-log-dir", host["log"],
                     "--peer-ident-pass"]
            if live_relay:   # live's relay host flags (see --host-plain-relay)
                host["relay_flags"] = ["--host-join-timeout-ms", str(LIVE_JOIN_TIMEOUT_MS),
                                       "--host-kick", environ["DUSK_SESSION_KICK_FILE"]]
                if stub_left:
                    host["relay_flags"] += ["--host-stub-left", environ["DUSK_SESSION_LEFT_FILE"]]
                host["stub_left"] = stub_left
                args += host["relay_flags"]
            renv = dict(environ, DUSK_NETCLOCK_START="2000")
            fenv.update(DUSK_CONSOLE_IDENT="1", DUSK_HOST_MATCHES_DIR=host["matches"], DUSK_HOST_MATCH_ROOM=a.room)
        procs["relay"] = spawn(args, run, renv, os.path.join(run, "relay_console.log"), job)
    fenv.update(kv.split("=", 1) for kv in a.env)
    fd = os.path.join(d, "src", "dusk_server")
    procs["frontdoor"] = spawn([sys.executable, "-B", "-u", os.path.join(fd, "frontdoor.py"), "--port", str(a.port),
                                "--bind", "127.0.0.1", "--upstream", str(upstream), "--upstream-host", stub_host,
                                "--ca-dir", pki, "--cert-dir", os.path.join(d, "frontdoor_pki"), "--log",
                                os.path.join(run, "frontdoor.log")], fd, fenv,
                               os.path.join(run, "frontdoor_console.log"), job)
    state = {"pids": {k: p.pid for k, p in procs.items()}, "python": proc_image(procs["npln_stub"].pid) or sys.executable,
             "port": a.port, "upstream": upstream, "stub_host": stub_host, "web": web, "run": run,
             "ca": os.path.join(pki, "ca.der")}
    if relay:
        state["relay"] = relay
        state["images"] = {"relay": proc_image(procs["relay"].pid)}
    if a.two:
        state["two"] = True
    if a.solo:
        state["solo"] = True
    if host:
        state["host"] = host
    with open(state_path(d), "w") as f:
        json.dump(state, f, indent=1)
    deadline = time.monotonic() + a.wait
    while time.monotonic() < deadline:
        if any(p.poll() is not None for p in procs.values()):
            stop_dir(d)
            last = relay_log_lines(run)[-1:] if host else []
            raise SystemExit("standin: a server ended at start; see %s/*_console.log%s" % (
                run, " (relay.log: %s)" % last[0] if last else ""))
        if port_busy(a.port) and port_busy(upstream, stub_host) and (not relay or udp_taken(relay["port"])):
            break
        time.sleep(0.2)
    else:
        stop_dir(d)
        raise SystemExit("standin: not listening after %d s; see %s" % (a.wait, run))
    log("READY front door 127.0.0.1:%d, stub %s:%d, web http://%s:%d/, logs %s" % (a.port, stub_host, upstream,
                                                                                  stub_host, web, run))
    if relay:
        log("relay 127.0.0.1:%d (UDP) room %s, peer datagrams on; test passes in %s; the port's settings: %s"
            % (relay["port"], relay["room"], relay["passes"], write_game_env(d, state)))
    if host:
        on = [ln for ln in relay_log_lines(run) if "host module on:" in ln]
        log("host: %s; front door match files -> %s; consoles by ticket: %s" % (
            "the relay's Host module is on (rules %s, sha256 %s)" % (os.path.basename(host["source"]),
                                                                    host["sha256"][:16]) if on else
            "WARNING: relay.log has no 'host module on' line yet", host["matches"],
            ", ".join("%s %s" % kv for kv in host["consoles"].items())))
        log("host: relay flags %s" % (
            ("as live: join time-out %d ms, session kick (--host-kick) and stub-left reports (--host-stub-left, stub "
             "DUSK_SESSION_LEFT=1)" % LIVE_JOIN_TIMEOUT_MS) if host.get("stub_left") else
            ("join time-out %d ms and session kick (--host-kick) as live; stub-left reports OFF: this relay build has "
             "no stubend fix (582fec2) - a stub report removing a match's last console would spin its host thread"
             % LIVE_JOIN_TIMEOUT_MS) if host.get("relay_flags") else
            "plain (--host-plain-relay): no join time-out, no session kick, no stub-left"))
        if "finish_exit" in host:
            log("host: --finish-exit (stand-in only, TEMPORARY STAND-IN): the relay reads %s = the rules + `%s` (a "
                "decided phase I-III result gets its 0xbd)" % (host["rules"], host["finish_exit"]))
        if "solo_no_finish" in host:
            log("host: --solo-no-finish (TEMPORARY, test only): the relay reads %s, the rules without their %d "
                "'virtue cull' line(s): no finish pass in phases I-III, the final decides the match"
                % (host["rules"], host["solo_no_finish"]))
    print("set HOS_FORCE_ONLINE=1")
    print("set HOS_NPLN_CA=" + state["ca"], flush=True)
    return procs, state


def stop_dir(d):
    state = read_state(d)
    if not state:
        log("nothing to stop in " + d)
        return
    for name, pid in state["pids"].items():
        if ours(pid, state, name):
            kill(pid)
            log("stopped %s (pid %d)" % (name, pid))
    try:
        os.remove(state_path(d))
    except OSError:
        pass


def cmd_run(a):
    job = KillJob()
    procs, state = start(a, job)
    stop_file = os.path.join(os.path.abspath(a.dir), "STOP")
    try:
        while all(p.poll() is None for p in procs.values()) and not os.path.exists(stop_file):
            time.sleep(0.5)
    except KeyboardInterrupt:
        pass
    finally:
        stop_dir(os.path.abspath(a.dir))
        if os.path.exists(stop_file):
            os.remove(stop_file)


def cmd_status(a):
    d = os.path.abspath(a.dir)
    state = read_state(d)
    if not state:
        log("not running (no %s)" % state_path(d))
        return 1
    for name, pid in state["pids"].items():
        log("%s pid %d: %s" % (name, pid, "running" if ours(pid, state, name) else "gone"))
    log("front door 127.0.0.1:%d listening: %s; logs %s" % (state["port"], port_busy(state["port"]), state["run"]))
    if state.get("host"):
        h = state["host"]
        log("host module: rules %s; match files %s (%d); Host logs %s" % (
            h["rules"], h["matches"], len(match_files(h["matches"])), h["log"]))
    return 0


# ---- the game's own in-game notice and maintenance answer on the running stand-in (test only; nothing unless called).
# They go through the front door source's own server_notice.py (the live module: the same files, the same answers),
# into <run>/state, which the front door re-reads every second. The report reads the run's frontdoor.log.

NOTICE_EVENTS = ("notice_sent", "maintenance_refused", "maintenance_cancelled")
NOTICE_POLL = "RequestGetIngameNotificationsParams"


def _notice_call(d, state, code, *args):
    """runs code with the source's server_notice imported as n, DUSK_STATE_DIR = the run's state dir"""
    src = os.path.join(d, "src", "dusk_server")
    if not os.path.isfile(os.path.join(src, "server_notice.py")):
        raise SystemExit("standin: %s has no server_notice.py (a front door source without the notice)" % src)
    environ = {k: v for k, v in os.environ.items() if not k.startswith("DUSK_")}
    environ["DUSK_STATE_DIR"] = os.path.join(state["run"], "state")
    r = subprocess.run([sys.executable, "-I", "-c", "import sys, json; sys.path.insert(0, sys.argv[1]); "
                        "import server_notice as n; " + code, src] + [str(x) for x in args],
                       capture_output=True, text=True, env=environ, timeout=60, creationflags=NO_WINDOW if WIN else 0)
    if r.returncode:
        raise SystemExit("standin: server_notice: " + (r.stderr.strip().splitlines() or ["failed"])[-1])
    return r.stdout.strip()


def _frontdoor_events(run):
    out = []
    try:
        with open(os.path.join(run, "frontdoor.log"), encoding="utf-8", errors="replace") as f:
            for line in f:
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                if isinstance(e, dict):
                    out.append(e)
    except OSError:
        pass
    return out


def notice_report(run, notice, maint):
    """check lines (PASS / FAIL / INFO, then a total line) for the notice and maintenance of this run"""
    rows = []
    events = _frontdoor_events(run)
    polls = {}
    for e in events:
        if e.get("event") == "frontend_type" and e.get("type") == NOTICE_POLL:
            polls[e.get("peer", "?")] = polls.get(e.get("peer", "?"), 0) + 1
    rows.append(("INFO", "the game's notice polls (%s) per console" % NOTICE_POLL,
                 ", ".join("%s %d" % kv for kv in sorted(polls.items())) or "none yet"))
    if notice:
        seq, since = int(notice.get("seq", 0)), float(notice.get("set_at") or notice.get("start") or 0)
        handed = {}
        for e in events:
            if e.get("event") == "notice_sent" and int(e.get("seq", -1)) == seq:
                handed[e.get("ip") or "?"] = handed.get(e.get("ip") or "?", 0) + 1
        after = {}
        for e in events:
            if e.get("event") == "frontend_type" and e.get("type") == NOTICE_POLL and float(e.get("time", 0)) >= since:
                after[e.get("peer", "?")] = after.get(e.get("peer", "?"), 0) + 1
        for peer in sorted(set(after) | set(handed)):
            ok = handed.get(peer, 0) > 0
            rows.append(("PASS" if ok else "FAIL", "notice seq %d handed to %s" % (seq, peer),
                         "%d time(s), %d poll(s) since it was set" % (handed.get(peer, 0), after.get(peer, 0)) if ok
                         else "%d poll(s) since it was set, none answered with it" % after.get(peer, 0)))
        if not after and not handed:
            rows.append(("INFO", "notice seq %d" % seq, "set; no console has polled since (a game polls every ~30 s)"))
    else:
        rows.append(("INFO", "notice", "none set"))
    refused = {}
    for e in events:
        if e.get("event") == "maintenance_refused":
            key = "%s %s" % (e.get("ip") or "?", e.get("type") or "?")
            refused[key] = refused.get(key, 0) + 1
    if maint:
        rows.append(("PASS" if refused else "INFO", "maintenance on: the game's sign-in / search refused",
                     ", ".join("%s x%d" % kv for kv in sorted(refused.items())) or
                     "no sign-in or search since it was turned on"))
    elif refused:
        rows.append(("INFO", "maintenance (now off) refused earlier", ", ".join("%s x%d" % kv
                                                                                for kv in sorted(refused.items()))))
    for v, what, detail in rows:
        print("%s %s -- %s" % (v, what, detail))
    fails = [w for v, w, _ in rows if v == "FAIL"]
    print("notice report: %d PASS, %d FAIL, %d INFO%s" % (
        sum(v == "PASS" for v, _, _ in rows), len(fails), sum(v == "INFO" for v, _, _ in rows),
        "; first FAIL: " + fails[0] if fails else ""))
    return 1 if fails else 0


def cmd_notice(a):
    """notice --text T [--minutes N] | --clear | --report; maintenance --state on|off | --report"""
    d = os.path.abspath(a.dir)
    state = read_state(d)
    if not state:
        log("not running (no %s)" % state_path(d))
        return 1
    if a.command == "notice" and a.text is not None:
        out = _notice_call(d, state, "t = n.notice_text('custom', sys.argv[2]); m = float(sys.argv[3]); "
                           "print(json.dumps(n.set_notice(t, m or None)))", a.text, a.minutes)
        log("in-game notice set: seq %s, %s min (the game shows it after its next poll)" % (
            json.loads(out)["seq"], a.minutes or "no end"))
    elif a.command == "notice" and a.clear:
        log("in-game notice cleared" if _notice_call(d, state, "print(n.clear_notice())") == "True" else
            "no notice was set")
    elif a.command == "maintenance" and a.state:
        _notice_call(d, state, "n.set_maintenance(sys.argv[2] == 'on', 'stand-in test')", a.state)
        log("maintenance %s: new sign-ins and searches get the front door's maintenance answer" % a.state
            if a.state == "on" else "maintenance off")
    elif not a.report:
        raise SystemExit("standin: notice needs --text, --clear or --report; maintenance --state on|off or --report")
    if a.report:
        cur = json.loads(_notice_call(d, state, "print(json.dumps([n.current_notice(), n.maintenance()]))"))
        return notice_report(state["run"], cur[0], cur[1])
    return 0


def tls_probe(port, ca, sni, alpn=None, request=None):
    ctx = ssl.create_default_context(cadata=open(ca, "rb").read())
    if alpn:
        ctx.set_alpn_protocols(alpn)
    with socket.create_connection(("127.0.0.1", port), timeout=10) as raw:
        with ctx.wrap_socket(raw, server_hostname=sni) as tls:
            out = "TLS %s, certificate for %s verified, ALPN %s" % (tls.version(), sni, tls.selected_alpn_protocol())
            if request:
                tls.sendall(request)
                reply = b""
                while True:
                    chunk = tls.recv(65536)
                    if not chunk:
                        break
                    reply += chunk
                out += ", answer: " + reply.split(b"\r\n", 1)[0].decode("latin1")
            return out


def post_json(port, ca, sni, path, value, src=None, cookie=None, headers_out=None, ticket=None):
    """one HTTPS POST as the game sends it (own connection, JSON body); (status code, parsed JSON answer or None).
    src = the loopback address to connect from (a second console); headers_out (a list) gets the reply headers;
    ticket = a console ticket sent first as the DUSKC1 preface, as dusk_plugin does (the front door's console ident)."""
    body = json.dumps(value).encode()
    extra = b"Cookie: %s\r\n" % cookie.encode() if cookie else b""
    req = (b"POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n%sContent-Length: %d\r\n\r\n"
           % (path.encode(), sni.encode(), extra, len(body)) + body)
    ctx = ssl.create_default_context(cadata=open(ca, "rb").read())
    with socket.create_connection(("127.0.0.1", port), timeout=10,
                                  source_address=(src, 0) if src else None) as raw:
        if ticket:
            raw.sendall(PREFACE + ticket.encode("ascii") + b"\n")
        with ctx.wrap_socket(raw, server_hostname=sni) as tls:
            tls.sendall(req)
            reply = b""
            while True:
                chunk = tls.recv(65536)
                if not chunk:
                    break
                reply += chunk
    head, _, rest = reply.partition(b"\r\n\r\n")
    code = int(head.split(b" ", 2)[1]) if head.startswith(b"HTTP/") else 0
    if headers_out is not None:
        headers_out.extend(tuple(x.strip() for x in line.split(":", 1))
                           for line in head.decode("latin1").split("\r\n")[1:] if ":" in line)
    try:
        return code, json.loads(rest) if rest else None
    except ValueError:
        return code, None


# What the game sends after the NPLN sign-in, in the order of an emulator tester's front door log (first-seen order;
# body shapes as logged by frontdoor.py); test values only.
SIGNIN_HOST, PING_HOST = "phx-redirect-nt.fromsoftware-game.net", "phx-ping-nt.fromsoftware-game.net"
SIGNIN_STEPS = (
    (SIGNIN_HOST, "/redirect", {"login_version": 1, "method": "standin", "platform": "standin", "ticket": "standin"}),
    (SIGNIN_HOST, "/frontend/", {"type": "RequestCreateSessionParams", "value": {
        "login_version": 1, "auth_ticket": {"type": "standin", "value": {"ticket_jwt": "standin", "nickname": "standin"}},
        "pseudo_device_id": "standin", "lang_code": "en", "region": "standin", "redirect_from_addr": "",
        "matching_region_id": 1, "is_new_login": True}}),
    (SIGNIN_HOST, "/frontend/", {"type": "RequestGetPingServerUrlsParams", "value": {}}),
    (SIGNIN_HOST, "/frontend/", {"type": "RequestGetIngameNotificationsParams", "value": {"seq_list": []}}),
    (PING_HOST, "/", {}),
    (SIGNIN_HOST, "/frontend/", {"type": "RequestGetAnnounceMessageListParams", "value": {}}),
    (SIGNIN_HOST, "/frontend/", {"type": "RequestGetPlayerRankParams", "value": {}}),
    (SIGNIN_HOST, "/frontend/", {"type": "RequestCancelMatchingTicketParams", "value": {}}),
)


def check_signin(state):
    """replays SIGNIN_STEPS; True when each gets HTTP 200 and the answer the game expects (redirect / Response<x>)"""
    ok = True
    for host, path, value in SIGNIN_STEPS:
        want = ("Response" + value["type"][len("Request"):]) if "type" in value else None
        try:
            code, answer = post_json(state["port"], state["ca"], host, path, value)
        except (OSError, ssl.SSLError) as e:
            code, answer = 0, "FAILED %s" % e
        if path == "/redirect":
            good = code == 200 and isinstance(answer, dict) and "redirect" in (answer.get("response") or {})
        elif want:
            good = code == 200 and isinstance(answer, dict) and answer.get("type") == want
        else:
            good = code == 200
        ok &= good
        shown = json.dumps(answer)[:160] if not isinstance(answer, str) else answer
        log("signin %-5s %s %s%s: %d %s" % ("ok" if good else "FAIL", host.split(".")[0], path,
                                            " " + value["type"] if want else "", code, shown))
    return ok


def peer_vaddr(secret_file, seed):
    """dusk-relay's PeerAddress(secret, seed) in 198.18.0.0/15, written out here (frontend_api.peer_vaddr); seed = the
    console's IP, or vaddr_seed's "pass:<sha256>" for a console the front door knows by its ticket"""
    with open(secret_file, "rb") as f:
        key = f.read().strip()
    n = int.from_bytes(hmac.new(key, seed.encode(), hashlib.sha256).digest()[:4], "big")
    host = n % (512 * 254)
    return str(ipaddress.ip_address(int(ipaddress.ip_address("198.18.0.0")) + (host // 254) * 256 + host % 254 + 1))


def vaddr_seed(state, ip):
    """what a test console's virtual address is keyed on: its IP; with --host (front door console ident, relay
    --peer-ident-pass) "pass:" + sha256 hex of the test pass of the console on that IP (INSTANCES A / B)"""
    i = next((i for i, inst in enumerate(INSTANCES) if inst[1] == ip), None)
    if state.get("host") and i is not None:
        with open(state["relay"]["passes"]) as f:
            tokens = list(json.load(f).values())
        if i < len(tokens):
            return "pass:" + hashlib.sha256(tokens[i].encode()).hexdigest()
    return ip


def search_open(state, src, ticket=None):
    """a test console from src signs in and starts a search; {cookie, tid, pid} or None (logged). ticket: its
    console ticket, sent as the DUSKC1 preface on each connection (--host: the front door then knows its pass)"""
    hdrs = []
    code, ans = post_json(state["port"], state["ca"], SIGNIN_HOST, "/frontend/", SIGNIN_STEPS[1][2], src=src,
                          headers_out=hdrs, ticket=ticket)
    cookie = next((v.split(";", 1)[0] for k, v in hdrs if k.lower() == "set-cookie"), None)
    pid = ((ans or {}).get("value") or {}).get("player_id") if isinstance(ans, dict) else None
    if code != 200 or not cookie or pid is None:
        log("match FAIL %s: CreateSession %d, no session (DUSK_ONLINE=1 missing?)" % (src, code))
        return None
    code, ans = post_json(state["port"], state["ca"], SIGNIN_HOST, "/frontend/",
                          {"type": "RequestMatchingTicketParams", "value": {}}, src=src, cookie=cookie,
                          ticket=ticket)
    tid = ((ans or {}).get("value") or {}).get("matching_request_id") if isinstance(ans, dict) else None
    if code != 200 or tid is None:
        log("match FAIL %s: MatchingTicket %d %s" % (src, code, json.dumps(ans)[:160]))
        return None
    return {"cookie": cookie, "tid": tid, "pid": pid, "info": None, "ticket": ticket}


def search_poll(state, src, c):
    """one WaitForMatchingTicketResult poll (the front door holds a WAITING answer a few seconds); True if MATCHED"""
    code, ans = post_json(state["port"], state["ca"], SIGNIN_HOST, "/frontend/", {
        "type": "RequestWaitForMatchingTicketResultParams", "value": {"matching_request_id": c["tid"]}},
        src=src, cookie=c["cookie"], ticket=c.get("ticket"))
    v = ((ans or {}).get("value") or {}) if isinstance(ans, dict) else {}
    if v.get("result_type") == "MATCHED":
        c["info"] = bytes(v["body_matched"]["p2p_host_info"])
        c["match"] = v["body_matched"].get("match_id")
    return c["info"] is not None


def decode_host_info(info):
    """the 32-byte p2p_host_info the game takes -> (address, port), or None"""
    if len(info) != 32:
        return None
    ver, size, ip_num, port = struct.unpack_from("<IIIH", info)
    return (str(ipaddress.ip_address(ip_num)), port) if (ver, size) == (1, 0x18) else None


def host_ticket(d, state, src):
    """with --host: the console ticket of the test console on src (INSTANCES A / B), else None"""
    if not state.get("host"):
        return None
    return next((console_ticket(d, i) for i, inst in enumerate(INSTANCES) if inst[1] == src), None)


def match_files(folder):
    """the front door's host match files (m<time>-<id>.match) in folder, oldest first"""
    try:
        names = [n for n in os.listdir(folder) if n.endswith(".match")]
    except OSError:
        return []
    return sorted((os.path.join(folder, n) for n in names), key=os.path.getmtime)


def read_match_file(path):
    """key=value lines of a match file -> dict (the relay host's ReadMatchFile reads the same lines)"""
    with open(path, encoding="utf-8") as f:
        return dict(ln.split("=", 1) for ln in f.read().splitlines() if "=" in ln)


def check_host_match(state, d, wait_s=30):
    """--host: the test consoles with tickets search (A = pass 1 from 127.0.0.1; B = pass 2 from 127.0.0.2 unless the
    matches are solo). True when the relay's Host module is on and each console is MATCHED into a match whose file
    lists its pass the way the relay host compares it (sha256 of the token), the relay room and the match id"""
    h = state.get("host")
    if not h:
        log("host-match FAIL: this stand-in runs without --host")
        return False
    ok = any("host module on:" in ln for ln in relay_log_lines(state["run"]))
    log("host-match %-4s relay.log: the Host module %s" % ("ok" if ok else "FAIL", "is on" if ok else "is not on"))
    with open(state["relay"]["passes"]) as f:
        passes = list(json.load(f).items())
    srcs = [inst[1] for inst in INSTANCES[:1 if state.get("solo") else 2]]
    cons = {}
    for i, src in enumerate(srcs):
        cons[src] = search_open(state, src, console_ticket(d, i))
        if cons[src] is None:
            return False
    end = time.time() + wait_s
    while time.time() < end and any(c["info"] is None for c in cons.values()):
        for src, c in cons.items():
            if c["info"] is None:
                search_poll(state, src, c)
    for i, src in enumerate(srcs):
        c, (name, token) = cons[src], passes[i]
        if c["info"] is None:
            log("host-match FAIL %s (%s): not MATCHED within %d s" % (src, name, wait_s))
            ok = False
            continue
        found = None
        for _ in range(20):   # (the file is written in the same matchmaking step; a short grace all the same)
            found = next(((p, f) for p, f in ((p, read_match_file(p)) for p in match_files(h["matches"]))
                          if f.get("match") == str(c["match"])), None)
            if found:
                break
            time.sleep(0.1)
        want = hashlib.sha256(token.encode()).hexdigest()
        listed = bool(found) and want in found[1].get("passes", "").split(",")
        good = listed and found[1].get("room") == state["relay"]["room"]
        ok &= good
        log("host-match %-4s %s (%s, player %s) match %s: %s" % (
            "ok" if good else "FAIL", src, name, c["pid"], c["match"],
            "no match file names it" if not found else "%s players=%s room=%s, its pass %s" % (
                os.path.basename(found[0]), found[1].get("players"), found[1].get("room"),
                "listed" if listed else "NOT listed")))
    return ok


def check_match(state, d=None, wait_s=20):
    """two test consoles (127.0.0.1, 127.0.0.2) sign in and search; True when both are MATCHED and each one's
    p2p_host_info names the other at port 15500 (the relay's virtual address when the stand-in runs the relay)"""
    cons = {}
    for src in ("127.0.0.1", "127.0.0.2"):
        cons[src] = search_open(state, src, host_ticket(d, state, src) if d else None)
        if cons[src] is None:
            return False
    end = time.time() + wait_s
    while time.time() < end and any(c["info"] is None for c in cons.values()):
        for src, c in cons.items():
            if c["info"] is None:
                search_poll(state, src, c)
    secret = (state.get("relay") or {}).get("secret")
    ok = True
    for src, other in (("127.0.0.1", "127.0.0.2"), ("127.0.0.2", "127.0.0.1")):
        c = cons[src]
        if c["info"] is None:
            log("match FAIL %s: not MATCHED within %d s" % (src, wait_s))
            ok = False
            continue
        got = decode_host_info(c["info"])
        want = (peer_vaddr(secret, vaddr_seed(state, other)) if secret else other, 15500)
        good = got == want
        ok &= good
        log("match %-4s player %s (%s) match %s: p2p_host_info names %s, expected %s:%d (%s)"
            % ("ok" if good else "FAIL", c["pid"], src, c.get("match"), "%s:%d" % got if got else
               "%d bytes" % len(c["info"]), want[0], want[1],
               "relay address of %s" % other if secret else "no relay: real address"))
    return ok


def cmd_search(a):
    """one test console searches from --src until it is matched (e.g. the port's partner in a local match)"""
    state = read_state(os.path.abspath(a.dir))
    if not state:
        raise SystemExit("standin: not running")
    if not a.from_ip.startswith("127."):
        raise SystemExit("standin: --from must be a loopback address")
    c = search_open(state, a.from_ip, host_ticket(os.path.abspath(a.dir), state, a.from_ip))
    if c is None:
        return 1
    secret = (state.get("relay") or {}).get("secret")
    own = peer_vaddr(secret, vaddr_seed(state, a.from_ip)) if secret else a.from_ip
    log("search: player %s from %s (relay address %s) is searching, up to %d s" % (c["pid"], a.from_ip, own, a.wait))
    end = time.time() + a.wait
    while time.time() < end and not os.path.exists(os.path.join(os.path.abspath(a.dir), "STOP")):
        if search_poll(state, a.from_ip, c):
            got = decode_host_info(c["info"])
            log("search: MATCHED, match %s: p2p_host_info names %s" % (
                c.get("match"), "%s:%d" % got if got else "%d bytes" % len(c["info"])))
            return 0
    log("search: not matched within %d s" % a.wait)
    return 1


def cmd_check(a):
    state = read_state(os.path.abspath(a.dir))
    if not state:
        raise SystemExit("standin: not running")
    body = json.dumps({"type": "RequestCreateSessionParams", "value": {}}).encode()
    post = (b"POST / HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n"
            % (PROBE_FS.encode(), len(body)) + body)
    ok = True
    for sni, alpn, req in ((PROBE_FS, None, post), (PROBE_NPLN, ["h2"], None)):
        try:
            log("check %s: %s" % (sni, tls_probe(state["port"], state["ca"], sni, alpn, req)))
        except (OSError, ssl.SSLError) as e:
            ok = False
            log("check %s: FAILED %s" % (sni, e))
    if a.signin:
        ok &= check_signin(state)
    if a.match:
        ok &= check_match(state, os.path.abspath(a.dir))
    if a.host_match:
        ok &= check_host_match(state, os.path.abspath(a.dir))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("command", choices=("start", "run", "stop", "status", "check", "search", "notice", "maintenance"))
    ap.add_argument("--text", help="notice: the in-game notice text (the game's own banner; at most 400 characters)")
    ap.add_argument("--minutes", type=float, default=30.0, help="notice: how long it is in force (0 = no end)")
    ap.add_argument("--clear", action="store_true", help="notice: remove it")
    ap.add_argument("--state", choices=("on", "off"), help="maintenance: on = sign-ins and searches are refused")
    ap.add_argument("--report", action="store_true", help="notice / maintenance: check lines from the run's "
                    "frontdoor.log (polls per console, the notice handed to each, refused requests)")
    ap.add_argument("--dir", default=os.path.join(env.WORK_DIR, "standin"))
    ap.add_argument("--src", default=os.environ.get("AG_STANDIN_SRC"))
    ap.add_argument("--refresh", action="store_true", help="copy --src again")
    ap.add_argument("--extra", help="a folder with front door modules --src lacks (copied into dusk_server/)")
    ap.add_argument("--env", action="append", default=[], metavar="NAME=VALUE", help="front door setting (repeat)")
    ap.add_argument("--port", type=int, help="front door port (default 18443, where the game connects; 28443 with "
                    "--beside)")
    ap.add_argument("--beside", action="store_true", help="a stand-in beside the game's for python tests: front door "
                    "28443, stub 127.0.0.10, relay from 27040 (unless set)")
    ap.add_argument("--solo", action="store_true", help="matchmaking forms one-player matches")
    ap.add_argument("--two", action="store_true", help="two port instances on this PC (needs the relay): matches of "
                    "exactly 2, game_env_A.cmd (127.0.0.1) and game_env_B.cmd (127.0.0.2)")
    ap.add_argument("--wait", type=int, default=30, help="start: seconds to wait for the servers; search: for a match")
    ap.add_argument("--from", dest="from_ip", default="127.0.0.2", help="search: the test console's loopback address")
    ap.add_argument("--relay", metavar="EXE", help="also run a copy of this dusk-relay.exe (Host channel + peer "
                    "datagrams; default AG_STANDIN_RELAY, or the copy already in <dir>/relay)")
    ap.add_argument("--relay-port", type=int, help="relay UDP port (first free from here; default 27030, 27040 "
                    "with --beside)")
    ap.add_argument("--room", default="standin", help="the relay room (the share's /<room>)")
    ap.add_argument("--passes", type=int, default=2, help="test passes the relay accepts (standin1, standin2 ...)")
    ap.add_argument("--stub-host", help="the stub's address (default 127.0.0.1; 127.0.0.9 with the relay)")
    ap.add_argument("--signin", action="store_true", help="check: also replay the game's requests after sign-in "
                    "(adds a test player to the front door's state: use a stand-in the game does not use)")
    ap.add_argument("--match", action="store_true", help="check: two test consoles (127.0.0.1, 127.0.0.2) search "
                    "and must be matched with each other's (relay) address (same warning as --signin)")
    ap.add_argument("--host", metavar="RULES", nargs="?", const="live", help="the relay's Host module answers the "
                    "joins with this rules file (the live chain: front door match files -> relay host; needs the relay; "
                    "off unless given); --host alone: the local copy of the live rules ($AG_STANDIN_RULES, else the "
                    "path in <WORK_DIR>/standin_rules.txt; same as --host live; put the command before a bare --host)")
    ap.add_argument("--solo-no-finish", action="store_true", help="with --solo --host (TEMPORARY, test only): the relay "
                    "reads a copy of the rules without their `virtue cull` lines, so a one-player match is not decided "
                    "at phase I (the finish pass) and plays on to the final")
    ap.add_argument("--finish-exit", metavar="S", nargs="?", const=12.0, type=float, help="with --host (stand-in only, "
                    "TEMPORARY STAND-IN): the rules + `virtue finish exit S` (default 12): a console whose phase result "
                    "in phases I-III was decided (the finish pass) gets its match result 0xbd S s later; needs the H3 "
                    "relay-pair build (dusk-relay 582fec2 + core b4cc7a1 + that line)")
    ap.add_argument("--host-plain-relay", action="store_true", help="with --host: the relay WITHOUT live's host flags "
                    "(--host-join-timeout-ms 60000, --host-kick, --host-stub-left + the stub's DUSK_SESSION_LEFT=1), "
                    "as the stand-in ran them before 2026-12-05")
    ap.add_argument("--host-match", action="store_true", help="check (with --host): the test consoles with tickets "
                    "search; each one's match file must list its pass (same warning as --signin)")
    a = ap.parse_args()
    if a.port is None:
        a.port = 28443 if a.beside else 18443
    if a.relay_port is None:
        a.relay_port = 27040 if a.beside else 27030
    if a.beside and not a.stub_host:
        a.stub_host = "127.0.0.10"
    if a.two and a.solo:
        raise SystemExit("standin: --two and --solo exclude each other")
    if a.two:
        a.passes = max(a.passes, 2)
    if a.command == "start":
        start(a)
    elif a.command == "run":
        cmd_run(a)
    elif a.command == "stop":
        stop_dir(os.path.abspath(a.dir))
    elif a.command == "status":
        return cmd_status(a)
    elif a.command == "check":
        return cmd_check(a)
    elif a.command == "search":
        return cmd_search(a)
    elif a.command in ("notice", "maintenance"):
        return cmd_notice(a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
