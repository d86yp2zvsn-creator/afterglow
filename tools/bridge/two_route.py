"""Two port instances from the title into one Casual Match: one route (scripts/win/routes/*.route, ab_run.py's syntax)
driven on each game of H3's two-port kit at once, each on its own log, with `both_` steps pressed together.

    python tools/bridge/two_route.py show [--route FILE]
    python tools/bridge/two_route.py drive --kit KIT [--route FILE] [--run-a DIR --run-b DIR] [--keep-runs]
           [--after-done S]
    python tools/bridge/two_route.py run --kit KIT [--route FILE] [--keep-runs] [--after-done S] [--preset pair]
           [--nocpu] [--ram-look S] -- <two_port.py run arguments, e.g. --plugin DLL --relay EXE --host RULES
           --budget 1500>
    python tools/bridge/two_route.py gate [--kit KIT] [--preset pair] [--nocpu] [--ram-look S] [-- <the same>]
    python tools/bridge/two_route.py selftest

The route (default scripts/win/routes/casual_match_two.route) is read by scripts/win/ab_run.py's own parser, so a step
means the same as in an ab_run run: it waits for its marker in THIS game's game.log (the nth line matching `after`,
read after the step before pressed; `quiet` s with no further match; `settle` s), then appends `press` to THIS game's
<run>/live_input.txt; no `press` = a check (its time is recorded). Each game walks the steps on its own clock: game B,
started --stagger s after A by two_port.py run, simply reaches each marker later.

A step whose name starts with `both_` is a BARRIER: a game that has reached the step (marker + quiet + settle) waits
there until the other game has reached it too; then both get the press in the same pass (a few ms apart). The casual
match route's `both_hub` makes both games press MINUS (the Dusk Battle tab, Casual Match selected) and Y (Begin
matchmaking) together, so both tickets reach the stand-in's matchmaking of 2 together and land in ONE match. A game
that waits longer than the step's `timeout` (from the moment it was ready), or whose partner stalls or ends, stalls.

A stalled route ends both runs (a STOP file in each run folder: headless_run's early end; the two-game question has
no answer once one game is off the route) unless --keep-runs. --after-done S: STOP in both run folders S s after both
routes are done (dusk_plugin logs its peer tunnel counts every 60 s, so keep S >= 90 for the peer rows of
tests/plugin_test/plugin_log_check.py). Without it the runs end at their --budget.

drive: the routes on a two_port run started separately (two_port.py run --kit KIT ...): each game's run folder is
--run-a / --run-b, else the first new folder with a game.log under <kit>/A|B/work/runs (made after drive started).
run: two_port.py run (this tree's) with the arguments after `--` (+ --kit, + the route's `env` lines as --env and its
`runner` lines as --runner-arg), and drive at the same time; exit code = two_port's (its check) or 1 if a route did not
finish. A route with a `standin` line is refused: two_port starts the stand-in itself (--two, matchmaking of 2).
Both: <run>/route.log per game (as ab_run), <kit>/route.txt (each step's time per game, s after its game.log was made).

The RAM gate (before `run`; alone: `gate`). Two port games need about twice one game's memory at the same moment (the
working set rises at the match load and then stays flat). headless_run stops a game when the PC's available physical
memory falls under its guard: --min-free-ram-gb, 3 GiB unless a `--runner-arg=--min-free-ram-gb=X` after `--` says
otherwise. The gate never changes the guard. Just before the start, with no game and no emulator running, the gate reads
the available memory once a second for --ram-look s (default 10) and takes the lowest. The pair's need comes from the
switches the games get (the preset, --nocpu, `--env` after `--`, the route's env lines), counting only those the kit's
build carries (HOS_IMAGE_FILEVIEW: in the exe of a -DA64_WRITE_TRACK build; RX_VK_NOCPU_DEVICE: in afterglow_vk.dll):
    pair = 2 x (one game's peak working set + 0.2 GB) - the pages both games share
(MEMORY_DIET.md "Two port games on this PC"). Then:
  - lowest available < pair + guard: refused with one line, nothing starts (the pair would meet the guard at the load);
  - lowest available < pair + guard + 1.5 GB: starts with a warning line (the guard will likely stop the run if the
    PC's other programs grow);
  - else: starts.
With --preset pair --nocpu the two marks are 14.5 / 16.0 GB, with --preset pair alone 17.3 / 18.8, with neither
17.8 / 19.3 (GB = 1000 MB, MB as Windows counts available memory).
--preset pair gives both games HOS_IMAGE_FILEVIEW=1 RX_VK_STAGING_KEEP_MB=64 RX_VK_CAP_SPARE_MB=32 RX_VK_STREAM_MB=1
HOS_MEM_REPORT=30 HOS_MEM_REPORT_STEP_MB=256 (all faithful: the game sees the same bytes). --nocpu adds
RX_VK_NOCPU_DEVICE=1, a separate opt-in until H2's fix passes a single-game arm. The gate counts its full move (1.38 GB
a game), which only the fixed build makes (the first version moved 450 of 1395 MB). `drive` has no gate (it follows
games started elsewhere).

The kit's user folders (two_port.py prepare --user-from) must come from a test user whose Terms of Service are
accepted: the presses must never land on the Terms screen. Starts no game itself except through two_port.py run;
selftest uses synthetic logs and a synthetic PC only. Stdlib only."""
import argparse
import fnmatch
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
AB_RUN = os.path.join(REPO, "scripts", "win", "ab_run.py")
HEADLESS_RUN = os.path.join(REPO, "scripts", "win", "headless_run.py")
TWO_PORT = os.path.join(HERE, "two_port.py")
ROUTE = os.path.join(REPO, "scripts", "win", "routes", "casual_match_two.route")
TAGS = ("A", "B")
NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def ab_run():
    """scripts/win/ab_run.py as a module (its load_route / press_ok / route_text / birth: one route syntax)"""
    spec = importlib.util.spec_from_file_location("ab_run_for_two_route", AB_RUN)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def load(path):
    ab = ab_run()
    route = ab.load_route(path)
    if route["standin"] is not None:
        raise SystemExit("two_route: %s has a `standin` line (ab_run's solo stand-in): two_port.py starts the stand-in "
                         "itself (--two, matchmaking of 2); use a route without it (casual_match_two.route)" % path)
    return ab, route


