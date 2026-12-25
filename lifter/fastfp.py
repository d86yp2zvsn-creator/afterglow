"""AG_LIFT_FASTFP=1 (codegen.py): local-Ctx register promotion and native SSE/FMA fast-FP pass.
Off by default (`1`=4 FP ops, `N`=N FP ops); keeps one `void f_<addr>` definition for ENTRY_HOOK splicing."""
import os
import re

import a64_lift

DEFAULT_MIN_OPS = 4
DEFAULT_MIN_VREG = 12   # pure-vector (0 FP ops) threshold for local-Ctx XMM promotion
MAX_BODY_LINES = 8000   # cap per-function rewrite size so player-PC clang RAM stays bounded

_V = r"c->vreg\[(\d+)\]"
_UNR = r'(?:_Pragma\("clang loop unroll\(full\)"\) )?'

# Vectorized idioms left as scalar loops by the base lifter
_IDIOMS = (
    (re.compile(
        r"\{ uint32_t _a\[([24])\],_r\[[24]\]; memcpy\(_a," + _V + r",(8|16)\); " + _UNR
        + r"for\(unsigned _i=0;_i<([24]);\+\+_i\) _r\[_i\]=\(uint32_t\)recomp_fp_estimate_(rsqrt|recip)32\(c,_a\[_i\]\); "
        + r"(?:a64_vset_lo\(" + _V + r",_r,8\);|memset\(" + _V + r",0,16\); a64_vst16\(" + _V + r",_r\);) \}"
    ), lambda m: "a64_ffp_est_%s(c,c->vreg[%s],c->vreg[%s],%s);" % (
        m.group(5), m.group(6) or m.group(8), m.group(2), m.group(4))),
    (re.compile(
        r"\{ uint32_t _n\[4\],_m\[4\],_r\[4\]=\{0\};memcpy\(_n," + _V + r",16\);memcpy\(_m," + _V + r",16\);" + _UNR
        + r"for\(unsigned _l=0;_l<([124]);\+\+_l\)\{uint64_t _aa=_n\[_l\],_bb=_m\[_l\];uint64_t _v=0;"
        + r"_v=a64_fpx_(?:hot_)?(rsqrts|recps)32_\w+\(c,_aa,_bb\);_r\[_l\]=\(uint32_t\)_v;\}a64_vst16\(" + _V + r",_r\);\}"
    ), lambda m: "a64_ffp_%s_vec(c->vreg[%s],c->vreg[%s],c->vreg[%s],%s);" % (
        m.group(4), m.group(5), m.group(1), m.group(2), m.group(3))),
    (re.compile(
        r"\{ uint32_t _a\[4\],_r\[4\]=\{0\}; memcpy\(_a," + _V + r",16\); " + _UNR
        + r"for\(int _i=0;_i<([24]);_i\+\+\) _r\[_i\]=\(uint32_t\)recomp_fixed_to_fp\(_a\[_i\],32,32,0,([01]),c->fpcr,&c->fpsr\); "
        + r"a64_vst16\(" + _V + r",_r\); \}"
    ), lambda m: "a64_ffp_itof4(c->vreg[%s],c->vreg[%s],%s,%s);" % (
        m.group(4), m.group(1), m.group(2), m.group(3))),
    (re.compile(
        r"\{ uint32_t _a\[4\],_r\[4\]=\{0\}; memcpy\(_a," + _V + r",16\); " + _UNR
        + r"for\(int _i=0;_i<([24]);_i\+\+\) _r\[_i\]=\(uint32_t\)recomp_fp_to_int\(_a\[_i\],32,32,1,3,c->fpcr,&c->fpsr\); "
        + r"a64_vst16\(" + _V + r",_r\); \}"
    ), lambda m: "a64_ffp_ftoi4(c->fpcr,c->vreg[%s],c->vreg[%s],%s);" % (
        m.group(3), m.group(1), m.group(2))),
)

_BYEL_FMLS = re.compile(
    r"\{ uint32_t _a\[4\],_r\[4\],_m; memcpy\(_a," + _V + r",16\); memcpy\(&_m,\(const uint8_t\*\)" + _V
    + r"\+(\d+),4\); memcpy\(_r," + _V + r",16\);" + _UNR
    + r"for\(int _i=0;_i<4;\+\+_i\)\{uint64_t _n=_a\[_i\],_z0=_r\[_i\];\{uint64_t _a=_n,_b=_m,_z=_z0,_v;"
    + r"_a\^=0x80000000ULL;_v=a64_fpx_(?:hot_)?fma32_fma32\(c,_a,_b,_z\);_r\[_i\]=\(uint32_t\)_v;\}\}"
    + r"a64_vset64\(" + _V + r",0\); a64_vst16\(" + _V + r",_r\); \}"
)

