"""scripts/win/ab_run.py routes without the game, on hand-written logs: `route --scan` (route_scan) puts each step of
bot_match_trace_free.route and casual_match.route on the right line and skips the decoys (a GetProcAddress line that
names SetDepthBounds, saves before the match, renderer windows before the intermission), and a log that ends early
stalls at the right step; the live driver (drive_route) records l_r_<step> (a check: its marker line; a press: the
lines read when it pressed) and writes them into route.log, which route_lines reads back (else it scans game.log);
--from r_<step> (start_of / start_at) and metrics() from a line; a bare `standin` line loads.

    python -m unittest tests.test_ab_run_routes   (no game, no build; a few seconds for the live driver)
"""
import argparse
import os
import shutil
import sys
import tempfile
import threading
import time
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
import ab_run  # noqa: E402

ROUTES = os.path.join(REPO, "scripts", "win", "routes")


def vk(presents, draws, fps=60.0):
    return ("[hos GXRenderThread] vk: %d presents, %.1f fps; a frame: %d draws (0 skipped), 0 dispatches, 4 passes, "
            "10 submits, GPU-bound wait 0.0 ms; 0 pipelines (0 ms)" % (presents, fps, draws))


def vi(frames, fps, secs=5.0):
    return "[hos GXRenderThread] vi: %d frames presented (%.1f fps over the last %.1f s, interval 1)" % (frames, fps, secs)


def hid(at, press):
    return "[hos MainThread] hid: live input at %.1f s: 1 presses (%s)" % (at, press)


SAVE = "[hos SLSession] fs: mounted save: -> <user>\\save\\0001"

# (line, step it should be, or None) in the order of a Bot Match run (lines as in H1's 20261205_170250Z)
OFFLINE = [
    (SAVE, None),                                          # (the boot's save: before the hub, not mload)
    (vk(120, 0), None),
    (vi(300, 60.0), None),
    ("[hos EzWork_Audio4] codec: queued decode 535 bytes -> 960 samples", None),
    ("[hos EzWork_Audio4] codec: queued decode 286 bytes -> 960 samples", None),
    (hid(39.0, "0:A"), "title"),
    ("[hos nn_ssl] ssl: handshake with-cert-buffer host=phx-a.example", None),
    ("[hos nn_ssl] ssl: handshake with-cert-buffer host=phx-b.example", None),
    (hid(71.3, "0:A"), "cont"),
    ("[hos MainThread] nvnDeviceGetProcAddress('nvnCommandBufferSetDepthBounds') -> 0x6001e10", None),   # (names SetDepthBounds: not the hub's marker)
    (SAVE, None),                                          # (the hub's arrival save)
    ("[hos GXWorker:1] nvn: SetDepthBounds [7.99258e-05, 1]: no depth bounds test", None),
    (hid(119.1, "0:MINUS"), None),
    (hid(123.1, "0:R"), None),
    (hid(127.2, "0:R"), None),
    (hid(131.2, "0:UP"), None),
    (hid(135.3, "0:UP"), None),
    (hid(143.3, "0:A"), "hub"),
    (vi(300, 60.0), None),
    (hid(178.4, "0:A"), "play"),
    (SAVE, "mload"),
    (vk(9000, 3), None),                                   # (a few draws before the intermission: not imap)
    (SAVE, "inter"),
    (vk(10800, 210), None),
    (vk(10920, 0), None),                                  # (nothing drawn: not the map)
    (vk(11040, 4), "imap"),
    (vk(11160, 4), None),
    (vi(300, 60.0), None),
    (vk(11280, 24), "pload"),
    (vk(11400, 161, 25.4), None),
    (vk(11520, 1420, 19.6), "go"),
    (vk(11640, 2100, 29.0), None),
]

