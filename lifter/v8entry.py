"""(afterglow) V8's exception handlers in lifted code.

An exception makes CEntry ask the runtime for the handler, set sp and fp to the handler frame's and BR to it. In lifted
code that BR comes from a host frame deep below the handler frame's, so a64_lift.py wraps the call the handler frame
is in (recomp_v8_push, a host setjmp); host/hos_setjmp.c hos_v8_unwind takes the BR there and longjmps back to that
call, which runs the handler in the handler frame's host frame, as on the console. Two frame kinds catch:

JSEntry, JSConstructEntry and JSRunMicrotasksEntry (an exception no JS frame catches, fp 0). Each jumps over a short
handler block, links a stack handler and calls its trampoline:

    b invoke
    handler: (store the exception in the isolate, x0 = the exception sentinel) b exit
    invoke:  (push the handler) bl <trampoline>  (pop it)  exit: ... ret

No branch reaches the handler: lift.py makes it an entry, and on the unwind JSEntry's frame runs it and returns.
Found by that shape (the handler's B goes back into the function after its one BL).

Interpreted frames (a JS try / catch, fp = the frame's): the handler is InterpreterEnterAtBytecode, which dispatches
the catch block's bytecode with lr = a stub that goes on at InterpreterEntryTrampoline's return from its dispatch
BLR. So the trampoline's dispatch BLR is wrapped, and on the unwind its frame calls InterpreterEnterAtBytecode in
place of the BLR and goes on after it. Found as the one BLR after a load from the dispatch table (x21), and the
builtin that starts straight into `adr x30` and later goes on at the trampoline's return (`add x17, x1, #offset;
br x17`); InterpreterEnterAtNextBytecode has that tail too, behind a branch.
"""
import a64_lift

HOST_TARGETS = {0x80025dd8, 0x80025ef8, 0x80026018}   # (host/hos_setjmp.c: JSEntry's, fatal there with no slot)
DISPATCH_TABLE = 21   # (V8's kInterpreterDispatchTableRegister on arm64)


def find(L, img, builtins):
    """{trampoline BL pc: handler address} of the builtins with the JSEntry shape"""
    out = {}
    for e in sorted(builtins):
        body = L.funcs.get(e, ({},))[0]
        for pc, (k, _w) in sorted(body.items()):
            if k[0] != "b":
                continue
            r, t = pc + 4, k[1]
            if r in body or not r < t <= r + 32 or t not in body:
                continue
            last = a64_lift.classify(img.word(t - 4), t - 4)
            if last[0] != "b" or any(a64_lift.classify(img.word(a), a)[0] != "op" for a in range(r, t - 4, 4)):
                continue
            x = last[1]
            bls = [p for p in body if t <= p < x and body[p][0][0] == "bl"]
            if x in body and x > t and len(bls) == 1:
                out[bls[0]] = r
    return out


def find_interpreter(L, img, builtins):
    """{InterpreterEntryTrampoline's dispatch BLR pc: InterpreterEnterAtBytecode}, or {} unless each is found once"""
    starts = sorted(builtins)
    iet = []
    for e in starts:
        for pc, (k, w) in L.funcs.get(e, ({},))[0].items():
            if k[0] == "blr":
                prev = img.word(pc - 4)   # (ldr xN, [x21, xM{, lsl #3}])
                if (prev & 0xFFE0EC00) == 0xF8606800 and (prev >> 5) & 31 == DISPATCH_TABLE and prev & 31 == k[1]:
                    iet.append((e, pc))
    if len(iet) != 1:
        return {}
    e, blr = iet[0]
    off = blr + 4 - e
    if off >= 4096:
        return {}
    tail = 0x91000000 | off << 10 | 1 << 5 | 17   # add x17, x1, #off
    enter = []
    for i, s in enumerate(starts):
        end = starts[i + 1] if i + 1 < len(starts) else s + 0x1000
        a = s
        while a < end and a64_lift.classify(img.word(a), a)[0] == "op":
            w = img.word(a)
            if (w & 0x9F00001F) == 0x1000001E:   # adr x30
                if any(img.word(t) == tail and img.word(t + 4) == 0xD61F0220 for t in range(a, end - 4, 4)):
                    enter.append(s)
                break
            a += 4
    return {blr: enter[0]} if len(enter) == 1 else {}


def apply(L, img, builtins):
    """Make the handlers entries (walked) and give the lifter its call sites (L.v8_entry); returns a log line"""
    entry, interp = find(L, img, builtins), find_interpreter(L, img, builtins)
    sites = {**entry, **interp}
    new = set(sites.values()) - set(L.funcs)
    L.entries |= new
    for e in sorted(new | {e for e, (body, _) in L.funcs.items() if not new.isdisjoint(body)}):
        L.funcs[e] = L.walk(e)   # (no function reaches a handler: none is cut by it)
    L.v8_entry = sites
    line = "V8 handlers: JSEntry %s; interpreter dispatch %s" % (
        " ".join("%#x" % r for r in sorted(entry.values())) or "none",
        " ".join("%#x -> %#x" % kv for kv in interp.items()) or "NOT FOUND (a JS catch of a runtime throw runs in the wrong host frame)")
    if set(entry.values()) != HOST_TARGETS:
        line += "; JSEntry handlers NOT the ones host/hos_setjmp.c takes"
    return line
