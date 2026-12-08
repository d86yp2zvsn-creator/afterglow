"""scripts/win/gpu_passes_read.py on a hand-written game.log (no game run, no GPU): the RX_VK_GPU_PASSES blocks are parsed,
averaged over their presents (a label missing from a block counts 0 there), cut to a stretch with --from / --to (blocks
that begin after --from and end before --to) and --skip / --count, grouped by shape (window present, upscale stand-in, shadow map, post pass,
clear-only pass, reduced-size pass, copies and conversions, uploads, barriers, memory sync, compute), and compared with --base.

    python -m unittest tests.test_gpu_passes_read
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(REPO, "scripts", "win", "gpu_passes_read.py")
sys.path.insert(0, os.path.dirname(SCRIPT))
import gpu_passes_read as g  # noqa: E402

R = "[hos GXRenderThread] vk: GPU passes: "
SCENE = "pass 1600x900 rgba16f+rgba8+rg16f depth d32s8, >256 draws, 1 clear, first prog 00000000000000a1, last prog 00000000000000a2"
SHADOW = "pass 2048x2048 depth d32, 33-256 draws, 1 clear, first prog 00000000000000b1, last prog 00000000000000b2"
POST = "pass 1600x900 r11g11b10f, 1-4 draws, no clear, first prog 00000000000000c1, last prog 00000000000000c1"
HALF = "pass 800x450 rgba16f, 5-32 draws, no clear, viewport 65% x 65%, first prog 00000000000000d1, last prog 00000000000000d2"
CLEAR = "pass 1600x900 rgba8, 0 draws, 2+ clears, first prog 0000000000000000, last prog 0000000000000000"
MIP = "pass 400x225 rgba16f mip2, 1-4 draws, no clear, first prog 00000000000000e1, last prog 00000000000000e1"
TAAU = "dispatch upscale stand-in (TAA upscale) -> 1920x1080 r11g11b10f prog fd029a317a9a4b94"
BLIT = "xfer blit linear texture->texture rgba16f 1600x900 -> rgba8 1920x1080 (with its barriers)"
WIN = "window present 1920x1080 -> 1920x1080 window 1920x1080 (scale pass + blit)"


def block(secs, presents, rows, frame=None, other=(0, 0.0, 0.0), extra=()):
    """the lines of one block; rows: (kind, ms, pct, x, pos, label)"""
    m = sum(r[1] for r in rows if r[0] == "m")
    u = sum(r[1] for r in rows if r[0] == "u")
    w = sum(r[1] for r in rows if r[0] == "w")
    frame = frame if frame is not None else m + u + w
    out = [R + "over %.1f s, %d presents: a frame %.2f ms timed (m %.2f in 4.0 command buffers, u %.2f in 2.0, w %.2f), %.2f ms "
               "of it in named spans; spans add up to more than an untimed frame (each timestamp waits for the work before it)"
               % (secs, presents, frame, m, u, w, m + u + w)]
    kinds = {}
    for k, ms, pct, x, pos, label in rows:
        key = (k, label.split(" ", 1)[0])
        kinds[key] = kinds.get(key, 0.0) + ms
    for (k, nm), ms in kinds.items():
        out.append(R + "kind %s %s %.3f ms %.1f%% 1.0 spans 1.0 items 0.00 MB" % (k, nm, ms, 100 * ms / frame))
    for i, (k, ms, pct, x, pos, label) in enumerate(sorted(rows, key=lambda r: -r[1])):
        out.append(R + "#%d %s %.3f ms %.1f%% x%.2f @%s %.1f us %.1f items %.2f MB | %s" % (
            i + 1, k, ms, pct, x, pos, ms * 1000 / x, 10.0, 0.0, label))
    if other[0]:
        out.append(R + "the other %d labels %.3f ms %.1f%%" % other)
    out += list(extra)
    out.append(R + "end")
    return out


def frame_rows(scale=1.0):
    return [("m", 10.0 * scale, 40.0, 1.0, "3", SCENE), ("m", 4.0, 16.0, 1.0, "1", SHADOW), ("m", 2.0, 8.0, 3.0, "9", POST),
            ("m", 1.0, 4.0, 1.0, "6", HALF), ("m", 0.5, 2.0, 1.0, "2", CLEAR), ("m", 0.4, 1.6, 2.0, "11", MIP),
            ("m", 1.5, 6.0, 1.0, "12", TAAU), ("m", 0.8, 3.2, 1.0, "13", BLIT), ("u", 1.2, 4.8, 1.0, "0",
                                                                                     "msync copies (CPU pages live from guest memory -> mirror)"),
            ("w", 2.0, 8.0, 1.0, "end", WIN), ("m", 0.3, 1.2, 40.0, "5", "barrier (pass start)")]


def log_lines():
    lines = ["[hos MainThread] boot", "[hos x] HUB"]                                         # lines 1, 2
    lines += block(10.0, 600, frame_rows(0.5))                                               # the hub: lines 3..
    lines += ["[hos x] PHASE I"]
    lines += block(10.0, 300, frame_rows(1.0))
    lines += block(10.0, 100, frame_rows(1.0)[1:], other=(3, 0.6, 2.4),                     # (SCENE past the top 40 here)
                   extra=[R + "prog 1.000 ms 2.0 runs 30.0 draws prog 00000000000000a1", R + "7 spans not timed (a ...)"])
    lines += ["[hos x] PHASE END"]
    lines += block(10.0, 50, frame_rows(9.0))
    lines += [R + "over 10.0 s, 1 presents: a frame 1.00 ms timed (m 1.00 in 1.0 command buffers, u 0.00 in 0.0, w 0.00), "
                  "1.00 ms of it in named spans"]                                             # (cut short: no end line)
    return lines


class GpuPassesRead(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.log = os.path.join(self.dir, "game.log")
        with open(self.log, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(log_lines()) + "\n")

    def tearDown(self):
        shutil.rmtree(self.dir)

    def test_parse(self):
        b = g.parse_blocks(self.log)
        self.assertEqual(len(b), 4)   # (the block without its end line is left out)
        self.assertEqual([x["presents"] for x in b], [600, 300, 100, 50])
        self.assertEqual(b[1]["rows"][0]["label"], SCENE)
        self.assertEqual(b[2]["other"], (3, 0.6, 2.4))
        self.assertEqual(b[2]["dropped"], 7)
        self.assertEqual(b[2]["progs"][0]["label"], "prog 00000000000000a1")
        self.assertIsNone(next(r for r in b[1]["rows"] if r["kind"] == "w")["pos"])
        self.assertEqual({k["kind"] for k in b[1]["kinds"]}, {"m", "u", "w"})

    def test_stretch(self):
        start, stop = g.start_of("PHASE I"), g.start_of("PHASE END")
        b = g.parse_blocks(self.log, start, stop)
        self.assertEqual([x["presents"] for x in b], [300, 100])
        line = next(i for i, l in enumerate(log_lines(), 1) if "PHASE I" in l)
        self.assertEqual([x["presents"] for x in g.parse_blocks(self.log, g.start_of(str(line)))], [300, 100, 50])

    def test_means_weighted_by_presents(self):
        a = g.aggregate(g.parse_blocks(self.log, g.start_of("PHASE I"), g.start_of("PHASE END")))
        self.assertEqual(a["presents"], 400)
        # SCENE 10 ms in 300 presents, absent (past the top 40) in 100: 7.5 ms a frame over the 400
        self.assertAlmostEqual(a["rows"][("m", SCENE)]["ms"], 7.5)
        self.assertAlmostEqual(a["rows"][("m", SHADOW)]["ms"], 4.0)
        self.assertAlmostEqual(a["rows"][("m", POST)]["us"], 2000 / 3, places=3)
        self.assertAlmostEqual(a["rows"][("m", POST)]["pos"], 9.0)
        self.assertIsNone(a["rows"][("w", WIN)]["pos"])
        self.assertAlmostEqual(a["other"], 0.15)
        self.assertEqual(a["dropped"], 7)

    def test_groups(self):
        a = g.aggregate(g.parse_blocks(self.log))
        got = {label: e["group"] for (_, label), e in a["rows"].items()}
        self.assertEqual(got[SCENE], "scene pass")
        self.assertEqual(got[SHADOW], "shadow map?")
        self.assertEqual(got[POST], "post / full-screen pass?")
        self.assertEqual(got[HALF], "reduced-size pass")
        self.assertEqual(got[CLEAR], "clear-only pass")
        self.assertEqual(got[MIP], "mip chain / downsample?")
        self.assertEqual(got[TAAU], "upscale stand-in")
        self.assertEqual(got[BLIT], "copy / convert / resolve")
        self.assertEqual(got[WIN], "window present")
        self.assertEqual(got["barrier (pass start)"], "barriers")
        self.assertEqual(got["msync copies (CPU pages live from guest memory -> mirror)"], "uploads")
        s = g.shape(HALF)
        self.assertEqual((s["w"], s["h"], s["colors"], s["depth"], s["vp"]), (800, 450, ["rgba16f"], None, (65, 65)))
        s = g.shape(SCENE)
        self.assertEqual((s["colors"], s["depth"], s["draws"], s["clears"]), (["rgba16f", "rgba8", "rg16f"], "d32s8", ">256", "1 clear"))
        s = g.shape("pass 1024x1024 depth d32 x4 layer3, 5-32 draws, no clear, first prog 1, last prog 2")
        self.assertEqual((s["colors"], s["depth"], s["samples"], s["layer"]), ([], "d32", 4, 3))
        self.assertEqual(g.group_of("m", "dispatch 60x34x1 prog 0000000000000001"), "compute")
        self.assertEqual(g.group_of("m", "xfer clear texture rgba8 1600x900 (with its barriers)"), "clear (texture)")
        self.assertEqual(g.group_of("m", "wb copies (mirror -> guest memory, with its two barriers)"), "memory sync / buffers")

    def test_cli(self):
        r = subprocess.run([sys.executable, SCRIPT, self.log, "--from", "PHASE I", "--to", "PHASE END", "--order", "--blocks",
                            "--top", "5"], capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("run: 2 blocks, 400 presents", r.stdout)
        top = r.stdout.split("labels that took the most", 1)[1].splitlines()[1]
        self.assertIn(SCENE, top)
        order = r.stdout.split("the frame in order", 1)[1].splitlines()[1:4]
        self.assertIn("msync", order[0])
        self.assertIn(SHADOW, order[1])
        base = os.path.join(self.dir, "base.log")
        with open(base, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(["[hos x] PHASE I"] + block(10.0, 300, frame_rows(0.2)) + ["[hos x] PHASE END"]) + "\n")
        r = subprocess.run([sys.executable, SCRIPT, self.log, "--from", "PHASE I", "--to", "PHASE END", "--base", base],
                           capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(r.returncode, 0, r.stderr)
        tail = r.stdout.split("run against base", 1)[1].splitlines()
        self.assertIn("scene pass", tail[1])   # (the group that changed most first)
        r = subprocess.run([sys.executable, SCRIPT, self.log, "--from", "HUB", "--skip", "1", "--count", "2"],
                           capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("run: 2 blocks, 400 presents", r.stdout)   # (the hub's block left out, the last one not taken)
        r = subprocess.run([sys.executable, SCRIPT, self.log, "--from", "NOT THERE"], capture_output=True, text=True,
                           encoding="utf-8")
        self.assertNotEqual(r.returncode, 0)


if __name__ == "__main__":
    unittest.main()
