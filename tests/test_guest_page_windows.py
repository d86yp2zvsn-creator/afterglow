"""Desk tests for the guest page table's windows (gpu/vk/guest_page_windows.h): the 16 GB first window, the
RX_VK_GP_WINDOW_GB parsing and clamping, the layout's table size, and the pools the old 8 GB default left out. The
C++ file is a standalone main(): no renderer, no Vulkan, no GPU, no game.

    python -m unittest tests.test_guest_page_windows

A compiler on PATH (g++ or clang++, or $CXX) compiles it into a temp dir; skipped when there is none.
"""
import os
import shutil
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VK = os.path.join(REPO, "gpu", "vk")
SRC = os.path.join(VK, "tests", "test_guest_page_windows.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


class GuestPageWindows(unittest.TestCase):
    def test_windows(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "test_guest_page_windows.exe" if os.name == "nt" else "test_guest_page_windows")
            cmd = [cxx, "-std=c++20", "-O0", "-I", VK, SRC, "-o", exe]
            if os.path.basename(cxx).lower().startswith("g++"):
                cmd[1:1] = ["-static-libgcc", "-static-libstdc++"]   # (its DLLs need not be on PATH)
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, "compile failed:\n" + (r.stderr or r.stdout))
            env = dict(os.environ, PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))
            r = subprocess.run([exe], capture_output=True, text=True, timeout=30, env=env)
            self.assertEqual(r.returncode, 0, "test failed:\n" + (r.stdout or "") + (r.stderr or ""))
            self.assertIn("ok:", r.stdout)

    def test_default_is_16_gb(self):
        h = read(os.path.join(VK, "guest_page_windows.h"))
        self.assertIn("kBytes1Default = 16ull << 30", h)
        self.assertNotIn("kBytes1Default = 8ull << 30", h)

    def test_the_memory_side_still_reads_the_shared_layout(self):
        mem = read(os.path.join(VK, "vk_memory.cpp"))
        self.assertIn('#include "guest_page_windows.h"', mem)
        self.assertIn("agvk_gp::layout()", mem)

    def test_the_program_cache_stamp_covers_the_layout(self):
        # (a cache from the 8 GB default must not be read back once the shaders' window grew)
        shader = read(os.path.join(VK, "vk_shader.cpp"))
        self.assertIn('#include "guest_page_windows.h"', shader)
        self.assertIn("agvk_gp::layout()", shader)
        self.assertIn("gp.w[0].bytes", shader)


if __name__ == "__main__":
    unittest.main()
