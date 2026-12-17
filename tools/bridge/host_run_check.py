"""A port run against the stand-in with --host, read from its files: does the formed match reach the relay's Host
module, and do the module's answers reach the game up to the load? One PASS / FAIL / INFO line per step, exit 1 on any
FAIL. Starts nothing and connects nowhere; stdlib only (runs under `python -I`).

    python tools/bridge/host_run_check.py --standin <stand-in dir | its run folder> --game <game.log | port run folder>
           [--game <second game's log>]
    python tools/bridge/host_run_check.py --selftest

--standin  the --dir of scripts/online_standin.py (its newest runs/<time> folder with a relay.log is read) or one run
           folder. Read: relay.log, frontdoor.log, host_matches/*.match, host/<match>.log, host/status.txt, and the
           stand-in's test passes (relay/passes.json, only hashed: never printed).
--game     a port game's log (game.log of scripts/win/headless_run.py, or afterglow_log.txt) or its run folder; give
           it twice for the two-port kit. A game is told apart by its EDEN_NX2_BIND_IP line (127.0.0.1 = A,
           127.0.0.2 = B).

Output (H3's tools/bridge/two_port.py check reads it; keep it): `PASS <what> -- <detail>`, `FAIL ...`, `INFO ...`,
then one summary line naming the first FAIL. Exit 0 = every step passed, 1 = a FAIL, 2 = could not check (no stand-in
run, no relay.log, a game log missing). With two games each step's <what> starts with "A: " / "B: ".
A step the game did not get to because it ended first (its crash report afterglow_crash.txt beside the log, or the
relay's `link lost` + `left match` lines) is an INFO whose detail starts "not reached: the game ended at <time>", not a
FAIL; the summary names those steps.

Steps, in the order the live chain takes them (sources: the relay rejoin 8111c01 dusk_relay.cpp / host_module.cpp,
dusk-plugin 7ef4ff2d4e dusk_client.h / .cpp, the stand-in's frontdoor.py events, the std.rules replay of 2026-11-28):
 1. host module on            relay.log `host module on: rules <file>` (the relay ran with --host-rules)
 2. front door matched        frontdoor.log: an online_match naming the game's address and a MATCHED reply to it
 3. match file lists the pass a host_matches/*.match whose passes= holds sha256 of the pass the front door named
                              for this address (console ticket preface + consoles.json) and whose room= is the relay room
 4. relay link on the Host channel   relay.log `conn #N key=.. joined (.. bind=<address> .. host=1 ..) - Host channel:
                              to the host module` (not `Host channel asked, host module OFF`)
 5. thin client welcome       game log `thin client: Host channel: welcome` (no REFUSED)
 6. join 0x32 sent            game log `game -> Host type=0x32`
 7. MatchJoin found the match file   relay.log `host: c<N> joined match <m>` for a link of this game (N = conn id); the
                              refusal / wait lines are the detail of a FAIL
 8. 0x33, 0x04 reached the game      the join answers (game log `Host -> game type=0x33` / `type=0x4`)
 9. 0x73 reached the game     6 s after every console of the match joined
10. load started (c1 05 sent) game log `game -> Host type=0xc1 size=1 data=05` (the match load; the Host answers c1 06)
11. 0x56 queued for the game  the phase event, 1.1 s after c1 05 (ffffffff = none in phase I), as the original sends
                              it with 4d / 6a / 75. The game reads it later: it does not poll 0x56 during the load (a
                              live v4.6 client's first match had no 0x56 poll between its join and its go; the port in
                              H1's run 4 the same). So the step is the Host's match log line `queued reply type=0x56`;
                              whether the game took it yet is in the detail
12. start map opened (c2 00 sent)
13. 0x51 reached the game     the start list
14. 0x47 reached the game     the go
Then the match itself, rows named "match: ...", in the order std.rules (2026-11-28) drives it and a whole three-console
lab match took it (mt-r1 2026-12-03, v4.5 client; the v4.6 owner log e1011 the same up to its culls):
15. phase I end 0x76 23       the phase clock at 0 s left (`timer 0.1 => ff`, `send ff => 76 23 nth N first`); the game
                              polls 0x50 at once
16. phase I result 0x50       (`send ff => 50 virtue nth N first`)
17. phase II event 0x56       the game polls 0x56 in the arena about 15 s after the result and takes the queued ffffffff
                              of phase I and the next phase's event (`send ff => 56 event:N after 8`)
18. phase II 0x6b             (`send ff => 6b 0000 after 8 nth N`), polled with the 0x56 (not before the final: the
                              lab match's game did not poll it there)
19-21. phase II start map (c2 00 sent), start list 0x51, go 0x47
22-23. phase II end 0x76 23, phase II result 0x50
24-30. phase III: event 0x56, 0x6b, start map, start list, go, end, result
31. final event 0x56          (event 2000)
32. final arena 0x5e          the game polls 0x5e after the phase III result: the drawn arena (`poll 5e => arena once`),
                              and 0x5e 02 answers the game's own 0x5e (`send 5e => 5e 02`)
33-35. final start map, final start list 0x51 (`send c2 00 => 51 final after 3 nth 4`), final go 0x47
36. final clock 0x76 26 / 27  two rows: at 180 / 60 s left of the final's countdown (`final clock`); none when the
                              final was decided (0xbe)
37. final end                 0x76 23 at the time-out, or 0xbe 01 when one finalist is left (`final referee`)
    final put-back 0xc9       only when the game reported a death 0xb9 in the final (`final respawn far`)
38. final result 0x50
39. match result 0xbd         12 s after the final result (`final clock result 0 12`); after an earlier phase result
                              when this console was culled (`virtue cull exit 12`): then the later steps are one INFO
                              "not due"
40. back to the hub           the game sends 0xd5 ("I am leaving the session", dusk_awards.h LeaveType) after its 0xbd
                              (e1011: 2-42 s later; the hub's ping follows)
An in-match step is a FAIL only when the game went on past it (a later step reached the game) or when the game kept
sending for longer than the step's window after it was due (phase end: the Host's `countdown of phase N runs (from S
s)` + S, else 360 / 360 / 300 / 600 s after the go; result 20 s after the end; event / 0x6b 45 / 60 s after the result;
start map 90 s; list 90 s; go 20 s after the game's 47 00000000; 0xbd 30 s; hub 120 s). Otherwise it is an INFO "not
reached: the run ended at <the game's last message in the Host's match log>" (or "the game ended at" with a crash
report / the relay's leave lines). A game that never got its phase I go gives one INFO row for all of them.
"game stays in its session" (only when the run has the stand-in stub's server.log): FAIL when the game left its Gamesync
session itself after the go and before its 0xbd (it half-closed its KeepUserSession stream; the console's uid from
state/npln_sessions.txt or the front door's published match). Then the in-match rows say "not reached: the game left
its session at <time>", the relay's later count-out is INFO "relay counted it out", and the detail names the game's
longest main-thread pause after the go (its Host polls "again after N s"): H1's run 20261205_164921Z paused 9.5 s
in its first phase I frames and left 2 s later with "A network error occurred"; live consoles at the same moment
stayed after pauses up to 6.2 s and left after 17.7 s. PASS when no such leave came before the 0xbd / the run's end.
Two games or more (tools/bridge/two_port.py's two-player run) add four rows `both: ...` after the games' own:
  one match                   the front door formed ONE online_match naming every game's address, with a MATCHED reply
                              to each, and every game's MatchJoin is in the same Host match, its last join counting all
                              of them (the match file's players= in the detail)
  start list 0x51 names every player   each game's first 0x51 read as the Host builds it (core dusk_start.h
                              EncodeList: u4 count, then per record the id ...): as many records as the match has
                              players, their ids = the match's players, the same bytes on every game (the Host sends
                              ONE list to all), and the Host's own `start: sent type=0x51` line; later lists' counts in
                              the detail (culls shorten them in a bigger match)
  every game got its phase I go 0x47   per game the go's data and the Host's send time (`start go 40`: 01000000 when
                              every console sent 47 00000000, else 01010000 40 s after the start map's first c2 00)
  every game stays in its session      no game left its Gamesync session itself (the stub's log; each game's own row
                              has the detail); INFO without the stub's server.log
A reply's detail says what the Host's match log shows for the same console (sent to the client / queued / never, and
whether the game polls the type), so a FAIL tells the Host side from the client side. INFO lines: the game's load
watch, the module's status.txt line, the thin client's link / match-end / server-error lines, how the game ended.
The relay writes a match log in 4 KiB blocks (fprintf, no flush) and closes it when the match ends (relay.log `match
<m> ended`). A check while the match is open can miss the log's last seconds, so it says so (INFO "host match log"),
and a reply the game got that the log lacks reads "not in the Host's match log yet"."""
import argparse
import datetime
import hashlib
import json
import os
import re
import sys

LOGS = ("game.log", os.path.join("logs", "afterglow_log.txt"), "afterglow_log.txt")
TAGS = {"127.0.0.1": "A", "127.0.0.2": "B"}

RX_RELAY = {
    "on": re.compile(r" host module on: rules (.+?), (\d+) players"),
    "link": re.compile(r" conn #(\d+) key=(\S+) room=(\S+) v=(\S+) joined \(token #\d+, client \"([^\"]*)\".*\)"
                       r"( - Host channel: to the host module| - Host channel asked, host module OFF)?\s*$"),
    "ignored": re.compile(r" conn #(\d+) .*Host-channel message type (\d+) ignored \(([^)]*)\)"),
    "refused": re.compile(r" host: conn #(\d+): join refused: (.*)$"),
    "waits": re.compile(r" host: conn #(\d+): join waits for its match file \((.*)\)$"),
    "there": re.compile(r" host: conn #(\d+): its match file is there now"),
    "joined": re.compile(r" host: (c(\d+)) joined match (\S+) \((\d+) console\(s\), player (\d+)"),
    "lost": re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d(?:\.\d+)?)Z? host: (c\d+): link lost"),
    "left": re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d(?:\.\d+)?)Z? host: (c\d+) left match (\S+): (.*)$"),
    "ended": re.compile(r" host: match (\S+) ended \("),
}
RX_GAME = {
    "bind": re.compile(r"Instance bind address \(EDEN_NX2_BIND_IP\): (\S+)"),
    "welcome": re.compile(r"thin client: Host channel: welcome \(server protocol (\d+)"),
    "refused": re.compile(r"thin client: Host channel: the server REFUSED this client (.*)"),
    "error": re.compile(r"thin client: Host channel: server error (.*)"),
    "event": re.compile(r"thin client: Host channel: (this console is OUT OF THE MATCH \([^)]*\)|match end from the "
                        r"server|link down|the server has no session of this client any more)"),
    "send": re.compile(r"Dusk host: game -> (?:Host|all \(Host copy\)) type=(0x[0-9a-f]+) size=(\d+) data=([0-9a-f]*)"),
    "crash": re.compile(r"\[hos\] crash report: (.+)$"),
    "answer": re.compile(r"Dusk host: Host -> game type=(0x[0-9a-f]+) size=(\d+) \(max \d+\) data=([0-9a-f]*)"),
    "poll": re.compile(r"Dusk host: game polls Host for type=(0x[0-9a-f]+)"),
    "load": re.compile(r"Dusk host: load watch: (start at Host 0x51|load done after \S+|no own 0x94 after \d+ s)"),
}
RX_MATCHLOG = re.compile(r"^\d+\.\d+ (c\d+): Dusk host: (?:Host -> game type=(0x[0-9a-f]+) |queued reply type="
                         r"(0x[0-9a-f]+) |game polls Host for type=(0x[0-9a-f]+))")
