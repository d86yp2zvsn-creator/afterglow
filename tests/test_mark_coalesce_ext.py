"""Synthetic unit tests for lifter/mark_coalesce.py extensions: offset-0 stores, multi-store lines, spans and safety splits.

    python -m unittest tests.test_mark_coalesce_ext
"""
import collections
import os
import sys
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import mark_coalesce  # noqa: E402


def fn(*lines):
    return (
        "void f_80001000(Ctx *__restrict A64_NOESC c) {\n"
        + "".join("    %s\n" % line for line in lines)
        + "}\n"
    )


class TestMarkCoalesceOffsetZero(unittest.TestCase):
    def test_offset_zero_and_offset_store_coalesce(self):
        src = fn(
            "{ recomp_store64(c,c->x[19],c->x[0]); }",
            "{ recomp_store64_o(c,c->x[19],8,c->x[1]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 1)
        self.assertEqual(out.count("A64_MARK("), 1)
        self.assertIn("recomp_store64_sp(c,c->x[19],c->x[0]);", out)
        self.assertIn("recomp_store64_sp_o(c,c->x[19],8,c->x[1]);", out)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 16);", out)
        self.assertNotIn("recomp_store64_o(", out)

    def test_offset_zero_in_the_middle_and_pair_types(self):
        src = fn(
            "{ recomp_store32_o(c,c->x[19],-4,c->x[0]); }",
            "{ recomp_stp64(c,c->x[19],c->x[1],c->x[2]); }",
            "{ recomp_stq_o(c,c->x[19],16,c->vreg[0]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 2)
        self.assertEqual(out.count("A64_MARK("), 1)
        self.assertIn("recomp_stp64_sp(c,c->x[19],c->x[1],c->x[2]);", out)
        # span [-4, 32) = 36
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], -4), 36);", out)

    def test_offset_zero_alone_is_unchanged(self):
        src = fn(
            "{ recomp_store64(c,c->x[19],c->x[0]); }",
            "return;",
        )
        stats = collections.Counter()
        self.assertEqual(mark_coalesce.coalesce(src, stats), src)
        self.assertEqual(stats["mark_coalesced_runs"], 0)

    def test_two_offset_zero_stores_same_base_share_a_mark(self):
        src = fn(
            "{ recomp_store32(c,c->x[19],c->x[0]); }",
            "{ recomp_store32(c,c->x[19],c->x[1]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 1)
        self.assertEqual(out.count("recomp_store32_sp("), 2)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 4);", out)

    def test_sp_base_offset_zero_and_c_sp_alias(self):
        src = fn(
            "{ recomp_store64(c,c->sp,c->x[0]); }",
            "{ recomp_store64_o(c,c->sp,8,c->x[1]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(out.count("A64_MARK("), 1)
        self.assertIn("recomp_store64_sp(c,c->sp,c->x[0]);", out)
        self.assertIn("recomp_store64_sp_o(c,c->sp,8,c->x[1]);", out)
        self.assertIn("A64_MARK(A64_AT_O(c->sp, 0), 16);", out)


class TestMarkCoalesceMultiStoreLines(unittest.TestCase):
    def test_two_stores_on_one_line_with_neighbor(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); recomp_store64_o(c,c->x[19],8,c->x[1]); }",
            "{ recomp_store64(c,c->x[19],c->x[2]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 2)
        self.assertEqual(out.count("A64_MARK("), 1)
        self.assertIn("recomp_store64_sp_o(c,c->x[19],0,c->x[0]); recomp_store64_sp_o(c,c->x[19],8,c->x[1]);", out)
        self.assertIn("recomp_store64_sp(c,c->x[19],c->x[2]);", out)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 16);", out)
        # Mark comes after both stores on the last line of the run.
        self.assertLess(out.index("recomp_store64_sp(c,c->x[19],c->x[2]);"), out.index("A64_MARK("))

    def test_pair_q_two_call_line(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[2],16,c->x[0]); }",
            "{ recomp_stp64_o(c,c->x[2],32,c->vreg[0][0],c->vreg[0][1]); recomp_stp64_o(c,c->x[2],48,c->vreg[1][0],c->vreg[1][1]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 2)
        self.assertEqual(out.count("A64_MARK("), 1)
        self.assertIn("A64_MARK(A64_AT_O(c->x[2], 16), 48);", out)
        self.assertEqual(out.count("recomp_stp64_sp_o("), 2)

    def test_multi_store_line_different_bases_is_not_coalesced(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); recomp_store64_o(c,c->x[20],0,c->x[1]); }",
            "{ recomp_store64_o(c,c->x[19],8,c->x[2]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 0)
        self.assertNotIn("A64_MARK(", out)
        self.assertIn("recomp_store64_o(c,c->x[19],8,", out)

    def test_multi_store_line_with_call_or_base_write_is_not_coalesced(self):
        for bad in (
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); hos_note(c); }",
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); c->x[19] += 16; }",
            "{ if (c->z) recomp_store64_o(c,c->x[19],0,c->x[0]); }",
            "{ recomp_store64_o(c,c->x[19],0,recomp_load64(c,c->x[20],0)); }",
        ):
            src = fn(
                "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
                bad,
                "{ recomp_store64_o(c,c->x[19],8,c->x[1]); }",
                "return;",
            )
            stats = collections.Counter()
            out = mark_coalesce.coalesce(src, stats)
            self.assertEqual(stats["mark_coalesced_runs"], 0, bad)
            self.assertEqual(out, src, bad)


