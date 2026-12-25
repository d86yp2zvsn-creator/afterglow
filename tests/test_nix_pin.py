"""Tests for packaging/nix/release-pin.json and scripts/ci/update_nix_pin.py (no network)."""
import json
import pathlib
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts" / "ci"))
import update_nix_pin as pin_mod

SERVER = "https://git.example.test"
REPO = "owner/afterglow"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
SHA = "1c6faf2155c4e77cff930bf7e2cd923ecca19dc7a049a560a62c2a6848c11544"
OTHER_SHA = "0" * 64
PUBLISHED = "2026-12-20T22:22:22Z"
PRERELEASE_TAG = "v0.0.0-8c1dc34"
STABLE_TAG = "v1.2.3"


def release(tag):
    name = pin_mod.appimage_name(tag[1:])
    assets = [name, name + ".sha256", "afterglow-manifest.json"]
    return {
        "tag_name": tag,
        "id": 7,
        "created_at": "2026-12-20T21:53:20Z",
        "prerelease": "-" in tag[1:],
        "assets": [{"name": a, "browser_download_url": pin_mod.download_url(SERVER, REPO, tag, a)} for a in assets],
    }


def manifest(tag, channel="prerelease", sha=SHA, version=None, name=None):
    v = version if version is not None else tag[1:]
    return {
        "version": v,
        "channel": channel,
        "commit": COMMIT,
        "published": PUBLISHED,
        "assets": {"linux-x86_64-appimage": {"name": name or pin_mod.appimage_name(tag[1:]), "sha256": sha}},
    }


def sha_asset(tag, sha=SHA):
    return f"{sha}  {pin_mod.appimage_name(tag[1:])}\n"


def entry(tag=PRERELEASE_TAG, slot="prerelease", **kw):
    channel = "stable" if slot == "stable" else "prerelease"
    return pin_mod.entry_from(SERVER, REPO, release(tag), manifest(tag, channel=channel, **kw),
                              sha_asset(tag, kw.get("sha", SHA)), slot)


class PinFileTest(unittest.TestCase):
    def setUp(self):
        self.path = ROOT / "packaging" / "nix" / "release-pin.json"
        self.text = self.path.read_text()
        self.pin = json.loads(self.text)

    def test_committed_pin_is_valid(self):
        pin_mod.validate_pin(self.pin)
        self.assertEqual(self.pin["prerelease"]["channel"], "prerelease")

    def test_committed_pin_is_canonical(self):
        # hand edits must go through update_nix_pin.py: same bytes, same key order
        self.assertEqual(self.text, pin_mod.render(self.pin))

    def test_committed_pin_has_a_usable_prerelease_entry(self):
        entry = self.pin["prerelease"]
        self.assertRegex(entry["appimage"]["sha256"], r"^[0-9a-f]{64}$")
        self.assertEqual(entry["tag"], "v" + entry["version"])
        self.assertIn(f"/releases/download/{entry['tag']}/", entry["appimage"]["url"])
        self.assertEqual(entry["appimage"]["url"].rsplit("/", 1)[-1],
                         pin_mod.appimage_name(entry["version"]))

    def test_stable_slot_is_null_or_valid(self):
        stable = self.pin.get("stable")
        if stable is not None:
            pin_mod.validate_entry(stable, "stable")


