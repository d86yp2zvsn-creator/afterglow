"""lifter/chunks.py parallel chunk emission on synthetic code, no game data.

Verifies the sharded subprocess path used on Windows (and any non-fork platform):
  - Byte-for-byte identical C files, headers, tables and chunk costs vs jobs=1.
  - Exact counter parity (L.stats, L.unhandled, L.ijump, codegen.stats) across batches.
  - Full codegen knob parity (REGLOCALS, FLAGLOCALS, DEADFLAGS cross-shard tail calls,
    ADDRFOLD, BITOPS, ORDERED_LOADS, VMOVE, FASTFP, MARKCOALESCE) plus parent-only
    L.before / BEFORE-AFTER wrapper hooks interleaved in exact order.
  - emit_jobs() RAM budgeting and AFTERGLOW_LIFT_JOBS override.
  - Graceful single-process fallback when a worker stops unexpectedly.

    python3 -m unittest tests.test_parallel_emit
"""
import collections
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import a64_lift  # noqa: E402
import chunks  # noqa: E402

# Synthetic AArch64 encodings (clean-room)
RET = 0xD65F03C0
NOP = 0xD503201F
ADD_X0_X0_1 = 0x91000400       # add x0, x0, #1
ADD_X1_X1_2 = 0x91000821       # add x1, x1, #2
SUB_X2_X0_X1 = 0xCB010002      # sub x2, x0, x1
CMP_X0_1 = 0xF100041F          # cmp x0, #1
CMP_X1_2 = 0xF100083F          # cmp x1, #2
LDR_X0_X1_16 = 0xF9400820      # ldr x0, [x1, #16]
STR_X0_X1_16 = 0xF9000820      # str x0, [x1, #16]
STR_X2_X1_24 = 0xF9000C22      # str x2, [x1, #24]
ADRP_X3_0 = 0x90000003         # adrp x3, #0  (pc-relative)
FADD_S0_S0_S1 = 0x1E212800     # fadd s0, s0, s1
FMUL_S2_S0_S1 = 0x1E210802     # fmul s2, s0, s1
BR_X8 = 0xD61F0100             # br x8 (unsolved ijump / jump table)
UDF_0 = 0x00000000             # unhandled opcode -> increments L.unhandled


