"""Unit tests for build_lib.py: the host export lists, the game stub filter and the generated entry table.

These are the pieces of --lib that a wrong byte can break silently: a malformed export list stops the
launcher link, a stub that is not filtered collides with the host, and a table field the entry forgets
is a null call at runtime. Only the plugin table tests compile, and only with clang on PATH.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
sys.path.insert(0, os.path.join(ROOT, "lifter"))
import addr_hooks  # noqa: E402
import build_lib  # noqa: E402



class TestHostGen(unittest.TestCase):
    def test_extern_dirty_arrays_are_removed_and_macros_injected(self):
        src = (
            "#ifndef A64_H\n#define A64_H\n"
            "extern uint8_t a64_dirty[1 << 20];\n"
            "extern uint8_t a64_dirty_sum[1 << 20];\n"
            "static inline void mark(uint64_t a) { a64_dirty[a >> 12] = 1; }\n"
            "#endif\n"
        )
        with tempfile.TemporaryDirectory() as d:
            gen, out = os.path.join(d, "gen"), os.path.join(d, "host")
            os.makedirs(gen)
            with open(os.path.join(gen, "a64.h"), "w") as f:
                f.write(src)
            build_lib.write_host_gen(gen, out)
            got = open(os.path.join(out, "a64.h")).read()
        self.assertNotIn("extern uint8_t a64_dirty", got)
        self.assertIn("extern uint8_t *afterglow_host_a64_dirty;", got)
        self.assertIn("#define a64_dirty afterglow_host_a64_dirty", got)
        self.assertIn("#define a64_dirty_sum afterglow_host_a64_dirty_sum", got)
        self.assertLess(got.index("#define A64_H"), got.index("afterglow_host_a64_dirty"))
        self.assertIn("static inline void mark", got)


class TestHostExports(unittest.TestCase):
    def test_exact_linker_syntax_and_macos_underscores(self):
        syms = ["afterglow_host_set_api", "hos_kraken_decode", "hos_main"]
        with tempfile.TemporaryDirectory() as d:
            lib = os.path.join(d, "lib")
            with mock.patch.object(build_lib, "_nm_defined", return_value=syms):
                got = build_lib.write_host_exports(["unused.o"], lib)
            self.assertEqual(got, syms)
            exports = open(os.path.join(lib, "afterglow_host.exports")).read()
            self.assertEqual(exports,
                             "{\n    afterglow_host_set_api;\n    hos_kraken_decode;\n    hos_main;\n};\n")
            definition = open(os.path.join(lib, "afterglow_host.def")).read()
            self.assertEqual(definition,
                             "EXPORTS\n    afterglow_host_set_api\n    hos_kraken_decode\n    hos_main\n")
            mac = open(os.path.join(lib, "afterglow_host.exports.macos")).read()
            self.assertEqual(mac, "_afterglow_host_set_api\n_hos_kraken_decode\n_hos_main\n")

    def test_paths_are_named_per_platform(self):
        d, a, exports, definition, mac = build_lib.paths("/w", False)
        self.assertEqual((os.path.basename(a), os.path.basename(definition), os.path.basename(mac)),
                         ("libafterglow_host.a", "afterglow_host.def", "afterglow_host.exports.macos"))
        self.assertTrue(exports.endswith("afterglow_host.exports"))
        d, a, _e, _d, _m = build_lib.paths("/w", True)
        self.assertEqual(os.path.basename(a), "afterglow_host.lib")


class TestNmDefined(unittest.TestCase):
    FAKE_NM = """\
