#!/usr/bin/env python3
"""a64-kit's tests/insn_test.py on Afterglow's lift: every instruction form the game's modules use, run in Unicorn and
as the lifter's C, compared (the per-instruction check of ROADMAP stage 4).

  scripts\\win_env.cmd, then: python scripts\\insn_check.py <work>\\sa\\image [--modules main,subsdk0,sdk] [--cpu max]
                                                         [insn_test options: --per 6 --states 12 --seed 1 --fpsr --list]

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
    insn.install()
    global insn_test
    import insn_test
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

    def run(cmd, *a, **kw):   # (the harness compile: build.py's chunk flags in place of insn_test's -O1)
        if isinstance(cmd, list) and "-O1" in cmd:
            i = cmd.index("-O1")
            rt = real_run([cmd[0], "--rtlib=compiler-rt", "-print-libgcc-file-name"], capture_output=True, text=True)
            rt = [rt.stdout.strip()] if rt.returncode == 0 and os.path.exists(rt.stdout.strip()) else []   # (__cpu_model)
            cmd = cmd[:i] + CHUNK_FLAGS + cmd[i + 1:] + rt
            kw["env"] = dict(os.environ, TMP=tmp, TEMP=tmp)   # (clang's objects of the harness: not in %TEMP%)
        return real_run(cmd, *a, **kw)
    insn_test.subprocess = types.SimpleNamespace(run=run)
    sys.argv = [sys.argv[0]] + argv
    print("insn_check: Unicorn CPU %s, modules %s" % (cpu, argv[argv.index("--modules") + 1]), flush=True)
    return insn_test.main()


if __name__ == "__main__":
    sys.exit(main())
