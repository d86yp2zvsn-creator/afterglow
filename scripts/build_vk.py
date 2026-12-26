#!/usr/bin/env python3
"""Build Afterglow Vulkan renderer shared library (afterglow_vk.so; afterglow_vk.dll on Windows)."""
import argparse
import concurrent.futures
import hashlib
import os
import platform
import re
import shutil
import subprocess
import sys
import time
import env
import progress
import build_lib

# (windows: clang for the MSVC target and lld-link, under vcvars; scripts/build_vk_win.cmd sets the environment)
WINDOWS = os.name == "nt"

# (AFTERGLOW_SHADER_STAMP keys the on-disk program cache; hashed from the translator so a stale cache is refused)
TRANSLATOR_DIRS = (("gpu", "vk"), ("gpu", "compat"), ("host", "posix"), ("third_party", "stb"),
                   ("third_party", "suyu", "video_core", "textures"))
TRANSLATOR_SUFFIXES = (".cpp", ".cc", ".c", ".h", ".hpp", ".hh", ".inl", ".inc", ".hxx")

def translator_sources(repo):
    """Translator sources and headers, sorted by repo-relative path."""
    files = []
    for sub in TRANSLATOR_DIRS:
        for d, dirs, names in os.walk(os.path.join(repo, *sub)):
            dirs[:] = sorted(x for x in dirs if x != "__pycache__")
            files += [os.path.join(d, f) for f in names if f.endswith(TRANSLATOR_SUFFIXES)]
    files.sort(key=lambda f: os.path.relpath(f, repo).replace(os.sep, "/"))
    return files

def translator_stamp(repo, flags=(), on_file=None):
    """(stamp, files, bytes): first 8 bytes of sha256 over the flags and each source's path, size and contents."""
    files = translator_sources(repo)
    h = hashlib.sha256()
    h.update(b"flags\x00" + "\n".join(flags).encode() + b"\x00")
    total = 0
    for f in files:
        with open(f, "rb") as fh:
            data = fh.read()
        h.update(os.path.relpath(f, repo).replace(os.sep, "/").encode())
        h.update(b"\x00" + len(data).to_bytes(8, "little") + b"\x00")
        h.update(data)
        total += len(data)
        if on_file is not None:
            on_file()
    return int.from_bytes(h.digest()[:8], "little"), len(files), total

def source_fingerprint(repo):
    """8 hex digits over the translator sources' contents: the build's name, and the same in both binaries."""
    stamp, _, _ = translator_stamp(repo, ())
    return "%08x" % (stamp & 0xFFFFFFFF)

def version_flag(repo):
    """The -D for AFTERGLOW_VERSION: what the menu's header and the log's first line print (vk_menu.cpp, hos_main.c)."""
    return '-DAFTERGLOW_VERSION="build %s"' % source_fingerprint(repo)

def stamp_flags(flags, repo):
    """Code-changing flags only: drop include paths, the prefix map and the stamp itself, so tree location does not matter."""
    root = os.path.abspath(repo)
    return [f.replace(root, "src") for f in flags
            if not f.startswith(("-I", "-DAFTERGLOW_SHADER_STAMP", "-DAFTERGLOW_VERSION", "-ffile-prefix-map"))]

def parse_args():
    p = argparse.ArgumentParser(description="Compile Afterglow Vulkan backend (afterglow_vk.so)")
    p.add_argument("--repo", default=str(env.REPO))
    p.add_argument("--work", default=env.WORK_DIR)
    p.add_argument("--jobs", "-j", type=int, default=12)
    p.add_argument("--force", action="store_true")
    p.add_argument("--stamp", default=None,
                   help="shader stamp to build with, hex or decimal (default: hashed from the translator's sources)")
    p.add_argument("--progress-json", metavar="PATH", default=os.environ.get(progress.ENV) or None,
                   help="also write the compile's progress, ETA included, to PATH as JSON, rewritten per file "
                        "(also " + progress.ENV + ")")
    p.add_argument("--static", action="store_true",
                   help="archive the objects as <work>/lib/libafterglow_vk.a (afterglow_vk.lib on MSVC) instead of "
                        "linking the shared renderer")
    return p.parse_args()

