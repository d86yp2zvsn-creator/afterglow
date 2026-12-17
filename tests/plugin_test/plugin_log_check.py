"""The plugin side of a game run with dusk_plugin, read from the game's log (game.log of scripts/win/headless_run.py, or
afterglow_log.txt): one PASS / FAIL / INFO line per check, exit 1 on any FAIL. Starts nothing; stdlib only.

    python tests/plugin_test/plugin_log_check.py <game.log | run folder> [--ip 127.0.0.2] [--clamp | --no-clamp] [--match]
           [--hooks N] [--peer-log <the other game's log | run folder> | --peer-vaddr <its virtual address>]
    python tests/plugin_test/plugin_log_check.py --selftest

--ip     the game's loopback address (EDEN_NX2_BIND_IP; also HOS_LOOPBACK_IP when it is not 127.0.0.1), default 127.0.0.1
--clamp / --no-clamp  whether AG_PLUGIN_NET=1 was set (network mode PLUGIN, LOOPBACK CLAMP); by default the clamp is
         expected exactly when --ip is not 127.0.0.1, as in H3's two-port kit (A default forcing, B the clamp)
--match  the game was matched: the Send hook (0x81cd79d0) and the Recv hook (0x81cd8480) must have fired; without it
         their counts are INFO
--hooks  the number of hooks dusk_plugin must register (its switches decide: 5 with no movement switches, 8 with
         EDEN_NX2_DUSK_REPLICA_DELAY_MS alone, 10 with the v4600 channel's DELAY_MS=auto + REPLICA_REALTIME=3);
         without it any count passes as long as the port armed them all
--peer-log / --peer-vaddr  two games in one match: the peer rows below (the other game's log names its address)

Output (H3's tools/bridge/two_port.py check reads it; keep it): one line per check, `PASS <what> -- <detail>`,
`FAIL <what> -- <detail>` or `INFO <what> -- <detail>` (INFO and the summary line are not verdicts). Exit 0 = every
check passed, 1 = at least one FAIL line, 2 = could not check (no log, unreadable, bad arguments). No pass, ticket or
secret values are printed. Runs under `python -I` (stdlib only, nothing imported from its folder).

Checks (strings from host/hos_plugin.c, hos_plugin_guard.c, nn_socket.c and dusk-plugin 7ef4ff2d4e):
- loaded: `Plugin: loaded dusk_plugin ...`, no `Plugin: refused`
- mode: `Plugin: network mode` = the clamp with --clamp, the default forcing without; REAL is always a FAIL
- address: `Instance bind address (EDEN_NX2_BIND_IP): <ip>`; for an ip other than 127.0.0.1 the port's
  `net: this game's loopback address <ip> (HOS_LOOPBACK_IP)` line; no mismatch / ignored HOS_LOOPBACK_IP line
- guard: `kept on loopback ...: N import(s) wrapped` with N > 0; every IPv4 `Plugin guard: bind ... -> <ip>:port`
- hooks: dusk_plugin's `Dusk plugin: N instruction hook(s) registered` without `refused by the emulator`, the port's
  `Plugin: M of T instruction hook site(s) of this build armed` with M = N, and no `instruction hook at ... refused`
  or `not armed` line (dusk_plugin registers only the candidates whose switch is on: 5 with no movement switches);
  with --hooks N also N registered
- switches (INFO): the port's `Plugin: AG_PLUGIN_SWITCHES: ...` line (a channel's nx2_switches.txt applied); a file
  it could not read is a FAIL
- send / recv: `Dusk host: game -> Host type=` (the Send hook; 0x32 = the join) and `Dusk host: game polls Host` /
  `Dusk host: Host -> game` (the Recv hook)
- relay: `Peer relay: on: guest sockets and proxies on <ip>` and the STUN answerers on <ip>
The relay's own pair counters are H3's two_port.py check; what this game's tunnel counted is below.

Two games in one match (--peer-log: the other game's log or run folder, port or emulator, whose `Peer relay: this
console is <vaddr>` line names it; --peer-vaddr: that address given directly). dusk_plugin's peer tunnel
(peer_tunnel.cpp) counts relay datagrams and local loops apart: `out` = sent through the relay, `in` = delivered to the
game, of which `local loops` went to this console's own address and never left it (a solo match's self topology: H1's
solo runs show out 0 and in = local loops). Rows:
- two consoles: this game's `Peer relay: this console is <vaddr>` and the other's, both there and different
- peer tunnel: the last `Peer relay: peer tunnel: out N (..), in M (..), local loops L, ...` line (every 60 s while
  datagrams flow, and at the tunnel's stop): N > 0 and M - L > 0 (datagrams that came through the relay)
- peer pair: the last `Dusk host: load watch ... peer pairs: ...` line (at the Host's 0x51, every 5 s, at the load's
  end) names the other's vaddr with in > 0 and out > 0; no load watch line: INFO (not reached)
- other player: the last load watch line's player table has another player with a character (`<id>@s<n> chr`); none,
  or NO-CHR, at the load's end (`load done`) is a FAIL; without a `load done` line: INFO
- local loops, the proxy opened for the other's vaddr: INFO"""
import argparse
import os
import re
import sys

