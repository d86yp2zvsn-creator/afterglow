"""Helpers for scripts/build.py --lib: host archive, export lists and the game library entry."""
import os
import re
import shutil
import subprocess
import sys
import tempfile


def _tool(names):
    # First on PATH, then the a64-kit toolchain's copy (emsdk/llvm-mingw).
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    try:
        import toolchain
        for n in names:
            p = toolchain.find(n)
            if p and os.path.isfile(p):
                return p
    except Exception:
        pass
    return None


def write_text(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    old = open(path, encoding="utf-8").read() if os.path.exists(path) else None
    if old != text:
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)


def paths(work, win_msvc):
    lib_dir = os.path.join(work, "lib")
    return (lib_dir,
            os.path.join(lib_dir, "afterglow_host.lib" if win_msvc else "libafterglow_host.a"),
            os.path.join(lib_dir, "afterglow_host.exports"),
            os.path.join(lib_dir, "afterglow_host.def"),
            os.path.join(lib_dir, "afterglow_host.exports.macos"))


def write_host_gen(gen_dir, out_dir):
    """Host-side copy of gen/a64.h whose inline helpers mark through the API table's a64_dirty pointer
    instead of referencing the game's a64_dirty symbol (which the host library must not link)."""
    src = open(os.path.join(gen_dir, "a64.h"), encoding="utf-8", errors="replace").read()
    out_lines = []
    for line in src.splitlines(keepends=True):
        if re.match(r"^\s*extern\s+uint8_t\s+a64_dirty(?:_sum)?\s*\[", line):
            continue
        out_lines.append(line)
    text = "".join(out_lines)
    prologue = (
        "\n#include <stdint.h>\n"
        "#ifdef __cplusplus\n"
        'extern "C" {\n'
        "#endif\n"
        "extern uint8_t *afterglow_host_a64_dirty;\n"
        "extern uint8_t *afterglow_host_a64_dirty_sum;\n"
        "#ifdef __cplusplus\n"
        "}\n"
        "#endif\n"
        "#define a64_dirty afterglow_host_a64_dirty\n"
        "#define a64_dirty_sum afterglow_host_a64_dirty_sum\n"
    )
    lines = text.splitlines(keepends=True)
    for i, line in enumerate(lines):
        if line.strip() == "#define A64_H":
            lines.insert(i + 1, prologue)
            break
    else:
        lines.insert(0, prologue)
    write_text(os.path.join(out_dir, "a64.h"), "".join(lines))


def rsp_text(paths, forward=True):
    """Response-file body: quoted paths; Windows tools and clang's parser want forward slashes."""
    return "\n".join('"%s"' % (p.replace("\\", "/") if forward else p) for p in paths) + "\n"


def _write_rsp(path, paths):
    rsp = path + ".rsp"
    d = os.path.dirname(rsp)
    if d:
        os.makedirs(d, exist_ok=True)
    with open(rsp, "w", encoding="utf-8", newline="\n") as f:
        f.write(rsp_text(paths))
    return rsp


