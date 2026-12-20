"""Desk tests for RX_VK_READ_TEXELS_ASYNC: the ring (gpu/vk/readback_ring.h) and its wiring in vk_texture.cpp and
vk_replay.cpp, where a small texture the GPU wrote is copied at its submission's end and a later CPU read takes that copy.

    python -m unittest tests.test_readback_ring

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
SRC = os.path.join(VK, "tests", "readback_ring_test.cpp")
HEADER = os.path.join(VK, "readback_ring.h")
TEXTURE = os.path.join(VK, "vk_texture.cpp")
REPLAY = os.path.join(VK, "vk_replay.cpp")


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def body(src, signature):
    """The function's body, from its signature to the line that closes it at column 0."""
    at = src.find(signature)
    if at < 0:
        return ""
    return src[at:src.find("\n}\n", at)]


class ReadbackRingDesk(unittest.TestCase):
    def test_ring(self):
        cxx = compiler()
        if not cxx:
            self.skipTest("no C++ compiler on PATH (set CXX)")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "readback_ring_test.exe" if os.name == "nt" else "readback_ring_test")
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
        # (the ring's bookkeeping is a header only: no Vulkan, no renderer, no getenv in it)
        h = read(HEADER)
        self.assertIn("namespace agvk::rb", h)
        self.assertNotIn("getenv", h)
        self.assertNotIn("VkBuffer", h)
        self.assertNotIn('"vk_', h)


class ReadbackRingWiring(unittest.TestCase):
    """RX_VK_READ_TEXELS_ASYNC in vk_texture.cpp and vk_replay.cpp: read once, on by default (=0 turns it off); a small texture
    the GPU wrote is noted in texture_written, copied into the ring at its recording's end, and the ReadTexels path takes that
    copy when it is ready, so nothing is submitted and nothing is waited for there."""

    def setUp(self):
        self.tex = read(TEXTURE)
        self.rep = read(REPLAY)

    def test_the_header_is_included(self):
        self.assertIn('#include "readback_ring.h"', self.tex)

    def test_the_knob_is_read_once(self):
        self.assertEqual(len(re.findall(r'getenv\("RX_VK_READ_TEXELS_ASYNC"\)', self.tex)), 1)
        at = self.tex.find("bool async_readback_on()")
        self.assertNotEqual(at, -1)
        line = self.tex[self.tex.find("static const bool on =", at):]
        line = line[:line.find(";")]
        self.assertIn('rb::on(getenv("RX_VK_READ_TEXELS_ASYNC"))', line)
        # (parallel replay skips worker-thread notes and flushes on the replay thread at submission end)
        n = body(self.tex, "void async_readback_note(Texture* tex) {")
        self.assertIn("if (par_like()) return;", n)

    def test_a_write_is_noted_and_the_recording_starts_empty(self):
        w = body(self.tex, "void texture_written(Texture* tex) {")
        self.assertIn("tex->write_seq++;", w)   # (a copy is of one write: a later one makes it stale)
        self.assertIn("async_readback_note(tex);", w)
        self.assertLess(w.find("tex->write_seq++"), w.find("async_readback_note(tex)"))
        b = body(self.tex, "void texture_begin_recording(VkCommandBuffer upload, uint64_t value) {")
        self.assertIn("texture_async_readback_begin();", b)

    def test_the_copy_is_recorded_at_the_recordings_end(self):
        # (in vk_replay.cpp: after the recording's own work is done and before it is submitted, so the copy is in it)
        at = self.rep.find('full_barrier(r.cmd, "barrier (recording end)");')
        self.assertNotEqual(at, -1)
        end = self.rep.find("texture_async_readback_end(r.cmd, r.value);")
        self.assertNotEqual(end, -1)
        self.assertGreater(end, at)
        self.assertLess(end, self.rep.find("submit_recording(r, signal, at);"))
        f = body(self.tex, "void texture_async_readback_end(VkCommandBuffer cmd, uint64_t value) {")
        # (nothing of its own submitted or waited for: the copy rides in the recording, and the read waits on nothing)
        self.assertNotIn("vkQueueSubmit", f)
        self.assertNotIn("vkWaitForFences", f)
        self.assertNotIn("readback_submit_wait", f)
        self.assertIn("vkCmdCopyImageToBuffer(cmd, t->image", f)
        self.assertIn("const uint64_t done = vk_timeline_completed();", f)
        self.assertIn("ring.acquire(done, ring_table)", f)
        self.assertIn("ring.took(slot, t->id, t->write_seq, value);", f)
        self.assertIn("VK_ACCESS_2_HOST_READ_BIT", f)   # (the mapping is the CPU's once the submission is done)

    def test_the_read_takes_the_copy_or_falls_back(self):
        at = self.rep.find("texture_flush_from_ring(t)")
        self.assertNotEqual(at, -1)
        self.assertIn("if (texture_flush_from_ring(t) != 1 && !no_catchup) texture_flush_for_cpu(t, true, true);", self.rep)
        f = body(self.tex, "int texture_flush_from_ring(const nvn_tex* nt) {")
        # (ready only when the copy's submission completed and no later write came: otherwise the caller's read-back)
        self.assertIn("ring.ready(e->slot, t->id, t->write_seq, vk_timeline_completed())", f)
        self.assertIn("return 0;", f)
        self.assertNotIn("vkQueueSubmit", f)
        self.assertNotIn("vkWaitForFences", f)

    def test_the_write_back_is_the_same_one_and_keeps_the_same_pages(self):
        # (the ring's bytes go through flush_texture itself: the unswizzle, the pages the CPU keeps, the write-back)
        self.assertIn("bool flush_texture(Texture& t, uint64_t clip_lo, uint64_t clip_hi, bool keep_cpu = true, "
                      "const uint8_t* staged = nullptr)", self.tex)
        self.assertIn("const uint8_t* map = staged ? staged : (const uint8_t*)mapped;", self.tex)
        # (a staged read-back records no copy and waits for nothing)
        self.assertIn("if (!staged) {", self.tex)
        f = body(self.tex, "int texture_flush_from_ring(const nvn_tex* nt) {")
        self.assertIn("flush_texture(*t, t->gpu, t->gpu + t->guest_size, !read_texels_own(), "
                      "ring_map + (uint64_t)slot * rb::slot_bytes)", f)
        # (the synchronous one's pages decision, character for character: no false page-level CPU-write skips)
        self.assertEqual(self.tex.count("!read_texels_own()"), 2)
        g = body(self.tex, "int texture_flush_for_cpu(const nvn_tex* nt, bool flush, bool read) {")
        self.assertIn("flush_texture(*t, t->gpu, t->gpu + t->guest_size, read ? !read_texels_own() : true)", g)

    def test_only_the_small_ones_and_only_when_wanted(self):
        f = body(self.tex, "void texture_async_readback_end(VkCommandBuffer cmd, uint64_t value) {")
        self.assertIn("rb::wanted(t->guest_size, flushable(*t))", f)
        n = body(self.tex, "void async_readback_note(Texture* tex) {")
        self.assertIn("rb::wanted(tex->guest_size, flushable(*tex))", n)
        self.assertIn("ring_notes.push_back(tex);", n)
        # (a texture the engine retired is not an answer for anything)
        self.assertIn("async_readback_forget(id);", self.tex)


if __name__ == "__main__":
    unittest.main()
