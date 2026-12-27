"""HOS_FAST_MEMOPS (host/hos_speed.c) without the game: finds the two functions scripts/hooks/speed.txt hooks for it (the
sdk's __memcpy_aarch64 and memset, resolved as lift.py resolves them, with the lift's sa\\image and the game's exefs), checks
that the game's memcpy and memset imports reach them, copies their lifted C out of the lift's sa\\gen, builds
tests/win/memops_fast_test.c with them and host/hos_speed.c, and runs it with the knob on (unset, 1; every case: the same bytes, page
marks and x0 as the lifted body) and off (0, yes: the hooks answer nothing). Nothing is written outside a temporary
folder, which is deleted at the end.

  tests\\win\\memops_fast.cmd [--work <folder>]
"""
import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
import win_build  # noqa: E402

HOOKS = {"hos_fast_memcpy": ("__memcpy_aarch64", "f_lifted_memcpy"), "hos_fast_memset": ("memset", "f_lifted_memset")}
CHUNK_FLAGS = ["-O2", "-march=x86-64-v3", "-g0", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops",
               "-DA64_WRITE_TRACK", "-mfma", "-ffp-contract=off", "-w"]   # (scripts/build.py's chunk flags)
fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def hooked(work):
    """{hook function: address} as lift.py places speed.txt's lines on this lift"""
    try:
        import lz4.block  # noqa: F401
    except ImportError:   # (as lift_win.cmd: scripts\win\lz4 over the work folder's lz4.dll, when there is one)
        dll = os.path.join(work, "deps", "lz4", "lz4.dll")
        if not os.path.exists(dll):
            dll = os.path.join(env.WORK_DIR, "deps", "lz4", "lz4.dll")
        if not os.path.exists(dll):
            raise SystemExit("no lz4 for python and no deps\\lz4\\lz4.dll (lift_win.cmd builds it)")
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
    sdk = next(m for m in img.modules if m.name == "sdk")
    syms = {s["name"]: sdk.base + s["value"] for s in sdk.symbols if s["defined"] and s["type"] == "func"}
    out = {}
    for h in addr_hooks.parse(os.path.join(REPO, "scripts", "hooks", "speed.txt"), img):
        if h.arg in HOOKS:
            sym = HOOKS[h.arg][0]
            expect("scripts/hooks/speed.txt: %s is a BEFORE hook at sdk %s (%#x)" % (h.arg, sym, syms.get(sym, 0)),
                   h.kind == "BEFORE" and h.addr == syms.get(sym), "it resolves to %#x %s" % (h.addr, h.kind))
            out[h.arg] = h.addr
    if set(out) != set(HOOKS):
        raise SystemExit("speed.txt has no line for %s" % ", ".join(sorted(set(HOOKS) - set(out))))
    return out, syms, meta


def code_files(gen):
    return sorted(os.path.join(gen, f) for f in os.listdir(gen) if f.startswith("code_") and f.endswith(".c"))


def bodies(gen, addrs):
    """{address: lifted C} of these functions"""
    out = {}
    for f in code_files(gen):
        text = open(f, encoding="utf-8", errors="replace").read()
        for a in addrs:   # (a lift with the hooks: the body is f_<a>_lifted, f_<a> its wrapper)
            for head in ("void f_%08x_lifted(Ctx *__restrict A64_NOESC c) {" % a, "void f_%08x(Ctx *__restrict A64_NOESC c) {" % a):
                at = text.find("\n" + head)
                if at >= 0 and a not in out:
                    out[a] = text[at + 1:text.find("\n}\n", at) + 3]
    return out


def import_targets(gen, names):
    """{import name: the lifted function main's import stub tail-calls}"""
    plt = open(os.path.join(REPO, "host", "main_plt_syms.h"), encoding="utf-8").read()
    syms = re.findall(r'^\s*"([^"]*)",?\s*$', plt, re.M)
    want = {syms.index(n): n for n in names}
    stub = re.compile(r"hos_trace_plt\(c, (\d+)\);.*TAILCALL\(f_([0-9a-f]{8})\);")
    out = {}
    for f in code_files(gen):
        for m in stub.finditer(open(f, encoding="utf-8", errors="replace").read()):
            if int(m.group(1)) in want:
                out[want[int(m.group(1))]] = int(m.group(2), 16)
    return out


