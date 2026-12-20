"""Desk tests for RX_VK_GAME_BARRIER_IN_PASS (gpu/vk/pass_barrier_policy.h and its wiring in vk_draw.cpp)."""
import os
import shutil
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VK = os.path.join(REPO, "gpu", "vk")
SRC = os.path.join(VK, "tests", "pass_barrier_policy_test.cpp")
DRAW = os.path.join(VK, "vk_draw.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


class PassBarrierPolicyDesk(unittest.TestCase):
    def test_policy(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "pass_barrier_policy_test.exe" if os.name == "nt" else "pass_barrier_policy_test")
            cmd = [cxx, "-std=c++20", "-O0", "-I", VK, SRC, "-o", exe]
            if os.path.basename(cxx).lower().startswith("g++"):
                cmd[1:1] = ["-static-libgcc", "-static-libstdc++"]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, "compile failed:\n" + (r.stderr or r.stdout))
            env = dict(os.environ, PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))
            r = subprocess.run([exe], capture_output=True, text=True, timeout=30, env=env)
            self.assertEqual(r.returncode, 0, "test failed:\n" + (r.stdout or "") + (r.stderr or ""))
            self.assertIn("ok:", r.stdout)

    def test_wiring_in_vk_draw(self):
        with open(DRAW, encoding="utf-8") as f:
            src = f.read()
        self.assertIn('#include "pass_barrier_policy.h"', src)
        self.assertIn("pbar::can_hold_game_barrier(", src)
        self.assertIn("pbar::depth_stencil_write_bit(", src)
        self.assertIn("pbar::storage_draw_flushes_held(", src)
        self.assertIn("pbar::sample_conflicts(", src)


if __name__ == "__main__":
    unittest.main()
