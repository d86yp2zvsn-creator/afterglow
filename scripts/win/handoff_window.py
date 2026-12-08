"""Windows: the hand-off counters (HOS_HANDOFF_STATS=1) of a stretch of a run, summed over its intervals.

    python scripts/win/handoff_window.py RUN [RUN ...] [--route FILE --from r_<step> | --from REGEX[@N]]
                                         [--skip S] [--window S] [--threads NAME,NAME] [--top N]

RUN is a run folder (its game.log) or a game.log. The stretch is chosen as ab_run.py chooses its window: from the start
line (a route step's line, from the run's route.log or a scan of its game.log; or the Nth line matching REGEX; or the
log's first line), the `vi:` lines (every 5 s) are the clock, and a line counts when the clock is past --skip and not
past --skip + --window (0: to the end). So `--route ... --from r_imap --skip 2 --window 16` is the intermission map and
`--from r_go --skip 30 --window 90` phase I's A/B window, for any HOS_PROFILE interval (1 s lines are summed the same way
as 10 s ones).

Per run, as rates a second of the summed intervals (`handoff: over X s` lines):
  - the whole process: `nn::os mutex` wake-all unlocks / refused takes / refused waits, WaitAny pokes and empty
    wake-ups, the kernel's klock (takes, waited ms, longest) and its mutex hand-offs, and the signal-to-running latency
    per wait kind (count, mean, longest);
  - threads: blocked share of the stretch, then their wait kinds (ms a second, entries a second, sleeps, longest ms).
    MainThread and GXRenderThread always, then the --top most blocked; --threads names more;
  - threads in one wait for whole intervals (quiet), with the wait and how many intervals: a thread that is quiet in
    every interval to the end of a run that hangs is where to look (with HOS_KERNEL_LONG_WAITS' lines);
  - the `prof: cpu split` means, as ab_run.py reports them.
With two or more runs, a last table puts the process-wide rates side by side (base first: R0b, then R0).
Counted from the log only; nothing is run.
"""
import argparse
import collections
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ab_run  # noqa: E402  (its vi clock, route files and route lines)

OVER = re.compile(r"handoff: over ([\d.]+) s, by thread")
THREAD = re.compile(r"handoff: (?P<name>.+?)(?: \[core \d+: \d+ asks, \d+ shared\])?: blocked (?P<ms>[\d.]+) ms \(\d+%\)"
                    r"(?:, now in (?P<open>.+?) for [\d.]+ ms)?(?P<rest>(?:; .*)?)$")
KIND = re.compile(r"^(?P<what>.+?)(?P<tag> \[(?:busy|part)\])? (?P<ms>[\d.]+)/(?P<n>\d+)"
                  r"(?: \((?:(?P<sl>\d+)|found (?P<ok>\d+)[^)]*)\))? max (?P<max>[\d.]+)")
QUIET = re.compile(r"handoff: (\d+) threads in one wait the whole interval:(.*)$")
KLOCK = re.compile(r"handoff: kernel klock (\d+) takes, waited ([\d.]+) ms \(longest ([\d.]+)\), held ([\d.]+) ms "
                   r"\(longest ([\d.]+)\); (\d+) kernel mutex hand-offs to a waiter; mw_lock (\d+) takes, waited ([\d.]+) ms "
                   r"\(longest ([\d.]+)\)")
WAITANY = re.compile(r"handoff: WaitAny (\d+) pokes \(wake all\), (\d+) wake-ups with nothing ready, (\d+) re-polls with "
                     r"nothing, (\d+) found only by a re-poll; nn::os mutex (\d+) unlocks woke every sleeper, (\d+) takes "
                     r"refused \(free but owed\)(?:, (\d+) waits refused while free \(hand-off rule\) ([\d.]+) ms "
                     r"\(longest ([\d.]+)\))?")
SIGNAL = re.compile(r"handoff: signal to running, all threads \(count, mean / longest us\):(.*)$")
SIGNAL_ONE = re.compile(r"\s*(.+?) (\d+), ([\d.]+) / ([\d.]+)\s*$")
ALWAYS = ("MainThread", "GXRenderThread")


def start_line(a, folder, log):
    """the line the clock starts after (0: the log's first line), or None when the route step was not reached"""
    if not a.start:
        return 0
    if re.fullmatch(r"r_[A-Za-z0-9_]+", a.start):
        if not a.route:
            raise SystemExit("--from %s needs --route" % a.start)
        route = ab_run.load_route(a.route)
        if a.start[2:] not in {s["name"] for s in route["steps"]}:
            raise SystemExit("--from %s: the route has no step %s" % (a.start, a.start[2:]))
        lines = ab_run.route_lines(route, folder) if folder else ab_run.route_scan(route, log)["lines"]
        return lines.get(a.start[2:])
    m = re.fullmatch(r"(.*)@(\d+)", a.start)
    rx, nth = (m.group(1), int(m.group(2))) if m else (a.start, 1)
    rx = re.compile(rx)
    seen = 0
    with open(log, "rb") as f:
        for no, raw in enumerate(f, 1):
            if rx.search(raw.decode("utf-8", "replace")):
                seen += 1
                if seen == nth:
                    return no
    return None


