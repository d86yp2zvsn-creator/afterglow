"""dusk_plugin outside the game: load it through the Lichii plugin ABI (ctypes) and drive its socket hook the way the
port will, against a local stand-in relay (scripts/online_standin.py --relay). No game, 127.0.0.1 only.

    python tools/bridge/plugin_probe.py pair --dll <dusk_plugin.dll> --standin <stand-in dir> [--count 20]

`pair` runs two consoles, each its own process with its own copy of the DLL:
  A = the port: Afterglow's loopback forcing applied after the plugin (bind 127.0.0.1, send to 127.0.0.1, 443 -> the
      stand-in's front door port: 18443 as in the game, or another port such as 28443 for a stand-in beside the game's),
      own address 127.0.0.1 (nifm under HOS_FORCE_ONLINE), the stand-in's first test pass;
  B = a thin client as Lichii runs it (EDEN_NX2_BIND_IP=127.0.0.2, the plugin's result used as is), the second pass.
Checks: each gets its virtual address from the relay (OWN_ADDRESS); a game socket bound to 0.0.0.0:15500 and one bound
to the own virtual address (getsockname reports it); A's STUN binding request to 127.0.0.1:3478 is answered with A's
virtual address; A's datagrams to B's virtual address:15500 arrive at B from A's virtual address:15500 and B's echoes
come back the same way; A's TLS connect to 127.0.0.1:443 gets the console preface as its prologue.
Work files and the plugin's own log go to <stand-in dir>/probe/<A|B>/.

    python tools/bridge/plugin_probe.py partner --dll <dusk_plugin.dll> --standin <stand-in dir> [--pass 2]
                                        [--name B] [--peer A | --peer <address>] [--own-ip 127.0.0.2]

`partner` runs only console B (echo) for a console A the probe does not run: the port, or a harness. It writes
<workdir>/B.vaddr, waits for <workdir>/A.vaddr (or takes --peer as the address) and echoes what arrives.

    python tools/bridge/plugin_probe.py hooks --dll <dll> --image <lift>/sa/image/image.json --out <work file>
                                      [--env EDEN_NX2_DUSK_<switch>=<value> ...] [--words] [--compare <hook file>]

`hooks` hands the plugin main's module (build id and base from the lift's image.json, read at run time) and
writes the instruction hooks it registers under those switches as PLUGIN lines of the lift's hook file format;
--compare lists the sites a hook file lacks. Its net:// share points at a closed loopback port: no link forms.
"""
import argparse
import ctypes
import ipaddress
import json
import os
import secrets
import select
import shutil
import socket
import struct
import subprocess
import sys
import time

ABI_MAJOR, ABI_MINOR = 1, 0
CONNECT, BIND, SEND_TO, RECEIVED, LOCAL_NAME, OWN_ADDRESS, CLOSE = range(1, 8)
CONTINUE, DROP, REFUSE = 0, 1, 2
GAME_PORT = 15500
STUN_COOKIE = 0x2112A442
VNET = ipaddress.ip_network("198.18.0.0/15")

LOGFN = ctypes.CFUNCTYPE(None, ctypes.c_uint32, ctypes.c_char_p)
HOOKFN = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint32, ctypes.c_uint64)


class Host(ctypes.Structure):
    _fields_ = [("struct_size", ctypes.c_uint32), ("abi_major", ctypes.c_uint32), ("abi_minor", ctypes.c_uint32),
                ("emulator_version", ctypes.c_char_p), ("log", LOGFN), ("hook_instruction", HOOKFN)]


class Module(ctypes.Structure):
    _fields_ = [("struct_size", ctypes.c_uint32), ("process", ctypes.c_uint64), ("program_id", ctypes.c_uint64),
                ("name", ctypes.c_char_p), ("build_id", ctypes.c_uint8 * 32), ("base", ctypes.c_uint64),
                ("size", ctypes.c_uint64), ("is_64bit", ctypes.c_uint32)]


