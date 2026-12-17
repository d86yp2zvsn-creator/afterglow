"""Two port instances on this PC in one match (loopback only): the kit for H1's run, and its check.

    python tools/bridge/two_port.py prepare --kit <dir> --work <build dir> --user-from <test user folder>
    python tools/bridge/two_port.py run --kit <dir> --plugin <dusk_plugin.dll> --relay <dusk-relay.exe>
           [--src <stand-in source>] [--budget 900] [--question "..."] [--stagger 20] [--windowed]
           [--script-a "40:A"] [--script-b "..."] [--runner-arg=--min-idle=60 ...] [--host <rules file>]
    python tools/bridge/two_port.py press --kit <dir> [--game A|B|both] "<presses>"   (while run runs)
    python tools/bridge/two_port.py check --kit <dir> [--run-a <run dir> --run-b <run dir> --standin-run <dir>]
    python tools/bridge/two_port.py selftest --kit <dir> --relay <dusk-relay.exe> [--src DIR] [--relay-fixture LOG]
           [--host <rules file>]

prepare: each game gets its own folder <kit>/A|B/work (hardlinks of the build's .exe / .dll files, of the files the
game only reads beside them (SHIPPED) and of sa/image/*; copies of its caches (CACHES: shader programs, pipeline notes
and states, the Vulkan pipeline cache afterglow_vk_pipelines.bin), language.txt and afterglow_options.ini: two games
never write the same cache or log, and both start as warm as the build folder - prepare again after a run warmed it)
and its own test user folder <kit>/A|B/user (a copy of --user-from; the save and its account stay as they
are; B's copy has no pseudo_device_id, so the port makes B its own random one).

run (H1's run; never while another stand-in holds the ports it needs): starts scripts/online_standin.py --two --beside
(always beside: front door 28443, relay 27040, stub 127.0.0.10; a test never takes 18443) with matchmaking of exactly 2
in <kit>/standin and one scripts/win/headless_run.py per
game (the dusk-win runner: --user-from, --second; private desktop, guards), each with its game_env_A / _B.cmd
(A: 127.0.0.1, default forcing, NPLN code 100000000001; B: HOS_LOOPBACK_IP + EDEN_NX2_BIND_IP 127.0.0.2,
AG_PLUGIN_NET=1, code 100000000002, HOS_NSA_ID) and EDEN_NX2_PLUGIN. B starts --stagger seconds after A. While they
run, netstat of every duskbloods_game.exe is sampled into <kit>/netstat.txt. A runner ends at --budget or at a STOP
file in its run folder (H8's tools/bridge/two_route.py run --after-done S writes it in both S s after both routes are
done; give --budget the route's time plus S); run waits for both, then: check, stand-in stopped. The peer tunnel rows
need the games to go on ~90 s after the go: dusk_plugin logs its tunnel counts every 60 s, and a game ended by STOP
or the budget never logs its stop line.
--host RULES: the stand-in starts with online_standin.py --host RULES (the live chain: the front door writes the match
file, the relay's Host module answers the joins with RULES, read where it is); last_run.json keeps it for check.
run's defaults (the lead, 2026-12-05: the stand-in does what live does): --src live = the live-equal front door and
stub (tools/bridge/make_live_fd.py output, LIVE_SRC; AG_STANDIN_LIVE_SRC moves it) and --host live = the live rules
copy (LIVE_RULES; AG_STANDIN_LIVE_RULES moves it). The old copies stay options: --src old (the 2026-12-01 copy),
--host std (std.rules, G3 (a)), --host none (no Host module). A folder / file given by path, or AG_STANDIN_SRC, still
wins. The kit's stand-in source copy follows --src: when it differs from the copy in <kit>/standin/src, the stand-in
starts with --refresh (online_standin.py copies --src again; test passes and tickets stay).

press (while run runs): appends one line of presses in the game's script syntax ("0:B,2:B,6:PLUS", times counted from
when the game reads the line) to the live_input.txt of each game's running run folder (the newest with no SUMMARY.txt;
--run-a / --run-b name them), both written only after both folders were found. --game A or B: one game only.

check: both signed in (front door sessions from 127.0.0.1 and 127.0.0.2, NPLN users of both codes), matched together
(one online_match naming both addresses, a MATCHED reply to each), relay links (standin1 bind=127.0.0.1, standin2
bind=127.0.0.2, distinct virtual addresses), peer datagrams both ways (the relay's pair counters), the games' own lines
(B: its loopback address and NSA id; no address mismatch, no failed auto-bind), the plugin's lines per game if this
tree has tests/plugin_test/plugin_log_check.py (H8's checker: run as `python -I plugin_log_check.py <game.log> --ip
<address>`; one line per check, "PASS <what>" or "FAIL <what> -- <detail>"; exit 0 all passed, 1 a FAIL, other = could
not check; --match for a game the front door matched; with both games matched also --peer-log <the other game's run
folder>: two consoles, peer tunnel (out > 0, in minus local loops > 0), peer pair, other player) and the netstat samples (no game socket outside 127.x, none on 0.0.0.0). For a --host run (last_run.json
"host", or host_matches/ in the stand-in run) also tools/bridge/host_run_check.py on the stand-in run and both games'
logs: per game ("A: ..." / "B: ...") the match file lists its pass, its relay link reaches the Host module, the welcome,
MatchJoin finds the match, and the Host's 0x33 / 0x04 / 0x73 / 0x56 / 0x51 / 0x47 and its own c1 05 / c2 00 get
through, the in-match rows ("A: match: ...") and "A: game stays in its session"; then the rows of both games ("both:
one match", "both: start list 0x51 names every player" (2 records, the same list on both), "both: every game got its
phase I go 0x47", "both: every game stays in its session") (same output agreement as H8's checker). Values of passes,
tickets and secrets are never printed. The relay: --relay is the exe the run uses; a stand-in copy of another build in
<kit>/standin/relay is replaced first (the stand-in itself keeps its first copy); last_run.json names it with its
sha256.

parity (the after-run reader, tools/bridge/parity_after.py; H3 2026-12-05): with a reference (prepare / run
--parity-ref REFLOG, kept in kit.json; else AG_PARITY_REF), run adds EDEN_NX2_DUSK_ECHO_LOG=1 and EDEN_NX2_DUSK_FPS_LOG=1
to both games (unless --env sets them), and check runs H8's scripts/win/parity_read.py on both games' logs with --ref:
its output in <kit>/parity_read.txt, its verdict per game printed after the result as "parity" lines. They are NOT
counted in the two_port result (the result stays the connection's). REFLOG = the owner's v4600 log: its path only.

selftest (no game; the stand-in beside): prepare on a dummy build and user folder, stand-in --two with its env files
checked, two test consoles search (online_standin.py check --match), the check's front door part on that log and its
relay part on --relay-fixture (an earlier stand-in relay.log with standin1 / standin2 traffic), press on dummy run
folders, and the plugin part of the check with stand-in checkers (the real one is H8's); with --host also the Host
module on, a match file with both test passes, and the host part of the check with the real host_run_check.py on its
synthetic two-game run."""
import argparse
import datetime
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
STANDIN = os.path.join(REPO, "scripts", "online_standin.py")
RUNNER = os.path.join(REPO, "scripts", "win", "headless_run.py")
NOWIN = getattr(subprocess, "CREATE_NO_WINDOW", 0)
GAME_EXE = "duskbloods_game.exe"
# the files the game writes beside its exe (gpu/vk: game_module_path / beside_exe; host/hos_paths.h): copied per game, so
# each starts as warm as the build folder and two games never write one file. afterglow_vk_pipelines.bin = the Vulkan
# pipeline cache (vk_pcache.cpp): without it the second game builds every pipeline again in its first phase I frames
CACHES = ("afterglow_pipeline_states.bin", "afterglow_pipelines.bin", "afterglow_programs.bin",
          "afterglow_programs.idx", "afterglow_vk_pipelines.bin", "afterglow_prepared.bin", "afterglow_prepare_skipped",
          "language.txt", "afterglow_options.ini")
