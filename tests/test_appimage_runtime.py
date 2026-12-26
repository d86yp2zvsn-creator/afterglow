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


def _git_bash():
    """POSIX bash on Windows (Git Bash); None on POSIX hosts, where AppRun runs directly."""
    if os.name != "nt":
        return None
    program_files = os.environ.get("ProgramFiles", r"C:\Program Files")
    candidates = [
        os.path.join(program_files, "Git", "bin", "bash.exe"),
        os.path.join(program_files, "Git", "usr", "bin", "bash.exe"),
        r"C:\Program Files\Git\bin\bash.exe",
        r"C:\Program Files (x86)\Git\bin\bash.exe",
    ]
    for candidate in candidates:
        if os.path.isfile(candidate):
            return candidate
    return shutil.which("bash")


def _cygpath():
    if os.name != "nt":
        return None
    program_files = os.environ.get("ProgramFiles", r"C:\Program Files")
    candidates = [
        os.path.join(program_files, "Git", "usr", "bin", "cygpath.exe"),
        r"C:\Program Files\Git\usr\bin\cygpath.exe",
        r"C:\Program Files (x86)\Git\usr\bin\cygpath.exe",
    ]
    for candidate in candidates:
        if os.path.isfile(candidate):
            return candidate
    return shutil.which("cygpath")


def _shell_path(path):
    """Path as the POSIX shell (Git Bash on Windows) sees it."""
    p = Path(path)
    if os.name != "nt":
        return str(p)
    cygpath = _cygpath()
    if cygpath:
        try:
            r = subprocess.run([cygpath, "-u", str(p)], capture_output=True, text=True, check=True)
            return r.stdout.strip()
        except (OSError, subprocess.CalledProcessError):
            pass
    s = str(p)
    if len(s) >= 2 and s[1] == ":":
        return "/" + s[0].lower() + s[2:].replace("\\", "/")
    return s.replace("\\", "/")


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

    @unittest.skipIf(os.name == "nt", "requires POSIX symlink privileges")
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
        if os.name == "nt":
            bash = _git_bash()
            if bash is None:
                self.skipTest("requires a POSIX shell (Git Bash on Windows)")
            cmd = [bash, (appdir / "AppRun").as_posix(), *args]
        else:
            cmd = [str(appdir / "AppRun"), *args]
        r = subprocess.run(cmd, capture_output=True, text=True, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip()

    def test_window_keeps_host_ld_library_path(self):
        appdir = self._appdir("afterglow")
        exe = _shell_path(appdir / "usr" / "bin" / "afterglow")
        self.assertEqual(self._run(appdir, [], None), "unset|" + exe)
        self.assertEqual(self._run(appdir, [], "/host/lib"), "/host/lib|" + exe)

    def test_cli_keeps_host_ld_library_path(self):
        appdir = self._appdir("afterglow")
        self.assertEqual(self._run(appdir, ["lift"], "/host/lib"),
                         "/host/lib|" + _shell_path(appdir / "usr" / "bin" / "afterglow"))

    def test_tool_env_still_set(self):
        appdir = self._appdir("afterglow")
        script = appdir / "usr" / "bin" / "afterglow"
        script.write_text('#!/bin/sh\nprintf "%s|%s|%s\n" "$AFTERGLOW_BUNDLE_RUNTIME" '
                          '"$AFTERGLOW_PACKAGED_REPO" "$PATH"\n')
        out = self._run(appdir, [], None)
        runtime, repo, path = out.split("|", 2)
        self.assertEqual(runtime, _shell_path(appdir / "usr" / "lib"))
        self.assertEqual(repo, _shell_path(appdir / "usr" / "share" / "afterglow"))
        self.assertEqual(path.split(":")[0], _shell_path(appdir / "usr" / "bin"))


class TestAppRunFastLiftDefaults(unittest.TestCase):
    """AppRun turns AG_LIFT_FASTFP and AG_LIFT_MARKCOALESCE on by default; explicit overrides win."""

    def _run(self, overrides):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        appdir = Path(tmp.name) / "AppDir"
        (appdir / "usr" / "bin").mkdir(parents=True)
        shutil.copy2(APPIMAGE_DIR / "AppRun", appdir / "AppRun")
        (appdir / "AppRun").chmod(0o755)
        script = appdir / "usr" / "bin" / "afterglow"
        script.write_text('#!/bin/sh\nprintf "%s|%s\\n" "${AG_LIFT_FASTFP-unset}" '
                          '"${AG_LIFT_MARKCOALESCE-unset}"\n')
        script.chmod(0o755)
        env = {k: v for k, v in os.environ.items()
               if k not in ("AG_LIFT_FASTFP", "AG_LIFT_MARKCOALESCE", "APPDIR")}
        env.update(overrides)
        if os.name == "nt":
            bash = _git_bash()
            if bash is None:
                self.skipTest("requires a POSIX shell (Git Bash on Windows)")
            cmd = [bash, (appdir / "AppRun").as_posix()]
        else:
            cmd = [str(appdir / "AppRun")]
        r = subprocess.run(cmd, capture_output=True, text=True, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip()

    def test_default_on(self):
        self.assertEqual(self._run({}), "1|1")

    def test_explicit_zero_override(self):
        self.assertEqual(self._run({"AG_LIFT_FASTFP": "0", "AG_LIFT_MARKCOALESCE": "0"}), "0|0")
        self.assertEqual(self._run({"AG_LIFT_FASTFP": "0"}), "0|1")
        self.assertEqual(self._run({"AG_LIFT_MARKCOALESCE": "0"}), "1|0")

    def test_exports_follow_vfdiv_and_keep_following_defaults(self):
        lines = (APPIMAGE_DIR / "AppRun").read_text().splitlines()
        idx = lines.index('export AG_LIFT_VFDIV="${AG_LIFT_VFDIV-1}"')
        self.assertEqual(lines[idx + 1], 'export AG_LIFT_FASTFP="${AG_LIFT_FASTFP-1}"')
        self.assertEqual(lines[idx + 2], 'export AG_LIFT_MARKCOALESCE="${AG_LIFT_MARKCOALESCE-1}"')
        self.assertEqual(lines[idx + 3], 'export AG_LIFT_DIRTYSUM="${AG_LIFT_DIRTYSUM-1}"')
        self.assertEqual(lines[idx + 4], 'export AG_LIFT_BLR_IC="${AG_LIFT_BLR_IC-1}"')
        self.assertEqual(lines[idx + 5], 'export AFTERGLOW_FUNC_SECTIONS="${AFTERGLOW_FUNC_SECTIONS-1}"')
        self.assertEqual(lines[idx + 6], 'export AFTERGLOW_CHUNK_CAPTURE="${AFTERGLOW_CHUNK_CAPTURE-1000}"')


class TestAppImagePlan(unittest.TestCase):
    """--plan lists the license files and generated SOURCE at usr/share/licenses/afterglow/."""

    @unittest.skipUnless(shutil.which("git"), "git is not on PATH")
    def test_plan_lists_licenses_and_notices(self):
        bash = _git_bash() or shutil.which("bash")
        if not bash:
            self.skipTest("requires bash")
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
            dst.write_text(text, newline="\n")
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
            [bash, _shell_path(APPIMAGE_DIR / "make_appimage.sh"), "--plan", "--skip-toolchain",
             "--src", _shell_path(repo), "--work", _shell_path(root / "work"),
             "--launcher", _shell_path(stubs["launcher"]),
             "--vk", _shell_path(stubs["vk.so"]), "--a64emit", _shell_path(stubs["a64emit.so"])],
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
