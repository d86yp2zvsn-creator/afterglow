"""(afterglow) Lift-time knobs for faster lifted C. All off by default but AG_LIFT_SDIVSAFE (a crash fix, on); with
none set and AG_LIFT_SDIVSAFE=0 the lift is byte for byte as before.

AG_LIFT_REGLOCALS=<k>   a function's k most used guest registers (and SP) as C locals (1 / on = 6, all = 31), on a64-kit's
                        A64_LOCAL_REGS machinery with a safe sync: every changed register is written back before each call,
                        return and exit (a64-kit kept x9-x15 out at calls and returns: V8's CEntry takes argv in x11, OpenSSL's
                        asm helpers pass values in x14-x17), and only in functions that start at an .eh_frame entry
                        (compiler-made: V8 builtins and hand-written asm have none and keep the context). After a call
                        x0-x18 and x30 are read again, all registers after a call of a function that is not compiler-made
                        or that calls setjmp. Checked on synthetic code only (tests/test_reglocals_diff.py); the builds
                        leave it off. The functions build.py splices into mid-body (SPLICED) keep the context.
AG_LIFT_REGLOCALS_BLR=all  (with AG_LIFT_REGLOCALS) after an indirect call (BLR) all registers are read again: its
                        target may be hand-written code that changes x19-x29 or SP. Without it, x0-x18 and x30.
AG_LIFT_FLAGLOCALS=1    N, Z, C and V as locals of every function (a64-kit's A64_LOCAL_FLAGS): stored to the context only
                        at tail calls, indirect jumps, SVCs and traps.
AG_LIFT_DEADFLAGS=1     the dead-flag pass (on by default) also looks through tail calls: a tail call reads only the flags
                        its target can read before writing them (a fixed point over all functions), not all four. With
                        AG_LIFT_FLAGLOCALS a tail call writes back only those flags.
AG_LIFT_DISPATCH=hash   on a miss of its cache, a64_lookup finds a function in a read-only hash table built at lift time
                        (a64_table.c) instead of a binary search over every function.
AG_LIFT_HLEDIRECT=1     a call or tail call of a main PLT stub whose chain ends at an HLE of the standalone set calls
                        the HLE itself: x16 / x17 as the stub sets them, x30 as before, the trace path (the stub) kept.
                        A call of f_<addr> of such an HLE calls the HLE too. Stubs and HLEs with address hooks keep the
                        stub. The GOT words are the lift's (lift.py _relocate), and the stub never reads its GOT word.
AG_LIFT_CALLABI=sum     (with AG_LIFT_REGLOCALS) per function the registers it and all it calls by BL may touch and
                        write (a fixed point; unknown for anything with a tail call, indirect call or jump, SVC, trap,
                        hook, PLT stub, setjmp, V8 site, address hook or not compiler-made code). A call of a function
                        with a summary writes back only the changed registers it may touch, reads again only the ones it
                        may write; the rest stay changed in their locals. AG_LIFT_CALLABI=regs (step 2) is not built.
                        REFUSED unless AG_LIFT_CALLABI_UNSAFE=1 (tests): build.py's ENTRY_HOOKs are not in the summaries.
AG_LIFT_MARK_KEEP=<file>  only the functions listed (hex addresses or f_<addr>, one a line, # comments) keep the write
                        marks of their stores (rt/a64.h A64_MARK); every other function stores through the _nm forms
                        (lifter/rtgen.py), which mark nothing, or a second table in build.py's AFTERGLOW_MARKS=audit
                        build. The list comes from a counting build (scripts/marks_keep.py). A writer of GPU-visible
                        memory missing from the list is a stale buffer or texture with no error: run the audit build.
AG_LIFT_ADDRFOLD=1      a guest access at a base register plus an immediate (under 16 MB) masks the base and adds the
                        immediate after it (recomp_<op>_o, A64_PTR_O): x86 folds the immediate into the access and one
                        mask serves all of a base's offsets. The same byte for every address in the guest window; the
                        dirty mark is of base + immediate as before. Register offsets are left alone.
AG_LIFT_SDIVSAFE=0      ON BY DEFAULT, 0 turns it off. SDIV gives A64's INT_MIN for INT_MIN / -1 (lifter/insn.py): suyu's
                        C divides there, and x86's idiv traps (0xC0000095, an unhandled crash). Divide by 0 stays 0.
AG_LIFT_BITOPS=1        RBIT, REV16, REV32, REV and CLZ as host intrinsics instead of suyu's bit/byte loops, CLS as a
                        helper (a64_lift.py BITOPS_HEADER in a64_fpx.h), and an RBIT followed by CLZ on the same register
                        as one CTZ (the bitmap scan's find-first-set).
AG_LIFT_FPX_SLOW=1      the exact per-lane fallback behind each a64_vfpx_* guard (FMIN/FMAX, FADDP, FMUL/FMLA by
                        element) out of line: one noinline, cold helper per shape in a64_fpx.h, run on a guard miss.
AG_LIFT_VINT=1          NEON integer ADD/SUB/MUL (.8B/.16B/.4H/.8H/.2S/.4S/.2D) as one exact SSE2 op a vector
                        (a64_lift.py VINTX_HEADER in a64_fpx.h): wrapping arithmetic, no fallback.
AG_LIFT_VFMA=1          same-register FMLA/FMLS (.2S/.4S) as one SSE fused multiply-add with the scalar helper's
                        per-lane keep test; a lane that needs the exact body runs the scalar loop out of line.
AG_LIFT_VFDIV=1         FDIV (.2S/.4S) as one SSE divide with the scalar helper's per-lane keep test; a lane that
                        needs the exact body runs the scalar loop out of line.
AG_LIFT_VSIMD2=1        TBL/TBX, EXT, ZIP/UZP/TRN, integer vector compares, BIT/BIF/BSL and 32-bit SCVTF/UCVTF/FCVTZS
                        as SSSE3/SSE4 helpers in a64_fpx.h (default off; A64_NO_VSIMD2 turns it off at lift time).
AG_LIFT_VSIMD3=1        integer ABS/NEG/SMAX/SMIN/UMAX/UMIN as SSE helpers in a64_fpx.h (default off;
                        A64_NO_VSIMD3 turns it off at lift time). Bitwise/FABS and the other W24 families are audited
                        in a64_lift.py but stay scalar until their real-function diffs are zero.
AG_LIFT_VMOVE=1         NEON data moves write the register once (lifter/vmove.py): LDR/LDP/STR/STP Q and LD1/ST1 as one
                        unaligned 16-byte move (two 8-byte halves before), EXT/DUP/INS/ZIP/UZP/TRN/REV/TBL/bitwise as one
                        shuffle or op (byte arrays before), FMUL .2S as one SSE multiply, and no zero-then-narrow-write of a
                        result. The halves cost a failed store forward at the next 16-byte use. x86-64 hosts only.
AG_LIFT_MARKCOALESCE=1  (lifter/mark_coalesce.py) coalesces multiple marked offset stores through the same base register
                        within a straight-line basic block into unmarked _sp_o stores plus one A64_MARK covering the
                        combined span (up to 4096 bytes, preserving exact a64_dirty and a64_dirty_sum coverage).
AG_LIFT_FASTFP=1        (lifter/fastfp.py) eligible vector/FP-heavy functions run with all live GPRs and vector registers
                        in a local Ctx copy (promoted to host GPR/XMM registers) and lower soft-float helpers and scalarized
                        NEON idioms to single SSE/FMA instructions under host FTZ/DAZ. Generated NaN sign is Arm-exact, but
                        FPSR exception flags and two-NaN payload priority are not kept; non-default FPCR rounding modes and
                        non-FMA hosts fall back to the exact lifted body. Integer N sets min FP ops.
(The main PLT stubs' trace guard is a64_lift.py's own, always on: dusk-win-h6 7906190.)

The ABI assumptions the default lift already makes stay: NZCV is not passed across calls and returns (the dead-flag
pass drops flag stores before them), x19-x29 and SP come back from a call of compiler-made code as they were.
"""
import collections
import os
import re

