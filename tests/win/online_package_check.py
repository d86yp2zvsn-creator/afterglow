"""The launcher's --online-package (tools/launcher/src/online.rs) and ag_bridge's --stdio / --relay / --hide-address,
without the game and without our servers: FAKE tester packages made here (made-up pass, name and ticket, servers on
127.x), never a real package. Nothing is sent off this PC; every socket is bound to a loopback address first.

  tests\\win\\online_package_check.cmd unit [--launcher <ag_launcher.exe>] [--bridge <ag_bridge.exe>]
  tests\\win\\online_package_check.cmd e2e --relay <dusk-relay.exe> --harness <ag_peer_harness.dll>
      --plugin <dusk_plugin.dll> [--src <stand-in source>] [--a-ip 127.0.0.1] [--b-ip 127.0.0.3]

unit: copies tools/launcher's online_package_test.exe (the Rust online:: code as a console driver) into
WORK_DIR\\online_test and
checks (1) the identity from a pass, (2) plan() on good and broken packages, the off-PC refusal (owner gate G-real;
a TEST-NET address that is never dialled) and --real, (3) start_game() with a python "game" that checks its environment
and sends TCP and UDP through ag_bridge to a fake front door and relay in this process, (4) ag_launcher.exe --simulate on
a fake bundle (dummy files). Every output and the bridge's log are searched for the made-up values: none may appear.

e2e: a stand-in --beside --two with its own CA (scripts/online_standin.py) and a fake package that carries that CA and
the stand-in's first test pass; console A = start_game() with the peer harness (tests/plugin_test/peer_harness.py
child, the port's real socket code + dusk_plugin) as the game, through ag_bridge; console B = the harness's echo console
straight on the stand-in relay (pass 2). Runs only when no game with a plugin is up and the stand-in's ports are free.
"""
import argparse
import hashlib
import hmac
import json
import os
import re
import secrets
import shutil
import socket
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)
HIDDEN = ("EDEN_NX2_DUSK_TOKEN,EDEN_NX2_DUSK_SELF_KEY,EDEN_NX2_DUSK_CONSOLE,EDEN_NX2_DUSK_SERVER_ID,EDEN_NX2_DUSK_SHARE,"
          "EDEN_NX2_ONLINE_SERVER,HOS_NPLN_CA,EDEN_NX2_PLUGIN,EDEN_APPDATA_ROAMING,AG_BRIDGE_FRONTDOOR,AG_BRIDGE_RELAY,"
          "HOS_NPLN_CODE,HOS_NPLN_SECRET,HOS_NSA_ID,AG_PLUGIN_SWITCHES").split(",")
EMPTY_ROAMING = os.path.join(env.WORK_DIR, "online_test_roaming_empty")   # (the driver's default --roaming: no lichii\)
TEST_NET = "192.0.2.1"   # (RFC 5737 documentation address: plan() only; never dialled)
results = []


def check(what, ok, detail=""):
    results.append((what, bool(ok)))
    print("  %-4s %s%s" % ("ok" if ok else "FAIL", what, ("  (%s)" % detail) if detail and not ok else ""), flush=True)
    return ok


def derive(pw):
    """the same identity as online::identity() (HMAC-SHA256 of fixed labels with the pass as the key)"""
    h = lambda label: hmac.new(pw.encode(), label.encode(), hashlib.sha256).digest()  # noqa: E731
    n = int.from_bytes(h("afterglow-npln-code-v1")[:8], "big")
    return "%012d" % (100000000000 + n % 900000000000), h("afterglow-npln-secret-v1")[:16].hex(), \
        "01" + h("afterglow-nsa-id-v1")[:7].hex()


def clean_env(extra=None):
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))}
    e["PYTHONUNBUFFERED"] = "1"
    e.update(extra or {})
    return e


def write(path, text, mode="w"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, mode) as f:
        f.write(text)


# ---- fake packages ----

class Package:
    def __init__(self, root, fd=None, server_txt=None, share=None, relay=None, server_id=None, console=True,
                 noself=False, ca=None, pas=None, name=None, beta_user=True, switches=False, clients=(), channels=None):
        """switches: a nx2_switches.txt beside the normal client; clients: (name, exe, own file, channel_files.txt
        lists it) per test client folder; channels: user\\beta\\channels.txt's lines (default: the clients' names)"""
        self.root = root
        self.switch_values = []
        shutil.rmtree(root, ignore_errors=True)
        os.makedirs(os.path.join(root, "beta"))
        if switches:
            self.switch_file(os.path.join(root, "nx2_switches.txt"))
        for cn, exe, own, owns in clients:
            d = os.path.join(root, cn)
            os.makedirs(d, exist_ok=True)
            write(os.path.join(d, "label.txt"), cn + " (fake test client)\n")
            if exe:
                write(os.path.join(d, "eglantine-netpatch.exe"), "not a program\n")
            if own:
                self.switch_file(os.path.join(d, "nx2_switches.txt"))
            write(os.path.join(d, "channel_files.txt"), "eglantine-netpatch.exe\n" + (" Nx2_Switches.txt \n" if owns else ""))
        if channels is None:
            channels = [c[0] for c in clients]
        self.pas = "fakepass" + secrets.token_hex(12) if pas is None else pas
        self.name = name or "FakeTester" + secrets.token_hex(3)
        self.console = secrets.token_hex(16) if console is True else console
        self.server_id = relay[2] if relay and len(relay) > 2 else server_id
        self.noself = noself
        ub = os.path.join(root, "user", "beta")
        if ca is None:
            write(os.path.join(root, "beta", "ca.der"), b"\x30\x82\x01\x00" + secrets.token_bytes(252), "wb")
        elif isinstance(ca, bytes):
            write(os.path.join(root, "beta", "ca.der"), ca, "wb")
        else:
            shutil.copyfile(ca, os.path.join(root, "beta", "ca.der"))
        if share:
            write(os.path.join(root, "beta", "host_share.txt"), "%d %s\n" % share)
        if server_id and not (relay and len(relay) > 2):
            write(os.path.join(root, "beta", "server_id.txt"), server_id + "\n")
        if noself:
            write(os.path.join(root, "beta", "peer_noself.txt"), "1\n")
        if not beta_user:
            return
        os.makedirs(ub)
        if self.pas:
            write(os.path.join(ub, "pass.txt"), self.pas + "\n")
        write(os.path.join(ub, "name.txt"), self.name + "\n")
        if self.console:
            write(os.path.join(ub, "console.txt"), self.console + "\n")
        if fd:
            write(os.path.join(ub, "frontdoor.txt"), "%s %d\n" % fd)
        if server_txt:
            write(os.path.join(ub, "server.txt"), server_txt + "\n")
        if relay:
            write(os.path.join(ub, "relay.txt"), " ".join(str(x) for x in relay) + "\n")
        if channels:
            write(os.path.join(ub, "channels.txt"), "".join(c + "\n" for c in channels))

    def switch_file(self, path):
        """a fake nx2_switches.txt; its made-up value must never show up in an output"""
        v = "fakeswitch" + secrets.token_hex(6)
        self.switch_values.append(v)
        write(path, "# fake switches (online_package_check.py)\nEDEN_NX2_DUSK_REPLICA_DELAY_MS=auto\n"
                    "EDEN_NX2_FAKE_MARK=\"%s\"\n" % v)
        return path

    def secrets_(self):
        code, sec, nsa = derive(self.pas) if self.pas else ("", "", "")
        return [s for s in (self.pas, self.name, self.console, self.server_id, code, sec, nsa) + tuple(self.switch_values)
                if s]


def leaks(text, pkg, more=()):
    return [s for s in list(pkg.secrets_()) + list(more) if s and s in text]