class Game:
    """one game's walk through the route (ab_run.drive_route's step rules, one poll at a time)"""

    def __init__(self, tag, route, ab, runs_dir=None, before=(), folder=None):
        self.tag, self.steps, self.ab = tag, route["steps"], ab
        self.runs_dir, self.before, self.folder = runs_dir, set(before), folder
        self.log, self.pos, self.buf, self.t0 = None, 0, b"", None
        self.k, self.armed, self.seen, self.marked, self.last, self.ready = 0, None, 0, None, None, None
        self.queue, self.after = [], []
        self.state = "no run folder yet"
        self.times, self.pressed = {}, {}   # (step -> s after game.log was made; step -> time.time() of the press)
        self.waiting = None   # (barrier step index this game waits at)
        self.route_path = route["path"]

    def run_dir(self):
        return os.path.dirname(self.log) if self.log else None

    def note(self, text):
        if self.log:
            try:
                with open(os.path.join(self.run_dir(), "route.log"), "a", encoding="utf-8") as f:
                    f.write("%7.2f %s\n" % (time.time() - self.t0, text))
            except OSError:
                pass

    def finished(self):
        return self.state == "done" or self.state.startswith(("stalled", "run ended"))

    def find(self):
        if self.log is not None:
            return
        cand = self.folder
        if not cand and self.runs_dir:
            try:
                new = sorted(set(os.listdir(self.runs_dir)) - self.before)
            except OSError:
                new = []
            for name in new:
                if os.path.exists(os.path.join(self.runs_dir, name, "game.log")):
                    cand = os.path.join(self.runs_dir, name)
                    break
        if cand and os.path.exists(os.path.join(cand, "game.log")):
            self.log = os.path.join(cand, "game.log")
            self.t0 = self.ab.birth(self.log)
            self.armed = time.time()
            self.state = "at %s" % self.steps[0]["name"]
            self.note("route %s (game %s): %d steps" % (self.route_path, self.tag, len(self.steps)))

    def stall(self, why):
        self.state = "stalled at %s (%s)" % (self.steps[self.k]["name"], why)
        self.waiting = None
        self.note(self.state)

    def poll(self, now):
        """read the new lines, move on as far as the route allows; a barrier step that is ready sets self.waiting"""
        self.find()
        if self.log is None or self.finished():
            return
        try:
            with open(self.log, "rb") as f:
                f.seek(self.pos)
                chunk = f.read()
        except OSError:
            chunk = b""
        self.pos += len(chunk)
        *raw, self.buf = (self.buf + chunk).split(b"\n")
        self.queue += [r.decode("utf-8", "replace") for r in raw]
        while self.k < len(self.steps):
            s = self.steps[self.k]
            lines, self.queue = self.queue, []
            if s["after"] is not None and self.ready is None:
                for line in lines:
                    if self.marked is None:
                        if s["after"].search(line):
                            self.seen += 1
                            if self.seen == s["nth"]:
                                self.marked = self.last = now
                                self.note("%s: marker: %s" % (s["name"], line.strip()[:160]))
                    else:
                        self.after.append(line)
                        if s["after"].search(line):
                            self.last = now
                if self.marked is not None and now - self.last >= s["quiet"]:
                    self.ready = now + s["settle"]
                elif now - self.armed > s["timeout"]:
                    self.stall("%s %r within %g s" % ("no quiet after" if self.marked else "no", s["after"].pattern,
                                                      s["timeout"]))
                    return
            else:
                self.after += lines
                if self.ready is None:
                    self.ready = self.armed + s["settle"]
            if self.ready is None or now < self.ready:
                return
            if s["name"].startswith("both_") and s["press"] is not None:
                if self.waiting != self.k:
                    self.waiting = self.k
                    self.state = "waiting at %s for the other game" % s["name"]
                    self.note("%s: ready, waiting for the other game" % s["name"])
                elif now - self.ready > s["timeout"]:
                    self.stall("waited %g s for the other game" % s["timeout"])
                return
            self.fire(now)

    def fire(self, now):
        s = self.steps[self.k]
        if s["press"] is not None:
            with open(os.path.join(self.run_dir(), "live_input.txt"), "a", encoding="utf-8", newline="\n") as f:
                f.write(s["press"] + "\n")
            self.pressed[s["name"]] = time.time()
        self.times[s["name"]] = round(now - self.t0, 2)
        self.note("%s: %s" % (s["name"], "pressed %r" % s["press"] if s["press"] is not None else "check passed"))
        self.k += 1
        self.armed, self.seen, self.marked, self.last, self.ready, self.waiting = now, 0, None, None, None, None
        self.queue, self.after = ([] if s["press"] is not None else self.after), []
        self.state = "done" if self.k == len(self.steps) else "at %s" % self.steps[self.k]["name"]

    def ended(self):
        """its run is over (headless_run writes summary.json near its end)"""
        return bool(self.log) and os.path.exists(os.path.join(self.run_dir(), "summary.json"))


def stop_runs(games, why):
    for g in games:
        if g.log and not g.ended():
            try:
                with open(os.path.join(g.run_dir(), "STOP"), "w", encoding="utf-8") as f:
                    f.write("two_route: " + why + "\n")
                g.note("STOP written: " + why)
            except OSError:
                pass


