#!/usr/bin/env python3
"""Packs the tester converter (agconvert) into a folder: the frozen tool, clang + lld-link, the prebuilt host, our source.

  scripts\\converter\\make_bundle.cmd --out <bundle folder> --deps <work dir>\\deps --runtime-from <folder>
                                     [--launcher-from <work dir>\\launcher]

Reads no game file: the host objects are compiled here against the lifter's game-independent runtime headers
(rtgen / a64_rtgen output), with build.py's own flags (taken from `build.py --dry-run`). --runtime-from names the
folder holding the built SDL3.dll and afterglow_vk.dll; --deps the work dir's deps (opus.lib). --sysroot-msvc copies
the MSVC / Windows SDK libraries the static link needs: a local prototype only, never to be handed out (see
notes/afterglow/TESTER_CONVERTER.md). --launcher-from names the folder build_launcher.cmd wrote ("Duskbloods PC.exe",
the window, and "Collect my logs.cmd"): they go at the bundle's top, beside Convert.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path[:0] = [os.path.join(REPO, "scripts")]
GEN_GAME = ["a64_table.c", "a64_hooks.c", "a64_stubs.c", "hos_image.c", "nvn2_exports.c"]   # (made from the game)
GEN_RUNTIME = {"a64.h", "a64_rt.c", "a64_suyu.h", "a64_suyu.c", "a64_fpx.h"}   # (made from the lifter alone)
LAUNCHER_FILES = ("Duskbloods PC.exe", "Collect my logs.cmd")   # (tools\launcher\build_launcher.cmd's %WORK_DIR%\launcher)
BELOW_NORMAL, NO_WINDOW = 0x4000, 0x08000000


def run(cmd, **kw):
    print(" ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def place(src, dst, link=True):
    """hard link (same disk, no copy: tools and libraries) or copy (our own files, which change in the worktree)"""
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.exists(dst):
        os.remove(dst)
    try:
        if not link:
            raise OSError
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def place_tree(src, dst, keep=lambda rel: True, link=True):
    n = 0
    for d, dirs, files in os.walk(src):
        dirs[:] = [x for x in dirs if x != "__pycache__"]
        for f in files:
            rel = os.path.relpath(os.path.join(d, f), src)
            if keep(rel):
                place(os.path.join(d, f), os.path.join(dst, rel), link)
                n += 1
    return n


def place_launcher(root, src):
    """the bundle's top: the launcher (the window) and the .cmd that runs it for "Collect my logs" """
    for f in LAUNCHER_FILES:
        if not os.path.isfile(os.path.join(src, f)):
            raise SystemExit("launcher: %s has no %s (tools\\launcher\\build_launcher.cmd makes it)" % (src, f))
    for f in LAUNCHER_FILES:
        place(os.path.join(src, f), os.path.join(root, f), link=False)   # (a copy: a rebuild must not change the bundle)
    print("launcher: %s at the bundle's top (%s)" % (", ".join(LAUNCHER_FILES), src))


def sha_files(paths):
    h = hashlib.sha256()
    for p in sorted(paths):
        h.update(os.path.relpath(p, REPO).replace(os.sep, "/").encode() + b"\0")
        with open(p, "rb") as f:
            h.update(f.read())
    return h.hexdigest()


def files_under(*rels, exts=(".py", ".c", ".h", ".cpp", ".txt")):
    out = []
    for rel in rels:
        for d, dirs, files in os.walk(os.path.join(REPO, rel)):
            dirs[:] = [x for x in dirs if x != "__pycache__"]
            out += [os.path.join(d, f) for f in files if f.endswith(exts)]
    return out


def runtime_gen(scratch):
    """sa\\gen with only the lifter's runtime files, and an empty chunk so the dry run shows the chunk command"""
    import env
    sys.path[:0] = env.LIFTER_PATHS
    import a64_rtgen, rtgen, a64_lift
    gen = os.path.join(scratch, "sa", "gen")
    if os.path.isdir(gen):
        shutil.rmtree(gen)
    os.makedirs(gen)
    rtgen.write(gen)
    a64_rtgen.write(gen)
    with open(os.path.join(gen, "a64_fpx.h"), "w", newline="\n") as f:   # (the lift adds a helper per FP shape it meets;
        f.write(a64_lift.fpx_header(set()))                              # the host uses none of them)
        if a64_lift.local_flags():
            f.write(a64_lift.FCMPK_HEADER)
    made = set(os.listdir(gen))
    if made != GEN_RUNTIME:
        raise SystemExit("runtime gen: expected %s, the generators wrote %s" % (sorted(GEN_RUNTIME), sorted(made)))
    open(os.path.join(gen, "code_000.c"), "w").close()
    return gen