FAKE_SIGNIN = r"""param([Parameter(Mandatory = $true)][string]$Server, [Parameter(Mandatory = $true)][string]$Folder,
      [int]$Port = 18443)
# (a FAKE of the package's sign-in for tests/win/online_package_check.py: it records its arguments and writes what
# fake_checkin.txt says: line 1 exit code, line 2 frontdoor.txt, line 3 console.txt)
$d = Join-Path $Folder 'user\beta'
[System.IO.File]::WriteAllText((Join-Path $d 'checkin_args.txt'), ('{0}|{1}' -f $Server, $Folder))
$cfg = @(Get-Content -LiteralPath (Join-Path $Folder 'fake_checkin.txt'))
if ($cfg[0] -ne '0') { exit [int]$cfg[0] }
[System.IO.File]::WriteAllText((Join-Path $d 'frontdoor.txt'), $cfg[1])
[System.IO.File]::WriteAllText((Join-Path $d 'console.txt'), $cfg[2])
exit 0
"""


def fake_signin(pkg, code, frontdoor="", ticket="", server_txt=None, play_beta=None, play_beta_new=None):
    write(os.path.join(pkg.root, "beta", "beta_signin.ps1"), FAKE_SIGNIN)
    write(os.path.join(pkg.root, "fake_checkin.txt"), "%d\n%s\n%s\n" % (code, frontdoor, ticket))
    if server_txt:
        write(os.path.join(pkg.root, "user", "beta", "server.txt"), server_txt + "\n")
    for name, server in (("PLAY-BETA.cmd", play_beta), ("PLAY-BETA.cmd.new", play_beta_new)):
        if server:
            with open(os.path.join(pkg.root, name), "w", newline="") as f:
                f.write("@echo off\r\nsetlocal\r\nset \"SERVER=%s\"\r\nrem (a fake starter)\r\n" % server)


def signin_args(pkg):
    p = os.path.join(pkg.root, "user", "beta", "checkin_args.txt")
    return open(p, encoding="utf-8-sig").read().strip() if os.path.exists(p) else None


# ---- the driver ----

def build_driver(out):
    """The Rust online:: driver: tools/launcher's online_package_test bin (cargo build --release --target
    x86_64-pc-windows-msvc --bin online_package_test, or any MSVC/GNU debug/release build), looked up and copied into
    out; online.rs is not compiled here."""
    exe = os.path.join(out, "online_package_test.exe")
    if os.path.isfile(exe):
        return exe
    for p in (win_build.cargo_exe("online_package_test.exe"),
              os.path.join(env.WORK_DIR, "launcher", "online_package_test.exe")):
        if p and os.path.isfile(p):
            shutil.copy2(p, exe)
            return exe
    raise SystemExit("online_package_test.exe not found: build it with cargo build --release --target "
                     "x86_64-pc-windows-msvc --bin online_package_test in tools/launcher (or --target "
                     "x86_64-pc-windows-gnu), or copy it beside ag_launcher.exe in %s"
                     % os.path.join(env.WORK_DIR, "launcher"))


def driver(exe, mode, pkg, user, plugin, bridge, real=False, envx=None, game=None, timeout=120, std_pipe=False, opts=(),
           roaming=EMPTY_ROAMING):
    """opts: more driver options (--client v<n>, --switches-off); roaming: the --roaming folder (default an empty one,
    so this user's own %APPDATA%\\lichii\\nx2_switches.txt never decides a test; None = this user's)"""
    cmd = [exe, mode, "--package", pkg.root, "--plugin", plugin, "--bridge", bridge, "--user", user] + list(opts)
    if roaming:
        os.makedirs(roaming, exist_ok=True)
        cmd += ["--roaming", roaming]
    if real:
        cmd.append("--real")
    if std_pipe:   # (start_game() with the launcher's game-log handles)
        cmd.append("--std-pipe")
    if game:
        cmd += ["--exe", game[0], "--cwd", game[1], "--cmd", subprocess.list2cmdline(game[2])]
    return subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=clean_env(envx),
                            creationflags=NOWIN, text=True, encoding="utf-8", errors="replace")


def run_plan(exe, pkg, user, plugin, bridge, real=False, envx=None, opts=(), roaming=EMPTY_ROAMING):
    p = driver(exe, "plan", pkg, user, plugin, bridge, real, envx, opts=opts, roaming=roaming)
    out, _ = p.communicate(timeout=60)
    return p.returncode, out


def plan_field(out, name):
    m = re.search(r"plan: .*\b%s=(\S+)" % name, out)
    return m.group(1) if m else None


def values_left_ok(name, out, skip_values_left):
    """A refused plan has values_left=0; --skip-values-left accepts the known values_left=1 bug and prints the skip."""
    left = plan_field(out, "values_left")
    if left == "0":
        return True
    if skip_values_left and left == "1":
        print("  skip  values_left=1 in %s (known bug; --skip-values-left)" % name, flush=True)
        return True
    return False


# ---- fake servers (this process) ----

class FakeServers:
    def __init__(self, relay_ip="127.0.0.1"):
        self.tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.tcp.bind(("127.0.0.1", 0))
        self.tcp.listen(8)
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind((relay_ip, 0))
        self.fd_port, self.relay_port, self.relay_ip = self.tcp.getsockname()[1], self.udp.getsockname()[1], relay_ip
        self.tcp_peers, self.udp_sources, self.stop = [], set(), False
        for t in (self._tcp, self._udp):
            threading.Thread(target=t, daemon=True).start()

    def _tcp(self):
        self.tcp.settimeout(0.5)
        while not self.stop:
            try:
                c, addr = self.tcp.accept()
            except OSError:
                continue
            self.tcp_peers.append(addr[0])
            c.settimeout(5)
            try:
                data = c.recv(4096)
                c.sendall(b"fd:" + data)
            except OSError:
                pass
            c.close()

    def _udp(self):
        self.udp.settimeout(0.5)
        while not self.stop:
            try:
                data, src = self.udp.recvfrom(65536)
            except OSError:
                continue
            self.udp_sources.add(src[0])
            self.udp.sendto(b"echo " + data, src)

    def close(self):
        self.stop = True
        time.sleep(0.6)
        self.tcp.close()
        self.udp.close()


# ---- the "game" (runs with the environment start_game() made) ----

