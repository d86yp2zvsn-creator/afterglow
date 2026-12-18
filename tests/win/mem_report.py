"""HOS_MEM_REPORT, HOS_MEM_TRIM and HOS_SHADER_PAGEOUT (host/win/mem_report.c) without the game: builds tests/win/mem_report_test.c with
host/win/mem_report.c and checks, through scripts/win/mem_report_read.py (the reader of run logs):
- one report of a fake guest window with a pool of each kind (committed and touched amounts known), a private block, a
  write-combined block, a 48 MB heap block and a thread: every guest part committed / resident as built, the blocks in
  the "private" list with their sizes and protection, the heap block counted as a heap block only with
  HOS_MEM_REPORT_HEAPS=1, the thread stacks, the video pool line, and the whole working set placed;
- the tags (hos_mem_tag): with HOS_MEM_REPORT set each tagged block carries its name in the private list ("(+1)" for a
  second tag in it), the "tagged" table sums the blocks per name (a tag in the guest window: "elsewhere"), a tag taken
  back names nothing and its block is in the "untagged private" line; with the switch unset none of these; a full table
  (4096) keeps the first ones and says how many it dropped, and long lists go on in "private+" / "tagged+" lines;
- heaps that are destroyed while a report reads them (mode heaprace: a heap already gone in the list, a live one, and a
  thread that makes and destroys heaps while reports run back to back): no crash with any HOS_MEM_REPORT_HEAPS; with 2
  the gone heap is counted as gone (faulted) and the live one read, with 0 / 1 no other heap is read; no heap is left
  locked and the heap thread keeps going; before HOS_MEM_REPORT_HEAPS_AFTER no walk;
- the thread: unset, 0 and the trim switch at 0 log nothing; HOS_MEM_REPORT=1 reports every second; a 64 MB step gives a
  peak report after the test grows by 160 MB;
- HOS_MEM_TRIM=1: after a 640 MB growth that then stays flat, one trim that empties the working set, and its +5 s line
  (the untouched 640 MB does not come back);
- HOS_SHADER_PAGEOUT=1 (memory diet cut 2): after the same growth, with HOS_SHADER_PAGEOUT_BELOW_MB above the PC's
  available memory, one page-out of the 32 MB shader pool (one pool: the other kinds are left alone) whose check line
  says 32 -> 2 MB or less resident, as the test itself counts it; every byte reads back unchanged and the pool is resident
  again; with HOS_SHADER_PAGEOUT_BELOW_MB=1 the "not paged out" line and the pool stays; unset or 0: no lines.
The build goes to a temporary folder, deleted at the end.

  tests\\win\\mem_report.cmd [--keep] [--no-race]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
import win_build  # noqa: E402
import mem_report_read  # noqa: E402

fails = 0
KNOBS = ("HOS_MEM_REPORT", "HOS_MEM_TRIM", "HOS_MEM_REPORT_STEP_MB", "HOS_MEM_REPORT_HEAPS", "HOS_MEM_REPORT_HEAPS_AFTER",
         "HOS_SHADER_PAGEOUT", "HOS_SHADER_PAGEOUT_BELOW_MB")


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def run(exe, out, mode, **knobs):
    e = {k: v for k, v in os.environ.items() if k.upper() not in KNOBS}
    e.update({k: str(v) for k, v in knobs.items()})
    r = subprocess.run([exe, mode], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
    log = os.path.join(out, "%s_%s.log" % (mode, "_".join("%s%s" % (k[8:], v) for k, v in knobs.items()) or "plain"))
    with open(log, "w", encoding="utf-8") as f:
        f.write(r.stdout)
    name = "%s, %s" % (mode, " ".join("%s=%s" % kv for kv in knobs.items()) or "no switches")
    expect(name + ": the test exe ran", r.returncode == 0 and "FAIL" not in r.stdout,
           "exit %d %s %s" % (r.returncode, r.stdout[-600:], r.stderr[-600:]))
    return name, r.stdout, log


def near(got, want, slack):
    return abs(got - want) <= slack


def check_report(exe, out, heaps, tags=False):
    knobs = {"HOS_MEM_REPORT_HEAPS": 1, "HOS_MEM_REPORT_HEAPS_AFTER": 0} if heaps else {}
    if tags:   # (the switch the tags follow; a long period and no peak reports: the test's one report is the only one)
        knobs.update(HOS_MEM_REPORT=600, HOS_MEM_REPORT_STEP_MB=0)
    name, text, log = run(exe, out, "report", **knobs)
    reports, trims = mem_report_read.read(log)
    if tags:
        expect(name + ": the start line, no trims", "mem: HOS_MEM_REPORT: a report every 600 s" in text and not trims,
               text[:300])
    else:
        expect(name + ": no thread lines (both switches unset)", "HOS_MEM_REPORT:" not in text and not trims, text[:300])
    expect(name + ": one report", len(reports) == 1, "%d reports" % len(reports))
    if not reports:
        return
    r = reports[0]
    truth = {}
    for line in text.splitlines():
        if line.startswith("truth: guest "):
            truth = mem_report_read.parts(line[len("truth: guest "):])
    for part, (c, res, _) in truth.items():
        got = r["guest"].get(part)
        expect(name + ": guest %s %d committed / %d resident" % (part, c, res),
               got is not None and got[0] == c and near(got[1], res, 1), "the report has %s" % (got,))
    priv = {p[0]: p for p in r["private"]}
    for line in text.splitlines():
        if line.startswith("truth: private ") or line.startswith("truth: heapblock "):
            f = line.split()
            addr, (c, res) = f[2], [int(x) for x in f[3].split("/")]
            heapblock = f[1] == "heapblock"
            p = priv.get(addr)
            if heapblock:
                # (a 48 MB HeapAlloc is its own allocation: its base is the block's header, below the data pointer)
                p = next((q for q in r["private"] if 0 <= int(addr, 16) - int(q[0], 16) < 0x10000), None)
            want_tag = "heap-block" if heapblock and heaps else ""
            ok = (p is not None and near(p[1], c, 1) and near(p[2], res, 1) and p[5] == want_tag and
                  (heapblock or p[4] == f[4]))
            expect(name + ": %s %d/%d %s%s in the private list" % ("heap block" if heapblock else "block", c, res,
                                                                   "" if heapblock else f[4],
                                                                   " tagged heap-block" if want_tag else " untagged"),
                   ok, "the list has %s" % (p,))
    hs = r["host"].get("stacks")
    expect(name + ": thread stacks (the 2 MB one: 2 MB or more committed and resident)",
           hs is not None and hs[0] >= 2 and hs[1] >= 2, str(hs))
    exe_part = r["host"].get("exe")
    expect(name + ": the exe image is counted (the test exe: under 1 MB resident)",
           exe_part is not None and exe_part[0] >= 1, str(exe_part))
    expect(name + ": images line (system DLLs)", any(k.lower() in ("ntdll.dll", "kernelbase.dll") for k in r["images"]),
           str(r["images"]))
    expect(name + ": heaps line%s" % (" with the walk" if heaps else ""),
           "allocated in them" in r["heaps"] and ("walked (ours):" in r["heaps"]) == heaps,
           r["heaps"])
    expect(name + ": video image pools 37 MB", r["video"] == 37, str(r["video"]))
    check_tags(name, text, r, heaps, tags)
    expect(name + ": the working set placed (at most 4 MB not)", r["not_placed"] <= 4 and r["placed"] > 0,
           "%d placed, %d not" % (r["placed"], r["not_placed"]))
    gsum = mem_report_read.total(r["guest"], mem_report_read.GUEST)
    hsum = mem_report_read.total(r["host"], mem_report_read.HOST)
    expect(name + ": the parts' resident memory adds up to the placed memory",
           near(gsum[1] + hsum[1], r["placed"], len(r["guest"]) + len(r["host"])),
           "%d + %d vs %d" % (gsum[1], hsum[1], r["placed"]))


def check_tags(name, text, r, heaps, tags):
    if not tags:
        expect(name + ": no tag lines, no names (the switch unset)",
               r["tagged"] is None and r["untagged"] is None and not any(p[6] for p in r["private"]),
               "%s %s %s" % (r["tagged"], r["untagged"], [p for p in r["private"] if p[6]]))
        return
    named = []
    for line in text.splitlines():
        if line.startswith("truth: named "):
            named = [x.strip().split() for x in line[len("truth: named "):].split(",")]
    for addr, want, more in named:
        p = next((q for q in r["private"] if 0 <= int(addr, 16) - int(q[0], 16) < 0x10000), None)
        want = "" if want == "-" else want
        expect(name + ": block %s named %s" % (addr, ("%s (+%s)" % (want, more)) if want else "by no tag"),
               p is not None and p[6] == want and p[7] == int(more), "the list has %s" % (p,))
    got = {t["name"]: t for t in r["tagged"] or []}
    want = {"test-private": (1, 96, 1, 96, 40, "private"), "test-wc": (1, 16, 1, 16, 8, "private"),
            "test-wc-part": (1, 4, 1, 16, 8, "private"),
            "test_heap": (1, 48, 1, 48, 48, "heaps" if heaps else "private"), "test-guest": (1, 1, 0, 0, 0, "elsewhere")}
    for n, (tg, mbs, blocks, c, res, kind) in want.items():
        t = got.get(n)
        expect(name + ": tagged %s: %d tag, %d MB, in %d block %d/%d %s" % (n, tg, mbs, blocks, c, res, kind),
               t is not None and (t["tags"], t["mb"], t["blocks"], t["c"], t["kind"]) == (tg, mbs, blocks, c, kind) and
               near(t["r"], res, 1), str(t))
    expect(name + ": the taken-back tag is gone, no other names", sorted(got) == sorted(want), str(sorted(got)))
    u = r["untagged"]
    expect(name + ": untagged private: the 24 MB block whose tag was taken back is in it, none dropped",
           u is not None and u["blocks"] >= 1 and u["c"] >= 24 and u["largest"] is not None and not u["dropped"], str(u))


def check_tagfull(exe, out):
    name, text, log = run(exe, out, "tagfull")
    reports, _ = mem_report_read.read(log)
    expect(name + ": two reports, no tag lines, no names, at most 12 private blocks",
           len(reports) == 2 and all(x["tagged"] is None and not any(p[6] for p in x["private"]) and
                                     len(x["private"]) <= 12 for x in reports), str([x["private"] for x in reports]))
    name, text, log = run(exe, out, "tagfull", HOS_MEM_REPORT=600, HOS_MEM_REPORT_STEP_MB=0)
    reports, _ = mem_report_read.read(log)
    expect(name + ": the reports 'full' and 'after'", [x["why"] for x in reports] == ["full", "after"],
           str([x["why"] for x in reports]))
    if len(reports) != 2:
        return
    many = next((line.split()[2] for line in text.splitlines() if line.startswith("truth: many ")), "")
    expect(name + ": the lists go on in a second line (private+, tagged+)",
           "mem:   private+:" in text and "mem:   tagged+:" in text, text[-1500:])
    for r, kept, after in ((reports[0], 4096 - 20, 0), (reports[1], 4096 - 20 - 10, 1)):
        got = {t["name"]: t for t in r["tagged"] or []}
        cont = [got.get("test-continued-%02d" % i) for i in range(20)]
        expect(name + ", %s: 20 blocks of 9 MB, one tag each" % r["why"],
               all(t and (t["tags"], t["mb"], t["blocks"], t["c"], t["r"], t["kind"]) == (1, 9, 1, 9, 0, "private")
                   for t in cont), str(cont))
        t = got.get("test-many")
        expect(name + ", %s: test-many keeps %d tags (the table is full at 4096) in one 8 MB block" % (r["why"], kept),
               t is not None and (t["tags"], t["blocks"], t["c"]) == (kept, 1, 8), str(t))
        t = got.get("test-after")
        expect(name + ", %s: test-after %s" % (r["why"], "1 tag in the same block" if after else "not there"),
               (t is not None and (t["tags"], t["blocks"]) == (1, 1)) if after else t is None, str(t))
        u = r["untagged"]
        expect(name + ", %s: 24 tags not kept" % r["why"], u is not None and u["dropped"] == 24, str(u))
        p = next((q for q in r["private"] if q[0] == many), None)
        names = [q[6] for q in r["private"] if q[6].startswith("test-continued-")]
        expect(name + ", %s: the private list names the 20 blocks and the full one (test-many, +%d)" % (
            r["why"], kept + after - 1),
               len(names) == 20 and p is not None and p[6] == "test-many" and p[7] == kept + after - 1,
               "%d names, %s" % (len(names), p))


def heap_numbers(line):
    """(others read, gone, faulted) from a heaps line, or None when the other heaps were not read"""
    m = re.search(r", (\d+) read \(\d+ MB allocated, \d+ MB committed\), (\d+) gone \((\d+) faulted\)", line)
    return tuple(int(x) for x in m.groups()) if m else None


def check_heaprace(exe, out, no_race=False):
    for knobs in ({"HOS_MEM_REPORT_HEAPS": 2, "HOS_MEM_REPORT_HEAPS_AFTER": 0},
                  {"HOS_MEM_REPORT_HEAPS": 1, "HOS_MEM_REPORT_HEAPS_AFTER": 0},
                  {"HOS_MEM_REPORT_HEAPS": 2}, {}):
        if no_race and knobs.get("HOS_MEM_REPORT_HEAPS") == 2 and knobs.get("HOS_MEM_REPORT_HEAPS_AFTER", 30) == 0:
            print("skip heaprace, HOS_MEM_REPORT_HEAPS=2 HOS_MEM_REPORT_HEAPS_AFTER=0: --no-race (it walks heaps another "
                  "thread destroys)")
            continue
        name, text, log = run(exe, out, "heaprace", **knobs)
        reports, _ = mem_report_read.read(log)
        fixed = [x for x in reports if x["why"] == "fixed"]
        race = [x for x in reports if x["why"] == "race"]
        res = re.search(r"result: (\d+) reports while (\d+) heaps were made and destroyed; (\d+) more in the 200 ms "
                        r"after; the thread (ended|did NOT end)", text)
        expect(name + ": the fixed report and 20 or more race reports, all complete",
               len(fixed) == 1 and len(race) >= 20 and res is not None and len(race) == int(res.group(1)) and
               all(x["heaps"] and x["host"] for x in reports), "%d fixed, %d race, %s" % (
                   len(fixed), len(race), res.group(0) if res else "no result line"))
        expect(name + ": heaps were made and destroyed during the reports and after them, and the thread ended",
               res is not None and int(res.group(2)) > 0 and int(res.group(3)) > 0 and res.group(4) == "ended",
               res.group(0) if res else "no result line")
        locks = re.findall(r"result: (.+) can be locked from another thread", text)
        expect(name + ": no heap left locked (process, C runtime, the live one)", len(locks) == 3, str(locks))
        walk, after = knobs.get("HOS_MEM_REPORT_HEAPS", 0), knobs.get("HOS_MEM_REPORT_HEAPS_AFTER", 30)
        line = fixed[0]["heaps"] if fixed else ""
        nums = heap_numbers(line)
        if walk == 2 and after == 0:
            # (HeapSummary on the gone heap's addresses returns FALSE without a fault; heaps destroyed while a report
            # reads them fault in HeapLock / HeapWalk: the race reports must have caught some)
            expect(name + ": the gone heap counted as gone, the live one read, its 3 MB block walked",
                   nums is not None and nums[0] >= 1 and nums[1] >= 1 and "walked (all that could be read)" in line and
                   re.search(r", ([1-9]\d*) of 1 MB or more", line) is not None, line)
            faults = [heap_numbers(x["heaps"]) for x in race]
            got = [sum(f[i] for f in faults if f) for i in range(3)]
            expect(name + ": in the race reports heaps were read, others were gone, and faults were caught (%d read, %d "
                   "gone, %d faulted)" % tuple(got), all(f is not None for f in faults) and got[0] > 0 and got[1] > 0 and
                   got[2] > 0, str(got))
        elif walk == 1 and after == 0:
            expect(name + ": no other heap read, ours walked", nums is None and "walked (ours)" in line, line)
        else:
            expect(name + ": no other heap read%s" % (", no walk before 30 s" if walk else ", no walk"),
                   nums is None and "walked" not in line and
                   (("no walk before 30 s" in line) if walk else ("no walk" not in line)), line)


def truths(text):
    """the pageout mode's truth lines: MB resident when written, after the wait, after reading it back"""
    got = {}
    for key, pat in (("written", r"truth: shader pool 32 MB committed and written, (\d+) MB resident"),
                     ("wait", r"truth: shader pool (\d+) MB resident after the wait"),
                     ("read", r"truth: shader pool (\d+) MB resident after reading it")):
        m = re.search(pat, text)
        got[key] = int(m.group(1)) if m else None
    got["unchanged"] = "truth: the shader pool's 32 MB read back unchanged" in text
    return got


