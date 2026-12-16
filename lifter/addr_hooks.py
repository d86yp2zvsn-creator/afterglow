"""Address hooks (lift.py --hooks <files>, or AG_LIFT_HOOKS=<files>): host or plugin code at game addresses, which
have no symbols to hook by (main exports 30).

Which files (files() below): by default the product set scripts/hooks/dusk_plugin.txt (dusk_plugin's 13 sites: the
5 it always arms and the 8 movement / echo / smooth sites its switches arm) + scripts/hooks/speed.txt (H2's
towlower, on with HOS_FAST_TOWLOWER=1). Unarmed sites cost one byte test each, so a lift with them runs as one
without until a plugin or a knob turns them on. AG_LIFT_HOOKS / --hooks: several files separated by ';' (or
os.pathsep); the word `default` stands for the product set (`default;<more>` adds files); `none` = no hook file (the
lift as before 2026-12-05). The same line in two files is placed once; plugin sites are numbered by address whatever
the file order (install()).

One hook per line, '#' starts a comment:

    <module> <offset | symbol> <KIND> [<host function> | <expected word>]

module is main, subsdk0 or sdk; offset is 0x-prefixed hex from the module's base (the offsets of our function map, i.e. the lift's
address minus the module base); a symbol is a function the module defines. Kinds:

    REPLACE <fn>   f_<addr> tail-calls `void fn(Ctx *c)` and the body is not lifted, as the sdk's HLE hooks
    BEFORE <fn>    `int fn(Ctx *c)` at the function's entry; nonzero = handled: the function returns at once (x0 = result)
    AFTER <fn>     `void fn(Ctx *c)` when the function has returned, also through a tail call
    AT <fn>        `int fn(Ctx *c)` before the instruction there, in every lifted body that has it: HOS_SITE_RUN (0) runs
                   it, SKIP (1) goes on after it, RETURN (2) returns from the function, JUMP (3) goes to c->pc (an entry)
    PLUGIN [word]  a site the plugin may arm at run time (host/hos_plugin.c, lichii_plugin.h hook_instruction); while
                   unarmed it costs one byte test. word: the expected instruction word, checked against the image

BEFORE / AFTER make f_<addr> a wrapper of the lifted body, renamed f_<addr>_lifted, so a hook file changes no other
function. AT / PLUGIN sites keep the function's registers in the context (Lifter.no_local).
"""
import os
import re
import struct

KINDS = ("REPLACE", "BEFORE", "AFTER", "AT", "PLUGIN")
IDENT = re.compile(r"^[A-Za-z_]\w*$")
HEAD = "void f_%08x(Ctx *__restrict A64_NOESC c) {"
LIFTED = "void f_%08x_lifted(Ctx *__restrict A64_NOESC c) {"


class Hook:
    def __init__(self, line_no, module, where, kind, arg, addr):
        self.line_no, self.module, self.where, self.kind, self.arg, self.addr = line_no, module, where, kind, arg, addr

    def __repr__(self):
        return "%s %s %s%s (%#x)" % (self.module, self.where, self.kind, " " + self.arg if self.arg else "", self.addr)


DEFAULT_FILES = ("dusk_plugin.txt", "speed.txt")   # (scripts/hooks: the product lift's hook files)
NONE = ("none", "-")


def split_spec(spec):
    """the items of an AG_LIFT_HOOKS / --hooks value: ';' always, os.pathsep too (':' on POSIX; on Windows it is ';')"""
    items = [spec]
    for sep in {";", os.pathsep}:
        items = [p for x in items for p in x.split(sep)]
    return [x.strip() for x in items if x.strip()]


