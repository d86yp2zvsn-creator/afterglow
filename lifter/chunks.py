"""Stable chunk boundaries for the lifted C (lift.py --write).

a64-kit's write() closes a chunk once it reaches CHUNK_BYTES of text, so a function that grows (a jump table found,
a fix in one form) moves every boundary after it, and build.py recompiles every chunk from there on: a fix to two
functions cost a full 45-minute rebuild. Here the boundaries are guest addresses, kept in work/image/chunks.txt:
a chunk ends after the last function below the next boundary, so only the chunks holding changed functions differ.
Without the file (or with --rechunk) the boundaries come from the sizes, as before, and are saved.

write()'s test is `size >= chunk_bytes`. chunk_bytes is a Boundaries instance: an int whose reflected comparison
(__le__, which Python tries first for a subclass on the right) decides from the function just emitted.

The functions' C is made by several processes (fork on Linux and macOS; lightweight sharded worker subprocesses on
Windows): each emits a run of consecutive functions from the lifter as it stands, and write() takes the texts in its own
order, as if it had made them. The lifter's counters (stats, unhandled, ijump, and any passed in `counters`, such as
codegen.stats) get each process's additions. The output is the one-process output, byte for byte
(tests/test_parallel_emit.py).
"""
import bisect
import collections
import multiprocessing
import os
import pickle
import queue
import re
import struct
import subprocess
import sys
import tempfile
import threading

if __name__ != "__main__":
    import a64_lift
    import lifted_c

FILE = "chunks.txt"


class Boundaries(int):
    def __new__(cls, size, starts, funcs):
        self = super().__new__(cls, size)
        self.starts = sorted(starts)
        self.recorded = []   # (without saved boundaries) where the size rule started a chunk
        self.current = None
        self.after = None    # the function emitted after `current`
        order = sorted(funcs)
        self.ends = set()
        for b in self.starts:
            i = bisect.bisect_left(order, b)
            if 0 < i < len(order):
                self.ends.add(order[i - 1])
        self.next_of = {a: b for a, b in zip(order, order[1:])}
        return self

    def __le__(self, size):   # `size >= self`
        e = self.current
        if self.starts:
            return e in self.ends
        if size >= int(self):
            nxt = self.next_of.get(e)
            if nxt is not None:
                self.recorded.append(nxt)
            return True
        return False


def load(img_dir):
    path = os.path.join(img_dir, FILE)
    if not os.path.exists(path):
        return []
    return [int(l, 16) for l in open(path) if l.strip() and not l.startswith("#")]


def save(img_dir, starts):
    with open(os.path.join(img_dir, FILE), "w") as f:
        f.write("# first guest address of each lifted C chunk after the first (nx2/chunks.py)\n")
        f.write("".join("%08x\n" % s for s in sorted(starts)))


def seed_from_gen(gen_dir):
    """The boundaries of an existing size-chunked lift: the first function defined in each code_NNN.c after the
    first"""
    starts = []
    pat = re.compile(r"^void f_([0-9a-f]+)\(Ctx \*__restrict A64_NOESC c\) \{")
    n = 1
    while os.path.exists(os.path.join(gen_dir, "code_%03d.c" % n)):
        for line in open(os.path.join(gen_dir, "code_%03d.c" % n)):
            m = pat.match(line)
            if m:
                starts.append(int(m.group(1), 16))
                break
        n += 1
    return starts


_job = None   # (the forked workers' view: the emitter, the instruction texts and the counters, inherited)


def _counts(counters):
    return [collections.Counter(c) for c in counters]


def _emit_run(es):
    emit, texts, counters = _job
    before = _counts(counters)
    out = [(e,) + tuple(emit(e, texts)) for e in es]
    return out, [collections.Counter({k: v - b.get(k, 0) for k, v in c.items() if v != b.get(k, 0)})
                 for b, c in zip(before, counters)]


def _available_gb():
    """Available physical memory in GB (Windows GlobalMemoryStatusEx, Linux /proc/meminfo, else None)"""
    if os.name == "nt":
        try:
            import ctypes

            class MEMORYSTATUSEX(ctypes.Structure):
                _fields_ = [
                    ("dwLength", ctypes.c_ulong),
                    ("dwMemoryLoad", ctypes.c_ulong),
                    ("ullTotalPhys", ctypes.c_ulonglong),
                    ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong),
                    ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong),
                    ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
                ]
            st = MEMORYSTATUSEX()
            st.dwLength = ctypes.sizeof(st)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(st)):
                return st.ullAvailPhys / (1024 ** 3)
        except Exception:
            pass
        return None
    try:
        with open("/proc/meminfo", encoding="ascii") as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1]) / (1024 * 1024)
    except (OSError, ValueError, IndexError):
        pass
    return None


