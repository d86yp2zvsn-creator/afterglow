"""Cross-play parity of the remote-movement smoothing (PLUGIN_PARITY.md), read from game logs: the port's game.log and / or
a Lichii v4600 client log (the thin client's `Dusk ...:` lines). Nothing is run.

    python scripts/win/parity_read.py LOG [LOG] [--ref REFLOG] [--min-frames N]

LOG is a run folder (its game.log) or a log file; the side (port / lichii) comes from the line format. Per side:
  - remote peers: the most `Dusk delay:` saw in one 10 s window, and in how many windows there was one;
  - the delay: the realtime mode (`Dusk realtime: ON mode N`), the delay mode (`Dusk delay: GAME PATCH armed ...: auto`),
    and over the windows with a peer the delay chosen (`now=`) and the 0x02 lateness p95 (`late_p95=`): median / max;
  - `Dusk replica:` (EDEN_NX2_DUSK_LATE_LOG=1): hold % and snap % over the replica windows with --min-frames frames or
    more (default 100), summed (frames-weighted), with the worst window; `Dusk replica: none` windows are counted;
  - the frame rate: `Dusk fps10:` (EDEN_NX2_DUSK_FPS_LOG / DUSK_FPS_LOG) median and range; without them, the port's 5 s
    `vi: ... fps` lines or Lichii's 5 s `Dusk fps: avg=` lines;
  - 0x02 (movement) sends: own, a second, from `Dusk echo: sends` (EDEN_NX2_DUSK_ECHO_LOG=1; else "not logged"); and
    the other side's, as received: new sender stamps a second per peer and their spacing (`Dusk late: ... type=02 gap`).
    The game sends 0x02 on a 30 Hz clock per movement group, whatever the frame rate (PLUGIN_PARITY.md section 5): own
    sends come in multiples of about 30 a second, received new stamps at about 30 a second per peer.
Verdict per side, against the reference (--ref: the owner's v4600 log; without it the side has no verdict, only numbers):
  - NO REMOTE: not proven - no window had a remote peer (peers=0 everywhere). Never PASS: the smoothing never ran.
  - NO DELAY LINES: not proven - the log has no `Dusk delay:` window lines (delay off, or an older client).
  - PASS - every check holds; CHECK - one or more do not (each is printed with why).
  Checks: the realtime mode and the delay mode equal the reference's; replica windows exist; hold % at most the
  reference's + 10 points and snap % at most the reference's + 3 points; received 0x02 new stamps 20-40 a second per peer
  (median). The frame rate is printed, not judged (a port paced at 60 is a different picture, not a failure).
Peer ids, keys and addresses in the logs are not printed.
"""
import argparse
import os
import re
import statistics
import sys

PORT_LINE = re.compile(r"^\[hos [^\]]*\] ")
LICHII_LINE = re.compile(r"^\[\s*[0-9.]+\] \S+ <\w+> ")
DELAY_ARMED = re.compile(r"Dusk delay: GAME PATCH armed[^:]*: (\w+)")
DELAY = re.compile(r"Dusk delay: now=([\d.]+) target=([\d.]+) late_p95=(-|[\d.]+) peers=(\d+) n=(\d+) mode=(\w+)")
REALTIME = re.compile(r"Dusk realtime: ON mode (\d+)")
REPLICA = re.compile(r"Dusk replica: id=\S+ frames=(\d+) hold=(\d+) \([\d.]+%\) snap=(\d+) \([\d.]+%\)")
REPLICA_NONE = re.compile(r"Dusk replica: none:")
FPS10 = re.compile(r"Dusk fps10: fps=([\d.]+)")
PORT_VI = re.compile(r"vi: \d+ frames presented \(([\d.]+) fps over the last ([\d.]+) s")
LICHII_FPS = re.compile(r"Dusk fps: avg=([\d.]+)")
ECHO_SENDS = re.compile(r"Dusk echo: sends \(([\d.]+) s;")
ECHO_OWN02 = re.compile(r"\b02 key=0x[0-9a-f]+ slot=255 n=(\d+) OWN KEY")
LATE_GAP = re.compile(r"Dusk late: peer=.*? id (\S+) type=02 gap n=(\d+) p50=[\d.]+ p95=[\d.]+ max=[\d.]+ over67=\d+ "
                      r"sgap p50=([\d.]+)")
LATE_N = re.compile(r"Dusk late: peer=.*? id (\S+) type=02 n=(\d+) p50=([\d.-]+) p95=([\d.-]+)")
LATE_WINDOW_S = 10.0   # (the late summary's window: dusk_client.cpp LateSummary, every 10 s)


def log_path(arg):
    p = os.path.join(arg, "game.log") if os.path.isdir(arg) else arg
    if not os.path.isfile(p):
        raise SystemExit("no log: %s" % p)
    return p


def med(v):
    return statistics.median(v) if v else None