def drive(games, stop=None, keep_runs=False, after_done=None, tick=0.2, alive=None):
    """poll both games until each route is done, stalled or its run ended (or stop is set / alive() is false).
    Returns {tag: state}."""
    stop = stop or threading.Event()
    stopped, done_at = False, None
    while not stop.is_set():
        now = time.time()
        for g in games:
            g.poll(now)
        # (the barrier: every game waits at the same `both_` step -> press them all in this pass)
        ks = {g.waiting for g in games}
        if len(ks) == 1 and None not in ks:
            for g in games:
                g.fire(now)
                g.poll(now)   # (a step right after the barrier may already be due)
        for g in games:
            if g.waiting is not None and any(o is not g and (o.state.startswith(("stalled", "run ended")) or
                                                             (o.state == "done")) for o in games):
                g.stall("the other game is %s" % next(o.state for o in games if o is not g))
            if g.log and not g.finished() and g.ended():
                g.state = "run ended at %s (step %d of %d)" % (g.steps[g.k]["name"], g.k, len(g.steps))
                g.note(g.state)
        if not stopped and not keep_runs and any(g.state.startswith("stalled") for g in games):
            stop_runs(games, "; ".join("game %s: %s" % (g.tag, g.state) for g in games))
            stopped = True
        if all(g.state == "done" for g in games):
            done_at = done_at or now
            if after_done is None:
                break
            if now - done_at >= after_done and not stopped:
                stop_runs(games, "both routes done %g s ago (--after-done)" % after_done)
                stopped = True
                break
        elif all(g.finished() for g in games):
            break
        if alive is not None and not alive():
            for g in games:
                g.poll(time.time())
            break
        stop.wait(tick)
    return {g.tag: g.state for g in games}


def write_summary(path, games, route_path):
    lines = ["route %s" % route_path]
    for g in games:
        lines.append("game %s: %s; run %s" % (g.tag, g.state, g.run_dir() or "none"))
        lines.append("  " + ", ".join("%s %.2f" % kv for kv in g.times.items()))
    both = [n for n in games[0].pressed if n.startswith("both_") and all(n in g.pressed for g in games)]
    for n in both:
        lines.append("barrier %s: presses %.3f s apart" % (n, abs(games[0].pressed[n] - games[1].pressed[n])))
    text = "\n".join(lines) + "\n"
    if path:
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
    return text


def kit_json(kit):
    p = os.path.join(kit, "kit.json")
    if not os.path.exists(p):
        raise SystemExit("two_route: no %s: two_port.py prepare first" % p)
    with open(p) as f:
        return json.load(f)


def games_for(kit, route, ab, run_a=None, run_b=None):
    kj = kit_json(kit)
    out = []
    for tag, folder in zip(TAGS, (run_a, run_b)):
        runs = os.path.join(kj["games"][tag]["work"], "runs")
        before = set(os.listdir(runs)) if os.path.isdir(runs) else set()
        out.append(Game(tag, route, ab, runs_dir=runs, before=before, folder=folder))
    return out, kj


# ---- the RAM gate and the pair preset (MEMORY_DIET.md "Two port games on this PC", H8 2026-12-05) ----
# MB = 2**20 bytes, as Windows' available-memory figure and the port's mem reports count; GB in the lines = MB / 1000.
PRESETS = {"pair": (("HOS_IMAGE_FILEVIEW", "1"), ("RX_VK_STAGING_KEEP_MB", "64"), ("RX_VK_CAP_SPARE_MB", "32"),
                    ("RX_VK_STREAM_MB", "1"), ("HOS_MEM_REPORT", "30"), ("HOS_MEM_REPORT_STEP_MB", "256"))}
NOCPU_ENV = ("RX_VK_NOCPU_DEVICE", "1")
GAME_WS_MB = 7324       # one game's peak working set with no cut (H1's series, build a72e430, arm mem_off2)
BEYOND_WS_MB = 200      # available memory falls this much more than the working set grows (same series; noisy)
SHARED_MB = 273         # exe and DLL pages both games share (two_port's hard links): counted once
FILEVIEW_MB, FILEVIEW_SHARED_MB = 174, 10   # cut 3 measured (mem_onb2 against mem_on32); its shared image pages
KEEP_MB = 100           # the three renderer keep limits: commit mostly, at most 0.1-0.2 GB of RAM a game (counted 0.1)
KEEP_LIMITS = (("RX_VK_STAGING_KEEP_MB", 64), ("RX_VK_CAP_SPARE_MB", 32), ("RX_VK_STREAM_MB", 1))
NOCPU_MB = 1382         # cut 1's full move: 1395 MB of CPU_NO_ACCESS pools less the ~13 MB the game touches (H2's fix)
GUARD_GB = 3.0          # headless_run's --min-free-ram-gb default (GiB)
MARGIN_MB = 1500        # the PC's other programs move the available figure by about this within minutes
GAMES_AND_EMUS = ("duskbloods_game*.exe", "lichii*.exe", "eglantine*.exe", "eden*.exe", "yuzu*.exe")


def num(v):
    try:
        return int(str(v).strip())
    except ValueError:
        return None


def env_of(preset=None, nocpu=False, rest=(), route_env=()):
    """the games' environment as two_port.py run gets it: the preset, --nocpu, `--env` after `--`, the route's env lines
    (a later value wins, as in two_port's argv)"""
    pairs = list(PRESETS[preset]) if preset else []
    if nocpu:
        pairs.append(NOCPU_ENV)
    rest = list(rest)
    for i, r in enumerate(rest):
        v = rest[i + 1] if r == "--env" and i + 1 < len(rest) else r[6:] if r.startswith("--env=") else None
        if v and "=" in v:
            pairs.append(tuple(v.split("=", 1)))
    pairs += [tuple(e.split("=", 1)) for e in route_env if "=" in e]
    return dict(pairs), pairs


