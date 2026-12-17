from pathlib import Path
"""Built-in offline loopback server (host/hos_local_server.c): env gating, CA/SAN TLS, HTTP/1.1 & HTTP/2 gRPC."""
import os
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

HARNESS_C = r"""
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#define sleep_ms(ms) Sleep(ms)
#else
#include <unistd.h>
#define sleep_ms(ms) usleep((ms) * 1000)
#endif
int hos_local_server_init(void);
int hos_local_online_active(void);
int hos_local_frontdoor_port(void);
const uint8_t *hos_local_server_ca(size_t *len);
int main(int argc, char **argv) {
    int ok = hos_local_server_init();
    size_t ca_len = 0;
    const uint8_t *ca = hos_local_server_ca(&ca_len);
    printf("INIT %d %d %d %zu\n", ok, hos_local_online_active(), hos_local_frontdoor_port(), ca_len);
    if (argc > 1 && ca && ca_len) {
        FILE *f = fopen(argv[1], "wb");
        if (f) { fwrite(ca, 1, ca_len, f); fclose(f); }
    }
    fflush(stdout);
    if (!ok) return 0;
    int c;
    while ((c = getchar()) != EOF && c != 'q') sleep_ms(10);
    return 0;
}
"""


def pb_str(fno, s):
    b = s.encode()
    return bytes([(fno << 3) | 2, len(b)]) + b


def grpc_frame(pb):
    return b"\x00" + struct.pack(">I", len(pb)) + pb


def hpack_lit(name, val, idx=True):
    nb, vb = name.encode(), val.encode()
    tag = bytes([0x40 if idx else 0x00, len(nb)]) + nb
    return tag + bytes([len(vb)]) + vb



def recv_http1(sock):
    buf = b""
    while b"\r\n\r\n" not in buf:
        c = sock.recv(4096)
        if not c:
            break
        buf += c
    head, _, rest = buf.partition(b"\r\n\r\n")
    cl = 0
    for line in head.decode().split("\r\n"):
        if line.lower().startswith("content-length:"):
            cl = int(line.split(":", 1)[1].strip())
    while len(rest) < cl:
        c = sock.recv(4096)
        if not c:
            break
        rest += c
    return (head + b"\r\n\r\n" + rest[:cl]).decode()

def h2_frame(ftype, flags, sid, pay):
    return struct.pack(">I", len(pay))[1:] + bytes([ftype, flags]) + struct.pack(">I", sid & 0x7FFFFFFF) + pay


def read_h2_frame(sock):
    hdr = b""
    while len(hdr) < 9:
        chunk = sock.recv(9 - len(hdr))
        if not chunk:
            raise EOFError("h2 eof")
        hdr += chunk
    flen = int.from_bytes(hdr[:3], "big")
    pay = b""
    while len(pay) < flen:
        chunk = sock.recv(flen - len(pay))
        if not chunk:
            raise EOFError("h2 pay eof")
        pay += chunk
    return hdr[3], hdr[4], struct.unpack(">I", hdr[5:9])[0] & 0x7FFFFFFF, pay


