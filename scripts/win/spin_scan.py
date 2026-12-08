"""Static scan for THREADS.md risk R2: guest spin loops whose load the C compiler may hoist (no game run).

    python scripts/win/spin_scan.py [--image <work>/sa/image] [--exe <exe> --map <exe>.map]
                                    [--out <work>/logs/spin_scan.txt]

Why the risk exists: lifted functions take `Ctx *__restrict noescape c` and a plain guest load is a memcpy from the
constant guest window, so in a guest loop whose body holds plain loads from an address it does not change, and no
store, atomic, call, SVC or fence, nothing tells the compiler that memory may change: it may load once before the loop.
YIELD / WFE / WFI / SEV are lifted as nothing. Safe: LDAR / LDAXR / LDXR / LDAPR / LSE / CAS (atomics), DMB / DSB /
ISB (fences), BL / BLR / SVC and MRS CNTVCT / CNTPCT (calls), any store (A64_MARK is a release store; a guest store
may alias).

Part 1 (guest image, always): every backward branch (B, B.cond, CBZ/CBNZ, TBZ/TBNZ) of at most --max-body
instructions, decoded with capstone, as one straight path (only exits leave it). Groups:
  candidate  a pure spin-wait: a fixed-address load decides an exit and no register the body reads is changed in it,
             so only another thread can end the loop. Hoisted, it becomes an endless host loop (`jmp .`).
  moving     the exit also depends on such a load, but a counter / index moves: hoisted, it still ends, but a bounded
             spin no longer sees the change (runs to its count / takes its time-out path).
  guest endless loop  no memory read and nothing changes (`b .`, or a spin the game's own compiler already hoisted).
  R3 pop pattern  LDXR p .. load through p .. STXR of that value (THREADS.md R3).
Part 2 (with --exe and --map, an lld-link /MAP): the lifted function of each candidate / moving loop (f_<guest
function>) is decoded (x86-64); per loop a verdict: the guest load's displacement appears in a host back loop that
reads memory (load kept), or not (read by hand). And every `jmp .` / `jcc .` in the exe is counted per function
against the guest's own endless loops in it: one beyond those is a hang site our compiler made.

Output: counts on stdout; the report (guest disassembly, host code: derived from the game, so it stays in the work
dir, never in git) at --out. Reads only, one thread, below-normal priority; it reads image.bin and the exe (~0.7 GB):
run it while the build slot is busy (no timed run can be going) or inside a build-slot request.
"""
import argparse, bisect, os, re, struct, sys
from collections import Counter, defaultdict

import numpy as np
import capstone
from capstone import arm64 as A64
from capstone import x86 as X86

ATOMIC = ("ldar", "ldaxr", "ldaxp", "ldxr", "ldxp", "ldlar", "stlr", "stlxr", "stlxp", "stxr", "stxp", "stllr",
          "stlur", "cas", "swp", "ldadd", "ldclr", "ldeor", "ldset", "ldsmax", "ldsmin", "ldumax", "ldumin",
          "stadd", "stclr", "steor", "stset", "stsmax", "stsmin", "stumax", "stumin")
RCPC = ("ldapr", "ldapur")
CALLS = {"bl", "blr", "blraa", "blraaz", "blrab", "blrabz", "svc", "hvc", "smc", "brk", "udf", "hlt"}
FENCES = {"dmb", "dsb", "isb"}
HINTS = {"yield", "wfe", "wfi", "sev", "sevl", "nop", "hint", "clrex"}
NO_DEST = {"cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fcmpe", "fccmp", "fccmpe", "prfm", "prfum", "b", "br",
           "ret", "cbz", "cbnz", "tbz", "tbnz", "msr"}
FLAG_SETTERS = {"cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fcmpe", "fccmp", "fccmpe", "adds", "subs", "ands",
                "bics", "adcs", "sbcs", "negs", "ngcs"}
FLAG_READERS = {"csel", "csinc", "csinv", "csneg", "cset", "csetm", "cinc", "cinv", "cneg", "ccmp", "ccmn", "adc",
                "adcs", "sbc", "sbcs", "ngc", "ngcs", "fcsel", "fccmp", "fccmpe"}


def norm(name):
    if name in ("xzr", "wzr"):
        return None
    if name in ("sp", "wsp"):
        return "sp"
    if name[0] in "wx" and name[1:].isdigit():
        return "r" + name[1:]
    if name[0] in "qdshbv" and name[1:].isdigit():
        return "v" + name[1:]
    return name