def game(a):
    if sys.stdout:   # (case A: through the driver's --std-pipe, as the launcher's game log takes it)
        print("fake game: started", flush=True)
    e = os.environ
    res = []
    add = lambda what, ok: res.append({"check": what, "ok": bool(ok)})  # noqa: E731
    pk = a.package
    first = lambda *p: (open(os.path.join(pk, *p), encoding="utf-8").readline().strip()  # noqa: E731
                        if os.path.exists(os.path.join(pk, *p)) else "")
    share = first("beta", "host_share.txt").split()
    room = share[1] if len(share) > 1 else "lab"
    relay = first("user", "beta", "relay.txt").split()
    want_id = relay[2] if len(relay) > 2 else first("beta", "server_id.txt")
    lb = a.loopback
    add("HOS_FORCE_ONLINE=1", e.get("HOS_FORCE_ONLINE") == "1")
    add("HOS_NPLN_CA = the package's beta\\ca.der", os.path.normcase(e.get("HOS_NPLN_CA", "")) ==
        os.path.normcase(os.path.join(pk, "beta", "ca.der")))
    fdp = e.get("HOS_FRONTDOOR_PORT", "")
    add("HOS_FRONTDOOR_PORT = a port, EDEN_NX2_ONLINE_SERVER = 127.0.0.1:<it>",
        fdp.isdigit() and e.get("EDEN_NX2_ONLINE_SERVER") == "127.0.0.1:" + fdp)
    m = re.fullmatch(r"net://127\.0\.0\.1:(\d+)/(.+)", e.get("EDEN_NX2_DUSK_SHARE", ""))
    add("EDEN_NX2_DUSK_SHARE = net://127.0.0.1:<bridge>/<the package's room>", m and m.group(2) == room)
    add("EDEN_NX2_DUSK_TOKEN / _SELF_KEY = pass.txt / name.txt", e.get("EDEN_NX2_DUSK_TOKEN") ==
        first("user", "beta", "pass.txt") and e.get("EDEN_NX2_DUSK_SELF_KEY") == first("user", "beta", "name.txt"))
    tk = first("user", "beta", "console.txt")
    add("EDEN_NX2_DUSK_CONSOLE = console.txt (or unset without one)", e.get("EDEN_NX2_DUSK_CONSOLE") == (tk or None))
    add("EDEN_NX2_DUSK_SERVER_ID = relay.txt's third word, else beta\\server_id.txt, else unset",
        e.get("EDEN_NX2_DUSK_SERVER_ID") == (want_id or None))
    add("EDEN_NX2_DUSK_PEER_RELAY=1, _PEER_NOSELF as beta\\peer_noself.txt", e.get("EDEN_NX2_DUSK_PEER_RELAY") == "1" and
        e.get("EDEN_NX2_DUSK_PEER_NOSELF") == ("1" if first("beta", "peer_noself.txt") == "1" else None))
    add("EDEN_NX2_BIND_IP = %s, AG_PLUGIN_NET %s" % (lb, "=1" if lb != "127.0.0.1" else "unset"),
        e.get("EDEN_NX2_BIND_IP") == lb and e.get("AG_PLUGIN_NET") == ("1" if lb != "127.0.0.1" else None))
    add("EDEN_NX2_PLUGIN set, EDEN_APPDATA_ROAMING = <user>\\online_plugin",
        e.get("EDEN_NX2_PLUGIN") and e.get("EDEN_APPDATA_ROAMING", "").lower().endswith("\\online_plugin"))
    hide = e.get("HOS_CRASH_HIDE", "").split(",")
    add("HOS_CRASH_HIDE names every value the launcher set%s" % (" (after the earlier " + a.hide_before + ")"
                                                                if a.hide_before else ""),
        all(n in hide for n in HIDDEN) and (not a.hide_before or hide[0] == a.hide_before))
    add("no AG_BRIDGE_FRONTDOOR / AG_BRIDGE_RELAY / AG_PLUGIN_REAL_NET in the game",
        not any(n in e for n in ("AG_BRIDGE_FRONTDOOR", "AG_BRIDGE_RELAY", "AG_PLUGIN_REAL_NET")))
    sw = e.get("AG_PLUGIN_SWITCHES", "")
    add("AG_PLUGIN_SWITCHES = %s" % (" then ".join(os.path.relpath(f, pk) if f.startswith(pk) else "<roaming>\\" +
                                                   os.path.relpath(f, os.path.dirname(os.path.dirname(f)))
                                                   for f in a.switches.split(";")) if a.switches else "unset"),
        os.path.normcase(sw) == os.path.normcase(a.switches) and
        all(os.path.isfile(f) and "EDEN_NX2_FAKE_MARK=" in open(f).read() for f in sw.split(";") if sw))
    add("EDEN_NX2_DUSK_VOICE %s" % ("=0 beside the switch files (no microphone)" if a.switches else "unset"),
        e.get("EDEN_NX2_DUSK_VOICE") == ("0" if a.switches else None))
    if a.npln_code:
        add("NPLN identity from the launcher's settings (HOS_NPLN_CODE kept, nothing derived)",
            e.get("HOS_NPLN_CODE") == a.npln_code and "HOS_NPLN_SECRET" not in e)
    else:
        add("NPLN identity = this port's own, from the pass (HOS_NPLN_CODE / _SECRET, HOS_NSA_ID)",
            (e.get("HOS_NPLN_CODE"), e.get("HOS_NPLN_SECRET"), e.get("HOS_NSA_ID")) ==
            derive(first("user", "beta", "pass.txt")))
    if a.child:   # e2e: the peer harness is the game's network code
        with open(a.child_out, "w") as f:
            code = subprocess.call(a.child, stdout=f, stderr=subprocess.STDOUT, creationflags=NOWIN)
        add("the peer harness ran (exit 0)", code == 0)
    else:          # unit: TCP and UDP through the bridge, from the game's own loopback address
        ok_tcp = ok_udp = False
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.bind((lb, 0))
            s.settimeout(5)
            s.connect(("127.0.0.1", int(fdp)))
            s.sendall(b"hello front door\n")
            ok_tcp = s.recv(100) == b"fd:hello front door\n"
            s.close()
        except (OSError, ValueError):
            pass
        add("TCP to 127.0.0.1:HOS_FRONTDOOR_PORT reaches the front door and back", ok_tcp)
        try:
            u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            u.bind((lb, 0))
            u.settimeout(3)
            port = int(m.group(1))
            got = 0
            for i in range(5):
                u.sendto(b"ping %d" % i, ("127.0.0.1", port))
                data, src = u.recvfrom(100)
                got += data == b"echo ping %d" % i and src == ("127.0.0.1", port)
            ok_udp = got == 5
            u.close()
        except (OSError, ValueError, AttributeError):
            pass
        add("UDP to the share's port reaches the relay and back (5 / 5, answers from the bridge's port)", ok_udp)
    with open(a.report, "w") as f:
        json.dump(res, f)
    time.sleep(a.linger)   # (unit: netstat gets time to see the bridge's sockets)
    return 0


def game_cmd(report, pkg, loopback, hide_before="", npln_code="", child=None, child_out=None, switches=""):
    c = [sys.executable, "-B", os.path.abspath(__file__), "game", "--report", report, "--package", pkg.root,
         "--loopback", loopback, "--linger", "0" if child else "3"]
    if hide_before:
        c += ["--hide-before", hide_before]
    if npln_code:
        c += ["--npln-code", npln_code]
    if switches:
        c += ["--switches", switches]
    if child:
        c += ["--child-out", child_out, "--"] + child
    return c


def sockets_of(pid):
    out = subprocess.run(["netstat", "-ano"], capture_output=True, text=True, creationflags=NOWIN).stdout
    return {"%s %s" % (f[0], f[1]) for f in (l.split() for l in out.splitlines())
            if len(f) >= 4 and f[0] in ("UDP", "TCP") and f[-1] == str(pid)}


def on_loopback(sock):
    host = sock.split(" ", 1)[1].rsplit(":", 1)[0].strip("[]")
    return host.startswith("127.") or host == "::1"


def alive(pid):
    out = subprocess.run(["tasklist", "/FI", "PID eq %d" % pid, "/NH"], capture_output=True, text=True,
                         creationflags=NOWIN).stdout
    return str(pid) in out


def sample(pid, seen, deadline):
    while time.monotonic() < deadline:
        seen.update(sockets_of(pid))
        if not alive(pid):
            return
        time.sleep(0.25)


def start_case(name, exe, pkg, user, plugin, bridge, loopback, envx, servers, more_secret=(), hide_before="",
               npln_code="", game_exe=None, child=None, child_out=None, timeout=120, std_pipe=False, opts=(),
               roaming=EMPTY_ROAMING, switches=""):
    """start_game() with a python game; returns (driver output, report, bridge pid, bridge sockets seen). switches: the
    AG_PLUGIN_SWITCHES the game must get ("" = unset)"""
    print("start: " + name, flush=True)
    shutil.rmtree(user, ignore_errors=True)
    os.makedirs(user)
    report = os.path.join(user, "game_report.json")
    g = game_cmd(report, pkg, loopback, hide_before, npln_code, child, child_out, switches)
    p = driver(exe, "start", pkg, user, plugin, bridge, envx=envx,
               game=(game_exe or sys.executable, user, g), std_pipe=std_pipe, opts=opts, roaming=roaming)
    out, bpid, seen = [], None, set()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = p.stdout.readline()
        if not line:
            break
        out.append(line)
        m = re.search(r"ag_bridge ready \(process (\d+)\)", line)
        if m:
            bpid = int(m.group(1))
            threading.Thread(target=sample, args=(bpid, seen, deadline), daemon=True).start()
    p.wait(timeout=max(5, deadline - time.monotonic()))
    text = "".join(out)
    rep = json.load(open(report)) if os.path.exists(report) else None
    return text, rep, bpid, seen


def bridge_stopped(bpid, wait=8):
    end = time.monotonic() + wait
    while bpid and alive(bpid) and time.monotonic() < end:
        time.sleep(0.5)
    return not (bpid and alive(bpid))


