"""Unit test for make_bundle.place_launcher: the launcher (the window) and "Collect my logs.cmd" at a bundle's top.

A missing file stops the bundle before anything is placed; both files are copied (not hard-linked) so a later rebuild
cannot change a bundle already handed out; a second run refreshes an older copy.
"""
import contextlib
import io
import os
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts", "converter"))
import make_bundle  # noqa: E402

EXE, CMD = "Duskbloods PC.exe", "Collect my logs.cmd"


def put(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def read(path):
    with open(path, "rb") as f:
        return f.read()


def place(root, src):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        make_bundle.place_launcher(root, src)
    return out.getvalue()


class TestPlaceLauncher(unittest.TestCase):
    def test_the_two_files(self):
        self.assertEqual(tuple(make_bundle.LAUNCHER_FILES), (EXE, CMD))

    def test_missing_file_stops_without_touching_root(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            put(os.path.join(src, EXE), b"MZ launcher")
            root = os.path.join(d, "bundle")
            with self.assertRaises(SystemExit) as e:
                self.assertIn(EXE, place(root, src))
            self.assertIn(CMD, str(e.exception))
            self.assertIn("build_launcher.cmd", str(e.exception))
            self.assertFalse(os.path.exists(root), "a missing file must not create the bundle folder")

    def test_missing_file_leaves_an_existing_root_alone(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            put(os.path.join(src, CMD), b"@echo off\r\n")
            root = os.path.join(d, "bundle")
            put(os.path.join(root, EXE), b"old exe")
            put(os.path.join(root, CMD), b"old cmd")
            with self.assertRaises(SystemExit) as e:
                self.assertIn(EXE, place(root, src))
            self.assertIn(EXE, str(e.exception))
            self.assertEqual(read(os.path.join(root, EXE)), b"old exe")
            self.assertEqual(read(os.path.join(root, CMD)), b"old cmd")
            self.assertEqual(sorted(os.listdir(root)), sorted((EXE, CMD)))

    def test_both_files_copy_byte_identically(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            put(os.path.join(src, EXE), bytes(range(256)) * 4)
            put(os.path.join(src, CMD), b"@echo off\r\n\"%~dp0Duskbloods PC.exe\" --collect-logs\r\n")
            put(os.path.join(src, "ag_launcher.exe"), b"not copied")
            root = os.path.join(d, "bundle")
            self.assertIn(EXE, place(root, src))
            self.assertEqual(sorted(os.listdir(root)), sorted((EXE, CMD)))
            for f in (EXE, CMD):
                self.assertEqual(read(os.path.join(root, f)), read(os.path.join(src, f)), f)

    def test_copy_not_link_a_rebuild_does_not_change_the_bundle(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            put(os.path.join(src, EXE), b"MZ first")
            put(os.path.join(src, CMD), b"@echo off\r\n")
            root = os.path.join(d, "bundle")
            self.assertIn(EXE, place(root, src))
            put(os.path.join(src, EXE), b"MZ rebuilt, longer than before")
            put(os.path.join(src, CMD), b"@echo off\r\nrem rebuilt\r\n")
            self.assertEqual(read(os.path.join(root, EXE)), b"MZ first")
            self.assertEqual(read(os.path.join(root, CMD)), b"@echo off\r\n")
            self.assertNotEqual(os.stat(os.path.join(root, EXE)).st_ino,
                                os.stat(os.path.join(src, EXE)).st_ino)

    def test_rerun_refreshes_an_older_bundle_copy(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            put(os.path.join(src, EXE), b"MZ current")
            put(os.path.join(src, CMD), b"@echo off\r\n")
            root = os.path.join(d, "bundle")
            put(os.path.join(root, EXE), b"old exe, longer than the new one")
            put(os.path.join(root, CMD), b"old cmd")
            self.assertIn(EXE, place(root, src))
            for f in (EXE, CMD):
                self.assertEqual(read(os.path.join(root, f)), read(os.path.join(src, f)), f)
            self.assertEqual(sorted(os.listdir(root)), sorted((EXE, CMD)))


if __name__ == "__main__":
    unittest.main()
