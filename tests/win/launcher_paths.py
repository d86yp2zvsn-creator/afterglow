"""The launcher's path check without the game: a fake bundle (dummy files only) whose romfs or save folder is deeper
than the game's 259-byte paths must give exactly one warning, a short one none. Runs ag_launcher.exe --simulate
(nothing is written or started) and removes the fake bundle afterwards.

  python tests\\win\\launcher_paths.py [--launcher <ag_launcher.exe>]   (default: the cargo build's, else WORK_DIR\\launcher from build_launcher.cmd)
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "scripts"))
import env  # noqa: E402

TOO_LONG = "too long for the game (the longest counts"


def default_launcher():
    """(the Rust port's cargo output first, then the C++ build_launcher.cmd's)"""
    repo = os.path.dirname(os.path.dirname(HERE))
    for p in (os.path.join(repo, "tools", "launcher", "target", "x86_64-pc-windows-gnu", "debug", "ag_launcher.exe"),
              os.path.join(env.WORK_DIR, "launcher", "ag_launcher.exe")):
        if os.path.isfile(p):
            return p
    return os.path.join(env.WORK_DIR, "launcher", "ag_launcher.exe")

def long_name(p):
    return "\\\\?\\" + p   # (paths deeper than MAX_PATH)


def make_bundle(base):
    root = os.path.join(base, "Duskbloods PC")
    for d in (os.path.join(root, "game", "sa", "image"), os.path.join(root, "converter")):
        os.makedirs(d, exist_ok=True)
    with open(os.path.join(root, "game", "duskbloods_game.exe"), "w") as f:
        f.write("not a program\n")
    with open(os.path.join(root, "game", "sa", "image", "image.bin"), "w") as f:
        f.write("not an image\n")
    return root


def fake_dump(base, name, deep):
    romfs = os.path.join(base, name, "romfs")
    path = os.path.join(romfs, "msg", deep)
    os.makedirs(long_name(os.path.dirname(path)), exist_ok=True)
    with open(long_name(path), "w") as f:
        f.write("x\n")
    return romfs, len(path.encode("utf-8")), len(path)


def simulate(launcher, root, romfs, user):
    with open(os.path.join(root, "converter", "game.txt"), "w", encoding="utf-8") as f:
        f.write(os.path.dirname(romfs) + "\n")
    cmd = [launcher, "--simulate", "--root", root] + (["--user", user] if user else [])
    out = subprocess.run(cmd, capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW).stdout.decode("utf-8", "replace")
    return [line for line in out.splitlines() if line.startswith("warning:")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--launcher", default=None)
    a = ap.parse_args()
    a.launcher = a.launcher or default_launcher()
    if not os.path.isfile(a.launcher):
        sys.exit("no %s: build it (cargo build --target x86_64-pc-windows-gnu, or tools\\launcher\\build_launcher.cmd)" % a.launcher)
    base = os.path.join(os.path.dirname(os.path.abspath(a.launcher)), "launcher_paths_test")
    shutil.rmtree(long_name(base), ignore_errors=True)
    fails = 0
    try:
        root = make_bundle(base)
        cases = [
            ("short", fake_dump(base, "dumpA", os.path.join("engus", "menu.txt")), None, None),
            ("deep", fake_dump(base, "dumpB", os.path.join("d" * 120, "e" * 100, "file.txt")), None, TOO_LONG),
            ("deep only in UTF-8 bytes", fake_dump(base, "dumpC", os.path.join("ж" * 90, "з" * 40, "file.txt")),
             None, TOO_LONG),
            ("save folder too deep", fake_dump(base, "dumpD", os.path.join("engus", "menu.txt")),
             os.path.join(base, "u" * 160), "leaves no room for the save files"),
        ]
        for name, (romfs, nbytes, nchars), user, want in cases:
            warn = simulate(a.launcher, root, romfs, user)
            ok = not warn if want is None else len(warn) == 1 and want in warn[0]
            fails += not ok
            print("%-4s %s (deepest file %d bytes, %d characters): %s"
                  % ("ok" if ok else "FAIL", name, nbytes, nchars, warn[0] if warn else "no warning"))
    finally:
        shutil.rmtree(long_name(base), ignore_errors=True)
    print("launcher path check: " + ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
