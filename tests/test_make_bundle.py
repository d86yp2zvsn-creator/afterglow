"""Unit tests for the bundle's pieces: make_bundle (launcher files, llvm-mingw staging, manifest flags, the dry run's
commands) and toolchain's host tool lookup.

A missing launcher file stops the bundle before anything is placed; the files are copied (not hard-linked) so a later
rebuild cannot change a bundle already handed out; a second run refreshes an older copy. --mingw stages the x86_64
llvm-mingw pieces and only the runtime DLLs the link names; --runtime-only is a --dry-run option only.
"""
import contextlib
import hashlib
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import types
import unittest
import zipfile
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts", "converter"))
sys.path.insert(0, os.path.join(REPO, "third_party", "a64-kit", "tools"))
import make_bundle  # noqa: E402
import toolchain  # noqa: E402
sys.path.insert(0, os.path.join(REPO, "scripts"))
import build  # noqa: E402
sys.path.insert(0, os.path.join(REPO, "scripts", "ci"))
import source_notice  # noqa: E402

EXE = "afterglow.exe"

MINGW_DLLS = ["SDL2.dll", "avcodec-63.dll", "swscale-10.dll", "swresample-7.dll", "avutil-61.dll", "libopus-0.dll",
              "libssl-4-x64.dll", "libcrypto-4-x64.dll"]
SYSROOT_DLLS = MINGW_DLLS + ["avdevice-63.dll", "avfilter-12.dll", "avformat-63.dll"]


