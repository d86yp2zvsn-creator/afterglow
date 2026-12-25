"""a64-kit lifter: AArch64 code image -> C.

Model (ppc-kit's, see ppc-kit/lifter/ppc_lift.py)
  * Every guest function becomes `void f_XXXXXXXX(Ctx *restrict c)`. A "function" is an entry address plus
    everything reachable from it without crossing another entry. Any address can be an entry and running from it
    is exactly the original behaviour, so extra entries only cost code size. Branches and fallthrough into another
    entry become tail calls.
  * B/B.cond/CBZ/TBZ = goto; BL = C call (LR written first); BLR = A64_ICALL (a64_icall with a cache per site);
    RET = C return.
  * BR: a recovered jump table becomes a switch on the target address; any other BR is an indirect tail call
    (A64_IJUMP). PLT stubs (adrp x16 / ldr x17 / add x16 / br x17) are resolved through the already-relocated
    GOT, so a call to one calls its target directly.
  * Every other instruction is translated by suyu's emitter (a64emit), which writes C against the context.
  * SVC calls a64_svc; BRK, HLT and anything the emitter cannot translate stop the thread through a64_trap.

Input (image): .entries (set), .hooks {addr: c_name}, .word(addr), .in_code(addr), optional .names {addr: str}.
Output: <out>/code_NNN.c, <out>/a64_table.c, <out>/a64_hooks.c, <out>/a64_fpx.h, <out>/functions.txt
"""
import bisect
import os
import re
import struct
import sys
from collections import Counter

import a64emit

COND = ["(c->z)", "(!c->z)", "(c->c)", "(!c->c)", "(c->n)", "(!c->n)", "(c->v)", "(!c->v)",
        "(c->c && !c->z)", "(!(c->c && !c->z))", "(c->n == c->v)", "(c->n != c->v)",
        "((c->n == c->v) && !c->z)", "(!((c->n == c->v) && !c->z))", "(1)", "(1)"]
CHUNK_BYTES = 24 << 20


def _knob(name):
    return os.environ.get(name, "").strip().lower() not in ("", "0", "off", "no")


def bitops_on():
    """AG_LIFT_BITOPS: RBIT/REV/CLZ/CLS as host intrinsics and the RBIT->CLZ fusion (default off)"""
    return _knob("AG_LIFT_BITOPS")


def fpx_slow_on():
    """AG_LIFT_FPX_SLOW: the scalar fallback behind the a64_vfpx_* guards out of line (default off)"""
    return _knob("AG_LIFT_FPX_SLOW")


def ordered_loads_on():
    """AG_LIFT_ORDERED_LOADS: LDAR/STLR as host acquire/release atomics, and a compiler fence at the backward branch
    of a loop with a guest load and no call, so the load cannot be hoisted out of a spin wait (default off)"""
    return _knob("AG_LIFT_ORDERED_LOADS")


# (AG_LIFT_ORDERED_LOADS) a guest load in an instruction's C: the recomp_load* family, the pair and exclusive forms,
# and the acquire loads the same knob emits.
LOAD_TEXT = re.compile(r"recomp_load\d|recomp_ldp\d|recomp_ldxr|recomp_ldxp|a64_ldar")
CALL_KINDS = ("bl", "blr", "svc")   # (a loop with one of these cannot have its loads hoisted: no fence needed)
FENCE = "__atomic_signal_fence(__ATOMIC_SEQ_CST);"


def vint_on():
    """AG_LIFT_VINT: NEON integer ADD/SUB/MUL as one SSE op per vector (default off)"""
    return _knob("AG_LIFT_VINT")


def vfma_on():
    """AG_LIFT_VFMA: same-register FMLA/FMLS .2S/.4S as one SSE fused multiply-add (default off)"""
    return _knob("AG_LIFT_VFMA")


def vdiv_on():
    """AG_LIFT_VFDIV: FDIV .2S/.4S as one SSE divide (default off)"""
    return _knob("AG_LIFT_VFDIV")


def vsimd2_on():
    """AG_LIFT_VSIMD2: TBL/TBX/EXT/ZIP/UZP/TRN, integer compares, bit select and 32-bit cvt on SSSE3/SSE4 (default off)"""
    return _knob("AG_LIFT_VSIMD2")


def vsimd3_on():
    """AG_LIFT_VSIMD3: integer ABS/NEG/SMAX/SMIN/UMAX/UMIN on SSE (default off)"""
    return _knob("AG_LIFT_VSIMD3")


def sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def classify(w, pc):
    """(kind, ...) for control flow and specials; ("op",) for everything the emitter translates."""
    if (w & 0x7C000000) == 0x14000000:
        return ("bl" if w & 0x80000000 else "b", pc + 4 * sx(w & 0x3FFFFFF, 26))
    if (w & 0xFF000010) == 0x54000000:
        return ("bcond", pc + 4 * sx((w >> 5) & 0x7FFFF, 19), w & 15)
    if (w & 0x7E000000) == 0x34000000:
        return ("cbz", pc + 4 * sx((w >> 5) & 0x7FFFF, 19), w & 31, w >> 31, (w >> 24) & 1)
    if (w & 0x7E000000) == 0x36000000:
        return ("tbz", pc + 4 * sx((w >> 5) & 0x3FFF, 14), w & 31, ((w >> 31) << 5) | ((w >> 19) & 31), (w >> 24) & 1)
    if (w & 0xFFFFFC1F) == 0xD61F0000:
        return ("br", (w >> 5) & 31)
    if (w & 0xFFFFFC1F) == 0xD63F0000:
        return ("blr", (w >> 5) & 31)
    if (w & 0xFFFFFC1F) == 0xD65F0000:
        return ("ret", (w >> 5) & 31)
    if (w & 0xFFE0001F) == 0xD4000001:
        return ("svc", (w >> 5) & 0xFFFF)
    if (w & 0xFFE0001F) in (0xD4200000, 0xD4400000):
        return ("trap",)
    if (w & 0xFFFFF0FF) == 0xD50330DF:
        return ("isb",)
    if (w & 0xFFFFFFE0) == 0xD50B7520:
        return ("ic",)
    return ("op",)


def pc_relative(w):
    return (w & 0x1F000000) == 0x10000000 or (w & 0x3B000000) == 0x18000000


def acquire_release(w):
    """("ld" | "st", bits) for LDAR / STLR (size 00-11), else None. suyu emits them as a plain recomp_load / store, so
    this is the only place the instruction's ordering can be told apart (a64_lift.emit_function, AG_LIFT_ORDERED_LOADS)."""
    if (w & 0x3F000000) != 0x08000000 or not w & 0x00800000 or w & 0x00200000 or ((w >> 10) & 31) != 31:
        return None   # (not the o2=1, o1=0, Rt2=31 load/store-exclusive row that holds LDAR / STLR)
    return ("ld" if w & 0x00400000 else "st", 8 << (w >> 30))


# suyu's FPX1 guard around every FP lane op: native fast path, exact integer body as the fallback. Inline at every
# site it is most of the IR of FP-heavy functions (87k guards in TOTK's physics chunk, clang -O1 ran for >10 minutes
# on 20 functions), so each guard becomes one call of a helper per (fast op, exact op) pair, written to a64_fpx.h.
FPX_GUARD = re.compile(r"\{if\(RECOMP_FPX_OPEN\(c\)&&RECOMP_LIKELY\(recomp_fpx_(\w+)\(([^;]*?),RECOMP_FPX_FZ\(c\),"
                       r"&(\w+)\)\)\)\{RECOMP_FPX_PROBE\(\d+\);\}else\{RECOMP_FPX_PROBE\(\d+\);(\w+)=recomp_fpe_(\w+)"
                       r"\(c,([^;]*?)\);\}\}")


def outline_fpx(text, used):
    def sub(m):
        fast, fast_args, out, out2, exact, exact_args = m.groups()
        nf, ne = fast_args.count(",") + 1, exact_args.count(",") + 1
        if out != out2 or exact_args.split(",")[:nf] != fast_args.split(","):
            return m.group(0)
        used.add((fast, exact, nf, ne))
        return "%s=a64_fpx_%s_%s(c,%s);" % (out, fast, exact, exact_args)
    return FPX_GUARD.sub(sub, text) if "RECOMP_FPX_OPEN" in text else text


# Straight 2- and 4-lane NEON FADD / FSUB and 4-lane FMUL (.2S / .4S) become one SSE op with the scalar fast path's
# exactness tests on every lane (a64_vfpx_* in a64_fpx.h); when a lane needs the exact body, one out-of-line call runs
# each lane's helper as before. They were one helper call per lane (TOTK: ~124k such ops, ~500k of its 690k FP calls).
VFPX_ADD = re.compile(r"\{ uint32_t _n\[4\],_m\[4\],_r\[4\]=\{0\};memcpy\(_n,c->vreg\[(\d+)\],16\);memcpy\(_m,c->vreg\[(\d+)\],16\);\s*"
                      r"((?:\{uint64_t _a=_n\[\d\],_b=_m\[\d\],_v=0;_v=a64_fpx_(?:add32_add32|sub32_sub32)\(c,_a,_b\);"
                      r"_r\[\d\]=\(uint32_t\)_v;\}\s*)+)memcpy\(c->vreg\[(\d+)\],_r,16\);\}")
VFPX_LANE = re.compile(r"_a=_n\[(\d)\],_b=_m\[(\d)\],_v=0;_v=a64_fpx_(add32_add32|sub32_sub32)\(c,_a,_b\);_r\[(\d)\]")
VFPX_MUL = re.compile(r"\{uint32_t _n\[4\],_m\[4\],_d\[4\];memcpy\(_n,c->vreg\[(\d+)\],16\);memcpy\(_m,c->vreg\[(\d+)\],16\);"
                      r"for\(unsigned _j=0;_j<4;\+\+_j\)\{uint64_t _a=_n\[_j\],_b=_m\[_j\],_z=\(_a\^_b\)&0x80000000ULL,_v;\s*"
                      r"_v=a64_fpx_mul32_fma32\(c,_a,_b,_z\);\s*_d\[_j\]=\(uint32_t\)_v;\}memcpy\(c->vreg\[(\d+)\],_d,16\);\s*\}")


# Vector float compares (FCMGE / FCMGT / FCMEQ, .2S / .4S) were exact integer code per lane (NaN and FZ checks, FPSR
# flags): one SSE compare when no lane is a NaN (and, under FZ, none is subnormal), the exact block otherwise.
VFCMP = re.compile(r"\{ uint32_t _n\[4\],_m\[4\],_r\[4\]=\{0\}; memcpy\(_n,c->vreg\[(\d+)\],16\); memcpy\(_m,c->vreg\[(\d+)\],16\); "
                   r"for\(int _i=0;_i<([24]);_i\+\+\) \{ uint64_t _a=_n\[_i\],_b=_m\[_i\],_v=0; const uint64_t _sign=0x80000000ULL,"
                   r"_exp=0x7f800000ULL,_frac=0x7fffffULL,_quiet=0x400000ULL; .*?"
                   r"if\(_an\|\|_bn\) \{ if\([^;]*\) c->fpsr\|=1; \} else \{ int _eq=_a==_b\|\|!\(\(_a\|_b\)&~_sign\); "
                   r"int _gt=!_eq&&\(\(\(_a\^_b\)&_sign\)\?!\(_a&_sign\):\(\(_a&_sign\)\?_a<_b:_a>_b\)\); \(void\)_gt; \(void\)_eq; "
                   r"if\((_eq\|\|_gt|_gt|_eq)\) _v=~\(uint64_t\)0; \} _r\[_i\]=\(uint32_t\)_v; \} memcpy\(c->vreg\[(\d+)\],_r,16\); \}")
VFCMP_OP = {"_eq||_gt": 0, "_gt": 1, "_eq": 2}
# ...and against zero (FCMxx #0.0): one source, the other operand the constant 0 (on either side)
VFCMPZ = re.compile(r"\{ uint32_t _n\[4\],_r\[4\]=\{0\}; memcpy\(_n,c->vreg\[(\d+)\],16\); "
                    r"for\(int _i=0;_i<([24]);_i\+\+\) \{ uint64_t (_a=0,_b=_n\[_i\]|_a=_n\[_i\],_b=0),_v=0; const uint64_t _sign=0x80000000ULL,"
                    r"_exp=0x7f800000ULL,_frac=0x7fffffULL,_quiet=0x400000ULL; .*?"
                    r"if\(_an\|\|_bn\) \{ if\([^;]*\) c->fpsr\|=1; \} else \{ int _eq=_a==_b\|\|!\(\(_a\|_b\)&~_sign\); "
                    r"int _gt=!_eq&&\(\(\(_a\^_b\)&_sign\)\?!\(_a&_sign\):\(\(_a&_sign\)\?_a<_b:_a>_b\)\); \(void\)_gt; \(void\)_eq; "
                    r"if\((_eq\|\|_gt|_gt|_eq)\) _v=~\(uint64_t\)0; \} _r\[_i\]=\(uint32_t\)_v; \} memcpy\(c->vreg\[(\d+)\],_r,16\); \}")


# FMIN/FMAX (.2S / .4S): the emitter unrolls each lane into the exact integer body (FZ flush, NaN selection, the +/-0
# rule and the DN test, ~4 branches a lane). vectorize_fminmax swaps a whole block for one SSE min/max when no lane is
# a NaN (IOC/selection), no lane is a subnormal under FZ (IDC) and no lane is a +/-0 tie (SSE returns its second
# operand, the ARM rule does not); otherwise the exact block stays. A64_NO_VFMIN=1 at lift time: off.
VFMINMAX_LANE = re.compile(
    r"\{ uint64_t _a=_n\[(\d)\],_b=_m\[(\d)\],_v; const uint64_t _sign=0x80000000ULL,_exp=0x7f800000ULL,"
    r"_frac=0x7fffffULL,_quiet=0x400000ULL;\s*"
    r"if\(c->fpcr & \(1ULL<<24\)\) \{ if\(!\(_a&_exp\)&&\(_a&_frac\)\) \{ _a&=_sign; c->fpsr\|=128; \} "
    r"if\(!\(_b&_exp\)&&\(_b&_frac\)\) \{ _b&=_sign; c->fpsr\|=128; \} \}\s*"
    r"\{ int _an=\(_a&_exp\)==_exp&&\(_a&_frac\), _bn=\(_b&_exp\)==_exp&&\(_b&_frac\); "
    r"int _as=_an&&!\(_a&_quiet\),_bs=_bn&&!\(_b&_quiet\); if\(_as\|\|_bs\) \{ c->fpsr\|=1; "
    r"_v=\(_as\?_a:_b\)\|_quiet; \}\s*"
    r"else if\(_an\|\|_bn\) _v=\(_an\?_a:_b\)\|_quiet; else if\(!\(\(_a\|_b\)&~_sign\)\) _v=(\(_a\|_b\)|\(_a&_b\)); "
    r"else \{ int _less=\(\(_a\^_b\)&_sign\)\?!!\(_a&_sign\): \(\(_a&_sign\)\?_a>_b:_a<_b\); "
    r"_v=(\(_less\?_a:_b\)|\(_less\?_b:_a\)); \}\s*"
    r"if\(\(c->fpcr&\(1ULL<<25\)\)&&\(\(_v&_exp\)==_exp\)&&\(_v&_frac\)\) \{ _v=_exp\|_quiet; \} "
    r"_r\[(\d)\]=\(uint32_t\)_v; \} \}")
VFMINMAX = re.compile(
    r"\{ uint32_t _n\[4\],_m\[4\],_r\[4\]=\{0\}; memcpy\(_n,c->vreg\[(?P<rn>\d+)\],16\); memcpy\(_m,c->vreg\[(?P<rm>\d+)\],16\);\s*"
    r"(?P<body>(?:" + VFMINMAX_LANE.pattern + r"\s*)+)"
    r"memcpy\(c->vreg\[(?P<rd>\d+)\],_r,16\); \}")

# FADDP (.2S / .4S): two scalar adds per 64-bit half, an add32_add32 call a lane. One horizontal add each when every pair
# would have taken the scalar fast path. A64_NO_VFADDP=1 at lift time: off.
VFADDP_LANE = re.compile(r"\{uint64_t _a=(?P<src>_n|_m)\[(\d)\],_b=(?P=src)\[(\d)\],_v=0;"
                         r"_v=a64_fpx_add32_add32\(c,_a,_b\);_r\[(\d)\]=\(uint32_t\)_v;\}")
VFADDP = re.compile(
    r"\{ uint32_t _n\[4\],_m\[4\],_r\[4\]=\{0\};memcpy\(_n,c->vreg\[(?P<rn>\d+)\],16\);memcpy\(_m,c->vreg\[(?P<rm>\d+)\],16\);\s*"
    r"(?P<body>(?:" + VFADDP_LANE.pattern + r"\s*)+)"
    r"memcpy\(c->vreg\[(?P<rd>\d+)\],_r,16\);\}")

# FMUL / FMLA by indexed element (.2S / .4S): one broadcast lane from another register, a scalar loop over the lanes.
# One SSE multiply (or fused multiply-add) per lane through a64_vfpx_mul32_lane / a64_vfpx_fma32; a lane that needs the
# scalar fast path's FZ/flag handling runs the loop's original call. A64_NO_VFBYEL=1 at lift time: off.
VFBYEL = re.compile(
    r"\{ uint32_t _a\[(?P<k>[24])\],_r\[(?P=k)\],_m; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],(?P<sz>16|8)\); "
    r"memcpy\(&_m,\(const uint8_t\*\)c->vreg\[(?P<rm>\d+)\]\+(?P<off>\d+),4\); memcpy\(_r,c->vreg\[(?P<rd0>\d+)\],(?P<sz2>16|8)\);"
    r"for\(int _i=0;_i<(?P<k2>[24]);\+\+_i\)\{uint64_t _n=_a\[_i\],_z0=_r\[_i\];\{uint64_t _a=_n,_b=_m,_z=_z0,_v;"
    r"(?P<zline>_z=\(_a\^_b\)&0x80000000ULL;)?"
    r"_v=a64_fpx_(?P<fast>mul32|fma32)_fma32\(c,_a,_b,_z\);_r\[_i\]=\(uint32_t\)_v;\}\}"
    r"c->vreg\[(?P<rd1>\d+)\]\[0\]=0; c->vreg\[(?P<rd2>\d+)\]\[1\]=0; memcpy\(c->vreg\[(?P<rd3>\d+)\],_r,(?P<sz3>16|8)\); \}")

# NEON integer ADD/SUB/MUL (.8B/.16B/.4H/.8H/.2S/.4S/.2D) are exact wrapping loops: one SSE2 op each, no fallback.
# VINTX matches suyu's ADD/SUB and MUL blocks; A64_NO_VINT=1 or AG_LIFT_VINT off leaves them as emitted.
VINTX = re.compile(
    r"\{ uint(?P<tb>\d+)_t _a\[(?P<ne>\d+)\],_b\[(?P=ne)\],_r\[(?P=ne)\]; "
    r"memcpy\(_a,c->vreg\[(?P<rn>\d+)\],(?P<vb>16|8)\); "
    r"memcpy\(_b,c->vreg\[(?P<rm>\d+)\],(?P=vb)\); "
    r"for\(int _i=0;_i<(?P=ne);_i\+\+\) _r\[_i\]=\(uint(?P<tb2>\d+)_t\)\(_a\[_i\](?P<op>[+\-*])_b\[_i\]\); "
    r"memcpy\(c->vreg\[(?P<rd>\d+)\],_r,(?P=vb)\); "
    r"(?:c->vreg\[(?P<rd2>\d+)\]\[1\]=0; )?\}")

# FMLA/FMLS by register (.2S/.4S): the per-lane a64_fpx_fma32_fma32 loop becomes one SSE FMA (fnmadd for the FMLS
# sign flip) with the scalar helper's per-lane keep test; a rejected lane runs the scalar loop out of line.
VFPX_FMA_REG = re.compile(
    r"\{uint32_t _n\[(?P<ne>[24])\],_m\[(?P=ne)\],_d\[(?P=ne)\];"
    r"memcpy\(_n,c->vreg\[(?P<rn>\d+)\],(?P<vb>16|8)\);"
    r"memcpy\(_m,c->vreg\[(?P<rm>\d+)\],(?P=vb)\);"
    r"memcpy\(_d,c->vreg\[(?P<rd>\d+)\],(?P=vb)\);"
    r"for\(unsigned _j=0;_j<(?P=ne);\+\+_j\)\{uint64_t _a=_n\[_j\],_b=_m\[_j\],_z=_d\[_j\],_v;\s*"
    r"(?P<sign>_a\^=0x80000000ULL;\s*)?"
    r"_v=a64_fpx_fma32_fma32\(c,_a,_b,_z\);\s*"
    r"_d\[_j\]=\(uint32_t\)_v;\}memcpy\(c->vreg\[(?P<rd2>\d+)\],_d,(?P=vb)\);\s*"
    r"(?P<zline>c->vreg\[(?P<rd3>\d+)\]\[1\]=0;)?\s*\}")

# FDIV by register (.2S/.4S): the per-lane a64_fpx_div32_div32 loop becomes one SSE divide with the scalar helper's
# per-lane keep test (RECOMP_FPX_KEEPDIV32 / FZ operands); a rejected lane runs the scalar loop out of line.
VFPX_DIV_REG = re.compile(
    r"\{uint32_t _n\[(?P<ne>[24])\],_m\[(?P=ne)\],_d\[(?P=ne)\];"
    r"memcpy\(_n,c->vreg\[(?P<rn>\d+)\],(?P<vb>16|8)\);"
    r"memcpy\(_m,c->vreg\[(?P<rm>\d+)\],(?P=vb)\);"
    r"for\(unsigned _j=0;_j<(?P=ne);\+\+_j\)\{uint64_t _a=_n\[_j\],_b=_m\[_j\],_v;\s*"
    r"_v=a64_fpx_div32_div32\(c,_a,_b\);\s*"
    r"_d\[_j\]=\(uint32_t\)_v;\}memcpy\(c->vreg\[(?P<rd>\d+)\],_d,(?P=vb)\);\s*"
    r"(?P<zline>c->vreg\[(?P<rd2>\d+)\]\[1\]=0;)?\s*\}")


def vectorize_fminmax(text, vfpx, slow):
    if text.count("_quiet=0x400000ULL") < 2 or "_r[4]={0}; memcpy(_n,c->vreg[" not in text:
        return text

    def sub(m):
        body = m.group("body")
        lanes = VFMINMAX_LANE.findall(body)
        if len(lanes) not in (2, 4) or VFMINMAX_LANE.sub("", body).strip():
            return m.group(0)
        kinds = {(z, l) for _, _, z, l, _ in lanes}
        if len(kinds) != 1:
            return m.group(0)
        kind = kinds.pop()
        if kind not in (("(_a|_b)", "(_less?_a:_b)"), ("(_a&_b)", "(_less?_b:_a)")):
            return m.group(0)
        if any(not (int(a) == int(b) == int(r) == i) for i, (a, b, _, _, r) in enumerate(lanes)):
            return m.group(0)
        vfpx.add("vfminmax")
        is_max = 1 if kind[0] == "(_a&_b)" else 0
        call = "a64_vfpx_minmax(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,%d)" % (
            m.group("rd"), m.group("rn"), m.group("rm"), len(lanes), is_max)
        if fpx_slow_on():
            # (AG_LIFT_FPX_SLOW: the exact per-lane block out of line, once per lane count and min/max)
            name = "a64_vfpx_minmax_slow%d%s" % (len(lanes), "max" if is_max else "")
            slow[name] = ("Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m",
                          "{ uint32_t _n[4],_m[4],_r[4]={0}; memcpy(_n,n,16); memcpy(_m,m,16);" +
                          body + "memcpy(d,_r,16); }")
            return "if (!%s) %s(c,c->vreg[%s],c->vreg[%s],c->vreg[%s]);" % (
                call, name, m.group("rd"), m.group("rn"), m.group("rm"))
        return "if (!%s) %s" % (call, m.group(0))
    return VFMINMAX.sub(sub, text)


