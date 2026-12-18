"""Unit tests for selective top-N ThinLTO (scripts/build_speed.py, Wave 19).

Covers the order-file parser, the chunk selector that keeps only hot chunks as
LTO bitcode, the flag gating (AFTERGLOW_LTO=thin + AFTERGLOW_LTO_TOP), the
PGO-gen refusal, and the chunk/lto_cache tagging that isolates flag changes.
"""
import os
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts"))
import build_speed  # noqa: E402

VARS = ("AFTERGLOW_LTO", "AFTERGLOW_LTO_TOP", "AFTERGLOW_LTO_HOST", "AFTERGLOW_LINK_ORDER",
        "AFTERGLOW_PGO_GEN", "AFTERGLOW_PGO_USE", "AFTERGLOW_CHUNK_CAPTURE", "AFTERGLOW_LTO_JOBS")


class _EnvCase(unittest.TestCase):
    def setUp(self):
        self._saved = {k: os.environ.get(k) for k in VARS}
        for k in VARS:
            os.environ.pop(k, None)
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = self._tmp.name

    def tearDown(self):
        for k, v in self._saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        self._tmp.cleanup()

    def _file(self, name, text):
        p = os.path.join(self.tmp, name)
        with open(p, "w", encoding="utf-8") as f:
            f.write(text)
        return p

    def _chunk(self, name, funcs):
        body = "".join("void f_%08x(Ctx *__restrict A64_NOESC c) {\n}\n" % a for a in funcs)
        return self._file(name, body)

    def _order(self, symbols):
        return self._file("order.txt", "".join(s + "\n" for s in symbols))


class TestOrderAndSelector(_EnvCase):
    def test_parse_skips_comments_and_limits(self):
        order = self._file("o.txt", "# comment\n\nf_00000001\nf_00000002\nf_00000003\n")
        self.assertEqual(build_speed.parse_order_symbols(order), ["f_00000001", "f_00000002", "f_00000003"])
        self.assertEqual(build_speed.parse_order_symbols(order, 2), ["f_00000001", "f_00000002"])

    def test_chunk_defines_ignores_calls(self):
        src = "void f_00100abc(Ctx *c) {\n    f_00200def(c);\n}\n"
        self.assertEqual(build_speed.chunk_defines(src), {"f_00100abc"})

    def test_select_only_chunks_defining_hot_symbols(self):
        hot = self._chunk("code_000.c", [0x00100ABC])
        other = self._chunk("code_001.c", [0x00200DEF])
        cold = self._chunk("code_002.c", [0x00300AAA])
        order = self._order(["f_00100abc", "f_00200def", "f_00300aaa"])
        selected = build_speed.select_chunk_files([hot, other, cold], build_speed.parse_order_symbols(order, 2))
        self.assertEqual([os.path.basename(p) for p in selected], ["code_000.c", "code_001.c"])

    def test_select_no_lifted_symbols_selects_nothing(self):
        chunk = self._chunk("code_000.c", [0x00100ABC])
        self.assertEqual(build_speed.select_chunk_files([chunk], ["hos_some_host_function"]), [])


