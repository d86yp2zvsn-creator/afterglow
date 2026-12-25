"""Unit tests for the AppImage runtime hooks in scripts/build.py and scripts/build_vk.py.

AFTERGLOW_BUNDLE_RUNTIME (set by packaging/appimage/AppRun) switches build.py's Linux
link from pkg-config rpaths to $ORIGIN/lib + static libgcc and copies the bundled
shared libraries into <work>/lib. build_vk.py drops the loader rpath for a bundle or
an empty loader directory. Without the variable both scripts keep their old flags.
"""
import os
import shutil
import subprocess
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


APPIMAGE_DIR = Path(__file__).resolve().parent.parent / "packaging" / "appimage"


class TestAppRunEnvironment(unittest.TestCase):
    """AppRun must not put the bundle's usr/lib into LD_LIBRARY_PATH: host drivers and
    processes the launcher starts have to keep the host's library search path."""

    def _appdir(self, entry):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        appdir = Path(tmp.name) / "AppDir"
        (appdir / "usr" / "bin").mkdir(parents=True)
        shutil.copy2(APPIMAGE_DIR / "AppRun", appdir / "AppRun")
        (appdir / "AppRun").chmod(0o755)
        script = appdir / "usr" / "bin" / entry
        script.write_text('#!/bin/sh\nprintf "%s|%s\n" "${LD_LIBRARY_PATH-unset}" "$0"\n')
        script.chmod(0o755)
        return appdir

    def _run(self, appdir, args, ld_library_path):
        env = {k: v for k, v in os.environ.items() if not k.startswith("LD_")}
        if ld_library_path is not None:
            env["LD_LIBRARY_PATH"] = ld_library_path
        r = subprocess.run([str(appdir / "AppRun"), *args], capture_output=True, text=True, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip()

    def test_window_keeps_host_ld_library_path(self):
        appdir = self._appdir("afterglow")
        self.assertEqual(self._run(appdir, [], None), "unset|" + str(appdir / "usr" / "bin" / "afterglow"))
        self.assertEqual(self._run(appdir, [], "/host/lib"),
                         "/host/lib|" + str(appdir / "usr" / "bin" / "afterglow"))

    def test_cli_keeps_host_ld_library_path(self):
        appdir = self._appdir("afterglow")
        self.assertEqual(self._run(appdir, ["lift"], "/host/lib"),
                         "/host/lib|" + str(appdir / "usr" / "bin" / "afterglow"))

    def test_tool_env_still_set(self):
        appdir = self._appdir("afterglow")
        script = appdir / "usr" / "bin" / "afterglow"
        script.write_text('#!/bin/sh\nprintf "%s|%s|%s\n" "$AFTERGLOW_BUNDLE_RUNTIME" '
                          '"$AFTERGLOW_PACKAGED_REPO" "$PATH"\n')
        out = self._run(appdir, [], None)
        runtime, repo, path = out.split("|", 2)
        self.assertEqual(runtime, str(appdir / "usr" / "lib"))
        self.assertEqual(repo, str(appdir / "usr" / "share" / "afterglow"))
        self.assertEqual(path.split(":")[0], str(appdir / "usr" / "bin"))

    def test_host_v3_cpuinfo_gate(self):
        cases = [
            ("v3_intel", "flags\t: fpu cx16 lahf_lm popcnt ssse3 sse4_2 avx avx2 bmi1 bmi2 fma f16c movbe xsave lzcnt\n", None, "1"),
            ("v3_amd", "flags\t: fpu cx16 lahf_lm popcnt ssse3 sse4_2 avx avx2 bmi1 bmi2 fma f16c movbe xsave abm\n", None, "1"),
            ("v2_only", "flags\t: fpu cx16 lahf_lm popcnt ssse3 sse4_1 sse4_2 xsave\n", None, "unset"),
            ("no_xsave", "flags\t: fpu cx16 lahf_lm popcnt ssse3 sse4_2 avx avx2 bmi1 bmi2 fma f16c movbe lzcnt\n", None, "unset"),
            ("no_cx16", "flags\t: fpu lahf_lm popcnt ssse3 sse4_2 avx avx2 bmi1 bmi2 fma f16c movbe xsave lzcnt\n", None, "unset"),
            ("explicit_0", "flags\t: fpu cx16 lahf_lm popcnt ssse3 sse4_2 avx avx2 bmi1 bmi2 fma f16c movbe xsave lzcnt\n", "0", "0"),
        ]
        for name, cpuinfo, preset, want in cases:
            with self.subTest(name=name):
                appdir = self._appdir("afterglow")
                fake_cpu = appdir / "cpuinfo"
                fake_cpu.write_text(cpuinfo, encoding="utf-8")
                apprun = appdir / "AppRun"
                apprun.write_text(apprun.read_text(encoding="utf-8").replace("/proc/cpuinfo", str(fake_cpu)), encoding="utf-8")
                apprun.chmod(0o755)
                script = appdir / "usr" / "bin" / "afterglow"
                script.write_text('#!/bin/sh\nprintf "%s|%s\n" "${AFTERGLOW_HOST_V3-unset}" "${AFTERGLOW_TBI-unset}"\n')
                script.chmod(0o755)
                env = {k: v for k, v in os.environ.items() if k not in ("AFTERGLOW_HOST_V3", "AFTERGLOW_TBI") and not k.startswith("LD_")}
                if preset is not None:
                    env["AFTERGLOW_HOST_V3"] = preset
                r = subprocess.run([str(apprun)], capture_output=True, text=True, env=env)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout.strip(), f"{want}|unset")