def put(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def read(path):
    with open(path, "rb") as f:
        return f.read()


def put_exe(path, data):
    put(path, data)
    os.chmod(path, 0o755)


def place(root, src):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        make_bundle.place_launcher(root, src)
    return out.getvalue()


def launcher_dir(d):
    src = os.path.join(d, "work", "launcher")
    put(os.path.join(src, EXE), b"MZ launcher")
    return src


class TestSourceDocs(unittest.TestCase):
    def test_source_tree_drops_docs_but_keeps_notices_and_code(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "src"), os.path.join(d, "dst")
            files = ["README.md", "third_party/README.md", "docs/guide.md", "THIRD_PARTY_NOTICES.md",
                     "third_party/a64-kit/README.a64-kit.md", "third_party/a64-kit/NOTICE.TOTKPort.md",
                     "lift.py", "liba64emit.so", "build.exe", "data/config.txt"]
            for rel in files:
                put(os.path.join(src, rel), rel.encode())
            n = make_bundle.place_tree(src, dst, keep=make_bundle.keep_source, link=False)
            kept = sorted(os.path.relpath(os.path.join(dp, f), dst)
                          for dp, _, fs in os.walk(dst) for f in fs)
            self.assertEqual(kept, ["THIRD_PARTY_NOTICES.md", "data/config.txt", "liba64emit.so", "lift.py"])
            self.assertEqual(n, 4)

    def test_source_root_copies_only_license_and_notices(self):
        self.assertEqual(tuple(make_bundle.SOURCE_ROOT_FILES), ("LICENSE", "THIRD_PARTY_NOTICES.md"))

    def test_bundle_writes_source_notice_with_sha_url_and_no_source_dir(self):
        sha = "ccfe35d719652a98d6cfdcbc379dd1dadc235aa5"
        env = {
            "AFTERGLOW_GIT_COMMIT": sha,
            "AFTERGLOW_SOURCE_URL": "https://git.duskbluds.com/Afterglow/afterglow",
            "AFTERGLOW_SOURCE_TAG": "v0.3.7",
        }
        with tempfile.TemporaryDirectory() as d:
            with mock.patch.dict(os.environ, env, clear=True):
                make_bundle.write_source_notice(d)
            self.assertEqual(sorted(os.listdir(d)), ["SOURCE"])
            self.assertFalse(os.path.exists(os.path.join(d, "source")))
            expected = source_notice.source_text(sha, env["AFTERGLOW_SOURCE_URL"], env["AFTERGLOW_SOURCE_TAG"])
            self.assertEqual(read(os.path.join(d, "SOURCE")).decode("utf-8"), expected)
            self.assertIn("/archive/%s.tar.gz" % sha, expected)
            self.assertIn("/archive/%s.zip" % sha, expected)

    def test_shared_exclude_list_filters_with_directory_prefix(self):
        self.assertTrue(make_bundle.release_excludes())
        cases = [
            ("ab_run.py", "scripts/win", False),
            ("routes/probe.route", "scripts/win", False),
            ("lz4/block.py", "scripts/win", True),
            ("svg_icon.cpp", "scripts/win", True),
            ("extra_entries.py", "scripts", False),
            ("online_standin.py", "scripts", False),
            ("lift.py", "scripts", True),
            ("ci/release_gate.py", "scripts", False),
            ("converter/make_bundle.py", "scripts", False),
            ("converter/sysinc/stdlib.h", "scripts", False),
            ("a64-kit/tests/insn_test.py", "third_party", False),
            ("a64-kit/tools/survey.py", "third_party", False),
            ("a64-kit/lift/lift.py", "third_party", True),
            ("generate_sigil.py", "branding", False),
            ("afterglow-sigil.svg", "branding", True),
        ]
        for rel, prefix, keep in cases:
            with self.subTest(rel=rel, prefix=prefix):
                self.assertEqual(make_bundle.keep_source(rel, prefix), keep)
                self.assertEqual(make_bundle.release_excluded(prefix + "/" + rel), not keep)

    def test_place_tree_with_prefixed_keep_drops_excluded_files(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "src"), os.path.join(d, "dst")
            for rel in ("win/ab_run.py", "win/lz4/block.py", "converter/keep.py",
                        "converter/make_bundle.py", "hooks/speed.txt"):
                put(os.path.join(src, rel), rel.encode())
            prefix = "scripts"
            n = make_bundle.place_tree(src, dst, keep=lambda r: make_bundle.keep_source(r, prefix), link=False)
            kept = sorted(os.path.relpath(os.path.join(dp, f), dst)
                          for dp, _, fs in os.walk(dst) for f in fs)
            self.assertEqual(kept, ["converter/keep.py", "hooks/speed.txt", "win/lz4/block.py"])
            self.assertEqual(n, 3)


class TestPlaceLauncher(unittest.TestCase):
    def test_the_one_file(self):
        self.assertEqual(tuple(make_bundle.LAUNCHER_FILES), (EXE,))

    def test_missing_file_stops_without_touching_root(self):
        with tempfile.TemporaryDirectory() as d:
            src = launcher_dir(os.path.join(d, "case"))
            os.remove(os.path.join(src, EXE))
            root = os.path.join(d, "bundle", "case")
            with self.assertRaises(SystemExit) as e:
                place(root, src)
            self.assertIn(EXE, str(e.exception))
            self.assertIn("build_launcher.cmd", str(e.exception))
            self.assertFalse(os.path.exists(root), "a missing file must not create the bundle folder")

    def test_missing_file_leaves_an_existing_root_alone(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            os.makedirs(src)
            root = os.path.join(d, "bundle")
            put(os.path.join(root, EXE), b"old exe")
            with self.assertRaises(SystemExit) as e:
                place(root, src)
            self.assertIn(EXE, str(e.exception))
            self.assertEqual(read(os.path.join(root, EXE)), b"old exe")
            self.assertEqual(sorted(os.listdir(root)), [EXE])

    def test_copy_byte_identically(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            data = bytes(range(256)) * 4
            put(os.path.join(src, EXE), data)
            put(os.path.join(src, "not copied.dll"), b"other")
            root = os.path.join(d, "bundle")
            self.assertIn(EXE, place(root, src))
            self.assertEqual(sorted(os.listdir(root)), [EXE])
            self.assertEqual(read(os.path.join(root, EXE)), data)

    def test_copy_not_link_a_rebuild_does_not_change_the_bundle(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            put(os.path.join(src, EXE), b"MZ first")
            root = os.path.join(d, "bundle")
            self.assertIn(EXE, place(root, src))
            put(os.path.join(src, EXE), b"MZ rebuilt, longer than before")
            self.assertEqual(read(os.path.join(root, EXE)), b"MZ first")
            self.assertNotEqual(os.stat(os.path.join(root, EXE)).st_ino,
                                os.stat(os.path.join(src, EXE)).st_ino)

    def test_rerun_refreshes_an_older_bundle_copy(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "work", "launcher")
            put(os.path.join(src, EXE), b"MZ current")
            root = os.path.join(d, "bundle")
            put(os.path.join(root, EXE), b"old exe, longer than the new one")
            self.assertIn(EXE, place(root, src))
            self.assertEqual(read(os.path.join(root, EXE)), b"MZ current")
            self.assertEqual(sorted(os.listdir(root)), [EXE])


class TestMingwPieces(unittest.TestCase):
    def test_runtime_dlls_only_the_libraries_the_link_names(self):
        with tempfile.TemporaryDirectory() as d:
            for f in SYSROOT_DLLS + ["ffmpeg.exe", "sdl2-config", "unrelated.dll"]:
                put(os.path.join(d, f), b"x")
            self.assertEqual(make_bundle.runtime_dlls(d, make_bundle.MINGW_LINK_LIBS), MINGW_DLLS)
            self.assertEqual(make_bundle.runtime_dlls(d, ["-lSDL2", "-lopus"]), ["SDL2.dll", "libopus-0.dll"])
            with self.assertRaises(SystemExit) as e:
                make_bundle.runtime_dlls(d, ["-lzstd"])
            self.assertIn("-lzstd", str(e.exception))
            d2 = os.path.join(d, "two")
            put(os.path.join(d2, "libfoo-1.dll"), b"x")
            put(os.path.join(d2, "libfoo-2.dll"), b"x")
            with self.assertRaises(SystemExit) as e:   # ambiguous: must not guess
                make_bundle.runtime_dlls(d2, ["-lfoo"])
            self.assertIn("libfoo-1.dll", str(e.exception))
            self.assertIn("libfoo-2.dll", str(e.exception))

    def test_runtime_dlls_missing_folder(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(SystemExit) as e:
                make_bundle.runtime_dlls(os.path.join(d, "nogone"), ["-lSDL2"])
            self.assertIn("-lSDL2", str(e.exception))

    def test_mingw_tool_finds_names_and_lld_alias(self):
        with tempfile.TemporaryDirectory() as d:
            put(os.path.join(d, "bin", "clang"), b"x")
            put(os.path.join(d, "bin", "lld"), b"x")
            self.assertEqual(make_bundle.mingw_tool(d, "clang"), os.path.join(d, "bin", "clang"))
            self.assertEqual(make_bundle.mingw_tool(d, "ld.lld"), os.path.join(d, "bin", "lld"))
            with self.assertRaises(SystemExit):
                make_bundle.mingw_tool(d, "clang++")
            put(os.path.join(d, "bin", "clang++.exe"), b"x")
            self.assertEqual(make_bundle.mingw_tool(d, "clang++"), os.path.join(d, "bin", "clang++.exe"))
            put(os.path.join(d, "bin", "clang.exe"), b"x")
            self.assertEqual(make_bundle.mingw_tool(d, "clang"), os.path.join(d, "bin", "clang.exe"))

    def test_flags_of_gen_and_sysroot_placeholders(self):
        gen, sysroot = "/w/sa/gen", "/w/deps/win-sysroot"
        cmd = ["/w/mingw/bin/clang", "--target=x86_64-w64-mingw32", "-mcx16", "-O2", "-I" + gen,
               "-I" + sysroot + "/include", "-I" + sysroot + "/include/SDL2", "-march=x86-64-v3",
               "-MD", "-MF", "/o/x.d", "-c", gen + "/a64_rt.c", "-o", "/o/a64_rt.o"]
        self.assertEqual(make_bundle.flags_of(cmd, gen, sysroot),
                         ["--target=x86_64-w64-mingw32", "-mcx16", "-O2", "-I{gen}", "-I{sysroot}/include",
                          "-I{sysroot}/include/SDL2", "-march=x86-64-v3"])
        self.assertEqual(make_bundle.flags_of(cmd, gen),
                         ["--target=x86_64-w64-mingw32", "-mcx16", "-O2", "-I{gen}", "-I" + sysroot + "/include",
                          "-I" + sysroot + "/include/SDL2", "-march=x86-64-v3"])

    def test_flags_of_zstd_source_placeholder(self):
        gen, zstd = "/w/sa/gen", "/w/zstd/zstd-1.5.7"
        cmd = ["/w/mingw/bin/clang", "-I" + gen, "-I" + zstd + "/lib", "-DHOS_HAVE_ZSTD",
               "-MD", "-MF", "/o/x.d", "-c", "/w/host/x.c", "-o", "/o/x.o"]
        with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": zstd}):
            self.assertEqual(make_bundle.flags_of(cmd, gen),
                             ["-I{gen}", "-I{zstd}/lib", "-DHOS_HAVE_ZSTD"])
        with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": ""}):
            self.assertEqual(make_bundle.flags_of(cmd, gen),
                             ["-I{gen}", "-I" + zstd + "/lib", "-DHOS_HAVE_ZSTD"])

    def test_flags_of_relative_sysroot_and_sibling_prefix(self):
        cwd = os.getcwd()
        with tempfile.TemporaryDirectory() as d:
            os.chdir(d)
            try:
                gen = os.path.join(d, "work", "sa", "gen")
                sysroot = os.path.join("deps", "win-sysroot")
                sibling = os.path.join("deps", "win-sysroot2")
                include = os.path.join(sysroot, "include")
                inc_abs = os.path.abspath(os.path.join(sysroot, "include", "SDL2"))
                sib_inc = os.path.join(sibling, "include")
                cmd = ["/w/mingw/bin/clang", "-I" + gen, "-I" + include, "-I" + inc_abs,
                       "-I" + sib_inc, "-MD", "-MF", "/o/x.d", "-c", "x.c", "-o", "x.o"]
                want = ["-I{gen}", "-I{sysroot}/include", "-I{sysroot}/include/SDL2", "-I" + sib_inc]
                self.assertEqual(make_bundle.flags_of(cmd, gen, sysroot), want)
                cmd[4] = "-I" + os.path.abspath(sib_inc)
                want[3] = cmd[4]
                self.assertEqual(make_bundle.flags_of(cmd, gen, sysroot), want)
            finally:
                os.chdir(cwd)

    def test_parse_dry_run_keeps_clang_and_clangxx_commands(self):
        lines = [
            "Overload check: 1 main PLT imports",
            "Dry run (O2): 4 targets, obj_dir=/w/sa/build/obj_win_O2",
            "/w/mingw/bin/clang --target=x86_64-w64-mingw32 -O2 -march=x86-64-v3 -MD -MF o.d -c c.c -o c.o",
            "/w/mingw/bin/clang++ --target=x86_64-w64-mingw32 -std=c++17 -MD -MF o.d -c k.cpp -o k.o",
            "clang --target=x86_64-w64-mingw32 -O2 -MD -MF o.d -c h.c -o h.o",
            "python3 some/script.py --flag",
            "/w/mingw/bin/clang -c incomplete.c",
        ]
        obj_dir, cmds = make_bundle.parse_dry_run(lines)
        self.assertEqual(obj_dir, "/w/sa/build/obj_win_O2")
        self.assertEqual([os.path.basename(c[0]) for c in cmds], ["clang", "clang++", "clang"])
        self.assertTrue(all("-c" in c and "-o" in c for c in cmds))
        with self.assertRaises(SystemExit):
            make_bundle.parse_dry_run(["no head here"])
        with self.assertRaises(SystemExit):
            make_bundle.parse_dry_run(["Dry run (O2): 0 targets, obj_dir=/x", "python3 x.py"])

    def _fake_mingw(self, d, exes=None, clang_versions=("23",), generic=True, new_zip=False):
        """a tiny AFTERGLOW_MINGW release: exes = extension ("" for a Linux release, ".exe" for a Windows one), the
        tools present under bin/, clang_versions under lib/clang, and a separate generic-w64-mingw32 include tree
        unless generic is False (new_zip: headers under <root>/include, no x86_64-w64-mingw32/include);
        returns (mroot, sysroot)"""
        exes, tools = exes or ("", ("clang", "clang++", "lld", "llvm-cxxfilt", "llvm-windres", "llvm-rc"))
        mroot, sysroot = os.path.join(d, "llvm-mingw"), os.path.join(d, "sysroot")
        for t in tools:
            put(os.path.join(mroot, "bin", t + exes), b"tool " + (t + exes).encode())
        put(os.path.join(mroot, "bin", "mingw32-common.cfg"), b"-stdlib=libc++\n-rtlib=compiler-rt\n")
        put(os.path.join(mroot, "bin", "x86_64-w64-windows-gnu.cfg"), b"-target x86_64-w64-mingw32\n@mingw32-common.cfg\n")
        put(os.path.join(mroot, "licence", "placeholder"), b"")
        put(os.path.join(mroot, "LICENSE.TXT"), b"Apache-2.0 WITH LLVM-exception")
        for v in clang_versions:
            put(os.path.join(mroot, "lib", "clang", v, "include", "stdint.h"), b"// clang header")
            put(os.path.join(mroot, "lib", "clang", v, "lib", "windows", "libclang_rt.builtins-x86_64.a"), b"!<arch>\n")
        put(os.path.join(mroot, "x86_64-w64-mingw32", "lib", "libc++.a"), b"!<arch>\n")
        put(os.path.join(mroot, "x86_64-w64-mingw32", "lib", "libpthread.a"), b"!<arch>\n")
        if new_zip:
            put(os.path.join(mroot, "include", "windows.h"), b"// mingw header")
            put(os.path.join(mroot, "include", "c++", "v1", "string"), b"// libc++ string")
        else:
            put(os.path.join(mroot, "x86_64-w64-mingw32", "include", "placeholder"), b"")
            if generic:
                put(os.path.join(mroot, "generic-w64-mingw32", "include", "windows.h"), b"// mingw header")
        put(os.path.join(mroot, "aarch64-w64-mingw32", "lib", "libc++.a"), b"other arch")
        put(os.path.join(sysroot, "include", "SDL2", "SDL.h"), b"// sdl")
        put(os.path.join(sysroot, "include", "opus", "opus.h"), b"// opus")
        put(os.path.join(sysroot, "LICENSE.txt"), b"LGPL")
        put(os.path.join(sysroot, "share", "licenses", "openssl", "LICENSE"), b"Apache-2.0")
        put(os.path.join(sysroot, "share", "licenses", "opus", "COPYING"), b"BSD-3-Clause")
        put(os.path.join(sysroot, "share", "licenses", "SDL2", "LICENSE.txt"), b"zlib")
        for f in SYSROOT_DLLS + ["ffmpeg.exe", "sdl2-config"]:
            put(os.path.join(sysroot, "bin", f), b"MZ " + f.encode())
        for f in MINGW_DLLS:
            put(os.path.join(sysroot, "lib", "lib" + f[:-4] + ".dll.a"), b"!<arch>\n")
        put(os.path.join(sysroot, "lib", "libpthread.a"), b"!<arch>\n")
        put(os.path.join(sysroot, "lib", "ossl-modules", "legacy.dll"), b"module")
        return mroot, sysroot

    def _run_place_mingw(self, d, exes=None, tools=None, drop_licenses=False, clang_versions=("23",), generic=True,
                         new_zip=False):
        mroot, sysroot = self._fake_mingw(d, (exes, tools) if tools else exes,
                                          clang_versions=clang_versions, generic=generic, new_zip=new_zip)
        if drop_licenses:
            shutil.rmtree(os.path.join(sysroot, "share", "licenses"))
        runtime_from = os.path.join(d, "build")
        put(os.path.join(runtime_from, "afterglow_vk.dll"), b"MZ afterglow_vk")
        lz4_src = os.path.join(d, "lz4src")
        put(os.path.join(lz4_src, "lib", "lz4.c"), b"int x;")
        conv = os.path.join(d, "bundle", "converter")
        os.makedirs(conv, exist_ok=True)
        man = {}
        calls = []
        env = {"AFTERGLOW_MINGW": mroot, "RX_WIN_SYSROOT": sysroot, "AG_LZ4_SRC": lz4_src, "AG_ZSTD_SRC": ""}
        with mock.patch.dict(os.environ, env), mock.patch.object(make_bundle, "run", calls.append):
            with contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=runtime_from), man)
        return conv, man, calls

    def test_place_mingw_stages_x86_64_only_tree_and_manifest(self):
        with tempfile.TemporaryDirectory() as d:
            conv, man, calls = self._run_place_mingw(d)
            self.assertEqual(man["toolchain"], "mingw")
            self.assertEqual(man["tool_suffix"], "")
            self.assertEqual(man["tools"], {"clang": "clang", "clangxx": "clang++", "lld": "ld.lld",
                                            "cxxfilt": "llvm-cxxfilt", "windres": "llvm-windres", "rc": "llvm-rc"})
            self.assertEqual(man["clang_major"], "23")
            self.assertEqual(man["link_libs"], make_bundle.MINGW_LINK_LIBS)
            self.assertEqual(man["link_syslibs"], make_bundle.MINGW_SYS_LIBS)
            self.assertEqual(man["link_flags"], ["-Wl,--stack,0x800000", "-mwindows"])
            self.assertEqual(man["system_libs"], [])
            self.assertEqual(man["libs"], [])
            self.assertEqual(man["runtime"], ["afterglow_vk.dll"] + MINGW_DLLS)
            # the tools are the release's binaries under the names the driver expects
            for f in ("clang", "clang++", "ld.lld", "llvm-cxxfilt", "llvm-windres", "llvm-rc"):
                self.assertTrue(os.path.isfile(os.path.join(conv, "bin", f)), f)
            self.assertEqual(read(os.path.join(conv, "bin", "clang++")), b"tool clang++")
            self.assertEqual(read(os.path.join(conv, "bin", "ld.lld")), b"tool lld")
            # the driver's config files: C++ links then use libc++/libunwind/compiler-rt, not -lstdc++/-lgcc
            self.assertEqual(read(os.path.join(conv, "bin", "mingw32-common.cfg")), b"-stdlib=libc++\n-rtlib=compiler-rt\n")
            self.assertIn(b"@mingw32-common.cfg", read(os.path.join(conv, "bin", "x86_64-w64-windows-gnu.cfg")))
            # the x86_64 tree only, plus clang's headers and the one builtins library
            self.assertTrue(os.path.isfile(os.path.join(conv, "x86_64-w64-mingw32", "lib", "libc++.a")))
            self.assertTrue(os.path.isfile(os.path.join(conv, "x86_64-w64-mingw32", "include", "placeholder")))
            self.assertFalse(os.path.exists(os.path.join(conv, "generic-w64-mingw32")))
            self.assertFalse(os.path.exists(os.path.join(conv, "aarch64-w64-mingw32")))
            self.assertTrue(os.path.isfile(os.path.join(conv, "lib", "clang", "23", "include", "stdint.h")))
            self.assertTrue(os.path.isfile(os.path.join(conv, "lib", "clang", "23", "lib", "windows",
                                                        "libclang_rt.builtins-x86_64.a")))
            self.assertTrue(os.path.isfile(os.path.join(conv, "llvm-mingw", "LICENSE.TXT")))
            # RX_WIN_SYSROOT: headers, libraries and only the runtime DLLs the link names
            self.assertTrue(os.path.isfile(os.path.join(conv, "sysroot", "include", "SDL2", "SDL.h")))
            self.assertTrue(os.path.isfile(os.path.join(conv, "sysroot", "lib", "libSDL2.dll.a")))
            self.assertTrue(os.path.isfile(os.path.join(conv, "sysroot", "lib", "ossl-modules", "legacy.dll")))
            self.assertEqual(read(os.path.join(conv, "sysroot", "LICENSE.txt")), b"LGPL")
            self.assertEqual(read(os.path.join(conv, "sysroot", "licenses", "openssl", "LICENSE")), b"Apache-2.0")
            self.assertEqual(read(os.path.join(conv, "sysroot", "licenses", "opus", "COPYING")), b"BSD-3-Clause")
            self.assertEqual(read(os.path.join(conv, "sysroot", "licenses", "SDL2", "LICENSE.txt")), b"zlib")
            rt = sorted(os.listdir(os.path.join(conv, "prebuilt", "runtime")))
            self.assertEqual(rt, ["afterglow_vk.dll"])   # (not the sysroot runtime DLLs: those are at the root)
            self.assertNotIn("avfilter-12.dll", rt)
            self.assertEqual(read(os.path.join(conv, "prebuilt", "runtime", "afterglow_vk.dll")), b"MZ afterglow_vk")
            # the launcher at the bundle root imports these DLLs directly: staged beside it, not duplicated
            root = os.path.dirname(conv)
            for f in MINGW_DLLS:
                self.assertTrue(os.path.isfile(os.path.join(root, f)), f)
                self.assertEqual(read(os.path.join(root, f)), b"MZ " + f.encode())
                self.assertFalse(os.path.exists(os.path.join(conv, "prebuilt", "runtime", f)), f)
            self.assertNotIn("avfilter-12.dll", os.listdir(root))
            self.assertNotIn("afterglow_vk.dll", os.listdir(root))
            # lz4.dll is built here with the release's clang, for the mingw target, into the bundle's bin
            self.assertEqual(len(calls), 1)
            cmd = calls[0]
            self.assertEqual(os.path.basename(cmd[0]), "clang")
            self.assertIn("--target=x86_64-w64-mingw32", cmd)
            self.assertIn("-shared", cmd)
            self.assertIn("-fuse-ld=lld", cmd)
            self.assertEqual(cmd[-1], os.path.join(conv, "bin", "lz4.dll"))
            self.assertTrue(cmd[-3].endswith("lz4.c"))

    def test_place_mingw_windows_release_exes_and_missing_clangxx(self):
        with tempfile.TemporaryDirectory() as d:
            conv, man, calls = self._run_place_mingw(d, exes=".exe",
                                                     tools=("clang", "lld", "llvm-cxxfilt",
                                                            "llvm-windres", "llvm-rc"))
            self.assertEqual(man["tool_suffix"], ".exe")
            self.assertEqual(man["tools"]["clang"], "clang.exe")
            self.assertEqual(man["tools"]["clangxx"], "clang++.exe")   # (no clang++.exe: clang.exe under that name)
            self.assertEqual(man["tools"]["lld"], "ld.lld.exe")
            self.assertEqual(read(os.path.join(conv, "bin", "clang++.exe")), b"tool clang.exe")
            self.assertEqual(os.path.basename(calls[0][0]), "clang.exe")

    def test_place_mingw_stages_the_tuning_tools_only_when_the_release_has_them(self):
        profile = os.path.join("lib", "clang", "23", "lib", "windows", "libclang_rt.profile-x86_64.a")
        with tempfile.TemporaryDirectory() as d:
            conv, man, _ = self._run_place_mingw(d)
            self.assertNotIn("profdata", man["tools"])   # (the launcher's selftest needs every tool the manifest names)
            self.assertFalse(os.path.exists(os.path.join(conv, profile)))
        for ext in ("", ".exe"):
            with tempfile.TemporaryDirectory() as d:
                put(os.path.join(d, "llvm-mingw", "bin", "llvm-profdata" + ext), b"tool profdata")
                put(os.path.join(d, "llvm-mingw", profile), b"!<arch>\nprofile")
                conv, man, _ = self._run_place_mingw(d, exes=ext or None, tools=ext and (
                    "clang", "clang++", "lld", "llvm-cxxfilt", "llvm-windres", "llvm-rc"))
                self.assertEqual(man["tools"]["profdata"], "llvm-profdata" + ext)
                self.assertEqual(read(os.path.join(conv, "bin", "llvm-profdata" + ext)), b"tool profdata")
                self.assertEqual(read(os.path.join(conv, profile)), b"!<arch>\nprofile")

    def test_place_mingw_optional_sdl3_from_runtime_from(self):
        with tempfile.TemporaryDirectory() as d:
            mroot, sysroot = self._fake_mingw(d)
            runtime_from = os.path.join(d, "build")
            put(os.path.join(runtime_from, "afterglow_vk.dll"), b"MZ vk")
            put(os.path.join(runtime_from, "SDL3.dll"), b"MZ sdl3")
            lz4_src = os.path.join(d, "lz4src")
            put(os.path.join(lz4_src, "lib", "lz4.c"), b"int x;")
            conv = os.path.join(d, "bundle", "converter")
            os.makedirs(conv)
            man = {}
            with mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": mroot, "RX_WIN_SYSROOT": sysroot,
                                              "AG_LZ4_SRC": lz4_src, "AG_ZSTD_SRC": ""}), \
                    mock.patch.object(make_bundle, "run", lambda cmd: None), contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=runtime_from), man)
            self.assertEqual(man["runtime"][-1], "SDL3.dll")
            self.assertEqual(read(os.path.join(conv, "prebuilt", "runtime", "SDL3.dll")), b"MZ sdl3")
            self.assertEqual(sorted(os.listdir(os.path.join(conv, "prebuilt", "runtime"))),
                             ["SDL3.dll", "afterglow_vk.dll"])
            root = os.path.dirname(conv)
            for f in MINGW_DLLS:
                self.assertTrue(os.path.isfile(os.path.join(root, f)), f)
            self.assertNotIn("SDL3.dll", os.listdir(root))

    def test_place_mingw_stages_a_linked_generic_include_tree_once(self):
        # (llvm-mingw's x86_64-w64-mingw32/include is a symlink to ../generic-w64-mingw32/include; clang searches only
        #  the x86_64 path, so the bundle keeps that copy and no second 100 MB generic-w64-mingw32/include)
        with tempfile.TemporaryDirectory() as d:
            mroot, sysroot = self._fake_mingw(d)
            inc = os.path.join(mroot, "x86_64-w64-mingw32", "include")
            os.remove(os.path.join(inc, "placeholder"))
            os.rmdir(inc)
            try:
                os.symlink(os.path.join("..", "generic-w64-mingw32", "include"), inc,
                           target_is_directory=os.name == "nt")
            except OSError as e:
                self.skipTest("no directory symlinks here: %s" % e)
            runtime_from = os.path.join(d, "build")
            put(os.path.join(runtime_from, "afterglow_vk.dll"), b"MZ afterglow_vk")
            lz4_src = os.path.join(d, "lz4src")
            put(os.path.join(lz4_src, "lib", "lz4.c"), b"int x;")
            conv = os.path.join(d, "bundle", "converter")
            os.makedirs(conv)
            man = {}
            env = {"AFTERGLOW_MINGW": mroot, "RX_WIN_SYSROOT": sysroot, "AG_LZ4_SRC": lz4_src, "AG_ZSTD_SRC": ""}
            with mock.patch.dict(os.environ, env), mock.patch.object(make_bundle, "run", lambda cmd: None), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=runtime_from), man)
            self.assertEqual(read(os.path.join(conv, "x86_64-w64-mingw32", "include", "windows.h")), b"// mingw header")
            self.assertFalse(os.path.exists(os.path.join(conv, "generic-w64-mingw32")))

    def test_place_mingw_stages_the_new_zip_root_include_tree(self):
        # (the 20261117 Windows zip has no x86_64-w64-mingw32/include: its headers live under <root>/include)
        with tempfile.TemporaryDirectory() as d:
            conv, man, calls = self._run_place_mingw(d, new_zip=True)
            inc = os.path.join(conv, "x86_64-w64-mingw32", "include")
            self.assertEqual(read(os.path.join(inc, "windows.h")), b"// mingw header")
            self.assertEqual(read(os.path.join(inc, "c++", "v1", "string")), b"// libc++ string")
            self.assertTrue(os.path.isfile(os.path.join(conv, "x86_64-w64-mingw32", "lib", "libc++.a")))
            self.assertFalse(os.path.exists(os.path.join(conv, "include")))
            self.assertFalse(os.path.exists(os.path.join(conv, "generic-w64-mingw32")))

    def test_place_mingw_accepts_missing_generic_w64(self):
        with tempfile.TemporaryDirectory() as d:
            conv, man, calls = self._run_place_mingw(d, generic=False)
            self.assertTrue(os.path.isfile(os.path.join(conv, "x86_64-w64-mingw32", "include", "placeholder")))
            self.assertTrue(os.path.isfile(os.path.join(conv, "x86_64-w64-mingw32", "lib", "libc++.a")))
            self.assertFalse(os.path.exists(os.path.join(conv, "generic-w64-mingw32")))

    def test_place_mingw_sorts_clang_versions_numerically(self):
        with tempfile.TemporaryDirectory() as d:
            conv, man, calls = self._run_place_mingw(d, clang_versions=("9", "23"))
            self.assertEqual(man["clang_major"], "23")
            self.assertTrue(os.path.isfile(os.path.join(conv, "lib", "clang", "23", "include", "stdint.h")))
            self.assertFalse(os.path.exists(os.path.join(conv, "lib", "clang", "9")))

    def test_place_mingw_without_share_licenses(self):
        with tempfile.TemporaryDirectory() as d:
            conv, man, calls = self._run_place_mingw(d, drop_licenses=True)
            self.assertTrue(os.path.isfile(os.path.join(conv, "sysroot", "LICENSE.txt")))
            self.assertFalse(os.path.exists(os.path.join(conv, "sysroot", "licenses")))

    def test_place_mingw_needs_the_env_folders(self):
        with tempfile.TemporaryDirectory() as d:
            conv = os.path.join(d, "bundle")
            os.makedirs(conv)
            with mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": "", "RX_WIN_SYSROOT": ""}):
                with self.assertRaises(SystemExit) as e:
                    make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=d), {})
                self.assertIn("AFTERGLOW_MINGW", str(e.exception))
            with mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": os.path.join(d, "m"), "RX_WIN_SYSROOT": ""}):
                os.makedirs(os.path.join(d, "m", "bin"), exist_ok=True)
                with self.assertRaises(SystemExit) as e:
                    make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=d), {})
                self.assertIn("RX_WIN_SYSROOT", str(e.exception))


