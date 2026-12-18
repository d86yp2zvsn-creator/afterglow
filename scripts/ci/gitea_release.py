#!/usr/bin/env python3
"""Publish the five locked Afterglow release assets to Gitea's release API.

Gitea does not replace attachments by name and defaults to MaxFiles=5, so the
old attachments are deleted before the five are uploaded.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request

ASSET_KEYS = ("linux-x86_64-appimage", "windows-x86_64")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def expected_names(version):
    appimage = f"afterglow-{version}-linux-x86_64.AppImage"
    windows = f"afterglow-{version}-windows-x86_64.zip"
    return {
        appimage: None, appimage + ".sha256": None, windows: None, windows + ".sha256": None,
        "afterglow-manifest.json": None,
    }, appimage, windows


def prepare_dist(dist, version, channel, commit, published, prerelease):
    names, appimage, windows = expected_names(version)
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", version) or ".." in version:
        raise SystemExit(f"invalid version {version!r}")
    if not re.fullmatch(r"[0-9a-f]{40}", commit):
        raise SystemExit(f"commit must be a 40-hex SHA, got {commit!r}")
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z", published):
        raise SystemExit(f"published must be ISO8601 UTC (YYYY-MM-DDTHH:MM:SSZ), got {published!r}")
    if channel not in ("stable", "prerelease"):
        raise SystemExit(f"channel must be stable or prerelease, got {channel!r}")
    for n in (appimage, windows):
        p = os.path.join(dist, n)
        if not os.path.isfile(p) or os.path.getsize(p) == 0:
            raise SystemExit(f"missing or empty release asset: {p}")
        digest = sha256_file(p)
        with open(p + ".sha256", "w", encoding="ascii", newline="\n") as fh:
            fh.write(f"{digest}  {n}\n")
    linux_hex = sha256_file(os.path.join(dist, appimage))
    win_hex = sha256_file(os.path.join(dist, windows))
    manifest = {
        "version": version,
        "channel": channel,
        "commit": commit,
        "published": published,
        "assets": {
            "linux-x86_64-appimage": {"name": appimage, "sha256": linux_hex},
            "windows-x86_64": {"name": windows, "sha256": win_hex},
        },
    }
    with open(os.path.join(dist, "afterglow-manifest.json"), "w", encoding="utf-8", newline="\n") as fh:
        json.dump(manifest, fh, indent=2)
        fh.write("\n")
    return names


class Api:
    def __init__(self, server, repo, token):
        self.base = server.rstrip("/") + "/api/v1/repos/" + urllib.parse.quote(repo, safe="/")
        self.token = token

    def call(self, method, path, payload=None, raw=None, content_type=None, timeout=900):
        url = self.base + path if path.startswith("/") else self.base + "/" + path
        headers = {"Authorization": "token " + self.token, "Accept": "application/json"}
        data = raw
        if payload is not None:
            data = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        elif content_type:
            headers["Content-Type"] = content_type
        req = urllib.request.Request(url, data=data, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                body = r.read()
                return r.status, json.loads(body.decode("utf-8")) if body else None
        except urllib.error.HTTPError as e:
            try:
                body = e.read().decode("utf-8", "replace")
            finally:
                e.close()
            if e.code == 404:
                return 404, body
            hint = ""
            if e.code in (401, 403):
                hint = ("\nHint: the release token needs repository write (contents: write -> code/releases write). "
                        "If the repository/owner caps token permissions or uses Restricted mode, set a repo secret "
                        "RELEASE_TOKEN to a PAT with repo write; also make sure the job has `permissions: contents: write`.")
            raise SystemExit(f"Gitea API {method} {url} -> HTTP {e.code}: {body}{hint}")
        except urllib.error.URLError as e:
            raise SystemExit(f"Gitea API {method} {url} failed: {e}")


def multipart_file(path, field="attachment"):
    name = os.path.basename(path)
    boundary = "----afterglow" + hashlib.sha256((name + str(os.getpid())).encode()).hexdigest()[:24]
    with open(path, "rb") as f:
        file_data = f.read()
    head = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"{field}\"; filename=\"{name}\"\r\n"
            f"Content-Type: application/octet-stream\r\n\r\n").encode()
    tail = f"\r\n--{boundary}--\r\n".encode()
    return head + file_data + tail, "multipart/form-data; boundary=" + boundary


def move_tag(repo_dir, server, repo, token, tag, commit):
    """Force the rolling prerelease tag to commit without putting the token in URL or argv."""
    env = os.environ.copy()
    env.update({
        "GIT_CONFIG_COUNT": "1",
        "GIT_CONFIG_KEY_0": "http.extraheader",
        "GIT_CONFIG_VALUE_0": "Authorization: token " + token,
    })
    def git(*args):
        r = subprocess.run(["git", "-C", repo_dir, *args], env=env, capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f"git {' '.join(args)} failed: {r.stderr.strip() or r.stdout.strip()}")
        return r.stdout.strip()
    git("tag", "-f", tag, commit)
    remote = server.rstrip("/") + "/" + repo + ".git"
    git("push", "--force", remote, f"refs/tags/{tag}")


def upload_file(api, release_id, path, filename):
    body, ctype = multipart_file(path)
    q = urllib.parse.urlencode({"name": filename})
    st, obj = api.call("POST", f"/releases/{release_id}/assets?{q}", raw=body, content_type=ctype)
    if st not in (200, 201):
        raise SystemExit(f"upload {filename} returned HTTP {st}: {obj}")


def publish(api, dist, tag, commit, version, prerelease, release_body=None):
    status, rel = api.call("GET", "/releases/tags/" + urllib.parse.quote(tag, safe=""))
    data = {
        "name": "Afterglow " + ("prerelease" if tag == "prerelease" else tag),
        "body": release_body if release_body is not None else "Afterglow build assets",
        "draft": False,
        "prerelease": bool(prerelease),
        "target_commitish": commit,
    }
    if status == 404:
        status, rel = api.call("POST", "/releases", {
            "tag_name": tag, **data,
        })
        if status != 201 or not isinstance(rel, dict):
            raise SystemExit(f"create release {tag!r} failed: HTTP {status}: {rel}")
    elif status == 200 and isinstance(rel, dict):
        rid = rel["id"]
        st, updated = api.call("PATCH", f"/releases/{rid}", data)
        if st != 200:
            raise SystemExit(f"update release {rid} failed: HTTP {st}: {updated}")
        rel = updated
    else:
        raise SystemExit(f"get release {tag!r} failed: HTTP {status}: {rel}")
    release_id = rel["id"]
    st, assets = api.call("GET", f"/releases/{release_id}/assets")
    if st != 200 or not isinstance(assets, list):
        raise SystemExit(f"list attachments failed: HTTP {st}: {assets}")
    for a in assets:
        st, _ = api.call("DELETE", f"/releases/{release_id}/assets/{a['id']}")
        if st not in (200, 204):
            raise SystemExit(f"delete attachment {a.get('id')} failed: HTTP {st}")
    names, _, _ = expected_names(version)
    for name in sorted(names):
        upload_file(api, release_id, os.path.join(dist, name), name)
    st, assets = api.call("GET", f"/releases/{release_id}/assets")
    got = sorted(a["name"] for a in (assets or []))
    if st != 200 or got != sorted(names):
        raise SystemExit(f"attachment verification failed: expected {sorted(names)}, got {got}")
    print(f"published release {release_id} for tag {tag}: {', '.join(got)}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--dist", required=True)
    p.add_argument("--tag", required=True)
    p.add_argument("--version", required=True)
    p.add_argument("--channel", required=True, choices=("stable", "prerelease"))
    p.add_argument("--commit", required=True)
    p.add_argument("--published", default=datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"))
    p.add_argument("--move-tag", action="store_true", help="force tag to --commit before release update (rolling prerelease)")
    p.add_argument("--repo-dir", default=".")
    p.add_argument("--release-body", default=None)
    a = p.parse_args()
    token = os.environ.get("GITEA_TOKEN", "")
    server = os.environ.get("GITEA_SERVER_URL", "").rstrip("/")
    repo = os.environ.get("GITEA_REPOSITORY", "")
    if not token or not server or not repo:
        raise SystemExit("set GITEA_TOKEN, GITEA_SERVER_URL and GITEA_REPOSITORY")
    prerelease = a.channel == "prerelease"
    names = prepare_dist(a.dist, a.version, a.channel, a.commit, a.published, prerelease)
    if a.move_tag:
        move_tag(a.repo_dir, server, repo, token, a.tag, a.commit)
    api = Api(server, repo, token)
    publish(api, a.dist, a.tag, a.commit, a.version, prerelease, a.release_body)
    manifest = json.load(open(os.path.join(a.dist, "afterglow-manifest.json"), encoding="utf-8"))
    assert set(manifest) == {"version", "channel", "commit", "published", "assets"}
    assert set(manifest["assets"]) == set(ASSET_KEYS)
    assert len(names) == 5
    print("manifest:", json.dumps(manifest, separators=(",", ":")))


if __name__ == "__main__":
    main()
