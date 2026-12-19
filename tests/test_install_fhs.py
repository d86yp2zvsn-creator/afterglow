"""Regression tests for packaging/fhs/install_fhs.sh.

A git checkout must ship tracked files only: a gitignored scripts/.env (local
paths) and a stale *.sha1/*.so never reach DESTDIR, while the built
liba64emit.so and the launcher binaries are installed on top. Shared release
exclusions from packaging/release_exclude.txt are dropped in git and tarball
trees alike, while runtime files such as scripts/win/lz4/ stay. The generated
/usr/bin wrappers must export the packaged runtime paths.
"""
import os
import shutil
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INSTALLER = os.path.join(REPO, "packaging", "fhs", "install_fhs.sh")

# tracked files the installer requires, plus one file per copied directory
TRACKED = {
    "scripts/afterglow.sh": "#!/usr/bin/env bash\nshare=@share@\nlib=@lib@\nexec python3 \"$share/scripts/lift.py\" \"$@\"\n",
    "scripts/build.py": "# stub\n",
    "lifter/lift.py": "# stub\n",
    "host/host.py": "# stub\n",
    "third_party/README.md": "stub\n",
    "branding/afterglow-sigil.svg": "<svg/>\n",
    "packaging/common/afterglow-launcher.desktop": "[Desktop Entry]\nName=Afterglow\n",
    "gpu/vk/vk_api.h": "/* stub */\n",
    "gpu/render/rx_nvn.h": "/* stub */\n",
    "gpu/render/nvn_api.h": "/* stub */\n",
    "gpu/render/rx_bc7_block.h": "/* stub */\n",
    "gpu/vk/compat/vma_direct/include/vk_mem_alloc.h": "/* stub */\n",
    "LICENSE": "GPL-3.0-or-later\n",
    "THIRD_PARTY_NOTICES.md": "Third-party notices\n",
    "packaging/release_exclude.txt": (
        "# fixture list\n"
        "scripts/win/prof_run.py\n"
        "scripts/win/routes/*\n"
        "scripts/extra_entries.py\n"
        "scripts/ci/*\n"
        "branding/generate_sigil.py\n"
        "third_party/a64-kit/tests/*\n"
        "third_party/a64-kit/tools/survey.py\n"
    ),
}
# tracked files the shared exclude list keeps out of staged packages
EXCLUDED = {
    "scripts/win/prof_run.py": "# dev tool\n",
    "scripts/win/routes/probe.route": "route\n",
    "scripts/extra_entries.py": "# dev tool\n",
    "scripts/ci/pipeline.py": "# ci tool\n",
    "branding/generate_sigil.py": "# generator\n",
    "third_party/a64-kit/tests/insn_test.py": "# test\n",
    "third_party/a64-kit/tools/survey.py": "# survey\n",
}
# runtime files near excluded ones that must still ship
KEPT_BESIDE_EXCLUDED = {
    "scripts/win/lz4/block.py": "# lz4 runtime\n",
    "scripts/win/svg_icon.cpp": "// icon helper\n",
    "third_party/a64-kit/lift/lift.py": "# kit runtime\n",
}
# local-only files a dev checkout carries; none of them may be staged
DECOYS = {
    "scripts/.env": "GAME_DIR=/home/someone/dump\n",
    "third_party/a64-kit/lift/liba64emit.so.sha1": "0000000000000000\n",
    "lifter/lift.pyc": "\x00",
}
# bytecode is dropped from both copy modes, so a tarball keeps it out too
BYTECODE = "lifter/lift.pyc"
# built artifacts, installed on top of the copied tree
BUILT = {
    "work/afterglow_vk.so": b"vk-so-bytes",
    "third_party/a64-kit/lift/liba64emit.so": b"a64emit-bytes",
    "tools/launcher/target/release/afterglow-launcher": b"launcher-bytes",
    "tools/launcher/target/release/ag_launcher": b"ag-launcher-bytes",
}
GITIGNORE = "scripts/.env\n*.sha1\n*.pyc\n*.so\nwork/\n"


def _write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    os.chmod(path, 0o644)