# what the game only reads there (the shipped pipeline states, the shader seed): hardlinked like the exe
SHIPPED = ("afterglow_pipeline_states_shipped.bin", "afterglow_shaders.bin")
GAMES = {"A": ("127.0.0.1", "100000000001", "standin1"), "B": ("127.0.0.2", "100000000002", "standin2")}
PLUGIN_CHECK = os.path.join(REPO, "tests", "plugin_test", "plugin_log_check.py")   # (H8's; optional)
PARITY_AFTER = os.path.join(HERE, "parity_after.py")   # (the after-run reader)
PARITY_LOG_SWITCHES = (("EDEN_NX2_DUSK_ECHO_LOG", "1"), ("EDEN_NX2_DUSK_FPS_LOG", "1"))   # (= parity_after's)
HOST_CHECK = os.path.join(HERE, "host_run_check.py")   # (the --host steps: match file -> Host module -> replies)
PRESS_CHARS = re.compile(r"[A-Za-z0-9:.,/+_ -]+")
# run's stand-in defaults (see the doc above): live first, the old copies by name
LIVE_SRC = os.environ.get("AG_STANDIN_LIVE_SRC") or r"C:\dusk\afterglow-work-h3\live-fd-2026-12-05"
OLD_SRC = r"C:\dusk\afterglow-work-h3\standin-peer\src"
LIVE_RULES = os.environ.get("AG_STANDIN_LIVE_RULES") or r"C:\dusk\logs\phaseguard\live-2026-12-05.rules"
STD_RULES = r"C:\dusk\logs\phaseguard\std.rules"
SRC_NAMES = {"live": LIVE_SRC, "old": OLD_SRC}
RULES_NAMES = {"live": LIVE_RULES, "std": STD_RULES}


def resolve_src(value, default="live"):
    """--src: a folder, or `live` / `old`; None -> default (run: live)"""
    value = value or default
    return SRC_NAMES.get(value, value) if value else None


def resolve_rules(value, default="live"):
    """--host: a rules file, `live` / `std`, or `none` (no Host module); None -> default (run: live)"""
    value = value or default
    if not value or value == "none":
        return None
    return RULES_NAMES.get(value, value)


def src_differs(src, copy):
    """does the stand-in's source copy (<kit>/standin/src) differ from --src? (the files online_standin.py copies)"""
    for sub in ("npln_server", "dusk_server"):
        d = os.path.join(src, sub)
        if not os.path.isdir(d):
            return True
        for name in os.listdir(d):
            if not name.endswith((".py", ".json")) or "before" in name:
                continue
            mine = os.path.join(copy, sub, name)
            if not os.path.isfile(mine):
                return True
            with open(os.path.join(d, name), "rb") as f, open(mine, "rb") as g:
                if f.read() != g.read():
                    return True
    return False


def say(msg):
    print("two_port: " + msg, flush=True)


def clean_env():
    """this environment without any switch of the game, the plugin or the servers (each run sets its own)"""
    return {k: v for k, v in os.environ.items() if not k.upper().startswith(("EDEN_", "DUSK_", "AG_", "HOS_", "RX_"))}


# ---- prepare ----

def link_or_copy(src, dst, link):
    if os.path.lexists(dst):
        os.remove(dst)
    if link:
        os.link(src, dst)   # (same drive: no copy of the 0.5 GB exe; a build that replaces the file leaves this one)
    else:
        shutil.copy2(src, dst)


def prepare(kit, work, user_from, parity_ref=None):
    work, user_from = os.path.abspath(work), os.path.abspath(user_from)
    if not os.path.exists(os.path.join(work, GAME_EXE)):
        raise SystemExit("two_port: no %s in %s" % (GAME_EXE, work))
    if not os.path.isdir(user_from):
        raise SystemExit("two_port: no user folder " + user_from)
    image = os.path.join(work, "sa", "image")
    out = {"work": work, "user_from": user_from, "prepared": time.strftime("%Y-%m-%d %H:%M:%S"), "games": {}}
    if parity_ref:   # (the after-run reader's reference: its path only)
        out["parity_ref"] = os.path.abspath(parity_ref)
    for tag in GAMES:
        w = os.path.join(kit, tag, "work")
        os.makedirs(os.path.join(w, "sa", "image"), exist_ok=True)
        n_link = n_copy = 0
        for name in os.listdir(work):
            src = os.path.join(work, name)
            if os.path.isfile(src) and (name.lower().endswith((".exe", ".dll")) or name in SHIPPED):
                link_or_copy(src, os.path.join(w, name), True)
                n_link += 1
            elif os.path.isfile(src) and name in CACHES:
                link_or_copy(src, os.path.join(w, name), False)
                n_copy += 1
        cfg_ini = os.path.join(work, "config", "afterglow_options.ini")
        if os.path.isfile(cfg_ini):
            os.makedirs(os.path.join(w, "config"), exist_ok=True)
            link_or_copy(cfg_ini, os.path.join(w, "config", "afterglow_options.ini"), False)
            n_copy += 1
        for name in os.listdir(image):
            if os.path.isfile(os.path.join(image, name)):
                link_or_copy(os.path.join(image, name), os.path.join(w, "sa", "image", name), True)
                n_link += 1
        u = os.path.join(kit, tag, "user")
        if os.path.exists(u):
            shutil.rmtree(u)
        shutil.copytree(user_from, u, ignore=shutil.ignore_patterns("README*"))
        if tag != "A" and os.path.exists(os.path.join(u, "pseudo_device_id")):
            os.remove(os.path.join(u, "pseudo_device_id"))   # (the port writes B a random one of its own)
        out["games"][tag] = {"work": w, "user": u, "linked": n_link, "copied": n_copy}
        say("game %s: %s (%d linked, %d copied), user folder %s" % (tag, w, n_link, n_copy, u))
    with open(os.path.join(kit, "kit.json"), "w") as f:
        json.dump(out, f, indent=1)
    return out


# ---- the stand-in's env files ----

def read_env_cmd(path):
    """{name: value} from a game_env*.cmd ('set NAME=VALUE'; 'set "NAME="' = removed -> '')"""
    env = {}
    for line in open(path, encoding="utf-8"):
        m = re.match(r'\s*set\s+"?([A-Za-z0-9_]+)=(.*?)"?\s*$', line, re.I)
        if m:
            env[m.group(1)] = m.group(2)
    return env


