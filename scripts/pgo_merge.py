"""Merge the .profraw files an instrumented game wrote into one .profdata (on-PC tuning, docs/OPTIONS.md).

    python scripts/pgo_merge.py <out.profdata> <run folder | .profraw> ...
                                [--build-json <afterglow.build.json> | --gen-dir <sa/gen> | --lift-sig <sig>]
                                [--tool <llvm-profdata>] [--dry-run]
    python scripts/pgo_merge.py --check-tools

The instrumented game is a build with AFTERGLOW_PGO_GEN=1 (scripts/build_speed.py) or the Windows converter's
--tune-record. <out.profdata>.json beside the result names the lift the profile was recorded on: build.py checks its
"gen" before an AFTERGLOW_PGO_USE build. A .profraw cut short when the game was closed is left out, not fatal.
--check-tools builds, runs and merges a tiny instrumented program: whether this PC can record a profile at all.
"""
import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = ".exe" if os.name == "nt" else ""


def find_tool(tool=None):
    """llvm-profdata: --tool, PATH, the converter bundle this script is in, AG_LLVM, beside the clang on PATH"""
    if tool:
        if os.path.isfile(tool):
            return tool
        raise SystemExit("llvm-profdata not found: --tool %s" % tool)
    found = shutil.which("llvm-profdata")
    if found:
        return found
    bins = [os.path.join(HERE, "..", "..", "bin")]   # (<converter>/src/scripts)
    if os.environ.get("AG_LLVM"):
        bins.append(os.path.join(os.environ["AG_LLVM"], "bin"))
    clang = shutil.which("clang")
    if clang:
        bins.append(os.path.dirname(os.path.realpath(clang)))
    for d in bins:
        exe = os.path.normpath(os.path.join(d, "llvm-profdata" + EXE))
        if os.path.isfile(exe):
            return exe
    raise SystemExit("llvm-profdata not found: install LLVM's tools (the package is often called llvm), or name it with --tool")


def collect(inputs):
    """(.profraw files, run folders) of the inputs; empty files (a game closed at once) are left out"""
    files, runs = [], []
    for i in inputs:
        if os.path.isdir(i):
            got = sorted(glob.glob(os.path.join(glob.escape(i), "*.profraw")))
            if not got:
                raise SystemExit("no .profraw in %s (LLVM_PROFILE_FILE=pgo-%%p.profraw, an instrumented build)" % i)
            line = "%s: %d .profraw" % (i, len(got))
            log = os.path.join(i, "game.log")
            if os.path.exists(log):
                with open(log, "rb") as f:
                    line += ", %d profile writes in game.log" % sum(b"prof: PGO profile written (0)" in x for x in f)
            print(line)
            files += got
            runs.append(os.path.abspath(i))
        elif os.path.isfile(i):
            files.append(i)
        else:
            raise SystemExit("no such run folder or file: %s" % i)
    empty = [f for f in files if not os.path.getsize(f)]
    for f in empty:
        print("%s is empty: left out" % f)
    files = [f for f in files if f not in empty]
    if not files:
        raise SystemExit("every .profraw is empty: play longer before merging")
    return files, runs


def lift_of(build_json=None, gen_dir=None, lift_sig=None):
    """the sidecar's fields that name the lift"""
    if build_json:
        with open(build_json, encoding="utf-8") as f:
            built = json.load(f)
        if "PGO instrumented" not in (built.get("knobs") or ""):
            raise SystemExit("%s is not an instrumented build (knobs: %r): build with AFTERGLOW_PGO_GEN=1" %
                             (build_json, built.get("knobs")))
        return {k: built.get(k) for k in ("gen", "lift_knobs", "knobs")}
    if gen_dir:
        sys.path.insert(0, HERE)
        import build_speed
        return {"gen": build_speed.gen_stamp(gen_dir)}
    return {"lift_sig": lift_sig} if lift_sig else {}


def merge(out, inputs, tool=None, lift=None, dry_run=False):
    files, runs = collect(inputs)
    tool = find_tool(tool)
    tmp = out + ".tmp"
    # (all: fails only when no input is readable, so one cut-short file does not lose the others)
    cmd = [tool, "merge", "--failure-mode=all", "-o", tmp] + files
    print(subprocess.list2cmdline(cmd))
    if dry_run:
        print("dry run: nothing merged")
        return 0
    sys.stdout.flush()
    try:
        if subprocess.run(cmd).returncode or not os.path.isfile(tmp):
            raise SystemExit("llvm-profdata could not merge the profiles (see above)")
        show = subprocess.run([tool, "show", tmp], capture_output=True, text=True, check=True).stdout
        stats = dict(re.findall(r"^(Total functions|Maximum function count|Instrumentation level): *(.*)$", show, re.M))
        side = dict(lift or {}, runs=runs, profraw=[os.path.abspath(f) for f in files], profdata_show=stats)
        os.replace(tmp, out)
        with open(out + ".json", "w", encoding="utf-8") as f:
            json.dump(side, f, indent=1)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)
    print("%s: %s" % (out, ", ".join("%s %s" % kv for kv in stats.items())))
    return 0


def check_tools(tool=None):
    """Raises SystemExit with the reason when this PC's clang and llvm-profdata cannot make a profile"""
    tool = find_tool(tool)
    clang = shutil.which("clang")
    if not clang:
        raise SystemExit("clang not found on PATH")
    with tempfile.TemporaryDirectory() as d:
        src, exe, raw = (os.path.join(d, f) for f in ("t.c", "t" + EXE, "t.profraw"))
        with open(src, "w") as f:
            f.write("int main(int c, char **v) { return c > 1; }\n")
        lld = [] if sys.platform == "darwin" else ["-fuse-ld=lld"]
        steps = (("clang cannot build an instrumented program (its profile runtime, libclang_rt.profile, is often in "
                  "the package compiler-rt or libclang-rt-dev)", [clang, "-O2", "-fprofile-generate", src] + lld + ["-o", exe]),
                 ("an instrumented program does not run", [exe]),
                 ("%s cannot read this clang's profiles" % tool, [tool, "merge", "-o", raw + ".profdata", raw]))
        for why, cmd in steps:
            r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", env=dict(os.environ, LLVM_PROFILE_FILE=raw))
            if r.returncode:
                raise SystemExit("%s:\n%s" % (why, (r.stderr or r.stdout).strip()[-2000:]))
    print("the profile tools work: %s, %s" % (clang, tool))
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("out", nargs="?", help="the .profdata to write")
    p.add_argument("inputs", nargs="*", help="run folders (their *.profraw) or .profraw files")
    lift = p.add_mutually_exclusive_group()
    lift.add_argument("--build-json", help="afterglow.build.json of the instrumented game: refused if it was not one")
    lift.add_argument("--gen-dir", help="the lift's sa/gen, stamped as build.py does")
    lift.add_argument("--lift-sig", help="the converter's name for the lift")
    p.add_argument("--tool", help="llvm-profdata to use")
    p.add_argument("--dry-run", "-n", action="store_true", help="print the merge command, write nothing")
    p.add_argument("--check-tools", action="store_true", help="only check that this PC can record and merge a profile")
    a = p.parse_args(argv)
    if a.check_tools:
        return check_tools(a.tool)
    if not a.out or not a.inputs:
        p.error("give the .profdata to write and at least one run folder or .profraw file")
    return merge(a.out, a.inputs, a.tool, lift_of(a.build_json, a.gen_dir, a.lift_sig), a.dry_run)


if __name__ == "__main__":
    sys.exit(main())
