"""Unit tests for scripts/progress.py and the three callers' wiring of it (--progress-json, converter_progress.json).

The weights are source bytes, so a 25 MB chunk moves the bar and a 40 KB host file does not. The rate is a
smoothed throughput, and a seeded AFTERGLOW_OBJCACHE hit must count as done without ever being a rate sample.
"""
import contextlib
import ctypes
import importlib.util
import io
import json
import os
import shutil
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts"))
import progress  # noqa: E402


class Clock:
    """A monotonic clock the test moves by hand."""

    def __init__(self):
        self.t = 0.0

    def __call__(self):
        return self.t


class TestWeight(unittest.TestCase):
    def test_bytes_missing_and_empty(self):
        with tempfile.TemporaryDirectory() as d:
            big = os.path.join(d, "code_000.c")
            with open(big, "wb") as f:
                f.write(b"x" * 4096)
            empty = os.path.join(d, "empty.c")
            open(empty, "wb").close()
            self.assertEqual(progress.weight(big), 4096)
            self.assertEqual(progress.weight(empty), 1)                     # (a weight of 0 would divide by it)
            self.assertEqual(progress.weight(os.path.join(d, "gone.c")), 1)  # (vanished between plan and build)


class TestFmtTime(unittest.TestCase):
    def test_scales(self):
        self.assertEqual(progress.fmt_time(0), "0s")
        self.assertEqual(progress.fmt_time(47.4), "47s")
        self.assertEqual(progress.fmt_time(59.6), "1m00s")
        self.assertEqual(progress.fmt_time(130), "2m10s")
        self.assertEqual(progress.fmt_time(3599), "59m59s")
        self.assertEqual(progress.fmt_time(3900), "1h05m")


class TestCompile(unittest.TestCase):
    def test_percent_is_weighted_not_counted(self):
        """A 100-byte target and a 1-byte one: the small one is 1% of the build, not 50%."""
        c = progress.Compile(2, 101, clock=Clock())
        c.add(1)
        self.assertEqual(c.percent(), 1)
        c.add(100)
        self.assertEqual(c.percent(), 100)

    def test_rate_is_a_rolling_window_but_never_below_the_average(self):
        clock = Clock()
        c = progress.Compile(4, 1000.0, clock=clock)
        clock.t = 10.0                    # (100 B in the 10 s since the phase began)
        self.assertEqual(c.add(100), "[  1/  4  10% ETA 1m30s]")
        self.assertAlmostEqual(c.rate, 10.0)
        self.assertAlmostEqual(c.eta, 90.0)
        clock.t = 12.0                    # (200 B in 12 s: the window's own rate is the faster one)
        c.add(100)
        self.assertAlmostEqual(c.rate, 200 / 12.0)
        self.assertAlmostEqual(c.eta, 800 / (200 / 12.0))
        clock.t = 40.0                    # (100 B in the last 28 s is under 300 B in 40 s: the average holds the rate up)
        c.add(100)
        self.assertAlmostEqual(c.rate, 300 / 40.0)
        self.assertAlmostEqual(c.eta, 700 / (300 / 40.0))

    def test_a_seeded_hit_does_not_disturb_a_running_rate(self):
        clock = Clock()
        c = progress.Compile(3, 1000.0, clock=clock)
        clock.t = 10.0
        c.add(100)                        # (10 B/s)
        clock.t = 20.0
        c.add(900, seeded=True)           # (900 B for free: done, but the rate stays and only the ETA falls)
        self.assertAlmostEqual(c.rate, 10.0)
        self.assertAlmostEqual(c.eta, 0.0)
        self.assertEqual(c.percent(), 100)

    def test_seeded_hits_count_as_done_but_never_as_rate(self):
        clock = Clock()
        c = progress.Compile(3, 100.0, clock=clock)
        clock.t = 1.0
        self.assertEqual(c.add(40, seeded=True), "[  1/  3  40% ETA    --]")
        self.assertEqual(c.seeded, 1)
        self.assertEqual(c.rate, 0.0)
        self.assertIsNone(c.eta)                                   # (no throughput to divide by yet)
        clock.t = 11.0
        c.add(10)                                                 # (10 B in 11 s, not the seeded 50 B)
        self.assertAlmostEqual(c.rate, 10 / 11.0)
        self.assertAlmostEqual(c.eta, 50 / (10 / 11.0))

    def test_single_target(self):
        clock = Clock()
        c = progress.Compile(1, 500, clock=clock)
        clock.t = 5.0
        c.add(500)
        self.assertEqual(c.percent(), 100)
        self.assertEqual(c.eta, 0.0)
        self.assertEqual((c.state()["done"], c.state()["total"]), (1, 1))

    def test_no_targets(self):
        """Nothing due: the bar is empty while the phase runs and complete once the link has had its say."""
        c = progress.Compile(0, 0, clock=Clock())
        self.assertEqual(c.percent(), 0)
        c.linking()
        c.finish()
        st = c.state()
        self.assertEqual((st["done"], st["total"], st["finished"]), (0, 0, True))
        self.assertEqual((st["step"], st["percent"]), ("link", 100))

    def test_link_step_ends_the_compile_and_clears_the_eta(self):
        clock = Clock()
        c = progress.Compile(2, 20, clock=clock)
        clock.t = 2.0
        c.add(10)
        self.assertEqual(c.state()["step"], "compile")
        self.assertIsNotNone(c.eta)
        c.linking()
        st = c.state()
        self.assertEqual((st["step"], st["eta_seconds"], st["finished"]), ("link", None, False))
        c.finish()
        self.assertEqual((c.state()["step"], c.state()["finished"]), ("link", True))

    def test_slow_chunk_waves_keep_the_eta_within_striking_distance(self):
        """Four 100 s chunks land every 160 s: a window collapsing into the gap read 7x the real 160 s."""
        clock = Clock()
        c = progress.Compile(12, 1200.0, jobs=4, clock=clock)
        worst = 0.0
        for wave in (1, 2, 3):
            clock.t = wave * 160.0
            for _ in range(4):
                c.add(100.0)
                true_left = (3 - wave) * 160.0
                if wave > 1 and true_left:
                    self.assertGreater(c.eta, 0.0)            # (work is left: an ETA of 0 s is the collapsed window)
                    worst = max(worst, c.eta / true_left)
        self.assertLessEqual(worst, 2.0)


