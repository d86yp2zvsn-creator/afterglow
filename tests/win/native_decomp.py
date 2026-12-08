"""HOS_NATIVE_DECOMP (host/hos_decomp.c) without the game: copies the lifted OodleLZ_Decompress (main f_8030ad90) and
every function it reaches out of a lift's sa\\gen into the work folder, builds tests/win/native_decomp_test.c with them,
host/hos_decomp.c and ooz (host/win/hos_kraken.cpp, from AG_OOZ_SRC), maps the lift's guest image and decodes the
RomFS's DCX KRAK files with the lifted function and with the hook, in the game's two call shapes (whole stream; one
256 KiB block per call), byte for byte, timed. Then the knob's other modes: verify (the hook's own comparison, with
HOS_NATIVE_DECOMP_CAPTURE), a replay of those captured calls (and of --calls, a capture from a game run), and off.
Also checks that scripts/hooks/speed.txt's two lines name f_8030ad90. The copies (lifted C, captured calls) are game
code and data: they stay in <work>\\native_decomp and are deleted at the end unless --keep.

  tests\\win\\native_decomp.cmd [--work <folder>] [--romfs <folder>] [--sample N] [--calls <capture folder>] [--keep]
  (--sample N: N files spread over the sizes instead of all; the timings are for one thread, as CR2.Decomp_0 decodes)
"""
import argparse
import concurrent.futures
import glob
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

ROOT_FN = 0x8030ad90   # OodleLZ_Decompress
FN_HEAD = re.compile(r"^(?:__attribute__\(\(\w+\)\) )?void (f_[0-9a-f]{8}\w*)\(Ctx \*__restrict A64_NOESC c\) \{$")
ONE_LINE = re.compile(r"^static __attribute__\(\([\w, ]+\)\) void (f_[0-9a-f]{8}_trace)\(Ctx \*A64_NOESC c\) \{.*\}$")
CALLS = re.compile(r"\b(f_[0-9a-f]{8}\w*)\(c\)|TAILCALL\((f_[0-9a-f]{8}\w*)\)")
CHUNK = ["-O2", "-march=x86-64-v3", "-g0", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops",
         "-DA64_WRITE_TRACK", "-mfma", "-ffp-contract=off", "-mcx16", "-w"]   # (build.py's chunk flags)
HOST = ["-O2", "-g0", "-DA64_WRITE_TRACK", "-mcx16", "-D_CRT_SECURE_NO_WARNINGS"]

fails = 0


def expect(case, ok, why=""):
    global fails
    print("%-4s %s%s" % ("ok" if ok else "FAIL", case, "" if ok else ": " + why))
    if not ok:
        fails += 1


def bodies(gen):
    """{name: (chunk file, C text)} of every lifted function of the lift"""
    out = {}
    for path in sorted(glob.glob(os.path.join(gen, "code_*.c"))):
        name, buf = None, []
        for ln in open(path, encoding="utf-8", errors="replace"):
            if name is None:
                m = ONE_LINE.match(ln)
                if m:   # (an import stub's cold trace path: static, so it goes into the same copied file)
                    out[m.group(1)] = (os.path.basename(path), ln)
                    continue
                m = FN_HEAD.match(ln.rstrip("\n"))
                if m:
                    name, buf = m.group(1), [ln]
                continue
            buf.append(ln)
            if ln.startswith("}"):
                text = "".join(buf)
                if "%s_lifted(c);" % name in text and len(buf) == 4:
                    # a lift with hooks (lifter/addr_hooks.py wrap_emit): f_X calls its hooks around f_X_lifted. The
                    # copy calls the body alone, as every hook does with its knob off (the test calls ours itself)
                    text = "%s TAILCALL(%s_lifted); }\n" % (buf[0].rstrip("\n"), name)
                out[name] = (os.path.basename(path), text)
                name = None
    return out


def closure(fns, roots, have):
    """roots and everything they call directly, added to have; the names without a body"""
    todo, missing = list(roots), set()
    while todo:
        f = todo.pop()
        if f in have:
            continue
        if f not in fns:
            missing.add(f)
            continue
        have.add(f)
        for a, b in CALLS.findall(fns[f][1]):
            g = a or b
            if g not in have:
                todo.append(g)
    return missing