MAC = sys.platform == "darwin"   # (Apple silicon: Homebrew's Vulkan headers and loader, MoltenVK)

X86_64_MACHINES = ("amd64", "x86_64", "x86-64")


def env_flag_enabled(name, default, env=None):
    """Boolean environment knob: unset/empty keeps default; 0/off/false/no turn it off."""
    env = os.environ if env is None else env
    raw = env.get(name)
    if raw is None or not raw.strip():
        return default
    value = raw.strip().lower()
    if value in ("0", "off", "false", "no"):
        return False
    if value in ("1", "on", "true", "yes"):
        return True
    return default


def resolve_vk_arch(env=None, mac=None, machine=None):
    """AFTERGLOW_VK_ARCH: x86-64-v2 baseline on x86-64 Windows/Linux; never -march on macOS or
    non-x86-64 hosts unless explicitly overridden; empty/none/off omits -march."""
    env = os.environ if env is None else env
    mac = MAC if mac is None else mac
    if mac:
        return ""
    if "AFTERGLOW_VK_ARCH" in env:
        raw = (env.get("AFTERGLOW_VK_ARCH") or "").strip()
        if raw.lower() in ("", "none", "off"):
            return ""
        return raw
    if machine is None:
        machine = platform.machine()
    if (machine or "").strip().lower() in X86_64_MACHINES:
        return "x86-64-v2"
    return ""


def platform_kind(win_msvc, win_mingw, mac):
    """Linker/toolchain family: msvc (lld-link), mingw (clang++ -fuse-ld=lld), macos (ld64), linux (ELF lld)."""
    return "msvc" if win_msvc else "mingw" if win_mingw else "macos" if mac else "linux"


def linux_lto_supported(compiler="clang++", which=None):
    """Linux ThinLTO needs a clang driver (for -flto=thin) and lld (the build links with -fuse-ld=lld)."""
    which = shutil.which if which is None else which
    path = which(compiler) or compiler
    names = (os.path.basename(path), os.path.basename(os.path.realpath(path)))
    if not any("clang" in name.lower() for name in names):
        return False
    return bool(which("ld.lld") or which("lld"))


def resolve_vk_lto(static=False, kind="linux", env=None, compiler="clang++", which=None):
    """AFTERGLOW_VK_LTO: ThinLTO on by default for shared builds, always off for --static; on Linux it is
    skipped cleanly when the compiler is not clang or the linker is not lld."""
    env = os.environ if env is None else env
    if static:
        return False
    if not env_flag_enabled("AFTERGLOW_VK_LTO", True, env):
        return False
    if kind == "linux":
        return linux_lto_supported(compiler, which)
    return True


def lto_compile_flags(use_lto):
    """Compile (and clang-driver link) flag for ThinLTO."""
    return ["-flto=thin"] if use_lto else []


def lto_cache_dir(work):
    """ThinLTO cache directory inside the build tree."""
    return os.path.join(work, "vk_build", "lto_cache")


def lto_link_flags(kind, cache_dir, jobs, use_lto=True):
    """Linker flags for ThinLTO: a cache inside the build dir and backend jobs capped by --jobs."""
    if not use_lto:
        return []
    jobs = max(1, int(jobs or 1))
    if kind == "msvc":      # (lld-link)
        return ["/lldltocache:" + cache_dir, "/opt:lldltojobs=%d" % jobs]
    if kind in ("mingw", "linux"):   # (clang++ -fuse-ld=lld: COFF MinGW driver / ELF driver)
        return ["-Wl,--thinlto-cache-dir=" + cache_dir, "-Wl,--thinlto-jobs=%d" % jobs]
    if kind == "macos":     # (Apple ld64: no --thinlto-jobs)
        return ["-Wl,-cache_path_lto," + cache_dir]
    raise ValueError("unknown toolchain kind: %r" % (kind,))


