"""scripts/pgo_merge.py: the tool lookup, the inputs, the sidecar build.py checks, and scripts/win's front for it."""
import contextlib
import importlib.util
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load(name, *rel):
    spec = importlib.util.spec_from_file_location(name, os.path.join(REPO, "scripts", *rel))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


pgo_merge = load("ag_test_pgo_merge", "pgo_merge.py")
win_merge = load("ag_test_win_pgo_merge", "win", "pgo_merge.py")
SHOW = "Instrumentation level: IR  entry_first = 0\nTotal functions: 3\nMaximum function count: 7\n"


def put(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    return path


class Base(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = tmp.name
        self.tool = put(self.path("tools", "llvm-profdata"))
        self.calls = []
        self.fail = False

    def path(self, *rel):
        return os.path.join(self.dir, *rel)

    def fake_run(self, cmd, **kw):
        self.calls.append(cmd)
        if cmd[1] == "merge" and not self.fail:
            put(cmd[cmd.index("-o") + 1], b"profdata")
        return types.SimpleNamespace(returncode=int(self.fail), stdout=SHOW, stderr="")

    def run_main(self, *args, module=pgo_merge):
        out = io.StringIO()
        with mock.patch.object(subprocess, "run", self.fake_run), contextlib.redirect_stdout(out):
            self.assertEqual(module.main(list(args)), 0)
        return out.getvalue()

    def side(self, out):
        with open(out + ".json", encoding="utf-8") as f:
            return json.load(f)


class TestMerge(Base):
    def test_a_folder_becomes_one_profile_with_a_sidecar(self):
        for n in ("pgo-2.profraw", "pgo-1.profraw", "note.txt"):
            put(self.path("run", n))
        put(self.path("run", "pgo-3.profraw"), b"")   # (closed before the first write)
        put(self.path("run", "game.log"), b"prof: PGO profile written (0)\nprof: PGO profile written (1)\n")
        out = self.path("tuned.profdata")
        text = self.run_main(out, self.path("run"), "--tool", self.tool, "--lift-sig", "L1")
        want = [self.path("run", n) for n in ("pgo-1.profraw", "pgo-2.profraw")]
        self.assertEqual(self.calls[0], [self.tool, "merge", "--failure-mode=all", "-o", out + ".tmp"] + want)
        self.assertIn("3 .profraw, 1 profile writes in game.log", text)
        self.assertIn("pgo-3.profraw is empty", text)
        side = self.side(out)
        self.assertEqual((side["lift_sig"], side["profraw"]), ("L1", want))
        self.assertNotIn("gen", side)
        self.assertEqual(side["profdata_show"]["Total functions"], "3")
        self.assertFalse(os.path.exists(out + ".tmp"))

    def test_no_lift_named_is_allowed(self):
        raw = put(self.path("a.profraw"))
        self.run_main(self.path("o"), raw, "--tool", self.tool)
        self.assertEqual(self.side(self.path("o"))["runs"], [])

    def test_a_failed_merge_keeps_the_profile_before(self):
        raw, out = put(self.path("a.profraw")), put(self.path("o"), b"before")
        self.fail = True
        with self.assertRaises(SystemExit):
            self.run_main(out, raw, "--tool", self.tool)
        with open(out, "rb") as f:
            self.assertEqual(f.read(), b"before")
        self.assertFalse(os.path.exists(out + ".json"))

    def test_nothing_to_merge_says_why(self):
        os.makedirs(self.path("none"))
        empty = put(self.path("empty.profraw"), b"")
        for arg, why in ((self.path("none"), "no .profraw"), (self.path("gone"), "no such run"), (empty, "empty")):
            with self.assertRaises(SystemExit) as e:
                self.run_main(self.path("o"), arg, "--tool", self.tool)
            self.assertIn(why, str(e.exception))
        self.assertEqual(self.calls, [])

    def test_dry_run_writes_nothing(self):
        self.run_main(self.path("o"), put(self.path("a.profraw")), "--tool", self.tool, "-n")
        self.assertEqual(self.calls, [])
        self.assertFalse(os.path.exists(self.path("o")))


class TestLift(Base):
    def test_build_json_must_be_an_instrumented_build(self):
        raw = put(self.path("a.profraw"))
        built = put(self.path("b.json"), json.dumps({"gen": "g1", "knobs": "x, PGO instrumented", "lift_knobs": "k"}).encode())
        self.run_main(self.path("o"), raw, "--tool", self.tool, "--build-json", built)
        self.assertEqual({k: self.side(self.path("o"))[k] for k in ("gen", "lift_knobs")}, {"gen": "g1", "lift_knobs": "k"})
        put(built, json.dumps({"gen": "g1", "knobs": "helpers -O2"}).encode())
        with self.assertRaises(SystemExit):
            self.run_main(self.path("o"), raw, "--tool", self.tool, "--build-json", built)

    def test_gen_dir_gets_the_stamp_build_py_checks(self):
        put(self.path("gen", "code_000.c"))
        self.run_main(self.path("o"), put(self.path("a.profraw")), "--tool", self.tool, "--gen-dir", self.path("gen"))
        import build_speed   # (on sys.path since --gen-dir)
        self.assertEqual(self.side(self.path("o"))["gen"], build_speed.gen_stamp(self.path("gen")))
        with mock.patch.dict(os.environ, {"AFTERGLOW_PGO_USE": self.path("o"), "AFTERGLOW_PGO_STALE_OK": "",
                                          "AFTERGLOW_PGO_GEN": ""}), contextlib.redirect_stdout(io.StringIO()):
            speed = build_speed.Speed("O2")
            speed.check_pgo(self.path("gen"))
            put(self.path("gen", "code_001.c"))
            with self.assertRaises(SystemExit):
                speed.check_pgo(self.path("gen"))


class TestFindTool(Base):
    def find(self, which=None, llvm="", here=None):
        found = {"clang": which} if which else {}
        with mock.patch.object(pgo_merge.shutil, "which", found.get), \
                mock.patch.dict(os.environ, {"AG_LLVM": llvm}), \
                mock.patch.object(pgo_merge, "HERE", here or self.path("nowhere", "src", "scripts")):
            return pgo_merge.find_tool()

    def test_the_order(self):
        name = "llvm-profdata" + pgo_merge.EXE
        self.assertEqual(pgo_merge.find_tool(self.tool), self.tool)
        with self.assertRaises(SystemExit):
            pgo_merge.find_tool(self.path("gone"))
        with mock.patch.object(pgo_merge.shutil, "which", lambda n: "/on/path/" + n):
            self.assertEqual(pgo_merge.find_tool(), "/on/path/llvm-profdata")
        beside = put(self.path("llvm18", "bin", name))
        clang = put(self.path("llvm18", "bin", "clang"))
        self.assertEqual(os.path.realpath(self.find(clang)), os.path.realpath(beside))
        ag = put(self.path("ag", "bin", name))
        self.assertEqual(self.find(clang, self.path("ag")), ag)
        bundled = put(self.path("converter", "bin", name))
        self.assertEqual(self.find(clang, self.path("ag"), self.path("converter", "src", "scripts")), bundled)
        with self.assertRaises(SystemExit) as e:
            self.find()
        self.assertIn("llvm-profdata not found", str(e.exception))


class TestWinFront(Base):
    def test_it_keeps_its_command_line_and_requires_build_json(self):
        put(self.path("run", "pgo-1.profraw"))
        built = put(self.path("b.json"), json.dumps({"gen": "g1", "knobs": "PGO instrumented"}).encode())
        put(self.path("ag", "bin", "llvm-profdata" + pgo_merge.EXE))
        with mock.patch.dict(os.environ, {"AG_LLVM": self.path("ag")}):
            self.run_main(self.path("o"), "--build-json", built, self.path("run"), module=win_merge)
        self.assertEqual(self.side(self.path("o"))["gen"], "g1")
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            win_merge.main([self.path("o"), self.path("run")])


class TestRealTools(unittest.TestCase):
    def test_a_cut_short_profile_does_not_lose_the_others(self):
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                pgo_merge.check_tools()
        except SystemExit as e:
            self.skipTest(str(e).splitlines()[0])
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, "t.c"), os.path.join(d, "t" + pgo_merge.EXE)
            put(src, b"int main(void) { return 0; }\n")
            lld = [] if sys.platform == "darwin" else ["-fuse-ld=lld"]
            subprocess.run(["clang", "-O2", "-fprofile-generate", src, "-o", exe] + lld, check=True)
            run = os.path.join(d, "run")
            os.makedirs(run)
            for _ in range(2):
                subprocess.run([exe], check=True, cwd=run, env=dict(os.environ, LLVM_PROFILE_FILE="pgo-%p.profraw"))
            raws = sorted(os.listdir(run))
            self.assertEqual(len(raws), 2)
            with open(os.path.join(run, raws[0]), "rb") as f:
                put(os.path.join(run, "pgo-cut.profraw"), f.read()[:40])
            out = os.path.join(d, "o.profdata")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(pgo_merge.main([out, run]), 0)
            subprocess.run(["clang", "-O2", "-fprofile-use=" + out, "-c", src, "-o", src + ".o"], check=True)

    def test_atomic_replace_writes_stay_single_snapshot_and_undoubled(self):
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                pgo_merge.check_tools()
        except SystemExit as e:
            self.skipTest(str(e).splitlines()[0])
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, "t.c"), os.path.join(d, "t" + pgo_merge.EXE)
            # Mirrors host/win/prof.c and host/posix/prof.c atomic periodic write:
            # two periodic writes + atexit must leave one snapshot size and exact (non-doubled) counts.
            put(src, (
                "#include <stdio.h>\n"
                "#include <stdlib.h>\n"
                "#include <string.h>\n"
                "#ifdef _WIN32\n"
                "#include <windows.h>\n"
                "#else\n"
                "#include <unistd.h>\n"
                "#endif\n"
                "const char *__llvm_profile_get_filename(void);\n"
                "void __llvm_profile_set_filename(const char *);\n"
                "int __llvm_profile_write_file(void);\n"
                "static char fin[512], tmp[528];\n"
                "static int write_once(void) {\n"
                "#ifdef _WIN32\n"
                "    DeleteFileA(tmp);\n"
                "#else\n"
                "    unlink(tmp);\n"
                "#endif\n"
                "    __llvm_profile_set_filename(tmp);\n"
                "    int r = __llvm_profile_write_file();\n"
                "#ifdef _WIN32\n"
                "    if (r == 0 && !MoveFileExA(tmp, fin, MOVEFILE_REPLACE_EXISTING)) return -1;\n"
                "#else\n"
                "    if (r == 0 && rename(tmp, fin) != 0) return -1;\n"
                "#endif\n"
                "    return r;\n"
                "}\n"
                "static void flush_on_exit(void) { write_once(); __llvm_profile_set_filename("
                + ('"NUL"' if os.name == "nt" else '"/dev/null"')
                + "); }\n"
                "__attribute__((noinline)) int hot(int n) { int s = 0; for (int i = 0; i < n; i++) s += i; return s; }\n"
                "int main(void) {\n"
                "    snprintf(fin, sizeof fin, \"%s\", __llvm_profile_get_filename());\n"
                "    snprintf(tmp, sizeof tmp, \"%s.part\", fin);\n"
                "    __llvm_profile_set_filename(tmp);\n"
                "    atexit(flush_on_exit);\n"
                "    volatile int x = hot(100);\n"
                "    if (write_once() != 0) return 2;\n"
                "    x += hot(200);\n"
                "    if (write_once() != 0) return 3;\n"
                "    return x == 0;\n"
                "}\n"
            ).encode())
            lld = [] if sys.platform == "darwin" else ["-fuse-ld=lld"]
            subprocess.run(["clang", "-O2", "-fprofile-generate", src, "-o", exe] + lld, check=True)
            run = os.path.join(d, "run")
            os.makedirs(run)
            subprocess.run([exe], check=True, cwd=run, env=dict(os.environ, LLVM_PROFILE_FILE="pgo-%p.profraw"))
            raws = [f for f in os.listdir(run) if f.endswith(".profraw")]
            self.assertEqual(len(raws), 1)
            size_multi = os.path.getsize(os.path.join(run, raws[0]))
            # Compare against a single-write reference run to prove size did not grow 3x
            ref = os.path.join(d, "ref")
            os.makedirs(ref)
            put(os.path.join(d, "s.c"), b"__attribute__((noinline)) int hot(int n){int s=0;for(int i=0;i<n;i++)s+=i;return s;}\nint main(void){volatile int x=hot(300);return x==0;}\n")
            subprocess.run(["clang", "-O2", "-fprofile-generate", os.path.join(d, "s.c"), "-o", os.path.join(d, "s" + pgo_merge.EXE)] + lld, check=True)
            subprocess.run([os.path.join(d, "s" + pgo_merge.EXE)], check=True, cwd=ref, env=dict(os.environ, LLVM_PROFILE_FILE="ref.profraw"))
            size_single = os.path.getsize(os.path.join(ref, "ref.profraw"))
            # Single snapshot (may differ slightly due to extra helper functions in t.c, but must stay << 2x single)
            self.assertLess(size_multi, size_single * 2 + 4096)
            # Leaving a truncated .part temp file next to the good .profraw must be ignored by merge
            put(os.path.join(run, raws[0] + ".part"), b"truncated-half-written-snapshot")
            out = os.path.join(d, "o.profdata")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(pgo_merge.main([out, run]), 0)
            tool = pgo_merge.find_tool()
            show = subprocess.run([tool, "show", "--function=hot", "--counts", out], capture_output=True, text=True, check=True).stdout
            # Mirrors host/posix/prof.c and host/win/prof.c: hot() ran twice (100 + 200), NOT summed across 3 writes.
            counts = []
            fc = re.search(r"Function count:\s*(\d+)", show)
            if fc:
                counts.append(int(fc.group(1)))
            bc = re.search(r"Block counts:\s*\[([^\]]+)\]", show)
            self.assertIsNotNone(bc, show)
            counts.extend(int(x.strip()) for x in bc.group(1).split(",") if x.strip())
            self.assertEqual(sorted(counts), [2, 300], show)


if __name__ == "__main__":
    unittest.main()