def standin(kit, *args):
    cmd = [sys.executable, "-I", STANDIN] + list(args[:1]) + ["--dir", os.path.join(kit, "standin")] + list(args[1:])
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=300, creationflags=NOWIN)
    return p.returncode, p.stdout + p.stderr


def file_sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sync_relay(kit, relay):
    """the stand-in copies --relay into <kit>/standin/relay once and then keeps its copy (only its --refresh, which also
    copies the stub sources again, replaces it). A copy that differs from --relay is removed here, so the run uses the
    exe it names (a new relay build, e.g. the live relay / core pair). Returns the sha256 of --relay (None: no file)"""
    if not relay or not os.path.isfile(relay):
        return None
    want = file_sha(relay)
    mine = os.path.join(kit, "standin", "relay", "dusk-relay.exe")
    if os.path.isfile(mine) and file_sha(mine) != want:
        os.remove(mine)
        say("the stand-in's relay copy was another build: replaced by %s" % relay)
    return want


def start_standin(kit, a):
    # (always --beside: 28443 / 27040 / 127.0.0.10; the lead's rule for tests: never 18443)
    sha = sync_relay(kit, a.relay)
    args = ["start", "--two", "--relay", a.relay, "--beside"] + (["--src", a.src] if a.src else [])
    copy = os.path.join(kit, "standin", "src")
    if a.src and os.path.isdir(copy) and src_differs(a.src, copy):
        args.append("--refresh")   # (the copy follows --src; test passes and tickets stay)
        say("the stand-in's source copy differs from %s: copied again (--refresh)" % a.src)
    args += ["--host", os.path.abspath(a.host)] if getattr(a, "host", None) else []
    args += list(getattr(a, "standin_arg", None) or [])   # (tests beside a beside stand-in: other ports)
    code, out = standin(kit, *args)
    if "READY" not in out:
        raise SystemExit("two_port: the stand-in did not start:\n" + out[-2000:])
    with open(os.path.join(kit, "standin", "standin.json")) as f:
        state = json.load(f)
    state["relay_exe"] = {"path": os.path.abspath(a.relay), "sha256": sha}
    say("stand-in ready: front door 127.0.0.1:%d, relay 127.0.0.1:%d (%s, sha256 %s), logs %s%s" % (
        state["port"], state["relay"]["port"], a.relay, (sha or "?")[:12], state["run"],
        "; Host module rules %s" % state["host"]["rules"] if state.get("host") else ""))
    return state


def env_check(kit):
    """the two env files say what each game needs (names and addresses only; values of passes etc. not printed)"""
    d = os.path.join(kit, "standin")
    ea, eb = read_env_cmd(os.path.join(d, "game_env_A.cmd")), read_env_cmd(os.path.join(d, "game_env_B.cmd"))
    checks = [
        ("A: own pass, 127.0.0.1, default forcing", ea.get("EDEN_NX2_DUSK_SELF_KEY") == "standin1" and
         ea.get("EDEN_NX2_BIND_IP") == "127.0.0.1" and ea.get("AG_PLUGIN_NET") == "" and ea.get("HOS_LOOPBACK_IP") == ""),
        ("B: own pass, 127.0.0.2 (HOS_LOOPBACK_IP = EDEN_NX2_BIND_IP), clamp", eb.get("EDEN_NX2_DUSK_SELF_KEY") ==
         "standin2" and eb.get("EDEN_NX2_BIND_IP") == "127.0.0.2" and eb.get("HOS_LOOPBACK_IP") == "127.0.0.2" and
         eb.get("AG_PLUGIN_NET") == "1"),
        ("NPLN codes 100000000001 / 100000000002, distinct secrets", ea.get("HOS_NPLN_CODE") == "100000000001" and
         eb.get("HOS_NPLN_CODE") == "100000000002" and len(ea.get("HOS_NPLN_SECRET", "")) >= 16 and
         ea.get("HOS_NPLN_SECRET") != eb.get("HOS_NPLN_SECRET")),
        ("B: its own NSA id; A the default", eb.get("HOS_NSA_ID") == "0100000000000002" and ea.get("HOS_NSA_ID") == ""),
        ("distinct passes, tickets and plugin appdata", ea.get("EDEN_NX2_DUSK_TOKEN") != eb.get("EDEN_NX2_DUSK_TOKEN") and
         ea.get("EDEN_NX2_DUSK_CONSOLE") != eb.get("EDEN_NX2_DUSK_CONSOLE") and
         ea.get("EDEN_APPDATA_ROAMING") != eb.get("EDEN_APPDATA_ROAMING")),
        ("same front door, relay room and CA", all(ea.get(k) == eb.get(k) and ea.get(k) for k in (
            "HOS_FRONTDOOR_PORT", "EDEN_NX2_DUSK_SHARE", "HOS_NPLN_CA", "EDEN_NX2_ONLINE_SERVER"))),
    ]
    return [("env", w, ok, "") for w, ok in checks], ea, eb


# ---- run (H1) ----

def game_pids():
    out = subprocess.run(["tasklist", "/FO", "CSV", "/NH", "/FI", "IMAGENAME eq " + GAME_EXE], capture_output=True,
                         text=True, creationflags=NOWIN).stdout
    return {line.split('","')[1] for line in out.splitlines() if line.startswith('"') and '","' in line}


def netstat_sample(f):
    pids = game_pids()
    if not pids:
        return
    out = subprocess.run(["netstat", "-ano"], capture_output=True, text=True, creationflags=NOWIN).stdout
    stamp = time.strftime("%H:%M:%S")
    for line in out.splitlines():
        p = line.split()
        if len(p) >= 4 and p[0] in ("TCP", "UDP") and p[-1] in pids:
            f.write("%s pid %s %s %s %s\n" % (stamp, p[-1], p[0], p[1], p[2] if p[0] == "TCP" else "*"))
    f.flush()


def stop_runners(procs, kj, t0):
    """a runner still going (this script stopped early): a STOP file in its run folder, then up to 90 s for it to end"""
    for tag, (p, _) in procs.items():
        runs = os.path.join(kj["games"][tag]["work"], "runs")
        if p.poll() is None and os.path.isdir(runs):
            for d in os.listdir(runs):
                if os.path.getmtime(os.path.join(runs, d)) >= t0 - 5:
                    open(os.path.join(runs, d, "STOP"), "w").close()
                    say("game %s: STOP written to %s" % (tag, os.path.join(runs, d)))
    end = time.time() + 90
    while time.time() < end and any(p.poll() is None for p, _ in procs.values()):
        time.sleep(1)


