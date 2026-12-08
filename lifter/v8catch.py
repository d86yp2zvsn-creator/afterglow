"""(afterglow) try / catch inside V8's embedded builtins (Torque / CSA code: PromiseReactionJob, PromiseConstructor,
the async function builtins, ...).

V8 9.4's UnwindAndFindHandler (isolate.cc), on the frame of a TurboFan builtin (a STUB frame, or an OPTIMIZED one for
a builtin with JS linkage), looks the frame's return address up in the builtin's handler table and sends CEntry to
InstructionStart + handler offset, with fp = that frame's fp, sp = fp + 16 - stack slots * 8, cp = 0 and x0 = the
exception. That address is a label inside the builtin: no entry, no resume address, so in lifted code CEntry's BR
found no function there (or would run it in CEntry's host frame, deep below the builtin's).

So, as lifter/v8entry.py does for JSEntry and the interpreter: a64_lift.py wraps each call a handler table names in a
v8 slot (recomp_v8_push(c, handler, sp, fp) and a host setjmp), and walks the handler as a label of the function the
call is in. host/hos_setjmp.c hos_v8_unwind takes CEntry's BR to the handler (matched by fp: the builtin frame's),
longjmps back to that call, and the builtin's host frame reloads the registers and goes to the handler label (or
tail-calls it, when the handler is an entry of its own). TurboFan treats every allocatable register as clobbered on
the exception edge and reloads from the frame, so only fp, sp, x0 and the fixed registers (x26 roots, x28 cage base)
matter there, all as CEntry left them in the context.

Where the tables are: the embedded blob's layout table (one 16-byte row per builtin: instruction offset, length,
metadata offset, metadata length, by instruction offset) is followed right away by the metadata section. A builtin's
metadata starts with its safepoint table (u32 entry count n, u32 bitmap bytes per entry m, n entries of 12 bytes:
pc, deopt index, trampoline pc, then n * m bitmap bytes, padded to 4) and is followed by the return-address handler
table to the end of the metadata: u32 pairs (return offset, handler offset << 3 | catch prediction). No constant pool
and no code comments on arm64 here. Each pair is checked: the instruction before the return address is a BL or BLR,
the handler a 4-aligned offset inside the builtin; a builtin with one bad pair is left out whole (and named).

On by default (a correctness fix, as lifter/v8entry.py); AG_LIFT_V8CATCH=0 at lift time leaves the calls unwrapped.
"""
import os

import a64_lift

SAFEPOINT_ENTRY = 12   # (pc, deopt index, trampoline pc)
MAX_BUILTIN = 0x100000


def layout(img, blob, table):
    """[(start, length, metadata address, metadata length)] of the embedded builtins"""
    rows, p, last = [], table, -1
    while True:
        off, ln, moff, mln = (img.word(p + 4 * k) for k in range(4))
        if off <= last or not ln or ln > MAX_BUILTIN:
            break
        rows.append((off, ln, moff, mln))
        last, p = off, p + 16
    return [(blob + off, ln, p + moff, mln) for off, ln, moff, mln in rows]


def tables(img, blob, table):
    """([(builtin start, length, [(return offset, handler field)])] of the builtins with a handler table, [problems])"""
    out, bad = [], []
    for start, ln, meta, mln in layout(img, blob, table):
        if not mln:
            continue
        n, m = img.word(meta), img.word(meta + 4)
        if n > MAX_BUILTIN or m > 0x1000:
            bad.append("%#x: no safepoint table at the head of its metadata" % start)
            continue
        size = (8 + SAFEPOINT_ENTRY * n + m * n + 3) & ~3
        rest = mln - size
        if rest < 0 or rest % 8:
            bad.append("%#x: metadata of %#x bytes is not a safepoint table of %#x and handler pairs" % (start, mln, size))
            continue
        pairs = [(img.word(meta + size + 8 * k), img.word(meta + size + 8 * k + 4)) for k in range(rest // 8)]
        if pairs:
            out.append((start, ln, pairs))
    return out, bad


def find(img, blob, table):
    """({call pc: handler address}, {builtin start: its call pcs}, [problems])"""
    sites, per, bad = {}, {}, []
    tabs, bad = tables(img, blob, table)
    for start, ln, pairs in tabs:
        mine = {}
        for r, h in pairs:
            off, call = h >> 3, start + r - 4
            why = None
            if r % 4 or not 4 <= r <= ln:
                why = "return offset %#x" % r
            elif off % 4 or off >= ln:
                why = "handler offset %#x" % off
            elif a64_lift.classify(img.word(call), call)[0] not in ("bl", "blr"):
                why = "no call before return offset %#x" % r
            elif mine.get(call, start + off) != start + off:
                why = "two handlers for the call at %#x" % call
            if why:
                bad.append("%#x: %s (its table left out)" % (start, why))
                mine = None
                break
            mine[call] = start + off
        if mine:
            sites.update(mine)
            per[start] = sorted(mine)
    return sites, per, bad


def apply(L, img, blob, table):
    """Give the lifter the call sites (L.v8_catch) and re-walk the functions they are in (the handlers become labels
    there); returns the log line"""
    if os.environ.get("AG_LIFT_V8CATCH", "1") == "0":
        L.v8_catch = {}
        return "V8 builtin catches: off (AG_LIFT_V8CATCH=0): an exception a builtin catches is not caught"
    sites, per, bad = find(img, blob, table)
    L.v8_catch = sites
    hit = sorted(e for e, (body, _) in L.funcs.items() if not sites.keys().isdisjoint(body))
    for e in hit:
        L.funcs[e] = L.walk(e)
    placed, inside, entry, lost = set(), 0, set(), set()
    for e in hit:
        body = L.funcs[e][0]
        for pc in sites.keys() & body.keys():
            placed.add(pc)
            h = sites[pc]
            if h in body:
                inside += 1
            elif h in L.entries:
                entry.add(h)   # (a tail call to it)
            else:
                lost.add(h)    # (a trap)
    owners = getattr(L, "setjmp_owner", {})   # (an owner wraps itself, a64_lift.py setjmp_wrapper: both slots hold)
    clash = [pc for pc in placed if a64_lift.classify(img.word(pc), pc)[0] == "bl"
             and L.plt_final(a64_lift.classify(img.word(pc), pc)[1]) in owners]
    line = ("V8 builtin catches: %d call sites in %d builtins, %d handlers; %d sites in lifted functions (%d with the "
            "handler a label there, %d handlers entries of their own)"
            % (len(sites), len(per), len(set(sites.values())), len(placed), inside, len(entry)))
    missing = len(sites) - len(placed)
    if missing:
        line += "; %d sites in no lifted function (dead code or cut off: an exception there is not caught)" % missing
    if lost:
        line += "; %d handlers NOT code (their sites trap): %s" % (len(lost), " ".join("%#x" % h for h in sorted(lost)[:4]))
    if clash:
        line += "; %d sites call a setjmp owner (its own wrapper inside the v8 slot)" % len(clash)
    if bad:
        line += "; %d tables NOT read: %s" % (len(bad), "; ".join(bad[:4]))
    return line
