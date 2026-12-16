"""a64-kit's guest model (rt/a64.h, rt/a64_rt.c) with a 64-bit guest window, written next to the lifted code.

a64-kit maps all guest memory below 4 GB (`A64_MEM + (uint32_t)addr`): its own loader picks every address. Afterglow
does not fit: a 39-bit address space, ~9.5 GiB of planned memory on the 12 GB layout, 2x 5.7 GiB sparse GPU
regions. With A64_ADDR64 (defined by the generated header) an access is `A64_MEM + addr` over a reservation of the
whole 39-bit space (Eden's fastmem arena, or our own), and lookups of code addresses refuse anything above 4 GB
instead of truncating it (code always lies below: Eden loads it at 0x80000000).

It also adds the interrupt flag and A64_POLL that nx2/poll.py's loop-header polls use.

The changes are text substitutions on the vendored files, each required to match exactly once, so a refreshed
a64-kit that moved these lines fails here loudly instead of silently keeping the 32-bit window.
"""
import os
import re

import kit

POLL_DECL = r"""
/* (nx2/poll.py) loop-header interrupt polls: A64_POLLING builds call a64_poll, the backend's, when c->poll is set */
void a64_poll(Ctx *A64_NOESC c);
#if defined(A64_POLLING)
#define A64_POLL(c) do { if (__builtin_expect(__atomic_load_n(&(c)->poll, __ATOMIC_RELAXED) != 0, 0)) a64_poll(c); } while (0)
#else
#define A64_POLL(c) ((void)0)
#endif"""

ADDR64 = r"""#ifndef A64_ADDR64
#define A64_ADDR64 1   /* (nx2/rtgen.py: 64-bit guest window) */
#endif
#if A64_ADDR64
/* AArch64 TBI: the top byte of a data address is a tag the hardware ignores.
   (nx2/rtgen.py) Mask it, or a tagged guest pointer addresses memory 256 TB away. */
#define A64_PTR(a) (A64_MEM + ((uint64_t)(a) & 0x00FFFFFFFFFFFFFFULL))
#define A64_DIRTY_PAGES (1ull << 27)   /* (nx2/rtgen.py) A64_WRITE_TRACK: a mark per 4 KB page of the 512 GB window */
#else
#define A64_DIRTY_PAGES (1ull << 20)
#define A64_PTR(a) (A64_MEM + (uint32_t)(a))
#endif"""

TBI_FORMS = r"""#define A64_TBI_MASK 0x00FFFFFFFFFFFFFFULL
#if defined(A64_NO_TBI)
/* (build.py AFTERGLOW_TBI=off) no mask: only after an AFTERGLOW_TBI=count build saw no tagged pointer.
   hos_main.c reserves guards below and above the window, so a negative or just-too-large address still faults. */
#define A64_PTR(a) (A64_MEM + (uint64_t)(a))
#elif defined(A64_TBI_COUNT)
/* (build.py AFTERGLOW_TBI=count, measurement only) the mask as before, and every address with a top byte
   is reported to the host (hos_main.c a64_tbi_hit: a count per tag byte and the first callers) */
void a64_tbi_hit(uint64_t addr);
static inline __attribute__((always_inline)) uint8_t *a64_tbi_ptr(uint64_t a) {
    if (__builtin_expect(a >> 56 != 0, 0)) a64_tbi_hit(a);
    return A64_MEM + (a & A64_TBI_MASK);
}
#define A64_PTR(a) a64_tbi_ptr((uint64_t)(a))
#else
#define A64_PTR(a) (A64_MEM + ((uint64_t)(a) & A64_TBI_MASK))
#endif
"""

RET_MISMATCH = ("void a64_ret_mismatch(Ctx *A64_NOESC c, uint64_t pc);         "
                "/* RET to something other than the caller (debug builds) */")
THREAD = "    void *thread;               /* the OS layer's thread object */\n} GuestContext;"
LOOKUP = "    uint32_t a = (uint32_t)addr, lo = 0, hi = a64_fn_count;"
# (the soft write watch's table at the window's size, the address masked into it: a stray pointer marks a wrong
# page, never memory past the table)
MARK_NATIVE = r"""extern uint8_t a64_dirty[1u << 20];
/* (Tried 2026-10-21: reading a mark first and writing it only when clear, against cache lines moving between cores:
   game threads +1.1 ms a frame, the code 18 MB bigger. Not kept.) */
#define A64_MARK(a, n) (__atomic_store_n(&a64_dirty[(uint32_t)(a) >> 12], 1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_dirty[(uint32_t)((a) + (n) - 1) >> 12], 1, __ATOMIC_RELEASE))"""
MARK_NATIVE_64 = r"""extern uint8_t a64_dirty[A64_DIRTY_PAGES];
/* (Tried 2026-10-21: reading a mark first and writing it only when clear, against cache lines moving between cores:
   game threads +1.1 ms a frame, the code 18 MB bigger. Not kept.) */
#define A64_DIRTY_AT(a) (((uint64_t)(a) >> 12) & (A64_DIRTY_PAGES - 1))
#define A64_MARK(a, n) (__atomic_store_n(&a64_dirty[A64_DIRTY_AT(a)], 1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_dirty[A64_DIRTY_AT((a) + (n) - 1)], 1, __ATOMIC_RELEASE))"""