def run(kit, a):
    if not os.path.exists(os.path.join(kit, "kit.json")):
        raise SystemExit("two_port: 'prepare' first")
    if "--user-from" not in open(RUNNER, encoding="utf-8").read():
        raise SystemExit("two_port: %s has no --user-from: run this from a dusk-win tree (the runner with "
                         "--user-from / --second)" % RUNNER)
    if not os.path.exists(a.plugin):
        raise SystemExit("two_port: no plugin " + a.plugin)
    with open(os.path.join(kit, "kit.json")) as f:
        kj = json.load(f)
    state = start_standin(kit, a)
    last = {"standin_run": state["run"], "port": state["port"], "started": time.strftime("%Y-%m-%d %H:%M:%S"),
            "relay_exe": state.get("relay_exe")}
    if state.get("host"):
        last["host"] = state["host"]["rules"]
    ref = parity_ref(a, kj)
    if ref:
        last["parity_ref"] = ref
    procs = {}
    t0 = time.time()
    try:
        checks, ea, eb = env_check(kit)
        if not all(c[2] for c in checks):
            raise SystemExit("two_port: the stand-in's env files are not as expected: %s" % [c[1] for c in checks
                                                                                              if not c[2]])
        for tag, envs, script in (("A", ea, a.script_a), ("B", eb, a.script_b)):
            g = kj["games"][tag]
            argv = [sys.executable, "-I", RUNNER, "--work", g["work"], "--user-from", g["user"], "--budget",
                    str(a.budget), "--desktop", "dusk_two_" + tag, "--question",
                    "%s (two_port game %s on %s)" % (a.question, tag, GAMES[tag][0])]
            argv += ["--second"] if tag == "B" else []
            argv += ["--windowed"] if a.windowed else []
            argv += ["--script", script] if script else []
            argv += list(a.runner_arg)
            given = {kv.split("=", 1)[0] for kv in a.env}
            logs = [kv for kv in PARITY_LOG_SWITCHES if ref and kv[0] not in given]   # (the reader's lines)
            for k, v in list(envs.items()) + [("EDEN_NX2_PLUGIN", os.path.abspath(a.plugin))] + logs + [
                    tuple(kv.split("=", 1)) for kv in a.env]:
                argv += ["--env", "%s=%s" % (k, v)]
            out = open(os.path.join(kit, "runner_%s.out" % tag), "w")
            procs[tag] = (subprocess.Popen(argv, cwd=REPO, env=clean_env(), stdout=out, stderr=subprocess.STDOUT,
                                           creationflags=NOWIN), out)
            say("game %s started (runner pid %d, %s)" % (tag, procs[tag][0].pid, GAMES[tag][0]))
            if tag == "A":
                time.sleep(a.stagger)
        say("presses for both games while they run: python tools/bridge/two_port.py press --kit \"%s\" \"<presses>\""
            % kit)
        with open(os.path.join(kit, "netstat.txt"), "w") as ns:
            while any(p.poll() is None for p, _ in procs.values()):
                netstat_sample(ns)
                time.sleep(20)
    finally:
        stop_runners(procs, kj, t0)
        for p, out in procs.values():
            out.close()
        code, out = standin(kit, "stop")
        say("stand-in stopped")
    for tag in procs:
        text = open(os.path.join(kit, "runner_%s.out" % tag), encoding="utf-8", errors="replace").read()
        m = re.search(r"^run folder: (.+)$", text, re.M)
        last["run_" + tag] = m.group(1).strip() if m else None
    with open(os.path.join(kit, "last_run.json"), "w") as f:
        json.dump(last, f, indent=1)
    return check(kit, last)


# ---- press (while run runs) ----

def live_runs(kj):
    """each game's run folder that is still going (live_input.txt, no SUMMARY.txt yet: the runner writes it last); the
    newest if there are several"""
    found = {}
    for tag in GAMES:
        runs, best = os.path.join(kj["games"][tag]["work"], "runs"), None
        if os.path.isdir(runs):
            for d in os.listdir(runs):
                p = os.path.join(runs, d)
                if os.path.isfile(os.path.join(p, "live_input.txt")) and not os.path.exists(os.path.join(p, "SUMMARY.txt")) \
                        and (best is None or os.path.getmtime(p) > os.path.getmtime(best)):
                    best = p
        found[tag] = best
    return found


def press(kit, a):
    line = (a.line or "").strip()
    if not line or not PRESS_CHARS.fullmatch(line):
        raise SystemExit("two_port: press needs one line of presses in the script syntax, e.g. \"0:B,2:B,6:PLUS\" "
                         "(letters, digits, : . , / + _ - and spaces)")
    with open(os.path.join(kit, "kit.json")) as f:
        kj = json.load(f)
    found = live_runs(kj)
    targets = {}
    for tag in (("A", "B") if a.game == "both" else (a.game,)):
        d = {"A": a.run_a, "B": a.run_b}[tag] or found[tag]
        if not d or not os.path.isfile(os.path.join(d, "live_input.txt")):
            raise SystemExit("two_port: game %s has no running run folder (live_input.txt, no SUMMARY.txt) under %s: "
                             "nothing appended" % (tag, os.path.join(kj["games"][tag]["work"], "runs")))
        targets[tag] = os.path.join(d, "live_input.txt")
    data = (line + "\n").encode("ascii")   # (one write each, whole line: the game reads only lines that end in \n)
    for tag, path in targets.items():
        with open(path, "ab") as f:
            f.write(data)
    for tag, path in targets.items():
        say("game %s: %s appended to %s" % (tag, line, path))
    return 0


# ---- check ----

def jlines(path):
    out = []
    if os.path.exists(path):
        for line in open(path, encoding="utf-8", errors="replace"):
            try:
                out.append(json.loads(line))
            except ValueError:
                pass
    return out


def check_frontdoor(run_dir):
    ev = jlines(os.path.join(run_dir, "frontdoor.log"))
    res = []
    pids = {}   # address -> its player ids (a console may sign in more than once)
    for e in ev:
        if e.get("event") == "online_player" and e.get("ip") in ("127.0.0.1", "127.0.0.2"):
            pids.setdefault(e["ip"], []).append(e.get("pid"))
    for tag, (ip, _, _) in GAMES.items():
        res.append(("front door", "game %s has a session from %s" % (tag, ip), ip in pids, "players %s" % pids.get(ip)))
    both = [e for e in ev if e.get("event") == "online_match" and {"127.0.0.1", "127.0.0.2"} <= set(e.get("addresses", []))]
    res.append(("front door", "one match with both (online_match)", bool(both),
                "match %s players %s at %s" % (both[0].get("match_id"), both[0].get("players"), both[0].get("addresses"))
                if both else "%d matches" % sum(e.get("event") == "online_match" for e in ev)))
    if both:   # (the match's own player ids per address)
        mp = dict(zip(both[0].get("addresses", []), both[0].get("players", [])))
        res.append(("front door", "two distinct player ids in the match", len(set(mp.values())) == 2, str(mp)))
        replied = {e.get("pid") for e in ev if e.get("event") == "online_matched_reply"
                   and e.get("match_id") == both[0].get("match_id")}
        res.append(("front door", "a MATCHED reply to each", set(mp.values()) <= replied,
                    "replies to %s" % sorted(replied, key=str)))
    return res


def matched_addresses(run_dir):
    """the game addresses the front door sent a MATCHED reply to (any match): their hooks must have fired"""
    ev = jlines(os.path.join(run_dir, "frontdoor.log"))
    out = set()
    for m in (e for e in ev if e.get("event") == "online_match"):
        replied = {e.get("pid") for e in ev if e.get("event") == "online_matched_reply" and
                   e.get("match_id") == m.get("match_id")}
        out |= {ip for ip, pid in zip(m.get("addresses", []), m.get("players", [])) if pid in replied}
    return out


