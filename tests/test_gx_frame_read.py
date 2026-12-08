"""scripts/win/gx_frame_read.py --from / --base-from on a hand-written game.log (no game run): with --from (a line
number or a regex) only the renderer windows after that line count, for the rows, the means and the DLSS stand-in
lines; --base-from does the same for --base, and a regex --from is the base's too, a line number is not. The barrier
counts: the game's barriers, full barriers recorded / left out, and with a dusk-win 3e189f9 DLL the chunk splits, clear
breaks, pass hazards and the by-site line (means per site over the 3D windows; an older DLL's windows give "-"). With
RX_VK_GAME_BARRIER_NARROW=1 (dusk-win d5af5ba) the game's barriers narrowed / left out / kept full (compute mode): per
window, in the means and as table columns.

    python -m unittest tests.test_gx_frame_read
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(REPO, "scripts", "win", "gx_frame_read.py")
sys.path.insert(0, os.path.dirname(SCRIPT))
import gx_frame_read  # noqa: E402

R = "[hos GXRenderThread] "


def window(presents, fps, draws, gpu_ms):
    return [R + "vk: a frame's replay time (ms): submit 2.00, present 0.10, draw 1.00, descriptors 0.10, commands 0.10, "
                "memory sync 0.20, queue submit 0.30, slot wait 0.50",
            R + "vk: %d presents, %.1f fps; a frame: %d draws (0 skipped), 0 dispatches, 9 passes, 15 barriers, "
                "12 submits, GPU-bound wait 1.0 ms; 0 pipelines (0 ms)" % (presents, fps, draws),
            R + "vk: GPU time %.1f ms a frame (the longest submission 1.0 ms); 0.0 textures made a frame" % gpu_ms]


def log_lines():
    lines = ["[hos MainThread] boot"]
    lines += window(120, 60.0, 800, 10.0)                                   # lines 2-4: the hub
    lines += ["[hos x] DLSS stand-in: set up: hub", "[hos x] PHASE I"]       # lines 5, 6
    lines += window(240, 30.0, 1500, 30.0)                                  # lines 7-9
    lines += ["[hos x] DLSS stand-in: set up: phase I"]                     # line 10
    lines += window(360, 20.0, 2000, 40.0)                                  # lines 11-13
    return lines


SITES_A = (R + "vk: a frame: 400.0 full barriers recorded, 700.0 left out (nothing recorded since the one before); 10.0 chunk "
           "splits, 2.0 clear breaks, 1.0 pass hazards",
           R + "vk: a frame: full barriers by site, recorded / left out: pass start vk_draw.cpp:3058 200.0 / 40.0; nvn "
           "barrier vk_replay.cpp:1225 150.0 / 600.0; recording start vk_replay.cpp:1900 50.0 / 0.0")
SITES_B = (R + "vk: a frame: 300.0 full barriers recorded, 500.0 left out (nothing recorded since the one before); 0.0 chunk "
           "splits, 2.0 clear breaks, 3.0 pass hazards",
           R + "vk: a frame: full barriers by site, recorded / left out: nvn barrier vk_replay.cpp:1225 160.0 / 500.0; "
           "pass start vk_draw.cpp:3058 100.0 / 0.0; (2 more)")


def counted(presents, draws, sites):
    w = window(presents, 30.0, draws, 30.0)
    return w[:2] + list(sites) + [R + "vk: a frame: the game's barriers by their NVN flags: 0x1: 200.0;"] + w[2:]


class Barriers(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="gx_bar_")
        self.log = os.path.join(self.tmp, "game.log")
        old = window(120, 30.0, 1500, 30.0)
        old.insert(2, R + "vk: a frame: 327.0 full barriers recorded, 675.0 left out (nothing recorded since the one before)")
        with open(self.log, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(old + counted(240, 1500, SITES_A) + counted(360, 1500, SITES_B)
                              + window(480, 30.0, 1500, 30.0)) + "\n")   # (the last window: no barrier lines at all)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_counts(self):
        rows, _ = gx_frame_read.read(self.log)
        self.assertEqual([r["full barriers"] for r in rows], [327.0, 400.0, 300.0, None])
        self.assertEqual([r["chunk splits"] for r in rows], [None, 10.0, 0.0, None])
        self.assertEqual(rows[0]["barriers (game)"], 15.0)
        n, m = gx_frame_read.means(rows, 500)
        self.assertEqual(n, 4)
        self.assertAlmostEqual(m["full barriers"], (327 + 400 + 300) / 3.0)
        self.assertAlmostEqual(m["pass hazards"], 2.0)
        self.assertNotIn("sites", m)

    def test_sites(self):
        rows, _ = gx_frame_read.read(self.log)
        sm = gx_frame_read.site_means(rows, 500)
        self.assertEqual([s[0] for s in sm], ["nvn barrier vk_replay.cpp:1225", "pass start vk_draw.cpp:3058",
                                              "recording start vk_replay.cpp:1900"])
        self.assertEqual(sm[0][1:], (155.0, 550.0))
        self.assertEqual(sm[1][1:], (150.0, 20.0))
        self.assertEqual(sm[2][1:], (25.0, 0.0))   # (missing from a window's line: 0 there)
        out = subprocess.run([sys.executable, SCRIPT, self.log, "--rows", "none"], capture_output=True, text=True).stdout
        self.assertIn("full barriers by site", out)
        self.assertIn("clear breaks", out)
        self.assertNotIn("cleareplay", out)


def narrowed(presents, n, e, k, c):
    w = window(presents, 30.0, 1500, 30.0)
    return w[:2] + [SITES_A[0], R + "vk: a frame: game barriers narrowed %.1f (recorded) + %.1f (left out), kept full %.1f "
                    "(%.1f of them in a compute recording mode) (RX_VK_GAME_BARRIER_NARROW=1)" % (n, e, k, c)] + w[2:]


class GameNarrow(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="gx_gbar_")
        self.log = os.path.join(self.tmp, "game.log")
        self.base = os.path.join(self.tmp, "base.log")
        with open(self.log, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(narrowed(120, 300.0, 280.0, 6.0, 2.0) + narrowed(240, 320.0, 260.0, 4.0, 0.0)
                              + window(360, 30.0, 1500, 30.0)) + "\n")   # (the last window: no narrowed line)
        with open(self.base, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(counted(120, 1500, SITES_A)) + "\n")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_line(self):
        self.assertEqual(gx_frame_read.game_narrow(R + "vk: a frame: game barriers narrowed 1.5 (recorded) + 2.0 (left out), "
                                                       "kept full 3.0 (0.5 of them in a compute recording mode) (x)"),
                         {"game barriers narrowed": 1.5, "game narrowed left out": 2.0, "game kept full": 3.0,
                          "game kept full compute": 0.5})
        self.assertEqual(set(gx_frame_read.game_narrow("").values()), {None})
        self.assertEqual(set(gx_frame_read.game_narrow(SITES_A[0]).values()), {None})   # (not the full-barrier line)

    def test_rows_and_means(self):
        rows, _ = gx_frame_read.read(self.log)
        self.assertEqual([r["game barriers narrowed"] for r in rows], [300.0, 320.0, None])
        self.assertEqual([r["game kept full compute"] for r in rows], [2.0, 0.0, None])
        self.assertEqual([r["full barriers"] for r in rows], [400.0, 400.0, None])   # (the full-barrier line still read)
        n, m = gx_frame_read.means(rows, 500)
        self.assertEqual(n, 3)
        self.assertAlmostEqual(m["game barriers narrowed"], 310.0)
        self.assertAlmostEqual(m["game narrowed left out"], 270.0)
        self.assertAlmostEqual(m["game kept full"], 5.0)
        self.assertAlmostEqual(m["game kept full compute"], 1.0)
        brows, _ = gx_frame_read.read(self.base)
        self.assertIsNone(gx_frame_read.means(brows, 500)[1]["game barriers narrowed"])   # (switch off: "-")

    def test_script(self):
        out = subprocess.run([sys.executable, SCRIPT, self.log, "--rows", "all", "--base", self.base],
                             capture_output=True, text=True).stdout
        self.assertIn(" narrowed  nar left kept full kept comp", out)
        self.assertRegex(out, r"game barriers narrowed +310\.00 +-")
        out = subprocess.run([sys.executable, SCRIPT, self.base, "--rows", "all"], capture_output=True, text=True).stdout
        self.assertNotIn("nar left", out)                       # (no column without the line)


class FromLine(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="gx_from_")
        self.log = os.path.join(self.tmp, "game.log")
        with open(self.log, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(log_lines()) + "\n")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_script(self, *args):
        p = subprocess.run([sys.executable, SCRIPT] + list(args), capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        return p.stdout

    def test_start_of(self):
        self.assertIsNone(gx_frame_read.start_of(None))
        self.assertEqual(gx_frame_read.start_of("6"), 6)
        self.assertEqual(gx_frame_read.start_of("PHASE I").pattern, "PHASE I")

    def test_read(self):
        rows, s = gx_frame_read.read(self.log)
        self.assertEqual([r["present#"] for r in rows], [120, 240, 360])
        for start in (6, gx_frame_read.start_of("PHASE I")):
            rows, s = gx_frame_read.read(self.log, start)
            self.assertEqual([r["present#"] for r in rows], [240, 360])
            self.assertEqual(s["setup"], ["DLSS stand-in: set up: phase I"])
        rows, _ = gx_frame_read.read(self.log, 9)    # (from a line inside a window: that window is cut)
        self.assertEqual([r["present#"] for r in rows], [360])
        n, m = gx_frame_read.means(gx_frame_read.read(self.log, 6)[0], 500)
        self.assertEqual(n, 2)
        self.assertAlmostEqual(m["fps"], 25.0)
        self.assertAlmostEqual(m["GPU ms"], 35.0)

    def test_script(self):
        out = self.run_script(self.log, "--from", "6", "--base", self.log)
        self.assertIn("run: from line 6", out)
        self.assertNotIn("base: from", out)                  # (a line number is this run's only)
        self.assertIn("run 2 windows, base 3 windows", out)
        out = self.run_script(self.log, "--from", "PHASE I", "--base", self.log)
        self.assertIn("base: from the first line matching 'PHASE I'", out)
        self.assertIn("run 2 windows, base 2 windows", out)
        out = self.run_script(self.log, "--from", "6", "--base", self.log, "--base-from", "10")
        self.assertIn("base: from line 10", out)
        self.assertIn("run 2 windows, base 1 windows", out)
        p = subprocess.run([sys.executable, SCRIPT, self.log, "--from", "13"], capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("after --from 13", p.stderr)

    def test_to(self):
        rows, s = gx_frame_read.read(self.log, 6, 10)            # (line 10 and after: cut)
        self.assertEqual([r["present#"] for r in rows], [240])
        self.assertEqual(s["setup"], [])
        rows, _ = gx_frame_read.read(self.log, None, gx_frame_read.start_of("PHASE I"))
        self.assertEqual([r["present#"] for r in rows], [120])
        rows, _ = gx_frame_read.read(self.log, gx_frame_read.start_of("boot"), gx_frame_read.start_of("set up"))
        self.assertEqual([r["present#"] for r in rows], [120])   # (the regex's first match after --from)
        out = self.run_script(self.log, "--from", "6", "--to", "10", "--base", self.log, "--base-to", "PHASE I")
        self.assertIn("run: to line 10", out)
        self.assertIn("base: to the first line matching 'PHASE I'", out)
        self.assertIn("run 1 windows, base 1 windows", out)
        out = self.run_script(self.log, "--from", "boot", "--to", "phase I$", "--base", self.log)
        self.assertIn("base: to the first line matching 'phase I$'", out)   # (a regex --to is the base's too)
        self.assertIn("run 2 windows, base 2 windows", out)


if __name__ == "__main__":
    unittest.main()
