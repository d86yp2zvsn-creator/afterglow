"""Unit and compiled-C tests for lifter/mark_coalesce.py (AG_LIFT_MARKCOALESCE=1).

    python -m unittest tests.test_mark_coalesce
"""
import collections
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import mark_coalesce  # noqa: E402
import rtgen  # noqa: E402


def _find_clang():
    cc = os.environ.get("CC") or shutil.which("clang")
    if not cc:
        return None
    try:
        out = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.lower()
    except OSError:
        return None
    return cc if "clang" in out else None


class TestMarkCoalescePython(unittest.TestCase):
    def test_off_by_default(self):
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("AG_LIFT_MARKCOALESCE", None)
            self.assertFalse(mark_coalesce.on())
        with mock.patch.dict(os.environ, {"AG_LIFT_MARKCOALESCE": "1"}):
            self.assertTrue(mark_coalesce.on())

    def test_coalesces_struct_writes_into_one_mark(self):
        fn = (
            "void f_80001000(Ctx *__restrict A64_NOESC c) {\n"
            "    { recomp_store64_o(c,c->x[19],0,c->x[0]); }\n"
            "    { recomp_store64_o(c,c->x[19],8,c->x[1]); }\n"
            "    { recomp_stq_o(c,c->x[19],16,c->vreg[0]); }\n"
            "    { recomp_store32_o(c,c->x[19],-8,c->x[2]); }\n"
            "    return;\n"
            "}\n"
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(fn, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 3)
        self.assertNotIn("recomp_store64_o(", out)
        self.assertNotIn("recomp_stq_o(", out)
        self.assertNotIn("recomp_store32_o(", out)
        self.assertEqual(out.count("recomp_store64_sp_o("), 2)
        self.assertEqual(out.count("recomp_stq_sp_o("), 1)
        self.assertEqual(out.count("recomp_store32_sp_o("), 1)
        # Span is [-8, 32) -> length 40
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], -8), 40);", out)

    def test_flushes_on_call_label_base_overwrite_and_4k_span(self):
        fn = (
            "void f_80001010(Ctx *__restrict A64_NOESC c) {\n"
            "    { recomp_store64_o(c,c->x[19],0,c->x[0]); }\n"
            "    { recomp_store64_o(c,c->x[19],16,c->x[1]); }\n"
            "    f_80002000(c);\n"
            "    { recomp_store64_o(c,c->x[19],0,c->x[2]); }\n"
            "    { c->x[19]=c->x[20]; }\n"
            "    { recomp_store64_o(c,c->x[19],8,c->x[3]); }\n"
            "    { recomp_store64_o(c,c->x[21],0,c->x[0]); }\n"
            "    { recomp_store64_o(c,c->x[21],4096,c->x[1]); }\n"
            "    return;\n"
            "}\n"
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(fn, stats)
        # Only the first pair (before f_80002000) coalesces; single stores after call/overwrite and >4096 span stay separate
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 1)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 24);", out)
        # Mark must appear BEFORE f_80002000(c);
        self.assertLess(out.index("A64_MARK("), out.index("f_80002000(c);"))
        # x21 span [0, 4104) > 4096 must NOT coalesce
        self.assertEqual(out.count("recomp_store64_o(c,c->x[21],"), 2)

    def test_interleaved_bases_coalesce_independently(self):
        fn = (
            "void f_80001020(Ctx *__restrict A64_NOESC c) {\n"
            "    { recomp_store64_o(c,c->x[19],0,c->x[0]); }\n"
            "    { recomp_store64_o(c,c->x[20],0,c->x[1]); }\n"
            "    { recomp_store64_o(c,c->x[19],8,c->x[2]); }\n"
            "    { recomp_store64_o(c,c->x[20],16,c->x[3]); }\n"
            "    return;\n"
            "}\n"
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(fn, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 2)
        self.assertEqual(stats["mark_coalesced_eliminated"], 2)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 16);", out)
        self.assertIn("A64_MARK(A64_AT_O(c->x[20], 0), 24);", out)

    def test_flushes_at_exclusive_pair_and_clrex_barriers(self):
        for barrier in (
            "    { uint32_t _st = recomp_stxp(c, c->x[20], 8, c->x[2], c->x[3]); c->x[8] = _st; }",
            "    { uint64_t _lo,_hi; recomp_ldxp(c, c->x[20], 8, &_lo, &_hi); c->x[2] = _lo; c->x[3] = _hi; }",
            "    recomp_clrex(c);",
        ):
            fn = (
                "void f_80001030(Ctx *__restrict A64_NOESC c) {\n"
                "    { recomp_store64_o(c,c->x[19],0,c->x[0]); }\n"
                "%s\n"
                "    { recomp_store64_o(c,c->x[19],8,c->x[1]); }\n"
                "    return;\n"
                "}\n" % barrier
            )
            stats = collections.Counter()
            out = mark_coalesce.coalesce(fn, stats)
            self.assertEqual(stats["mark_coalesced_runs"], 0, barrier)
            self.assertEqual(out, fn, barrier)

        # Two stores before recomp_stxp must flush BEFORE the release, never after
        fn2 = (
            "void f_80001040(Ctx *__restrict A64_NOESC c) {\n"
            "    { recomp_store64_o(c,c->x[19],0,c->x[0]); }\n"
            "    { recomp_store64_o(c,c->x[19],8,c->x[1]); }\n"
            "    { uint32_t _st = recomp_stxp(c, c->x[20], 8, c->x[2], c->x[3]); c->x[8] = _st; }\n"
            "    { recomp_store64_o(c,c->x[19],16,c->x[4]); }\n"
            "    return;\n"
            "}\n"
        )
        stats2 = collections.Counter()
        out2 = mark_coalesce.coalesce(fn2, stats2)
        self.assertEqual(stats2["mark_coalesced_runs"], 1)
        self.assertLess(out2.index("A64_MARK(A64_AT_O(c->x[19], 0), 16);"), out2.index("recomp_stxp("))
        self.assertIn("recomp_store64_o(c,c->x[19],16,", out2)