class SockEvent(ctypes.Structure):
    _fields_ = [("struct_size", ctypes.c_uint32), ("op", ctypes.c_uint32), ("socket", ctypes.c_uint64),
                ("is_stream", ctypes.c_uint32), ("ip", ctypes.c_uint8 * 4), ("port", ctypes.c_uint16),
                ("prologue_size", ctypes.c_uint32), ("prologue", ctypes.c_uint8 * 256)]


SOCKFN = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.POINTER(SockEvent))
MODFN = ctypes.CFUNCTYPE(None, ctypes.POINTER(Module))
INSTFN = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64)
SHUTFN = ctypes.CFUNCTYPE(None)


class Plugin(ctypes.Structure):
    _fields_ = [("struct_size", ctypes.c_uint32), ("abi_major", ctypes.c_uint32), ("abi_minor", ctypes.c_uint32),
                ("name", ctypes.c_char_p), ("version", ctypes.c_char_p), ("shutdown", SHUTFN),
                ("on_module_load", MODFN), ("on_instruction", INSTFN), ("on_socket", SOCKFN)]


class Probe:
    """one console: the plugin + the host side of its socket hook (forcing = Afterglow's, else Lichii's)"""

    def __init__(self, dll, workdir, forcing, own_ip):
        self.forcing, self.own_ip, self.next_id = forcing, own_ip, 1
        # Afterglow's forcing sends 443 to 127.0.0.1:HOS_FRONTDOOR_PORT (host/nn_socket.c hos_frontdoor_port: 1..65535,
        # else 18443); probe_env sets it to the stand-in's front door (28443 for one beside the game's 18443)
        v = os.environ.get("HOS_FRONTDOOR_PORT", "")
        self.front_port = int(v) if v.isdigit() and 1 <= int(v) <= 65535 else 18443
        self.logf = open(os.path.join(workdir, "plugin.log"), "a", encoding="utf-8")
        self.lines = []
        self._log = LOGFN(self.on_log)
        self._hook = HOOKFN(lambda process, address, word, cookie: -1)  # only inside on_module_load
        self.host = Host(ctypes.sizeof(Host), ABI_MAJOR, ABI_MINOR, b"plugin_probe (Afterglow bridge test)",
                         self._log, self._hook)
        self.lib = ctypes.CDLL(dll)
        init = self.lib.lichii_plugin_init
        init.restype, init.argtypes = ctypes.POINTER(Plugin), (ctypes.POINTER(Host),)
        p = init(ctypes.byref(self.host))
        if not p:
            raise SystemExit("plugin declined to load (lichii_plugin_init returned null)")
        self.plugin = p.contents
        self.note("loaded %s %s (ABI %d.%d)" % (self.plugin.name.decode(), self.plugin.version.decode(),
                                                 self.plugin.abi_major, self.plugin.abi_minor))

    def on_log(self, level, text):
        line = "%s [%d] %s" % (time.strftime("%H:%M:%S"), level, (text or b"").decode("utf-8", "replace"))
        self.lines.append(line)
        self.logf.write(line + "\n")
        self.logf.flush()

    def note(self, text):
        self.on_log(9, ("probe: " + text).encode())

    def event(self, op, sock_id, ip, port, stream=False):
        ev = SockEvent()
        ev.struct_size, ev.op, ev.socket, ev.is_stream, ev.port = ctypes.sizeof(SockEvent), op, sock_id, int(stream), port
        ev.ip[:] = list(socket.inet_aton(ip))
        r = self.plugin.on_socket(ctypes.byref(ev))
        return r, socket.inet_ntoa(bytes(ev.ip)), ev.port, bytes(ev.prologue[:ev.prologue_size])

    def force(self, ip, port):  # host/nn_socket.c: connect / sendto / sendmsg destination
        return ("127.0.0.1", self.front_port if port == 443 else port) if self.forcing else (ip, port)

    def own_address(self):
        return self.event(OWN_ADDRESS, 0, self.own_ip, 0)[1]

    def udp(self, ip, port):
        """a game UDP socket: BIND through the plugin, then the host's own rule; (socket id, host socket)"""
        sid, self.next_id = self.next_id, self.next_id + 1
        r, bip, bport, _ = self.event(BIND, sid, ip, port)
        host = ("127.0.0.1", bport) if self.forcing else (bip, bport)  # nn_socket.c bind: loopback, same port
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(host)
        self.note("bind %s:%d -> plugin %s:%d -> host %s:%d" % (ip, port, bip, bport, *s.getsockname()))
        return sid, s

    def local_name(self, sid, s):
        ip, port = s.getsockname()
        return self.event(LOCAL_NAME, sid, ip, port)[1:3]

    def sendto(self, sid, s, data, ip, port):
        r, dip, dport, _ = self.event(SEND_TO, sid, ip, port)
        if r == DROP:
            return "drop"
        if r == REFUSE:
            return "refuse"
        s.sendto(data, self.force(dip, dport))
        return "sent"

    def recvfrom(self, sid, s, timeout):
        ready, _, _ = select.select([s], [], [], timeout)
        if not ready:
            return None
        data, (ip, port) = s.recvfrom(65536)
        _, gip, gport, _ = self.event(RECEIVED, sid, ip, port)
        return data, (gip, gport), (ip, port)

    def close(self, sid, s):
        self.event(CLOSE, sid, "0.0.0.0", 0)
        s.close()


