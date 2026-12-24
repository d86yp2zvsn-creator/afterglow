#!/usr/bin/env python3
"""Publish the six Afterglow release assets to Forgejo's release API.

Forgejo does not replace attachments by name, so the old attachments are deleted
before the new ones are uploaded. afterglow-manifest.json is signed with the
Ed25519 key in UPDATE_SIGNING_KEY and uploaded as afterglow-manifest.json.sig.
After publishing, older prerelease releases (v*-*, plus the legacy `prerelease` tag)
are deleted and their tags removed, keeping the newest --keep of them.
"""
import argparse
import base64
import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request

ASSET_KEYS = ("linux-x86_64-appimage", "windows-x86_64")
MANIFEST_SIG = "afterglow-manifest.json.sig"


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
        "afterglow-manifest.json": None, MANIFEST_SIG: None,
    }, appimage, windows


def require_openssl():
    """OpenSSL 3.x on PATH: `pkeyutl -sign -rawin` (Ed25519 one-shot) is 3.0+."""
    exe = shutil.which("openssl")
    if not exe:
        raise SystemExit("openssl is not on PATH: cannot sign afterglow-manifest.json")
    r = subprocess.run([exe, "version"], capture_output=True, text=True)
    m = re.match(r"OpenSSL (\d+)\.", r.stdout.strip())
    if r.returncode or not m or int(m.group(1)) < 3:
        raise SystemExit(f"openssl 3 or newer is needed for `pkeyutl -sign -rawin`, got {r.stdout.strip()!r}")
    return exe


def built_in_pubkeys(repo_dir):
    """The 32-byte Ed25519 keys compiled into the launcher: UPDATE_PUBKEYS in tools/launcher/src/update_sig.rs."""
    src_path = os.path.join(repo_dir, "tools", "launcher", "src", "update_sig.rs")
    try:
        with open(src_path, encoding="utf-8") as fh:
            src = fh.read()
    except OSError as e:
        raise SystemExit(f"cannot read {src_path}: {e}")
    m = re.search(r"pub const UPDATE_PUBKEYS\s*:\s*&\[\[u8;\s*32\]\]\s*=\s*&\[(.*?)\]\s*;", src, re.S)
    if not m:
        raise SystemExit(f"{src_path} has no `pub const UPDATE_PUBKEYS: &[[u8; 32]] = &[...];` declaration")
    body = re.sub(r"//[^\n]*", "", m.group(1))
    keys = []
    for grp in re.findall(r"\[([^\[\]]*)\]", body):
        toks = [t.strip() for t in grp.split(",") if t.strip()]
        try:
            raw = bytes(int(t, 0) for t in toks)
        except ValueError as e:
            raise SystemExit(f"unparsable byte in UPDATE_PUBKEYS ({e})")
        if len(raw) != 32:
            raise SystemExit(f"UPDATE_PUBKEYS entry has {len(raw)} bytes, expected 32")
        keys.append(raw)
    return keys


def check_signing_key(openssl, key_pem, repo_dir):
    """Refuse a key whose public half is not in UPDATE_PUBKEYS: no launcher would verify the manifest it signs."""
    r = subprocess.run([openssl, "pkey", "-pubout", "-outform", "DER"], input=key_pem.encode(), capture_output=True)
    der = r.stdout
    if r.returncode or len(der) != 44 or der[:12] != bytes.fromhex("302a300506032b6570032100"):
        err = r.stderr.decode("utf-8", "replace").strip()
        raise SystemExit(f"UPDATE_SIGNING_KEY is not an Ed25519 private key (openssl pkey: {err or 'unexpected key encoding'})")
    pub = der[12:]
    keys = built_in_pubkeys(repo_dir)
    if not keys:
        raise SystemExit("tools/launcher/src/update_sig.rs UPDATE_PUBKEYS is empty: no launcher would verify this release")
    if pub not in keys:
        raise SystemExit(
            "UPDATE_SIGNING_KEY does not match any UPDATE_PUBKEYS key in tools/launcher/src/update_sig.rs "
            f"(this key's public half is {pub.hex()}): refusing to publish a manifest no launcher verifies"
        )
    return pub


