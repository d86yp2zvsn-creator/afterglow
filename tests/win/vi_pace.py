"""host/vi_pace.h (nn_vi.c's pacing rate and Lichii's "Dusk fps10:" line) without the game. Checks:
- tests/win/vi_pace_test.c builds with vi_pace.h without warnings and passes: the rate's source (HOS_VSYNC_HZ, then
  Lichii's EDEN_NX2_VSYNC_HZ as a channel's nx2_switches.txt sets it, then the Insert menu, then 60) with its 30-240
  clamp, the fps10 switches (EDEN_NX2_DUSK_FPS_LOG / DUSK_FPS_LOG), and the numbers of the fps10 line from synthetic
  present times;
- every fps10 line it prints has Lichii's format, field for field (src/lichii/main_window.cpp's format string, as the
  regular expression below), so one reader reads both clients' logs;
- host/nn_vi.c compiles (syntax only, as build.py compiles host sources) against a lift's headers (--gen, default
  WORK_DIR\\sa\\gen; skipped with a note when there is none). Reads that folder only.
Nothing is written outside a temporary folder, which is deleted at the end.

  tests\\win\\vi_pace.cmd [--gen <a lift's sa\\gen>] [--keep]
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

# Lichii's line: "Dusk fps10: fps={:.1f} frame_ms_avg={:.2f} (= {:.1f} presents/s) 1%_low={:.1f} fps (p99 {:.2f} ms)
# worst_ms={:.1f} speed={:.0f}% frames={} window={:.1f} s"
D1, D2 = r"-?\d+\.\d", r"-?\d+\.\d\d"
LICHII = re.compile(r"Dusk fps10: fps=%s frame_ms_avg=%s \(= %s presents/s\) 1%%_low=%s fps \(p99 %s ms\) worst_ms=%s "
                    r"speed=\d+%% frames=\d+ window=%s s$" % (D1, D2, D1, D1, D2, D1, D1))
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--gen", default=os.path.join(str(env.WORK_DIR), "sa", "gen"),
                   help="a lift's sa\\gen (headers only) for the nn_vi.c compile check")
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    args = p.parse_args()
    out = tempfile.mkdtemp(prefix="vi_pace_")
    try:
        exe = os.path.join(out, "vi_pace_test.exe")
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-Wall", "-Wextra", "-fuse-ld=lld",
                                                "-I" + os.path.join(REPO, "host"), os.path.join(HERE, "vi_pace_test.c"),
                                                "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        expect("vi_pace_test.c and vi_pace.h build without warnings", not r.stderr.strip(), r.stderr[-2000:])
        r = subprocess.run([exe], cwd=out, capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
        print(r.stdout.rstrip())
        expect("the test exe passed", r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
        lines = [l.split(": ", 1)[1] for l in r.stdout.splitlines() if "Dusk fps10:" in l]
        expect("it printed fps10 lines (6)", len(lines) == 6, "%d" % len(lines))
        for l in lines:
            expect("Lichii's format: " + l, bool(LICHII.match(l)), l)

        if os.path.exists(os.path.join(args.gen, "a64.h")):
            cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-Wall", "-I" + args.gen, "-I" + os.path.join(REPO, "host"),
                                                    "-I" + os.path.join(REPO, "third_party", "stb"), "-D_GNU_SOURCE",
                                                    "-DA64_WRITE_TRACK", "-fsyntax-only",
                                                    os.path.join(REPO, "host", "nn_vi.c")]
            r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
            expect("host/nn_vi.c compiles against the lift's headers without warnings",
                   r.returncode == 0 and not r.stderr.strip(), (r.stderr + r.stdout)[-2000:])
        else:
            print("note: no a64.h in %s: nn_vi.c compile check skipped (pass --gen <a lift's sa\\gen>)" % args.gen)
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("vi pace: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