import a64_lift
import a64emit
import fastfp
import mark_coalesce
import vmove

DEFAULT_K = 6
ABI_RELOAD = 0x4007FFFF   # x0-x18 and x30: what a call may change
ALL_REGS = 0xFFFFFFFF
# scripts/build.py splices host calls into these bodies (TEXPOOL_FUNC, A62_FIX5_SITES): its needles are spelled c->x[n]
# and the host code reads the context there, so they keep it (tests/test_reglocals_diff.py compares the two lists)
SPLICED = (0x81c11d30, 0x84452280, 0x84568500)
FLAG_ORDER = "nzcv"

# a register write the way the lifted text spells one (stricter than a64-kit's REG_WRITE: also ++ / --)
REG_WRITE = re.compile(r"&c->x\[(\d+)\]|c->x\[(\d+)\]\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|(?:\+\+|--)\s*c->x\[(\d+)\]"
                       r"|c->x\[(\d+)\]\s*(?:\+\+|--)")
OPAQUE_REGS = re.compile(r"c->x(?!\[\d+\])|\bx\d+_\b")   # the context's registers not by number, or a name of ours taken
OPAQUE_FLAGS = re.compile(r"\bf[nzcv]_\b|&c->[nzcv]\b|a64_set_nzcv\(|a64_fcmp(?:32|64|_set)\(")   # (helpers set c->n..v)


def reglocals():
    v = os.environ.get("AG_LIFT_REGLOCALS", "").strip().lower()
    if v in ("", "0", "off", "no"):
        return 0
    if v in ("1", "on", "yes"):
        return DEFAULT_K
    if v == "all":
        return 31
    return int(v) if v.isdigit() else 0


def blr_all():
    v = os.environ.get("AG_LIFT_REGLOCALS_BLR", "").strip().lower()
    if v not in ("", "0", "off", "all"):
        raise SystemExit("AG_LIFT_REGLOCALS_BLR=%s: only 'all' is known" % v)
    return v == "all"


_keep = None      # (AG_LIFT_MARK_KEEP, set by install) the functions that keep their write marks
MARKED_STORE = re.compile(r"\b(recomp_(?:store8|store16|store32|store64|stp32|stp64)(?:_o)?|a64_stlr(?:8|16|32|64))\(")
FUNC_ADDR = re.compile(r"\bvoid f_([0-9a-f]{8})\w*\(")


def mark_keep_list(path):
    """the addresses in a keep-list file"""
    keep = set()
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            for w in line.split("#")[0].split():
                m = re.fullmatch(r"(?:f_|0x)?([0-9a-fA-F]{8})", w)
                if not m:
                    raise SystemExit("AG_LIFT_MARK_KEEP: %s:%d: %r is not a function address" % (path, n, w))
                keep.add(int(m.group(1), 16))
    return keep


def unmark(text):
    """a function off the keep-list: its marked stores as the _nm forms (a text without a function head is left alone)"""
    m = FUNC_ADDR.search(text[:text.find(") {\n") + 1])
    if m is None:
        stats["mark_unknown_texts"] += 1
        return text
    if int(m.group(1), 16) in _keep:
        stats["mark_kept_functions"] += 1
        return text
    text, a = MARKED_STORE.subn(r"\1_nm(", text)
    text, b = re.subn(r"\bA64_MARK\(", "A64_MARK_NM(", text)
    stats["mark_nm_functions"] += 1
    stats["mark_nm_sites"] += a + b
    if a + b:   # (the audit build's A64_MARK_NM names the function by this)
        head, rest = _split_head(text)
        text = head + "\n    enum { a64_fn_ = 0x%sU };\n" % m.group(1) + rest
    return text


def _on(name):
    return os.environ.get(name, "").strip().lower() not in ("", "0", "off", "false", "no")


def flaglocals():
    return _on("AG_LIFT_FLAGLOCALS")


def deadflags():
    return _on("AG_LIFT_DEADFLAGS")


def dispatch():
    return os.environ.get("AG_LIFT_DISPATCH", "").strip().lower()


def hledirect():
    return _on("AG_LIFT_HLEDIRECT")


def callabi():
    v = os.environ.get("AG_LIFT_CALLABI", "").strip().lower()
    return "" if v in ("", "0", "off", "no") else v


def addrfold():
    return _on("AG_LIFT_ADDRFOLD")


def sdivsafe():
    return os.environ.get("AG_LIFT_SDIVSAFE", "1").strip().lower() not in ("0", "off", "no")


def _hot_fpx_count():
    """(A64_HOT_FUNCS: the listed functions call the scalar FP helpers' inline copy; 0 when unset)"""
    p = os.environ.get("A64_HOT_FUNCS")
    if not p:
        return 0
    try:
        with open(p, encoding="utf-8", errors="replace") as f:
            return sum(1 for line in f if line.strip() and line.split()[0].startswith("f_"))
    except OSError:
        return 0


