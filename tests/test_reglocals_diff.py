"""lifter/codegen.py AG_LIFT_REGLOCALS (registers in C locals) on whole functions, synthetic code, no game data.

The same small AArch64 program (PROGRAM below, assembled here) is lifted without the knob and with it (2, 6 and all
registers; 6 and all also with AG_LIFT_CALLABI=sum), by the steps lift.py takes: discover(), codegen.prepare(), write().
Each lift is linked with its own runtime, host/hos_setjmp.c and tests/reglocals_diff_rt.c, and every function is run on the
same seeded states. The programs print the guest state (x0-x30, SP, NZCV, FPSR, V0-V31, memory) at every boundary, and
the test wants the same lines from the lift without the knob and each lift with it. Two builds of each lift:

  wrap    every lifted function behind a wrapper that prints the context when it is entered and when it returns: what a
          caller wrote back before each call, tail call and return, and what a callee left
  plain   the lifted C as the game build compiles it (callees inline into callers): the HLE calls, SVCs, traps and the end

The program has: leaves, loops, BL calls (direct, through a PLT stub, through a main PLT stub to an HLE), recursion,
early exits, a switch table with a tail call in a case, tail calls (B, B.cond, BR), an indirect call, a setjmp owner with a
longjmp from two calls below, a function with a second entry (fallen into, called and jumped to), hand-written functions
(not in .eh_frame: the knob must leave them in the context), an SVC, a trap, call-summary chains, and a function with
build.py's ENTRY_HOOK splice.

    python -m unittest tests.test_reglocals_diff      (clang on PATH or in CC; on Windows inside scripts\\win_env.cmd)
    python tests/test_reglocals_diff.py report [--states 20] [--keep <folder>]   (the table per lift and build)
    python tests/test_reglocals_diff.py lift <folder>   (one lift under the AG_LIFT_* knobs now set)
    python tests/test_reglocals_diff.py dis             (the program, disassembled: needs capstone)
"""
import collections
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

DATA, TABLE, GOT = 0x80100000, 0x80100100, 0x80100800
PROBE = 0x80009000            # (the HLE: a hooked address)
MAIN_STUB = 0x849276a0        # (in main's PLT stub range: a64_lift.py callee() keeps it)
SP, LR, XZR = 31, 30, 31
EQ, NE, HS, LO, HI, LS = 0, 1, 2, 3, 8, 9
FLAGS = ["-O2", "-march=x86-64-v3", "-g0", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops",
         "-DA64_WRITE_TRACK", "-mfma", "-ffp-contract=off", "-mcx16", "-w"]   # (build.py's chunk flags)
VARIANTS = [("off", {}),
            ("loc2", {"AG_LIFT_REGLOCALS": "2"}),
            ("loc6", {"AG_LIFT_REGLOCALS": "1"}),
            ("locall", {"AG_LIFT_REGLOCALS": "all"}),
            ("loc6blr", {"AG_LIFT_REGLOCALS": "1", "AG_LIFT_REGLOCALS_BLR": "all"}),
            ("locallblr", {"AG_LIFT_REGLOCALS": "all", "AG_LIFT_REGLOCALS_BLR": "all"}),
            ("loc6sum", {"AG_LIFT_REGLOCALS": "1", "AG_LIFT_CALLABI": "sum", "AG_LIFT_CALLABI_UNSAFE": "1"}),
            ("locallsum", {"AG_LIFT_REGLOCALS": "all", "AG_LIFT_CALLABI": "sum", "AG_LIFT_CALLABI_UNSAFE": "1"})]
BUILDS = ("wrap", "plain")
# Functions the knob is known to change, with the reason. The test wants every other function the same.
# (function: (the lifts it differs in, None = every lift with the knob; why))
KNOWN = {"icalls_asm_x19": (("loc2", "loc6", "locall", "loc6sum", "locallsum"),
                            "after a BLR only x0-x18 and x30 are read again: a hand-written callee that changes x19 is "
                            "seen through a BL (all registers read again) but not through a BLR. "
                            "AG_LIFT_REGLOCALS_BLR=all reads all again, and the function is then the same"),
         "calls_hooked": (("loc6sum", "locallsum"),
                          "AG_LIFT_CALLABI=sum does not know build.py's ENTRY_HOOKs: the hook spliced into the callee "
                          "reads x5, which the callee's own code never touches, so the caller did not write it back")}


def known(fn, variant):
    return fn in KNOWN and (KNOWN[fn][0] is None or variant in KNOWN[fn][0])


# ---- a small assembler: each helper is one instruction word, or a function of (pc, labels) for a label operand --------
def _rel(pc, to, bits):
    d = (to - pc) >> 2
    assert (to - pc) & 3 == 0 and -(1 << (bits - 1)) <= d < (1 << (bits - 1)), (hex(pc), hex(to))
    return d & ((1 << bits) - 1)


def _at(labels, l):
    return l if isinstance(l, int) else labels[l]


def B(l): return lambda pc, L: 0x14000000 | _rel(pc, _at(L, l), 26)
def BL(l): return lambda pc, L: 0x94000000 | _rel(pc, _at(L, l), 26)
def BCOND(cond, l): return lambda pc, L: 0x54000000 | _rel(pc, _at(L, l), 19) << 5 | cond
def CBZ(t, l): return lambda pc, L: 0xB4000000 | _rel(pc, _at(L, l), 19) << 5 | t
def CBNZ(t, l): return lambda pc, L: 0xB5000000 | _rel(pc, _at(L, l), 19) << 5 | t
def TBZ(t, bit, l): return lambda pc, L: 0x36000000 | bit << 19 | _rel(pc, _at(L, l), 14) << 5 | t
def TBNZ(t, bit, l): return lambda pc, L: 0x37000000 | bit << 19 | _rel(pc, _at(L, l), 14) << 5 | t


