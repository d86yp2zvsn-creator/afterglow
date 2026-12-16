"""lifter/codegen.py AG_LIFT_MARK_KEEP and lifter/rtgen.py's mark forms on synthetic code, no game data: only the listed
functions keep marked stores, the header gets an _nm copy of every marked store helper, the lifted program still
computes the same, and scripts/marks_keep.py turns a writer dump and a link map into the list."""
import os
import re
import subprocess
import sys
import tempfile
import unittest

from tests import test_reglocals_diff as rd

import codegen  # noqa: E402  (rd put the lifter on sys.path)
import rtgen  # noqa: E402

HEADER = """#define A64_DIRTY_AT(a) (a)
A64_INLINE uint64_t recomp_load8(GuestContext *c, uint64_t a) { return 0; }
""" + "".join("A64_INLINE void %s(GuestContext *c, uint64_t a, uint64_t v) { (void)c; A64_MARK(a, 1); }\n" % n
              for n in ["recomp_store%d" % b for b in (8, 16, 32, 64)] + ["recomp_stp32", "recomp_stp64"]
              + ["a64_stlr%d" % b for b in (8, 16, 32, 64)]) + "#include \"a64_suyu.h\"\n"


class TestForms(unittest.TestCase):
    def test_header(self):
        new = rtgen.marks_forms(HEADER)
        self.assertIsNone(rtgen.marks_forms(new))   # (a second patch changes nothing)
        self.assertEqual(len(rtgen.marks_helpers(new)), 10)
        self.assertIn("A64_INLINE void recomp_stp64_nm_(GuestContext *c, uint64_t a, uint64_t v) { (void)c; (void)0; }\n"
                      "#define recomp_stp64_nm(c, a, v) (recomp_stp64_nm_(c, a, v), A64_MARK_NM(a, 1))\n", new)
        self.assertLess(new.index("#define A64_MARK_NM"), new.index("recomp_load8("))
        self.assertLess(new.index("a64_stlr64_nm("), new.index('#include "a64_suyu.h"'))
        self.assertEqual(new.count("not_tail_called"), 1)

    def test_every_substituted_name_has_a_helper(self):
        new = rtgen.marks_forms(HEADER)
        text = "void f_80001000(Ctx *__restrict A64_NOESC c) {\n" + "".join(
            "    %s(c,1,2);\n" % n for n in re.findall(r"^A64_INLINE void (\w+)\(.*A64_MARK\(", HEADER, re.M)) + "}"
        old, codegen._keep = codegen._keep, set()
        try:
            out = codegen.unmark(text)
        finally:
            codegen._keep = old
        used = set(re.findall(r"(\w+)\(c,1,2\)", out))
        self.assertEqual(used, rtgen.marks_helpers(new))

    def test_unmark(self):
        text = ("void f_80001000(Ctx *__restrict A64_NOESC c) {\n    recomp_store64_o(c,c->x[0],8,1);\n"
                "    recomp_store64_sp_o(c,c->x[31],8,1);\n    recomp_stp32(c,c->x[1],1,2);\n    a64_stlr8(c,c->x[2],3);\n"
                "    { uint64_t _a = c->x[4]; A64_MARK(_a, 8); }\n}")
        old = codegen._keep
        try:
            codegen._keep = {0x80001000}
            self.assertEqual(codegen.unmark(text), text)
            codegen._keep = {0x80002000}
            out = codegen.unmark(text)
            self.assertEqual(codegen.unmark("    no function head\n"), "    no function head\n")
        finally:
            codegen._keep = old
        for want in ("recomp_store64_o_nm(c,c->x[0]", "recomp_store64_sp_o(c,c->x[31]", "recomp_stp32_nm(c,",
                     "a64_stlr8_nm(c,", "A64_MARK_NM(_a, 8)", ") {\n    enum { a64_fn_ = 0x80001000U };\n"):
            self.assertIn(want, out)
        self.assertNotRegex(out, r"\bA64_MARK\(")

    def test_keep_list_file(self):
        with tempfile.TemporaryDirectory() as t:
            p = os.path.join(t, "k.txt")
            with open(p, "w") as f:
                f.write("# c\n80001000  # x\nf_80002000 0x80003000\n")
            self.assertEqual(codegen.mark_keep_list(p), {0x80001000, 0x80002000, 0x80003000})
            with open(p, "w") as f:
                f.write("leaf\n")
            with self.assertRaises(SystemExit):
                codegen.mark_keep_list(p)