def summary():
    s = "regs %d, flag locals %s, tail-call dead flags %s, dispatch %s" % (
        reglocals(), "on" if flaglocals() else "off", "on" if deadflags() else "off", dispatch() or "default")
    # (only when set: a lift without them writes the same lift_knobs.txt as before)
    n = _hot_fpx_count()
    return s + (", all registers read again after BLR" if blr_all() else "") + \
        (", marks kept in %d listed functions" % len(_keep) if _keep is not None else "") + \
        (", HLE direct on" if hledirect() else "") + (", call ABI %s" % callabi() if callabi() else "") + \
        (", address fold on" if addrfold() else "") + (", sdiv safe on" if sdivsafe() else "") + \
        (", hot fpx %d" % n if n else "") + (", bitops on" if _on("AG_LIFT_BITOPS") else "") + \
        (", fpx slow on" if _on("AG_LIFT_FPX_SLOW") else "") + \
        (", ordered loads on" if _on("AG_LIFT_ORDERED_LOADS") else "") + \
        (", vint on" if _on("AG_LIFT_VINT") else "") + (", vfma on" if _on("AG_LIFT_VFMA") else "") + \
        (", vdiv on" if _on("AG_LIFT_VFDIV") else "") + (", vsimd2 on" if _on("AG_LIFT_VSIMD2") else "") + \
        (", vsimd3 on" if _on("AG_LIFT_VSIMD3") else "") + (", vmove on" if vmove.on() else "") + \
        (", mark coalesce on" if mark_coalesce.on() else "") + \
        (", fastfp %d" % fastfp.threshold() if fastfp.threshold() else "")


_reg_writes = {}


def reg_writes(text):
    m = _reg_writes.get(text)
    if m is None:
        m = 0
        for g in REG_WRITE.findall(text):
            m |= 1 << int(next(x for x in g if x))
        _reg_writes[text] = m
    return m


# per function, set before a64-kit's emit runs: call indexes needing every register read again, and per index of a
# tail exit the flags its targets can read (none listed: all four)
_full_reload = set()
_tail_flags = {}
_narrow = {}      # (AG_LIFT_CALLABI) call index -> (may touch, may write) of its callee
_hle = {}         # (AG_LIFT_HLEDIRECT) the lifter's hle_map(), and the HLE names the function now calls
_hle_used = set()
_fold_on = False    # (AG_LIFT_ADDRFOLD, set by install)
_vmove_on = False   # (AG_LIFT_VMOVE, set by install)
_mcoal_on = False   # (AG_LIFT_MARKCOALESCE, set by install)
_fastfp_min = 0     # (AG_LIFT_FASTFP, set by install)
_ffp_ok = False     # (AG_LIFT_FASTFP, per-function compiler-made gate set in emit_function)
stats = collections.Counter()


def _flag_text(fmt, mask):
    return "".join(fmt % (f, f) for f in FLAG_ORDER if a64_lift.FLAG_BIT[f] & mask)


def _split_head(text):
    """(the text up to and with the line that opens the function's body, the rest)"""
    k = text.index(") {\n") + 3
    return text[:k], text[k + 1:]


def localize_regs(text, local, dirty):
    """a64-kit's localize_regs with the safe sync (module docstring)"""
    flags = a64_lift.local_flags() and a64_lift.FLAG_REF.search(text) is not None
    if flags and OPAQUE_FLAGS.search(text):
        flags = False
        stats["flag_locals_refused"] += 1
    if local and OPAQUE_REGS.search(text):
        local = False
        stats["reg_locals_refused"] += 1
    if _hle:
        text = hle_direct(text, _hle)
    if _fold_on:
        text = addr_fold(text)
    if _keep is not None:
        text = unmark(text)
    if _vmove_on:
        text = vmove.q_moves(text)
    if _mcoal_on:
        m_fn = FUNC_ADDR.search(text[:text.find(") {\n") + 1])
        if m_fn is None or int(m_fn.group(1), 16) not in SPLICED:
            text = mark_coalesce.coalesce(text, stats)
    raw_for_ffp = text if (_fastfp_min and _ffp_ok) else None
    if flags:
        text = a64_lift.FLAG_REF.sub(r"f\1_", text)
        stats["flag_locals"] += 1
    fdecl = "\n    uint8_t fn_ = c->n, fz_ = c->z, fc_ = c->c, fv_ = c->v;" if flags else ""

    def fstore(mask=15):
        return _flag_text("c->%s = f%s_; ", mask) if flags else ""

    def fload():
        return _flag_text("f%s_ = c->%s; ", 15) if flags else ""

    def tail_flags(i):
        return fstore(_tail_flags.get(i, 15))

    if not local:
        text = a64_lift.SYNC_MARK.sub(lambda m: fstore() if m.group(1) == "A" else tail_flags(int(m.group(2)))
                                      if m.group(1) == "T" else fload() if m.group(1) == "L" else "", text)
        head, rest = _split_head(text)
        out = head + fdecl + "\n" + rest
        return fastfp.rewrite(raw_for_ffp, out, _fastfp_min, stats)[0] if raw_for_ffp is not None else out
    uses = collections.Counter(int(n) for n in a64_lift.REG_REF.findall(text))
    top = sorted((n for n in uses if n != 31), key=lambda n: (-uses[n], n))[:a64_lift.local_regs()]
    regs = sorted(top + ([31] if 31 in uses else []))
    chosen = set(regs)
    text = a64_lift.REG_REF.sub(lambda m: "x%s_" % m.group(1) if int(m.group(1)) in chosen else m.group(0), text)
    stats["reg_locals"] += 1

    def store(mask):
        return "".join("c->x[%d] = x%d_; " % (n, n) for n in regs if mask >> n & 1)

    def load(mask):
        return "".join("x%d_ = c->x[%d]; " % (n, n) for n in regs if mask >> n & 1)

    def count(mask):
        return sum(1 for n in regs if mask >> n & 1)

    def expand(m):
        kind, i = m.group(1), int(m.group(2))
        before, after = dirty[0][i], dirty[1][i]
        if kind == "C":   # a call: x30 was set just before it
            if i in _narrow:   # (AG_LIFT_CALLABI: what the callee may touch; dirty_regs keeps the rest dirty)
                keep = (before | 1 << 30) & (_narrow[i][0] | 1 << 30)
                stats["callabi_sites"] += 1
                stats["callabi_stores_left_out"] += count(before | 1 << 30) - count(keep)
                return store(keep)
            return store(before | 1 << 30)
        if kind == "R":
            return store(before)
        if kind == "A":
            return store(before) + fstore()
        if kind == "T":
            return store(after) + tail_flags(i)
        if kind == "B":
            if i in _narrow:   # (what the callee may write)
                stats["callabi_loads_left_out"] += count(ABI_RELOAD) - count(ABI_RELOAD & _narrow[i][1])
                return load(ABI_RELOAD & _narrow[i][1])
            return load(ALL_REGS if i in _full_reload else ABI_RELOAD)
        return load(ALL_REGS) + fload()
    text = a64_lift.SYNC_MARK.sub(expand, text)
    head, rest = _split_head(text)
    decl = ("\n    uint64_t " + ", ".join("x%d_ = c->x[%d]" % (n, n) for n in regs) + ";") if regs else ""
    out = head + decl + fdecl + "\n" + rest
    return fastfp.rewrite(raw_for_ffp, out, _fastfp_min, stats)[0] if raw_for_ffp is not None else out


