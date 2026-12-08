"""Windows: interleaved A/B runs of build variants on the hidden desktop (AGENTS.md: 3 + 3 at least, same scene).

    python scripts/win/ab_run.py prepare <name> [--work <dir with the built exe>] [--env NAME=VALUE ...]
                                     (moves the exe and its map)
    python scripts/win/ab_run.py prepare <name> --like <variant> [--env NAME=VALUE ...]
                                     (an env arm: the variant's exe, map and build.json hardlinked, plus ab_env.txt)
    python scripts/win/ab_run.py run <nameA> [<nameB>] --question Q [--pairs 3] [--abba] [--lift-ab] [--budget 240]
                                     [--skip 60] [--from REGEX|MARK|r_<step>] [--window S] [--env NAME=VALUE ...]
                                     [--title-music] [--mark NAME[@N]=REGEX ...] [--span NAME=A:B ...]
                                     [--route FILE] [--sample NAME:DELAY:FOR] [--runner-arg=ARG ...] [--simulate]
    python scripts/win/ab_run.py report <run folder> ... [--skip S] [--from REGEX|MARK|r_<step>] [--window S]
                                     [--title-music] [--mark NAME[@N]=REGEX ...] [--span NAME=A:B ...] [--route FILE]
    python scripts/win/ab_run.py route <route file> [--folder RUN | --runs-dir DIR] [--keep-run] [--scan LOG ...]

A variant is a folder <WORK_DIR>/ab/<name>: duskbloods_game.exe (+ .map, + .build.json: knobs and the stamp of the
lifted C), the renderer DLL and SDL3.dll beside it, sa/image as a junction to the image of the lift it was built from,
the shader caches copied from the main work dir (warm for every variant), and optionally ab_env.txt: NAME=VALUE lines
given to that variant's runs only (headless_run hides the player's afterglow_env.txt, so an env arm needs this).
`prepare <name> --like base` with no --env is a clone of base: base vs that clone is the noise floor.
A and B must come from the same lifted C (same gen stamp; they may differ by build knobs and / or ab_env.txt), or with
--lift-ab from two lifts whose AG_LIFT_* knobs differ. `run` starts headless_run.py (it keeps its guards) for A, B,
A, B ... (--abba: A B, B A, ...) with the same switches; a run counts only when no other duskbloods_game.exe ran and
the build slot was free the whole time. --simulate prints each run's variant, exe and env and the runner command, and
starts nothing. Numbers per run, from the game's log after --skip seconds: fps (vi lines), GPU time a frame, and with
HOS_PROFILE the CPU split, as % of a core and as CPU ms a frame; then pooled per variant.

Times to markers (lower is better), in seconds after the game's start. The start is when game.log was made:
headless_run makes it just before the process.
- --title-music: t_title, the title music. It is the first 0.1 s of the muted audio dump (headless_run --audio-check,
  added to every run) whose loudest sample reaches 1000 of 32767. Everything before the music is silent, and the music
  fades in over ~0.5 s, reaching ~4000. Its time is the dump's place plus when the dump was opened (~2 s after the
  start). The dump runs at real time (191 s of dump in 193 s of run). `report --title-music` works on old run folders.
  Both arms then run the sound path (muted, as a player has it): their fps / CPU numbers are not comparable with a
  series without --title-music.
- --mark NAME=REGEX: t_NAME, the first game.log line that matches (NAME@N=REGEX: the Nth, e.g. the route's last
  press). game.log has no times of its own, so `run` reads the log as it grows, every 0.2 s. `report --mark` times a
  finished run from its shots instead (the png of each "vk: present N written" line; a line between two shots is
  placed by its byte offset): good to a second or two, and only with shots (RX_VK_SHOTS / the route's !shots).
  The speed series' marks (CONTINUE, hub, match load ...) are in notes/afterglow/SPEED.md step 0.
- --span NAME=A:B: span_NAME = t_B - t_A, with A and B mark names or title (e.g. CONTINUE -> the arrival line).

Routes (--route FILE, scripts/win/routes/*.route; one file for both arms): presses keyed to the game's own log
lines. Each step waits for its marker line in game.log (read live; optionally its nth match, a quiet time with no
further match, then a settle time) and appends its press to <run>/live_input.txt; a step without a press only checks
and times. t_r_<step> = when the step pressed (or its check passed); the run's "route" says done or where it stalled.
A stalled route ends its run (STOP file). The route's `env` lines go to every run, its `runner` lines to
headless_run.py. A route that presses buttons needs --runner-arg=--user-from=<a test user whose Terms of Service are
accepted>: a press must never land on the Terms screen. `route FILE --folder RUN` drives a run started by hand;
`route FILE` alone prints the steps.
A route with a `standin [ARG ...]` line (the stand-in Host route, casual_match.route) needs `run --standin DIR`: before
each run ab_run starts H3's stand-in servers fresh (scripts/online_standin.py start --dir DIR --beside, the line's
ARGs, then each --standin-arg, e.g. --standin-arg=--relay=<dusk-relay.exe> --standin-arg=--host=<rules>), gives the
game the settings of the stand-in's DIR/game_env.cmd as --env (their values are never printed), and stops the stand-in
after the run; the run's record names the stand-in's run folder (its front door / relay / Host logs). With --host the
game also needs the plugin: --env EDEN_NX2_PLUGIN=<dusk_plugin.dll>.
No B: a series of A alone (a measurement, e.g. in-match fps / CPU split; A may be a build folder such as the main
work dir). --sample NAME:DELAY:FOR: HOS_SAMPLE_ALL stack samples (host/win/prof.c, every 2 ms, every guest and
renderer thread) while <samples>.go exists, made DELAY s after mark or route step NAME (r_<step>) and removed FOR s
later; the samples go to <WORK_DIR>/ab/samples, and the report prints the prof_report.py line that names them (it
needs the map of the exe that ran: duskbloods_game_gui.map through the launcher; AFTERGLOW_LINK_MAP=1).
--from MARK: the clock starts at that mark's line (its NAME@N: the Nth). --from r_<step>: at a route step's line (a
check: its marker; a press: the last line read when it pressed), the same on every route that names its steps alike
(casual_match.route and bot_match_trace_free.route: `go` = phase I begun); `report --route FILE --from r_<step>` takes
the line from the run's route.log, else finds it in game.log (route_scan). `route FILE --scan LOG ...` lists each
step's line in finished logs, in order (a press: the game's `hid: live` line that took it; no clock replayed).
"""
import argparse
import array
import ctypes
import json
import os
import re
import shlex
import shutil
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import env  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
SLOT = r"C:\dusk\src\dusk-recomp\notes\afterglow\tools\build_slot.py"
BESIDE = ("SDL3.dll", "afterglow_vk.dll", "afterglow_vk.map")
CACHES = ("afterglow_programs.bin", "afterglow_programs.idx", "afterglow_pipelines.bin", "afterglow_pipeline_states.bin")
MAIN_WORK = r"C:\dusk\afterglow-work"
BUILT = ("duskbloods_game.exe", "duskbloods_game.map", "duskbloods_game.build.json")
ENV_FILE = "ab_env.txt"
ENV_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=")
STANDIN = os.path.join(os.path.dirname(HERE), "online_standin.py")   # (H3's stand-in servers, 127.0.0.1 only)
NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def ab_dir(name):
    """a variant's folder: <WORK_DIR>/ab/<name>, or the folder itself when name is a path to a build (for example the
    main work dir, for a series of one build: `run <folder> --route ...`)"""
    if os.path.isabs(name) and os.path.isdir(name):
        return name
    return os.path.join(env.WORK_DIR, "ab", name)


def label(name):
    return os.path.basename(os.path.normpath(name)) if os.path.isabs(name) else name


def variant_env(name):
    """the NAME=VALUE lines of the variant's ab_env.txt (none: [])"""
    try:
        with open(os.path.join(ab_dir(name), ENV_FILE), encoding="utf-8") as f:
            return [l.strip() for l in f if l.strip() and not l.lstrip().startswith("#")]
    except OSError:
        return []