_COLLECT_VERIFY_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define A64_DIRTY_PAGES (1u << 16)
static uint8_t a64_dirty[A64_DIRTY_PAGES];
static uint8_t a64_dirty_sum[A64_DIRTY_PAGES >> 6];
#define A64_DIRTY_SUM 1
#include "dirtysum_mark.h"

static void collect_pages(uint64_t start_page, uint64_t end_page, uint8_t *out) {
    /* Mirrors host/rx_backend.c collect_in summary scan (checks group summary + page before marked group) */
    uint64_t g0 = start_page >> 6, g1 = (end_page - 1) >> 6;
    for (uint64_t g = g0; g <= g1; g++) {
        if (!a64_dirty_sum[g]) continue;
        uint64_t p0 = g << 6, p1 = p0 + 64;
        if (p0 > 0 && p0 - 1 >= start_page) {
            if (a64_dirty[p0 - 1]) out[p0 - 1] = 1;
        }
        if (p0 < start_page) p0 = start_page;
        if (p1 > end_page) p1 = end_page;
        for (uint64_t p = p0; p < p1; p++) {
            if (a64_dirty[p]) out[p] = 1;
        }
    }
}

int main(void) {
    /* Verify that for any base alignment and any set of stores within a <=4096-byte span,
     * a single coalesced A64_MARK(base + lo, hi - lo) marks EVERY page touched by the individual stores
     * and is found by collect_in's a64_dirty_sum scan across both 4KB and 256KB (64-page) boundaries. */
    static uint8_t ref[A64_DIRTY_PAGES], got[A64_DIRTY_PAGES];
    const uint64_t bases[] = {
        0x100000ULL,             /* aligned 256KB */
        0x13f000ULL,             /* last page of 64-page group */
        0x13fff8ULL,             /* straddling 256KB boundary */
        0x100ff0ULL,             /* straddling 4KB boundary */
        0x13e008ULL,             /* 2 pages before 256KB boundary */
    };
    const int spans[][4] = {
        {0, 8, 16, 24},
        {-16, 0, 100, 4072},
        {0, 2048, 4080, 4088},   /* exact 4096-byte span [0, 4096) */
        {-4080, -2048, 0, 8},    /* negative offsets, span 4096 */
    };
    for (size_t bi = 0; bi < sizeof(bases) / sizeof(bases[0]); bi++) {
        for (size_t si = 0; si < sizeof(spans) / sizeof(spans[0]); si++) {
            uint64_t b = bases[bi];
            int lo = spans[si][0], hi = spans[si][3] + 8;
            /* Reference: mark each 8-byte store individually */
            memset(a64_dirty, 0, sizeof(a64_dirty));
            memset(a64_dirty_sum, 0, sizeof(a64_dirty_sum));
            memset(ref, 0, sizeof(ref));
            for (int k = 0; k < 4; k++) A64_MARK(b + (uint64_t)(int64_t)spans[si][k], 8);
            collect_pages(0, A64_DIRTY_PAGES, ref);

            /* Coalesced: single A64_MARK covering [lo, hi) */
            memset(a64_dirty, 0, sizeof(a64_dirty));
            memset(a64_dirty_sum, 0, sizeof(a64_dirty_sum));
            memset(got, 0, sizeof(got));
            A64_MARK(b + (uint64_t)(int64_t)lo, (uint64_t)(hi - lo));
            collect_pages(0, A64_DIRTY_PAGES, got);

            for (uint64_t p = 0; p < A64_DIRTY_PAGES; p++) {
                if (ref[p] && !got[p]) {
                    printf("MISSED page %llu for base %#llx span [%d, %d)\n",
                           (unsigned long long)p, (unsigned long long)b, lo, hi);
                    return 1;
                }
            }
        }
    }
    printf("all ok\n");
    return 0;
}
"""


class TestMarkCoalesceCompiled(unittest.TestCase):
    def test_dirty_and_dirtysum_equivalence_across_boundaries(self):
        clang = _find_clang()
        if not clang:
            self.skipTest("no clang available")
        import toolchain
        with tempfile.TemporaryDirectory() as d:
            old = os.environ.get("AG_LIFT_DIRTYSUM")
            os.environ["AG_LIFT_DIRTYSUM"] = "1"
            try:
                rtgen.write(d)
            finally:
                if old is None:
                    os.environ.pop("AG_LIFT_DIRTYSUM", None)
                else:
                    os.environ["AG_LIFT_DIRTYSUM"] = old
            hdr = open(os.path.join(d, "a64.h"), encoding="utf-8").read()
            mark = hdr[hdr.index("#define A64_DIRTY_AT(a)"):]
            mark = mark[:mark.index("__ATOMIC_RELEASE))") + len("__ATOMIC_RELEASE))")]
            with open(os.path.join(d, "dirtysum_mark.h"), "w", encoding="utf-8", newline="\n") as fh:
                fh.write(mark + "\n")
            cpath = os.path.join(d, "verify.c")
            with open(cpath, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(_COLLECT_VERIFY_C)
            exe = os.path.join(d, "verify" + (".exe" if os.name == "nt" else ""))
            cmd = [clang] + toolchain.native_target() + ["-O2", "-w", "-I" + d, cpath, "-o", exe]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            run = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
