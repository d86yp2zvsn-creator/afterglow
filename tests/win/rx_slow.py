"""HOS_RX_SLOW_CALL_MS (host/rx_slow.h, used by host/rx_backend.c) without the game: builds tests/win/rx_slow_test.c with
the header and runs it with the switch unset, 0, not a number and 100 (off: nothing logged, the clock never read; on:
calls at or over the limit by a game thread are logged with the thread, the time and the call, host threads are not, 300
lines at most). With a lift's sa\\gen (the headers host/hos.h needs) it also checks that host/rx_backend.c compiles and
times each of its game-facing calls. Nothing is written outside a temporary folder, which is deleted at the end.

  tests\\win\\rx_slow.cmd [--work <folder>] [--keep]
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

# (value of HOS_RX_SLOW_CALL_MS or None = unset, the limit in ms the test expects)
RUNS = [(None, 0), ("0", 0), ("slow", 0), ("100", 100)]
# rx_backend.c's calls from the NVN layer (game threads) that must be timed
TIMED = ["rx_nvn_submit", "rx_nvn_submit_q", "rx_nvn_fence_q", "rx_nvn_wait", "rx_wait_writebacks_reading",
         "rx_nvn_finish", "rx_nvn_present", "rx_nvn_register_texture", "rx_nvn_register_sampler",
         "rx_nvn_set_texture_pool_size", "rx_nvn_texture_released", "rx_nvn_texture_created", "rx_nvn_program_released",
         "rx_nvn_program_set",
         "rx_nvn_read_texels", "rx_nvn_write_texels", "rx_nvn_invalidate", "rx_guest_imported", "rx_nvn_event_signal",
         "rx_nvn_vmap_changing", "rx_nvn_pool_created"]
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def backend_checks(gen):
    """rx_backend.c: each game-facing call is timed, and the file compiles with the header"""
    text = open(os.path.join(REPO, "host", "rx_backend.c"), encoding="utf-8").read()
    for name in TIMED:
        m = re.search(r"^[a-z][\w ]*\*?\b%s\([^)]*\)\s*\{(.*?)^\}" % name, text, re.M | re.S)
        body = m.group(1) if m else ""
        expect("rx_backend.c: %s is timed" % name, "rx_slow_begin()" in body and "rx_slow_end(" in body,
               "no such function" if not m else "no rx_slow_begin / rx_slow_end in its body")
    if not os.path.exists(os.path.join(gen, "a64.h")):
        print("skip the rx_backend.c compile: no lift's a64.h in %s (pass --work)" % gen)
        return
    cmd = [win_build.tool("clang")] + win_build.target() + ["-mcx16", "-fms-extensions", "-D_CRT_SECURE_NO_WARNINGS", "-O2", "-g0",
                                            "-I" + gen, "-I" + os.path.join(REPO, "host"), "-Wall", "-fsyntax-only",
                                            os.path.join(REPO, "host", "rx_backend.c")]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    expect("rx_backend.c compiles with rx_slow.h, no warnings", r.returncode == 0 and not r.stderr.strip(),
           (r.stderr + r.stdout)[-2000:])


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen: the headers hos.h needs)")
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    args = p.parse_args()
    out = tempfile.mkdtemp(prefix="rx_slow_")
    try:
        exe = os.path.join(out, "rx_slow_test.exe")
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                "-I" + os.path.join(REPO, "host"), os.path.join(HERE, "rx_slow_test.c"),
                                                "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        expect("rx_slow_test.c builds without warnings", not r.stderr.strip(), r.stderr[-2000:])
        for value, limit in RUNS:
            e = {k: v for k, v in os.environ.items() if k.upper() != "HOS_RX_SLOW_CALL_MS"}
            if value is not None:
                e["HOS_RX_SLOW_CALL_MS"] = value
            name = "HOS_RX_SLOW_CALL_MS=%s" % (value if value is not None else "(unset)")
            r = subprocess.run([exe, str(limit)], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8",
                               errors="replace", timeout=60)
            print("-- %s" % name)
            print(r.stdout.rstrip())
            expect(name, r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-500:]))
        backend_checks(os.path.join(args.work, "sa", "gen"))
    finally:
        if args.keep:
            print("kept %s" % out)
        else:
            shutil.rmtree(out, ignore_errors=True)
    print("rx_slow: %s" % ("PASS" if not fails else "%d FAILED" % fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