def _nm_defined(objs, extern_only=True):
    nm = _tool(["llvm-nm", "nm"])
    if not nm:
        sys.exit("--lib: no nm or llvm-nm found to list symbols")
    llvm = "llvm-nm" in os.path.basename(nm).lower()
    if llvm:
        base = [nm, "--defined-only", "--format=posix"] + (["--extern-only"] if extern_only else [])
    else:
        base = [nm, "--defined-only", "-P"] + (["-g"] if extern_only else [])
    objs = list(objs)
    rsp = None
    if objs:
        fd, rsp = tempfile.mkstemp(prefix="afterglow_nm_", suffix=".rsp")
        os.close(fd)
        with open(rsp, "w", encoding="utf-8", newline="\n") as f:
            f.write(rsp_text(objs))
        cmd = base + ["@" + rsp]
    else:
        cmd = base
    try:
        r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
    finally:
        if rsp:
            try:
                os.remove(rsp)
            except OSError:
                pass
    if r.returncode:
        sys.exit("--lib: %s failed:\n%s" % (os.path.basename(nm), (r.stderr or r.stdout)[-3000:]))
    weak_external_aliases = set()
    weak_backed_elsewhere = set()
    entries = []
    name_re = re.compile(r"^[A-Za-z_][A-Za-z0-9_$.]*$")
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        name, kind = parts[0], parts[1]
        if name.startswith(".weak."):
            alias = name[len(".weak."):]
            if ".default." in alias:
                sym, target = alias.rsplit(".default.", 1)
                if sym and target:
                    value = parts[2] if len(parts) > 2 else ""
                    try:
                        is_zero = int(value, 16) == 0
                    except ValueError:
                        is_zero = False
                    if kind == "A" and is_zero:
                        weak_external_aliases.add(sym)
                    else:
                        weak_backed_elsewhere.add(sym)
            continue
        if kind in ("U", "u") or (extern_only and kind.islower()):
            continue
        if not name_re.match(name):
            continue
        entries.append((name, kind))
    strong_or_weak_backed = {name for name, kind in entries if kind not in ("W", "w")}
    syms = set()
    for name, kind in entries:
        if (kind in ("W", "w") and name in weak_external_aliases
                and name not in weak_backed_elsewhere and name not in strong_or_weak_backed):
            continue
        syms.add(name)
    return sorted(syms)


def write_host_exports(objs, lib_dir, win_msvc=False):
    _d, _a, exports_path, def_path, mac_path = paths(os.path.dirname(lib_dir), win_msvc)
    syms = sorted(set(_nm_defined(objs)))
    if not syms:
        sys.exit("--lib: the host objects define no global symbols")
    write_text(exports_path, "{\n" + "".join("    " + s + ";\n" for s in syms) + "};\n")
    write_text(def_path, "EXPORTS\n" + "".join("    " + s + "\n" for s in syms))
    write_text(mac_path, "".join("_" + s + "\n" for s in syms))
    return syms


def make_archive(path, objs, win_msvc=False, mac=False):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    try:
        os.remove(path)
    except OSError:
        pass
    if mac:
        tool = _tool(["libtool"])
        cmd = [tool, "-static", "-o", path] + list(objs) if tool else None
    elif win_msvc:
        tool = _tool(["llvm-lib", "lib.exe", "lib"])
        if tool:
            rsp = _write_rsp(path, objs)
            cmd = [tool, "/nologo", "/out:" + path, "@" + rsp]
        else:
            cmd = None
    else:
        tool = _tool(["llvm-ar", "ar"])
        if tool:
            rsp = _write_rsp(path, objs)
            cmd = [tool, "rcsD", path, "@" + rsp]
        else:
            cmd = None
    if not cmd:
        sys.exit("--lib: no archiver found (libtool/llvm-lib/llvm-ar/ar)")
    r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, text=True)
    if r.returncode:
        sys.exit("--lib: archiving %s failed:\n%s" % (path, (r.stderr or r.stdout)[-3000:]))


def filter_game_stubs(src, dst, host_exports):
    lines = open(src, encoding="utf-8", errors="replace").read().splitlines(keepends=True)
    out = []
    removed = kept = unmatched = 0
    for line in lines:
        if "__attribute__((weak))" in line and "imp_" in line:
            m = re.search(r"\b(imp_[A-Za-z0-9_$]+)\s*\(", line)
            if not m:
                unmatched += 1
                out.append(line)
                continue
            if m.group(1) in host_exports:
                removed += 1
                continue
            kept += 1
        out.append(line)
    if unmatched:
        sys.exit("--lib: %d weak stub lines in %s have no imp_* name: refusing to filter them"
                 % (unmatched, src))
    write_text(dst, "".join(out))
    return removed, kept


