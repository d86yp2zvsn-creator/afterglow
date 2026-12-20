"""Windows pieces of build.py (os.name == "nt"): the compiler target, the libraries pkg-config finds on Linux, the link.

Library folders come from the environment (scripts/win_env.cmd sets this PC's): AG_FFMPEG_DIR, AG_OPENSSL_DIR,
AG_SDL3_DIR (static SDL3, made into the SDL3.dll host/hos_sdl.c loads), AG_OPUS_SRC (opus source, built once) and
AG_ZSTD_SRC (zstd source, built once: host/dusk_fullmap.c's regulation edit) and AG_OOZ_SRC (ooz source, optional:
host/win/hos_kraken.cpp for HOS_NATIVE_DECOMP).
"""
import os
import re
import subprocess
import sys

import env

sys.path.insert(0, str(env.REPO / "third_party" / "a64-kit" / "tools"))
import toolchain  # noqa: E402

# host/posix files the Windows build compiles too: the SDL window, and stand-ins for parts neither build has
POSIX_ON_WINDOWS = ("display_sdl.c", "linux_stubs.c")
# what the static FFmpeg, OpenSSL and SDL3 libraries and the host call in Windows
SYSTEM_LIBS = ["ws2_32", "bcrypt", "crypt32", "user32", "gdi32", "advapi32", "shell32", "ole32", "oleaut32", "uuid",
               "winmm", "imm32", "version", "setupapi", "dinput8", "hid", "mfplat", "mfuuid", "strmiids", "secur32",
               "ntdll", "synchronization", "dwmapi", "shlwapi"]


def _dir(key):
    path = os.environ.get(key)
    if not path or not os.path.isdir(path):
        raise SystemExit("%s is not a folder (%r): run scripts\\build_win.cmd, or set it" % (key, path))
    return path


def target():
    # (-mcx16: the 16-byte compare-and-swap inline, which libatomic gives the Linux build; every x86-64-v2 CPU has it)
    return toolchain.native_target() + ["-mcx16"]


def tool(name):
    """clang/llvm tool name: llvm-mingw's (AFTERGLOW_MINGW/bin) under --mingw, else the name on PATH"""
    return toolchain.find(name) if toolchain.mingw() else name


def runtime_flags():
    """static C runtime: the MSVC target's option; llvm-mingw links its UCRT and static libc++/libunwind already"""
    return [] if toolchain.mingw() else ["-fms-runtime-lib=static"]


def gui_subsystem():
    """the Windows GUI subsystem (wWinMain): lld-link's option, or lld's MinGW driver's"""
    return ["-Wl,--subsystem,windows"] if toolchain.mingw() else ["-Wl,/subsystem:windows"]


def unicode_entry():
    """wmain/wWinMain entry: llvm-mingw's CRT selects it with -municode, the MSVC linker by the symbol itself"""
    return ["-municode"] if toolchain.mingw() else []


def gc_sections():
    """drop unreferenced functions so a test links only what it calls (llvm-mingw's ABI emits references to them)"""
    return ["-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"] if toolchain.mingw() else []


def unresolved_flags():
    """allow unresolved symbols in a partial link. MSVC's lld-link takes /FORCE:UNRESOLVED directly; llvm-mingw's ld.lld
    MinGW driver takes the COFF option through --Xlink=/FORCE:UNRESOLVED (a bare /FORCE:UNRESOLVED is a file name, and
    --unresolved-symbols=ignore-all is rejected as an unknown argument by the clang 23 ld.lld PE/COFF driver)."""
    return ["-Wl,--Xlink=/FORCE:UNRESOLVED"] if toolchain.mingw() else ["-Wl,/FORCE:UNRESOLVED"]


def cargo_exe(name):
    """a cargo-built launcher/test exe (MSVC release from tools\\launcher\\build_launcher.cmd, or a debug/GNU build),
    or None when none is there"""
    root = os.path.join(str(env.REPO), "tools", "launcher", "target")
    for triple in ("x86_64-pc-windows-msvc", "x86_64-pc-windows-gnullvm", "x86_64-pc-windows-gnu"):
        for profile in ("release", "debug"):
            path = os.path.join(root, triple, profile, name)
            if os.path.isfile(path):
                return path
    return None


def builtins_lib():
    """compiler-rt's builtins (libgcc's on Linux): __cpu_model for __builtin_cpu_supports"""
    r = subprocess.run([tool("clang")] + target() + ["--rtlib=compiler-rt", "-print-libgcc-file-name"], capture_output=True,
                       text=True, check=True)
    return r.stdout.strip()