LOGS = ("game.log", os.path.join("logs", "afterglow_log.txt"), "afterglow_log.txt")

R = {
    "loaded": re.compile(r"Plugin: loaded (\S+) .*\(ABI (\d+)\.(\d+), emulator ABI (\d+)\.(\d+)"),
    "refused_load": re.compile(r"Plugin: refused (.*)"),
    "mode": re.compile(r"Plugin: network mode (LOOPBACK \(default\)|PLUGIN, LOOPBACK CLAMP|REAL)"),
    "bind_ip": re.compile(r"Instance bind address \(EDEN_NX2_BIND_IP\): (\S+)"),
    "loop_ip": re.compile(r"net: this game's loopback address (\S+) \(HOS_LOOPBACK_IP\)"),
    "loop_bad": re.compile(r"net: (HOS_LOOPBACK_IP=\S+ is not a 127\.x host address.*|EDEN_NX2_BIND_IP=\S+ but this game's "
                           r"loopback address is .*)"),
    "kept": re.compile(r"the plugin's own sockets are kept on loopback [^:]*: (\d+) import\(s\) wrapped"),
    "not_kept": re.compile(r"the plugin's own sockets are NOT (?:kept on loopback|guarded)"),
    "guard_bind": re.compile(r"Plugin guard: bind (\S+) -> (\S+)$"),
    "guard_refused": re.compile(r"Plugin guard: (.+) refused"),
    "registered": re.compile(r"Dusk plugin: (\d+) instruction hook\(s\) registered in main at (0x[0-9a-f]+)"
                             r"(?:, (\d+) refused by the emulator)?"),
    "armed": re.compile(r"Plugin: (\d+) of (\d+) instruction hook site\(s\) of this build armed"),
    "site_refused": re.compile(r"Plugin: instruction hook at (0x[0-9a-f]+) (refused|not armed)"),
    "not_handled": re.compile(r"Plugin: hook at (0x[0-9a-f]+) not handled by the plugin"),
    "send": re.compile(r"Dusk host: game -> Host type=(0x[0-9a-f]+)"),
    "recv_poll": re.compile(r"Dusk host: game polls Host for type=(0x[0-9a-f]+)"),
    "recv_answer": re.compile(r"Dusk host: Host -> game type=(0x[0-9a-f]+)"),
    "fanout": re.compile(r"Dusk host: game -> all"),
    "relay_on": re.compile(r"Peer relay: on: guest sockets and proxies on ([0-9.]+)"),
    "relay_me": re.compile(r"Peer relay: this console is (\S+) \(peer datagrams"),
    "stun": re.compile(r"Peer relay: stun: answering STUN Binding on ([0-9.]+):(\d+)"),
    "switches": re.compile(r"Plugin: AG_PLUGIN_SWITCHES: (\d+) file\(s\) read \(([^)]*)\)(, NOT READ: [^;]*)?; (\d+) "
                           r"switch\(es\) set, (\d+) kept from the environment"),
    "switches_off": re.compile(r"Plugin: AG_PLUGIN_SWITCHES has no effect"),
    "tunnel": re.compile(r"Peer relay: peer tunnel: out (\d+) \((\d+) B\), in (\d+) \((\d+) B\), local loops (\d+)"),
    "proxy": re.compile(r"Peer relay: proxy ([0-9.]+):(\d+) for peer ([0-9.]+):(\d+)"),
    "loadwatch": re.compile(r"Dusk host: load watch(?:: (load done|start|no own 0x94)| t=)[^;]*?;? ?players(?: \(read "
                            r"\d+ ms ago\))?: (.*?); peer pairs: (.*?)(?:; last game hook .*)?$"),
}
VADDR = re.compile(r"Peer relay: this console is ([0-9.]+) \(peer datagrams")
PAIR = re.compile(r"^([0-9.]+):(\d+) in (\d+)/.*? out (\d+)/")
PLAYER = re.compile(r"(\*?)(\d+)@s(\S+) (own|chr|NO-CHR)")


def find_log(path):
    if os.path.isdir(path):
        for name in LOGS:
            p = os.path.join(path, name)
            if os.path.isfile(p):
                return p
        return None
    return path if os.path.isfile(path) else None


def scan(lines):
    """first match of each single-value pattern, all matches of the counted ones"""
    got = {k: [] for k in R}
    for line in lines:
        if "Plugin" not in line and "net: " not in line and "Dusk host" not in line:
            continue
        line = line.rstrip("\r\n")
        for k, rx in R.items():
            m = rx.search(line)
            if m:
                got[k].append(m.groups())
    return got


