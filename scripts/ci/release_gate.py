#!/usr/bin/env python3
"""Decide whether a release workflow run publishes, and compute its one version string.

A push to main skips the build only when every changed file is release-neutral:
*.md, docs/**, tests/**, .forgejo/workflows/ci.yml or packaging/{arch,fedora,deb,fhs,common}/**.
Stable vX.Y.Z tags, workflow_dispatch, a missing/all-zero `before` and a failed diff always release;
prerelease vX.Y.Z-<sha7> tags skip because main already published them.
Prerelease version = <base>-<sha7>; base is the newest stable vX.Y.Z tag with its patch
bumped, or tools/launcher/Cargo.toml's version when that is higher (or no stable tag exists).
"""
import argparse
import os
import re
import subprocess
import sys

# Release-neutral paths (fnmatch-style patterns, matched relative to the repo root).
# *.md is every markdown file anywhere, including the root README.md and THIRD_PARTY_NOTICES.md.
NEUTRAL_MD_SUFFIX = ".md"
NEUTRAL_PREFIXES = (
    "docs/",
    "tests/",
    "packaging/arch/",
    "packaging/fedora/",
    "packaging/deb/",
    "packaging/fhs/",
    "packaging/common/",
    "packaging/nix/",
)
NEUTRAL_FILES = (".forgejo/workflows/ci.yml",)

STABLE_TAG_RE = re.compile(r"^v(\d+)\.(\d+)\.(\d+)$")
PRERELEASE_TAG_RE = re.compile(r"^v(\d+)\.(\d+)\.(\d+)-[0-9a-f]{7}$")
SEMVER_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)$")
CARGO_VERSION_RE = re.compile(r'^\s*version\s*=\s*"([^"]+)"', re.MULTILINE)
ZERO_SHA = "0000000000000000000000000000000000000000"


def is_release_neutral(path):
    """True when changing only this path never changes any release asset."""
    if path.endswith(NEUTRAL_MD_SUFFIX):
        return True
    if path.startswith(NEUTRAL_PREFIXES):
        return True
    return path in NEUTRAL_FILES


def needs_release(changed):
    """True when at least one changed path is not release-neutral."""
    return any(not is_release_neutral(p) for p in changed)


def parse_semver(text, what):
    m = SEMVER_RE.match(str(text).strip())
    if not m:
        raise ValueError(f"{what} is not X.Y.Z: {text!r}")
    return tuple(int(x) for x in m.groups())


def parse_cargo_version(text):
    """The first `version = "..."` in tools/launcher/Cargo.toml (its [package] version)."""
    m = CARGO_VERSION_RE.search(text)
    if not m:
        raise ValueError('tools/launcher/Cargo.toml has no `version = "..."` line')
    version = m.group(1)
    parse_semver(version, "tools/launcher/Cargo.toml version")
    return version


def stable_tags(tags):
    """The stable vX.Y.Z tags as (tuple, tag) pairs; prerelease tags like v0.3.7-abc are ignored."""
    out = []
    for tag in tags:
        m = STABLE_TAG_RE.match(tag)
        if m:
            out.append((tuple(int(x) for x in m.groups()), tag))
    return out


def compute_base(tags, cargo_version):
    """Patch-bump the newest stable tag (Cargo.toml wins if higher), or Cargo.toml when none exists."""
    cargo = parse_semver(cargo_version, "tools/launcher/Cargo.toml version")
    stable = stable_tags(tags)
    if not stable:
        return "%d.%d.%d" % cargo
    newest = max(v for v, _ in stable)
    bumped = (newest[0], newest[1], newest[2] + 1)
    chosen = max(bumped, cargo)
    return "%d.%d.%d" % chosen


def prerelease_version(base, sha):
    """<base>-<sha7>: the version string for every job's asset names, manifest and tag."""
    s = str(sha).strip().lower()
    if not re.fullmatch(r"[0-9a-f]{7,40}", s):
        raise ValueError(f"commit sha is not 7-40 hex characters: {sha!r}")
    return f"{base}-{s[:7]}"


