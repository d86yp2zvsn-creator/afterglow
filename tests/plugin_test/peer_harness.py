"""Peer traffic through a plugin without the game: console A = tests/plugin_test/peer_harness.c (the port's real
host/hos_plugin.c + guard, nn_socket.c, nn_nifm.c as a DLL), console B = H3's `plugin_probe.py partner` (a Lichii-rules
thin client on 127.0.0.2), both on a local stand-in relay (scripts/online_standin.py with a relay). 127.0.0.1 only.

    python tests/plugin_test/peer_harness.py run --harness <ag_peer_harness.dll> --plugin <dusk_plugin.dll>
           --standin <stand-in dir> --workdir <dir> [--partner <plugin_probe.py>] [--count 50] [--timeout 60] [--clamp]

    python tests/plugin_test/peer_harness.py guard --harness <ag_peer_harness.dll> --plugin <ag_test_plugin.dll>
           --workdir <dir>

    python tests/plugin_test/peer_harness.py twoport --harness <ag_peer_harness.dll> --plugin <dusk_plugin.dll>
           --standin <stand-in dir> --workdir <dir> [--a-ip 127.0.0.2] [--b-ip 127.0.0.3] [--count 50] [--timeout 40]

`guard` checks host/hos_plugin_guard.c alone, no relay: the test plugin (AG_TEST_PLUGIN_NET=1) binds 0.0.0.0:0, connects
a UDP socket to 192.0.2.1:9 and sends to 0.0.0.0:9 at its init; the bind must land on 127.0.0.1 and the other two must be
refused by the guard (WSAENETUNREACH, a "Plugin guard:" line), not by Windows.

Both consoles run inside this python (it has a firewall rule): a socket the guard missed cannot raise a Security Alert.
A takes the stand-in's game_env.cmd (first test pass; values are never printed) plus EDEN_NX2_PLUGIN; AG_PLUGIN_NET is
unset (the loopback forcing) unless --clamp (AG_PLUGIN_NET=1: the plugin's addresses, clamped to loopback).
AG_PLUGIN_REAL_NET is never set. While A runs, netstat lists its sockets: every local address must be 127.x.

`twoport` = two games on one PC (H3's HOS_LOOPBACK_IP, dusk-win-bridge): both consoles are the port's code from this
DLL, A on HOS_LOOPBACK_IP = EDEN_NX2_BIND_IP = --a-ip (test pass 1), B (ag_peer_echo, AG_PLUGIN_NET=1) on --b-ip (pass 2).
A runs twice: AG_PLUGIN_NET unset (expected: STUN and peer datagrams fail, because the forcing sends the plugin's
answerer / proxies on --a-ip to 127.0.0.1) and AG_PLUGIN_NET=1 (expected: everything passes). netstat every 0.25 s:
a socket of A not on --a-ip or of B not on --b-ip stops both consoles at once. Build the DLL from host files that
have HOS_LOOPBACK_IP (dusk-win-bridge d0bcd88 or later)."""
import argparse
import ctypes
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time

NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def game_env(path):
    env = {}
    for line in open(path, encoding="utf-8", errors="replace"):
        m = re.match(r'\s*set\s+"?([A-Za-z0-9_]+)=(.*?)"?\s*$', line, re.I)
        if m:
            env[m.group(1)] = m.group(2)
    return env


def free_udp(ip, port):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.bind((ip, port))
            return True
        except OSError:
            return False


def sockets_of(pid):
    """the local addresses of pid's UDP and TCP sockets (netstat -ano)"""
    out = subprocess.run(["netstat", "-ano"], capture_output=True, text=True, creationflags=NOWIN).stdout
    got = set()
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 4 and f[0] in ("UDP", "TCP") and f[-1] == str(pid):
            got.add("%s %s" % (f[0], f[1]))
    return got


def loopback(local):
    addr = local.split(" ", 1)[1]
    host = addr.rsplit(":", 1)[0].strip("[]")
    return host.startswith("127.") or host == "::1"


def child(a):
    dll = ctypes.CDLL(a.harness)
    if a.mode == "guard":
        dll.ag_guard_run.restype = ctypes.c_char_p
        dll.ag_guard_run.argtypes = [ctypes.c_char_p]
        out = dll.ag_guard_run(a.log.encode())
    elif a.mode == "echo":
        dll.ag_peer_echo.restype = ctypes.c_char_p
        dll.ag_peer_echo.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
        out = dll.ag_peer_echo(a.workdir.encode(), a.log.encode(), b"A", int(a.timeout))
    else:
        dll.ag_peer_run.restype = ctypes.c_char_p
        dll.ag_peer_run.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
        out = dll.ag_peer_run(a.workdir.encode(), a.log.encode(), a.count, int(a.timeout))
    print("RESULT " + out.decode(), flush=True)
    os._exit(0)   # (the plugin's link threads stop in their atexit handlers; do not wait for them)


