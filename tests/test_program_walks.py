"""scripts/win/program_walks.py on hand-made files (no game, no GPU, no program cache from a run): the cache's records
and the modules in them, a stage's walk sites (the page-table helpers and their call sites, the sites in loops), the
GPU times and draws of RX_VK_PASS_TIMING=2's program lines, the 3D stretches that split a cold-cache run, and the
--rank table joined on the key. The knob the rank is about (RX_VK_DIRECT_BIND) is checked to be in the program cache's
stamp by scripts/check_translation_env.py, run here as a subprocess.

    python -m unittest tests.test_program_walks
"""
import contextlib
import io
import os
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
import program_walks as w  # noqa: E402

# (SPIR-V opcodes the analysis reads; every instruction is (opcode << 16 | word count, operands...))
def inst(op, *args):
    return [((len(args) + 1) << 16) | op] + list(args)


def module(*body):
    """a module: the 5-word SPIR-V head, then the instructions (the version in the range the reader accepts)"""
    words = [w.MAGIC, 0x00010000, 0, 0, 0]
    for i in body:
        words += i
    return words


def pack_module(words):
    """a record body: the module's word count as a u64, then its words (what modules() finds it by)"""
    return struct.pack("<Q", len(words)) + struct.pack("<%dI" % len(words), *words)


def cache(path, *records):
    """write a program cache: the HPS1 head, then per record its key and size and its bytes"""
    with open(path, "wb") as f:
        f.write(struct.pack("<I", w.DISK_MAGIC) + b"\0" * 12)
        for key, body in records:
            f.write(struct.pack("<QQ", key, len(body)))
            f.write(body)


class Walkers:
    """the SPIR-V of one program: a load helper that walks (a u64 from the push block to a device address), a store
    helper that only searches, and the entry point's calls, some inside a loop"""

    U32, U64, VOID = 1, 2, 3
    PUSH_U64, PSB_U64 = 4, 5
    U64_VAR, U64_PTR = 6, 7
    LOAD_FN, STORE_FN, ENTRY = 8, 9, 10
    LOAD_FT, STORE_FT, ENTRY_FT = 11, 12, 13

    @classmethod
    def build(cls, load_calls=1, store_calls=0, looped_loads=0):
        b = [
            inst(w.OP_TYPE_INT, cls.U32, 32, 0),
            inst(w.OP_TYPE_INT, cls.U64, 64, 0),
            inst(w.OP_TYPE_VOID, cls.VOID),
            inst(w.OP_TYPE_POINTER, cls.PUSH_U64, w.SC_PUSH, cls.U64),
            inst(w.OP_TYPE_POINTER, cls.PSB_U64, w.SC_PSB, cls.U64),
            inst(w.OP_TYPE_POINTER, cls.U64_PTR, w.SC_FUNCTION, cls.U64),
            inst(w.OP_TYPE_FUNCTION, cls.LOAD_FT, cls.U32, cls.U64),
            inst(w.OP_TYPE_FUNCTION, cls.STORE_FT, cls.VOID, cls.U64, cls.U32),
            inst(w.OP_TYPE_FUNCTION, cls.ENTRY_FT, cls.VOID),
            inst(w.OP_ENTRY, 0, cls.ENTRY, b"main\0"),
            # (the push block's u64, which the helper's address arithmetic starts from)
            inst(w.OP_VARIABLE, cls.PUSH_U64, cls.U64_VAR, w.SC_PUSH),
            # void load(u64 addr): the dedup pair, the u64 from the push block, ConvertUToPtr, a load, a return
            inst(w.OP_FUNCTION, cls.U32, cls.LOAD_FN, 0x2, cls.LOAD_FT),
            inst(w.OP_PARAM, cls.U64, 100),
            inst(w.OP_LABEL, 200),
            inst(w.OP_LOAD, cls.U64, 101, cls.U64_VAR),
            inst(w.OP_CONVERT_U_TO_PTR, cls.PSB_U64, 102),
            inst(w.OP_LOAD, cls.U32, 103, 102),
            inst(w.OP_FUNCTION_END),
            # void store(u64 addr, u32 v): the buffer search alone, no walk
            inst(w.OP_FUNCTION, cls.VOID, cls.STORE_FN, 0x2, cls.STORE_FT),
            inst(w.OP_PARAM, cls.U64, 110),
            inst(w.OP_PARAM, cls.U32, 111),
            inst(w.OP_LABEL, 210),
            inst(w.OP_ARRAY_LENGTH, cls.U32, 112, 7, 0),   # (one bound buffer in the search)
            inst(w.OP_FUNCTION_END),
            # void main(): the calls, the looped ones inside a loop body
            inst(w.OP_FUNCTION, cls.VOID, cls.ENTRY, 0x2, cls.ENTRY_FT),
            inst(w.OP_LABEL, 300),
        ]
        for _ in range(load_calls):
            b.append(inst(w.OP_CALL, cls.U32, 120, cls.LOAD_FN, 0))
        for i in range(looped_loads):
            b += [inst(w.OP_LABEL, 400 + i), inst(w.OP_LOOP_MERGE, 500 + i), inst(w.OP_CALL, cls.U32, 121, cls.LOAD_FN, 0),
                  inst(w.OP_LABEL, 500 + i)]
        for _ in range(store_calls):
            b.append(inst(w.OP_CALL, cls.VOID, 122, cls.STORE_FN))
        b += [inst(w.OP_FUNCTION_END)]
        return module(*b)


