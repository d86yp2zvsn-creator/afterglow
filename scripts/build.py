#!/usr/bin/env python3
"""Build afterglow native executable from lifted C and host runtime."""
import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
import threading
import time
import env
import progress
import re
import build_lib

WIN = os.name == "nt"   # (Windows: scripts/win_build.py has the target, the libraries and the link)
MAC = sys.platform == "darwin"   # (Apple silicon, Homebrew, the system linker)
if WIN:
    import win_build
    from win_build import POSIX_ON_WINDOWS

def rsp_text(paths, forward=False):
    """link response file: GNU clang (llvm-mingw) reads backslashes as escapes, so Windows paths use forward slashes"""
    return "\n".join('"%s"' % (p.replace("\\", "/") if forward else p) for p in paths) + "\n"


def mac_jobs():
    """(macOS) one job per 4 GB of memory, at most one per core"""
    mem = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    return max(1, min(os.cpu_count() or 1, mem >> 32))


def parse_args():
    env_opt = os.environ.get("BUILD_CHUNK_OPT", "O2").upper()
    default_chunk_opt = env_opt if env_opt in ("O1", "O2") else "O2"
    p = argparse.ArgumentParser(description="Compile and link afterglow")
    p.add_argument("--work", default=env.WORK_DIR)
    p.add_argument("--host", default=str(env.REPO / "host"))
    p.add_argument("--jobs", "-j", type=int, default=mac_jobs() if MAC else 12)
    p.add_argument("--force", action="store_true", help="Recompile all files")
    p.add_argument("--chunk-opt", choices=["O1", "O2", "o1", "o2"], default=default_chunk_opt,
                   help="Optimization level for lifted chunks: O2 (default, adds -march=x86-64-v3) or O1")
    p.add_argument("--dry-run", "-n", action="store_true", help="Print compilation commands without running them")
    p.add_argument("--runtime-only", action="store_true",
                   help="(make_bundle.py, --lib) the gen holds the lifter's runtime files and no game chunks: with --dry-run "
                        "print the commands without looking for the ENTRY_HOOK, texpool or A62 fix5 sites a real gen has")
    p.add_argument("--lib", action="store_true",
                   help="build the library split: <work>/lib/libafterglow_host.a (afterglow_host.lib on MSVC) from the host, "
                        "plus its export files; with a game gen also <work>/afterglow_game.so/.dylib/.dll")
    p.add_argument("--progress-json", metavar="PATH", default=os.environ.get(progress.ENV) or None,
                   help="also write the compile's progress, ETA included, to PATH as JSON, rewritten per file "
                        "(also " + progress.ENV + ")")
    p.add_argument("--check", action="store_true",
                   help="print {compile, relink, gen_changed, version_changed} as JSON and stop: what a build would do "
                        "now, without compiling, linking or writing anything under --work")
    return p.parse_args()

def compile_file(cmd, src, obj):
    t0 = time.time()
    # drop the old depfile first so a failed compile cannot leave a stale one behind
    try:
        os.remove(obj + ".d")
    except OSError:
        pass
    res = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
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
        with open(depfile, "r", encoding=sys.getfilesystemencoding(), errors="surrogateescape") as f:
            return parse_deps(f.read())
    except OSError:
        return None


def parse_deps(text):
    text = text.replace("\\\n", " ")
    sep = ": " if WIN else ":"   # (Windows: the target's drive letter has a colon of its own)
    if sep not in text:
        return None
    text = text.split(sep, 1)[1]
    text = text.replace("\\ ", "\x00")  # keep escaped spaces inside a path
    deps = []
    for dep in text.split():
        dep = dep.replace("\x00", " ")
        if len(dep) > 1 and dep[0] == '"' and dep[-1] == '"':
            dep = dep[1:-1]
        deps.append(dep)
    return deps


def build_version(host_dir, gen_dir):
    """'<branch> <commit>[+mod] gen <stamp>': the source tree's branch and commit (+mod: host/ has uncommitted changes)
    and the lift's gen stamp (<exe>.build.json "gen")"""
    import build_speed
    def git(*a):
        r = subprocess.run(["git", "-C", host_dir] + list(a), capture_output=True, text=True, timeout=30)
        return r.stdout.strip() if r.returncode == 0 else ""
    try:
        commit = git("rev-parse", "--short=10", "HEAD")
        branch = git("rev-parse", "--abbrev-ref", "HEAD")
        mod = git("status", "--porcelain", "--untracked-files=no", "--", ".")
    except (OSError, subprocess.SubprocessError):
        commit = branch = mod = ""
    src = ("%s %s%s" % (branch, commit, "+mod" if mod else "")).strip() if commit else "nogit"
    return "%s gen %s" % (src, build_speed.gen_stamp(gen_dir))


def version_header(host_dir, gen_dir):
    version = build_version(host_dir, gen_dir)
    print("Build: version " + version)
    return '#define AFTERGLOW_VERSION "%s"\n' % version.replace("\\", "/").replace('"', "'")


def write_version(host_dir, gen_dir, build_dir, dry_run, check=False, text=None):
    """<build_dir>/afterglow_version.h (host/hos_version.h reads it: log line 1, LichiiHost.emulator_version), rewritten
    only when the version changed; host_key puts its text in hos_main.o / hos_plugin.o's keys. check: no write,
    report whether it would change (--check)"""
    text = text or version_header(host_dir, gen_dir)
    path = os.path.join(build_dir, "afterglow_version.h")
    old = open(path).read() if os.path.exists(path) else None
    changed = old != text
    if not dry_run and not check:
        os.makedirs(build_dir, exist_ok=True)
        if changed:
            with open(path, "w") as f:
                f.write(text)
    return build_dir, changed


def needs_build(src, obj, force=False, key=None):
    """True when obj must be recompiled: source newer, object missing, depfile missing, or any header listed in the
    depfile missing or newer than obj. With a key it is current when the stamp matches and no depfile header that exists
    is newer (a seeded object has no .d, or one naming another tree)."""
    if key and not force:
        # (the depfile catches headers outside the key dirs, such as gpu/vk/vk_api.h)
        if not (os.path.exists(obj) and stamp_ok(obj, key)):
            return True
        obj_mt = os.path.getmtime(obj)
        return any(os.path.exists(d) and os.path.getmtime(d) > obj_mt for d in (read_depfile(obj + ".d") or [])[1:])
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


# ---- content-keyed object cache (AFTERGLOW_OBJCACHE=<dir>, off by default) ---------------
# From Hookshot nx2/build.py (GPL-3.0, LICENSE): object_key, the <obj>.sha1 stamp, cache_put. Unset = today.
OBJ_CACHE = os.environ.get("AFTERGLOW_OBJCACHE", "")
HEADER_EXTS = (".h", ".hpp", ".hh", ".hxx", ".inc", ".inl", ".ipp", ".tpp")
ROOTS = ()      # (set in main: the tree's own path prefixes, normalized out of the flags)


def sha1_of(*parts):
    h = hashlib.sha1(usedforsecurity=False)
    for p in parts:
        h.update(p)
    return h.hexdigest()


def flag_text(flags):
    """The flags with this tree's own paths normalized, so two work dirs build the key: include paths stay
    (a moved toolchain or a new -I still changes the key, only the tree's location does not)."""
    out = []
    for f in flags:
        for r in ROOTS:
            f = f.replace(r, "<root>")
        out.append(f)
    return " ".join(out)


def header_text(dirs):
    """Every header under the include dirs, by relative name and contents, recursively: host/posix, third_party/ooz
    and stb keep them in subdirectories, and a depfile is not an option (a fresh dir has none, a seed names another)."""
    h = hashlib.sha1(usedforsecurity=False)
    for d in dirs:
        for root, subdirs, files in os.walk(d):
            subdirs.sort()
            for n in sorted(files):
                if not n.lower().endswith(HEADER_EXTS):
                    continue
                p = os.path.join(root, n)
                try:
                    with open(p, "rb") as f:
                        h.update(os.path.relpath(p, d).encode() + b"\0" + f.read() + b"\0")
                except OSError:
                    continue
    return h.hexdigest().encode()


def object_key(src, flags, dep_dirs):
    """What an object depends on: the source the build compiles (a hooked chunk's spliced copy), the flags, the
    headers. None when the source cannot be read (the compile then fails with the real reason)."""
    try:
        with open(src, "rb") as f:
            content = f.read()
    except OSError:
        return None
    return sha1_of(content, b"\0", flag_text(flags).encode(), b"\0", header_text(dep_dirs))


_mm_warned = threading.Lock()   # (held once the -MM failure line is printed: one line a run)


def include_text(cmd, skip=()):
    """The contents of every non-system header cmd's compile reads, in include order (clang -MM), or None; headers
    under a skip prefix are left out"""
    flags = cmd[:cmd.index("-MD")]
    src = cmd[cmd.index("-c") + 1]
    try:
        # (paths decode as open() encodes them: UTF-8 on Windows, raw bytes kept under a C locale)
        r = subprocess.run(flags + ["-MM", src], capture_output=True, encoding=sys.getfilesystemencoding(),
                           errors="surrogateescape")
    except OSError as e:
        r = subprocess.CompletedProcess(flags, 1, "", str(e))
    deps = parse_deps(r.stdout) if r.returncode == 0 else None
    if not deps:
        if _mm_warned.acquire(blocking=False):
            print(f"Host keys: -MM failed for {os.path.basename(src)}, using the include-dir walk: "
                  f"{(r.stderr.strip().splitlines() or ['no output'])[0]}")
        return None
    h = hashlib.sha1(usedforsecurity=False)
    skip = tuple(os.path.normcase(os.path.abspath(p)) for p in skip)
    for d in (d for d in deps[1:] if not os.path.normcase(os.path.abspath(d)).startswith(skip or ("\0",))):
        try:
            with open(d, "rb") as f:
                h.update(f.read() + b"\0")
        except OSError:
            return None
    return h.hexdigest().encode()


def host_key(src, flags, dep_dirs, version, cmd=None):
    """A host object's key, cache or not: package installs keep old mtimes (1970 in the AppImage), so content decides.
    With cmd the headers are what the compiler reads (../gpu/vk too); without, or when -MM fails, the dep_dirs walk."""
    try:
        with open(src, "rb") as f:
            body = f.read()
    except OSError:
        return None
    inc = include_text(cmd) if cmd else None
    key = sha1_of(body, b"\0", flag_text(flags).encode(), b"\0", inc or header_text(dep_dirs))
    # shortcut: --check reads the old version header, so only direct includers see a new version there; -MM covers the rest at build time
    if key and (b'"hos_version.h"' in body or b'"afterglow_version.h"' in body):
        key = sha1_of(key.encode(), b"\0", version.encode())
    return key


def job_key(src, flags, dep_dirs):
    """The key for a job when the cache is on, else None: unset means every path below is skipped."""
    return object_key(src, flags, dep_dirs) if OBJ_CACHE else None


def cache_path(key):
    return os.path.join(OBJ_CACHE, key + ".o")


def stamp_ok(obj, key):
    try:
        with open(obj + ".sha1") as f:
            return f.read().strip() == key
    except OSError:
        return False