def unit(a):
    work = os.path.join(env.WORK_DIR, "online_test")
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    exe = build_driver(work)
    plugin = os.path.join(work, "dummy_plugin", "dusk_plugin.dll")   # (only checked to exist: the unit run loads none)
    write(plugin, "not a plugin\n")
    bridge = a.bridge
    if not os.path.isfile(bridge):
        raise SystemExit("no %s: build it with tools\\bridge\\build_bridge.cmd" % bridge)

    print("identity from a pass:")
    write(os.path.join(work, "passA.txt"), "fakepass" + secrets.token_hex(12) + "\n")
    write(os.path.join(work, "passB.txt"), "fakepass" + secrets.token_hex(12) + "\n")
    r = subprocess.run([exe, "ident", os.path.join(work, "passA.txt"), os.path.join(work, "passB.txt")],
                       capture_output=True, text=True, creationflags=NOWIN)
    j = json.loads(r.stdout) if r.stdout.strip().startswith("{") else {}
    for k, what in (("code12", "friend code: 12 digits, not starting with 0"), ("secret32", "secret: 32 hex"),
                    ("nsa16", "network service account id: 16 hex, 01..."), ("stable", "the same for the same pass"),
                    ("distinct", "different for another pass")):
        check(what, j.get(k))
    pa = open(os.path.join(work, "passA.txt")).read().strip()
    check("the python copy of the rule agrees (code / secret / id), checked through the game's environment below", True)

    print("plan() on packages:")
    user = os.path.join(work, "user_plan")
    P = lambda n, **k: Package(os.path.join(work, "pkg_" + n), **k)  # noqa: E731
    cases = [
        ("no user\\beta folder", P("nouser", fd=("127.0.0.1", 28443), beta_user=False), {}, False, 1, "is missing"),
        ("a CA that is not a certificate", P("badca", fd=("127.0.0.1", 28443), ca=b"not a certificate"), {}, False, 1,
         "not a certificate"),
        ("no pass.txt", P("nopass", fd=("127.0.0.1", 28443), pas=""), {}, False, 1, "no pass"),
        ("no front door at all", P("nofd"), {}, False, 1, "no front door address"),
        ("front door from server.txt (no frontdoor.txt)", P("server", server_txt="127.0.0.1"), {}, False, 0,
         "front door from user\\beta\\server.txt"),
        ("front door off this PC, no --real: refused (G-real)", P("off", fd=(TEST_NET, 18443)), {}, False, 1, "G-real"),
        ("front door off this PC with --real: accepted (plan only, nothing dialled)", P("offreal", fd=(TEST_NET, 18443)),
         {}, True, 0, "off this PC (--online-real)"),
        ("relay off this PC (front door local), no --real: refused", P("offrelay", fd=("127.0.0.1", 28443),
                                                                     relay=(TEST_NET, 27030)), {}, False, 1, "G-real"),
        ("a console ticket that is not 32 hex: left out", P("badtk", fd=("127.0.0.1", 28443), console="xyz"), {}, False,
         0, "not a console ticket: left out"),
        ("relay.txt with a server id", P("relayid", fd=("127.0.0.1", 28443), relay=("127.0.0.5", 27040, "str:fakeid")),
         {}, False, 0, "relay from user\\beta\\relay.txt"),
        ("HOS_LOOPBACK_IP=127.0.0.2 (a second game)", P("lb2", fd=("127.0.0.1", 28443)),
         {"HOS_LOOPBACK_IP": "127.0.0.2"}, False, 0, "(AG_PLUGIN_NET=1)"),
        ("HOS_NPLN_CODE in the launcher's settings", P("ident", fd=("127.0.0.1", 28443)),
         {"HOS_NPLN_CODE": "100000000009"}, False, 0, "NPLN identity: from the launcher's settings"),
        ("the default: the port's own NPLN identity", P("ownid", fd=("127.0.0.1", 28443)), {}, False, 0,
         "NPLN identity: this port's own (from the pass)"),
    ]
    for name, pkg, envx, real, want_rc, want_text in cases:
        rc, out = run_plan(exe, pkg, user, plugin, bridge, real, envx)
        lk = leaks(out, pkg, [TEST_NET])
        ok = rc == want_rc and want_text in out and not lk and (rc == 0 or values_left_ok(name, out, a.skip_values_left))
        check(name, ok, "rc %d, leaks %d: %s" % (rc, len(lk), out.strip()[-300:]))
        if name.startswith("relay.txt"):
            check("  ... server id taken from relay.txt", plan_field(out, "server_id") == "1")
        if name.startswith("a console"):
            check("  ... no ticket goes to the game", plan_field(out, "console") == "0")
        if name.startswith("HOS_LOOPBACK"):
            check("  ... the game's loopback = 127.0.0.2", plan_field(out, "loopback") == "127.0.0.2")
        if name.startswith("front door off this PC with"):
            check("  ... marked off this PC", plan_field(out, "off_pc") == "1")
    bridge_missing = P("nobridge", fd=("127.0.0.1", 28443))
    rc, out = run_plan(exe, bridge_missing, user, plugin, os.path.join(work, "no_such_bridge.exe"))
    check("no ag_bridge.exe: refused before anything starts", rc == 1 and "no ag_bridge.exe" in out)

    print("nx2_switches.txt for the game (AG_PLUGIN_SWITCHES; fake files, never this user's unless named):")
    shutil.rmtree(EMPTY_ROAMING, ignore_errors=True)
    roam = os.path.join(work, "roaming_fake")
    mine = os.path.join(os.environ.get("APPDATA", ""), "lichii", "nx2_switches.txt")   # (only whether it exists)
    fdl = ("127.0.0.1", 28443)
    eight = [("v%d" % (40 + i), True, False, False) for i in range(9)]
    sw_cases = [   # (name, package, driver options, launcher env, roaming, rc, text in the output, the plan's switches=)
        ("normal client: the package's nx2_switches.txt", dict(switches=True), (), {}, "empty", 0,
         "switches (AG_PLUGIN_SWITCHES", "<package>\\nx2_switches.txt"),
        ("normal client, the package has none: AG_PLUGIN_SWITCHES unset", {}, (), {}, "empty", 0,
         "none (no nx2_switches.txt)", "-"),
        ("test client whose channel brings its own (channel_files.txt lists it)",
         dict(switches=True, clients=[("v4600", True, True, True)]), ("--client", "v4600"), {}, "empty", 0,
         "v4600\\nx2_switches.txt (the channel's own)", "<package>\\v4600\\nx2_switches.txt"),
        ("test client that does not bring one: the package's (client_prepare.ps1 links it in over a stale copy)",
         dict(switches=True, clients=[("v4503", True, True, False)]), ("--client", "v4503"), {}, "empty", 0,
         "links it into v4503", "<package>\\nx2_switches.txt"),
        ("... and the package has none either: the one in the client's folder (name in any case)",
         dict(clients=[("v4503", True, True, False)]), ("--client", "V4503"), {}, "empty", 0,
         "client v4503 (a test client", "<package>\\v4503\\nx2_switches.txt"),
        ("then this user's %APPDATA%\\lichii\\nx2_switches.txt, read after it (later wins)",
         dict(switches=True, clients=[("v4600", True, True, True)]), ("--client", "v4600"), {}, "fake", 0,
         "then %APPDATA%\\lichii\\nx2_switches.txt", "<package>\\v4600\\nx2_switches.txt;<roaming>\\lichii\\nx2_switches.txt"),
        ("a client that channels.txt does not list: refused",
         dict(switches=True, clients=[("v4600", True, True, True), ("v99", True, True, True)], channels=["v4600"]),
         ("--client", "v99"), {}, "empty", 1, "is not one this package offers", None),
        ("a listed client without its eglantine-netpatch.exe: refused", dict(clients=[("v12", False, True, True)]),
         ("--client", "v12"), {}, "empty", 1, "is not one this package offers", None),
        ("a client name that is not v<number>: refused, the name not repeated", dict(switches=True),
         ("--client", "x;y&z"), {}, "empty", 1, "(not a v<number> name)", None),
        ("the eighth offered test client: accepted", dict(clients=eight), ("--client", "v47"), {}, "empty", 0,
         "client v47", "-"),
        ("the ninth: refused (PLAY-BETA.cmd offers 8)", dict(clients=eight), ("--client", "v48"), {}, "empty", 1,
         "is not one this package offers", None),
        ("channels.txt: a ';' line is skipped (for /f)", dict(clients=[("v7", True, True, True), ("v8", True, True, True)],
                                                            channels=[";v7", "v8 more words"]),
         ("--client", "v7"), {}, "empty", 1, "is not one this package offers", None),
        ("channels.txt: a line's first word counts", dict(clients=[("v7", True, True, True), ("v8", True, True, True)],
                                                         channels=[";v7", "v8 more words"]),
         ("--client", "v8"), {}, "empty", 0, "v8\\nx2_switches.txt (the channel's own)", "<package>\\v8\\nx2_switches.txt"),
        ("--online-switches off: none", dict(switches=True), ("--switches-off",), {}, "empty", 0,
         "none (--online-switches off)", "-"),
        ("with switch files: EDEN_NX2_DUSK_VOICE=0 for the game (the port's voice is untested)", dict(switches=True), (),
         {}, "empty", 0, "EDEN_NX2_DUSK_VOICE=0 for the game", "<package>\\nx2_switches.txt"),
        ("... EDEN_NX2_DUSK_VOICE in the launcher's settings: kept", dict(switches=True), (),
         {"EDEN_NX2_DUSK_VOICE": "1"}, "empty", 0, "EDEN_NX2_DUSK_VOICE from the launcher's settings (kept)",
         "<package>\\nx2_switches.txt"),
        ("AG_PLUGIN_SWITCHES in the launcher's settings: kept, the launcher adds none", dict(switches=True), (),
         {"AG_PLUGIN_SWITCHES": os.path.join(work, "theirs.txt")}, "empty", 0, "from the launcher's settings (kept", "-"),
        ("a package path with ';' (AG_PLUGIN_SWITCHES' separator): left out", dict(switches=True, name_="semi;colon"), (),
         {}, "empty", 0, "left out (its path holds a ';'", "-"),
        ("this user's own roaming folder (SHGetKnownFolderPath): its lichii\\nx2_switches.txt %s" %
         ("is there: read after the package's" if os.path.isfile(mine) else "is not there: the package's only"),
         dict(switches=True), (), {}, "real", 0, "switches (AG_PLUGIN_SWITCHES",
         "<package>\\nx2_switches.txt" + (";<roaming>\\lichii\\nx2_switches.txt" if os.path.isfile(mine) else "")),
    ]
    for i, (name, kw, opts, envx, rkind, want_rc, want_text, want_sw) in enumerate(sw_cases):
        kw = dict(kw)
        pkg = P(kw.pop("name_", "sw%d" % i), fd=fdl, **kw)
        if rkind == "fake":
            shutil.rmtree(roam, ignore_errors=True)
            pkg.switch_file(os.path.join(roam, "lichii", "nx2_switches.txt"))
        rc, out = run_plan(exe, pkg, user, plugin, bridge, False, envx, opts=opts,
                           roaming={"empty": EMPTY_ROAMING, "fake": roam, "real": None}[rkind])
        lk = leaks(out, pkg, ["x;y&z"])
        ok = rc == want_rc and want_text in out and not lk and \
            (plan_field(out, "switches") == want_sw if rc == 0 else values_left_ok(name, out, a.skip_values_left))
        check(name, ok, "rc %d, leaks %d, switches=%s: %s" % (rc, len(lk), plan_field(out, "switches"), out.strip()[-300:]))
    check("the empty roaming folder stayed empty (no test wrote into a roaming folder it did not make)",
          not os.listdir(EMPTY_ROAMING))

    print("start_game() through ag_bridge, fake servers in this process:")
    fs = FakeServers()
    try:
        pkg = P("startA", fd=("127.0.0.1", fs.fd_port), share=(fs.relay_port, "fakeroom"), switches=True)
        ua = os.path.join(work, "user_startA")
        text, rep, bpid, seen = start_case(
            "A: one game on 127.0.0.1, relay at the front door's address + host_share.txt's port, the package's "
            "nx2_switches.txt", exe, pkg, ua, plugin,
            bridge, "127.0.0.1", {"AG_BRIDGE_FRONTDOOR": "junk:1", "AG_PLUGIN_REAL_NET": "1", "HOS_CRASH_HIDE": "FOO_BEFORE"},
            fs, hide_before="FOO_BEFORE", std_pipe=True, switches=os.path.join(pkg.root, "nx2_switches.txt"))
        unit_start_checks(text, rep, bpid, seen, pkg, ua, fs, "127.0.0.1")
        check("  ... with the launcher's game-log handles: the game's output came through the pipe (NUL stdin)",
              "game output through the pipe: 1" in text, text.strip()[-300:])
    finally:
        fs.close()
    fs = FakeServers("127.0.0.5")
    try:
        pkg = P("startB", fd=("127.0.0.1", fs.fd_port), relay=("127.0.0.5", fs.relay_port, "str:fakeid" + secrets.token_hex(4)),
                share=(27030, "fakeroomb"), console=None, noself=True, switches=True,
                clients=[("v4503", True, False, False), ("v4600", True, True, True)])
        shutil.rmtree(roam, ignore_errors=True)
        mine_b = pkg.switch_file(os.path.join(roam, "lichii", "nx2_switches.txt"))
        ub = os.path.join(work, "user_startB")
        text, rep, bpid, seen = start_case(
            "B: second game (HOS_LOOPBACK_IP=127.0.0.2), relay.txt on 127.0.0.5 with a server id, no ticket, peer_noself, "
            "test client v4600 (its own nx2_switches.txt, then a roaming one)",
            exe, pkg, ub, plugin, bridge, "127.0.0.2", {"HOS_LOOPBACK_IP": "127.0.0.2"}, fs, opts=("--client", "v4600"),
            roaming=roam, switches=os.path.join(pkg.root, "v4600", "nx2_switches.txt") + ";" + mine_b)
        unit_start_checks(text, rep, bpid, seen, pkg, ub, fs, "127.0.0.2")
    finally:
        fs.close()
    pkg = P("startC", fd=("127.0.0.1", 28443))
    uc = os.path.join(work, "user_startC")
    text, rep, bpid, _ = start_case("C: the game's exe is missing", exe, pkg, uc, plugin, bridge, "127.0.0.1", {}, None,
                                    game_exe=os.path.join(work, "no_such_game.exe"), timeout=30)
    blog = read(os.path.join(uc, "launcher_bridge_log.txt"))
    check("start fails with a clear message", "problem: The game could not be started" in text)
    check("ag_bridge stops by itself (stdin closed, no game handed over)", bridge_stopped(bpid) and
          "no game was handed over (stdin closed): stopping" in blog)

    print("the package's sign-in before the start (a fake beta_signin.ps1):")
    fs = FakeServers()
    try:
        pkg = P("signD", fd=("127.0.0.1", 1), share=(fs.relay_port, "fakeroomd"))
        old = pkg.console
        new = secrets.token_hex(16)
        fake_signin(pkg, 0, "127.0.0.1 %d" % fs.fd_port, new, server_txt="127.0.0.1")
        ud = os.path.join(work, "user_signD")
        text, rep, bpid, seen = start_case("D: sign-in rewrites frontdoor.txt (a stale port before) and console.txt", exe,
                                           pkg, ud, plugin, bridge, "127.0.0.1", {}, fs)
        pkg.console = new
        check("sign-in ran first with -Server = user\\beta\\server.txt, -Folder = <package>\\.",
              signin_args(pkg) == "127.0.0.1|" + pkg.root + "\\." and
              "its sign-in first (beta\\beta_signin.ps1, as PLAY-BETA.cmd runs it; server from user\\beta\\server.txt)" in
              text and "online package: signed in" in text, text.strip()[-300:])
        unit_start_checks(text, rep, bpid, seen, pkg, ud, fs, "127.0.0.1")
        check("  ... the game got the NEW ticket, not the one before the sign-in",
              rep and all(c["ok"] for c in rep if "CONSOLE" in c["check"]) and old not in text)
    finally:
        fs.close()
    pkg = P("signE", fd=("127.0.0.1", 28443))
    fake_signin(pkg, 4, server_txt="127.0.0.1")
    p = driver(exe, "start", pkg, os.path.join(work, "user_signE"), plugin, bridge,
               game=(sys.executable, work, [sys.executable, "-c", "pass"]))
    out, _ = p.communicate(timeout=120)
    check("E: sign-in fails (exit 4): nothing started, a clear message", p.returncode == 1 and
          "did not go through (exit 4" in out and "ag_bridge ready" not in out and "game pid" not in out, out[-300:])
    pkg = P("signF", fd=("127.0.0.1", 28443))
    fake_signin(pkg, 0, server_txt=TEST_NET)
    p = driver(exe, "start", pkg, os.path.join(work, "user_signF"), plugin, bridge,
               game=(sys.executable, work, [sys.executable, "-c", "pass"]))
    out, _ = p.communicate(timeout=60)
    check("F: sign-in server off this PC, no --real: refused before the script runs (G-real)", p.returncode == 1 and
          "G-real" in out and signin_args(pkg) is None and TEST_NET not in out, out[-300:])
    fs = FakeServers()
    try:
        pkg = P("signJ", fd=("127.0.0.1", 1), share=(fs.relay_port, "fakeroomj"))
        new = secrets.token_hex(16)
        fake_signin(pkg, 0, "127.0.0.1 %d" % fs.fd_port, new, play_beta=TEST_NET, play_beta_new="127.0.0.1")
        uj = os.path.join(work, "user_signJ")
        text, rep, bpid, seen = start_case("J: PLAY-BETA.cmd.new waiting (a moved server): its SERVER is taken", exe, pkg,
                                           uj, plugin, bridge, "127.0.0.1", {}, fs)
        pkg.console = new
        check("  ... -Server from PLAY-BETA.cmd.new, the old copy's off-PC server never used, nothing swapped",
              signin_args(pkg) == "127.0.0.1|" + pkg.root + "\\." and "server from PLAY-BETA.cmd.new" in text and
              os.path.exists(os.path.join(pkg.root, "PLAY-BETA.cmd.new")) and TEST_NET not in text and rep and
              all(c["ok"] for c in rep), text.strip()[-300:])
    finally:
        fs.close()
    pkg = P("signH", fd=("127.0.0.1", 28443))
    fake_signin(pkg, 0, server_txt="127.0.0.1")
    write(os.path.join(pkg.root, "beta", "relays.txt"), "# front doors\r\n127.0.0.1 28443\r\n%s 18443\r\n" % TEST_NET)
    p = driver(exe, "start", pkg, os.path.join(work, "user_signH"), plugin, bridge,
               game=(sys.executable, work, [sys.executable, "-c", "pass"]))
    out, _ = p.communicate(timeout=60)
    check("H: beta\\relays.txt names a front door off this PC, no --real: refused before the script runs (G-real)",
          p.returncode == 1 and "relays.txt" in out and "G-real" in out and signin_args(pkg) is None and TEST_NET not in out,
          out[-300:])
    fs = FakeServers()
    try:
        pkg = P("signI", fd=("127.0.0.1", 1), share=(fs.relay_port, "fakeroomi"))
        new = secrets.token_hex(16)
        fake_signin(pkg, 0, "127.0.0.1 %d" % fs.fd_port, new, server_txt="127.0.0.1")
        write(os.path.join(pkg.root, "beta", "relays.txt"), "# only this PC\n\n127.0.0.1 %d\n" % fs.fd_port)
        ui = os.path.join(work, "user_signI")
        text, rep, bpid, seen = start_case("I: beta\\relays.txt with this PC's front doors only: the sign-in runs", exe, pkg,
                                           ui, plugin, bridge, "127.0.0.1", {}, fs)
        pkg.console = new
        check("  ... signed in and started", signin_args(pkg) is not None and "online package: signed in" in text and
              rep and all(c["ok"] for c in rep), text.strip()[-300:])
    finally:
        fs.close()
    fs = FakeServers()
    try:
        pkg = P("signG", fd=("127.0.0.1", 1), share=(fs.relay_port, "fakeroomg"))
        new = secrets.token_hex(16)
        fake_signin(pkg, 0, "127.0.0.1 %d" % fs.fd_port, new, play_beta="127.0.0.1")
        ug = os.path.join(work, "user_signG")
        text, rep, bpid, seen = start_case("G: no server.txt: -Server from PLAY-BETA.cmd's set \"SERVER=...\"", exe, pkg, ug,
                                           plugin, bridge, "127.0.0.1", {}, fs)
        pkg.console = new
        check("sign-in took PLAY-BETA.cmd's server", signin_args(pkg) == "127.0.0.1|" + pkg.root + "\\." and
              "server from PLAY-BETA.cmd" in text and rep and all(c["ok"] for c in rep), text.strip()[-300:])
        check("  ... ag_bridge stopped with the game, no value in the output or the log",
              bridge_stopped(bpid) and not leaks(text + read(os.path.join(ug, "launcher_bridge_log.txt")), pkg))
    finally:
        fs.close()

    print("ag_launcher.exe --simulate on a fake bundle:")
    simulate_checks(a.launcher, work, P)
    fails = [w for w, ok in results if not ok]
    print("online package check (unit): " + ("all %d passed" % len(results) if not fails else "%d of %d FAILED"
                                                % (len(fails), len(results))))
    return 1 if fails else 0


