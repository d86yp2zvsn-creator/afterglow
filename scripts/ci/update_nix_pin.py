#!/usr/bin/env python3
"""Generate packaging/nix/release-pin.json from a published Forgejo release.

Fetches the release, its signed afterglow-manifest.json and the .sha256 asset,
requires the two SHA-256 values to agree, and stores the AppImage URL plus that
hash for the flake's fetchurl. Only the requested slot changes; the other slot
is preserved. The manifest signature is not checked here: the hash lands in a
reviewed commit and the launcher verifies the signature before an update.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.request

DEFAULT_SERVER = "https://git.duskbluds.com"
DEFAULT_REPOSITORY = "Afterglow/afterglow"
PIN_PATH = os.path.join("packaging", "nix", "release-pin.json")
SLOTS = ("prerelease", "stable")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
HEX40 = re.compile(r"^[0-9a-f]{40}$")
PUBLISHED = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
TAG_RE = re.compile(r"^v(\d+\.\d+\.\d+)(?:-[0-9a-f]{7})?$")


def appimage_name(version):
    return f"afterglow-{version}-linux-x86_64.AppImage"


def download_url(server, repository, tag, name):
    return f"{server.rstrip('/')}/{repository}/releases/download/{tag}/{name}"


def tag_matches_channel(tag, channel):
    """True when the tag shape (vX.Y.Z or vX.Y.Z-<sha7>) belongs to the channel."""
    if not TAG_RE.match(tag or ""):
        return False
    return ("-" in tag[1:]) == (channel == "prerelease")


def http_bytes(url, timeout=60):
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return r.read()


def http_json(url, timeout=60):
    req = urllib.request.Request(url, headers={"Accept": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def api_base(server, repository):
    return f"{server.rstrip('/')}/api/v1/repos/{repository}"


def release_by_tag(server, repository, tag):
    return http_json(f"{api_base(server, repository)}/releases/tags/{tag}")


def newest_release(server, repository, channel):
    """The newest published release whose tag shape matches channel."""
    releases = http_json(f"{api_base(server, repository)}/releases?limit=50")
    picked = [r for r in releases
              if not r.get("draft")
              and bool(r.get("prerelease")) == (channel == "prerelease")
              and tag_matches_channel(r.get("tag_name"), channel)]
    if not picked:
        raise ValueError(f"no published {channel} release found")
    picked.sort(key=lambda r: (str(r.get("created_at") or ""), int(r.get("id") or 0)))
    return picked[-1]


def asset_url(release, name):
    for asset in release.get("assets") or []:
        if asset.get("name") == name:
            url = asset.get("browser_download_url") or asset.get("download_url")
            if url:
                return url
    raise ValueError(f"release {release.get('tag_name')} has no asset {name}")


def entry_from(server, repository, release, manifest, sha256_asset, slot):
    """One pin slot from a release, its manifest and the .sha256 asset text."""
    if slot not in SLOTS:
        raise ValueError(f"slot must be one of {SLOTS}: {slot!r}")
    tag = release.get("tag_name") or ""
    if not TAG_RE.match(tag):
        raise ValueError(f"tag is not vX.Y.Z or vX.Y.Z-<sha7>: {tag!r}")
    if not tag_matches_channel(tag, slot):
        raise ValueError(f"tag {tag!r} does not belong to the {slot} slot")
    version = tag[1:]
    name = appimage_name(version)
    url = download_url(server, repository, tag, name)
    asset = asset_url(release, name)
    if asset != url:
        raise ValueError(f"{name} download URL is {asset}, expected {url}")
    if manifest.get("version") != version:
        raise ValueError(f"manifest version {manifest.get('version')!r} does not match tag {tag!r}")
    if manifest.get("channel") != slot:
        raise ValueError(f"manifest channel {manifest.get('channel')!r} does not match slot {slot!r}")
    commit = str(manifest.get("commit") or "")
    if not HEX40.match(commit):
        raise ValueError(f"manifest commit is not 40 lowercase hex: {commit!r}")
    published = str(manifest.get("published") or "")
    if not PUBLISHED.match(published):
        raise ValueError(f"manifest published is not ISO-8601 UTC: {published!r}")
    image = (manifest.get("assets") or {}).get("linux-x86_64-appimage") or {}
    if image.get("name") != name:
        raise ValueError(f"manifest asset name {image.get('name')!r} is not {name!r}")
    fields = str(sha256_asset or "").split()
    hex_asset = fields[0] if fields else ""
    hex_manifest = str(image.get("sha256") or "")
    if not HEX64.match(hex_manifest):
        raise ValueError(f"manifest sha256 is not 64 lowercase hex: {hex_manifest!r}")
    if not HEX64.match(hex_asset):
        raise ValueError(f".sha256 asset does not start with a 64-hex digest: {hex_asset!r}")
    if len(fields) > 1 and fields[1] != name:
        raise ValueError(f".sha256 asset names {fields[1]!r}, expected {name!r}")
    if hex_manifest != hex_asset:
        raise ValueError(f"sha256 mismatch: manifest {hex_manifest} vs asset {hex_asset}")
    return {
        "version": version,
        "tag": tag,
        "channel": slot,
        "commit": commit,
        "published": published,
        "appimage": {"url": url, "sha256": hex_manifest},
    }


def validate_entry(entry, slot):
    if not isinstance(entry, dict):
        raise ValueError(f"{slot} must be an object or null")
    if entry.get("channel") != slot:
        raise ValueError(f"{slot}.channel must be {slot!r}")
    version = entry.get("version")
    if not isinstance(version, str) or not version:
        raise ValueError(f"{slot}.version must be a non-empty string")
    if entry.get("tag") != "v" + version:
        raise ValueError(f"{slot}.tag must be v<version>: {entry.get('tag')!r}")
    if not tag_matches_channel("v" + version, slot):
        raise ValueError(f"{slot}.version {version!r} does not belong to this slot")
    if not HEX40.match(str(entry.get("commit") or "")):
        raise ValueError(f"{slot}.commit must be 40 lowercase hex")
    if not PUBLISHED.match(str(entry.get("published") or "")):
        raise ValueError(f"{slot}.published must be ISO-8601 UTC")
    image = entry.get("appimage")
    if not isinstance(image, dict):
        raise ValueError(f"{slot}.appimage must be an object")
    url = image.get("url")
    if not isinstance(url, str) or not url.startswith(("http://", "https://")):
        raise ValueError(f"{slot}.appimage.url must be an http(s) URL")
    if url.rsplit("/", 1)[-1] != appimage_name(version):
        raise ValueError(f"{slot}.appimage.url must end with {appimage_name(version)}")
    if f"/releases/download/v{version}/" not in url:
        raise ValueError(f"{slot}.appimage.url must contain /releases/download/v{version}/")
    if not HEX64.match(str(image.get("sha256") or "")):
        raise ValueError(f"{slot}.appimage.sha256 must be 64 lowercase hex")


def validate_pin(pin):
    """Check the whole file; raises ValueError on the first problem."""
    if not isinstance(pin, dict) or "prerelease" not in pin or "stable" not in pin:
        raise ValueError("pin must be an object with prerelease and stable")
    if pin.get("prerelease") is None:
        raise ValueError("prerelease must be set")
    for slot in SLOTS:
        entry = pin.get(slot)
        if entry is not None:
            validate_entry(entry, slot)


def load_pin(path):
    if not os.path.exists(path):
        return {"prerelease": None, "stable": None}
    with open(path, encoding="utf-8") as fh:
        return json.load(fh)


def update_slot(pin, slot, entry):
    """Set one slot, keep the other, and normalise the top-level key order."""
    if slot not in SLOTS:
        raise ValueError(f"slot must be one of {SLOTS}: {slot!r}")
    out = {"prerelease": pin.get("prerelease"), "stable": pin.get("stable")}
    out[slot] = entry
    return out


def git_is_ancestor(old_commit, new_commit):
    return subprocess.run(
        ["git", "merge-base", "--is-ancestor", old_commit, new_commit],
        capture_output=True,
    ).returncode == 0


def should_replace(old, new, is_ancestor=git_is_ancestor):
    """Return (replace, reason); keep a newer pin by ancestry or publish time."""
    if new == old:
        return False, "already up to date"
    for slot in SLOTS:
        cur, gen = old.get(slot), new.get(slot)
        if gen == cur:
            continue
        if not isinstance(gen, dict):
            return False, f"would clear the {slot} slot"
        if isinstance(cur, dict):
            cc, gc = cur.get("commit", ""), gen.get("commit", "")
            if cc and gc and cc != gc and is_ancestor(gc, cc):
                return False, f"keeps {slot} {cur.get('tag')}, descendant of {gen.get('tag')}"
            if str(cur.get("published", "")) > str(gen.get("published", "")):
                return False, f"keeps {slot} {cur.get('tag')}, newer than {gen.get('tag')}"
    return True, ""


def render(pin):
    validate_pin(pin)
    return json.dumps(pin, indent=2) + "\n"


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = p.add_mutually_exclusive_group(required=True)
    src.add_argument("--tag", help="release tag, e.g. v0.0.0-8c1dc34")
    src.add_argument("--channel", choices=SLOTS, help="newest published release on this channel")
    p.add_argument("--server-url", default=os.environ.get("FORGEJO_SERVER_URL") or DEFAULT_SERVER)
    p.add_argument("--repository", default=os.environ.get("FORGEJO_REPOSITORY") or DEFAULT_REPOSITORY)
    p.add_argument("--pin-file", default=PIN_PATH)
    p.add_argument("--dry-run", action="store_true", help="print the file instead of writing it")
    p.add_argument("--check", action="store_true", help="exit 1 when the file is out of date")
    p.add_argument("--skip-older", action="store_true", help="leave the file untouched when unchanged or older")
    a = p.parse_args(argv)

    try:
        if a.channel:
            release, slot = newest_release(a.server_url, a.repository, a.channel), a.channel
        else:
            release = release_by_tag(a.server_url, a.repository, a.tag)
            slot = "prerelease" if tag_matches_channel(release.get("tag_name"), "prerelease") else "stable"
        tag = release.get("tag_name") or ""
        manifest = json.loads(http_bytes(asset_url(release, "afterglow-manifest.json")).decode("utf-8"))
        sha256_asset = http_bytes(asset_url(release, appimage_name(tag[1:]) + ".sha256")).decode("utf-8")
        entry = entry_from(a.server_url, a.repository, release, manifest, sha256_asset, slot)
        old_pin = load_pin(a.pin_file)
        new_pin = update_slot(old_pin, slot, entry)
        text = render(new_pin)
    except (ValueError, OSError, urllib.error.URLError) as e:
        print(f"update_nix_pin: {e}", file=sys.stderr)
        return 1

    if a.dry_run:
        sys.stdout.write(text)
        return 0
    if a.check:
        current = ""
        if os.path.exists(a.pin_file):
            with open(a.pin_file, encoding="utf-8") as fh:
                current = fh.read()
        if current != text:
            print(f"update_nix_pin: {a.pin_file} is out of date for {tag}", file=sys.stderr)
            return 1
        return 0
    if a.skip_older:
        ok, reason = should_replace(old_pin, new_pin)
        if not ok:
            print(f"update_nix_pin: skipped ({reason})", file=sys.stderr)
            return 0
    os.makedirs(os.path.dirname(a.pin_file) or ".", exist_ok=True)
    with open(a.pin_file, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    print(f"update_nix_pin: {a.pin_file}: {slot} {entry['version']} ({entry['appimage']['sha256']})", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
