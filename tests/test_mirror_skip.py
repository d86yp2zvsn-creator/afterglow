"""Desk tests for RX_VK_MIRROR_SKIP_MB: the decision (gpu/vk/mirror_skip.h) and its wiring in vk_memory.cpp.

    python -m unittest tests.test_mirror_skip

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
SRC = os.path.join(VK, "tests", "mirror_skip_test.cpp")
HEADER = os.path.join(VK, "mirror_skip.h")
MEMORY = os.path.join(VK, "vk_memory.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


class MirrorSkipPolicy(unittest.TestCase):
    def test_policy(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "mirror_skip_test.exe" if os.name == "nt" else "mirror_skip_test")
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
        # (the decision is a header only: no Vulkan, no renderer, no getenv in it)
        h = read(HEADER)
        self.assertIn("namespace agvk::mirrorskip", h)
        self.assertNotIn("getenv", h)
        self.assertNotIn("#include <", h.replace("#include <cstdint>", ""))


class MirrorSkipWiring(unittest.TestCase):
    """RX_VK_MIRROR_SKIP_MB in vk_memory.cpp: read once, off when unset, and applied in mirror_make only, where a pool
    becomes a mirror. A skipped pool is refused for good (like one over 1 GB), so every binding of it is guest memory
    and no write-back of the mirror can overwrite the CPU's newer bytes."""

    def setUp(self):
        self.src = read(MEMORY)

    def test_the_header_is_included(self):
        self.assertIn('#include "mirror_skip.h"', self.src)

    def test_the_knob_is_read_once_and_defaults_off(self):
        self.assertEqual(len(re.findall(r'getenv\("RX_VK_MIRROR_SKIP_MB"\)', self.src)), 1)
        self.assertRegex(self.src, r"mirrorskip::limit_bytes\(e \? atoi\(e\) : 0\)")
        self.assertIn("static const uint64_t b = []", self.src)
        # (off unless the knob is set: the log line prints only when it is)
        at = self.src.find("uint64_t mirror_skip_bytes()")
        self.assertNotEqual(at, -1)
        self.assertIn("if (v) logf(", self.src[at:at + 600])

    def test_the_decision_is_in_mirror_make(self):
        at = self.src.find("bool mirror_make(Pool& pool) {")
        self.assertNotEqual(at, -1)
        body = self.src[at:]
        skip = body.find("mirrorskip::skips(n, mirror_skip_bytes())")
        self.assertNotEqual(skip, -1, "mirror_make does not apply RX_VK_MIRROR_SKIP_MB")
        # (after n is known, and before the budget/1 GB refusal it would otherwise be counted in)
        self.assertGreater(skip, body.find("const uint64_t n = p->hi - p->lo;"))
        self.assertLess(skip, body.find("mirror_bytes + n > mirror_budget()"))

    def test_a_skipped_pool_is_refused_for_good(self):
        at = self.src.find("mirrorskip::skips(n, mirror_skip_bytes())")
        self.assertNotEqual(at, -1)
        end = self.src.find("return false;", at)
        self.assertNotEqual(end, -1)
        block = self.src[at:end]
        self.assertIn("p->mstate = Pool::MIRROR_REFUSED;", block)   # (not WANTED: not tried again next submission)
        self.assertNotIn("MIRROR_NONE", block)

    def test_a_refused_pool_binds_guest_memory(self):
        # (the bind path already serves a refused pool from its import: the skip needs nothing there)
        self.assertIn("if (!mirror_on() || !mirror_upload || p->mstate == Pool::MIRROR_REFUSED) {", self.src)

    def test_the_knob_changes_nothing_but_the_make(self):
        # (the decision is made once, in mirror_make: no bind, sync or write-back path consults it)
        self.assertEqual(len(re.findall(r"mirrorskip::skips\(", self.src)), 1)
        self.assertEqual(len(re.findall(r"mirror_skip_bytes\(\)", self.src)), 3)   # (definition, the call, its log)
        at = self.src.find("bool mirror_make(Pool& pool) {")
        self.assertNotEqual(at, -1)
        self.assertIn("mirrorskip::skips(", self.src[at:])


if __name__ == "__main__":
    unittest.main()
