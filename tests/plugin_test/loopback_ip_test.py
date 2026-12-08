"""HOS_LOOPBACK_IP without the game: tests/plugin_test/loopback_ip_test.c (the port's real host/nn_socket.c, hos_plugin*.c,
nn_nifm.c as a DLL) run inside this python, one child process per case (the knob is read once per process).

    python -B tests/plugin_test/loopback_ip_test.py --dll <ag_loopback_test.dll> --workdir <dir>
           [--plugin <ag_test_plugin.dll>]

Each child holds a TCP listener (HOS_FRONTDOOR_PORT, the guest connects to 127.0.0.1:443) and a UDP socket, both on
127.0.0.1, and reads the source address of what arrives; netstat of the child shows the guest's sockets. Cases:
  on     HOS_LOOPBACK_IP=127.0.0.2 (+ EDEN_NX2_BIND_IP the same), no plugin (the default forcing): binds, unbound
         sources and nifm on 127.0.0.2
  off    unset, every guest socket bound before it sends: everything 127.0.0.1, nothing on 127.0.0.2; with
         EDEN_NX2_BIND_IP=127.0.0.2 (no plugin loaded) the log names the mismatch
  auto   unset, unbound senders (rule K): the port binds them to 127.0.0.1 before the first send - no 0.0.0.0 in
         netstat (before rule K Windows bound them to 0.0.0.0)
  bad    HOS_LOOPBACK_IP=10.0.0.1: ignored with a log line, as off
  clamp  (--plugin) ag_test_plugin with AG_PLUGIN_NET=1 + AG_TEST_PLUGIN_NET=1, HOS_LOOPBACK_IP=127.0.0.2: a wildcard bind
         goes to 127.0.0.2, a bind to 127.0.0.1 stays, unbound sources 127.0.0.2; the guard puts the plugin's own
         wildcard bind on 127.0.0.2 and refuses its non-loopback connect / send
Every socket is bound before it sends (by the test, or in on / auto / clamp by the port's rule K): nothing holds 0.0.0.0
and nothing binds or sends outside 127.x. AG_PLUGIN_REAL_NET is never set."""
import argparse
import ctypes
import json
import os
import socket
import subprocess
import sys

NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def sockets_of(pid):
    out = subprocess.run(["netstat", "-ano"], capture_output=True, text=True, creationflags=NOWIN).stdout
    got = []
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 4 and f[0] in ("UDP", "TCP") and f[-1] == str(pid):
            got.append("%s %s -> %s" % (f[0], f[1], f[2] if f[0] == "TCP" else "*"))
    return got


def child(a):
    tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tcp.bind(("127.0.0.1", 0))
    tcp.listen(4)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(("127.0.0.1", 0))
    os.environ["HOS_FRONTDOOR_PORT"] = str(tcp.getsockname()[1])   # (before the DLL reads it)
    dll = ctypes.CDLL(a.dll)
    dll.ag_lb_open.restype = ctypes.c_char_p
    dll.ag_lb_open.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
    dll.ag_lb_close.restype = None
    seen = json.loads(dll.ag_lb_open(a.log.encode(), udp.getsockname()[1], 1 if a.unbound else 0).decode())
    arrived = {}
    tcp.settimeout(5)
    try:
        conn, src = tcp.accept()
        conn.settimeout(3)
        arrived[conn.recv(64).decode(errors="replace") or "tcp"] = src[0]
    except OSError as e:
        arrived["tcp error"] = str(e)
    udp.settimeout(3)
    for _ in range(2):
        try:
            data, src = udp.recvfrom(256)
            arrived[data.decode(errors="replace")] = src[0]
        except OSError as e:
            arrived["udp error"] = str(e)
            break
    socks = sockets_of(os.getpid())
    dll.ag_lb_close()
    print(json.dumps({"guest": seen, "arrived": arrived, "netstat": socks}))