class TestCache(unittest.TestCase):
    def test_records(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "c.bin")
            body = pack_module(module(inst(w.OP_TYPE_VOID, 1)))
            cache(p, (0x1234, body), (0x5678, body))
            self.assertEqual([k for k, _ in w.records(p)], [0x1234, 0x5678])

    def test_records_refuses_other_files(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x.bin")
            with open(p, "wb") as f:
                f.write(b"not a cache at all")
            with self.assertRaises(SystemExit):
                list(w.records(p))

    def test_records_keeps_the_whole_records_of_a_cut_file(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "c.bin")
            body = pack_module(module(inst(w.OP_TYPE_VOID, 1)))
            cache(p, (0x1, body))
            with open(p, "ab") as f:
                f.write(struct.pack("<QQ", 0x2, 64) + b"\0" * 8)   # (the game stopped while writing it)
            self.assertEqual([k for k, _ in w.records(p)], [0x1])

    def test_modules(self):
        m = module(inst(w.OP_TYPE_VOID, 1), inst(w.OP_TYPE_VOID, 2))
        body = pack_module(m) + pack_module(m)
        self.assertEqual(len(w.modules(body)), 2)
        self.assertEqual(w.modules(body)[1], tuple(m))

    def test_modules_needs_the_whole_module(self):
        body = pack_module(module(inst(w.OP_TYPE_VOID, 1)))[:-4]
        self.assertEqual(w.modules(body), [])


class TestAnalyse(unittest.TestCase):
    def walker(self, **kw):
        return w.analyse(Walkers.build(**kw))

    def test_walkers_and_sites(self):
        s = self.walker(load_calls=2, store_calls=3)
        self.assertEqual(s["model"], "vert")
        self.assertEqual(s["sites"][("load", True)], 2)          # (two load call sites through the page table)
        self.assertEqual(s["sites"][("store", False)], 3)        # (the search alone, no walk)
        self.assertEqual(s["looped"][("load", True)], 0)

    def test_sites_in_loops(self):
        s = self.walker(load_calls=1, looped_loads=4)
        self.assertEqual(s["sites"][("load", True)], 5)
        self.assertEqual(s["looped"][("load", True)], 4)

    def test_a_store_helper_that_does_not_walk(self):
        s = w.analyse(Walkers.build(load_calls=0, store_calls=1))
        walkers = [h for h in s["helpers"] if h["walker"]]
        self.assertEqual([h["kind"] for h in walkers], ["load"])

    def test_models(self):
        body = module(inst(w.OP_ENTRY, 5, 10, b"main\0"))
        self.assertEqual(w.analyse(body)["model"], "comp")

    def test_compute_ssbo_table(self):
        # (a stage whose entry point calls nothing walks nothing, but its storage-buffer accesses are counted)
        b = module(inst(w.OP_ENTRY, 5, 10, b"main\0"),
                   inst(w.OP_TYPE_VOID, 1),
                   inst(w.OP_VARIABLE, 2, 3, w.SC_SSBO),
                   inst(w.OP_FUNCTION, 1, 10, 0x2, 4),
                   inst(w.OP_LABEL, 5),
                   inst(w.OP_ACCESS_CHAIN, 6, 7, 3, 8),
                   inst(w.OP_ACCESS_CHAIN, 6, 9, 7, 8),
                   inst(w.OP_FUNCTION_END))
        self.assertEqual(w.analyse(b)["ssbo_direct"], 2)


class TestTimes(unittest.TestCase):
    LOG = "\n".join([
        "[hos GXRenderThread] vk: GPU passes: prog 1.500 ms 4.0 runs 8.0 draws prog 00000000deadbeef",
        "[hos GXRenderThread] vk:   2.000 ms   2.0 runs   10.0 us a run    12.0 draws   3.00 us a draw  prog 1111222233334444",
        "[hos GXRenderThread] vk: GPU passes: #3 m 0.500 ms 4.0% x2.00 @5 1.0 us 1.0 items 0.00 MB | dispatch foo prog 00000000deadbeef",
        "[hos GXRenderThread] vk: GPU passes: end",
        "[hos GXRenderThread] vk: GPU passes: prog 0.500 ms 2.0 runs 6.0 draws prog 00000000deadbeef",
        "[hos GXRenderThread] vk: GPU passes: end",
    ])

    def test_runs_and_draws_a_frame(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "game.log")
            with open(p, "w", encoding="utf-8") as f:
                f.write(self.LOG)
            t, reports = w.gpu_times(p)
        self.assertEqual(reports, 2)
        ms, runs, draws = t[0xDEADBEEF]
        self.assertAlmostEqual(ms, (1.5 + 0.5 + 0.5) / 2)   # (the draws of both blocks, the dispatch span too)
        self.assertAlmostEqual(runs, (4.0 + 2.0) / 2)
        self.assertAlmostEqual(draws, (8.0 + 6.0) / 2)
        ms, runs, draws = t[0x1111222233334444]
        self.assertAlmostEqual(ms, 1.0)
        self.assertAlmostEqual(draws, 6.0)


class TestScenes(unittest.TestCase):
    LOG = "\n".join([
        "vk: 120 presents, 39.7 fps; a frame: 0 draws (0 skipped), 0 dispatches, 4 passes",
        "vk: 240 presents, 60.0 fps; a frame: 3 draws (0 skipped), 0 dispatches, 4 passes",
        "vk: 360 presents, 30.0 fps; a frame: 900 draws (0 skipped), 0 dispatches, 200 passes",
        "vk: 480 presents, 30.0 fps; a frame: 1100 draws (0 skipped), 0 dispatches, 200 passes",
        "vk: 600 presents, 60.0 fps; a frame: 2 draws (0 skipped), 0 dispatches, 5 passes",
        "vk: 720 presents, 25.0 fps; a frame: 700 draws (0 skipped), 0 dispatches, 150 passes",
    ])

    def test_stretches(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "game.log")
            with open(p, "w", encoding="utf-8") as f:
                f.write(self.LOG)
            got = w.scenes(p)
        self.assertEqual(len(got), 2)
        self.assertEqual(got[0][:2], (3, 4))
        self.assertAlmostEqual(got[0][2], 1000.0)
        self.assertEqual(got[1][:2], (6, 6))

    def test_first_met_segments(self):
        log = "\n".join([
            "vk: 120 presents, 60.0 fps; a frame: 1 draws (0 skipped), 0 dispatches, 4 passes",
            "vk: in play: graphics 1111111111111111 (aaaa0000aaaa0000 bbbb0000bbbb0000), inputs 0, outputs 0, 0 other variants",
            "vk: 240 presents, 30.0 fps; a frame: 900 draws (0 skipped), 0 dispatches, 200 passes",
            "vk: in play: compute 2222222222222222 (cccc0000cccc0000 0000000000000000), inputs 0, outputs 0, 0 other variants",
        ])
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "game.log")
            with open(p, "w", encoding="utf-8") as f:
                f.write(log)
            met, marks = w.first_met(p, None)
        self.assertEqual(marks, [])
        self.assertTrue(met[0x1111111111111111]["seg"].startswith("scene 1"))   # (drawn before the stretch: its scene)
        self.assertEqual(met[0x1111111111111111]["kind"], "graphics")
        self.assertEqual(met[0x1111111111111111]["stages"], ("aaaa0000aaaa0000", "bbbb0000bbbb0000"))
        self.assertTrue(met[0x2222222222222222]["seg"].startswith("scene 1"))


