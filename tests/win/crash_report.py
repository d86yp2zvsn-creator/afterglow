"""HOS_CRASH_REPORT=1 without the game: builds tests/win/crash_report_test.c with host/win/crash.c (the game's UTF-8
manifest), makes it crash in each way crash.c handles and checks afterglow_crash.txt: what happened, thread, guest and host
stack, knobs with secret-looking values hidden (also inside log lines), \\Users\\<name>\\ hidden, the last 200 log lines,
and nothing from memory (an account-name marker on the stack and heap). Then the launcher's side, if it was built:
it turns the knob on and tells of the last crash.

  tests\\win\\crash_report.cmd [--work <folder>]   (a lift's work folder: its sa\\gen has a64_suyu.h; the launcher is taken
                                                  from <folder>\\launcher if it is there)
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

KNOB_PREFIXES = ("HOS_", "AG_", "RX_", "DUSK_", "EDEN_NX2_", "AFTERGLOW_", "SDL_")
SECRETS = {   # (name: value; each must be hidden, by its name's look or by HOS_CRASH_HIDE)
    "HOS_NPLN_SECRET": "s3cr3t-npln-value",
    "HOS_NPLN_CODE": "npln-code-4711",
    "AG_API_KEY": "key-value-xyz",
    "DUSK_TICKET": "ticket-value-q",
    "HOS_NSA_ID": "0x00001234ABCD5678",
    "DUSK_ONLINE_NAME": "PlayerNameJ\u00fcrgen",
    # (--online-package settings: hidden by crash.c's own list, without HOS_CRASH_HIDE)
    "EDEN_NX2_DUSK_SHARE": "net://share-value-77:15500",
    "EDEN_NX2_ONLINE_SERVER": "server-value-88",
    "EDEN_NX2_DUSK_CONSOLE": "console-ticket-66",
    "AG_BRIDGE_RELAY": "relay-value-99",
}
NEVER = ["s3cr3t-npln-value", "npln-code-4711", "key-value-xyz", "ticket-value-q", "1234abcd5678", "PlayerNameJ\u00fcrgen",
         "TestUserX", "ACCOUNT-MARKER", "share-value-77", "server-value-88", "console-ticket-66", "relay-value-99",
         "roaming-value-44"]
fails = 0


def expect(case, ok, why, report=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1
        if report:
            print("      ---- report ----\n      " + report[:3000].replace("\n", "\n      "))


def build(out, gen):
    res = win_build.resources(out, None)
    cmd = ["clang"] + win_build.target() + ["-O1", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wno-infinite-recursion",
                                            "-I" + os.path.join(REPO, "host"), "-I" + os.path.join(REPO, "third_party", "a64-kit", "rt"),
                                            "-I" + gen, os.path.join(HERE, "crash_report_test.c"),
                                            os.path.join(REPO, "host", "win", "crash.c"), res, "-o",
                                            os.path.join(out, "crash_report_test.exe")]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode:
        raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])


def test_env(knob):
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith(KNOB_PREFIXES)}
    e.update(SECRETS)
    e.update({"HOS_WINDOW_MODE": "1", "HOS_CRASH_HIDE": "DUSK_ONLINE_NAME", "USERNAME": "TestUserX",
              "USERPROFILE": r"C:\Users\TestUserX", "EDEN_APPDATA_ROAMING": "C:\\fake\\roaming-value-44"})
    if knob is not None:
        e["HOS_CRASH_REPORT"] = knob
    return e


def run(out, step, knob="1"):
    for p in (os.path.join(out, "logs", "afterglow_crash.txt"), os.path.join(out, "afterglow_crash.txt")):
        if os.path.exists(p):
            os.remove(p)
    r = subprocess.run([os.path.join(out, "crash_report_test.exe"), step], cwd=out, env=test_env(knob), capture_output=True,
                       timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
    p = os.path.join(out, "logs", "afterglow_crash.txt")
    report = open(p, encoding="utf-8", errors="replace").read() if os.path.exists(p) else None
    return r.returncode & 0xFFFFFFFF, report, r.stderr.decode("utf-8", "replace")


def common(case, report):
    low = report.lower()
    leaked = [s for s in NEVER if s.lower() in low]
    expect(case + ": no secret value, user name or memory contents", not leaked, "found %s" % leaked, report)
    want = ["build: test-build-7", "thread: TestThread", "guest: lr 0x80001111 sp 0x7ff0 fp 0x7000",
            "guest backtrace: lr 0x80001111 0x80002222", "host stack, innermost first:", "HOS_WINDOW_MODE=1",
            "HOS_CRASH_REPORT=1"] + ["%s=(hidden)" % k for k in SECRETS] + [
            "last 200 log lines (of 252):", "line 051", "line 245", "\\Users\\<user>\\Duskbloods PC\\user",
            "account id 0x(hidden)", "sign-in with code (hidden)", "player (hidden)",
            "online: share (hidden), server (hidden), app data (hidden)"]
    missing = [w for w in want if w not in report]
    expect(case + ": build, thread, guest, stack, knobs and the last 200 lines", not missing, "missing %s" % missing, report)
    expect(case + ": lines before the last 200 left out", "line 050" not in report, "line 050 is there", report)


def launcher_tests(launcher):
    base = os.path.join(os.path.dirname(os.path.abspath(launcher)), "crash_report_test_bundle")
    shutil.rmtree(base, ignore_errors=True)
    root = os.path.join(base, "Duskbloods PC")
    game = os.path.join(root, "game")
    os.makedirs(os.path.join(game, "sa", "image"))
    os.makedirs(os.path.join(root, "converter"))
    os.makedirs(os.path.join(base, "dump", "romfs", "msg"))
    open(os.path.join(game, "duskbloods_game.exe"), "w").write("not a program\n")
    open(os.path.join(game, "sa", "image", "image.bin"), "w").write("not an image\n")
    open(os.path.join(root, "converter", "game.txt"), "w").write(os.path.join(base, "dump") + "\n")
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith(KNOB_PREFIXES)}

    def simulate(extra=None):
        r = subprocess.run([launcher, "--simulate", "--root", root], env=dict(e, **(extra or {})), capture_output=True,
                           timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
        return r.stdout.decode("utf-8", "replace")
    try:
        o = simulate()
        expect("launcher: turns HOS_CRASH_REPORT on", "HOS_CRASH_REPORT=1" in o, o)
        expect("launcher: no crash notice without a report", "crashed" not in o, o)
        o = simulate({"HOS_CRASH_REPORT": "0"})
        expect("launcher: HOS_CRASH_REPORT=0 from the player stays", "HOS_CRASH_REPORT=0" in o, o)
        report = os.path.join(game, "logs", "afterglow_crash.txt")
        os.makedirs(os.path.dirname(report), exist_ok=True)
        open(report, "w").write("a report\n")
        o = simulate()
        expect("launcher: tells of the last crash and where its report is",
               "The last game crashed; the report is at %s" % report in o, o)
    finally:
        shutil.rmtree(base, ignore_errors=True)


def default_launcher(work):
    """(the Rust port's cargo output first, then the C++ build_launcher.cmd's)"""
    for p in (os.path.join(REPO, "tools", "launcher", "target", "x86_64-pc-windows-gnu", "debug", "ag_launcher.exe"),
              os.path.join(work, "launcher", "ag_launcher.exe")):
        if os.path.isfile(p):
            return p
    return os.path.join(work, "launcher", "ag_launcher.exe")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=env.WORK_DIR, help="work folder of a lift (default WORK_DIR)")
    a = ap.parse_args()
    gen = os.path.join(a.work, "sa", "gen")
    if not os.path.isfile(os.path.join(gen, "a64_suyu.h")):
        raise SystemExit("no %s\\a64_suyu.h: give --work a lift's work folder" % gen)
    out = os.path.join(a.work, "crash_report_test")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    build(out, gen)

    code, report, err = run(out, "av")
    expect("access violation: the process ends with its code", code == 0xC0000005, "exit %#x" % code)
    expect("access violation: a report", report is not None, "no afterglow_crash.txt; stderr " + err[-500:])
    if report:
        common("access violation", report)
        want = ["what: exception 0xc0000005, access violation: write at 0x10", "host pc: crash_report_test.exe+0x",
                "(lifted function 0x80123450, host +0x"]
        missing = [w for w in want if w not in report]
        expect("access violation: code, address and the lifted function it is in", not missing, "missing %s" % missing, report)
        expect("access violation: the console names the report", "[hos] crash report: " in err, err[-300:])

    code, report, _ = run(out, "fatal")
    expect("FATAL: the process ends with 3", code == 3, "exit %#x" % code)
    if report is None:
        expect("FATAL: a report", False, "no afterglow_crash.txt")
    else:
        common("FATAL", report)
        expect("FATAL: the message and the host stack", "what: FATAL: trap at 0x80123458 (insn d4200000)" in report and
               "crash_report_test.exe+0x" in report, "missing", report)

    code, report, _ = run(out, "abort")
    expect("abort(): the process ends with 3", code == 3, "exit %#x" % code)
    if report is None:
        expect("abort(): a report", False, "no afterglow_crash.txt")
    else:
        common("abort()", report)
        expect("abort(): named", "what: abort()" in report, "missing", report)

    code, report, _ = run(out, "overflow")
    expect("stack overflow: the process ends with its code", code == 0xC00000FD, "exit %#x" % code)
    if report is None:
        expect("stack overflow: a report", False, "no afterglow_crash.txt")
    else:
        common("stack overflow", report)
        expect("stack overflow: named", "what: exception 0xc00000fd, stack overflow" in report, "missing", report)

    for knob in (None, "0", "yes"):
        code, report, _ = run(out, "av", knob=knob)
        expect("HOS_CRASH_REPORT %s: no report" % ("unset" if knob is None else "=" + knob),
               report is None and code == 0xC0000005, "exit %#x, report %s" % (code, report is not None))

    crash_file = os.path.join(out, "logs", "afterglow_crash.txt")
    os.makedirs(os.path.dirname(crash_file), exist_ok=True)
    open(crash_file, "w").write("the run before's report\n")
    r = subprocess.run([os.path.join(out, "crash_report_test.exe"), "clean"], cwd=out, env=test_env("1"), capture_output=True,
                       timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
    before = os.path.join(out, "logs", "afterglow_crash.1.txt")
    expect("a run without a crash: the report before is kept as afterglow_crash.1.txt, none new",
           r.returncode == 0 and not os.path.exists(crash_file) and os.path.exists(before) and
           open(before).read() == "the run before's report\n", "exit %d" % r.returncode)

    launcher = default_launcher(a.work)
    if os.path.isfile(launcher):
        launcher_tests(launcher)
    else:
        print("(no %s: the launcher's side not checked)" % launcher)
    shutil.rmtree(out, ignore_errors=True)
    print("crash report: " + ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