def guard_of(rest=()):
    """the runners' --min-free-ram-gb, in GiB: from `--runner-arg=--min-free-ram-gb=X` (or `--runner-arg X`)"""
    g, rest = GUARD_GB, list(rest)
    for i, r in enumerate(rest):
        inner = r[len("--runner-arg="):] if r.startswith("--runner-arg=") else (
            rest[i + 1] if r == "--runner-arg" and i + 1 < len(rest) else "")
        if inner.startswith("--min-free-ram-gb="):
            try:
                g = float(inner.split("=", 1)[1])
            except ValueError:
                pass
    return g


def find_strings(path, names):
    """{name: found} for byte strings in a file (read in 16 MB pieces)"""
    found, keep = {n: False for n in names}, max(len(n) for n in names)
    try:
        with open(path, "rb") as f:
            tail = b""
            while not all(found.values()):
                piece = f.read(16 << 20)
                if not piece:
                    break
                buf = tail + piece
                for n in names:
                    found[n] = found[n] or n in buf
                tail = buf[-keep:]
    except OSError:
        return None
    return found


def build_carries(kj, env):
    """{switch: (counts, why)} for the memory switches that are on: does the kit's build carry them?"""
    out = {}
    work_a = kj.get("games", {}).get("A", {}).get("work", "")
    if (num(env.get("HOS_IMAGE_FILEVIEW")) or 0) != 0:
        exe = os.path.join(work_a, "duskbloods_game.exe")
        got = find_strings(exe, (b"HOS_IMAGE_FILEVIEW",))
        bj = os.path.join(kj.get("work", ""), "duskbloods_game.build.json")
        wt = find_strings(bj, (b"-DA64_WRITE_TRACK",))
        if got is None:
            out["HOS_IMAGE_FILEVIEW"] = (True, "the kit has no exe to check: counted as given")
        elif not got[b"HOS_IMAGE_FILEVIEW"]:
            out["HOS_IMAGE_FILEVIEW"] = (False, "the kit's exe does not have it")
        elif wt is not None and not wt[b"-DA64_WRITE_TRACK"]:
            out["HOS_IMAGE_FILEVIEW"] = (False, "the build is not a -DA64_WRITE_TRACK build")
        else:
            out["HOS_IMAGE_FILEVIEW"] = (True, "")
    if (num(env.get("RX_VK_NOCPU_DEVICE")) or 0) != 0:
        got = find_strings(os.path.join(work_a, "afterglow_vk.dll"), (b"RX_VK_NOCPU_DEVICE",))
        out["RX_VK_NOCPU_DEVICE"] = ((True, "the kit has no afterglow_vk.dll to check: counted as given") if got is None
                                     else (got[b"RX_VK_NOCPU_DEVICE"], "" if got[b"RX_VK_NOCPU_DEVICE"] else
                                           "the kit's afterglow_vk.dll does not have it"))
    return out


def pair_need(env, carries=None):
    """(pair MB, what was counted, notes): both games' steady state at the same moment, in available memory"""
    carries = carries or {}
    ws, shared, counted, notes = GAME_WS_MB, SHARED_MB, [], []

    def counts(name):
        ok, why = carries.get(name, (True, ""))
        if not ok:
            notes.append("%s is set but not counted: %s" % (name, why))
        return ok

    if (num(env.get("HOS_IMAGE_FILEVIEW")) or 0) != 0 and counts("HOS_IMAGE_FILEVIEW"):
        ws, shared = ws - FILEVIEW_MB, shared + FILEVIEW_SHARED_MB
        counted.append("image file view")
    if all(num(env.get(k)) is not None and 0 < num(env.get(k)) <= lim for k, lim in KEEP_LIMITS):
        ws -= KEEP_MB
        counted.append("renderer keep limits")
    if (num(env.get("RX_VK_NOCPU_DEVICE")) or 0) != 0 and counts("RX_VK_NOCPU_DEVICE"):
        ws -= NOCPU_MB
        counted.append("NOCPU full move (H2's fixed build only)")
    return 2 * (ws + BEYOND_WS_MB) - shared, counted, notes


class Machine:
    """the PC as the gate reads it: headless_run's own figures (the guard's available memory, the process list)"""

    def __init__(self):
        self.hr = None

    def _hr(self):
        if self.hr is None:
            here = os.path.dirname(HEADLESS_RUN)   # (its own imports: scripts/win's modules, as when it runs)
            if here not in sys.path:
                sys.path.insert(0, here)
            spec = importlib.util.spec_from_file_location("headless_run_for_two_route", HEADLESS_RUN)
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            self.hr = mod
        return self.hr

    def avail_mb(self):
        """available physical memory in MB, or None when it cannot be read (not Windows)"""
        try:
            return self._hr().memory_status().ullAvailPhys / 2**20
        except Exception:
            return None

    def names(self):
        try:
            return [n for _, n in self._hr().processes()]
        except Exception:
            return None

    def sleep(self, s):
        time.sleep(s)