class TestRank(unittest.TestCase):
    def rows(self):
        a = w.analyse(Walkers.build(load_calls=1, looped_loads=2))     # (3 load sites, 2 of them in loops)
        b = w.analyse(Walkers.build(load_calls=1))                     # (1 load site)
        c = w.analyse(Walkers.build(load_calls=0, store_calls=1))      # (no walk)
        return [(0xA, 1, [a]), (0xB, 1, [b]), (0xC, 1, [c])]

    def run_rank(self, *args, **kw):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            w.rank(self.rows(), *args, **kw)
        return out.getvalue()

    def test_walkers_first_and_the_shares(self):
        met = {0xA: {"line": 5, "kind": "graphics", "stages": ("v", "f"), "seg": "scene 1 (900 d)"},
               0xB: {"line": 6, "kind": "graphics", "stages": ("v", "f"), "seg": "scene 1 (900 d)"},
               0xC: {"line": 7, "kind": "graphics", "stages": ("v2", "f"), "seg": "scene 2 (700 d)"}}
        text = self.run_rank(met, {}, 10, None)
        self.assertIn("000000000000000a", text.lower())
        self.assertNotIn("000000000000000c", text.lower())          # (a program that does not walk is not ranked)
        self.assertLess(text.index("000000000000000a"), text.index("000000000000000b"))
        self.assertIn("2", text)                                    # (the sites in loops)
        self.assertIn("shares", text)

    def test_scene_filter(self):
        met = {0xA: {"line": 5, "kind": "graphics", "stages": ("v", "f"), "seg": "scene 1 (900 d)"},
               0xB: {"line": 6, "kind": "graphics", "stages": ("v", "f"), "seg": "scene 2 (700 d)"}}
        text = self.run_rank(met, {}, 10, None, "scene 2")
        self.assertIn("000000000000000b", text.lower())
        self.assertNotIn("000000000000000a", text.lower())

    def test_timing_joins_on_the_key(self):
        met = {0xA: {"line": 5, "kind": "graphics", "stages": ("v", "f"), "seg": "scene 1 (900 d)"}}
        text = self.run_rank(met, {0xA: (1.25, 3.0, 40.0)}, 10, "game.log")
        self.assertIn("1.250", text)
        self.assertIn("120", text)                                  # (3 walks x 40 draws a frame)


class TestStamp(unittest.TestCase):
    def test_every_translator_knob_is_in_the_program_cache_stamp(self):
        """the knob this report proposes changes the emitted SPIR-V: a cache made with it must not be read without it"""
        r = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "check_translation_env.py")],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with open(os.path.join(REPO, "gpu", "vk", "vk_shader.cpp"), encoding="utf-8", errors="replace") as f:
            text = f.read()
        self.assertIn('"RX_VK_DIRECT_BIND"', text)


if __name__ == "__main__":
    unittest.main()
