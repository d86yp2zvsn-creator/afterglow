"""scripts/win/headless_run.py --no-input-guard (the converter warm-up on a tester's PC), without the game: the switch is
off by default, with it watch() skips only the keyboard / mouse stop (the next guard still ends the run), the run log
line is there, and no runner in scripts/ or tools/ passes it except the warm-up (scripts/converter/warmup.py). On the
owner's PC the input guard is what protects the session: ab_run, prof_run, the bridge kits and the rehearsal never
pass it.

    python -m unittest tests.test_input_guard   (Windows; no game, no window, no process started)
"""
import os
import sys
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEADLESS = os.path.join(REPO, "scripts", "win", "headless_run.py")
FLAG, ATTR = "--no-input-guard", "no_input_guard"
LOG_LINE = "input guard off (converter warm-up on a tester's PC)"
ALLOWED = {os.path.normpath(p) for p in ("scripts/win/headless_run.py",      # (the switch itself)
                                         "scripts/converter/warmup.py")}     # (H7's warm-up, a tester's PC only)
TEXT = (".py", ".cmd", ".bat", ".ps1", ".sh", ".route", ".txt", ".json", ".cpp", ".h")

if os.name == "nt":
    sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
    import headless_run as hr  # noqa: E402


class Stop(Exception):
    pass


@unittest.skipUnless(os.name == "nt", "headless_run.py is Windows only")
class Switch(unittest.TestCase):
    def parsed(self, *argv):
        """main()'s parser: preconditions() is replaced so nothing is checked or started"""
        seen = {}

        def capture(args, own_pid=None):
            seen["args"] = args
            raise Stop()
        old_pre, old_argv = hr.preconditions, sys.argv
        hr.preconditions, sys.argv = capture, ["headless_run.py"] + list(argv)
        try:
            with self.assertRaises(Stop):
                hr.main()
        finally:
            hr.preconditions, sys.argv = old_pre, old_argv
        return seen["args"]

    def test_default_off(self):
        self.assertFalse(getattr(self.parsed("--check"), ATTR))
        self.assertTrue(getattr(self.parsed("--check", FLAG), ATTR))

    def watch_reason(self, guard_off):
        class Fake:
            pass
        run, args, pi = Fake(), Fake(), Fake()
        args.no_input_guard, pi.hProcess, pi.dwProcessId = guard_off, None, 1
        run.args, run.pi, run.t0, run.input_tick = args, pi, 0.0, 4
        saved = hr.WaitForSingleObject, hr.last_input_tick, hr.emulators_running
        hr.WaitForSingleObject = lambda h, ms: 0x102          # (WAIT_TIMEOUT: the game runs on)
        hr.last_input_tick = lambda: 5                        # (the user pressed something since the start)
        hr.emulators_running = lambda own_pid=None: ["fake_emulator.exe"]   # (the next guard in watch())
        try:
            return hr.Run.watch(run)
        finally:
            hr.WaitForSingleObject, hr.last_input_tick, hr.emulators_running = saved

    def test_watch_skips_only_the_input_stop(self):
        self.assertEqual(self.watch_reason(False), "guard: keyboard or mouse input from the user")
        self.assertEqual(self.watch_reason(True), "guard: an emulator started: fake_emulator.exe")

    def test_log_line(self):
        with open(HEADLESS, encoding="utf-8") as f:
            src = f.read()
        self.assertIn('if a.no_input_guard:\n            self.log("%s")' % LOG_LINE, src)


class Runners(unittest.TestCase):
    def test_no_runner_passes_it(self):
        hits = []
        for top in ("scripts", "tools"):
            for d, dirs, files in os.walk(os.path.join(REPO, top)):
                dirs[:] = [x for x in dirs if x not in ("__pycache__", ".git")]
                for n in files:
                    p = os.path.join(d, n)
                    rel = os.path.normpath(os.path.relpath(p, REPO))
                    if rel in ALLOWED or not n.lower().endswith(TEXT):
                        continue
                    with open(p, encoding="utf-8", errors="replace") as f:
                        s = f.read()
                    if FLAG in s or ATTR in s:
                        hits.append(rel)
        self.assertEqual(hits, [], "these pass --no-input-guard (only the tester-PC warm-up may)")


if __name__ == "__main__":
    unittest.main()