# ---- flag liveness through tail calls (AG_LIFT_DEADFLAGS) ----------------------------------------------------------
def _liveness(L, e, body, pcs, texts, entry_live):
    """a64-kit's dead_flags analysis, but control leaving to an entry reads what entry_live says that function reads
    (15 when unknown). Returns (live_in, succ, exits, kills, at, tails, called): tails[i] = the flags read where
    instruction i leaves (None: it does not), called = the functions it leaves to"""
    def inner(t):
        return t if t in body and (t not in L.entries or t == e) else None

    def leave(t, called):
        if t in L.entries:
            f = L.callee(t)
            called.add(f)
            return entry_live.get(f, 15) if f in L.funcs and f not in L.hooks else 15
        return 15   # (a trap)
    n = len(pcs)
    at = {pc: i for i, pc in enumerate(pcs)}
    reads, kills, succ, exits = [0] * n, [0] * n, [()] * n, [0] * n
    tails = [None] * n
    called = set()
    for i, pc in enumerate(pcs):
        k, w = body[pc]
        kind = k[0]
        targets, falls = [], True
        if kind == "op":
            text, fl = texts[(w, pc) if a64_lift.pc_relative(w) else w]
            if fl & a64emit.UNHANDLED:
                reads[i], falls = 15, False
            else:
                reads[i], kills[i] = a64_lift.flag_masks(text)
        elif kind == "b":
            targets, falls = [k[1]], False
        elif kind == "bcond":
            reads[i], targets = a64_lift.COND_READS[k[2]], [k[1]]
        elif kind in ("cbz", "tbz"):
            targets = [k[1]]
        elif kind in ("bl", "blr"):
            if kind == "bl" and L.callee(k[1]) not in L.entries:
                reads[i], falls = 15, False
            else:
                kills[i] = 15
        elif kind == "ret":
            falls = False
        elif kind == "br":
            targets, falls = list(L.jt.get(pc) or ()), False
            exits[i] = 15   # (the switch's default: an indirect jump)
        elif kind in ("svc", "trap"):
            reads[i] = 15
            falls = kind == "svc"
        if falls:
            targets.append(pc + 4)
        s = []
        for t in targets:
            t2 = inner(t)
            if t2 is None:
                m = leave(t, called)
                exits[i] |= m
                tails[i] = (tails[i] or 0) | m
            else:
                s.append(at[t2])
        succ[i] = tuple(s)
    live_in = [0] * n
    changed = True
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            out = exits[i]
            for j in succ[i]:
                out |= live_in[j]
            v = reads[i] | (out & ~kills[i])
            if v != live_in[i]:
                live_in[i] = v
                changed = True
    return live_in, succ, exits, kills, at, tails, called


def entry_summaries(L, texts):
    """entry -> the flags a function can read before writing them (least fixed point through tail calls)"""
    live = dict.fromkeys(L.funcs, 0)
    callers = collections.defaultdict(set)

    def compute(e):
        if e in L.plt:
            f = L.plt_final(e)   # (not callee(): it keeps main's own stubs, whose summary was then their own, 0)
            callers[f].add(e)
            return live.get(f, 15) if f in L.funcs and f not in L.hooks else 15
        body, _ = L.funcs[e]
        pcs = sorted(body)
        live_in, _, _, _, at, _, called = _liveness(L, e, body, pcs, texts, live)
        for f in called:
            callers[f].add(e)
        return live_in[at[e]] if e in at else 15
    work = collections.deque(sorted(L.funcs))
    queued = set(work)
    evals = 0
    while work:
        e = work.popleft()
        queued.discard(e)
        v = compute(e)
        evals += 1
        if v != live[e]:
            live[e] = v
            for c in callers[e]:
                if c not in queued:
                    queued.add(c)
                    work.append(c)
    stats["flag_summary_evals"] = evals
    stats["flag_summary_zero"] = sum(1 for v in live.values() if v == 0)
    return live


def dead_flags(self, body, pcs, texts):
    """a64-kit's Lifter.dead_flags with the tail-call summaries; also notes each tail exit's flags (_tail_flags)"""
    live_in, succ, exits, kills, at, tails, _ = _liveness(self, self.cur, body, pcs, texts, self._ag_flag_live)
    _tail_flags.clear()
    dead = {}
    for i, pc in enumerate(pcs):
        if tails[i] is not None:
            _tail_flags[i] = tails[i]
        if kills[i] and body[pc][0][0] == "op":
            out = exits[i]
            for j in succ[i]:
                out |= live_in[j]
            if kills[i] & ~out:
                dead[pc] = kills[i] & ~out
    return dead


# ---- direct HLE calls (AG_LIFT_HLEDIRECT) ---------------------------------------------------------------------------
MAIN_PLT = (0x84927690, 0x8492ad80)   # (a64_lift.py Lifter.callee: main's own stubs, kept for hos_trace_plt)
X16_X17 = "A64_PLT_X16_X17"   # (a macro, so that the register locals leave these two writes in the context)
X16_X17_C = """
/* (afterglow lifter/codegen.py AG_LIFT_HLEDIRECT) a direct HLE call sets x16 / x17 as the main PLT stub it replaces */
#define A64_PLT_X16_X17(c, s, t) ((c)->x[16] = (s), (c)->x[17] = (t))"""
CALL_F = re.compile(r"(?<![\w>.])f_([0-9a-f]{8})\(c\);")
TAIL_F = re.compile(r"\bTAILCALL\(f_([0-9a-f]{8})\);")


def hle_map(L):
    """address -> (GOT slot, the stub's target, HLE name) for each main PLT stub whose chain ends at an HLE of the
    standalone set, (None, None, name) for f_<addr> of such an HLE; stubs and HLEs with address hooks are left out"""
    wrap = getattr(L, "_ag_wrap", None) or {}
    standalone = getattr(L.img, "hooks", None) or {}
    out = {}
    for a, name in L.hooks.items():
        if standalone.get(a) == name and a not in wrap:
            out[a] = (None, None, name)
    for e, (t, slot) in L.plt.items():
        if MAIN_PLT[0] <= e <= MAIN_PLT[1] and e not in L.hooks and e not in wrap:
            f = L.callee(t)
            if f in out:
                out[e] = (slot, t, out[f][2])
    return out