class TestMingwMainValidation(unittest.TestCase):
    def _run_main(self, d, extra=(), env=None):
        out = os.path.join(d, "bundle")
        argv = ["make_bundle.py", "--out", out, "--runtime-from", d, "--mingw"] + list(extra)
        err = io.StringIO()
        with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, env or {}, clear=True), \
             mock.patch.object(toolchain, "windows",
                               lambda: os.environ.get("RX_TARGET", "").lower() == "windows"), \
             mock.patch.object(make_bundle, "runtime_gen", side_effect=AssertionError("reached runtime_gen")) as rg, \
             mock.patch.object(make_bundle, "dry_run", side_effect=AssertionError("reached dry_run")) as dr, \
             contextlib.redirect_stderr(err):
            with self.assertRaises(SystemExit) as cm:
                make_bundle.main()
        return cm.exception.code, err.getvalue(), out, rg, dr

    def test_mingw_requires_env_and_target_before_dry_run(self):
        cases = [
            ({"RX_WIN_SYSROOT": "/s", "RX_TARGET": "windows"}, "AFTERGLOW_MINGW"),
            ({"AFTERGLOW_MINGW": "/m", "RX_TARGET": "windows"}, "RX_WIN_SYSROOT"),
            ({"AFTERGLOW_MINGW": "/m", "RX_WIN_SYSROOT": "/s", "RX_TARGET": "linux"}, "RX_TARGET"),
            ({"AFTERGLOW_MINGW": "/m", "RX_WIN_SYSROOT": "/s"}, "RX_TARGET"),
        ]
        with tempfile.TemporaryDirectory() as d:
            for env, needle in cases:
                code, err, out, rg, dr = self._run_main(d, env=env)
                self.assertEqual(code, 2)
                self.assertIn(needle, err)
                self.assertFalse(os.path.exists(out))
                rg.assert_not_called()
                dr.assert_not_called()

    def test_mingw_rejects_sysroot_msvc_before_compile(self):
        env = {"AFTERGLOW_MINGW": "/m", "RX_WIN_SYSROOT": "/s", "RX_TARGET": "windows"}
        with tempfile.TemporaryDirectory() as d:
            code, err, out, rg, dr = self._run_main(d, extra=("--sysroot-msvc",), env=env)
            self.assertEqual(code, 2)
            self.assertIn("--sysroot-msvc", err)
            self.assertFalse(os.path.exists(out))
            rg.assert_not_called()
            dr.assert_not_called()

    def test_valid_mingw_env_passes_validation(self):
        env = {"AFTERGLOW_MINGW": "/m", "RX_WIN_SYSROOT": "/s", "RX_TARGET": "windows",
               "PATH": os.environ.get("PATH", "")}
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "bundle")
            argv = ["make_bundle.py", "--out", out, "--runtime-from", d, "--mingw"]
            with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, env, clear=True), \
                 mock.patch.object(toolchain, "windows",
                                   lambda: os.environ.get("RX_TARGET", "").lower() == "windows"), \
                 mock.patch.object(make_bundle, "runtime_gen", side_effect=RuntimeError("reached")) as rg:
                with self.assertRaisesRegex(RuntimeError, "reached"):
                    make_bundle.main()
            rg.assert_called_once()

    def test_valid_mingw_env_on_native_windows_needs_no_rx_target(self):
        env = {"AFTERGLOW_MINGW": "/m", "RX_WIN_SYSROOT": "/s", "PATH": os.environ.get("PATH", "")}
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "bundle")
            argv = ["make_bundle.py", "--out", out, "--runtime-from", d, "--mingw"]
            with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, env, clear=True), \
                 mock.patch.object(toolchain, "windows", return_value=True), \
                 mock.patch.object(make_bundle, "runtime_gen", side_effect=RuntimeError("reached")) as rg:
                with self.assertRaisesRegex(RuntimeError, "reached"):
                    make_bundle.main()
            rg.assert_called_once()



