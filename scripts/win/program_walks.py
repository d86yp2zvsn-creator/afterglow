"""Windows: which translated programs walk the guest page table on the GPU, and how often, from a program cache.

    python scripts/win/program_walks.py <afterglow_programs.bin> [--order <game.log> --route <file>] [--timing <game.log>]
                                        [--key K ...] [--all] [--tsv out.tsv] [--rank [N]]

Reads the program cache (gpu/vk/vk_shader.cpp program_cache_save: per record the key, then per stage its SPIR-V) and
looks at each stage's SPIR-V for the global-memory helpers that spirv_emit_context.cpp DefineGlobalMemoryFunctions
makes. They are the only code that walks the guest page table, and only an access the storage buffer pass left global
goes through them:
  - load helper (u32 / u32x2 / u32x4, a function of one u64): the dedup check of the last page (a Private variable), then
    the page table (its address from the push block, three window tests, one 8-byte entry load through a device address,
    then the data load through a device address), then the search of the bound storage buffers by range, then 0;
  - store / atomic helpers: the storage buffer search only, unless RX_VK_FOLLOW_STORES=1 (then the table as well);
  - the narrow-store compare-exchange loop (8- and 16-bit global stores): the search, then always the table.
A helper is counted as a walker when it loads a u64 from the push block and converts integers to device addresses.

Per program: its stages (execution model), and per stage the call sites of each helper kind, how many of them sit
in a loop (OpLoopMerge regions; those run once per trip), the storage buffers each helper searches (OpArrayLength
counts, one per bound buffer in the search), the stage's direct storage-buffer accesses (OpAccessChain on a
StorageBuffer variable: what the pass did bind) and its size in instructions. Walks per invocation = load call sites
(+ narrow-store sites) outside loops; a site in a loop is reported apart (its trips are not in the code).

--order <game.log> --route <file>: when each program was first met, from a run that started with an empty cache
(each `vk: in play: <kind> <key>` line), against the route's steps (ab_run.py's route lines): before the match,
match load / intermission, phase I. --timing <game.log>: the GPU ms of each program from RX_VK_PASS_TIMING=2's
"the 20 programs" lines and the dispatch spans (`prog <key>`), summed over the log's reports.
--rank [N]: one line a program, the walkers first (walk sites, then the sites in loops), with its stages, its first
met, the program keys that share its stages' code, and -- from --timing -- its GPU ms, runs and draws a frame and
the walks those draws put through it (walk sites x draws: an upper bound, every site may not run). The rows are the
keys RX_VK_PASS_TIMING=2 ranks by GPU ms, so the two tables join on the key.
Reads files only.
"""
import argparse
import collections
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

MAGIC = 0x07230203
DISK_MAGIC = 0x31505348
MODELS = {0: "vert", 1: "tesc", 2: "tese", 3: "geom", 4: "frag", 5: "comp", 5267: "task", 5268: "mesh", 5364: "task",
          5365: "mesh"}
SC_UNIFORM, SC_PRIVATE, SC_FUNCTION, SC_PUSH, SC_SSBO, SC_PSB = 2, 6, 7, 9, 12, 5349
OP_ENTRY, OP_TYPE_VOID, OP_TYPE_INT, OP_TYPE_POINTER, OP_TYPE_FUNCTION = 15, 19, 21, 32, 33
OP_FUNCTION, OP_PARAM, OP_FUNCTION_END, OP_CALL = 54, 55, 56, 57
OP_VARIABLE, OP_LOAD, OP_STORE, OP_ACCESS_CHAIN, OP_ARRAY_LENGTH = 59, 61, 62, 65, 68
OP_CONVERT_U_TO_PTR = 120
OP_LOOP_MERGE, OP_SELECTION_MERGE, OP_LABEL = 246, 247, 248
ATOMICS = set(range(227, 243))


