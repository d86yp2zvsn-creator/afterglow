"""lifter/vmove.py AG_LIFT_VMOVE, no game data: the knob is off by default and shown in lift_knobs.txt, every instruction it
changes computes the same registers, memory and write marks as the plain lift on random states (addresses across page
boundaries, tagged pointers, FZ, every FPSR gate), and two threads never see a torn or early 8-byte half.

    python -m unittest tests.test_vmove   (clang on PATH or in CC)
    python tests/test_vmove.py words <folder> <count> <seed>   (the generated C under the AG_LIFT_* knobs now set)
"""
import os
import platform
import random
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

RT = os.path.join(REPO, "tests", "vmove_rt.c")
SHARED = {"AG_LIFT_ADDRFOLD": "1", "AG_LIFT_FPX_SLOW": "1", "AG_LIFT_ORDERED_LOADS": "1", "AG_LIFT_DIRTYSUM": "1"}
BUILDS = {"O2": ["-O2", "-march=x86-64-v3", "-mfma"], "O1": ["-O1", "-mfma"]}   # (build.py's two forms of chunk flags)
FLAGS = ["-ffp-contract=off", "-mcx16", "-fno-strict-aliasing", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops",
         "-DA64_WRITE_TRACK", "-Wno-everything"]


def base_index(w):
    """(base register, index register) of a load or store word, 32 for none; None: leave the word out"""
    if w & 0x0A000000 != 0x08000000:
        return 32, 32
    rn, rm = w >> 5 & 31, 32
    if w & 0xBF200C00 == 0x3C200800 or (w & 0xBE800000 == 0x0C800000 and w >> 16 & 31 != 31):
        rm = w >> 16 & 31
    return None if rm == rn else (rn, rm)


def immediate(w):
    """the offset a load or store word adds to its base before the access (0: none, or after it)"""
    if w & 0x3F000000 == 0x3D000000:
        return (w >> 10 & 0xFFF) * 16
    if w & 0x3E000000 == 0x2C000000 and w >> 23 & 3 != 1:
        return ((w >> 15 & 0x7F) ^ 0x40) * 16 - 0x400
    return 0


def words(out, count, seed):
    """words.h (the C of count random encodings of every family, through the lifter's pipeline) and its headers"""
    import a64_lift
    import a64_rtgen
    import a64emit
    import insn
    import insn_check
    import rtgen
    import vmove
    insn_check.insn_test = types.SimpleNamespace(CODE=0x80001000)
    insn.install()
    emit0 = a64emit.translate
    pipe = insn_check.pipeline()
    rng = random.Random(seed)
    picked = [w for _, w in insn_check.vmove_words(count, rng)]
    ok = emit0([(0x80001000, w) for w in picked])[1]
    picked = [w for w, bad in zip(picked, ok) if not bad and base_index(w) is not None]
    texts, _ = a64emit.translate([(0x80001000, w) for w in picked])
    used = {("mul32", "fma32", 2, 3)}
    texts = [pipe(t, used) for t in texts]
    a64_rtgen.write(out)
    rtgen.write(out)
    with open(os.path.join(out, "a64_fpx.h"), "w", newline="\n") as f:
        f.write(a64_lift.fpx_header(used))
    with open(os.path.join(out, "words.h"), "w", newline="\n") as f:
        for i, t in enumerate(texts):
            f.write("static __attribute__((noinline)) void t%d(Ctx *__restrict c) { %s }\n" % (i, t.strip()))
        f.write("static const struct { uint32_t word; int base, index, imm; void (*fn)(Ctx *); } T[] = {\n")
        for i, w in enumerate(picked):
            f.write("{0x%08xu,%d,%d,%d,t%d},\n" % ((w,) + base_index(w) + (immediate(w), i)))
        f.write("};\n")
    import codegen
    print("%d words, %d changed; knobs: %s" % (len(picked), sum("a64_vm_" in t or "recomp_ldq" in t or "recomp_stq" in t
                                                              for t in texts), codegen.summary()))
    print("wide pieces: %d" % sum(len(vmove.LDQ.findall(t)) + len(vmove.STQ.findall(t)) for t in texts))


def generate(out, knobs, count=14, seed=3):
    os.makedirs(out, exist_ok=True)
    e = {k: v for k, v in os.environ.items() if not k.startswith(("AG_LIFT_", "A64_"))}
    e.update(knobs)
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "words", out, str(count), str(seed)],
                       capture_output=True, text=True, env=e)
    if r.returncode:
        raise AssertionError(r.stdout + r.stderr)
    return r.stdout


def clang():
    cc = os.environ.get("CC") or shutil.which("clang")
    if not cc:
        return None
    try:
        out = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.lower()
    except OSError:
        return None
    return cc if "clang" in out else None


def build(d, name, flags, first=()):
    exe = os.path.join(d, name + (".exe" if os.name == "nt" else ""))
    link = ["-fuse-ld=lld", "-rtlib=compiler-rt"] if os.name == "nt" else ["-lpthread", "-lm"]
    subprocess.run([clang()] + flags + FLAGS + ["-I" + x for x in first] + ["-I" + d, RT, os.path.join(d, "a64_suyu.c"), "-o", exe] + link, check=True)
    return exe