def stun_request():
    return struct.pack(">HHI12s", 0x0001, 0, STUN_COOKIE, secrets.token_bytes(12))


def stun_mapped(data):
    """XOR-MAPPED-ADDRESS of a STUN success answer, or None"""
    if len(data) < 20 or data[:2] != b"\x01\x01":
        return None
    i = 20
    while i + 4 <= len(data):
        kind, size = struct.unpack(">HH", data[i:i + 4])
        body = data[i + 4:i + 4 + size]
        if kind == 0x0020 and size >= 8:
            port = struct.unpack(">H", body[2:4])[0] ^ (STUN_COOKIE >> 16)
            ip = struct.unpack(">I", body[4:8])[0] ^ STUN_COOKIE
            return socket.inet_ntoa(struct.pack(">I", ip)), port
        i += 4 + size + (-size % 4)
    return None


def is_ip(text):
    try:
        ipaddress.ip_address(text)
        return True
    except ValueError:
        return False


def wait_file(path, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if os.path.exists(path):
            with open(path) as f:
                text = f.read().strip()
            if text:
                return text
        time.sleep(0.2)
    return None


def console(a):
    """one console of the pair (run by `pair` in its own process)"""
    wd = os.path.join(a.workdir, a.name)
    os.makedirs(wd, exist_ok=True)
    dll = os.path.join(wd, "dusk_plugin.dll")
    shutil.copy2(a.dll, dll)
    res = {"name": a.name, "forcing": a.forcing, "checks": {}}
    ok = res["checks"]
    pr = Probe(dll, wd, a.forcing, a.own_ip)
    end = time.monotonic() + a.timeout
    vaddr = pr.own_address()
    while ipaddress.ip_address(vaddr) not in VNET and time.monotonic() < end:
        time.sleep(0.2)
        vaddr = pr.own_address()
    res["vaddr"] = vaddr
    ok["own virtual address"] = ipaddress.ip_address(vaddr) in VNET
    with open(os.path.join(a.workdir, a.name + ".vaddr"), "w") as f:
        f.write(vaddr)
    sid, s = pr.udp("0.0.0.0", GAME_PORT)
    sid2, s2 = pr.udp(vaddr, 0)
    name2 = pr.local_name(sid2, s2)
    ok["getsockname of a socket bound to the own address"] = name2[0] == vaddr
    if a.forcing:
        s.settimeout(0)
        got = None
        for _ in range(5):
            pr.sendto(sid, s, stun_request(), "127.0.0.1", 3478)
            r = pr.recvfrom(sid, s, 1.0)
            if r:
                got = (stun_mapped(r[0]), r[1])
                break
        res["stun"] = got and {"mapped": "%s:%d" % got[0] if got[0] else None, "from": "%s:%d" % got[1]}
        ok["STUN answer names the own virtual address:15500"] = bool(got and got[0] == (vaddr, GAME_PORT))
        r, ip, port, pro = pr.event(CONNECT, 99, "127.0.0.1", 443, stream=True)
        res["connect"] = {"to": "%s:%d" % pr.force(ip, port), "prologue": pro.decode("latin1").strip()}
        ok["TLS connect keeps 127.0.0.1:443 (forced to %d) with the console preface" % pr.front_port] = (
            (ip, port) == ("127.0.0.1", 443) and pro == ("DUSKC1 %s\n" % os.environ.get("EDEN_NX2_DUSK_CONSOLE", "")).encode())
        pr.event(CLOSE, 99, "0.0.0.0", 0)
    peer = a.peer if is_ip(a.peer) else wait_file(os.path.join(a.workdir, a.peer + ".vaddr"), a.timeout)
    res["peer"] = peer
    sent = drops = echoed = 0
    sources = set()
    if peer and a.echo:
        quiet_until = time.monotonic() + a.timeout
        while time.monotonic() < quiet_until:
            r = pr.recvfrom(sid, s, 0.5)
            if not r:
                continue
            data, src, host_src = r
            sources.add("%s:%d" % src)
            if pr.sendto(sid, s, b"echo " + data, *src) == "sent":
                echoed += 1
            if data.endswith(b" last"):
                quiet_until = min(quiet_until, time.monotonic() + 2)
        ok["datagrams arrive from the peer's virtual address:15500"] = sources == {"%s:%d" % (peer, GAME_PORT)}
        ok["echoed"] = echoed > 0
    elif peer:
        got = 0
        deadline = time.monotonic() + a.timeout
        while sent < a.count and time.monotonic() < deadline:
            tag = b" last" if sent == a.count - 1 else b""
            r = pr.sendto(sid, s, b"%s %d%s" % (a.name.encode(), sent, tag), peer, GAME_PORT)
            if r == "sent":
                sent += 1
            else:
                drops += 1
                time.sleep(0.2)
            reply = pr.recvfrom(sid, s, 0.05)
            while reply:
                got += 1
                sources.add("%s:%d" % reply[1])
                reply = pr.recvfrom(sid, s, 0.05)
        settle = time.monotonic() + 3
        while got < sent and time.monotonic() < settle:
            reply = pr.recvfrom(sid, s, 0.2)
            if reply:
                got += 1
                sources.add("%s:%d" % reply[1])
        res.update(sent=sent, not_sent=drops, echoes=got)
        ok["every datagram echoed"] = sent == a.count and got == sent
        ok["echoes come from the peer's virtual address:15500"] = sources == {"%s:%d" % (peer, GAME_PORT)}
    res["sources"] = sorted(sources)
    res["echoed"] = echoed
    pr.close(sid, s)
    pr.close(sid2, s2)
    res["plugin_log_lines"] = len(pr.lines)
    res["ok"] = bool(peer) and all(ok.values())
    print("RESULT " + json.dumps(res), flush=True)
    os._exit(0 if res["ok"] else 1)  # the plugin's link threads stop in their atexit handlers; do not wait for them


def load_standin(standin):
    st = json.load(open(os.path.join(standin, "standin.json")))
    if "relay" not in st:
        raise SystemExit("the stand-in runs without a relay (start it with --relay)")
    return st, list(json.load(open(st["relay"]["passes"])).items())


def ports_free(pairs):
    for ip, port in pairs:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            try:
                s.bind((ip, port))
            except OSError:
                raise SystemExit("UDP %s:%d is in use (a game or another stand-in's stub?): the probe would "
                                 "talk to it; stop that first" % (ip, port))


def probe_env(st, work):
    """the plugin's settings for the stand-in (no inherited EDEN_ / DUSK_ / AG_ / HOS_ values)"""
    base = {k: v for k, v in os.environ.items() if not k.startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))}
    base.update(EDEN_NX2_DUSK_SHARE="net://127.0.0.1:%d/%s" % (st["relay"]["port"], st["relay"]["room"]),
                EDEN_NX2_DUSK_PEER_RELAY="1", EDEN_NX2_ONLINE_SERVER="127.0.0.1:%d" % st["port"],
                EDEN_APPDATA_ROAMING=os.path.join(work, "appdata"), PYTHONUNBUFFERED="1",
                HOS_FRONTDOOR_PORT=str(st["port"]))  # the forcing's 443 -> this stand-in's front door
    os.makedirs(base["EDEN_APPDATA_ROAMING"], exist_ok=True)
    return base


