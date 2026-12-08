"""(afterglow) AG_LIFT_ASM_TABLES: switch tables read from the modules alone, by the rule of our map's switch reader.

The lifter's own table reader (a64_lift.Lifter.jump_table) takes a bound from any compare in front of the jump and
reads at most 256 / 1024 entries of a table without one, so a few switches come out short. Our map's reader (the
recompiler project's scripts/switch_recover.py, which never needed Ghidra for the tables themselves) bounds a table
only by a compare or mask on the very register that indexes it, and otherwise reads up to the next object code refers
to. This is that rule on the image, with no map and no address list: what a tester's converter can run on its own
dump. lift.py hands the switches select() picks to lifter/seeds.py as seeded tables.

Shape:   [cmp I,#N ; b.hi default]  adrp T ; add T,T,#lo ; adr B,base ; ldrb|ldrh|ldrsw E,[T,I(,lsl #k)] ;
         add R,B,E(,lsl #s) ; br R        target(i) = base + (table[i] << s)
Count:   cmp / subs on I (through mov, uxt*, and #0xff..) + the branch that uses it; and #(2^k - 1), ubfx, msub
         (a remainder); else the room to the next object in read-only data (adr, adrp + add / load / store
         targets and the other tables), at most 4096 entries; else 1024. Entries without a bound stop at the first
         one that leaves the function (the unwind tables' extent).
"""
import bisect
import os
import struct

STOP_RET = (0xD65F03C0, 0xD65F0BFF, 0xD65F0FFF)


def on():
    return os.environ.get("AG_LIFT_ASM_TABLES", "").strip().lower() not in ("", "0", "off", "no")


def _sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


# ---- decoding: what the map's reader looks for, by encoding -------------------------------------------------------
def is_stop(w):
    """b, br, ret / retaa / retab, brk, udf, braa / brab / braaz / brabz: nothing above it is known below it"""
    return (w & 0xFC000000) == 0x14000000 or (w & 0xFFFFFC1F) in (0xD61F0000, 0xD65F0000) or w in STOP_RET \
        or (w & 0xFFE0001F) == 0xD4200000 or (w & 0xFFFF0000) == 0 or (w & 0xFEFFF800) == 0xD61F0800 \
        or (w & 0xFFFFF800) == 0xD71F0800


def is_call(w):
    return (w & 0xFC000000) == 0x94000000 or (w & 0xFFFFFC1F) == 0xD63F0000 or (w & 0xFFFFF81F) == 0xD63F081F \
        or (w & 0xFFFFF800) == 0xD73F0800


def is_bcond(w):
    return (w & 0xFF000010) == 0x54000000


def ls_kind(w):
    """(form, load, size, signed, rt2) of an integer load / store, or None: form 'reg' (register offset), 'named' (the
    other ldr / ldrb / ldrh / ldrsb / ldrsh / ldrsw forms), 'other' (ldur, ldtr, ldp, exclusive, atomic)"""
    if (w >> 25) & 5 != 4 or (w >> 26) & 1:
        return None
    size = w >> 30
    if (w & 0x3B000000) == 0x18000000:   # literal
        opc = size
        if opc == 3:
            return None   # prfm
        return ("named", True, 8 if opc == 1 else 4, opc == 2, None)
    if (w & 0x3B000000) == 0x39000000 or (w & 0x3B200000) == 0x38000000 or (w & 0x3B200C00) == 0x38200800:
        opc = (w >> 22) & 3
        if opc == 0:
            return ("store", False, 1 << size, False, None)
        if size == 3 and opc >= 2:
            return None   # prfm
        form = "reg" if (w & 0x3B200C00) == 0x38200800 else \
            "named" if (w & 0x3B000000) == 0x39000000 or (w >> 10) & 1 else "other"   # (pre / post, else ldur / ldtr)
        return (form, True, 1 << size, opc >= 2, None)
    if (w >> 27) & 7 == 5:   # pairs
        return ("other", bool((w >> 22) & 1), 4, False, (w >> 10) & 31)
    if (w & 0x3F000000) == 0x08000000:   # exclusive / acquire / release
        if (w >> 22) & 1:
            return ("other", True, 4, False, (w >> 10) & 31 if (w >> 21) & 1 else None)
        return ("status", False, 4, False, None)
    return ("other", True, 4, False, None)   # (atomics: the register they load)


