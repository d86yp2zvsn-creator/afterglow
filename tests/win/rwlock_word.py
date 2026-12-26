"""HOS_RWLOCK_WORD (host/nn_os_sync.c) without the game: builds tests/win/rwlock_word_test.c with host/nn_os_sync.c
against a lift's headers (its sa\\gen) and runs the guest-word path (HOS_RWLOCK_WORD=1 and =verify) and the host fast
path (HOS_RWLOCK_FAST=1). With the lift's sa\\gen it also lists the hook sites: the sdk's public nn::os reader/writer
lock calls that tail-call the HLEs. Nothing is written outside a temporary folder, which is deleted at the end.

  tests\\win\\rwlock_word.cmd [--work <folder>] [--keep]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

CALLS = ["InitializeReaderWriterLock", "FinalizeReaderWriterLock", "AcquireReadLock", "TryAcquireReadLock",
         "ReleaseReadLock", "AcquireWriteLock", "TryAcquireWriteLock", "ReleaseWriteLock",
         "IsWriteLockHeldByCurrentThread"]
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def hook_sites(gen):
    """a64_hooks.c: each public call's address and the HLE it tail-calls"""
    path = os.path.join(gen, "a64_hooks.c")
    if not os.path.exists(path):
        print("skip the hook sites: no %s" % path)
        return
    text = open(path, encoding="utf-8", errors="replace").read()
    for name in CALLS:
        m = re.search(r"void f_([0-9a-f]+)\(Ctx \*A64_NOESC c\) \{ TAILCALL\(imp__ZN2nn2os\d+%sEP" % name, text)
        expect("hook site: nn::os::%s at %s tail-calls its HLE" % (name, ("0x" + m.group(1)) if m else "?"), m is not None,
               "not in a64_hooks.c")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen: the headers)")
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    args = p.parse_args()
    out = tempfile.mkdtemp(prefix="rwlock_word_")
    try:
        exe = os.path.join(out, "rwlock_word_test.exe")
        gen = os.path.join(args.work, "sa", "gen")
        if not os.path.exists(os.path.join(gen, "a64_suyu.h")):
            raise SystemExit("no lift's a64.h / a64_suyu.h in %s: pass --work <a lift's work folder>" % gen)
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                "-I" + gen, "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "rwlock_word_test.c"),
                                                os.path.join(REPO, "host", "nn_os_sync.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        if r.stderr.strip():
            print(r.stderr.rstrip())
        runs = [("fast", {"HOS_RWLOCK_WORD": "0", "HOS_RWLOCK_FAST": "1"}, "fast"),
                ("word", {"HOS_RWLOCK_WORD": "1"}, "word"),
                ("verify", {"HOS_RWLOCK_WORD": "verify"}, "word")]
        for label, extra, arg in runs:
            e = {k: v for k, v in os.environ.items() if k.upper() not in ("HOS_RWLOCK_WORD", "HOS_RWLOCK_FAST")}
            e["HOS_MUTEX_FAST"] = "0"   # (its kernel side is not in this test)
            e.update(extra)
            r = subprocess.run([exe, arg], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8",
                               errors="replace", timeout=180, creationflags=subprocess.CREATE_NO_WINDOW)
            print("== %s" % label)
            print(r.stdout.rstrip())
            expect("%s: the test exe passed" % label, r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
            word_on = label != "fast"
            expect("%s: %s" % (label, "the word line is logged once" if word_on else "no word line"),
                   r.stdout.count("HOS_RWLOCK_WORD=") == (1 if word_on else 0))
            if label == "verify":
                expect("verify mode: the invariants held", "VERIFY OK" in r.stdout, "no VERIFY OK")
        hook_sites(gen)
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("reader/writer lock guest word: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