def check_pageout(exe, out):
    name, text, log = run(exe, out, "pageout", HOS_SHADER_PAGEOUT=1, HOS_SHADER_PAGEOUT_BELOW_MB=1000000)
    outs, skipped = mem_report_read.pageouts(log)
    reports, trims = mem_report_read.read(log)
    tr = truths(text)
    expect(name + ": the start line", "mem: HOS_SHADER_PAGEOUT: the shader code pool leaves the working set" in text and
           "under 1000000 MB available" in text, text[:400])
    expect(name + ": one page-out, no skip, no trim, no report", len(outs) == 1 and not skipped and not trims and
           not reports, "%d page-outs, %d skipped, %d trims, %d reports" % (len(outs), len(skipped), len(trims),
                                                                          len(reports)))
    expect(name + ": the pool was written in full first (32 MB resident)", tr["written"] is not None and
           tr["written"] >= 31, str(tr))
    if outs:
        o = outs[0]
        expect(name + ": the check line: resident 32 -> 2 MB or less of 32 MB committed in 1 pool, no error",
               o["resident"][0] >= 31 and o["resident"][1] <= 2 and o["committed"] == 32 and o["pools"] == 1 and
               not o["note"], str(o))
        expect(name + ": the working set fell by 24 MB or more", o["ws"][0] - o["ws"][1] >= 24, str(o["ws"]))
    expect(name + ": the test counts 2 MB or less of the pool resident after the wait", tr["wait"] is not None and
           tr["wait"] <= 2, str(tr))
    expect(name + ": every byte reads back unchanged, and the pool is resident again", tr["unchanged"] and
           tr["read"] is not None and tr["read"] >= 31, str(tr))

    name, text, log = run(exe, out, "pageout", HOS_SHADER_PAGEOUT=1, HOS_SHADER_PAGEOUT_BELOW_MB=1)
    outs, skipped = mem_report_read.pageouts(log)
    tr = truths(text)
    expect(name + ": not paged out (available above 1 MB), one line, the pool stays resident",
           not outs and len(skipped) == 1 and skipped[0] > 1 and tr["wait"] is not None and tr["wait"] >= 31 and
           tr["unchanged"], "%s %s %s" % (outs, skipped, tr))
    for knobs in ({}, {"HOS_SHADER_PAGEOUT": 0, "HOS_SHADER_PAGEOUT_BELOW_MB": 1000000}):
        name, text, log = run(exe, out, "pageout", **knobs)
        tr = truths(text)
        expect(name + ": no mem lines, the pool stays resident", "mem:" not in text and tr["wait"] is not None and
               tr["wait"] >= 31 and tr["unchanged"], "%s %s" % (text[:300], tr))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    p.add_argument("--no-race", action="store_true",
                   help="skip the heaprace case that walks heaps another thread destroys (it can deadlock)")
    args = p.parse_args()
    out = tempfile.mkdtemp(prefix="mem_report_")
    try:
        exe = os.path.join(out, "mem_report_test.exe")
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                "-DMEM_REPORT_HEAP_LIST=test_heap_list",
                                                os.path.join(HERE, "mem_report_test.c"),
                                                os.path.join(REPO, "host", "win", "mem_report.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        expect("mem_report_test.c and mem_report.c build without warnings", not r.stderr.strip(), r.stderr[-2000:])

        check_report(exe, out, heaps=False)
        check_report(exe, out, heaps=True)
        check_report(exe, out, heaps=False, tags=True)
        check_report(exe, out, heaps=True, tags=True)
        check_tagfull(exe, out)
        check_heaprace(exe, out, no_race=args.no_race)

        for knobs in ({}, {"HOS_MEM_REPORT": 0}, {"HOS_MEM_TRIM": 0}, {"HOS_MEM_REPORT": 0, "HOS_MEM_TRIM": 0},
                      {"HOS_SHADER_PAGEOUT": 0}):
            name, text, _ = run(exe, out, "thread", **knobs)
            expect(name + ": no mem lines", "mem:" not in text, text[:300])
        name, text, log = run(exe, out, "thread", HOS_MEM_REPORT=1)
        reports, _ = mem_report_read.read(log)
        periodic = [x for x in reports if x["why"] == "periodic"]
        expect(name + ": the start line", "mem: HOS_MEM_REPORT: a report every 1 s" in text, text[:300])
        expect(name + ": a report every second (3 or more in 4.2 s)", len(periodic) >= 3, "%d" % len(periodic))
        name, text, log = run(exe, out, "thread", HOS_MEM_REPORT=30, HOS_MEM_REPORT_STEP_MB=64)
        reports, _ = mem_report_read.read(log)
        why = [x["why"] for x in reports]
        expect(name + ": one peak report after the 160 MB growth, no periodic one", why == ["a new peak"], str(why))
        if reports:
            expect(name + ": the peak report sees the growth (guest 'other' 160 MB resident)",
                   near(reports[0]["guest"].get("other", (0, 0, 0))[1], 160, 2), str(reports[0]["guest"]))

        name, text, log = run(exe, out, "trim", HOS_MEM_TRIM=1)
        reports, trims = mem_report_read.read(log)
        expect(name + ": the start line", "mem: HOS_MEM_TRIM: the working set is emptied" in text, text[:300])
        expect(name + ": one trim, no reports", len(trims) == 1 and not reports, "%d trims, %d reports" % (
            len(trims), len(reports)))
        if trims:
            t = trims[0]
            expect(name + ": the trim empties the working set (640 MB or more before, 500 MB less after)",
                   t["ws"][0] >= 640 and t["ws"][1] <= t["ws"][0] - 500, str(t["ws"]))
            a5 = t["after"].get(5)
            expect(name + ": the +5 s line, little came back (the 640 MB is not touched again)",
                   a5 is not None and a5["came_back"] <= 64, str(a5))
        name, text, log = run(exe, out, "trim", HOS_MEM_TRIM=1, HOS_MEM_REPORT=60, HOS_MEM_REPORT_STEP_MB=0)
        reports, trims = mem_report_read.read(log)
        expect(name + ": a report right before the trim", [x["why"] for x in reports] == ["before a trim"] and
               len(trims) == 1, "%s, %d trims" % ([x["why"] for x in reports], len(trims)))
        check_pageout(exe, out)
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
        else:
            print("kept " + out)
    print("HOS_MEM_REPORT / HOS_MEM_TRIM / HOS_SHADER_PAGEOUT: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
