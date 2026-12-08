"""Run build_relaypair.cmd (one compile job) and log the peak working set of the compiler / linker processes.

    python -I run_build.py   ->  build.log (the build's output) + build_mem.log (samples, then the peak)
"""
import csv
import io
import os
import subprocess
import sys
import time

W = os.path.dirname(os.path.abspath(__file__))
WATCH = ("clang-cl.exe", "lld-link.exe", "clang.exe", "llvm-lib.exe", "cmake.exe", "ninja.exe")
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def sample():
    out = subprocess.run(["tasklist", "/FO", "CSV", "/NH"], capture_output=True, text=True,
                         creationflags=NO_WINDOW).stdout
    total, per = 0, {}
    for row in csv.reader(io.StringIO(out)):
        if len(row) >= 5 and row[0].lower() in WATCH:
            kb = int("".join(ch for ch in row[4] if ch.isdigit()) or 0)
            total += kb
            per[row[0]] = per.get(row[0], 0) + kb
    return total, per


def main():
    with open(os.path.join(W, "build.log"), "w", encoding="utf-8") as log, \
            open(os.path.join(W, "build_mem.log"), "w", encoding="utf-8") as mem:
        p = subprocess.Popen(["cmd", "/c", os.path.join(W, "build_relaypair.cmd")], stdout=log,
                             stderr=subprocess.STDOUT, creationflags=NO_WINDOW)
        peak, peak_per, t0 = 0, {}, time.time()
        while p.poll() is None:
            total, per = sample()
            if total > peak:
                peak, peak_per = total, per
                mem.write("%7.1f s  %8.1f MB  %s\n" % (time.time() - t0, total / 1024.0,
                                                       ", ".join("%s %.0f MB" % (k, v / 1024.0) for k, v in per.items())))
                mem.flush()
            time.sleep(1)
        mem.write("PEAK %.1f MB (%s); exit %d after %.0f s\n" % (peak / 1024.0, ", ".join(
            "%s %.0f MB" % (k, v / 1024.0) for k, v in peak_per.items()), p.returncode, time.time() - t0))
    print("exit %d; peak working set %.1f MB; logs build.log / build_mem.log" % (p.returncode, peak / 1024.0))
    sys.exit(p.returncode)


if __name__ == "__main__":
    main()
