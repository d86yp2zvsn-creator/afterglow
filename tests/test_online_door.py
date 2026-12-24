"""The front door without a plugin (host/nn_online.c): off by default, the loopback gate, the preface, the identity.
And the server check (host/nn_online_check.c), against a TLS server here."""
import hashlib
import hmac
import os
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

STUB_H = r"""
#define HOS_H
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#define hos_log(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
static inline int hos_ini_text(const char *key, char *out, size_t size) {
    char k[64]; snprintf(k, sizeof k, "INI_%s", key);
    const char *v = getenv(k);
    if (!v) return 0;
    snprintf(out, size, "%s", v);
    return 1;
}
int hos_frontdoor_port(void);
"""

HARNESS_C = r"""
#include <stdio.h>
#include "nn_online.h"
int hos_frontdoor_port(void) { return 18443; }
int main(int argc, char **argv) {
    if (argc == 5) {
        char msg[256] = "";
        const int ok = hos_online_check(argv[1], argv[2], argv[3], argv[4], msg, sizeof msg);
        printf("%d|%s\n", ok, msg);
        return 0;
    }
    uint8_t ip[4] = {9, 9, 9, 9}; uint16_t port = 443;
    char pre[64] = "", code[16] = "-", secret[40] = "-", nsa[20] = "-";
    hos_online_door(ip, &port);
    size_t n = hos_online_preface(pre, sizeof pre);
    hos_online_identity(code, secret, nsa);
    const char *ca = hos_online_ca_path();
    printf("%d|%d.%d.%d.%d:%d|%s|%s|%s %s %s\n", hos_online_real(), ip[0], ip[1], ip[2], ip[3], port, ca ? ca : "-",
           n && pre[n - 1] == '\n' ? (pre[n - 1] = 0, pre) : "-", code, secret, nsa);
    return 0;
}
"""

HOSTS = ("phx-redirect-nt.fromsoftware-game.net", "api.lp1.t.npln.srv.nintendo.net")
TICKET = "0123456789abcdef" * 2


class Door:
    """A front door on 127.0.0.1: checks the preface, then answers one request with `reply` (None: never answers)."""

    def __init__(self, cert, key, reply, ticket=None, h2=True):
        self.reply, self.ticket = reply, ticket
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(cert, key)
        self.ctx.set_alpn_protocols(["h2", "http/1.1"] if h2 else ["http/1.1"])
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.addr = "127.0.0.1:%d" % self.sock.getsockname()[1]
        self.open = []
        threading.Thread(target=self.run, daemon=True).start()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.sock.close()
        for c in self.open:
            c.close()

    def run(self):
        while True:
            try:
                c = self.sock.accept()[0]
            except OSError:
                return
            c.settimeout(10)
            try:
                self.serve(c)
            except OSError:
                pass

    def serve(self, c):
        if self.reply is None:
            self.open.append(c)
            return
        with c:
            if self.ticket:
                line = b""
                while not line.endswith(b"\n") and len(line) < 40:
                    line += c.recv(1)
                if line != b"DUSKC1 %s\n" % self.ticket.encode():
                    return
            with self.ctx.wrap_socket(c, server_side=True) as t:
                got = b""
                while b"standin\"}" not in got:
                    part = t.recv(4096)
                    if not part:
                        return
                    got += part
                t.sendall(self.reply)


def http(status, body=b""):
    return b"HTTP/1.1 %d X\r\nContent-Length: %d\r\n\r\n%s" % (status, len(body), body)


SIGN_IN = http(200, b'{"response": {"redirect": "nochange"}}')


