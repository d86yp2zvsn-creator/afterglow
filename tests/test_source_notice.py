"""Tests for the shared release SOURCE notice generator."""
import os
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts", "ci"))
import source_notice  # noqa: E402

SHA = "ccfe35d719652a98d6cfdcbc379dd1dadc235aa5"
URL = "https://git.duskbluds.com/extremelysry/afterglow"
HELPER = os.path.join(REPO, "scripts", "ci", "source_notice.py")


class TestSourceNotice(unittest.TestCase):
    def test_text_for_sha_url_and_release_tag(self):
        text = source_notice.source_text(SHA, URL, "v0.3.7")
        self.assertIn("corresponding source of this build (GPL-3.0-or-later)", text)
        self.assertIn("commit " + SHA, text)
        self.assertIn("release tag v0.3.7", text)
        self.assertIn(URL + "/archive/" + SHA + ".tar.gz", text)
        self.assertIn(URL + "/archive/" + SHA + ".zip", text)

    def test_text_without_tag_omits_release_tag(self):
        text = source_notice.source_text(SHA, URL)
        self.assertIn("commit " + SHA, text)
        self.assertNotIn("release tag", text)
        self.assertIn(URL + "/archive/" + SHA + ".tar.gz", text)
        self.assertIn(URL + "/archive/" + SHA + ".zip", text)

    def test_normalize_repo_url_accepts_scp_remote_and_drops_git(self):
        self.assertEqual(source_notice.normalize_repo_url("gitea@git.duskbluds.com:extremelysry/afterglow.git"), URL)
        self.assertEqual(source_notice.normalize_repo_url("ssh://git@git.duskbluds.com/extremelysry/afterglow.git/"), URL)
        self.assertEqual(source_notice.normalize_repo_url(URL + "/"), URL)

    def test_env_inputs_produce_identical_text(self):
        env = {
            "AFTERGLOW_GIT_COMMIT": SHA.upper(),
            "AFTERGLOW_SOURCE_URL": "git@git.duskbluds.com:extremelysry/afterglow.git",
            "AFTERGLOW_SOURCE_TAG": "v0.3.7",
        }
        text = source_notice.make_text(tempfile.gettempdir(), env=env)
        self.assertEqual(text, source_notice.source_text(SHA, URL, "v0.3.7"))

    def test_missing_sha_fails_without_writing_source(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "SOURCE")
            env = {k: v for k, v in os.environ.items()
                   if k not in ("AFTERGLOW_GIT_COMMIT", "AFTERGLOW_SOURCE_URL", "AFTERGLOW_SOURCE_TAG")}
            env["AFTERGLOW_SOURCE_URL"] = URL
            r = subprocess.run([sys.executable, HELPER, "--repo", d, "--out", out],
                               capture_output=True, text=True, env=env)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("commit sha", r.stderr)
            self.assertFalse(os.path.exists(out))

    def test_missing_url_fails_for_direct_render(self):
        with self.assertRaises(source_notice.SourceNoticeError):
            source_notice.source_text(SHA, "", "")
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "SOURCE")
            with self.assertRaises(source_notice.SourceNoticeError):
                source_notice.write_notice(out, d, env={"AFTERGLOW_GIT_COMMIT": SHA}, url="")
            self.assertFalse(os.path.exists(out))


if __name__ == "__main__":
    unittest.main()
