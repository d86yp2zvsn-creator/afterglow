"""The pipeline cache's persistence without the game (gpu/vk/vk_pcache.cpp, notes/afterglow/PIPELINE_CACHE.md): builds
tests/win/pipeline_cache_test.cpp and runs it as starts of the game would, on a Vulkan device without a window.
- A fresh start saves after a quiet moment.
- A kill loses only what came after the last save.
- The close saves the rest.
- A cache that did not change is not written again.
- Damaged, cut-short, other-driver and too-big files are dropped.
- The format before the envelope is still taken.
- RX_VK_PIPECACHE_SAVE=0 saves as before.
- The writer, killed at random moments, leaves the old file or the new one, never a torn one.

  tests\\win\\pipeline_cache_check.cmd [--work <folder>] [--no-gpu]   (default WORK_DIR; its pipeline_cache_test folder)
"""
import argparse
import os
import random
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402

NAME = "afterglow_vk_pipelines.bin"
MAGIC = b"AGVKPC01"
fails = []


def build(out):
    vk = os.path.join(REPO, "gpu", "vk")
    spirv, headers, vma = (os.environ[k] for k in ("SPIRV_HEADERS_DIR", "VULKAN_HEADERS_DIR", "VMA_DIR"))
    inc = [os.path.join(vk, "compat"), os.path.join(REPO, "gpu", "compat"), os.path.join(vk, "eden"),
           os.path.join(REPO, "gpu", "third_party", "suyu"), os.path.join(vk, "sirit", "include"), os.path.join(vk, "sirit", "src"),
           os.path.join(spirv, "include"), os.path.join(spirv, "include", "spirv", "unified1"), os.path.join(headers, "include"),
           os.path.join(vma, "include"), vk]
    exe = os.path.join(out, "pipeline_cache_test.exe")
    cmd = (["clang++", "--target=x86_64-pc-windows-msvc", "-fms-extensions", "-fms-runtime-lib=static", "-std=c++20", "-O1",
            "-D_CRT_SECURE_NO_WARNINGS", "-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG",
            "-Wno-everything", "-fuse-ld=lld"] + ["-I" + i for i in inc] +
           [os.path.join(HERE, "pipeline_cache_test.cpp"), "-o", exe])
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode:
        raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
    return exe


def phash(b):
    """pipeline_cache_file.h's pcache_hash"""
    m, p, h, n = (1 << 64) - 1, 0x100000001b3, 0xcbf29ce484222325, len(b)
    whole = n - n % 8
    for (w,) in struct.iter_unpack("<Q", b[:whole]):
        h = ((h ^ w) * p) & m
    for c in b[whole:]:
        h = ((h ^ c) * p) & m
    return ((h ^ n) * p) & m


def envelope(payload):
    return MAGIC + struct.pack("<IIQQ", 1, 32, len(payload), phash(payload)) + payload


def expect(what, ok, out=""):
    print("  %-4s %s" % ("ok" if ok else "FAIL", what))
    if not ok:
        fails.append(what)
        if out:
            print("       " + out.strip().replace("\n", "\n       "))


class T:
    def __init__(self, exe):
        self.exe = exe
        self.dir = os.path.dirname(exe)
        self.file = os.path.join(self.dir, NAME)

    def run(self, steps, timeout=120, **knobs):
        e = {k: v for k, v in os.environ.items() if not k.startswith("RX_VK_PIPECACHE_")}
        e.update({"RX_VK_PIPECACHE_" + k: str(v) for k, v in knobs.items()})
        r = subprocess.run([self.exe] + steps.split(), capture_output=True, env=e, timeout=timeout)
        return r.returncode, r.stdout.decode("utf-8", "replace") + r.stderr.decode("utf-8", "replace")

    def read(self):
        with open(self.file, "rb") as f:
            return f.read()

    def write(self, data):
        with open(self.file, "wb") as f:
            f.write(data)

    def remove(self):
        for n in os.listdir(self.dir):
            if n.startswith(NAME):
                os.remove(os.path.join(self.dir, n))

    def whole(self):
        """the file has an envelope whose hash is right: its payload, else None"""
        if not os.path.exists(self.file):
            return None
        d = self.read()
        if d[:8] != MAGIC or len(d) < 32:
            return None
        _, _, size, h = struct.unpack("<IIQQ", d[8:32])
        p = d[32:]
        return p if size == len(p) and phash(p) == h else None


