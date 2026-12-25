#!/usr/bin/env python3
"""Packs the tester converter into a folder: clang + lld-link, embedded CPython + lz4, the prebuilt host, our source.

  scripts\\converter\\make_bundle.cmd --out <bundle folder> --deps <work dir>\\deps --runtime-from <folder>
                                     [--launcher-from <work dir>\\launcher] [--mingw]
                                     [--lz4-src <lz4 source folder>] [--zstd-src <zstd source folder>]

Reads no game file: the host objects are compiled here against the lifter's game-independent runtime headers
(rtgen / a64_rtgen output), with build.py's own flags (taken from `build.py --dry-run --runtime-only`). --runtime-from
names the folder holding the built afterglow_vk.dll (and SDL3.dll); --deps the MSVC work dir's deps (opus.lib).
--sysroot-msvc copies the MSVC / Windows SDK libraries the static link needs: a local prototype only, never to be
handed out (see notes/afterglow/TESTER_CONVERTER.md). --launcher-from names the folder build_launcher.cmd wrote
("afterglow.exe"): it goes at the bundle's top.

--mingw: the bundle uses llvm-mingw (AFTERGLOW_MINGW, the GNU ABI on the UCRT) and the Windows libraries in
RX_WIN_SYSROOT (headers, import/static libraries, the DLLs that go beside the game) instead of clang's MSVC target and
the MSVC / SDK libraries: nothing of Visual Studio is needed to build or link the game.
"""
import argparse
import concurrent.futures
import fnmatch
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path[:0] = [os.path.join(REPO, "scripts"), os.path.join(REPO, "scripts", "ci")]
import env  # noqa: E402
import source_notice  # noqa: E402
sys.path.insert(0, str(env.REPO / "third_party" / "a64-kit" / "tools"))
import toolchain  # noqa: E402
GEN_GAME = ["a64_table.c", "a64_hooks.c", "a64_stubs.c", "hos_image.c", "nvn2_exports.c", "a64_plugin.c"]   # (made from the game)
GEN_RUNTIME = {"a64.h", "a64_rt.c", "a64_suyu.h", "a64_suyu.c", "a64_fpx.h"}   # (made from the lifter alone)
LAUNCHER_FILES = ("afterglow.exe",)   # (build_launcher.cmd's %WORK_DIR%\launcher)
BELOW_NORMAL, NO_WINDOW = (0x4000, 0x08000000) if os.name == "nt" else (0, 0)
# Pinned embedded Python runtime and lz4 wheel for the bundle's toolchain/python (verified by sha256).
PINNED_PYTHON_VERSION = "3.12.10"
PINNED_PYTHON_URL = "https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip"
PINNED_PYTHON_SHA256 = "4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3"
PINNED_LZ4_VERSION = "4.3.3"
PINNED_LZ4_URL = ("https://files.pythonhosted.org/packages/c4/5d/7b70965a0692de29af2af1007fe837f46fd456bbe2aa8f838a8543a3b5cb/"
                  "lz4-4.3.3-cp312-cp312-win_amd64.whl")
PINNED_LZ4_SHA256 = "5d35533bf2cee56f38ced91f766cd0038b6abf46f438a80d50c52750088be93f"
MINGW_TOOLS = (("clang", "clang"), ("clangxx", "clang++"), ("lld", "ld.lld"), ("cxxfilt", "llvm-cxxfilt"),
               ("windres", "llvm-windres"), ("rc", "llvm-rc"))
# (as scripts/build.py's mingw link: the libraries, then the system libraries the C driver does not add itself)
MINGW_LINK_LIBS = ["-lSDL2", "-lavcodec", "-lswscale", "-lswresample", "-lavutil", "-lopus", "-lssl", "-lcrypto"]
MINGW_SYS_LIBS = ["-lws2_32", "-lwinmm", "-lole32", "-lavrt", "-lbcrypt", "-lpsapi", "-ldwmapi", "-lshlwapi",
                  "-lgdi32", "-luser32", "-lkernel32", "-ladvapi32", "-lshell32",
                  "-lsynchronization"]   # (WaitOnAddress / WakeByAddressSingle, host/hos_kwait.h)
# --fast: lift-time knobs (lifter/codegen.py) and chunk codegen knobs (scripts/build.py) for a faster game.
# The manifest carries FAST_LIFT to the player's own lift and FAST_BUILD into the chunk compile flags.
# Baseline prebuilt/obj stays x86-64-v2 safe; --fast also builds prebuilt/obj_v3 with AFTERGLOW_HOST_V3=1
# for x86-64-v3 CPUs (keep FAST_LIFT and FAST_BUILD in sync with packaging/appimage/AppRun).
FAST_LIFT = {"AG_LIFT_VMOVE": "1", "AG_LIFT_REGLOCALS": "1", "AG_LIFT_FLAGLOCALS": "1", "AG_LIFT_DEADFLAGS": "1",
             "AG_LIFT_DISPATCH": "hash", "AG_LIFT_HLEDIRECT": "1", "AG_LIFT_ADDRFOLD": "1", "AG_LIFT_BITOPS": "1",
             "AG_LIFT_FPX_SLOW": "1", "AG_LIFT_ORDERED_LOADS": "1", "AG_LIFT_VINT": "1", "AG_LIFT_VFMA": "1",
             "AG_LIFT_VFDIV": "1", "AG_LIFT_DIRTYSUM": "1", "AG_LIFT_FASTFP": "1", "AG_LIFT_MARKCOALESCE": "1"}
FAST_BUILD = {"AG_LIFT_BLR_IC": "1", "AFTERGLOW_FUNC_SECTIONS": "1", "AFTERGLOW_CHUNK_CAPTURE": "1000"}
SELFTEST_TIMEOUT = 300   # (seconds; a hung selftest must fail the bundle, not hold CI)