def sign_manifest(dist, key_pem):
    """Sign the manifest bytes with the PEM Ed25519 key -> afterglow-manifest.json.sig (base64, one line).

    The key goes through a 0600 temp file, is never printed, and is unlinked even on failure.
    """
    if not key_pem.strip():
        raise SystemExit("UPDATE_SIGNING_KEY is empty: refusing to publish an unsigned manifest")
    openssl = require_openssl()
    manifest = os.path.join(dist, "afterglow-manifest.json")
    key_path = sig_path = None
    try:
        fd, key_path = tempfile.mkstemp(prefix="afterglow-signing-", suffix=".pem")
        os.fchmod(fd, 0o600)
        with os.fdopen(fd, "w", encoding="ascii", newline="\n") as fh:
            fh.write(key_pem if key_pem.endswith("\n") else key_pem + "\n")
        fd, sig_path = tempfile.mkstemp(prefix="afterglow-sig-", suffix=".bin")
        os.close(fd)
        r = subprocess.run(
            [openssl, "pkeyutl", "-sign", "-rawin", "-inkey", key_path, "-in", manifest, "-out", sig_path],
            capture_output=True, text=True,
        )
        if r.returncode:
            raise SystemExit(f"signing afterglow-manifest.json failed: {r.stderr.strip() or r.stdout.strip()}")
        with open(sig_path, "rb") as fh:
            sig = fh.read()
        if len(sig) != 64:
            raise SystemExit(f"openssl produced a {len(sig)}-byte signature, expected 64")
        out = os.path.join(dist, MANIFEST_SIG)
        with open(out, "w", encoding="ascii", newline="\n") as fh:
            fh.write(base64.b64encode(sig).decode("ascii") + "\n")
        return out
    finally:
        for tmp in (key_path, sig_path):
            if tmp and os.path.exists(tmp):
                os.unlink(tmp)


def commit_time_of(repo_dir, commit):
    """Unix seconds of the release commit (`git log -1 --format=%ct`), read from the commit itself."""
    r = subprocess.run(
        ["git", "-C", repo_dir, "log", "-1", "--format=%ct", commit], capture_output=True, text=True,
    )
    out = r.stdout.strip()
    if r.returncode or not out.isdigit():
        raise SystemExit(f"cannot read the commit time of {commit} in {repo_dir}: {r.stderr.strip() or out!r}")
    return int(out)


def prepare_dist(dist, version, channel, commit, published, prerelease, commit_time, signing_key):
    names, appimage, windows = expected_names(version)
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", version) or ".." in version:
        raise SystemExit(f"invalid version {version!r}")
    if not re.fullmatch(r"[0-9a-f]{40}", commit):
        raise SystemExit(f"commit must be a 40-hex SHA, got {commit!r}")
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z", published):
        raise SystemExit(f"published must be ISO8601 UTC (YYYY-MM-DDTHH:MM:SSZ), got {published!r}")
    if channel not in ("stable", "prerelease"):
        raise SystemExit(f"channel must be stable or prerelease, got {channel!r}")
    if not isinstance(commit_time, int) or isinstance(commit_time, bool) or commit_time <= 0:
        raise SystemExit(f"commit_time must be positive unix seconds, got {commit_time!r}")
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
        "commit_time": commit_time,
        "assets": {
            "linux-x86_64-appimage": {"name": appimage, "sha256": linux_hex},
            "windows-x86_64": {"name": windows, "sha256": win_hex},
        },
    }
    with open(os.path.join(dist, "afterglow-manifest.json"), "w", encoding="utf-8", newline="\n") as fh:
        json.dump(manifest, fh, indent=2)
        fh.write("\n")
    sign_manifest(dist, signing_key)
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
                        "RELEASE_TOKEN to a PAT with repo write, or grant the job token write under Authorized Integrations.")
            raise SystemExit(f"Forgejo API {method} {url} -> HTTP {e.code}: {body}{hint}")
        except urllib.error.URLError as e:
            raise SystemExit(f"Forgejo API {method} {url} failed: {e}")


def multipart_file(path, field="attachment"):
    name = os.path.basename(path)
    boundary = "----afterglow" + hashlib.sha256((name + str(os.getpid())).encode()).hexdigest()[:24]
    with open(path, "rb") as f:
        file_data = f.read()
    head = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"{field}\"; filename=\"{name}\"\r\n"
            f"Content-Type: application/octet-stream\r\n\r\n").encode()
    tail = f"\r\n--{boundary}--\r\n".encode()
    return head + file_data + tail, "multipart/form-data; boundary=" + boundary


LEGACY_TAG = "prerelease"


def is_prerelease_version_tag(tag):
    """The contract's v*-* prerelease tag shape (v0.3.6-ccfe35d; plain vX.Y.Z is stable)."""
    return isinstance(tag, str) and tag.startswith("v") and "-" in tag[1:]


