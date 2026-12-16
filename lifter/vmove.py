"""AG_LIFT_VMOVE=1 (codegen.py): NEON data moves as whole-register x86 moves.

suyu's C moves a vector register in pieces: LDR/STR Q as two 8-byte halves, EXT/DUP/INS/ZIP/TBL through byte arrays, some
results as a zeroed register plus a narrower write. x86 cannot forward two narrow stores to one wide load, so the next
16-byte use of that register waits until both are in the cache. Here every one of them writes the register once:
  - translate (by instruction word): EXT, DUP, INS, ZIP/UZP/TRN, REV, TBL/TBX, bitwise ops, FABS/FNEG/FMOV, LD1/ST1,
    LD2/ST2, LD3/LD4 of 32- and 64-bit elements, XTN, SHL/USHR/SSHR and the long shifts;
  - widen (by text, after a64_lift.widen_vstores): the zero-then-narrow-write shapes, FMUL .2S as one SSE multiply, and
    short lane loops unrolled, so their lanes stay in registers;
  - q_moves (by text, per function, after the address fold and the mark forms): LDR/LDP/STR/STP Q as one unaligned move.

Memory model: without LSE2 Arm makes a Q access two single-copy-atomic 8-byte halves in no order. A 16-byte x86 move of an
8-aligned address keeps each half whole (a line or page boundary falls between the halves) and x86 keeps moves in program
order, so nothing is weaker than on the console (tests/test_vmove.py runs it across lines and pages). A store marks both
pages it touches (A64_MARK(a, 16)), as before. x86-64 hosts only.
"""
import os
import re

import a64_lift
import a64emit
import rtgen

V = "c->vreg[%d]"


def on():
    return os.environ.get("AG_LIFT_VMOVE", "").strip().lower() not in ("", "0", "off", "false", "no")