# (type, what) of the replies, in the order they come; LOAD / MAP mark where the game's own sends go
STEPS = ((0x33, "0x33 reached the game"), (0x4, "0x04 reached the game"), (0x73, "0x73 reached the game"),
         ("LOAD", "load started (c1 05 sent)"), (0x56, "0x56 queued for the game"), ("MAP", "start map opened (c2 00 sent)"),
         (0x51, "0x51 reached the game"), (0x47, "0x47 reached the game"))
# what the game sends before the Host has each reply: (type, data prefix, name); 0x73 waits 6 s after every join
TRIGGER = {0x33: (0x32, "", "join 0x32"), 0x4: (0x32, "", "join 0x32"), 0x73: (0x32, "", "join 0x32"),
           0x56: (0xc1, "05", "c1 05"), 0x51: (0x45, "", "start pick 0x45"), 0x47: (0x47, "00000000", "47 00000000")}
RX_MT = re.compile(r"^(?P<t>\d+\.\d+) (?P<c>c\d+): Dusk host: (?:Host -> game type=(?P<ht>0x[0-9a-f]+) size=\d+ "
                   r"(?:\(max \d+\) )?data=(?P<hd>[0-9a-f]*)|queued reply type=(?P<qt>0x[0-9a-f]+) .*?(?: after "
                   r"(?P<qa>\d+(?:\.\d+)?)s\b|$)|game -> \S+(?: \(Host copy\))? type=(?P<gt>0x[0-9a-f]+) size=\d+ "
                   r"data=(?P<gd>[0-9a-f]*)|virtue: the countdown of phase (?P<cn>\d+) runs \(from "
                   r"(?P<cl>\d+(?:\.\d+)?) s\))")
# the match after the go: names of the four phases, their countdowns when the Host's log has none (PhaseInfoParam of
# the solo rows as the live Host logs them: 360 / 360 / 300 s, the final 600 s), the countdown's start after the go
PHASES = ("phase I", "phase II", "phase III", "final")
PHASE_LEN = (360.0, 360.0, 300.0, 600.0)
CD_AFTER_GO = 10.0
# a pause of the game's main thread: its Host polls come "again after N s" (the plugin logs a poll type after 5 s
# without it). Live consoles at their phase I go: paused 5.4-6.2 s and stayed (mt-r1 12-01 / 12-03, e886 tester-12);
# paused 17.7 s and left the match by itself (e886 / e887 tester-11), as the port's solo run did after 9.5 s
# (2026-12-05 16:52:53-16:53:03 UTC: its own Gamesync leave 2 s after the pause)
RX_GAP = re.compile(r"Dusk host: game polls Host for type=0x[0-9a-f]+ \(again after (\d+(?:\.\d+)?) s\)")
LIVE_PAUSES = "live consoles stayed in their matches after pauses up to 6.2 s and left after one of 17.7 s"