class TestJsonState(unittest.TestCase):
    KEYS = {"step", "done", "total", "percent", "eta_seconds", "elapsed", "seeded", "jobs", "target", "finished", "failed"}

    def test_contract_and_atomic_write(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "progress.json")
            clock = Clock()
            c = progress.Compile(2, 20, target="/w/duskbloods_game", jobs=4, path=path, clock=clock)
            with open(path) as f:
                st = json.load(f)
            self.assertEqual(set(st), self.KEYS)
            self.assertIs(st["failed"], False)
            self.assertEqual(st["step"], "compile")                 # (as converter_progress.json has it)
            self.assertEqual((st["done"], st["total"], st["percent"], st["finished"]), (0, 2, 0, False))
            clock.t = 2.0
            c.add(10)
            with open(path) as f:
                st = json.load(f)
            self.assertEqual((st["done"], st["percent"], st["eta_seconds"], st["elapsed"]), (1, 50, 2.0, 2.0))
            self.assertEqual((st["jobs"], st["target"]), (4, "/w/duskbloods_game"))
            c.add(10)
            c.finish()
            with open(path) as f:
                st = json.load(f)
            self.assertEqual((st["done"], st["percent"], st["finished"]), (2, 100, True))
            self.assertEqual(os.listdir(d), ["progress.json"])      # (no .tmp left behind)

    def test_reset_starts_a_scan_and_drops_the_last_run(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "progress.json")
            with open(path, "w") as f:
                json.dump({"step": "link", "done": 2, "total": 2, "percent": 100, "finished": True, "failed": False}, f)
            progress.reset(path)
            with open(path) as f:
                st = json.load(f)
            self.assertEqual(set(st), self.KEYS)
            self.assertEqual((st["step"], st["done"], st["total"], st["percent"], st["eta_seconds"],
                              st["elapsed"], st["seeded"], st["jobs"], st["target"], st["finished"], st["failed"]),
                             ("scan", 0, 0, 0, None, 0.0, 0, 0, None, False, False))
            self.assertEqual(os.listdir(d), ["progress.json"])

    def test_fail_marks_the_last_state_with_the_exit_code(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "progress.json")
            progress.reset(path)
            progress.fail(path, 7)
            with open(path) as f:
                st = json.load(f)
            self.assertEqual((st["step"], st["finished"], st["failed"], st["exit_code"]), ("scan", False, True, 7))

    def test_unwritable_path_warns_once_and_keeps_going(self):
        err = io.StringIO()
        with tempfile.TemporaryDirectory() as d, contextlib.redirect_stderr(err):
            c = progress.Compile(2, 2, path=os.path.join(d, "no", "such", "progress.json"), clock=Clock())
            c.add(1)
            c.add(1)
        self.assertEqual(err.getvalue().count("progress: cannot write"), 1)
        self.assertIsNone(c.path)
        self.assertEqual(c.percent(), 100)


