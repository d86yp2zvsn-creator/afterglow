"""AG_LIFT_DIRTYSUM (lift-time knob): lifter/rtgen.py's A64_MARK with the group summary and host/rx_backend.c
collect_in, built from the sources into tests/dirtysum_test.c with and without A64_DIRTY_SUM (random stores and
ranges against a reference). Also: without the knob rtgen.py writes the runtime as before.

    python3 -m unittest tests.test_dirtysum   (needs clang; on Windows inside scripts/win_env.cmd)
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import rtgen  # noqa: E402


def write_rt(d, on):
    old = os.environ.pop("AG_LIFT_DIRTYSUM", None)
    try:
        if on:
            os.environ["AG_LIFT_DIRTYSUM"] = "1"
        rtgen.write(d)
    finally:
        os.environ.pop("AG_LIFT_DIRTYSUM", None)
        if old is not None:
            os.environ["AG_LIFT_DIRTYSUM"] = old
    return {n: open(os.path.join(d, n), encoding="utf-8").read() for n in ("a64.h", "a64_rt.c")}


class TestDirtySum(unittest.TestCase):
    def test_rt(self):
        with tempfile.TemporaryDirectory() as d:
            off, on = write_rt(os.path.join(d, "off"), False), write_rt(os.path.join(d, "on"), True)
        self.assertNotIn("a64_dirty_sum", off["a64.h"] + off["a64_rt.c"])
        self.assertIn("#define A64_DIRTY_SUM 1", on["a64.h"])
        self.assertIn("uint8_t a64_dirty_sum[A64_DIRTY_PAGES >> 6];", on["a64_rt.c"])
        self.assertEqual(on["a64.h"].count("a64_dirty_sum[A64_DIRTY_AT((a) + (n) - 1) >> 6]"), 1)

    def test_collect(self):
        clang = shutil.which("clang")
        if not clang:
            self.skipTest("no clang")
        import toolchain
        src = open(os.path.join(REPO, "host", "rx_backend.c"), encoding="utf-8").read()
        collect = src[src.index("static void take_pages("):src.index("static int64_t host_collect(")]
        with tempfile.TemporaryDirectory() as d:
            hdr = write_rt(os.path.join(d, "rt"), True)["a64.h"]
            mark = hdr[hdr.index("#define A64_DIRTY_SUM 1"):]
            mark = mark[:mark.index("__ATOMIC_RELEASE))") + len("__ATOMIC_RELEASE))")]
            mark = "\n".join(x for x in mark.split("\n") if not x.startswith("extern uint8_t a64_dirty_sum"))
            mark = mark.replace("#define A64_DIRTY_SUM 1", "")   # (set by the build line below)
            open(os.path.join(d, "dirtysum_mark.h"), "w", newline="\n").write(mark + "\n")
            open(os.path.join(d, "dirtysum_collect.h"), "w", newline="\n").write(collect)
            for flags in (["-DA64_DIRTY_SUM"], []):
                exe = os.path.join(d, "dirtysum_test%d%s" % (len(flags), ".exe" if os.name == "nt" else ""))
                subprocess.run([clang] + toolchain.native_target() + ["-O2", "-w", "-I" + d] + flags + [
                    os.path.join(REPO, "tests", "dirtysum_test.c"), "-o", exe], check=True)
                r = subprocess.run([exe], capture_output=True, text=True)
                print(flags, r.stdout)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn("all ok", r.stdout)


if __name__ == "__main__":
    unittest.main()
