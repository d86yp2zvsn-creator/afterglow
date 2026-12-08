"""ag_bridge against a local stand-in front door (scripts/online_standin.py), loopback only, no game.

    python tools/bridge/bridge_selftest.py --bridge <WORK_DIR>/bridge/ag_bridge.exe --standin <standin dir> [--port 28543]

Two bridges on --port and --port + 1, both forwarding to the stand-in's front door:
  1. plain pipe: the client sends the console preface itself first (as dusk_plugin's CONNECT prologue does), then TLS;
  2. --preface: the bridge adds the preface (EDEN_NX2_DUSK_CONSOLE = a made-up test ticket), the client sends only TLS.
Each does TLS (only the stand-in CA trusted) for the front door's own SNI (POST, expects HTTP 200) and an NPLN SNI
(proxied to the stub, expects ALPN h2). The front door log must show one preface line per connection.
"""
import argparse
import json
import os
import secrets
import socket
import ssl
import subprocess
import sys
import time

NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
FS_SNI, NPLN_SNI = "cnt-nt.fromsoftware-game.net", "api.lp1.t.npln.srv.nintendo.net"


def probe(port, ca, sni, prologue=b"", alpn=None, post=False):
    ctx = ssl.create_default_context(cadata=open(ca, "rb").read())
    if alpn:
        ctx.set_alpn_protocols(alpn)
    raw = socket.create_connection(("127.0.0.1", port), timeout=10)
    try:
        if prologue:
            raw.sendall(prologue)
        with ctx.wrap_socket(raw, server_hostname=sni) as tls:
            out = "TLS %s verified, ALPN %s" % (tls.version(), tls.selected_alpn_protocol())
            if post:
                body = json.dumps({"type": "RequestCreateSessionParams", "value": {}}).encode()
                tls.sendall(b"POST / HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n"
                            % (sni.encode(), len(body)) + body)
                reply = b""
                while b"\r\n" not in reply:
                    chunk = tls.recv(4096)
                    if not chunk:
                        break
                    reply += chunk
                out += ", " + reply.split(b"\r\n", 1)[0].decode("latin1")
            return out
    finally:
        raw.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bridge", required=True)
    ap.add_argument("--standin", required=True, help="the stand-in's --dir (reads standin.json)")
    ap.add_argument("--port", type=int, default=28543)
    a = ap.parse_args()
    st = json.load(open(os.path.join(a.standin, "standin.json")))
    ticket = secrets.token_hex(16)  # a test ticket made here; the stand-in has no registered consoles
    logs = os.path.join(a.standin, "bridge_selftest")
    os.makedirs(logs, exist_ok=True)
    env = dict(os.environ, EDEN_NX2_DUSK_CONSOLE=ticket)
    procs = []
    for i, extra in enumerate(([], ["--preface"])):
        procs.append(subprocess.Popen([a.bridge, "--listen", "127.0.0.1:%d" % (a.port + i), "--frontdoor",
                                       "127.0.0.1:%d" % st["port"], "--log", os.path.join(logs, "bridge%d.log" % i)]
                                      + extra, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                      creationflags=NO_WINDOW))
    time.sleep(1)
    fails = 0
    preface = b"DUSKC1 " + ticket.encode() + b"\n"
    try:
        for i, (name, pro) in enumerate((("pipe + client prologue", preface), ("bridge --preface", b""))):
            for sni, alpn, post in ((FS_SNI, None, True), (NPLN_SNI, ["h2"], False)):
                try:
                    r = probe(a.port + i, st["ca"], sni, pro, alpn, post)
                    good = ("200" in r) if post else ("ALPN h2" in r)
                except (OSError, ssl.SSLError) as e:
                    r, good = "FAILED %s" % e, False
                fails += not good
                print("%-24s %-34s %s %s" % (name, sni, "ok  " if good else "FAIL", r), flush=True)
    finally:
        for p in procs:
            p.kill()
    time.sleep(0.5)
    seen = [json.loads(l) for l in open(os.path.join(st["run"], "frontdoor.log"), encoding="utf-8") if "preface" in l]
    print("front door preface lines: %d (%s)" % (len(seen), ", ".join(sorted({s.get("event", "?") for s in seen}))))
    for i in range(2):
        for line in open(os.path.join(logs, "bridge%d.log" % i), encoding="utf-8"):
            print("bridge%d: %s" % (i, line.rstrip()))
    return 1 if fails or len(seen) < 4 else 0


if __name__ == "__main__":
    sys.exit(main())