def prepare(a):
    dst = ab_dir(a.name)
    bad = [kv for kv in a.env if not ENV_NAME.match(kv)]
    if bad:
        raise SystemExit("--env takes NAME=VALUE (NAME= removes NAME for this variant): %s" % ", ".join(bad))
    if a.like:   # (an env arm or a clone: the like variant's build, hardlinked; the variant's own caches and env)
        src = ab_dir(a.like)
        if not os.path.isfile(os.path.join(src, BUILT[0])):
            raise SystemExit("no variant %s (%s has no %s)" % (a.like, src, BUILT[0]))
        if os.path.normcase(os.path.abspath(src)) == os.path.normcase(os.path.abspath(dst)):
            raise SystemExit("--like names the variant itself")
        os.makedirs(os.path.join(dst, "sa"), exist_ok=True)
        for f in BUILT + BESIDE:
            if os.path.exists(os.path.join(src, f)):
                if os.path.exists(os.path.join(dst, f)):
                    os.remove(os.path.join(dst, f))
                os.link(os.path.join(src, f), os.path.join(dst, f))
        image = os.path.realpath(os.path.join(src, "sa", "image"))
    else:
        src = a.work or env.WORK_DIR
        os.makedirs(os.path.join(dst, "sa"), exist_ok=True)
        for f in BUILT:
            if os.path.exists(os.path.join(src, f)):
                if os.path.exists(os.path.join(dst, f)):
                    os.remove(os.path.join(dst, f))
                shutil.move(os.path.join(src, f), os.path.join(dst, f))
        for f in BESIDE:
            if not os.path.exists(os.path.join(dst, f)) and os.path.exists(os.path.join(src, f)):
                os.link(os.path.join(src, f), os.path.join(dst, f))
        own = os.path.join(src, "sa", "image")   # (the lift this exe was built from: its own image, else the main one)
        image = os.path.realpath(own) if os.path.isdir(own) else os.path.join(MAIN_WORK, "sa", "image")
    for f in CACHES:
        if os.path.exists(os.path.join(MAIN_WORK, f)):
            shutil.copy2(os.path.join(MAIN_WORK, f), os.path.join(dst, f))
    img = os.path.join(dst, "sa", "image")
    if os.path.isjunction(img) and os.path.normcase(os.path.realpath(img)) != os.path.normcase(image):
        subprocess.run(["cmd", "/c", "rmdir", img], check=True)   # (the link only; the image it points to stays)
    if not os.path.exists(img):
        subprocess.run(["cmd", "/c", "mklink", "/J", img, image], check=True, stdout=subprocess.DEVNULL)
    ef = os.path.join(dst, ENV_FILE)
    if a.env:
        with open(ef, "w", encoding="utf-8", newline="\n") as f:
            f.write("".join(kv + "\n" for kv in a.env))
    elif os.path.exists(ef):
        os.remove(ef)   # (prepare defines the variant: no --env, no env of its own)
    print("variant %s: %s%s; image %s; env: %s" % (a.name, dst, " (like %s)" % a.like if a.like else "",
                                                   os.path.realpath(img), " ".join(a.env) or "-"))


def game_pids():
    """every duskbloods_game*.exe (as headless_run's guard: duskbloods_game.exe, duskbloods_game_gui.exe ...)"""
    out = subprocess.run(["tasklist", "/FO", "CSV", "/NH"], capture_output=True, text=True).stdout
    pids = []
    for l in out.splitlines():
        f = l.split('","')
        n = f[0].strip('"').lower()
        if len(f) > 1 and n.startswith("duskbloods_game") and n.endswith(".exe"):
            pids.append(int(f[1]))
    return pids


def other_games(own_pid):
    return [p for p in game_pids() if p != own_pid]


def slot_busy():
    return subprocess.run([sys.executable, SLOT, "--status"], capture_output=True).returncode == 0


VI = re.compile(r"vi: (\d+) frames presented \(([\d.]+) fps over the last ([\d.]+) s")
GPU = re.compile(r"vk: GPU time ([\d.]+) ms a frame")
SPLIT = re.compile(r"cpu split \(% of a core\) over ([\d.]+) s: game (\d+) \(MainThread (\d+)\), render (\d+), host (\d+), all (\d+)")


def start_of(a):
    """--from as (compiled regex, n): a mark's name (its NAME@N=REGEX: the Nth matching line), else a regex (the
    first); a route step r_<step> as ("route", step): its line in each run (start_at)"""
    v = getattr(a, "start", None)
    if not v:
        return None
    marks = marks_of(a)
    if v in marks:
        return marks[v]
    if re.fullmatch(r"r_[A-Za-z0-9_]+", v):
        if v[2:] not in {st["name"] for st in route_of(a).get("steps", [])}:
            raise SystemExit("--from %s: a route step's name needs --route with a step %s" % (v, v[2:]))
        return "route", v[2:]
    try:
        return re.compile(v), 1
    except re.error as e:
        raise SystemExit("--from %s: %s" % (v, e))


def start_at(a, folder, rec=None):
    """--from for one run's metrics(): as start_of; a route step as ("line", N): the step's game.log line (the run's
    own l_r_<step>, else route_lines), None when the route did not get there"""
    s = start_of(a)
    if not s or s[0] != "route":
        return s
    if rec is not None and ("l_r_" + s[1]) in rec:
        return "line", rec["l_r_" + s[1]]
    return "line", route_lines(route_of(a), folder).get(s[1]) if folder else None


def from_text(a):
    v = getattr(a, "start", None)
    if not v:
        return "the start"
    s = start_of(a)
    if s[0] == "route":
        return "route step %s's line (a check: its marker line; a press: the last line read when it pressed)" % s[1]
    rx, n = s
    return "the %s line matching %r" % ("first" if n == 1 else "%d." % n, rx.pattern) + (
        " (mark %s)" % v if v in marks_of(a) else "")


def metrics(game_log, skip_s, start=None, window=0):
    """numbers of one run after skip_s seconds (the vi lines come every 5 s and set the clock); with start (a regex,
    or (compiled regex, n): the nth matching line, or ("line", N): line N, a route step's) the clock starts at that log
    line (nothing before it counts; ("line", None): the route did not get there, no numbers), with window only that
    many seconds after the skip count (the same stretch in every run)"""
    t = 0.0
    frames = secs = 0.0
    gpu, split = [], []
    if isinstance(start, str):
        start = (re.compile(start), 1)
    line_from = 0
    if start is not None and start[0] == "line":
        if start[1] is None:
            return {"seconds": 0.0, "fps": None, "gpu_ms": None, "from": "not reached"}
        line_from, start = start[1], None
    started, hits = start is None, 0
    with open(game_log, "rb") as f:
        for no, raw in enumerate(f, 1):
            if no <= line_from:
                continue
            line = raw.decode("utf-8", "replace")
            if not started:
                if start[0].search(line):
                    hits += 1
                    started = hits >= start[1]
                continue
            m = VI.search(line)
            if m:
                t += float(m.group(3))
                if t > skip_s and not (window and t > skip_s + window):
                    frames += float(m.group(2)) * float(m.group(3))
                    secs += float(m.group(3))
                continue
            if t <= skip_s or (window and t > skip_s + window):
                continue
            m = GPU.search(line)
            if m:
                gpu.append(float(m.group(1)))
                continue
            m = SPLIT.search(line)
            if m:
                split.append([float(x) for x in m.groups()])
    r = {"seconds": secs, "fps": frames / secs if secs else None, "gpu_ms": sum(gpu) / len(gpu) if gpu else None}
    if split:
        w = sum(s[0] for s in split)
        for i, k in enumerate(("game", "main", "render", "host", "all"), 1):
            r[k] = sum(s[0] * s[i] for s in split) / w
        r["split"] = "game %.0f (MainThread %.0f), render %.0f, host %.0f, all %.0f" % (
            r["game"], r["main"], r["render"], r["host"], r["all"])
        if r["fps"]:
            r["cpu_ms_frame"] = r["all"] / 100.0 / r["fps"] * 1000.0
            r["main_ms_frame"] = r["main"] / 100.0 / r["fps"] * 1000.0
    return r


def birth(path):
    st = os.stat(path)
    return getattr(st, "st_birthtime", st.st_ctime)   # (Windows: when the file was made)


TITLE_LOUD = 1000   # (of 32767: the dump is 0 before the title music, which fades in to ~4000 in ~0.5 s)