# ---- by instruction word --------------------------------------------------------------------------------------------
def shuffle(d, n, m, idx, q, merge=False):
    """Vd = the bytes idx of Vn:Vm (0-15 Vn, 16-31 Vm), in the widest lanes that fit; q=0: 8 bytes and a zeroed top"""
    idx = list(idx) if q else list(idx[:8]) * 2
    for bits in (64, 32, 16, 8):
        k = bits // 8
        if all(idx[i] % k == 0 and idx[i:i + k] == list(range(idx[i], idx[i] + k)) for i in range(0, 16, k)):
            break
    s = "A64_VM_S%d(%s,%s,%s)" % (bits, V % n, V % m, ",".join(str(idx[i] // k) for i in range(0, 16, k)))
    return "{ a64_vm_st%s(%s,%s); }" % ("" if q and not merge else "w" if merge else "lo", V % d, s)


def _xr(n):
    return "0ULL" if n == 31 else "c->x[%d]" % n


def _lanes(imm5):
    """(element bytes, index) of DUP/INS's imm5; None: reserved"""
    for s in range(4):
        if imm5 >> s & 1:
            return 1 << s, imm5 >> (s + 1)
    return None


LOGIC = {(0, 0): "_mm_and_si128(%n,%m)", (0, 1): "_mm_andnot_si128(%m,%n)", (0, 2): "_mm_or_si128(%n,%m)",
         (0, 3): "_mm_or_si128(%n,A64_VM_NOT(%m))", (1, 0): "_mm_xor_si128(%n,%m)",
         (1, 1): "A64_VM_SEL(%d,%n,%m)", (1, 2): "A64_VM_SEL(%m,%n,%d)", (1, 3): "A64_VM_SEL(%m,%d,%n)"}


def _permute(w, q, rm, rn, rd):
    size, op = w >> 22 & 3, w >> 12 & 7
    if op & 3 == 0 or (size == 3 and not q):
        return None
    k, n = 1 << size, (16 if q else 8) >> size
    hi = op >> 2
    if op & 3 == 1:      # UZP
        e = [2 * i + hi for i in range(n)]
    elif op & 3 == 2:    # TRN
        e = [i + hi if not i & 1 else n + i - 1 + hi for i in range(n)]
    else:                # ZIP
        e = [(hi * n // 2 + i // 2) + (n if i & 1 else 0) for i in range(n)]
    by = 16 if q else 8  # (lanes past the first register's come from Vm, which starts at byte 16 of the pair)
    idx = [b + j if b < by else b - by + 16 + j for b in (x * k for x in e) for j in range(k)]
    return shuffle(rd, rn, rm, idx, q)


def _ldst_multi(w, q, rm, rn, rt):
    """LD1-LD4 / ST1-ST4 (multiple structures), no offset or post-indexed"""
    load, post, op, size = w >> 22 & 1, w >> 23 & 1, w >> 12 & 15, w >> 10 & 3
    regs, inter = {7: (1, 1), 10: (2, 1), 6: (3, 1), 2: (4, 1), 8: (2, 2), 4: (3, 3), 0: (4, 4)}.get(op, (0, 0))
    if not regs or (inter > 1 and (size == 3 and not q)) or (not post and rm):
        return None
    v = [(rt + i) & 31 for i in range(regs)]
    by = 16 if q else 8
    out = []
    if inter == 1:
        for i, r in enumerate(v):
            if load:
                out.append("recomp_ldp64(c,_a+%d,&c->vreg[%d][0],&c->vreg[%d][1]);" % (i * 16, r, r) if q else
                           "a64_vm_set64(%s,recomp_load64(c,_a+%d));" % (V % r, i * 8))
            else:
                out.append("recomp_stp64(c,_a+%d,c->vreg[%d][0],c->vreg[%d][1]);" % (i * 16, r, r) if q else
                           "recomp_store64(c,_a+%d,c->vreg[%d][0]);" % (i * 8, r))
    elif inter == 2 and q:
        n, b = 16 >> size, 8 << size
        if load:
            out = ["uint64_t _m[2][2]; recomp_ldp64(c,_a+0,&_m[0][0],&_m[0][1]); recomp_ldp64(c,_a+16,&_m[1][0],&_m[1][1]); "
                   "const __m128i _p=A64_VM_LD(_m[0]),_q=A64_VM_LD(_m[1]);"]
            out += ["a64_vm_st(%s,A64_VM_X%d(_p,_q,%s));" % (V % r, b, ",".join(str(2 * i + j) for i in range(n)))
                    for j, r in enumerate(v)]
        else:
            z = [",".join(str((h * n // 2 + i // 2) + (n if i & 1 else 0)) for i in range(n)) for h in (0, 1)]
            out = ["uint64_t _m[2][2]; a64_vm_st(_m[0],A64_VM_S%d(%s,%s,%s)); a64_vm_st(_m[1],A64_VM_S%d(%s,%s,%s)); "
                   "recomp_stp64(c,_a+0,_m[0][0],_m[0][1]); recomp_stp64(c,_a+16,_m[1][0],_m[1][1]);"
                   % (b, V % v[0], V % v[1], z[0], b, V % v[0], V % v[1], z[1])]
    elif load and size >= 2 and q:
        k, n = 1 << size, 16 >> size
        ld, mk = ("recomp_load32", "_mm_set_epi32(%s)") if size == 2 else ("recomp_load64", "_mm_set_epi64x(%s)")
        cast = "(int)" if size == 2 else "(long long)"
        out = ["const uint64_t %s;" % ",".join("_e%d=%s(c,_a+%d)" % (i, ld, i * k) for i in range(n * regs))]
        out += ["a64_vm_stw(%s,%s);" % (V % r, mk % ",".join("%s_e%d" % (cast, i * regs + j) for i in reversed(range(n))))
                for j, r in enumerate(v)]
    elif load and size == 2:   # (.2S)
        out = ["const uint64_t %s;" % ",".join("_e%d=recomp_load32(c,_a+%d)" % (i, i * 4) for i in range(2 * regs))]
        out += ["a64_vm_set64(%s,_e%d|_e%d<<32);" % (V % r, j, regs + j) for j, r in enumerate(v)]
    else:
        return None
    if post:
        out.append("c->x[%d]=_a+%s;" % (rn, "%dULL" % (regs * by) if rm == 31 else "c->x[%d]" % rm))
    return "{ uint64_t _a=c->x[%d]; %s }" % (rn, " ".join(out))


def _shift_imm(w, q, rn, rd, st):
    """SHL, USHR, SSHR (not .2D), USHLL, SSHLL of 16- to 64-bit results"""
    u, imm, op = w >> 29 & 1, w >> 16 & 127, w >> 11 & 31
    if imm < 8:
        return None
    s = imm.bit_length() - 4                                             # (source element: 8 << s bits)
    bits = 8 << s
    src = "A64_VM_LD(%s)" % (V % rn)
    if op == 20:                                                         # the long forms: s is the narrow side
        if s > 2:
            return None
        src = "_mm_srli_si128(%s,8)" % src if q else src
        return "{ a64_vm_st(%s,_mm_slli_epi%d(_mm_cvtep%s%d_epi%d(%s),%d)); }" % (
            V % rd, 2 * bits, "u" if u else "i", bits, 2 * bits, src, imm - bits)
    if s == 0 or (s == 3 and not q):
        return None
    if op == 10 and not u:
        return "{ %s(%s,_mm_slli_epi%d(%s,%d)); }" % (st, V % rd, bits, src, imm - bits)
    if op == 0 and (u or s < 3):
        return "{ %s(%s,_mm_sr%si_epi%d(%s,%d)); }" % (st, V % rd, "l" if u else "a", bits, src, 2 * bits - imm)
    return None


def emit(w):
    """the C of one instruction word; None: not one of these"""
    q, rm, rn, rd = w >> 30 & 1, w >> 16 & 31, w >> 5 & 31, w & 31
    st = "a64_vm_st" if q else "a64_vm_stlo"
    if w & 0xBFE08400 == 0x2E000000:                                     # EXT
        imm = w >> 11 & 15
        if not q and imm > 7:
            return None
        by = 16 if q else 8
        return shuffle(rd, rn, rm, [i if i < by else i - by + 16 for i in range(imm, imm + by)], q)
    if w & 0xBFE0FC00 in (0x0E000400, 0x0E000C00) or w & 0xFFE0FC00 in (0x5E000400, 0x4E001C00) or \
            w & 0xFFE08400 == 0x6E000400:
        lane = _lanes(rm)
        if lane is None:
            return None
        k, i = lane
        if w & 0xFFE08400 == 0x6E000400:                                 # INS Vd.T[i], Vn.T[j]
            src = (w >> 11 & 15) & ~(k - 1)
            idx = list(range(16))
            idx[i * k:i * k + k] = range(16 + src, 16 + src + k)
            return shuffle(rd, rd, rn, idx, 1, merge=True)
        if w & 0xFFE0FC00 == 0x4E001C00:                                 # INS Vd.T[i], Rn
            return "{ a64_vm_ins%d(%s,%d,%s); }" % (8 * k, V % rd, i, _xr(rn))
        if w & 0xFFE0FC00 == 0x5E000400:                                 # DUP / MOV (scalar)
            return "{ a64_vm_set64(%s,A64_VM_GET%d(%s,%d)); }" % (V % rd, 8 * k, V % rn, i)
        if k == 8 and not q:
            return None
        if w & 0xBFE0FC00 == 0x0E000400:                                 # DUP Vd.T, Vn.T[i]
            return shuffle(rd, rn, rn, [i * k + j % k for j in range(16)], q)
        return "{ a64_vm_st%s(%s,%s); }" % ("w" if q else "lo", V % rd, {                             # DUP Vd.T, Rn
            1: "_mm_set1_epi8((char)%s)", 2: "_mm_set1_epi16((short)%s)", 4: "_mm_set1_epi32((int)%s)",
            8: "_mm_set1_epi64x((long long)%s)"}[k] % _xr(rn))
    if w & 0xBF208C00 == 0x0E000800:                                     # UZP, TRN, ZIP
        return _permute(w, q, rm, rn, rd)
    if w & 0x9F20FC00 == 0x0E201C00:                                     # bitwise, three registers
        op = LOGIC[w >> 29 & 1, w >> 22 & 3]
        if (w >> 29 & 1, w >> 22 & 3) == (0, 2) and rn == rm:            # MOV
            op = "%n"
        for a, r in (("%n", rn), ("%m", rm), ("%d", rd)):
            op = op.replace(a, "A64_VM_LD(%s)" % (V % r))
        return "{ %s(%s,%s); }" % (st, V % rd, op)
    if w & 0xBFFFFC00 == 0x2E205800:                                     # NOT
        return "{ %s(%s,A64_VM_NOT(A64_VM_LD(%s))); }" % (st, V % rd, V % rn)
    if w & 0x9F3FEC00 == 0x0E200800:                                     # REV64, REV32, REV16
        u, o, size = w >> 29 & 1, w >> 12 & 1, w >> 22 & 3
        box = 8 >> (2 * o + u)
        k = 1 << size
        if u and o or k >= box:
            return None
        return shuffle(rd, rn, rn, [(b // box * box) + (box - k - b % box // k * k) + b % k for b in range(16)], q)
    if w & 0xBF3FFC00 == 0x0E212800 and w >> 22 & 3 < 3:                 # XTN, XTN2
        k = 1 << (w >> 22 & 3)
        idx = [2 * k * i + j for i in range(8 // k) for j in range(k)]
        return (shuffle(rd, rd, rn, list(range(8)) + [16 + i for i in idx], 1, merge=True) if q else
                shuffle(rd, rn, rn, idx, 0))
    if w & 0x9F800400 == 0x0F000400:                                     # shifts by an immediate
        return _shift_imm(w, q, rn, rd, st)
    if w & 0xBFE08C00 == 0x0E000000:                                     # TBL, TBX
        n = (w >> 13 & 3) + 1
        t = " ".join("_r=_mm_or_si128(_r,A64_VM_TBL(%s,_x,%d));" % (V % ((rn + i) & 31), 16 * i) for i in range(n))
        if w >> 12 & 1:
            t += " _r=A64_VM_SEL(A64_VM_PAST(_x,%d),A64_VM_LD(%s),_r);" % (16 * n, V % rd)
        return "{ const __m128i _x=A64_VM_LD(%s); __m128i _r=_mm_setzero_si128(); %s %s(%s,_r); }" % (V % rm, t, st, V % rd)
    if w & 0xBFBFFC00 in (0x0EA0F800, 0x2EA0F800):                       # FABS, FNEG (vector)
        d, neg = w >> 22 & 1, w >> 29 & 1
        if d and not q:
            return None
        k = ("_mm_set1_epi64x((long long)0x%016xULL)" % (1 << 63 if neg else (1 << 63) - 1) if d else
             "_mm_set1_epi32((int)0x%08xU)" % (1 << 31 if neg else (1 << 31) - 1))
        return "{ %s(%s,_mm_%s_si128(A64_VM_LD(%s),%s)); }" % (st, V % rd, "xor" if neg else "and", V % rn, k)
    if w & 0xFFBE7C00 == 0x1E204000 and w >> 15 & 3 < 3:                 # FMOV, FABS, FNEG (scalar)
        d, op = w >> 22 & 1, w >> 15 & 3
        sign = 1 << (63 if d else 31)
        v = "A64_VM_GET%d(%s,0)" % (64 if d else 32, V % rn)
        v += ["", "&0x%xULL" % (sign - 1), "^0x%xULL" % sign][op]
        return "{ a64_vm_set64(%s,%s); }" % (V % rd, v)
    if w & 0xFFFFFC00 == 0x1E270000:                                     # FMOV Sd, Wn
        return "{ a64_vm_set64(%s,(uint32_t)%s); }" % (V % rd, _xr(rn))
    if w & 0xFFFFFC00 == 0x9E670000:                                     # FMOV Dd, Xn
        return "{ a64_vm_set64(%s,%s); }" % (V % rd, _xr(rn))
    if w & 0xBF200000 == 0x0C000000:
        return _ldst_multi(w, q, rm, rn, rd)
    if w & 0xBFFFF000 == 0x0D40C000 or w & 0xBFE0F000 == 0x0DC0C000:     # LD1R
        size, post = w >> 10 & 3, w >> 23 & 1
        s = ("_mm_set1_epi8((char)", "_mm_set1_epi16((short)", "_mm_set1_epi32((int)", "_mm_set1_epi64x((long long)")[size]
        wb = " c->x[%d]=_a+%s;" % (rn, "%dULL" % (1 << size) if rm == 31 else "c->x[%d]" % rm) if post else ""
        return "{ uint64_t _a=c->x[%d]; a64_vm_st%s(%s,%srecomp_load%d(c,_a+0)));%s }" % (
            rn, "w" if q else "lo", V % rd, s, 8 << size, wb)
    return None


def install_translate():
    """a64emit.translate with emit's C for the words suyu translates and emit knows"""
    base = a64emit.translate

    def translate(pairs):
        pairs = list(pairs)
        texts, flags = base(pairs)
        for i, (_, w) in enumerate(pairs):
            if not flags[i]:
                t = emit(w)
                if t is not None:
                    texts[i] = t + "\n"
        return texts, flags
    a64emit.translate = translate


# ---- by text --------------------------------------------------------------------------------------------------------
_V = r"c->vreg\[(\d+)\]"
ZERO_THEN = re.compile(r"(?:a64_vset64\(" + _V + r",0\);|memset\(c->vreg\[(\d+)\],0,16\);) ?memcpy\((?:&c->vreg\[(\d+)\]\[0\]|"
                       r"\(uint8_t\*\)c->vreg\[(\d+)\]\+0|c->vreg\[(\d+)\]),(&?\w+),(2|4|8|16)\);")
ZERO_SET = re.compile(r"a64_vset64\(" + _V + r",0\); ?c->vreg\[\1\]\[0\]=(\w+);")
THEN_ZERO = re.compile(r"memcpy\(" + _V + r",(&?\w+),8\); ?c->vreg\[\1\]\[1\]=0;")
OP_ZERO = re.compile(_V + r"\[0\]([|&^])=(\w+); ?c->vreg\[\1\]\[1\]=0;")
OP_BOTH = re.compile(_V + r"\[0\]([|&^])=(\w+); ?c->vreg\[\1\]\[1\]\2=(\w+);")
TOP_HALF = re.compile(r"memcpy\(\(uint8_t\*\)" + _V + r"\+8,(_r),8\);")
LANE = re.compile(r"memcpy\(\(uint8_t\*\)" + _V + r"\+(\d+),&_v,([1248])\);")
LIT_Q = re.compile(r"\{ uint64_t _v=recomp_load64\(c,(\(g_module_base\+0x[0-9a-f]+ULL\))\); " + _V + r"\[0\]=_v; c->vreg\[\2\]\[1\]="
                   r"recomp_load64\(c,\1\+8\); \}")
FMUL2 = re.compile(r"\{uint32_t _n\[2\],_m\[2\],_d\[2\];memcpy\(_n," + _V + r",8\);memcpy\(_m," + _V + r",8\);"
                   r"for\(unsigned _j=0;_j<2;\+\+_j\)\{uint64_t _a=_n\[_j\],_b=_m\[_j\],_z=\(_a\^_b\)&0x80000000ULL,_v;\s*"
                   r"_v=a64_fpx_mul32_fma32\(c,_a,_b,_z\);\s*_d\[_j\]=\(uint32_t\)_v;\}memcpy\(" + _V + r",_d,8\);\s*"
                   r"c->vreg\[\3\]\[1\]=0;\s*\}")


# a lane loop left as it is: the chunks' -fno-unroll-loops keeps it, its lanes go to the stack one by one and come back as
# one 16-byte read (the same failed store forward); unrolled, they stay in registers. Only short bodies.
LANES = re.compile(r"(?<!\) )for ?\((?:int|unsigned) (_\w+) ?= ?0; ?\1 ?< ?(\d+); ?(?:\+\+\1|\1\+\+)\)")
LANES_MAX = 420   # (characters of one instruction's C)


def unroll(text):
    if "a64_vfcmp" in text or not LANES.search(text) or len(text) > LANES_MAX:
        return text
    return LANES.sub(lambda m: '_Pragma("clang loop unroll(full)") ' + m.group(0) if int(m.group(2)) <= 16 else m.group(0), text)


def widen(text):
    """the register writes widen_vstores leaves in two pieces"""
    if "c->vreg[" not in text:
        return text

    def zero_then(m):
        d = {g for g in m.groups()[:5] if g is not None}
        if len(d) != 1:
            return m.group(0)
        return ("a64_vst16(c->vreg[%s],%s);" % (d.pop(), m.group(6)) if m.group(7) == "16" else
                "a64_vset_lo(c->vreg[%s],%s,%s);" % (d.pop(), m.group(6), m.group(7)))
    text = ZERO_THEN.sub(zero_then, text)
    text = ZERO_SET.sub(r"a64_vset64(c->vreg[\1],\2);", text)
    text = THEN_ZERO.sub(r"a64_vset_lo(c->vreg[\1],\2,8);", text)
    text = OP_ZERO.sub(r"a64_vset64(c->vreg[\1],c->vreg[\1][0]\2\3);", text)
    text = OP_BOTH.sub(r"a64_vset128(c->vreg[\1],c->vreg[\1][0]\2\3,c->vreg[\1][1]\2\4);", text)
    text = TOP_HALF.sub(r"{ uint64_t _q; memcpy(&_q,\2,8); a64_vm_ins64(c->vreg[\1],1,_q); }", text)
    if len(LANE.findall(text)) == 1:
        text = LANE.sub(lambda m: "a64_vm_ins%d(c->vreg[%s],%d,_v);" % (
            8 * int(m.group(3)), m.group(1), int(m.group(2)) // int(m.group(3))), text)
    text = LIT_Q.sub(r"{ recomp_ldp64(c,\1,&c->vreg[\2][0],&c->vreg[\2][1]); }", text)
    return unroll(FMUL2.sub(r"a64_vm_mul32x2(c,c->vreg[\3],c->vreg[\1],c->vreg[\2],2);", text))


LDQ = re.compile(r"\brecomp_ldp64((?:_o)?)\(c,([^;{}]+?),&" + _V + r"\[0\],&c->vreg\[\3\]\[1\]\);")
STQ = re.compile(r"\brecomp_stp64((?:_sp)?(?:_o)?(?:_nm)?)\(c,([^;{}]+?)," + _V + r"\[0\],c->vreg\[\3\]\[1\]\);")


def q_moves(text):
    """LDR/LDP/STR/STP Q (and LD1/ST1, literals) as one 16-byte move; run after the address fold and the mark forms"""
    return STQ.sub(r"recomp_stq\1(c,\2,c->vreg[\3]);", LDQ.sub(r"recomp_ldq\1(c,\2,c->vreg[\3]);", text))


# ---- headers --------------------------------------------------------------------------------------------------------
Q_C = r"""
/* (afterglow lifter/vmove.py AG_LIFT_VMOVE) whole-register moves: a Q load or store is one unaligned 16-byte move */
#if defined(__SSE4_1__)
#if !defined(__x86_64__) && !defined(_M_X64)
#error "this lift was made with AG_LIFT_VMOVE=1: x86-64 hosts only"
#endif
#include <immintrin.h>
#define A64_VM_LD(p) _mm_loadu_si128((const __m128i *)(p))
A64_INLINE void a64_vm_st(uint64_t *d, __m128i x) { _mm_storeu_si128((__m128i *)d, x); }
/* (the empty asm keeps the compiler from narrowing a merged register back to a store of the new lane) */
A64_INLINE void a64_vm_stw(uint64_t *d, __m128i x) { __asm__("" : "+x"(x)); _mm_storeu_si128((__m128i *)d, x); }
A64_INLINE void a64_vm_stlo(uint64_t *d, __m128i x) { a64_vm_stw(d, _mm_move_epi64(x)); }
A64_INLINE void a64_vm_set64(uint64_t *d, uint64_t v) { a64_vm_stw(d, _mm_cvtsi64_si128((long long)v)); }
#define A64_VM_NOT(x) _mm_xor_si128((x), _mm_set1_epi32(-1))
#define A64_VM_SEL(k, a, b) _mm_or_si128(_mm_and_si128((k), (a)), _mm_andnot_si128((k), (b)))
#define A64_VM_X64(a, b, ...) ((__m128i)__builtin_shufflevector((__v2di)(a), (__v2di)(b), __VA_ARGS__))
#define A64_VM_X32(a, b, ...) ((__m128i)__builtin_shufflevector((__v4si)(a), (__v4si)(b), __VA_ARGS__))
#define A64_VM_X16(a, b, ...) ((__m128i)__builtin_shufflevector((__v8hi)(a), (__v8hi)(b), __VA_ARGS__))
#define A64_VM_X8(a, b, ...) ((__m128i)__builtin_shufflevector((__v16qi)(a), (__v16qi)(b), __VA_ARGS__))
#define A64_VM_S64(n, m, ...) A64_VM_X64(A64_VM_LD(n), A64_VM_LD(m), __VA_ARGS__)
#define A64_VM_S32(n, m, ...) A64_VM_X32(A64_VM_LD(n), A64_VM_LD(m), __VA_ARGS__)
#define A64_VM_S16(n, m, ...) A64_VM_X16(A64_VM_LD(n), A64_VM_LD(m), __VA_ARGS__)
#define A64_VM_S8(n, m, ...) A64_VM_X8(A64_VM_LD(n), A64_VM_LD(m), __VA_ARGS__)
#define A64_VM_GET64(n, i) ((n)[i])
#define A64_VM_GET32(n, i) ((uint64_t)(uint32_t)((n)[(i) >> 1] >> (((i) & 1) * 32)))
#define A64_VM_GET16(n, i) ((uint64_t)(uint16_t)((n)[(i) >> 2] >> (((i) & 3) * 16)))
#define A64_VM_GET8(n, i) ((uint64_t)(uint8_t)((n)[(i) >> 3] >> (((i) & 7) * 8)))
#define a64_vm_ins64(d, i, v) a64_vm_stw(d, _mm_insert_epi64(A64_VM_LD(d), (long long)(v), i))
#define a64_vm_ins32(d, i, v) a64_vm_stw(d, _mm_insert_epi32(A64_VM_LD(d), (int)(v), i))
#define a64_vm_ins16(d, i, v) a64_vm_stw(d, _mm_insert_epi16(A64_VM_LD(d), (int)(uint16_t)(v), i))
#define a64_vm_ins8(d, i, v) a64_vm_stw(d, _mm_insert_epi8(A64_VM_LD(d), (int)(uint8_t)(v), i))
/* one 16-byte table of TBL: the bytes whose index is in [at, at + 16), 0 elsewhere; PAST: indexes of no table (TBX) */
#define A64_VM_TBL(t, x, at) _mm_shuffle_epi8(A64_VM_LD(t), _mm_adds_epu8(_mm_sub_epi8((x), _mm_set1_epi8(at)), _mm_set1_epi8(0x70)))
#define A64_VM_PAST(x, n) _mm_cmpeq_epi8(_mm_max_epu8((x), _mm_set1_epi8(n)), (x))
A64_INLINE void recomp_ldq(GuestContext *c, uint64_t a, uint64_t *v) { (void)c; a64_vm_st(v, A64_VM_LD(A64_PTR(a))); }
A64_INLINE void recomp_stq_sp(GuestContext *c, uint64_t a, const uint64_t *v) { (void)c; a64_vm_st((uint64_t *)A64_PTR(a), A64_VM_LD(v)); }
A64_INLINE void recomp_stq(GuestContext *c, uint64_t a, const uint64_t *v) { recomp_stq_sp(c, a, v); A64_MARK(a, 16); }
#elif defined(A64_CHUNK)
#error "AG_LIFT_VMOVE=1 requires SSE4.1 (do not combine with AFTERGLOW_CHUNK_MARCH=none)"
#endif
"""
Q_FOLD_C = r"""#if defined(__SSE4_1__)
A64_INLINE void recomp_ldq_o(GuestContext *c, uint64_t b, int64_t o, uint64_t *v) { (void)c; a64_vm_st(v, A64_VM_LD(A64_PTR_O(b, o))); }
A64_INLINE void recomp_stq_sp_o(GuestContext *c, uint64_t b, int64_t o, const uint64_t *v) { (void)c; a64_vm_st((uint64_t *)A64_PTR_O(b, o), A64_VM_LD(v)); }
A64_INLINE void recomp_stq_o(GuestContext *c, uint64_t b, int64_t o, const uint64_t *v) { recomp_stq_sp_o(c, b, o, v); A64_MARK(A64_AT_O(b, o), 16); }
#endif
"""


def mul2_header():
    """a64_vm_mul32x2: a64_vfpx_mul32's test and fallback on two lanes (the upper two are 0 * 0, always kept)"""
    t = a64_lift.VFPX_MUL_HEADER
    for old, new, n in (("a64_vfpx_mul32", "a64_vm_mul32x2", 3), ("_mm_loadu_si128(", "_mm_loadl_epi64(", 2),
                        ("uint32_t a[4], b[4], r[4]; memcpy(a, n, 16); memcpy(b, m, 16);",
                         "uint32_t a[2], b[2], r[4] = {0}; memcpy(a, n, 8); memcpy(b, m, 8);", 1), ("j < 4", "j < 2", 1)):
        if t.count(old) != n:
            raise SystemExit("vmove: a64_lift.VFPX_MUL_HEADER changed (%r %d times): update lifter/vmove.py" % (old, t.count(old)))
        t = t.replace(old, new)
    return t


def install(fold):
    """the translate wrapper, the text rules and the headers; codegen.localize_regs calls q_moves"""
    install_translate()
    base_widen, base_header = a64_lift.widen_vstores, a64_lift.fpx_header
    a64_lift.widen_vstores = lambda text: widen(base_widen(text))

    def fpx_header(used, *a, **kw):
        h = base_header(used, *a, **kw)
        return h + mul2_header() if ("mul32", "fma32", 2, 3) in used else h
    a64_lift.fpx_header = fpx_header
    rtgen.SUBST["a64.h"].append((rtgen.POLL_DECL, rtgen.POLL_DECL + Q_C + (Q_FOLD_C if fold else "")))