def records(path):
    """(key, record bytes) of each record of a program cache, in the file's order"""
    with open(path, "rb") as f:
        head = f.read(16)
        if len(head) < 16 or struct.unpack_from("<I", head)[0] != DISK_MAGIC:
            raise SystemExit("%s: not a program cache (no HPS1 head)" % path)
        while True:
            h = f.read(16)
            if len(h) < 16:
                return
            key, size = struct.unpack("<QQ", h)
            body = f.read(size)
            if len(body) < size:
                return   # (cut short: the game stopped while writing it)
            yield key, body


def modules(body):
    """the SPIR-V modules of a record, in stage order: each stage's list is a u64 word count, then the words, the first
    the SPIR-V magic. Found by the magic and checked by walking the module's instructions to its exact end"""
    out = []
    at = 0
    magic = struct.pack("<I", MAGIC)
    while True:
        i = body.find(magic, at)
        if i < 0:
            return out
        at = i + 4
        if i < 8:   # (the record packs its fields: a module need not start on a word)
            continue
        n = struct.unpack_from("<Q", body, i - 8)[0]
        if n < 5 or i + 4 * n > len(body):
            continue
        words = struct.unpack_from("<%dI" % n, body, i)
        if not 0x00010000 <= words[1] <= 0x00010600:
            continue
        p = 5
        while p < n:
            wc = words[p] >> 16
            if wc == 0:
                break
            p += wc
        if p != n:
            continue
        out.append(words)
        at = i + 4 * n


def instructions(words):
    p = 5
    while p < len(words):
        wc = words[p] >> 16
        yield words[p] & 0xffff, words[p + 1:p + wc]
        p += wc


def analyse(words):
    """one stage's SPIR-V: its entry point's model, the helpers, the call sites"""
    ptr_class, var_class, int64 = {}, {}, set()
    void_types, func_types = set(), {}
    funcs, cur = [], None
    model = None
    entry_fn = None
    total = 0
    for op, a in instructions(words):
        total += 1
        if op == OP_ENTRY:
            model, entry_fn = MODELS.get(a[0], str(a[0])), a[1]
        elif op == OP_TYPE_VOID:
            void_types.add(a[0])
        elif op == OP_TYPE_INT and a[1] == 64:
            int64.add(a[0])
        elif op == OP_TYPE_POINTER:
            ptr_class[a[0]] = a[1]
        elif op == OP_TYPE_FUNCTION:
            func_types[a[0]] = (a[1], list(a[2:]))
        elif op == OP_VARIABLE:
            var_class[a[1]] = a[2]
        elif op == OP_FUNCTION:
            cur = {"id": a[1], "ret": a[0], "control": a[2], "type": a[3], "params": 0, "calls": [], "n": 0,
                   "push_u64": 0, "to_ptr": 0, "psb_ops": 0, "array_len": 0, "branches": 0, "ssbo_chains": 0,
                   "private_loads": 0, "atomics": 0, "loops": [], "depth": 0, "chain_class": {}}
            funcs.append(cur)
        elif cur is None:
            continue
        else:
            cur["n"] += 1
            if op == OP_PARAM:
                cur["params"] += 1
            elif op == OP_FUNCTION_END:
                cur = None
            elif op == OP_LOOP_MERGE:
                cur["loops"].append(a[0])
            elif op == OP_LABEL:
                while cur["loops"] and cur["loops"][-1] == a[0]:
                    cur["loops"].pop()
            elif op == OP_CALL:
                cur["calls"].append((a[2], len(cur["loops"])))
            elif op == OP_ACCESS_CHAIN:
                base_class = var_class.get(a[2], cur["chain_class"].get(a[2]))
                cur["chain_class"][a[1]] = base_class
                if base_class == SC_SSBO:
                    cur["ssbo_chains"] += 1
            elif op == OP_LOAD:
                cls = var_class.get(a[2], cur["chain_class"].get(a[2]))
                if cls == SC_PUSH and a[0] in int64:
                    cur["push_u64"] += 1
                elif cls == SC_PRIVATE:
                    cur["private_loads"] += 1
            elif op == OP_CONVERT_U_TO_PTR:
                cur["to_ptr"] += 1
                cur["chain_class"][a[1]] = ptr_class.get(a[0])
            elif op == OP_ARRAY_LENGTH:
                cur["array_len"] += 1
            elif op == OP_SELECTION_MERGE:
                cur["branches"] += 1
            elif op in ATOMICS:
                cur["atomics"] += 1
    by_id = {f["id"]: f for f in funcs}
    for f in funcs:
        f["walker"] = f["push_u64"] > 0 and f["to_ptr"] > 0
        ret_void = f["ret"] in void_types
        f["kind"] = ("load" if not ret_void and f["params"] == 1 else
                     "narrow store" if ret_void and f["params"] == 4 else
                     "store" if ret_void and f["params"] == 2 else
                     "cas" if not ret_void and f["params"] == 3 else
                     "atomic" if not ret_void and f["params"] == 2 and f["atomics"] else "other")
        # (the helpers are DontInline, but for the narrow-store compare-exchange loop, which has no function control: it
        # is known by its walk)
        f["global"] = f["params"] >= 1 and (f["walker"] or (f["control"] & 2 and (f["array_len"] or f["branches"])))
    # (call sites seen from the entry point: its own calls, and those of the functions it calls, one level of
    # helpers deep; a helper's own calls are not followed)
    sites = collections.Counter()
    looped = collections.Counter()
    seen = set()

    def visit(fid, depth_add):
        if fid in seen or fid not in by_id:
            return
        seen.add(fid)
        for callee, depth in by_id[fid]["calls"]:
            g = by_id.get(callee)
            if not g:
                continue
            if g["global"]:
                key = (g["kind"], g["walker"])
                sites[key] += 1
                if depth + depth_add:
                    looped[key] += 1
            else:
                visit(callee, depth_add + depth)

    visit(entry_fn, 0)
    helpers = [f for f in funcs if f["global"]]
    stage = {"model": model, "instructions": total, "sites": sites, "looped": looped,
             "ssbo_direct": sum(f["ssbo_chains"] for f in funcs if not f["global"]),
             "helpers": helpers, "psb": any(ptr_class.get(t) == SC_PSB for t in ptr_class)}
    return stage