def gp_written(w):
    """General registers 0-30 an instruction writes, as the map reader counts them (its first operand, the second of
    a pair load, the status of a store exclusive); no writeback bases"""
    op = (w >> 25) & 0xF
    if op & 0b0111 == 0b0111:   # SIMD / FP data processing
        if (w & 0x5F20FC00) == 0x1E200000 and ((w >> 16) & 7) not in (2, 3, 7):   # FP -> general (fcvt*, fmov)
            return (w & 31,)
        if (w & 0xBFE0DC00) == 0x0E002C00:   # smov / umov
            return (w & 31,)
        return ()
    if op & 0b0101 == 0b0100:   # loads and stores
        k = ls_kind(w)
        if not k:
            return ()
        if k[0] == "status":
            return ((w >> 16) & 31,)
        if not k[1]:
            return ()
        return (w & 31,) if k[4] is None else (w & 31, k[4])
    if op & 0b1110 == 0b1010:   # branches, exceptions, system
        if (w & 0xFFF00000) == 0xD5300000 or (w & 0xFFF80000) == 0xD5280000:   # mrs, sysl
            return (w & 31,)
        return ()
    if op & 0b0111 == 0b0101 and (w & 0x1FE00000) == 0x1A400000:   # ccmp / ccmn
        return ()
    if op & 0b1110 == 0b1000 or op & 0b0111 == 0b0101:   # data processing (immediate / register)
        return (w & 31,)
    return ()


def writeback_base(w):
    """the base register a pre- / post-index load or store writes back"""
    if (w >> 25) & 5 != 4:
        return None
    if (w & 0x3B200400) == 0x38000400 or ((w >> 27) & 7 == 5 and (w >> 23) & 3 in (1, 3)):
        return (w >> 5) & 31
    return None


def store_slot(w):
    """(base 31 | 29, byte offset, second register of a pair or None, x registers) of a str / stur / stp to a plain
    stack slot (no writeback; general w / x or FP registers: not strb / strh / stnp), else None"""
    n = (w >> 5) & 31
    if n not in (31, 29) or (w >> 25) & 5 != 4:
        return None
    v, size = (w >> 26) & 1, w >> 30
    if (w & 0x3B000000) == 0x39000000 or (w & 0x3B200C00) == 0x38000000:   # unsigned offset / unscaled
        opc = (w >> 22) & 3
        if v:
            if opc not in (0, 2):
                return None
            scale = 4 if opc == 2 else size
        else:
            if opc or size < 2:
                return None
            scale = size
        off = ((w >> 10) & 0xFFF) << scale if (w & 0x3B000000) == 0x39000000 else _sx((w >> 12) & 0x1FF, 9)
        return n, off, None, not v and size == 3
    if (w >> 27) & 7 == 5 and (w >> 23) & 3 == 2 and not (w >> 22) & 1:   # stp, signed offset
        if not v and size == 1:
            return None
        scale = (2 + size) if v else (3 if size == 2 else 2)
        return n, _sx((w >> 15) & 0x7F, 7) << scale, (w >> 10) & 31, not v and size == 2
    return None


def is_mov_reg(w):
    """mov Rd, Rm (orr Rd, zr, Rm)"""
    return (w & 0x7FE0FFE0) == 0x2A0003E0