def wav_first_loud(path, threshold=TITLE_LOUD, step_s=0.1):
    """seconds into a PCM16 WAV of the first step_s window whose loudest sample reaches threshold (None: never)"""
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        return None
    pos, fmt, pcm = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", data, pos + 8)
        elif cid == b"data":   # (a dump cut by a kill may give its size as 0 or too large: to the end)
            pcm = data[pos + 8:pos + 8 + size] if size and pos + 8 + size <= len(data) else data[pos + 8:]
            break
        pos += 8 + size + (size & 1)
    if not fmt or pcm is None or fmt[0] != 1 or fmt[5] != 16 or not fmt[1] or not fmt[2]:
        return None
    s = array.array("h")
    s.frombytes(pcm[:len(pcm) & ~1])
    ch, rate = fmt[1], fmt[2]
    n = max(1, int(rate * step_s)) * ch
    for i in range(0, len(s) - n + 1, n):
        w = s[i:i + n]
        if max(w) >= threshold or -min(w) >= threshold:
            return i / ch / rate
    return None


def title_time(folder):
    """t_title: seconds from the start (game.log made) to the title music in audio.wav; None without a dump or music"""
    log, wav = os.path.join(folder, "game.log"), os.path.join(folder, "audio.wav")
    if not (os.path.exists(log) and os.path.exists(wav)):
        return None
    t = wav_first_loud(wav)
    return None if t is None else round(birth(wav) - birth(log) + t, 2)


def marks_of(a):
    """--mark NAME=REGEX / NAME@N=REGEX lines as {name: (compiled, n)}: the first (the Nth) matching line"""
    out = {}
    for m in getattr(a, "mark", []):
        head, _, rx = m.partition("=")
        name, _, nth = head.partition("@")
        if (not re.fullmatch(r"[A-Za-z0-9_]+", name) or not rx or name == "title" or name in out
                or (nth and not re.fullmatch(r"[1-9][0-9]*", nth))):
            raise SystemExit("--mark takes NAME=REGEX or NAME@N=REGEX (NAME: letters, digits, _; not title; each "
                             "name once; N: 1, 2, ...): %s" % m)
        try:
            out[name] = (re.compile(rx), int(nth or 1))
        except re.error as e:
            raise SystemExit("--mark %s: %s" % (m, e))
    return out


def spans_of(a):
    """--span NAME=A:B lines as [(name, a, b)], A and B marks or title"""
    known = set(marks_of(a)) | ({"title"} if getattr(a, "title_music", False) else set())
    known |= {"r_" + st["name"] for st in route_of(a).get("steps", [])}   # (a route's steps: r_<step>)
    out = []
    for s in getattr(a, "span", []):
        name, _, ab = s.partition("=")
        x, _, y = ab.partition(":")
        if not re.fullmatch(r"[A-Za-z0-9_]+", name) or x not in known or y not in known:
            raise SystemExit("--span takes NAME=A:B with A and B among the marks %s: %s" % (sorted(known), s))
        out.append((name, x, y))
    return out


def tail_marks(runs_dir, before, marks, stop, out):
    """(a thread during one run) the run's game.log read as it grows: t_<mark> = when the first (Nth) line matching
    each mark was seen, in seconds after game.log was made. The run's folder is the one that appears in runs_dir."""
    log, pos, buf = None, 0, b""
    left = dict(marks)
    seen = dict.fromkeys(marks, 0)
    while left:
        ending = stop.is_set()
        if log is None:
            try:
                new = sorted(set(os.listdir(runs_dir)) - before)
            except OSError:
                new = []
            if new and os.path.exists(os.path.join(runs_dir, new[-1], "game.log")):
                log = os.path.join(runs_dir, new[-1], "game.log")
                out["_t0"] = birth(log)
        if log:
            try:
                with open(log, "rb") as f:
                    f.seek(pos)
                    chunk = f.read()
            except OSError:
                chunk = b""
            now = time.time()
            pos += len(chunk)
            *lines, buf = (buf + chunk).split(b"\n")
            for raw in lines:
                line = raw.decode("utf-8", "replace")
                for name, (rx, n) in list(left.items()):
                    if rx.search(line):
                        seen[name] += 1
                        if seen[name] == n:
                            out["t_" + name] = round(now - out["_t0"], 2)
                            del left[name]
        if ending:
            break
        stop.wait(0.2)


# ---- routes: presses keyed to the game's own log lines (one file for both arms) ----
BUTTONS = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "LS", "RS", "LEFT", "UP", "RIGHT", "DOWN", "LUP",
           "LDOWN", "LLEFT", "LRIGHT", "RUP", "RDOWN", "RLEFT", "RRIGHT"}   # (host/nn_hid.c parse_presses)
COMMANDS = ("!dump", "!synclog", "!shots", "!rdoc", "!flasharm")          # (host/nn_hid.c live_input)
STEP_KEYS = {"after", "nth", "quiet", "settle", "timeout", "press"}
STEP_NAME = re.compile(r"[A-Za-z0-9_]+")


def press_ok(text):
    """a live_input.txt line: presses in HOS_INPUT_SCRIPT form ("0:MINUS,4:R/300,8:A+B") or one live command"""
    if text.startswith("!"):
        return text.split()[0] in COMMANDS
    for part in text.split(","):
        m = re.fullmatch(r"\s*\d+(?:\.\d+)?:([A-Z]+(?:\+[A-Z]+)*)(?:/\d+)?\s*", part)
        if not m or any(b not in BUTTONS for b in m.group(1).split("+")):
            return False
    return True


def load_route(path):
    """a route file (scripts/win/routes/*.route): `env NAME=VALUE` (every run that takes the route), `runner --ARG` (a
    headless_run.py argument) and `step NAME key value ...` lines, in order. Regexes in single quotes (no escapes).
    A step waits for its marker: the nth line matching `after` read after the step before it pressed (the first step:
    from the start); with `quiet S` also until S s pass with no further match (the end of a burst, e.g. a sign-in's
    connections); then `settle` s; then appends `press` to <run>/live_input.txt. No `after`: `settle` s after the step
    before. No `press`: a check (its time is recorded, nothing is pressed). A marker not reached within `timeout` s
    (from the step before) stops the route: nothing more is pressed."""
    steps, envs, runner, standin = [], [], [], None
    with open(path, encoding="utf-8") as f:
        for no, raw in enumerate(f, 1):
            where = "%s:%d" % (path, no)
            try:
                words = shlex.split(raw, comments=True, posix=True)
            except ValueError as e:
                raise SystemExit("%s: %s" % (where, e))
            if not words:
                continue
            if words[0] == "env" and len(words) == 2 and ENV_NAME.match(words[1]):
                envs.append(words[1])
                continue
            if words[0] == "runner" and len(words) == 2 and words[1].startswith("--"):
                runner.append(words[1])
                continue
            if words[0] == "standin":   # (the run needs the stand-in servers; ARGs for online_standin.py start)
                if standin is not None or not all(w.startswith("--") for w in words[1:]):
                    raise SystemExit("%s: one `standin [--ARG ...]` line (online_standin.py start arguments): %s"
                                     % (where, raw.strip()))
                standin = words[1:]
                continue
            if words[0] != "step" or len(words) < 2 or not STEP_NAME.fullmatch(words[1]) or len(words) % 2:
                raise SystemExit("%s: expected `env NAME=VALUE`, `runner --ARG`, `standin [--ARG ...]` or `step NAME "
                                 "key value ...`: %s" % (where, raw.strip()))
            kv = dict(zip(words[2::2], words[3::2]))
            bad = sorted(set(kv) - STEP_KEYS)
            if bad or len(kv) != (len(words) - 2) // 2:
                raise SystemExit("%s: unknown or repeated keys %s (keys: %s)" % (where, bad, ", ".join(sorted(STEP_KEYS))))
            s = {"name": words[1], "after": None, "nth": 1, "quiet": 0.0, "settle": 0.0, "timeout": 600.0,
                 "press": kv.get("press")}
            try:
                if "after" in kv:
                    s["after"] = re.compile(kv["after"])
                for k in ("quiet", "settle", "timeout"):
                    if k in kv:
                        s[k] = float(kv[k])
                s["nth"] = int(kv.get("nth", 1))
            except (re.error, ValueError) as e:
                raise SystemExit("%s: %s" % (where, e))
            if s["nth"] < 1 or min(s["quiet"], s["settle"]) < 0 or s["timeout"] <= 0:
                raise SystemExit("%s: nth >= 1, quiet / settle >= 0, timeout > 0" % where)
            if not s["after"] and (s["quiet"] or "nth" in kv or "timeout" in kv):
                raise SystemExit("%s: nth / quiet / timeout need `after`" % where)
            if s["press"] is not None and (not press_ok(s["press"]) or "\n" in s["press"]):
                raise SystemExit("%s: press %r: presses as \"<s>:<button>[+<button>][/<ms>],...\" with buttons %s, "
                                 "or one of %s" % (where, s["press"], " ".join(sorted(BUTTONS)), " ".join(COMMANDS)))
            if not s["after"] and s["press"] is None:
                raise SystemExit("%s: a step needs `after` or `press`" % where)
            if any(t["name"] == s["name"] for t in steps):
                raise SystemExit("%s: step %s twice" % (where, s["name"]))
            steps.append(s)
    if not steps:
        raise SystemExit("%s: no steps" % path)
    return {"path": os.path.abspath(path), "env": envs, "runner": runner, "standin": standin, "steps": steps}


