"""host/posix/win32_posix.c ReadFile into an unmapped buffer fails with errno EFAULT and GetLastError 87, which is why
host/nn_fs.c read_at logs the raw errno. Builds tests/readfile_errno_test.c against win32_posix.c.

    python3 -m unittest tests.test_readfile_errno   (needs clang; Linux)
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class TestReadFileErrno(unittest.TestCase):
    def test_efault(self):
        clang = shutil.which("clang")
        if not clang or not sys.platform.startswith("linux"):
            self.skipTest("needs clang on Linux")
        posix = os.path.join(REPO, "host", "posix")
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, "readfile_errno_test")
            subprocess.run([clang, "-O1", "-w", "-I" + posix, os.path.join(REPO, "tests", "readfile_errno_test.c"),
                            os.path.join(posix, "win32_posix.c"), "-o", exe, "-lpthread", "-ldl", "-lm"], check=True)
            r = subprocess.run([exe, os.path.abspath(__file__)], capture_output=True, text=True)
            print(r.stdout)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("all ok", r.stdout)


if __name__ == "__main__":
    unittest.main()