def run(cmd, **kw):
    print(" ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def selftest_run(cmd, **kw):
    """run a selftest process; subprocess.run kills it on timeout before TimeoutExpired is raised"""
    try:
        return subprocess.run(cmd, timeout=SELFTEST_TIMEOUT, **kw)
    except subprocess.TimeoutExpired:
        raise SystemExit("selftest timed out after %d seconds: %s" % (SELFTEST_TIMEOUT, " ".join(cmd)))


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


SOURCE_ROOT_FILES = ("LICENSE", "THIRD_PARTY_NOTICES.md")
RELEASE_EXCLUDE_FILE = os.path.join(REPO, "packaging", "release_exclude.txt")
_RELEASE_EXCLUDES = None


def release_excludes():
    """repo-relative globs from packaging/release_exclude.txt (shared with the AppImage/FHS packagers)"""
    global _RELEASE_EXCLUDES
    if _RELEASE_EXCLUDES is None:
        try:
            with open(RELEASE_EXCLUDE_FILE, encoding="utf-8") as f:
                _RELEASE_EXCLUDES = tuple(line.strip() for line in f
                                          if line.strip() and not line.lstrip().startswith("#"))
        except OSError as e:
            raise SystemExit("release exclude list: %s" % e)
    return _RELEASE_EXCLUDES


def release_excluded(rel):
    rel = rel.replace(os.sep, "/")
    return any(fnmatch.fnmatchcase(rel, pat) for pat in release_excludes())


def keep_source(rel, prefix=""):
    """Our source tree in the bundle carries no docs; THIRD_PARTY_NOTICES.md stays (with LICENSE)."""
    if rel.endswith(".md"):
        return os.path.basename(rel) == "THIRD_PARTY_NOTICES.md"
    if rel.endswith((".exe", ".lib", ".exp", ".pyc", ".dll", ".sha1")):
        return False
    rel = rel.replace(os.sep, "/")
    if prefix:
        rel = prefix.strip("/") + "/" + rel
    return not release_excluded(rel)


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


def write_source_notice(root):
    """write SOURCE beside LICENSE and THIRD_PARTY_NOTICES.md at the bundle root"""
    try:
        return source_notice.write_notice(os.path.join(root, "SOURCE"), REPO)
    except (source_notice.SourceNoticeError, OSError) as e:
        raise SystemExit("source notice: %s" % e)


def place_launcher(root, src):
    """the bundle's top: the launcher binary"""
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


def lift_sig(host=None):
    """What the lift reads: the lifter, its address hooks, lift.py, env.py, overload_check.py, and host's HLE names"""
    if os.path.join(REPO, "lifter") not in sys.path:
        sys.path.insert(0, os.path.join(REPO, "lifter"))
    import standalone
    files = (files_under("lifter", os.path.join("third_party", "a64-kit"), os.path.join("scripts", "hooks")) +
             [os.path.join(REPO, "scripts", f) for f in ("lift.py", "env.py", "overload_check.py")])
    h = hashlib.sha256(sha_files(files).encode())
    h.update("\n".join(sorted(standalone.implemented(host or standalone.HOST))).encode())
    return h.hexdigest()


def host_sig(cmds, gen, sysroot, scratch, kernels=None, extra_cmds=None):
    """What prebuilt/obj (and prebuilt/obj_v3) is made from: each host command's source, flags and the headers it
    reads (clang -MM, so ../gpu/vk too), the kernels line; machine paths become placeholders so another checkout gives
    the same sig"""
    import build
    subs = [(os.environ.get(k, ""), "{%s}" % n) for k, n in
            (("AG_FFMPEG_DIR", "ffmpeg"), ("AG_OPENSSL_DIR", "openssl"), ("AG_ZSTD_SRC", "zstd"))]
    subs += [(os.path.join(scratch, "deps"), "{deps}"), (scratch, "{out}"), (REPO, "{src}")]
    subs = [(p, n) for p, n in subs if p]

    def norm(t):
        for p, n in subs:
            t = t.replace(p, n)
        return t.replace(os.sep, "/")
    walk = None
    h = hashlib.sha256()
    for group in (cmds, extra_cmds or ()):
        for key, src, c in sorted((norm(c[c.index("-c") + 1]), c[c.index("-c") + 1], c) for c in group):
            h.update(("%s\0%s\0" % (key, "\0".join(norm(f) for f in flags_of(c, gen, sysroot)))).encode())
            with open(src, "rb") as f:
                h.update(f.read())
            # (sa/build's afterglow_version.h changes every commit and gen with the lift; <scratch>/deps headers count)
            inc = build.include_text(c, skip=(os.path.join(scratch, "sa", "build"), gen))
            if inc is None and walk is None:
                walk = sha_files(files_under("host", os.path.join("third_party", "ooz"),
                                             os.path.join("third_party", "stb"))).encode()
            h.update(inc or walk)
    h.update(json.dumps(kernels and [norm(f) for f in kernels]).encode())
    return h.hexdigest()


def v2_safe_cmd(cmd):
    """Downgrade any -march=x86-64-v3 / -mfma flag so prebuilt/obj runs on x86-64-v2 CPUs."""
    return ["-march=x86-64-v2" if t == "-march=x86-64-v3" else t for t in cmd if t != "-mfma"]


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
    """build.py's dry run over a runtime-only gen: (obj dir, [compile commands]). deps: the MSVC work dir's deps
    folder (a junction at <scratch>\\deps), None for --mingw (RX_WIN_SYSROOT holds the libraries)."""
    if deps:
        link = os.path.join(scratch, "deps")
        if not os.path.lexists(link):
            if os.name == "nt":
                subprocess.run(["cmd", "/c", "mklink", "/J", link, deps], check=True, stdout=subprocess.DEVNULL,
                               creationflags=NO_WINDOW)
            else:
                os.symlink(deps, link)
    # (--runtime-only: the gen has no game chunks, so no ENTRY_HOOK, texpool or A62 fix5 sites to splice: --dry-run only)
    r = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "build.py"), "--dry-run", "--runtime-only",
                        "--work", scratch], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("build.py --dry-run failed:\n%s%s" % (r.stdout[-2000:], r.stderr[-2000:]))
    return parse_dry_run(r.stdout.splitlines())


def parse_dry_run(lines):
    """(obj dir, [compile commands]) from build.py --dry-run's stdout: the clang/clang++ commands with -c and -o,
    whatever folder they came from (llvm-mingw names the path, the MSVC path the bare tool)"""
    head = next((l for l in lines if l.startswith("Dry run")), None)
    if head is None or "obj_dir=" not in head:
        raise SystemExit("build.py --dry-run printed no 'Dry run ... obj_dir=' line:\n%s" % "\n".join(lines[:30]))
    obj_dir = head.split("obj_dir=", 1)[1].strip()
    cmds = [t for t in (l.split() for l in lines)
            if t and os.path.basename(t[0]).lower() in ("clang", "clang++", "clang.exe", "clang++.exe")
            and "-c" in t and "-o" in t]
    if not cmds:
        raise SystemExit("build.py --dry-run printed no clang compile commands:\n%s" % "\n".join(lines[:30]))
    return obj_dir, cmds