def _created_key(rel):
    raw = str(rel.get("created_at") or rel.get("published_at") or "")
    try:
        dt = datetime.datetime.fromisoformat(raw.replace("Z", "+00:00"))
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=datetime.timezone.utc)
    except ValueError:
        dt = datetime.datetime.min.replace(tzinfo=datetime.timezone.utc)
    return (dt, int(rel.get("id") or 0))


def select_pruned(releases, keep, current_id=None, current_tag=None, protected_tags=()):
    """Releases to delete, oldest first then the legacy `prerelease` release.

    Only prerelease-flagged v*-* releases beyond the newest `keep` are selected (the just-published
    release counts as newest), plus any release tagged `prerelease`; stable releases never are.
    Releases whose tag is in protected_tags (the release pin) are never selected.
    """
    if keep < 1:
        raise ValueError(f"keep must be at least 1, got {keep}")
    protected = set(protected_tags or ())
    legacy = []
    prereleases = []
    for rel in releases:
        tag = rel.get("tag_name")
        if tag == LEGACY_TAG:
            legacy.append(rel)
        elif rel.get("prerelease") is True and is_prerelease_version_tag(tag):
            prereleases.append(rel)
    prereleases.sort(key=_created_key, reverse=True)

    def is_current(rel):
        return ((current_id is not None and rel.get("id") == current_id) or
                (current_tag is not None and rel.get("tag_name") == current_tag))

    ordered = [r for r in prereleases if is_current(r)] + [r for r in prereleases if not is_current(r)]
    doomed = [r for r in reversed(ordered[keep:]) if r.get("tag_name") not in protected]
    return doomed + legacy


def _parse_pin(text, label):
    """Tags named by a release-pin JSON document; malformed input raises instead of pruning blindly."""
    try:
        pin = json.loads(text)
    except ValueError as e:
        raise SystemExit(f"{label} is not valid JSON: {e}")
    if not isinstance(pin, dict):
        raise SystemExit(f"{label} must be a JSON object")
    tags = set()
    for slot in ("prerelease", "stable"):
        entry = pin.get(slot)
        if entry is None and slot == "stable":
            continue
        if not isinstance(entry, dict):
            raise SystemExit(f"{label}: {slot} must be an object or null (got {entry!r})")
        tag = entry.get("tag")
        if not isinstance(tag, str) or not tag:
            raise SystemExit(f"{label}: {slot} has no tag string")
        tags.add(tag)
    return tags


def _git(repo_dir, *args):
    r = subprocess.run(["git", "-C", repo_dir, *args], capture_output=True, text=True)
    return r.returncode, r.stdout


def pinned_tags(repo_dir):
    """Tags named in the release pin in the checkout and on origin/main; retention must never delete one.

    A missing pin file or origin/main is skipped; malformed JSON raises.
    """
    tags = set()
    path = os.path.join(repo_dir, "packaging", "nix", "release-pin.json")
    try:
        with open(path, encoding="utf-8") as fh:
            tags |= _parse_pin(fh.read(), path)
    except FileNotFoundError:
        pass
    except OSError as e:
        raise SystemExit(f"cannot read {path}: {e}")
    # a tag's flake.lock can pin the older release it was cut from, so protect origin/main's pin too
    ref = "origin/main:packaging/nix/release-pin.json"
    if _git(repo_dir, "rev-parse", "--verify", "--quiet", "origin/main")[0] == 0 and \
            _git(repo_dir, "cat-file", "-e", ref)[0] == 0:
        rc, out = _git(repo_dir, "show", ref)
        if rc == 0:
            tags |= _parse_pin(out, ref)
    return tags


def list_releases(api, per_page=50):
    """All releases across pages; Forgejo clamps the page size, so stop on an empty page."""
    releases = []
    page = 1
    while page <= 200:
        st, batch = api.call("GET", f"/releases?page={page}&limit={per_page}")
        if st != 200 or not isinstance(batch, list):
            raise SystemExit(f"list releases failed: HTTP {st}: {batch}")
        if not batch:
            return releases
        releases.extend(batch)
        page += 1
    raise SystemExit("list releases: runaway pagination")


def delete_tag(api, tag):
    """Delete a git tag; 404 means it is already gone."""
    st, body = api.call("DELETE", "/tags/" + urllib.parse.quote(tag, safe=""))
    if st not in (200, 204, 404):
        raise SystemExit(f"delete tag {tag!r} failed: HTTP {st}: {body}")
    return st != 404