def read(a, run):
    folder, log = (run, os.path.join(run, "game.log")) if os.path.isdir(run) else (None, run)
    if not os.path.isfile(log):
        raise SystemExit("%s: no game.log" % run)
    s = {"run": run, "wall": 0.0, "intervals": 0, "from": None, "clock": 0.0,
         "threads": collections.defaultdict(lambda: {"blocked": 0.0, "kinds": collections.OrderedDict(), "n": 0}),
         "quiet": collections.Counter(), "klock": [0] * 9, "waitany": [0] * 9, "signal": {}, "split": []}
    first = start_line(a, folder, log)
    if first is None:
        s["from"] = "not reached"
        return s
    s["from"] = first
    t = 0.0
    with open(log, "rb") as f:
        for no, raw in enumerate(f, 1):
            if no <= first:
                continue
            line = raw.decode("utf-8", "replace").rstrip("\r\n")
            m = ab_run.VI.search(line)
            if m:
                t += float(m.group(3))
                continue
            if t <= a.skip or (a.window and t > a.skip + a.window):
                continue
            s["clock"] = t
            if "handoff: " not in line:
                m = ab_run.SPLIT.search(line)
                if m:
                    s["split"].append([float(x) for x in m.groups()])
                continue
            line = line[line.index("handoff: "):]
            m = OVER.match(line)
            if m:
                s["wall"] += float(m.group(1))
                s["intervals"] += 1
                continue
            m = KLOCK.match(line)
            if m:
                g = m.groups()
                k = s["klock"]
                for i in (0, 1, 3, 5, 6, 7):
                    k[i] += float(g[i])
                for i in (2, 4, 8):
                    k[i] = max(k[i], float(g[i]))
                continue
            m = WAITANY.match(line)
            if m:
                g = [float(x) if x is not None else 0.0 for x in m.groups()]
                w = s["waitany"]
                for i in range(8):
                    w[i] += g[i]
                w[8] = max(w[8], g[8])
                continue
            m = SIGNAL.match(line)
            if m:
                for part in m.group(1).split(";"):
                    p = SIGNAL_ONE.match(part)
                    if not p:
                        continue
                    n, mean, top = int(p.group(2)), float(p.group(3)), float(p.group(4))
                    v = s["signal"].setdefault(p.group(1), [0, 0.0, 0.0])
                    v[0] += n
                    v[1] += n * mean
                    v[2] = max(v[2], top)
                continue
            m = QUIET.match(line)
            if m:
                for part in m.group(2).split(","):
                    q = re.match(r"\s*(.+) \((.*)\)\s*$", part)
                    if q:
                        s["quiet"][(q.group(1), q.group(2))] += 1
                continue
            m = THREAD.match(line)
            if m:
                th = s["threads"][m.group("name")]
                th["blocked"] += float(m.group("ms"))
                th["n"] += 1
                for part in m.group("rest").split("; ")[1:]:
                    k = KIND.match(part)
                    if not k:
                        continue
                    what = k.group("what") + (k.group("tag") or "")
                    v = th["kinds"].setdefault(what, [0.0, 0, 0, 0.0])
                    v[0] += float(k.group("ms"))
                    v[1] += int(k.group("n"))
                    v[2] += int(k.group("sl") or 0)
                    v[3] = max(v[3], float(k.group("max")))
    return s


def per_s(x, wall):
    return x / wall if wall else 0.0