def vaddr_of(path):
    """the console's virtual address in a game's log (port or emulator): its last `Peer relay: this console is` line"""
    found = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if "this console is" in line:
                m = VADDR.search(line)
                if m:
                    found = m.group(1)
    return found


def peer_rows(g, peer_vaddr, peer_from, add):
    """the rows of two games in one match (module doc): this game's traffic to and from the other's virtual address"""
    me = g["relay_me"][-1][0] if g["relay_me"] else None
    add(bool(me and peer_vaddr and me != peer_vaddr), "two consoles", "this console %s, the other %s (%s)" % (
        me or "unknown (no `this console is` line)", peer_vaddr or "unknown", peer_from) +
        ("; the same address: both are one console to the relay" if me and me == peer_vaddr else ""))
    if g["tunnel"]:
        o, ob, i, ib, loops = (int(x) for x in g["tunnel"][-1])
        add(o > 0 and i - loops > 0, "peer tunnel", "out %d (%d B) through the relay, in %d (%d B) of which %d local "
            "loop(s): %d from the relay%s" % (o, ob, i, ib, loops, i - loops, "" if o > 0 and i - loops > 0 else
                                               "; nothing between the instances (only loops to its own address)"
                                               if loops and not o else ""))
    else:
        add(False, "peer tunnel", "no `Peer relay: peer tunnel:` line (dusk_plugin logs it every 60 s while datagrams "
            "flow, and at its stop): no datagram counted")
    if g["tunnel"] and int(g["tunnel"][-1][4]):
        add(True, "local loops", "%s datagram(s) to this console's own address (not through the relay)" %
            g["tunnel"][-1][4], info=True)
    proxies = sorted({"%s:%s" % (x[2], x[3]) for x in g["proxy"] if x[2] == peer_vaddr})
    if g["proxy"]:
        add(True, "proxy", "%d proxy line(s); for the other's address: %s" % (len(g["proxy"]), ", ".join(proxies) or
                                                                              "none"), info=True)
    lw = g["loadwatch"]
    if not lw:
        add(True, "peer pair", "not reached: no load watch line (dusk_plugin logs the pairs at the Host's 0x51)",
            info=True)
        add(True, "other player", "not reached: no load watch line", info=True)
        return
    kind, players, pairs = lw[-1]
    found = []
    for part in pairs.split(" | ")[0].split("; "):
        m = PAIR.match(part)
        if m and m.group(1) == peer_vaddr:
            found.append((m.group(1) + ":" + m.group(2), int(m.group(3)), int(m.group(4))))
    ok = any(i > 0 and o > 0 for _, i, o in found)
    add(ok, "peer pair", "the last load watch line (%s): %s" % (kind or "t=", "; ".join(
        "%s in %d out %d" % x for x in found) if found else "no pair for %s (pairs: %s)" % (peer_vaddr, pairs[:160])))
    ents = PLAYER.findall(players)
    others = ["%s@s%s %s" % (pid, slot, c) for star, pid, slot, c in ents if not star]
    good = [x for x in others if not x.endswith("NO-CHR")]
    add(bool(good), "other player", "load watch (%s): %s" % (kind or "t=", ", ".join(others) or "only its own player (%s)"
                                                              % players[:120]), info=kind != "load done" and not good)


