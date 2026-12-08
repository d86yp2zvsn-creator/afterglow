"""Desk tests for RX_VK_MIRROR_WB_SKIP_CPU: the decision and the page cut (gpu/vk/mirror_wb_skip.h) and its wiring in
vk_memory.cpp, where the mirror write-back runs.

    python -m unittest tests.test_mirror_wb_skip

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
SRC = os.path.join(VK, "tests", "mirror_wb_skip_test.cpp")
HEADER = os.path.join(VK, "mirror_wb_skip.h")
MEMORY = os.path.join(VK, "vk_memory.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


class MirrorWbSkipPolicy(unittest.TestCase):
    def test_policy(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "mirror_wb_skip_test.exe" if os.name == "nt" else "mirror_wb_skip_test")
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
        # (the decision and the cut are a header only: no Vulkan, no renderer, no getenv in it)
        h = read(HEADER)
        self.assertIn("namespace agvk::mirrorwb", h)
        self.assertNotIn("getenv", h)
        self.assertNotIn("VkBufferCopy", h)
        self.assertNotIn('"vk_', h)


class MirrorWbSkipWiring(unittest.TestCase):
    """RX_VK_MIRROR_WB_SKIP_CPU in vk_memory.cpp: read once, on when unset (0 turns it off), and applied at the end of
    a submission, in the write-back loop, after the replay's own words are cut and before the mirror copy is recorded.
    The pages come from the soft write watch and stay marked, so the next collection and sync still see them."""

    def setUp(self):
        self.src = read(MEMORY)

    def test_the_header_is_included(self):
        self.assertIn('#include "mirror_wb_skip.h"', self.src)

    def test_the_knob_is_read_once_and_defaults_on(self):
        self.assertEqual(len(re.findall(r'getenv\("RX_VK_MIRROR_WB_SKIP_CPU"\)', self.src)), 1)
        self.assertIn(
            'mirrorwb::on(skip ? skip : "1", getenv("RX_VK_WB_REPORTS"))', self.src)
        # (unset is on, 0 is off: the header's on() reads the value; the log line prints once, when it is on)
        at = self.src.find("bool mirror_wb_skip_on()")
        self.assertNotEqual(at, -1)
        body = self.src[at:self.src.find("\n}\n", at)]
        self.assertIn("static const bool announced", body)   # (once: it ran on every write-back before)
        self.assertIn("logf(", body)

    def test_wb_reports_still_writes_everything_back(self):
        # (RX_VK_WB_REPORTS=1 is the before experiment: the knob cannot cut anything while it is set)
        at = self.src.find("bool mirror_wb_skip_on()")
        self.assertNotEqual(at, -1)
        body = self.src[at:self.src.find("\n}\n", at)]
        self.assertIn('getenv("RX_VK_WB_REPORTS")', body)
        self.assertIn("mirrorwb::on(", body)
        h = read(HEADER)
        self.assertIn("if (!skip || reports) return false;", h)

    def test_the_cut_runs_in_the_write_back_loop(self):
        at = self.src.find("if (!writebacks.empty()) {")
        self.assertNotEqual(at, -1)
        block = self.src[at:]
        skip = block.find("const bool skip_cpu = mirror_wb_skip_on();")
        self.assertNotEqual(skip, -1, "the write-back does not read the knob")
        cut = block.find("if (skip_cpu) cut_submission_cpu_pages(*p, runs);")
        self.assertNotEqual(cut, -1, "the write-back does not cut the CPU's pages")
        # (after the replay's own words, before the copy is recorded into the submission)
        self.assertGreater(cut, block.find("cut_cpu_words(*p, runs);"))
        self.assertLess(cut, block.find("vkCmdCopyBuffer(cmd, p->mirror, p->buffer"))
        # (only there: no bind, sync or capture path consults it)
        self.assertEqual(self.src.count("cut_submission_cpu_pages("), 2)   # (definition, the call)

    def test_the_pages_come_from_the_soft_write_watch(self):
        at = self.src.find("void cut_submission_cpu_pages(")
        self.assertNotEqual(at, -1)
        body = self.src[at:self.src.find("\n}\n", at)]
        self.assertIn("host->collect_written_in(", body)
        self.assertIn("host->mark_written(", body)   # (left marked for the next collection and sync)
        self.assertIn("host->gpu_ptr(", body)
        self.assertIn("host->free_pages(pages)", body)
        # (a page exclusion for this submission: not memory_cpu_owned's persistent words)
        self.assertNotIn("memory_cpu_owned", body)

    def test_a_capture_that_consumed_the_marks_is_cut_too(self):
        # (a capture on the game's thread reads and clears the soft watch; its pages are still the CPU's newer ones)
        at = self.src.find("void queued_capture_pages(")
        self.assertNotEqual(at, -1)
        body = self.src[at:self.src.find("\n}\n", at)]
        self.assertIn("captures", body)
        self.assertIn("c->pages", body)
        # (and a capture taken after the pool's sync: the mirror was not synced from it)
        cut = self.src[self.src.find("void cut_submission_cpu_pages("):]
        cut = cut[:cut.find("\n}\n")]
        self.assertIn("cap_entry(page).gen > p.sync_gen", cut)
        self.assertIn("queued_capture_pages(p, skip);", cut)
        # (sync_gen is the generation at the mirror sync, not the pool's end-of-submission synced_gen)
        self.assertIn("p.sync_gen = gen_now;", self.src)
        self.assertIn("p->sync_gen = gen_now;", self.src)

    def test_the_knob_is_used_only_in_the_write_back(self):
        # (every mode 0/2 path is unchanged: no code outside the knob accessor and its one caller names it)
        code = re.sub(r"//[^\n]*", "", self.src)
        self.assertEqual(len(re.findall(r"RX_VK_MIRROR_WB_SKIP_CPU", code)), 2)   # (getenv, the log line)
        self.assertEqual(len(re.findall(r"mirror_wb_skip_on\(\)", code)), 2)       # (definition, the one call)


if __name__ == "__main__":
    unittest.main()
