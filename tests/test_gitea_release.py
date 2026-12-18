"""Tests for scripts/ci/gitea_release.py using only stdlib and a loopback HTTP mock."""
import hashlib
import http.server
import json
import pathlib
import sys
import tempfile
import threading
import unittest
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts" / "ci"))
import gitea_release

COMMIT = "0123456789abcdef0123456789abcdef01234567"
PUBLISHED = "2026-01-02T03:04:05Z"


class MockState:
    def __init__(self, release=None, assets=None):
        self.release = release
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
        st = self.server.state
        st.calls.append(("GET", path, None))
        if "/releases/tags/" in path:
            tag = urllib.parse.unquote(path.rsplit("/", 1)[1])
            if st.release is None or st.release.get("tag_name") != tag:
                self._send(404, {"message": "not found"})
            else:
                self._send(200, st.release)
        elif path.endswith("/assets"):
            assets = list(st.assets)
            if st.extra_on_final_list and st.upload_count >= 5:
                assets.append({"id": 999, "name": "extra.bin"})
            self._send(200, assets)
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
        if st.release is None:
            self._send(404, {"message": "not found"})
            return
        st.release.update({k: v for k, v in data.items() if k in ("name", "body", "draft", "prerelease", "target_commitish")})
        self._send(200, st.release)

    def do_DELETE(self):
        u = urllib.parse.urlsplit(self.path)
        st = self.server.state
        st.calls.append(("DELETE", u.path, None))
        try:
            aid = int(u.path.rsplit("/", 1)[1])
        except ValueError:
            self._send(404, {"message": "bad asset id"})
            return
        st.assets = [a for a in st.assets if a["id"] != aid]
        self._send(204)


class GiteaReleaseTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="afterglow-release-test-", dir=str(ROOT))
        self.dist = pathlib.Path(self.tmp.name) / "dist"
        self.dist.mkdir()
        self.servers = []

    def tearDown(self):
        for server in self.servers:
            server.shutdown()
            server.server_close()
        self.tmp.cleanup()

    def _write_assets(self, version="0.3.6"):
        for name, data in (
            (f"afterglow-{version}-linux-x86_64.AppImage", f"appimage-{version}".encode()),
            (f"afterglow-{version}-windows-x86_64.zip", f"zip-{version}".encode()),
        ):
            (self.dist / name).write_bytes(data)

    def _prepare(self, version="0.3.6", channel="stable"):
        self._write_assets(version)
        return gitea_release.prepare_dist(
            str(self.dist), version, channel, COMMIT, PUBLISHED, channel == "prerelease"
        )

    def _mock(self, state):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MockHandler)
        server.state = state
        self.servers.append(server)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        return server, gitea_release.Api(f"http://127.0.0.1:{server.server_address[1]}", "owner/repo", "test-token")

    def test_prepare_dist_assets_sidecars_and_manifest(self):
        names = self._prepare()
        expected = sorted([
            "afterglow-0.3.6-linux-x86_64.AppImage",
            "afterglow-0.3.6-linux-x86_64.AppImage.sha256",
            "afterglow-0.3.6-windows-x86_64.zip",
            "afterglow-0.3.6-windows-x86_64.zip.sha256",
            "afterglow-manifest.json",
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
        self.assertEqual(set(manifest), {"version", "channel", "commit", "published", "assets"})
        self.assertEqual(manifest["version"], "0.3.6")
        self.assertEqual(manifest["channel"], "stable")
        self.assertEqual(manifest["commit"], COMMIT)
        self.assertEqual(manifest["published"], PUBLISHED)
        self.assertEqual(set(manifest["assets"]), {"linux-x86_64-appimage", "windows-x86_64"})
        self.assertEqual(manifest["assets"]["linux-x86_64-appimage"], {"name": app.name, "sha256": app_sha})
        self.assertEqual(manifest["assets"]["windows-x86_64"], {"name": win.name, "sha256": win_sha})

    def test_prepare_dist_rejects_invalid_inputs(self):
        self._write_assets()
        for bad in ("../evil", "bad/version", "", ".hidden"):
            with self.subTest(version=bad):
                with self.assertRaises(SystemExit):
                    gitea_release.prepare_dist(str(self.dist), bad, "stable", COMMIT, PUBLISHED, False)
        with self.assertRaises(SystemExit):
            gitea_release.prepare_dist(str(self.dist), "0.3.6", "stable", "not-a-sha", PUBLISHED, False)
        (self.dist / "afterglow-0.3.6-windows-x86_64.zip").unlink()
        with self.assertRaises(SystemExit):
            gitea_release.prepare_dist(str(self.dist), "0.3.6", "stable", COMMIT, PUBLISHED, False)

    def test_publish_creates_release_when_tag_lookup_is_404(self):
        state = MockState(release=None)
        server, api = self._mock(state)
        names = self._prepare("prerelease", "prerelease")
        gitea_release.publish(api, str(self.dist), "prerelease", COMMIT, "prerelease", True)
        posts = [c for c in state.calls if c[0] == "POST" and c[1].endswith("/releases")]
        self.assertEqual(len(posts), 1)
        body = posts[0][2]
        self.assertEqual(body["tag_name"], "prerelease")
        self.assertEqual(body["target_commitish"], COMMIT)
        self.assertEqual(body["prerelease"], True)
        self.assertEqual(body["draft"], False)
        self.assertEqual(sorted(a["name"] for a in state.assets), sorted(names))
        self.assertEqual(len(state.assets), 5)
        self.assertFalse(any(c[0] == "PATCH" for c in state.calls))

    def test_publish_updates_existing_release_deletes_old_assets_then_uploads_five(self):
        old_assets = [{"id": 1, "name": "old-AppImage"}, {"id": 2, "name": "old.zip"}]
        state = MockState(
            release={"id": 7, "tag_name": "v0.3.6", "name": "old", "body": "old", "draft": False,
                     "prerelease": False, "target_commitish": "old"},
            assets=old_assets,
        )
        server, api = self._mock(state)
        names = self._prepare("0.3.6", "stable")
        gitea_release.publish(api, str(self.dist), "v0.3.6", COMMIT, "0.3.6", False)
        patches = [c for c in state.calls if c[0] == "PATCH"]
        self.assertEqual(len(patches), 1)
        self.assertEqual(patches[0][1], "/api/v1/repos/owner/repo/releases/7")
        self.assertEqual(patches[0][2]["target_commitish"], COMMIT)
        deletes = [c for c in state.calls if c[0] == "DELETE"]
        self.assertEqual(len(deletes), 2)
        uploads = [c for c in state.calls if c[0] == "POST_ASSET"]
        self.assertEqual(len(uploads), 5)
        first_upload = next(i for i, c in enumerate(state.calls) if c[0] == "POST_ASSET")
        last_delete = max(i for i, c in enumerate(state.calls) if c[0] == "DELETE")
        self.assertLess(last_delete, first_upload)
        self.assertEqual(sorted(a["name"] for a in state.assets), sorted(names))
        self.assertEqual(len(state.assets), 5)

    def test_publish_rejects_unexpected_attachment_set_after_upload(self):
        state = MockState(release={"id": 7, "tag_name": "v0.3.6", "name": "x", "body": "y",
                                   "draft": False, "prerelease": False, "target_commitish": "old"})
        state.extra_on_final_list = True
        server, api = self._mock(state)
        self._prepare("0.3.6", "stable")
        with self.assertRaises(SystemExit):
            gitea_release.publish(api, str(self.dist), "v0.3.6", COMMIT, "0.3.6", False)


if __name__ == "__main__":
    unittest.main()