def enc_b(at, to):
    return 0x14000000 | (((to - at) // 4) & 0x3FFFFFF)


def enc_bl(at, to):
    return 0x94000000 | (((to - at) // 4) & 0x3FFFFFF)


def enc_bcond_eq(at, to):
    return 0x54000000 | ((((to - at) // 4) & 0x7FFFF) << 5)


class _SynthImg:
    def __init__(self, code, entries, eh_starts=None, hooks=None):
        self.code = code
        self.entries = set(entries)
        self.eh_starts = set(eh_starts if eh_starts is not None else entries)
        self.hooks = dict(hooks or {})
        self.names = {e: "sym_%x" % e for e in list(entries)[:10]}

    def in_code(self, a):
        return a in self.code

    def word(self, a):
        return self.code.get(a, 0)


def _build_synthetic_lifter(n_funcs=120, comments=False):
    """Build a synthetic Lifter with cross-batch tail calls, pc-relative ops, jump tables,
    unhandled ops, and hooks — enough to exercise every codegen & chunks path."""
    base = 0x80010000
    stride = 0x40
    entries = [base + i * stride for i in range(n_funcs)]
    code = {}
    jt = {}
    for i, e in enumerate(entries):
        nxt = entries[(i + 1) % n_funcs]
        far = entries[(i + n_funcs // 2) % n_funcs]   # crosses batch boundaries
        kind = i % 6
        if kind == 0:
            # Tail call to far function after CMP (tests cross-shard dead_flags + _ShardDict)
            insns = [ADD_X0_X0_1, LDR_X0_X1_16, STR_X0_X1_16, STR_X2_X1_24,
                     CMP_X0_1, enc_b(e + 20, far)]
        elif kind == 1:
            # Writes flags before reading, plus PC-relative ADRP
            insns = [ADRP_X3_0, CMP_X1_2, enc_bcond_eq(e + 8, e + 16),
                     ADD_X1_X1_2, RET]
        elif kind == 2:
            # Direct call + FP ops
            insns = [FADD_S0_S0_S1, FMUL_S2_S0_S1, FADD_S0_S0_S1,
                     enc_bl(e + 12, nxt), SUB_X2_X0_X1, RET]
        elif kind == 3:
            # Jump table BR (tests L.jt in worker)
            insns = [ADD_X0_X0_1, BR_X8, ADD_X1_X1_2, RET, SUB_X2_X0_X1, RET]
            jt[e + 4] = [e + 8, e + 16]
        elif kind == 4:
            # Unsolved BR (increments L.ijump) + unhandled op (increments L.unhandled)
            insns = [CMP_X0_1, enc_bcond_eq(e + 4, e + 12), BR_X8, UDF_0, RET]
        else:
            # Reads Z flag immediately on entry (cross-shard tail-call caller must keep Z!)
            insns = [enc_bcond_eq(e, e + 12), ADD_X0_X0_1, NOP, RET]
        for k, w in enumerate(insns):
            code[e + 4 * k] = w

    img = _SynthImg(code, entries)
    L = a64_lift.Lifter(img, comments=comments)
    L.jt.update(jt)
    L.discover()
    return L, entries


def _run_knobs_parity_subprocess(use_spawn, env_extra, n_funcs=120, jobs=3):
    """Run a full chunks.write() in a clean subprocess so codegen.install() patches are isolated."""
    script = r"""
import hashlib, json, os, sys, tempfile
repo = sys.argv[1]
use_spawn = sys.argv[2] == "1"
n_funcs = int(sys.argv[3])
jobs = int(sys.argv[4])
sys.path.insert(0, repo)
sys.path.insert(0, os.path.join(repo, "scripts"))
import env
sys.path[:0] = env.LIFTER_PATHS
import insn, lift_fixes, seeds, codegen, addr_hooks, chunks
from tests.test_parallel_emit import _build_synthetic_lifter

insn.install()
lift_fixes.install()
seeds.install()
codegen.install()

L, entries = _build_synthetic_lifter(n_funcs=n_funcs)
codegen.prepare(L)

# Attach both a L.before closure hook and a BEFORE/AFTER wrapper hook to exercise parent-only interleaving
L.before[entries[5]] = addr_hooks.splice("hos_test_at")
L.no_local.add(entries[5])
wrap = {entries[7]: {"BEFORE": "hos_test_before", "AFTER": "hos_test_after"}}
L._ag_wrap = wrap
L.emit_function = addr_hooks.wrap_emit(L, wrap)

tmp = tempfile.mkdtemp(prefix="ag_pemit_")
gen = os.path.join(tmp, "gen")
img = os.path.join(tmp, "img")
os.makedirs(gen); os.makedirs(img)

if use_spawn:
    # Force non-fork path even on Linux/macOS so CI exercises _emit_spawn directly too
    orig_methods = chunks.multiprocessing.get_all_start_methods
    chunks.multiprocessing.get_all_start_methods = lambda: ["spawn"]
    orig_parallel = chunks.parallel_emit
    # Use small run=25 so 120 functions split across multiple batches
    def _small_run(emit, order, texts, counters, j, run=500, on_emit=None):
        return orig_parallel(emit, order, texts, counters, j, run=25, on_emit=on_emit)
    chunks.parallel_emit = _small_run

emitted = []
files = chunks.write(L, gen, img, rechunk=True, counters=[codegen.stats],
                     jobs=jobs, on_emit=lambda d: emitted.append(d))
hashes = {}
for name in sorted(os.listdir(gen)):
    p = os.path.join(gen, name)
    if os.path.isfile(p):
        hashes[name] = hashlib.sha256(open(p, "rb").read()).hexdigest()
out = {
    "hashes": hashes,
    "emitted_total": sum(emitted),
    "stats": dict(L.stats),
    "unhandled": {str(k): v for k, v in L.unhandled.items()},
    "ijump": {str(k): v for k, v in L.ijump.items()},
    "codegen": dict(codegen.stats),
}
import shutil
shutil.rmtree(tmp, ignore_errors=True)
print("RESULT_JSON:" + json.dumps(out, sort_keys=True))
"""
    sub_env = {k: v for k, v in os.environ.items() if not k.startswith("AG_LIFT_")}
    sub_env["PYTHONPATH"] = REPO
    sub_env.update(env_extra)
    p = subprocess.run(
        [sys.executable, "-c", script, REPO, "1" if use_spawn else "0", str(n_funcs), str(jobs)],
        env=sub_env, capture_output=True, text=True, timeout=60,
    )
    if p.returncode != 0:
        raise AssertionError("subprocess failed (rc=%d):\nSTDOUT:\n%s\nSTDERR:\n%s" % (p.returncode, p.stdout, p.stderr))
    if use_spawn and "a worker process stopped" in p.stdout + p.stderr:
        raise AssertionError("spawn workers fell back unexpectedly:\nSTDOUT:\n%s\nSTDERR:\n%s" % (p.stdout, p.stderr))
    for line in reversed(p.stdout.splitlines()):
        if line.startswith("RESULT_JSON:"):
            import json
            return json.loads(line[len("RESULT_JSON:"):])
    raise AssertionError("missing RESULT_JSON in stdout:\n%s\nSTDERR:\n%s" % (p.stdout, p.stderr))


class TestParallelEmit(unittest.TestCase):
    def test_spawn_matches_single_process_plain(self):
        one = _run_knobs_parity_subprocess(False, {}, n_funcs=120, jobs=1)
        par = _run_knobs_parity_subprocess(True, {}, n_funcs=120, jobs=3)
        self.assertEqual(par["hashes"], one["hashes"])
        self.assertEqual(par["emitted_total"], 120)
        self.assertEqual(par["stats"], one["stats"])
        self.assertEqual(par["unhandled"], one["unhandled"])
        self.assertEqual(par["ijump"], one["ijump"])
        self.assertEqual(par["codegen"], one["codegen"])
        # Confirm unhandled & ijump actually exercised non-zero counter merging
        self.assertTrue(one["unhandled"])
        self.assertTrue(one["ijump"])

    def test_spawn_matches_single_process_full_fast_knobs(self):
        knobs = {
            "AG_LIFT_REGLOCALS": "1",
            "AG_LIFT_FLAGLOCALS": "1",
            "AG_LIFT_DEADFLAGS": "1",
            "AG_LIFT_DISPATCH": "hash",
            "AG_LIFT_HLEDIRECT": "1",
            "AG_LIFT_ADDRFOLD": "1",
            "AG_LIFT_BITOPS": "1",
            "AG_LIFT_FPX_SLOW": "1",
            "AG_LIFT_ORDERED_LOADS": "1",
            "AG_LIFT_VINT": "1",
            "AG_LIFT_VFMA": "1",
            "AG_LIFT_VFDIV": "1",
            "AG_LIFT_VMOVE": "1",
            "AG_LIFT_MARKCOALESCE": "1",
            "AG_LIFT_FASTFP": "1",
        }
        one = _run_knobs_parity_subprocess(False, knobs, n_funcs=120, jobs=1)
        par = _run_knobs_parity_subprocess(True, knobs, n_funcs=120, jobs=3)
        self.assertEqual(par["hashes"], one["hashes"])
        self.assertEqual(par["emitted_total"], 120)
        self.assertEqual(par["stats"], one["stats"])
        self.assertEqual(par["unhandled"], one["unhandled"])
        self.assertEqual(par["ijump"], one["ijump"])
        self.assertEqual(par["codegen"], one["codegen"])
        self.assertGreater(one["codegen"].get("reg_locals", 0), 0)
        self.assertGreater(one["codegen"].get("flag_locals", 0), 0)
        self.assertGreater(one["codegen"].get("addr_fold", 0), 0)

    def test_emit_jobs_windows_memory_cap_and_override(self):
        with mock.patch.dict(os.environ, {"AFTERGLOW_LIFT_JOBS": "6"}):
            self.assertEqual(chunks.emit_jobs(), 6)
        env_clean = {k: v for k, v in os.environ.items() if k != "AFTERGLOW_LIFT_JOBS"}
        with mock.patch.dict(os.environ, env_clean, clear=True), \
             mock.patch.object(chunks.multiprocessing, "get_all_start_methods", return_value=["spawn"]), \
             mock.patch.object(chunks.os, "cpu_count", return_value=16), \
             mock.patch.object(chunks.os, "sched_getaffinity", side_effect=AttributeError, create=True):
            with mock.patch.object(chunks, "_available_gb", return_value=24.0):
                self.assertEqual(chunks.emit_jobs(), 12)
            with mock.patch.object(chunks, "_available_gb", return_value=12.0):
                self.assertEqual(chunks.emit_jobs(), 6)
            with mock.patch.object(chunks, "_available_gb", return_value=4.0):
                self.assertEqual(chunks.emit_jobs(), 1)
            with mock.patch.object(chunks, "_available_gb", return_value=1.5):
                self.assertEqual(chunks.emit_jobs(), 1)

    def test_worker_crash_falls_back_cleanly(self):
        L, entries = _build_synthetic_lifter(n_funcs=60)
        import a64emit
        keys = {}
        for body, _ in L.funcs.values():
            for pc, (k, w) in body.items():
                if k[0] == "op":
                    keys.setdefault((w, pc) if a64_lift.pc_relative(w) else w, (pc, w))
        order_k = list(keys)
        tx, fl = a64emit.translate([keys[x] for x in order_k])
        texts = dict(zip(order_k, zip(tx, fl)))
        order = sorted(L.funcs)
        expected = [(e,) + tuple(L.emit_function(e, texts)) for e in order]

        # Fresh Lifter whose worker subprocess immediately fails on read -> must fall back in parent
        L2, _ = _build_synthetic_lifter(n_funcs=60)
        with mock.patch.object(chunks, "_read_frame", return_value=None):
            gen = chunks._emit_spawn(L2, L2.emit_function, order, texts, [L2.stats, L2.unhandled, L2.ijump],
                                     jobs=2, run=15)
            got = list(gen)
        self.assertEqual(got, expected)

    def test_progress_dump_retries_permission_error_on_windows(self):
        import json
        import progress
        real_replace = os.replace
        calls = [0]

        def flaky_replace(src, dst):
            calls[0] += 1
            if calls[0] < 3:
                raise PermissionError(13, "reader holds handle", dst)
            return real_replace(src, dst)

        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "converter_progress.json")
            with mock.patch.object(progress.os, "name", "nt"), \
                 mock.patch.object(progress.os, "replace", side_effect=flaky_replace), \
                 mock.patch.object(progress.time, "sleep"):
                progress.dump(p, {"step": "lift", "done": 42, "total": 100})
            self.assertEqual(calls[0], 3)
            with open(p, encoding="utf-8") as f:
                self.assertEqual(json.load(f), {"step": "lift", "done": 42, "total": 100})


if __name__ == "__main__":
    unittest.main()