def show(a, s):
    print("== %s" % s["run"])
    if s["from"] == "not reached":
        print("   the start (%s) is not in this run" % a.start)
        return
    wall = s["wall"]
    print("   from line %s, skip %g s, window %s: %d intervals, %.1f s summed (vi clock at the last line counted %.0f s)"
          % (s["from"], a.skip, ("%g s" % a.window) if a.window else "to the end", s["intervals"], wall, s["clock"]))
    if not s["intervals"]:
        print("   no `handoff:` lines in the stretch (HOS_HANDOFF_STATS=1 and HOS_PROFILE=<s> both set?)")
    if s["split"]:
        w = sum(x[0] for x in s["split"])
        mean = [sum(x[0] * x[i] for x in s["split"]) / w for i in range(1, 6)]
        print("   cpu split (%% of a core): game %.0f (MainThread %.0f), render %.0f, host %.0f, all %.0f (%d lines)"
              % tuple(mean + [len(s["split"])]))
    if not wall:
        return
    w = s["waitany"]
    print("   nn::os mutex, a second: %.0f unlocks woke every sleeper, %.0f takes refused (free but owed), %.0f waits "
          "refused while free (%.1f ms; longest %.1f)" % (per_s(w[4], wall), per_s(w[5], wall), per_s(w[6], wall),
                                                          per_s(w[7], wall), w[8]))
    print("   WaitAny, a second: %.0f pokes (wake all), %.0f wake-ups with nothing ready, %.0f re-polls with nothing, %.0f "
          "found only by a re-poll" % tuple(per_s(w[i], wall) for i in range(4)))
    k = s["klock"]
    print("   kernel, a second: klock %.0f takes, waited %.2f ms (%.2f %% of the time; longest %.3f ms), held %.2f ms "
          "(longest %.3f); %.0f mutex hand-offs to a waiter; mw_lock %.0f takes, waited %.2f ms (longest %.3f)"
          % (per_s(k[0], wall), per_s(k[1], wall), per_s(k[1], wall) / 10.0, k[2], per_s(k[3], wall), k[4],
             per_s(k[5], wall), per_s(k[6], wall), per_s(k[7], wall), k[8]))
    if s["signal"]:
        print("   signal to running (count a second, mean / longest us):")
        for what, (n, tot, top) in sorted(s["signal"].items(), key=lambda kv: -kv[1][0]):
            print("     %-34s %8.0f  %7.0f / %.0f" % (what, per_s(n, wall), tot / n if n else 0.0, top))
    names = list(ALWAYS) + [n for n in (a.threads.split(",") if a.threads else []) if n]
    ranked = sorted(s["threads"].items(), key=lambda kv: -kv[1]["blocked"])
    names += [n for n, _ in ranked if n not in names][:a.top]
    print("   threads (blocked: the waits that ended in the stretch, as a share of it; a wait counts in the interval it "
          "ends in, so a long one can make it over 100 %; per kind: ms a second / entries a second (sleeps a second), "
          "longest ms; `in N of M`: listed in N of the M intervals, more than M when threads share a name):")
    for n in names:
        th = s["threads"].get(n)
        if not th:
            print("     %-32s not listed in the stretch" % n)
            continue
        kinds = sorted(th["kinds"].items(), key=lambda kv: -kv[1][0])[:8]
        print("     %-32s blocked %4.0f %% (in %d of %d)%s" % (
            n, per_s(th["blocked"], wall * 10.0), th["n"], s["intervals"],
            "".join("; %s %.1f/%.0f (%.0f) %.1f" % (kw, per_s(v[0], wall), per_s(v[1], wall), per_s(v[2], wall), v[3])
                    for kw, v in kinds)))
    if s["quiet"]:
        top = s["quiet"].most_common(12)
        print("   in one wait for whole intervals (thread (wait): intervals of %d):" % s["intervals"])
        print("     " + "; ".join("%s (%s): %d" % (t, wt, c) for (t, wt), c in top)
              + ("; ... %d more" % (len(s["quiet"]) - len(top)) if len(s["quiet"]) > len(top) else ""))


def side_by_side(a, runs):
    rows = [("mutex wake-all unlocks /s", lambda s: per_s(s["waitany"][4], s["wall"])),
            ("mutex takes refused /s", lambda s: per_s(s["waitany"][5], s["wall"])),
            ("mutex waits refused /s", lambda s: per_s(s["waitany"][6], s["wall"])),
            ("WaitAny pokes /s", lambda s: per_s(s["waitany"][0], s["wall"])),
            ("klock takes /s", lambda s: per_s(s["klock"][0], s["wall"])),
            ("klock waited ms /s", lambda s: per_s(s["klock"][1], s["wall"])),
            ("klock longest ms", lambda s: s["klock"][2]),
            ("kernel hand-offs /s", lambda s: per_s(s["klock"][5], s["wall"])),
            ("MainThread blocked %", lambda s: per_s(s["threads"]["MainThread"]["blocked"], s["wall"] * 10.0)
             if "MainThread" in s["threads"] else float("nan")),
            ("GXRenderThread blocked %", lambda s: per_s(s["threads"]["GXRenderThread"]["blocked"], s["wall"] * 10.0)
             if "GXRenderThread" in s["threads"] else float("nan"))]
    kinds = sorted({k for s in runs for k in s["signal"]})
    print("== side by side (%s)" % ", ".join(os.path.basename(os.path.normpath(s["run"])) for s in runs))
    for label, f in rows:
        print("   %-28s %s" % (label, "  ".join("%12.2f" % f(s) if s["wall"] else "%12s" % "-" for s in runs)))
    for k in kinds:
        def mean(s, k=k):
            v = s["signal"].get(k)
            return v[1] / v[0] if v and v[0] else float("nan")
        print("   %-28s %s" % (("wake " + k)[:28] + "", "  ".join("%9.0f us" % mean(s) for s in runs)))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("runs", nargs="+", help="run folders (or game.logs)")
    ap.add_argument("--route", help="the route file the runs took (for --from r_<step>)")
    ap.add_argument("--from", dest="start", help="r_<step> (with --route), or REGEX[@N]: the Nth matching line")
    ap.add_argument("--skip", type=float, default=0.0, help="seconds on the vi clock left out after the start")
    ap.add_argument("--window", type=float, default=0.0, help="seconds counted after the skip (0: to the end)")
    ap.add_argument("--threads", help="more threads to list, comma separated")
    ap.add_argument("--top", type=int, default=6, help="the most blocked threads listed besides MainThread / GXRenderThread")
    a = ap.parse_args()
    runs = [read(a, r) for r in a.runs]
    for s in runs:
        show(a, s)
    if len(runs) > 1:
        side_by_side(a, runs)
    return 0


if __name__ == "__main__":
    sys.exit(main())