def post_stamp_flags(stamp, repo, pgo_gen=False, pgo_use="", vk_arch="", use_lto=False):
    """Flags appended after translator_stamp() is computed: none may enter the shader stamp."""
    flags = ["-DAFTERGLOW_SHADER_STAMP=0x%016xull" % stamp, version_flag(repo)]
    if pgo_gen:
        flags += ["-fprofile-instr-generate", "-DAFTERGLOW_VK_PGO_FLUSH"]
    elif pgo_use:
        flags += ["-fprofile-use=%s" % pgo_use]
    if vk_arch:
        flags.append("-march=" + vk_arch)
    flags += lto_compile_flags(use_lto)
    return flags


def flags_stamp_value(pgo_gen=False, pgo_use="", vk_arch="", static=False, lto=False):
    """Object-cache key: every knob that changes emitted objects (LTO bitcode vs native must never mix)."""
    return (f"pgo_gen={int(pgo_gen)}\npgo_use={pgo_use}\nvk_arch={vk_arch}\narch={vk_arch}\n"
            f"lto={int(lto)}\nstatic={int(static)}\n")


def get_win_paths():
    """(windows) the header folders from the environment, or under RX_WIN_SYSROOT (vulkan, spirv, vma); a cross build
    on Linux falls back to the Linux build's Nix headers. The loader is not linked (vk_main.cpp loads vulkan-1.dll)"""
    keys = ("VULKAN_HEADERS_DIR", "SPIRV_HEADERS_DIR", "VMA_DIR")
    root = os.environ.get("RX_WIN_SYSROOT", "")
    got = []
    missing = []
    for k, sub in zip(keys, ("vulkan", "spirv", "vma")):
        path = os.environ.get(k, "")
        if path:
            if not os.path.isdir(path):
                sys.exit("build_vk.py: %s is not a folder (%r)" % (k, path))
        elif root:
            path = os.path.join(root, sub)
            if not os.path.isdir(path):
                path = ""
        got.append(path)
        if not path:
            missing.append((k, sub))
    if not missing:
        return tuple(got) + (os.environ.get("VULKAN_LOADER_DIR", ""),)
    if not WINDOWS:
        nix = get_nix_paths()
        if not any(got):
            return nix
        return tuple(g or n for g, n in zip(got, nix[:3])) + \
            (os.environ.get("VULKAN_LOADER_DIR") or nix[3],)
    k, sub = missing[0]
    sys.exit("build_vk.py: set %s, or put a %s folder under RX_WIN_SYSROOT (%r)" % (k, sub, root))

def get_mac_paths(repo):
    """(macOS) Homebrew's vulkan-headers, spirv-headers and vulkan-loader; VMA from VMA_DIR, else this repository's
    stand-in for the part of it the renderer uses (gpu/vk/compat/vma_direct)"""
    brew = os.environ.get("HOMEBREW_PREFIX", "/opt/homebrew")
    def where(key, formula):
        return os.environ.get(key) or os.path.join(brew, "opt", formula)
    return (where("VULKAN_HEADERS_DIR", "vulkan-headers"), where("SPIRV_HEADERS_DIR", "spirv-headers"),
            os.environ.get("VMA_DIR") or os.path.join(repo, "gpu", "vk", "compat", "vma_direct"),
            where("VULKAN_LOADER_DIR", "vulkan-loader"))

def get_nix_paths():
    keys = ("VULKAN_HEADERS_DIR", "SPIRV_HEADERS_DIR", "VMA_DIR", "VULKAN_LOADER_DIR")
    given = [os.environ.get(k) for k in keys]
    if all(given):   # (set by flake.nix: the sandbox has no nix-build)
        return tuple(given)
    try:
        r = subprocess.run([
            "nix-build", "<nixpkgs>",
            "-A", "vulkan-headers",
            "-A", "spirv-headers",
            "-A", "vulkan-memory-allocator",
            "-A", "vulkan-loader",
            "--no-out-link"
        ], capture_output=True, text=True, check=True)
        lines = r.stdout.strip().split()
        return lines[0], lines[1], lines[2], lines[3]
    except Exception:
        missing = [k for k, v in zip(keys, given) if not v]
        sys.exit("build_vk.py: nix-build failed. Set " + ", ".join(missing) +
                 " to prefixes holding include/ (lib/ for the loader), /usr for system packages")

