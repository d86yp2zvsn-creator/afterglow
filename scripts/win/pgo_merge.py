"""Windows: merge the .profraw files of PGO training runs into one .profdata for AFTERGLOW_PGO_USE.

    python scripts/win/pgo_merge.py <out.profdata> --build-json <instrumented exe's build.json> <run folder | .profraw> ...
                                    [--dry-run]

The instrumented exe is a build with AFTERGLOW_PGO_GEN=1 (scripts/build_speed.py). A training run is a headless_run.py
run of it with --env LLVM_PROFILE_FILE=pgo-%p.profraw (relative: it lands in the run folder, the game's working dir)
and --env HOS_PGO_WRITE=<s> (host/win/prof.c writes the counters every <s> seconds; the game never exits by itself).
This runs llvm-profdata from the toolchain (AG_LLVM, as scripts/win_env.cmd) and writes <out.profdata>.json beside it:
the lift (gen stamp) of the instrumented build, which build.py checks before an AFTERGLOW_PGO_USE build.
"""
import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def profdata_exe():
    found = shutil.which("llvm-profdata")
    if found:
        return found
    llvm = os.environ.get("AG_LLVM")
    if not llvm:   # (the default of scripts/win_env.cmd)
        with open(os.path.join(HERE, "..", "win_env.cmd"), encoding="utf-8", errors="replace") as f:
            m = re.search(r'set "AG_LLVM=([^"]+)"', f.read())
        llvm = m.group(1) if m else ""
    exe = os.path.join(llvm, "bin", "llvm-profdata.exe")
    if not os.path.isfile(exe):
        raise SystemExit("llvm-profdata not found (PATH, AG_LLVM or win_env.cmd's AG_LLVM: %s)" % exe)
    return exe


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("out", help="the .profdata to write")
    p.add_argument("--build-json", required=True, help="duskbloods_game.build.json of the instrumented exe")
    p.add_argument("inputs", nargs="+", help="training run folders (their *.profraw) or .profraw files")
    p.add_argument("--dry-run", "-n", action="store_true", help="print the merge command, write nothing")
    a = p.parse_args()
    with open(a.build_json, encoding="utf-8") as f:
        built = json.load(f)
    if "PGO instrumented" not in (built.get("knobs") or ""):
        raise SystemExit("%s is not an instrumented build (knobs: %r): build with AFTERGLOW_PGO_GEN=1" %
                         (a.build_json, built.get("knobs")))
    files, runs = [], []
    for i in a.inputs:
        if os.path.isdir(i):
            got = sorted(glob.glob(os.path.join(i, "*.profraw")))
            log = os.path.join(i, "game.log")
            writes = 0
            if os.path.exists(log):
                with open(log, "rb") as f:
                    writes = sum(1 for line in f if b"prof: PGO profile written (0)" in line)
            print("%s: %d .profraw, %d profile writes in game.log" % (i, len(got), writes))
            if not got:
                raise SystemExit("no .profraw in %s (LLVM_PROFILE_FILE=pgo-%%p.profraw, an AFTERGLOW_PGO_GEN build)" % i)
            files += got
            runs.append(os.path.abspath(i))
        elif os.path.isfile(i):
            files.append(i)
        else:
            raise SystemExit("no such run folder or file: %s" % i)
    tool = profdata_exe()
    cmd = [tool, "merge", "-o", a.out] + files
    print(subprocess.list2cmdline(cmd))
    if a.dry_run:
        print("dry run: nothing merged; %s.json would name lift %s" % (a.out, built.get("gen")))
        return 0
    subprocess.run(cmd, check=True)
    show = subprocess.run([tool, "show", a.out], capture_output=True, text=True, check=True).stdout
    stats = {k: v for k, v in re.findall(r"^(Total functions|Maximum function count|Instrumentation level): *(.*)$",
                                         show, re.M)}
    side = {"gen": built.get("gen"), "lift_knobs": built.get("lift_knobs"), "knobs": built.get("knobs"),
            "runs": runs, "profraw": [os.path.abspath(f) for f in files], "profdata_show": stats}
    with open(a.out + ".json", "w", encoding="utf-8") as f:
        json.dump(side, f, indent=1)
    print("%s: %s; lift %s (in %s.json)" % (a.out, ", ".join("%s %s" % kv for kv in stats.items()), built.get("gen"), a.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