# AG_LIFT_DIRTYSUM=1 (lift time, default off): A64_MARK also marks the group of 64 pages its store's last page is in
# (a64_dirty_sum), so host/rx_backend.c collect_in skips 256 KB of unmarked pages with one byte where it read 64. A
# store whose first page ends the group before is found there: collect_in checks the page before a marked group.
MARK_SUM_64 = MARK_NATIVE_64.replace("#define A64_DIRTY_AT(a)", r"""#define A64_DIRTY_SUM 1   /* (nx2/rtgen.py AG_LIFT_DIRTYSUM) */
extern uint8_t a64_dirty_sum[A64_DIRTY_PAGES >> 6];
#define A64_DIRTY_AT(a)""").replace("1, __ATOMIC_RELEASE))", r"""1, __ATOMIC_RELEASE), \
                        __atomic_store_n(&a64_dirty_sum[A64_DIRTY_AT((a) + (n) - 1) >> 6], 1, __ATOMIC_RELEASE))""")
DIRTY_64 = "uint8_t a64_dirty[A64_DIRTY_PAGES];"

SUBST = {
    "a64.h": [
        (THREAD, THREAD.replace("\n} GuestContext;", "\n    uint32_t poll;              "
                                "/* (nx2/rtgen.py) interrupt request: A64_POLL calls a64_poll when set */\n} GuestContext;")),
        (RET_MISMATCH, RET_MISMATCH + POLL_DECL),
        ("#define A64_PTR(a) (A64_MEM + (uint32_t)(a))", ADDR64),
        (MARK_NATIVE, MARK_NATIVE_64),
    ],
    "a64_rt.c": [
        (LOOKUP, "#if A64_ADDR64\n    if (addr >> 32) return NULL;   /* (code lies below 4 GB: never a truncated match) */\n"
                 "#endif\n" + LOOKUP),
        ("uint8_t a64_dirty[1u << 20];", DIRTY_64),
    ],
}


def dirtysum():
    return os.environ.get("AG_LIFT_DIRTYSUM", "").strip().lower() not in ("", "0", "off", "no")


TBI_OLD = "#define A64_PTR(a) (A64_MEM + ((uint64_t)(a) & 0x00FFFFFFFFFFFFFFULL))\n"


def tbi_forms(text):
    """a64.h with the three-form A64_PTR; None when it already has it"""
    if "A64_TBI_MASK" in text:
        return None
    if text.count(TBI_OLD) != 1:
        raise SystemExit("rtgen: a64.h has no single A64_PTR line of the 64-bit window")
    return text.replace(TBI_OLD, TBI_FORMS)


def patch_tbi(gen_dir):
    """an existing lift's gen/a64.h gets the three-form A64_PTR without a relift: only that line changes.
    python lifter/rtgen.py --patch-tbi <work>/sa/gen. Every chunk recompiles after it (the header changed)."""
    path = os.path.join(gen_dir, "a64.h")
    new = tbi_forms(open(path, encoding="utf-8").read())
    if new is None:
        return False
    with open(path, "w", newline="\n", encoding="utf-8") as f:
        f.write(new)
    return True


# ---- other forms of the write mark (scripts/build.py AFTERGLOW_MARKS; codegen.py AG_LIFT_MARK_KEEP) ------------------
# count: every marked store also calls the host's counters. audit: the _nm stores of functions left off the
# keep-list mark a second table (host/hos_marks.c).
MARK_FORMS = r"""/* (afterglow rtgen.py) other forms of the mark, chosen by build.py AFTERGLOW_MARKS; none defined: the one above */
#if defined(A64_DIRTY_AT) && !defined(A64_NO_MARKS)
/* (host/hos_marks.c; never a tail call: its return address names the lifted function the store is in) */
__attribute__((not_tail_called)) void a64_mark_count(uint64_t a, uint32_t n);
void a64_mark_audit(uint64_t a, uint32_t n, uint32_t fn);
#if defined(A64_MARK_COUNT)
static inline __attribute__((always_inline)) void a64_mark_plain_(uint64_t a, uint32_t n) { (void)n; A64_MARK(a, n); }
#undef A64_MARK
#define A64_MARK(a, n) (a64_mark_count((uint64_t)(a), (uint32_t)(n)), a64_mark_plain_((uint64_t)(a), (uint32_t)(n)))
#endif
#endif
/* a store of a function left off the keep-list (AG_LIFT_MARK_KEEP): no mark, or the audit build's second table with
   the function's address (a64_fn_, which codegen.py declares in each such function) */
#if defined(A64_MARK_AUDIT) && defined(A64_DIRTY_AT) && !defined(A64_NO_MARKS)
#define A64_MARK_NM(a, n) a64_mark_audit((uint64_t)(a), (uint32_t)(n), a64_fn_)
#else
#define A64_MARK_NM(a, n) ((void)0)
#endif
"""
MARK_FORMS_AT = "A64_INLINE uint64_t recomp_load8(GuestContext *c, uint64_t a)"
MARKED_HELPER = re.compile(r"^A64_INLINE void (\w+)\((GuestContext \*c, [^)]*)\) (\{.*)A64_MARK\((.*), (\d+)\);(.*\}\n)", re.M)
NM_HEAD = ("/* (afterglow rtgen.py) the marked stores for functions left off the keep-list: the store, then A64_MARK_NM "
           "where the\n   function is known (macros: the audit build reads the address arguments twice) */\n")