def run_case(a, name, env_add, unbound):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))}
    env.update({"HOS_FORCE_ONLINE": "1"})
    env.update(env_add)
    log = os.path.join(a.workdir, "%s.log" % name)
    p = subprocess.run([sys.executable, "-B", os.path.abspath(__file__), "--child", "--dll", a.dll, "--log", log]
                       + (["--unbound"] if unbound else []),
                       env=env, capture_output=True, text=True, timeout=60, creationflags=NOWIN)
    try:
        res = json.loads(p.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        res = {"error": (p.stdout + p.stderr)[-2000:]}
    res["log"] = open(log, encoding="utf-8", errors="replace").read().splitlines() if os.path.exists(log) else []
    return res


def ip(v):
    return v.split(":")[0] if isinstance(v, str) else v


def judge(name, r, me):
    """checks for one case; me = the address every source and wildcard bind must have"""
    g, arr, ns = r.get("guest", {}), r.get("arrived", {}), r.get("netstat", [])
    out = []

    def ck(what, ok, detail=""):
        out.append((name, what, bool(ok), detail))

    if "error" in r:
        ck("child ran", False, r["error"])
        return out
    ck("wildcard bind -> %s" % me, g.get("bind_any_ret") == "0" and ip(g.get("bind_any")) == me, g.get("bind_any"))
    loop_want = "127.0.0.1" if name == "clamp" else me
    ck("bind 127.0.0.1 -> %s" % loop_want, g.get("bind_loop_ret") == "0" and ip(g.get("bind_loop")) == loop_want,
       g.get("bind_loop"))
    ck("sendto arrives from %s" % me, arr.get("sendto") == me, "arrived %s, guest name %s" % (arr.get("sendto"),
                                                                                                     g.get("sendto_src")))
    ck("sendmsg arrives from %s" % me, arr.get("sendmsg") == me,
       "arrived %s, guest name %s" % (arr.get("sendmsg"), g.get("sendmsg_src")))
    ck("unbound TCP connect to :443 reaches the front door port from %s" % me,
       g.get("connect_ret", "").startswith("0 ") and arr.get("connect") == me,
       "connect %s, arrived %s, guest name %s" % (g.get("connect_ret"), arr.get("connect"), g.get("connect_src")))
    ck("nifm own address %s" % me, g.get("nifm") == me, g.get("nifm"))
    on2 = [s for s in ns if s.split()[1].startswith("127.0.0.2:")]
    other = [s for s in ns if not s.split()[1].startswith("127.")]
    if me == "127.0.0.2":
        ck("netstat: guest sockets on 127.0.0.2", len(on2) >= 4, "; ".join(on2))
    else:
        ck("netstat: nothing on 127.0.0.2", not on2, "; ".join(on2))
    ck("netstat: nothing outside 127.x", not other, "; ".join(other))
    log = r.get("log", [])
    if name == "on" or name == "clamp":
        ck("log names the address", any("this game's loopback address 127.0.0.2" in l for l in log))
    if name == "on":
        ck("no address mismatch line (EDEN_NX2_BIND_IP = HOS_LOOPBACK_IP)", not any("but this game's loopback" in l
                                                                                 for l in log))
    if name == "off":
        ck("mismatch named (EDEN_NX2_BIND_IP=127.0.0.2, knob unset)",
           any("EDEN_NX2_BIND_IP=127.0.0.2 but this game's loopback address is 127.0.0.1" in l for l in log))
    if name == "auto":
        ck("rule K: the unbound UDP senders got 127.0.0.1, not 0.0.0.0",
           str(g.get("sendto_src")).startswith("127.0.0.1:") and str(g.get("sendmsg_src")).startswith("127.0.0.1:"),
           "%s, %s" % (g.get("sendto_src"), g.get("sendmsg_src")))
        ck("rule K: logged once per kind", sum("(udp) had no address" in l for l in log) == 1 and
           sum("(tcp) had no address" in l for l in log) == 1,
           "; ".join(l for l in log if "had no address" in l))
    if name == "bad":
        ck("log says the value is ignored", any("HOS_LOOPBACK_IP=10.0.0.1 is not a 127.x" in l for l in log))
    if name == "clamp":
        ck("network mode clamp (plugin loaded, AG_PLUGIN_NET=1)", g.get("net_mode") == "1", g.get("net_mode"))
        ck("guard: the plugin's own wildcard bind lands on 127.0.0.2",
           any("bind 0.0.0.0:0 -> 0, bound to 127.0.0.2:" in l for l in log),
           "; ".join(l for l in log if "ag_test_plugin: net:" in l))
        ck("guard: the plugin's connect / send outside loopback refused",
           any("udp connect 192.0.2.1:9 -> -1" in l for l in log) and any("sendto 0.0.0.0:9 -> -1" in l for l in log))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dll", required=True)
    ap.add_argument("--workdir")
    ap.add_argument("--plugin")
    ap.add_argument("--child", action="store_true")
    ap.add_argument("--log")
    ap.add_argument("--unbound", action="store_true")
    a = ap.parse_args()
    if a.child:
        child(a)
        return 0
    os.makedirs(a.workdir, exist_ok=True)
    # (name, env, the address every source must have, guest UDP senders unbound)
    cases = [("on", {"HOS_LOOPBACK_IP": "127.0.0.2", "EDEN_NX2_BIND_IP": "127.0.0.2"}, "127.0.0.2", True),
             ("off", {"EDEN_NX2_BIND_IP": "127.0.0.2"}, "127.0.0.1", False),
             ("auto", {}, "127.0.0.1", True), ("bad", {"HOS_LOOPBACK_IP": "10.0.0.1"}, "127.0.0.1", False)]
    if a.plugin:
        cases.append(("clamp", {"HOS_LOOPBACK_IP": "127.0.0.2", "EDEN_NX2_PLUGIN": os.path.abspath(a.plugin),
                                "AG_PLUGIN_NET": "1", "AG_TEST_PLUGIN_NET": "1"}, "127.0.0.2", True))
    results, checks = {}, []
    for name, env_add, me, unbound in cases:
        r = run_case(a, name, env_add, unbound)
        results[name] = r
        checks += judge(name, r, me)
    with open(os.path.join(a.workdir, "results.json"), "w", encoding="utf-8") as f:
        json.dump(results, f, indent=1)
    for name, what, ok, detail in checks:
        print("%-5s %-4s %s%s" % (name, "ok" if ok else "FAIL", what, (": " + detail) if detail else ""))
    for name in results:
        print("%s netstat: %s" % (name, "; ".join(results[name].get("netstat", []))))
    bad = [c for c in checks if not c[2]]
    print("loopback_ip_test: %s (%d checks, %d failed)" % ("PASS" if not bad else "FAIL", len(checks), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