def route_of(a):
    """the run's route ({} without --route), loaded once"""
    if not getattr(a, "route", None):
        return {}
    if not hasattr(a, "_route"):
        a._route = load_route(a.route)
    return a._route


def route_user(a):
    """a route that presses buttons runs only on a copied test user (--user-from) whose Terms of Service are accepted:
    a press must never land on the Terms screen (a fresh user gets it before CONTINUE)"""
    route = route_of(a)
    presses = [s for s in route.get("steps", []) if s["press"] is not None and not s["press"].startswith("!")]
    if presses and not any(x.startswith("--user-from") for x in list(route.get("runner", [])) + list(a.runner_arg)):
        raise SystemExit("the route %s presses buttons: give --runner-arg=--user-from=<a test user whose Terms of "
                         "Service are accepted> (its presses must never land on the Terms screen)" % route["path"])


def route_text(route):
    out = []
    for s in route["steps"]:
        when = ("the %s line matching %r%s" % ("first" if s["nth"] == 1 else "%d." % s["nth"], s["after"].pattern,
                                               ", then %g s with no further match" % s["quiet"] if s["quiet"] else "")
                if s["after"] else "the step before")
        out.append("%s: after %s, + %g s: %s%s" % (s["name"], when, s["settle"],
                                                   "press %r" % s["press"] if s["press"] is not None else "check only",
                                                   " (timeout %g s)" % s["timeout"] if s["after"] else ""))
    return out


def drive_route(route, runs_dir, before, stop, out, folder=None, stop_run=True):
    """(a thread during one run) the route on the run's game.log as it grows: each step's press is appended to
    <run>/live_input.txt once its marker (+ quiet + settle) is reached. out gets t_r_<step> (s after game.log was made,
    when the step pressed or its check passed), l_r_<step> (its game.log line: a check's marker line, a press the
    last line read when it pressed; --from r_<step> starts the clock after it) and "route": done / stalled at <step> /
    not finished. The run folder is `folder`, else the one that appears in runs_dir. A line counts once it ends
    ("\\n"). A step looks at the lines read after the step before it pressed; after a check (no press), at the lines
    after the check's marker line. <run>/route.log lists what it did, with the lines. A stalled route ends the run (a
    STOP file, headless_run's early end) with stop_run: the rest of its budget would measure the wrong screen."""
    log, pos, buf = None, 0, b""
    steps = route["steps"]
    k, armed, seen, marked, last, ready, nread, mline = 0, None, 0, None, None, None, 0, None
    queue, after = [], []   # ((line no, line) the step has not looked at yet; after its marker, a check hands them on)
    out["route"] = "not finished: 0 of %d steps" % len(steps)

    def note(text):
        try:
            with open(os.path.join(os.path.dirname(log), "route.log"), "a", encoding="utf-8") as f:
                f.write("%7.2f %s\n" % (time.time() - out["_t0"], text))
        except OSError:
            pass
    while k < len(steps):
        ending = stop.is_set()
        if log is None:
            if folder:
                cand = folder
            else:
                try:
                    new = sorted(set(os.listdir(runs_dir)) - before)
                except OSError:
                    new = []
                cand = os.path.join(runs_dir, new[-1]) if new else None
            if cand and os.path.exists(os.path.join(cand, "game.log")):
                log = os.path.join(cand, "game.log")
                out["_t0"], out["_log"] = birth(log), log
                armed = time.time()
                note("route %s: %d steps" % (route["path"], len(steps)))
        if log:
            try:
                with open(log, "rb") as f:
                    f.seek(pos)
                    chunk = f.read()
            except OSError:
                chunk = b""
            pos += len(chunk)
            *raw, buf = (buf + chunk).split(b"\n")
            queue += [(nread + i, r.decode("utf-8", "replace")) for i, r in enumerate(raw, 1)]
            nread += len(raw)
            now = time.time()
            s = steps[k]
            lines, queue = queue, []
            if s["after"] is not None and ready is None:
                for no, line in lines:
                    if marked is None:
                        if s["after"].search(line):
                            seen += 1
                            if seen == s["nth"]:
                                marked, last, mline = now, now, no
                                note("%s: marker (line %d): %s" % (s["name"], no, line.strip()[:160]))
                    else:
                        after.append((no, line))
                        if s["after"].search(line):
                            last = now   # (a further match: the burst goes on)
                if marked is not None and now - last >= s["quiet"]:
                    ready = now + s["settle"]
                elif now - armed > s["timeout"]:
                    out["route"] = "stalled at %s (%s %r within %g s)" % (
                        s["name"], "no quiet after" if marked else "no", s["after"].pattern, s["timeout"])
                    note(out["route"])
                    if stop_run:
                        with open(os.path.join(os.path.dirname(log), "STOP"), "w", encoding="utf-8") as f:
                            f.write("ab_run route: " + out["route"] + "\n")
                    break
            else:
                after += lines   # (lines during the settle)
                if ready is None:
                    ready = armed + s["settle"]   # (no marker: settle s after the step before)
            if ready is not None and now >= ready:
                if s["press"] is not None:
                    with open(os.path.join(os.path.dirname(log), "live_input.txt"), "a", encoding="utf-8",
                              newline="\n") as f:
                        f.write(s["press"] + "\n")
                out["t_r_" + s["name"]] = round(now - out["_t0"], 2)
                out["l_r_" + s["name"]] = nread if s["press"] is not None else mline
                note("%s: %s (line %d)" % (s["name"], "pressed %r" % s["press"] if s["press"] is not None
                                           else "check passed", out["l_r_" + s["name"]]))
                k += 1
                armed, seen, marked, last, ready, mline = now, 0, None, None, None, None
                queue, after = ([] if s["press"] is not None else after), []
                out["route"] = "done" if k == len(steps) else "not finished: %d of %d steps" % (k, len(steps))
                continue   # (the next step: the lines from now on, after a check also the ones after its marker)
        if ending:
            if log and k < len(steps):
                note("run ended: " + out["route"])
            break
        stop.wait(0.2)


HID = re.compile(r"hid: live (?:input at [\d.]+ s: \d+ presses \(([^)]*)\)|command at [\d.]+ s: (!\S+))")
NOTED = re.compile(r"^\s*-?[\d.]+ ([A-Za-z0-9_]+): (?:pressed .*|check passed) \(line (\d+)\)\s*$")


def last_press(text):
    """a press line's last button group ("0:MINUS,25:A" -> "A"), or a live command's name ("!shots")"""
    if text.startswith("!"):
        return text.split()[0]
    return re.sub(r"^\s*[\d.]+:", "", text.split(",")[-1]).split("/")[0].strip()