def write_stamp(obj, key):
    with open(obj + ".sha1", "w") as f:
        f.write(key)


def copy_by_rename(src, dst):
    tmp = dst + ".tmp%d" % os.getpid()
    try:
        shutil.copyfile(src, tmp)
        os.replace(tmp, dst)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise


def cache_put(obj, key):
    """Copy the object and its depfile into the cache under its key. Never a hard link (clang truncates -o in place, so
    a linked entry would be corrupted by the next recompile), never a half-written name (it appears by rename)."""
    os.makedirs(OBJ_CACHE, exist_ok=True)
    dst = cache_path(key)
    if os.path.exists(dst):
        return
    if os.path.exists(obj + ".d"):   # (the .d first: an entry whose .o exists is complete)
        copy_by_rename(obj + ".d", dst[:-2] + ".d")
    copy_by_rename(obj, dst)


def cache_get(obj, key):
    """Put the cached object and its depfile in place; True when there was one."""
    src = cache_path(key)
    if not os.path.exists(src):
        return False
    copy_by_rename(src, obj)
    if os.path.exists(src[:-2] + ".d"):
        copy_by_rename(src[:-2] + ".d", obj + ".d")
    elif os.path.exists(obj + ".d"):
        os.remove(obj + ".d")   # (a depfile of the object it replaced)
    return True


def compile_job(cmd, src, obj, key, force=False):
    """compile_file, but a cache hit is not compiled and a compile is stored (both only when the knob is on).
    --force recompiles: seeding would hand back the very object force is asked to replace."""
    if key and OBJ_CACHE and not force and cache_get(obj, key):
        write_stamp(obj, key)
        return "seeded", src, None, 0.0
    ok, src, err, elap = compile_file(cmd, src, obj)
    if ok and key:
        write_stamp(obj, key)
        if OBJ_CACHE:
            cache_put(obj, key)
    return ("compiled" if ok else "failed"), src, err, elap

# ---- (T137) a chunk object carries the ENTRY_HOOKs it was compiled with ---------------------------------------
# The spliced copy's stamp line is only read when the copy is regenerated: needs_build() compares the plain chunk
# with an object the copy produced, and mtime answers "up-to-date" for a chunk whose hooks have since gone. The link
# then keeps the old entry_0x<addr> call -- undefined when the hook was dropped, silently wrong when it moved. Every
# chunk object records its own hook set (the addresses and the md5 of the host .c that defines each call) in
# <obj>.hookkey beside the .o, so a changed set recompiles exactly the chunks whose calls changed.
HOOKKEY_SUFFIX = ".hookkey"


def _host_file_md5(where):
    """md5 of the host .c named by a collect_entry_hooks() "file:line" value; "missing" when it cannot be read."""
    path = where.rsplit(":", 1)[0]
    try:
        with open(path, "rb") as fh:
            return hashlib.md5(fh.read()).hexdigest()
    except OSError:
        return "missing"


def hook_keys(located, hooks):
    """{chunk basename: key} for the chunks an ENTRY_HOOK writes into. One line per call: the address and the md5 of
    the host file that defines it, so a dropped hook, a moved hook or an edited definer moves the key of exactly that
    chunk. A chunk with no call is absent, i.e. its key is ""."""
    by_chunk = {}
    for addr, (path, _line) in located.items():
        base = os.path.splitext(os.path.basename(path))[0]
        by_chunk.setdefault(base, []).append("H 0x%08x %s" % (addr, _host_file_md5(hooks[addr])))
    return {base: "\n".join(sorted(lines)) for base, lines in by_chunk.items()}


def read_hook_key(obj):
    """The key <obj>.hookkey records, or None when the object carries none: an object older than the key, i.e. one
    whose hook set is unknown."""
    try:
        with open(obj + HOOKKEY_SUFFIX) as fh:
            return fh.read()
    except OSError:
        return None


def write_hook_key(obj, key):
    with open(obj + HOOKKEY_SUFFIX, "w") as fh:
        fh.write(key)


def needs_build_hooked(src, obj, key, force=False, cache_key=None):
    """needs_build() plus the chunk's hook key: an object built from a spliced copy is rebuilt when its key no longer
    matches, even though its mtime and depfile say up-to-date. A missing key is unknown, so it rebuilds once -- the
    object cannot say which calls it carries."""
    return needs_build(src, obj, force, cache_key) or read_hook_key(obj) != key


# ---- ENTRY_HOOK(addr) (host/hos.h:44-47): splice `if (entry_0x<addr>(c)) return;` into the lifted function --------
# The hook body is ordinary host code (the macro makes `int entry_0x<addr>(Ctx *c)`); build.py only has to call it at
# the function's entry. The chunk is copied to <build>/sa/gen_hooked/, the call is inserted there, and the copy is
# compiled under the original object name, so one chunk recompiles and the link order does not move.
ENTRY_HOOK_RE = re.compile(r"^\s*ENTRY_HOOK\(\s*(0x[0-9a-fA-F]{1,8})\s*\)")


def collect_entry_hooks(host_dirs):
    """{addr: "file:line"} for every ENTRY_HOOK(0x........) in the host sources (never in a header or a #define)."""
    hooks = {}
    for d in host_dirs:
        if not os.path.isdir(d):
            continue
        for f in sorted(os.listdir(d)):
            if not f.endswith(".c"):
                continue
            path = os.path.join(d, f)
            try:
                with open(path, errors="replace") as fh:
                    for i, line in enumerate(fh, 1):
                        if line.lstrip().startswith("#"):
                            continue
                        m = ENTRY_HOOK_RE.match(line)
                        if m:
                            addr = int(m.group(1), 16)
                            if addr in hooks:
                                sys.exit(f"ENTRY_HOOK(0x{addr:08x}): defined twice, {hooks[addr]} and {path}:{i}")
                            hooks[addr] = f"{path}:{i}"
            except OSError:
                continue
    return hooks


def locate_entry_functions(gen_dir, addrs):
    """{addr: (file, line)}: the one code_*.c that defines void f_<addr>(Ctx *...). Hard error on 0 or >1."""
    if not addrs:
        return {}
    # (scanned here, not through `grep -H`: grep is not on every PATH, and its `path:line:text` needs a POSIX path)
    pat = re.compile(("^void f_(%s)\\(" % "|".join("%08x" % a for a in addrs)).encode(), re.M)
    chunks = [os.path.join(gen_dir, f) for f in sorted(os.listdir(gen_dir))
              if f.startswith("code_") and f.endswith(".c")]
    found = {}
    for path in chunks:
        with open(path, "rb") as fh:
            data = fh.read()
        for m in pat.finditer(data):
            end = data.find(b"\n", m.start())
            if not data[m.start():end if end >= 0 else len(data)].rstrip().endswith(b"{"):
                continue                             # (a definition: declarations end with ");")
            addr = int(m.group(1).decode(), 16)
            found.setdefault(addr, []).append((path, data.count(b"\n", 0, m.start()) + 1))
    out = {}
    for addr in addrs:
        hits = found.get(addr, [])
        if len(hits) != 1:
            sys.exit(f"ENTRY_HOOK(0x{addr:08x}): expected one definition of f_{addr:08x} in {gen_dir}, "
                     f"found {len(hits)}: {hits}")
        out[addr] = hits[0]
    return out


def build_hooked_chunks(gen_dir, hook_dir, hooks, located=None, write=True, changed=None):
    """{chunk basename: spliced copy} for the chunks that carry an entry hook. write=False (--check) only names them;
    changed collects the copies that would be (re)written, so --check counts their objects as compiling."""
    if located is None:                                    # (T137) one locate pass feeds the copies and the keys
        located = locate_entry_functions(gen_dir, sorted(hooks))
    if write:
        os.makedirs(hook_dir, exist_ok=True)
    by_chunk = {}
    for addr, (path, line) in located.items():
        by_chunk.setdefault(path, []).append((addr, line))
    out = {}
    for path, entries in by_chunk.items():
        base = os.path.splitext(os.path.basename(path))[0]
        dst = os.path.join(hook_dir, base + ".c")
        stamp = "/* build.py v3: %s from %s (%d bytes) */" % (
            " ".join("ENTRY_HOOK(0x%08x)" % a for a, _ in sorted(entries)),
            os.path.basename(path), os.path.getsize(path))
        fresh = False
        try:
            with open(dst) as fh:
                fresh = fh.readline().rstrip("\n") == stamp and os.path.getmtime(dst) >= os.path.getmtime(path)
        except OSError:
            pass
        if not fresh and changed is not None:
            changed.append(dst)
        if not fresh and write:
            with open(path, errors="replace") as fh:
                lines = fh.read().splitlines(keepends=True)
            for addr, line in sorted(entries, reverse=True):      # (back to front: the line numbers stay valid)
                head = lines[line - 1]
                if not head.rstrip().endswith("{"):
                    sys.exit(f"ENTRY_HOOK(0x{addr:08x}): {path}:{line} is not a one-line function head: {head!r}")
                lines[line - 1:line] = ["int entry_0x%08x(Ctx *c);\n" % addr,
                                         head,
                                         "  if (entry_0x%08x(c)) return;\n" % addr]
            with open(dst, "w") as fh:
                fh.write(stamp + "\n")
                fh.writelines(lines)
            os.utime(dst)                                          # (newer than the .o: exactly this chunk rebuilds)
        out[base] = dst
        print(f"ENTRY_HOOK: {', '.join('0x%08x' % a for a, _ in sorted(entries))} -> {os.path.basename(dst)} "
              f"(from {os.path.basename(path)})")
    return out


# ---- HOS_FIX_A62=5 (default off): guard the +320 deref in f_84452280 and the slot+8 call in f_84568500
A62_FIX5_SITES = (
    # (chunk marker, needle, inserted text, label)
    ("void f_84452280(Ctx *__restrict", "L_8445385c:;",
     "    if (hos_a62_fix5_sub(c)) { goto L_8445388c; }\n", "sub L_8445385c (NULL +320)"),
    ("void f_84568500(Ctx *__restrict", "c->x[2]=recomp_load64(c,c->x[20] + 22480);",
     "    if (hos_a62_fix5_vcall(c)) { goto L_845686c8; }\n", "vcall :226807 (NULL 0x57d0)"),
)


def _write_if_changed(dst, src, content, write=True):
    """False when dst already holds content and is as new as src; else write it (unless not write) and return True."""
    try:
        if os.path.getmtime(dst) >= os.path.getmtime(src):
            with open(dst, "r", errors="replace") as fh:
                if fh.read() == content:
                    return False
    except OSError:
        pass
    if write:
        with open(dst, "w") as fh:
            fh.write(content)
    return True