.weak.hos_spawn_tour_frame.default.imp__ZN2nn2vi10InitializeEv A 0 0
.refptr.hos_spawn_tour_frame R 0 0
hos_spawn_tour_frame W 0 0
.weak.hos_plugin_module_count.default R 0 0
hos_plugin_module_count W 0 0
keep_strong T 0 0
skip_undef U 0 0
.weak.also_strong.default.some_anchor A 0 0
also_strong W 0 0
also_strong T 0 0
.weak.nonzero_alias.default.some_anchor A 10 0
nonzero_alias W 0 0
plain_weak W 0 0
"""

    def test_drop_only_coff_weak_externals_with_absolute_zero_aliases(self):
        result = mock.Mock(returncode=0, stdout=self.FAKE_NM, stderr="")
        with mock.patch.object(build_lib, "_tool", return_value="/fake/llvm-nm"), \
             mock.patch.object(build_lib.subprocess, "run", return_value=result):
            got = build_lib._nm_defined([])
        self.assertEqual(got, [
            "also_strong",
            "hos_plugin_module_count",
            "keep_strong",
            "nonzero_alias",
            "plain_weak",
        ])


class TestArchiveResponseFile(unittest.TestCase):
    def test_long_object_list_goes_through_response_file(self):
        objs = [r"C:\work\vk_build\obj\%04d_%s.o" % (i, "x" * 70) for i in range(500)]
        self.assertGreater(len("\n".join(objs)), 32767)
        for win_msvc, tool in ((False, "llvm-ar"), (True, "llvm-lib")):
            with self.subTest(win_msvc=win_msvc), tempfile.TemporaryDirectory() as d:
                out = os.path.join(d, "lib", "afterglow.lib" if win_msvc else "libafterglow.a")
                with mock.patch.object(build_lib, "_tool", return_value="/fake/" + tool), \
                     mock.patch.object(build_lib.subprocess, "run") as run:
                    run.return_value = mock.Mock(returncode=0, stdout="", stderr="")
                    build_lib.make_archive(out, objs, win_msvc=win_msvc, mac=False)
                cmd = run.call_args.args[0]
                rsp = out + ".rsp"
                self.assertEqual(cmd[-1], "@" + rsp)
                self.assertEqual(len(cmd), 4)
                self.assertLess(len(" ".join(cmd)), 32767)
                body = open(rsp, encoding="utf-8").read()
                expected = "".join('"%s"\n' % o.replace("\\", "/") for o in objs)
                self.assertEqual(body, expected)
                self.assertGreater(len(expected), 32767)


class TestGameStubs(unittest.TestCase):
    SRC = (
        "/* _ZN2nn2ro13GetBufferSizeEPmPKv */\n"
        "__attribute__((weak)) void imp__ZN2nn2ro13GetBufferSizeEPmPKv(Ctx *c) { a64_unimplemented(c, \"x\", 0); }\n"
        "/* _ZN2nn6socket4RecvEiPvmNS0_7MsgFlagE */\n"
        "__attribute__((weak)) void imp__ZN2nn6socket4RecvEiPvmNS0_7MsgFlagE(Ctx *c) { a64_unimplemented(c, \"y\", 0); }\n"
        "void a64_unimplemented(Ctx *c, const char *sym, int *seen);\n"
    )

    def test_only_stubs_the_host_exports_are_removed(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "a64_stubs.c"), os.path.join(d, "gen_lib_stubs.c")
            with open(src, "w") as f:
                f.write(self.SRC)
            removed, kept = build_lib.filter_game_stubs(
                src, dst, {"imp__ZN2nn2ro13GetBufferSizeEPmPKv", "not_a_stub"})
            out = open(dst).read()
        self.assertEqual((removed, kept), (1, 1))
        self.assertNotIn("GetBufferSizeEPmPKv(Ctx", out)
        self.assertIn("RecvEiPvmNS0_7MsgFlagE(Ctx", out)
        self.assertIn("void a64_unimplemented", out)

    def test_weak_line_without_a_name_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "a64_stubs.c"), os.path.join(d, "out.c")
            with open(src, "w") as f:
                f.write("__attribute__((weak)) void imp_broken = 0;\n")
            with self.assertRaises(SystemExit):
                build_lib.filter_game_stubs(src, dst, set())


class TestGameRuntime(unittest.TestCase):
    SRC = (
        "#define A64_WEAK __attribute__((weak))\n"
        "A64_WEAK A64Fn a64_lookup_host(uint64_t addr) { (void)addr; return NULL; }\n"
        "A64_WEAK void a64_on_trap(Ctx *c, uint32_t insn, const char *why) {\n"
        "    if (insn) { fprintf(stderr, \"} not a brace\"); }\n"
        "    abort();\n"
        "}\n"
        "A64_WEAK int a64_keep(uint64_t x) { return x ? 1 : 0; }\n"
        "void a64_trap(Ctx *c) { a64_on_trap(c, 0, \"trap\"); }\n"
    )

    def test_only_weak_hooks_the_host_exports_are_removed(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "a64_rt.c"), os.path.join(d, "gen_lib_rt.c")
            with open(src, "w") as f:
                f.write(self.SRC)
            removed, kept = build_lib.filter_game_rt(
                src, dst, {"a64_lookup_host", "a64_on_trap", "not_a_hook"})
            out = open(dst).read()
        self.assertEqual((removed, kept), (2, 1))
        self.assertIn("A64Fn a64_lookup_host(uint64_t addr);", out)
        self.assertIn("void a64_on_trap(Ctx *c, uint32_t insn, const char *why);", out)
        self.assertNotIn("A64_WEAK A64Fn a64_lookup_host", out)
        self.assertNotIn("A64_WEAK void a64_on_trap", out)
        self.assertNotIn("abort();", out)
        self.assertIn("#define A64_WEAK", out)
        self.assertIn("A64_WEAK int a64_keep", out)
        self.assertIn("void a64_trap(Ctx *c) { a64_on_trap(c, 0, \"trap\"); }", out)

    def test_weak_declaration_without_body_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "a64_rt.c"), os.path.join(d, "gen_lib_rt.c")
            with open(src, "w") as f:
                f.write("A64_WEAK void a64_svc(Ctx *c, uint32_t imm);\n")
            with self.assertRaises(SystemExit):
                build_lib.filter_game_rt(src, dst, {"a64_svc"})


class TestGameSymbols(unittest.TestCase):
    def test_no_collision_returns_defined_count(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "afterglow_game.so")
            with mock.patch.object(build_lib, "_nm_defined",
                                   return_value=["a64_trap", "f_1", "hos_other"]) as nm:
                count = build_lib.check_game_symbols(path, {"a64_svc"})
        self.assertEqual(count, 3)
        nm.assert_called_once_with([path], extern_only=False)

    def test_collision_fails_naming_the_host_exported_symbols(self):
        path = "/tmp/afterglow_game.so"
        with mock.patch.object(build_lib, "_nm_defined",
                               return_value=["a64_on_trap", "a64_svc", "f_1"]) as nm:
            with self.assertRaises(SystemExit) as cm:
                build_lib.check_game_symbols(path, {"a64_on_trap", "a64_svc"})
        msg = str(cm.exception)
        self.assertIn("a64_svc", msg)
        self.assertIn("a64_on_trap", msg)
        self.assertNotIn("f_1", msg)
        nm.assert_called_once_with([path], extern_only=False)


class TestGameEntry(unittest.TestCase):
    def fields(self):
        src = open(os.path.join(ROOT, "host", "hos_game_api.h")).read()
        body = src.split("typedef struct AfterglowGameApi {", 1)[1].split("} AfterglowGameApi;", 1)[0]
        return re.findall(r"\b(p_[A-Za-z0-9_]+)\b", body)

    def test_every_table_field_is_initialised_and_the_entry_is_exported(self):
        fields = self.fields()
        self.assertEqual(len(fields), 47)
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "afterglow_game_entry.c")
            build_lib.write_game_entry(path)
            entry = open(path).read()
            definition = os.path.join(d, "afterglow_game.def")
            build_lib.write_game_def(definition)
            game_def = open(definition).read()
        for name in fields:
            self.assertIn("afterglow_game_api.%s =" % name, entry, name)
        self.assertIn("AG_GAME_API AfterglowGameApi afterglow_game_api;", entry)
        self.assertIn("afterglow_host_set_api(&afterglow_game_api);", entry)
        self.assertIn("return hos_main(argc, argv);", entry)
        self.assertIn("afterglow_game_api DATA", game_def)
        self.assertIn("afterglow_game_main", game_def)


class TestPluginTables(unittest.TestCase):
    """gen/a64_plugin.c's tables in --lib: the host reads them through the API table, never by its own definitions."""
    GEN = os.path.join(ROOT, "host", "hos_plugin_gen.c")

    def defaults(self):
        return [l for l in open(self.GEN).read().splitlines() if l.startswith("__attribute__((weak))")]

    def test_every_gen_table_is_in_the_api_and_the_entry(self):
        names = [re.search(r"\b(hos_\w+)", l).group(1) for l in self.defaults()]
        self.assertEqual(len(names), 9)
        self.assertEqual(names, build_lib.PLUGIN)
        self.assertEqual(self.defaults(), build_lib.PLUGIN_DEFAULTS)
        api = open(os.path.join(ROOT, "host", "hos_game_api.h")).read()
        fields = TestGameEntry.fields(self)
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "afterglow_game_entry.c")
            build_lib.write_game_entry(path)
            entry = open(path).read()
        for n in names:
            self.assertIn("p_" + n, fields, n)
            self.assertIn("#define %s (afterglow_game_api_ptr->p_%s)" % (n, n), api, n)
            self.assertIn("afterglow_game_api.p_%s = %s;" % (n, n), entry, n)

    def cc(self, d, out, srcs, *flags):
        clang = shutil.which("clang")
        if not clang or not build_lib._tool(["llvm-nm", "nm"]):
            self.skipTest("needs clang and nm")
        gen = os.path.join(d, "gen")
        os.makedirs(gen, exist_ok=True)
        for h in ("a64_suyu.h", "a64_fpx.h"):   # (made by a lift; the entry needs none of them)
            open(os.path.join(gen, h), "w").close()
        cmd = [clang, "-O1", "-fPIC", "-I" + os.path.join(ROOT, "host"), "-I" + gen,
               "-I" + os.path.join(ROOT, "third_party", "a64-kit", "rt"), *flags, "-o", out, *srcs]
        r = subprocess.run(cmd, cwd=d, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertEqual(r.returncode, 0, r.stdout[-3000:])
        return out

    def game_lib(self, d, sites):
        got = addr_hooks.Installed()
        got.sites = sites
        addr_hooks.write_c(d, None, {"modules": []}, got)
        entry = os.path.join(d, "afterglow_game_entry.c")
        build_lib.write_game_entry(entry)
        # no -z defs: the game gen and the host stay unresolved here
        return self.cc(d, os.path.join(d, "afterglow_game.so"), [os.path.join(d, "a64_plugin.c"), entry], "-shared")

    def test_zero_site_lift_links_every_table(self):
        with tempfile.TemporaryDirectory() as d:
            lib = self.game_lib(d, [])
            nm = build_lib._tool(["llvm-nm", "nm"])
            r = subprocess.run([nm, "-u", lib], stdout=subprocess.PIPE, text=True)
            undefined = {l.split()[-1] for l in r.stdout.splitlines() if l.strip()}
            self.assertEqual(sorted(undefined & set(build_lib.PLUGIN)), [])
            r = subprocess.run([nm, "--defined-only", "-P", lib], stdout=subprocess.PIPE, text=True)
            kind = {l.split()[0]: l.split()[1] for l in r.stdout.splitlines() if l.split()[0] in build_lib.PLUGIN}
            self.assertEqual(sorted(kind), sorted(build_lib.PLUGIN))
            # the lift's 6 tables are strong and win; only the 3 site tables it leaves out fall back to the weak defaults
            weak = sorted(n for n, k in kind.items() if k in "VvWw")
            self.assertEqual(weak, ["hos_site_addr", "hos_site_armed", "hos_site_word"])

    def test_host_lib_object_no_longer_clashes_with_the_game(self):
        with tempfile.TemporaryDirectory() as d:
            lib = self.game_lib(d, [(0x80001000, 0xd503201f, "main", 0x1000)])
            host = self.cc(d, os.path.join(d, "monolithic.o"), [self.GEN], "-c")
            exports = set(build_lib._nm_defined([host]))
            self.assertEqual(sorted(exports), sorted(build_lib.PLUGIN))
            with self.assertRaises(SystemExit) as cm:
                build_lib.check_game_symbols(lib, exports)
            self.assertIn("defines 9 symbol(s) exported by the host", str(cm.exception))
            host = self.cc(d, os.path.join(d, "lib.o"), [self.GEN], "-c", "-DAFTERGLOW_GAME_LIB")
            exports = set(build_lib._nm_defined([host]))
            self.assertEqual(exports, set())
            self.assertGreater(build_lib.check_game_symbols(lib, exports), 0)


if __name__ == "__main__":
    unittest.main()