class TestLiftSig(unittest.TestCase):
    def test_host_edit_keeps_it_and_an_added_hle_changes_it(self):
        with tempfile.TemporaryDirectory() as d:
            put(os.path.join(d, "nn_x.c"), b"HLE(_ZN2nn1x3FooEv) { RET(0); }\nvoid imp_bar(Ctx *c) { }\n")
            base = make_bundle.lift_sig(d)
            put(os.path.join(d, "nn_x.c"), b"HLE(_ZN2nn1x3FooEv) { RET(1); }\nvoid imp_bar(Ctx *c) { RET(2); }\n")
            put(os.path.join(d, "hos_y.c"), b"int helper(void) { return 3; }\n")
            put(os.path.join(d, "hos.h"), b"#define X 1\n")
            self.assertEqual(make_bundle.lift_sig(d), base)
            put(os.path.join(d, "nn_z.c"), b"HLE(_ZN2nn1z3BazEv) { }\n")
            self.assertNotEqual(make_bundle.lift_sig(d), base)

    def test_an_address_hook_edit_changes_it(self):
        hooks = os.path.join(make_bundle.REPO, "scripts", "hooks")
        name = next(f for f in sorted(os.listdir(hooks)) if f.endswith(".txt"))
        base = make_bundle.lift_sig()

        def edited(path, *a, **k):
            if os.path.basename(path) == name:
                with open(path, "rb") as f:
                    return io.BytesIO(f.read() + b"\n# edited\n")
            return open(path, *a, **k)
        with mock.patch.object(make_bundle, "open", edited, create=True):
            self.assertNotEqual(make_bundle.lift_sig(), base)
        self.assertEqual(make_bundle.lift_sig(), base)


