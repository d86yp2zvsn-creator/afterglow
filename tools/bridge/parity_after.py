"""The after-run reader of the two-port and cross-play kits (H3, 2026-12-05). It runs H8's scripts/win/parity_read.py
on a run's game logs against the reference (the owner's v4600 log: the kit config holds its PATH only, never the log).
For a PC port + v4600 run, it also prints the v4600 side's replica hold % in the windows where the port ran under
30 fps, and where it had a frame over 100 ms (fps10 lines only). Those are the cross-play risk, and the port's own
numbers cannot show them. Nothing is run but parity_read.py. No ids, keys or addresses are printed.

    python tools/bridge/parity_after.py PORTLOG [OTHERLOG] [--ref REFLOG] [--out FILE]
    python tools/bridge/parity_after.py --selftest

PORTLOG / OTHERLOG: a run folder (its game.log) or a log file. Output: parity_read.py's lines, then this file's rows
(`PASS|FAIL|INFO <what> -- <detail>`):
- per side, parity_read's verdict: PASS -> PASS; CHECK -> FAIL with its reasons; NO REMOTE / NO DELAY LINES /
  NO VERDICT -> INFO "not proven";
- the reference: INFO with its realtime / delay modes and hold %. Its file is the owner's live log, and the next v4.6
  start moves it to eden_log.txt.old.txt, so the row says when it has no remote peer or no replica windows;
- the low-frame-rate rows (port + Lichii logs only).
How the two logs are lined up: the port's lines have no time, Lichii's have seconds since its start. Each side's
anchor is its first `Dusk delay:` window with a remote peer (peers > 0). The port's time after the anchor is the sum
of its frame windows (`Dusk fps10:` window=, else the 5 s `vi:` lines). A Lichii replica line at t covers (t-10, t].
That is about +-10 s; long loads with no frame lines make it worse.
Exit: 0 = every side PASS, 1 = otherwise, 2 = parity_read.py could not run.
"""
import argparse
import importlib.util
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
PARITY = os.path.join(REPO, "scripts", "win", "parity_read.py")
NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)
FPS_UNDER = 30.0
LONG_MS = 100.0
REPLICA_S = 10.0          # (a `Dusk replica:` line sums the 10 s before it: dusk_client.cpp LateReplicaWatch)
LICHII_TS = re.compile(r"^\[\s*([0-9.]+)\] ")
FPS10_WINDOW = re.compile(r"Dusk fps10: fps=([\d.]+) .*?worst_ms=([\d.]+) .*?window=([\d.]+) s")
# the port's switches for the reader (crossplay_port_v4600.cmd, two_port run with a reference): the echo log adds
# one hook (0x179e400, dusk_client.cpp CbHookOn) and the port's own 0x02 counts; FPS_LOG = `Dusk fps10:` lines in
# builds that have them (dusk-win 7c86791 / b39aa1a; not in a72e430, which has the 5 s `vi:` lines)
PORT_LOG_SWITCHES = (("EDEN_NX2_DUSK_ECHO_LOG", "1"), ("EDEN_NX2_DUSK_FPS_LOG", "1"))
KIT_LINE = "crossplay kit: port log switches"


def parity_read():
    spec = importlib.util.spec_from_file_location("parity_read", PARITY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def log_path(arg):
    p = os.path.join(arg, "game.log") if arg and os.path.isdir(arg) else arg
    return p if p and os.path.isfile(p) else None


def run_parity(logs, ref=None, timeout=300):
    """parity_read.py on the logs (and --ref): (exit code, its output)"""
    argv = [sys.executable, "-I", PARITY] + list(logs) + (["--ref", ref] if ref else [])
    try:
        r = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, cwd=REPO, creationflags=NOWIN)
        return r.returncode, r.stdout + (("\n--- stderr\n" + r.stderr) if r.stderr.strip() else "")
    except subprocess.TimeoutExpired:
        return -1, "parity_read.py timed out after %d s" % timeout


