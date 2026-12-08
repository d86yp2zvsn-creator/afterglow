"""lifter/addr_hooks.py on a synthetic two-function image (no game data): BEFORE / AFTER wrap, AT and PLUGIN splices,
lift-time refusals, gen/a64_plugin.c. With --gen <a lift's gen folder> (its a64.h) it also compiles the emitted C.

Usage: python tests/test_addr_hooks.py [--gen <work>/sa/gen] [--keep <dir>]   (needs a64emit, built by build_emit.py)
"""
import argparse
import difflib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [os.path.join(REPO, d) for d in ("lifter", "third_party/a64-kit/lift", "third_party/a64-kit/hos",
                                                 "third_party/a64-kit/tools")]
import a64_lift  # noqa: E402
import a64emit  # noqa: E402
import addr_hooks  # noqa: E402

BASE = 0x80000000
CODE = [0xd503237f,   # f: pacibsp
        0xd10043ff,   #    sub sp, sp, #16
        0x91000400,   #    add x0, x0, #1        <- AT
        0x94000003,   #    bl g
        0x910043ff,   #    add sp, sp, #16
        0xd65f03c0,   #    ret
        0x91000800,   # g: add x0, x0, #2        <- PLUGIN
        0xd65f03c0]   #    ret
F, G = BASE, BASE + 0x18


class Module:
    name, base, bss_size = "main", BASE, 0
    symbols = [{"name": "f", "value": 0, "defined": True, "type": "func"},
               {"name": "g", "value": 0x18, "defined": True, "type": "func"}]
    segments = [(0, 0x20, ".text"), (0x20, 0, ".rodata"), (0x1000, 0, ".data")]


class Image:
    def __init__(self):
        self.mem = bytearray(struct.pack("<%dI" % len(CODE), *CODE)) + bytes(0x1000 - 4 * len(CODE))
        self.entries, self.hooks, self.names, self.modules = {F, G}, {}, {}, [Module()]

    def in_code(self, a):
        return a % 4 == 0 and BASE <= a < BASE + 4 * len(CODE)

    def word(self, a):
        return struct.unpack_from("<I", self.mem, a - BASE)[0]

    def read(self, a, n):
        return bytes(self.mem[a - BASE:a - BASE + n])


def lifter(img):
    L = a64_lift.Lifter(img)
    L.funcs = {e: L.walk(e) for e in sorted(img.entries)}
    return L


def emit(L, emit_fn=None):
    keys = {}
    for body, _ in L.funcs.values():
        for pc, (k, w) in body.items():
            if k[0] == "op":
                keys.setdefault((w, pc) if a64_lift.pc_relative(w) else w, (pc, w))
    order = list(keys)
    tx, fl = a64emit.translate([keys[x] for x in order])
    fpx = set()
    texts = dict(zip(order, zip((a64_lift.stack_stores(a64_lift.pack_flags(a64_lift.widen_vstores(
        a64_lift.vectorize_fpx(a64_lift.outline_fpx(t, fpx))))) for t in tx), fl)))
    fn = emit_fn or L.emit_function
    out, refs = {}, set()
    for e in sorted(L.funcs):
        out[e], r = fn(e, texts)
        refs |= r
    return out, refs, fpx


def hook_file(tmp, text):
    path = os.path.join(tmp, "hooks_%d.txt" % len(os.listdir(tmp)))
    open(path, "w").write(text)
    return path