def check_npln(run_dir):
    path = os.path.join(run_dir, "npln_users.txt")
    users = set()
    if os.path.exists(path):
        users = {line.split()[1] for line in open(path, encoding="utf-8", errors="replace") if len(line.split()) == 2}
    res = []
    for tag, (_, code, _) in GAMES.items():
        uid = "u-%016x" % int(code)
        res.append(("npln", "game %s signed in as NPLN user of code %s" % (tag, code), uid in users, uid))
    return res


def check_relay(path):
    text = open(path, encoding="utf-8", errors="replace").read() if path and os.path.exists(path) else ""
    res = []
    vaddr = {}
    for tag, (ip, _, key) in GAMES.items():
        m = re.search(r"key=%s room=\S+ v=([0-9.]+) joined \(token #\d+, client \"[^\"]*bind=%s[ \"]" % (key, re.escape(ip)),
                      text)
        vaddr[tag] = m.group(1) if m else None
        res.append(("relay", "%s linked with bind=%s" % (key, ip), bool(m), "v=%s" % vaddr[tag]))
    res.append(("relay", "distinct virtual addresses", all(vaddr.values()) and vaddr["A"] != vaddr["B"], ""))
    ways = {}
    for src, dst in (("standin1", "standin2"), ("standin2", "standin1")):
        n = [int(x) for x in re.findall(r"pairs %s ->: %s (\d+) " % (src, dst), text)]
        ways[src] = max(n) if n else 0
        res.append(("relay", "peer datagrams %s -> %s" % (src, dst), ways[src] > 0, "%d (largest pair counter)" % ways[src]))
    return res


def check_game(tag, run_dir):
    log = os.path.join(run_dir, "game.log") if run_dir else None
    text = open(log, encoding="utf-8", errors="replace").read() if log and os.path.exists(log) else None
    if text is None:
        return [("game " + tag, "log found", False, str(log))]
    res = [("game " + tag, "log found", True, log)]
    if tag == "B":
        res.append(("game B", "its loopback address 127.0.0.2", "this game's loopback address 127.0.0.2" in text, ""))
        res.append(("game B", "its NSA id", "network service account id 0x100000000000002" in text, ""))
    else:
        res.append(("game A", "no HOS_LOOPBACK_IP (127.0.0.1)", "(HOS_LOOPBACK_IP)" not in text, ""))
    res.append(("game " + tag, "no address mismatch", "but this game's loopback address" not in text, ""))
    res.append(("game " + tag, "no failed auto-bind", "could not be bound" not in text, ""))
    guard = len(re.findall(r"Plugin guard:", text))
    res.append(("game " + tag, "plugin guard lines (refusals / rewrites): %d" % guard, True, ""))
    return res


def run_checker(area, argv, not_reached=False):
    """a checker with the plugin_log_check output agreement (H8's, host_run_check.py): its `PASS <what> -- <detail>` /
    `FAIL ...` lines become rows (INFO and other lines are ignored); an exit code other than 0 / 1, no rows, or an exit
    code that does not match its lines is one failed row. not_reached (host_run_check): its INFO lines "not reached:
    the game ended at ..." of the steps up to the go become one failed row, since the run did not show those steps;
    its in-match rows ("match: ...", after the go) are left out of it: a run's end cuts those off"""
    try:
        p = subprocess.run([sys.executable, "-I"] + argv, capture_output=True, text=True, timeout=300, cwd=REPO,
                           creationflags=NOWIN)
    except subprocess.TimeoutExpired:
        return [(area, "%s ran" % os.path.basename(argv[0]), False, "timed out after 300 s")]
    res, nr = [], []
    for line in p.stdout.splitlines():
        m = re.match(r"^(PASS|FAIL|INFO) (.+)$", line.rstrip())
        if m:
            what, _, detail = m.group(2).partition(" -- ")
            if m.group(1) != "INFO":
                res.append((area, what.strip(), m.group(1) == "PASS", detail.strip()))
            elif not_reached and detail.startswith("not reached") and not re.search(r"(^|: )match: ", what):
                nr.append("%s (%s)" % (what.strip(), detail.split(";")[0][len("not reached: "):]))   # (load steps)
    fails = sum(1 for r in res if not r[2])
    if p.returncode not in (0, 1) or not res or (p.returncode == 1) != (fails > 0):
        res.append((area, "%s: exit %d with %d PASS / %d FAIL lines" % (os.path.basename(argv[0]), p.returncode,
                    len(res) - fails, fails), False, (p.stderr or p.stdout).strip()[-300:].replace("\n", " | ")))
    if nr:
        res.append((area, "every step reached (no game ended first)", False, "not reached: " + "; ".join(nr[:6])))
    return res


def check_plugin(tag, run_dir, checker=None, matched=False, peer=None):
    """H8's tests/plugin_test/plugin_log_check.py on the game's log, if this tree has it: its PASS / FAIL lines (INFO and
    other lines are ignored). matched: the front door sent this game a MATCHED reply, so --match (its Send / Recv hook
    rows become PASS / FAIL instead of INFO). peer: the other game's run folder (both games matched): --peer-log, its
    two-game rows (two consoles, peer tunnel, peer pair, other player); a missing peer log is its FAIL row"""
    area, checker = "plugin " + tag, checker or PLUGIN_CHECK
    if not os.path.isfile(checker):
        return [(area, "plugin lines not checked (no tests/plugin_test/plugin_log_check.py in this tree)", True, "")]
    log = os.path.join(run_dir, "game.log") if run_dir else None
    if not log or not os.path.exists(log):
        return []   # (check_game reports the missing log)
    return run_checker(area, [checker, log, "--ip", GAMES[tag][0]] + (["--match"] if matched else []) +
                       (["--peer-log", peer] if peer else []))


def host_on(standin_run):
    """did this stand-in run hand its matches to the relay's Host module? (start --host: host_matches/ in the run)"""
    return bool(standin_run) and os.path.isdir(os.path.join(standin_run, "host_matches"))


def check_host(standin_run, run_a, run_b, checker=None):
    """--host: tools/bridge/host_run_check.py on the stand-in run and both games' logs: the match files list both passes,
    each game's relay link reaches the Host module, MatchJoin finds the match, and the Host's answers 0x33 / 0x04 / 0x73
    / 0x56 / 0x51 / 0x47 and the game's load sends (c1 05, c2 00) get through, per game ("A: ..." / "B: ...")"""
    games = [d for d in (run_a, run_b) if d and find_game_log(d)]
    if not games:
        return []   # (check_game reports the missing logs)
    argv = [checker or HOST_CHECK, "--standin", standin_run]
    for d in games:
        argv += ["--game", d]
    return run_checker("host", argv, not_reached=True)


def find_game_log(run_dir):
    return os.path.isfile(os.path.join(run_dir, "game.log"))


def check_netstat(kit):
    path = os.path.join(kit, "netstat.txt")
    if not os.path.exists(path):
        return [("netstat", "samples taken", False, "no netstat.txt")]
    lines = [l.split() for l in open(path, encoding="utf-8")]
    bad = [" ".join(l) for l in lines if len(l) >= 5 and not l[4].startswith("127.")]
    on2 = [l for l in lines if len(l) >= 5 and l[4].startswith("127.0.0.2:")]
    return [("netstat", "samples of the games' sockets", bool(lines), "%d lines" % len(lines)),
            ("netstat", "no game socket outside 127.x (none on 0.0.0.0)", not bad, "; ".join(bad[:5])),
            ("netstat", "game B's sockets on 127.0.0.2", bool(on2), "%d lines" % len(on2))]