def files(spec, hooks_dir):
    """The hook files a lift uses, in order, each once: spec None or empty = DEFAULT_FILES in hooks_dir; `none` / `-` =
    []; else split_spec(spec), where the word `default` stands for DEFAULT_FILES. Exits on a file that does not exist."""
    if spec is not None and spec.strip().lower() in NONE:
        return []
    out, seen = [], set()
    for item in split_spec(spec or "default"):
        paths = ([os.path.join(hooks_dir, f) for f in DEFAULT_FILES] if item.lower() == "default"
                 else [os.path.expanduser(item)])
        for p in paths:
            p = os.path.abspath(p)
            key = os.path.normcase(p)
            if key in seen:
                continue
            if not os.path.isfile(p):
                raise SystemExit("address hooks: no hook file %s (AG_LIFT_HOOKS / --hooks %r)" % (p, spec))
            seen.add(key)
            out.append(p)
    return out


def parse(paths, img, skipped=None):
    """[Hook] from hook files (a list, or a string of them split by split_spec); exits naming the line on anything it
    cannot place. A line that repeats an earlier one (same address, kind and function / word) is left out and named in
    `skipped` (a list, if given): `default;<a file of the set>` is no error"""
    mods = {m.name: m for m in img.modules}
    out = []
    seen = {}
    if isinstance(paths, str):
        paths = split_spec(paths)
    lines = [(path, n, raw) for path in paths if path
             for n, raw in enumerate(open(path, encoding="utf-8"), 1)]
    for path, n, raw in lines:
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        f = line.split()

        def bad(why):
            raise SystemExit("%s:%d: %s: %s" % (path, n, why, raw.strip()))
        if len(f) < 3 or len(f) > 4:
            bad("expected <module> <offset|symbol> <kind> [<function>|<word>]")
        mod, where, kind = f[0], f[1], f[2].upper()
        arg = f[3] if len(f) > 3 else ""
        if mod not in mods:
            bad("module %r is not in this lift (%s)" % (mod, ", ".join(mods)))
        if kind not in KINDS:
            bad("kind %r (one of %s)" % (kind, ", ".join(KINDS)))
        m = mods[mod]
        if re.fullmatch(r"0[xX][0-9a-fA-F]+", where):   # (an offset is written 0x...: "add" may be a symbol)
            off = int(where, 16)
        else:
            sym = next((s for s in m.symbols if s["defined"] and s["name"] == where and s["type"] == "func"), None)
            if not sym:
                bad("%s defines no function %r" % (mod, where))
            off = sym["value"]
        size = (m.segments[2][0] + m.segments[2][1] + m.bss_size + 0xFFF) & ~0xFFF
        if off & 3 or off >= size:
            bad("offset %#x is not an instruction of %s" % (off, mod))
        if kind == "PLUGIN":
            if arg and not re.fullmatch(r"(0x)?[0-9a-fA-F]{1,8}", arg):
                bad("a PLUGIN line takes an expected word in hex, not %r" % arg)
        elif not IDENT.match(arg):
            bad("%s needs the host function's C name" % kind)
        key = (m.base + off, kind, int(arg, 16) if kind == "PLUGIN" and arg else arg)
        if key in seen:
            if skipped is not None:
                skipped.append("%s:%d (= %s)" % (os.path.basename(path), n, seen[key]))
            continue
        seen[key] = "%s:%d" % (os.path.basename(path), n)
        out.append(Hook(n, mod, where, kind, arg, m.base + off))
    return out