def regs_of(insn):
    """(written, read, mem operands) by operand position: capstone 5's regs_access is not reliable for AArch64
    (it reports `cmp w0, #0` as writing w0)."""
    m = insn.mnemonic
    w, r, mems = set(), set(), []
    ops = insn.operands
    mem_i = next((k for k, o in enumerate(ops) if o.type == A64.ARM64_OP_MEM), None)
    for k, o in enumerate(ops):
        if o.type == A64.ARM64_OP_REG:
            n = norm(insn.reg_name(o.reg))
            if n is None:
                continue
            if m.startswith("ld") and mem_i is not None and k < mem_i:
                w.add(n)
            elif k == 0 and m not in NO_DEST and not m.startswith("st") and not m.startswith("b."):
                w.add(n)
            else:
                r.add(n)
        elif o.type == A64.ARM64_OP_MEM:
            mems.append(o)
            for reg in (o.mem.base, o.mem.index):
                if reg:
                    n = norm(insn.reg_name(reg))
                    if n:
                        r.add(n)
                        if reg == o.mem.base and insn.writeback:
                            w.add(n)
    if m in FLAG_SETTERS:
        w.add("nzcv")
    if m in FLAG_READERS or m.startswith("b."):
        r.add("nzcv")
    return w, r, mems


def kind(insn):
    m = insn.mnemonic
    if m.startswith(ATOMIC):
        return "atomic"
    if m.startswith(RCPC):
        return "atomic"   # LDAPR / LDAPUR lift to __atomic_load_n(..., __ATOMIC_ACQUIRE) (read in the lifted C)
    if m in CALLS:
        return "call"
    if m in FENCES:
        return "fence"
    if m in HINTS:
        return "hint"
    if m == "mrs":
        # CNTVCT / CNTPCT_EL0 lift to recomp_cntpct(c), an out-of-line call (a64_rt.c): a compiler barrier
        return "call" if re.search(r"cnt[vp]ct_el0", insn.op_str) else "mrs"
    if m in ("prfm", "prfum"):
        return "prefetch"
    has_mem = any(o.type == A64.ARM64_OP_MEM for o in insn.operands)
    if m.startswith("ld"):
        return "load" if has_mem else "constload"
    if m.startswith("st") and has_mem:
        return "store"
    return "alu"


