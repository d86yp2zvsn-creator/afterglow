#!/usr/bin/env python3
"""The render thread's stalls in one or more runs, side by side: for an A/B of RX_VK_LOOKAHEAD / RX_VK_PIPE_FAST_FIRST.

Reads each run's game.log line by line (never whole) and reports:
  - slow frames (RX_VK_SLOW_LOG=<ms> in the run's environment): the longest gap between presents, the sum and count of
    the gaps at or over --gap ms, and the shader / pipeline waits inside them;
  - the worst burst: slow frames at most --burst presents apart, summed (a phase start's stall comes as several slow
    frames in a row, and the consoles drop the match when that whole run lasts too long, not one frame);
  - slow submits (always logged, over 15 ms, the first 80 after 600 presents): the longest and the sum;
  - whether the pipeline cache was read at the start (a cold run has none) and whether the program cache was thrown away;
  - the last pipelines line of the frame statistics, and the look-ahead / fast-first counts when they were on (with the
    look-ahead, under each listed slow frame what its walks found; RX_VK_TRANSLATE_URGENT's count of translations moved up).

Usage: scripts/win/stall_report.py <run folder or game.log> [...] [--gap MS] [--top N] [--burst PRESENTS]
"""
import argparse
import os
import re
import sys

SLOW_FRAME = re.compile(r"vk: slow frame at present (\d+): ([\d.]+) ms;")
SLOW_SUBMIT = re.compile(r"vk: slow submit: ([\d.]+) ms:(.*)")
FIELD = re.compile(r"(shader waits|pipeline waits) ([\d.]+)")
PCACHE = re.compile(r"vk: pipeline cache (.*)\((\d+) KB, (\w+)")
PIPES = re.compile(r"(\d+) pipelines \((\d+) ms\), (\d+) programs")
AHEAD = re.compile(r"vk: (look-ahead so far|fast-first so far): (.*)")
LA_FRAME = re.compile(r"vk: slow frame at present (\d+): look-ahead: (.*)")   # (what that frame's walks found)
URGENT = re.compile(r"vk: RX_VK_TRANSLATE_URGENT: (\d+) waited-for translations")


def log_of(path):
    return os.path.join(path, "game.log") if os.path.isdir(path) else path


def read(path, gap):
    r = {"frames": [], "submits": [], "pcache": "none read (cold)", "program_cache_reset": 0, "pipes": None, "ahead": {},
         "walks": 0, "la": {}, "urgent": 0}
    with open(log_of(path), "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if "vk: " not in line:
                continue
            m = LA_FRAME.search(line)
            if m:
                r["la"][int(m.group(1))] = m.group(2).strip()
                continue
            m = URGENT.search(line)
            if m:
                r["urgent"] = max(r["urgent"], int(m.group(1)))
                continue
            m = SLOW_FRAME.search(line)
            if m:
                waits = dict((k, float(v)) for k, v in FIELD.findall(line))
                r["frames"].append((float(m.group(2)), int(m.group(1)), waits.get("shader waits", 0.0), waits.get("pipeline waits", 0.0)))
                continue
            m = SLOW_SUBMIT.search(line)
            if m:
                waits = dict((k, float(v)) for k, v in FIELD.findall(m.group(2)))
                r["submits"].append((float(m.group(1)), waits.get("shader waits", 0.0), waits.get("pipeline waits", 0.0)))
                continue
            m = PCACHE.search(line)
            if m and "saved" not in line:
                r["pcache"] = "%s KB, %s" % (m.group(2), m.group(3))
                continue
            if "made by another translator" in line:
                r["program_cache_reset"] += 1
            if "vk: look-ahead " in line and "so far" not in line:
                r["walks"] += 1
            m = AHEAD.search(line)
            if m:
                r["ahead"][m.group(1)] = m.group(2).strip()
                continue
            m = PIPES.search(line)
            if m and "presents," in line:
                r["pipes"] = "%s pipelines (%s ms), %s programs" % m.groups()
    return r


def worst_burst(frames, apart):
    """The slow frames at most `apart` presents from the one before, summed: the largest such run"""
    best, cur = None, None
    for ms, present, sw, pw in sorted(frames, key=lambda x: x[1]):
        if cur and present - cur[3] <= apart:
            cur = [cur[0] + ms, cur[1] + 1, cur[2], present, cur[4] + sw, cur[5] + pw]
        else:
            cur = [ms, 1, present, present, sw, pw]
        if not best or cur[0] > best[0]:
            best = list(cur)
    return tuple(best)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--gap", type=float, default=200.0, help="a slow frame counted in the sum from this many ms (default 200)")
    ap.add_argument("--top", type=int, default=5, help="the longest slow frames listed (default 5)")
    ap.add_argument("--burst", type=int, default=30, help="slow frames at most this many presents apart are one burst (default 30)")
    args = ap.parse_args()
    for run in args.runs:
        if not os.path.exists(log_of(run)):
            sys.exit("stall_report: %s: no game.log" % run)
        r = read(run, args.gap)
        print("== %s" % run)
        print("   pipeline cache at the start: %s; program cache thrown away: %d time(s)" % (r["pcache"], r["program_cache_reset"]))
        fr = r["frames"]
        if fr:
            over = [x for x in fr if x[0] >= args.gap]
            longest = max(fr)
            print("   slow frames: longest %.0f ms (present %d); %d at %.0f ms or more, %.0f ms in all (shader waits %.0f, "
                  "pipeline waits %.0f)" % (longest[0], longest[1], len(over), args.gap, sum(x[0] for x in over),
                                            sum(x[2] for x in over), sum(x[3] for x in over)))
            b = worst_burst(fr, args.burst)
            print("   worst burst: %.0f ms in %d slow frame(s), presents %d-%d (shader waits %.0f, pipeline waits %.0f)" % b)
            for ms, present, sw, pw in sorted(fr, reverse=True)[:args.top]:
                print("     present %d: %.0f ms (shader waits %.0f, pipeline waits %.0f)" % (present, ms, sw, pw))
                if present in r["la"]:
                    print("       look-ahead: %s" % r["la"][present])
        else:
            print("   slow frames: none logged (was RX_VK_SLOW_LOG set?)")
        su = r["submits"]
        if su:
            print("   slow submits: longest %.0f ms, %d logged, %.0f ms in all (shader waits %.0f, pipeline waits %.0f)" %
                  (max(su)[0], len(su), sum(x[0] for x in su), sum(x[1] for x in su), sum(x[2] for x in su)))
        if r["pipes"]:
            print("   last frame statistics: %s" % r["pipes"])
        if r["walks"]:
            print("   look-ahead walks logged: %d" % r["walks"])
        for k, v in sorted(r["ahead"].items()):
            print("   %s: %s" % (k, v))
        if r["urgent"]:
            print("   translations moved to the front (RX_VK_TRANSLATE_URGENT): %d or more" % r["urgent"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