def splice(call, k=None):
    """The C run before a site's instruction: fn(lifter, pc, i, labels, body), for Lifter.before. `call` is the host
    call; k the plugin site's index (its armed byte guards the call), None for an AT hook (always called)"""
    def text(L, pc, i, labels, body):
        import a64_lift
        if pc + 4 in body and (pc + 4 not in L.entries or pc + 4 == L.cur):
            labels.add(pc + 4)
        skip = L.transfer(pc, pc + 4, labels, body)
        decl = ("extern unsigned char hos_site_armed[]; int hos_site_call(Ctx *A64_NOESC, unsigned int); " if k is not None
                else "int %s(Ctx *A64_NOESC); " % call)
        guard = "if (__builtin_expect(hos_site_armed[%d] != 0, 0)) " % k if k is not None else ""
        invoke = "hos_site_call(c, %du)" % k if k is not None else "%s(c)" % call
        return ("{ %s%s{ %sint _hk = %s;%s if (_hk == 1) { %s } else if (_hk == 2) { %sreturn; } "
                "else if (_hk == 3) { %sA64_IJUMP(c, c->pc); return; } } }"
                % (decl, guard, a64_lift.SYNC_ALL % i, invoke, a64_lift.SYNC_RELOAD % i, skip, a64_lift.SYNC_RET % i,
                   a64_lift.SYNC_TAIL % i))
    return text


class Installed:
    """What install() put in place: the wrapped functions, the plugin sites (sorted) and the summary lines"""
    def __init__(self):
        self.wrap = {}    # entry -> {"BEFORE": fn, "AFTER": fn}
        self.sites = []   # (address, word, module, offset) of each PLUGIN site, by address
        self.lines = []


def install(hooks, L, img):
    """Puts the hooks into the lifter before it writes: REPLACE into its hooks, AT / PLUGIN into Lifter.before, and the
    BEFORE / AFTER wrappers for wrap_emit(). Exits on a hook the lift cannot place."""
    got = Installed()
    base_of = {m.name: m.base for m in img.modules}
    containing = {}
    want = {h.addr for h in hooks if h.kind in ("AT", "PLUGIN")}
    if want:
        for e, (body, _) in L.funcs.items():
            for a in want:
                if a in body:
                    containing.setdefault(a, []).append(e)
    plugin = sorted({h.addr: h for h in hooks if h.kind == "PLUGIN"}.values(), key=lambda h: h.addr)
    index = {h.addr: k for k, h in enumerate(plugin)}
    for h in hooks:
        a = h.addr
        if a in L.hooks and h.kind != "REPLACE":
            raise SystemExit("hook line %d (%r): %#x is host code already (%s): hook that function instead"
                             % (h.line_no, h, a, L.hooks[a]))
        if h.kind in ("REPLACE", "BEFORE", "AFTER"):
            if a not in L.funcs and a not in L.hooks:
                raise SystemExit("hook line %d (%r): %#x is not a function entry of this lift (AT hooks an instruction)"
                                 % (h.line_no, h, a))
            if h.kind == "REPLACE":
                L.funcs.pop(a, None)
                L.hooks[a] = h.arg
                L.entries.add(a)
            else:
                slot = got.wrap.setdefault(a, {})
                if h.kind in slot:
                    raise SystemExit("hook line %d (%r): a second %s at %#x" % (h.line_no, h, h.kind, a))
                slot[h.kind] = h.arg
            got.lines.append("%s %#x -> %s" % (h.kind, a, h.arg))
            continue
        fns = containing.get(a, [])
        if not fns:
            raise SystemExit("hook line %d (%r): no lifted function has the instruction at %#x" % (h.line_no, h, a))
        plt = [e for e in fns if e in L.plt]
        if plt:
            raise SystemExit("hook line %d (%r): %#x is in a PLT stub (%s)" % (h.line_no, h, a, ", ".join("%#x" % e for e in plt)))
        if a in L.before:
            raise SystemExit("hook line %d (%r): a second site at %#x" % (h.line_no, h, a))
        word = img.word(a)
        if h.kind == "PLUGIN":
            if h.arg and int(h.arg, 16) != word:
                raise SystemExit("hook line %d (%r): the image has %08x at %#x, the line expects %s"
                                 % (h.line_no, h, word, a, h.arg))
            k = index[a]
            L.before[a] = splice(None, k)
            got.sites.append((a, word, h.module, a - base_of[h.module]))
        else:
            L.before[a] = splice(h.arg)
        L.no_local.update(fns)
        got.lines.append("%s %#x (word %08x) in %s" % (h.kind if h.kind == "AT" else "PLUGIN site %d" % index[a], a,
                                                     word, ", ".join("f_%08x" % e for e in sorted(fns))))
    # (by address, as the splices number them: host/hos_plugin.c finds a site by binary search and the splice's k
    # indexes hos_site_addr / hos_site_armed. In hook file order a hook file not sorted by address armed the wrong
    # site and refused others)
    got.sites.sort()
    if [s[0] for s in got.sites] != [h.addr for h in plugin]:
        raise SystemExit("addr_hooks: the PLUGIN sites placed are not the ones numbered")
    return got


