"""(afterglow) Extra function entries and jump-table cases the discovery misses.

From two files in the work dir (made by scripts/extra_entries.py from a map made outside Afterglow; game-derived, so
never in git):
extra_entries.txt   one address per line (hex; '#' starts a comment): functions only reached through an address built
                    in code (adr) or a tail branch, e.g. main's hand-written OpenSSL asm (no unwind info, no symbol)
extra_tables.txt    `<br address> <target>,<target>,...` per line: cases of a switch the table reader missed or cut

and, with AG_LIFT_ASM_ENTRIES=1 (the default when extra_entries.txt is missing or empty), from the modules alone (no
map: what a tester's converter can do): in code that no .eh_frame FDE covers (hand-written asm), every PACIASP /
PACIBSP / BTI c after a block end; every ADR target after a block end whose register is not a constant table's or a
switch's base; every B target after a block end whose B crosses one of those starts or an entry (a tail call).

lift.py adds them after the discovery (or its cache), walks the new entries and re-walks the functions they cut or
whose switch gained cases. An extra entry only splits a body into tail calls. Addresses the host emulates on a call
miss stay without an entry.
"""
import bisect
import os
import struct

import a64_lift

HOST_EMULATED = {0x80944e2c}   # (host/hos_hostcall.c emulates it in a64_call_miss: an entry would bypass that)
PAC_STARTS = {0xD503237F, 0xD503233F, 0xD503245F, 0xD50324DF}   # PACIASP, PACIBSP, BTI c, BTI jc
_tables = {}


def _hex(s):
    return int(s, 16)


def load_entries(path):
    out = set()
    if path and os.path.exists(path):
        for line in open(path, encoding="utf-8"):
            line = line.split("#", 1)[0].strip()
            if line:
                out.add(_hex(line.split()[0]))
    return out


def load_tables(path):
    out = {}
    if path and os.path.exists(path):
        for line in open(path, encoding="utf-8"):
            line = line.split("#", 1)[0].strip()
            if line:
                pc, targets = line.split(None, 1)
                out.setdefault(_hex(pc), set()).update(_hex(t) for t in targets.replace(" ", "").split(",") if t)
    return out


def install():
    """the table reader returns the seeded cases too (also for a walk of the discovery before the seeds apply)"""
    base = a64_lift.Lifter.jump_table

    def jump_table(self, br_pc, reg, window=32):
        out = base(self, br_pc, reg, window)
        extra = _tables.get(br_pc)
        if not extra:
            return out
        extra = {t for t in extra if self.img.in_code(t)}
        got = set(out or ())
        if extra <= got:
            return out
        self.stats["seed_table_cases"] += len(extra - got)
        return sorted(got | extra)
    a64_lift.Lifter.jump_table = jump_table


def apply(L, img, entries, tables):
    """(new entries, switches gaining cases, entries left out): the seeds that need work, filtered to real code"""
    _tables.clear()
    _tables.update(tables)
    skipped = {e for e in entries if e in HOST_EMULATED or e in img.hooks or not img.in_code(e) or img.word(e) == 0}
    new = {e for e in entries - skipped if e not in L.funcs}
    changed = {pc for pc, t in tables.items() if not {x for x in t if img.in_code(x)} <= set(L.jt.get(pc, ()))}
    return new, changed, skipped


# ---- AG_LIFT_ASM_ENTRIES: entries of hand-written asm from the modules alone -----------------------------------------
def asm_entries_on(have_map):
    value = os.environ.get("AG_LIFT_ASM_ENTRIES", "").strip().lower()
    if not value:
        # Without a map, main's OpenSSL asm has no entries and the first TLS call after the terms screen ends the game.
        return not have_map
    return value not in ("0", "off", "no")


def _uleb(b, p):
    v = s = 0
    while True:
        x = b[p]
        p += 1
        v |= (x & 0x7F) << s
        s += 7
        if not x & 0x80:
            return v, p


def _pointer(b, p, enc):
    """(value, next) of a DW_EH_PE pointer at module offset p (pcrel / absolute; sdata4 / udata4 / sdata8 / udata8)"""
    fmt = {0x03: "<I", 0x0B: "<i", 0x04: "<Q", 0x0C: "<q", 0x00: "<Q"}[enc & 0x0F]
    v = struct.unpack_from(fmt, b, p)[0]
    if enc & 0x70 == 0x10:
        v += p
    return v, p + struct.calcsize(fmt)


def fde_ranges(m):
    """(lo, hi) module offsets of every FDE .eh_frame_hdr's table lists"""
    s, e = getattr(m, "eh_frame_hdr", (0, 0))
    if e <= s:
        return []
    b = m.image
    ver, ptr_enc, cnt_enc, tbl_enc = b[s:s + 4]
    if ver != 1 or tbl_enc != 0x3B or cnt_enc != 0x03:
        return []
    _, p = _pointer(b, s + 4, ptr_enc)
    count = struct.unpack_from("<I", b, p)[0]
    p += 4
    cies, out = {}, []
    for i in range(count):
        fde = s + struct.unpack_from("<i", b, p + 8 * i + 4)[0]
        cie = fde + 4 - struct.unpack_from("<I", b, fde + 4)[0]
        enc = cies.get(cie)
        if enc is None:
            q = cie + 9
            aug = b[q:b.index(0, q)].decode("ascii", "replace")
            q += len(aug) + 1
            _, q = _uleb(b, q)   # code alignment
            _, q = _uleb(b, q)   # data alignment (sleb: only skipped)
            _, q = _uleb(b, q)   # return register
            enc = 0x00
            if aug.startswith("z"):
                _, q = _uleb(b, q)
                for ch in aug[1:]:
                    if ch == "R":
                        enc = b[q]
                        q += 1
                    elif ch == "P":
                        q = _pointer(b, q + 1, b[q])[1]
                    elif ch == "L":
                        q += 1
            cies[cie] = enc
        lo, q = _pointer(b, fde + 8, enc)
        n, _ = _pointer(b, q, enc & 0x0F)
        out.append((lo, lo + n))
    return out