def flags_of(cmd, gen, sysroot=None):
    """a compile command's flags with the bundle's placeholders: {gen}, {sysroot} for the Windows libraries and
    {zstd} for the zstd source tree"""
    i = cmd.index("-MD")
    sysroot_abs = os.path.normpath(os.path.abspath(sysroot)) if sysroot else None
    zstd_src = os.environ.get("AG_ZSTD_SRC", "")
    zstd_abs = os.path.normpath(os.path.abspath(zstd_src)) if zstd_src else None
    out = []
    for t in cmd[1:i]:
        if t == "-I" + gen:
            t = "-I{gen}"
        elif t.startswith("-I") and (sysroot_abs or zstd_abs):
            path = os.path.normpath(os.path.abspath(t[2:]))
            for root_abs, name in ((sysroot_abs, "sysroot"), (zstd_abs, "zstd")):
                if not root_abs:
                    continue
                try:
                    inside = os.path.commonpath([root_abs, path]) == root_abs
                except ValueError:   # (another drive on Windows)
                    inside = False
                if inside:
                    rel = os.path.relpath(path, root_abs)
                    t = "-I{%s}" % name + ("" if rel == "." else "/" + rel.replace(os.sep, "/"))
                    break
        out.append(t)
    return out


def mingw_tool(root, name):
    """an llvm-mingw release's tool: name.exe on a Windows host release, name on a Linux one (ld.lld may be lld)"""
    for n in ((name, "lld") if name == "ld.lld" else (name,)):
        for ext in (".exe", ""):
            path = os.path.join(root, "bin", n + ext)
            if os.path.isfile(path):
                return path
    raise SystemExit("%s has no bin/%s: AFTERGLOW_MINGW needs an llvm-mingw release" % (root, name))


def lz4_source(arg=None):
    """lz4/lib/lz4.c from --lz4-src or AG_LZ4_SRC: the source pins lz4.dll lz4.block uses to read the lift"""
    root = arg or os.environ.get("AG_LZ4_SRC", "")
    path = os.path.join(root, "lib", "lz4.c") if root else ""
    if not path or not os.path.isfile(path):
        raise SystemExit("--lz4-src is not set to lz4's source folder (its lib\\lz4.c is missing): pass "
                         "--lz4-src <lz4 folder> or set AG_LZ4_SRC (got %r)" % (root or None))
    return path


def zstd_source(arg):
    """Validate an explicit --zstd-src folder (missing lib/zstd.h or lib/{common,compress,decompress} fails fast)."""
    src = os.path.join(arg, "lib")
    if (not os.path.isfile(os.path.join(src, "zstd.h")) or
            not all(os.path.isdir(os.path.join(src, d)) for d in ("common", "compress", "decompress"))):
        raise SystemExit("--zstd-src is not a zstd source folder (missing lib/zstd.h or "
                         "lib/{common,compress,decompress}): got %r" % (arg,))
    return arg


def cleanup_scratch(scratch, is_mingw=False):
    """Remove the temporary _make folder without following an MSVC deps junction."""
    link = os.path.join(scratch, "deps")   # (the junction itself, never what it points to)
    if not is_mingw:
        if os.path.islink(link):
            os.remove(link)
        elif os.path.isdir(link):
            os.rmdir(link)
    shutil.rmtree(scratch, ignore_errors=True)


def runtime_dlls(bin_dir, libs):
    """--mingw: the DLLs in bin_dir of the libraries the link names (-lavcodec: avcodec-63.dll, -lopus: libopus-0.dll):
    the ones the game imports, not avdevice/avfilter/avformat or whatever else the sysroot carries"""
    have = sorted(f for f in os.listdir(bin_dir) if f.lower().endswith(".dll")) if os.path.isdir(bin_dir) else []
    out = []
    for l in libs:
        name = l[2:].lower()
        hit = []
        for f in have:
            stem = f[:-4].lower()
            short = stem[3:] if stem.startswith("lib") else stem
            if name in (stem, short) or stem.startswith(name + "-") or short.startswith(name + "-"):
                hit.append(f)
        if len(hit) != 1:
            raise SystemExit("--mingw: %s needs one DLL in %s (found %s)" % (l, bin_dir, ", ".join(hit) or "none"))
        out.append(hit[0])
    return out


def download_pinned(url, sha256, dest):
    """Download a pinned archive into dest (scratch) and verify its sha256 before use."""
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    h = hashlib.sha256()
    print("download: %s" % url, flush=True)
    try:
        with urllib.request.urlopen(url, timeout=120) as r, open(dest, "wb") as f:
            while True:
                chunk = r.read(1 << 20)
                if not chunk:
                    break
                h.update(chunk)
                f.write(chunk)
    except Exception as e:
        try:
            os.remove(dest)
        except OSError:
            pass
        raise SystemExit("download failed: %s: %s" % (url, e))
    got = h.hexdigest()
    if got != sha256:
        try:
            os.remove(dest)
        except OSError:
            pass
        raise SystemExit("download sha256 mismatch: %s: got %s, expected %s" % (url, got, sha256))
    return dest


def extract_zip(path, dest):
    """Extract a pinned zip/wheel under dest, rejecting paths outside it."""
    with zipfile.ZipFile(path) as z:
        for info in z.infolist():
            name = info.filename
            norm = os.path.normpath(name)
            if os.path.isabs(name) or norm == ".." or norm.startswith(".." + os.sep) or "\x00" in name:
                raise SystemExit("archive member escapes destination: %s" % name)
        z.extractall(dest)