def read(path, min_frames=100):
    s = {"path": path, "side": "?", "lines": 0, "armed": None, "realtime": None, "delay_windows": 0, "peer_windows": 0,
         "peers_max": 0, "now": [], "late_p95": [], "rep_frames": 0, "rep_hold": 0, "rep_snap": 0, "rep_windows": 0,
         "rep_worst_hold": None, "rep_worst_snap": None, "rep_none": 0, "fps10": [], "fps5": [], "fps_src": None,
         "own02": [], "echo_windows": 0, "rx_stamps": {}, "rx_sgap": [], "late02_p95": []}
    port = lichii = 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            s["lines"] += 1
            if s["lines"] <= 5000:
                if PORT_LINE.match(line):
                    port += 1
                elif LICHII_LINE.match(line):
                    lichii += 1
            if "Dusk " not in line and "vi: " not in line:
                continue
            m = DELAY.search(line)
            if m:
                s["delay_windows"] += 1
                peers = int(m.group(4))
                s["peers_max"] = max(s["peers_max"], peers)
                if peers > 0:
                    s["peer_windows"] += 1
                    s["now"].append(float(m.group(1)))
                    if m.group(3) != "-":
                        s["late_p95"].append(float(m.group(3)))
                continue
            m = DELAY_ARMED.search(line)
            if m:
                s["armed"] = m.group(1)
                continue
            m = REALTIME.search(line)
            if m:
                s["realtime"] = int(m.group(1))
                continue
            m = REPLICA.search(line)
            if m:
                fr, hold, snap = (int(x) for x in m.groups())
                if fr >= min_frames:
                    s["rep_windows"] += 1
                    s["rep_frames"] += fr
                    s["rep_hold"] += hold
                    s["rep_snap"] += snap
                    s["rep_worst_hold"] = max(s["rep_worst_hold"] or 0, 100.0 * hold / fr)
                    s["rep_worst_snap"] = max(s["rep_worst_snap"] or 0, 100.0 * snap / fr)
                continue
            if REPLICA_NONE.search(line):
                s["rep_none"] += 1
                continue
            m = FPS10.search(line)
            if m:
                s["fps10"].append(float(m.group(1)))
                continue
            m = PORT_VI.search(line) or LICHII_FPS.search(line)
            if m:
                s["fps5"].append(float(m.group(1)))
                continue
            m = ECHO_SENDS.search(line)
            if m:
                win = float(m.group(1)) or 10.0
                s["echo_windows"] += 1
                o = ECHO_OWN02.search(line)
                if o:
                    s["own02"].append(int(o.group(1)) / win)
                continue
            m = LATE_GAP.search(line)
            if m:
                s["rx_stamps"].setdefault(m.group(1), []).append(int(m.group(2)) / LATE_WINDOW_S)
                s["rx_sgap"].append(float(m.group(3)))
                continue
            m = LATE_N.search(line)
            if m and int(m.group(2)) > 0:
                s["late02_p95"].append(float(m.group(4)))
    s["side"] = "port" if port >= lichii and port else "lichii" if lichii else "?"
    s["fps_src"] = "fps10" if s["fps10"] else ("vi 5 s" if s["side"] == "port" else "Dusk fps 5 s") if s["fps5"] else None
    s["hold_pct"] = 100.0 * s["rep_hold"] / s["rep_frames"] if s["rep_frames"] else None
    s["snap_pct"] = 100.0 * s["rep_snap"] / s["rep_frames"] if s["rep_frames"] else None
    s["rx_rate"] = med([med(v) for v in s["rx_stamps"].values()])
    return s


def fmt(v, f="%.1f", none="-"):
    return none if v is None else f % v


