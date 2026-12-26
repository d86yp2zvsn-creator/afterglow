"""AG_LIFT_MARKCOALESCE=1 (codegen.py): coalesce same-base marked stores within straight-line basic blocks.
Rewrites <=4096-byte store runs to unmarked _sp/_sp_o forms followed by one A64_MARK (off by default)."""
import os
import re

MAX_SPAN = 4096

_STORE_SIZE = {
    "store8": 1,
    "store16": 2,
    "store32": 4,
    "store64": 8,
    "stp32": 8,
    "stp64": 16,
    "stq": 16,
}

_OP = r"(store8|store16|store32|store64|stp32|stp64|stq)"
# A store at base + constant (already address-folded) or at base + 0
_STORE_OFF = re.compile(
    r"\brecomp_(?P<op>" + _OP + r")(?P<sp>_sp)?_o\(c,(?P<base>c->x\[(?P<reg>\d+)\]|c->sp),(?P<off>-?\d+),"
)
# An offset-0 store: recomp_<op>[_sp](c, base, ...)
_STORE_ZERO = re.compile(
    r"\brecomp_(?P<op>" + _OP + r")(?P<sp>_sp)?\(c,(?P<base>c->x\[(?P<reg>\d+)\]|c->sp),"
)
_ANY_STORE = re.compile(
    r"\brecomp_(?:store8|store16|store32|store64|stp32|stp64|stq)(?:_sp)?(?:_o)?\("
)

# Any write to a guest GPR c->x[N] or c->sp
_X_WRITE = re.compile(
    r"&c->x\[(\d+)\]|c->x\[(\d+)\]\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|(?:\+\+|--)\s*c->x\[(\d+)\]|c->x\[(\d+)\]\s*(?:\+\+|--)"
)
_SP_WRITE = re.compile(
    r"&c->sp\b|c->sp\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|(?:\+\+|--)\s*c->sp\b|c->sp\s*(?:\+\+|--)"
)
_OPAQUE_REGS = re.compile(r"c->x(?!\[\d+\])")
# Control flow, labels, calls, atomics, or barriers that end a straight-line basic block
_BARRIER = re.compile(
    r"^\s*L_[0-9a-fA-F]+:|"
    r"\b(?:goto|if|else|for|while|switch|case|default|return|TAILCALL|"
    r"f_[0-9a-f]{8}|imp_\w+|A64_ICALL|A64_IJUMP|a64_svc|recomp_svc|a64_trap|a64_poll|A64_POLL|"
    r"a64_stlr\w*|a64_ldar\w*|a64_cas\w*|a64_ldxr\w*|a64_stxr\w*|"
    r"recomp_(?:ld|st)a?x[rp]\w*|recomp_clrex|recomp_barrier|recomp_sj_\w+|recomp_v8_\w+|recomp_unhandled|"
    r"__atomic_\w+|A64_MARK\w*)\b"
)
# A call or guest-memory op that could observe dirty state; any such line flushes pending runs
_SIDE_EFFECT = re.compile(r"\b[A-Za-z_]\w*\s*\(|A64_PTR\b|\bA64_MARK\w*\(")
# Lines with ternary or nested blocks/multiple statements that might hide control flow
_FUNC_HEAD = re.compile(r"^(void f_[0-9a-f]{8}\w*\([^)]*\) \{)\n(.*)\n\}$", re.S)
_ONLY_PUNCT = re.compile(r"[\s{};]*")


def on():
    return os.environ.get("AG_LIFT_MARKCOALESCE", "").strip().lower() not in ("", "0", "off", "false", "no")


def _written_regs(line):
    out = set()
    for g in _X_WRITE.findall(line):
        out.add(int(next(x for x in g if x)))
    if _SP_WRITE.search(line):
        out.add(31)
    return out


def _call_end(line, start):
    depth = 0
    opened = False
    for i in range(start, len(line)):
        ch = line[i]
        if ch == "(":
            depth += 1
            opened = True
        elif ch == ")":
            depth -= 1
            if opened and depth == 0:
                return i + 1
    return None


def _line_stores(line):
    """Parse store calls on one line; None when there is anything else on the line."""
    raw = [(m, True, _STORE_OFF) for m in _STORE_OFF.finditer(line)]
    raw += [(m, False, _STORE_ZERO) for m in _STORE_ZERO.finditer(line)]
    raw.sort(key=lambda t: t[0].start())
    items = []
    pos = 0
    for m, is_off, _ in raw:
        end = _call_end(line, m.start())
        if end is None or not _ONLY_PUNCT.fullmatch(line[pos:m.start()]):
            return None
        # A nested call or memory read in the value arguments would run before this mark
        if _SIDE_EFFECT.search(line[m.end():end - 1]):
            return None
        op = m.group("op")
        sp = bool(m.group("sp"))
        reg = int(m.group("reg")) if m.group("reg") else 31
        items.append({
            "start": m.start(),
            "end": end,
            "line": None,
            "op": op,
            "sp": sp,
            "is_off": is_off,
            "base": m.group("base"),
            "reg": reg,
            "off": int(m.group("off")) if is_off else 0,
            "size": _STORE_SIZE[op],
            "marked": not sp,
        })
        pos = end
    if not _ONLY_PUNCT.fullmatch(line[pos:]):
        return None
    return items


