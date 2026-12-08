"""Build a stand-in --src folder whose front door and stub files equal the live ones of 2026-12-05 (local copies only).

    python -I make_live_fd.py [--out DIR]

Sources (read with `git show`, nothing written there; nothing is fetched from the server):
  - stub + frontdoor.py + response_schemas.json: local worktree C:/dusk/wt/fdnotice at 322d888 = the dusk-vps chain
    head the last stub install used (frontdoor-2026-12-01 -> lobbyfix d1b8a60 -> rejoin2 447184e -> rejoin3 7a044a0
    -> fdnotice a975eff -> upcsid 322d888, live 2026-12-02 13:43 UTC). No later bundle touches npln_stub.py or
    frontdoor.py.
  - every other dusk_server module: C:/dusk/wt/duopick/server at 3d4db29 = the untouched live copies of 2026-12-04
    (9dabb0e / 76b1be9 / 9dab851) + DUOPICK, live since 2026-12-05 00:09 UTC.
The output holds server code only (no keys, no addresses, no game data). It is a stand-in input, never a repo file.
Each file's sha256 goes to SOURCES.txt; the run refuses if a source commit is missing or a file is empty.
"""
import argparse
import hashlib
import os
import subprocess
import sys

FD_REPO, FD_COMMIT = "C:/dusk/wt/fdnotice", "322d888"
DP_REPO, DP_COMMIT = "C:/dusk/wt/duopick/server", "3d4db29"
FROM_FD = {
    "npln_server": ["make_pki.py", "npln_accounts.py", "npln_dashboard.py", "npln_stub.py"],
    "dusk_server": ["frontdoor.py", "response_schemas.json"],
}
FROM_DP = ["beta_access.py", "chat_admin.py", "chat_notice.py", "duo_queue.py", "frontend_api.py", "ladder.py",
           "party.py", "referrals.py", "relay_links.py", "server_notice.py"]
DEFAULT_OUT = "C:/dusk/afterglow-work-h3/live-fd-2026-12-05"


def show(repo, commit, path):
    r = subprocess.run(["git", "-C", repo, "show", "%s:%s" % (commit, path)], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise SystemExit("make_live_fd: %s:%s not readable in %s" % (commit, path, repo))
    return r.stdout


def full(repo, commit):
    r = subprocess.run(["git", "-C", repo, "rev-parse", commit], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("make_live_fd: commit %s not in %s" % (commit, repo))
    return r.stdout.strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=DEFAULT_OUT)
    a = ap.parse_args()
    rows = []
    plan = [(sub, name, FD_REPO, FD_COMMIT, "server/%s/%s" % (sub, name)) for sub, names in FROM_FD.items()
            for name in names]
    plan += [("dusk_server", name, DP_REPO, DP_COMMIT, name) for name in FROM_DP]
    commits = {FD_COMMIT: full(FD_REPO, FD_COMMIT), DP_COMMIT: full(DP_REPO, DP_COMMIT)}
    for sub in ("dusk_server", "npln_server"):
        os.makedirs(os.path.join(a.out, sub), exist_ok=True)
    for sub, name, repo, commit, path in plan:
        data = show(repo, commit, path)
        dst = os.path.join(a.out, sub, name)
        with open(dst, "wb") as f:
            f.write(data)
        rows.append("%s  %s/%s  <- %s %s" % (hashlib.sha256(data).hexdigest(), sub, name, commit, path))
    with open(os.path.join(a.out, "SOURCES.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("Live-equivalent front door + stub for the stand-in (made by make_live_fd.py; local copies only)\n")
        f.write("stub / frontdoor.py: dusk-vps chain %s (worktree fdnotice)\n" % commits[FD_COMMIT])
        f.write("other dusk_server modules: %s (worktree duopick/server; live 2026-12-05 00:09 UTC)\n" % commits[DP_COMMIT])
        f.write("\n".join(rows) + "\n")
    print("make_live_fd: %d files -> %s" % (len(rows), a.out))
    for r in rows:
        print("  " + r)


if __name__ == "__main__":
    sys.exit(main())
