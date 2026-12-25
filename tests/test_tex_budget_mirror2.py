"""Desk tests for the texture cache's budget rule (gpu/vk/tex_budget.h) and RX_VK_MIRROR=2's policy
(gpu/vk/mirror2_policy.h). The C++ file is a standalone main(): no renderer, no Vulkan, no GPU, no game.

    python -m unittest tests.test_tex_budget_mirror2

A compiler on PATH (g++ or clang++, or $CXX) compiles it into a temp dir; skipped when there is none.
The source checks need no compiler: they hold the wiring in vk_draw.cpp to the kinds the policy expects.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from collections import Counter

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VK = os.path.join(REPO, "gpu", "vk")
SRC = os.path.join(VK, "tests", "test_tex_budget_mirror2.cpp")
DRAW = os.path.join(VK, "vk_draw.cpp")
MEMORY = os.path.join(VK, "vk_memory.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


class BudgetAndMirror2Policy(unittest.TestCase):
    def test_policy(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "test_tex_budget_mirror2.exe" if os.name == "nt" else "test_tex_budget_mirror2")
            cmd = [cxx, "-std=c++20", "-O0", "-I", VK, SRC, "-o", exe]
            if os.path.basename(cxx).lower().startswith("g++"):
                cmd[1:1] = ["-static-libgcc", "-static-libstdc++"]   # (its DLLs need not be on PATH)
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, "compile failed:\n" + (r.stderr or r.stdout))
            env = dict(os.environ, PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))
            r = subprocess.run([exe], capture_output=True, text=True, timeout=30, env=env)
            self.assertEqual(r.returncode, 0, "test failed:\n" + (r.stdout or "") + (r.stderr or ""))
            self.assertIn("ok:", r.stdout)

    def test_policy_allows_read_only_storage(self):
        # (a StorageRead bind is read-only, so mode 2 may mirror it; StorageWrite/Unknown and written binds still refuse)
        h = read(os.path.join(VK, "mirror2_policy.h"))
        self.assertIn("k == BindKind::StorageRead", h)
        self.assertIn("!read_only_input(k)", h)
        self.assertIn("written ||", h)


class DrawBindKinds(unittest.TestCase):
    """RX_VK_MIRROR=2 in vk_draw.cpp: every pool bind names the kind its draw path really is, so the
    memory side can mirror read-only draw inputs and refuse the rest (the Gameface HUD stays direct)."""

    # (the bind's range argument, the kind; one entry per call site, the table from 366bddd)
    SITES = [
        ("u.addr", "Uniform"),                                  # (the UBO bind)
        ("base, n, d.is_written && !bare", "StorageRead"),       # (a storage descriptor)
        ("base, raw_n, d.is_written && !bare", "StorageRead"),   # (its un-stretched retry)
        ("base, m, d.is_written && !bare", "StorageRead"),       # (its shrunken retries, bare and table)
        ("(head + 3) & ~3ull, true", "StorageWrite"),            # (a bare entry's written head)
        ("base, wide_n", "StorageRead"),                         # (RX_VK_SSBO_WIDE's longer read)
        ("addr, 16, false", "StorageRead"),                      # (a dumped mesh indirect range)
        ("w[k], 16, false", "StorageRead"),                      # (a watched address)
        ("b.addr, bytes, false", "StorageRead"),                 # (RX_VK_DRAW_STATS_PROGS' dump)
        ("d.indirect, 16, false", "Indirect"),                   # (the draw's arguments)
        ("d.count_addr, 4, false", "Indirect"),                  # (its count, twice)
        ("(uint64_t)(n - 1) * stride + 4 * (word + 1)", "Indirect"),
        ("(uint64_t)n * stride", "Indirect"),
        ("std::max(d.stride, 12)", "Indirect"),                  # (mesh arguments)
        ("vb_addr, vb_size", "Vertex"),
        ("s.vbuf[b].address", "Vertex"),                              # (movie_box / ui_edge vertex streams)
        ("std::max(d.stride, 16)", "Indirect"),                  # (indexed arguments)
        ("d.ibuf, 4, false", "Index"),                           # (an indirect draw's index buffer)
        ("std::max(d.count, 1) * unit", "Index"),                # (a direct draw's)
        ("indirect, 12, false", "Indirect"),                     # (a dispatch's arguments)
    ]
    EXPECTED = Counter({"Uniform": 1, "StorageRead": 8, "StorageWrite": 1, "Indirect": 9,
                        "Vertex": 2, "Index": 2})
    DRAW_INPUTS = {"Vertex", "Index", "Uniform", "Indirect"}

    def setUp(self):
        self.src = read(DRAW)

    def statements(self):
        out = []
        for m in re.finditer(r"gpu_buffer_bind_kind\s*\(", self.src):
            end = self.src.find(";", m.end())
            self.assertNotEqual(end, -1, "unterminated bind near: " + self.src[m.end():m.end() + 80])
            out.append(self.src[m.end():end])
        return out

    def kinds(self):
        found = []
        for stmt in self.statements():
            names = re.findall(r"\(int\)mirror2::BindKind::(\w+)", stmt)
            self.assertEqual(len(names), 1, "not one explicit kind in: " + stmt.strip())
            found.append(names[0])
        return found

    def test_the_policy_header_is_included(self):
        self.assertIn('#include "mirror2_policy.h"', self.src)

    def test_no_bind_falls_back_to_unknown(self):
        self.assertNotRegex(self.src, r"gpu_buffer_bind\s*\(")   # (a bare bind passes Unknown: refuse)
        self.assertNotIn("BindKind::Unknown", self.src)
        self.assertNotIn("BindKind::InlineUniform", self.src)    # (the draw paths classify all they bind)
        self.assertNotIn("BindKind::CopyDst", self.src)

    def test_kind_totals_match_the_table(self):
        self.assertEqual(Counter(self.kinds()), self.EXPECTED)
        self.assertEqual(len(self.statements()), 23)

    def test_every_site_names_its_kind(self):
        for fragment, kind in self.SITES:
            lines = [l for l in self.src.splitlines() if fragment in l and "gpu_buffer_bind_kind" in l]
            want = {"d.count_addr, 4, false": 3, "base, m, d.is_written && !bare": 2}.get(fragment, 1)
            self.assertEqual(len(lines), want, "%r should be bound %d time(s): %s" % (fragment, want, lines))
            for l in lines:
                self.assertIn("(int)mirror2::BindKind::" + kind, l, fragment)

    def test_a_written_bind_is_never_a_draw_input(self):
        for stmt in self.statements():
            m = re.search(r",\s*true\s*,\s*\(int\)mirror2::BindKind::(\w+)", stmt)
            if m:
                self.assertNotIn(m.group(1), self.DRAW_INPUTS, stmt.strip())

    def test_the_memory_side_keeps_ui_binds_direct(self):
        mem = read(MEMORY)
        # (a bare bind, e.g. the UI's or an unclassified one, reaches the policy as Unknown and refuses)
        self.assertIn("gpu_buffer_bind_kind(gpu, size, written, (int)mirror2::BindKind::Unknown)", mem)
        # (only a pool that every classified bind found to be a draw input may mirror)
        self.assertIn("(ro && !p->m2_input)", mem)
        refused = mem.find("if (c.refuse) {")
        self.assertNotEqual(refused, -1)
        self.assertLess(refused, mem.find("p->m2_input = true;"))


if __name__ == "__main__":
    unittest.main()
