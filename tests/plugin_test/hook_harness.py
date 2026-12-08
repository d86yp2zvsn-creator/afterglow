"""dusk_plugin's instruction hooks in the port without the game, one child process per case (dusk_plugin reads each
switch once): tests/plugin_test/hook_harness.c (the port's real host/hos_plugin.c + guard, nn_socket.c, nn_nifm.c and
this build's gen/a64_plugin.c, as a DLL) loads the real dusk_plugin.dll over the lift's image.bin and drives the
movement hooks the way the game's code reaches them.

    python -B tests/plugin_test/hook_harness.py --harness <ag_hook_harness.dll> --plugin <dusk_plugin.dll>
           --image <work>\\sa\\image\\image.bin --workdir <dir> [--switches <channel>\\nx2_switches.txt]

Cases (expected = the sites of this build that dusk_plugin's InstructionFor turns on for those switches):
  none     no switches: the five message / frame hooks only (5)
  auto     AG_PLUGIN_SWITCHES file with EDEN_NX2_DUSK_REPLICA_DELAY_MS=auto: + the three loads of R (8); each load
           serves R (the delay starts at retail 66.7 ms) into s<dst>, upper bits 0, and skips the ldr
  v4600    a file with the v4600 channel's two hook switches (DELAY_MS=auto, REPLICA_REALTIME=3) among others (quoted
           value, comment, a non-EDEN_NX2_ name that must be ignored): + the playback entry and the path site (10);
           the entry sets the frame step, that call's loads serve its clock, another replica's load its own word,
           30 frames of the path move the playback point and load it into s3
  envwins  the same file with EDEN_NX2_DUSK_REPLICA_REALTIME=0 in the environment: the environment wins (8)
  env      no file, the two switches in the environment (10): what the knob reproduces
  channel  (--switches) the channel's own file, read at run time; its values are never printed; expected from its
           hook switches by the same rules
Every case: the port's log must have `Dusk plugin: N instruction hook(s) registered` with no refusal and N of 14 armed
(plugin_log_check.py `hooks`, with --hooks N), the switches line where a file was given, and every socket of the child
on its loopback address (EDEN_NX2_BIND_IP = HOS_LOOPBACK_IP = 127.0.0.9: away from games and stand-ins on .1 / .2 /
.10). The plugin's link is a closed port on 127.0.0.1 (EDEN_NX2_DUSK_NET_WAIT_MS=0): no server, no match. The children
run inside this python (it has a firewall rule). AG_PLUGIN_REAL_NET is never set."""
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
HERE = os.path.dirname(os.path.abspath(__file__))
IP = "127.0.0.9"
BASE = 0x80000000
# dusk-plugin 7ef4ff2d4e HookCandidates() at the sites of a lift with scripts/hooks/dusk_plugin.txt (+ h8_test's nnMain)
SITE = {0xdb6080: "entry", 0xdb6158: "load", 0xdb6218: "load", 0xdb6798: "load", 0xdb69c0: "path",
        0x113ee80: "frame", 0x151ba5c: "movk", 0x179aac0: "smooth", 0x179e400: "echo", 0x1cd7340: "membersend",
        0x1cd79d0: "send", 0x1cd8014: "broadcast", 0x1cd8480: "recv", 0x1e0b7a0: "nnmain"}
BASE5 = {"frame", "membersend", "send", "broadcast", "recv"}

TEST_FILE = """# hook_harness: the v4600 channel's two movement switches among other lines
EDEN_NX2_VSYNC_HZ=240
 EDEN_NX2_DUSK_REPLICA_DELAY_MS = "auto"
EDEN_NX2_DUSK_REPLICA_REALTIME=3
EDEN_NX2_DUSK_REPLICA_DUMP=1
DUSK_FPS_LOG=1
EDEN_NX2_DUSK_LATE_LOG=
EDEN_NX2_PLUGIN=C:\\\\nowhere\\\\other.dll
"""
AUTO_FILE = "EDEN_NX2_DUSK_REPLICA_DELAY_MS=auto\n"


def switches_of(text):
    """NAME=VALUE as Lichii's ParseSwitchFile (later lines win)"""
    out = {}
    for line in text.splitlines():
        line = line.strip(" \t\r")
        if not line or line.startswith("#") or "=" not in line:
            continue
        name, value = line.split("=", 1)
        name, value = name.rstrip(" \t\r"), value.lstrip(" \t\r")
        if len(value) >= 2 and value[0] == value[-1] == '"':
            value = value[1:-1]
        if name:
            out[name] = value
    return out