@unittest.skipUnless(rd.clang(), "no clang")
class TestLift(unittest.TestCase):
    def test_kept_and_unmarked_functions_compute_the_same(self):
        lf = rd.lifts()
        labels = lf.info["off"]["labels"]
        d = os.path.join(lf.root, "markkeep")
        os.makedirs(d, exist_ok=True)
        keep = os.path.join(d, "keep.txt")
        with open(keep, "w") as f:
            f.write("%08x\nf_%08x\n" % (labels["leaf_mem"], labels["big_mix"]))
        info = rd.run_lift(d, {"AG_LIFT_MARK_KEEP": keep})
        with open(os.path.join(d, "gen", "code_000.c")) as f:
            code = f.read()
        self.assertRegex(rd.body(code, labels["leaf_mem"]), r"\brecomp_store\d+(_o)?\(")
        self.assertNotIn("_nm(", rd.body(code, labels["leaf_mem"]))
        self.assertNotIn("_nm(", rd.body(code, labels["big_mix"]))
        rest = code.replace(rd.body(code, labels["leaf_mem"]), "").replace(rd.body(code, labels["big_mix"]), "")
        self.assertNotRegex(rest, r"\b(recomp_(store|stp)\d+(_o)?|a64_stlr\d+|A64_MARK)\(")
        self.assertGreater(info["stats"].get("mark_nm_sites", 0), 10)
        self.assertEqual(info["stats"].get("mark_kept_functions"), 2)
        with open(os.path.join(d, "gen", "lift_knobs.txt")) as f:
            self.assertIn("marks kept in 2 listed functions", f.read())
        for mode in rd.BUILDS:
            exe = rd.build(d, info, mode, lf.cc)
            bad = rd.compare(rd.run(lf.exe["off", mode], 20, 1), rd.run(exe, 20, 1))
            self.assertEqual(bad, {}, mode)


class TestKeepScript(unittest.TestCase):
    def test_dump_to_list(self):
        with tempfile.TemporaryDirectory() as t:
            m, dump, old, out = (os.path.join(t, n) for n in ("x.map", "marks_writers.txt", "old.txt", "keep.txt"))
            with open(m, "w") as f:
                f.write(" Preferred load address is 0000000140000000\n\n"
                        " 0001:00000000       f_80001000                 0000000140001000 f   code_000.o\n"
                        " 0001:00000100       f_80002000_sj              0000000140001100 f   code_000.o\n"
                        " 0001:00000200       a64_cas                    0000000140001200 f   a64_rt.o\n")
            with open(dump, "w") as f:
                f.write("# header\n00001010 5000 7 3 11790\n00001100 61000 1 0 11791\n00001104 200 2 2 11791\n"
                        "00001210 10 9 9 11792\n")
            with open(old, "w") as f:
                f.write("80009000  # earlier\n")
            r = subprocess.run([sys.executable, os.path.join(rd.REPO, "scripts", "marks_keep.py"), "--map", m, "--add", old,
                                dump, "-o", out], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(out) as f:
                got = [line.split()[0] for line in f if not line.startswith("#")]
            # (rva 0x1100 is a return address at f_80002000_sj's first byte: its call is the end of f_80001000)
            self.assertEqual(got, ["80001000", "80002000", "80009000"])
            self.assertIn("a64_cas, 9 stores", r.stdout)
            self.assertIn("2 lifted functions", r.stdout)
            audit = os.path.join(t, "marks_audit.txt")
            with open(audit, "w") as f:
                f.write("# header\n80007000 900 4 1 11790\n00000001 950 1 1 11791\n")
            r = subprocess.run([sys.executable, os.path.join(rd.REPO, "scripts", "marks_keep.py"), "--add", out,
                                "--audit", audit, "-o", out], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(out) as f:
                got = [line.split()[0] for line in f if not line.startswith("#")]
            self.assertEqual(got, ["80001000", "80002000", "80007000", "80009000"])
            self.assertIn("1 functions off the list", r.stdout)
            self.assertIn("not known", r.stdout)

    def test_ran_sites_turn_the_list_round(self):
        with tempfile.TemporaryDirectory() as t:
            m, dump, ran, out = (os.path.join(t, n) for n in ("x.map", "marks_writers.txt", "marks_ran.txt", "keep.txt"))
            with open(m, "w") as f:
                f.write(" Preferred load address is 0000000140000000\n\n"
                        + "".join(" 0001:%08x       f_8000%d000                 00000001400%05x f   code_000.o\n"
                                  % (i * 256, i + 1, 0x1000 + i * 256) for i in range(4))
                        + " 0001:00000400       a64_cas                    0000000140001400 f   a64_rt.o\n")
            with open(dump, "w") as f:
                f.write("# header\n00001010 5000 7 3 11790\n")           # f_80001000 writes GPU pages
            with open(ran, "w") as f:
                f.write("# header\n00001010\n00001110\n00001114\n00001410\n")   # f_80001000, f_80002000, a helper
            # --ran without --audit must be refused so single-session clean lists aren't used unaudited
            r_no_audit = subprocess.run([sys.executable, os.path.join(rd.REPO, "scripts", "marks_keep.py"), "--map", m,
                                         "--ran", ran, dump, "-o", out], capture_output=True, text=True)
            self.assertNotEqual(r_no_audit.returncode, 0)
            audit = os.path.join(t, "audit.txt")
            with open(audit, "w") as f:
                f.write("# empty audit\n")
            r = subprocess.run([sys.executable, os.path.join(rd.REPO, "scripts", "marks_keep.py"), "--map", m, "--ran", ran,
                                "--audit", audit, dump, "-o", out], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(out) as f:
                got = [line.split()[0] for line in f if not line.startswith("#")]
            # (only f_80002000 ran a marked store without a GPU page: the one function off the list)
            self.assertEqual(got, ["80001000", "80003000", "80004000"])
            self.assertIn("1 of them never wrote", r.stdout)


if __name__ == "__main__":
    unittest.main()
