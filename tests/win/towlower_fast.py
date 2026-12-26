"""HOS_FAST_TOWLOWER (host/hos_speed.c) without the game: copies the lifted sdk towlower out of a lift's sa\\gen into a
temporary folder, builds tests/win/towlower_fast_test.c with it and host/hos_speed.c, maps the lift's guest image
read-only and checks that the hooked function returns what the lifted one does (every input up to 0x3ffff and a sample of
the rest, knob on (unset, 1) and off (0, yes)) and that lookups over the owner's romfs names, done the way Wwise does
them, find the same entries. Also checks that scripts/hooks/speed.txt names the function the game's towlower import goes
to. The copies (lifted C, names) stay in the temporary folder, which is deleted at the end; the work folder is only read.

  tests\\win\\towlower_fast.cmd [--work <folder>] [--full]   (--full: every 32-bit input, slower)
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

fails = 0
# names that are not ASCII (test data, not from the game): the hook leaves them to the lifted casemap
OTHER_NAMES = ["Ärger_Öl_Übung.bnk", "straße/İstanbul.wem", "ΣΙΣΥΦΟΣ.bnk",
               "ПРИВЕТ/ёж.wem", "Ǆǅǆ_ẞ.bnk", "ＡＢＣ.bnk",
               "ႠႡ_georgian.bnk", "İIıi.bnk"]


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def towlower_target(gen):
    """(address, C text) of the function the game's towlower import stub tail-calls, from the lift's code files"""
    plt = open(os.path.join(REPO, "host", "main_plt_syms.h"), encoding="utf-8").read()
    syms = re.findall(r'^\s*"([^"]*)",?\s*$', plt, re.M)
    idx = syms.index("towlower")
    stub = re.compile(r"hos_trace_plt\(c, %d\);.*TAILCALL\(f_([0-9a-f]{8})\);" % idx)
    files = sorted(f for f in os.listdir(gen) if f.startswith("code_") and f.endswith(".c"))
    addr = None
    for f in files:
        m = stub.search(open(os.path.join(gen, f), encoding="utf-8", errors="replace").read())
        if m:
            addr = int(m.group(1), 16)
            break
    if addr is None:
        raise SystemExit("no towlower import stub (hos_trace_plt(c, %d)) in %s" % (idx, gen))
    for tail in ("_lifted", ""):   # (a lift with the hooks: the body is f_<addr>_lifted, f_<addr> its wrapper)
        head = "void f_%08x%s(Ctx *__restrict A64_NOESC c) {" % (addr, tail)
        for f in files:
            text = open(os.path.join(gen, f), encoding="utf-8", errors="replace").read()
            at = text.find("\n" + head)
            if at >= 0:
                end = text.find("\n}\n", at)
                return addr, text[at + 1:end + 3].replace(head, head.replace(tail + "(", "(", 1), 1)
    raise SystemExit("f_%08x is not defined in %s" % (addr, gen))


def hook_file_check(work, addr):
    """scripts/hooks/speed.txt's towlower line resolves (as lift.py resolves it) to the import's target"""
    try:
        import lz4.block  # noqa: F401
    except ImportError:   # (as lift_win.cmd: scripts\win\lz4 over the work folder's lz4.dll, when there is one)
        dll = os.path.join(work, "deps", "lz4", "lz4.dll")
        if not os.path.exists(dll):
            print("skip the hook file check: no lz4 for python and no %s (lift_win.cmd builds it)" % dll)
            return
        os.environ["A64_LZ4_DLL"] = dll
        sys.path.insert(0, os.path.join(REPO, "scripts", "win"))
    sys.path[:0] = env.LIFTER_PATHS
    import addr_hooks
    import nso
    meta = json.load(open(os.path.join(work, "sa", "image", "image.json"), encoding="utf-8"))
    base = {m["name"]: m["base"] for m in meta["modules"]}

    img = types.SimpleNamespace(modules=[m for m in nso.load_exefs(os.path.join(env.GAME_DIR, "exefs")) if m.name in base])
    for m in img.modules:
        m.base = base[m.name]
    hooks = addr_hooks.parse(os.path.join(REPO, "scripts", "hooks", "speed.txt"), img)
    tl = [h for h in hooks if h.arg == "hos_towlower_ascii"]
    expect("scripts/hooks/speed.txt: sdk towlower is f_%08x, the import's target" % addr,
           len(tl) == 1 and tl[0].addr == addr and tl[0].kind == "BEFORE",
           "the file resolves to %s" % ", ".join("%#x %s" % (h.addr, h.kind) for h in tl))


def names(out):
    """the owner's romfs file names (path and file name, read-only) for the table; probes: each as it is, upper case and
    swapped case, a miss for every 7th, the non-ASCII names in three cases; a sample of those for the knob-off runs"""
    root = os.path.join(env.GAME_DIR, "romfs")
    table = []
    for d, _, fs in os.walk(root):
        for f in fs:
            rel = os.path.relpath(os.path.join(d, f), root).replace("\\", "/")
            table += [rel, f]
    table = list(dict.fromkeys(table)) + OTHER_NAMES
    probes = [n + "~" for n in table[::7]] + [p for n in table for p in (n, n.upper(), n.swapcase())]
    quick = probes[::8] + probes[-len(OTHER_NAMES) * 3:]   # (knob off: the hook answers nothing, a sample will do)
    for path, rows in (("table.txt", table), ("probes.txt", probes), ("probes_quick.txt", quick)):
        with open(os.path.join(out, path), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join(rows) + "\n")
    return len(table), len(probes), len(quick)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen, sa\\image)")
    p.add_argument("--full", action="store_true", help="every 32-bit input")
    p.add_argument("--keep", action="store_true", help="keep the temporary folder")
    args = p.parse_args()
    gen = os.path.join(args.work, "sa", "gen")
    image = os.path.join(args.work, "sa", "image")
    out = tempfile.mkdtemp(prefix="towlower_fast_")
    try:
        addr, text = towlower_target(gen)
        calls = sorted(set(re.findall(r"\bf_([0-9a-f]{8})\(c\)", text)))
        if calls:
            raise SystemExit("f_%08x calls other lifted functions (%s): this test takes a leaf" % (addr, ", ".join(calls)))
        with open(os.path.join(out, "towlower_lifted.c"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("#include \"a64.h\"\n" + text.replace("f_%08x(" % addr, "f_lifted_towlower(", 1))
        print("the game's towlower import goes to f_%08x (%d lines of lifted C)" % (addr, text.count("\n")))
        hook_file_check(args.work, addr)
        nt, np, nq = names(out)
        exe = os.path.join(out, "towlower_fast_test.exe")
        cmd = ["clang"] + win_build.target() + ["-O2", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-I" + gen,
                                                "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "towlower_fast_test.c"),
                                                os.path.join(REPO, "host", "hos_speed.c"),
                                                os.path.join(out, "towlower_lifted.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        meta = json.load(open(os.path.join(image, "image.json"), encoding="utf-8"))
        for knob in ("1", None, "0", "yes"):
            e = {k: v for k, v in os.environ.items() if k.upper() != "HOS_FAST_TOWLOWER"}
            if knob is not None:
                e["HOS_FAST_TOWLOWER"] = knob
            on = knob in (None, "1")
            run = [exe, os.path.join(image, "image.bin"), str(meta["base"]), os.path.join(out, "table.txt"),
                   os.path.join(out, "probes.txt" if on else "probes_quick.txt"), "on" if on else "off"] + \
                (["full"] if args.full and on else [])
            r = subprocess.run(run, cwd=out, env=e, capture_output=True, text=True, encoding="utf-8", errors="replace",
                               creationflags=subprocess.CREATE_NO_WINDOW)
            print("== HOS_FAST_TOWLOWER=%s (%d names, %d probes)" % ("(unset)" if knob is None else knob, nt,
                                                                     np if on else nq))
            print(r.stdout.rstrip())
            logged = "speed: towlower answers ASCII on the host" in r.stdout
            expect("knob %s: the test exe passed" % knob, r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
            expect("knob %s: the on line is logged %s" % (knob, "once" if on else "never"),
                   r.stdout.count("speed: towlower answers ASCII") == (1 if on else 0) and logged == on)
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("towlower fast path: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