def refused(tmp, img, text, why):
    try:
        addr_hooks.install(addr_hooks.parse(hook_file(tmp, text), img), lifter(img), img)
    except SystemExit as e:
        if why in str(e):
            return True
        raise AssertionError("refused for another reason: %s" % e)
    raise AssertionError("not refused: %r" % text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gen", help="a lift's gen folder: compile the emitted C against its a64.h")
    ap.add_argument("--keep", help="write the emitted C here")
    args = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="addr_hooks_")
    try:
        img = Image()
        L0 = lifter(img)
        plain, _, _ = emit(L0)

        L = lifter(img)
        got = addr_hooks.install(addr_hooks.parse(hook_file(tmp, "main f BEFORE t_before\nmain f AFTER t_after\n"
                                                         "main 0x8 AT t_at  # add x0\nmain g PLUGIN 91000800\n"), img),
                                 L, img)
        hooked, refs, fpx = emit(L, addr_hooks.wrap_emit(L, got.wrap))
        checks = 0

        # f: a wrapper, then the lifted body as before but renamed, with the AT splice before 0x80000008 only
        hf, pf = hooked[F], plain[F]
        assert hf.startswith(addr_hooks.HEAD % F), hf[:200]
        wrapper, body = hf.split(addr_hooks.LIFTED % F, 1)
        assert "if (t_before(c)) return; f_%08x_lifted(c); t_after(c);" % F in wrapper, wrapper
        body = addr_hooks.HEAD % F + body
        extra = []
        for op in difflib.SequenceMatcher(None, pf.splitlines(), body.splitlines()).get_opcodes():
            tag, a1, a2, b1, b2 = op
            assert tag in ("equal", "insert"), (op, pf.splitlines()[a1:a2], body.splitlines()[b1:b2])
            extra += body.splitlines()[b1:b2] if tag == "insert" else []
        assert all("_hk" in x or re.fullmatch(r"L_[0-9a-f]{8}:;", x) for x in extra), extra
        assert sum("t_at(c)" in x for x in extra) == 1, extra
        at = body.index("t_at(c)")
        assert at < body.index("c->x[0]"), body   # (before the add, the first use of x0)
        checks += 1

        # g: the plugin site, guarded by its armed byte, before its first instruction
        hg, pg = hooked[G], plain[G]
        assert "hos_site_armed[0]" in hg and "hos_site_call(c, 0u)" in hg, hg
        diff = [x for x in difflib.ndiff(pg.splitlines(), hg.splitlines()) if x[:1] in "+-"]
        assert all(x.startswith("+ ") and ("_hk" in x or re.fullmatch(r"\+ L_[0-9a-f]{8}:;", x)) for x in diff), diff
        checks += 1

        # a64_plugin.c
        meta = {"modules": [{"name": "main", "base": BASE, "size": 0x1000, "build_id": "14925e87" + "00" * 16}]}
        addr_hooks.write_c(tmp, img, meta, got)
        c = open(os.path.join(tmp, "a64_plugin.c")).read()
        assert "hos_site_count = 1;" in c and "0x80000018ULL" in c and "0x91000800u" in c and "hos_site_armed[1]" in c, c
        assert "0x14, 0x92, 0x5e, 0x87, 0x00" in c, c
        addr_hooks.write_c(tmp, img, meta, addr_hooks.Installed())
        c0 = open(os.path.join(tmp, "a64_plugin.c")).read()
        assert "hos_site_count = 0;" in c0 and "hos_site_armed" not in c0, c0
        checks += 1

        # sites in a hook file not sorted by address: the table is by address (host/hos_plugin.c site_index is a
        # binary search) and each splice's k is its own address's place in it (dusk_plugin.txt lists 0x151ba5c first:
        # the table came out in file order, so 3 of dusk_plugin's 5 hooks were refused and 2 armed other sites)
        L2 = lifter(img)
        got2 = addr_hooks.install(addr_hooks.parse(hook_file(tmp, "main g PLUGIN\nmain 0x8 PLUGIN 91000400\n"), img),
                                  L2, img)
        out2, _, _ = emit(L2)
        addr_hooks.write_c(tmp, img, meta, got2)
        c2 = open(os.path.join(tmp, "a64_plugin.c")).read()
        table = [int(x, 16) for x in re.search(r"hos_site_addr\[\] = \{([^}]*)\}", c2).group(1).replace("ULL", "").split(",")]
        assert table == sorted(table) == [BASE + 8, G], c2

        def site_index(address):   # (host/hos_plugin.c)
            lo, hi = 0, len(table)
            while lo < hi:
                mid = (lo + hi) // 2
                if table[mid] < address:
                    lo = mid + 1
                else:
                    hi = mid
            return lo if lo < len(table) and table[lo] == address else -1
        for e, a in ((F, BASE + 8), (G, G)):
            ks = re.findall(r"hos_site_call\(c, (\d+)u\)", out2[e])
            assert ks == [str(site_index(a))], (hex(a), ks)
        checks += 1

        # several hook files (AG_LIFT_HOOKS / --hooks, 2026-12-05): files() gives the default set (dusk_plugin.txt +
        # speed.txt beside lift.py) when nothing is set, `default;<more>` adds files, `none` gives none; the converter's
        # `{src}\scripts\hooks\...` form names the same files; whatever the order of the files, the site table is by
        # address and each splice's k is its own site's place; a line repeated in a second file is placed once
        src = os.path.join(tmp, "src")
        hooks_dir = os.path.join(src, "scripts", "hooks")
        os.makedirs(hooks_dir)
        fa, fb = (os.path.join(hooks_dir, f) for f in addr_hooks.DEFAULT_FILES)
        open(fa, "w").write("main g PLUGIN 91000800   # (as dusk_plugin.txt: plugin sites)\n")
        open(fb, "w").write("main f BEFORE t_before   # (as speed.txt: a BEFORE hook)\n")
        fx = hook_file(tmp, "main 0x8 PLUGIN 91000400\n")
        fdup = hook_file(tmp, "main 0x18 PLUGIN 0x91000800   # the same site as in fa, written another way\n")
        assert addr_hooks.files(None, hooks_dir) == addr_hooks.files("", hooks_dir) == [fa, fb]
        assert addr_hooks.files("default", hooks_dir) == addr_hooks.files("DEFAULT", hooks_dir) == [fa, fb]
        assert addr_hooks.files("none", hooks_dir) == addr_hooks.files(" None ", hooks_dir) == \
            addr_hooks.files("-", hooks_dir) == []
        assert addr_hooks.files("default;" + fx, hooks_dir) == [fa, fb, fx]
        again = fa.upper() if os.name == "nt" else fa   # (Windows: one file whatever the case of its name)
        assert addr_hooks.files(fx + ";default;" + again, hooks_dir) == [fx, fa, fb]
        assert addr_hooks.files(fx + os.pathsep + fb, hooks_dir) == [fx, fb]
        conv = ";".join(os.path.join("{src}", "scripts", "hooks", f) for f in addr_hooks.DEFAULT_FILES)
        assert addr_hooks.files(conv.replace("{src}", src), os.path.join(tmp, "elsewhere")) == [fa, fb]
        try:
            addr_hooks.files("default;" + os.path.join(tmp, "nosuch.txt"), hooks_dir)
            raise AssertionError("a missing hook file was not refused")
        except SystemExit as e:
            assert "no hook file" in str(e), e
        for order in ([fa, fb, fx], [fx, fb, fa], [fb, fx, fa, fdup]):
            for spec in (order, ";".join(order), os.pathsep.join(order)):
                L3, skipped = lifter(img), []
                got3 = addr_hooks.install(addr_hooks.parse(spec, img, skipped), L3, img)
                assert skipped == (["%s:1 (= %s:1)" % (os.path.basename(fdup), os.path.basename(fa))]
                                   if fdup in order else []), skipped
                out3, _, _ = emit(L3, addr_hooks.wrap_emit(L3, got3.wrap))
                addr_hooks.write_c(tmp, img, meta, got3)
                c3 = open(os.path.join(tmp, "a64_plugin.c")).read()
                t3 = [int(x, 16) for x in
                      re.search(r"hos_site_addr\[\] = \{([^}]*)\}", c3).group(1).replace("ULL", "").split(",")]
                assert t3 == [BASE + 8, G] and "hos_site_count = 2;" in c3, (order, c3)
                assert re.findall(r"hos_site_call\(c, (\d+)u\)", out3[F]) == ["0"], (order, out3[F])
                assert re.findall(r"hos_site_call\(c, (\d+)u\)", out3[G]) == ["1"], (order, out3[G])
                assert "if (t_before(c)) return;" in out3[F], order
                assert len(got3.lines) == 3, got3.lines
        checks += 1

        # refusals at lift time
        refused(tmp, img, "main g PLUGIN d503237f\n", "the image has 91000800")
        refused(tmp, img, "main 0x8 BEFORE t\n", "not a function entry")
        refused(tmp, img, "main 0x40 AT t\n", "no lifted function has")
        refused(tmp, img, "main 0x6 AT t\n", "not an instruction")
        refused(tmp, img, "main nosuch BEFORE t\n", "defines no function")
        refused(tmp, img, "sdk 0x0 BEFORE t\n", "not in this lift")
        refused(tmp, img, "main f BEFORE t\nmain f BEFORE u\n", "a second BEFORE")
        refused(tmp, img, "main 0x8 AT t\nmain 0x8 PLUGIN\n", "a second site")
        checks += 1

        # the emitted C compiles against a real a64.h
        if args.gen:
            src = os.path.join(tmp, "fns.c")
            with open(os.path.join(tmp, "a64_fpx.h"), "w", newline="\n") as f:
                f.write(a64_lift.fpx_header(fpx))
            with open(src, "w", newline="\n") as f:
                f.write('#include "a64.h"\n' + "".join("void %s(Ctx *A64_NOESC);\n" % d for d in sorted(refs)))
                f.write("".join(hooked[e] for e in sorted(hooked)))
            clang = shutil.which("clang") or "clang"
            target = ["--target=x86_64-pc-windows-msvc"] if os.name == "nt" else []
            r = subprocess.run([clang] + target + ["-O1", "-c", "-I" + tmp, "-I" + args.gen, src, "-o",
                                                   os.path.join(tmp, "fns.o")], capture_output=True, text=True)
            assert r.returncode == 0, r.stderr[-3000:]
            checks += 1
        if args.keep:
            os.makedirs(args.keep, exist_ok=True)
            for e in hooked:
                open(os.path.join(args.keep, "f_%08x.hooked.c" % e), "w", newline="\n").write(hooked[e])
                open(os.path.join(args.keep, "f_%08x.plain.c" % e), "w", newline="\n").write(plain[e])
        print("test_addr_hooks: %d checks passed%s" % (checks, "" if args.gen else " (no --gen: not compiled)"))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
