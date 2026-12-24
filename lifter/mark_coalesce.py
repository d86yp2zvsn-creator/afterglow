"""AG_LIFT_MARKCOALESCE=1 (codegen.py): coalesce same-base marked offset stores within straight-line basic blocks.
Rewrites <=4096-byte store runs to unmarked _sp_o forms followed by one A64_MARK (off by default)."""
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

# Match a single marked offset store using a direct guest base register c->x[N]
_MARKED_STORE_O = re.compile(
    r"\brecomp_(store8|store16|store32|store64|stp32|stp64|stq)_o\(c,c->x\[(\d+)\],(-?\d+),"
)
# Any write to a guest GPR c->x[N]
_REG_WRITE = re.compile(
    r"&c->x\[(\d+)\]|c->x\[(\d+)\]\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|(?:\+\+|--)\s*c->x\[(\d+)\]|c->x\[(\d+)\]\s*(?:\+\+|--)"
)
_OPAQUE_REGS = re.compile(r"c->x(?!\[\d+\])")
# Control flow, labels, calls, atomics, or barriers that end a straight-line basic block
_BARRIER = re.compile(
    r"^\s*L_[0-9a-fA-F]+:|"
    r"\b(?:goto|if|else|for|while|switch|case|default|return|TAILCALL|"
    r"f_[0-9a-f]{8}|imp_\w+|A64_ICALL|A64_IJUMP|a64_svc|recomp_svc|a64_trap|a64_poll|A64_POLL|"
    r"a64_stlr\w*|a64_ldar\w*|a64_cas\w*|a64_ldxr\w*|a64_stxr\w*|"
    r"recomp_(?:ld|st)a?x[rp]\w*|recomp_clrex|recomp_barrier|recomp_sj_\w+|recomp_v8_\w+|recomp_unhandled|"
    r"__atomic_\w+)\b"
)
# Lines with ternary or nested blocks/multiple statements that might hide control flow
_FUNC_HEAD = re.compile(r"^(void f_[0-9a-f]{8}\w*\([^)]*\) \{)\n(.*)\n\}$", re.S)


def on():
    return os.environ.get("AG_LIFT_MARKCOALESCE", "").strip().lower() not in ("", "0", "off", "false", "no")


def _written_regs(line):
    out = set()
    for g in _REG_WRITE.findall(line):
        out.add(int(next(x for x in g if x)))
    return out


def _insert_mark(line, reg, lo, span):
    mark = "A64_MARK(A64_AT_O(c->x[%d], %d), %d);" % (reg, lo, span)
    stripped = line.rstrip()
    if stripped.endswith("}"):
        idx = line.rfind("}")
        return line[:idx] + " " + mark + " " + line[idx:]
    return stripped + " " + mark


def coalesce(text, stats=None):
    """Coalesce same-base marked offset stores within straight-line basic blocks of a lifted function."""
    m = _FUNC_HEAD.match(text.strip())
    if not m or "_o(" not in text:
        return text
    head, body = m.group(1), m.group(2)
    lines = body.split("\n")

    # pending[reg] = [min_off, max_end, [(line_idx, op), ...]]
    pending = {}
    # Deferred edits: line_idx -> list of (old_op, new_op) or appended mark (reg, lo, span)
    unmark_lines = {}   # line_idx -> count/flag (replace _o( with _sp_o( on matched store)
    mark_after = {}     # line_idx -> [(reg, lo, span), ...]

    def flush_reg(reg):
        entry = pending.pop(reg, None)
        if not entry or len(entry[2]) < 2:
            return
        lo, hi, items = entry
        for lidx, op in items:
            unmark_lines.setdefault(lidx, []).append((op, reg))
        last_idx = items[-1][0]
        mark_after.setdefault(last_idx, []).append((reg, lo, hi - lo))
        if stats is not None:
            stats["mark_coalesced_runs"] += 1
            stats["mark_coalesced_eliminated"] += len(items) - 1

    def flush_all():
        for reg in list(pending):
            flush_reg(reg)

    for idx, line in enumerate(lines):
        if _BARRIER.search(line) or _OPAQUE_REGS.search(line):
            flush_all()
            continue

        writes = _written_regs(line)
        matches = list(_MARKED_STORE_O.finditer(line))
        if len(matches) == 1:
            sm = matches[0]
            op, reg, off = sm.group(1), int(sm.group(2)), int(sm.group(3))
            # If the same line also modifies `reg` (e.g., writeback), flush before and skip coalescing it
            if reg in writes:
                flush_reg(reg)
                for w in writes:
                    if w != reg:
                        flush_reg(w)
                continue
            sz = _STORE_SIZE[op]
            end = off + sz
            cur = pending.get(reg)
            if cur is not None:
                nlo = min(cur[0], off)
                nhi = max(cur[1], end)
                if nhi - nlo <= MAX_SPAN:
                    cur[0] = nlo
                    cur[1] = nhi
                    cur[2].append((idx, op))
                else:
                    flush_reg(reg)
                    pending[reg] = [off, end, [(idx, op)]]
            else:
                pending[reg] = [off, end, [(idx, op)]]
            for w in writes:
                flush_reg(w)
        else:
            # Multiple stores on one line (rare) or non-store line: flush any written registers
            if len(matches) > 1:
                for sm in matches:
                    flush_reg(int(sm.group(2)))
            for w in writes:
                flush_reg(w)

    flush_all()
    if not unmark_lines:
        return text

    for idx, pairs in unmark_lines.items():
        line = lines[idx]
        for op, reg in pairs:
            line = line.replace("recomp_%s_o(c,c->x[%d]," % (op, reg), "recomp_%s_sp_o(c,c->x[%d]," % (op, reg), 1)
        lines[idx] = line
    for idx, marks in mark_after.items():
        line = lines[idx]
        for reg, lo, span in marks:
            line = _insert_mark(line, reg, lo, span)
        lines[idx] = line

    return head + "\n" + "\n".join(lines) + "\n}\n"