def vectorize_addp(text, vfpx, slow):
    if "a64_fpx_add32_add32(c,_a,_b)" not in text or "memcpy(_n,c->vreg[" not in text:
        return text

    def sub(m):
        body = m.group("body")
        lanes = VFADDP_LANE.findall(body)
        if len(lanes) not in (2, 4) or VFADDP_LANE.sub("", body).strip():
            return m.group(0)
        want = [("_n", 0), ("_n", 2), ("_m", 0), ("_m", 2)] if len(lanes) == 4 else [("_n", 0), ("_m", 0)]
        if any((src, int(a)) != want[i] or int(b) != int(a) + 1 or int(r) != i
               for i, (src, a, b, r) in enumerate(lanes)):
            return m.group(0)
        vfpx.add("vfaddp")
        call = "a64_vfpx_addp32(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d)" % (
            m.group("rd"), m.group("rn"), m.group("rm"), len(lanes))
        if fpx_slow_on():
            # (AG_LIFT_FPX_SLOW: the exact per-lane block out of line, once per lane count)
            name = "a64_vfpx_addp32_slow%d" % len(lanes)
            slow[name] = ("Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m",
                          "{ uint32_t _n[4],_m[4],_r[4]={0};memcpy(_n,n,16);memcpy(_m,m,16);" +
                          body + "memcpy(d,_r,16);}")
            return "if (!%s) %s(c,c->vreg[%s],c->vreg[%s],c->vreg[%s]);" % (
                call, name, m.group("rd"), m.group("rn"), m.group("rm"))
        return "if (!%s) %s" % (call, m.group(0))
    return VFADDP.sub(sub, text)


def vectorize_byel(text, vfpx, slow):
    if "a64_fpx_mul32_fma32(c,_a,_b,_z)" not in text and "a64_fpx_fma32_fma32(c,_a,_b,_z)" not in text:
        return text

    def sub(m):
        k = int(m.group("k"))
        off = int(m.group("off"))
        if int(m.group("k2")) != k or not (m.group("sz") == m.group("sz2") == m.group("sz3") == str(
                16 if k == 4 else 8)) or not (m.group("rd0") == m.group("rd1") == m.group("rd2") == m.group("rd3")) \
                or off % 4 or off + 4 > 16:
            return m.group(0)
        fast = m.group("fast")
        if (fast == "mul32") != (m.group("zline") is not None):
            return m.group(0)
        kind = "mul32_lane" if fast == "mul32" else "fma32"
        vfpx.add("vfmul32_lane" if fast == "mul32" else "vffma32")
        call = "a64_vfpx_%s(c,c->vreg[%s],c->vreg[%s],(const uint8_t*)c->vreg[%s]+%d,%d)" % (
            kind, m.group("rd0"), m.group("rn"), m.group("rm"), off, k)
        if fpx_slow_on():
            # (AG_LIFT_FPX_SLOW: the exact scalar loop out of line, once per op and lane count)
            name = "a64_vfpx_%s_slow%d" % (kind, k)
            slow[name] = ("Ctx *c, uint64_t *d, const uint64_t *n, const void *mb",
                          ("{ uint32_t _a[%d],_r[%d],_m; memcpy(_a,n,%d); memcpy(&_m,mb,4); memcpy(_r,d,%d);"
                           "for(int _i=0;_i<%d;++_i){uint64_t _n=_a[_i],_z0=_r[_i];{uint64_t _a=_n,_b=_m,_z=_z0,_v;%s"
                           "_v=a64_fpx_%s_fma32(c,_a,_b,_z);_r[_i]=(uint32_t)_v;}}"
                           "d[0]=0; d[1]=0; memcpy(d,_r,%d); }") % (
                              k, k, 4 * k, 4 * k, k, m.group("zline") or "", fast, 4 * k))
            return "if (!%s) %s(c,c->vreg[%s],c->vreg[%s],(const uint8_t*)c->vreg[%s]+%d);" % (
                call, name, m.group("rd0"), m.group("rn"), m.group("rm"), off)
        return "if (!%s) %s" % (call, m.group(0))
    return VFBYEL.sub(sub, text)