class TestHostSig(unittest.TestCase):
    def sig(self, root, flag="-O2", src_text='#include "a.h"\n#include "../gpu/vk/vk_api.h"\n#include "v.h"\n'
                                                '#include "opus.h"\nint a;\n',
            hdr="#pragma once\n", vk="int vk;\n", ver="#define V 1\n", dep="int opus;\n"):
        put(os.path.join(root, "host", "a.c"), src_text.encode())
        put(os.path.join(root, "host", "a.h"), hdr.encode())
        put(os.path.join(root, "gpu", "vk", "vk_api.h"), vk.encode())
        scratch, ff = os.path.join(root, "_make"), os.path.join(root, "ff")
        gen = os.path.join(scratch, "sa", "gen")
        put(os.path.join(scratch, "sa", "build", "v.h"), ver.encode())   # (the generated version header: never counted)
        put(os.path.join(scratch, "deps", "opus", "opus.h"), dep.encode())   # (the MSVC deps junction: counted)
        cmd = ["clang", flag, "-I" + gen, "-I" + os.path.join(root, "host"), "-I" + os.path.join(ff, "include"),
               "-I" + os.path.join(scratch, "sa", "build"),
               "-I" + os.path.join(scratch, "deps", "opus"), "-MD", "-MF", "a.d", "-c",
               os.path.join(root, "host", "a.c"), "-o", "a.o"]
        with mock.patch.object(make_bundle, "REPO", root), mock.patch.dict(os.environ, {"AG_FFMPEG_DIR": ff}):
            return make_bundle.host_sig([cmd], gen, None, scratch, ["-I{src}/host"])

    def test_paths_do_not_count_and_code_flags_and_headers_do(self):
        with tempfile.TemporaryDirectory() as d1, tempfile.TemporaryDirectory() as d2:
            base = self.sig(d1)
            self.assertEqual(base, self.sig(d2))
            self.assertNotEqual(base, self.sig(d2, flag="-O3"))
            self.assertNotEqual(base, self.sig(d2, src_text='#include "a.h"\nint b;\n'))
            self.assertNotEqual(base, self.sig(d2, hdr="#define X 1\n"))

    @unittest.skipUnless(shutil.which("clang"), "needs clang")
    def test_a_header_outside_host_counts_and_the_scratch_version_does_not(self):
        with tempfile.TemporaryDirectory() as d1, tempfile.TemporaryDirectory() as d2:
            base = self.sig(d1)
            self.assertNotEqual(base, self.sig(d2, vk="int vk2;\n"))
            self.assertNotEqual(base, self.sig(d2, dep="int opus2;\n"))
            self.assertEqual(base, self.sig(d2, ver="#define V 2\n"))


class TestSelftestTimeout(unittest.TestCase):
    def test_selftest_timeout_raises_system_exit(self):
        cmd = ["afterglow.exe", "--selftest"]
        with mock.patch.object(make_bundle.subprocess, "run",
                               side_effect=subprocess.TimeoutExpired(cmd, make_bundle.SELFTEST_TIMEOUT)) as run:
            with self.assertRaises(SystemExit) as cm:
                make_bundle.selftest_run(cmd, capture_output=True, text=True)
        self.assertIn("selftest timed out", str(cm.exception))
        self.assertEqual(run.call_args.kwargs["timeout"], make_bundle.SELFTEST_TIMEOUT)


class TestStagePython(unittest.TestCase):
    def _make_python_zip(self, path, pth=None):
        if pth is None:
            pth = b"python312.zip\r\n.\r\n\r\n# Uncomment to run site.main() automatically\r\n#import site\r\n"
        with zipfile.ZipFile(path, "w") as z:
            for name in ("python.exe", "python312.dll", "python312.zip", "LICENSE.txt"):
                z.writestr(name, b"stub")
            z.writestr("python312._pth", pth)

    def _make_wheel(self, path):
        with zipfile.ZipFile(path, "w") as z:
            z.writestr("lz4/block/__init__.py", b"# lz4.block")
            z.writestr("lz4/block/_block.cp312-win_amd64.pyd", b"MZ")
            z.writestr("lz4-4.3.3.dist-info/LICENSE", b"BSD")

    def _fixtures(self, d):
        py_zip = os.path.join(d, "py.zip")
        wheel = os.path.join(d, "lz4.whl")
        self._make_python_zip(py_zip)
        self._make_wheel(wheel)
        return py_zip, wheel

    def _download_fake(self, py_zip, wheel):
        def fake(url, sha, dest):
            self.assertEqual(sha, make_bundle.PINNED_PYTHON_SHA256 if url == make_bundle.PINNED_PYTHON_URL
                             else make_bundle.PINNED_LZ4_SHA256)
            with open(py_zip if url == make_bundle.PINNED_PYTHON_URL else wheel, "rb") as f:
                put(dest, f.read())
            return dest
        return fake

    def test_stage_python_unpacks_runtime_and_wheel_and_adds_site_packages_to_pth(self):
        with tempfile.TemporaryDirectory() as d:
            py_zip, wheel = self._fixtures(d)
            root = os.path.join(d, "bundle")
            with mock.patch.object(make_bundle, "download_pinned", side_effect=self._download_fake(py_zip, wheel)), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.stage_python(root, os.path.join(root, "_make"))
            py = os.path.join(root, "toolchain", "python")
            for name in ("python.exe", "python312.dll", "python312.zip", "python312._pth", "LICENSE.txt"):
                self.assertTrue(os.path.isfile(os.path.join(py, name)), name)
            with open(os.path.join(py, "python312._pth"), "rb") as f:
                pth = f.read()
            self.assertEqual(pth, b"python312.zip\r\n.\r\nLib\\site-packages\r\n\r\n"
                                   b"# Uncomment to run site.main() automatically\r\n#import site\r\n")
            site = os.path.join(py, "Lib", "site-packages")
            self.assertTrue(os.path.isfile(os.path.join(site, "lz4", "block", "__init__.py")))
            self.assertTrue(os.path.isfile(os.path.join(site, "lz4", "block", "_block.cp312-win_amd64.pyd")))

    def test_stage_python_refresh_removes_stale_files_and_does_not_duplicate_pth_entry(self):
        with tempfile.TemporaryDirectory() as d:
            py_zip, wheel = self._fixtures(d)
            root = os.path.join(d, "bundle")
            fake = self._download_fake(py_zip, wheel)
            with mock.patch.object(make_bundle, "download_pinned", side_effect=fake), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.stage_python(root, os.path.join(root, "_make"))
                stale = os.path.join(root, "toolchain", "python", "stale.txt")
                with open(stale, "w") as f:
                    f.write("stale")
                make_bundle.stage_python(root, os.path.join(root, "_make"))
            py = os.path.join(root, "toolchain", "python")
            self.assertFalse(os.path.exists(stale))
            with open(os.path.join(py, "python312._pth"), "rb") as f:
                pth = f.read()
            self.assertEqual(pth.count(b"Lib\\site-packages"), 1)

    def test_extract_zip_rejects_path_traversal(self):
        with tempfile.TemporaryDirectory() as d:
            zpath = os.path.join(d, "bad.zip")
            with zipfile.ZipFile(zpath, "w") as z:
                z.writestr("../escape", b"x")
            with self.assertRaises(SystemExit) as e:
                make_bundle.extract_zip(zpath, os.path.join(d, "out"))
            self.assertIn("escapes", str(e.exception))

    def test_download_pinned_verifies_sha256_and_removes_a_mismatch(self):
        data = b"pinned payload"
        good = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory() as d:
            dest = os.path.join(d, "x.zip")
            with mock.patch.object(make_bundle.urllib.request, "urlopen", return_value=io.BytesIO(data)), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.download_pinned("https://example.invalid/x.zip", good, dest)
            with open(dest, "rb") as f:
                self.assertEqual(f.read(), data)
            bad = os.path.join(d, "bad.zip")
            with mock.patch.object(make_bundle.urllib.request, "urlopen", return_value=io.BytesIO(data)), \
                    contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as e:
                    make_bundle.download_pinned("https://example.invalid/x.zip", "0" * 64, bad)
            self.assertIn("sha256 mismatch", str(e.exception))
            self.assertFalse(os.path.exists(bad))