def expected(sw):
    """the hook kinds dusk_plugin turns on for these switch values (dusk_client.cpp InstructionFor); approx = a switch
    whose parse this does not copy exactly"""
    def g(n):
        v = sw.get("EDEN_NX2_DUSK_" + n)
        return v.strip() if v is not None else ""
    d = g("REPLICA_DELAY_MS")
    rd = d in ("auto", "AUTO", "Auto") or bool(re.fullmatch(r"[+-]?(\d+\.?\d*|\.\d+)", d))
    glob = g("REPLICA_DELAY_SCOPE") == "global"
    r = g("REPLICA_REALTIME")[:1]
    rt = {"1": 1, "2": 2, "3": 3}.get(r, 0)
    on = set(BASE5)
    if rd and glob:
        on.add("movk")
    if (rd and not glob) or rt:
        on.add("load")
    if rt:
        on.add("entry")
    if rt >= 2:
        on.add("path")
    approx = []
    if g("ECHO_LOG") == "1" or g("CHR_WATCH"):
        on.add("echo")
        approx.append("echo")
    if g("SMOOTH_SHIFT_MS"):
        on.add("smooth")
        approx.append("smooth")
    if g("PC_PROBE"):
        approx.append("pc probes")
    count = sum(1 for k in SITE.values() if k in on)
    return on, count, rt, approx


def sockets_of(pid):
    out = subprocess.run(["netstat", "-ano"], capture_output=True, text=True, creationflags=NOWIN).stdout
    got = set()
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 4 and f[0] in ("UDP", "TCP") and f[-1] == str(pid):
            got.add("%s %s" % (f[0], f[1]))
    return got


def closed_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def free_udp(ip, port):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.bind((ip, port))
            return True
        except OSError:
            return False


def child(a):
    dll = ctypes.CDLL(a.harness)
    dll.ag_hook_run.restype = ctypes.c_char_p
    dll.ag_hook_run.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
    out = dll.ag_hook_run(a.image.encode(), a.log.encode(), int(a.behave))
    print("RESULT " + out.decode(), flush=True)
    os._exit(0)   # (the plugin's link threads stop in their atexit handlers; do not wait for them)