def scan_chunks(gen_dir, addrs, on_chunk=None):
    """Single-pass scan over code_*.c for ENTRY_HOOK defs, f_81c11d30 and A62_FIX5 markers."""
    pat = re.compile(("^void f_(%s)\\(" % "|".join("%08x" % a for a in addrs)).encode(), re.M) if addrs else None
    a62_markers = [(m, m.encode()) for m, _, _, _ in A62_FIX5_SITES]
    texpool_b = TEXPOOL_FUNC.encode()
    chunks = [os.path.join(gen_dir, f) for f in sorted(os.listdir(gen_dir))
              if f.startswith("code_") and f.endswith(".c")]
    found, texpool_src, a62_srcs = {}, None, {}
    for path in chunks:
        with open(path, "rb") as fh:
            data = fh.read()
        if pat is not None:
            for m in pat.finditer(data):
                end = data.find(b"\n", m.start())
                if not data[m.start():end if end >= 0 else len(data)].rstrip().endswith(b"{"):
                    continue
                addr = int(m.group(1).decode(), 16)
                found.setdefault(addr, []).append((path, data.count(b"\n", 0, m.start()) + 1))
        if texpool_src is None and texpool_b in data:
            texpool_src = path
        for marker, marker_b in a62_markers:
            if marker not in a62_srcs and marker_b in data:
                a62_srcs[marker] = path
        if on_chunk is not None:
            on_chunk(len(data))
    located = {}
    for addr in addrs:
        hits = found.get(addr, [])
        if len(hits) != 1:
            sys.exit(f"ENTRY_HOOK(0x{addr:08x}): expected one definition of f_{addr:08x} in {gen_dir}, "
                     f"found {len(hits)}: {hits}")
        located[addr] = hits[0]
    return located, texpool_src, a62_srcs


def build_a62_fix5_chunks(gen_dir, hook_dir, src_paths, already=None, write=True, changed=None):
    """{chunk basename: spliced copy} for the chunks holding f_84452280 and f_84568500."""
    already = dict(already or {})
    out = {}
    for marker, needle, text, label in A62_FIX5_SITES:
        src = src_paths.get(marker)
        if src is None:
            sys.exit("A62 fix5: no chunk defines %r in %s" % (marker, gen_dir))
        base = os.path.splitext(os.path.basename(src))[0]
        src = already.get(base, src)
        if not os.path.exists(src):
            src = src_paths[marker]
        with open(src, errors="replace") as fh:
            lines = fh.read().splitlines(keepends=True)
        if any("hos_a62_fix5_" in l for l in lines):
            sys.exit("A62 fix5: %s already carries a splice" % src)
        inc = next((i for i, l in enumerate(lines) if l.startswith("#include")), None)
        if inc is None:
            sys.exit("A62 fix5: no #include in %s" % src)
        protos = "int hos_a62_fix5_sub(Ctx *c);\nint hos_a62_fix5_vcall(Ctx *c);\n"
        lines.insert(inc + 1, protos)
        hits = [i for i, l in enumerate(lines) if _offset_form(l.strip()) == _offset_form(needle)]
        if len(hits) != 1:
            sys.exit("A62 fix5: %d matches for %r in %s (need 1)" % (len(hits), needle, src))
        if needle.endswith(":;"):
            # the guard goes right after the label, so both entries into L_8445385c (:270563 and the
            # :270570 load that faults) pass it; that is the placement CRASH76 arms 77b/77c ran.
            lines.insert(hits[0] + 1, text)
        else:
            lines.insert(hits[0], text)
        if write:
            os.makedirs(hook_dir, exist_ok=True)
        dst = os.path.join(hook_dir, base + ".c")
        content = "/* A62 fix5 (%s) in %s */\n" % (label, os.path.basename(src)) + "".join(lines)
        if _write_if_changed(dst, src, content, write=write) and changed is not None:
            changed.append(dst)
        print("A62 fix5: %s (from %s): %s" % (os.path.basename(dst), os.path.basename(src), label))
        out[base] = dst
    return out


def _mingw_ar(toolchain):
    """the archiver for the MinGW static zstd library: llvm-ar from the toolchain, else the host's ar"""
    for name in ("llvm-ar", "ar"):
        candidate = toolchain.find(name)
        if candidate and os.path.isfile(candidate):
            return candidate
        candidate = shutil.which(name)
        if candidate:
            return candidate
    raise SystemExit("zstd: no llvm-ar or ar found to archive libzstd.a (llvm-mingw or binutils)")


def mingw_zstd(work, cc, make=True):
    """(cflags, libzstd.a) for the MinGW host's regulation editor (host/dusk_fullmap.c) from AG_ZSTD_SRC's
    lib/common, compress and decompress, built once into <work>/deps/zstd (like win_build.zstd for MSVC); None when
    AG_ZSTD_SRC is unset or is not a zstd source tree."""
    zstd_src = os.environ.get("AG_ZSTD_SRC", "")
    if not zstd_src:
        return None
    src = os.path.join(zstd_src, "lib")
    if (not os.path.isfile(os.path.join(src, "zstd.h")) or
            not all(os.path.isdir(os.path.join(src, d)) for d in ("common", "compress", "decompress"))):
        print("Warning: AG_ZSTD_SRC=%r is missing lib/zstd.h or lib/{common,compress,decompress}; "
              "building without zstd (HOS_HAVE_ZSTD)" % (zstd_src,), file=sys.stderr)
        return None
    prefix = os.path.join(work, "deps", "zstd")
    lib = os.path.join(prefix, "libzstd.a")
    cflags = ["-I" + src, "-DHOS_HAVE_ZSTD"]
    if make and not os.path.exists(lib):
        tools_dir = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                                 "third_party", "a64-kit", "tools")
        if tools_dir not in sys.path:
            sys.path.insert(0, tools_dir)
        import toolchain
        obj_dir = os.path.join(prefix, "obj")
        os.makedirs(obj_dir, exist_ok=True)
        jobs = []
        for sub in ("common", "compress", "decompress"):
            for f in sorted(os.listdir(os.path.join(src, sub))):
                if f.endswith(".c"):
                    jobs.append((os.path.join(src, sub, f),
                                 os.path.join(obj_dir, sub + "_" + f[:-2] + ".o")))

        def compile_one(job):
            cpath, obj = job
            cmd = cc + ["-O2", "-g0", "-DZSTD_DISABLE_ASM", "-I" + src, "-c", cpath, "-o", obj]
            r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if r.returncode:
                raise SystemExit("zstd compile failed: %s\n%s%s" % (" ".join(cmd), r.stdout, r.stderr))
            return obj

        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, min(len(jobs), os.cpu_count() or 1))) as ex:
            objs = list(ex.map(compile_one, jobs))
        ar = _mingw_ar(toolchain)
        os.makedirs(prefix, exist_ok=True)
        cmd = [ar, "rcs", lib] + objs
        r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if r.returncode:
            try:
                os.remove(lib)
            except OSError:
                pass
            raise SystemExit("zstd archive failed: %s\n%s%s" % (" ".join(cmd), r.stdout, r.stderr))
        print("libzstd.a: %d files" % len(objs))
    return cflags, lib


def bundled_runtime_dir():
    """AFTERGLOW_BUNDLE_RUNTIME: the AppImage's usr/lib, set by AppRun; empty in a source checkout."""
    return os.environ.get("AFTERGLOW_BUNDLE_RUNTIME", "").strip()


def linux_static_libgcc():
    """-static-libgcc for a bundled runtime so afterglow needs no libgcc_s.so.1."""
    return ["-static-libgcc"] if bundled_runtime_dir() else []


def linux_rpath_flags(pkg_libs):
    """-Wl,-rpath flags for the Linux link: with a bundled runtime the game finds its libraries
    beside the binary ($ORIGIN/lib), never at pkg-config's /tmp/.mount_* or sysroot paths."""
    if bundled_runtime_dir():
        return ["-Wl,-rpath,$ORIGIN/lib"]
    return [f"-Wl,-rpath,{arg[2:]}" for arg in pkg_libs if arg.startswith("-L")]


def copy_bundled_runtime(runtime_dir, work_dir):
    """Copy runtime_dir's *.so* (real files and SONAME symlinks) into <work_dir>/lib and return
    the number of entries copied. Symlinks stay relative to the library folder."""
    runtime = os.path.abspath(runtime_dir)
    if not os.path.isdir(runtime):
        print(f"Warning: AFTERGLOW_BUNDLE_RUNTIME={runtime_dir} is not a directory", file=sys.stderr)
        return 0
    libdir = os.path.join(work_dir, "lib")
    os.makedirs(libdir, exist_ok=True)
    names = [n for n in sorted(os.listdir(runtime)) if ".so" in n]
    copied = set()

    def copy_real(path):
        base = os.path.basename(path)
        if base in copied:
            return
        dst = os.path.join(libdir, base)
        if os.path.lexists(dst):
            os.unlink(dst)
        shutil.copy2(path, dst)
        copied.add(base)

    for name in names:   # real files first, so a symlink's target is already in libdir
        src = os.path.join(runtime, name)
        if not os.path.islink(src) and os.path.isfile(src):
            copy_real(src)
    links = 0
    for name in names:
        src = os.path.join(runtime, name)
        if not os.path.islink(src):
            continue
        real = os.path.realpath(src)
        if not os.path.isfile(real):
            continue
        target = os.readlink(src)
        try:
            inside = os.path.commonpath([runtime, real]) == runtime
        except ValueError:
            inside = False
        if inside and not os.path.isabs(target):
            pass   # relative SONAME link already points at a copied file
        else:
            if not inside:
                copy_real(real)
            target = os.path.relpath(real, runtime) if inside else os.path.basename(real)
        dst = os.path.join(libdir, name)
        if os.path.lexists(dst):
            os.unlink(dst)
        os.symlink(target, dst)
        links += 1
    return len(copied) + links


def find_static_libatomic(pkg_libs):
    # Locate static libatomic.a from wt/env.sh toolchain; fail if missing, no store scans
    gcc_dir = os.environ.get("HOS_GCC_DIR", "/nix/store/rp1zq1p0rjfdg99rb2cfs14871y6cqaj-gcc-16.2.0")
    atomic_a = os.path.join(gcc_dir, "lib", "libatomic.a")
    if os.path.exists(atomic_a):
        return atomic_a
    if shutil.which("gcc"):
        try:
            r = subprocess.run(["gcc", "-print-file-name=libatomic.a"], capture_output=True, text=True)
            p = r.stdout.strip()
            if r.returncode == 0 and os.path.isabs(p) and os.path.exists(p):
                return p
        except Exception:
            pass
    for arg in pkg_libs:
        if arg.startswith("-L"):
            cand = os.path.join(arg[2:], "libatomic.a")
            if os.path.exists(cand):
                return cand
    raise RuntimeError(
        f"libatomic.a not found in toolchain ({atomic_a}). "
        "Source wt/env.sh or sync toolchain closures."
    )


TEXPOOL_FUNC = "void f_81c11d30("
# the store of the texture pool's size word (sp+480): the lifter's offset form, and the absolute form it used before
TEXPOOL_ANCHORS = ("recomp_store32_sp_o(c,c->x[31],480,c->x[8]);", "recomp_store32_sp(c,c->x[31] + 480,c->x[8]);")

_WRAPPED_RE = re.compile(r"recomp_(\w+)\(c,([^,()]+?) \+ (\d+)([,)])")