def stage_python(root, scratch):
    """<bundle>/toolchain/python: pin-verified official Windows embeddable CPython, its ._pth with site-packages
    on the path, and the lz4 wheel unpacked into Lib/site-packages."""
    dest = os.path.join(root, "toolchain", "python")
    if os.path.isdir(dest):
        shutil.rmtree(dest)
    os.makedirs(dest)
    py_zip = download_pinned(PINNED_PYTHON_URL, PINNED_PYTHON_SHA256,
                             os.path.join(scratch, os.path.basename(PINNED_PYTHON_URL)))
    extract_zip(py_zip, dest)
    required = ("python.exe", "python312.dll", "python312.zip", "python312._pth", "LICENSE.txt")
    missing = [f for f in required if not os.path.isfile(os.path.join(dest, f))]
    if missing:
        raise SystemExit("embedded Python archive is missing %s" % ", ".join(missing))
    pth_path = os.path.join(dest, "python312._pth")
    with open(pth_path, "rb") as f:
        raw = f.read()
    newline = b"\r\n" if b"\r\n" in raw else b"\n"
    lines = raw.splitlines()
    if b"Lib\\site-packages" not in [line.strip() for line in lines]:
        try:
            at = next(i for i, line in enumerate(lines) if line.strip() == b".") + 1
        except StopIteration:
            at = len(lines)
        lines.insert(at, b"Lib\\site-packages")
        with open(pth_path, "wb") as f:
            f.write(newline.join(lines) + newline)
    site = os.path.join(dest, "Lib", "site-packages")
    os.makedirs(site, exist_ok=True)
    wheel = download_pinned(PINNED_LZ4_URL, PINNED_LZ4_SHA256,
                            os.path.join(scratch, os.path.basename(PINNED_LZ4_URL)))
    extract_zip(wheel, site)
    for rel in ("lz4/block/__init__.py", "lz4/block/_block.cp312-win_amd64.pyd"):
        if not os.path.isfile(os.path.join(site, *rel.split("/"))):
            raise SystemExit("lz4 wheel is missing %s" % rel)
    lic = "lz4-%s.dist-info" % PINNED_LZ4_VERSION
    if not os.path.isfile(os.path.join(site, lic, "LICENSE")):
        raise SystemExit("lz4 wheel is missing %s/LICENSE" % lic)
    print("python: embedded CPython %s + lz4 %s at %s" % (PINNED_PYTHON_VERSION, PINNED_LZ4_VERSION, dest))


def host_lz4(scratch, source):
    """A shared library this host can load for the source tree's lz4.block shim: the fallback check on a non-Windows
    host cannot load the bundle's Windows lz4.dll, and a Windows lz4 wheel cannot be imported there either."""
    if sys.platform == "darwin":
        out = os.path.join(scratch, "liblz4host.dylib")
        flags = ["-dynamiclib"]
    else:
        out = os.path.join(scratch, "liblz4host.so")
        flags = ["-shared", "-fPIC"]
    if not os.path.isfile(out) or os.path.getmtime(out) < os.path.getmtime(source):
        run([toolchain.need(toolchain.find("clang", host=True)), "-O2"] + flags + ["-o", out, source])
    return out


def python_import_check(root, scratch=None, lz4_src=None):
    """Fallback selftest when the Windows launcher cannot run on this host: the bundle source modules import."""
    exe = os.path.join(root, "toolchain", "python", "python.exe") if os.name == "nt" else sys.executable
    src = os.path.join(root, "converter", "src")
    code = (
        "import sys, os, importlib\n"
        "src = sys.argv[1]\n"
        "sys.path[:0] = [os.path.join(src, 'scripts')]\n"
        "sys.path[:0] = [os.path.join(src, 'scripts', 'win')]\n"
        "import env\n"
        "sys.path[:0] = env.LIFTER_PATHS\n"
        "mods = ['lift', 'build', 'overload_check', 'kit', 'nso2', 'nso', 'insn', 'lift_fixes', 'nx_image', "
        "'a64_lift', 'a64emit', 'a64_rtgen', 'rtgen', 'standalone', 'chunks']\n"
        "if os.name == 'nt': mods.append('lz4.block')\n"
        "for m in mods:\n"
        "    importlib.import_module(m)\n"
        "print('python import check: OK')\n"
    )
    child_env = os.environ.copy()
    if os.name == "nt":
        child_env["A64_LZ4_DLL"] = os.path.join(root, "converter", "bin", "lz4.dll")
    elif scratch and lz4_src:
        child_env["A64_LZ4_DLL"] = host_lz4(scratch, lz4_src)
    return selftest_run([exe, "-c", code, src], capture_output=True, text=True, env=child_env)