class TestAppImagePlan(unittest.TestCase):
    """--plan lists the license files and generated SOURCE at usr/share/licenses/afterglow/."""

    @unittest.skipUnless(shutil.which("git"), "git is not on PATH")
    def test_plan_lists_licenses_and_notices(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        repo = root / "repo"
        files = {
            "LICENSE": "GPL-3.0-or-later\n",
            "THIRD_PARTY_NOTICES.md": "Third-party notices\n",
            "packaging/release_exclude.txt": "scripts/extra_entries.py\nscripts/win/routes/*\nscripts/ci/*\n",
            "scripts/ci/source_notice.py": (Path(__file__).resolve().parent.parent / "scripts" / "ci" / "source_notice.py").read_text(),
            "scripts/keep_me.py": "# stub\n",
            "scripts/extra_entries.py": "# stub\n",
            "scripts/win/routes/probe.route": "route\n",
            "scripts/lift.py": "# stub\n",
            "lifter/lift.py": "# stub\n",
            "host/host.c": "/* stub */\n",
            "third_party/x/y.txt": "stub\n",
            "branding/afterglow-sigil.svg": "<svg/>\n",
            "gpu/vk/vk_api.h": "/* stub */\n",
            "gpu/render/rx_nvn.h": "/* stub */\n",
            "gpu/render/nvn_api.h": "/* stub */\n",
            "gpu/render/rx_bc7_block.h": "/* stub */\n",
        }
        for rel, text in files.items():
            dst = repo / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(text)
        subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(repo), "add", "-A"], check=True)
        stubs = {}
        for name in ("launcher", "vk.so", "a64emit.so"):
            path = root / name
            path.write_bytes(b"stub")
            stubs[name] = str(path)
        env = dict(os.environ)
        env.update({
            "AFTERGLOW_GIT_COMMIT": "ccfe35d719652a98d6cfdcbc379dd1dadc235aa5",
            "AFTERGLOW_SOURCE_URL": "https://git.duskbluds.com/Afterglow/afterglow",
            "AFTERGLOW_SOURCE_TAG": "v0.3.7",
        })
        r = subprocess.run(
            ["bash", str(APPIMAGE_DIR / "make_appimage.sh"), "--plan", "--skip-toolchain",
             "--src", str(repo), "--work", str(root / "work"),
             "--launcher", stubs["launcher"],
             "--vk", stubs["vk.so"], "--a64emit", stubs["a64emit.so"]],
            capture_output=True, text=True, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("usr/share/licenses/afterglow/LICENSE", r.stdout)
        self.assertIn("usr/share/licenses/afterglow/THIRD_PARTY_NOTICES.md", r.stdout)
        self.assertIn("usr/share/licenses/afterglow/SOURCE", r.stdout)
        self.assertRegex(r.stdout, r"(?m)^\s+\d+\s+usr/share/licenses/afterglow/SOURCE$")
        # scripts/ bytes = lift.py (7) + keep_me.py (7);
        # excluded extra_entries.py (7) and routes/probe.route (6) must not count
        self.assertRegex(r.stdout, r"(?m)^\s+14\s+usr/share/afterglow/scripts/$")
        self.assertIn("usr/bin/afterglow", r.stdout)
        self.assertNotIn("afterglow-launcher", r.stdout)
        self.assertNotIn("missing:", r.stderr)


if __name__ == "__main__":
    unittest.main()
