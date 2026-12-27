"""HOS_SEMA_TIMED (host/nn_os_sync.c) without the game: builds tests/win/sema_timed_test.c with host/nn_os_sync.c against a
lift's headers (its sa\\gen) and runs it with the knob on (unset, 1: a release wakes a timed waiter at once, a job pool's posts are
taken without the 33 ms timeout, the count is the host's) and off (0, yes: both hooks leave the call to the lifted
body). With the lift's sa\\image and the game's exefs it also checks that scripts/hooks/speed.txt's two lines resolve (as
lift.py resolves them) to the sdk functions sem_timedwait / sem_getvalue call, and that the lifted code calls them.
Nothing is written outside a temporary folder, which is deleted at the end.

  tests\\win\\sema_timed.cmd [--work <folder>]
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

TIMED = "_ZN2nn2os21TimedAcquireSemaphoreEPNS0_13SemaphoreTypeENS_8TimeSpanE"
COUNT = "_ZN2nn2os24GetCurrentSemaphoreCountEPKNS0_13SemaphoreTypeE"
HOOKS = {TIMED: "hos_sema_timed_acquire", COUNT: "hos_sema_count"}
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def hook_file_check(work):
    """speed.txt's two lines name BEFORE hooks at the sdk's TimedAcquireSemaphore / GetCurrentSemaphoreCount; the lifted
    code calls those addresses (sem_timedwait, sem_getvalue ...)"""
    meta_path = os.path.join(work, "sa", "image", "image.json")
    if not os.path.exists(meta_path) or not os.path.isdir(os.path.join(env.GAME_DIR, "exefs")):
        print("skip the hook file check: no lift in %s or no game exefs" % work)
        return
    try:
        import lz4.block  # noqa: F401
    except ImportError:   # (as lift_win.cmd: scripts\win\lz4 over the work folder's lz4.dll, when there is one)
        dll = os.path.join(work, "deps", "lz4", "lz4.dll")
        if not os.path.exists(dll):
            print("skip the hook file check: no lz4 for python and no %s (lift_win.cmd builds it)" % dll)
            return
        os.environ["A64_LZ4_DLL"] = dll
        sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
    sys.path[:0] = env.LIFTER_PATHS
    import addr_hooks
    import nso
    meta = json.load(open(meta_path, encoding="utf-8"))
    base = {m["name"]: m["base"] for m in meta["modules"]}
    img = types.SimpleNamespace(modules=[m for m in nso.load_exefs(os.path.join(env.GAME_DIR, "exefs")) if m.name in base])
    for m in img.modules:
        m.base = base[m.name]
    sdk = next(m for m in img.modules if m.name == "sdk")
    want = {s["name"]: sdk.base + s["value"] for s in sdk.symbols if s["defined"] and s["name"] in HOOKS}
    hooks = addr_hooks.parse(os.path.join(REPO, "scripts", "hooks", "speed.txt"), img)
    gen = os.path.join(work, "sa", "gen")
    code = [os.path.join(gen, f) for f in sorted(os.listdir(gen))] if os.path.isdir(gen) else []
    code = [f for f in code if os.path.basename(f).startswith("code_") and f.endswith(".c")]
    for sym, fn in HOOKS.items():
        got = [h for h in hooks if h.arg == fn]
        expect("scripts/hooks/speed.txt: %s is a BEFORE hook at sdk %s (%#x)" % (fn, sym, want.get(sym, 0)),
               sym in want and len(got) == 1 and got[0].kind == "BEFORE" and got[0].addr == want[sym],
               "the file resolves to %s" % ", ".join("%#x %s" % (h.addr, h.kind) for h in got))
        if code and sym in want:
            call = re.compile(r"\bf_%08x\(c\)|TAILCALL\(f_%08x\)" % (want[sym], want[sym]))
            n = sum(len(call.findall(open(f, encoding="utf-8", errors="replace").read())) for f in code)
            expect("the lift in %s calls f_%08x (%s): %d sites" % (work, want[sym], sym, n), n > 0, "no call")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen: the headers; sa\\image)")
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    args = p.parse_args()
    out = tempfile.mkdtemp(prefix="sema_timed_")
    try:
        exe = os.path.join(out, "sema_timed_test.exe")
        gen = os.path.join(args.work, "sa", "gen")
        if not os.path.exists(os.path.join(gen, "a64_suyu.h")):
            raise SystemExit("no lift's a64.h / a64_suyu.h in %s: pass --work <a lift's work folder>" % gen)
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                "-I" + gen, "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "sema_timed_test.c"),
                                                os.path.join(REPO, "host", "nn_os_sync.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        for knob, fast in (("1", None), (None, None), ("0", None), ("yes", None), ("1", "1")):
            e = {k: v for k, v in os.environ.items() if k.upper() not in ("HOS_SEMA_TIMED", "HOS_SEM_EVENT_FAST")}
            e["HOS_MUTEX_FAST"] = "0"   # (its kernel side is not in this test)
            if knob is not None:
                e["HOS_SEMA_TIMED"] = knob
            if fast is not None:
                e["HOS_SEM_EVENT_FAST"] = fast
            on = knob in (None, "1")
            tag = "%s%s" % ("(unset)" if knob is None else knob, " + HOS_SEM_EVENT_FAST=1" if fast else "")
            r = subprocess.run([exe, "on" if on else "off"], cwd=out, env=e, capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=120,
                               creationflags=subprocess.CREATE_NO_WINDOW)
            print("== HOS_SEMA_TIMED=%s" % tag)
            print(r.stdout.rstrip())
            expect("knob %s: the test exe passed" % tag, r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
            expect("knob %s: the %s line is logged" % (tag, "on" if on else "off"),
                   r.stdout.count("answer on the host (HOS_SEMA_TIMED=1)") == (1 if on else 0) and
                   r.stdout.count("runs the SDK's body") == (0 if on else 1))
        hook_file_check(args.work)
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("timed semaphore hooks: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