def route_scan(route, game_log):
    """a route on a finished game.log, with no clock: {"lines": {step: line}, "vi": {step: s on the vi clock},
    "route": done / stalled at <step>}. A check's line is its marker's (the nth match after the step before). A press's
    line is the game's own `hid: live ...` line that took it (the first after its marker, or after the step before,
    whose last button is the press's last): the next step looks after it. quiet / settle / timeout are not replayed
    (game.log has no times; the vi clock counts 5 s steps). For the order of a route's markers in old runs (`route FILE
    --scan LOG`), and --from r_<step> on a run folder that has no route.log."""
    steps = route["steps"]
    out = {"lines": {}, "vi": {}}
    k, seen, marked, t = 0, 0, None, 0.0
    with open(game_log, "rb") as f:
        for no, raw in enumerate(f, 1):
            if k == len(steps):
                break
            line = raw.decode("utf-8", "replace")
            m = VI.search(line)
            if m:
                t += float(m.group(3))
            s = steps[k]
            if s["after"] is not None and marked is None:
                if not s["after"].search(line):
                    continue
                seen += 1
                if seen < s["nth"]:
                    continue
                marked = no
                if s["press"] is not None:
                    continue
            elif s["press"] is not None:
                h = HID.search(line)
                if not h or last_press(h.group(1) if h.group(1) is not None else h.group(2)) != last_press(s["press"]):
                    continue
            else:
                continue
            out["lines"][s["name"]], out["vi"][s["name"]] = no, round(t, 1)
            k, seen, marked = k + 1, 0, None
    if k == len(steps):
        out["route"] = "done"
    else:
        s = steps[k]
        out["route"] = "stalled at %s (%s)" % (s["name"], (
            "no %r" % s["after"].pattern if s["after"] is not None and marked is None
            else "no `hid: live` line of its press %r after line %s" % (s["press"], marked or "-")))
    return out


def route_lines(route, folder):
    """{step: game.log line} of a finished run: from its route.log (drive_route's lines, as the run went), else
    route_scan on its game.log"""
    got = {}
    try:
        with open(os.path.join(folder, "route.log"), encoding="utf-8", errors="replace") as f:
            for line in f:
                m = NOTED.match(line)
                if m:
                    got[m.group(1)] = int(m.group(2))
    except OSError:
        pass
    names = [s["name"] for s in route["steps"]]
    if not got or not set(got) <= set(names):
        log = os.path.join(folder, "game.log")
        got = route_scan(route, log)["lines"] if os.path.exists(log) else {}
    return got


SHOT = re.compile(r"vk: present \d+ written to (.*\.png)")


def marks_from_shots(folder, marks):
    """t_<mark> of a finished run, after the fact: the run's shots (RX_VK_SHOTS: "vk: present N written to <png>"
    lines, the png's time) are the clock, and a matching line gets the time interpolated by its byte offset between
    the shots before and after it. Good to a second or two (shots every 2-5 s); the live times of `run` are the exact
    ones. None: not reached, or no shot after it (or none before it)."""
    log = os.path.join(folder, "game.log")
    if not marks or not os.path.exists(log):
        return {"t_" + k: None for k in marks}
    t0 = birth(log)
    shots, hits = [], {}
    seen = dict.fromkeys(marks, 0)
    off = 0
    with open(log, "rb") as f:
        for raw in f:
            line = raw.decode("utf-8", "replace")
            m = SHOT.search(line)
            if m:
                p = os.path.join(folder, "frames", os.path.basename(m.group(1).strip().replace("\\", "/")))
                if os.path.exists(p):
                    shots.append((off, os.stat(p).st_mtime - t0))
            for name, (rx, n) in marks.items():
                if name not in hits and rx.search(line):
                    seen[name] += 1
                    if seen[name] == n:
                        hits[name] = off
            off += len(raw)
    out = {}
    for name in marks:
        o, t = hits.get(name), None
        if o is not None:
            before = [s for s in shots if s[0] <= o]
            after = [s for s in shots if s[0] > o]
            if before and after:
                (a, ta), (b, tb) = before[-1], after[0]
                t = round(ta + (tb - ta) * (o - a) / max(1, b - a), 2)
        out["t_" + name] = t
    return out


def add_times(rec, a, folder, live):
    """the run's times to markers: the live ones (tail_marks; `report`: from the shots), the title music (from the
    dump), the spans"""
    for name in marks_of(a):
        rec["t_" + name] = live.get("t_" + name)
    if getattr(a, "title_music", False):
        rec["t_title"] = title_time(folder) if folder else None
    add_spans(rec, a)


def add_spans(rec, a):
    for name, x, y in spans_of(a):
        tx, ty = rec.get("t_" + x), rec.get("t_" + y)
        rec["span_" + name] = round(ty - tx, 2) if tx is not None and ty is not None else None


def runner_cmd(name, a, tag, samples=None, standin_env=None):
    """headless_run.py for one run of a variant: the route's env, the stand-in's game_env.cmd (standin_env), the common
    --env, then the variant's ab_env.txt (it wins); the route's runner arguments, then --runner-arg; with --sample,
    HOS_SAMPLE_ALL=<samples>"""
    route = route_of(a)
    cmd = [sys.executable, "-u", os.path.join(HERE, "headless_run.py"), "--work", ab_dir(name), "--budget", str(a.budget),
           "--question", "%s (H4 A/B, %s)" % (a.question, tag)]
    extra = list(route.get("runner", [])) + list(a.runner_arg)
    if getattr(a, "title_music", False) and "--audio-check" not in extra:
        extra.append("--audio-check")   # (the muted dump the title music is timed from)
    envs = list(route.get("env", [])) + ["%s=%s" % kv for kv in (standin_env or {}).items()] + list(a.env) + \
        variant_env(name)
    if samples:
        envs.append("HOS_SAMPLE_ALL=" + samples)
    return cmd + sum((["--env", e] for e in envs), []) + extra


def sample_spec(a):
    """--sample NAME:DELAY:FOR as (name, delay, seconds), or None"""
    v = getattr(a, "sample", None)
    if not v:
        return None
    m = re.fullmatch(r"([A-Za-z0-9_]+):(\d+(?:\.\d+)?):(\d+(?:\.\d+)?)", v)
    known = set(marks_of(a)) | {"r_" + st["name"] for st in route_of(a).get("steps", [])}
    if not m or m.group(1) not in known or float(m.group(3)) <= 0:
        raise SystemExit("--sample takes NAME:DELAY:FOR (s) with NAME among the marks / route steps %s: %s"
                         % (sorted(known), v))
    return m.group(1), float(m.group(2)), float(m.group(3))


def prof_cmd(name, samples):
    """the prof_report.py line that names a run's samples: the map of the exe that ran (duskbloods_game.exe, or
    duskbloods_game_gui.exe through the launcher: its own link, its own map), as the samples name it"""
    exe = "duskbloods_game.exe"
    try:
        with open(samples, encoding="utf-8", errors="replace") as f:
            for _, line in zip(range(5000), f):
                m = re.search(r"(duskbloods_game[A-Za-z0-9_]*\.exe)\+", line)
                if m:
                    exe = m.group(1)
                    break
    except OSError:
        pass
    mp = os.path.join(ab_dir(name), exe[:-4] + ".map")
    cmd = subprocess.list2cmdline([sys.executable, os.path.join(HERE, "prof_report.py"), "--map", mp, "--exe", exe,
                                   samples, "--top", "30"])
    return cmd if os.path.exists(mp) else cmd + "  (no %s yet: a relink of the same objects with " \
        "AFTERGLOW_LINK_MAP=1 writes it; until then the game's own frames stay RVAs)" % os.path.basename(mp)


def gate_samples(spec, sources, stop, go, out):
    """(a thread during one run) HOS_SAMPLE_ALL samples while <samples>.go exists: made `delay` s after the mark (t_NAME
    in one of the sources: tail_marks' or drive_route's), removed `for` s later or at the run's end"""
    name, delay, dur = spec
    on = None
    while not stop.is_set():
        t = next((d["t_" + name] for d in sources if d.get("t_" + name) is not None), None)
        t0 = next((d["_t0"] for d in sources if d.get("_t0")), None)
        if t is not None and t0 is not None:
            now = time.time() - t0
            if on is None and now >= t + delay:
                open(go, "w").close()
                on = now
                out["sample_from"] = round(now, 2)
            if on is not None and now >= t + delay + dur:
                os.remove(go)
                out["sample_to"] = round(now, 2)
                return
        stop.wait(0.2)
    if on is not None and os.path.exists(go):
        os.remove(go)
        out["sample_to"] = "run end"


def samples_path(name, tag):
    """where a run's HOS_SAMPLE_ALL samples go: <WORK_DIR>/ab/samples/<UTC>_<variant>_<tag>.txt"""
    return os.path.join(env.WORK_DIR, "ab", "samples", "%s_%s_%s.txt" % (
        time.strftime("%Y%m%d_%H%M%SZ", time.gmtime()), label(name), re.sub(r"[^A-Za-z0-9]+", "_", tag)))