def scenes(log):
    """[(first line, last line, mean draws a window)] of the run's 3D stretches: each run of the renderer's windows
    (`vk: <n> presents ... a frame: <d> draws`) with 250 draws or more in a row, between them the title, the menus and
    the loads (fewer). A cold-cache key's first `vk: in play:` line falls in the stretch that first draws it."""
    rx = re.compile(r"vk: (\d+) presents, [\d.]+ fps; a frame: (\d+) draws ")
    win = []
    with open(log, "rb") as f:
        for no, raw in enumerate(f, 1):
            m = rx.search(raw.decode("utf-8", "replace"))
            if m:
                win.append((no, int(m.group(2))))
    out, run = [], []
    for no, d in win + [(0, 0)]:
        if d >= 250:
            run.append((no, d))
        elif run:
            out.append((run[0][0], run[-1][0], sum(d for _, d in run) / len(run)))
            run = []
    return out


def first_met(log, route_file):
    """{key: {"line", "kind", "stages", "seg"}} from a cold-cache run's `vk: in play:` lines: the run's 3D stretches
    (scenes) by the line, and its route steps when a route file is given"""
    lines, marks = {}, []
    if route_file:
        import ab_run
        route = ab_run.load_route(route_file)
        folder = os.path.dirname(os.path.abspath(log))
        lines = ab_run.route_lines(route, folder)   # (a press's line: the step's marker line, when route.log has it, is earlier)
        try:
            with open(os.path.join(folder, "route.log"), encoding="utf-8", errors="replace") as f:
                for line in f:
                    m = re.match(r"^\s*-?[\d.]+ ([A-Za-z0-9_]+): marker \(line (\d+)\)", line)
                    if m:
                        lines[m.group(1)] = int(m.group(2))
        except OSError:
            pass
        marks = [(lines[s], s) for s in ("hub", "join", "mload", "inter", "pload", "go") if lines.get(s)]
    stretches = scenes(log)

    def segment(no):
        if marks:
            name = "boot / title"
            for at, s in marks:
                if no >= at:
                    name = {"hub": "hub", "join": "matchmaking", "mload": "match load", "inter": "intermission",
                            "pload": "phase I load", "go": "phase I"}[s]
            return name
        for i, (a, b, d) in enumerate(stretches):
            if a <= no <= b:
                return "scene %d (%.0f d)" % (i + 1, d)
        for i, (a, b, d) in enumerate(stretches):   # (first drawn in the frames before the stretch: the coming scene)
            if no < a:
                return "scene %d (%.0f d)" % (i + 1, d)
        return "scene %d (%.0f d)" % (len(stretches), stretches[-1][2] if stretches else 0)

    rx = re.compile(r"vk: in play: (\w+) ([0-9a-f]{16})(?: \(([0-9a-f]{16}) ([0-9a-f]{16})\))?")
    met = {}
    with open(log, "rb") as f:
        for no, raw in enumerate(f, 1):
            m = rx.search(raw.decode("utf-8", "replace"))
            if m:
                met.setdefault(int(m.group(2), 16), (no, m.group(1), (m.group(3), m.group(4))))
    return {k: {"line": no, "kind": kind, "stages": stages, "seg": segment(no)}
            for k, (no, kind, stages) in met.items()}, marks


