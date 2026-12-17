"""Desk test for RX_LIVE_KNOBS (gpu/vk/vk_live.cpp); skipped when there is no C++ compiler on PATH.

    python -m unittest tests.test_live_knobs
"""
import os
import subprocess
import tempfile
import unittest

from tests.test_readback_ring import VK, compiler


class LiveKnobs(unittest.TestCase):
    def test_live_knobs(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "live_knobs_test.exe")
            src = os.path.join(VK, "tests", "live_knobs_test.cpp")
            r = subprocess.run([cxx, "-std=c++20", src, "-o", exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, "compile failed:\n" + r.stderr)
            env = {k: v for k, v in os.environ.items() if not k.startswith("RX_")}
            env.update(RX_LIVE_KNOBS=os.path.join(d, "knobs.txt"), RX_VK_SSBO_WIDE="4", RX_VK_INVALIDATE_WAIT="0")
            r = subprocess.run([exe], capture_output=True, text=True, timeout=30, env=env)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
