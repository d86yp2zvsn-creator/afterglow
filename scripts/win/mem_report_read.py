"""The HOS_MEM_REPORT / HOS_MEM_TRIM / HOS_SHADER_PAGEOUT lines of a game.log (host/win/mem_report.c) as tables.

  python scripts/win/mem_report_read.py <game.log | run folder>              every report, one line each, the trims and the
                                                                             shader pool page-outs
  python scripts/win/mem_report_read.py <game.log | run folder> --at peak    one report in full: the one with the largest
                                                                             working set (or --at last, --at <number>)

Sizes are MB: committed / resident (in the working set) / shareable (resident pages another process can share: an exe or
DLL two games run from the same file). Guest parts are the guest window split by NVN pool kind; host parts are the rest.
With HOS_MEM_REPORT set the host's own big blocks carry the names their code gave them (hos_mem_tag): "=name" in the
private list, a "tagged" table per name, and the private blocks of 8 MB or more that no name covers.
"""
import os
import re
import sys

HEAD = re.compile(r"mem: report (\d+) at (\d+) s \(([^)]*)\): working set (\d+) MB \(peak (\d+), shareable (\d+)\), "
                  r"commit (\d+) MB, available RAM (\d+) of (\d+) MB, (\d+) MB of the working set placed \((\d+) not\), "
                  r"took (\d+) ms")
PART = re.compile(r"([^\s,:]+) (\d+)/(\d+)/(\d+)")
PRIV = re.compile(r"(0x[0-9a-f]+) (\d+)/(\d+)/(\d+) ([\w+-]+)( heap-block| heap)?(?: =([\w.-]+)(?:\(\+(\d+)\))?)?")
TAGGED = re.compile(r"([\w.-]+) (\d+) \((\d+) MB\) in (\d+) blocks? (\d+)/(\d+)/(\d+) ([\w-]+)")
UNTAGGED = re.compile(r"untagged private: (\d+) blocks of 8 MB or more (\d+)/(\d+)/(\d+)(?:, the largest (0x[0-9a-f]+) "
                      r"(\d+)/(\d+)/(\d+) ([\w+-]+))?")
DROPPED = re.compile(r"(\d+) tags were not kept")
TRIM = re.compile(r"mem: trim (\d+) at (\d+) s: working set (\d+) -> (\d+) MB, available RAM (\d+) -> (\d+) MB")
TRIM_AFTER = re.compile(r"mem: trim (\d+) \+(\d+) s: working set (\d+) MB \((\d+) MB came back\), available RAM (\d+) MB")
PAGEOUT = re.compile(r"mem: shader pool paged out (\d+) at (\d+) s: resident (\d+) -> (\d+) MB of (\d+) MB committed in "
                     r"(\d+) pool\(s\); working set (\d+) -> (\d+) MB, available RAM (\d+) -> (\d+) MB[^(]*\([^)]*\)(.*)")
PAGEOUT_AFTER = re.compile(r"mem: shader pool page-out (\d+) \+30 s: (\d+) MB of the pool resident \((\d+) MB right after "
                           r"the page-out, (\d+) before\), available RAM (\d+) MB \(([+-]?\d+) MB since before")
PAGEOUT_NOT = re.compile(r"mem: shader pool not paged out: (\d+) MB available")
GUEST = ["nocpu-pools", "shader-pool", "physical-pools", "other-pools", "image", "system", "other"]
HOST = ["exe", "vk-dll", "other-images", "heaps", "stacks", "mapped", "private"]


def parts(text):
    return {m.group(1): tuple(int(m.group(k)) for k in (2, 3, 4)) for m in PART.finditer(text)}


