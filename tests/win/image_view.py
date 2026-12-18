"""HOS_IMAGE_FILEVIEW (host/win/image_view.c) without the game: builds tests/win/image_view_test.c with
host/win/image_view.c and runs it on
- made-up images: 5 MB and a few bytes (a view and a read last part), exactly 3 MB (the view alone), and 40 KB (too small
  for a view: nothing reserved, the image is read as before);
- the lift's image.bin (<work>\\sa\\image\\image.bin, default WORK_DIR), when it is there: read-only, as the game maps it.
For each image the test loads it both ways (hos_main.c's read, and the copy-on-write view + the read last part) into two
windows with the image at 2 GB and compares them byte for byte and by page state; then on the view: read pages stay the
file's (shared), a written data page becomes the process's own and only that page reads back what was written, a
ReadFile into a page does the same, the file never changes, the window around the view commits. With the switch unset
or 0 nothing is reserved. Nothing is written outside a temporary folder, which is deleted at the end; the lift's
image.bin is only read (its size is printed, nothing of its content).

  tests\\win\\image_view.cmd [--work <folder>] [--keep]
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

fails = 0
VIEW_CHECKS = (
    "read path: the whole file in place",
    "view path: the window reserved around the view",
    "view path: the view's bounds",
    "view path: the whole file in place (view + the last part read)",
    "the image's bytes are the same both ways",
    "after the file's end to its 64 KB granule: zero both ways",
    "a page read in the view: mapped, copy-on-write",
    "a page read in the view: resident and shared (the file's page)",
    "the same page read whole (today's path): resident and not shared",
    "write then read on a data page: the written bytes read back",
    "the written page is this process's own now (read-write)",
    "the written page is not shared",
    "the pages on both sides are still copy-on-write",
    "the pages on both sides are still shared",
    "the file is unchanged under the written page",
    "another view of the file still has the original bytes",
    "a second write to the same page reads back",
    "ReadFile into a page of the view",
    "that page is this process's own now",
    "the file is unchanged under it",
    "a granule below the image commits",
    "a granule above the image commits",
)


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def run(exe, out, image, mode, name):
    e = {k: v for k, v in os.environ.items() if k.upper() != "HOS_IMAGE_FILEVIEW"}
    r = subprocess.run([exe, image, mode], cwd=out, env=e, capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=300, creationflags=subprocess.CREATE_NO_WINDOW)
    lines = r.stdout.splitlines()
    for line in lines:
        if line.startswith("info ") or line.startswith("log: "):
            print("     %s: %s" % (name, line))
    oks = {line[3:] for line in lines if line.startswith("ok ")}
    bad = [line for line in lines if line.startswith("FAIL ")]
    expect("%s, %s: the test ran" % (name, mode), r.returncode in (0, 1) and "fails " in r.stdout,
           "exit %d %s %s" % (r.returncode, r.stdout[-800:], r.stderr[-800:]))
    for line in bad:
        expect("%s, %s: %s" % (name, mode, line[5:]), False, "")
    return oks, bad, lines


def make_image(path, size, seed):
    rnd = random.Random(seed)
    data = bytearray(rnd.getrandbits(8) for _ in range(min(size, 1 << 16)))
    out = bytearray()
    while len(out) < size:
        out += data
    out = out[:size]
    if size > 3 * 65536:
        out[65536 + 100:3 * 65536 - 7] = bytes(3 * 65536 - 7 - 65536 - 100)   # (a run of zeros, as a section's .bss)
    with open(path, "wb") as f:
        f.write(out)


def check_view(exe, out, image, name):
    oks, bad, lines = run(exe, out, image, "view", name)
    for c in VIEW_CHECKS:
        expect("%s: %s" % (name, c), c in oks, "not reported" if not bad else "see the FAIL lines")
    states = [c for c in oks if c.startswith("page state at guest")]
    expect("%s: page states around the image the same both ways (7 places)" % name, len(states) == 7,
           "%d reported" % len(states))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=str(env.WORK_DIR), help="a lift's work folder (its sa\\image\\image.bin)")
    p.add_argument("--keep", action="store_true", help="keep the temporary folder")
    args = p.parse_args()
    out = tempfile.mkdtemp(prefix="image_view_")
    try:
        exe = os.path.join(out, "image_view_test.exe")
        cmd = [win_build.tool("clang")] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-Wall",
                                                os.path.join(HERE, "image_view_test.c"),
                                                os.path.join(REPO, "host", "win", "image_view.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        expect("image_view_test.c and image_view.c build without warnings", not r.stderr.strip(), r.stderr[-2000:])

        made = [("made-up 5 MB + 12345 bytes", 5 * 1048576 + 12345, 1),
                ("made-up 3 MB exactly", 3 * 1048576, 2)]
        for name, size, seed in made:
            path = os.path.join(out, "image_%d.bin" % seed)
            make_image(path, size, seed)
            check_view(exe, out, path, name)
        small = os.path.join(out, "image_small.bin")
        make_image(small, 40 * 1024, 3)
        oks, _, _ = run(exe, out, small, "fallback", "made-up 40 KB")
        expect("made-up 40 KB: the switch on, no view possible: nothing reserved",
               "fallback: nothing reserved (switch on)" in oks, "not reported")
        oks, _, _ = run(exe, out, os.path.join(out, "image_1.bin"), "off", "made-up 5 MB")
        for v in ("HOS_IMAGE_FILEVIEW=", "HOS_IMAGE_FILEVIEW=0"):
            expect("the switch unset / 0 (%s): nothing reserved" % v, "off: nothing reserved (%s)" % v in oks,
                   "not reported")

        real = os.path.join(args.work, "sa", "image", "image.bin")
        if os.path.isfile(real):
            check_view(exe, out, real, "the lift's image.bin")
        else:
            print("info no %s: the lift's image not checked" % real)
            expect("the lift's image.bin is there (WORK_DIR)", False, real)
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
        else:
            print("kept " + out)
    print("HOS_IMAGE_FILEVIEW: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