def vectorize_vint(text, vint):
    """NEON integer ADD/SUB/MUL as one exact SSE2 op (no fallback: wrapping arithmetic is bit-identical)."""
    if not vint_on() or os.environ.get("A64_NO_VINT") or "_r[_i]=" not in text:
        return text

    def sub(m):
        tb, tb2 = int(m.group("tb")), int(m.group("tb2"))
        op, ne, vb = m.group("op"), int(m.group("ne")), int(m.group("vb"))
        if tb != tb2 or op not in "+-*" or ne * (tb // 8) != vb:
            return m.group(0)
        # (.2D MUL is not one of suyu's emitted forms; a lone 64-bit lane has nothing to gain)
        if op == "*" and tb == 64:
            return m.group(0)
        if vb == 8 and tb == 64:
            return m.group(0)
        if vb == 16 and m.group("rd2") is not None:
            return m.group(0)
        if vb == 8 and m.group("rd2") != m.group("rd"):
            return m.group(0)
        name = {"+": "add", "-": "sub", "*": "mul"}[op] + str(tb)
        vint.add("vint")
        return "a64_vintx_%s(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d);" % (
            name, m.group("rd"), m.group("rn"), m.group("rm"), vb)
    return VINTX.sub(sub, text)


def vectorize_vfma_reg(text, vfpx):
    """Same-register FMLA/FMLS .2S/.4S as one SSE FMA; a rejected lane runs the scalar loop out of line."""
    if not vfma_on() or os.environ.get("A64_NO_VFPX") or os.environ.get("A64_NO_VFMA") \
            or "a64_fpx_fma32_fma32(c,_a,_b,_z)" not in text:
        return text

    def sub(m):
        ne, vb = int(m.group("ne")), int(m.group("vb"))
        if ne * 4 != vb or m.group("rd") != m.group("rd2"):
            return m.group(0)
        if vb == 16 and m.group("zline") is not None:
            return m.group(0)
        if vb == 8 and (m.group("zline") is None or m.group("rd3") != m.group("rd")):
            return m.group(0)
        fmls = 1 if m.group("sign") else 0
        vfpx.add("vfmls32_reg" if fmls else "vffma32_reg")
        return "a64_vfpx_fma32_reg(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,%d);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), vb, fmls)
    return VFPX_FMA_REG.sub(sub, text)


def vectorize_vdiv(text, vfpx):
    """FDIV .2S/.4S as one SSE divide; a rejected lane runs the scalar loop out of line."""
    if not vdiv_on() or os.environ.get("A64_NO_VFPX") or os.environ.get("A64_NO_VFDIV") \
            or "a64_fpx_div32_div32(c,_a,_b)" not in text:
        return text

    def sub(m):
        ne, vb = int(m.group("ne")), int(m.group("vb"))
        if ne * 4 != vb:
            return m.group(0)
        if vb == 16 and m.group("zline") is not None:
            return m.group(0)
        if vb == 8 and (m.group("zline") is None or m.group("rd2") != m.group("rd")):
            return m.group(0)
        vfpx.add("vfdiv32")
        return "a64_vfpx_div32(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), vb)
    return VFPX_DIV_REG.sub(sub, text)


# W23 VSIMD2 (AG_LIFT_VSIMD2=1 at lift time): TBL/TBX, EXT, ZIP/UZP/TRN, integer compares, BIT/BIF/BSL and 32-bit
# SCVTF/UCVTF/FCVTZS are scalar per-lane loops; the helpers below turn each into SSSE3/SSE4. The table lookup masks
# indices 16 and above (TBL zero, TBX keeps the destination), the conversions keep the scalar helper for NaN,
# saturation or any non-default FPCR.
VSIMD2_TBL = re.compile(
    r"\{ uint8_t _t\[(?P<tlen>16|32|48|64)\],_x\[16\],_r\[16\]; "
    r"(?P<copies>(?:memcpy\(_t\+\d+,c->vreg\[\d+\],16\); ?)+)"
    r"memcpy\(_x,c->vreg\[(?P<rm>\d+)\],16\); "
    r"(?P<init>memcpy\(_r,c->vreg\[(?P<rd0>\d+)\],16\); )?"
    r"for\(int _i=0;_i<16;_i\+\+\)\{ unsigned _k=_x\[_i\]; if\(_k<(?P<lim>16|32|48|64)U\) _r\[_i\]=_t\[_k\]; "
    r"(?:else _r\[_i\]=0; )?\} c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; "
    r"memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD2_EXT = re.compile(
    r"\{ uint8_t _a\[16\],_b\[16\],_r\[16\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); "
    r"memcpy\(_b,c->vreg\[(?P<rm>\d+)\],16\); for\(int _i=0;_i<16;_i\+\+\)\{ int _k=_i\+(?P<imm>\d+); "
    r"_r\[_i\] = \(_k<16\) \? _a\[_k\] : _b\[_k-16\]; \} c->vreg\[(?P<rd>\d+)\]\[0\]=0; "
    r"c->vreg\[(?P=rd)\]\[1\]=0; memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD2_EXT8 = re.compile(
    r"\{ uint8_t _a\[8\],_b\[8\],_r\[8\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],8\); "
    r"memcpy\(_b,c->vreg\[(?P<rm>\d+)\],8\); for\(int _i=0;_i<8;_i\+\+\)\{ int _k=_i\+(?P<imm>\d+); "
    r"_r\[_i\] = \(_k<8\) \? _a\[_k\] : _b\[_k-8\]; \} c->vreg\[(?P<rd>\d+)\]\[0\]=0; "
    r"c->vreg\[(?P=rd)\]\[1\]=0; memcpy\(c->vreg\[(?P=rd)\],_r,8\); \}")
VSIMD2_ZIP = re.compile(
    r"\{ (?P<ty>uint(?:8|16|32|64)_t) _a\[(?P<n>16|8|4|2)\],_b\[(?P=n)\],_r\[(?P=n)\]; "
    r"memcpy\(_a,c->vreg\[(?P<rn>\d+)\],(?P<bytes>16|8)\); memcpy\(_b,c->vreg\[(?P<rm>\d+)\],(?P=bytes)\); "
    r"for\(int _i=0;_i<(?P<half>8|4|2|1);_i\+\+\)\{ _r\[2\*_i\]=_a\[(?P<off>0|8|4|2|1)\+_i\]; "
    r"_r\[2\*_i\+1\]=_b\[(?P=off)\+_i\]; \} c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; "
    r"memcpy\(c->vreg\[(?P=rd)\],_r,(?P=bytes)\); \}")
VSIMD2_UZP = re.compile(
    r"\{ (?P<ty>uint(?:8|16|32|64)_t) _a\[(?P<n>16|8|4|2)\],_b\[(?P=n)\],_r\[(?P=n)\]; "
    r"memcpy\(_a,c->vreg\[(?P<rn>\d+)\],(?P<bytes>16|8)\); memcpy\(_b,c->vreg\[(?P<rm>\d+)\],(?P=bytes)\); "
    r"for\(int _i=0;_i<(?P<half>8|4|2|1);_i\+\+\)\{ _r\[_i\]=_a\[2\*_i\+(?P<off>0|1)\]; "
    r"_r\[(?P=half)\+_i\]=_b\[2\*_i\+(?P=off)\]; \} c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; "
    r"memcpy\(c->vreg\[(?P=rd)\],_r,(?P=bytes)\); \}")
VSIMD2_TRN = re.compile(
    r"\{ (?P<ty>uint(?:8|16|32|64)_t) _a\[(?P<n>16|8|4|2)\],_b\[(?P=n)\],_r\[(?P=n)\]; "
    r"memcpy\(_a,c->vreg\[(?P<rn>\d+)\],(?P<bytes>16|8)\); memcpy\(_b,c->vreg\[(?P<rm>\d+)\],(?P=bytes)\); "
    r"for\(int _i=0;_i<(?P<half>8|4|2|1);_i\+\+\)\{ _r\[2\*_i\]=_a\[2\*_i\+(?P<off>0|1)\]; "
    r"_r\[2\*_i\+1\]=_b\[2\*_i\+(?P=off)\]; \} c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; "
    r"memcpy\(c->vreg\[(?P=rd)\],_r,(?P=bytes)\); \}")
VSIMD2_CMPS = re.compile(
    r"\{ (?P<ty>int(?:8|16|32|64)_t) _a\[(?P<n>16|8|4|2)\],_b\[(?P=n)\]; (?P<oty>uint(?:8|16|32|64)_t) "
    r"_r\[(?P=n)\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); memcpy\(_b,c->vreg\[(?P<rm>\d+)\],16\); "
    r"for\(int _i=0;_i<(?P=n);_i\+\+\) _r\[_i\]=\(_a\[_i\](?P<op>>=|>)_b\[_i\]\)\?\("
    r"(?P<oty2>uint(?:8|16|32|64)_t)\)~\((?P=oty2)\)0:0; memset\(c->vreg\[(?P<rd>\d+)\],0,16\); "
    r"memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD2_CMPU = re.compile(
    r"\{ (?P<ty>uint(?:8|16|32|64)_t) _a\[(?P<n>16|8|4|2)\],_b\[(?P=n)\]; (?P<oty>uint(?:8|16|32|64)_t) "
    r"_r\[(?P=n)\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); memcpy\(_b,c->vreg\[(?P<rm>\d+)\],16\); "
    r"for\(int _i=0;_i<(?P=n);_i\+\+\) _r\[_i\]=\(_a\[_i\](?P<op>>=|>)_b\[_i\]\)\?\("
    r"(?P<oty2>uint(?:8|16|32|64)_t)\)~\((?P=oty2)\)0:0; memset\(c->vreg\[(?P<rd>\d+)\],0,16\); "
    r"memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD2_CMEQ = re.compile(
    r"\{ uint(?P<bits>8|16|32|64)_t _a\[(?P<n>16|8|4|2)\],_b\[(?P=n)\],_r\[(?P=n)\]; "
    r"memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); memcpy\(_b,c->vreg\[(?P<rm>\d+)\],16\); "
    r"for\(int _i=0;_i<(?P=n);_i\+\+\) _r\[_i\]=\(_a\[_i\]==_b\[_i\]\)\?\(uint(?P=bits)_t\)"
    r"~\(uint(?P=bits)_t\)0:\(uint(?P=bits)_t\)0; c->vreg\[(?P<rd>\d+)\]\[0\]=0; "
    r"c->vreg\[(?P=rd)\]\[1\]=0; memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD2_BIT = re.compile(
    r"\{ c->vreg\[(?P<rd>\d+)\]\[0\] = \(c->vreg\[(?P=rd)\]\[0\] & ~c->vreg\[(?P<rm>\d+)\]\[0\]\) \| "
    r"\(c->vreg\[(?P<rn>\d+)\]\[0\] & c->vreg\[(?P=rm)\]\[0\]\); c->vreg\[(?P=rd)\]\[1\] = "
    r"\(c->vreg\[(?P=rd)\]\[1\] & ~c->vreg\[(?P=rm)\]\[1\]\) \| \(c->vreg\[(?P=rn)\]\[1\] & "
    r"c->vreg\[(?P=rm)\]\[1\]\); \}")
VSIMD2_BIF = re.compile(
    r"\{ c->vreg\[(?P<rd>\d+)\]\[0\] = \(c->vreg\[(?P=rd)\]\[0\] & c->vreg\[(?P<rm>\d+)\]\[0\]\) \| "
    r"\(c->vreg\[(?P<rn>\d+)\]\[0\] & ~c->vreg\[(?P=rm)\]\[0\]\); c->vreg\[(?P=rd)\]\[1\] = "
    r"\(c->vreg\[(?P=rd)\]\[1\] & c->vreg\[(?P=rm)\]\[1\]\) \| \(c->vreg\[(?P=rn)\]\[1\] & "
    r"~c->vreg\[(?P=rm)\]\[1\]\); \}")
VSIMD2_BSL = re.compile(
    r"\{ c->vreg\[(?P<rd>\d+)\]\[0\] = \(c->vreg\[(?P=rd)\]\[0\] & c->vreg\[(?P<rn>\d+)\]\[0\]\) \| "
    r"\(~c->vreg\[(?P=rd)\]\[0\] & c->vreg\[(?P<rm>\d+)\]\[0\]\); c->vreg\[(?P=rd)\]\[1\] = "
    r"\(c->vreg\[(?P=rd)\]\[1\] & c->vreg\[(?P=rn)\]\[1\]\) \| \(~c->vreg\[(?P=rd)\]\[1\] & "
    r"c->vreg\[(?P=rm)\]\[1\]\); \}")
VSIMD2_CVT = re.compile(
    r"\{ uint32_t _a\[4\],_r\[4\]=\{0\}; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); "
    r"for\(int _i=0;_i<(?P<lanes>4|2);_i\+\+\) _r\[_i\]=\(uint32_t\)recomp_(?P<how>fixed_to_fp|fp_to_int)"
    r"\(_a\[_i\],32,32,(?P<a1>0|1),(?P<a2>0|1|3),c->fpcr,&c->fpsr\); memcpy\(c->vreg\[(?P<rd>\d+)\],_r,16\); \}")

_ty_bits = {"uint8_t": 8, "uint16_t": 16, "uint32_t": 32, "uint64_t": 64, "int8_t": 8, "int16_t": 16,
            "int32_t": 32, "int64_t": 64}


def _perm_width(m):
    bits = _ty_bits[m.group("ty")]
    n = int(m.group("n"))
    if n * bits != 128 or int(m.group("bytes")) != 16 or int(m.group("half")) != n // 2:
        return None
    return bits


def vectorize_vsimd2(text, used):
    if not vsimd2_on() or os.environ.get("A64_NO_VSIMD2"):
        return text

    def tbl(m):
        copies = re.findall(r"memcpy\(_t\+(\d+),c->vreg\[(\d+)\],16\)", m.group("copies"))
        n = len(copies)
        if not n or int(m.group("tlen")) != 16 * n or int(m.group("lim")) != 16 * n:
            return m.group(0)
        rn = int(copies[0][1])
        if any(int(o) != 16 * i or int(r) != rn + i for i, (o, r) in enumerate(copies)):
            return m.group(0)
        if m.group("rd0") and m.group("rd0") != m.group("rd"):
            return m.group(0)
        used.add("vsimd2")
        return "a64_vsimd2_tbl(c,c->vreg[%s],c->vreg[%d],c->vreg[%s],%d,%d);" % (
            m.group("rd"), rn, m.group("rm"), n, 1 if m.group("init") else 0)

    def ext(m):
        if m.group("rn") == m.group("rm"):
            return m.group(0)
        used.add("vsimd2")
        return "a64_vsimd2_ext(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%s);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), m.group("imm"))

    def ext8(m):
        if m.group("rn") == m.group("rm"):
            return m.group(0)
        used.add("vsimd2")
        return "a64_vsimd2_ext8(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%s);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), m.group("imm"))

    def perm(op):
        def sub(m):
            bits = _perm_width(m)
            if bits is None:
                return m.group(0)
            high = 1 if m.group("off") not in ("0",) else 0
            used.add("vsimd2")
            return "a64_vsimd2_permute(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,%d);" % (
                m.group("rd"), m.group("rn"), m.group("rm"), bits, op + high)
        return sub

    def cmps(m):
        bits = _ty_bits[m.group("ty")]
        if bits * int(m.group("n")) != 128:
            return m.group(0)
        used.add("vsimd2")
        return "a64_vsimd2_cmp(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,%d);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), bits, 0 if m.group("op") == ">=" else 1)

    def cmpu(m):
        bits = _ty_bits[m.group("ty")]
        if bits * int(m.group("n")) != 128:
            return m.group(0)
        used.add("vsimd2")
        return "a64_vsimd2_cmp(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,%d);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), bits, 4 if m.group("op") == ">=" else 3)

    def cmeq(m):
        bits = int(m.group("bits"))
        if bits * int(m.group("n")) != 128:
            return m.group(0)
        used.add("vsimd2")
        return "a64_vsimd2_cmp(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,2);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), bits)

    def bitsel(op):
        def sub(m):
            used.add("vsimd2")
            return "a64_vsimd2_bitsel(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d);" % (
                m.group("rd"), m.group("rn"), m.group("rm"), op)
        return sub

    def cvt(m):
        used.add("vsimd2")
        how, a1, a2 = m.group("how"), m.group("a1"), m.group("a2")
        kind = 0 if (how == "fixed_to_fp" and a2 == "1") else 1 if how == "fixed_to_fp" else \
            3 if a1 == "0" else 2
        return "a64_vsimd2_cvt(c,c->vreg[%s],c->vreg[%s],%s,%d);" % (
            m.group("rd"), m.group("rn"), m.group("lanes"), kind)

    text = VSIMD2_TBL.sub(tbl, text)
    text = VSIMD2_EXT.sub(ext, text)
    text = VSIMD2_EXT8.sub(ext8, text)
    text = VSIMD2_ZIP.sub(perm(0), text)
    text = VSIMD2_UZP.sub(perm(2), text)
    text = VSIMD2_TRN.sub(perm(4), text)
    text = VSIMD2_CMPS.sub(cmps, text)
    text = VSIMD2_CMPU.sub(cmpu, text)
    text = VSIMD2_CMEQ.sub(cmeq, text)
    text = VSIMD2_BIT.sub(bitsel(0), text)
    text = VSIMD2_BIF.sub(bitsel(1), text)
    text = VSIMD2_BSL.sub(bitsel(2), text)
    return VSIMD2_CVT.sub(cvt, text)


VSIMD2_HEADER = r"""
/* ---- W23 VSIMD2 (AG_LIFT_VSIMD2 in a64_lift.py): TBL/TBX, EXT, ZIP/UZP/TRN, integer compares, BIT/BIF/BSL and
   32-bit SCVTF/UCVTF/FCVTZS on SSSE3/SSE4; a scalar path keeps the same result off x86-64 or without SSE4. ---- */
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__) && defined(__SSE4_1__) && defined(__SSE4_2__)
#define A64_VSIMD2_HOST 1
#include <immintrin.h>
#else
#define A64_VSIMD2_HOST 0
#endif
static inline __attribute__((always_inline)) void a64_vsimd2_tbl(Ctx *c, uint64_t *d, const uint64_t *t,
                                                                  const uint64_t *x, int len, int tbx) {
    (void)c;
#if A64_VSIMD2_HOST
    const __m128i idx = _mm_loadu_si128((const __m128i *)x);
    __m128i r = tbx ? _mm_loadu_si128((const __m128i *)d) : _mm_setzero_si128();
    for (int j = 0; j < len; j++) {
        const __m128i mask = _mm_cmpeq_epi8(_mm_and_si128(idx, _mm_set1_epi8((char)0xF0)),
                                           _mm_set1_epi8((char)(16 * j)));
        const __m128i v = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(t + 2 * j)), idx);
        r = _mm_or_si128(_mm_andnot_si128(mask, r), _mm_and_si128(mask, v));
    }
    _mm_storeu_si128((__m128i *)d, r);
#else
    const uint8_t *tt = (const uint8_t *)t, *xx = (const uint8_t *)x;
    uint8_t rr[16]; memcpy(rr, d, 16);
    for (int i = 0; i < 16; i++) {
        unsigned k = xx[i];
        if (k < (unsigned)(16 * len)) rr[i] = tt[k];
        else if (!tbx) rr[i] = 0;
    }
    memcpy(d, rr, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd2_ext(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                  const uint64_t *b, int imm) {
    (void)c;
#if A64_VSIMD2_HOST
    __m128i va, vb; memcpy(&va, a, 16); memcpy(&vb, b, 16); __asm__ __volatile__("" ::: "memory");
    uint8_t ma[16], mb[16];
    for (int i = 0; i < 16; i++) {
        const int k = i + imm;
        ma[i] = k < 16 ? (uint8_t)k : 0x80;
        mb[i] = k < 16 ? 0x80 : (uint8_t)(k - 16);
    }
    const __m128i r = _mm_or_si128(_mm_shuffle_epi8(va, _mm_loadu_si128((const __m128i *)ma)),
                                   _mm_shuffle_epi8(vb, _mm_loadu_si128((const __m128i *)mb)));
    _mm_storeu_si128((__m128i *)d, r);
#else
    const uint8_t *aa = (const uint8_t *)a, *bb = (const uint8_t *)b; uint8_t rr[16];
    for (int i = 0; i < 16; i++) { int k = i + imm; rr[i] = k < 16 ? aa[k] : bb[k - 16]; }
    memcpy(d, rr, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd2_ext8(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                   const uint64_t *b, int imm) {
    (void)c;
#if A64_VSIMD2_HOST
    __m128i va, vb; memcpy(&va, a, 16); memcpy(&vb, b, 16); __asm__ __volatile__("" ::: "memory");
    uint8_t ma[16], mb[16];
    memset(ma, 0x80, 16); memset(mb, 0x80, 16);
    for (int i = 0; i < 8; i++) {
        const int k = i + imm;
        ma[i] = k < 8 ? (uint8_t)k : 0x80;
        mb[i] = k < 8 ? 0x80 : (uint8_t)(k - 8);
    }
    const __m128i r = _mm_or_si128(_mm_shuffle_epi8(va, _mm_loadu_si128((const __m128i *)ma)),
                                   _mm_shuffle_epi8(vb, _mm_loadu_si128((const __m128i *)mb)));
    memset(d, 0, 16); memcpy(d, &r, 8);
#else
    const uint8_t *aa = (const uint8_t *)a, *bb = (const uint8_t *)b; uint8_t rr[8];
    for (int i = 0; i < 8; i++) { int k = i + imm; rr[i] = k < 8 ? aa[k] : bb[k - 8]; }
    memset(d, 0, 16); memcpy(d, rr, 8);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd2_permute(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                      const uint64_t *b, int width, int op) {
    (void)c;
#if A64_VSIMD2_HOST
    __m128i va, vb; memcpy(&va, a, 16); memcpy(&vb, b, 16); __asm__ __volatile__("" ::: "memory");
    const int by = width / 8, n = 16 / by, half = n / 2, high = op & 1;
    uint8_t ma[16], mb[16];
    memset(ma, 0x80, 16); memset(mb, 0x80, 16);
    for (int e = 0; e < n; e++) {
        int src, s;
        if (op < 2) { src = e & 1; s = (e >> 1) + high * half; }
        else if (op < 4) { src = e >= half; s = 2 * (e % half) + high; }
        else { src = e & 1; s = 2 * (e >> 1) + high; }
        for (int k = 0; k < by; k++) {
            if (!src) ma[e * by + k] = (uint8_t)(s * by + k);
            else mb[e * by + k] = (uint8_t)(s * by + k);
        }
    }
    const __m128i r = _mm_or_si128(_mm_shuffle_epi8(va, _mm_loadu_si128((const __m128i *)ma)),
                                   _mm_shuffle_epi8(vb, _mm_loadu_si128((const __m128i *)mb)));
    _mm_storeu_si128((__m128i *)d, r);
#else
    const int by = width / 8, n = 16 / by, half = n / 2, high = op & 1;
    const uint8_t *aa = (const uint8_t *)a, *bb = (const uint8_t *)b; uint8_t rr[16];
    for (int e = 0; e < n; e++) {
        int src, s;
        if (op < 2) { src = e & 1; s = (e >> 1) + high * half; }
        else if (op < 4) { src = e >= half; s = 2 * (e % half) + high; }
        else { src = e & 1; s = 2 * (e >> 1) + high; }
        memcpy(rr + e * by, (src ? bb : aa) + s * by, by);
    }
    memcpy(d, rr, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd2_cmp(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                 const uint64_t *b, int width, int op) {
    (void)c;
#if A64_VSIMD2_HOST
    __m128i va, vb; memcpy(&va, a, 16); memcpy(&vb, b, 16); __asm__ __volatile__("" ::: "memory");
    const __m128i ones = _mm_set1_epi32(-1);
    __m128i r;
    if (width == 8) {
        const __m128i s = _mm_set1_epi8((char)0x80);
        if (op == 0) r = _mm_xor_si128(_mm_cmpgt_epi8(vb, va), ones);
        else if (op == 1) r = _mm_cmpgt_epi8(va, vb);
        else if (op == 2) r = _mm_cmpeq_epi8(va, vb);
        else if (op == 3) r = _mm_cmpgt_epi8(_mm_xor_si128(va, s), _mm_xor_si128(vb, s));
        else r = _mm_xor_si128(_mm_cmpgt_epi8(_mm_xor_si128(vb, s), _mm_xor_si128(va, s)), ones);
    } else if (width == 16) {
        const __m128i s = _mm_set1_epi16((short)0x8000);
        if (op == 0) r = _mm_xor_si128(_mm_cmpgt_epi16(vb, va), ones);
        else if (op == 1) r = _mm_cmpgt_epi16(va, vb);
        else if (op == 2) r = _mm_cmpeq_epi16(va, vb);
        else if (op == 3) r = _mm_cmpgt_epi16(_mm_xor_si128(va, s), _mm_xor_si128(vb, s));
        else r = _mm_xor_si128(_mm_cmpgt_epi16(_mm_xor_si128(vb, s), _mm_xor_si128(va, s)), ones);
    } else if (width == 32) {
        const __m128i s = _mm_set1_epi32((int)0x80000000u);
        if (op == 0) r = _mm_xor_si128(_mm_cmpgt_epi32(vb, va), ones);
        else if (op == 1) r = _mm_cmpgt_epi32(va, vb);
        else if (op == 2) r = _mm_cmpeq_epi32(va, vb);
        else if (op == 3) r = _mm_cmpgt_epi32(_mm_xor_si128(va, s), _mm_xor_si128(vb, s));
        else r = _mm_xor_si128(_mm_cmpgt_epi32(_mm_xor_si128(vb, s), _mm_xor_si128(va, s)), ones);
    } else {
        const __m128i s = _mm_set1_epi64x((long long)0x8000000000000000ULL);
        if (op == 0) r = _mm_xor_si128(_mm_cmpgt_epi64(vb, va), ones);
        else if (op == 1) r = _mm_cmpgt_epi64(va, vb);
        else if (op == 2) r = _mm_cmpeq_epi64(va, vb);
        else if (op == 3) r = _mm_cmpgt_epi64(_mm_xor_si128(va, s), _mm_xor_si128(vb, s));
        else r = _mm_xor_si128(_mm_cmpgt_epi64(_mm_xor_si128(vb, s), _mm_xor_si128(va, s)), ones);
    }
    _mm_storeu_si128((__m128i *)d, r);
#else
    const int by = width / 8, n = 16 / by;
    const uint8_t *aa = (const uint8_t *)a, *bb = (const uint8_t *)b; uint8_t rr[16];
    for (int i = 0; i < n; i++) {
        uint64_t x = 0, y = 0; memcpy(&x, aa + i * by, by); memcpy(&y, bb + i * by, by);
        int t;
        if (width == 64) {
            if (op == 0) t = (int64_t)x >= (int64_t)y; else if (op == 1) t = (int64_t)x > (int64_t)y;
            else if (op == 2) t = x == y; else if (op == 3) t = x > y; else t = x >= y;
        } else {
            const uint64_t sign = (uint64_t)1 << (width - 1);
            const int64_t sx = (int64_t)(x ^ sign) - (int64_t)sign, sy = (int64_t)(y ^ sign) - (int64_t)sign;
            if (op == 0) t = sx >= sy; else if (op == 1) t = sx > sy; else if (op == 2) t = x == y;
            else if (op == 3) t = x > y; else t = x >= y;
        }
        memset(rr + i * by, t ? 0xFF : 0, by);
    }
    memcpy(d, rr, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd2_bitsel(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                    const uint64_t *m, int op) {
    (void)c;
#if A64_VSIMD2_HOST
    const __m128i vd = _mm_loadu_si128((const __m128i *)d), va = _mm_loadu_si128((const __m128i *)a),
                  vm = _mm_loadu_si128((const __m128i *)m);
    __m128i r;
    if (op == 0) r = _mm_or_si128(_mm_andnot_si128(vm, vd), _mm_and_si128(va, vm));
    else if (op == 1) r = _mm_or_si128(_mm_and_si128(vd, vm), _mm_andnot_si128(vm, va));
    else r = _mm_or_si128(_mm_and_si128(vd, va), _mm_andnot_si128(vd, vm));
    _mm_storeu_si128((__m128i *)d, r);
#else
    uint64_t dd[2], aa[2], mm[2]; memcpy(dd, d, 16); memcpy(aa, a, 16); memcpy(mm, m, 16);
    for (int i = 0; i < 2; i++)
        dd[i] = op == 0 ? (dd[i] & ~mm[i]) | (aa[i] & mm[i]) :
                op == 1 ? (dd[i] & mm[i]) | (aa[i] & ~mm[i]) : (dd[i] & aa[i]) | (~dd[i] & mm[i]);
    memcpy(d, dd, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd2_cvt(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                 int lanes, int kind) {
#if A64_VSIMD2_HOST
    if (c->fpcr == 0 && kind == 2) {
        const int used = (1 << lanes) - 1;
        __m128i ai; memcpy(&ai, a, 16);
        const __m128 f = _mm_castsi128_ps(ai);
        const __m128 lo = _mm_set1_ps(-2147483648.0f), hi = _mm_set1_ps(2147483648.0f);
        const __m128 rng = _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(f, lo), _mm_cmplt_ps(f, hi)), _mm_cmpord_ps(f, f));
        if ((_mm_movemask_ps(rng) & used) != used) goto scalar;
        __m128i r = _mm_cvttps_epi32(f);
        if ((_mm_movemask_ps(_mm_and_ps(_mm_cmpeq_ps(_mm_cvtepi32_ps(r), f), rng)) & used) != used) goto scalar;
        if (lanes == 2) r = _mm_and_si128(r, _mm_set_epi64x(0, -1));
        _mm_storeu_si128((__m128i *)d, r);
        return;
    }
scalar:
#endif
    {
        uint32_t in[4], out[4] = {0};
        memcpy(in, a, 16);
        for (int i = 0; i < lanes; i++)
            out[i] = kind == 0 ? (uint32_t)recomp_fixed_to_fp(in[i], 32, 32, 0, 1, c->fpcr, &c->fpsr) :
                     kind == 1 ? (uint32_t)recomp_fixed_to_fp(in[i], 32, 32, 0, 0, c->fpcr, &c->fpsr) :
                     kind == 2 ? (uint32_t)recomp_fp_to_int(in[i], 32, 32, 1, 3, c->fpcr, &c->fpsr) :
                                 (uint32_t)recomp_fp_to_int(in[i], 32, 32, 0, 3, c->fpcr, &c->fpsr);
        memcpy(d, out, 16);
    }
}
"""


# W24 VSIMD3 (AG_LIFT_VSIMD3=1): vector bitwise, FABS/FNEG, integer ABS/NEG and signed/unsigned SMAX/SMIN/UMAX/UMIN.
VSIMD3_BIT = re.compile(
    r"\{ c->vreg\[(?P<rd>\d+)\]\[0\]=c->vreg\[(?P<rn>\d+)\]\[0\](?P<op>&~|\|~|&|\||\^)c->vreg\[(?P<rm>\d+)\]\[0\]; "
    r"c->vreg\[(?P=rd)\]\[1\]=c->vreg\[(?P=rn)\]\[1\](?P=op)c->vreg\[(?P=rm)\]\[1\]; \}")
VSIMD3_NOT = re.compile(
    r"\{ uint8_t _a\[16\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); for\(int _i=0;_i<16;_i\+\+\) "
    r"_a\[_i\]=\(uint8_t\)~_a\[_i\]; c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; "
    r"memcpy\(c->vreg\[(?P=rd)\],_a,16\); \}")
VSIMD3_FABS = re.compile(
    r"\{ uint32_t _a\[(?P<n>4|2)\],_r\[(?P=n)\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],(?P<bytes>16|8)\); "
    r"for\(int _i=0;_i<(?P=n);_i\+\+\) _r\[_i\]=_a\[_i\](?P<op>&~|\^)0x80000000U; "
    r"c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; memcpy\(c->vreg\[(?P=rd)\],_r,(?P=bytes)\); \}")
VSIMD3_ABS = re.compile(
    r"\{ uint(?P<bits>8|16|32)_t _a\[(?P<n>16|8|4)\],_r\[(?P=n)\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); "
    r"for\(int _i=0;_i<(?P=n);_i\+\+\) _r\[_i\]=\(\(int(?P=bits)_t\)_a\[_i\]<0\) \? "
    r"\(uint(?P=bits)_t\)\(0-_a\[_i\]\) : _a\[_i\]; c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; "
    r"memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD3_NEG = re.compile(
    r"\{ uint(?P<bits>8|16|32)_t _a\[(?P<n>16|8|4)\],_r\[(?P=n)\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); "
    r"for\(int _i=0;_i<(?P=n);_i\+\+\) _r\[_i\]=\(uint(?P=bits)_t\)\(0-_a\[_i\]\); c->vreg\[(?P<rd>\d+)\]\[0\]=0; "
    r"c->vreg\[(?P=rd)\]\[1\]=0; memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD3_MAXS = re.compile(
    r"\{ uint(?P<bits>8|16|32)_t _a\[(?P<n>16|8|4)\],_b\[(?P=n)\],_r\[(?P=n)\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); "
    r"memcpy\(_b,c->vreg\[(?P<rm>\d+)\],16\); for\(int _i=0;_i<(?P=n);_i\+\+\) \{ int(?P=bits)_t _x=\(int(?P=bits)_t\)_a\[_i\],"
    r"_y=\(int(?P=bits)_t\)_b\[_i\]; _r\[_i\]=\(uint(?P=bits)_t\)\(_x(?P<op>>|<)_y\?_x:_y\); \} "
    r"c->vreg\[(?P<rd>\d+)\]\[0\]=0; c->vreg\[(?P=rd)\]\[1\]=0; memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")
VSIMD3_MAXU = re.compile(
    r"\{ uint(?P<bits>8|16|32)_t _a\[(?P<n>16|8|4)\],_b\[(?P=n)\],_r\[(?P=n)\]; memcpy\(_a,c->vreg\[(?P<rn>\d+)\],16\); "
    r"memcpy\(_b,c->vreg\[(?P<rm>\d+)\],16\); for\(int _i=0;_i<(?P=n);_i\+\+\) "
    r"_r\[_i\]=\(_a\[_i\](?P<op>>|<)_b\[_i\]\)\?_a\[_i\]:_b\[_i\]; c->vreg\[(?P<rd>\d+)\]\[0\]=0; "
    r"c->vreg\[(?P=rd)\]\[1\]=0; memcpy\(c->vreg\[(?P=rd)\],_r,16\); \}")


def vectorize_vsimd3(text, used):
    if not vsimd3_on() or os.environ.get("A64_NO_VSIMD3"):
        return text
    opmap = {"&": 0, "|": 1, "^": 2, "&~": 3, "|~": 4}

    def bit(m):
        return m.group(0)

    def not_(m):
        return m.group(0)

    def fabs(m):
        return m.group(0)

    def iabs(m):
        bits, neg = int(m.group("bits")), 0
        if bits * int(m.group("n")) != 128:
            return m.group(0)
        used.add("vsimd3")
        return "a64_vsimd3_iabs(c,c->vreg[%s],c->vreg[%s],%d,%d);" % (m.group("rd"), m.group("rn"), bits, neg)

    def ineg(m):
        bits = int(m.group("bits"))
        if bits * int(m.group("n")) != 128:
            return m.group(0)
        used.add("vsimd3")
        return "a64_vsimd3_iabs(c,c->vreg[%s],c->vreg[%s],%d,1);" % (m.group("rd"), m.group("rn"), bits)

    def imaxs(m):
        bits = int(m.group("bits"))
        if bits * int(m.group("n")) != 128:
            return m.group(0)
        used.add("vsimd3")
        return "a64_vsimd3_iminmax(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,1,%d);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), bits, 1 if m.group("op") == ">" else 0)

    def imaxu(m):
        bits = int(m.group("bits"))
        if bits * int(m.group("n")) != 128:
            return m.group(0)
        used.add("vsimd3")
        return "a64_vsimd3_iminmax(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d,0,%d);" % (
            m.group("rd"), m.group("rn"), m.group("rm"), bits, 1 if m.group("op") == ">" else 0)

    if not os.environ.get("X_NO_BIT"): text = VSIMD3_BIT.sub(bit, text)
    if not os.environ.get("X_NO_NOT"): text = VSIMD3_NOT.sub(not_, text)
    if not os.environ.get("X_NO_FABS"): text = VSIMD3_FABS.sub(fabs, text)
    text = VSIMD3_ABS.sub(iabs, text)
    text = VSIMD3_NEG.sub(ineg, text)
    text = VSIMD3_MAXS.sub(imaxs, text)
    return VSIMD3_MAXU.sub(imaxu, text)


VSIMD3_HEADER = r"""
/* ---- W24 VSIMD3 (AG_LIFT_VSIMD3 in a64_lift.py): vector bitwise, FABS/FNEG and integer ABS/NEG/MIN/MAX ---- */
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define A64_VSIMD3_HOST 1
#else
#define A64_VSIMD3_HOST 0
#endif
#ifndef A64_OPAQUE
#define A64_OPAQUE(x) ((void)0)
#endif
static inline __attribute__((always_inline)) void a64_vsimd3_bit(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                 const uint64_t *b, int op) {
    (void)c;
#if A64_VSIMD3_HOST
    __m128i va, vb; memcpy(&va, a, 16); memcpy(&vb, b, 16); __asm__ __volatile__("" ::: "memory");
    __m128i r;
    if (op == 0) r = _mm_and_si128(va, vb);
    else if (op == 1) r = _mm_or_si128(va, vb);
    else if (op == 2) r = _mm_xor_si128(va, vb);
    else if (op == 3) r = _mm_andnot_si128(vb, va);
    else r = _mm_or_si128(va, _mm_xor_si128(vb, _mm_set1_epi32(-1)));
    _mm_storeu_si128((__m128i *)d, r);
#else
    uint64_t dd[2], aa[2], bb[2]; memcpy(aa, a, 16); memcpy(bb, b, 16);
    for (int i = 0; i < 2; i++)
        dd[i] = op == 0 ? aa[i] & bb[i] : op == 1 ? aa[i] | bb[i] : op == 2 ? aa[i] ^ bb[i] :
                op == 3 ? aa[i] & ~bb[i] : aa[i] | ~bb[i];
    memcpy(d, dd, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd3_not(Ctx *c, uint64_t *d, const uint64_t *a) {
    (void)c;
#if A64_VSIMD3_HOST
    __m128i va; memcpy(&va, a, 16); __asm__ __volatile__("" ::: "memory");
    __m128i r = _mm_xor_si128(va, _mm_set1_epi32(-1)); A64_OPAQUE(r); _mm_storeu_si128((__m128i *)d, r);
#else
    uint64_t aa[2]; memcpy(aa, a, 16); aa[0] = ~aa[0]; aa[1] = ~aa[1]; memcpy(d, aa, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd3_fabs(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                  int lanes, int neg) {
    (void)c;
#if A64_VSIMD3_HOST
    __m128i va; memcpy(&va, a, 16); __asm__ __volatile__("" ::: "memory");
    const __m128i s = _mm_set1_epi32((int)0x80000000u);
    __m128i r = neg ? _mm_xor_si128(va, s) : _mm_andnot_si128(s, va);
    if (lanes == 2) r = _mm_and_si128(r, _mm_set_epi64x(0, -1));
    _mm_storeu_si128((__m128i *)d, r);
#else
    uint32_t aa[4], rr[4] = {0}; memcpy(aa, a, 16);
    for (int i = 0; i < lanes; i++) rr[i] = neg ? aa[i] ^ 0x80000000u : aa[i] & ~0x80000000u;
    memcpy(d, rr, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd3_iabs(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                  int width, int neg) {
    (void)c;
#if A64_VSIMD3_HOST
    __m128i va; memcpy(&va, a, 16); __asm__ __volatile__("" ::: "memory");
    __m128i r;
    if (!neg) r = width == 8 ? _mm_abs_epi8(va) : width == 16 ? _mm_abs_epi16(va) : _mm_abs_epi32(va);
    else r = _mm_sub_epi8(_mm_setzero_si128(), va);
    if (neg && width != 8) r = width == 16 ? _mm_sub_epi16(_mm_setzero_si128(), va) : _mm_sub_epi32(_mm_setzero_si128(), va);
    _mm_storeu_si128((__m128i *)d, r);
#else
    const int by = width / 8, n = 16 / by; uint8_t aa[16]; memcpy(aa, a, 16); uint8_t rr[16];
    for (int i = 0; i < n; i++) {
        uint64_t v = 0; memcpy(&v, aa + i * by, by);
        if (neg) v = (uint64_t)0 - v;
        else if (width == 8) { const int8_t s = (int8_t)v; v = s < 0 ? (uint8_t)(0 - v) : v; }
        else if (width == 16) { const int16_t s = (int16_t)v; v = s < 0 ? (uint16_t)(0 - v) : v; }
        else { const int32_t s = (int32_t)v; v = s < 0 ? (uint32_t)(0 - v) : v; }
        memcpy(rr + i * by, &v, by);
    }
    memcpy(d, rr, 16);
#endif
}
static inline __attribute__((always_inline)) void a64_vsimd3_iminmax(Ctx *c, uint64_t *d, const uint64_t *a,
                                                                     const uint64_t *b, int width, int sgn, int max) {
    (void)c;
#if A64_VSIMD3_HOST
    __m128i va, vb; memcpy(&va, a, 16); memcpy(&vb, b, 16); __asm__ __volatile__("" ::: "memory");
    __m128i r;
    if (sgn) r = width == 8 ? (max ? _mm_max_epi8(va, vb) : _mm_min_epi8(va, vb)) :
                    width == 16 ? (max ? _mm_max_epi16(va, vb) : _mm_min_epi16(va, vb)) :
                                  (max ? _mm_max_epi32(va, vb) : _mm_min_epi32(va, vb));
    else r = width == 8 ? (max ? _mm_max_epu8(va, vb) : _mm_min_epu8(va, vb)) :
                  width == 16 ? (max ? _mm_max_epu16(va, vb) : _mm_min_epu16(va, vb)) :
                                (max ? _mm_max_epu32(va, vb) : _mm_min_epu32(va, vb));
    _mm_storeu_si128((__m128i *)d, r);
#else
    const int by = width / 8, n = 16 / by; const uint8_t *aa = (const uint8_t *)a, *bb = (const uint8_t *)b;
    uint8_t rr[16];
    for (int i = 0; i < n; i++) {
        uint64_t x = 0, y = 0; memcpy(&x, aa + i * by, by); memcpy(&y, bb + i * by, by);
        int take;
        if (sgn && width == 8) { const int8_t sx = (int8_t)x, sy = (int8_t)y; take = max ? sx > sy : sx < sy; }
        else if (sgn && width == 16) { const int16_t sx = (int16_t)x, sy = (int16_t)y; take = max ? sx > sy : sx < sy; }
        else if (sgn) { const int32_t sx = (int32_t)x, sy = (int32_t)y; take = max ? sx > sy : sx < sy; }
        else take = max ? x > y : x < y;
        memcpy(rr + i * by, take ? &x : &y, by);
    }
    memcpy(d, rr, 16);
#endif
}
"""


# W18 BitOps (AG_LIFT_BITOPS=1 at lift time): suyu emits RBIT, REV16, REV32, REV and CLZ as one-bit or one-byte C loops
# and CLS as a bit-by-bit loop. The bitmap slab allocator and its scan (f_846f6174 415k blocks a frame, f_84107bc0
# 337k, f_849027a4 228k, f_846f62f8 220k) run them, ~12% of a frame; each becomes one host intrinsic call with the same
# AArch64 result: RBIT32 zero-extends, REV16/32/64 keep their container widths, CLZ(0) is the width, CLS leaves out the
# sign bit. The helpers are in a64_fpx.h (BITOPS_HEADER). Off by default.
RBIT32 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+), _r=0; for\(int _i=0;_i<32;_i\+\+\)\{ "
                    r"_r=\(_r<<1\)\|\(\(_v>>_i\)&1ULL\); \} c->x\[(?P<rd>\d+)\]=_r; \}")
RBIT64 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+), _r=0; for\(int _i=0;_i<64;_i\+\+\)\{ "
                    r"_r=\(_r<<1\)\|\(\(_v>>_i\)&1ULL\); \} c->x\[(?P<rd>\d+)\]=_r; \}")