def gpu_times(log):
    """{key: (ms a frame, runs a frame, draws a frame)} from the program lines (draw runs) and the dispatch spans of
    vk_gprof.cpp's reports, the mean of the log's reports: RX_VK_PASS_TIMING=2 (`vk:   <ms> ms  <n> runs ... prog <key>`,
    `vk:   m <ms> ms ... dispatch ... prog <key>`) or RX_VK_GPU_PASSES (`vk: GPU passes: prog <ms> ms <runs> runs <draws>
    draws prog <key>`, `vk: GPU passes: #<i> m <ms> ms ... | dispatch ... prog <key>`). A draw run's span has the same
    `prog <key>` label as its program line: only the program lines are taken for draws, only the spans for dispatches (a
    report lists 20 programs and 25 / 40 spans: the rest are not in it)"""
    prog = re.compile(r"vk:(?: GPU passes: prog)?\s+([\d.]+) ms\s+([\d.]+) runs.*?([\d.]+) draws.*?prog ([0-9a-f]{16})")
    span = re.compile(r"vk:(?: GPU passes: #\d+)?\s+[mu]\s+([\d.]+) ms .*?dispatch [^|]*?prog ([0-9a-f]{16})")
    sums, run_sum, draw_sum, reports = collections.defaultdict(float), collections.defaultdict(float), \
        collections.defaultdict(float), 0
    with open(log, "rb") as f:
        for raw in f:
            line = raw.decode("utf-8", "replace")
            if "the 25 spans that took the most" in line or "vk: GPU passes: end" in line:
                reports += 1
            m = prog.search(line)
            if m:
                key = int(m.group(4), 16)
                sums[key] += float(m.group(1))
                run_sum[key] += float(m.group(2))
                draw_sum[key] += float(m.group(3))
                continue
            m = span.search(line)
            if m:
                sums[int(m.group(2), 16)] += float(m.group(1))
    n = max(reports, 1)
    return {k: (v / n, run_sum[k] / n, draw_sum[k] / n) for k, v in sums.items()}, reports


