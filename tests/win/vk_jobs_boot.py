"""RX_VK_PRECOMPILE_WORKERS (gpu/vk/vk_jobs.cpp) without the game or a GPU: builds tests/win/vk_jobs_boot_test.cpp (it includes
vk_jobs.cpp) and runs it once per setting, checking the worker counts before and after the boot's present and the log lines:
- unset: the usual count (hardware threads / 3, 2 to 4) throughout, no present line, the pre-game passes keep their counts (0);
- 12:3: up to 12 threads before, a line at present 3 only ("12 -> usual", 64 jobs), at most the usual count after;
- 2:1: at most 2 before, the usual count after (workers started at present 1);
- 0: hardware threads less 4, at least 4;
- 12 (no present): the drop at present 1;
- late, 12:1: no job before the present, the pool starts with the usual count.
Then a syntax check, with the DLL build's flags, of vk_jobs.cpp, vk_draw.cpp, vk_replay.cpp and vk_texture.cpp
(also RX_VK_PIPE_SKIP_RECENT's sources).

  tests\\win\\vk_jobs_boot.cmd [--keep] [--no-syntax]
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
sys.path.insert(0, HERE)
from guest_page_windows_check import BASE, VK, includes  # noqa: E402

FLAGS = ["-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG", "-DAFTERGLOW_SHADER_STAMP=0x0ull"]
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    fails += not ok


def build(out):
    exe = os.path.join(out, "vk_jobs_boot_test.exe")
    cmd = BASE + FLAGS + ["-O2", "-g0", "-fuse-ld=lld", "-Wno-everything"] + includes() + [
        os.path.join(HERE, "vk_jobs_boot_test.cpp"), "-o", exe]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    expect("build vk_jobs_boot_test.exe", r.returncode == 0, (r.stderr + r.stdout)[-2000:])
    if r.returncode:
        raise SystemExit(1)
    return exe


def run(exe, out, setting, mode="run"):
    e = {k: v for k, v in os.environ.items() if k.upper() != "RX_VK_PRECOMPILE_WORKERS"}
    if setting is not None:
        e["RX_VK_PRECOMPILE_WORKERS"] = setting
    r = subprocess.run([exe, mode], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
    with open(os.path.join(out, "run_%s_%s.log" % (mode, (setting or "unset").replace(":", "_"))), "w", encoding="utf-8") as f:
        f.write(r.stdout + r.stderr)
    get = lambda key: int(re.search(r"%s=(\d+)" % key, r.stdout).group(1)) if re.search(r"%s=(\d+)" % key, r.stdout) else -1
    first = re.search(r"first: distinct=(\d+)", r.stdout)
    second = re.search(r"second: distinct=(\d+)", r.stdout)
    logs = [line[5:] for line in r.stdout.splitlines() if line.startswith("log: ")]
    # (which present the line came after: the "present N" printed before each call)
    at, present_lines = 0, {}
    for line in r.stdout.splitlines():
        m = re.match(r"present (\d+)$", line)
        if m:
            at = int(m.group(1))
        elif line.startswith("log: vk: present "):
            present_lines[at] = line[5:]
    return {"ok": r.returncode == 0 and "done" in r.stdout, "out": r.stdout[-1500:] + r.stderr[-500:], "hw": get("hardware"),
            "boot": get("boot_workers"), "first": int(first.group(1)) if first else -1,
            "second": int(second.group(1)) if second else -1, "logs": logs, "present": present_lines}


def check(exe, out):
    r = run(exe, out, None)
    expect("unset: ran", r["ok"], r["out"])
    hw = r["hw"] if r["hw"] > 0 else (os.cpu_count() or 1)   # (as the exe sees them)
    usual = min(max(hw // 3, 2), 4)
    auto = max(4, hw - 4 if hw > 4 else 0)
    expect("unset: the pre-game passes keep their counts (boot_workers=0)", r["boot"] == 0, str(r["boot"]))
    expect("unset: at most %d threads before and after" % usual, 0 < r["first"] <= usual and 0 < r["second"] <= usual,
           "%d / %d" % (r["first"], r["second"]))
    expect("unset: the usual line, no present line",
           ("vk: %d background workers (shader translation, pipelines)" % usual) in r["logs"] and not r["present"], str(r["logs"]))

    r = run(exe, out, "12:3")
    expect("12:3: ran", r["ok"], r["out"])
    expect("12:3: boot_workers=12", r["boot"] == 12, str(r["boot"]))
    expect("12:3: more than %d threads before, at most 12" % usual, usual < r["first"] <= 12, str(r["first"]))
    expect("12:3: at most %d after" % usual, 0 < r["second"] <= usual, str(r["second"]))
    expect("12:3: the start line names 12 until present 3, then %d" % usual,
           any(l.startswith("vk: 12 background workers") and "until present 3" in l and l.endswith("then %d" % usual)
               for l in r["logs"]), str(r["logs"]))
    line = r["present"].get(3, "")
    expect("12:3: one line, at present 3: 12 -> %d, 64 jobs, the stats" % usual,
           list(r["present"]) == [3] and ("background workers 12 -> %d" % usual) in line and "so far 64 jobs" in line
           and "11 pipelines (250 ms), 7 draws left out, 2 waits for shaders or pipelines (40 ms)" in line, str(r["present"]))
    m = re.search(r"([\d.]+) s of their work summed in ([\d.]+) s", line)
    expect("12:3: work summed (64 x 15 ms) about 1 s, more than the span", bool(m) and 0.9 <= float(m.group(1)) < 3
           and float(m.group(2)) < float(m.group(1)), line)

    r = run(exe, out, "2:1")
    expect("2:1: ran", r["ok"], r["out"])
    expect("2:1: at most 2 threads before", 0 < r["first"] <= 2, str(r["first"]))
    expect("2:1: more than 2 after, at most %d" % usual, (2 < r["second"] <= usual) if usual > 2 else r["second"] == 2,
           str(r["second"]))
    expect("2:1: line at present 1: 2 -> %d" % usual,
           list(r["present"]) == [1] and ("background workers 2 -> %d" % usual) in r["present"][1], str(r["present"]))

    r = run(exe, out, "0")
    expect("0: ran", r["ok"], r["out"])
    expect("0: boot_workers = hardware threads less 4, at least 4 (%d)" % auto, r["boot"] == auto, str(r["boot"]))
    expect("0: at most %d before" % auto, 0 < r["first"] <= auto, str(r["first"]))
    expect("0: line at present 1", list(r["present"]) == [1], str(r["present"]))

    r = run(exe, out, "12")
    expect("12: ran", r["ok"], r["out"])
    expect("12: line at present 1 (12 -> %d)" % usual,
           list(r["present"]) == [1] and ("background workers 12 -> %d" % usual) in r["present"][1], str(r["present"]))
    expect("12: at most %d after" % usual, 0 < r["second"] <= usual, str(r["second"]))

    r = run(exe, out, "12:1", "late")
    expect("late 12:1: ran", r["ok"], r["out"])
    expect("late 12:1: the pool starts with the usual line, at most %d threads" % usual,
           ("vk: %d background workers (shader translation, pipelines)" % usual) in r["logs"] and 0 < r["second"] <= usual,
           "%s / %d" % (r["logs"], r["second"]))
    expect("late 12:1: the present line says no jobs yet (0 -> %d)" % usual,
           1 in r["present"] and ("background workers 0 -> %d" % usual) in r["present"][1] and "so far 0 jobs" in r["present"][1],
           str(r["present"]))


def check_syntax():
    flags = BASE + FLAGS + ["-Wno-everything", "-fsyntax-only"] + includes()
    for name in ("vk_jobs.cpp", "vk_draw.cpp", "vk_replay.cpp", "vk_texture.cpp"):
        r = subprocess.run(flags + [os.path.join(VK, name)], capture_output=True, text=True, encoding="utf-8", errors="replace")
        expect("syntax gpu/vk/%s" % name, r.returncode == 0, (r.stderr + r.stdout)[-1500:])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    ap.add_argument("--no-syntax", action="store_true", help="skip the syntax check of the DLL's sources")
    a = ap.parse_args()
    out = tempfile.mkdtemp(prefix="vk_jobs_boot_")
    try:
        check(build(out), out)
        if not a.no_syntax:
            check_syntax()
    finally:
        if a.keep:
            print("kept: " + out)
        else:
            shutil.rmtree(out, ignore_errors=True)
    print("vk_jobs_boot: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