def hits(out):
    """the last build line: (made, hits, reported)"""
    line = [ln for ln in out.splitlines() if ln.startswith("build:")][-1]
    w = line.split()
    return int(w[1]), int(w[5]), int(w[7])


def hit_ok(out, want_hits, made):
    m, h, rep = hits(out)
    if rep == 0:   # (the driver reports no creation feedback: only that all were made)
        return m == made
    return m == made and h == want_hits


def gpu_tests(t):
    q = dict(QUIET_MS=300, MIN_GAP_MS=0)
    still = dict(QUIET_MS=600000, MAX_WAIT_MS=600000)   # (no save but the close's and a forced one)

    t.remove()
    rc, out = t.run("gpu init build 0 40 wait-save 10", **q)
    expect("fresh start: no file, then saved after a quiet moment (quiet: 40 new)",
           rc == 0 and "(0 KB, none" in out and "pipeline cache saved (quiet: 40 new" in out and "wait-save: saved" in out, out)
    first = t.whole()
    expect("the file is an envelope with a right hash and the driver's header", first is not None and len(first) >= 32
           and struct.unpack("<II", first[:8]) == (32, 1), out)
    print("       (%s)" % [ln[5:] for ln in out.splitlines() if ln.startswith("gpu:")][0][:120])

    rc, out = t.run("gpu init build 0 60 die", **still)
    expect("killed before a save: the file is the one before", rc != 0 and t.whole() == first and "saved" not in out, out)
    rc, out = t.run("gpu init build 0 60", **still)
    expect("next start: taken; 40 of 60 hit (the 20 after the last save are built again)",
           rc == 0 and "KB, taken)" in out and hit_ok(out, 40, 60), out)
    print("       (%s)" % [ln for ln in out.splitlines() if ln.startswith("build:")][-1])

    rc, out = t.run("gpu init build 40 60 wait-save 10 die", **q)
    expect("saved after a quiet moment, then killed", rc != 0 and "pipeline cache saved (quiet: 20 new" in out, out)
    rc, out = t.run("gpu init build 0 60", **still)
    expect("next start after the kill: 60 of 60 hit", rc == 0 and hit_ok(out, 60, 60), out)

    rc, out = t.run("gpu init build 60 80 exit", **still)
    expect("the close saves what came since (exit: 20 new)", rc == 0 and "pipeline cache saved (exit: 20 new" in out, out)
    rc, out = t.run("gpu init build 0 80", **still)
    expect("next start: 80 of 80 hit", rc == 0 and hit_ok(out, 80, 80), out)

    before = (t.read(), os.path.getmtime(t.file))
    rc, out = t.run("gpu init build 0 80 sleep 1500 exit", **q)
    expect("nothing new (all from the file): not written again", rc == 0 and "saved" not in out and
           (t.read(), os.path.getmtime(t.file)) == before, out)

    rc, out = t.run("gpu init build 80 90 nudge sleep 1000", **q)
    ms = [float(ln.split()[3]) for ln in out.splitlines() if ln.startswith("nudge:")]
    expect("the replay's every-300-presents call never waits (%s ms)" % (ms[0] if ms else "?"), rc == 0 and ms and ms[0] < 5, out)

    good = t.whole()
    d = bytearray(t.read())
    d[32 + len(good) // 2] ^= 0x10
    t.write(bytes(d))
    rc, out = t.run("gpu init build 0 10 exit", **still)
    expect("a damaged file: dropped, the cache starts empty, the close writes a good one",
           rc == 0 and "discarded: damaged" in out and hit_ok(out, 0, 10) and "saved (exit: 10 new" in out and t.whole(), out)

    rc, out = t.run("gpu init build 0 90 exit", **still)   # (back to a full cache for the next cases)
    good = t.whole()
    p = bytearray(good)
    p[8] ^= 0x01   # (the vendor id in the driver's header)
    t.write(envelope(bytes(p)))
    rc, out = t.run("gpu init", **still)
    expect("another GPU or driver's cache (right hash): dropped", rc == 0 and "made by another GPU or driver" in out, out)
    t.write(envelope(good)[: 32 + len(good) // 2])
    rc, out = t.run("gpu init", **still)
    expect("cut short: dropped", rc == 0 and "discarded: cut short" in out, out)
    t.write(b"not a cache at all, " * 10)
    rc, out = t.run("gpu init", **still)
    expect("another kind of file: dropped", rc == 0 and "not a pipeline cache of this build" in out, out)
    t.write(envelope(good + bytes(2 << 20)))
    rc, out = t.run("gpu init", MAX_MB=1, **still)
    expect("over RX_VK_PIPECACHE_MAX_MB: dropped unread", rc == 0 and "over the size limit" in out, out)

    t.write(good)   # (the bare driver data: the format before the envelope, as the precompile wrote it)
    rc, out = t.run("gpu init build 0 90", **still)
    expect("the format before the envelope: taken, 90 of 90 hit",
           rc == 0 and "taken (the format before the envelope)" in out and hit_ok(out, 90, 90), out)

    t.remove()
    rc, out = t.run("gpu init build 0 40 nudge sleep 2000 exit", SAVE=0)
    d = t.read() if os.path.exists(t.file) else b""
    expect("RX_VK_PIPECACHE_SAVE=0: saved as before (bare driver data after 32 new, no envelope, no line, nothing at the close)",
           rc == 0 and "saved as before" in out and "pipeline cache saved" not in out and d[:8] != MAGIC and len(d) >= 32
           and struct.unpack("<II", d[:8]) == (32, 1), out)
    rc, out = t.run("gpu init build 0 40", **still)
    expect("and the new loader takes that file", rc == 0 and "taken (the format before the envelope)" in out
           and hit_ok(out, 40, 40), out)


def stress_tests(t, mb=8, kills=20):
    """the writer killed during its second write (the first left content A): A or B after it, never a torn file.
    Killed within ~12 ms of the write's start, so each start writes at most a few times (the disk is not worn down)"""
    t.remove()
    torn_moments, seen = 0, {"A": 0, "B": 0}
    rnd = random.Random(7)
    for i in range(kills):
        p = subprocess.Popen([t.exe, "stress", str(mb)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        while True:
            line = p.stdout.readline().decode("utf-8", "replace")
            if not line or line.startswith("stress: begin 1"):
                break
        time.sleep(rnd.uniform(0.0, 0.012))
        p.kill()
        p.communicate()
        torn_moments += any(n.startswith(NAME + ".tmp") for n in os.listdir(t.dir))
        rc, v = t.run("verify-stress %d" % mb)
        if rc != 0 or "UNKNOWN" in v or "content" not in v:
            expect("kill %d: the file is the old one or the new one" % i, False, v)
            return
        seen[v.split()[-1]] += 1
        t.remove()
    expect("the writer killed %d times during a write: always whole (old content %d times, new %d; %d kills left a "
           "half-written temporary)" % (kills, seen["A"], seen["B"], torn_moments), True)
    p = subprocess.Popen([t.exe, "stress", str(mb)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    while not p.stdout.readline().decode("utf-8", "replace").startswith("stress: begin 1"):
        pass
    p.kill()
    p.communicate()
    with open(os.path.join(t.dir, NAME + ".tmp4242"), "wb") as f:   # (and one of an older start)
        f.write(b"x" * 1000)
    rc, out = t.run("clean")
    left = [n for n in os.listdir(t.dir) if n.startswith(NAME + ".tmp")]
    expect("the next start removes the temporaries a kill left", rc == 0 and not left, " ".join(left))
    t.remove()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", default=env.WORK_DIR, help="work folder (default WORK_DIR)")
    ap.add_argument("--no-gpu", action="store_true", help="the file checks and the writer only, no Vulkan device")
    a = ap.parse_args()
    out = os.path.join(a.work, "pipeline_cache_test")
    os.makedirs(out, exist_ok=True)
    t = T(build(out))
    rc, o = t.run("unit")
    print(o.rstrip())
    expect("pipeline_cache_file.h: envelope, checks, knobs, policy", rc == 0, "")
    if not a.no_gpu:
        rc, o = t.run("gpu")
        if rc == 2:
            print("  skip GPU cases: " + o.strip())
        else:
            gpu_tests(t)
    stress_tests(t)
    print("pipeline cache: %s" % ("all passed" if not fails else "%d FAILED" % len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
