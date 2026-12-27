"""HOS_MUTEX_FAST (host/nn_os_sync.c) without the game: builds tests/win/mutex_fast_test.c with host/nn_os_sync.c and
host/hos_svc.c (the kernel side the switch uses on contention) against a lift's headers (its sa\\gen) and runs it with
the switch 0 (off: the HLE's host objects) and unset or 1 (on: Horizon's user-mode protocol in the guest's own
MutexType / ConditionVariableType), and with HOS_KERNEL_WAITADDR 0 and unset or 1 (host/hos_kwait.h: the kernel side's
blocked threads wait on a word of their own with WaitOnAddress, with and without its spin). Prints the cost lines side by
side (0 = before HOS_MUTEX_FAST). With the lift's
sa\\gen it also lists the hook sites (the sdk's nn::os mutex / condition variable calls that tail-call the HLEs), and
with its sa\\image the sdk instructions the fast path copies (read from image.bin with llvm-mc when it is on PATH; only
whether each matches is printed). Nothing is written outside a temporary folder, which is deleted at the end.

  tests\\win\\mutex_fast.cmd [--work <folder>] [--keep]
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

CALLS = [("InitializeMutex", "9MutexType"), ("FinalizeMutex", "9MutexType"), ("LockMutex", "9MutexType"),
         ("TryLockMutex", "9MutexType"), ("UnlockMutex", "9MutexType"), ("IsMutexLockedByCurrentThread", "9MutexType"),
         ("InitializeConditionVariable", "21ConditionVariableType"),
         ("FinalizeConditionVariable", "21ConditionVariableType"),
         ("SignalConditionVariable", "21ConditionVariableType"),
         ("BroadcastConditionVariable", "21ConditionVariableType"),
         ("WaitConditionVariable", "21ConditionVariableType"),
         ("TimedWaitConditionVariable", "21ConditionVariableType")]
# the sdk code host/nn_os_sync.c's HOS_MUTEX_FAST copies (this game's sdk): address, what it is, the instruction's form
SDK = [
    (0x8a231ec0, "Enter: the ThreadType from TLR+0x1F8", r"ldr\s+x\d+, \[x\d+, #504\]"),
    (0x8a231ec4, "Enter: its handle at ThreadType+0x1B0", r"ldr\s+w\d+, \[x\d+, #432\]"),
    (0x8a231ec8, "Enter: one compare-and-swap of the word, 0 -> handle", r"casa\s+w\d+, w\d+, \[x0\]"),
    (0x8a231ee8, "Enter: the owner without bit 30", r"and\s+w0, w\d+, #0xbfffffff"),
    (0x8a231ef8, "Enter: bit 30 set before the kernel call", r"orr\s+w\d+, w\d+, #0x40000000"),
    (0x8a231f4c, "TryEnter: the same compare-and-swap, once", r"casa\s+w\d+, w\d+, \[x0\]"),
    (0x8a231f7c, "Leave: handle -> 0", r"casl\s+w\d+, wzr, \[x0\]"),
    (0x8a2316ec, "Signal: reads the condition variable's word", r"ldr\s+w\d+, \[x0\]"),
    (0x8a2316f0, "Signal: no kernel call when it is 0", r"cbz\s+w\d+"),
    (0x8a231700, "Broadcast: reads the word", r"ldr\s+w\d+, \[x0\]"),
    (0x8a231704, "Broadcast: no kernel call when it is 0", r"cbz\s+w\d+"),
    (0x8a223d30, "SignalConditionVariable: the word at +4", r"add\s+x0, x0, #4"),
    (0x8a2274dc, "InitializeMutex: recursive at +1", r"strb\s+w\d+, \[x\d+, #1\]"),
    (0x8a2274e0, "InitializeMutex: lock level +4, nest count +8", r"stp\s+w\d+, wzr, \[x\d+, #4\]"),
    (0x8a2274e8, "InitializeMutex: owner +0x10", r"str\s+xzr, \[x\d+, #16\]"),
    (0x8a227534, "LockMutex: the owner at +0x10 (recursive relock)", r"ldr\s+x\d+, \[x\d+, #16\]"),
    (0x8a227540, "LockMutex: the word at +0x18", r"add\s+x0, x\d+, #24"),
    (0x8a227548, "LockMutex: the nest count at +8", r"ldr\s+w\d+, \[x\d+, #8\]"),
    (0x8a260cec, "svcArbitrateLock", r"svc\s+#0x1a"),
    (0x8a260cf4, "svcArbitrateUnlock", r"svc\s+#0x1b"),
]
# the switch sets: (label, environment). Both are on unless 0; the kernel wait only matters with HOS_MUTEX_FAST on
SWITCHES = ("HOS_MUTEX_FAST", "HOS_KERNEL_WAITADDR", "HOS_KERNEL_WAITADDR_SPIN_US", "HOS_KERNEL_LONG_WAITS")
RUNS = [("both unset", {}),
        ("HOS_MUTEX_FAST=0", {"HOS_MUTEX_FAST": "0"}),
        ("HOS_KERNEL_WAITADDR=1 alone", {"HOS_MUTEX_FAST": "0", "HOS_KERNEL_WAITADDR": "1"}),
        ("HOS_MUTEX_FAST=1 HOS_KERNEL_WAITADDR=0", {"HOS_MUTEX_FAST": "1", "HOS_KERNEL_WAITADDR": "0"}),
        ("HOS_MUTEX_FAST=1 HOS_KERNEL_WAITADDR=1 SPIN_US=0",
         {"HOS_MUTEX_FAST": "1", "HOS_KERNEL_WAITADDR": "1", "HOS_KERNEL_WAITADDR_SPIN_US": "0"}),
        ("HOS_MUTEX_FAST=1 HOS_KERNEL_WAITADDR=1", {"HOS_MUTEX_FAST": "1", "HOS_KERNEL_WAITADDR": "1"}),
        # (HOS_KERNEL_LONG_WAITS, host/hos_svc.c: the kernel side's long-wait lines; the exe checks them itself)
        ("HOS_MUTEX_FAST=1 HOS_KERNEL_WAITADDR=0 HOS_KERNEL_LONG_WAITS=50",
         {"HOS_MUTEX_FAST": "1", "HOS_KERNEL_WAITADDR": "0", "HOS_KERNEL_LONG_WAITS": "50"}),
        ("HOS_MUTEX_FAST=1 HOS_KERNEL_WAITADDR=1 HOS_KERNEL_LONG_WAITS=50",
         {"HOS_MUTEX_FAST": "1", "HOS_KERNEL_WAITADDR": "1", "HOS_KERNEL_LONG_WAITS": "50"})]
SHORT = {RUNS[0][0]: "unset", RUNS[1][0]: "off (=0)", RUNS[2][0]: "off +waitaddr",
         RUNS[3][0]: "fast", RUNS[4][0]: "fast+waddr nospin", RUNS[5][0]: "fast+waitaddr", RUNS[6][0]: "fast+longwaits",
         RUNS[7][0]: "fast+waddr+longw"}
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def hook_sites(gen):
    path = os.path.join(gen, "a64_hooks.c")
    if not os.path.exists(path):
        print("skip the hook sites: no %s" % path)
        return
    text = open(path, encoding="utf-8", errors="replace").read()
    for name, arg in CALLS:
        m = re.search(r"void f_([0-9a-f]+)\(Ctx \*A64_NOESC c\) \{ TAILCALL\(imp__ZN2nn2os%d%sEP(?:K)?NS0_%s"
                      % (len(name), name, arg), text)
        expect("hook site: nn::os::%s at %s tail-calls its HLE" % (name, ("0x" + m.group(1)) if m else "?"),
               m is not None, "not in a64_hooks.c")


def sdk_code(work):
    image = os.path.join(work, "sa", "image", "image.bin")
    mc = shutil.which("llvm-mc")
    if not os.path.exists(image) or not mc:
        print("skip the sdk instructions: %s" % ("no llvm-mc on PATH" if os.path.exists(image) else "no " + image))
        return
    base = 0x80000000
    words = []
    with open(image, "rb") as f:
        for addr, _, _ in SDK:
            f.seek(addr - base)
            words.append(f.read(4))
    text = "\n".join(" ".join("0x%02x" % b for b in w) for w in words)
    r = subprocess.run([mc, "--disassemble", "-triple=aarch64", "-mattr=+v8.5a,+lse"], input=text,
                       capture_output=True, text=True)
    lines = [ln.strip() for ln in r.stdout.splitlines() if ln.strip() and not ln.strip().startswith(".")]
    for i, (addr, what, form) in enumerate(SDK):
        got = lines[i] if i < len(lines) else ""
        expect("sdk %#x: %s" % (addr, what), re.match(form, got) is not None, "another instruction there")


def costs(stdout):
    out = {}
    for ln in stdout.splitlines():
        m = re.match(r"cost: (.*): ([0-9.]+) (ns|M pairs/s|ms)", ln)
        if m:
            out[m.group(1)] = (float(m.group(2)), m.group(3))
    return out


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen: the headers)")
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    args = p.parse_args()
    out = tempfile.mkdtemp(prefix="mutex_fast_")
    results = {}
    try:
        exe = os.path.join(out, "mutex_fast_test.exe")
        gen = os.path.join(args.work, "sa", "gen")
        if not os.path.exists(os.path.join(gen, "a64_suyu.h")):
            raise SystemExit("no lift's a64.h / a64_suyu.h in %s: pass --work <a lift's work folder>" % gen)
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                "-I" + gen, "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "mutex_fast_test.c"),
                                                os.path.join(REPO, "host", "nn_os_sync.c"),
                                                os.path.join(REPO, "host", "hos_svc.c"), "-lsynchronization",
                                                "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        if r.stderr.strip():
            print(r.stderr.rstrip())
        for label, sw in RUNS:
            e = {k: v for k, v in os.environ.items() if k.upper() not in SWITCHES}
            e.update(sw)
            on = sw.get("HOS_MUTEX_FAST", "1") == "1"
            kw = sw.get("HOS_KERNEL_WAITADDR", "1") == "1"
            r = subprocess.run([exe, "on" if on else "off"], cwd=out, env=e, capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=600,
                               creationflags=subprocess.CREATE_NO_WINDOW)
            print("== %s" % label)
            print(r.stdout.rstrip())
            expect("%s: the test exe passed" % label, r.returncode == 0,
                   "exit %d %s" % (r.returncode, r.stderr[-800:]))
            line = "the kernel side only on contention (HOS_MUTEX_FAST=1)"
            expect("%s: %s" % (label, "HOS_MUTEX_FAST's line is logged once" if on else "no HOS_MUTEX_FAST line"),
                   r.stdout.count(line) == (1 if on else 0))
            line = "(HOS_KERNEL_WAITADDR=1)"
            # (the kernel side runs only with HOS_MUTEX_FAST here: the line comes with its first wait or wake-up)
            expect("%s: %s" % (label, "HOS_KERNEL_WAITADDR's line is logged once" if kw and on else
                               "no HOS_KERNEL_WAITADDR line"), r.stdout.count(line) == (1 if kw and on else 0))
            lw = "HOS_KERNEL_LONG_WAITS" in sw
            n = len(re.findall(r"wait: \S+ blocked \d+ ms in svc", r.stdout))
            expect("%s: %s" % (label, "kernel long-wait lines (the exe checks which)" if lw else
                               "no kernel long-wait line"), (n > 0) if lw and on else n == 0, "%d lines" % n)
            results[label] = costs(r.stdout)
        hook_sites(gen)
        sdk_code(args.work)
        cols = [label for label, _ in RUNS if label in results and results[label]]
        if cols:
            names = list(results[cols[0]].keys())
            print("\n%-50s" % "cost" + "".join(" %16s" % SHORT[c] for c in cols))
            for name in names:
                unit = results[cols[0]][name][1]
                print("%-50s" % (name[:44] + " (" + unit[:3] + ")") +
                      "".join(" %16.1f" % results[c][name][0] if name in results[c] else " %16s" % "-"
                              for c in cols))
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("nn::os mutex fast path: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