class EntryTest(unittest.TestCase):
    def test_prerelease_entry(self):
        e = entry()
        self.assertEqual(e["version"], "0.0.0-8c1dc34")
        self.assertEqual(e["tag"], PRERELEASE_TAG)
        self.assertEqual(e["channel"], "prerelease")
        self.assertEqual(e["commit"], COMMIT)
        self.assertEqual(e["published"], PUBLISHED)
        self.assertEqual(e["appimage"]["sha256"], SHA)
        self.assertEqual(e["appimage"]["url"],
                         pin_mod.download_url(SERVER, REPO, PRERELEASE_TAG,
                                              pin_mod.appimage_name("0.0.0-8c1dc34")))

    def test_stable_entry(self):
        e = entry(tag=STABLE_TAG, slot="stable")
        self.assertEqual(e["version"], "1.2.3")
        self.assertEqual(e["channel"], "stable")

    def test_hash_mismatch_between_manifest_and_asset_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "sha256 mismatch"):
            pin_mod.entry_from(SERVER, REPO, release(PRERELEASE_TAG), manifest(PRERELEASE_TAG),
                               sha_asset(PRERELEASE_TAG, OTHER_SHA), "prerelease")

    def test_uppercase_hash_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "64 lowercase hex"):
            entry(sha=SHA.upper())

    def test_short_hash_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "64 lowercase hex"):
            entry(sha=SHA[:63])

    def test_manifest_version_mismatch_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "does not match tag"):
            pin_mod.entry_from(SERVER, REPO, release(PRERELEASE_TAG),
                               manifest(PRERELEASE_TAG, version="0.0.0-deadbee"),
                               sha_asset(PRERELEASE_TAG), "prerelease")

    def test_manifest_channel_mismatch_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "does not match slot"):
            pin_mod.entry_from(SERVER, REPO, release(PRERELEASE_TAG),
                               manifest(PRERELEASE_TAG, channel="stable"),
                               sha_asset(PRERELEASE_TAG), "prerelease")

    def test_tag_in_the_wrong_slot_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "does not belong to the stable slot"):
            pin_mod.entry_from(SERVER, REPO, release(PRERELEASE_TAG),
                               manifest(PRERELEASE_TAG), sha_asset(PRERELEASE_TAG), "stable")

    def test_malformed_tag_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "tag is not vX.Y.Z"):
            pin_mod.entry_from(SERVER, REPO, release("release-8c1dc34"), manifest(PRERELEASE_TAG),
                               sha_asset(PRERELEASE_TAG), "prerelease")

    def test_download_url_mismatch_is_rejected(self):
        rel = release(PRERELEASE_TAG)
        rel["assets"][0]["browser_download_url"] = "https://elsewhere.test/afterglow.AppImage"
        with self.assertRaisesRegex(ValueError, "download URL is"):
            pin_mod.entry_from(SERVER, REPO, rel, manifest(PRERELEASE_TAG),
                               sha_asset(PRERELEASE_TAG), "prerelease")

    def test_missing_asset_is_rejected(self):
        rel = release(PRERELEASE_TAG)
        rel["assets"] = []
        with self.assertRaisesRegex(ValueError, "has no asset"):
            pin_mod.entry_from(SERVER, REPO, rel, manifest(PRERELEASE_TAG),
                               sha_asset(PRERELEASE_TAG), "prerelease")

    def test_bad_published_is_rejected(self):
        m = manifest(PRERELEASE_TAG)
        m["published"] = "2026-12-20 22:22:22"
        with self.assertRaisesRegex(ValueError, "ISO-8601"):
            pin_mod.entry_from(SERVER, REPO, release(PRERELEASE_TAG), m,
                               sha_asset(PRERELEASE_TAG), "prerelease")

    def test_bad_commit_is_rejected(self):
        m = manifest(PRERELEASE_TAG)
        m["commit"] = "8c1dc34"
        with self.assertRaisesRegex(ValueError, "40 lowercase hex"):
            pin_mod.entry_from(SERVER, REPO, release(PRERELEASE_TAG), m,
                               sha_asset(PRERELEASE_TAG), "prerelease")


class PinUpdateTest(unittest.TestCase):
    def test_slot_update_preserves_the_other_slot(self):
        pre = entry()
        pin = pin_mod.update_slot({"prerelease": None, "stable": None}, "prerelease", pre)
        stable = entry(tag=STABLE_TAG, slot="stable")
        pin = pin_mod.update_slot(pin, "stable", stable)
        self.assertEqual(pin["prerelease"], pre)
        self.assertEqual(pin["stable"], stable)
        pin_mod.validate_pin(pin)

    def test_render_round_trip_is_byte_identical(self):
        pin = pin_mod.update_slot({"prerelease": None, "stable": None}, "prerelease", entry())
        self.assertEqual(pin_mod.render(json.loads(pin_mod.render(pin))), pin_mod.render(pin))

    def test_render_rejects_an_unset_prerelease(self):
        with self.assertRaisesRegex(ValueError, "prerelease must be set"):
            pin_mod.render({"prerelease": None, "stable": None})

    def test_stable_entry_with_prerelease_channel_is_rejected(self):
        stable = dict(entry(tag=STABLE_TAG, slot="stable"))
        stable["channel"] = "prerelease"
        with self.assertRaisesRegex(ValueError, "stable.channel"):
            pin_mod.validate_entry(stable, "stable")

    def test_url_without_the_tag_path_is_rejected(self):
        e = entry()
        e["appimage"]["url"] = e["appimage"]["url"].replace("/download/v0.0.0-8c1dc34/", "/download/")
        with self.assertRaisesRegex(ValueError, "releases/download"):
            pin_mod.validate_entry(e, "prerelease")

    def test_url_with_the_wrong_filename_is_rejected(self):
        e = entry()
        e["appimage"]["url"] = e["appimage"]["url"].replace(".AppImage", ".zip")
        with self.assertRaisesRegex(ValueError, "must end with"):
            pin_mod.validate_entry(e, "prerelease")

    def test_missing_top_level_key_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "prerelease and stable"):
            pin_mod.validate_pin({"prerelease": entry()})