def _weak_def(src, start):
    """Return (name, end, header_end) for the A64_WEAK definition at start."""
    i, n = start, len(src)
    state = None
    depth = 0
    header_end = None
    name = None
    while i < n:
        ch = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if state is None:
            if ch == "/" and nxt == "/":
                state = "line"; i += 2; continue
            if ch == "/" and nxt == "*":
                state = "block"; i += 2; continue
            if ch == '"':
                state = "str"; i += 1; continue
            if ch == "'":
                state = "char"; i += 1; continue
            if header_end is None and ch == ";":
                sys.exit("--lib: weak declaration in a64_rt.c has no body: %s" % src[start:i].strip()[:80])
            if ch == "{":
                if header_end is None:
                    header_end = i
                    names = re.findall(r"([A-Za-z_][A-Za-z0-9_]*)\s*\(", src[start:header_end])
                    if not names:
                        sys.exit("--lib: weak definition in a64_rt.c has no function name: %s"
                                 % src[start:header_end].strip()[:80])
                    name = names[-1]
                depth += 1
            elif ch == "}":
                depth -= 1
                if header_end is not None and depth == 0:
                    return name, i + 1, header_end
        elif state == "line":
            if ch == "\n":
                state = None
        elif state == "block":
            if ch == "*" and nxt == "/":
                state = None; i += 2; continue
        elif state == "str":
            if ch == "\\":
                i += 2; continue
            if ch == '"':
                state = None
        elif state == "char":
            if ch == "\\":
                i += 2; continue
            if ch == "'":
                state = None
        i += 1
    sys.exit("--lib: weak definition in a64_rt.c has no closing brace: %s" % (name or src[start:start + 60]))


def filter_game_rt(src, dst, host_exports):
    """Drop A64_WEAK hook defaults whose names the host exports, so the game library never defines them."""
    text = open(src, encoding="utf-8", errors="replace").read()
    edits = []
    removed = kept = 0
    last_end = 0
    for m in re.finditer(r"(?m)^[ \t]*A64_WEAK\b", text):
        if m.start() < last_end:
            continue
        name, end, header_end = _weak_def(text, m.start())
        last_end = end
        if name in host_exports:
            seg = text[m.start():end]
            header = text[m.start():header_end].lstrip()
            if not re.match(r"A64_WEAK\b", header):
                sys.exit("--lib: weak definition %s in a64_rt.c has no A64_WEAK token" % name)
            header = re.sub(r"^A64_WEAK\b\s*", "", header, count=1).rstrip()
            extra = max(0, seg.count("\n") - header.count("\n"))
            edits.append((m.start(), end, header + ";" + "\n" * extra))
            removed += 1
        else:
            kept += 1
    if not edits:
        write_text(dst, text)
        return removed, kept
    out = []
    pos = 0
    for s, e, rep in edits:
        out.append(text[pos:s]); out.append(rep); pos = e
    out.append(text[pos:])
    write_text(dst, "".join(out))
    return removed, kept


def check_game_symbols(game_path, host_exports):
    """Fail the --lib build if the linked game library defines any symbol the host exports (local ones too)."""
    defined = _nm_defined([game_path], extern_only=False)
    clashes = sorted(set(defined) & set(host_exports))
    if clashes:
        sys.exit("--lib: game library %s defines %d symbol(s) exported by the host: %s"
                 % (os.path.basename(game_path), len(clashes), ", ".join(clashes)))
    return len(defined)


FUNCS = ["f_81242e20", "f_815f88a0", "f_81623300", "f_817729a0", "f_817e0b20", "f_818261c0",
         "f_81c604c4", "f_81c6f2c0", "f_81c6f800", "f_81c6fea0", "f_826b0930", "f_837af4a8",
         "f_83b0ed20", "f_83b95730"]
IMAGE = ["hos_entry_init_libc0", "hos_entry_init_libc1", "hos_entry_init_libc2",
         "hos_entry_nnMain", "hos_entry_nninitStartup", "hos_entry_nnosInitialize",
         "hos_image_base", "hos_image_end", "hos_main_build_id", "hos_main_stack_size",
         "hos_module_count", "hos_module_init", "hos_module_name", "hos_program_id",
         "hos_thread_exit_hook", "hos_thread_start_hook"]


# gen/a64_plugin.c's tables (host/hos_plugin.c); the weak defaults are host/hos_plugin_gen.c's, for a gen without them.
PLUGIN = ["hos_plugin_module_count", "hos_plugin_module_name", "hos_plugin_module_base", "hos_plugin_module_size",
          "hos_plugin_module_build_id", "hos_site_count", "hos_site_addr", "hos_site_word", "hos_site_armed"]