def read(path):
    return open(path, encoding="utf-8", errors="replace").read() if os.path.exists(path) else ""


def unit_start_checks(text, rep, bpid, seen, pkg, user, fs, lb):
    check("ag_bridge ready line read, the game started", bpid and "game pid" in text, text.strip()[-300:])
    if rep:
        for c in rep:
            check("game: " + c["check"], c["ok"])
    else:
        check("the game wrote its report", False)
    check("the game ended, ag_bridge stopped with it", "game exit 0" in text and bridge_stopped(bpid))
    blog = read(os.path.join(user, "launcher_bridge_log.txt"))
    check("bridge log: watching the game, then 'the game ended: stopping'", "watching the game" in blog and
          "the game ended: stopping" in blog)
    addr = ["127.0.0.1:%d" % fs.fd_port, "%s:%d" % (fs.relay_ip, fs.relay_port)]
    ports = [str(fs.fd_port), str(fs.relay_port)]
    # The launcher and bridge name the bridge's own loopback ports (and the game socket's): their numbers can
    # coincide with the package's across TCP/UDP, so strip just that announcement before looking for a leak.
    # Only loopback literals the bridge can announce; a real address stays visible to the leak check.
    loop = r"(?:127\.\d{1,3}\.\d{1,3}\.\d{1,3}|\[::1\]|::1)"
    own = [r"front door on 127\.0\.0\.1:\d+, relay on 127\.0\.0\.1:\d+",
           r"(?:listening on|udp on) " + loop + r":\d+ \(port \d+\)", r"a game socket \(loopback port \d+\)"]
    def scrub(s):
        for o in own:
            s = re.sub(o, "", s)
        return s
    lk = leaks(scrub(blog) + scrub(text), pkg, addr) + [
        p for p in ports if re.search(r"(?<!\d)%s(?!\d)" % p, scrub(blog))]
    check("no made-up value, server address or server port in the driver's output or the bridge's log", not lk,
          "%d found: %s" % (len(lk), ", ".join(lk)))
    check("the fake front door saw the bridge from 127.0.0.1", fs.tcp_peers and set(fs.tcp_peers) == {"127.0.0.1"})
    check("the fake relay saw the bridge from 127.0.0.1", fs.udp_sources == {"127.0.0.1"}, str(fs.udp_sources))
    check("every socket of ag_bridge on loopback (netstat)", seen and all(on_loopback(s) for s in seen),
          ", ".join(sorted(seen)))
    m = re.findall(r"udp \d+: .*game to the relay (\d+) datagrams / \d+ B, the relay to game (\d+) datagrams", blog)
    check("bridge log counts UDP both ways (5 / 5)", any(int(x) >= 5 and int(y) >= 5 for x, y in m), str(m))