def check(lines, ip="127.0.0.1", clamp=False, match=False, hooks=None, peer=None):
    """[(verdict, name, text)]; peer = (the other game's vaddr or None, where it came from) for the two-game rows"""
    g = scan(lines)
    out = []

    def add(ok, name, text, info=False):
        out.append(("INFO" if info else "PASS" if ok else "FAIL", name, text))

    if g["refused_load"]:
        add(False, "loaded", "the port refused the plugin: %s" % g["refused_load"][0][0])
    elif g["loaded"]:
        n, a1, a2, e1, e2 = g["loaded"][0]
        add(n == "dusk_plugin", "loaded", "%s, ABI %s.%s on emulator ABI %s.%s" % (n, a1, a2, e1, e2))
    else:
        add(False, "loaded", "no `Plugin: loaded` line (EDEN_NX2_PLUGIN unset, or the log is not the game's)")

    want = "PLUGIN, LOOPBACK CLAMP" if clamp else "LOOPBACK (default)"
    mode = g["mode"][0][0] if g["mode"] else None
    add(mode == want, "mode", "network mode %s (expected %s%s)" % (mode, want, "" if mode != "REAL" else
                                                                     "; REAL is the owner's knob only"))

    bind = g["bind_ip"][0][0] if g["bind_ip"] else None
    add(bind == ip, "address", "EDEN_NX2_BIND_IP %s (expected %s)" % (bind, ip))
    loop = [x[0] for x in g["loop_ip"]]
    if ip != "127.0.0.1":
        add(loop[:1] == [ip], "loopback", "HOS_LOOPBACK_IP line %s (expected %s)" % (loop[:1] or "missing", ip))
    else:
        add(not loop, "loopback", "no HOS_LOOPBACK_IP line (127.0.0.1)" if not loop else
            "HOS_LOOPBACK_IP %s set on a 127.0.0.1 game" % loop[0])
    for bad in g["loop_bad"]:
        add(False, "loopback", bad[0])

    if g["not_kept"]:
        add(False, "guard", "the plugin's own sockets are NOT kept on loopback")
    elif g["kept"]:
        n = int(g["kept"][0][0])
        add(n > 0, "guard", "%d import(s) of the plugin wrapped" % n)
    else:
        add(False, "guard", "no guard line")
    v4 = [(src, dst) for src, dst in g["guard_bind"] if not dst.startswith("[")]
    off = [(src, dst) for src, dst in v4 if dst.rsplit(":", 1)[0] != ip]
    if v4:
        add(not off, "guard binds", "%d IPv4 bind(s) of the plugin, %s" % (
            len(v4), "all on %s" % ip if not off else "off %s: %s" % (ip, ", ".join("%s -> %s" % p for p in off[:4]))))
    if g["guard_refused"]:
        add(True, "guard refusals", "%d (first: %s)" % (len(g["guard_refused"]), g["guard_refused"][0][0]), info=True)

    reg = g["registered"][0] if g["registered"] else None
    armed = g["armed"][0] if g["armed"] else None
    bad = ["%s %s" % x for x in g["site_refused"]]
    if not reg:
        add(False, "hooks", "no `Dusk plugin: N instruction hook(s) registered` line (thin client off, or not Duskbloods' main)")
    else:
        n, base, refused = int(reg[0]), reg[1], int(reg[2] or 0)
        a, total = (int(armed[0]), int(armed[1])) if armed else (None, None)
        ok = refused == 0 and a == n and not bad and (hooks is None or n == hooks)
        add(ok, "hooks", "dusk_plugin registered %d at %s%s; the port armed %s of %s site(s)%s%s" % (
            n, base, ", %d refused" % refused if refused else "", a, total,
            "" if not bad else "; " + ", ".join(bad[:6]), "" if hooks is None else " (expected %d)" % hooks))
    if g["not_handled"]:
        add(True, "hooks", "not handled by the plugin (its instruction ran) at %s" % ", ".join(sorted(
            {x[0] for x in g["not_handled"]})), info=True)

    if g["switches"]:
        files, names, unread, nset, nenv = g["switches"][0]
        if unread:
            add(False, "switches", "AG_PLUGIN_SWITCHES:%s" % unread[1:])
        else:
            add(True, "switches", "AG_PLUGIN_SWITCHES: %s file(s) (%s), %s set, %s kept from the environment" % (
                files, names, nset, nenv), info=True)
    elif g["switches_off"]:
        add(False, "switches", "AG_PLUGIN_SWITCHES set without a plugin")

    sends = [x[0] for x in g["send"]]
    joins = sends.count("0x32")
    text = "%d game -> Host send(s) (%d join 0x32)%s" % (len(sends), joins, "" if not sends else ", types " + " ".join(
        sorted(set(sends), key=lambda t: int(t, 16))[:12]))
    add(joins > 0, "send hook 0x81cd79d0", text, info=not match)
    polls, answers = [x[0] for x in g["recv_poll"]], [x[0] for x in g["recv_answer"]]
    add(bool(polls or answers), "recv hook 0x81cd8480", "%d poll line(s), %d Host -> game answer(s)" % (
        len(polls), len(answers)), info=not match)
    if g["fanout"]:
        add(True, "fan-out", "%d game -> all line(s) (broadcast / member sends)" % len(g["fanout"]), info=True)

    on = g["relay_on"][0][0] if g["relay_on"] else None
    add(on == ip, "relay", "peer relay on, proxies on %s (expected %s)%s" % (
        on, ip, "; this console %s" % g["relay_me"][0][0] if g["relay_me"] else ""))
    stun = sorted({"%s:%s" % x for x in g["stun"]})
    add(bool(stun) and all(s.rsplit(":", 1)[0] == ip for s in stun), "stun", "answerers %s" % (", ".join(stun) or "none"))
    if peer is not None:
        peer_rows(g, peer[0], peer[1], add)
    return out


def report(results, label):
    for v, name, text in results:
        print("%s %s -- %s" % (v, name, text))
    fails = sum(v == "FAIL" for v, _, _ in results)
    print("plugin_log_check %s: %d PASS, %d FAIL, %d INFO" % (label, sum(v == "PASS" for v, _, _ in results), fails,
                                                              sum(v == "INFO" for v, _, _ in results)))
    return fails


