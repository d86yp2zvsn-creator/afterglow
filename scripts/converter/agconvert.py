#!/usr/bin/env python3
"""Tester converter: makes the PC port on the tester's own PC from the tester's own game dump.

  agconvert.exe --game "<THE DUSKBLOODS NETWORK TEST VER folder>" --out <folder> [--jobs N] [--check-only]

Steps (each resumes after an interruption): check the dump (THE DUSKBLOODS NETWORK TEST, main build id
14925e87e1acd4d5, segment hashes) -> lift (scripts/lift.py) -> compile the lifted C with the bundled clang and the
bundle's own minimal headers -> link duskbloods_game.exe with the prebuilt host. Nothing derived from the game leaves
the output folder. The bundle (scripts/converter/make_bundle.py) holds the tool, clang, lld-link and the prebuilt host.
"""
import argparse
import concurrent.futures
import ctypes
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import time

# (the lifter's own imports, so a frozen agconvert.exe carries them: the lifter itself is read from the bundle's source)
import argparse as _a, bisect as _b, collections as _c, gc as _g, multiprocessing as _m, pathlib as _p, pickle as _k  # noqa
import re as _r, concurrent.futures.process as _cf  # noqa

GAME_BUILD = "14925e87e1acd4d5"          # main NSO build id, first 8 bytes: the Network Test our testers play
MODULES = ("main", "subsdk0", "sdk")     # what lift.py loads
STATE = "converter_state.json"
BELOW_NORMAL, NO_WINDOW = (0x4000, 0x08000000) if os.name == "nt" else (0, 0)
GB = 1 << 30
COMPILE_LINE = "[%3d/%3d] %3d%%  %s  (compiler memory %.1f GB)"   # (tools/launcher/src/convert.rs:66 scans the first 3)


class Refused(Exception):
    pass


def tool(man, b, name):
    """a bundled tool: names from manifest.json's tools (llvm-mingw's are clang.exe/clang, MSVC's clang.exe); an older
    MSVC manifest without them keeps its clang.exe, lld-link.exe, llvm-cxxfilt.exe"""
    t = man.get("tools", {}).get(name)
    if not t:
        t = {"lld": "lld-link", "cxxfilt": "llvm-cxxfilt"}.get(name, name) + man.get("tool_suffix", ".exe")
    return os.path.join(b, "bin", t)


def mingw(man):
    return man.get("toolchain") == "mingw"


def bundle_dir(arg):
    if arg:
        return os.path.abspath(arg)
    if getattr(sys, "frozen", False):   # (<converter folder>\agconvert\agconvert.exe)
        return os.path.dirname(os.path.dirname(os.path.abspath(sys.executable)))
    raise SystemExit("run from source: pass --bundle <the converter folder>")


def say(msg):
    print(msg, flush=True)


# ---- the dump ----------------------------------------------------------------------------------------------------

def find_base(game):
    """The folder holding exefs\\ and romfs\\: the Network Test folder, its base\\, or that folder itself"""
    game = os.path.abspath(game.strip().strip('"'))
    if os.path.isfile(game):
        ext = os.path.splitext(game)[1].lower()
        if ext in (".nsp", ".xci", ".nup", ".nca"):
            raise Refused("%s is a packed game file. This tool reads the unpacked game folder (the one holding "
                          "base\\exefs\\main and base\\romfs); unpacking a %s needs your own keys and is not done here."
                          % (game, ext))
        raise Refused("%s is a file, not the game folder." % game)
    for cand in (os.path.join(game, "base"), game):
        if os.path.isfile(os.path.join(cand, "exefs", "main")):
            return cand
    raise Refused("No game found in %s: expected the folder \"THE DUSKBLOODS NETWORK TEST VER\" (with "
                  "base\\exefs\\main and base\\romfs)." % game)


def nso_header(path):
    with open(path, "rb") as f:
        head = f.read(0x100)
    if len(head) < 0x100 or head[:4] != b"NSO0":
        raise Refused("%s is not a Switch executable (NSO)." % path)
    return head


def check_segments(path, head):
    """The dump is intact: each segment, unpacked, has the SHA-256 the file's own header names"""
    import lz4.block
    flags = struct.unpack_from("<I", head, 0xC)[0]
    with open(path, "rb") as f:
        raw = f.read()
    for i in range(3):
        foff, _, size = struct.unpack_from("<III", head, 0x10 + 0x10 * i)
        csize = struct.unpack_from("<I", head, 0x60 + 4 * i)[0]
        data = raw[foff:foff + csize]
        if flags & (1 << i):
            data = lz4.block.decompress(data, uncompressed_size=size)
        if flags & (8 << i) and hashlib.sha256(data).digest() != head[0xA0 + 0x20 * i:0xC0 + 0x20 * i]:
            raise Refused("%s is damaged (segment %d does not match its hash): dump the game again." % (path, i))


