"""GXRenderThread's renderer stats of a run, read from game.log (no game run): one row per 120-present window (fps,
draws, passes, submits, GPU time, GPU-bound wait, the replay's split), then the means over the 3D windows (draws >=
--min-draws), and the DLSS stand-in's lines (did it set up, did the vk DLL replay its upscale). With --base <run> the
means of both runs side by side (e.g. a stand-in run against 20261205_150045Z, the hub at full output size).

    python scripts/win/gx_frame_read.py <run folder | game.log> [--base <run folder | game.log>] [--min-draws 500]
                                        [--rows all|3d|none] [--from REGEX|LINE] [--base-from REGEX|LINE]
                                        [--to REGEX|LINE] [--base-to REGEX|LINE]

--from: only the log after that line counts (a number: that game.log line, e.g. a route step's line from the run's
route.log or `ab_run.py route FILE --scan`; else the first line matching the regex), for the rows, the means and the
stand-in lines. --base-from does the same for --base (default: --from when it is a regex). --to / --base-to end the
stretch: nothing from that line on (a regex: its first match after --from), e.g. a phase's end.

Line formats read (afterglow_vk.dll, GXRenderThread, every 120 presents):
  vk: a frame's replay time (ms): submit S, present P, draw D, descriptors X, ..., memory sync M, queue submit Q, slot wait W
  vk: N presents, F fps; a frame: D draws (...), X dispatches, P passes, B barriers, S submits, U uploads (...), ...,
      GPU-bound wait G ms; ...
  vk: a frame: R full barriers recorded, L left out (...)[; C chunk splits, K clear breaks, H pass hazards]
  vk: a frame: full barriers by site, recorded / left out: <why> <file>:<line> R / L; ...   (the DLL from dusk-win 3e189f9 on)
  vk: a frame: game barriers narrowed N (recorded) + E (left out), kept full K (C of them in a compute recording mode) ...
      (only with RX_VK_GAME_BARRIER_NARROW=1, a DLL from dusk-win d5af5ba on)
  vk: GPU time T ms a frame (the longest submission L ms); ...
"barriers" is the game's NVN barriers a frame; "full barriers" the ones the vk DLL recorded (its own and the game's);
the bracketed counts and the by-site line come only from a DLL with 3e189f9 ("-" in the means before it). The by-site
means (recorded / left out a frame, over the 3D windows) are printed after the means. The game's barriers narrowed /
narrowed and left out / kept full (of them in a compute recording mode) are columns of the per-window table when a
window has that line, and means ("-" without it).
"""
import argparse
import os
import re
import sys

NUM = r"(-?[0-9.]+)"
REPLAY = ("submit", "present", "draw", "descriptors", "commands", "memory sync", "queue submit", "slot wait")
# (RX_VK_GAME_BARRIER_NARROW=1's line: the keys, their per-window table headers)
GAME_NARROW = (("game barriers narrowed", "narrowed"), ("game narrowed left out", "nar left"),
               ("game kept full", "kept full"), ("game kept full compute", "kept comp"))
GAME_NARROW_RE = re.compile(r"game barriers narrowed ([0-9.]+) \(recorded\) \+ ([0-9.]+) \(left out\), kept full ([0-9.]+)"
                            r"(?: \(([0-9.]+) of them in a compute recording mode\))?")


def game_narrow(line):
    """{key: value} of the RX_VK_GAME_BARRIER_NARROW=1 line (all None without one)"""
    m = GAME_NARROW_RE.search(line) if line else None
    return {k: (float(m.group(i + 1)) if m and m.group(i + 1) is not None else None) for i, (k, _) in enumerate(GAME_NARROW)}


def after(line, key):
    m = re.search(r"\b" + re.escape(key) + " " + NUM, line)
    return float(m.group(1)) if m else None


def before(line, key):
    m = re.search(NUM + " " + re.escape(key), line)
    return float(m.group(1)) if m else None


def log_path(p):
    return os.path.join(p, "game.log") if os.path.isdir(p) else p


def start_of(v):
    """--from: None, a line number (int), or a compiled regex"""
    if v is None:
        return None
    if v.isdigit():
        return int(v)
    try:
        return re.compile(v)
    except re.error as e:
        sys.exit("--from %s: %s" % (v, e))


