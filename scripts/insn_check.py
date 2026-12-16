#!/usr/bin/env python3
"""a64-kit's tests/insn_test.py on Afterglow's lift: every instruction form the game's modules use, run in Unicorn and
as the lifter's C, compared (the per-instruction check of ROADMAP stage 4).

  scripts\\win_env.cmd, then: python scripts\\insn_check.py <work>\\sa\\image [--modules main,subsdk0,sdk] [--cpu max]
                                                         [insn_test options: --per 6 --states 12 --seed 1 --fpsr --list]
                                                         [--pipe] [--vmove N]
  --pipe: the C goes through the lifter's write pipeline and the AG_LIFT_* knobs set, as in a lift (without it: the
  translation alone). --vmove N (implies AG_LIFT_VMOVE=1 and --pipe): only words whose C that knob changes, and N
  random encodings of each of its instruction families on top of the image's.

What it changes in insn_test, nothing in the vendored kit: the image is lift.py's (image.json + image.bin, not nso.py's
per-module files); lifter/insn.py's Switch 2 forms are installed, as lift.py does; the C gets nx2/rtgen.py's headers (the
64-bit guest window) and build.py's chunk flags (-O2 -march=x86-64-v3 -mfma -ffp-contract=off -mcx16); Unicorn runs the
"max" CPU (LSE, LDAPR, PAuth: the default Cortex-A72 cannot run them and insn_test skipped them as not comparable).
PAC* / AUT* (and RETAA/RETAB) differ by design: the lifter treats pointer authentication as the identity (lifter/insn.py).
The harness and its C go to <WORK_DIR>\\insn_tmp (game-derived: never in git).
"""
import array
import collections
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import types

import env

REPO = str(env.REPO)
sys.path[:0] = env.LIFTER_PATHS + [os.path.join(REPO, "third_party", "a64-kit", "tests")]

import a64_lift  # noqa: E402
import insn  # noqa: E402
import rtgen  # noqa: E402
import vmove  # noqa: E402

CHUNK_FLAGS = ["-O2", "-march=x86-64-v3", "-mfma", "-ffp-contract=off", "-mcx16"]   # (build.py's, without -g0 / -w)
SKIP = ("msr", "mrs", "sys", "dc", "ic", "hint", "yield", "wfe", "wfi", "sev", "sevl", "udf", "brk", "hlt", "prfm",
        "prfum", "clrex", "dmb", "dsb", "isb", "nop")   # (insn_test's)