class TestCheckState(unittest.TestCase):
    """build.check_state: the --check verdict from the exe, its build stamp and object mtimes."""

    STAMP = {"gen": "g1", "knobs": ["wt"], "chunk_cflags": ["-O2"]}

    def check(self, d, built, objs=(), n_compile=0, make_exe=True, version_changed=False):
        import build
        exe = os.path.join(d, "duskbloods_game")
        if make_exe:
            with open(exe, "wb"):
                pass
            os.utime(exe, (1_700_000_000, 1_700_000_000))
        if built is not None:
            with open(exe + ".build.json", "w") as f:
                json.dump(built, f)
        paths = []
        for name, mtime in objs:
            p = os.path.join(d, name)
            with open(p, "wb"):
                pass
            os.utime(p, (mtime, mtime))
            paths.append(p)
        return build.check_state(exe, self.STAMP, paths, n_compile, version_changed)

    def test_up_to_date(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(self.check(d, self.STAMP, [("a.o", 1_699_999_000)]),
                             {"compile": 0, "relink": False, "gen_changed": False, "version_changed": False})

    def test_missing_exe(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(self.check(d, self.STAMP, make_exe=False),
                             {"compile": 0, "relink": True, "gen_changed": False, "version_changed": False})

    def test_stale_object_newer_than_exe(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(self.check(d, self.STAMP, [("a.o", 1_700_000_100)]),
                             {"compile": 0, "relink": True, "gen_changed": False, "version_changed": False})

    def test_stamp_mismatch(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(self.check(d, {"gen": "g1", "knobs": ["off"], "chunk_cflags": ["-O2"]}),
                             {"compile": 0, "relink": True, "gen_changed": False, "version_changed": False})

    def test_gen_changed(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(self.check(d, {"gen": "g2", "knobs": ["wt"], "chunk_cflags": ["-O2"]}),
                             {"compile": 0, "relink": True, "gen_changed": True, "version_changed": False})

    def test_compile_count_forces_relink(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(self.check(d, self.STAMP, n_compile=3),
                             {"compile": 3, "relink": True, "gen_changed": False, "version_changed": False})

    def test_version_change_forces_relink(self):
        # (--check cannot stamp the header: the objects it would recompile are reported instead)
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(self.check(d, self.STAMP, version_changed=True),
                             {"compile": 0, "relink": True, "gen_changed": False, "version_changed": True})


class TestSeededJob(unittest.TestCase):
    """compile_job answers "seeded" without compiling, in 0.0 s: that is what keeps the hit out of the rate."""

    def test_cache_hit_returns_seeded_and_never_runs_the_command(self):
        import build
        with tempfile.TemporaryDirectory() as d:
            src_path = os.path.join(d, "code_000.c")
            with open(src_path, "w") as f:
                f.write("int x;\n")
            obj = os.path.join(d, "code_000.o")
            cache = os.path.join(d, "cache")
            os.makedirs(cache)
            with mock.patch.object(build, "OBJ_CACHE", cache):
                key = build.object_key(src_path, ["-O2"], [])
                with open(build.cache_path(key), "wb") as f:
                    f.write(b"cached object")
                how, s, err, elap = build.compile_job(["this-command-must-not-run"], src_path, obj, key)
                self.assertEqual((how, elap, err), ("seeded", 0.0, None))
                with open(obj, "rb") as f:
                    self.assertEqual(f.read(), b"cached object")             # (put in place, not compiled)
                with open(obj + ".sha1") as f:
                    self.assertEqual(f.read(), key)                          # (stamped, so needs_build skips it)
                self.assertIsNone(build.cache_path(key).startswith(obj) or None)


class TestLinkOrdering(unittest.TestCase):
    """The JSON covers the link: step "link" before the linker runs, and finished only after it succeeded."""

    def source(self, name):
        here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        with open(os.path.join(here, "scripts", name)) as f:
            return f.read()

    def test_link_is_inside_the_step_and_finish_follows_success(self):
        for name in ("build.py", "build_vk.py"):
            src = self.source(name)
            run = src.index("subprocess.run(link_cmd")
            self.assertLess(src.index("prog.linking()"), run, name)        # (no compile-era "finished": true)
            self.assertEqual(src.count("prog.finish()"), 1, name)
            self.assertGreater(src.index("prog.finish()"), src.index("Successfully linked"), name)

    def test_progress_object_exists_with_nothing_to_build(self):
        for name in ("build.py", "build_vk.py"):
            src = self.source(name)
            self.assertLess(src.index("prog = progress.Compile("), src.index("if to_compile:"), name)


class TestScriptWiring(unittest.TestCase):
    """Both build scripts take the flag, and fall back to the env var a launcher can set instead."""

    def args(self, module, argv):
        with mock.patch.object(sys, "argv", argv):
            return module.parse_args()

    def test_flag_and_env_var(self):
        import build
        import build_vk
        for module, name in ((build, "build.py"), (build_vk, "build_vk.py")):
            self.assertEqual(self.args(module, [name, "--progress-json", "/x/p.json"]).progress_json, "/x/p.json")
            with mock.patch.dict(os.environ, {progress.ENV: "/x/env.json"}):
                self.assertEqual(self.args(module, [name]).progress_json, "/x/env.json")
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop(progress.ENV, None)
                self.assertIsNone(self.args(module, [name]).progress_json)


def load_agconvert(path):
    """scripts/converter/agconvert.py as a module: its own folder is not on sys.path, and it imports no game at load."""
    spec = importlib.util.spec_from_file_location("agconvert_under_test", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestMingwFlags(unittest.TestCase):
    def test_partial_link_unresolved_flag_by_toolchain(self):
        import win_build
        with mock.patch.dict(os.environ, {"RX_TARGET": "windows", "AFTERGLOW_MINGW": "/mingw"}, clear=False):
            self.assertEqual(win_build.unresolved_flags(), ["-Wl,--Xlink=/FORCE:UNRESOLVED"])
        with mock.patch.dict(os.environ, {"RX_TARGET": "windows", "AFTERGLOW_MINGW": ""}, clear=False):
            self.assertEqual(win_build.unresolved_flags(), ["-Wl,/FORCE:UNRESOLVED"])


class TestBuildVkPaths(unittest.TestCase):
    """Windows cross builds resolve headers from env -> RX_WIN_SYSROOT -> the Linux Nix fallback."""

    def test_env_then_sysroot_paths(self):
        import build_vk
        with tempfile.TemporaryDirectory() as d:
            for n in ("vulkan", "spirv", "vma"):
                os.makedirs(os.path.join(d, n, "include"))
            with mock.patch.dict(os.environ, {"RX_WIN_SYSROOT": d}, clear=True):
                self.assertEqual(build_vk.get_win_paths(),
                                 (os.path.join(d, "vulkan"), os.path.join(d, "spirv"), os.path.join(d, "vma"), ""))
            with mock.patch.dict(os.environ, {"RX_WIN_SYSROOT": d, "VULKAN_HEADERS_DIR": os.path.join(d, "vulkan"),
                                              "SPIRV_HEADERS_DIR": os.path.join(d, "spirv"),
                                              "VMA_DIR": os.path.join(d, "vma"),
                                              "VULKAN_LOADER_DIR": "/loader"}, clear=True):
                self.assertEqual(build_vk.get_win_paths(),
                                 (os.path.join(d, "vulkan"), os.path.join(d, "spirv"), os.path.join(d, "vma"),
                                  "/loader"))

    def test_cross_build_falls_back_to_nix_paths(self):
        import build_vk
        nix = ("/nix/vk", "/nix/spirv", "/nix/vma", "/nix/loader")
        with mock.patch.dict(os.environ, {}, clear=True), \
             mock.patch.object(build_vk, "get_nix_paths", return_value=nix) as fallback:
            self.assertEqual(build_vk.get_win_paths(), nix)
            fallback.assert_called_once_with()

    def test_missing_paths_on_windows_stop_clearly(self):
        import build_vk
        with mock.patch.dict(os.environ, {}, clear=True), \
             mock.patch.object(build_vk, "WINDOWS", True):
            with self.assertRaises(SystemExit) as cm:
                build_vk.get_win_paths()
            self.assertIn("VULKAN_HEADERS_DIR", str(cm.exception))

    def test_cross_build_merges_explicit_dirs_with_nix_fallback(self):
        import build_vk
        nix = ("/nix/vk", "/nix/spirv", "/nix/vma", "/nix/loader")
        with tempfile.TemporaryDirectory() as d:
            vma = os.path.join(d, "vma")
            os.makedirs(vma)
            with mock.patch.dict(os.environ, {"VMA_DIR": vma}, clear=True), \
                 mock.patch.object(build_vk, "WINDOWS", False), \
                 mock.patch.object(build_vk, "get_nix_paths", return_value=nix) as fallback:
                self.assertEqual(build_vk.get_win_paths(), ("/nix/vk", "/nix/spirv", vma, "/nix/loader"))
                fallback.assert_called_once_with()
            root = os.path.join(d, "sysroot")
            os.makedirs(os.path.join(root, "vulkan", "include"))
            with mock.patch.dict(os.environ, {"RX_WIN_SYSROOT": root}, clear=True), \
                 mock.patch.object(build_vk, "WINDOWS", False), \
                 mock.patch.object(build_vk, "get_nix_paths", return_value=nix):
                self.assertEqual(build_vk.get_win_paths(),
                                 (os.path.join(root, "vulkan"), "/nix/spirv", "/nix/vma", "/nix/loader"))


class TestRspPaths(unittest.TestCase):
    """llvm-mingw's clang driver reads backslashes in response files as escapes, so link/archive rsp entries use /."""

    def test_backslash_windows_paths_use_forward_slashes_only_for_mingw(self):
        import build
        import build_vk
        paths = [r"C:\dusk\sa\gen\code_000.o", r"D:\bundle\prebuilt\obj\cpp_gparam_fx_ooz.o"]
        want_mingw = '"C:/dusk/sa/gen/code_000.o"\n"D:/bundle/prebuilt/obj/cpp_gparam_fx_ooz.o"\n'
        want_msvc = '"C:\\dusk\\sa\\gen\\code_000.o"\n"D:\\bundle\\prebuilt\\obj\\cpp_gparam_fx_ooz.o"\n'
        for mod in (build, build_vk):
            self.assertEqual(mod.rsp_text(paths, True), want_mingw)
            self.assertEqual(mod.rsp_text(paths, False), want_msvc)


class TestConverterProgress(unittest.TestCase):
    """agconvert.py's converter_progress.json: progress.Compile's JSON, so the launcher sees the same steps as build.py."""

    def setUp(self):
        here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        self.src_path = os.path.join(here, "scripts", "converter", "agconvert.py")
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.bundle = os.path.join(tmp.name, "bundle")          # (b/src/scripts/progress.py: the bundle's own source)
        os.makedirs(os.path.join(self.bundle, "src", "scripts"))
        self.progress_copy = os.path.join(self.bundle, "src", "scripts", "progress.py")
        shutil.copy2(os.path.join(here, "scripts", "progress.py"), self.progress_copy)
        self.out = os.path.join(tmp.name, "out")
        os.makedirs(self.out)
        self.path = os.path.join(self.out, "converter_progress.json")
        saved = sys.modules.pop("progress", None)                # (so the helper's import is the one under test)
        if saved is not None:
            self.addCleanup(sys.modules.__setitem__, "progress", saved)
        self.mod = load_agconvert(self.src_path)

    def state(self):
        with open(self.path) as f:
            return json.load(f)

    def test_json_goes_compile_link_finished_and_is_written_by_rename(self):
        prog = self.mod.converter_progress(self.bundle, self.out, 4)
        self.assertEqual(sys.modules["progress"].__file__, self.progress_copy)   # (the bundle's source, not the repo's)
        st = self.state()
        self.assertEqual((st["step"], st["done"], st["total"], st["finished"]), ("compile", 0, 0, False))
        self.assertEqual((st["jobs"], st["target"]), (4, os.path.join(self.out, "duskbloods_game.exe")))
        prog.plan(2, 20)                                       # (the size compile_all's scan found, after the object)
        prog.add(10)
        st = self.state()
        self.assertEqual((st["step"], st["done"], st["total"], st["percent"]), ("compile", 1, 2, 50))
        prog.linking()
        st = self.state()
        self.assertEqual((st["step"], st["finished"], st["percent"], st["eta_seconds"]), ("link", False, 50, None))
        prog.finish()
        self.assertEqual((self.state()["step"], self.state()["finished"]), ("link", True))
        self.assertEqual(os.listdir(self.out), ["converter_progress.json"])      # (no .tmp: rewritten by rename)

    def test_nothing_to_compile_still_reaches_the_link(self):
        """A second run has every object: the JSON must say link and finished, not stay at the compile step."""
        prog = self.mod.converter_progress(self.bundle, self.out)
        prog.plan(0, 1)
        self.assertEqual(self.state()["percent"], 0)
        prog.linking()
        prog.finish()
        st = self.state()
        self.assertEqual((st["step"], st["done"], st["total"], st["percent"], st["finished"]), ("link", 0, 0, 100, True))

    def test_the_wiring_moves_the_json_around_the_real_steps(self):
        src = self.source()
        self.assertEqual(src.count('"converter_progress.json"'), 1)   # (one owner: the helper's path)
        self.assertNotIn('"converter_progress.json"), "w")', src)     # (no per-file open(): progress.Compile writes it)
        self.assertEqual(src.count("prog.add("), 1)
        plan = next(l for l in src.splitlines() if l.strip().startswith("prog.plan("))
        scan = next(l for l in src.splitlines() if l.strip().startswith("total_bytes = sum("))
        self.assertEqual(len(plan) - len(plan.lstrip()), len(scan) - len(scan.lstrip()))   # (not inside a guard)
        loop = next(l for l in src.splitlines() if "_as_done(" in l and l.lstrip().startswith("for "))
        self.assertLess(src.index(plan), src.index(loop.strip()))   # (planned before the first file finishes)
        self.assertLess(src.index("prog.linking()"), src.index("rc = subprocess.run(cmd"))
        self.assertEqual(src.count("prog.finish()"), 1)
        self.assertGreater(src.index("prog.finish()"), src.index("Successfully linked"))
        self.assertIn("compile_all(b, man, out, jobs, st, a.march, prog)", src)
        self.assertIn("link(b, man, out, objs, prog)", src)

    def test_progress_is_imported_after_the_bundle_is_on_the_path(self):
        src = self.source()
        top = [l for l in src.splitlines() if l.startswith("import ") or l.startswith("from ")]
        self.assertNotIn("progress", " ".join(top))                   # (a frozen agconvert.exe has no copy to import)
        self.assertEqual(src.count("import progress"), 1)
        self.assertLess(src.index('sys.path[:0] = [os.path.join(b, "src", "scripts")]'), src.index("import progress"))

    def source(self):
        with open(self.src_path) as f:
            return f.read()


class TestConverterStdout(unittest.TestCase):
    """tools/launcher/src/convert.rs requires the compile line's sscanf("[%d/%d] %d%%") == 3 shape: it must not move."""

    LAUNCHER = "[%d/%d] %d%%"

    def sscanf(self, line):
        libc = ctypes.cdll.msvcrt if os.name == "nt" else ctypes.CDLL(None)
        n, m, p = ctypes.c_int(0), ctypes.c_int(0), ctypes.c_int(0)
        count = libc.sscanf(line.encode(), self.LAUNCHER.encode(), ctypes.byref(n), ctypes.byref(m), ctypes.byref(p))
        return count, (n.value, m.value, p.value)

    def test_the_compile_line_is_the_one_the_launcher_parses(self):
        m = load_agconvert(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                                        "scripts", "converter", "agconvert.py"))
        line = m.COMPILE_LINE % (7, 85, 14, "code_000.c", 2.25)
        self.assertEqual(line, "[  7/ 85]  14%  code_000.c  (compiler memory 2.2 GB)")
        self.assertEqual(self.sscanf(line), (3, (7, 85, 14)))

    def test_a_progress_head_first_line_would_not_parse(self):
        """progress.Compile.add()'s own head is not the launcher's line: the say() format must stay the literal."""
        head = progress.Compile(85, 100, clock=Clock()).add(14)
        self.assertEqual(self.sscanf(head), (2, (1, 85, 0)))   # (no "] %d%%": the launcher's 3 conversions fail)

    def test_lift_step_and_batch_count(self):
        clock = Clock()
        c = progress.Compile(100, 100, step="lift", clock=clock)
        clock.t = 2.0
        c.add(25, count=25)
        st = c.state()
        self.assertEqual((st["step"], st["done"], st["total"], st["percent"], st["eta_seconds"]), ("lift", 25, 100, 25, 6.0))



class TestScanSubstepsAndMemcap(unittest.TestCase):
    def test_scan_chunks_reads_once_and_ticks_per_chunk(self):
        import build
        with tempfile.TemporaryDirectory() as d:
            c0 = os.path.join(d, "code_000.c")
            c1 = os.path.join(d, "code_001.c")
            with open(c0, "w") as f:
                f.write("void f_80001000(Ctx *c) {\n}\nvoid f_81c11d30(Ctx *c) {\n}\n")
            with open(c1, "w") as f:
                f.write("void f_84452280(Ctx *__restrict c) {\n}\nvoid f_84568500(Ctx *__restrict c) {\n}\n")
            seen = []
            located, tex, a62 = build.scan_chunks(d, [0x80001000], on_chunk=seen.append)
            self.assertEqual(len(seen), 2)
            self.assertEqual(located[0x80001000], (c0, 1))
            self.assertEqual(tex, c0)
            self.assertEqual(a62[build.A62_FIX5_SITES[0][0]], c1)
            self.assertEqual(a62[build.A62_FIX5_SITES[1][0]], c1)

    def test_write_if_changed_keeps_mtime_when_identical(self):
        import build
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "code_000.c")
            dst = os.path.join(d, "dst.c")
            with open(src, "w") as f:
                f.write("src\n")
            os.utime(src, (1000, 1000))
            build._write_if_changed(dst, src, "hello\n")
            os.utime(dst, (2000, 2000))
            build._write_if_changed(dst, src, "hello\n")
            self.assertEqual(int(os.path.getmtime(dst)), 2000)
            build._write_if_changed(dst, src, "changed\n")
            self.assertNotEqual(int(os.path.getmtime(dst)), 2000)

    def test_jobs_memcap_distinguishes_heavy_and_light_builds(self):
        import build
        with tempfile.NamedTemporaryFile("w") as f:
            f.write("MemAvailable:    4500000 kB\n")
            f.flush()
            with mock.patch.dict(os.environ, {"AFTERGLOW_JOBS_MEMCAP": "1"}):
                self.assertEqual(build.jobs_memcap(12, meminfo_path=f.name), 1)
                self.assertEqual(build.jobs_memcap(12, meminfo_path=f.name, per_job_gb=build.LIGHT_MEM_PER_JOB_GB), 12)

    def test_translator_stamp_invokes_on_file_per_source(self):
        import build_vk
        repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        ticks = []
        _, n, _ = build_vk.translator_stamp(repo, (), on_file=lambda: ticks.append(1))
        self.assertEqual(len(ticks), n)


    def test_splice_helpers_fail_fast_when_scan_misses(self):
        import build
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(SystemExit) as cm:
                build.build_texpool_extra_chunk(d, os.path.join(d, "h"), None)
            self.assertIn("f_81c11d30", str(cm.exception))
            with self.assertRaises(SystemExit) as cm:
                build.build_a62_fix5_chunks(d, os.path.join(d, "h"), {})
            self.assertIn("A62 fix5", str(cm.exception))


    def test_needs_build_detects_source_tree_switch_even_when_mtime_is_old(self):
        import build
        import build_vk
        with tempfile.TemporaryDirectory() as d:
            old_dir = os.path.join(d, "old")
            new_dir = os.path.join(d, "new")
            os.makedirs(old_dir)
            os.makedirs(new_dir)
            old_src = os.path.join(old_dir, "hos_patches.c")
            new_src = os.path.join(new_dir, "hos_patches.c")
            obj = os.path.join(d, "hos_patches.o")
            for p in (old_src, new_src, obj):
                with open(p, "w") as f:
                    f.write("int x;\n")
            os.utime(old_src, (1, 1))
            os.utime(new_src, (1, 1))
            os.utime(obj, (2000, 2000))
            with open(obj + ".d", "w") as f:
                f.write(f"{obj}: {old_src}\n")
            self.assertFalse(build.needs_build(old_src, obj))
            self.assertTrue(build.needs_build(new_src, obj))
            self.assertFalse(build_vk.needs_build(old_src, obj))
            self.assertTrue(build_vk.needs_build(new_src, obj))

    def test_needs_build_with_a_key_trusts_only_the_stamp(self):
        import build
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "a.c")
            obj = os.path.join(d, "a.o")
            for p in (src, obj):
                with open(p, "w") as f:
                    f.write("int x;\n")
            with open(obj + ".d", "w") as f:
                f.write(f"{obj}: {src}\n")
            os.utime(src, (1, 1))
            self.assertFalse(build.needs_build(src, obj))              # (no key: mtimes say it is fresh)
            self.assertTrue(build.needs_build(src, obj, key="new"))    # (never stamped)
            build.write_stamp(obj, "old")
            self.assertTrue(build.needs_build(src, obj, key="new"))
            build.write_stamp(obj, "new")
            self.assertFalse(build.needs_build(src, obj, key="new"))
            self.assertTrue(build.needs_build(src, obj, force=True, key="new"))


    def test_cleanup_tmp_and_watch_parent_kills_group_on_stdin_eof(self):
        import progress
        import signal
        import subprocess
        import time

        with tempfile.TemporaryDirectory() as d:
            obj = os.path.join(d, "code_000.o")
            dep = os.path.join(d, "code_000.o.d")
            tmp_staging = os.path.join(d, "code_000.o.tmp42")
            prog_json = os.path.join(d, "build-progress.json")
            prog_tmp = os.path.join(d, "build-progress.json.tmp42")
            for p in (obj, dep, tmp_staging, prog_json, prog_tmp):
                with open(p, "w") as f:
                    f.write("x")

            progress.cleanup_tmp(d)
            self.assertTrue(os.path.exists(obj))
            self.assertTrue(os.path.exists(dep))
            self.assertFalse(os.path.exists(tmp_staging))
            self.assertTrue(os.path.exists(prog_json))
            self.assertFalse(os.path.exists(prog_tmp))

            if os.name == "nt":
                return
            pid_file = os.path.join(d, "sub.pid")
            env = dict(os.environ, AFTERGLOW_WATCH_STDIN="1", PYTHONPATH=os.path.dirname(progress.__file__))
            code = (
                "import progress, subprocess, sys, time; "
                f"progress.watch_parent(lambda: {prog_json!r}); "
                f"open({prog_tmp!r}, 'w').write('t'); "
                "p = subprocess.Popen(['sleep', '30'], stdin=subprocess.DEVNULL); "
                f"open({pid_file!r}, 'w').write(str(p.pid)); "
                "sys.stdout.write('ready\\n'); sys.stdout.flush(); "
                "time.sleep(30)"
            )
            proc = subprocess.Popen(
                [sys.executable, "-c", code],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
                start_new_session=True,
                text=True,
            )
            try:
                line = proc.stdout.readline().strip()
                self.assertEqual(line, "ready", proc.stderr.read() if not line else "")
                with open(pid_file) as pf:
                    sub_pid = int(pf.read().strip())
                # Closing stdin simulates launcher process exit / crash / SIGKILL.
                proc.stdin.close()
                rc = proc.wait(timeout=5)
                self.assertNotEqual(rc, 0)
                time.sleep(0.25)
                self.assertFalse(os.path.exists(prog_json))
                self.assertFalse(os.path.exists(prog_tmp))
                self.assertTrue(os.path.exists(obj))
                proc_dir = f"/proc/{sub_pid}"
                if os.path.exists(proc_dir):
                    with self.assertRaises(ProcessLookupError):
                        os.kill(sub_pid, 0)
            finally:
                if proc.poll() is None:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
                for s in (proc.stdin, proc.stdout, proc.stderr):
                    if s:
                        s.close()


if __name__ == "__main__":
    unittest.main()