def _nm_helper(m):
    name, params, pre, at, size, post = m.groups()
    names = ", ".join(w.split()[-1].lstrip("*") for w in params.split(","))
    return ("A64_INLINE void %s_nm_(%s) %s(void)0;%s#define %s_nm(%s) (%s_nm_(%s), A64_MARK_NM(%s, %s))\n"
            % (name, params, pre, post, name, names, name, names, at, size))


def marks_forms(text):
    """a64.h with the mark's other forms and an _nm copy of every one-line marked store helper; None when it has them"""
    if "A64_MARK_NM" in text:
        return None
    if text.count(MARK_FORMS_AT) != 1:
        raise SystemExit("rtgen: a64.h has no single recomp_load8 line to put the mark forms before")
    text = text.replace(MARK_FORMS_AT, MARK_FORMS + MARK_FORMS_AT)
    helpers = list(MARKED_HELPER.finditer(text))
    if len(helpers) < 10:
        raise SystemExit("rtgen: %d marked store helpers found in a64.h (10 or 16 expected)" % len(helpers))
    nm = "".join(_nm_helper(m) for m in helpers)
    at = helpers[-1].end()
    return text[:at] + NM_HEAD + nm + text[at:]


def marks_helpers(text):
    """the names of the _nm helpers a64.h defines"""
    return set(re.findall(r"^#define (\w+_nm)\(", text, re.M))


def patch_marks(gen_dir):
    """an existing lift's gen/a64.h gets the mark forms without a relift: python lifter/rtgen.py --patch-marks
    <work>/sa/gen. With no AFTERGLOW_MARKS flag the compiled code is the same; every chunk recompiles once."""
    path = os.path.join(gen_dir, "a64.h")
    new = marks_forms(open(path, encoding="utf-8").read())
    if new is None:
        return False
    with open(path, "w", newline="\n", encoding="utf-8") as f:
        f.write(new)
    return True


def mark_keep():
    return os.environ.get("AG_LIFT_MARK_KEEP", "").strip()


def write(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    extra = {"a64.h": [(MARK_NATIVE_64, MARK_SUM_64)],
             "a64_rt.c": [(DIRTY_64, DIRTY_64 + "\nuint8_t a64_dirty_sum[A64_DIRTY_PAGES >> 6];")]} if dirtysum() else {}
    for name, subs in SUBST.items():
        subs = subs + extra.get(name, [])
        text = open(os.path.join(kit.KIT, "rt", name), encoding="utf-8").read()
        for old, new in subs:
            n = text.count(old)
            if n != 1:
                raise SystemExit("rtgen: %r found %d times in a64-kit rt/%s (expected once): update nx2/rtgen.py"
                                 % (old[:60], n, name))
            text = text.replace(old, new)
        if name == "a64.h" and os.environ.get("AFTERGLOW_TBI", "").strip().lower() in ("count", "off"):
            text = tbi_forms(text)
        if name == "a64.h" and mark_keep():   # (only then: a lift without the knob writes the header it always did)
            text = marks_forms(text)
        head = "/* Generated by afterglow nx2/rtgen.py from a64-kit rt/%s (64-bit guest window). Do not edit. */\n" % name
        with open(os.path.join(out_dir, name), "w", newline="\n", encoding="utf-8") as f:
            f.write(head + text)
    return out_dir


if __name__ == "__main__":
    import sys
    if len(sys.argv) == 3 and sys.argv[1] == "--patch-tbi":
        print("a64.h: %s" % ("A64_PTR now has the AFTERGLOW_TBI forms" if patch_tbi(sys.argv[2]) else "already patched"))
    elif len(sys.argv) == 3 and sys.argv[1] == "--patch-marks":
        print("a64.h: %s" % ("A64_MARK now has the AFTERGLOW_MARKS forms" if patch_marks(sys.argv[2]) else "already patched"))
    else:
        raise SystemExit("usage: rtgen.py --patch-tbi <gen dir> | --patch-marks <gen dir>")
