"""(afterglow) AG_LIFT_BODYCACHE=1, for lift.py --only (knob tests): the discovery cache's function bodies in a compact
form, so a test lift holds about 13 bytes per instruction instead of a dict entry, a tuple and three ints (the loaded
pickle was most of an --only lift's memory).

- Body is a read-only mapping pc -> (kind, word) with the dict's own key order: runs of consecutive pcs in the order the
  walk added them, the words, and one byte per instruction for kind ("op",). Other kinds are a64_lift.classify(word, pc)
  again, as the walk made them; a kind the cache holds that classify no longer gives is kept as it was (exc).
- <work>/discovered_funcs.bodies: built from discovered_funcs.pkl by the first lift with the knob (that one still loads
  the pickle), used by the later ones while the pickle's size and time are the same. The pickle itself is not written
  by a lift with the knob: walks of that lift go to the .bodies file.
- lift.py's --only gives the chosen functions to the writer as plain dicts and sets again (materialize), so the
  writer sees what it saw without the knob. The passes before that (setjmp owners, seeds, V8 entries and catches,
  hooks, call summaries, the sample) only read bodies.
"""
import array
import bisect
import collections.abc
import os
import pickle

import a64_lift

OP = ("op",)


def on():
    return os.environ.get("AG_LIFT_BODYCACHE", "").strip().lower() not in ("", "0", "off", "no")


class Body(collections.abc.Mapping):
    __slots__ = ("starts", "lens", "words", "ops", "exc", "_idx")

    def __init__(self, starts, lens, words, ops, exc):
        self.starts, self.lens, self.words, self.ops, self.exc = starts, lens, words, ops, exc
        self._idx = None

    @classmethod
    def from_dict(cls, body):
        starts, lens, words, ops, exc = array.array("Q"), array.array("I"), array.array("I"), bytearray(), {}
        prev = None
        for pc, (k, w) in body.items():
            if prev is not None and pc == prev + 4:
                lens[-1] += 1
            else:
                starts.append(pc)
                lens.append(1)
            prev = pc
            words.append(w)
            if k == OP:
                ops.append(1)
            else:
                ops.append(0)
                if a64_lift.classify(w, pc) != k:
                    exc[pc] = k
        return cls(starts, lens, words, bytes(ops), exc or None)

    def __reduce__(self):
        return Body, (self.starts, self.lens, self.words, self.ops, self.exc)

    def _index(self):
        if self._idx is None:
            offs, o = [], 0
            for n in self.lens:
                offs.append(o)
                o += n
            runs = sorted(zip(self.starts, self.lens, offs))
            self._idx = ([r[0] for r in runs], runs)
        return self._idx

    def _at(self, pc):
        """index of pc in words, or -1"""
        if not isinstance(pc, int) or pc & 3:
            return -1
        keys, runs = self._index()
        i = bisect.bisect_right(keys, pc) - 1
        if i < 0:
            return -1
        s, n, o = runs[i]
        j = (pc - s) >> 2
        return o + j if j < n else -1

    def _kind(self, i, pc, w):
        if self.ops[i]:
            return OP
        if self.exc and pc in self.exc:
            return self.exc[pc]
        return a64_lift.classify(w, pc)

    def __len__(self):
        return len(self.words)

    def __iter__(self):
        for s, n in zip(self.starts, self.lens):
            yield from range(s, s + 4 * n, 4)

    def __contains__(self, pc):
        return self._at(pc) >= 0

    def __getitem__(self, pc):
        i = self._at(pc)
        if i < 0:
            raise KeyError(pc)
        w = self.words[i]
        return self._kind(i, pc, w), w

    def items(self):
        return _View(self, lambda pc, kw: (pc, kw))

    def values(self):
        return _View(self, lambda pc, kw: kw)

    def _pairs(self):
        i = 0
        for s, n in zip(self.starts, self.lens):
            for pc in range(s, s + 4 * n, 4):
                w = self.words[i]
                yield pc, (self._kind(i, pc, w), w)
                i += 1


class _View:
    """items() / values() in key order without a lookup per key"""
    __slots__ = ("body", "f")

    def __init__(self, body, f):
        self.body, self.f = body, f

    def __len__(self):
        return len(self.body)

    def __iter__(self):
        f = self.f
        for pc, kw in self.body._pairs():
            yield f(pc, kw)


def compact(funcs):
    """every (dict body, set labels) of funcs as (Body, labels array), in place: each dict goes as soon as it is made"""
    for e in list(funcs):
        body, labels = funcs[e]
        if not isinstance(body, Body):
            funcs[e] = (Body.from_dict(body), array.array("Q", labels))


def materialize(funcs):
    """the same entries with plain dict bodies and set labels (what the writer sees without the knob)"""
    out = {}
    for e, (body, labels) in funcs.items():
        out[e] = (dict(body.items()) if isinstance(body, Body) else body,
                  labels if isinstance(labels, set) else set(labels))
    return out


def stamp(pkl_path):
    st = os.stat(pkl_path)
    return st.st_size, st.st_mtime_ns


def path(pkl_path):
    return os.path.splitext(pkl_path)[0] + ".bodies"


def load(pkl_path):
    """the .bodies data made from this discovered_funcs.pkl, or None (none yet, or made from another pickle)"""
    p = path(pkl_path)
    if not os.path.exists(p):
        return None
    with open(p, "rb") as f:
        d = pickle.load(f)
    return d if d.get("src") == stamp(pkl_path) else None


def save(pkl_path, L):
    """the lifter's funcs, jt, plt and stats as the .bodies file of this pickle (written beside, then renamed over)"""
    compact(L.funcs)
    p = path(pkl_path)
    tmp = p + ".tmp"
    try:
        with open(tmp, "wb") as f:
            pickle.dump({"src": stamp(pkl_path), "funcs": L.funcs, "jt": L.jt, "plt": L.plt, "stats": L.stats}, f,
                        protocol=pickle.HIGHEST_PROTOCOL)
        os.replace(tmp, p)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise
