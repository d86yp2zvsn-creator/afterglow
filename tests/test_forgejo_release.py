"""Tests for scripts/ci/forgejo_release.py using only stdlib and a loopback HTTP mock."""
import base64
import hashlib
import http.server
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts" / "ci"))
import forgejo_release

COMMIT = "0123456789abcdef0123456789abcdef01234567"
PUBLISHED = "2026-01-02T03:04:05Z"
COMMIT_TIME = 1767225600


def _openssl():
    exe = shutil.which("openssl")
    if not exe:
        raise unittest.SkipTest("openssl is not on PATH")
    return exe


def _new_signing_key():
    """Throwaway Ed25519 private key (PEM) for one test; deleted in tearDown."""
    exe = _openssl()
    d = tempfile.mkdtemp(prefix="afterglow-signing-test-")
    path = os.path.join(d, "key.pem")
    r = subprocess.run([exe, "genpkey", "-algorithm", "ed25519", "-out", path], capture_output=True, text=True)
    if r.returncode:
        shutil.rmtree(d, ignore_errors=True)
        raise unittest.SkipTest(f"cannot generate a test key: {r.stderr.strip()}")
    os.chmod(path, 0o600)
    pem = pathlib.Path(path).read_text()
    return pem, d


def _pub_of(pem):
    exe = _openssl()
    der = subprocess.run([exe, "pkey", "-pubout", "-outform", "DER"], input=pem.encode(),
                         capture_output=True, check=True).stdout
    return der[-32:]


def _update_sig_source(pub):
    body = "\n".join("        " + ", ".join(f"0x{b:02x}" for b in pub[i:i + 8]) + "," for i in range(0, 32, 8))
    return ("pub const UPDATE_PUBKEYS: &[[u8; 32]] = &[[\n" + body + "\n]];\n")


class MockState:
    def __init__(self, release=None, assets=None, releases=None, tags=None):
        self.release = release
        self.releases = list(releases) if releases is not None else ([release] if release else [])
        self.tags = set(tags or [])
        self.assets = list(assets or [])
        self.next_asset_id = 100
        self.release_id = 7
        self.calls = []
        self.extra_on_final_list = False
        self.upload_count = 0


class MockHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def _send(self, status, obj=None):
        payload = b"" if obj is None else json.dumps(obj).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        if payload:
            self.wfile.write(payload)

    def _body(self):
        n = int(self.headers.get("Content-Length", "0"))
        return self.rfile.read(n) if n else b""

    def do_GET(self):
        u = urllib.parse.urlsplit(self.path)
        path = u.path
        qs = urllib.parse.parse_qs(u.query)
        st = self.server.state
        st.calls.append(("GET", self.path, None))
        if "/releases/tags/" in path:
            tag = urllib.parse.unquote(path.rsplit("/", 1)[1])
            found = next((r for r in st.releases if r.get("tag_name") == tag), None)
            if found is None:
                self._send(404, {"message": "not found"})
            else:
                self._send(200, found)
        elif path.endswith("/assets"):
            assets = list(st.assets)
            if st.extra_on_final_list and st.upload_count >= 5:
                assets.append({"id": 999, "name": "extra.bin"})
            self._send(200, assets)
        elif path.endswith("/releases"):
            page = int(qs.get("page", ["1"])[0])
            limit = int(qs.get("limit", ["10"])[0])
            start = (page - 1) * limit
            self._send(200, st.releases[start:start + limit])
        else:
            self._send(404, {"message": "unexpected GET"})

    def do_POST(self):
        u = urllib.parse.urlsplit(self.path)
        path = u.path
        body = self._body()
        st = self.server.state
        if path.endswith("/releases"):
            data = json.loads(body.decode("utf-8"))
            st.calls.append(("POST", path, data))
            st.release = {
                "id": st.release_id,
                "tag_name": data["tag_name"],
                "name": data.get("name"),
                "body": data.get("body"),
                "draft": data.get("draft", False),
                "prerelease": data.get("prerelease", False),
                "target_commitish": data.get("target_commitish"),
            }
            st.releases = [r for r in st.releases if r.get("id") != st.release["id"]] + [st.release]
            if data.get("tag_name"):
                st.tags.add(data["tag_name"])   # Forgejo creates the tag from target_commitish
            self._send(201, st.release)
        elif path.endswith("/assets"):
            name = urllib.parse.parse_qs(u.query).get("name", ["?"])[0]
            st.calls.append(("POST_ASSET", path, name))
            st.upload_count += 1
            asset = {"id": st.next_asset_id, "name": name}
            st.next_asset_id += 1
            st.assets.append(asset)
            self._send(201, asset)
        else:
            self._send(404, {"message": "unexpected POST"})

    def do_PATCH(self):
        u = urllib.parse.urlsplit(self.path)
        data = json.loads(self._body().decode("utf-8"))
        st = self.server.state
        st.calls.append(("PATCH", u.path, data))
        try:
            rid = int(u.path.rsplit("/", 1)[1])
        except ValueError:
            self._send(404, {"message": "bad release id"})
            return
        target = next((r for r in st.releases if r.get("id") == rid), None)
        if target is None:
            self._send(404, {"message": "not found"})
            return
        target.update({k: v for k, v in data.items() if k in ("name", "body", "draft", "prerelease", "target_commitish")})
        st.release = target
        self._send(200, target)

    def do_DELETE(self):
        u = urllib.parse.urlsplit(self.path)
        path = u.path
        st = self.server.state
        st.calls.append(("DELETE", path, None))
        if "/assets/" in path:
            try:
                aid = int(path.rsplit("/", 1)[1])
            except ValueError:
                self._send(404, {"message": "bad asset id"})
                return
            st.assets = [a for a in st.assets if a["id"] != aid]
            self._send(204)
        elif "/tags/" in path:
            tag = urllib.parse.unquote(path.rsplit("/", 1)[1])
            if tag in st.tags:
                st.tags.discard(tag)
                self._send(204)
            else:
                self._send(404, {"message": "not found"})
        else:
            try:
                rid = int(path.rsplit("/", 1)[1])
            except ValueError:
                self._send(404, {"message": "bad release id"})
                return
            before = len(st.releases)
            st.releases = [r for r in st.releases if r.get("id") != rid]
            if st.release and st.release.get("id") == rid:
                st.release = None
            self._send(204 if len(st.releases) < before else 404)


class ForgejoReleaseTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="afterglow-release-test-", dir=str(ROOT))
        self.dist = pathlib.Path(self.tmp.name) / "dist"
        self.dist.mkdir()
        self.servers = []
        self.key_dirs = []

    def tearDown(self):
        for server in self.servers:
            server.shutdown()
            server.server_close()
        for d in self.key_dirs:
            shutil.rmtree(d, ignore_errors=True)
        self.tmp.cleanup()

    def _key(self):
        pem, d = _new_signing_key()
        self.key_dirs.append(d)
        return pem

    def _write_assets(self, version="0.3.6"):
        for name, data in (
            (f"afterglow-{version}-linux-x86_64.AppImage", f"appimage-{version}".encode()),
            (f"afterglow-{version}-windows-x86_64.zip", f"zip-{version}".encode()),
        ):
            (self.dist / name).write_bytes(data)

    def _prepare(self, version="0.3.6", channel="stable", commit_time=COMMIT_TIME, key=None):
        self._write_assets(version)
        return forgejo_release.prepare_dist(
            str(self.dist), version, channel, COMMIT, PUBLISHED, channel == "prerelease",
            commit_time, key if key is not None else self._key(),
        )

    def _mock(self, state):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MockHandler)
        server.state = state
        self.servers.append(server)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        return server, forgejo_release.Api(f"http://127.0.0.1:{server.server_address[1]}", "owner/repo", "test-token")

    def test_prepare_dist_assets_sidecars_and_manifest(self):
        names = self._prepare()
        expected = sorted([
            "afterglow-0.3.6-linux-x86_64.AppImage",
            "afterglow-0.3.6-linux-x86_64.AppImage.sha256",
            "afterglow-0.3.6-windows-x86_64.zip",
            "afterglow-0.3.6-windows-x86_64.zip.sha256",
            "afterglow-manifest.json",
            "afterglow-manifest.json.sig",
        ])
        self.assertEqual(sorted(names), expected)
        for name in expected:
            self.assertTrue((self.dist / name).is_file(), name)
        app = self.dist / "afterglow-0.3.6-linux-x86_64.AppImage"
        win = self.dist / "afterglow-0.3.6-windows-x86_64.zip"
        app_sha = hashlib.sha256(app.read_bytes()).hexdigest()
        win_sha = hashlib.sha256(win.read_bytes()).hexdigest()
        self.assertEqual((self.dist / (app.name + ".sha256")).read_text(), f"{app_sha}  {app.name}\n")
        self.assertEqual((self.dist / (win.name + ".sha256")).read_text(), f"{win_sha}  {win.name}\n")
        manifest = json.loads((self.dist / "afterglow-manifest.json").read_text())
        self.assertEqual(set(manifest), {"version", "channel", "commit", "published", "commit_time", "assets"})
        self.assertEqual(manifest["version"], "0.3.6")
        self.assertEqual(manifest["channel"], "stable")
        self.assertEqual(manifest["commit"], COMMIT)
        self.assertEqual(manifest["published"], PUBLISHED)
        self.assertEqual(manifest["commit_time"], COMMIT_TIME)
        self.assertEqual(set(manifest["assets"]), {"linux-x86_64-appimage", "windows-x86_64"})
        self.assertEqual(manifest["assets"]["linux-x86_64-appimage"], {"name": app.name, "sha256": app_sha})
        self.assertEqual(manifest["assets"]["windows-x86_64"], {"name": win.name, "sha256": win_sha})

    def test_prepare_dist_rejects_invalid_inputs(self):
        self._write_assets()
        for bad in ("../evil", "bad/version", "", ".hidden"):
            with self.subTest(version=bad):
                with self.assertRaises(SystemExit):
                    forgejo_release.prepare_dist(str(self.dist), bad, "stable", COMMIT, PUBLISHED, False, COMMIT_TIME, self._key())
        with self.assertRaises(SystemExit):
            forgejo_release.prepare_dist(str(self.dist), "0.3.6", "stable", "not-a-sha", PUBLISHED, False, COMMIT_TIME, self._key())
        with self.assertRaises(SystemExit):
            forgejo_release.prepare_dist(str(self.dist), "0.3.6", "stable", COMMIT, PUBLISHED, False, 0, self._key())
        with self.assertRaises(SystemExit):
            forgejo_release.prepare_dist(str(self.dist), "0.3.6", "stable", COMMIT, PUBLISHED, False, COMMIT_TIME, "")
        (self.dist / "afterglow-0.3.6-windows-x86_64.zip").unlink()
        with self.assertRaises(SystemExit):
            forgejo_release.prepare_dist(str(self.dist), "0.3.6", "stable", COMMIT, PUBLISHED, False, COMMIT_TIME, self._key())

    def test_publish_creates_prerelease_with_version_tag_and_name(self):
        state = MockState(release=None)
        server, api = self._mock(state)
        version = "0.3.6-0123456"
        tag = "v" + version
        names = self._prepare(version, "prerelease")
        rid = forgejo_release.publish(api, str(self.dist), tag, COMMIT, version, True)
        self.assertEqual(rid, 7)
        posts = [c for c in state.calls if c[0] == "POST" and c[1].endswith("/releases")]
        self.assertEqual(len(posts), 1)
        body = posts[0][2]
        self.assertEqual(body["tag_name"], tag)
        self.assertEqual(body["name"], "Afterglow 0.3.6-0123456")
        self.assertEqual(body["target_commitish"], COMMIT)
        self.assertEqual(body["prerelease"], True)
        self.assertEqual(body["draft"], False)
        self.assertEqual(sorted(a["name"] for a in state.assets), sorted(names))
        self.assertEqual(len(state.assets), 6)
        self.assertFalse(any(c[0] == "PATCH" for c in state.calls))
        # the release create with target_commitish creates the tag on that commit
        self.assertEqual(state.tags, {tag})

    def test_publish_updates_existing_release_deletes_old_assets_then_uploads_six(self):
        old_assets = [{"id": 1, "name": "old-AppImage"}, {"id": 2, "name": "old.zip"}]
        state = MockState(
            release={"id": 7, "tag_name": "v0.3.6", "name": "old", "body": "old", "draft": False,
                     "prerelease": False, "target_commitish": "old"},
            assets=old_assets,
        )
        server, api = self._mock(state)
        names = self._prepare("0.3.6", "stable")
        forgejo_release.publish(api, str(self.dist), "v0.3.6", COMMIT, "0.3.6", False)
        patches = [c for c in state.calls if c[0] == "PATCH"]
        self.assertEqual(len(patches), 1)
        self.assertEqual(patches[0][1], "/api/v1/repos/owner/repo/releases/7")
        self.assertEqual(patches[0][2]["target_commitish"], COMMIT)
        self.assertEqual(patches[0][2]["name"], "Afterglow v0.3.6")
        self.assertEqual(patches[0][2]["prerelease"], False)
        deletes = [c for c in state.calls if c[0] == "DELETE"]
        self.assertEqual(len(deletes), 2)
        uploads = [c for c in state.calls if c[0] == "POST_ASSET"]
        self.assertEqual(len(uploads), 6)
        first_upload = next(i for i, c in enumerate(state.calls) if c[0] == "POST_ASSET")
        last_delete = max(i for i, c in enumerate(state.calls) if c[0] == "DELETE")
        self.assertLess(last_delete, first_upload)
        self.assertEqual(sorted(a["name"] for a in state.assets), sorted(names))
        self.assertEqual(len(state.assets), 6)

    def test_manifest_signature_verifies_with_the_signing_key(self):
        pem = self._key()
        self._prepare("0.3.6", "stable", key=pem)
        sig = base64.b64decode((self.dist / "afterglow-manifest.json.sig").read_text())
        self.assertEqual(len(sig), 64)
        openssl = _openssl()
        pub_path = self.dist / "pub.pem"
        pub_path.write_bytes(subprocess.run([openssl, "pkey", "-pubout"], input=pem.encode(),
                                            capture_output=True, check=True).stdout)
        sig_path = self.dist / "sig.bin"
        sig_path.write_bytes(sig)
        r = subprocess.run(
            [openssl, "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey", str(pub_path),
             "-sigfile", str(sig_path), "-in", str(self.dist / "afterglow-manifest.json")],
            capture_output=True, text=True,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_signing_key_must_match_a_built_in_key(self):
        pem = self._key()
        pub = _pub_of(pem)
        repo = pathlib.Path(self.tmp.name) / "repo"
        src = repo / "tools" / "launcher" / "src"
        src.mkdir(parents=True)
        (src / "update_sig.rs").write_text(_update_sig_source(pub))
        self.assertEqual(forgejo_release.built_in_pubkeys(str(repo)), [pub])
        openssl = _openssl()
        self.assertEqual(forgejo_release.check_signing_key(openssl, pem, str(repo)), pub)
        other_pem = self._key()
        with self.assertRaises(SystemExit) as cm:
            forgejo_release.check_signing_key(openssl, other_pem, str(repo))
        self.assertIn("does not match any UPDATE_PUBKEYS key", str(cm.exception))
        (src / "update_sig.rs").write_text("pub const UPDATE_PUBKEYS: &[[u8; 32]] = &[];\n")
        with self.assertRaises(SystemExit) as cm:
            forgejo_release.check_signing_key(openssl, pem, str(repo))
        self.assertIn("UPDATE_PUBKEYS is empty", str(cm.exception))

    def test_repo_update_sig_source_has_a_built_in_key(self):
        keys = forgejo_release.built_in_pubkeys(str(ROOT))
        self.assertTrue(keys, "UPDATE_PUBKEYS must list the release key")
        self.assertTrue(all(len(k) == 32 for k in keys))

    def test_publish_rejects_unexpected_attachment_set_after_upload(self):
        state = MockState(release={"id": 7, "tag_name": "v0.3.6", "name": "x", "body": "y",
                                   "draft": False, "prerelease": False, "target_commitish": "old"})
        state.extra_on_final_list = True
        server, api = self._mock(state)
        self._prepare("0.3.6", "stable")
        with self.assertRaises(SystemExit):
            forgejo_release.publish(api, str(self.dist), "v0.3.6", COMMIT, "0.3.6", False)

    @staticmethod
    def _release(rid, tag, prerelease, created_at):
        return {"id": rid, "tag_name": tag, "name": "Afterglow " + tag, "draft": False,
                "prerelease": prerelease, "created_at": created_at, "published_at": created_at}

    def _prerelease_fixture(self):
        # 12 prereleases v0.3.7-<sha> (oldest id 101, newest 112), 2 stable, 1 legacy rolling release
        pre = [self._release(101 + i, f"v0.3.7-a00000{i}", True,
                             f"2026-01-01T00:{i:02d}:00Z") for i in range(12)]
        stable = [self._release(201, "v0.3.5", False, "2025-12-01T00:00:00Z"),
                  self._release(202, "v0.3.6", False, "2025-12-15T00:00:00Z")]
        legacy = self._release(301, "prerelease", True, "2025-06-01T00:00:00Z")
        releases = pre + stable + [legacy]
        tags = {r["tag_name"] for r in releases}
        return releases, tags, pre

    def test_prune_keeps_newest_ten_prereleases_deletes_oldest_and_legacy(self):
        releases, tags, pre = self._prerelease_fixture()
        state = MockState(releases=releases, tags=tags)
        server, api = self._mock(state)
        deleted = forgejo_release.prune(api, 10)
        self.assertEqual(deleted, 3)
        remaining = {r["id"] for r in state.releases}
        expected_remaining = {r["id"] for r in pre[2:]} | {201, 202}
        self.assertEqual(remaining, expected_remaining)
        # both stable releases and their tags are untouched
        self.assertIn("v0.3.5", state.tags)
        self.assertIn("v0.3.6", state.tags)
        # the two oldest prereleases and the legacy release + tag are gone
        deleted_ids = [int(c[1].rsplit("/", 1)[1]) for c in state.calls
                       if c[0] == "DELETE" and c[1].endswith(tuple(str(i) for i in (101, 102, 301)))]
        self.assertEqual(deleted_ids, [101, 102, 301])
        delete_paths = [c[1] for c in state.calls if c[0] == "DELETE"]
        for tag in ("v0.3.7-a000000", "v0.3.7-a000001", "prerelease"):
            self.assertIn("/api/v1/repos/owner/repo/tags/" + tag, delete_paths)
            self.assertNotIn(tag, state.tags)
        for keep in pre[2:]:
            self.assertIn(keep["tag_name"], state.tags)
        # each release is deleted before its tag; the legacy tag is deleted once
        for rid, tag in ((101, "v0.3.7-a000000"), (102, "v0.3.7-a000001"), (301, "prerelease")):
            ri = delete_paths.index(f"/api/v1/repos/owner/repo/releases/{rid}")
            ti = delete_paths.index("/api/v1/repos/owner/repo/tags/" + tag)
            self.assertLess(ri, ti)
        self.assertEqual(delete_paths.count("/api/v1/repos/owner/repo/tags/prerelease"), 1)
        self.assertFalse(any(c[0] == "DELETE" and ("201" in c[1] or "202" in c[1]) for c in state.calls))

    def test_select_pruned_counts_current_release_as_newest(self):
        releases, _, pre = self._prerelease_fixture()
        doomed = forgejo_release.select_pruned(releases, 10, current_id=101, current_tag=pre[0]["tag_name"])
        doomed_ids = {r["id"] for r in doomed}
        self.assertEqual(doomed_ids, {102, 103, 301})
        self.assertNotIn(101, doomed_ids)
        # oldest beyond keep first, legacy last
        self.assertEqual([r["id"] for r in doomed], [102, 103, 301])

    def test_select_pruned_sorts_by_created_at_not_id_and_ignores_stable(self):
        rels = [
            self._release(9, "v0.4.0-aaaaaaa", True, "2026-01-01T00:00:01Z"),   # older, higher id
            self._release(2, "v0.4.0-bbbbbbb", True, "2026-01-01T00:00:03Z"),   # newest, lowest id
            self._release(5, "v0.4.0-ccccccc", True, "2026-01-01T00:00:02Z"),   # middle
            self._release(1, "v0.3.9", False, "2020-01-01T00:00:00Z"),          # stable, ancient: never deleted
            self._release(3, "v0.4.0", True, "2019-01-01T00:00:00Z"),           # no '-' tag: not v*-*
            self._release(4, "nightly-1", True, "2018-01-01T00:00:00Z"),        # not a v tag
        ]
        doomed = forgejo_release.select_pruned(rels, 2)
        self.assertEqual([r["id"] for r in doomed], [9])

    def test_select_pruned_protects_pinned_tag_without_using_a_keep_slot(self):
        releases, _, pre = self._prerelease_fixture()
        pinned = {pre[0]["tag_name"]}  # oldest prerelease, id 101
        doomed = forgejo_release.select_pruned(releases, 10, protected_tags=pinned)
        self.assertEqual([r["id"] for r in doomed], [102, 301])
        # the pin does not count as one of the kept slots: keep=3 still keeps 110..112
        doomed = forgejo_release.select_pruned(releases, 3, protected_tags=pinned)
        self.assertEqual([r["id"] for r in doomed], list(range(102, 110)) + [301])
        self.assertNotIn(101, [r["id"] for r in doomed])

    def test_prune_keeps_pinned_old_release_and_deletes_unpinned_ones(self):
        releases, tags, pre = self._prerelease_fixture()
        state = MockState(releases=releases, tags=tags)
        server, api = self._mock(state)
        deleted = forgejo_release.prune(api, 10, protected_tags={pre[0]["tag_name"]})
        self.assertEqual(deleted, 2)
        remaining = {r["id"] for r in state.releases}
        self.assertEqual(remaining, {r["id"] for r in pre} - {102} | {201, 202})
        self.assertIn(pre[0]["tag_name"], state.tags)  # pinned release and tag survive
        self.assertIn(pre[2]["tag_name"], state.tags)
        self.assertNotIn(pre[1]["tag_name"], state.tags)  # oldest unpinned one is gone
        delete_paths = [c[1] for c in state.calls if c[0] == "DELETE"]
        self.assertNotIn("/api/v1/repos/owner/repo/releases/101", delete_paths)
        self.assertIn("/api/v1/repos/owner/repo/releases/102", delete_paths)
        self.assertNotIn("/api/v1/repos/owner/repo/tags/" + pre[0]["tag_name"], delete_paths)
        self.assertIn("/api/v1/repos/owner/repo/tags/" + pre[1]["tag_name"], delete_paths)

    def test_pinned_tags_reads_pin_file_or_refuses_malformed(self):
        # outside the repo, so git cannot find this checkout's origin/main pin
        outside = tempfile.TemporaryDirectory(prefix="afterglow-release-test-")
        self.addCleanup(outside.cleanup)
        repo = pathlib.Path(outside.name) / "pinrepo"
        repo.mkdir()
        self.assertEqual(forgejo_release.pinned_tags(str(repo)), set())
        pin_path = repo / "packaging" / "nix" / "release-pin.json"
        pin_path.parent.mkdir(parents=True)
        pin_path.write_text(json.dumps({"prerelease": {"tag": "v0.1.0-abc1234"}, "stable": None}))
        self.assertEqual(forgejo_release.pinned_tags(str(repo)), {"v0.1.0-abc1234"})
        pin_path.write_text(json.dumps({"prerelease": {"tag": "v0.1.0-abc1234"}, "stable": {"tag": "v0.0.2"}}))
        self.assertEqual(forgejo_release.pinned_tags(str(repo)), {"v0.1.0-abc1234", "v0.0.2"})
        pin_path.write_text("{not json")
        with self.assertRaises(SystemExit):
            forgejo_release.pinned_tags(str(repo))
        pin_path.write_text(json.dumps({"prerelease": "v0.1.0-abc1234", "stable": None}))
        with self.assertRaises(SystemExit):
            forgejo_release.pinned_tags(str(repo))
        pin_path.write_text(json.dumps({"prerelease": {"tag": "v0.1.0-abc1234"}, "stable": None}))
        self.assertEqual(forgejo_release.pinned_tags(str(repo)), {"v0.1.0-abc1234"})

    def test_pinned_tags_unions_checkout_and_origin_main(self):
        repo = pathlib.Path(self.tmp.name) / "gitrepo"
        repo.mkdir()
        pin_dir = repo / "packaging" / "nix"
        pin_dir.mkdir(parents=True)
        pin = pin_dir / "release-pin.json"

        def git(*args):
            r = subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)

        git("init", "-q")
        git("config", "user.email", "test@example.invalid")
        git("config", "user.name", "test")
        pin.write_text(json.dumps({"prerelease": {"tag": "v0.0.2-bbbbbbb"}, "stable": None}))
        git("add", ".")
        git("commit", "-q", "-m", "newer pin")
        git("update-ref", "refs/remotes/origin/main", "HEAD")
        # the checkout still carries the older pin while origin/main has the newer one
        pin.write_text(json.dumps({"prerelease": {"tag": "v0.0.1-aaaaaaa"}, "stable": None}))
        self.assertEqual(forgejo_release.pinned_tags(str(repo)), {"v0.0.1-aaaaaaa", "v0.0.2-bbbbbbb"})
        # a malformed pin on origin/main raises instead of pruning blindly
        pin.write_text("{not json")
        git("add", ".")
        git("commit", "-q", "-m", "bad pin")
        git("update-ref", "refs/remotes/origin/main", "HEAD")
        with self.assertRaises(SystemExit):
            forgejo_release.pinned_tags(str(repo))

    def test_prune_deletes_legacy_tag_even_without_a_release(self):
        state = MockState(releases=[self._release(201, "v0.3.6", False, "2025-12-15T00:00:00Z")],
                          tags={"v0.3.6", "prerelease"})
        server, api = self._mock(state)
        self.assertEqual(forgejo_release.prune(api, 10), 0)
        self.assertEqual(state.tags, {"v0.3.6"})
        deletes = [c for c in state.calls if c[0] == "DELETE"]
        self.assertEqual([c[1] for c in deletes], ["/api/v1/repos/owner/repo/tags/prerelease"])
        self.assertEqual([r["id"] for r in state.releases], [201])

    def test_prune_keeps_stable_and_matching_decoys_even_when_more_than_old(self):
        # only prerelease-flagged v*-* releases are retention candidates
        state = MockState(releases=[
            self._release(1, "v0.3.6", False, "2020-01-01T00:00:00Z"),
            self._release(2, "v0.3.7", True, "2020-01-02T00:00:00Z"),
            self._release(3, "v0.3.8-abc1234", True, "2026-01-01T00:00:00Z"),
            self._release(4, "prerelease", True, "2020-01-03T00:00:00Z"),
        ], tags={"v0.3.6", "v0.3.7", "v0.3.8-abc1234", "prerelease"})
        server, api = self._mock(state)
        self.assertEqual(forgejo_release.prune(api, 10), 1)
        self.assertEqual(sorted(r["id"] for r in state.releases), [1, 2, 3])
        self.assertEqual(state.tags, {"v0.3.6", "v0.3.7", "v0.3.8-abc1234"})

    def test_list_releases_paginates_across_pages(self):
        rels = [self._release(i, f"v0.3.7-a{i:06d}", True, f"2026-01-01T00:00:{i % 60:02d}Z") for i in range(1, 56)]
        state = MockState(releases=rels)
        server, api = self._mock(state)
        got = forgejo_release.list_releases(api)
        self.assertEqual(len(got), 55)
        self.assertEqual({r["id"] for r in got}, set(range(1, 56)))
        gets = [c for c in state.calls if c[0] == "GET"]
        self.assertEqual([p for _, p, *_ in gets],
                         ["/api/v1/repos/owner/repo/releases?page=1&limit=50",
                          "/api/v1/repos/owner/repo/releases?page=2&limit=50",
                          "/api/v1/repos/owner/repo/releases?page=3&limit=50"])

    def test_keep_must_be_positive(self):
        server, api = self._mock(MockState())
        with self.assertRaises(ValueError):
            forgejo_release.prune(api, 0)


if __name__ == "__main__":
    unittest.main()
