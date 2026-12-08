"""HOS_DLSS_OFF (host/hos_patches.c, a switch-gated game patch) without the game. Checks:
- the lift's guest image still has the instructions the patch is built on: the store of the "use DLSS" byte in the graphics
  setup f_81c11d30, GX init's copy of the block and its two readers of the byte, and the DLSS helper's copy into its device
  wrapper and the two checks of it;
- scripts/hooks/dlss_off.txt resolves (as lift.py resolves it) to one AT hook on that store;
- built with host/hos_patches.c, the hook leaves the byte 0 only with HOS_DLSS_OFF=1 and logs that once, leaves the store
  alone for any other value, and refuses (one line, store runs) when the site holds another instruction;
- whether the lift in the work folder was made with the hook file (information only: with no hook in the lift, the knob does
  nothing).
The build goes to <work>\\dlss_off (or --out) and is deleted at the end.

  tests\\win\\dlss_off.cmd [--work <folder>] [--out <folder>] [--keep]
"""
import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import types

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

SITE = 0x81c122ac
fails = 0

# (address, word, instruction): main 1.0.0, read from the image (the patch's ground)
GROUND = [
    (0x81c122a8, 0x5280002b, "mov w11, #1                 graphics setup f_81c11d30: the \"use DLSS\" value"),
    (0x81c122ac, 0x390923eb, "strb w11, [sp, #0x248]      ... stored in GX init's parameter block (the patch site)"),
    (0x81c12364, 0x9494e1b7, "bl 0x8414aa40               ... which goes to GX init"),
    (0x8414ab9c, 0x9107e276, "add x22, x19, #0x1f8        GX init: the block is copied to GX+0x1f8"),
    (0x8414abb0, 0x941f7558, "bl 0x84928110 (memcpy)      ... so the byte is GX+0x440"),
    (0x8414ace8, 0x39510268, "ldrb w8, [x19, #0x440]      reader 1"),
    (0x8414acfc, 0x390b03e8, "strb w8, [sp, #0x2c0]       ... into the DLSS helper's config +0x168"),
    (0x8414bc84, 0x39510268, "ldrb w8, [x19, #0x440]      reader 2: main render target flags 0x800100 / 0x100"),
    (0x84916020, 0x3945a2c8, "ldrb w8, [x22, #0x168]      DLSS helper init: config +0x168"),
    (0x84916024, 0x39012268, "strb w8, [x19, #0x48]       ... into its device wrapper +0x48"),
    (0x849185f8, 0x39412009, "ldrb w9, [x0, #0x48]        network setup: 0xc without it"),
    (0x84918a0c, 0x39412008, "ldrb w8, [x0, #0x48]        slot query: 0xc without it"),
]


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def ground_check(image, gen):
    meta = json.load(open(os.path.join(image, "image.json"), encoding="utf-8"))
    base = meta["base"]
    data = open(os.path.join(image, "image.bin"), "rb").read()
    for addr, word, what in GROUND:
        got = struct.unpack_from("<I", data, addr - base)[0]
        expect("image %#x = %08x %s" % (addr, word, what), got == word, "the image has %08x" % got)
    # no other store to [sp, #0x248] in f_81c11d30 (its body ends at the next function start of the lift's map)
    fl = os.path.join(gen, "functions.txt")
    starts = sorted(int(line.split()[0], 16) for line in open(fl) if line.strip()) if os.path.exists(fl) else []
    if starts and 0x81c11d30 in starts:
        end = starts[starts.index(0x81c11d30) + 1]
        words = struct.unpack_from("<%dI" % ((end - 0x81c11d30) // 4), data, 0x81c11d30 - base)
        # STRB/STRH/STR/STP/STUR with sp base whose range covers 0x248 (unsigned-offset STRB: the only kind f_81c11d30 uses there)
        hits = [0x81c11d30 + 4 * i for i, w in enumerate(words)
                if (w & 0xffc003e0) == 0x390003e0 and ((w >> 10) & 0xfff) == 0x248]
        expect("f_81c11d30 stores the byte once (%d STRB [sp, #0x248])" % len(hits), hits == [SITE],
               ", ".join("%#x" % a for a in hits))
    else:
        print("skip the one-store check: no %s" % fl)
    return meta


def hook_file_check(work):
    """scripts/hooks/dlss_off.txt resolves (as lift.py resolves it) to one AT hook at SITE"""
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
    hooks = addr_hooks.parse(os.path.join(REPO, "scripts", "hooks", "dlss_off.txt"), img)
    expect("scripts/hooks/dlss_off.txt: one AT hook hos_dlss_off_at at %#x" % SITE,
           len(hooks) == 1 and hooks[0].addr == SITE and hooks[0].kind == "AT" and hooks[0].arg == "hos_dlss_off_at",
           "the file resolves to %s" % ", ".join("%#x %s %s" % (h.addr, h.kind, h.arg) for h in hooks))


def lift_check(gen):
    """information only: is the site hooked in this lift (AG_LIFT_HOOKS with dlss_off.txt)?"""
    head = "void f_81c11d30(Ctx *__restrict A64_NOESC c) {"
    for f in sorted(os.listdir(gen)) if os.path.isdir(gen) else []:
        if f.startswith("code_") and f.endswith(".c"):
            text = open(os.path.join(gen, f), encoding="utf-8", errors="replace").read()
            at = text.find("\n" + head)
            if at >= 0:
                body = text[at:text.find("\n}\n", at)]
                has = "hos_dlss_off_at(c)" in body
                print("info: this lift %s the HOS_DLSS_OFF site in f_81c11d30 (%s)" % (
                    "has" if has else "does NOT have", f if has else "lift with AG_LIFT_HOOKS=\"default;<repo>\\scripts"
                    "\\hooks\\dlss_off.txt\" for the knob to work"))
                return
    print("info: f_81c11d30 not found in %s" % gen)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen, sa\\image)")
    p.add_argument("--out", default=None, help="folder for the build (default <work>\\dlss_off; emptied, then deleted)")
    p.add_argument("--keep", action="store_true", help="keep the build folder")
    args = p.parse_args()
    gen = os.path.join(args.work, "sa", "gen")
    image = os.path.join(args.work, "sa", "image")
    out = args.out or os.path.join(args.work, "dlss_off")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    try:
        meta = ground_check(image, gen)
        hook_file_check(args.work)
        exe = os.path.join(out, "dlss_off_test.exe")
        cmd = ["clang"] + win_build.target() + ["-O2", "-D_CRT_SECURE_NO_WARNINGS", "-fuse-ld=lld", "-I" + gen,
                                                "-I" + os.path.join(REPO, "host"), os.path.join(HERE, "dlss_off_test.c"),
                                                os.path.join(REPO, "host", "hos_patches.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        real = [exe, "image", os.path.join(image, "image.bin"), str(meta["base"])]
        cases = [("1", real, "on"), (None, real, "off"), ("0", real, "off"), ("yes", real, "off"), ("1 ", real, "off"),
                 ("1", [exe, "word", "d503201f"], "refused"), (None, [exe, "word", "d503201f"], "off")]
        for knob, run, want in cases:
            e = {k: v for k, v in os.environ.items() if k.upper() != "HOS_DLSS_OFF"}
            if knob is not None:
                e["HOS_DLSS_OFF"] = knob
            r = subprocess.run(run, cwd=out, env=e, capture_output=True, text=True, encoding="utf-8", errors="replace",
                               creationflags=subprocess.CREATE_NO_WINDOW)
            name = "HOS_DLSS_OFF=%s, %s" % ("(unset)" if knob is None else repr(knob),
                                            "the game's image" if run is real else "another instruction at the site")
            print("== " + name)
            print(r.stdout.rstrip())
            expect(name + ": the test exe ran", r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
            runs = re.findall(r"run (\d): hook (-?\d+), block \+0x248 = (\d+)", r.stdout)
            hook, byte = ("1", "0") if want == "on" else ("0", "1")
            expect(name + ": both runs: hook %s, byte %s" % (hook, byte),
                   len(runs) == 2 and all(h == hook and b == byte for _, h, b in runs), str(runs))
            on_lines = r.stdout.count("patch: HOS_DLSS_OFF=1: the graphics setup")
            refused = r.stdout.count("patch: HOS_DLSS_OFF=1 refused")
            expect(name + ": %s" % {"on": "the patch line once", "off": "no patch line",
                                    "refused": "one refusal line, no patch line"}[want],
                   (on_lines, refused) == {"on": (1, 0), "off": (0, 0), "refused": (0, 1)}[want],
                   "%d patch lines, %d refusals" % (on_lines, refused))
        lift_check(gen)
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("HOS_DLSS_OFF: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
