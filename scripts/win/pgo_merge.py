"""Windows: scripts/pgo_merge.py for the training runs of a build.py build (--build-json is required here).

    python scripts/win/pgo_merge.py <out.profdata> --build-json <instrumented exe's build.json> <run folder | .profraw> ...
                                    [--dry-run]

The instrumented exe is a build with AFTERGLOW_PGO_GEN=1 (scripts/build_speed.py). A training run is a headless_run.py
run of it with --env LLVM_PROFILE_FILE=pgo-%p.profraw (relative: it lands in the run folder, the game's working dir)
and --env HOS_PGO_WRITE=<s> (host/win/prof.c writes the counters every <s> seconds; the game never exits by itself).
llvm-profdata is the toolchain's: PATH, AG_LLVM, else scripts/win_env.cmd's default AG_LLVM.
"""
import argparse
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def shared():
    """scripts/pgo_merge.py (by path: this file has the same module name)"""
    spec = importlib.util.spec_from_file_location("ag_pgo_merge", os.path.join(HERE, "..", "pgo_merge.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("out", help="the .profdata to write")
    p.add_argument("--build-json", required=True, help="afterglow.build.json of the instrumented exe")
    p.add_argument("inputs", nargs="+", help="training run folders (their *.profraw) or .profraw files")
    p.add_argument("--dry-run", "-n", action="store_true", help="print the merge command, write nothing")
    a = p.parse_args(argv)
    if not os.environ.get("AG_LLVM"):
        with open(os.path.join(HERE, "..", "win_env.cmd"), encoding="utf-8", errors="replace") as f:
            m = re.search(r'set "AG_LLVM=([^"]+)"', f.read())
        if m:
            os.environ["AG_LLVM"] = m.group(1)
    tool = shared()
    return tool.merge(a.out, a.inputs, lift=tool.lift_of(build_json=a.build_json), dry_run=a.dry_run)


if __name__ == "__main__":
    sys.exit(main())
