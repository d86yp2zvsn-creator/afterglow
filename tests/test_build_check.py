"""--check must answer without writing under WORK_DIR (the launcher runs it at startup).

The version header is the one write that also feeds the answer: a stale header means hos_main.o/hos_plugin.o
rebuild through their depfiles and the game relinks, so --check reports "version_changed" and relink=true
instead of stamping the header. Every other write on the path (obj dirs, spliced chunk copies, win deps) is
skipped too.
"""
import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import build  # noqa: E402
import overload_check  # noqa: E402


def snapshot(root):
    """{relpath: (kind, mtime_ns, bytes-or-link)} for everything under root: a write anywhere shows up."""
    out = {}
    for dirpath, dirnames, filenames in os.walk(root):
        for name in dirnames + filenames:
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, root)
            st = os.lstat(path)
            if os.path.islink(path):
                out[rel] = ("link", st.st_mtime_ns, os.readlink(path))
            elif os.path.isdir(path):
                out[rel] = ("dir", st.st_mtime_ns, None)
            else:
                with open(path, "rb") as f:
                    out[rel] = ("file", st.st_mtime_ns, f.read())
    return out


CHUNK = """#include "a64.h"

void f_00001000(Ctx *__restrict c) {
}

void f_81c11d30(Ctx *__restrict c) {
  recomp_store32_sp_o(c,c->x[31],480,c->x[8]);
}

void f_84452280(Ctx *__restrict c) {
L_8445385c:;
}

void f_84568500(Ctx *__restrict c) {
  c->x[2]=recomp_load64(c,c->x[20] + 22480);
}
"""

HOST = """#include "hos.h"

ENTRY_HOOK(0x1000)
void entry_0x1000(Ctx *c) {
  (void)c;
}
"""


class TestCheckWritesNothing(unittest.TestCase):
    """Run the real --check path on a temp work dir: no clang, no lift, no game."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = self._tmp.name
        self.work = os.path.join(self.root, "work")
        self.host = os.path.join(self.root, "host")
        self.gen = os.path.join(self.work, "sa", "gen")
        self.build_dir = os.path.join(self.work, "sa", "build")
        os.makedirs(self.gen)
        os.makedirs(self.build_dir)
        os.makedirs(self.host)
        with open(os.path.join(self.gen, "code_000.c"), "w") as f:
            f.write(CHUNK)
        os.makedirs(os.path.join(self.work, "sa", "image"))               # (overload_check needs the lift's hooks)
        with open(os.path.join(self.work, "sa", "image", "image.json"), "w") as f:
            f.write('{"hooks": []}')
        with open(os.path.join(self.host, "hos_main.c"), "w") as f:
            f.write(HOST)
        with open(os.path.join(self.host, "main_plt_syms.h"), "w") as f:   # (overload_check reads it)
            f.write("")
        os.makedirs(os.path.join(self.host, "posix"))
        bindir = os.path.join(self.root, "bin")                             # (overload_check's demangler)
        os.makedirs(bindir)
        self.demangler = os.path.join(bindir, "llvm-cxxfilt")
        with open(self.demangler, "w") as f:
            f.write("#!/bin/sh\ncat >/dev/null\n")
        os.chmod(self.demangler, 0o755)
        # a header from an older checkout: a real build would rewrite it, --check must only report that
        self.version_header = os.path.join(self.build_dir, "afterglow_version.h")
        with open(self.version_header, "w") as f:
            f.write('#define AFTERGLOW_VERSION "old branch deadbeef gen 000000000000"\n')
        os.utime(self.version_header, (1000000000, 1000000000))

    def _check(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith(("AFTERGLOW_", "BUILD_CHUNK_OPT"))}
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        env["PATH"] = os.path.dirname(self.demangler) + os.pathsep + env.get("PATH", "")
        r = subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "build.py"), "--check",
                            "--work", self.work, "--host", self.host],
                           capture_output=True, text=True, env=env, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout[-4000:] + r.stderr[-4000:])
        return json.loads(r.stdout.strip().splitlines()[-1])

    def test_check_writes_nothing_under_work(self):
        before = snapshot(self.work)
        result = self._check()
        self.assertEqual(snapshot(self.work), before)
        self.assertTrue(result["version_changed"])
        self.assertTrue(result["relink"])

    def test_second_check_after_a_real_header_write_is_stable(self):
        # (the answer does not depend on --check having stamped anything: run it twice)
        first = self._check()
        second = self._check()
        self.assertEqual(first, second)


class TestVersionHeader(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.dir = self._tmp.name
        self.path = os.path.join(self.dir, "afterglow_version.h")
        patcher = mock.patch.object(build, "build_version", lambda host, gen: "branch abc123")
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_check_reports_a_change_without_writing(self):
        build_dir, changed = build.write_version(self.dir, self.dir, self.dir, dry_run=False, check=True)
        self.assertTrue(changed)
        self.assertEqual(build_dir, self.dir)
        self.assertFalse(os.path.exists(self.path))

    def test_check_reports_no_change_and_keeps_the_file(self):
        expected = '#define AFTERGLOW_VERSION "branch abc123"\n'
        with open(self.path, "w") as f:
            f.write(expected)
        os.utime(self.path, (1000000000, 1000000000))
        _, changed = build.write_version(self.dir, self.dir, self.dir, dry_run=False, check=True)
        self.assertFalse(changed)
        with open(self.path) as f:
            self.assertEqual(f.read(), expected)
        self.assertEqual(os.stat(self.path).st_mtime, 1000000000)

    def test_a_real_build_still_writes(self):
        _, changed = build.write_version(self.dir, self.dir, self.dir, dry_run=False)
        self.assertTrue(changed)
        with open(self.path) as f:
            self.assertEqual(f.read(), '#define AFTERGLOW_VERSION "branch abc123"\n')

    def test_dry_run_writes_nothing_either(self):
        _, changed = build.write_version(self.dir, self.dir, self.dir, dry_run=True)
        self.assertTrue(changed)
        self.assertFalse(os.path.exists(self.path))


class TestCheckStateRelink(unittest.TestCase):
    """A stale header means a relink even when every object and the exe are current."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.dir = self._tmp.name
        self.exe = os.path.join(self.dir, "afterglow")
        with open(self.exe, "w") as f:
            f.write("exe")
        self.stamp = {"gen": "abc", "knobs": "", "obj": "obj_O2", "chunk_cflags": "", "helper_cflags": "",
                      "lift_knobs": None}
        with open(os.path.join(self.dir, "afterglow.build.json"), "w") as f:
            json.dump(self.stamp, f)

    def test_matching_state_needs_no_relink(self):
        state = build.check_state(self.exe, self.stamp, [], 0)
        self.assertFalse(state["relink"])
        self.assertFalse(state["version_changed"])

    def test_version_change_forces_relink(self):
        state = build.check_state(self.exe, self.stamp, [], 0, True)
        self.assertTrue(state["relink"])
        self.assertTrue(state["version_changed"])


