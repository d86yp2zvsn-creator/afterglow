"""The hand-off rule's cost in HOS_HANDOFF_STATS / HOS_MUTEX_TRACE (host/nn_os_sync.c) without the game: builds
tests/win/handoff_barred_test.c with host/nn_os_sync.c against a lift's headers (its sa\\gen) and runs its scene (a
thread refused a free mutex owed to a slow woken waiter) under each switch set, with what each must show:
the wait counted as barred only with HOS_HANDOFF_STATS=1 and the rule on; HOS_MUTEX_TRACE lines naming "nobody (free,
owed to a woken waiter)" and the refusal. Nothing is written outside a temporary folder, which is deleted at the end.

  tests\\win\\handoff_barred.cmd [--work <folder>]
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

SWITCHES = ("HOS_HANDOFF_STATS", "HOS_MUTEX_TRACE", "HOS_NO_HANDOFF", "HOS_PROFILE", "HOS_PARALLEL", "HOS_SPIN_US")
# (switches, C's waits counted as barred, trace lines: off / on / barred = C's refusal named)
CASES = [
    ({"HOS_HANDOFF_STATS": "1", "HOS_MUTEX_TRACE": "5"}, 1, "barred"),
    ({"HOS_HANDOFF_STATS": "1"}, 1, "off"),
    ({"HOS_HANDOFF_STATS": "1", "HOS_MUTEX_TRACE": "5", "HOS_NO_HANDOFF": "1"}, 0, "on"),
    ({"HOS_MUTEX_TRACE": "5"}, 0, "barred"),
    ({}, 0, "off"),
]
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen: the headers)")
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    p.add_argument("--repeat", type=int, default=3, help="runs of each switch set (the scene is timed)")
    args = p.parse_args()
    gen = os.path.join(args.work, "sa", "gen")
    if not os.path.exists(os.path.join(gen, "a64_suyu.h")):
        raise SystemExit("no lift's a64.h / a64_suyu.h in %s: pass --work <a lift's work folder>" % gen)
    out = tempfile.mkdtemp(prefix="handoff_barred_")
    try:
        exe = os.path.join(out, "handoff_barred_test.exe")
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                "-I" + gen, "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "handoff_barred_test.c"),
                                                os.path.join(REPO, "host", "nn_os_sync.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        for switches, barred, trace in CASES:
            e = {k: v for k, v in os.environ.items() if k.upper() not in SWITCHES}
            e["HOS_MUTEX_FAST"] = "0"   # (the hand-off rule is the host mutexes')
            e.update(switches)
            name = " ".join("%s=%s" % kv for kv in switches.items()) or "(no switches)"
            for i in range(args.repeat):
                r = subprocess.run([exe, str(barred), trace], cwd=out, env=e, capture_output=True, text=True,
                                   encoding="utf-8", errors="replace", timeout=60,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
                if i == 0 or r.returncode:
                    print("== %s (run %d)" % (name, i + 1))
                    print(r.stdout.rstrip())
                expect("%s, run %d" % (name, i + 1), r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("hand-off barred waits: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