def dry_run(scratch, deps):
    link = os.path.join(scratch, "deps")
    if not os.path.lexists(link):
        subprocess.run(["cmd", "/c", "mklink", "/J", link, deps], check=True, stdout=subprocess.DEVNULL,
                       creationflags=NO_WINDOW)
    r = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "build.py"), "--dry-run", "--work", scratch],
                       capture_output=True, text=True, check=True)
    lines = r.stdout.splitlines()
    head = next(l for l in lines if l.startswith("Dry run"))
    obj_dir = head.split("obj_dir=", 1)[1].strip()
    cmds = [l.split() for l in lines if l.startswith("clang ")]
    return obj_dir, cmds


def flags_of(cmd, gen):
    i = cmd.index("-MD")
    return [("-I{gen}" if t == "-I" + gen else t) for t in cmd[1:i]]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--out", required=True, help="bundle folder (made or refreshed)")
    p.add_argument("--deps", required=True, help="a work dir's deps folder (opus)")
    p.add_argument("--runtime-from", required=True, help="folder with the built SDL3.dll and afterglow_vk.dll")
    p.add_argument("--launcher-from", help="folder with the built Duskbloods PC.exe and Collect my logs.cmd")
    p.add_argument("--sysroot-msvc", action="store_true", help="copy the MSVC / SDK libraries (local prototype only)")
    p.add_argument("--jobs", type=int, default=2)
    a = p.parse_args()
    root = os.path.abspath(a.out)
    conv = os.path.join(root, "converter")
    scratch = os.path.join(root, "_make")
    os.makedirs(conv, exist_ok=True)
    os.makedirs(scratch, exist_ok=True)
    import win_build
    llvm = os.path.dirname(os.path.dirname(shutil.which("clang")))
    major = sorted(os.listdir(os.path.join(llvm, "lib", "clang")))[-1]
    man = {"game_build": "14925e87e1acd4d5", "gen_game": GEN_GAME, "clang_major": major,
           "system_libs": win_build.SYSTEM_LIBS, "link_flags": ["/SUBSYSTEM:CONSOLE", "/STACK:0x800000"],
           "runtime": ["SDL3.dll", "afterglow_vk.dll"], "gb_per_job": 3.5, "disk_need_gb": 4}
    r = subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"], capture_output=True, text=True)
    dirty = subprocess.run(["git", "-C", REPO, "status", "--porcelain", "--untracked-files=no"], capture_output=True,
                           text=True).stdout.strip()
    man["version"] = r.stdout.strip() + ("+changes" if dirty else "")

    # 1. flags and host objects: build.py's dry run over a runtime-only gen
    gen = runtime_gen(scratch)
    obj_dir, cmds = dry_run(scratch, os.path.abspath(a.deps))
    man["obj_subdir"] = os.path.basename(obj_dir)
    chunk = next(c for c in cmds if c[c.index("-c") + 1].endswith("code_000.c"))
    genh = next(c for c in cmds if c[c.index("-c") + 1].endswith("a64_rt.c"))
    man["flags"] = {"chunk": flags_of(chunk, gen), "gen": flags_of(genh, gen)}
    pre_obj = os.path.join(conv, "prebuilt", "obj")
    os.makedirs(pre_obj, exist_ok=True)
    host = []
    for c in cmds:
        src = c[c.index("-c") + 1]
        if src.endswith("code_000.c"):
            continue
        o = os.path.join(pre_obj, os.path.basename(c[c.index("-o") + 1]))
        c = c[:c.index("-MD")] + ["-c", src, "-o", o]
        host.append(c)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for c, res in zip(host, ex.map(lambda c: subprocess.run(c, capture_output=True, text=True,
                                                                  creationflags=BELOW_NORMAL | NO_WINDOW), host)):
            if res.returncode:
                raise SystemExit("compile failed: %s\n%s" % (" ".join(c), res.stderr))
    man["prebuilt_objs"] = sorted(os.path.basename(c[-1]) for c in host)
    print("host and runtime objects: %d" % len(host))

    # 2. libraries the link names (FFmpeg, OpenSSL, opus; compiler-rt goes with clang below)
    _, libs = win_build.deps(scratch, make=False)
    man["libs"] = []
    for l in libs:
        if "clang_rt.builtins" in l:
            continue
        place(l, os.path.join(conv, "prebuilt", "lib", os.path.basename(l)))
        man["libs"].append(os.path.basename(l))
    man["libs"].append("clang_rt.builtins-x86_64.lib")
    for f in man["runtime"]:
        place(os.path.join(a.runtime_from, f), os.path.join(conv, "prebuilt", "runtime", f))

    # 3. tools: clang, lld-link, llvm-cxxfilt, clang's own headers and compiler-rt builtins; lz4.dll from lz4's source
    for t in ("clang.exe", "lld-link.exe", "llvm-cxxfilt.exe"):
        place(os.path.join(llvm, "bin", t), os.path.join(conv, "bin", t))
    res = os.path.join(llvm, "lib", "clang", major)
    place_tree(os.path.join(res, "include"), os.path.join(conv, "lib", "clang", major, "include"))
    place(os.path.join(res, "lib", "windows", "clang_rt.builtins-x86_64.lib"),
          os.path.join(conv, "lib", "clang", major, "lib", "windows", "clang_rt.builtins-x86_64.lib"))
    lz4 = os.path.join(os.environ["AG_LZ4_SRC"], "lib", "lz4.c")
    run(["clang", "--target=x86_64-pc-windows-msvc", "-O2", "-shared", "-fuse-ld=lld", "-DLZ4_DLL_EXPORT=1", lz4,
         "-o", os.path.join(conv, "bin", "lz4.dll")])
    for f in ("lz4.lib", "lz4.exp"):
        try:
            os.remove(os.path.join(conv, "bin", f))
        except OSError:
            pass
    place_tree(os.path.join(HERE, "sysinc"), os.path.join(conv, "sysinc"), link=False)

    # 4. our source: what the lift reads (scripts, lifter, a64-kit, host), a64emit.dll built here, and the whole tree
    #    as a zip (the GPL's corresponding source of everything prebuilt)
    sys.path[:0] = [os.path.join(REPO, "third_party", "a64-kit", "lift")]
    import build_emit
    dll = build_emit.build()
    src = os.path.join(conv, "src")
    if os.path.isdir(src):
        shutil.rmtree(src)
    for rel in ("scripts", "lifter", os.path.join("third_party", "a64-kit"), "host"):
        place_tree(os.path.join(REPO, rel), os.path.join(src, rel),
                   keep=lambda r: not r.endswith((".exe", ".lib", ".exp", ".pyc", ".dll", ".sha1")), link=False)
    for f in ("LICENSE", "THIRD_PARTY_NOTICES.md", "README.md"):
        place(os.path.join(REPO, f), os.path.join(src, f), link=False)
    place(dll, os.path.join(src, "third_party", "a64-kit", "lift", os.path.basename(dll)), link=False)
    place(dll + ".sha1", os.path.join(src, "third_party", "a64-kit", "lift", os.path.basename(dll) + ".sha1"), link=False)
    shutil.rmtree(os.path.join(root, "source"), ignore_errors=True)   # (one zip: the source of this bundle only)
    os.makedirs(os.path.join(root, "source"))
    zipf = os.path.join(root, "source", "afterglow-%s.zip" % man["version"].replace("+", "-"))
    run(["git", "-C", REPO, "archive", "--format=zip", "-o", zipf, "HEAD"])
    if man["version"].endswith("+changes"):   # (the zip holds HEAD, not the uncommitted changes the bundle was built from)
        print("bundle: WARNING uncommitted changes: the source zip does not match this bundle; never hand it out")
    lifter_files = (files_under("lifter", os.path.join("third_party", "a64-kit"), "host") +
                    [os.path.join(REPO, "scripts", f) for f in ("lift.py", "env.py", "overload_check.py")])
    man["lift_sig"] = sha_files(lifter_files)

    # 5. (prototype only) the MSVC C runtime and Windows SDK libraries of this PC, for the static link
    man["sysroot_libpaths"] = []
    if a.sysroot_msvc:
        for i, d in enumerate(x for x in os.environ["LIB"].split(";") if x):
            name = ("msvc", "ucrt", "um")[i] if i < 3 else "lib%d" % i
            n = place_tree(d, os.path.join(conv, "sysroot", name),
                           keep=lambda r: os.sep not in r and r.lower().endswith(".lib"))
            man["sysroot_libpaths"].append(os.path.join("sysroot", name))
            print("sysroot %s: %d libraries from %s" % (name, n, d))

    # 6. the tool itself, frozen (PyInstaller, one folder)
    pyi = os.path.join(scratch, "pyi")
    with open(os.path.join(root, "pyinstaller.log"), "w") as log:
        run([sys.executable, "-m", "PyInstaller", "--noconfirm", "--onedir", "--console", "--name", "agconvert",
             "--distpath", conv, "--workpath", pyi, "--specpath", pyi, os.path.join(HERE, "agconvert.py")],
            stdout=log, stderr=subprocess.STDOUT)
    with open(os.path.join(conv, "manifest.json"), "w", encoding="utf-8") as f:
        json.dump(man, f, indent=1)
    with open(os.path.join(HERE, "Convert.cmd"), encoding="utf-8") as f:   # (CRLF: cmd.exe's labels need it)
        text = f.read().replace("\r\n", "\n")
    with open(os.path.join(root, "Convert Duskbloods (your own game).cmd"), "w", newline="\r\n") as f:
        f.write(text)
    if a.launcher_from:   # (beside Convert: the window, and the .cmd that runs it for "Collect my logs")
        place_launcher(root, os.path.abspath(a.launcher_from))
    r = subprocess.run([os.path.join(conv, "agconvert", "agconvert.exe"), "--selftest"], capture_output=True, text=True)
    print(r.stdout.strip() or r.stderr.strip())
    if r.returncode:
        raise SystemExit("selftest failed")
    os.rmdir(os.path.join(scratch, "deps"))   # (the junction itself, never what it points to)
    shutil.rmtree(scratch, ignore_errors=True)
    print("bundle: %s (version %s)" % (root, man["version"]))


if __name__ == "__main__":
    main()