def emit_jobs():
    """Processes for the emit: AFTERGLOW_LIFT_JOBS, else the cores this process may use, bounded by available memory.
    Linux/macOS use fork (at most 16, one per 2 GB available: a Steam Deck with 16 GB ran out with 8); Windows uses
    sharded worker subprocesses (at most 12, leaving 3 GB headroom + 1.5 GB per worker)."""
    if os.environ.get("AFTERGLOW_LIFT_JOBS"):
        return max(1, int(os.environ["AFTERGLOW_LIFT_JOBS"]))
    has_fork = "fork" in multiprocessing.get_all_start_methods()
    try:
        n = len(os.sched_getaffinity(0))
    except AttributeError:
        n = os.cpu_count() or 1
    gb = _available_gb()
    if has_fork:
        n = max(1, min(16, n))
        if gb is not None:
            n = max(1, min(n, int(gb // 2)))
        return n
    n = max(1, min(12, n - 2 if n >= 4 else n))
    if gb is not None:
        n = max(1, min(n, int(max(0.0, gb - 3.0) // 1.5)))
    return n


class _ShardDict(dict):
    """Per-batch slice of L.funcs whose membership test (`f in L.funcs`) still sees every function in the lift."""
    __slots__ = ("_all_keys",)

    def __init__(self, shard, all_keys):
        super().__init__(shard)
        self._all_keys = all_keys

    def __contains__(self, k):
        return k in self._all_keys


def _read_exact(stream, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = stream.read(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def _read_frame(stream):
    hdr = _read_exact(stream, 4)
    if hdr is None:
        return None
    (size,) = struct.unpack("<I", hdr)
    return _read_exact(stream, size)


def _write_frame(stream, payload):
    stream.write(struct.pack("<I", len(payload)))
    stream.write(payload)
    stream.flush()


_current_lifter = None   # (set by write(): allows _emit_spawn to find L even when emit is a closure)


def _spawn_counter_slots(L, counters):
    """Map each counter object in `counters` to a known worker counter name, or None if an unknown counter is present."""
    known = {id(L.stats): "stats", id(L.unhandled): "unhandled", id(L.ijump): "ijump"}
    cg = sys.modules.get("codegen")
    if cg is not None and hasattr(cg, "stats"):
        known[id(cg.stats)] = "codegen"
    slots = []
    for c in counters:
        name = known.get(id(c))
        if name is None:
            return None
        slots.append(name)
    return slots


def _emit_spawn(L, emit, order, texts, counters, jobs, run=500, on_emit=None):
    """Emit functions in parallel via lightweight sharded subprocesses (no fork required; works on Windows embedded Python)."""
    slots = _spawn_counter_slots(L, counters)
    if slots is None:
        return None
    before_pcs = set(getattr(L, "before", None) or ())
    wrap = getattr(L, "_ag_wrap", None) or {}
    parent_only = set()
    for e in order:
        if e in wrap or (before_pcs and not before_pcs.isdisjoint(L.funcs[e][0])):
            parent_only.add(e)
    installed = [m for m in ("insn", "lift_fixes", "seeds", "codegen") if m in sys.modules]
    shared = {
        "sys_path": list(sys.path),
        "installed": installed,
        "counter_slots": slots,
        "all_funcs": frozenset(L.funcs),
        "entries": L.entries,
        "hooks": L.hooks,
        "plt": L.plt,
        "names": L.names if L.comments else {},
        "comments": L.comments,
        "no_local": L.no_local,
        "jt": L.jt,
        "after": getattr(L, "after", {}),
        "devirt": getattr(L, "devirt", {}),
        "setjmp_owner": getattr(L, "setjmp_owner", {}),
        "v8_entry": getattr(L, "v8_entry", {}),
        "v8_catch": getattr(L, "v8_catch", {}),
        "_ag_eh": getattr(L, "_ag_eh", None),
        "_ag_flag_live": getattr(L, "_ag_flag_live", None),
        "_ag_callabi": getattr(L, "_ag_callabi", None),
        "_ag_hle": getattr(L, "_ag_hle", None),
    }

    def _gen():
        fd, shared_path = tempfile.mkstemp(prefix="ag_emit_", suffix=".pkl")
        try:
            with os.fdopen(fd, "wb") as f:
                pickle.dump(shared, f, protocol=pickle.HIGHEST_PROTOCOL)
        except BaseException:
            try:
                os.remove(shared_path)
            except OSError:
                pass
            raise

        batch_size = min(3000, max(run, len(order) // max(1, jobs * 4)))
        batches = [order[i:i + batch_size] for i in range(0, len(order), batch_size)]
        n_workers = min(jobs, len(batches))
        cflags = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0
        procs = []
        work_q = queue.Queue()
        done_q = queue.Queue()
        threads = []
        pcr = a64_lift.pc_relative

        def worker_loop(proc):
            try:
                while True:
                    item = work_q.get()
                    if item is None:
                        break
                    idx, payload = item
                    _write_frame(proc.stdin, payload)
                    resp = _read_frame(proc.stdout)
                    if resp is None:
                        raise EOFError("emit worker exited before replying")
                    out, deltas = pickle.loads(resp)
                    done_q.put((idx, out, deltas, None))
            except BaseException as exc:
                done_q.put((-1, None, None, exc))

        def submit(idx):
            es = batches[idx]
            worker_es = [e for e in es if e not in parent_only]
            if not worker_es:
                done_q.put((idx, [], None, None))
                return
            batch_funcs = {}
            batch_texts = {}
            for e in worker_es:
                bf = L.funcs[e]
                batch_funcs[e] = bf
                for pc, (k, w) in bf[0].items():
                    if k[0] == "op":
                        tk = (w, pc) if pcr(w) else w
                        if tk not in batch_texts:
                            batch_texts[tk] = texts[tk]
            payload = pickle.dumps((worker_es, batch_funcs, batch_texts), protocol=pickle.HIGHEST_PROTOCOL)
            work_q.put((idx, payload))

        done = 0
        emitted = 0
        failed = False
        try:
            cmd = [sys.executable, os.path.abspath(__file__), "--emit-worker", shared_path]
            for _ in range(n_workers):
                p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     bufsize=1 << 20, creationflags=cflags)
                procs.append(p)
                t = threading.Thread(target=worker_loop, args=(p,), daemon=True)
                t.start()
                threads.append(t)

            max_in_flight = n_workers * 2
            next_submit = 0
            while next_submit < len(batches) and next_submit < max_in_flight:
                submit(next_submit)
                next_submit += 1

            ready = {}
            while done < len(batches):
                while done not in ready:
                    idx, out, deltas, exc = done_q.get()
                    if exc is not None:
                        failed = True
                        break
                    ready[idx] = (out, deltas)
                if failed:
                    print("emit: a worker process stopped (out of memory?): the last %d of %d runs are emitted in this process"
                          % (len(batches) - done, len(batches)), flush=True)
                    break
                out, deltas = ready.pop(done)
                if deltas is not None:
                    for c, d in zip(counters, deltas):
                        for k, v in d.items():
                            c[k] = c.get(k, 0) + v
                es = batches[done]
                if next_submit < len(batches):
                    submit(next_submit)
                    next_submit += 1
                done += 1
                if parent_only and any(e in parent_only for e in es):
                    it = iter(out)
                    merged = [(e,) + tuple(emit(e, texts)) if e in parent_only else next(it) for e in es]
                else:
                    merged = out
                emitted += len(merged)
                if on_emit is not None:
                    on_emit(len(merged))
                print("emit: %d/%d functions (%.0f%%)" % (emitted, len(order), 100.0 * emitted / len(order)),
                      flush=True)
                yield from merged
        finally:
            if failed or done < len(batches):
                for p in procs:
                    try:
                        p.terminate()
                    except OSError:
                        pass
            for _ in procs:
                work_q.put(None)
            for t in threads:
                t.join(timeout=5)
            for p in procs:
                for stream in (p.stdin, p.stdout):
                    try:
                        if stream:
                            stream.close()
                    except (OSError, ValueError):
                        pass
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
            try:
                os.remove(shared_path)
            except OSError:
                pass
        if failed:
            for es in batches[done:]:
                batch_out = [(e,) + tuple(emit(e, texts)) for e in es]
                if on_emit is not None:
                    on_emit(len(batch_out))
                yield from batch_out

    return _gen()


def parallel_emit(emit, order, texts, counters, jobs, run=500, on_emit=None):
    """(e, text, refs) for every function of order, in order, emitted by `jobs` worker processes (fork on Unix,
    sharded worker subprocesses on Windows). A worker that dies (stopped for memory) ends the pool cleanly and
    emits the remaining runs in this process."""
    global _job
    if jobs <= 1 or len(order) < 2 * run:
        batch = 0
        for e in order:
            yield (e,) + tuple(emit(e, texts))
            batch += 1
            if on_emit is not None and batch >= 200:
                on_emit(batch)
                batch = 0
        if on_emit is not None and batch:
            on_emit(batch)
        return
    if "fork" not in multiprocessing.get_all_start_methods():
        L = getattr(emit, "__self__", None) or _current_lifter
        if L is None:
            cg = sys.modules.get("codegen")
            L = getattr(cg, "_lifter", None) if cg is not None else None
        if L is not None:
            gen = _emit_spawn(L, emit, order, texts, counters, jobs, run=run, on_emit=on_emit)
            if gen is not None:
                yield from gen
                return
        batch = 0
        for e in order:
            yield (e,) + tuple(emit(e, texts))
            batch += 1
            if on_emit is not None and batch >= 200:
                on_emit(batch)
                batch = 0
        if on_emit is not None and batch:
            on_emit(batch)
        return
    import gc
    from concurrent.futures import ProcessPoolExecutor
    from concurrent.futures.process import BrokenProcessPool
    runs = [order[i:i + run] for i in range(0, len(order), run)]
    done, emitted = 0, 0
    _job = (emit, texts, counters)
    gc.collect()
    gc.freeze()   # (the lift's objects out of the collector's sight: its passes would write to every page the children share)
    try:
        ctx = multiprocessing.get_context("fork")
        with ProcessPoolExecutor(max_workers=jobs, mp_context=ctx) as pool:
            for out, deltas in pool.map(_emit_run, runs):
                for c, d in zip(counters, deltas):
                    for k, v in d.items():
                        c[k] = c.get(k, 0) + v
                done += 1
                emitted += len(out)
                if on_emit is not None:
                    on_emit(len(out))
                print("emit: %d/%d functions (%.0f%%)" % (emitted, len(order), 100.0 * emitted / len(order)),
                      flush=True)
                yield from out
    except BrokenProcessPool:
        print("emit: a worker process stopped (out of memory?): the last %d of %d runs are emitted in this process"
              % (len(runs) - done, len(runs)), flush=True)
    finally:
        _job = None
        gc.unfreeze()
    for es in runs[done:]:
        for e in es:
            yield (e,) + tuple(emit(e, texts))
        if on_emit is not None:
            on_emit(len(es))


def write(L, gen_dir, img_dir, rechunk=False, counters=(), jobs=None, on_emit=None):
    """L.write(gen_dir) with stable boundaries; returns its files. counters: dicts the emit adds to besides the
    lifter's own (poll.stats); jobs: emit processes (emit_jobs())"""
    starts = [] if rechunk else load(img_dir)
    if not starts and not rechunk:
        starts = seed_from_gen(gen_dir)
    b = Boundaries(a64_lift.CHUNK_BYTES, starts, L.funcs)
    base_emit = L.emit_function
    jobs = emit_jobs() if jobs is None else jobs
    made = None

    def emit_function(e, texts):
        nonlocal made
        b.current = e
        if made is None:   # (the first call: write() has its texts now, and asks for the functions in sorted order)
            made = parallel_emit(base_emit, sorted(L.funcs), texts,
                                       [L.stats, L.unhandled, L.ijump] + list(counters), jobs, on_emit=on_emit)
        got = next(made, None)
        if got is None or got[0] != e:
            raise SystemExit("chunks: write() asked for f_%08x, the emit made %s" % (e, "f_%08x" % got[0] if got else "nothing"))
        return got[1], got[2]
    L.emit_function = emit_function
    global _current_lifter
    prev_lifter = _current_lifter
    _current_lifter = L
    try:
        files = L.write(gen_dir, chunk_bytes=b)
    finally:
        _current_lifter = prev_lifter
        del L.emit_function
        if made is not None:
            made.close()   # (the processes go now, not when the generator is collected)
    # (the numbered chunks only: files has code_hot.c too, and counting it skipped the first stale chunk, linked twice)
    n = sum(1 for f in files if re.fullmatch(r"code_\d{3}\.c", os.path.basename(f)))
    while os.path.exists(os.path.join(gen_dir, "code_%03d.c" % n)):   # (fewer chunks than the last lift)
        os.remove(os.path.join(gen_dir, "code_%03d.c" % n))
        n += 1
    # (a lift with no code_hot.c: no hot list, A64_HOT_CHUNK unset, or none of the listed functions in it. write() removes a
    # code_hot.c, but split_hot.py has renamed it code_hot.c.whole and left code_hot_*.c, which build.py compiled again: the
    # earlier lift's hot functions, each defined in a chunk too, linked twice)
    if not any(os.path.basename(f) == "code_hot.c" for f in files):
        for f in os.listdir(gen_dir):
            if f == "code_hot.c.whole" or HOT_PIECE.fullmatch(f):
                os.remove(os.path.join(gen_dir, f))
    files += split_big(gen_dir, files)
    save(img_dir, starts or b.recorded)
    print("chunks: %d, boundaries %s" % (len(files), "kept" if starts else "from sizes (saved)"))
    return files


HEAD = lifted_c.HEAD_NOTED if __name__ != "__main__" else None
PART = re.compile(r"code_(\d{3})_(\d+)\.c")
HOT_PIECE = re.compile(r"code_hot_\d+\.c")   # (nx2/split_hot.py's pieces of code_hot.c)
# (a function's compile time grows with the square of its size: LLVM's passes over one function of tens of thousands of blocks. Fitted to
# a cold build of the 48 chunks at -O1 on a 24-thread desktop: seconds ~ 1.5 x MB + 4.4 x MB^2 per function, so a function of QUAD bytes
# costs twice its size. A 24 MB chunk of small functions took ~45 s; one of 20 MB holding a few 2 MB functions, 350 s)
QUAD = 350000
COSTS = "chunk_costs.txt"   # (in the gen folder: each file's estimated compile cost, for build.py's order)


def fn_cost(size):
    """A function's estimated compile cost, in bytes of plain code"""
    return size + size * size // QUAD


def text_cost(text):
    """The estimated compile cost of a C file of lifted functions"""
    marks = lifted_c.unit_starts(text) + [len(text)]
    return marks[0] + sum(fn_cost(b - a) for a, b in zip(marks, marks[1:]))


def write_costs(gen_dir, costs):
    """Adds or replaces files' costs in chunk_costs.txt; costs: {file name: cost}"""
    path = os.path.join(gen_dir, COSTS)
    known = {}
    if os.path.exists(path):
        for line in open(path):
            name, _, n = line.partition(" ")
            if n.strip().isdigit() and os.path.exists(os.path.join(gen_dir, name)):
                known[name] = int(n)
    known.update(costs)
    with open(path, "w", newline="\n") as f:
        f.write("".join("%s %d\n" % kv for kv in sorted(known.items())))


def split_big(gen_dir, files, budget=None):
    """Chunks whose estimated compile time (fn_cost) is well past a plain chunk's, cut at function starts into parts of about equal
    cost: code_NNN.c, code_NNN_1.c ... A chunk of the giant functions took 350 s, alone at the end of the build, where a chunk of
    ordinary functions takes 45; the boundaries kept in chunks.txt also let chunks grow (44 MB beside 25). The first part keeps the
    name, so seed_from_gen and the boundaries are as before. Writes chunk_costs.txt for every chunk; returns the new parts' paths"""
    budget = budget or a64_lift.CHUNK_BYTES
    made, costs = [], {}
    for path in files:
        m = re.fullmatch(r"code_(\d{3})\.c", os.path.basename(path))
        if not m:
            continue
        with open(path, encoding="utf-8", newline="") as f:
            text = f.read()
        marks = lifted_c.unit_starts(text)
        ends = marks[1:] + [len(text)]
        cost = [fn_cost(b - a) for a, b in zip(marks, ends)]
        total = sum(cost)
        if total <= budget * 3 // 2 or len(marks) < 2:
            costs[os.path.basename(path)] = marks[0] + total if marks else len(text)
            continue
        parts = -(-total // budget)
        cuts, run, k = [0], 0, 1   # (indexes into marks where a part starts)
        for i, c in enumerate(cost):
            if i and run >= total * k // parts:
                cuts.append(i)
                k = run * parts // total + 1   # (past a giant function: the next share, not a sliver after it)
            run += c
        bounds = [marks[i] for i in cuts] + [len(text)]
        preamble = text[:marks[0]]
        for j in range(len(cuts)):
            out = path if j == 0 else os.path.join(gen_dir, "code_%s_%d.c" % (m.group(1), j))
            piece = text[:bounds[1]] if j == 0 else preamble + text[bounds[j]:bounds[j + 1]]
            with open(out, "w", encoding="utf-8", newline="\n") as f:
                f.write(piece)
            costs[os.path.basename(out)] = len(preamble) + sum(cost[cuts[j]:cuts[j + 1] if j + 1 < len(cuts) else len(cost)])
            if j:
                made.append(out)
        print("chunks: %s (%d MB, cost %d MB) in %d parts" % (os.path.basename(path), len(text) >> 20, total >> 20, len(cuts)))
    for f in os.listdir(gen_dir):   # (parts of an earlier lift that this one did not make)
        if PART.fullmatch(f) and os.path.join(gen_dir, f) not in made:
            os.remove(os.path.join(gen_dir, f))
    write_costs(gen_dir, costs)
    return made


def _worker_main(shared_path):
    """Subprocess entry point for Windows/non-fork parallel emission (chunks.py --emit-worker <shared.pkl>)."""
    # Keep fd 1 purely for binary framed replies; send any stray print() from module install to stderr.
    proto_fd = os.dup(1)
    os.dup2(2, 1)
    sys.stdout = sys.stderr
    proto_out = os.fdopen(proto_fd, "wb", buffering=1 << 20)
    proto_in = sys.stdin.buffer
    with open(shared_path, "rb") as f:
        shared = pickle.load(f)
    for p in reversed(shared["sys_path"]):
        if p not in sys.path:
            sys.path.insert(0, p)
    import a64_lift as _a64_lift
    mods = {}
    for name in shared["installed"]:
        m = __import__(name)
        m.install()
        mods[name] = m
    wL = object.__new__(_a64_lift.Lifter)
    wL.img = None
    wL.entries = shared["entries"]
    wL.hooks = shared["hooks"]
    wL.plt = shared["plt"]
    wL.names = shared["names"]
    wL.comments = shared["comments"]
    wL.no_local = shared["no_local"]
    wL.jt = shared["jt"]
    wL.after = shared["after"]
    wL.before = {}
    wL.devirt = shared["devirt"]
    wL.setjmp_owner = shared["setjmp_owner"]
    wL.v8_entry = shared["v8_entry"]
    wL.v8_catch = shared["v8_catch"]
    wL.stats = collections.Counter()
    wL.unhandled = collections.Counter()
    wL.ijump = collections.Counter()
    if shared["_ag_eh"] is not None:
        wL._ag_eh = shared["_ag_eh"]
    if shared["_ag_flag_live"] is not None:
        wL._ag_flag_live = shared["_ag_flag_live"]
    if shared["_ag_callabi"] is not None:
        wL._ag_callabi = shared["_ag_callabi"]
    if shared["_ag_hle"] is not None:
        wL._ag_hle = shared["_ag_hle"]
    all_funcs = shared["all_funcs"]
    cg = mods.get("codegen")
    slot_map = {"stats": wL.stats, "unhandled": wL.unhandled, "ijump": wL.ijump}
    if cg is not None and hasattr(cg, "stats"):
        slot_map["codegen"] = cg.stats
    slots = [slot_map[s] for s in shared["counter_slots"]]
    while True:
        raw = _read_frame(proto_in)
        if raw is None:
            break
        es, batch_funcs, batch_texts = pickle.loads(raw)
        for c in slots:
            c.clear()
        wL.funcs = _ShardDict(batch_funcs, all_funcs)
        out = [(e,) + tuple(wL.emit_function(e, batch_texts)) for e in es]
        deltas = [dict(c) for c in slots]
        _write_frame(proto_out, pickle.dumps((out, deltas), protocol=pickle.HIGHEST_PROTOCOL))
    proto_out.close()


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--emit-worker":
        _worker_main(sys.argv[2])
        sys.exit(0)
    raise SystemExit("usage: chunks.py --emit-worker <shared.pkl>")
