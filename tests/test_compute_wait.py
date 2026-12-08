"""Desk tests for RX_VK_COMPUTE_WAIT: the knob's reading (gpu/vk/compute_wait.h) and its wiring in vk_draw.cpp's
compute dispatch.

    python -m unittest tests.test_compute_wait

The C++ file is a standalone main(): no renderer, no Vulkan, no GPU, no game. A compiler on PATH (g++ or clang++, or
$CXX) compiles it into a temp dir; skipped when there is none. The source checks need no compiler.
"""
import os
import re
import shutil
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VK = os.path.join(REPO, "gpu", "vk")
SRC = os.path.join(VK, "tests", "compute_wait_test.cpp")
HEADER = os.path.join(VK, "compute_wait.h")
DRAW = os.path.join(VK, "vk_draw.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


class ComputeWaitPolicy(unittest.TestCase):
    def test_policy(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "compute_wait_test.exe" if os.name == "nt" else "compute_wait_test")
            cmd = [cxx, "-std=c++20", "-O0", "-I", VK, SRC, "-o", exe]
            if os.path.basename(cxx).lower().startswith("g++"):
                cmd[1:1] = ["-static-libgcc", "-static-libstdc++"]   # (its DLLs need not be on PATH)
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, "compile failed:\n" + (r.stderr or r.stdout))
            env = dict(os.environ, PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))
            r = subprocess.run([exe], capture_output=True, text=True, timeout=30, env=env)
            self.assertEqual(r.returncode, 0, "test failed:\n" + (r.stdout or "") + (r.stderr or ""))
            self.assertIn("ok:", r.stdout)

    def test_header_is_pure(self):
        # (the reading is a header only: no Vulkan, no renderer, no getenv in it)
        h = read(HEADER)
        self.assertIn("namespace agvk::computewait", h)
        self.assertNotIn("getenv", h)
        self.assertNotIn("#include <", h.replace("#include <cstdlib>", ""))


class ComputeWaitWiring(unittest.TestCase):
    """RX_VK_COMPUTE_WAIT in vk_draw.cpp's dispatch(): off by default (a pipeline still compiling is left out as
    before), on: every dispatch of that program waits for the build, which stays on a worker. The knob is scoped to
    compute: the graphics always-wait (RX_VK_PIPE_SKIP=0, the boot deadlock) is not touched."""

    def setUp(self):
        self.src = read(DRAW)
        self.marker = self.src.find("static const bool compute_wait")
        self.assertNotEqual(self.marker, -1, "the compute pipeline's block is gone")
        self.block = self.src[self.marker:self.src.find("ParLock plk(", self.marker)]

    def test_the_header_is_included(self):
        self.assertIn('#include "compute_wait.h"', self.src)

    def test_the_knob_is_read_once_and_defaults_off(self):
        self.assertEqual(len(re.findall(r'getenv\("RX_VK_COMPUTE_WAIT"\)', self.src)), 1)
        self.assertIn('computewait::on(getenv("RX_VK_COMPUTE_WAIT"))', self.block)
        # (the old reading turned the knob on for "=0" too, and skipped the worker build)
        self.assertNotIn('getenv("RX_VK_COMPUTE_WAIT") != nullptr', self.src)

    def test_the_build_stays_on_a_worker(self):
        self.assertIn("jobs_push(std::move(build), true)", self.block)
        # (the knob no longer skips the worker build: the old "!compute_wait &&" condition compiled on the calling
        # thread, with the recording lock held, which the 15-23 s AMD compiler froze)
        self.assertIn("if (!p.compute_pipeline && !taau_key(p.key)", self.block)
        self.assertNotIn("!compute_wait &&", self.block)

    def test_every_dispatch_waits_not_only_the_one_that_started_the_build(self):
        wait = self.block.find("if (compute_wait) {")
        self.assertNotEqual(wait, -1, "the knob's branch is gone")
        branch = self.block[wait:self.block.find("} else {", wait)]
        self.assertIn("jobs_wait_any(never)", branch)
        self.assertIn("p.compute_state.load(std::memory_order_acquire) != 2", branch)
        self.assertNotIn("fresh", branch, "only the dispatch that started the build would wait")

    def test_the_wait_ends_however_the_build_ended(self):
        catch = self.block.find("catch (const std::exception& e)")
        store = self.block.find("q.compute_state.store(2, std::memory_order_release);")
        self.assertNotEqual(catch, -1, "the build has no failure path for its state")
        self.assertNotEqual(store, -1)
        self.assertGreater(store, catch, "a build that threw would leave a waiter waiting")

    def test_off_still_leaves_the_dispatch_out(self):
        # (the else of the knob: the old bounded wait, then the left-out line and the skip)
        at = self.block.find("} else {")
        self.assertNotEqual(at, -1)
        after = self.block[at:]
        self.assertLess(after.find("fresh &&"), after.find("left out: its compute pipeline is still compiling"))
        self.assertIn("st_pending_skips++;", after)
        self.assertIn("return;", after)

    def test_one_line_names_the_knob_and_the_first_wait(self):
        self.assertEqual(len(re.findall(r"RX_VK_COMPUTE_WAIT: dispatches wait", self.src)), 1)
        self.assertIn("told++ == 0", self.block)
        self.assertIn("PROF_WAITPIPE", self.block)
        self.assertIn("st_wait_ms +=", self.block)

    def test_the_graphics_always_wait_is_not_what_this_touches(self):
        # (RX_VK_PIPE_SKIP=0's draw path, whose boot deadlock is why compute needs its own knob)
        self.assertIn('static const bool always_wait = getenv("RX_VK_PIPE_SKIP") && atoi(getenv("RX_VK_PIPE_SKIP")) == 0;', self.src)


if __name__ == "__main__":
    unittest.main()