class TestText(unittest.TestCase):
    """the text rules and the decoder, without a compiler"""
    def setUp(self):
        import vmove
        self.vm = vmove

    def test_q_moves(self):
        q = self.vm.q_moves
        self.assertEqual(q("{ recomp_ldp64_o(c,c->x[24],336,&c->vreg[2][0],&c->vreg[2][1]); }"),
                         "{ recomp_ldq_o(c,c->x[24],336,c->vreg[2]); }")
        self.assertEqual(q("recomp_stp64_o_nm(c,_b,_o,c->vreg[4][0],c->vreg[4][1]); recomp_stp64(c,(_b+_o)+16,c->vreg[0][0],c->vreg[0][1]);"),
                         "recomp_stq_o_nm(c,_b,_o,c->vreg[4]); recomp_stq(c,(_b+_o)+16,c->vreg[0]);")
        self.assertEqual(q("recomp_stp64_sp_o(c,c->x[31],304,c->vreg[21][0],c->vreg[21][1]);"),
                         "recomp_stq_sp_o(c,c->x[31],304,c->vreg[21]);")
        for same in ("recomp_ldp64_o(c,_b,_o,&_p0,&_p1);", "recomp_stp64(c,_a,c->vreg[1][0],c->vreg[2][0]);",
                     "recomp_stp64(c,_a,c->x[1],c->x[2]);", "recomp_ldp64(c,_a,&c->x[1],&c->x[2]);"):
            self.assertEqual(q(same), same)

    def test_shuffle_lanes(self):
        e = self.vm.emit
        self.assertEqual(e(0x6E024020), "{ a64_vm_st(c->vreg[0],A64_VM_S64(c->vreg[1],c->vreg[2],1,2)); }")       # ext #8
        self.assertEqual(e(0x4E040420), "{ a64_vm_st(c->vreg[0],A64_VM_S32(c->vreg[1],c->vreg[1],0,0,0,0)); }")   # dup .4s
        self.assertEqual(e(0x6E180420), "{ a64_vm_stw(c->vreg[0],A64_VM_S64(c->vreg[0],c->vreg[1],0,2)); }")      # ins d[1]
        self.assertIsNone(e(0x8B020020))   # add x0, x1, x2

    def test_off_by_default(self):
        with tempfile.TemporaryDirectory() as d:
            out = generate(d, {}, 2)
            self.assertIn(", 0 changed", out)
            self.assertNotIn("vmove", out)
            with open(os.path.join(d, "a64.h")) as f:
                self.assertNotIn("a64_vm_", f.read())


@unittest.skipUnless(clang() and platform.machine().lower() in ("amd64", "x86_64"), "needs clang and an x86-64 host")
class TestSame(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        t = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        cls.addClassCleanup(t.cleanup)
        cls.d = {k: os.path.join(t.name, k) for k in ("off", "on")}
        cls.out = {"off": generate(cls.d["off"], SHARED), "on": generate(cls.d["on"], dict(SHARED, AG_LIFT_VMOVE="1"))}

    def test_knob_shown(self):
        self.assertIn(", vmove on", self.out["on"])
        self.assertNotIn("vmove on", self.out["off"])
        self.assertIn("wide pieces: 0", self.out["on"])   # (no vector register left moved as two halves)

    def test_same_state_memory_and_marks(self):
        for name, flags in BUILDS.items():
            got = [subprocess.run([build(self.d[k], name, flags), "48"], capture_output=True, text=True, check=True).stdout
                   for k in ("off", "on")]
            a, b = (g.split("\n") for g in got)
            self.assertGreater(len(a), 200)
            self.assertEqual([x for x, y in zip(a, b) if x != y], [], name)
            self.assertEqual(len(a), len(b))

    def test_catches_a_missing_mark(self):
        """the comparison sees a Q store that marks only its first page"""
        with open(os.path.join(self.d["on"], "a64.h")) as f:
            h = f.read()
        good = "recomp_stq_sp_o(c, b, o, v); A64_MARK(A64_AT_O(b, o), 16)"
        self.assertEqual(h.count(good), 1)
        bad = os.path.join(self.d["on"], "bad")
        os.makedirs(bad, exist_ok=True)
        with open(os.path.join(bad, "a64.h"), "w", newline="\n") as f:
            f.write(h.replace(good, good.replace("16)", "1)")))
        a, b = (subprocess.run([build(self.d["on"], "mark%d" % len(x), BUILDS["O2"], x), "48"], capture_output=True, text=True,
                               check=True).stdout.split("\n") for x in ((), (bad,)))
        self.assertGreater(sum(x != y for x, y in zip(a, b)), 10)

    def test_two_threads(self):
        """8-aligned Q stores and loads, also across a line and a page: each half whole, a later store never seen first"""
        r = subprocess.run([build(self.d["on"], "order", BUILDS["O2"] + ["-DORDER"]), "order"], capture_output=True, text=True)
        if os.environ.get("VMOVE_VERBOSE"):
            print(r.stdout)
        self.assertEqual(r.returncode, 0, r.stdout)

    def test_unmarked_forms(self):
        """with AG_LIFT_MARK_KEEP the header has an _nm copy of both marked Q stores"""
        with tempfile.TemporaryDirectory() as d:
            keep = os.path.join(d, "keep.txt")
            with open(keep, "w") as f:
                f.write("80001000\n")
            generate(d, dict(SHARED, AG_LIFT_VMOVE="1", AG_LIFT_MARK_KEEP=keep), 1)
            with open(os.path.join(d, "a64.h")) as f:
                h = f.read()
            for name in ("recomp_stq_nm", "recomp_stq_o_nm"):
                self.assertEqual(len(re.findall(r"^#define %s\(" % name, h, re.M)), 1)


if __name__ == "__main__":
    if sys.argv[1:2] == ["words"]:
        words(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
    else:
        unittest.main()
