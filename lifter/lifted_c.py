"""Where the lifted functions begin in the lift's C (code_*.c): each definition is one line, `void f_<address>(Ctx *__restrict
A64_NOESC c) {`, its name in group 1. Small on purpose: nx2/build.py reads it for every compile, without the lifter.

HEAD                 the definitions alone (split_hot: a piece takes each function from its own line)
HEAD_NOTED           with the /* ... */ line the lift may put just above one (chunks: a part keeps a function's note with it)
HEAD_BYTES           HEAD, for bytes (build.py's memory estimate reads the files as they lie)

The lift writes its C with \\n line ends; a file with \\r\\n ones (written in text mode on Windows) is read the same: none of the
patterns needs the end of the definition's line, and a note's line may end in \\r\\n.
"""
import re

_DEF = r"void (f_[0-9a-f]+)\(Ctx \*__restrict A64_NOESC c\) \{"
HEAD = re.compile(r"^" + _DEF, re.M)
HEAD_NOTED = re.compile(r"^(?:/\* .* \*/\r?\n)?" + _DEF, re.M)
HEAD_BYTES = re.compile((r"^" + _DEF).encode(), re.M)


def unit_starts(text):
    """Start offsets of each lifted function unit in a chunk file, including any leading
    fastfp helper (`void f_<addr>(...); #if A64_FASTFP_HOST static ... a64_ffp_b_<addr> ... #endif`),
    PLT trace helper (`static ... void f_<addr>_trace(...) { ... }`), or `/* ... */` note."""
    starts = []
    for m in HEAD_NOTED.finditer(text):
        pos = m.start()
        fn = m.group(1)
        floor = starts[-1] if starts else 0
        if text.endswith("#endif\n", floor, pos) or text.endswith("#endif\r\n", floor, pos):
            nl = "\r\n" if text.endswith("#endif\r\n", floor, pos) else "\n"
            prefix = (
                "void %s(Ctx *__restrict A64_NOESC c);%s"
                "#if A64_FASTFP_HOST%s"
                "static __attribute__((noinline)) void a64_ffp_b_%s("
                % (fn, nl, nl, fn[2:])
            )
            at = text.rfind(prefix, floor, pos)
            if at >= 0 and (at == 0 or text[at - 1] == "\n"):
                pos = at
        elif pos > floor and text[pos - 1] == "\n":
            line_end = pos - 2 if pos >= 2 and text[pos - 2] == "\r" else pos - 1
            nl = text.rfind("\n", floor, line_end)
            line_start = nl + 1 if nl >= 0 else floor
            if text.startswith("static __attribute__((noinline, cold)) void %s_trace(" % fn, line_start, pos):
                pos = line_start
        starts.append(pos)
    return starts
