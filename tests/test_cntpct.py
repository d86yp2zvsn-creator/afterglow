"""Desk test for Wave 20's a64_cntpct_host fast path (host/hos_thread.c): the extracted function, with a stub
QueryPerformanceCounter/Frequency, gives the same ticks as the ns-then-divide path it replaces.

    python -m unittest tests.test_cntpct

Compiled with the host's C compiler (no game data, no build). Each frequency runs in its own process: the function
caches its rate and base, as it does in the game. A 10 MHz counter (100 ns a tick, Windows') takes the multiply path;
a counter whose tick is not a whole number of ns (3,579,545 Hz) takes hos_now_ns's exact path. Both are checked at
31.25 MHz and at 19.2 MHz (HOS_TICK_31M=0), over spans up to 400 days.
"""
import os
import shutil
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(REPO, "host", "hos_thread.c")


def _compiler():
    for name in (os.environ.get("CC"), "clang", "gcc", "cc"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def _function(text):
    a = text.find("\nstatic uint64_t cntpct_qpc(void) {")
    b = text.find("\n}\n", a + 1) if a >= 0 else -1
    if a < 0 or b < 0:
        raise AssertionError("host/hos_thread.c: cntpct_qpc's definition not found")
    return text[a + 1:b + 3]


STUB = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define HOS_TICK_HZ 31250000ULL
typedef union { long long QuadPart; } LARGE_INTEGER;
static long long fake_q, fake_freq = 10000000;
static int fake_31m = 1;
static int QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = fake_freq; return 1; }
static int QueryPerformanceCounter(LARGE_INTEGER *c) { c->QuadPart = fake_q; return 1; }
static int tick_31m(void) { return fake_31m; }
static int64_t hos_cntpct_base_q;
static uint64_t hos_cntpct_ns_tick;
int64_t hos_now_ns(void);
""" + _function(open(SRC, encoding="utf-8").read()) + r"""
static uint64_t a64_cntpct_host(void) { return cntpct_qpc(); }
int64_t hos_now_ns(void) {   /* (hos_thread.c's: the whole-tick path, else two divisions) */
    if (1000000000LL % fake_freq == 0) return (int64_t)fake_q * (1000000000LL / fake_freq);
    return (int64_t)(fake_q / fake_freq) * 1000000000LL + (int64_t)(fake_q % fake_freq) * 1000000000LL / fake_freq;
}
static uint64_t ns_at(long long x) {   /* (hos_now_ns at an absolute count) */
    long long save = fake_q;
    fake_q = x;
    const uint64_t ns = (uint64_t)hos_now_ns();
    fake_q = save;
    return ns;
}
static uint64_t want(long long q0, long long q) {   /* (the function as it was: ns then the same division) */
    const uint64_t n0 = ns_at(q0), n1 = ns_at(q);
    const uint64_t d = n1 > n0 ? n1 - n0 : 0;
    return fake_31m ? d / (1000000000ULL / HOS_TICK_HZ) : d * 192ULL / 10000ULL;
}
int main(int argc, char **argv) {
    static const long long steps[] = {0, 1, 7, 100, 10000, 10000000, 123456789, 36000000000LL, 86400000000LL * 400};
    if (argc != 3) return 2;
    fake_freq = atoll(argv[1]), fake_31m = atoi(argv[2]);
    long long q = 0x123456789LL;
    fake_q = q;
    int fails = 0;
    const uint64_t first = a64_cntpct_host();   /* (sets the rate and the base) */
    if (first != 0) printf("first read %llu\n", (unsigned long long)first), fails++;
    const long long q0 = q;
    for (int s = 0; s < (int)(sizeof steps / sizeof *steps); s++) {
        q += steps[s];
        fake_q = q;
        const uint64_t got = a64_cntpct_host(), w = want(q0, q);
        if (got != w) printf("+%lld got %llu want %llu\n", steps[s], (unsigned long long)got, (unsigned long long)w), fails++;
    }
    printf("%s\n", fails ? "FAIL" : "ok");
    return fails != 0;
}
"""


class TestCntpct(unittest.TestCase):
    def test_fast_path_is_exact(self):
        cc = _compiler()
        if not cc:
            self.skipTest("no C compiler on PATH (set CC)")
        d = tempfile.mkdtemp()
        try:
            src = os.path.join(d, "cntpct.c")
            with open(src, "w", encoding="utf-8", newline="\n") as f:
                f.write(STUB)
            exe = os.path.join(d, "cntpct.exe" if os.name == "nt" else "cntpct")
            r = subprocess.run([cc, "-std=c11", "-O2", src, "-o", exe], capture_output=True, text=True)
            if r.returncode != 0:
                self.fail("compile failed:\n%s" % (r.stderr[-4000:] or r.stdout[-4000:]))
            for freq in (10000000, 1000000, 3125000, 100000000, 3579545, 24000000):
                for m in (1, 0):
                    r = subprocess.run([exe, str(freq), str(m)], capture_output=True, text=True, timeout=60)
                    self.assertEqual(r.returncode, 0, "%d Hz %s:\n%s%s" % (freq, m, r.stdout, r.stderr))
                    self.assertEqual(r.stdout.strip(), "ok", "%d Hz %s" % (freq, m))
        finally:
            shutil.rmtree(d, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
