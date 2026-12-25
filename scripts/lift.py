#!/usr/bin/env python3
"""Standalone lift driver for Duskbloods Network Test (main, subsdk0, sdk)."""
import argparse
import collections
import json
import os
import pickle
import struct
import sys
import time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import env
import progress

PROGRESS = None

def parse_args():
    p = argparse.ArgumentParser(description="Lift Duskbloods modules into C")
    p.add_argument("--exefs", default=os.path.join(env.GAME_DIR, "exefs"))
    p.add_argument("--work", default=env.WORK_DIR)
    p.add_argument("--host", default=None, help="Host runtime directory for HLE detection")
    p.add_argument("--rechunk", action="store_true", help="Recompute chunk boundaries")
    p.add_argument("--hooks", default=os.environ.get("AG_LIFT_HOOKS") or None,
                   help="Address hook files, ';'-separated (lifter/addr_hooks.py; also AG_LIFT_HOOKS). Unset = the "
                        "product set scripts/hooks/dusk_plugin.txt + speed.txt; 'default;<file>' adds a file; 'none' = "
                        "no hook file")
    p.add_argument("--entries", default=None, help="extra function entries (default <work>/extra_entries.txt if present)")
    p.add_argument("--tables", default=None, help="extra switch cases (default <work>/extra_tables.txt if present)")
    p.add_argument("--out", default="sa", help="output folder under --work (default sa)")
    p.add_argument("--progress-json", metavar="PATH", default=os.environ.get(progress.ENV) or None,
                   help="also write lift progress to PATH as JSON (also " + progress.ENV + ")")
    p.add_argument("--only", default=None,
                   help="(knob tests, scripts/knob_diff.py) lift only these functions into <work>/<out>/gen: a file of hex "
                        "addresses, or sample:<n>:<seed> = n compiler-made functions at random (listed in <out>/only.txt), "
                        "or sample:<n>:<seed>+<file> = both")
    a = p.parse_args()
    if a.only and a.out == "sa":
        p.error("--only writes a partial lift: give it its own --out folder, not sa")
    return a


ONLY_MAX_INSNS = 1500   # (sample: functions up to this size, so the test's C compiles quickly)


def save_cache(path, L):
    """the discovery cache, written beside it and renamed over it: a lift stopped while writing leaves the old one whole"""
    tmp = path + ".tmp"
    try:
        with open(tmp, "wb") as f:
            pickle.dump({"funcs": L.funcs, "jt": L.jt, "plt": L.plt, "stats": L.stats}, f)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise


def mem_note(what):
    """AG_LIFT_MEMLOG=1: this process's memory after a lift stage (Windows: working set and commit with their peaks)"""
    if os.environ.get("AG_LIFT_MEMLOG", "").strip().lower() in ("", "0", "off", "no"):
        return
    if os.name != "nt":
        import resource
        print("memory after %s: peak RSS %.2f GB" % (what, resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 2 ** 20),
              flush=True)
        return
    import ctypes
    import ctypes.wintypes as wt

    class PMC(ctypes.Structure):
        _fields_ = [("cb", wt.DWORD), ("faults", wt.DWORD)] + [(n, ctypes.c_size_t) for n in (
            "peak_ws", "ws", "peak_paged", "paged", "peak_nonpaged", "nonpaged", "commit", "peak_commit")]
    k = ctypes.windll.kernel32
    k.GetCurrentProcess.restype = wt.HANDLE
    k.K32GetProcessMemoryInfo.argtypes = [wt.HANDLE, ctypes.POINTER(PMC), wt.DWORD]
    m = PMC()
    m.cb = ctypes.sizeof(PMC)
    k.K32GetProcessMemoryInfo(k.GetCurrentProcess(), ctypes.byref(m), m.cb)
    g = 2 ** 30
    print("memory after %s: working set %.2f GB (peak %.2f), commit %.2f GB (peak %.2f)"
          % (what, m.ws / g, m.peak_ws / g, m.commit / g, m.peak_commit / g), flush=True)