def gate(env, machine, look_s=10.0, guard_gb=GUARD_GB, carries=None):
    """(code, lines): 0 start, 2 start with a warning, 1 refused; the last line is the verdict"""
    pair, counted, notes = pair_need(env, carries)
    guard = guard_gb * 1024
    low, full = pair + guard, pair + guard + MARGIN_MB
    lines = ["two_route: RAM gate: %s" % n for n in notes]
    names = machine.names()
    running = sorted({n for n in (names or []) if any(fnmatch.fnmatch(n.lower(), p) for p in GAMES_AND_EMUS)})
    if running:
        return 1, lines + ["two_route: RAM gate: refused, %s running: the gate measures the PC with no game and no "
                           "emulator; start when it has ended" % ", ".join(running)]
    samples = []
    for i in range(max(0, int(look_s)) + 1):   # (one reading a second; the lowest counts)
        if i:
            machine.sleep(1.0)
        v = machine.avail_mb()
        if v is None:
            return 1, lines + ["two_route: RAM gate: refused, the available memory cannot be read here (headless_run "
                               "is Windows only)"]
        samples.append(v)
    lowest = min(samples)
    have = "%.1f GB available with no game (%s)" % (
        lowest / 1000, "one reading" if len(samples) == 1 else "the lowest of %d readings, 1 s apart" % len(samples))
    what = "the pair (%s) needs %.1f GB to start under the runners' %.1f GiB guard" % (
        ", ".join(counted) or "no memory cut", low / 1000, guard_gb)
    if lowest < low:
        verdict = (1, "refused, %s; %s - nothing started (close programs first; MEMORY_DIET.md \"Two port games on "
                      "this PC\")" % (have, what))
    elif lowest < full:
        verdict = (2, "WARNING, %s; %s, but under %.1f GB the guard will likely stop the run if other programs grow - "
                      "starting" % (have, what, full / 1000))
    else:
        verdict = (0, "%s; %s, and %.1f GB with a 1.5 GB margin - starting" % (have, what, full / 1000))
    return verdict[0], lines + ["two_route: RAM gate: " + verdict[1]]


def gate_for(a, rest, route_env=(), kj=None, machine=None):
    env, _ = env_of(getattr(a, "preset", None), getattr(a, "nocpu", False), rest, route_env)
    carries = build_carries(kj, env) if kj else None
    return gate(env, machine or Machine(), getattr(a, "ram_look", 10.0), guard_of(rest), carries)


def gate_cmd(a, rest, machine=None):
    route = load(a.route)[1]
    kj = kit_json(a.kit) if a.kit else None
    code, lines = gate_for(a, list(rest) + ["--runner-arg=" + r for r in route["runner"]], route["env"], kj, machine)
    for line in lines:
        print(line, flush=True)
    return 1 if code == 1 else 0


def show(a):
    ab, route = load(a.route)
    print("route %s:" % route["path"])
    for line in ab.route_text(route):
        print("    " + line)
    bar = [s["name"] for s in route["steps"] if s["name"].startswith("both_") and s["press"] is not None]
    print("barrier steps (both games pressed together): %s" % (", ".join(bar) or "NONE: each game presses on its own "
                                                               "clock, B --stagger s after A"))
    extra = sum((["--env", e] for e in route["env"]), []) + ["--runner-arg=" + r for r in route["runner"]]
    print("two_port.py run gets from the route: %s" % (subprocess.list2cmdline(extra) or "nothing extra"))
    return 0


def drive_cmd(a):
    ab, route = load(a.route)
    games, kj = games_for(a.kit, route, ab, a.run_a, a.run_b)
    print("two_route: driving %s on games A and B (user folders from %s)" % (route["path"], kj.get("user_from")),
          flush=True)
    try:
        states = drive(games, keep_runs=a.keep_runs, after_done=a.after_done)
    except KeyboardInterrupt:
        states = {g.tag: g.state for g in games}
    print(write_summary(os.path.join(a.kit, "route.txt"), games, route["path"]), end="")
    return 0 if all(s == "done" for s in states.values()) else 1


def run_cmd(a, rest, two_port=TWO_PORT, machine=None):
    ab, route = load(a.route)
    preset = sum((["--env", "%s=%s" % kv] for kv in env_of(getattr(a, "preset", None), getattr(a, "nocpu", False))[1]),
                 [])
    tail = list(rest) + ["--runner-arg=" + r for r in route["runner"]]
    code, lines = gate_for(a, preset + tail, route["env"], kit_json(a.kit), machine)
    for line in lines:
        print(line, flush=True)
    if code == 1:
        return 1
    games, kj = games_for(a.kit, route, ab)
    argv = [sys.executable, "-I", two_port, "run", "--kit", a.kit] + preset + list(rest)
    argv += sum((["--env", e] for e in route["env"]), []) + ["--runner-arg=" + r for r in route["runner"]]
    out_path = os.path.join(a.kit, "two_port_run.out")
    print("two_route: %s (its output: %s)" % (subprocess.list2cmdline(argv[1:]), out_path), flush=True)
    with open(out_path, "w") as out:
        p = subprocess.Popen(argv, cwd=REPO, stdout=out, stderr=subprocess.STDOUT, creationflags=NOWIN)
        try:
            drive(games, keep_runs=a.keep_runs, after_done=a.after_done, alive=lambda: p.poll() is None)
            code = p.wait()
        except KeyboardInterrupt:
            stop_runs(games, "interrupted")
            code = p.wait()
    print(write_summary(os.path.join(a.kit, "route.txt"), games, route["path"]), end="")
    check = os.path.join(a.kit, "check.txt")
    if os.path.exists(check) and os.path.getmtime(check) >= os.path.getmtime(out_path) - 5:
        print(open(check, encoding="utf-8", errors="replace").read(), end="")
    return code if code else (0 if all(g.state == "done" for g in games) else 1)


# ---- selftest: two synthetic games that answer the presses the way the port's log does ----
_ST_ROUTE = """# the casual match route's shape, times scaled down
step title  after 'codec: queued decode'  settle 0.3  timeout 5  press '0:A'
step cont   after 'ssl: handshake with-cert-buffer host=phx-'  quiet 0.3  settle 0.2  timeout 5  press '0:A'
step both_hub  after 'nvn: SetDepthBounds'  settle 0.3  timeout %s  press '0:MINUS,8:Y'
step join   after 'Dusk host: game -> Host type=0x32 size='  timeout 5
step go     after 'Dusk host: game -> Host type=0x47 size=4 data=00000000 '  timeout 5
"""


