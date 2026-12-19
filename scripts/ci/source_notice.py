#!/usr/bin/env python3
"""Write the plain-text SOURCE notice shipped beside LICENSE.

The notice identifies the exact commit of a release build and links to the
matching source archives on the repository server. Both the Windows bundle and
the Linux AppImage use this helper so their SOURCE files have identical text.
"""
import argparse
import os
import re
import subprocess
import sys
from urllib.parse import urlsplit, urlunsplit

DEFAULT_SOURCE_URL = "https://git.duskbluds.com/extremelysry/afterglow"
_SHA_RE = re.compile(r"^[0-9a-fA-F]{40}(?:[0-9a-fA-F]{24})?$")
_SCP_RE = re.compile(r"^(?:[^@/\s]+@)?([^:/\s]+):(.+)$")


class SourceNoticeError(ValueError):
    pass


def normalize_repo_url(raw):
    """Return a clean https base URL (no .git suffix, no credentials), or ''."""
    raw = (raw or "").strip()
    if not raw:
        return ""
    if "://" not in raw:
        m = _SCP_RE.match(raw)
        if not m:
            return ""
        raw = "https://%s/%s" % (m.group(1), m.group(2).lstrip("/"))
    parts = urlsplit(raw)
    if not parts.hostname:
        return ""
    scheme = parts.scheme.lower()
    if scheme not in ("http", "https"):
        scheme = "https"
    host = parts.hostname
    if ":" in host and not host.startswith("["):
        host = "[%s]" % host
    try:
        port = parts.port
    except ValueError:
        return ""
    netloc = host + (":%d" % port if port else "")
    path = parts.path.rstrip("/")
    if path.endswith(".git"):
        path = path[:-4].rstrip("/")
    if not path:
        return ""
    return urlunsplit((scheme, netloc, path, "", ""))


def normalize_sha(sha):
    value = (sha or "").strip().lower()
    if not _SHA_RE.match(value):
        raise SourceNoticeError("commit sha must be a full 40- or 64-character hex id (got %r)" % (sha,))
    return value


def _git(repo, *args):
    try:
        r = subprocess.run(["git", "-C", repo, *args], capture_output=True, text=True)
    except OSError:
        return ""
    return r.stdout.strip() if r.returncode == 0 else ""


def resolve_sha(repo, env=None):
    env = os.environ if env is None else env
    raw = (env.get("AFTERGLOW_GIT_COMMIT") or "").strip()
    if raw:
        return normalize_sha(raw)
    sha = _git(repo, "rev-parse", "HEAD")
    if not sha:
        raise SourceNoticeError("no commit sha: AFTERGLOW_GIT_COMMIT is unset and git rev-parse HEAD failed for %s" % repo)
    return normalize_sha(sha)


def resolve_repo_url(repo, env=None):
    env = os.environ if env is None else env
    raw = (env.get("AFTERGLOW_SOURCE_URL") or "").strip()
    if raw:
        url = normalize_repo_url(raw)
        if not url:
            raise SourceNoticeError("AFTERGLOW_SOURCE_URL is not a usable repository URL: %r" % raw)
        return url
    remote = _git(repo, "remote", "get-url", "origin")
    url = normalize_repo_url(remote)
    if url:
        return url
    return DEFAULT_SOURCE_URL


def resolve_tag(repo, env=None):
    env = os.environ if env is None else env
    raw = (env.get("AFTERGLOW_SOURCE_TAG") or "").strip()
    if raw:
        if any(ch in raw for ch in "\r\n"):
            raise SourceNoticeError("release tag contains a newline: %r" % raw)
        return raw
    return _git(repo, "describe", "--tags", "--exact-match", "HEAD")


def source_text(sha, url, tag=""):
    sha = normalize_sha(sha)
    url = normalize_repo_url(url)
    if not url:
        raise SourceNoticeError("repository URL is missing or unusable: %r" % (url,))
    tag = (tag or "").strip()
    if any(ch in tag for ch in "\r\n"):
        raise SourceNoticeError("release tag contains a newline: %r" % tag)
    tag_part = " (release tag %s)" % tag if tag else ""
    return (
        "The corresponding source of this build (GPL-3.0-or-later) is the commit %s%s.\n"
        "Download URLs:\n"
        "  %s/archive/%s.tar.gz\n"
        "  %s/archive/%s.zip\n"
    ) % (sha, tag_part, url, sha, url, sha)


def make_text(repo, env=None, sha=None, url=None, tag=None):
    env = os.environ if env is None else env
    commit = normalize_sha(sha) if sha is not None else resolve_sha(repo, env)
    base = normalize_repo_url(url) if url is not None else resolve_repo_url(repo, env)
    if not base:
        raise SourceNoticeError("repository URL is missing or unusable: %r" % (url,))
    tag_value = tag if tag is not None else resolve_tag(repo, env)
    return source_text(commit, base, tag_value)


def write_notice(out, repo, env=None, sha=None, url=None, tag=None):
    text = make_text(repo, env=env, sha=sha, url=url, tag=tag)
    parent = os.path.dirname(os.path.abspath(out))
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return text


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", default=".", help="git checkout holding the build (default: .)")
    p.add_argument("--out", help="write SOURCE here (default: stdout)")
    p.add_argument("--sha", help="override full commit sha")
    p.add_argument("--url", help="override repository base URL")
    p.add_argument("--tag", help="override release tag (default: env or exact HEAD tag)")
    a = p.parse_args(argv)
    try:
        text = make_text(a.repo, sha=a.sha, url=a.url, tag=a.tag)
    except (SourceNoticeError, OSError) as e:
        print("source_notice: %s" % e, file=sys.stderr)
        return 1
    if a.out:
        try:
            write_notice(a.out, a.repo, sha=a.sha, url=a.url, tag=a.tag)
        except (SourceNoticeError, OSError) as e:
            print("source_notice: %s" % e, file=sys.stderr)
            return 1
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