def verdicts(out):
    """[(side title, kind, verdict, [reasons])] from parity_read's output"""
    res, cur = [], None
    for line in out.splitlines():
        m = re.match(r"^== (side \d+): .*\((port|lichii|\?), \d+ lines\)", line)
        if m:
            cur = [m.group(1), m.group(2), None, []]
            res.append(cur)
            continue
        m = re.match(r"^  VERDICT: (.+)$", line)
        if m and cur:
            cur[2] = m.group(1).strip()
            continue
        m = re.match(r"^    - (.+)$", line)
        if m and cur and cur[2]:
            cur[3].append(m.group(1).strip())
    return [tuple(r) for r in res]


def ref_hold(out):
    m = re.search(r"^== reference: .*?$(?:\n  .*$)*?\n  replica \(.*?\): hold ([\d.]+) %", out, re.M)
    return float(m.group(1)) if m else None


def ref_row(out):
    """INFO about the reference from parity_read's reference block"""
    block = re.search(r"^== reference: .*$(\n  .*$)*", out, re.M)
    if not block:
        return ("INFO", "parity: the reference", "none given (the kit's PARITY_REF / AG_PARITY_REF): no verdicts")
    b = block.group(0)
    peers = re.search(r"remote peers: at most (\d+) in a window; (\d+) of (\d+)", b)
    modes = re.search(r"realtime mode: (.+?); delay mode: (.+)$", b, re.M)
    hold = ref_hold(out)
    usable = bool(peers and int(peers.group(2)) > 0 and hold is not None)
    detail = "realtime %s, delay %s, hold %s %%, %s of %s windows with a remote peer" % (
        modes.group(1) if modes else "?", modes.group(2) if modes else "?", "-" if hold is None else "%.1f" % hold,
        peers.group(2) if peers else "?", peers.group(3) if peers else "?")
    if not usable:
        detail += ("; NOT USABLE as the bar (no remote peer or no replica windows: the owner's live log may have moved "
                   "to eden_log.txt.old.txt - point PARITY_REF there)")
    return ("INFO", "parity: the reference (the owner's v4600 log)", detail)


def ref_info(path):
    """one line about a reference log for the kit's preflight (read with parity_read's reader, nothing printed from it
    but numbers): modes, hold %, windows with a peer, or why it cannot be the bar"""
    if not path or not os.path.isfile(path):
        return "NOT USABLE: no file at the PARITY_REF path"
    s = parity_read().read(path)
    text = "realtime %s, delay %s, hold %s %%, %d of %d windows with a remote peer, %.0f MB" % (
        "-" if s["realtime"] is None else s["realtime"], s["armed"] or "-",
        "-" if s["hold_pct"] is None else "%.1f" % s["hold_pct"], s["peer_windows"], s["delay_windows"],
        os.path.getsize(path) / 1e6)
    if not s["peer_windows"] or s["hold_pct"] is None:
        text += ("; NOT USABLE as the bar (no remote peer or no replica windows: the owner's live log may have moved to "
                 "eden_log.txt.old.txt - point PARITY_REF there)")
    return text


def side_rows(out, names):
    rows = []
    for (title, kind, v, why), name in zip(verdicts(out), names):
        what = "parity: %s: remote movement smoothing like the reference" % name
        if v == "PASS":
            rows.append(("PASS", what, "parity_read PASS"))
        elif v == "CHECK":
            rows.append(("FAIL", what, "parity_read CHECK: " + "; ".join(why)))
        else:
            rows.append(("INFO", what, "not proven: %s%s" % (v, (" (" + "; ".join(why) + ")") if why else "")))
    return rows


# ---- the v4600 side's hold where the port was slow ----

def port_windows(path, pr):
    """the port's frame windows in log order, on a time axis from its first frame line: (src, [(t0, t1, fps, worst)],
    anchor t or None). fps10 lines when the log has any (window= s, worst_ms=), else the 5 s vi: lines"""
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    fps10 = any("Dusk fps10:" in l for l in lines)
    t, wins, anchor = 0.0, [], None
    for line in lines:
        if fps10:
            m = FPS10_WINDOW.search(line)
            if m:
                fps, worst, dur = (float(x) for x in m.groups())
                wins.append((t, t + dur, fps, worst))
                t += dur
                continue
        else:
            m = pr.PORT_VI.search(line)
            if m:
                fps, dur = float(m.group(1)), float(m.group(2))
                wins.append((t, t + dur, fps, None))
                t += dur
                continue
        if anchor is None:
            m = pr.DELAY.search(line)
            if m and int(m.group(4)) > 0:
                anchor = t
    return ("fps10" if fps10 else "vi 5 s"), wins, anchor


