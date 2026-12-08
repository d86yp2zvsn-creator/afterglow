"""scripts/win/parity_read.py on hand-written logs (no game run): the side from the line format (port / Lichii), peers,
the delay and realtime modes, replica hold / snap, the frame rate (fps10, else the 5 s lines), own 0x02 sends and the
received new stamps, and the verdict: peers=0 is "NO REMOTE: not proven" (never PASS, with or without a reference), a
side like the reference is PASS, worse hold / snap, another mode or no received 0x02 is CHECK, no reference = NO VERDICT.

    python -m unittest tests.test_parity_read
"""
import contextlib
import io
import os
import shutil
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
import parity_read  # noqa: E402

L = "[ 100.000000] Core.ARM <Info> core/arm/dynarmic/dusk_client.cpp:1:F: "
P = "[hos MainThread] Plugin <Info> "


def lines(prefix, peers, hold, snap, fps=None, vi=None, own02=None, rx=300, mode=3, armed="auto", replica=True):
    out = [prefix + "Dusk delay: GAME PATCH armed (owner pass only): %s, 0x02 lateness p95 (10 s) + 25 ms" % armed,
           prefix + "Dusk realtime: ON mode %d - remote characters ..." % mode]
    for i in range(6):
        out.append(prefix + "Dusk delay: now=%.1f target=%.1f late_p95=%s peers=%d n=%d mode=%s margin=25 G-R=66.7" %
                   (100 + i, 100 + i, "90" if peers else "-", peers, 300 if peers else 0, armed))
        if peers and replica:
            out.append(prefix + "Dusk replica: id=7 frames=600 hold=%d (%.1f%%) snap=%d (%.1f%%) count p50=4 max=6 lag p50=0 "
                                "p95=0 ms" % (hold, hold / 6.0, snap, snap / 6.0))
            out.append(prefix + "Dusk replica: id=8 frames=20 hold=20 (100.0%) snap=5 (25.0%) count p50=0 max=0 lag p50=0 "
                                "p95=0 ms")   # (too few frames: left out)
            out.append(prefix + "Dusk late: peer=entry 0x1 slot 1 id 7 type=02 gap n=%d p50=33 p95=40 max=60 over67=0 "
                                "sgap p50=33 p95=40 max=60" % rx)
            out.append(prefix + "Dusk late: peer=entry 0x1 slot 1 id 7 type=02 n=%d p50=50 p95=80 max=90 min=10 over67=3 "
                                "dup=0 bad=0" % rx)
        elif not peers:
            out.append(prefix + "Dusk replica: none: frames=600 mgr_ok=600 count=14 chr=600 remote_vt=0 replica_ok=0")
        if fps is not None:
            out.append(prefix + "Dusk fps10: fps=%.1f frame_ms_avg=1.00 (= 1.0 presents/s) 1%%_low=1.0 fps (p99 1.00 ms) "
                                "worst_ms=1.0 speed=100%% frames=1 window=10.0 s" % (fps + i))
        if vi is not None:
            out.append("[hos GXRenderThread] vi: 300 frames presented (%.1f fps over the last 5.0 s, interval 1)" % vi)
        if own02 is not None:
            out.append(prefix + "Dusk echo: sends (10.0 s; own key 0x5; entry -> peer vip NOT mapped): 02 key=0x1 slot=1 "
                                "n=%d; 02 key=0x5 slot=255 n=%d OWN KEY; 00 key=0x5 slot=255 n=250 OWN KEY" % (own02, own02))
    return out