# ---- selftest: our own log strings (run C's first lines, build id left out) ----------------------------------------
_HEAD = """[hos host] net: 443 -> 127.0.0.1:28443 (HOS_FRONTDOOR_PORT)
[hos host] Plugin: network mode {mode}
[hos host] Plugin: the plugin's own sockets are kept on loopback before its init: 5 import(s) wrapped (dusk_plugin-x.dll 5)
[hos host] Plugin <Warning> Instance bind address (EDEN_NX2_BIND_IP): {ip}
[hos host] Plugin: loaded dusk_plugin (Duskbloods Network Test thin client) x from C:\\p\\dusk_plugin-x.dll (ABI 1.0, emulator ABI 1.0; hooks: module, instruction, socket)
[hos host] Plugin guard: bind 0.0.0.0:0 -> {ip}:0
[hos host] Plugin <Info> Peer relay: on: guest sockets and proxies on {ip}, virtual network 198.18.0.0/15
"""
_RUN_C = _HEAD + """[hos host] Plugin: instruction hook at 0x81cd8014 refused: this build has no call site there (lift with a hook file that has a PLUGIN line for it, lifter/addr_hooks.py)
[hos host] Plugin: instruction hook at 0x81cd7340 refused: this build has no call site there (lift ...)
[hos host] Plugin: instruction hook at 0x8113ee80 refused: this build has no call site there (lift ...)
[hos host] Plugin <Info> Dusk plugin: 2 instruction hook(s) registered in main at 0x80000000, 3 refused by the emulator
[hos host] Plugin: 2 of 14 instruction hook site(s) of this build armed
[hos host] Plugin <Info> Peer relay: stun: answering STUN Binding on {ip}:3478 with this console's virtual address
[hos host] Plugin <Info> Peer relay: stun: answering STUN Binding on {ip}:3479 with this console's virtual address
[hos host] Plugin <Info> Peer relay: this console is 198.18.100.51 (peer datagrams through dusk-relay)
"""
_FIXED = _HEAD + """[hos host] Plugin <Info> Dusk plugin: 5 instruction hook(s) registered in main at 0x80000000
[hos host] Plugin: 5 of 14 instruction hook site(s) of this build armed
[hos host] Plugin <Info> Peer relay: stun: answering STUN Binding on {ip}:3478 with this console's virtual address
[hos host] Plugin <Info> Peer relay: stun: answering STUN Binding on {ip}:3479 with this console's virtual address
"""
_MATCH = """[hos T1] Plugin <Info> Dusk host: game -> Host type=0x32 size=8 data=0102 lr=0x81cd1234
[hos T1] Plugin <Info> Dusk host: game polls Host for type=0x73 (first time) lr=0x81cd5678
[hos T1] Plugin <Info> Dusk host: Host -> game type=0x73 size=4 (max 64) data=00 lr=0x81cd5678 id=1
"""
_LOOP_B = "[hos host] net: this game's loopback address 127.0.0.2 (HOS_LOOPBACK_IP): binds and unbound sources go there\n"
_V4600 = ("[hos host] Plugin: AG_PLUGIN_SWITCHES: 1 file(s) read (nx2_switches.txt); 15 switch(es) set, 0 kept from the "
          "environment, 0 line(s) ignored\n" + _HEAD + """[hos host] Plugin <Info> Dusk plugin: 10 instruction hook(s) registered in main at 0x80000000
[hos host] Plugin: 10 of 14 instruction hook site(s) of this build armed
[hos host] Plugin <Info> Peer relay: stun: answering STUN Binding on {ip}:3478 with this console's virtual address
""")
# (two games: the plugin's own line forms, peer_tunnel.cpp StatsLineLocked / the proxy line, dusk_client.cpp's load watch
# with PeerTunnel::PairsLine; the solo form is H1's run 20261205_164921Z: out 0, in = local loops, its own pair only)
_ME = "[hos host] Plugin <Info> Peer relay: this console is {me} (peer datagrams through dusk-relay)\n"
_PROXY = "[hos FD4JobWorker:5] Plugin <Info> Peer relay: proxy {ip}:62083 for peer {peer}:15500\n"
_TUN = ("[hos host] Plugin <Info> Peer relay: peer tunnel: out {o} ({o}00 B), in {i} ({i}00 B), local loops {l}, proxies 1 "
        "open / 1 made / 0 closed; dropped: not ready 0, relay 0, delivery 0, foreign 0; stun answered 2, ignored 0, not "
        "ready 0; self dropped 0\n")
_LW = ("[hos MainThread] Plugin <Info> Dusk host: load watch: start at Host 0x51; players: local=2001; *2001@s0 own{p2}; "
       "characters: own yes, table count 14 (other 1; without player data 0); peer pairs: self {me}; {peer}:15500 in "
       "{pi}/41 KB last 40 ms out {po}/38 KB last 12 ms proxy 31 s | dropped: not ready 0, relay 0, delivery 0, self 0\n")