class TestLocalServer(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        clang = shutil.which("clang")
        if not clang:
            raise unittest.SkipTest("no clang")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = os.path.join(cls.tmp.name, "ls_test" + (".exe" if os.name == "nt" else ""))
        harness = os.path.join(cls.tmp.name, "harness.c")
        with open(harness, "w", newline="\n") as f:
            f.write(HARNESS_C)
        ossl = subprocess.run(["pkg-config", "--cflags", "--libs", "openssl"], capture_output=True, text=True)
        flags = ossl.stdout.split() if ossl.returncode == 0 else ["-lssl", "-lcrypto"]
        libs = ([] if os.name == "nt" else ["-lpthread"]) + (["-lws2_32"] if os.name == "nt" else [])
        subprocess.run(
            [clang, "-O2", "-Wall", "-Wextra", "-Werror",
             "-DHOS_LOCAL_SERVER_STANDALONE", os.path.join(REPO, "host", "hos_local_server.c"),
             harness, "-o", cls.exe] + flags + libs,
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "tmp"):
            cls.tmp.cleanup()

    @staticmethod
    def clean_env():
        e = os.environ.copy()
        for k in ("HOS_LOCAL_SERVER", "HOS_FORCE_ONLINE", "HOS_NPLN_CA", "HOS_FRONTDOOR_PORT", "EDEN_NX2_PLUGIN"):
            e.pop(k, None)
        return e

    def test_bypass_knobs(self):
        for k, v in [("HOS_LOCAL_SERVER", "0"), ("HOS_FORCE_ONLINE", "0"), ("HOS_FORCE_ONLINE", "1"),
                     ("HOS_NPLN_CA", "/tmp/ca.der"), ("HOS_FRONTDOOR_PORT", "18443"), ("EDEN_NX2_PLUGIN", "x")]:
            env = self.clean_env()
            env[k] = v
            r = subprocess.run([self.exe], env=env, capture_output=True, text=True, timeout=10, check=True)
            self.assertEqual(r.stdout.strip(), "INIT 0 0 0 0", f"{k}={v} -> {r.stdout!r}")

    def test_tls_http1_and_http2_grpc(self):
        ca_der = os.path.join(self.tmp.name, "ca.der")
        proc = subprocess.Popen([self.exe, ca_der], env=self.clean_env(),
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        try:
            line = proc.stdout.readline().strip()
            parts = line.split()
            self.assertEqual(len(parts), 5, line)
            ok, active, port, ca_len = map(int, parts[1:])
            self.assertEqual((ok, active), (1, 1))
            self.assertGreater(port, 0)
            self.assertGreater(ca_len, 200)

            ctx1 = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            ca_bytes = Path(ca_der).read_bytes()
            ctx1.load_verify_locations(cadata=ca_bytes)
            ctx1.set_alpn_protocols(["http/1.1"])
            with socket.create_connection(("127.0.0.1", port), timeout=5) as raw:
                with ctx1.wrap_socket(raw, server_hostname="phx-redirect-nt.fromsoftware-game.net") as tls:
                    req1 = b"POST /redirect HTTP/1.1\r\nHost: phx-redirect-nt.fromsoftware-game.net\r\nContent-Length: 2\r\n\r\n{}"
                    body2 = b'{"type":"RequestCreateSessionParams"}'
                    req2 = (f"POST /frontend/ HTTP/1.1\r\nHost: phx-redirect-nt.fromsoftware-game.net\r\n"
                            f"Transfer-Encoding: chunked\r\n\r\n{len(body2):x}\r\n").encode() + body2 + b"\r\n0\r\n\r\n"
                    tls.sendall(req1)
                    resp1 = recv_http1(tls)
                    self.assertIn("200 OK", resp1)
                    self.assertIn('"redirect":"nochange"', resp1)
                    tls.sendall(req2)
                    resp2 = recv_http1(tls)
                    self.assertIn("Set-Cookie: session-id=local1001", resp2)
                    self.assertIn('"ResponseCreateSessionParams"', resp2)

            ctx2 = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            ctx2.load_verify_locations(cadata=ca_bytes)
            ctx2.set_alpn_protocols(["h2"])
            with socket.create_connection(("127.0.0.1", port), timeout=5) as raw:
                with ctx2.wrap_socket(raw, server_hostname="t-2812e67e-lp1.lp1.t.npln.srv.nintendo.net") as tls:
                    self.assertEqual(tls.selected_alpn_protocol(), "h2")
                    tls.sendall(b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + h2_frame(4, 0, 0, b""))
                    # Stream 1: IssuePrearrangedUserToken (literal HPACK indexed into dynamic table)
                    hb1 = b"\x83" + hpack_lit(":path", "/nn.npln.auth.v1.Auth/IssuePrearrangedUserToken")
                    tls.sendall(h2_frame(1, 0x04, 1, hb1) + h2_frame(0, 0x01, 1, grpc_frame(pb_str(1, "tenants/t-custom-lp1"))))
                    # Stream 3: RefreshToken (send refresh_token in field 1)
                    hb3 = hpack_lit(":method", "POST", False) + hpack_lit(":path", "/nn.npln.auth.v1.Auth/RefreshToken", False)
                    tls.sendall(h2_frame(1, 0x04, 3, hb3) + h2_frame(0, 0x01, 3, grpc_frame(pb_str(1, "refresh-local-1001"))))
                    # Stream 5: SubscribeFriendUsers (open stream headers without END_STREAM)
                    hb5 = hpack_lit(":method", "POST", False) + hpack_lit(":path", "/nn.npln.friends.v1.Friends/SubscribeFriendUsers", False)
                    tls.sendall(h2_frame(1, 0x05, 5, hb5))
                    # Stream 7: Huffman-encoded :path "/" (RFC 7541 Appendix B: '/' = 011000 + '11' pad = 0x63)
                    hb7 = hpack_lit(":method", "POST", False) + b"\x00\x05:path\x81\x63"
                    tls.sendall(h2_frame(1, 0x05, 7, hb7))

                    got_1, got_3, got_5, got_7 = b"", b"", None, None
                    for _ in range(32):
                        ft, fl, sid, pay = read_h2_frame(tls)
                        if sid == 1 and ft == 0:
                            got_1 += pay
                        elif sid == 3 and ft == 0:
                            got_3 += pay
                        elif sid == 5 and ft == 1:
                            got_5 = fl
                        elif sid == 7 and ft == 1:
                            got_7 = fl
                        if got_1 and got_3 and got_5 is not None and got_7 is not None:
                            break
                    self.assertIn(b"tenants/t-custom-lp1/users/local-1001", got_1)
                    self.assertIn(b"tenants/t-2812e67e-lp1/users/local-1001", got_3)
                    self.assertNotIn(b"refresh-local-1001/users/", got_3)
                    self.assertEqual(got_5 & 0x01, 0)
                    self.assertIsNotNone(got_7)

                    # Oversized >1 MB stream DATA accumulation must close the connection cleanly.
                    hb9 = hpack_lit(":method", "POST", False) + hpack_lit(":path", "/nn.npln.auth.v1.Auth/RefreshToken", False)
                    tls.sendall(h2_frame(1, 0x04, 9, hb9))
                    chunk = b"\x00" * (600 * 1024)
                    tls.sendall(h2_frame(0, 0x00, 9, chunk) + h2_frame(0, 0x01, 9, chunk))
                    closed = False
                    for _ in range(16):
                        try:
                            if not tls.recv(4096):
                                closed = True
                                break
                        except (EOFError, ssl.SSLEOFError, ConnectionResetError, BrokenPipeError):
                            closed = True
                            break
                    self.assertTrue(closed, "server must close oversized HTTP/2 stream (>1 MB)")
        finally:
            try:
                proc.communicate("q\n", timeout=3)
            except Exception:
                proc.kill()
                proc.wait()


if __name__ == "__main__":
    unittest.main()