def hle_direct(text, hle):
    """a function's C with its calls and tail calls of the stubs and HLE wrappers in hle (hle_map) made direct"""
    def call(m, tail):
        a = int(m.group(1), 16)
        got = hle.get(a)
        if got is None:
            return m.group(0)
        slot, t, name = got
        _hle_used.add(name)
        stats["hle_%s_%s" % ("wrapper" if slot is None else "direct", "tails" if tail else "calls")] += 1
        if slot is None:
            return "TAILCALL(%s);" % name if tail else "%s(c);" % name
        pre = "%s(c, 0x%xULL, 0x%xULL); if (__builtin_expect(hos_plt_trace_on, 0)) " % (X16_X17, slot, t)
        if tail:
            return "{ %sTAILCALL(f_%08x); TAILCALL(%s); }" % (pre, a, name)
        return "{ %sf_%08x(c); else %s(c); }" % (pre, a, name)
    text = TAIL_F.sub(lambda m: call(m, True), text)
    return CALL_F.sub(lambda m: call(m, False), text)


# ---- address fold (AG_LIFT_ADDRFOLD) --------------------------------------------------------------------------------
# a guest access at a base register plus an immediate, as suyu's translator and frame_stores spell it
ADDR_FOLD = re.compile(r"recomp_(load(?:8|16|32|64)|store(?:8|16|32|64)(?:_sp)?|ldp(?:32|64)|stp(?:32|64)(?:_sp)?)\(c,"
                       r"(?:\((c->x\[\d+\]|_b)\s*\+\s*(\d+(?:ULL)?|_o)\)|(c->x\[\d+\]|_b) \+ (\d+(?:ULL)?|_o))(?=[,)])")
FOLD_MAX = 1 << 24   # (immediates up to 16 MB; knob_diff's address floor, KD_ADDR_FLOOR, is the same 16 MB)
FOLD_C = r"""
/* (afterglow lifter/codegen.py AG_LIFT_ADDRFOLD) an access at a base register plus an immediate: the TBI mask on the
   base and the immediate added after it, so x86 folds it into the access and one mask serves all of a base's offsets.
   The same byte as A64_PTR(b + o) unless b + o carries into or borrows from the tag byte: never in the guest window.
   The dirty mark is of b + o, as before. */
#if A64_ADDR64
#define A64_PTR_O(b, o) (A64_PTR(b) + (int64_t)(o))
#else
#define A64_PTR_O(b, o) A64_PTR((uint64_t)(b) + (uint64_t)(int64_t)(o))
#endif
#define A64_AT_O(b, o) ((uint64_t)(b) + (uint64_t)(int64_t)(o))
A64_INLINE uint64_t recomp_load8_o(GuestContext *c, uint64_t b, int64_t o) { (void)c; return *(const uint8_t *)A64_PTR_O(b, o); }
A64_INLINE uint64_t recomp_load16_o(GuestContext *c, uint64_t b, int64_t o) { uint16_t v; (void)c; memcpy(&v, A64_PTR_O(b, o), 2); return v; }
A64_INLINE uint64_t recomp_load32_o(GuestContext *c, uint64_t b, int64_t o) { uint32_t v; (void)c; memcpy(&v, A64_PTR_O(b, o), 4); return v; }
A64_INLINE uint64_t recomp_load64_o(GuestContext *c, uint64_t b, int64_t o) { uint64_t v; (void)c; memcpy(&v, A64_PTR_O(b, o), 8); return v; }
A64_INLINE void recomp_store8_sp_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { (void)c; *(uint8_t *)A64_PTR_O(b, o) = (uint8_t)v; }
A64_INLINE void recomp_store16_sp_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { uint16_t t = (uint16_t)v; (void)c; memcpy(A64_PTR_O(b, o), &t, 2); }
A64_INLINE void recomp_store32_sp_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { uint32_t t = (uint32_t)v; (void)c; memcpy(A64_PTR_O(b, o), &t, 4); }
A64_INLINE void recomp_store64_sp_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { (void)c; memcpy(A64_PTR_O(b, o), &v, 8); }
A64_INLINE void recomp_store8_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { recomp_store8_sp_o(c, b, o, v); A64_MARK(A64_AT_O(b, o), 1); }
A64_INLINE void recomp_store16_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { recomp_store16_sp_o(c, b, o, v); A64_MARK(A64_AT_O(b, o), 2); }
A64_INLINE void recomp_store32_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { recomp_store32_sp_o(c, b, o, v); A64_MARK(A64_AT_O(b, o), 4); }
A64_INLINE void recomp_store64_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v) { recomp_store64_sp_o(c, b, o, v); A64_MARK(A64_AT_O(b, o), 8); }
A64_INLINE void recomp_ldp32_o(GuestContext *c, uint64_t b, int64_t o, uint64_t *lo, uint64_t *hi) { *lo = recomp_load32_o(c, b, o); *hi = recomp_load32_o(c, b, o + 4); }
A64_INLINE void recomp_ldp64_o(GuestContext *c, uint64_t b, int64_t o, uint64_t *lo, uint64_t *hi) { *lo = recomp_load64_o(c, b, o); *hi = recomp_load64_o(c, b, o + 8); }
A64_INLINE void recomp_stp32_sp_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v0, uint64_t v1) { recomp_store32_sp_o(c, b, o, v0); recomp_store32_sp_o(c, b, o + 4, v1); }
A64_INLINE void recomp_stp64_sp_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v0, uint64_t v1) { recomp_store64_sp_o(c, b, o, v0); recomp_store64_sp_o(c, b, o + 8, v1); }
A64_INLINE void recomp_stp32_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v0, uint64_t v1) { recomp_stp32_sp_o(c, b, o, v0, v1); A64_MARK(A64_AT_O(b, o), 8); }
A64_INLINE void recomp_stp64_o(GuestContext *c, uint64_t b, int64_t o, uint64_t v0, uint64_t v1) { recomp_stp64_sp_o(c, b, o, v0, v1); A64_MARK(A64_AT_O(b, o), 16); }
"""


