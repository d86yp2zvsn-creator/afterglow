"""scripts/lift.py's discovery cache write and memory notes, no game data: save_cache leaves the old cache whole when the
write fails part way (the file is only renamed over it once complete), and AG_LIFT_MEMLOG=1 prints one memory line.

    python -m unittest tests.test_lift_cache
"""
import contextlib
import io
import os
import pickle
import sys
import tempfile
import types
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import lift  # noqa: E402


class Unpicklable:
    def __reduce__(self):
        raise RuntimeError("stopped while writing")


def fake(funcs):
    return types.SimpleNamespace(funcs=funcs, jt={1: {2}}, plt={3: "x"}, stats={"setjmp_owners": 0})


class TestCache(unittest.TestCase):
    def test_save_and_reload(self):
        with tempfile.TemporaryDirectory() as t:
            path = os.path.join(t, "discovered_funcs.pkl")
            lift.save_cache(path, fake({0x80000000: ({0x80000000: 1}, 4)}))
            with open(path, "rb") as f:
                d = pickle.load(f)
            self.assertEqual(d["funcs"], {0x80000000: ({0x80000000: 1}, 4)})
            self.assertEqual(sorted(d), ["funcs", "jt", "plt", "stats"])
            self.assertFalse(os.path.exists(path + ".tmp"))

    def test_failed_write_keeps_the_old_cache(self):
        with tempfile.TemporaryDirectory() as t:
            path = os.path.join(t, "discovered_funcs.pkl")
            lift.save_cache(path, fake({1: "old"}))
            with self.assertRaises(RuntimeError):
                lift.save_cache(path, fake({1: "new", 2: Unpicklable()}))
            with open(path, "rb") as f:
                self.assertEqual(pickle.load(f)["funcs"], {1: "old"})

    def test_mem_note(self):
        old = os.environ.pop("AG_LIFT_MEMLOG", None)
        try:
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                lift.mem_note("nothing")
            self.assertEqual(out.getvalue(), "")
            os.environ["AG_LIFT_MEMLOG"] = "1"
            with contextlib.redirect_stdout(out):
                lift.mem_note("a test")
            self.assertRegex(out.getvalue(), r"^memory after a test: (working set \d+\.\d\d GB \(peak \d+\.\d\d\), "
                                             r"commit \d+\.\d\d GB \(peak \d+\.\d\d\)|peak RSS \d+\.\d\d GB)\n$")
        finally:
            os.environ.pop("AG_LIFT_MEMLOG", None)
            if old is not None:
                os.environ["AG_LIFT_MEMLOG"] = old


if __name__ == "__main__":
    unittest.main()