def report(res, out_path=None):
    lines = ["%-10s %-4s %s%s" % (area, "ok" if ok else "FAIL", what, (": " + detail) if detail else "")
             for area, what, ok, detail in res]
    bad = [r for r in res if not r[2]]
    lines.append("two_port check: %s (%d checks, %d failed)" % ("PASS" if not bad else "FAIL", len(res), len(bad)))
    print("\n".join(lines), flush=True)
    if out_path:
        with open(out_path, "w") as f:
            f.write("\n".join(lines) + "\n")
    return 0 if not bad else 1


def parity_ref(a, kj):
    """the after-run reader's reference: --parity-ref, else kit.json's, else AG_PARITY_REF (a path; None = none)"""
    ref = getattr(a, "parity_ref", None) or kj.get("parity_ref") or os.environ.get("AG_PARITY_REF")
    return os.path.abspath(ref) if ref else None


def parity_after():
    spec = importlib.util.spec_from_file_location("parity_after", PARITY_AFTER)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def check_parity(kit, last):
    """parity_after.py on both games' logs: its lines (printed and appended to check.txt), not counted"""
    logs = [os.path.join(last["run_" + t], "game.log") for t in GAMES if last.get("run_" + t) and
            os.path.isfile(os.path.join(last["run_" + t], "game.log"))]
    if not logs:
        return
    kj = {}
    if os.path.exists(os.path.join(kit, "kit.json")):
        with open(os.path.join(kit, "kit.json")) as f:
            kj = json.load(f)
    ref = last.get("parity_ref") or parity_ref(None, kj)
    names = tuple("game " + t for t in GAMES if last.get("run_" + t) and
                  os.path.isfile(os.path.join(last["run_" + t], "game.log")))
    _code, _out, rows = parity_after().read_run(logs[0], logs[1] if len(logs) > 1 else None, ref, names,
                                                save=os.path.join(kit, "parity_read.txt"))
    lines = ["%-10s %-4s %s%s" % ("parity", v, w[len("parity: "):] if w.startswith("parity: ") else w,
                                  (": " + dt) if dt else "") for v, w, dt in rows]
    lines.append("parity: the after-run reader (not counted in the two_port result; parity_read's lines in %s)" %
                 os.path.join(kit, "parity_read.txt"))
    print("\n".join(lines), flush=True)
    with open(os.path.join(kit, "check.txt"), "a") as f:
        f.write("\n".join(lines) + "\n")


def check(kit, last):
    sr = last.get("standin_run")
    res = check_frontdoor(sr) + check_npln(sr) + check_relay(os.path.join(sr, "relay.log"))
    matched = matched_addresses(sr)
    both = all(GAMES[t][0] in matched for t in GAMES)
    for tag in GAMES:
        res += check_game(tag, last.get("run_" + tag))
        other = last.get("run_" + ("B" if tag == "A" else "A"))
        res += check_plugin(tag, last.get("run_" + tag), matched=GAMES[tag][0] in matched,
                            peer=other if both else None)   # (no other run folder: check_game reports it)
    if last.get("host") or host_on(sr):
        res += check_host(sr, last.get("run_A"), last.get("run_B"))
    res += check_netstat(kit)
    code = report(res, os.path.join(kit, "check.txt"))
    check_parity(kit, last)
    return code


# ---- selftest (no game) ----

def selftest_press(kit, kj):
    """press on dummy run folders: the running one of each game (not an older or finished one) gets the line"""
    res = []
    dirs = {}
    for tag in GAMES:
        runs = os.path.join(kj["games"][tag]["work"], "runs")
        for name, done, age in (("20000101T000000Z", True, 300), ("20000101T000100Z", False, 200),
                                ("20000101T000200Z", True, 100)):
            d = os.path.join(runs, name)
            shutil.rmtree(d, ignore_errors=True)   # (a selftest before in the same kit)
            os.makedirs(d, exist_ok=True)
            open(os.path.join(d, "live_input.txt"), "w").close()
            if done:
                open(os.path.join(d, "SUMMARY.txt"), "w").close()
            t = time.time() - age
            os.utime(d, (t, t))
        dirs[tag] = os.path.join(runs, "20000101T000100Z")
    me = [sys.executable, "-I", os.path.abspath(__file__)]
    line = "0:B,2:B,4:B,6:PLUS,7.5:PLUS"

    def run_me(*args):
        return subprocess.run(me + ["press", "--kit", kit] + list(args), capture_output=True, text=True, timeout=60,
                              creationflags=NOWIN)

    def content(tag, name="20000101T000100Z"):
        return open(os.path.join(kj["games"][tag]["work"], "runs", name, "live_input.txt"), "rb").read()

    p = run_me(line)
    res.append(("press", "both games: the line (ending in a newline) in the running folder only", p.returncode == 0 and
                all(content(t) == (line + "\n").encode() and content(t, "20000101T000200Z") == b"" and
                    content(t, "20000101T000000Z") == b"" for t in GAMES), p.stdout[-200:] + p.stderr[-200:]))
    p = run_me("--game", "B", "9:A")
    res.append(("press", "--game B: only B", p.returncode == 0 and content("B").endswith(b"9:A\n") and
                not content("A").endswith(b"9:A\n"), p.stderr[-200:]))
    p = run_me("0:A\n!dump")
    p2 = run_me("0:A;del x")
    res.append(("press", "a line with a newline or other characters: refused, nothing appended", p.returncode != 0 and
                p2.returncode != 0 and content("A") == (line + "\n").encode(), ""))
    open(os.path.join(dirs["A"], "SUMMARY.txt"), "w").close()
    p = run_me("1:A")
    res.append(("press", "game A has no running folder: refused, B gets nothing either", p.returncode != 0 and
                "game A has no running run folder" in p.stderr and not content("B").endswith(b"1:A\n"), p.stderr[-200:]))
    return [(area, w, ok, "" if ok else dt) for area, w, ok, dt in res]   # (details only for a failure)