def standin_plan(a):
    """(dir, start arguments) when the runs need the stand-in servers (the route's `standin` line, or --standin), else
    None. Refused: a `standin` route without --standin DIR; a Host route (--host) without EDEN_NX2_PLUGIN."""
    route = route_of(a)
    d = getattr(a, "standin", None)
    if route.get("standin") is None and not d:
        return None
    if not d:
        raise SystemExit("the route %s needs the stand-in servers: --standin <dir> (scripts/online_standin.py; with "
                         "--standin-arg=--relay=<dusk-relay.exe> --standin-arg=--host=<rules> for the Host)" % route["path"])
    args = ["--beside"] + list(route.get("standin") or []) + list(getattr(a, "standin_arg", None) or [])
    envs = list(route.get("env", [])) + list(a.env) + sum((variant_env(n) for n in variants(a)), [])
    if any(x == "--host" or x.startswith("--host=") for x in args) and not any(
            e.startswith("EDEN_NX2_PLUGIN=") and len(e) > len("EDEN_NX2_PLUGIN=") for e in envs):
        raise SystemExit("the stand-in's Host (--host) answers the game's plugin: --env EDEN_NX2_PLUGIN=<dusk_plugin.dll>")
    return os.path.abspath(d), args


def read_env_cmd(path):
    """{name: value} from the stand-in's game_env.cmd ('set NAME=VALUE', 'set "NAME=VALUE"'; 'set "NAME="' -> '', which
    headless_run's --env NAME= reads as: not set)"""
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = re.match(r'\s*set\s+"?([A-Za-z0-9_]+)=(.*?)"?\s*$', line, re.I)
            if m:
                out[m.group(1)] = m.group(2)
    return out


SET_LINE = re.compile(r'\bset\s+"?[A-Za-z0-9_]+=', re.I)


def standin_call(d, args, timeout=300):
    p = subprocess.run([sys.executable, "-I", STANDIN] + args[:1] + ["--dir", d] + args[1:], capture_output=True,
                       text=True, timeout=timeout, creationflags=NOWIN)
    # (`set NAME=VALUE` lines carry the test pass and ticket: never shown)
    return p.returncode, [l for l in (p.stdout + p.stderr).splitlines() if l.strip() and not SET_LINE.search(l)]


def standin_start(plan):
    """start the stand-in fresh for one run: {"env": game_env.cmd's settings, "run": its run folder}. RuntimeError
    when it does not come up (after a stop, so nothing it started is left running)."""
    d, args = plan
    try:
        code, lines = standin_call(d, ["start"] + args)
        if not any("READY" in l for l in lines):
            raise RuntimeError("the stand-in did not start (online_standin.py start --dir %s %s): %s" % (
                d, " ".join(args), " | ".join(lines[-6:])[:600]))
        st = {"env": read_env_cmd(os.path.join(d, "game_env.cmd")), "run": None}
    except (OSError, subprocess.SubprocessError, RuntimeError) as e:
        stopped = standin_stop(plan)
        raise RuntimeError("%s (%s)" % (e if isinstance(e, RuntimeError) else "the stand-in's start failed: %s" % e,
                                        stopped))
    try:
        with open(os.path.join(d, "standin.json"), encoding="utf-8") as f:
            st["run"] = json.load(f).get("run")
    except (OSError, ValueError):
        pass
    return st


def standin_stop(plan):
    try:
        code, lines = standin_call(plan[0], ["stop"], timeout=120)
        return "stopped" if code == 0 else "stop said: " + " | ".join(lines[-3:])[:300]
    except (OSError, subprocess.SubprocessError) as e:
        return "stop failed: %s" % e


def one_run(name, a, tag):
    plan = standin_plan(a)
    if not plan:
        return one_run_inner(name, a, tag, None)
    st = standin_start(plan)
    try:
        rec = one_run_inner(name, a, tag, st)
    finally:
        stopped = standin_stop(plan)
    rec["standin_run"], rec["standin_stop"] = st["run"], stopped
    return rec


def one_run_inner(name, a, tag, st):
    spec = sample_spec(a)
    samples = samples_path(name, tag) if spec else None
    if samples:
        os.makedirs(os.path.dirname(samples), exist_ok=True)
    cmd = runner_cmd(name, a, tag, samples, st["env"] if st else None)
    seen = {"games": False, "slot": False}
    stop = threading.Event()
    runs_dir = os.path.join(ab_dir(name), "runs")
    before = set(os.listdir(runs_dir)) if os.path.isdir(runs_dir) else set()
    live, rout, sout = {}, {}, {}
    threads = [threading.Thread(target=tail_marks, args=(runs_dir, before, marks_of(a), stop, live), daemon=True)]
    if route_of(a):
        threads.append(threading.Thread(target=drive_route, args=(route_of(a), runs_dir, before, stop, rout), daemon=True))
    if spec:
        threads.append(threading.Thread(target=gate_samples, args=(spec, (live, rout), stop, samples + ".go", sout),
                                        daemon=True))
    for t in threads:
        t.start()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def watch():   # (another game or a build during the run: the run does not count)
        time.sleep(5)
        own = None
        while not stop.is_set():
            pids = game_pids()
            if own is None and len(pids) == 1:
                own = pids[0]
            if len(pids) > 1:
                seen["games"] = True
            if slot_busy():
                seen["slot"] = True
            stop.wait(5)
    th = threading.Thread(target=watch, daemon=True)
    th.start()
    out = proc.communicate()[0]
    stop.set()
    th.join()
    for t in threads:
        t.join()
    folder = next((l.split(": ", 1)[1].strip() for l in out.splitlines() if l.startswith("run folder: ")), None)
    print("  %s %s: %s" % (tag, name, out.strip().splitlines()[-1] if out.strip() else "no output"), flush=True)
    rec = {"variant": name, "tag": tag, "folder": folder, "other_game": seen["games"], "build_slot": seen["slot"],
           "env": variant_env(name)}
    if route_of(a):
        rec["route"] = rout.get("route", "the run gave no game.log")
        for st in route_of(a)["steps"]:
            rec["t_r_" + st["name"]] = rout.get("t_r_" + st["name"])
            rec["l_r_" + st["name"]] = rout.get("l_r_" + st["name"])
    if spec:
        rec["samples"] = samples if os.path.exists(samples) else None
        rec["sampled"] = "%s..%s s" % (sout.get("sample_from", "-"), sout.get("sample_to", "-"))
    add_times(rec, a, folder, live)
    if folder and os.path.exists(os.path.join(folder, "game.log")):
        rec.update(metrics(os.path.join(folder, "game.log"), a.skip, start_at(a, folder, rec), a.window))
        with open(os.path.join(folder, "SUMMARY.txt"), "a", encoding="utf-8") as f:
            f.write("\nquestion (H4 A/B %s): %s\nnumbers: %s\n" % (tag, a.question, json.dumps(
                {k: (round(v, 3) if isinstance(v, float) else v) for k, v in rec.items()})))
    return rec


def pooled(recs):
    keys = ["fps", "gpu_ms", "all", "main", "cpu_ms_frame", "main_ms_frame"]
    keys += sorted({k for r in recs for k in r if k.startswith(("t_", "span_"))})   # (times to markers)
    out = {}
    for k in keys:
        v = [r[k] for r in recs if r.get(k) is not None]
        if v:
            m = sum(v) / len(v)
            sd = (sum((x - m) ** 2 for x in v) / (len(v) - 1)) ** 0.5 if len(v) > 1 else 0.0
            out[k] = (m, sd, len(v))
    return out


def build_info(name):
    try:
        with open(os.path.join(ab_dir(name), "duskbloods_game.build.json")) as f:
            return json.load(f)
    except OSError:
        return {}


def variants(a):
    return [a.a] + ([a.b] if a.b else [])