REV16_32 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+), _r=0; for\(int _i=0;_i<32/8;_i\+\+\)\{ int _p=\(_i\^1\)\*8; "
                      r"_r\|=\(\(_v>>\(_i\*8\)\)&0xFFULL\)<<_p; \} c->x\[(?P<rd>\d+)\]=_r; \}")
REV16_64 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+), _r=0; for\(int _i=0;_i<64/8;_i\+\+\)\{ int _p=\(_i\^1\)\*8; "
                      r"_r\|=\(\(_v>>\(_i\*8\)\)&0xFFULL\)<<_p; \} c->x\[(?P<rd>\d+)\]=_r; \}")
REV32_32 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+), _r=0; for\(int _i=0;_i<4;_i\+\+\)\{ "
                      r"_r\|=\(\(_v>>\(_i\*8\)\)&0xFFULL\)<<\(\(3-_i\)\*8\); \} c->x\[(?P<rd>\d+)\]=_r; \}")
REV32_64 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+), _r=0; for\(int _i=0;_i<8;_i\+\+\)\{ "
                      r"int _p=\(\(_i&4\)\|\(3-\(_i&3\)\)\)\*8; _r\|=\(\(_v>>\(_i\*8\)\)&0xFFULL\)<<_p; \} "
                      r"c->x\[(?P<rd>\d+)\]=_r; \}")
REV64 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+), _r=0; for\(int _i=0;_i<8;_i\+\+\)\{ "
                   r"_r\|=\(\(_v>>\(_i\*8\)\)&0xFFULL\)<<\(\(7-_i\)\*8\); \} c->x\[(?P<rd>\d+)\]=_r; \}")
CLZ32 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+); int _n=0; while\(_n<32 && !\(\(_v>>\(32-1-_n\)\)&1ULL\)\) _n\+\+; "
                   r"c->x\[(?P<rd>\d+)\]=\(uint64_t\)_n; \}")
CLZ64 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+); int _n=0; while\(_n<64 && !\(\(_v>>\(64-1-_n\)\)&1ULL\)\) _n\+\+; "
                   r"c->x\[(?P<rd>\d+)\]=\(uint64_t\)_n; \}")
CLS32 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+); int _n=0; while\(_n<32-1 && "
                   r"\(\(\(_v>>\(32-1-_n\)\)&1ULL\)==\(\(_v>>\(32-2-_n\)\)&1ULL\)\)\) _n\+\+; c->x\[(?P<rd>\d+)\]=\(uint64_t\)_n; \}")
CLS64 = re.compile(r"\{ uint64_t _v=(?P<src>[^;\n]+); int _n=0; while\(_n<64-1 && "
                   r"\(\(\(_v>>\(64-1-_n\)\)&1ULL\)==\(\(_v>>\(64-2-_n\)\)&1ULL\)\)\) _n\+\+; c->x\[(?P<rd>\d+)\]=\(uint64_t\)_n; \}")
BITOPS_FORMS = [
    (RBIT32, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_bitrev32((uint32_t)_v); }"),
    (RBIT64, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_bitrev64(_v); }"),
    (REV16_32, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_rev16_32((uint32_t)_v); }"),
    (REV16_64, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_rev16_64(_v); }"),
    (REV32_32, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_rev32_32((uint32_t)_v); }"),
    (REV32_64, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_rev32_64(_v); }"),
    (REV64, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_rev64(_v); }"),
    (CLZ32, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_clz32((uint32_t)_v); }"),
    (CLZ64, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_clz64(_v); }"),
    (CLS32, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_cls32((uint32_t)_v); }"),
    (CLS64, "{ uint64_t _v=%(src)s; c->x[%(rd)s]=(uint64_t)a64_cls64(_v); }"),
]

# RBIT then CLZ on one register is the bitmap scan's find-first-set: CLZ(RBIT(v)) is CTZ(v), and the RBIT result is dead
# (its register is the one CLZ overwrites). Fused on the lifted function's text, after bitops(). A different CLZ target
# leaves the RBIT result observable at the return, so that form is left alone.
RBIT_CLZ32 = re.compile(
    r"\{ uint64_t _v=(?P<src>[^;\n]+); c->x\[(?P<rd>\d+)\]=\(uint64_t\)a64_bitrev32\(\(uint32_t\)_v\); \}\n\s*"
    r"\{ uint64_t _v=\(c->x\[(?P=rd)\] & 0xFFFFFFFFULL\); c->x\[(?P=rd)\]=(?:\(uint64_t\))?a64_clz32\(\(uint32_t\)_v\); \}")
RBIT_CLZ64 = re.compile(
    r"\{ uint64_t _v=(?P<src>[^;\n]+); c->x\[(?P<rd>\d+)\]=\(uint64_t\)a64_bitrev64\(_v\); \}\n\s*"
    r"\{ uint64_t _v=c->x\[(?P=rd)\]; c->x\[(?P=rd)\]=(?:\(uint64_t\))?a64_clz64\(_v\); \}")


def bitops(text):
    if not bitops_on() or ("for(int _i=0;_i<" not in text and "while(_n<" not in text):
        return text
    for rx, fmt in BITOPS_FORMS:
        text = rx.sub(lambda m, f=fmt: f % m.groupdict(), text)
    return text


def fuse_rbit_clz(text):
    if not bitops_on() or "a64_bitrev" not in text:
        return text
    text = RBIT_CLZ32.sub(lambda m: "{ uint64_t _v=%s; c->x[%s]=(uint64_t)a64_ctz32((uint32_t)_v); }"
                          % (m.group("src"), m.group("rd")), text)
    return RBIT_CLZ64.sub(lambda m: "{ uint64_t _v=%s; c->x[%s]=(uint64_t)a64_ctz64(_v); }"
                          % (m.group("src"), m.group("rd")), text)


# Scalar FCMP / FCMPE (S and D, against a register or #0.0): exact integer code too (FZ, NaN and ordering tests, ~5
# branches; ~65k sites in TOTK). One native compare sets the flags when neither operand is a NaN (and, under FZ, neither
# is subnormal); the exact block stays behind it. A64_NO_SFCMP=1 at lift time: off.
SFCMP = re.compile(r"\{ uint64_t _a=0,_b=0; memcpy\(&_a,([^;]+?),([48])\);(?: memcpy\(&_b,([^;]+?),\2\);)? "
                   r"const uint64_t _sign=0x80+ULL,[^\n]*? c->n=\(uint8_t\)_lt; c->z=\(uint8_t\)_eq; "
                   r"c->c=\(uint8_t\)!_lt; c->v=0; \} \}")


def vectorize_fcmp(text):
    if "_quiet=" not in text or os.environ.get("A64_NO_VFPX"):
        return text
    if not os.environ.get("A64_NO_SFCMP"):   # (braced: FCCMP writes "if (cond) <block> else ...")
        if local_flags():   # (the flags stored in the text, where the passes see them: dead ones dropped, locals)
            text = SFCMP.sub(lambda m: "{ const uint32_t _fk = a64_fcmp%dk(c,%s,%s); if (_fk) { c->n=(uint8_t)(_fk&1); "
                             "c->z=(uint8_t)(_fk>>1&1); c->c=(uint8_t)!(_fk&1); c->v=0; } else %s }"
                             % (32 if m.group(2) == "4" else 64, m.group(1), m.group(3) or "a64_vzero", m.group(0)), text)
        else:
            text = SFCMP.sub(lambda m: "{ if (!a64_fcmp%d(c,%s,%s)) %s }" % (32 if m.group(2) == "4" else 64, m.group(1),
                                                                          m.group(3) or "a64_vzero", m.group(0)), text)
    if "_quiet=0x400000ULL" not in text:
        return text
    text = VFCMP.sub(lambda m: "if (!a64_vfcmp(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%s,%d)) %s"
                     % (m.group(5), m.group(1), m.group(2), m.group(3), VFCMP_OP[m.group(4)], m.group(0)), text)

    def zero(m):
        zfirst = 1 if m.group(3).startswith("_a=0") else 0
        return "if (!a64_vfcmp0(c,c->vreg[%s],c->vreg[%s],%s,%d,%d)) %s" % (
            m.group(5), m.group(1), m.group(2), VFCMP_OP[m.group(4)], zfirst, m.group(0))
    return VFCMPZ.sub(zero, text)


# Writes of a whole guest vector register as one 16-byte store. The translation writes a scalar result as two 8-byte
# stores (value, then the zeroed top) and an element insert as load-modify-store, which the compiler narrows to a 4-byte
# store; a 16-byte read of that register soon after (a vector op, a q-register store) then cannot take its data from
# those stores (a store-forwarding stall: ~a quarter of the hottest castle function's samples sat on two such reads).
VSET_PAIR = re.compile(r"c->vreg\[(\d+)\]\[0\] ?= ?([^;]+); ?c->vreg\[\1\]\[1\] ?= ?([^;]+);")
VSET_LOW = re.compile(r"c->vreg\[(\d+)\]\[0\]=0; ?c->vreg\[\1\]\[1\]=0; ?memcpy\(c->vreg\[\1\],(&?\w+),([48])\);")
VSET_FULL = re.compile(r"memcpy\(c->vreg\[(\d+)\],(\w+),16\);")


def widen_vstores(text):
    if "c->vreg[" not in text or os.environ.get("A64_NO_VSET"):
        return text
    text = VSET_LOW.sub(lambda m: "a64_vset_lo(c->vreg[%s],%s,%s);" % m.groups(), text)

    def pair(m):   # (both halves from the old value: the top half's expression must not read the new bottom half;
        d, lo, hi = m.groups()   # with two expressions no calls in them: their order as arguments is unspecified)
        if hi.strip() == "0":
            return "a64_vset64(c->vreg[%s],%s);" % (d, lo)
        if "c->vreg[%s][0]" % d in hi or re.search(r"\w\s*\(", lo + hi):
            return m.group(0)
        return "a64_vset128(c->vreg[%s],%s,%s);" % (d, lo, hi)
    text = VSET_PAIR.sub(pair, text)
    return VSET_FULL.sub(lambda m: "a64_vst16(c->vreg[%s],%s);" % m.groups(), text)


# Stores through SP (register 31 as a base is always SP) go to the guest stack, which the GPU never reads: the
# _sp variants (rt/a64.h) leave out the page marks of the soft write watch (two byte stores each, a quarter of TOTK's
# store sites, nearly all prologue STPs). A64_MARK_STACK=1 at lift time: marked like any store.
SP_STORE_PRE = re.compile(r"(\{ uint64_t _b=c->x\[31\]; int64_t _o=-?\d+; )recomp_(store8|store16|store32|store64|stp32|stp64)\(")
SP_STORE = re.compile(r"recomp_(store8|store16|store32|store64|stp32|stp64)\(c,(\(?)c->x\[31\]")   # ((sp + imm), sp + imm)


# Stores through x29 go to the stack too where x29 is the frame pointer: in a function whose every write of x29 is the
# frame setup (x29 = sp + imm) or its restore from the stack (LDP from SP), emit_function gives its x29-based stores
# the _sp variants as well (88k sites in TOTK; a few functions use x29 as an ordinary register and keep their marks).
# Castle, 3 rounds: 66.9 -> 67.4 fps (within noise), exe -2 MB. A64_MARK_FRAME=1 at lift time: marked like any store.
FP_WRITE = re.compile(r"c->x\[29\]\s*=(?!=)|&c->x\[29\]")
FP_SETUP = re.compile(r"\{ uint64_t _a=c->x\[31\], _b=\d+ULL; uint64_t _r=_a\+_b; c->x\[29\]=_r; \}")
FP_RESTORE = re.compile(r"\{ uint64_t _b=c->x\[31\]; int64_t _o=-?\d+; \{ uint64_t _p0,_p1; recomp_ldp64\(c,[^;]*;"
                        r" c->x\[29\]=_p0; c->x\[30\]=_p1; \}")
FP_STORE_PRE = re.compile(r"(\{ uint64_t _b=c->x\[29\]; int64_t _o=-?\d+; )recomp_(store8|store16|store32|store64|stp32|stp64)\(")
FP_STORE = re.compile(r"recomp_(store8|store16|store32|store64|stp32|stp64)\(c,(\(?)c->x\[29\]")


def fp_is_frame(text):
    """an instruction's C text writes x29 only as frame setup or restore (or not at all)"""
    if not FP_WRITE.search(text):
        return True
    rest = FP_RESTORE.sub("", FP_SETUP.sub("", text))
    return not FP_WRITE.search(rest)


def frame_stores(text):
    text = FP_STORE_PRE.sub(r"\1recomp_\2_sp(", text)
    return FP_STORE.sub(r"recomp_\1_sp(c,\2c->x[29]", text)


def stack_stores(text):
    if "c->x[31]" not in text or os.environ.get("A64_MARK_STACK"):
        return text
    text = SP_STORE_PRE.sub(r"\1recomp_\2_sp(", text)
    return SP_STORE.sub(r"recomp_\1_sp(c,\2c->x[31]", text)


# Dead flags. Each flag-setting instruction stores all of N, Z, C and V in the context, where the compiler must keep
# them: a callee or the caller could read them. The guest's ABI says otherwise (calls clobber NZCV, and nothing reads
# flags across a return), so emit_function computes per function which flags are live after each instruction and
# drops the stores of the dead ones (the computations go with them). A call (BL, BLR) clobbers all four; RET reads
# none; anything else that leaves the function (tail calls, which also join the pieces of a split function, indirect
# jumps, traps, SVC) reads all four. A64_KEEP_FLAGS=1 at lift time: every store kept.
FLAG_BIT = {"n": 8, "z": 4, "c": 2, "v": 1}
FLAG_WRITE = re.compile(r"c->([nzcv])\s*=(?!=)[^;]*;")
FLAG_READ = re.compile(r"c->([nzcv])\b(?!\s*=(?!=))")
COND_READS = [4, 4, 2, 2, 8, 8, 1, 1, 6, 6, 9, 9, 13, 13, 0, 0]   # (EQ NE CS CC MI PL VS VC HI LS GE LT GT LE AL NV)
_flag_masks = {}


def flag_masks(text):
    """(flags read, flags written) by an instruction's C text; control flow inside it: reads all, kills none"""
    m = _flag_masks.get(text)
    if m is None:
        if "goto" in text or "return" in text or "TAILCALL" in text:
            m = (15, 0)
        else:
            w = 0
            for f in FLAG_WRITE.findall(text):
                w |= FLAG_BIT[f]
            r = 0
            for f in FLAG_READ.findall(text):
                r |= FLAG_BIT[f]
            m = (r, w)
        _flag_masks[text] = m
    return m


def drop_flag_stores(text, dead):
    return FLAG_WRITE.sub(lambda m: "" if FLAG_BIT[m.group(1)] & dead else m.group(0), text)


# A64_LOCAL_REGS=<k> (experiment, lift time): a function's k most used guest registers (and SP) as C locals, written
# back to the context only where other code can see them. All of them (k >= 31) measured no gain on 10-21: the
# compiler spills them and the syncs stay; totk-pc-recomp (recomp/regs.py, MIT) found 4-6 the best over 300 hot
# functions (1.4.3 fight 13.5 -> 11.3 ms). The compiler had to store every changed register before each call and reload every
# register it reads after one. The guest's ABI needs less: x9-x15 are dead at calls and returns, and x19-x29 and SP come
# back from a call unchanged. emit_function marks each place code outside the function sees the registers, renames
# c->x[N] to xN_ and expands the marks: before a call or a return, every register but x9-x15 is written back; after a
# call x0-x18 and x30 are read again; around tail calls, indirect jumps, SVCs and traps everything (after an SVC, read
# again too). Functions with code spliced in (build.py SPLICE_AFTER) keep their registers in the context.
SYNC_CALL, SYNC_BACK, SYNC_RET, SYNC_ALL, SYNC_RELOAD = "\x01C%d\x01", "\x01B%d\x01", "\x01R%d\x01", "\x01A%d\x01", "\x01L%d\x01"
SYNC_TAIL = "\x01T%d\x01"   # (control leaving after the instruction: what it wrote too)
SYNC_MARK = re.compile("\x01([CBRALT])(\\d+)\x01")
REG_REF = re.compile(r"c->x\[(\d+)\]")
REG_WRITE = re.compile(r"(?:&c->x\[(\d+)\])|(?:c->x\[(\d+)\]\s*(?:[-+*/%&|^]|<<|>>)?=(?!=))")
SCRATCH = 0xFE00   # x9-x15: dead at calls and returns
_reg_writes = {}


def reg_writes(text):
    """the guest registers an instruction's C text may write (a mask)"""
    m = _reg_writes.get(text)
    if m is None:
        m = 0
        for a, b in REG_WRITE.findall(text):
            m |= 1 << int(a or b)
        _reg_writes[text] = m
    return m


# A64_LOCAL_FLAGS=1 (experiment, lift time): N, Z, C and V as locals of each function (totk-pc-recomp keeps NZCV in a
# local: recomp/flags.py, MIT; 1.4.3 .text 342 -> 299 MiB). The ABI leaves the flags undefined across calls and
# returns (the dead-flag pass relies on it too), so they are written back only where control leaves otherwise: tail
# calls, indirect jumps, SVCs and traps (the SYNC_ALL / SYNC_TAIL marks), and read again after an SVC.
FLAG_REF = re.compile(r"(?<![\w>.])c->([nzcv])\b")
FLAG_STORE = "c->n = fn_; c->z = fz_; c->c = fc_; c->v = fv_; "
FLAG_LOAD = "fn_ = c->n; fz_ = c->z; fc_ = c->c; fv_ = c->v; "


def local_flags():
    return bool(os.environ.get("A64_LOCAL_FLAGS"))


def local_regs():
    """A64_LOCAL_REGS: how many of a function's guest registers become locals (0: none)"""
    v = os.environ.get("A64_LOCAL_REGS", "")
    return int(v) if v.isdigit() else 0


def localize_regs(text, local, dirty):
    """Expand the context marks (see SYNC_CALL): with `local`, the registers become locals first, and each mark writes
    back what may have changed since the last one (dirty: per instruction index, the masks before and after it) or
    reads again."""
    flags = local_flags() and FLAG_REF.search(text) is not None
    if flags:
        text = FLAG_REF.sub(r"f\1_", text)
    fstore, fload = (FLAG_STORE, FLAG_LOAD) if flags else ("", "")
    fdecl = "\n    uint8_t fn_ = c->n, fz_ = c->z, fc_ = c->c, fv_ = c->v;" if flags else ""
    if not local:
        text = SYNC_MARK.sub(lambda m: fstore if m.group(1) in "AT" else fload if m.group(1) == "L" else "", text)
        head, _, rest = text.partition("\n")
        return head + fdecl + "\n" + rest
    uses = {}
    for n in REG_REF.findall(text):
        uses[int(n)] = uses.get(int(n), 0) + 1
    top = sorted((n for n in uses if n != 31), key=lambda n: (-uses[n], n))[:local_regs()]
    regs = sorted(top + ([31] if 31 in uses else []))
    chosen = set(regs)
    text = REG_REF.sub(lambda m: "x%s_" % m.group(1) if int(m.group(1)) in chosen else m.group(0), text)

    def store(mask):
        return "".join("c->x[%d] = x%d_; " % (n, n) for n in regs if mask >> n & 1)

    def load(mask):
        return "".join("x%d_ = c->x[%d]; " % (n, n) for n in regs if mask >> n & 1)

    def expand(m):
        kind, i = m.group(1), int(m.group(2))
        before, after = dirty[0][i], dirty[1][i]
        if kind == "C":   # a call: what it may read (x30 is set just before it)
            return store((before | 1 << 30) & ~SCRATCH)
        if kind == "R":
            return store(before & ~SCRATCH)
        if kind == "A":
            return store(before) + fstore
        if kind == "T":
            return store(after) + fstore
        if kind == "B":   # after a call: x0-x18 and x30 (x19-x29 and SP come back as they were)
            return load(0x4007FFFF)
        return load(0xFFFFFFFF) + fload
    text = SYNC_MARK.sub(expand, text)
    head, _, rest = text.partition("\n")
    decl = ("\n    uint64_t " + ", ".join("x%d_ = c->x[%d]" % (n, n) for n in regs) + ";") if regs else ""
    return head + decl + fdecl + "\n" + rest


# A64_PACKED_FLAGS=1 (experiment, lift time): the four NZCV stores of a flag-setting instruction become one 32-bit
# store (Ctx keeps n, z, c, v as adjacent bytes); byte stores to the context were ~5% of lifted-code samples.
# Measured 2026-10-21 (castle, 2 interleaved rounds): slower, game threads 39.6 -> 41.0 ms CPU a frame, 72.5 -> 71.1
# fps (exe -12 MB): the compiler no longer forwards a single flag from the packed store. Off.
FLAGS4 = re.compile(r"c->([zn])=([^;]+); ?c->([zn])=([^;]+); ?c->c=([^;]+); ?c->v=([^;]+);")


def pack_flags(text):
    if "c->v=" not in text or not os.environ.get("A64_PACKED_FLAGS"):
        return text

    def sub(m):
        a, ea, b, eb, ec, ev = m.groups()
        if a == b or any("c->" in e for e in (ea, eb, ec, ev)):
            return m.group(0)
        en, ez = (ea, eb) if a == "n" else (eb, ea)
        return "a64_set_nzcv(c,%s,%s,%s,%s);" % (en, ez, ec, ev)
    return FLAGS4.sub(sub, text)


VSET_HEADER = r"""
/* the four flags in one store (pack_flags in a64_lift.py): n, z, c, v are adjacent bytes of the context */
static inline __attribute__((always_inline)) void a64_set_nzcv(Ctx *c, uint32_t n, uint32_t z, uint32_t cf, uint32_t v) {
    const uint32_t w = n | z << 8 | cf << 16 | v << 24;
    memcpy(&c->n, &w, 4);
}
/* ---- whole-register vector writes (widen_vstores in a64_lift.py): one 16-byte store, kept whole (A64_OPAQUE hides
   the value from the compiler's store narrowing) ---- */
#if defined(__x86_64__) || defined(_M_X64)
#define A64_OPAQUE(x) __asm__("" : "+x"(x))
#else
#define A64_OPAQUE(x) ((void)0)
#endif
#if RECOMP_FPX_HOST == 2
static inline __attribute__((always_inline)) void a64_vst16(uint64_t *d, const void *s) {
    __m128i x = _mm_loadu_si128((const __m128i *)s);
    A64_OPAQUE(x);
    _mm_storeu_si128((__m128i *)d, x);
}
static inline __attribute__((always_inline)) void a64_vset64(uint64_t *d, uint64_t v) {
    __m128i x = _mm_set_epi64x(0, (long long)v);
    A64_OPAQUE(x);
    _mm_storeu_si128((__m128i *)d, x);
}
static inline __attribute__((always_inline)) void a64_vset128(uint64_t *d, uint64_t lo, uint64_t hi) {
    __m128i x = _mm_set_epi64x((long long)hi, (long long)lo);
    A64_OPAQUE(x);
    _mm_storeu_si128((__m128i *)d, x);
}
static inline __attribute__((always_inline)) void a64_vst_lo64(uint64_t *d, __m128i r) {   /* the low half, top zeroed */
    r = _mm_move_epi64(r);
    A64_OPAQUE(r);
    _mm_storeu_si128((__m128i *)d, r);
}
#else
static inline void a64_vst16(uint64_t *d, const void *s) { memcpy(d, s, 16); }
static inline void a64_vset64(uint64_t *d, uint64_t v) { d[0] = v; d[1] = 0; }
static inline void a64_vset128(uint64_t *d, uint64_t lo, uint64_t hi) { d[0] = lo; d[1] = hi; }
#endif
static inline __attribute__((always_inline)) void a64_vset_lo(uint64_t *d, const void *s, int n) {
    uint64_t v = 0;
    memcpy(&v, s, n);
    a64_vset64(d, v);
}
"""