class TestLz4Source(unittest.TestCase):
    def test_flag_and_env_find_lib_lz4_c(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "lz4")
            put(os.path.join(src, "lib", "lz4.c"), b"int x;")
            with mock.patch.dict(os.environ, {"AG_LZ4_SRC": src}):
                self.assertEqual(make_bundle.lz4_source(), os.path.join(src, "lib", "lz4.c"))
                self.assertEqual(make_bundle.lz4_source(src), os.path.join(src, "lib", "lz4.c"))
            other = os.path.join(d, "other")
            put(os.path.join(other, "lib", "lz4.c"), b"int y;")
            with mock.patch.dict(os.environ, {"AG_LZ4_SRC": src}):
                self.assertEqual(make_bundle.lz4_source(other), os.path.join(other, "lib", "lz4.c"))

    def test_missing_or_incomplete_source_is_a_clear_error(self):
        with tempfile.TemporaryDirectory() as d:
            with mock.patch.dict(os.environ, {"AG_LZ4_SRC": ""}):
                with self.assertRaises(SystemExit) as e:
                    make_bundle.lz4_source()
                self.assertIn("--lz4-src", str(e.exception))
                self.assertIn("AG_LZ4_SRC", str(e.exception))
            with self.assertRaises(SystemExit) as e:
                make_bundle.lz4_source(d)   # (a folder without lib/lz4.c)
            self.assertIn("lz4.c", str(e.exception))

    def test_place_mingw_prefers_explicit_lz4_src_over_env(self):
        with tempfile.TemporaryDirectory() as d:
            mroot, sysroot = self._fake_mingw(d)
            runtime_from = os.path.join(d, "build")
            put(os.path.join(runtime_from, "afterglow_vk.dll"), b"MZ vk")
            explicit = os.path.join(d, "explicit-lz4")
            put(os.path.join(explicit, "lib", "lz4.c"), b"int explicit_lz4;")
            conv = os.path.join(d, "bundle", "converter")
            os.makedirs(conv)
            calls = []
            env = {"AFTERGLOW_MINGW": mroot, "RX_WIN_SYSROOT": sysroot, "AG_LZ4_SRC": os.path.join(d, "missing"),
                   "AG_ZSTD_SRC": ""}
            a = types.SimpleNamespace(runtime_from=runtime_from, lz4_src=explicit)
            with mock.patch.dict(os.environ, env), mock.patch.object(make_bundle, "run", calls.append), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv, a, {})
            self.assertEqual(calls[0][-3], os.path.join(explicit, "lib", "lz4.c"))

    def _fake_mingw(self, d):
        # (reuse the helpers of TestMingwPieces without depending on its test order)
        t = TestMingwPieces()
        return t._fake_mingw(d)


class TestDryRunGate(unittest.TestCase):
    def test_build_py_runtime_only_needs_dry_run(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "build.py"), "--runtime-only",
                                "--work", d], capture_output=True, text=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("--runtime-only: only with --dry-run", r.stderr)

    def test_build_py_accepts_runtime_only_with_dry_run(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "build.py"), "--dry-run",
                                "--runtime-only", "--work", d], capture_output=True, text=True)
            self.assertNotIn("only with --dry-run", r.stderr)
            self.assertNotIn("--runtime-only", r.stderr)


class TestToolchainHostWhich(unittest.TestCase):
    def test_which_host_skips_the_cross_toolchain_but_plain_which_takes_it(self):
        with tempfile.TemporaryDirectory() as d:
            mbin, hbin = os.path.join(d, "mingw", "bin"), os.path.join(d, "host", "bin")
            put_exe(os.path.join(mbin, "clang++"), b"cross")
            put_exe(os.path.join(hbin, "clang++"), b"host")
            env = {"AFTERGLOW_MINGW": os.path.join(d, "mingw"), "PATH": mbin + os.pathsep + hbin}
            with mock.patch.dict(os.environ, env):
                self.assertEqual(toolchain.which("clang++"), os.path.join(mbin, "clang++"))
                self.assertEqual(toolchain.which("clang++", host=True), os.path.join(hbin, "clang++"))

    def test_which_host_picks_the_first_non_mingw_folder(self):
        with tempfile.TemporaryDirectory() as d:
            mbin, obin, hbin = (os.path.join(d, x, "bin") for x in ("mingw", "other", "host"))
            for f in (os.path.join(mbin, "clang"), os.path.join(obin, "clang"), os.path.join(hbin, "clang")):
                put_exe(f, b"x")
            env = {"AFTERGLOW_MINGW": os.path.join(d, "mingw"), "PATH": os.pathsep.join([mbin, obin, hbin])}
            with mock.patch.dict(os.environ, env):
                self.assertEqual(toolchain.which("clang", host=True), os.path.join(obin, "clang"))

    def test_which_host_none_when_only_the_cross_toolchain_has_it(self):
        with tempfile.TemporaryDirectory() as d:
            mbin, hbin = os.path.join(d, "mingw", "bin"), os.path.join(d, "host", "bin")
            put_exe(os.path.join(mbin, "clang"), b"cross")
            put_exe(os.path.join(hbin, "readelf"), b"not clang")
            env = {"AFTERGLOW_MINGW": os.path.join(d, "mingw"), "PATH": mbin + os.pathsep + hbin}
            with mock.patch.dict(os.environ, env):
                self.assertIsNone(toolchain.which("clang", host=True))
                self.assertEqual(toolchain.which("clang"), os.path.join(mbin, "clang"))

    def test_find_host_skips_afterglow_mingw_on_a_cross_build(self):
        with tempfile.TemporaryDirectory() as d:
            mbin, hbin = os.path.join(d, "mingw", "bin"), os.path.join(d, "host", "bin")
            put_exe(os.path.join(mbin, "clang++"), b"cross")
            put_exe(os.path.join(hbin, "clang++"), b"host")
            env = {"AFTERGLOW_MINGW": os.path.join(d, "mingw"), "RX_TARGET": "windows", "EMSDK": "",
                   "HOME": os.path.join(d, "empty-home"), "PATH": mbin + os.pathsep + hbin}
            with mock.patch.dict(os.environ, env):
                if os.name != "nt":
                    self.assertEqual(toolchain.find("clang++", host=True), os.path.join(hbin, "clang++"))
                self.assertEqual(toolchain.find("clang++", host=False), os.path.join(mbin, "clang++"))

    def test_in_mingw_follows_symlinks(self):
        with tempfile.TemporaryDirectory() as d:
            mroot = os.path.join(d, "mingw")
            put(os.path.join(mroot, "bin", "clang++"), b"x")
            link = os.path.join(d, "link")
            try:
                os.symlink(mroot, link, target_is_directory=os.name == "nt")
            except OSError as e:
                self.skipTest("no directory symlinks here: %s" % e)
            with mock.patch.dict(os.environ, {"AFTERGLOW_MINGW": link}):
                self.assertTrue(toolchain.in_mingw(os.path.join(mroot, "bin", "clang++")))
                self.assertTrue(toolchain.in_mingw(os.path.join(link, "bin", "clang++")))
                self.assertFalse(toolchain.in_mingw(os.path.join(d, "elsewhere", "clang++")))


