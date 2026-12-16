#!/usr/bin/env python3
"""The keep-list of AG_LIFT_MARK_KEEP from a counting build's dumps (build.py AFTERGLOW_MARKS=count, host/hos_marks.c).

  python scripts/marks_keep.py --map <work>\\duskbloods_game.map <run>\\marks_writers.txt [more dumps] -o keep.txt
  python scripts/marks_keep.py --add keep.txt --audit <run>\\marks_audit.txt -o keep2.txt

A marks_writers.txt line is a store site: the rva of its return address, when it was first seen (ms), two counts, a
guest page. Each rva is named with the link map of THE EXE THAT WROTE THE DUMP; lifted functions f_<addr> go on the
list, anything else (runtime helpers, host code: they always mark) is printed. A marks_audit.txt line (--audit) names
a lifted function by its guest address already: every one goes on the list, no map needed. Also printed: how many functions were new in each
minute of each dump, which is the evidence for or against the set having stopped growing.

  python scripts/marks_keep.py --map <map> --ran <run>\\marks_ran.txt [--ran ...] <writers dumps> -o keep.txt

With --ran (marks_ran.txt: every marked store site that ran) the list is turned round: EVERY lifted function of the
map keeps its marks, except those that ran a marked store and were never seen writing a GPU-visible page. A function
the runs did not reach keeps its marks. Use this for a list made from little play.
The dumps and the list are addresses of the game's code: they stay in the work folder, never in git.
"""
import argparse
import collections
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "win"))
from prof_report import Map  # noqa: E402

LIFTED = re.compile(r"f_([0-9a-f]{8})")


def read_dump(path):
    """[(rva, first_ms, count a, count b, page)]"""
    rows = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            w = line.split("#")[0].split()
            if len(w) >= 4:
                rows.append((int(w[0], 16), int(w[1]), int(w[2]), int(w[3]), int(w[4], 16) if len(w) > 4 else 0))
    return rows


def read_keep(path):
    keep = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            for w in line.split("#")[0].split():
                keep[int(LIFTED.fullmatch(w).group(1) if LIFTED.fullmatch(w) else w, 16)] = "from %s" % os.path.basename(path)
    return keep


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("dumps", nargs="*", help="marks_writers.txt files of ONE exe")
    p.add_argument("--map", help="that exe's link map (AFTERGLOW_LINK_MAP=1)")
    p.add_argument("--audit", action="append", default=[], help="a marks_audit.txt of an audit build")
    p.add_argument("--add", action="append", default=[], help="an earlier keep-list to extend")
    p.add_argument("--ran", action="append", default=[], help="a marks_ran.txt of the same exe: keep every function "
                   "not seen running clean")
    p.add_argument("-o", "--out", required=True)
    a = p.parse_args()
    if (a.dumps or a.ran) and not a.map:
        p.error("marks_writers.txt and marks_ran.txt dumps need --map")
    if a.ran and not a.audit:
        p.error("--ran requires --audit: a single session's clean list can drop marks on a routine that writes GPU "
                "memory in another scene; run an AFTERGLOW_MARKS=audit build first")
    m = Map(a.map) if a.map else None
    if m is not None and not m.rva:
        sys.exit("%s: no symbols read" % a.map)
    keep, other = {}, collections.Counter()
    for path in a.add:
        keep.update(read_keep(path))
    known = len(keep)
    for path in a.audit:
        rows = read_dump(path)
        new = [r for r in rows if r[0] > 1 and r[0] not in keep]
        for fn, ms, pages, missed, page in rows:
            if fn > 1:
                keep.setdefault(fn, "audit: %d GPU pages written, %d with no mark, first seen %.0f s in %s"
                                % (pages, missed, ms / 1000, os.path.basename(path)))
        print("%s: %d functions off the list wrote GPU-visible pages (%d new here), %d pages had no mark at all%s"
              % (path, len([r for r in rows if r[0] > 1]), len(new), sum(r[3] for r in rows),
                 "; some writers were not known (entry 00000001)" if any(r[0] <= 1 for r in rows) else ""))
    for path in a.dumps:
        rows = read_dump(path)
        first = {}
        for rva, ms, ca, cb, page in rows:
            name, _ = m.lookup(rva - 1)   # (a return address: the call before it is in the function)
            f = LIFTED.match(name)
            if not f:
                other[name] += ca
                continue
            e = int(f.group(1), 16)
            s = first.setdefault(e, [ms, 0, 0, 0])
            s[0], s[1], s[2], s[3] = min(s[0], ms), s[1] + 1, s[2] + ca, s[3] + cb
        new = [e for e in first if e not in keep]
        for e, (ms, sites, ca, cb) in first.items():
            keep.setdefault(e, "%d sites, %d and %d, first seen %.0f s in %s" % (sites, ca, cb, ms / 1000,
                                                                                os.path.basename(path)))
        per_min = collections.Counter(first[e][0] // 60000 for e in first)
        last = max((first[e][0] for e in first), default=0)
        print("%s: %d sites in %d lifted functions (%d not on the list before); last new function at %.0f s"
              % (path, len(rows), len(first), len(new), last / 1000))
        print("  new functions by minute: " + " ".join("%d:%d" % kv for kv in sorted(per_min.items())))
    if a.ran:
        clean, sites = set(), 0
        for path in a.ran:
            with open(path, encoding="utf-8", errors="replace") as f:
                for line in f:
                    w = line.split("#")[0].split()
                    if w:
                        sites += 1
                        fm = LIFTED.match(m.lookup(int(w[0], 16) - 1)[0])
                        if fm:
                            clean.add(int(fm.group(1), 16))
        ran_n, writers = len(clean), len(keep)
        clean -= set(keep)
        every = {int(fm.group(1), 16) for fm in map(LIFTED.fullmatch, m.name) if fm}
        if not clean <= every:
            sys.exit("--ran: %d functions are not in the map: wrong map?" % len(clean - every))
        for e in every - clean:
            keep.setdefault(e, "not seen running")
        print("--ran: %d sites in %d lifted functions ran a marked store; %d of them never wrote a GPU-visible page "
              "and lose their marks; %d writers and %d functions not seen running keep them (%d lifted functions)"
              % (sites, ran_n, len(clean), writers, len(every - clean) - writers, len(every)))
    for name, n in other.most_common(20):
        print("  not a lifted function (always marks): %s, %d stores" % (name, n))
    with open(a.out, "w", newline="\n", encoding="utf-8") as f:
        f.write("# AG_LIFT_MARK_KEEP list (scripts/marks_keep.py): addresses of the game's code, never in git\n")
        for e in sorted(keep):
            f.write("%08x  # %s\n" % (e, keep[e]))
    print("%s: %d functions keep their marks (%d from --add)" % (a.out, len(keep), known))


if __name__ == "__main__":
    main()