VFCMP_HEADER = r"""
/* ---- vector float compares on SSE (vectorize_fcmp): 1 when done (no NaN lane; under FZ no subnormal lane) ---- */
static const uint64_t a64_vzero[2] = {0, 0};   /* (the operand of a compare against zero) */
/* scalar FCMP / FCMPE: the flags from one native compare; 0 for the exact block. (Byte stores, as everywhere: one
   packed store of the four was slower, the compiler no longer forwarded single flags from it.) */
static inline __attribute__((always_inline)) int a64_fcmp_set(Ctx *c, uint32_t lt, uint32_t eq) {
    c->n = (uint8_t)lt;   /* lt: N, eq: Z, else C; V clear */
    c->z = (uint8_t)eq;
    c->c = (uint8_t)!lt;
    c->v = 0;
    return 1;
}
static inline __attribute__((always_inline)) int a64_fcmp32(Ctx *c, const void *pa, const void *pb) {
    uint32_t a, b;
    float fa, fb;
    memcpy(&a, pa, 4);
    memcpy(&b, pb, 4);
    memcpy(&fa, &a, 4);
    memcpy(&fb, &b, 4);
    if (__builtin_isunordered(fa, fb)) return 0;
    if ((c->fpcr & (1ULL << 24)) && ((a & 0x7fffffffu) - 1u < 0x7fffffu || (b & 0x7fffffffu) - 1u < 0x7fffffu)) return 0;
    return a64_fcmp_set(c, fa < fb, fa == fb);
}
static inline __attribute__((always_inline)) int a64_fcmp64(Ctx *c, const void *pa, const void *pb) {
    uint64_t a, b;
    double fa, fb;
    memcpy(&a, pa, 8);
    memcpy(&b, pb, 8);
    memcpy(&fa, &a, 8);
    memcpy(&fb, &b, 8);
    if (__builtin_isunordered(fa, fb)) return 0;
    if ((c->fpcr & (1ULL << 24)) && ((a & 0x7fffffffffffffffULL) - 1u < 0xfffffffffffffULL ||
                                     (b & 0x7fffffffffffffffULL) - 1u < 0xfffffffffffffULL)) return 0;
    return a64_fcmp_set(c, fa < fb, fa == fb);
}
static inline __attribute__((always_inline)) int a64_vfcmp(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int op) {
#if RECOMP_FPX_HOST == 2
    const __m128i a = _mm_loadu_si128((const __m128i *)n), b = _mm_loadu_si128((const __m128i *)m);
    const __m128i abs_mask = _mm_set1_epi32(0x7fffffff), inf = _mm_set1_epi32(0x7f800000);
    const __m128i abs_a = _mm_and_si128(a, abs_mask), abs_b = _mm_and_si128(b, abs_mask);
    __m128i bad = _mm_or_si128(_mm_cmpgt_epi32(abs_a, inf), _mm_cmpgt_epi32(abs_b, inf));   /* NaN */
    if (c->fpcr & (1ULL << 24)) {   /* FZ: a subnormal is flushed (and flagged) by the exact block */
        const __m128i z = _mm_setzero_si128();
        const __m128i sub_a = _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(a, inf), inf), _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(a, inf), z), _mm_cmpgt_epi32(abs_a, z)));
        const __m128i sub_b = _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(b, inf), inf), _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(b, inf), z), _mm_cmpgt_epi32(abs_b, z)));
        bad = _mm_or_si128(bad, _mm_or_si128(sub_a, sub_b));
    }
    if (_mm_movemask_epi8(bad) & (k == 4 ? 0xFFFF : 0x00FF)) return 0;
    const __m128 fa = _mm_castsi128_ps(a), fb = _mm_castsi128_ps(b);
    const __m128i r = _mm_castps_si128(op == 0 ? _mm_cmpge_ps(fa, fb) : op == 1 ? _mm_cmpgt_ps(fa, fb) : _mm_cmpeq_ps(fa, fb));
    if (k == 4) _mm_storeu_si128((__m128i *)d, r); else a64_vst_lo64(d, r);
    return 1;
#else
    (void)c; (void)d; (void)n; (void)m; (void)k; (void)op;
    return 0;
#endif
}
/* Against +0.0 (VFCMPZ): the constant operand is neither a NaN nor a subnormal, so only the register side is tested.
   zfirst: the zero is the left operand (order matters for GE/GT). */
static inline __attribute__((always_inline)) int a64_vfcmp0(Ctx *c, uint64_t *d, const uint64_t *n, int k, int op, int zfirst) {
#if RECOMP_FPX_HOST == 2
    const __m128i a = _mm_loadu_si128((const __m128i *)n), z = _mm_setzero_si128();
    const __m128i abs_mask = _mm_set1_epi32(0x7fffffff), inf = _mm_set1_epi32(0x7f800000);
    const __m128i abs_a = _mm_and_si128(a, abs_mask);
    __m128i bad = _mm_cmpgt_epi32(abs_a, inf);   /* NaN */
    if (c->fpcr & (1ULL << 24)) {   /* FZ: a subnormal is flushed (and flagged) by the exact block */
        const __m128i sub_a = _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(a, inf), inf),
                                                _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(a, inf), z),
                                                              _mm_cmpgt_epi32(abs_a, z)));
        bad = _mm_or_si128(bad, sub_a);
    }
    if (_mm_movemask_epi8(bad) & (k == 4 ? 0xFFFF : 0x00FF)) return 0;
    const __m128 fa = _mm_castsi128_ps(a), fz = _mm_castsi128_ps(z);
    const __m128 x = zfirst ? fz : fa, y = zfirst ? fa : fz;
    const __m128i r = _mm_castps_si128(op == 0 ? _mm_cmpge_ps(x, y) : op == 1 ? _mm_cmpgt_ps(x, y) : _mm_cmpeq_ps(x, y));
    if (k == 4) _mm_storeu_si128((__m128i *)d, r); else a64_vst_lo64(d, r);
    return 1;
#else
    (void)c; (void)d; (void)n; (void)k; (void)op; (void)zfirst;
    return 0;
#endif
}
"""


def vectorize_fpx(text, vfpx=None, slow=None):
    text = vectorize_fcmp(text)
    if os.environ.get("A64_NO_VFPX"):
        return text
    if vfpx is None:
        vfpx = set()
    if slow is None:
        slow = {}
    if not os.environ.get("A64_NO_VFMIN"):
        text = vectorize_fminmax(text, vfpx, slow)
    if "a64_fpx_" not in text:
        return text
    if not os.environ.get("A64_NO_VFADDP"):
        text = vectorize_addp(text, vfpx, slow)
    if not os.environ.get("A64_NO_VFBYEL"):
        text = vectorize_byel(text, vfpx, slow)

    def add(m):
        lanes = VFPX_LANE.findall(m.group(3))
        ops = {op for _, _, op, _ in lanes}
        if len(lanes) not in (2, 4) or len(ops) != 1 or \
                any(not (int(i) == int(j) == int(r) == x) for x, (i, j, _, r) in enumerate(lanes)):
            return m.group(0)
        return "a64_vfpx_%s(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],%d);" % (ops.pop()[:5], m.group(4), m.group(1),
                                                                         m.group(2), len(lanes))

    text = VFPX_ADD.sub(add, text)
    return VFPX_MUL.sub(lambda m: "a64_vfpx_mul32(c,c->vreg[%s],c->vreg[%s],c->vreg[%s],4);"
                        % (m.group(3), m.group(1), m.group(2)), text)


# A64_LOCAL_FLAGS: the fast scalar FCMP as a code (0: the exact block; else 4 | lt | eq << 1), appended to a64_fpx.h
FCMPK_HEADER = r"""
static inline __attribute__((always_inline)) uint32_t a64_fcmp32k(Ctx *c, const void *pa, const void *pb) {
    uint32_t a, b;
    float fa, fb;
    memcpy(&a, pa, 4);
    memcpy(&b, pb, 4);
    memcpy(&fa, &a, 4);
    memcpy(&fb, &b, 4);
    if (__builtin_isunordered(fa, fb)) return 0;
    if ((c->fpcr & (1ULL << 24)) && ((a & 0x7fffffffu) - 1u < 0x7fffffu || (b & 0x7fffffffu) - 1u < 0x7fffffu)) return 0;
    return 4u | (uint32_t)(fa < fb) | (uint32_t)(fa == fb) << 1;
}
static inline __attribute__((always_inline)) uint32_t a64_fcmp64k(Ctx *c, const void *pa, const void *pb) {
    uint64_t a, b;
    double fa, fb;
    memcpy(&a, pa, 8);
    memcpy(&b, pb, 8);
    memcpy(&fa, &a, 8);
    memcpy(&fb, &b, 8);
    if (__builtin_isunordered(fa, fb)) return 0;
    if ((c->fpcr & (1ULL << 24)) && ((a & 0x7fffffffffffffffULL) - 1u < 0xfffffffffffffULL ||
                                     (b & 0x7fffffffffffffffULL) - 1u < 0xfffffffffffffULL)) return 0;
    return 4u | (uint32_t)(fa < fb) | (uint32_t)(fa == fb) << 1;
}
"""

BITOPS_HEADER = r"""
/* ---- W18 BitOps (AG_LIFT_BITOPS in a64_lift.py): RBIT, REV16, REV32, REV, CLZ and CLS as host intrinsics, with the
   AArch64 result (RBIT32 zero-extends, the REVs keep their container widths, CLZ(0) is the width, CLS the sign bit
   left out) ---- */
#ifndef __has_builtin
#define __has_builtin(x) 0
#endif
static inline __attribute__((always_inline)) uint64_t a64_bitrev64(uint64_t v) {
#if __has_builtin(__builtin_bitreverse64)
    return __builtin_bitreverse64(v);
#else
    v = ((v >> 1) & 0x5555555555555555ULL) | ((v & 0x5555555555555555ULL) << 1);
    v = ((v >> 2) & 0x3333333333333333ULL) | ((v & 0x3333333333333333ULL) << 2);
    v = ((v >> 4) & 0x0F0F0F0F0F0F0F0FULL) | ((v & 0x0F0F0F0F0F0F0F0FULL) << 4);
    return __builtin_bswap64(v);
#endif
}
static inline __attribute__((always_inline)) uint32_t a64_bitrev32(uint32_t v) {
#if __has_builtin(__builtin_bitreverse32)
    return __builtin_bitreverse32(v);
#else
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    v = ((v >> 4) & 0x0F0F0F0Fu) | ((v & 0x0F0F0F0Fu) << 4);
    return __builtin_bswap32(v);
#endif
}
static inline __attribute__((always_inline)) uint32_t a64_rev16_32(uint32_t v) {
    return (uint32_t)__builtin_bswap16((uint16_t)v) | (uint32_t)__builtin_bswap16((uint16_t)(v >> 16)) << 16;
}
static inline __attribute__((always_inline)) uint64_t a64_rev16_64(uint64_t v) {
    return (uint64_t)a64_rev16_32((uint32_t)v) | (uint64_t)a64_rev16_32((uint32_t)(v >> 32)) << 32;
}
static inline __attribute__((always_inline)) uint32_t a64_rev32_32(uint32_t v) { return __builtin_bswap32(v); }
static inline __attribute__((always_inline)) uint64_t a64_rev32_64(uint64_t v) {
    return (uint64_t)__builtin_bswap32((uint32_t)v) | (uint64_t)__builtin_bswap32((uint32_t)(v >> 32)) << 32;
}
static inline __attribute__((always_inline)) uint64_t a64_rev64(uint64_t v) { return __builtin_bswap64(v); }
#ifndef A64_CLZ32_DEFINED
#define A64_CLZ32_DEFINED
static inline __attribute__((always_inline)) uint32_t a64_clz32(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32u; }
#endif
static inline __attribute__((always_inline)) uint32_t a64_clz64(uint64_t v) { return v ? (uint32_t)__builtin_clzll(v) : 64u; }
static inline __attribute__((always_inline)) uint32_t a64_ctz32(uint32_t v) { return v ? (uint32_t)__builtin_ctz(v) : 32u; }
static inline __attribute__((always_inline)) uint32_t a64_ctz64(uint64_t v) { return v ? (uint32_t)__builtin_ctzll(v) : 64u; }
/* CLS: leading bits equal to the sign bit, the sign itself not counted (all zero -> width - 1) */
static inline __attribute__((always_inline)) uint32_t a64_cls32(uint32_t v) {
    const uint32_t t = v ^ (v << 1); return t ? (uint32_t)__builtin_clz(t) : 31u;
}
static inline __attribute__((always_inline)) uint32_t a64_cls64(uint64_t v) {
    const uint64_t t = v ^ (v << 1); return t ? (uint32_t)__builtin_clzll(t) : 63u;
}
"""
VFPX_HEADER = r"""
/* ---- 2/4-lane single-precision ops on SSE (vectorize_fpx in a64_lift.py): a lane kept only where the scalar fast
   path would keep it (the same tests, on every lane); otherwise each lane goes through its scalar helper ---- */
#if RECOMP_FPX_HOST == 2
static inline __m128i a64_v_ult(__m128i x, uint32_t k) {   /* unsigned x < k, per lane */
    return _mm_cmplt_epi32(_mm_xor_si128(x, _mm_set1_epi32((int)0x80000000u)), _mm_set1_epi32((int)(k ^ 0x80000000u)));
}
static inline __m128i a64_v_abs(__m128i x) { return _mm_and_si128(x, _mm_set1_epi32(0x7fffffff)); }
static inline __m128i a64_v_big(__m128i t) { return a64_v_ult(_mm_sub_epi32(a64_v_abs(t), _mm_set1_epi32(0x00800001)), 0x7effffffu); }
static inline __m128i a64_v_zero(__m128i x) { return _mm_cmpeq_epi32(a64_v_abs(x), _mm_setzero_si128()); }
static inline __m128i a64_v_nonfin(__m128i t) { const __m128i e = _mm_set1_epi32(0x7f800000); return _mm_cmpeq_epi32(_mm_and_si128(t, e), e); }
static inline __m128i a64_v_subn(__m128i x) { return a64_v_ult(_mm_sub_epi32(_mm_slli_epi32(x, 1), _mm_set1_epi32(1)), 0x00ffffffu); }
/* lanes that overflowed (an infinite result of finite operands), kept once FPSR.OFC is raised (FPX_FZ_HEADER) */
static inline __m128i a64_v_ovf(const Ctx *c, __m128i a, __m128i b, __m128i t) {
    if (!(c->fpsr & 4u)) return _mm_setzero_si128();
    const __m128i inf = _mm_cmpeq_epi32(a64_v_abs(t), _mm_set1_epi32(0x7f800000));
    return _mm_andnot_si128(_mm_or_si128(a64_v_nonfin(a), a64_v_nonfin(b)), inf);
}
#define A64_VFPX_SUM(name, op, scalar) \
static __attribute__((noinline, cold)) void a64_vfpx_##name##_lanes(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) { \
    uint32_t a[4], b[4], r[4] = {0}; memcpy(a, n, 16); memcpy(b, m, 16); \
    for (int j = 0; j < k; j++) r[j] = (uint32_t)scalar(c, a[j], b[j]); \
    memcpy(d, r, 16); } \
static inline __attribute__((always_inline)) void a64_vfpx_##name(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) { \
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) { \
        const __m128i a = _mm_loadu_si128((const __m128i *)n), b = _mm_loadu_si128((const __m128i *)m); \
        const __m128i t = _mm_castps_si128(op(_mm_castsi128_ps(a), _mm_castsi128_ps(b))); \
        __m128i bad = a64_v_nonfin(t), r = t; \
        if (RECOMP_FPX_FZ(c)) { \
            bad = _mm_or_si128(bad, _mm_or_si128(a64_v_subn(a), a64_v_subn(b))); \
            if (c->fpsr & 8u) { /* (flags raised: a sum below the normal range, exact there, is a zero of its sign) */ \
                const __m128i tiny = _mm_cmplt_epi32(a64_v_abs(t), _mm_set1_epi32(0x00800000)); \
                r = _mm_or_si128(_mm_andnot_si128(tiny, t), _mm_and_si128(tiny, _mm_and_si128(t, _mm_set1_epi32((int)0x80000000u)))); \
            } else { \
                bad = _mm_or_si128(bad, _mm_andnot_si128(_mm_or_si128(a64_v_big(t), a64_v_zero(t)), _mm_set1_epi32(-1))); \
            } \
        } \
        const int lanes = k == 4 ? 0xFFFF : 0x00FF; /* (overflowed lanes looked at only once a lane is out) */ \
        if (RECOMP_LIKELY(!(_mm_movemask_epi8(bad) & lanes)) || \
            !(_mm_movemask_epi8(_mm_andnot_si128(a64_v_ovf(c, a, b, t), bad)) & lanes)) { \
            if (k == 4) _mm_storeu_si128((__m128i *)d, r); else a64_vst_lo64(d, r); \
            return; } } \
    a64_vfpx_##name##_lanes(c, d, n, m, k); }
#else
#define A64_VFPX_SUM(name, op, scalar) \
static __attribute__((noinline)) void a64_vfpx_##name(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) { \
    uint32_t a[4], b[4], r[4] = {0}; memcpy(a, n, 16); memcpy(b, m, 16); \
    for (int j = 0; j < k; j++) r[j] = (uint32_t)scalar(c, a[j], b[j]); \
    memcpy(d, r, 16); }
#endif
"""
VFPX_MUL_HEADER = r"""
static __attribute__((noinline, cold)) void a64_vfpx_mul32_lanes(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m) {
    uint32_t a[4], b[4], r[4]; memcpy(a, n, 16); memcpy(b, m, 16);
    for (int j = 0; j < 4; j++) r[j] = (uint32_t)a64_fpx_mul32_fma32(c, a[j], b[j], (a[j] ^ b[j]) & 0x80000000u);
    memcpy(d, r, 16); }
static inline __attribute__((always_inline)) void a64_vfpx_mul32(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    (void)k;
#if RECOMP_FPX_HOST == 2
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) {
        const __m128i a = _mm_loadu_si128((const __m128i *)n), b = _mm_loadu_si128((const __m128i *)m);
        const __m128i t = _mm_castps_si128(_mm_mul_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)));
        /* kept: big, or a finite product of a zero (RECOMP_FPX_KEEP32); under FZ no subnormal operand */
        const __m128i keep = _mm_or_si128(a64_v_big(t), _mm_andnot_si128(a64_v_nonfin(t), _mm_or_si128(a64_v_zero(a), a64_v_zero(b))));
        __m128i bad = _mm_andnot_si128(keep, _mm_set1_epi32(-1)), r = t;
        if (RECOMP_FPX_FZ(c)) {
            bad = _mm_or_si128(bad, _mm_or_si128(a64_v_subn(a), a64_v_subn(b)));
            if (c->fpsr & 8u) {   /* (flags raised: a tiny product is a zero of its sign; the smallest normal: exact) */
                const __m128i abs_t = a64_v_abs(t), minn = _mm_set1_epi32(0x00800000);
                const __m128i tiny = _mm_cmplt_epi32(abs_t, minn);
                const __m128i fin = _mm_andnot_si128(a64_v_nonfin(t), _mm_set1_epi32(-1));
                bad = _mm_andnot_si128(_mm_and_si128(tiny, fin), bad);   /* (still bad if a subnormal operand) */
                bad = _mm_or_si128(bad, _mm_or_si128(a64_v_subn(a), a64_v_subn(b)));
                bad = _mm_or_si128(bad, _mm_cmpeq_epi32(abs_t, minn));
                r = _mm_or_si128(_mm_andnot_si128(tiny, t), _mm_and_si128(tiny, _mm_and_si128(t, _mm_set1_epi32((int)0x80000000u))));
            }
        }
        if (RECOMP_LIKELY(!_mm_movemask_epi8(bad)) || !_mm_movemask_epi8(_mm_andnot_si128(a64_v_ovf(c, a, b, t), bad))) {
            _mm_storeu_si128((__m128i *)d, r);
            return;
        }
    }
#endif
    a64_vfpx_mul32_lanes(c, d, n, m);
}
"""
VFPX_MINMAX_HEADER = r"""
/* ---- FMIN/FMAX .2S/.4S (vectorize_fminmax): one SSE min/max when no lane is a NaN (IOC/selection), no lane is a
   subnormal under FZ (IDC) and no lane is a +/-0 tie (SSE returns its second operand; ARM's zero rule differs).
   Anything else stays on the exact per-lane block. ---- */
static inline __attribute__((always_inline)) int a64_vfpx_minmax(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m,
                                                                 int k, int is_max) {
#if RECOMP_FPX_HOST == 2
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) {
        const __m128i a = _mm_loadu_si128((const __m128i *)n), b = _mm_loadu_si128((const __m128i *)m);
        const __m128i inf = _mm_set1_epi32(0x7f800000), sign = _mm_set1_epi32((int)0x80000000u);
        const __m128i abs_a = a64_v_abs(a), abs_b = a64_v_abs(b);
        __m128i bad = _mm_or_si128(_mm_cmpgt_epi32(abs_a, inf), _mm_cmpgt_epi32(abs_b, inf));   /* NaN */
        const __m128i tie = _mm_and_si128(_mm_and_si128(a64_v_zero(a), a64_v_zero(b)),
                                          _mm_cmpeq_epi32(_mm_and_si128(_mm_xor_si128(a, b), sign), sign));
        bad = _mm_or_si128(bad, tie);
        if (RECOMP_FPX_FZ(c)) bad = _mm_or_si128(bad, _mm_or_si128(a64_v_subn(a), a64_v_subn(b)));
        if (RECOMP_LIKELY(!(_mm_movemask_epi8(bad) & (k == 4 ? 0xFFFF : 0x00FF)))) {
            const __m128 fa = _mm_castsi128_ps(a), fb = _mm_castsi128_ps(b);
            const __m128i r = _mm_castps_si128(is_max ? _mm_max_ps(fa, fb) : _mm_min_ps(fa, fb));
            if (k == 4) _mm_storeu_si128((__m128i *)d, r); else a64_vst_lo64(d, r);
            return 1;
        }
    }
#else
    (void)c; (void)d; (void)n; (void)m; (void)k; (void)is_max;
#endif
    return 0;
}
"""
VFPX_ADDP_HEADER = r"""
/* ---- FADDP .2S/.4S (vectorize_addp): the same two adds an input half, one SSE add pair when every used pair would have
   taken the scalar add's fast path; 0 leaves the per-lane exact block to run. ---- */
static inline __attribute__((always_inline)) int a64_vfpx_addp32(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
#if RECOMP_FPX_HOST == 2
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) {
        const __m128 fa = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)n));
        const __m128 fb = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)m));
        /* {a0,a2,b0,b2} and {a1,a3,b1,b3}: their sum is {a0+a1, a2+a3, b0+b1, b2+b3} */
        const __m128 pa = _mm_shuffle_ps(fa, fb, _MM_SHUFFLE(2, 0, 2, 0));
        const __m128 pb = _mm_shuffle_ps(fa, fb, _MM_SHUFFLE(3, 1, 3, 1));
        const __m128 t = _mm_add_ps(pa, pb);
        const __m128i ti = _mm_castps_si128(t), pai = _mm_castps_si128(pa), pbi = _mm_castps_si128(pb);
        __m128i bad = a64_v_nonfin(ti);   /* kept only when the scalar add's fast path would keep it */
        if (RECOMP_FPX_FZ(c)) {
            bad = _mm_or_si128(bad, _mm_or_si128(a64_v_subn(pai), a64_v_subn(pbi)));
            bad = _mm_or_si128(bad, _mm_andnot_si128(_mm_or_si128(a64_v_big(ti), a64_v_zero(ti)),
                                                     _mm_set1_epi32(-1)));
        }
        /* (k == 2 uses only the a and b low pairs, lanes 0 and 2 of t: check them with the mask after moving lane 2 down) */
        if (k == 2) bad = _mm_shuffle_epi32(bad, _MM_SHUFFLE(3, 2, 2, 0));
        if (RECOMP_LIKELY(!(_mm_movemask_epi8(bad) & (k == 4 ? 0xFFFF : 0x00FF)))) {
            if (k == 4) _mm_storeu_si128((__m128i *)d, _mm_castps_si128(t));
            else a64_vst_lo64(d, _mm_castps_si128(_mm_shuffle_ps(t, t, _MM_SHUFFLE(3, 3, 2, 0))));
            return 1;
        }
    }
#else
    (void)c; (void)d; (void)n; (void)m; (void)k;
#endif
    return 0;
}
"""
VFPX_BYEL_HEADER = r"""
/* ---- FMUL/FMLA by indexed element (vectorize_byel): one broadcast lane, one SSE multiply or fused multiply-add a lane,
   kept only where the scalar helper's fast path would keep it (RECOMP_FPX_KEEP32, and under FZ no subnormal operand);
   0 leaves the scalar loop (the exact block) to run. ---- */
#if RECOMP_FPX_HOST == 2 && defined(__FMA__)
#include <immintrin.h>
#endif
static inline __attribute__((always_inline)) int a64_vfpx_mul32_lane(Ctx *c, uint64_t *d, const uint64_t *n,
                                                                     const void *mb, int k) {
#if RECOMP_FPX_HOST == 2
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) {
        uint32_t b; memcpy(&b, mb, 4);
        const __m128i a = _mm_loadu_si128((const __m128i *)n), bv = _mm_set1_epi32((int)b);
        const __m128i t = _mm_castps_si128(_mm_mul_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(bv)));
        const __m128i keep = _mm_or_si128(a64_v_big(t), _mm_andnot_si128(a64_v_nonfin(t), _mm_or_si128(a64_v_zero(a), a64_v_zero(bv))));
        __m128i bad = _mm_andnot_si128(keep, _mm_set1_epi32(-1));
        if (RECOMP_FPX_FZ(c)) bad = _mm_or_si128(bad, _mm_or_si128(a64_v_subn(a), a64_v_subn(bv)));
        if (RECOMP_LIKELY(!(_mm_movemask_epi8(bad) & (k == 4 ? 0xFFFF : 0x00FF)))) {
            if (k == 4) _mm_storeu_si128((__m128i *)d, t); else a64_vst_lo64(d, t);
            return 1;
        }
    }
#else
    (void)c; (void)d; (void)n; (void)mb; (void)k;
#endif
    return 0;
}
static inline __attribute__((always_inline)) int a64_vfpx_fma32(Ctx *c, uint64_t *d, const uint64_t *n,
                                                                const void *mb, int k) {
#if RECOMP_FPX_HOST == 2 && defined(__FMA__)
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) {
        uint32_t b; memcpy(&b, mb, 4);
        const __m128i a = _mm_loadu_si128((const __m128i *)n), bv = _mm_set1_epi32((int)b);
        const __m128i z = _mm_loadu_si128((const __m128i *)d);
        const __m128i t = _mm_castps_si128(_mm_fmadd_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(bv), _mm_castsi128_ps(z)));
        const __m128i keep = _mm_or_si128(a64_v_big(t), _mm_andnot_si128(a64_v_nonfin(t), _mm_or_si128(a64_v_zero(a), a64_v_zero(bv))));
        __m128i bad = _mm_andnot_si128(keep, _mm_set1_epi32(-1));
        if (RECOMP_FPX_FZ(c)) bad = _mm_or_si128(bad, _mm_or_si128(_mm_or_si128(a64_v_subn(a), a64_v_subn(bv)), a64_v_subn(z)));
        if (RECOMP_LIKELY(!(_mm_movemask_epi8(bad) & (k == 4 ? 0xFFFF : 0x00FF)))) {
            if (k == 4) _mm_storeu_si128((__m128i *)d, t); else a64_vst_lo64(d, t);
            return 1;
        }
    }
#else
    (void)c; (void)d; (void)n; (void)mb; (void)k;
#endif
    return 0;
}
"""
VINTX_HEADER = r"""
/* ---- W19 integer vector ADD/SUB/MUL (a64_lift.py: vectorize_vint, AG_LIFT_VINT): exact wrapping arithmetic, one
   SSE2 op a vector (the scalar loop on other hosts), with no fallback. ---- */
#if RECOMP_FPX_HOST == 2
static inline __attribute__((always_inline)) __m128i a64_vintx_mullo32(__m128i a, __m128i b) {
#if defined(__SSE4_1__)
    return _mm_mullo_epi32(a, b);
#else
    const __m128i lo = _mm_mul_epu32(a, b);
    const __m128i hi = _mm_mul_epu32(_mm_srli_si128(a, 4), _mm_srli_si128(b, 4));
    return _mm_unpacklo_epi32(_mm_shuffle_epi32(lo, _MM_SHUFFLE(0, 0, 2, 0)),
                              _mm_shuffle_epi32(hi, _MM_SHUFFLE(0, 0, 2, 0)));
#endif
}
static inline __attribute__((always_inline)) __m128i a64_vintx_mullo8(__m128i a, __m128i b) {
    const __m128i m = _mm_set1_epi16(0x00ff);
    const __m128i e = _mm_mullo_epi16(_mm_and_si128(a, m), _mm_and_si128(b, m));
    const __m128i o = _mm_mullo_epi16(_mm_srli_epi16(a, 8), _mm_srli_epi16(b, 8));
    return _mm_or_si128(_mm_and_si128(e, m), _mm_slli_epi16(_mm_and_si128(o, m), 8));
}
#define A64_VINTX_BIN(name, simd) \
static inline __attribute__((always_inline)) void a64_vintx_##name(Ctx *c, uint64_t *d, const uint64_t *n, \
                                                                   const uint64_t *m, int bytes) { \
    (void)c; \
    const __m128i a = _mm_loadu_si128((const __m128i *)n), b = _mm_loadu_si128((const __m128i *)m); \
    const __m128i r = (simd); \
    if (bytes == 16) _mm_storeu_si128((__m128i *)d, r); else a64_vst_lo64(d, r); }
A64_VINTX_BIN(add8, _mm_add_epi8(a, b))
A64_VINTX_BIN(add16, _mm_add_epi16(a, b))
A64_VINTX_BIN(add32, _mm_add_epi32(a, b))
A64_VINTX_BIN(add64, _mm_add_epi64(a, b))
A64_VINTX_BIN(sub8, _mm_sub_epi8(a, b))
A64_VINTX_BIN(sub16, _mm_sub_epi16(a, b))
A64_VINTX_BIN(sub32, _mm_sub_epi32(a, b))
A64_VINTX_BIN(sub64, _mm_sub_epi64(a, b))
A64_VINTX_BIN(mul8, a64_vintx_mullo8(a, b))
A64_VINTX_BIN(mul16, _mm_mullo_epi16(a, b))
A64_VINTX_BIN(mul32, a64_vintx_mullo32(a, b))
#undef A64_VINTX_BIN
#else
#define A64_VINTX_BIN(name, ty, expr) \
static inline __attribute__((always_inline)) void a64_vintx_##name(Ctx *c, uint64_t *d, const uint64_t *n, \
                                                                   const uint64_t *m, int bytes) { \
    (void)c; \
    ty a[16 / sizeof(ty)], b[16 / sizeof(ty)], r[16 / sizeof(ty)]; \
    const int cnt = bytes / (int)sizeof(ty); \
    uint64_t out[2] = {0, 0}; \
    memcpy(a, n, bytes); memcpy(b, m, bytes); \
    for (int j = 0; j < cnt; j++) r[j] = (ty)(expr); \
    memcpy(out, r, bytes); a64_vset128(d, out[0], out[1]); }
A64_VINTX_BIN(add8, uint8_t, a[j] + b[j])
A64_VINTX_BIN(add16, uint16_t, a[j] + b[j])
A64_VINTX_BIN(add32, uint32_t, a[j] + b[j])
A64_VINTX_BIN(add64, uint64_t, a[j] + b[j])
A64_VINTX_BIN(sub8, uint8_t, a[j] - b[j])
A64_VINTX_BIN(sub16, uint16_t, a[j] - b[j])
A64_VINTX_BIN(sub32, uint32_t, a[j] - b[j])
A64_VINTX_BIN(sub64, uint64_t, a[j] - b[j])
A64_VINTX_BIN(mul8, uint8_t, (unsigned)a[j] * (unsigned)b[j])
A64_VINTX_BIN(mul16, uint16_t, (unsigned)a[j] * (unsigned)b[j])
A64_VINTX_BIN(mul32, uint32_t, a[j] * b[j])
#undef A64_VINTX_BIN
#endif
"""
VFPX_FMA_REG_HEADER = r"""
/* ---- FMLA/FMLS by register .2S/.4S (vectorize_vfma_reg, AG_LIFT_VFMA): one SSE FMA with the scalar helper's
   per-lane keep test; a rejected lane runs the scalar loop out of line, exactly as before. ---- */
static __attribute__((noinline, cold)) void a64_vfpx_fma32_reg_lanes(Ctx *c, uint64_t *d, const uint64_t *n,
                                                                     const uint64_t *m, int bytes, int fmls) {
    uint32_t a[4], b[4], z[4], r[4];
    const int cnt = bytes / 4;
    memcpy(a, n, 16); memcpy(b, m, 16); memcpy(z, d, 16);
    for (int j = 0; j < cnt; j++)
        r[j] = (uint32_t)a64_fpx_fma32_fma32(c, fmls ? (a[j] ^ 0x80000000u) : a[j], b[j], z[j]);
    if (bytes == 16) memcpy(d, r, 16); else { uint64_t v = 0; memcpy(&v, r, 8); a64_vset64(d, v); }
}
static inline __attribute__((always_inline)) void a64_vfpx_fma32_reg(Ctx *c, uint64_t *d, const uint64_t *n,
                                                                     const uint64_t *m, int bytes, int fmls) {
    (void)c;
#if RECOMP_FPX_HOST == 2 && defined(__FMA__)
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) {
        const __m128i a = _mm_loadu_si128((const __m128i *)n), b = _mm_loadu_si128((const __m128i *)m);
        const __m128i z = _mm_loadu_si128((const __m128i *)d);
        const __m128 t = fmls ? _mm_fnmadd_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _mm_castsi128_ps(z))
                              : _mm_fmadd_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _mm_castsi128_ps(z));
        const __m128i ti = _mm_castps_si128(t);
        const __m128i keep = _mm_or_si128(a64_v_big(ti), _mm_andnot_si128(a64_v_nonfin(ti),
                                                                         _mm_or_si128(a64_v_zero(a), a64_v_zero(b))));
        __m128i bad = _mm_andnot_si128(keep, _mm_set1_epi32(-1));
        if (RECOMP_FPX_FZ(c))
            bad = _mm_or_si128(bad, _mm_or_si128(_mm_or_si128(a64_v_subn(a), a64_v_subn(b)), a64_v_subn(z)));
        if (RECOMP_LIKELY(!(_mm_movemask_epi8(bad) & (bytes == 16 ? 0xFFFF : 0x00FF)))) {
            if (bytes == 16) _mm_storeu_si128((__m128i *)d, ti); else a64_vst_lo64(d, ti);
            return;
        }
    }
#endif
    a64_vfpx_fma32_reg_lanes(c, d, n, m, bytes, fmls);
}
"""
VFPX_DIV_HEADER = r"""
/* ---- FDIV by register .2S/.4S (vectorize_vdiv, AG_LIFT_VFDIV): one SSE divide with the scalar helper's per-lane
   keep test (RECOMP_FPX_KEEPDIV32 and, under FZ, no subnormal operand); a rejected lane runs the scalar loop. ---- */
static __attribute__((noinline, cold)) void a64_vfpx_div32_lanes(Ctx *c, uint64_t *d, const uint64_t *n,
                                                                 const uint64_t *m, int bytes) {
    uint32_t a[4], b[4], r[4];
    const int cnt = bytes / 4;
    memcpy(a, n, 16); memcpy(b, m, 16);
    for (int j = 0; j < cnt; j++) r[j] = (uint32_t)a64_fpx_div32_div32(c, a[j], b[j]);
    if (bytes == 16) memcpy(d, r, 16); else { uint64_t v = 0; memcpy(&v, r, 8); a64_vset64(d, v); }
}
static inline __attribute__((always_inline)) void a64_vfpx_div32(Ctx *c, uint64_t *d, const uint64_t *n,
                                                                 const uint64_t *m, int bytes) {
    (void)c;
#if RECOMP_FPX_HOST == 2
    if (RECOMP_LIKELY(RECOMP_FPX_OPEN(c))) {
        const __m128i a = _mm_loadu_si128((const __m128i *)n), b = _mm_loadu_si128((const __m128i *)m);
        const __m128i ti = _mm_castps_si128(_mm_div_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)));
        const __m128i keep = _mm_or_si128(a64_v_big(ti), _mm_andnot_si128(a64_v_nonfin(ti), a64_v_zero(a)));
        __m128i bad = _mm_andnot_si128(keep, _mm_set1_epi32(-1));
        if (RECOMP_FPX_FZ(c)) bad = _mm_or_si128(bad, _mm_or_si128(a64_v_subn(a), a64_v_subn(b)));
        if (RECOMP_LIKELY(!(_mm_movemask_epi8(bad) & (bytes == 16 ? 0xFFFF : 0x00FF)))) {
            if (bytes == 16) _mm_storeu_si128((__m128i *)d, ti); else a64_vst_lo64(d, ti);
            return;
        }
    }
#endif
    a64_vfpx_div32_lanes(c, d, n, m, bytes);
}
"""