_LWT = ("[hos LoadWatch] Plugin <Info> Dusk host: load watch t=5.0 s: players (read 12 ms ago): local=2001; *2001@s0 own"
        "{p2}; characters: own yes, table count 14 (other 1; without player data 0); peer pairs: self {me}; {peer}:15500 "
        "in {pi}/41 KB last 40 ms out {po}/38 KB last 12 ms proxy 36 s | dropped: not ready 0, relay 0, delivery 0, self "
        "0; last game hook 3 ms ago\n")
_LWD = ("[hos MainThread] Plugin <Info> Dusk host: load watch: load done after 7.5 s (own 0x94 sent); players: local=2001; "
        "*2001@s0 own{p2}; characters: own yes, table count 14 (other 1; without player data 0); peer pairs: self {me}; "
        "{peer}:15500 in {pi}/41 KB last 40 ms out {po}/38 KB last 12 ms proxy 38 s | dropped: not ready 0, relay 0, "
        "delivery 0, self 0\n")


def two_logs(o=812, i=790, loops=0, p2=", 2002@s1 chr", pi=812, po=790, lw=(_LW, _LWT, _LWD), me="198.18.10.1",
             peer="198.18.20.2", tunnel=True, ip="127.0.0.1", mode=None):
    """a game's log in a two-game match (A: 127.0.0.1, default forcing, matched), with the peer side's lines"""
    mode = mode or ("LOOPBACK (default): the plugin sees the guest's address, then 127.0.0.1 and 443 -> 28443 apply to "
                    "its result")
    text = _FIXED.format(mode=mode, ip=ip) + _ME.format(me=me) + _MATCH + _PROXY.format(ip=ip, peer=peer)
    text += _TUN.format(o=o, i=i, l=loops) if tunnel else ""
    for form in lw:
        text += form.format(me=me, peer=peer, pi=pi, po=po, p2=p2)
    return text


