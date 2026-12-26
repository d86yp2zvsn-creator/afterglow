"""splice_fixes: the texpool and A62 fix5 splices build.py and the converter share (scripts/build.py)."""
import contextlib
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import build  # noqa: E402

CHUNKS = {
    "code_000.c": '#include "a64.h"\nvoid f_81c11d30(Ctx *__restrict c) {\n'
                  "  recomp_store32_sp_o(c,c->x[31],480,c->x[8]);\n}\n",
    "code_001.c": '#include "a64.h"\nvoid f_84452280(Ctx *__restrict c) {\nL_8445385c:;\n'
                  "  c->x[0]=1;\nL_8445388c:;\n}\n",
    "code_002.c": '#include "a64.h"\nvoid f_84568500(Ctx *__restrict c) {\n'
                  "  c->x[2]=recomp_load64(c,c->x[20] + 22480);\nL_845686c8:;\n}\n",
}


class TestSpliceFixes(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.gen = os.path.join(self.tmp.name, "gen")
        self.build_dir = os.path.join(self.tmp.name, "build")
        os.makedirs(self.gen)

    def tearDown(self):
        self.tmp.cleanup()

    def write_gen(self, skip=()):
        for name, text in CHUNKS.items():
            if name not in skip:
                with open(os.path.join(self.gen, name), "w") as fh:
                    fh.write(text)

    def splice(self, hooked=None, strict=True):
        _, texpool_src, a62_srcs = build.scan_chunks(self.gen, [])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            got = build.splice_fixes(self.gen, self.build_dir, hooked or {}, texpool_src, a62_srcs, strict=strict)
        return got, out.getvalue()

    def read(self, path):
        with open(path) as fh:
            return fh.read()

    def test_all_sites_give_three_stems_with_the_calls(self):
        self.write_gen()
        got, out = self.splice()
        self.assertEqual(sorted(got), ["code_000", "code_001", "code_002"])
        self.assertIn("  hos_texpool_extra_splice(c);\n", self.read(got["code_000"]))
        self.assertIn("hos_a62_fix5_sub(c)", self.read(got["code_001"]))
        self.assertIn("hos_a62_fix5_vcall(c)", self.read(got["code_002"]))
        self.assertIn("texpool knob: f_81c11d30", out)
        self.assertEqual(out.count("A62 fix5: "), 2)
        self.assertNotIn("SPLICE_SKIPPED", out)

    def test_texpool_reads_the_hooked_copy(self):
        self.write_gen()
        hooked_copy = os.path.join(self.tmp.name, "code_000.c")
        with open(hooked_copy, "w") as fh:
            fh.write("/* hooked */\n" + CHUNKS["code_000.c"])
        got, _ = self.splice({"code_000": hooked_copy})
        self.assertTrue(self.read(got["code_000"]).startswith("/* texture-pool size knob in code_000.c */\n/* hooked */"))

    def test_missing_a62_site_skips_all_of_a62_and_keeps_texpool(self):
        self.write_gen(skip=("code_002.c",))
        got, out = self.splice(strict=False)
        self.assertEqual(sorted(got), ["code_000"])   # site 1 was spliced, but A62 is all or nothing
        self.assertRegex(out, r"(?m)^SPLICE_SKIPPED=a62: A62 fix5: no chunk defines 'void f_84568500")

    def test_strict_exits_as_build_py_does(self):
        self.write_gen(skip=("code_000.c",))
        with self.assertRaises(SystemExit):
            self.splice(strict=True)

    def test_converter_op_through_the_driver(self):
        src = self.read(os.path.join(ROOT, "tools", "launcher", "src", "converter.rs"))
        driver = re.search(r'const BUILD_LIB_PY: &str = r#"(.*?)"#;', src, re.S).group(1)
        bundle = os.path.join(self.tmp.name, "bundle")
        os.makedirs(os.path.join(bundle, "src"))
        is_dir = os.name == "nt"
        os.symlink(os.path.join(ROOT, "scripts"), os.path.join(bundle, "src", "scripts"), target_is_directory=is_dir)
        os.symlink(os.path.join(ROOT, "third_party"), os.path.join(bundle, "src", "third_party"), target_is_directory=is_dir)
        self.write_gen(skip=("code_000.c",))
        hooked_copy = os.path.join(self.tmp.name, "code_001_hooked.c")
        with open(hooked_copy, "w") as fh:
            fh.write("/* hooked */\n" + CHUNKS["code_001.c"])
        r = subprocess.run([sys.executable, "-c", driver, bundle, "splice_fixes", self.gen, self.build_dir],
                           input=json.dumps({"code_001": hooked_copy}), capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = r.stdout.splitlines()
        self.assertTrue(any(l.startswith("SPLICE_SKIPPED=texpool: texpool knob: no chunk") for l in lines), r.stdout)
        self.assertEqual(lines[-1].split("=", 1)[0], "SPLICED")
        spliced = json.loads(lines[-1].split("=", 1)[1])
        self.assertEqual(sorted(spliced), ["code_001", "code_002"])
        self.assertIn("/* hooked */", self.read(spliced["code_001"]))


if __name__ == "__main__":
    unittest.main()
