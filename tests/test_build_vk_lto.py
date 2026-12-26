"""Unit tests for ThinLTO and the x86-64-v2 baseline in scripts/build_vk.py.

Covers the shader-stamp invariant (LTO/arch never enter AFTERGLOW_SHADER_STAMP), the
AFTERGLOW_VK_LTO / AFTERGLOW_VK_ARCH gating (shared vs --static, Linux clang+lld vs
GCC fallback), object-cache invalidation via flags.stamp, and the per-toolchain
compile/link flags (MSVC lld-link, MinGW lld, Linux ELF lld, Apple ld64).
"""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import build_vk  # noqa: E402


def _which_with(paths):
    table = dict(paths)

    def which(tool):
        return table.get(tool)

    return which


def _fake_linux_tools(cxx_path="/usr/bin/clang++", lld_path="/usr/bin/ld.lld"):
    table = {}
    if cxx_path:
        table["clang++"] = cxx_path
    if lld_path:
        table["ld.lld"] = lld_path
    return _which_with(table)


class TestTranslatorStampInvariant(unittest.TestCase):
    def _base_flags(self):
        return [
            "clang++", "-std=c++20", "-O2",
            "-I" + os.path.join(ROOT, "gpu", "vk"),
            "-ffile-prefix-map=" + os.path.abspath(ROOT) + "=src",
            "-DNDEBUG", "-DVK_NO_PROTOTYPES",
        ]

    def test_stamp_and_emitted_flag_identical_across_lto_and_arch(self):
        base = self._base_flags()
        stamps = set()
        emitted = set()
        for use_lto in (False, True):
            for vk_arch in ("x86-64-v2", "x86-64", ""):
                # Same order as main(): translator_stamp() is computed from the base flags only,
                # then LTO/arch flags are appended through post_stamp_flags().
                pre_stamp = build_vk.stamp_flags(base, ROOT)
                stamp, files, total = build_vk.translator_stamp(ROOT, pre_stamp)
                self.assertGreater(files, 0)
                self.assertGreater(total, 0)
                flags = base + build_vk.post_stamp_flags(
                    stamp, ROOT, vk_arch=vk_arch, use_lto=use_lto)
                stamps.add(stamp)
                emitted.add(next(f for f in flags if f.startswith("-DAFTERGLOW_SHADER_STAMP=")))
                if use_lto:
                    self.assertIn("-flto=thin", flags)
                else:
                    self.assertNotIn("-flto=thin", flags)
                if vk_arch:
                    self.assertIn("-march=" + vk_arch, flags)
                else:
                    self.assertFalse(any(f.startswith("-march=") for f in flags))
        self.assertEqual(len(stamps), 1, "translator stamp changed with LTO/arch settings")
        self.assertEqual(len(emitted), 1, "AFTERGLOW_SHADER_STAMP changed with LTO/arch settings")
        flag = next(iter(emitted))
        self.assertRegex(flag, r"^-DAFTERGLOW_SHADER_STAMP=0x[0-9a-f]{16}ull$")

    def test_post_stamp_flags_are_not_filtered_from_stamp_flags(self):
        # The stamp key would change if these flags were appended before translator_stamp(), so
        # main() must keep them in post_stamp_flags() (the stamp is normally filtered by stamp_flags()).
        base = self._base_flags()
        with_lto = base + build_vk.post_stamp_flags(0x1234, ROOT, vk_arch="x86-64-v2", use_lto=True)
        without_lto = base + build_vk.post_stamp_flags(0x1234, ROOT, vk_arch="x86-64", use_lto=False)
        seen_lto = build_vk.stamp_flags(with_lto, ROOT)
        seen_nolto = build_vk.stamp_flags(without_lto, ROOT)
        self.assertIn("-flto=thin", seen_lto)
        self.assertIn("-march=x86-64-v2", seen_lto)
        self.assertNotIn("-flto=thin", seen_nolto)
        self.assertIn("-march=x86-64", seen_nolto)


