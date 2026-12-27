"""HOS_LONG_WAITS (host/nn_os_sync.c) without the game: builds tests/win/long_waits_test.c with host/nn_os_sync.c
against a lift's headers (its sa\\gen) and runs it with the switch unset, 0, 1 and 100. A condition-variable wait
(Signal and Broadcast), a plain event wait and a light event wait, each ended by another thread after 400 ms: off (unset,
0) and with the 5 s default (1) nothing is logged; with 100 each wait gives a line at 100 ms (thread, object, mutex,
waiting caller) and a line at its end (how long, which thread signaled, its caller). Nothing is written outside a
temporary folder, which is deleted at the end.

  tests\\win\\long_waits.cmd [--work <folder>] [--keep]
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

# (HOS_LONG_WAITS or None = unset, the limit in ms the test expects; 0 = off)
RUNS = [(None, 0), ("0", 0), ("1", 5000), ("100", 100)]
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
    out = tempfile.mkdtemp(prefix="long_waits_")
    try:
        exe = os.path.join(out, "long_waits_test.exe")
        gen = os.path.join(args.work, "sa", "gen")
        if not os.path.exists(os.path.join(gen, "a64_suyu.h")):
            raise SystemExit("no lift's a64.h / a64_suyu.h in %s: pass --work <a lift's work folder>" % gen)
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                "-isystem", gen, "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "long_waits_test.c"),
                                                os.path.join(REPO, "host", "nn_os_sync.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        expect("long_waits_test.c and nn_os_sync.c build without warnings", not r.stderr.strip(), r.stderr[-2000:])
        for value, limit in RUNS:
            e = {k: v for k, v in os.environ.items() if k.upper() != "HOS_LONG_WAITS"}
            e["HOS_MUTEX_FAST"] = "0"   # (HOS_LONG_WAITS is for the host's condition variables)
            if value is not None:
                e["HOS_LONG_WAITS"] = value
            name = "HOS_LONG_WAITS=%s" % (value if value is not None else "(unset)")
            r = subprocess.run([exe, str(limit)], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8",
                               errors="replace", timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
            print("== " + name)
            print(r.stdout.rstrip())
            expect("%s: the test exe passed" % name, r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("long waits: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
