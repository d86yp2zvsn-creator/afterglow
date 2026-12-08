"""scripts/win/audio_summary.py on hand-written game.log lines (no game run): the SUMMARY's sound line comes from the
whole run (host/nn_audio.c's first-sound and per-minute lines), not from the early 10 s line, which covers only the
silent boot. The lines are made from nn_audio.c's own format strings, so a change there that the parse misses fails
here.

    python -m unittest tests.test_audio_summary
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(REPO, "scripts", "win", "audio_summary.py")
sys.path.insert(0, os.path.dirname(SCRIPT))
import audio_summary  # noqa: E402


def c_formats():
    """nn_audio.c's hos_log format strings that start with "audio: " (adjacent literals joined)"""
    src = open(os.path.join(REPO, "host", "nn_audio.c"), encoding="utf-8").read()
    out = []
    for m in re.finditer(r'hos_log\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)', src):
        fmt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
        if fmt.startswith("audio: "):
            out.append(fmt)
    return out


FORMATS = c_formats()


def line(key, *args, thread="EzWork_Audio3"):
    """a game.log line from the nn_audio.c format that contains key, filled with args"""
    fmts = [f for f in FORMATS if key in f]
    assert len(fmts) == 1, (key, fmts)
    fmt = fmts[0].replace("%lld", "%d").replace("%llu", "%d").replace("%u", "%d")
    return "[hos %s] %s" % (thread, fmt % args)


DEVICE = line("output on", "the default device", 5)
SILENT_EARLY = line("blocks played in the first 10 s", 1001, 0, " (the game sent silence)", thread="host")
NO_DEVICE = line("blocks played in the first 10 s", 0, 0, " (the device takes nothing)", thread="host")


def first(present, seconds, peak=812):
    return line("first sound at", present, seconds, peak)


def minute(n, peak, nonzero, present):
    return line("minute %u of output", n, peak, nonzero, present)


class Formats(unittest.TestCase):
    def test_the_c_side_has_the_four_lines(self):
        for key in ("output on", "blocks played in the first 10 s", "first sound at", "minute %u of output"):
            self.assertEqual(len([f for f in FORMATS if key in f]), 1, key)


class WholeRun(unittest.TestCase):
    def test_sound_after_a_silent_boot_is_not_a_silent_game(self):
        # (170250Z's shape: the 10 s line says silence, the music starts ~35 s in)
        lines = [DEVICE, SILENT_EARLY, first(2104, 35.2), minute(1, 7195, 41.0, 3530), minute(2, 24008, 99.6, 7130)]
        info = audio_summary.parse(lines)
        self.assertEqual(info["device"], "the default device (5 devices)")
        self.assertEqual(info["early"], (1001, 0))
        self.assertEqual(info["first"], (2104, 35.2, 812))
        self.assertEqual(info["minutes"], [(1, 7195, 41.0, 3530), (2, 24008, 99.6, 7130)])
        t = audio_summary.text(info)
        self.assertNotIn("WARNING", t)
        self.assertNotIn("silence", t)
        self.assertIn("the device took 1001 blocks in the first 10 s", t)
        self.assertIn("sound from vi present 2104 (35.2 s of output in)", t)
        self.assertIn("sound in 2 of 2 minutes of output, loudest 24008 of 32767", t)

    def test_a_whole_run_of_silence_warns(self):
        lines = [DEVICE, SILENT_EARLY] + [minute(n, 0, 0.0, n * 3600) for n in range(1, 19)]
        t = audio_summary.text(audio_summary.parse(lines))
        self.assertIn("WARNING: no sound in the whole run (18 minutes of output", t)

    def test_minutes_that_go_silent_after_the_first_sound_are_named(self):
        lines = [DEVICE, SILENT_EARLY, first(2104, 35.2), minute(1, 7195, 41.0, 3530), minute(2, 0, 0.0, 7130),
                 minute(3, 0, 0.0, 10730), minute(4, 512, 90.0, 14330)]
        t = audio_summary.text(audio_summary.parse(lines))
        self.assertIn("sound in 2 of 4 minutes", t)
        self.assertIn("silent after the first sound: minutes 2, 3", t)

    def test_a_silent_minute_before_the_first_sound_is_not_named(self):
        lines = [DEVICE, first(9000, 75.0), minute(1, 0, 0.0, 3600), minute(2, 900, 60.0, 7200)]
        t = audio_summary.text(audio_summary.parse(lines))
        self.assertIn("sound in 1 of 2 minutes", t)
        self.assertNotIn("silent after", t)

    def test_a_deaf_device_is_still_said(self):
        t = audio_summary.text(audio_summary.parse([DEVICE, NO_DEVICE, first(2104, 35.2), minute(1, 900, 50.0, 3600)]))
        self.assertIn("the device took 0 blocks in the first 10 s (it takes nothing)", t)
        self.assertIn("sound from vi present 2104", t)

    def test_an_older_build_or_a_short_run_is_not_called_silent(self):
        t = audio_summary.text(audio_summary.parse([DEVICE, SILENT_EARLY]))
        self.assertNotIn("WARNING", t)
        self.assertIn("whole run not known", t)

    def test_sound_already_in_the_first_10_s(self):
        early = line("blocks played in the first 10 s", 1000, 4096, "", thread="host")
        t = audio_summary.text(audio_summary.parse([DEVICE, early]))
        self.assertIn("sound in the first 10 s", t)

    def test_other_audio_lines_are_ignored(self):
        lines = ["[hos EzWork_Audio3] audio: WriteOutputStream(stream=0x1, frames=512, count=100)",
                 "[hos EzWork_Audio3] audio: OpenOutputStream(stream=0x1, event=0x2, format={5,2,48000}, frames=2048, "
                 "1536)", DEVICE, first(10, 1.0), minute(1, 5, 1.0, 60)]
        info = audio_summary.parse(lines)
        self.assertEqual(len(info["minutes"]), 1)
        self.assertEqual(info["first"][0], 10)


class Files(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="audio_summary_")

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def write(self, lines):
        path = os.path.join(self.dir, "game.log")
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(["[hos host] afterglow test", "[hos GXRenderThread] vi: 303 frames presented"] + lines)
                    + "\n")
        return path

    def test_summarize_reads_a_log(self):
        path = self.write([DEVICE, SILENT_EARLY, first(2104, 35.2), minute(1, 7195, 41.0, 3530)])
        self.assertIn("sound from vi present 2104", audio_summary.summarize(path))

    def test_no_audio_line_and_no_log(self):
        self.assertEqual(audio_summary.summarize(self.write([])), "no audio line")
        self.assertEqual(audio_summary.summarize(os.path.join(self.dir, "missing.log")), "no game.log")

    def test_the_command_line_takes_a_run_folder(self):
        self.write([DEVICE, SILENT_EARLY] + [minute(n, 0, 0.0, n * 3600) for n in range(1, 3)])
        r = subprocess.run([sys.executable, SCRIPT, self.dir], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("WARNING: no sound in the whole run (2 minutes of output", r.stdout)


if __name__ == "__main__":
    unittest.main()
