"""Unit tests for the AppImage runtime hooks in scripts/build.py and scripts/build_vk.py.

AFTERGLOW_BUNDLE_RUNTIME (set by packaging/appimage/AppRun) switches build.py's Linux
link from pkg-config rpaths to $ORIGIN/lib + static libgcc and copies the bundled
shared libraries into <work>/lib. build_vk.py drops the loader rpath for a bundle or
an empty loader directory. Without the variable both scripts keep their old flags.
"""
import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts"))
import build  # noqa: E402
import build_vk  # noqa: E402


def _read(path):
    with open(path, "rb") as f:
        return f.read()


class _EnvCase(unittest.TestCase):
    def setUp(self):
        self._saved = os.environ.pop("AFTERGLOW_BUNDLE_RUNTIME", None)
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = self._tmp.name

    def tearDown(self):
        if self._saved is None:
            os.environ.pop("AFTERGLOW_BUNDLE_RUNTIME", None)
        else:
            os.environ["AFTERGLOW_BUNDLE_RUNTIME"] = self._saved
        self._tmp.cleanup()


class TestBuildLinuxLink(_EnvCase):
    def test_rpath_source_checkout_keeps_pkg_config_dirs(self):
        flags = build.linux_rpath_flags(["-L/sys/lib", "-lSDL2", "-L/other/lib", "-lm"])
        self.assertEqual(flags, ["-Wl,-rpath,/sys/lib", "-Wl,-rpath,/other/lib"])
        self.assertEqual(build.linux_static_libgcc(), [])

    def test_rpath_bundle_uses_origin_and_static_libgcc(self):
        os.environ["AFTERGLOW_BUNDLE_RUNTIME"] = "/tmp/.mount_Afterg/usr/lib"
        self.assertEqual(build.linux_rpath_flags(["-L/tmp/.mount_Afterg/usr/lib/llvm-18/sysroot/x"]),
                         ["-Wl,-rpath,$ORIGIN/lib"])
        self.assertEqual(build.linux_static_libgcc(), ["-static-libgcc"])

    def test_copy_bundled_runtime_symlinks_and_idempotence(self):
        runtime = os.path.join(self.tmp, "usrlib")
        work = os.path.join(self.tmp, "work")
        os.makedirs(runtime)
        real = os.path.join(runtime, "libfoo.so.1.2.3")
        with open(real, "wb") as f:
            f.write(b"foo-bytes")
        os.symlink("libfoo.so.1.2.3", os.path.join(runtime, "libfoo.so.1"))
        os.symlink("libfoo.so.1", os.path.join(runtime, "libfoo.so"))
        os.symlink(real, os.path.join(runtime, "libabs.so"))          # absolute symlink
        os.symlink("libmissing.so", os.path.join(runtime, "libbroken.so"))
        with open(os.path.join(runtime, "libbar.so.2"), "wb") as f:
            f.write(b"bar-bytes")
        with open(os.path.join(runtime, "README.txt"), "w") as f:
            f.write("ignore me")

        n = build.copy_bundled_runtime(runtime, work)
        libdir = os.path.join(work, "lib")
        self.assertEqual(n, 5)   # 2 real files + 3 live symlinks
        self.assertEqual(Path(os.path.join(libdir, "libfoo.so.1.2.3")).read_bytes(), b"foo-bytes")
        self.assertEqual(Path(os.path.join(libdir, "libbar.so.2")).read_bytes(), b"bar-bytes")
        for name in ("libfoo.so", "libfoo.so.1", "libabs.so"):
            p = os.path.join(libdir, name)
            self.assertTrue(os.path.islink(p), name)
            self.assertFalse(os.path.isabs(os.readlink(p)), name)
            self.assertEqual(_read(p), b"foo-bytes")
        self.assertFalse(os.path.lexists(os.path.join(libdir, "libbroken.so")))
        self.assertFalse(os.path.lexists(os.path.join(libdir, "README.txt")))

        self.assertEqual(build.copy_bundled_runtime(runtime, work), 5)   # rerun replaces cleanly
        self.assertEqual(Path(os.path.join(libdir, "libfoo.so")).read_bytes(), b"foo-bytes")

    def test_copy_bundled_runtime_missing_dir_is_noop(self):
        self.assertEqual(build.copy_bundled_runtime(os.path.join(self.tmp, "absent"), self.tmp), 0)


class TestBuildVkLoaderRpath(_EnvCase):
    def test_empty_loader_dir_has_no_rpath(self):
        loader = os.path.join(self.tmp, "loader", "lib")
        os.makedirs(loader)
        self.assertEqual(build_vk.linux_loader_rpath(loader), [])
        self.assertEqual(build_vk.linux_loader_rpath(os.path.join(self.tmp, "nope")), [])

    def test_loader_lib_keeps_rpath_on_source_checkout(self):
        loader = os.path.join(self.tmp, "loader", "lib")
        os.makedirs(loader)
        open(os.path.join(loader, "libvulkan.so.1"), "wb").close()
        self.assertEqual(build_vk.linux_loader_rpath(loader), ["-Wl,-rpath," + loader])

    def test_bundle_env_drops_loader_rpath(self):
        loader = os.path.join(self.tmp, "loader", "lib")
        os.makedirs(loader)
        open(os.path.join(loader, "libvulkan.so.1"), "wb").close()
        os.environ["AFTERGLOW_BUNDLE_RUNTIME"] = os.path.join(self.tmp, "bundle")
        self.assertEqual(build_vk.linux_loader_rpath(loader), [])


if __name__ == "__main__":
    unittest.main()