# Results past the fast path's range once their flags are already raised (TOTK's threads: FPSR = 0x9f, every cumulative
# flag set; FPCR.FZ = 1). Overflow (OFC raised): an infinite result of finite operands is the native one, the
# round-to-nearest ±inf (~1M multiplies a second at the castle went through the exact body for it). Flush-to-zero (UFC
# raised): a result below the normal range is the native one flushed to a zero of its sign. Sums are exact there (a
# tiny sum of normal numbers is a subnormal exactly), products flush when the exact product is tiny, which the native
# result shows unless it rounded up to the smallest normal (then the exact body decides). No subnormal operand (those
# flush first).
FPX_FZ_HEADER = r"""
#define A64_FPX_FZ_OPEN(c) (RECOMP_FPX_OPEN(c) && ((c)->fpsr & 0xCu))
static inline __attribute__((always_inline)) int a64_fpx_fz_result(const Ctx *c, uint64_t a, uint64_t b, uint64_t t, int mul, uint64_t *v) {
    const uint32_t m = (uint32_t)t & 0x7fffffffu;
    if (m == 0x7f800000u) return (c->fpsr & 4u) && RECOMP_FPX_FIN32(a) && RECOMP_FPX_FIN32(b) ? (*v = t, 1) : 0;
    if (!RECOMP_FPX_FZ(c) || !(c->fpsr & 8u) || m > 0x7f800000u || RECOMP_FPX_SUBN32(a) || RECOMP_FPX_SUBN32(b)) return 0;
    if (m >= 0x00800000u) return (mul && m == 0x00800000u) ? 0 : (*v = t, 1);
    *v = t & 0x80000000u;
    return 1;
}
#if RECOMP_FPX_HOST
static inline __attribute__((always_inline)) int a64_fpx_fz_add32(const Ctx *c, uint64_t a, uint64_t b, uint64_t *v) {
    return a64_fpx_fz_result(c, a, b, recomp_fpx_fb(recomp_fpx_f(a) + recomp_fpx_f(b)), 0, v); }
static inline __attribute__((always_inline)) int a64_fpx_fz_sub32(const Ctx *c, uint64_t a, uint64_t b, uint64_t *v) {
    return a64_fpx_fz_result(c, a, b, recomp_fpx_fb(recomp_fpx_f(a) - recomp_fpx_f(b)), 0, v); }
static inline __attribute__((always_inline)) int a64_fpx_fz_mul32(const Ctx *c, uint64_t a, uint64_t b, uint64_t *v) {
    return a64_fpx_fz_result(c, a, b, recomp_fpx_fb(recomp_fpx_f(a) * recomp_fpx_f(b)), 1, v); }
#else
static inline int a64_fpx_fz_add32(const Ctx *c, uint64_t a, uint64_t b, uint64_t *v) { (void)c; (void)a; (void)b; (void)v; return 0; }
static inline int a64_fpx_fz_sub32(const Ctx *c, uint64_t a, uint64_t b, uint64_t *v) { (void)c; (void)a; (void)b; (void)v; return 0; }
static inline int a64_fpx_fz_mul32(const Ctx *c, uint64_t a, uint64_t b, uint64_t *v) { (void)c; (void)a; (void)b; (void)v; return 0; }
#endif
"""


# Hot functions (A64_HOT_FUNCS=<file>: one function name a line, e.g. the hottest few hundred of a HOS_PROFILE_PCS or
# HOS_PROFILE_ORDER profile; ~70% of TOTK's lifted-code time is in its 300 hottest) call the scalar FP helpers' inline
# copy: a call makes the caller store and reload the guest registers it keeps in host registers around every float
# op; inlining the fast path everywhere made the exe 40% bigger and slower (RX_FPX_INLINE, build.py).
HOT_FPX = re.compile(r"\ba64_fpx_(?!hot_|fz_)(\w+)\(c,")


def hot_functions():
    path = os.environ.get("A64_HOT_FUNCS")
    if not path:
        return set()
    return {w for line in open(path) for w in line.split()[:1] if w.startswith("f_")}


# Profile-guided devirtualization (A64_DEVIRT=<file>: "site target" a line, hex, from scripts/devirt.py over an
# A64_SITE_PROFILE run): a BLR at a listed site compares its target with the one the profile saw there almost always and
# calls that function directly, so the ThinLTO link can inline it (C++ virtual calls: getters, small overrides); any
# other target still goes through A64_ICALL. Measured 2026-10-22 (TOTK castle, 3 interleaved rounds): ~100k indirect
# calls a frame, 7799 sites listed covering 88% of them; 73.6 -> 73.5 fps, game threads -0.3 ms CPU a frame (noise):
# a site's cached indirect call is already well predicted. Not on by default.
def devirt_sites():
    path = os.environ.get("A64_DEVIRT")
    if not path:
        return {}
    sites = {}
    for line in open(path):
        p = line.split()
        if len(p) >= 2 and not line.startswith("#"):
            sites[int(p[0], 16)] = int(p[1], 16)
    return sites


def fpx_header(used, vfpx=None, slow=None, vint=None, vsimd2=None, vsimd3=None):
    out = ["/* Generated by a64_lift.py: one helper per FPX1 guard shape (see FPX_GUARD). A64_FPX_FN decides whether",
           "   the guard is inlined (fast code, slow compile) or called (default). */",
           "#ifndef A64_FPX_FN", "#define A64_FPX_FN static __attribute__((noinline))", "#endif",
           FPX_FZ_HEADER]
    for fast, exact, nf, ne in sorted(used):
        params = ", ".join("uint64_t a%d" % i for i in range(ne))
        fz = ""
        if fast in ("add32", "sub32", "mul32"):
            fz = "if (A64_FPX_FZ_OPEN(c) && a64_fpx_fz_%s(c, a0, a1, &v)) return v; " % fast
        out.append("A64_FPX_FN uint64_t a64_fpx_%s_%s(Ctx *c, %s) { uint64_t v; "
                   "if (RECOMP_FPX_OPEN(c) && RECOMP_LIKELY(recomp_fpx_%s(%s, RECOMP_FPX_FZ(c), &v))) return v; "
                   "%sreturn recomp_fpe_%s(c, %s); }" % (fast, exact, params, fast,
                                                          ", ".join("a%d" % i for i in range(nf)), fz, exact,
                                                          ", ".join("a%d" % i for i in range(ne))))
        # (the hot functions' copy, see HOT_FPX: the fast path inline, everything else through the helper)
        out.append("static inline __attribute__((always_inline)) uint64_t a64_fpx_hot_%s_%s(Ctx *c, %s) { uint64_t v; "
                   "if (RECOMP_FPX_OPEN(c) && RECOMP_LIKELY(recomp_fpx_%s(%s, RECOMP_FPX_FZ(c), &v))) return v; "
                   "return a64_fpx_%s_%s(c, %s); }" % (fast, exact, params, fast, ", ".join("a%d" % i for i in range(nf)),
                                                       fast, exact, ", ".join("a%d" % i for i in range(ne))))
    out.append(VSET_HEADER)
    out.append(VFCMP_HEADER)
    vfpx = vfpx or set()
    if vfpx or any(e[:2] in (("add32", "add32"), ("sub32", "sub32"), ("mul32", "fma32")) for e in used):
        out.append(VFPX_HEADER)
        if ("add32", "add32", 2, 2) in used:
            out.append("A64_VFPX_SUM(add32, _mm_add_ps, a64_fpx_add32_add32)")
        if ("sub32", "sub32", 2, 2) in used:
            out.append("A64_VFPX_SUM(sub32, _mm_sub_ps, a64_fpx_sub32_sub32)")
        if ("mul32", "fma32", 2, 3) in used:
            out.append(VFPX_MUL_HEADER)
    if "vfminmax" in vfpx:
        out.append(VFPX_MINMAX_HEADER)
    if "vfaddp" in vfpx:
        out.append(VFPX_ADDP_HEADER)
    if vfpx & {"vfmul32_lane", "vffma32"}:
        out.append(VFPX_BYEL_HEADER)
    if vfpx & {"vffma32_reg", "vfmls32_reg"}:
        out.append(VFPX_FMA_REG_HEADER)
    if "vfdiv32" in vfpx:
        out.append(VFPX_DIV_HEADER)
    if vint:
        out.append(VINTX_HEADER)
    # (AG_LIFT_FPX_SLOW: the exact per-lane fallbacks, one per shape the vectorizers turned into a guarded call)
    for name in sorted(slow or {}):
        params, body = slow[name]
        out.append("static __attribute__((noinline, cold)) void %s(%s) { %s }" % (name, params, body))
    if bitops_on():
        out.append(BITOPS_HEADER)
    if vsimd2:
        out.append(VSIMD2_HEADER)
    if vsimd3:
        out.append(VSIMD3_HEADER)
    return "\n".join(out) + "\n"