def run_case(a, name, files, env_extra, behave, want_count, want_kinds, note):
    wd = os.path.join(os.path.abspath(a.workdir), name)
    shutil.rmtree(wd, ignore_errors=True)
    os.makedirs(os.path.join(wd, "appdata"))
    plugin = os.path.join(wd, "dusk_plugin.dll")
    shutil.copy2(a.plugin, plugin)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("EDEN_", "DUSK_", "AG_", "HOS_"))}
    env.update(EDEN_NX2_PLUGIN=plugin, EDEN_APPDATA_ROAMING=os.path.join(wd, "appdata"), PYTHONUNBUFFERED="1",
               EDEN_NX2_DUSK_SHARE="net://127.0.0.1:%d/hooktest" % closed_port(), EDEN_NX2_DUSK_NET_WAIT_MS="0",
               EDEN_NX2_BIND_IP=IP, HOS_LOOPBACK_IP=IP)
    paths = []
    for i, f in enumerate(files):
        if isinstance(f, tuple):   # (a name, the text to write)
            p = os.path.join(wd, f[0])
            with open(p, "w", encoding="utf-8", newline="\n") as h:
                h.write(f[1])
            paths.append(p)
        else:
            paths.append(f)
    if paths:
        env["AG_PLUGIN_SWITCHES"] = ";".join(paths)
    env.update(env_extra)
    log = os.path.join(wd, "harness.log")
    outp = os.path.join(wd, "child.out")
    with open(outp, "w") as o:
        p = subprocess.Popen([sys.executable, "-B", os.path.abspath(__file__), "child", "--harness", a.harness,
                              "--image", a.image, "--log", log, "--behave", str(behave)], env=env, stdout=o,
                             stderr=subprocess.STDOUT, creationflags=NOWIN)
        seen = set()
        deadline = time.monotonic() + 120
        while p.poll() is None and time.monotonic() < deadline:
            seen |= sockets_of(p.pid)
            time.sleep(0.25)
        if p.poll() is None:
            p.kill()
    res = None
    for line in open(outp, errors="replace"):
        if line.startswith("RESULT "):
            res = json.loads(line[7:])
    rows = []

    def add(ok, what, detail=""):
        rows.append((ok, what, detail))

    if not res or not res.get("ok"):
        add(False, "harness ran", (res or {}).get("error") or open(outp, errors="replace").read()[-1500:])
        return rows
    armed = {int(s["addr"], 16) - BASE: s["armed"] for s in res["sites"]}
    kinds_on = sorted({SITE.get(o, hex(o)) for o, v in armed.items() if v})
    wrong = sorted("%s %#x" % (SITE.get(o, "?"), o + BASE) for o, v in armed.items()
                   if bool(v) != (SITE.get(o) in want_kinds))
    add(res["armed"] == want_count and not wrong, "armed %d of %d (expected %d)" % (res["armed"], res["site_count"],
                                                                                    want_count),
        "on: %s%s" % (", ".join(kinds_on), "; WRONG: " + ", ".join(wrong) if wrong else ""))
    sys.path.insert(0, HERE)
    import plugin_log_check as plc
    lines = open(log, encoding="utf-8", errors="replace").read().splitlines(True)
    for v, n, t in plc.check(lines, ip=IP, clamp=False, hooks=want_count):
        # ("address" = the plugin's `Instance bind address` line: written when its peer relay starts, which needs the
        # link; here there is none)
        if n in ("loaded", "mode", "guard", "guard binds", "hooks", "switches") and v != "INFO":
            add(v == "PASS", "log: " + n, t)
        elif n == "switches":
            add(True, "log: switches", t)
    rt = [l.strip() for l in lines if "Dusk realtime: ON mode" in l]
    add(bool(rt) == ("entry" in want_kinds), "log: dusk_plugin's realtime line %s" % (
        "present" if "entry" in want_kinds else "absent"), rt[0][:90] if rt else "none")
    if paths:
        sl = [l.strip() for l in lines if l.startswith("Plugin: switch")]
        add(bool(sl), "log: switch names", " | ".join(sl)[:400])
    for c in res["checks"]:
        add(c["ok"], c["check"], c.get("detail", ""))
    outside = sorted(x for x in seen if not x.split(" ", 1)[1].startswith("127."))
    add(not outside, "every socket of the child on loopback (netstat)", ", ".join(sorted(seen)) or "none seen")
    rows.insert(0, (True, "(info) plugin CRT loaded before boot: %s; switches in the process environment after boot: %s" % (
        bool(res["ucrt_before"]), ", ".join(k.replace("EDEN_NX2_DUSK_", "") for k, v in res["os_env"].items() if v) or
        "none"), note))
    return rows


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd")
    c = sub.add_parser("child")
    c.add_argument("--harness", required=True)
    c.add_argument("--image", required=True)
    c.add_argument("--log", required=True)
    c.add_argument("--behave", type=int, default=0)
    ap.add_argument("--harness")
    ap.add_argument("--plugin")
    ap.add_argument("--image")
    ap.add_argument("--workdir")
    ap.add_argument("--switches", help="a channel's nx2_switches.txt (read at run time; values never printed)")
    ap.add_argument("--only", help="run these cases only (comma list)")
    a = ap.parse_args()
    if a.cmd == "child":
        return child(a)
    for k in ("harness", "plugin", "image", "workdir"):
        if not getattr(a, k):
            ap.error("--%s is required" % k)
    if not free_udp(IP, 15500):
        raise SystemExit("UDP %s:15500 is in use" % IP)
    v46 = switches_of(TEST_FILE)
    cases = [
        ("none", [], {}, 0, *expected({})[:2], ""),
        ("auto", [("auto.txt", AUTO_FILE)], {}, 1, *expected(switches_of(AUTO_FILE))[:2], ""),
        ("v4600", [("nx2_switches.txt", TEST_FILE)], {}, 3, *expected(v46)[:2], ""),
        ("envwins", [("nx2_switches.txt", TEST_FILE)], {"EDEN_NX2_DUSK_REPLICA_REALTIME": "0"}, 1,
         *expected(dict(v46, EDEN_NX2_DUSK_REPLICA_REALTIME="0"))[:2], "REALTIME=0 in the environment"),
        ("env", [], {"EDEN_NX2_DUSK_REPLICA_DELAY_MS": "auto", "EDEN_NX2_DUSK_REPLICA_REALTIME": "3"}, 3,
         *expected(v46)[:2], "no file: the switches in the environment"),
    ]
    if a.switches:
        sw = switches_of(open(a.switches, encoding="utf-8", errors="replace").read())
        on, n, rt, approx = expected(sw)
        behave = 3 if rt >= 2 else 2 if rt else 1 if "load" in on else 0
        cases.append(("channel", [a.switches], {}, behave, on, n, "the channel's own file%s" % (
            "; expectation approximate for %s" % ", ".join(approx) if approx else "")))
    if a.only:
        keep = set(a.only.split(","))
        cases = [x for x in cases if x[0] in keep]
    bad = 0
    for name, files, env_extra, behave, kinds, count, note in cases:
        rows = run_case(a, name, files, env_extra, behave, count, kinds, note)
        fails = [r for r in rows if not r[0]]
        bad += bool(fails)
        print("case %s: %s" % (name, "PASS" if not fails else "FAIL"))
        for ok, what, detail in rows:
            print("  %-4s %s%s" % ("ok" if ok else "FAIL", what, " -- " + detail if detail else ""))
    print("logs: %s" % os.path.abspath(a.workdir))
    print("HOOK HARNESS: %s" % ("PASS" if not bad else "%d case(s) FAILED" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
