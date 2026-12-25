"""gpu/vk/shader_archive.cpp: the shader seed (afterglow_shaders.bin) read from <romfs>/shader's archives.

    python -m unittest tests.test_shader_archive

Every file here is made up: DCX (DFLT, KRAK), BND4 (0x74 and 0x54 entries, nested bundles, a .metaparam) and CGSB with
invented code bytes. No game data. A compiler on PATH (clang++ or g++, or $CXX); skipped when there is none.
"""
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VK = os.path.join(REPO, "gpu", "vk")
VS, FS, TCS, TES, CS = 0, 1, 3, 4, 5


def compiler():
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def cgsb(kind, mark, reads=(), writes=()):
    """A shader: its header's interface (whole generic attributes read and written), then `mark` as its code"""
    code = bytearray(128 if kind != CS else 0)
    if kind == FS:
        for g in reads:
            code[24 + g] = 0xAA   # (two bits a component: perspective)
    elif kind != CS:
        for at, l in ((24, reads), (54, writes)):
            for g in l:
                code[at + g // 2] |= 0xF << (g % 2 * 4)
    code += bytes([mark]) * 64
    control = bytearray(0xE0)
    struct.pack_into("<I", control, 0, 0x98761234)
    struct.pack_into("<III", control, 0x38, len(code), 0, len(code))
    struct.pack_into("<I", control, 0x44, len(code))
    struct.pack_into("<H", control, 0x56, kind)
    head = bytearray(0x68)
    head[:4] = b"CGSB"
    struct.pack_into("<4Q", head, 0x28, 0x68, len(code), 0x68 + len(code), len(control))
    return bytes(head + code + control)


def bnd4(files, form=0x74):
    """(name, bytes) entries, 36 bytes each: 0x74 and 0x54 are ids, names, 32-bit offsets and a raw size, bits the other way round"""
    head = bytearray(0x40)
    head[:4] = b"BND4"
    head[0x0A] = 1
    struct.pack_into("<I", head, 0x0C, len(files))
    struct.pack_into("<Q", head, 0x10, 0x40)
    struct.pack_into("<Q", head, 0x20, 36)
    head[0x30], head[0x31], head[0x32] = 1, form, 4   # (UTF-16 names; a hash table after them, which a reader may leave alone)
    names, at = bytearray(), 0x40 + 36 * len(files)
    spots = []
    for name, _ in files:
        spots.append(at + len(names))
        names += name.encode("utf-16-le") + b"\0\0"
    out, at = bytearray(), at + len(names)
    for i, (_, data) in enumerate(files):
        head += struct.pack("<IIQQIII", 0x40, 0xFFFFFFFF, len(data), len(data), at + len(out), i, spots[i])
        out += data
    return bytes(head + names + out)


def dcx(codec, raw, packed):
    dcp = b"DCP\0" + codec + struct.pack(">I", 0x20) + bytes(20)
    dcs = b"DCS\0" + struct.pack(">II", len(raw), len(packed))
    head = b"DCX\0" + struct.pack(">IIIII", 0x11000, 0x18, 0x24, 0x44, 0x4C)
    return head + dcs + dcp + b"DCA\0" + struct.pack(">I", 8) + packed


def dflt(raw):
    return dcx(b"DFLT", raw, zlib.compress(raw, 9))


def krak(raw):
    """Stored 256 KiB blocks, each a window of its own (the restart flag); a block of one byte value as the fill it is packed to"""
    out = b""
    for i in range(0, len(raw), 0x40000):
        part = raw[i:i + 0x40000]
        if len(part) == 0x40000 and part == part[:1] * len(part):
            out += b"\x8c\x06" + b"\x07\xff\xff" + part[:1]
        else:
            out += b"\xcc\x06" + part
    return dcx(b"KRAK", raw, out)


class ShaderArchive(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.dir.cleanup)
        cxx = compiler()
        if not cxx:
            raise unittest.SkipTest("no C++ compiler on PATH (set CXX)")
        cls.exe = os.path.join(cls.dir.name, "archive.exe" if os.name == "nt" else "archive")
        cmd = [cxx, "-std=c++20", "-O1", "-w"]
        if os.path.basename(cxx).lower().startswith("g++"):
            cmd += ["-static-libgcc", "-static-libstdc++"]
        cmd += [os.path.join(VK, "tests", "shader_archive_test.cpp"), os.path.join(VK, "shader_archive.cpp"),
                os.path.join(VK, "shader_archive_kraken.cpp"), "-o", cls.exe]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        if r.returncode:
            raise AssertionError("compile failed:\n" + (r.stderr or r.stdout))
        cls.env = dict(os.environ, PATH=os.path.dirname(cxx) + os.pathsep + os.environ.get("PATH", ""))

    def setUp(self):
        d = tempfile.TemporaryDirectory(dir=self.dir.name)
        self.addCleanup(d.cleanup)
        self.romfs, self.seed = os.path.join(d.name, "romfs"), os.path.join(d.name, "seed.bin")
        os.makedirs(os.path.join(self.romfs, "shader"))

    def put(self, name, data):
        path = os.path.join(self.romfs, "shader", name)
        with open(path, "wb") as f:
            f.write(data)
        return path

    def run_it(self, *args):
        r = subprocess.run([self.exe, *args], capture_output=True, text=True, timeout=60, env=self.env)
        self.assertIn(r.returncode, (0, 1), r.stderr)
        return r.stdout.splitlines()

    def build(self):
        line = self.run_it("build", self.romfs, self.seed)[0]
        if not line.startswith("ok "):
            return line
        return {k: int(v) for k, v in (x.split("=") for x in line.split()[1:])}

    def programs(self):
        """The seed as the renderer reads it (seed_layout, which seed_open calls): each program as its stages' marks"""
        lines = [x.split() for x in self.run_it("layout", self.seed)]
        marks = [int(x[3], 16) for x in lines if x[0] == "stage"]
        return sorted(tuple(marks[int(i)] for i in x[1:]) for x in lines if x[0] == "program")

    FLAT = [("N:\\x\\VS_Alpha.vpo", cgsb(VS, 1, (0,), (0,))), ("N:\\x\\VS_Beta.vpo", cgsb(VS, 2, (0,), (0, 1))),
            ("N:\\x\\FS_One.fpo", cgsb(FS, 3, (0,))), ("N:\\x\\FS_Two.fpo", cgsb(FS, 4, (1,))),
            ("N:\\x\\CS_Work.cpo", cgsb(CS, 5)), ("N:\\x\\things.metaparam", b"SMD\0" + bytes(40))]
    FLAT_PROGRAMS = [(1,), (1, 3), (2,), (2, 3), (2, 4), (5,)]

    def test_single_shaders_pair_by_interface(self):
        for pack in (dflt, krak):
            for form in (0x74, 0x54):
                with self.subTest(pack=pack.__name__, form=hex(form)):
                    self.put("some.shaderbnd.dcx", pack(bnd4(self.FLAT, form)))
                    b = self.build()
                    self.assertEqual(b, dict(kept=0, archives=1, shaders=5, stages=5, programs=6, computes=1, refused=0, progress=100, stamp=1))
                    self.assertEqual(self.programs(), self.FLAT_PROGRAMS)
                    os.remove(self.seed)

    def test_nested_material_bundles_pair_by_pass(self):
        # two passes in one nested bundle: each vertex block goes with the fragment block after it, whatever else would fit
        one = bnd4([("Mat_A.vpo", cgsb(VS, 1, (0,), (0,))), ("Mat_A.fpo", cgsb(FS, 2, (0,))), ("Mat_B.vpo", cgsb(VS, 3, (0,), (0,))),
                    ("Mat_B.hpo", cgsb(TCS, 4, (0,), (0,))), ("Mat_B.dpo", cgsb(TES, 5, (0,), (0,))), ("Mat_B.fpo", cgsb(FS, 6, (0,))),
                    ("Mat.metaparam", b"SMD\0" + bytes(9))], 0x54)
        same = bnd4([("Other.vpo", cgsb(VS, 1, (0,), (0,))), ("Other.fpo", cgsb(FS, 7, (0,)))])
        fill = bytes(0x100000)   # (past a 256 KiB block: the windows, and a block packed to its one value)
        self.put("all.shaderbdlebnd.dcx", krak(bnd4([("one.shaderbdle", one), ("fill.bin", fill), ("two.shaderbdle", same)])))
        b = self.build()
        self.assertIsInstance(b, dict, b)
        self.assertEqual((b["shaders"], b["stages"], b["refused"]), (8, 7, 0))   # (one vertex shader is in both)
        got = self.programs()
        for p in ((1, 2), (1, 7), (3, 4, 5, 6)):
            self.assertIn(p, [tuple(sorted(x)) for x in got])
        for p in ((2, 3), (1, 6), (3, 7)):
            self.assertNotIn(p, [tuple(sorted(x)) for x in got])

    def test_any_archive_name_and_nothing_else(self):
        self.put("whatever.ShaderBnd.DCX", dflt(bnd4(self.FLAT[:1])))
        self.put("notes.txt", b"not an archive")
        self.put("else.bnd.dcx", b"nor this")
        self.assertEqual(self.build()["archives"], 1)

    def test_made_again_only_for_other_archives(self):
        path = self.put("a.shaderbnd.dcx", dflt(bnd4(self.FLAT)))
        self.assertEqual(self.build()["kept"], 0)
        self.assertEqual(self.build()["kept"], 1)
        os.utime(path, (1, 1))
        self.assertEqual(self.build()["kept"], 0)
        self.put("b.shaderbnd.dcx", dflt(bnd4(self.FLAT[:1])))
        self.assertEqual(self.build()["kept"], 0)
        with open(self.seed, "r+b") as f:   # (cut short: no trailer, so it is made again; and the renderer refuses it)
            f.truncate(300)
        self.assertEqual(self.run_it("layout", self.seed), ["error not a seed"])
        self.assertEqual(self.build()["kept"], 0)

    def test_the_stamp_the_launcher_computes(self):
        # tools/launcher/src/prepare.rs archives_stamp: FNV-1a of the version, then name, size and time of each
        path = self.put("a.shaderbnd.dcx", dflt(bnd4(self.FLAT)))
        os.utime(path, (1700000000, 1700000000))
        h = 0xCBF29CE484222325
        for b in struct.pack("<I", 1) + b"a.shaderbnd.dcx\0" + struct.pack("<Qq", os.path.getsize(path), 1700000000):
            h = (h ^ b) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
        self.assertEqual(self.run_it("build", self.romfs, self.seed)[1], "stamp %016x" % h)
        with open(os.path.join(VK, "shader_archive.cpp"), encoding="utf-8") as f:
            self.assertIn("kVersion = 1;", f.read())
        with open(os.path.join(REPO, "tools", "launcher", "src", "prepare.rs"), encoding="utf-8") as f:
            self.assertIn("READER_VERSION: u32 = 1;", f.read())

    def test_what_it_refuses(self):
        self.assertIn("no shader archives", self.build())
        whole = dflt(bnd4(self.FLAT))
        for data, why in ((dcx(b"ZSTD", b"x", b"y"), "ZSTD is not supported"), (whole[:-40], "cut short"),
                          (whole[:0x60] + bytes(60) + whole[0x60 + 60:], "does not unpack"), (dflt(b"nothing" * 20), "not a BND4"),
                          (dcx(b"KRAK", bytes(500), b"\x8c\x06" + bytes(99)), "does not unpack")):
            with self.subTest(why):
                self.put("a.shaderbnd.dcx", data)
                self.assertIn(why, self.build())
                self.assertFalse(os.path.exists(self.seed))
        self.put("a.shaderbnd.dcx", whole)
        self.assertEqual(self.run_it("stop", self.romfs, self.seed), ["error stopped"])
        self.assertEqual([x for x in os.listdir(os.path.dirname(self.seed)) if x.startswith("seed")], [])

    def test_a_broken_shader_is_left_out(self):
        bad = bytearray(cgsb(VS, 9))
        struct.pack_into("<Q", bad, 0x30, 1 << 40)
        self.put("a.shaderbnd.dcx", dflt(bnd4(self.FLAT + [("bad.vpo", bytes(bad)), ("empty.vpo", b"")])))
        b = self.build()
        self.assertEqual((b["programs"], b["refused"]), (6, 1))

    def test_packed_modules_come_back(self):
        self.assertTrue(self.run_it("pack", "0")[0].startswith("ok "))

    def test_inflate_matches_zlib(self):
        noise = bytes((i * i * 2654435761 >> 13) & 0xFF for i in range(70000))
        for raw in (b"", b"a", bytes(300000), noise, noise[:999] * 77):
            for level in (0, 1, 9):
                for strategy in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FIXED):
                    c = zlib.compressobj(level, zlib.DEFLATED, 15, 9, strategy)
                    path = os.path.join(self.romfs, "x.dcx")
                    with open(path, "wb") as f:
                        f.write(dcx(b"DFLT", raw, c.compress(raw) + c.flush()))
                    self.assertEqual(self.run_it("unpack", path, path + ".raw"), [])
                    with open(path + ".raw", "rb") as f:
                        self.assertEqual(f.read(), raw)


if __name__ == "__main__":
    unittest.main()
