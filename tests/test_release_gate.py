"""Tests for scripts/ci/release_gate.py (release decision, base version, CLI against a real git repo)."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts" / "ci"))
import release_gate

SHA = "0123456789abcdef0123456789abcdef01234567"
BEFORE = "fedcba9876543210fedcba9876543210fedcba98"
CARGO = '0.3.6'


class GateDecisionTest(unittest.TestCase):
    def decide(self, changed, **kw):
        args = dict(event_name="push", ref="refs/heads/main", sha=SHA, before=BEFORE,
                    changed=changed, tags=[], cargo_version=CARGO)
        args.update(kw)
        return release_gate.decide(**args)

    def test_docs_only_push_skips_with_prerelease_version(self):
        # every *.md is release-neutral now, root README.md and THIRD_PARTY_NOTICES.md included
        changed = [
            "README.md", "THIRD_PARTY_NOTICES.md", "AGENTS.md", "docs/cgsb-format.md",
            "scripts/README.md", "third_party/a64-kit/PROVENANCE.md", "packaging/README.md",
            "tests/test_x.py", "tests/win/fixture.c", "tests/data.bin",
            ".forgejo/workflows/ci.yml",
            "packaging/arch/PKGBUILD", "packaging/fedora/afterglow.spec", "packaging/deb/control",
            "packaging/fhs/install_fhs.sh", "packaging/common/afterglow.desktop",
        ]
        for p in changed:
            with self.subTest(path=p):
                self.assertTrue(release_gate.is_release_neutral(p))
        d = self.decide(changed)
        self.assertFalse(d["release"])
        self.assertEqual(d["version"], "0.3.6-0123456")
        self.assertEqual(d["tag"], "v0.3.6-0123456")
        self.assertEqual(d["channel"], "prerelease")

    def test_source_file_releases(self):
        for path in ("scripts/ci/forgejo_release.py", "tools/launcher/src/updater.rs",
                     "packaging/appimage/make_appimage.sh", ".forgejo/workflows/release.yml",
                     "flake.nix", "branding/afterglow-sigil.svg", "third_party/a64-kit/x.c"):
            with self.subTest(path=path):
                self.assertTrue(self.decide([path])["release"])

    def test_mixed_change_releases(self):
        self.assertTrue(self.decide(["docs/guide.md", "scripts/build.py"])["release"])

    def test_empty_change_set_releases(self):
        self.assertTrue(self.decide([])["release"])

    def test_missing_or_zero_before_releases(self):
        for before in ("", "0" * 40, None):
            with self.subTest(before=before):
                d = self.decide(["docs/guide.md"], before=before)
                self.assertTrue(d["release"])
        d = self.decide(None, before="")
        self.assertTrue(d["release"])

    def test_failed_diff_releases(self):
        self.assertTrue(self.decide(None)["release"])

    def test_workflow_dispatch_always_releases(self):
        d = self.decide(["docs/guide.md"], event_name="workflow_dispatch", before="")
        self.assertTrue(d["release"])
        self.assertEqual(d["version"], "0.3.6-0123456")
        self.assertEqual(d["tag"], "v0.3.6-0123456")
        self.assertEqual(d["channel"], "prerelease")

    def test_v_tag_push_is_a_stable_release(self):
        d = self.decide(None, ref="refs/tags/v0.3.7", sha=SHA, before="")
        self.assertTrue(d["release"])
        self.assertEqual(d["version"], "0.3.7")
        self.assertEqual(d["tag"], "v0.3.7")
        self.assertEqual(d["channel"], "stable")

    def test_prerelease_tag_push_skips(self):
        d = self.decide(None, ref="refs/tags/v0.0.0-e19d51a", sha=SHA, before="")
        self.assertFalse(d["release"])
        self.assertEqual(d["version"], "0.0.0-e19d51a")
        self.assertEqual(d["tag"], "v0.0.0-e19d51a")
        self.assertEqual(d["channel"], "prerelease")

    def test_malformed_v_tag_raises(self):
        for bad in ("refs/tags/v0.4", "refs/tags/v1.0.0-rc1", "refs/tags/vfoo"):
            with self.subTest(ref=bad):
                with self.assertRaises(ValueError):
                    self.decide(None, ref=bad, sha=SHA, before="")

    def test_neutral_paths_are_exact(self):
        # ".forgejo/workflows/ci.yml" is the only neutral workflow; sibling package dirs are not neutral
        self.assertTrue(release_gate.is_release_neutral(".forgejo/workflows/ci.yml"))
        self.assertFalse(release_gate.is_release_neutral(".forgejo/workflows/ci.yml.bak"))
        self.assertFalse(release_gate.is_release_neutral("packaging/appimage/make_appimage.sh"))
        self.assertFalse(release_gate.is_release_neutral("packaging/appimage/README.txt"))
        self.assertTrue(release_gate.is_release_neutral("packaging/appimage/README.md"))
        self.assertTrue(release_gate.is_release_neutral("foo.md"))
        self.assertFalse(release_gate.is_release_neutral("README.markdown"))
        self.assertFalse(release_gate.is_release_neutral("docs.md/thing"))
        self.assertFalse(release_gate.is_release_neutral("scripts/docs/x.py"))
        # the Nix release pin is release-neutral, so a pin bump never publishes a new prerelease
        self.assertTrue(release_gate.is_release_neutral("packaging/nix/release-pin.json"))
        self.assertFalse(release_gate.is_release_neutral("packaging/nix"))
        self.assertFalse(release_gate.is_release_neutral("flake.nix"))


class BaseVersionTest(unittest.TestCase):
    def test_no_stable_tag_uses_cargo_version(self):
        self.assertEqual(release_gate.compute_base([], "0.3.6"), "0.3.6")
        self.assertEqual(release_gate.compute_base(["prerelease"], "0.3.6"), "0.3.6")

    def test_latest_stable_patch_is_bumped(self):
        self.assertEqual(release_gate.compute_base(["v0.3.6"], "0.3.6"), "0.3.7")
        self.assertEqual(release_gate.compute_base(["v0.3.6", "v0.3.5"], "0.3.6"), "0.3.7")

    def test_higher_cargo_version_wins(self):
        self.assertEqual(release_gate.compute_base(["v0.3.6"], "0.4.0"), "0.4.0")

    def test_prerelease_tags_are_ignored_as_stable(self):
        self.assertEqual(release_gate.compute_base(["v0.3.6", "v0.3.7-abc"], "0.3.6"), "0.3.7")
        self.assertEqual(release_gate.compute_base(["v0.3.7-abc", "v9.0.0-rc1"], "0.3.6"), "0.3.6")

    def test_numeric_not_lexicographic_ordering(self):
        self.assertEqual(release_gate.compute_base(["v0.3.9", "v0.3.10"], "0.3.6"), "0.3.11")
        self.assertEqual(release_gate.compute_base(["v0.3.9"], "0.3.10"), "0.3.10")

    def test_parse_cargo_version(self):
        text = '[package]\nname = "x"\nversion = "0.4.0"\n\n[dependencies]\nversion = "9.9.9"\n'
        self.assertEqual(release_gate.parse_cargo_version(text), "0.4.0")
        with self.assertRaises(ValueError):
            release_gate.parse_cargo_version('[package]\nname = "x"\n')
        with self.assertRaises(ValueError):
            release_gate.parse_cargo_version('version = "0.4"\n')

    def test_higher_cargo_version_minor_bump_beats_stable_patch(self):
        self.assertEqual(release_gate.compute_base(["v0.3.6", "v0.3.7-abcd"], "0.5.0"), "0.5.0")


def _git(repo, *args, env):
    r = subprocess.run(["git", "-C", repo, *args], capture_output=True, text=True, env=env)
    if r.returncode:
        raise AssertionError(f"git {args} failed: {r.stderr}")
    return r.stdout.strip()


@unittest.skipUnless(shutil.which("git"), "git is not on PATH")
class GateCliGitTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="afterglow-gate-test-")
        self.tmp = self._tmp.name
        self.repo = os.path.join(self.tmp, "repo")
        os.makedirs(os.path.join(self.repo, "tools", "launcher"))
        os.makedirs(os.path.join(self.repo, "scripts"))
        self.write("tools/launcher/Cargo.toml", '[package]\nname = "afterglow"\nversion = "0.3.6"\n')
        self.write("scripts/build.py", "v1\n")
        self.write("docs/guide.md", "v1\n")
        self.write("README.md", "v1\n")
        self.env = {
            "PATH": os.environ.get("PATH", "/usr/bin:/bin"), "HOME": self.tmp,
            "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_SYSTEM": os.devnull,
            "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
            "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid",
        }
        self.git("init", "-q")
        self.git("add", "-A")
        self.git("commit", "-qm", "init")
        self.c1 = self.git("rev-parse", "HEAD")

    def tearDown(self):
        self._tmp.cleanup()

    def git(self, *args):
        return _git(self.repo, *args, env=self.env)

    def write(self, rel, text):
        path = os.path.join(self.repo, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as fh:
            fh.write(text)

    def commit(self, msg):
        self.git("add", "-A")
        self.git("commit", "-qm", msg)
        return self.git("rev-parse", "HEAD")

    def run_gate(self, event, ref, sha, before):
        out_path = os.path.join(self.tmp, "github_output")
        if os.path.exists(out_path):
            os.unlink(out_path)
        env = dict(self.env, GITHUB_EVENT_NAME=event, GITHUB_REF=ref, GITHUB_SHA=sha,
                   EVENT_BEFORE=before, GITHUB_OUTPUT=out_path)
        r = subprocess.run([sys.executable, os.path.join(self.repo, "scripts", "ci", "release_gate.py"),
                            "--repo", self.repo], env=env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        outputs = {}
        with open(out_path) as fh:
            for line in fh:
                k, _, v = line.rstrip("\n").partition("=")
                outputs[k] = v
        return outputs, r.stdout

    def setup_ci_copy(self):
        # the gate script itself lives in the fixture repo too (a .py change would be a release)
        src = ROOT / "scripts" / "ci" / "release_gate.py"
        dst = pathlib.Path(self.repo) / "scripts" / "ci" / "release_gate.py"
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        self.c1 = self.commit("add gate script")

    def test_docs_only_commit_skips(self):
        self.setup_ci_copy()
        self.write("docs/guide.md", "v2\n")
        self.write("README.md", "v2\n")
        self.write("THIRD_PARTY_NOTICES.md", "v2\n")
        self.write("tests/test_x.py", "x\n")
        c2 = self.commit("docs only")
        out, _ = self.run_gate("push", "refs/heads/main", c2, self.c1)
        self.assertEqual(out["release"], "false")
        self.assertEqual(out["version"], f"0.3.6-{c2[:7]}")
        self.assertEqual(out["tag"], f"v0.3.6-{c2[:7]}")
        self.assertEqual(out["channel"], "prerelease")
        self.assertEqual(out["commit_time"], self.git("log", "-1", "--format=%ct", c2))

    def test_source_commit_releases_with_cargo_version(self):
        self.setup_ci_copy()
        self.write("scripts/build.py", "v2\n")
        c2 = self.commit("source")
        out, _ = self.run_gate("push", "refs/heads/main", c2, self.c1)
        self.assertEqual(out["release"], "true")
        self.assertEqual(out["version"], f"0.3.6-{c2[:7]}")

    def test_stable_tag_bumps_patch_and_ignores_prerelease_tags(self):
        self.setup_ci_copy()
        self.write("docs/guide.md", "v2\n")
        c2 = self.commit("docs again")
        self.git("tag", "v0.3.6", self.c1)
        self.git("tag", "v0.3.7-abc1234", c2)
        self.write("scripts/build.py", "v2\n")
        c3 = self.commit("source")
        out, _ = self.run_gate("push", "refs/heads/main", c3, c2)
        self.assertEqual(out["release"], "true")
        self.assertEqual(out["version"], f"0.3.7-{c3[:7]}")
        self.assertEqual(out["tag"], f"v0.3.7-{c3[:7]}")

    def test_rename_from_source_to_markdown_releases(self):
        self.setup_ci_copy()
        os.makedirs(os.path.join(self.repo, "docs"), exist_ok=True)
        self.git("mv", "scripts/build.py", "docs/build.md")
        c2 = self.commit("move build.py into docs")
        out, _ = self.run_gate("push", "refs/heads/main", c2, self.c1)
        self.assertEqual(out["release"], "true")

    def test_missing_before_releases_and_tag_push_is_stable(self):
        self.setup_ci_copy()
        out, _ = self.run_gate("push", "refs/heads/main", self.c1, "")
        self.assertEqual(out["release"], "true")
        out, _ = self.run_gate("push", "refs/tags/v0.3.6", self.c1, "")
        self.assertEqual(out["release"], "true")
        self.assertEqual(out["version"], "0.3.6")
        self.assertEqual(out["tag"], "v0.3.6")
        self.assertEqual(out["channel"], "stable")

WANTED_CHANNEL = "AFTERGLOW_BUILD_CHANNEL: ${{ needs.changes.outputs.channel }}"


def launcher_build_steps(text):
    """(name, body) of every step in release.yml that builds the launcher (steps start with six spaces and "- ")."""
    steps, name, body = [], None, []
    for line in text.splitlines():
        if line.startswith("      - "):
            if name is not None:
                steps.append((name, "\n".join(body)))
            name, body = line[len("      - "):].strip(), []
        elif name is not None:
            body.append(line)
    if name is not None:
        steps.append((name, "\n".join(body)))
    return [(n, b) for n, b in steps if "cargo build" in b and "launcher" in n.lower()]


class ReleaseWorkflowChannelTest(unittest.TestCase):
    """A pre-release build must start on the pre-release channel: the launcher build steps bake it in."""

    WORKFLOW = ROOT / ".forgejo" / "workflows" / "release.yml"

    def test_every_launcher_build_step_passes_the_release_channel(self):
        steps = launcher_build_steps(self.WORKFLOW.read_text(encoding="utf-8"))
        self.assertEqual(
            sorted(n for n, _ in steps),
            ["name: Build the Linux launcher", "name: Build the Windows launcher"],
            "release.yml no longer has the two launcher build steps this test checks",
        )
        for name, body in steps:
            with self.subTest(step=name):
                self.assertIn(WANTED_CHANNEL, [l.strip() for l in body.splitlines()])


if __name__ == "__main__":
    unittest.main()