def lift_only(L, spec, out_dir, gen_dir):
    """--only: the C of a few functions under the knobs now set; their callees stay calls (knob_diff.py stubs them)"""
    import random

    import bodycache
    import codegen   # (main imports the lifter modules as its locals: lift_only needs its own)
    spec, _, extra = spec.partition("+") if spec.startswith("sample:") else (spec, "", "")
    if spec.startswith("sample:"):
        _, n, seed = spec.split(":")
        sj = getattr(L, "setjmp_owner", None) or {}
        pool = sorted(e for e, (body, _) in L.funcs.items()
                      if e in L._ag_eh and e not in L.plt and e not in sj and e not in L.no_local
                      and len(body) <= ONLY_MAX_INSNS)
        chosen = sorted(random.Random(int(seed)).sample(pool, min(int(n), len(pool))))
    else:
        chosen, extra = [], spec
    if extra:   # (a file of addresses: taken as they are, no size or kind filter)
        with open(extra) as f:
            chosen = sorted(set(chosen) | {int(w, 16) for line in f for w in line.split("#")[0].split()})
    missing = [e for e in chosen if e not in L.funcs]
    if missing:
        raise SystemExit("--only: %d functions are not lifted here, first %#x" % (len(missing), missing[0]))
    with open(os.path.join(out_dir, "only.txt"), "w", newline="\n") as f:
        f.write("# lift.py --only (addresses of the game's code: never in git)\n")
        f.writelines("%x\n" % e for e in chosen)
    codegen.presummarize(L, chosen)   # (AG_LIFT_CALLABI: the callees' summaries need the functions left out here)
    L.funcs = bodycache.materialize({e: L.funcs[e] for e in chosen})   # (dict / set values pass as they are)
    for name in os.listdir(gen_dir):   # (an earlier --only into the same folder)
        if name.startswith("code_") and name.endswith(".c"):
            os.remove(os.path.join(gen_dir, name))
    files = L.write(gen_dir)
    print(f"--only: {len(chosen)} functions into {len(files)} files in {gen_dir}")
    mem_note("the --only write")
    if codegen.stats:
        print("codegen: %s; %s" % (codegen.summary(), ", ".join("%s %d" % kv for kv in sorted(codegen.stats.items()))))

# V8 embedded builtins: reached only through this layout table of 16-byte entries (instruction offset, length, metadata offset, length)
V8_BLOB = 0x8001ba80
V8_LAYOUT = 0x84af8790

def v8_builtins(img):
    out, p, last = set(), V8_LAYOUT, -1
    while True:
        off, length = struct.unpack_from("<2I", img.mem, p - 0x80000000)
        if off <= last or not length or length > 0x100000:
            return out
        out.add(V8_BLOB + off)
        last, p = off, p + 16

def v8_range(img):
    """(start, end) of the V8 snapshot code blob (its builtins are entries already, its labels never are)"""
    end, p, last = V8_BLOB, V8_LAYOUT, -1
    while True:
        off, length = struct.unpack_from("<2I", img.mem, p - 0x80000000)
        if off <= last or not length or length > 0x100000:
            return V8_BLOB, end
        end = max(end, V8_BLOB + off + length)
        last, p = off, p + 16