def _make_tree(root):
    for rel, text in TRACKED.items():
        _write(os.path.join(root, rel), text)
    for rel, text in {**EXCLUDED, **KEPT_BESIDE_EXCLUDED}.items():
        _write(os.path.join(root, rel), text)
    for rel, data in BUILT.items():
        _write(os.path.join(root, rel), data)
        os.chmod(os.path.join(root, rel), 0o755)
    _write(os.path.join(root, ".gitignore"), GITIGNORE)
    for rel, text in DECOYS.items():
        _write(os.path.join(root, rel), text)


def _read(path):
    with open(path, "rb") as f:
        return f.read()


class _Case(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = self._tmp.name
        self.repo = os.path.join(self.tmp, "repo")
        self.stage = os.path.join(self.tmp, "stage")

    def tearDown(self):
        self._tmp.cleanup()

    def env(self):
        return {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "HOME": self.tmp,
                "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_SYSTEM": os.devnull,
                "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
                "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid"}

    def git(self, *args):
        subprocess.run(("git",) + args, cwd=self.repo, env=self.env(), check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def gitify(self):
        self.git("init", "-q")
        self.git("add", "-A")
        self.git("commit", "-qm", "fixture")

    def install(self, *args):
        cmd = ["bash", INSTALLER, "--destdir", self.stage, "--repo", self.repo] + list(args)
        done = subprocess.run(cmd, env=self.env(), capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done

    def assert_exports(self, path, libdir="/usr/lib"):
        share, libexec = "/usr/share/afterglow", libdir + "/afterglow"
        expected = [
            'export VULKAN_HEADERS_DIR="${VULKAN_HEADERS_DIR:-/usr}"',
            'export SPIRV_HEADERS_DIR="${SPIRV_HEADERS_DIR:-/usr}"',
            'export VMA_DIR="${VMA_DIR:-%s/gpu/vk/compat/vma_direct}"' % share,
            'export VULKAN_LOADER_DIR="${VULKAN_LOADER_DIR:-%s/vk-loader-empty}"' % share,
            'export AFTERGLOW_PACKAGED_REPO="${AFTERGLOW_PACKAGED_REPO:-%s}"' % share,
            'export AFTERGLOW_PACKAGED_VK="${AFTERGLOW_PACKAGED_VK:-%s/afterglow_vk.so}"' % libexec,
            'export AFTERGLOW_A64EMIT="${AFTERGLOW_A64EMIT:-%s/third_party/a64-kit/lift/liba64emit.so}"' % share,
            "export PYTHONDONTWRITEBYTECODE=1",
        ]
        text = _read(path).decode()
        for line in expected:
            self.assertIn(line + "\n", text)
        return text


@unittest.skipUnless(shutil.which("git"), "git is not on PATH")
class TestGitCheckout(_Case):
    def test_tracked_files_only_and_built_artifacts_on_top(self):
        _make_tree(self.repo)
        self.gitify()
        self.install()

        staged = os.path.join(self.stage, "usr/share/afterglow")
        for rel in TRACKED:
            # LICENSE and notices go to the licensedir, the desktop entry to applications/; .md docs are dropped
            if rel.startswith(("packaging/", "LICENSE")) or rel.endswith(".md"):
                continue
            self.assertTrue(os.path.isfile(os.path.join(staged, rel)), rel)
        licensedir = os.path.join(self.stage, "usr/share/licenses/afterglow")
        self.assertTrue(os.path.isfile(os.path.join(licensedir, "LICENSE")))
        self.assertTrue(os.path.isfile(os.path.join(licensedir, "THIRD_PARTY_NOTICES.md")))
        self.assertFalse(os.path.lexists(os.path.join(staged, "third_party/README.md")))
        self.assertEqual([f for d, _, fs in os.walk(staged) for f in fs if f.endswith(".md")], [])
        self.assertTrue(os.path.isfile(os.path.join(self.stage, "usr/share/applications/afterglow-launcher.desktop")))
        self.assertTrue(os.path.isfile(os.path.join(self.stage, "usr/share/icons/hicolor/scalable/apps/afterglow-launcher.svg")))
        for rel in DECOYS:
            self.assertFalse(os.path.lexists(os.path.join(staged, rel)), rel)
        for rel in EXCLUDED:
            self.assertFalse(os.path.lexists(os.path.join(staged, rel)), rel)
        for rel in KEPT_BESIDE_EXCLUDED:
            self.assertTrue(os.path.isfile(os.path.join(staged, rel)), rel)
        self.assertFalse(os.path.exists(os.path.join(staged, "scripts/ci")))
        self.assertFalse(os.path.exists(os.path.join(staged, "scripts/win/routes")))
        # the built emitter replaces whatever the tree carried, and no stale checksum ships
        self.assertEqual(_read(os.path.join(staged, "third_party/a64-kit/lift/liba64emit.so")),
                         BUILT["third_party/a64-kit/lift/liba64emit.so"])
        self.assertEqual(_read(os.path.join(self.stage, "usr/lib/afterglow/afterglow_vk.so")),
                         BUILT["work/afterglow_vk.so"])

    def test_wrapper_exports_and_placeholder_substitution(self):
        _make_tree(self.repo)
        self.gitify()
        self.install()
        text = self.assert_exports(os.path.join(self.stage, "usr/bin/afterglow"))
        self.assertIn("share=/usr/share/afterglow\n", text)
        self.assertIn("lib=/usr/lib/afterglow\n", text)
        self.assertNotIn("@share@", text)
        self.assertNotIn("@lib@", text)
        for name, target in (("afterglow-launcher", "afterglow-launcher"), ("ag_launcher", "ag_launcher")):
            launcher = _read(os.path.join(self.stage, "usr/bin", name)).decode()
            self.assertIn('exec /usr/lib/afterglow/%s "$@"' % target, launcher)
            self.assertIn("set -eu\n", launcher)
            self.assertEqual(_read(os.path.join(self.stage, "usr/lib/afterglow", target)),
                             BUILT["tools/launcher/target/release/" + target])

    def test_libdir_usr_lib64_moves_binaries_and_exports(self):
        _make_tree(self.repo)
        self.gitify()
        self.install("--libdir", "/usr/lib64")
        self.assertTrue(os.path.isfile(os.path.join(self.stage, "usr/lib64/afterglow/afterglow_vk.so")))
        self.assertFalse(os.path.exists(os.path.join(self.stage, "usr/lib/afterglow")))
        launcher = self.assert_exports(os.path.join(self.stage, "usr/bin/afterglow-launcher"),
                                       libdir="/usr/lib64")
        self.assertIn('exec /usr/lib64/afterglow/afterglow-launcher "$@"', launcher)


class TestReleaseTarball(_Case):
    def test_non_git_tree_keeps_runtime_and_drops_exclusions(self):
        _make_tree(self.repo)
        self.install()
        staged = os.path.join(self.stage, "usr/share/afterglow")
        for rel in DECOYS:
            if rel == BYTECODE:
                continue
            self.assertTrue(os.path.isfile(os.path.join(staged, rel)), rel)
        self.assertFalse(os.path.lexists(os.path.join(staged, BYTECODE)))
        self.assertFalse(os.path.lexists(os.path.join(staged, "third_party/README.md")))
        for rel in EXCLUDED:
            self.assertFalse(os.path.lexists(os.path.join(staged, rel)), rel)
        for rel in KEPT_BESIDE_EXCLUDED:
            self.assertTrue(os.path.isfile(os.path.join(staged, rel)), rel)
        self.assertFalse(os.path.exists(os.path.join(staged, "scripts/win/routes")))
        self.assertTrue(os.path.isfile(os.path.join(self.stage, "usr/share/licenses/afterglow/THIRD_PARTY_NOTICES.md")))
        self.assert_exports(os.path.join(self.stage, "usr/bin/afterglow"))

    def test_missing_required_file_fails_loudly(self):
        for rel in ("gpu/vk/vk_api.h", "THIRD_PARTY_NOTICES.md"):
            with self.subTest(rel=rel):
                shutil.rmtree(self.repo, ignore_errors=True)
                shutil.rmtree(self.stage, ignore_errors=True)
                _make_tree(self.repo)
                os.unlink(os.path.join(self.repo, rel))
                done = subprocess.run(["bash", INSTALLER, "--destdir", self.stage, "--repo", self.repo],
                                      env=self.env(), capture_output=True, text=True)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn("missing required file", done.stderr)
                self.assertFalse(os.path.exists(os.path.join(self.stage, "usr/bin/afterglow")))


if __name__ == "__main__":
    unittest.main()