# Direct identifier rewrites: every target has the exact same argument list and return type as the lifted helper
_HELPER_MAP = (
    ("a64_vfpx_add32", "a64_ffp_vfpx_add32"),
    ("a64_vfpx_sub32", "a64_ffp_vfpx_sub32"),
    ("a64_vfpx_mul32_lane", "a64_ffp_vfpx_mul32_lane"),
    ("a64_vfpx_mul32", "a64_ffp_vfpx_mul32"),
    ("a64_vfpx_div32", "a64_ffp_vfpx_div32"),
    ("a64_vfpx_fma32_reg", "a64_ffp_vfpx_fma32_reg"),
    ("a64_vfpx_fma32", "a64_ffp_vfpx_fma32"),
    ("a64_vfpx_addp32", "a64_ffp_vfpx_addp32"),
    ("a64_vfpx_minmax", "a64_ffp_vfpx_minmax"),
    ("a64_vfcmp0", "a64_ffp_vfcmp0"),
    ("a64_vfcmp", "a64_ffp_vfcmp"),
    ("a64_vm_mul32x2", "a64_ffp_vm_mul32x2"),
    ("a64_fcmp32k", "a64_ffp_fcmp32k"),
    ("a64_fcmp64k", "a64_ffp_fcmp64k"),
    ("a64_fpx_hot_add32_add32", "a64_ffp_add32"),
    ("a64_fpx_add32_add32", "a64_ffp_add32"),
    ("a64_fpx_hot_sub32_sub32", "a64_ffp_sub32"),
    ("a64_fpx_sub32_sub32", "a64_ffp_sub32"),
    ("a64_fpx_hot_mul32_fma32", "a64_ffp_mul32"),
    ("a64_fpx_mul32_fma32", "a64_ffp_mul32"),
    ("a64_fpx_hot_fma32_fma32", "a64_ffp_fma32"),
    ("a64_fpx_fma32_fma32", "a64_ffp_fma32"),
    ("a64_fpx_hot_div32_div32", "a64_ffp_div32"),
    ("a64_fpx_div32_div32", "a64_ffp_div32"),
    ("a64_fpx_hot_sqrt32_sqrt32", "a64_ffp_sqrt32"),
    ("a64_fpx_sqrt32_sqrt32", "a64_ffp_sqrt32"),
    ("a64_fpx_hot_rsqrts32_rsqrts32", "a64_ffp_rsqrts32"),
    ("a64_fpx_rsqrts32_rsqrts32", "a64_ffp_rsqrts32"),
    ("a64_fpx_hot_recps32_recps32", "a64_ffp_recps32"),
    ("a64_fpx_recps32_recps32", "a64_ffp_recps32"),
    ("a64_fpx_hot_add64_add64", "a64_ffp_add64"),
    ("a64_fpx_add64_add64", "a64_ffp_add64"),
    ("a64_fpx_hot_sub64_sub64", "a64_ffp_sub64"),
    ("a64_fpx_sub64_sub64", "a64_ffp_sub64"),
    ("a64_fpx_hot_mul64_fma64", "a64_ffp_mul64"),
    ("a64_fpx_mul64_fma64", "a64_ffp_mul64"),
    ("a64_fpx_hot_fma64_fma64", "a64_ffp_fma64"),
    ("a64_fpx_fma64_fma64", "a64_ffp_fma64"),
    ("a64_fpx_hot_div64_div64", "a64_ffp_div64"),
    ("a64_fpx_div64_div64", "a64_ffp_div64"),
    ("a64_fpx_hot_sqrt64_sqrt64", "a64_ffp_sqrt64"),
    ("a64_fpx_sqrt64_sqrt64", "a64_ffp_sqrt64"),
    ("recomp_fp_estimate_rsqrt32", "a64_ffp_rsqrte1"),
    ("recomp_fp_estimate_recip32", "a64_ffp_recpe1"),
    ("recomp_fixed_to_fp", "a64_ffp_fixed_to_fp"),
    ("recomp_fp_to_int", "a64_ffp_fp_to_int"),
    # Local vreg moves need no store-forwarding asm barrier
    ("a64_vm_stw", "a64_ffp_vm_stw"),
    ("a64_vm_stlo", "a64_ffp_vm_stlo"),
    ("a64_vm_set64", "a64_ffp_vset64"),
    ("a64_vset64", "a64_ffp_vset64"),
    ("a64_vset128", "a64_ffp_vset128"),
    ("a64_vst16", "a64_ffp_vst16"),
    ("a64_vset_lo", "a64_ffp_vset_lo"),
)
_HELPER_DICT = dict(_HELPER_MAP)
_HELPER_RE = re.compile(r"\b(" + "|".join(re.escape(k) for k, _ in _HELPER_MAP) + r")\(")

_FP_OP_RE = re.compile(
    r"\b(?:a64_v?fpx_\w+|a64_v?fcmp\w*|a64_fcmp(?:32|64)k|recomp_fp_estimate_\w+|recomp_fixed_to_fp|recomp_fp_to_int|a64_vm_mul32x2)\b"
)
_FUNC_HEAD_RE = re.compile(r"^(void f_([0-9a-f]{8})\(Ctx \*__restrict A64_NOESC c\) \{)\n(.*)\n\}$", re.S)
_SAFE_ATOMIC_PTR_RE = re.compile(r"__atomic_(?:load_n|fetch_add)\(\([\w ]+\*\)A64_PTR\(")
_BAD_TOKENS = (
    "excl_", "recomp_sj", "recomp_ldxr", "recomp_stxr", "recomp_ldxp", "recomp_stxp", "recomp_clrex",
    "a64_svc", "recomp_svc", "c->pc", "c->fpcr =", "c->fpcr=", "= c->fpsr;", "c->fpsr = ", "a64_poll", "A64_POLL",
    "c->tpidr_el0 =", "c->tpidr_el0=", "c->tpidrro_el0 =", "c->tpidrro_el0=",
    "a64_cas", "a64_ldar", "a64_ldaxr", "a64_stlr", "a64_stlxr", "a64_ldxr", "a64_stxr",
    "__atomic_store", "A64_PTR", "a64_set_nzcv", "a64_fcmp32(", "a64_fcmp64(", "a64_fcmp_set(",
    "recomp_v8_", "recomp_unhandled",
)
# Remaining ctx-touching helpers that would be unsafe to leave unrewritten
_UNSAFE_CTX_CALL_RE = re.compile(
    r"\b(a64_v?fpx_\w+|a64_v?fcmp\w*|recomp_fp_\w+|recomp_fixed_\w+)\("
)
_SLOW_FALLBACK_RE = re.compile(r"^a64_vfpx_\w+_slow\d(?:max)?$")
_A64_FN_ENUM_RE = re.compile(r"^\s*enum \{ a64_fn_ = 0x[0-9a-f]+U \};\s*\n", re.M)

# Outbound call / exit patterns (applied per line)
_PLT_BRANCH_RE = re.compile(
    r"if \(__builtin_expect\(hos_plt_trace_on, 0\)\) (f_[0-9a-f]{8})\(c\); else (imp_\w+)\(c\);"
)
_PLT_TAIL_RE = re.compile(
    r"if \(__builtin_expect\(hos_plt_trace_on, 0\)\) TAILCALL\((f_[0-9a-f]{8})\); TAILCALL\((imp_\w+)\);"
)
_ICALL_RE = re.compile(r"A64_ICALL\(c, ([^;)]+)\);")
_IJUMP_RE = re.compile(r"A64_IJUMP\(c, ([^;)]+)\); return;")
_TRAP_RE = re.compile(r"a64_trap\(c, ([^,)]+), ([^)]+)\); return;")
_TAIL_RE = re.compile(r"TAILCALL\((f_[0-9a-f]{8}|imp_\w+)\);")
_CALL_RE = re.compile(r"\b(f_[0-9a-f]{8}|imp_\w+)\(c\);")
_RET_RE = re.compile(r"\breturn;")
_LEFTOVER_RE = re.compile(r"\b(?:f_[0-9a-f]{8}|imp_\w+|A64_I(?:CALL|JUMP)|a64_trap)\(c\b")


def threshold():
    """minimum FP-op count for AG_LIFT_FASTFP (0 = off, 1/on/yes = DEFAULT_MIN_OPS, N = N)"""
    v = os.environ.get("AG_LIFT_FASTFP", "").strip().lower()
    if v in ("", "0", "off", "false", "no"):
        return 0
    if v in ("1", "on", "yes"):
        return DEFAULT_MIN_OPS
    return int(v) if v.isdigit() else 0