def _fold(m):
    base, off = (m.group(2), m.group(3)) if m.group(2) else (m.group(4), m.group(5))
    if off != "_o":
        v = int(off[:-3] if off.endswith("ULL") else off)
        v = v - (1 << 64) if v >= 1 << 63 else v
        if not -FOLD_MAX < v < FOLD_MAX:
            return m.group(0)
        off = str(v)
    stats["addr_fold"] += 1
    return "recomp_%s_o(c,%s,%s" % (m.group(1), base, off)


def addr_fold(text):
    """a function's C with its base + immediate guest accesses made recomp_<op>_o(c, base, immediate, ...)"""
    return ADDR_FOLD.sub(_fold, text)


# ---- call summaries (AG_LIFT_CALLABI=sum) ---------------------------------------------------------------------------
# helpers of the runtime that read or write the context's registers (a64.h's others do not)
REG_HELPERS = re.compile(r"\b(?:a64_icall\w*|a64_ijump\w*|A64_ICALL|A64_IJUMP|a64_svc|recomp_svc|a64_trap|recomp_unhandled|"
                         r"recomp_sj_\w+|recomp_v8_\w+|hos_trace_plt|a64_poll|A64_POLL|a64_call\w*)\b")
CONTROL = re.compile(r"\bgoto\b|\breturn\b|\bTAILCALL\b")
_text_regs = {}


def text_regs(text):
    """(registers an instruction's C may touch, may write), or None: it reaches the registers some other way"""
    if text not in _text_regs:
        if OPAQUE_REGS.search(text) or REG_HELPERS.search(text) or CONTROL.search(text):
            _text_regs[text] = None
        else:
            touch = 0
            for n in a64_lift.REG_REF.findall(text):
                touch |= 1 << int(n)
            _text_regs[text] = (touch | reg_writes(text), reg_writes(text))
    return _text_regs[text]


def _own_regs(L, e, texts, spliced, v8):
    """(registers e's own code may touch, may write, its direct callees), or None: not summarized"""
    body, _ = L.funcs[e]
    touch = write = 0
    callees = set()

    def inner(t):
        return t in body and (t not in L.entries or t == e)
    for pc, (k, w) in body.items():
        if pc in spliced:
            return None
        kind = k[0]
        falls = True
        if kind == "op":
            text, fl = texts[(w, pc) if a64_lift.pc_relative(w) else w]
            r = None if fl & a64emit.UNHANDLED else text_regs(text)
            if r is None:
                return None
            touch, write = touch | r[0], write | r[1]
        elif kind in ("b", "bcond", "cbz", "tbz"):
            if not inner(k[1]):
                return None   # (a tail call)
            if kind in ("cbz", "tbz") and k[2] != 31:
                touch |= 1 << k[2]
            falls = kind != "b"
        elif kind == "bl":
            t = L.callee(k[1])
            if t not in L.entries or pc in v8:
                return None
            callees.add(t)
            touch |= 1 << 30
            write |= 1 << 30
        elif kind == "ret":
            falls = False
        elif kind not in ("isb", "ic"):
            return None   # (blr, br, svc, trap)
        if falls and not inner(pc + 4):
            return None
    return touch | write, write, callees


def call_summaries(L, texts, roots=None):
    """entry -> (may touch, may write) or None (unknown) for e and its direct callees: least fixed point over the calls
    of the functions reachable from roots (all when None)"""
    eh = getattr(L, "_ag_eh", None) or set()
    sj = getattr(L, "setjmp_owner", None) or {}
    wrap = getattr(L, "_ag_wrap", None) or {}
    v8 = set(getattr(L, "v8_entry", None) or ()) | set(getattr(L, "v8_catch", None) or ())
    spliced = set(L.before) | set(getattr(L, "after", None) or ())
    todo = sorted(L.funcs) if roots is None else sorted(set(roots) & set(L.funcs))
    base, seen = {}, set(todo)
    while todo:
        e = todo.pop()
        if e in L.plt or e in L.hooks or e in wrap or e in sj or e not in eh or e in L.no_local:
            base[e] = None
            continue
        base[e] = _own_regs(L, e, texts, spliced, v8)
        if base[e] and roots is not None:
            for g in base[e][2] - seen:
                if g in L.funcs:
                    seen.add(g)
                    todo.append(g)
    summ = {e: (b[0], b[1]) if b else None for e, b in base.items()}
    callers = collections.defaultdict(set)
    for e, b in base.items():
        for g in (b[2] if b else ()):
            callers[g].add(e)
    work = collections.deque(e for e, b in base.items() if b)
    queued = set(work)
    evals = 0
    while work:
        e = work.popleft()
        queued.discard(e)
        if summ[e] is None:
            continue
        evals += 1
        t, w, callees = base[e]
        for g in callees:
            s = summ.get(g)
            if s is None:
                t = None
                break
            t, w = t | s[0], w | s[1]
        new = None if t is None else (t, w)
        if new != summ[e]:
            summ[e] = new
            for c in callers[e]:
                if c not in queued and summ.get(c) is not None:
                    queued.add(c)
                    work.append(c)
    stats["callabi_summary_evals"] = evals
    stats["callabi_summarized"] = sum(1 for s in summ.values() if s is not None)
    return summ


def op_texts(L, funcs):
    """the instruction texts Lifter.write makes, for the functions given"""
    keys = {}
    for e in funcs:
        for pc, (k, w) in L.funcs[e][0].items():
            if k[0] == "op":
                keys.setdefault((w, pc) if a64_lift.pc_relative(w) else w, (pc, w))
    order = list(keys)
    tx, fl = a64emit.translate([keys[x] for x in order])
    fpx = set()
    pipe = (lambda t: a64_lift.stack_stores(a64_lift.pack_flags(a64_lift.widen_vstores(
        a64_lift.vectorize_fpx(a64_lift.outline_fpx(t, fpx))))))
    return dict(zip(order, zip((pipe(t) for t in tx), fl)))


def _reach(L, roots):
    seen, todo = set(roots) & set(L.funcs), list(set(roots) & set(L.funcs))
    while todo:
        body, _ = L.funcs[todo.pop()]
        for k, _ in body.values():
            if k[0] == "bl":
                t = L.callee(k[1])
                if t in L.funcs and t not in seen:
                    seen.add(t)
                    todo.append(t)
    return seen


def presummarize(L, chosen):
    """lift.py --only: the summaries of the chosen functions' callees, from every function they reach, before the lift
    keeps only the chosen ones"""
    if not callabi() or getattr(L, "_ag_callabi", None) is not None:
        return
    reach = _reach(L, chosen)
    L._ag_callabi = call_summaries(L, op_texts(L, reach), roots=reach)