def lines_of(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return [ln.rstrip("\r\n") for ln in f]
    except OSError:
        return None


def find_run(path):
    """the stand-in run folder: path itself (it has relay.log) or the newest runs/<time> of a stand-in dir"""
    if os.path.isfile(os.path.join(path, "relay.log")):
        return path
    runs = os.path.join(path, "runs")
    try:
        names = sorted(n for n in os.listdir(runs) if os.path.isfile(os.path.join(runs, n, "relay.log")))
    except OSError:
        return None
    return os.path.join(runs, names[-1]) if names else None


def find_log(path):
    if os.path.isdir(path):
        return next((os.path.join(path, n) for n in LOGS if os.path.isfile(os.path.join(path, n))), None)
    return path if os.path.isfile(path) else None


def read_relay(lines):
    r = {"on": None, "links": [], "ignored": {}, "refused": {}, "waits": {}, "there": set(), "joined": {}, "lost": {},
         "left": {}, "ended": set()}
    for ln in lines:
        if " conn #" not in ln and " host" not in ln:
            continue
        m = RX_RELAY["on"].search(ln)
        if m:
            r["on"] = (os.path.basename(m.group(1).replace("\\", "/")), int(m.group(2)))
            continue
        m = RX_RELAY["link"].search(ln)
        if m:
            client = m.group(5)
            bind = re.search(r"\bbind=(\S+)", client)
            r["links"].append({"conn": int(m.group(1)), "key": m.group(2), "room": m.group(3), "v": m.group(4),
                               "bind": bind.group(1) if bind else None, "host": " host=1" in " " + client,
                               "chan": None if not m.group(6) else "module" if "to the host module" in m.group(6) else "off"})
            continue
        m = RX_RELAY["lost"].search(ln)
        if m:
            r["lost"].setdefault(m.group(2), []).append(relay_time(m.group(1)))
            continue
        m = RX_RELAY["left"].search(ln)
        if m:
            r["left"].setdefault(m.group(2), []).append((relay_time(m.group(1)), m.group(3), m.group(4)))
            continue
        m = RX_RELAY["ended"].search(ln)
        if m:
            r["ended"].add(m.group(1))
            continue
        for k in ("ignored", "refused", "waits"):
            m = RX_RELAY[k].search(ln)
            if m:
                r[k].setdefault(int(m.group(1)), []).append(m.groups()[1:] if k == "ignored" else m.group(2))
                break
        else:
            m = RX_RELAY["there"].search(ln)
            if m:
                r["there"].add(int(m.group(1)))
            m = RX_RELAY["joined"].search(ln)
            if m:
                r["joined"].setdefault(int(m.group(2)), []).append(
                    {"cname": m.group(1), "match": m.group(3), "n": int(m.group(4)), "player": int(m.group(5))})
    return r


def relay_time(text):
    """epoch seconds of a relay.log time `2026-12-05 16:22:53.313` (UTC; the match logs count the same seconds)"""
    try:
        fmt = "%Y-%m-%d %H:%M:%S.%f" if "." in text else "%Y-%m-%d %H:%M:%S"
        return datetime.datetime.strptime(text, fmt).replace(tzinfo=datetime.timezone.utc).timestamp()
    except ValueError:
        return None


def utc(t):
    return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime("%H:%M:%S.%f")[:-3] + " UTC"


def read_match_times(path, cnames):
    """times in one match's Host log of the consoles cnames: Host -> game per type, the queued replies' due times
    (queued + after), the game's sends per type [(t, data)], and the last time the game sent anything"""
    mt = {"sent": {}, "due": {}, "game": {}, "last": None, "seq": [], "cd": {}}
    for ln in lines_of(path) or []:
        m = RX_MT.match(ln)
        if not m or m.group("c") not in cnames:
            continue
        t = float(m.group("t"))
        if m.group("ht"):
            ty = int(m.group("ht"), 16)
            mt["sent"].setdefault(ty, []).append(t)
            mt["seq"].append((t, "answer", ty, m.group("hd")))
        elif m.group("qt"):
            mt["due"].setdefault(int(m.group("qt"), 16), []).append(t + float(m.group("qa") or 0))
        elif m.group("gt"):
            ty = int(m.group("gt"), 16)
            mt["game"].setdefault(ty, []).append((t, m.group("gd")))
            mt["seq"].append((t, "send", ty, m.group("gd")))
            mt["last"] = t
        else:
            mt["cd"].setdefault(int(m.group("cn")), (t, float(m.group("cl"))))
    return mt


def walk(seq):
    """the course of one console's match from its messages in order [(t, kind, type, data)] (kind "answer" = Host ->
    game, "send" = the game's own; t None for the game's log, which has no times): one dict per start map and the
    phase after it (I, II, III, the final) holding the first time of each mark - map (c2 00 sent), list (0x51), ready
    (47 00000000 sent), go (0x47), end (0x76 23), c26 / c27 (final clock), decided (0xbe), result (0x50), event (the
    0x56 data after the result), 6b (after the result), deaths (0xb9 sent while the phase runs), c9; then 0x5e
    (answers), 5e_sent, the 0xbd
    (t, phase index), the game's 0xd5 after it (hub) or before it (left). Stops at a second join 0x32."""
    ph = [{}]
    w = {"ph": ph, "5e": [], "5e_sent": [], "bd": None, "hub": None, "left": None, "rejoin": False}
    mark = {"23": "end", "26": "c26", "27": "c27", "20": "site"}
    for t, kind, ty, d in seq:
        cur = ph[-1]
        started = "go" in cur
        if kind == "send":
            if ty == 0x32 and any("go" in p for p in ph):
                w["rejoin"] = True
                break
            if ty == 0xc2 and d.startswith("00"):
                if started and len(ph) < len(PHASES):
                    ph.append({})
                    cur = ph[-1]
                cur.setdefault("map", t)
            elif ty == 0x47 and d.startswith("00000000"):
                cur.setdefault("ready", t)
            elif ty == 0x5e:
                w["5e_sent"].append(t)
            elif ty == 0xb9 and started and not {"end", "decided", "result"} & set(cur):
                cur.setdefault("deaths", []).append(t)   # (the losers' 0xb9 at a time-out comes after the result)
            elif ty == 0xd5:
                if w["bd"] and w["hub"] is None:
                    w["hub"] = (t, d)
                elif not w["bd"] and w["left"] is None:
                    w["left"] = (t, d)
            continue
        if ty == 0x51:
            cur.setdefault("list", t)
        elif ty == 0x47:
            cur.setdefault("go", t)
        elif ty == 0x5e:
            w["5e"].append((t, d))
        elif ty == 0xbd:
            w["bd"] = w["bd"] or (t, len(ph) - 1)
        elif not started:
            continue
        elif ty == 0x76 and d[:2] in mark:
            cur.setdefault(mark[d[:2]], t)
        elif ty == 0xbe and d.startswith("01"):
            cur.setdefault("decided", t)
        elif ty == 0x50:
            cur.setdefault("result", t)
        elif ty == 0x56 and "result" in cur:
            cur.setdefault("event", []).append(d)
        elif ty == 0x6b and "result" in cur:
            cur.setdefault("6b", t)
        elif ty == 0xc9:
            cur.setdefault("c9", []).append(t)
    return w


def match_steps(gw, hw, cd):
    """the in-match steps of one console after its phase I go: [(what, reached the game, due time or None, detail)] in
    order, from the game's course gw (what it got) and the Host's hw (the times) and countdowns cd {phase: (t, s)}"""
    steps = []

    def at(t, s):
        return None if t is None else t + s

    def p(w, i):
        return w["ph"][i] if i < len(w["ph"]) else {}

    for i, name in enumerate(PHASES):
        g, h = p(gw, i), p(hw, i)
        if i:
            pg, ph_ = p(gw, i - 1), p(hw, i - 1)
            res = ph_.get("result")
            ev = pg.get("event") or []
            steps.append(("%s event 0x56" % name, bool(ev), at(res, 45), "handed: %s (the game polls 0x56 in the arena "
                          "after the %s result)" % (" ".join(ev) or "none", PHASES[i - 1])))
            if i < 3:   # (the game does not poll 0x6b before the final: mt-r1 P1, std.rules sends it all the same)
                steps.append(("%s 0x6b" % name, "6b" in pg, at(res, 60), "after the %s result" % PHASES[i - 1]))
            if i == 3:
                arena = [d for _, d in gw["5e"] if d != "02"]
                two = [d for _, d in gw["5e"] if d == "02"]
                ok = bool(arena) and (bool(two) or not gw["5e_sent"])
                steps.append(("final arena 0x5e", ok, at(res, 45), "arena %s; the game sent 0x5e %d time(s), 0x5e 02 "
                              "handed %d time(s)" % (arena[0] if arena else "not handed", len(gw["5e_sent"]),
                                                     len(two))))
            steps.append(("%s start map (c2 00 sent)" % name, "map" in g, at(res, 90), ""))
            steps.append(("%s start list 0x51" % name, "list" in g, at(h.get("map"), 90), ""))
            steps.append(("%s go 0x47" % name, "go" in g, at(h.get("ready"), 20) if h.get("ready") else
                          at(h.get("list"), 90), "the game %s its 47 00000000" % ("sent" if "ready" in g else
                                                                                   "has not sent")))
        c = cd.get(i + 1)
        end_due = c[0] + c[1] if c else at(h.get("go"), CD_AFTER_GO + PHASE_LEN[i])
        cd_text = "countdown %.0f s from %s" % (c[1], utc(c[0])) if c else "no countdown line: %.0f s after the go" % (
            PHASE_LEN[i])
        if i == 3 and "decided" not in g:
            for key, left in (("c26", 180), ("c27", 60)):
                steps.append(("final clock 0x76 %s (%d s left)" % (key[1:], left), key in g, at(end_due, 20 - left),
                              cd_text))
        if i == 3:
            steps.append(("final end (0x76 23 at the time-out, or 0xbe 01 decided)", "end" in g or "decided" in g,
                          at(end_due, 30), "decided (0xbe)" if "decided" in g else cd_text))
        else:
            steps.append(("%s end 0x76 23" % name, "end" in g, at(end_due, 30), cd_text))
        if i == 3 and g.get("deaths"):
            steps.append(("final put-back 0xc9", bool(g.get("c9")) or "decided" in g, at((h.get("deaths") or [None])[0],
                          20), "%d death report(s) 0xb9 in the final, %d 0xc9 handed" % (
                              len(g["deaths"]), len(g.get("c9") or []))))
        steps.append(("%s result 0x50" % name, "result" in g, at(h.get("end") or h.get("decided") or at(end_due, 30),
                                                                  20), ""))
    bi = gw["bd"][1] if gw["bd"] else None
    steps.append(("match result 0xbd", bool(gw["bd"]), at(p(hw, 3).get("result"), 30),
                  "" if bi is None else "handed in the %s, %s" % (PHASES[bi], "after its result" if "result" in
                                                                   p(gw, bi) else "before its result")))
    steps.append(("back to the hub (0xd5 sent)", bool(gw["hub"]), at(hw["bd"][0] if hw["bd"] else None, 120),
                  "0xd5 %s after the 0xbd" % gw["hub"][1] if gw["hub"] else "no 0xd5 after the 0xbd"))
    return steps


def game_end(label, g, relay, cnames, last=None):
    """(epoch, text) when the game is known to have ended: its crash report beside the log (time (UTC) line), else the
    relay's last `link lost` of its console followed by `left match`; (None, None) when it is not known"""
    lost = sorted(t for c in cnames for t in relay["lost"].get(c, []) if t)
    left = sorted((t, why) for c in cnames for t, _, why in relay["left"].get(c, []) if t)
    path = label.partition(" ")[2]
    folder = os.path.dirname(path) if os.path.isfile(path) else None
    crash = None
    crash_path = next((p for p in (os.path.join(folder, "logs", "afterglow_crash.txt"), os.path.join(folder, "afterglow_crash.txt")) if os.path.isfile(p)), None) if folder else None
    for ln in (lines_of(crash_path) or []) if crash_path else []:
        m = re.match(r"time \(UTC\): (\d{4}-\d\d-\d\d \d\d:\d\d:\d\d)", ln)
        if m:
            crash = [relay_time(m.group(1)), ""]
        elif crash and ln.startswith("what: "):
            crash[1] = ln[6:].split(":")[0].strip()
    bits = []
    end = None
    if crash and crash[0] and (not left or crash[0] <= left[-1][0] + 5) and (last is None or crash[0] >= last - 5):
        end = crash[0]
        bits.append("the port crashed at %s (afterglow_crash.txt%s)" % (utc(end), ": " + crash[1] if crash[1] else ""))
    elif g["crash"]:
        bits.append("the game log ends with a crash report line (no afterglow_crash.txt beside the log: time unknown)")
    if left:
        before = [t for t in lost if t <= left[-1][0]]
        if end is None:
            end = before[-1] if before else left[-1][0]
        bits.append("the relay lost its link at %s and counted it out at %s (%s)" % (
            utc(before[-1]) if before else "-", utc(left[-1][0]), left[-1][1][:80]))
    return (end, "; ".join(bits)) if end is not None or bits else (None, None)


def read_frontdoor(path):
    ev = []
    for ln in lines_of(path) or []:
        try:
            ev.append(json.loads(ln))
        except ValueError:
            pass
    return ev


def read_game(lines):
    g = {k: [] for k in RX_GAME}
    g["seq"] = []   # (None, "send" | "answer", type, data) in the log's order, for walk()
    g["gaps"] = []  # (len(seq) at that line, seconds) of the polls that came again after a pause (RX_GAP)
    for ln in lines:
        if "Dusk host" not in ln and "Instance bind address" not in ln:
            continue
        for k, rx in RX_GAME.items():
            m = rx.search(ln)
            if m:
                g[k].append(m.groups())
                if k in ("send", "answer"):
                    g["seq"].append((None, k, int(m.group(1), 16), m.group(3)))
                elif k == "poll":
                    gap = RX_GAP.search(ln)
                    if gap:
                        g["gaps"].append((len(g["seq"]), float(gap.group(1))))
                break
    return g


def read_stub(run, ev=()):
    """the stand-in's NPLN stub: the game's own Gamesync leaves [(t, uid)] from its server.log (a KeepUserSession stream
    the game half-closed; the uid from the stub's next line naming one within 3 s, else None) and {player id: uid}
    (state/npln_sessions.txt, else the front door's published match ev); None when the run has no server.log"""
    lines = lines_of(os.path.join(run, "server.log"))
    if lines is None:
        return None
    sev = []
    for ln in lines:
        try:
            e = json.loads(ln)
        except ValueError:
            continue
        if isinstance(e, dict) and isinstance(e.get("t"), (int, float)):
            sev.append(e)
    leaves = []
    for k, e in enumerate(sev):
        if e.get("ev") == "bidi-half-closed" and str(e.get("method", "")).endswith("/KeepUserSession"):
            uid = next((x["uid"] for x in sev[k + 1:k + 40] if x.get("uid") and x["t"] - e["t"] <= 3), None)
            leaves.append((e["t"], uid))
    uids = {}
    for ln in lines_of(os.path.join(run, "state", "npln_sessions.txt")) or []:
        p = ln.split()
        if len(p) >= 2 and p[0].isdigit() and p[1].startswith("u-"):
            uids[int(p[0])] = p[1]
    made = {e.get("match_id"): e.get("players") or [] for e in ev if e.get("event") == "online_match"}
    for e in ev:
        if e.get("event") == "online_match_published":
            for p, u in zip(made.get(e.get("match_id"), []), e.get("uids") or []):
                uids.setdefault(p, u)
    return {"leaves": leaves, "uids": uids}


def read_match_files(folder):
    out = []
    try:
        names = sorted(n for n in os.listdir(folder) if n.endswith(".match"))
    except OSError:
        return out
    for n in names:
        try:
            with open(os.path.join(folder, n), encoding="utf-8") as f:
                out.append((n, dict(ln.split("=", 1) for ln in f.read().splitlines() if "=" in ln)))
        except OSError:
            pass
    return out


def read_match_log(path, cnames):
    """{type: [sent, queued, polled]} of the consoles named cnames in one match's Host log"""
    book = {}
    try:
        f = open(path, encoding="utf-8", errors="replace")
    except OSError:
        return None
    with f:
        for ln in f:
            m = RX_MATCHLOG.match(ln)
            if m and m.group(1) in cnames:
                for i in (2, 3, 4):
                    if m.group(i):
                        book.setdefault(int(m.group(i), 16), [0, 0, 0])[i - 2] += 1
    return book


def pass_hashes(standin_dir):
    """{pass name: sha256 of its token} of the stand-in's test passes (the relay host's TicketByPass compares these)"""
    try:
        with open(os.path.join(standin_dir, "relay", "passes.json")) as f:
            return {name: hashlib.sha256(token.encode()).hexdigest() for name, token in json.load(f).items()}
    except (OSError, ValueError, AttributeError):
        return {}


def decode51(data, size=None):
    """the start list 0x51 as the Host builds it (core dusk_start.h EncodeList, LSB-first bits: u4 count, per record id
    (u2 kind: 2 = u14 + 1), tags A / B (u3, u8 index + 1 unless 4 = none), u1 flag, tag C, and when tag C is none the
    pose: u2 mode 3, x y z 25 bits each, two directions of 3 x 16 bits): [record ids], or None when the bytes do not
    parse. A list the game's log cut short (fewer bytes than its size; EDEN_NX2_DUSK_LOG_BYTES, 64 by default) gives
    its count only, as that many None"""
    try:
        b = bytes.fromhex(data)
    except ValueError:
        return None
    if not b:
        return None
    if size is not None and len(b) < size:
        return [None] * (b[0] & 0xf)
    pos = [0]

    def get(n):
        v = 0
        for i in range(n):
            k = pos[0]
            if k // 8 >= len(b):
                raise IndexError
            v |= ((b[k // 8] >> (k % 8)) & 1) << i
            pos[0] = k + 1
        return v

    def tag():
        t = get(3)
        if t != 4:
            get(8)
        return t

    try:
        count = get(4)
        if count > 8:
            return None
        ids = []
        for _ in range(count):
            kind = get(2)
            ids.append(-1 if kind == 0 else 0 if kind == 1 else get(14) + 1 if kind == 2 else get(6) + 10000000)
            tag(), tag(), get(1)
            if tag() == 4:
                if get(2) != 3:
                    return None
                get(75), get(96)
    except IndexError:
        return None
    return ids if (pos[0] + 7) // 8 == len(b) else None


RX_START51 = re.compile(r"^(\d+\.\d+) c\d+: Dusk host: start: sent type=0x51 len=\d+ data=\S* \(start map (\d+): the "
                        r"start list, (\d+) records, area limit -?\d+:((?: -?\d+:pick \S+ area -?\d+ point -?\d+)*)\)")


def read_start_lists(path):
    """the start lists the Host built in one match ([(start map, records, [ids])], its `start: sent type=0x51` lines;
    only the console that built a list logs it)"""
    out = []
    for ln in lines_of(path) or []:
        if "start: sent type=0x51" in ln:
            m = RX_START51.match(ln)
            if m:
                out.append((int(m.group(2)), int(m.group(3)), [int(x.split(":")[0]) for x in m.group(4).split()
                                                               if ":pick" in x]))
    return out


def both_rows(cross, ev, files, run):
    """the rows of a run with two or more games (`both: ...`): one match for all, a start list naming every player, every
    game at its phase I go, every game still in its session. cross: one dict per game from check()"""
    rows = []

    def row(ok, what, text, info=False):
        rows.append(("INFO" if info else "PASS" if ok else "FAIL", "both: " + what, text))

    n = len(cross)
    names = "/".join(c["tag"] for c in cross)
    # one match: the front door formed one match with every game's address and MATCHED each, and every game's
    # MatchJoin is in the same Host match, the last join counting all of them
    common = set.intersection(*[set(c["fd"]) for c in cross])
    made = [e for e in ev if e.get("event") == "online_match" and e.get("match_id") in common and all(
        c["ip"] in (e.get("addresses") or []) for c in cross)]
    rm = {c["match"] for c in cross}
    one = rm.pop() if len(rm) == 1 and None not in {c["match"] for c in cross} else None
    most = max(c["n"] for c in cross)
    mf = [f for _, f in files if made and f.get("match") == str(made[-1].get("match_id"))]
    players = sorted(made[-1].get("players") or []) if made else sorted(set().union(*[c["pids"] for c in cross]))
    if made and one and most == n:
        row(True, "one match", "front door match %s (players %s, MATCHED to %s), Host match %s (%d consoles at the last "
            "join)%s" % (made[-1].get("match_id"), ", ".join(map(str, players)), names, one, most,
                         ", match file players=%s" % mf[-1].get("players") if mf else ""))
    else:
        row(False, "one match", "%s; %s" % (
            "the front door formed no match naming all of %s with a MATCHED reply to each" % names if not made else
            "front door match %s names all" % made[-1].get("match_id"),
            "; ".join("%s: front door match(es) %s, Host match %s (%d console(s) at its join)" % (
                c["tag"], ", ".join(map(str, sorted(c["fd"]))) or "none", c["match"] or "none", c["n"]) for c in cross)))
    # the start list of phase I: the Host sends ONE 0x51 to every console (dusk_start.h StartDrain), naming all players
    host_lists = read_start_lists(os.path.join(run, "host", one + ".log")) if one else []
    firsts, bad, text = [], [], []
    for c in cross:
        if not c["lists"]:
            bad.append("%s got no start list (its row `0x51 reached the game`%s)" % (
                c["tag"], "; the game ended at %s" % utc(c["end"]) if c["end"] is not None else ""))
            continue
        size, data = c["lists"][0]
        ids = decode51(data, size)
        firsts.append(data[:2 * size])
        later = [decode51(d, s) for s, d in c["lists"][1:]]
        text.append("%s: %s%s" % (c["tag"], "does not parse (%d bytes)" % size if ids is None else "%d record(s)%s" % (
            len(ids), " (%s)" % ", ".join(map(str, ids)) if None not in ids else " (ids past the log's %d bytes)" %
            (len(data) // 2)), "; later lists %s" % " / ".join("?" if x is None else str(len(x)) for x in later)
            if later else ""))
        if ids is None or len(ids) != n:
            bad.append("%s's list has %s record(s), the match %d players" % (
                c["tag"], "unreadable" if ids is None else len(ids), n))
        elif None not in ids and sorted(ids) != players:
            bad.append("%s's list names %s, the match %s" % (c["tag"], ids, players))
    if len(set(firsts)) > 1:
        bad.append("the games got different lists (the Host sends one to all)")
    if host_lists:
        hm, hn, hids = host_lists[0]
        text.append("the Host: start map %d, %d records (%s)" % (hm, hn, ", ".join(map(str, hids))))
        if hids and sorted(hids) != players:
            bad.append("the Host's list names %s, the match %s" % (hids, players))
    row(not bad, "start list 0x51 names every player", "; ".join(bad + text) or "no list")
    # the phase I go: one 0x47 to all (`start go 40`: 01000000 when every console sent 47 00000000, else 01010000 40 s
    # after the start map's first c2 00)
    gos = [c for c in cross if c["go"]]
    times = [c["go_t"][0] for c in gos if c["go_t"]]
    text = "; ".join("%s: %s%s" % (c["tag"], c["go"][0][:8], " at %s" % utc(c["go_t"][0]) if c["go_t"] else "")
                     for c in gos)
    if len(gos) == n:
        row(True, "every game got its phase I go 0x47", "%s%s (01000000 = every console was ready, 01010000 = the start "
            "map's 40 s timer)" % (text, "; %.1f s apart" % (max(times) - min(times)) if len(times) == n else ""))
    else:
        row(False, "every game got its phase I go 0x47", "%s%s" % ("; ".join(
            "%s got none%s%s" % (c["tag"], " (the Host sent it at %s)" % utc(c["go_t"][0]) if c["go_t"] else "",
                                 " (the game ended at %s)" % utc(c["end"]) if c["end"] is not None else "")
            for c in cross if not c["go"]), "; " + text if text else ""))
    # every game stays in its session (the stub's log; each game's own row `game stays in its session` has the detail)
    if not all(c["stub"] for c in cross):
        row(True, "every game stays in its session", "not checked: the run has no stand-in stub server.log", info=True)
    elif any(c["gone"] is not None for c in cross):
        row(False, "every game stays in its session", "; ".join("%s left its Gamesync session itself at %s" % (
            c["tag"], utc(c["gone"])) for c in cross if c["gone"] is not None))
    elif len(gos) < n:
        row(True, "every game stays in its session", "not reached: %s never got its go" % "/".join(
            c["tag"] for c in cross if not c["go"]), info=True)
    else:
        row(True, "every game stays in its session", "no Gamesync leave of %s before its 0xbd / the run's end" % names)
    return rows


def check(run, games, standin_dir=None):
    """[(verdict, what, detail)] for the stand-in run folder and {label: game log lines}"""
    out = []

    def add(ok, what, text, info=False):
        out.append(("INFO" if info else "PASS" if ok else "FAIL", what, text))

    rl = lines_of(os.path.join(run, "relay.log")) or []
    relay = read_relay(rl)
    on = relay["on"]
    add(bool(on), "host module on", "rules %s, %d players default" % on if on else
        "relay.log has no `host module on` line: the relay ran without --host-rules (online_standin.py start ... --host "
        "RULES)")
    ev = read_frontdoor(os.path.join(run, "frontdoor.log"))
    files = read_match_files(os.path.join(run, "host_matches"))
    hashes = pass_hashes(standin_dir or os.path.dirname(os.path.dirname(os.path.abspath(run))))
    st = lines_of(os.path.join(run, "host", "status.txt")) or []
    stub = read_stub(run, ev)
    multi = len(games) > 1
    cross = []   # (one dict per game for the `both: ...` rows of a run with two or more games)
    for label, glines in games.items():
        g = read_game(glines)
        ip = g["bind"][0][0] if g["bind"] else "127.0.0.1"
        pre = "%s: " % TAGS.get(ip, ip) if multi else ""

        def addg(ok, what, text, info=False):
            add(ok, pre + what, text, info)

        # 2 front door matched / 3 match file
        passes = [e.get("console") for e in ev if e.get("event") == "online_player" and e.get("ip") == ip
                  and e.get("who") == "pass" and e.get("console")]
        pids = {e.get("pid") for e in ev if e.get("event") == "online_player" and e.get("ip") == ip}
        replied = {(e.get("match_id"), e.get("pid")) for e in ev if e.get("event") == "online_matched_reply"}
        mine = [e for e in ev if e.get("event") == "online_match" and ip in (e.get("addresses") or []) and any(
            (e.get("match_id"), p) in replied for p, a in zip(e.get("players") or [], e.get("addresses") or []) if a == ip)]
        if mine:
            text = "%d match(es) with a MATCHED reply to %s (ids %s), %s" % (
                len(mine), ip, ", ".join(str(e.get("match_id")) for e in mine[-4:]),
                "pass %s" % passes[-1] if passes else "no console ticket seen (no pass)")
        else:
            text = "no online_match with a MATCHED reply to %s in frontdoor.log (%d sign-in(s) from it%s)" % (
                ip, len(pids), "" if ev else "; no frontdoor.log")
        addg(bool(mine), "front door matched", text)
        name = passes[-1] if passes else None
        want = hashes.get(name)
        links = [k for k in relay["links"] if k["bind"] == ip]
        rooms = {k["room"] for k in links}
        listed = [(n, f) for n, f in files if want and want in f.get("passes", "").split(",")]
        good = [(n, f) for n, f in listed if not rooms or f.get("room") in rooms]
        if not name:
            addg(False, "match file lists the pass", "the front door named no pass for %s: no DUSKC1 console ticket "
                 "(EDEN_NX2_DUSK_CONSOLE) or DUSK_CONSOLE_IDENT off; %d match file(s)" % (ip, len(files)))
        else:
            addg(bool(good), "match file lists the pass", "%s (players=%s room=%s); %d of %d file(s) list pass %s" % (
                good[-1][0], good[-1][1].get("players"), good[-1][1].get("room"), len(listed), len(files), name)
                if good else "%d of %d match file(s) list pass %s%s%s" % (
                    len(listed), len(files), name, "" if want else " (its token is not in the stand-in's passes.json)",
                    "; their room is not the link's %s" % "/".join(sorted(rooms)) if listed else
                    "" if files else " (no host_matches: DUSK_HOST_MATCHES_DIR unset)"))

        # 4 relay link on the Host channel
        hl = [k for k in links if k["host"]]
        ign = sum(len(relay["ignored"].get(k["conn"], [])) for k in links)
        if any(k["chan"] == "module" for k in hl):
            k = [k for k in hl if k["chan"] == "module"][-1]
            addg(True, "relay link on the Host channel", "conn #%d key=%s room=%s v=%s (%d link(s) from %s)" % (
                k["conn"], k["key"], k["room"], k["v"], len(links), ip))
        else:
            addg(False, "relay link on the Host channel", "no link from %s (EDEN_NX2_DUSK_SHARE net://, the game's "
                 "plugin)" % ip if not links else "%d link(s) from %s, none with host=1 in its hello (thin client off)" % (
                     len(links), ip) if not hl else "`Host channel asked, host module OFF` on %d link(s); %d Host-channel "
                 "message(s) ignored" % (len(hl), ign))

        # 5 welcome, 6 join
        if g["welcome"]:
            addg(not g["refused"], "thin client welcome", "server protocol %s (%d welcome(s))%s" % (
                g["welcome"][0][0], len(g["welcome"]), "; REFUSED: %s" % g["refused"][0][0] if g["refused"] else ""))
        else:
            addg(False, "thin client welcome", "REFUSED: %s" % g["refused"][0][0] if g["refused"] else
                 "no `Host channel: welcome` line (no host module, or the plugin's thin client is off)")
        sends = [(int(t, 16), d) for t, _, d in g["send"]]
        joins = sum(t == 0x32 for t, _ in sends)
        addg(joins > 0, "join 0x32 sent", "%d join(s)" % joins if joins else "no `game -> Host type=0x32` (the game did "
             "not get to its join: Send hook / matchmaking)")

        # 7 MatchJoin
        conns = [k["conn"] for k in hl]
        joined = [j for c in conns for j in relay["joined"].get(c, [])]
        if joined:
            j = joined[-1]
            addg(True, "MatchJoin found the match file", "%s joined match %s (%d console(s), player %d)%s" % (
                j["cname"], j["match"], j["n"], j["player"], "" if len(joined) == 1 else "; %d joins" % len(joined)))
        else:
            why = [w for c in conns for w in relay["refused"].get(c, [])]
            wait = [w for c in conns for w in relay["waits"].get(c, [])]
            errs = [e[0] for e in g["error"]]
            addg(False, "MatchJoin found the match file", "join refused: %s" % why[-1] if why else
                 "join waited for its match file (%s) and never joined" % wait[-1] if wait else
                 "no join line for conn %s%s" % (", ".join("#%d" % c for c in conns) or "(no Host-channel link)",
                                                 "; the game got server error %s" % errs[-1] if errs else ""))

        # 8-14 replies and the game's load sends
        book = {}
        cn = {x["cname"] for x in joined}
        mt = read_match_times(os.path.join(run, "host", joined[-1]["match"] + ".log"), cn) if joined else \
            {"sent": {}, "due": {}, "game": {}, "last": None}
        open_logs = sorted({j["match"] for j in joined if j["match"] not in relay["ended"]})
        end, end_text = game_end(label, g, relay, cn, mt["last"])
        not_reached = []

        def nr(what, text):
            not_reached.append(what)
            addg(True, what, "not reached: the game ended at %s; %s" % (utc(end), text), info=True)

        for j in joined:
            b = read_match_log(os.path.join(run, "host", j["match"] + ".log"), cn)
            for t, v in (b or {}).items():
                acc = book.setdefault(t, [0, 0, 0])
                for i in range(3):
                    acc[i] = max(acc[i], v[i])   # (the same match log read once per join: take the largest)
        answers = {}
        for t, _, d in g["answer"]:
            answers.setdefault(int(t, 16), []).append(d)
        polled = {int(t[0], 16) for t in g["poll"]}
        for step, what in STEPS:
            if step == "LOAD":
                c1 = [d for t, d in sends if t == 0xc1]
                got = [d[:2] for d in answers.get(0xc1, [])]
                ok = any(d.startswith("05") for d in c1)
                text = "c1 sent: %s; the Host's c1 answers handed: %s" % (
                    " ".join(d[:2] for d in c1[:12]) or "none", " ".join(got[:8]) or "none")
                nr(what, text) if not ok and end is not None else addg(ok, what, text)
            elif step == "MAP":
                n = sum(1 for t, d in sends if t == 0xc2 and d.startswith("00"))
                text = "%d c2 00 send(s)" % n if n else "no `game -> Host type=0xc2 size=1 data=00`"
                nr(what, text) if not n and end is not None else addg(n > 0, what, text)
            else:
                n = len(answers.get(step, []))
                sent, queued, hpoll = book.get(step, [0, 0, 0])
                had = sorted(mt["sent"].get(step, []) + mt["due"].get(step, []))
                host = "the Host's match log: %s" % (
                    "sent %d, queued %d" % (sent, queued) if sent or queued else
                    "not in it yet (match still open: the relay writes the log in blocks)" if n and open_logs else
                    "never sent" if joined else "no match joined")
                tt, tpre, tname = TRIGGER[step]
                trig = [d for t, d in sends if t == tt and d.startswith(tpre)]
                if n:
                    addg(True, what, "handed %d time(s) (first data %s); %s" % (n, answers[step][0][:16], host))
                elif step == 0x56 and (sent or queued):
                    addg(True, what, "%s, due at %s (after the c1 05, as the original sends it with 4d / 6a / 75); the "
                         "game %s - it reads 0x56 later, in the arena, not during the load%s" % (
                             host, utc(had[0]) if had else "?", "polls 0x56 but has not taken it" if step in polled
                             else "has not polled 0x56 yet", "; the game ended at %s" % utc(end) if end else ""))
                elif end is not None and ((had and had[0] >= (mt["last"] or 0) - 1) or (not had and not trig)):
                    nr(what, "%s; %s" % (host, "the Host had it at %s, after the game's last message (%s)" % (
                        utc(had[0]), utc(mt["last"]) if mt["last"] else "none") if had else
                        "the game never sent its %s, which the Host answers" % tname))
                else:
                    addg(False, what, "not handed to the game; %s; the game %s it%s" % (
                        host, "polls" if step in polled else "never polled",
                        "; the game ended at %s" % utc(end) if end is not None else ""))

        # 15-38 the match itself
        gone = None   # (the game's own Gamesync leave after the go, before its 0xbd: the stub's log)
        if not answers.get(0x47):
            addg(True, "match: in-match steps", "not reached: the game never got its phase I go (0x47): phase ends, "
                 "results 0x50, 0x56 / 0x6b / 0x5e, the final, 0xbd and the hub not checked", info=True)
        else:
            gw, hw = walk(g["seq"]), walk(mt["seq"])
            # the game's own leave of its Gamesync session after the go and before its 0xbd (the stub's log)
            mine_u = {stub["uids"].get(p) for p in pids} - {None} if stub else set()
            go_t = min(mt["sent"].get(0x47) or [0.0]) or None
            bd_t = hw["bd"][0] if hw["bd"] else None
            gone = next((t for t, u in (stub["leaves"] if stub else []) if (u in mine_u if mine_u else not multi)
                         and (go_t is None or t >= go_t) and not (gw["bd"] is not None and (bd_t is None or
                                                                                            t >= bd_t - 1))), None)
            go_i = next((i for i, x in enumerate(g["seq"]) if x[1] == "answer" and x[2] == 0x47), len(g["seq"]))
            pause = max((s for i, s in g["gaps"] if i > go_i), default=None)
            gone_end, gone_how = (gone, "game left its session") if gone is not None and (
                end is None or gone < end) else (end, "game ended")
            alive = max([x for x in (mt["last"], gone_end) if x is not None], default=None)   # (the game sent until)
            steps = match_steps(gw, hw, mt["cd"])
            core = [k for k, s in enumerate(steps) if s[1] and not s[0].startswith(("match result", "back to"))]
            last_got = core[-1] if core else -1
            over = gw["bd"] is not None and not steps[-3][1]   # 0xbd before the final result: culled / ended early
            not_due, first_nr = [], None

            def nr_row(what, text, first=False):
                not_reached.append(what)
                addg(True, what, "not reached: the %s at %s%s; %s" % (
                    gone_how if gone_end is not None else "run ended", utc(gone_end if gone_end is not None else alive)
                    if (gone_end is not None or alive) else "?", " (the game's last message in the Host's match log)"
                    if first and gone_end is None else "", text), info=True)
            for k, (what, got, due, detail) in enumerate(steps):
                what = "match: " + what
                late = due is not None and alive is not None and alive >= due
                if got:
                    addg(True, what, detail or "reached the game")
                elif k < last_got:
                    addg(False, what, "not handed to the game, which went on to `%s`%s" % (
                        steps[last_got][0], "; " + detail if detail else ""))
                elif over and not what.startswith(("match: match result", "match: back to")):
                    not_due.append(what[len("match: "):])
                elif late:
                    addg(False, what, "not handed to the game: due by %s, the game sent on until %s%s" % (
                        utc(due), utc(alive), "; " + detail if detail else ""))
                elif first_nr:   # (a step after the first one the run's end cut off: short)
                    nr_row(what, "after `%s`" % first_nr)
                else:
                    first_nr = what[len("match: "):]
                    nr_row(what, "%s%s" % ("due by %s" % utc(due) if due else "due time unknown (no time for its "
                                           "cue in the Host's match log)", "; " + detail if detail else ""),
                           first=True)
            if not_due:
                addg(True, "match: the rest of the match", "not due: this console's match ended at its 0xbd (%s): "
                     "%s" % (
                    steps[-2][3], ", ".join(not_due)), info=True)
            if gw["left"] and not gw["bd"]:
                addg(True, "match: left the session", "the game sent 0xd5 %s before any 0xbd" % gw["left"][1],
                     info=True)
            if gw["rejoin"]:
                addg(True, "match: another match", "the game joined again after this match (0x32): only the first "
                     "match is checked", info=True)
            if stub is not None:   # (the stand-in's stub log is there: did the game stay in its session?)
                pz = "; its longest main-thread pause after the go: %.1f s (Host polls `again after %.1f s` in the " \
                     "game's log; %s)" % (pause, pause, LIVE_PAUSES) if pause else ""
                if gone is not None:
                    lm = mt["last"]
                    out_t = next((t for c in cn for t, _, _ in sorted(relay["left"].get(c, [])) if t and t >= gone),
                                 None)
                    addg(False, "game stays in its session", "the game left its Gamesync session itself at %s (the "
                         "stub's server.log: the game half-closed its KeepUserSession stream)%s, before any 0xbd%s%s" % (
                             utc(gone), ", %.1f s after its last message to the Host (%s)" % (gone - lm, utc(lm)) if lm
                             and gone >= lm else "", "; the relay counted it out only at %s" % utc(out_t) if out_t
                             else "", pz))
                else:
                    addg(True, "game stays in its session", "no Gamesync leave of the game before %s%s" % (
                        "its 0xbd" if gw["bd"] is not None else "the run's end", pz))
        if end_text:
            addg(True, "game ended" if gone is None or "crash" in end_text else "relay counted it out", end_text,
                 info=True)
        for m in open_logs:
            addg(True, "host match log", "match %s was still open at the check (relay.log has no `match %s ended`): "
                 "the relay writes its match log in 4 KiB blocks, so its last seconds can be missing; check again "
                 "after the match ended or the stand-in stopped" % (m, m), info=True)

        for x in g["load"][:3]:
            addg(True, "load watch", x[0], info=True)
        events = [x[0] for x in g["event"]] + ["server error " + e[0] for e in g["error"]]
        if events:
            addg(True, "thin client", "%d line(s): %s" % (len(events), "; ".join(events[:4])), info=True)
        for j in joined[-1:]:
            sl = next((s for s in st if s.startswith(j["match"] + " ")), None)
            addg(True, "host status", sl[:200] if sl else "match %s not in status.txt (ended, or no status yet)" %
                 j["match"], info=True)
        cross.append({"tag": TAGS.get(ip, ip), "ip": ip, "pids": pids, "fd": {e.get("match_id") for e in mine},
                      "match": joined[-1]["match"] if joined else None, "n": max([j["n"] for j in joined] or [0]),
                      "lists": [(int(s), d) for t, s, d in g["answer"] if int(t, 16) == 0x51],
                      "go": answers.get(0x47, []), "go_t": sorted(mt["sent"].get(0x47, [])), "gone": gone,
                      "stub": stub is not None, "end": end})
    if multi:
        out += both_rows(cross, ev, files, run)
    return out


def report(results):
    for v, what, text in results:
        print("%s %s -- %s" % (v, what, text))
    fails = [w for v, w, _ in results if v == "FAIL"]
    nr = [w for v, w, t in results if v == "INFO" and t.startswith("not reached")]
    names = ", ".join(nr[:4]) + (" and %d more" % (len(nr) - 4) if len(nr) > 4 else "")
    print("host_run_check: %d PASS, %d FAIL, %d INFO; %s" % (
        sum(v == "PASS" for v, _, _ in results), len(fails), sum(v == "INFO" for v, _, _ in results),
        "first FAIL: %s" % fails[0] if fails else
        "every step it reached passed; not reached (the game or the run ended first): %s" % names if nr else
        "every step passed"))
    return 1 if fails else 0


# ---- selftest: synthetic files in the formats above (test values only) -------------------------------------------
def _write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def _rt(t):
    return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S.000Z")


def _encode51(ids):
    """a start list 0x51 as the Host builds it (dusk_start.h EncodeList): per player no pick, area 0, point pose"""
    bits = []

    def put(v, n):
        bits.extend((v >> i) & 1 for i in range(n))

    put(len(ids), 4)
    for k, p in enumerate(ids):
        put(2, 2), put(p - 1, 14)               # id
        put(4, 3)                               # tag A: no pick
        put(3, 3), put(1, 8)                    # tag B: (3, area 0)
        put(0, 1), put(4, 3), put(3, 2)         # flag, tag C none, pose mode 3
        for v in (10000000 + k, 10002000, 10000500):
            put(v, 25)
        for v in (0x7ff8, 0x7ff8, 0x7ff8, 0x7ff8, 0x9000, 0x7ff8):
            put(v, 16)
    out = bytearray((len(bits) + 7) // 8)
    for i, v in enumerate(bits):
        out[i // 8] |= v << (i % 8)
    return out.hex()


def _match_items(o, lazy56):
    """the in-match course after the phase I go (seconds after it, kind, type, data), as the mt-r1 lab match took it:
    phases of 360 / 360 / 300 s from a countdown 4 s after each go, result with the 76 23, 0x56 / 0x6b 15 s later,
    start map 22 s after the result, pick, list, go; before the final the arena 0x5e; the final's clock 76 26 / 27 /
    23, its result, 0xbd 12 s later, 0xd5 6 s after that. o: culled_after (phase index), decided, death, no_c9,
    no_hub; filler sends (0x1b) every 30 s keep the game visibly running"""
    items, t, lens = [], 0.0, (360.0, 360.0, 300.0, 600.0)
    events = ("60040000", "c4040000", "d0070000")
    for i in range(4):
        cd = t + 4
        items.append((cd, "host", i + 1, lens[i]))
        items += [(f, "send", 0x1b, "2ef3ff44") for f in range(int(t) + 30, int(cd + lens[i]), 30)]
        if i == 3 and o.get("death"):
            items.append((t + 50, "send", 0xb9, "01"))
            if not o.get("no_c9"):
                items.append((t + 50.5, "answer", 0xc9, "0000"))
        if i == 3 and o.get("decided"):
            items += [(t + 100, "answer", 0xbe, "01"), (t + 102, "answer", 0x50, "88d00700")]
            res = t + 102
        else:
            end = cd + lens[i]
            if i == 3:
                items += [(end - 180, "answer", 0x76, "26"), (end - 60, "answer", 0x76, "27")]
            items += [(end, "answer", 0x76, "23"), (end + 0.01, "answer", 0x50, "85e20700")]
            res = end + 0.01
        if i == 3 or o.get("culled_after") == i:
            items.append((res + 12, "answer", 0xbd, "00000000"))
            if not o.get("no_hub"):
                items.append((res + 18, "send", 0xd5, "0d"))
            break
        if i == 0 and lazy56:
            items.append((res + 15, "answer", 0x56, "ffffffff"))
        items += [(res + 15.01, "answer", 0x56, events[i])] + ([(res + 16, "answer", 0x6b, "0000")] if i < 2 else [])
        if i == 2:
            items += [(res + 15.5, "answer", 0x5e, "8400"), (res + 17, "send", 0x5e, "297e00"),
                      (res + 17.2, "answer", 0x5e, "02")]
        m = res + 22
        items += [(m, "send", 0xc2, "00"), (m + 15, "send", 0x45, "fc3dff44"),
                  (m + 16, "answer", 0x51, o.get("list51", "e31cc20d")),
                  (m + 19, "send", 0x47, "00000000"), (m + 20, "answer", 0x47, "01000000")]
        t = m + 20
    return sorted(items, key=lambda x: x[0])


def _fixture(d, games=("127.0.0.1",), module=True, refuse=None, stop_after=None, welcome_b=True, lazy56=False,
             crash_at=None, open_match=False, host_skip=None, match=None, split=False, list_records=None,
             stop_after_b=None):
    """a stand-in dir d with one run; the games on the given addresses; module off (H8's run), a refused join, or the
    replies stopping after a step. lazy56: the Host queues 0x56 and the game never polls it (H1's run 4); crash_at: the
    game crashes at that flow item (crash report beside its log, the relay's link lost / left lines); open_match: no
    `match .. ended` in relay.log; host_skip: a reply the Host never sends. match: the game goes on into the match
    (_match_items) with these options besides: stop (seconds after the go: the game's log ends there), crash (it
    crashed then), host_skip [(type, n)] (the Host never sends its n-th in-match reply of that type; the game then
    only waits), game_skip [(type, n)] (the Host sends it, the game never takes it and goes on), tail (seconds of
    filler sends after the last item), no_cd (no countdown lines in the Host's log), leave (seconds after the go: the
    game pauses 9.5 s there and then leaves its Gamesync session itself, as H1's run 20261205_164921Z did: the stub's
    server.log gets the KeepUserSession half-close, the relay counts it out 25.5 s after its last message), leaver
    (the index of the one game that leaves; default every game), stub (a server.log also without a leave; a game that
    got its 0xbd closes the stream 2 s after its hub 0xd5), uid_map "frontdoor" (the uids only in the front door's
    published match, no state/npln_sessions.txt). Two games: split (each game is matched and joined alone: two front
    door matches, two Host matches), list_records (the Host's start lists name only the first n players),
    stop_after_b (stop_after for game B only). Returns (run, {label: path})"""
    run = os.path.join(d, "runs", "20000101_000000")
    toks = {"standin%d" % (i + 1): "t%032d" % (i + 1) for i in range(2)}
    _write(os.path.join(d, "relay", "passes.json"), json.dumps(toks))
    ts = "2000-01-01 00:00:00.000Z "
    rl = [ts + "peer datagrams on"]
    if module:
        rl.append(ts + "host module on: rules C:/x/std.rules, 2 players, 60 Hz virtual polls, match files x, allow "
                  "list off")
    fd = []
    match_id = "m1-1"
    hashes = []
    for i, ip in enumerate(games):
        key, conn = "standin%d" % (i + 1), 5 + i
        hashes.append(hashlib.sha256(toks[key].encode()).hexdigest())
        fd.append({"event": "online_player", "pid": 2002 + i, "ip": ip, "who": "pass", "console": key})
        rl.append(ts + 'conn #%d key=%s room=standin v=198.18.0.%d joined (token #1, client "NetShare/1 windows host=1 '
                  'peer=1 bind=%s ident=pass", 1 member(s), 0 entries, vaddr by pass)%s' % (
                      conn, key, i + 1, ip, " - Host channel: to the host module" if module else
                      " - Host channel asked, host module OFF"))
        if not module:
            rl.append(ts + "conn #%d key=%s room=standin v=x: Host-channel message type 20 ignored (no host module on "
                      "this relay); the link stays" % (conn, key))
    players = [2002 + i for i in range(len(games))]
    list51 = _encode51(players[:len(games) if list_records is None else list_records])
    mid_of = {i: ("m%d-%d" % (i + 1, i + 1) if split else match_id) for i in range(len(games))}
    if split:
        fd += [{"event": "online_match", "match_id": i + 1, "players": [p], "addresses": [games[i]]}
               for i, p in enumerate(players)]
    else:
        fd.append({"event": "online_match", "match_id": 1, "players": players, "addresses": list(games)})
    stubbed = match is not None and (match.get("leave") is not None or match.get("stub"))
    uid_of = {2002 + i: "u-%016d" % (2002 + i) for i in range(len(games))}
    sev = []   # the stub's server.log
    if stubbed:
        fd.append({"event": "online_match_published", "match_id": 1, "uids": [uid_of[2002 + i] for i in
                                                                               range(len(games))]})
        if match.get("uid_map") != "frontdoor":
            _write(os.path.join(run, "state", "npln_sessions.txt"), "# npln stub game sessions\nt 946684800.0\n" +
                   "".join("%d %s gs-0001 1 946684800.0\n" % (p, u) for p, u in uid_of.items()))
    fd += [{"event": "online_matched_reply", "match_id": i + 1 if split else 1, "pid": 2002 + i}
           for i in range(len(games))]
    _write(os.path.join(run, "frontdoor.log"), "".join(json.dumps(e) + "\n" for e in fd))
    if module:
        for k, hs in enumerate([[h] for h in hashes] if split else [hashes]):
            _write(os.path.join(run, "host_matches", "m946684800-%d.match" % (k + 1)), "players=%d\npasses=%s\nroom="
                   "standin\nmatch=%d\nmade=946684800.0\n" % (len(hs), ",".join(hs), k + 1))
    hlogs, logs = {}, {}
    for i, ip in enumerate(games):
        conn, c = 5 + i, "c%d" % (5 + i)
        mid = mid_of[i]
        hlog = hlogs.setdefault(mid, [])   # (this game's Host match log)
        if module and refuse:
            rl.append(ts + "host: conn #%d: join refused: %s" % (conn, refuse))
        elif module:
            rl.append(ts + "host: %s joined match %s (%d console(s), player %d, room standin)" % (
                c, mid, 1 if split else i + 1, 2002 + i))
        gl = ["[hos host] Plugin <Warning> Instance bind address (EDEN_NX2_BIND_IP): %s" % ip,
              "[hos host] Plugin <Info> Dusk host: thin client (no rules in this build): main build X at 0x80000000"]
        if module and (welcome_b or i == 0):
            gl.append("[hos T] Plugin <Info> Dusk host: thin client: Host channel: welcome (server protocol 1, resume "
                      "after reply 0)")
        gl.append("[hos M] Plugin <Info> Dusk host: game -> Host type=0x32 size=165 data=1c6579... lr=0x14d5f0c")
        hlog.append("946684800.000 %s: Dusk host: game -> Host type=0x32 size=165 data=1c lr=0x0" % c)
        flow = [(0x33, "b05368"), (0x4, "0a2112"), (0x73, "00000000"), ("c1", "01"), (0xc1, "02"), ("c1", "05"),
                (0xc1, "06"), (0x56, "ffffffff"), ("c2", "00"), ("45", "fc3dff44421f8c"), (0x51, list51),
                ("47", "00000000"), (0x47, "01000000")]
        handing, alive, crashed = True, True, None   # (the client hands the replies up to stop_after, then none)
        stop_here = stop_after_b if i == 1 and stop_after_b is not None else stop_after
        sent_game = {"32"}
        for k, (t, data) in enumerate(flow):
            at = 946684801.0 + k   # (one second per item after the join)
            if t == crash_at and alive:
                alive, crashed = False, at
            if isinstance(t, str):
                if module and not refuse and alive:
                    how = "all (Host copy)" if t == "45" else "Host"
                    gl.append("[hos M] Plugin <Info> Dusk host: game -> %s type=0x%s size=%d data=%s lr=0x1" % (
                        how, t, len(data) // 2, data))
                    hlog.append("%.3f %s: Dusk host: game -> %s type=0x%s size=%d data=%s lr=0x0" % (
                        at, c, how, t, len(data) // 2, data))
                    sent_game.add(t)
                continue
            if t == 0x56 and lazy56:   # queued for the game, which does not poll it during the load
                if module and not refuse and alive:
                    hlog.append("%.3f %s: Dusk host: queued reply type=0x56 size=4 for type=0xc1 after 1.1s" % (at, c))
                continue
            if alive:
                gl.append("[hos M] Plugin <Info> Dusk host: game polls Host for type=%#x (first time) lr=0x1" % t)
            if not module or refuse or t == host_skip or {0x51: "45", 0x47: "47"}.get(t, "32") not in sent_game:
                continue
            if t == 0x51 and (i == 0 or split):   # (the console that built the list logs it)
                hlog.append("%.3f %s: Dusk host: start: sent type=0x51 len=%d data=%s (start map 1: the start list, %d "
                            "records, area limit 4:%s) to ALL consoles: this one's reply queue + %d through toall" % (
                                at, c, len(data) // 2, data, len(data) and int(data[1], 16),
                                "".join(" %d:pick none area 0 point %d" % (p, k) for k, p in enumerate(
                                    players[:int(data[1], 16)])), len(games) - 1))
            hlog.append("%.3f %s: Dusk host: Host -> game type=%#x size=%d (max 65536) data=%s lr=0x0" % (
                at, c, t, len(data) // 2, data))
            if handing and alive:
                gl.append("[hos M] Plugin <Info> Dusk host: Host -> game type=%#x size=%d (max 1024) data=%s lr=0x1 "
                          "id=1" % (t, len(data) // 2, data))
            handing = handing and t != stop_here
        if match is not None and module and not refuse and alive and handing:
            t0 = last = 946684800.0 + len(flow)   # (the go's second in the flow above)
            leaves = match.get("leave") is not None and match.get("leaver", i) == i
            stop, n = match["leave"] if leaves else match.get("stop"), {}
            hub = None
            for rel, kind, ty, data in _match_items(dict(match, list51=list51), lazy56):
                if stop is not None and rel > stop:
                    break
                at = t0 + rel
                if kind == "host":
                    if not match.get("no_cd"):
                        hlog.append("%.3f %s: Dusk host: virtue: the countdown of phase %d runs (from %.2f s)" % (
                            at, c, ty, data))
                    continue
                if kind == "send":
                    how = "all (Host copy)" if ty in (0x45, 0x1b) else "Host"
                    gl.append("[hos M] Plugin <Info> Dusk host: game -> %s type=%#x size=%d data=%s lr=0x1" % (
                        how, ty, len(data) // 2, data))
                    hlog.append("%.3f %s: Dusk host: game -> %s type=%#x size=%d data=%s lr=0x0" % (
                        at, c, how, ty, len(data) // 2, data))
                    last = at
                    hub = at if ty == 0xd5 else hub
                    continue
                n[ty] = n.get(ty, 0) + 1
                if (ty, n[ty]) in match.get("host_skip", ()):
                    break   # (the game waits for it: only the tail's filler sends follow)
                hlog.append("%.3f %s: Dusk host: Host -> game type=%#x size=%d (max 65536) data=%s lr=0x0" % (
                    at, c, ty, len(data) // 2, data))
                if (ty, n[ty]) not in match.get("game_skip", ()):
                    gl.append("[hos M] Plugin <Info> Dusk host: Host -> game type=%#x size=%d (max 1024) data=%s "
                              "lr=0x1 id=1" % (ty, len(data) // 2, data))
                last = at
            for k in range(1, int(match.get("tail", 0)) // 10 + 1):
                hlog.append("%.3f %s: Dusk host: game -> all (Host copy) type=0x1b size=4 data=2ef3ff44 lr=0x0" % (
                    last + 10 * k, c))
                gl.append("[hos M] Plugin <Info> Dusk host: game -> all (Host copy) type=0x1b size=4 data=2ef3ff44 "
                          "lr=0x1")
            if match.get("crash") and stop is not None:
                crashed = t0 + stop
            if leaves:   # (its main thread pauses 9.5 s, then the game leaves its session; nothing more from it)
                gl += ["[hos M] Plugin <Info> Dusk host: game polls Host for type=%#x (again after 9.5 s) lr=0x1" % ty
                       for ty in (0x17, 0xd6, 0x39)]
                sev += [{"ev": "bidi-half-closed", "method": "/nn.npln.gamesync.v1.Gamesync/KeepUserSession",
                         "t": last + 11.5},
                        {"ev": "gamesync-write", "uid": uid_of[2002 + i], "session": "gs-0001", "docs": {},
                         "t": last + 11.8}]
                rl.append("%s host: %s left match %s: silent for too long (its game stopped sending; link still open): "
                          "25.5 s since its last game message" % (_rt(last + 25.5), c, mid))
            elif stubbed and hub is not None:   # (the normal leave on the way to the hub)
                sev += [{"ev": "bidi-half-closed", "method": "/nn.npln.gamesync.v1.Gamesync/KeepUserSession",
                         "t": hub + 2}, {"ev": "gamesync-write", "uid": uid_of[2002 + i], "session": "gs-0001",
                                         "docs": {}, "t": hub + 2.3}]
        if crashed is not None:
            folder = os.path.join(d, "game_" + TAGS.get(ip, ip))
            _write(os.path.join(folder, "afterglow_crash.txt"), "Afterglow crash report (HOS_CRASH_REPORT=1).\n"
                   "time (UTC): %s\nwhat: exception 0xc0000005, access violation: read at 0x140\n" %
                   datetime.datetime.fromtimestamp(crashed, datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S"))
            gl.append("[hos] crash report: %s" % os.path.join(folder, "afterglow_crash.txt"))
            rl.append("%s host: %s: link lost; kept 15000 ms for a resume" % (_rt(crashed + 6), c))
            rl.append("%s host: %s left match %s: no link for too long (a disconnect)" % (
                _rt(crashed + 21), c, mid))
        logs[TAGS.get(ip, ip)] = os.path.join(d, "game_" + TAGS.get(ip, ip), "game.log")
        _write(logs[TAGS.get(ip, ip)], "\n".join(gl) + "\n")
    if module and not refuse and not open_match:
        rl += ["2000-01-01 00:00:59.000Z host: match %s ended (no console left)" % m for m in hlogs]
    if stubbed:
        sev.insert(0, {"ev": "listening", "port": 28444, "t": 946684799.0})
        _write(os.path.join(run, "server.log"), "".join(json.dumps(e) + "\n" for e in sorted(sev, key=lambda e: e["t"])))
    _write(os.path.join(run, "relay.log"), "\n".join(rl) + "\n")
    if module:
        for m, hl in hlogs.items():
            _write(os.path.join(run, "host", m + ".log"), "\n".join(hl) + "\n")
        _write(os.path.join(run, "host", "status.txt"), "# host module status\n%s t:1 age 9s %d/%d consoles msgs 1 replies "
               "1 joins 1 resumes 0 leaves 0\n" % (match_id, len(games), len(games)))
    return run, logs


def selftest():
    import subprocess
    import tempfile
    bad = 0

    def fails_of(run, logs):
        return sorted({w for v, w, _ in check(run, {k: lines_of(p) for k, p in logs.items()}) if v == "FAIL"})

    replies = ["0x33 reached the game", "0x04 reached the game", "0x73 reached the game", "0x56 queued for the game",
               "0x51 reached the game", "0x47 reached the game"]
    with tempfile.TemporaryDirectory() as tmp:
        n = [0]

        def case(name, want, **kw):
            nonlocal bad
            n[0] += 1
            d = os.path.join(tmp, "s%d" % n[0])
            run, logs = _fixture(d, **kw)
            got = fails_of(run, logs)
            ok = got == sorted(want)
            bad += not ok
            print("%s %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else ": FAIL lines %s, expected %s" % (got, sorted(want))))
            return d, run, logs

        dpass, rpass, lpass = case("solo, the whole chain to the go", [])
        case("module off (H8's run 20261205_150959Z)", ["host module on", "match file lists the pass",
             "relay link on the Host channel", "thin client welcome", "MatchJoin found the match file",
             "load started (c1 05 sent)", "start map opened (c2 00 sent)"] + replies, module=False)
        case("join refused", ["MatchJoin found the match file", "load started (c1 05 sent)",
             "start map opened (c2 00 sent)"] + replies, refuse="no match of the front door lists this pass")
        _, r51, l51 = case("stops at the start list: the Host sent 0x51, the game never got it",
                           ["0x51 reached the game", "0x47 reached the game"], stop_after=0x56)
        det = [t for v, w, t in check(r51, {k: lines_of(p) for k, p in l51.items()}) if w == "0x51 reached the game"]
        ok = bool(det) and "sent 1" in det[0] and "polls" in det[0]
        bad += not ok
        print("%s the 0x51 FAIL says the Host sent it and the game polls it (%s)" % ("ok  " if ok else "FAIL", det[:1]))
        def rows_of(run, logs):
            return check(run, {"0 " + p: lines_of(p) for p in logs.values()})

        def expect(name, ok, detail):
            nonlocal bad
            bad += not ok
            print("%s %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else " (%s)" % (detail,)))

        _, r, l = case("0x56 queued, never polled by the game (H1's run 4): no FAIL", [], lazy56=True)
        det = [t for v, w, t in rows_of(r, l) if w == "0x56 queued for the game"]
        expect("  its detail says queued and not polled yet", bool(det) and "queued 1" in det[0] and
               "has not polled 0x56" in det[0], det[:1])
        for name, kw, step, why in (
                ("crash before its 47 00000000", {"crash_at": "47"}, "0x47 reached the game", "never sent its 47 00000000"),
                ("crash after the Host sent 0x47, before the game took it", {"crash_at": 0x47}, "0x47 reached the game",
                 "after the game's last message"),
                ("crash at the load, before c1 05", {"crash_at": "c1", "lazy56": True}, "load started (c1 05 sent)",
                 "c1 sent: none")):
            _, r, l = case(name + ": not reached, no FAIL", [], **kw)
            rows = rows_of(r, l)
            nr = [(w, t) for v, w, t in rows if v == "INFO" and t.startswith("not reached")]
            expect("  %s is INFO `not reached: the game ended at ...` (%s)" % (step, why),
                   any(w == step and "the game ended at 00:00:" in t and why in t for w, t in nr), nr[:3])
            expect("  a `game ended` line names the crash report and the relay",
                   any(w == "game ended" and "afterglow_crash.txt" in t and "counted it out" in t for _, w, t in rows),
                   [t for _, w, t in rows if w == "game ended"])
        _, r, l = case("the Host never sent 0x51 after the game's pick, then a crash: still a FAIL",
                       ["0x51 reached the game"], crash_at="47", host_skip=0x51)
        _, r, l = case("match still open at the check: no FAIL", [], open_match=True)
        expect("  an INFO `host match log` says it can lag", any(
            w == "host match log" and "still open" in t for v, w, t in rows_of(r, l) if v == "INFO"), "")
        case("two games, both through", [], games=("127.0.0.1", "127.0.0.2"))
        case("two games, B without its welcome", ["B: thin client welcome"], games=("127.0.0.1", "127.0.0.2"),
             welcome_b=False)

        # the match itself: rows "match: ..."
        def mrows(r, l):
            return [(v, w[len("match: "):], t) for v, w, t in rows_of(r, l) if w.startswith("match: ")]

        rows = mrows(rpass, lpass)
        expect("  the chain to the go: in-match steps INFO `not reached: the run ended at ...`", rows and all(
            v == "INFO" and t.startswith("not reached: the run ended at") for v, _, t in rows), rows[:2])
        whole = ["phase I end 0x76 23", "phase I result 0x50"]
        for p in ("phase II", "phase III", "final"):
            whole += ["%s event 0x56" % p] + (["final arena 0x5e"] if p == "final" else ["%s 0x6b" % p]) + [
                "%s start map (c2 00 sent)" % p, "%s start list 0x51" % p, "%s go 0x47" % p] + ([
                    "final clock 0x76 26 (180 s left)", "final clock 0x76 27 (60 s left)",
                    "final end (0x76 23 at the time-out, or 0xbe 01 decided)"] if p == "final" else [
                    "%s end 0x76 23" % p]) + ["%s result 0x50" % p]
        whole += ["match result 0xbd", "back to the hub (0xd5 sent)"]
        _, r, l = case("a whole match: phases I-III, the final, 0xbd, the hub", [], lazy56=True, match={})
        rows = mrows(r, l)
        expect("  every in-match step PASS, in order (%d rows)" % len(rows), [w for _, w, _ in rows] == whole and all(
            v == "PASS" for v, _, _ in rows), [(v, w) for v, w, _ in rows if v != "PASS"] or [w for _, w, _ in rows])
        expect("  phase II's 0x56 detail names ffffffff and the event", any(
            w == "phase II event 0x56" and "ffffffff 60040000" in t for _, w, t in rows), rows[2:3])
        _, r, l = case("the run ends in phase II: no FAIL", [], lazy56=True, match={"stop": 500})
        rows = mrows(r, l)
        expect("  phase II go PASS, its end INFO `not reached: the run ended at ...; due by ...`", any(
            w == "phase II go 0x47" and v == "PASS" for v, w, _ in rows) and any(
            w == "phase II end 0x76 23" and v == "INFO" and t.startswith("not reached: the run ended at") and
            "due by" in t
            for v, w, t in rows), rows[6:9])
        _, r, l = case("culled after phase I: 0xbd and the hub, the rest not due", [], match={"culled_after": 0})
        rows = mrows(r, l)
        expect("  0xbd / hub PASS, one INFO `not due` row", [(v, w) for v, w, _ in rows if v == "PASS"] == [
            ("PASS", "phase I end 0x76 23"), ("PASS", "phase I result 0x50"), ("PASS", "match result 0xbd"),
            ("PASS", "back to the hub (0xd5 sent)")] and any(
            w == "the rest of the match" and t.startswith("not due") for v, w, t in rows), rows)
        case("the Host never sends the phase II result, the game waits 60 s", ["match: phase II result 0x50"],
             match={"host_skip": [(0x50, 2)], "tail": 60})
        case("the game never takes the 0x56 after phase I and goes on", ["match: phase II event 0x56"], lazy56=True,
             match={"game_skip": [(0x56, 1), (0x56, 2)]})
        _, r, l = case("a decided final (0xbe): no clock rows", [], match={"decided": True})
        rows = mrows(r, l)
        expect("  final end PASS `decided`, no final clock rows", any(
            w.startswith("final end") and v == "PASS" and "decided" in t for v, w, t in rows) and not any(
            w.startswith("final clock") for _, w, _ in rows), [w for _, w, _ in rows][-8:])
        _, r, l = case("a death in the final, put back with 0xc9", [], match={"death": True})
        expect("  final put-back 0xc9 PASS", any(w == "final put-back 0xc9" and v == "PASS" for v, w, _ in mrows(r, l)),
               "")
        case("a death in the final, no 0xc9", ["match: final put-back 0xc9"], match={"death": True, "no_c9": True})
        case("no 0xd5 after the 0xbd, the game sends on 200 s", ["match: back to the hub (0xd5 sent)"],
             match={"no_hub": True, "tail": 200})
        _, r, l = case("a crash in phase II: not reached, no FAIL", [], match={"stop": 500, "crash": True})
        expect("  phase II end INFO `not reached: the game ended at ...`", any(
            w == "phase II end 0x76 23" and t.startswith("not reached: the game ended at") for v, w, t in mrows(r, l)),
            mrows(r, l)[6:9])
        case("no countdown line in the Host's log (360 / 360 / 300 / 600 s after the go)", [], match={"no_cd": True})
        _, r, l = case("crash after the Host sent 0x47: one INFO row for the match", [], crash_at=0x47, match={})
        rows = mrows(r, l)
        expect("  one row `in-match steps` not reached", len(rows) == 1 and rows[0][1] == "in-match steps" and
               rows[0][2].startswith("not reached"), rows)

        # the game leaves its Gamesync session itself (the stub's server.log): H1's run 20261205_164921Z
        stay = "game stays in its session"
        _, r, l = case("a 9.5 s pause 60 s into phase I, then the game's own session leave", [stay],
                       match={"leave": 60})
        rows = rows_of(r, l)
        det = [t for _, w, t in rows if w == stay]
        expect("  its FAIL names the leave, the last message, the relay's count-out and the pause", bool(det) and all(
            x in det[0] for x in ("left its Gamesync session itself at 00:01:24.500", "11.5 s after its last message",
                                  "counted it out only at 00:01:38", "pause after the go: 9.5 s", "6.2 s")), det)
        expect("  the in-match rows say `not reached: the game left its session at ...`", any(
            w == "phase I end 0x76 23" and t.startswith("not reached: the game left its session at 00:01:24.500")
            for _, w, t in mrows(r, l)) and not any(v == "FAIL" for v, _, _ in mrows(r, l)), mrows(r, l)[:2])
        expect("  the relay's count-out is INFO `relay counted it out`, not `game ended`", any(
            w == "relay counted it out" for _, w, _ in rows) and not any(w == "game ended" for _, w, _ in rows),
            [w for v, w, _ in rows if v == "INFO"][-4:])
        _, r, l = case("a whole match with the stub's log: the leave after the hub 0xd5 is the normal one", [],
                       lazy56=True, match={"stub": True})
        det = [(v, t) for v, w, t in rows_of(r, l) if w == stay]
        expect("  `%s` PASS before its 0xbd" % stay, det == [("PASS", "no Gamesync leave of the game before its 0xbd")],
               det)
        _, r, l = case("the stub's log, the run ends in phase II: PASS to the run's end", [], match={"stub": True,
                                                                                                     "stop": 500})
        det = [(v, t) for v, w, t in rows_of(r, l) if w == stay]
        expect("  `%s` PASS before the run's end" % stay, det == [
            ("PASS", "no Gamesync leave of the game before the run's end")], det)
        two = ("127.0.0.1", "127.0.0.2")
        every = "both: every game stays in its session"
        _, r, l = case("two games, B leaves (uids from the front door's published match only)", ["B: " + stay, every],
                       games=two, match={"leave": 60, "leaver": 1, "stop": 500, "uid_map": "frontdoor"})
        det = {w: v for v, w, _ in check(r, {k: lines_of(p) for k, p in l.items()}) if w.endswith(stay)}
        expect("  A passes, B fails, `%s` fails" % every, det == {"A: " + stay: "PASS", "B: " + stay: "FAIL",
                                                                   every: "FAIL"}, det)

        # two games in one match: the `both: ...` rows (the two-player run of tools/bridge/two_port.py)
        def both_of(r, l):
            return {w[len("both: "):]: (v, t) for v, w, t in check(r, {k: lines_of(p) for k, p in l.items()})
                    if w.startswith("both: ")}

        ids = _encode51([2002, 2003])
        expect("decode51 reads the Host's encoding (2 records 2002, 2003) and H1's real one-record list (2001), "
               "a list cut in the log gives its count", decode51(ids) == [2002, 2003] and decode51(
                   "21f4c105e013e79a3eda2ff58773c2ff43f9c1ff934914f7c5ff03") == [2001] and decode51(
                   ids[:20], len(ids) // 2) == [None, None] and decode51(ids + "00") is None, decode51(ids))
        _, r, l = case("two games, a whole match with the stub's log: every `both:` row PASS", [], games=two,
                       lazy56=True, match={"stub": True})
        b = both_of(r, l)
        expect("  one match, a 2-record list naming both, both gos, both stay", list(b) == [
            "one match", "start list 0x51 names every player", "every game got its phase I go 0x47",
            "every game stays in its session"] and all(v == "PASS" for v, _ in b.values()) and
            "front door match 1 (players 2002, 2003" in b["one match"][1] and "m1-1 (2 consoles at the last join)" in
            b["one match"][1] and "A: 2 record(s) (2002, 2003); later lists 2 / 2 / 2" in
            b["start list 0x51 names every player"][1] and "the Host: start map 1, 2 records (2002, 2003)" in
            b["start list 0x51 names every player"][1] and "A: 01000000" in b["every game got its phase I go 0x47"][1],
            b)
        case("two games matched apart (two front door matches, two Host matches)", ["both: one match"], games=two,
             split=True)
        _, r, l = case("two games, the Host's start list names one player", ["both: start list 0x51 names every "
                       "player"], games=two, list_records=1)
        expect("  its FAIL says 1 record against 2 players", "A's list has 1 record(s), the match 2 players" in
               both_of(r, l)["start list 0x51 names every player"][1], both_of(r, l))
        _, r, l = case("two games, B never takes its go (the Host sent it)", ["B: 0x47 reached the game",
                       "both: every game got its phase I go 0x47"], games=two, host_skip=None, stop_after_b=0x51)
        expect("  its FAIL names B", both_of(r, l)["every game got its phase I go 0x47"][1].startswith("B got none"),
               both_of(r, l))
        case("two games without the stub's log: `every game stays` INFO, no FAIL", [], games=two, match={"stop": 500})

        me = [sys.executable, "-I", os.path.abspath(__file__)]
        for name, args, code in (("cli: the stand-in dir + game.log", ["--standin", dpass, "--game", lpass["A"]], 0),
                                 ("cli: the run folder + the game's run folder", ["--standin", rpass, "--game",
                                  os.path.dirname(lpass["A"])], 0),
                                 ("cli: a failing run", ["--standin", r51, "--game", l51["A"]], 1),
                                 ("cli: no stand-in run", ["--standin", os.path.join(tmp, "none"), "--game", lpass["A"]], 2),
                                 ("cli: no game log", ["--standin", dpass, "--game", os.path.join(tmp, "none")], 2)):
            p = subprocess.run(me + args, capture_output=True, text=True, timeout=120)
            rows = [ln for ln in p.stdout.splitlines() if ln.startswith(("PASS ", "FAIL "))]
            fl = [r for r in rows if r.startswith("FAIL ")]
            agree = (p.returncode == 0 and rows and not fl) or (p.returncode == 1 and fl) or (p.returncode == 2 and not rows)
            ok = p.returncode == code and all(" -- " in r for r in rows) and bool(agree)
            bad += not ok
            print("%s %s: exit %d, %d PASS / %d FAIL line(s)%s" % ("ok  " if ok else "FAIL", name, p.returncode,
                                                                   len(rows) - len(fl), len(fl), "" if ok else
                                                                   " (expected exit %d) %s" % (code, p.stdout[-300:])))
    print("host_run_check selftest: %s" % ("all ok" if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--standin", help="the stand-in's --dir (newest run) or one of its run folders")
    ap.add_argument("--game", action="append", default=[], help="a game's log or run folder (twice for two games)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.standin or not a.game:
        ap.error("--standin and --game, or --selftest")
    run = find_run(a.standin)
    if not run:
        print("host_run_check: no stand-in run with a relay.log at %s: not checked" % a.standin)
        return 2
    standin_dir = a.standin if os.path.isdir(os.path.join(a.standin, "runs")) else None   # (else: the run's ../..)
    games = {}
    for i, path in enumerate(a.game):
        log = find_log(path)
        lines = lines_of(log) if log else None
        if lines is None:
            print("host_run_check: no game log at %s (%s): not checked" % (path, " / ".join(LOGS)))
            return 2
        games["%d %s" % (i, log)] = lines
    print("host_run_check: stand-in run %s; %d game log(s)" % (run, len(games)))
    return report(check(run, games, standin_dir))


if __name__ == "__main__":
    sys.exit(main())