def _offset_form(line):
    """The lifter's offset call for an absolute-offset one: recomp_x(c, base + n, ...) -> recomp_x_o(c, base, n, ...),
    so an anchor written against either form matches the lift's (PR #1's sites predate the offset forms)."""
    return _WRAPPED_RE.sub(r"recomp_\1_o(c,\2,\3\4", line)


def build_texpool_extra_chunk(gen_dir, hook_dir, src_path, hooked=None, write=True, changed=None):
    """{chunk basename: spliced copy} for the chunk that holds f_81c11d30: the texture-pool size knob.
    The call lands after the last of the 13 descriptor stores, inert unless HOS_TEXPOOL_EXTRA_MB is set."""
    if src_path is None:
        sys.exit("texpool knob: no chunk defines f_81c11d30 in %s" % gen_dir)
    base = os.path.splitext(os.path.basename(src_path))[0]
    # (--check names the copies without writing them: splice from the chunk itself when a copy is not there)
    src = hooked[base] if hooked and base in hooked and os.path.exists(hooked[base]) else src_path
    with open(src, errors="replace") as fh:
        text = fh.read()
    lines = text.splitlines(keepends=True)
    heads = [i for i, l in enumerate(lines) if TEXPOOL_FUNC in l and l.rstrip().endswith("{")]  # definitions only
    if len(heads) != 1:
        sys.exit("texpool knob: %d definitions of f_81c11d30 in %s" % (len(heads), src))
    head = heads[0]
    end = next((i for i in range(head + 1, len(lines)) if lines[i].startswith("}")), len(lines))
    norm = {_offset_form(a) for a in TEXPOOL_ANCHORS}
    hits = [i for i in range(head, end) if _offset_form(lines[i].strip()) in norm]
    if len(hits) != 1:
        sys.exit("texpool knob: %d anchor lines, need exactly 1, in %s" % (len(hits), src))
    lines.insert(hits[0] + 1, "  hos_texpool_extra_splice(c);\n")
    base = os.path.splitext(os.path.basename(src))[0]
    if write:
        os.makedirs(hook_dir, exist_ok=True)
    dst = os.path.join(hook_dir, base + ".c")
    inc_end = 0                                                            # (IN77) after the includes of either copy:
    for i in range(min(len(lines), 60)):                                   # a hooked copy starts with a stamp line, so
        if lines[i].startswith("#include"):                                # the old "skip leading #include" loop would
            inc_end = i + 1                                                # put the prototype above #include "a64.h"
    while inc_end < len(lines) and (lines[inc_end].startswith("#pragma") or lines[inc_end].strip() == ""):
        inc_end += 1
    content = (
        "/* texture-pool size knob in %s */\n" % os.path.basename(src)
        + "".join(lines[:inc_end])
        + "void hos_texpool_extra_splice(Ctx *c);\n"
        + "".join(lines[inc_end:])
    )
    if _write_if_changed(dst, src, content, write=write) and changed is not None:
        changed.append(dst)
    print("texpool knob: f_81c11d30 -> %s (from %s, anchor at line %d)"
          % (os.path.basename(dst), os.path.basename(src), hits[0] + 1))
    return {base: dst}


def splice_fixes(gen_dir, build_dir, hooked, texpool_src, a62_srcs, write=True, changed=None, strict=True):
    """{chunk basename: spliced copy} for the texpool and A62 fix5 splices, read over the hooked copies.
    strict=False (the converter) turns a builder's exit into a SPLICE_SKIPPED=<builder>: <reason> line."""
    out = {}
    builders = (
        # pool-size knob in f_81c11d30 (host/hos_texpool.c), inert unless HOS_TEXPOOL_EXTRA_MB or HOS_GFPOOL_EXTRA_MB is set.
        ("texpool", lambda seen: build_texpool_extra_chunk(gen_dir, os.path.join(build_dir, "gen_texpool"),
                                                          texpool_src, seen, write=write, changed=changed)),
        # HOS_FIX_A62=5 (default off): all or nothing, a missing second site drops the first too.
        ("a62", lambda seen: build_a62_fix5_chunks(gen_dir, os.path.join(build_dir, "gen_a62f5"), a62_srcs,
                                                   seen, write=write, changed=changed)),
    )
    for name, build in builders:
        try:
            out.update(build({**hooked, **out}))
        except SystemExit as e:
            if strict:
                raise
            print("SPLICE_SKIPPED=%s: %s" % (name, e.code), flush=True)
    return out


JOBS_MEM_PER_JOB_GB = 1.8
LIGHT_MEM_PER_JOB_GB = 0.25
HEAVY_SOURCE_BYTES = 2 << 20


def jobs_memcap(jobs, meminfo_path=None, per_job_gb=JOBS_MEM_PER_JOB_GB):
    """Clamp jobs to MemAvailable/per_job_gb when AFTERGLOW_JOBS_MEMCAP=1 (T75), like host_picker.jobs_for_mem."""
    if os.environ.get("AFTERGLOW_JOBS_MEMCAP", "0").strip().lower() in ("", "0", "false", "no", "off"):
        return jobs
    path = meminfo_path or os.environ.get("AFTERGLOW_MEMINFO", "/proc/meminfo")
    avail = None
    try:
        with open(path) as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    avail = int(line.split()[1]) / (1024 * 1024)
                    break
    except (OSError, ValueError):
        avail = None
    win_fallback = os.name == "nt" and meminfo_path is None and not os.environ.get("AFTERGLOW_MEMINFO")
    if avail is None and win_fallback:
        try:
            import ctypes
            class _MEMORYSTATUSEX(ctypes.Structure):
                _fields_ = [
                    ("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                    ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
                ]
            ms = _MEMORYSTATUSEX()
            ms.dwLength = ctypes.sizeof(ms)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(ms)):
                avail = ms.ullAvailPhys / (1024 ** 3)
        except Exception:
            avail = None
    if avail is None:
        if win_fallback:
            print(f"[build] jobs memcap: GlobalMemoryStatusEx failed, keeping -j {jobs}")
        else:
            print(f"[build] jobs memcap: no MemAvailable in {path}, keeping -j {jobs}")
        return jobs
    cap = max(1, int((avail - (1.0 if per_job_gb >= 1.0 else 0.5)) / per_job_gb))
    effective = max(1, min(jobs, cap))
    if effective != jobs:
        print(f"[build] jobs memcap: MemAvailable {avail:.1f} GB -> -j {effective} (requested {jobs})")
    return effective


def check_state(exe_path, stamp, all_objs, n_compile, version_changed=False):
    """--check: relink when anything compiles, the exe is missing or older than an object (a failed link),
    <exe>.build.json differs from what a link now would write (lift, knobs, obj dir, flags), or the version header
    would change (its objects rebuild through their depfiles)"""
    try:
        with open(os.path.splitext(exe_path)[0] + ".build.json", encoding="utf-8") as f:
            built = json.load(f)
    except (OSError, ValueError):
        built = {}
    try:
        exe_mt = os.path.getmtime(exe_path)
        stale = any(os.path.getmtime(o) > exe_mt for o in all_objs if os.path.exists(o))
    except OSError:
        stale = True
    gen_changed = built.get("gen") != stamp["gen"]
    return {"compile": n_compile, "relink": bool(n_compile) or stale or built != stamp or version_changed,
            "gen_changed": gen_changed, "version_changed": version_changed}


def write_runtime_gen(gen_dir):
    """A gen with only the lifter's runtime files (no game chunks): enough for the generic host library.
    Same generators make_bundle.runtime_gen uses; code_000.c is not needed because no chunks are built."""
    import env
    for p in reversed(env.LIFTER_PATHS):
        if p not in sys.path:
            sys.path.insert(0, p)
    import a64_rtgen, rtgen, a64_lift
    os.makedirs(gen_dir, exist_ok=True)
    rtgen.write(gen_dir)
    a64_rtgen.write(gen_dir)
    with open(os.path.join(gen_dir, "a64_fpx.h"), "w", newline="\n") as f:
        f.write(a64_lift.fpx_header(set()))
        if a64_lift.local_flags():
            f.write(a64_lift.FCMPK_HEADER)
    print("Library: runtime gen " + gen_dir)


PROGRESS = None   # (the progress file of a real build, for the failure mark at exit)