class TestSpeedGating(_EnvCase):
    def test_describe_with_no_knobs(self):
        # (W20 made "helpers -O2 -mfma" the default, so switch it off to describe a build with nothing on)
        os.environ["AFTERGLOW_HELPERS_O2"] = "0"
        self.assertEqual(build_speed.Speed("O2").describe(), "")
        os.environ["AFTERGLOW_PGO_GEN"] = "1"
        self.assertIn("PGO instrumented", build_speed.Speed("O2").describe())

    def test_requires_thin(self):
        os.environ["AFTERGLOW_LTO"] = "full"
        os.environ["AFTERGLOW_LTO_TOP"] = "4"
        os.environ["AFTERGLOW_LINK_ORDER"] = self._order(["f_00000001"])
        with self.assertRaises(SystemExit):
            build_speed.Speed("O2")

    def test_requires_order_file(self):
        os.environ["AFTERGLOW_LTO"] = "thin"
        os.environ["AFTERGLOW_LTO_TOP"] = "4"
        with self.assertRaises(SystemExit):
            build_speed.Speed("O2")

    def test_requires_numeric_top(self):
        os.environ["AFTERGLOW_LTO"] = "thin"
        os.environ["AFTERGLOW_LTO_TOP"] = "lots"
        os.environ["AFTERGLOW_LINK_ORDER"] = self._order(["f_00000001"])
        with self.assertRaises(SystemExit):
            build_speed.Speed("O2")

    def test_selective_only_hot_chunks_get_flto(self):
        os.environ.update(AFTERGLOW_LTO="thin", AFTERGLOW_LTO_TOP="1",
                          AFTERGLOW_LINK_ORDER=self._order(["f_00000001"]))
        s = build_speed.Speed("O2")
        self.assertTrue(s.selective())
        self.assertIn("-flto=thin", s.chunk_flags_for_chunk(["-O2"], True))
        self.assertNotIn("-flto=thin", s.chunk_flags_for_chunk(["-O2"], False))

    def test_plain_thin_still_ltoes_every_chunk(self):
        os.environ["AFTERGLOW_LTO"] = "thin"
        s = build_speed.Speed("O2")
        self.assertFalse(s.selective())
        self.assertIn("-flto=thin", s.chunk_flags_for_chunk(["-O2"], False))

    def test_pgo_gen_disables_lto(self):
        order = self._order(["f_00000001"])
        os.environ.update(AFTERGLOW_LTO="thin", AFTERGLOW_LTO_TOP="1", AFTERGLOW_LINK_ORDER=order,
                          AFTERGLOW_PGO_GEN="1")
        s = build_speed.Speed("O2")
        self.assertIsNone(s.lto)
        self.assertFalse(s.selective())
        self.assertNotIn("-flto=thin", s.chunk_flags(["-O2"]))
        self.assertIn("-fprofile-generate", s.chunk_flags(["-O2"]))

    def test_chunk_tag_isolates_top_and_order(self):
        order_a = self._order(["f_00000001"])
        os.environ.update(AFTERGLOW_LTO="thin", AFTERGLOW_LTO_TOP="1", AFTERGLOW_LINK_ORDER=order_a)
        tag_a = build_speed.Speed("O2").chunk_tag()
        self.assertIn("_ltosel1", tag_a)
        os.environ["AFTERGLOW_LTO_TOP"] = "128"
        tag_b = build_speed.Speed("O2").chunk_tag()
        self.assertIn("_ltosel128", tag_b)
        self.assertNotEqual(tag_a, tag_b)
        os.environ["AFTERGLOW_LTO_TOP"] = "1"
        order_b = self._order(["f_00000001", "f_00000002"])
        os.environ["AFTERGLOW_LINK_ORDER"] = order_b
        self.assertNotEqual(tag_a, build_speed.Speed("O2").chunk_tag())

    def test_link_flags_keep_lldltojobs(self):
        os.environ.update(AFTERGLOW_LTO="thin", AFTERGLOW_LTO_TOP="1",
                          AFTERGLOW_LINK_ORDER=self._order(["f_00000001"]), AFTERGLOW_LTO_JOBS="4")
        # MSVC Windows: AFTERGLOW_MINGW="" -> lld-link spellings
        with mock.patch.object(build_speed, "WIN", True), \
             mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": "", "RX_TARGET": ""}, clear=False):
            flags = build_speed.Speed("O2").link_flags("game.exe", "cache")
            self.assertIn("-Wl,/opt:lldltojobs=4", flags)
            self.assertIn("-Wl,/opt:lldlto=2", flags)
            self.assertIn("-Wl,/order:@" + os.environ["AFTERGLOW_LINK_ORDER"], flags)
        # MinGW cross build: RX_TARGET=windows selects the GNU driver spellings
        with mock.patch.object(build_speed, "WIN", False), \
             mock.patch.object(build_speed.toolchain, "windows",
                               lambda: os.environ.get("RX_TARGET", "").lower() == "windows"), \
             mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": "/mingw", "RX_TARGET": "windows"}, clear=False):
            self.assertTrue(build_speed.toolchain.mingw())
            flags = build_speed.Speed("O2").link_flags("game.exe", "cache")
            self.assertIn("-Wl,--thinlto-jobs=4", flags)
            self.assertIn("-Wl,--lto-O2", flags)
            self.assertIn("-Wl,--symbol-ordering-file=" + os.environ["AFTERGLOW_LINK_ORDER"], flags)
        # MinGW on a native Windows host: toolchain.windows() True, no RX_TARGET needed
        with mock.patch.object(build_speed, "WIN", True), \
             mock.patch.object(build_speed.toolchain, "windows", return_value=True), \
             mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": "/mingw", "RX_TARGET": ""}, clear=False):
            self.assertTrue(build_speed.toolchain.mingw())
            flags = build_speed.Speed("O2").link_flags("game.exe", "cache")
            self.assertIn("-Wl,--thinlto-jobs=4", flags)
            self.assertNotIn("-Wl,/opt:lldltojobs=4", flags)
        # Non-Windows without RX_TARGET: never MinGW, even if AFTERGLOW_MINGW is set
        with mock.patch.object(build_speed, "WIN", False), \
             mock.patch.object(build_speed.toolchain, "windows",
                               lambda: os.environ.get("RX_TARGET", "").lower() == "windows"), \
             mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": "/mingw", "RX_TARGET": ""}, clear=False):
            self.assertFalse(build_speed.toolchain.mingw())
            flags = build_speed.Speed("O2").link_flags("game.exe", "cache")
            self.assertIn("-Wl,--thinlto-jobs=4", flags)
            self.assertNotIn("-Wl,/opt:lldltojobs=4", flags)


if __name__ == "__main__":
    unittest.main()