def wrap_emit(L, wrap):
    """Lifter.emit_function for the BEFORE / AFTER functions: f_<addr> calls the hooks around f_<addr>_lifted, the
    body as it would be lifted without them"""
    base = L.emit_function

    def emit(e, texts):
        text, refs = base(e, texts)
        hk = wrap.get(e)
        if not hk:
            return text, refs
        head = HEAD % e
        at = text.find(head)
        if at < 0:
            raise SystemExit("addr_hooks: no definition line in f_%08x's C" % e)
        note, body = text[:at], text[at:].replace(head, LIFTED % e, 1)
        decl, call = [], []
        if "BEFORE" in hk:
            decl.append("int %s(Ctx *A64_NOESC);" % hk["BEFORE"])
        if "AFTER" in hk:
            decl.append("void %s(Ctx *A64_NOESC);" % hk["AFTER"])
        decl.append("void f_%08x_lifted(Ctx *A64_NOESC);" % e)
        if "BEFORE" in hk:
            call.append("if (%s(c)) return;" % hk["BEFORE"])
        call.append("f_%08x_lifted(c);" % e)
        if "AFTER" in hk:
            call.append("%s(c);" % hk["AFTER"])
        wrapper = "%s\n    %s\n    %s\n}\n" % (head, " ".join(decl), " ".join(call))
        return note + wrapper + body, refs
    return emit


def write_c(gen_dir, img, meta, got):
    """gen/a64_plugin.c, every lift (no sites without a hook file): the modules for the plugin's on_module_load (name,
    base, size, the NSO build id) and the PLUGIN sites for its hook_instruction (host/hos_plugin.c)"""
    mods = meta["modules"]
    ids = []
    for m in mods:
        b = bytes.fromhex(m["build_id"])[:32]
        ids.append(b + bytes(32 - len(b)))
    lines = ["/* Generated by lift.py (lifter/addr_hooks.py): the modules and plugin sites host/hos_plugin.c reads. */",
             "#include <stdint.h>",
             "const uint32_t hos_plugin_module_count = %d;" % len(mods),
             "const char *const hos_plugin_module_name[] = {%s};" % ", ".join('"%s"' % m["name"] for m in mods),
             "const uint64_t hos_plugin_module_base[] = {%s};" % ", ".join("%#xULL" % m["base"] for m in mods),
             "const uint64_t hos_plugin_module_size[] = {%s};" % ", ".join("%#xULL" % m["size"] for m in mods),
             "const uint8_t hos_plugin_module_build_id[][32] = {%s};"
             % ", ".join("{%s}" % ", ".join("0x%02x" % x for x in b) for b in ids),
             "const uint32_t hos_site_count = %d;" % len(got.sites)]
    if got.sites:
        lines += ["const uint64_t hos_site_addr[] = {%s};" % ", ".join("%#xULL" % s[0] for s in got.sites),
                  "const uint32_t hos_site_word[] = {%s};" % ", ".join("0x%08xu" % s[1] for s in got.sites),
                  "unsigned char hos_site_armed[%d] = {0};" % len(got.sites)]
    text = "\n".join(lines) + "\n"
    path = os.path.join(gen_dir, "a64_plugin.c")
    if not os.path.exists(path) or open(path).read() != text:
        open(path, "w", newline="\n").write(text)