def adr_value(w, pc):
    imm = _sx(((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3), 21)
    if (w & 0x9F000000) == 0x10000000:
        return pc + imm
    if (w & 0x9F000000) == 0x90000000:
        return (pc & ~0xFFF) + (imm << 12)
    return None


def add_imm(w):
    """(Rd, Rn, imm, 64-bit) of add #imm with no shift and Rn not sp (the reader's `add Rd, Rn, #imm`)"""
    if (w & 0x7FC00000) == 0x11000000 and (w >> 5) & 31 != 31 and w & 31 != 31:
        return w & 31, (w >> 5) & 31, (w >> 10) & 0xFFF, bool(w >> 31)
    return None


def bitmask_imm(n, immr, imms, width):
    length = (n << 6 | (~imms & 0x3F)).bit_length() - 1
    if length < 1:
        return None
    levels = (1 << length) - 1
    s, r = imms & levels, immr & levels
    esize = 1 << length
    welem = (1 << (s + 1)) - 1
    welem = ((welem >> r) | (welem << (esize - r))) & ((1 << esize) - 1)
    out = 0
    for i in range(0, width, esize):
        out |= welem << i
    return out


class Rule:
    def __init__(self, img, L, v8_builtins=()):
        self.img = img
        self.words = memoryview(img.mem).cast("I")
        self.base = min(m.base for m in img.modules)
        self.mods = sorted((lo, hi, name) for lo, hi, name in img.code)
        self.ranges = self._ranges(v8_builtins)
        self.rstarts = [a for a, _ in self.ranges]
        self.jt_preds = {}
        for br, ts in L.jt.items():
            for t in ts:
                self.jt_preds.setdefault(t, []).append(br)
        self._fn = {}

    def w(self, a):
        return self.words[(a - self.base) >> 2]

    def text_of(self, a):
        for lo, hi, name in self.mods:
            if lo <= a < hi:
                return lo, hi
        return None

    def _ranges(self, v8_builtins):
        """(start, end) of every function with unwind info, and of the V8 builtins (the map's eh_functions.tsv and
        v8_builtins.tsv)"""
        import seeds
        rng = {}
        for m in self.img.modules:
            for lo, hi in seeds.fde_ranges(m):
                rng[m.base + lo] = m.base + hi
        for st, n in v8_builtins:
            rng[st] = st + n
        return sorted(rng.items())

    def range_of(self, a):
        i = bisect.bisect_right(self.rstarts, a) - 1
        return self.ranges[i] if i >= 0 and a < self.ranges[i][1] else None

    # ---- the reader's register tracking ----------------------------------------------------------------------------
    def find_def(self, reg, start, limit=48):
        a = start - 4
        tx = self.text_of(start)
        for _ in range(limit):
            if not tx or not tx[0] <= a < tx[1]:
                return None
            w = self.w(a)
            if is_stop(w):
                return None
            if is_call(w):
                if reg <= 18 or reg == 30:
                    return None
            elif not is_bcond(w) and reg in gp_written(w):
                return a, w
            a -= 4
        return None

    def resolve_addr(self, reg, start):
        d = self.find_def(reg, start)
        if not d:
            return None
        a, w = d
        v = adr_value(w, a)
        if v is not None:
            return v
        ai = add_imm(w)
        if ai:
            b = self.resolve_addr(ai[1], a)
            return None if b is None else b + ai[2]
        if is_mov_reg(w) and (w >> 16) & 31 != 31:
            return self.resolve_addr((w >> 16) & 31, a)
        return None

    def const_of(self, reg, start):
        d = self.find_def(reg, start, 16)
        if not d:
            return None
        w = d[1]
        sf = w >> 31
        if (w & 0x7F800000) == 0x52800000:   # movz
            return ((w >> 5) & 0xFFFF) << (16 * ((w >> 21) & 3))
        if (w & 0x7F800000) == 0x12800000:   # movn
            return -(((w >> 5) & 0xFFFF) << (16 * ((w >> 21) & 3))) - 1
        if (w & 0x7F8003E0) == 0x320003E0:   # orr Rd, zr, #bitmask
            return bitmask_imm((w >> 22) & 1, (w >> 16) & 63, (w >> 10) & 63, 64 if sf else 32)
        return None

    def bound_of(self, idx, start):
        a = start - 4
        tx = self.text_of(start)
        for _ in range(80):
            if not tx or not tx[0] <= a < tx[1]:
                return None
            w = self.w(a)
            if is_stop(w):
                return None
            subs = (w & 0x7F000000) in (0x71000000, 0x6B000000) or (w & 0x7FE00000) == 0x6B200000   # subs #imm / reg
            if subs and (w >> 5) & 31 == idx:
                if (w & 0x7F000000) != 0x71000000:
                    return None   # (a compare with a register: no count)
                n = ((w >> 10) & 0xFFF) << (12 if (w >> 22) & 1 else 0)
                for k in range(1, 5):
                    nx = self.w(a + 4 * k)
                    if is_bcond(nx):
                        c = nx & 15
                        if c in (8, 9, 12, 13):   # hi, ls, gt, le
                            return n + 1, "cmp"
                        if c in (2, 3, 10, 11):   # hs, lo, ge, lt
                            return n, "cmp"
                        break
                    if is_stop(nx):
                        break
                return None
            if (w & 0xFC000000) == 0x94000000 or (w & 0xFFFFFC1F) == 0xD63F0000:   # bl / blr
                if idx <= 18:
                    return None
            if not is_bcond(w) and w & 31 == idx and idx in gp_written(w) and not is_call(w):
                if (w & 0x7F800000) == 0x12000000:   # and #imm
                    width = 64 if w >> 31 else 32
                    m = bitmask_imm((w >> 22) & 1, (w >> 16) & 63, (w >> 10) & 63, width)
                    if m is None:
                        return None
                    if (m & (m + 1)) == 0 and m < 0xFF:
                        return m + 1, "mask"
                    if m in (0xFF, 0xFFFF, 0xFFFFFFFF) and (w >> 5) & 31 != 31:
                        idx = (w >> 5) & 31
                        a -= 4
                        continue
                    return None
                if is_mov_reg(w) and (w >> 16) & 31 != 31:
                    idx = (w >> 16) & 31
                    a -= 4
                    continue
                if (w & 0xFFC0FC00) == 0x93407C00:   # sxtw
                    idx = (w >> 5) & 31
                    a -= 4
                    continue
                if (w & 0x7F800000) == 0x53000000:   # ubfm: uxtb / uxth, ubfx (other aliases: none)
                    immr, imms = (w >> 16) & 63, (w >> 10) & 63
                    top = 63 if w >> 31 else 31
                    if not immr and imms in (7, 15) and not w >> 31:
                        idx = (w >> 5) & 31
                        a -= 4
                        continue
                    if imms != top and imms + 1 != immr and imms >= immr:
                        return 1 << (imms - immr + 1), "mask"
                    return None
                if (w & 0x7FE08000) == 0x1B008000 and (w >> 10) & 31 != 31:   # msub (not mneg)
                    c = self.const_of((w >> 16) & 31, a)
                    if c:
                        return c, "mask"
                return None
            a -= 4
        return None

    # ---- paths back through the function ---------------------------------------------------------------------------
    def fn_code(self, lo, hi):
        if lo not in self._fn:
            if len(self._fn) > 64:
                self._fn.clear()
            preds = {}
            for a in range(lo, hi, 4):
                w = self.w(a)
                t = None
                if (w & 0x7C000000) == 0x14000000:   # b / bl
                    if not w >> 31:
                        t = a + 4 * _sx(w & 0x3FFFFFF, 26)
                elif is_bcond(w) or (w & 0x7E000000) == 0x34000000:   # b.cond, cbz / cbnz
                    t = a + 4 * _sx((w >> 5) & 0x7FFFF, 19)
                elif (w & 0x7E000000) == 0x36000000:   # tbz / tbnz
                    t = a + 4 * _sx((w >> 5) & 0x3FFF, 14)
                if t is not None and lo <= t < hi:
                    preds.setdefault(t, []).append(a)
            self._fn[lo] = preds
        return self._fn[lo]

    @staticmethod
    def slot_of(w):
        """(base 31 | 29, offset, x register) of a plain stack-slot integer load / store (no writeback), else None"""
        n = (w >> 5) & 31
        if n not in (31, 29) or (w >> 26) & 1:
            return None
        if (w & 0x3B000000) == 0x39000000:   # unsigned offset
            return n, ((w >> 10) & 0xFFF) << (w >> 30), w >> 30 == 3
        if (w & 0x3B200C00) == 0x38000000:   # unscaled (ldur / stur)
            return n, _sx((w >> 12) & 0x1FF, 9), w >> 30 == 3
        if (w >> 27) & 7 == 5 and (w >> 23) & 3 == 2:   # pair, signed offset
            sc = 3 if w >> 31 else 2
            return n, _sx((w >> 15) & 0x7F, 7) << sc, bool(w >> 31)
        return None

    def reaching_addr(self, reg, at, lo, hi):
        preds = self.fn_code(lo, hi)
        out, seen, work, steps = set(), set(), [(at, ("r", reg), 0)], 0
        while work:
            a, what, add = work.pop()
            if a == lo:
                return None
            ps = list(preds.get(a, ()))
            if lo <= a - 4 and not is_stop(self.w(a - 4)):
                ps.append(a - 4)
            ps += [s for s in self.jt_preds.get(a, ()) if lo <= s < hi]
            for p in ps:
                key = (p, what, add)
                if key in seen or not lo <= p < hi:
                    continue
                seen.add(key)
                steps += 1
                if steps > 40000:
                    return None
                w = self.w(p)
                if what[0] == "r":
                    r = what[1]
                    if is_call(w):
                        if r <= 18 or r == 30:
                            return None
                        work.append((p, what, add))
                        continue
                    wr = set(() if is_bcond(w) or is_stop(w) else gp_written(w))
                    wb = writeback_base(w)
                    if wb is not None:
                        wr.add(wb)
                    if r not in wr:
                        work.append((p, what, add))
                        continue
                    v = adr_value(w, p)
                    ai = add_imm(w)
                    ls = ls_kind(w)
                    sl = self.slot_of(w)
                    if v is not None and w & 31 == r:
                        out.add(v + add)
                    elif ai and ai[3] and ai[0] == r:
                        work.append((p, ("r", ai[1]), add + ai[2]))
                    elif is_mov_reg(w) and w >> 31 and (w >> 16) & 31 != 31 and w & 31 == r:
                        work.append((p, ("r", (w >> 16) & 31), add))
                    elif ls and ls[1] and sl and sl[2] and ls[4] is None and w & 31 == r:
                        work.append((p, ("s", sl[0], sl[1]), add))
                    elif ls and ls[1] and sl and sl[2] and ls[4] is not None:
                        work.append((p, ("s", sl[0], sl[1] if w & 31 == r else sl[1] + 8), add))
                    else:
                        return None
                else:
                    _, b, o = what
                    st = store_slot(w)
                    if st and st[0] == b and st[3] and st[2] is None and st[1] == o:
                        work.append((p, ("r", w & 31), add))
                    elif st and st[0] == b and st[3] and st[2] is not None and o in (st[1], st[1] + 8):
                        work.append((p, ("r", w & 31 if o == st[1] else st[2]), add))
                    elif st and st[0] == b and not st[3] and st[1] <= o < st[1] + 16:
                        return None
                    else:
                        work.append((p, what, add))
        return out.pop() if len(out) == 1 else None

    def hoisted_addr(self, reg, fn, upto):
        found = set()
        a = fn
        while a < upto and a - fn < (1 << 20):
            w = self.w(a)
            ai = add_imm(w)
            if ai and ai[0] == reg:
                prev = self.w(a - 4)
                if (prev & 0x9F000000) == 0x90000000 and prev & 31 == ai[1]:
                    found.add(adr_value(prev, a - 4) + ai[2])
            a += 4
        return found.pop() if len(found) == 1 else None

    # ---- one br ----------------------------------------------------------------------------------------------------
    def analyse(self, site, fn, rng):
        w = self.w(site)
        if (w & 0xFFFFFC1F) != 0xD61F0000:
            return None
        r = (w >> 5) & 31
        d = self.find_def(r, site, 96)
        hops = 0
        while d and is_mov_reg(d[1]) and hops < 2:
            if (d[1] >> 16) & 31 == 31:
                break
            d = self.find_def((d[1] >> 16) & 31, d[0], 12)
            hops += 1
        if not d:
            return None
        a_add, aw = d
        if (aw & 0x7F200000) == 0x0B000000:   # add (shifted register)
            shift = (aw >> 10) & 63
        elif (aw & 0x7FE00000) == 0x0B200000:   # add (extended register)
            shift = (aw >> 10) & 7
        else:
            return None
        breg, ereg = (aw >> 5) & 31, (aw >> 16) & 31
        if breg == 31 or ereg == 31:
            return None
        ld = self.find_def(ereg, a_add, 24)
        k = ls_kind(ld[1]) if ld else None
        if not (k and k[1] and k[0] in ("reg", "named")):
            ld2 = self.find_def(breg, a_add, 12)
            k2 = ls_kind(ld2[1]) if ld2 else None
            if k2 and k2[1] and k2[0] in ("reg", "named") and (k2[2] < 4 or k2[3]):
                breg, ereg, ld, k = ereg, breg, ld2, k2
            else:
                return None
        a_ld, lw = ld
        if k[0] != "reg":
            return None   # (not indexed)
        treg, ireg = (lw >> 5) & 31, (lw >> 16) & 31
        if treg == 31 or ireg == 31:
            return None
        size, signed = k[2], k[3]
        if size == 8:
            return None   # (a table of pointers)
        table = self.resolve_addr(treg, a_ld)
        if table is None and rng is not None:
            table = self.reaching_addr(treg, a_ld, rng[0], rng[1])
        if table is None and fn is not None:
            table = self.hoisted_addr(treg, fn, a_ld)
        if table is None:
            return None
        bd = self.find_def(breg, a_add, 12)
        if breg == treg and bd and bd[0] < a_ld:
            base = table
        else:
            base = self.resolve_addr(breg, a_add)
            if base is None and rng is not None:
                base = self.reaching_addr(breg, a_add, rng[0], rng[1])
            if base is None:
                return None
        return dict(site=site, table=table, size=size, signed=signed, base=base, shift=shift,
                    bound=self.bound_of(ireg, a_ld))

    # ---- every br of a module --------------------------------------------------------------------------------------
    def referenced_data(self, lo, hi):
        """addresses outside the module's code that its code refers to (adr; adrp + the next instruction's add /
        load / store offset): each starts an object, so a table cannot run past the next one"""
        out = set()
        prev = None
        for a in range(lo, hi, 4):
            w = self.w(a)
            if (w & 0x9F000000) == 0x10000000:
                out.add(adr_value(w, a))
            if prev is not None and (w >> 5) & 31 == prev[1]:
                if (w & 0xFFC00000) == 0x91000000:
                    out.add(prev[0] + ((w >> 10) & 0xFFF))
                elif (w & 0x3B000000) == 0x39000000:
                    out.add(prev[0] + (((w >> 10) & 0xFFF) << (w >> 30)))
            prev = (adr_value(w, a), w & 31) if (w & 0x9F000000) == 0x90000000 else None
        return {x for x in out if x >= hi}

    def module_tables(self, lo, hi, entries):
        """{br: [targets]} for every br of the code [lo, hi) the rule reads, and {br: bound kind}"""
        starts = sorted(e for e in entries if lo <= e < hi)
        found = []
        for site in range(lo, hi, 4):
            if (self.w(site) & 0xFFFFFC1F) != 0xD61F0000:
                continue
            rng = self.range_of(site)
            if rng:
                fn = rng[0]
            else:
                i = bisect.bisect_right(starts, site) - 1
                fn = starts[i] if i >= 0 else None
            f = self.analyse(site, fn, rng)
            if f:
                f["fn"], f["rng"] = fn, rng
                found.append(f)
        objs = sorted(self.referenced_data(lo, hi) | {f["table"] for f in found})
        out, kinds = {}, {}
        for f in found:
            fmt = "<" + ({1: "b", 2: "h", 4: "i"}[f["size"]] if f["signed"] else {1: "B", 2: "H", 4: "I"}[f["size"]])
            i = bisect.bisect_right(objs, f["table"])
            nxt = objs[i] if i < len(objs) else None
            cap = None if nxt is None else -(-(nxt - f["table"]) // f["size"])
            if f["bound"]:
                n, kind = f["bound"]
                if cap is not None and n > cap and kind == "mask":
                    n, kind = cap, "next"
            elif cap is not None and cap <= 4096:
                n, kind = cap, "next"
            else:
                n, kind = 1024, "scan"
            fn = f["fn"] if f["fn"] is not None else f["site"]
            if f["rng"]:
                fn, end = f["rng"]
            else:
                j = bisect.bisect_right(starts, f["site"])
                end = starts[j] if j < len(starts) else hi
            targets = []
            for k in range(n):
                try:
                    raw = self.img.read(f["table"] + k * f["size"], f["size"])
                except ValueError:
                    break
                t = f["base"] + (struct.unpack(fmt, raw)[0] << f["shift"])
                ok = lo <= t < hi and t % 4 == 0 and abs(t - f["site"]) < (1 << 20)
                if ok and not (fn <= t < end) and kind in ("next", "scan"):
                    ok = False
                if not ok or (kind == "scan" and t < fn):
                    if kind in ("cmp", "mask"):
                        targets = None
                    break
                targets.append(t)
            if targets:
                out[f["site"]] = sorted(set(targets))
                kinds[f["site"]] = kind
        return out, kinds

    def all_tables(self, entries):
        out, kinds = {}, {}
        for lo, hi, _ in self.mods:
            o, k = self.module_tables(lo, hi, entries)
            out.update(o)
            kinds.update(k)
        return out, kinds


def v8_builtin_ranges(img, blob, layout):
    """(start, size) of each V8 embedded builtin from the snapshot's layout table (lift.py's v8_builtins)"""
    out, p, last = [], layout, -1
    while True:
        off, length = struct.unpack_from("<2I", img.mem, p - min(m.base for m in img.modules))
        if off <= last or not length or length > 0x100000:
            return out
        out.append((blob + off, length))
        last, p = off, p + 16


def tables(L, img, v8_blob=None, v8_layout=None):
    """({br: [targets]}, {br: bound kind}) of every br the rule can read"""
    v8 = v8_builtin_ranges(img, v8_blob, v8_layout) if v8_blob is not None else ()
    return Rule(img, L, v8).all_tables(set(L.entries) | set(getattr(L, "funcs", ())))


def select(rule, jt, walked, extent):
    """{br: targets} to seed: the rule's table where the discovery's (jt) lacks cases, except in a function where the
    discovery walked a br the rule reads but left it without a table (it stays indirect: main's V8 dispatcher)"""
    held = {extent(pc) for pc in rule if pc in walked and pc not in jt}
    return {pc: t for pc, t in rule.items() if extent(pc) not in held and not set(t) <= set(jt.get(pc, ()))}


def walked_brs(L, rule):
    """the rule's brs that the discovery's bodies hold"""
    return {pc for body, _ in L.funcs.values() for pc in body if pc in rule}


def write(path, tables):
    with open(path, "w", newline="\n") as o:
        o.write("# lifter/table_rule.py (AG_LIFT_ASM_TABLES): <br> <case targets> (game-derived: never in git)\n")
        for at in sorted(tables):
            o.write("%x %s\n" % (at, ",".join("%x" % t for t in sorted(tables[at]))))