def pair_check(a):
    """why A and B are no valid pair (None: valid). One lift (same gen stamp): any build knobs and / or ab_env.txt,
    or none (the noise floor); two lifts only with --lift-ab and different AG_LIFT_* knobs (lifter/codegen.py).
    No B: a series of one build (a measurement, not a comparison)."""
    if not a.b:
        if not os.path.isfile(os.path.join(ab_dir(a.a), BUILT[0])):
            return "no build %s (%s has no %s)" % (a.a, ab_dir(a.a), BUILT[0])
        return None
    if a.a == a.b:
        return "A and B are one variant (for the noise floor: prepare <name> --like %s)" % a.a
    for n in (a.a, a.b):
        if not os.path.isfile(os.path.join(ab_dir(n), BUILT[0])):
            return "no variant %s (%s)" % (n, ab_dir(n))
    ga, gb = build_info(a.a).get("gen"), build_info(a.b).get("gen")
    la, lb = build_info(a.a).get("lift_knobs"), build_info(a.b).get("lift_knobs")
    if ga and ga == gb:
        return None   # (one lifted C: the arms differ by build knobs and / or their ab_env.txt, also under --lift-ab)
    if a.lift_ab:
        if not la or not lb or la == lb:
            return "--lift-ab needs two lifts with different AG_LIFT_* knobs (%s / %s)" % (la, lb)
        return None
    return "%s and %s are not built from the same lifted C (gen %s / %s)" % (a.a, a.b, ga, gb)


def order(a):
    for i in range(a.pairs):
        if not a.b:
            yield a.a, "%s run %d" % (label(a.a), i + 1)
            continue
        for name in ((a.a, a.b) if i % 2 == 0 else (a.b, a.a)) if a.abba else (a.a, a.b):
            yield name, "%s pair %d" % (label(name), i + 1)


def simulate(a):
    why = pair_check(a)
    print("%s: %s" % ("pair" if a.b else "series of one build", "valid" if not why else "REFUSED: " + why))
    for n in variants(a):
        bi = build_info(n)
        print("  %s: gen %s, knobs %s, lift %s, env %s" % (n, bi.get("gen"), bi.get("knobs") or "-",
                                                         bi.get("lift_knobs") or "-", " ".join(variant_env(n)) or "-"))
    print("measured: from %s + %g s, %s" % (from_text(a), a.skip, "%g s" % a.window if a.window else "to the end"))
    route, spec = route_of(a), sample_spec(a)
    if route:
        print("route %s (env %s; runner %s):" % (route["path"], " ".join(route["env"]) or "-",
                                                  " ".join(route["runner"]) or "-"))
        for line in route_text(route):
            print("    " + line)
    plan = standin_plan(a)
    if plan:
        ge = os.path.join(plan[0], "game_env.cmd")
        names = sorted(read_env_cmd(ge)) if os.path.exists(ge) else []
        print("stand-in, fresh for each run: %s start --dir %s %s; stopped after the run. The game gets "
              "%s's settings as --env (values not printed): %s" % (
                  STANDIN, plan[0], " ".join(plan[1]), ge,
                  " ".join(names) if names else "(written by the first start)"))
    if spec:
        print("samples (HOS_SAMPLE_ALL, every 2 ms, all guest and renderer threads): from t_%s + %g s for %g s; "
              "into %s" % (spec[0], spec[1], spec[2], os.path.join(env.WORK_DIR, "ab", "samples")))
    marks, spans = marks_of(a), spans_of(a)
    print("times (s after game.log is made): %s" % ("; ".join(
        (["t_title: first 0.1 s of audio.wav with a sample >= %d (--audio-check added)" % TITLE_LOUD]
         if a.title_music else []) +
        ["t_%s: %s line matching %r" % (k, "first" if n == 1 else "%d." % n, rx.pattern) for k, (rx, n) in marks.items()] +
        ["t_r_%s: when route step %s pressed or passed" % (st["name"], st["name"]) for st in route.get("steps", [])] +
        ["span_%s: t_%s - t_%s" % (n, y, x) for n, x, y in spans]) or "none"))
    busy = other_games(None), slot_busy()
    print("now: %s; build slot %s (a real series %s)" % (
        "%d other duskbloods_game.exe" % len(busy[0]) if busy[0] else "no other game", "busy" if busy[1] else "free",
        "would be refused" if any(busy) or why else "may start"))
    for k, (name, tag) in enumerate(order(a), 1):
        cmd = runner_cmd(name, a, tag, samples_path(name, tag) if spec else None)
        env_kv = [cmd[i + 1] for i, x in enumerate(cmd) if x == "--env"]
        print("run %d: %s, exe %s" % (k, tag, os.path.join(ab_dir(name), BUILT[0])))
        print("    env: %s%s" % (" ".join(env_kv) or "-", " + the stand-in's game_env.cmd" if plan else ""))
        print("    " + subprocess.list2cmdline(cmd))
    print("simulated: nothing started, nothing written")
    return 0 if not why else 1


def run(a):
    if not a.question:
        raise SystemExit("--question: every run names its question")
    if a.simulate:
        return simulate(a)
    why = pair_check(a)
    if why:
        raise SystemExit("refused: " + why)
    if other_games(None) or slot_busy():
        raise SystemExit("refused: another duskbloods_game.exe runs or the build slot is busy (timed runs run alone)")
    recs = []
    for name, tag in order(a):
        try:
            recs.append(one_run(name, a, tag))
        except RuntimeError as e:   # (the stand-in did not start: no run made)
            print("  %s %s: %s; stopping" % (tag, name, e))
            return report_recs(recs, a)
        if recs[-1].get("seconds", 0) == 0:
            print("  run gave no numbers: stopping (%s)" % recs[-1].get("folder"))
            return report_recs(recs, a)
    return report_recs(recs, a)


def report_recs(recs, a):
    ok = [r for r in recs if not r["other_game"] and not r["build_slot"] and r.get("seconds")]
    lines = ["%s: %s (gen %s; %s)" % ("A/B" if a.b else "series", a.question, build_info(a.a).get("gen"), "; ".join(
        "%s: %s" % (label(n), build_info(n).get("knobs")) for n in variants(a)))]
    if getattr(a, "lift_ab", False):
        lines.append("  lifts: %s: %s; %s: %s" % (a.a, build_info(a.a).get("lift_knobs"), a.b,
                                                  build_info(a.b).get("lift_knobs")))
    lines.append("  env: every run %s; %s" % (" ".join(a.env) or "-", "; ".join(
        "%s: %s" % (label(n), " ".join(variant_env(n)) or "-") for n in variants(a))))
    lines.append("  measured: from %s + %g s, %s" % (from_text(a), a.skip, "%g s" % a.window if a.window else "to the end"))
    if route_of(a):
        lines.append("  route: %s" % route_of(a)["path"])
    for r in recs:
        lines.append("  %-10s %s fps %s, gpu %s ms, cpu %s ms/frame (main %s)%s" % (
            label(r["variant"]), os.path.basename(r["folder"] or "-"), _f(r.get("fps")), _f(r.get("gpu_ms")),
            _f(r.get("cpu_ms_frame")), _f(r.get("main_ms_frame")),
            "" if r in ok else "  NOT COUNTED (%s)" % ("other game" if r["other_game"] else "build" if r["build_slot"]
                                                       else "no numbers")))
        if r.get("split"):
            lines.append("  %-10s   cpu split (%% of a core): %s" % ("", r["split"]))
        if "route" in r:
            lines.append("  %-10s   route: %s" % ("", r["route"]))
        if r.get("standin_run") or r.get("standin_stop"):
            lines.append("  %-10s   stand-in: %s (%s)" % ("", r.get("standin_run") or "-", r.get("standin_stop")))
        times = times_text(r)
        if times:
            lines.append("  %-10s   times (s after the start): %s" % ("", times))
        if "samples" in r:
            lines.append("  %-10s   samples %s: %s" % ("", r["sampled"], prof_cmd(r["variant"], r["samples"])
                                                       if r["samples"] else "none written"))
    for name in variants(a):
        p = pooled([r for r in ok if r["variant"] == name])
        lines.append("  pooled %-10s " % label(name) + ", ".join("%s %.3f +- %.3f (n %d)" % (k, m, sd, n) for k, (m, sd, n) in p.items()))
    text = "\n".join(lines)
    print(text)
    out = os.path.join(env.WORK_DIR, "ab", "results.txt")
    os.makedirs(os.path.dirname(out), exist_ok=True)   # (a series of a build folder alone may come first)
    with open(out, "a", encoding="utf-8") as f:
        f.write(time.strftime("%Y-%m-%d %H:%M:%SZ ", time.gmtime()) + text + "\n\n")
    return 0


def _f(v):
    return "-" if v is None else "%.2f" % v