def prune(api, keep, current_id=None, current_tag=None, protected_tags=()):
    """Delete old prerelease releases and their tags (never pinned ones), plus the legacy `prerelease` release and tag."""
    releases = list_releases(api)
    doomed = select_pruned(releases, keep, current_id=current_id, current_tag=current_tag, protected_tags=protected_tags)
    attempted_tags = set()
    for rel in doomed:
        rid = rel.get("id")
        tag = rel.get("tag_name")
        st, body = api.call("DELETE", f"/releases/{rid}")
        if st not in (200, 204, 404):
            raise SystemExit(f"delete release {rid} ({tag}) failed: HTTP {st}: {body}")
        if tag and tag not in attempted_tags:
            attempted_tags.add(tag)
            delete_tag(api, tag)
        print(f"pruned release {rid} for tag {tag}")
    if LEGACY_TAG not in attempted_tags:
        delete_tag(api, LEGACY_TAG)
    print(f"retention: kept the newest {keep} prerelease release(s), deleted {len(doomed)} release(s)")
    return len(doomed)


def upload_file(api, release_id, path, filename):
    body, ctype = multipart_file(path)
    q = urllib.parse.urlencode({"name": filename})
    st, obj = api.call("POST", f"/releases/{release_id}/assets?{q}", raw=body, content_type=ctype)
    if st not in (200, 201):
        raise SystemExit(f"upload {filename} returned HTTP {st}: {obj}")


def publish(api, dist, tag, commit, version, prerelease, release_body=None):
    status, rel = api.call("GET", "/releases/tags/" + urllib.parse.quote(tag, safe=""))
    data = {
        # stable vX.Y.Z keeps "Afterglow v0.3.6"; a prerelease is "Afterglow <base>-<sha7>" (no leading v)
        "name": "Afterglow " + (version if prerelease else tag),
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
    return release_id


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--dist", required=True)
    p.add_argument("--tag", required=True)
    p.add_argument("--version", required=True)
    p.add_argument("--channel", required=True, choices=("stable", "prerelease"))
    p.add_argument("--commit", required=True)
    p.add_argument("--published", default=datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"))
    p.add_argument("--keep", type=int, default=10,
                   help="keep the newest N prerelease releases (v*-*) and delete older ones with their tags (default: 10)")
    p.add_argument("--repo-dir", default=".")
    p.add_argument("--commit-time", type=int, default=None,
                   help="unix seconds of the release commit (default: git log -1 --format=%%ct <commit>)")
    p.add_argument("--release-body", default=None)
    a = p.parse_args()
    token = os.environ.get("FORGEJO_TOKEN", "")
    server = os.environ.get("FORGEJO_SERVER_URL", "").rstrip("/")
    repo = os.environ.get("FORGEJO_REPOSITORY", "")
    signing_key = os.environ.get("UPDATE_SIGNING_KEY", "")
    if not token or not server or not repo:
        raise SystemExit("set FORGEJO_TOKEN, FORGEJO_SERVER_URL and FORGEJO_REPOSITORY")
    if not signing_key.strip():
        raise SystemExit("set UPDATE_SIGNING_KEY to the Ed25519 private key (PEM) that signs afterglow-manifest.json")
    openssl = require_openssl()
    check_signing_key(openssl, signing_key, a.repo_dir)
    prerelease = a.channel == "prerelease"
    commit_time = a.commit_time if a.commit_time is not None else commit_time_of(a.repo_dir, a.commit)
    if a.keep < 1:
        raise SystemExit(f"--keep must be at least 1, got {a.keep}")
    names = prepare_dist(a.dist, a.version, a.channel, a.commit, a.published, prerelease, commit_time, signing_key)
    api = Api(server, repo, token)
    # creating a release with target_commitish also creates its tag on that commit; existing tags never move
    release_id = publish(api, a.dist, a.tag, a.commit, a.version, prerelease, a.release_body)
    prune(api, a.keep, current_id=release_id, current_tag=a.tag, protected_tags=pinned_tags(a.repo_dir))
    manifest = json.load(open(os.path.join(a.dist, "afterglow-manifest.json"), encoding="utf-8"))
    assert set(manifest) == {"version", "channel", "commit", "published", "commit_time", "assets"}
    assert isinstance(manifest["commit_time"], int) and manifest["commit_time"] > 0
    assert set(manifest["assets"]) == set(ASSET_KEYS)
    assert len(names) == 6
    print("manifest:", json.dumps(manifest, separators=(",", ":")))


if __name__ == "__main__":
    main()