def compile_file(cmd, src, obj):
    t0 = time.time()
    # drop the old depfile first so a failed compile cannot leave a stale one behind
    try:
        os.remove(obj + ".d")
    except OSError:
        pass
    res = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")
    if res.returncode != 0:
        for stale in (obj, obj + ".d"):
            try:
                os.remove(stale)
            except OSError:
                pass
        return False, src, res.stderr or res.stdout, time.time() - t0
    return True, src, None, time.time() - t0

def read_depfile(depfile):
    """Parse a Makefile-style depfile written by clang -MD -MF."""
    try:
        with open(depfile, "r") as f:
            text = f.read()
    except OSError:
        return None
    text = text.replace("\\\n", " ")
    # (the target ends at a colon before white space: a Windows drive letter's colon is not it)
    parts = re.split(r":\s", text, maxsplit=1)
    if len(parts) < 2:
        return None
    text = parts[1]
    text = text.replace("\\ ", "\x00")  # keep escaped spaces inside a path
    deps = []
    for dep in text.split():
        dep = dep.replace("\x00", " ")
        if len(dep) > 1 and dep[0] == '"' and dep[-1] == '"':
            dep = dep[1:-1]
        deps.append(dep)
    return deps


def needs_build(src, obj, force=False):
    """True when obj must be recompiled: source newer, object missing, depfile
    missing, or any header listed in the depfile missing or newer than obj."""
    if force or not os.path.exists(obj):
        return True
    if not os.path.exists(src) or os.path.getmtime(src) > os.path.getmtime(obj):
        return True
    depfile = obj + ".d"
    deps = read_depfile(depfile)
    if not deps:
        return True
    if os.path.normcase(os.path.realpath(deps[0])) != os.path.normcase(os.path.realpath(src)):
        return True
    obj_mt = os.path.getmtime(obj)
    for dep in deps:
        try:
            if os.path.getmtime(dep) > obj_mt:
                return True
        except OSError:
            return True
    return False


def linux_loader_rpath(loader_lib):
    """-Wl,-rpath for the Vulkan loader dir: skipped for an AppImage bundle (the host supplies
    libvulkan.so.1, which the renderer dlopens) and when the directory has no shared library."""
    if os.environ.get("AFTERGLOW_BUNDLE_RUNTIME", "").strip():
        return []
    try:
        names = os.listdir(loader_lib)
    except OSError:
        return []
    if not any(".so" in n and os.path.isfile(os.path.join(loader_lib, n)) for n in names):
        return []
    return ["-Wl,-rpath," + loader_lib]


PROGRESS = None


def rsp_text(paths, forward=False):
    """link response file: GNU clang (llvm-mingw) reads backslashes as escapes, so Windows paths use forward slashes"""
    return "\n".join('"%s"' % (p.replace("\\", "/") if forward else p) for p in paths) + "\n"