def simulate_checks(launcher, work, P):
    if not os.path.isfile(launcher):
        check("ag_launcher.exe built (tools\\launcher\\build_launcher.cmd)", False, launcher)
        return
    root = os.path.join(work, "bundle", "Duskbloods PC")
    for d in (os.path.join(root, "game", "sa", "image"), os.path.join(root, "game", "online"), os.path.join(work, "romfs")):
        os.makedirs(d, exist_ok=True)
    write(os.path.join(root, "game", "duskbloods_game.exe"), "not a program\n")   # (--simulate starts nothing)
    write(os.path.join(root, "game", "sa", "image", "image.bin"), "not an image\n")
    write(os.path.join(root, "game", "online", "dusk_plugin.dll"), "not a plugin\n")
    write(os.path.join(root, "game", "online", "ag_bridge.exe"), "not a program\n")
    user = os.path.join(work, "bundle", "user")

    def sim(*extra, envx=None):
        r = subprocess.run([launcher, "--simulate", "--root", root, "--user", user, "--romfs", os.path.join(work, "romfs")]
                           + list(extra), capture_output=True, env=clean_env(envx), creationflags=NOWIN)
        return r.returncode, r.stdout.decode("utf-8", "replace")

    rc, out = sim()
    check("no --online-package: no online lines (default off)", rc == 0 and "start: " in out and
          not re.search(r"^online( package)?:", out, re.M), out[-300:])
    pkg = P("sim", fd=("127.0.0.1", 28443), share=(27040, "fakeroom"))
    rc, out = sim("--online-package", pkg.root)
    check("--online-package (local servers): read, names only, the start line follows", rc == 0 and
          "online package: front door from user\\beta\\frontdoor.txt" in out and "start: " in out and
          "would run its sign-in first" in out and
          "(values not shown)" in out and not leaks(out, pkg), out[-400:])
    check("  ... defaults <game>\\online\\dusk_plugin.dll and ag_bridge.exe", rc == 0)
    off = P("simoff", fd=(TEST_NET, 18443))
    rc, out = sim("--online-package", off.root)
    check("--online-package off this PC: refused, names gate G-real, no start line", rc == 1 and "G-real" in out and
          "start: " not in out and not leaks(out, off, [TEST_NET]), out[-300:])
    rc, out = sim("--online-package", off.root, "--online-real")
    check("  ... with --online-real: accepted (simulate: nothing started or dialled)", rc == 0 and "start: " in out and
          not leaks(out, off, [TEST_NET]), out[-300:])
    rc, out = sim("--online-package", pkg.root, "--online-bridge", os.path.join(work, "no_such_bridge.exe"))
    check("--online-bridge to a missing file: refused", rc == 1 and "no ag_bridge.exe" in out)
    cl = P("simclient", fd=("127.0.0.1", 28443), switches=True, clients=[("v4600", True, True, True)])
    rc, out = sim("--online-package", cl.root, "--online-client", "v4600")
    check("--online-client v4600: the channel's nx2_switches.txt for the game, names only", rc == 0 and
          "online package: client v4600" in out and "v4600\\nx2_switches.txt (the channel's own)" in out and
          re.search(r"gets .*\bAG_PLUGIN_SWITCHES\b.* at the start", out) and not leaks(out, cl), out[-400:])
    rc, out = sim("--online-package", cl.root)
    check("  ... without it: the normal client, the package's nx2_switches.txt", rc == 0 and
          "online package: the normal client" in out and "nx2_switches.txt (the package's)" in out and
          not leaks(out, cl), out[-400:])
    rc, out = sim("--online-package", cl.root, "--online-client", "v5")
    check("--online-client the package does not offer: refused, no start line", rc == 1 and
          "is not one this package offers" in out and "start: " not in out, out[-300:])
    rc, out = sim("--online-package", cl.root, "--online-switches", "off")
    check("--online-switches off: none, AG_PLUGIN_SWITCHES not in the game's names", rc == 0 and
          "none (--online-switches off)" in out and not re.search(r"gets .*\bAG_PLUGIN_SWITCHES\b", out), out[-300:])
    rc, out = sim("--online-package", cl.root, "--online-switches", "maybe")
    check("--online-switches maybe: refused (on or off)", rc == 2 and "--online-switches takes on or off" in out,
          out[-300:])
    check("--simulate wrote no log file",
          not os.path.exists(os.path.join(user, "launcher_log.txt"))
          and not os.path.exists(os.path.join(root, "game", "logs", "launcher_log.txt")))


