"""Desk tests for the windowed present rule (gpu/vk/vk_present_rules.h): a windowed surface is not given IMMEDIATE,
because the game paces itself at 240 Hz and the HUD, in the same image, flickered on a 60 Hz composited window. The
C++ file is a standalone main(): no renderer, no Vulkan, no GPU, no game.

    python -m unittest tests.test_present_rules

A compiler on PATH (g++ or clang++, or $CXX) compiles it into a temp dir; skipped when there is none.
The source checks need no compiler: they hold vk_main.cpp's swapchain to the decision.
"""
import os
import shutil
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VK = os.path.join(REPO, "gpu", "vk")
SRC = os.path.join(VK, "tests", "test_present_rules.cpp")
MAIN = os.path.join(VK, "vk_main.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


class PresentRules(unittest.TestCase):
    def test_truth_table(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "test_present_rules.exe" if os.name == "nt" else "test_present_rules")
            cmd = [cxx, "-std=c++20", "-O0", "-I", VK, SRC, "-o", exe]
            if os.path.basename(cxx).lower().startswith("g++"):
                cmd[1:1] = ["-static-libgcc", "-static-libstdc++"]   # (its DLLs need not be on PATH)
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, "compile failed:\n" + (r.stderr or r.stdout))
            env = dict(os.environ, PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))
            r = subprocess.run([exe], capture_output=True, text=True, timeout=30, env=env)
            self.assertEqual(r.returncode, 0, "test failed:\n" + (r.stdout or "") + (r.stderr or ""))
            self.assertIn("ok:", r.stdout)


class SwapchainWiring(unittest.TestCase):
    def setUp(self):
        self.src = read(MAIN)

    def test_the_decision_header_is_used(self):
        self.assertIn('#include "vk_present_rules.h"', self.src)
        self.assertIn("agvk_present::select(", self.src)
        self.assertIn("agvk_present::kMailbox", self.src)
        self.assertIn("agvk_present::kImmediate", self.src)

    def test_the_window_is_told_from_exclusive_fullscreen(self):
        # (fullscreen_tick's test: no caption is fullscreen, and the menu row says which one)
        self.assertIn("GetWindowLongA(w, GWL_STYLE) & WS_CAPTION", self.src)
        self.assertIn("opts.window_mode == 2", self.src)

    def test_the_knob_can_keep_the_request(self):
        self.assertIn('getenv("RX_VK_PRESENT_WINDOWED_SYNC")', self.src)

    def test_the_log_says_the_mode_and_why(self):
        at = self.src.find('logf("vk: swapchain')
        log = self.src[at:self.src.find(");", at)]
        self.assertIn("exclusive fullscreen", log)
        self.assertIn("RX_VK_PRESENT_WINDOWED_SYNC=0", log)


if __name__ == "__main__":
    unittest.main()