def run(a):
    wd = os.path.abspath(a.workdir)
    shutil.rmtree(wd, ignore_errors=True)
    os.makedirs(os.path.join(wd, "A"))
    if not free_udp("127.0.0.1", 15500) or (a.partner and not free_udp("127.0.0.2", 15500)):
        raise SystemExit("UDP 127.0.0.1:15500 or 127.0.0.2:15500 is in use (a game, a stand-in stub, plugin_probe pair?)")
    plugin = os.path.join(wd, "A", "dusk_plugin.dll")
    shutil.copy2(a.plugin, plugin)
    base = {k: v for k, v in os.environ.items() if not k.startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))}
    env = dict(base, **game_env(os.path.join(a.standin, "game_env.cmd")))
    env.update(EDEN_NX2_PLUGIN=plugin, EDEN_APPDATA_ROAMING=os.path.join(wd, "A", "appdata"), PYTHONUNBUFFERED="1")
    for k in ("AG_PLUGIN_NET", "AG_PLUGIN_REAL_NET", "EDEN_NX2_DUSK_SERVER_ID"):
        env.pop(k, None)
    if a.clamp:
        env["AG_PLUGIN_NET"] = "1"
    share = env.get("EDEN_NX2_DUSK_SHARE", "")
    if not re.fullmatch(r"net://127\.\d+\.\d+\.\d+(:\d+)?(/.*)?", share):
        raise SystemExit("game_env.cmd's EDEN_NX2_DUSK_SHARE is not a 127.x relay: refused")
    os.makedirs(env["EDEN_APPDATA_ROAMING"])
    procs = []
    if a.partner:
        bout = open(os.path.join(wd, "B.out"), "w")
        procs.append(("B", subprocess.Popen([sys.executable, "-B", a.partner, "partner", "--dll", a.plugin, "--standin",
                                             a.standin, "--workdir", wd, "--timeout", str(int(a.timeout))],
                                            stdout=bout, stderr=subprocess.STDOUT, creationflags=NOWIN), bout))
    aout = open(os.path.join(wd, "A.out"), "w")
    pa = subprocess.Popen([sys.executable, "-B", os.path.abspath(__file__), "child", "--harness", a.harness, "--workdir",
                           wd, "--log", os.path.join(wd, "A", "harness.log"), "--count", str(a.count), "--timeout",
                           str(a.timeout)], env=env, stdout=aout, stderr=subprocess.STDOUT, creationflags=NOWIN)
    procs.append(("A", pa, aout))
    seen = set()
    deadline = time.monotonic() + a.timeout * 4 + 60
    while pa.poll() is None and time.monotonic() < deadline:
        seen |= sockets_of(pa.pid)
        time.sleep(0.5)
    for name, p, f in procs:
        try:
            p.wait(timeout=max(5, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            p.kill()
            print("console %s did not finish: killed" % name)
        f.close()
    res = None
    for line in open(os.path.join(wd, "A.out"), errors="replace"):
        if line.startswith("RESULT "):
            res = json.loads(line[7:])
    if not res:
        print(open(os.path.join(wd, "A.out"), errors="replace").read()[-4000:])
        raise SystemExit("console A gave no result")
    outside = sorted(x for x in seen if not loopback(x))
    res["checks"].append({"check": "every socket of console A on loopback (netstat)", "ok": bool(seen) and not outside})
    alog = open(os.path.join(wd, "A", "harness.log"), errors="replace").read()
    guard = [l for l in alog.splitlines() if l.startswith(("Plugin guard:", "Plugin: the plugin's own", "Plugin: network mode"))]
    print("console A (the port's code%s): virtual address %s, partner %s" % (", AG_PLUGIN_NET=1" if a.clamp else "",
                                                                          res["vaddr"], res["peer"]))
    for c in res["checks"]:
        print("  %-4s %s" % ("ok" if c["ok"] else "FAIL", c["check"]))
    print("  sockets of A seen by netstat: %s" % ", ".join(sorted(seen)))
    if outside:
        print("  NOT LOOPBACK: %s" % ", ".join(outside))
    for l in guard:
        print("  " + l)
    if a.partner:
        # (B's own check wants every datagram from A's :15500; A's connected-socket test sends from another port)
        blines = [l.rstrip() for l in open(os.path.join(wd, "B.out"), errors="replace") if l.startswith(("console", "  "))]
        # (B's own check wants port 15500 only; A's connected-UDP step sends from a second port on purpose)
        blines = [l + "  (B's own check; A also sends from a second port on purpose)" if "FAIL datagrams arrive from"
                  in l else l for l in blines]
        print("\n".join(blines) if blines else "console B gave no summary (%s)" % os.path.join(wd, "B.out"))
        src = next((l for l in blines if l.strip().startswith("sources:")), "")
        ports = re.findall(r"'([\d.]+):(\d+)'", src)
        b_ok = bool(ports) and all(ip == res["vaddr"] for ip, _ in ports)
        res["checks"].append({"check": "console B got datagrams only from A's virtual address", "ok": b_ok})
        print("  %-4s console B got datagrams only from A's virtual address (ports %s)" %
              ("ok" if b_ok else "FAIL", ", ".join(sorted({p for _, p in ports}))))
    ok = all(c["ok"] for c in res["checks"])
    print("logs: %s (A.out, A\\harness.log, B.out)" % wd)
    print("PEER HARNESS: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


# A's checks that the forcing (AG_PLUGIN_NET unset) breaks on its own loopback address, and B's that follow from them
TWOPORT_FAIL_UNSET = ("STUN answer names the own virtual address:15500",
                      "connected UDP to the partner: echoes, getpeername = its virtual address:15500",
                      "every datagram echoed from the partner's virtual address:15500",
                      "datagrams arrive only from the partner's virtual address, all echoed")


def standin_passes(standin):
    st = json.load(open(os.path.join(standin, "standin.json")))
    if "relay" not in st:
        raise SystemExit("the stand-in runs without a relay")
    return list(json.load(open(st["relay"]["passes"])).items())


def relay_links_gone(standin, max_s=45):
    """wait until every link that joined the stand-in's relay has been dropped: a console's link outlives its process by
    the relay's silence timeout, and a new console with the same pass meanwhile shares its virtual address (the relay
    sends peer datagrams to one of the two only)"""
    log = os.path.join(json.load(open(os.path.join(standin, "standin.json")))["run"], "relay.log")
    end = time.monotonic() + max_s
    while True:
        text = open(log, errors="replace").read() if os.path.exists(log) else ""
        live = set(re.findall(r"conn #(\d+) key=\S+ room=\S+ v=\S+ joined", text)) - \
            set(re.findall(r"conn #(\d+) key=\S+ room=\S+ v=\S+ dropped", text))
        if not live or time.monotonic() >= end:
            return sorted(live, key=int)
        time.sleep(1)


def twoport_case(a, wd, net, env0, passes):
    """one A run (AG_PLUGIN_NET unset or 1) against a fresh B; returns (A result, B result, stop reason or None)"""
    shutil.rmtree(wd, ignore_errors=True)
    procs, outs, sock_seen = {}, {}, {"A": set(), "B": set()}
    for who, ip, pas in (("B", a.b_ip, passes[1]), ("A", a.a_ip, passes[0])):
        os.makedirs(os.path.join(wd, who, "appdata"))
        plugin = os.path.join(wd, who, "dusk_plugin.dll")
        shutil.copy2(a.plugin, plugin)
        env = dict(env0, EDEN_NX2_PLUGIN=plugin, EDEN_APPDATA_ROAMING=os.path.join(wd, who, "appdata"),
                   EDEN_NX2_BIND_IP=ip, HOS_LOOPBACK_IP=ip, PYTHONUNBUFFERED="1")
        if who == "B":
            env.update(EDEN_NX2_DUSK_TOKEN=pas[1], EDEN_NX2_DUSK_SELF_KEY=pas[0], EDEN_NX2_DUSK_CONSOLE=os.urandom(16).hex(),
                       AG_PLUGIN_NET="1")
        elif net:
            env["AG_PLUGIN_NET"] = "1"
        outs[who] = open(os.path.join(wd, who + ".out"), "w")
        cmd = [sys.executable, "-B", os.path.abspath(__file__), "child", "--harness", a.harness, "--workdir", wd,
               "--log", os.path.join(wd, who, "harness.log"), "--count", str(a.count), "--timeout", str(a.timeout)]
        procs[who] = subprocess.Popen(cmd + (["--mode", "echo"] if who == "B" else []), env=env, stdout=outs[who],
                                      stderr=subprocess.STDOUT, creationflags=NOWIN)
    stop = None
    want = {"A": a.a_ip, "B": a.b_ip}
    deadline = time.monotonic() + a.timeout * 4 + 60
    while any(p.poll() is None for p in procs.values()) and time.monotonic() < deadline and not stop:
        for who, p in procs.items():
            now = sockets_of(p.pid)
            sock_seen[who] |= now
            bad = sorted(x for x in now if x.split(" ", 1)[1].rsplit(":", 1)[0] != want[who])
            if bad:
                stop = "console %s has a socket off %s: %s" % (who, want[who], ", ".join(bad))
        time.sleep(0.25)
    for who, p in procs.items():
        if stop or time.monotonic() >= deadline:
            p.kill()
        try:
            p.wait(timeout=max(5, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            p.kill()
            print("console %s did not finish: killed" % who)
        outs[who].close()
    res = {}
    for who in ("A", "B"):
        for line in open(os.path.join(wd, who + ".out"), errors="replace"):
            if line.startswith("RESULT "):
                res[who] = json.loads(line[7:])
    return res.get("A"), res.get("B"), stop, sock_seen


def twoport(a):
    root = os.path.abspath(a.workdir)
    for ip in (a.a_ip, a.b_ip):
        if not re.fullmatch(r"127\.\d+\.\d+\.\d+", ip) or ip == "127.0.0.1":
            raise SystemExit("--a-ip / --b-ip must be loopback addresses other than 127.0.0.1")
    for ip, port in ((a.a_ip, 15500), (a.b_ip, 15500), ("127.0.0.1", 3478), ("127.0.0.1", 3479), (a.a_ip, 3478),
                     (a.a_ip, 3479), (a.b_ip, 3478), (a.b_ip, 3479)):
        if not free_udp(ip, port):
            raise SystemExit("UDP %s:%d is in use (a game with a plugin, plugin_probe, a stand-in stub?): stop that first"
                             % (ip, port))
    passes = standin_passes(a.standin)
    if len(passes) < 2:
        raise SystemExit("the stand-in needs two test passes")
    base = {k: v for k, v in os.environ.items() if not k.startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))}
    env0 = dict(base, **game_env(os.path.join(a.standin, "game_env.cmd")))
    for k in ("AG_PLUGIN_NET", "AG_PLUGIN_REAL_NET", "EDEN_NX2_DUSK_SERVER_ID"):
        env0.pop(k, None)
    share = env0.get("EDEN_NX2_DUSK_SHARE", "")
    if not re.fullmatch(r"net://127\.0\.0\.1:\d+(/.*)?", share) or env0.get("HOS_FRONTDOOR_PORT") == "18443":
        raise SystemExit("game_env.cmd: the share is not a 127.0.0.1 relay or the front door is 18443: refused")
    verdict = True
    for name, net in (("AG_PLUGIN_NET unset", None), ("AG_PLUGIN_NET=1", "1")):
        wd = os.path.join(root, "net1" if net else "unset")
        live = relay_links_gone(a.standin)
        if live:
            raise SystemExit("the relay still has links of an earlier run (conn #%s): try again later" % ", #".join(live))
        ra, rb, stop, seen = twoport_case(a, wd, net, env0, passes)
        print("== %s: A on %s (pass 1), B on %s (pass 2, AG_PLUGIN_NET=1); logs %s" % (name, a.a_ip, a.b_ip, wd))
        if stop:
            print("STOPPED: %s" % stop)
            print("TWOPORT: STOPPED")
            return 2
        for who, r in (("A", ra), ("B", rb)):
            if not r:
                print("  console %s gave no result (%s)" % (who, os.path.join(wd, who + ".out")))
                verdict = False
                continue
            print("  console %s: virtual address %s, partner %s%s" % (who, r["vaddr"], r["peer"],
                  ", sources %s" % ", ".join(r.get("sources", [])) if who == "B" else ""))
            for c in r["checks"]:
                expect = not (not net and c["check"] in TWOPORT_FAIL_UNSET)
                verdict &= c["ok"] == expect
                print("  %-4s %s%s" % ("ok" if c["ok"] else "FAIL", c["check"],
                                       "" if c["ok"] == expect else "   <- not as predicted"))
        if ra and rb and net:
            b_ok = bool(rb.get("sources")) and all(x.rsplit(":", 1)[0] == ra["vaddr"] for x in rb["sources"])
            verdict &= b_ok
            print("  %-4s console B got datagrams only from A's virtual address" % ("ok" if b_ok else "FAIL"))
        for who, ip in (("A", a.a_ip), ("B", a.b_ip)):
            ok = bool(seen[who]) and all(x.split(" ", 1)[1].rsplit(":", 1)[0] == ip for x in seen[who])
            verdict &= ok
            print("  %-4s every socket of %s on %s (netstat): %s" % ("ok" if ok else "FAIL", who, ip,
                                                                    ", ".join(sorted(seen[who]))))
        for who in ("A", "B"):
            for l in open(os.path.join(wd, who, "harness.log"), errors="replace").read().splitlines():
                if l.startswith(("Plugin guard:", "Plugin: network mode", "net: this game's loopback")) or \
                        "had no address before" in l or "EDEN_NX2_BIND_IP=" in l:
                    print("  %s| %s" % (who, l))
    print("TWOPORT: %s (unset: STUN and peer traffic fail as predicted; AG_PLUGIN_NET=1: all pass)"
          % ("PASS" if verdict else "FAIL"))
    return 0 if verdict else 1


def guard(a):
    wd = os.path.abspath(a.workdir)
    shutil.rmtree(wd, ignore_errors=True)
    os.makedirs(wd)
    plugin = os.path.join(wd, os.path.basename(a.plugin))
    shutil.copy2(a.plugin, plugin)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))}
    env.update(EDEN_NX2_PLUGIN=plugin, AG_TEST_PLUGIN_NET="1", PYTHONUNBUFFERED="1")
    log = os.path.join(wd, "guard.log")
    p = subprocess.run([sys.executable, "-B", os.path.abspath(__file__), "child", "--mode", "guard", "--harness",
                        a.harness, "--workdir", wd, "--log", log], env=env, capture_output=True, text=True,
                       creationflags=NOWIN, timeout=60)
    text = open(log, errors="replace").read()
    want = [("the test plugin's imports wrapped", r"own sockets are kept on loopback before its init: [1-9]\d* import"),
            ("bind 0.0.0.0:0 lands on 127.0.0.1", r"net: bind 0\.0\.0\.0:0 -> 0, bound to 127\.0\.0\.1:\d+"),
            ("udp connect 192.0.2.1:9 refused by the guard", r"Plugin guard: connect to 192\.0\.2\.1:9 refused"),
            ("  ... with WSAENETUNREACH", r"udp connect 192\.0\.2\.1:9 -> -1 \(error 10051\)"),
            ("sendto 0.0.0.0:9 refused by the guard", r"Plugin guard: sendto 0\.0\.0\.0:9 refused"),
            ("  ... with WSAENETUNREACH", r"sendto 0\.0\.0\.0:9 -> -1 \(error 10051\)")]
    ok = True
    for what, rx in want:
        hit = re.search(rx, text) is not None
        ok &= hit
        print("  %-4s %s" % ("ok" if hit else "FAIL", what))
    for line in text.splitlines():
        if line.startswith(("Plugin guard:", "Plugin <Info> ag_test_plugin: net:")):
            print("  | " + line)
    if p.returncode != 0:
        print("  child exit %d: %s" % (p.returncode, (p.stdout + p.stderr).strip()[-400:]))
        ok = False
    print("log: %s\nGUARD: %s" % (log, "PASS" if ok else "FAIL"))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--harness", required=True)
    r.add_argument("--plugin", required=True)
    r.add_argument("--standin", required=True)
    r.add_argument("--workdir", required=True)
    r.add_argument("--partner", help="H3's tools/bridge/plugin_probe.py: starts console B with it")
    r.add_argument("--count", type=int, default=50)
    r.add_argument("--timeout", type=float, default=60)
    r.add_argument("--clamp", action="store_true", help="AG_PLUGIN_NET=1 (the plugin's addresses, loopback clamp)")
    t = sub.add_parser("twoport")
    for n in ("--harness", "--plugin", "--standin", "--workdir"):
        t.add_argument(n, required=True)
    t.add_argument("--a-ip", default="127.0.0.2")
    t.add_argument("--b-ip", default="127.0.0.3")
    t.add_argument("--count", type=int, default=50)
    t.add_argument("--timeout", type=float, default=40)
    g = sub.add_parser("guard")
    for n in ("--harness", "--plugin", "--workdir"):
        g.add_argument(n, required=True)
    c = sub.add_parser("child")
    for n in ("--harness", "--workdir", "--log"):
        c.add_argument(n, required=True)
    c.add_argument("--mode", default="peer")
    c.add_argument("--count", type=int, default=50)
    c.add_argument("--timeout", type=float, default=60)
    a = ap.parse_args()
    return {"run": run, "guard": guard, "twoport": twoport, "child": child}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
