"""HOS_SAVE_ATOMIC=1 and HOS_OPTIONS_ATOMIC=1 without the game: round trips (write, read back in a new start) and failures
mid-write (a crash, a refused rename, another program holding the file, a full disk), each checked for the old file
staying whole. Builds tests/win/save_atomic_test.c (host/nn_fs.c) and options_atomic_test.cpp (gpu/vk/vk_menu.cpp)
with the exes' UTF-8 manifest and runs them in folders named outside the ANSI code page.

  tests\\win\\atomic_roundtrip.cmd [--work <folder>]   (the work folder of a lift: its sa\\gen has a64_suyu.h)
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

N = 300000            # (a save larger than nn_fs.c's 64 KB publish chunk)
HALF = N // 2
NAME = "Jürgen Москва 東京"
fails = []


def build(out, gen):
    res = win_build.resources(out, None)
    cc = [win_build.tool("clang")] + win_build.target() + ["-O1", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld"]
    jobs = [cc + ["-I" + os.path.join(REPO, "host"), "-I" + os.path.join(REPO, "third_party", "a64-kit", "rt"), "-I" + gen,
                  os.path.join(HERE, "save_atomic_test.c"), res, "-o", os.path.join(out, "save_atomic_test.exe")]]
    vk = os.path.join(REPO, "gpu", "vk")
    spirv, headers, vma = (os.environ[k] for k in ("SPIRV_HEADERS_DIR", "VULKAN_HEADERS_DIR", "VMA_DIR"))
    inc = [os.path.join(vk, "compat"), os.path.join(REPO, "gpu", "compat"), os.path.join(vk, "eden"),
           os.path.join(REPO, "gpu", "third_party", "suyu"), os.path.join(vk, "sirit", "include"), os.path.join(vk, "sirit", "src"),
           os.path.join(spirv, "include"), os.path.join(spirv, "include", "spirv", "unified1"), os.path.join(headers, "include"),
           os.path.join(vma, "include"), vk, os.path.join(REPO, "third_party", "stb")]
    # (as scripts/build_vk.py compiles the DLL; the menu's drawing needs the renderer, which the test leaves unlinked)
    jobs.append([win_build.tool("clang++")] + win_build.target() + win_build.runtime_flags() +
                ["-std=c++20", "-O1", "-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG",
                 "-Wno-everything", "-fuse-ld=lld"] + win_build.unresolved_flags() + win_build.gc_sections() +
                ["-I" + i for i in inc] +
                [os.path.join(HERE, "options_atomic_test.cpp"), res, "-o", os.path.join(out, "options_atomic_test.exe"),
                 "-luser32", "-lgdi32"])
    for cmd in jobs:
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed: %s\n%s" % (" ".join(cmd[:3]), (r.stderr + r.stdout)[-4000:]))


def expect(scenario, ok, why, out=""):
    if "test: unexpected exit code" in out:
        ok = False
    print("  %-4s %s%s" % ("ok" if ok else "FAIL", scenario, "" if ok else ": " + why))
    if not ok:
        fails.append(scenario)
        if out:
            print("       " + out.strip().replace("\n", "\n       "))


# ---- HOS_SAVE_ATOMIC (host/nn_fs.c) ----
class Save:
    def __init__(self, out):
        self.exe = os.path.join(out, "save_atomic_test.exe")
        self.user = os.path.join(out, "user " + NAME)
        self.atomic = os.path.join(self.user, "atomic")

    def run(self, *steps, atomic=True):
        e = dict(os.environ, HOS_FS_TRACE="1")
        e.pop("HOS_SAVE_ATOMIC", None)
        if atomic:
            e["HOS_SAVE_ATOMIC"] = "1"
        args = [str(s) for step in steps for s in step.split()]
        r = subprocess.run([self.exe, self.user] + args, capture_output=True, env=e)
        return r.stdout.decode("utf-8", "replace") + r.stderr.decode("utf-8", "replace")

    def copies(self):
        return sorted(os.listdir(self.atomic)) if os.path.isdir(self.atomic) else []

    def fresh(self, seed=1):
        """a.bin holds seed `seed`, written whole through the copy"""
        shutil.rmtree(self.user, ignore_errors=True)
        return self.run("create a.bin 0", "open 0 a.bin 6", "size 0 %d" % N, "write 0 0 %d %d" % (N, seed), "close 0")


def same(out, how, seed, n=N):
    return "%s a.bin: same as seed %d (%d bytes)" % (how, seed, n) in out


def save_tests(s):
    print("HOS_SAVE_ATOMIC=1 (host/nn_fs.c), user folder %s:" % s.user)
    o = s.fresh(1)
    o2 = s.run("check a.bin %d 1" % N)
    expect("round trip: written, read back in the next start", "saved whole (%d bytes)" % N in o and same(o2, "check", 1) and
           "0 old copies removed" in o and not s.copies(), "not read back whole", o + o2)
    o = s.run("inject fail-read", "check a.bin %d 1" % N, "check a.bin %d 1" % N)
    expect("a failed read names its error and buffer (host/nn_fs.c read_at), once",
           o.count("fs: read failed: ") == 1 and "0 read of %d, ReadFile failed, error 998, errno 0" % N in o and
           "(inside the guest window)" in o and same(o, "check", 1), "no failure line", o)
    o = s.run("open 0 a.bin 6", "write 0 0 %d 2" % N, "close 0", "disk a.bin %d 2" % N)
    o2 = s.run("check a.bin %d 2" % N)
    expect("overwrite: the new save replaces the old whole", same(o, "disk", 2) and same(o2, "check", 2) and not s.copies(),
           "not the new save", o + o2)
    o = s.run("open 0 a.bin 6", "size 0 1000", "write 0 0 1000 4", "close 0")
    o2 = s.run("check a.bin 1000 4")
    expect("shrink: SetFileSize on the copy reaches the file", same(o2, "check", 4, 1000), "wrong size or bytes", o + o2)

    # (temp storage is scratch: its files are written in place, the save mount's through copies, in one start)
    s.fresh(1)
    o = s.run("create temp:/t.bin 0", "open 0 temp:/t.bin 6", "write 0 0 %d 7" % N, "copies", "disk temp:/t.bin %d 7" % N,
              "open 1 a.bin 6", "write 1 0 %d 3" % N, "copies", "disk a.bin %d 1" % N, "flush 0", "close 0", "close 1",
              "copies", "disk temp:/t.bin %d 7" % N, "disk a.bin %d 3" % N)
    lines = o.splitlines()
    expect("temp storage written in place (no copy, nothing published), the save through its copy, in one start",
           [l for l in lines if l.startswith("copies:")] == ["copies: 0", "copies: 1", "copies: 0"] and
           "disk temp:/t.bin: same as seed 7 (%d bytes)" % N in lines and same(o, "disk", 1) and same(o, "disk", 3) and
           o.count("saved whole") == 1 and "a.bin saved whole (%d bytes)" % N in o and
           "fs: temp storage is written in place, not through copies (scratch; temp:/t.bin)" in o, "wrong path taken", o)
    s.fresh(1)
    o = s.run("create temp:/t.bin 0", "open 0 temp:/t.bin 6", "write 0 0 %d 7" % N, "close 0", "open 0 temp:/t.bin 6",
              "write 0 0 %d 8" % HALF, "crash")
    o2 = s.run("disk temp:/t.bin %d 7" % N, "disk temp:/t.bin %d 8" % N)
    expect("temp storage, crash mid-write: half old, half new, as without the knob (scratch, nothing to keep)",
           "disk temp:/t.bin: differs from seed 7" in o2 and "disk temp:/t.bin: differs from seed 8" in o2 and not s.copies(),
           "not the plain path", o + o2)

    s.fresh(1)
    o = s.run("open 0 a.bin 6", "write 0 0 %d 2" % HALF, "crash")
    o2 = s.run("disk a.bin %d 1" % N, "check a.bin %d 1" % N)
    expect("crash mid-write: the old save stays whole, its copy is removed at the next start",
           same(o2, "disk", 1) and same(o2, "check", 1) and "1 old copies removed" in o2 and not s.copies(), "old save damaged", o + o2)

    s.fresh(1)
    o = s.run("open 0 a.bin 6", "write 0 0 %d 2" % HALF, "crash", atomic=False)
    o2 = s.run("disk a.bin %d 1" % N, "disk a.bin %d 2" % N, atomic=False)
    expect("control, HOS_SAVE_ATOMIC off: the same crash leaves half of each save",
           "disk a.bin: differs from seed 1" in o2 and "disk a.bin: differs from seed 2" in o2, "the control was not damaged", o + o2)

    s.fresh(1)
    o = s.run("open 0 a.bin 6", "write 0 0 %d 2" % N, "commit", "disk a.bin %d 2" % N, "write 0 0 %d 3" % HALF, "crash")
    o2 = s.run("check a.bin %d 2" % N)
    expect("Commit with the file still open: the committed save stays after a later crash",
           same(o, "disk", 2) and same(o2, "check", 2) and "1 old copies removed" in o2, "not the committed save", o + o2)

    s.fresh(1)
    o = s.run("open 0 a.bin 6", "write 0 0 %d 2" % N, "check a.bin %d 2" % N, "disk a.bin %d 1" % N, "close 0",
              "disk a.bin %d 2" % N)
    expect("a second handle reads the writer's copy; the file changes only at close",
           same(o, "check", 2) and o.count("disk a.bin: same as seed") == 2 and same(o, "disk", 1) and same(o, "disk", 2)
           and not s.copies(), "wrong bytes seen", o)

    for inj, why in (("crash-pub", "halfway through writing the copy out"),
                     ("crash-flush", "after the copy is flushed, before the rename")):
        s.fresh(1)
        o = s.run("inject " + inj, "open 0 a.bin 6", "write 0 0 %d 2" % N, "close 0")
        o2 = s.run("check a.bin %d 1" % N)
        expect("crash %s: the old save stays whole" % why, "the process dies" in o and same(o2, "check", 1) and
               "2 old copies removed" in o2 and not s.copies(), "old save damaged", o + o2)

    s.fresh(1)
    o = s.run("inject fail-rename", "open 0 a.bin 6", "write 0 0 %d 2" % N, "close 0", "disk a.bin %d 2" % N)
    expect("rename by handle refused (older Windows): MoveFileEx replaces the file whole",
           same(o, "disk", 2) and "in one step" not in o and "saved whole" in o, "not replaced", o)
    s.fresh(1)
    o = s.run("inject fail-move", "open 0 a.bin 6", "write 0 0 %d 2" % N, "close 0", "disk a.bin %d 2" % N)
    expect("both renames refused: copied over in place, with a log line", same(o, "disk", 2) and
           "could not be replaced in one step: written over in place" in o, "not written", o)
    s.fresh(1)
    o = s.run("inject fail-all", "open 0 a.bin 6", "write 0 0 %d 2" % N, "close 0", "disk a.bin %d 1" % N)
    expect("nothing can replace the file: the old save stays, with a log line",
           same(o, "disk", 1) and "not saved" in o and "the file stays as it was" in o and not s.copies(), "old save damaged", o)

    s.fresh(1)
    o = s.run("open 0 a.bin 6", "write 0 0 %d 2" % N, "hold a.bin", "close 0", "release", "disk a.bin %d 1" % N)
    expect("another program holds the file (no sharing) at close: the old save stays, with a log line",
           "the file is held" in o and same(o, "disk", 1) and "the file stays as it was" in o and not s.copies(), "old save damaged", o)
    s.fresh(1)
    o = s.run("open 0 a.bin 6", "write 0 0 %d 2" % N, "hold a.bin", "commit", "release", "disk a.bin %d 1" % N, "close 0",
              "disk a.bin %d 2" % N)
    expect("held at Commit, let go before close: the close saves it", same(o, "disk", 1) and same(o, "disk", 2) and
           not s.copies(), "not saved at close", o)

    # (delete / rename of an open file: the knob must answer as the plain mode does, and never bring a file back)
    def as_off(case, steps, want):
        got = {}
        for atomic in (False, True):
            s.fresh(1)
            o = s.run(*steps, atomic=atomic)
            got[atomic] = [l for l in o.splitlines() if l.split(" ")[0] in ("delete", "rename", "rmtree", "disk", "create", "mkdir")]
        missing = [w for w in want if w not in got[True]]
        expect(case + ", as with the knob off", got[True] == got[False] and not missing and not s.copies(),
               "differs from the plain mode" if got[True] != got[False] else "missing %s" % missing,
               "knob on:\n" + "\n".join(got[True]) + "\nknob off:\n" + "\n".join(got[False]))
    as_off("delete / rename of a file open for writing: refused, the save goes on whole",
           ["open 0 a.bin 6", "write 0 0 %d 2" % N, "delete a.bin", "rename a.bin b.bin", "close 0", "disk a.bin %d 2" % N,
            "disk b.bin 0 0"],
           ["delete a.bin: 0x202", "rename a.bin b.bin: 0x202", "disk a.bin: same as seed 2 (%d bytes)" % N, "disk b.bin: not found"])
    as_off("delete / rename of a file open for reading: refused until it is closed",
           ["open 1 a.bin 1", "delete a.bin", "rename a.bin b.bin", "close 1", "rename a.bin b.bin", "disk b.bin %d 1" % N,
            "delete b.bin", "disk b.bin 0 0"],
           ["delete a.bin: 0x202", "rename a.bin b.bin: 0x202", "rename a.bin b.bin: 0", "disk b.bin: same as seed 1 (%d bytes)" % N,
            "delete b.bin: 0", "disk b.bin: not found"])
    as_off("rename onto an open file: refused, the open file stays",
           ["create c.bin 0", "open 1 a.bin 1", "rename c.bin a.bin", "close 1", "disk a.bin %d 1" % N],
           ["rename c.bin a.bin: 0x202", "disk a.bin: same as seed 1 (%d bytes)" % N])
    # (a user folder of 205 characters: its save folder fits, a save named with 20 characters does not)
    long = Save(os.path.dirname(s.exe))
    base = os.path.dirname(s.user)
    long.user = os.path.join(base, "u" * (204 - len(base)))
    long.atomic = os.path.join(long.user, "atomic")
    shutil.rmtree(long.user, ignore_errors=True)
    for atomic in (False, True):
        o = long.run("create savedata_slot_00.bin 0", "create s.bin 0", "open 0 s.bin 6", "write 0 0 1000 6", "close 0",
                     "check s.bin 1000 6", atomic=atomic)
        root = os.path.join(long.user, "save")
        files = [f for d, _, fs in os.walk(root) for f in fs]
        expect("a save path longer than Windows allows is refused, never cut into another name (knob %s)" % ("on" if atomic else "off"),
               "create savedata_slot_00.bin: 0x202" in o and "longer than 259 characters" in o and files == ["s.bin"] and
               "check s.bin: same as seed 6 (1000 bytes)" in o, "files %s" % files, o)
        shutil.rmtree(long.user, ignore_errors=True)
    as_off("DeleteDirectoryRecursively with a file open for writing: the others go, that one stays and is saved",
           ["mkdir d", "create d/x.bin 0", "create d/y.bin 0", "open 0 d/x.bin 6", "write 0 0 1000 5", "rmtree d/", "close 0",
            "disk d/x.bin 1000 5", "disk d/y.bin 0 0"],
           ["rmtree d/: 0", "disk d/x.bin: same as seed 5 (1000 bytes)", "disk d/y.bin: not found"])


# ---- HOS_OPTIONS_ATOMIC (gpu/vk/vk_menu.cpp) ----
class Options:
    def __init__(self, out):
        self.dir = os.path.join(out, "game " + NAME)
        os.makedirs(self.dir, exist_ok=True)
        shutil.copyfile(os.path.join(out, "options_atomic_test.exe"), os.path.join(self.dir, "options_atomic_test.exe"))
        self.ini = os.path.join(self.dir, "config", "afterglow_options.ini")

    def run(self, *steps, atomic=True, crash=False):
        e = dict(os.environ)
        e.pop("HOS_OPTIONS_ATOMIC", None)
        if atomic:
            e["HOS_OPTIONS_ATOMIC"] = "1"
        args = [s for step in steps for s in step.split()]
        r = subprocess.run([os.path.join(self.dir, "options_atomic_test.exe")] + args, capture_output=True, env=e, cwd=self.dir)
        out = r.stdout.decode("utf-8", "replace") + r.stderr.decode("utf-8", "replace")
        if r.returncode:
            out += "\ntest: exit code %d\n" % r.returncode
        if (r.returncode == 0) == crash:
            out += "test: unexpected exit code %d\n" % r.returncode
        return out

    def read(self):
        return open(self.ini, "rb").read().replace(b"\r\n", b"\n") if os.path.exists(self.ini) else b""   # (text mode: CRLF)

    def tmp(self):
        return os.path.exists(self.ini + ".tmp")

    def fresh(self):
        """an ini written by the menu (mouse_sensitivity 150) with the controls' lines the menu keeps"""
        for p in (self.ini, self.ini + ".tmp"):
            if os.path.exists(p):
                os.remove(p)
        os.makedirs(os.path.dirname(self.ini), exist_ok=True)
        open(self.ini, "wb").write(b"pad_l=3\nkey_a=65,0\n")
        self.run("load", "set mouse_sensitivity 150", "save")
        return self.read()