class TestMingwZstd(unittest.TestCase):
    def _source(self, d, name="zstd-src"):
        src = os.path.join(d, name)
        put(os.path.join(src, "LICENSE"), b"BSD-3-Clause\n")
        put(os.path.join(src, "lib", "zstd.h"), b"#define ZSTD_H 1\n")
        for sub in ("common", "compress", "decompress"):
            put(os.path.join(src, "lib", sub, sub + ".c"), ("int %s_f;\n" % sub).encode())
        return src

    def _fake_subprocess(self, calls, lock):
        def fake_run(cmd, **kw):
            with lock:
                calls.append(cmd)
            if "-c" in cmd:
                out = cmd[cmd.index("-o") + 1]
                os.makedirs(os.path.dirname(out), exist_ok=True)
                put(out, b"obj")
            elif "rcs" in cmd:
                put(cmd[cmd.index("rcs") + 1], b"!<arch>\n")
            return subprocess.CompletedProcess(cmd, 0, "", "")
        return fake_run

    def test_invalid_or_unset_source_returns_none(self):
        with tempfile.TemporaryDirectory() as d:
            with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": ""}):
                self.assertIsNone(build.mingw_zstd(os.path.join(d, "w"), ["clang"]))
            with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": d}):
                self.assertIsNone(build.mingw_zstd(os.path.join(d, "w"), ["clang"]))
            src = self._source(d)
            shutil.rmtree(os.path.join(src, "lib", "decompress"))
            with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": src}):
                self.assertIsNone(build.mingw_zstd(os.path.join(d, "w"), ["clang"]))

    def test_builds_archive_once_and_returns_cflags(self):
        with tempfile.TemporaryDirectory() as d:
            src = self._source(d)
            work = os.path.join(d, "work")
            calls, lock = [], threading.Lock()
            fake = self._fake_subprocess(calls, lock)
            with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": src}), \
                    mock.patch.object(build.subprocess, "run", side_effect=fake):
                got = build.mingw_zstd(work, ["clang"], make=True)
            lib = os.path.join(work, "deps", "zstd", "libzstd.a")
            self.assertEqual(got, (["-I" + os.path.join(src, "lib"), "-DHOS_HAVE_ZSTD"], lib))
            compile_cmds = [c for c in calls if "-c" in c]
            self.assertEqual(sorted(os.path.basename(c[c.index("-c") + 1]) for c in compile_cmds),
                             ["common.c", "compress.c", "decompress.c"])
            for c in compile_cmds:
                self.assertEqual(c[0], "clang")
                for flag in ("-O2", "-g0", "-DZSTD_DISABLE_ASM", "-I" + os.path.join(src, "lib")):
                    self.assertIn(flag, c)
            ar_cmds = [c for c in calls if "rcs" in c]
            self.assertEqual(len(ar_cmds), 1)
            self.assertEqual(ar_cmds[0][2], lib)
            self.assertEqual(len(ar_cmds[0]) - 3, 3)
            self.assertEqual(read(lib), b"!<arch>\n")
            calls.clear()
            with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": src}), \
                    mock.patch.object(build.subprocess, "run", side_effect=fake):
                self.assertEqual(build.mingw_zstd(work, ["clang"], make=True)[1], lib)
            self.assertEqual(calls, [])
            work2 = os.path.join(d, "work2")
            with mock.patch.dict(os.environ, {"AG_ZSTD_SRC": src}), \
                    mock.patch.object(build.subprocess, "run", side_effect=AssertionError("compiled")):
                self.assertEqual(build.mingw_zstd(work2, ["clang"], make=False),
                                 (["-I" + os.path.join(src, "lib"), "-DHOS_HAVE_ZSTD"],
                                  os.path.join(work2, "deps", "zstd", "libzstd.a")))

    def test_place_mingw_builds_static_libzstd_and_appends_lzstd(self):
        with tempfile.TemporaryDirectory() as d:
            mroot, sysroot = TestMingwPieces()._fake_mingw(d)
            src = self._source(d)
            runtime_from = os.path.join(d, "build")
            put(os.path.join(runtime_from, "afterglow_vk.dll"), b"MZ vk")
            lz4_src = os.path.join(d, "lz4src")
            put(os.path.join(lz4_src, "lib", "lz4.c"), b"int x;")
            conv = os.path.join(d, "bundle", "converter")
            os.makedirs(conv)
            man = {}
            calls, lock, lz4_calls = [], threading.Lock(), []
            env = {"AFTERGLOW_MINGW": mroot, "RX_WIN_SYSROOT": sysroot, "AG_LZ4_SRC": lz4_src, "AG_ZSTD_SRC": src}
            with mock.patch.dict(os.environ, env), \
                    mock.patch.object(make_bundle, "run", lz4_calls.append), \
                    mock.patch.object(build.subprocess, "run", side_effect=self._fake_subprocess(calls, lock)), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=runtime_from), man)
            self.assertEqual(read(os.path.join(conv, "sysroot", "lib", "libzstd.a")), b"!<arch>\n")
            self.assertEqual(read(os.path.join(conv, "sysroot", "licenses", "zstd-LICENSE.txt")),
                             b"BSD-3-Clause\n")
            self.assertEqual(man["link_libs"], make_bundle.MINGW_LINK_LIBS + ["-lzstd"])
            self.assertEqual(man["runtime"], ["afterglow_vk.dll"] + MINGW_DLLS)
            self.assertEqual(make_bundle.runtime_dlls(os.path.join(sysroot, "bin"),
                                                      make_bundle.MINGW_LINK_LIBS), MINGW_DLLS)
            root = os.path.dirname(conv)
            self.assertFalse(os.path.exists(os.path.join(root, "libzstd.dll")))
            self.assertFalse(os.path.exists(os.path.join(conv, "prebuilt", "runtime", "libzstd.dll")))
            self.assertEqual(len(lz4_calls), 1)
            self.assertEqual(len([c for c in calls if "rcs" in c]), 1)

    def test_place_mingw_links_sysroot_libzstd_without_dll(self):
        with tempfile.TemporaryDirectory() as d:
            mroot, sysroot = TestMingwPieces()._fake_mingw(d)
            put(os.path.join(sysroot, "lib", "libzstd.a"), b"!<arch>\nsysroot\n")
            put(os.path.join(sysroot, "bin", "libzstd.dll"), b"MZ zstd")
            runtime_from = os.path.join(d, "build")
            put(os.path.join(runtime_from, "afterglow_vk.dll"), b"MZ vk")
            lz4_src = os.path.join(d, "lz4src")
            put(os.path.join(lz4_src, "lib", "lz4.c"), b"int x;")
            conv = os.path.join(d, "bundle", "converter")
            os.makedirs(conv)
            man = {}
            env = {"AFTERGLOW_MINGW": mroot, "RX_WIN_SYSROOT": sysroot, "AG_LZ4_SRC": lz4_src,
                   "AG_ZSTD_SRC": ""}
            with mock.patch.dict(os.environ, env), \
                    mock.patch.object(make_bundle, "run", lambda cmd: None), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=runtime_from), man)
            self.assertEqual(read(os.path.join(conv, "sysroot", "lib", "libzstd.a")),
                             b"!<arch>\nsysroot\n")
            self.assertEqual(man["link_libs"], make_bundle.MINGW_LINK_LIBS + ["-lzstd"])
            self.assertEqual(man["runtime"], ["afterglow_vk.dll"] + MINGW_DLLS)
            self.assertNotIn("libzstd.dll", man["runtime"])
            self.assertFalse(os.path.exists(os.path.join(os.path.dirname(conv), "libzstd.dll")))

    def test_zstd_src_option_sets_env_before_dry_run(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "bundle")
            zsrc = self._source(d)
            env = {"AFTERGLOW_MINGW": "/m", "RX_WIN_SYSROOT": "/s", "RX_TARGET": "windows",
                   "PATH": os.environ.get("PATH", "")}
            argv = ["make_bundle.py", "--out", out, "--runtime-from", d, "--mingw", "--zstd-src", zsrc]
            seen = {}

            def check_env(*a, **k):
                seen["AG_ZSTD_SRC"] = os.environ.get("AG_ZSTD_SRC")
                raise RuntimeError("reached dry_run")
            with mock.patch.object(sys, "argv", argv), mock.patch.dict(os.environ, env, clear=True), \
                    mock.patch.object(toolchain, "windows", lambda: True), \
                    mock.patch.object(make_bundle, "runtime_gen", return_value=os.path.join(d, "gen")), \
                    mock.patch.object(make_bundle, "dry_run", side_effect=check_env):
                with self.assertRaisesRegex(RuntimeError, "reached dry_run"):
                    make_bundle.main()
            self.assertEqual(seen["AG_ZSTD_SRC"], zsrc)

    def test_invalid_explicit_zstd_src_fails_fast(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(SystemExit) as e:
                make_bundle.zstd_source(d)
            self.assertIn("--zstd-src", str(e.exception))

    def test_cleanup_scratch_removes_mingw_deps_zstd_tree(self):
        with tempfile.TemporaryDirectory() as d:
            scratch = os.path.join(d, "_make")
            put(os.path.join(scratch, "deps", "zstd", "libzstd.a"), b"!<arch>\n")
            make_bundle.cleanup_scratch(scratch, is_mingw=True)
            self.assertFalse(os.path.exists(scratch))

    def test_place_mingw_strips_libzstd_dll_a_and_requires_static_archive(self):
        with tempfile.TemporaryDirectory() as d:
            # Case 1: AG_ZSTD_SRC set, sysroot also had libzstd.dll.a -> dll.a removed, static libzstd.a used.
            d1 = os.path.join(d, "with-src")
            mroot, sysroot = TestMingwPieces()._fake_mingw(d1)
            put(os.path.join(sysroot, "lib", "libzstd.dll.a"), b"!<arch>\nimp\n")
            src = self._source(d1)
            runtime_from = os.path.join(d1, "build")
            put(os.path.join(runtime_from, "afterglow_vk.dll"), b"MZ vk")
            lz4_src = os.path.join(d1, "lz4src")
            put(os.path.join(lz4_src, "lib", "lz4.c"), b"int x;")
            conv = os.path.join(d1, "bundle", "converter")
            os.makedirs(conv)
            man = {}
            calls, lock = [], threading.Lock()
            env = {"AFTERGLOW_MINGW": mroot, "RX_WIN_SYSROOT": sysroot, "AG_LZ4_SRC": lz4_src, "AG_ZSTD_SRC": src}
            with mock.patch.dict(os.environ, env), \
                    mock.patch.object(make_bundle, "run", lambda cmd: None), \
                    mock.patch.object(build.subprocess, "run", side_effect=self._fake_subprocess(calls, lock)), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv, types.SimpleNamespace(runtime_from=runtime_from), man)
            self.assertTrue(os.path.isfile(os.path.join(conv, "sysroot", "lib", "libzstd.a")))
            self.assertFalse(os.path.exists(os.path.join(conv, "sysroot", "lib", "libzstd.dll.a")))
            self.assertEqual(man["link_libs"], make_bundle.MINGW_LINK_LIBS + ["-lzstd"])

            # Case 2: AG_ZSTD_SRC unset, sysroot only has libzstd.dll.a -> stripped, -lzstd omitted.
            d2 = os.path.join(d, "dll-a-only")
            mroot2, sysroot2 = TestMingwPieces()._fake_mingw(d2)
            put(os.path.join(sysroot2, "lib", "libzstd.dll.a"), b"!<arch>\nimp\n")
            runtime_from2 = os.path.join(d2, "build")
            put(os.path.join(runtime_from2, "afterglow_vk.dll"), b"MZ vk")
            lz4_src2 = os.path.join(d2, "lz4src")
            put(os.path.join(lz4_src2, "lib", "lz4.c"), b"int x;")
            conv2 = os.path.join(d2, "bundle", "converter")
            os.makedirs(conv2)
            man2 = {}
            env2 = {"AFTERGLOW_MINGW": mroot2, "RX_WIN_SYSROOT": sysroot2, "AG_LZ4_SRC": lz4_src2, "AG_ZSTD_SRC": ""}
            with mock.patch.dict(os.environ, env2), \
                    mock.patch.object(make_bundle, "run", lambda cmd: None), \
                    contextlib.redirect_stdout(io.StringIO()):
                make_bundle.place_mingw(conv2, types.SimpleNamespace(runtime_from=runtime_from2), man2)
            self.assertFalse(os.path.exists(os.path.join(conv2, "sysroot", "lib", "libzstd.dll.a")))
            self.assertEqual(man2["link_libs"], make_bundle.MINGW_LINK_LIBS)