def spawn_console(a, base, work, name, forcing, own_ip, pass_entry, peer):
    pname, token = pass_entry
    env = dict(base, EDEN_NX2_DUSK_TOKEN=token, EDEN_NX2_DUSK_SELF_KEY=pname,
               EDEN_NX2_DUSK_CONSOLE=secrets.token_hex(16), EDEN_NX2_BIND_IP=own_ip)
    cmd = [sys.executable, "-B", os.path.abspath(__file__), "console", "--dll", a.dll, "--workdir", work,
           "--name", name, "--own-ip", own_ip, "--peer", peer, "--count", str(a.count),
           "--timeout", str(a.timeout)] + (["--forcing"] if forcing else ["--echo"])
    return subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))


def collect(procs, wait_s):
    results, rc = [], 0
    for p in procs:
        out, _ = p.communicate(timeout=wait_s)
        line = next((l for l in out.splitlines() if l.startswith("RESULT ")), None)
        if not line:
            print(out)
            rc = 1
            continue
        results.append(json.loads(line[7:]))
        rc |= p.returncode
    for r in results:
        print("console %s (%s): virtual address %s, peer %s" % (r["name"], "Afterglow forcing" if r["forcing"]
                                                               else "Lichii rules", r["vaddr"], r["peer"]))
        for k in ("stun", "connect", "sent", "not_sent", "echoes", "echoed", "sources"):
            if k in r and r[k] not in (None, 0, []) or k in ("sent", "echoes") and k in r:
                print("  %s: %s" % (k, r[k]))
        for k, v in r["checks"].items():
            print("  %-4s %s" % ("ok" if v else "FAIL", k))
    return rc