def back_branches(words, max_body):
    w = words.astype(np.int64)
    is_b = (w & 0xFC000000) == 0x14000000
    is_bc = (w & 0xFF000010) == 0x54000000
    is_cb = (w & 0x7E000000) == 0x34000000
    is_tb = (w & 0x7E000000) == 0x36000000
    off = np.ones(len(w), dtype=np.int64)
    off = np.where(is_b, ((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000, off)
    imm19 = (((w >> 5) & 0x7FFFF) ^ 0x40000) - 0x40000
    off = np.where(is_bc | is_cb, imm19, off)
    off = np.where(is_tb, (((w >> 5) & 0x3FFF) ^ 0x2000) - 0x2000, off)
    sel = (is_b | is_bc | is_cb | is_tb) & (off <= 0) & (off >= -max_body)
    idx = np.nonzero(sel)[0]
    return idx, off[idx]


def classify(md, code, start_addr):
    insns = list(md.disasm(code, start_addr))
    if len(insns) * 4 != len(code):
        return None
    # One straight path from the target to the back edge: inside it only conditional exits that leave the range
    # (a RET / B / BR or a jump back into the range means the range is not one loop body).
    lo, hi = insns[0].address, insns[-1].address
    for i in insns[:-1]:
        m = i.mnemonic
        if m in ("ret", "retaa", "retab", "br", "braa", "brab", "braaz", "brabz", "b", "eret"):
            return "not straight"
        if m in ("cbz", "cbnz", "tbz", "tbnz") or m.startswith("b."):
            t = i.operands[-1].imm
            if lo <= t <= hi:
                return "not straight"
    kinds = [kind(i) for i in insns]
    info = [regs_of(i) for i in insns]
    written = set()
    for w, _, _ in info:
        written |= w
    inv_load = False
    tainted = set()
    disps = set()
    for i, k, (w, r, mems) in zip(insns, kinds, info):
        if k == "load":
            bases = {norm(i.reg_name(o.mem.base)) for o in mems if o.mem.base}
            idxs = {norm(i.reg_name(o.mem.index)) for o in mems if o.mem.index}
            if not ((bases | idxs) & written):
                inv_load = True
                tainted |= (w - bases)
                disps.update(o.mem.disp for o in mems if o.mem.disp > 0)
    for _ in range(2):
        for i, k, (w, r, _) in zip(insns, kinds, info):
            if k != "load" and r & tainted:
                tainted |= w
    # Stationary: no register the body reads before writing it (live in) is changed by the body, except by a load
    # from a fixed address (same value every pass while nobody else writes). Every pass then does the same thing:
    # only another thread can end the loop - a pure spin-wait, which a hoisted load turns into a hang. Otherwise a
    # register moves (a counter, an index): hoisting only stops it from seeing a change, it still ends.
    seen, live_in, moved = set(), set(), set()
    for i, k, (w, r, mems) in zip(insns, kinds, info):
        live_in |= (r - seen) - {"nzcv"}
        seen |= w
        if k == "load":
            bases = {norm(i.reg_name(o.mem.base)) for o in mems if o.mem.base}
            if bases & written:
                moved |= w
        else:
            moved |= w
    stationary = not (live_in & moved)
    dep = False
    for i, (w, r, _) in zip(insns, info):
        m = i.mnemonic
        if m in ("cbz", "cbnz", "tbz", "tbnz") or m.startswith("b."):
            if r & tainted:
                dep = True
    c = Counter(kinds)
    return {"insns": insns, "kinds": c, "inv_load": inv_load, "dep": dep, "stationary": stationary, "disps": disps,
            "hints": sorted({i.mnemonic for i, k in zip(insns, kinds) if k == "hint"}),
            "mrs": sorted({i.op_str.split(",")[-1].strip() for i, k in zip(insns, kinds) if k == "mrs"})}


def aba_sites(md, raw, seg_addr, words, totals, window=16):
    """R3: exclusive pairs whose STXR can succeed after an ABA. Our STXR is a value compare-and-swap, so a pair is
    exposed when the value it writes was read THROUGH the value LDXR returned (a lock-free stack / list pop:
    LDXR head; LDR next, [head]; STXR next): another thread can pop head, free it and push it back meanwhile."""
    w = words.astype(np.int64)
    for i in np.nonzero((w & 0x3FE00000) == 0x08400000)[0].tolist():   # LDXR / LDAXR (pairs are not followed)
        totals["R3 exclusive loads"] += 1
        code = raw[4 * i:4 * min(i + window, len(words))].tobytes()
        insns = list(md.disasm(code, seg_addr + 4 * i))
        if not insns or not insns[0].operands or insns[0].operands[-1].type != A64.ARM64_OP_MEM:
            continue
        w0, _, m0 = regs_of(insns[0])
        base = norm(insns[0].reg_name(m0[0].mem.base))
        derived, via_load = set(w0), set()
        for j in insns[1:]:
            m = j.mnemonic
            wj, rj, mj = regs_of(j)
            if m.startswith(("stxr", "stlxr")):
                if mj and norm(j.reg_name(mj[0].mem.base)) == base:
                    totals["R3 exclusive pairs"] += 1
                    val = norm(j.reg_name(j.operands[1].reg)) if j.operands[1].type == A64.ARM64_OP_REG else None
                    if val in via_load:
                        yield {"insns": insns[:insns.index(j) + 1], "kinds": Counter(), "hints": [], "mrs": [],
                               "start": insns[0].address, "branch": j.address}
                break
            if m in CALLS or m in ("br", "ret", "b") or m.startswith(("ldxr", "ldaxr")):
                break
            if kind(j) == "load" and any(o.mem.base and norm(j.reg_name(o.mem.base)) in (derived | via_load)
                                         for o in mj):
                via_load |= wj
            elif rj & via_load:
                via_load |= wj
            elif rj & derived:
                derived |= wj


def scan_guest(image_dir, max_body):
    import json
    meta = json.load(open(os.path.join(image_dir, "image.json"), encoding="utf-8"))
    base = meta["base"]
    img = np.memmap(os.path.join(image_dir, "image.bin"), dtype=np.uint8, mode="r")
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    md.detail = True
    out = defaultdict(list)
    totals = Counter()
    halts = []
    for mod in meta["modules"]:
        for seg in mod["segments"]:
            if seg["name"] != ".text":
                continue
            lo = seg["addr"] - base
            raw = np.asarray(img[lo:lo + seg["size"]])
            words = raw.view("<u4")
            idx, off = back_branches(words, max_body)
            totals["back branches"] += len(idx)
            for i, o in zip(idx.tolist(), off.tolist()):
                a = seg["addr"] + 4 * (i + o)
                code = raw[4 * (i + o):4 * (i + 1)].tobytes()
                res = classify(md, code, a)
                if res is None or isinstance(res, str):
                    totals[res or "undecodable"] += 1
                    continue
                k = res["kinds"]
                safe = k["store"] or k["atomic"] or k["call"] or k["fence"]
                if not safe and not k["load"] and not k["rcpc"] and res["stationary"]:
                    # no memory read at all and nothing changes: the guest's own endless loop (`b .`, or a spin the
                    # game's compiler already hoisted); the host keeps it as it is (a `jmp .`)
                    totals["guest endless loop"] += 1
                    halts.append(seg["addr"] + 4 * i)
                    continue
                if safe or not res["inv_load"]:
                    totals["safe" if safe else "no invariant load"] += 1
                    continue
                res.update(module=mod["name"], start=a, branch=seg["addr"] + 4 * i)
                if k["rcpc"]:
                    out["rcpc"].append(res)
                elif k["mrs"]:
                    out["mrs"].append(res)
                elif res["dep"] and res["stationary"]:
                    out["candidate"].append(res)
                elif res["dep"]:
                    out["moving (counter or index)"].append(res)
                else:
                    out["load not on the exit"].append(res)
            for res in aba_sites(md, raw, seg["addr"], words, totals):
                res["module"] = mod["name"]
                out["R3 pop pattern (LDXR p .. load [p] .. STXR)"].append(res)
    names = sorted((v, k) for k, v in meta.get("exports", {}).items() if isinstance(v, int))
    nva = [v for v, _ in names]
    for g in out.values():
        for c in g:
            i = bisect.bisect_right(nva, c["start"]) - 1
            c["sym"] = ("%s+0x%x" % (names[i][1], c["start"] - nva[i])) if i >= 0 else "?"
    return out, totals, sorted(halts)


class Map:
    """lld-link /MAP: symbols by VA (publics and statics)"""

    def __init__(self, path):
        pat = re.compile(r"^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s")
        rows = []
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = pat.match(line)
                if m:
                    rows.append((int(m.group(2), 16), m.group(1)))
        rows.sort()
        self.va = [r[0] for r in rows]
        self.name = [r[1] for r in rows]
        self.by_name = {n: v for v, n in rows}

    def extent(self, name):
        v = self.by_name.get(name)
        if v is None:
            return None
        i = bisect.bisect_right(self.va, v)
        while i < len(self.va) and self.va[i] == v:
            i += 1
        return v, (self.va[i] if i < len(self.va) else v + 4096)


class Pe:
    def __init__(self, path):
        self.f = open(path, "rb")
        h = self.f.read(4096)
        pe = struct.unpack_from("<I", h, 0x3C)[0]
        nsec = struct.unpack_from("<H", h, pe + 6)[0]
        optsz = struct.unpack_from("<H", h, pe + 20)[0]
        self.base = struct.unpack_from("<Q", h, pe + 24 + 24)[0]
        self.secs, self.code = [], []
        s = pe + 24 + optsz
        for k in range(nsec):
            vs, va, rs, rp = struct.unpack_from("<IIII", h, s + 40 * k + 8)
            self.secs.append((self.base + va, vs, rp, rs))
            if struct.unpack_from("<I", h, s + 40 * k + 36)[0] & 0x20000000:   # IMAGE_SCN_MEM_EXECUTE
                self.code.append(self.secs[-1])

    def read(self, va, n):
        for sva, vs, rp, rs in self.secs:
            if sva <= va < sva + vs:
                self.f.seek(rp + (va - sva))
                return self.f.read(min(n, sva + rs - va))
        return b""


def host_loops(md, code, va, max_back=4096):
    """backward jumps (<= max_back bytes): (jump va, target va, touches memory or calls, self jump, text)"""
    insns = list(md.disasm(code, va))
    at = {i.address: k for k, i in enumerate(insns)}
    loops = []
    for k, i in enumerate(insns):
        if not (i.group(X86.X86_GRP_JUMP)) or not i.operands or i.operands[0].type != X86.X86_OP_IMM:
            continue
        t = i.operands[0].imm
        if not (i.address - max_back <= t <= i.address) or t not in at:
            continue
        body = insns[at[t]:k + 1]
        mem = any(o.type == X86.X86_OP_MEM and i2.mnemonic != "lea" for i2 in body for o in i2.operands)
        call = any(i2.group(X86.X86_GRP_CALL) or i2.mnemonic.startswith(("lock", "xchg", "mfence")) for i2 in body)
        loops.append((i.address, t, mem or call, t == i.address,
                       "; ".join("%s %s" % (b.mnemonic, b.op_str) for b in body)))
    return insns, loops


def scan_host(cands, exe, map_path):
    mp = Map(map_path)
    # guest function starts from the map's own f_<guest address> symbols, so they match the exe being read
    starts = sorted(int(n[2:], 16) for n in mp.by_name if re.fullmatch(r"f_[0-9a-f]+", n))
    pe = Pe(exe)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    cache = {}
    for c in cands:
        fn = starts[bisect.bisect_right(starts, c["start"]) - 1]
        name = "f_%x" % fn
        c["func"] = name
        if name not in cache:
            ext = mp.extent(name)
            if ext is None:
                cache[name] = None
            else:
                v0, v1 = ext
                code = pe.read(v0, v1 - v0)
                _, loops = host_loops(md, code, v0)
                cache[name] = (v0, v1, loops)
        c["host"] = cache[name]
    return mp, pe


def self_jumps(mp, pe):
    """Every `jmp .` / `jcc .` (EB FE / 7x FE) in the exe's code that decodes as an instruction of its function.
    In lifted code (f_*) one is a guest loop whose exit test the compiler proved loop-invariant: a hoisted spin."""
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    hits = []
    for sva, vs, rp, rs in pe.code:
        pe.f.seek(rp)
        b = np.frombuffer(pe.f.read(min(vs, rs)), dtype=np.uint8)
        nxt = np.r_[b[1:], 0]
        at = np.nonzero((nxt == 0xFE) & ((b == 0xEB) | ((b & 0xF0) == 0x70)))[0]
        byfunc = defaultdict(list)
        for off in at.tolist():
            va = sva + off
            k = bisect.bisect_right(mp.va, va) - 1
            if k >= 0:
                byfunc[k].append(va)
        for k, vas in byfunc.items():
            v0 = mp.va[k]
            v1 = mp.va[k + 1] if k + 1 < len(mp.va) else sva + vs
            want = set(vas)
            for (addr, size, mnem, ops) in md.disasm_lite(bytes(b[v0 - sva:v1 - sva]), v0):
                if addr in want and size == 2 and mnem.startswith("j"):
                    hits.append((mp.name[k], v0, addr, mnem))
    return hits


def fmt_guest(c):
    lines = ["  %s %08x..%08x  body %d  loads %d  hints %s%s  (nearest export below: %s)" % (
        c["module"], c["start"], c["branch"], len(c["insns"]), c["kinds"]["load"], ",".join(c["hints"]) or "-",
        ("  mrs " + ",".join(c["mrs"])) if c["mrs"] else "", c.get("sym", "?"))]
    for i in c["insns"]:
        lines.append("      %08x  %-8s %s" % (i.address, i.mnemonic, i.op_str))
    h = c.get("host", "n/a")
    if h != "n/a":
        if h is None:
            lines.append("    host: %s not in the map" % c.get("func"))
        else:
            v0, v1, loops = h
            reg = [l for l in loops if not l[2]]
            lines.append("    host: %s at %x (%d bytes): %d back loops (<= 4 KB), %d register-only, %d self jumps" % (
                c["func"], v0, v1 - v0, len(loops), len(reg), sum(1 for l in loops if l[3])))
            for l in reg[:6]:
                lines.append("      %x -> %x: %s" % (l[0], l[1], l[4]))
            lines.append("    verdict: %s" % verdict(c))
    return "\n".join(lines)


def verdict(c):
    """Per guest loop: is its fixed-address load still inside a host loop? The host loop computes the guest address
    with the same displacement (`lea rcx, [rax + 0x40]` / `[r13 + rcx + 0x40]`), so a host back loop that reads
    memory and names the displacement keeps the load. Displacement 0 cannot be matched this way. (capstone writes
    displacements below 10 in decimal: `[rax + 8]`.)"""
    h = c.get("host")
    if not h:
        return "no host function"
    if not c.get("disps"):
        return "offset 0: no verdict"
    pats = [re.compile(r"(?:\+ |, )(?:0x%x|%s)(?:\]|;|$)" % (d, d if d < 10 else "0x%x" % d)) for d in c["disps"]]
    for l in h[2]:
        if l[2] and any(p.search(l[4]) for p in pats):
            return "load kept in a host loop"
    return "LOAD NOT FOUND IN ANY HOST LOOP (read by hand)"


SELFTEST = [   # synthetic AArch64 words (no game data): (expected group or total key, words)
    ("candidate", [0xB9400020, 0xD503203F, 0x34FFFFC0]),                   # ldr w0,[x1]; yield; cbz w0,1b
    ("safe", [0x88DFFC20, 0x34FFFFE0]),                                    # ldar w0,[x1]; cbz w0,1b
    ("no invariant load", [0x38401402, 0x35FFFFE2]),                       # ldrb w2,[x0],#1; cbnz w2,1b
    ("safe", [0xB9400020, 0xB9000062, 0x34FFFFC0]),                        # a store in the body
    ("load not on the exit", [0xB9400020, 0x11000529, 0x7101913F, 0x54FFFFAB]),   # counter decides alone
    ("safe", [0xB9400020, 0xD53BE042, 0x34FFFFC0]),                        # mrs cntvct (a call)
    ("R3 pop pattern (LDXR p .. load [p] .. STXR)", [0xC85FFC08, 0xF9400109, 0xC80AFC09, 0x35FFFFAA]),
    ("safe", [0x885F7C08, 0x11000508, 0x88097C08, 0x35FFFFA9]),            # atomic add, no R3
    ("moving (counter or index)", [0x71000673, 0x54000060, 0xB9400020, 0x35FFFFA0]),   # bounded spin
    ("guest endless loop", [0x14000000]),                                  # b .
]


def selftest():
    import json, tempfile
    d = tempfile.mkdtemp(prefix="spin_scan_selftest_")
    words, NOP = [], 0xD503201F
    for _, ws in SELFTEST:
        words += [NOP, NOP] + ws
    words += [NOP] * 4
    with open(os.path.join(d, "image.bin"), "wb") as f:
        f.write(b"".join(struct.pack("<I", w) for w in words))
    with open(os.path.join(d, "image.json"), "w") as f:
        json.dump({"base": 0x1000, "modules": [{"name": "t", "segments": [
            {"name": ".text", "addr": 0x1000, "size": 4 * len(words)}]}]}, f)
    out, totals, _ = scan_guest(d, 16)
    want = Counter(g for g, _ in SELFTEST)
    got = Counter({g: len(v) for g, v in out.items()})
    got.update({k: totals[k] for k in ("safe", "no invariant load", "guest endless loop")})
    bad = {k: (n, got[k]) for k, n in want.items() if got[k] != n}
    # the R3 pop loop's own back edge is a safe loop (it has a STXR): one more "safe" than listed
    bad.pop("safe", None) if got["safe"] == want["safe"] + 1 else None
    print("spin_scan selftest: %s" % ("ok" if not bad else "FAILED %s" % bad))
    return 0 if not bad else 1


def main():
    work = os.environ.get("WORK_DIR", r"C:\dusk\afterglow-work-h6")
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(work, "sa", "image"))
    ap.add_argument("--exe")
    ap.add_argument("--map")
    ap.add_argument("--max-body", type=int, default=16)
    ap.add_argument("--out", default=os.path.join(work, "logs", "spin_scan.txt"))
    ap.add_argument("--selftest", action="store_true", help="classify synthetic loops (no game files) and exit")
    a = ap.parse_args()
    if a.selftest:
        sys.exit(selftest())
    if os.name == "nt":
        import ctypes
        ctypes.windll.kernel32.SetPriorityClass(ctypes.windll.kernel32.GetCurrentProcess(), 0x4000)  # BELOW_NORMAL
    out, totals, halts = scan_guest(a.image, a.max_body)
    groups = ["candidate", "mrs", "rcpc", "R3 pop pattern (LDXR p .. load [p] .. STXR)", "moving (counter or index)",
              "load not on the exit"]
    jumps = []
    if a.exe and a.map:
        mp, pe = scan_host(out["candidate"] + out["mrs"] + out["rcpc"] + out["moving (counter or index)"], a.exe,
                           a.map)
        jumps = self_jumps(mp, pe)
    summary = ["spin_scan: %s" % ", ".join("%s %d" % kv for kv in totals.items())]
    ours = []
    if a.exe and a.map:
        lifted = [j for j in jumps if re.fullmatch(r"f_[0-9a-f]+", j[0])]
        # A lifted function's self jumps beyond the guest's own endless loops in it need reading by hand: a hoisted
        # spin, or (all of them in the first build read) an endless loop inlined from a callee (the guest's abort) or
        # a lifted computed-branch switch whose case list holds its own label (the guest would loop there too).
        fstarts = sorted({int(j[0][2:], 16) for j in lifted} | {int(n[2:], 16) for n in mp.by_name
                                                                   if re.fullmatch(r"f_[0-9a-f]+", n)})
        per = Counter(j[0] for j in lifted)
        guest_per = Counter("f_%x" % fstarts[bisect.bisect_right(fstarts, h) - 1] for h in halts)
        ours = sorted((n, per[n] - guest_per[n]) for n in per if per[n] > guest_per[n])
        summary.append("spin_scan: self jumps in the exe: %d, in lifted functions: %d (in %d functions); not matched "
                       "to a guest endless loop of the same function (read by hand): %d in %d functions" % (
                           len(jumps), len(lifted), len(per), sum(x for _, x in ours), len(ours)))
    summary.append("spin_scan: %s" % ", ".join("%s %d" % (g, len(out[g])) for g in groups))
    with_hint = sum(1 for c in out["candidate"] if set(c["hints"]) & {"yield", "wfe", "wfi"})
    summary.append("spin_scan: candidates with YIELD/WFE/WFI in the body: %d; by module: %s" % (
        with_hint, ", ".join("%s %d" % kv for kv in Counter(c["module"] for c in out["candidate"]).items())))
    if a.exe and a.map:
        conf = [c for c in out["candidate"] if c.get("host") and any(not l[2] for l in c["host"][2])]
        selfj = [c for c in out["candidate"] if c.get("host") and any(l[3] for l in c["host"][2])]
        miss = sum(1 for c in out["candidate"] if c.get("host") is None)
        summary.append("spin_scan: candidates whose lifted function has a register-only back loop: %d (a self jump: "
                       "%d); function not in the map: %d" % (len(conf), len(selfj), miss))
        for g in ("candidate", "moving (counter or index)"):
            summary.append("spin_scan: %s verdicts: %s" % (g, ", ".join(
                "%s %d" % kv for kv in Counter(verdict(c) for c in out[g]).most_common())))
        mov = out["moving (counter or index)"]
        regm = [c for c in mov if c.get("host") and any(not l[2] and not l[3] for l in c["host"][2])]
        summary.append("spin_scan: moving loops whose lifted function has a register-only back loop (not a self jump): "
                       "%d of %d (a hoisted load there makes a bounded spin miss the change and run to its count)" % (
                           len(regm), len(mov)))
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    with open(a.out, "w", encoding="utf-8") as f:
        f.write("\n".join(summary) + "\n")
        for g in groups:
            f.write("\n== %s (%d)\n" % (g, len(out[g])))
            for c in sorted(out[g], key=lambda c: c["start"]):
                f.write(fmt_guest(c) + "\n")
        if a.exe and a.map:
            known = {c.get("func") for c in out["candidate"] + out["mrs"] + out["rcpc"]}
            f.write("\n== moving loops whose lifted function has a register-only back loop\n")
            for c in sorted(regm, key=lambda c: c["start"]):
                f.write(fmt_guest(c) + "\n")
            f.write("\n== self jumps in the exe (%d): function, its start, the jump%s\n" % (
                len(jumps), "; * = a guest candidate above is in it"))
            f.write("  functions with more self jumps than guest endless loops: %s\n" % (
                ", ".join("%s +%d" % o for o in ours) or "none"))
            for name, v0, addr, mnem in jumps:
                f.write("  %s%s at %x: %s at %x (+0x%x)\n" % ("* " if name in known else "  ", name, v0, mnem, addr,
                                                             addr - v0))
    print("\n".join(summary))
    print("spin_scan: report %s" % a.out)


if __name__ == "__main__":
    main()