def rank(rows, met, times, top, timing, scene=None):
    """One line a program, the walkers first: its stages, walks, the sites in loops, the buffers its helpers search,
    when it was first met, how many program keys share its stages' code, and (--timing) its GPU ms, runs, draws a
    frame and the walks those draws put through its sites at most"""
    family = collections.Counter()
    wallk = {}   # (key) -> the stage keys of the stages that walk: one fix serves every program key that shares them
    for key, var, stages in rows:
        mk = met.get(key)
        if not mk:
            continue
        sks = mk["stages"]
        walked = tuple(sks[min(i, len(sks) - 1)] for i, s in enumerate(stages)
                       if s["sites"][("load", True)] + s["sites"][("narrow store", True)])
        if walked and walked[0]:
            family[walked] += 1
            wallk[key] = walked
    out = []
    for key, var, stages in rows:
        walks = sum(s["sites"][("load", True)] + s["sites"][("narrow store", True)] for s in stages)
        loops = sum(s["looped"][("load", True)] + s["looped"][("narrow store", True)] for s in stages)
        if not walks:
            continue
        direct = sum(s["ssbo_direct"] for s in stages)
        ranges = max((h["array_len"] for s in stages for h in s["helpers"]), default=0)
        dedup = any(h["private_loads"] for s in stages for h in s["helpers"] if h["walker"])
        mk = met.get(key, {"line": None, "kind": "", "stages": ("", ""), "seg": "-"})
        if scene and not mk["seg"].startswith(scene):
            continue
        ms, runs, draws = times.get(key, (0.0, 0.0, 0.0))
        by = " ".join("%s%d/%d" % (s["model"][0], s["sites"][("load", True)] + s["sites"][("narrow store", True)],
                                   s["looped"][("load", True)] + s["looped"][("narrow store", True)])
                      for s in stages
                      if s["sites"][("load", True)] + s["sites"][("narrow store", True)])
        out.append({"key": key, "var": var, "kind": mk["kind"], "models": ",".join(s["model"] for s in stages),
                    "walks": walks, "loops": loops, "direct": direct, "ranges": ranges, "dedup": dedup, "by": by,
                    "line": mk["line"], "seg": mk["seg"], "shares": family.get(wallk.get(key, ""), 1),
                    "ms": ms, "runs": runs, "draws": draws})
    out.sort(key=lambda r: (-r["walks"], -r["loops"], -r["ms"]))
    head = "rank (walkers first; walks = sites a load or a narrow store may take through the table, in loops = sites " \
           "inside a loop body; direct = storage-buffer accesses bound; ranges = buffers each helper searches; " \
           "shares = program keys with the same stage code; by stage = walks/loops of the stages that walk)"
    if timing:
        head += "; ms, runs and draws a frame from %s; walks a frame <= walks x draws" % timing
    print(head)
    print("  %-16s %-8s %-13s %5s %5s %6s %3s %-13s %6s %7s %6s %7s %9s" % (
        "key", "kind", "by stage", "walks", "loops", "direct", "rng", "first met", "shares", "gpu ms", "runs", "draws",
        "walks/frame"))
    for r in out[:top]:
        print("  %016x %-8s %-13s %5d %5d %6d %3d %-13s %6d %7s %6s %7s %9s" % (
            r["key"], r["kind"], r["by"][:13], r["walks"], r["loops"], r["direct"], r["ranges"], r["seg"],
            r["shares"], ("%.3f" % r["ms"]) if r["ms"] else "", ("%.1f" % r["runs"]) if r["runs"] else "",
            ("%.1f" % r["draws"]) if r["draws"] else "",
            ("%.0f" % (r["walks"] * r["draws"])) if r["draws"] else ""))
    walkers = [r for r in out if r["walks"]]
    both = [r for r in walkers if r["ms"]]
    print("  %d programs walk; %d of them are in the timing report (%s of its %.2f ms a frame)." % (
        len(walkers), len(both), ("%.2f ms" % sum(r["ms"] for r in both)) if both else "no", sum(t[0] for t in times.values())))
    if met:
        segs = collections.Counter(r["seg"] for r in walkers)
        sites = collections.Counter()
        for r in walkers:
            sites[r["seg"]] += r["walks"]
        for seg in sorted(sites, key=lambda s: -sites[s]):
            print("  %-14s %3d walkers, %5d walk sites" % (seg, segs[seg], sites[seg]))
    # (the per-invocation cost: a fragment site runs for every pixel it shades, a vertex one for every vertex, a
    # compute one once a dispatch: the sites in loops are those that run again per trip)
    for model, what in (("frag", "per pixel"), ("vert", "per vertex"), ("comp", "a dispatch")):
        rows_m = [(key, var, stages) for key, var, stages in rows
                  if any(s["model"] == model and s["looped"][("load", True)] + s["looped"][("narrow store", True)]
                         for s in stages)]
        if not rows_m:
            continue
        print("  %s stages with walk sites in a loop (%s x trips), the most first:" % (model, what))
        got = []
        for key, var, stages in rows_m:
            mk = met.get(key)
            if not mk or (scene and not mk["seg"].startswith(scene)):
                continue
            got.append((sum(s["looped"][("load", True)] + s["looped"][("narrow store", True)]
                            for s in stages if s["model"] == model), key, stages, mk))
        for loops, key, stages, mk in sorted(got, reverse=True)[:8]:
            s = [s for s in stages if s["model"] == model][0]
            print("    %016x  %3d in loops of %3d walks  direct %4d  ranges %2d  %s" % (
                key, loops, s["sites"][("load", True)] + s["sites"][("narrow store", True)], s["ssbo_direct"],
                max((h["array_len"] for h in s["helpers"]), default=0), mk["seg"]))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("cache", help="afterglow_programs.bin")
    ap.add_argument("--order", help="game.log of a run that began with an empty program cache (`vk: in play:` lines)")
    ap.add_argument("--route", help="the route file that run took (its steps split the run; without it, the run's 3D "
                                    "stretches do)")
    ap.add_argument("--timing", help="game.log of an RX_VK_PASS_TIMING=2 run")
    ap.add_argument("--key", action="append", default=[], help="only these programs (hex, a prefix is enough)")
    ap.add_argument("--all", action="store_true", help="list programs without global helpers too")
    ap.add_argument("--tsv", help="one line a program and stage to this file")
    ap.add_argument("--rank", nargs="?", const=40, type=int, metavar="N",
                    help="one line a program, the walkers first, joined with --order and --timing (default 40 rows)")
    ap.add_argument("--scene", metavar="NAME",
                    help="only the programs first met in the scenes whose name starts with NAME (e.g. 'scene 5')")
    a = ap.parse_args()

    met, marks = ({}, [])
    if a.order:
        met, marks = first_met(a.order, a.route)
    times, reports = gpu_times(a.timing) if a.timing else ({}, 0)

    rows = []
    variants = collections.Counter()
    for key, body in records(a.cache):
        hexkey = "%016x" % key
        if a.key and not any(hexkey.startswith(k.lower()) for k in a.key):
            continue
        variants[key] += 1
        stages = [analyse(w) for w in modules(body)]
        rows.append((key, variants[key], stages))

    tsv = open(a.tsv, "w", encoding="utf-8", newline="\n") if a.tsv else None
    if tsv:
        tsv.write("key\tvariant\tfirst_met\tgpu_ms\tstage\tinstructions\tload_walks\tload_walks_in_loops\t"
                  "narrow_store_walks\tstores_searched\tatomics_searched\tssbo_direct\tsearch_ranges\truns\tdraws\t"
                  "walks_a_frame\n")
    totals = collections.Counter()
    by_segment = collections.defaultdict(collections.Counter)
    with_walks = []
    for key, var, stages in rows:
        seg = met[key]["seg"] if met and key in met else "-"
        n_walk = sum(s["sites"][("load", True)] + s["sites"][("narrow store", True)] for s in stages)
        n_glob = sum(sum(s["sites"].values()) for s in stages)
        totals["programs"] += 1
        totals["stages"] += len(stages)
        by_segment[seg]["programs"] += 1
        if n_glob:
            totals["with global helpers"] += 1
            by_segment[seg]["with global helpers"] += 1
        if n_walk:
            totals["with walks"] += 1
            by_segment[seg]["with walks"] += 1
            with_walks.append((key, var, seg, stages))
        for s in stages:
            totals["walk sites"] += s["sites"][("load", True)] + s["sites"][("narrow store", True)]
            totals["walk sites in loops"] += s["looped"][("load", True)] + s["looped"][("narrow store", True)]
            by_segment[seg]["walk sites"] += s["sites"][("load", True)] + s["sites"][("narrow store", True)]
            if tsv:
                ranges = max((h["array_len"] for h in s["helpers"]), default=0)
                walks = s["sites"][("load", True)] + s["sites"][("narrow store", True)]
                draws = times[key][2] if key in times else 0.0
                tsv.write("%016x\t%d\t%s\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\t%s\t%s\n" % (
                    key, var, seg, ("%.3f" % times[key][0]) if key in times else "", s["model"], s["instructions"],
                    s["sites"][("load", True)], s["looped"][("load", True)], s["sites"][("narrow store", True)],
                    s["sites"][("store", False)] + s["sites"][("store", True)],
                    s["sites"][("atomic", False)] + s["sites"][("atomic", True)] + s["sites"][("cas", False)]
                    + s["sites"][("cas", True)], s["ssbo_direct"], ranges,
                    ("%.1f" % times[key][1]) if key in times else "", ("%.1f" % draws) if draws else "",
                    ("%.0f" % (walks * draws)) if draws else ""))
    if tsv:
        tsv.close()

    print("%s: %d program records, %d stages; %d with global-memory helpers, %d whose stages walk the page table "
          "(%d walk sites, %d of them in loops)" % (a.cache, totals["programs"], totals["stages"],
                                                     totals["with global helpers"], totals["with walks"],
                                                     totals["walk sites"], totals["walk sites in loops"]))
    if met:
        print("first met (route steps: %s):" % ", ".join("%s line %d" % (s, l) for l, s in marks))
        for seg, c in by_segment.items():
            print("  %-14s %4d programs, %3d with global helpers, %3d walk, %4d walk sites" % (
                seg, c["programs"], c["with global helpers"], c["with walks"], c["walk sites"]))
    if a.timing:
        walking = {k for k, v, seg, s in with_walks}
        in_cache = {k for k, v, s in rows}
        print("GPU times from %s: %d reports, %d programs timed, %.2f ms a frame: %.2f ms in programs that walk, %.2f ms "
              "in programs that do not, %.2f ms in programs not in this cache" % (
                  a.timing, reports, len(times), sum(t[0] for t in times.values()),
                  sum(t[0] for k, t in times.items() if k in walking),
                  sum(t[0] for k, t in times.items() if k in in_cache and k not in walking),
                  sum(t[0] for k, t in times.items() if k not in in_cache)))
    if a.rank is not None:
        rank(rows, met, times, a.rank, a.timing, a.scene)
        if not a.all:
            return 0
    listed = rows if a.all else [(k, v, s) for k, v, seg, s in with_walks]
    print("programs (key, variant, first met, GPU ms a frame): per stage: model, instructions; walks = load sites + "
          "narrow-store sites that go through the page table (in loops); searched only = stores / atomics; direct = "
          "storage-buffer accesses the pass bound; ranges = bound buffers each helper searches")
    for key, var, stages in sorted(listed, key=lambda r: -times.get(r[0], (0.0, 0.0, 0.0))[0]):
        seg = met[key]["seg"] if met and key in met else "-"
        print("  %016x/%d  %-13s %s" % (key, var, seg, ("%.3f ms" % times[key][0]) if key in times else ""))
        for s in stages:
            w = s["sites"][("load", True)] + s["sites"][("narrow store", True)]
            wl = s["looped"][("load", True)] + s["looped"][("narrow store", True)]
            st = s["sites"][("store", False)] + s["sites"][("store", True)]
            at = sum(v for (k, _), v in s["sites"].items() if k in ("atomic", "cas"))
            ranges = max((h["array_len"] for h in s["helpers"]), default=0)
            dedup = any(h["private_loads"] for h in s["helpers"] if h["walker"])
            print("      %-4s %6d instr  walks %3d (%d in loops)%s  searched only %3d stores, %2d atomics  direct %4d  "
                  "ranges %d" % (s["model"], s["instructions"], w, wl, ", dedup" if dedup else "", st, at,
                                 s["ssbo_direct"], ranges))
    return 0


if __name__ == "__main__":
    sys.exit(main())