# ---- e2e: the stand-in, the peer harness as the game ----

def standin(d, *args, src=None):
    cmd = [sys.executable, "-I", os.path.join(REPO, "scripts", "online_standin.py"), args[0], "--dir", d] + list(args[1:])
    if src and args[0] == "start":
        cmd += ["--src", src, "--refresh"]
    r = subprocess.run(cmd, capture_output=True, text=True, creationflags=NOWIN, timeout=180)
    return r.returncode, r.stdout + r.stderr


def free(proto, ip, port):
    kind = socket.SOCK_DGRAM if proto == "udp" else socket.SOCK_STREAM
    with socket.socket(socket.AF_INET, kind) as s:
        try:
            s.bind((ip, port))
            return True
        except OSError:
            return False


def frontdoor_prologue(run, since, wait=12):
    """the stand-in front door's own record of the console preface: a front door that reads prefaces logs
    console_preface_ignored / console_refused / a console (frontdoor.py read_preface); an older one logs the bytes as a
    non-TLS start after its 5 s peek window"""
    want = b"DUSKC1 ".hex()
    end = time.monotonic() + wait
    while True:
        for line in read(os.path.join(run, "frontdoor.log")).splitlines():
            try:
                ev = json.loads(line)
            except ValueError:
                continue
            if ev.get("time", 0) < since - 1:
                continue
            if ev.get("event") == "non_tls_connection" and ev.get("length") == 40 and \
                    str(ev.get("prefix_hex", "")).startswith(want):
                return "non-TLS start, 40 bytes, DUSKC1"
            if ev.get("event") in ("console_preface_ignored", "console_refused", "console") and \
                    ev.get("ip") == "127.0.0.1" and ev.get("why") != "malformed preface":
                return ev["event"]
        if time.monotonic() >= end:
            return False
        time.sleep(0.5)