def check_dump(game):
    base = find_base(game)
    exefs, romfs = os.path.join(base, "exefs"), os.path.join(base, "romfs")
    ids = {}
    for m in MODULES:
        p = os.path.join(exefs, m)
        if not os.path.isfile(p):
            raise Refused("%s is missing: the dump is incomplete." % p)
        ids[m] = nso_header(p)[0x40:0x60].rstrip(b"\0").hex()
    if not ids["main"].startswith(GAME_BUILD):
        raise Refused("This is not the supported game version: main has build id %s, this tool needs %s "
                      "(THE DUSKBLOODS NETWORK TEST, the version the beta plays). Nothing was changed."
                      % (ids["main"][:16] or "(none)", GAME_BUILD))
    if not os.path.isdir(romfs) or not os.listdir(romfs):
        raise Refused("%s is missing or empty: the dump is incomplete." % romfs)
    for m in MODULES:
        p = os.path.join(exefs, m)
        check_segments(p, nso_header(p))
    return {"base": base, "exefs": exefs, "romfs": romfs, "build_ids": ids}


# ---- processor level -----------------------------------------------------------------------------------------------

V3 = ("avx", "avx2", "bmi", "bmi2", "fma", "f16c", "lzcnt", "movbe")   # x86-64-v3 beyond v2
V2 = ("cx16", "popcnt", "sse4.2", "ssse3")


def cpu_features(b, man):
    """the features clang sees on this PC (-march=native, OS support for AVX included); nothing is compiled"""
    target = "--target=x86_64-w64-mingw32" if mingw(man) else "--target=x86_64-pc-windows-msvc"
    r = subprocess.run([tool(man, b, "clang"), target, "-march=native", "-###", "-x", "c", "-c", os.devnull,
                        "-o", os.devnull],
                       capture_output=True, text=True, errors="replace", creationflags=NO_WINDOW)
    return {w.strip('"')[1:] for w in r.stderr.split() if w.strip('"').startswith("+")}


def chunk_flags(man, march):
    """the chunk flags for a level: v2 = x86-64-v2 without FMA (the lifter's FP helpers then take their exact bodies)"""
    flags = list(man["flags"]["chunk"])
    if march == "v2":
        flags = [("-march=x86-64-v2" if f == "-march=x86-64-v3" else f) for f in flags if f != "-mfma"]
    return flags


def check_cpu(b, man, march):
    have = cpu_features(b, man)
    lack2 = [f for f in V2 if f not in have]
    if lack2:
        raise Refused("This processor lacks %s, which every build needs." % ", ".join(lack2))
    lack3 = [f for f in V3 if f not in have]
    if march == "v3" and lack3:
        raise Refused("This processor lacks %s, which the default build uses. Start again with --march v2: a build "
                      "for this processor with the same results, slower." % ", ".join(lack3))
    return "v3" if not lack3 else "v2"


# ---- state and resources -----------------------------------------------------------------------------------------