class NewestReleaseTest(unittest.TestCase):
    def test_draft_and_wrong_channel_releases_are_ignored(self):
        orig = pin_mod.http_json
        pin_mod.http_json = lambda url, timeout=60: [
            {"tag_name": "v0.0.0-1111111", "draft": False, "prerelease": True, "id": 1, "created_at": "2026-12-20T20:00:00Z"},
            {"tag_name": "v0.0.0-2222222", "draft": True, "prerelease": True, "id": 2, "created_at": "2026-12-21T20:00:00Z"},
            {"tag_name": "v1.2.3", "draft": False, "prerelease": False, "id": 3, "created_at": "2026-12-21T21:00:00Z"},
        ]
        try:
            self.assertEqual(pin_mod.newest_release(SERVER, REPO, "prerelease")["tag_name"], "v0.0.0-1111111")
            self.assertEqual(pin_mod.newest_release(SERVER, REPO, "stable")["tag_name"], "v1.2.3")
        finally:
            pin_mod.http_json = orig


class ChannelTagTest(unittest.TestCase):
    def test_tag_shapes(self):
        self.assertTrue(pin_mod.tag_matches_channel("v0.0.0-8c1dc34", "prerelease"))
        self.assertFalse(pin_mod.tag_matches_channel("v0.0.0-8c1dc34", "stable"))
        self.assertTrue(pin_mod.tag_matches_channel("v1.2.3", "stable"))
        self.assertFalse(pin_mod.tag_matches_channel("v1.2.3", "prerelease"))
        for bad in ("1.2.3", "v1.2", "v1.2.3-abc", "v1.2.3-abc12345", "release-abc1234"):
            with self.subTest(tag=bad):
                self.assertFalse(pin_mod.tag_matches_channel(bad, "stable"))
                self.assertFalse(pin_mod.tag_matches_channel(bad, "prerelease"))


class ShouldReplaceTest(unittest.TestCase):
    def _pin(self, tag, commit, published, stable=None):
        return {"prerelease": {"tag": tag, "commit": commit, "published": published}, "stable": stable}

    def test_skips_equal_and_older_allows_newer_and_fills_stable(self):
        old = self._pin("v0.0.0-aaaaaaa", "a" * 40, "2026-12-25T13:00:00Z")
        newer = self._pin("v0.0.0-bbbbbbb", "b" * 40, "2026-12-25T14:00:00Z")
        older = self._pin("v0.0.0-1111111", "1" * 40, "2026-12-25T12:00:00Z")
        older_late = self._pin("v0.0.0-1111111", "1" * 40, "2026-12-25T15:00:00Z")
        with_stable = self._pin("v0.0.0-aaaaaaa", "a" * 40, "2026-12-25T13:00:00Z",
                                stable={"tag": "v1.0.0", "commit": "c" * 40, "published": "2026-12-26T00:00:00Z"})
        cleared = {"prerelease": None, "stable": None}

        self.assertFalse(pin_mod.should_replace(old, old, lambda g, c: False)[0])
        self.assertTrue(pin_mod.should_replace(old, newer, lambda g, c: False)[0])
        self.assertFalse(pin_mod.should_replace(old, older, lambda g, c: False)[0])
        self.assertFalse(pin_mod.should_replace(old, older_late, lambda g, c: g == "1" * 40 and c == "a" * 40)[0])
        self.assertTrue(pin_mod.should_replace(old, with_stable, lambda g, c: False)[0])
        self.assertFalse(pin_mod.should_replace(old, cleared, lambda g, c: False)[0])


if __name__ == "__main__":
    unittest.main()
