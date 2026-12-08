"""Windows: name the stack samples of host/win/prof.c (HOS_SAMPLE_FILE, HOS_SAMPLE_ALL) with the linker's map.

    python scripts/win/prof_report.py --map <work>/duskbloods_game.map SAMPLES... [--top 30] [--order out.txt]

A sample is a line of frames leaf first, <module>+<RVA>; HOS_SAMPLE_ALL lines start "<ms> <thread>|". The game's frames
are named from the lld-link map (build with AFTERGLOW_LINK_MAP=1; the map must come from the same link as the exe),
afterglow_vk.dll's from afterglow_vk.map beside it, Windows DLLs from their export tables (nearest export below).
Per thread: the share of samples waiting (leaf in a Windows wait / sleep), then where the running samples are: by part
(lifted guest code, the a64 runtime, the host, the renderer DLL, Windows), by function (self: the first frame in the
game's exe, counted once a sample) and inclusive (any frame). --order writes the hot lifted and host functions, hottest
first, as an lld /ORDER file (AFTERGLOW_LINK_ORDER).
"""
import argparse
import bisect
import collections
import os
import re
import struct
import sys

SYSDIR = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32")
WAIT_NAMES = ("NtWaitFor", "ZwWaitFor", "NtDelayExecution", "ZwDelayExecution", "NtWaitForAlertByThreadId",
              "ZwWaitForAlertByThreadId", "NtRemoveIoCompletion", "ZwRemoveIoCompletion", "NtUserMsgWaitForMultipleObjectsEx",
              "NtSignalAndWaitForSingleObject", "ZwSignalAndWaitForSingleObject", "NtWaitForWorkViaWorkerFactory",
              "ZwWaitForWorkViaWorkerFactory", "NtReadFile", "ZwReadFile", "NtUserGetMessage", "NtGdiDdDDIWaitFor")
RT_OBJS = ("a64_rt.o", "a64_table.o", "a64_hooks.o", "a64_stubs.o", "a64_suyu.o", "hos_image.o", "nvn2_exports.o")


class Map:
    """an lld-link /MAP: public symbols by RVA"""

    def __init__(self, path, base=None):
        self.rva, self.name, self.obj = [], [], []
        pat = re.compile(r"^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+(?:f\s+)?(?:i\s+)?(\S+)\s*$")
        rows = []
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                if base is None and "Preferred load address is" in line:
                    base = int(line.split()[-1], 16)
                m = pat.match(line)
                if m and base is not None:
                    va = int(m.group(2), 16)
                    if va >= base:
                        rows.append((va - base, m.group(1), m.group(3)))
        rows.sort()
        for r, n, o in rows:
            self.rva.append(r)
            self.name.append(n)
            self.obj.append(o.split(":")[-1])

    def lookup(self, rva):
        i = bisect.bisect_right(self.rva, rva) - 1
        if i < 0:
            return "?", "?"
        return self.name[i], self.obj[i]


class Exports:
    """a DLL's export names by RVA (nearest export below a frame)"""

    def __init__(self, path):
        self.rva, self.name = [], []
        try:
            with open(path, "rb") as f:
                d = f.read()
        except OSError:
            return
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        opt = pe + 24
        magic = struct.unpack_from("<H", d, opt)[0]
        dd = opt + (112 if magic == 0x20B else 96)
        exp_rva, exp_size = struct.unpack_from("<II", d, dd)
        nsec = struct.unpack_from("<H", d, pe + 6)[0]
        sec0 = opt + struct.unpack_from("<H", d, pe + 20)[0]
        secs = [struct.unpack_from("<IIII", d, sec0 + 40 * i + 8) for i in range(nsec)]

        def off(rva):
            for vsize, va, rsize, raw in secs:
                if va <= rva < va + max(vsize, rsize):
                    return rva - va + raw
            return None
        o = off(exp_rva) if exp_rva else None
        if o is None:
            return
        nfun, nnames, afun, anames, aord = struct.unpack_from("<IIIII", d, o + 20)
        funcs = [struct.unpack_from("<I", d, off(afun) + 4 * i)[0] for i in range(nfun)]
        rows = []
        for i in range(nnames):
            nrva = struct.unpack_from("<I", d, off(anames) + 4 * i)[0]
            ordi = struct.unpack_from("<H", d, off(aord) + 2 * i)[0]
            no = off(nrva)
            name = d[no:d.index(b"\0", no)].decode("ascii", "replace")
            frva = funcs[ordi]
            if not (exp_rva <= frva < exp_rva + exp_size):   # (not a forwarder)
                rows.append((frva, name))
        rows.sort()
        self.rva = [r for r, _ in rows]
        self.name = [n for _, n in rows]

    def lookup(self, rva):
        i = bisect.bisect_right(self.rva, rva) - 1
        return self.name[i] if i >= 0 else "?"


def parse_frame(s):
    mod, _, off = s.rpartition("+")
    try:
        return mod, int(off, 16)
    except ValueError:
        return s, 0