def dirty_regs(self, body, pcs, texts):
    """a64-kit's Lifter.dirty_regs; after a call narrowed by AG_LIFT_CALLABI (_narrow) the registers its callee does
    not touch stay as they were before it"""
    e = self.cur

    def inner(t):
        return t if t in body and (t not in self.entries or t == e) else None
    n = len(pcs)
    at = {pc: i for i, pc in enumerate(pcs)}
    writes, keep, succ = [0] * n, [ALL_REGS] * n, [()] * n
    for i, pc in enumerate(pcs):
        k, w = body[pc]
        kind = k[0]
        targets, falls = [], True
        if kind == "op":
            text, fl = texts[(w, pc) if a64_lift.pc_relative(w) else w]
            if fl & a64emit.UNHANDLED:
                falls = False
            else:
                writes[i] = a64_lift.reg_writes(text)
        elif kind == "b":
            targets, falls = [k[1]], False
        elif kind in ("bcond", "cbz", "tbz"):
            targets = [k[1]]
        elif kind in ("bl", "blr", "svc"):
            keep[i] = ALL_REGS & ~(_narrow[i][0] | 1 << 30) if i in _narrow else 0
        elif kind in ("ret", "trap"):
            falls = False
        elif kind == "br":
            targets, falls = list(self.jt.get(pc) or ()), False
        if falls:
            targets.append(pc + 4)
        succ[i] = tuple(at[t2] for t2 in (inner(t) for t in targets) if t2 is not None)
    dirty_in = [0] * n
    changed = True
    while changed:
        changed = False
        for i in range(n):
            out = (dirty_in[i] | writes[i]) & keep[i]
            for j in succ[i]:
                if out & ~dirty_in[j]:
                    dirty_in[j] |= out
                    changed = True
    return dirty_in, [(dirty_in[i] | writes[i]) & keep[i] for i in range(n)]


def write_notes(L, out_dir):
    """the summaries and the HLE map beside the lifted C (knob_diff.py's stubs act on them; game-derived, never in git)"""
    for name, on in (("callabi.txt", callabi()), ("hle_direct.txt", hledirect())):
        path = os.path.join(out_dir, name)
        if not on:
            if os.path.exists(path):
                os.remove(path)
            continue
        with open(path, "w", newline="\n") as f:
            f.write("# lifter/codegen.py %s (addresses of the game's code: never in git)\n" % name)
            if name == "callabi.txt":
                for e, s in sorted((getattr(L, "_ag_callabi", None) or {}).items()):
                    if s is not None:
                        f.write("%08x %08x %08x\n" % (e, s[0], s[1]))
            else:
                for a, (slot, t, hook) in sorted(_lifter_hle(L).items()):
                    f.write("%08x %s %s %s\n" % (a, "-" if slot is None else "%x" % slot, "-" if t is None else "%x" % t, hook))


def _lifter_hle(L):
    if getattr(L, "_ag_hle", None) is None:
        L._ag_hle = hle_map(L)
    return L._ag_hle


# ---- dispatch (AG_LIFT_DISPATCH=hash) ------------------------------------------------------------------------------
HASH_MUL = 0x9E3779B1


def hash_table(addrs):
    """(bits, slots, longest probe): open addressing with linear probing; a slot holds 1 + the index into a64_fn_addr,
    0 = empty, at most half full"""
    bits = max(4, (2 * len(addrs) - 1).bit_length())
    size, shift = 1 << bits, 32 - bits
    slots = [0] * size
    longest = 0
    for i, a in enumerate(addrs):
        h = ((a * HASH_MUL) & 0xFFFFFFFF) >> shift
        p = 1
        while slots[h]:
            h = (h + 1) & (size - 1)
            p += 1
        slots[h] = i + 1
        longest = max(longest, p)
    return bits, slots, longest


def hash_lookup(addrs, bits, slots, a):
    """the C lookup's walk, in Python (tests)"""
    size = 1 << bits
    h = ((a * HASH_MUL) & 0xFFFFFFFF) >> (32 - bits)
    while slots[h]:
        if addrs[slots[h] - 1] == a:
            return slots[h] - 1
        h = (h + 1) & (size - 1)
    return None


BSEARCH = "    while (lo < hi) {\n"   # (a64_lookup's binary search, after its cache: the hash takes its place)
HASH_C = r"""#if A64_FN_HASH   /* (afterglow lifter/codegen.py, AG_LIFT_DISPATCH=hash) read-only table, linear probing, 0 = empty */
    {
        extern const uint32_t a64_fn_hash[], a64_fn_hash_bits;
        const uint32_t bits = a64_fn_hash_bits, mask = (1u << bits) - 1;
        lo = hi = a64_fn_count;   /* (not in the table: no lifted function there) */
        for (uint32_t h = (a * 0x9E3779B1u) >> (32 - bits);; h = (h + 1) & mask) {
            const uint32_t i = a64_fn_hash[h];
            if (!i) break;
            if (a64_fn_addr[i - 1] == a) { lo = hi = i - 1; break; }
        }
    }
#endif
"""


def write_hash(out_dir, addrs):
    bits, slots, longest = hash_table(addrs)
    with open(os.path.join(out_dir, "a64_table.c"), "a", newline="\n") as f:
        f.write("/* (afterglow lifter/codegen.py) AG_LIFT_DISPATCH=hash: longest probe %d */\n" % longest)
        f.write("const uint32_t a64_fn_hash_bits = %d;\n" % bits)
        f.write("const uint32_t a64_fn_hash[%d] = {\n" % len(slots))
        for k in range(0, len(slots), 16):
            f.write(",".join(str(s) for s in slots[k:k + 16]) + ",\n")
        f.write("};\n")
    stats["hash_bits"], stats["hash_longest_probe"] = bits, longest


# ---- install -------------------------------------------------------------------------------------------------------
_installed = False