class TestMarkCoalesceSpans(unittest.TestCase):
    def test_exact_4096_span_coalesces(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
            "{ recomp_store64_o(c,c->x[19],4088,c->x[1]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 4096);", out)

    def test_4097_span_splits(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
            "{ recomp_store64_o(c,c->x[19],4089,c->x[1]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 0)
        self.assertEqual(out, src)

    def test_over_4096_splits_into_two_runs_with_two_marks(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
            "{ recomp_store64_o(c,c->x[19],8,c->x[1]); }",
            "{ recomp_store64_o(c,c->x[19],4096,c->x[2]); }",
            "{ recomp_store64_o(c,c->x[19],4104,c->x[3]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 2)
        self.assertEqual(stats["mark_coalesced_eliminated"], 2)
        self.assertEqual(out.count("A64_MARK("), 2)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 16);", out)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 4096), 16);", out)
        self.assertLess(out.index("A64_MARK(A64_AT_O(c->x[19], 0), 16);"),
                        out.index("recomp_store64_sp_o(c,c->x[19],4096,"))

    def test_single_line_pair_over_4096_is_left_marked_inline(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
            "{ recomp_store64_o(c,c->x[19],8,c->x[1]); recomp_store64_o(c,c->x[19],5000,c->x[2]); }",
            "return;",
        )
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        self.assertEqual(stats["mark_coalesced_runs"], 0)
        self.assertEqual(out, src)