def ADR(d, l):
    def w(pc, L):
        imm = _at(L, l) - pc
        assert -(1 << 20) <= imm < (1 << 20)
        return 0x10000000 | (imm & 3) << 29 | ((imm >> 2) & 0x7FFFF) << 5 | d
    return w


def ADRP(d, addr):
    def w(pc, L):
        imm = (addr >> 12) - (pc >> 12)
        return 0x90000000 | (imm & 3) << 29 | ((imm >> 2) & 0x7FFFF) << 5 | d
    return w


def MOVZ(d, imm): return 0xD2800000 | imm << 5 | d
def MOV(d, m): return 0xAA0003E0 | m << 16 | d
def ADDI(d, n, imm): return 0x91000000 | imm << 10 | n << 5 | d
def SUBI(d, n, imm): return 0xD1000000 | imm << 10 | n << 5 | d
def SUBSI(d, n, imm): return 0xF1000000 | imm << 10 | n << 5 | d
def CMPI(n, imm): return SUBSI(XZR, n, imm)
def ADD(d, n, m, lsl=0): return 0x8B000000 | m << 16 | lsl << 10 | n << 5 | d
def SUB(d, n, m): return 0xCB000000 | m << 16 | n << 5 | d
def EOR(d, n, m): return 0xCA000000 | m << 16 | n << 5 | d
def MUL(d, n, m): return 0x9B007C00 | m << 16 | n << 5 | d
def SUBS(d, n, m): return 0xEB000000 | m << 16 | n << 5 | d
def CMP(n, m): return SUBS(XZR, n, m)
def CSEL(d, n, m, cond): return 0x9A800000 | m << 16 | cond << 12 | n << 5 | d
def CSINC(d, n, m, cond): return 0x9A800400 | m << 16 | cond << 12 | n << 5 | d
def LDR(t, n, off=0): return 0xF9400000 | (off // 8) << 10 | n << 5 | t
def STR(t, n, off=0): return 0xF9000000 | (off // 8) << 10 | n << 5 | t
def LDR_POST(t, n, off): return 0xF8400400 | (off & 0x1FF) << 12 | n << 5 | t
def STR_POST(t, n, off): return 0xF8000400 | (off & 0x1FF) << 12 | n << 5 | t
def STP(t, t2, n, off=0): return 0xA9000000 | (off // 8 & 0x7F) << 15 | t2 << 10 | n << 5 | t
def LDP(t, t2, n, off=0): return 0xA9400000 | (off // 8 & 0x7F) << 15 | t2 << 10 | n << 5 | t
def STP_PRE(t, t2, n, off): return 0xA9800000 | (off // 8 & 0x7F) << 15 | t2 << 10 | n << 5 | t
def LDP_POST(t, t2, n, off): return 0xA8C00000 | (off // 8 & 0x7F) << 15 | t2 << 10 | n << 5 | t
def LDRSW_IDX(t, n, m): return 0xB8A07800 | m << 16 | n << 5 | t          # ldrsw xt, [xn, xm, lsl #2]
def BR(n): return 0xD61F0000 | n << 5
def BLR(n): return 0xD63F0000 | n << 5
def SVC(imm): return 0xD4000001 | imm << 5
def BRK(imm): return 0xD4200000 | imm << 5
def FMOV_D_X(d, n): return 0x9E670000 | n << 5 | d
def FADD_D(d, n, m): return 0x1E602800 | m << 16 | n << 5 | d


RET = 0xD65F03C0


def frame(size, *saved):
    """a compiler's prologue and epilogue: x29 / x30 and the callee-saved registers given, in a frame of `size` bytes"""
    pro = [STP_PRE(29, LR, SP, -size)]
    epi = []
    off = 16
    regs = list(saved)
    while regs:
        if len(regs) >= 2:
            a, b = regs[0], regs[1]
            regs = regs[2:]
            pro.append(STP(a, b, SP, off))
            epi.insert(0, LDP(a, b, SP, off))
            off += 16
        else:
            pro.append(STR(regs[0], SP, off))
            epi.insert(0, LDR(regs[0], SP, off))
            regs, off = [], off + 8
    assert off <= size
    pro.append(ADDI(29, SP, 0))
    return pro, epi + [LDP_POST(29, LR, SP, size)]


def program():
    """(code {address: word}, data segment bytes at DATA, compiler-made starts, entries, hooks, names, labels, the
    functions the test runs [(name, address)])"""
    fns = []      # (name, address, compiler-made, items)

    def fn(name, addr, items, eh=True):
        fns.append((name, addr, eh, items))

    pro1, epi1 = frame(32, 19)
    pro2, epi2 = frame(32, 19, 20)
    pro4, epi4 = frame(48, 19, 20, 21, 22)
    pro5, epi5 = frame(64, 19, 20, 21, 22, 23)
    pro9, epi9 = frame(96, 19, 20, 21, 22, 23, 24, 25, 26, 27)

    # leaves
    fn("leaf_arith", 0x80001000, [
        MUL(9, 0, 1), ADD(10, 9, 2), EOR(11, 10, 3), SUBS(12, 11, 1), CSEL(0, 11, 12, HI), ADD(0, 0, 9),
        FMOV_D_X(0, 0), FMOV_D_X(1, 9), FADD_D(2, 0, 1), RET])
    fn("leaf_mem", 0x80001100, [                     # x0 = buffer, x2 = count - 1: running sums 0x100 further on
        ADDI(9, 2, 1), MOV(10, 0), ADDI(11, 0, 0x100), MOVZ(12, 0),
        "loop", LDR_POST(13, 10, 8), ADD(12, 12, 13), STR_POST(12, 11, 8), SUBSI(9, 9, 1), BCOND(NE, "loop"),
        MOV(0, 12), RET])
    # early exits: one before the frame is made (x9 changed), one after it (x19, x20 changed)
    fn("early_exit", 0x80001200, [
        ADDI(9, 3, 1), CBZ(2, "out1")] + pro2 + [
        MOV(19, 0), ADD(20, 1, 2), TBNZ(3, 0, "out2"),
        MOV(0, 19), BL(PROBE), ADD(0, 0, 20), STR(0, 19, 8),
        "out2", ADD(0, 0, 20)] + epi2 + [RET,
        "out1", MOV(0, 9), RET])
    # BL calls: a leaf, a leaf with memory, the HLE, a leaf through a PLT stub, the HLE through a main PLT stub
    fn("calls_bl", 0x80001300, pro5 + [
        MOV(19, 0), MOV(20, 1), ADDI(21, 2, 3), EOR(22, 3, 4), ADD(23, 5, 6),
        MOV(0, 21), MOV(1, 22), MOV(2, 23), MOV(3, 20), BL("leaf_arith"), ADD(21, 21, 0),
        MOV(0, 19), MOVZ(2, 3), BL("leaf_mem"), EOR(22, 22, 0),
        MOV(0, 22), MOV(1, 21), BL(PROBE), ADD(23, 23, 0),
        BL("plt_leaf"), ADD(23, 23, 0),
        MOV(0, 23), BL(MAIN_STUB),
        ADD(0, 0, 21), ADD(0, 0, 22), ADD(0, 0, 23), STR(0, 19, 16), STR(21, 20, 24)] + epi5 + [RET])
    fn("recursive", 0x80001400, pro1 + [
        MOV(19, 2), CBZ(2, "base"), SUBI(2, 2, 1), ADD(0, 0, 19), BL("recursive"), MUL(0, 0, 19), ADDI(0, 0, 1), B("done"),
        "base", ADDI(0, 0, 7),
        "done"] + epi1 + [RET])
    # a switch table (LLVM's: adr, ldrsw, add, br): cases that join, one that tail-calls, one that calls the HLE
    fn("switch_fn", 0x80001500, pro2 + [
        MOV(19, 0), ADD(20, 1, 3), CMPI(2, 4), BCOND(HI, "dflt"),
        ADR(9, TABLE), LDRSW_IDX(10, 9, 2), ADD(9, 9, 10), BR(9),
        "case0", ADDI(20, 20, 1), B("join"),
        "case1", EOR(20, 20, 19), STR(20, 19, 32), B("join"),
        "case2", ADD(20, 20, 20),
        "join", MOV(0, 20)] + epi2 + [RET,
        "case3", MOV(0, 20), MOV(1, 19)] + epi2 + [B("leaf_arith"),
        "case4", MOV(0, 19), BL(PROBE), ADD(20, 20, 0), B("join"),
        "dflt", MOVZ(20, 99), B("join")])
    # tail calls: B, B.cond, BR (an indirect jump)
    fn("tail_b", 0x80001600, [ADD(0, 0, 2), EOR(1, 1, 3), ADDI(9, 4, 5), MOV(2, 9), B("leaf_arith")])
    fn("tail_cond", 0x80001680, [CMPI(2, 5), ADDI(3, 3, 1), BCOND(LO, "leaf_mem"), MOVZ(2, 2), B("leaf_arith")])
    fn("tail_br", 0x80001700, [ADDI(1, 1, 9), ADR(16, "leaf_arith"), MUL(2, 2, 3), BR(16)])
    fn("icall_fn", 0x80001780, pro1 + [
        MOV(19, 3), ADDI(9, 2, 1), ADR(8, "leaf_arith"), MOV(2, 9), BLR(8), ADD(0, 0, 19)] + epi1 + [RET])
    # a second entry in the middle (mid_entry): fallen into, branched to from the function's own code, called (BL)
    # and jumped to (B) from other functions with their values in x9 / x10
    fn("two_entry", 0x80001800, [
        ADD(9, 0, 1), ADDI(10, 9, 3), CMPI(2, 4), BCOND(HI, "skip"), ADD(10, 10, 2),
        "mid_entry", ADD(0, 10, 9), EOR(0, 0, 3), RET,
        "skip", MOVZ(10, 7), B("mid_entry")])
    fn("calls_mid", 0x80001880, pro1 + [
        MOV(19, 0), ADDI(9, 1, 2), ADDI(10, 2, 4), BL("mid_entry"), ADD(0, 0, 19)] + epi1 + [RET])
    fn("jumps_mid", 0x80001900, [ADDI(9, 1, 11), EOR(10, 2, 0), B("mid_entry")])
    # setjmp: the owner, a longjmp from two calls below it, and a caller of the owner
    fn("sj_user", 0x80001a00, pro4 + [
        MOV(19, 0), ADDI(20, 1, 5), MOV(21, 2), ADDI(0, 19, 0x200), BL("setjmp"),
        CBNZ(0, "second"),
        ADDI(20, 20, 7), STR(20, 19, 0x300), ADDI(0, 19, 0x200), MOV(1, 21), BL("sj_mid"), BRK(2),
        "second", LDR(1, 19, 0x300), ADD(0, 0, 20), ADD(0, 0, 1)] + epi4 + [RET])
    fn("sj_mid", 0x80001a80, pro2 + [
        MOV(19, 0), ADDI(20, 1, 1), MOV(0, 20), BL(PROBE), MOV(0, 19), MOV(1, 20), BL("sj_thrower"), BRK(3)])
    fn("sj_thrower", 0x80001b00, [SUBI(SP, SP, 16), ADDI(9, 1, 2), MOV(1, 9), BL("longjmp"), BRK(4)])
    fn("sj_caller", 0x80001b80, pro4 + [
        MOV(19, 0), ADD(20, 1, 2), EOR(21, 3, 4), ADDI(22, 5, 1), BL("sj_user"),
        ADD(0, 0, 19), ADD(0, 0, 20), ADD(0, 0, 21), ADD(0, 0, 22), STR(0, 19, 0x400)] + epi4 + [RET])
    # calls of a hand-written function: arguments in x9, x14, x15, results in x16, x17, and it changes x19
    fn("calls_asm", 0x80001c00, pro2 + [
        MOV(19, 0), ADDI(20, 1, 1), ADDI(14, 2, 3), ADDI(15, 3, 4), ADDI(9, 4, 5), BL("asm_helper"),
        ADD(0, 16, 17), ADD(0, 0, 19), ADD(0, 0, 20), ADD(0, 0, 9)] + epi2 + [RET])
    fn("icalls_asm", 0x80001c80, pro1 + [
        MOV(19, 0), ADDI(14, 2, 3), ADDI(15, 3, 4), ADDI(9, 4, 5), ADR(8, "asm_helper"), BLR(8),
        ADD(0, 16, 17)] + epi1 + [RET])
    fn("icalls_asm_x19", 0x80001d00, pro1 + [
        MOV(19, 0), ADDI(14, 2, 3), ADDI(15, 3, 4), ADDI(9, 4, 5), ADR(8, "asm_helper"), BLR(8),
        ADD(0, 16, 17), ADD(0, 0, 19)] + epi1 + [RET])
    fn("svc_fn", 0x80001d80, pro1 + [
        MOV(19, 3), ADDI(9, 1, 1), ADD(0, 0, 2), SVC(0x21), ADD(0, 0, 19), ADD(0, 0, 1), ADD(0, 0, 9)] + epi1 + [RET])
    fn("trap_fn", 0x80001e00, [ADDI(9, 0, 1), ADDI(19, 19, 5), TBZ(2, 0, "ok"), BRK(1), "ok", ADD(0, 9, 19), RET])
    # call summaries (AG_LIFT_CALLABI=sum): a leaf that touches x0 / x1, a function that calls it, and their caller
    # with changed registers the callees do not touch (x2, x3, x9-x11) kept over both calls, then seen by the HLE
    fn("abi_leaf", 0x80001e80, [ADD(0, 0, 1), EOR(0, 0, 1), ADD(0, 0, 0), RET])
    fn("abi_mid", 0x80001f00, pro1 + [
        MOV(19, 0), BL("abi_leaf"), ADDI(1, 19, 3), BL("abi_leaf"), ADD(0, 0, 19)] + epi1 + [RET])
    fn("abi_caller", 0x80001f80, pro4 + [
        MOV(19, 0), ADD(20, 1, 2), ADDI(21, 3, 9), EOR(22, 4, 5),
        ADDI(9, 6, 1), ADDI(10, 7, 2), ADD(11, 9, 10), ADDI(2, 2, 100), ADD(3, 3, 3),
        MOV(0, 20), MOV(1, 21), BL("abi_leaf"),
        ADD(22, 22, 0), ADD(22, 22, 9), ADD(22, 22, 10), ADD(22, 22, 11), ADD(22, 22, 2), ADD(22, 22, 3),
        MOV(0, 22), BL("abi_mid"), ADD(21, 21, 0), ADD(21, 21, 9),
        MOV(0, 21), BL(PROBE), ADD(0, 0, 21), ADD(0, 0, 22), STR(0, 19, 0x88)] + epi4 + [RET])
    # a block before the entry (the lifted C starts with a goto)
    fn("cold_before", 0x80002040, ["entry", ADDI(9, 1, 4), CBZ(2, "cold"), ADD(0, 0, 9), RET],)
    # many registers, a loop around a call with a summary and a conditional HLE call
    fn("big_mix", 0x80002100, pro9 + [
        MOV(19, 0), MOV(20, 1), MOV(21, 2), ADD(22, 3, 4), EOR(23, 5, 6), ADDI(24, 7, 1), MOVZ(25, 0), ADDI(26, 21, 2),
        MOV(27, 3),
        "loop", ADD(10, 19, 25, lsl=3), LDR(9, 10), ADD(11, 9, 22), EOR(12, 11, 23), MUL(13, 12, 24), ADD(14, 13, 25),
        ADD(15, 14, 27), ADD(16, 20, 25, lsl=3), STR(15, 16),
        MOV(0, 15), MOV(1, 12), MOV(2, 25), MOV(3, 9), BL("leaf_arith"), ADD(22, 22, 0),
        TBZ(22, 3, "noprobe"), MOV(0, 22), BL(PROBE), EOR(23, 23, 0),
        "noprobe", ADDI(25, 25, 1), CMP(25, 26), BCOND(LO, "loop"),
        ADD(0, 22, 23), ADD(0, 0, 24), ADD(0, 0, 27), STR(0, 19, 0x80)] + epi9 + [RET])
    # arguments on the stack: SP changed at the call
    fn("sp_args", 0x80002200, [
        SUBI(SP, SP, 32), STR(3, SP, 0), STR(4, SP, 8), STR(LR, SP, 16), BL("sp_callee"), LDR(LR, SP, 16),
        ADDI(SP, SP, 32), RET])
    fn("sp_callee", 0x80002280, [LDR(9, SP, 0), LDR(10, SP, 8), ADD(0, 9, 10), RET])
    # a tail call whose target reads the flags
    fn("flag_tail", 0x80002300, [CMP(0, 1), ADDI(2, 2, 1), B("flag_reader")])
    fn("flag_reader", 0x80002380, [BCOND(HI, "above"), ADDI(0, 2, 1), RET, "above", ADDI(0, 2, 2), RET])
    # build.py's ENTRY_HOOK splice goes into this one (tests/reglocals_diff_rt.c entry_0x80002400)
    fn("hooked_fn", 0x80002400, pro1 + [MOV(19, 3), ADD(0, 0, 19), BL("leaf_arith"), ADD(0, 0, 19)] + epi1 + [RET])
    fn("calls_hooked", 0x80002480, pro1 + [
        MOV(19, 0), ADDI(5, 5, 1), ADDI(1, 1, 2), BL("hooked_fn"), ADD(0, 0, 19)] + epi1 + [RET])
    # hand-written (no .eh_frame entry): setjmp and longjmp as a C library has them, and a helper with its own convention
    fn("setjmp", 0x80003000, [
        STP(19, 20, 0, 0), STP(21, 22, 0, 16), STP(23, 24, 0, 32), STP(25, 26, 0, 48), STP(27, 28, 0, 64),
        STP(29, LR, 0, 80), ADDI(2, SP, 0), STR(2, 0, 96), MOVZ(0, 0), RET], eh=False)
    fn("longjmp", 0x80003080, [
        LDP(19, 20, 0, 0), LDP(21, 22, 0, 16), LDP(23, 24, 0, 32), LDP(25, 26, 0, 48), LDP(27, 28, 0, 64),
        LDP(29, LR, 0, 80), LDR(2, 0, 96), ADDI(SP, 2, 0), CMPI(1, 0), CSINC(0, 1, XZR, NE), BR(LR)], eh=False)
    fn("asm_helper", 0x80003100, [ADD(16, 14, 15), EOR(17, 14, 9), ADDI(19, 19, 1), SUBS(10, 14, 15), RET], eh=False)
    # PLT stubs: adrp x16; ldr x17, [x16, #slot]; add x16, x16, #slot; br x17
    for name, addr, slot in (("plt_leaf", 0x80004000, GOT), ("main_stub", MAIN_STUB, GOT + 8)):
        fn(name, addr, [ADRP(16, slot), LDR(17, 16, slot & 0xFFF), ADDI(16, 16, slot & 0xFFF), BR(17)], eh=False)

    labels, code = {"cold": 0x80002030}, {}
    for name, addr, _, items in fns:
        labels[name] = addr
        pc = addr
        for it in items:
            if isinstance(it, str):
                labels[name + "." + it] = pc
                if it == "mid_entry":   # (the one label other functions use)
                    labels[it] = pc
            else:
                pc += 4
    for name, addr, _, items in fns:
        local = {k[len(name) + 1:]: v for k, v in labels.items() if k.startswith(name + ".")}
        scope = dict(labels, **local)
        pc = addr
        for it in items:
            if isinstance(it, str):
                continue
            code[pc] = it(pc, scope) if callable(it) else it
            pc += 4
    for k, w in enumerate([ADDI(0, 0, 9), ADDI(9, 9, 1), RET]):   # (cold_before's block before its entry)
        code[labels["cold"] + 4 * k] = w
    data = bytearray(0x1000)
    sw = {k[len("switch_fn."):]: v for k, v in labels.items() if k.startswith("switch_fn.")}
    for i in range(5):
        struct.pack_into("<i", data, TABLE - DATA + 4 * i, sw["case%d" % i] - TABLE)
    struct.pack_into("<QQ", data, GOT - DATA, labels["leaf_arith"], PROBE)
    eh = sorted(a for _, a, e, _ in fns if e)
    entries = {a for _, a, _, _ in fns} | {labels["mid_entry"]}
    run = [(n, a) for n, a, e, _ in fns if n not in ("sj_mid", "sj_thrower", "setjmp", "longjmp", "plt_leaf", "main_stub")]
    run.append(("mid_entry", labels["mid_entry"]))
    return code, bytes(data), eh, entries, {PROBE: "imp_rd_probe"}, {labels["setjmp"]: "setjmp"}, labels, run


class Img:
    def __init__(self):
        self.code, self.data, self.eh_starts, self.entries, self.hooks, self.names, self.labels, self.run = program()

    def in_code(self, a):
        return a in self.code

    def word(self, a):
        return self.code.get(a, 0)

    def read(self, a, n):
        if not DATA <= a <= DATA + len(self.data) - n:
            raise ValueError("not data: %#x" % a)
        return self.data[a - DATA:a - DATA + n]


# ---- one lift (a process of its own: codegen.install() patches the lifter once, from the environment) ------------------
def lift(out):
    """lift.py's steps on the program, under the AG_LIFT_* knobs now set; RD_TEST_BREAK=1 drops one write-back"""
    import a64_lift
    import a64_rtgen
    import codegen
    import insn
    import lift_fixes
    import rtgen
    insn.install()
    lift_fixes.install()
    codegen.install()
    img = Img()
    if os.environ.get("RD_TEST_SPLICED"):   # (as if build.py spliced a host call into big_mix)
        codegen.SPLICED += (img.labels["big_mix"],)
    L = a64_lift.Lifter(img)
    L.discover()
    codegen.prepare(L)
    L._ag_wrap = {}
    gen = os.path.join(out, "gen")
    os.makedirs(gen, exist_ok=True)
    a64_rtgen.write(gen)
    rtgen.write(gen)
    L.write(gen)
    if os.environ.get("RD_TEST_BREAK"):
        p = os.path.join(gen, "code_000.c")
        with open(p) as f:
            text = f.read()
        at = text.index("void f_%08x(" % img.labels["calls_bl"])
        # (x22's store before the HLE call: the callee's event shows it in both builds)
        new, n = re.subn(r"c->x\[22\] = x22_; (?=c->x\[30\] = x30_; f_)", "", text[at:], count=1)
        assert n == 1, "RD_TEST_BREAK: no write-back of x22 in calls_bl"
        with open(p, "w", newline="\n") as f:
            f.write(text[:at] + new)
    with open(os.path.join(gen, "lift_knobs.txt"), "w", newline="\n") as f:
        f.write(codegen.summary() + "\n")
    with open(os.path.join(out, "info.json"), "w", newline="\n") as f:
        json.dump({"stats": dict(codegen.stats), "no_local": sorted(L.no_local), "funcs": sorted(L.funcs),
                   "setjmp_owner": {str(k): v for k, v in L.setjmp_owner.items()},
                   "jt": {str(k): sorted(set(v)) for k, v in L.jt.items()}, "plt": sorted(L.plt),
                   "labels": {k: v for k, v in img.labels.items() if v is not None}, "run": img.run,
                   "bad_target": L.stats["bad_target"], "unhandled": len(L.unhandled)}, f)
    print("codegen stats: %s" % dict(sorted(codegen.stats.items())))


def run_lift(out, knobs):
    e = {k: v for k, v in os.environ.items() if not k.startswith(("AG_LIFT_", "A64_", "RD_TEST_"))}
    e.update(knobs)
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "lift", out], capture_output=True, text=True, env=e)
    if r.returncode:
        raise AssertionError("lift %s: %s" % (knobs, r.stdout + r.stderr))
    with open(os.path.join(out, "info.json")) as f:
        return json.load(f)


# ---- the two programs of a lift ---------------------------------------------------------------------------------------
DEF = re.compile(r"^void (f_[0-9a-f]{8})\(Ctx \*__restrict A64_NOESC c\) \{", re.M)
HOOKED = 0x80002400


def clang():
    cc = os.environ.get("CC") or shutil.which("clang")
    if not cc:
        return None
    try:
        out = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.lower()
    except OSError:
        return None
    return cc if "clang" in out else None


_objs = {}


def _compile(cc, src, obj, inc, extra=()):
    """compiles src unless an object of the same source text, headers and flags was made before (the runtime files are
    the same in every lift)"""
    h = hashlib.sha1(" ".join(list(extra) + [os.path.basename(src)]).encode())
    for d in [os.path.dirname(src)] + inc[:1]:
        for name in sorted(os.listdir(d)):
            if name == os.path.basename(src) or (d == inc[0] and name.endswith(".h")):
                with open(os.path.join(d, name), "rb") as f:
                    h.update(f.read())
    key = h.hexdigest()
    if key in _objs and os.path.exists(_objs[key]):
        return _objs[key]
    r = subprocess.run([cc] + FLAGS + list(extra) + ["-I" + i for i in inc] + ["-c", src, "-o", obj],
                       capture_output=True, text=True)
    if r.returncode:
        raise AssertionError("compile %s:\n%s" % (src, r.stderr[-4000:]))
    _objs[key] = obj
    return obj


def build(d, info, mode, cc):
    """<d>/<mode>/rd.exe from the lift in <d>/gen: the lifted C with build.py's ENTRY_HOOK splice in hooked_fn, and in
    `wrap` every lifted function f_<a> renamed f_<a>_b behind a wrapper that prints its entry and its return"""
    import build as build_py
    gen = os.path.join(d, "gen")
    out = os.path.join(d, mode)
    os.makedirs(out, exist_ok=True)
    spliced = build_py.build_hooked_chunks(gen, os.path.join(out, "hooked"), {HOOKED: "tests/reglocals_diff_rt.c"})
    srcs = []
    for name in sorted(os.listdir(gen)):
        if not re.fullmatch(r"code_\d{3}\.c", name):
            continue
        with open(spliced.get(name[:-2], os.path.join(gen, name))) as f:
            text = f.read()
        if mode == "wrap":
            names = DEF.findall(text)
            text = DEF.sub(r"void \1_b(Ctx *__restrict A64_NOESC c) {", text)
            text += "\nvoid rd_enter(Ctx *A64_NOESC, uint64_t);\nvoid rd_leave(Ctx *A64_NOESC, uint64_t);\n"
            text += "".join("void %s(Ctx *A64_NOESC c) { rd_enter(c, 0x%sull); %s_b(c); rd_leave(c, 0x%sull); }\n"
                            % (n, n[2:], n, n[2:]) for n in names)
        p = os.path.join(out, "lifted_" + name[5:])   # (not code_*.c: nothing here may look like a lift's chunk)
        with open(p, "w", newline="\n") as f:
            f.write(text)
        srcs.append(p)
    prog = os.path.join(out, "rd_prog.c")
    img = Img()
    with open(prog, "w", newline="\n") as f:
        f.write('#include "a64.h"\n')
        f.write("".join("void f_%08x(Ctx *A64_NOESC);\n" % a for _, a in img.run))
        f.write("typedef struct { uint64_t a; void (*f)(Ctx *); const char *name; } RdFn;\nconst RdFn rd_fns[] = {\n")
        f.write("".join('    {%#xull, f_%08x, "%s"},\n' % (a, a, n) for n, a in img.run))
        f.write("};\nconst int rd_nfns = %d;\nconst uint64_t rd_data_at = %#xull, rd_data_size = %#xull;\n"
                % (len(img.run), DATA, len(img.data)))
        f.write("const uint8_t rd_data[] = {%s};\n" % ",".join(str(b) for b in img.data))
    host = os.path.join(REPO, "host")
    inc = [gen, host] + ([] if os.name == "nt" else [os.path.join(host, "posix")])
    srcs += [prog, os.path.join(gen, "a64_suyu.c"), os.path.join(gen, "a64_rt.c"), os.path.join(gen, "a64_table.c"),
             os.path.join(gen, "a64_hooks.c"), os.path.join(host, "hos_setjmp.c"),
             os.path.join(REPO, "tests", "reglocals_diff_rt.c")]
    objs = [_compile(cc, s, os.path.join(out, os.path.splitext(os.path.basename(s))[0] + ".o"), inc) for s in srcs]
    exe = os.path.join(out, "rd.exe" if os.name == "nt" else "rd")
    rt = subprocess.run([cc, "--rtlib=compiler-rt", "-print-libgcc-file-name"], capture_output=True, text=True)
    rt = [rt.stdout.strip()] if rt.returncode == 0 and os.path.exists(rt.stdout.strip()) else []   # (__cpu_model)
    r = subprocess.run([cc] + objs + rt + ["-o", exe], capture_output=True, text=True)
    if r.returncode:
        raise AssertionError("link %s:\n%s" % (exe, r.stderr[-4000:]))
    return exe


def run(exe, states, seed, abi=None, fn="all"):
    """{function: {state: [lines]}} of a program; a function it stopped in (a crash) ends with a line saying so"""
    cmd = [exe] + (["--abi", abi] if abi else []) + [fn, str(states), str(seed)]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    out = collections.OrderedDict()
    cur = None
    for line in r.stdout.splitlines():
        if line.startswith("S "):
            _, name, s = line.split()
            cur = out.setdefault(name, collections.OrderedDict()).setdefault(int(s), [])
        elif cur is not None:
            cur.append(line)
    if r.returncode and cur is not None:
        cur.append("program stopped: exit %s %s" % (r.returncode, r.stderr.strip()[-200:]))
    elif r.returncode:
        raise AssertionError("%s: exit %s %s" % (exe, r.returncode, r.stderr[-400:]))
    return out


FIELDS = ["x%d" % i for i in range(31)] + ["sp", "nzcv", "fpsr", "v0-v31", "memory"]


def describe(a, b):
    """what differs between two event lines"""
    fa, fb = a.split(), b.split()
    if fa[:3] != fb[:3] or len(fa) != len(fb) or len(fa) != 3 + len(FIELDS):
        return "A: %s | B: %s" % (" ".join(fa[:3]), " ".join(fb[:3]))
    return "at %s %s: " % (fa[1], fa[2]) + ", ".join("%s %s -> %s" % (n, x, y) for n, x, y in zip(FIELDS, fa[3:], fb[3:])
                                                  if x != y)


def compare(ref, got):
    """{function: (state, event index, text)} for the functions whose lines differ, first difference each"""
    bad = collections.OrderedDict()
    for name in ref:
        for s in ref[name]:
            la, lb = ref[name][s], got.get(name, {}).get(s, [])
            if la == lb:
                continue
            k = next((i for i, (x, y) in enumerate(zip(la, lb)) if x != y), min(len(la), len(lb)))
            what = describe(la[k], lb[k]) if k < min(len(la), len(lb)) else \
                "A has %d lines, B %d; last of B: %s" % (len(la), len(lb), lb[-1][:80] if lb else "none")
            bad[name] = (s, k, what)
            break
    return bad


class Lifts:
    """the lifts and their programs, made once for all tests (in a temporary folder, or RD_KEEP's)"""
    def __init__(self, root, cc, variants=VARIANTS, builds=BUILDS):
        self.root, self.cc = root, cc
        self.info, self.exe = {}, {}
        for name, knobs in variants:
            d = os.path.join(root, name)
            self.info[name] = run_lift(d, knobs)
            for mode in builds:
                self.exe[name, mode] = build(d, self.info[name], mode, cc)

    def code(self, name):
        with open(os.path.join(self.root, name, "gen", "code_000.c")) as f:
            return f.read()

    def abi(self, name):
        p = os.path.join(self.root, name, "gen", "callabi.txt")
        return p if os.path.exists(p) else None

    def diff(self, name, mode, states=20, seed=1):
        """(functions the same, {function: first difference}) of lift `name` against the lift without the knob"""
        abi = self.abi(name)
        ref = run(self.exe["off", mode], states, seed, abi)
        got = run(self.exe[name, mode], states, seed, abi)
        bad = compare(ref, got)
        return [n for n in ref if n not in bad], bad, sum(len(v) for st in ref.values() for v in st.values())


def body(text, addr):
    at = text.index("f_%08x(Ctx *__restrict" % addr)
    nxt = text.find("\nvoid f_", at + 1)
    return text[at:nxt if nxt > 0 else len(text)]


_lifts = None


def lifts():
    global _lifts
    if _lifts is None:
        keep = os.environ.get("RD_KEEP")
        root = keep or tempfile.mkdtemp(prefix="rd_")
        os.makedirs(root, exist_ok=True)
        _lifts = Lifts(root, clang())
        if not keep:
            import atexit
            atexit.register(shutil.rmtree, root, True)
    return _lifts


@unittest.skipUnless(clang(), "no clang")
class TestRegLocals(unittest.TestCase):
    def test_program_is_lifted_whole(self):
        info = lifts().info["off"]
        L = info["labels"]
        self.assertEqual(info["setjmp_owner"], {str(L["sj_user"]): [L["sj_user"] + 4 * 9]})   # (the return address)
        self.assertEqual(len(info["jt"]), 1)
        (cases,) = info["jt"].values()
        self.assertEqual(len(cases), 5)
        self.assertEqual(info["plt"], sorted([L["plt_leaf"], L["main_stub"]]))
        self.assertEqual((info["bad_target"], info["unhandled"]), (0, 0))
        self.assertIn(L["mid_entry"], info["funcs"])

    def test_knob_leaves_hand_written_code_alone(self):
        lf = lifts()
        for name, knobs in VARIANTS[1:]:
            info, code = lf.info[name], lf.code(name)
            L = info["labels"]
            ret = L["sj_user"] + 4 * 9
            for fn in ("setjmp", "longjmp", "asm_helper", "mid_entry"):
                self.assertIn(L[fn], info["no_local"], (name, fn))
                self.assertNotRegex(body(code, L[fn]), r"\bx\d+_\b", (name, fn))
            self.assertIn(ret, info["no_local"], name)
            self.assertNotRegex(body(code, ret), r"\bx\d+_\b", name)
            for fn in ("leaf_arith", "calls_bl", "switch_fn", "sj_user", "big_mix"):   # (and changes the others)
                self.assertRegex(body(code, L[fn]), r"uint64_t x\d+_ = c->x\[\d+\]", (name, fn))
            if "AG_LIFT_CALLABI" in knobs:
                self.assertGreaterEqual(info["stats"].get("callabi_sites", 0), 4, name)
                with open(lf.abi(name)) as f:
                    self.assertIn("%08x 00000003 00000001" % L["abi_leaf"], f.read())

    def test_same_state_at_every_boundary(self):
        lf = lifts()
        for name, _ in VARIANTS[1:]:
            for mode in BUILDS:
                same, bad, events = lf.diff(name, mode)
                self.assertGreater(events, 500)
                new = {k: v for k, v in bad.items() if not known(k, name)}
                self.assertEqual(new, {}, "%s %s: %s" % (name, mode, "; ".join("%s state %d event %d: %s" % ((k,) + v)
                                                                               for k, v in new.items())))

    def test_blr_knob_reads_all_registers_again(self):
        lf = lifts()
        for name in ("loc6blr", "locallblr"):
            self.assertGreaterEqual(lf.info[name]["stats"].get("blr_full_reloads", 0), 3, name)
            for mode in BUILDS:
                self.assertNotIn("icalls_asm_x19", lf.diff(name, mode)[1], (name, mode))
        self.assertIn("icalls_asm_x19", lf.diff("locall", "wrap")[1])   # (and the case does tell the two apart)

    def test_spliced_functions_keep_the_context(self):
        """a function build.py splices a host call into mid-body: its needles and its host code want c->x[n]"""
        import build as build_py
        import codegen
        heads = [site[0] for site in build_py.A62_FIX5_SITES] + [build_py.TEXPOOL_FUNC]
        spliced = sorted(int(re.search(r"\bf_([0-9a-f]{8})\(", h).group(1), 16) for h in heads)
        self.assertEqual(spliced, sorted(codegen.SPLICED), "build.py's mid-body splices and codegen.SPLICED differ")
        lf = lifts()
        d = os.path.join(lf.root, "spliced")
        info = run_lift(d, {"AG_LIFT_REGLOCALS": "all", "RD_TEST_SPLICED": "1"})
        at = info["labels"]["big_mix"]
        self.assertIn(at, info["no_local"])
        with open(os.path.join(d, "gen", "code_000.c")) as f:
            self.assertNotRegex(body(f.read(), at), r"\bx\d+_\b")
        self.assertRegex(body(lf.code("locall"), at), r"\bx\d+_\b")   # (without the list it has them)

    def test_a_dropped_write_back_is_found(self):
        lf = lifts()
        d = os.path.join(lf.root, "broken")
        info = run_lift(d, {"AG_LIFT_REGLOCALS": "all", "RD_TEST_BREAK": "1"})
        for mode in BUILDS:
            exe = build(d, info, mode, lf.cc)
            bad = compare(run(lf.exe["off", mode], 20, 1), run(exe, 20, 1))
            self.assertIn("calls_bl", bad, mode)


def report(states, keep):
    if keep:
        os.environ["RD_KEEP"] = keep
    lf = lifts()
    print("lifts in %s; %d functions run, %d states each" % (lf.root, len(Img().run), states))
    for name, knobs in VARIANTS[1:]:
        st = lf.info[name]["stats"]
        print("%s (%s): register locals in %d functions, left in the context %d; %s" % (
            name, " ".join("%s=%s" % kv for kv in knobs.items()), st.get("reg_locals", 0), len(lf.info[name]["no_local"]),
            ", ".join("%s %d" % kv for kv in sorted(st.items()) if kv[0].startswith("callabi"))))
        for mode in BUILDS:
            same, bad, events = lf.diff(name, mode, states)
            print("  %-5s %d functions the same, %d differ (%d event lines compared)" % (mode, len(same), len(bad), events))
            for fn, (s, k, what) in bad.items():
                print("    DIFF %s%s state %d event %d: %s" % (fn, " (known)" if known(fn, name) else "", s, k, what))
    return 0


def dis():
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    img = Img()
    names = {v: k for k, v in img.labels.items() if v is not None and "." not in k}
    for a in sorted(img.code):
        if a in names:
            print("%s:%s" % (names[a], "" if a in img.eh_starts else "   (not in .eh_frame)" if a in img.entries else ""))
        ins = next(md.disasm(struct.pack("<I", img.code[a]), a), None)
        print("  %08x  %08x  %s" % (a, img.code[a], "%s %s" % (ins.mnemonic, ins.op_str) if ins else "?"))


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "lift":
        lift(sys.argv[2])
    elif len(sys.argv) >= 2 and sys.argv[1] == "report":
        import argparse
        p = argparse.ArgumentParser()
        p.add_argument("--states", type=int, default=20)
        p.add_argument("--keep")
        a = p.parse_args(sys.argv[2:])
        sys.exit(report(a.states, a.keep))
    elif len(sys.argv) == 2 and sys.argv[1] == "dis":
        dis()
    else:
        unittest.main()