def pair(a):
    st, passes = load_standin(a.standin)
    ports_free((("127.0.0.1", GAME_PORT), ("127.0.0.1", 3478), ("127.0.0.1", 3479), ("127.0.0.2", GAME_PORT)))
    work = os.path.join(a.standin, "probe")
    os.makedirs(work, exist_ok=True)
    for name in ("A", "B"):                     # only this pair's files: a partner may share the folder
        shutil.rmtree(os.path.join(work, name), ignore_errors=True)
        if os.path.exists(os.path.join(work, name + ".vaddr")):
            os.remove(os.path.join(work, name + ".vaddr"))
    base = probe_env(st, work)
    # A = the port (forcing after the plugin, EDEN_NX2_BIND_IP=127.0.0.1 as in game_env.cmd); B = a thin client
    procs = [spawn_console(a, base, work, "A", True, "127.0.0.1", passes[0], "B"),
             spawn_console(a, base, work, "B", False, "127.0.0.2", passes[1], "A")]
    rc = collect(procs, a.timeout * 3 + 30)
    print("plugin logs: %s; relay log: %s" % (os.path.join(work, "<A|B>", "plugin.log"),
                                              os.path.join(st["run"], "relay.log")))
    return rc


def partner(a):
    """one echoing console for a first console the probe does not run (the port, or H8's harness): it signs in to
    the stand-in's relay with test pass --pass, writes <workdir>/<name>.vaddr, waits for <workdir>/<peer>.vaddr
    (or --peer given as an address) and echoes every datagram it gets on port 15500"""
    st, passes = load_standin(a.standin)
    if not a.own_ip.startswith("127.") or a.own_ip == "127.0.0.1":
        raise SystemExit("--own-ip must be a loopback address other than 127.0.0.1 (the port's)")
    if not 1 <= a.pass_no <= len(passes):
        raise SystemExit("the stand-in has test passes 1..%d" % len(passes))
    ports_free(((a.own_ip, GAME_PORT),))
    work = a.workdir or os.path.join(a.standin, "probe")
    os.makedirs(work, exist_ok=True)
    stale = os.path.join(work, a.name + ".vaddr")
    if os.path.exists(stale):
        os.remove(stale)
    a.count = 0
    proc = spawn_console(a, probe_env(st, work), work, a.name, False, a.own_ip, passes[a.pass_no - 1], a.peer)
    rc = collect([proc], a.timeout * 2 + 30)
    print("plugin log: %s; relay log: %s" % (os.path.join(work, a.name, "plugin.log"),
                                             os.path.join(st["run"], "relay.log")))
    return rc