class FakeGame(threading.Thread):
    """a run folder whose game.log grows like the port's: title music, then a line per press it reads"""

    def __init__(self, runs, start_after, hub_after, never_hub=False, match=None):
        super().__init__(daemon=True)
        self.runs, self.start_after, self.hub_after, self.never_hub = runs, start_after, hub_after, never_hub
        self.match, self.stop = match, threading.Event()
        self.dir = None

    def wait_press(self, n, limit=20):
        end = time.time() + limit
        while time.time() < end and not self.stop.is_set():
            if os.path.exists(os.path.join(self.dir, "STOP")):
                return None
            with open(os.path.join(self.dir, "live_input.txt"), encoding="utf-8") as f:
                got = [ln for ln in f.read().split("\n") if ln]
            if len(got) >= n:
                return got[n - 1]
            time.sleep(0.05)
        return None

    def emit(self, text):
        with open(os.path.join(self.dir, "game.log"), "a", encoding="utf-8", newline="\n") as f:
            f.write("[hos MainThread] " + text + "\n")

    def run(self):
        time.sleep(self.start_after)
        self.dir = os.path.join(self.runs, time.strftime("%Y%m%d_%H%M%S") + "Z%03d" % int(time.time() * 1000 % 1000))
        os.makedirs(self.dir)
        open(os.path.join(self.dir, "live_input.txt"), "w").close()
        self.emit("vk: device up")
        time.sleep(0.3)
        self.emit("codec: queued decode 1")
        if self.wait_press(1) != "0:A":
            return
        for i in range(3):
            time.sleep(0.1)
            self.emit("ssl: handshake with-cert-buffer host=phx-%d" % i)
        if self.wait_press(2) != "0:A" or self.never_hub:
            return
        time.sleep(self.hub_after)
        self.emit("nvn: SetDepthBounds")
        if self.wait_press(3) != "0:MINUS,8:Y":
            return
        if self.match is not None:
            self.match.append(time.time())   # (this game's ticket)
            while len(self.match) < 2 and not self.stop.is_set():
                time.sleep(0.05)
        time.sleep(0.2)
        self.emit("Dusk host: game -> Host type=0x32 size=40 data=00")
        time.sleep(0.2)
        self.emit("Dusk host: game -> Host type=0x47 size=4 data=00000000 ")


def selftest_case(name, base, hub_a, hub_b, never_hub_b=False, barrier_timeout="5", expect=("done", "done"),
                  after_done=None):
    kit = os.path.join(base, name.replace(" ", "_"))
    games_json = {"games": {}}
    for tag in TAGS:
        os.makedirs(os.path.join(kit, tag, "work", "runs"))
        games_json["games"][tag] = {"work": os.path.join(kit, tag, "work")}
    with open(os.path.join(kit, "kit.json"), "w") as f:
        json.dump(games_json, f)
    rpath = os.path.join(kit, "test.route")
    with open(rpath, "w", encoding="utf-8") as f:
        f.write(_ST_ROUTE % barrier_timeout)
    ab, route = load(rpath)
    games, _ = games_for(kit, route, ab)
    match = []
    fakes = [FakeGame(games[0].runs_dir, 0.0, hub_a, match=match),
             FakeGame(games[1].runs_dir, 0.6, hub_b, never_hub=never_hub_b, match=match)]
    for fk in fakes:
        fk.start()
    states = drive(games, after_done=after_done, tick=0.05)
    for fk in fakes:
        fk.stop.set()
    summary = write_summary(os.path.join(kit, "route.txt"), games, rpath)
    bad = []
    got = tuple("done" if states[t] == "done" else states[t].split(" (")[0] for t in TAGS)
    if tuple(x.split(" at ")[0] if x != "done" else x for x in got) != expect:
        bad.append("states %s, expected %s" % (states, expect))
    if expect == ("done", "done"):
        ta, tb = games[0].pressed["both_hub"], games[1].pressed["both_hub"]
        if abs(ta - tb) > 0.2:
            bad.append("both_hub presses %.3f s apart" % abs(ta - tb))
        for g in games:   # (each game's title press keyed to its own log: B's comes ~0.6 s after A's)
            if g.times.get("title") is None or g.times["title"] < 0.5:
                bad.append("game %s title press at %s" % (g.tag, g.times.get("title")))
        if games[1].pressed["title"] - games[0].pressed["title"] < 0.4:
            bad.append("B's title press not on B's own clock")
        if not os.path.exists(os.path.join(games[0].run_dir(), "route.log")):
            bad.append("no route.log")
        if "barrier both_hub: presses" not in summary:
            bad.append("route.txt lacks the barrier line")
        if after_done is not None and not all(os.path.exists(os.path.join(g.run_dir(), "STOP")) for g in games):
            bad.append("--after-done wrote no STOP")
        if after_done is None and any(os.path.exists(os.path.join(g.run_dir(), "STOP")) for g in games):
            bad.append("a STOP without a stall")
    else:
        if not all(g.log and os.path.exists(os.path.join(g.run_dir(), "STOP")) for g in games):
            bad.append("a stall did not STOP both runs")
        if any("both_hub" in g.pressed for g in games):
            bad.append("a barrier press went out although the other game never got there")
    print("%s %s%s" % ("ok  " if not bad else "FAIL", name, "" if not bad else ": " + "; ".join(bad)), flush=True)
    return len(bad) > 0


_FAKE_TWO_PORT = """import json, os, sys, time
kit = sys.argv[sys.argv.index("--kit") + 1]
json.dump(sys.argv[1:], open(os.path.join(kit, "argv.json"), "w"))
time.sleep(0.5)
sys.exit(3)
"""