def install():
    """patches a64-kit's lifter and rtgen.py for the knobs that are set; nothing when none is"""
    global _installed, _fold_on, _keep, _vmove_on, _mcoal_on, _fastfp_min, _ffp_ok
    if _installed:
        return
    _installed = True
    if os.environ.get("AG_LIFT_MARK_KEEP", "").strip():
        _keep = mark_keep_list(os.environ["AG_LIFT_MARK_KEEP"].strip())
        print("codegen: AG_LIFT_MARK_KEEP: %d functions keep their write marks" % len(_keep))
    mk = _keep is not None
    k, fl, dfl, disp, hle, cabi = reglocals(), flaglocals(), deadflags(), dispatch(), hledirect(), callabi()
    fold = _fold_on = addrfold()
    vm = _vmove_on = vmove.on()
    mc = _mcoal_on = mark_coalesce.on()
    ffp = _fastfp_min = fastfp.threshold()
    if os.environ.get("AG_LIFT_PLTGUARD"):
        print("codegen: AG_LIFT_PLTGUARD is gone (ignored): the PLT trace guard is a64_lift.py's, dusk-win-h6 7906190")
    if disp and disp != "hash":
        raise SystemExit("AG_LIFT_DISPATCH=%s: only 'hash' is known" % disp)
    if cabi and cabi != "sum":
        raise SystemExit("AG_LIFT_CALLABI=%s: only 'sum' is built (step 2, the registers as arguments, is not)" % cabi)
    if cabi and not k:
        raise SystemExit("AG_LIFT_CALLABI=sum narrows the register locals' sync at calls: it needs AG_LIFT_REGLOCALS")
    if cabi and not _on("AG_LIFT_CALLABI_UNSAFE"):
        raise SystemExit("AG_LIFT_CALLABI=sum is refused: build.py's ENTRY_HOOKs read registers the call summaries do not "
                         "know, so a caller may leave out a store a hook needs. "
                         "AG_LIFT_CALLABI_UNSAFE=1 lifts anyway (tests only)")
    blr = blr_all()
    if blr and not k:
        raise SystemExit("AG_LIFT_REGLOCALS_BLR=all changes the register locals' reload: it needs AG_LIFT_REGLOCALS")
    if not (k or fl or dfl or disp or hle or cabi or fold or mk or vm or mc or ffp):
        return
    if fl:
        a64_lift.local_flags = lambda: True
    if k:
        a64_lift.local_regs = lambda: k
        a64_lift.reg_writes = reg_writes
    if k or fl or dfl or hle or fold or mk or vm or mc or ffp:
        a64_lift.localize_regs = localize_regs
    base_emit = a64_lift.Lifter.emit_function

    def emit_function(self, e, texts):
        global _ffp_ok
        if dfl and getattr(self, "_ag_flag_live", None) is None:
            self._ag_flag_live = entry_summaries(self, texts)
        if cabi and getattr(self, "_ag_callabi", None) is None:
            self._ag_callabi = call_summaries(self, texts)
        _full_reload.clear()
        _tail_flags.clear()
        _narrow.clear()
        _hle.clear()
        _hle_used.clear()
        _ffp_ok = bool(ffp and e not in self.no_local and e in self.funcs and e not in self.plt)
        if hle:
            _hle.update(_lifter_hle(self))
        if k and e not in self.no_local and e in self.funcs and e not in self.plt:
            eh = getattr(self, "_ag_eh", None) or set()
            sj = getattr(self, "setjmp_owner", None) or {}
            v8 = set(getattr(self, "v8_entry", None) or ()) | set(getattr(self, "v8_catch", None) or ())
            body, _ = self.funcs[e]
            for i, pc in enumerate(sorted(body)):
                kk = body[pc][0]
                if kk[0] == "bl":
                    t = self.callee(kk[1])
                    if (t not in eh and t not in self.hooks) or t in sj:
                        _full_reload.add(i)
                    elif cabi and e not in sj and pc not in v8 and self._ag_callabi.get(t) is not None:
                        _narrow[i] = self._ag_callabi[t]
                elif kk[0] == "blr" and blr:
                    _full_reload.add(i)
                    stats["blr_full_reloads"] += 1
        text, refs = base_emit(self, e, texts)
        if _hle_used:
            refs.update(_hle_used)
        return text, refs
    if k or dfl or hle or ffp:
        a64_lift.Lifter.emit_function = emit_function
    if cabi:
        a64_lift.Lifter.dirty_regs = dirty_regs
    if dfl or hle or cabi:
        import chunks
        base_parallel = chunks.parallel_emit

        def parallel_emit(emit, order, texts, counters, jobs, run=500, on_emit=None):
            # (the summaries before chunks.py forks its emit workers: made once, not in each worker)
            L = getattr(emit, "__self__", None) or _lifter
            if L is not None and dfl and getattr(L, "_ag_flag_live", None) is None:
                L._ag_flag_live = entry_summaries(L, texts)
            if L is not None and cabi and getattr(L, "_ag_callabi", None) is None:
                L._ag_callabi = call_summaries(L, texts)
            if L is not None and hle:
                _lifter_hle(L)
            return base_parallel(emit, order, texts, counters, jobs, run, on_emit=on_emit)
        chunks.parallel_emit = parallel_emit
    if hle:
        import rtgen
        rtgen.SUBST["a64.h"].append((rtgen.POLL_DECL, rtgen.POLL_DECL + X16_X17_C))
    if vm:
        vmove.install(fold)   # (first: the fold's helpers, inserted later at the same place, end up before its own)
    if fold:
        import rtgen
        rtgen.SUBST["a64.h"].append((rtgen.POLL_DECL, rtgen.POLL_DECL + FOLD_C))
    if ffp:
        fastfp.install()
    if hle or cabi:
        base_notes = a64_lift.Lifter._write_table

        def _write_notes(self, out_dir):
            base_notes(self, out_dir)
            write_notes(self, out_dir)
        a64_lift.Lifter._write_table = _write_notes
    if disp == "hash":
        import rtgen
        rtgen.SUBST["a64_rt.c"].append((BSEARCH, HASH_C + BSEARCH))
        rtgen.SUBST["a64_rt.c"].append(("#define A64_RT_IMPL", "#define A64_FN_HASH 1\n#define A64_RT_IMPL"))
        base_table = a64_lift.Lifter._write_table

        def _write_table(self, out_dir):
            base_table(self, out_dir)
            write_hash(out_dir, sorted(set(self.funcs) | set(self.hooks)))
        a64_lift.Lifter._write_table = _write_table


_lifter = None   # (prepare's lifter: chunks.write hands parallel_emit a wrapped emit, without __self__)


def prepare(L):
    """after discovery: which functions may keep registers in locals (AG_LIFT_REGLOCALS / AG_LIFT_FASTFP)"""
    global _lifter
    _lifter = L
    L._ag_eh = set(getattr(L.img, "eh_starts", None) or ())
    if not (reglocals() or fastfp.threshold()):
        return
    after = set(getattr(L, "after", {}) or ())
    for e, (body, _) in L.funcs.items():
        if e not in L._ag_eh or (after and not after.isdisjoint(body)):
            L.no_local.add(e)
    L.no_local.update(e for e in SPLICED if e in L.funcs)
    print("codegen: %s; register locals in %d of %d functions (the rest are not compiler-made)"
          % (summary(), len(L.funcs) - len(L.no_local & set(L.funcs)), len(L.funcs)))