PLUGIN_DEFAULTS = [
    "__attribute__((weak)) const uint32_t hos_plugin_module_count = 0;",
    "__attribute__((weak)) const char *const hos_plugin_module_name[1] = {0};",
    "__attribute__((weak)) const uint64_t hos_plugin_module_base[1] = {0};",
    "__attribute__((weak)) const uint64_t hos_plugin_module_size[1] = {0};",
    "__attribute__((weak)) const uint8_t hos_plugin_module_build_id[1][32] = {{0}};",
    "__attribute__((weak)) const uint32_t hos_site_count = 0;",
    "__attribute__((weak)) const uint64_t hos_site_addr[1] = {0};",
    "__attribute__((weak)) const uint32_t hos_site_word[1] = {0};",
    "__attribute__((weak)) unsigned char hos_site_armed[1];",
]


def write_game_entry(path):
    lines = [
        "/* Generated by scripts/build.py --lib: the game library's exported host API table. */",
        "#include <stddef.h>",
        '#include "hos_game_api.h"',
        "extern uint8_t a64_dirty[];",
        "#ifdef A64_DIRTY_SUM",
        "extern uint8_t a64_dirty_sum[];",
        "#endif",
        "extern const uint32_t a64_fn_addr[];",
        "extern const uint32_t a64_fn_count;",
        "extern const A64Fn a64_fn_ptr[];",
        "extern uint64_t recomp_cntpct(Ctx *);",
    ]
    lines += ["extern void %s(Ctx *);" % f for f in FUNCS]
    lines += ["extern const uint64_t %s;" % n for n in IMAGE
              if n not in ("hos_main_build_id", "hos_module_count", "hos_module_init", "hos_module_name")]
    lines += ["extern const char hos_main_build_id[];",
              "extern const int hos_module_count;",
              "extern const uint64_t hos_module_init[];",
              "extern const char *const hos_module_name[];",
              *PLUGIN_DEFAULTS,
              "",
              "#if defined(_WIN32)",
              "#define AG_GAME_API __declspec(dllexport)",
              "#else",
              '#define AG_GAME_API __attribute__((visibility("default")))',
              "#endif",
              "",
              "AG_GAME_API AfterglowGameApi afterglow_game_api;",
              "",
              "static void afterglow_game_api_init(void) {",
              "    afterglow_game_api.p_a64_dirty = a64_dirty;",
              "#ifdef A64_DIRTY_SUM",
              "    afterglow_game_api.p_a64_dirty_sum = a64_dirty_sum;",
              "#else",
              "    afterglow_game_api.p_a64_dirty_sum = NULL;",
              "#endif",
              "    afterglow_game_api.p_a64_fn_addr = a64_fn_addr;",
              "    afterglow_game_api.p_a64_fn_count = a64_fn_count;",
              "    afterglow_game_api.p_a64_fn_ptr = a64_fn_ptr;",
              "    afterglow_game_api.p_a64_lookup = a64_lookup;",
              "    afterglow_game_api.p_a64_icall = a64_icall;",
              "    afterglow_game_api.p_recomp_cntpct = recomp_cntpct;",
    ]
    lines += ["    afterglow_game_api.p_%s = %s;" % (f, f) for f in FUNCS]
    lines += ["    afterglow_game_api.p_%s = %s;" % (n, n) for n in IMAGE]
    lines += ["    afterglow_game_api.p_%s = %s;" % (n, n) for n in PLUGIN]
    lines += ["}",
              "",
              "AG_GAME_API int afterglow_game_main(int argc, char **argv) {",
              "    afterglow_game_api_init();",
              "    afterglow_host_set_api(&afterglow_game_api);",
              "    return hos_main(argc, argv);",
              "}",
              ""]
    write_text(path, "\n".join(lines))


def write_game_def(path):
    write_text(path, "EXPORTS\n    afterglow_game_api DATA\n    afterglow_game_main\n")