# casual_match.route: the Host's message lines (164921Z's order)
CASUAL = [
    ("[hos EzWork_Audio4] codec: queued decode 535 bytes -> 960 samples", None),
    (hid(40.0, "0:A"), "title"),
    ("[hos nn_ssl] ssl: handshake with-cert-buffer host=phx-a.example", None),
    (hid(75.0, "0:A"), "cont"),
    ("[hos GXWorker:1] nvn: SetDepthBounds [7.99258e-05, 1]: no depth bounds test", None),
    (hid(120.0, "0:MINUS"), None),
    (hid(128.0, "0:Y"), "hub"),
    ("[hos x] Dusk host: Host -> game type=0x51 size=27 data=21f4", None),   # (a decoy: before join)
    ("[hos x] Dusk host: game -> Host type=0x32 size=8 data=01", "join"),
    ("[hos x] Dusk host: Host -> game type=0x73 size=4 data=00", "mload"),
    ("[hos x] Dusk host: game -> Host type=0xc2 size=1 data=00 (map 1)", "inter"),
    ("[hos x] Dusk host: Host -> game type=0x51 size=27 data=21f4", "pload"),
    ("[hos x] Dusk host: game -> Host type=0x47 size=4 data=00000000 (go)", "go"),
]


def write_log(folder, rows):
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, "game.log")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("".join(line + "\n" for line, _ in rows))
    return path


def expected(rows):
    return {step: no for no, (_, step) in enumerate(rows, 1) if step}