MAIN_PROGRAM_ID = 0x0400D1D02399A000


def read_hook_file(path):
    """{(module, offset)} of a hook file's PLUGIN lines (symbols are skipped)"""
    sites = set()
    with open(path, encoding="utf-8") as f:
        for line in f:
            p = line.split("#", 1)[0].split()
            if len(p) >= 3 and p[2] == "PLUGIN" and p[1].startswith("0x"):
                sites.add((p[0], int(p[1], 16)))
    return sites


def hooks(a):
    """the instruction hooks the plugin registers for main under the given switches, as PLUGIN lines of H8's hook
    file format. The plugin only hooks with a thin-client session: its net:// share points at a closed loopback port
    and the link wait is 0, so nothing is reached (the link socket is opened inside this python process)."""
    for kv in a.env:
        if not kv.startswith("EDEN_NX2_DUSK_") or "=" not in kv:
            raise SystemExit("--env takes EDEN_NX2_DUSK_*=value, not %r" % kv)
        if kv.startswith(("EDEN_NX2_DUSK_SHARE=", "EDEN_NX2_DUSK_TOKEN=", "EDEN_NX2_DUSK_SERVER_ID=")):
            raise SystemExit("--env %s is set by the probe" % kv.split("=", 1)[0])
    image = json.load(open(a.image))
    main_mod = next((m for m in image["modules"] if m["name"] == "main"), None)
    if not main_mod:
        raise SystemExit("no main module in %s" % a.image)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:  # a loopback port nobody listens on
        s.bind(("127.0.0.1", 0))
        closed = s.getsockname()[1]
    work = os.path.join(os.path.dirname(os.path.abspath(a.out)), "hooks_probe")
    os.makedirs(os.path.join(work, "appdata"), exist_ok=True)
    for k in [k for k in os.environ if k.startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))]:
        del os.environ[k]
    os.environ.update(EDEN_NX2_DUSK_SHARE="net://127.0.0.1:%d/hooks" % closed, EDEN_NX2_DUSK_NET_WAIT_MS="0",
                      EDEN_NX2_DUSK_TOKEN=secrets.token_hex(16), EDEN_NX2_DUSK_SELF_KEY="hooks",
                      EDEN_APPDATA_ROAMING=os.path.join(work, "appdata"))
    os.environ.update(kv.split("=", 1) for kv in a.env)
    dll = os.path.join(work, "dusk_plugin.dll")
    shutil.copy2(a.dll, dll)
    pr = Probe(dll, work, False, "127.0.0.1")
    got = []

    def on_hook(process, address, word, cookie):
        got.append((address, word, cookie))
        return 0

    pr._hook = HOOKFN(on_hook)  # kept alive while the plugin may call it
    pr.host.hook_instruction = pr._hook
    mod = Module()
    mod.struct_size, mod.process, mod.program_id, mod.name = ctypes.sizeof(Module), 1, MAIN_PROGRAM_ID, b"main"
    bid = bytes.fromhex(main_mod["build_id"])[:32]
    mod.build_id[:] = list(bid + bytes(32 - len(bid)))
    mod.base, mod.size, mod.is_64bit = main_mod["base"], main_mod["size"], 1
    pr.plugin.on_module_load(ctypes.byref(mod))
    pr._hook = HOOKFN(lambda process, address, word, cookie: -1)
    pr.host.hook_instruction = pr._hook
    if not got:
        print("the plugin registered no hook (see %s): wrong build id, or its thin client is off"
              % os.path.join(work, "plugin.log"), flush=True)
        os._exit(1)
    lines = ["# dusk_plugin's instruction hooks in main for this run's switches (plugin_probe hooks)",
             "# switches: %s" % (" ".join(a.env) or "none")]
    for address, word, cookie in sorted(got):
        lines.append("main %#x PLUGIN%s" % (address - main_mod["base"], " %#010x" % word if a.words else ""))
    with open(a.out, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("%d hook site(s) written to %s" % (len(got), a.out))
    rc = 0
    if a.compare:
        mine = {("main", address - main_mod["base"]) for address, _, _ in got}
        theirs = read_hook_file(a.compare)
        for label, diff in (("only in the plugin's list", mine - theirs), ("only in %s" % a.compare, theirs - mine)):
            for m, off in sorted(diff):
                print("  %s: %s %#x" % (label, m, off))
        rc = 1 if mine - theirs else 0
        print("compare: %d site(s) the hook file lacks, %d extra in the file" % (len(mine - theirs),
                                                                                len(theirs - mine)))
    sys.stdout.flush()
    os._exit(rc)  # the plugin's link thread stops in its atexit handler; do not wait for it


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pair")
    p.add_argument("--dll", required=True)
    p.add_argument("--standin", required=True)
    p.add_argument("--count", type=int, default=20)
    p.add_argument("--timeout", type=float, default=20)
    c = sub.add_parser("console")
    for name in ("--dll", "--workdir", "--name", "--own-ip", "--peer"):
        c.add_argument(name, required=True)
    c.add_argument("--forcing", action="store_true")
    c.add_argument("--echo", action="store_true")
    c.add_argument("--count", type=int, default=20)
    c.add_argument("--timeout", type=float, default=20)
    q = sub.add_parser("partner")
    q.add_argument("--dll", required=True)
    q.add_argument("--standin", required=True)
    q.add_argument("--pass", dest="pass_no", type=int, default=2, help="the stand-in's test pass number")
    q.add_argument("--name", default="B")
    q.add_argument("--peer", default="A", help="the first console's name (its <name>.vaddr) or its address")
    q.add_argument("--own-ip", default="127.0.0.2")
    q.add_argument("--workdir", help="default <stand-in dir>/probe")
    q.add_argument("--timeout", type=float, default=60, help="seconds to wait for the peer, then to listen")
    h = sub.add_parser("hooks")
    h.add_argument("--dll", required=True)
    h.add_argument("--image", required=True, help="the lift's sa/image/image.json (module bases and build ids)")
    h.add_argument("--out", required=True, help="the hook file to write (a work folder, never the repo)")
    h.add_argument("--env", action="append", default=[], metavar="NAME=VALUE",
                   help="an EDEN_NX2_DUSK_* switch of the run the file is for (repeat)")
    h.add_argument("--words", action="store_true", help="write each site's expected word too")
    h.add_argument("--compare", metavar="FILE", help="a hook file to compare with (e.g. scripts/hooks/dusk_plugin.txt)")
    a = ap.parse_args()
    return {"pair": pair, "partner": partner, "console": console, "hooks": hooks}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