def load_state(out):
    try:
        with open(os.path.join(out, STATE), encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def save_state(out, st):
    tmp = os.path.join(out, STATE + ".tmp")
    try:
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(st, f, indent=1)
        os.replace(tmp, os.path.join(out, STATE))
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise


class _Mem(ctypes.Structure):
    _fields_ = [("cb", ctypes.c_ulong), ("faults", ctypes.c_ulong)] + [(n, ctypes.c_size_t) for n in (
        "peak_ws", "ws", "qpp", "qp", "qnpp", "qnp", "commit", "peak_commit")]


def peak_mem(handle=None):
    """(peak working set, peak commit) in bytes of a process (default: this one)"""
    if os.name != "nt":   # (a cross build's smoke test of the converter on this PC)
        return 0, 0
    m = _Mem()
    m.cb = ctypes.sizeof(m)
    k = ctypes.windll.kernel32
    h = handle if handle is not None else k.GetCurrentProcess()
    if not k.K32GetProcessMemoryInfo(ctypes.c_void_p(int(h)), ctypes.byref(m), m.cb):
        return 0, 0
    return m.peak_ws, m.peak_commit


class _MemStatus(ctypes.Structure):
    _fields_ = [("length", ctypes.c_ulong), ("load", ctypes.c_ulong)] + [(n, ctypes.c_ulonglong) for n in (
        "phys", "avail_phys", "page", "avail_page", "virt", "avail_virt", "avail_ext")]


def memory():
    if os.name != "nt":
        return 0, 0
    m = _MemStatus()
    m.length = ctypes.sizeof(m)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
    return m.phys, m.avail_phys


def default_jobs(per_job_gb):
    _, avail = memory()
    return max(1, min((os.cpu_count() or 2) - 1, int(avail / GB * 0.8 / per_job_gb)))


def dir_size(path):
    total = 0
    for d, _, files in os.walk(path):
        for f in files:
            try:
                total += os.path.getsize(os.path.join(d, f))
            except OSError:
                pass
    return total


# ---- lift ---------------------------------------------------------------------------------------------------------

def lift(b, man, dump, out, st):
    sig = {"lift": man["lift_sig"], "main": dump["build_ids"]["main"]}
    gen = os.path.join(out, "sa", "gen")
    image = os.path.join(out, "sa", "image", "image.bin")
    if st.get("lift") == sig and os.path.isfile(image) and any(f.startswith("code_") for f in os.listdir(gen)):
        say("Lift: already done for this game and this converter, kept.")
        return
    try:   # (always a fresh discovery: lift.py's cached path skipped the setjmp owners before H5's fix)
        os.remove(os.path.join(out, "discovered_funcs.pkl"))
    except OSError:
        pass
    st.pop("lift", None)
    st["lift_sig_seen"] = man["lift_sig"]
    save_state(out, st)
    say("Lift: turning the game's code into C (the first step reads all three game modules) ...")
    src = os.path.join(b, "src")
    sys.path[:0] = [os.path.join(src, "scripts")]
    import lift as lift_py   # (scripts/lift.py from the bundle's source)
    argv = sys.argv
    sys.argv = ["lift.py", "--exefs", dump["exefs"], "--work", out, "--host", os.path.join(src, "host")]
    try:
        lift_py.main()
    finally:
        sys.argv = argv
    import overload_check   # (every host HLE the lift should have hooked, hooked: build.py's own check)
    if not overload_check.check(os.path.join(src, "host"), out):
        raise SystemExit("Lift: the hook check failed (see above); tell the organiser.")
    st["lift"] = sig
    st["lift_peak"] = peak_mem()
    save_state(out, st)


# ---- compile -------------------------------------------------------------------------------------------------------

def converter_progress(b, out, jobs=0):
    """converter_progress.json, the JSON build.py's --progress-json writes, when the plan is not known yet"""
    sys.path[:0] = [os.path.join(b, "src", "scripts")]
    import progress   # (the bundle's own source, like build_py below: a frozen agconvert.exe carries no copy)
    return progress.Compile(0, 0, target=os.path.join(out, "duskbloods_game.exe"), jobs=jobs,
                            path=os.path.join(out, "converter_progress.json"))


def compile_all(b, man, out, jobs, st, march="v3", prog=None):
    sys.path[:0] = [os.path.join(b, "src", "scripts")]
    import build as build_py   # (needs_build: the same up-to-date rule as build.py)
    gen = os.path.join(out, "sa", "gen")
    obj_dir = os.path.join(out, "sa", "build", man["obj_subdir"])
    os.makedirs(obj_dir, exist_ok=True)
    clang = tool(man, b, "clang")
    # (MSVC: no system headers with the MSVC target, so the bundle's sysinc; mingw: the UCRT/mingw headers of the bundle)
    sysinc = [] if mingw(man) else ["-nostdlibinc", "-isystem", os.path.join(b, "sysinc")]
    sysroot = os.path.join(b, "sysroot")
    flags_now = {"chunk": chunk_flags(man, march), "gen": man["flags"]["gen"]}
    force = bool(st.get("flags")) and st.get("flags") != flags_now   # (other flags than last time: every object again)
    jobs_list = []
    chunks = sorted((f for f in os.listdir(gen) if f.startswith("code_") and f.endswith(".c")),
                    key=lambda f: -os.path.getsize(os.path.join(gen, f)))   # (biggest first: the shortest tail)
    for f in chunks:
        jobs_list.append((f, flags_now["chunk"]))
    for f in man["gen_game"]:
        if os.path.exists(os.path.join(gen, f)):
            jobs_list.append((f, man["flags"]["gen"]))
    todo = []
    for f, flags in jobs_list:
        s = os.path.join(gen, f)
        o = os.path.join(obj_dir, os.path.splitext(f)[0] + ".o")
        cmd = [clang] + [x.replace("{gen}", gen).replace("{sysroot}", sysroot) for x in flags] + sysinc + \
              ["-MD", "-MF", o + ".d", "-c", s, "-o", o]
        if build_py.needs_build(s, o, force):
            todo.append((f, s, o, cmd))
    st["flags"] = flags_now
    save_state(out, st)
    total_bytes = sum(os.path.getsize(t[1]) for t in todo) or 1
    prog = converter_progress(b, out, jobs) if prog is None else prog
    prog.plan(len(todo), total_bytes)   # (also with nothing due: the JSON must still reach the link)
    say("Compile: %d files to compile, %d already done, %d at a time." % (len(todo), len(jobs_list) - len(todo), jobs))
    done_bytes, peak = 0, st.get("compile_peak_ws", 0)

    def one(item):
        f, s, o, cmd = item
        try:
            os.remove(o + ".d")
        except OSError:
            pass
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace",
                             creationflags=BELOW_NORMAL | NO_WINDOW)
        text, _ = p.communicate()
        ws = peak_mem(getattr(p, "_handle", None))[0]
        return f, s, p.returncode, text, ws

    n = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for f, s, rc, text, ws in _as_done(ex, one, todo):
            n += 1
            if rc != 0:
                say(text)
                raise SystemExit("Compile: %s failed. Start again to retry; if it fails again, tell the organiser." % f)
            size = os.path.getsize(s)
            done_bytes += size
            peak = max(peak, ws)
            prog.add(size)   # (the bar itself stays on stdout: every say() line is byte-identical)
            say(COMPILE_LINE % (n, len(todo), done_bytes * 100 // total_bytes, f, ws / GB))
    st["compile_peak_ws"] = peak
    save_state(out, st)
    return obj_dir, [os.path.join(obj_dir, os.path.splitext(f)[0] + ".o") for f, _ in jobs_list]


def _as_done(ex, fn, items):
    futs = [ex.submit(fn, it) for it in items]
    for fut in concurrent.futures.as_completed(futs):
        yield fut.result()


# ---- link ----------------------------------------------------------------------------------------------------------

MINGW_DIRS = ("sysroot/lib", "x86_64-w64-mingw32/lib")   # (after -L and clang's own library path)


def mingw_link_cmd(b, man, out, objs, pre, rsp, exe):
    """--mingw: clang++ (the C++ host objects take operator new[] from libc++), lld, libc++ and libunwind inside the
    exe, pthread static, then the Windows libraries of the bundle's sysroot: the same link as scripts/build.py's"""
    with open(rsp, "w") as f:   # (clang's GNU response-file quoting reads backslashes as escapes: forward slashes)
        f.write("\n".join('"%s"' % o.replace("\\", "/") for o in objs + pre) + "\n")
    cmd = ([tool(man, b, "clang++"), "--target=x86_64-w64-mingw32", "-mcx16", "-fuse-ld=lld",
            "-static-libstdc++", "-static-libgcc", "@" + rsp,
            "-L" + os.path.join(b, "sysroot", "lib")] + man["link_libs"] +
           ["-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic"] + man["link_syslibs"] + man["link_flags"] + ["-o", exe])
    return cmd


def mingw_libs_used(b, man):
    """the library files the --mingw link names: each -l (and the static pthread) resolved in the bundle (sysroot/lib,
    then the mingw target's)"""
    dirs = [os.path.join(b, d) for d in MINGW_DIRS]
    libs = list(man["link_libs"]) + ["-lpthread"] + list(man["link_syslibs"])
    used = []
    for l in libs:
        name = l[2:]
        # the link wraps -lpthread in -Bstatic, so it picks libpthread.a, never the import library
        cands = ("lib%s.a",) if l == "-lpthread" else ("lib%s.dll.a", "lib%s.a")
        found = None
        for d in dirs:
            for cand in cands:
                cand = cand % name
                if os.path.isfile(os.path.join(d, cand)):
                    found = os.path.join(d, cand)
                    break
            if found:
                break
        used.append(os.path.relpath(found, b).replace(os.sep, "/") if found else "UNRESOLVED " + l)
    return used   # (in link order)


def link(b, man, out, objs, prog=None):
    exe = os.path.join(out, "duskbloods_game.exe")
    tmp = os.path.join(out, "duskbloods_game.new.exe")
    pre = [os.path.join(b, "prebuilt", "obj", o) for o in man["prebuilt_objs"]]
    rsp = os.path.join(out, "sa", "build", "converter_objs.rsp")
    if mingw(man):
        cmd = mingw_link_cmd(b, man, out, objs, pre, rsp, tmp)
        env = dict(os.environ, LIB="", LIBPATH="")
    else:
        with open(rsp, "w") as f:
            f.write("\n".join('"%s"' % o for o in objs + pre) + "\n")
        libs = [os.path.join(b, "prebuilt", "lib", l) for l in man["libs"]] + [l + ".lib" for l in man["system_libs"]]
        libpath = ["-libpath:" + os.path.join(b, "lib", "clang", man["clang_major"], "lib", "windows")]
        libpath += ["-libpath:" + os.path.join(b, p) for p in man["sysroot_libpaths"]]
        cmd = ([tool(man, b, "lld"), "-out:" + tmp, "-defaultlib:libcmt", "-defaultlib:oldnames",
                "-nologo", "@" + rsp] + libs + man["link_flags"] + libpath + ["/verbose"])
        env = dict(os.environ, LIB="", LIBPATH="")   # (only the bundle's folders)
    log = os.path.join(out, "converter_link.log")
    say("Link: %d objects ..." % (len(objs) + len(pre)))
    if prog is not None:
        prog.linking()   # (the link takes minutes: finished stays false until it succeeded)
    with open(log, "w", errors="replace") as lf:
        rc = subprocess.run(cmd, stdout=lf, stderr=subprocess.STDOUT, creationflags=NO_WINDOW, env=env).returncode
    if rc != 0 or not os.path.isfile(tmp):
        tail = open(log, errors="replace").read().splitlines()
        tail = [l for l in tail if "error" in l.lower()][:20]
        raise SystemExit("*** LINK FAILED ***\n" + "\n".join(tail) + "\n(the full log: %s)" % log)
    os.replace(tmp, exe)
    if mingw(man):   # (lld-link /verbose names the loaded libraries; the mingw link names them by -l: resolved here)
        used = mingw_libs_used(b, man)
    else:
        used = sorted({l.split("Loaded ", 1)[1].split("(", 1)[0] for l in open(log, errors="replace")
                       if "Loaded " in l and "(" in l})
    with open(os.path.join(out, "converter_libs_used.txt"), "w") as f:
        f.write("\n".join(used) + "\n")
    for r in man["runtime"]:   # (the renderer and SDL3 beside the game)
        s, d = os.path.join(b, "prebuilt", "runtime", r), os.path.join(out, r)
        if not os.path.exists(d) or os.path.getmtime(d) < os.path.getmtime(s) or os.path.getsize(d) != os.path.getsize(s):
            shutil.copy2(s, d)
    say("Successfully linked %s (%.1f MB)" % (exe, os.path.getsize(exe) / (1 << 20)))
    if prog is not None:
        prog.finish()
    return exe


def write_play(out, dump, user):
    play = os.path.join(out, "Play Duskbloods PC.cmd")
    lines = ["@echo off", "setlocal", 'cd /d "%~dp0"', 'if not exist "USER" mkdir "USER"',
             '"%~dp0duskbloods_game.exe" "%~dp0sa\\image\\image.bin" --romfs "ROMFS" --user "USER"']
    with open(play, "w", newline="\r\n") as f:
        f.write("\n".join(l.replace("USER", user).replace("ROMFS", dump["romfs"]) for l in lines) + "\n")
    return play


def selftest(b, man):
    """Every module the lift and the build import, a64emit.dll and lz4 loaded, the tools there: no game needed"""
    src = os.path.join(b, "src")
    sys.path[:0] = [os.path.join(src, "scripts")]
    import env
    sys.path[:0] = env.LIFTER_PATHS
    import importlib
    for m in ("lift", "build", "overload_check", "kit", "nso2", "nso", "insn", "lift_fixes", "nx_image", "a64_lift",
              "a64emit", "a64_rtgen", "rtgen", "standalone", "chunks", "lz4.block"):
        importlib.import_module(m)
    import a64emit
    texts, _ = a64emit.translate([(0x1000, 0xd503201f)])   # (NOP)
    needed = list(man.get("tools", {}).values()) or ["clang.exe", "lld-link.exe", "llvm-cxxfilt.exe"]
    for t in needed + ["lz4.dll"]:
        if not os.path.isfile(os.path.join(b, "bin", t)):
            raise SystemExit("selftest: bin\\%s missing" % t)
    say("selftest: lifter modules, a64emit (%d bytes of C for a NOP), lz4 and the tools: OK" % len(texts[0]))
    return 0


# ---- main ----------------------------------------------------------------------------------------------------------

def main():
    p = argparse.ArgumentParser(description="Make the Duskbloods PC port from your own game dump")
    p.add_argument("--game", help='the "THE DUSKBLOODS NETWORK TEST VER" folder')
    p.add_argument("--selftest", action="store_true", help="load the lifter and its native pieces, no game needed")
    p.add_argument("--out", help="output folder (default: game\\ beside the converter folder)")
    p.add_argument("--bundle", help="the converter folder (default: where agconvert.exe is)")
    p.add_argument("--jobs", type=int, default=0, help="compiles at a time (default: from free memory)")
    p.add_argument("--check-only", action="store_true", help="only check the game dump")
    p.add_argument("--play-cmd", action="store_true", help="write 'Play Duskbloods PC.cmd' into the output folder")
    p.add_argument("--user", help="the saves folder for that .cmd (default: user beside the converter folder)")
    p.add_argument("--march", choices=("v3", "v2"), default="v3",
                   help="processor level of the game code: v3 (default, AVX2 / BMI2 / FMA) or v2 (older processors)")
    a = p.parse_args()
    sys.dont_write_bytecode = True   # (no __pycache__ in the bundle's source)
    b = bundle_dir(a.bundle)
    with open(os.path.join(b, "manifest.json"), encoding="utf-8") as f:
        man = json.load(f)
    os.environ["PATH"] = os.path.join(b, "bin") + os.pathsep + os.environ.get("PATH", "")
    os.environ["A64_LZ4_DLL"] = os.path.join(b, "bin", "lz4.dll")
    try:
        import lz4.block  # noqa: F401
    except ImportError:
        sys.path.insert(0, os.path.join(b, "src", "scripts", "win"))   # (scripts/win/lz4: the bundle's lz4.dll)
    if a.selftest:
        return selftest(b, man)
    if not a.game:
        p.error("--game is needed")
    try:
        dump = check_dump(a.game)
    except Refused as e:
        say("REFUSED: " + str(e))
        return 2
    say("Game: %s (main build %s, checked)" % (dump["base"], dump["build_ids"]["main"][:16]))
    try:
        level = check_cpu(b, man, a.march)
    except Refused as e:
        say("REFUSED: " + str(e))
        return 2
    say("Processor: x86-64-%s; building for x86-64-%s." % (level, a.march))
    if a.check_only:
        return 0
    out = os.path.abspath(a.out or os.path.join(os.path.dirname(b), "game"))
    os.makedirs(out, exist_ok=True)
    st = load_state(out)
    need = man.get("disk_need_gb", 4) * GB - (dir_size(os.path.join(out, "sa")) if os.path.isdir(os.path.join(out, "sa")) else 0)
    free = shutil.disk_usage(out).free
    if free < need:
        say("REFUSED: %s has %.1f GB free; the conversion needs %.1f GB more." % (out, free / GB, need / GB))
        return 3
    t = {}
    t0 = time.time()
    lift(b, man, dump, out, st)
    t["lift"] = time.time() - t0
    jobs = a.jobs or default_jobs(man.get("gb_per_job", 3.5))
    prog = converter_progress(b, out, jobs)   # (converter_progress.json: the compile's count, then the link's step)
    t0 = time.time()
    _, objs = compile_all(b, man, out, jobs, st, a.march, prog)
    t["compile"] = time.time() - t0
    t0 = time.time()
    exe = link(b, man, out, objs, prog)
    t["link"] = time.time() - t0
    st["done"] = {"exe": exe, "main": dump["build_ids"]["main"], "converter": man["version"]}
    st["steps_s"] = t
    st["out_bytes"] = dir_size(out)
    save_state(out, st)
    if a.play_cmd:
        user = os.path.abspath(a.user or os.path.join(os.path.dirname(b), "user"))
        say("Start the game with: " + write_play(out, dump, user))
    say("Done. Lift memory peak %.1f GB, compiler memory peak %.1f GB, output folder %.1f GB."
        % (st.get("lift_peak", [0])[0] / GB, st.get("compile_peak_ws", 0) / GB, st["out_bytes"] / GB))
    return 0


if __name__ == "__main__":
    sys.exit(main())