def read(path, start=None, stop=None):
    """the rows of one log; start (start_of): only the lines after that line count; stop (start_of): none from that
    line on (a regex: its first match after start)"""
    rows, replay, presents, standin = [], "", "", {"setup": [], "upscale": [], "warn": 0, "resize": {}}
    full, sites, narrow = "", None, ""
    started = start is None
    with open(path, encoding="utf-8", errors="replace") as f:
        for no, line in enumerate(f, 1):
            if not started:
                started = no >= start if isinstance(start, int) else start.search(line) is not None
                continue
            if stop is not None and (no >= stop if isinstance(stop, int) else stop.search(line) is not None):
                break
            if "DLSS stand-in" in line:
                if "set up:" in line or "GetOptimalSettings" in line:
                    standin["setup"].append(line.split("] ", 1)[-1].strip())
                elif "vk: DLSS stand-in: upscale #" in line:
                    standin["upscale"].append(line.split("] ", 1)[-1].strip())
                elif "upscale between formats" in line or "its input format has no linear" in line:
                    standin["warn"] += 1
            if "rtset: Resize" in line:
                m = re.search(r"size ([0-9]+x[0-9]+)", line)
                if m:
                    standin["resize"][m.group(1)] = standin["resize"].get(m.group(1), 0) + 1
            if "GXRenderThread]" not in line:
                continue
            if "vk: a frame's replay time" in line:
                replay = line
            elif re.search(r"vk: [0-9]+ presents, ", line):
                presents, full, sites, narrow = line, "", None, ""
            elif "full barriers recorded" in line:
                full = line
            elif "full barriers by site" in line:
                sites = parse_sites(line.split("recorded / left out:", 1)[-1])
            elif "game barriers narrowed" in line:
                narrow = line
            elif "vk: GPU time " in line and presents:
                r = {"present#": before(presents, "presents,"), "fps": before(presents, "fps;"),
                     "draws": before(presents, "draws"), "dispatches": before(presents, "dispatches"),
                     "passes": before(presents, "passes"), "barriers (game)": before(presents, "barriers,"),
                     "full barriers": before(full, "full barriers recorded"),
                     "full left out": before(full, "left out"), "chunk splits": before(full, "chunk splits"),
                     "clear breaks": before(full, "clear breaks"), "pass hazards": before(full, "pass hazards"),
                     "submits": before(presents, "submits"), "uploads": before(presents, "uploads"),
                     "GPU ms": after(line, "GPU time"), "longest submission": after(line, "longest submission"),
                     "GPU-bound wait": after(presents, "GPU-bound wait"), "sites": sites}
                r.update(game_narrow(narrow))
                for k in REPLAY:
                    # (the first "submit" / "draw" / "present" after the colon are the replay's own fields)
                    r["r " + k] = after(replay.split("(ms):", 1)[-1], k) if replay else None
                if r["r submit"] is not None and r["r slot wait"] is not None:
                    r["r CPU (submit - slot wait)"] = r["r submit"] - r["r slot wait"]
                rows.append(r)
                presents, full, sites, narrow = "", "", None, ""   # (one row per window: its own counts only)
    return rows, standin


def parse_sites(text):
    """{site: (recorded, left out)} from the by-site line's tail ("pass start vk_draw.cpp:3058 98.2 / 40.1; ...")"""
    out = {}
    for part in text.split(";"):
        m = re.fullmatch(r"\s*(.+?) ([0-9.]+) / ([0-9.]+)\s*", part)
        if m:
            out[m.group(1)] = (float(m.group(2)), float(m.group(3)))
    return out


def means(rows, min_draws):
    sel = [r for r in rows if (r["draws"] or 0) >= min_draws]
    out = {}
    for k in (rows[0].keys() if rows else ()):
        if k in ("present#", "sites"):
            continue
        v = [r[k] for r in sel if r.get(k) is not None]
        out[k] = sum(v) / len(v) if v else None
    return len(sel), out


def site_means(rows, min_draws):
    """[(site, recorded, left out)] a frame over the 3D windows that have a by-site line (a site missing from a
    window's line counts 0 there), busiest first"""
    sel = [r for r in rows if (r["draws"] or 0) >= min_draws and r.get("sites") is not None]
    tot = {}
    for r in sel:
        for k, (m, l) in r["sites"].items():
            a = tot.setdefault(k, [0.0, 0.0])
            a[0] += m
            a[1] += l
    return sorted(((k, m / len(sel), l / len(sel)) for k, (m, l) in tot.items()), key=lambda x: (-x[1], -x[2]))