def _block_end(w):
    """ret / retaa / retab / b / br / brk / udf / zero padding: nothing falls through it"""
    return w in (0xD65F03C0, 0xD65F0BFF, 0xD65F0FFF) or w == 0 or (w & 0xFC000000) == 0x14000000 or \
        (w & 0xFFFFFC1F) == 0xD61F0000 or (w & 0xFFE0001F) == 0xD4200000


def _table_base(img, pc, rd, window=12):
    """the register an ADR built is first used as a load / store base (a constant table) or as a switch's case base
    (add rd, rd, index, lsl #2; br rd): not a function"""
    indexed = False
    for a in range(pc + 4, pc + 4 + 4 * window, 4):
        if not img.in_code(a):
            return False
        w = img.word(a)
        if (w & 0xFF200000) in (0x8B000000, 0x8B200000) and w & 31 == rd and (w >> 5) & 31 == rd:
            indexed = True
            continue
        if indexed and (w & 0xFFFFFC1F) == 0xD61F0000 and (w >> 5) & 31 == rd:
            return True
        if (w >> 25) & 0x5 == 0x4 and (w & 0x3B000000) != 0x18000000:   # load / store, not a literal load
            if (w >> 5) & 31 == rd:
                return True
            if w & 31 == rd or ((w >> 10) & 31 == rd and (w & 0x3A000000) == 0x28000000):
                return False   # stored as a value, or loaded over
        elif (w & 0xFFFFFC1F) in (0xD63F0000, 0xD61F0000) and (w >> 5) & 31 == rd:
            return False   # blr / br to it
        elif (w & 0x1C000000) in (0x10000000, 0x12000000, 0x0A000000, 0x1A000000) and w & 31 == rd and \
                not ((w >> 5) & 31 == rd or (w >> 16) & 31 == rd):
            return False   # overwritten unread
        elif (w >> 5) & 31 == rd or (w >> 16) & 31 == rd:
            return False   # read as a value (moved, compared, added)
        if _block_end(w):
            return False
    return False


def asm_entries(L, img, v8=()):
    """AG_LIFT_ASM_ENTRIES (module docstring): candidate entries in code no FDE covers, outside the ranges v8"""
    covered = []
    for m in img.modules:
        covered += [(m.base + lo, m.base + hi) for lo, hi in fde_ranges(m)]
    covered.sort()
    starts = [c[0] for c in covered]
    reach = [0] * len(covered)   # (running maximum of the ends: a pc is covered when an earlier range reaches past it)
    top = 0
    for i, (_, hi) in enumerate(covered):
        top = max(top, hi)
        reach[i] = top

    def free(a):
        if any(lo <= a < hi for lo, hi in v8):
            return False
        i = bisect.bisect_right(starts, a) - 1
        return i < 0 or reach[i] <= a
    import nx_image
    known = set(L.entries) | set(getattr(L, "funcs", ()))
    pac, adr, bra = set(), set(), []
    for lo, hi, _ in img.code:
        n = (hi - lo) // 4
        ws = struct.unpack_from("<%dI" % n, img.mem, lo - nx_image.MAIN_BASE)
        for i, w in enumerate(ws):
            pc = lo + 4 * i
            if w in PAC_STARTS:   # (after a block end only: a shrink-wrapped prologue sits inside its function)
                if pc not in known and free(pc) and (i == 0 or _block_end(ws[i - 1])):
                    pac.add(pc)
                continue
            if (w & 0x9F000000) == 0x10000000:   # ADR
                imm = ((w >> 29) & 3) | ((w >> 5) & 0x7FFFF) << 2
                t = pc + (imm - (1 << 21) if imm & (1 << 20) else imm)
            elif (w & 0xFC000000) == 0x14000000:   # B
                off = w & 0x3FFFFFF
                t = pc + 4 * (off - (1 << 26) if off & (1 << 25) else off)
            else:
                continue
            if t in known or not img.in_code(t) or not free(t) or not free(pc):
                continue
            if not _block_end(img.word(t - 4)) or img.word(t) == 0:
                continue
            if (w & 0xFC000000) == 0x14000000:
                bra.append((pc, t))
            elif not _table_base(img, pc, w & 31):
                adr.add(t)
    # a B target counts only when the B crosses a function start (a tail call), not a label of its own function
    bounds = sorted(pac | adr | known)
    tail = {t for pc, t in bra if bisect.bisect_right(bounds, pc) != bisect.bisect_right(bounds, t)}
    return pac | adr | tail