SPLICED_CHUNKS = {
    "code_000.c": "#include \"a64.h\"\n\nvoid f_00001000(Ctx *__restrict c) {\n}\n",
    "code_001.c": "#include \"a64.h\"\n\nvoid f_81c11d30(Ctx *__restrict c) {\n"
                  "  recomp_store32_sp_o(c,c->x[31],480,c->x[8]);\n}\n",
    "code_002.c": "#include \"a64.h\"\n\nvoid f_84452280(Ctx *__restrict c) {\nL_8445385c:;\n}\n",
    "code_003.c": "#include \"a64.h\"\n\nvoid f_84568500(Ctx *__restrict c) {\n"
                  "  c->x[2]=recomp_load64(c,c->x[20] + 22480);\n}\n",
}


class TestSplicedCopiesCountAsCompile(unittest.TestCase):
    """A spliced copy that a build would rewrite must count in --check's compile, even if its object is newer."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = self._tmp.name
        self.work = os.path.join(self.root, "work")
        self.host = os.path.join(self.root, "host")
        self.gen = os.path.join(self.work, "sa", "gen")
        self.build_dir = os.path.join(self.work, "sa", "build")
        os.makedirs(self.gen)
        os.makedirs(self.build_dir)
        os.makedirs(os.path.join(self.host, "posix"))
        for name, text in SPLICED_CHUNKS.items():
            with open(os.path.join(self.gen, name), "w") as f:
                f.write(text)
        os.makedirs(os.path.join(self.work, "sa", "image"))               # (overload_check needs the lift's hooks)
        with open(os.path.join(self.work, "sa", "image", "image.json"), "w") as f:
            f.write('{"hooks": []}')
        with open(os.path.join(self.host, "hos_main.c"), "w") as f:
            f.write(HOST)
        with open(os.path.join(self.host, "main_plt_syms.h"), "w") as f:
            f.write("")
        self.bindir = os.path.join(self.root, "bin")
        os.makedirs(self.bindir)
        demangler = os.path.join(self.bindir, "llvm-cxxfilt")
        with open(demangler, "w") as f:
            f.write("#!/bin/sh\ncat >/dev/null\n")
        os.chmod(demangler, 0o755)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("AFTERGLOW_", "BUILD_CHUNK_OPT"))}
        self.env["PYTHONDONTWRITEBYTECODE"] = "1"
        self.env["PATH"] = self.bindir + os.pathsep + self.env.get("PATH", "")
        # (a dry run writes the spliced copies; the chunk object is newer than its copy and up-to-date)
        r = self._run("--dry-run")
        self.assertEqual(r.returncode, 0, r.stderr[-3000:])
        obj_dir = next(l.split("obj_dir=", 1)[1].strip() for l in r.stdout.splitlines() if "obj_dir=" in l)
        self.hooked = os.path.join(self.build_dir, "gen_hooked", "code_000.c")
        hooks = build.collect_entry_hooks([self.host])
        located, _texpool, _a62 = build.scan_chunks(self.gen, sorted(hooks))
        hkey = build.hook_keys(located, hooks)["code_000"]
        obj = os.path.join(obj_dir, "code_000.o")
        os.makedirs(obj_dir, exist_ok=True)
        with open(obj, "wb") as f:
            f.write(b"obj")
        with open(obj + ".hookkey", "w") as f:
            f.write(hkey)
        with open(obj + ".d", "w") as f:
            f.write("code_000.o: %s\n" % self.hooked)
        future = 2000000000
        os.utime(obj, (future, future))

    def _run(self, *args):
        return subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "build.py"), *args,
                               "--work", self.work, "--host", self.host],
                              capture_output=True, text=True, env=self.env, timeout=300)

    def _check(self):
        r = self._run("--check")
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        return json.loads(r.stdout.strip().splitlines()[-1])

    def test_a_stale_hooked_copy_counts_as_compile(self):
        fresh = self._check()["compile"]
        with open(self.hooked) as f:
            lines = f.read().splitlines(keepends=True)
        self.assertTrue(lines[0].startswith("/* build.py v3"), lines[0])
        lines[0] = lines[0].replace("v3", "v2", 1)          # (same length, same mtime: only the copy is stale)
        with open(self.hooked, "w") as f:
            f.write("".join(lines))
        os.utime(self.hooked, (1000000000, 1000000000))
        before = snapshot(self.work)
        stale = self._check()
        self.assertEqual(snapshot(self.work), before)
        self.assertEqual(stale["compile"], fresh + 1)
        self.assertTrue(stale["relink"])


SYM = "_ZN2nn6socket6SysctlEPiiPvPmS1_m"


class TestLiftedHooksNeedImage(unittest.TestCase):
    """overload_check.check() on a temp work dir and host, with a demangler that echoes its input."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = self._tmp.name
        self.work = os.path.join(self.root, "work")
        self.host = os.path.join(self.root, "host")
        os.makedirs(os.path.join(self.host, "posix"))
        with open(os.path.join(self.host, "main_plt_syms.h"), "w") as f:
            f.write('    "%s",\n' % SYM)
        with open(os.path.join(self.host, "nn_socket.c"), "w") as f:
            f.write("HLE(%s) { }\n" % SYM)
        bindir = os.path.join(self.root, "bin")
        os.makedirs(bindir)
        demangler = os.path.join(bindir, "llvm-cxxfilt")
        with open(demangler, "w") as f:
            f.write("#!/bin/sh\ncat\n")
        os.chmod(demangler, 0o755)
        patcher = mock.patch.dict(os.environ, {"PATH": bindir + os.pathsep + os.environ.get("PATH", "")})
        patcher.start()
        self.addCleanup(patcher.stop)

    def _check(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            ok = overload_check.check(self.host, self.work)
        return ok, out.getvalue()

    def test_gen_without_image_json_fails(self):
        gen = os.path.join(self.work, "sa", "gen")
        os.makedirs(gen)
        with open(os.path.join(gen, "code_000.c"), "w") as f:
            f.write(CHUNK)
        ok, out = self._check()
        self.assertFalse(ok)
        self.assertIn(gen + " has no sa/image/image.json", out)

    def test_no_lift_skips_the_hook_check(self):
        ok, out = self._check()
        self.assertTrue(ok)
        self.assertIn("the lifted hooks were not checked", out)

    def test_image_json_without_the_hle_is_unwired(self):
        os.makedirs(os.path.join(self.work, "sa", "image"))
        with open(os.path.join(self.work, "sa", "image", "image.json"), "w") as f:
            f.write('{"hooks": []}')
        ok, out = self._check()
        self.assertFalse(ok)
        self.assertIn("UNWIRED  %s  [%s]" % (SYM, SYM), out)


@unittest.skipUnless(shutil.which("clang") and shutil.which("clang++"), "clang needed for the lifter runtime")
class TestRuntimeOnlyDryRun(unittest.TestCase):
    """make_bundle's runtime gen has an empty code_000.c and no image.json: its dry run must still pass the check."""

    def test_runtime_gen_dry_run_passes(self):
        sys.path.insert(0, os.path.join(ROOT, "scripts", "converter"))
        import make_bundle
        with tempfile.TemporaryDirectory() as tmp:
            make_bundle.runtime_gen(tmp)
            env = {k: v for k, v in os.environ.items() if not k.startswith(("AFTERGLOW_", "BUILD_CHUNK_OPT"))}
            env["PYTHONDONTWRITEBYTECODE"] = "1"
            r = subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "build.py"), "--dry-run",
                                "--runtime-only", "--work", tmp], capture_output=True, text=True, env=env, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout[-4000:] + r.stderr[-4000:])
        self.assertIn("--runtime-only: no game chunks, the lifted hooks were not checked", r.stdout)


if __name__ == "__main__":
    unittest.main()