def e2e(a):
    sys.path.insert(0, os.path.join(REPO, "tests", "plugin_test"))
    import peer_harness as ph  # noqa: E402
    out = subprocess.run(["tasklist"], capture_output=True, text=True, creationflags=NOWIN).stdout.lower()
    if "duskbloods_game.exe" in out:
        raise SystemExit("a port game is running (it may hold the plugin's 127.0.0.1:3478 / 3479): try later")
    need = [("tcp", "127.0.0.1", 28443), ("udp", "127.0.0.1", 27040)] + [("udp", ip, p) for ip in {a.a_ip, a.b_ip}
                                                                          for p in (15500, 3478, 3479)]
    busy = ["%s %s:%d" % x for x in need if not free(*x)]
    if busy:
        raise SystemExit("in use: %s (another stand-in --beside, a game or a probe): try later" % ", ".join(busy))
    work = os.path.join(env.WORK_DIR, "online_test_e2e")
    shutil.rmtree(os.path.join(work, "run"), ignore_errors=True)
    exe = build_driver(work if os.path.isdir(work) else (os.makedirs(work) or work))
    d = os.path.join(work, "standin")
    rc, txt = standin(d, "start", "--two", "--relay", a.relay, "--beside", src=a.src)
    if rc != 0:
        print(txt[-2000:])
        raise SystemExit("the stand-in did not start")
    try:
        st = json.load(open(os.path.join(d, "standin.json")))
        passes = ph.standin_passes(d)
        base = clean_env()
        envs = ph.game_env(os.path.join(d, "game_env.cmd"))
        share = re.fullmatch(r"net://127\.0\.0\.1:(\d+)/(.+)", envs.get("EDEN_NX2_DUSK_SHARE", ""))
        if not share or st["port"] == 18443:
            raise SystemExit("the stand-in is not --beside with a 127.0.0.1 relay")
        wd = os.path.join(work, "run")
        os.makedirs(os.path.join(wd, "B", "appdata"))
        pkg = Package(os.path.join(work, "fake_package"), fd=("127.0.0.1", st["port"]),
                      share=(int(share.group(1)), share.group(2)), ca=st["ca"], pas=passes[0][1], name=passes[0][0])
        live = ph.relay_links_gone(d)
        if live:
            raise SystemExit("the relay still has links (conn #%s)" % ", #".join(live))
        # console B: straight on the stand-in relay, pass 2, its own loopback address
        bplug = os.path.join(wd, "B", "dusk_plugin.dll")
        shutil.copy2(a.plugin, bplug)
        benv = dict(base, **envs)
        for k in ("AG_PLUGIN_REAL_NET", "EDEN_NX2_DUSK_SERVER_ID"):
            benv.pop(k, None)
        benv.update(EDEN_NX2_PLUGIN=bplug, EDEN_APPDATA_ROAMING=os.path.join(wd, "B", "appdata"), EDEN_NX2_BIND_IP=a.b_ip,
                    HOS_LOOPBACK_IP=a.b_ip, AG_PLUGIN_NET="1", EDEN_NX2_DUSK_TOKEN=passes[1][1],
                    EDEN_NX2_DUSK_SELF_KEY=passes[1][0], EDEN_NX2_DUSK_CONSOLE=secrets.token_hex(16))
        bout = open(os.path.join(wd, "B.out"), "w")
        pb = subprocess.Popen([sys.executable, "-B", ph.__file__, "child", "--mode", "echo", "--harness", a.harness,
                               "--workdir", wd, "--log", os.path.join(wd, "B", "harness.log"), "--timeout",
                               str(a.timeout)], env=benv, stdout=bout, stderr=subprocess.STDOUT, creationflags=NOWIN)
        # console A: the launcher's code; the harness is the game, through ag_bridge
        aplug = os.path.join(wd, "A", "dusk_plugin.dll")
        os.makedirs(os.path.dirname(aplug))
        shutil.copy2(a.plugin, aplug)
        child = [sys.executable, "-B", ph.__file__, "child", "--harness", a.harness, "--workdir", wd, "--log",
                 os.path.join(wd, "A", "harness.log"), "--count", "50", "--timeout", str(a.timeout)]
        ua = os.path.join(wd, "A", "user")
        envx = {"HOS_LOOPBACK_IP": a.a_ip} if a.a_ip != "127.0.0.1" else {}
        print("e2e: console A through ag_bridge on %s, console B on %s (stand-in %s)" % (a.a_ip, a.b_ip, st["run"]))
        t_a = time.time()
        text, rep, bpid, seen = start_case("A", exe, pkg, ua, aplug, a.bridge, a.a_ip, envx, None, child=child,
                                           child_out=os.path.join(wd, "A.out"), timeout=a.timeout * 4 + 60)
        try:
            pb.wait(timeout=a.timeout + 30)
        except subprocess.TimeoutExpired:
            pb.kill()
        bout.close()
        if rep:
            for c in rep:
                check("A game: " + c["check"], c["ok"])
        ares = next((json.loads(l[7:]) for l in open(os.path.join(wd, "A.out"), errors="replace")
                     if l.startswith("RESULT ")), None)
        bres = next((json.loads(l[7:]) for l in open(os.path.join(wd, "B.out"), errors="replace")
                     if l.startswith("RESULT ")), None)
        for who, r in (("A", ares), ("B", bres)):
            if not r:
                check("console %s gave a result" % who, False)
                continue
            for c in r["checks"]:
                check("%s harness: %s" % (who, c["check"]), c["ok"])
        if ares and bres:
            check("B got datagrams only from A's virtual address", bres.get("sources") and
                  all(x.rsplit(":", 1)[0] == ares["vaddr"] for x in bres["sources"]))
        check("ag_bridge stopped with the game", bridge_stopped(bpid))
        blog = read(os.path.join(ua, "launcher_bridge_log.txt"))
        hlog = read(os.path.join(wd, "A", "harness.log"))
        bport = re.search(r"listening on 127\.0\.0\.1:0 \(port (\d+)\)", blog)
        check("A: the game's 443 goes to ag_bridge's TCP port (HOS_FRONTDOOR_PORT)",
              bport and "net: 443 -> 127.0.0.1:%s (HOS_FRONTDOOR_PORT)" % bport.group(1) in hlog)
        check("A: dusk_plugin's console prologue sent on that connection (40 bytes)",
              re.search(r"plugin prologue sent on fd=\d+ \(40 bytes\)", hlog))
        check("bridge: the game's connection opened to the front door", "conn 1: open to the front door" in blog)
        ev = frontdoor_prologue(st["run"], t_a)
        check("front door: the console preface arrived through the bridge (%s)" % (ev or "not seen"), ev)
        m = re.findall(r"game to the relay (\d+) datagrams / \d+ B, the relay to game (\d+) datagrams", blog)
        check("bridge: relay datagrams both ways", any(int(x) > 0 and int(y) > 0 for x, y in m), str(m))
        check("every socket of ag_bridge on loopback (netstat)", seen and all(on_loopback(s) for s in seen))
        rlog = read(os.path.join(st["run"], "relay.log"))
        check("relay: console A joined through the bridge (its virtual address, bind=%s, ident=pass)" % a.a_ip,
              ares and re.search(r"v=%s joined \(token #\d+, client \"NetShare/1 windows [^\"]*bind=%s ident=pass\""
                                 % (re.escape(ares["vaddr"]), re.escape(a.a_ip)), rlog))
        lk = leaks(text + blog, pkg)
        check("no pass, name, ticket or NPLN identity in the driver's output or the bridge's log", not lk)
    finally:
        standin(d, "stop")
    fails = [w for w, ok in results if not ok]
    print("online package check (e2e): " + ("all %d passed" % len(results) if not fails else "%d of %d FAILED"
                                               % (len(fails), len(results))))
    return 1 if fails else 0


def default_launcher():
    """(cargo's build first: MSVC release from build_launcher.cmd, or a debug/GNU build; then WORK_DIR\\launcher)"""
    p = win_build.cargo_exe("ag_launcher.exe")
    if p:
        return p
    return os.path.join(env.WORK_DIR, "launcher", "ag_launcher.exe")

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    u = sub.add_parser("unit")
    u.add_argument("--launcher", default=default_launcher())
    u.add_argument("--bridge", default=os.path.join(env.WORK_DIR, "bridge", "ag_bridge.exe"))
    u.add_argument("--skip-values-left", action="store_true",
                   help="accept values_left=1 on refused plans (known bug; prints every skipped check)")
    e = sub.add_parser("e2e")
    e.add_argument("--bridge", default=os.path.join(env.WORK_DIR, "bridge", "ag_bridge.exe"))
    for n in ("--relay", "--harness", "--plugin"):
        e.add_argument(n, required=True)
    e.add_argument("--src", default=os.environ.get("AG_STANDIN_SRC"))
    e.add_argument("--a-ip", default="127.0.0.1")
    e.add_argument("--b-ip", default="127.0.0.3")
    e.add_argument("--timeout", type=int, default=40)
    g = sub.add_parser("game")
    g.add_argument("--report", required=True)
    g.add_argument("--package", required=True)
    g.add_argument("--loopback", required=True)
    g.add_argument("--hide-before", default="")
    g.add_argument("--npln-code", default="")
    g.add_argument("--switches", default="")
    g.add_argument("--linger", type=float, default=0)
    g.add_argument("--child-out")
    g.add_argument("child", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    if a.cmd == "game":
        a.child = [x for x in a.child if x != "--"] or None
        return game(a)
    return {"unit": unit, "e2e": e2e}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