class TestMarkCoalesceSafetySplits(unittest.TestCase):
    def assertSplit(self, src):
        stats = collections.Counter()
        out = mark_coalesce.coalesce(src, stats)
        return stats, out

    def test_base_write_next_line_splits(self):
        for write in ("{ c->x[19] = c->x[20]; }", "{ c->x[19] += 16; }", "{ c->x[19]++; }"):
            src = fn(
                "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
                "{ recomp_store64_o(c,c->x[19],8,c->x[1]); }",
                write,
                "{ recomp_store64_o(c,c->x[19],16,c->x[2]); }",
                "{ recomp_store64_o(c,c->x[19],24,c->x[3]); }",
                "return;",
            )
            stats, out = self.assertSplit(src)
            self.assertEqual(stats["mark_coalesced_runs"], 2)
            mark0 = out.index("A64_MARK(A64_AT_O(c->x[19], 0), 16);")
            w = out.index(write)
            self.assertLess(mark0, w)
            self.assertIn("A64_MARK(A64_AT_O(c->x[19], 16), 16);", out)

    def test_base_write_same_line_splits_and_line_is_left_alone(self):
        cases = (
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); c->x[19] += 16; }",
            "{ c->x[0] -= 16; recomp_store64(c,c->x[0],c->x[1]); }",
            "{ recomp_store64(c,c->sp,c->x[0]); c->sp -= 16; }",
            "{ c->sp -= 16; recomp_store64(c,c->sp,c->x[0]); }",
        )
        for bad in cases:
            base = "c->sp" if "c->sp" in bad else "c->x[0]" if "c->x[0]" in bad else "c->x[19]"
            src = fn(
                "{ recomp_store64_o(c,%s,0,c->x[0]); }" % base,
                "{ recomp_store64_o(c,%s,8,c->x[1]); }" % base,
                bad,
                "{ recomp_store64_o(c,%s,16,c->x[2]); }" % base,
                "{ recomp_store64_o(c,%s,24,c->x[3]); }" % base,
                "return;",
            )
            stats, out = self.assertSplit(src)
            self.assertEqual(stats["mark_coalesced_runs"], 2, bad)
            self.assertEqual(out.count("A64_MARK("), 2, bad)
            # The mutating line itself keeps its inline store (or its own text) and straddles no mark.
            self.assertIn(bad, out)
            first_mark = out.index("A64_MARK(")
            bad_at = out.index(bad)
            second_mark = out.index("A64_MARK(", first_mark + 1)
            self.assertLess(first_mark, bad_at)
            self.assertLess(bad_at, second_mark)

    def test_sp_write_next_line_splits(self):
        src = fn(
            "{ recomp_store32_o(c,c->x[31],0,c->x[0]); }",
            "{ recomp_store32_o(c,c->x[31],4,c->x[1]); }",
            "{ c->sp -= 32; }",
            "{ recomp_store32_o(c,c->x[31],8,c->x[2]); }",
            "{ recomp_store32_o(c,c->x[31],12,c->x[3]); }",
            "return;",
        )
        stats, out = self.assertSplit(src)
        self.assertEqual(stats["mark_coalesced_runs"], 2)
        self.assertEqual(out.count("A64_MARK("), 2)

    def test_calls_labels_branches_and_barriers_split(self):
        barriers = (
            "f_80002000(c);",
            "imp_foo(c);",
            "A64_ICALL(c, c->x[0]);",
            "A64_IJUMP(c, c->x[0]);",
            "L_80001008:;",
            "if (c->z) { goto L_80001008; }",
            "goto L_80001008;",
            "return;",
            "recomp_barrier();",
            "recomp_clrex(c);",
            "{ uint32_t _s = recomp_stxp(c, c->x[20], 8, c->x[2], c->x[3]); c->x[8] = _s; }",
            "recomp_stlr64(c, c->x[20], c->x[0]);",
            "{ uint64_t _v = recomp_load64(c,c->x[20],0); c->x[9] = _v; }",
            "{ memcpy(c->vreg[0], c->x[20], 16); }",
        )
        for barrier in barriers:
            src = fn(
                "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
                "{ recomp_store64_o(c,c->x[19],8,c->x[1]); }",
                barrier,
                "{ recomp_store64_o(c,c->x[19],16,c->x[2]); }",
                "{ recomp_store64_o(c,c->x[19],24,c->x[3]); }",
                "return;",
            )
            stats, out = self.assertSplit(src)
            self.assertEqual(stats["mark_coalesced_runs"], 2, barrier)
            self.assertEqual(stats["mark_coalesced_eliminated"], 2, barrier)
            self.assertEqual(out.count("A64_MARK("), 2, barrier)
            self.assertIn(barrier, out)
            first = out.index("A64_MARK(")
            at = out.index(barrier)
            second = out.index("A64_MARK(", first + 1)
            self.assertLess(first, at, barrier)
            self.assertLess(at, second, barrier)

    def test_different_bases_do_not_share_a_span_or_mark(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[19],0,c->x[0]); }",
            "{ recomp_store64_o(c,c->x[20],0,c->x[1]); }",
            "{ recomp_store64_o(c,c->x[19],8,c->x[2]); }",
            "return;",
        )
        stats, out = self.assertSplit(src)
        self.assertEqual(stats["mark_coalesced_runs"], 1)
        self.assertEqual(stats["mark_coalesced_eliminated"], 1)
        self.assertEqual(out.count("A64_MARK("), 1)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 16);", out)
        self.assertIn("recomp_store64_o(c,c->x[20],0,", out)

    def test_mixed_sp_and_gpr_bases_stay_separate(self):
        src = fn(
            "{ recomp_store64_o(c,c->x[31],0,c->x[0]); }",
            "{ recomp_store64_o(c,c->x[19],0,c->x[1]); }",
            "{ recomp_store64_o(c,c->x[31],8,c->x[2]); }",
            "{ recomp_store64_o(c,c->x[19],8,c->x[3]); }",
            "return;",
        )
        stats, out = self.assertSplit(src)
        self.assertEqual(stats["mark_coalesced_runs"], 2)
        self.assertIn("A64_MARK(A64_AT_O(c->x[31], 0), 16);", out)
        self.assertIn("A64_MARK(A64_AT_O(c->x[19], 0), 16);", out)

    def test_already_unmarked_sp_stores_get_no_mark(self):
        src = fn(
            "{ recomp_store64_sp_o(c,c->x[31],0,c->x[0]); }",
            "{ recomp_store64_sp_o(c,c->x[31],8,c->x[1]); }",
            "{ recomp_store32_sp(c,c->x[31],c->x[2]); }",
            "return;",
        )
        stats, out = self.assertSplit(src)
        self.assertEqual(stats["mark_coalesced_runs"], 0)
        self.assertEqual(out, src)
        self.assertNotIn("A64_MARK(", out)


if __name__ == "__main__":
    unittest.main()