def show_standin(name, s):
    print("%s: %s" % (name, s["setup"][-1] if s["setup"] else "no DLSS stand-in set-up line (stand-in off, or not reached)"))
    print("%s: upscale replayed by the vk DLL (first 4 logged): %s" % (
        name, "; ".join(s["upscale"]) if s["upscale"] else "none logged (an older DLL, or no EvaluateDlss yet)"))
    print("%s: upscale format warnings: %d; rtset Resize sizes: %s" % (
        name, s["warn"], ", ".join("%s x%d" % kv for kv in s["resize"].items()) or "none"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run")
    ap.add_argument("--base", help="a run to compare the 3D-window means with")
    ap.add_argument("--min-draws", type=float, default=500)
    ap.add_argument("--rows", choices=("all", "3d", "none"), default="3d")
    ap.add_argument("--from", dest="start", help="only after this game.log line (a number) or the first line matching "
                                                 "this regex")
    ap.add_argument("--base-from", help="the same for --base (default: --from when it is a regex)")
    ap.add_argument("--to", help="none from this game.log line (a number) or the first line matching this regex after "
                                 "--from (e.g. the scene's end)")
    ap.add_argument("--base-to", help="the same for --base (default: --to when it is a regex)")
    a = ap.parse_args()
    start, stop = start_of(a.start), start_of(a.to)
    rows, s = read(log_path(a.run), start, stop)
    if not rows:
        sys.exit("no GXRenderThread 'vk: GPU time' lines in %s%s" % (
            log_path(a.run), " after --from %s" % a.start if a.start else ""))
    if a.start:
        print("run: from %s" % ("line %d" % start if isinstance(start, int) else "the first line matching %r" % a.start))
    if a.to:
        print("run: to %s" % ("line %d" % stop if isinstance(stop, int) else "the first line matching %r" % a.to))
    cols = ["present#", "fps", "draws", "passes", "submits", "GPU ms", "GPU-bound wait"] + ["r " + k for k in REPLAY]
    heads = {c: c.replace("r ", "")[:9] for c in cols}
    if any(r["game barriers narrowed"] is not None for r in rows):   # (RX_VK_GAME_BARRIER_NARROW=1)
        cols += [k for k, _ in GAME_NARROW]
        heads.update(GAME_NARROW)
    if a.rows != "none":
        print(" ".join("%9s" % heads[c] for c in cols))
        for r in rows:
            if a.rows == "all" or (r["draws"] or 0) >= a.min_draws:
                print(" ".join("%9s" % ("-" if r[c] is None else ("%.0f" % r[c] if c in ("present#", "draws", "passes", "submits")
                                                                   else "%.2f" % r[c])) for c in cols))
    show_standin("run", s)
    n, m = means(rows, a.min_draws)
    runs = [("run", n, m)]
    if a.base:
        bstart = start_of(a.base_from) if a.base_from else (start if not isinstance(start, int) else None)
        bstop = start_of(a.base_to) if a.base_to else (stop if not isinstance(stop, int) else None)
        if bstart is not None:
            print("base: from %s" % ("line %d" % bstart if isinstance(bstart, int) else "the first line matching %r"
                                     % bstart.pattern))
        if bstop is not None:
            print("base: to %s" % ("line %d" % bstop if isinstance(bstop, int) else "the first line matching %r"
                                   % bstop.pattern))
        brows, bs = read(log_path(a.base), bstart, bstop)
        show_standin("base", bs)
        bn, bm = means(brows, a.min_draws)
        runs.append(("base", bn, bm))
    else:
        brows = []
    print("means over the 3D windows (draws >= %g): %s" % (a.min_draws, ", ".join("%s %d windows" % (x, k) for x, k, _ in runs)))
    for k in m:
        line = "  %-28s" % ("replay " + k[2:] if k.startswith("r ") else k)
        for _, _, mm in runs:
            line += " %10s" % ("-" if mm.get(k) is None else "%.2f" % mm[k])
        if a.base and m.get(k) is not None and runs[1][2].get(k):
            line += "   (%+.0f%%)" % ((m[k] / runs[1][2][k] - 1) * 100)
        print(line)
    for name, rr in (("run", rows), ("base", brows)):
        sm = site_means(rr, a.min_draws)
        if sm:
            print("%s: full barriers by site, recorded / left out a frame (3D windows' mean; %.1f recorded in all):" % (
                name, sum(x[1] for x in sm)))
            for site, made, left in sm:
                print("  %-44s %7.1f / %7.1f" % (site, made, left))
        elif name == "run" or a.base:
            print("%s: no 'full barriers by site' lines (a vk DLL before dusk-win 3e189f9)" % name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