def write_sources(out, fns, have):
    """the copied functions, one file per lift chunk, and their address table; the file names"""
    by_chunk = {}
    for f in sorted(have):
        by_chunk.setdefault(fns[f][0], []).append(f)
    files = []
    for chunk, names in sorted(by_chunk.items()):
        path = os.path.join(out, "nd_" + chunk)
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("#include \"a64.h\"\n__attribute__((returns_twice)) int recomp_sj_setjmp(void **slot);\n")
            fh.write("".join("void %s(Ctx *A64_NOESC);\n" % f for f in sorted(have) if not f.endswith("_trace")))
            fh.write("void hos_trace_plt(Ctx *A64_NOESC c, unsigned int idx);\n")
            for f in sorted(names, key=lambda f: not f.endswith("_trace")):   # (the static ones first)
                fh.write(fns[f][1])
        files.append(path)
    plain = sorted((int(f[2:10], 16), f) for f in have if re.fullmatch(r"f_[0-9a-f]{8}", f))
    with open(os.path.join(out, "nd_fns.c"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write("#include \"a64.h\"\n")
        fh.write("".join("void %s(Ctx *A64_NOESC);\n" % f for _, f in plain))
        fh.write("typedef struct { uint64_t a; A64Fn f; } NdFn;\nconst NdFn nd_fns[] = {\n")
        fh.write("".join("    {%#xull, %s},\n" % (a, f) for a, f in plain))
        fh.write("};\nconst int nd_nfns = %d;\n" % len(plain))
    return files + [os.path.join(out, "nd_fns.c")]


def compile_all(out, gen, lifted_files, objs_done):
    """objects of the test program (the lifted files again each round; the rest once); the exe"""
    cc = ["clang"] + win_build.target()
    inc = ["-I" + gen, "-I" + os.path.join(REPO, "host")]
    jobs = [(cc + CHUNK + inc + ["-c", s, "-o", s[:-2] + ".o"], s[:-2] + ".o") for s in lifted_files]
    once = [
        (cc + CHUNK + inc + ["-c", os.path.join(gen, "a64_suyu.c"), "-o", os.path.join(out, "a64_suyu.o")],
         os.path.join(out, "a64_suyu.o")),
        (cc + HOST + ["-fms-extensions"] + inc + ["-c", os.path.join(HERE, "native_decomp_test.c"), "-o",
                                                 os.path.join(out, "native_decomp_test.o")],
         os.path.join(out, "native_decomp_test.o")),
        (cc + HOST + ["-DHOS_HAVE_OOZ"] + inc + ["-c", os.path.join(REPO, "host", "hos_decomp.c"), "-o",
                                                 os.path.join(out, "hos_decomp.o")], os.path.join(out, "hos_decomp.o")),
        (win_build.ooz_cmd(os.path.join(out, "hos_kraken.o")), os.path.join(out, "hos_kraken.o")),
    ]
    jobs += [j for j in once if j[1] not in objs_done]

    def one(job):
        r = subprocess.run(job[0], capture_output=True, text=True, encoding="utf-8", errors="replace")
        return job, r

    with concurrent.futures.ThreadPoolExecutor(2) as pool:   # (at most two compiles at once)
        for job, r in pool.map(one, jobs):
            if r.returncode:
                raise SystemExit("compile failed: %s\n%s" % (" ".join(job[0][-3:]), (r.stderr + r.stdout)[-4000:]))
            objs_done.add(job[1])
    exe = os.path.join(out, "native_decomp_test.exe")
    objs = [s[:-2] + ".o" for s in lifted_files] + [j[1] for j in once]
    r = subprocess.run(cc + ["-fuse-ld=lld"] + objs + [win_build.builtins_lib(), "-o", exe], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    if r.returncode:
        raise SystemExit("link failed:\n" + (r.stderr + r.stdout)[-4000:])
    return exe


def hook_file_check(work):
    """scripts/hooks/speed.txt's two HOS_NATIVE_DECOMP lines resolve (as lift.py resolves them) to f_8030ad90"""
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
    mine = sorted((h.addr, h.kind, h.arg) for h in hooks if h.arg in ("hos_oodle_before", "hos_oodle_after"))
    want = [(ROOT_FN, "AFTER", "hos_oodle_after"), (ROOT_FN, "BEFORE", "hos_oodle_before")]
    expect("scripts/hooks/speed.txt: hos_oodle_before / hos_oodle_after sit on f_%08x" % ROOT_FN, mine == want,
           "the file resolves to %s" % ", ".join("%#x %s %s" % h for h in mine))


def dcx_krak(romfs):
    """(unpacked size, path) of every DCX KRAK file under romfs"""
    out = []
    for d, _, fs in os.walk(romfs):
        for f in fs:
            p = os.path.join(d, f)
            with open(p, "rb") as h:
                hd = h.read(0x30)
            if hd[:4] == b"DCX\0" and hd[0x28:0x2c] == b"KRAK":
                out.append((struct.unpack(">I", hd[0x1c:0x20])[0], p))
    return sorted(out)


def run(exe, image, base, lst, ways, knob, capture=None, timeout=7200):
    e = {k: v for k, v in os.environ.items() if not k.upper().startswith("HOS_NATIVE_DECOMP")}
    if knob is not None:
        e["HOS_NATIVE_DECOMP"] = knob
    if capture:
        e["HOS_NATIVE_DECOMP_CAPTURE"] = capture
    r = subprocess.run([exe, image, str(base), lst, ways], cwd=os.path.dirname(exe), env=e, capture_output=True,
                       text=True, encoding="utf-8", errors="replace", timeout=timeout,
                       creationflags=subprocess.CREATE_NO_WINDOW)
    return r.returncode, r.stdout + r.stderr


def write_list(path, rows):
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("".join("%s %s\n" % r for r in rows))
    return path


def tally(text, way):
    m = re.search(r"^%s: (\d+) inputs, (\d+) calls, ([\d.]+) MB out; identical (\d+), different (\d+), lifted failed "
                  r"(\d+), skipped (\d+); lifted (\d+) ms \(([\d.]+) MB/s\), hooked (\d+) ms \(([\d.]+) MB/s\)" % way,
                  text, re.M)
    if not m:
        return None
    k = ("inputs", "calls", "mb", "same", "differ", "lifted_failed", "skipped", "lifted_ms", "lifted_mbs", "hooked_ms",
         "hooked_mbs")
    return dict(zip(k, (float(x) for x in m.groups())))


def show(text, limit=30):
    lines = [ln for ln in text.splitlines() if ln.strip()]
    for ln in lines[:limit]:
        print("   " + ln)
    if len(lines) > limit:
        print("   ... %d more lines" % (len(lines) - limit))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--work", default=env.WORK_DIR, help="a lift's work folder (sa\\gen, sa\\image)")
    p.add_argument("--romfs", default=os.path.join(env.GAME_DIR, "romfs"))
    p.add_argument("--sample", type=int, default=0, help="N files spread over the sizes (default: all)")
    p.add_argument("--calls", help="a HOS_NATIVE_DECOMP_CAPTURE folder of a game run, replayed too")
    p.add_argument("--keep", action="store_true", help="keep <work>\\native_decomp")
    args = p.parse_args()
    if not win_build.ooz_src():
        raise SystemExit("AG_OOZ_SRC does not hold ooz's kraken.cpp (scripts\\win_env.cmd sets this PC's)")
    gen = os.path.join(args.work, "sa", "gen")
    image_dir = os.path.join(args.work, "sa", "image")
    image = os.path.join(image_dir, "image.bin")
    base = json.load(open(os.path.join(image_dir, "image.json"), encoding="utf-8"))["base"]
    out = os.path.join(args.work, "native_decomp")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    try:
        hook_file_check(args.work)
        files = dcx_krak(args.romfs)
        if not files:
            raise SystemExit("no DCX KRAK files under %s" % args.romfs)
        chosen = files
        if args.sample and args.sample < len(files):
            step = (len(files) - 1) / max(1, args.sample - 1)
            chosen = [files[round(i * step)] for i in range(args.sample)]
        print("%d DCX KRAK files under the romfs (%.0f MB unpacked); testing %d (%.0f MB)" % (
            len(files), sum(s for s, _ in files) / 1048576, len(chosen), sum(s for s, _ in chosen) / 1048576))

        # the lifted set: f_8030ad90's direct calls, then every indirect target a run reaches (MISSING lines)
        fns = bodies(gen)
        have = set()
        unknown = closure(fns, ["f_%08x" % ROOT_FN], have)
        if unknown:
            raise SystemExit("no lifted body for %s in %s" % (", ".join(sorted(unknown)), gen))
        small = [files[0], files[len(files) // 2]] + [f for f in files if f[0] > 0x40000][:2]
        probe = write_list(os.path.join(out, "probe.txt"), [("dcx", f) for _, f in small])
        objs, exe = set(), None
        for rounds in range(12):
            exe = compile_all(out, gen, write_sources(out, fns, have), objs)
            code, text = run(exe, image, base, probe, "both", None)
            m = re.search(r"^MISSING (0x[0-9a-f]+)", text, re.M)
            if code != 3 or not m:
                break
            target = "f_%08x" % (int(m.group(1), 16) & 0xFFFFFFFFFFFFFF)
            if target not in fns:
                raise SystemExit("the lifted decoder calls %s, which the lift does not have" % target)
            print("the decoder calls %s indirectly: added with its callees" % target)
            closure(fns, [target], have)
        lines = sum(fns[f][1].count("\n") for f in have)
        print("lifted set: %d functions, %d lines of C (copied to %s)" % (len(have), lines, out))
        expect("probe run (knob unset) ends without a fault", code == 0 and "FAULT" not in text, "exit %d" % code)
        if code:
            show(text)
            raise SystemExit("stopped: the probe run failed")

        # 1. HOS_NATIVE_DECOMP=1 on every chosen file, both call shapes
        lst = write_list(os.path.join(out, "inputs.txt"), [("dcx", f) for _, f in chosen])
        code, text = run(exe, image, base, lst, "both", "1")
        print("== HOS_NATIVE_DECOMP=1, %d files" % len(chosen))
        show("\n".join(ln for ln in text.splitlines() if ln.startswith(("DIFF", "FAULT", "BAD", "whole", "step",
                                                                        "result", "log: decomp: native"))))
        w, s = tally(text, "whole"), tally(text, "step")
        expect("knob 1: every file identical in both call shapes", code == 0 and w and s and w["differ"] == 0 and
               s["differ"] == 0 and w["inputs"] == len(chosen), "exit %d" % code)
        expect("knob 1: the on line is logged once", text.count("decodes Kraken with ooz on the host") == 1)
        native_line = re.findall(r"^log: decomp: native: (\d+) calls.*; lifted: (.*)$", text, re.M)
        expect("knob 1: the hook took every call, declined none", bool(native_line) and native_line[-1][1] == "none" and
               w and s and int(native_line[-1][0]) == int(w["calls"] + s["calls"]),
               "last line: %s" % (native_line[-1:] or "none"))

        # 2. verify (the hook's own comparison) with a capture, on a sample; 3. those captures replayed
        calls = os.path.join(out, "calls")
        os.makedirs(calls)
        few = chosen[:: max(1, len(chosen) // 40)][:40]
        code, text = run(exe, image, base, write_list(os.path.join(out, "verify.txt"), [("dcx", f) for _, f in few]),
                         "both", "verify", capture=calls)
        print("== HOS_NATIVE_DECOMP=verify + HOS_NATIVE_DECOMP_CAPTURE, %d files" % len(few))
        show("\n".join(ln for ln in text.splitlines() if ln.startswith(("DIFF", "FAULT", "result", "log: decomp"))))
        v = re.findall(r"^log: decomp: verify: (\d+) calls.*identical (\d+), different (\d+), both failed (\d+); "
                       r"not compared: (.*)$", text, re.M)
        wv, sv = tally(text, "whole"), tally(text, "step")
        n_calls = int(wv["calls"] + sv["calls"]) if wv and sv else -1
        expect("verify: the hook compared every call and found them identical", code == 0 and bool(v) and
               int(v[-1][0]) == n_calls and int(v[-1][1]) == n_calls and v[-1][4] == "none",
               "last line: %s" % (v[-1:] or "none"))
        captured = sorted(glob.glob(os.path.join(calls, "call_*.ndc")))
        expect("verify: every call captured", len(captured) == n_calls, "%d files" % len(captured))
        replay = [("ndc", c) for c in captured]
        if args.calls:
            replay += [("ndc", c) for c in sorted(glob.glob(os.path.join(args.calls, "call_*.ndc")))]
        code, text = run(exe, image, base, write_list(os.path.join(out, "replay.txt"), replay), "whole", "1")
        print("== replay of %d captured calls, HOS_NATIVE_DECOMP=1" % len(replay))
        show("\n".join(ln for ln in text.splitlines() if ln.startswith(("DIFF", "FAULT", "BAD", "whole", "result"))))
        expect("replay: the lifted output matches each captured hash, the hook matches the lifted output",
               code == 0 and "captured hashes matched %d, not 0" % len(replay) in text, "exit %d" % code)

        # 4. off: unset, "0" and a wrong value leave every call to the lifted body and log nothing
        for knob in (None, "0", "yes"):
            code, text = run(exe, image, base, write_list(os.path.join(out, "off.txt"), [("dcx", f) for _, f in few[:8]]),
                             "both", knob)
            expect("knob %s: identical and silent" % knob, code == 0 and "log: decomp" not in text, "exit %d" % code)

        if w and s:
            print("== timings (one thread; the hooked way includes the copy into rawBuf)")
            for name, t in (("whole stream", w), ("256 KiB steps", s)):
                print("   %-14s lifted %8.0f ms %7.0f MB/s   hooked %8.0f ms %7.0f MB/s   %.1fx" % (
                    name, t["lifted_ms"], t["lifted_mbs"], t["hooked_ms"], t["hooked_mbs"],
                    t["lifted_ms"] / t["hooked_ms"] if t["hooked_ms"] else 0))
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("native decomp: %s" % ("all passed" if not fails else "%d FAILED" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
