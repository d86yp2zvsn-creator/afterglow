"""Windows: a headless_run.py run that samples all threads (HOS_SAMPLE_ALL) for one stretch of the run only.

    python scripts/win/prof_run.py --sample-all <file> [--go-at 70 --go-until 130] -- <headless_run.py arguments>
    python scripts/win/prof_run.py --sample-all <file> --go-after "<regex>" [--go-delay 20] [--go-for 60] -- <...>

HOS_SAMPLE_ALL samples every 2 ms only while <file>.go exists; this creates it for the stretch and removes it after.
Timed: --go-at / --go-until seconds after the start. Marker: the stretch starts --go-delay s after the first line of the
run's game.log that matches --go-after (in-game: the scene's arrival line), for --go-for s; the run folder is the newest
folder that appears in <--work>/runs after the start. headless_run.py keeps all its guards. Then:
    python scripts/win/prof_report.py --map <exe>.map <file> [--merge] [--threads MainThread]
"""
import argparse
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import env  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--sample-all", required=True, help="HOS_SAMPLE_ALL file (the samples)")
    p.add_argument("--go-at", type=float, default=70)
    p.add_argument("--go-until", type=float, default=130)
    p.add_argument("--go-after", help="regex in the run's game.log that starts the stretch")
    p.add_argument("--go-delay", type=float, default=20)
    p.add_argument("--go-for", type=float, default=60)
    p.add_argument("rest", nargs=argparse.REMAINDER, help="-- then the headless_run.py arguments")
    a = p.parse_args()
    rest = a.rest[1:] if a.rest and a.rest[0] == "--" else a.rest
    work = rest[rest.index("--work") + 1] if "--work" in rest[:-1] else str(env.WORK_DIR)
    runs = os.path.join(work, "runs")
    go = a.sample_all + ".go"
    if os.path.exists(go):
        os.remove(go)
    before = set(os.listdir(runs)) if os.path.isdir(runs) else set()
    cmd = [sys.executable, "-u", os.path.join(HERE, "headless_run.py")] + rest + ["--env", "HOS_SAMPLE_ALL=" + a.sample_all]
    print(" ".join(cmd), flush=True)
    proc = subprocess.Popen(cmd)
    t0 = time.time()
    state = 0
    on_at, off_at = (None, None) if a.go_after else (a.go_at, a.go_until)
    pat = re.compile(a.go_after) if a.go_after else None
    log, pos, buf = None, 0, b""
    while proc.poll() is None:
        el = time.time() - t0
        if pat is not None and on_at is None:
            if log is None and os.path.isdir(runs):
                new = sorted(d for d in set(os.listdir(runs)) - before if os.path.isdir(os.path.join(runs, d)))
                if new and os.path.exists(os.path.join(runs, new[-1], "game.log")):
                    log = os.path.join(runs, new[-1], "game.log")
                    print("following " + log, flush=True)
            if log is not None:
                with open(log, "rb") as f:
                    f.seek(pos)
                    chunk = f.read()
                pos += len(chunk)
                lines = (buf + chunk).split(b"\n")
                buf = lines.pop()
                for raw in lines:
                    line = raw.decode("utf-8", "replace")
                    if pat.search(line):
                        on_at, off_at = el + a.go_delay, el + a.go_delay + a.go_for
                        print("%.0f s: marker seen: %s" % (el, line.strip()[:160]), flush=True)
                        break
        if state == 0 and on_at is not None and el >= on_at:
            open(go, "w").close()
            print("%.0f s: sampling on" % el, flush=True)
            state = 1
        elif state == 1 and el >= off_at:
            os.remove(go)
            print("%.0f s: sampling off" % el, flush=True)
            state = 2
        time.sleep(0.5)
    if os.path.exists(go):
        os.remove(go)
    if state == 0:
        print("sampling never started (marker not seen, or the run ended first)", flush=True)
    return proc.returncode


if __name__ == "__main__":
    sys.exit(main())
