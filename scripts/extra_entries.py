#!/usr/bin/env python3
"""(afterglow) Write <work>/extra_entries.txt and extra_tables.txt for lift.py (lifter/seeds.py) from a function map
made outside Afterglow: the no-entry functions and short / missing switch tables of a coverage comparison (trap_sites
TSV: kind, address, function, detail), the full case lists of the map's switch tables, and the functions of a code
block whose address code builds (adr, adrp + add). The files are game-derived: they stay in the work dir.

  python scripts/extra_entries.py --work <work dir> --trap-sites <trap_sites.tsv> --functions <function_list.tsv>
      --switches 0x80000000=<main switch_tables.tsv> --switches 0x8a0e0000=<sdk switch_tables.tsv>
      --block 0x8093950c-0x80973354 --skip-function 0x82b1d730
"""
import argparse
import json
import os

import numpy as np


def hx(s):
    return int(s, 16)


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--work", required=True)
    p.add_argument("--trap-sites", required=True)
    p.add_argument("--functions", help="the map's function_list.tsv (main offsets): adr-taken functions of --block")
    p.add_argument("--switches", action="append", default=[], help="BASE=switch_tables.tsv (offsets from BASE)")
    p.add_argument("--block", help="LO-HI: code block whose adr / adrp+add-taken map functions become entries")
    p.add_argument("--skip-function", action="append", default=[], help="leave this function's switches alone")
    p.add_argument("--image", help="image dir with image.bin / image.json (default <work>/sa/image)")
    a = p.parse_args()
    skip = {hx(x) for x in a.skip_function}

    entries, short, notable = {}, {}, set()
    for line in open(a.trap_sites, encoding="utf-8"):
        f = line.rstrip("\n").split("\t")
        if len(f) < 4 or f[0] == "kind":
            continue
        kind, at, fn = f[0], hx(f[1]), hx(f[2])
        if kind == "no_entry_no_unwind":
            entries[at] = "no entry: " + f[3]
        elif fn in skip:
            continue
        elif kind == "switch_short":
            short[at] = {hx(x) for x in f[3].split(None, 1)[1].split(",") if x}
        elif kind == "switch_no_table":
            notable.add(at)

    full = {}
    for spec in a.switches:
        base, path = spec.split("=", 1)
        base = int(base, 0)
        for line in open(path, encoding="utf-8"):
            f = line.rstrip("\n").split("\t")
            if f[0] == "insn":
                continue
            full[base + int(f[0], 16)] = {base + int(x, 16) for x in f[9].split(",") if x}
    tables = {}
    for at, missing in short.items():
        tables[at] = full.get(at, set()) | missing
    lost = sorted(at for at in notable if at not in full)
    for at in notable:
        if at in full:
            tables[at] = full[at]

    if a.block and a.functions:
        lo, hi = (int(x, 0) for x in a.block.split("-"))
        starts = set()
        for line in open(a.functions, encoding="utf-8"):
            f = line.rstrip("\n").split("\t")
            if f[0] != "start":
                s = 0x80000000 + int(f[0], 16)
                if lo <= s < hi:
                    starts.add(s)
        img = a.image or os.path.join(a.work, "sa", "image")
        meta = json.load(open(os.path.join(img, "image.json")))
        mem = open(os.path.join(img, "image.bin"), "rb").read()
        text = meta["modules"][0]["segments"][0]
        n = text["size"] // 4
        w = np.frombuffer(mem, dtype="<u4", count=n, offset=text["addr"] - meta["base"]).astype(np.int64)
        pcs = text["addr"] + 4 * np.arange(n, dtype=np.int64)
        imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)
        imm = np.where(imm & (1 << 20), imm - (1 << 21), imm)
        built = set()
        adr = (w & 0x9F000000) == 0x10000000
        built.update(int(t) for t in (pcs + imm)[adr] if lo <= t < hi)
        page = (pcs & ~0xFFF) + (imm << 12)
        cand = np.nonzero(((w & 0x9F000000) == 0x90000000) & (page >= (lo & ~0xFFF)) & (page < hi))[0]
        for i in cand:
            rd = int(w[i]) & 31
            for j in range(i + 1, min(i + 16, n)):
                x = int(w[j])
                if (x & 0xFF800000) == 0x91000000 and ((x >> 5) & 31) == rd:
                    t = int(page[i]) + (((x >> 10) & 0xFFF) << (12 if x & (1 << 22) else 0))
                    if lo <= t < hi:
                        built.add(t)
                    break
        taken = built & starts
        for s in taken:
            entries.setdefault(s, "address built in code")
        print("block %#x-%#x: %d map functions, %d of them address-taken" % (lo, hi, len(starts), len(taken)))

    with open(os.path.join(a.work, "extra_entries.txt"), "w", newline="\n") as o:
        o.write("# scripts/extra_entries.py (game-derived: never in git)\n")
        for at in sorted(entries):
            o.write("%x  # %s\n" % (at, entries[at]))
    with open(os.path.join(a.work, "extra_tables.txt"), "w", newline="\n") as o:
        o.write("# scripts/extra_entries.py: <br> <case targets> (game-derived: never in git)\n")
        for at in sorted(tables):
            o.write("%x %s\n" % (at, ",".join("%x" % t for t in sorted(tables[at]))))
    print("extra_entries.txt: %d; extra_tables.txt: %d switches (%d short, %d without table%s)" % (
        len(entries), len(tables), len(short), len(notable) - len(lost),
        "; no map table for " + ",".join("%x" % x for x in lost) if lost else ""))


if __name__ == "__main__":
    main()