class ParityRead(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="parity_read_")

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def write(self, name, text_lines, folder=False):
        if folder:
            d = os.path.join(self.dir, name)
            os.makedirs(d)
            path = os.path.join(d, "game.log")
        else:
            path = os.path.join(self.dir, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write("\n".join(text_lines) + "\n")
        return os.path.dirname(path) if folder else path

    def run_reader(self, *args):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = parity_read.main(list(args))
        return code, buf.getvalue()

    def ref(self):
        return self.write("ref.log", lines(L, 3, 60, 6, fps=119, own02=600))

    def test_sides_and_numbers(self):
        s = parity_read.read(self.ref())
        self.assertEqual(s["side"], "lichii")
        self.assertEqual((s["peers_max"], s["peer_windows"], s["realtime"], s["armed"]), (3, 6, 3, "auto"))
        self.assertAlmostEqual(s["hold_pct"], 10.0)
        self.assertAlmostEqual(s["snap_pct"], 1.0)
        self.assertEqual(s["rep_windows"], 6)   # (the 20-frame windows left out)
        self.assertAlmostEqual(parity_read.med(s["own02"]), 60.0)
        self.assertAlmostEqual(s["rx_rate"], 30.0)
        self.assertEqual(s["fps_src"], "fps10")
        port = parity_read.read(self.write("run1", lines(P, 1, 60, 6, vi=60.2), folder=True) + "/game.log")
        self.assertEqual(port["side"], "port")
        self.assertEqual(port["fps_src"], "vi 5 s")
        self.assertAlmostEqual(parity_read.med(port["fps5"]), 60.2)

    def test_no_remote_is_never_pass(self):
        run = self.write("run0", lines(P, 0, 0, 0, vi=60.0), folder=True)
        for args in ([run], [run, "--ref", self.ref()]):
            code, out = self.run_reader(*args)
            self.assertIn("VERDICT: NO REMOTE: not proven", out)
            self.assertNotIn("VERDICT: PASS", out)
            self.assertEqual(code, 1)

    def test_no_delay_lines_is_not_proven(self):
        code, out = self.run_reader(self.write("old.log", [L + "Dusk fps: avg=60.0 min=60.0 max=60.0"]), "--ref",
                                    self.ref())
        self.assertIn("VERDICT: NO DELAY LINES: not proven", out)
        self.assertEqual(code, 1)

    def test_pass_like_the_reference(self):
        run = self.write("run2", lines(P, 1, 66, 9, fps=230), folder=True)
        code, out = self.run_reader(run, "--ref", self.ref())
        self.assertIn("VERDICT: PASS", out)
        self.assertEqual(code, 0)
        self.assertNotIn("0x5", out)   # (keys are not printed)

    def test_check_cases(self):
        ref = self.ref()
        cases = [
            (lines(P, 1, 180, 6, fps=60), "hold 30.0 % > the reference's 10.0 % + 10"),
            (lines(P, 1, 60, 30, fps=60), "snap 5.0 % > the reference's 1.0 % + 3"),
            (lines(P, 1, 60, 6, fps=60, mode=2), "realtime mode 2, the reference's 3"),
            (lines(P, 1, 60, 6, fps=60, armed="fixed"), "delay mode fixed, the reference's auto"),
            (lines(P, 1, 60, 6, fps=60, rx=100), "received 0x02 new stamps 10.0 a second, not about 30"),
            (lines(P, 1, 60, 6, fps=60, replica=False), "no replica window"),
        ]
        for i, (text, why) in enumerate(cases):
            code, out = self.run_reader(self.write("c%d" % i, text, folder=True), "--ref", ref)
            self.assertIn("VERDICT: CHECK", out, why)
            self.assertIn(why, out)
            self.assertEqual(code, 1)

    def test_no_reference_no_verdict_and_two_sides(self):
        a = self.write("a", lines(P, 1, 60, 6, fps=200), folder=True)
        b = self.write("b.log", lines(L, 1, 70, 7, fps=120))
        code, out = self.run_reader(a, b)
        self.assertEqual(out.count("VERDICT: NO VERDICT"), 2)
        self.assertIn("== the two sides: hold 10.0 / 11.7 %", out)
        self.assertIn("own 0x02 sends: not logged", out)


if __name__ == "__main__":
    unittest.main()
