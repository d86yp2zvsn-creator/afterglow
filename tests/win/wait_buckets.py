"""HOS_WAIT_BUCKETS (host/hos_svc.c) without the game: builds tests/win/wait_buckets_test.c with host/hos_svc.c and
the host stubs, then runs the multi-key/priority/timeout scene with the buckets off and on. Nothing is written outside
a temporary folder.

  tests\\win\\wait_buckets.cmd [--work <folder>] [--keep]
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
    args = p.parse_args()
    gen = os.path.join(args.work, "sa", "gen")
    if not os.path.exists(os.path.join(gen, "a64_suyu.h")):
        raise SystemExit("no lift's a64.h / a64_suyu.h in %s: pass --work <a lift's work folder>" % gen)
    out = tempfile.mkdtemp(prefix="wait_buckets_")
    try:
        exe = os.path.join(out, "wait_buckets_test.exe")
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-w",
                                                "-I" + gen, "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "wait_buckets_test.c"),
                                                os.path.join(HERE, "wait_buckets_stubs.c"),
                                                os.path.join(REPO, "host", "hos_svc.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        for knob in ("0", "1"):
            e = {k: v for k, v in os.environ.items() if k.upper() != "HOS_WAIT_BUCKETS"}
            r = subprocess.run([exe, knob], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8",
                               errors="replace", timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
            print("== HOS_WAIT_BUCKETS=%s" % knob)
            print(r.stdout.rstrip())
            expect("HOS_WAIT_BUCKETS=%s: the test exe passed" % knob, r.returncode == 0,
                   "exit %d %s" % (r.returncode, r.stderr[-800:]))
            expect("HOS_WAIT_BUCKETS=%s: %s" % (knob, "the bucket line is logged once" if knob == "1" else "no bucket line"),
                   r.stdout.count("per-key waiter buckets") == (1 if knob == "1" else 0))
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("wait buckets: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