def read(path):
    """(reports, trims) of a game.log: reports are dicts, trims (n, t, ws before, ws after, avail before, avail after,
    {seconds after: (ws, came back, avail)})"""
    if os.path.isdir(path):
        path = os.path.join(path, "game.log")
    reports, trims, cur = [], {}, None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            at = line.find("mem: ")
            if at < 0:
                continue
            line = line[at:].rstrip("\n")
            m = HEAD.match(line)
            if m:
                g = m.groups()
                cur = {"n": int(g[0]), "t": int(g[1]), "why": g[2], "ws": int(g[3]), "peak": int(g[4]),
                       "shareable": int(g[5]), "commit": int(g[6]), "avail": int(g[7]), "total": int(g[8]),
                       "placed": int(g[9]), "not_placed": int(g[10]), "took": int(g[11]), "guest": {}, "host": {},
                       "images": {}, "heaps": "", "private": [], "video": None, "tagged": None, "untagged": None}
                reports.append(cur)
                continue
            m = TRIM.match(line)
            if m:
                v = [int(x) for x in m.groups()]
                trims[v[0]] = {"t": v[1], "ws": (v[2], v[3]), "avail": (v[4], v[5]), "after": {}}
                continue
            m = TRIM_AFTER.match(line)
            if m:
                v = [int(x) for x in m.groups()]
                if v[0] in trims:
                    trims[v[0]]["after"][v[1]] = {"ws": v[2], "came_back": v[3], "avail": v[4]}
                continue
            if cur is None:
                continue
            body = line[len("mem:   "):] if line.startswith("mem:   ") else ""
            if body.startswith("guest:"):
                cur["guest"] = parts(body[6:].split(" (")[0])
            elif body.startswith("host:"):
                cur["host"] = parts(body[5:].split(" (")[0])
            elif body.startswith("images:"):
                cur["images"] = parts(body[7:].split(" (largest")[0])
            elif body.startswith("heaps:"):
                cur["heaps"] = body[6:].strip()
            elif body.startswith("private:") or body.startswith("private+:"):
                # (addr, committed, resident, shareable, protection, heap / heap-block / "", name or "", more tags)
                items = [(m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4)), m.group(5),
                          (m.group(6) or "").strip(), m.group(7) or "", int(m.group(8) or 0))
                         for m in PRIV.finditer(body.split(" (largest")[0])]
                cur["private"] = (cur["private"] if body.startswith("private+:") else []) + items
            elif body.startswith("tagged:") or body.startswith("tagged+:"):
                items = [{"name": m.group(1), "tags": int(m.group(2)), "mb": int(m.group(3)), "blocks": int(m.group(4)),
                          "c": int(m.group(5)), "r": int(m.group(6)), "s": int(m.group(7)), "kind": m.group(8)}
                         for m in TAGGED.finditer(body.split(" (tags")[0])]
                cur["tagged"] = ((cur["tagged"] or []) if body.startswith("tagged+:") else []) + items
            elif body.startswith("untagged private:"):
                m, d = UNTAGGED.match(body), DROPPED.search(body)
                if m:
                    cur["untagged"] = {"blocks": int(m.group(1)), "c": int(m.group(2)), "r": int(m.group(3)),
                                       "s": int(m.group(4)), "largest": (m.group(5), int(m.group(6)), int(m.group(7)),
                                                                         int(m.group(8)), m.group(9)) if m.group(5)
                                       else None, "dropped": int(d.group(1)) if d else 0}
            elif body.startswith("host buffers:"):
                m = re.search(r"video image pools (\d+) MB", body)
                cur["video"] = int(m.group(1)) if m else None
    return reports, [dict(n=k, **v) for k, v in sorted(trims.items())]


def pageouts(path):
    """HOS_SHADER_PAGEOUT: (page-outs, MB available at each load that was not paged out); a page-out is a dict: n, t,
    resident (before, after), committed, pools, ws (before, after), avail (before, after), note (an error, or ""), after30
    (resident, avail, avail change since before) or None"""
    if os.path.isdir(path):
        path = os.path.join(path, "game.log")
    outs, skipped = {}, []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            at = line.find("mem: shader pool ")
            if at < 0:
                continue
            line = line[at:].rstrip("\n")
            m = PAGEOUT.match(line)
            if m:
                v = [int(x) for x in m.groups()[:10]]
                outs[v[0]] = {"n": v[0], "t": v[1], "resident": (v[2], v[3]), "committed": v[4], "pools": v[5],
                              "ws": (v[6], v[7]), "avail": (v[8], v[9]), "note": m.group(11).strip(" ()"),
                              "after30": None}
                continue
            m = PAGEOUT_AFTER.match(line)
            if m:
                v = [int(x) for x in m.groups()]
                if v[0] in outs:
                    outs[v[0]]["after30"] = {"resident": v[1], "avail": v[4], "avail_change": v[5]}
                continue
            m = PAGEOUT_NOT.match(line)
            if m:
                skipped.append(int(m.group(1)))
    return [outs[k] for k in sorted(outs)], skipped


def total(d, names):
    return tuple(sum(d.get(n, (0, 0, 0))[k] for n in names) for k in range(3))


