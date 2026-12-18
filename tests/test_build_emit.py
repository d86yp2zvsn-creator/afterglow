"""Unit tests for build_emit.py's rebuild decision: .sha1 stamp versus a shipped prebuilt.

A writable checkout must rebuild when the stamp is missing (deleted, or a build
interrupted between clang and the stamp write), so a64emit.cpp/arm64_to_c.h
changes are never missed; a read-only packaged tree (the AppImage share) must
keep its shipped liba64emit.so. The compile step is stubbed, so no clang runs.
"""
import hashlib
import os
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "third_party", "a64-kit", "lift"))
import build_emit  # noqa: E402


class _Toolchain:
    """Stands in for third_party/a64-kit/tools/toolchain.py: builds a command line, finds no clang."""
    def find(self, tool, host=False):
        return tool

    def need(self, tool):
        return tool

    def native_target(self, host=False):
        return []

    def native_link(self, host=False):
        return []


class _Proc:
    """Stands in for the subprocess module: records the command and writes the "compiled" library."""
    def __init__(self, calls, out):
        self.calls, self.out = calls, out

    def run(self, cmd, check=False):
        self.calls.append(cmd)
        with open(self.out, "wb") as f:
            f.write(b"rebuilt")
        return 0


class TestBuildEmitStamp(unittest.TestCase):
    def setUp(self):
        self._saved = (build_emit.HERE, build_emit.OUT, build_emit.SRC, build_emit.toolchain,
                       build_emit.subprocess, build_emit._writable)
        self._env = os.environ.pop("AFTERGLOW_A64EMIT", None)
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = self._tmp.name
        self.out = os.path.join(self.dir, "liba64emit.so")
        self.stamp = self.out + ".sha1"
        self.src = os.path.join(self.dir, "a64emit.cpp")
        with open(self.src, "w") as f:
            f.write("// v1\n")
        self.key = hashlib.sha1(b"// v1\n").hexdigest()
        self.calls = []
        build_emit.HERE = self.dir
        build_emit.OUT = self.out
        build_emit.SRC = [self.src]
        build_emit.toolchain = _Toolchain()
        build_emit.subprocess = _Proc(self.calls, self.out)

    def tearDown(self):
        (build_emit.HERE, build_emit.OUT, build_emit.SRC, build_emit.toolchain,
         build_emit.subprocess, build_emit._writable) = self._saved
        if self._env is not None:
            os.environ["AFTERGLOW_A64EMIT"] = self._env
        self._tmp.cleanup()

    def _ship(self, data=b"shipped-prebuilt", stamp=None):
        with open(self.out, "wb") as f:
            f.write(data)
        if stamp is not None:
            with open(self.stamp, "w") as f:
                f.write(stamp)

    def _content(self):
        with open(self.out, "rb") as f:
            return f.read()

    def _stamped_key(self):
        with open(self.stamp) as f:
            return f.read().strip()

    def test_stamped_and_current_keeps_library(self):
        self._ship(stamp=self.key)
        self.assertEqual(build_emit.build(), self.out)
        self.assertEqual(self.calls, [])
        self.assertEqual(self._content(), b"shipped-prebuilt")

    def test_stale_stamp_rebuilds(self):
        self._ship(stamp="0" * 40)
        build_emit.build()
        self.assertEqual(len(self.calls), 1)
        self.assertEqual(self._content(), b"rebuilt")
        self.assertEqual(self._stamped_key(), self.key)

    def test_missing_stamp_in_writable_dir_rebuilds(self):
        # F7: a deleted stamp or an interrupted build must not leave the old lowering in use.
        self._ship()
        build_emit.build()
        self.assertEqual(len(self.calls), 1)
        self.assertEqual(self._content(), b"rebuilt")
        self.assertEqual(self._stamped_key(), self.key)

    def test_missing_stamp_in_read_only_dir_keeps_prebuilt(self):
        # the AppImage share tree: not writable, so use the shipped library and stamp nothing
        self._ship()
        build_emit._writable = lambda path: False
        self.assertEqual(build_emit.build(), self.out)
        self.assertEqual(self.calls, [])
        self.assertEqual(self._content(), b"shipped-prebuilt")
        self.assertFalse(os.path.exists(self.stamp))

    def test_force_rebuilds_with_a_current_stamp(self):
        self._ship(stamp=self.key)
        build_emit.build(force=True)
        self.assertEqual(len(self.calls), 1)
        self.assertEqual(self._content(), b"rebuilt")

    def test_override_env_is_used_as_is(self):
        self._ship()
        other = os.path.join(self.dir, "elsewhere.so")
        with open(other, "wb") as f:
            f.write(b"override")
        os.environ["AFTERGLOW_A64EMIT"] = other
        self.assertEqual(build_emit.build(), other)
        self.assertEqual(self.calls, [])

    @unittest.skipUnless(os.name == "posix" and os.geteuid() != 0, "a mode change needs a non-root POSIX user")
    def test_writable_follows_folder_mode(self):
        ro = os.path.join(self.dir, "share")
        os.mkdir(ro)
        self.assertTrue(build_emit._writable(ro))
        os.chmod(ro, 0o555)
        try:
            self.assertFalse(build_emit._writable(ro))
        finally:
            os.chmod(ro, 0o755)


if __name__ == "__main__":
    unittest.main()