def _insert_mark(line, base, lo, span):
    mark = "A64_MARK(A64_AT_O(%s, %d), %d);" % (base, lo, span)
    stripped = line.rstrip()
    if stripped.endswith("}"):
        idx = line.rfind("}")
        return line[:idx] + " " + mark + " " + line[idx:]
    return stripped + " " + mark


def coalesce(text, stats=None):
    """Coalesce same-base marked stores within straight-line basic blocks of a lifted function."""
    m = _FUNC_HEAD.match(text.strip())
    if not m or not _ANY_STORE.search(text):
        return text
    head, body = m.group(1), m.group(2)
    lines = body.split("\n")

    # pending[reg] = {lo, hi, base, items: [store dict, ...]}
    pending = {}
    unmark_lines = {}   # line_idx -> [store dict, ...]
    mark_after = {}     # line_idx -> [(base, lo, span), ...]

    def flush_reg(reg):
        entry = pending.pop(reg, None)
        if not entry:
            return
        items = entry["items"]
        marked = [it for it in items if it["marked"]]
        if len(marked) < 2:
            return
        for it in marked:
            unmark_lines.setdefault(it["line"], []).append(it)
        last_idx = items[-1]["line"]
        mark_after.setdefault(last_idx, []).append((entry["base"], entry["lo"], entry["hi"] - entry["lo"]))
        if stats is not None:
            stats["mark_coalesced_runs"] += 1
            stats["mark_coalesced_eliminated"] += len(marked) - 1

    def flush_all():
        for reg in list(pending):
            flush_reg(reg)

    for idx, line in enumerate(lines):
        if _BARRIER.search(line) or _OPAQUE_REGS.search(line):
            flush_all()
            continue

        writes = _written_regs(line)
        items = _line_stores(line) if _ANY_STORE.search(line) else []
        if not items:
            if _SIDE_EFFECT.search(line):
                flush_all()
            else:
                for w in writes:
                    flush_reg(w)
            continue

        if items is None:   # (store line with other statements: flush before it and leave it alone)
            flush_all()
            continue
        for it in items:
            it["line"] = idx
        regs = {it["reg"] for it in items}
        if len(regs) != 1:
            for r in regs:
                flush_reg(r)
            for w in writes:
                flush_reg(w)
            continue
        reg = next(iter(regs))
        if reg in writes:
            flush_reg(reg)
            for w in writes:
                flush_reg(w)
            continue
        for w in writes:
            flush_reg(w)

        line_lo = min(it["off"] for it in items)
        line_hi = max(it["off"] + it["size"] for it in items)
        if line_hi - line_lo > MAX_SPAN:
            flush_reg(reg)
            continue
        cur = pending.get(reg)
        if cur is not None:
            nlo = min(cur["lo"], line_lo)
            nhi = max(cur["hi"], line_hi)
            if nhi - nlo <= MAX_SPAN:
                cur["lo"], cur["hi"] = nlo, nhi
                cur["items"].extend(items)
            else:
                flush_reg(reg)
                pending[reg] = {"lo": line_lo, "hi": line_hi, "base": items[0]["base"], "items": list(items)}
        else:
            pending[reg] = {"lo": line_lo, "hi": line_hi, "base": items[0]["base"], "items": list(items)}

    flush_all()
    if not unmark_lines:
        return text

    for idx, its in unmark_lines.items():
        line = lines[idx]
        edits = []
        for it in its:
            if it["is_off"]:
                old = "recomp_%s_o(" % it["op"]
                new = "recomp_%s_sp_o(" % it["op"]
            else:
                old = "recomp_%s(" % it["op"]
                new = "recomp_%s_sp(" % it["op"]
            s = it["start"]
            edits.append((s, s + len(old), new))
        edits.sort(key=lambda e: e[0], reverse=True)
        for s, e, new in edits:
            line = line[:s] + new + line[e:]
        lines[idx] = line
    for idx, marks in mark_after.items():
        line = lines[idx]
        for base, lo, span in marks:
            line = _insert_mark(line, base, lo, span)
        lines[idx] = line

    return head + "\n" + "\n".join(lines) + "\n}\n"