class TestOnlineDoor(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        clang = shutil.which("clang")
        if not clang:
            raise unittest.SkipTest("no clang")
        cls.tmp = tempfile.TemporaryDirectory()
        d = cls.tmp.name
        # nn_online.c beside stub headers: its own directory is searched first for "hos.h"
        for name, text in (("hos.h", STUB_H), ("hos_paths.h", ""), ("hos_plugin.h", ""), ("harness.c", HARNESS_C)):
            with open(os.path.join(d, name), "w", newline="\n") as f:
                f.write(text)
        for name in ("nn_online.c", "nn_online.h", "nn_online_check.c"):
            shutil.copy(os.path.join(REPO, "host", name), d)
        cls.exe = os.path.join(d, "online_test")
        ossl = subprocess.run(["pkg-config", "--cflags", "--libs", "openssl"], capture_output=True, text=True)
        flags = ossl.stdout.split() if ossl.returncode == 0 else ["-lssl", "-lcrypto"]
        subprocess.run([clang, "-O2", "-Wall", "-Wextra", "-Werror", os.path.join(d, "nn_online.c"),
                        os.path.join(d, "nn_online_check.c"), os.path.join(d, "harness.c"), "-o", cls.exe] + flags + ["-lpthread"], check=True)

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "tmp"):
            cls.tmp.cleanup()

    def ask(self, env=None, **ini):
        e = {k: v for k, v in os.environ.items() if k not in ("EDEN_NX2_PLUGIN", "AG_PLUGIN_REAL_NET")}
        e.update({"INI_" + k: v for k, v in ini.items()}, **(env or {}))
        out = subprocess.run([self.exe], env=e, capture_output=True, text=True, timeout=10, check=True).stdout
        return out.strip().split("|")

    def file(self, name, data):
        p = os.path.join(self.tmp.name, name)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def test_off(self):
        off = ["0", "9.9.9.9:443", "-", "-", "- - -"]
        rows = dict(online_frontdoor="127.0.0.1:5000", online_ca="/ca", online_console=self.file("t0", b"a" * 32),
                    online_pass=self.file("p0", b"pass"))
        self.assertEqual(self.ask(**rows), off)
        self.assertEqual(self.ask(online="off", **rows), off)
        self.assertEqual(self.ask(online="real", env={"EDEN_NX2_PLUGIN": "x"}, **rows), off)

    def test_door(self):
        for door, env, want in (("127.0.0.2:5000", {}, "127.0.0.2:5000"), ("", {}, "127.0.0.1:18443"),
                                ("192.0.2.1:443", {}, "127.0.0.1:18443"),
                                ("192.0.2.1:443", {"AG_PLUGIN_REAL_NET": "1"}, "192.0.2.1:443"),
                                ("127.0.0.1:0", {}, "127.0.0.1:18443"), ("127.0.0.1:99999", {}, "127.0.0.1:18443"),
                                ("256.0.0.1:1", {}, "127.0.0.1:18443"), ("host:1", {}, "127.0.0.1:18443")):
            self.assertEqual(self.ask(online="real", online_frontdoor=door, env=env)[1], want, door)

    def test_preface(self):
        t = b"0123456789abcdef" * 2
        for data, ok in ((t, 1), (b" " + t + b"\r\n", 1), (t[:-1], 0), (t + b"0", 0), (t.upper(), 0), (b"", 0),
                         (b"g" * 32, 0), (b"a" * 500, 0)):
            got = self.ask(online="real", online_console=self.file("ticket", data))[3]
            self.assertEqual(got, "DUSKC1 " + t.decode() if ok else "-", data)

    def test_identity(self):
        def mac(label):
            return hmac.new(b"test pass", label, hashlib.sha256).digest()
        want = "%012d %s 01%s" % (10**11 + int.from_bytes(mac(b"afterglow-npln-code-v1")[:8], "big") % (9 * 10**11),
                                  mac(b"afterglow-npln-secret-v1")[:16].hex(), mac(b"afterglow-nsa-id-v1")[:7].hex())
        for data in (b"test pass", b"\xef\xbb\xbf test pass\t\r\nsecond line\n"):
            self.assertEqual(self.ask(online="real", online_pass=self.file("pass", data))[4], want)
        self.assertEqual(self.ask(online="real", online_pass=self.file("pass", b"\r\n"))[4], "- - -")

    def certs(self, name):
        """A CA in DER, as the settings take it, and a certificate it signed for the game's hosts."""
        if not shutil.which("openssl"):
            self.skipTest("no openssl")
        p = {k: os.path.join(self.tmp.name, name + k) for k in (".ca", ".cakey", ".der", ".pem", ".key")}
        ext = ["-addext", "subjectAltName=" + ",".join("DNS:" + h for h in HOSTS), "-addext", "basicConstraints=critical,CA:FALSE"]
        new = ["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "2"]
        for cmd in (new + ["-subj", "/CN=test CA", "-keyout", p[".cakey"], "-out", p[".ca"]],
                    new + ["-subj", "/CN=test door", "-keyout", p[".key"], "-out", p[".pem"],
                           "-CA", p[".ca"], "-CAkey", p[".cakey"]] + ext,
                    ["openssl", "x509", "-in", p[".ca"], "-outform", "DER", "-out", p[".der"]]):
            subprocess.run(cmd, check=True, capture_output=True)
        return p[".der"], p[".pem"], p[".key"]

    def check(self, door, ca="", ticket="", pass_="", env=None):
        drop = ("EDEN_NX2_PLUGIN", "AG_PLUGIN_REAL_NET", "HOS_NPLN_CA", "HOS_FRONTDOOR_PORT")
        e = {k: v for k, v in os.environ.items() if k not in drop}
        e.update(env or {})
        out = subprocess.run([self.exe, door, ca, ticket, pass_], env=e, cwd=self.tmp.name, capture_output=True,
                             text=True, timeout=40, check=True).stdout
        ok, msg = out.strip().split("|")
        return ok == "1", msg

    def test_check_server(self):
        ca, pem, key = self.certs("a")
        other = self.certs("b")[0]
        good = self.file("good_ticket", TICKET.encode())
        bad = self.file("bad_ticket", b"f" * 32)
        for what, door, kw, want in (
                ("ok", dict(reply=SIGN_IN), {}, (True, "no ticket sent")),
                ("ticket", dict(reply=SIGN_IN, ticket=TICKET), dict(ticket=good), (True, "did not refuse the ticket")),
                ("refused ticket", dict(reply=SIGN_IN, ticket=TICKET), dict(ticket=bad), (False, "ticket was refused")),
                ("other CA", dict(reply=SIGN_IN), dict(ca=other), (False, "does not match the CA file")),
                ("web server", dict(reply=http(200, b"<html>")), {}, (False, "not as a server for this game (HTTP 200)")),
                ("404", dict(reply=http(404)), {}, (False, "(HTTP 404)")),
                ("maintenance", dict(reply=http(503)), {}, (False, "down for maintenance")),
                ("no answer", dict(reply=b"hello"), {}, (False, "did not answer the game's sign-in")),
                ("no h2", dict(reply=SIGN_IN, h2=False), {}, (False, "matchmaking does not answer")),
                ("silent", dict(reply=None), {}, (False, "it does not answer"))):
            with self.subTest(what), Door(pem, key, **door) as d:
                ok, msg = self.check(d.addr, **{"ca": ca, **kw})
                self.assertEqual(ok, want[0], msg)
                self.assertIn(want[1], msg)

    def test_check_settings(self):
        with socket.create_server(("127.0.0.1", 0)) as s:
            closed = "127.0.0.1:%d" % s.getsockname()[1]
        ca = self.certs("c")[0]
        for what, door, kw, want in (
                ("closed port", closed, dict(ca=ca), "Nothing accepts connections"),
                ("no CA", closed, {}, "No CA file is set"),
                ("CA gone", closed, dict(ca="/nowhere/ca.der"), "cannot be opened"),
                ("CA is not DER", closed, dict(ca=self.file("x.der", b"text")), "DER form"),
                ("address", "host:1", dict(ca=ca), "IPv4 address and a port"),
                ("not this PC", "192.0.2.1:443", dict(ca=ca), "AG_PLUGIN_REAL_NET=1"),
                ("ticket", closed, dict(ca=ca, ticket=self.file("no_ticket", b"x")), "no ticket in it"),
                ("pass", closed, dict(ca=ca, pass_="/nowhere/pass"), "pass file"),
                ("package", closed, dict(ca=ca, env={"EDEN_NX2_PLUGIN": "x"}), "online package")):
            with self.subTest(what):
                ok, msg = self.check(door, **kw)
                self.assertFalse(ok)
                self.assertIn(want, msg)


if __name__ == "__main__":
    unittest.main()