class TestHostSigZstd(unittest.TestCase):
    def test_zstd_source_path_is_normalized(self):
        with tempfile.TemporaryDirectory() as d1, tempfile.TemporaryDirectory() as d2:
            def sig_for(root, zdir):
                put(os.path.join(zdir, "lib", "zstd.h"), b"#define ZSTD_H 1\n")
                put(os.path.join(root, "host", "a.c"), b"#include <zstd.h>\nint a;\n")
                scratch = os.path.join(root, "_make")
                gen = os.path.join(scratch, "sa", "gen")
                cmd = ["clang", "-O2", "-I" + zdir + "/lib", "-DHOS_HAVE_ZSTD", "-MD", "-MF", "a.d",
                       "-c", os.path.join(root, "host", "a.c"), "-o", "a.o"]
                with mock.patch.object(make_bundle, "REPO", root), \
                        mock.patch.dict(os.environ, {"AG_ZSTD_SRC": zdir}):
                    return make_bundle.host_sig([cmd], gen, None, scratch, None)
            self.assertEqual(sig_for(d1, os.path.join(d1, "zstd-src")),
                             sig_for(d2, os.path.join(d2, "zstd-src")))


def _minimal_pe64(dll_names):
    """Build a minimal synthetic PE32+ image whose import directory names dll_names."""
    pe_off = 0x80
    opt_sz = 240
    sec_rva = 0x1000
    sec_raw = 0x200
    # Import descriptors (20 bytes each + 20-byte null terminator), followed by NUL-terminated ASCII DLL names
    desc_bytes = (len(dll_names) + 1) * 20
    name_blobs = bytearray()
    descs = bytearray()
    for name in dll_names:
        name_rva = sec_rva + desc_bytes + len(name_blobs)
        name_blobs.extend(name.encode("ascii") + b"\x00")
        descs.extend(struct.pack("<IIIII", 0, 0, 0, name_rva, 0))
    descs.extend(b"\x00" * 20)
    sec_data = bytes(descs + name_blobs)

    buf = bytearray(sec_raw + len(sec_data))
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 0x3C, pe_off)
    buf[pe_off:pe_off + 4] = b"PE\x00\x00"
    struct.pack_into("<HH", buf, pe_off + 6, 1, 0)
    struct.pack_into("<H", buf, pe_off + 20, opt_sz)
    opt_off = pe_off + 24
    struct.pack_into("<H", buf, opt_off, 0x20B)  # PE32+
    # DataDirectory[1] = IMAGE_DIRECTORY_ENTRY_IMPORT at opt_off + 112 + 8
    struct.pack_into("<II", buf, opt_off + 120, sec_rva, len(descs))
    # Single section header (.rdata)
    sec_off = opt_off + opt_sz
    buf[sec_off:sec_off + 8] = b".rdata\x00\x00"
    struct.pack_into("<IIII", buf, sec_off + 8, len(sec_data), sec_rva, len(sec_data), sec_raw)
    buf[sec_raw:sec_raw + len(sec_data)] = sec_data
    return bytes(buf)


class TestPeImportsAndMingwToolDeps(unittest.TestCase):
    def test_pe_dll_imports_reads_synthetic_pe32plus_and_ignores_non_pe(self):
        with tempfile.TemporaryDirectory() as d:
            pe = os.path.join(d, "tool.exe")
            put(pe, _minimal_pe64(["libLLVM-23.dll", "KERNEL32.dll", "libc++.dll"]))
            self.assertEqual(make_bundle._pe_dll_imports(pe), ["libLLVM-23.dll", "KERNEL32.dll", "libc++.dll"])
            non_pe = os.path.join(d, "script.sh")
            put(non_pe, b"#!/bin/sh\necho hi\n")
            self.assertEqual(make_bundle._pe_dll_imports(non_pe), [])

    def test_place_mingw_tool_deps_stages_stub_driver_and_transitive_dlls(self):
        with tempfile.TemporaryDirectory() as d:
            mroot = os.path.join(d, "mingw")
            conv = os.path.join(d, "conv")
            put(os.path.join(conv, "bin", "clang.exe"), _minimal_pe64(["KERNEL32.dll"]))
            put(os.path.join(conv, "bin", "llvm-cxxfilt.exe"), _minimal_pe64(["libLLVM-23.dll"]))
            put(os.path.join(mroot, "bin", "clang-23.exe"), _minimal_pe64(["libclang-cpp.dll"]))
            put(os.path.join(mroot, "bin", "libLLVM-23.dll"), _minimal_pe64(["libc++.dll"]))
            put(os.path.join(mroot, "bin", "libclang-cpp.dll"), _minimal_pe64(["libLLVM-23.dll"]))
            put(os.path.join(mroot, "bin", "libc++.dll"), _minimal_pe64(["libunwind.dll"]))
            put(os.path.join(mroot, "bin", "libunwind.dll"), _minimal_pe64(["KERNEL32.dll"]))
            put(os.path.join(mroot, "bin", "liblldb.dll"), _minimal_pe64(["KERNEL32.dll"]))
            make_bundle._place_mingw_tool_deps(mroot, conv, "23", ".exe")
            staged = sorted(os.listdir(os.path.join(conv, "bin")))
            self.assertEqual(
                staged,
                ["clang-23.exe", "clang.exe", "libLLVM-23.dll", "libc++.dll",
                 "libclang-cpp.dll", "libunwind.dll", "llvm-cxxfilt.exe"],
            )

    def test_place_mingw_tool_deps_skips_full_clang_and_non_exe_host(self):
        with tempfile.TemporaryDirectory() as d:
            mroot = os.path.join(d, "mingw")
            conv = os.path.join(d, "conv")
            # Full-size clang.exe (>= 512 KB) should not duplicate clang-23.exe
            put(os.path.join(conv, "bin", "clang.exe"), _minimal_pe64(["KERNEL32.dll"]) + b"\x00" * (512 * 1024))
            put(os.path.join(mroot, "bin", "clang-23.exe"), _minimal_pe64(["libLLVM-23.dll"]))
            put(os.path.join(mroot, "bin", "libLLVM-23.dll"), _minimal_pe64(["KERNEL32.dll"]))
            make_bundle._place_mingw_tool_deps(mroot, conv, "23", ".exe")
            self.assertEqual(sorted(os.listdir(os.path.join(conv, "bin"))), ["clang.exe"])

            # Linux-host cross-build (suffix == "") must not stage clang-23
            conv_lin = os.path.join(d, "conv-lin")
            put(os.path.join(conv_lin, "bin", "clang"), b"ELF")
            put(os.path.join(mroot, "bin", "clang-23"), b"ELF")
            make_bundle._place_mingw_tool_deps(mroot, conv_lin, "23", "")
            self.assertEqual(sorted(os.listdir(os.path.join(conv_lin, "bin"))), ["clang"])


class TestFastReleaseKnobs(unittest.TestCase):
    def test_release_workflow_passes_fast_to_make_bundle(self):
        wf = read(os.path.join(REPO, ".forgejo", "workflows", "release.yml")).decode("utf-8")
        lines = [l.strip() for l in wf.splitlines() if "make_bundle.py" in l]
        self.assertEqual(len(lines), 1)
        self.assertIn("--fast", lines[0])

    def test_fast_build_stays_v2_safe_and_matches_apprun(self):
        self.assertNotIn("AFTERGLOW_HOST_V3", make_bundle.FAST_BUILD)
        self.assertEqual(make_bundle.FAST_LIFT.get("AG_LIFT_FASTFP"), "1")
        self.assertEqual(make_bundle.FAST_LIFT.get("AG_LIFT_MARKCOALESCE"), "1")
        apprun = read(os.path.join(REPO, "packaging", "appimage", "AppRun")).decode("utf-8")
        # Linux AppImage (clang 18) enables FASTFP/MARKCOALESCE in a separate PR.
        apprun_deferred = {"AG_LIFT_FASTFP", "AG_LIFT_MARKCOALESCE"}
        for k, v in (*make_bundle.FAST_LIFT.items(), *make_bundle.FAST_BUILD.items()):
            if k in apprun_deferred:
                continue
            self.assertIn(f'export {k}="${{{k}-{v}}}"', apprun)
        # Linux AppRun must not set Windows-only AFTERGLOW_TBI=off, and must gate HOST_V3 on /proc/cpuinfo
        self.assertNotIn("AFTERGLOW_TBI", apprun)
        self.assertIn("/proc/cpuinfo", apprun)
        self.assertIn("export AFTERGLOW_HOST_V3=1", apprun)

    def test_v2_safe_cmd(self):
        cmd = ["clang", "-O2", "-march=x86-64-v3", "-mfma", "-ffp-contract=off", "-c", "a64_rt.c", "-o", "a64_rt.o"]
        self.assertEqual(
            make_bundle.v2_safe_cmd(cmd),
            ["clang", "-O2", "-march=x86-64-v2", "-ffp-contract=off", "-c", "a64_rt.c", "-o", "a64_rt.o"],
        )

    def test_host_sig_covers_extra_v3_cmds(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "h.c")
            put(src, b"int x;\n")
            dep = os.path.join(d, "h.d")
            v2 = [["clang", "-O2", "-march=x86-64-v2", "-MD", "-MF", dep, "-c", src, "-o", os.path.join(d, "h.o")]]
            v3a = [["clang", "-O2", "-march=x86-64-v3", "-MD", "-MF", dep, "-c", src, "-o", os.path.join(d, "h.o")]]
            v3b = [["clang", "-O2", "-march=x86-64-v3", "-mfma", "-MD", "-MF", dep, "-c", src, "-o", os.path.join(d, "h.o")]]
            sig_plain = make_bundle.host_sig(v2, d, None, d)
            sig_v3a = make_bundle.host_sig(v2, d, None, d, extra_cmds=v3a)
            sig_v3b = make_bundle.host_sig(v2, d, None, d, extra_cmds=v3b)
            self.assertNotEqual(sig_plain, sig_v3a)
            self.assertNotEqual(sig_v3a, sig_v3b)


if __name__ == "__main__":
    unittest.main()