def main():
    global PROGRESS
    args = parse_args()
    PROGRESS = args.progress_json
    progress.reset(PROGRESS)
    progress.watch_parent(lambda: PROGRESS)
    sys.path.insert(0, os.path.join(args.repo, "third_party", "a64-kit", "tools"))
    import toolchain
    win = toolchain.windows()
    win_msvc = WINDOWS and not toolchain.mingw()
    win_mingw = win and not win_msvc
    vk_dir = os.path.join(args.repo, "gpu", "vk")
    obj_dir = os.path.join(args.work, "vk_build", "obj_win" if win_mingw else "obj")
    os.makedirs(obj_dir, exist_ok=True)
    progress.cleanup_tmp(obj_dir)
    if args.static:
        out_so = os.path.join(args.work, "lib", "afterglow_vk.lib" if win_msvc else "libafterglow_vk.a")
    else:
        out_so = os.path.join(args.work, "afterglow_vk.dll" if (win_msvc or win_mingw) else
                              "afterglow_vk.dylib" if MAC else "afterglow_vk.so")

    vk_headers, spirv_headers, vma, vk_loader = (get_win_paths() if (win_msvc or win_mingw)
                                                 else get_mac_paths(args.repo) if MAC else get_nix_paths())

    includes = [
        "-I" + os.path.join(vk_dir, "compat"),
        "-I" + os.path.join(args.repo, "gpu", "compat"),
        "-I" + os.path.join(vk_dir, "eden"),
        "-I" + os.path.join(args.repo, "gpu", "third_party", "suyu"),
        "-I" + os.path.join(vk_dir, "sirit", "include"),
        "-I" + os.path.join(vk_dir, "sirit", "src"),
        "-I" + os.path.join(spirv_headers, "include"),
        "-I" + os.path.join(spirv_headers, "include", "spirv", "unified1"),
        "-I" + os.path.join(vk_headers, "include"),
        "-I" + os.path.join(vma, "include"),
        "-I" + vk_dir,
        *([] if (win_msvc or win_mingw) else ["-I" + os.path.join(args.repo, "host", "posix")]),
        "-I" + os.path.join(args.repo, "third_party", "stb"),
    ]

    win_cxx = os.environ.get("RX_MINGW_CXX") or (
        toolchain.find("clang++") if toolchain.mingw() else (shutil.which("x86_64-w64-mingw32-clang++") or "clang++")
    )
    win_target = toolchain.native_target() if toolchain.mingw() else ["--target=x86_64-w64-mingw32", "-fms-extensions"]
    if win_mingw:   # (-mcx16: the 16-byte CAS inline, as the MSVC target's -mcx16; llvm-mingw ships no libatomic)
        win_target = win_target + ["-mcx16"]
    if win_msvc:   # (static C and C++ runtime, as -static-libstdc++ on Linux: the DLL needs no runtime DLLs)
        cxx_flags = [
            "clang++", "--target=x86_64-pc-windows-msvc", "-fms-extensions", "-fms-runtime-lib=static",
            "-std=c++20", "-O2", "-g0",
            "-ffile-prefix-map=" + os.path.abspath(args.repo) + "=src",
            "-D_CRT_SECURE_NO_WARNINGS", "-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING",
            "-DAGVK_INCLUDES=2",
            "-DNDEBUG", "-Wno-everything"
        ] + includes
    elif win_mingw:
        cxx_flags = [win_cxx, "-std=c++20", "-O2", "-g0"] + win_target + [
            "-ffile-prefix-map=" + os.path.abspath(args.repo) + "=src",
            "-D_WIN32_WINNT=0x0A00", "-DVK_USE_PLATFORM_WIN32_KHR",
            "-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING", "-DAGVK_INCLUDES=2", "-DNDEBUG", "-Wno-everything"
        ] + includes
    else:
        cxx_flags = [
            "clang++", "-std=c++20", "-O2", "-g0", "-fPIC",
            "-ffile-prefix-map=" + os.path.abspath(args.repo) + "=src",
            "-D_GNU_SOURCE", "-DVK_NO_PROTOTYPES", "-DAGVK_BUILDING",
            "-DAGVK_INCLUDES=2",
            "-DNDEBUG", "-Wno-everything"
        ] + (["-D_DARWIN_C_SOURCE", "-mcpu=apple-m1"] if MAC else []) + includes
    cpp_srcs = []
    for sub in ("eden", os.path.join("sirit", "src")):
        for d, _, files in os.walk(os.path.join(vk_dir, sub)):
            cpp_srcs += [os.path.join(d, f) for f in files if f.endswith(".cpp")]
    cpp_srcs += [os.path.join(vk_dir, f) for f in os.listdir(vk_dir) if f.endswith(".cpp")]

    suyu_tex = os.path.join(args.repo, "gpu", "third_party", "suyu", "video_core", "textures")
    for f in ("astc.cpp", "decoders.cpp"):
        p = os.path.join(suyu_tex, f)
        if os.path.exists(p):
            cpp_srcs.append(p)

    c_srcs = [
        os.path.join(args.repo, "host", "posix", "win32_posix.c"),
        os.path.join(args.repo, "host", "posix", "gdi_posix.c"),
    ] if not (win_msvc or win_mingw) and not args.static else []   # (windows/system, and static: the host archive supplies them)

    scan = None
    if PROGRESS:
        scan_total = max(1, len(translator_sources(args.repo)) + len(cpp_srcs) + len(c_srcs))
        scan = progress.Compile(scan_total, scan_total, target=out_so, path=PROGRESS, step="scan")
    scan_batch = 0
    def _tick_scan():
        nonlocal scan_batch
        if scan is None:
            return
        scan_batch += 1
        if scan_batch >= 16:
            scan.add(scan_batch, count=scan_batch)
            scan_batch = 0
    stamp, stamp_files, stamp_bytes = translator_stamp(args.repo, stamp_flags(cxx_flags, args.repo),
                                                       on_file=_tick_scan if scan is not None else None)
    if scan is not None and scan_batch:
        scan.add(scan_batch, count=scan_batch)
        scan_batch = 0
    if args.stamp:
        print(f"shader stamp 0x{int(args.stamp, 0):016x} (given; the translator's {stamp_files} sources and its flags "
              f"hash to 0x{stamp:016x})")
        stamp = int(args.stamp, 0)
    else:
        print(f"shader stamp 0x{stamp:016x} (the translator's {stamp_files} sources, {stamp_bytes} bytes, and its flags)")
    pgo_gen = os.environ.get("AFTERGLOW_VK_PGO_GEN") == "1"
    pgo_use = os.environ.get("AFTERGLOW_VK_PGO_USE") or ""
    if pgo_gen:
        if args.static:
            sys.exit("error: AFTERGLOW_VK_PGO_GEN=1 is not supported with --static (no DLL link step for profile runtime)")
        print("VK PGO: INSTRUMENTED (AFTERGLOW_VK_PGO_GEN=1)")
    elif pgo_use:
        if not os.path.isfile(pgo_use):
            sys.exit(f"error: AFTERGLOW_VK_PGO_USE profile not found: {pgo_use}")
        print(f"VK PGO: OPTIMIZED ({pgo_use})")
    kind = platform_kind(win_msvc, win_mingw, MAC)
    vk_arch = resolve_vk_arch()
    use_lto = resolve_vk_lto(args.static, kind, compiler="clang++")
    # (stamp/version/PGO/arch/LTO are appended only after translator_stamp() ran: none enter the shader stamp)
    cxx_flags += post_stamp_flags(stamp, args.repo, pgo_gen=pgo_gen, pgo_use=pgo_use,
                                  vk_arch=vk_arch, use_lto=use_lto)
    if vk_arch:
        print(f"VK ARCH: -march={vk_arch}")
    if use_lto:
        print(f"VK LTO: thin (cache {lto_cache_dir(args.work)})")
    else:
        reason = "--static" if args.static else ("needs clang and lld" if kind == "linux" else "AFTERGLOW_VK_LTO")
        print(f"VK LTO: off ({reason})")
    print("afterglow " + version_flag(args.repo).split('"')[1])

    c_flags = [
        "clang", "-O2", "-g0", "-fPIC", "-D_GNU_SOURCE", "-Wno-everything",
        *(["-D_DARWIN_C_SOURCE"] if MAC else []),
        *(["-march=" + vk_arch] if vk_arch else []),
        *lto_compile_flags(use_lto),
        "-ffile-prefix-map=" + os.path.abspath(args.repo) + "=src",
        "-I" + os.path.join(args.repo, "host", "posix"),
        "-I" + os.path.join(args.repo, "third_party", "stb"),
    ]

    obj_ext = ".obj" if win_msvc else ".o"
    all_jobs = []
    for s in sorted(cpp_srcs):
        name = os.path.relpath(s, args.repo).replace(os.sep, "_")[:-4]
        obj = os.path.join(obj_dir, "vk_" + name + obj_ext)
        cmd = cxx_flags + ["-MD", "-MF", obj + ".d", "-c", s, "-o", obj]
        all_jobs.append((cmd, s, obj))

    for s in c_srcs:
        name = os.path.splitext(os.path.basename(s))[0]
        obj = os.path.join(obj_dir, "vk_posix_" + name + ".o")
        cmd = c_flags + ["-MD", "-MF", obj + ".d", "-c", s, "-o", obj]
        all_jobs.append((cmd, s, obj))

    flags_stamp_path = os.path.join(obj_dir, "flags.stamp")
    flags_stamp_val = flags_stamp_value(pgo_gen=pgo_gen, pgo_use=pgo_use, vk_arch=vk_arch,
                                        static=args.static, lto=use_lto)
    prev_flags_stamp = open(flags_stamp_path).read() if os.path.isfile(flags_stamp_path) else ""
    force_build = args.force or (prev_flags_stamp != flags_stamp_val)

    to_compile = []
    all_objs = []
    for idx, (cmd, s, obj) in enumerate(all_jobs, 1):
        all_objs.append(obj)
        if needs_build(s, obj, force_build):
            to_compile.append((cmd, s, obj))
        if scan is not None:
            scan_batch += 1
            if scan_batch >= 16 or idx == len(all_jobs):
                scan.add(scan_batch, count=scan_batch)
                scan_batch = 0

    print(f"Targets: {len(all_jobs)} ({len(to_compile)} to compile, {len(all_jobs) - len(to_compile)} up-to-date)")

    weights = {s: progress.weight(s) for _, s, _ in to_compile}
    prog = progress.Compile(len(to_compile), sum(weights.values()), target=out_so, jobs=args.jobs,
                            path=args.progress_json)   # (also with nothing due: the JSON must still reach the link)
    if to_compile:
        to_compile.sort(key=lambda j: -weights[j[1]])   # (biggest first: the shortest tail; all_objs keeps the link order)
        if args.jobs >= 2 and len(to_compile) > args.jobs:
            mid = len(to_compile) // 3
            to_compile[args.jobs - 1], to_compile[mid] = to_compile[mid], to_compile[args.jobs - 1]
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            futs = {ex.submit(compile_file, cmd, s, obj): s for cmd, s, obj in to_compile}
            for fut in concurrent.futures.as_completed(futs):
                ok, s, err, elap = fut.result()
                bname = os.path.basename(s)
                if not ok:
                    print(f"\n[FAIL] {bname} failed ({elap:.1f}s):\n{err}", file=sys.stderr)
                    sys.exit(1)
                print(f"{prog.add(weights[s])} Compiled {bname:25s} in {elap:.1f}s")
        print(f"Compilation finished in {prog.elapsed():.1f}s")
    if prev_flags_stamp != flags_stamp_val:
        with open(flags_stamp_path, "w") as f:
            f.write(flags_stamp_val)

    if args.static:
        print(f"Archiving {out_so} from {len(all_objs)} objects...")
        build_lib.make_archive(out_so, all_objs, win_msvc=win_msvc, mac=MAC)
        mb = os.path.getsize(out_so) / (1024 * 1024)
        print(f"Successfully archived {out_so} ({mb:.1f} MB)")
        getattr(prog, "finish")()   # (static archive: the compile phase is done; the link one is below)
        return

    print(f"Linking {out_so} from {len(all_objs)} objects...")
    rsp = os.path.join(args.work, "vk_build", "vk_objs.rsp")
    with open(rsp, "w") as f:
        f.write(rsp_text(all_objs, bool(toolchain.mingw())))
    lto_cache = lto_cache_dir(args.work)
    if use_lto:
        os.makedirs(lto_cache, exist_ok=True)
    lto_flags = lto_link_flags(kind, lto_cache, args.jobs, use_lto)

    if win_msvc:   # (the objects name their runtime libraries themselves; vcvars' LIB finds them; agvk_init is the one export)
        link_cmd = [
            "lld-link", "/nologo", "/dll", "/machine:x64", "/opt:ref", "/opt:icf", "/incremental:no",
            *lto_flags,
            "/implib:" + os.path.join(args.work, "vk_build", "afterglow_vk.lib"),
            "/map:" + os.path.join(args.work, "afterglow_vk.map"),   # (RX_VK_HANG_DUMP's offsets to functions)
            "@" + rsp,
            "kernel32.lib", "user32.lib", "gdi32.lib",
            "/out:" + out_so
        ]
        if pgo_gen:
            try:
                res_dir = subprocess.check_output([cxx_flags[0], "-print-resource-dir"], text=True).strip()
                prof_lib = os.path.join(res_dir, "lib", "windows", "clang_rt.profile-x86_64.lib")
                if os.path.isfile(prof_lib):
                    link_cmd.append(prof_lib)
                else:
                    link_cmd.append("clang_rt.profile-x86_64.lib")
            except Exception:
                link_cmd.append("clang_rt.profile-x86_64.lib")
    elif win_mingw:
        link_cmd = [win_cxx, "-shared"] + win_target + [
            *lto_compile_flags(use_lto),
            "-fuse-ld=lld", "-Wl,--gc-sections",
            *lto_flags,
            "-static",   # (libc++, libunwind and winpthread inside the DLL: no toolchain DLLs beside the game)
            *(["-fprofile-instr-generate"] if pgo_gen else []),
            "@" + rsp,
            "-lkernel32", "-luser32", "-lgdi32",
            "-o", out_so
        ]
    elif MAC:   # (the system linker; the executable's hos_* the module calls are found when it is loaded)
        loader_lib = os.path.join(vk_loader, "lib")
        link_cmd = [
            "clang++", "-dynamiclib", "-Wl,-dead_strip", "-undefined", "dynamic_lookup",
            *lto_compile_flags(use_lto),
            *lto_flags,
            *(["-fprofile-instr-generate"] if pgo_gen else []),
            "-Wl,-rpath," + loader_lib,
            "-L" + loader_lib,
            "@" + rsp,
            "-lpthread", "-lm",
            "-o", out_so
        ]
    else:
        loader_lib = os.path.join(vk_loader, "lib")
        link_cmd = [
            "clang++", "-fuse-ld=lld", "-shared",
            *lto_compile_flags(use_lto),
            *lto_flags,
            *(["-fprofile-instr-generate"] if pgo_gen else []),
            "-Wl,-Bsymbolic", "-Wl,--gc-sections",
            "-static-libstdc++", "-static-libgcc",
            *linux_loader_rpath(loader_lib),
            "-L" + loader_lib,
            "@" + rsp,
            "-ldl", "-lpthread", "-lm",
            "-o", out_so
        ]
    prog.linking()   # (the LTO link takes minutes: finished stays false until it succeeded)
    t_link = time.time()
    try:
        res = subprocess.run(link_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")
    except FileNotFoundError as e:   # (windows: no lld-link on PATH)
        res = subprocess.CompletedProcess(link_cmd, 1, "", str(e))
    if res.returncode != 0:
        # A failed link leaves the previous binary in place: say so loudly, on stdout as well as stderr, and
        # name the usual cause. 98% of these are a shell without the toolchain (see $D/wt/env.sh).
        detail = (res.stderr or "") + (res.stdout or "")
        note = ""
        try:
            st = os.stat(out_so)
            note = f"\nthe previous {os.path.basename(out_so)} is still in place, unchanged since {time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(st.st_mtime))}"
        except OSError:
            note = f"\n{os.path.basename(out_so)} does not exist: nothing was produced"
        hint = ("Hint: run scripts/build_vk_win.cmd, which sets up vcvars (LIB) and puts clang and lld-link on PATH.\n"
                if WINDOWS else
                f"Hint: put clang, lld and pkg-config on PATH first (and "
                f"LIBRARY_PATH); without lld the error is \"invalid linker name in argument '-fuse-ld=lld'\", "
                f"without pkg-config it is '-lSDL2' or ffmpeg undefined symbols.\n")
        banner = (f"\n*** LINK FAILED ***  {os.path.basename(out_so)} was NOT produced.{note}\n"
                  f"{detail.strip()}\n"
                  f"{hint}"
                  f"Exit code 1.\n")
        print(banner, file=sys.stderr)
        print(banner)
        sys.exit(1)

    mb = os.path.getsize(out_so) / (1024 * 1024)
    print(f"Successfully linked {out_so} ({mb:.1f} MB) in {time.time() - t_link:.2f}s")
    prog.finish()

if __name__ == "__main__":
    try:
        main()
    except SystemExit as e:
        if e.code not in (None, 0):
            progress.fail(PROGRESS, e.code if isinstance(e.code, int) else 1)
        raise
    except BaseException:
        progress.fail(PROGRESS, 1)
        raise