def report(s, title):
    name = os.path.basename(s["path"])
    if name == "game.log":   # (a run folder: its name)
        name = os.path.basename(os.path.dirname(os.path.abspath(s["path"])))
    out = ["== %s: %s (%s, %d lines)" % (title, name, s["side"], s["lines"])]
    out.append("  remote peers: at most %d in a window; %d of %d delay windows had one" %
               (s["peers_max"], s["peer_windows"], s["delay_windows"]))
    out.append("  realtime mode: %s; delay mode: %s" % (fmt(s["realtime"], "%d", "off / not logged"),
                                                      s["armed"] or "off / not logged"))
    if s["peer_windows"]:
        out.append("  delay chosen (now=, windows with a peer): median %s ms, max %s ms; late_p95 median %s ms, max %s ms" %
                   (fmt(med(s["now"])), fmt(max(s["now"]) if s["now"] else None), fmt(med(s["late_p95"]), "%.0f"),
                    fmt(max(s["late_p95"]) if s["late_p95"] else None, "%.0f")))
    else:
        out.append("  delay chosen: no window with a remote peer")
    if s["rep_windows"]:
        out.append("  replica (windows of %s+ frames: %d, %d frames): hold %.1f %%, snap %.1f %% (worst window: hold %.1f %%, "
                   "snap %.1f %%); %d 'none' windows" % ("%d" % ARGS_MIN_FRAMES[0], s["rep_windows"], s["rep_frames"],
                                                       s["hold_pct"], s["snap_pct"], s["rep_worst_hold"],
                                                       s["rep_worst_snap"], s["rep_none"]))
    else:
        out.append("  replica: no window with a remote replica (%d 'none' windows%s)" %
                   (s["rep_none"], "" if s["rep_none"] else "; LATE_LOG off?"))
    fps = s["fps10"] or s["fps5"]
    if fps:
        out.append("  frame rate (%s, %d windows): median %.1f, range %.1f - %.1f" %
                   (s["fps_src"], len(fps), med(fps), min(fps), max(fps)))
    else:
        out.append("  frame rate: not logged")
    if s["own02"]:
        out.append("  own 0x02 sends a second (%d windows): median %.1f, range %.1f - %.1f (about 30 per movement group)" %
                   (len(s["own02"]), med(s["own02"]), min(s["own02"]), max(s["own02"])))
    else:
        out.append("  own 0x02 sends: not logged (EDEN_NX2_DUSK_ECHO_LOG=1 logs them)")
    if s["rx_stamps"]:
        out.append("  received 0x02 new stamps a second, per peer (median of peers' medians): %.1f over %d peer(s); "
                   "stamp spacing p50 median %.0f ms; lateness p95 median %s ms" %
                   (s["rx_rate"], len(s["rx_stamps"]), med(s["rx_sgap"]), fmt(med(s["late02_p95"]), "%.0f")))
    else:
        out.append("  received 0x02: none counted (no remote sender, or LATE_LOG off)")
    return out


def verdict(s, ref):
    if not s["delay_windows"]:
        return "NO DELAY LINES: not proven", ["no `Dusk delay:` window lines (delay off, or a client without them)"]
    if not s["peer_windows"]:
        return "NO REMOTE: not proven", ["no window had a remote peer (peers=0): the smoothing never ran against one"]
    if ref is None:
        return "NO VERDICT", ["no --ref given"]
    why = []
    if s["realtime"] != ref["realtime"]:
        why.append("realtime mode %s, the reference's %s" % (fmt(s["realtime"], "%d", "off / not logged"),
                                                             fmt(ref["realtime"], "%d", "off / not logged")))
    if s["armed"] != ref["armed"]:
        why.append("delay mode %s, the reference's %s" % (s["armed"] or "off / not logged", ref["armed"] or "off / not logged"))
    if not s["rep_windows"]:
        why.append("no replica window (LATE_LOG off, or no remote replica found)")
    elif ref["hold_pct"] is not None:
        if s["hold_pct"] > ref["hold_pct"] + 10:
            why.append("hold %.1f %% > the reference's %.1f %% + 10" % (s["hold_pct"], ref["hold_pct"]))
        if s["snap_pct"] > ref["snap_pct"] + 3:
            why.append("snap %.1f %% > the reference's %.1f %% + 3" % (s["snap_pct"], ref["snap_pct"]))
    if s["rx_rate"] is None:
        why.append("no received 0x02 counted")
    elif not 20 <= s["rx_rate"] <= 40:
        why.append("received 0x02 new stamps %.1f a second, not about 30" % s["rx_rate"])
    return ("PASS" if not why else "CHECK"), why


ARGS_MIN_FRAMES = [100]


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("logs", nargs="+", help="one or two run folders / logs (port and / or Lichii)")
    p.add_argument("--ref", help="the reference log (the owner's v4600 log)")
    p.add_argument("--min-frames", type=int, default=100, help="replica windows with fewer frames are left out")
    a = p.parse_args(argv)
    if len(a.logs) > 2:
        p.error("one or two logs")
    ARGS_MIN_FRAMES[0] = a.min_frames
    ref = read(log_path(a.ref), a.min_frames) if a.ref else None
    lines = []
    if ref:
        lines += report(ref, "reference")
    sides = [read(log_path(x), a.min_frames) for x in a.logs]
    results = []
    for i, s in enumerate(sides):
        lines += report(s, "side %d" % (i + 1))
        v, why = verdict(s, ref)
        results.append(v)
        lines.append("  VERDICT: %s%s" % (v, "".join("\n    - " + w for w in why)))
    if len(sides) == 2 and all(s["peer_windows"] for s in sides):
        a_, b_ = sides
        lines.append("== the two sides: hold %s / %s %%, snap %s / %s %%, delay median %s / %s ms, fps median %s / %s" %
                     (fmt(a_["hold_pct"]), fmt(b_["hold_pct"]), fmt(a_["snap_pct"]), fmt(b_["snap_pct"]),
                      fmt(med(a_["now"])), fmt(med(b_["now"])), fmt(med(a_["fps10"] or a_["fps5"])),
                      fmt(med(b_["fps10"] or b_["fps5"]))))
    print("\n".join(lines))
    return 0 if all(r == "PASS" for r in results) else 1


if __name__ == "__main__":
    sys.exit(main())