def _run(cmd, **kw):
    print(" ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def opus(work):
    """opus.lib from AG_OPUS_SRC, built once into work/deps/opus (the static C runtime, as the game's)"""
    prefix = os.path.join(work, "deps", "opus")
    lib = os.path.join(prefix, "lib", "opus.lib")
    if not os.path.exists(lib):
        build = os.path.join(prefix, "build")
        _run(["cmake", "-S", _dir("AG_OPUS_SRC"), "-B", build, "-G", "Ninja", "-DCMAKE_C_COMPILER=clang",
              "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_INSTALL_PREFIX=" + prefix, "-DOPUS_BUILD_SHARED_LIBRARY=OFF",
              "-DOPUS_BUILD_TESTING=OFF", "-DOPUS_BUILD_PROGRAMS=OFF", "-DOPUS_STATIC_RUNTIME=ON",
              "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded"])
        _run(["cmake", "--build", build])
        _run(["cmake", "--install", build])
    return prefix


def zstd(work):
    """zstd.lib from AG_ZSTD_SRC's lib/common, compress and decompress, built once into work/deps/zstd"""
    prefix = os.path.join(work, "deps", "zstd")
    lib = os.path.join(prefix, "zstd.lib")
    if not os.path.exists(lib):
        src = os.path.join(_dir("AG_ZSTD_SRC"), "lib")
        objs = []
        os.makedirs(os.path.join(prefix, "obj"), exist_ok=True)
        for sub in ("common", "compress", "decompress"):
            for f in sorted(os.listdir(os.path.join(src, sub))):
                if f.endswith(".c"):
                    objs.append(os.path.join(prefix, "obj", sub + "_" + f[:-2] + ".o"))
                    subprocess.run(["clang"] + target() + ["-O2", "-g0", "-DZSTD_DISABLE_ASM", "-I" + src, "-c",
                                    os.path.join(src, sub, f), "-o", objs[-1]], check=True)
        _run(["llvm-lib", "/nologo", "/OUT:" + lib] + objs)
        print("zstd.lib: %d files" % len(objs))
    return lib


def ooz_src():
    """AG_OOZ_SRC when it holds ooz's kraken.cpp, else None"""
    src = os.environ.get("AG_OOZ_SRC")
    return src if src and os.path.isfile(os.path.join(src, "kraken.cpp")) else None


def ooz_cmd(obj):
    """the compile of host/win/hos_kraken.cpp (ooz inside) into obj (tests/win/native_decomp.py uses it too)"""
    wrapper = os.path.join(str(env.REPO), "host", "win", "hos_kraken.cpp")
    # (-DNDEBUG: ooz's asserts would put the source folder's path into the exe)
    return ["clang++"] + target() + ["-O2", "-g0", "-std=c++17", "-DNDEBUG", "-D_CRT_SECURE_NO_WARNINGS",
                                     "-I" + ooz_src(), "-c", wrapper, "-o", obj]


def ooz(work, make=True):
    """ooz.lib (host/win/hos_kraken.cpp: ooz's Kraken decoder for HOS_NATIVE_DECOMP) from AG_OOZ_SRC, built into
    work/deps/ooz when missing or older than hos_kraken.cpp; None without AG_OOZ_SRC (the build has no ooz then)"""
    if not ooz_src():
        return None
    prefix = os.path.join(work, "deps", "ooz")
    lib = os.path.join(prefix, "ooz.lib")
    wrapper = os.path.join(str(env.REPO), "host", "win", "hos_kraken.cpp")
    if make and (not os.path.exists(lib) or os.path.getmtime(lib) < os.path.getmtime(wrapper)):
        os.makedirs(prefix, exist_ok=True)
        obj = os.path.join(prefix, "hos_kraken.o")
        _run(ooz_cmd(obj))
        _run(["llvm-lib", "/nologo", "/OUT:" + lib, obj])
    return lib if os.path.exists(lib) else None


def sdl3_dll(work):
    """SDL3.dll beside the game from the static SDL3 library: every SDL_ function it defines, exported"""
    out = os.path.join(work, "SDL3.dll")
    static = os.path.join(_dir("AG_SDL3_DIR"), "lib", "libSDL3_static.lib")
    if os.path.exists(out) and os.path.getmtime(out) >= os.path.getmtime(static):
        return out
    nm = subprocess.run(["llvm-nm", "--defined-only", "--extern-only", static], capture_output=True, text=True, check=True)
    names = sorted({m.group(1) for m in re.finditer(r"^[0-9a-fA-F]+ T (SDL_\w+)$", nm.stdout, re.M)})
    deps = os.path.join(work, "deps", "sdl3")
    os.makedirs(deps, exist_ok=True)
    deffile = os.path.join(deps, "SDL3.def")
    with open(deffile, "w") as f:
        f.write("LIBRARY SDL3\nEXPORTS\n" + "".join("    %s\n" % n for n in names))
    _run(["lld-link", "/nologo", "/DLL", "/OUT:" + out, "/DEF:" + deffile, "/IMPLIB:" + os.path.join(deps, "SDL3.lib"),
          "/WHOLEARCHIVE:" + static, "/OPT:REF"] + ["%s.lib" % l for l in SYSTEM_LIBS if l not in ("ntdll",)])
    print("SDL3.dll: %d functions exported" % len(names))
    return out


def icon(work):
    """branding/afterglow-sigil.svg drawn by scripts/win/svg_icon.cpp (Direct2D) into work/deps/icon, once: afterglow.ico for
    the exe (its icon, which SDL's window class takes) and afterglow.png; None when it cannot, AG_WIN_ICON=0 skips"""
    if os.environ.get("AG_WIN_ICON", "1") == "0":
        return None
    svg, src = str(env.REPO / "branding" / "afterglow-sigil.svg"), str(env.REPO / "scripts" / "win" / "svg_icon.cpp")
    out = os.path.join(work, "deps", "icon")
    ico, png = os.path.join(out, "afterglow.ico"), os.path.join(out, "afterglow.png")
    step = "clang++ svg_icon.cpp"
    try:
        if os.path.exists(ico) and os.path.exists(png) and \
                min(os.path.getmtime(ico), os.path.getmtime(png)) >= max(os.path.getmtime(svg), os.path.getmtime(src)):
            return ico
        os.makedirs(out, exist_ok=True)
        tool = os.path.join(out, "svg_icon.exe")
        subprocess.run(["clang++"] + target() + ["-std=c++17", "-O2", "-g0", "-o", tool, src, "-ld2d1", "-lwindowscodecs",
                        "-lole32", "-lshlwapi"], check=True, capture_output=True, text=True)
        step = "svg_icon.exe"
        subprocess.run([tool, svg, ico, png], check=True, capture_output=True, text=True)
        print("Window icon: %s (in the exe) and %s" % (ico, png))
        return ico
    except (OSError, subprocess.CalledProcessError) as e:
        why = ((getattr(e, "stderr", None) or "") + (getattr(e, "stdout", None) or "")).strip() or str(e)
        print("Window icon skipped (%s): %s" % (step, why.splitlines()[0]))
        return None


# the UTF-8 code page for the process (Windows 10 1903 and newer): argv, getenv, fopen and the -A calls take UTF-8, so a
# user, game or install folder named outside the ANSI code page (Jürgen, Cyrillic, CJK) is reached whole
MANIFEST = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
</assembly>
"""


def resources(work, ico):
    """afterglow.res in work/deps/res for every link: the manifest above, and the icon when there is one (names relative
    to the folder: llvm-rc reads the .rc's strings as ASCII)"""
    out = os.path.join(work, "deps", "res")
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "afterglow.manifest"), "w", encoding="utf-8", newline="\r\n") as f:
        f.write(MANIFEST)
    with open(os.path.join(out, "afterglow.rc"), "w", encoding="ascii") as f:
        f.write('1 24 "afterglow.manifest"\n' + ('1 ICON "afterglow.ico"\n' if ico else ""))
    r = subprocess.run([tool("llvm-rc"), "/FO", "afterglow.res"] + (["/I", os.path.dirname(ico)] if ico else []) + ["afterglow.rc"],
                       cwd=out, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("llvm-rc failed in %s: %s" % (out, ((r.stderr or "") + (r.stdout or "")).strip()))
    return os.path.join(out, "afterglow.res")


def deps(work, make=True):
    """(cflags, link libraries) for the host and the link, as pkg-config gives them on Linux; make: build opus,
    SDL3.dll and the icon when missing, and the exe's resources"""
    ffmpeg, openssl = _dir("AG_FFMPEG_DIR"), _dir("AG_OPENSSL_DIR")
    opus_dir = opus(work) if make else os.path.join(work, "deps", "opus")
    if make:
        sdl3_dll(work)
    zstd_lib = zstd(work) if make else os.path.join(work, "deps", "zstd", "zstd.lib")
    cflags = ["-I" + os.path.join(ffmpeg, "include"), "-I" + os.path.join(openssl, "include"),
              "-I" + os.path.join(opus_dir, "include", "opus"),
              "-I" + os.path.join(_dir("AG_ZSTD_SRC"), "lib"), "-DHOS_HAVE_ZSTD"]
    libs = [os.path.join(ffmpeg, "lib", l + ".lib") for l in ("avcodec", "swscale", "swresample", "avutil")]
    libs += [os.path.join(openssl, "lib", l + ".lib") for l in ("libssl", "libcrypto")]
    libs += [os.path.join(opus_dir, "lib", "opus.lib"), zstd_lib, builtins_lib()]
    ooz_lib = ooz(work, make)   # (HOS_NATIVE_DECOMP: host/hos_decomp.c)
    if ooz_lib:
        cflags.append("-DHOS_HAVE_OOZ")
        libs.append(ooz_lib)
    # (the .res is a link input like the libraries: the console and GUI exes both get it)
    return cflags, libs + ([resources(work, icon(work))] if make else [])


def link_cmd(rsp_path, exe_path, libs):
    # (build.py writes the response file with backslash paths: Windows quoting, not GNU's, reads them)
    # (ooz's C++ new[]/delete[] come from the static C++ runtime, like the launcher's build.rs: build.py compiles it /MT)
    return ([tool("clang")] + target() + ["--rsp-quoting=windows", "-fuse-ld=lld", "@" + rsp_path, "-o", exe_path] + libs +
            ["-llibcpmt"] + ["-l" + l for l in SYSTEM_LIBS] +
            ["-Wl,/SUBSYSTEM:WINDOWS", "-Wl,/ENTRY:mainCRTStartup", "-Wl,/STACK:0x800000"])