def read_samples(paths):
    """(thread, [frames leaf first]) per sample"""
    for p in paths:
        with open(p, encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                if "|" in line:
                    head, _, frames = line.partition("|")
                    thread = head.split(" ", 1)[1] if " " in head else head
                else:
                    thread, frames = os.path.basename(p), line
                if frames:
                    yield thread, [parse_frame(x) for x in frames.split(";")]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("samples", nargs="+")
    ap.add_argument("--map", required=True, help="the game's lld-link map")
    ap.add_argument("--exe", default="duskbloods_game.exe")
    ap.add_argument("--vk-map", help="afterglow_vk.map (default: beside --map)")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--threads", help="only these threads (comma list of name parts)")
    ap.add_argument("--order", help="write an lld /ORDER file of the hot functions")
    ap.add_argument("--callers", type=int, default=3, help="callers shown per self function")
    ap.add_argument("--merge", action="store_true", help="all threads as one")
    a = ap.parse_args()

    game = Map(a.map)
    vk_path = a.vk_map or os.path.join(os.path.dirname(a.map), "afterglow_vk.map")
    vk = Map(vk_path) if os.path.exists(vk_path) else None
    dlls = {}

    def name(mod, rva):
        """(part, function, object)"""
        if mod.lower() == a.exe.lower():
            n, o = game.lookup(rva)
            if n.startswith("f_") or o.startswith("code_"):   # (and the chunks' own static helpers)
                return "lifted", n, o
            if o in RT_OBJS:
                return "a64 runtime", n, o
            if o.endswith(".o"):
                return "host", n, o
            return "libraries", n, o
        if mod.lower() == "afterglow_vk.dll":
            return ("renderer", vk.lookup(rva)[0], "afterglow_vk.dll") if vk else ("renderer", "?", mod)
        if mod not in dlls:
            dlls[mod] = Exports(os.path.join(SYSDIR, mod))
        return "windows", dlls[mod].lookup(rva), mod

    want = [t.strip() for t in a.threads.split(",")] if a.threads else None
    per = collections.defaultdict(lambda: {"n": 0, "wait": 0, "wait_at": collections.Counter(), "part": collections.Counter(),
                                           "self": collections.Counter(), "incl": collections.Counter(),
                                           "rtcaller": collections.Counter(), "caller": collections.Counter()})
    cache = {}
    for thread, frames in read_samples(a.samples):
        if want and not any(w in thread for w in want):
            continue
        t = per["all threads" if a.merge else thread]
        t["n"] += 1
        named = []
        for mod, rva in frames:
            k = (mod, rva)
            if k not in cache:
                cache[k] = name(mod, rva)
            named.append(cache[k])
        leaf = named[0]
        if leaf[0] == "windows" and leaf[1].startswith(WAIT_NAMES):
            t["wait"] += 1
            ours = next((x for x in named if x[0] in ("host", "a64 runtime", "renderer")), None)
            t["wait_at"][(leaf[1], ours[1] if ours else "-")] += 1
            continue
        first = next((x for x in named if x[0] != "windows"), leaf)
        t["part"][first[0] if leaf[0] != "windows" else first[0] + " (via windows)"] += 1
        t["self"][(first[0], first[1], first[2])] += 1
        i = named.index(first)
        up = next((x for x in named[i + 1:] if x[0] != "windows" and x[1] != first[1]), None)
        t["caller"][(first[1], up[1] if up else "-")] += 1
        if first[0] == "a64 runtime":   # (who called into the runtime: the lifted function above it)
            up = next((x for x in named if x[0] == "lifted"), None)
            if up:
                t["rtcaller"][(first[1], up[1])] += 1
        seen = set()
        for x in named:
            if x[1] not in seen and x[0] != "windows":
                seen.add(x[1])
                t["incl"][(x[0], x[1], x[2])] += 1

    order = collections.Counter()
    for thread in sorted(per, key=lambda k: -per[k]["n"]):
        t = per[thread]
        run = t["n"] - t["wait"]
        print("== %s: %d samples, %.1f %% waiting, %d running" % (thread, t["n"], 100.0 * t["wait"] / max(1, t["n"]), run))
        if t["wait"]:
            print("   waits: " + "; ".join("%s in %s %.1f %%" % (w, at, 100.0 * c / t["n"])
                                         for (w, at), c in t["wait_at"].most_common(5)))
        if not run:
            continue
        print("   by part (of running): " + ", ".join("%s %.1f %%" % (p, 100.0 * c / run) for p, c in t["part"].most_common()))
        objs = collections.Counter()
        for (p, n, o), c in t["self"].items():
            objs[o] += c
        print("   by object (of running): " + ", ".join("%s %.1f %%" % (o, 100.0 * c / run) for o, c in objs.most_common(12)))
        print("   self (first frame not in Windows), %% of running:")
        for (p, n, o), c in t["self"].most_common(a.top):
            callers = sorted(((k, v) for (f, k), v in t["caller"].items() if f == n), key=lambda kv: -kv[1])[:a.callers]
            print("     %5.1f %%  %-12s %-44s %s%s" % (100.0 * c / run, p, n, o, ("   <- " + ", ".join(
                "%s %.0f%%" % (k, 100.0 * v / c) for k, v in callers)) if callers else ""))
        for (p, n, o), c in t["self"].most_common():
            if p in ("lifted", "host", "a64 runtime"):
                order[n] += c
        print("   inclusive, %% of running:")
        for (p, n, o), c in t["incl"].most_common(a.top):
            print("     %5.1f %%  %-12s %-44s %s" % (100.0 * c / run, p, n, o))
        if t["rtcaller"]:
            print("   lifted callers of the a64 runtime: " + "; ".join(
                "%s <- %s %.1f %%" % (r, c, 100.0 * k / run) for (r, c), k in t["rtcaller"].most_common(8)))
    if a.order:
        with open(a.order, "w") as f:
            f.write("".join(n + "\n" for n, _ in order.most_common()))
        print("order file: %d functions in %s" % (len(order), a.order))


if __name__ == "__main__":
    sys.exit(main())