def main():
    global PROGRESS
    args = parse_args()
    scan = None
    if not args.only:
        PROGRESS = args.progress_json
        progress.reset(PROGRESS)
        if PROGRESS:
            scan = progress.Compile(5, 5, path=PROGRESS, step="scan")
    progress.watch_parent(lambda: PROGRESS)
    repo_root = str(env.REPO)
    sys.path[:0] = env.LIFTER_PATHS

    import kit, nso2, nso, insn, lift_fixes, nx_image, a64_lift, a64emit, a64_rtgen, rtgen, standalone, chunks, codegen, seeds
    import table_rule
    import bodycache

    import v8entry
    import v8catch
    import addr_hooks   # (the hook files first: a wrong name stops the lift now, not after the walk)
    hook_files = addr_hooks.files(args.hooks, os.path.join(os.path.dirname(os.path.abspath(__file__)), "hooks"))
    insn.install()
    lift_fixes.install()
    seeds.install()
    codegen.install()   # (AG_LIFT_* knobs; nothing when none is set)

    t0 = time.time()
    print("Initializing MultiImage (main, subsdk0, sdk)...")

    host_dir = args.host or os.path.join(repo_root, "host")

    class MultiImage(nx_image.NxImage):
        def __init__(self, exefs, hle=()):
            base = 0x80000000
            nx_image.MAIN_BASE = base
            all_mods = nso.load_exefs(exefs)
            self.modules = [m for m in all_mods if m.name in ("main", "subsdk0", "sdk")]
            self.skipped = [m.name for m in all_mods if m.name not in ("main", "subsdk0", "sdk")]
            for m in self.modules:
                m.base = base
                size = (m.segments[2][0] + m.segments[2][1] + m.bss_size + 0xFFF) & ~0xFFF
                if len(m.image) < size:
                    m.image.extend(bytes(size - len(m.image)))
                base += size
            self.end = base
            self.mem = bytearray(self.end - nx_image.MAIN_BASE)
            for m in self.modules:
                self.mem[m.base - nx_image.MAIN_BASE : m.base - nx_image.MAIN_BASE + len(m.image)] = m.image
            self.hle = set(hle)
            self.exports = {}
            for m in self.modules:
                for s in m.symbols:
                    if s["defined"] and s["name"] and s["name"] not in self.exports:
                        self.exports[s["name"]] = (m, s)
            self.hooks, self.hook_syms, self.tramp, self.unresolved = {}, {}, {}, {}
            for sym in sorted(self.hle):
                hit = self.exports.get(sym)
                if hit:
                    m, s = hit
                    name = nx_image.c_ident(sym)
                    self.hooks[m.base + s["value"]] = name
                    self.hook_syms[name] = sym
            self._relocate()
            self.code = [(m.base + lo, m.base + hi, m.name) for m in self.modules for lo, hi in [m.code_range()]]
            self._entries()
            self.names = self.symbol_names()

        def _entries(self):
            super()._entries()
            for i in range(880):
                self.entries.add(0x84927690 + i * 16)
            self.entries |= v8_builtins(self)

        def _relocate(self):
            for m in self.modules:
                bind = {s["name"]: s["bind"] for s in m.symbols}
                for r in m.relocs:
                    at = m.base + r["offset"] - nx_image.MAIN_BASE
                    if r["type"] == "RELATIVE":
                        v = m.base + r["addend"]
                    elif r["type"] in ("ABS64", "GLOB_DAT", "JUMP_SLOT"):
                        v = self.resolve(r["sym"], bind.get(r["sym"]) == "weak") + (r["addend"] if r["type"] == "ABS64" else 0)
                    elif r["type"] in (1031, "TLSDESC"):
                        v = 0
                    else:
                        raise SystemExit(f"{m.name}: relocation type {r['type']} at {r['offset']:#x} not supported")
                    struct.pack_into("<Q", self.mem, at, v & 0xFFFFFFFFFFFFFFFF)

    all_mods = nso.load_exefs(args.exefs)
    load_mods = [m for m in all_mods if m.name in ("main", "subsdk0", "sdk")]
    hle, stubbed = standalone.hle_set(load_mods, host_dir)
    print(f"Standalone HLE: {len(hle)} implemented functions, {len(stubbed)} OS-facing imports to stub")
    hle_all = hle | stubbed

    img = MultiImage(args.exefs, hle=hle_all)
    mem_note("image")
    out_dir = os.path.join(args.work, args.out)
    img_dir = os.path.join(out_dir, "image")
    gen_dir = os.path.join(out_dir, "gen")
    os.makedirs(gen_dir, exist_ok=True)
    progress.cleanup_tmp(out_dir)

    if not args.only:   # (--only writes no image: the knob test needs only the C)
        os.makedirs(img_dir, exist_ok=True)
        meta = img.write(img_dir)
        layout_str = ", ".join(f"{m['name']}@{m['base']:#x}+{m['size']:#x}" for m in meta["modules"])
        print(f"Image layout: {layout_str}")
        print(f"Skipped modules: {img.skipped}")
        if scan is not None:
            scan.add(1, count=1)

    L = a64_lift.Lifter(img)
    cache_path = os.path.join(args.work, "discovered_funcs.pkl")
    compact = bool(args.only) and bodycache.on()   # (AG_LIFT_BODYCACHE: compact bodies, --only lifts only)
    if bodycache.on() and not args.only:
        print("AG_LIFT_BODYCACHE: ignored (it is for --only lifts)")
    if os.path.exists(cache_path):
        cache_data = bodycache.load(cache_path) if compact else None
        if cache_data is not None:
            print(f"Loading compact bodies from {bodycache.path(cache_path)}...")
        else:
            print(f"Loading cached discovered functions from {cache_path}...")
            with open(cache_path, "rb") as f:
                cache_data = pickle.load(f)
            if compact:
                cache_data["src"] = None
        L.funcs = cache_data["funcs"]
        L.jt = cache_data["jt"]
        L.plt = cache_data["plt"]
        L.stats = cache_data.get("stats", collections.Counter())
        if compact and cache_data.get("src") is None:
            bodycache.save(cache_path, L)   # (compacts L.funcs in place: each dict body goes as its Body is made)
            print(f"Wrote compact bodies to {bodycache.path(cache_path)}")
        del cache_data
        # (what discover() leaves besides the cached tables: its walked entries, setjmp's return addresses among
        # them, and the setjmp owners; without these a cached lift lost every setjmp wrap, so a longjmp returned)
        L.entries |= set(L.funcs)
        L.find_setjmp_owners()
        print(f"Loaded {len(L.funcs)} functions from cache in {time.time() - t0:.2f}s; "
              f"setjmp owners {L.stats['setjmp_owners']}")
        mem_note("the cache load")
        if scan is not None:
            scan.add(1, count=1)
    else:
        print("Discovering functions across all 3 modules...")
        t_disc = time.time()
        if scan is not None:
            walk_est = max(1, len(L.entries) - len(img.hooks))
            scan.plan(scan.done + walk_est + 3, scan.weight_done + walk_est + 3)
            orig_walk = L.walk
            walk_batch = 0

            def _tracked_walk(e):
                nonlocal walk_batch
                walk_batch += 1
                if walk_batch >= 200:
                    if scan.done + walk_batch > scan.count - 3:
                        scan.plan(scan.done + walk_batch + 3, scan.weight_done + walk_batch + 3)
                    scan.add(walk_batch, count=walk_batch)
                    walk_batch = 0
                return orig_walk(e)

            L.walk = _tracked_walk
            try:
                L.discover()
            finally:
                L.walk = orig_walk
                if walk_batch:
                    if scan.done + walk_batch > scan.count - 3:
                        scan.plan(scan.done + walk_batch + 3, scan.weight_done + walk_batch + 3)
                    scan.add(walk_batch, count=walk_batch)
                if scan.done < scan.count - 3:
                    rest = (scan.count - 3) - scan.done
                    scan.add(rest, count=rest)
        else:
            L.discover()
        print(f"Discovered {len(L.funcs)} functions in {time.time() - t_disc:.2f}s")
        print(f"Saving discovery cache to {cache_path}...")
        save_cache(cache_path, L)

    # entries added after the discovery cache was made: walk them, and re-walk the functions they now cut short
    # (and the seeds of lifter/seeds.py: entries the discovery cannot see, switch cases its table reader missed)
    seed_entries = seeds.load_entries(args.entries or os.path.join(args.work, "extra_entries.txt"))
    seed_tables = seeds.load_tables(args.tables or os.path.join(args.work, "extra_tables.txt"))
    asm_on = seeds.asm_entries_on(have_map=bool(seed_entries))
    if asm_on:
        asm = seeds.asm_entries(L, img, v8=[v8_range(img)])
        print(f"Asm entries (AG_LIFT_ASM_ENTRIES): {len(asm)} ({len(asm - seed_entries)} not in the seed file)")
        with open(os.path.join(args.work, "asm_entries.txt"), "w", newline="\n") as f:   # (the converter hashes it)
            f.write("# lifter/seeds.py (AG_LIFT_ASM_ENTRIES) (game-derived: never in git)\n")
            f.writelines("%x\n" % e for e in sorted(asm))
        seed_entries |= asm
    if table_rule.on():
        rule, _ = table_rule.tables(L, img, V8_BLOB, V8_LAYOUT)
        picked = table_rule.select(rule, L.jt, table_rule.walked_brs(L, rule), L.function_extent)
        table_rule.write(os.path.join(args.work, "asm_tables.txt"), picked)
        print(f"Asm tables (AG_LIFT_ASM_TABLES): {len(rule)} switches read, {len(picked)} seeded "
              f"({len(set(picked) - set(seed_tables))} not in the seed file)")
        for pc, t in picked.items():
            seed_tables.setdefault(pc, set()).update(t)
    seeded, seeded_tables, skipped = seeds.apply(L, img, seed_entries, seed_tables)
    if seed_entries or seed_tables:
        print(f"Seeds: {len(seed_entries)} entries ({len(seeded)} new, {len(skipped)} left out: host-emulated, "
              f"hooked or not code), {len(seed_tables)} switch tables ({len(seeded_tables)} gain cases)")
    new = {e for e in v8_builtins(img) if e not in L.funcs and e not in img.hooks} | seeded
    if new or seeded_tables:
        L.entries |= new
        affected = {e for e, (body, _) in L.funcs.items()
                    if not new.isdisjoint(body.keys()) or not seeded_tables.isdisjoint(body.keys())}
        for e in sorted(new | affected):
            L.funcs[e] = L.walk(e)
        print(f"Walked {len(new)} new entries, re-walked {len(affected)} functions")
        if new or affected:   # (nothing walked: funcs and jt are as loaded, so a rewrite only costs a pickle.dump's memory)
            if compact:
                bodycache.save(cache_path, L)   # (the .bodies file; the pickle stays as other lifts read it)
            else:
                save_cache(cache_path, L)
    print(v8entry.apply(L, img, v8_builtins(img)))   # (V8's exception handlers: entries, the calls they return to wrapped)
    print(v8catch.apply(L, img, V8_BLOB, V8_LAYOUT))   # (try / catch inside the builtins: their handler tables)
    mem_note("seeds and V8")

    overlap = set(L.funcs) & set(img.hooks)
    if overlap:
        print(f"Removing {len(overlap)} hooked functions from lifted functions set...")
        for a in overlap:
            del L.funcs[a]
    if scan is not None:
        scan.add(1, count=1)
    codegen.prepare(L)
    mem_note("codegen.prepare")

    hooked = addr_hooks.Installed()
    if hook_files:
        skipped = []
        hooked = addr_hooks.install(addr_hooks.parse(hook_files, img, skipped), L, img)
        print(f"Address hooks from {'; '.join(hook_files)}: {len(hooked.lines)}"
              f"{'' if args.hooks else ' (the default set)'}")
        for line in hooked.lines:
            print(f"  {line}")
        if skipped:
            print(f"  (the same line again, placed once: {', '.join(skipped)})")
    else:
        print(f"Address hooks: none ({args.hooks!r}: no hook file)")
    L._ag_wrap = hooked.wrap   # (codegen: wrapped functions keep their stub and have no call summary)
    if hooked.wrap:
        L.emit_function = addr_hooks.wrap_emit(L, hooked.wrap)

    # Runtime headers
    a64_rtgen.write(gen_dir)
    rtgen.write(gen_dir)
    a64_h_path = os.path.join(gen_dir, "a64.h")
    with open(a64_h_path, "r") as f:
        a64_h_text = f.read()
    if "#include <math.h>" not in a64_h_text:
        a64_h_text = a64_h_text.replace("#include <string.h>", "#include <string.h>\n#include <math.h>")
    if "hos_trace_plt" not in a64_h_text:
        a64_h_text += "\nvoid hos_trace_plt(struct GuestContext *c, unsigned int idx);\n"
    if "hos_plt_trace_on" not in a64_h_text:   # (read by the main PLT stubs, a64_lift.py)
        a64_h_text += "\nextern int hos_plt_trace_on;\n"
    with open(a64_h_path, "w") as f:
        f.write(a64_h_text)
    with open(os.path.join(gen_dir, "lift_knobs.txt"), "w") as f:   # (build.py puts it into <exe>.build.json)
        f.write("%s, dirty summary %s%s\n" % (codegen.summary(), "on" if rtgen.dirtysum() else "off",
                                              ", asm entries on" if asm_on else ""))

    if scan is not None:
        scan.add(1, count=1)
    if args.only:
        return lift_only(L, args.only, out_dir, gen_dir)

    # Standalone runtime helpers
    start_hook, exit_hook = standalone.write_image_c(gen_dir, img, meta, args.exefs)
    print(f"Generated hos_image.c (thread hooks {start_hook:#x}, {exit_hook:#x})")
    num_stubs = standalone.gen_stubs(gen_dir, meta, host_dir)
    print(f"Generated a64_stubs.c ({num_stubs} OS-facing stubs)")
    nvn = standalone.nvn_exports(img.modules, host_dir)
    standalone.write_nvn_exports(gen_dir, nvn)
    print(f"Generated nvn2_exports.c ({len(nvn)} NVN exports routed to host)")
    addr_hooks.write_c(gen_dir, img, meta, hooked)
    print(f"Generated a64_plugin.c ({len(hooked.sites)} plugin sites)")

    if scan is not None:
        rest = max(0, scan.count - scan.done)
        if rest:
            scan.add(rest, count=rest)
    # Parallel chunk emission
    print("Emitting C chunks in parallel...")
    t_chunks = time.time()
    emit_jobs = chunks.emit_jobs()
    prog = progress.Compile(len(L.funcs), len(L.funcs), target=os.path.join(img_dir, "image.bin"),
                            jobs=emit_jobs, path=PROGRESS, step="lift")
    files = chunks.write(L, gen_dir, img_dir, rechunk=args.rechunk, counters=[codegen.stats],
                         jobs=emit_jobs, on_emit=lambda delta: prog.add(delta, count=delta))
    prog.finish()
    c_bytes = sum(os.path.getsize(f) for f in files)
    print(f"Wrote {len(files)} chunk files ({c_bytes / (1024*1024):.1f} MB) in {time.time() - t_chunks:.2f}s")
    if codegen.stats:
        print("codegen: %s; %s" % (codegen.summary(), ", ".join("%s %d" % kv for kv in sorted(codegen.stats.items()))))
    print(f"Lift complete in {time.time() - t0:.2f}s")

if __name__ == "__main__":
    try:
        main()
    except SystemExit as e:
        if e.code not in (None, 0):
            progress.fail(PROGRESS, e.code if isinstance(e.code, int) else 1)
        raise
    except BaseException:
        progress.fail(PROGRESS, 1)
        raise