def selftest_run(base):
    """run: two_port.py run gets --kit, the arguments after `--`, the route's env / runner lines; its exit code wins"""
    kit = os.path.join(base, "run_cmd")
    for tag in TAGS:
        os.makedirs(os.path.join(kit, tag, "work", "runs"))
    with open(os.path.join(kit, "kit.json"), "w") as f:
        json.dump({"games": {t: {"work": os.path.join(kit, t, "work")} for t in TAGS}}, f)
    rpath, fake = os.path.join(kit, "t.route"), os.path.join(kit, "fake_two_port.py")
    with open(rpath, "w", encoding="utf-8") as f:
        f.write("env AG_TEST=1\nrunner --min-idle=0\nstep both_x after 'x' press '0:A'\n")
    with open(fake, "w", encoding="utf-8") as f:
        f.write(_FAKE_TWO_PORT)
    a = argparse.Namespace(kit=kit, route=rpath, keep_runs=False, after_done=None, preset=None, nocpu=False, ram_look=0)
    t = time.time()
    code = run_cmd(a, ["--plugin", "p.dll", "--budget", "60"], two_port=fake, machine=FakeMachine([20000]))
    argv = json.load(open(os.path.join(kit, "argv.json")))
    want = ["run", "--kit", kit, "--plugin", "p.dll", "--budget", "60", "--env", "AG_TEST=1", "--runner-arg=--min-idle=0"]
    ok = code == 3 and argv == want and time.time() - t < 10
    print("%s run: two_port.py run %s, exit %d%s" % ("ok  " if ok else "FAIL", " ".join(argv[3:]), code,
                                                     "" if ok else " (expected %s, exit 3)" % want), flush=True)
    bad = not ok
    # with the pair preset and --nocpu: the switch set goes first (an `--env` after `--` can still change a value)
    os.remove(os.path.join(kit, "argv.json"))
    a.preset, a.nocpu = "pair", True
    code = run_cmd(a, ["--plugin", "p.dll"], two_port=fake, machine=FakeMachine([16100]))
    argv = json.load(open(os.path.join(kit, "argv.json")))
    want = ["run", "--kit", kit] + sum((["--env", "%s=%s" % kv] for kv in PRESETS["pair"] + (NOCPU_ENV,)), []) + [
        "--plugin", "p.dll", "--env", "AG_TEST=1", "--runner-arg=--min-idle=0"]
    ok = code == 3 and argv == want
    print("%s run --preset pair --nocpu: two_port.py run gets the switch set first%s" % (
        "ok  " if ok else "FAIL", "" if ok else " (got %s)" % argv), flush=True)
    bad += not ok
    # a refused gate: two_port.py is not started
    os.remove(os.path.join(kit, "argv.json"))
    code = run_cmd(a, ["--plugin", "p.dll"], two_port=fake, machine=FakeMachine([14000]))
    ok = code == 1 and not os.path.exists(os.path.join(kit, "argv.json"))
    print("%s run: a refused gate starts nothing (exit %d)" % ("ok  " if ok else "FAIL", code), flush=True)
    return bad + (not ok)


class FakeMachine:
    """a synthetic PC for the gate: its available-memory readings (MB) in turn, and its process names"""

    def __init__(self, avail, names=("explorer.exe",)):
        self.avail, self.names_, self.reads, self.slept = list(avail), list(names), 0, 0.0

    def avail_mb(self):
        v = self.avail[min(self.reads, len(self.avail) - 1)] if self.avail else None
        self.reads += 1
        return v

    def names(self):
        return self.names_

    def sleep(self, s):
        self.slept += s