def show(r):
    print("report %d at %d s (%s): working set %d MB (peak %d, shareable %d), commit %d MB, available RAM %d of %d MB"
          % (r["n"], r["t"], r["why"], r["ws"], r["peak"], r["shareable"], r["commit"], r["avail"], r["total"]))
    print("  %-16s %10s %10s %10s" % ("part", "committed", "resident", "shareable"))
    for title, names, d in (("guest window", GUEST, r["guest"]), ("host", HOST, r["host"])):
        c, rr, s = total(d, names)
        print("  %-16s %10d %10d %10d" % (title, c, rr, s))
        for n in names:
            if n in d:
                print("    %-14s %10d %10d %10d" % ((n,) + d[n]))
    if r["images"]:
        print("  images: " + ", ".join("%s %d/%d/%d" % ((k,) + v) for k, v in r["images"].items()))
    if r["heaps"]:
        print("  heaps: " + r["heaps"])
    for p in r["private"]:
        print("  private %s %5d/%d/%d %s %s%s" % (p[:6] + ((" =%s%s" % (p[6], " (+%d)" % p[7] if p[7] else "")
                                                         if p[6] else ""),)))
    for t in r["tagged"] or []:
        print("  tagged %-24s %5d tags %6d MB in %3d blocks %6d/%d/%d %s" % (
            t["name"], t["tags"], t["mb"], t["blocks"], t["c"], t["r"], t["s"], t["kind"]))
    u = r["untagged"]
    if u:
        print("  untagged private: %d blocks of 8 MB or more %d/%d/%d%s%s" % (
            u["blocks"], u["c"], u["r"], u["s"], ", the largest %s %d/%d/%d %s" % u["largest"] if u["largest"] else "",
            "; %d tags not kept" % u["dropped"] if u["dropped"] else ""))
    if r["video"] is not None:
        print("  video image pools %d MB" % r["video"])
    print("  placed %d MB of the working set (%d not), the report took %d ms" % (r["placed"], r["not_placed"], r["took"]))


def main(argv):
    if not argv or argv[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    reports, trims = read(argv[0])
    outs, skipped = pageouts(argv[0])
    if not reports and not trims and not outs and not skipped:
        print("no HOS_MEM_REPORT / HOS_MEM_TRIM / HOS_SHADER_PAGEOUT lines in %s" % argv[0])
        return 1
    if "--at" in argv:
        which = argv[argv.index("--at") + 1]
        r = (max(reports, key=lambda x: x["ws"]) if which == "peak" else reports[-1] if which == "last"
             else next((x for x in reports if x["n"] == int(which)), None))
        if not r:
            print("no report %s" % which)
            return 1
        show(r)
        return 0
    if reports:
        print("%4s %6s %-20s %7s %7s %8s %8s %8s %8s" % ("n", "t s", "why", "ws MB", "commit", "guest c", "guest r",
                                                          "host c", "host r"))
    for r in reports:
        gc, gr, _ = total(r["guest"], GUEST)
        hc, hr, _ = total(r["host"], HOST)
        print("%4d %6d %-20s %7d %7d %8d %8d %8d %8d" % (r["n"], r["t"], r["why"][:20], r["ws"], r["commit"], gc, gr,
                                                          hc, hr))
    for t in trims:
        line = "trim %d at %d s: working set %d -> %d MB, available RAM %d -> %d MB" % (
            t["n"], t["t"], t["ws"][0], t["ws"][1], t["avail"][0], t["avail"][1])
        for s, a in sorted(t["after"].items()):
            line += "; +%d s: %d MB (%d came back), available %d" % (s, a["ws"], a["came_back"], a["avail"])
        print(line)
    for o in outs:
        line = "shader pool page-out %d at %d s: resident %d -> %d MB of %d MB, available RAM %d -> %d MB%s" % (
            o["n"], o["t"], o["resident"][0], o["resident"][1], o["committed"], o["avail"][0], o["avail"][1],
            " (%s)" % o["note"] if o["note"] else "")
        a = o["after30"]
        if a:
            line += "; +30 s: %d MB of the pool resident, available %d (%+d since before)" % (
                a["resident"], a["avail"], a["avail_change"])
        print(line)
    if skipped:
        print("shader pool not paged out at %d load(s) (MB available then: %s)" % (
            len(skipped), ", ".join(str(x) for x in skipped)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