def decide(event_name, ref, sha, before, changed, tags, cargo_version):
    """Pure release decision. changed is the list of changed paths, or None when the diff failed.

    Returns dict(release=bool, version, tag, channel, reason).
    """
    if ref.startswith("refs/tags/v"):
        tag = ref[len("refs/tags/"):]
        if STABLE_TAG_RE.match(tag):
            return {"release": True, "version": tag[1:], "tag": tag, "channel": "stable",
                    "reason": f"version tag {tag}"}
        if PRERELEASE_TAG_RE.match(tag):
            return {"release": False, "version": tag[1:], "tag": tag, "channel": "prerelease",
                    "reason": f"prerelease tag {tag} already published by main"}
        raise ValueError(f"tag {tag!r} is neither stable vX.Y.Z nor prerelease vX.Y.Z-<sha7>")

    if event_name == "workflow_dispatch":
        release, reason = True, "workflow_dispatch always releases"
    elif ref != "refs/heads/main":
        release, reason = True, f"{ref or 'no ref'} is not a main push"
    elif not before or before == ZERO_SHA or set(before) == {"0"}:
        release, reason = True, "missing or all-zero before commit"
    elif changed is None:
        release, reason = True, "diff failed"
    elif not changed:
        release, reason = True, "empty diff"
    elif needs_release(changed):
        release, reason = True, "changed files affect release assets"
    else:
        release, reason = False, "only release-neutral files changed"

    base = compute_base(tags, cargo_version)
    version = prerelease_version(base, sha)
    return {"release": release, "version": version, "tag": "v" + version,
            "channel": "prerelease", "reason": reason}


def _run_git(repo, *args):
    r = subprocess.run(["git", "-C", repo, *args], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(f"git {' '.join(args)} failed: {r.stderr.strip() or r.stdout.strip()}")
    return r.stdout


def list_tags(repo):
    return [t for t in _run_git(repo, "tag", "--list").splitlines() if t.strip()]


def read_cargo_version(repo):
    path = os.path.join(repo, "tools", "launcher", "Cargo.toml")
    with open(path, encoding="utf-8") as fh:
        return parse_cargo_version(fh.read())


def changed_paths(repo, before, after):
    """Paths between before..after (no rename detection, so both sides of a move are listed), or None if git fails."""
    try:
        r = subprocess.run(
            ["git", "-C", repo, "diff", "--name-only", "--no-renames", "-z", before, after],
            capture_output=True,
        )
    except OSError:
        return None
    if r.returncode:
        return None
    return [p.decode("utf-8", "replace") for p in r.stdout.split(b"\0") if p]


def commit_time(repo, sha):
    out = _run_git(repo, "log", "-1", "--format=%ct", sha).strip()
    if not out.isdigit():
        raise RuntimeError(f"cannot read the commit time of {sha}: {out!r}")
    return out


def evaluate(repo, event_name, ref, sha, before):
    """Collect the repo facts and return the workflow outputs as strings."""
    changed = None
    if event_name == "push" and ref == "refs/heads/main" and before and set(before) != {"0"}:
        changed = changed_paths(repo, before, sha)
    decision = decide(event_name, ref, sha, before, changed, list_tags(repo), read_cargo_version(repo))
    return {
        "release": "true" if decision["release"] else "false",
        "version": decision["version"],
        "tag": decision["tag"],
        "channel": decision["channel"],
        "commit_time": commit_time(repo, sha),
        "reason": decision["reason"],
    }


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--repo", default=".")
    a = p.parse_args(argv)
    event_name = os.environ.get("GITHUB_EVENT_NAME") or os.environ.get("EVENT_NAME", "")
    ref = os.environ.get("GITHUB_REF") or os.environ.get("REF", "")
    sha = os.environ.get("GITHUB_SHA") or os.environ.get("SHA", "")
    before = os.environ.get("EVENT_BEFORE", "")
    try:
        outputs = evaluate(a.repo, event_name, ref, sha, before)
    except (ValueError, RuntimeError, OSError) as e:
        print(f"release_gate: {e}", file=sys.stderr)
        return 1
    lines = [f"{k}={v}" for k, v in outputs.items()]
    print("\n".join(lines))
    out_path = os.environ.get("GITHUB_OUTPUT")
    if out_path:
        with open(out_path, "a", encoding="utf-8") as fh:
            fh.write("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