class TestVkArch(unittest.TestCase):
    def test_default_x86_64_v2_on_windows_and_linux_x86_64(self):
        for machine in ("AMD64", "amd64", "x86_64", "x86-64"):
            self.assertEqual(build_vk.resolve_vk_arch(env={}, mac=False, machine=machine), "x86-64-v2")

    def test_explicit_override_and_opt_out(self):
        self.assertEqual(build_vk.resolve_vk_arch(env={"AFTERGLOW_VK_ARCH": "x86-64"},
                                                  mac=False, machine="x86_64"), "x86-64")
        self.assertEqual(build_vk.resolve_vk_arch(env={"AFTERGLOW_VK_ARCH": "x86-64-v2"},
                                                  mac=False, machine="x86_64"), "x86-64-v2")
        for raw in ("", "none", "NONE", "off"):
            self.assertEqual(build_vk.resolve_vk_arch(env={"AFTERGLOW_VK_ARCH": raw},
                                                      mac=False, machine="x86_64"), "")

    def test_never_march_on_macos_or_non_x86_64_default(self):
        self.assertEqual(build_vk.resolve_vk_arch(env={}, mac=True, machine="arm64"), "")
        self.assertEqual(build_vk.resolve_vk_arch(env={}, mac=True, machine="x86_64"), "")
        self.assertEqual(build_vk.resolve_vk_arch(env={"AFTERGLOW_VK_ARCH": "x86-64-v2"},
                                                  mac=True, machine="arm64"), "")
        self.assertEqual(build_vk.resolve_vk_arch(env={}, mac=False, machine="arm64"), "")
        self.assertEqual(build_vk.resolve_vk_arch(env={}, mac=False, machine="aarch64"), "")


class TestVkLtoGating(unittest.TestCase):
    def test_default_on_for_shared_builds(self):
        self.assertTrue(build_vk.resolve_vk_lto(False, "msvc", env={}))
        self.assertTrue(build_vk.resolve_vk_lto(False, "mingw", env={}))
        self.assertTrue(build_vk.resolve_vk_lto(False, "macos", env={}))
        self.assertTrue(build_vk.resolve_vk_lto(False, "linux", env={}, compiler="clang++",
                                                which=_fake_linux_tools()))

    def test_static_always_disables_lto(self):
        for kind in ("msvc", "mingw", "linux", "macos"):
            self.assertFalse(build_vk.resolve_vk_lto(True, kind, env={}, compiler="clang++",
                                                     which=_fake_linux_tools()))
            self.assertFalse(build_vk.resolve_vk_lto(True, kind, env={"AFTERGLOW_VK_LTO": "1"},
                                                     compiler="clang++", which=_fake_linux_tools()))

    def test_env_zero_off_false_no_disable(self):
        for raw in ("0", "off", "OFF", "false", "False", "no", " no "):
            self.assertFalse(build_vk.resolve_vk_lto(False, "msvc", env={"AFTERGLOW_VK_LTO": raw}))
            self.assertFalse(build_vk.resolve_vk_lto(False, "linux", env={"AFTERGLOW_VK_LTO": raw},
                                                     compiler="clang++", which=_fake_linux_tools()))
        for raw in ("1", "on", "true", "yes"):
            self.assertTrue(build_vk.resolve_vk_lto(False, "msvc", env={"AFTERGLOW_VK_LTO": raw}))

    def test_linux_skips_lto_for_gcc_or_missing_lld(self):
        self.assertFalse(build_vk.resolve_vk_lto(False, "linux", env={}, compiler="g++",
                                                 which=_fake_linux_tools(cxx_path="/usr/bin/g++")))
        self.assertFalse(build_vk.resolve_vk_lto(False, "linux", env={}, compiler="g++",
                                                 which=_fake_linux_tools(cxx_path=None)))
        self.assertFalse(build_vk.resolve_vk_lto(False, "linux", env={}, compiler="clang++",
                                                 which=_fake_linux_tools(lld_path=None)))


class TestFlagsStamp(unittest.TestCase):
    def test_flags_stamp_changes_with_lto_and_arch(self):
        base = build_vk.flags_stamp_value(lto=False, vk_arch="x86-64-v2")
        lto = build_vk.flags_stamp_value(lto=True, vk_arch="x86-64-v2")
        arch = build_vk.flags_stamp_value(lto=False, vk_arch="x86-64")
        self.assertNotEqual(base, lto)
        self.assertNotEqual(base, arch)
        self.assertIn("lto=0", base)
        self.assertIn("lto=1", lto)
        self.assertIn("arch=x86-64-v2", base)
        self.assertIn("arch=x86-64\n", arch)
        self.assertIn("static=0", base)

    def test_static_flags_stamp_records_lto_off(self):
        val = build_vk.flags_stamp_value(static=True, lto=build_vk.resolve_vk_lto(True, "msvc", env={}))
        self.assertIn("lto=0", val)
        self.assertIn("static=1", val)


