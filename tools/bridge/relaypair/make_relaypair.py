"""The relay-pair source for the STAND-IN relay (H3; never installed anywhere, nothing pushed):
dusk-relay 582fec2 (stubend, live since 2026-12-04) + Host core b4cc7a1 (medalfix, live since 2026-12-03), both by
`git archive` from the local repos (read only), then patch_finish_exit.py (the opt-in `virtue finish exit [<s>]`).

    python -I make_relaypair.py --relay-repo <dusk-relay work copy> --core-repo <emulator repo> --out <folder>

Then <folder>/build_relaypair.cmd (or run_build.py for the peak working set) builds <folder>/build/dusk-relay.exe.
"""
import argparse
import os
import subprocess
import sys

RELAY, CORE = "582fec2", "b4cc7a1"
CORE_PATHS = ["src/dusk_server", "src/core/arm/dynarmic", "src/common"]
HERE = os.path.dirname(os.path.abspath(__file__))


def archive(repo, rev, paths, dst):
    os.makedirs(dst, exist_ok=True)
    git = subprocess.Popen(["git", "-C", repo, "archive", rev] + paths, stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", dst], stdin=git.stdout, check=True)
    if git.wait() != 0:
        sys.exit("make_relaypair: git archive %s failed in %s" % (rev, repo))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--relay-repo", required=True)
    ap.add_argument("--core-repo", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    if os.path.exists(os.path.join(out, "relay")) or os.path.exists(os.path.join(out, "core")):
        sys.exit("make_relaypair: %s already has relay/ or core/ - use an empty folder" % out)
    archive(a.relay_repo, RELAY, [], os.path.join(out, "relay"))
    archive(a.core_repo, CORE, CORE_PATHS, os.path.join(out, "core"))
    host = os.path.join(out, "core", "src", "core", "arm", "dynarmic", "dusk_host.cpp")
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "patch_finish_exit.py"), host], check=True)
    for name in ("build_relaypair.cmd", "run_build.py"):
        src, dst = os.path.join(HERE, name), os.path.join(out, name)
        if os.path.abspath(src) != os.path.abspath(dst):
            with open(src, "rb") as f, open(dst, "wb") as g:
                g.write(f.read())
    with open(os.path.join(out, "SOURCES.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("relay: dusk-relay %s (git archive)\ncore: %s %s (git archive of %s)\npatch: patch_finish_exit.py "
                "(`virtue finish exit [<s>]`, stand-in only)\n" % (RELAY, CORE, " ".join(CORE_PATHS), "the core repo"))
    print("relay-pair source in %s; build: %s" % (out, os.path.join(out, "build_relaypair.cmd")))


if __name__ == "__main__":
    main()