def selftest_plugin(kit):
    """the plugin part of the check, with stand-in checkers in place of H8's (its output agreement: PASS / FAIL lines)"""
    res = []
    d = os.path.join(kit, "selftest_plugin")
    os.makedirs(d, exist_ok=True)
    run_dir = os.path.join(d, "run")
    os.makedirs(run_dir, exist_ok=True)
    with open(os.path.join(run_dir, "game.log"), "w") as f:
        f.write("Plugin: loaded\n")
    fakes = {
        "good": 'import sys\nassert sys.argv[2:] == ["--ip", "127.0.0.2"]\nprint("PASS Plugin: loaded")\n'
                'print("a note")\nprint("PASS hooks armed -- 5 of 14")\nsys.exit(0)\n',
        "bad": 'import sys\nprint("PASS Plugin: loaded")\nprint("FAIL send hook fired -- no type=0x32")\nsys.exit(1)\n',
        "odd": 'import sys\nprint("PASS Plugin: loaded")\nsys.exit(1)\n',
        "crash": 'raise SystemExit("cannot read")\n',
        "match": 'import sys\nassert sys.argv[2:] == ["--ip", "127.0.0.2", "--match"]\nprint("INFO x -- y")\n'
                 'print("PASS send hook fired -- type=0x32")\nsys.exit(0)\n',
        "peer": 'import sys\nassert sys.argv[2:] == ["--ip", "127.0.0.2", "--match", "--peer-log", %r]\n'
                'print("PASS two consoles -- 198.18.20.2, the other 198.18.10.1")\n'
                'print("FAIL peer tunnel -- no `Peer relay: peer tunnel:` line")\nsys.exit(1)\n' % os.path.join(d, "run_a"),
    }
    got = {}
    for name, code in fakes.items():
        path = os.path.join(d, name + ".py")
        with open(path, "w") as f:
            f.write(code)
        got[name] = check_plugin("B", run_dir, path, matched=name in ("match", "peer"),
                                 peer=os.path.join(d, "run_a") if name == "peer" else None)
    res.append(("plugin check", "PASS lines become passed rows, other lines ignored, --ip of the game",
                [(w, ok, dt) for _, w, ok, dt in got["good"]] == [("Plugin: loaded", True, ""),
                                                                   ("hooks armed", True, "5 of 14")], str(got["good"])))
    res.append(("plugin check", "a FAIL line becomes a failed row with its detail",
                [(w, ok, dt) for _, w, ok, dt in got["bad"]] == [("Plugin: loaded", True, ""),
                                                                  ("send hook fired", False, "no type=0x32")],
                str(got["bad"])))
    res.append(("plugin check", "exit 1 with no FAIL line, or a checker that fails: a failed row",
                not got["odd"][-1][2] and len(got["crash"]) == 1 and not got["crash"][0][2], str(got["odd"][-1:])))
    res.append(("plugin check", "matched game: --match passed on, INFO lines ignored",
                [(w, ok) for _, w, ok, _ in got["match"]] == [("send hook fired", True)], str(got["match"])))
    res.append(("plugin check", "both games matched: --peer-log <the other game's run folder>, its peer rows",
                [(w, ok) for _, w, ok, _ in got["peer"]] == [("two consoles", True), ("peer tunnel", False)],
                str(got["peer"])))
    none = check_plugin("A", run_dir, os.path.join(d, "absent.py"))
    res.append(("plugin check", "no checker in the tree: one passed note, nothing run", len(none) == 1 and none[0][2],
                ""))
    return [(area, w, ok, "" if ok else dt) for area, w, ok, dt in res]   # (details only for a failure)


def selftest_host_standin(kit, state):
    """--host: the stand-in's relay runs the Host module, and the match of the two test consoles has a match file that
    lists both test passes (sha256 of the token, as the relay host compares them) and the relay room"""
    run = state["run"]
    text = open(os.path.join(run, "relay.log"), encoding="utf-8", errors="replace").read()
    with open(state["relay"]["passes"]) as f:
        want = {hashlib.sha256(t.encode()).hexdigest() for t in json.load(f).values()}
    files = []
    for name in sorted(os.listdir(state["host"]["matches"])):
        if name.endswith(".match"):
            with open(os.path.join(state["host"]["matches"], name), encoding="utf-8") as f:
                files.append(dict(ln.split("=", 1) for ln in f.read().splitlines() if "=" in ln))
    both = [m for m in files if m.get("players") == "2" and set(m.get("passes", "").split(",")) == want and
            m.get("room") == state["relay"]["room"]]
    return [("host", "relay.log: the Host module is on", "host module on: rules" in text, ""),
            ("host", "a match file with players=2, both test passes and the relay room", bool(both),
             "" if both else "%d match file(s)" % len(files)),
            ("host", "the check reads this run as a --host run", host_on(run), "")]


def selftest_host(kit):
    """the --host part of the check with the real host_run_check.py on its own synthetic two-game run (its fixture):
    rows per game, a failing step of game B only, and the checker's own selftest"""
    import importlib.util
    res = []
    spec = importlib.util.spec_from_file_location("host_run_check", HOST_CHECK)
    hrc = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(hrc)
    d = os.path.join(kit, "selftest_host")
    for name, kw in (("good", {}), ("bad_b", {"welcome_b": False})):
        shutil.rmtree(os.path.join(d, name), ignore_errors=True)
        run, logs = hrc._fixture(os.path.join(d, name), games=("127.0.0.1", "127.0.0.2"), **kw)
        rows = check_host(run, os.path.dirname(logs["A"]), os.path.dirname(logs["B"]))
        fails = [w for _, w, ok, _ in rows if not ok]
        if name == "good":
            res.append(("host check", "both games through: every row passed, rows for A, for B and `both:` (one match, "
                        "the start list names both, both gos)", bool(rows) and not fails and
                        any(w.startswith("A: ") for _, w, _, _ in rows) and any(w.startswith("B: ") for _, w, _, _ in rows)
                        and {"both: one match", "both: start list 0x51 names every player",
                             "both: every game got its phase I go 0x47"} <= {w for _, w, _, _ in rows}, str(fails)))
        else:
            res.append(("host check", "B without its welcome: exactly that row failed", fails == ["B: thin client welcome"],
                        str(fails)))
    res.append(("host check", "no game log: no rows (check_game reports it)",
                check_host(run, os.path.join(d, "absent"), None) == [], ""))
    p = subprocess.run([sys.executable, "-I", HOST_CHECK, "--selftest"], capture_output=True, text=True, timeout=300,
                       creationflags=NOWIN)
    res.append(("host check", "host_run_check.py --selftest", p.returncode == 0, p.stdout[-300:]))
    return [(area, w, ok, "" if ok else dt) for area, w, ok, dt in res]   # (details only for a failure)