def armv8_recpe_table():
    """ARMv8 DDI 0487 FPURecipEstimate 256-entry 8-bit fraction table."""
    out = []
    for i in range(256):
        s = 256 + i
        out.append(((524288 // (2 * s + 1)) + 1) // 2 - 256)
    return out


def armv8_rsqrte_table():
    """ARMv8 DDI 0487 FPURSqrtEstimate 512-entry 8-bit fraction table (indexed by (exp&1)<<8 | frac[22:15])."""
    out = []
    for i in range(512):
        if i < 256:
            m = 256 + (i & ~1) + 1
            b = 511
            while (2 * b - 1) * (2 * b - 1) * m >= (1 << 27):
                b -= 1
        else:
            m = 2 * (128 + ((i - 256) >> 1)) + 1
            b = 511
            while (2 * b - 1) * (2 * b - 1) * m >= (1 << 28):
                b -= 1
        out.append(b - 256)
    return out


def _fmt_table(name, vals):
    rows = [",".join(str(x) for x in vals[i:i + 24]) for i in range(0, len(vals), 24)]
    return "static const uint8_t %s[%d] = {\n    %s\n};\n" % (name, len(vals), ",\n    ".join(rows))


def header_c():
    tables = ("/* ARMv8 FRECPE / FRSQRTE 8-bit estimate tables */\n"
              + _fmt_table("a64_ffp_recpe_tab", armv8_recpe_table())
              + _fmt_table("a64_ffp_rsqrte_tab", armv8_rsqrte_table()))
    return HEADER_C.replace("/* __A64_FFP_TABLES__ */\n", tables)


HEADER_C = r"""
/* (afterglow lifter/fastfp.py AG_LIFT_FASTFP) native SSE/FMA fast-FP and local-Ctx helpers.
 * Generated NaN sign is Arm-exact (positive qNaN); FPSR flags and two-NaN payload priority are not kept. */
#if defined(__SSE4_1__) && defined(__FMA__) && (defined(__x86_64__) || defined(_M_X64))
#define A64_FASTFP_HOST 1
#include <immintrin.h>
/* __A64_FFP_TABLES__ */
enum { A64_FFP_FZ = 0x01000000u, A64_FFP_OTHER = 0x06C8FF07u };
#define A64_FFP_BAR() __asm__ volatile("" ::: "memory")
#define A64_FFP_LIKELY(x) __builtin_expect(!!(x), 1)
#define A64_FFP_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define A64_FFP_LD(p) _mm_loadu_ps((const float *)(p))
#define A64_FFP_VLD(p) _mm_loadu_si128((const __m128i *)(p))
A64_INLINE void a64_ffp_vcopy(uint64_t *d, const uint64_t *s) { _mm_storeu_si128((__m128i *)d, A64_FFP_VLD(s)); }
A64_INLINE void a64_ffp_vm_stw(uint64_t *d, __m128i x) { _mm_storeu_si128((__m128i *)d, x); }
A64_INLINE void a64_ffp_vm_stlo(uint64_t *d, __m128i x) { _mm_storeu_si128((__m128i *)d, _mm_move_epi64(x)); }
A64_INLINE void a64_ffp_vset64(uint64_t *d, uint64_t v) { _mm_storeu_si128((__m128i *)d, _mm_cvtsi64_si128((long long)v)); }
A64_INLINE void a64_ffp_vset128(uint64_t *d, uint64_t lo, uint64_t hi) { _mm_storeu_si128((__m128i *)d, _mm_set_epi64x((long long)hi, (long long)lo)); }
A64_INLINE void a64_ffp_vst16(uint64_t *d, const void *s) { _mm_storeu_si128((__m128i *)d, A64_FFP_VLD(s)); }
A64_INLINE void a64_ffp_vset_lo(uint64_t *d, const void *s, size_t n) { uint64_t v = 0; memcpy(&v, s, n); a64_ffp_vset64(d, v); }
A64_INLINE __m128 a64_ffp_bits1(uint32_t x) { return _mm_castsi128_ps(_mm_set1_epi32((int)x)); }
A64_INLINE __m128 a64_ffp_fabs(__m128 a) { return _mm_andnot_ps(a64_ffp_bits1(0x80000000u), a); }
A64_INLINE __m128 a64_ffp_fneg(__m128 a) { return _mm_xor_ps(a64_ffp_bits1(0x80000000u), a); }
A64_INLINE __m128 a64_ffp_keep(__m128 a) { __asm__("" : "+x"(a)); return a; }
A64_INLINE __m128 a64_ffp_s(uint64_t v) { return _mm_castsi128_ps(_mm_cvtsi32_si128((int)(uint32_t)v)); }
A64_INLINE uint64_t a64_ffp_u(__m128 v) { return (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(v)); }
A64_INLINE __m128d a64_ffp_sd(uint64_t v) { return _mm_castsi128_pd(_mm_cvtsi64_si128((long long)v)); }
A64_INLINE uint64_t a64_ffp_ud(__m128d v) { return (uint64_t)_mm_cvtsi128_si64(_mm_castpd_si128(v)); }
A64_INLINE __m128 a64_ffp_two(const uint64_t *n) { return _mm_castpd_ps(_mm_loaddup_pd((const double *)n)); }
A64_INLINE void a64_ffp_out(uint64_t *d, __m128 r, int four) {
    if (four) _mm_storeu_ps((float *)d, r);
    else _mm_storeu_si128((__m128i *)d, _mm_move_epi64(_mm_castps_si128(r)));
}
/* Arm produces a positive quiet NaN (0x7fc00000) when an operation generates a new NaN; x86 produces negative. */
static __attribute__((noinline, cold)) __m128 a64_ffp_nan_fix(__m128 r, __m128 a, __m128 b) {
    const __m128 made = _mm_andnot_ps(_mm_cmpunord_ps(a, b), _mm_cmpunord_ps(r, r));
    return _mm_blendv_ps(r, a64_ffp_bits1(0x7fc00000u), made);
}
A64_INLINE __m128 a64_ffp_nan(__m128 r, __m128 a, __m128 b) {
    return A64_FFP_UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r))) ? a64_ffp_nan_fix(r, a, b) : r;
}
static __attribute__((noinline, cold)) __m128 a64_ffp_nan_fix3(__m128 r, __m128 a, __m128 b, __m128 z) {
    const __m128 inf = a64_ffp_bits1(0x7f800000u), o = _mm_setzero_ps();
    const __m128 bad = _mm_or_ps(_mm_and_ps(_mm_cmpeq_ps(a, o), _mm_cmpeq_ps(a64_ffp_fabs(b), inf)),
                                 _mm_and_ps(_mm_cmpeq_ps(b, o), _mm_cmpeq_ps(a64_ffp_fabs(a), inf)));
    const __m128 made = _mm_andnot_ps(_mm_or_ps(_mm_cmpunord_ps(a, b), _mm_cmpunord_ps(z, z)), _mm_cmpunord_ps(r, r));
    return _mm_blendv_ps(r, a64_ffp_bits1(0x7fc00000u), _mm_or_ps(made, bad));
}
A64_INLINE __m128 a64_ffp_nan3(__m128 r, __m128 a, __m128 b, __m128 z) {
    return A64_FFP_UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r))) ? a64_ffp_nan_fix3(r, a, b, z) : r;
}
static __attribute__((noinline, cold)) __m128d a64_ffp_nand_fix(__m128d r, __m128d a, __m128d b) {
    const __m128d made = _mm_andnot_pd(_mm_cmpunord_pd(a, b), _mm_cmpunord_pd(r, r));
    return _mm_blendv_pd(r, _mm_castsi128_pd(_mm_set1_epi64x((long long)0x7ff8000000000000ULL)), made);
}
A64_INLINE __m128d a64_ffp_nand(__m128d r, __m128d a, __m128d b) {
    return A64_FFP_UNLIKELY(_mm_movemask_pd(_mm_cmpunord_pd(r, r)) & 1) ? a64_ffp_nand_fix(r, a, b) : r;
}
static __attribute__((noinline, cold)) __m128d a64_ffp_nand_fix3(__m128d r, __m128d a, __m128d b, __m128d z) {
    const __m128d inf = _mm_castsi128_pd(_mm_set1_epi64x((long long)0x7ff0000000000000ULL));
    const __m128d sgn = _mm_castsi128_pd(_mm_set1_epi64x((long long)0x8000000000000000ULL));
    const __m128d o = _mm_setzero_pd();
    const __m128d bad = _mm_or_pd(_mm_and_pd(_mm_cmpeq_pd(a, o), _mm_cmpeq_pd(_mm_andnot_pd(sgn, b), inf)),
                                  _mm_and_pd(_mm_cmpeq_pd(b, o), _mm_cmpeq_pd(_mm_andnot_pd(sgn, a), inf)));
    const __m128d made = _mm_andnot_pd(_mm_or_pd(_mm_cmpunord_pd(a, b), _mm_cmpunord_pd(z, z)), _mm_cmpunord_pd(r, r));
    return _mm_blendv_pd(r, _mm_castsi128_pd(_mm_set1_epi64x((long long)0x7ff8000000000000ULL)), _mm_or_pd(made, bad));
}
A64_INLINE __m128d a64_ffp_nand3(__m128d r, __m128d a, __m128d b, __m128d z) {
    return A64_FFP_UNLIKELY(_mm_movemask_pd(_mm_cmpunord_pd(r, r)) & 1) ? a64_ffp_nand_fix3(r, a, b, z) : r;
}
static __attribute__((noinline, cold)) __m128 a64_ffp_step_fix(__m128 r, __m128 a, __m128 b, float v) {
    const __m128 inf = a64_ffp_bits1(0x7f800000u), z = _mm_setzero_ps();
    const __m128 m = _mm_or_ps(_mm_and_ps(_mm_cmpeq_ps(a, z), _mm_cmpeq_ps(a64_ffp_fabs(b), inf)),
                               _mm_and_ps(_mm_cmpeq_ps(b, z), _mm_cmpeq_ps(a64_ffp_fabs(a), inf)));
    return _mm_blendv_ps(a64_ffp_nan_fix(r, a, b), _mm_set1_ps(v), m);
}
static __attribute__((noinline, cold)) __m128 a64_ffp_rsqrts_fix(__m128 r, __m128 a, __m128 b) {
    const __m128 inf = a64_ffp_bits1(0x7f800000u), swap = _mm_cmplt_ps(a64_ffp_fabs(a), a64_ffp_fabs(b));
    const __m128 hi = _mm_blendv_ps(a, b, swap), lo = _mm_blendv_ps(b, a, swap);
    const __m128 q = _mm_fnmadd_ps(_mm_mul_ps(hi, _mm_set1_ps(0.5f)), lo, _mm_set1_ps(1.5f));
    r = _mm_blendv_ps(r, q, _mm_cmpeq_ps(a64_ffp_fabs(r), inf));
    return a64_ffp_step_fix(r, a, b, 1.5f);
}
A64_INLINE __m128 a64_ffp_rsqrts4(__m128 a, __m128 b) {
    const __m128 r = _mm_mul_ps(_mm_fnmadd_ps(a, b, _mm_set1_ps(3.0f)), _mm_set1_ps(0.5f));
    if (A64_FFP_UNLIKELY(_mm_movemask_ps(_mm_cmpnlt_ps(a64_ffp_fabs(r), a64_ffp_bits1(0x7f800000u)))))
        return a64_ffp_rsqrts_fix(r, a, b);
    return r;
}
A64_INLINE __m128 a64_ffp_recps4(__m128 a, __m128 b) {
    const __m128 r = _mm_fnmadd_ps(a, b, _mm_set1_ps(2.0f));
    if (A64_FFP_UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r)))) return a64_ffp_step_fix(r, a, b, 2.0f);
    return r;
}
/* vector FP helpers (matching a64_fpx.h signatures) */
A64_INLINE void a64_ffp_vfpx_add32(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = A64_FFP_LD(m);
    a64_ffp_out(d, a64_ffp_nan(_mm_add_ps(a, b), a, b), k == 4);
}
A64_INLINE void a64_ffp_vfpx_sub32(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = A64_FFP_LD(m);
    a64_ffp_out(d, a64_ffp_nan(_mm_sub_ps(a, b), a, b), k == 4);
}
A64_INLINE void a64_ffp_vfpx_mul32(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = A64_FFP_LD(m);
    a64_ffp_out(d, a64_ffp_nan(_mm_mul_ps(a, b), a, b), k == 4);
}
A64_INLINE void a64_ffp_vm_mul32x2(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    (void)c; (void)k; const __m128 a = a64_ffp_two(n), b = a64_ffp_two(m);
    a64_ffp_out(d, a64_ffp_nan(_mm_mul_ps(a, b), a, b), 0);
}
A64_INLINE void a64_ffp_vfpx_div32(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int bytes) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = A64_FFP_LD(m), r = _mm_div_ps(a, b);
    a64_ffp_out(d, A64_FFP_UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r)) & (bytes == 16 ? 15 : 3))
        ? a64_ffp_nan_fix(r, a, b) : r, bytes == 16);
}
A64_INLINE int a64_ffp_vfpx_mul32_lane(Ctx *c, uint64_t *d, const uint64_t *n, const void *mb, int k) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = _mm_set1_ps(*(const float *)mb);
    a64_ffp_out(d, a64_ffp_nan(_mm_mul_ps(a, b), a, b), k == 4);
    return 1;
}
A64_INLINE int a64_ffp_vfpx_fma32(Ctx *c, uint64_t *d, const uint64_t *n, const void *mb, int k) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = _mm_set1_ps(*(const float *)mb), z = A64_FFP_LD(d);
    a64_ffp_out(d, a64_ffp_nan3(_mm_fmadd_ps(a, b, z), a, b, z), k == 4);
    return 1;
}
A64_INLINE void a64_ffp_vfpx_fma32_reg(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int bytes, int fmls) {
    (void)c;
    const __m128 a = fmls ? a64_ffp_keep(a64_ffp_fneg(A64_FFP_LD(n))) : A64_FFP_LD(n);
    const __m128 b = A64_FFP_LD(m), z = A64_FFP_LD(d);
    a64_ffp_out(d, a64_ffp_nan3(_mm_fmadd_ps(a, b, z), a, b, z), bytes == 16);
}
A64_INLINE void a64_ffp_fmls_lane(uint64_t *d, const uint64_t *n, const void *mb) {
    const __m128 a = a64_ffp_keep(a64_ffp_fneg(A64_FFP_LD(n)));
    const __m128 b = _mm_set1_ps(*(const float *)mb), z = A64_FFP_LD(d);
    a64_ffp_out(d, a64_ffp_nan3(_mm_fmadd_ps(a, b, z), a, b, z), 1);
}
A64_INLINE int a64_ffp_vfpx_addp32(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = A64_FFP_LD(m);
    if (k == 4) {
        const __m128 lo = _mm_shuffle_ps(a, b, 0x88), hi = _mm_shuffle_ps(a, b, 0xDD);
        a64_ffp_out(d, a64_ffp_nan(_mm_add_ps(lo, hi), lo, hi), 1);
        return 1;
    }
    const __m128 q = _mm_unpacklo_ps(a, b), hi = _mm_movehl_ps(q, q);
    a64_ffp_out(d, a64_ffp_nan(_mm_add_ps(q, hi), q, hi), 0);
    return 1;
}
A64_INLINE int a64_ffp_vfpx_minmax(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int is_max) {
    (void)c; const __m128 a = A64_FFP_LD(n), b = A64_FFP_LD(m), u = _mm_cmpunord_ps(a, b);
    const __m128 r = is_max ? _mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a))
                            : _mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a));
    a64_ffp_out(d, _mm_blendv_ps(r, _mm_add_ps(a, b), u), k == 4);
    return 1;
}
A64_INLINE __m128 a64_ffp_cmp(__m128 a, __m128 b, int op) {
    return op == 0 ? _mm_cmpge_ps(a, b) : op == 1 ? _mm_cmpgt_ps(a, b) : _mm_cmpeq_ps(a, b);
}
A64_INLINE int a64_ffp_vfcmp(Ctx *c, uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int op) {
    (void)c; a64_ffp_out(d, a64_ffp_cmp(A64_FFP_LD(n), A64_FFP_LD(m), op), k == 4); return 1;
}
A64_INLINE int a64_ffp_vfcmp0(Ctx *c, uint64_t *d, const uint64_t *n, int k, int op, int zfirst) {
    (void)c; const __m128 a = A64_FFP_LD(n), z = _mm_setzero_ps();
    a64_ffp_out(d, zfirst ? a64_ffp_cmp(z, a, op) : a64_ffp_cmp(a, z, op), k == 4);
    return 1;
}
A64_INLINE uint32_t a64_ffp_fcmp32k(Ctx *c, const void *pa, const void *pb) {
    (void)c; float a, b; memcpy(&a, pa, 4); memcpy(&b, pb, 4);
    return __builtin_isunordered(a, b) ? 0u : 4u | (uint32_t)(a < b) | ((uint32_t)(a == b) << 1);
}
A64_INLINE uint32_t a64_ffp_fcmp64k(Ctx *c, const void *pa, const void *pb) {
    (void)c; double a, b; memcpy(&a, pa, 8); memcpy(&b, pb, 8);
    return __builtin_isunordered(a, b) ? 0u : 4u | (uint32_t)(a < b) | ((uint32_t)(a == b) << 1);
}
/* scalar FP helpers (matching a64_fpx_* signatures) */
A64_INLINE uint64_t a64_ffp_add32(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; const __m128 x = a64_ffp_s(a), y = a64_ffp_s(b);
    return a64_ffp_u(a64_ffp_nan(_mm_add_ss(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_sub32(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; const __m128 x = a64_ffp_s(a), y = a64_ffp_s(b);
    return a64_ffp_u(a64_ffp_nan(_mm_sub_ss(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_mul32(Ctx *c, uint64_t a, uint64_t b, uint64_t z) {
    (void)c; (void)z; const __m128 x = a64_ffp_s(a), y = a64_ffp_s(b);
    return a64_ffp_u(a64_ffp_nan(_mm_mul_ss(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_fma32(Ctx *c, uint64_t a, uint64_t b, uint64_t z) {
    (void)c; const __m128 x = a64_ffp_keep(a64_ffp_s(a)), y = a64_ffp_s(b), w = a64_ffp_keep(a64_ffp_s(z));
    return a64_ffp_u(a64_ffp_nan3(_mm_fmadd_ss(x, y, w), x, y, w));
}
A64_INLINE uint64_t a64_ffp_div32(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; const __m128 x = a64_ffp_s(a), y = a64_ffp_s(b);
    return a64_ffp_u(a64_ffp_nan(_mm_div_ss(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_sqrt32(Ctx *c, uint64_t a) {
    (void)c; const __m128 x = a64_ffp_s(a);
    return a64_ffp_u(a64_ffp_nan(_mm_sqrt_ss(x), x, x));
}
A64_INLINE uint64_t a64_ffp_rsqrts32(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; return a64_ffp_u(a64_ffp_rsqrts4(a64_ffp_s(a), a64_ffp_s(b)));
}
A64_INLINE uint64_t a64_ffp_recps32(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; return a64_ffp_u(a64_ffp_recps4(a64_ffp_s(a), a64_ffp_s(b)));
}
A64_INLINE uint64_t a64_ffp_add64(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; const __m128d x = a64_ffp_sd(a), y = a64_ffp_sd(b);
    return a64_ffp_ud(a64_ffp_nand(_mm_add_sd(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_sub64(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; const __m128d x = a64_ffp_sd(a), y = a64_ffp_sd(b);
    return a64_ffp_ud(a64_ffp_nand(_mm_sub_sd(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_mul64(Ctx *c, uint64_t a, uint64_t b, uint64_t z) {
    (void)c; (void)z; const __m128d x = a64_ffp_sd(a), y = a64_ffp_sd(b);
    return a64_ffp_ud(a64_ffp_nand(_mm_mul_sd(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_fma64(Ctx *c, uint64_t a, uint64_t b, uint64_t z) {
    (void)c; const __m128d x = a64_ffp_sd(a), y = a64_ffp_sd(b), w = a64_ffp_sd(z);
    return a64_ffp_ud(a64_ffp_nand3(_mm_fmadd_sd(x, y, w), x, y, w));
}
A64_INLINE uint64_t a64_ffp_div64(Ctx *c, uint64_t a, uint64_t b) {
    (void)c; const __m128d x = a64_ffp_sd(a), y = a64_ffp_sd(b);
    return a64_ffp_ud(a64_ffp_nand(_mm_div_sd(x, y), x, y));
}
A64_INLINE uint64_t a64_ffp_sqrt64(Ctx *c, uint64_t a) {
    (void)c; const __m128d x = a64_ffp_sd(a);
    return a64_ffp_ud(a64_ffp_nand(_mm_sqrt_sd(x, x), x, x));
}
/* ARMv8 FRECPE / FRSQRTE table estimates */
A64_INLINE __m128i a64_ffp_ult(__m128i x, uint32_t k) {
    return _mm_cmpgt_epi32(_mm_set1_epi32((int)(k ^ 0x80000000u)), _mm_xor_si128(x, _mm_set1_epi32((int)0x80000000u)));
}
A64_INLINE __m128i a64_ffp_tab4(const uint8_t *t, __m128i i) {
    const uint64_t lo = (uint64_t)_mm_cvtsi128_si64(i), hi = (uint64_t)_mm_extract_epi64(i, 1);
    const __m128i a = _mm_insert_epi32(_mm_cvtsi32_si128((int)t[(uint32_t)lo]), (int)t[lo >> 32], 1);
    const __m128i b = _mm_insert_epi32(_mm_cvtsi32_si128((int)t[(uint32_t)hi]), (int)t[hi >> 32], 1);
    return _mm_unpacklo_epi64(a, b);
}
static __attribute__((noinline, cold)) __m128 a64_ffp_est_slow(Ctx *c, __m128 a, int rsqrt) {
    uint32_t v[4], r[4];
    _mm_storeu_ps((float *)v, a);
    for (int i = 0; i < 4; i++) {
        const uint32_t q = v[i] & 0x7fffffffu;
        if (!q) r[i] = v[i] | 0x7f800000u;
        else if (rsqrt && v[i] - 0x00800000u < 0x7f000000u)
            r[i] = ((380u - (v[i] >> 23)) >> 1) << 23 | (uint32_t)a64_ffp_rsqrte_tab[(v[i] >> 15) & 511] << 15;
        else if (!rsqrt && q - 0x00800000u < 0x7e000000u)
            r[i] = (v[i] ^ q) | (253u - (q >> 23)) << 23 | (uint32_t)a64_ffp_recpe_tab[(q >> 15) & 255] << 15;
        else
            r[i] = (uint32_t)(rsqrt ? recomp_fp_estimate_rsqrt32(c, v[i]) : recomp_fp_estimate_recip32(c, v[i]));
    }
    return _mm_loadu_ps((const float *)r);
}
A64_INLINE __m128 a64_ffp_rsqrte4(Ctx *c, __m128 a) {
    const __m128i x = _mm_castps_si128(a);
    if (A64_FFP_UNLIKELY(_mm_movemask_epi8(a64_ffp_ult(_mm_sub_epi32(x, _mm_set1_epi32(0x00800000)), 0x7f000000u)) != 0xffff))
        return a64_ffp_est_slow(c, a, 1);
    const __m128i e = a64_ffp_tab4(a64_ffp_rsqrte_tab, _mm_and_si128(_mm_srli_epi32(x, 15), _mm_set1_epi32(511)));
    return _mm_castsi128_ps(_mm_or_si128(_mm_slli_epi32(_mm_srli_epi32(_mm_sub_epi32(_mm_set1_epi32(380), _mm_srli_epi32(x, 23)), 1), 23),
                                         _mm_slli_epi32(e, 15)));
}
A64_INLINE __m128 a64_ffp_recpe4(Ctx *c, __m128 a) {
    const __m128i x = _mm_castps_si128(a), s = _mm_and_si128(x, _mm_set1_epi32((int)0x80000000u)), m = _mm_xor_si128(x, s);
    if (A64_FFP_UNLIKELY(_mm_movemask_epi8(a64_ffp_ult(_mm_sub_epi32(m, _mm_set1_epi32(0x00800000)), 0x7e000000u)) != 0xffff))
        return a64_ffp_est_slow(c, a, 0);
    const __m128i e = a64_ffp_tab4(a64_ffp_recpe_tab, _mm_and_si128(_mm_srli_epi32(m, 15), _mm_set1_epi32(255)));
    return _mm_castsi128_ps(_mm_or_si128(_mm_or_si128(_mm_slli_epi32(_mm_sub_epi32(_mm_set1_epi32(253), _mm_srli_epi32(m, 23)), 23), s),
                                         _mm_slli_epi32(e, 15)));
}
A64_INLINE uint64_t a64_ffp_rsqrte1(Ctx *c, uint64_t v) {
    const uint32_t x = (uint32_t)v;
    if (A64_FFP_UNLIKELY(x - 0x00800000u >= 0x7f000000u)) {
        float fx; memcpy(&fx, &x, 4);
        return a64_ffp_u(a64_ffp_est_slow(c, _mm_set1_ps(fx), 1));
    }
    return ((380u - (x >> 23)) >> 1) << 23 | (uint32_t)a64_ffp_rsqrte_tab[(x >> 15) & 511] << 15;
}
A64_INLINE uint64_t a64_ffp_recpe1(Ctx *c, uint64_t v) {
    const uint32_t x = (uint32_t)v, m = x & 0x7fffffffu;
    if (A64_FFP_UNLIKELY(m - 0x00800000u >= 0x7e000000u)) {
        float fx; memcpy(&fx, &x, 4);
        return a64_ffp_u(a64_ffp_est_slow(c, _mm_set1_ps(fx), 0));
    }
    return (x ^ m) | (253u - (m >> 23)) << 23 | (uint32_t)a64_ffp_recpe_tab[(m >> 15) & 255] << 15;
}
A64_INLINE void a64_ffp_est_rsqrt(Ctx *c, uint64_t *d, const uint64_t *n, int k) {
    a64_ffp_out(d, a64_ffp_rsqrte4(c, k == 4 ? A64_FFP_LD(n) : a64_ffp_two(n)), k == 4);
}
A64_INLINE void a64_ffp_est_recip(Ctx *c, uint64_t *d, const uint64_t *n, int k) {
    a64_ffp_out(d, a64_ffp_recpe4(c, k == 4 ? A64_FFP_LD(n) : a64_ffp_two(n)), k == 4);
}
A64_INLINE void a64_ffp_rsqrts_vec(uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    a64_ffp_out(d, a64_ffp_rsqrts4(A64_FFP_LD(n), A64_FFP_LD(m)), k == 4);
}
A64_INLINE void a64_ffp_recps_vec(uint64_t *d, const uint64_t *n, const uint64_t *m, int k) {
    a64_ffp_out(d, a64_ffp_recps4(A64_FFP_LD(n), A64_FFP_LD(m)), k == 4);
}
/* scalar & vector int <-> float conversions */
A64_INLINE uint64_t a64_ffp_fixed_to_fp(uint64_t v, unsigned fp, unsigned in, unsigned fbits, unsigned sgn, uint64_t fpcr, uint64_t *fpsr) {
    (void)fpsr;
    if (fp == 32 && in == 32 && !fbits)
        return a64_ffp_u(sgn ? _mm_cvtsi32_ss(_mm_setzero_ps(), (int)(uint32_t)v)
                             : _mm_cvtsi64_ss(_mm_setzero_ps(), (long long)(uint32_t)v));
    uint64_t flags = 0;
    return recomp_fixed_to_fp(v, fp, in, fbits, sgn, fpcr, &flags);
}
A64_INLINE uint64_t a64_ffp_fp_to_int(uint64_t v, unsigned fp, unsigned in, unsigned sgn, unsigned mode, uint64_t fpcr, uint64_t *fpsr) {
    (void)fpsr;
    if (fp == 32 && in == 32 && mode == 3) {
        if (sgn) {
            const int r = _mm_cvttss_si32(a64_ffp_s(v));
            if (A64_FFP_LIKELY(r != (int)0x80000000)) return (uint32_t)r;
        } else {
            const long long r = _mm_cvttss_si64(a64_ffp_s(v));
            if (A64_FFP_LIKELY((uint64_t)r <= 0xffffffffull)) return (uint64_t)r;
        }
    }
    uint64_t flags = 0;
    return recomp_fp_to_int(v, fp, in, sgn, mode, fpcr, &flags);
}
A64_INLINE void a64_ffp_itof4(uint64_t *d, const uint64_t *n, int k, int sgn) {
    const __m128i x = A64_FFP_VLD(n);
    a64_ffp_out(d, sgn ? _mm_cvtepi32_ps(x)
                       : _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(x, 16)), _mm_set1_ps(65536.0f)),
                                    _mm_cvtepi32_ps(_mm_and_si128(x, _mm_set1_epi32(0xffff)))), k == 4);
}
A64_INLINE void a64_ffp_ftoi4(uint64_t fpcr, uint64_t *d, const uint64_t *n, int k) {
    const __m128 a = k == 4 ? A64_FFP_LD(n) : a64_ffp_two(n);
    const __m128i r = _mm_cvttps_epi32(a);
    if (A64_FFP_LIKELY(!_mm_movemask_epi8(_mm_cmpeq_epi32(r, _mm_set1_epi32((int)0x80000000))))) {
        a64_ffp_out(d, _mm_castsi128_ps(r), k == 4);
        return;
    }
    uint32_t v[4], o[4];
    uint64_t flags = 0;
    _mm_storeu_ps((float *)v, a);
    for (int i = 0; i < 4; i++) o[i] = (uint32_t)a64_ffp_fp_to_int(v[i], 32, 32, 1, 3, fpcr, &flags);
    a64_ffp_out(d, _mm_loadu_ps((const float *)o), k == 4);
}
#else
#define A64_FASTFP_HOST 0
#endif
"""


def _sync_code(dst, src, xr, vr, full_in):
    parts = ["%s->x[%d]=%s->x[%d];" % (dst, i, src, i) for i in xr]
    parts += ["a64_ffp_vcopy(%s->vreg[%d],%s->vreg[%d]);" % (dst, i, src, i) for i in vr]
    parts += ["%s->%s=%s->%s;" % (dst, f, src, f) for f in ("n", "z", "c", "v", "fpsr")]
    if full_in:
        parts += ["%s->fpcr=%s->fpcr;" % (dst, src),
                  "%s->tpidr_el0=%s->tpidr_el0;" % (dst, src),
                  "%s->tpidrro_el0=%s->tpidrro_el0;" % (dst, src)]
    return " ".join(parts)


def rewrite(raw_text, exact_text, min_ops, stats=None):
    """Rewrite an eligible vector/FP-heavy function to local-Ctx registers and native SSE/FMA ops.
    Falls back to `exact_text` when `c->fpcr & A64_FFP_OTHER` or `!A64_FASTFP_HOST`."""
    def skip():
        if stats is not None:
            stats["fastfp_skipped"] += 1
        return exact_text, False

    m = _FUNC_HEAD_RE.match(raw_text.strip())
    if not m:
        return exact_text, False
    head, addr, body = m.group(1), m.group(2), m.group(3)
    if body.count("\n") > MAX_BODY_LINES:
        return skip()
    # Strip SYNC_MARK comments inserted by a64_lift for reglocals/flaglocals
    body = a64_lift.SYNC_MARK.sub("", body)

    fp_ops = len(_FP_OP_RE.findall(body))
    vreg_refs = re.findall(r"c->vreg\[(\d+)\]", body)
    if fp_ops == 0:
        if len(vreg_refs) < DEFAULT_MIN_VREG:
            return exact_text, False
    elif fp_ops < min_ops:
        return exact_text, False

    has_fp = fp_ops > 0
    # FP path runs inside a64_ffp_b_*(rc, _ffp_m) and restores MXCSR after, so it cannot musttail
    if has_fp and "TAILCALL(" in body:
        return skip()

    # Safety checks on raw body
    clean = _SAFE_ATOMIC_PTR_RE.sub("", body)
    for bad in _BAD_TOKENS:
        if bad in clean:
            return skip()
    if body.count("c->vreg[") != len(vreg_refs):
        return skip()
    xreg_refs = re.findall(r"c->x\[(\d+)\]", body)
    if body.count("c->x[") != len(xreg_refs):
        return skip()

    vr = sorted({int(x) for x in vreg_refs})
    xr = {int(x) for x in xreg_refs}
    if "A64_PLT_X16_X17" in body:
        xr |= {16, 17}
    xr = sorted(xr)

    # Preserve enum { a64_fn_ = ... } from unmark() if present
    fn_enum = ""
    em = _A64_FN_ENUM_RE.search(body)
    if em:
        fn_enum = em.group(0)
        body = body[:em.start()] + body[em.end():]

    # Vectorized idioms first, then direct helper renames
    b = body
    for rx, fn in _IDIOMS:
        b = rx.sub(fn, b)
    b = _BYEL_FMLS.sub(
        lambda mm: "a64_ffp_fmls_lane(c->vreg[%s],c->vreg[%s],(const uint8_t*)c->vreg[%s]+%s);"
        % (mm.group(6), mm.group(1), mm.group(2), mm.group(3))
        if mm.group(4) == mm.group(5) == mm.group(6) else mm.group(0),
        b,
    )
    b = _HELPER_RE.sub(lambda mm: _HELPER_DICT[mm.group(1)] + "(", b)

    # Verify no unrewritten FP/soft-float helper remains (except _slow fallbacks dead-eliminated by `if (!1)`)
    for h in _UNSAFE_CTX_CALL_RE.findall(b):
        if not _SLOW_FALLBACK_RE.match(h):
            return skip()

    sync_in = _sync_code("c", "rc", xr, vr, full_in=True)
    sync_out = _sync_code("rc", "c", xr, vr, full_in=False)
    # shortcut: FPCR/FTZ is checked once at entry; a callee that changes FPCR/FZ is not re-checked mid-function
    csr_pre = " if (_ffp_m) _mm_setcsr(_ffp_m);" if has_fp else ""
    csr_post = " if (_ffp_m) _mm_setcsr(_ffp_m | 0x8040u);" if has_fp else ""

    def wrap_call(stmt):
        return "{ %s A64_FFP_BAR();%s %s A64_FFP_BAR();%s %s }" % (sync_out, csr_pre, stmt, csr_post, sync_in)

    def wrap_tail(stmt):
        return "{ %s A64_FFP_BAR();%s %s __FFP_RET__ }" % (sync_out, csr_pre, stmt)

    def wrap_musttail(fn_name):
        return "{ %s A64_FFP_BAR(); __attribute__((musttail)) __FFP_RET_CALL__ %s(rc); }" % (sync_out, fn_name)

    out_lines = []
    for line in b.split("\n"):
        line = _PLT_TAIL_RE.sub(
            lambda mm: "{ %s A64_FFP_BAR(); if (__builtin_expect(hos_plt_trace_on, 0)) { __attribute__((musttail)) __FFP_RET_CALL__ %s(rc); } __attribute__((musttail)) __FFP_RET_CALL__ %s(rc); }"
            % (sync_out, mm.group(1), mm.group(2)),
            line,
        )
        line = _PLT_BRANCH_RE.sub(
            lambda mm: wrap_call("if (__builtin_expect(hos_plt_trace_on, 0)) %s(rc); else %s(rc);" % (mm.group(1), mm.group(2))),
            line,
        )
        line = _ICALL_RE.sub(lambda mm: wrap_call("A64_ICALL(rc, %s);" % mm.group(1)), line)
        line = _IJUMP_RE.sub(lambda mm: wrap_tail("A64_IJUMP(rc, %s);" % mm.group(1)), line)
        line = _TRAP_RE.sub(lambda mm: wrap_tail("a64_trap(rc, %s, %s);" % (mm.group(1), mm.group(2))), line)
        line = _TAIL_RE.sub(lambda mm: wrap_musttail(mm.group(1)), line)
        line = _CALL_RE.sub(lambda mm: wrap_call("%s(rc);" % mm.group(1)), line)
        line = _RET_RE.sub("{ %s return; }" % sync_out, line)
        line = line.replace("__FFP_RET_CALL__", "return").replace("__FFP_RET__", "return;")
        out_lines.append(line)
    b = "\n".join(out_lines)

    # Final safety check: no direct call/exit still passing local `c`
    if _LEFTOVER_RE.search(b):
        return skip()

    em2 = _FUNC_HEAD_RE.match(exact_text.strip())
    if not em2:
        return exact_text, False
    exact_body = em2.group(3)

    if has_fp:
        if stats is not None:
            stats["fastfp_fp_functions"] += 1
        fast_fn = (
            "void f_%s(Ctx *__restrict A64_NOESC c);\n"
            "#if A64_FASTFP_HOST\n"
            "static __attribute__((noinline)) void a64_ffp_b_%s(Ctx *__restrict rc, unsigned _ffp_m) {\n"
            "    (void)_ffp_m;\n"
            "%s"
            "    Ctx _ff; Ctx *const c = &_ff;\n"
            "    %s\n"
            "%s\n"
            "    %s\n"
            "}\n"
            "#endif\n"
            "%s\n"
            "#if A64_FASTFP_HOST\n"
            "    if (A64_FFP_LIKELY(!(c->fpcr & (A64_FFP_FZ | A64_FFP_OTHER)))) { a64_ffp_b_%s(c, 0); return; }\n"
            "    if (!(c->fpcr & A64_FFP_OTHER)) {\n"
            "        const unsigned _ffp_m = _mm_getcsr();\n"
            "        _mm_setcsr(_ffp_m | 0x8040u); A64_FFP_BAR();\n"
            "        a64_ffp_b_%s(c, _ffp_m);\n"
            "        A64_FFP_BAR(); _mm_setcsr(_ffp_m);\n"
            "        return;\n"
            "    }\n"
            "#endif\n"
            "%s\n"
            "}\n"
        ) % (addr, addr, fn_enum, sync_in, b, sync_out, head, addr, addr, exact_body)
        return fast_fn, True

    # Pure-vector zero-FP function: no FPCR check or fallback needed
    if stats is not None:
        stats["fastfp_vec_functions"] += 1
    vec_fn = (
        "%s\n"
        "#if A64_FASTFP_HOST\n"
        "    Ctx *const rc = c;\n"
        "%s"
        "    Ctx _ff; Ctx *const _lc = &_ff;\n"
        "    { Ctx *const c = _lc;\n"
        "    %s\n"
        "%s\n"
        "    %s\n"
        "    }\n"
        "#else\n"
        "%s\n"
        "#endif\n"
        "}\n"
    ) % (head, fn_enum, sync_in, b, sync_out, exact_body)
    return vec_fn, True


def install():
    """Inject the fast-FP headers into a64.h (after a64_suyu.h/a64_fpx.h)."""
    import rtgen
    anchor = '#include "a64_fpx.h"\n'
    rtgen.SUBST["a64.h"].append((anchor, anchor + header_c()))