def main():
    global PROGRESS
    args = parse_args()
    scan = None
    if args.runtime_only and not (args.dry_run or args.check or args.lib):
        sys.exit("--runtime-only: only with --dry-run or --lib (a monolithic build needs the game chunks its sites are spliced into)")
    if not (args.dry_run or args.check):
        PROGRESS = args.progress_json
        progress.reset(PROGRESS)
    progress.watch_parent(lambda: PROGRESS)
    requested_jobs = args.jobs
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "third_party", "a64-kit", "tools"))
    import toolchain
    win = toolchain.windows()
    win_msvc = WIN and not toolchain.mingw()
    win_mingw = win and not win_msvc
    win_any = win_msvc or win_mingw
    import overload_check
    missing, unwired, unknown = overload_check.report(args.host, args.work, hooks=not args.runtime_only)
    if unwired and not missing and not unknown and args.check:   # (the launcher re-lifts on needs_lift, then builds)
        print(json.dumps({"compile": 0, "relink": True, "gen_changed": False, "needs_lift": True}))
        sys.exit(1)
    if missing or unwired or unknown:
        print("Build stopped: fix the overload check above", file=sys.stderr)
        sys.exit(1)
    args.chunk_opt = args.chunk_opt.upper()
    import build_speed
    speed = build_speed.Speed(args.chunk_opt)   # (speed knobs, all off by default: scripts/build_speed.py)
    if speed.describe():
        print("Build: speed knobs: " + speed.describe())
    gen_dir = os.path.join(args.work, "sa", "gen")
    if args.lib and args.runtime_only and not (args.dry_run or args.check) and not os.path.exists(os.path.join(gen_dir, "a64.h")):
        write_runtime_gen(gen_dir)
    speed.check_pgo(gen_dir)   # (AFTERGLOW_PGO_USE: a profile from another lift is refused)
    build_dir = os.path.join(args.work, "sa", "build")
    host_gen_dir = os.path.join(build_dir, "host_gen") if args.lib else ""
    # (--check leaves host_gen as the last build wrote it: its includers' keys can lag, but gen_changed still asks for a build)
    if host_gen_dir and not (args.dry_run or args.check) and os.path.exists(os.path.join(gen_dir, "a64.h")):
        build_lib.write_host_gen(gen_dir, host_gen_dir)
    # soft CPU write watch (A64_WRITE_TRACK), default on; AFTERGLOW_WRITE_TRACK=0 builds without it in obj_<opt>
    wt_flags = ["-DA64_WRITE_TRACK"] if os.environ.get("AFTERGLOW_WRITE_TRACK", "1") != "0" else []
    # AG_LIFT_BLR_IC=1: the lifted BLR/BR site checks its second target inline (rt/a64.h A64_ICALL_IC2)
    ic_flags = ["-DA64_ICALL_IC2"] if os.environ.get("AG_LIFT_BLR_IC") else []
    # FMA codegen changes every chunk object, so a nofma build needs its own obj dir: A64_FPX_FMA3=0
    # -> obj_O2_wt_nofma. Chunk flags only (host/gen sources never take -mfma).
    fma3_on = os.environ.get("A64_FPX_FMA3", "1") != "0" and not MAC
    # AFTERGLOW_TBI=count: the address mask also counts tagged guest pointers (measurement only);
    # AFTERGLOW_TBI=off: no mask (gen/a64.h A64_NO_TBI). Needs gen/a64.h from `python lifter/rtgen.py --patch-tbi`
    # or a lift with AFTERGLOW_TBI set. The flag goes to the chunks, the generated helpers and the host (GP() is A64_PTR).
    tbi = os.environ.get("AFTERGLOW_TBI", "").strip().lower()
    if tbi not in ("", "mask", "count", "off"):
        sys.exit(f"AFTERGLOW_TBI={tbi}: count, off or unset")
    if tbi == "off" and not (os.name == "nt" or win_mingw):
        sys.exit("AFTERGLOW_TBI=off: no fault-time tag fixer on Linux yet (Windows only)")
    tbi_flags = {"count": ["-DA64_TBI_COUNT"], "off": ["-DA64_NO_TBI"]}.get(tbi, [])
    if tbi_flags:
        with open(os.path.join(gen_dir, "a64.h"), encoding="utf-8", errors="replace") as fh:
            if "A64_TBI_MASK" not in fh.read():
                sys.exit("AFTERGLOW_TBI: gen/a64.h has one form of A64_PTR; run python lifter/rtgen.py --patch-tbi <gen dir>")
        wt_flags = wt_flags + tbi_flags   # (wt_flags reaches the chunks, the helpers, the host C and the host C++)
        print(f"Build: AFTERGLOW_TBI={tbi} ({tbi_flags[0]})")
    # AFTERGLOW_MARKS=count|audit (measurement only, host/hos_marks.c): the marked stores are counted, or the stores of
    # functions off the keep-list (lift knob AG_LIFT_MARK_KEEP) are checked against the main table. Needs gen/a64.h from
    # `python lifter/rtgen.py --patch-marks` or from a lift with a keep-list.
    marks = os.environ.get("AFTERGLOW_MARKS", "").strip().lower()
    if marks not in ("", "count", "audit"):
        sys.exit(f"AFTERGLOW_MARKS={marks}: count, audit or unset")
    mk_flags = {"count": ["-DA64_MARK_COUNT"], "audit": ["-DA64_MARK_AUDIT"]}.get(marks, [])
    if mk_flags:
        with open(os.path.join(gen_dir, "a64.h"), encoding="utf-8", errors="replace") as fh:
            if "A64_MARK_NM" not in fh.read():
                sys.exit("AFTERGLOW_MARKS: gen/a64.h has one form of A64_MARK; run python lifter/rtgen.py --patch-marks <gen dir>")
        # (count names a store by its return address: that must lie in the lifted function the store was written in;
        # audit has the function's address from the lift and builds with any flags)
        if marks == "count" and (speed.lto or speed.lto_host or speed.fsec or speed.pgo_use or speed.pgo_gen or not speed.map):
            sys.exit("AFTERGLOW_MARKS=count: needs AFTERGLOW_LINK_MAP=1 and no LTO, function sections or PGO "
                     "(inlining and folding would name the wrong function)")
        if marks == "audit":
            lk = os.path.join(gen_dir, "lift_knobs.txt")
            if not os.path.exists(lk) or "marks kept in" not in open(lk, encoding="utf-8", errors="replace").read():
                sys.exit("AFTERGLOW_MARKS=audit: this lift has no keep-list (AG_LIFT_MARK_KEEP): nothing to check")
        wt_flags = wt_flags + mk_flags   # (chunks, helpers and host)
        print(f"Build: AFTERGLOW_MARKS={marks} ({mk_flags[0]}{', chunks -fno-inline' if marks == 'count' else ''}): not a timing build")
    opt_tag = args.chunk_opt + ("_wt" if os.environ.get("AFTERGLOW_WRITE_TRACK", "1") != "0" else "") + ("_tbi" + tbi if tbi_flags else "") + ("_mk" + marks if mk_flags else "") + ("_ic" if ic_flags else "") + ("" if fma3_on or MAC else "_nofma") + speed.chunk_tag()
    obj_subdir = f"obj_win_{opt_tag}" if win_mingw else f"obj_{opt_tag}"
    if args.lib:
        obj_subdir += "_lib"
    obj_dir = os.path.join(build_dir, obj_subdir)
    if not (args.dry_run or args.check):
        # Link legacy obj to obj_O1 when available to preserve seeded caches
        if opt_tag == "O1" and not os.path.exists(obj_dir) and os.path.exists(os.path.join(build_dir, "obj")):
            try:
                os.symlink("obj", obj_dir)
            except OSError:
                pass
        os.makedirs(obj_dir, exist_ok=True)
        progress.cleanup_tmp(obj_dir)
    exe_path = os.path.join(args.work, "afterglow" + (".exe" if win_any else ""))
    global ROOTS
    ROOTS = tuple(sorted((args.work, os.path.dirname(os.path.abspath(args.host))), key=len, reverse=True))
    if OBJ_CACHE:
        print(f"Object cache: {os.path.abspath(OBJ_CACHE)}")

    # Auto-prepare bundled native kernels on Linux x86-64-v3 hosts when kernels/prepare.py is present
    # (Windows converter handles kernels/ via tools/launcher/src/converter.rs).
    if (not args.runtime_only and not args.dry_run and not args.check and not win_any
            and not os.environ.get("AFTERGLOW_EXTRA_HOST_DIR") and not MAC):
        _kprep = os.path.join(os.path.dirname(os.path.abspath(args.host)), "kernels", "prepare.py")
        if os.path.isfile(_kprep) and os.path.isdir(gen_dir):
            _cpu_flags = ""
            try:
                with open("/proc/cpuinfo", encoding="utf-8", errors="replace") as _cf:
                    for _line in _cf:
                        if _line.startswith("flags"):
                            _cpu_flags = _line.split(":", 1)[1]
                            break
            except OSError:
                pass
            _fset = set(_cpu_flags.split())
            if {"avx2", "fma", "bmi1", "bmi2", "f16c", "movbe"}.issubset(_fset):
                _kout = os.path.join(args.work, "hle_native")
                _kstamp = os.path.join(_kout, ".kernels_stamp")
                _h = hashlib.sha256()
                _kdir = os.path.dirname(_kprep)
                for _dp, _, _fs in sorted(os.walk(_kdir)):
                    for _fn in sorted(_fs):
                        _fp = os.path.join(_dp, _fn)
                        _h.update(os.path.relpath(_fp, _kdir).replace("\\", "/").encode())
                        _h.update(open(_fp, "rb").read())
                for _gf in ("a64.h", "a64_fpx.h", "code_000.c"):
                    _gp = os.path.join(gen_dir, _gf)
                    if os.path.isfile(_gp):
                        _st = os.stat(_gp)
                        _h.update(f"{_gf}:{_st.st_size}:{int(_st.st_mtime)}".encode())
                _want = _h.hexdigest()
                _have = open(_kstamp, encoding="utf-8").read().strip() if os.path.isfile(_kstamp) else ""
                if _have != _want or not os.path.isfile(os.path.join(_kout, "native_math.c")):
                    print("Kernels: preparing native kernels for x86-64-v3 host ...")
                    subprocess.run([sys.executable, _kprep, gen_dir, _kout], check=True)
                    with open(_kstamp, "w", encoding="utf-8") as _sf:
                        _sf.write(_want + "\n")
            else:
                print("Kernels: skipped on non-AVX2/FMA processor")

    # ENTRY_HOOK(addr) (host/hos.h:44-47): a host function called at the entry of a lifted function. The chunk that
    # holds f_<addr> is copied under build/sa/gen_hooked and the call is spliced into the copy, so exactly that one
    # chunk recompiles (needs_build sees the copy) and the object name, hence the link order, is unchanged.
    hooked_chunks = {}
    entry_hooks = {} if args.runtime_only else collect_entry_hooks(
        [args.host, os.path.join(args.host, "posix"),   # (and the extra host sources')
         os.environ.get("AFTERGLOW_EXTRA_HOST_DIR") or os.path.join(args.work, "hle_native")])
    if args.runtime_only:
        print("Runtime-only dry run: no game chunks (no ENTRY_HOOK, texpool or A62 fix5 splices)")
    if PROGRESS:
        cfiles_n = sum(1 for f in os.listdir(gen_dir) if f.startswith("code_") and f.endswith(".c")) if os.path.isdir(gen_dir) else 0
        scan_est = max(1, cfiles_n * 2 + 85)
        scan = progress.Compile(scan_est, scan_est, target=exe_path, path=PROGRESS, step="scan")
    # Single read pass over code_*.c for ENTRY_HOOK defs, texpool and A62 fix5 sites.
    located, texpool_src, a62_srcs = ({}, None, {}) if args.runtime_only else scan_chunks(
        gen_dir, sorted(entry_hooks), on_chunk=(lambda _: scan.add(1)) if scan else None)
    keys = hook_keys(located, entry_hooks)
    # (--check: the copies are only named, nothing is written; would_write lists the copies a build would refresh)
    would_write = [] if args.check else None
    if entry_hooks:
        hooked_chunks = build_hooked_chunks(gen_dir, os.path.join(build_dir, "gen_hooked"), entry_hooks,
                                            located=located, write=not args.check, changed=would_write)
    if not args.runtime_only:   # (--runtime-only: the sites these splice into are in chunks this gen does not have)
        hooked_chunks.update(splice_fixes(gen_dir, build_dir, hooked_chunks, texpool_src, a62_srcs,
                                          write=not args.check, changed=would_write))

    # Collect source files
    chunk_srcs = sorted([
        os.path.join(gen_dir, f) for f in os.listdir(gen_dir)
        if f.startswith("code_") and f.endswith(".c")
    ])
    gen_helper_srcs = [
        os.path.join(gen_dir, f) for f in [
            "a64_table.c", "a64_hooks.c", "a64_rt.c", "a64_suyu.c",
            "hos_image.c", "a64_stubs.c", "nvn2_exports.c", "a64_plugin.c"
        ]
        if os.path.exists(os.path.join(gen_dir, f))
    ]

    host_srcs = []
    for f in os.listdir(args.host):
        if f.endswith(".c"):
            host_srcs.append(os.path.join(args.host, f))
    posix_dir = os.path.join(args.host, "posix")
    if os.path.isdir(posix_dir):
        for f in os.listdir(posix_dir):
            if f.endswith(".c") and (not win_any or f in ("display_sdl.c", "linux_stubs.c")):
                host_srcs.append(os.path.join(posix_dir, f))
    win_dir = os.path.join(args.host, "win")   # (windows only: what host/posix has for Linux, e.g. prof.c)
    if win_any and os.path.isdir(win_dir):
        host_srcs += [os.path.join(win_dir, f) for f in sorted(os.listdir(win_dir)) if f.endswith(".c")]
    # (afterglow) AFTERGLOW_EXTRA_HOST_DIR: extra host sources outside the repo (default <work>/hle_native), e.g. the
    # HOS_NATIVE_HOT kernels: game-specific, never in git. A clean checkout has no such dir and builds without them.
    extra_host_dir = os.environ.get("AFTERGLOW_EXTRA_HOST_DIR") or os.path.join(args.work, "hle_native")
    extra_host_inc = []
    if os.path.isdir(extra_host_dir):
        host_srcs += [os.path.join(extra_host_dir, f) for f in sorted(os.listdir(extra_host_dir))
                      if f.endswith(".c")]
        extra_host_inc = ["-I" + extra_host_dir]

    # C++: the vendored Kraken decoder and its C door (host/gparam_fx_ooz.cpp, third_party/ooz)
    host_cpp = []
    for f in sorted(os.listdir(args.host)):
        if f.endswith(".cpp"):
            host_cpp.append(os.path.join(args.host, f))
    ooz_dir = os.path.join(os.path.dirname(args.host), "third_party", "ooz")
    ooz_srcs = []
    if os.path.isdir(ooz_dir):
        for f in sorted(os.listdir(ooz_dir)):
            if f.endswith(".cpp"):
                ooz_srcs.append(os.path.join(ooz_dir, f))

    pkg_cflags = []
    pkg_libs = []
    # openssl is the host's TLS stack for nn::ssl (host/nn_ssl.c), the same "ssl"+"crypto" the SDK's ssl
    # service would have provided on the console
    win_cc = os.environ.get("RX_MINGW_CC") or (
        toolchain.find("clang") if toolchain.mingw() else (shutil.which("x86_64-w64-mingw32-clang") or "clang")
    )
    win_target = toolchain.native_target() if toolchain.mingw() else ["--target=x86_64-w64-mingw32", "-fms-extensions"]
    if win_mingw:   # (-mcx16: the 16-byte CAS inline, as win_build.target() does for MSVC; llvm-mingw ships no libatomic)
        win_target = win_target + ["-mcx16"]
    win_cxx = os.environ.get("RX_MINGW_CXX") or (
        toolchain.find("clang++") if toolchain.mingw() else (shutil.which("x86_64-w64-mingw32-clang++") or "clang++")
    )
    if win_msvc:
        pkg_cflags, pkg_libs = win_build.deps(args.work, make=not (args.dry_run or args.check))
        cc = ["clang"] + win_build.target()
        cxx = ["clang++"] + win_build.target() + ["-fms-runtime-lib=static", "-DNDEBUG", "-D_CRT_SECURE_NO_WARNINGS"]
    else:
        cc = ([win_cc] + win_target) if win_mingw else ["clang"]
        cxx = ([win_cxx] + win_target) if win_mingw else ["clang++"]
        win_sysroot = os.environ.get("RX_WIN_SYSROOT", "")
        if win_mingw:
            # (never the host's pkg-config: its .so libraries cannot be linked into a Windows exe)
            if not os.path.isdir(win_sysroot):
                sys.exit("RX_TARGET=windows with AFTERGLOW_MINGW needs RX_WIN_SYSROOT=<folder with include/ and lib/ of the "
                         "Windows libraries (SDL2, FFmpeg, OpenSSL, opus)>; got %r" % win_sysroot)
            pkg_cflags = [
                "-I" + os.path.join(win_sysroot, "include"),
                "-I" + os.path.join(win_sysroot, "include", "SDL2"),
                "-I" + os.path.join(win_sysroot, "include", "opus"),
            ]
            pkg_libs = [
                "-L" + os.path.join(win_sysroot, "lib"),
                "-lSDL2", "-lavcodec", "-lswscale", "-lswresample", "-lavutil", "-lopus", "-lssl", "-lcrypto",
            ]
            zstd = mingw_zstd(args.work, cc, make=not (args.dry_run or args.check))
            if zstd:
                zcflags, zlib = zstd
                pkg_cflags += zcflags
                pkg_libs.append(zlib)
            elif (os.path.isfile(os.path.join(win_sysroot, "include", "zstd.h")) and
                  os.path.isfile(os.path.join(win_sysroot, "lib", "libzstd.a"))):
                pkg_cflags.append("-DHOS_HAVE_ZSTD")
                pkg_libs.append(os.path.join(win_sysroot, "lib", "libzstd.a"))
        else:
            pkgs = ["sdl2", "libavcodec", "libswscale", "libswresample", "libavutil", "opus", "openssl"]
            if MAC:   # (SDL is only loaded at run time, hos_sdl.c; Homebrew's OpenSSL is keg-only)
                pkgs.remove("sdl2")
                for keg in ("openssl@4", "openssl@3", "openssl"):
                    pc = os.path.join(os.environ.get("HOMEBREW_PREFIX", "/opt/homebrew"), "opt", keg, "lib", "pkgconfig")
                    if os.path.isdir(pc):
                        os.environ["PKG_CONFIG_PATH"] = pc + os.pathsep + os.environ.get("PKG_CONFIG_PATH", "")
                        break
            try:
                r = subprocess.run(["pkg-config", "--cflags"] + pkgs, capture_output=True, text=True, check=True)
                pkg_cflags = r.stdout.split()
                r = subprocess.run(["pkg-config", "--libs"] + pkgs, capture_output=True, text=True, check=True)
                pkg_libs = r.stdout.split()
                if subprocess.run(["pkg-config", "--exists", "libzstd"], capture_output=True).returncode == 0:
                    r = subprocess.run(["pkg-config", "--cflags", "libzstd"], capture_output=True, text=True, check=True)
                    pkg_cflags += r.stdout.split() + ["-DHOS_HAVE_ZSTD"]
                    r = subprocess.run(["pkg-config", "--libs", "libzstd"], capture_output=True, text=True, check=True)
                    pkg_libs += r.stdout.split()
            except Exception as e:
                print(f"Warning: pkg-config failed: {e}", file=sys.stderr)
        # hos_sdl.c dlopens SDL3 first (window icon, newer input); its -L only becomes an rpath, nothing links it
        if not win_any and shutil.which("pkg-config"):
            r = subprocess.run(["pkg-config", "--libs-only-L", "sdl3"], capture_output=True, text=True)
            if r.returncode == 0:
                pkg_libs += r.stdout.split()

    all_jobs = []
    # 1. Chunks
    chunk_base = (["-O2", "-mcpu=apple-m1"] if MAC else ["-O2", "-march=x86-64-v3"]) if args.chunk_opt == "O2" else ["-O1"]
    chunk_tail = [
        "-g0",
        "-fno-vectorize", "-fno-slp-vectorize",
        "-fno-unroll-loops",
        "-I" + gen_dir,
        "-DA64_CHUNK",
    ] + (["-fvisibility=hidden"] if args.lib else []) + (["-fPIC"] if args.lib and not win_any else []) + wt_flags + ic_flags + (["-fno-inline"] if marks == "count" else [])
    if fma3_on:
        print("Build: A64_FPX_FMA3 enabled (-mfma -ffp-contract=off)")
        chunk_tail += ["-mfma", "-ffp-contract=off"]
    else:   # (FMA-capable targets like arm64, x86-64-v3, or AFTERGLOW_CHUNK_MARCH must keep guest roundings)
        chunk_tail += ["-ffp-contract=off"]
    selected = set(speed.select_chunks(chunk_srcs)) if speed.selective() else None
    if selected is not None:
        print("Build: selective ThinLTO: %d of %d chunks (top %d order symbols), the rest stay native"
              % (len(selected), len(chunk_srcs), speed.lto_top))
    for s in chunk_srcs:
        base = os.path.splitext(os.path.basename(s))[0]
        src = hooked_chunks.get(base, s)        # (ENTRY_HOOK: the spliced copy, same object name)
        o = os.path.join(obj_dir, base + ".o")
        flags = speed.chunk_flags_for_chunk(chunk_base, s in selected) if selected is not None \
            else speed.chunk_flags(chunk_base)
        cmd = cc + flags + chunk_tail + [
            "-MD", "-MF", o + ".d",
            "-c", src, "-o", o
        ]
        all_jobs.append((cmd, src, o, job_key(src, cc + flags + chunk_tail, [gen_dir]), keys.get(base, "")))
        # (T137: the 5th field is the chunk's hook key; every other job has 4)

    # 2. Gen helpers
    helper_obj_dir = os.path.join(obj_dir, "helpers" + speed.helper_tag()) if speed.helper_tag() else obj_dir
    if not (args.dry_run or args.check):
        os.makedirs(helper_obj_dir, exist_ok=True)
    for s in gen_helper_srcs:
        base = os.path.splitext(os.path.basename(s))[0]
        o = os.path.join(helper_obj_dir, base + ".o")
        gen_flags = cc + speed.helper_flags(["-O1", "-g0"]) + [
            "-I" + gen_dir,
        ] + (["-fvisibility=hidden"] if args.lib else []) + (["-fPIC"] if args.lib and not win_any else []) + wt_flags + ic_flags
        cmd = gen_flags + [
            "-MD", "-MF", o + ".d",
            "-c", s, "-o", o
        ]
        all_jobs.append((cmd, s, o, job_key(s, gen_flags, [gen_dir])))

    # 3. Host sources
    host_obj_dir = os.path.join(obj_dir, "host" + speed.host_tag()) if speed.host_tag() else obj_dir
    if not (args.dry_run or args.check):
        os.makedirs(host_obj_dir, exist_ok=True)
    version = version_header(args.host, gen_dir)
    version_dir, version_changed = write_version(args.host, gen_dir, build_dir, args.dry_run, args.check, version)
    # (not version_dir: it is all of sa/build, and its afterglow_version.h changes every commit; host_key adds it)
    host_dep_dirs = [gen_dir, args.host, os.path.join(args.host, "posix"),
                     os.path.join(os.path.dirname(args.host), "third_party", "stb")] + \
                    [d for d in (host_gen_dir, extra_host_dir) if d and os.path.isdir(d)]
    for s in host_srcs:
        base = os.path.splitext(os.path.basename(s))[0]
        if "posix" in s:
            base = "posix_" + base
        elif os.path.basename(os.path.dirname(s)) == "win":
            base = "win_" + base
        o = os.path.join(host_obj_dir, base + ".o")
        host_flags = cc + [
            "-O2", "-g0",
        ] + (["-I" + host_gen_dir] if host_gen_dir else []) + [
            "-I" + gen_dir,
            "-I" + args.host,
            "-I" + version_dir,
        ] + extra_host_inc + ([] if win_any else ["-I" + os.path.join(args.host, "posix")]) + [
            "-I" + os.path.join(os.path.dirname(args.host), "third_party", "stb"),
            "-D_WIN32_WINNT=0x0A00" if win_mingw else "-D_GNU_SOURCE",
            "-ffp-contract=off",
        ] + (["-D_DARWIN_C_SOURCE"] if MAC else []) + (["-DAFTERGLOW_GAME_LIB"] if args.lib else []) + (["-fPIC"] if args.lib and not win_any else []) + wt_flags + ic_flags + speed.host_flags() + pkg_cflags
        if ooz_srcs and not win_msvc:   # (win_msvc: win_build.deps adds it, only when it has built ooz.lib)
            host_flags.append("-DHOS_HAVE_OOZ")
        if extra_host_dir and os.path.isdir(extra_host_dir) and os.path.dirname(os.path.abspath(s)) == os.path.abspath(extra_host_dir):
            if "-march=x86-64-v3" not in host_flags:
                host_flags.append("-march=x86-64-v3")
        cmd = host_flags + [
            "-MD", "-MF", o + ".d",
            "-c", s, "-o", o
        ]
        all_jobs.append((cmd, s, o, (s, host_flags, host_dep_dirs, version, cmd)))

    # 4. C++ (the ooz decoder half): kraken.cpp carries its own main(), renamed so it does not clash
    for s_cpp in host_cpp + ooz_srcs:
        base = "cpp_" + os.path.splitext(os.path.basename(s_cpp))[0]
        o = os.path.join(host_obj_dir, base + ".o")
        cpp_cflags = ["-O2", "-g0", "-std=c++17", "-fno-exceptions", "-fno-rtti",
                      "-I" + ooz_dir, "-I" + args.host] + (["-I" + host_gen_dir] if host_gen_dir else []) + ["-I" + gen_dir] + (["-DAFTERGLOW_GAME_LIB"] if args.lib else []) + (["-fPIC"] if args.lib and not win_any else [])
        if s_cpp in ooz_srcs:
            cpp_cflags.append("-Dmain=ooz_vendored_main_unused")
        cpp_all = cpp_cflags + wt_flags
        cmd = cxx + cpp_all + [
            "-MD", "-MF", o + ".d",
            "-c", s_cpp, "-o", o
        ]
        all_jobs.append((cmd, s_cpp, o, (s_cpp, cxx + cpp_all, [ooz_dir, args.host, gen_dir], version, cmd)))
    pending = [i for i, j in enumerate(all_jobs) if isinstance(j[3], tuple)]
    t_key = time.time()
    with concurrent.futures.ThreadPoolExecutor(min(args.jobs, os.cpu_count() or 1)) as ex:   # (one clang -MM per source)
        for i, k in zip(pending, ex.map(lambda i: host_key(*all_jobs[i][3]), pending)):
            all_jobs[i] = all_jobs[i][:3] + (k,) + all_jobs[i][4:]
    print(f"Host keys: {len(pending)} sources in {time.time() - t_key:.2f}s")

    if args.lib:
        # Library split: host archive first (its exports filter the game's weak stubs), then the game library.
        host_source_set = set(host_srcs + host_cpp + ooz_srcs)
        host_jobs = [j for j in all_jobs if j[1] in host_source_set]
        game_jobs = [j for j in all_jobs if j[1] not in host_source_set] if not args.runtime_only else []

        def _compile_lib_jobs(jobs):
            pending = []
            for job in jobs:
                cmd, src, o, key = job[:4]
                hkey = job[4] if len(job) > 4 else None
                fresh = (needs_build(src, o, args.force, key) if hkey is None
                         else needs_build_hooked(src, o, hkey, args.force, key))
                if fresh:
                    pending.append((cmd, src, o, key, hkey))
            if args.dry_run:
                for job in jobs:
                    print(" ".join(job[0]))
                return
            print(f"Total compilation targets: {len(jobs)} ({len(pending)} to rebuild, {len(jobs) - len(pending)} up-to-date)")
            if not pending:
                return
            with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
                futs = {ex.submit(compile_job, cmd, s, o, key, args.force): (s, o, hkey)
                        for cmd, s, o, key, hkey in pending}
                for fut in concurrent.futures.as_completed(futs):
                    how, src, err, elap = fut.result()
                    src, o, hkey = futs[fut]
                    if how == "failed":
                        print(f"\n[FAIL] {os.path.basename(src)} failed ({elap:.1f}s):\n{err}", file=sys.stderr)
                        sys.exit(1)
                    if hkey is not None:
                        write_hook_key(o, hkey)
                    print(f"Compiled {os.path.basename(src):24s} in {elap:.1f}s")

        if args.dry_run:
            print(f"Dry run ({args.chunk_opt}): {len(host_jobs) + len(game_jobs)} targets, obj_dir={obj_dir}")
            _compile_lib_jobs(host_jobs)
            if not args.runtime_only:
                _compile_lib_jobs(game_jobs)
            return

        _compile_lib_jobs(host_jobs)
        lib_dir, archive_path, exports_path, def_path, mac_exports_path = build_lib.paths(args.work, win_msvc)
        os.makedirs(lib_dir, exist_ok=True)
        host_objs = sorted((j[2] for j in host_jobs), key=lambda p: os.path.basename(p))
        build_lib.make_archive(archive_path, host_objs, win_msvc=win_msvc, mac=MAC)
        exports = build_lib.write_host_exports(host_objs, lib_dir, win_msvc=win_msvc)
        print(f"Host library: {archive_path} ({len(host_objs)} objects, {len(exports)} exports)")
        print(f"Host exports: {exports_path} {def_path} {mac_exports_path}")
        if args.runtime_only:
            return

        # Full library build: drop host-exported weak defaults (runtime hooks, imp_* stubs), add the entry table.
        rt_jobs = [j for j in game_jobs if os.path.basename(j[1]) == "a64_rt.c"]
        game_jobs = [j for j in game_jobs if os.path.basename(j[1]) != "a64_rt.c"]
        if rt_jobs:
            old = rt_jobs[0]
            old_cmd, old_src, old_o, old_key = old[:4]
            filtered_src = os.path.join(build_dir, "gen_lib_rt.c")
            removed, kept = build_lib.filter_game_rt(old_src, filtered_src, set(exports))
            print(f"Game runtime: {removed} weak hooks removed (host exports), {kept} kept")
            new_cmd = [filtered_src if x == old_src else x for x in old_cmd]
            flags_i = old_cmd.index("-MD")
            new_key = job_key(filtered_src, old_cmd[1:flags_i], [gen_dir])
            game_jobs.append((new_cmd, filtered_src, old_o, new_key))
        stub_jobs = [j for j in game_jobs if os.path.basename(j[1]) == "a64_stubs.c"]
        game_jobs = [j for j in game_jobs if os.path.basename(j[1]) != "a64_stubs.c"]
        if stub_jobs:
            old = stub_jobs[0]
            old_cmd, old_src, old_o, old_key = old[:4]
            filtered_src = os.path.join(build_dir, "gen_lib_stubs.c")
            removed, kept = build_lib.filter_game_stubs(old_src, filtered_src, set(exports))
            print(f"Game stubs: {removed} removed (host exports), {kept} kept")
            new_cmd = [filtered_src if x == old_src else x for x in old_cmd]
            flags_i = old_cmd.index("-MD")
            new_key = job_key(filtered_src, old_cmd[1:flags_i], [gen_dir])
            game_jobs.append((new_cmd, filtered_src, old_o, new_key))
        entry_src = os.path.join(build_dir, "afterglow_game_entry.c")
        build_lib.write_game_entry(entry_src)
        entry_obj = os.path.join(obj_dir, "afterglow_game_entry.o")
        entry_cflags = cc + ["-O1", "-g0", "-fvisibility=hidden"] + ([] if win_any else ["-fPIC"]) + \
            ["-I" + gen_dir, "-I" + args.host] + ([] if win_any else ["-I" + os.path.join(args.host, "posix")]) + wt_flags + ic_flags
        entry_cmd = entry_cflags + ["-MD", "-MF", entry_obj + ".d", "-c", entry_src, "-o", entry_obj]
        game_jobs.append((entry_cmd, entry_src, entry_obj, job_key(entry_src, entry_cflags, [gen_dir, args.host])))
        _compile_lib_jobs(game_jobs)

        game_out = os.path.join(args.work, "afterglow_game" +
                                (".dll" if win_any else ".dylib" if MAC else ".so"))
        game_def = os.path.join(build_dir, "afterglow_game.def")
        build_lib.write_game_def(game_def)
        game_objs = [j[2] for j in game_jobs]
        rsp_path = os.path.join(build_dir, "objs_lib_game.rsp")
        with open(rsp_path, "w") as f:
            f.write(rsp_text(game_objs, bool(toolchain.mingw())))
        print(f"Linking {game_out} from {len(game_objs)} object files (--lib)...")
        if win_msvc:
            lib_link_cmd = ["lld-link", "/nologo", "/dll", "/machine:x64", "/opt:ref", "/opt:icf", "/incremental:no",
                        "/def:" + game_def, "/out:" + game_out, "@" + rsp_path]
        elif win_mingw:
            lib_link_cmd = [cc[0], "-shared", "-fuse-ld=lld", "-static", "@" + rsp_path, "-o", game_out]
        elif MAC:
            lib_link_cmd = ["clang", "-dynamiclib", "-Wl,-undefined,dynamic_lookup", "-Wl,-dead_strip",
                        "@" + rsp_path, "-o", game_out]
        else:
            lib_link_cmd = ["clang", "-shared", "-fuse-ld=lld", "-Wl,-soname,afterglow_game.so",
                        "-Wl,--allow-shlib-undefined", "@" + rsp_path, "-lm", "-o", game_out]
        t_link = time.time()
        res = subprocess.run(lib_link_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if res.returncode:
            detail = (res.stderr or "") + (res.stdout or "")
            print(f"*** GAME LIBRARY LINK FAILED ***\n{detail}", file=sys.stderr)
            sys.exit(1)
        n_defined = build_lib.check_game_symbols(game_out, set(exports))
        print(f"Game symbols: {n_defined} defined, none exported by the host")
        print(f"Successfully linked {game_out} ({os.path.getsize(game_out) / (1024 * 1024):.1f} MB) in {time.time() - t_link:.2f}s")
        return

    # Filter needed compilations
    to_compile = []
    all_objs = []
    forced_bases = {os.path.splitext(os.path.basename(p))[0] for p in (would_write or ())}
    if scan is not None:
        scan.plan(scan.done + len(all_jobs), scan.done + len(all_jobs))
    scan_batch = 0
    for idx, job in enumerate(all_jobs, 1):
        cmd, s, o, key = job[:4]
        hkey = job[4] if len(job) > 4 else None          # (T137) a chunk job carries its hook key
        all_objs.append(o)
        fresh = needs_build(s, o, args.force, key) if hkey is None else needs_build_hooked(s, o, hkey, args.force, key)
        if hkey is not None and os.path.splitext(os.path.basename(s))[0] in forced_bases:
            fresh = True   # (--check: a spliced copy would be rewritten newer than its object, so it compiles)
        if fresh:
            to_compile.append((cmd, s, o, key, hkey))
        scan_batch += 1
        if scan is not None and (scan_batch >= 16 or idx == len(all_jobs)):
            scan.add(scan_batch, count=scan_batch)
            scan_batch = 0

    if args.dry_run:
        print(f"Dry run ({args.chunk_opt}): {len(all_jobs)} targets, obj_dir={obj_dir}")
        for job in all_jobs:
            print(" ".join(job[0]))
        if speed.describe():   # (the knobs' link flags; the default dry run prints what it always did)
            print("link: ... " + " ".join(speed.link_flags(exe_path, os.path.join(build_dir, "lto_cache_" + opt_tag))))
        return
    if args.check:   # (stdout's last line: the earlier lines are the scan's own)
        stamp = speed.stamp(gen_dir, opt_tag, speed.chunk_flags(chunk_base) + chunk_tail)
        print(json.dumps(check_state(exe_path, stamp, all_objs, len(to_compile), version_changed)))
        return

    print(f"Total compilation targets: {len(all_jobs)} ({len(to_compile)} to rebuild, {len(all_jobs) - len(to_compile)} up-to-date)")

    weights = {s: progress.weight(s) for _, s, _, _, _ in to_compile}
    heavy = sorted([j for j in to_compile if weights[j[1]] >= HEAVY_SOURCE_BYTES], key=lambda j: -weights[j[1]])
    light = sorted([j for j in to_compile if weights[j[1]] < HEAVY_SOURCE_BYTES], key=lambda j: -weights[j[1]])
    heavy_jobs = jobs_memcap(requested_jobs) if heavy else requested_jobs
    light_jobs = jobs_memcap(requested_jobs, per_job_gb=LIGHT_MEM_PER_JOB_GB) if light else requested_jobs
    args.jobs = heavy_jobs if heavy else light_jobs
    prog = progress.Compile(len(to_compile), sum(weights.values()), target=exe_path, jobs=args.jobs,
                            path=args.progress_json)   # (also with nothing due: the JSON must still reach the link)

    def _run_pool(items, max_workers):
        with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as ex:
            futs = {ex.submit(compile_job, cmd, s, o, key, args.force): (s, o, hkey)
                    for cmd, s, o, key, hkey in items}
            for fut in concurrent.futures.as_completed(futs):
                how, s, err, elap = fut.result()
                s, o, hkey = futs[fut]      # (T137) the job's object and hook key, for the record written below
                bname = os.path.basename(s)
                if how == "failed":
                    print(f"\n[FAIL] {bname} failed ({elap:.1f}s):\n{err}", file=sys.stderr)
                    sys.exit(1)
                if hkey is not None:
                    write_hook_key(o, hkey)     # (T137) only an object that built records its hook set
                head = prog.add(weights[s], seeded=how == "seeded")
                if how == "seeded":
                    print(f"{head} Seeded   {bname:20s} from cache")
                else:
                    print(f"{head} Compiled {bname:20s} in {elap:.1f}s")

    if to_compile:
        if heavy:
            # Start one moderate chunk in wave 1 so substeps/ETA advance early without biasing byte rate.
            if heavy_jobs >= 2 and len(heavy) > heavy_jobs:
                heavy[heavy_jobs - 1], heavy[-1] = heavy[-1], heavy[heavy_jobs - 1]
            _run_pool(heavy, heavy_jobs)
        if light:
            _run_pool(light, light_jobs)
        print(f"Compilation finished in {prog.elapsed():.1f}s")

    # Link executable
    print(f"Linking {exe_path} from {len(all_objs)} object files ({args.chunk_opt})...")
    rsp_path = os.path.join(build_dir, f"objs_{opt_tag}.rsp")
    with open(rsp_path, "w") as f:
        f.write(rsp_text(all_objs, bool(toolchain.mingw())))

    if win_msvc:
        link_cmd = win_build.link_cmd(rsp_path, exe_path, pkg_libs)
    elif win_mingw:
        res_path = write_win_icon(args.work, build_dir, toolchain)
        link_cmd = cxx + [   # (clang++: the C++ host objects take operator new[] from libc++)
            "-fuse-ld=lld", "-mwindows",
            "-static-libstdc++", "-static-libgcc",   # (libc++ and libunwind inside the exe: no toolchain DLLs beside it)
            "@" + rsp_path,
            *([res_path] if res_path else []),
        ] + pkg_libs + [
            "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic", "-lws2_32", "-lwinmm", "-lole32", "-lavrt", "-lbcrypt",
            "-lpsapi", "-ldwmapi", "-lshlwapi", "-lgdi32", "-luser32", "-lkernel32", "-ladvapi32", "-lshell32",
            "-lsynchronization",   # (WaitOnAddress / WakeByAddressSingle, host/hos_kwait.h; MSVC's synchronization.lib)
            "-o", exe_path
        ]
    elif MAC:
        rpaths = sorted({f"-Wl,-rpath,{arg[2:]}" for arg in pkg_libs if arg.startswith("-L")})
        link_cmd = [
            "clang++",
            "@" + rsp_path,
            "-lpthread", "-lm",
            "-framework", "CoreFoundation", "-framework", "IOKit",
            # (an undefined weak reference, null as on ELF)
            "-Wl,-U,_hos_spawn_tour_frame",
        ] + pkg_libs + rpaths + [
            "-o", exe_path
        ]
    else:
        rpaths = linux_rpath_flags(pkg_libs)
        atomic_link = [find_static_libatomic(pkg_libs)]
        link_cmd = [
            "clang",
            "-fuse-ld=lld",
            *linux_static_libgcc(),
            "@" + rsp_path,
            "-lSDL2", "-lpthread", "-ldl", "-lm",
            # win32_posix.c and afterglow_vk.so find these through dlsym: unexported, pool imports failed on RADV and
            # input read the window as never focused and every key as up
            "-Wl,--export-dynamic-symbol=hos_posix_*",
            # the menu asks host/uw_defaults.c for the ultrawide mode: a module cannot see the exe's symbols
            # unless they are exported, and an unexported one stops afterglow_vk.so from loading at all
            "-Wl,--export-dynamic-symbol=hos_uw_*",
            # RX_VK_NOCPU_DEVICE=1: afterglow_vk.so finds the pool list through dlsym
            "-Wl,--export-dynamic-symbol=hos_nvn_pool_list",
        ] + atomic_link + pkg_libs + rpaths + [
            "-o", exe_path
        ]
    link_cmd += speed.link_flags(exe_path, os.path.join(build_dir, "lto_cache_" + opt_tag))
    prog.linking()   # (the LTO link takes minutes: finished stays false until it succeeded)
    t_link = time.time()
    res = subprocess.run(link_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        # ld.lld deletes the output on a failed link: say so loudly, on stdout as well as stderr, and
        # name the usual cause. 98% of these are a shell without the toolchain (see $D/wt/env.sh).
        detail = (res.stderr or "") + (res.stdout or "")
        note = ""
        try:
            st = os.stat(exe_path)
            note = f"\nthe previous {os.path.basename(exe_path)} is still in place, unchanged since {time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(st.st_mtime))}"
        except OSError:
            note = f"\n{os.path.basename(exe_path)} does not exist: nothing was produced"
        banner = (f"\n*** LINK FAILED ***  {os.path.basename(exe_path)} was NOT produced.{note}\n"
                  f"{detail.strip()}\n"
                  f"Hint: put clang, lld and pkg-config on PATH first (and "
                  f"LIBRARY_PATH); without lld the error is \"invalid linker name in argument '-fuse-ld=lld'\", "
                  f"without pkg-config it is '-lSDL2' or ffmpeg undefined symbols.\n"
                  f"Exit code 1.\n")
        print(banner, file=sys.stderr)
        print(banner)
        sys.exit(1)

    speed.write_stamp(exe_path, gen_dir, opt_tag, speed.chunk_flags(chunk_base) + chunk_tail)
    exe_size_mb = os.path.getsize(exe_path) / (1024 * 1024)
    print(f"Successfully linked {exe_path} ({exe_size_mb:.1f} MB) in {time.time() - t_link:.2f}s")
    if not win_any and not MAC and bundled_runtime_dir():
        n = copy_bundled_runtime(os.environ["AFTERGLOW_BUNDLE_RUNTIME"], args.work)
        print(f"Bundled {n} runtime library entries into {os.path.join(args.work, 'lib')}")
    if not win_mingw:
        write_icon(os.path.dirname(exe_path), args.work, win_msvc)
    prog.finish()   # (finished only once the whole build step succeeded)


def write_win_icon(out_dir, build_dir, toolchain):
    """Embed afterglow.ico into the Windows MinGW executable via .rc -> .res."""
    ico = next((p for p in (os.path.join(build_dir, "afterglow.ico"), str(env.REPO / "branding" / "afterglow.ico"),
                            os.path.join(out_dir, "afterglow.ico")) if os.path.exists(p)), None)
    svg = str(env.REPO / "branding" / "afterglow-sigil.svg")
    if not ico and os.path.exists(svg) and shutil.which("magick"):
        ico = os.path.join(build_dir, "afterglow.ico")
        subprocess.run(["magick", "-background", "none", svg, "-define", "icon:auto-resize=256,128,64,48,32,16", ico])
        ico = ico if os.path.exists(ico) else None
    if not ico:
        print("Windows icon skipped: no branding/afterglow.ico, none in the work folder, and no magick to draw one")
        return None
    rc = os.path.join(build_dir, "afterglow.rc")
    res = os.path.join(build_dir, "afterglow.res")
    with open(rc, "w") as f:
        f.write(f'1 ICON "{ico.replace(os.sep, "/")}"\n')
    for name in ("llvm-windres", "windres", "x86_64-w64-mingw32-windres", "llvm-rc"):
        tool = toolchain.find(name) if toolchain.mingw() else ""
        tool = tool if tool and os.path.isfile(tool) else shutil.which(name)
        if not tool:
            continue
        argv = [tool, "/fo", res, rc] if name == "llvm-rc" else [tool, "-O", "coff", "-o", res, rc]
        subprocess.run(argv, check=True)
        print(f"Windows icon: {ico} -> {os.path.basename(res)} ({os.path.getsize(res)} bytes) by {os.path.basename(tool)}")
        return res
    print("Windows icon skipped: no llvm-windres, windres or llvm-rc to compile the .rc")
    return None


def write_icon(out_dir, work, win_msvc=False):
    """afterglow.png beside the game: the window icon display_sdl.c loads (SDL 3.4+)."""
    svg = str(env.REPO / "branding" / "afterglow-sigil.svg")
    png = os.path.join(out_dir, "afterglow.png")
    made = os.path.join(work, "deps", "icon", "afterglow.png")   # (windows: win_build.icon's, with the exe's icon)
    if win_msvc and os.path.exists(made) and os.path.abspath(made) != os.path.abspath(png):
        if not os.path.exists(png) or os.path.getmtime(png) < os.path.getmtime(made):
            shutil.copyfile(made, png)
        return
    if not os.path.exists(svg) or (os.path.exists(png) and os.path.getmtime(png) >= os.path.getmtime(svg)):
        return
    for tool in (["rsvg-convert", "-w", "256", "-h", "256", "-o", png, svg],
                 ["magick", "-background", "none", svg, "-resize", "256x256", png]):
        if shutil.which(tool[0]) and subprocess.run(tool).returncode == 0:
            print(f"Window icon: {png}")
            return
    print("Window icon skipped: needs rsvg-convert or magick on PATH")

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
