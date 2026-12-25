"""Compile progress for build.py and build_vk.py: a weighted percent, an ETA and a JSON state file.

A target's weight is its source's bytes, so the 25 MB chunks that take a minute move the bar and a 40 KB host
file barely does. The ETA divides the weight left by the rate over the last WINDOW seconds of completions, so a
build that speeds up as the biggest chunks finish is followed. A seeded AFTERGLOW_OBJCACHE hit takes no time:
it counts as done but is never a rate sample, or its 0 s would read as an infinite rate.
"""
import collections
import json
import os
import signal
import sys
import threading
import time

WINDOW = 150.0               # (seconds of completions the rate averages over: longer than one 60-170 s chunk wave,
                             #  or the gap between waves swamps it, and still short enough to follow the host tail)
ENV = "AFTERGLOW_PROGRESS_JSON"   # (the --progress-json flag's default)


def weight(path):
    """A target's weight: its source's bytes (a file that cannot be read still counts once)."""
    try:
        return max(1, os.path.getsize(path))
    except OSError:
        return 1


def fmt_time(seconds):
    """13s, 2m10s, 1h05m: an ETA read at a glance."""
    s = int(round(seconds))
    if s < 60:
        return "%ds" % s
    if s < 3600:
        return "%dm%02ds" % (s // 60, s % 60)
    return "%dh%02dm" % (s // 3600, s % 3600 // 60)


class Compile:
    """One compile phase: what it has done, how fast, what is left. add() returns the line head to print."""

    def __init__(self, count, weight_total, target=None, jobs=0, path=None, clock=time.monotonic, step="compile"):
        self.count = count
        self.weight_total = float(weight_total) or float(count) or 1.0
        self.weight_done = 0.0
        self.compiled = 0.0   # (weight compiled, never seeded: what the rate is measured over)
        self.done = 0
        self.seeded = 0
        self.rate = 0.0
        self.eta = None
        self.step = step
        self.finished = False
        self.target = target
        self.jobs = jobs
        self.path = path
        self.clock = clock
        self.t0 = clock()
        self.samples = collections.deque([(self.t0, 0.0)])   # (time, weight compiled): the rate's window
        self.write()

    def plan(self, count, weight_total):
        """The size the scan found, when the scan runs after the object was made (t0 stays the phase's start)."""
        self.count = count
        self.weight_total = float(weight_total) or float(count) or 1.0
        self.write()
        return self

    def elapsed(self):
        return self.clock() - self.t0

    def percent(self):
        if self.count == 0:                  # (nothing to build: a launcher's bar is complete once the phase ends)
            return 100 if self.finished else 0
        return min(100, int(round(100.0 * self.weight_done / self.weight_total)))

    def add(self, weight, seeded=False, count=1):
        """Record finished target(s); returns `[ 12/85  14% ETA 4m02s]` for the caller's own line."""
        self.done += count
        self.weight_done += weight
        if seeded:
            self.seeded += 1
        else:
            self.compiled += weight
            self._sample(self.clock())
        left = max(0.0, self.weight_total - self.weight_done)
        self.eta = left / self.rate if self.rate > 0 else None
        self.write()
        return "[%3d/%3d %3d%% ETA %5s]" % (self.done, self.count, self.percent(),
                                            "--" if self.eta is None else fmt_time(self.eta))

    def _sample(self, now):
        """The rate over the completions of the last WINDOW seconds, from one older sample to now."""
        self.samples.append((now, self.compiled))
        keep = max(2, self.jobs + 1)     # (a pool's worth: a wave's gap must not shrink the window to the last burst)
        while len(self.samples) > keep and now - self.samples[1][0] >= WINDOW:
            self.samples.popleft()
        t0, w0 = self.samples[0]
        if now > t0:
            # (a window spanning an idle gap under-reads a pool that never stopped: never rate below the average)
            self.rate = max((self.compiled - w0) / (now - t0), self.compiled / (now - self.t0))

    def linking(self):
        """The link has begun: a launcher's bar stops at the step's end instead of waiting for a compile that is over."""
        self.step = "link"
        self.eta = None
        self.write()

    def finish(self):
        """The phase is over, even if a target vanished: the last state says so."""
        self.finished = True
        self.write()

    def state(self):
        """The JSON contract, and the same fields converter_progress.json has (step, done, total, percent)."""
        return {"step": self.step, "done": self.done, "total": self.count, "percent": self.percent(),
                "eta_seconds": None if self.eta is None else round(self.eta, 1),
                "elapsed": round(self.elapsed(), 1), "seeded": self.seeded, "jobs": self.jobs,
                "target": self.target, "finished": self.finished, "failed": False}

    def write(self):
        """The state as JSON. One warning, then nothing more."""
        if not self.path:
            return
        try:
            dump(self.path, self.state())
        except OSError as e:
            print("progress: cannot write %s (%s): no more JSON progress" % (self.path, e), file=sys.stderr)
            self.path = None


def dump(path, state):
    """By rename, so a reader never sees half a file."""
    tmp = "%s.tmp%d" % (path, os.getpid())
    try:
        with open(tmp, "w") as f:
            json.dump(state, f)
        for attempt in range(5):
            try:
                os.replace(tmp, path)
                break
            except PermissionError:
                if os.name != "nt" or attempt == 4:
                    raise
                time.sleep(0.01 * (attempt + 1))
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise


def cleanup_tmp(directory):
    """Remove interrupted temp staging files inside directory without touching valid build artifacts."""
    if not directory or not os.path.isdir(directory):
        return
    try:
        for name in os.listdir(directory):
            if ".tmp" in name:
                # only delete *.tmp or *.tmp<digits> staging files
                head, _, tail = name.rpartition(".tmp")
                if head and (tail == "" or tail.isdigit()):
                    try:
                        os.remove(os.path.join(directory, name))
                    except OSError:
                        pass
    except OSError:
        pass


def cleanup(path):
    """Remove transient progress JSON and its temp files without removing any build artifacts."""
    if not path:
        return
    try:
        os.remove(path)
    except OSError:
        pass
    d, base = os.path.split(path)
    if base:
        try:
            for name in os.listdir(d or "."):
                if name.startswith(base + ".tmp"):
                    try:
                        os.remove(os.path.join(d or ".", name))
                    except OSError:
                        pass
        except OSError:
            pass


def reset(path):
    """A run has begun: until its scan ends the file says so, not what the last run left (finished, maybe)."""
    if path:
        try:
            dump(path, {"step": "scan", "done": 0, "total": 0, "percent": 0, "eta_seconds": None, "elapsed": 0.0,
                        "seeded": 0, "jobs": 0, "target": None, "finished": False, "failed": False})
        except OSError:
            pass   # (Compile's first write warns)


def fail(path, code):
    """The run stopped with exit code `code`: its last state, marked failed."""
    if not path:
        return
    try:
        with open(path) as f:
            state = json.load(f)
    except (OSError, ValueError):
        state = {}
    state.update(finished=False, failed=True, exit_code=code)
    try:
        dump(path, state)
    except OSError:
        pass


def watch_parent(get_path=None):
    """Stop this process group on stdin EOF (launcher close, crash, or SIGKILL)."""
    if os.environ.get("AFTERGLOW_WATCH_STDIN") != "1":
        return
    try:
        watch_fd = os.dup(0)
        devnull = os.open(os.devnull, os.O_RDONLY)
        try:
            os.dup2(devnull, 0)
        finally:
            os.close(devnull)
    except OSError:
        return

    def _wait():
        try:
            while os.read(watch_fd, 64):
                pass
        except OSError:
            pass
        try:
            os.close(watch_fd)
        except OSError:
            pass
        if get_path is not None:
            cleanup(get_path())
        if os.name != "nt":
            for sig in (signal.SIGTERM, signal.SIGKILL):
                try:
                    os.killpg(0, sig)
                except OSError:
                    pass
                if sig == signal.SIGTERM:
                    time.sleep(0.15)
        os._exit(1)

    threading.Thread(target=_wait, name="parent-watch", daemon=True).start()