def veneer_target(text, image, image_base):
    """the address a PLT veneer's lifted C (adrp / ldr x17 / add / br x17) jumps to: the GOT word in the image"""
    x = r"(?:c->x\[%d\]|x%d_)"   # (the register in the context or a lift's local)
    x16, x17 = x % (16, 16), x % (17, 17)
    m = re.search(x16 + r"=(?:g_module_base \+ )?0x([0-9a-f]+)ULL \+ \(int64_t\)(-?\d+);\s*" + x17 +
                  r"=recomp_load64(?:_o)?\(c," + x16 + r"(?: \+ |,)(\d+)\);\s*.*?A64_IJUMP\(c, " + x17 + r"\)", text, re.S)
    if not m:
        return None
    got = int(m.group(1), 16) + int(m.group(2)) + int(m.group(3))
    with open(image, "rb") as f:
        f.seek(got - image_base)
        return struct.unpack("<Q", f.read(8))[0]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen, sa\\image); read only")
    p.add_argument("--keep", action="store_true", help="keep the temporary build folder")
    args = p.parse_args()
    gen, image = os.path.join(args.work, "sa", "gen"), os.path.join(args.work, "sa", "image")
    if not os.path.exists(os.path.join(gen, "a64.h")):
        raise SystemExit("no lift in %s: pass --work <a lift's work folder>" % gen)
    addr, syms, meta = hooked(args.work)
    got = import_targets(gen, ["memcpy", "memset"])
    text = bodies(gen, set(addr.values()) | {got.get("memcpy", 0)})
    expect("the game's memset import goes to the hooked memset (f_%08x)" % addr["hos_fast_memset"],
           got.get("memset") == addr["hos_fast_memset"], "it goes to %#x" % got.get("memset", 0))
    via = veneer_target(text.get(got.get("memcpy"), ""), os.path.join(image, "image.bin"), meta["base"])
    expect("the game's memcpy import goes to f_%08x, a veneer to the hooked __memcpy_aarch64 (f_%08x)" %
           (got.get("memcpy", 0), addr["hos_fast_memcpy"]), via == addr["hos_fast_memcpy"],
           "the veneer jumps to %s" % (hex(via) if via is not None else "(not a veneer)"))
    out = tempfile.mkdtemp(prefix="memops_fast_")
    try:
        lifted = []
        for fn, (sym, name) in HOOKS.items():
            a = addr[fn]
            t = text.get(a)
            if t is None:
                raise SystemExit("f_%08x (%s) is not defined in %s" % (a, sym, gen))
            calls = re.findall(r"\bf_[0-9a-f]{8}(?:_lifted)?\(c\)|TAILCALL|A64_IJUMP|A64_ICALL", t.split("\n", 1)[1])
            if calls:
                raise SystemExit("f_%08x (%s) is not a leaf (%s): this test takes a leaf" % (a, sym, ", ".join(sorted(set(calls)))))
            t = re.sub(r"^void f_%08x(?:_lifted)?\(" % a, "void %s(" % name, t)
            path = os.path.join(out, name + ".c")
            with open(path, "w", encoding="utf-8", newline="\n") as fh:
                fh.write("#include \"a64.h\"\n" + t)
            lifted.append(path)
            print("%s: f_%08x, %d lines of lifted C" % (sym, a, t.count("\n")))
        objs = []
        for path in lifted:
            o = path[:-2] + ".o"
            r = subprocess.run(["clang"] + win_build.target() + CHUNK_FLAGS + ["-I" + gen, "-c", path, "-o", o],
                               capture_output=True, text=True, encoding="utf-8", errors="replace")
            if r.returncode:
                raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
            objs.append(o)
        exe = os.path.join(out, "memops_fast_test.exe")
        cmd = ["clang"] + win_build.target() + ["-O2", "-g0", "-D_CRT_SECURE_NO_WARNINGS", "-DA64_WRITE_TRACK", "-fuse-ld=lld",
                                                "-Wall", "-I" + gen, "-I" + os.path.join(REPO, "host"),
                                                os.path.join(HERE, "memops_fast_test.c"),
                                                os.path.join(REPO, "host", "hos_speed.c")] + objs + ["-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            raise SystemExit("build failed:\n" + (r.stderr + r.stdout)[-4000:])
        for knob in ("1", None, "0", "yes"):
            e = {k: v for k, v in os.environ.items() if k.upper() != "HOS_FAST_MEMOPS"}
            if knob is not None:
                e["HOS_FAST_MEMOPS"] = knob
            on = knob in (None, "1")
            r = subprocess.run([exe, "on" if on else "off"], cwd=out, env=e, capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=1800,
                               creationflags=subprocess.CREATE_NO_WINDOW)
            print("== HOS_FAST_MEMOPS=%s" % ("(unset)" if knob is None else knob))
            print(r.stdout.rstrip())
            expect("knob %s: the test exe passed" % knob, r.returncode == 0, "exit %d %s" % (r.returncode, r.stderr[-800:]))
            expect("knob %s: the on line is logged %s" % (knob, "once" if on else "never"),
                   r.stdout.count("speed: memcpy / memset run on the host") == (1 if on else 0))
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("memcpy / memset fast path: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