def sample_image(image_dir, modules, per, rng):
    """insn_test.sample over lift.py's image: up to `per` encodings per mnemonic form (NEON keyed by arrangement)"""
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    md.detail = True
    with open(os.path.join(image_dir, "image.json")) as f:
        meta = json.load(f)
    groups = collections.defaultdict(list)
    with open(os.path.join(image_dir, "image.bin"), "rb") as f:
        for mod in meta["modules"]:
            if mod["name"] not in modules:
                continue
            t = next(s for s in mod["segments"] if s["name"] == ".text")
            f.seek(t["addr"] - meta["base"])
            words = array.array("I", f.read(t["size"] // 4 * 4))
            for w in sorted(set(words)):
                if a64_lift.classify(w, insn_test.CODE)[0] != "op":
                    continue
                ins = next(md.disasm(struct.pack("<I", w), insn_test.CODE), None)
                if ins is None or ins.mnemonic in SKIP:
                    continue
                arr = sorted(set(op.vas for op in ins.operands if getattr(op, "vas", 0)))
                groups[(ins.mnemonic, tuple(arr))].append(w)
    picked = []
    for key in sorted(groups):
        ws = groups[key]
        rng.shuffle(ws)
        picked += [(key, w) for w in ws[:per]]
    return picked


# lifter/vmove.py's instruction families: (name, fixed bits' mask, value)
VMOVE_FORMS = (
    ("ext", 0xBFE08400, 0x2E000000), ("dup elem", 0xBFE0FC00, 0x0E000400), ("dup gpr", 0xBFE0FC00, 0x0E000C00),
    ("dup scalar", 0xFFE0FC00, 0x5E000400), ("ins gpr", 0xFFE0FC00, 0x4E001C00), ("ins elem", 0xFFE08400, 0x6E000400),
    ("permute", 0xBF208C00, 0x0E000800), ("logic", 0x9F20FC00, 0x0E201C00), ("not", 0xBFFFFC00, 0x2E205800),
    ("xtn", 0xBF3FFC00, 0x0E212800), ("shift imm", 0x9F800400, 0x0F000400), ("frecps frsqrts", 0xBF20FC00, 0x0E20FC00),
    ("estimates", 0x9FBFFC00, 0x0EA1D800), ("orr bic imm", 0x9FF81C00, 0x0F001400), ("fmla elem", 0xBFC0B400, 0x0F801000),
    ("rev", 0x9F3FEC00, 0x0E200800), ("tbl", 0xBFE08C00, 0x0E000000), ("fabs fneg", 0x9FBFFC00, 0x0EA0F800),
    ("fmov s/d", 0xFFBE7C00, 0x1E204000), ("fmov s,w", 0xFFFFFC00, 0x1E270000), ("fmov d,x", 0xFFFFFC00, 0x9E670000),
    ("ld/st n", 0xBFBF0000, 0x0C000000), ("ld/st n post", 0xBFA00000, 0x0C800000), ("ld1r", 0xBFFFF000, 0x0D40C000),
    ("ld1r post", 0xBFE0F000, 0x0DC0C000), ("ld1 lane", 0xBFFF2000, 0x0D400000), ("fmul .2s", 0xFFE0FC00, 0x2E20DC00),
    ("ldr q", 0xFFC00000, 0x3DC00000), ("str q", 0xFFC00000, 0x3D800000), ("ldr q reg", 0xFFE00C00, 0x3CE00800),
    ("str q reg", 0xFFE00C00, 0x3CA00800), ("ldp q", 0xFE400000, 0xAC400000), ("stp q", 0xFE400000, 0xAC000000))


def vmove_words(n, rng):
    """n random encodings of each family; a pair or post-indexed load's base is never one the instruction also writes"""
    out = []
    for name, mask, value in VMOVE_FORMS:
        for _ in range(n):
            w = value | rng.getrandbits(32) & ~mask & 0xFFFFFFFF
            if a64_lift.classify(w, insn_test.CODE)[0] == "op":
                out.append((("vmove " + name, ()), w))
    return out


def pipeline():
    """insn_test's outline_fpx and fpx_header replaced by a64_lift.Lifter.write's whole pipeline (plus what codegen.py's
    localize_regs does to the text that needs no function around it: address fold, Q moves)"""
    import codegen
    codegen.install()
    L = a64_lift
    vfpx, slow, vint, vs2, vs3 = set(), {}, set(), set(), set()
    outline, header = L.outline_fpx, L.fpx_header

    def pipe(t, used):
        t = outline(L.bitops(t) if L.bitops_on() else t, used)
        t = L.vectorize_vdiv(L.vectorize_vfma_reg(L.vectorize_vint(L.vectorize_fpx(t, vfpx, slow), vint), vfpx), vfpx)
        t = L.stack_stores(L.pack_flags(L.widen_vstores(L.vectorize_vsimd3(L.vectorize_vsimd2(t, vs2), vs3))))
        t = codegen.addr_fold(t) if codegen.addrfold() else t
        return vmove.q_moves(t) if vmove.on() else t
    L.outline_fpx = pipe
    L.fpx_header = lambda used: header(used, vfpx, slow, vint, vs2, vs3) + L.FCMPK_HEADER
    return pipe


def main():
    argv = sys.argv[1:]
    cpu = "max"
    if "--cpu" in argv:
        i = argv.index("--cpu")
        cpu = argv[i + 1]
        del argv[i:i + 2]
    modules = "main,subsdk0,sdk"
    if "--modules" not in argv:
        argv += ["--modules", modules]
    extra = 0
    if "--vmove" in argv:
        i = argv.index("--vmove")
        extra = int(argv[i + 1])
        del argv[i:i + 2]
        os.environ["AG_LIFT_VMOVE"] = "1"
    pipe = "--pipe" in argv or extra
    if "--pipe" in argv:
        argv.remove("--pipe")
    insn.install()
    global insn_test
    import insn_test
    if pipe:
        pipe = pipeline()
    import unicorn
    from unicorn import arm64_const as A

    def Uc(arch, mode):   # (unicorn.Uc's __new__ hands out the architecture's class: no subclass)
        uc = unicorn.Uc(arch, mode)
        if cpu != "a72":
            uc.ctl_set_cpu_model({"max": A.UC_CPU_ARM64_MAX, "a57": A.UC_CPU_ARM64_A57}[cpu])
        return uc
    insn_test.unicorn = types.SimpleNamespace(Uc=Uc, UcError=unicorn.UcError, UC_ARCH_ARM64=unicorn.UC_ARCH_ARM64,
                                              UC_MODE_ARM=unicorn.UC_MODE_ARM)
    insn_test.sample = sample_image
    if extra:
        def sample(image_dir, modules, per, rng):
            import a64emit
            picked = sample_image(image_dir, modules, per, rng) + vmove_words(extra, rng)
            texts, flags = a64emit.translate([(insn_test.CODE, w) for _, w in picked])
            texts = [pipe(t, set()) for t in texts]
            # (insn_test gives x29 / x30 no valid address as a base: the address fold may not wrap a wild one)
            return [p for p, t, f in zip(picked, texts, flags)
                    if not f and re.search(r"a64_vm_|recomp_[ls][dt]q|a64_vset|_Pragma", t)
                    and not re.search(r"_o\(c,c->x\[(29|30)\]|_b=c->x\[(29|30)\].*_o\(c,_b", t)]
        insn_test.sample = sample
    kit_rt = insn_test.a64_rtgen.write

    def headers(tmp):   # (a64-kit's runtime C, then nx2/rtgen.py's a64.h with the 64-bit window over it)
        kit_rt(tmp)
        rtgen.write(tmp)
    insn_test.a64_rtgen = types.SimpleNamespace(write=headers)
    insn_test.toolchain.native_link = lambda host=False: ["-fuse-ld=lld"]
    real_run = subprocess.run
    tmp = os.path.join(env.WORK_DIR, "insn_tmp")
    os.makedirs(tmp, exist_ok=True)
    tempfile.tempdir = tmp

    outs = []

    def run(cmd, *a, **kw):   # (the harness compile: build.py's chunk flags in place of insn_test's -O1)
        if isinstance(cmd, list) and "-O1" in cmd:
            i = cmd.index("-O1")
            rt = real_run([cmd[0], "--rtlib=compiler-rt", "-print-libgcc-file-name"], capture_output=True, text=True)
            rt = [rt.stdout.strip()] if rt.returncode == 0 and os.path.exists(rt.stdout.strip()) else []   # (__cpu_model)
            cmd = cmd[:i] + CHUNK_FLAGS + cmd[i + 1:] + rt
            kw["env"] = dict(os.environ, TMP=tmp, TEMP=tmp)   # (clang's objects of the harness: not in %TEMP%)
        r = real_run(cmd, *a, **kw)
        if isinstance(cmd, list) and cmd[0].endswith("harness.exe"):
            os.remove(cmd[1])   # (the states and the scratch memory of every case: up to 2 GB; the output below)
            outs.append(cmd[2])
        return r
    insn_test.subprocess = types.SimpleNamespace(run=run)
    sys.argv = [sys.argv[0]] + argv
    print("insn_check: Unicorn CPU %s, modules %s" % (cpu, argv[argv.index("--modules") + 1]), flush=True)
    try:
        return insn_test.main()
    finally:
        for p in outs:
            os.remove(p)


if __name__ == "__main__":
    sys.exit(main())
