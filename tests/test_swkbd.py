"""Unit tests for host/swkbd_text.h's UTF-16 <-> UTF-8 helpers and buffer cap.

    python3 -m unittest tests.test_swkbd   (needs clang; on Windows inside scripts/win_env.cmd)

The C test is standalone: it includes only host/swkbd_text.h, with no HLE, GP or GDI fakes. It is
compiled with -Wall -Wextra -Werror, and with ASan/UBSan when the compiler supports them.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TEST_C = os.path.join(REPO, "tests", "swkbd_test.c")
HOST = os.path.join(REPO, "host")


def _compiler():
    for name in (os.environ.get("CC"), "clang"):
        if name:
            found = shutil.which(name)
            if found:
                return found
    return None


def _run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


class TestSwkbdText(unittest.TestCase):
    def test_swkbd_text(self):
        cc = _compiler()
        if not cc:
            self.skipTest("no clang on PATH (set CC)")
        sanitize = ["-fsanitize=address,undefined"]
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "swkbd_test.exe" if os.name == "nt" else "swkbd_test")
            probe_c = os.path.join(d, "sanitize_probe.c")
            probe_exe = os.path.join(d, "sanitize_probe.exe" if os.name == "nt" else "sanitize_probe")
            with open(probe_c, "w", encoding="utf-8", newline="\n") as f:
                f.write("int main(void) { return 0; }\n")
            probe = _run([cc, "-std=c11"] + sanitize + [probe_c, "-o", probe_exe])
            flags = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", HOST, TEST_C, "-o", exe]
            if probe.returncode == 0:
                flags += sanitize
            build = _run(flags)
            self.assertEqual(build.returncode, 0, "compile failed:\n" + build.stdout + build.stderr)
            run = _run([exe])
            print(run.stdout.strip())
            print("swkbd_text: sanitizers %s" % ("on" if probe.returncode == 0 else "unavailable; fallback without"))
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