def selftest():
    def verdicts(text, **kw):
        return {(n, v) for v, n, _ in check(text.splitlines(True), **kw)}

    def fails(text, **kw):
        return sorted({n for v, n, _ in check(text.splitlines(True), **kw) if v == "FAIL"})

    def_ = "LOOPBACK (default): the plugin sees the guest's address, then 127.0.0.1 and 443 -> 28443 apply to its result"
    clamp = "PLUGIN, LOOPBACK CLAMP (AG_PLUGIN_NET=1): the plugin's addresses; 127.x kept, any other address -> 127.0.0.1"
    cases = [
        ("run C: 3 refused hooks", fails(_RUN_C.format(mode=def_, ip="127.0.0.1")), ["hooks"]),
        ("fixed build, A, before a match", fails(_FIXED.format(mode=def_, ip="127.0.0.1")), []),
        ("fixed build, A, --match without sends", fails(_FIXED.format(mode=def_, ip="127.0.0.1"), match=True),
         ["recv hook 0x81cd8480", "send hook 0x81cd79d0"]),
        ("fixed build, A, matched", fails(_FIXED.format(mode=def_, ip="127.0.0.1") + _MATCH, match=True), []),
        ("fixed build, B 127.0.0.2 clamp, matched",
         fails(_LOOP_B + _FIXED.format(mode=clamp, ip="127.0.0.2") + _MATCH, ip="127.0.0.2", clamp=True, match=True), []),
        ("B without HOS_LOOPBACK_IP", fails(_FIXED.format(mode=clamp, ip="127.0.0.2"), ip="127.0.0.2", clamp=True),
         ["loopback"]),
        ("B without AG_PLUGIN_NET", fails(_LOOP_B + _FIXED.format(mode=def_, ip="127.0.0.2"), ip="127.0.0.2", clamp=True),
         ["mode"]),
        ("A checked as B", fails(_FIXED.format(mode=def_, ip="127.0.0.1"), ip="127.0.0.2"),
         ["address", "guard binds", "loopback", "relay", "stun"]),
        ("REAL mode", fails(_FIXED.format(mode="REAL (AG_PLUGIN_NET=1, AG_PLUGIN_REAL_NET=1): x", ip="127.0.0.1")),
         ["mode"]),
        ("no plugin", fails("[hos host] net: 443 -> 127.0.0.1:28443\n"),
         ["address", "guard", "hooks", "loaded", "mode", "relay", "stun"]),
        ("armed short of registered", fails(_FIXED.replace("5 of 14", "4 of 14").format(mode=def_, ip="127.0.0.1")),
         ["hooks"]),
        ("v4600 switches, --hooks 10", fails(_V4600.format(mode=def_, ip="127.0.0.1"), hooks=10), []),
        ("no switches, --hooks 10", fails(_FIXED.format(mode=def_, ip="127.0.0.1"), hooks=10), ["hooks"]),
        ("switch file not read", fails(_V4600.replace("(nx2_switches.txt)", "(none), NOT READ: nx2_switches.txt")
                                       .format(mode=def_, ip="127.0.0.1"), hooks=10), ["switches"]),
        ("two games: A with traffic both ways", fails(two_logs(), match=True, peer=("198.18.20.2", "B")), []),
        ("two games: solo loops only (H1's form)",
         fails(two_logs(o=0, i=57, loops=57, p2="", pi=0, po=0, peer="198.18.10.1"), match=True,
               peer=("198.18.20.2", "B")), ["other player", "peer pair", "peer tunnel"]),
        ("two games: the other is the same console", fails(two_logs(), match=True, peer=("198.18.10.1", "A")),
         ["peer pair", "two consoles"]),
        ("two games: other's address unknown", fails(two_logs(), match=True, peer=(None, "no line")),
         ["peer pair", "two consoles"]),
        ("two games: sent, nothing came back", fails(two_logs(i=0, pi=0), match=True, peer=("198.18.20.2", "B")),
         ["peer pair", "peer tunnel"]),
        ("two games: no tunnel line", fails(two_logs(tunnel=False), match=True, peer=("198.18.20.2", "B")),
         ["peer tunnel"]),
        ("two games: before the load (no load watch)", fails(two_logs(lw=()), match=True, peer=("198.18.20.2", "B")), []),
        ("two games: load started, other not in the table yet",
         fails(two_logs(p2="", lw=(_LW, _LWT)), match=True, peer=("198.18.20.2", "B")), []),
        ("two games: load done, other NO-CHR", fails(two_logs(p2=", 2002@s1 NO-CHR"), match=True,
                                                     peer=("198.18.20.2", "B")), ["other player"]),
        ("two games: the B side (127.0.0.2, clamp)",
         fails(_LOOP_B + two_logs(me="198.18.20.2", peer="198.18.10.1", ip="127.0.0.2", mode=clamp), ip="127.0.0.2",
               clamp=True, match=True, peer=("198.18.10.1", "A")), []),
    ]
    bad = 0
    for name, got, want in cases:
        ok = got == want
        bad += not ok
        print("%s %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else ": FAIL lines %s, expected %s" % (got, want)))
    info = verdicts(_FIXED.format(mode=def_, ip="127.0.0.1"))
    ok = ("send hook 0x81cd79d0", "INFO") in info and ("recv hook 0x81cd8480", "INFO") in info
    bad += not ok
    print("%s without --match the hook counts are INFO" % ("ok  " if ok else "FAIL"))
    info = verdicts(two_logs(lw=()), match=True, peer=("198.18.20.2", "B"))
    ok = ("peer pair", "INFO") in info and ("other player", "INFO") in info and ("peer tunnel", "PASS") in info
    bad += not ok
    print("%s two games before the load: the pair and player rows are INFO, the tunnel row a verdict" % (
        "ok  " if ok else "FAIL"))
    bad += cli_selftest(_FIXED.format(mode=def_, ip="127.0.0.1"), _LOOP_B + _FIXED.format(mode=clamp, ip="127.0.0.2"),
                        _RUN_C.format(mode=def_, ip="127.0.0.1"))
    print("plugin_log_check selftest: %s" % ("all ok" if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


def cli_selftest(log_a, log_b, log_run_c):
    """H3's call: `python -I plugin_log_check.py <run>\\game.log --ip <ip>`, cwd = the repo root; its reading of the
    output: PASS / FAIL lines (" -- " before the detail), exit 0 / 1 agreeing with them, 2 = not checked"""
    import subprocess
    import tempfile
    me = os.path.abspath(__file__)
    root = os.path.dirname(os.path.dirname(os.path.dirname(me)))
    bad = 0
    with tempfile.TemporaryDirectory() as d:
        def run(text, *args):
            log = os.path.join(d, "game.log")
            if text is not None:
                with open(log, "w", encoding="utf-8", newline="\n") as f:
                    f.write(text)
            elif os.path.exists(log):
                os.remove(log)
            p = subprocess.run([sys.executable, "-I", me, log] + list(args), cwd=root, capture_output=True, text=True,
                               timeout=300)
            rows = [ln for ln in p.stdout.splitlines() if ln.startswith(("PASS ", "FAIL "))]
            return p.returncode, rows

        for name, text, args, code in (("A on 127.0.0.1", log_a, ["--ip", "127.0.0.1"], 0),
                                       ("B on 127.0.0.2 (clamp inferred from --ip)", log_b, ["--ip", "127.0.0.2"], 0),
                                       ("run C", log_run_c, ["--ip", "127.0.0.1"], 1),
                                       ("A's log checked as B", log_a, ["--ip", "127.0.0.2"], 1),
                                       ("no log", None, ["--ip", "127.0.0.1"], 2),
                                       ("--ip not 127.x", log_a, ["--ip", "10.0.0.1"], 2)):
            got, rows = run(text, *args)
            fails = [r for r in rows if r.startswith("FAIL ")]
            shape = all(" -- " in r for r in rows)
            agree = (got == 0 and rows and not fails) or (got == 1 and fails) or (got == 2 and not rows)
            ok = got == code and shape and bool(agree)
            bad += not ok
            print("%s cli: %s: exit %d, %d PASS / %d FAIL line(s)%s" % ("ok  " if ok else "FAIL", name, got,
                                                                         len(rows) - len(fails), len(fails),
                                                                         "" if ok else " (expected exit %d)" % code))
        # two games: B's run folder beside A's log; the peer rows must appear and decide the exit
        bdir = os.path.join(d, "B")
        os.makedirs(bdir)
        with open(os.path.join(bdir, "game.log"), "w", encoding="utf-8", newline="\n") as f:
            f.write(_ME.format(me="198.18.20.2"))
        for name, text, args, code, want in (
                ("two games, --peer-log B's folder", two_logs(), ["--match", "--peer-log", bdir], 0, ["two consoles",
                                                                                                    "peer tunnel",
                                                                                                    "peer pair"]),
                ("two games, solo loops", two_logs(o=0, i=57, loops=57, p2="", pi=0, po=0, peer="198.18.10.1"),
                 ["--match", "--peer-log", bdir], 1, ["peer tunnel"]),
                ("two games, no peer log", two_logs(), ["--match", "--peer-log", os.path.join(d, "none")], 1,
                 ["two consoles"]),
                ("two games, --peer-vaddr", two_logs(), ["--match", "--peer-vaddr", "198.18.20.2"], 0, ["peer pair"])):
            got, rows = run(text, "--ip", "127.0.0.1", *args)
            fails = [r for r in rows if r.startswith("FAIL ")]
            named = all(any(r.split(" -- ")[0].split(None, 1)[1].strip() == w for r in rows) for w in want)
            ok = got == code and named and (got == 0) == (not fails)
            bad += not ok
            print("%s cli: %s: exit %d, %d PASS / %d FAIL line(s)%s" % ("ok  " if ok else "FAIL", name, got,
                                                                         len(rows) - len(fails), len(fails),
                                                                         "" if ok else " (expected exit %d, rows %s)" %
                                                                         (code, want)))
    return bad


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("log", nargs="?", help="the game's log, or its run folder")
    ap.add_argument("--ip", default="127.0.0.1")
    ap.add_argument("--clamp", action="store_true", default=None, help="AG_PLUGIN_NET=1 was set (default: --ip not 127.0.0.1)")
    ap.add_argument("--no-clamp", dest="clamp", action="store_false", help="AG_PLUGIN_NET was not set")
    ap.add_argument("--match", action="store_true", help="the game was matched: Send / Recv must have fired")
    ap.add_argument("--hooks", type=int, help="dusk_plugin must register this many hooks (10 with the v4600 switches)")
    ap.add_argument("--peer-log", help="two games in one match: the OTHER game's log or run folder (its `this console "
                    "is` line gives the address this game's peer rows look for)")
    ap.add_argument("--peer-vaddr", help="two games in one match: the other game's virtual address, when its log is not "
                    "at hand")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.log:
        ap.error("a game log or run folder, or --selftest")
    if not re.fullmatch(r"127\.\d{1,3}\.\d{1,3}\.\d{1,3}", a.ip):
        print("plugin_log_check: --ip %s is not a 127.x address: not checked" % a.ip)
        return 2
    path = find_log(a.log)
    if not path:
        print("plugin_log_check: no game log at %s (%s): not checked" % (a.log, " / ".join(LOGS)))
        return 2
    clamp = a.ip != "127.0.0.1" if a.clamp is None else a.clamp
    peer = None
    if a.peer_vaddr:
        peer = (a.peer_vaddr, "--peer-vaddr")
    elif a.peer_log:
        other = find_log(a.peer_log)
        try:
            vaddr = vaddr_of(other) if other else None
            peer = (vaddr, "from %s" % other if vaddr else "no `this console is` line in %s" % other if other else
                    "no log at %s" % a.peer_log)
        except OSError as e:
            peer = (None, "%s unreadable (%s)" % (other, e.strerror or e))
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            results = check(f, ip=a.ip, clamp=clamp, match=a.match, hooks=a.hooks, peer=peer)
    except OSError as e:
        print("plugin_log_check: %s unreadable (%s): not checked" % (path, e.strerror or e))
        return 2
    return 1 if report(results, os.path.basename(os.path.dirname(os.path.abspath(path))) or path) else 0


if __name__ == "__main__":
    sys.exit(main())