def _pe_dll_imports(path):
    """Return the imported DLL names of a PE32/PE32+ image (empty list for non-PE files)."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 0x40 or data[:2] != b"MZ":
        return []
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 > len(data) or data[pe_off:pe_off + 4] != b"PE\x00\x00":
        return []
    n_sec = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", data, pe_off + 20)[0]
    opt_off = pe_off + 24
    if opt_off + opt_sz > len(data) or opt_sz < 96:
        return []
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic == 0x20B:      # PE32+
        dd_off = opt_off + 112
    elif magic == 0x10B:    # PE32
        dd_off = opt_off + 96
    else:
        return []
    if dd_off + 16 > opt_off + opt_sz:
        return []
    imp_rva, imp_sz = struct.unpack_from("<II", data, dd_off + 8)
    if not imp_rva or not imp_sz:
        return []
    sec_off = opt_off + opt_sz
    secs = []
    for i in range(n_sec):
        off = sec_off + i * 40
        if off + 40 > len(data):
            break
        vsize, va, rsize, rptr = struct.unpack_from("<IIII", data, off + 8)
        secs.append((va, max(vsize, rsize), rsize, rptr))

    def rva_to_off(rva):
        for va, span, rsize, rptr in secs:
            if va <= rva < va + span:
                delta = rva - va
                if delta < rsize and rptr + delta < len(data):
                    return rptr + delta
        return None

    pos = rva_to_off(imp_rva)
    if pos is None:
        return []
    names = []
    while pos + 20 <= len(data):
        ilt, _ts, _fwd, name_rva, iat = struct.unpack_from("<IIIII", data, pos)
        if not (ilt or name_rva or iat):
            break
        noff = rva_to_off(name_rva)
        if noff is not None:
            end = data.find(b"\x00", noff)
            if end > noff:
                names.append(data[noff:end].decode("ascii", "ignore"))
        pos += 20
    return names


def _place_mingw_tool_deps(mroot, conv, major, suffix):
    """Stage clang-<major>.exe (when llvm-mingw's clang.exe is a small wrapper stub) and the transitive
    DLL closure from AFTERGLOW_MINGW/bin needed by every staged tool in converter/bin."""
    if suffix.lower() != ".exe":
        return
    mbin = os.path.join(mroot, "bin")
    cbin = os.path.join(conv, "bin")
    clang_staged = os.path.join(cbin, "clang.exe")
    clang_real = "clang-%s.exe" % major
    clang_real_src = os.path.join(mbin, clang_real)
    # llvm-mingw ships clang.exe/clang++.exe as ~14 KB wrapper stubs that exec clang-<major>.exe;
    # only stage clang-<major>.exe when clang.exe is actually a small wrapper (< 512 KB).
    if (os.path.isfile(clang_real_src) and os.path.isfile(clang_staged)
            and os.path.getsize(clang_staged) < 512 * 1024):
        place(clang_real_src, os.path.join(cbin, clang_real))
    avail = {f.lower(): f for f in os.listdir(mbin) if f.lower().endswith(".dll")}
    staged = set()
    queue = [os.path.join(cbin, f) for f in sorted(os.listdir(cbin)) if f.lower().endswith(".exe")]
    while queue:
        cur = queue.pop(0)
        for dll in _pe_dll_imports(cur):
            key = dll.lower()
            if key in avail and key not in staged:
                staged.add(key)
                real_name = avail[key]
                src = os.path.join(mbin, real_name)
                dst = os.path.join(cbin, real_name)
                place(src, dst)
                queue.append(dst)


def place_mingw(conv, a, man):
    """--mingw: llvm-mingw's x86_64 tools, headers and libraries (AFTERGLOW_MINGW), and RX_WIN_SYSROOT's Windows
    libraries (SDL2, FFmpeg, OpenSSL, opus): headers, import/static libraries, and the DLLs that go beside the game.
    No aarch64/armv7/i686 trees, no MSVC or Windows SDK library: the mingw driver links its own."""
    mroot = os.environ.get("AFTERGLOW_MINGW", "")
    sysroot = os.environ.get("RX_WIN_SYSROOT", "")
    if not os.path.isdir(os.path.join(mroot, "bin")):
        raise SystemExit("--mingw: set AFTERGLOW_MINGW to an llvm-mingw folder (got %r)" % mroot)
    if not os.path.isdir(os.path.join(sysroot, "lib")):
        raise SystemExit("--mingw: set RX_WIN_SYSROOT to the folder with include/ and lib/ of the Windows libraries "
                         "(got %r)" % sysroot)
    man["toolchain"] = "mingw"
    man["system_libs"] = []          # (the mingw driver links its own system libraries)
    man["libs"] = []                 # (the .dll.a/.a are in the bundle's sysroot/lib, named by man["link_libs"])
    man["sysroot_libpaths"] = []
    man["link_flags"] = ["-Wl,--stack,0x800000", "-mwindows"]
    man["link_libs"] = list(MINGW_LINK_LIBS)
    man["link_syslibs"] = list(MINGW_SYS_LIBS)
    man["tools"] = {}
    for key, name in MINGW_TOOLS:
        try:
            src = mingw_tool(mroot, name)
        except SystemExit:
            if name != "clang++":
                raise
            src = mingw_tool(mroot, "clang")   # (the clang binary is clang++ run under that name)
        base = name + (".exe" if src.lower().endswith(".exe") else "")   # (the name the driver is run under)
        place(src, os.path.join(conv, "bin", base))
        man["tools"][key] = base
    # (the launcher's tuning merges the player's own profiles with it: a release without it only loses the tuning)
    for ext in ("", ".exe"):
        src = os.path.join(mroot, "bin", "llvm-profdata" + ext)
        if os.path.isfile(src):
            place(src, os.path.join(conv, "bin", "llvm-profdata" + ext))
            man["tools"]["profdata"] = "llvm-profdata" + ext
    # (bin\mingw32-common.cfg and the target .cfg beside clang: the driver reads them for -stdlib=libc++, -rtlib=
    #  compiler-rt and -unwindlib=libunwind. Without them a C++ link asks lld for -lstdc++ / -lgcc, which llvm-mingw
    #  does not ship)
    for f in sorted(os.listdir(os.path.join(mroot, "bin"))):
        if f.lower().endswith(".cfg"):
            place(os.path.join(mroot, "bin", f), os.path.join(conv, "bin", f), link=False)
    man["tool_suffix"] = ".exe" if man["tools"]["clang"].endswith(".exe") else ""
    # clang's headers and compiler-rt builtins for the mingw target (the release's lib/clang/<major>, sorted numerically:
    # 9 < 23, not lexicographically)
    versions = [v for v in os.listdir(os.path.join(mroot, "lib", "clang"))
                if any(p.isdigit() for p in v.split("."))]
    major = max(versions, key=lambda v: [int(p) for p in v.split(".") if p.isdigit()])
    man["clang_major"] = major
    _place_mingw_tool_deps(mroot, conv, major, man["tool_suffix"])
    res = os.path.join(mroot, "lib", "clang", major)
    place_tree(os.path.join(res, "include"), os.path.join(conv, "lib", "clang", major, "include"))
    builtins = "libclang_rt.builtins-x86_64.a"
    place(os.path.join(res, "lib", "windows", builtins),
          os.path.join(conv, "lib", "clang", major, "lib", "windows", builtins))
    profile = "libclang_rt.profile-x86_64.a"   # (what -fprofile-generate links: the tuning's, optional as llvm-profdata)
    if os.path.isfile(os.path.join(res, "lib", "windows", profile)):
        place(os.path.join(res, "lib", "windows", profile),
              os.path.join(conv, "lib", "clang", major, "lib", "windows", profile))
    # the mingw target's own headers and libraries (x86_64 only). The 20261117 Windows zip puts all headers at
    # <root>/include (no x86_64-w64-mingw32/include); stage whichever tree the release has where clang searches.
    inc = os.path.join(mroot, "x86_64-w64-mingw32", "include")
    if not os.path.isdir(inc):
        inc = os.path.join(mroot, "include")
    if not os.path.isdir(inc):
        raise SystemExit("--mingw: x86_64-w64-mingw32/include and include are missing in %s (not an llvm-mingw release?)" % mroot)
    place_tree(inc, os.path.join(conv, "x86_64-w64-mingw32", "include"))
    lib = os.path.join(mroot, "x86_64-w64-mingw32", "lib")
    if not os.path.isdir(lib):
        raise SystemExit("--mingw: x86_64-w64-mingw32/lib is missing in %s (not an llvm-mingw release?)" % mroot)
    place_tree(lib, os.path.join(conv, "x86_64-w64-mingw32", "lib"))
    place(os.path.join(mroot, "LICENSE.TXT"), os.path.join(conv, "llvm-mingw", "LICENSE.TXT"), link=False)
    # RX_WIN_SYSROOT: headers, import/static libraries, and the runtime DLLs
    for rel in ("include", "lib"):
        src = os.path.join(sysroot, rel)
        if not os.path.isdir(src):
            raise SystemExit("--mingw: %s has no %s/" % (sysroot, rel))
        place_tree(src, os.path.join(conv, "sysroot", rel))
    lic = os.path.join(sysroot, "LICENSE.txt")
    if os.path.isfile(lic):
        place(lic, os.path.join(conv, "sysroot", "LICENSE.txt"), link=False)
    lic_dir = os.path.join(sysroot, "share", "licenses")
    if os.path.isdir(lic_dir):
        place_tree(lic_dir, os.path.join(conv, "sysroot", "licenses"), link=False)
    # static zstd for host/dusk_fullmap.c: built from AG_ZSTD_SRC here, or the sysroot's own static libzstd.a.
    # (-lzstd is not in MINGW_LINK_LIBS: runtime_dlls only stages the DLLs the link names, and zstd is static;
    #  drop any staged libzstd.dll.a so lld never links dynamically against an unstaged libzstd.dll)
    import build
    scratch = os.path.join(os.path.dirname(os.path.abspath(conv)), "_make")
    os.makedirs(scratch, exist_ok=True)
    zstd_src = getattr(a, "zstd_src", None) or os.environ.get("AG_ZSTD_SRC", "")
    zstd = None
    if zstd_src:
        old_zstd = os.environ.get("AG_ZSTD_SRC")
        os.environ["AG_ZSTD_SRC"] = zstd_src
        try:
            zstd = build.mingw_zstd(scratch, [mingw_tool(mroot, "clang"), "--target=x86_64-w64-mingw32",
                                              "-D_CRT_SECURE_NO_WARNINGS", "-mcx16"], make=True)
        finally:
            if old_zstd is None:
                os.environ.pop("AG_ZSTD_SRC", None)
            else:
                os.environ["AG_ZSTD_SRC"] = old_zstd
    zstd_lib = os.path.join(conv, "sysroot", "lib", "libzstd.a")
    zstd_imp = os.path.join(conv, "sysroot", "lib", "libzstd.dll.a")
    if os.path.isfile(zstd_imp):
        os.remove(zstd_imp)
    if zstd:
        _cflags, built = zstd
        place(built, zstd_lib, link=False)
        lic = os.path.join(zstd_src, "LICENSE")
        if os.path.isfile(lic):
            place(lic, os.path.join(conv, "sysroot", "licenses", "zstd-LICENSE.txt"), link=False)
        man["link_libs"].append("-lzstd")
        print("mingw: libzstd.a from zstd source %s" % zstd_src)
    elif os.path.isfile(zstd_lib):
        man["link_libs"].append("-lzstd")
    runtime = ["afterglow_vk.dll"]
    bin_dir = os.path.join(sysroot, "bin")
    launcher_dlls = runtime_dlls(bin_dir, MINGW_LINK_LIBS)
    # afterglow.exe at the bundle root imports these DLLs directly: put them beside the launcher only.
    # (prebuilt/runtime is copied into the game output by the converter; copy_runtime falls back to the root.)
    root = os.path.dirname(os.path.abspath(conv))
    for f in launcher_dlls:
        place(os.path.join(bin_dir, f), os.path.join(root, f))
        runtime.append(f)
    place(os.path.join(a.runtime_from, "afterglow_vk.dll"), os.path.join(conv, "prebuilt", "runtime", "afterglow_vk.dll"))
    sdl3 = os.path.join(a.runtime_from, "SDL3.dll")
    if os.path.isfile(sdl3):   # (hos_sdl.c dlopens SDL3 beside the game: newer input, optional)
        place(sdl3, os.path.join(conv, "prebuilt", "runtime", "SDL3.dll"))
        runtime.append("SDL3.dll")
    man["runtime"] = runtime
    # lz4.dll for the lift's lz4.block: the same toolchain, the mingw target
    lz4 = lz4_source(getattr(a, "lz4_src", None))
    run([mingw_tool(mroot, "clang"), "--target=x86_64-w64-mingw32", "-mcx16", "-O2", "-shared", "-fuse-ld=lld",
         "-DLZ4_DLL_EXPORT=1", lz4, "-o", os.path.join(conv, "bin", "lz4.dll")])
    print("mingw: %d tools, libs and headers, and %d runtime DLLs" % (len(man["tools"]), len(runtime)))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--out", required=True, help="bundle folder (made or refreshed)")
    p.add_argument("--deps", help="a work dir's deps folder (opus.lib); the MSVC bundle's, not needed with --mingw")
    p.add_argument("--runtime-from", required=True,
                   help="folder with the built afterglow_vk.dll (an MSVC bundle's SDL3.dll; a --mingw bundle's optional SDL3.dll)")
    p.add_argument("--launcher-from",
                   help="folder with the built afterglow.exe")
    p.add_argument("--sysroot-msvc", action="store_true", help="copy the MSVC / SDK libraries (local prototype only)")
    p.add_argument("--mingw", action="store_true",
                   help="use llvm-mingw (AFTERGLOW_MINGW) and RX_WIN_SYSROOT's Windows libraries instead of clang's MSVC "
                        "target and the MSVC / SDK libraries")
    p.add_argument("--lz4-src", default=os.environ.get("AG_LZ4_SRC"),
                   help="lz4 source folder (its lib\\lz4.c builds the bundle's lz4.dll; default: AG_LZ4_SRC)")
    p.add_argument("--zstd-src", default=None,
                   help="zstd source folder (its lib\\zstd.h enables HOS_HAVE_ZSTD in the host and builds the "
                        "--mingw bundle's libzstd.a; default: AG_ZSTD_SRC)")
    p.add_argument("--jobs", type=int, default=2)
    p.add_argument("--fast", action="store_true", help="the player's lift uses the faster knobs (FAST_LIFT)")
    p.add_argument("--kernels", metavar="DIR",
                   help="a native-kernel pack (its prepare.py makes the sources from the player's own lift); needs --fast")
    a = p.parse_args()
    if a.kernels and not (a.fast and os.path.isfile(os.path.join(a.kernels, "prepare.py"))):
        p.error("--kernels needs --fast and a folder with prepare.py")
    for k in (*FAST_LIFT, *FAST_BUILD, "AFTERGLOW_HOST_V3", "AFTERGLOW_CHUNK_MARCH", "A64_FPX_FMA3"):
        os.environ.pop(k, None)   # (the runtime headers and dry-run flags match --fast, never ambient env)
    if a.fast:
        os.environ.update(FAST_LIFT)
        os.environ.update(FAST_BUILD)
    if a.zstd_src:
        os.environ["AG_ZSTD_SRC"] = zstd_source(a.zstd_src)
    if a.mingw:
        if a.sysroot_msvc:
            p.error("--sysroot-msvc is for the MSVC bundle; --mingw links with the library files in RX_WIN_SYSROOT")
        missing = [k for k in ("AFTERGLOW_MINGW", "RX_WIN_SYSROOT") if not os.environ.get(k)]
        if not toolchain.windows():
            missing.append("RX_TARGET=windows")
        if missing:
            p.error("--mingw needs " + ", ".join(missing))
    elif not a.deps:
        p.error("--deps is needed unless --mingw (RX_WIN_SYSROOT supplies the libraries)")
    root = os.path.abspath(a.out)
    conv = os.path.join(root, "converter")
    scratch = os.path.join(root, "_make")
    os.makedirs(conv, exist_ok=True)
    os.makedirs(scratch, exist_ok=True)
    import win_build
    man = {"game_build": "14925e87e1acd4d5", "gen_game": GEN_GAME,
           "system_libs": win_build.SYSTEM_LIBS, "link_flags": ["/SUBSYSTEM:WINDOWS", "/ENTRY:mainCRTStartup", "/STACK:0x800000"],
           "runtime": ["SDL3.dll", "afterglow_vk.dll"], "gb_per_job": 3.5, "disk_need_gb": 4}
    r = subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"], capture_output=True, text=True)
    dirty = subprocess.run(["git", "-C", REPO, "status", "--porcelain", "--untracked-files=no"], capture_output=True,
                           text=True).stdout.strip()
    man["version"] = r.stdout.strip() + ("+changes" if dirty else "")

    # 1. flags and host objects: build.py's dry run over a runtime-only gen
    gen = runtime_gen(scratch)
    obj_dir, cmds = dry_run(scratch, None if a.mingw else os.path.abspath(a.deps))
    man["obj_subdir"] = os.path.basename(obj_dir)
    chunk = next(c for c in cmds if c[c.index("-c") + 1].endswith("code_000.c"))
    genh = next(c for c in cmds if c[c.index("-c") + 1].endswith("a64_rt.c"))
    sysroot = os.environ.get("RX_WIN_SYSROOT", "") if a.mingw else None
    hostc = next(c for c in cmds if c[c.index("-c") + 1].endswith("hos_patches.c"))
    man["flags"] = {"chunk": flags_of(chunk, gen, sysroot), "gen": flags_of(genh, gen, sysroot)}
    def on_pc(cmd):   # (a host file's flags, for one compiled on the player's PC; neither kernels nor prof.c include zstd.h)
        return [f.replace(REPO, "{src}").replace(scratch, "{out}")
                for f in flags_of(cmd, gen, sysroot)
                if f != "-DHOS_HAVE_ZSTD" and not f.startswith("-I{zstd}")]
    if a.kernels:
        man["flags"]["kernels"] = on_pc(hostc) + ["-march=x86-64-v3", "-ffp-contract=off"]
    if a.mingw:   # (the tuning's recording build compiles this one file again, with the profile writer in it)
        man["flags"]["prof"] = on_pc(next(c for c in cmds
                                          if c[c.index("-c") + 1].replace("\\", "/").endswith("host/win/prof.c")))
    pre_obj = os.path.join(conv, "prebuilt", "obj")
    pre_obj_v3 = os.path.join(conv, "prebuilt", "obj_v3")
    os.makedirs(pre_obj, exist_ok=True)
    host_v2_dry = [v2_safe_cmd(c) for c in cmds if not c[c.index("-c") + 1].endswith("code_000.c")]
    host_v3_dry = []
    if a.fast:
        os.makedirs(pre_obj_v3, exist_ok=True)
        os.environ["AFTERGLOW_HOST_V3"] = "1"
        try:
            _, cmds_v3 = dry_run(scratch, None if a.mingw else os.path.abspath(a.deps))
        finally:
            os.environ.pop("AFTERGLOW_HOST_V3", None)
        host_v3_dry = [c for c in cmds_v3 if not c[c.index("-c") + 1].endswith("code_000.c")]
    elif os.path.isdir(pre_obj_v3):
        shutil.rmtree(pre_obj_v3)

    def compile_host(dry_cmds, dst_dir):
        jobs = []
        for c in dry_cmds:
            src = c[c.index("-c") + 1]
            o = os.path.join(dst_dir, os.path.basename(c[c.index("-o") + 1]))
            jobs.append(c[:c.index("-MD")] + ["-c", src, "-o", o])
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            for c, res in zip(jobs, ex.map(lambda c: subprocess.run(c, capture_output=True, text=True,
                                                                      creationflags=BELOW_NORMAL | NO_WINDOW), jobs)):
                if res.returncode:
                    raise SystemExit("compile failed: %s\n%s" % (" ".join(c), res.stderr))
        return jobs

    host = compile_host(host_v2_dry, pre_obj)
    if host_v3_dry:
        host_v3 = compile_host(host_v3_dry, pre_obj_v3)
        print("host and runtime objects (v3): %d" % len(host_v3))
    man["prebuilt_objs"] = sorted(os.path.basename(c[-1]) for c in host)
    # (code_000.c is the empty stand-in chunk for the chunk flags; chunks compile on the player's PC)
    man["host_sig"] = host_sig(host_v2_dry, gen, sysroot, scratch, man["flags"].get("kernels"),
                               extra_cmds=host_v3_dry or None)
    print("host and runtime objects: %d" % len(host))

    if a.mingw:
        # 2-3. llvm-mingw's tools, headers and libraries, and RX_WIN_SYSROOT's Windows libraries
        place_mingw(conv, a, man)
    else:
        # 2. libraries the link names (FFmpeg, OpenSSL, opus; compiler-rt goes with clang below)
        llvm = os.path.dirname(os.path.dirname(shutil.which("clang")))
        major = sorted(os.listdir(os.path.join(llvm, "lib", "clang")))[-1]
        man["clang_major"] = major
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

        # 3. tools: clang, clang++, lld-link, llvm-cxxfilt, clang's own headers and compiler-rt builtins; lz4.dll
        man["toolchain"] = "msvc"
        man["tool_suffix"] = ".exe"
        man["tools"] = {"clang": "clang.exe", "clangxx": "clang++.exe", "lld": "lld-link.exe",
                        "cxxfilt": "llvm-cxxfilt.exe"}
        for t in man["tools"].values():
            place(os.path.join(llvm, "bin", t), os.path.join(conv, "bin", t))
        res = os.path.join(llvm, "lib", "clang", major)
        place_tree(os.path.join(res, "include"), os.path.join(conv, "lib", "clang", major, "include"))
        place(os.path.join(res, "lib", "windows", "clang_rt.builtins-x86_64.lib"),
              os.path.join(conv, "lib", "clang", major, "lib", "windows", "clang_rt.builtins-x86_64.lib"))
        lz4 = lz4_source(a.lz4_src)
        run(["clang", "--target=x86_64-pc-windows-msvc", "-O2", "-shared", "-fuse-ld=lld", "-DLZ4_DLL_EXPORT=1", lz4,
             "-o", os.path.join(conv, "bin", "lz4.dll")])
        for f in ("lz4.lib", "lz4.exp"):
            try:
                os.remove(os.path.join(conv, "bin", f))
            except OSError:
                pass
        place_tree(os.path.join(HERE, "sysinc"), os.path.join(conv, "sysinc"), link=False)

    # 4. our source: what the lift reads (scripts, lifter, a64-kit, host), a64emit.dll built here, and a SOURCE
    #    notice pointing at the GPL's corresponding source for everything prebuilt
    sys.path[:0] = [os.path.join(REPO, "third_party", "a64-kit", "lift")]
    import build_emit
    dll = build_emit.build()
    src = os.path.join(conv, "src")
    if os.path.isdir(src):
        shutil.rmtree(src)
    for rel in ("scripts", "lifter", os.path.join("third_party", "a64-kit"), "host"):
        prefix = rel.replace(os.sep, "/")
        place_tree(os.path.join(REPO, rel), os.path.join(src, rel),
                   keep=lambda r, p=prefix: keep_source(r, p), link=False)
    for f in SOURCE_ROOT_FILES:
        place(os.path.join(REPO, f), os.path.join(src, f), link=False)
        place(os.path.join(REPO, f), os.path.join(root, f), link=False)
    place(dll, os.path.join(src, "third_party", "a64-kit", "lift", os.path.basename(dll)), link=False)
    place(dll + ".sha1", os.path.join(src, "third_party", "a64-kit", "lift", os.path.basename(dll) + ".sha1"), link=False)
    write_source_notice(root)
    if dirty:
        print("bundle: WARNING uncommitted changes: SOURCE names HEAD, not this dirty tree")
    man["lift_sig"] = lift_sig()
    kernels = os.path.join(conv, "kernels")
    if os.path.isdir(kernels):
        shutil.rmtree(kernels)
    if a.fast:
        man["lift_env"] = dict(FAST_LIFT)
        man["lift_sig"] += "+" + ",".join("%s=%s" % x for x in sorted(FAST_LIFT.items()))
    if a.kernels:
        place_tree(os.path.abspath(a.kernels), kernels, keep=lambda r: not r.startswith(".git"), link=False)
        man["kernels_sig"] = sha_files(sorted(os.path.join(d, f) for d, _, fs in os.walk(kernels) for f in fs))

    # 5. (prototype only) the MSVC C runtime and Windows SDK libraries of this PC, for the static link
    man.setdefault("sysroot_libpaths", [])
    if a.sysroot_msvc:
        for i, d in enumerate(x for x in os.environ["LIB"].split(";") if x):
            name = ("msvc", "ucrt", "um")[i] if i < 3 else "lib%d" % i
            n = place_tree(d, os.path.join(conv, "sysroot", name),
                           keep=lambda r: os.sep not in r and r.lower().endswith(".lib"))
            man["sysroot_libpaths"].append(os.path.join("sysroot", name))
            print("sysroot %s: %d libraries from %s" % (name, n, d))

    # 6. embedded Python + lz4 wheel (the launcher runs lift/build with toolchain/python/python.exe)
    stage_python(root, scratch)
    with open(os.path.join(conv, "manifest.json"), "w", encoding="utf-8") as f:
        json.dump(man, f, indent=1)
    if a.launcher_from:   # (at the bundle's top: the launcher binary)
        place_launcher(root, os.path.abspath(a.launcher_from))
    launcher = os.path.join(root, "afterglow.exe")
    # --selftest starts the launcher from the bundle root, which creates game/logs/launcher_log.txt.
    # Record which updater-protected dirs already existed (so refreshing an existing install never
    # wipes saves/game data), then strip only what --selftest created.
    protected_dirs = ("game", "user", "config", "logs")   # tools/launcher/src/updater.rs PROTECTED_TOP_DIRS
    had_protected = {d for d in protected_dirs if os.path.lexists(os.path.join(root, d))}
    if os.name == "nt" and os.path.isfile(launcher):
        r = selftest_run([launcher, "--selftest"], capture_output=True, text=True)
    else:
        r = python_import_check(root, scratch, None if os.name == "nt" else lz4_source(a.lz4_src))
    print(r.stdout.strip() or r.stderr.strip())
    if r.returncode:
        raise SystemExit("selftest failed")
    for protected in protected_dirs:
        if protected in had_protected:
            continue
        p = os.path.join(root, protected)
        if os.path.isdir(p):
            shutil.rmtree(p)
        elif os.path.lexists(p):
            os.remove(p)
    cleanup_scratch(scratch, a.mingw)
    print("bundle: %s (version %s)" % (root, man["version"]))


if __name__ == "__main__":
    main()