def times_text(r):
    """a run's times to markers, e.g. "t_title 98.80, t_hub -, span_load 12.40" (- = not reached)"""
    ks = [k for k in r if k.startswith("t_")] + [k for k in r if k.startswith("span_")]
    return ", ".join("%s %s" % (k, _f(r[k])) for k in ks)


def report(a):
    """numbers of finished run folders (also old ones); times: the title music from the dump, the marks from the
    shots (marks_from_shots: a second or two; `run` times them live)"""
    marks = marks_of(a)
    for folder in a.folders:
        rec = metrics(os.path.join(folder, "game.log"), a.skip, start_at(a, folder), a.window)
        rec.update(marks_from_shots(folder, marks))
        if a.title_music:
            rec["t_title"] = title_time(folder)
        add_spans(rec, a)
        nums = {k: (round(v, 3) if isinstance(v, float) else v) for k, v in rec.items()
                if not k.startswith(("t_", "span_"))}
        print(folder, json.dumps(nums))
        times = times_text(rec)
        if times:
            print("  times (s after the start%s): %s" % (", marks from the shots" if marks else "", times))


def route_cmd(a):
    """drive a route on a run started by hand (headless_run.py with the route's env and runner arguments): --folder
    RUN, or --runs-dir DIR (the next run folder that appears there). Without either: print what the run needs."""
    route = load_route(a.route)
    print("route %s:" % route["path"])
    for line in route_text(route):
        print("    " + line)
    if getattr(a, "scan", None):
        bad = 0
        for p in a.scan:
            log = os.path.join(p, "game.log") if os.path.isdir(p) else p
            r = route_scan(route, log)
            print("%s: %s" % (log, r["route"]))
            for st in route["steps"]:
                if st["name"] in r["lines"]:
                    print("    %-8s line %8d   vi %6.1f s" % (st["name"], r["lines"][st["name"]], r["vi"][st["name"]]))
            bad += r["route"] != "done"
        return 1 if bad else 0
    need = sum((["--env", e] for e in route["env"]), []) + route["runner"]
    print("the run needs: headless_run.py %s" % (subprocess.list2cmdline(need) or "(nothing extra)"))
    if route["standin"] is not None:
        print("and the stand-in servers first: %s start --dir <dir> --beside %s (+ --relay / --host for the Host), "
              "their <dir>\\game_env.cmd settings given to headless_run.py as --env" % (STANDIN, " ".join(route["standin"])))
    if not a.folder and not a.runs_dir:
        return 0
    stop, out = threading.Event(), {}
    before = set(os.listdir(a.runs_dir)) if a.runs_dir and os.path.isdir(a.runs_dir) else set()
    th = threading.Thread(target=drive_route, args=(route, a.runs_dir, before, stop, out, a.folder, not a.keep_run),
                          daemon=True)
    th.start()
    try:
        while th.is_alive():   # (until the route is done or stalled, or the run has ended: summary.json is last)
            run_dir = a.folder or (os.path.dirname(out.get("_log", "")) if out.get("_log") else None)
            if run_dir and os.path.exists(os.path.join(run_dir, "summary.json")):
                stop.set()
            th.join(1.0)
    except KeyboardInterrupt:
        stop.set()
        th.join()
    print("route: %s; %s" % (out.get("route"), ", ".join(
        "%s %s" % (k, _f(v)) for k, v in out.items() if k.startswith("t_r_")) or "no step reached"))
    return 0 if out.get("route") == "done" else 1


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("prepare")
    s.add_argument("name")
    s.add_argument("--work", help="the dir with the built exe (default WORK_DIR); its sa/image is the variant's image")
    s.add_argument("--like", help="an existing variant: its exe, map and build.json hardlinked (an env arm, or a clone)")
    s.add_argument("--env", action="append", default=[], metavar="NAME=VALUE",
                   help="this variant's runs only (ab_env.txt; NAME= removes NAME); none: the variant has no env")
    s = sub.add_parser("run")
    s.add_argument("a", help="a variant (or a build folder, e.g. the main work dir)")
    s.add_argument("b", nargs="?", help="the other variant; none: a series of A alone (a measurement)")
    s.add_argument("--question", required=True)
    s.add_argument("--pairs", type=int, default=3, help="pairs (without B: runs)")
    s.add_argument("--abba", action="store_true", help="A B, B A, A B ... instead of A B, A B ...")
    s.add_argument("--lift-ab", action="store_true",
                   help="A and B are two lifts that differ by their AG_LIFT_* knobs (build.json lift_knobs), not one lift")
    s.add_argument("--budget", type=int, default=240)
    s.add_argument("--skip", type=float, default=60, help="seconds of each run left out (boot, loading)")
    s.add_argument("--from", dest="start", help="regex, a --mark name (its Nth line) or a route step r_<step> (its "
                                                "line): the clock starts at that game.log line (in-game: the scene's "
                                                "arrival line; --skip counts from there)")
    s.add_argument("--window", type=float, default=0, help="seconds measured after the skip (0: to the end)")
    s.add_argument("--env", action="append", default=[], help="NAME=VALUE for every run (a variant's ab_env.txt wins)")
    s.add_argument("--runner-arg", action="append", default=[],
                   help="passed to headless_run.py; write it as --runner-arg=--user-from=<dir>")
    s.add_argument("--title-music", action="store_true",
                   help="t_title: seconds from the start to the title music (muted audio dump; adds --audio-check)")
    s.add_argument("--mark", action="append", default=[], metavar="NAME[@N]=REGEX",
                   help="t_NAME: seconds from the start to the first (Nth) game.log line matching REGEX (log read live)")
    s.add_argument("--span", action="append", default=[], metavar="NAME=A:B",
                   help="span_NAME = t_B - t_A (A, B: mark names or title)")
    s.add_argument("--route", help="a route file (scripts/win/routes): presses at the game's own log lines, the "
                                   "same for every run; times t_r_<step>")
    s.add_argument("--standin", metavar="DIR", help="start H3's stand-in servers in DIR fresh before each run (--beside), "
                                                     "give the game DIR\\game_env.cmd's settings, stop them after; "
                                                     "a route with a `standin` line needs it")
    s.add_argument("--standin-arg", action="append", default=[], metavar="ARG",
                   help="for online_standin.py start; write it as --standin-arg=--host=<rules> (repeat)")
    s.add_argument("--sample", metavar="NAME:DELAY:FOR",
                   help="HOS_SAMPLE_ALL stack samples (every 2 ms) from DELAY s after mark / route step NAME (r_<step>) "
                        "for FOR s; keep them out of the measured stretch (they cost frames)")
    s.add_argument("--simulate", "--dry-run", action="store_true",
                   help="print each run's variant, exe, env and runner command; start nothing")
    s = sub.add_parser("report")
    s.add_argument("folders", nargs="+")
    s.add_argument("--skip", type=float, default=60)
    s.add_argument("--from", dest="start")
    s.add_argument("--window", type=float, default=0)
    s.add_argument("--title-music", action="store_true", help="t_title from each folder's audio.wav")
    s.add_argument("--mark", action="append", default=[], metavar="NAME[@N]=REGEX",
                   help="t_NAME from the run's shots (a second or two): the first (Nth) game.log line matching REGEX")
    s.add_argument("--span", action="append", default=[], metavar="NAME=A:B", help="span_NAME = t_B - t_A")
    s.add_argument("--route", help="the route the runs took: --from r_<step> = that step's line (the run's route.log, "
                                   "else found in its game.log)")
    s = sub.add_parser("route")
    s.add_argument("route")
    s.add_argument("--scan", nargs="+", metavar="LOG", help="finished game.logs (or run folders): each step's line and "
                                                            "time on the vi clock, in order, with no clock replayed")
    s.add_argument("--folder", help="the run's folder (headless_run.py printed it as 'run folder: ...')")
    s.add_argument("--runs-dir", help="wait for the next run folder that appears here (<work>\\runs)")
    s.add_argument("--keep-run", action="store_true", help="a stalled route leaves the run running (no STOP file)")
    a = p.parse_args()
    if a.cmd in ("run", "report"):
        marks_of(a), spans_of(a), start_of(a)   # (a bad --mark / --span / --from stops here, before any run)
    if a.cmd == "run":
        route_of(a), sample_spec(a), standin_plan(a), route_user(a)   # (a bad route file / --sample / stand-in too)
    return {"prepare": prepare, "run": run, "report": report, "route": route_cmd}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main() or 0)