def selftest_gate(base):
    """the RAM gate: the marks per switch set, the three verdicts, the lowest reading, a running game or emulator, the
    guard from a runner argument, an `--env` that changes a preset value, and the build check of the kit"""
    bad = 0

    def check(name, ok, detail=""):
        print("%s gate: %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else ": " + detail), flush=True)
        return int(not ok)

    full_env = env_of("pair", True)[0]
    marks = {}
    for label, env in (("pair + nocpu", full_env), ("pair", env_of("pair")[0]), ("none", {})):
        pair = pair_need(env)[0]
        marks[label] = (pair + 3072, pair + 3072 + MARGIN_MB)
    want = {"pair + nocpu": (14525, 16025), "pair": (17289, 18789), "none": (17847, 19347)}
    bad += check("marks per set: %s" % ", ".join("%s %.1f / %.1f GB" % (k, v[0] / 1000, v[1] / 1000)
                                                 for k, v in marks.items()), marks == want, "expected %s" % want)
    prefix = {1: "two_route: RAM gate: refused, ", 2: "two_route: RAM gate: WARNING, ", 0: "two_route: RAM gate: "}
    cases = (("13.0 GB: refused", [13000], 1), ("15.0 GB: starts with a warning", [15000], 2),
             ("16.5 GB: starts", [16500], 0), ("the lowest of the readings counts", [17000, 14000, 17000], 1))
    for name, avail, code in cases:
        m = FakeMachine(avail)
        got, lines = gate(full_env, m, look_s=len(avail) - 1)
        ok = (got == code and len(lines) == 1 and m.reads == len(avail) and m.slept == len(avail) - 1
              and lines[0].startswith(prefix[code]) and (code == 1 or lines[0].endswith("- starting"))
              and (code != 0 or "WARNING" not in lines[0]))
        bad += check(name, ok, "code %d, %d reads: %s" % (got, m.reads, lines))
    got, lines = gate(full_env, FakeMachine([30000], names=("explorer.exe", "duskbloods_game.exe")), look_s=0)
    bad += check("a running game refuses", got == 1 and "duskbloods_game.exe" in lines[-1], str(lines))
    got, lines = gate(full_env, FakeMachine([30000], names=("Lichii.exe",)), look_s=0)
    bad += check("a running emulator refuses", got == 1 and "Lichii.exe" in lines[-1], str(lines))
    got, lines = gate(full_env, FakeMachine([]), look_s=0)
    bad += check("memory that cannot be read refuses", got == 1 and "cannot be read" in lines[-1], str(lines))
    rest = ["--plugin", "p.dll", "--runner-arg=--min-free-ram-gb=1.5"]
    got, lines = gate(full_env, FakeMachine([13500]), look_s=0, guard_gb=guard_of(rest))
    bad += check("a runner's --min-free-ram-gb=1.5 is the guard (13.5 GB: warning)", guard_of(rest) == 1.5 and got == 2,
                 str(lines))
    env = env_of("pair", True, ["--env", "RX_VK_CAP_SPARE_MB=64"])[0]
    bad += check("an `--env` after `--` changes a preset value (keep limits no longer counted)",
                 env["RX_VK_CAP_SPARE_MB"] == "64" and "renderer keep limits" not in pair_need(env)[1], str(env))
    # the build check: an exe without HOS_IMAGE_FILEVIEW and a DLL without RX_VK_NOCPU_DEVICE, then both with them
    kit = os.path.join(base, "gate_kit")
    work, work_a = os.path.join(kit, "src"), os.path.join(kit, "A", "work")
    os.makedirs(work)
    os.makedirs(work_a)
    kj = {"work": work, "games": {"A": {"work": work_a}}}
    with open(os.path.join(work, "duskbloods_game.build.json"), "w") as f:
        f.write('{"flags": "-O2 -DA64_WRITE_TRACK"}')
    for has in (False, True):
        with open(os.path.join(work_a, "duskbloods_game.exe"), "wb") as f:   # (the string across a 16 MB piece's end)
            f.write(b"\0" * ((16 << 20) - 5) + (b"HOS_IMAGE_FILEVIEW" if has else b"") + b"\0" * 64)
        with open(os.path.join(work_a, "afterglow_vk.dll"), "wb") as f:
            f.write(b"vk " + (b"RX_VK_NOCPU_DEVICE" if has else b""))
        carries = build_carries(kj, full_env)
        pair, counted, notes = pair_need(full_env, carries)
        want_pair = 11453 if has else 2 * (GAME_WS_MB - KEEP_MB + BEYOND_WS_MB) - SHARED_MB
        got, lines = gate(full_env, FakeMachine([16100]), look_s=0, carries=carries)
        ok = pair == want_pair and len(notes) == (0 if has else 2) and len(lines) == (1 if has else 3)
        ok = ok and got == (0 if has else 1)
        bad += check("a build %s the two switches: pair %d MB, %d note(s), %s" % (
            "with" if has else "without", pair, len(notes), "starts" if got == 0 else "refused"), ok, str(lines))
    return bad


def selftest(a):
    bad = 0
    # the real route parses and has its barrier
    ab, route = load(ROUTE)
    names = [s["name"] for s in route["steps"]]
    ok = "both_hub" in names and route["standin"] is None and names[-1] == "go"
    bad += not ok
    print("%s %s parses: %s" % ("ok  " if ok else "FAIL", os.path.basename(ROUTE), " ".join(names)), flush=True)
    with tempfile.TemporaryDirectory() as base:
        p = os.path.join(base, "solo.route")
        with open(p, "w", encoding="utf-8") as f:
            f.write("standin --solo\nstep a press '0:A'\n")
        try:
            load(p)
            ok = False
        except SystemExit:
            ok = True
        bad += not ok
        print("%s a `standin` line is refused" % ("ok  " if ok else "FAIL"), flush=True)
        bad += selftest_case("barrier, B reaches the hub 1.5 s after A", base, 0.2, 1.7)
        bad += selftest_case("barrier, B first", base, 1.5, 0.1)
        bad += selftest_case("after-done stops both", base, 0.2, 0.4, after_done=0.3)
        bad += selftest_case("B never reaches the hub", base, 0.2, 0.2, never_hub_b=True, barrier_timeout="1.5",
                             expect=("stalled", "stalled"))
        bad += selftest_run(base)
        bad += selftest_gate(base)
    print("two_route selftest: %s" % ("all ok" if not bad else "%d FAILED" % bad), flush=True)
    return 1 if bad else 0


def main():
    argv = sys.argv[1:]
    rest = []
    if "--" in argv:
        i = argv.index("--")
        argv, rest = argv[:i], argv[i + 1:]
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("command", choices=("show", "drive", "run", "gate", "selftest"))
    ap.add_argument("--kit")
    ap.add_argument("--route", default=ROUTE)
    ap.add_argument("--run-a")
    ap.add_argument("--run-b")
    ap.add_argument("--keep-runs", action="store_true", help="a stalled route does not end the runs")
    ap.add_argument("--after-done", type=float, help="STOP both runs S s after both routes are done")
    ap.add_argument("--preset", choices=sorted(PRESETS), help="run / gate: the memory switches for a pair run (pair: "
                    "HOS_IMAGE_FILEVIEW, the three renderer keep limits, HOS_MEM_REPORT)")
    ap.add_argument("--nocpu", action="store_true", help="run / gate: also RX_VK_NOCPU_DEVICE=1 (only with H2's fixed "
                    "build: the gate counts its full move)")
    ap.add_argument("--ram-look", type=float, default=10.0, help="run / gate: read the available memory this many s "
                    "(once a second) and take the lowest (default 10)")
    a = ap.parse_args(argv)
    if a.command == "selftest":
        return selftest(a)
    if a.command == "show":
        return show(a)
    if a.command == "gate":
        return gate_cmd(a, rest)
    if not a.kit:
        ap.error("--kit (two_port.py prepare's kit folder)")
    if a.command == "drive":
        return drive_cmd(a)
    if not rest:
        ap.error("run: two_port.py run's arguments after `--` (--plugin DLL --relay EXE ...)")
    return run_cmd(a, rest)


if __name__ == "__main__":
    sys.exit(main())