def lichii_replicas(path, pr, min_frames=100):
    """(anchor ts or None, [(ts, frames, hold)] with frames >= min_frames, last ts)"""
    anchor, reps, last = None, [], None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = LICHII_TS.match(line)
            if not m:
                continue
            ts = float(m.group(1))
            last = ts
            if "Dusk " not in line:
                continue
            r = pr.REPLICA.search(line)
            if r:
                fr, hold, _snap = (int(x) for x in r.groups())
                if fr >= min_frames:
                    reps.append((ts, fr, hold))
                continue
            if anchor is None:
                d = pr.DELAY.search(line)
                if d and int(d.group(4)) > 0:
                    anchor = ts
    return anchor, reps, last


def pct(reps):
    fr = sum(r[1] for r in reps)
    return (100.0 * sum(r[2] for r in reps) / fr) if fr else None


def slow_rows(port_log, emu_log, ref_hold_pct=None, pr=None, min_frames=100):
    """INFO rows: the v4600 side's hold % in the port's slow windows, and in the rest of the match"""
    pr = pr or parity_read()
    src, wins, pa = port_windows(port_log, pr)
    ea, reps, last = lichii_replicas(emu_log, pr, min_frames)
    if pa is None or ea is None:
        return [("INFO", "parity: v4600 hold where the PC port was slow", "not lined up: no `Dusk delay:` window with a "
                 "remote peer in the %s log" % ("port's" if pa is None else "emulator's"))]
    off = ea - pa                     # (port time + off = Lichii time)
    match = [w for w in wins if w[1] > pa and (last is None or w[0] + off <= last)]
    reps = [r for r in reps if r[0] > ea]
    if not match or not reps:
        return [("INFO", "parity: v4600 hold where the PC port was slow", "no %s in the match" %
                 ("port frame windows" if not match else "v4600 replica windows of %d+ frames" % min_frames))]
    fps = sorted(w[2] for w in match)
    rows = [("INFO", "parity: lined up", "on each side's first window with a remote peer; the port's time = its frame "
             "windows (%s) after that; about +-10 s. Port in the match: %d windows, fps median %.1f, range %.1f - %.1f" %
             (src, len(match), fps[len(fps) // 2], fps[0], fps[-1]))]
    tests = [("under %d fps" % FPS_UNDER, lambda w: w[2] < FPS_UNDER)]
    if any(w[3] is not None for w in match):
        tests.append(("with a frame over %d ms" % LONG_MS, lambda w: w[3] is not None and w[3] > LONG_MS))
    bar = "" if ref_hold_pct is None else "; the reference: %.1f %%" % ref_hold_pct
    for name, test in tests:
        slow = [(w[0] + off, w[1] + off) for w in match if test(w)]
        what = "parity: v4600 hold where the PC port ran %s" % name
        if not slow:
            rows.append(("INFO", what, "the port never ran %s in the match (%d windows)" % (name, len(match))))
            continue
        inside = [r for r in reps if any(r[0] > lo and r[0] - REPLICA_S < hi for lo, hi in slow)]
        rest = [r for r in reps if r not in inside]
        secs = sum(hi - lo for lo, hi in slow)
        rows.append(("INFO", what, "%s over %d replica window(s) (%d of %d port windows, %.0f s); the rest of the "
                     "match: %s over %d%s" % (
                         "-" if pct(inside) is None else "%.1f %%" % pct(inside), len(inside), len(slow), len(match),
                         secs, "-" if pct(rest) is None else "%.1f %%" % pct(rest), len(rest), bar)))
    return rows


def read_run(port_log, other_log=None, ref=None, names=("PC port", "emulator"), save=None):
    """parity_read + the rows: (exit code, parity_read's output, rows)"""
    logs = [x for x in (port_log, other_log) if x]
    if not logs:
        return 2, "", [("INFO", "parity: not read", "no game log")]
    if not os.path.isfile(PARITY):
        return 2, "", [("FAIL", "parity: scripts/win/parity_read.py", "not in this tree (merge dusk-win ab79831)")]
    ref = ref if ref and os.path.isfile(ref) else None
    code, out = run_parity(logs, ref)
    if save:
        with open(save, "w", encoding="utf-8") as f:
            f.write(out)
    if code not in (0, 1):
        return 2, out, [("FAIL", "parity: parity_read.py ran", "exit %d: %s" % (code, out.strip()[-300:].replace(
            "\n", " | ")))]
    rows = [ref_row(out)] + side_rows(out, names)
    kinds = [k for _, k, _, _ in verdicts(out)]
    if other_log and kinds[:2] == ["port", "lichii"]:
        rows += slow_rows(port_log, other_log, ref_hold(out))
    return code, out, rows


def kit_line_echo(path, head=50):
    """the port ran with the echo log (the kit's first line in the port log, or the plugin's own echo summaries)"""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for i, line in enumerate(f):
                if i < head and line.startswith(KIT_LINE):
                    return "EDEN_NX2_DUSK_ECHO_LOG=1" in line
                if "Dusk echo: sends (" in line:
                    return True
    except OSError:
        pass
    return False


# ---- selftest (hand-written logs, no game) ----

def _write(path, lines):
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


def _delay(prefix, peers, i):
    return prefix + ("Dusk delay: now=%.1f target=%.1f late_p95=%s peers=%d n=%d mode=auto margin=25 G-R=66.7" %
                     (100 + i, 100 + i, "90" if peers else "-", peers, 300 if peers else 0))


def _head(prefix):
    return [prefix + "Dusk delay: GAME PATCH armed (owner pass only): auto, 0x02 lateness p95 (10 s) + 25 ms",
            prefix + "Dusk realtime: ON mode 3 - remote characters ..."]


def _late(prefix):
    return [prefix + "Dusk late: peer=entry 0x1 slot 1 id 7 type=02 gap n=300 p50=33 p95=40 max=60 over67=0 "
            "sgap p50=33", prefix + "Dusk late: peer=entry 0x1 slot 1 id 7 type=02 n=300 p50=50 p95=80 max=90 min=10 "
            "over67=3"]


def _port_log(path, fps_list, fps10=False, pre=2):
    """pre windows with peers=0, then one delay window with a peer per 10 s (two 5 s vi lines or one fps10 line)"""
    P = "[hos MainThread] Plugin <Info> "
    out = [KIT_LINE + ": EDEN_NX2_DUSK_ECHO_LOG=1 EDEN_NX2_DUSK_FPS_LOG=1"] + _head(P)
    for i, fps in enumerate([60.0] * pre + list(fps_list)):
        if fps10:
            out.append(P + "Dusk fps10: fps=%.1f frame_ms_avg=1.00 (= 1.0 presents/s) 1%%_low=1.0 fps (p99 1.00 ms) "
                       "worst_ms=%.1f speed=100%% frames=%d window=10.0 s" % (fps, 150.0 if fps < 30 else 20.0,
                                                                               int(fps * 10)))
        else:
            for _ in range(2):
                out.append("[hos GXRenderThread] vi: %d frames presented (%.1f fps over the last 5.0 s, interval 1)" %
                           (int(fps * 5), fps))
        out.append(_delay(P, 0 if i < pre else 1, i))
        if i >= pre:
            out.append(P + "Dusk replica: id=9 frames=%d hold=%d (1.0%%) snap=0 (0.0%%) count p50=4 max=6 lag p50=0 "
                       "p95=0 ms" % (int(fps * 10), int(fps * 10) // 10))
            out += _late(P)
    _write(path, out)


def _lichii_log(path, holds, start=500.0, pre=3):
    """pre windows with peers=0, then per 10 s a delay window with a peer and a replica line of 1000 frames"""
    def L(t):
        return "[%12.6f] Core.ARM <Info> core/arm/dynarmic/dusk_client.cpp:1:F: " % t
    out = _head(L(1.0))
    t = start
    for i in range(pre):
        t += 10
        out.append(_delay(L(t), 0, i))
    for i, h in enumerate(holds):
        t += 10
        out.append(_delay(L(t), 1, pre + i))
        out.append(L(t) + "Dusk replica: id=7 frames=1000 hold=%d (%.1f%%) snap=5 (0.5%%) count p50=4 max=6 lag p50=0 "
                   "p95=0 ms" % (h * 10, h))
        out += _late(L(t))
    _write(path, out)


def selftest():
    fails = []

    def ok(cond, what, detail=""):
        print(("ok   " if cond else "FAIL ") + what + ("" if cond else " -- " + str(detail)[-700:]))
        if not cond:
            fails.append(what)

    pr = parity_read()
    d = tempfile.mkdtemp(prefix="parity_after_")
    try:
        port, emu, ref = (os.path.join(d, n) for n in ("port.log", "eden_log.txt", "ref.txt"))
        # the port: 10 windows of the match, windows 4-6 under 30 fps; the v4600 side holds 40 % exactly then
        fps = [60, 60, 60, 60, 25, 22, 28, 60, 60, 60]
        _port_log(port, fps)
        _lichii_log(emu, [10 if f >= 30 else 40 for f in fps])
        _lichii_log(ref, [10] * 10)
        code, out, rows = read_run(port, emu, ref)
        r = {w: (v, dt) for v, w, dt in rows}
        ok(code in (0, 1) and "== reference:" in out, "parity_read ran with --ref", out)
        ok(r.get("parity: the reference (the owner's v4600 log)", ("", ""))[1].startswith("realtime 3, delay auto, hold "
           "10.0 %"), "the reference row: modes and hold", r)
        ok("parity: PC port: remote movement smoothing like the reference" in r and
           "parity: emulator: remote movement smoothing like the reference" in r, "a verdict row per side", r)
        slow = r.get("parity: v4600 hold where the PC port ran under 30 fps", ("", ""))[1]
        ok(slow.startswith("40.0 % over 3 replica window(s) (6 of 18 port windows, 30 s); the rest of the match: "
                           "10.0 % over 6; the reference: 10.0 %"), "under 30 fps: the v4600 hold in those windows", slow)
        ok("parity: v4600 hold where the PC port ran with a frame over 100 ms" not in r,
           "no long-frame row without fps10 lines", r)
        ok("vi 5 s" in r.get("parity: lined up", ("", ""))[1], "lined up on the vi lines", r)
        # fps10 lines: the long-frame row too
        _port_log(port, fps, fps10=True)
        code, out, rows = read_run(port, emu, ref)
        r = {w: (v, dt) for v, w, dt in rows}
        lf = r.get("parity: v4600 hold where the PC port ran with a frame over 100 ms", ("", ""))[1]
        ok(lf.startswith("40.0 % over 3 replica window(s) (3 of 9 port windows, 30 s)"), "fps10: the long-frame row", lf)
        # the port never slow
        _port_log(port, [60] * 10)
        _lichii_log(emu, [10] * 10)
        code, out, rows = read_run(port, emu, ref)
        r = {w: (v, dt) for v, w, dt in rows}
        ok(r.get("parity: v4600 hold where the PC port ran under 30 fps", ("", ""))[1].startswith(
            "the port never ran under 30 fps"), "never slow: said so", r)
        ok(r.get("parity: PC port: remote movement smoothing like the reference", ("",))[0] == "PASS" and code == 0,
           "a side like the reference: PASS row, exit 0", (code, r))
        # no remote peer on the emulator side: not lined up, NO REMOTE = INFO not proven
        _lichii_log(emu, [], pre=8)
        code, out, rows = read_run(port, emu, ref)
        r = {w: (v, dt) for v, w, dt in rows}
        ok(r.get("parity: emulator: remote movement smoothing like the reference", ("",))[0] == "INFO" and
           "NO REMOTE" in r["parity: emulator: remote movement smoothing like the reference"][1] and code == 1,
           "NO REMOTE: INFO not proven, exit 1", r)
        ok("not lined up" in r.get("parity: v4600 hold where the PC port was slow", ("", ""))[1],
           "no peer on one side: not lined up", r)
        # a worse port side: CHECK -> FAIL row
        _port_log(port, fps)
        with open(port, encoding="utf-8") as f:
            text = f.read()
        text = re.sub(r"Dusk replica: id=9 frames=(\d+) hold=\d+", lambda m: "Dusk replica: id=9 frames=%s hold=%d" % (
            m.group(1), int(m.group(1)) // 2), text)
        with open(port, "w", encoding="utf-8") as f:
            f.write(text)
        _lichii_log(emu, [10] * 10)
        code, out, rows = read_run(port, emu, ref)
        r = {w: (v, dt) for v, w, dt in rows}
        ok(r.get("parity: PC port: remote movement smoothing like the reference", ("", ""))[0] == "FAIL" and
           "hold 50.0 %" in r["parity: PC port: remote movement smoothing like the reference"][1],
           "a CHECK side: FAIL row with the reason", r)
        # no reference: NO VERDICT, INFO
        code, out, rows = read_run(port, emu, None)
        r = {w: (v, dt) for v, w, dt in rows}
        ok(r.get("parity: the reference", ("", ""))[1].startswith("none given"), "no reference: said so", r)
        ok(r.get("parity: PC port: remote movement smoothing like the reference", ("",))[0] == "INFO",
           "no reference: no verdict, INFO", r)
        # a reference without a remote peer (the owner's log moved): not usable
        _lichii_log(ref, [], pre=5)
        code, out, rows = read_run(port, emu, ref)
        r = {w: (v, dt) for v, w, dt in rows}
        ok("NOT USABLE" in r.get("parity: the reference (the owner's v4600 log)", ("", ""))[1],
           "a reference with no remote peer: NOT USABLE", r)
        # the echo switch from the kit line, else from the plugin's echo summaries
        ok(kit_line_echo(port), "the kit's first line says the echo log was on")
        _write(port, ["[hos host] start", "[hos MainThread] Plugin <Info> Dusk echo: sends (10.0 s; own key 0x1): ..."])
        ok(kit_line_echo(port), "the plugin's echo summary says it too")
        _write(port, [KIT_LINE + ": EDEN_NX2_DUSK_ECHO_LOG=0 EDEN_NX2_DUSK_FPS_LOG=1"])
        ok(not kit_line_echo(port), "the kit line with the echo log off")
        # no secrets in the output: ids / keys / addresses
        _port_log(port, fps)
        _lichii_log(emu, [10] * 10)
        code, out, rows = read_run(port, emu, ref)
        text = out + "\n".join("%s %s -- %s" % x for x in rows)
        ok(not re.search(r"0x[0-9a-f]{6,}|\b127\.0\.0\.\d+\b|id=\d", text), "no keys, ids or addresses printed", text)
    finally:
        import shutil
        shutil.rmtree(d, ignore_errors=True)
    print("ALL OK" if not fails else "%d FAILED" % len(fails))
    return 1 if fails else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("logs", nargs="*", help="the port's run folder / log, then the other side's (v4600 or a port)")
    ap.add_argument("--ref", default=os.environ.get("PARITY_REF") or os.environ.get("AG_PARITY_REF"),
                    help="the reference log (default: PARITY_REF / AG_PARITY_REF)")
    ap.add_argument("--out", help="also write parity_read's output and the rows here")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest()
    if not 1 <= len(a.logs) <= 2:
        ap.error("one or two logs")
    logs = [log_path(x) for x in a.logs]
    if not all(logs):
        raise SystemExit("parity_after: no log: %s" % ", ".join(x for x, l in zip(a.logs, logs) if not l))
    names = ("PC port", "emulator") if len(logs) == 2 else ("PC port",)
    code, out, rows = read_run(logs[0], logs[1] if len(logs) > 1 else None, a.ref, names)
    text = out.rstrip("\n") + "\n" + "\n".join("%s %s%s" % (v, w, (" -- " + dt) if dt else "") for v, w, dt in rows)
    print(text)
    if a.out:
        with open(a.out, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    return code


if __name__ == "__main__":
    sys.exit(main())