def selftest(kit, a):
    res = []
    src = os.path.join(kit, "selftest_src")
    work, user = os.path.join(src, "build"), os.path.join(src, "user")
    for d in (os.path.join(work, "sa", "image"), os.path.join(user, "save", "0000000000000001")):
        os.makedirs(d, exist_ok=True)
    for name, data in ((GAME_EXE, b"dummy exe"), ("SDL3.dll", b"dummy"), ("afterglow_pipelines.bin", b"cache"),
                       ("afterglow_vk_pipelines.bin", b"vk cache"), ("afterglow_pipeline_states_shipped.bin", b"shipped"),
                       ("language.txt", b"en"), ("build.log", b"not taken"), (os.path.join("sa", "image", "image.bin"),
                       b"image"), (os.path.join("sa", "image", "image.json"), b"{}")):
        with open(os.path.join(work, name), "wb") as f:
            f.write(data)
    for name, data in (("pseudo_device_id", b"0" * 16), (os.path.join("save", "0000000000000001", "data"), b"s")):
        with open(os.path.join(user, name), "wb") as f:
            f.write(data)
    kj = prepare(kit, work, user)
    wa, wb = kj["games"]["A"]["work"], kj["games"]["B"]["work"]
    same = lambda p, q: os.path.exists(p) and os.path.samefile(p, q)   # noqa: E731
    res.append(("prepare", "exe / dll / image hardlinked for A and B", all(same(os.path.join(w, n), os.path.join(work, n))
               for w in (wa, wb) for n in (GAME_EXE, "SDL3.dll", os.path.join("sa", "image", "image.bin"),
                                           "afterglow_pipeline_states_shipped.bin")), ""))
    res.append(("prepare", "caches copied, not linked (incl. the Vulkan pipeline cache)", all(
        os.path.exists(os.path.join(w, n)) and not same(os.path.join(w, n), os.path.join(work, n))
        for w in (wa, wb) for n in ("afterglow_pipelines.bin", "afterglow_vk_pipelines.bin")), ""))
    res.append(("prepare", "nothing else taken", not any(os.path.exists(os.path.join(w, "build.log")) for w in (wa, wb)), ""))
    res.append(("prepare", "user copies: A keeps pseudo_device_id, B has none, saves in both",
                os.path.exists(os.path.join(kj["games"]["A"]["user"], "pseudo_device_id")) and
                not os.path.exists(os.path.join(kj["games"]["B"]["user"], "pseudo_device_id")) and
                all(os.path.exists(os.path.join(kj["games"][t]["user"], "save", "0000000000000001", "data")) for t in "AB"),
                ""))
    state = start_standin(kit, a)
    try:
        c, ea, eb = env_check(kit)
        res += c
        res.append(("stand-in", "pairs exactly 2 (DUSK_MATCH_MAX=2 in its two mode)", state.get("two") is True, ""))
        code, out = standin(kit, "check", "--match")
        for line in out.splitlines():
            if line.startswith("standin: match"):
                say(line[len("standin: "):])
        res.append(("stand-in", "two test consoles (127.0.0.1, 127.0.0.2) matched with each other's relay address",
                    code == 0, ""))
        time.sleep(1)
        res += check_frontdoor(state["run"])
        ma = matched_addresses(state["run"])
        res.append(("front door", "MATCHED replies seen for both addresses (check passes --match to the plugin check)",
                    ma == {"127.0.0.1", "127.0.0.2"}, str(sorted(ma))))
        if a.host:
            res += selftest_host_standin(kit, state)
    finally:
        standin(kit, "stop")
        say("stand-in stopped")
    if a.relay_fixture:
        res += [(area + " (fixture)", w, ok, d) for area, w, ok, d in check_relay(a.relay_fixture)]
    res += selftest_press(kit, kj)
    res += selftest_plugin(kit)
    res += selftest_host(kit)
    return report(res, os.path.join(kit, "selftest.txt"))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("command", choices=("prepare", "run", "press", "check", "selftest"))
    ap.add_argument("line", nargs="?", help="press: one line of presses, e.g. \"0:B,2:B,6:PLUS\"")
    ap.add_argument("--kit", required=True)
    ap.add_argument("--work", help="prepare: the build folder (duskbloods_game.exe, sa/image/image.bin)")
    ap.add_argument("--user-from", help="prepare: the test user folder both games start from (copied)")
    ap.add_argument("--plugin", help="run: dusk_plugin DLL (EDEN_NX2_PLUGIN)")
    ap.add_argument("--relay", help="run / selftest: dusk-relay.exe (copied into the stand-in)")
    ap.add_argument("--src", default=os.environ.get("AG_STANDIN_SRC"), help="the stand-in servers' source folder, or "
                    "`live` (run's default: the live-equal copy) / `old` (the 2026-12-01 copy)")
    ap.add_argument("--beside", action="store_true", help="(always on now: the stand-in beside the game's, 28443 / 27040 / "
                    "127.0.0.10; kept so older command lines still work)")
    ap.add_argument("--game", choices=("A", "B", "both"), default="both", help="press: which game")
    ap.add_argument("--budget", type=int, default=900)
    ap.add_argument("--question", default="two port instances: both sign in, are matched together, peer data both ways")
    ap.add_argument("--stagger", type=int, default=20, help="seconds between game A's start and game B's")
    ap.add_argument("--windowed", action="store_true")
    ap.add_argument("--script-a")
    ap.add_argument("--script-b")
    ap.add_argument("--env", action="append", default=[], metavar="NAME=VALUE", help="run: for both games")
    ap.add_argument("--runner-arg", action="append", default=[], help="run: passed to both runners (e.g. --min-idle=60)")
    ap.add_argument("--run-a")
    ap.add_argument("--run-b")
    ap.add_argument("--standin-run")
    ap.add_argument("--relay-fixture")
    ap.add_argument("--standin-arg", action="append", default=[], help="selftest: a stand-in start option, e.g. "
                    "--standin-arg=--port=38443 (a selftest while H1's beside stand-in holds 28443 / 27040)")
    ap.add_argument("--parity-ref", metavar="REFLOG", help="prepare / run: the after-run reader's reference (the "
                    "owner's v4600 log; its path is kept in kit.json); with one, run adds the echo / fps10 log "
                    "switches. Default: kit.json's, else AG_PARITY_REF")
    ap.add_argument("--host", metavar="RULES", help="run / selftest: the stand-in hands the match to its relay's Host "
                    "module with this rules file (online_standin.py start --host); check then adds host_run_check.py. "
                    "`live` (run's default: the live rules copy) / `std` (std.rules) / `none` (no Host module)")
    a = ap.parse_intermixed_args()   # (press: the line may come after the options)
    kit = os.path.abspath(a.kit)
    os.makedirs(kit, exist_ok=True)
    if a.command == "prepare":
        if not (a.work and a.user_from):
            raise SystemExit("two_port: prepare needs --work and --user-from")
        prepare(kit, a.work, a.user_from, a.parity_ref)
        return 0
    if a.command in ("run", "selftest"):   # (names -> paths; run: live unless given, selftest: as given)
        default = "live" if a.command == "run" else None
        a.src, a.host = resolve_src(a.src, default), resolve_rules(a.host, default)
        if a.src and not os.path.isdir(a.src):
            raise SystemExit("two_port: --src: no folder " + a.src + (" (tools/bridge/make_live_fd.py makes it)"
                                                                     if a.src == LIVE_SRC else ""))
        if a.command == "run":
            say("stand-in source %s; Host rules %s" % (a.src, a.host or "none (no Host module)"))
    if a.host and not os.path.isfile(a.host):
        raise SystemExit("two_port: --host: no rules file " + a.host)
    if a.command == "run":
        if not (a.plugin and a.relay):
            raise SystemExit("two_port: run needs --plugin and --relay")
        return run(kit, a)
    if a.command == "press":
        return press(kit, a)
    if a.command == "selftest":
        if not a.relay:
            raise SystemExit("two_port: selftest needs --relay")
        return selftest(kit, a)
    last = {}
    if os.path.exists(os.path.join(kit, "last_run.json")):
        with open(os.path.join(kit, "last_run.json")) as f:
            last = json.load(f)
    for k, v in (("run_A", a.run_a), ("run_B", a.run_b), ("standin_run", a.standin_run)):
        if v:
            last[k] = v
    if not last.get("standin_run"):
        raise SystemExit("two_port: no run to check (last_run.json or --standin-run)")
    return check(kit, last)


if __name__ == "__main__":
    sys.exit(main())