class RouteFiles(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ab_route_")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_trace_free_has_the_casual_names(self):
        free = ab_run.load_route(os.path.join(ROUTES, "bot_match_trace_free.route"))
        casual = ab_run.load_route(os.path.join(ROUTES, "casual_match.route"))
        names = [s["name"] for s in free["steps"]]
        for n in ("title", "cont", "hub", "mload", "inter", "pload", "go"):
            self.assertIn(n, names)
        self.assertEqual([n for n in names if n in {s["name"] for s in casual["steps"]}],
                         ["title", "cont", "hub", "mload", "inter", "pload", "go"])
        self.assertEqual(free["standin"], [])                 # (a bare `standin` line: no Host)
        self.assertIn("HOS_DUSK_FULLMAP=2", free["env"])

    def test_scan_offline(self):
        route = ab_run.load_route(os.path.join(ROUTES, "bot_match_trace_free.route"))
        r = ab_run.route_scan(route, write_log(self.tmp, OFFLINE))
        self.assertEqual(r["route"], "done")
        self.assertEqual(r["lines"], expected(OFFLINE))
        self.assertEqual(r["vi"]["title"], 5.0)
        self.assertEqual(r["vi"]["go"], 15.0)

    def test_scan_offline_stalls_where_the_log_ends(self):
        route = ab_run.load_route(os.path.join(ROUTES, "bot_match_trace_free.route"))
        cut = [row for row in OFFLINE if row[1] != "go"][:-1]      # (the load, then a crash: no 500+ window)
        r = ab_run.route_scan(route, write_log(self.tmp, cut))
        self.assertTrue(r["route"].startswith("stalled at go"), r["route"])
        self.assertNotIn("go", r["lines"])
        self.assertEqual(r["lines"]["pload"], expected(OFFLINE)["pload"])

    def test_scan_press_needs_its_hid_line(self):
        route = ab_run.load_route(os.path.join(ROUTES, "bot_match_trace_free.route"))
        rows = [row for row in OFFLINE if row[1] not in ("hub", "play")]   # (no A after the hub: the menu never came)
        r = ab_run.route_scan(route, write_log(self.tmp, rows))
        self.assertTrue(r["route"].startswith("stalled at hub (no `hid: live` line"), r["route"])

    def test_scan_casual(self):
        route = ab_run.load_route(os.path.join(ROUTES, "casual_match.route"))
        r = ab_run.route_scan(route, write_log(self.tmp, CASUAL))
        self.assertEqual(r["route"], "done")
        self.assertEqual(r["lines"], expected(CASUAL))

    def test_last_press(self):
        self.assertEqual(ab_run.last_press("0:MINUS,5:R,9:R,13:UP,17:UP,25:A"), "A")
        self.assertEqual(ab_run.last_press("0:A+B/300"), "A+B")
        self.assertEqual(ab_run.last_press("!shots 5000"), "!shots")


class FromRouteStep(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ab_from_")
        self.route = os.path.join(ROUTES, "bot_match_trace_free.route")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def args(self, start):
        return argparse.Namespace(start=start, route=self.route, mark=[], span=[])

    def test_start_of(self):
        self.assertEqual(ab_run.start_of(self.args("r_go")), ("route", "go"))
        with self.assertRaises(SystemExit):
            ab_run.start_of(self.args("r_nosuch"))
        with self.assertRaises(SystemExit):
            ab_run.start_of(argparse.Namespace(start="r_go", route=None, mark=[], span=[]))
        rx, n = ab_run.start_of(self.args("vk: GPU time"))
        self.assertEqual((rx.pattern, n), ("vk: GPU time", 1))

    def test_start_at(self):
        folder = os.path.join(self.tmp, "run")
        write_log(folder, OFFLINE)
        a = self.args("r_go")
        self.assertEqual(ab_run.start_at(a, folder, {"l_r_go": 12}), ("line", 12))   # (the run's own record first)
        self.assertEqual(ab_run.start_at(a, folder), ("line", expected(OFFLINE)["go"]))   # (no route.log: scanned)
        with open(os.path.join(folder, "route.log"), "w", encoding="utf-8") as f:
            f.write("   0.00 route x: 9 steps\n 300.10 go: marker (line 40): ...\n 300.10 go: check passed (line 40)\n")
        self.assertEqual(ab_run.start_at(a, folder), ("line", 40))
        self.assertEqual(ab_run.start_at(a, None), ("line", None))

    def test_metrics_from_a_line(self):
        log = write_log(self.tmp, [(vi(300, 60.0), None), ("[hos GXRenderThread] vk: GPU time 5.0 ms a frame", None),
                                   ("MARK", None),
                                   (vi(150, 30.0), None), ("[hos GXRenderThread] vk: GPU time 20.0 ms a frame", None),
                                   (vi(100, 20.0), None), ("[hos GXRenderThread] vk: GPU time 40.0 ms a frame", None)])
        r = ab_run.metrics(log, 0, ("line", 3))
        self.assertAlmostEqual(r["fps"], 25.0)
        self.assertAlmostEqual(r["gpu_ms"], 30.0)
        r = ab_run.metrics(log, 5, ("line", 3))                   # (the skip counts from the line)
        self.assertAlmostEqual(r["fps"], 20.0)
        self.assertAlmostEqual(r["gpu_ms"], 40.0)
        r = ab_run.metrics(log, 0, ("line", None))
        self.assertEqual((r["fps"], r["from"]), (None, "not reached"))
        r = ab_run.metrics(log, 0, None)
        self.assertAlmostEqual(r["fps"], 550.0 / 15.0)


class LiveDriver(unittest.TestCase):
    """drive_route on a game.log that grows as the game would answer the presses"""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ab_live_")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def wait_for(self, path, text, limit=10.0):
        end = time.time() + limit
        while time.time() < end:
            try:
                with open(path, encoding="utf-8") as f:
                    if text in f.read().split("\n"):
                        return
            except OSError:
                pass
            time.sleep(0.05)
        self.fail("no %r in %s" % (text, path))

    def test_lines_recorded(self):
        rpath = os.path.join(self.tmp, "t.route")
        with open(rpath, "w", encoding="utf-8") as f:
            f.write("step a after 'alpha' press '0:A'\nstep b after 'beta'\nstep c after 'gamma' press '0:B'\n"
                    "step d after 'delta'\n")
        route = ab_run.load_route(rpath)
        folder = os.path.join(self.tmp, "run")
        log = write_log(folder, [("start", None), ("alpha 1", None), ("noise", None)])
        stop, out = threading.Event(), {}
        th = threading.Thread(target=ab_run.drive_route, args=(route, None, set(), stop, out, folder, False),
                              daemon=True)
        th.start()
        try:
            live = os.path.join(folder, "live_input.txt")
            self.wait_for(live, "0:A")
            with open(log, "a", encoding="utf-8", newline="\n") as f:
                f.write("beta\ngamma\nnoise 2\n")              # (the check b, and c's marker in the same read)
            self.wait_for(live, "0:B")
            with open(log, "a", encoding="utf-8", newline="\n") as f:
                f.write("delta\n")
            th.join(10.0)
        finally:
            stop.set()
            th.join(5.0)
        self.assertEqual(out["route"], "done")
        got = {k[4:]: v for k, v in out.items() if k.startswith("l_r_")}
        # a: pressed with 3 lines read; b: its marker line; c: pressed with 6 lines read; d: its marker line
        self.assertEqual(got, {"a": 3, "b": 4, "c": 6, "d": 7})
        self.assertEqual(ab_run.route_lines(route, folder), got)           # (read back from route.log)


if __name__ == "__main__":
    unittest.main()