class Lifter:
    def __init__(self, img, comments=False):
        self.img = img
        self.entries = set(img.entries) | set(img.hooks)
        self.hooks = dict(img.hooks)
        self.names = getattr(img, "names", {}) or {}
        self.comments = comments
        # (hookshot) C emitted right after the instruction at a guest address ({pc: text}): a game patch that adds to an
        # instruction instead of replacing a function (nx2/oot_wide.py). Only after plain instructions (kind "op")
        self.after = {}
        # (afterglow) C run before the instruction at a guest address ({pc: fn(lifter, pc, i, labels, body) -> text}): the
        # address hooks of lifter/addr_hooks.py. After the label, so a branch to the address runs it too
        self.before = {}
        self.funcs = {}       # entry -> (body {pc: kind}, labels set)
        self.jt = {}          # br pc -> [targets]
        self.jt_missing = {}      # br pc -> its register, for BRs whose table address was not found
        self.ijump = Counter()
        self.unhandled = Counter()
        self.plt = {}         # stub entry -> final target
        self.stats = Counter()
        self.no_local = set()   # functions whose registers stay in the context (A64_LOCAL_REGS; code spliced in)
        # function starts from unwind info bound jump-table targets; without them, every entry does
        self.eh_starts = sorted(getattr(img, "eh_starts", None) or self.entries)
        self.devirt = devirt_sites()   # BLR pc -> its usual target (A64_DEVIRT)

    # ---- discovery ----------------------------------------------------------------------------------
    def discover(self, max_insns=0):
        for e in sorted(self.entries):
            if e in self.hooks:
                continue
            self.funcs[e] = self.walk(e)
        # A table found through another switch's edges needs those resolved first: retry the misses once with
        # every function's tables known, and re-walk the functions that contain a newly resolved one.
        missing, self.jt_missing = dict(self.jt_missing), {}
        self.__dict__.pop("_preds", None)
        redo = set()
        for pc, reg in missing.items():
            targets = self.jump_table(pc, reg)
            if targets:
                self.jt[pc] = targets
                redo |= {e for e, (body, _) in self.funcs.items() if pc in body}
        for e in redo:
            self.funcs[e] = self.walk(e)
        self.stats["jt_second_pass"] = len(missing) - len(self.jt_missing)
        self.stats["jt_no_table"] = len(self.jt_missing)
        if max_insns:
            self.split_large(max_insns)
        for e in self.funcs:
            t = self.plt_target(e)
            if t is not None:
                self.plt[e] = t
        self.find_setjmp_owners()   # (after the PLT stubs: their callees are resolved through them)

    SETJMP_NAMES = ("__setjmp", "setjmp", "_setjmp")

    def find_setjmp_owners(self):
        """(hookshot) the functions that call __setjmp, with the call's return addresses: entries (walked here), so
        a longjmp can run the owner's code after its setjmp (emit_function wraps the owner: setjmp_wrapper)"""
        self.setjmp_owner = {}
        for e, (body, _) in list(self.funcs.items()):
            for pc, (k, w) in body.items():
                if k[0] == "bl" and self.names.get(self.plt_final(k[1])) in self.SETJMP_NAMES:
                    self.setjmp_owner.setdefault(e, []).append(pc + 4)
        for rets in self.setjmp_owner.values():
            for r in rets:
                if r not in self.funcs:
                    self.entries.add(r)
                    self.funcs[r] = self.walk(r)
        self.stats["setjmp_owners"] = len(self.setjmp_owner)

    def split_large(self, max_insns):
        """Give functions longer than max_insns extra entries, about every max_insns / 2 instructions, only where
        no branch of the function crosses the cut (so neither half re-walks code of the other). Extra entries are
        always correct in this model: control reaching one tail-calls it. A cut trades one direct tail call for
        compile time, which grows faster than linearly with function size at -O1 (TOTK's largest function is
        18,156 instructions). Functions that are one big loop or switch cannot be cut and stay whole."""
        new = set()
        for e, (body, _) in self.funcs.items():
            if len(body) <= max_insns:
                continue
            pcs = sorted(body)
            diff = [0] * (len(pcs) + 1)
            for pc, (k, _w) in body.items():
                targets = [k[1]] if k[0] in ("b", "bcond", "cbz", "tbz") else self.jt.get(pc, []) if k[0] == "br" else []
                for t in targets:
                    if t not in body or t == pc:
                        continue
                    if t > pc:      # forward: a cut strictly between pc and t splits the edge
                        lo, hi = bisect.bisect_right(pcs, pc), bisect.bisect_left(pcs, t)
                    else:           # backward: a cut in (t, pc] puts the branch after the cut and its target before
                        lo, hi = bisect.bisect_right(pcs, t), bisect.bisect_right(pcs, pc)
                    if lo < hi:
                        diff[lo] += 1
                        diff[hi] -= 1
            step = max_insns // 2
            last, cover = 0, 0
            for i, pc in enumerate(pcs):
                cover += diff[i]
                if i - last >= step and cover == 0 and i and pcs[i - 1] == pc - 4:
                    new.add(pc)
                    last = i
        new -= self.entries
        if not new:
            return
        self.entries |= new
        self.stats["split_entries"] += len(new)
        affected = {e for e, (body, _) in self.funcs.items() if not new.isdisjoint(body.keys())}
        for a in sorted(new | affected):
            self.funcs[a] = self.walk(a)

    def walk(self, entry):
        img, entries = self.img, self.entries
        catch = getattr(self, "v8_catch", None) or {}   # (afterglow: lifter/v8catch.py, call pc -> its V8 handler)
        body, labels, todo = {}, set(), [entry]

        def visit(t):
            if t != entry and t in entries:
                return
            if img.in_code(t):
                labels.add(t)
                todo.append(t)

        while todo:
            pc = todo.pop()
            while pc not in body:
                if (pc != entry and pc in entries) or not img.in_code(pc):
                    break
                w = img.word(pc)
                k = classify(w, pc)
                body[pc] = (k, w)
                kind = k[0]
                if kind == "b":
                    visit(k[1])
                    break
                if kind in ("bcond", "cbz", "tbz"):
                    visit(k[1])
                elif kind == "br":
                    targets = self.jump_table(pc, k[1])
                    if targets:
                        self.jt[pc] = targets
                        self.add_jt_edges(pc, targets)
                        for t in targets:
                            visit(t)
                    break
                elif kind in ("ret", "trap"):
                    break
                elif pc in catch and kind in ("bl", "blr"):
                    visit(catch[pc])   # (the call's exception edge: its handler is a label here, emit_function goes there)
                pc += 4
        return body, labels

    # ---- jump tables ---------------------------------------------------------------------------------
    def jump_table(self, br_pc, reg, window=32):
        """Symbolically run the straight-line code before a BR. Recognises LLVM's AArch64 tables: the target is
        base + (entry << k), entry loaded from a constant table. Seen in TOTK:
          - the table address hoisted out of the window (loop-invariant): found by scanning further back;
          - the bound on a copy of the index (mov w8, w26 / and x12, x1, #0xff) or set by CCMP;
          - no bound at all (index from cset/bfi): entries are read until one leaves the function.
          - one register holding a different table on each path into a shared dispatch: every constant reaching
            the br through the CFG is a candidate (reaching_constants).
        Targets must lie in the containing function ([start, next .eh_frame function start))."""
        img = self.img
        R = {}
        bound = None
        bounds = {}   # register -> number of table entries its value can index (cmp + b.hi/b.hs, and-mask, copies)
        for pc in range(br_pc - 4 * window, br_pc, 4):
            if not img.in_code(pc):
                R.clear()
                bounds.clear()
                continue
            w = img.word(pc)
            if (w & 0xFC000000) == 0x14000000 or (w & 0xFFFFFC1F) in (0xD65F0000, 0xD61F0000):
                # ret / b / br: what follows is reached from elsewhere, so nothing above is known there
                R.clear()
                bounds.clear()
                continue
            d = w & 31
            n = (w >> 5) & 31
            m = (w >> 16) & 31
            # index bounds, tracked beside the values
            if (w & 0x7F80001F) == 0x7100001F or (w & 0x7FE00C10) == 0x7A400800:      # CMP / CCMP #imm
                last_cmp = (n, (w >> 10) & 0xFFF if (w & 0x7F80001F) == 0x7100001F else (w >> 16) & 31)
                bounds["cmp"] = last_cmp
            elif (w & 0xFF00001F) in (0x54000008, 0x54000002) and "cmp" in bounds:       # B.HI / B.HS
                r, imm = bounds["cmp"]
                bounds[r] = imm + 1 if (w & 15) == 8 else imm
            elif (w & 0x7F800000) == 0x12000000 and not (w >> 16) & 63:                    # AND #(2^k - 1)
                imms, nbit = (w >> 10) & 63, (w >> 22) & 1
                if (nbit or not w >> 31) and imms < 31:
                    bounds[d] = 1 << (imms + 1)
                else:
                    bounds.pop(d, None)
            elif (w & 0x7FE0FFE0) == 0x2A0003E0:                                           # MOV Wd/Xd, Wm/Xm
                if m in bounds:
                    bounds[d] = bounds[m]
                else:
                    bounds.pop(d, None)
            elif d != 31 and self.writes(w, d):
                bounds.pop(d, None)
            if (w & 0x9F000000) == 0x90000000:                                   # ADRP
                imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)
                R[d] = ("c", (pc & ~0xFFF) + (sx(imm, 21) << 12))
            elif (w & 0x9F000000) == 0x10000000:                                 # ADR
                imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)
                R[d] = ("c", pc + sx(imm, 21))
            elif (w & 0xFF800000) == 0x91000000:                                 # ADD Xd, Xn, #imm{, lsl 12}
                v = R.get(n, ("reg", n))
                imm = ((w >> 10) & 0xFFF) << (12 if w & (1 << 22) else 0)
                if v and v[0] == "c":
                    R[d] = ("c", v[1] + imm)
                elif v and v[0] == "reg" and d == n:
                    R.pop(d, None)   # adrp before the window, add inside it: resolved at the br (reaching_constants)
                elif v and v[0] == "reg" and len(v) == 2:
                    R[d] = ("reg", n, imm)
                else:
                    R[d] = None
            elif (w & 0x3B200C00) == 0x38200800 and not (w >> 26) & 1:           # LDR* (register offset)
                size, opc, S = w >> 30, (w >> 22) & 3, (w >> 12) & 1
                v = R.get(n, ("reg", n))                                          # an undefined base: hoisted
                R[d] = ("ld", v, m, 1 << size, opc >= 2, size if S else 0) if opc != 0 and v else None
            elif (w & 0xFF200000) == 0x8B000000 and (w >> 22) & 3 == 0:          # ADD Xd, Xn, Xm, LSL #k
                R[d] = ("add", R.get(n), R.get(m), (w >> 10) & 63)
            elif (w & 0xFFE00000) == 0x8B200000:                                 # ADD Xd, Xn, Wm, <ext> #k
                R[d] = ("add", R.get(n), R.get(m), (w >> 10) & 7)
            elif (w & 0x7F80001F) == 0x7100001F:                                 # CMP Wn/Xn, #imm
                bound = {"imm": (w >> 10) & 0xFFF}
            elif (w & 0x7FE00C10) == 0x7A400800:                                 # CCMP Wn/Xn, #imm5, #nzcv, cond
                bound = {"imm": (w >> 16) & 31}
            elif (w & 0xFF00001F) in (0x54000008, 0x54000002) and bound and "count" not in bound:   # B.HI / B.HS
                bound["count"] = bound["imm"] + 1 if (w & 15) == 8 else bound["imm"]
            elif self.writes(w, d):
                # anything else that writes Xd forgets it (stores, compares, branches and SIMD ops do not)
                R[d] = None
            rt2 = (w >> 10) & 31
            if ((w >> 27) & 7) == 5 and (w >> 22) & 1 and not (w >> 26) & 1:   # LDP also writes Rt2
                R[rt2] = None
                bounds.pop(rt2, None)
        v = R.get(reg)
        if v and v[0] == "c":   # br to a code constant: `adr x19, label ... br x19` (a continuation in a register)
            lo, hi = self.function_extent(br_pc)
            if lo <= v[1] < hi and img.in_code(v[1]):
                self.stats["br_constant"] += 1
                return [v[1]]
            return None
        if not v or v[0] != "add":
            return self.adr_targets(br_pc, reg)
        a, b, k = v[1], v[2], v[3]
        if a and a[0] == "ld":
            a, b = b, a
        if not (a and a[0] == "c" and b and b[0] == "ld"):
            self.stats["jt_unrecognized"] += 1
            self.jt_missing[br_pc] = reg
            return None
        base, (_, table, idx, size, signed, _shift) = a[1], b
        if isinstance(bounds.get(idx), int):        # a bound on the very register that indexes the table wins
            bound = {"count": bounds[idx]}
        if table[0] == "reg":
            # The table address was set outside the window. Every ADRP(+ADD) constant reaching the br through the
            # function's CFG is a candidate (one register can hold a different table on each path into a shared
            # dispatch), plus the address-order guesses; the switch takes the union of their targets.
            reg_t = table[1]
            off = table[2] if len(table) > 2 else 0   # add xT, xN, #off in the window, xN set before it
            tables = set(self.reaching_constants(br_pc, reg_t))
            guess = self.hoisted_constant(br_pc, reg_t)   # from the br itself: the load does not write reg_t
            if guess is None:
                guess = self.function_constant(br_pc, reg_t)
            if guess is not None:
                tables.add(guess)
            tables = {t + off for t in tables}
            if not tables:
                self.stats["jt_no_table"] += 1
                self.jt_missing[br_pc] = reg
                return None
            if len(tables) > 1:
                self.stats["jt_multi_table"] += 1
        else:
            tables = {table[1]}
        lo, hi = self.function_extent(br_pc)
        count = bound.get("count") if bound else None
        if not (count and 0 < count <= 4096):
            count = None
        fmt = {1: "b", 2: "h", 4: "i", 8: "q"}[size]
        fmt = fmt if signed else fmt.upper()

        def read(table, limit, strict):
            out = []
            for i in range(limit):
                try:
                    e = struct.unpack("<" + fmt, img.read(table + i * size, size))[0]
                except ValueError:
                    break
                t = (base + (e << k)) & 0xFFFFFFFFFFFFFFFF
                if not (lo <= t < hi and img.in_code(t)):
                    if strict:
                        return None
                    break
                out.append(t)
            return out

        targets, bounded = [], True
        for table in sorted(tables):
            got = read(table, count, True) if count else None
            if got is None:
                # no bound, or one that over-reads into the next table: read until an entry leaves the function
                if count:
                    self.stats["jt_out_of_function"] += 1
                got = read(table, 256 if size == 1 else 1024, False)
                bounded = False
            targets += [t for t in got if t not in targets]
        if not targets:
            return None
        self.stats["jt_bounded" if bounded and count else "jt_unbounded"] += 1
        return targets

    def preds(self, lo, hi):
        """Predecessor map of the code in [lo, hi): fall-through, direct branches, and jump tables resolved so far.
        Cached per function extent."""
        cache = self.__dict__.setdefault("_preds", {})
        if lo in cache:
            return cache[lo]
        img = self.img
        p = {}
        for pc in range(lo, hi, 4):
            if not img.in_code(pc):
                continue
            k = classify(img.word(pc), pc)
            kind = k[0]
            if kind == "b":
                succ = (k[1],)
            elif kind in ("bcond", "cbz", "tbz"):
                succ = (k[1], pc + 4)
            elif kind == "br":
                succ = tuple(self.jt.get(pc, ()))
            elif kind in ("ret", "trap"):
                succ = ()
            else:
                succ = (pc + 4,)
            for s in succ:
                p.setdefault(s, []).append(pc)
        cache[lo] = p
        return p

    def add_jt_edges(self, br_pc, targets):
        """Keep a cached predecessor map current when a jump table of its function is resolved."""
        cache = self.__dict__.get("_preds")
        if cache:
            lo, _ = self.function_extent(br_pc)
            if lo in cache:
                for t in targets:
                    cache[lo].setdefault(t, []).append(br_pc)

    def reaching_constants(self, at, reg, limit=50000, depth=0):
        """Every ADRP (+ ADD #imm) constant that reaches `at` in `reg` along the function's CFG, walking back from
        `at` until each path writes `reg`. A value copied (mov) or spilled to a stack slot and reloaded (ldr/ldp
        from [sp, #off], LLVM's spill of a hoisted table address under register pressure) is followed to where it
        was set. Paths that write something else, or a call that clobbers a caller-saved `reg`, contribute
        nothing (the switch's default covers them)."""
        return sorted(self._reaching(at, ("reg", reg), limit, depth))

    def _reaching(self, at, loc, limit, depth):
        img = self.img
        lo, hi = self.function_extent(at)
        if hi - lo > 0x40000 or depth > 4:
            return set()
        preds = self.preds(lo, hi)
        found, seen, todo = set(), set(), [at]
        kind_loc, x = loc
        while todo and len(seen) < limit:
            for p in preds.get(todo.pop(), ()):
                if p in seen:
                    continue
                seen.add(p)
                w = img.word(p)
                if kind_loc == "reg":
                    if classify(w, p)[0] in ("bl", "blr") and (x <= 18 or x == 30):
                        continue
                    if not self.writes(w, x):
                        todo.append(p)
                        continue
                    if (w & 0x9F000000) == 0x90000000:                                   # ADRP
                        imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)
                        found.add((p & ~0xFFF) + (sx(imm, 21) << 12))
                    elif (w & 0xFF800000) == 0x91000000:                                 # ADD Xreg, Xn, #imm
                        v = self.hoisted_constant(p, (w >> 5) & 31, 64)
                        if v is not None:
                            found.add(v + (((w >> 10) & 0xFFF) << (12 if w & (1 << 22) else 0)))
                    elif (w & 0xFFE0FFE0) == 0xAA0003E0:                                 # MOV Xreg, Xm
                        found |= self._reaching(p, ("reg", (w >> 16) & 31), limit, depth + 1)
                    elif (w & 0xFFC003E0) == 0xF94003E0:                                 # LDR Xreg, [sp, #off]
                        found |= self._reaching(p, ("slot", ((w >> 10) & 0xFFF) * 8), limit, depth + 1)
                    elif (w & 0xFFC003E0) == 0xA94003E0:                                 # LDP X, X, [sp, #off]
                        off = sx((w >> 15) & 0x7F, 7) * 8 + (8 if (w & 31) != x else 0)
                        found |= self._reaching(p, ("slot", off), limit, depth + 1)
                    continue
                # a stack slot: the store that last wrote it
                if (w & 0xFFC003E0) == 0xF90003E0 and ((w >> 10) & 0xFFF) * 8 == x:    # STR Xt, [sp, #off]
                    found |= self._reaching(p, ("reg", w & 31), limit, depth + 1)
                    continue
                if (w & 0xFFC003E0) == 0xA90003E0:                                       # STP Xt1, Xt2, [sp, #off]
                    off = sx((w >> 15) & 0x7F, 7) * 8
                    if x in (off, off + 8):
                        found |= self._reaching(p, ("reg", w & 31 if x == off else (w >> 10) & 31), limit, depth + 1)
                        continue
                if ((w & 31) == 31 and (w & 0x7F800000) in (0x51000000, 0x11000000)) or (    # ADD/SUB sp, #imm
                        (w >> 5) & 31 == 31 and ((w & 0x3B200C00) in (0x38000C00, 0x38000400)
                                                 or (w & 0x3A800000) == 0x28800000)):    # [sp] pre/post-index
                    continue                                                             # sp moved: slots differ
                todo.append(p)
        return found

    @classmethod
    def writes(cls, w, reg):
        """True if the instruction w may write X`reg`: Rd/Rt (bits 0-4) of anything but a store, compare or
        branch, and Rt2 of a load pair."""
        if ((w >> 25) & 7) == 7:
            # SIMD & FP data processing: Rd is a V register, except FP<->integer conversions/moves and UMOV/SMOV
            return (w & 31) == reg and ((w & 0x5F20FC00) == 0x1E200000 or (w & 0xBFE0DC00) == 0x0E002C00)
        if (w & 0x0A000000) == 0x08000000 and (w >> 26) & 1:
            return False   # SIMD & FP load/store: Rt (and Rt2) are V registers
        if (w & 31) == reg and not cls.reads_rt_only(w):
            return True
        return ((w >> 27) & 7) == 5 and (w >> 22) & 1 and not (w >> 26) & 1 and ((w >> 10) & 31) == reg

    def function_constant(self, br_pc, reg):
        """The one ADRP(+ADD) constant the function ever assigns to `reg`, or None if it assigns none or several.
        Catches table addresses hoisted far from their use, where a backward scan in address order runs into an
        unrelated path's write first (an epilogue's `ldp x26, ...` after a `ret`)."""
        img = self.img
        lo, hi = self.function_extent(br_pc)
        if hi - lo > 0x40000:
            return None
        page = {}
        found = set()
        for pc in range(lo, hi, 4):
            w = img.word(pc)
            d = w & 31
            if (w & 0x9F000000) == 0x90000000:                                   # ADRP
                imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)
                page[d] = (pc & ~0xFFF) + (sx(imm, 21) << 12)
            elif (w & 0xFF800000) == 0x91000000 and ((w >> 5) & 31) in page:    # ADD Xd, Xn, #imm
                v = page[(w >> 5) & 31] + (((w >> 10) & 0xFFF) << (12 if w & (1 << 22) else 0))
                if d == reg:
                    found.add(v)
        return found.pop() if len(found) == 1 else None

    def adr_targets(self, br_pc, reg):
        """Every `adr xreg, label` into the same function: the candidate targets of a `br xreg` whose value the
        straight-line window could not pin down (a continuation set on several paths). The switch keeps a
        default case, so a candidate list that misses one still falls back to an indirect jump."""
        img = self.img
        lo, hi = self.function_extent(br_pc)
        if hi - lo > 0x40000:
            return None
        targets = []
        for pc in range(lo, hi, 4):
            w = img.word(pc)
            if (w & 0x9F00001F) == (0x10000000 | reg):
                imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)
                t = pc + sx(imm, 21)
                if lo <= t < hi and img.in_code(t):
                    targets.append(t)
        if targets:
            self.stats["br_adr_candidates"] += 1
        return targets or None

    def hoisted_constant(self, before, reg, scan=1024):
        """The constant ADRP (+ ADD) last wrote to `reg` before address `before`, scanning back in address order.
        Any other write to `reg` on the way makes it unknown. Address order is a heuristic for 'earlier': it is
        how LLVM lays out the hoisted setup of a loop-invariant table address."""
        img = self.img
        pc = before - 4
        for _ in range(scan):
            if not img.in_code(pc):
                return None
            w = img.word(pc)
            if (w & 31) == reg and not self.reads_rt_only(w):
                if (w & 0x9F000000) == 0x90000000:                               # ADRP Xreg, page
                    imm = ((w >> 3) & 0x1FFFFC) | ((w >> 29) & 3)
                    return (pc & ~0xFFF) + (sx(imm, 21) << 12)
                if (w & 0xFF800000) == 0x91000000:                               # ADD Xreg, Xn, #imm
                    imm = ((w >> 10) & 0xFFF) << (12 if w & (1 << 22) else 0)
                    v = self.hoisted_constant(pc, (w >> 5) & 31, 64)
                    return None if v is None else v + imm
                return None
            pc -= 4
        return None

    @staticmethod
    def reads_rt_only(w):
        """True for encodings whose bits 0-4 are not a destination: stores, compares, branches."""
        return ((w & 0x3A000000) == 0x38000000 and not (w >> 22) & 1) or (w & 0x1C000000) == 0x14000000 \
            or (w & 0x7E000000) in (0x34000000, 0x36000000) \
            or (((w >> 27) & 7) == 5 and not (w >> 22) & 1)                     # STP / STNP

    def function_extent(self, pc):
        starts = self.eh_starts
        i = bisect.bisect_right(starts, pc)
        lo = starts[i - 1] if i else 0
        hi = starts[i] if i < len(starts) else 1 << 64
        return lo, hi

    # ---- PLT stubs -----------------------------------------------------------------------------------
    def plt_target(self, e):
        img = self.img
        try:
            w0, w1, w2, w3 = (img.word(e + 4 * i) for i in range(4))
        except Exception:
            return None
        if (w0 & 0x9F00001F) != 0x90000010 or (w1 & 0xFFC003FF) != 0xF9400211 or (w2 & 0xFFC003FF) != 0x91000210 \
                or w3 != 0xD61F0220:
            return None
        imm = ((w0 >> 3) & 0x1FFFFC) | ((w0 >> 29) & 3)
        slot = (e & ~0xFFF) + (sx(imm, 21) << 12) + ((w1 >> 10) & 0xFFF) * 8
        t = struct.unpack("<Q", img.read(slot, 8))[0]
        return (t, slot) if t in self.entries else None

    def callee(self, t):
        if 0x84927690 <= t <= 0x8492ad80:
            return t
        seen = 0
        while t in self.plt and seen < 4:
            t = self.plt[t][0]
            seen += 1
        return t

    def plt_final(self, t):
        """(afterglow) where a call of t ends, through main's own PLT stubs as well: callee() keeps those (hos_trace_plt),
        and find_setjmp_owners, going by callee(), missed every setjmp main calls through its stub"""
        seen = 0
        while t in self.plt and seen < 4:
            t = self.plt[t][0]
            seen += 1
        return t

    def fname(self, t):
        # Hooked addresses keep their f_ name too (a64_hooks.c defines it as a tail call of the hook), so hooking
        # or unhooking a function changes one small file instead of every call site in the lifted code.
        return "f_%08x" % t

    # ---- emission ------------------------------------------------------------------------------------
    def transfer(self, pc, t, labels, body):
        """C for control reaching t from an instruction at pc (self.cur_i: its index, for the context mark)."""
        if t in body and (t not in self.entries or t == self.cur):
            return "goto L_%08x;" % t
        if t in self.entries:
            name = self.fname(self.callee(t))
            self.refs.add(name)
            return SYNC_TAIL % self.cur_i + "TAILCALL(%s);" % name
        self.stats["bad_target"] += 1
        return SYNC_TAIL % self.cur_i + "a64_trap(c, 0x%xULL, 0); return;" % t

    def v8_catch_wrap(self, pc, call, labels, body):
        """(afterglow) C for a call inside a V8 builtin that its handler table names (lifter/v8catch.py): CEntry's BR
        to the handler, with fp = this builtin's frame, comes back here (host/hos_setjmp.c hos_v8_unwind matches the
        slot by fp), and this frame reads the registers CEntry set again and goes to the handler"""
        h = self.v8_catch[pc]
        self.stats["v8_catch_sites"] = self.stats.get("v8_catch_sites", 0) + 1
        return ("{ void **_v8 = recomp_v8_push(c, 0x%xULL, c->x[31], c->x[29]); if (recomp_sj_setjmp(_v8) == 0) { %s "
                "recomp_v8_pop(_v8); } else { recomp_v8_pop(_v8); %s%s } }"
                % (h, call, SYNC_RELOAD % self.cur_i, self.transfer(pc, h, labels, body)))

    def dead_flags(self, body, pcs, texts):
        """pc -> the flags an instruction stores that nothing reads (FLAG_BIT bits; see FLAG_WRITE)"""
        e = self.cur

        def inner(t):   # the instruction a branch to t goes to here (a goto), or None: it leaves the function
            return t if t in body and (t not in self.entries or t == e) else None
        n = len(pcs)
        at = {pc: i for i, pc in enumerate(pcs)}
        reads, kills, succ, exits = [0] * n, [0] * n, [()] * n, [0] * n
        for i, pc in enumerate(pcs):
            k, w = body[pc]
            kind = k[0]
            targets, falls = [], True
            if kind == "op":
                text, fl = texts[(w, pc) if pc_relative(w) else w]
                if fl & a64emit.UNHANDLED:
                    reads[i], falls = 15, False
                else:
                    reads[i], kills[i] = flag_masks(text)
            elif kind == "b":
                targets, falls = [k[1]], False
            elif kind == "bcond":
                reads[i], targets = COND_READS[k[2]], [k[1]]
            elif kind in ("cbz", "tbz"):
                targets = [k[1]]
            elif kind in ("bl", "blr"):
                if kind == "bl" and self.callee(k[1]) not in self.entries:
                    reads[i], falls = 15, False   # (a trap)
                else:
                    kills[i] = 15   # a call clobbers NZCV
            elif kind == "ret":
                falls = False
            elif kind == "br":
                targets, falls = list(self.jt.get(pc) or ()), False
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
                    exits[i] = 15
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
        dead = {}
        for i, pc in enumerate(pcs):
            if kills[i] and body[pc][0][0] == "op":
                out = exits[i]
                for j in succ[i]:
                    out |= live_in[j]
                if kills[i] & ~out:
                    dead[pc] = kills[i] & ~out
        return dead

    def dirty_regs(self, body, pcs, texts):
        """A64_LOCAL_REGS: per instruction index, the registers that may differ from the context before it and after it
        (written since the function's entry or the last call or SVC, which write back and read again)"""
        e = self.cur

        def inner(t):
            return t if t in body and (t not in self.entries or t == e) else None
        n = len(pcs)
        at = {pc: i for i, pc in enumerate(pcs)}
        writes, sync, succ = [0] * n, [False] * n, [()] * n
        for i, pc in enumerate(pcs):
            k, w = body[pc]
            kind = k[0]
            targets, falls = [], True
            if kind == "op":
                text, fl = texts[(w, pc) if pc_relative(w) else w]
                if fl & a64emit.UNHANDLED:
                    falls = False
                else:
                    writes[i] = reg_writes(text)
            elif kind == "b":
                targets, falls = [k[1]], False
            elif kind in ("bcond", "cbz", "tbz"):
                targets = [k[1]]
            elif kind in ("bl", "blr", "svc"):
                sync[i] = True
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
                out = 0 if sync[i] else dirty_in[i] | writes[i]
                for j in succ[i]:
                    if out & ~dirty_in[j]:
                        dirty_in[j] |= out
                        changed = True
        return dirty_in, [0 if sync[i] else dirty_in[i] | writes[i] for i in range(n)]

    def emit_function(self, e, texts):
        """C text of one function, and the set of C names it calls."""
        body, labels = self.funcs[e]
        self.cur = e
        self.refs = set()
        out = ["void f_%08x(Ctx *__restrict A64_NOESC c) {" % e]
        if e in self.names and self.comments:
            out[0] = "/* %s */\n" % self.names[e] + out[0]
        if e in self.plt:   # a PLT stub reached indirectly: x16 = GOT slot, x17 = target, as the stub leaves them
            t, slot = self.plt[e]
            name = self.fname(self.callee(t))
            self.refs.add(name)
            if 0x84927690 <= e <= 0x8492ad80:
                # (afterglow) the trace only when a trace knob is on: the stub tests one word (hos_plt_trace_on, set
                # once at start-up from HOS_TRACE / --trace / HOS_TRACE_FIRST) and tail-calls its target. The call sits
                # in a cold twin of its own, so the stub needs no frame: Windows x64 code is not shrink-wrapped, and
                # a call anywhere in the stub put a prologue and an epilogue on every PLT call.
                idx = (e - 0x84927690) // 16
                out.insert(0, "static __attribute__((noinline, cold)) void f_%08x_trace(Ctx *A64_NOESC c) { "
                              "hos_trace_plt(c, %u); TAILCALL(%s); }" % (e, idx, name))
                out.append("c->x[16] = 0x%xULL; c->x[17] = 0x%xULL; "
                           "if (__builtin_expect(hos_plt_trace_on, 0)) TAILCALL(f_%08x_trace); TAILCALL(%s);\n}"
                           % (slot, t, e, name))
            else:
                out.append("c->x[16] = 0x%xULL; c->x[17] = 0x%xULL; TAILCALL(%s);\n}" % (slot, t, name))
            return "\n".join(out) + "\n", self.refs
        pcs = sorted(body)
        if pcs and pcs[0] != e:
            labels.add(e)
            out.append("goto L_%08x;" % e)
        dead = {} if os.environ.get("A64_KEEP_FLAGS") else self.dead_flags(body, pcs, texts)
        frame = not os.environ.get("A64_MARK_FRAME")
        local = local_regs() and e not in self.no_local
        dirty = self.dirty_regs(body, pcs, texts) if local else None
        # (AG_LIFT_ORDERED_LOADS) per prefix of pcs: guest loads and calls, to place a fence at a loop's back edge.
        # Built only with the knob on: the default lift pays nothing for it.
        ordered = ordered_loads_on()
        nload = ncall = None
        if ordered:
            nload, ncall = [0], [0]
            for p in pcs:
                kp, wp = body[p]
                t = texts[(wp, p) if pc_relative(wp) else wp][0] if kp[0] == "op" else ""
                nload.append(nload[-1] + (1 if LOAD_TEXT.search(t) else 0))
                ncall.append(ncall[-1] + (1 if kp[0] in CALL_KINDS else 0))
        for i, pc in enumerate(pcs):
            self.cur_i = i
            (k, w) = body[pc]
            kind = k[0]
            if pc in labels or (pc == e and e in labels):
                out.append("L_%08x:;" % pc)
            if self.comments:
                out.append("/* %08x: %08x */" % (pc, w))
            if ordered:
                # (a back edge: its loop body is pcs[t..pc]. LLVM hoists a plain guest load out of a loop whose body
                # only reads it and never calls, so a spin wait on that word never ends: the fence keeps the load
                # inside the iteration. A loop with a call needs none: a call is already a barrier.)
                t = k[1] if kind in ("b", "bcond", "cbz", "tbz") else None
                if kind == "br":   # (a switch whose cases include the loop header: a computed back edge)
                    back = [x for x in self.jt.get(pc) or () if x <= pc]
                    t = min(back) if back else None
                if t is not None and t <= pc:
                    lo = bisect.bisect_left(pcs, t)
                    if nload[i + 1] > nload[lo] and ncall[i + 1] == ncall[lo] and (not out or out[-1] != FENCE):
                        out.append(FENCE)
            if pc in self.before:
                out.append(self.before[pc](self, pc, i, labels, body))
            nxt = pc + 4
            falls = True
            if kind == "op":
                text, flags = texts[(w, pc) if pc_relative(w) else w]
                if flags & a64emit.UNHANDLED:
                    self.unhandled[w] += 1
                    out.append(SYNC_ALL % i + "a64_trap(c, 0x%xULL, 0x%08xu); return;" % (pc, w))
                    falls = False
                elif flags & a64emit.TERMINATOR:
                    raise SystemExit("a64emit closed a block at %#x (%08x): classify() must handle it" % (pc, w))
                else:
                    if frame and not fp_is_frame(text):
                        frame = False
                    if pc in dead:
                        text = drop_flag_stores(text, dead[pc])
                        self.stats["dead_flag_stores"] += bin(dead[pc]).count("1")
                    if ordered:
                        ar = acquire_release(w)
                        if ar:
                            ar_kind, ar_bits = ar
                            if not text:   # (Rt = XZR: suyu writes nothing; the acquire must still happen)
                                text = "(void)a64_ldar%d(c,c->x[%d]);" % (ar_bits, (w >> 5) & 31)
                            elif ar_kind == "ld":
                                text = text.replace("recomp_load%d(" % ar_bits, "a64_ldar%d(" % ar_bits)
                            else:
                                text = text.replace("recomp_store%d(" % ar_bits, "a64_stlr%d(" % ar_bits)
                            self.stats["ordered_atomics"] += 1
                    out.append(text.rstrip("\n"))
                    if pc in self.after:
                        out.append(self.after[pc])
                        self.stats["after_patches"] = self.stats.get("after_patches", 0) + 1
            elif kind == "b":
                out.append(self.transfer(pc, k[1], labels, body))
                falls = False
            elif kind == "bcond":
                out.append("if %s { %s }" % (COND[k[2]], self.transfer(pc, k[1], labels, body)))
            elif kind == "cbz":
                _, t, rt, sf, nz = k
                v = "0" if rt == 31 else ("c->x[%d]" % rt if sf else "(uint32_t)c->x[%d]" % rt)
                out.append("if (%s %s 0) { %s }" % (v, "!=" if nz else "==", self.transfer(pc, t, labels, body)))
            elif kind == "tbz":
                _, t, rt, bit, nz = k
                v = "0" if rt == 31 else "((c->x[%d] >> %d) & 1)" % (rt, bit)
                out.append("if (%s%s) { %s }" % ("" if nz else "!", v, self.transfer(pc, t, labels, body)))
            elif kind == "bl":
                t = self.callee(k[1])
                v8 = getattr(self, "v8_entry", {}).get(pc)
                if v8 in self.entries and t in self.entries:
                    # (afterglow) V8 JSEntry's trampoline call (lifter/v8entry.py): an exception's BR to the handler v8
                    # comes back here (host/hos_setjmp.c hos_v8_unwind), and this frame runs the handler entry and returns
                    out.append("c->x[30] = 0x%xULL; %s{ void **_v8 = recomp_v8_push(c, 0x%xULL, c->x[31], c->x[29]); "
                               "if (recomp_sj_setjmp(_v8) == 0) { %s(c); recomp_v8_pop(_v8); } "
                               "else { recomp_v8_pop(_v8); %s(c); return; } }%s"
                               % (nxt, SYNC_CALL % i, v8, self.fname(t), self.fname(v8), SYNC_BACK % i))
                    self.refs.add(self.fname(t))
                    self.refs.add(self.fname(v8))
                    self.stats["v8_entry_sites"] = self.stats.get("v8_entry_sites", 0) + 1
                elif t in self.entries and pc in getattr(self, "v8_catch", {}):
                    out.append("c->x[30] = 0x%xULL; %s%s%s" % (nxt, SYNC_CALL % i, self.v8_catch_wrap(
                        pc, "%s(c);" % self.fname(t), labels, body), SYNC_BACK % i))
                    self.refs.add(self.fname(t))
                elif t in self.entries:
                    out.append("c->x[30] = 0x%xULL; %s%s(c);%s" % (nxt, SYNC_CALL % i, self.fname(t), SYNC_BACK % i))
                    self.refs.add(self.fname(t))
                else:
                    self.stats["bad_target"] += 1
                    out.append(SYNC_ALL % i + "a64_trap(c, 0x%xULL, 0x%08xu); return;" % (pc, w))
            elif kind == "blr":
                usual = self.devirt.get(pc)
                v8 = getattr(self, "v8_entry", {}).get(pc)
                if v8 in self.entries:
                    # (afterglow) V8's interpreter dispatch (lifter/v8entry.py): an exception this frame catches comes
                    # back here (host/hos_setjmp.c hos_v8_unwind), and the frame calls the handler v8 in its place
                    name = self.fname(v8)
                    self.refs.add(name)
                    out.append("{ uint64_t _t = c->x[%d]; c->x[30] = 0x%xULL; %s{ void **_v8 = recomp_v8_push(c, 0x%xULL, "
                               "c->x[31], c->x[29]); if (recomp_sj_setjmp(_v8) == 0) { A64_ICALL(c, _t); } else { %s(c); } "
                               "recomp_v8_pop(_v8); } %s}" % (k[1], nxt, SYNC_CALL % i, v8, name, SYNC_BACK % i))
                    self.stats["v8_entry_sites"] = self.stats.get("v8_entry_sites", 0) + 1
                elif pc in getattr(self, "v8_catch", {}):
                    call = "A64_ICALL(c, _t);"
                    if usual in self.entries:
                        name = self.fname(self.callee(usual))
                        self.refs.add(name)
                        self.stats["devirt_sites"] += 1
                        call = "if (RECOMP_LIKELY(_t == 0x%xULL)) %s(c); else A64_ICALL(c, _t);" % (usual, name)
                    out.append("{ uint64_t _t = c->x[%d]; c->x[30] = 0x%xULL; %s%s %s}" % (
                        k[1], nxt, SYNC_CALL % i, self.v8_catch_wrap(pc, call, labels, body), SYNC_BACK % i))
                elif usual in self.entries:
                    name = self.fname(self.callee(usual))
                    self.refs.add(name)
                    self.stats["devirt_sites"] += 1
                    out.append("{ uint64_t _t = c->x[%d]; c->x[30] = 0x%xULL; %sif (RECOMP_LIKELY(_t == 0x%xULL)) %s(c); "
                               "else A64_ICALL(c, _t); %s}" % (k[1], nxt, SYNC_CALL % i, usual, name, SYNC_BACK % i))
                else:
                    out.append("{ uint64_t _t = c->x[%d]; c->x[30] = 0x%xULL; %sA64_ICALL(c, _t); %s}"
                               % (k[1], nxt, SYNC_CALL % i, SYNC_BACK % i))
            elif kind == "ret":
                out.append(SYNC_RET % i + "return;")
                falls = False
            elif kind == "br":
                targets = self.jt.get(pc)
                if targets:
                    cases = " ".join("case 0x%xULL: %s" % (t, self.transfer(pc, t, labels, body))
                                     for t in sorted(set(targets)))
                    out.append("switch (c->x[%d]) { %s default: %sA64_IJUMP(c, c->x[%d]); return; }"
                               % (k[1], cases, SYNC_ALL % i, k[1]))
                else:
                    self.ijump[pc] += 1
                    out.append(SYNC_ALL % i + "A64_IJUMP(c, c->x[%d]); return;" % k[1])
                falls = False
            elif kind == "svc":
                out.append(SYNC_ALL % i + "a64_svc(c, %du);" % k[1] + SYNC_RELOAD % i)
            elif kind == "trap":
                out.append(SYNC_ALL % i + "a64_trap(c, 0x%xULL, 0x%08xu); return;" % (pc, w))
                falls = False
            elif kind == "isb":
                out.append("recomp_barrier();")
            elif kind == "ic":
                out.append("/* ic ivau: no self-modifying code */")
            if falls and (i + 1 == len(pcs) or pcs[i + 1] != nxt):
                out.append(self.transfer(pc, nxt, labels, body))
        out.append("}")
        text = "\n".join(out)
        if bitops_on():
            text = fuse_rbit_clz(text)
        if frame:
            text = frame_stores(text)
        text = localize_regs(text, local, dirty) + "\n"
        if e in getattr(self, "setjmp_owner", {}):
            text = self.setjmp_wrapper(e, text)
        return text, self.refs

    def setjmp_wrapper(self, e, text):
        """(hookshot, afterglow) f_<owner> = a host setjmp around the owner's lifted body (f_<owner>_sj). A guest
        longjmp's BR to one of the owner's setjmp return addresses comes back here (host/hos_setjmp.c), with the
        registers it restored, and runs the owner's code from there, as the owner would. In the owner itself, so every
        way in has it: a call, a tail call, a PLT stub, a pointer (it was at the direct calls only: tail calls into
        libpng's and the pthread start's owners missed). (recomp_sj_setjmp, not __builtin_setjmp: on Win64 clang's
        frame pointer sits above the frame address the builtin saves, and its longjmp restored rbp to that.)"""
        head = "void f_%08x(Ctx *__restrict A64_NOESC c) {" % e
        at = text.find(head)
        if at < 0:
            raise SystemExit("setjmp owner %#x: no function head to wrap" % e)
        rets = (self.setjmp_owner[e] + [0, 0, 0, 0])[:4]
        if len(self.setjmp_owner[e]) > 4:
            print("setjmp owner %#x: %d setjmp calls, only the first 4 are longjmp targets" % (e, len(self.setjmp_owner[e])))
        # (the wrapper first: its line is the function's definition line for lifted_c.HEAD, so chunks keep the body with it)
        wrapper = ("%s\n    void f_%08x_sj(Ctx *A64_NOESC);\n    void **_sj = recomp_sj_push(c, 0x%xULL, 0x%xULL, 0x%xULL, "
                   "0x%xULL);\n    if (recomp_sj_setjmp(_sj) == 0) f_%08x_sj(c); else a64_icall(c, recomp_sj_target(_sj));\n"
                   "    recomp_sj_pop(_sj);\n}\n" % (head, e, rets[0], rets[1], rets[2], rets[3], e))
        body = text[at:].replace(head, "__attribute__((noinline)) void f_%08x_sj(Ctx *__restrict A64_NOESC c) {" % e, 1)
        return text[:at] + wrapper + body

    def write(self, out_dir, chunk_bytes=CHUNK_BYTES):
        os.makedirs(out_dir, exist_ok=True)
        # translate every distinct instruction once (per pc only where the result depends on it)
        keys = {}
        for body, _ in self.funcs.values():
            for pc, (k, w) in body.items():
                if k[0] == "op":
                    keys.setdefault((w, pc) if pc_relative(w) else w, (pc, w))
        order = list(keys)
        tx, fl = a64emit.translate([keys[x] for x in order])
        fpx = set()
        vfpx = set()
        slow = {}
        vint = set()
        vsimd2 = set()
        vsimd3 = set()

        def pipe(t):
            if bitops_on():
                t = bitops(t)
            t = outline_fpx(t, fpx)
            t = vectorize_fpx(t, vfpx, slow)
            t = vectorize_vint(t, vint)
            t = vectorize_vfma_reg(t, vfpx)
            t = vectorize_vdiv(t, vfpx)
            t = vectorize_vsimd2(t, vsimd2)
            t = vectorize_vsimd3(t, vsimd3)
            return stack_stores(pack_flags(widen_vstores(t)))

        texts = dict(zip(order, zip((pipe(t) for t in tx), fl)))
        del tx, fl, keys, order
        with open(os.path.join(out_dir, "a64_fpx.h"), "w", newline="\n") as f:
            f.write(fpx_header(fpx, vfpx, slow, vint, vsimd2, vsimd3))
            if local_flags():
                f.write(FCMPK_HEADER)

        chunk, size, n, decls, files = [], 0, 0, set(), []

        def flush():
            nonlocal chunk, size, n, decls
            if not chunk:
                return
            path = os.path.join(out_dir, "code_%03d.c" % n)
            with open(path, "w", newline="\n") as f:
                f.write('#include "a64.h"\n')
                text = "".join(chunk)
                if "recomp_sj_setjmp(" in text:
                    f.write("__attribute__((returns_twice)) int recomp_sj_setjmp(void **slot);\n")
                f.write("".join("void %s(Ctx *A64_NOESC);\n" % d for d in sorted(decls)))
                f.write(text)
            files.append(path)
            chunk, size, n, decls = [], 0, n + 1, set()

        hot = hot_functions()
        # A64_HOT_CHUNK=1 (with A64_HOT_FUNCS): the hot functions in a file of their own, code_hot.c, so that the
        # compiler sees the hot callees' bodies where the hot callers are and can inline them (build.py compiles it
        # with RX_HOT_CFLAGS)
        hot_chunk = [] if hot and os.environ.get("A64_HOT_CHUNK") else None
        hot_decls = set()
        nhot = 0
        for e in sorted(self.funcs):
            text, refs = self.emit_function(e, texts)
            if hot and self.fname(e) in hot:
                text = HOT_FPX.sub(r"a64_fpx_hot_\1(c,", text)
                nhot += 1
                if hot_chunk is not None:
                    hot_chunk.append(text)
                    hot_decls.update(refs)
                    continue
            decls.update(refs)
            chunk.append(text)
            size += len(text)
            if size >= chunk_bytes:
                flush()
        flush()
        if hot_chunk:
            path = os.path.join(out_dir, "code_hot.c")
            with open(path, "w", newline="\n") as f:
                f.write('#include "a64.h"\n')
                text = "".join(hot_chunk)
                if "recomp_sj_setjmp(" in text:
                    f.write("__attribute__((returns_twice)) int recomp_sj_setjmp(void **slot);\n")
                f.write("".join("void %s(Ctx *A64_NOESC);\n" % d for d in sorted(hot_decls)))
                f.write(text)
            files.append(path)
        elif os.path.exists(os.path.join(out_dir, "code_hot.c")):
            os.remove(os.path.join(out_dir, "code_hot.c"))   # (a lift without the hot file: no stale copy linked twice)
        if hot:
            print("hot functions (A64_HOT_FUNCS): %d of %d listed found%s" % (nhot, len(hot),
                                                                         ", in code_hot.c" if hot_chunk else ""))
        self._write_table(out_dir)
        with open(os.path.join(out_dir, "functions.txt"), "w") as f:
            for e in sorted(self.funcs):
                f.write("%08x %d\n" % (e, len(self.funcs[e][0])))
        return files

    def _write_table(self, out_dir):
        fns = sorted(set(self.funcs) | set(self.hooks))
        with open(os.path.join(out_dir, "a64_table.c"), "w", newline="\n") as f:
            f.write('#include "a64.h"\n')
            f.write("".join("void %s(Ctx *A64_NOESC);\n" % self.fname(a) for a in fns))
            f.write("const uint32_t a64_fn_count = %d;\n" % len(fns))
            f.write("const uint32_t a64_fn_addr[] = {\n%s};\n" % "".join("0x%08x,\n" % a for a in fns))
            f.write("const A64Fn a64_fn_ptr[] = {\n%s};\n" % "".join("%s,\n" % self.fname(a) for a in fns))
        with open(os.path.join(out_dir, "a64_hooks.c"), "w", newline="\n") as f:
            f.write("/* Hooked guest addresses: f_<address> is the host function (an HLE or a generated stub). */\n")
            f.write('#include "a64.h"\n')
            f.write("".join("void %s(Ctx *A64_NOESC);\n" % n for n in sorted(set(self.hooks.values()))))
            f.write("".join("void f_%08x(Ctx *A64_NOESC c) { TAILCALL(%s); }\n" % (a, n) for a, n in sorted(self.hooks.items())))

    def report(self):
        nins = sum(len(b) for b, _ in self.funcs.values())
        br = sum(1 for b, _ in self.funcs.values() for k, _ in b.values() if k[0] == "br")
        print("functions %d, instructions %d (with shared tails), jump tables %d, indirect BR %d of %d, "
              "PLT stubs %d, unhandled words %d (%d sites), bad targets %d" % (
                  len(self.funcs), nins, len(self.jt), len(self.ijump), br, len(self.plt),
                  len(self.unhandled), sum(self.unhandled.values()), self.stats["bad_target"]))
        print("jump tables: %d bounded, %d bounded by the function, %d rejected (target outside), %d table not found" % (
            self.stats["jt_bounded"], self.stats["jt_unbounded"], self.stats["jt_out_of_function"],
            self.stats["jt_no_table"]))
        if self.stats["jt_unrecognized"]:
            print("table-shaped BRs whose load was not recognized: %d" % self.stats["jt_unrecognized"])
        if self.stats["jt_multi_table"]:
            print("jump tables with several candidate table addresses: %d" % self.stats["jt_multi_table"])
        print("br to a code constant: %d; br with adr candidates: %d" % (self.stats["br_constant"],
                                                                         self.stats["br_adr_candidates"]))
        if self.stats["split_entries"]:
            print("split: %d extra entries in long functions; largest function now %d instructions" % (
                self.stats["split_entries"], max(len(b) for b, _ in self.funcs.values())))