def options_tests(p):
    print("HOS_OPTIONS_ATOMIC=1 (gpu/vk/vk_menu.cpp), game folder %s:" % p.dir)
    old = p.fresh()
    o = p.run("load", "get mouse_sensitivity")
    expect("round trip: saved, read back in the next start", "mouse_sensitivity=150" in o and b"pad_l=3\n" in old and
           b"key_a=65,0\n" in old and b"options_version=" in old and not p.tmp(), "not read back", o + old.decode())
    o = p.run("load", "save")
    expect("the new file is on the disk before it replaces the old one (a power cut leaves one of the two whole)",
           "the options on the disk first: yes" in o and p.read() == old, "renamed before a flush to disk", o)
    o = p.run("load", "set mouse_sensitivity 175", "crash-after 10", "save", crash=True)
    o2 = p.run("load", "get mouse_sensitivity")
    expect("crash mid-write: the old options stay whole", "the process dies" in o and p.read() == old and
           "mouse_sensitivity=150" in o2, "old options damaged", o + o2)
    o = p.run("load", "set mouse_sensitivity 175", "save")
    new = p.read()
    expect("the next save after that crash writes over the .tmp left behind", b"mouse_sensitivity=175\n" in new and
           b"pad_l=3\n" in new and not p.tmp(), "not saved", o + new.decode())
    old = p.fresh()
    o = p.run("load", "set mouse_sensitivity 175", "crash-at-rename", "save", crash=True)
    expect("crash after writing, before the rename: the old options stay whole", "the process dies" in o and p.read() == old,
           "old options damaged", o)
    old = p.fresh()
    o = p.run("load", "set mouse_sensitivity 175", "fail-rename", "save")
    expect("the rename refused: the old options stay, no .tmp left, with a log line", p.read() == old and not p.tmp() and
           "could not replace afterglow_options.ini; the old options stay" in o, "old options damaged, .tmp left or no log line", o)
    old = p.fresh()
    o = p.run("load", "set mouse_sensitivity 175", "disk-full", "save")
    expect("a full disk (the flush fails): the old options stay, no .tmp left, with a log line", p.read() == old and
           not p.tmp() and "was not written whole; the old options stay" in o, "old options damaged or no log line", o)
    old = p.fresh()
    o = p.run("load", "set mouse_sensitivity 175", "crash-after 10", "save", atomic=False, crash=True)
    o2 = p.run("load", "get mouse_sensitivity", atomic=False)
    cut = p.read()
    expect("control, HOS_OPTIONS_ATOMIC off: the same crash cuts the file (the controls' lines and later options lost)",
           cut != old and b"pad_l=3" not in cut and "mouse_sensitivity=100" in o2, "the control was not damaged", o + o2)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", default=env.WORK_DIR, help="work folder of a lift (default WORK_DIR)")
    a = ap.parse_args()
    gen = os.path.join(a.work, "sa", "gen")
    if not os.path.exists(os.path.join(gen, "a64_suyu.h")):
        raise SystemExit("%s has no a64_suyu.h: give --work the folder of a lift" % gen)
    out = os.path.join(a.work, "atomic_test")
    os.makedirs(out, exist_ok=True)
    build(out, gen)
    save_tests(Save(out))
    options_tests(Options(out))
    print("atomic round trips: %s" % ("all passed" if not fails else "%d FAILED" % len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