class TestToolchainCommands(unittest.TestCase):
    CACHE = os.path.join("work", "vk_build", "lto_cache")

    def test_lto_cache_dir_is_inside_build_tree(self):
        work = os.path.join("some", "work")
        cache = build_vk.lto_cache_dir(work)
        self.assertEqual(cache, os.path.join(work, "vk_build", "lto_cache"))
        self.assertTrue(os.path.commonpath([work, cache]) == work)

    def test_msvc_lto_compile_and_link_flags(self):
        self.assertTrue(build_vk.resolve_vk_lto(False, "msvc", env={}))
        compile_flags = build_vk.post_stamp_flags(0xabc, ROOT, vk_arch="x86-64-v2", use_lto=True)
        self.assertIn("-flto=thin", compile_flags)
        self.assertIn("-march=x86-64-v2", compile_flags)
        link_flags = build_vk.lto_link_flags("msvc", self.CACHE, jobs=6, use_lto=True)
        self.assertIn("/lldltocache:" + self.CACHE, link_flags)
        self.assertIn("/opt:lldltojobs=6", link_flags)
        self.assertFalse(any(f.startswith("-Wl,") for f in link_flags))
        self.assertEqual(build_vk.lto_link_flags("msvc", self.CACHE, jobs=6, use_lto=False), [])

    def test_mingw_lto_compile_and_link_flags(self):
        self.assertTrue(build_vk.resolve_vk_lto(False, "mingw", env={}))
        compile_flags = build_vk.post_stamp_flags(0xabc, ROOT, vk_arch="x86-64-v2", use_lto=True)
        self.assertIn("-flto=thin", compile_flags)
        link_flags = build_vk.lto_link_flags("mingw", self.CACHE, jobs=4, use_lto=True)
        self.assertIn("-Wl,--thinlto-cache-dir=" + self.CACHE, link_flags)
        self.assertIn("-Wl,--thinlto-jobs=4", link_flags)
        self.assertNotIn("-Wl,/opt:lldltojobs=4", link_flags)

    def test_linux_clang_lld_flags(self):
        self.assertTrue(build_vk.resolve_vk_lto(False, "linux", env={}, compiler="clang++",
                                                which=_fake_linux_tools()))
        compile_flags = build_vk.post_stamp_flags(0xabc, ROOT, vk_arch="x86-64-v2", use_lto=True)
        self.assertIn("-flto=thin", compile_flags)
        link_flags = build_vk.lto_link_flags("linux", self.CACHE, jobs=8, use_lto=True)
        self.assertIn("-Wl,--thinlto-cache-dir=" + self.CACHE, link_flags)
        self.assertIn("-Wl,--thinlto-jobs=8", link_flags)

    def test_linux_gcc_fallback_omits_all_lto_flags(self):
        use_lto = build_vk.resolve_vk_lto(False, "linux", env={}, compiler="g++",
                                          which=_fake_linux_tools(cxx_path="/usr/bin/g++"))
        self.assertFalse(use_lto)
        compile_flags = build_vk.post_stamp_flags(0xabc, ROOT, vk_arch="x86-64-v2", use_lto=use_lto)
        self.assertNotIn("-flto=thin", compile_flags)
        self.assertEqual(build_vk.lto_link_flags("linux", self.CACHE, jobs=8, use_lto=use_lto), [])

    def test_macos_lto_without_arch_or_thinlto_jobs(self):
        arch = build_vk.resolve_vk_arch(env={}, mac=True, machine="arm64")
        self.assertEqual(arch, "")
        compile_flags = build_vk.post_stamp_flags(0xabc, ROOT, vk_arch=arch,
                                                  use_lto=build_vk.resolve_vk_lto(False, "macos", env={}))
        self.assertIn("-flto=thin", compile_flags)
        self.assertFalse(any(f.startswith("-march=") for f in compile_flags))
        link_flags = build_vk.lto_link_flags("macos", self.CACHE, jobs=4, use_lto=True)
        self.assertEqual(link_flags, ["-Wl,-cache_path_lto," + self.CACHE])
        self.assertFalse(any("thinlto-jobs" in f for f in link_flags))

    def test_non_x86_64_no_march_but_lto_still_available(self):
        arch = build_vk.resolve_vk_arch(env={}, mac=False, machine="aarch64")
        self.assertEqual(arch, "")
        use_lto = build_vk.resolve_vk_lto(False, "linux", env={}, compiler="clang++",
                                          which=_fake_linux_tools())
        compile_flags = build_vk.post_stamp_flags(0xabc, ROOT, vk_arch=arch, use_lto=use_lto)
        self.assertFalse(any(f.startswith("-march=") for f in compile_flags))
        self.assertIn("-flto=thin", compile_flags)

    def test_jobs_are_capped_by_jobs_option(self):
        for jobs, expected in ((1, 1), (6, 6), (0, 1), (-3, 1)):
            flags = build_vk.lto_link_flags("msvc", self.CACHE, jobs=jobs, use_lto=True)
            self.assertIn("/opt:lldltojobs=%d" % expected, flags)
            flags = build_vk.lto_link_flags("linux", self.CACHE, jobs=jobs, use_lto=True)
            self.assertIn("-Wl,--thinlto-jobs=%d" % expected, flags)


if __name__ == "__main__":
    unittest.main()
